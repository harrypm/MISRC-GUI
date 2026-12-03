/*
 * RF level statistics: the vectorisable clip counter and the peak scan must
 * match the plain per-sample definition for every length, rail and value.
 */

#include "../misrc_gui/processing/gui_rf_level_stats.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s failed\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

/* Per-sample reference: the loops the extraction thread used before. */
static void reference(const int16_t *samples, size_t count, int32_t hi, int32_t lo,
                      size_t *at_hi, size_t *at_lo, uint16_t *peak_pos, uint16_t *peak_neg)
{
    *at_hi = *at_lo = 0;
    *peak_pos = *peak_neg = 0;
    for (size_t i = 0; i < count; i++) {
        int16_t v = samples[i];
        if (v >= hi) (*at_hi)++;
        else if (v <= lo) (*at_lo)++;
        if (v > 0 && (uint16_t)v > *peak_pos) *peak_pos = (uint16_t)v;
        if (v < 0 && (uint16_t)(-v) > *peak_neg) *peak_neg = (uint16_t)(-v);
    }
}

static int compare(const int16_t *samples, size_t count, int32_t hi, int32_t lo)
{
    size_t want_hi, want_lo, got_hi = 99, got_lo = 99;
    uint16_t want_pos, want_neg, got_pos = 99, got_neg = 99;
    reference(samples, count, hi, lo, &want_hi, &want_lo, &want_pos, &want_neg);
    rf_count_rail_samples(samples, count, hi, lo, &got_hi, &got_lo);
    rf_peak_levels(samples, count, &got_pos, &got_neg);
    CHECK(got_hi == want_hi);
    CHECK(got_lo == want_lo);
    CHECK(got_pos == want_pos);
    CHECK(got_neg == want_neg);
    return 0;
}

int main(void)
{
    enum { SIZE = 200000 };
    int16_t *samples = malloc(SIZE * sizeof(int16_t));
    CHECK(samples != NULL);
    uint32_t rng = 7;

    /* 12-bit capture data with frequent rail values. */
    for (size_t i = 0; i < SIZE; i++) {
        rng = rng * 1664525u + 1013904223u;
        unsigned pick = (rng >> 8) & 31;
        int value = (int)((rng >> 16) % 4096) - 2048;
        samples[i] = (int16_t)(pick == 0 ? 2047 : pick == 1 ? -2048 : pick == 2 ? 2046 : pick == 3 ? -2047 : value);
    }
    const size_t counts[] = {0, 1, 2, 7, 15, 16, 17, 31, 32, 33, 999, 1000, 1001, 4095, 32767, 32768, 32769,
                             65535, 65536, 65537, 131072, SIZE};
    for (size_t n = 0; n < sizeof(counts) / sizeof(counts[0]); n++) {
        for (size_t offset = 0; offset < 3; offset++) {
            if (counts[n] + offset > SIZE) continue;
            CHECK(compare(samples + offset, counts[n], 2047, -2048) == 0);
        }
    }

    /* Every sample on a rail: block counters must not wrap. */
    for (size_t i = 0; i < SIZE; i++) samples[i] = (int16_t)((i & 1) ? 2047 : -2048);
    CHECK(compare(samples, SIZE, 2047, -2048) == 0);
    for (size_t i = 0; i < SIZE; i++) samples[i] = 2047;
    CHECK(compare(samples, SIZE, 2047, -2048) == 0);

    /* Other containers: full int16 range, 13-bit, and rails no sample reaches. */
    for (size_t i = 0; i < SIZE; i++) {
        rng = rng * 1664525u + 1013904223u;
        unsigned pick = (rng >> 8) & 15;
        samples[i] = (int16_t)(pick == 0 ? 32767 : pick == 1 ? -32768 : (int16_t)(rng >> 16));
    }
    CHECK(compare(samples, SIZE, 32767, -32768) == 0);
    CHECK(compare(samples, SIZE, 4095, -4096) == 0);
    CHECK(compare(samples, SIZE, 32768, -32769) == 0);
    CHECK(compare(samples, SIZE, 65535, -65536) == 0);
    CHECK(compare(samples, 70000, 0, -1) == 0);

    free(samples);
    puts("rf level stats: ok");
    return 0;
}
