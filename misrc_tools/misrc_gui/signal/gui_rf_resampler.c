#include "gui_rf_resampler.h"
#include "gui_vhs_hifi.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef LIBSOXR_ENABLED
#define LIBSOXR_ENABLED 0
#endif
#if LIBSOXR_ENABLED
#include <soxr.h>
#endif

/* Rate provisions (see dev/output_stdio_buffer_and_rf_rate_provisions.md):
 * 20 MSPS output keeps its exact 20/40/80 input fast paths. The wide 40 MSPS
 * output uses exact 40/80/160 paths; other ratios use soxr up to 200 MSPS. */
#define RF_OUTPUT_RATE_HZ 20000000u
#define RF_WIDE_OUTPUT_RATE_HZ 40000000u
#define RF_MIN_INPUT_RATE_HZ 16000000u
#define RF_MAX_INPUT_RATE_HZ 200000000u
#define RF_SOXR_BLOCK_SAMPLES 2048u
/* The converters use DFT blocks capped at 4096 samples. Leave room for
 * delayed output from preceding calls as well as the current input block. */
#define RF_SOXR_OUTPUT_HEADROOM 8192u

/* An output reads the 27 samples from 28 to 2 before the newest one, so a
 * stage carries its last 28 inputs from one call to the next. */
#define RF_HALFBAND_HISTORY 28u
/* Inputs handled per pass: keeps the working buffers of all stages in cache
 * and on the stack. */
#define RF_HALFBAND_CHUNK 4096u

typedef struct {
    float history[RF_HALFBAND_HISTORY];   /* oldest first */
    unsigned phase;                       /* 0: the next input completes an output */
} rf_halfband_t;

struct gui_rf_resampler {
    uint32_t input_rate_hz, output_rate_hz;
    unsigned factor;
    bool ed_beta;
    rf_halfband_t stages[3];
#if LIBSOXR_ENABLED
    soxr_t soxr;
    bool failed;
#endif
};

/* Ported from VHSDecode.Core/Rf/HalfRateSampleLoader.cs in vhs-decode-dotnet
 * (GPL-3.0), revision f381ffb. These are the 15 nonzero coefficients of its
 * symmetric halfband FIR. Unlike the seekable loader, this implementation is
 * causal: the centre is 15 source samples behind the newest sample. Keeping
 * the same centre preserves a delay of 7.5 output samples at 40 -> 20 MSPS. */
static const float rf_halfband_coefficients[8] = {
    0.5000046374907835f,
    0.3126333216205309f,
    -0.09010692207961689f,
    0.040107417651266825f,
    -0.017917030421899405f,
    0.007100857132041433f,
    -0.0022302855185240434f,
    0.00041032287080936366f
};

/* Decimate by two. `window` holds RF_HALFBAND_HISTORY free slots followed by
 * `count` new inputs; the history is filled in here. Every second input
 * completes one output, computed from the centre tap 15 samples behind it and
 * seven symmetric pairs around that centre. Returns the number of outputs.
 *
 * The taps of one output all sit an even distance from each other except the
 * centre, so the window is split into its two alternating streams first and
 * each output becomes unit-stride arithmetic the compiler vectorises across
 * outputs. The order of operations within an output is the per-sample
 * filter's: centre first, then the pairs from the inside out. */
static size_t halfband_decimate(rf_halfband_t *stage, float *window, size_t count,
                                float *output) {
    float pairs[RF_HALFBAND_CHUNK / 2u + 16u];    /* streams of the pair taps ... */
    float centres[RF_HALFBAND_CHUNK / 2u + 16u];  /* ... and of the centre tap */
    const float *c = rf_halfband_coefficients;
    const size_t first = stage->phase;            /* index of the first completing input */
    const size_t outputs = count > first ? (count - first + 1u) / 2u : 0u;

    memcpy(window, stage->history, sizeof(stage->history));
    if (outputs) {
        const float *base = window + first;
        for (size_t k = 0; k < outputs + 13u; ++k) pairs[k] = base[2u * k];
        for (size_t k = 0; k < outputs + 6u; ++k) centres[k] = base[2u * k + 1u];
        for (size_t j = 0; j < outputs; ++j) {
            float value = c[0] * centres[j + 6u];
            value += c[1] * (pairs[j + 7u] + pairs[j + 6u]);
            value += c[2] * (pairs[j + 8u] + pairs[j + 5u]);
            value += c[3] * (pairs[j + 9u] + pairs[j + 4u]);
            value += c[4] * (pairs[j + 10u] + pairs[j + 3u]);
            value += c[5] * (pairs[j + 11u] + pairs[j + 2u]);
            value += c[6] * (pairs[j + 12u] + pairs[j + 1u]);
            value += c[7] * (pairs[j + 13u] + pairs[j]);
            output[j] = value;
        }
    }
    memcpy(stage->history, window + count, sizeof(stage->history));
    stage->phase ^= (unsigned)(count & 1u);
    return outputs;
}

static bool input_rate_valid(uint32_t rate, uint32_t min_rate) {
    return rate >= min_rate && rate <= RF_MAX_INPUT_RATE_HZ;
}

static bool output_rate_valid(uint32_t rate) {
    return rate == RF_OUTPUT_RATE_HZ || rate == RF_WIDE_OUTPUT_RATE_HZ ||
           rate == GUI_RF_HIFI_NARROW_RATE_HZ;
}

gui_rf_resampler_t *gui_rf_resampler_create(uint32_t input_rate_hz) {
    return gui_rf_resampler_create_rate(input_rate_hz, RF_OUTPUT_RATE_HZ);
}

static gui_rf_resampler_t *rf_resampler_create(uint32_t input_rate_hz,
                                               uint32_t output_rate_hz, bool ed_beta, uint32_t min_rate) {
    if (!input_rate_valid(input_rate_hz, min_rate) || !output_rate_valid(output_rate_hz) ||
        (ed_beta && input_rate_hz < RF_OUTPUT_RATE_HZ)) return NULL;
    gui_rf_resampler_t *resampler = calloc(1, sizeof(*resampler));
    if (!resampler) return NULL;
    resampler->input_rate_hz = input_rate_hz;
    resampler->output_rate_hz = output_rate_hz;
    resampler->ed_beta = ed_beta;
    if (input_rate_hz == output_rate_hz) {
        resampler->factor = 1u;
    } else if (!ed_beta && input_rate_hz == output_rate_hz * 2u) {
        resampler->factor = 2u;
    } else if (!ed_beta && input_rate_hz == output_rate_hz * 4u) {
        resampler->factor = 4u;
    } else if (!ed_beta && output_rate_hz == GUI_RF_HIFI_NARROW_RATE_HZ &&
               input_rate_hz == output_rate_hz * 8u) {
        resampler->factor = 8u;   // 40 -> 5 MSPS (Hi-Fi narrow only; 160 -> 20 stays soxr)
    } else {
#if LIBSOXR_ENABLED
        soxr_error_t error = NULL;
        soxr_io_spec_t io = soxr_io_spec(SOXR_FLOAT32_I, SOXR_FLOAT32_I);
        soxr_quality_spec_t quality = soxr_quality_spec(ed_beta ? SOXR_16_BITQ : SOXR_HQ, SOXR_HI_PREC_CLOCK);
        const double nyquist = 0.5 * fmin((double)input_rate_hz, output_rate_hz);
        /* ED preserves its 9.3 MHz white carrier with a 9.5/10 MHz transition.
         * Keep legacy 20 MSPS and explicit 40 MSPS responses unchanged. */
        const double passband_hz = output_rate_hz == RF_WIDE_OUTPUT_RATE_HZ
            ? 16000000.0 :
            output_rate_hz == GUI_RF_HIFI_NARROW_RATE_HZ ? 2100000.0 :   // Hi-Fi carriers + deviation
            ed_beta ? 9500000.0 : 8000000.0;
        quality.passband_end = fmin(0.95, passband_hz / nyquist);
        quality.stopband_begin = 1.0;
        quality.phase_response = 50.0;
        soxr_runtime_spec_t runtime = soxr_runtime_spec(1);
        runtime.log2_min_dft_size = 8u;
        runtime.log2_large_dft_size = ed_beta ? 12u : 10u;
        resampler->soxr = soxr_create(input_rate_hz, output_rate_hz, 1,
                                      &error, &io, &quality, &runtime);
        if (error || !resampler->soxr) {
            gui_rf_resampler_destroy(resampler);
            return NULL;
        }
#else
        free(resampler);
        return NULL;
#endif
    }
    return resampler;
}

gui_rf_resampler_t *gui_rf_resampler_create_rate(uint32_t input_rate_hz,
                                               uint32_t output_rate_hz) {
    return rf_resampler_create(input_rate_hz, output_rate_hz, false, RF_MIN_INPUT_RATE_HZ);
}

gui_rf_resampler_t *gui_rf_resampler_create_ed_beta(uint32_t input_rate_hz) {
    return rf_resampler_create(input_rate_hz, RF_OUTPUT_RATE_HZ, true, RF_MIN_INPUT_RATE_HZ);
}

gui_rf_resampler_t *gui_rf_resampler_create_hifi(uint32_t input_rate_hz) {
    if (input_rate_hz > GUI_VHS_HIFI_LOW_RF_MAX_RATE_HZ) return NULL;
    return rf_resampler_create(input_rate_hz, RF_OUTPUT_RATE_HZ, false, GUI_VHS_HIFI_LOW_RF_MIN_RATE_HZ);
}

void gui_rf_resampler_destroy(gui_rf_resampler_t *resampler) {
    if (!resampler) return;
#if LIBSOXR_ENABLED
    if (resampler->soxr) soxr_delete(resampler->soxr);
#endif
    free(resampler);
}

void gui_rf_resampler_reset(gui_rf_resampler_t *resampler) {
    if (!resampler) return;
    memset(resampler->stages, 0, sizeof(resampler->stages));
#if LIBSOXR_ENABLED
    if (resampler->soxr) resampler->failed = soxr_clear(resampler->soxr) != NULL;
#endif
}

static size_t rf_output_capacity(uint32_t input_rate_hz, uint32_t output_rate_hz,
                                 size_t input_count, bool ed_beta, uint32_t min_rate) {
    if (!input_rate_valid(input_rate_hz, min_rate) || !output_rate_valid(output_rate_hz) || input_count == 0 ||
        (ed_beta && input_rate_hz < RF_OUTPUT_RATE_HZ)) return 0;
    if (input_rate_hz == output_rate_hz) return input_count;
    if (!ed_beta && input_rate_hz == output_rate_hz * 2u) return input_count / 2u + (input_count % 2u != 0);
    if (!ed_beta && input_rate_hz == output_rate_hz * 4u) return input_count / 4u + (input_count % 4u != 0);
    if (!ed_beta && output_rate_hz == GUI_RF_HIFI_NARROW_RATE_HZ && input_rate_hz == output_rate_hz * 8u)
        return input_count / 8u + (input_count % 8u != 0);
#if LIBSOXR_ENABLED
    /* Divide before multiplying, so even a caller's oversized count cannot
     * wrap this allocation bound. All rates here are expressed in Hz. */
    const size_t whole = input_count / input_rate_hz;
    const uint64_t remainder = input_count % input_rate_hz;
    if (whole > (SIZE_MAX - RF_SOXR_OUTPUT_HEADROOM) / output_rate_hz) return 0;
    const size_t base = whole * output_rate_hz;
    const size_t tail = (size_t)((remainder * output_rate_hz + input_rate_hz - 1u)
                                / input_rate_hz);
    if (tail > SIZE_MAX - RF_SOXR_OUTPUT_HEADROOM - base) return 0;
    return base + tail + RF_SOXR_OUTPUT_HEADROOM;
#else
    return 0;
#endif
}

size_t gui_rf_resampler_output_capacity(uint32_t input_rate_hz, size_t input_count) {
    return rf_output_capacity(input_rate_hz, RF_OUTPUT_RATE_HZ, input_count, false, RF_MIN_INPUT_RATE_HZ);
}

size_t gui_rf_resampler_output_capacity_rate(uint32_t input_rate_hz,
                                            uint32_t output_rate_hz, size_t input_count) {
    return rf_output_capacity(input_rate_hz, output_rate_hz, input_count, false, RF_MIN_INPUT_RATE_HZ);
}

size_t gui_rf_resampler_output_capacity_ed_beta(uint32_t input_rate_hz, size_t input_count) {
    return rf_output_capacity(input_rate_hz, RF_OUTPUT_RATE_HZ, input_count, true, RF_MIN_INPUT_RATE_HZ);
}

gui_rf_resampler_t *gui_rf_resampler_create_hifi_narrow(uint32_t input_rate_hz) {
    return rf_resampler_create(input_rate_hz, GUI_RF_HIFI_NARROW_RATE_HZ, false,
                               GUI_VHS_HIFI_LOW_RF_MIN_RATE_HZ);
}

size_t gui_rf_resampler_output_capacity_hifi_narrow(uint32_t input_rate_hz, size_t input_count) {
    return rf_output_capacity(input_rate_hz, GUI_RF_HIFI_NARROW_RATE_HZ, input_count, false,
                              GUI_VHS_HIFI_LOW_RF_MIN_RATE_HZ);
}

size_t gui_rf_resampler_output_capacity_hifi(uint32_t input_rate_hz, size_t input_count) {
    if (input_rate_hz > GUI_VHS_HIFI_LOW_RF_MAX_RATE_HZ) return 0;
    return rf_output_capacity(input_rate_hz, RF_OUTPUT_RATE_HZ, input_count, false,
                              GUI_VHS_HIFI_LOW_RF_MIN_RATE_HZ);
}

bool gui_rf_resampler_process(gui_rf_resampler_t *resampler,
                              const int16_t *input, size_t input_count,
                              float *output, size_t output_capacity,
                              size_t *output_count) {
    if (!output_count) return false;
    *output_count = 0;
    if (!resampler || (input_count && (!input || !output))) return false;
    if (!input_count) return true; /* A capture gap is not end-of-input. */
    const size_t capacity = rf_output_capacity(resampler->input_rate_hz,
        resampler->output_rate_hz, input_count, resampler->ed_beta, resampler->input_rate_hz);
    if (!capacity || output_capacity < capacity) return false;

    if (resampler->factor == 1u) {
        for (size_t index = 0; index < input_count; ++index)
            output[index] = (float)input[index] * (1.0f / 32768.0f);
        *output_count = input_count;
        return true;
    }
    if (resampler->factor) {
        /* One window per stage; each stage writes straight into the next
         * stage's window and the last one into the caller's buffer. */
        float window0[RF_HALFBAND_HISTORY + RF_HALFBAND_CHUNK];
        float window1[RF_HALFBAND_HISTORY + RF_HALFBAND_CHUNK / 2u];
        float window2[RF_HALFBAND_HISTORY + RF_HALFBAND_CHUNK / 4u];
        const unsigned factor = resampler->factor;
        size_t produced = 0;
        for (size_t offset = 0; offset < input_count;) {
            size_t count = input_count - offset;
            if (count > RF_HALFBAND_CHUNK) count = RF_HALFBAND_CHUNK;
            float *fresh = window0 + RF_HALFBAND_HISTORY;
            for (size_t index = 0; index < count; ++index)
                fresh[index] = (float)input[offset + index] * (1.0f / 32768.0f);
            if (factor == 2u) {
                produced += halfband_decimate(&resampler->stages[0], window0, count,
                                              output + produced);
            } else {
                count = halfband_decimate(&resampler->stages[0], window0, count,
                                          window1 + RF_HALFBAND_HISTORY);
                if (factor == 4u) {
                    produced += halfband_decimate(&resampler->stages[1], window1, count,
                                                  output + produced);
                } else {
                    count = halfband_decimate(&resampler->stages[1], window1, count,
                                              window2 + RF_HALFBAND_HISTORY);
                    produced += halfband_decimate(&resampler->stages[2], window2, count,
                                                  output + produced);
                }
            }
            offset += RF_HALFBAND_CHUNK < input_count - offset
                ? RF_HALFBAND_CHUNK : input_count - offset;
        }
        *output_count = produced;
        return true;
    }
#if LIBSOXR_ENABLED
    if (!resampler->soxr || resampler->failed) return false;
    float normalized[RF_SOXR_BLOCK_SAMPLES];
    size_t source_offset = 0;
    size_t produced = 0;
    while (source_offset < input_count) {
        size_t block = input_count - source_offset;
        if (block > RF_SOXR_BLOCK_SAMPLES) block = RF_SOXR_BLOCK_SAMPLES;
        for (size_t index = 0; index < block; ++index)
            normalized[index] = (float)input[source_offset + index] * (1.0f / 32768.0f);
        size_t consumed = 0;
        while (consumed < block) {
            size_t input_done = 0;
            size_t output_done = 0;
            soxr_error_t error = soxr_process(resampler->soxr, normalized + consumed,
                block - consumed, &input_done, output + produced,
                output_capacity - produced, &output_done);
            if (error || (!input_done && !output_done)) {
                resampler->failed = true;
                return false;
            }
            consumed += input_done;
            produced += output_done;
        }
        source_offset += block;
    }
    *output_count = produced;
    return true;
#else
    return false;
#endif
}

bool gui_rf_resampler_finish(gui_rf_resampler_t *resampler, float *output,
                             size_t output_capacity, size_t *output_count) {
    if (!output_count) return false;
    *output_count = 0;
    if (!resampler || !output || !output_capacity) return false;
    if (resampler->factor) return true;
#if LIBSOXR_ENABLED
    if (!resampler->soxr || resampler->failed) return false;
    resampler->failed = soxr_process(resampler->soxr, NULL, 0, NULL, output,
                                     output_capacity, output_count) != NULL;
    return !resampler->failed;
#else
    return false;
#endif
}

double gui_rf_resampler_delay_samples(const gui_rf_resampler_t *resampler) {
    if (!resampler) return 0.0;
    if (resampler->factor == 2u) return 7.5;
    if (resampler->factor == 4u) return 11.25;
    /* soxr aligns output sample zero to input sample zero. Its filter
     * look-ahead delays availability, already reflected by output_count;
     * adding soxr_delay() here would count that buffered latency twice. */
    return 0.0;
}
