/*
 * MISRC GUI - Server/Client networking implementation.
 * See gui_net.h for the protocol and thread-safety model.
 */

#include "gui_net.h"
#include "gui_net_fanout.h"
#include "gui_net_queue_limits.h"
#include "gui_monitor_transport.h"
#include "gui_monitor_audio.h"
#include "gui_monitor_local_save.h"
#include "../output/gui_record.h"
#include "../input/gui_playback.h"
#include "../core/gui_app.h"
#include "../processing/gui_extract.h"
#include "../processing/gui_display_thread.h"
#include "../output/gui_audio.h"
#include "../../common/buffer_manager.h"
#include "../../common/file_utils.h"
#include "../../common/rb_event.h"
#include "../../common/threading.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>

#ifndef MIRSC_TOOLS_VERSION
#define MIRSC_TOOLS_VERSION "dev"
#endif

/* -------------------------------------------------------------------------
 * Cross-platform sockets + sync primitives
 * ------------------------------------------------------------------------- */

#ifdef _WIN32
  /* Avoid Win32 API name collisions with raylib symbols (Rectangle, CloseWindow, ShowCursor). */
  #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOGDI
  #define NOGDI
  #endif
  #ifndef NOUSER
  #define NOUSER
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  typedef SOCKET net_sock_t;
  #define NET_INVALID_SOCKET INVALID_SOCKET
  #define net_close(s) closesocket(s)
  #define net_errno ((int)WSAGetLastError())
  typedef CRITICAL_SECTION net_mutex_t;
  typedef CONDITION_VARIABLE net_cond_t;
  #define net_mutex_init(m)   InitializeCriticalSection(m)
  #define net_mutex_destroy(m) DeleteCriticalSection(m)
  #define net_mutex_lock(m)   EnterCriticalSection(m)
  #define net_mutex_unlock(m) LeaveCriticalSection(m)
  #define net_cond_init(c)    InitializeConditionVariable(c)
  #define net_cond_destroy(c) ((void)0)
  #define net_cond_broadcast(c) WakeAllConditionVariable(c)
  #define net_cond_wait_ms(c, m, ms) ((void)SleepConditionVariableCS(c, m, (DWORD)(ms)))
#else
  #include <sys/socket.h>
  #include <sys/types.h>
  #include <sys/select.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <signal.h>
  typedef int net_sock_t;
  #define NET_INVALID_SOCKET (-1)
  #define net_close(s) close(s)
  #define net_errno errno
  typedef pthread_mutex_t net_mutex_t;
  typedef pthread_cond_t net_cond_t;
  #define net_mutex_init(m)   ((void)pthread_mutex_init(m, NULL))
  #define net_mutex_destroy(m) ((void)pthread_mutex_destroy(m))
  #define net_mutex_lock(m)   ((void)pthread_mutex_lock(m))
  #define net_mutex_unlock(m) ((void)pthread_mutex_unlock(m))
  #define net_cond_init(c)    ((void)pthread_cond_init(c, NULL))
  #define net_cond_destroy(c) ((void)pthread_cond_destroy(c))
  #define net_cond_broadcast(c) ((void)pthread_cond_broadcast(c))
  /* Returns on a broadcast or after ms, whichever comes first. */
  static void net_cond_wait_ms(net_cond_t *c, net_mutex_t *m, unsigned ms) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec += (time_t)(ms / 1000u);
      ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
      if (ts.tv_nsec >= 1000000000L) {
          ts.tv_sec++;
          ts.tv_nsec -= 1000000000L;
      }
      (void)pthread_cond_timedwait(c, m, &ts);
  }
#endif

static inline int net_sock_valid(net_sock_t s) {
#ifdef _WIN32
    return s != NET_INVALID_SOCKET;
#else
    return s >= 0;
#endif
}

/* Portable thread handle + detach. The codebase's threading.h gives thrd_t /
 * thrd_create / thrd_join, but no detach. Detached worker threads (per-client
 * HTTP handlers) need a detach so their handles don't leak. */
static void net_thread_detach(thrd_t *t) {
#ifdef _WIN32
    if (t && *t) { CloseHandle(*t); *t = (thrd_t)0; }
#else
    if (t) pthread_detach(*t);
#endif
}

/* Send small writes at once. Paced audio leaves a record at a time; one held
 * back for the peer's delayed ACK reaches the client after the RF it
 * belongs to. */
static void net_set_nodelay(net_sock_t fd) {
    int on = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
}

/* Set a socket non-blocking / blocking. */
static int net_set_nonblocking(net_sock_t fd) {
#ifdef _WIN32
    unsigned long mode = 1;
    return (ioctlsocket(fd, /* FIONBIO */ 0x8004667CUL, &mode) == 0) ? 0 : -1;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) ? 0 : -1;
#endif
}

static int net_set_blocking(net_sock_t fd) {
#ifdef _WIN32
    unsigned long mode = 0;
    return (ioctlsocket(fd, 0x8004667CUL, &mode) == 0) ? 0 : -1;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return (fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) == 0) ? 0 : -1;
#endif
}

/* Set SO_RCVTIMEO / SO_SNDTIMEO so blocking recv/send do not hang forever.
 * This is what lets the client worker/pump threads wake up to check their
 * stop flags, so thrd_join() from the UI thread returns promptly. */
static void net_set_timeouts(net_sock_t fd, int rcv_ms, int snd_ms) {
    if (!net_sock_valid(fd)) return;
#ifdef _WIN32
    DWORD rcv = (DWORD)rcv_ms, snd = (DWORD)snd_ms;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv, sizeof(rcv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&snd, sizeof(snd));
#else
    struct timeval tv;
    tv.tv_sec = rcv_ms / 1000;
    tv.tv_usec = (rcv_ms % 1000) * 1000L;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    tv.tv_sec = snd_ms / 1000;
    tv.tv_usec = (snd_ms % 1000) * 1000L;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
#endif
}

/* Send all bytes; returns 0 on success, -1 on error. */
static int net_send_all(net_sock_t fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
#ifdef _WIN32
        int n = send(fd, p, (int)len, 0);
        if (n == SOCKET_ERROR) return -1;
#else
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
#endif
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int net_send_str(net_sock_t fd, const char *s) {
    return net_send_all(fd, s, strlen(s));
}

/* Read until we have seen "\r\n\r\n" (end of HTTP headers) or buffer full.
 * Returns total bytes read into buf (including the terminator), or -1 on
 * error/EOF before headers complete. Mirrors the reference http_thread loop. */
static int net_read_headers(net_sock_t fd, char *buf, size_t cap) {
    size_t len = 0;
    if (cap < 4) return -1;
    while (len < cap - 1) {
#ifdef _WIN32
        int n = recv(fd, buf + len, (int)(cap - 1 - len), 0);
        if (n == SOCKET_ERROR || n == 0) return -1;
        len += (size_t)n;
#else
        ssize_t n = recv(fd, buf + len, cap - 1 - len, 0);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return -1; }
        len += (size_t)n;
#endif
        buf[len] = '\0';
        if (strstr(buf, "\r\n\r\n")) return (int)len;
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Broadcast fanout for /rf and /baseband subscribers: gui_net_fanout.c.
 * It holds what each client has not been sent yet, in memory and, for a
 * client that asks for a late stream, in spool files on the server's disk.
 * ------------------------------------------------------------------------- */

static uint64_t net_next_capture_id(void) {
    static atomic_uint_fast64_t last;
    uint_fast64_t now = get_time_ms() << 16;
    uint_fast64_t previous = atomic_load(&last);
    uint_fast64_t next;
    do {
        next = now > previous ? now : previous + 1;
    } while (!atomic_compare_exchange_weak(&last, &previous, next));
    return next;
}

/* -------------------------------------------------------------------------
 * Net state
 * ------------------------------------------------------------------------- */

/* UDP discovery: servers broadcast a beacon on this port so clients can list
 * and select them without typing host:port. */
#define NET_DISCOVERY_PORT     8091
#define NET_MAX_DISCOVERED     8
#define NET_DISCOVERY_TTL_MS   8000

typedef struct {
    char     host[64];     /* IP address string of the server */
    uint16_t port;          /* TCP control port */
    char     name[64];      /* server hostname label */
    uint64_t last_seen_ms;
} net_discovered_t;

typedef struct {
    gui_app_t *app;
    uint16_t port;
    thrd_t listen_thread;
    atomic_bool running;
    atomic_bool stop_flag;
    net_sock_t listen_fd;
    net_fanout_t *rf;
    net_fanout_t *audio;
    atomic_int rf_clients;
    atomic_int audio_clients;
    atomic_int active_workers;  /* detached HTTP handlers: join via count before freeing server */
    /* UDP discovery beacon broadcaster. */
    thrd_t beacon_thread;
    atomic_bool beacon_stop;
} net_server_t;

typedef struct {
    gui_app_t *app;
    /* Discovery-only in M-Client. Never start legacy /rf or /baseband workers. */
    bool monitor_only;
    char host[128];
    uint16_t port;
    thrd_t worker_thread;
    atomic_bool running;
    atomic_bool stop_flag;
    atomic_bool connected;
    atomic_bool error;
    /* Mirror snapshot (written by worker, read by main poll). */
    atomic_int peer_state;          /* 0 idle, 1 capturing, 2 recording */
    atomic_bool peer_capture_boundaries; /* The peer closes raw streams at capture stop. */
    atomic_int peer_sample_rate;    /* Hz */
    atomic_int peer_device_count;
    atomic_int peer_selected;
    atomic_int peer_audio_frame_bytes; /* for /baseband re-framing */
    /* Staged mirrored device list (applied to app->devices by main thread). */
    net_mutex_t dev_mtx;
    device_info_t staged_devices[MAX_DEVICES];
    int staged_device_count;
    int staged_selected;
    bool staged_dirty;
    /* Ingest control (main thread starts/stops; pump threads run). */
    atomic_bool ingest_want;        /* worker sets when peer is connected */
    atomic_bool rf_stream_ended;    /* RF pump waits for main-thread recording handoff */
    atomic_uint_fast64_t source_boundary;  /* RF and baseband socket generation. */
    net_mutex_t stream_mtx;                /* Serialize packet publication and revocation. */
    uint64_t rf_capture_id;                 /* Protected by stream_mtx. */
    atomic_bool audio_stream_live;          /* Fresh PCM from the active RF generation. */
    /* Slow stream (a server with the disk spool, see client_pump_thread). */
    uint64_t rf_stream_id;                  /* Protected by stream_mtx; pairs /baseband with /rf. */
    net_cond_t stream_cond;                 /* With stream_mtx: rf_ring_pos moved. */
    uint64_t rf_ring_pos;                   /* Protected by stream_mtx: bytes of the capture the RF pump has put into its ring. */
    uint64_t audio_rx_stamp;                /* Protected by stream_mtx: RF position of the newest audio record that has arrived. */
    bool audio_rx_live;                     /* Protected by stream_mtx: audio records of the current RF stream are arriving. */
    atomic_bool rf_stream_clean;            /* RF ended at a capture boundary, every byte arrived. */
    atomic_bool audio_stream_ended;         /* The same for /baseband. */
    atomic_uint_fast64_t rf_pos_capture_id; /* Capture the RF pump is in; 0: none, or an older server. */
    atomic_uint_fast64_t rf_pos_bytes;      /* Bytes of that capture up to what has arrived. */
    uint64_t clean_end_since_ms;            /* Main thread: waiting for the audio tail since. */
    bool clean_end_revoked;                 /* Main thread: streams revoked after the clean end. */
    atomic_bool ingest_active;      /* main thread sets when ingest running */
    thrd_t rf_pump_thread;
    thrd_t audio_pump_thread;
    atomic_bool pump_stop;
    atomic_bool worker_started;   /* true once the stats/ingest worker thread is running */
    /* UDP discovery: listener thread + discovered-server list (mutex-guarded). */
    thrd_t discovery_thread;
    atomic_bool discovery_stop;
    net_mutex_t disc_mtx;
    net_discovered_t discovered[NET_MAX_DISCOVERED];
    int discovered_count;
    atomic_bool disc_dirty;
    /* Forwarded-command flags are the shared app->net_cmd_* atomics; the
     * worker drains them and sends HTTP GETs. */
} net_client_t;

typedef struct {
    net_client_t *cli;
    bool is_audio;          /* false => /rf into BUF_CAPTURE_RF, true => /baseband into BUF_CAPTURE_AUDIO */
    buffer_id_t buf_id;
    int frame_bytes;        /* alignment for re-framing (4 for RF, peer_audio_frame_bytes for audio) */
} net_pump_ctx_t;

/* The single active net state (Local => NULL). Stored on app->net_state. */
static net_server_t *s_server = NULL;
static net_client_t *s_client = NULL;

/* USB callbacks are independent of the HTTP worker count. Publish their
 * fanout pointer separately so Server teardown can wait for active taps. */
static _Atomic(net_server_t *) s_server_capture_tap;
static atomic_uint s_server_capture_readers;

static net_server_t *server_capture_tap_acquire(void) {
    if (!atomic_load(&s_server_capture_tap)) return NULL;
    atomic_fetch_add(&s_server_capture_readers, 1u);
    /* Load again after joining the reader count. The first load was only
     * a fast check and cannot be used after a concurrent withdrawal. */
    net_server_t *srv = atomic_load(&s_server_capture_tap);
    if (!srv) atomic_fetch_sub(&s_server_capture_readers, 1u);
    return srv;
}

static void server_capture_tap_release(void) {
    atomic_fetch_sub(&s_server_capture_readers, 1u);
}

static void server_capture_tap_withdraw(void) {
    atomic_store(&s_server_capture_tap, NULL);
    while (atomic_load(&s_server_capture_readers)) thrd_sleep_ms(1);
}

#ifdef __ANDROID__
enum {
    ANDROID_SERVER_STOP = 1u,
    ANDROID_SERVER_START = 2u,
    ANDROID_SERVER_TRANSPORT = ANDROID_SERVER_STOP | ANDROID_SERVER_START,
    ANDROID_SERVER_MONITOR_DEVICE = 4u,
    ANDROID_SERVER_DEVICE_SHIFT = 3,
    ANDROID_SERVER_DEVICE_MASK = 31u,
    ANDROID_SERVER_CATALOGUE_SHIFT = 8,
    ANDROID_SERVER_RECORD_ON = 1u,
    ANDROID_SERVER_RECORD_OFF = 2u
};
#define ANDROID_SERVER_TARGETED_START (UINT64_C(1) << 40)
#define ANDROID_SERVER_DEVICE_SLOT ((uint_fast64_t)ANDROID_SERVER_DEVICE_MASK << ANDROID_SERVER_DEVICE_SHIFT)
#define ANDROID_SERVER_DEVICE_IDENTITY (ANDROID_SERVER_DEVICE_SLOT | ((uint_fast64_t)UINT32_MAX << ANDROID_SERVER_CATALOGUE_SHIFT))
_Static_assert(MAX_DEVICES <= ANDROID_SERVER_DEVICE_MASK, "Android device mailbox index capacity");
/* One atomic snapshot covers transport, requested slot and catalogue
 * generation. These incoming commands are separate from client output. */
static atomic_uint_fast64_t s_android_server_control;
static atomic_bool s_android_rebind_stop;
static atomic_uint s_android_server_record;
/* After Device is consumed, the following Start still refers to this
 * identity even if the catalogue refreshes in the meantime. */
static bool s_android_start_bound, s_android_start_device_available;
static device_info_t s_android_start_device;
#ifdef ENABLE_RTLSDR
static unsigned s_android_start_rtl_revision;
#endif
#endif

#ifdef __ANDROID__
static void android_cancel_server_start(bool request_stop) {
    uint_fast64_t old = atomic_load(&s_android_server_control);
    uint_fast64_t next;
    do {
        next = old & ~(ANDROID_SERVER_TARGETED_START | ANDROID_SERVER_START);
        if ((old & ANDROID_SERVER_TARGETED_START) && !(old & ANDROID_SERVER_MONITOR_DEVICE))
            next &= ~ANDROID_SERVER_DEVICE_IDENTITY;  /* No explicit Device to retain. */
        if (request_stop) next |= ANDROID_SERVER_STOP;
    } while (!atomic_compare_exchange_weak(&s_android_server_control, &old, next));
}

void gui_net_cancel_pending_server_start(void) {
    android_cancel_server_start(false);
}
#endif

void gui_net_server_request_capture(gui_app_t *app, bool start) {
#ifdef __ANDROID__
    (void)app;
    if (start) atomic_fetch_or(&s_android_server_control, ANDROID_SERVER_START);
    else android_cancel_server_start(true);
#else
    if (start) atomic_store(&app->net_cmd_start, true);
    else atomic_store(&app->net_cmd_stop, true);
#endif
}

#ifdef __ANDROID__
bool gui_net_server_request_targeted_start(gui_app_t *app, int device_index, uint64_t epoch) {
    unsigned generation = atomic_load(&app->net_device_catalogue_generation);
    if (device_index < 0 || device_index >= MAX_DEVICES || (generation & 1u) ||
        epoch <= UINT32_MAX || !gui_monitor_server_device_epoch_matches(epoch, generation))
        return false;

    uint_fast64_t target = ((uint_fast64_t)generation << ANDROID_SERVER_CATALOGUE_SHIFT) |
                           ((uint_fast64_t)(device_index + 1) << ANDROID_SERVER_DEVICE_SHIFT);
    uint_fast64_t old = atomic_load(&s_android_server_control);
    uint_fast64_t next;
    do {
        /* A Start can follow a matching Device already in the mailbox, but
         * cannot steal a different selection or queue one on its own. */
        if ((old & ANDROID_SERVER_DEVICE_SLOT) &&
            (!(old & (ANDROID_SERVER_MONITOR_DEVICE | ANDROID_SERVER_TARGETED_START)) ||
             (old & ANDROID_SERVER_DEVICE_IDENTITY) != target))
            return false;
        next = old | target | ANDROID_SERVER_TARGETED_START | ANDROID_SERVER_START;
    } while (!atomic_compare_exchange_weak(&s_android_server_control, &old, next));
    return true;
}
#endif

#ifdef __ANDROID__
static bool android_server_request_device(gui_app_t *app, int device_index, bool monitor,
                                          uint64_t observed_epoch, bool bound_route) {
    unsigned generation = atomic_load(&app->net_device_catalogue_generation);
    if (device_index < 0 || device_index >= MAX_DEVICES) return false;
    bool matches = !(generation & 1u) &&
                   (observed_epoch == GUI_NET_DEVICE_EPOCH_NONE ||
                    (monitor && gui_monitor_server_device_epoch_matches(observed_epoch, generation)));
    /* Only older peers may follow a rejected Device with an unbound Start. */
    if (!matches) {
        if (bound_route) return false;
        generation |= 1u;
    }
    uint_fast64_t device = (uint_fast64_t)generation << ANDROID_SERVER_CATALOGUE_SHIFT;
    device |= (uint_fast64_t)(device_index + 1) << ANDROID_SERVER_DEVICE_SHIFT;
    if (monitor) device |= ANDROID_SERVER_MONITOR_DEVICE;
    uint_fast64_t old = atomic_load(&s_android_server_control);
    uint_fast64_t next;
    do {
        /* A newer selection cannot inherit another device's targeted Start. */
        unsigned keep = (old & ANDROID_SERVER_TARGETED_START) ? ANDROID_SERVER_STOP : ANDROID_SERVER_TRANSPORT;
        next = (old & keep) | device;
    } while (!atomic_compare_exchange_weak(&s_android_server_control, &old, next));
    return matches;
}

bool gui_net_server_request_bound_device(gui_app_t *app, int device_index, uint64_t epoch) {
    return epoch > UINT32_MAX && epoch != GUI_NET_DEVICE_EPOCH_NONE &&
           android_server_request_device(app, device_index, true, epoch, true);
}
#endif

bool gui_net_server_request_device(gui_app_t *app, int device_index, bool monitor,
                                   uint64_t observed_epoch) {
#ifdef __ANDROID__
    return android_server_request_device(app, device_index, monitor, observed_epoch, false);
#else
    (void)observed_epoch;
    if (monitor) {
        atomic_store(&app->net_cmd_monitor_device_index, device_index);
        atomic_store(&app->net_cmd_monitor_select_device, true);
    } else {
        atomic_store(&app->net_cmd_device_index, device_index);
        atomic_store(&app->net_cmd_select_device, true);
    }
    return true;
#endif
}

/* Global init state. */
static bool s_globals_init = false;

/* -------------------------------------------------------------------------
 * Async mode transition (gui_net_request_apply_mode)
 * -------------------------------------------------------------------------
 * gui_net_apply_mode stops/starts the server/client/monitor workers and JOINS
 * those threads; the joins can wait out multi-second socket timeouts against
 * an unreachable peer. Running it directly in the UI click handler stalled the
 * render thread for seconds when switching modes (notably into Monitor &
 * Remote). The transition worker owns the whole stop/start sequence instead;
 * while s_transition_running is set, the main-thread pollers and query helpers
 * below all early-out so they never race the worker mutating the net globals
 * (s_server / s_client / the monitor statics). gui_net_stop() joins a running
 * worker before the normal shutdown teardown. */
static thrd_t s_transition_thread;
static bool s_transition_thread_started = false;
static atomic_bool s_transition_running = ATOMIC_VAR_INIT(false);
static atomic_bool s_transition_reenumerate = ATOMIC_VAR_INIT(false);
/* Mode before the first transition of a chain + the force-reapply flag.
 * Written by the requester (main thread) BEFORE the worker spawns, only
 * while no worker is running; read once by the worker at start. */
static int s_transition_prev_mode = GUI_NET_MODE_LOCAL;
static bool s_transition_force = false;
#ifdef __ANDROID__
static int s_deferred_force_mode = -1;  /* Main-thread pending port/host edit. */
#endif

bool gui_net_transition_busy(void) {
    return atomic_load(&s_transition_running);
}

#ifdef __ANDROID__
bool gui_net_capture_controls_locked(const gui_app_t *app) {
    return gui_net_transition_busy() || atomic_load(&app->net_reenumerate_pending);
}
#endif

static int net_transition_normalize_mode(int mode) {
    if (mode == GUI_NET_MODE_MONITOR_SERVER) return GUI_NET_MODE_SERVER;
    if (mode < GUI_NET_MODE_LOCAL || mode > GUI_NET_MODE_LAST) return GUI_NET_MODE_LOCAL;
    return mode;
}

/* Chasing worker: applies app->settings.net_mode, then re-reads it - a click
 * during a running transition just updates settings.net_mode, and the worker
 * applies the newest target next instead of refusing the click. This keeps
 * rapid multi-click cycling converging on the last chosen mode. */
static int net_transition_thread(void *arg) {
    gui_app_t *app = (gui_app_t *)arg;
    int applied = net_transition_normalize_mode(s_transition_prev_mode);
    bool force = s_transition_force;
    for (;;) {
        int want = net_transition_normalize_mode(app->settings.net_mode);
        if (!force && want == applied) break;
        force = false;
        int prev = applied;
        (void)gui_net_apply_mode(app);
        applied = want;
        /* Leaving a client mode / returning to Local: the main loop
         * re-enumerates local devices once (app->devices is main-owned). */
        if (
#ifndef __ANDROID__
            want == GUI_NET_MODE_LOCAL ||
#endif
            prev == GUI_NET_MODE_CLIENT || prev == GUI_NET_MODE_MONITOR_CLIENT) {
            atomic_store(&s_transition_reenumerate, true);
        }
    }
    bool reenum = atomic_exchange(&s_transition_reenumerate, false);
    if (reenum) {
        /* app->devices is main-thread-owned: only the flag crosses threads. */
        atomic_store(&app->net_reenumerate_pending, true);
    }
    /* Publish completion after the pending main-thread catalogue handoff. */
    atomic_store(&s_transition_running, false);
    return 0;
}

int gui_net_request_apply_mode(gui_app_t *app, int prev_mode, bool force_reapply) {
    if (!app) return -1;
#ifdef __ANDROID__
    if (force_reapply && (gui_app_capture_busy() || gui_net_transition_busy())) {
        s_deferred_force_mode = app->settings.net_mode;
        gui_net_set_status(app, "Network settings will apply after the current change");
        return 0;
    }
    s_deferred_force_mode = -1;
#endif
    if (atomic_load(&s_transition_running)) {
        /* Queued, not refused: the click has already written the newest
         * target into settings.net_mode; the running worker chases it. */
        return 0;
    }
    gui_net_init_globals();
    /* Join any PREVIOUS (already finished) worker first so its thread handle
     * is never leaked; instant because it only runs when not busy. */
    if (s_transition_thread_started) {
        thrd_join(s_transition_thread, NULL);
        s_transition_thread_started = false;
    }
    s_transition_prev_mode = net_transition_normalize_mode(prev_mode);
    s_transition_force = force_reapply;
    atomic_store(&s_transition_reenumerate, false);
    atomic_store(&s_transition_running, true);
    if (thrd_create(&s_transition_thread, net_transition_thread, app) != thrd_success) {
        atomic_store(&s_transition_running, false);
        return -1;  /* caller may fall back to the synchronous apply */
    }
    s_transition_thread_started = true;
    return 0;
}

void gui_net_init_globals(void) {
    if (s_globals_init) return;
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        s_globals_init = true;
    }
#else
    signal(SIGPIPE, SIG_IGN);
    s_globals_init = true;
#endif
}

void gui_net_cleanup_globals(void) {
    if (!s_globals_init) return;
#ifdef _WIN32
    WSACleanup();
#endif
    s_globals_init = false;
}

bool gui_net_is_client(const gui_app_t *app) {
    (void)app;
    if (atomic_load(&s_transition_running)) return false;
    return (s_client != NULL && !s_client->monitor_only) ||
           (app && app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT);
}

bool gui_net_is_server(const gui_app_t *app) {
    (void)app;
    if (atomic_load(&s_transition_running)) return false;
    return s_server != NULL;
}

bool gui_net_active(const gui_app_t *app) {
    (void)app;
    if (atomic_load(&s_transition_running)) return false;
    if (s_server && atomic_load(&s_server->running)) return true;
    if (gui_monitor_server_active() || gui_monitor_client_connected()) return true;
    if (s_client && atomic_load(&s_client->connected)) return true;
    return false;
}

const char *gui_net_mode_name(int mode) {
    switch (mode) {
        case GUI_NET_MODE_SERVER: return "Server";
        case GUI_NET_MODE_CLIENT: return "Client";
        case GUI_NET_MODE_MONITOR_SERVER: return "Server"; /* saved config compatibility */
        case GUI_NET_MODE_MONITOR_CLIENT: return "Monitor & Remote";
        default: return "Local";
    }
}

/* Write the network status line shown ONLY in the info window's Network
 * section. Never touches app->status_message (the bottom status bar). */
void gui_net_set_status(gui_app_t *app, const char *msg) {
    if (!app || !msg) return;
    snprintf(app->net_status, sizeof(app->net_status), "%s", msg);
}

/* "512 MiB" / "12.4 GiB" */
static const char *net_format_bytes(char *out, size_t cap, uint64_t bytes) {
    const double gib = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    if (gib >= 1.0) snprintf(out, cap, "%.1f GiB", gib);
    else snprintf(out, cap, "%u MiB", (unsigned)(bytes / (1024u * 1024u)));
    return out;
}

/* "42 s" / "1 min 18 s" / "1 h 05 min" */
static const char *net_format_span(char *out, size_t cap, uint64_t seconds) {
    if (seconds >= 3600) {
        snprintf(out, cap, "%llu h %02u min", (unsigned long long)(seconds / 3600),
                 (unsigned)(seconds % 3600 / 60));
    } else if (seconds >= 60) {
        snprintf(out, cap, "%u min %02u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    } else {
        snprintf(out, cap, "%u s", (unsigned)seconds);
    }
    return out;
}

static bool net_drop_is_spool(int reason) {
    return reason == NET_FANOUT_DROP_SPOOL_SLOW || reason == NET_FANOUT_DROP_SPOOL_FULL ||
           reason == NET_FANOUT_DROP_SPOOL_ERROR;
}

/* A late client below this is an ordinary queue, not worth a status line. */
#define NET_SLOW_STREAM_SHOWN_BYTES GUI_NET_RF_QUEUE_LIMIT_BYTES
#define NET_DRAIN_SHOWN_BYTES ((uint64_t)16 * 1024 * 1024)

void gui_net_status_string(const gui_app_t *app, char *buf, size_t len) {
    if (!buf || len == 0) return;
    if (atomic_load(&s_transition_running)) {
        snprintf(buf, len, "Switching network mode...");
        return;
    }
    if (s_server) {
        if (atomic_load(&s_server->running)) {
            uint_fast64_t rf_drops = atomic_load(&s_server->app->net_rf_server_stream_drops);
            uint_fast64_t au_drops = atomic_load(&s_server->app->net_audio_server_stream_drops);
            size_t rf_q = atomic_load(&s_server->app->net_rf_server_queue_bytes);
            size_t au_q = atomic_load(&s_server->app->net_audio_server_queue_bytes);
            unsigned rf_pct = gui_net_queue_percent(rf_q, GUI_NET_RF_QUEUE_LIMIT_BYTES);
            unsigned au_pct = gui_net_queue_percent(au_q, GUI_NET_AUDIO_QUEUE_LIMIT_BYTES);
            /* Slow stream: a late client's backlog, held in memory and in
             * the spool files (wording signed off by harrypm, 2026-12-06). */
            uint64_t late = atomic_load(&s_server->app->net_rf_server_backlog_bytes);
            uint64_t spooled = atomic_load(&s_server->app->net_rf_server_spool_bytes);
            int spool_fault = atomic_load(&s_server->app->net_rf_server_spool_fault);
            int last_drop = atomic_load(&s_server->app->net_rf_server_last_drop);
            char late_text[24], spooled_text[24];
            if (rf_drops && net_drop_is_spool(last_drop)) {
                snprintf(buf, len,
                    "RF slow stream stopped (%s): dropped RF:%llu Audio:%llu",
                    net_fanout_drop_text((net_fanout_drop_t)last_drop),
                    (unsigned long long)rf_drops, (unsigned long long)au_drops);
            } else if (!rf_drops && !au_drops && spool_fault != NET_FANOUT_DROP_NONE && late) {
                snprintf(buf, len,
                    "RF slow stream at risk (%s): client %s behind",
                    net_fanout_drop_text((net_fanout_drop_t)spool_fault),
                    net_format_bytes(late_text, sizeof(late_text), late));
            } else if (!rf_drops && !au_drops && late >= NET_SLOW_STREAM_SHOWN_BYTES) {
                snprintf(buf, len,
                    "Listening :%u; RF slow stream: client %s behind; spool %s on disk; drops 0",
                    (unsigned)s_server->port,
                    net_format_bytes(late_text, sizeof(late_text), late),
                    net_format_bytes(spooled_text, sizeof(spooled_text), spooled));
            } else if (rf_drops || au_drops) {
                snprintf(buf, len,
                    "RF/Audio throughput insufficient: dropped RF:%llu Audio:%llu; "
                    "network queue RF:%u%%/256MiB Audio:%u%%/64MiB (link or receiver)",
                    (unsigned long long)rf_drops, (unsigned long long)au_drops,
                    rf_pct, au_pct);
            } else if (rf_pct >= GUI_NET_QUEUE_WARN_PERCENT ||
                       au_pct >= GUI_NET_QUEUE_WARN_PERCENT) {
                snprintf(buf, len,
                    "RF/Audio transfer backlog: RF:%u%%/256MiB Audio:%u%%/64MiB; "
                    "check link/receiver throughput",
                    rf_pct, au_pct);
            } else {
                /* A client with the spool is not cut at the queue limit, but
                 * what it has not been sent yet is a queue all the same. */
                unsigned late_pct = gui_net_queue_percent(
                    late > SIZE_MAX ? SIZE_MAX : (size_t)late, GUI_NET_RF_QUEUE_LIMIT_BYTES);
                snprintf(buf, len,
                    "Listening :%u; network queues RF:%u%%/256MiB Audio:%u%%/64MiB; drops 0",
                    (unsigned)s_server->port, rf_pct > late_pct ? rf_pct : late_pct, au_pct);
            }
        } else {
            snprintf(buf, len, "Server failed to listen on :%u", (unsigned)s_server->port);
        }
        return;
    }
    if (s_client) {
        if (s_client->monitor_only) {
            int reason=gui_monitor_client_last_error();
            bool established=gui_monitor_client_connected();
            if(gui_monitor_client_running() && reason!=0){
                const char *detail=reason==2?"incompatible MISRC-M/1 peer":
                                   reason==3?"invalid MISRC-M/2 status":"status request unreachable";
                snprintf(buf,len,"Monitor & Remote: NETWORK ERROR (%s, %u failures); %s",
                         detail,gui_monitor_client_status_dropouts(),
                         established?"session retained":"awaiting first connection");
            } else if(established && gui_monitor_client_preview_error()){
                snprintf(buf,len,"Monitor & Remote: PREVIEW ERROR (%u failures); session retained",
                         gui_monitor_client_preview_dropouts());
            } else if(established){
                snprintf(buf,len,"Monitor & Remote connected %s:%u (status errors: %u, preview: %u)",
                         app->settings.net_client_host,(unsigned)app->settings.net_client_port,
                         gui_monitor_client_status_dropouts(),gui_monitor_client_preview_dropouts());
            } else if (gui_monitor_client_running()) {
                snprintf(buf,len,"Monitor & Remote verifying %s:%u (MISRC-M/2 required)",
                         app->settings.net_client_host,(unsigned)app->settings.net_client_port);
            } else {
                snprintf(buf,len,"Monitor & Remote: %d server(s) discovered; select or Connect",
                         gui_net_discovered_count());
            }
            return;
        }
        if (atomic_load(&s_client->connected)) {
            uint_fast64_t rf_interruptions = atomic_load(&app->net_rf_client_interruptions);
            uint_fast64_t au_interruptions = atomic_load(&app->net_audio_client_interruptions);
            uint_fast64_t server_rf_drops = atomic_load(&app->net_rf_server_stream_drops);
            size_t server_rf_queue = atomic_load(&app->net_rf_server_queue_bytes);
            unsigned rf_pct = gui_net_queue_percent(server_rf_queue, GUI_NET_RF_QUEUE_LIMIT_BYTES);
            /* Slow stream: this client's RF is behind the server's capture
             * (wording signed off by harrypm, 2026-12-06). */
            uint64_t behind = atomic_load(&app->net_rf_client_behind_bytes);
            uint64_t rate = atomic_load(&app->net_rf_client_rate_bytes);
            bool draining = atomic_load(&app->net_rf_client_draining);
            int spool_fault = atomic_load(&app->net_rf_server_spool_fault);
            int last_drop = atomic_load(&app->net_rf_server_last_drop);
            int peer_rate = atomic_load(&s_client->peer_sample_rate);
            char behind_text[24], span_text[32];
            if (server_rf_drops && net_drop_is_spool(last_drop)) {
                snprintf(buf, len,
                    "SERVER RF SPOOL: %s; stream dropped, drops:%llu; local RF interruptions:%llu",
                    net_fanout_drop_text((net_fanout_drop_t)last_drop),
                    (unsigned long long)server_rf_drops,
                    (unsigned long long)rf_interruptions);
            } else if (!server_rf_drops && draining && behind >= NET_DRAIN_SHOWN_BYTES) {
                net_format_bytes(behind_text, sizeof(behind_text), behind);
                /* The server may be capturing again already: this client
                 * joins that capture only when the previous one is in. */
                const bool next_running = atomic_load(&s_client->peer_state) >= 1;
                const char *what = next_running ? "Still receiving the previous capture"
                                                : "Server stopped; receiving the rest";
                const char *note = next_running ? "; the start of the new one will be missing here"
                                                : "";
                if (rate) {
                    snprintf(buf, len, "%s: %s left, about %s%s", what, behind_text,
                             net_format_span(span_text, sizeof(span_text),
                                             (behind + rate - 1) / rate), note);
                } else {
                    snprintf(buf, len, "%s: %s left%s", what, behind_text, note);
                }
            } else if (!server_rf_drops && behind >= NET_SLOW_STREAM_SHOWN_BYTES) {
                net_format_bytes(behind_text, sizeof(behind_text), behind);
                /* RF words are 4 bytes a sample pair: bytes -> capture time. */
                if (peer_rate > 0)
                    net_format_span(span_text, sizeof(span_text), behind / 4u / (uint64_t)peer_rate);
                else
                    snprintf(span_text, sizeof(span_text), "?");
                if (spool_fault != NET_FANOUT_DROP_NONE) {
                    snprintf(buf, len, "RF SLOW STREAM AT RISK: server %s; %s behind",
                             net_fanout_drop_text((net_fanout_drop_t)spool_fault), behind_text);
                } else {
                    snprintf(buf, len, "Connected to %s:%u; RF slow stream: %s (%s) behind",
                             s_client->host, (unsigned)s_client->port, behind_text, span_text);
                }
            } else if (server_rf_drops) {
                snprintf(buf, len,
                    "SERVER RF OVERFLOW: insufficient stream throughput (link/receiver); "
                    "drops:%llu, queue:%u%%/256MiB; local RF interruptions:%llu",
                    (unsigned long long)server_rf_drops, rf_pct,
                    (unsigned long long)rf_interruptions);
            } else if (rf_pct >= GUI_NET_QUEUE_WARN_PERCENT) {
                snprintf(buf, len,
                    "RF STREAM AT RISK: server backlog %u%%/256MiB (link/receiver too slow)",
                    rf_pct);
            } else if (rf_interruptions || au_interruptions) {
                bool rf_live = atomic_load(&app->net_rf_client_stream_live);
                snprintf(buf, len,
                    "STREAM %s: RF:%llu Audio:%llu interruptions; check network/receiver; %s:%u",
                    rf_live ? "recovered" : "retrying",
                    (unsigned long long)rf_interruptions,
                    (unsigned long long)au_interruptions,
                    s_client->host, (unsigned)s_client->port);
            } else {
                snprintf(buf, len, "Connected to %s:%u", s_client->host, (unsigned)s_client->port);
            }
        } else if (atomic_load(&s_client->worker_started) && s_client->host[0]) {
            snprintf(buf, len, "Connecting to %s:%u ...", s_client->host, (unsigned)s_client->port);
        } else if (atomic_load(&s_client->error)) {
            snprintf(buf, len, "Disconnected from %s:%u", s_client->host, (unsigned)s_client->port);
        } else if (s_client->host[0]) {
            snprintf(buf, len, "Client idle: %s:%u (press Connect)", s_client->host, (unsigned)s_client->port);
        } else {
            int n = 0;
            net_mutex_lock(&s_client->disc_mtx);
            n = s_client->discovered_count;
            net_mutex_unlock(&s_client->disc_mtx);
            if (n > 0) {
                snprintf(buf, len, "Client mode: %d server(s) found - select one", n);
            } else {
                snprintf(buf, len, "Client mode: scanning for servers on the LAN...");
            }
        }
        return;
    }
    if (app && app->net_status[0]) {
        snprintf(buf, len, "%s", app->net_status);
        return;
    }
    if (app) {
        if (app->settings.net_mode == GUI_NET_MODE_SERVER) {
            snprintf(buf, len, "Server mode: not active");
            return;
        }
        if (app->settings.net_mode == GUI_NET_MODE_CLIENT) {
            snprintf(buf, len, "Client mode: starting discovery...");
            return;
        }
    }
    if (app && app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT) {
        snprintf(buf, len, "Monitor backend pending (no RF fallback)");
        return;
    }
    snprintf(buf, len, "Local (no network)");
}

/* -------------------------------------------------------------------------
 * Server: slow stream. A client on a link slower than the capture gets the
 * whole RF stream late: what it has not been sent yet goes to spool files
 * on the server (gui_net_fanout.c), and its audio is held back with it.
 *
 * Overrides, all optional:
 *   MISRC_NET_SPOOL_DIR           folder for the spool files; empty = no spool
 *   MISRC_NET_SPOOL_MAX_GB        size cap of the spool (default: none)
 *   MISRC_NET_SPOOL_KEEP_FREE_GB  free space left on that disk (default 5)
 *   MISRC_NET_RF_LIMIT_MBIT       ceiling for one RF stream, in Mbit/s
 * ------------------------------------------------------------------------- */

#define NET_GIB ((uint64_t)1024 * 1024 * 1024)
#define NET_SPOOL_KEEP_FREE_DEFAULT_GB 5u
#define NET_AUDIO_SPOOL_SEGMENT_BYTES ((size_t)16 * 1024 * 1024)
/* A stream that takes no byte for this long is cut: the peer is gone. A late
 * stream may pause for longer, its data is safe in the spool meanwhile. */
#define NET_STREAM_STALL_MS       5000
#define NET_STREAM_LATE_STALL_MS  30000
#define NET_RF_SEND_BYTES    ((size_t)1024 * 1024)
#define NET_AUDIO_SEND_BYTES ((size_t)64 * 1024)

/* Paced audio ("/baseband?rf=<stream id>") goes out as records, so that the
 * client can put every block into its ring right behind the RF it belongs
 * to, whatever the link does to the two streams:
 *   8 bytes  RF byte position within the capture the block was made at
 *   4 bytes  payload length, 1 .. NET_AUDIO_SEND_BYTES
 *   payload  raw audio
 * Both numbers are little endian. Records leave up to the lead (in RF bytes)
 * ahead of the RF stream; the client holds each one until that RF is in. */
#define NET_AUDIO_RECORD_HEADER   ((size_t)12)
#define NET_AUDIO_RECORD_GATHER   ((size_t)16 * 1024 + NET_AUDIO_RECORD_HEADER)
#define NET_AUDIO_PACE_LEAD_BYTES ((uint64_t)16 * 1024 * 1024)
/* The client does not read paced audio while its RF is on the way, so that
 * stream may stand still for longer than the RF stream itself. */
#define NET_STREAM_HELD_EXTRA_MS  15000

static void net_put_le(uint8_t *p, uint64_t value, size_t bytes) {
    for (size_t i = 0; i < bytes; i++) p[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t net_get_le(const uint8_t *p, size_t bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < bytes; i++) value |= (uint64_t)p[i] << (8 * i);
    return value;
}

/* A whole number from the environment; def when unset or not a number. */
static uint64_t net_env_u64(const char *name, uint64_t def) {
    char *value = file_getenv_utf8(name);
    if (!value) return def;
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(value, &end, 10);
    bool ok = value[0] && end && *end == '\0' && errno == 0;
    free(value);
    return ok ? (uint64_t)parsed : def;
}

#ifndef __ANDROID__
/* mkdir -p. True when the folder exists afterwards. */
static bool net_make_dirs(const char *path) {
    char partial[FILE_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(partial)) return false;
    memcpy(partial, path, len + 1);
    for (size_t i = 1; i <= len; i++) {
#ifdef _WIN32
        bool separator = partial[i] == '/' || partial[i] == '\\';
#else
        bool separator = partial[i] == '/';
#endif
        if (partial[i] != '\0' && !separator) continue;
        char keep = partial[i];
        partial[i] = '\0';
        if (!file_path_info_utf8(partial, NULL, NULL)) (void)file_mkdir_utf8(partial, 0700);
        partial[i] = keep;
    }
    bool is_dir = false;
    return file_path_info_utf8(path, NULL, &is_dir) && is_dir;
}
#endif

/* The spool folder, created if needed. False: no spool, and every client
 * gets the fixed memory queue as before. */
static bool net_spool_dir(char *dir, size_t cap) {
#ifdef __ANDROID__
    (void)dir; (void)cap;
    return false;
#else
    int n = -1;
    char *chosen = file_getenv_utf8("MISRC_NET_SPOOL_DIR");
    if (chosen) {
        if (chosen[0]) n = snprintf(dir, cap, "%s", chosen);
        free(chosen);
        if (n < 0) return false;  /* set and empty: the spool is off */
    } else {
#ifdef _WIN32
        static const char *const bases[] = { "LOCALAPPDATA", "USERPROFILE", "TEMP" };
        static const char *const tails[] = { "\\MISRC\\net-spool",
                                             "\\AppData\\Local\\MISRC\\net-spool",
                                             "\\MISRC\\net-spool" };
        for (unsigned i = 0; i < 3 && n < 0; i++) {
            char *base = file_getenv_utf8(bases[i]);
            if (base && base[0]) n = snprintf(dir, cap, "%s%s", base, tails[i]);
            free(base);
        }
#else
        const char *base = getenv("XDG_CACHE_HOME");
        if (base && base[0] == '/') {
            n = snprintf(dir, cap, "%s/MISRC/net-spool", base);
        } else {
            base = getenv("HOME");
            if (base && base[0]) n = snprintf(dir, cap, "%s/.cache/MISRC/net-spool", base);
        }
#endif
    }
    if (n < 0 || (size_t)n >= cap) return false;
    if (!net_make_dirs(dir)) {
        fprintf(stderr, "[NET] server: spool folder %s cannot be created; slow stream off\n", dir);
        return false;
    }
    return true;
#endif
}

/* Fanout telemetry -> app atomics, so the UI reads them without touching
 * the short-lived server objects. Called with the fanout locked. */
static void server_rf_stats(void *user, const net_fanout_stats_t *st) {
    gui_app_t *app = (gui_app_t *)user;
    atomic_store(&app->net_rf_server_queue_bytes,
                 st->queue_bytes > SIZE_MAX ? SIZE_MAX : (size_t)st->queue_bytes);
    atomic_store(&app->net_rf_server_stream_drops, st->stream_drops);
    atomic_store(&app->net_rf_server_backlog_bytes, st->backlog_bytes);
    atomic_store(&app->net_rf_server_spool_bytes, st->spool_bytes);
    atomic_store(&app->net_rf_server_spool_fault, (int)st->spool_fault);
    atomic_store(&app->net_rf_server_last_drop, (int)st->last_drop);
}

static void server_audio_stats(void *user, const net_fanout_stats_t *st) {
    gui_app_t *app = (gui_app_t *)user;
    atomic_store(&app->net_audio_server_queue_bytes,
                 st->queue_bytes > SIZE_MAX ? SIZE_MAX : (size_t)st->queue_bytes);
    atomic_store(&app->net_audio_server_stream_drops, st->stream_drops);
}

/* Send all of it on a non-blocking socket. Fails when the peer closed or the
 * server stops (-1), or when the peer takes no byte for stall_ms
 * (NET_SEND_STALLED). */
#define NET_SEND_STALLED (-2)
static int net_send_stream(net_sock_t fd, const uint8_t *p, size_t len, int stall_ms,
                           atomic_bool *stop) {
    uint64_t last_progress = get_time_ms();
    while (len > 0) {
#ifdef _WIN32
        int n = send(fd, (const char *)p, len > (size_t)INT32_MAX ? INT32_MAX : (int)len, 0);
        bool retry = n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK;
        if (n == SOCKET_ERROR && !retry) return -1;
#else
        ssize_t n = send(fd, p, len, 0);
        bool retry = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
        if (n < 0 && !retry) return -1;
#endif
        if (!retry && n > 0) {
            p += n;
            len -= (size_t)n;
            last_progress = get_time_ms();
            continue;
        }
        if (atomic_load(stop)) return -1;
        if (get_time_ms() - last_progress > (uint64_t)stall_ms) return NET_SEND_STALLED;
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
        (void)select((int)fd + 1, NULL, &wset, NULL, &tv);
    }
    return 0;
}

/* Optional ceiling for one RF stream (MISRC_NET_RF_LIMIT_MBIT). */
typedef struct {
    uint64_t bytes_per_s;  /* 0: no ceiling */
    uint64_t start_ms;
    uint64_t sent;
} net_rate_cap_t;

static void net_rate_cap_wait(net_rate_cap_t *cap, size_t just_sent, atomic_bool *stop) {
    if (!cap->bytes_per_s) return;
    cap->sent += just_sent;
    for (;;) {
        uint64_t due_ms = cap->sent * 1000u / cap->bytes_per_s;
        uint64_t elapsed = get_time_ms() - cap->start_ms;
        if (elapsed >= due_ms) {
            /* An idle stretch must not turn into a burst afterwards. */
            if (elapsed > due_ms + 200) cap->start_ms += elapsed - due_ms - 200;
            return;
        }
        if (atomic_load(stop)) return;
        uint64_t wait = due_ms - elapsed;
        thrd_sleep_ms(wait > 50 ? 50 : (int)wait);
    }
}

/* True when the peer closed or reset the connection (nothing to read is
 * not an error: these streams only ever carry data one way). */
static bool net_peer_closed(net_sock_t fd) {
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(fd, &rset);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
    int ready = select((int)fd + 1, &rset, NULL, NULL, &tv);
    if (ready <= 0 || !FD_ISSET(fd, &rset)) return false;
    char probe[1];
#ifdef _WIN32
    int n = recv(fd, probe, 1, 0);
    return n == 0 || (n == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK);
#else
    ssize_t n = recv(fd, probe, 1, MSG_PEEK);
    return n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK);
#endif
}

/* -------------------------------------------------------------------------
 * Server: HTTP request handling
 * ------------------------------------------------------------------------- */

/* Build /stats JSON into buf. Reads gui_app_t atomics + selected device.
 * New fields go at the end: an older client reads the first 1 KiB only. */
static void server_build_stats(net_server_t *srv, char *buf, size_t len) {
    gui_app_t *app = srv->app;
    int state = 0;
    if (app->is_recording) state = 2;
    else if (app->is_capturing) state = 1;
    uint32_t sr = atomic_load(&app->sample_rate);
    uint64_t total = atomic_load(&app->total_samples);
    uint32_t frames = atomic_load(&app->frame_count);
    uint32_t errors = atomic_load(&app->error_count);
    int sel = app->selected_device;
    int dcount = app->device_count;
    char dname[80] = "none";
    int dtype = -1;
    if (sel >= 0 && sel < dcount) {
        snprintf(dname, sizeof(dname), "%s", app->devices[sel].name);
        dtype = (int)app->devices[sel].type;
    }
    /* Audio frame size: the capture callback pads 24-bit/4ch to 12 bytes.
     * Report 12 so clients can re-frame /baseband correctly. */
    int audio_frame = 12;
    /* Byte counts per capture: a client compares them with what it received
     * to tell a complete stream from a cut one, and to show how far behind
     * a late stream is. */
    net_fanout_stats_t rf, audio;
    net_fanout_get_stats(srv->rf, &rf);
    net_fanout_get_stats(srv->audio, &audio);
    snprintf(buf, len,
        "{\"state\":%d,\"sample_rate\":%u,\"total_samples\":%llu,"
        "\"frames\":%u,\"errors\":%u,\"selected_device\":%d,"
        "\"device_count\":%d,\"device_name\":\"%s\",\"device_type\":%d,"
        "\"audio_frame_bytes\":%d,\"capture_boundaries\":true,"
        "\"rf_fanout_queue_bytes\":%zu,\"audio_fanout_queue_bytes\":%zu,"
        "\"rf_fanout_stream_drops\":%llu,\"audio_fanout_stream_drops\":%llu,"
        "\"rf_spool\":%s,"
        "\"rf_capture_id\":%llu,\"rf_capture_bytes\":%llu,"
        "\"rf_ended_capture_id\":%llu,\"rf_ended_capture_bytes\":%llu,"
        "\"audio_ended_capture_id\":%llu,\"audio_ended_capture_bytes\":%llu,"
        "\"rf_fanout_backlog_bytes\":%llu,\"rf_fanout_spool_bytes\":%llu,"
        "\"rf_fanout_spool_fault\":%d,\"rf_fanout_last_drop\":%d}",
        state, (unsigned)sr, (unsigned long long)total,
        (unsigned)frames, (unsigned)errors, sel,
        dcount, dname, dtype, audio_frame,
        atomic_load(&app->net_rf_server_queue_bytes),
        atomic_load(&app->net_audio_server_queue_bytes),
        (unsigned long long)atomic_load(&app->net_rf_server_stream_drops),
        (unsigned long long)atomic_load(&app->net_audio_server_stream_drops),
        net_fanout_spool_enabled(srv->rf) ? "true" : "false",
        (unsigned long long)rf.capture_id, (unsigned long long)rf.capture_bytes,
        (unsigned long long)rf.ended_capture_id, (unsigned long long)rf.ended_capture_bytes,
        (unsigned long long)audio.ended_capture_id,
        (unsigned long long)audio.ended_capture_bytes,
        (unsigned long long)rf.backlog_bytes, (unsigned long long)rf.spool_bytes,
        (int)rf.spool_fault, (int)rf.last_drop);
}

static void server_build_devices(gui_app_t *app, char *buf, size_t len) {
    size_t off = 0;
    off += (size_t)snprintf(buf + off, len - off, "{\"count\":%d,\"selected\":%d,\"devices\":[",
                            app->device_count, app->selected_device);
    for (int i = 0; i < app->device_count && off + 64 < len; i++) {
        const device_info_t *d = &app->devices[i];
        off += (size_t)snprintf(buf + off, len - off,
            "%s{\"index\":%d,\"type\":%d,\"name\":\"%s\"}",
            (i ? "," : ""), i, (int)d->type, d->name);
    }
    if (off < len - 2) {
        buf[off++] = ']';
        buf[off++] = '}';
        buf[off] = '\0';
    } else if (len > 0) {
        buf[len - 1] = '\0';
    }
}

static void server_build_controls(gui_app_t *app, char *buf, size_t len) {
    snprintf(buf, len,
        "{\"misrc_mode\":%s,\"rf_bits_a\":%u,\"rf_bits_b\":%u,"
        "\"cxadc_tenbit_a\":%s,\"cxadc_tenbit_b\":%s,"
        "\"resample_a\":%s,\"resample_b\":%s,"
        "\"resample_rate_a\":%.1f,\"resample_rate_b\":%.1f,"
        "\"use_flac\":%s,\"flac_level\":%d}",
        app->settings.misrc_mode ? "true" : "false",
        (unsigned)app->settings.rf_bits_a, (unsigned)app->settings.rf_bits_b,
        app->settings.cxadc_tenbit_mode_card[0] ? "true" : "false",
        app->settings.cxadc_tenbit_mode_card[1] ? "true" : "false",
        app->settings.enable_resample_a ? "true" : "false",
        app->settings.enable_resample_b ? "true" : "false",
        app->settings.resample_rate_a, app->settings.resample_rate_b,
        app->settings.use_flac ? "true" : "false",
        app->settings.flac_level);
}

/* Parse an integer query arg like "?N" or "?on=1" from the URI. Returns the
 * integer found, or def. The reference splits on '&'; we only need one arg. */
static int server_parse_arg(const char *uri_after_path, const char *key, int def) {
    if (!uri_after_path) return def;
    /* uri_after_path points at the char after '?'. Look for key= or a bare number. */
    const char *p = uri_after_path;
    if (key && key[0]) {
        size_t klen = strlen(key);
        while (p && *p) {
            if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
                return atoi(p + klen + 1);
            }
            p = strchr(p, '&');
            if (!p) break;
            p++;
        }
        return def;
    }
    /* Bare numeric arg (e.g. /device?2). */
    return atoi(p);
}

/* An unsigned 64-bit query arg ("?rf=123"); 0 when absent. */
static uint64_t server_parse_u64(const char *query, const char *key) {
    size_t klen = strlen(key);
    for (const char *p = query; p && *p; ) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=')
            return (uint64_t)strtoull(p + klen + 1, NULL, 10);
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

/* Split URI into path + query (in-place in a local copy). */
static void server_handle_request(net_server_t *srv, net_sock_t fd, const char *method, char *uri) {
    gui_app_t *app = srv->app;
    if (0 != strcmp(method, "GET")) {
        net_send_str(fd, "HTTP/1.0 405 Method Not Allowed\r\n\r\n");
        return;
    }
    char *query = strchr(uri, '?');
    if (query) *query++ = '\0';

    if (strcmp(uri, "/") == 0 || strcmp(uri, "/version") == 0) {
        char body[128];
        snprintf(body, sizeof(body), "MISRC %s\r\n", MIRSC_TOOLS_VERSION);
        char hdr[128];
        snprintf(hdr, sizeof(hdr),
            "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n\r\n",
            strlen(body));
        net_send_str(fd, hdr);
        net_send_str(fd, body);
        return;
    }
    if (strcmp(uri, "/stats") == 0) {
        char json[1280];
        server_build_stats(srv, json, sizeof(json));
        char hdr[160];
        snprintf(hdr, sizeof(hdr),
            "HTTP/1.0 200 OK\r\nContent-Type: text/json\r\nContent-Length: %zu\r\n\r\n",
            strlen(json));
        net_send_str(fd, hdr);
        net_send_str(fd, json);
        return;
    }
    if (strcmp(uri, "/devices") == 0) {
        char *json = (char *)malloc(8192);
        if (!json) { net_send_str(fd, "HTTP/1.0 500 Internal Error\r\n\r\n"); return; }
        server_build_devices(app, json, 8192);
        char hdr[160];
        snprintf(hdr, sizeof(hdr),
            "HTTP/1.0 200 OK\r\nContent-Type: text/json\r\nContent-Length: %zu\r\n\r\n",
            strlen(json));
        net_send_str(fd, hdr);
        net_send_str(fd, json);
        free(json);
        return;
    }
    if (strcmp(uri, "/controls") == 0) {
        char json[512];
        server_build_controls(app, json, sizeof(json));
        char hdr[160];
        snprintf(hdr, sizeof(hdr),
            "HTTP/1.0 200 OK\r\nContent-Type: text/json\r\nContent-Length: %zu\r\n\r\n",
            strlen(json));
        net_send_str(fd, hdr);
        net_send_str(fd, json);
        return;
    }
    if (strcmp(uri, "/start") == 0) {
        gui_net_server_request_capture(app, true);
        net_send_str(fd, "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nstart requested\r\n");
        return;
    }
    if (strcmp(uri, "/stop") == 0) {
        gui_net_server_request_capture(app, false);
        net_send_str(fd, "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nstop requested\r\n");
        return;
    }
    if (strcmp(uri, "/record") == 0) {
        int on = server_parse_arg(query, "on", 1);
#ifdef __ANDROID__
        atomic_fetch_or(&s_android_server_record,
                        on ? ANDROID_SERVER_RECORD_ON : ANDROID_SERVER_RECORD_OFF);
#else
        if (on) atomic_store(&app->net_cmd_record_on, true);
        else atomic_store(&app->net_cmd_record_off, true);
#endif
        const char *msg = on ? "record on requested\r\n" : "record off requested\r\n";
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n\r\n", strlen(msg));
        net_send_str(fd, hdr);
        net_send_str(fd, msg);
        return;
    }
    if (strcmp(uri, "/device") == 0) {
        int n = server_parse_arg(query, NULL, 0);
        if (gui_net_server_request_device(app, n, false, GUI_NET_DEVICE_EPOCH_NONE)) {
            net_send_str(fd, "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\ndevice select requested\r\n");
        } else {
            net_send_str(fd, "HTTP/1.0 409 Conflict\r\nContent-Type: text/plain\r\n\r\ndevice list changed\r\n");
        }
        return;
    }
    if (strcmp(uri, "/rf") == 0 || strcmp(uri, "/baseband") == 0) {
        const bool is_rf = uri[1] == 'r';
        net_fanout_t *f = is_rf ? srv->rf : srv->audio;
        atomic_int *ctr = is_rf ? &srv->rf_clients : &srv->audio_clients;
        net_fanout_sub_options_t options = {0};
        uint64_t rf_base = 0;
        if (is_rf) {
            /* "/rf?spool=1": this client takes the stream late if its link
             * is slower than the capture. Others keep the memory queue. */
            options.allow_spool = server_parse_arg(query, "spool", 0) == 1;
        } else {
            /* "/baseband?rf=<stream id>": audio for that RF stream, sent
             * only as far as the RF has gone out (plus the lead), so both
             * are equally late; as records, see NET_AUDIO_RECORD_HEADER. */
            uint64_t rf_stream = server_parse_u64(query, "rf");
            if (rf_stream) {
                options.pace = net_fanout_pace_acquire(srv->rf, rf_stream);
                if (!options.pace) {
                    net_send_str(fd, "HTTP/1.0 409 Conflict\r\nContent-Type: text/plain\r\n\r\n"
                                     "RF stream not found\r\n");
                    return;
                }
                options.allow_spool = true;
                options.pace_lead = NET_AUDIO_PACE_LEAD_BYTES;
                rf_base = net_fanout_pace_base(options.pace);
            }
        }
        const bool paced = options.pace != NULL;
        net_fanout_sub_info_t info = {0};
        net_fanout_sub_t *sub = net_fanout_subscribe(f, &options, &info);
        net_fanout_pace_release(options.pace);
        if (!sub) return;
        const bool late = options.allow_spool && net_fanout_spool_enabled(f);
        char header[320];
        snprintf(header, sizeof(header),
                 "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n"
                 "X-MISRC-Capture-Id: %" PRIu64 "\r\n"
                 "X-MISRC-Stream-Offset: %" PRIu64 "\r\n"
                 "X-MISRC-Stream-Id: %" PRIu64 "\r\n"
                 "%s%s\r\n",
                 info.capture_id, info.stream_offset, info.stream_id,
                 late ? "X-MISRC-Spool: 1\r\n" : "",
                 paced ? "X-MISRC-Paced: 1\r\n" : "");
        const size_t cap = is_rf ? NET_RF_SEND_BYTES : NET_AUDIO_SEND_BYTES;
        uint8_t *buf = (uint8_t *)malloc(cap);
        if (!buf || net_send_str(fd, header) != 0) {
            net_fanout_unsubscribe(sub);
            free(buf);
            return;
        }
        atomic_fetch_add(ctr, 1);
        net_rate_cap_t rate = {0};
        if (is_rf) {
            rate.bytes_per_s = net_env_u64("MISRC_NET_RF_LIMIT_MBIT", 0) * 125000u;
            rate.start_ms = get_time_ms();
        }
        const int stall_ms = (late ? NET_STREAM_LATE_STALL_MS : NET_STREAM_STALL_MS) +
                             (paced ? NET_STREAM_HELD_EXTRA_MS : 0);
        (void)net_set_nonblocking(fd);
        if (!is_rf) net_set_nodelay(fd);
        size_t have = 0;  /* paced: records gathered for one send */
        int sent = 0;
        for (;;) {
            ssize_t n;
            if (paced) {
                /* The first record is waited for; whatever else is ready
                 * goes out with it. */
                uint64_t stamp = 0;
                n = net_fanout_read_block(sub, buf + have + NET_AUDIO_RECORD_HEADER,
                                          cap - have - NET_AUDIO_RECORD_HEADER,
                                          have ? 0 : 1000, &stamp);
                if (n > 0) {
                    net_put_le(buf + have, stamp > rf_base ? stamp - rf_base : 0, 8);
                    net_put_le(buf + have + 8, (uint64_t)n, 4);
                    have += NET_AUDIO_RECORD_HEADER + (size_t)n;
                    if (cap - have >= NET_AUDIO_RECORD_GATHER) continue;
                }
                if (have) {
                    sent = net_send_stream(fd, buf, have, stall_ms, &srv->stop_flag);
                    if (sent != 0) break;
                    have = 0;
                    if (n >= 0) continue;
                }
            } else {
                n = net_fanout_read(sub, buf, cap, 1000);
                if (n > 0) {
                    sent = net_send_stream(fd, buf, (size_t)n, stall_ms, &srv->stop_flag);
                    if (sent != 0) break;
                    net_rate_cap_wait(&rate, (size_t)n, &srv->stop_flag);
                    continue;
                }
            }
            if (n < 0) break;
            /* No data for 1s; probe the socket so a disconnected client
             * is detected even when the server has no data to push
             * (standby/idle feed). Without this the /rf thread lingered
             * forever holding the subscription until a hard app close. */
            if (net_peer_closed(fd)) break;
        }
        if (sent == NET_SEND_STALLED) {
            /* What this client has not been sent yet is given up with the stream. */
            fprintf(stderr, "[NET] server: %s client took no data for %d s; stream closed\n",
                    uri, stall_ms / 1000);
        }
        net_fanout_unsubscribe(sub);
        free(buf);
        atomic_fetch_sub(ctr, 1);
        return;
    }
    net_send_str(fd, "HTTP/1.0 404 Not Found\r\n\r\n");
}

/* Per-client thread: read one request, serve it, close. For /rf and
 * /baseband this thread lives until the client disconnects. */
typedef struct {
    gui_app_t *app;
    net_sock_t fd;
    net_server_t *srv;
} net_server_client_ctx_t;

static int server_client_thread(void *arg) {
    net_server_client_ctx_t *c = (net_server_client_ctx_t *)arg;
    gui_app_t *app = c->app;
    net_sock_t fd = c->fd;
    net_server_t *srv = c->srv;
    free(c);

    net_set_timeouts(fd, 5000, 5000);
    char buf[16384];
    int len = net_read_headers(fd, buf, sizeof(buf));
    if (len <= 0) {
        net_close(fd);
        goto done;
    }
    if (strncmp(buf, "GET /monitor/", 13) == 0) {
        bool socket_transferred = gui_monitor_server_handle_request((uintptr_t)fd, app, buf);
        if (!socket_transferred) net_close(fd);
        goto done;
    }
    char method[8] = {0};
    char uri[256] = {0};
    int v1 = 0, v2 = 0;
    if (4 != sscanf(buf, "%7s %255s HTTP/%d.%d", method, uri, &v1, &v2)) {
        net_send_str(fd, "HTTP/1.0 400 Bad Request\r\n\r\n");
        net_close(fd);
        goto done;
    }
    server_handle_request(srv, fd, method, uri);
    net_close(fd);
done:
    atomic_fetch_sub(&srv->active_workers, 1);
    return 0;
}

static int server_listen_thread(void *arg) {
    net_server_t *srv = (net_server_t *)arg;
    gui_app_t *app = srv->app;
    /* Non-blocking accept loop: select() with a short timeout so this thread
     * checks stop_flag frequently and thrd_join() returns within ~200ms on
     * server_stop(). A blocking accept() would never wake from close() alone
     * on POSIX (the thread holds its own fd reference), freezing the UI. */
    net_set_nonblocking(srv->listen_fd);
    while (!atomic_load(&srv->stop_flag)) {
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(srv->listen_fd, &rset);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;  /* 200ms */
        int sr = select((int)srv->listen_fd + 1, &rset, NULL, NULL, &tv);
        if (sr <= 0) {
            /* timeout (sr==0) or error: re-check stop_flag and loop */
            continue;
        }
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        net_sock_t cfd = accept(srv->listen_fd, (struct sockaddr *)&caddr, &clen);
        if (!net_sock_valid(cfd)) {
            if (atomic_load(&srv->stop_flag)) break;
            continue;
        }
        net_server_client_ctx_t *c = (net_server_client_ctx_t *)malloc(sizeof(*c));
        if (!c) { net_close(cfd); continue; }
        c->app = app;
        c->fd = cfd;
        c->srv = srv;
        atomic_fetch_add(&srv->active_workers, 1);
        thrd_t t;
        if (thrd_create(&t, server_client_thread, c) != thrd_success) {
            atomic_fetch_sub(&srv->active_workers, 1);
            net_close(cfd);
            free(c);
            continue;
        }
        net_thread_detach(&t);
    }
    return 0;
}

/* UDP discovery beacon: broadcast "MISRC\n<tcpport>\n<hostname>" every 2s to
 * NET_DISCOVERY_PORT so clients on the LAN can list and select this server
 * without typing host:port. */
static int server_beacon_thread(void *arg) {
    net_server_t *srv = (net_server_t *)arg;
    net_sock_t fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (!net_sock_valid(fd)) return 0;
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char *)&bcast, sizeof(bcast));
    char name[128] = {0};
    gethostname(name, sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    char pkt[256], monitor_pkt[256];
    int plen = snprintf(pkt, sizeof(pkt), "MISRC\n%u\n%s", (unsigned)srv->port, name);
    int mlen = snprintf(monitor_pkt, sizeof(monitor_pkt), "MISRC-M\n%u\n%s",
                        (unsigned)srv->port, name);
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    dst.sin_port = htons(NET_DISCOVERY_PORT);
    while (!atomic_load(&srv->beacon_stop)) {
        sendto(fd, pkt, plen, 0, (struct sockaddr *)&dst, sizeof(dst));
        /* Each client mode sees only its own marker, same TCP destination. */
        sendto(fd, monitor_pkt, mlen, 0, (struct sockaddr *)&dst, sizeof(dst));
        /* Sleep 2s in 100ms slices so beacon_stop is seen promptly on stop. */
        for (int i = 0; i < 20 && !atomic_load(&srv->beacon_stop); i++) {
            thrd_sleep_ms(100);
        }
    }
    net_close(fd);
    return 0;
}

/* Before any thread uses it. */
static void server_free(net_server_t *srv) {
    net_fanout_destroy(srv->rf);
    net_fanout_destroy(srv->audio);
    free(srv);
}

static int server_start(gui_app_t *app, uint16_t port) {
    if (s_server) return 0;
    net_server_t *srv = (net_server_t *)calloc(1, sizeof(*srv));
    if (!srv) return -1;
    srv->app = app;
    srv->port = port;
    srv->listen_fd = NET_INVALID_SOCKET;
    atomic_store(&srv->running, false);
    atomic_store(&srv->stop_flag, false);
    atomic_store(&srv->rf_clients, 0);
    atomic_store(&srv->audio_clients, 0);
    atomic_store(&srv->active_workers, 0);
    atomic_store(&srv->beacon_stop, false);
    atomic_store(&app->net_rf_server_stream_drops, 0);
    atomic_store(&app->net_rf_server_queue_bytes, 0);
    atomic_store(&app->net_audio_server_stream_drops, 0);
    atomic_store(&app->net_audio_server_queue_bytes, 0);
    atomic_store(&app->net_rf_server_backlog_bytes, 0);
    atomic_store(&app->net_rf_server_spool_bytes, 0);
    atomic_store(&app->net_rf_server_spool_fault, 0);
    atomic_store(&app->net_rf_server_last_drop, 0);
    char spool_dir[FILE_PATH_MAX];
    const bool spool = net_spool_dir(spool_dir, sizeof(spool_dir));
    uint64_t keep_free_gb = net_env_u64("MISRC_NET_SPOOL_KEEP_FREE_GB", NET_SPOOL_KEEP_FREE_DEFAULT_GB);
    uint64_t max_gb = net_env_u64("MISRC_NET_SPOOL_MAX_GB", 0);
    if (keep_free_gb > UINT64_MAX / NET_GIB) keep_free_gb = UINT64_MAX / NET_GIB;
    if (max_gb > UINT64_MAX / NET_GIB) max_gb = UINT64_MAX / NET_GIB;
    net_fanout_config_t rf_config = {
        .name = "RF",
        .capture_id = net_next_capture_id(),
        .queue_limit_bytes = GUI_NET_RF_QUEUE_LIMIT_BYTES,
        .spool_dir = spool ? spool_dir : NULL,
        .spool_max_bytes = max_gb * NET_GIB,
        .spool_keep_free_bytes = keep_free_gb * NET_GIB,
        .on_stats = server_rf_stats,
        .user = app,
    };
    net_fanout_config_t audio_config = rf_config;
    audio_config.name = "Audio";
    audio_config.queue_limit_bytes = GUI_NET_AUDIO_QUEUE_LIMIT_BYTES;
    audio_config.spool_segment_bytes = NET_AUDIO_SPOOL_SEGMENT_BYTES;
    audio_config.on_stats = server_audio_stats;
    srv->rf = net_fanout_create(&rf_config);
    srv->audio = net_fanout_create(&audio_config);
    if (!srv->rf || !srv->audio) {
        fprintf(stderr, "[NET] server: stream queues could not be created\n");
        server_free(srv);
        return -1;
    }

    srv->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (!net_sock_valid(srv->listen_fd)) {
        fprintf(stderr, "[NET] server: socket() failed\n");
        server_free(srv);
        return -1;
    }
    int reuse = 1;
    setsockopt(srv->listen_fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    if (bind(srv->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[NET] server: bind(:%u) failed\n", (unsigned)port);
        net_close(srv->listen_fd);
        server_free(srv);
        return -1;
    }
    if (listen(srv->listen_fd, 16) < 0) {
        fprintf(stderr, "[NET] server: listen() failed\n");
        net_close(srv->listen_fd);
        server_free(srv);
        return -1;
    }
    if (thrd_create(&srv->listen_thread, server_listen_thread, srv) != thrd_success) {
        net_close(srv->listen_fd);
        server_free(srv);
        return -1;
    }
    atomic_store(&srv->running, true);
    /* Start the UDP discovery beacon so clients can find us. */
    if (thrd_create(&srv->beacon_thread, server_beacon_thread, srv) != thrd_success) {
        fprintf(stderr, "[NET] server: beacon thread failed (non-fatal)\n");
    }
    s_server = srv;
    atomic_store(&s_server_capture_tap, srv);
    app->net_state = srv;
    atomic_store(&app->net_connected, true);
    fprintf(stderr, "[NET] server listening on :%u\n", (unsigned)port);
    if (net_fanout_spool_enabled(srv->rf)) {
        fprintf(stderr, "[NET] server: slow stream spool in %s (keeps %llu GiB free%s)\n",
                spool_dir, (unsigned long long)keep_free_gb, max_gb ? ", size cap set" : "");
    } else {
        fprintf(stderr, "[NET] server: slow stream off (no spool folder)\n");
    }
    return 0;
}

static void server_stop(net_server_t *srv, bool rebind) {
#ifndef __ANDROID__
    (void)rebind;
#endif
    if (!srv) return;
    server_capture_tap_withdraw();
    atomic_store(&srv->stop_flag, true);
    atomic_store(&srv->running, false);
    atomic_store(&srv->beacon_stop, true);
    /* Stop live /rf streams BEFORE freeing their shared queue. */
    net_fanout_shutdown(srv->rf);
    net_fanout_shutdown(srv->audio);
    if (net_sock_valid(srv->listen_fd)) {
        /* shutdown() wakes any blocking select()/accept() on this socket in
         * addition to the non-blocking loop, then close(). */
#ifdef _WIN32
        shutdown(srv->listen_fd, 2 /* SD_BOTH */);
#else
        shutdown(srv->listen_fd, SHUT_RDWR);
#endif
        net_close(srv->listen_fd);
        srv->listen_fd = NET_INVALID_SOCKET;
    }
    thrd_join(srv->listen_thread, NULL);
    thrd_join(srv->beacon_thread, NULL);
    /* Accepted client threads are detached. Wait until all handlers have
     * exited before destroying the queues or the server they reference. */
    while (atomic_load(&srv->active_workers) != 0) {
        thrd_sleep_ms(10);
    }
    net_fanout_destroy(srv->rf);
    net_fanout_destroy(srv->audio);
    if (srv->app) {
        atomic_store(&srv->app->net_connected, false);
        srv->app->net_state = NULL;
    }
    free(srv);
    s_server = NULL;
#ifdef __ANDROID__
    /* No old listener can post after its workers exit. Preserve an accepted
     * Stop on a port-only rebind because the same local capture remains live. */
    uint_fast64_t commands = atomic_exchange(&s_android_server_control, 0u);
    if (rebind && (commands & ANDROID_SERVER_STOP))
        atomic_store(&s_android_rebind_stop, true);
    atomic_store(&s_android_server_record, 0u);
    s_android_start_bound = false;
#endif
}

/* -------------------------------------------------------------------------
 * Client: HTTP helper (one short request), then the worker + pump threads.
 * ------------------------------------------------------------------------- */

/* Connect TCP to host:port with a bounded timeout. Non-blocking connect +
 * select() so an unreachable host does not block the caller for the full TCP
 * timeout (tens of seconds). Returns a blocking socket with SO_RCVTIMEO /
 * SO_SNDTIMEO set so later recv/send calls also cannot hang forever. */
#define NET_CONNECT_TIMEOUT_MS 300
#define NET_IO_TIMEOUT_MS      500
/* After a complete RF stream: how long its last audio may take to arrive. */
#define NET_CLIENT_AUDIO_TAIL_MS 3000

static net_sock_t client_connect(const char *host, uint16_t port) {
    net_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (!net_sock_valid(fd)) return NET_INVALID_SOCKET;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        /* Not a dotted-quad; resolve hostname. */
        struct hostent *he = gethostbyname(host);
        if (!he || he->h_addrtype != AF_INET) {
            net_close(fd);
            return NET_INVALID_SOCKET;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }
    net_set_nonblocking(fd);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0) {
#ifdef _WIN32
        int err = (int)WSAGetLastError();
        /* WSAEWOULDBLOCK == 10035; any other error is fatal here. */
        if (err != 10035) { net_close(fd); return NET_INVALID_SOCKET; }
#else
        if (errno != EINPROGRESS) { net_close(fd); return NET_INVALID_SOCKET; }
#endif
        /* Wait for the socket to become writable (connect completes) up to
         * NET_CONNECT_TIMEOUT_MS, so we don't block the UI thread on stop. */
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        struct timeval tv;
        tv.tv_sec = NET_CONNECT_TIMEOUT_MS / 1000;
        tv.tv_usec = (NET_CONNECT_TIMEOUT_MS % 1000) * 1000L;
        int sr = select((int)fd + 1, NULL, &wset, NULL, &tv);
        if (sr <= 0) { net_close(fd); return NET_INVALID_SOCKET; }
        /* Verify the connect actually succeeded (no SO_ERROR). */
        int soerr = 0;
        socklen_t solen = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &solen) != 0 || soerr != 0) {
            net_close(fd);
            return NET_INVALID_SOCKET;
        }
    }
    net_set_blocking(fd);
    net_set_timeouts(fd, NET_IO_TIMEOUT_MS, NET_IO_TIMEOUT_MS);
    return fd;
}

/* Send "GET <path> HTTP/1.0\r\n\r\n", read headers + full body into body_out
 * (up to body_cap). HTTP/1.0 closes the connection at EOF, so keep reading
 * until recv returns 0 (EOF) or the body buffer is full. Returns 0 on
 * success, -1 on error. body_len receives the number of body bytes stored
 * (excluding the NUL terminator). */
static int client_get(const char *host, uint16_t port, const char *path,
                      char *body_out, size_t body_cap, size_t *body_len) {
    net_sock_t fd = client_connect(host, port);
    if (!net_sock_valid(fd)) return -1;
    char req[512];
    snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", path, host);
    if (net_send_str(fd, req) != 0) { net_close(fd); return -1; }
    /* Read into a header buffer until we find the end-of-headers marker. */
    char hbuf[2048];
    size_t total = 0;
    int got_headers = 0;
    size_t body_off = 0;
    while (total < sizeof(hbuf) - 1) {
#ifdef _WIN32
        int n = recv(fd, hbuf + total, (int)(sizeof(hbuf) - 1 - total), 0);
        if (n == SOCKET_ERROR || n == 0) break;
        total += (size_t)n;
#else
        ssize_t n = recv(fd, hbuf + total, sizeof(hbuf) - 1 - total, 0);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
        total += (size_t)n;
#endif
        hbuf[total] = '\0';
        char *eoh = strstr(hbuf, "\r\n\r\n");
        if (eoh) {
            got_headers = 1;
            body_off = (size_t)(eoh + 4 - hbuf);
            break;
        }
    }
    int rc = -1;
    if (got_headers &&
        (strncmp(hbuf, "HTTP/1.0 200", 12) == 0 || strncmp(hbuf, "HTTP/1.1 200", 12) == 0)) {
        /* Copy any body bytes that arrived with the headers, then keep
         * reading until EOF (HTTP/1.0 closes the socket) so the full body
         * is captured - a small JSON body often arrives in a later TCP
         * packet than the headers, and the old code returned an empty
         * body in that case. */
        size_t have = total - body_off;
        if (body_out && body_cap) {
            size_t copy = (have < body_cap) ? have : body_cap - 1;
            memcpy(body_out, hbuf + body_off, copy);
            size_t body_total = copy;
            while (body_total < body_cap - 1) {
#ifdef _WIN32
                int n = recv(fd, body_out + body_total, (int)(body_cap - 1 - body_total), 0);
                if (n == SOCKET_ERROR) break;
                if (n == 0) break;  /* EOF: full body received */
                body_total += (size_t)n;
#else
                ssize_t n = recv(fd, body_out + body_total, body_cap - 1 - body_total, 0);
                if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
                body_total += (size_t)n;
#endif
            }
            body_out[body_total] = '\0';
            if (body_len) *body_len = body_total;
        }
        rc = 0;
    }
    net_close(fd);
    return rc;
}

/* Tiny JSON field extractors for the mirror. */
static int json_int(const char *j, const char *key, int def) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(j, pat);
    if (!p) return def;
    return atoi(p + strlen(pat));
}

static uint64_t json_uint64(const char *j, const char *key, uint64_t def) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *pos = strstr(j, pat);
    if (!pos) return def;
    return (uint64_t)strtoull(pos + strlen(pat), NULL, 10);
}

static void json_str(const char *j, const char *key, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(j, pat);
    if (!p) return;
    p += strlen(pat);
    const char *e = strchr(p, '"');
    if (!e) return;
    size_t n = (size_t)(e - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}

static bool json_bool(const char *j, const char *key, bool def) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(j, pat);
    if (!p) return def;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    return (strncmp(p, "true", 4) == 0);
}

/* stream_mtx held. Revocation and final ring publication are serialized so
 * a delayed old PCM packet cannot enter the ring after a new RF epoch. */
static void client_revoke_streams_locked(net_client_t *cli) {
    atomic_store(&cli->audio_stream_live, false);
    atomic_store(&cli->app->net_rf_client_stream_live, false);
    cli->rf_capture_id = 0;
    cli->rf_stream_id = 0;
    cli->audio_rx_live = false;
    atomic_fetch_add(&cli->source_boundary, 1);
    /* Audio held for RF of the old streams (client_pump_release_record),
     * RF waiting for their audio (client_rf_audio_gate). */
    net_cond_broadcast(&cli->stream_cond);
}

/* An unsigned header value ("\r\nName: 123"); false when it is absent. */
static bool client_header_u64(const char *headers, const char *name, uint64_t *value) {
    char pat[64];
    int n = snprintf(pat, sizeof(pat), "\r\n%s: ", name);
    if (n < 0 || (size_t)n >= sizeof(pat)) return false;
    const char *p = strstr(headers, pat);
    if (!p) return false;
    *value = (uint64_t)strtoull(p + n, NULL, 10);
    return true;
}

/* A server with the disk spool holds whatever this client cannot take yet,
 * so a full ring pauses the socket instead of dropping the block. False:
 * the stream was stopped or revoked while waiting. */
static bool client_wait_ring_space(net_client_t *cli, buffer_id_t id, size_t bytes,
                                   uint_fast64_t boundary) {
    buffer_manager_t *buffers = &cli->app->buffers;
    const size_t size = buffers->buffers[id].buffer_size;
    if (bytes > size) return true;  /* can never fit: the write reports it */
    while (size - bufmgr_fill_level(buffers, id) < bytes) {
        if (atomic_load(&cli->pump_stop) ||
            boundary != atomic_load(&cli->source_boundary)) return false;
        if (!bufmgr_wait_space(buffers, id, 5)) thrd_sleep_ms(1);
    }
    return true;
}

/* The stream closed. It was complete when the capture it belongs to has
 * ended on the server and its byte count equals what arrived here; anything
 * else (a cut stream, a server that is gone, an older server) is a loss. */
static bool client_stream_complete(net_client_t *cli, bool is_audio, uint64_t capture_id,
                                   uint64_t end_bytes) {
    char stats[2048];
    if (!capture_id ||
        client_get(cli->host, cli->port, "/stats", stats, sizeof(stats), NULL) != 0) return false;
    uint64_t ended_id = json_uint64(stats, is_audio ? "audio_ended_capture_id"
                                                    : "rf_ended_capture_id", 0);
    uint64_t ended_bytes = json_uint64(stats, is_audio ? "audio_ended_capture_bytes"
                                                       : "rf_ended_capture_bytes", UINT64_MAX);
    return ended_id == capture_id && ended_bytes == end_bytes;
}

/* One connected /rf or /baseband stream of a pump. */
typedef struct {
    net_pump_ctx_t *pc;
    uint_fast64_t boundary;
    uint64_t capture_id;      /* 0: an older server */
    uint64_t stream_id;
    uint64_t stream_offset;   /* bytes of the capture before this stream */
    bool held;                /* the server keeps what this client cannot take yet */
    size_t frame;
    uint8_t *inbuf;           /* bytes not in the ring yet */
    size_t in_cap, in_have;
    uint64_t published;       /* bytes of this stream that went into the ring */
    bool audio_gate_off;      /* RF: audio stayed away, not waited for until it is back in front */
    uint64_t audio_gate_since;  /* RF: held back by audio since (ms); 0: not held back */
} net_pump_stream_t;

/* RF waits for its audio, as audio waits for its RF
 * (client_pump_release_record). On a link that keeps up, an audio record can
 * come in after the RF it belongs to, and the recorder takes its start and
 * stop points from both rings as they are at that moment. So RF goes into
 * its ring only as far as audio has arrived for: up to the RF position of
 * the newest record. Never for long: once audio has held RF back for
 * NET_RF_AUDIO_WAIT_MS on end (it stopped, or it comes slower than the RF),
 * RF passes and does not wait again until audio is back in front of it.
 * Returns the bytes (whole frames) that may go in now; *over when the stream
 * is not the current one any more or the pump was stopped. */
#define NET_RF_AUDIO_WAIT_MS 250
static size_t client_rf_audio_gate(net_pump_stream_t *st, size_t aligned, bool *over) {
    net_client_t *cli = st->pc->cli;
    const uint64_t at = st->stream_offset + st->published;
    size_t allowed = aligned;
    net_mutex_lock(&cli->stream_mtx);
    for (;;) {
        if (atomic_load(&cli->pump_stop) ||
            st->boundary != atomic_load(&cli->source_boundary)) {
            *over = true;
            allowed = 0;
            break;
        }
        /* No records (an older server, a device without audio, the audio
         * stream not open yet), or audio is in front. */
        if (!cli->audio_rx_live || cli->audio_rx_stamp >= at + aligned) {
            st->audio_gate_off = false;
            st->audio_gate_since = 0;
            break;
        }
        if (st->audio_gate_off) break;
        const uint64_t now = get_time_ms();
        if (!st->audio_gate_since) st->audio_gate_since = now ? now : 1;
        if (now - st->audio_gate_since >= NET_RF_AUDIO_WAIT_MS) {
            st->audio_gate_off = true;
            break;
        }
        if (cli->audio_rx_stamp > at) {
            size_t part = (size_t)(cli->audio_rx_stamp - at);
            part -= part % st->frame;
            if (part) {
                allowed = part;
                break;
            }
        }
        net_cond_wait_ms(&cli->stream_cond, &cli->stream_mtx, 10);
    }
    net_mutex_unlock(&cli->stream_mtx);
    return allowed;
}

/* Write these whole frames of inbuf into the ring. False: the stream is not
 * the current one any more, or the pump was stopped. */
static bool client_pump_put(net_pump_stream_t *st, size_t aligned) {
    net_pump_ctx_t *pc = st->pc;
    net_client_t *cli = pc->cli;
    gui_app_t *app = cli->app;
    if (st->held && !client_wait_ring_space(cli, pc->buf_id, aligned, st->boundary)) return false;
    uint8_t *out = bufmgr_write_begin(&app->buffers, pc->buf_id, aligned, NULL);
    if (out) memcpy(out, st->inbuf, aligned);
    net_mutex_lock(&cli->stream_mtx);
    bool current = !atomic_load(&cli->pump_stop) &&
        st->boundary == atomic_load(&cli->source_boundary) &&
        (!pc->is_audio || st->capture_id == cli->rf_capture_id);
    if (current && out) {
        bufmgr_write_end(&app->buffers, pc->buf_id, aligned);
        bufmgr_signal_data(&app->buffers, pc->buf_id);
        if (pc->is_audio) atomic_store(&cli->audio_stream_live, true);
        else {
            cli->rf_capture_id = st->capture_id;
            cli->rf_stream_id = st->stream_id;
            atomic_store(&app->net_rf_client_stream_live, true);
        }
        atomic_store(&app->last_callback_time_ms, get_time_ms());
        atomic_store(&app->stream_synced, true);
    }
    if (current && !pc->is_audio) {
        /* The audio pump lets its records in against this position. It
         * moves on for a block the ring refused, too: that RF is gone. */
        st->published += aligned;
        cli->rf_ring_pos = st->stream_offset + st->published;
        net_cond_broadcast(&cli->stream_cond);
    }
    net_mutex_unlock(&cli->stream_mtx);
    if (!current) return false;
    st->in_have -= aligned;
    if (st->in_have) memmove(st->inbuf, st->inbuf + aligned, st->in_have);
    return true;
}

/* Write the whole frames of inbuf into the ring, RF as far as its audio has
 * arrived at a time. False: the stream is not the current one any more, or
 * the pump was stopped. */
static bool client_pump_publish(net_pump_stream_t *st) {
    for (;;) {
        size_t aligned = (st->in_have / st->frame) * st->frame;
        if (!aligned) return true;
        if (!st->pc->is_audio) {
            bool over = false;
            aligned = client_rf_audio_gate(st, aligned, &over);
            if (over) return false;
        }
        if (!client_pump_put(st, aligned)) return false;
    }
}

/* Append stream bytes and publish the frames they complete. */
static bool client_pump_feed(net_pump_stream_t *st, const uint8_t *data, size_t len) {
    while (len > 0) {
        size_t n = st->in_cap - st->in_have;
        if (n > len) n = len;
        memcpy(st->inbuf + st->in_have, data, n);
        st->in_have += n;
        data += n;
        len -= n;
        if (!client_pump_publish(st)) return false;
    }
    return true;
}

/* One record of a paced audio stream (NET_AUDIO_RECORD_HEADER). Its audio
 * was made while the RF went from prev to stamp (byte positions within the
 * capture), so it goes into the ring over that stretch of arriving RF and
 * is all in once the RF ring holds stamp. A recording then finds audio and
 * RF side by side at its start and stop points, as in a local capture,
 * however late or bunched the two streams came over the link. Without a
 * stretch (the first record, a block sent in two parts) it waits for stamp.
 * False: the stream was stopped or revoked. */
static bool client_pump_release_record(net_pump_stream_t *st, const uint8_t *data, size_t len,
                                       uint64_t prev, uint64_t stamp) {
    net_client_t *cli = st->pc->cli;
    size_t done = 0;
    while (done < len) {
        size_t allowed = 0;
        net_mutex_lock(&cli->stream_mtx);
        for (;;) {
            if (atomic_load(&cli->pump_stop) ||
                st->boundary != atomic_load(&cli->source_boundary)) {
                net_mutex_unlock(&cli->stream_mtx);
                return false;
            }
            const uint64_t rf = cli->rf_ring_pos;
            /* RF stream over: every byte of it is in, nothing to wait for. */
            if (rf >= stamp || atomic_load(&cli->rf_stream_ended)) allowed = len;
            else if (rf > prev && stamp > prev)
                allowed = (size_t)((uint64_t)len * (rf - prev) / (stamp - prev));
            if (allowed > done) break;
            net_cond_wait_ms(&cli->stream_cond, &cli->stream_mtx, 20);
        }
        net_mutex_unlock(&cli->stream_mtx);
        if (!client_pump_feed(st, data + done, allowed - done)) return false;
        done = allowed;
    }
    return true;
}

/* Reader of a paced audio stream: bytes in, complete records out. */
typedef struct {
    uint8_t head[NET_AUDIO_RECORD_HEADER];
    size_t head_have;
    uint8_t *data;       /* NET_AUDIO_SEND_BYTES */
    size_t len, have;    /* payload of the record being read */
    uint64_t stamp, prev;
    bool any;            /* a record came before this one */
    uint64_t payload;    /* audio bytes of the records let in so far */
    bool bad;            /* not a record stream */
} net_audio_records_t;

/* False: stopped, revoked, or r->bad. */
static bool client_pump_records(net_pump_stream_t *st, net_audio_records_t *r,
                                const uint8_t *p, size_t n) {
    while (n > 0) {
        if (r->head_have < NET_AUDIO_RECORD_HEADER) {
            size_t take = NET_AUDIO_RECORD_HEADER - r->head_have;
            if (take > n) take = n;
            memcpy(r->head + r->head_have, p, take);
            r->head_have += take;
            p += take;
            n -= take;
            if (r->head_have < NET_AUDIO_RECORD_HEADER) break;
            const uint64_t stamp = net_get_le(r->head, 8);
            r->prev = r->any ? r->stamp : stamp;
            r->stamp = stamp;
            r->len = (size_t)net_get_le(r->head + 8, 4);
            r->have = 0;
            r->any = true;
            if (r->len == 0 || r->len > NET_AUDIO_SEND_BYTES) {
                r->bad = true;
                return false;
            }
            continue;
        }
        size_t take = r->len - r->have;
        if (take > n) take = n;
        memcpy(r->data + r->have, p, take);
        r->have += take;
        p += take;
        n -= take;
        if (r->have == r->len) {
            if (!client_pump_release_record(st, r->data, r->len, r->prev, r->stamp)) return false;
            r->payload += r->len;
            r->head_have = 0;
        }
    }
    return true;
}

/* Tell the RF pump how far audio has arrived (client_rf_audio_gate): the RF
 * position of the newest record that these bytes complete. Before any of
 * them is let in, so RF is not held up record by record. */
static void client_pump_audio_arrived(net_pump_stream_t *st, const net_audio_records_t *r,
                                      const uint8_t *p, size_t n) {
    uint8_t head[NET_AUDIO_RECORD_HEADER];
    size_t head_have = r->head_have, len = r->len, have = r->have;
    uint64_t stamp = r->stamp, newest = 0;
    bool any = false;
    memcpy(head, r->head, sizeof(head));
    while (n > 0) {
        if (head_have < NET_AUDIO_RECORD_HEADER) {
            size_t take = NET_AUDIO_RECORD_HEADER - head_have;
            if (take > n) take = n;
            memcpy(head + head_have, p, take);
            head_have += take;
            p += take;
            n -= take;
            if (head_have < NET_AUDIO_RECORD_HEADER) break;
            stamp = net_get_le(head, 8);
            len = (size_t)net_get_le(head + 8, 4);
            have = 0;
            if (len == 0 || len > NET_AUDIO_SEND_BYTES) break;  /* client_pump_records reports it */
            continue;
        }
        size_t take = len - have;
        if (take > n) take = n;
        have += take;
        p += take;
        n -= take;
        if (have == len) {
            newest = stamp;
            any = true;
            head_have = 0;
        }
    }
    if (!any) return;
    net_client_t *cli = st->pc->cli;
    net_mutex_lock(&cli->stream_mtx);
    if (!atomic_load(&cli->pump_stop) && st->boundary == atomic_load(&cli->source_boundary) &&
        st->capture_id == cli->rf_capture_id) {
        cli->audio_rx_stamp = newest;
        cli->audio_rx_live = true;
        net_cond_broadcast(&cli->stream_cond);
    }
    net_mutex_unlock(&cli->stream_mtx);
}

/* > 0: bytes read; 0: nothing yet (timeout, interrupted), ask again;
 * -1: the peer closed the stream; -2: error. */
static int client_pump_recv(net_sock_t fd, uint8_t *buf, size_t cap) {
#ifdef _WIN32
    int n = recv(fd, (char *)buf, (int)cap, 0);
    if (n > 0) return n;
    if (n == 0) return -1;
    return (int)WSAGetLastError() == 10060 /* WSAETIMEDOUT */ ? 0 : -2;
#else
    ssize_t n = recv(fd, buf, cap, 0);
    if (n > 0) return (int)n;
    if (n == 0) return -1;
    return (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -2;
#endif
}

/* Ingest pump thread: connect /rf (or /baseband), read body bytes, re-frame to
 * frame_bytes alignment, write into the buffer manager. Reconnects on any
 * transient stream drop (recv=0/error) with backoff so the feed stays alive
 * across server capture start/stop and brief network blips; only exits when
 * pump_stop is set (ingest torn down on real disconnect / mode change).
 *
 * Slow stream: /rf is asked for with "?spool=1". A server that has the disk
 * spool then answers with X-MISRC-Spool and sends the stream late when the
 * link is slower than the capture. /baseband is asked for with the RF
 * stream's id; the answer X-MISRC-Paced means its audio is equally late and
 * comes as records that say which RF each block belongs to
 * (client_pump_release_record). Such a stream ends complete at a capture
 * boundary (client_stream_complete) instead of counting as a loss. */
static int client_pump_thread(void *arg) {
    net_pump_ctx_t *pc = (net_pump_ctx_t *)arg;
    net_client_t *cli = pc->cli;
    gui_app_t *app = cli->app;
    const char *path = pc->is_audio ? "/baseband" : "/rf";
    const int frame = pc->frame_bytes > 0 ? pc->frame_bytes : 4;
    uint8_t inbuf[128 * 1024];
    int reconnect_ms = 500;
    /* Paced audio only: socket bytes and the record being put together. */
    uint8_t *rx = pc->is_audio ? (uint8_t *)malloc(2 * NET_AUDIO_SEND_BYTES) : NULL;

    while (!atomic_load(&cli->pump_stop)) {
        net_mutex_lock(&cli->stream_mtx);
        bool ready = pc->is_audio ? atomic_load(&app->net_rf_client_stream_live) &&
                                        !atomic_load(&cli->audio_stream_ended)
                                  : !atomic_load(&cli->rf_stream_ended);
        uint_fast64_t boundary = atomic_load(&cli->source_boundary);
        uint64_t rf_stream_id = cli->rf_stream_id;
        net_mutex_unlock(&cli->stream_mtx);
        if (!ready) {
            thrd_sleep_ms(5);
            continue;
        }
        net_sock_t fd = client_connect(cli->host, cli->port);
        if (!net_sock_valid(fd)) {
            /* Connect failed: backoff and retry (keep trying while the
             * server is unreachable but we're still in client mode). */
            thrd_sleep_ms(reconnect_ms);
            if (reconnect_ms < 3000) reconnect_ms += 500;
            continue;
        }
        reconnect_ms = 500;
        char req[256];
        if (!pc->is_audio) {
            /* An older server ignores the query. */
            snprintf(req, sizeof(req), "GET /rf?spool=1 HTTP/1.0\r\nHost: %s\r\n\r\n", cli->host);
        } else if (rf_stream_id && rx) {
            snprintf(req, sizeof(req), "GET /baseband?rf=%" PRIu64 " HTTP/1.0\r\nHost: %s\r\n\r\n",
                     rf_stream_id, cli->host);
        } else {
            snprintf(req, sizeof(req), "GET /baseband HTTP/1.0\r\nHost: %s\r\n\r\n", cli->host);
        }
        if (net_send_str(fd, req) != 0) {
            net_close(fd);
            thrd_sleep_ms(reconnect_ms);
            continue;
        }
        /* Read headers. */
        char hbuf[1024];
        size_t total = 0;
        int got_headers = 0;
        size_t body_off = 0;
        while (total < sizeof(hbuf) - 1 && !atomic_load(&cli->pump_stop) &&
               boundary == atomic_load(&cli->source_boundary)) {
            int n = client_pump_recv(fd, (uint8_t *)hbuf + total, sizeof(hbuf) - 1 - total);
            if (n == 0) continue;  /* recv timeout: re-check stop */
            if (n < 0) break;
            total += (size_t)n;
            hbuf[total] = '\0';
            char *eoh = strstr(hbuf, "\r\n\r\n");
            if (eoh) { got_headers = 1; body_off = (size_t)(eoh + 4 - hbuf); break; }
        }
        if (!got_headers || (strncmp(hbuf, "HTTP/1.0 200", 12) != 0 &&
                             strncmp(hbuf, "HTTP/1.1 200", 12) != 0)) {
            net_close(fd);
            thrd_sleep_ms(reconnect_ms);
            continue;  /* no accepted RF/audio stream: reconnect */
        }
        /* Body bytes that came with the headers. */
        const size_t body_have = total - body_off;
        hbuf[body_off - 2] = '\0';
        uint64_t capture_id = 0;  // Legacy peers rely on socket generation alone.
        (void)client_header_u64(hbuf, "X-MISRC-Capture-Id", &capture_id);
        /* Newer servers say where in the capture this stream starts, and
         * whether they hold its data when this client falls behind. */
        uint64_t stream_offset = 0, stream_id = 0, flag = 0;
        const bool positioned = client_header_u64(hbuf, "X-MISRC-Stream-Offset", &stream_offset);
        (void)client_header_u64(hbuf, "X-MISRC-Stream-Id", &stream_id);
        const bool held = client_header_u64(hbuf, pc->is_audio ? "X-MISRC-Paced" : "X-MISRC-Spool",
                                            &flag) && flag == 1;
        /* Paced audio comes as records. */
        const bool records = pc->is_audio && held && rx;
        net_audio_records_t rec = { .data = rx ? rx + NET_AUDIO_SEND_BYTES : NULL };
        net_pump_stream_t st = {
            .pc = pc, .boundary = boundary, .capture_id = capture_id, .stream_id = stream_id,
            .stream_offset = stream_offset, .held = held, .frame = (size_t)frame,
            .inbuf = inbuf, .in_cap = sizeof(inbuf),
        };
        uint64_t received = 0;  /* stream bytes so far; of records, their audio */
        bool eof = false, alive = true;

        // A reconnect loses RF continuity even if the mirrored capture state
        // never became idle. Bind the new stream's first write to a new epoch.
        if (!pc->is_audio) {
            atomic_fetch_add(&app->rf_stream_epoch, 1);
            /* Position first, then the id that makes it valid. */
            atomic_store(&cli->rf_pos_bytes, stream_offset + body_have);
            atomic_store(&cli->rf_pos_capture_id, positioned ? capture_id : 0);
        }
        fprintf(stderr, "[NET] client pump %s streaming (frame=%d%s)\n", path, frame,
                held ? (pc->is_audio ? ", paced by RF" : ", server spool") : "");
        // Process bytes that came with the HTTP header too, even if the next recv is EOF.
        if (records) {
            client_pump_audio_arrived(&st, &rec, (const uint8_t *)hbuf + body_off, body_have);
            alive = client_pump_records(&st, &rec, (const uint8_t *)hbuf + body_off, body_have);
            received = rec.payload;
        } else {
            memcpy(inbuf, hbuf + body_off, body_have);
            st.in_have = body_have;
            received = body_have;
        }
        while (alive && !atomic_load(&cli->pump_stop) &&
               boundary == atomic_load(&cli->source_boundary)) {
            int n;
            if (records) {
                n = client_pump_recv(fd, rx, NET_AUDIO_SEND_BYTES);
                if (n > 0) {
                    client_pump_audio_arrived(&st, &rec, rx, (size_t)n);
                    alive = client_pump_records(&st, &rec, rx, (size_t)n);
                    received = rec.payload;
                }
            } else {
                if (!client_pump_publish(&st)) break;
                n = client_pump_recv(fd, inbuf + st.in_have, sizeof(inbuf) - st.in_have);
                if (n > 0) {
                    st.in_have += (size_t)n;
                    received += (uint64_t)n;
                    if (!pc->is_audio) atomic_store(&cli->rf_pos_bytes, stream_offset + received);
                }
            }
            if (n == -1) eof = true;  /* stream closed: reconnect */
            if (n < 0) break;         /* closed or a real error; 0: timeout, keep waiting */
        }
        net_close(fd);
        /* Closed by the server with nothing left over: ask it whether that
         * was the whole capture. One short request, outside the lock. */
        const bool whole = st.in_have == 0 && (!records || (rec.head_have == 0 && !rec.bad));
        bool complete = eof && positioned && whole && !atomic_load(&cli->pump_stop) &&
            boundary == atomic_load(&cli->source_boundary) &&
            client_stream_complete(cli, pc->is_audio, capture_id, stream_offset + received);
        net_mutex_lock(&cli->stream_mtx);
        bool stopped = atomic_load(&cli->pump_stop);
        if (complete && boundary != atomic_load(&cli->source_boundary)) complete = false;
        if (pc->is_audio) {
            /* Complete: wait for the next RF stream instead of reconnecting
             * into the capture that follows. */
            if (complete && !stopped) atomic_store(&cli->audio_stream_ended, true);
            else if (!stopped) atomic_fetch_add(&app->net_audio_client_interruptions, 1);
            atomic_store(&cli->audio_stream_live, false);
            /* RF has no audio to wait for now (client_rf_audio_gate). */
            cli->audio_rx_live = false;
            net_cond_broadcast(&cli->stream_cond);
        } else if (complete && !stopped) {
            /* Every byte of the capture is in the ring. The main thread ends
             * the recording at exactly this point and revokes the streams
             * afterwards; until then the stream still counts as live, so the
             * recording is not marked as having lost its source. */
            atomic_store(&cli->rf_stream_clean, true);
            atomic_store(&cli->rf_stream_ended, true);
        } else {
            if (boundary == atomic_load(&cli->source_boundary)) client_revoke_streams_locked(cli);
            if (!stopped) {
                gui_record_mark_source_loss();
                atomic_fetch_add(&app->net_rf_client_interruptions, 1);
                atomic_store(&cli->rf_stream_ended, true);
            }
        }
        if (!pc->is_audio) {
            atomic_store(&cli->rf_pos_capture_id, 0);
            /* Audio held for RF that will not come any more. */
            net_cond_broadcast(&cli->stream_cond);
        }
        net_mutex_unlock(&cli->stream_mtx);
        if (stopped) break;
        if (complete) {
            fprintf(stderr, "[NET] client pump %s: capture ended, stream complete (%" PRIu64 " bytes)\n",
                    path, received);
        } else {
            fprintf(stderr, "[NET] client pump %s stream dropped, reconnecting...\n", path);
        }
        thrd_sleep_ms(reconnect_ms);
    }
    free(rx);
    free(pc);
    fprintf(stderr, "[NET] client pump %s exiting\n", path);
    return 0;
}

/* Main-thread: start ingest backend (extraction + display + pump threads). */
static void client_start_ingest(gui_app_t *app, net_client_t *cli) {
    if (atomic_load(&cli->ingest_active)) return;
    if (app->is_capturing) return; /* already capturing locally somehow */
    fprintf(stderr, "[NET] client: starting ingest backend\n");

    /* Reset the capture/audio buffers' head/tail (not just stats) so a stale
     * fill level from a previous capture session doesn't pin RF Buffer at
     * ~99% on the client readout. bufmgr_reset_stats only clears stats;
     * bufmgr_reset also rewinds head/tail to 0. BUT bufmgr_reset is a no-op
     * if the buffer isn't initialized yet (lazy init), so ensure_init first. */
    (void)bufmgr_ensure_init(&app->buffers, BUF_CAPTURE_RF);
    (void)bufmgr_ensure_init(&app->buffers, BUF_CAPTURE_AUDIO);
    (void)bufmgr_ensure_init(&app->buffers, BUF_DISPLAY);
    gui_extract_prepare_stream(app);
    bufmgr_reset(&app->buffers, BUF_CAPTURE_AUDIO);
    bufmgr_reset(&app->buffers, BUF_DISPLAY);
    bufmgr_reset_stats(&app->buffers, BUF_COUNT);
    atomic_store(&app->total_samples, 0);
    atomic_store(&app->samples_a, 0);
    atomic_store(&app->samples_b, 0);
    atomic_store(&app->frame_count, 0);
    atomic_store(&app->missed_frame_count, 0);
    atomic_store(&app->error_count, 0);
    atomic_store(&app->parser_error_count, 0);
    atomic_store(&app->system_error_count, 0);
    atomic_store(&app->rb_wait_count, 0);
    atomic_store(&app->rb_drop_count, 0);
    atomic_store(&app->stream_synced, false);
    uint32_t peer_sr = (uint32_t)atomic_load(&cli->peer_sample_rate);
    if (peer_sr > 0) atomic_store(&app->sample_rate, peer_sr);
    atomic_store(&app->last_callback_time_ms, get_time_ms());
    app->display_samples_available_a = 0;
    app->display_samples_available_b = 0;

    /* Treat the network feed as a MISRC-style dual-channel raw stream. */
    atomic_store(&cli->rf_stream_ended, false);
    atomic_store(&cli->rf_stream_clean, false);
    atomic_store(&cli->audio_stream_ended, false);
    atomic_store(&cli->rf_pos_capture_id, 0);
    atomic_store(&cli->rf_pos_bytes, 0);
    cli->clean_end_since_ms = 0;
    cli->clean_end_revoked = false;
    app->capture_backend_upstream = false;
    app->capture_has_channel_b = true;
    app->capture_mode_runtime_misrc = app->user_capture_mode_misrc;
    app->is_capturing = true;
    app->capture_start_time = GetTime();
    app->reconnect_pending = false;
    app->reconnect_attempts = 0;

    int r = gui_extract_start(app);
    if (r < 0) {
        fprintf(stderr, "[NET] client: failed to start extraction\n");
        app->is_capturing = false;
        return;
    }
    if (app->display_thread) {
        (void)gui_display_thread_start(app->display_thread, app, &app->buffers);
    }
    (void)gui_audio_start(app, &app->buffers);

    atomic_store(&cli->pump_stop, false);
    net_pump_ctx_t *rf = (net_pump_ctx_t *)calloc(1, sizeof(*rf));
    if (rf) {
        rf->cli = cli; rf->is_audio = false; rf->buf_id = BUF_CAPTURE_RF; rf->frame_bytes = 4;
        if (thrd_create(&cli->rf_pump_thread, client_pump_thread, rf) != thrd_success) {
            free(rf);
        }
    }
    int af = (int)atomic_load(&cli->peer_audio_frame_bytes);
    if (af <= 0) af = 12;
    net_pump_ctx_t *au = (net_pump_ctx_t *)calloc(1, sizeof(*au));
    if (au) {
        au->cli = cli; au->is_audio = true; au->buf_id = BUF_CAPTURE_AUDIO; au->frame_bytes = af;
        if (thrd_create(&cli->audio_pump_thread, client_pump_thread, au) != thrd_success) {
            free(au);
        }
    }
    atomic_store(&cli->ingest_active, true);
    gui_net_set_status(app, "Client ingest running (mirroring server capture)");
}

static void client_finish_recording(gui_app_t *app, bool interrupted) {
    gui_record_cancel_capture_confirmation(app);
    if (app->is_recording) {
        if (interrupted) gui_record_mark_source_loss();
        gui_app_stop_recording_for(app, interrupted ? GUI_STOP_REASON_ERROR : GUI_STOP_REASON_REMOTE);
    }
}

/* Stop ingest only after its recording has been disarmed. */
static void client_stop_ingest(gui_app_t *app, net_client_t *cli) {
    if (!atomic_load(&cli->ingest_active)) return;
    fprintf(stderr, "[NET] client: stopping ingest backend\n");
    net_mutex_lock(&cli->stream_mtx);
    atomic_store(&cli->pump_stop, true);
    client_revoke_streams_locked(cli);
    net_mutex_unlock(&cli->stream_mtx);
    /* The pump threads will exit when recv returns 0/error or pump_stop is seen.
     * They own their sockets; closing happens inside the thread. Join them. */
    thrd_join(cli->rf_pump_thread, NULL);
    thrd_join(cli->audio_pump_thread, NULL);

    /* A stream that ended complete at a capture boundary is not a loss. */
    bool ended = atomic_exchange(&cli->rf_stream_ended, false);
    bool clean = atomic_exchange(&cli->rf_stream_clean, false);
    atomic_store(&cli->audio_stream_ended, false);
    cli->clean_end_since_ms = 0;
    cli->clean_end_revoked = false;
    if (app->is_recording) client_finish_recording(app, ended && !clean);
    app->is_capturing = false;
    if (app->display_thread) gui_display_thread_stop(app->display_thread);
    gui_audio_stop(app);
    gui_extract_stop();
    atomic_store(&app->stream_synced, false);
    gui_app_clear_display(app);
    atomic_store(&cli->ingest_active, false);
    gui_net_set_status(app, "Client ingest stopped");
}

/* Worker thread: connect, poll /stats + /devices + /controls, mirror, and
 * forward queued command flags to the server. Does NOT touch is_capturing or
 * buffers directly (the main thread starts/stops ingest on state changes). */
/* The server /stats counters are lifetime totals. A legacy Client session
 * must show only dropouts since THAT client session began; otherwise a stale
 * server overflow immediately re-triggers the warning after mode switching.
 * Keep the baseline in the worker (one worker per explicit Client connection)
 * rather than clearing the server's counters, which other clients may need.
 */
typedef struct {
    uint64_t baseline;
    bool initialized;
} net_client_drop_baseline_t;

static uint64_t net_client_session_drops(net_client_drop_baseline_t *state,
                                         uint64_t server_total) {
    /* A restarted server can reset its totals. Re-baseline, never underflow. */
    if (!state->initialized || server_total < state->baseline) {
        state->baseline = server_total;
        state->initialized = true;
    }
    return server_total - state->baseline;
}

static void net_client_clear_stream_diagnostics(gui_app_t *app) {
    if (!app) return;
    atomic_store(&app->net_rf_client_interruptions, 0);
    atomic_store(&app->net_audio_client_interruptions, 0);
    atomic_store(&app->net_rf_server_stream_drops, 0);
    atomic_store(&app->net_audio_server_stream_drops, 0);
    atomic_store(&app->net_rf_server_queue_bytes, 0);
    atomic_store(&app->net_audio_server_queue_bytes, 0);
    atomic_store(&app->net_rf_client_stream_live, false);
    atomic_store(&app->net_rf_server_backlog_bytes, 0);
    atomic_store(&app->net_rf_server_spool_bytes, 0);
    atomic_store(&app->net_rf_server_spool_fault, 0);
    atomic_store(&app->net_rf_server_last_drop, 0);
    atomic_store(&app->net_rf_client_behind_bytes, 0);
    atomic_store(&app->net_rf_client_rate_bytes, 0);
    atomic_store(&app->net_rf_client_draining, false);
}

static int client_worker_thread(void *arg) {
    net_client_t *cli = (net_client_t *)arg;
    gui_app_t *app = cli->app;
    int backoff_ms = 500;
    int last_peer_state = -1;
    int last_peer_rate = 0, last_peer_device = -1;
    uint64_t last_peer_frames = UINT64_MAX;
    net_client_drop_baseline_t rf_drops = {0};
    net_client_drop_baseline_t audio_drops = {0};
    int miss_streak = 0;  /* consecutive /stats failures; tear down ingest only after several */
    bool first_contact = false;  /* fetch /devices immediately on first good /stats */
    /* Slow stream: receive rate of the RF stream between two polls. */
    uint64_t rate_capture = 0, rate_bytes = 0, rate_ms = 0, rate_smoothed = 0;
    while (!atomic_load(&cli->stop_flag)) {
        char stats[2048];
        size_t blen = 0;
        if (client_get(cli->host, cli->port, "/stats", stats, sizeof(stats), &blen) != 0) {
            /* Transient failure: don't immediately tear down ingest. A single
             * missed /stats (e.g. server briefly busy, network blip) used to
             * flap the whole ingest start/stop cycle. Only mark disconnected
             * and stop ingest after several consecutive misses. */
            miss_streak++;
            if (miss_streak >= 5) {
                atomic_store(&cli->connected, false);
                atomic_store(&cli->error, true);
                atomic_store(&cli->peer_state, 0);
                last_peer_state = -1;
                atomic_store(&cli->ingest_want, false);
                first_contact = false;  /* re-fetch /devices on reconnect */
            }
            /* Interruptible backoff (50 ms slices): client_stop joins this
             * thread, and the old single thrd_sleep_ms(backoff) made a mode
             * switch wait out up to 2 s of unreachable-peer backoff. */
            for (int slept = 0; slept < backoff_ms && !atomic_load(&cli->stop_flag); slept += 50) {
                thrd_sleep_ms(50);
            }
            if (backoff_ms < 2000) backoff_ms += 250;
            continue;
        }
        miss_streak = 0;
        atomic_store(&cli->connected, true);
        atomic_store(&cli->error, false);
        backoff_ms = 500;

        /* On the first successful /stats after (re)connect, fetch /devices
         * immediately so the toolbar device dropdown populates right away
         * instead of waiting up to ~3s for the periodic tick. */
        if (!first_contact) {
            first_contact = true;
            char *dj0 = (char *)malloc(16384);
            int drc = dj0 ? client_get(cli->host, cli->port, "/devices", dj0, 16384, NULL) : -1;
            if (drc == 0) {
                int count = json_int(dj0, "count", 0);
                int selected = json_int(dj0, "selected", -1);
                if (count < 0) count = 0;
                if (count > MAX_DEVICES) count = MAX_DEVICES;
                net_mutex_lock(&cli->dev_mtx);
                cli->staged_device_count = 0;
                const char *p = dj0;
                for (int i = 0; i < count; i++) {
                    const char *nm = strstr(p, "\"name\":\"");
                    if (!nm) break;
                    const char *idx = strstr(p, "\"index\":");
                    int ti = idx ? atoi(idx + 8) : i;
                    char name[80];
                    json_str(nm, "name", name, sizeof(name));
                    device_info_t *d = &cli->staged_devices[cli->staged_device_count];
                    snprintf(d->name, sizeof(d->name), "%s", name);
                    d->serial[0] = '\0';
                    d->type = DEVICE_TYPE_SIMPLE_CAPTURE;  /* generic remote tag */
                    d->index = ti;
                    cli->staged_device_count++;
                    p = nm + 8;
                }
                cli->staged_selected = selected;
                cli->staged_dirty = true;
                net_mutex_unlock(&cli->dev_mtx);
            }
            free(dj0);
        }

        int st = json_int(stats, "state", 0);
        int sr = json_int(stats, "sample_rate", 0);
        int sel = json_int(stats, "selected_device", -1);
        int dc = json_int(stats, "device_count", 0);
        int af = json_int(stats, "audio_frame_bytes", 12);
        /* Optional telemetry from newer servers: older peers simply lack
         * these fields and retain generic interruption warnings. */
        uint64_t rf_queue = json_uint64(stats, "rf_fanout_queue_bytes", 0);
        uint64_t audio_queue = json_uint64(stats, "audio_fanout_queue_bytes", 0);
        atomic_store(&app->net_rf_server_queue_bytes,
                     (size_t)(rf_queue > GUI_NET_RF_QUEUE_LIMIT_BYTES ? GUI_NET_RF_QUEUE_LIMIT_BYTES : rf_queue));
        atomic_store(&app->net_audio_server_queue_bytes,
                     (size_t)(audio_queue > GUI_NET_AUDIO_QUEUE_LIMIT_BYTES ? GUI_NET_AUDIO_QUEUE_LIMIT_BYTES : audio_queue));
        /* Report only NEW server overflows since this Client session began.
         * The server keeps its lifetime counters for independent clients. */
        atomic_store(&app->net_rf_server_stream_drops,
                     net_client_session_drops(&rf_drops,
                         json_uint64(stats, "rf_fanout_stream_drops", 0)));
        atomic_store(&app->net_audio_server_stream_drops,
                     net_client_session_drops(&audio_drops,
                         json_uint64(stats, "audio_fanout_stream_drops", 0)));
        /* Slow stream (servers with the disk spool; absent fields read 0).
         * How far this client's RF is behind the server's capture, from the
         * byte counts of the capture it is receiving. */
        atomic_store(&app->net_rf_server_spool_fault, json_int(stats, "rf_fanout_spool_fault", 0));
        atomic_store(&app->net_rf_server_last_drop, json_int(stats, "rf_fanout_last_drop", 0));
        uint64_t my_capture = atomic_load(&cli->rf_pos_capture_id);
        uint64_t my_bytes = atomic_load(&cli->rf_pos_bytes);
        uint64_t behind = 0;
        bool draining = false;
        if (my_capture && my_capture == json_uint64(stats, "rf_capture_id", 0)) {
            uint64_t there = json_uint64(stats, "rf_capture_bytes", 0);
            behind = there > my_bytes ? there - my_bytes : 0;
        } else if (my_capture && my_capture == json_uint64(stats, "rf_ended_capture_id", 0)) {
            uint64_t there = json_uint64(stats, "rf_ended_capture_bytes", 0);
            behind = there > my_bytes ? there - my_bytes : 0;
            draining = true;
        }
        uint64_t poll_ms = get_time_ms();
        if (my_capture && my_capture == rate_capture && poll_ms > rate_ms &&
            my_bytes >= rate_bytes) {
            uint64_t rate = (my_bytes - rate_bytes) * 1000u / (poll_ms - rate_ms);
            rate_smoothed = rate_smoothed ? (rate_smoothed * 3 + rate) / 4 : rate;
        } else {
            rate_smoothed = 0;
        }
        rate_capture = my_capture;
        rate_bytes = my_bytes;
        rate_ms = poll_ms;
        atomic_store(&app->net_rf_client_behind_bytes, behind);
        atomic_store(&app->net_rf_client_rate_bytes, rate_smoothed);
        atomic_store(&app->net_rf_client_draining, draining);
        // Older peers can leave /rf open across a capture change. Use
        // /stats to rotate the socket. New peers drain their old tail to EOF.
        bool bounded = json_bool(stats, "capture_boundaries", false);
        uint64_t frames = json_uint64(stats, "frames", UINT64_MAX);
        bool restarted = frames != UINT64_MAX && last_peer_frames != UINT64_MAX &&
            frames < last_peer_frames;
        bool rate_changed = sr > 0 && last_peer_rate > 0 &&
            llabs((int64_t)sr - last_peer_rate) > last_peer_rate / 1000;
        if (!bounded && last_peer_state >= 1 && (st < 1 || restarted || rate_changed ||
            (sel >= 0 && last_peer_device >= 0 && sel != last_peer_device))) {
            net_mutex_lock(&cli->stream_mtx);
            client_revoke_streams_locked(cli);
            gui_record_mark_source_loss();
            net_mutex_unlock(&cli->stream_mtx);
        }
        last_peer_rate = sr;
        last_peer_device = sel;
        last_peer_frames = frames;
        atomic_store(&cli->peer_capture_boundaries, bounded);
        atomic_store(&cli->peer_state, st);
        atomic_store(&cli->peer_sample_rate, sr);
        atomic_store(&cli->peer_selected, sel);
        atomic_store(&cli->peer_device_count, dc);
        atomic_store(&cli->peer_audio_frame_bytes, af);
        /* Drive ingest from the connection state, NOT peer capture state. This
         * keeps the /rf + /baseband pump streams open continuously while the
         * client is connected, so the feed doesn't flap (tear down + rebuild
         * the whole ingest) every time the server starts/stops capturing. The
         * pump threads just see no data (recv timeout) while the server is
         * idle, and data flows immediately when the server captures again. */
        atomic_store(&cli->ingest_want, atomic_load(&cli->connected));

        if (st != last_peer_state) {
            fprintf(stderr, "[NET] client: peer state -> %d (sr=%d)\n", st, sr);
            last_peer_state = st;
        }

        /* Forward queued commands (drain flags the UI/main set for the client). */
        if (atomic_exchange(&app->net_cmd_start, false)) {
            (void)client_get(cli->host, cli->port, "/start", NULL, 0, NULL);
        }
        if (atomic_exchange(&app->net_cmd_stop, false)) {
            (void)client_get(cli->host, cli->port, "/stop", NULL, 0, NULL);
        }
        if (atomic_exchange(&app->net_cmd_record_on, false)) {
            (void)client_get(cli->host, cli->port, "/record?on=1", NULL, 0, NULL);
        }
        if (atomic_exchange(&app->net_cmd_record_off, false)) {
            (void)client_get(cli->host, cli->port, "/record?on=0", NULL, 0, NULL);
        }
        if (atomic_exchange(&app->net_cmd_select_device, false)) {
            int n = atomic_exchange(&app->net_cmd_device_index, 0);
            char path[64];
            snprintf(path, sizeof(path), "/device?%d", n);
            (void)client_get(cli->host, cli->port, path, NULL, 0, NULL);
        }

        /* Periodically refresh the device list + controls (every ~3s). */
        static int dev_tick = 0;
        if ((dev_tick++ % 3) == 0) {
            char *dj = (char *)malloc(16384);
            if (dj && client_get(cli->host, cli->port, "/devices", dj, 16384, &blen) == 0) {
                int count = json_int(dj, "count", 0);
                int selected = json_int(dj, "selected", -1);
                if (count < 0) count = 0;
                if (count > MAX_DEVICES) count = MAX_DEVICES;
                /* Parse device entries by finding "name":"..." occurrences. */
                net_mutex_lock(&cli->dev_mtx);
                cli->staged_device_count = 0;
                const char *p = dj;
                for (int i = 0; i < count; i++) {
                    const char *idx = strstr(p, "\"index\":");
                    const char *nm = strstr(p, "\"name\":\"");
                    if (!nm) break;
                    int ti = idx ? atoi(idx + 8) : i;
                    char name[80];
                    json_str(nm, "name", name, sizeof(name));
                    device_info_t *d = &cli->staged_devices[cli->staged_device_count];
                    snprintf(d->name, sizeof(d->name), "%s", name);
                    d->serial[0] = '\0';
                    /* We don't know the real device type; mark as a generic
                     * "remote" entry using SIMPLE_CAPTURE as a neutral tag so
                     * the dropdown renders. The client never opens it. */
                    d->type = DEVICE_TYPE_SIMPLE_CAPTURE;
                    d->index = ti;
                    cli->staged_device_count++;
                    p = nm + 8;
                }
                cli->staged_selected = selected;
                cli->staged_dirty = true;
                net_mutex_unlock(&cli->dev_mtx);
            }
            free(dj);

            char cj[512];
            if (client_get(cli->host, cli->port, "/controls", cj, sizeof(cj), &blen) == 0) {
                /* Mirror the server's capture controls into local settings so
                 * the client UI reflects the master's configuration. We write
                 * here (worker thread); the UI/main reads next frame. These are
                 * the master-owned settings the slave must follow. */
                bool mm = json_bool(cj, "misrc_mode", false);
                app->settings.misrc_mode = mm;
                app->user_capture_mode_misrc = mm;
                int rba = json_int(cj, "rf_bits_a", 16);
                int rbb = json_int(cj, "rf_bits_b", 16);
                if (rba == 8 || rba == 12 || rba == 16) app->settings.rf_bits_a = (uint8_t)rba;
                if (rbb == 8 || rbb == 12 || rbb == 16) app->settings.rf_bits_b = (uint8_t)rbb;
                app->settings.cxadc_tenbit_mode_card[0] = json_bool(cj, "cxadc_tenbit_a", false);
                app->settings.cxadc_tenbit_mode_card[1] = json_bool(cj, "cxadc_tenbit_b", false);
                app->settings.enable_resample_a = json_bool(cj, "resample_a", false);
                app->settings.enable_resample_b = json_bool(cj, "resample_b", false);
                int rra = json_int(cj, "resample_rate_a", 0);
                int rrb = json_int(cj, "resample_rate_b", 0);
                if (rra > 0) app->settings.resample_rate_a = (float)rra;
                if (rrb > 0) app->settings.resample_rate_b = (float)rrb;
                app->settings.use_flac = json_bool(cj, "use_flac", true);
                int fl = json_int(cj, "flac_level", -1);
                if (fl >= 0 && fl <= 8) app->settings.flac_level = fl;
            }
        }

    /* 1s poll interval: halves TCP connection churn vs 500ms while staying
     * responsive to peer state changes. 50 ms slices so a stop (mode switch)
     * joins within a slice instead of waiting out the whole interval. */
    for (int slept = 0; slept < 1000 && !atomic_load(&cli->stop_flag); slept += 50) {
        thrd_sleep_ms(50);
    }
    }
    atomic_store(&cli->ingest_want, false);
    return 0;
}

/* UDP discovery listener: bind NET_DISCOVERY_PORT (SO_REUSEADDR so multiple
 * clients on one host coexist), collect server beacons into the discovered
 * list, and prune entries older than NET_DISCOVERY_TTL_MS. Sets disc_dirty so
 * the UI knows to re-read the list. */
static int client_discovery_thread(void *arg) {
    net_client_t *cli = (net_client_t *)arg;
    net_sock_t fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (!net_sock_valid(fd)) return 0;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    /* SO_REUSEPORT lets multiple clients on the same host all receive broadcast
     * datagrams on this port; without it the kernel delivers each datagram to
     * only one bound socket, hiding discovered servers from the others. */
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, (const char *)&reuse, sizeof(reuse));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(NET_DISCOVERY_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[NET] discovery: bind(:%u) failed\n", NET_DISCOVERY_PORT);
        net_close(fd);
        return 0;
    }
    net_set_timeouts(fd, 250, 250);  /* 250ms recv timeout: client_stop joins the listener within a slice */
    while (!atomic_load(&cli->discovery_stop)) {
        char buf[256];
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0,
                              (struct sockaddr *)&src, &slen);
        if (n > 0) {
            buf[n] = '\0';
            /* Exactly one matching protocol family: RF client sees only MISRC,
             * M-Client sees only MISRC-M. Prevent wrong-mode connections. */
            bool is_monitor = strncmp(buf,"MISRC-M\n",8)==0;
            bool is_rf = strncmp(buf,"MISRC\n",6)==0;
            if ((cli->monitor_only && is_monitor) || (!cli->monitor_only && is_rf)) {
                char *p = buf + (is_monitor ? 8 : 6);
                long pport = strtol(p, &p, 10);
                if (p && *p == '\n') p++;
                char name[64] = {0};
                snprintf(name, sizeof(name), "%s", p ? p : "");
                /* Strip a trailing newline from the name. */
                char *nl = strchr(name, '\n');
                if (nl) *nl = '\0';
                if (pport >= 1 && pport <= 65535) {
                    char host[64];
#ifdef _WIN32
                    snprintf(host, sizeof(host), "%u.%u.%u.%u",
                             (unsigned)(src.sin_addr.S_un.S_un_b.s_b1),
                             (unsigned)(src.sin_addr.S_un.S_un_b.s_b2),
                             (unsigned)(src.sin_addr.S_un.S_un_b.s_b3),
                             (unsigned)(src.sin_addr.S_un.S_un_b.s_b4));
#else
                    inet_ntop(AF_INET, &src.sin_addr, host, sizeof(host));
#endif
                    uint64_t now = get_time_ms();
                    net_mutex_lock(&cli->disc_mtx);
                    /* Update existing or append. */
                    int slot = -1;
                    for (int i = 0; i < cli->discovered_count; i++) {
                        if (strcmp(cli->discovered[i].host, host) == 0 &&
                            cli->discovered[i].port == (uint16_t)pport) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0 && cli->discovered_count < NET_MAX_DISCOVERED) {
                        slot = cli->discovered_count++;
                    }
                    if (slot >= 0) {
                        net_discovered_t *d = &cli->discovered[slot];
                        bool was_new = (d->last_seen_ms == 0);
                        snprintf(d->host, sizeof(d->host), "%s", host);
                        d->port = (uint16_t)pport;
                        snprintf(d->name, sizeof(d->name), "%s", name);
                        d->last_seen_ms = now;
                        if (was_new) {
                            fprintf(stderr, "[NET] discovery: found server %s:%u (%s)\n",
                                    d->host, (unsigned)d->port, d->name[0] ? d->name : "?");
                        }
                    }
                    atomic_store(&cli->disc_dirty, true);
                    net_mutex_unlock(&cli->disc_mtx);
                }
            }
        }
        /* Prune stale entries (not seen for > TTL). */
        uint64_t now = get_time_ms();
        net_mutex_lock(&cli->disc_mtx);
        bool changed = false;
        for (int i = 0; i < cli->discovered_count; ) {
            if (now - cli->discovered[i].last_seen_ms > NET_DISCOVERY_TTL_MS) {
                /* Remove by swapping with last. */
                cli->discovered[i] = cli->discovered[--cli->discovered_count];
                changed = true;
            } else {
                i++;
            }
        }
        if (changed) atomic_store(&cli->disc_dirty, true);
        net_mutex_unlock(&cli->disc_mtx);
    }
    net_close(fd);
    return 0;
}

/* Start just the stats/ingest worker thread (requires a known host). */
static int client_start_worker(net_client_t *cli) {
    if (cli->monitor_only) return -1;  /* No legacy RF ingest in M-Client. */
    if (atomic_load(&cli->worker_started)) return 0;
    if (!cli->host[0]) return -1;
    /* Explicit reconnect, mode switch, or a newly selected server: fresh UI
     * counters. The worker also establishes a new remote /stats baseline. */
    net_client_clear_stream_diagnostics(cli->app);
    atomic_store(&cli->stop_flag, false);
    if (thrd_create(&cli->worker_thread, client_worker_thread, cli) != thrd_success) {
        return -1;
    }
    atomic_store(&cli->worker_started, true);
    fprintf(stderr, "[NET] client worker started -> %s:%u\n", cli->host, (unsigned)cli->port);
    return 0;
}

/* Stop just the stats/ingest worker (+ pump/ingest) thread. */
static void client_stop_worker(net_client_t *cli) {
    if (!atomic_load(&cli->worker_started)) return;
    atomic_store(&cli->stop_flag, true);
    atomic_store(&cli->ingest_want, false);
    thrd_join(cli->worker_thread, NULL);
    atomic_store(&cli->worker_started, false);
    if (atomic_load(&cli->ingest_active)) {
        client_stop_ingest(cli->app, cli);
    }
    atomic_store(&cli->connected, false);
    atomic_store(&cli->error, false);
    atomic_store(&cli->peer_state, 0);
    atomic_store(&cli->stop_flag, false);
    /* The previous manual Client connection is over. Do not keep the old
     * red warning visible while disconnected or after a mode transition. */
    net_client_clear_stream_diagnostics(cli->app);
}

static int client_start(gui_app_t *app, const char *host, uint16_t port,
                        bool monitor_only) {
    if (s_client) return 0;
    net_client_t *cli = (net_client_t *)calloc(1, sizeof(*cli));
    if (!cli) return -1;
    cli->app = app;
    cli->monitor_only = monitor_only;
    snprintf(cli->host, sizeof(cli->host), "%s", host);
    cli->port = port;
    atomic_store(&cli->running, false);
    atomic_store(&cli->stop_flag, false);
    atomic_store(&cli->connected, false);
    atomic_store(&cli->error, false);
    atomic_store(&cli->peer_state, 0);
    atomic_store(&cli->peer_sample_rate, 0);
    atomic_store(&cli->peer_device_count, 0);
    atomic_store(&cli->peer_selected, -1);
    atomic_store(&cli->peer_audio_frame_bytes, 12);
    atomic_store(&cli->ingest_want, false);
    atomic_store(&cli->ingest_active, false);
    atomic_store(&cli->pump_stop, false);
    atomic_store(&cli->worker_started, false);
    cli->staged_device_count = 0;
    cli->staged_dirty = false;
    cli->discovered_count = 0;
    atomic_store(&cli->disc_dirty, false);
    atomic_store(&cli->discovery_stop, false);
    net_mutex_init(&cli->dev_mtx);
    net_mutex_init(&cli->disc_mtx);
    net_mutex_init(&cli->stream_mtx);
    net_cond_init(&cli->stream_cond);

    /* An explicit mode change starts a fresh Client UI session. Monitor
     * Client has separate diagnostics and does not use the legacy fanout. */
    if (!monitor_only) net_client_clear_stream_diagnostics(app);
    /* Start the UDP discovery listener so the UI can show found servers, even
     * before a specific host is selected. */
    if (thrd_create(&cli->discovery_thread, client_discovery_thread, cli) != thrd_success) {
        fprintf(stderr, "[NET] client: discovery thread failed\n");
        net_mutex_destroy(&cli->dev_mtx);
        net_mutex_destroy(&cli->disc_mtx);
        net_cond_destroy(&cli->stream_cond);
    net_mutex_destroy(&cli->stream_mtx);
        free(cli);
        return -1;
    }
    /* Monitor discovery never starts the legacy stats/RF/audio worker. */
    if (!monitor_only && host && host[0]) {
        (void)client_start_worker(cli);
    }
    atomic_store(&cli->running, true);
    s_client = cli;
    app->net_state = cli;
    fprintf(stderr, "[NET] %s: discovery active%s\n",
            monitor_only ? "monitor client" : "client mode",
            (host && host[0]) ? "" : " (no host selected yet)");
    return 0;
}

static void client_stop(net_client_t *cli) {
    if (!cli) return;
    if (cli->monitor_only) gui_monitor_client_stop();
    atomic_store(&cli->discovery_stop, true);
    atomic_store(&cli->running, false);
    /* Stop the worker first (if running), then the discovery listener. */
    client_stop_worker(cli);
    thrd_join(cli->discovery_thread, NULL);
    if (cli->app) {
        atomic_store(&cli->app->net_connected, false);
        cli->app->net_state = NULL;
    }
    net_mutex_destroy(&cli->dev_mtx);
    net_mutex_destroy(&cli->disc_mtx);
    net_cond_destroy(&cli->stream_cond);
    net_mutex_destroy(&cli->stream_mtx);
    free(cli);
    s_client = NULL;
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

#ifndef __ANDROID__
static
#endif
void gui_net_join_transition(void) {
    /* A finished worker still owns a joinable handle. */
    if (s_transition_thread_started) {
        thrd_join(s_transition_thread, NULL);
        s_transition_thread_started = false;
    }
}

void gui_net_stop(gui_app_t *app) {
#ifdef __ANDROID__
    s_deferred_force_mode = -1;
#endif
    gui_net_join_transition();
#ifdef __ANDROID__
    atomic_store(&s_android_rebind_stop, false);
#endif
    gui_monitor_client_stop();
    gui_monitor_server_stop();
    if (s_server) server_stop(s_server, false);
    if (s_client) client_stop(s_client);
    /* Apply any staged M-Client local-profile/device restore synchronously:
     * at shutdown the per-frame poller that normally consumes it is gone. */
    (void)gui_monitor_client_take_pending_restore(app);
    if (app) {
        atomic_store(&app->net_connected, false);
        app->net_state = NULL;
    }
}

int gui_net_apply_mode(gui_app_t *app) {
    if (!app) return -1;
    gui_net_init_globals();
    int want = app->settings.net_mode;
    /* Accept older saved M-Server (3) configurations as the unified Server. */
    if (want == GUI_NET_MODE_MONITOR_SERVER) {
        app->settings.net_mode = want = GUI_NET_MODE_SERVER;
    }
    if (want != GUI_NET_MODE_SERVER && gui_monitor_local_save_recording()) {
        app->settings.net_mode = GUI_NET_MODE_SERVER;
        gui_net_set_status(app, "Finish Local Save before changing network mode");
        return -1;
    }
    if (s_client && !s_client->monitor_only && app->is_recording) {
        app->settings.net_mode = GUI_NET_MODE_CLIENT;
        gui_net_set_status(app, "Stop recording before changing the Client connection");
        return -1;
    }
    /* Stop whatever is running if it doesn't match the desired mode. */
    if (s_server && want != GUI_NET_MODE_SERVER) {
        /* Persistent /monitor/video sockets live in HTTP workers. Signal
         * video workers to stop BEFORE server_stop() joins those workers. */
        gui_monitor_server_stop();
        server_stop(s_server, false);
    }
    if (s_client && !((want == GUI_NET_MODE_CLIENT && !s_client->monitor_only) ||
                      (want == GUI_NET_MODE_MONITOR_CLIENT && s_client->monitor_only))) {
        client_stop(s_client);
    }
    if (want != GUI_NET_MODE_SERVER) gui_monitor_server_stop();
    if (want != GUI_NET_MODE_MONITOR_CLIENT) gui_monitor_client_stop();
    if (want == GUI_NET_MODE_MONITOR_CLIENT) {
        /* Discovery and monitor handshake are independent of Harry's RF client. */
        if (!s_client && client_start(app, "", app->settings.net_client_port, true) != 0) {
            gui_net_set_status(app, "Monitor & Remote LAN discovery failed");
            return -1;
        }
        long p=atol(app->settings.net_client_port_str);
        if(p<1||p>65535)p=app->settings.net_client_port;
        if(p<1||p>65535)p=8080;
        app->settings.net_client_port=(uint16_t)p;
        if(app->settings.net_client_host[0] &&
           !gui_monitor_client_matches(app->settings.net_client_host,(uint16_t)p)) {
            (void)gui_monitor_client_start(app,app->settings.net_client_host,(uint16_t)p);
        }
        gui_net_set_status(app,"Monitor & Remote: discovery and status ready");
        return 0;
    }
    if (want == GUI_NET_MODE_SERVER) {
        long p = atol(app->settings.net_server_port_str);
        if (p < 1 || p > 65535) { p = (long)app->settings.net_server_port; }
        if (p < 1 || p > 65535) p = 8080;
        if (s_server && s_server->port != (uint16_t)p &&
            gui_monitor_local_save_recording()) {
            gui_net_set_status(app, "Finish Local Save before changing the server port");
            return -1;
        }
        app->settings.net_server_port = (uint16_t)p;
        if (s_server) {
            /* Already running: restart only if the listen port changed. */
            if (s_server->port != (uint16_t)p) {
                gui_monitor_server_stop();
                server_stop(s_server, true);
                if (server_start(app, (uint16_t)p) != 0) {
                    gui_net_set_status(app, "Failed to restart network server");
                    return -1;
                }
                char msg[96];
                snprintf(msg, sizeof(msg), "Network server listening on :%u", (unsigned)p);
                gui_net_set_status(app, msg);
            }
        } else {
            if (server_start(app, (uint16_t)p) != 0) {
                gui_net_set_status(app, "Failed to start network server");
                return -1;
            }
            char msg[96];
            snprintf(msg, sizeof(msg), "Network server listening on :%u", (unsigned)p);
            gui_net_set_status(app, msg);
        }
        /* Shared listener: monitor initializes its snapshots and Local Save,
         * but never binds its own TCP socket. A port change re-inits it. */
        if (gui_monitor_server_active() && gui_monitor_server_port() != (uint16_t)p)
            gui_monitor_server_stop();
        if (!gui_monitor_server_active() &&
            gui_monitor_server_start(app, (uint16_t)p) != 0) {
            if (s_server) server_stop(s_server, false);
            gui_net_set_status(app, "Failed to enable monitor endpoints");
            return -1;
        }
        gui_net_set_status(app, "Server online (RF + MISRC-M/2 monitor)");
    } else if (want == GUI_NET_MODE_CLIENT) {
        long p = atol(app->settings.net_client_port_str);
        if (p < 1 || p > 65535) { p = (long)app->settings.net_client_port; }
        if (p < 1 || p > 65535) p = 8080;
        app->settings.net_client_port = (uint16_t)p;
        const char *h = app->settings.net_client_host;
        /* Ensure the client (discovery listener) is running in client mode even
         * with no host selected, so the discovered-server list populates. */
        if (!s_client) {
            if (client_start(app, h ? h : "", (uint16_t)p, false) != 0) {
                gui_net_set_status(app, "Failed to start network client");
                return -1;
            }
        }
        if (h && h[0]) {
            /* A host is selected: ensure the stats/ingest worker is running for
             * that host. Restart it if the target changed. */
            if (s_client && (strcmp(s_client->host, h) != 0 || s_client->port != (uint16_t)p)) {
                client_stop_worker(s_client);
                snprintf(s_client->host, sizeof(s_client->host), "%s", h);
                s_client->port = (uint16_t)p;
                if (client_start_worker(s_client) != 0) {
                    gui_net_set_status(app, "Failed to start client worker");
                    return -1;
                }
                char msg[128];
                snprintf(msg, sizeof(msg), "Network client connecting to %s:%u", h, (unsigned)p);
                gui_net_set_status(app, msg);
            } else if (s_client && !atomic_load(&s_client->worker_started)) {
                if (client_start_worker(s_client) != 0) {
                    gui_net_set_status(app, "Failed to start client worker");
                    return -1;
                }
                char msg[128];
                snprintf(msg, sizeof(msg), "Network client connecting to %s:%u", h, (unsigned)p);
                gui_net_set_status(app, msg);
            }
        } else {
            /* No host selected yet: stop the worker if any, keep discovery alive. */
            if (s_client) {
                client_stop_worker(s_client);
            }
            gui_net_set_status(app, "Client mode: scanning for servers on the LAN...");
        }
    } else {
        /* Local: ensure stopped (already handled above). */
        if (!s_server && !s_client) {
            atomic_store(&app->net_connected, false);
        }
        gui_net_set_status(app, "Local (no network)");
    }
    return 0;
}

void gui_net_end_capture(gui_app_t *app) {
    net_server_t *srv = server_capture_tap_acquire();
    if (!srv) return;
    if (srv->app == app) {
        uint64_t capture_id = net_next_capture_id();
        net_fanout_end_capture(srv->rf, capture_id);
        net_fanout_end_capture(srv->audio, capture_id);
    }
    server_capture_tap_release();
}

void gui_net_tap_rf(gui_app_t *app, const void *data, size_t bytes) {
    (void)app;
    net_server_t *srv = server_capture_tap_acquire();
    if (srv) {
        net_fanout_push(srv->rf, data, bytes);
        server_capture_tap_release();
    }
}

void gui_net_tap_audio(gui_app_t *app, const void *data, size_t bytes) {
    net_server_t *srv = server_capture_tap_acquire();
    if (srv) {
        /* Stamped with the RF position of the same frame (gui_net_tap_rf
         * runs first): the audio of a late RF stream is held back with it. */
        net_fanout_push_stamped(srv->audio, data, bytes, net_fanout_write_pos(srv->rf));
        server_capture_tap_release();
    }
    /* Lightweight tap is exclusive to MISRC-M/2 subscribers; never encode
     * or wait inside the capture callback or the legacy /baseband fanout. */
    if(gui_monitor_server_active())
        gui_monitor_audio_server_tap(app,data,bytes);
}

#ifdef __ANDROID__
static bool android_server_device_present(const device_info_t *device) {
#ifdef ENABLE_RTLSDR
    if (device->type == DEVICE_TYPE_RTLSDR) {
        android_rtlsdr_usb_device_t attached[ANDROID_RTL_USB_MAX_DEVICES];
        int count = android_rtlsdr_list_usb_devices(attached, ANDROID_RTL_USB_MAX_DEVICES);
        for (int i = 0; i < count; ++i) {
            if (attached[i].id == device->index) return true;
        }
        return false;
    }
#else
    (void)device;
#endif
    return true;
}

static bool android_server_start_target_matches(const gui_app_t *app) {
    if (!s_android_start_bound) return true;
    if (!s_android_start_device_available ||
        app->selected_device < 0 || app->selected_device >= app->device_count) return false;
    const device_info_t *current = &app->devices[app->selected_device];
    const device_info_t *expected = &s_android_start_device;
#ifdef ENABLE_RTLSDR
    if (expected->type == DEVICE_TYPE_RTLSDR &&
        s_android_start_rtl_revision != android_rtlsdr_device_revision()) return false;
#endif
    return current->type == expected->type && current->index == expected->index &&
           strcmp(current->name, expected->name) == 0 &&
           strcmp(current->serial, expected->serial) == 0 &&
           android_server_device_present(current);
}

static void android_poll_server_capture(gui_app_t *app) {
    uint_fast64_t commands = atomic_load(&s_android_server_control);
    if (commands & ANDROID_SERVER_STOP) {
        if (atomic_compare_exchange_strong(&s_android_server_control, &commands,
                                          commands & ~(uint_fast64_t)ANDROID_SERVER_STOP)) {
            gui_app_stop_server_capture_async(app);
        }
        return;
    }
    unsigned device = (commands >> ANDROID_SERVER_DEVICE_SHIFT) & ANDROID_SERVER_DEVICE_MASK;
    bool monitor = (commands & ANDROID_SERVER_MONITOR_DEVICE) != 0;
    bool targeted = (commands & ANDROID_SERVER_TARGETED_START) != 0;
    bool start_only = device && targeted && !monitor;
    /* Until the stop worker releases the old device, is_capturing can still
     * describe the source being replaced by an accepted Device switch. */
    if (gui_app_capture_busy() || gui_playback_is_starting(app)) return;
    /* A standalone Start on a stable running capture is redundant, even
     * while recording. Do not leave it pending until capture stops. */
    if (start_only && app->is_capturing) {
        atomic_compare_exchange_strong(&s_android_server_control, &commands, 0u);
        return;
    }

    if (device) {
        if (!start_only && (app->is_recording || gui_record_is_finalizing())) return;
        int index = (int)device - 1;
        unsigned generation = (unsigned)(commands >> ANDROID_SERVER_CATALOGUE_SHIFT);
#ifdef ENABLE_RTLSDR
        unsigned rtl_revision = android_rtlsdr_device_revision();
#endif
        bool available = index < app->device_count &&
                         generation == atomic_load(&app->net_device_catalogue_generation) &&
                         android_server_device_present(&app->devices[index]);
        if (start_only)
            available = available && index == app->selected_device && android_server_start_target_matches(app);
        uint_fast64_t transport = commands & (ANDROID_SERVER_TRANSPORT | ANDROID_SERVER_TARGETED_START);
        if (targeted && !available)
            transport &= ~(ANDROID_SERVER_START | ANDROID_SERVER_TARGETED_START);
        /* The server owns automatic restart too. A later Stop cancels
         * this Start, without discarding the requested device. */
        if (available && monitor && app->is_capturing && index != app->selected_device)
            transport |= ANDROID_SERVER_START;
        if (atomic_compare_exchange_strong(&s_android_server_control, &commands, transport)) {
            /* A rejected standalone Start says nothing about the selected
             * device. Do not invalidate the binding for other controllers. */
            if (!start_only || available) {
                s_android_start_bound = true;
                s_android_start_device_available = available;
            }
            if (!available) {
                gui_app_set_status(app, "Device list changed. Select the capture device again.");
            } else {
                s_android_start_device = app->devices[index];
#ifdef ENABLE_RTLSDR
                s_android_start_rtl_revision = rtl_revision;
#endif
                if (!start_only && (monitor || !app->is_capturing)) {
                    gui_app_select_capture_device_async(app, index, monitor, false);
                }
            }
        }
        return;
    }

    /* Revalidate after the main loop's hotplug poll, including a request
     * whose Device arrived before its Start. */
    if ((commands & ~ANDROID_SERVER_TARGETED_START) == ANDROID_SERVER_START &&
        atomic_compare_exchange_strong(&s_android_server_control, &commands, 0u)) {
        if (!android_server_start_target_matches(app)) {
            /* Keep failed identity bound. Repeated Start must never fall back
             * to the replacement now occupying the selected slot. */
            s_android_start_device_available = false;
            gui_app_set_status(app, "Requested capture device changed. Select it again.");
        } else if (!app->is_capturing) {
            gui_app_start_capture_async(app);
        }
    }
}
#endif

void gui_net_poll_commands(gui_app_t *app) {
    if (!app) return;
    /* Transition worker owns the net globals while it runs; skip the frame. */
#ifdef __ANDROID__
    if (gui_net_capture_controls_locked(app)) return;
    /* The old listener may have accepted Stop even if the replacement bind
     * failed. Dispatch before polling the replacement listener's commands. */
    if (atomic_exchange(&s_android_rebind_stop, false) &&
        app->settings.net_mode == GUI_NET_MODE_SERVER) {
        gui_app_stop_server_capture_async(app);
        return;
    }
#else
    if (atomic_load(&s_transition_running)) return;
#endif
    if(gui_monitor_server_active())gui_monitor_server_poll_settings(app);
    /* Server mode: execute queued commands locally on the main thread. */
    if (s_server || gui_monitor_server_active()) {
#ifdef __ANDROID__
        android_poll_server_capture(app);
#else
        if (atomic_exchange(&app->net_cmd_start, false)) {
            if (!app->is_capturing) {
                fprintf(stderr, "[NET] server: executing /start\n");
                (void)gui_app_start_capture(app);
            }
        }
        if (atomic_exchange(&app->net_cmd_stop, false)) {
            if (app->is_capturing || gui_playback_is_starting(app)) {
                fprintf(stderr, "[NET] server: executing /stop\n");
                gui_app_stop_capture(app);
            }
        }
#endif
        /* Distinct command channels preserve each protocol's semantics when
         * both kinds of client are connected to this Server at once. */
        uint64_t monitor_record_id=0;
        int monitor_record=gui_monitor_server_take_record(app,&monitor_record_id);
        if(monitor_record){
            unsigned result=0; /* 0=success, 1=failed, 2=pending GUI confirmation */
            char reason[384]={0};
            if(monitor_record==3){
                gui_record_cancel_capture_confirmation(app);
                if(app->is_recording){
                    fprintf(stderr,"[M-SERVER] executing /monitor/record off\n");
                    gui_app_stop_recording_for(app, GUI_STOP_REASON_REMOTE);
                }
            }else if(!app->is_capturing){
                result=1;
                snprintf(reason,sizeof(reason),"Start capture first");
            }else if(app->is_recording){
                result=1;
                snprintf(reason,sizeof(reason),"Recording is already running");
            }else if(gui_record_is_finalizing()){
                result=1;
                snprintf(reason,sizeof(reason),"Previous recording is finalizing");
            }else{
                bool local=monitor_record==2;
                fprintf(stderr,"[M-SERVER] executing /monitor/record on (local=%d)\n",local);
                if(!local || gui_monitor_local_save_begin()==0){
                    int record_rc=gui_app_start_recording(app);
                    if(record_rc==0){
                        fprintf(stderr,"[M-SERVER] recording started (local=%d)\n",local);
                    }else{
                        result=record_rc==1?2:1;
                        const char *detail=app->status_message[0]?app->status_message:
                            "recording did not start";
                        snprintf(reason,sizeof(reason),"%s",detail);
                        if(strstr(detail,"Output directory") && app->settings.output_path[0]){
                            size_t n=strlen(reason);
                            snprintf(reason+n,sizeof(reason)-n," (%s)",app->settings.output_path);
                        }
                        fprintf(stderr,
                                "[M-SERVER] recording did NOT start: rc=%d (%s), output_path='%s', reason='%s'\n",
                                record_rc,record_rc==1?"awaiting overwrite confirmation":"error",
                                app->settings.output_path,detail);
                        if(local)(void)gui_monitor_local_save_end(false);
                    }
                }else{
                    result=1;
                    snprintf(reason,sizeof(reason),"Local Save rejected: receiver unavailable");
                    gui_app_set_status(app,reason);
                    fprintf(stderr,"[M-LOCAL] Record rejected: receiver unavailable\n");
                }
            }
            gui_monitor_server_record_result(monitor_record_id,result,reason);
        }
#ifdef __ANDROID__
        unsigned server_record = atomic_exchange(&s_android_server_record, 0u);
        if (server_record & ANDROID_SERVER_RECORD_ON) {
#else
        if (atomic_exchange(&app->net_cmd_record_on, false)) {
#endif
            if (app->is_capturing && !app->is_recording) {
                fprintf(stderr, "[NET] server: executing /record on\n");
                int record_rc = gui_app_start_recording(app); /* legacy always records to server */
                if (record_rc != 0)
                    fprintf(stderr,
                            "[NET] server: /record on did NOT start: rc=%d (%s), output_path='%s', reason='%s'\n",
                            record_rc, record_rc == 1 ? "awaiting overwrite confirmation" : "error",
                            app->settings.output_path,
                            app->status_message[0] ? app->status_message : "no status provided");
            }
        }
#ifdef __ANDROID__
        if (server_record & ANDROID_SERVER_RECORD_OFF) {
#else
        if (atomic_exchange(&app->net_cmd_record_off, false)) {
#endif
            gui_record_cancel_capture_confirmation(app);
            if (app->is_recording) {
                fprintf(stderr, "[NET] server: executing /record off\n");
                gui_app_stop_recording_for(app, GUI_STOP_REASON_REMOTE);
            }
        }
#ifndef __ANDROID__
        if (atomic_exchange(&app->net_cmd_monitor_select_device, false)) {
            int n = atomic_exchange(&app->net_cmd_monitor_device_index, -1);
            if (!app->is_recording && n >= 0 && n < app->device_count &&
                n != app->selected_device) {
                bool restart = app->is_capturing;
                if (restart) gui_app_stop_capture(app);
                app->selected_device = n;
                app->settings.device_index = n;
                gui_settings_save(&app->settings);
                if (restart) (void)gui_app_start_capture(app);
                fprintf(stderr, "[M-SERVER] Selected capture device: %d\n", n);
            }
        }
        if (atomic_exchange(&app->net_cmd_select_device, false)) {
            int n = atomic_exchange(&app->net_cmd_device_index, 0);
            /* Keep the original RF /device rule: idle-only selection. */
            if (!app->is_capturing && !gui_playback_is_starting(app) &&
                n >= 0 && n < app->device_count) {
                fprintf(stderr, "[NET] server: executing /device %d\n", n);
                app->selected_device = n;
            }
        }
#endif
    }
    /* Client mode: the worker drains the command flags and forwards them; we
     * must NOT execute them locally. Nothing to do here for client. */
}

void gui_net_poll_mirror(gui_app_t *app) {
    if (!app) return;
    /* Transition worker owns the net globals while it runs; skip the frame. */
    if (atomic_load(&s_transition_running)) return;
    /* Staged M-Client local-profile/device restore: gui_monitor_client_stop
     * (possibly driven by the transition worker) defers its app->settings and
     * app->devices writes here, on their owning main thread. */
    (void)gui_monitor_client_take_pending_restore(app);
#ifdef __ANDROID__
    /* Keep capture controls locked until this same poll has both restored
     * the local profile and rebuilt the device catalogue. */
    if (!gui_app_capture_busy() && atomic_load(&app->net_reenumerate_pending)) {
        gui_app_enumerate_devices(app);
        atomic_store(&app->net_reenumerate_pending, false);
    }
    if (s_deferred_force_mode == app->settings.net_mode && !gui_app_capture_busy()) {
        if (gui_net_request_apply_mode(app, s_deferred_force_mode, true) == 0) return;
        gui_net_set_status(app, "Could not apply deferred network settings");
    }
#endif
    if(app->settings.net_mode==GUI_NET_MODE_MONITOR_CLIENT) {
        gui_monitor_client_sync_main(app);
        if(gui_monitor_client_connected()) {
            uint32_t rate=gui_monitor_client_peer_rate();
            if(rate)atomic_store(&app->sample_rate,rate);
            /* Server counters are authoritative; M-Client has no RF ingest. */
            atomic_store(&app->frame_count,gui_monitor_client_peer_frames());
            atomic_store(&app->error_count,gui_monitor_client_peer_errors());
            atomic_store(&app->missed_frame_count,gui_monitor_client_peer_missed());
        } else {
            /* Do not continue showing a stale remote capture after disconnect. */
            atomic_store(&app->frame_count,0);
            atomic_store(&app->error_count,0);
            atomic_store(&app->missed_frame_count,0);
        }
    }
    if (s_client && !s_client->monitor_only) {
        /* Apply staged device list to the local app (main thread). */
        if (s_client->staged_dirty) {
            net_mutex_lock(&s_client->dev_mtx);
            int count = s_client->staged_device_count;
            if (count > MAX_DEVICES) count = MAX_DEVICES;
            for (int i = 0; i < count; i++) {
                app->devices[i] = s_client->staged_devices[i];
            }
            app->device_count = count;
            int sel = s_client->staged_selected;
            if (sel >= 0 && sel < count) app->selected_device = sel;
            s_client->staged_dirty = false;
            net_mutex_unlock(&s_client->dev_mtx);
        }
        /* Drive ingest start/stop from peer capture state (main thread). */
        bool want = atomic_load(&s_client->ingest_want);
        bool active = atomic_load(&s_client->ingest_active);
        if (want && !active && atomic_load(&s_client->connected)) {
            client_start_ingest(app, s_client);
        } else if (!want && active) {
            client_finish_recording(app, true);
            client_stop_ingest(app, s_client);
        } else if (active && atomic_load(&s_client->rf_stream_ended)) {
            /* Clean: the server's capture ended and every RF byte of it is
             * in the ring (client_pump_thread), however late it came. The
             * recording then ends complete at that byte, not as a loss. */
            const bool clean = atomic_load(&s_client->rf_stream_clean);
            const uint64_t now_ms = get_time_ms();
            if (clean && !s_client->clean_end_since_ms)
                s_client->clean_end_since_ms = now_ms ? now_ms : 1;
            /* Its audio is sent just behind the RF: let the last of it in
             * before the recording takes its stop point. */
            const bool audio_pending = clean && app->is_recording &&
                !atomic_load(&s_client->audio_stream_ended) &&
                now_ms - s_client->clean_end_since_ms < NET_CLIENT_AUDIO_TAIL_MS;
            if (!audio_pending) {
                client_finish_recording(app, !clean);
                if (clean && !s_client->clean_end_revoked) {
                    /* Only now: the recording has its stop point. */
                    net_mutex_lock(&s_client->stream_mtx);
                    client_revoke_streams_locked(s_client);
                    net_mutex_unlock(&s_client->stream_mtx);
                    s_client->clean_end_revoked = true;
                }
                // Keep both pumps fenced until the RF consumer drops the old
                // connection's queued tail. WAV uses a fresh start cursor.
                if (gui_extract_discard_client_rf(app)) {
                    atomic_store(&s_client->rf_stream_clean, false);
                    atomic_store(&s_client->audio_stream_ended, false);
                    s_client->clean_end_since_ms = 0;
                    s_client->clean_end_revoked = false;
                    atomic_store(&s_client->rf_stream_ended, false);
                }
            }
        } else if (active && app->is_recording &&
                   !atomic_load(&s_client->peer_capture_boundaries) &&
                   !gui_net_client_peer_capturing(app)) {
            client_finish_recording(app, true);
        }
        /* Mirror peer sample rate into app for display. The local capture
         * path updates app->sample_rate from stream metadata every frame;
         * the network client only gets the rate from /stats, so update it
         * every mirror poll (not just at ingest start) so the display time
         * axis stays 1:1 with the server when the server's feed rate changes. */
        int psr = atomic_load(&s_client->peer_sample_rate);
        if (psr > 0) atomic_store(&app->sample_rate, (uint32_t)psr);
    }
}

bool gui_net_client_request_start(gui_app_t *app) {
    if (!app) return false;
    if (app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT)
        return !gui_net_transition_busy() && gui_monitor_client_request_start(app);
    atomic_store(&app->net_cmd_start, true);
    return true;
}

void gui_net_client_request_stop(gui_app_t *app) {
    if (!app) return;
    atomic_store(&app->net_cmd_stop, true);
}

void gui_net_client_request_record(gui_app_t *app, bool on) {
    if (!app) return;
    if (on) atomic_store(&app->net_cmd_record_on, true);
    else atomic_store(&app->net_cmd_record_off, true);
}

bool gui_net_client_request_device(gui_app_t *app, int device_index) {
    if (!app || gui_net_transition_busy()) return false;
    if (app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT)
        return gui_monitor_client_request_device(app, device_index);
    atomic_store(&app->net_cmd_device_index, device_index);
    atomic_store(&app->net_cmd_select_device, true);
    return true;
}

/* Discovery: return the current count of discovered servers (client mode). */
int gui_net_discovered_count(void) {
    if (!s_client || atomic_load(&s_transition_running)) return 0;
    net_mutex_lock(&s_client->disc_mtx);
    int n = s_client->discovered_count;
    net_mutex_unlock(&s_client->disc_mtx);
    return n;
}

/* Discovery: copy discovered server #index into the caller buffers. Returns
 * false if index is out of range or not in client mode. */
bool gui_net_get_discovered(int index, char *host, size_t host_cap,
                            uint16_t *port, char *name, size_t name_cap) {
    if (!s_client || atomic_load(&s_transition_running)) return false;
    bool ok = false;
    net_mutex_lock(&s_client->disc_mtx);
    if (index >= 0 && index < s_client->discovered_count) {
        const net_discovered_t *d = &s_client->discovered[index];
        if (host && host_cap) {
            snprintf(host, host_cap, "%s", d->host);
        }
        if (port) *port = d->port;
        if (name && name_cap) {
            snprintf(name, name_cap, "%s", d->name);
        }
        ok = true;
    }
    net_mutex_unlock(&s_client->disc_mtx);
    return ok;
}

/* Discovery: select discovered server #index as the connection target. Sets
 * the client host/port settings and re-applies mode so the worker reconnects. */
void gui_net_select_discovered(gui_app_t *app, int index) {
    if (!app || !s_client || atomic_load(&s_transition_running)) return;
    if (!s_client->monitor_only && app->is_recording) {
        gui_net_set_status(app, "Finish recording before changing the Client host");
        return;
    }
    char host[64] = {0};
    uint16_t port = 0;
    char name[64] = {0};
    if (!gui_net_get_discovered(index, host, sizeof(host), &port, name, sizeof(name))) {
        return;
    }
    if (!s_client->monitor_only) gui_record_cancel_capture_confirmation(app);
    snprintf(app->settings.net_client_host, sizeof(app->settings.net_client_host), "%s", host);
    app->settings.net_client_port = port;
    snprintf(app->settings.net_client_port_str, sizeof(app->settings.net_client_port_str), "%u", (unsigned)port);
    gui_settings_save(&app->settings);
    char msg[160];
    if (app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT && s_client->monitor_only) {
        /* Only the independent /monitor/status handshake can connect. */
        if(gui_monitor_client_start(app,host,port)==0)
            snprintf(msg,sizeof(msg),"Monitor & Remote connecting to %s:%u (%s)",host,(unsigned)port,name);
        else
            snprintf(msg,sizeof(msg),"Monitor & Remote failed to connect to %s:%u",host,(unsigned)port);
    } else if (app->settings.net_mode == GUI_NET_MODE_CLIENT && !s_client->monitor_only) {
        /* Async: the legacy worker restart joins threads with socket
         * timeouts; never stall the render thread on a discovered click.
         * Same mode, new host: force the re-apply. */
        (void)gui_net_request_apply_mode(app, GUI_NET_MODE_CLIENT, true);
        snprintf(msg, sizeof(msg), "Connecting to discovered server %s:%u (%s)", host, (unsigned)port, name);
    } else {
        return;
    }
    gui_net_set_status(app, msg);
}

/* True when client connection is active at the worker level (connected or
 * currently trying). Used by the UI Action button label/state. */
bool gui_net_client_connection_running(const gui_app_t *app) {
    if (atomic_load(&s_transition_running)) return false;
    if(app && app->settings.net_mode==GUI_NET_MODE_MONITOR_CLIENT)
        return gui_monitor_client_running();
    if (!s_client) return false;
    return atomic_load(&s_client->worker_started);
}

bool gui_net_client_wav_ready(const gui_app_t *app) {
    if (!app || gui_net_transition_busy() || !s_client ||
        s_client->app != app || s_client->monitor_only) return false;
    net_client_t *cli = s_client;
    net_mutex_lock(&cli->stream_mtx);
    bool ready = atomic_load(&cli->audio_stream_live) &&
                 atomic_load(&app->net_rf_client_stream_live);
    net_mutex_unlock(&cli->stream_mtx);
    return ready;
}

bool gui_net_client_peer_capturing(const gui_app_t *app) {
    if (atomic_load(&s_transition_running)) return false;
    if(app && app->settings.net_mode==GUI_NET_MODE_MONITOR_CLIENT)
        return gui_monitor_client_connected() && gui_monitor_client_peer_state()>=1;
    if (!s_client) return false;
    if (!atomic_load(&s_client->connected)) return false;
    return atomic_load(&s_client->peer_state) >= 1;
}

/* Toggle client connect/disconnect while remaining in Client mode:
 * - if currently connected, stop worker (disconnect; keep discovery alive)
 * - if disconnected, (re)start worker using current host:port settings. */
void gui_net_client_toggle_connection(gui_app_t *app) {
    if (!app) return;
    if (atomic_load(&s_transition_running)) {
        gui_app_set_status(app, "Network mode switch in progress");
        return;
    }
    if (app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT) {
        if(gui_monitor_client_running()) {
            gui_monitor_client_stop();
            gui_net_set_status(app,"Monitor & Remote disconnected (discovery still active)");
        } else if(app->settings.net_client_host[0]) {
            long p=atol(app->settings.net_client_port_str);
            if(p<1||p>65535)p=app->settings.net_client_port;
            if(p<1||p>65535)p=8080;
            if(gui_monitor_client_start(app,app->settings.net_client_host,(uint16_t)p)==0)
                gui_net_set_status(app,"Monitor & Remote: verifying server");
        } else gui_net_set_status(app,"Select a discovered Server or enter host:port");
        return;
    }
    if (app->settings.net_mode != GUI_NET_MODE_CLIENT) {
        return;
    }
    gui_net_init_globals();

    long p = atol(app->settings.net_client_port_str);
    if (p < 1 || p > 65535) p = (long)app->settings.net_client_port;
    if (p < 1 || p > 65535) p = 8080;
    app->settings.net_client_port = (uint16_t)p;
    const char *h = app->settings.net_client_host;

    if (!s_client) {
        (void)gui_net_request_apply_mode(app, GUI_NET_MODE_CLIENT, true);
        return;
    }

    bool connected_now = atomic_load(&s_client->connected);
    if (connected_now) {
        gui_record_cancel_capture_confirmation(app);
        client_stop_worker(s_client);
        if (h && h[0]) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Client disconnected from %s:%u", h, (unsigned)p);
            gui_net_set_status(app, msg);
        } else {
            gui_net_set_status(app, "Client disconnected (discovery still active)");
        }
        return;
    }

    if (!h || !h[0]) {
        gui_net_set_status(app, "Client mode: select a discovered server or enter host:port");
        return;
    }

    snprintf(s_client->host, sizeof(s_client->host), "%s", h);
    s_client->port = (uint16_t)p;
    if (atomic_load(&s_client->worker_started)) {
        client_stop_worker(s_client);
    }
    if (client_start_worker(s_client) != 0) {
        gui_net_set_status(app, "Failed to start client worker");
        return;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "Network client connecting to %s:%u", h, (unsigned)p);
    gui_net_set_status(app, msg);
}
