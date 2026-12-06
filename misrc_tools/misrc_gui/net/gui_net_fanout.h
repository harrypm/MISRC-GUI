/*
 * MISRC GUI - broadcast fanout for the legacy /rf and /baseband streams.
 *
 * One producer (the capture callback) pushes blocks; every subscriber (one
 * HTTP stream) reads the same bytes at its own pace. Positions are absolute
 * byte counts, so the data a subscriber still needs can sit in memory or,
 * for a subscriber that asked for it, in spool files on disk: a link slower
 * than the capture then delivers the whole stream late instead of losing it.
 *
 * No GUI types here: the module is unit tested on its own
 * (test/gui_net_fanout_test.c).
 */
#ifndef GUI_NET_FANOUT_H
#define GUI_NET_FANOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct net_fanout net_fanout_t;
typedef struct net_fanout_sub net_fanout_sub_t;
typedef struct net_fanout_pace net_fanout_pace_t;

/* Why a subscriber's stream was cut. NONE: it ended at a capture boundary,
 * or the fanout shut down. */
typedef enum {
    NET_FANOUT_DROP_NONE = 0,
    NET_FANOUT_DROP_QUEUE_LIMIT,  /* behind by more than the memory queue, no spool for it */
    NET_FANOUT_DROP_SPOOL_SLOW,   /* memory filled faster than the spool disk took it */
    NET_FANOUT_DROP_SPOOL_FULL,   /* size cap or free-space floor of the spool reached */
    NET_FANOUT_DROP_SPOOL_ERROR,  /* a spool file could not be created, written or read */
    NET_FANOUT_DROP_MEMORY        /* a block could not be allocated */
} net_fanout_drop_t;

typedef struct {
    int subscribers;
    uint64_t queue_bytes;          /* largest backlog of a subscriber without the spool */
    uint64_t backlog_bytes;        /* largest backlog of a subscriber with the spool */
    uint64_t memory_bytes;         /* blocks held in memory */
    uint64_t spool_bytes;          /* bytes held in spool files */
    uint64_t spool_peak_bytes;
    uint64_t stream_drops;         /* subscribers cut since the fanout was created */
    net_fanout_drop_t last_drop;   /* reason of the latest cut */
    net_fanout_drop_t spool_fault; /* why the disk is not taking the backlog; NONE while it does or is not needed */
    /* Byte counts of the running capture and of the one that ended last. A
     * client compares them with what it received to know that a stream which
     * closed was complete. */
    uint64_t capture_id;
    uint64_t capture_bytes;
    uint64_t ended_capture_id;
    uint64_t ended_capture_bytes;
} net_fanout_stats_t;

/* Called with the fanout locked, from any thread that changed the numbers:
 * store them and return; never call back into the fanout. */
typedef void (*net_fanout_stats_fn)(void *user, const net_fanout_stats_t *stats);
/* One finished line without a newline: drops and spool faults. */
typedef void (*net_fanout_log_fn)(void *user, const char *line);

typedef struct {
    const char *name;               /* "RF" or "Audio", used in log lines */
    uint64_t capture_id;            /* id of the first capture, not 0 */
    /* Backlog a subscriber without the spool may reach before it is cut. A
     * single block larger than this cannot be delivered at all. */
    size_t queue_limit_bytes;

    /* Disk spool. NULL or "" turns it off: every subscriber then gets the
     * queue limit, as before the spool existed. The folder must exist. */
    const char *spool_dir;
    size_t spool_start_bytes;       /* memory backlog that starts the move to disk; 0: queue limit / 2 */
    size_t memory_limit_bytes;      /* memory ceiling while spooling; 0: 4 x queue limit (2 x on 32-bit) */
    size_t spool_segment_bytes;     /* size of one spool file; 0: 256 MiB */
    uint64_t spool_max_bytes;       /* 0: no cap of its own */
    uint64_t spool_keep_free_bytes; /* stop before the disk's free space falls below this */
    /* A spool fault stays reported until nothing waits for the disk and it
     * has not refused anything for this long; 0: 5 s. */
    uint32_t spool_fault_hold_ms;

    net_fanout_stats_fn on_stats;   /* optional */
    net_fanout_log_fn on_log;       /* optional; stderr when NULL */
    void *user;
} net_fanout_config_t;

typedef struct {
    /* The subscriber takes a late stream: its backlog may go to the spool
     * and is limited by disk space only. */
    bool allow_spool;
    /* Deliver a block only after the subscriber behind this handle (of
     * another fanout) has read up to the block's stamp. The subscription
     * keeps its own reference. */
    net_fanout_pace_t *pace;
    /* With pace: deliver a block this far (in stamp units) ahead of that
     * read position already. For a receiver that is told every block's stamp
     * (net_fanout_read_block) and holds the block back itself, exactly. */
    uint64_t pace_lead;
} net_fanout_sub_options_t;

typedef struct {
    uint64_t capture_id;     /* capture this subscription belongs to */
    uint64_t stream_offset;  /* bytes of that capture that came before it */
    uint64_t stream_id;      /* for net_fanout_pace_acquire, never 0 */
} net_fanout_sub_info_t;

/* NULL when the configuration is unusable or memory is short. A spool folder
 * that cannot be used does not fail the call: the spool is then off, with a
 * log line. */
net_fanout_t *net_fanout_create(const net_fanout_config_t *config);
/* Wake every reader and make it fail; pushes become no-ops. */
void net_fanout_shutdown(net_fanout_t *f);
/* Every subscriber must have unsubscribed. Removes the spool files. */
void net_fanout_destroy(net_fanout_t *f);
bool net_fanout_spool_enabled(const net_fanout_t *f);

/* Producer side; never waits for a reader or for the disk. */
void net_fanout_push(net_fanout_t *f, const void *data, size_t len);
/* The same, for a fanout whose subscribers are paced by another stream:
 * stamp is that stream's net_fanout_write_pos() when this block was made. */
void net_fanout_push_stamped(net_fanout_t *f, const void *data, size_t len, uint64_t stamp);
/* Total bytes pushed, whether or not anybody subscribed. Lock-free. */
uint64_t net_fanout_write_pos(net_fanout_t *f);
/* Subscribers keep reading up to this point and then end; later pushes
 * belong to next_capture_id. */
void net_fanout_end_capture(net_fanout_t *f, uint64_t next_capture_id);

/* A new subscriber gets data pushed from now on. NULL after shutdown. */
net_fanout_sub_t *net_fanout_subscribe(net_fanout_t *f, const net_fanout_sub_options_t *options,
                                       net_fanout_sub_info_t *info);
void net_fanout_unsubscribe(net_fanout_sub_t *s);
/* Bytes copied; 0 when nothing came within timeout_ms; -1 when the stream is
 * over (capture ended and drained, subscriber cut, or shutdown). */
ssize_t net_fanout_read(net_fanout_sub_t *s, void *dst, size_t cap, int timeout_ms);
/* The same for a paced subscriber, one pushed block at a time: the bytes
 * returned never span two blocks, and *stamp is the stamp their block was
 * pushed with. A block larger than cap comes in several calls. */
ssize_t net_fanout_read_block(net_fanout_sub_t *s, void *dst, size_t cap, int timeout_ms,
                              uint64_t *stamp);
/* After net_fanout_read() or net_fanout_read_block() returned -1. */
net_fanout_drop_t net_fanout_sub_drop_reason(net_fanout_sub_t *s);

/* Handle on the read position of the subscriber with this stream id, for
 * pacing a subscriber of another fanout. NULL when there is no such
 * subscriber any more. */
net_fanout_pace_t *net_fanout_pace_acquire(net_fanout_t *f, uint64_t stream_id);
void net_fanout_pace_release(net_fanout_pace_t *pace);
/* net_fanout_write_pos() of that subscriber's fanout when its capture began:
 * a stamp taken from net_fanout_write_pos() minus this is a byte position
 * within the capture, as the subscriber's stream_offset is. */
uint64_t net_fanout_pace_base(const net_fanout_pace_t *pace);

void net_fanout_get_stats(net_fanout_t *f, net_fanout_stats_t *out);
const char *net_fanout_drop_text(net_fanout_drop_t reason);

#endif /* GUI_NET_FANOUT_H */
