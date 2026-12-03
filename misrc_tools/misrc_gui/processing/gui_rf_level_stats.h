/*
 * MISRC GUI - RF level statistics kernels
 *
 * Clip counting runs over every extracted sample of both channels (80 MSPS
 * for a 40 MSPS A/B capture), so it is written as plain 16-bit compares the
 * compiler turns into SIMD. Peak levels only look at the start of a block.
 */

#ifndef GUI_RF_LEVEL_STATS_H
#define GUI_RF_LEVEL_STATS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Count samples at or above rail_hi and at or below rail_lo. */
static inline void rf_count_rail_samples(const int16_t *samples, size_t count,
                                         int32_t rail_hi, int32_t rail_lo,
                                         size_t *at_hi, size_t *at_lo)
{
    /* A rail outside the int16 range cannot be reached by a sample. */
    const bool hi_reachable = rail_hi <= INT16_MAX;
    const bool lo_reachable = rail_lo >= INT16_MIN;
    const int16_t hi = (int16_t)(!hi_reachable ? INT16_MAX : rail_hi < INT16_MIN ? INT16_MIN : rail_hi);
    const int16_t lo = (int16_t)(!lo_reachable ? INT16_MIN : rail_lo > INT16_MAX ? INT16_MAX : rail_lo);
    size_t total_hi = 0, total_lo = 0;

    /* 16-bit block counters keep every lane of the compare 16 bits wide. */
    while (count > 0) {
        size_t block = count < 32768 ? count : 32768;
        uint16_t block_hi = 0, block_lo = 0;
        for (size_t i = 0; i < block; i++) {
            block_hi = (uint16_t)(block_hi + (samples[i] >= hi));
            block_lo = (uint16_t)(block_lo + (samples[i] <= lo));
        }
        total_hi += block_hi;
        total_lo += block_lo;
        samples += block;
        count -= block;
    }

    *at_hi = hi_reachable ? total_hi : 0;
    *at_lo = lo_reachable ? total_lo : 0;
}

/* Largest positive and negative excursion (as magnitudes) in a block. */
static inline void rf_peak_levels(const int16_t *samples, size_t count,
                                  uint16_t *peak_pos, uint16_t *peak_neg)
{
    uint16_t pos = 0, neg = 0;
    for (size_t i = 0; i < count; i++) {
        int16_t v = samples[i];
        if (v > 0 && (uint16_t)v > pos) pos = (uint16_t)v;
        if (v < 0 && (uint16_t)(-v) > neg) neg = (uint16_t)(-v);
    }
    *peak_pos = pos;
    *peak_neg = neg;
}

#endif /* GUI_RF_LEVEL_STATS_H */
