/*
 * The broadcast fanout behind the legacy /rf and /baseband streams
 * (misrc_gui/net/gui_net_fanout.c).
 *
 * The case behind the disk spool (2026-12-05): 40 MSPS RF is 160 MB/s and
 * 1 GbE carries about 117 MB/s, so the fixed 256 MiB queue filled in about
 * 6 s and the client's stream was cut. With the spool a subscriber that
 * asks for it gets the whole stream late.
 *
 * Checks: every byte arrives once and in order through memory blocks and
 * spool files, at any read size; a subscriber without the spool is cut at
 * the queue limit as before; the spool's size cap and free-space floor cut
 * the stream with their reason; capture boundaries give exact byte counts;
 * a paced subscriber (audio) never runs ahead of its pacing stream (RF);
 * memory and spool space return when subscribers leave.
 */
#include "../misrc_gui/net/gui_net_fanout.h"
#include "../common/threading.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define KIB ((size_t)1024)
#define MIB ((size_t)1024 * 1024)

static const char *g_spool_dir;

/* The stream is a function of its position, so any slice can be checked. */
static uint8_t stream_byte(uint64_t pos) {
    uint64_t word = (pos / 8 + 1) * UINT64_C(0x9E3779B97F4A7C15);
    return (uint8_t)(word >> (8 * (pos % 8)));
}

static void stream_fill(uint8_t *buf, uint64_t pos, size_t len) {
    for (size_t i = 0; i < len; i++) buf[i] = stream_byte(pos + i);
}

static bool stream_matches(const uint8_t *buf, uint64_t pos, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != stream_byte(pos + i)) return false;
    }
    return true;
}

/* Collected by the callbacks. */
typedef struct {
    atomic_int log_lines;
    atomic_int stats_calls;
    atomic_int log_spool_full, log_spool_again, log_spool_over;
} probe_t;

static void probe_stats(void *user, const net_fanout_stats_t *stats) {
    (void)stats;
    atomic_fetch_add(&((probe_t *)user)->stats_calls, 1);
}

static void probe_log(void *user, const char *line) {
    probe_t *probe = (probe_t *)user;
    atomic_fetch_add(&probe->log_lines, 1);
    if (strstr(line, "spool full")) atomic_fetch_add(&probe->log_spool_full, 1);
    if (strstr(line, "spool working again")) atomic_fetch_add(&probe->log_spool_again, 1);
    if (strstr(line, "spool fault over")) atomic_fetch_add(&probe->log_spool_over, 1);
    if (getenv("FANOUT_TEST_VERBOSE")) fprintf(stderr, "    %s\n", line);
}

static net_fanout_config_t base_config(probe_t *probe) {
    net_fanout_config_t config;
    memset(&config, 0, sizeof(config));
    config.name = "RF";
    config.capture_id = 1000;
    config.queue_limit_bytes = 256 * KIB;
    config.on_stats = probe_stats;
    config.on_log = probe_log;
    config.user = probe;
    return config;
}

/* A spool small enough that a few MiB go through several files. */
static net_fanout_config_t spool_config(probe_t *probe) {
    net_fanout_config_t config = base_config(probe);
    config.spool_dir = g_spool_dir;
    config.spool_start_bytes = 128 * KIB;
    config.memory_limit_bytes = 4 * MIB;
    config.spool_segment_bytes = 512 * KIB;
    return config;
}

static net_fanout_stats_t stats_of(net_fanout_t *f) {
    net_fanout_stats_t stats;
    net_fanout_get_stats(f, &stats);
    return stats;
}

/* Push [*pos, *pos + len) in blocks of `block`. The fanout never makes the
 * producer wait; a capture is paced by real time instead. The test stands
 * in for that: PACE_SPOOL lets the spooler keep memory low, PACE_QUEUE lets
 * a reader without the spool stay inside its queue, so the result does not
 * depend on how fast the test machine is. */
enum { PACE_NONE = 0, PACE_SPOOL = 1, PACE_QUEUE = 2 };

static void push_stream(net_fanout_t *f, uint64_t *pos, size_t len, size_t block, int pace) {
    uint8_t *buf = (uint8_t *)malloc(block);
    CHECK(buf);
    while (len > 0) {
        size_t n = len < block ? len : block;
        stream_fill(buf, *pos, n);
        net_fanout_push(f, buf, n);
        *pos += n;
        len -= n;
        for (int spin = 0; pace && spin < 20000; spin++) {
            net_fanout_stats_t now = stats_of(f);
            if (!((pace & PACE_SPOOL) && now.memory_bytes > 1 * MIB) &&
                !((pace & PACE_QUEUE) && now.queue_bytes > 128 * KIB)) break;
            thrd_sleep_ms(1);
        }
    }
    free(buf);
}

/* A reader thread: reads to the end of its stream and checks every byte. */
typedef struct {
    net_fanout_sub_t *sub;
    uint64_t pos;          /* stream position of the next byte expected */
    size_t read_bytes;     /* size of one read */
    int pause_every;       /* sleep 1 ms after this many reads (0: never) */
    atomic_bool go;        /* cleared: hold before the first read */
    atomic_uint_fast64_t received;
    atomic_bool mismatch;
    atomic_bool done;
    net_fanout_drop_t reason;
} reader_t;

static int reader_thread(void *arg) {
    reader_t *r = (reader_t *)arg;
    uint8_t *buf = (uint8_t *)malloc(r->read_bytes);
    CHECK(buf);
    int reads = 0;
    while (!atomic_load(&r->go)) thrd_sleep_ms(1);
    for (;;) {
        ssize_t n = net_fanout_read(r->sub, buf, r->read_bytes, 50);
        if (n < 0) break;
        if (n == 0) continue;
        if (!stream_matches(buf, r->pos, (size_t)n)) atomic_store(&r->mismatch, true);
        r->pos += (uint64_t)n;
        atomic_fetch_add(&r->received, (uint_fast64_t)n);
        if (r->pause_every && ++reads % r->pause_every == 0) thrd_sleep_ms(1);
    }
    r->reason = net_fanout_sub_drop_reason(r->sub);
    free(buf);
    atomic_store(&r->done, true);
    return 0;
}

static void reader_start(reader_t *r, thrd_t *thread, net_fanout_sub_t *sub, uint64_t pos,
                         size_t read_bytes, int pause_every, bool go) {
    memset(r, 0, sizeof(*r));
    r->sub = sub;
    r->pos = pos;
    r->read_bytes = read_bytes;
    r->pause_every = pause_every;
    atomic_store(&r->go, go);
    CHECK(thrd_create(thread, reader_thread, r) == thrd_success);
}

static void wait_done(reader_t *r, thrd_t thread) {
    for (int i = 0; i < 60000 && !atomic_load(&r->done); i++) thrd_sleep_ms(1);
    CHECK(atomic_load(&r->done));
    thrd_join(thread, NULL);
}

/* Memory only: a reader that keeps up gets everything; the capture boundary
 * closes the stream after the last byte. */
static void test_memory_stream(void) {
    probe_t probe = {0};
    net_fanout_config_t config = base_config(&probe);
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && !net_fanout_spool_enabled(f));

    uint64_t pos = 0;
    push_stream(f, &pos, 300 * KIB, 64 * KIB, PACE_NONE);  /* nobody listens: not kept */
    CHECK(stats_of(f).memory_bytes == 0);
    CHECK(net_fanout_write_pos(f) == 300 * KIB);

    net_fanout_sub_info_t info = {0};
    net_fanout_sub_t *sub = net_fanout_subscribe(f, NULL, &info);
    CHECK(sub);
    CHECK(info.capture_id == 1000 && info.stream_offset == 300 * KIB && info.stream_id != 0);

    reader_t reader;
    thrd_t thread;
    reader_start(&reader, &thread, sub, pos, 7919, 0, true);
    push_stream(f, &pos, 8 * MIB, 64 * KIB, PACE_QUEUE);
    net_fanout_end_capture(f, 1001);
    wait_done(&reader, thread);

    CHECK(!atomic_load(&reader.mismatch));
    CHECK(atomic_load(&reader.received) == 8 * MIB);
    CHECK(reader.reason == NET_FANOUT_DROP_NONE);
    net_fanout_stats_t stats = stats_of(f);
    CHECK(stats.stream_drops == 0 && stats.spool_peak_bytes == 0);
    CHECK(stats.ended_capture_id == 1000 && stats.ended_capture_bytes == 300 * KIB + 8 * MIB);
    CHECK(stats.capture_id == 1001 && stats.capture_bytes == 0);
    CHECK(stats.memory_bytes == 0);
    net_fanout_unsubscribe(sub);
    CHECK(atomic_load(&probe.stats_calls) > 0);
    net_fanout_destroy(f);
}

/* No spool: the queue limit cuts a subscriber that does not read, and only
 * that one. The same happens when the spool folder cannot be used. */
static void test_queue_limit(const char *spool_dir) {
    probe_t probe = {0};
    net_fanout_config_t config = base_config(&probe);
    config.spool_dir = spool_dir;
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && !net_fanout_spool_enabled(f));
    if (spool_dir) CHECK(atomic_load(&probe.log_lines) == 1);  /* "disk spool off" */

    net_fanout_sub_options_t wants_spool = { .allow_spool = true };
    net_fanout_sub_t *stuck = net_fanout_subscribe(f, &wants_spool, NULL);
    net_fanout_sub_t *quick = net_fanout_subscribe(f, NULL, NULL);
    CHECK(stuck && quick);

    reader_t reader;
    thrd_t thread;
    reader_start(&reader, &thread, quick, 0, 32 * KIB, 0, true);
    uint64_t pos = 0;
    push_stream(f, &pos, 256 * KIB, 64 * KIB, PACE_NONE);
    CHECK(stats_of(f).stream_drops == 0);  /* at the limit, not over it */
    for (int i = 0; i < 2000 && atomic_load(&reader.received) < 256 * KIB; i++) thrd_sleep_ms(1);
    push_stream(f, &pos, 64 * KIB, 64 * KIB, PACE_NONE);
    net_fanout_stats_t stats = stats_of(f);
    CHECK(stats.stream_drops == 1 && stats.last_drop == NET_FANOUT_DROP_QUEUE_LIMIT);

    uint8_t byte;
    CHECK(net_fanout_read(stuck, &byte, 1, 0) == -1);
    CHECK(net_fanout_sub_drop_reason(stuck) == NET_FANOUT_DROP_QUEUE_LIMIT);

    push_stream(f, &pos, 2 * MIB, 64 * KIB, PACE_QUEUE);
    net_fanout_end_capture(f, 1001);
    wait_done(&reader, thread);
    CHECK(!atomic_load(&reader.mismatch) && atomic_load(&reader.received) == pos);
    CHECK(stats_of(f).stream_drops == 1);

    /* one block larger than the whole queue cannot be delivered */
    net_fanout_sub_t *late = net_fanout_subscribe(f, NULL, NULL);
    CHECK(late);
    uint8_t *big = (uint8_t *)calloc(1, 300 * KIB);
    CHECK(big);
    net_fanout_push(f, big, 300 * KIB);
    free(big);
    CHECK(net_fanout_read(late, &byte, 1, 0) == -1);
    CHECK(net_fanout_sub_drop_reason(late) == NET_FANOUT_DROP_QUEUE_LIMIT);

    net_fanout_unsubscribe(late);
    net_fanout_unsubscribe(stuck);
    net_fanout_unsubscribe(quick);
    CHECK(stats_of(f).memory_bytes == 0);
    net_fanout_destroy(f);
}

/* The reason for the spool: a subscriber far slower than the capture gets
 * every byte, through several spool files, while a second subscriber stays
 * at the live edge in memory. */
static void test_spool_slow_reader(void) {
    probe_t probe = {0};
    net_fanout_config_t config = spool_config(&probe);
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && net_fanout_spool_enabled(f));

    net_fanout_sub_options_t wants_spool = { .allow_spool = true };
    net_fanout_sub_t *slow_sub = net_fanout_subscribe(f, &wants_spool, NULL);
    net_fanout_sub_t *fast_sub = net_fanout_subscribe(f, NULL, NULL);
    CHECK(slow_sub && fast_sub);

    reader_t slow, fast;
    thrd_t slow_thread, fast_thread;
    /* 3001 bytes a read with a pause every 4th: far behind 24 MiB pushed
     * as fast as the spooler takes it */
    reader_start(&slow, &slow_thread, slow_sub, 0, 3001, 4, true);
    reader_start(&fast, &fast_thread, fast_sub, 0, 64 * KIB, 0, true);

    uint64_t pos = 0;
    const size_t total = 24 * MIB;
    push_stream(f, &pos, total, 48 * KIB, PACE_SPOOL | PACE_QUEUE);
    net_fanout_stats_t during = stats_of(f);
    CHECK(during.stream_drops == 0);
    CHECK(during.spool_peak_bytes > 2 * MIB);       /* several 512 KiB files */
    CHECK(during.backlog_bytes > 1 * MIB);          /* the slow one, with the spool */
    CHECK(during.queue_bytes <= 256 * KIB);         /* the fast one, without */
    CHECK(during.memory_bytes <= 4 * MIB);
    CHECK(during.capture_bytes == total);

    net_fanout_end_capture(f, 1001);
    /* the next capture must not reach subscribers of the one that ended */
    uint8_t other[4096];
    memset(other, 0xEE, sizeof(other));
    for (int i = 0; i < 64; i++) net_fanout_push(f, other, sizeof(other));

    wait_done(&fast, fast_thread);
    wait_done(&slow, slow_thread);
    CHECK(!atomic_load(&fast.mismatch) && atomic_load(&fast.received) == total);
    CHECK(!atomic_load(&slow.mismatch) && atomic_load(&slow.received) == total);
    CHECK(slow.reason == NET_FANOUT_DROP_NONE && fast.reason == NET_FANOUT_DROP_NONE);

    net_fanout_stats_t after = stats_of(f);
    CHECK(after.stream_drops == 0 && after.spool_fault == NET_FANOUT_DROP_NONE);
    CHECK(after.spool_bytes == 0 && after.memory_bytes == 0 && after.backlog_bytes == 0);
    CHECK(after.ended_capture_id == 1000 && after.ended_capture_bytes == total);
    CHECK(after.capture_bytes == 64 * sizeof(other));
    net_fanout_unsubscribe(slow_sub);
    net_fanout_unsubscribe(fast_sub);
    net_fanout_destroy(f);
}

/* Two subscribers behind by different amounts, one of them not allowed to
 * spool: it is cut at the queue limit, the other one keeps its stream. Then
 * leaving in the middle of a spooled backlog gives the space back. */
static void test_spool_mixed_and_leave(void) {
    probe_t probe = {0};
    net_fanout_config_t config = spool_config(&probe);
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && net_fanout_spool_enabled(f));

    net_fanout_sub_options_t wants_spool = { .allow_spool = true };
    net_fanout_sub_t *old_client = net_fanout_subscribe(f, NULL, NULL);
    net_fanout_sub_t *new_client = net_fanout_subscribe(f, &wants_spool, NULL);
    CHECK(old_client && new_client);

    uint64_t pos = 0;
    push_stream(f, &pos, 6 * MIB, 32 * KIB, PACE_SPOOL);
    net_fanout_stats_t stats = stats_of(f);
    CHECK(stats.stream_drops == 1 && stats.last_drop == NET_FANOUT_DROP_QUEUE_LIMIT);
    uint8_t byte;
    CHECK(net_fanout_read(old_client, &byte, 1, 0) == -1);
    CHECK(net_fanout_sub_drop_reason(old_client) == NET_FANOUT_DROP_QUEUE_LIMIT);
    CHECK(stats.backlog_bytes == 6 * MIB && stats.queue_bytes == 0);
    CHECK(stats.spool_bytes > 4 * MIB);

    /* the first bytes come back from the first spool file, then a jump of
     * odd sizes across file borders */
    uint8_t *buf = (uint8_t *)malloc(700 * KIB);
    CHECK(buf);
    uint64_t at = 0;
    ssize_t n = net_fanout_read(new_client, buf, 10, 0);
    CHECK(n == 10 && stream_matches(buf, at, 10));
    at += 10;
    while (at < 3 * MIB) {
        n = net_fanout_read(new_client, buf, 700 * KIB, 0);
        CHECK(n > 0 && stream_matches(buf, at, (size_t)n));
        at += (uint64_t)n;
    }
    free(buf);
    CHECK(stats_of(f).spool_bytes < stats.spool_bytes);  /* files it passed are gone */

    net_fanout_unsubscribe(new_client);
    stats = stats_of(f);
    CHECK(stats.spool_bytes == 0 && stats.memory_bytes == 0 && stats.backlog_bytes == 0);
    net_fanout_unsubscribe(old_client);
    net_fanout_destroy(f);
}

/* The spool's own limits: a size cap, and the free space it must leave. The
 * stream is cut with that reason once memory is full as well, and the spool
 * is usable again for the next subscriber. */
static void test_spool_limits(bool floor) {
    probe_t probe = {0};
    net_fanout_config_t config = spool_config(&probe);
    config.memory_limit_bytes = 1 * MIB;
    if (floor) config.spool_keep_free_bytes = UINT64_MAX / 2;  /* no disk has this */
    else config.spool_max_bytes = 2 * MIB;
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && net_fanout_spool_enabled(f));

    net_fanout_sub_options_t wants_spool = { .allow_spool = true };
    net_fanout_sub_t *sub = net_fanout_subscribe(f, &wants_spool, NULL);
    CHECK(sub);
    uint64_t pos = 0;
    uint8_t block[16 * KIB];
    net_fanout_stats_t stats = {0};
    /* as in real time: the spooler gets its turn between blocks */
    for (int i = 0; i < 4000 && stats.stream_drops == 0; i++) {
        stream_fill(block, pos, sizeof(block));
        net_fanout_push(f, block, sizeof(block));
        pos += sizeof(block);
        thrd_sleep_ms(1);
        stats = stats_of(f);
    }
    CHECK(stats.stream_drops == 1 && stats.last_drop == NET_FANOUT_DROP_SPOOL_FULL);
    CHECK(stats.spool_fault == NET_FANOUT_DROP_SPOOL_FULL);
    if (floor) CHECK(stats.spool_peak_bytes == 0);
    else CHECK(stats.spool_peak_bytes > 0 && stats.spool_peak_bytes <= 2 * MIB);
    CHECK(stats.spool_bytes == 0 && stats.memory_bytes == 0);  /* nobody needs it now */
    uint8_t byte;
    CHECK(net_fanout_read(sub, &byte, 1, 0) == -1);
    CHECK(net_fanout_sub_drop_reason(sub) == NET_FANOUT_DROP_SPOOL_FULL);
    net_fanout_unsubscribe(sub);

    if (!floor) {
        /* room again: a reader that follows now gets a complete stream */
        net_fanout_sub_t *next = net_fanout_subscribe(f, &wants_spool, NULL);
        CHECK(next);
        reader_t reader;
        thrd_t thread;
        uint64_t start = pos;
        reader_start(&reader, &thread, next, pos, 5000, 3, true);
        push_stream(f, &pos, 1 * MIB, 16 * KIB, PACE_SPOOL);
        net_fanout_end_capture(f, 1001);
        wait_done(&reader, thread);
        CHECK(!atomic_load(&reader.mismatch) && atomic_load(&reader.received) == pos - start);
        CHECK(reader.reason == NET_FANOUT_DROP_NONE);
        net_fanout_unsubscribe(next);
    }
    net_fanout_destroy(f);
}

/* Wait until the spool reports this fault state. */
static bool wait_spool_fault(net_fanout_t *f, net_fanout_drop_t want, int max_ms) {
    for (int i = 0; i < max_ms; i++) {
        if (stats_of(f).spool_fault == want) return true;
        thrd_sleep_ms(1);
    }
    return false;
}

/* Read exactly len bytes that are there already, and check them. */
static void read_exact(net_fanout_sub_t *sub, uint64_t *at, size_t len) {
    uint8_t *buf = (uint8_t *)malloc(64 * KIB);
    CHECK(buf);
    while (len > 0) {
        ssize_t n = net_fanout_read(sub, buf, len < 64 * KIB ? len : 64 * KIB, 1000);
        CHECK(n > 0 && stream_matches(buf, *at, (size_t)n));
        *at += (uint64_t)n;
        len -= (size_t)n;
    }
    free(buf);
}

/* A spool at its size cap takes one file's worth each time the reader frees
 * a file and is full again at once. That is one fault from the first refusal
 * until the backlog is gone, not one per file: the state must not flap, and
 * it must end when nothing waits for the disk any more, also when the disk
 * never took a byte. */
static void test_spool_fault_state(void) {
    probe_t probe = {0};
    net_fanout_config_t config = spool_config(&probe);
    config.memory_limit_bytes = 64 * MIB;  /* nobody is cut here */
    config.spool_max_bytes = 2 * MIB;      /* four files */
    config.spool_fault_hold_ms = 300;
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && net_fanout_spool_enabled(f));
    net_fanout_sub_options_t wants_spool = { .allow_spool = true };
    net_fanout_sub_t *sub = net_fanout_subscribe(f, &wants_spool, NULL);
    CHECK(sub);

    uint64_t pos = 0, at = 0;
    push_stream(f, &pos, 4 * MIB, 16 * KIB, PACE_NONE);
    CHECK(wait_spool_fault(f, NET_FANOUT_DROP_SPOOL_FULL, 5000));
    CHECK(stats_of(f).spool_bytes == 2 * MIB);

    /* The reader frees a file, more data arrives, the spooler fills the room
     * and is refused again: full all the way through. */
    read_exact(sub, &at, 1);
    for (int cycle = 0; cycle < 3; cycle++) {
        read_exact(sub, &at, 512 * KIB);
        push_stream(f, &pos, 512 * KIB, 16 * KIB, PACE_NONE);
        bool refilled = false;
        for (int i = 0; i < 5000 && !refilled; i++) {
            net_fanout_stats_t now = stats_of(f);
            CHECK(now.spool_fault == NET_FANOUT_DROP_SPOOL_FULL);
            refilled = now.spool_bytes == 2 * MIB && i > 0;
            thrd_sleep_ms(1);
        }
        CHECK(refilled);
        for (int i = 0; i < 50; i++) {
            CHECK(stats_of(f).spool_fault == NET_FANOUT_DROP_SPOOL_FULL);
            thrd_sleep_ms(1);
        }
    }
    CHECK(atomic_load(&probe.log_spool_full) == 1 && atomic_load(&probe.log_spool_again) == 0);
    CHECK(stats_of(f).stream_drops == 0);

    /* The reader catches up: the disk takes the rest, the fault ends once. */
    read_exact(sub, &at, (size_t)(pos - at));
    CHECK(wait_spool_fault(f, NET_FANOUT_DROP_NONE, 5000));
    CHECK(atomic_load(&probe.log_spool_full) == 1 && atomic_load(&probe.log_spool_again) == 1);
    CHECK(atomic_load(&probe.log_spool_over) == 0);
    net_fanout_stats_t after = stats_of(f);
    CHECK(after.stream_drops == 0 && after.backlog_bytes == 0 && after.spool_bytes == 0);
    net_fanout_unsubscribe(sub);
    net_fanout_destroy(f);

    /* A disk that takes nothing at all: the fault still ends when the reader
     * has everything, and a later backlog reports it anew. */
    probe_t probe2 = {0};
    config = spool_config(&probe2);
    config.memory_limit_bytes = 64 * MIB;
    config.spool_keep_free_bytes = UINT64_MAX / 2;  /* no disk has this */
    config.spool_fault_hold_ms = 300;
    f = net_fanout_create(&config);
    CHECK(f && net_fanout_spool_enabled(f));
    sub = net_fanout_subscribe(f, &wants_spool, NULL);
    CHECK(sub);
    pos = 0;
    at = 0;
    for (int round = 1; round <= 2; round++) {
        push_stream(f, &pos, 1 * MIB, 16 * KIB, PACE_NONE);
        CHECK(wait_spool_fault(f, NET_FANOUT_DROP_SPOOL_FULL, 5000));
        read_exact(sub, &at, (size_t)(pos - at));
        CHECK(wait_spool_fault(f, NET_FANOUT_DROP_NONE, 5000));
        CHECK(atomic_load(&probe2.log_spool_full) == round);
        CHECK(atomic_load(&probe2.log_spool_over) == round);
    }
    CHECK(atomic_load(&probe2.log_spool_again) == 0);
    after = stats_of(f);
    CHECK(after.stream_drops == 0 && after.spool_peak_bytes == 0);
    net_fanout_unsubscribe(sub);
    net_fanout_destroy(f);
}

/* Capture boundaries: offsets and totals are exact, a subscriber that joins
 * between captures belongs to the next one and still ends with the boundary
 * it was present for. */
static void test_capture_boundaries(void) {
    probe_t probe = {0};
    net_fanout_config_t config = base_config(&probe);
    config.queue_limit_bytes = 8 * MIB;
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f);

    uint64_t pos = 0;
    push_stream(f, &pos, 100 * KIB, 20 * KIB, PACE_NONE);
    net_fanout_sub_info_t info_a = {0}, info_b = {0}, info_c = {0};
    net_fanout_sub_t *a = net_fanout_subscribe(f, NULL, &info_a);
    CHECK(a && info_a.capture_id == 1000 && info_a.stream_offset == 100 * KIB);
    push_stream(f, &pos, 60 * KIB, 20 * KIB, PACE_NONE);
    net_fanout_sub_t *b = net_fanout_subscribe(f, NULL, &info_b);
    CHECK(b && info_b.stream_offset == 160 * KIB && info_b.stream_id != info_a.stream_id);
    push_stream(f, &pos, 40 * KIB, 20 * KIB, PACE_NONE);
    net_fanout_end_capture(f, 2000);

    net_fanout_stats_t stats = stats_of(f);
    CHECK(stats.ended_capture_id == 1000 && stats.ended_capture_bytes == 200 * KIB);
    CHECK(stats.capture_id == 2000 && stats.capture_bytes == 0);

    /* joined while idle: the next capture from its first byte */
    net_fanout_sub_t *c = net_fanout_subscribe(f, NULL, &info_c);
    CHECK(c && info_c.capture_id == 2000 && info_c.stream_offset == 0);
    uint64_t second_start = pos;
    push_stream(f, &pos, 30 * KIB, 10 * KIB, PACE_NONE);

    uint8_t *buf = (uint8_t *)malloc(1 * MIB);
    CHECK(buf);
    /* a: exactly what the first capture had left for it, then the end */
    CHECK(net_fanout_read(a, buf, 1 * MIB, 0) == (ssize_t)(100 * KIB));
    CHECK(stream_matches(buf, 100 * KIB, 100 * KIB));
    CHECK(net_fanout_read(a, buf, 1 * MIB, 0) == -1);
    CHECK(net_fanout_sub_drop_reason(a) == NET_FANOUT_DROP_NONE);
    CHECK(net_fanout_read(b, buf, 1 * MIB, 0) == (ssize_t)(40 * KIB));
    CHECK(stream_matches(buf, 160 * KIB, 40 * KIB));
    CHECK(net_fanout_read(b, buf, 1 * MIB, 0) == -1);
    /* c: the second capture so far, and a timeout while it runs */
    CHECK(net_fanout_read(c, buf, 1 * MIB, 0) == (ssize_t)(30 * KIB));
    CHECK(stream_matches(buf, second_start, 30 * KIB));
    CHECK(net_fanout_read(c, buf, 1 * MIB, 20) == 0);
    net_fanout_end_capture(f, 3000);
    CHECK(net_fanout_read(c, buf, 1 * MIB, 20) == -1);
    stats = stats_of(f);
    CHECK(stats.ended_capture_id == 2000 && stats.ended_capture_bytes == 30 * KIB);
    free(buf);

    net_fanout_unsubscribe(a);
    net_fanout_unsubscribe(b);
    net_fanout_unsubscribe(c);
    CHECK(stats_of(f).subscribers == 0);
    net_fanout_destroy(f);
}

/* Pacing: the audio stream goes out only as far as the RF stream of the
 * same client has been read, so both arrive equally late. */
static void test_pacing(bool spool) {
    probe_t probe = {0};
    net_fanout_config_t rf_config = spool ? spool_config(&probe) : base_config(&probe);
    net_fanout_config_t audio_config = rf_config;
    audio_config.name = "Audio";
    if (!spool) {
        rf_config.queue_limit_bytes = 16 * MIB;
        audio_config.queue_limit_bytes = 16 * MIB;
    } else {
        audio_config.spool_start_bytes = 8 * KIB;
        audio_config.spool_segment_bytes = 32 * KIB;
    }
    net_fanout_t *rf = net_fanout_create(&rf_config);
    net_fanout_t *audio = net_fanout_create(&audio_config);
    CHECK(rf && audio);

    net_fanout_sub_options_t rf_options = { .allow_spool = true };
    net_fanout_sub_info_t rf_info = {0};
    net_fanout_sub_t *rf_sub = net_fanout_subscribe(rf, &rf_options, &rf_info);
    CHECK(rf_sub);
    CHECK(net_fanout_pace_acquire(rf, rf_info.stream_id + 12345) == NULL);
    net_fanout_pace_t *pace = net_fanout_pace_acquire(rf, rf_info.stream_id);
    CHECK(pace);
    net_fanout_sub_options_t audio_options = { .allow_spool = true, .pace = pace };
    net_fanout_sub_t *audio_sub = net_fanout_subscribe(audio, &audio_options, NULL);
    CHECK(audio_sub);
    net_fanout_pace_release(pace);  /* the subscription holds its own */

    /* 200 frames: 16 KiB of RF and 160 bytes of audio each, stamped the way
     * the capture callback does it (RF first, audio with the RF position) */
    enum { FRAMES = 200, RF_FRAME = 16 * 1024, AUDIO_FRAME = 160 };
    uint8_t rf_block[RF_FRAME], audio_block[AUDIO_FRAME];
    for (int i = 0; i < FRAMES; i++) {
        stream_fill(rf_block, (uint64_t)i * RF_FRAME, RF_FRAME);
        net_fanout_push(rf, rf_block, RF_FRAME);
        stream_fill(audio_block, (uint64_t)i * AUDIO_FRAME, AUDIO_FRAME);
        net_fanout_push_stamped(audio, audio_block, AUDIO_FRAME, net_fanout_write_pos(rf));
        if (spool) thrd_sleep_ms(1);
    }
    if (spool) {
        for (int i = 0; i < 2000 && stats_of(audio).spool_bytes == 0; i++) thrd_sleep_ms(1);
        CHECK(stats_of(audio).spool_bytes > 0 && stats_of(rf).spool_bytes > 0);
    }

    uint8_t *buf = (uint8_t *)malloc(1 * MIB);
    CHECK(buf);
    /* no RF read yet: no audio */
    CHECK(net_fanout_read(audio_sub, buf, 1 * MIB, 30) == 0);

    uint64_t rf_at = 0, audio_at = 0;
    /* half a frame of RF: still nothing, the first frame is not through */
    CHECK(net_fanout_read(rf_sub, buf, RF_FRAME / 2, 0) == RF_FRAME / 2);
    rf_at += RF_FRAME / 2;
    CHECK(net_fanout_read(audio_sub, buf, 1 * MIB, 30) == 0);

    /* RF in odd steps; after each, the audio that may go is exactly that of
     * the RF frames read completely */
    while (rf_at < (uint64_t)FRAMES * RF_FRAME) {
        ssize_t n = net_fanout_read(rf_sub, buf, 40000, 0);
        CHECK(n > 0 && stream_matches(buf, rf_at, (size_t)n));
        rf_at += (uint64_t)n;
        uint64_t allowed = rf_at / RF_FRAME * AUDIO_FRAME;
        while (audio_at < allowed) {
            n = net_fanout_read(audio_sub, buf, 1 * MIB, 100);
            CHECK(n > 0 && stream_matches(buf, audio_at, (size_t)n));
            audio_at += (uint64_t)n;
            CHECK(audio_at <= allowed);
        }
        if (audio_at < (uint64_t)FRAMES * AUDIO_FRAME)
            CHECK(net_fanout_read(audio_sub, buf, 1 * MIB, 0) == 0);
    }
    CHECK(audio_at == (uint64_t)FRAMES * AUDIO_FRAME);

    /* the capture ends: both streams end, in step */
    net_fanout_end_capture(rf, 1001);
    net_fanout_end_capture(audio, 1001);
    CHECK(net_fanout_read(rf_sub, buf, 1 * MIB, 0) == -1);
    CHECK(net_fanout_read(audio_sub, buf, 1 * MIB, 50) == -1);
    net_fanout_unsubscribe(audio_sub);
    net_fanout_unsubscribe(rf_sub);

    /* an RF stream that goes away takes its audio stream with it, after the
     * audio it had released */
    rf_sub = net_fanout_subscribe(rf, &rf_options, &rf_info);
    CHECK(rf_sub && rf_info.capture_id == 1001);
    pace = net_fanout_pace_acquire(rf, rf_info.stream_id);
    CHECK(pace);
    audio_options.pace = pace;
    audio_sub = net_fanout_subscribe(audio, &audio_options, NULL);
    CHECK(audio_sub);
    net_fanout_pace_release(pace);
    uint64_t rf_base = net_fanout_write_pos(rf), audio_base = net_fanout_write_pos(audio);
    for (int i = 0; i < 4; i++) {
        stream_fill(rf_block, rf_base + (uint64_t)i * RF_FRAME, RF_FRAME);
        net_fanout_push(rf, rf_block, RF_FRAME);
        stream_fill(audio_block, audio_base + (uint64_t)i * AUDIO_FRAME, AUDIO_FRAME);
        net_fanout_push_stamped(audio, audio_block, AUDIO_FRAME, net_fanout_write_pos(rf));
    }
    CHECK(net_fanout_read(rf_sub, buf, 2 * RF_FRAME, 0) == 2 * RF_FRAME);
    net_fanout_unsubscribe(rf_sub);
    CHECK(net_fanout_read(audio_sub, buf, 1 * MIB, 50) == 2 * AUDIO_FRAME);
    CHECK(stream_matches(buf, audio_base, 2 * AUDIO_FRAME));
    CHECK(net_fanout_read(audio_sub, buf, 1 * MIB, 50) == -1);
    CHECK(net_fanout_sub_drop_reason(audio_sub) == NET_FANOUT_DROP_NONE);
    net_fanout_unsubscribe(audio_sub);
    free(buf);

    CHECK(stats_of(rf).stream_drops == 0 && stats_of(audio).stream_drops == 0);
    CHECK(stats_of(audio).memory_bytes == 0 && stats_of(audio).spool_bytes == 0);
    net_fanout_destroy(audio);
    net_fanout_destroy(rf);
}

/* A paced subscriber read block by block: every piece comes with the stamp
 * of the block it belongs to and never runs into the next block, in memory
 * and from the spool; pace_lead releases blocks that far ahead of the pacing
 * stream, and no further. */
static void test_read_block(bool spool) {
    probe_t probe = {0};
    net_fanout_config_t rf_config = spool ? spool_config(&probe) : base_config(&probe);
    net_fanout_config_t audio_config = rf_config;
    audio_config.name = "Audio";
    if (!spool) {
        rf_config.queue_limit_bytes = 16 * MIB;
        audio_config.queue_limit_bytes = 16 * MIB;
    } else {
        audio_config.spool_start_bytes = 4 * KIB;
        audio_config.spool_segment_bytes = 16 * KIB;
    }
    net_fanout_t *rf = net_fanout_create(&rf_config);
    net_fanout_t *audio = net_fanout_create(&audio_config);
    CHECK(rf && audio);

    enum { FRAMES = 300, RF_FRAME = 16 * 1024, LEAD_FRAMES = 3, PRIOR_FRAMES = 5 };
    const uint64_t lead = (uint64_t)LEAD_FRAMES * RF_FRAME;
    uint8_t rf_block[RF_FRAME], audio_block[512];
    /* an earlier capture, so that positions in the capture and in the
     * fanout differ */
    for (int i = 0; i < PRIOR_FRAMES; i++) {
        stream_fill(rf_block, (uint64_t)i * RF_FRAME, RF_FRAME);
        net_fanout_push(rf, rf_block, RF_FRAME);
    }
    net_fanout_end_capture(rf, 1001);
    net_fanout_end_capture(audio, 1001);
    const uint64_t rf_base = (uint64_t)PRIOR_FRAMES * RF_FRAME;
    CHECK(net_fanout_write_pos(rf) == rf_base);

    net_fanout_sub_options_t rf_options = { .allow_spool = true };
    net_fanout_sub_info_t rf_info = {0};
    net_fanout_sub_t *rf_sub = net_fanout_subscribe(rf, &rf_options, &rf_info);
    CHECK(rf_sub && rf_info.capture_id == 1001 && rf_info.stream_offset == 0);
    net_fanout_pace_t *pace = net_fanout_pace_acquire(rf, rf_info.stream_id);
    CHECK(pace && net_fanout_pace_base(pace) == rf_base);
    CHECK(net_fanout_pace_base(NULL) == 0);
    net_fanout_sub_options_t audio_options = { .allow_spool = true, .pace = pace,
                                               .pace_lead = lead };
    net_fanout_sub_t *audio_sub = net_fanout_subscribe(audio, &audio_options, NULL);
    CHECK(audio_sub);
    net_fanout_pace_release(pace);

    /* RF first, then the audio stamped with the RF position, as the capture
     * callback does it; audio blocks of changing sizes */
    static uint64_t audio_end[FRAMES], stamp_of[FRAMES];
    uint64_t audio_pos = 0;
    for (int i = 0; i < FRAMES; i++) {
        stream_fill(rf_block, rf_base + (uint64_t)i * RF_FRAME, RF_FRAME);
        net_fanout_push(rf, rf_block, RF_FRAME);
        size_t len = 60 + (size_t)(i % 7) * 37;
        stream_fill(audio_block, audio_pos, len);
        stamp_of[i] = net_fanout_write_pos(rf);
        CHECK(stamp_of[i] == rf_base + (uint64_t)(i + 1) * RF_FRAME);
        net_fanout_push_stamped(audio, audio_block, len, stamp_of[i]);
        audio_pos += len;
        audio_end[i] = audio_pos;
        if (spool) thrd_sleep_ms(1);
    }
    if (spool) {
        for (int i = 0; i < 2000 && stats_of(audio).spool_bytes == 0; i++) thrd_sleep_ms(1);
        CHECK(stats_of(audio).spool_bytes > 0);
    }

    uint8_t *buf = (uint8_t *)malloc(1 * MIB);
    CHECK(buf);
    uint64_t rf_at = rf_base, audio_at = 0, stamp = 12345;
    int block = 0, pieces = 0;
    bool small = false;
    for (;;) {
        /* the blocks that may go: stamped up to the RF read so far + lead */
        int allowed = 0;
        while (allowed < FRAMES && stamp_of[allowed] <= rf_at + lead) allowed++;
        CHECK(rf_at != rf_base || allowed == LEAD_FRAMES);  /* before any RF is read */
        while (block < allowed) {
            /* now with room for everything, now with less than a block */
            size_t cap = small ? 50 : 1 * MIB;
            small = !small;
            ssize_t n = net_fanout_read_block(audio_sub, buf, cap, 100, &stamp);
            CHECK(n > 0 && stream_matches(buf, audio_at, (size_t)n));
            CHECK(stamp == stamp_of[block]);
            CHECK(audio_at + (uint64_t)n <= audio_end[block]);
            if (cap >= 512) CHECK(audio_at + (uint64_t)n == audio_end[block]);
            audio_at += (uint64_t)n;
            pieces++;
            if (audio_at == audio_end[block]) block++;
        }
        if (block == FRAMES) break;
        /* nothing beyond that, and a call without data leaves no stamp */
        CHECK(net_fanout_read_block(audio_sub, buf, 1 * MIB, 0, &stamp) == 0 && stamp == 0);
        ssize_t n = net_fanout_read(rf_sub, buf, 23000, 0);
        CHECK(n > 0 && stream_matches(buf, rf_at, (size_t)n));
        rf_at += (uint64_t)n;
    }
    CHECK(audio_at == audio_pos && pieces > FRAMES);
    /* the audio was through LEAD_FRAMES of RF early */
    CHECK(rf_at <= rf_base + (uint64_t)(FRAMES - LEAD_FRAMES + 2) * RF_FRAME);

    net_fanout_end_capture(rf, 1002);
    net_fanout_end_capture(audio, 1002);
    while (net_fanout_read(rf_sub, buf, 1 * MIB, 0) > 0) {}
    CHECK(net_fanout_read(rf_sub, buf, 1 * MIB, 0) == -1);
    CHECK(net_fanout_read_block(audio_sub, buf, 1 * MIB, 50, &stamp) == -1 && stamp == 0);
    net_fanout_unsubscribe(audio_sub);
    net_fanout_unsubscribe(rf_sub);
    free(buf);

    CHECK(stats_of(rf).stream_drops == 0 && stats_of(audio).stream_drops == 0);
    CHECK(stats_of(audio).memory_bytes == 0 && stats_of(audio).spool_bytes == 0);
    net_fanout_destroy(audio);
    net_fanout_destroy(rf);
}

/* Shutdown wakes a reader that waits, and nothing is taken afterwards. */
static void test_shutdown(void) {
    probe_t probe = {0};
    net_fanout_config_t config = spool_config(&probe);
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f);
    net_fanout_sub_t *sub = net_fanout_subscribe(f, NULL, NULL);
    CHECK(sub);
    reader_t reader;
    thrd_t thread;
    reader_start(&reader, &thread, sub, 0, 4096, 0, true);
    thrd_sleep_ms(20);
    net_fanout_shutdown(f);
    wait_done(&reader, thread);
    CHECK(atomic_load(&reader.received) == 0);
    uint8_t block[512] = {0};
    net_fanout_push(f, block, sizeof(block));
    CHECK(net_fanout_write_pos(f) == 0);
    CHECK(net_fanout_subscribe(f, NULL, NULL) == NULL);
    net_fanout_unsubscribe(sub);
    net_fanout_destroy(f);
}

/* Several readers of different speeds against one producer, joining and
 * leaving, for the sanitizers. */
static void test_stress(void) {
    probe_t probe = {0};
    net_fanout_config_t config = spool_config(&probe);
    net_fanout_t *f = net_fanout_create(&config);
    CHECK(f && net_fanout_spool_enabled(f));
    enum { READERS = 4 };
    static const size_t read_sizes[READERS] = { 1, 977, 65536, 300000 };
    static const int pauses[READERS] = { 0, 16, 0, 1 };
    net_fanout_sub_options_t wants_spool = { .allow_spool = true };
    net_fanout_sub_t *subs[READERS];
    reader_t readers[READERS];
    thrd_t threads[READERS];
    uint64_t starts[READERS];
    uint64_t pos = 0;
    for (int i = 0; i < READERS; i++) {
        starts[i] = pos;
        subs[i] = net_fanout_subscribe(f, &wants_spool, NULL);
        CHECK(subs[i]);
        /* the one-byte reader would take minutes for MiBs: it reads a
         * while and leaves in the middle of its backlog */
        reader_start(&readers[i], &threads[i], subs[i], pos, read_sizes[i], pauses[i], true);
        push_stream(f, &pos, 3 * MIB + 12345, 20000 + (size_t)i * 7777, PACE_SPOOL);
    }
    for (int i = 0; i < 300 && atomic_load(&readers[0].received) < 100000; i++) thrd_sleep_ms(1);
    net_fanout_end_capture(f, 1001);
    for (int i = 1; i < READERS; i++) {
        wait_done(&readers[i], threads[i]);
        CHECK(!atomic_load(&readers[i].mismatch));
        CHECK(atomic_load(&readers[i].received) == pos - starts[i]);
    }
    /* cut the slowest loose: its read returns once shutdown is signalled */
    CHECK(!atomic_load(&readers[0].mismatch));
    net_fanout_shutdown(f);
    wait_done(&readers[0], threads[0]);
    CHECK(atomic_load(&readers[0].received) > 0);
    for (int i = 0; i < READERS; i++) net_fanout_unsubscribe(subs[i]);
    CHECK(stats_of(f).stream_drops == 0);
    net_fanout_destroy(f);
}

int main(int argc, char **argv) {
    /* The spool folder: argv[1], or the working directory. Its files have
     * no names, so nothing is left behind whatever the result. */
    g_spool_dir = argc > 1 ? argv[1] : ".";
    CHECK(net_fanout_create(NULL) == NULL);
    net_fanout_config_t empty;
    memset(&empty, 0, sizeof(empty));
    CHECK(net_fanout_create(&empty) == NULL);

    test_memory_stream();
    test_queue_limit(NULL);
    test_queue_limit("/nonexistent/misrc-net-spool");
    test_spool_slow_reader();
    test_spool_mixed_and_leave();
    test_spool_limits(false);
    test_spool_limits(true);
    test_spool_fault_state();
    test_capture_boundaries();
    test_pacing(false);
    test_pacing(true);
    test_read_block(false);
    test_read_block(true);
    test_shutdown();
    test_stress();
    printf("gui_net_fanout: ok\n");
    return 0;
}
