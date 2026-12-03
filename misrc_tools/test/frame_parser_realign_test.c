/*
 * Frame parser: RF sample alignment across frames the capture device tore.
 *
 * Under USB back-pressure the MS2130 hands over a frame whose top lines come
 * from frame N and whose bottom lines come from a later frame. Such a frame
 * shows only a few CRC / idle errors, so the parser tolerates it, but its RF
 * payload can hold an odd number of 16-bit words. Committed unchanged, every
 * later 32-bit A/B sample is built from the wrong word pair (one channel
 * reads full-scale noise, the other sits near +94 %) until the next tear.
 *
 * The generator mirrors the MISRC stream: frames start on a sample boundary
 * and carry whole samples, lines carry any number of words.
 */

#include "frame_parser.h"
#include <hsdaoh_crc.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s failed\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

enum {
    WIDTH = 64,                 /* words per line */
    HEIGHT = 48,                /* lines per frame */
    TRAILER = 3,                /* stream id, CRC, payload length */
    MAX_PAYLOAD = WIDTH - TRAILER,
    LINE_BYTES = WIDTH * 2,
    FRAME_BYTES = LINE_BYTES * HEIGHT,
    SYNC_FRAMES = 8,            /* clean frames fed before the scenario */
    TAIL_FRAMES = 6             /* clean frames fed after it */
};

/* Device side: one continuous word stream, CRC chain and idle counter. */
typedef struct {
    uint32_t sample;            /* next sample index */
    bool second_half;           /* next word is the high half of `sample` */
    uint16_t idle;              /* last idle counter value sent */
    uint16_t crc_history[2];    /* CRC of the last two lines */
    uint16_t framecounter;
    uint32_t rng;
    enum crc_config crc_config;
} device_t;

static uint32_t sample_word(uint32_t n)
{
    /* A = n, B = ~n, aux = 0: a decoded sample is valid iff A + B == 0xFFF. */
    return (n & 0xFFFu) | ((~n & 0xFFFu) << 20);
}

static bool sample_valid(uint32_t word)
{
    return ((word & 0xFFFu) + (word >> 20)) == 0xFFFu && ((word >> 12) & 0xFFu) == 0;
}

static uint32_t device_random(device_t *dev)
{
    dev->rng = dev->rng * 1664525u + 1013904223u;
    return dev->rng >> 8;
}

static void put_word(uint8_t *line, unsigned index, uint16_t value)
{
    line[index * 2] = (uint8_t)(value & 0xFF);
    line[index * 2 + 1] = (uint8_t)(value >> 8);
}

/* Emit one frame. rf_words[line] receives each line's RF payload length
 * (0 for audio lines). */
static void device_emit_frame(device_t *dev, uint8_t *frame, metadata_t *meta,
                              unsigned rf_words[HEIGHT])
{
    unsigned lengths[HEIGHT];
    bool audio[HEIGHT];
    unsigned total = 0;
    int last_rf = -1;

    for (int line = 0; line < HEIGHT; line++) {
        audio[line] = (line % 11 == 5);
        lengths[line] = audio[line] ? 12 : 20 + device_random(dev) % (MAX_PAYLOAD - 20);
        if (!audio[line]) {
            total += lengths[line];
            last_rf = line;
        }
    }
    /* A frame carries whole samples. */
    if (total % 2 != 0) lengths[last_rf]--;

    for (int line = 0; line < HEIGHT; line++) {
        uint8_t *dat = frame + (size_t)line * LINE_BYTES;
        unsigned index = 0;
        for (; index < lengths[line]; index++) {
            if (audio[line]) {
                put_word(dat, index, (uint16_t)(0xA000u + index));
                continue;
            }
            uint32_t word = sample_word(dev->sample);
            put_word(dat, index, dev->second_half ? (uint16_t)(word >> 16) : (uint16_t)word);
            if (dev->second_half) dev->sample++;
            dev->second_half = !dev->second_half;
        }
        for (; index < WIDTH - TRAILER; index++) put_word(dat, index, ++dev->idle);
        put_word(dat, WIDTH - 3, audio[line] ? 1 : 0);
        put_word(dat, WIDTH - 2, dev->crc_config == CRC16_1_LINE ? dev->crc_history[0]
                                                                 : dev->crc_history[1]);
        put_word(dat, WIDTH - 1, (uint16_t)lengths[line]);
        dev->crc_history[1] = dev->crc_history[0];
        dev->crc_history[0] = crc16_ccitt(dat, LINE_BYTES);
        rf_words[line] = audio[line] ? 0 : lengths[line];
    }

    memset(meta, 0, sizeof(*meta));
    meta->magic = HSDAOH_MAGIC;
    meta->framecounter = dev->framecounter++;
    meta->crc_config = (uint8_t)dev->crc_config;
    meta->flags = FLAG_STREAM_ID_PRESENT;
}

/* Host side: what the capture callback commits to the RF ringbuffer, with
 * the repair and (for comparison) without it. */
typedef struct {
    frame_parser_state_t parser;
    uint8_t *fixed;
    uint8_t *legacy;
    size_t fixed_bytes;
    size_t legacy_bytes;
    size_t frame_start[SYNC_FRAMES + TAIL_FRAMES + 8];
    unsigned frames;
    unsigned repairs;
    frame_process_result_t last;
} host_t;

static bool keep_all(void *ctx, int stream_id, const uint8_t *data, size_t len)
{
    (void)ctx; (void)stream_id; (void)data; (void)len;
    return true;
}

static void host_receive(host_t *host, uint8_t *frame, const metadata_t *meta)
{
    frame_process_result_t result = frame_process(&host->parser, frame, WIDTH, HEIGHT, meta, 4);
    host->last = result;
    if (result.sync_result == FRAME_SYNC_LOST || result.sync_result == FRAME_SYNC_DUPLICATE) return;
    if (result.report_errors || !result.valid || result.stream0_bytes == 0) return;

    uint8_t audio[FRAME_BYTES];
    uint8_t *out = host->fixed + host->fixed_bytes;
    frame_copy_payloads_cb(frame, WIDTH, HEIGHT, meta, out, audio, keep_all, NULL);
    memcpy(host->legacy + host->legacy_bytes, out, result.stream0_bytes);
    host->legacy_bytes += result.stream0_bytes;

    size_t committed = frame_realign_stream0_samples(out, &result);
    if (committed != result.stream0_bytes) host->repairs++;
    host->frame_start[host->frames++] = host->fixed_bytes;
    host->fixed_bytes += committed;
}

static size_t count_bad_samples(const uint8_t *stream, size_t begin, size_t end)
{
    size_t bad = 0;
    for (size_t at = begin; at + 4 <= end; at += 4) {
        uint32_t word = (uint32_t)stream[at] | ((uint32_t)stream[at + 1] << 8) |
                        ((uint32_t)stream[at + 2] << 16) | ((uint32_t)stream[at + 3] << 24);
        if (!sample_valid(word)) bad++;
    }
    return bad;
}

typedef enum {
    SCENARIO_CLEAN,             /* no damage at all */
    SCENARIO_TEAR,              /* frame N top + frame N+1 bottom, N+1 itself lost */
    SCENARIO_TEAR_MID_LINE,     /* as above, the splice falls inside a line */
    SCENARIO_BIT_ERROR,         /* one payload bit flipped, word count intact */
    SCENARIO_GAP,               /* one whole frame lost, nothing torn */
    SCENARIO_GAP_THEN_TEAR      /* torn frame arrives while validation re-primes */
} scenario_t;

typedef struct {
    size_t fixed_bad;           /* invalid samples with the repair */
    size_t fixed_bad_after;     /* ... in the frames after the damaged one */
    size_t legacy_bad_after;    /* ... without the repair */
    unsigned repairs;
    bool frames_aligned;        /* every committed frame starts on a sample */
    bool damage_flagged;
    bool damage_located;
} outcome_t;

/* Lines before `tear` come from frame A, the rest from frame B. Returns the
 * tear line whose prefix / suffix RF word counts have the wanted parities. */
static int find_tear_line(const unsigned a_words[HEIGHT], const unsigned b_words[HEIGHT],
                          bool prefix_odd, bool suffix_odd)
{
    for (int tear = 4; tear < HEIGHT - 4; tear++) {
        unsigned prefix = 0, suffix = 0;
        for (int line = 0; line < tear; line++) prefix += a_words[line];
        for (int line = tear; line < HEIGHT; line++) suffix += b_words[line];
        if ((prefix % 2 != 0) == prefix_odd && (suffix % 2 != 0) == suffix_odd &&
            a_words[tear] > 8 && b_words[tear] > 8) {
            return tear;
        }
    }
    return -1;
}

static int run_scenario(scenario_t scenario, enum crc_config crc_config, uint32_t seed,
                        bool prefix_odd, bool suffix_odd, outcome_t *outcome)
{
    device_t dev = {.framecounter = 100, .rng = seed, .crc_config = crc_config};
    host_t host;
    static uint8_t frame_a[FRAME_BYTES], frame_b[FRAME_BYTES];
    unsigned words_a[HEIGHT], words_b[HEIGHT];
    metadata_t meta_a, meta_b;
    const size_t capacity = (size_t)FRAME_BYTES * (SYNC_FRAMES + TAIL_FRAMES + 8);

    memset(&host, 0, sizeof(host));
    memset(outcome, 0, sizeof(*outcome));
    frame_parser_init(&host.parser);
    host.fixed = calloc(1, capacity);
    host.legacy = calloc(1, capacity);
    CHECK(host.fixed && host.legacy);

    for (int n = 0; n < SYNC_FRAMES; n++) {
        device_emit_frame(&dev, frame_a, &meta_a, words_a);
        host_receive(&host, frame_a, &meta_a);
    }
    CHECK(host.parser.sync.stream_synced);
    CHECK(host.frames > 0);

    unsigned damaged_frame = host.frames;
    if (scenario == SCENARIO_GAP || scenario == SCENARIO_GAP_THEN_TEAR) {
        device_emit_frame(&dev, frame_a, &meta_a, words_a);   /* lost whole */
    }
    if (scenario == SCENARIO_BIT_ERROR) {
        device_emit_frame(&dev, frame_a, &meta_a, words_a);
        frame_a[10 * LINE_BYTES + 6] ^= 0x10;
        host_receive(&host, frame_a, &meta_a);
        outcome->damage_flagged = host.last.line_damage;
    } else if (scenario == SCENARIO_GAP) {
        device_emit_frame(&dev, frame_a, &meta_a, words_a);
        host_receive(&host, frame_a, &meta_a);
        CHECK(host.last.sync_result == FRAME_SYNC_MISSED);
        outcome->damage_flagged = host.last.line_damage;
        outcome->damage_located = host.last.stream0_damage_offset != FRAME_DAMAGE_UNLOCATED;
    } else if (scenario != SCENARIO_CLEAN) {
        device_emit_frame(&dev, frame_a, &meta_a, words_a);
        device_emit_frame(&dev, frame_b, &meta_b, words_b);
        int tear = find_tear_line(words_a, words_b, prefix_odd, suffix_odd);
        CHECK(tear > 0);
        size_t cut = (size_t)tear * LINE_BYTES;
        if (scenario == SCENARIO_TEAR_MID_LINE) cut += 8 * 2;
        memcpy(frame_a + cut, frame_b + cut, FRAME_BYTES - cut);
        host_receive(&host, frame_a, &meta_a);
        CHECK(host.last.valid);          /* tolerated: the frame is committed */
        outcome->damage_flagged = host.last.line_damage;
        outcome->damage_located = host.last.stream0_damage_offset != FRAME_DAMAGE_UNLOCATED;
    }

    for (int n = 0; n < TAIL_FRAMES; n++) {
        device_emit_frame(&dev, frame_a, &meta_a, words_a);
        host_receive(&host, frame_a, &meta_a);
    }

    CHECK(host.frames > damaged_frame + 2);
    /* The first frame after the damaged one may follow a counter gap; the
     * stream must be clean from the frame after the damaged one onwards. */
    size_t after = host.frame_start[damaged_frame + 1];
    outcome->frames_aligned = true;
    for (unsigned n = 0; n < host.frames; n++) {
        if (host.frame_start[n] % 4 != 0) outcome->frames_aligned = false;
    }
    outcome->fixed_bad = count_bad_samples(host.fixed, 0, host.fixed_bytes);
    outcome->fixed_bad_after = count_bad_samples(host.fixed, after, host.fixed_bytes);
    /* The legacy stream has no per-frame alignment: compare the same tail
     * length, measured back from its end on its own 4-byte grid. */
    size_t tail = host.fixed_bytes - after;
    size_t legacy_after = (host.legacy_bytes - tail) & ~(size_t)3;
    outcome->legacy_bad_after = count_bad_samples(host.legacy, legacy_after, host.legacy_bytes);
    outcome->repairs = host.repairs;

    free(host.fixed);
    free(host.legacy);
    return 0;
}

static int test_crc_config(enum crc_config crc_config)
{
    outcome_t o;

    for (uint32_t seed = 1; seed <= 12; seed++) {
        /* Undamaged capture: never modified. */
        CHECK(run_scenario(SCENARIO_CLEAN, crc_config, seed, false, false, &o) == 0);
        CHECK(o.repairs == 0 && o.fixed_bad == 0 && o.frames_aligned);

        /* A lost frame alone does not move the sample grid. */
        CHECK(run_scenario(SCENARIO_GAP, crc_config, seed, false, false, &o) == 0);
        CHECK(o.damage_flagged && !o.damage_located);
        CHECK(o.repairs == 0 && o.fixed_bad == 0 && o.frames_aligned);

        /* A corrupted payload bit costs one sample and no word. */
        CHECK(run_scenario(SCENARIO_BIT_ERROR, crc_config, seed, false, false, &o) == 0);
        CHECK(o.damage_flagged);
        CHECK(o.repairs == 0 && o.fixed_bad == 1 && o.fixed_bad_after == 0 && o.frames_aligned);

        /* Tear with an odd word count: the unrepaired stream stays slipped
         * for good; the repaired stream loses nothing but the lost frame. */
        for (int prefix_odd = 0; prefix_odd <= 1; prefix_odd++) {
            CHECK(run_scenario(SCENARIO_TEAR, crc_config, seed, prefix_odd, !prefix_odd, &o) == 0);
            CHECK(o.damage_flagged && o.damage_located);
            CHECK(o.legacy_bad_after > 1000);
            CHECK(o.repairs == 1 && o.fixed_bad == 0 && o.frames_aligned);

            /* Splice inside a line: at most that line is lost. */
            CHECK(run_scenario(SCENARIO_TEAR_MID_LINE, crc_config, seed,
                               prefix_odd, !prefix_odd, &o) == 0);
            CHECK(o.legacy_bad_after > 1000);
            CHECK(o.repairs == 1 && o.fixed_bad <= MAX_PAYLOAD / 2 + 1);
            CHECK(o.fixed_bad_after == 0 && o.frames_aligned);
        }

        /* Tear with an even word count: the two halves at the splice pair
         * up into one wrong sample and the grid survives untouched. */
        CHECK(run_scenario(SCENARIO_TEAR, crc_config, seed, true, true, &o) == 0);
        CHECK(o.repairs == 0 && o.fixed_bad == 1 && o.fixed_bad_after == 0 && o.frames_aligned);
        CHECK(run_scenario(SCENARIO_TEAR, crc_config, seed, false, false, &o) == 0);
        CHECK(o.repairs == 0 && o.fixed_bad == 0 && o.frames_aligned);

        /* Torn frame straight after a gap: validation is re-priming, so the
         * splice is not located. The damage still ends with that frame. */
        CHECK(run_scenario(SCENARIO_GAP_THEN_TEAR, crc_config, seed, true, false, &o) == 0);
        CHECK(o.damage_flagged && !o.damage_located);
        CHECK(o.legacy_bad_after > 1000);
        CHECK(o.repairs == 1 && o.fixed_bad_after == 0 && o.frames_aligned);
    }
    return 0;
}

int main(void)
{
    if (test_crc_config(CRC16_1_LINE) != 0) return 1;
    if (test_crc_config(CRC16_2_LINE) != 0) return 1;
    puts("frame parser realign: ok");
    return 0;
}
