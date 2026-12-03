/*
 * RF resampler: the block halfband decimator must reproduce the per-sample
 * filter it replaced, bit for bit, for every block partition.
 *
 * Built with strict IEEE arithmetic (no fast-math, no contraction) on both
 * sides, so the comparison holds on every compiler. The GUI itself builds
 * with -ffast-math, where the compiler may order the additions differently;
 * there the two differ by at most one float rounding step.
 */

#include "../misrc_gui/signal/gui_rf_resampler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s failed\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

/* The per-sample filter as it was (ring buffer, one push per input). */
typedef struct {
    float history[32];
    unsigned write_index;
    unsigned phase;
} reference_stage_t;

static const float reference_coefficients[8] = {
    0.5000046374907835f, 0.3126333216205309f, -0.09010692207961689f,
    0.040107417651266825f, -0.017917030421899405f, 0.007100857132041433f,
    -0.0022302855185240434f, 0.00041032287080936366f
};

static bool reference_push(reference_stage_t *stage, float sample, float *output)
{
    const unsigned newest = stage->write_index;
    stage->history[newest] = sample;
    stage->write_index = (newest + 1u) & 31u;
    const bool emit = stage->phase == 0u;
    stage->phase ^= 1u;
    if (!emit) return false;

    float value = reference_coefficients[0] * stage->history[(newest + 32u - 15u) & 31u];
    for (unsigned tap = 1u; tap < 8u; ++tap) {
        const unsigned offset = 2u * tap - 1u;
        value += reference_coefficients[tap]
            * (stage->history[(newest + 32u - (15u - offset)) & 31u]
                + stage->history[(newest + 32u - (15u + offset)) & 31u]);
    }
    *output = value;
    return true;
}

static size_t reference_run(unsigned factor, const int16_t *input, size_t count, float *output)
{
    reference_stage_t stages[3];
    size_t produced = 0;
    memset(stages, 0, sizeof(stages));
    for (size_t index = 0; index < count; ++index) {
        float value = (float)input[index] * (1.0f / 32768.0f);
        if (factor >= 2u && !reference_push(&stages[0], value, &value)) continue;
        if (factor >= 4u && !reference_push(&stages[1], value, &value)) continue;
        if (factor == 8u && !reference_push(&stages[2], value, &value)) continue;
        output[produced++] = value;
    }
    return produced;
}

static int compare(unsigned factor, uint32_t input_rate, bool narrow,
                   const int16_t *input, size_t count, uint32_t seed)
{
    float *want = malloc((count + 8u) * sizeof(float));
    float *got = malloc((count + 8u) * sizeof(float));
    CHECK(want && got);
    size_t expected = reference_run(factor, input, count, want);

    gui_rf_resampler_t *resampler = narrow ? gui_rf_resampler_create_hifi_narrow(input_rate)
                                           : gui_rf_resampler_create(input_rate);
    CHECK(resampler != NULL);
    /* Random block sizes from 1 sample to several internal chunks. */
    size_t offset = 0, produced = 0;
    while (offset < count) {
        seed = seed * 1664525u + 1013904223u;
        size_t block = (seed >> 28) < 4u ? 1u + (seed >> 8) % 40u : 1u + (seed >> 8) % 12000u;
        if (block > count - offset) block = count - offset;
        size_t done = 0;
        CHECK(gui_rf_resampler_process(resampler, input + offset, block,
                                       got + produced, block + 8u, &done));
        produced += done;
        offset += block;
    }
    CHECK(produced == expected);
    CHECK(memcmp(want, got, expected * sizeof(float)) == 0);

    /* Reset restores the initial history and phase. */
    gui_rf_resampler_reset(resampler);
    size_t again = 0;
    CHECK(gui_rf_resampler_process(resampler, input, count, got, count + 8u, &again));
    CHECK(again == expected);
    CHECK(memcmp(want, got, expected * sizeof(float)) == 0);

    gui_rf_resampler_destroy(resampler);
    free(want);
    free(got);
    return 0;
}

int main(void)
{
    enum { COUNT = 300007 };
    int16_t *input = malloc(COUNT * sizeof(int16_t));
    CHECK(input != NULL);
    uint32_t rng = 0x51f15eedu;
    for (size_t i = 0; i < COUNT; i++) {
        rng = rng * 1664525u + 1013904223u;
        input[i] = (int16_t)(rng >> 16);
    }

    for (uint32_t seed = 1; seed <= 6; seed++) {
        CHECK(compare(1u, 20000000u, false, input, COUNT, seed) == 0);
        CHECK(compare(2u, 40000000u, false, input, COUNT, seed) == 0);
        CHECK(compare(4u, 80000000u, false, input, COUNT, seed) == 0);
        CHECK(compare(8u, 40000000u, true, input, COUNT, seed) == 0);   /* Hi-Fi 40 -> 5 MSPS */
        CHECK(compare(4u, 20000000u, true, input, COUNT, seed) == 0);   /* Hi-Fi 20 -> 5 MSPS */
        CHECK(compare(2u, 10000000u, true, input, COUNT, seed) == 0);   /* Hi-Fi 10 -> 5 MSPS */
    }
    /* Short inputs around the filter length. */
    for (size_t count = 1; count <= 70; count++) {
        CHECK(compare(2u, 40000000u, false, input, count, (uint32_t)count) == 0);
        CHECK(compare(8u, 40000000u, true, input, count, (uint32_t)count) == 0);
    }

    free(input);
    puts("rf resampler exact: ok");
    return 0;
}
