/*
 * MISRC FLAC Writer - Implementation
 *
 * Shared FLAC encoding library for CLI and GUI tools.
 */
#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "flac_writer.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <sys/types.h>

#if defined(__linux__)
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
typedef cpu_set_t flac_affinity_t;
#if !defined(__ANDROID__)
#include "threading.h"  // thrd_flac_worker_mask (core policy)
#endif
#elif LIBFLAC_ENABLED == 1 && defined(_WIN32) && defined(MISRC_WINDOWS_FLAC_AFFINITY)
#define FLAC_AFFINITY_WINDOWS 1
#include <windows.h>
#include <pthread.h>
typedef GROUP_AFFINITY flac_affinity_t;
#endif

static void flac_writer_set_affinity_error(
    char *error_message,
    size_t error_message_size,
    const char *message
) {
    if (!error_message || error_message_size == 0) return;
    snprintf(error_message, error_message_size, "%s", message ? message : "");
    error_message[error_message_size - 1] = '\0';
}

#ifdef _WIN32
const char *flac_writer_affinity_unavailable_reason(void) {
#if defined(FLAC_AFFINITY_WINDOWS)
    return GetActiveProcessorGroupCount() == 1 ? NULL : "Requires a single processor group";
#else
    return "FLAC affinity is unavailable in this build";
#endif
}
#endif

#if defined(__linux__)
static int flac_writer_cpu_count_set(const cpu_set_t *set) {
    if (!set) return 0;
    int count = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (CPU_ISSET(cpu, set)) count++;
    }
    return count;
}
#endif

#if defined(__linux__) || defined(FLAC_AFFINITY_WINDOWS)
static bool flac_writer_parse_affinity_cpu_list(
    const char *cpu_list,
    flac_affinity_t *target_set,
    char *error_message,
    size_t error_message_size
) {
    if (!cpu_list || !cpu_list[0]) {
        flac_writer_set_affinity_error(error_message, error_message_size, "FLAC affinity CPU list is empty");
        return false;
    }
    if (!target_set) {
        flac_writer_set_affinity_error(error_message, error_message_size, "Internal error: CPU target set is NULL");
        return false;
    }

#if defined(__linux__)
    long cpu_conf = sysconf(_SC_NPROCESSORS_CONF);
    long max_cpu_index = (cpu_conf > 0) ? (cpu_conf - 1) : (CPU_SETSIZE - 1);

    CPU_ZERO(target_set);
#else
    long max_cpu_index = (long)(sizeof(target_set->Mask) * CHAR_BIT - 1);
    *target_set = (flac_affinity_t){0};
#endif
    const char *p = cpu_list;
    bool parsed_any = false;

    while (1) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0') break;

        if (!isdigit((unsigned char)*p)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Invalid FLAC affinity CPU list near '%c'", *p);
            flac_writer_set_affinity_error(error_message, error_message_size, msg);
            return false;
        }

        errno = 0;
        char *endptr = NULL;
        long start_cpu = strtol(p, &endptr, 10);
        if (errno != 0 || endptr == p || start_cpu < 0 || start_cpu > INT_MAX) {
            flac_writer_set_affinity_error(error_message, error_message_size, "Invalid FLAC affinity CPU index");
            return false;
        }
        p = endptr;

        while (*p && isspace((unsigned char)*p)) p++;

        long end_cpu = start_cpu;
        if (*p == '-') {
            p++;
            while (*p && isspace((unsigned char)*p)) p++;
            if (!isdigit((unsigned char)*p)) {
                flac_writer_set_affinity_error(error_message, error_message_size, "Invalid FLAC affinity range end");
                return false;
            }
            errno = 0;
            end_cpu = strtol(p, &endptr, 10);
            if (errno != 0 || endptr == p || end_cpu < 0 || end_cpu > INT_MAX) {
                flac_writer_set_affinity_error(error_message, error_message_size, "Invalid FLAC affinity range end");
                return false;
            }
            p = endptr;
            if (end_cpu < start_cpu) {
                flac_writer_set_affinity_error(error_message, error_message_size, "FLAC affinity range end is smaller than start");
                return false;
            }
        }

        if (start_cpu > max_cpu_index || end_cpu > max_cpu_index) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "FLAC affinity CPU index out of range (max available index: %ld)",
                     max_cpu_index);
            flac_writer_set_affinity_error(error_message, error_message_size, msg);
            return false;
        }
#if defined(__linux__)
        if (end_cpu >= CPU_SETSIZE) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "FLAC affinity CPU index exceeds CPU_SETSIZE (%d)",
                     CPU_SETSIZE - 1);
            flac_writer_set_affinity_error(error_message, error_message_size, msg);
            return false;
        }

        for (long cpu = start_cpu; cpu <= end_cpu; cpu++) {
            CPU_SET((int)cpu, target_set);
        }
#else
        for (long cpu = start_cpu; cpu <= end_cpu; cpu++) {
            target_set->Mask |= (KAFFINITY)1 << cpu;
        }
#endif
        parsed_any = true;

        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0') break;
        if (*p != ',') {
            char msg[128];
            snprintf(msg, sizeof(msg), "Invalid FLAC affinity separator near '%c'", *p);
            flac_writer_set_affinity_error(error_message, error_message_size, msg);
            return false;
        }
        p++; // consume comma
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0') {
            flac_writer_set_affinity_error(error_message, error_message_size, "FLAC affinity list cannot end with ','");
            return false;
        }
    }

#if defined(__linux__)
    if (!parsed_any || flac_writer_cpu_count_set(target_set) == 0) {
#else
    if (!parsed_any) {
#endif
        flac_writer_set_affinity_error(error_message, error_message_size, "FLAC affinity list produced no CPU targets");
        return false;
    }

#if defined(__linux__)
    cpu_set_t allowed_set;
    if (sched_getaffinity(0, sizeof(allowed_set), &allowed_set) == 0) {
        for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
            if (CPU_ISSET(cpu, target_set) && !CPU_ISSET(cpu, &allowed_set)) {
                char msg[192];
                snprintf(msg, sizeof(msg),
                         "FLAC affinity CPU %d is not available in current process affinity mask",
                         cpu);
                flac_writer_set_affinity_error(error_message, error_message_size, msg);
                return false;
            }
        }
    }
#else
    GROUP_AFFINITY current_group;
    DWORD_PTR process_mask, system_mask;
    const char *unavailable = flac_writer_affinity_unavailable_reason();
    if (unavailable) {
        flac_writer_set_affinity_error(error_message, error_message_size, unavailable);
        return false;
    }
    if (!GetThreadGroupAffinity(GetCurrentThread(), &current_group) ||
        !GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask)) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Cannot query Windows FLAC CPU affinity (error %lu)", GetLastError());
        flac_writer_set_affinity_error(error_message, error_message_size, msg);
        return false;
    }
    if (target_set->Mask & ~(process_mask & system_mask)) {
        char msg[192];
        snprintf(msg, sizeof(msg), "FLAC affinity CPU list includes CPUs unavailable in processor group %u (allowed mask 0x%llx)",
                 (unsigned)current_group.Group, (unsigned long long)(process_mask & system_mask));
        flac_writer_set_affinity_error(error_message, error_message_size, msg);
        return false;
    }
    target_set->Group = current_group.Group;
#endif

    return true;
}
#endif

bool flac_writer_affinity_supported(void) {
#if defined(_WIN32)
    return flac_writer_affinity_unavailable_reason() == NULL;
#elif defined(__linux__)
    return true;
#else
    return false;
#endif
}

bool flac_writer_validate_affinity_cpu_list(
    const char *cpu_list,
    char *error_message,
    size_t error_message_size
) {
#if defined(__linux__) || defined(FLAC_AFFINITY_WINDOWS)
    flac_affinity_t parsed_set;
    return flac_writer_parse_affinity_cpu_list(
        cpu_list,
        &parsed_set,
        error_message,
        error_message_size
    );
#else
    (void)cpu_list;
    flac_writer_set_affinity_error(
        error_message,
        error_message_size,
#if defined(_WIN32)
        "FLAC affinity is unavailable in this Windows build"
#else
        "FLAC affinity is available on Linux and compatible Windows builds"
#endif
    );
    return false;
#endif
}

#if LIBFLAC_ENABLED == 1

#include "FLAC/stream_encoder.h"
#include "FLAC/metadata.h"

#if defined(_WIN32) || defined(_WIN64)
typedef __int64 flac_file_off_t;
#define FLAC_STREAM_FSEEK _fseeki64
#define FLAC_STREAM_FTELL _ftelli64
#else
typedef off_t flac_file_off_t;
#define FLAC_STREAM_FSEEK fseeko
#define FLAC_STREAM_FTELL ftello
#endif

static FLAC__uint64 flac_stream_max_offset(void) {
#if defined(_WIN32) || defined(_WIN64)
    return (FLAC__uint64)INT64_MAX;
#else
    if (sizeof(flac_file_off_t) >= sizeof(int64_t)) {
        return (FLAC__uint64)INT64_MAX;
    }
    if (sizeof(flac_file_off_t) >= sizeof(long)) {
        return (FLAC__uint64)LONG_MAX;
    }
    return (FLAC__uint64)INT_MAX;
#endif
}

/* ============================================================================
 * Background output queue primitives (config.async_output_bytes)
 * ============================================================================ */
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
typedef SRWLOCK flac_q_lock_t;
typedef CONDITION_VARIABLE flac_q_cond_t;
typedef HANDLE flac_q_thread_t;
static void flac_q_lock_init(flac_q_lock_t *lock) { InitializeSRWLock(lock); }
static void flac_q_lock_destroy(flac_q_lock_t *lock) { (void)lock; }
static void flac_q_lock(flac_q_lock_t *lock) { AcquireSRWLockExclusive(lock); }
static void flac_q_unlock(flac_q_lock_t *lock) { ReleaseSRWLockExclusive(lock); }
static void flac_q_cond_init(flac_q_cond_t *cond) { InitializeConditionVariable(cond); }
static void flac_q_cond_destroy(flac_q_cond_t *cond) { (void)cond; }
static void flac_q_cond_wait(flac_q_cond_t *cond, flac_q_lock_t *lock) {
    SleepConditionVariableSRW(cond, lock, INFINITE, 0);
}
static void flac_q_cond_broadcast(flac_q_cond_t *cond) { WakeAllConditionVariable(cond); }
static double flac_q_now(void) {
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (double)count.QuadPart / (double)freq.QuadPart;
}
#else
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t flac_q_lock_t;
typedef pthread_cond_t flac_q_cond_t;
typedef pthread_t flac_q_thread_t;
static void flac_q_lock_init(flac_q_lock_t *lock) { pthread_mutex_init(lock, NULL); }
static void flac_q_lock_destroy(flac_q_lock_t *lock) { pthread_mutex_destroy(lock); }
static void flac_q_lock(flac_q_lock_t *lock) { pthread_mutex_lock(lock); }
static void flac_q_unlock(flac_q_lock_t *lock) { pthread_mutex_unlock(lock); }
static void flac_q_cond_init(flac_q_cond_t *cond) { pthread_cond_init(cond, NULL); }
static void flac_q_cond_destroy(flac_q_cond_t *cond) { pthread_cond_destroy(cond); }
static void flac_q_cond_wait(flac_q_cond_t *cond, flac_q_lock_t *lock) { pthread_cond_wait(cond, lock); }
static void flac_q_cond_broadcast(flac_q_cond_t *cond) { pthread_cond_broadcast(cond); }
static double flac_q_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
#endif

typedef struct flac_out_chunk {
    struct flac_out_chunk *next;
    size_t used;
    unsigned char data[FLAC_WRITER_OUTPUT_CHUNK_BYTES];
} flac_out_chunk_t;

// Written chunks kept for reuse; the rest are freed as the backlog drains.
enum { FLAC_OUT_SPARE_CHUNKS = 2 };

typedef struct {
    flac_q_lock_t lock;
    flac_q_cond_t work;              // writer thread: a chunk is queued, or stop
    flac_q_cond_t room;              // encoder: a chunk came back; drain: all written
    flac_q_thread_t thread;
    size_t max_chunks;               // allocation limit, at least 2
    size_t allocated_chunks;         // filling + queued + being written + spare
    flac_out_chunk_t *head, *tail;   // queued, oldest first
    flac_out_chunk_t *spare;
    size_t spare_count;
    size_t queued_bytes;             // queued + being written
    bool writing;                    // the writer thread holds a chunk
    bool stop;
    int error;                       // first failed write (errno, EIO when unknown)
    size_t peak_bytes;
    uint64_t waits;
    double wait_s;
    double longest_write_s;
    // Encoder thread only
    flac_out_chunk_t *fill;          // chunk being filled
    uint64_t logical_pos;            // file position as libFLAC sees it
    bool direct;                     // after the first seek: synchronous writes
    bool error_reported;
} flac_out_queue_t;

#if defined(__linux__) && !defined(__ANDROID__) && defined(MISRC_THRD_CORE_SET_AFFINITY) && \
    MISRC_THRD_CORE_SET_AFFINITY && defined(HAVE_FLAC_THREADING) && HAVE_FLAC_THREADING && \
    defined(FLAC_API_VERSION_CURRENT) && FLAC_API_VERSION_CURRENT >= 14
#define FLAC_WRITER_SPREAD_WORKERS 1
#else
#define FLAC_WRITER_SPREAD_WORKERS 0
#endif

/* ============================================================================
 * Internal Writer Structure
 * ============================================================================ */
struct flac_writer {
    FLAC__StreamEncoder *encoder;
    FLAC__StreamMetadata *seektable;
    FLAC__StreamMetadata *vorbis_comment;  // User VC so encoder doesn't auto-append one after padding
    FLAC__StreamMetadata *padding;         // Padding after VC for in-place post-encode metadata updates
    FILE *output_file;
    bool use_stream_callbacks;       // Stream mode vs FILE mode

    // Configuration (copy)
    flac_writer_config_t config;
#if defined(FLAC_AFFINITY_WINDOWS)
    // Published by the writer before its first process call can create workers.
    flac_affinity_t affinity;
    DWORD worker_affinity_error;
    bool worker_affinity_error_reported;
#endif

    // Statistics
    uint64_t samples_written;
    uint64_t bytes_written;

    // Error state
    flac_writer_error_t last_error;
    char error_message[256];

    // Conversion buffer for int16->int32
    int32_t *conv_buffer;
    size_t conv_buffer_size;

    // Background output queue (stream mode), NULL = direct writes
    flac_out_queue_t *outq;

    // Stream mode: logical output position, and a copy of the metadata
    // region (every byte before the first audio frame, kept current through
    // libFLAC's finish-time rewrites) for flac_writer_finish_with_metadata.
    uint64_t out_pos;
    uint8_t *head;
    size_t head_len;
    size_t head_cap;
    bool head_frozen;     // first audio frame seen: head_len is final
    bool head_failed;     // unexpected layout or too large: no in-place edit

#if FLAC_WRITER_SPREAD_WORKERS
    // Low-power systems (common/threading.h): libFLAC starts its workers
    // inside the first process() calls, from the calling thread, and they
    // inherit its affinity - the fast cluster for a capture writer. Those
    // calls run on every core so the workers do too.
    uint64_t spread_until_samples;   // 0 = off
    cpu_set_t worker_mask;
#endif
};

static void flac_out_queue_report_error(flac_writer_t *writer);  // after report_error()

/* ============================================================================
 * Background output queue (config.async_output_bytes, stream mode)
 *
 * The write callback copies libFLAC's output into 8 MB chunks; a thread of
 * the writer's own writes whole chunks to the file, so a slow or stalling
 * target delays the queue instead of the encoder (and its verify). tell
 * returns the logical position. The first seek (libFLAC's metadata update at
 * finish) drains the queue; from then on this thread writes, still through
 * the chunk: the update rewrites the seektable one 18-byte point at a time,
 * 262,144 writes for MISRC's template, which reach the file as one. After a
 * failed write the rest of the queue is dropped, and the next callback
 * fails.
 * ============================================================================ */
static size_t flac_out_sink_write(flac_writer_t *writer, const void *data, size_t bytes) {
    return writer->config.sink_write ?
        writer->config.sink_write(data, 1, bytes, writer->output_file) :
        fwrite(data, 1, bytes, writer->output_file);
}

static void flac_out_queue_run(flac_writer_t *writer) {
    flac_out_queue_t *q = writer->outq;
    flac_q_lock(&q->lock);
    for (;;) {
        while (!q->head && !q->stop) flac_q_cond_wait(&q->work, &q->lock);
        flac_out_chunk_t *chunk = q->head;
        if (!chunk) break;  // stop, and everything is written
        q->head = chunk->next;
        if (!q->head) q->tail = NULL;
        q->writing = true;
        int failed = q->error;
        flac_q_unlock(&q->lock);

        double start = flac_q_now();
        int err = 0;
        if (!failed) {  // after a failure, writing on would leave a gap in the file
            errno = 0;
            if (flac_out_sink_write(writer, chunk->data, chunk->used) != chunk->used) {
                err = errno ? errno : EIO;
            }
        }
        double took = flac_q_now() - start;

        flac_q_lock(&q->lock);
        q->writing = false;
        if (took > q->longest_write_s) q->longest_write_s = took;
        if (err && !q->error) q->error = err;
        q->queued_bytes -= chunk->used;
        bool keep = q->spare_count < FLAC_OUT_SPARE_CHUNKS;
        if (keep) {
            chunk->next = q->spare;
            q->spare = chunk;
            q->spare_count++;
        } else {
            q->allocated_chunks--;
        }
        flac_q_cond_broadcast(&q->room);
        if (!keep) {
            flac_q_unlock(&q->lock);
            free(chunk);
            flac_q_lock(&q->lock);
        }
    }
    flac_q_unlock(&q->lock);
}

#if defined(_WIN32)
static unsigned __stdcall flac_out_queue_thread(void *arg) {
    flac_out_queue_run((flac_writer_t *)arg);
    return 0;
}
static bool flac_q_thread_start(flac_q_thread_t *thread, flac_writer_t *writer) {
    uintptr_t handle = _beginthreadex(NULL, 0, flac_out_queue_thread, writer, 0, NULL);
    if (!handle) return false;
    *thread = (HANDLE)handle;
    return true;
}
static void flac_q_thread_join(flac_q_thread_t thread) {
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}
#else
static void *flac_out_queue_thread(void *arg) {
    flac_out_queue_run((flac_writer_t *)arg);
    return NULL;
}
static bool flac_q_thread_start(flac_q_thread_t *thread, flac_writer_t *writer) {
    return pthread_create(thread, NULL, flac_out_queue_thread, writer) == 0;
}
static void flac_q_thread_join(flac_q_thread_t thread) {
    pthread_join(thread, NULL);
}
#endif

// The encoder's next chunk: a spare, a new one while under the limit, or
// the next one the writer thread brings back. NULL after a write error.
static flac_out_chunk_t *flac_out_queue_take(flac_out_queue_t *q) {
    flac_out_chunk_t *chunk = NULL;
    bool waited = false;
    double start = 0.0;
    flac_q_lock(&q->lock);
    while (!q->error) {
        if (q->spare) {
            chunk = q->spare;
            q->spare = chunk->next;
            q->spare_count--;
            break;
        }
        if (q->allocated_chunks < q->max_chunks) {
            q->allocated_chunks++;
            flac_q_unlock(&q->lock);
            chunk = (flac_out_chunk_t *)malloc(sizeof(*chunk));
            flac_q_lock(&q->lock);
            if (chunk) break;
            // Out of memory: keep to the chunks there are.
            q->allocated_chunks--;
            q->max_chunks = q->allocated_chunks;
            if (q->allocated_chunks == 0) q->error = ENOMEM;
            continue;
        }
        if (!waited) {
            waited = true;
            q->waits++;
            start = flac_q_now();
        }
        flac_q_cond_wait(&q->room, &q->lock);
    }
    if (waited) q->wait_s += flac_q_now() - start;
    flac_q_unlock(&q->lock);
    if (chunk) {
        chunk->next = NULL;
        chunk->used = 0;
    }
    return chunk;
}

static void flac_out_queue_submit(flac_out_queue_t *q, flac_out_chunk_t *chunk) {
    flac_q_lock(&q->lock);
    chunk->next = NULL;
    if (q->tail) q->tail->next = chunk;
    else q->head = chunk;
    q->tail = chunk;
    q->queued_bytes += chunk->used;
    if (q->queued_bytes > q->peak_bytes) q->peak_bytes = q->queued_bytes;
    flac_q_cond_broadcast(&q->work);
    flac_q_unlock(&q->lock);
}

static void flac_out_queue_give_back(flac_out_queue_t *q, flac_out_chunk_t *chunk) {
    flac_q_lock(&q->lock);
    chunk->next = q->spare;
    q->spare = chunk;
    q->spare_count++;
    flac_q_cond_broadcast(&q->room);
    flac_q_unlock(&q->lock);
}

// After the first seek: write the filled part of the chunk on this thread,
// at the file's current position. Returns the first write error, or 0.
static int flac_out_direct_flush(flac_writer_t *writer) {
    flac_out_queue_t *q = writer->outq;
    int err = 0;
    if (q->fill && q->fill->used) {
        size_t used = q->fill->used;
        q->fill->used = 0;
        errno = 0;
        if (flac_out_sink_write(writer, q->fill->data, used) != used) err = errno ? errno : EIO;
    }
    flac_q_lock(&q->lock);
    if (err && !q->error) q->error = err;
    err = q->error;
    flac_q_unlock(&q->lock);
    return err;
}

static bool flac_out_queue_write(flac_writer_t *writer, const FLAC__byte *data, size_t bytes) {
    flac_out_queue_t *q = writer->outq;
    while (bytes > 0) {
        if (!q->fill && !(q->fill = flac_out_queue_take(q))) return false;
        size_t room = FLAC_WRITER_OUTPUT_CHUNK_BYTES - q->fill->used;
        size_t n = bytes < room ? bytes : room;
        memcpy(q->fill->data + q->fill->used, data, n);
        q->fill->used += n;
        q->logical_pos += n;
        data += n;
        bytes -= n;
        if (q->fill->used == FLAC_WRITER_OUTPUT_CHUNK_BYTES) {
            if (q->direct) {
                if (flac_out_direct_flush(writer) != 0) return false;
            } else {
                flac_out_queue_submit(q, q->fill);
                q->fill = NULL;
            }
        }
    }
    return true;
}

// Hand over the partly filled chunk and wait until the writer thread has
// written everything. Returns the first write error, or 0.
static int flac_out_queue_drain(flac_out_queue_t *q) {
    if (q->fill) {
        if (q->fill->used) flac_out_queue_submit(q, q->fill);
        else flac_out_queue_give_back(q, q->fill);
        q->fill = NULL;
    }
    flac_q_lock(&q->lock);
    while (q->head || q->writing) flac_q_cond_wait(&q->room, &q->lock);
    int err = q->error;
    flac_q_unlock(&q->lock);
    return err;
}

// Start before init_stream (libFLAC writes the metadata blocks there). Off,
// or not possible (a target without tell, no thread): direct writes.
static void flac_out_queue_start(flac_writer_t *writer) {
    size_t chunks = writer->config.async_output_bytes / FLAC_WRITER_OUTPUT_CHUNK_BYTES;
    if (writer->config.async_output_bytes == 0) return;
    flac_file_off_t pos = writer->config.sink_tell ?
        (flac_file_off_t)writer->config.sink_tell(writer->output_file) :
        FLAC_STREAM_FTELL(writer->output_file);
    if (pos < 0) return;
    flac_out_queue_t *q = (flac_out_queue_t *)calloc(1, sizeof(*q));
    if (!q) return;
    q->max_chunks = chunks < 2 ? 2 : chunks;
    q->logical_pos = (uint64_t)pos;
    flac_q_lock_init(&q->lock);
    flac_q_cond_init(&q->work);
    flac_q_cond_init(&q->room);
    writer->outq = q;
    if (!flac_q_thread_start(&q->thread, writer)) {
        writer->outq = NULL;
        flac_q_cond_destroy(&q->room);
        flac_q_cond_destroy(&q->work);
        flac_q_lock_destroy(&q->lock);
        free(q);
    }
}

// Write what is queued, end the thread, free the queue. Returns the first
// write error, or 0.
static int flac_out_queue_stop(flac_writer_t *writer) {
    flac_out_queue_t *q = writer->outq;
    if (!q) return 0;
    int err = q->direct ? flac_out_direct_flush(writer) : flac_out_queue_drain(q);
    flac_q_lock(&q->lock);
    q->stop = true;
    flac_q_cond_broadcast(&q->work);
    flac_q_unlock(&q->lock);
    flac_q_thread_join(q->thread);
    free(q->fill);
    while (q->spare) {
        flac_out_chunk_t *chunk = q->spare;
        q->spare = chunk->next;
        free(chunk);
    }
    flac_q_cond_destroy(&q->room);
    flac_q_cond_destroy(&q->work);
    flac_q_lock_destroy(&q->lock);
    writer->outq = NULL;
    free(q);
    return err;
}

/* ============================================================================
 * Thread count status strings (for FLAC API v14+)
 * ============================================================================ */
#if defined(HAVE_FLAC_THREADING) && HAVE_FLAC_THREADING && \
    defined(FLAC_API_VERSION_CURRENT) && FLAC_API_VERSION_CURRENT >= 14
static const char* flac_thread_status_string(uint32_t status) {
    switch (status) {
        case FLAC__STREAM_ENCODER_SET_NUM_THREADS_OK:
            return "OK";
        case FLAC__STREAM_ENCODER_SET_NUM_THREADS_NOT_COMPILED_WITH_MULTITHREADING_ENABLED:
            return "Not compiled with multithreading";
        case FLAC__STREAM_ENCODER_SET_NUM_THREADS_ALREADY_INITIALIZED:
            return "Already initialized";
        case FLAC__STREAM_ENCODER_SET_NUM_THREADS_TOO_MANY_THREADS:
            return "Too many threads";
        default:
            return "Unknown error";
    }
}
#endif

/* ============================================================================
 * Stream Callbacks (for stream mode)
 * These callbacks enable libflac to update metadata (STREAMINFO, seektable)
 * after encoding is complete, which is required for proper file loading.
 * ============================================================================ */

// Metadata-region copy (see struct flac_writer). Libflac writes metadata
// with samples == 0 and frames with samples > 0.
#define FLAC_WRITER_HEAD_MAX ((size_t)64 * 1024 * 1024)
static void flac_head_note_write(flac_writer_t *writer, const FLAC__byte *buffer,
                                 size_t bytes, uint32_t samples)
{
    if (!writer->head_failed) {
        if (!writer->head_frozen && samples > 0) writer->head_frozen = true;
        if (!writer->head_frozen) {
            size_t need = writer->head_len + bytes;
            if (writer->out_pos != writer->head_len || need > FLAC_WRITER_HEAD_MAX) {
                writer->head_failed = true;
            } else {
                if (need > writer->head_cap) {
                    size_t cap = writer->head_cap ? writer->head_cap : 65536;
                    while (cap < need) cap *= 2;
                    uint8_t *grown = realloc(writer->head, cap);
                    if (!grown) writer->head_failed = true;
                    else { writer->head = grown; writer->head_cap = cap; }
                }
                if (!writer->head_failed) {
                    memcpy(writer->head + writer->head_len, buffer, bytes);
                    writer->head_len = need;
                }
            }
        } else if (writer->out_pos < writer->head_len) {
            size_t room = writer->head_len - (size_t)writer->out_pos;
            memcpy(writer->head + writer->out_pos, buffer, bytes < room ? bytes : room);
        }
    }
    writer->out_pos += bytes;
}

// Write callback - writes encoded data to file and tracks bytes
static FLAC__StreamEncoderWriteStatus stream_write_callback(
    const FLAC__StreamEncoder *encoder,
    const FLAC__byte buffer[],
    size_t bytes,
    uint32_t samples,
    uint32_t current_frame,
    void *client_data)
{
    (void)encoder; (void)current_frame;
    flac_writer_t *writer = (flac_writer_t *)client_data;

    flac_head_note_write(writer, buffer, bytes, samples);
    if (writer->outq) {
        if (!flac_out_queue_write(writer, buffer, bytes)) {
            flac_out_queue_report_error(writer);
            return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
        }
    } else if (flac_out_sink_write(writer, buffer, bytes) != bytes) {
        return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
    }

    writer->bytes_written += bytes;

    // Call user callback if provided
    if (writer->config.bytes_cb) {
        writer->config.bytes_cb(writer->config.callback_user_data, bytes);
    }

    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

// Seek callback - allows libflac to seek back and update metadata
static FLAC__StreamEncoderSeekStatus stream_seek_callback(
    const FLAC__StreamEncoder *encoder,
    FLAC__uint64 absolute_byte_offset,
    void *client_data)
{
    (void)encoder;
    flac_writer_t *writer = (flac_writer_t *)client_data;
    if (absolute_byte_offset > flac_stream_max_offset()) {
        return FLAC__STREAM_ENCODER_SEEK_STATUS_ERROR;
    }
    if (writer->outq) {
        // The metadata update at finish: everything queued goes first, then
        // this thread seeks and writes the rewrites itself.
        int err = writer->outq->direct ? flac_out_direct_flush(writer) : flac_out_queue_drain(writer->outq);
        writer->outq->direct = true;
        if (err) {
            flac_out_queue_report_error(writer);
            return FLAC__STREAM_ENCODER_SEEK_STATUS_ERROR;
        }
    }
    if ((writer->config.sink_seek ?
         writer->config.sink_seek(writer->output_file, (int64_t)absolute_byte_offset, SEEK_SET) :
         FLAC_STREAM_FSEEK(writer->output_file, (flac_file_off_t)absolute_byte_offset, SEEK_SET)) != 0) {
        return FLAC__STREAM_ENCODER_SEEK_STATUS_ERROR;
    }
    writer->out_pos = absolute_byte_offset;
    return FLAC__STREAM_ENCODER_SEEK_STATUS_OK;
}

// Tell callback - reports current file position to libflac
static FLAC__StreamEncoderTellStatus stream_tell_callback(
    const FLAC__StreamEncoder *encoder,
    FLAC__uint64 *absolute_byte_offset,
    void *client_data)
{
    (void)encoder;
    flac_writer_t *writer = (flac_writer_t *)client_data;
    if (writer->outq && !writer->outq->direct) {
        *absolute_byte_offset = (FLAC__uint64)writer->outq->logical_pos;
        return FLAC__STREAM_ENCODER_TELL_STATUS_OK;
    }
    if (writer->outq && flac_out_direct_flush(writer) != 0) {
        flac_out_queue_report_error(writer);
        return FLAC__STREAM_ENCODER_TELL_STATUS_ERROR;
    }
    flac_file_off_t pos = writer->config.sink_tell ?
        (flac_file_off_t)writer->config.sink_tell(writer->output_file) :
        FLAC_STREAM_FTELL(writer->output_file);
    if (pos < 0) {
        return FLAC__STREAM_ENCODER_TELL_STATUS_ERROR;
    }
    *absolute_byte_offset = (FLAC__uint64)pos;
    return FLAC__STREAM_ENCODER_TELL_STATUS_OK;
}

/* ============================================================================
 * Error Reporting Helper
 * ============================================================================ */
static void report_error(flac_writer_t *writer, flac_writer_error_t error, const char *msg) {
    writer->last_error = error;
    strncpy(writer->error_message, msg, sizeof(writer->error_message) - 1);
    writer->error_message[sizeof(writer->error_message) - 1] = '\0';

    if (writer->config.error_cb) {
        writer->config.error_cb(writer->config.callback_user_data, error, msg);
    }
}

static void flac_out_queue_report_error(flac_writer_t *writer) {
    flac_out_queue_t *q = writer->outq;
    flac_q_lock(&q->lock);
    int err = q->error;
    flac_q_unlock(&q->lock);
    if (!err || q->error_reported) return;
    q->error_reported = true;
    char msg[256];
    snprintf(msg, sizeof(msg), "FLAC output write failed: %s", strerror(err));
    report_error(writer, FLAC_WRITER_ERR_PROCESS, msg);
}

#if defined(FLAC_AFFINITY_WINDOWS)
typedef struct {
    SRWLOCK lock;
    CONDITION_VARIABLE ready;
    const GROUP_AFFINITY *affinity;
    void *(*entry)(void *);
    void *arg;
    DWORD affinity_error;
    bool started;
} flac_worker_start_t;

static _Thread_local flac_writer_t *flac_starting_workers;

static void *flac_worker_start(void *arg) {
    flac_worker_start_t *start = arg;
    AcquireSRWLockExclusive(&start->lock);
    void *(*entry)(void *) = start->entry;
    void *entry_arg = start->arg;
    if (!SetThreadGroupAffinity(GetCurrentThread(), start->affinity, NULL)) {
        start->affinity_error = GetLastError();
    }
    start->started = true;
    WakeConditionVariable(&start->ready);
    ReleaseSRWLockExclusive(&start->lock);

    // libFLAC waits for this worker even when setting affinity fails.
    return entry(entry_arg);
}

int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*entry)(void *), void *arg);

// The Windows GUI link redirects static libFLAC's worker creation here.
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*entry)(void *), void *arg) {
    flac_writer_t *writer = flac_starting_workers;
    if (!writer || arg != writer->encoder) {
        return __real_pthread_create(thread, attr, entry, arg);
    }

    // Wait for the worker to take the entry arguments and apply affinity.
    // This keeps the handoff on the stack without an extra allocation failure.
    flac_worker_start_t start = {
        .lock = SRWLOCK_INIT,
        .ready = CONDITION_VARIABLE_INIT,
        .affinity = &writer->affinity,
        .entry = entry,
        .arg = arg,
    };
    int rc = __real_pthread_create(thread, attr, flac_worker_start, &start);
    if (rc != 0) return rc;

    AcquireSRWLockExclusive(&start.lock);
    while (!start.started) {
        SleepConditionVariableSRW(&start.ready, &start.lock, INFINITE, 0);
    }
    if (!writer->worker_affinity_error) {
        writer->worker_affinity_error = start.affinity_error;
    }
    ReleaseSRWLockExclusive(&start.lock);
    return 0;
}

static void flac_writer_report_worker_affinity_error(flac_writer_t *writer) {
    if (writer->worker_affinity_error_reported) return;
    DWORD error = writer->worker_affinity_error;
    if (error) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed to apply FLAC compression worker affinity \"%s\" (Windows error %lu)",
                 writer->config.affinity_cpu_list, error);
        writer->worker_affinity_error_reported = true;
        report_error(writer, FLAC_WRITER_ERR_AFFINITY, msg);
    }
}
#endif

/* ============================================================================
 * Default Configuration
 * ============================================================================ */
flac_writer_config_t flac_writer_default_config(void) {
    flac_writer_config_t config = {
        .sample_rate = 40000,
        .bits_per_sample = 16,
        .compression_level = 1,
        .verify = false,
        .num_threads = 0,  // Auto-detect
        .affinity_enabled = false,
        .affinity_cpu_list = "",
        .enable_seektable = true,
        .seektable_spacing = 1 << 18,  // ~6.5 seconds at 40kHz
        .error_cb = NULL,
        .bytes_cb = NULL,
        .callback_user_data = NULL,
        .async_output_bytes = 0
    };
    return config;
}

/* Low-power systems: plan the first process() calls on every core. */
static void flac_writer_plan_worker_spread(flac_writer_t *writer) {
#if FLAC_WRITER_SPREAD_WORKERS
    uint32_t threads = FLAC__stream_encoder_get_num_threads(writer->encoder);
    if (writer->config.affinity_enabled || threads <= 1) return;  // a user's pin stands
    if (thrd_flac_worker_mask(&writer->worker_mask) <= 0) return;
    // One worker starts per frame until all are running; frames are at most
    // 65535 samples.
    writer->spread_until_samples = ((uint64_t)threads + 2u) * 65536u;
#else
    (void)writer;
#endif
}

/* ============================================================================
 * Internal: Configure Encoder (common setup for both modes)
 * ============================================================================ */
static flac_writer_error_t configure_encoder(flac_writer_t *writer) {
    FLAC__StreamEncoder *enc = writer->encoder;
    FLAC__bool ok = true;

    ok &= FLAC__stream_encoder_set_verify(enc, writer->config.verify);
    ok &= FLAC__stream_encoder_set_compression_level(enc, writer->config.compression_level);
    ok &= FLAC__stream_encoder_set_channels(enc, 1);  // Always mono for MISRC
    ok &= FLAC__stream_encoder_set_bits_per_sample(enc, writer->config.bits_per_sample);
    ok &= FLAC__stream_encoder_set_sample_rate(enc, writer->config.sample_rate);
    ok &= FLAC__stream_encoder_set_total_samples_estimate(enc, 0);  // Unknown length
    ok &= FLAC__stream_encoder_set_blocksize(enc, writer->config.blocksize);
    ok &= FLAC__stream_encoder_set_streamable_subset(enc,
        FLAC__format_blocksize_is_subset(writer->config.blocksize, writer->config.sample_rate));

    if (!ok) {
        report_error(writer, FLAC_WRITER_ERR_CONFIG, "Failed to configure FLAC encoder parameters");
        return FLAC_WRITER_ERR_CONFIG;
    }

    // Multi-threading (FLAC API v14+) - changed from previous version to allow explicit single-threaded mode with num_threads=1
#if defined(HAVE_FLAC_THREADING) && HAVE_FLAC_THREADING
    if (writer->config.num_threads != 1) {  // 1 means explicitly single-threaded
        uint32_t threads = writer->config.num_threads;
        uint32_t status = FLAC__stream_encoder_set_num_threads(enc, threads);
        if (status != FLAC__STREAM_ENCODER_SET_NUM_THREADS_OK) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Failed to set FLAC threads: %s",
                     flac_thread_status_string(status));
            report_error(writer, FLAC_WRITER_ERR_THREADS, msg);
            // Non-fatal - continue with default threading
        }
    }
#endif

    /* Metadata block order in the output file (STREAMINFO is always first,
     * auto-created by the encoder):
     *   STREAMINFO -> VORBIS_COMMENT -> PADDING -> SEEKTABLE -> audio
     *
     * Providing our own VORBIS_COMMENT prevents the encoder from auto-appending
     * one after the seektable (which would put it out of padding range). The
     * PADDING block sits right after the VORBIS_COMMENT so that post-encode
     * metadata updates (duration tags appended to the VC block by the recorder
     * finalize step) can grow the VC block in place by consuming adjacent
     * padding — no temp file, no full-file rewrite. Without this padding the
     * metadata chain/simple-iterator APIs must rewrite the entire multi-GB
     * FLAC file to a temp copy for any metadata change. */
    writer->vorbis_comment = FLAC__metadata_object_new(FLAC__METADATA_TYPE_VORBIS_COMMENT);
    if (!writer->vorbis_comment) {
        report_error(writer, FLAC_WRITER_ERR_CONFIG, "Failed to allocate FLAC vorbis comment");
        return FLAC_WRITER_ERR_CONFIG;
    }
    /* The encoder sets the vendor string during init; we leave it empty here. */

    writer->padding = FLAC__metadata_object_new(FLAC__METADATA_TYPE_PADDING);
    if (!writer->padding) {
        report_error(writer, FLAC_WRITER_ERR_CONFIG, "Failed to allocate FLAC padding");
        FLAC__metadata_object_delete(writer->vorbis_comment);
        writer->vorbis_comment = NULL;
        return FLAC_WRITER_ERR_CONFIG;
    }
    writer->padding->length = 4096;  /* ample room for duration tag entries */

    // Seektable
    if (writer->config.enable_seektable) {
        writer->seektable = FLAC__metadata_object_new(FLAC__METADATA_TYPE_SEEKTABLE);
        if (!writer->seektable) {
            report_error(writer, FLAC_WRITER_ERR_SEEKTABLE, "Failed to allocate seektable");
            FLAC__metadata_object_delete(writer->vorbis_comment);
            writer->vorbis_comment = NULL;
            FLAC__metadata_object_delete(writer->padding);
            writer->padding = NULL;
            return FLAC_WRITER_ERR_SEEKTABLE;
        }

        uint32_t spacing = writer->config.seektable_spacing;
        if (spacing == 0) spacing = 1 << 18;

        // Estimate for very long recordings (up to ~1.5 years at 40kHz)
        if (!FLAC__metadata_object_seektable_template_append_spaced_points(
                writer->seektable, spacing, (uint64_t)1 << 41)) {
            report_error(writer, FLAC_WRITER_ERR_SEEKTABLE, "Failed to configure seektable");
            FLAC__metadata_object_delete(writer->seektable);
            writer->seektable = NULL;
            FLAC__metadata_object_delete(writer->vorbis_comment);
            writer->vorbis_comment = NULL;
            FLAC__metadata_object_delete(writer->padding);
            writer->padding = NULL;
            return FLAC_WRITER_ERR_SEEKTABLE;
        }
    }

    /* Set metadata in order: VC, padding, then seektable (if enabled). */
    int meta_count = 0;
    FLAC__StreamMetadata *metadata[3];
    metadata[meta_count++] = writer->vorbis_comment;
    metadata[meta_count++] = writer->padding;
    if (writer->seektable) {
        metadata[meta_count++] = writer->seektable;
    }
    if (!FLAC__stream_encoder_set_metadata(enc, metadata, (uint32_t)meta_count)) {
        report_error(writer, FLAC_WRITER_ERR_CONFIG, "Failed to set FLAC metadata array");
        FLAC__metadata_object_delete(writer->vorbis_comment);
        writer->vorbis_comment = NULL;
        FLAC__metadata_object_delete(writer->padding);
        writer->padding = NULL;
        if (writer->seektable) {
            FLAC__metadata_object_delete(writer->seektable);
            writer->seektable = NULL;
        }
        return FLAC_WRITER_ERR_CONFIG;
    }

    return FLAC_WRITER_OK;
}

flac_writer_error_t flac_writer_apply_thread_affinity(flac_writer_t *writer) {
    if (!writer) return FLAC_WRITER_ERR_ALLOC;

    if (!writer->config.affinity_enabled) {
        return FLAC_WRITER_OK;
    }

#if (defined(__linux__) && !defined(__ANDROID__)) || defined(FLAC_AFFINITY_WINDOWS)
    flac_affinity_t target_set;
    char parse_err[256];
    if (!flac_writer_parse_affinity_cpu_list(
            writer->config.affinity_cpu_list,
            &target_set,
            parse_err,
            sizeof(parse_err))) {
        report_error(writer, FLAC_WRITER_ERR_AFFINITY, parse_err);
        return FLAC_WRITER_ERR_AFFINITY;
    }

#if defined(__linux__) && !defined(__ANDROID__)
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(target_set), &target_set);
    if (rc != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed to apply FLAC thread affinity \"%s\": %s",
                 writer->config.affinity_cpu_list[0] ? writer->config.affinity_cpu_list : "(empty)",
                 strerror(rc));
        report_error(writer, FLAC_WRITER_ERR_AFFINITY, msg);
        return FLAC_WRITER_ERR_AFFINITY;
    }
#else
    if (!SetThreadGroupAffinity(GetCurrentThread(), &target_set, NULL)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed to apply FLAC writer affinity \"%s\" (Windows error %lu)",
                 writer->config.affinity_cpu_list, GetLastError());
        report_error(writer, FLAC_WRITER_ERR_AFFINITY, msg);
        return FLAC_WRITER_ERR_AFFINITY;
    }
    writer->affinity = target_set;
#endif

    return FLAC_WRITER_OK;
#elif defined(_WIN32)
    report_error(writer, FLAC_WRITER_ERR_AFFINITY, "FLAC affinity is unavailable in this Windows build");
    return FLAC_WRITER_ERR_AFFINITY;
#else
    report_error(writer, FLAC_WRITER_ERR_AFFINITY, "FLAC affinity is available on Linux and compatible Windows builds");
    return FLAC_WRITER_ERR_AFFINITY;
#endif
}

/* ============================================================================
 * Create Writer (FILE mode)
 * ============================================================================ */
flac_writer_t *flac_writer_create_file(FILE *output_file, const flac_writer_config_t *config) {
    flac_writer_t *writer = calloc(1, sizeof(flac_writer_t));
    if (!writer) return NULL;

    writer->config = *config;
    writer->output_file = output_file;
    writer->use_stream_callbacks = false;

    writer->encoder = FLAC__stream_encoder_new();
    if (!writer->encoder) {
        report_error(writer, FLAC_WRITER_ERR_ALLOC, "Failed to allocate FLAC encoder");
        free(writer);
        return NULL;
    }

    flac_writer_error_t err = configure_encoder(writer);
    if (err != FLAC_WRITER_OK) {
        FLAC__stream_encoder_delete(writer->encoder);
        if (writer->seektable) FLAC__metadata_object_delete(writer->seektable);
        if (writer->vorbis_comment) FLAC__metadata_object_delete(writer->vorbis_comment);
        if (writer->padding) FLAC__metadata_object_delete(writer->padding);
        free(writer);
        return NULL;
    }
    flac_writer_plan_worker_spread(writer);

    FLAC__StreamEncoderInitStatus init_status =
        FLAC__stream_encoder_init_FILE(writer->encoder, output_file, NULL, NULL);

    if (init_status != FLAC__STREAM_ENCODER_INIT_STATUS_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "FLAC init failed: %s",
                 FLAC__StreamEncoderInitStatusString[init_status]);
        report_error(writer, FLAC_WRITER_ERR_INIT, msg);
        FLAC__stream_encoder_delete(writer->encoder);
        if (writer->seektable) FLAC__metadata_object_delete(writer->seektable);
        if (writer->vorbis_comment) FLAC__metadata_object_delete(writer->vorbis_comment);
        if (writer->padding) FLAC__metadata_object_delete(writer->padding);
        free(writer);
        return NULL;
    }

    return writer;
}

/* ============================================================================
 * Create Writer (Stream callback mode)
 * ============================================================================ */
flac_writer_t *flac_writer_create_stream(FILE *output_file, const flac_writer_config_t *config) {
    flac_writer_t *writer = calloc(1, sizeof(flac_writer_t));
    if (!writer) return NULL;

    writer->config = *config;
    writer->output_file = output_file;
    writer->use_stream_callbacks = true;

    writer->encoder = FLAC__stream_encoder_new();
    if (!writer->encoder) {
        report_error(writer, FLAC_WRITER_ERR_ALLOC, "Failed to allocate FLAC encoder");
        free(writer);
        return NULL;
    }

    flac_writer_error_t err = configure_encoder(writer);
    if (err != FLAC_WRITER_OK) {
        FLAC__stream_encoder_delete(writer->encoder);
        if (writer->seektable) FLAC__metadata_object_delete(writer->seektable);
        if (writer->vorbis_comment) FLAC__metadata_object_delete(writer->vorbis_comment);
        if (writer->padding) FLAC__metadata_object_delete(writer->padding);
        free(writer);
        return NULL;
    }

    flac_writer_plan_worker_spread(writer);
    flac_out_queue_start(writer);

    // Use stream mode with seek/tell callbacks so libflac can update
    // STREAMINFO and seektable metadata after encoding completes.
    // This is critical for proper file loading in players like Audacity.
    FLAC__StreamEncoderInitStatus init_status =
        FLAC__stream_encoder_init_stream(
            writer->encoder,
            stream_write_callback,
            stream_seek_callback,   // enables metadata updates
            stream_tell_callback,   // enables metadata updates
            NULL,                   // metadata callback (not needed with seek/tell)
            writer
        );

    if (init_status != FLAC__STREAM_ENCODER_INIT_STATUS_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "FLAC stream init failed: %s",
                 FLAC__StreamEncoderInitStatusString[init_status]);
        report_error(writer, FLAC_WRITER_ERR_INIT, msg);
        FLAC__stream_encoder_delete(writer->encoder);
        (void)flac_out_queue_stop(writer);
        if (writer->seektable) FLAC__metadata_object_delete(writer->seektable);
        if (writer->vorbis_comment) FLAC__metadata_object_delete(writer->vorbis_comment);
        if (writer->padding) FLAC__metadata_object_delete(writer->padding);
        free(writer);
        return NULL;
    }

    return writer;
}

/* ============================================================================
 * Process Samples (int32_t)
 * ============================================================================ */
int flac_writer_process(flac_writer_t *writer, const int32_t *samples, uint32_t num_samples) {
    if (!writer || !samples || num_samples == 0) return -1;

    // FLAC expects pointer to array of pointers (for multi-channel)
    // For mono, we pass address of our single pointer
    const FLAC__int32 *channel_ptrs[1] = { samples };

#if defined(FLAC_AFFINITY_WINDOWS)
    flac_writer_t *previous_writer = flac_starting_workers;
    flac_starting_workers = writer->affinity.Mask ? writer : NULL;
#endif
#if FLAC_WRITER_SPREAD_WORKERS
    cpu_set_t saved_affinity;
    bool widened = false;
    if (writer->samples_written < writer->spread_until_samples &&
        pthread_getaffinity_np(pthread_self(), sizeof(saved_affinity), &saved_affinity) == 0 &&
        !CPU_EQUAL(&saved_affinity, &writer->worker_mask)) {
        widened = pthread_setaffinity_np(pthread_self(), sizeof(writer->worker_mask),
                                         &writer->worker_mask) == 0;
    }
#endif
    FLAC__bool ok = FLAC__stream_encoder_process(writer->encoder, channel_ptrs, num_samples);
#if FLAC_WRITER_SPREAD_WORKERS
    if (widened) (void)pthread_setaffinity_np(pthread_self(), sizeof(saved_affinity), &saved_affinity);
#endif
#if defined(FLAC_AFFINITY_WINDOWS)
    flac_starting_workers = previous_writer;
    if (writer->affinity.Mask) flac_writer_report_worker_affinity_error(writer);
#endif
    if (!ok) {
        char msg[256];
        snprintf(msg, sizeof(msg), "FLAC process error: %s",
                 FLAC__StreamEncoderStateString[FLAC__stream_encoder_get_state(writer->encoder)]);
        report_error(writer, FLAC_WRITER_ERR_PROCESS, msg);
        return -1;
    }

    writer->samples_written += num_samples;
    return (int)num_samples;
}

/* ============================================================================
 * Process Samples (int16_t convenience)
 * ============================================================================ */
int flac_writer_process_int16(flac_writer_t *writer, const int16_t *samples, uint32_t num_samples) {
    if (!writer || !samples || num_samples == 0) return -1;

    // Ensure conversion buffer is large enough
    if (writer->conv_buffer_size < num_samples) {
        int32_t *new_buf = realloc(writer->conv_buffer, num_samples * sizeof(int32_t));
        if (!new_buf) {
            report_error(writer, FLAC_WRITER_ERR_ALLOC, "Failed to allocate conversion buffer");
            return -1;
        }
        writer->conv_buffer = new_buf;
        writer->conv_buffer_size = num_samples;
    }

    // Convert int16 to int32 (sign-extend)
    for (uint32_t i = 0; i < num_samples; i++) {
        writer->conv_buffer[i] = samples[i];
    }

    return flac_writer_process(writer, writer->conv_buffer, num_samples);
}

/* ============================================================================
 * Finish Encoding
 * ============================================================================ */
static flac_writer_error_t flac_writer_finish_encode(flac_writer_t *writer);
static void flac_writer_destroy(flac_writer_t *writer);

flac_writer_error_t flac_writer_finish(flac_writer_t *writer) {
    if (!writer) return FLAC_WRITER_ERR_ALLOC;
    flac_writer_error_t result = flac_writer_finish_encode(writer);
    flac_writer_destroy(writer);
    return result;
}

/* In-memory read handle over the metadata copy, and the output-handle
 * write/seek used for the in-place rewrite. */
typedef struct { const uint8_t *data; size_t len; size_t pos; } flac_head_reader_t;
static size_t flac_head_io_read(void *ptr, size_t size, size_t n, FLAC__IOHandle h) {
    flac_head_reader_t *r = (flac_head_reader_t *)h;
    if (!size) return 0;
    size_t avail = r->len - r->pos, items = n;
    if (items > avail / size) items = avail / size;
    memcpy(ptr, r->data + r->pos, items * size);
    r->pos += items * size;
    return items;
}
static int flac_head_io_seek(FLAC__IOHandle h, FLAC__int64 offset, int whence) {
    flac_head_reader_t *r = (flac_head_reader_t *)h;
    FLAC__int64 base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (FLAC__int64)r->pos
                     : (FLAC__int64)r->len;
    FLAC__int64 to = base + offset;
    if (to < 0 || to > (FLAC__int64)r->len) return -1;
    r->pos = (size_t)to;
    return 0;
}
static FLAC__int64 flac_head_io_tell(FLAC__IOHandle h) {
    return (FLAC__int64)((flac_head_reader_t *)h)->pos;
}
static int flac_head_io_eof(FLAC__IOHandle h) {
    flac_head_reader_t *r = (flac_head_reader_t *)h;
    return r->pos >= r->len;
}
static size_t flac_out_io_write(const void *ptr, size_t size, size_t n, FLAC__IOHandle h) {
    flac_writer_t *writer = (flac_writer_t *)h;
    if (!size) return 0;
    return flac_out_sink_write(writer, ptr, size * n) / size;
}
static int flac_out_io_seek(FLAC__IOHandle h, FLAC__int64 offset, int whence) {
    flac_writer_t *writer = (flac_writer_t *)h;
    return writer->config.sink_seek
        ? writer->config.sink_seek(writer->output_file, (int64_t)offset, whence)
        : FLAC_STREAM_FSEEK(writer->output_file, (flac_file_off_t)offset, whence);
}

static bool flac_writer_rewrite_metadata(flac_writer_t *writer,
                                         flac_writer_metadata_edit_t edit, void *user)
{
    if (!writer->use_stream_callbacks || !writer->head_frozen || writer->head_failed ||
        !writer->head || writer->head_len == 0)
        return false;
    flac_head_reader_t reader = { writer->head, writer->head_len, 0 };
    const FLAC__IOCallbacks read_cb = {
        flac_head_io_read, NULL, flac_head_io_seek, flac_head_io_tell, flac_head_io_eof, NULL
    };
    const FLAC__IOCallbacks write_cb = {
        NULL, flac_out_io_write, flac_out_io_seek, NULL, NULL, NULL
    };
    FLAC__Metadata_Chain *chain = FLAC__metadata_chain_new();
    FLAC__Metadata_Iterator *it = FLAC__metadata_iterator_new();
    bool written = false;
    do {
        if (!chain || !it) break;
        if (!FLAC__metadata_chain_read_with_callbacks(chain, (FLAC__IOHandle)&reader, read_cb)) break;
        FLAC__metadata_iterator_init(it, chain);
        bool ok = true;
        uint64_t before = 0, after = 0;
        FLAC__StreamMetadata *padding = NULL;
        do {
            FLAC__StreamMetadata *block = FLAC__metadata_iterator_get_block(it);
            if (!block) continue;
            before += block->length;
            if (!edit(block, user)) { ok = false; break; }
            after += block->length;
            if (!padding && block->type == FLAC__METADATA_TYPE_PADDING) padding = block;
        } while (FLAC__metadata_iterator_next(it));
        if (!ok || !edit(NULL, user)) break;
        // Keep the metadata length unchanged by resizing the PADDING block
        // (it sits after the Vorbis comment, before the seektable: libFLAC's
        // chain write only absorbs changes into padding that is the LAST
        // block, so it would otherwise ask for a whole-file rewrite).
        if (after != before) {
            if (!padding) break;
            if (after > before) {
                if (padding->length < after - before) break;
                padding->length -= (uint32_t)(after - before);
            } else {
                padding->length += (uint32_t)(before - after);
            }
        }
        if (FLAC__metadata_chain_check_if_tempfile_needed(chain, /*use_padding=*/true)) break;
        if (!FLAC__metadata_chain_write_with_callbacks(chain, /*use_padding=*/true,
                                                       (FLAC__IOHandle)writer, write_cb)) {
            report_error(writer, FLAC_WRITER_ERR_FINISH, "In-place FLAC metadata rewrite failed");
            break;
        }
        // Leave the handle at the end of the file, where the caller expects it.
        written = flac_out_io_seek((FLAC__IOHandle)writer, 0, SEEK_END) == 0;
    } while (0);
    if (it) FLAC__metadata_iterator_delete(it);
    if (chain) FLAC__metadata_chain_delete(chain);
    return written;
}

flac_writer_error_t flac_writer_finish_with_metadata(flac_writer_t *writer,
                                                     flac_writer_metadata_edit_t edit,
                                                     void *user,
                                                     bool *metadata_written)
{
    if (metadata_written) *metadata_written = false;
    if (!writer) return FLAC_WRITER_ERR_ALLOC;
    flac_writer_error_t result = flac_writer_finish_encode(writer);
    if (result == FLAC_WRITER_OK && edit) {
        bool written = flac_writer_rewrite_metadata(writer, edit, user);
        if (metadata_written) *metadata_written = written;
    }
    flac_writer_destroy(writer);
    return result;
}

static flac_writer_error_t flac_writer_finish_encode(flac_writer_t *writer) {

    // Sort seektable before finishing
    if (writer->seektable) {
        FLAC__metadata_object_seektable_template_sort(writer->seektable, false);

        // Fix seektable for libflac < 1.5 (set unused points to placeholder)
#if !defined(FLAC_API_VERSION_CURRENT) || FLAC_API_VERSION_CURRENT < 14
        for (int i = (int)writer->seektable->data.seek_table.num_points - 1; i >= 0; i--) {
            if (writer->seektable->data.seek_table.points[i].stream_offset != 0) break;
            writer->seektable->data.seek_table.points[i].sample_number = 0xFFFFFFFFFFFFFFFFULL;
        }
#endif
    }

    FLAC__bool ok = FLAC__stream_encoder_finish(writer->encoder);
    flac_writer_error_t result = FLAC_WRITER_OK;

    if (!ok) {
        char msg[256];
        snprintf(msg, sizeof(msg), "FLAC finish error: %s",
                 FLAC__StreamEncoderStateString[FLAC__stream_encoder_get_state(writer->encoder)]);
        report_error(writer, FLAC_WRITER_ERR_FINISH, msg);
        result = FLAC_WRITER_ERR_FINISH;
    }

    // Normally already drained by the metadata update's seek.
    int queue_err = flac_out_queue_stop(writer);
    if (queue_err && result == FLAC_WRITER_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "FLAC output write failed: %s", strerror(queue_err));
        report_error(writer, FLAC_WRITER_ERR_FINISH, msg);
        result = FLAC_WRITER_ERR_FINISH;
    }
    return result;
}

static void flac_writer_destroy(flac_writer_t *writer) {
    if (writer->seektable) FLAC__metadata_object_delete(writer->seektable);
    if (writer->vorbis_comment) FLAC__metadata_object_delete(writer->vorbis_comment);
    if (writer->padding) FLAC__metadata_object_delete(writer->padding);
    FLAC__stream_encoder_delete(writer->encoder);
    if (writer->conv_buffer) free(writer->conv_buffer);
    free(writer->head);
    free(writer);
}

/* ============================================================================
 * Abort (cleanup without finalizing)
 * ============================================================================ */
void flac_writer_abort(flac_writer_t *writer) {
    if (!writer) return;

    if (writer->seektable) FLAC__metadata_object_delete(writer->seektable);
    if (writer->vorbis_comment) FLAC__metadata_object_delete(writer->vorbis_comment);
    if (writer->padding) FLAC__metadata_object_delete(writer->padding);
    FLAC__stream_encoder_delete(writer->encoder);  // no callbacks while deleting
    (void)flac_out_queue_stop(writer);
    if (writer->conv_buffer) free(writer->conv_buffer);
    free(writer->head);
    free(writer);
}

/* ============================================================================
 * Utility Functions
 * ============================================================================ */
const char *flac_writer_get_error_string(flac_writer_t *writer) {
    return writer ? writer->error_message : "NULL writer";
}

uint64_t flac_writer_get_samples_written(flac_writer_t *writer) {
    return writer ? writer->samples_written : 0;
}

uint64_t flac_writer_get_bytes_written(flac_writer_t *writer) {
    return writer ? writer->bytes_written : 0;
}

void flac_writer_get_output_stats(flac_writer_t *writer, flac_writer_output_stats_t *stats) {
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
    if (!writer || !writer->outq) return;
    flac_out_queue_t *q = writer->outq;
    flac_q_lock(&q->lock);
    stats->limit_bytes = q->max_chunks * FLAC_WRITER_OUTPUT_CHUNK_BYTES;
    stats->queued_bytes = q->queued_bytes;
    stats->peak_bytes = q->peak_bytes;
    stats->encoder_waits = q->waits;
    stats->encoder_wait_s = q->wait_s;
    stats->longest_write_s = q->longest_write_s;
    flac_q_unlock(&q->lock);
}

bool flac_writer_available(void) {
    return true;
}

const char *flac_writer_get_flac_version(void) {
    return FLAC__VERSION_STRING;
}

bool flac_writer_multithreading_available(void) {
#if defined(FLAC_API_VERSION_CURRENT) && FLAC_API_VERSION_CURRENT >= 14
    return true;
#else
    return false;
#endif
}

#else // LIBFLAC_ENABLED != 1

/* ============================================================================
 * Stub implementations when FLAC is disabled
 * ============================================================================ */

flac_writer_config_t flac_writer_default_config(void) {
    flac_writer_config_t config = {0};
    return config;
}

flac_writer_t *flac_writer_create_file(FILE *f, const flac_writer_config_t *c) {
    (void)f; (void)c;
    return NULL;
}

flac_writer_t *flac_writer_create_stream(FILE *f, const flac_writer_config_t *c) {
    (void)f; (void)c;
    return NULL;
}

int flac_writer_process(flac_writer_t *w, const int32_t *s, uint32_t n) {
    (void)w; (void)s; (void)n;
    return -1;
}

int flac_writer_process_int16(flac_writer_t *w, const int16_t *s, uint32_t n) {
    (void)w; (void)s; (void)n;
    return -1;
}

flac_writer_error_t flac_writer_finish(flac_writer_t *w) {
    (void)w;
    return FLAC_WRITER_ERR_DISABLED;
}

void flac_writer_abort(flac_writer_t *w) { (void)w; }

const char *flac_writer_get_error_string(flac_writer_t *w) {
    (void)w;
    return "FLAC support not compiled in";
}

uint64_t flac_writer_get_samples_written(flac_writer_t *w) { (void)w; return 0; }
uint64_t flac_writer_get_bytes_written(flac_writer_t *w) { (void)w; return 0; }
void flac_writer_get_output_stats(flac_writer_t *w, flac_writer_output_stats_t *stats) {
    (void)w;
    if (stats) memset(stats, 0, sizeof(*stats));
}
bool flac_writer_available(void) { return false; }
const char *flac_writer_get_flac_version(void) { return "N/A"; }
bool flac_writer_multithreading_available(void) { return false; }
flac_writer_error_t flac_writer_apply_thread_affinity(flac_writer_t *w) {
    (void)w;
    return FLAC_WRITER_ERR_DISABLED;
}

#endif // LIBFLAC_ENABLED
