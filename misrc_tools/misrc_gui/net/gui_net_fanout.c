/*
 * MISRC GUI - broadcast fanout for the legacy /rf and /baseband streams.
 * See gui_net_fanout.h for the model.
 *
 * Layout by stream position (absolute bytes pushed):
 *
 *   spool files, oldest first        memory blocks              write_pos
 *   [seg][seg][seg ...........]      [blk][blk][blk]                |
 *
 * Every block and every spool file carries its own position, so the two
 * stores need not be contiguous with each other: data nobody subscribed to
 * is simply never stored. The spooler thread moves the oldest memory block
 * to the newest spool file once the memory backlog passes spool_start and a
 * subscriber that allows the spool still needs the block. Nothing on the
 * producer side ever waits for the disk or for a reader.
 *
 * Locking: f->mtx guards every field. Copies out of a block, spool file
 * reads and writes, allocation and release all run unlocked; a block is held
 * by a reference count and a spool file by a pin count while they do.
 */

#include "gui_net_fanout.h"
#include "../../common/file_utils.h"

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <process.h>
  #include <wchar.h>
#else
  #include <fcntl.h>
  #include <pthread.h>
  #include <time.h>
  #include <unistd.h>
  #ifndef O_CLOEXEC
  #define O_CLOEXEC 0
  #endif
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NF_MIB ((uint64_t)1024 * 1024)
#define NF_DEFAULT_SEGMENT_BYTES ((size_t)256 * 1024 * 1024)
#define NF_MAX_SEGMENT_BYTES     ((size_t)1024 * 1024 * 1024)
#define NF_SPOOL_IDLE_MS   200   /* spooler re-check when nothing wakes it */
#define NF_SPOOL_RETRY_MS  1000  /* pause after a spool fault */
#define NF_SPOOL_FAULT_HOLD_MS 5000  /* a fault is over this long after the disk last refused */
#define NF_PACE_POLL_MS    10    /* a paced reader re-reads its pacing source */

/* -------------------------------------------------------------------------
 * Lock, condition, clock
 * ------------------------------------------------------------------------- */

#ifdef _WIN32
typedef CRITICAL_SECTION nf_mutex_t;
typedef CONDITION_VARIABLE nf_cond_t;
#define nf_mutex_init(m)     InitializeCriticalSection(m)
#define nf_mutex_destroy(m)  DeleteCriticalSection(m)
#define nf_lock(m)           EnterCriticalSection(m)
#define nf_unlock(m)         LeaveCriticalSection(m)
#define nf_cond_init(c)      InitializeConditionVariable(c)
#define nf_cond_destroy(c)   ((void)0)
#define nf_cond_broadcast(c) WakeAllConditionVariable(c)
static void nf_cond_wait_ms(nf_cond_t *c, nf_mutex_t *m, uint64_t ms) {
    (void)SleepConditionVariableCS(c, m, (DWORD)ms);
}
static uint64_t nf_now_ms(void) { return (uint64_t)GetTickCount64(); }
typedef HANDLE nf_thread_t;
#define NF_THREAD_RESULT unsigned __stdcall
#define NF_THREAD_RETURN 0
#else
typedef pthread_mutex_t nf_mutex_t;
typedef pthread_cond_t nf_cond_t;
#define nf_mutex_init(m)     ((void)pthread_mutex_init(m, NULL))
#define nf_mutex_destroy(m)  ((void)pthread_mutex_destroy(m))
#define nf_lock(m)           ((void)pthread_mutex_lock(m))
#define nf_unlock(m)         ((void)pthread_mutex_unlock(m))
#define nf_cond_init(c)      ((void)pthread_cond_init(c, NULL))
#define nf_cond_destroy(c)   ((void)pthread_cond_destroy(c))
#define nf_cond_broadcast(c) ((void)pthread_cond_broadcast(c))
static void nf_cond_wait_ms(nf_cond_t *c, nf_mutex_t *m, uint64_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ms / 1000);
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    (void)pthread_cond_timedwait(c, m, &ts);
}
static uint64_t nf_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}
typedef pthread_t nf_thread_t;
#define NF_THREAD_RESULT void *
#define NF_THREAD_RETURN NULL
#endif

/* -------------------------------------------------------------------------
 * Spool files: read/write at an offset, no name left behind.
 *
 * POSIX: the file is unlinked as soon as it exists (O_TMPFILE where the
 * filesystem has it), Windows: FILE_FLAG_DELETE_ON_CLOSE. Either way the
 * space returns when the handle closes, including when the process dies, so
 * a crash cannot leave hundreds of GB behind.
 * ------------------------------------------------------------------------- */

#ifdef _WIN32
typedef HANDLE nf_file_t;
#define NF_FILE_NONE INVALID_HANDLE_VALUE

static void nf_file_error(char *err, size_t cap, bool *no_space) {
    DWORD code = GetLastError();
    if (no_space) *no_space = code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL;
    snprintf(err, cap, "Windows error %lu", (unsigned long)code);
}

static wchar_t *nf_wide(const char *utf8) {
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    wchar_t *wide = len > 0 ? (wchar_t *)malloc(sizeof(wchar_t) * (size_t)len) : NULL;
    if (wide && !MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, len)) {
        free(wide);
        wide = NULL;
    }
    return wide;
}

static bool nf_file_create(const char *dir, unsigned long serial, nf_file_t *out,
                           char *err, size_t cap) {
    char path[FILE_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s\\misrc-net-spool-%lu-%lu.tmp", dir,
                     (unsigned long)GetCurrentProcessId(), serial);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        snprintf(err, cap, "spool path too long");
        return false;
    }
    wchar_t *wide = nf_wide(path);
    if (!wide) {
        snprintf(err, cap, "spool path is not valid UTF-8");
        return false;
    }
    HANDLE file = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE,
                              NULL);
    if (file == INVALID_HANDLE_VALUE) nf_file_error(err, cap, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return false;
    *out = file;
    return true;
}

/* A power cut can leave delete-on-close files behind. Deleting one that a
 * running instance still holds open only repeats what its own handle does. */
static void nf_spool_sweep(const char *dir) {
    char pattern[FILE_PATH_MAX];
    int n = snprintf(pattern, sizeof(pattern), "%s\\misrc-net-spool-*.tmp", dir);
    if (n < 0 || (size_t)n >= sizeof(pattern)) return;
    wchar_t *wide_pattern = nf_wide(pattern);
    wchar_t *wide_dir = nf_wide(dir);
    WIN32_FIND_DATAW found;
    HANDLE search = wide_pattern && wide_dir ? FindFirstFileW(wide_pattern, &found)
                                             : INVALID_HANDLE_VALUE;
    if (search != INVALID_HANDLE_VALUE) {
        size_t dir_len = wcslen(wide_dir);
        do {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            size_t name_len = wcslen(found.cFileName);
            wchar_t *full = (wchar_t *)malloc(sizeof(wchar_t) * (dir_len + name_len + 2));
            if (!full) break;
            memcpy(full, wide_dir, sizeof(wchar_t) * dir_len);
            full[dir_len] = L'\\';
            memcpy(full + dir_len + 1, found.cFileName, sizeof(wchar_t) * (name_len + 1));
            (void)DeleteFileW(full);
            free(full);
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    free(wide_pattern);
    free(wide_dir);
}

static bool nf_file_write(nf_file_t file, const void *buf, size_t len, uint64_t off,
                          char *err, size_t cap, bool *no_space) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        OVERLAPPED at;
        memset(&at, 0, sizeof(at));
        at.Offset = (DWORD)(off & 0xFFFFFFFFu);
        at.OffsetHigh = (DWORD)(off >> 32);
        DWORD want = len > ((size_t)1 << 30) ? ((DWORD)1 << 30) : (DWORD)len;
        DWORD done = 0;
        if (!WriteFile(file, p, want, &done, &at) || done == 0) {
            nf_file_error(err, cap, no_space);
            return false;
        }
        p += done; len -= done; off += done;
    }
    return true;
}

static bool nf_file_read(nf_file_t file, void *buf, size_t len, uint64_t off,
                         char *err, size_t cap) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        OVERLAPPED at;
        memset(&at, 0, sizeof(at));
        at.Offset = (DWORD)(off & 0xFFFFFFFFu);
        at.OffsetHigh = (DWORD)(off >> 32);
        DWORD want = len > ((size_t)1 << 30) ? ((DWORD)1 << 30) : (DWORD)len;
        DWORD done = 0;
        if (!ReadFile(file, p, want, &done, &at) || done == 0) {
            nf_file_error(err, cap, NULL);
            return false;
        }
        p += done; len -= done; off += done;
    }
    return true;
}

static void nf_file_close(nf_file_t file) { CloseHandle(file); }
#else
typedef int nf_file_t;
#define NF_FILE_NONE (-1)

static bool nf_file_create(const char *dir, unsigned long serial, nf_file_t *out,
                           char *err, size_t cap) {
    (void)serial;
    int fd = -1;
#ifdef O_TMPFILE
    fd = open(dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
#endif
    if (fd < 0) {
        char path[FILE_PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/misrc-net-spool-XXXXXX", dir);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            snprintf(err, cap, "spool path too long");
            return false;
        }
        fd = mkstemp(path);
        if (fd >= 0) {
            (void)unlink(path);
            int flags = fcntl(fd, F_GETFD);
            if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
    if (fd < 0) {
        snprintf(err, cap, "%s", strerror(errno));
        return false;
    }
    *out = fd;
    return true;
}

static bool nf_file_write(nf_file_t file, const void *buf, size_t len, uint64_t off,
                          char *err, size_t cap, bool *no_space) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t done = pwrite(file, p, len, (off_t)off);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) {
            int code = done < 0 ? errno : ENOSPC;
            if (no_space) *no_space = code == ENOSPC || code == EDQUOT;
            snprintf(err, cap, "%s", strerror(code));
            return false;
        }
        p += done; len -= (size_t)done; off += (uint64_t)done;
    }
    return true;
}

static bool nf_file_read(nf_file_t file, void *buf, size_t len, uint64_t off,
                         char *err, size_t cap) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t done = pread(file, p, len, (off_t)off);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) {
            snprintf(err, cap, "%s", done < 0 ? strerror(errno) : "spool file is shorter than its index");
            return false;
        }
        p += done; len -= (size_t)done; off += (uint64_t)done;
    }
    return true;
}

static void nf_file_close(nf_file_t file) { (void)close(file); }
/* An unlinked file cannot outlive the process. */
static void nf_spool_sweep(const char *dir) { (void)dir; }
#endif

/* -------------------------------------------------------------------------
 * Types
 * ------------------------------------------------------------------------- */

typedef struct nf_chunk {
    struct nf_chunk *next;
    uint64_t pos;        /* stream position of data[0] */
    size_t len;
    unsigned refs;       /* the memory list holds one; a copy in flight one each */
    uint8_t data[];
} nf_chunk_t;

typedef struct nf_segment {
    struct nf_segment *next;
    uint64_t pos;        /* stream position of file offset 0 */
    uint64_t len;        /* bytes readers may use */
    nf_file_t file;
    unsigned pins;       /* reads and the write in flight */
} nf_segment_t;

/* "The slave stream up to end_pos may go out once the pacing stream has been
 * read up to stamp." One per stamped push while a paced subscriber listens. */
typedef struct {
    uint64_t end_pos;
    uint64_t stamp;
} nf_sync_t;

struct net_fanout_pace {
    atomic_uint_fast64_t pos;  /* read position of the pacing subscriber */
    atomic_bool closed;        /* it unsubscribed or was cut: pos is final */
    atomic_int refs;
    uint64_t base;             /* where that subscriber's capture began */
};

struct net_fanout_sub {
    net_fanout_t *f;
    net_fanout_sub_t *next;
    uint64_t id;
    uint64_t pos;              /* next byte to deliver */
    uint64_t end_pos;          /* UINT64_MAX while its capture runs */
    nf_chunk_t *cur;           /* memory block holding pos, or NULL: look it up */
    net_fanout_pace_t *pace;   /* this subscriber is paced by it */
    net_fanout_pace_t *own_pace; /* this subscriber paces others through it */
    uint64_t allowed_pos;      /* paced: released up to here */
    uint64_t sync_index;       /* paced: next sync point to look at */
    uint64_t read_sync;        /* paced: sync point of the block holding pos */
    uint64_t pace_lead;        /* paced: released this far ahead of the pacing stream */
    uint64_t capture_base;     /* write_pos where this subscriber's capture began */
    bool allow_spool;
    bool live;                 /* takes newly pushed data */
    net_fanout_drop_t dropped;
};

struct net_fanout {
    nf_mutex_t mtx;
    nf_cond_t cond;            /* readers and the spooler */
    char name[16];
    net_fanout_stats_fn on_stats;
    net_fanout_log_fn on_log;
    void *user;

    size_t queue_limit;
    size_t spool_start;
    size_t memory_limit;
    size_t segment_bytes;
    uint64_t spool_max;
    uint64_t spool_keep_free;
    char *spool_dir;
    bool spool_on;

    nf_chunk_t *head, *tail;   /* memory blocks, oldest first */
    size_t memory_bytes;
    nf_segment_t *seg_head, *seg_tail;  /* spool files, oldest first */
    nf_segment_t *active_seg;  /* the one the spooler appends to */
    uint64_t spool_bytes;
    uint64_t spool_peak;
    unsigned long spool_serial;

    net_fanout_sub_t *subs;
    int subscribers;
    int live_subs;
    int live_paced;
    atomic_int live_hint;      /* live_subs for the producer, read unlocked */
    uint64_t next_sub_id;

    uint64_t write_pos;
    atomic_uint_fast64_t write_pos_pub;
    uint64_t capture_id;
    uint64_t capture_base;     /* write_pos where the running capture began */
    uint64_t ended_capture_id;
    uint64_t ended_capture_bytes;

    nf_sync_t *sync;
    size_t sync_cap, sync_off, sync_count;
    uint64_t sync_base;        /* index of sync[sync_off] */

    uint64_t stream_drops;
    net_fanout_drop_t last_drop;
    net_fanout_drop_t spool_fault;
    char spool_fault_text[200];
    uint64_t spool_retry_ms;
    uint64_t spool_fault_ms;       /* when the disk last refused */
    uint64_t spool_fault_hold_ms;
    bool spool_fault_wrote;        /* a write went through since the fault began */

    nf_thread_t spool_thread;
    bool spool_thread_running;
    bool shutdown;
};

/* Released after the lock: memory blocks and spool files nobody needs. */
typedef struct {
    nf_chunk_t *chunks;
    nf_segment_t *segments;
} nf_garbage_t;

/* -------------------------------------------------------------------------
 * Helpers (lock held unless noted)
 * ------------------------------------------------------------------------- */

const char *net_fanout_drop_text(net_fanout_drop_t reason) {
    switch (reason) {
        case NET_FANOUT_DROP_NONE:        return "none";
        case NET_FANOUT_DROP_QUEUE_LIMIT: return "link or receiver too slow";
        case NET_FANOUT_DROP_SPOOL_SLOW:  return "spool disk too slow";
        case NET_FANOUT_DROP_SPOOL_FULL:  return "spool full";
        case NET_FANOUT_DROP_SPOOL_ERROR: return "spool failed";
        case NET_FANOUT_DROP_MEMORY:      return "out of memory";
    }
    return "unknown";
}

static void nf_log(net_fanout_t *f, const char *fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (f->on_log) f->on_log(f->user, line);
    else fprintf(stderr, "%s\n", line);
}

static void nf_garbage_free(nf_garbage_t *gc) {
    while (gc->chunks) {
        nf_chunk_t *c = gc->chunks;
        gc->chunks = c->next;
        free(c);
    }
    while (gc->segments) {
        nf_segment_t *g = gc->segments;
        gc->segments = g->next;
        if (g->file != NF_FILE_NONE) nf_file_close(g->file);
        free(g);
    }
}

static void nf_chunk_unref_locked(nf_chunk_t *c, nf_garbage_t *gc) {
    if (--c->refs > 0) return;
    c->next = gc->chunks;
    gc->chunks = c;
}

static bool nf_sub_active(const net_fanout_sub_t *s) {
    return s->dropped == NET_FANOUT_DROP_NONE && s->pos < s->end_pos;
}

static bool nf_sub_spools(const net_fanout_t *f, const net_fanout_sub_t *s) {
    return f->spool_on && s->allow_spool;
}

static uint64_t nf_sub_backlog(const net_fanout_t *f, const net_fanout_sub_t *s) {
    uint64_t end = s->end_pos < f->write_pos ? s->end_pos : f->write_pos;
    return end > s->pos ? end - s->pos : 0;
}

static void nf_fill_stats_locked(const net_fanout_t *f, net_fanout_stats_t *st) {
    memset(st, 0, sizeof(*st));
    st->subscribers = f->subscribers;
    for (const net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (!nf_sub_active(s)) continue;
        uint64_t behind = nf_sub_backlog(f, s);
        if (nf_sub_spools(f, s)) {
            if (behind > st->backlog_bytes) st->backlog_bytes = behind;
        } else if (behind > st->queue_bytes) {
            st->queue_bytes = behind;
        }
    }
    st->memory_bytes = f->memory_bytes;
    st->spool_bytes = f->spool_bytes;
    st->spool_peak_bytes = f->spool_peak;
    st->stream_drops = f->stream_drops;
    st->last_drop = f->last_drop;
    st->spool_fault = f->spool_fault;
    st->capture_id = f->capture_id;
    st->capture_bytes = f->write_pos - f->capture_base;
    st->ended_capture_id = f->ended_capture_id;
    st->ended_capture_bytes = f->ended_capture_bytes;
}

static void nf_publish_locked(net_fanout_t *f) {
    if (!f->on_stats) return;
    net_fanout_stats_t st;
    nf_fill_stats_locked(f, &st);
    f->on_stats(f->user, &st);
}

static void nf_sub_unlive_locked(net_fanout_t *f, net_fanout_sub_t *s) {
    if (!s->live) return;
    s->live = false;
    f->live_subs--;
    if (s->pace) f->live_paced--;
    atomic_store(&f->live_hint, f->live_subs);
}

static void nf_drop_locked(net_fanout_t *f, net_fanout_sub_t *s, net_fanout_drop_t reason,
                           const char *detail) {
    if (s->dropped != NET_FANOUT_DROP_NONE) return;
    s->dropped = reason;
    s->cur = NULL;
    nf_sub_unlive_locked(f, s);
    if (s->own_pace) atomic_store(&s->own_pace->closed, true);
    f->stream_drops++;
    f->last_drop = reason;
    if (reason == NET_FANOUT_DROP_QUEUE_LIMIT) {
        nf_log(f, "[NET] %s fanout: transmit/receive throughput insufficient; "
                  "client stream dropped (queue limit %zu MiB)",
               f->name, f->queue_limit / (size_t)NF_MIB);
    } else {
        nf_log(f, "[NET] %s fanout: %s; client stream dropped%s%s%s",
               f->name, net_fanout_drop_text(reason),
               detail && detail[0] ? " (" : "", detail && detail[0] ? detail : "",
               detail && detail[0] ? ")" : "");
    }
}

static void nf_unlink_head_locked(net_fanout_t *f, nf_garbage_t *gc) {
    nf_chunk_t *c = f->head;
    f->head = c->next;
    if (!f->head) f->tail = NULL;
    f->memory_bytes -= c->len;
    for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (s->cur == c) s->cur = NULL;
    }
    nf_chunk_unref_locked(c, gc);
}

/* Release what no subscriber needs any more. */
static void nf_trim_locked(net_fanout_t *f, nf_garbage_t *gc) {
    uint64_t need = UINT64_MAX;
    uint64_t sync_need = UINT64_MAX;
    for (const net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (!nf_sub_active(s)) continue;
        if (s->pos < need) need = s->pos;
        if (s->pace && s->read_sync < sync_need) sync_need = s->read_sync;
    }
    while (f->head && f->head->pos + f->head->len <= need) nf_unlink_head_locked(f, gc);
    while (f->seg_head) {
        nf_segment_t *g = f->seg_head;
        if (g->pins > 0 || g->pos + g->len > need) break;
        /* The empty file the spooler is about to fill stays. */
        if (g == f->active_seg && g->len == 0) break;
        f->seg_head = g->next;
        if (!f->seg_head) f->seg_tail = NULL;
        if (f->active_seg == g) f->active_seg = NULL;
        f->spool_bytes -= g->len;
        g->next = gc->segments;
        gc->segments = g;
    }
    uint64_t sync_end = f->sync_base + f->sync_count;
    if (sync_need > sync_end) sync_need = sync_end;
    if (sync_need > f->sync_base) {
        size_t n = (size_t)(sync_need - f->sync_base);
        f->sync_off += n;
        f->sync_count -= n;
        f->sync_base += n;
        if (f->sync_count == 0) f->sync_off = 0;
    }
}

static bool nf_sync_append_locked(net_fanout_t *f, uint64_t end_pos, uint64_t stamp) {
    if (f->sync_off + f->sync_count == f->sync_cap) {
        if (f->sync_off > 0) {
            memmove(f->sync, f->sync + f->sync_off, f->sync_count * sizeof(*f->sync));
            f->sync_off = 0;
        } else {
            size_t cap = f->sync_cap ? f->sync_cap * 2 : 1024;
            nf_sync_t *grown = (nf_sync_t *)realloc(f->sync, cap * sizeof(*grown));
            if (!grown) return false;
            f->sync = grown;
            f->sync_cap = cap;
        }
    }
    f->sync[f->sync_off + f->sync_count++] = (nf_sync_t){ .end_pos = end_pos, .stamp = stamp };
    return true;
}

/* Take the pacing stream's progress. Returns true when that stream is over,
 * so nothing beyond allowed_pos will ever be released. */
static bool nf_pace_advance_locked(net_fanout_t *f, net_fanout_sub_t *s) {
    /* closed before pos: a position read after the flag is the final one. */
    bool closed = atomic_load(&s->pace->closed);
    uint64_t master = atomic_load(&s->pace->pos);
    if (master > UINT64_MAX - s->pace_lead) master = UINT64_MAX;
    else master += s->pace_lead;
    uint64_t end = f->sync_base + f->sync_count;
    if (s->sync_index < f->sync_base) s->sync_index = f->sync_base;
    while (s->sync_index < end) {
        const nf_sync_t *p = &f->sync[f->sync_off + (size_t)(s->sync_index - f->sync_base)];
        if (p->stamp > master) break;
        if (p->end_pos > s->allowed_pos) s->allowed_pos = p->end_pos;
        s->sync_index++;
    }
    return closed;
}

/* The sync point of the block that holds pos, or NULL when there is none
 * (nothing stamped was pushed at pos yet). */
static const nf_sync_t *nf_sync_at_locked(net_fanout_t *f, net_fanout_sub_t *s) {
    uint64_t end = f->sync_base + f->sync_count;
    if (s->read_sync < f->sync_base) s->read_sync = f->sync_base;
    while (s->read_sync < end) {
        const nf_sync_t *p = &f->sync[f->sync_off + (size_t)(s->read_sync - f->sync_base)];
        if (p->end_pos > s->pos) return p;
        s->read_sync++;
    }
    return NULL;
}

static nf_chunk_t *nf_chunk_at_locked(net_fanout_t *f, net_fanout_sub_t *s) {
    nf_chunk_t *c = s->cur;
    if (c && s->pos >= c->pos + c->len) c = c->next;
    if (!c || s->pos < c->pos || s->pos >= c->pos + c->len) {
        c = NULL;
        if (f->head && s->pos >= f->head->pos) {
            for (c = f->head; c; c = c->next) {
                if (s->pos < c->pos + c->len) break;
            }
            if (c && s->pos < c->pos) c = NULL;
        }
    }
    s->cur = c;
    return c;
}

static nf_segment_t *nf_segment_at_locked(net_fanout_t *f, uint64_t pos) {
    for (nf_segment_t *g = f->seg_head; g; g = g->next) {
        if (g->len == 0) continue;
        if (pos < g->pos) return NULL;
        if (pos < g->pos + g->len) return g;
    }
    return NULL;
}

static void nf_sub_advance_locked(net_fanout_t *f, net_fanout_sub_t *s, size_t n,
                                  nf_garbage_t *gc) {
    s->pos += n;
    if (s->own_pace) atomic_store(&s->own_pace->pos, s->pos);
    if (s->pace) (void)nf_sync_at_locked(f, s);  /* lets go of the blocks read */
    nf_trim_locked(f, gc);
    nf_publish_locked(f);
}

/* Cut the subscribers that hold more than the fanout may keep. */
static void nf_enforce_limits_locked(net_fanout_t *f, nf_garbage_t *gc) {
    for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (!nf_sub_active(s) || nf_sub_spools(f, s)) continue;
        if (nf_sub_backlog(f, s) > f->queue_limit)
            nf_drop_locked(f, s, NET_FANOUT_DROP_QUEUE_LIMIT, NULL);
    }
    nf_trim_locked(f, gc);
    /* Memory is past its ceiling. Without the spool that is the queue limit
     * itself (whole blocks, as before the spool existed); with it, the disk
     * did not take the data in time or cannot take it. The subscribers that
     * still need the oldest block go. */
    while (f->memory_bytes > f->memory_limit && f->head) {
        uint64_t head_end = f->head->pos + f->head->len;
        bool dropped = false;
        for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
            if (!nf_sub_active(s) || s->pos >= head_end) continue;
            if (!nf_sub_spools(f, s))
                nf_drop_locked(f, s, NET_FANOUT_DROP_QUEUE_LIMIT, NULL);
            else if (f->spool_fault != NET_FANOUT_DROP_NONE)
                nf_drop_locked(f, s, f->spool_fault, f->spool_fault_text);
            else
                nf_drop_locked(f, s, NET_FANOUT_DROP_SPOOL_SLOW, NULL);
            dropped = true;
        }
        if (!dropped) break;
        nf_trim_locked(f, gc);
    }
}

/* -------------------------------------------------------------------------
 * Spooler thread
 * ------------------------------------------------------------------------- */

static void nf_spool_fault_locked(net_fanout_t *f, net_fanout_drop_t reason, const char *text) {
    bool changed = f->spool_fault != reason;
    f->spool_fault = reason;
    snprintf(f->spool_fault_text, sizeof(f->spool_fault_text), "%s", text ? text : "");
    f->spool_fault_ms = nf_now_ms();
    f->spool_retry_ms = f->spool_fault_ms + NF_SPOOL_RETRY_MS;
    if (changed) {
        f->spool_fault_wrote = false;
        nf_log(f, "[NET] %s fanout: %s: %s; spool folder %s", f->name,
               net_fanout_drop_text(reason), f->spool_fault_text, f->spool_dir);
    }
}

/* The oldest memory block, when it belongs on disk: memory is past the
 * spool start and a subscriber with the spool still needs that block. */
static nf_chunk_t *nf_spool_wanted_locked(net_fanout_t *f) {
    if (!f->spool_on || !f->head || f->memory_bytes <= f->spool_start) return NULL;
    uint64_t head_end = f->head->pos + f->head->len;
    for (const net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (nf_sub_active(s) && s->allow_spool && s->pos < head_end) return f->head;
    }
    return NULL;
}

/* A fault is over when nothing waits for the disk any more and the disk has
 * not refused anything for a while. One good write is not the end of it: a
 * spool at its size cap takes one file's worth each time its reader frees a
 * file and is full again at once, for as long as the backlog grows. */
static void nf_spool_fault_settle_locked(net_fanout_t *f, bool wanted) {
    if (f->spool_fault == NET_FANOUT_DROP_NONE || wanted) return;
    if (nf_now_ms() < f->spool_fault_ms + f->spool_fault_hold_ms) return;
    f->spool_fault = NET_FANOUT_DROP_NONE;
    f->spool_fault_text[0] = '\0';
    if (f->spool_fault_wrote) nf_log(f, "[NET] %s fanout: spool working again", f->name);
    else nf_log(f, "[NET] %s fanout: spool fault over, nothing waits for the disk", f->name);
    nf_publish_locked(f);
}

/* Unlocked. Room for one more spool file under the cap and the floor? */
static bool nf_spool_has_room(const net_fanout_t *f, uint64_t held, char *why, size_t cap) {
    if (f->spool_max && held + f->segment_bytes > f->spool_max) {
        snprintf(why, cap, "size cap of %" PRIu64 " MiB reached", f->spool_max / NF_MIB);
        return false;
    }
    uint64_t available = 0;
    if (!file_disk_free_space_utf8(f->spool_dir, &available)) return true;
    if (available < f->spool_keep_free + f->segment_bytes) {
        snprintf(why, cap, "%" PRIu64 " MiB free on the spool disk, %" PRIu64 " MiB are kept free",
                 available / NF_MIB, f->spool_keep_free / NF_MIB);
        return false;
    }
    return true;
}

static NF_THREAD_RESULT nf_spool_thread(void *arg) {
    net_fanout_t *f = (net_fanout_t *)arg;
    nf_garbage_t gc = {0};
    nf_lock(&f->mtx);
    while (!f->shutdown) {
        nf_chunk_t *c = nf_spool_wanted_locked(f);
        nf_spool_fault_settle_locked(f, c != NULL);
        /* After a refusal the next try waits a little. */
        if (c && f->spool_fault != NET_FANOUT_DROP_NONE && nf_now_ms() < f->spool_retry_ms) c = NULL;
        if (!c) {
            nf_cond_wait_ms(&f->cond, &f->mtx, NF_SPOOL_IDLE_MS);
            continue;
        }
        nf_segment_t *g = f->active_seg;
        if (g && g->len == 0) g->pos = c->pos;  /* unused file: it starts here */
        if (!g || g->pos + g->len != c->pos ||
            (g->len > 0 && g->len + c->len > f->segment_bytes)) {
            /* A new spool file. The block may be gone when the lock is back,
             * so only the file is made here; the next round fills it. */
            uint64_t held = f->spool_bytes;
            unsigned long serial = ++f->spool_serial;
            nf_unlock(&f->mtx);
            nf_garbage_free(&gc);
            char why[200] = "";
            net_fanout_drop_t fault = NET_FANOUT_DROP_NONE;
            nf_segment_t *fresh = NULL;
            if (!nf_spool_has_room(f, held, why, sizeof(why))) {
                fault = NET_FANOUT_DROP_SPOOL_FULL;
            } else if (!(fresh = (nf_segment_t *)calloc(1, sizeof(*fresh)))) {
                fault = NET_FANOUT_DROP_SPOOL_ERROR;
                snprintf(why, sizeof(why), "out of memory");
            } else if (!nf_file_create(f->spool_dir, serial, &fresh->file, why, sizeof(why))) {
                fault = NET_FANOUT_DROP_SPOOL_ERROR;
                free(fresh);
                fresh = NULL;
            }
            nf_lock(&f->mtx);
            if (fault != NET_FANOUT_DROP_NONE) {
                nf_spool_fault_locked(f, fault, why);
                nf_publish_locked(f);
                continue;
            }
            if (f->seg_tail) f->seg_tail->next = fresh; else f->seg_head = fresh;
            f->seg_tail = fresh;
            f->active_seg = fresh;
            continue;
        }
        uint64_t offset = g->len;
        c->refs++;
        g->pins++;
        nf_unlock(&f->mtx);
        nf_garbage_free(&gc);
        char why[200] = "";
        bool no_space = false;
        bool ok = nf_file_write(g->file, c->data, c->len, offset, why, sizeof(why), &no_space);
        nf_lock(&f->mtx);
        g->pins--;
        if (!ok) {
            /* Nothing was published: the next write starts at the same offset. */
            nf_chunk_unref_locked(c, &gc);
            nf_spool_fault_locked(f, no_space ? NET_FANOUT_DROP_SPOOL_FULL
                                              : NET_FANOUT_DROP_SPOOL_ERROR, why);
            nf_publish_locked(f);
            continue;
        }
        if (f->head == c) {
            g->len += c->len;
            f->spool_bytes += c->len;
            if (f->spool_bytes > f->spool_peak) f->spool_peak = f->spool_bytes;
            nf_unlink_head_locked(f, &gc);
        }
        /* else: every subscriber passed the block meanwhile; the bytes in
         * the file stay unpublished and are overwritten. */
        nf_chunk_unref_locked(c, &gc);
        if (f->spool_fault != NET_FANOUT_DROP_NONE) f->spool_fault_wrote = true;
        nf_trim_locked(f, &gc);
        nf_publish_locked(f);
    }
    nf_unlock(&f->mtx);
    nf_garbage_free(&gc);
    return NF_THREAD_RETURN;
}

static bool nf_thread_start(net_fanout_t *f) {
#ifdef _WIN32
    f->spool_thread = (HANDLE)_beginthreadex(NULL, 0, nf_spool_thread, f, 0, NULL);
    return f->spool_thread != NULL;
#else
    return pthread_create(&f->spool_thread, NULL, nf_spool_thread, f) == 0;
#endif
}

static void nf_thread_join(net_fanout_t *f) {
#ifdef _WIN32
    WaitForSingleObject(f->spool_thread, INFINITE);
    CloseHandle(f->spool_thread);
#else
    (void)pthread_join(f->spool_thread, NULL);
#endif
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

net_fanout_t *net_fanout_create(const net_fanout_config_t *config) {
    if (!config || config->queue_limit_bytes == 0 || config->capture_id == 0) return NULL;
    net_fanout_t *f = (net_fanout_t *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    nf_mutex_init(&f->mtx);
    nf_cond_init(&f->cond);
    snprintf(f->name, sizeof(f->name), "%s", config->name && config->name[0] ? config->name : "Net");
    f->on_stats = config->on_stats;
    f->on_log = config->on_log;
    f->user = config->user;
    f->queue_limit = config->queue_limit_bytes;
    f->capture_id = config->capture_id;
    f->spool_start = config->spool_start_bytes ? config->spool_start_bytes : f->queue_limit / 2;
    size_t factor = sizeof(size_t) >= 8 ? 4 : 2;
    f->memory_limit = config->memory_limit_bytes;
    if (!f->memory_limit)
        f->memory_limit = f->queue_limit > SIZE_MAX / factor ? SIZE_MAX : f->queue_limit * factor;
    f->segment_bytes = config->spool_segment_bytes ? config->spool_segment_bytes
                                                   : NF_DEFAULT_SEGMENT_BYTES;
    if (f->segment_bytes > NF_MAX_SEGMENT_BYTES) f->segment_bytes = NF_MAX_SEGMENT_BYTES;
    f->spool_max = config->spool_max_bytes;
    f->spool_keep_free = config->spool_keep_free_bytes;
    f->spool_fault_hold_ms = config->spool_fault_hold_ms ? config->spool_fault_hold_ms
                                                         : NF_SPOOL_FAULT_HOLD_MS;
    atomic_init(&f->live_hint, 0);
    atomic_init(&f->write_pos_pub, 0);
    /* Stream ids pair two requests of one client. They must not repeat
     * across a server restart, when a client may still hold an old one. */
    f->next_sub_id = (nf_now_ms() << 20) ^ ((uint64_t)(uintptr_t)f >> 4);

    if (config->spool_dir && config->spool_dir[0]) {
        size_t n = strlen(config->spool_dir) + 1;
        f->spool_dir = (char *)malloc(n);
        if (f->spool_dir) memcpy(f->spool_dir, config->spool_dir, n);
        bool is_dir = false;
        char why[200] = "";
        nf_file_t probe = NF_FILE_NONE;
        if (!f->spool_dir) {
            snprintf(why, sizeof(why), "out of memory");
        } else if (!file_path_info_utf8(f->spool_dir, NULL, &is_dir) || !is_dir) {
            snprintf(why, sizeof(why), "not a folder");
        } else {
            nf_spool_sweep(f->spool_dir);
            if (nf_file_create(f->spool_dir, 0, &probe, why, sizeof(why))) {
                nf_file_close(probe);
                f->spool_on = true;
            }
        }
        if (f->spool_on) {
            if (nf_thread_start(f)) {
                f->spool_thread_running = true;
            } else {
                f->spool_on = false;
                snprintf(why, sizeof(why), "spool thread could not start");
            }
        }
        if (!f->spool_on) {
            nf_log(f, "[NET] %s fanout: disk spool off, %s: %s", f->name,
                   config->spool_dir, why);
        }
    }
    /* Without the spool nothing may pass the queue limit. */
    if (!f->spool_on || f->memory_limit < f->queue_limit) f->memory_limit = f->queue_limit;
    if (f->spool_start > f->memory_limit) f->spool_start = f->memory_limit;
    return f;
}

bool net_fanout_spool_enabled(const net_fanout_t *f) {
    return f && f->spool_on;
}

void net_fanout_shutdown(net_fanout_t *f) {
    if (!f) return;
    nf_lock(&f->mtx);
    f->shutdown = true;
    atomic_store(&f->live_hint, 0);
    nf_cond_broadcast(&f->cond);
    nf_unlock(&f->mtx);
}

void net_fanout_destroy(net_fanout_t *f) {
    if (!f) return;
    net_fanout_shutdown(f);
    if (f->spool_thread_running) {
        nf_thread_join(f);
        f->spool_thread_running = false;
    }
    nf_garbage_t gc = {0};
    nf_lock(&f->mtx);
    while (f->head) nf_unlink_head_locked(f, &gc);
    while (f->seg_head) {
        nf_segment_t *g = f->seg_head;
        f->seg_head = g->next;
        g->next = gc.segments;
        gc.segments = g;
    }
    f->seg_tail = f->active_seg = NULL;
    f->spool_bytes = 0;
    nf_publish_locked(f);
    nf_unlock(&f->mtx);
    nf_garbage_free(&gc);
    nf_cond_destroy(&f->cond);
    nf_mutex_destroy(&f->mtx);
    free(f->sync);
    free(f->spool_dir);
    free(f);
}

uint64_t net_fanout_write_pos(net_fanout_t *f) {
    return f ? (uint64_t)atomic_load(&f->write_pos_pub) : 0;
}

void net_fanout_push_stamped(net_fanout_t *f, const void *data, size_t len, uint64_t stamp) {
    if (!f || !data || len == 0) return;
    /* A block larger than the whole queue cannot be delivered within the
     * bound; the same goes for one that cannot be allocated. */
    bool fits = len <= f->queue_limit && len <= SIZE_MAX - sizeof(nf_chunk_t);
    nf_chunk_t *c = NULL;
    /* Copy before the lock, so readers and the spooler keep going. */
    if (fits && atomic_load(&f->live_hint) > 0) {
        c = (nf_chunk_t *)malloc(sizeof(*c) + len);
        if (c) memcpy(c->data, data, len);
    }
    nf_garbage_t gc = {0};
    nf_lock(&f->mtx);
    if (f->shutdown) {
        nf_unlock(&f->mtx);
        free(c);
        return;
    }
    uint64_t pos = f->write_pos;
    f->write_pos += len;
    atomic_store(&f->write_pos_pub, f->write_pos);
    if (f->live_subs == 0) {
        nf_unlock(&f->mtx);
        free(c);
        return;
    }
    if (!c && fits) {
        /* A subscriber joined after the unlocked check: it starts at pos. */
        c = (nf_chunk_t *)malloc(sizeof(*c) + len);
        if (c) memcpy(c->data, data, len);
    }
    if (c) {
        c->next = NULL;
        c->pos = pos;
        c->len = len;
        c->refs = 1;
        if (f->tail) f->tail->next = c; else f->head = c;
        f->tail = c;
        f->memory_bytes += len;
        if (f->live_paced > 0 && !nf_sync_append_locked(f, pos + len, stamp)) {
            for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
                if (s->live && s->pace) nf_drop_locked(f, s, NET_FANOUT_DROP_MEMORY, NULL);
            }
        }
    } else {
        for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
            if (!s->live) continue;
            nf_drop_locked(f, s, fits ? NET_FANOUT_DROP_MEMORY : NET_FANOUT_DROP_QUEUE_LIMIT, NULL);
        }
    }
    nf_enforce_limits_locked(f, &gc);
    nf_publish_locked(f);
    nf_cond_broadcast(&f->cond);
    nf_unlock(&f->mtx);
    nf_garbage_free(&gc);
}

void net_fanout_push(net_fanout_t *f, const void *data, size_t len) {
    net_fanout_push_stamped(f, data, len, 0);
}

void net_fanout_end_capture(net_fanout_t *f, uint64_t next_capture_id) {
    if (!f) return;
    nf_garbage_t gc = {0};
    nf_lock(&f->mtx);
    f->ended_capture_id = f->capture_id;
    f->ended_capture_bytes = f->write_pos - f->capture_base;
    f->capture_id = next_capture_id;
    f->capture_base = f->write_pos;
    for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (!s->live) continue;
        s->end_pos = f->write_pos;
        nf_sub_unlive_locked(f, s);
    }
    nf_trim_locked(f, &gc);
    nf_publish_locked(f);
    nf_cond_broadcast(&f->cond);
    nf_unlock(&f->mtx);
    nf_garbage_free(&gc);
}

net_fanout_sub_t *net_fanout_subscribe(net_fanout_t *f, const net_fanout_sub_options_t *options,
                                       net_fanout_sub_info_t *info) {
    if (!f) return NULL;
    net_fanout_sub_t *s = (net_fanout_sub_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    nf_lock(&f->mtx);
    if (f->shutdown) {
        nf_unlock(&f->mtx);
        free(s);
        return NULL;
    }
    s->f = f;
    s->id = ++f->next_sub_id;
    if (s->id == 0) s->id = ++f->next_sub_id;
    /* New subscribers get data pushed from now on, never an older stream. */
    s->pos = f->write_pos;
    s->end_pos = UINT64_MAX;
    s->capture_base = f->capture_base;
    s->allow_spool = options && options->allow_spool;
    if (options && options->pace) {
        s->pace = options->pace;
        atomic_fetch_add(&s->pace->refs, 1);
        s->pace_lead = options->pace_lead;
        s->allowed_pos = s->pos;
        s->sync_index = f->sync_base + f->sync_count;
        s->read_sync = s->sync_index;
        f->live_paced++;
    }
    s->live = true;
    s->next = f->subs;
    f->subs = s;
    f->subscribers++;
    f->live_subs++;
    atomic_store(&f->live_hint, f->live_subs);
    if (info) {
        info->capture_id = f->capture_id;
        info->stream_offset = f->write_pos - f->capture_base;
        info->stream_id = s->id;
    }
    nf_publish_locked(f);
    nf_unlock(&f->mtx);
    return s;
}

void net_fanout_unsubscribe(net_fanout_sub_t *s) {
    if (!s || !s->f) return;
    net_fanout_t *f = s->f;
    nf_garbage_t gc = {0};
    nf_lock(&f->mtx);
    net_fanout_sub_t **pp = &f->subs;
    while (*pp && *pp != s) pp = &(*pp)->next;
    if (*pp == s) {
        *pp = s->next;
        f->subscribers--;
    }
    nf_sub_unlive_locked(f, s);
    if (s->own_pace) atomic_store(&s->own_pace->closed, true);
    nf_trim_locked(f, &gc);
    nf_publish_locked(f);
    /* The spooler may be waiting on a block only this subscriber needed. */
    nf_cond_broadcast(&f->cond);
    nf_unlock(&f->mtx);
    nf_garbage_free(&gc);
    net_fanout_pace_release(s->pace);
    net_fanout_pace_release(s->own_pace);
    free(s);
}

/* stamp NULL: as many bytes as are there. Otherwise the bytes of one pushed
 * block of a paced subscriber, and that block's stamp. */
static ssize_t nf_read(net_fanout_sub_t *s, void *dst, size_t cap, int timeout_ms,
                       uint64_t *stamp) {
    if (!s || !s->f || !dst || cap == 0) return -1;
    net_fanout_t *f = s->f;
    nf_garbage_t gc = {0};
    size_t copied = 0;
    bool over = false;
    uint64_t block_end = UINT64_MAX;
    if (stamp) *stamp = 0;
    uint64_t deadline = timeout_ms > 0 ? nf_now_ms() + (uint64_t)timeout_ms : 0;

    nf_lock(&f->mtx);
    for (;;) {
        if (f->shutdown || s->dropped != NET_FANOUT_DROP_NONE || s->pos >= s->end_pos) {
            over = true;
            break;
        }
        uint64_t stored = s->end_pos < f->write_pos ? s->end_pos : f->write_pos;
        uint64_t limit = stored;
        bool pace_over = false;
        if (s->pace) {
            pace_over = nf_pace_advance_locked(f, s);
            if (s->allowed_pos < limit) limit = s->allowed_pos;
            if (stamp && !copied && s->pos < limit) {
                /* Released, so its sync point is there. */
                const nf_sync_t *p = nf_sync_at_locked(f, s);
                if (p) {
                    block_end = p->end_pos;
                    *stamp = p->stamp;
                }
            }
        }
        if (block_end < limit) limit = block_end;
        if (s->pos < limit && copied < cap) {
            size_t want = cap - copied;
            if ((uint64_t)want > limit - s->pos) want = (size_t)(limit - s->pos);
            nf_chunk_t *c = nf_chunk_at_locked(f, s);
            if (c) {
                size_t off = (size_t)(s->pos - c->pos);
                size_t n = c->len - off;
                if (n > want) n = want;
                c->refs++;
                nf_unlock(&f->mtx);
                memcpy((uint8_t *)dst + copied, c->data + off, n);
                nf_lock(&f->mtx);
                nf_chunk_unref_locked(c, &gc);
                nf_sub_advance_locked(f, s, n, &gc);
                copied += n;
                continue;
            }
            nf_segment_t *g = nf_segment_at_locked(f, s->pos);
            if (g) {
                uint64_t off = s->pos - g->pos;
                size_t n = want;
                if ((uint64_t)n > g->len - off) n = (size_t)(g->len - off);
                g->pins++;
                nf_unlock(&f->mtx);
                char why[200] = "";
                bool ok = nf_file_read(g->file, (uint8_t *)dst + copied, n, off, why, sizeof(why));
                nf_lock(&f->mtx);
                g->pins--;
                if (!ok) {
                    nf_drop_locked(f, s, NET_FANOUT_DROP_SPOOL_ERROR, why);
                    nf_trim_locked(f, &gc);
                    nf_publish_locked(f);
                    continue;
                }
                nf_sub_advance_locked(f, s, n, &gc);
                copied += n;
                continue;
            }
            /* The bytes are in neither store: an accounting fault. */
            nf_drop_locked(f, s, NET_FANOUT_DROP_SPOOL_ERROR, "stream position lost");
            nf_trim_locked(f, &gc);
            nf_publish_locked(f);
            continue;
        }
        if (copied) break;
        if (pace_over) {
            /* Its pacing stream is gone and released nothing further. */
            over = true;
            break;
        }
        if (timeout_ms <= 0) break;
        uint64_t now = nf_now_ms();
        if (now >= deadline) break;
        uint64_t wait = deadline - now;
        /* Held back by pacing: the other fanout does not wake this one. */
        if (s->pace && s->pos < stored && wait > NF_PACE_POLL_MS) wait = NF_PACE_POLL_MS;
        nf_cond_wait_ms(&f->cond, &f->mtx, wait);
    }
    nf_unlock(&f->mtx);
    nf_garbage_free(&gc);
    if (copied) return (ssize_t)copied;
    return over ? -1 : 0;
}

ssize_t net_fanout_read(net_fanout_sub_t *s, void *dst, size_t cap, int timeout_ms) {
    return nf_read(s, dst, cap, timeout_ms, NULL);
}

ssize_t net_fanout_read_block(net_fanout_sub_t *s, void *dst, size_t cap, int timeout_ms,
                              uint64_t *stamp) {
    uint64_t unused;
    return nf_read(s, dst, cap, timeout_ms, stamp ? stamp : &unused);
}

net_fanout_drop_t net_fanout_sub_drop_reason(net_fanout_sub_t *s) {
    if (!s || !s->f) return NET_FANOUT_DROP_NONE;
    nf_lock(&s->f->mtx);
    net_fanout_drop_t reason = s->dropped;
    nf_unlock(&s->f->mtx);
    return reason;
}

net_fanout_pace_t *net_fanout_pace_acquire(net_fanout_t *f, uint64_t stream_id) {
    if (!f || !stream_id) return NULL;
    net_fanout_pace_t *pace = NULL;
    nf_lock(&f->mtx);
    for (net_fanout_sub_t *s = f->subs; s; s = s->next) {
        if (s->id != stream_id || s->dropped != NET_FANOUT_DROP_NONE) continue;
        if (!s->own_pace) {
            net_fanout_pace_t *made = (net_fanout_pace_t *)calloc(1, sizeof(*made));
            if (made) {
                atomic_init(&made->pos, s->pos);
                atomic_init(&made->closed, false);
                atomic_init(&made->refs, 1);
                made->base = s->capture_base;
                s->own_pace = made;
            }
        }
        if (s->own_pace) {
            atomic_fetch_add(&s->own_pace->refs, 1);
            pace = s->own_pace;
        }
        break;
    }
    nf_unlock(&f->mtx);
    return pace;
}

void net_fanout_pace_release(net_fanout_pace_t *pace) {
    if (pace && atomic_fetch_sub(&pace->refs, 1) == 1) free(pace);
}

uint64_t net_fanout_pace_base(const net_fanout_pace_t *pace) {
    return pace ? pace->base : 0;
}

void net_fanout_get_stats(net_fanout_t *f, net_fanout_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!f) return;
    nf_lock(&f->mtx);
    nf_fill_stats_locked(f, out);
    nf_unlock(&f->mtx);
}
