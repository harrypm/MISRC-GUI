/*
 * MISRC GUI - stop callout (see gui_stop_callout.h for the protocol).
 *
 * One worker thread per endpoint owns every socket. It is the hub (listening
 * on 127.0.0.1) when it can bind the port, otherwise a client of whoever
 * holds it. announce() only queues a line; the worker sends it within one
 * select slice (100 ms). Incoming stops wait in a one-slot mailbox (the
 * newest wins) for the main thread's take_stop().
 */
#include "gui_stop_callout.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
#define STOP_CALLOUT_STUB 1
#else
#define STOP_CALLOUT_STUB 0
#endif

static const char *const k_reason_names[GUI_STOP_REASON_COUNT] = {
    "manual", "level", "dropout", "timer", "remote",
    "external", "capture", "disk", "error", "exit"
};

const char *gui_stop_reason_name(gui_stop_reason_t reason) {
    if ((int)reason < 0 || reason >= GUI_STOP_REASON_COUNT) return "manual";
    return k_reason_names[reason];
}

#if STOP_CALLOUT_STUB

gui_stop_callout_t *gui_stop_callout_create(const char *app_id, uint16_t port) {
    (void)app_id; (void)port; return NULL;
}
void gui_stop_callout_destroy(gui_stop_callout_t *h) { (void)h; }
void gui_stop_callout_announce(gui_stop_callout_t *h, gui_stop_reason_t r) { (void)h; (void)r; }
void gui_stop_callout_announce_word(gui_stop_callout_t *h, const char *r) { (void)h; (void)r; }
bool gui_stop_callout_take_stop(gui_stop_callout_t *h, char *a, char *r) {
    (void)h; if (a) a[0] = 0; if (r) r[0] = 0; return false;
}
gui_stop_callout_role_t gui_stop_callout_role(gui_stop_callout_t *h, int *peers) {
    (void)h; if (peers) *peers = 0; return GUI_STOP_CALLOUT_OFF;
}
void gui_stop_callout_peer_names(gui_stop_callout_t *h, char *buf, size_t cap) {
    (void)h; if (buf && cap) buf[0] = 0;
}

#else /* sockets */

#include "../../common/threading.h"

#ifdef _WIN32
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
#include <windows.h>
typedef SOCKET sc_sock_t;
#define SC_INVALID INVALID_SOCKET
#define sc_close(s) closesocket(s)
typedef CRITICAL_SECTION sc_mutex_t;
#define sc_mutex_init(m) InitializeCriticalSection(m)
#define sc_mutex_destroy(m) DeleteCriticalSection(m)
#define sc_mutex_lock(m) EnterCriticalSection(m)
#define sc_mutex_unlock(m) LeaveCriticalSection(m)
static uint64_t sc_now_ms(void) { return (uint64_t)GetTickCount64(); }
#else
#include <errno.h>
#include <pthread.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
typedef int sc_sock_t;
#define SC_INVALID (-1)
#define sc_close(s) close(s)
typedef pthread_mutex_t sc_mutex_t;
#define sc_mutex_init(m) ((void)pthread_mutex_init(m, NULL))
#define sc_mutex_destroy(m) ((void)pthread_mutex_destroy(m))
#define sc_mutex_lock(m) ((void)pthread_mutex_lock(m))
#define sc_mutex_unlock(m) ((void)pthread_mutex_unlock(m))
static uint64_t sc_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}
#endif

#define SC_LINE 256
#define SC_MAX_CLIENTS 16
#define SC_OUTBOX 16
#define SC_RETRY_MS 1000           /* no hub, no client: try again */
#define SC_HELLO_WAIT_MS 3000      /* a hub that never says hello is not MISRC */
#define SC_BUSY_RETRY_MS 10000     /* port held by another program */

typedef struct {
    sc_sock_t fd;
    char rx[SC_LINE];
    size_t rx_len;
    char app[GUI_STOP_CALLOUT_WORD];
} sc_peer_t;

struct gui_stop_callout {
    char app_id[GUI_STOP_CALLOUT_WORD];
    uint16_t port;
    thrd_t thread;
    atomic_bool stop;

    sc_mutex_t mtx;                 /* outbox, mailbox, role, peer names */
    char outbox[SC_OUTBOX][SC_LINE];
    int out_count;
    bool mail_full;
    char mail_app[GUI_STOP_CALLOUT_WORD];
    char mail_reason[GUI_STOP_CALLOUT_WORD];
    gui_stop_callout_role_t role;
    int peers;
    char peer_names[SC_MAX_CLIENTS * (GUI_STOP_CALLOUT_WORD + 2)];

    /* worker-only state */
    sc_sock_t listen_fd;
    sc_peer_t clients[SC_MAX_CLIENTS];
    sc_peer_t hub;                  /* client role: the connection to the hub */
    bool hub_hello;
    uint64_t hub_connected_ms;
    uint64_t next_try_ms;
};

static bool sc_valid(sc_sock_t fd) { return fd != SC_INVALID; }

/* Protocol word: [A-Za-z0-9._-], 1..31 chars; anything else is dropped. */
static void sc_word(char *dst, const char *src, size_t n) {
    size_t o = 0;
    for (size_t i = 0; src && src[i] && i < n && o + 1 < GUI_STOP_CALLOUT_WORD; i++) {
        char c = src[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-')
            dst[o++] = c;
    }
    dst[o] = 0;
}

/* Value of key=... in a line ("" when absent). */
static void sc_field(const char *line, const char *key, char *out) {
    size_t klen = strlen(key);
    out[0] = 0;
    for (const char *p = line; p && *p; ) {
        while (*p == ' ') p++;
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t n = strcspn(v, " ");
            sc_word(out, v, n);
            return;
        }
        p = strchr(p, ' ');
    }
}

static void sc_set_send_timeout(sc_sock_t fd) {
#ifdef _WIN32
    DWORD ms = 500;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof(ms));
#else
    struct timeval tv = { 0, 500000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&on, sizeof(on));
#endif
}

static bool sc_send_line(sc_sock_t fd, const char *line) {
    size_t n = strlen(line);
    const char *p = line;
    while (n) {
#ifdef _WIN32
        int k = send(fd, p, (int)n, 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
#else
        ssize_t k = send(fd, p, n, 0);
#endif
        if (k <= 0) {
#ifndef _WIN32
            if (k < 0 && errno == EINTR) continue;
#endif
            return false;
        }
        p += k;
        n -= (size_t)k;
    }
    return true;
}

static void sc_peer_close(sc_peer_t *p) {
    if (sc_valid(p->fd)) sc_close(p->fd);
    p->fd = SC_INVALID;
    p->rx_len = 0;
    p->app[0] = 0;
}

static void sc_publish_state(gui_stop_callout_t *h, gui_stop_callout_role_t role) {
    char names[sizeof(h->peer_names)] = {0};
    int peers = 0;
    if (role == GUI_STOP_CALLOUT_HUB) {
        for (int i = 0; i < SC_MAX_CLIENTS; i++) {
            if (!sc_valid(h->clients[i].fd)) continue;
            peers++;
            if (h->clients[i].app[0]) {
                if (names[0]) strncat(names, ", ", sizeof(names) - strlen(names) - 1);
                strncat(names, h->clients[i].app, sizeof(names) - strlen(names) - 1);
            }
        }
    } else if (role == GUI_STOP_CALLOUT_CLIENT) {
        peers = 1;
        snprintf(names, sizeof(names), "%s", h->hub.app[0] ? h->hub.app : "");
    }
    sc_mutex_lock(&h->mtx);
    h->role = role;
    h->peers = peers;
    memcpy(h->peer_names, names, sizeof(names));
    sc_mutex_unlock(&h->mtx);
}

static gui_stop_callout_role_t sc_role(gui_stop_callout_t *h) {
    sc_mutex_lock(&h->mtx);
    gui_stop_callout_role_t r = h->role;
    sc_mutex_unlock(&h->mtx);
    return r;
}

static void sc_hello(gui_stop_callout_t *h, sc_sock_t fd) {
    char line[SC_LINE];
    snprintf(line, sizeof(line), "hello app=%s proto=%d\n", h->app_id, GUI_STOP_CALLOUT_PROTO);
    (void)sc_send_line(fd, line);
}

static bool sc_try_hub(gui_stop_callout_t *h) {
    sc_sock_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (!sc_valid(fd)) return false;
    int on = 1;
#ifdef _WIN32
    /* Windows SO_REUSEADDR would let a second listener share the port. */
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on));
#else
    /* Rebind at once after a restart (TIME_WAIT); a second listener is still refused. */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(h->port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
        sc_close(fd);
        return false;
    }
    h->listen_fd = fd;
    sc_publish_state(h, GUI_STOP_CALLOUT_HUB);
    return true;
}

static bool sc_try_client(gui_stop_callout_t *h) {
    sc_sock_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (!sc_valid(fd)) return false;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(h->port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        sc_close(fd);
        return false;
    }
    sc_set_send_timeout(fd);
    h->hub.fd = fd;
    h->hub.rx_len = 0;
    h->hub.app[0] = 0;
    h->hub_hello = false;
    h->hub_connected_ms = sc_now_ms();
    sc_hello(h, fd);
    /* Shown as linked once the hub says hello (a silent owner is PORT_BUSY). */
    return true;
}

/* A complete line from a peer. from: the client slot (hub role), or -1 for
 * the hub connection (client role). */
static void sc_handle_line(gui_stop_callout_t *h, int from, char *line) {
    char verb[16];
    size_t vn = strcspn(line, " ");
    if (vn == 0 || vn >= sizeof(verb)) return;
    memcpy(verb, line, vn);
    verb[vn] = 0;
    sc_peer_t *peer = from >= 0 ? &h->clients[from] : &h->hub;
    if (strcmp(verb, "hello") == 0) {
        sc_field(line, "app", peer->app);
        if (from < 0) h->hub_hello = true;
        sc_publish_state(h, from >= 0 ? GUI_STOP_CALLOUT_HUB : GUI_STOP_CALLOUT_CLIENT);
        return;
    }
    if (strcmp(verb, "stop") != 0) return;
    char app[GUI_STOP_CALLOUT_WORD], reason[GUI_STOP_CALLOUT_WORD];
    sc_field(line, "app", app);
    sc_field(line, "reason", reason);
    if (!app[0]) snprintf(app, sizeof(app), "%s", peer->app[0] ? peer->app : "unknown");
    if (!reason[0]) snprintf(reason, sizeof(reason), "manual");
    sc_mutex_lock(&h->mtx);
    h->mail_full = true;
    snprintf(h->mail_app, sizeof(h->mail_app), "%s", app);
    snprintf(h->mail_reason, sizeof(h->mail_reason), "%s", reason);
    sc_mutex_unlock(&h->mtx);
    if (from >= 0) {
        /* Hub: pass it on to every other client, in the canonical form. */
        char out[SC_LINE];
        snprintf(out, sizeof(out), "stop app=%s reason=%s\n", app, reason);
        for (int i = 0; i < SC_MAX_CLIENTS; i++) {
            if (i == from || !sc_valid(h->clients[i].fd)) continue;
            if (!sc_send_line(h->clients[i].fd, out)) sc_peer_close(&h->clients[i]);
        }
    }
}

/* Read what is waiting; false when the peer closed or broke the protocol. */
static bool sc_read_peer(gui_stop_callout_t *h, int from) {
    sc_peer_t *p = from >= 0 ? &h->clients[from] : &h->hub;
    char buf[SC_LINE];
#ifdef _WIN32
    int k = recv(p->fd, buf, (int)sizeof(buf), 0);
#else
    ssize_t k = recv(p->fd, buf, sizeof(buf), 0);
#endif
    if (k <= 0) return false;
    for (int i = 0; i < (int)k; i++) {
        char c = buf[i];
        if (c == '\r') continue;
        if (c == '\n') {
            p->rx[p->rx_len] = 0;
            sc_handle_line(h, from, p->rx);
            p->rx_len = 0;
            if (!sc_valid(p->fd)) return false;
            continue;
        }
        if (p->rx_len + 1 >= SC_LINE) return false;   /* no newline in 255 bytes */
        p->rx[p->rx_len++] = c;
    }
    return true;
}

static void sc_drop_hub_link(gui_stop_callout_t *h, gui_stop_callout_role_t next, uint64_t retry_ms) {
    sc_peer_close(&h->hub);
    h->hub_hello = false;
    h->next_try_ms = sc_now_ms() + retry_ms;
    sc_publish_state(h, next);
}

static void sc_flush_outbox(gui_stop_callout_t *h) {
    char lines[SC_OUTBOX][SC_LINE];
    int n;
    sc_mutex_lock(&h->mtx);
    n = h->out_count;
    memcpy(lines, h->outbox, sizeof(lines[0]) * (size_t)n);
    h->out_count = 0;
    sc_mutex_unlock(&h->mtx);
    for (int j = 0; j < n; j++) {
        if (sc_valid(h->listen_fd)) {
            for (int i = 0; i < SC_MAX_CLIENTS; i++) {
                if (sc_valid(h->clients[i].fd) && !sc_send_line(h->clients[i].fd, lines[j]))
                    sc_peer_close(&h->clients[i]);
            }
        } else if (sc_valid(h->hub.fd)) {
            if (!sc_send_line(h->hub.fd, lines[j]))
                sc_drop_hub_link(h, GUI_STOP_CALLOUT_SEARCHING, 0);
        }
        /* With no link the line is dropped: a stop is only news while it happens. */
    }
}

static bool sc_outbox_empty(gui_stop_callout_t *h) {
    sc_mutex_lock(&h->mtx);
    bool empty = h->out_count == 0;
    sc_mutex_unlock(&h->mtx);
    return empty;
}

static int sc_worker(void *arg) {
    gui_stop_callout_t *h = (gui_stop_callout_t *)arg;
    uint64_t drain_until = 0;
    for (;;) {
        uint64_t now = sc_now_ms();
        if (atomic_load(&h->stop)) {
            /* Shutdown: give a queued stop (reason exit) up to 0.5 s to go out. */
            if (!drain_until) drain_until = now + 500;
            if (sc_outbox_empty(h) || now >= drain_until) break;
        }

        if (!sc_valid(h->listen_fd) && !sc_valid(h->hub.fd) && now >= h->next_try_ms) {
            if (!sc_try_hub(h) && !sc_try_client(h)) {
                h->next_try_ms = now + SC_RETRY_MS;
                if (sc_role(h) != GUI_STOP_CALLOUT_PORT_BUSY)
                    sc_publish_state(h, GUI_STOP_CALLOUT_SEARCHING);
            }
        }
        /* (now was read before a connect above: compare without subtracting.) */
        if (sc_valid(h->hub.fd) && !h->hub_hello && now > h->hub_connected_ms + SC_HELLO_WAIT_MS)
            sc_drop_hub_link(h, GUI_STOP_CALLOUT_PORT_BUSY, SC_BUSY_RETRY_MS);

        sc_flush_outbox(h);

        fd_set rd;
        FD_ZERO(&rd);
        sc_sock_t maxfd = 0;
#define SC_ADD(fd_) do { FD_SET((fd_), &rd); if ((fd_) > maxfd) maxfd = (fd_); } while (0)
        if (sc_valid(h->listen_fd)) SC_ADD(h->listen_fd);
        for (int i = 0; i < SC_MAX_CLIENTS; i++)
            if (sc_valid(h->clients[i].fd)) SC_ADD(h->clients[i].fd);
        if (sc_valid(h->hub.fd)) SC_ADD(h->hub.fd);
#undef SC_ADD
        bool any = sc_valid(h->listen_fd) || sc_valid(h->hub.fd);
        if (!any) {
            thrd_sleep_ms(100);
            continue;
        }
        struct timeval tv = { 0, 100000 };
        int ready = select((int)maxfd + 1, &rd, NULL, NULL, &tv);
        if (ready <= 0) continue;

        bool changed = false;
        if (sc_valid(h->listen_fd) && FD_ISSET(h->listen_fd, &rd)) {
            sc_sock_t c = accept(h->listen_fd, NULL, NULL);
            if (sc_valid(c)) {
                int slot = -1;
                for (int i = 0; i < SC_MAX_CLIENTS; i++)
                    if (!sc_valid(h->clients[i].fd)) { slot = i; break; }
                if (slot < 0) {
                    sc_close(c);
                } else {
                    sc_set_send_timeout(c);
                    h->clients[slot].fd = c;
                    h->clients[slot].rx_len = 0;
                    h->clients[slot].app[0] = 0;
                    sc_hello(h, c);
                    changed = true;
                }
            }
        }
        for (int i = 0; i < SC_MAX_CLIENTS; i++) {
            if (sc_valid(h->clients[i].fd) && FD_ISSET(h->clients[i].fd, &rd) && !sc_read_peer(h, i)) {
                sc_peer_close(&h->clients[i]);
                changed = true;
            }
        }
        if (changed) sc_publish_state(h, GUI_STOP_CALLOUT_HUB);
        if (sc_valid(h->hub.fd) && FD_ISSET(h->hub.fd, &rd) && !sc_read_peer(h, -1)) {
            /* The hub went away: try to take over at once. */
            sc_drop_hub_link(h, GUI_STOP_CALLOUT_SEARCHING, 0);
        }
    }
    for (int i = 0; i < SC_MAX_CLIENTS; i++) sc_peer_close(&h->clients[i]);
    sc_peer_close(&h->hub);
    if (sc_valid(h->listen_fd)) sc_close(h->listen_fd);
    h->listen_fd = SC_INVALID;
    return 0;
}

gui_stop_callout_t *gui_stop_callout_create(const char *app_id, uint16_t port) {
    if (port == 0) return NULL;
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return NULL;   /* counted; destroy balances it */
#endif
    gui_stop_callout_t *h = (gui_stop_callout_t *)calloc(1, sizeof(*h));
    if (!h) {
#ifdef _WIN32
        WSACleanup();
#endif
        return NULL;
    }
    sc_word(h->app_id, app_id ? app_id : "app", app_id ? strlen(app_id) : 3);
    if (!h->app_id[0]) snprintf(h->app_id, sizeof(h->app_id), "app");
    h->port = port;
    h->listen_fd = SC_INVALID;
    h->hub.fd = SC_INVALID;
    for (int i = 0; i < SC_MAX_CLIENTS; i++) h->clients[i].fd = SC_INVALID;
    h->role = GUI_STOP_CALLOUT_SEARCHING;
    atomic_init(&h->stop, false);
    sc_mutex_init(&h->mtx);
    if (thrd_create(&h->thread, sc_worker, h) != thrd_success) {
        sc_mutex_destroy(&h->mtx);
        free(h);
#ifdef _WIN32
        WSACleanup();
#endif
        return NULL;
    }
    return h;
}

void gui_stop_callout_destroy(gui_stop_callout_t *h) {
    if (!h) return;
    atomic_store(&h->stop, true);
    thrd_join(h->thread, NULL);
    sc_mutex_destroy(&h->mtx);
    free(h);
#ifdef _WIN32
    WSACleanup();
#endif
}

void gui_stop_callout_announce_word(gui_stop_callout_t *h, const char *reason) {
    if (!h) return;
    char word[GUI_STOP_CALLOUT_WORD];
    sc_word(word, reason, reason ? strlen(reason) : 0);
    if (!word[0]) snprintf(word, sizeof(word), "manual");
    sc_mutex_lock(&h->mtx);
    if (h->out_count < SC_OUTBOX) {
        snprintf(h->outbox[h->out_count++], SC_LINE, "stop app=%s reason=%s\n", h->app_id, word);
    }
    sc_mutex_unlock(&h->mtx);
}

void gui_stop_callout_announce(gui_stop_callout_t *h, gui_stop_reason_t reason) {
    gui_stop_callout_announce_word(h, gui_stop_reason_name(reason));
}

bool gui_stop_callout_take_stop(gui_stop_callout_t *h, char *app, char *reason) {
    if (app) app[0] = 0;
    if (reason) reason[0] = 0;
    if (!h) return false;
    sc_mutex_lock(&h->mtx);
    bool got = h->mail_full;
    if (got) {
        if (app) snprintf(app, GUI_STOP_CALLOUT_WORD, "%s", h->mail_app);
        if (reason) snprintf(reason, GUI_STOP_CALLOUT_WORD, "%s", h->mail_reason);
        h->mail_full = false;
    }
    sc_mutex_unlock(&h->mtx);
    return got;
}

gui_stop_callout_role_t gui_stop_callout_role(gui_stop_callout_t *h, int *peers) {
    if (peers) *peers = 0;
    if (!h) return GUI_STOP_CALLOUT_OFF;
    sc_mutex_lock(&h->mtx);
    gui_stop_callout_role_t r = h->role;
    if (peers) *peers = h->peers;
    sc_mutex_unlock(&h->mtx);
    return r;
}

void gui_stop_callout_peer_names(gui_stop_callout_t *h, char *buf, size_t cap) {
    if (!buf || !cap) return;
    buf[0] = 0;
    if (!h) return;
    sc_mutex_lock(&h->mtx);
    snprintf(buf, cap, "%s", h->peer_names);
    sc_mutex_unlock(&h->mtx);
}

#endif /* sockets */

/* ---- The app's own endpoint --------------------------------------------- */

static gui_stop_callout_t *s_app_callout;
static uint16_t s_app_port;

void gui_stop_callout_app_start(void) {
#if !STOP_CALLOUT_STUB
    if (s_app_callout) return;
    long port = GUI_STOP_CALLOUT_DEFAULT_PORT;
    const char *env = getenv("MISRC_STOP_CALLOUT_PORT");
    if (env && *env) {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end && *end == 0 && v >= 0 && v <= 65535) port = v;
    }
    s_app_port = (uint16_t)port;
    s_app_callout = gui_stop_callout_create("misrc-gui", s_app_port);
#endif
}

void gui_stop_callout_app_shutdown(void) {
    gui_stop_callout_destroy(s_app_callout);
    s_app_callout = NULL;
}

void gui_stop_callout_app_announce(gui_stop_reason_t reason) {
    gui_stop_callout_announce(s_app_callout, reason);
}

bool gui_stop_callout_app_take_stop(char *app, char *reason) {
    return gui_stop_callout_take_stop(s_app_callout, app, reason);
}

gui_stop_callout_role_t gui_stop_callout_app_role(int *peers) {
    return gui_stop_callout_role(s_app_callout, peers);
}

void gui_stop_callout_app_peer_names(char *buf, size_t cap) {
    gui_stop_callout_peer_names(s_app_callout, buf, cap);
}

uint16_t gui_stop_callout_app_port(void) {
    return s_app_callout ? s_app_port : 0;
}

/* Main thread only (written by the frame loop, read by the UI). */
static char s_last_app[GUI_STOP_CALLOUT_WORD];
static char s_last_reason[GUI_STOP_CALLOUT_WORD];
static bool s_last_followed;

void gui_stop_callout_app_set_last(const char *app, const char *reason, bool followed) {
    snprintf(s_last_app, sizeof(s_last_app), "%s", app ? app : "");
    snprintf(s_last_reason, sizeof(s_last_reason), "%s", reason ? reason : "");
    s_last_followed = followed;
}

bool gui_stop_callout_app_last(char *app, char *reason, bool *followed) {
    if (app) snprintf(app, GUI_STOP_CALLOUT_WORD, "%s", s_last_app);
    if (reason) snprintf(reason, GUI_STOP_CALLOUT_WORD, "%s", s_last_reason);
    if (followed) *followed = s_last_followed;
    return s_last_app[0] != 0;
}
