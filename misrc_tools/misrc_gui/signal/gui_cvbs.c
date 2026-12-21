/*
 * MISRC GUI - CVBS Video Decoder Module
 *
 * Decodes composite video (PAL/NTSC) from raw ADC samples.
 * Uses software PLL for H-sync tracking and provides frame buffer display.
 */

#include "gui_cvbs.h"
#include "gui_vectorscope.h"
#include "gui_wfm.h"
#include "../input/gui_playback.h"
#include "../output/gui_audio.h"
#include "../output/gui_record.h"
#include "gui_trigger.h"
#include "gui_field_locate.h"
#include "gui_vhs_fm.h"
#include "gui_vhs_hifi.h"
#include "gui_rf_preview_geometry.h"  // shared full-frame display aspect
#include "../processing/gui_rf_preview_pressure.h"
#include "../visualization/gui_text.h"
#include "../ui/gui_ui.h"
#include "../../common/threading.h"
#include "../../common/rb_event.h"
#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifndef LIBSOXR_ENABLED
#define LIBSOXR_ENABLED 0
#endif
#if LIBSOXR_ENABLED
#include <soxr.h>
#endif

// Live diagnostics: a 2048-entry H-sync ring plus a periodic full state +
// woven-frame (P6) dump to the CWD every CVBS_LIVE_DIAG_EVERY fields. OFF in
// the GUI build (the periodic 2 MB file writes ran on the display thread,
// a self-inflicted stall every ~2.5 s); the headless harness
// (test/gui_cvbs_test.c) defines it to 1 before including this file, so
// every headless decode of a capture still leaves the per-interval dumps
// for inspection.
#ifndef CVBS_LIVE_DIAG
#define CVBS_LIVE_DIAG 0
#endif

// Debug timing for luma filter performance (per-field accumulation)
static uint64_t g_field_decode_us = 0;      // Accumulated decode time for current field
static double g_field_decode_avg_ms = 0.0;  // Last completed field's decode time (for OSD)

// Cumulative throughput profile (process-lifetime, microseconds): the panel
// resampler, the whole per-sample process_buffer pass, and the per-line
// pixel decode inside it. Read through gui_cvbs_profile_get() by the
// headless harness to split the real-time budget (a PAL field is 20 ms).
static uint64_t g_prof_resample_us = 0;
static uint64_t g_prof_process_us = 0;
static uint64_t g_prof_lines_us = 0;
static uint64_t g_prof_lines = 0;

void gui_cvbs_profile_get(uint64_t *resample_us, uint64_t *process_us,
                          uint64_t *lines_us, uint64_t *lines) {
    if (resample_us) *resample_us = g_prof_resample_us;
    if (process_us) *process_us = g_prof_process_us;
    if (lines_us) *lines_us = g_prof_lines_us;
    if (lines) *lines = g_prof_lines;
}

// The time accounting above is the Video panel's: its OSD "ms" and the
// headless harnesses' budget split. A decoder that feeds the network
// monitor (gui_cvbs_set_monitor_frame_sink) runs on the monitor's own
// decode thread and stays out of it, so the panel's figures are its own
// and two threads never write the same counters.
static inline bool cvbs_panel_accounting(const cvbs_decoder_t *decoder) {
    return decoder->monitor_frame_sink == NULL;
}

#if CVBS_LIVE_DIAG
// Ring of the last 2048 H-syncs: the reconstructed phase at the pulse start
// (the origin offset) + the wrapped phase error (the period error), with the
// line/field identity - the horizontal-shift fingerprint per line.
typedef struct { int line, field; double phase_at_sync, phase_error; } cvbs_diag_sync_t;
static cvbs_diag_sync_t g_diag_ring[2048];
static unsigned g_diag_ring_head;
static int g_diag_dumps;
// Per-line DC clamp trace for the first 64 lines of the most recent field.
typedef struct { int line; double porch, tip, swing, offset; int accepted; int thr; } cvbs_diag_dc_t;
static cvbs_diag_dc_t g_diag_dc[64];
static int g_diag_dc_count;
static void cvbs_diag_record(int line, int field, double at_sync, double perr) {
    cvbs_diag_sync_t *e = &g_diag_ring[g_diag_ring_head & 2047u];
    e->line = line; e->field = field;
    e->phase_at_sync = at_sync; e->phase_error = perr;
    g_diag_ring_head++;
}
// Dump every CVBS_LIVE_DIAG_EVERY frames (~5 s at PAL 25 fps) to the CWD:
// the full decoder state + the ring + the woven frame as P6 PPM.
#define CVBS_LIVE_DIAG_EVERY 125
static void cvbs_diag_dump(cvbs_decoder_t *decoder) {
    char txt_path[64], ppm_path[64];
    snprintf(txt_path, sizeof(txt_path), "cvbs_live_diag_%d.txt", g_diag_dumps);
    snprintf(ppm_path, sizeof(ppm_path), "cvbs_live_diag_%d.ppm", g_diag_dumps);
    FILE *f = fopen(txt_path, "w");
    if (f) {
        fprintf(f, "dump %d frames=%d field=%d line=%d\n", g_diag_dumps,
                decoder->state.frames_decoded, decoder->state.current_field,
                decoder->pll.current_line);
        fprintf(f, "pll: phase=%.3f period=%.4f freq_adj=%.4f "
                   "locked=%d good=%d bad=%d gsl=%d perr=%.3f\n",
                decoder->pll.phase, decoder->pll.line_period,
                decoder->pll.freq_adjust, decoder->pll.locked ? 1 : 0,
                decoder->pll.good_sync_count, decoder->pll.bad_sync_count,
                decoder->pll.lines_since_lock, decoder->pll.phase_error);
        fprintf(f, "fixed: locked=%d period=%.4f ema=%+.5f bad=%d "
                   "thresh=%d sync_mode=%d\n",
                decoder->fixed_sync_locked ? 1 : 0, decoder->fixed_line_period,
                decoder->fixed_period_ema, decoder->fixed_bad_syncs,
                (int)decoder->fixed_sync_threshold, (int)decoder->sync_mode);
        fprintf(f, "rate: declared=%u measured=%u valid=%d trusted=%d\n",
                decoder->sample_rate_hz, decoder->measured_rate_hz,
                decoder->measured_rate_valid ? 1 : 0,
                decoder->rate_trusted ? 1 : 0);
        fprintf(f, "levels: black=%d white=%d tip=%d thresh=%d "
                   "porch=%d/%d dc=%+.1f/%d lvl_mode=%d\n",
                (int)decoder->levels.black_level,
                (int)decoder->levels.white_level,
                (int)decoder->levels.sig_min,
                (int)decoder->levels.sync_threshold,
                (int)decoder->adaptive.porch_level,
                decoder->adaptive.porch_valid,
                decoder->dc_offset, decoder->dc_offset_valid ? 1 : 0,
                (int)decoder->level_mode);
        fprintf(f, "vbi: acc=%d rej=%d (cad %d par %d) cands=%d "
                   "have=%d parity=%d start=%llu reason='%s'\n",
                decoder->vsync.fields_accepted, decoder->vsync.fields_rejected,
                decoder->vsync.reject_cadence, decoder->vsync.reject_parity,
                decoder->vsync.vsync_candidates, decoder->vsync.have_field,
                decoder->vsync.field_parity,
                (unsigned long long)decoder->vsync.field_start,
                decoder->vsync.last_reject_reason);
        fprintf(f, "dc clamp trace (last field, first %d lines): line porch tip swing offset acc thr\n",
                g_diag_dc_count);
        for (int i = 0; i < g_diag_dc_count; i++) {
            fprintf(f, "dc %d %.0f %.0f %.0f %+.0f %d %d\n", g_diag_dc[i].line,
                    g_diag_dc[i].porch, g_diag_dc[i].tip, g_diag_dc[i].swing,
                    g_diag_dc[i].offset, g_diag_dc[i].accepted, g_diag_dc[i].thr);
        }
        unsigned n = g_diag_ring_head < 2048u ? g_diag_ring_head : 2048u;
        unsigned base = g_diag_ring_head - n;
        fprintf(f, "syncs %u (oldest first): line field at_sync perr\n", n);
        for (unsigned i = 0; i < n; i++) {
            cvbs_diag_sync_t *e = &g_diag_ring[(base + i) & 2047u];
            fprintf(f, "%d %d %.3f %.3f\n",
                    e->line, e->field, e->phase_at_sync, e->phase_error);
        }
        fclose(f);
    }
    int fw = decoder->frame_width, fh = decoder->frame_height;
    if (fw > CVBS_MAX_WIDTH) fw = CVBS_MAX_WIDTH;
    if (fh > CVBS_MAX_HEIGHT) fh = CVBS_MAX_HEIGHT;
    if (fw > 0 && decoder->frame_buffer) {
        FILE *p = fopen(ppm_path, "wb");
        if (p) {
            fprintf(p, "P6\n%d %d\n255\n", fw, fh);
            fwrite(decoder->frame_buffer, 1u,
                   (size_t)fw * 3u * (size_t)fh, p);
            fclose(p);
        }
    }
    g_diag_dumps++;
}
#else
#define cvbs_diag_record(...) ((void)0)
#endif

static inline double cvbs_nominal_line_period(const cvbs_decoder_t *decoder);
static inline double cvbs_effective_line_period(const cvbs_decoder_t *decoder);
static inline void cvbs_reset_fixed_sync_lock(cvbs_decoder_t *decoder);
static const char *cvbs_decoder_mode_name(cvbs_decoder_mode_t mode);
static const char *cvbs_tape_format_name(cvbs_tape_format_t format);
static const char *cvbs_tape_mode_name(cvbs_tape_mode_t mode);
static const char *cvbs_level_mode_name(cvbs_level_mode_t mode);
static const char *cvbs_sync_mode_name(cvbs_sync_mode_t mode);
static void cvbs_trace_mode_watch(cvbs_decoder_t *decoder, const char *source);
static void cvbs_decoder_set_level_mode(cvbs_decoder_t *decoder, cvbs_level_mode_t mode, const char *source);
static void cvbs_decoder_cycle_level_mode(cvbs_decoder_t *decoder, const char *source);
static void cvbs_receiver_set_level_mode(cvbs_decoder_t *decoder, cvbs_level_mode_t mode);
static void cvbs_decoder_set_sync_mode(cvbs_decoder_t *decoder, cvbs_sync_mode_t mode, const char *source);
static void cvbs_decoder_cycle_sync_mode(cvbs_decoder_t *decoder, const char *source);
static void cvbs_build_level_label(const cvbs_decoder_t *decoder, char *dst, size_t dst_len);
static void cvbs_build_sync_label(const cvbs_decoder_t *decoder, char *dst, size_t dst_len);

typedef struct {
    const int16_t *coeffs;
    int taps;
    int shift;
} cvbs_luma_kernel_t;

typedef struct {
    double phase_gain;
    double integral_gain;
    double fixed_phase_gain;
    double lock_threshold;
} cvbs_pll_tuning_t;

static cvbs_luma_kernel_t cvbs_select_luma_kernel(const cvbs_decoder_t *decoder);
static cvbs_pll_tuning_t cvbs_select_pll_tuning(const cvbs_decoder_t *decoder);

//-----------------------------------------------------------------------------
// Baseband Profile (ported from the verified VHS FM decoder, gui_rf_preview.c)
//-----------------------------------------------------------------------------

// Per-format composite geometry. Values are format constants in microseconds
// / lines / Hz; every sample count derives from the LIVE capture rate
// (cvbs_rate()) so any rate decodes correctly - the legacy implementation
// hardcoded 40 MSPS everywhere (and the display-thread sample_rate was even
// discarded on the way in). Sources: the RF decoder's verified rf_profiles
// plus the ITU baseband subcarrier frequencies - the RF decoder's ~629 kHz
// carrier is VHS color-under and does NOT apply to baseband composite.
typedef struct {
    double line_us;             // 64.0 PAL / 63.5556 NTSC
    double eq_pulse_us;         // 2.35 / 2.3 (equalizing pulse width)
    double h_pulse_us;          // 4.7 / 4.7 (H-sync tip width)
    double broad_pulse_us;      // 27.3 / 27.1 (vertical broad pulse width)
    int eq_count;               // 5 / 6 (pulses per EQ train)
    double burst_start_us;      // 5.6 / 5.3 (colour burst window, from H-sync start)
    double burst_end_us;        // 7.85 / 7.8
    double active_start_us;     // 10.5 / 9.45 (active picture window, from H-sync start)
    double active_end_us;       // 62.5 / 62.5556
    int field_lines[2];         // Lines per field by parity: PAL {312,313}, NTSC {263,262}
    double field_cadence_lines; // 312.5 / 262.5 (expected lines between field starts)
    double boundary_lines[2];  // Field start before the first EQ pulse by parity:
                               // PAL {0.5,1.0}, NTSC {1.0,0.5}
    double fsc_hz;              // BASEBAND subcarrier: 4.43361875 MHz PAL / 3.579545 MHz NTSC
    int picture_start_line;     // First active PICTURE line of a field (anchored
                                // numbering): PAL 22 / NTSC 20 (frame line 23/21)
    int picture_lines;          // Active picture lines per field: PAL 288 / NTSC 242.
                                // Field lines outside [start, start+lines) are the
                                // VBI, rendered with the full-frame hybrid treatment
                                // (see decode_line_to_pixels).
} cvbs_baseband_profile_t;

static const cvbs_baseband_profile_t cvbs_baseband_profiles[2] = {
    // PAL / SECAM 625-line (SECAM shares the timing; its FM chroma is not
    // decoded - colour is suppressed for SECAM).
    { 64.0, 2.35, 4.7, 27.3, 5, 5.6, 7.85, 10.5, 62.5,
      {312, 313}, 312.5, {0.5, 1.0}, 4433618.75, 22, 288 },
    // NTSC 525-line
    { 63.55555555555556, 2.3, 4.7, 27.1, 6, 5.3, 7.8, 9.45, 62.55555555555556,
      {263, 262}, 262.5, {1.0, 0.5}, 3579545.0, 20, 242 },
};

static inline const cvbs_baseband_profile_t *cvbs_profile(const cvbs_decoder_t *decoder) {
    // Index by 625-line vs 525-line; SECAM uses the PAL (625) geometry.
    return (decoder && decoder->state.format == CVBS_FORMAT_NTSC)
           ? &cvbs_baseband_profiles[1] : &cvbs_baseband_profiles[0];
}

static inline bool cvbs_picture_line(const cvbs_baseband_profile_t *profile, int line) {
    return line >= profile->picture_start_line &&
           line < profile->picture_start_line + profile->picture_lines;
}

static inline int cvbs_us_to_samples(const cvbs_decoder_t *decoder, double us);

// Live capture rate in Hz. The SELF-CALIBRATED rate (measured from the
// signal's own H-to-H sync spacing) wins whenever it is established - the
// declared rate is only a bootstrap and has been measured wrong on live
// input paths (the app-level rate staying at the 40 MSPS default while the
// stream is 20 MSPS). Falls back to the declared rate, then the 40 MSPS
// legacy default.
static inline double cvbs_rate(const cvbs_decoder_t *decoder) {
    if (decoder && decoder->measured_rate_valid &&
        decoder->measured_rate_hz > 1000000u) {
        return (double)decoder->measured_rate_hz;
    }
    double rate = decoder ? (double)decoder->sample_rate_hz : 0.0;
    return rate > 1000000.0 ? rate : 40000000.0;
}

static void cvbs_ntsc_break_sequence(cvbs_decoder_t *decoder) {
    free(decoder->ntsc_history);
    decoder->ntsc_history = NULL;
    decoder->ntsc_wait_for_anchor = true;
}

// Re-derive every sample-domain tracker after the effective (live or
// measured) rate changed: the PLL period is sized at the rate before any
// data arrives, and the period integral is capped at +-50 samples, so a
// wrong scale can never track to the truth. Acquisition re-locks within a
// few lines; a stable stream only fires this once per rate change.
static void cvbs_rederive_sample_domain(cvbs_decoder_t *decoder) {
    cvbs_ntsc_break_sequence(decoder);
    memset(&decoder->vsync.raw_h_probe, 0, sizeof(decoder->vsync.raw_h_probe));
    decoder->pll.line_period = cvbs_nominal_line_period(decoder);
    decoder->pll.freq_adjust = 0.0;
    decoder->pll.phase_integral = 0.0;
    decoder->pll.good_sync_count = 0;
    decoder->pll.bad_sync_count = 0;
    decoder->pll.locked = false;
    decoder->dc_offset = 0.0;
    decoder->dc_offset_valid = false;
    cvbs_reset_fixed_sync_lock(decoder);
}

// Feed one H-to-H sync spacing (samples) into the self-calibration: a
// median over the recent spacings (robust to the ~one multi-line gap per
// VBI) becomes the line period, and the implied rate (line_us / period)
// is committed as the measured rate. A fresh commit re-derives the
// sample-domain state exactly like a declared-rate change.
static void cvbs_measure_hh_spacing(cvbs_decoder_t *decoder, double spacing) {
    // A TRUSTED declared rate (the panel plugin's fixed-rate resampler
    // output, exact by construction) disables the self-calibration: the
    // median's edge quantization (+-0.5 samples/pulse) and the refinement's
    // own residual error are both far worse than exact, and at the panel's
    // 4x-fsc decode rate even 0.01% of rate error slips the absolute-frame
    // carrier table tens of degrees per line (measured on the resampled
    // EBU capture: the refinement committed ~0.01-0.06% off, the per-line
    // burst-phase steps lost the +-90 PAL alternation, the V-switch flipped
    // on every other line and half the frame's hues scrambled - while the
    // same decoder at the exact resampler rate decodes every bar within
    // +-0.2 deg of the EBU vectors).
    if (decoder->rate_trusted) return;
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    // Acceptance band. Pre-commit it is anchored to the DECLARED nominal
    // (a CONSTANT): anchoring to the running median made the FIRST accepted
    // spacing define the band, and on a stream that starts inside a VBI the
    // first accepted spacing is the pre-EQ-to-post-EQ gap across the
    // broad-pulse region (~3 lines), which then rejected every true line
    // spacing forever (measured: a 3840-sample gap anchoring a band whose
    // floor was 1344 while the true line spacing was 1280). The declared
    // anchor trades that lock-in for early pollution from train half-line
    // spacings, which the 64-entry median survives (the active-area line
    // spacings outnumber them ~10:1). Post-commit the band tightens around
    // the MEASURED nominal (half-lines and VBI gaps rejected).
    double nominal = (double)cvbs_us_to_samples(decoder, profile->line_us);
    double lo = decoder->measured_rate_valid ? 0.65 * nominal : 0.35 * nominal;
    double hi = decoder->measured_rate_valid ? 1.60 * nominal : 2.60 * nominal;
    if (spacing < lo || spacing > hi) {
        // Consecutive-rejection escape: a real rate change (stream switch)
        // rejects every spacing against the old nominal forever - after a
        // long streak, drop the measurement and re-bootstrap. A clean
        // stream's streaks stay short (the ~10-12 train half-lines per VBI).
        if (++decoder->hh_reject_streak > 48) {
            decoder->hh_ring_count = 0;
            decoder->hh_period_samples = 0.0;
            decoder->measured_rate_hz = 0;
            decoder->measured_rate_valid = false;
            decoder->hh_reject_streak = 0;
        }
        return;  // VBI gap / outlier
    }
    decoder->hh_reject_streak = 0;

    // Bounded recent-spacings window. 64 entries: the active-area line
    // spacings outnumber the train half-line spacings roughly 10:1, so the
    // median is immune to a train's burst of half-line entries even
    // mid-train (a 24-entry window was measured flipping its median during
    // a train and committing a bogus half-rate on a correctly-declared
    // stream). The median is computed over a sorted copy (insertion sort is
    // trivial at this size).
    if (decoder->hh_ring_count < 64) {
        decoder->hh_ring[decoder->hh_ring_count++] = spacing;
    } else {
        memmove(&decoder->hh_ring[0], &decoder->hh_ring[1],
                sizeof(double) * 63);
        decoder->hh_ring[63] = spacing;
    }
    double sorted[64];
    memcpy(sorted, decoder->hh_ring, sizeof(double) * (size_t)decoder->hh_ring_count);
    for (int i = 1; i < decoder->hh_ring_count; i++) {
        double v = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > v) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = v;
    }
    int n = decoder->hh_ring_count;
    double median = (n & 1)
        ? sorted[n / 2]
        : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    // After a noisy dropout, sliced crossings can have a plausible median
    // without a recurring line period. Keep the last timing reference until
    // the central half of the spacings forms a cluster.
    if (!decoder->receiver && decoder->decoder_mode == CVBS_DECODER_MODE_CVBS && n >= 32 &&
        sorted[3 * n / 4] - sorted[n / 4] > median * 0.01) return;
    // The MEDIAN is the line-period estimate in every phase: robust to the
    // minority junk the bands admit (train half-lines pre-commit, the few
    // 1.5-2.5-line boundary gaps that fit inside the tight band - a MEAN
    // estimator was measured biased +0.05% by those gaps, rotating the
    // late-active hues by ~45 deg). It lands on the modal integer spacing,
    // so the rate error stays within one edge-quantization sample (~0.04%
    // worst case, far below the ~0.5% the hue decode tolerates).
    decoder->hh_period_samples = median;

    if (n < 32) return;
    double rate_est = median * 1000000.0 / profile->line_us;
    if (rate_est < 1000000.0 || rate_est > 250000000.0) return;
    if (!decoder->measured_rate_valid) {
        // First commit: if the declared rate was already right, latch the
        // measurement WITHOUT re-deriving anything (no mid-stream glitch).
        decoder->measured_rate_hz = (uint32_t)(rate_est + 0.5);
        decoder->measured_rate_valid = true;
        double declared = decoder->sample_rate_hz > 1000000u
            ? (double)decoder->sample_rate_hz : 40000000.0;
        if (fabs(rate_est - declared) > 0.02 * rate_est) {
            cvbs_rederive_sample_domain(decoder);
        }
    } else if (fabs(rate_est - (double)decoder->measured_rate_hz) > 0.02 * rate_est) {
        decoder->measured_rate_hz = (uint32_t)(rate_est + 0.5);
        cvbs_rederive_sample_domain(decoder);
    }
}

// Sample count for a microsecond window at the live rate.
static inline int cvbs_us_to_samples(const cvbs_decoder_t *decoder, double us) {
    return (int)(us * cvbs_rate(decoder) / 1000000.0 + 0.5);
}

//-----------------------------------------------------------------------------
// Internal Constants
//-----------------------------------------------------------------------------
// (All format geometry lives in cvbs_baseband_profiles above. The only
// remaining legacy constants are rate-independent line counts used by the
// deinterlacer comments; field line counts come from the profile by parity.)

//-----------------------------------------------------------------------------
// Internal Helper Functions
//-----------------------------------------------------------------------------
static const char *cvbs_decoder_mode_name(cvbs_decoder_mode_t mode) {
    return (mode == CVBS_DECODER_MODE_TAPE) ? "Tape Decode" : "CVBS";
}

static const char *cvbs_tape_format_name(cvbs_tape_format_t format) {
    switch (format) {
        case CVBS_TAPE_FORMAT_SVHS:    return "S-VHS";
        case CVBS_TAPE_FORMAT_BETAMAX: return "Betamax";
        case CVBS_TAPE_FORMAT_VIDEO8:  return "Video8";
        case CVBS_TAPE_FORMAT_HI8:     return "Hi8";
        case CVBS_TAPE_FORMAT_UMATIC:  return "U-matic";
        case CVBS_TAPE_FORMAT_VHS:
        default:                       return "VHS";
    }
}

static const char *cvbs_tape_mode_name(cvbs_tape_mode_t mode) {
    switch (mode) {
        case CVBS_TAPE_MODE_LP:  return "LP";
        case CVBS_TAPE_MODE_ELP: return "ELP";
        case CVBS_TAPE_MODE_SP:
        default:                 return "SP";
    }
}
static const char *cvbs_level_mode_name(cvbs_level_mode_t mode) {
    return (mode == CVBS_LEVEL_MODE_FIXED) ? "Fixed" : "Auto";
}

static const char *cvbs_sync_mode_name(cvbs_sync_mode_t mode) {
    return (mode == CVBS_SYNC_MODE_FIXED) ? "Fixed" : "Auto";
}

// Select luma smoothing preset.
// CVBS mode keeps original behavior; Tape mode applies tape-family/speed bias.
static cvbs_luma_kernel_t cvbs_select_luma_kernel(const cvbs_decoder_t *decoder) {
    // Original balanced kernel (legacy default).
    static const int16_t kernel_balanced[17] = {
        1, 2, 5, 9, 14, 21, 28, 33, 35, 33, 28, 21, 14, 9, 5, 2, 1
    };
    // Slightly sharper kernel.
    static const int16_t kernel_sharp[11] = {
        2, 6, 14, 25, 35, 40, 35, 25, 14, 6, 2
    };
    // Slightly softer kernel.
    static const int16_t kernel_soft[23] = {
        1, 1, 2, 3, 5, 8, 12, 16, 20, 24, 26, 27,
        26, 24, 20, 16, 12, 8, 5, 3, 2, 1, 1
    };

    int preset = 1;  // balanced
    if (decoder && decoder->decoder_mode == CVBS_DECODER_MODE_TAPE) {
        preset = (decoder->tape_mode == CVBS_TAPE_MODE_SP) ? 0
               : (decoder->tape_mode == CVBS_TAPE_MODE_ELP) ? 2
               : 1;

        // Tape-family bias.
        if (decoder->tape_format == CVBS_TAPE_FORMAT_SVHS ||
            decoder->tape_format == CVBS_TAPE_FORMAT_HI8) {
            preset -= 1;  // sharper
        } else if (decoder->tape_format == CVBS_TAPE_FORMAT_UMATIC) {
            preset += 1;  // slightly softer/noise-tolerant
        }
        if (preset < 0) preset = 0;
        if (preset > 2) preset = 2;
    }

    switch (preset) {
        case 0:  return (cvbs_luma_kernel_t){ kernel_sharp, 11, 8 };
        case 2:  return (cvbs_luma_kernel_t){ kernel_soft, 23, 8 };
        case 1:
        default: return (cvbs_luma_kernel_t){ kernel_balanced, 17, 8 };
    }
}

// Select PLL tuning profile.
// CVBS mode stays at original constants.
static cvbs_pll_tuning_t cvbs_select_pll_tuning(const cvbs_decoder_t *decoder) {
    cvbs_pll_tuning_t t = {
        .phase_gain = 0.15,
        .integral_gain = 0.005,
        .fixed_phase_gain = 0.03,
        .lock_threshold = 100.0,
    };

    if (!decoder || decoder->decoder_mode != CVBS_DECODER_MODE_TAPE) {
        return t;
    }

    switch (decoder->tape_mode) {
        case CVBS_TAPE_MODE_SP:
            t.phase_gain = 0.17;
            t.integral_gain = 0.006;
            t.fixed_phase_gain = 0.035;
            t.lock_threshold = 90.0;
            break;
        case CVBS_TAPE_MODE_LP:
            t.phase_gain = 0.14;
            t.integral_gain = 0.0045;
            t.fixed_phase_gain = 0.028;
            t.lock_threshold = 110.0;
            break;
        case CVBS_TAPE_MODE_ELP:
            t.phase_gain = 0.11;
            t.integral_gain = 0.003;
            t.fixed_phase_gain = 0.020;
            t.lock_threshold = 140.0;
            break;
        default:
            break;
    }

    if (decoder->tape_format == CVBS_TAPE_FORMAT_SVHS ||
        decoder->tape_format == CVBS_TAPE_FORMAT_HI8) {
        t.lock_threshold -= 10.0;
    } else if (decoder->tape_format == CVBS_TAPE_FORMAT_UMATIC) {
        t.lock_threshold += 10.0;
    }

    if (t.lock_threshold < 70.0) t.lock_threshold = 70.0;
    if (t.lock_threshold > 180.0) t.lock_threshold = 180.0;
    return t;
}

static void cvbs_trace_mode_watch(cvbs_decoder_t *decoder, const char *source) {
    if (!decoder) return;
    if (!decoder->debug.mode_trace_initialized) {
        decoder->debug.mode_trace_initialized = true;
        decoder->debug.last_decoder_mode = (int)decoder->decoder_mode;
        decoder->debug.last_tape_format = (int)decoder->tape_format;
        decoder->debug.last_tape_mode = (int)decoder->tape_mode;
        decoder->debug.last_level_mode = (int)decoder->level_mode;
        decoder->debug.last_sync_mode = (int)decoder->sync_mode;
        decoder->debug.last_fixed_sync_locked = decoder->fixed_sync_locked;
        decoder->debug.last_fixed_levels_valid = decoder->fixed_levels_valid;
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s init decoder=%s tape=%s mode=%s level=%s sync=%s fixed_sync_locked=%d fixed_levels_valid=%d",
                 (source && source[0]) ? source : "unknown",
                 cvbs_decoder_mode_name(decoder->decoder_mode),
                 cvbs_tape_format_name(decoder->tape_format),
                 cvbs_tape_mode_name(decoder->tape_mode),
                 cvbs_level_mode_name(decoder->level_mode),
                 cvbs_sync_mode_name(decoder->sync_mode),
                 decoder->fixed_sync_locked ? 1 : 0,
                 decoder->fixed_levels_valid ? 1 : 0);
        return;
    }
    if (decoder->debug.last_decoder_mode != (int)decoder->decoder_mode) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=decoder_mode old=%s new=%s",
                 (source && source[0]) ? source : "unknown",
                 cvbs_decoder_mode_name((cvbs_decoder_mode_t)decoder->debug.last_decoder_mode),
                 cvbs_decoder_mode_name(decoder->decoder_mode));
    }
    if (decoder->debug.last_tape_format != (int)decoder->tape_format) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=tape_format old=%s new=%s",
                 (source && source[0]) ? source : "unknown",
                 cvbs_tape_format_name((cvbs_tape_format_t)decoder->debug.last_tape_format),
                 cvbs_tape_format_name(decoder->tape_format));
    }
    if (decoder->debug.last_tape_mode != (int)decoder->tape_mode) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=tape_mode old=%s new=%s",
                 (source && source[0]) ? source : "unknown",
                 cvbs_tape_mode_name((cvbs_tape_mode_t)decoder->debug.last_tape_mode),
                 cvbs_tape_mode_name(decoder->tape_mode));
    }

    if (decoder->debug.last_level_mode != (int)decoder->level_mode) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=level_mode old=%s new=%s",
                 (source && source[0]) ? source : "unknown",
                 cvbs_level_mode_name((cvbs_level_mode_t)decoder->debug.last_level_mode),
                 cvbs_level_mode_name(decoder->level_mode));
    }
    if (decoder->debug.last_sync_mode != (int)decoder->sync_mode) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=sync_mode old=%s new=%s",
                 (source && source[0]) ? source : "unknown",
                 cvbs_sync_mode_name((cvbs_sync_mode_t)decoder->debug.last_sync_mode),
                 cvbs_sync_mode_name(decoder->sync_mode));
    }
    if (decoder->debug.last_fixed_sync_locked != decoder->fixed_sync_locked) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=fixed_sync_locked old=%d new=%d sync_mode=%s",
                 (source && source[0]) ? source : "unknown",
                 decoder->debug.last_fixed_sync_locked ? 1 : 0,
                 decoder->fixed_sync_locked ? 1 : 0,
                 cvbs_sync_mode_name(decoder->sync_mode));
    }
    if (decoder->debug.last_fixed_levels_valid != decoder->fixed_levels_valid) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=fixed_levels_valid old=%d new=%d level_mode=%s",
                 (source && source[0]) ? source : "unknown",
                 decoder->debug.last_fixed_levels_valid ? 1 : 0,
                 decoder->fixed_levels_valid ? 1 : 0,
                 cvbs_level_mode_name(decoder->level_mode));
    }
    decoder->debug.last_decoder_mode = (int)decoder->decoder_mode;
    decoder->debug.last_tape_format = (int)decoder->tape_format;
    decoder->debug.last_tape_mode = (int)decoder->tape_mode;

    decoder->debug.last_level_mode = (int)decoder->level_mode;
    decoder->debug.last_sync_mode = (int)decoder->sync_mode;
    decoder->debug.last_fixed_sync_locked = decoder->fixed_sync_locked;
    decoder->debug.last_fixed_levels_valid = decoder->fixed_levels_valid;
}

static void cvbs_build_level_label(const cvbs_decoder_t *decoder, char *dst, size_t dst_len) {
    if (!dst || dst_len == 0) return;
    if (decoder && decoder->decoder_mode == CVBS_DECODER_MODE_TAPE) {
        bool ire0_adjust = (decoder->level_mode == CVBS_LEVEL_MODE_FIXED);
        snprintf(dst, dst_len, "Level: --ire0-adjust %s", ire0_adjust ? "ON" : "OFF");
        return;
    }
    cvbs_level_mode_t mode = decoder ? decoder->level_mode : CVBS_LEVEL_MODE_AUTO;
    snprintf(dst, dst_len, "Levels: %s", cvbs_level_mode_name(mode));
}

static void cvbs_build_colour_label(const cvbs_decoder_t *decoder, char *dst, size_t dst_len) {
    if (!dst || dst_len == 0) return;
    snprintf(dst, dst_len, "Colour: %s",
             (decoder && decoder->colour_mode == CVBS_COLOUR_AUTO) ? "Auto" : "Off");
}

static void cvbs_build_sync_label(const cvbs_decoder_t *decoder, char *dst, size_t dst_len) {
    if (!dst || dst_len == 0) return;
    const char *prefix = (decoder && decoder->decoder_mode == CVBS_DECODER_MODE_TAPE)
                         ? "Tape Sync"
                         : "Sync";
    cvbs_sync_mode_t mode = decoder ? decoder->sync_mode : CVBS_SYNC_MODE_AUTO;
    snprintf(dst, dst_len, "%s: %s", prefix, cvbs_sync_mode_name(mode));
}

static void cvbs_decoder_set_level_mode(cvbs_decoder_t *decoder, cvbs_level_mode_t mode, const char *source) {
    if (!decoder) return;
    if (mode != CVBS_LEVEL_MODE_AUTO && mode != CVBS_LEVEL_MODE_FIXED) {
        mode = CVBS_LEVEL_MODE_AUTO;
    }

    cvbs_level_mode_t old_level_mode = decoder->level_mode;
    if (old_level_mode == mode) {
        return;
    }

    if (mode == CVBS_LEVEL_MODE_AUTO) {
        decoder->level_mode = CVBS_LEVEL_MODE_AUTO;
        decoder->fixed_levels_valid = false;
    } else {
        decoder->level_mode = CVBS_LEVEL_MODE_FIXED;
        // Hold what is on screen, when it comes from a field commit. Levels
        // that are only the cold-start seed of one buffer, or left over from
        // before a reset, are not held: commit_adaptive_levels latches once
        // the signal is locked (the rule: above CVBS_FIXED_AGREE).
        bool have_current_levels =
            decoder->adaptive.threshold != 0 &&
            decoder->adaptive.white > decoder->adaptive.sync_tip;
        if (have_current_levels) {
            int16_t black = decoder->levels.black_level;
            int16_t white = decoder->levels.white_level;
            if (white <= black) {
                black = decoder->adaptive.black;
                white = decoder->adaptive.white;
            }
            if (white <= black) {
                white = (int16_t)(black + 100);
            }
            decoder->fixed_black_level = black;
            decoder->fixed_white_level = white;
            decoder->fixed_levels_valid = true;
        } else {
            decoder->fixed_levels_valid = false;
        }
        memset(&decoder->adaptive.fixed_wait, 0, sizeof(decoder->adaptive.fixed_wait));
    }

    cvbs_receiver_set_level_mode(decoder, decoder->level_mode);
    if (old_level_mode != decoder->level_mode) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=level_mode old=%s new=%s",
                 (source && source[0]) ? source : "set_level_mode",
                 cvbs_level_mode_name(old_level_mode),
                 cvbs_level_mode_name(decoder->level_mode));
    }
    cvbs_trace_mode_watch(decoder, source ? source : "set_level_mode");
}

static void cvbs_decoder_cycle_level_mode(cvbs_decoder_t *decoder, const char *source) {
    if (!decoder) return;
    cvbs_level_mode_t next_mode = (decoder->level_mode == CVBS_LEVEL_MODE_FIXED)
                                  ? CVBS_LEVEL_MODE_AUTO
                                  : CVBS_LEVEL_MODE_FIXED;
    cvbs_decoder_set_level_mode(decoder, next_mode, source);
}

static void cvbs_decoder_set_sync_mode(cvbs_decoder_t *decoder, cvbs_sync_mode_t mode, const char *source) {
    if (!decoder) return;
    if (mode != CVBS_SYNC_MODE_AUTO && mode != CVBS_SYNC_MODE_FIXED) {
        mode = CVBS_SYNC_MODE_AUTO;
    }

    cvbs_sync_mode_t old_sync_mode = decoder->sync_mode;
    bool old_fixed_lock = decoder->fixed_sync_locked;
    if (old_sync_mode == mode) {
        return;
    }

    cvbs_ntsc_break_sequence(decoder);
    decoder->sync_mode = mode;
    cvbs_reset_fixed_sync_lock(decoder);
    decoder->pll.locked = false;
    decoder->pll.good_sync_count = 0;
    decoder->pll.bad_sync_count = 0;
    decoder->pll.line_period = cvbs_nominal_line_period(decoder);
    decoder->pll.phase_integral = 0.0;
    decoder->pll.freq_adjust = 0.0;

    if (old_sync_mode != decoder->sync_mode) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=sync_mode old=%s new=%s",
                 (source && source[0]) ? source : "set_sync_mode",
                 cvbs_sync_mode_name(old_sync_mode),
                 cvbs_sync_mode_name(decoder->sync_mode));
    }
    if (old_fixed_lock != decoder->fixed_sync_locked) {
        TraceLog(LOG_INFO,
                 "CVBS MODE TRACE: source=%s field=fixed_sync_locked old=%d new=%d",
                 (source && source[0]) ? source : "set_sync_mode",
                 old_fixed_lock ? 1 : 0,
                 decoder->fixed_sync_locked ? 1 : 0);
    }
    cvbs_trace_mode_watch(decoder, source ? source : "set_sync_mode");
}

static void cvbs_decoder_cycle_sync_mode(cvbs_decoder_t *decoder, const char *source) {
    if (!decoder) return;
    cvbs_sync_mode_t next_mode = (decoder->sync_mode == CVBS_SYNC_MODE_FIXED)
                                 ? CVBS_SYNC_MODE_AUTO
                                 : CVBS_SYNC_MODE_FIXED;
    cvbs_decoder_set_sync_mode(decoder, next_mode, source);
}


// Pre-filtered line buffer (avoids per-pixel convolution)
// Must cover a full line at the highest supported rate (200 MSPS PAL line
// = 12800 samples) so rate awareness never truncates the decode window.
#define FILTERED_LINE_MAX 13120
static int16_t g_filtered_line[FILTERED_LINE_MAX];

// Vectorisable FIR accumulator for the luma kernel (outer loop over taps,
// inner over samples - the form GCC's vectoriser handles at -O3).
static int32_t g_fir_acc[FILTERED_LINE_MAX];

// Per-line PREFIX SUMS over the line-local carrier frame (index k = sample
// index within the line, entry k = the sum over samples [0, k)):
//   g_pf_s  = sum src              g_pf_c = sum cos        g_pf_n = sum sin
//   g_pf_i  = sum src*cos          g_pf_q = sum src*sin
// Every window measurement (the burst, each pixel's mean-subtracted I/Q
// correlation and its box-mean luma) is then two loads and a subtraction
// per quantity instead of a loop over the window - the per-pixel window
// loops plus their divisions measured 56 us per PAL line at the panel's
// 4x-fsc rate (88% of the real-time budget on their own: the display
// thread fell behind, the feed buffer overran after ~8-10 s and every
// drop kicked the sync chain). Doubles: the running sums reach ~4e7 and
// window differences must keep full sample precision.
static double g_pf_i[FILTERED_LINE_MAX + 1];    // chroma-chain output x carrier
static double g_pf_q[FILTERED_LINE_MAX + 1];
static double g_pf_y[FILTERED_LINE_MAX + 1];    // raw-line prefix (luma box mean)
static double g_chroma_a[FILTERED_LINE_MAX];    // chroma chain scratch / output
static double g_chroma_b[FILTERED_LINE_MAX];
static int16_t g_comb_span[FILTERED_LINE_MAX + 8];  // comb partner, contiguous

// Sync-edge delay of the pulse classifier, in SAMPLES: the PLL wrap (and so
// the line buffer's k = 0) lands at the sync-pulse START CROSSING of the
// ~500kHz filtered signal, which lags the true (raw) sync edge by the
// single-pole IIR's step delay tau*ln(2) with tau = (1-alpha)/alpha = 11.8
// samples = ~8.2 samples at the mid-pulse (-50%) threshold the porch-based
// level commit guarantees. All profile windows (burst / porch / active)
// are measured from the TRUE sync start, so every window position shifts
// by this constant (rate-independent: the filter runs per sample). Without
// the compensation the burst window starts ~8 samples into the burst
// (measured amp 586/563 vs the true 640) and the porch window's upper edge
// overlaps the active area (measured: the 82 IRE marker bar polluting every
// line's porch mean by ~+200 counts). The per-window +/-1/2 trims absorb
// the residual sub-sample quantization.
#define CVBS_SYNC_EDGE_DELAY_SAMPLES 8

// H-EDGE REFINEMENT (real MS2130 NTSC bars, 2026-11-14, measured offline on
// a raw dump): the sync slicer crosses the single-pole ~500 kHz filtered
// edge (tau 11.8 samples) at a threshold that sits at the committed
// tip/blank midpoint plus the latest porch clamp. After each vertical
// interval the AC-coupling sag shifts the baseline AND the sync depth (-6%),
// the clamp is stale (broad lines fail its gate), and the threshold sits
// well off the pulse's own midpoint - where it crosses a tau-11.8 edge then
// moves by up to ~16 samples (0.4 us at 40 MSPS), decaying over ~100 lines:
// every field's top bent, the two fields' edges disagreed (jagged verticals
// in the weave) and the vectorscope's line-delay comb mixed misaligned
// lines. Re-measured at each pulse's OWN 50% point (its tip vs its front
// porch, on lightly smoothed raw samples) the same capture's H edges run
// 0.04-sample rms line to line and 1.4 samples p2p over the field (vs 0.34
// and 21). Each classified H sync is re-timed that way and mapped back to
// the edge convention every window uses: edge = TRUE sync start (the raw
// 50% crossing) + CVBS_SYNC_EDGE_DELAY_SAMPLES, so `edge - delay` lands on
// the real sync start exactly instead of wherever the threshold sat.
// Measured (offline harness, 4fsc, line-to-line rms / field p2p samples):
// MS2130 NTSC 6.0 / 15.6 -> 0.007 / 0.025; Test Gen 0.70 / 5.5 -> 0.15 /
// 0.37.
#define CVBS_H_RING 8192          // == sizeof h_ring; > 2 PAL lines + a line
static bool g_cvbs_h_refine = true;   // Tests compare against the slicer edge

// SUB-SAMPLE LINE PLACEMENT. A line wraps on a WHOLE sample (the first sample
// with phase >= period), so the line buffer starts 0..1 sample after the true
// line origin, and the pixel loop used to read buffer index k as line position
// k. At the panel's ~4x-fsc decode rate (14.3 / 17.9 MHz) one sample is ~one
// output pixel, and the fraction walks with the non-integer line length
// (908.84 samples NTSC, 1145.6 PAL): measured on an analytic composite with
// exact timing, every vertical edge sawtoothed -0.13 px per line with a
// ~0.9 px snap back (1 px p2p, every system). At decode time the PLL phase is
// (next sample - this line's snapped sync origin), so phase - buffer_count
// is the buffer's measured offset from its OWN sync edge (the wrap fraction
// plus any period-prediction residual); the pixel loop samples position
// x - offset (linear on the luma-filtered line, fractional prefix-sum bounds
// on the colour path).
static bool g_cvbs_subsample_line = true;   // Tests compare against whole-sample

// PICTURE CHROMA CHAIN: the composite vectorscope's front end
// (cvbs_vscope_ll_line) ahead of the picture's burst-locked quadrature
// demod - a line-delay comb (NTSC 1 line, PAL 2 lines; luma cancels on
// vertically uniform content, chroma inverts over the delay) then a
// two-stage half-cycle bandpass. The demod window used to see the raw
// composite, so a luma STEP inside the 2-cycle window correlated with the
// carrier at the carrier's absolute phase while the burst reference turns
// 180 deg (NTSC) / 270 deg (PAL) per line: every colour transition decoded
// with alternating hue fringes and a 2-line zigzag (~1 px PAL, ~0.5 px
// NTSC on the Test Gen bars, the same on the real MS2130 SMPTE capture).
// The burst goes through the same chain, so the burst-referenced gain
// cancels the chain's gain. Luma keeps the raw line's box mean.
static bool g_cvbs_pic_comb = true;   // Tests compare against bandpass alone
// The generic pixel loop's vector path (cvbs_pixels4: PAL / SECAM / gray
// lines, four pixels per AVX2 vector). Off = the scalar loop for every pixel.
// Tests clear this to run the plain C loops, as a CPU without AVX2 does,
// and compare the two (see cvbs_vector_supported).
static bool g_cvbs_vector = true;
#define CVBS_H_REFINE_OFFSET ((double)CVBS_SYNC_EDGE_DELAY_SAMPLES)

static double cvbs_h_box(const int16_t *ring, int64_t k, int h) {
    double s = 0.0;
    for (int64_t j = k - h; j <= k + h; j++) s += ring[j & (CVBS_H_RING - 1)];
    return s / (double)(2 * h + 1);
}

// FIELD PERIOD for Auto system detection (the composite vectorscope), from
// the vertical interval's BROAD pulses on a slicer of its own: tip = a
// peak-hold minimum leaking up 1% of the span per line, peak = a peak-hold
// maximum leaking down 0.2% per line, slice at tip + 15% of the span (mid
// sync for a full-range picture, inside the sync on a black one). The
// decoder's own slicer cannot be used: run on the WRONG standard its level
// commit reads the "porch" inside the active picture (PAL windows on an
// NTSC line) and the slicing level lands in the picture - measured 2026-11-14
// on NTSC bars into a PAL decoder: ~100k junk sub-microsecond pulses in 2 s,
// broads 24-28 us but rarely at clean half-line cadence, Auto starved.
// Only the vertical interval puts two broad (19-36 us) pulses half a line
// (28-36 us) apart; a train starts at the first such pair after >= 8 lines
// without one, timed from the pair's first broad; one field = train start
// to train start.
static void cvbs_field_broad(cvbs_vsync_state_t *vs, size_t pos, double rate_hz) {
    double dt_us = vs->fp_last_broad
        ? (double)(pos - vs->fp_last_broad) / rate_hz * 1e6 : 1e9;
    if (dt_us > 28.0 && dt_us < 36.0) {
        if (vs->fp_pair_pos == 0 ||
            (double)(pos - vs->fp_pair_pos) / rate_hz * 1e6 > 8.0 * 64.0) {
            size_t train = vs->fp_last_broad;       // The pair's first broad
            if (vs->broad_train_pos && train > vs->broad_train_pos) {
                vs->last_field_us = (double)(train - vs->broad_train_pos) / rate_hz * 1e6;
                vs->field_measures++;
            }
            vs->broad_train_pos = train;
        }
        vs->fp_pair_pos = pos;
    }
    vs->fp_last_broad = pos;
}

static inline void cvbs_field_detect(cvbs_vsync_state_t *vs, double fv, size_t pos,
                                     double rate_hz, double leak_per_sample) {
    if (!vs->fp_init) {
        vs->fp_tip = vs->fp_peak = fv;
        vs->fp_init = true;
    }
    double span = vs->fp_peak - vs->fp_tip;
    if (fv < vs->fp_tip) vs->fp_tip = fv; else vs->fp_tip += span * leak_per_sample;
    if (fv > vs->fp_peak) vs->fp_peak = fv; else vs->fp_peak -= span * leak_per_sample * 0.2;
    bool low = fv < vs->fp_tip + 0.15 * span;
    if (low && !vs->fp_in_low) {
        vs->fp_in_low = true;
        vs->fp_low_start = pos;
    } else if (!low && vs->fp_in_low) {
        vs->fp_in_low = false;
        double w_us = (double)(pos - vs->fp_low_start) / rate_hz * 1e6;
        if (w_us >= 19.0 && w_us <= 36.0) cvbs_field_broad(vs, vs->fp_low_start, rate_hz);
    }
}

// Diagnostics (tests): count and summed shift of the refined edges.
static uint64_t g_h_refine_count;
static double g_h_refine_shift_sum;

// `now` = one past the newest stored sample's global index.
static bool cvbs_refine_h_edge(const cvbs_vsync_state_t *vs, double rate_hz,
                               int64_t now, double start_sub, double *out) {
    const double us = rate_hz / 1e6;
    int hw = (int)lrint(0.1 * us);
    if (hw < 1) hw = 1;
    double e = start_sub - CVBS_H_REFINE_OFFSET;    // Raw-domain estimate
    for (int it = 0; it < 2; it++) {
        int64_t p0 = llrint(e - 1.0 * us), p1 = llrint(e - 0.35 * us);
        int64_t t0 = llrint(e + 1.0 * us), t1 = llrint(e + 3.0 * us);
        int64_t s0 = llrint(e - 0.6 * us), s1 = llrint(e + 0.6 * us);
        int64_t lo = (p0 < s0 - hw ? p0 : s0 - hw);
        int64_t hi = (t1 > s1 + 1 + hw ? t1 : s1 + 1 + hw);
        if (lo < 0 || hi >= now || now - lo > CVBS_H_RING) return false;
        if (p1 <= p0 || t1 <= t0) return false;
        double porch = 0.0, tip = 0.0;
        for (int64_t k = p0; k < p1; k++) porch += vs->h_ring[k & (CVBS_H_RING - 1)];
        for (int64_t k = t0; k < t1; k++) tip += vs->h_ring[k & (CVBS_H_RING - 1)];
        porch /= (double)(p1 - p0);
        tip /= (double)(t1 - t0);
        if (porch - tip < 8.0) return false;
        double mid = 0.5 * (porch + tip);
        bool found = false;
        double a = cvbs_h_box(vs->h_ring, s0, hw);
        for (int64_t k = s0; k < s1; k++) {
            double b = cvbs_h_box(vs->h_ring, k + 1, hw);
            if (a >= mid && b < mid) {
                e = (double)k + (a - mid) / (a - b);
                found = true;
                break;
            }
            a = b;
        }
        if (!found) return false;
    }
    *out = e + CVBS_H_REFINE_OFFSET;
    g_h_refine_count++;
    g_h_refine_shift_sum += *out - start_sub;
    return true;
}

//============================================================================
// SECAM FM chroma (backlog item 4)
//============================================================================
// The tbc-tools secamdecoder pipeline (libchromadec v0.1.0 parameters - the
// vapoursynth-analog SECAM decoder) ported to the GUI's streaming real-time
// per-line decode. Reference: tbc-tools/src/tbc-chroma-decoder/
// secamdecoder.cpp + the 2026-10-15/18 port notes there. Everything the
// reference does per FIELD in the block-FFT domain runs here per LINE in the
// time domain inside the real-time budget contract:
//  - The chroma band x bell (cloche) mask becomes a real 41-tap windowed-sinc
//    low-pass on the mixed-down signal (the pre-port tbc-tools decoder's own
//    band choice, which the user ran for years) followed by the linearised
//    cloche: F = f/c - c/f = 2*fb/c + O(x^2), |x| <= 0.14 over the block, so
//    the bell's first-order networks are exact two-tap complex derivative
//    sections (< 0.5% error across the +-156 kHz carrier pair, < 3% at the
//    +-580 kHz skirt; the numeric match is a harness contract).
//  - The bell-free porch path is the SAME low-pass output taken before the
//    cloche (the reference's separate band-only mask, for free).
//  - The discriminator is the reference's 9-tap maximally-flat central
//    difference on the mixed-down analytic signal: the exact phase
//    derivative Im(conj(a)*a')/|a|^2.
//  - Field calibration (cluster medians + the EXACT 10*fH pair-split lock +
//    the separation/sanity gates + last-good reuse + recentre) commits at
//    each field boundary from the PREVIOUS field's porch ring - ONE FIELD
//    BEHIND, the reference's own last-good semantics in a live stream.
//  - Identification: the porch parity vote with the reference's ladder
//    (bottles cross-check on the early VBI lines, content-median fallback,
//    >= 0.75 / >= 4-row gates).
//  - Per-line rest: THIS line's own porch median (the reference's rowZero,
//    causal - future lines do not exist in a live stream).
//  - Click concealment ("SECAM fire"): the reference's envelope-dip +
//    noise-adaptive deviation-overshoot detection; short spans interpolate,
//    wider spans borrow row-2 (the previous same-component line, in the
//    ring). Deviation rails run BEFORE de-emphasis like the reference.
//  - De-emphasis: the reference's COMPLEX inverseLf mask - the exact causal
//    lead-lag (1 + j f/(3 f1))/(1 + j f/f1) WITH ITS PHASE, applied per
//    field with overlap-save so the state runs continuously down the field.
//    The streaming port is the same network as a CAUSAL first-order
//    bilinear IIR at the decimated rate with its state carried across
//    lines. (The first port realized it as a zero-phase symmetric FIR
//    reset per line - wrong on both counts: magnitude-only, and no
//    continuity. Measured on the bars fixture: the symmetrised kernel put
//    half its energy into the FUTURE, bleeding each bar into its neighbours
//    by up to 26% at the bar centres, and the phase could never cancel the
//    encoder pre-correction's.) The reference's 1.6/1.9 MHz colour-diff
//    LPF is subsumed by the decimation's +-1.107 MHz Nyquist (documented
//    streaming adaptation).
//  - The one-line hold is causal (row-2, a real SECAM delay line) instead
//    of the offline bidirectional fill.
// U/V handoff: the pixel loop's normalized pair maps straight from the
// demodulated deviations: u01 = D'B/(1.505*2.032062),
// v01 = -D'R/(1.902*1.139883) - the reference's verified matrix constants.

// Parameters VERBATIM from the reference (the guard pins them):
#define CVBS_SECAM_FOB_HZ        4250000.0  // D'b rest carrier (272 fH)
#define CVBS_SECAM_FOR_HZ        4406250.0  // D'r rest carrier (282 fH)
#define CVBS_SECAM_DEV_DB_HZ     230000.0   // nominal deviation for D'B = 1
#define CVBS_SECAM_DEV_DR_HZ     280000.0   // nominal deviation for D'R = 1
#define CVBS_SECAM_DB_SCALE      1.505      // D'B = +1.505 (E'B - E'Y)
#define CVBS_SECAM_DR_SCALE      (-1.902)   // D'R = -1.902 (E'R - E'Y)
#define CVBS_SECAM_BELL_CENTRE_HZ 4286000.0 // HF pre-correction f0
#define CVBS_SECAM_LF_BREAK_HZ   85000.0    // LF pre-correction f1
#define CVBS_SECAM_BAND_FLAT_HZ  450000.0   // combined band: flat off centre
#define CVBS_SECAM_BAND_STOP_HZ  580000.0   // combined band: stop
#define CVBS_SECAM_CAL_MIN_ROWS      8
#define CVBS_SECAM_CAL_MIN_SEP_HZ    90000.0
#define CVBS_SECAM_CAL_MAX_SEP_HZ    230000.0
#define CVBS_SECAM_CAL_MAX_OFFSET_HZ 350000.0
#define CVBS_SECAM_RECENTRE_HZ       10000.0
#define CVBS_SECAM_PAIR_SPLIT_HZ     78125.0  // EXACT: the pair is 10*fH apart
#define CVBS_SECAM_KILLER_RATIO      0.25
#define CVBS_SECAM_DEV_DB_LO   (-350000.0 / 230000.0)
#define CVBS_SECAM_DEV_DB_HI   ( 506000.0 / 230000.0)
#define CVBS_SECAM_DEV_DR_LO   (-506000.0 / 280000.0)
#define CVBS_SECAM_DEV_DR_HI   ( 350000.0 / 280000.0)
#define CVBS_SECAM_LP_PASS_HZ  1600000.0   // reference colour-diff LPF pass
#define CVBS_SECAM_LP_STOP_HZ  1950000.0   // reference colour-diff LPF stop
// Streaming adaptations (documented above):
// The decimation is RATE-RELATIVE: decim = round(rate / 2214771) (the
// 4fsc/8 target), so the decimated rate is always ~2.21 MHz and the
// downstream constants (discriminator exactness, the cloche, the
// de-emphasis FIR - all designed at fs_dec) stay valid at ANY input rate
// (the panel's 4fsc path, the direct 40 MSPS path, self-calibrated rates).
#define CVBS_SECAM_DECIM_TARGET_HZ 2214771.0 // 4x-fsc PAL / 8
#define CVBS_SECAM_DECIM_MIN   4
#define CVBS_SECAM_FIR_TAPS_REF 41          // band taps at the 4fsc reference
#define CVBS_SECAM_RATE_REF_HZ 17734475.0   // 4x-fsc PAL (the design point)
#define CVBS_SECAM_FIR_TAPS_MAX 127        // band tap ceiling (array size)
// De-emphasis is a causal first-order bilinear IIR at the decimated rate
// (no design constants: the coefficients derive directly from
// CVBS_SECAM_LF_BREAK_HZ in cvbs_secam_build_filters).
#define CVBS_SECAM_U_SCALE (1.0 / (1.505 * 2.032062))  // D'B -> u01
#define CVBS_SECAM_V_SCALE (-1.0 / (1.902 * 1.139883)) // D'R -> v01 (sign folded)
#define CVBS_SECAM_CLICK_LEVEL  1.0         // concealment level (reference default)
#define CVBS_SECAM_PORCH_TAIL_HZ_GATE 78125.0 // porch median plausibility vs pair

// Vector kernels: x86 built with GCC or clang gets AVX2 versions of the hot
// loops, compiled by function attribute and chosen at run time
// (cvbs_vector_supported). Every other target (ARM, MSVC) runs the
// plain C loops beside them, which stay the reference the harness compares
// against. -DCVBS_AVX2=0 compiles an x86 build the way those targets do.
#ifndef CVBS_AVX2
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#define CVBS_AVX2 1
#else
#define CVBS_AVX2 0
#endif
#endif
#if CVBS_AVX2
#include <immintrin.h>
#define CVBS_AVX2_TARGET __attribute__((target("avx2,no-fma")))
#endif
static bool cvbs_vector_supported(void);
// Tests clear this to run the luma notch in its reference form.
static bool g_cvbs_secam_notch_ahead = true;

// Discriminator taps: maximally-flat central difference (K=4), the
// reference's exact coefficients.
static const double g_secam_diff_taps[9] = {
    -1.0/280.0, 4.0/105.0, -1.0/5.0, 4.0/5.0, 0.0,
    -4.0/5.0, 1.0/5.0, -4.0/105.0, 1.0/280.0
};

// Per-line scratch (display-thread-owned, like g_filtered_line):
static double g_secam_mix_re[FILTERED_LINE_MAX];     // mixed-down full rate
static double g_secam_mix_im[FILTERED_LINE_MAX];
// Mix-down carrier e^{-jwk}, kept between lines. Its key is the block centre
// (moves at a field commit) and the filter set (g_secam_coeffs_gen), whose
// rate the table steps at: never the per-line rate, which the self-
// calibration keeps refining (see cvbs_secam_decode_line).
static double g_secam_car_re[FILTERED_LINE_MAX];     // cos(w k)
static double g_secam_car_im[FILTERED_LINE_MAX];     // -sin(w k)
static double g_secam_car_centre = 0.0;              // block centre the table was built for, Hz
static unsigned g_secam_car_gen = 0;                 // filter set it was built for (0: no table yet)
static int    g_secam_car_n = 0;                     // entries built
static unsigned g_secam_car_builds = 0;              // times built (tests read this)
static double g_secam_lpre[CVBS_SECAM_MAX_DEC];      // band-only analytic (porch path)
static double g_secam_lpim[CVBS_SECAM_MAX_DEC];
static double g_secam_env[CVBS_SECAM_MAX_DEC];       // its envelope (bell-free)
static double g_secam_ire[CVBS_SECAM_MAX_DEC];       // band x bell analytic
static double g_secam_iim[CVBS_SECAM_MAX_DEC];
static double g_secam_f[CVBS_SECAM_MAX_DEC];         // discriminated Hz (bell path)
static double g_secam_fref[CVBS_SECAM_MAX_DEC];      // discriminated Hz (bell-free: porch/ident)
static double g_secam_demod[CVBS_SECAM_MAX_DEC];     // deviation in D'x units
static double g_secam_final[CVBS_SECAM_MAX_DEC];     // post de-emphasis D'x (IRE fractions)
static float  g_secam_u[CVBS_SECAM_MAX_DEC];         // pixel-loop u01 per dec sample
static float  g_secam_v[CVBS_SECAM_MAX_DEC];
static double g_secam_porch_f[40];                   // porch window fInst (median)
static float  g_secam_adv[CVBS_SECAM_MAX_DEC];       // Advanced vectorscope: own component

// The last decoded line's identification and porch measurement, for the
// Advanced (transmitted) SECAM vectorscope (set by cvbs_secam_decode_line).
static struct {
    bool is_red;          // This line carries D'R (else D'B)
    bool ident_decisive;  // The porch sat within 40 kHz of exactly one carrier
    bool porch_ok;
    double porch_freq;    // Bell-free porch median, Hz
    double porch_env;     // Bell-free porch envelope (analytic magnitude)
    double zero;          // This line's rest (the demod's reference), Hz
    double field_zero;    // The field-tracked rest for this component, Hz
    double killer;        // Colour-killer envelope level
    int a0, a1;           // Active window, decimated samples
    int p0, p1;           // Porch window, decimated samples
} g_secam_line;

// Rate-relative decimation state (set by cvbs_secam_build_filters; the
// pixel loop and the porch windows read these):
static int g_secam_decim = 8;        // decimation factor for the current rate
static int g_secam_lp_taps = 41;     // band FIR tap count for the current rate
static int g_secam_dec_count = 0;    // the last line's decimated sample count

// The one-line-hold rings and the de-emphasis IIR state live per decoder
// (cvbs_secam_state_t); a filter rebuild bumps this generation and each
// decoder clears its own carried state when it next sees the new value.
static unsigned g_secam_coeffs_gen = 0;

static void cvbs_secam_bell_apply(int dec_count);

// Filter cache: the coefficients depend on (rate, block centre); rebuilt
// lazily when either moves past the recentre threshold.
static bool g_secam_coeffs_valid = false;
static double g_secam_coeffs_rate = 0.0;
static double g_secam_coeffs_centre = 0.0;
static double g_secam_lp[CVBS_SECAM_FIR_TAPS_MAX];    // band low-pass (real, symmetric)
// De-emphasis causal lead-lag IIR: coefficients (built at the decimated
// rate) + the CARRIED STATE - continuous across lines and fields like the
// reference's flat per-field overlap-save buffer; reset only on a filter
// rebuild (rate/centre move), where the state re-enters from the
// porch-zero rest and settles within the sync/porch region.
static double g_secam_deemph_b0, g_secam_deemph_b1, g_secam_deemph_a1;
// Cloche (see cvbs_secam_bell_apply): the reference bell factored about
// the mix-down (block) centre into C * (1 + j n~ fb)/(1 + j d~ fb) and
// bilinear-mapped to a complex one-pole/one-zero section (12 real mults
// per decimated sample). All complex coefficients stored re/im, pre-divided
// by the denominator's a0.
static double  g_secam_bell_b0_re, g_secam_bell_b0_im;  // numerator z^0 coeff
static double  g_secam_bell_b1_re, g_secam_bell_b1_im;  // numerator z^-1 coeff
static double  g_secam_bell_a1_re, g_secam_bell_a1_im;  // denominator z^-1 coeff
static double  g_secam_notch_b0, g_secam_notch_b1, g_secam_notch_b2; // luma notch
static double  g_secam_notch_a1, g_secam_notch_a2;

// Windowed-sinc symmetric low-pass: pass flat to pass_hz, -6 dB at cut_hz,
// Hamming window (the pre-port tbc-tools decoder's own band model).
static void cvbs_secam_design_lowpass(double *taps, int ntaps,
                                      double cut_hz, double rate) {
    const int M = ntaps - 1;
    const double fc = cut_hz / rate;   // normalized (cycles/sample)
    for (int n = 0; n < ntaps; n++) {
        double m = (double)(n - M / 2);
        double sinc = (m == 0.0) ? 2.0 * fc
                                 : sin(2.0 * M_PI * fc * m) / (M_PI * m);
        double w = 0.54 - 0.46 * cos(2.0 * M_PI * (double)n / (double)M);
        taps[n] = sinc * w;
    }
}

// (Re)build the SECAM filter set for the current rate + locked block
// centre. Called lazily from the line decode when (rate, centre) moved.
static void cvbs_secam_build_filters(double rate, double block_centre_hz) {
    // Rate-relative decimation + band tap scaling: the decimated rate is
    // pinned at ~2.21 MHz (the 4fsc/8 design point) so the downstream
    // constants hold at any input rate, and the band FIR's ABSOLUTE
    // transition scales its tap count with the rate (41 taps at the 4fsc
    // reference, 93 at 40 MSPS) - a fixed 41 taps at 40 MSPS left skirts
    // 2.3x too wide and the picture demod railed on leaked luma.
    g_secam_decim = (int)(rate / CVBS_SECAM_DECIM_TARGET_HZ + 0.5);
    if (g_secam_decim < CVBS_SECAM_DECIM_MIN) g_secam_decim = CVBS_SECAM_DECIM_MIN;
    g_secam_lp_taps = (int)(CVBS_SECAM_FIR_TAPS_REF * rate
                             / CVBS_SECAM_RATE_REF_HZ + 0.5);
    if (g_secam_lp_taps < CVBS_SECAM_FIR_TAPS_REF)
        g_secam_lp_taps = CVBS_SECAM_FIR_TAPS_REF;
    if (g_secam_lp_taps > CVBS_SECAM_FIR_TAPS_MAX)
        g_secam_lp_taps = CVBS_SECAM_FIR_TAPS_MAX;
    if (g_secam_lp_taps % 2 == 0) g_secam_lp_taps++;   // odd (symmetric)

    // Band low-pass on the mixed-down FULL-RATE signal: flat over the
    // +-450 kHz excursion band, -6 dB at ~500 kHz, Hamming skirts (the
    // pre-port tbc-tools band model: soft skirts, proven on real tape).
    cvbs_secam_design_lowpass(g_secam_lp, g_secam_lp_taps,
                              0.5 * (CVBS_SECAM_BAND_FLAT_HZ
                                     + CVBS_SECAM_BAND_STOP_HZ), rate);

    // Every decoder clears its one-line hold and de-emphasis state on any
    // rebuild (rate/centre change: the hold would bridge across a
    // discontinuity) - see the generation check in cvbs_secam_decode_line.
    g_secam_coeffs_gen++;

    // Cloche factors: the reference bell A(f) = (1 + j1.26 F)/(1 + j16 F),
    // F = f/c_bell - c_bell/f, at the TRUE frequency f. After mix-down by
    // the BLOCK centre f0 (which differs from the bell centre c_bell by
    // ~42 kHz), fb maps to f = f0 + fb and
    //   F = F0 + slope*fb + O(fb^2),
    //   F0 = f0/c - c/f0   (NONZERO - the naive F ~ 2*fb/f0 misses it),
    //   slope = 1/c + c/f0^2.
    // Both first-order networks factor exactly:
    //   A(fb) = C * (1 + j n~ fb) / (1 + j d~ fb),
    //   C = (1+j kn)/(1+j kd) (the bell at the block centre),
    //   n~ = n1/(1+j kn), d~ = d1/(1+j kd)  (both complex).
    // Bilinear map of the whole thing (s = 2 fs (1-z^-1)/(1+z^-1), fb =
    // s/(j 2 pi)): the (1+z^-1) factors cancel and
    //   A(z) = C * [(1+gn) + (1-gn) z^-1] / [(1+gd) + (1-gd) z^-1],
    //   gn = n~/(pi fs_dec), gd = d~/(pi fs_dec).
    // A complex one-pole/one-zero section (12 real mults per decimated
    // sample after folding 1/a0 in). The bilinear's digital response is
    // the exact analog factorisation at the pre-warped frequency
    // (2 tan(w/2) instead of w) - the remaining error vs the reference is
    // the F-linearisation (quadratic in fb) plus the warp, BOTH small at
    // the carriers and growing toward the skirt. MEASURED envelope
    // (Python replication of the exact constants): carriers (|fb| <=
    // 100 kHz) ~0.7%, deviation (<=350 kHz) ~5%, skirt (<=580 kHz) ~17%.
    {
        double fs_dec = rate / (double)g_secam_decim;
        double c_bell = CVBS_SECAM_BELL_CENTRE_HZ;
        double f0 = block_centre_hz;
        double F0 = f0 / c_bell - c_bell / f0;
        double slope = 1.0 / c_bell + c_bell / (f0 * f0);
        double kn = 1.26 * F0;
        double kd = 16.0 * F0;
        double n1 = 1.26 * slope;
        double d1 = 16.0 * slope;
        // C = (1 + j kn)/(1 + j kd)
        double dd = 1.0 + kd * kd;
        double c_re = (1.0 + kn * kd) / dd;
        double c_im = (kn - kd) / dd;
        // n~ = n1(1 - j kn)/(1 + kn^2)
        double nn = 1.0 + kn * kn;
        double tn_re = n1 / nn;
        double tn_im = -n1 * kn / nn;
        // d~ = d1(1 - j kd)/(1 + kd^2)
        double td_re = d1 / dd;
        double td_im = -d1 * kd / dd;
        // gn = n~ * fs / pi, gd = d~ * fs / pi  (DIMENSIONLESS: n~ has
        // seconds, from the fb = s/(j 2 pi) substitution - the first-order
        // section is (1 + (n~/2pi) s) and s = 2 fs (1-z^-1)/(1+z^-1), so
        // multiplying through by (1+z^-1) gives the coefficient n~ fs/pi.
        // An inverted 1/(pi fs) here collapsed the bell to the flat
        // constant and failed the numeric match at 37%/178%/303%.)
        double gsc = fs_dec / M_PI;
        double gn_re = tn_re * gsc, gn_im = tn_im * gsc;
        double gd_re = td_re * gsc, gd_im = td_im * gsc;
        // Numerator: C * [(1+gn) + (1-gn) z^-1]; denominator a0 = 1+gd,
        // a1 = 1-gd. Fold 1/a0 into everything.
        double an0_re = 1.0 + gn_re, an0_im = gn_im;
        double an1_re = 1.0 - gn_re, an1_im = -gn_im;
        double ad0_re = 1.0 + gd_re, ad0_im = gd_im;
        double ad1_re = 1.0 - gd_re, ad1_im = -gd_im;
        // 1/(1+gd)
        double admag2 = ad0_re * ad0_re + ad0_im * ad0_im;
        double ia_re = ad0_re / admag2;
        double ia_im = -ad0_im / admag2;
        // b0 = C*(1+gn)/(1+gd), b1 = C*(1-gn)/(1+gd), a1 = (1-gd)/(1+gd)
        // (complex multiply + divide; all stored pre-folded)
        double m0_re = c_re * an0_re - c_im * an0_im;
        double m0_im = c_im * an0_re + c_re * an0_im;
        double m1_re = c_re * an1_re - c_im * an1_im;
        double m1_im = c_im * an1_re + c_re * an1_im;
        g_secam_bell_b0_re = m0_re * ia_re - m0_im * ia_im;
        g_secam_bell_b0_im = m0_im * ia_re + m0_re * ia_im;
        g_secam_bell_b1_re = m1_re * ia_re - m1_im * ia_im;
        g_secam_bell_b1_im = m1_im * ia_re + m1_re * ia_im;
        g_secam_bell_a1_re = ad1_re * ia_re - ad1_im * ia_im;
        g_secam_bell_a1_im = ad1_im * ia_re + ad1_re * ia_im;
    }

    // De-emphasis IIR at the decimated rate: the reference's COMPLEX
    // inverseLf mask - the causal lead-lag H(s) = (1 + s/wz)/(1 + s/wp),
    // wp = 2pi f1 (85 kHz pole), wz = 2pi 3f1 (255 kHz zero) - bilinear-
    //mapped, s = 2 fs (1-z^-1)/(1+z^-1):
    //   H(z) = [(1+kz) + (1-kz) z^-1] / [(1+kp) + (1-kp) z^-1],
    //   kz = 2 fs/(wz warp), kp = 2 fs/(wp warp).
    // The COMMON pre-warp factor is what makes this realizable: a plain
    // bilinear measured 2.4% worst across the deviation band (the warp
    // peaks MID-SHELF, not at the corners), pre-warping the corners
    // independently lands them exact but stretches the mid-shelf to 3.7%
    // and breaks the shelf ratio, and the geometric-centre match
    // (sqrt(f1*3f1) = 147 kHz) still left 2.0% at the 350 kHz band edge.
    // Matched at 220 kHz - the measured error curve's balance point - the
    // deviation band holds ~1.5% worst. The common factor keeps DC gain
    // (1) and the HF shelf ratio (wz/wp = 1/3) EXACT by construction (it
    // cancels in both). The causal state resets inline here, joining the
    // hold-ring clear above: a rebuild re-enters from the porch-zero rest.
    {
        double fs_dec = rate / (double)g_secam_decim;
        double wp = 2.0 * M_PI * CVBS_SECAM_LF_BREAK_HZ;
        double wz = 2.0 * M_PI * 3.0 * CVBS_SECAM_LF_BREAK_HZ;
        double f_match = 220000.0;
        double w_match = M_PI * f_match / fs_dec;
        double warp = (w_match > 1e-12 && w_match < M_PI / 2.0)
            ? tan(w_match) / w_match : 1.0;
        double kz = 2.0 * fs_dec / (wz * warp);
        double kp = 2.0 * fs_dec / (wp * warp);
        g_secam_deemph_b0 = (1.0 + kz) / (1.0 + kp);
        g_secam_deemph_b1 = (1.0 - kz) / (1.0 + kp);
        g_secam_deemph_a1 = (1.0 - kp) / (1.0 + kp);
    }

    // Luma notch (2nd-order, broad) at the block centre: removes the steady
    // subcarrier dot pattern from the SECAM luma path (the reference's
    // combined-input block-notch, streaming-cheap form).
    {
        double w0 = 2.0 * M_PI * block_centre_hz / rate;
        double r = 0.92;   // pole radius: notch width ~ +-300 kHz at 4fsc
        g_secam_notch_b0 = 1.0;
        g_secam_notch_b1 = -2.0 * cos(w0);
        g_secam_notch_b2 = 1.0;
        g_secam_notch_a1 = g_secam_notch_b1 * r;
        g_secam_notch_a2 = r * r;
        // Unity DC gain.
        // Normalized by the FULL DC gain H(1) = (b0+b1+b2)/(1+a1+a2):
        // normalizing only the numerator's b-sum left H(1) = 2.41 and
        // railed every line's luma white (the first bars run failed
        // all-white including the black bar).
        double num_dc = g_secam_notch_b0 + g_secam_notch_b1
                        + g_secam_notch_b2;
        double den_dc = 1.0 + g_secam_notch_a1 + g_secam_notch_a2;
        if (fabs(num_dc) > 1e-9 && fabs(den_dc) > 1e-9) {
            double scale = den_dc / num_dc;   // H(1) = 1 exactly
            g_secam_notch_b0 *= scale;
            g_secam_notch_b1 *= scale;
            g_secam_notch_b2 *= scale;
        }
    }

    g_secam_coeffs_rate = rate;
    g_secam_coeffs_centre = block_centre_hz;
    g_secam_coeffs_valid = true;
}

// In-place SECAM luma notch on the filtered line: the biquad
//   y[n] = t[n] - a1 y[n-1] - a2 y[n-2],  t[n] = b0 x[n] + b1 x[n-1] + b2 x[n-2].
// Evaluated directly (the reference form, last in the function), every
// sample waits on the one before it: 6 us per SECAM line at the panel rate
// (2026-12-17). Both fast forms are the same filter with the feedback moved
// further back, by multiplying numerator and denominator with the same
// polynomial.
#if CVBS_AVX2
// Four samples per vector. With D(z) = 1 + a1 z^-1 + a2 z^-2:
//   D(z) D(-z)                 = 1 + p z^-2 + q z^-4,   p = 2 a2 - a1^2, q = a2^2
//   (that) (1 - p z^-2 + q z^-4) = 1 + P z^-4 + Q z^-8, P = 2 q - p^2,   Q = q^2
// so y[n] = u[n] - P y[n-4] - Q y[n-8], with u the input through the 9-tap
// numerator g = N(z) D(-z) (1 - p z^-2 + q z^-4). The added poles sit on the
// original pole radius, so their cancellation is numerically safe at any
// notch frequency. The start state is the reference's: input and output
// held at the first sample (exact for the unity DC gain the design sets).
static double g_secam_notch_x[FILTERED_LINE_MAX + 8];
CVBS_AVX2_TARGET static void cvbs_secam_notch_line_avx2(int16_t *line, int n) {
    const double a1 = g_secam_notch_a1, a2 = g_secam_notch_a2;
    const double p = 2.0 * a2 - a1 * a1, q = a2 * a2;
    const double P = 2.0 * q - p * p, Q = q * q;
    const double nb[3] = { g_secam_notch_b0, g_secam_notch_b1, g_secam_notch_b2 };
    const double dm[3] = { 1.0, -a1, a2 };
    const double d2[5] = { 1.0, 0.0, -p, 0.0, q };
    double nd[5] = { 0.0 }, g[9] = { 0.0 };
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) nd[i + j] += nb[i] * dm[j];
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 5; j++) g[i + j] += nd[i] * d2[j];

    double *x = g_secam_notch_x;
    const double first = (double)line[0];
    for (int k = 0; k < 8; k++) x[k] = first;
    int i = 0;
    for (; i + 4 <= n; i += 4)
        _mm256_storeu_pd(x + 8 + i,
                         _mm256_cvtepi32_pd(_mm_cvtepi16_epi32(_mm_loadl_epi64((const __m128i *)(line + i)))));
    for (; i < n; i++) x[8 + i] = (double)line[i];

    __m256d gk[9];
    for (int k = 0; k < 9; k++) gk[k] = _mm256_set1_pd(g[k]);
    const __m256d vP = _mm256_set1_pd(P), vQ = _mm256_set1_pd(Q);
    const __m256d lo = _mm256_set1_pd(-32768.0), hi = _mm256_set1_pd(32767.0);
    const __m256d sign = _mm256_set1_pd(-0.0), half = _mm256_set1_pd(0.5);
    __m256d y4 = _mm256_set1_pd(first), y8 = y4;   // y[n-4..n-1], y[n-8..n-5]
    for (i = 0; i + 4 <= n; i += 4) {
        const double *xi = x + 8 + i;
        __m256d u = _mm256_mul_pd(gk[0], _mm256_loadu_pd(xi));
        for (int k = 1; k < 9; k++) u = _mm256_add_pd(u, _mm256_mul_pd(gk[k], _mm256_loadu_pd(xi - k)));
        __m256d y = _mm256_sub_pd(_mm256_sub_pd(u, _mm256_mul_pd(vQ, y8)), _mm256_mul_pd(vP, y4));
        y8 = y4;
        y4 = y;
        // Clamp, then round half away from zero by add-and-truncate, like
        // the reference.
        y = _mm256_min_pd(_mm256_max_pd(y, lo), hi);
        y = _mm256_add_pd(y, _mm256_or_pd(_mm256_and_pd(y, sign), half));
        const __m128i v = _mm256_cvttpd_epi32(y);
        _mm_storel_epi64((__m128i *)(line + i), _mm_packs_epi32(v, v));
    }
    double h4[4], h8[4];
    _mm256_storeu_pd(h4, y4);
    _mm256_storeu_pd(h8, y8);
    for (int j = 0; i < n; i++, j++) {
        double u = 0.0;
        for (int k = 0; k < 9; k++) u += g[k] * x[8 + i - k];
        double y0 = u - Q * h8[j] - P * h4[j];
        if (y0 > 32767.0) y0 = 32767.0;
        if (y0 < -32768.0) y0 = -32768.0;
        line[i] = (int16_t)(y0 + (y0 >= 0.0 ? 0.5 : -0.5));
    }
}
#endif

static void cvbs_secam_notch_line(int16_t *line, int n) {
    const double b0 = g_secam_notch_b0, b1 = g_secam_notch_b1, b2 = g_secam_notch_b2;
    const double a1 = g_secam_notch_a1, a2 = g_secam_notch_a2;
    // Both fast forms start from "everything before the line sat at its
    // first sample", which is the reference's start state only at unity DC
    // gain.
    const bool unity_dc = fabs((b0 + b1 + b2) - (1.0 + a1 + a2)) < 1e-9;
#if CVBS_AVX2
    if (g_cvbs_secam_notch_ahead && unity_dc && n >= 8 && n <= FILTERED_LINE_MAX &&
        cvbs_vector_supported()) {
        cvbs_secam_notch_line_avx2(line, n);
        return;
    }
#endif
    double x1 = line[0], x2 = line[0];
    double y1 = line[0], y2 = line[0];
    if (g_cvbs_secam_notch_ahead && unity_dc && fabs(a1) < 0.5) {
        // Plain C, two steps ahead: substituting y[n-1] gives
        //   y[n] = t[n] - a1 t[n-1] + (a1^2 - a2) y[n-2] + a1 a2 y[n-3].
        // This adds a pole at z = a1, safe to cancel only while |a1| is well
        // inside the unit circle (-0.12 at the panel's 17.9 MSPS); other
        // rates keep the reference form.
        const double c2 = a1 * a1 - a2, c3 = a1 * a2;
        double y3 = line[0];
        double t1 = y1 + a1 * y2 + a2 * y3;   // t[-1] of the held start state
        for (int i = 0; i < n; i++) {
            double x0 = (double)line[i];
            double t0 = b0 * x0 + b1 * x1 + b2 * x2;
            double y0 = (t0 - a1 * t1 + c3 * y3) + c2 * y2;
            x2 = x1; x1 = x0; t1 = t0;
            y3 = y2; y2 = y1; y1 = y0;
            if (y0 > 32767.0) y0 = 32767.0;
            if (y0 < -32768.0) y0 = -32768.0;
            line[i] = (int16_t)(y0 + (y0 >= 0.0 ? 0.5 : -0.5));
        }
        return;
    }
    for (int i = 0; i < n; i++) {
        double x0 = (double)line[i];
        double y0 = b0 * x0 + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = x0;
        y2 = y1; y1 = y0;
        // Round half away from zero by add-and-truncate (no libm call per
        // sample; lrint was ~16 ns each = ~40 us per SECAM line).
        if (y0 > 32767.0) y0 = 32767.0;
        if (y0 < -32768.0) y0 = -32768.0;
        line[i] = (int16_t)(y0 + (y0 >= 0.0 ? 0.5 : -0.5));
    }
}

// Median of a double array: the element a full sort would leave at
// count / 2, found by selection (the array is left partly ordered). The
// per-line envelope median runs this over ~115 values; the insertion sort
// it replaced was 3.5 us of every SECAM line (2026-12-17).
static double cvbs_secam_median(double *v, int count) {
    if (count <= 0) return 0.0;
    const int k = count / 2;
    int lo = 0, hi = count - 1;
    while (lo < hi) {
        const double pivot = v[lo + (hi - lo) / 2];
        int i = lo, j = hi;
        while (i <= j) {
            while (v[i] < pivot) i++;
            while (v[j] > pivot) j--;
            if (i <= j) {
                double t = v[i];
                v[i] = v[j];
                v[j] = t;
                i++;
                j--;
            }
        }
        if (k <= j) hi = j;
        else if (k >= i) lo = i;
        else break;
    }
    return v[k];
}

// Band low-pass of one decimated output: the taps against the mixed-down
// line, both components.
#if CVBS_AVX2
CVBS_AVX2_TARGET static void cvbs_secam_band_fir_avx2(const double *re, const double *im, const double *taps,
                                                      int ntaps, double *out_re, double *out_im) {
    __m256d ar0 = _mm256_setzero_pd(), ar1 = ar0, ai0 = ar0, ai1 = ar0;
    int t = 0;
    for (; t + 8 <= ntaps; t += 8) {
        const __m256d k0 = _mm256_loadu_pd(taps + t), k1 = _mm256_loadu_pd(taps + t + 4);
        ar0 = _mm256_add_pd(ar0, _mm256_mul_pd(k0, _mm256_loadu_pd(re + t)));
        ar1 = _mm256_add_pd(ar1, _mm256_mul_pd(k1, _mm256_loadu_pd(re + t + 4)));
        ai0 = _mm256_add_pd(ai0, _mm256_mul_pd(k0, _mm256_loadu_pd(im + t)));
        ai1 = _mm256_add_pd(ai1, _mm256_mul_pd(k1, _mm256_loadu_pd(im + t + 4)));
    }
    ar0 = _mm256_add_pd(ar0, ar1);
    ai0 = _mm256_add_pd(ai0, ai1);
    const __m128d r2 = _mm_add_pd(_mm256_castpd256_pd128(ar0), _mm256_extractf128_pd(ar0, 1));
    const __m128d i2 = _mm_add_pd(_mm256_castpd256_pd128(ai0), _mm256_extractf128_pd(ai0, 1));
    double ar = _mm_cvtsd_f64(_mm_add_sd(r2, _mm_unpackhi_pd(r2, r2)));
    double ai = _mm_cvtsd_f64(_mm_add_sd(i2, _mm_unpackhi_pd(i2, i2)));
    for (; t < ntaps; t++) {
        ar += taps[t] * re[t];
        ai += taps[t] * im[t];
    }
    *out_re = ar;
    *out_im = ai;
}
#endif

// FM discriminator over [i0, i1) of a decimated analytic line: the 9-tap
// maximally-flat central difference gives the phase derivative,
// f = centre + scale * Im(conj(a) a') / |a|^2. Edge-clamped; the reference
// form, and the line edges of the vector path.
static void cvbs_secam_discriminate_span(const double *re, const double *im, double *f, int i0, int i1,
                                         int count, double centre, double scale) {
    for (int i = i0; i < i1; i++) {
        double ar = re[i], ai = im[i];
        double mag2 = ar * ar + ai * ai;
        if (mag2 < 1e-9) {
            f[i] = centre;
            continue;
        }
        double dr = 0.0, di = 0.0;
        for (int m = -4; m <= 4; m++) {
            if (m == 0) continue;
            int j = i - m;
            if (j < 0) j = 0;
            if (j >= count) j = count - 1;
            double tap = g_secam_diff_taps[m + 4];
            dr += tap * re[j];
            di += tap * im[j];
        }
        // Im(conj(a) * a') = ar*di - ai*dr
        f[i] = centre + scale * (ar * di - ai * dr) / mag2;
    }
}

#if CVBS_AVX2
// The interior four at a time: the caller keeps i - 4 and i + 7 inside the
// line. Returns the first index not done.
CVBS_AVX2_TARGET static int cvbs_secam_discriminate4(const double *re, const double *im, double *f, int i, int end,
                                                     double centre, double scale) {
    const __m256d vcentre = _mm256_set1_pd(centre), vscale = _mm256_set1_pd(scale);
    const __m256d tiny = _mm256_set1_pd(1e-9);
    for (; i + 4 <= end; i += 4) {
        __m256d dr = _mm256_setzero_pd(), di = dr;
        for (int m = -4; m <= 4; m++) {
            if (m == 0) continue;
            const __m256d tap = _mm256_set1_pd(g_secam_diff_taps[m + 4]);
            dr = _mm256_add_pd(dr, _mm256_mul_pd(tap, _mm256_loadu_pd(re + i - m)));
            di = _mm256_add_pd(di, _mm256_mul_pd(tap, _mm256_loadu_pd(im + i - m)));
        }
        const __m256d ar = _mm256_loadu_pd(re + i), ai = _mm256_loadu_pd(im + i);
        const __m256d mag2 = _mm256_add_pd(_mm256_mul_pd(ar, ar), _mm256_mul_pd(ai, ai));
        const __m256d cross = _mm256_sub_pd(_mm256_mul_pd(ar, di), _mm256_mul_pd(ai, dr));
        const __m256d fv = _mm256_add_pd(vcentre, _mm256_div_pd(_mm256_mul_pd(vscale, cross), mag2));
        _mm256_storeu_pd(f + i, _mm256_blendv_pd(fv, vcentre, _mm256_cmp_pd(mag2, tiny, _CMP_LT_OQ)));
    }
    return i;
}
#endif

static void cvbs_secam_discriminate(const double *re, const double *im, double *f, int count,
                                    double centre, double scale) {
    int i = 0;
#if CVBS_AVX2
    if (count >= 16 && cvbs_vector_supported()) {
        cvbs_secam_discriminate_span(re, im, f, 0, 4, count, centre, scale);
        i = cvbs_secam_discriminate4(re, im, f, 4, count - 4, centre, scale);
    }
#endif
    cvbs_secam_discriminate_span(re, im, f, i, count, count, centre, scale);
}

// Field-boundary commit: vote the identification + lock the calibration
// from the PREVIOUS field's accumulators, then reset them for the new
// field. Called wherever the VBI machinery commits a new field.
static void cvbs_secam_field_commit(cvbs_decoder_t *decoder) {
    cvbs_secam_state_t *s = &decoder->secam;
    const double nominal_centre =
        0.5 * (CVBS_SECAM_FOB_HZ + CVBS_SECAM_FOR_HZ);

    // Median active-envelope over the recorded lines: the colour-killer and
    // ident envelope-gate reference for THIS field (locked at commit).
    {
        double envs[320];
        int ne = 0;
        for (int r = 0; r < s->rows && r < 320; r++) {
            if (s->centre_env[r] > 0.0) envs[ne++] = s->centre_env[r];
        }
        s->centre_env_median = cvbs_secam_median(envs, ne);
    }

    // Collect the valid porch frequencies (envelope over the killer gate
    // against the field's median active envelope).
    double valid_freqs[320];
    int nvalid = 0;
    for (int r = 0; r < s->rows && r < 320; r++) {
        if (s->row_valid[r]) valid_freqs[nvalid++] = s->porch_freq[r];
    }

    // Carrier calibration: split the porch medians into the two clusters,
    // take per-cluster medians, apply the separation + sanity gates, LOCK
    // the 10*fH split around the measured centre (BT.470: the pair sits
    // exactly 156.25 kHz apart in the sample clock; the medians locate the
    // centre but their split is skewed by porch ringing - the reference
    // measured ~178 kHz on combined input and it zeroed every neutral).
    bool calibrated = false;
    double fob = s->have_last_good ? s->last_good_fob : CVBS_SECAM_FOB_HZ;
    double for_ = s->have_last_good ? s->last_good_for : CVBS_SECAM_FOR_HZ;
    if (nvalid >= CVBS_SECAM_CAL_MIN_ROWS) {
        // valid_freqs is not sorted; sort a copy for the split-point scan.
        double sorted[320];
        memcpy(sorted, valid_freqs, (size_t)nvalid * sizeof(double));
        for (int i = 1; i < nvalid; i++) {
            double x = sorted[i];
            int j = i - 1;
            while (j >= 0 && sorted[j] > x) { sorted[j + 1] = sorted[j]; j--; }
            sorted[j + 1] = x;
        }
        const int half = nvalid / 2;
        const double low_median = sorted[half / 2];
        const double high_median =
            sorted[half + (nvalid - half) / 2];
        const double separation = high_median - low_median;
        if (separation > CVBS_SECAM_CAL_MIN_SEP_HZ
            && separation < CVBS_SECAM_CAL_MAX_SEP_HZ
            && fabs(low_median - CVBS_SECAM_FOB_HZ) <= CVBS_SECAM_CAL_MAX_OFFSET_HZ
            && fabs(high_median - CVBS_SECAM_FOR_HZ) <= CVBS_SECAM_CAL_MAX_OFFSET_HZ) {
            const double centre = 0.5 * (low_median + high_median);
            fob = centre - CVBS_SECAM_PAIR_SPLIT_HZ;
            for_ = centre + CVBS_SECAM_PAIR_SPLIT_HZ;
            calibrated = true;
        }
    }
    if (calibrated) {
        s->last_good_fob = fob;
        s->last_good_for = for_;
        s->have_last_good = true;
        s->fields_calibrated++;
    } else if (s->have_last_good) {
        s->fields_reused++;
    } else {
        s->fields_nominal++;
    }

    s->fob = fob;
    s->for_ = for_;
    s->calibrated = calibrated;
    s->carrier_offset = 0.5 * (fob + for_) - nominal_centre;

    // Identification: porch parity vote against the measured pair's split,
    // with the reference's confidence gates + the bottles/content fallbacks.
    const double split = 0.5 * (fob + for_);
    int agree_even_red = 0, picture = 0;
    for (int r = 0; r < s->rows && r < 320; r++) {
        if (!s->row_valid[r]) continue;
        bool measured_red = s->porch_freq[r] > split;
        if (measured_red == ((r % 2) == 0)) agree_even_red++;
        picture++;
    }
    double confidence = (picture > 0)
        ? (double)(agree_even_red > picture - agree_even_red
                   ? agree_even_red : picture - agree_even_red) / (double)picture
        : 0.0;
    int ident_source = 0;
    if (picture < CVBS_SECAM_CAL_MIN_ROWS || confidence < 0.75) {
        // Bottles cross-check (BT.470-6 option B, early VBI lines): the
        // trapezoids deviate the subcarrier to fob-350k / for+350k, so only
        // rows reading an actual bottle plateau vote.
        int bottle_rows = 0, bottle_agree = 0;
        const double bottle_db = fob - 350000.0;
        const double bottle_dr = for_ + 350000.0;
        for (int r = 5; r <= 15 && r < s->rows; r++) {
            if (r >= 320) break;
            double env = s->centre_env[r];
            if (s->centre_env_median <= 0.0 || env < 0.5 * s->centre_env_median)
                continue;
            double f = s->centre_freq[r];
            if (fabs(f - bottle_db) > 200000.0 && fabs(f - bottle_dr) > 200000.0)
                continue;
            bool red = f > split;
            if (red == ((r % 2) == 0)) bottle_agree++;
            bottle_rows++;
        }
        double bottle_conf = (bottle_rows > 0)
            ? (double)(bottle_agree > bottle_rows - bottle_agree
                       ? bottle_agree : bottle_rows - bottle_agree) / (double)bottle_rows
            : 0.0;
        if (bottle_rows >= 4 && bottle_conf >= 0.75) {
            agree_even_red = bottle_agree;
            picture = bottle_rows;
            ident_source = 2;
        } else {
            // Content-median fallback: a line's mean centre frequency sits
            // near its own carrier; a median split recovers the alternation.
            double content_f[320];
            int content_rows[320];
            int ncontent = 0;
            for (int r = 0; r < s->rows && r < 320; r++) {
                if (r >= 320) break;
                if (s->centre_env_median <= 0.0
                    || s->centre_env[r] < 0.3 * s->centre_env_median) continue;
                content_f[ncontent] = s->centre_freq[r];
                content_rows[ncontent] = r;
                ncontent++;
            }
            if (ncontent >= 16) {
                double med[320];
                memcpy(med, content_f, (size_t)ncontent * sizeof(double));
                double median = cvbs_secam_median(med, ncontent);
                agree_even_red = 0;
                picture = 0;
                for (int i = 0; i < ncontent; i++) {
                    bool red = content_f[i] > median;
                    if (red == ((content_rows[i] % 2) == 0)) agree_even_red++;
                    picture++;
                }
                ident_source = 1;
            }
        }
        confidence = (picture > 0)
            ? (double)(agree_even_red > picture - agree_even_red
                       ? agree_even_red : picture - agree_even_red) / (double)picture
            : 0.0;
    }
    s->dr_on_even = (picture > 0) ? (agree_even_red * 2 >= picture) : false;
    s->ident_confidence = confidence;
    s->ident_source = ident_source;

    // The D'R/D'B alternation is continuous across the FRAME (BT.470: the
    // sequence never resets at a field boundary). The vote above is
    // FIELD-LOCAL ("D'R on even lines of the field JUST COMPLETED"); the
    // next field's local parity mapping flips when the completed field had
    // an ODD line count (PAL 312/313 alternation: field starts shift by
    // lines mod 2). Without this flip the NEXT field inherits the PREVIOUS
    // field's mapping and every field following a parity flip decodes with
    // inverted ident (measured: fields 1 and 4 of the studio fixture, porch
    // reading foB on is_red lines) - the reference votes per field and
    // applies it to the SAME field (offline), so it never hits this.
    {
        int completed_parity = decoder->state.current_field;
        int completed_lines =
            (completed_parity >= 0 && completed_parity <= 1)
                ? cvbs_profile(decoder)->field_lines[completed_parity] : 0;
        if (completed_lines & 1) {
            s->dr_on_even = !s->dr_on_even;
        }
    }

    // Porch noise MAD (the concealment overshoot term): median absolute
    // deviation of the valid porch frequencies about their component's
    // carrier. Only meaningful when the porch vote was used.
    if (ident_source == 0) {
        double devs[320];
        int ndev = 0;
        for (int r = 0; r < s->rows && r < 320; r++) {
            if (!s->row_valid[r]) continue;
            double centre = s->porch_freq[r] > split ? for_ : fob;
            devs[ndev++] = fabs(s->porch_freq[r] - centre);
        }
        s->noise_mad_hz = cvbs_secam_median(devs, ndev);
    } else {
        s->noise_mad_hz = 0.0;
    }

    // Reset the per-field ACCUMULATORS for the new field. centre_env_median
    // is NOT an accumulator - it is the committed killer reference for the
    // new field (an earlier `= 0.0` here destroyed it the instant it was
    // computed: every field decoded with the colour killer disabled and
    // the bars came out gray).
    s->rows = 0;
    memset(s->porch_freq, 0, sizeof(s->porch_freq));
    memset(s->porch_env, 0, sizeof(s->porch_env));
    memset(s->row_valid, 0, sizeof(s->row_valid));
    memset(s->centre_freq, 0, sizeof(s->centre_freq));
    memset(s->centre_env, 0, sizeof(s->centre_env));
}

// Decode one SECAM line's FM chroma into g_secam_u/g_secam_v (per decimated
// sample) + update the field accumulators. Runs on the display thread
// inside decode_line_to_pixels, inside the per-line budget.
static void cvbs_secam_decode_line(cvbs_decoder_t *decoder,
                                   const int16_t *src, int n,
                                   const cvbs_baseband_profile_t *profile,
                                   int line_now, bool picture_line) {
    cvbs_secam_state_t *s = &decoder->secam;
    const double rate = cvbs_rate(decoder);
    const double block_centre =
        0.5 * (CVBS_SECAM_FOB_HZ + CVBS_SECAM_FOR_HZ) + s->carrier_offset;

    // Lazy filter build/rebuild on MATERIAL (rate, centre) movement. The
    // rate compare is a THRESHOLD, never an exact float: the self-
    // calibration refines the measured rate by tiny quanta continuously,
    // and an exact compare rebuilt the filters (and WIPED the one-line
    // hold rings) on every tick - zeroing most lines' held component.
    if (!g_secam_coeffs_valid
        || fabs(rate - g_secam_coeffs_rate) > CVBS_SECAM_RECENTRE_HZ
        || fabs(block_centre - g_secam_coeffs_centre) > CVBS_SECAM_RECENTRE_HZ) {
        cvbs_secam_build_filters(rate, block_centre);
    }
    if (s->filters_gen != g_secam_coeffs_gen) {
        s->filters_gen = g_secam_coeffs_gen;
        s->hold_count[0] = s->hold_count[1] = 0;
        s->deemph_x1 = s->deemph_y1 = 0.0;
    }

    // ---- Mix the block band down to baseband (incremental NCO, resync
    // every 256 samples like the PAL carrier tables). Per-line phase reset
    // is exact for FM: the discriminator measures phase differences within
    // the line only.
    //
    // The carrier comes from a table kept between lines. Running the NCO
    // recurrence inside this loop made every sample wait on the one before
    // (3.5 us per line at the panel rate, 2026-12-17); the table is rebuilt,
    // by that same recurrence, only when the block centre moves (a field
    // commit), the filters are rebuilt or a longer line arrives.
    //
    // The table steps at the FILTER SET's rate, not this line's. On the
    // direct feed the rate self-calibration moves this line's rate by a few
    // Hz on most lines, and a table keyed on it was rebuilt on 59 % of them
    // (measured 2026-12-17, 40 MSPS): the same trap as the filter compare
    // above. What the table then removes from the signal is not block_centre
    // but mix_centre, which is what the discriminators add back, so the
    // decoded frequencies stay exact. With a trusted rate both rates are the
    // same number and mix_centre is block_centre.
    const double dphase = 2.0 * M_PI * block_centre / g_secam_coeffs_rate;
    const double mix_centre = block_centre * (rate / g_secam_coeffs_rate);
    if (n > FILTERED_LINE_MAX) n = FILTERED_LINE_MAX;
    // The centre compare is exact on purpose: block_centre is the same
    // expression of a value that only a field commit assigns.
    if (block_centre != g_secam_car_centre || g_secam_coeffs_gen != g_secam_car_gen || n > g_secam_car_n) {
        int build = n + 64;
        if (build > FILTERED_LINE_MAX) build = FILTERED_LINE_MAX;
        double cd = cos(dphase), sd = sin(dphase);
        double c = 1.0, sn = 0.0;
        for (int k = 0; k < build; k++) {
            if ((k & 255) == 0) {
                double ph = (double)(k & ~255) * dphase;
                c = cos(ph);
                sn = sin(ph);
            }
            g_secam_car_re[k] = c;
            g_secam_car_im[k] = -sn;   // e^{-jw t}
            double nc = c * cd - sn * sd;
            sn = sn * cd + c * sd;
            c = nc;
        }
        g_secam_car_centre = block_centre;
        g_secam_car_gen = g_secam_coeffs_gen;
        g_secam_car_n = build;
        g_secam_car_builds++;
    }
    for (int k = 0; k < n; k++) {
        double v = (double)src[k];
        g_secam_mix_re[k] = v * g_secam_car_re[k];
        g_secam_mix_im[k] = v * g_secam_car_im[k];
    }

    // ---- Band low-pass + decimate (real symmetric FIR on re/im), keeping
    // BOTH the bell-free (porch/calibration path) and the to-be-belled
    // analytic. Edge-clamped history: the settle lands in the sync region.
    const int decim = g_secam_decim;
    const int half = g_secam_lp_taps / 2;
    const int lp_taps = g_secam_lp_taps;
#if CVBS_AVX2
    const bool fir_avx2 = cvbs_vector_supported();
#endif
    int dec_count = 0;
    for (int out = 0; out * decim < n; out++) {
        if (out >= CVBS_SECAM_MAX_DEC) break;
        int centre_idx = out * decim + decim / 2;
        double ar = 0.0, ai = 0.0;
        const int first = centre_idx - half;
        if (first >= 0 && first + lp_taps <= n) {
            // Interior (all but the first / last few outputs of a line): no
            // edge clamp. The clamped form below ran one add chain per
            // component; splitting it took 3 us off each SECAM line at the
            // panel rate (2026-12-17), and the vector form little more: this
            // stage is bound by its loads (lp_taps x 2 per output).
            const double *re = g_secam_mix_re + first, *im = g_secam_mix_im + first;
#if CVBS_AVX2
            if (fir_avx2) {
                cvbs_secam_band_fir_avx2(re, im, g_secam_lp, lp_taps, &ar, &ai);
            } else
#endif
            {
                double ar1 = 0.0, ai1 = 0.0;
                int t = 0;
                for (; t + 2 <= lp_taps; t += 2) {
                    ar += g_secam_lp[t] * re[t];
                    ar1 += g_secam_lp[t + 1] * re[t + 1];
                    ai += g_secam_lp[t] * im[t];
                    ai1 += g_secam_lp[t + 1] * im[t + 1];
                }
                for (; t < lp_taps; t++) {
                    ar += g_secam_lp[t] * re[t];
                    ai += g_secam_lp[t] * im[t];
                }
                ar += ar1;
                ai += ai1;
            }
        } else {
            for (int t = 0; t < lp_taps; t++) {
                int idx = first + t;
                if (idx < 0) idx = 0;
                if (idx >= n) idx = n - 1;
                ar += g_secam_lp[t] * g_secam_mix_re[idx];
                ai += g_secam_lp[t] * g_secam_mix_im[idx];
            }
        }
        g_secam_lpre[out] = ar;
        g_secam_lpim[out] = ai;
        g_secam_env[out] = sqrt(ar * ar + ai * ai);
        dec_count++;
    }

    // ---- Cloche (linearised reference network; see
    // cvbs_secam_bell_apply + the numeric-match harness contract).
    cvbs_secam_bell_apply(dec_count);

    // ---- Discriminate (9-tap maximally-flat central difference on the
    // mixed-down analytic signal; the exact phase derivative). TWO passes:
    // the bell path (the picture demodulation) and the BELL-FREE path (the
    // porch + ident measurements) - the reference's analyticRef/fInstRef.
    // The bell's asymmetric phase response around its centre (42 kHz below
    // the block centre) BIASES the discriminated steady carriers: measured
    // D'R porch medians -29 kHz / D'B +10 kHz, pulling the ident split
    // and every line's zero (the reference's documented reason for the
    // bell-free reference path).
    {
        const double freq_scale = rate / (2.0 * M_PI * (double)decim);
        cvbs_secam_discriminate(g_secam_ire, g_secam_iim, g_secam_f, dec_count, mix_centre, freq_scale);
        cvbs_secam_discriminate(g_secam_lpre, g_secam_lpim, g_secam_fref, dec_count, mix_centre, freq_scale);
    }

    // ---- Porch measurement (bell-free path): median discriminated Hz +
    // mean envelope over the back-porch carrier window, from the TRUE sync
    // start (the porch region spans the profile's burst + back porch in
    // SECAM - the rest carrier runs from the breezeway to active start).
    int p0 = cvbs_us_to_samples(decoder, profile->burst_start_us) + 2
             - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    int p1 = cvbs_us_to_samples(decoder, profile->active_start_us) - 2
             - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    if (p0 < 1) p0 = 1;
    if (p1 > n) p1 = n;
    double porch_freq = 0.0, porch_env = 0.0;
    bool porch_ok = false;
    if (p1 - p0 >= 8) {
        int nf = 0;
        double env_sum = 0.0;
        int env_n = 0;
        for (int x = p0; x < p1 && nf < 40; x += decim) {
            int di = (x - decim / 2) / decim;
            if (di < 0) di = 0;
            if (di >= dec_count) break;
            g_secam_porch_f[nf++] = g_secam_fref[di];
            env_sum += g_secam_env[di];
            env_n++;
        }
        if (nf >= 5) {
            porch_freq = cvbs_secam_median(g_secam_porch_f, nf);
            porch_env = env_n > 0 ? env_sum / (double)env_n : 0.0;
            porch_ok = true;
        }
    }

    // ---- Line identification. PRIMARY: this line's OWN porch - the
    // bell-free discriminator reads the carriers cleanly (tens of Hz on
    // the synthetic fixture); a porch within 40 kHz of ONE carrier is
    // DECISIVE (the pair is 156.25 kHz apart, so it cannot be within 40
    // kHz of both). The gate is measured against the CARRIERS, never
    // against the pair split - the carriers sit exactly 78125 Hz from
    // the split, so a split-relative gate fails AT the carriers by
    // single-digit Hz and falls back to the parity mapping (measured:
    // is_red=1 on a 4250148 Hz porch, 8 Hz past the gate).
    // FALLBACK: the field's tracked parity mapping (the vote + the
    // 312/313 line-count flip at the field commit).
    int field_line = line_now;   // 0-based within the field
    bool near_fob = porch_ok && fabs(porch_freq - s->fob) <= 40000.0;
    bool near_for = porch_ok && fabs(porch_freq - s->for_) <= 40000.0;
    bool is_red = (near_for && !near_fob)
        ? true
        : ((near_fob && !near_for)
               ? false
               : (((field_line % 2) == 0) == s->dr_on_even));

    // ---- This line's rest (the reference's rowZero, causal): its own
    // porch median when plausible, else the field pair.
    double field_zero = is_red ? s->for_ : s->fob;
    double zero = field_zero;
    if (porch_ok && fabs(porch_freq - field_zero) <= CVBS_SECAM_PORCH_TAIL_HZ_GATE) {
        zero = porch_freq;
    }

    // ---- Demodulate the active area: deviation in D'x units, colour
    // killer, rails, click concealment (row-2 borrow), de-emphasis + LPF,
    // scale, and the causal one-line hold for the missing component.
    const double deviation = is_red ? CVBS_SECAM_DEV_DR_HZ : CVBS_SECAM_DEV_DB_HZ;
    const double lo_bound = is_red ? CVBS_SECAM_DEV_DR_LO : CVBS_SECAM_DEV_DB_LO;
    const double hi_bound = is_red ? CVBS_SECAM_DEV_DR_HI : CVBS_SECAM_DEV_DB_HI;
    const double killer_level = CVBS_SECAM_KILLER_RATIO * s->centre_env_median;

    // Active sample window in decimated indices.
    int a0 = (cvbs_us_to_samples(decoder, profile->active_start_us)
              - CVBS_SYNC_EDGE_DELAY_SAMPLES) / decim;
    int a1 = (cvbs_us_to_samples(decoder, profile->active_end_us)
              - CVBS_SYNC_EDGE_DELAY_SAMPLES) / decim;
    if (a0 < 0) a0 = 0;
    if (a1 > dec_count) a1 = dec_count;

    g_secam_line.is_red = is_red;
    g_secam_line.ident_decisive = near_for != near_fob;
    g_secam_line.porch_ok = porch_ok;
    g_secam_line.porch_freq = porch_freq;
    g_secam_line.porch_env = porch_env;
    g_secam_line.zero = zero;
    g_secam_line.field_zero = field_zero;
    g_secam_line.killer = killer_level;
    g_secam_line.a0 = a0;
    g_secam_line.a1 = a1;
    g_secam_line.p0 = p0 / decim;
    g_secam_line.p1 = p1 / decim;

    // The picture demod runs on the BELL path (g_secam_f, through the
    // receiver's anti-bell): every real SECAM signal carries the encoder's
    // HF bell, and its phase response bends D'R and D'B transitions
    // differently (their rest carriers sit on opposite sides of the bell
    // centre) unless the receiver undoes it - measured on the vectorscope as
    // wiggling, U/V-skewed transitions (12% / 5.6% of the points off the
    // straight transitions vs 2.9% through the anti-bell). The bell-free
    // path (g_secam_fref) keeps the porch, zero and ident measurements, and
    // the concealment / killer envelopes stay bell-free (lpre), so the
    // anti-bell's amplitude tilt never trips the dip floor. History: until
    // 2026-11-16 this read g_secam_fref, tuned on a BELL-LESS synthetic
    // fixture (where an anti-bell can only distort); the fixtures now carry
    // the encoder's bell.
    for (int i = 0; i < dec_count; i++) {
        double d = 0.0;
        if (picture_line && i >= a0 && i < a1 && killer_level > 0.0) {
            double env = g_secam_env[i];
            if (env >= killer_level) {
                d = (g_secam_f[i] - zero) / deviation;
            }
        }
        if (d < lo_bound) d = lo_bound;
        if (d > hi_bound) d = hi_bound;
        g_secam_demod[i] = d;
    }

    // Click concealment ("SECAM fire"): envelope dip + noise-adaptive
    // deviation overshoot; short spans interpolate, wide spans borrow the
    // previous same-component line (row-2, in the ring).
    {
        const double level = CVBS_SECAM_CLICK_LEVEL;
        const double dip_db = 12.0 - 6.0 * level;
        const double env_ratio = pow(10.0, -dip_db / 20.0);
        const double overshoot = fmax(2.6 - 1.6 * level, 1.15)
                                 + 6.0 * s->noise_mad_hz / 506000.0;
        const double flag_lo = lo_bound * overshoot;
        const double flag_hi = hi_bound * overshoot;
        // Row median envelope over the active region, BELL-FREE (the
        // carrier amplitude is flat across deviations on that path, so the
        // dip floor only trips on genuine carrier dropouts - the belled
        // envelope's amplitude tilt false-flagged every strongly-deviated
        // bar).
        double envs[CVBS_SECAM_MAX_DEC];
        int nenv = 0;
        for (int i = a0; i < a1 && i < dec_count; i++) {
            envs[nenv++] = g_secam_env[i];
        }
        double env_ref = cvbs_secam_median(envs, nenv);
        if (env_ref > 0.0) {
            double floor_env = env_ref * env_ratio;
            bool flagged[CVBS_SECAM_MAX_DEC] = {false};
            bool any = false;
            for (int i = a0; i < a1 && i < dec_count; i++) {
                double env = g_secam_env[i];
                if (g_secam_demod[i] < flag_lo || g_secam_demod[i] > flag_hi
                    || env < floor_env) {
                    flagged[i] = true;
                    any = true;
                }
            }
            if (any) {
                int i = a0;
                while (i < a1 && i < dec_count) {
                    if (!flagged[i]) { i++; continue; }
                    int run_end = i;
                    while (run_end < a1 && run_end < dec_count && flagged[run_end])
                        run_end++;
                    int span_start = i - 3;
                    int span_end = run_end + 3;
                    if (span_start < 0) span_start = 0;
                    if (span_end > dec_count) span_end = dec_count;
                    if (span_end - span_start <= 6 && span_start > 0
                        && span_end < dec_count) {
                        // Short span: linearly interpolate across the click.
                        double before = g_secam_demod[span_start - 1];
                        double after = g_secam_demod[span_end];
                        double dn = (double)(span_end - span_start + 1);
                        for (int t = span_start; t < span_end; t++) {
                            g_secam_demod[t] = before
                                + (after - before) * (double)(t - span_start + 1) / dn;
                        }
                    } else {
                    // Wide span: borrow the previous same-component line
                    // (row-2, already concealed - the reference's Phase B
                    // model; the ring holds concealed deviation units).
                    {
                        const float *prev_same = s->prev_demod[is_red ? 1 : 0];
                        int prev_count = s->prev_dec_count[is_red ? 1 : 0];
                        if (prev_count > 0) {
                            for (int t = span_start; t < span_end; t++) {
                                g_secam_demod[t] =
                                    (double)prev_same[t < prev_count ? t : prev_count - 1];
                            }
                        } else {
                            for (int t = span_start; t < span_end; t++) {
                                g_secam_demod[t] = 0.0;
                            }
                        }
                    }
                    }  // wide-span borrow
                    i = span_end;
                }
            }
        }
    }

    // ---- De-emphasis (causal IIR, state carried across lines - the
    // reference's continuous overlap-save field semantics) + scale to IRE
    // fractions of the colour difference. Two handoff rings: the struct's
    // prev_demod keeps the CONCEALED DEMOD (deviation units, the row-2
    // borrow domain, next line's concealment); the file-scope hold ring
    // keeps the FINALS (IRE fractions, the one-line hold domain).
    {
        // The held (missing) component is the OTHER component's previous
        // line: on a D'R line hold D'B (slot 0), on a D'B line hold D'R
        // (slot 1). An earlier [is_red ? 1 : 0] here read the line's OWN
        // component slot - feeding the previous own-component value into
        // the wrong axis and scrambling every bar.
        const float *hold_prev = s->hold_final[is_red ? 0 : 1];
        const int hold_count = s->hold_count[is_red ? 0 : 1];
        for (int i = 0; i < dec_count; i++) {
            double y = g_secam_deemph_b0 * g_secam_demod[i]
                       + g_secam_deemph_b1 * s->deemph_x1
                       - g_secam_deemph_a1 * s->deemph_y1;
            s->deemph_x1 = g_secam_demod[i];
            s->deemph_y1 = y;
            g_secam_final[i] = y;
        }
        // u01/v01 per decimated sample: this line's component from the
        // demod, the missing component from the previous SAME-component
        // line (causal one-line hold; zero until the first line of each
        // component renders).
        bool hold_valid = (hold_count > 0);
        const double own_scale = is_red ? CVBS_SECAM_V_SCALE
                                         : CVBS_SECAM_U_SCALE;
        for (int i = 0; i < dec_count; i++) {
            float own = (float)(g_secam_final[i] * own_scale);
            float held = hold_valid
                ? hold_prev[i < hold_count ? i : hold_count - 1] : 0.0f;
            if (is_red) {
                g_secam_v[i] = own;    // this line's D'R
                g_secam_u[i] = held;   // the previous D'B line, SCALED
            } else {
                g_secam_u[i] = own;    // this line's D'B
                g_secam_v[i] = held;   // the previous D'R line, SCALED
            }
        }
        // Push this line into its rings. The HOLD ring stores the SCALED
        // per-component value (u01/v01 units - the next line's held
        // component reads it directly; storing the raw deviation units
        // here left the held component ~3x oversized and unnormalised,
        // scrambling every bar). The struct ring keeps the CONCEALED DEMOD
        // (deviation units) for the next line's row-2 concealment borrow.
        for (int i = 0; i < dec_count; i++) {
            s->hold_final[is_red ? 1 : 0][i] =
                (float)(g_secam_final[i] * own_scale);
        }
        // The held component pairs with real colour only when it came from
        // a picture line (a blanking line's demod is zero): the vectorscope
        // skips lines that pair with one (they drew lines along both axes
        // from the first picture line of every field).
        s->line_pair_valid = picture_line && hold_valid && s->hold_picture[is_red ? 0 : 1];
        s->hold_count[is_red ? 1 : 0] = dec_count;
        s->hold_picture[is_red ? 1 : 0] = picture_line;
        for (int i = 0; i < dec_count; i++) {
            s->prev_demod[is_red ? 1 : 0][i] = (float)g_secam_demod[i];
        }
        s->prev_dec_count[is_red ? 1 : 0] = dec_count;
    }

    // Publish the decimated geometry for the pixel loop.
    g_secam_dec_count = dec_count;

    // ---- Field accumulators (porch ring + centre stats for the ident
    // fallbacks + the active-envelope median source).
    if (line_now >= 0 && line_now < 320) {
        int r = line_now;
        s->porch_freq[r] = porch_ok ? porch_freq : 0.0;
        s->porch_env[r] = porch_ok ? porch_env : 0.0;
        s->row_valid[r] = porch_ok;
        // Centre stats over the middle of the line (bottles/content idents).
        double fsum = 0.0, esum = 0.0;
        int cn = 0;
        int c0 = a0 + 2, c1 = a1 - 2;
        for (int i = c0; i < c1 && i < dec_count; i++) {
            fsum += g_secam_fref[i];   // bell-free: the ident's fInstRef
            esum += g_secam_env[i];
            cn++;
        }
        s->centre_freq[r] = cn > 0 ? fsum / (double)cn : 0.0;
        s->centre_env[r] = cn > 0 ? esum / (double)cn : 0.0;
        if (r + 1 > s->rows) s->rows = r + 1;
    }
}

// Cloche (the receiver's HF "bell" network). The reference applies
// A(f) = (1 + j1.26 F)/(1 + j16 F), F = f/c_bell - c_bell/f, per FFT bin
// at the TRUE frequency. Here: the bilinear-mapped factorisation (see
// cvbs_secam_build_filters) as a complex one-pole/one-zero section,
// y[n] = b0*x[n] + b1*x[n-1] - a1*y[n-1] - 12 real multiplies per
// decimated sample, all coefficients pre-folded. Per-line reset
// (stateless like the reference's per-row FFT - the settle lands in the
// sync region, before the porch and active areas). The harness
// numeric-match pins the digital pipeline's envelope against the
// reference closed form.
static void cvbs_secam_bell_apply(int dec_count) {
    const double b0_re = g_secam_bell_b0_re, b0_im = g_secam_bell_b0_im;
    const double b1_re = g_secam_bell_b1_re, b1_im = g_secam_bell_b1_im;
    const double a1_re = g_secam_bell_a1_re, a1_im = g_secam_bell_a1_im;
    double xr_prev = g_secam_lpre[0], xi_prev = g_secam_lpim[0];
    // Filter state, initialised to the DC steady state of the first input
    // (the settle lands in the sync region).
    double yr = xr_prev, yi = xi_prev;
    for (int i = 0; i < dec_count; i++) {
        double xr = g_secam_lpre[i], xi = g_secam_lpim[i];
        // y = b0*x + b1*x_prev - a1*y_prev   (complex)
        double ynr = b0_re * xr - b0_im * xi
                     + b1_re * xr_prev - b1_im * xi_prev
                     - a1_re * yr + a1_im * yi;
        double yni = b0_im * xr + b0_re * xi
                     + b1_im * xr_prev + b1_re * xi_prev
                     - a1_im * yr - a1_re * yi;
        yr = ynr; yi = yni;
        g_secam_ire[i] = yr;
        g_secam_iim[i] = yi;
        xr_prev = xr; xi_prev = xi;
    }
}

//-----------------------------------------------------------------------------
// Line-locked chroma for the composite vectorscope
//-----------------------------------------------------------------------------
// The picture path below demodulates against a carrier at the NOMINAL fsc of
// the declared (resampled) sample rate. On a real capture whose clock is off
// nominal (the MS2130, 2026-11-14) that carrier slips against the signal
// across every line: the burst fixes the phase at the line start only, so
// each bar draws an arc on the vectorscope instead of a dot. A vectorscope
// needs LINE-LOCKED chroma (what a 4fsc TBC output gives tbc-analyse).
//
// Here the carrier oscillator is locked to the measured LINE RATE: exactly
// 283.7516 (PAL) / 227.5 (NTSC) carrier cycles per line, with the line
// length measured from the classified H-sync edges as (edge now - edge N
// lines ago) / N. A single line's own edges are not enough: they are only
// good to ~1 sample, which is ~90 degrees of slip across a 4fsc line
// (measured); the N-line span averages that down to ~0.01 sample. The
// oscillator runs continuously from line to line, so the burst steps are the
// true PAL alternation (-+90 deg) whatever the per-edge noise, and the
// capture clock error drops out entirely. This is the 4fsc line-locked
// resample's timing model without the interpolation (the scope needs only
// chroma phase, not a resampled picture). The Video picture path is
// untouched.
#define CVBS_LL_MIN_LINES 32     // Edge span before the line rate is trusted
#define CVBS_LL_MAX_LINES 640    // Span restarts here (tracks slow drift)
#define CVBS_LL_HIST 65536       // Comb history ring (power of 2; > 2 lines + slice)

// Comb filter switch (tests compare against the plain bandpass).
static bool g_cvbs_vscope_comb = true;

typedef struct cvbs_vscope_ll {
    double *pf_s, *pf_c, *pf_n, *pf_i, *pf_q;  // Per-sample work arrays (line + 1)
    int32_t *pf_cell;                          // The plot pass's grid cells (line + 1)
    // Line-rate measurement (H-sync edges, filtered domain, sub-sample)
    double last_h_edge;          // Newest classified H-sync start
    bool have_h_edge;
    double ref_edge;             // Span start
    int ref_lines;               // Lines counted since ref_edge
    bool ref_valid;
    double line_samples;         // Measured samples per line (span / lines)
    bool line_valid;
    // Line-locked carrier oscillator (continuous across consecutive lines)
    double osc_phase;            // Carrier phase at osc_anchor
    double osc_w;                // rad / sample
    uint64_t osc_anchor;
    bool osc_valid;
    // PAL V-switch chain
    double prev_burst_phase;
    bool prev_valid;
    // Advanced (composite measurement) mode: the burst-locked flywheel - a
    // second-order tracker on the un-swung burst angle (decode-orc fits a
    // +-32-line straight line; streaming, this tracks it causally at a
    // similar ~20-line time constant) - and the slow burst-referenced gain.
    double adv_ref, adv_vel, adv_agc;
    int adv_bad;                 // Consecutive lines with a > 60 deg innovation
    bool adv_valid;
    // Raw-sample history by global sample index, for the line-delay comb:
    // [hist_start, hist_end) is a contiguous run of picture-line samples.
    int16_t *hist;
    uint64_t hist_start, hist_end;
    bool hist_valid;
} cvbs_vscope_ll_t;

static void cvbs_vscope_ll_free(cvbs_decoder_t *decoder) {
    cvbs_vscope_ll_t *ll = decoder ? decoder->vscope_ll : NULL;
    if (!ll) return;
    free(ll->pf_s); free(ll->pf_c); free(ll->pf_n); free(ll->pf_i); free(ll->pf_q);
    free(ll->pf_cell);
    free(ll->hist);
    free(ll);
    decoder->vscope_ll = NULL;
}

static void cvbs_vscope_ll_reset(cvbs_decoder_t *decoder) {
    cvbs_vscope_ll_t *ll = decoder ? decoder->vscope_ll : NULL;
    if (!ll) return;
    ll->have_h_edge = false;
    ll->ref_valid = false;
    ll->line_valid = false;
    ll->osc_valid = false;
    ll->prev_valid = false;
    ll->adv_valid = false;
    ll->hist_valid = false;
}

// A classified H sync: extend the line-rate span. Lines are counted edge to
// edge with the PLL's CURRENT period (a step is a line or a few, so its
// error never accumulates into the count); span / count is the precise line
// length. The span used to be counted whole with the last MEASURED length:
// a stale one (the old system's tail after a PAL -> NTSC switch, 0.8% long)
// put the count off by more than 0.1 line within ~12 lines, every span
// restarted before CVBS_LL_MIN_LINES, and the stale length - so a carrier
// 0.8% off - stuck for good (NTSC Advanced: 109 deg jitter, bars smeared to
// rings; Standard smeared too).
static void cvbs_vscope_ll_on_hsync(cvbs_decoder_t *decoder, double edge) {
    cvbs_vscope_ll_t *ll = decoder->vscope_ll;
    if (!ll) return;
    const double prev = ll->last_h_edge;
    const bool had_prev = ll->have_h_edge;
    ll->last_h_edge = edge;
    ll->have_h_edge = true;
    const double pll = cvbs_effective_line_period(decoder);
    if (pll < 1.0) return;
    if (!ll->ref_valid || !had_prev) {
        ll->ref_edge = edge;
        ll->ref_lines = 0;
        ll->ref_valid = true;
        return;
    }
    const double step = (edge - prev) / pll;
    const int k = (int)floor(step + 0.5);
    if (k < 1 || k > 16 || fabs(step - (double)k) > 0.1) {
        ll->ref_edge = edge;    // Lost the count: restart the span
        ll->ref_lines = 0;
        return;
    }
    ll->ref_lines += k;
    if (ll->ref_lines >= CVBS_LL_MIN_LINES) {
        const double measured = (edge - ll->ref_edge) / (double)ll->ref_lines;
        if (fabs(measured / pll - 1.0) < 0.03) {
            ll->line_samples = measured;
            ll->line_valid = true;
        }
    }
    if (ll->ref_lines >= CVBS_LL_MAX_LINES) {
        ll->ref_edge = edge;
        ll->ref_lines = 0;
    }
}

// The hit / transit counts of one window's grid cells (-1 = off the plot)
// and its box: the scalar pass shared by the PAL / NTSC and SECAM plots.
// Returns the points plotted.
static uint64_t cvbs_vscope_count(gui_vectorscope_t *scope, int sys,
                                  const int32_t *restrict cell, int m,
                                  int xmin, int xmax, int ymin, int ymax) {
    // Counts (decode-orc's: a hit per point; with the trace, the transit
    // from the previous point, both ends, a stay counting its cell once). A
    // point off the plot is skipped without breaking the trace (the beam
    // runs on to the next point on the plot). Run-length: the counts of a
    // beam resting in one cell (bar plateaus - most points) stay in
    // registers until it moves, so a stay costs no grid write.
    uint32_t *restrict acc = scope->acc;
    uint64_t pts = 0;
    if (scope->trace_on) {
        uint32_t *tr = scope->acc_tr;
        int last = -1;
        uint32_t rh = 0, rt = 0;
        for (int i = 0; i < m; i++) {
            const int c = cell[i];
            if (c < 0) continue;
            pts++;
            if (c == last) { rh++; rt++; continue; }
            if (last >= 0) {
                gui_vectorscope_transit_between(tr, last, c);
                acc[last] += rh;
                tr[last] += rt + 1;     // + the transit's start
                rt = 1;                 // the transit's end
            } else {
                rt = 0;
            }
            last = c;
            rh = 1;
        }
        if (last >= 0) {
            acc[last] += rh;
            if (rt) tr[last] += rt;
        }
    } else {
        int last = -1;
        uint32_t rh = 0;
        for (int i = 0; i < m; i++) {
            const int c = cell[i];
            if (c < 0) continue;
            pts++;
            if (c == last) { rh++; continue; }
            if (last >= 0) acc[last] += rh;
            last = c;
            rh = 1;
        }
        if (last >= 0) acc[last] += rh;
    }
    if (pts > 0) {
        gui_vectorscope_grow_box(scope, xmin, xmax, ymin, ymax);
        scope->acc_points += pts;
        scope->acc_system = sys;
    }
    return pts;
}

// Demodulated points over [k0, k1), every scope->stride-th sample: Hann
// lowpass of the carrier products (pf_i / pf_q), burst-locked rotation,
// (u, v) = (vc * u_gain, uc * v_gain), grid cell - as contiguous vectorisable
// passes over the window (the lowpass ran per point, with the plot inside the
// loop, and did not vectorise) - then one scalar pass for the hits and the
// beam transits. With csum: the mean chroma magnitude over [c0, c1) (every
// 2nd plotted point), for the Advanced chroma / burst readout. Uses pf_s,
// pf_n (free once the bandpass ran) and pf_cell. Returns the points plotted.
static uint64_t cvbs_vscope_ll_plot(cvbs_vscope_ll_t *ll, gui_vectorscope_t *scope, int sys,
                                    const double *hann, int hlen, double hnorm,
                                    double ca, double sa, double u_gain, double v_gain,
                                    int k0, int k1, int c0, int c1,
                                    double *csum, uint64_t *cn) {
    gui_vectorscope_break(scope);   // one trace segment per window
    if (k1 <= k0) return 0;
    const int hh = hlen / 2;
    const int st = scope->stride > 1 ? 2 : 1;
    const int m = (k1 - k0 + st - 1) / st;
    double *restrict oi = ll->pf_s, *restrict oq = ll->pf_n;
    int32_t *restrict cell = ll->pf_cell;
    const double *restrict wi = ll->pf_i + k0 - hh, *restrict wq = ll->pf_q + k0 - hh;
    for (int i = 0; i < m; i++) { oi[i] = 0.0; oq[i] = 0.0; }
    if (st == 1) {
        for (int j = 0; j < hlen; j++) {
            const double h = hann[j];
            for (int i = 0; i < m; i++) { oi[i] += h * wi[i + j]; oq[i] += h * wq[i + j]; }
        }
    } else {
        for (int j = 0; j < hlen; j++) {
            const double h = hann[j];
            for (int i = 0; i < m; i++) { oi[i] += h * wi[2 * i + j]; oq[i] += h * wq[2 * i + j]; }
        }
    }
    if (csum && c1 > c0) {
        int i0 = c0 > k0 ? (c0 - k0 + st - 1) / st : 0;
        int i1 = c1 > k0 ? (c1 - k0 + st - 1) / st : 0;
        if (i1 > m) i1 = m;
        double sum = 0.0;
        uint64_t cnt = 0;
        for (int i = i0; i < i1; i += 2) {
            sum += sqrt(oi[i] * oi[i] + oq[i] * oq[i]);
            cnt++;
        }
        *csum += hnorm * sum;
        *cn += cnt;
    }
    // Grid cells (gui_vectorscope_cell's mapping) and their box.
    const double half = 0.5 * GUI_VSCOPE_GRID, kp = half / GUI_VSCOPE_FULL_SCALE;
    const double ax = hnorm * u_gain * kp * sa, bx = hnorm * u_gain * kp * ca;
    const double ay = -hnorm * v_gain * kp * ca, by = hnorm * v_gain * kp * sa;
    int xmin = GUI_VSCOPE_GRID, xmax = -1, ymin = GUI_VSCOPE_GRID, ymax = -1;
    for (int i = 0; i < m; i++) {
        const int x = (int)(half + oi[i] * ax + oq[i] * bx);
        const int y = (int)(half + oi[i] * ay + oq[i] * by);
        const bool in = (unsigned)x < GUI_VSCOPE_GRID && (unsigned)y < GUI_VSCOPE_GRID;
        cell[i] = in ? ((y << GUI_VSCOPE_GRID_SHIFT) | x) : -1;
        const int xl = in ? x : GUI_VSCOPE_GRID, xh = in ? x : -1;
        const int yl = in ? y : GUI_VSCOPE_GRID, yh = in ? y : -1;
        xmin = xl < xmin ? xl : xmin;
        xmax = xh > xmax ? xh : xmax;
        ymin = yl < ymin ? yl : ymin;
        ymax = yh > ymax ? yh : ymax;
    }
    return cvbs_vscope_count(scope, sys, cell, m, xmin, xmax, ymin, ymax);
}

// Advanced flywheel gains: a second-order tracker (phase + rate) with a
// ~20-line time constant, and the burst-level average for the slow gain.
#define CVBS_ADV_TRACK_A 0.1
#define CVBS_ADV_TRACK_B 0.005
#define CVBS_ADV_AGC_A   0.05

// Advanced (composite measurement) mode for one line: decode-orc's composite
// scope on the streaming line-locked demod (tbc-tools tbc-analyse's
// Advanced vectorscope tab). Differences from the standard path:
//  - the reference is the burst-locked FLYWHEEL, not this line's burst:
//    per-line burst phase error shows as spread (the jitter readout);
//  - NO V-switch correction: PAL picture lines alternate between the two
//    mirrored target sets, the bursts sit at 135 / 225 deg - what a
//    hardware PAL composite vectorscope shows (both sets of bars);
//  - the gain follows the burst level slowly (no per-line ACC);
//  - the line window (active / whole line / burst) and the field range
//    (picture lines / every line) are selectable; every line runs, so the
//    oscillator and the flywheel stay continuous through the VBI;
//  - instrument readouts accumulate per field (gui_vscope_meas_t).
static void cvbs_vscope_ll_advanced(cvbs_decoder_t *decoder, cvbs_vscope_ll_t *ll,
                                    const int16_t *line, int n, double x0, double spu,
                                    double spc, int d, bool pal,
                                    const cvbs_baseband_profile_t *profile,
                                    bool have_burst, double burst_amp, double burst_amp_raw,
                                    double burst_phase, bool consecutive, bool picture_line) {
    gui_vectorscope_t *vs = decoder->vscope;

    // V-switch chain, as the standard path; a burst-less line breaks it.
    int vswitch = 0;
    if (have_burst) {
        if (!pal) {
            vswitch = 1;
        } else if (ll->prev_valid) {
            double step = burst_phase - ll->prev_burst_phase;
            while (step > M_PI) step -= 2.0 * M_PI;
            while (step < -M_PI) step += 2.0 * M_PI;
            vswitch = (step >= 0.0) ? 1 : -1;
        }
        ll->prev_burst_phase = burst_phase;
        ll->prev_valid = true;
    } else {
        ll->prev_valid = false;
    }
    if (!consecutive) ll->adv_valid = false;   // the oscillator re-seeded: new phase frame

    // Flywheel on the un-swung burst angle (the -U axis direction).
    bool measured = false;
    double innov = 0.0;
    if (have_burst && vswitch != 0) {
        const double unswung = burst_phase - (pal ? (double)vswitch * (M_PI / 4.0) : 0.0);
        if (!ll->adv_valid) {
            ll->adv_ref = unswung;
            ll->adv_vel = 0.0;
            ll->adv_agc = burst_amp;
            ll->adv_bad = 0;
            ll->adv_valid = true;
        } else {
            const double pred = ll->adv_ref + ll->adv_vel;
            innov = unswung - pred;
            while (innov > M_PI) innov -= 2.0 * M_PI;
            while (innov < -M_PI) innov += 2.0 * M_PI;
            // Re-acquire after 8 lines in a row off by > 60 deg: a tracker
            // whose rate went wrong (a system change's old-signal tail, a
            // source switch) cannot pull back through the +-180 deg wrap.
            ll->adv_bad = fabs(innov) > M_PI / 3.0 ? ll->adv_bad + 1 : 0;
            if (ll->adv_bad >= 8) {
                ll->adv_ref = unswung;
                ll->adv_vel = 0.0;
                ll->adv_agc = burst_amp;
                ll->adv_bad = 0;
                innov = 0.0;
            } else {
                ll->adv_ref = pred + CVBS_ADV_TRACK_A * innov;
                ll->adv_vel += CVBS_ADV_TRACK_B * innov;
                ll->adv_agc += CVBS_ADV_AGC_A * (burst_amp - ll->adv_agc);
            }
            measured = true;
        }
    } else if (ll->adv_valid) {
        ll->adv_ref += ll->adv_vel;   // hold through burst-less lines
    }
    if (!ll->adv_valid) return;
    while (ll->adv_ref > M_PI) ll->adv_ref -= 2.0 * M_PI;
    while (ll->adv_ref < -M_PI) ll->adv_ref += 2.0 * M_PI;

    if (!picture_line && vs->field_view != GUI_VSCOPE_FIELD_WHOLE) return;

    // Readouts from this line's burst.
    if (measured) {
        vs->m_lines++;
        vs->m_burst_sum += burst_amp;
        vs->m_jit_sq += innov * innov;
        if (pal) {
            double rel = burst_phase - ll->adv_ref;
            while (rel > M_PI) rel -= 2.0 * M_PI;
            while (rel < -M_PI) rel += 2.0 * M_PI;
            if (vswitch > 0) { vs->m_vp_c += cos(rel); vs->m_vp_s += sin(rel); }
            else { vs->m_vn_c += cos(rel); vs->m_vn_s += sin(rel); }
        }
        // Burst level in IRE, referenced to this line's sync height (tip
        // interior 1.0-3.5 us vs the back porch after the burst): PAL sync
        // = 300 mV = 42.86 IRE, NTSC 40 IRE - the waveform monitor's scale.
        const int t0 = (int)ceil(x0 + 1.0 * spu), t1 = (int)floor(x0 + 3.5 * spu);
        const int p0 = (int)ceil(x0 + profile->burst_end_us * spu + spc);
        const int p1 = (int)floor(x0 + profile->active_start_us * spu) - 2;
        if (t0 >= 0 && t1 > t0 + 4 && p0 > t1 && p1 > p0 + 4 && p1 <= n) {
            double ts = 0.0, ps = 0.0;
            for (int k = t0; k < t1; k++) ts += line[k];
            for (int k = p0; k < p1; k++) ps += line[k];
            const double swing = ps / (double)(p1 - p0) - ts / (double)(t1 - t0);
            if (swing > 0.0 && burst_amp_raw > 0.0) {
                vs->m_burst_ire_sum += burst_amp_raw / swing * (pal ? 300.0 / 7.0 : 40.0);
                vs->m_ire_lines++;
            }
        }
    }

    // Rotation onto the flywheel's -U axis (the standard path's frame), no
    // V-switch correction; the slow burst-referenced gain.
    const double alpha = -M_PI / 2.0 - ll->adv_ref;
    const double ca = cos(alpha), sa = sin(alpha);
    const double gain = (pal ? 3.0 / 14.0 : 0.2) / (ll->adv_agc > 1e-9 ? ll->adv_agc : 1e-9);
    enum { LL_HANN_MAX = 33 };
    double hann[LL_HANN_MAX];
    int hlen = 2 * (int)(spc + 0.5) + 1;
    if (hlen > LL_HANN_MAX) hlen = LL_HANN_MAX;
    const int hh = hlen / 2;
    double hsum = 0.0;
    for (int j = 0; j < hlen; j++) {
        hann[j] = 0.5 - 0.5 * cos(2.0 * M_PI * (double)(j + 1) / (double)(hlen + 1));
        hsum += hann[j];
    }
    const double hnorm = 2.0 / hsum;
    const int lo = hh + 2 * d, hi = n - hh - 2 * d;
    const int sys = pal ? GUI_VSCOPE_SYS_PAL : GUI_VSCOPE_SYS_NTSC;
    int a0 = (int)ceil(x0 + profile->active_start_us * spu);
    int a1 = (int)floor(x0 + profile->active_end_us * spu);
    if (a0 < lo) a0 = lo;
    if (a1 > hi) a1 = hi;
    int k0, k1;
    switch (vs->lines_view) {
        case GUI_VSCOPE_LINES_BURST:
            k0 = (int)floor(x0 + profile->burst_start_us * spu - spc);
            k1 = (int)ceil(x0 + profile->burst_end_us * spu + spc);
            break;
        case GUI_VSCOPE_LINES_WHOLE:
            k0 = lo;
            k1 = hi;
            break;
        default:
            k0 = a0;
            k1 = a1;
            break;
    }
    if (k0 < lo) k0 = lo;
    if (k1 > hi) k1 = hi;
    const bool chroma = picture_line && vs->lines_view != GUI_VSCOPE_LINES_BURST;
    if (cvbs_vscope_ll_plot(ll, vs, sys, hann, hlen, hnorm, ca, sa, gain, gain, k0, k1,
                            a0, a1, chroma ? &vs->m_chroma_sum : NULL, &vs->m_chroma_n) > 0) {
        gui_vectorscope_count_line(vs);
    }
}

// A picture line (raw panel-rate samples, line[0] at global `anchor`):
// demodulate its active chroma into the vectorscope. Advanced mode runs
// every line (picture_line says which), keeping the oscillator and the burst
// flywheel continuous through the vertical interval.
static void cvbs_vscope_ll_line(cvbs_decoder_t *decoder, const int16_t *line,
                                size_t count, uint64_t anchor, int32_t range,
                                bool picture_line) {
    cvbs_vscope_ll_t *ll = decoder->vscope_ll;
    if (!ll) {
        ll = (cvbs_vscope_ll_t *)calloc(1, sizeof(*ll));
        if (!ll) return;
        size_t pf = (size_t)FILTERED_LINE_MAX + 1;
        ll->pf_s = (double *)malloc(pf * sizeof(double));
        ll->pf_c = (double *)malloc(pf * sizeof(double));
        ll->pf_n = (double *)malloc(pf * sizeof(double));
        ll->pf_i = (double *)malloc(pf * sizeof(double));
        ll->pf_q = (double *)malloc(pf * sizeof(double));
        ll->pf_cell = (int32_t *)malloc(pf * sizeof(int32_t));
        ll->hist = (int16_t *)malloc(CVBS_LL_HIST * sizeof(int16_t));
        decoder->vscope_ll = ll;
        if (!ll->pf_s || !ll->pf_c || !ll->pf_n || !ll->pf_i || !ll->pf_q || !ll->pf_cell ||
            !ll->hist) {
            cvbs_vscope_ll_free(decoder);
        }
        return;   // Edges are measured from now on
    }
    // History for the comb: append this slice (a gap restarts the run).
    if (count > 0 && count < CVBS_LL_HIST / 2) {
        if (!ll->hist_valid || anchor > ll->hist_end || anchor < ll->hist_start) {
            ll->hist_start = anchor;
            ll->hist_valid = true;
        }
        for (size_t k = 0; k < count; k++) {
            ll->hist[(anchor + k) & (CVBS_LL_HIST - 1)] = line[k];
        }
        ll->hist_end = anchor + count;
        if (ll->hist_end - ll->hist_start > CVBS_LL_HIST) {
            ll->hist_start = ll->hist_end - CVBS_LL_HIST;
        }
    }
    if (!ll->line_valid || !ll->have_h_edge || count < 64) {
        ll->prev_valid = false;
        return;
    }
    const double line_samples = ll->line_samples;
    // The line's own H sync (classified ~4.7 us in, so at this end-of-line
    // decode the newest classified edge is this line's): window origin.
    double e = ll->last_h_edge - (double)anchor;
    if (e < -0.3 * line_samples || e > 0.3 * line_samples) {
        ll->prev_valid = false;
        return;
    }
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    const bool pal = (decoder->state.format != CVBS_FORMAT_NTSC);
    const double cycles = pal ? 283.7516 : 227.5;       // fsc / fH
    const double spc = line_samples / cycles;           // Samples per carrier cycle
    const double w = 2.0 * M_PI / spc;
    const double spu = line_samples / profile->line_us; // Line-locked samples per us
    int n = (int)(count > (size_t)FILTERED_LINE_MAX ? (size_t)FILTERED_LINE_MAX : count);
    // Raw-domain sync start (the edge carries the sync lowpass delay, as in
    // the picture path's windows).
    const double x0 = e - CVBS_SYNC_EDGE_DELAY_SAMPLES;

    // Continue the oscillator from the previous line (consecutive lines
    // only; a gap re-seeds it and breaks the V-switch chain).
    bool consecutive = false;
    double phase0 = 0.0;
    if (ll->osc_valid && anchor > ll->osc_anchor) {
        double gap = (double)(anchor - ll->osc_anchor);
        if (gap < 1.5 * line_samples) {
            phase0 = fmod(ll->osc_phase + ll->osc_w * gap, 2.0 * M_PI);
            consecutive = gap > 0.5 * line_samples;
        }
    }
    if (!consecutive) ll->prev_valid = false;
    ll->osc_phase = phase0;
    ll->osc_w = w;
    ll->osc_anchor = anchor;
    ll->osc_valid = true;

    // Composite chroma chain, as in a hardware composite vectorscope:
    //  1. chroma BANDPASS before demodulation - two cascaded stages of
    //     c[k] = x[k] - (x[k-d] + x[k+d]) / 2 with d = half a carrier cycle
    //     (peak at fsc, zero at DC; luma at 1 MHz down ~37 dB). Without it a
    //     luma STEP at a bar edge sits inside the demod window, correlates
    //     with the carrier and bows every transition off its straight line
    //     (real MS2130 EBU bars, 2026-11-14: "warpy instead of lines").
    //  2. demodulate against the line-locked carrier;
    //  3. symmetric Hann LOWPASS over two carrier cycles on both products
    //     (nulls at 2fsc).
    // Every stage is linear-phase and identical for U and V, so a transition
    // between two colours plots as the straight line between their vectors.
    // The burst goes through the same chain, so the burst-referenced gain
    // cancels the filters' gain at fsc.
    //  0. LINE-DELAY COMB ahead of all that: (x[t] - x[t - D]) / 2 with
    //     D = 1 line (NTSC, 227.5 cycles: chroma inverts, luma cancels) or
    //     2 lines (PAL, 567.5 cycles - the V-switch repeats every 2 lines).
    //     The bandpass alone still passes the fsc energy of a sharp luma
    //     STEP; NTSC's 180-deg-per-line carrier puts that leak on opposite
    //     sides on alternate lines and fans every transition into a wedge
    //     (real MS2130 SMPTE bars, 2026-11-14). On vertically uniform
    //     content the comb removes luma outright, as a hardware scope's
    //     comb does. D is the measured line length, fractional, read from
    //     the history ring with a Catmull-Rom interpolator; with no
    //     contiguous history (first line after the VBI) the line goes
    //     through the bandpass alone.
    const int d = (int)(spc * 0.5 + 0.5);
    double *bp1 = ll->pf_s, *bp = ll->pf_c, *pi = ll->pf_i, *pq = ll->pf_q;
    double *xc = ll->pf_n;
    bool combed = false;
    if (g_cvbs_vscope_comb && ll->hist_valid) {
        const double D = (pal ? 2.0 : 1.0) * line_samples;
        const double first = (double)anchor - D;           // k = 0
        const double fl = floor(first);
        const double f = first - fl;
        if (fl - 1.0 >= (double)ll->hist_start &&
            fl + (double)n + 2.0 < (double)ll->hist_end &&
            (double)ll->hist_end - (fl - 1.0) <= (double)CVBS_LL_HIST) {
            const double f2 = f * f, f3 = f2 * f;
            const double w0 = -0.5 * f3 + f2 - 0.5 * f;
            const double w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
            const double w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
            const double w3 = 0.5 * f3 - 0.5 * f2;
            uint64_t i0 = (uint64_t)fl;
            const int16_t *h = ll->hist;
            const uint64_t m = CVBS_LL_HIST - 1;
            // Contiguous copy of the partner span, then a plain 4-tap (the
            // picture path's form: four masked ring loads per sample did not
            // vectorise). g_comb_span is free here - the picture chain, the
            // only other user, runs after this tap in the same call.
            int16_t *sp = g_comb_span;
            for (int k = 0; k < n + 3; k++) sp[k] = h[(i0 - 1 + (uint64_t)k) & m];
            for (int k = 0; k < n; k++) {
                double past = w0 * sp[k] + w1 * sp[k + 1] + w2 * sp[k + 2] + w3 * sp[k + 3];
                xc[k] = 0.5 * ((double)line[k] - past);
            }
            combed = true;
        }
    }
    if (!combed) {
        for (int k = 0; k < n; k++) xc[k] = (double)line[k];
    }
    // The two cascaded half-cycle stages x[k] - (x[k-d] + x[k+d]) / 2, times
    // 1/4, as one 5-tap pass (identical response: gain 1 at fsc, zero at
    // DC); zero where either stage reached outside the line, as before.
    {
        const int d2 = 2 * d;
        for (int k = 0; k < d2 && k < n; k++) bp[k] = 0.0;
        for (int k = d2; k + d2 < n; k++) {
            bp[k] = 0.375 * xc[k] - 0.25 * (xc[k - d] + xc[k + d])
                  + 0.0625 * (xc[k - d2] + xc[k + d2]);
        }
        for (int k = (n - d2 > d2 ? n - d2 : d2); k < n; k++) bp[k] = 0.0;
        (void)bp1;
    }
    const double cd = cos(w), sd = sin(w);
    double c = 1.0, s = 0.0;
    for (int k = 0; k < n; k++) {
        if ((k & 255) == 0) {
            double ph = phase0 + w * (double)k;
            c = cos(ph);
            s = sin(ph);
        }
        pi[k] = bp[k] * c;
        pq[k] = bp[k] * s;
        double nc = c * cd - s * sd;
        s = s * cd + c * sd;
        c = nc;
    }

    // Burst: whole carrier cycles on the FLAT part of the envelope - TWO
    // carrier cycles in from each end of the profile window: one for the
    // envelope's own rise/fall (the window spans the full nominal burst;
    // the picture path's 1-sample trim reads PAL ~11% low) and one for the
    // bandpass's +-1-cycle reach. Measured on the Test Gen bars: chroma
    // level +4.5% (PAL) at a 1-cycle trim, flat within 0.3% from 2 cycles
    // (PAL keeps ~6 cycles, NTSC ~5).
    int b0 = (int)ceil(x0 + profile->burst_start_us * spu + 2.0 * spc);
    int b1 = (int)floor(x0 + profile->burst_end_us * spu - 2.0 * spc);
    bool have_burst = !(b0 < 2 * d || b1 > n - 2 * d || b1 - b0 < 4);
    double burst_amp = 0.0, burst_phase = 0.0;
    if (have_burst) {
        int n_cyc = (int)((double)(b1 - b0) / spc);
        if (n_cyc < 1) {
            have_burst = false;
        } else {
            b1 = b0 + (int)(n_cyc * spc + 0.5);
            double bsi = 0.0, bsq = 0.0;
            for (int k = b0; k < b1; k++) { bsi += pi[k]; bsq += pq[k]; }
            double bi = bsi * 2.0 / (double)(b1 - b0);
            double bq = bsq * 2.0 / (double)(b1 - b0);
            burst_amp = sqrt(bi * bi + bq * bq);
            burst_phase = atan2(bq, bi);
            // Gate on the filtered burst against the range (bandpass gain
            // at fsc is ~1 by the 1/4 normalisation).
            if (burst_amp < 0.02 * (double)range) have_burst = false;
        }
    }
    if (decoder->vscope->mode == GUI_VSCOPE_MODE_ADVANCED) {
        // The burst LEVEL for the absolute readout from the un-combed
        // band-pass: the comb's fractional (Catmull-Rom) line delay loses
        // a few % of the delayed carrier at 4 samples a cycle, which the
        // burst-referenced gain cancels but an absolute level does not
        // (read 75-77% of the Test Gen's 79%).
        double burst_amp_raw = 0.0;
        if (have_burst) {
            double si = 0.0, sq = 0.0;
            double bc = cos(phase0 + w * (double)b0), bs = sin(phase0 + w * (double)b0);
            for (int k = b0; k < b1; k++) {
                const double v = 0.375 * line[k] - 0.25 * ((double)line[k - d] + line[k + d])
                               + 0.0625 * ((double)line[k - 2 * d] + line[k + 2 * d]);
                si += v * bc;
                sq += v * bs;
                const double nbc = bc * cd - bs * sd;
                bs = bs * cd + bc * sd;
                bc = nbc;
            }
            burst_amp_raw = 2.0 * sqrt(si * si + sq * sq) / (double)(b1 - b0);
        }
        cvbs_vscope_ll_advanced(decoder, ll, line, n, x0, spu, spc, d, pal, profile,
                                have_burst, burst_amp, burst_amp_raw, burst_phase,
                                consecutive, picture_line);
        return;
    }
    if (!have_burst) { ll->prev_valid = false; return; }

    // PAL V-switch from the burst alternation between consecutive lines on
    // the continuous line-locked carrier (the picture path's convention).
    int vswitch = 1;
    if (pal) {
        if (!ll->prev_valid) {
            // No chain yet: V is ambiguous on this line - seed only.
            ll->prev_burst_phase = burst_phase;
            ll->prev_valid = true;
            return;
        }
        double step = burst_phase - ll->prev_burst_phase;
        while (step > M_PI) step -= 2.0 * M_PI;
        while (step < -M_PI) step += 2.0 * M_PI;
        vswitch = (step >= 0.0) ? 1 : -1;
    }
    ll->prev_burst_phase = burst_phase;
    ll->prev_valid = true;

    // Burst-locked rotation: the picture path's conventions exactly (see
    // decode_line_to_pixels). Gain: plot unit 1.0 = blanking..white, so the
    // burst maps to its standard amplitude - NTSC 20 IRE of 100 (0.2), PAL
    // 150 mV of 700 (3/14; the picture path's 0.2 is NTSC's value).
    double psi_expected = pal ? (-M_PI / 2.0 + (double)vswitch * (M_PI / 4.0))
                              : -M_PI / 2.0;
    double alpha = psi_expected - burst_phase;
    double ca = cos(alpha), sa = sin(alpha);
    double gain = (pal ? 3.0 / 14.0 : 0.2) / burst_amp;
    double vsw_gain = (double)vswitch * gain;

    // Hann lowpass over two carrier cycles (odd length, symmetric).
    enum { LL_HANN_MAX = 33 };
    double hann[LL_HANN_MAX];
    int hlen = 2 * (int)(spc + 0.5) + 1;
    if (hlen > LL_HANN_MAX) hlen = LL_HANN_MAX;
    int hh = hlen / 2;
    double hsum = 0.0;
    for (int j = 0; j < hlen; j++) {
        hann[j] = 0.5 - 0.5 * cos(2.0 * M_PI * (double)(j + 1) / (double)(hlen + 1));
        hsum += hann[j];
    }
    double hnorm = 2.0 / hsum;

    // One point per sample. The lowpass and bandpass reach bounds the span.
    const int lo = hh + 2 * d, hi = n - hh - 2 * d;
    int sys = pal ? GUI_VSCOPE_SYS_PAL : GUI_VSCOPE_SYS_NTSC;
    // Burst, envelope included (its rise/fall draws the line from the
    // centre, as on a hardware scope), V-switched like the picture: the
    // Standard view is the decoder's, one phase - every PAL burst at 135 deg
    // (NTSC 180 deg). The Advanced mode shows both PAL phases (135 / 225).
    int q0 = (int)floor(x0 + profile->burst_start_us * spu - spc);
    int q1 = (int)ceil(x0 + profile->burst_end_us * spu + spc);
    if (q0 < lo) q0 = lo;
    if (q1 > hi) q1 = hi;
    uint64_t pts = cvbs_vscope_ll_plot(ll, decoder->vscope, sys, hann, hlen, hnorm, ca, sa,
                                       gain, vsw_gain, q0, q1, 0, 0, NULL, NULL);
    // Active picture.
    int a0 = (int)ceil(x0 + profile->active_start_us * spu);
    int a1 = (int)floor(x0 + profile->active_end_us * spu);
    if (a0 < lo) a0 = lo;
    if (a1 > hi) a1 = hi;
    pts += cvbs_vscope_ll_plot(ll, decoder->vscope, sys, hann, hlen, hnorm, ca, sa,
                               gain, vsw_gain, a0, a1, 0, 0, NULL, NULL);
    if (pts > 0) gui_vectorscope_count_line(decoder->vscope);
}

// SECAM points at the panel rate: a Catmull-Rom curve through the decimated
// u / v (au / av; NULL = 0, the Advanced view's single axis) over decimated
// [i0, i1), neighbours clamped to [lo, hi], every stride-th panel sample -
// the weights tabled once per call (they were recomputed per point), the
// cells in one pass, then the shared count. Returns the points plotted.
static uint64_t cvbs_vscope_secam_points(gui_vectorscope_t *vs, const float *au, const float *av,
                                         int i0, int i1, int lo, int hi, int decim) {
    static int32_t cell[FILTERED_LINE_MAX + 64];
    enum { MAX_SUB = 64 };
    gui_vectorscope_break(vs);
    if (decim < 1) decim = 1;
    if (decim > MAX_SUB) decim = MAX_SUB;
    if (i1 - i0 < 2) return 0;
    const int st = vs->stride > 1 ? 2 : 1;
    // Weight tables for both phases of the stride (the first sub-sample
    // with an even panel index: (d * decim + k) & 1 == 0).
    double w[2][MAX_SUB][4];
    int nk[2];
    for (int ph = 0; ph < 2; ph++) {
        nk[ph] = 0;
        for (int k = st > 1 ? ph : 0; k < decim; k += st) {
            const double f = (double)k / (double)decim, f2 = f * f, f3 = f2 * f;
            w[ph][nk[ph]][0] = -0.5 * f3 + f2 - 0.5 * f;
            w[ph][nk[ph]][1] = 1.5 * f3 - 2.5 * f2 + 1.0;
            w[ph][nk[ph]][2] = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
            w[ph][nk[ph]][3] = 0.5 * f3 - 0.5 * f2;
            nk[ph]++;
        }
    }
    const double half = 0.5 * GUI_VSCOPE_GRID, kp = half / GUI_VSCOPE_FULL_SCALE;
    int m = 0;
    int xmin = GUI_VSCOPE_GRID, xmax = -1, ymin = GUI_VSCOPE_GRID, ymax = -1;
    for (int d = i0; d < i1 - 1; d++) {
        const int dm = d > lo ? d - 1 : d;
        const int dp = d + 2 <= hi ? d + 2 : d + 1;
        const double u0 = au ? au[dm] : 0.0, u1 = au ? au[d] : 0.0;
        const double u2 = au ? au[d + 1] : 0.0, u3 = au ? au[dp] : 0.0;
        const double v0 = av ? av[dm] : 0.0, v1 = av ? av[d] : 0.0;
        const double v2 = av ? av[d + 1] : 0.0, v3 = av ? av[dp] : 0.0;
        const int ph = st > 1 ? ((d * decim) & 1) : 0;
        const double (*t)[4] = w[ph];
        for (int j = 0; j < nk[ph]; j++) {
            const double u = t[j][0] * u0 + t[j][1] * u1 + t[j][2] * u2 + t[j][3] * u3;
            const double v = t[j][0] * v0 + t[j][1] * v1 + t[j][2] * v2 + t[j][3] * v3;
            const int x = (int)(half + u * kp);
            const int y = (int)(half - v * kp);
            const bool in = (unsigned)x < GUI_VSCOPE_GRID && (unsigned)y < GUI_VSCOPE_GRID;
            cell[m++] = in ? ((y << GUI_VSCOPE_GRID_SHIFT) | x) : -1;
            const int xl = in ? x : GUI_VSCOPE_GRID, xh = in ? x : -1;
            const int yl = in ? y : GUI_VSCOPE_GRID, yh = in ? y : -1;
            xmin = xl < xmin ? xl : xmin;
            xmax = xh > xmax ? xh : xmax;
            ymin = yl < ymin ? yl : ymin;
            ymax = yh > ymax ? yh : ymax;
        }
    }
    return cvbs_vscope_count(vs, GUI_VSCOPE_SYS_SECAM, cell, m, xmin, xmax, ymin, ymax);
}

// The band low-pass's gain at the rest carriers, +-78.125 kHz from the
// nominal block centre (a real symmetric FIR: even, real response). Its
// Hamming skirts are not flat that far in: the porch envelope read ~11% low
// (Test Gen 132 / 174 mV p-p as 118 / 157) until divided by it. Cached per
// filter build.
static double cvbs_secam_lp_gain_at_rest(const cvbs_decoder_t *decoder) {
    static double gain = 1.0;
    static unsigned gen = ~0u;
    if (gen != g_secam_coeffs_gen) {
        const double rate = cvbs_rate(decoder);
        const double f = 0.5 * (CVBS_SECAM_FOR_HZ - CVBS_SECAM_FOB_HZ);
        const int half = g_secam_lp_taps / 2;
        double h = 0.0;
        for (int t = 0; t < g_secam_lp_taps; t++) {
            h += g_secam_lp[t] * cos(2.0 * M_PI * f * (double)(t - half) / rate);
        }
        gain = fabs(h) > 0.1 ? fabs(h) : 1.0;
        gen = g_secam_coeffs_gen;
    }
    return gain;
}

// Advanced (transmitted) SECAM vectorscope line. decode-orc / tbc-analyse
// have no SECAM composite scope (FM chroma, no burst); this is the
// measurement view of what a SECAM line carries:
//  - its OWN colour difference only - D'B lines along U, D'R lines along V -
//    no receiver one-line pairing;
//  - referenced to the field-tracked rest carrier, not this line's own porch,
//    so a line's rest-carrier error shows as an offset (PAL Advanced's
//    flywheel against per-line burst lock);
//  - windows: Active (the picture demod: de-emphasised, concealed), Whole
//    (that demod in the active window; elsewhere the bell-free carrier
//    frequency where a carrier is present, the origin where it is blanked),
//    Burst = the back-porch rest carrier. VBI lines (Field: Whole) plot the
//    bell-free carrier frequency throughout (no picture demod runs there);
//  - readouts per field: rest-carrier error and line-to-line jitter, porch
//    carrier level against the line's sync, ident errors.
static void cvbs_vscope_secam_advanced(cvbs_decoder_t *decoder, const int16_t *src, int n,
                                       bool picture_line, int dec_count) {
    gui_vectorscope_t *vs = decoder->vscope;
    if (!picture_line && vs->field_view != GUI_VSCOPE_FIELD_WHOLE) return;
    const bool red = g_secam_line.is_red;
    const int c = red ? 1 : 0;
    const int decim = g_secam_decim > 0 ? g_secam_decim : 1;
    vs->m_secam = true;
    if (g_secam_line.porch_ok) {
        const double e = g_secam_line.porch_freq - (red ? CVBS_SECAM_FOR_HZ : CVBS_SECAM_FOB_HZ);
        vs->m_s_n[c]++;
        vs->m_s_sum[c] += e;
        vs->m_s_sq[c] += e * e;
        // Porch carrier peak-to-peak against this line's sync height
        // (300 mV): the analytic magnitude is half the carrier's peak.
        const int t0 = cvbs_us_to_samples(decoder, 1.0) - CVBS_SYNC_EDGE_DELAY_SAMPLES;
        const int t1 = cvbs_us_to_samples(decoder, 3.5) - CVBS_SYNC_EDGE_DELAY_SAMPLES;
        const int q0 = g_secam_line.p0 * decim, q1 = g_secam_line.p1 * decim;
        if (t0 >= 0 && t1 > t0 + 4 && q0 > t1 && q1 > q0 + 4 && q1 <= n) {
            double ts = 0.0, ps = 0.0;
            for (int k = t0; k < t1; k++) ts += src[k];
            for (int k = q0; k < q1; k++) ps += src[k];
            const double swing = ps / (double)(q1 - q0) - ts / (double)(t1 - t0);
            // The envelope's MEDIAN over the porch window (the decoder's
            // porch_env is a mean, pulled ~11% low by the carrier's rise at
            // the window start: Test Gen 132 / 174 mV read 118 / 156).
            double env[40];
            int ne = 0;
            for (int i = g_secam_line.p0; i < g_secam_line.p1 && i < dec_count && ne < 40; i++) {
                env[ne++] = hypot(g_secam_lpre[i], g_secam_lpim[i]);
            }
            if (swing > 0.0 && ne >= 5) {
                vs->m_s_mv[c] += 4.0 * cvbs_secam_median(env, ne) / cvbs_secam_lp_gain_at_rest(decoder)
                               / swing * 300.0;
                vs->m_s_mv_n[c]++;
            }
        }
        // Ident: consecutive lines must alternate D'R / D'B.
        if (g_secam_line.ident_decisive) {
            const int line = decoder->pll.current_line;
            if (vs->m_s_last_line >= 0 && line == vs->m_s_last_line + 1 &&
                red == vs->m_s_last_red) {
                vs->m_s_ident_err++;
            }
            vs->m_s_last_line = line;
            vs->m_s_last_red = red;
        }
    }

    // This line's own component (u01 / v01 units) over the window.
    const double dev = red ? CVBS_SECAM_DEV_DR_HZ : CVBS_SECAM_DEV_DB_HZ;
    const double scale = red ? CVBS_SECAM_V_SCALE : CVBS_SECAM_U_SCALE;
    const double ref = g_secam_line.field_zero;
    // The picture demod is relative to this line's own rest: re-reference
    // it to the field's (the de-emphasis passes DC at unity).
    const double own_off = (g_secam_line.zero - ref) / dev * scale;
    const double killer = g_secam_line.killer;
    int i0, i1;
    switch (vs->lines_view) {
        case GUI_VSCOPE_LINES_BURST: i0 = g_secam_line.p0; i1 = g_secam_line.p1; break;
        case GUI_VSCOPE_LINES_WHOLE: i0 = 0; i1 = dec_count; break;
        default: i0 = g_secam_line.a0; i1 = g_secam_line.a1; break;
    }
    if (i0 < 0) i0 = 0;
    if (i1 > dec_count) i1 = dec_count;
    if (i1 - i0 < 2) return;
    for (int i = i0; i < i1; i++) {
        double val = 0.0;
        if (picture_line && i >= g_secam_line.a0 && i < g_secam_line.a1) {
            val = (red ? g_secam_v[i] : g_secam_u[i]) + own_off;
        } else if (killer > 0.0 && hypot(g_secam_lpre[i], g_secam_lpim[i]) >= killer) {
            val = (g_secam_fref[i] - ref) / dev * scale;
        }
        g_secam_adv[i] = (float)val;
    }
    // At the panel rate, as the Standard SECAM plot (one axis).
    if (cvbs_vscope_secam_points(vs, red ? NULL : g_secam_adv, red ? g_secam_adv : NULL,
                                 i0, i1, i0, i1 - 1, decim) > 0) {
        gui_vectorscope_count_line(vs);
    }
}

// Decode a single video line from samples to RGB24 pixels.
// Luma: pre-filters the entire line, then resamples to the output width.
// Chroma (colour_mode AUTO): per-line burst-gated quadrature demodulation at
// the profile's BASEBAND fsc (4.43/3.58 MHz - NOT VHS color-under). The burst
// is measured in the line-local carrier frame; the same frame demodulates
// the active-area chroma, so rotating by the burst-derived reference cancels
// ALL line-start jitter (burst-locked demod). PAL's V-switch comes from the
// burst phase alternation between lines (+-90 degree steps). Weak or missing
// bursts (or SECAM, whose chroma is FM) suppress colour for that line and
// the pixel falls back to the exact legacy grayscale mapping.
// Luma kernel over the line BODY (half_taps .. n - half_taps): outer loop
// over taps, inner over samples, so each inner loop is a plain widening
// multiply-accumulate the vectoriser maps to SIMD (the former per-sample
// inner reduction over a runtime tap count stayed scalar: ~20k scalar MACs
// per line). The line edges are filtered separately (clamped).
static void cvbs_luma_kernel_body(const int16_t *src, int n,
                                  const cvbs_luma_kernel_t *kernel) {
    const int half_taps = kernel->taps / 2;
    const int end = n - half_taps;
    if (end <= half_taps) return;
    const int body = end - half_taps;
    int32_t *acc = g_fir_acc;
    {
        const int32_t c0 = kernel->coeffs[0];
        for (int i = 0; i < body; i++) acc[i] = (int32_t)src[i] * c0;
    }
    for (int k = 1; k < kernel->taps; k++) {
        const int32_t ck = kernel->coeffs[k];
        const int16_t *p = src + k;
        for (int i = 0; i < body; i++) acc[i] += (int32_t)p[i] * ck;
    }
    const int shift = kernel->shift;
    for (int i = 0; i < body; i++) {
        g_filtered_line[half_taps + i] = (int16_t)(acc[i] >> shift);
    }
}


#define CVBS_RECEIVER_SCOUT_SIZE 65536
#define CVBS_RECEIVER_FIELD_LINES 313
#define CVBS_SCOUT_PULSES 4096
#define CVBS_LIVE_VBLANK_PULSES 128
#define CVBS_RAW_TRAIN_DELAY_LINES 17
// Power of two covering the pre/post-VBI history (>20 lines at 200 MSPS).
#define CVBS_VBLANK_SAMPLES (1u << 19)

typedef struct {
    double start, width_us;
} cvbs_sync_pulse_t;

typedef struct {
    double equalizing_start, line_zero;
    int parity;
} cvbs_vblank_match_t;

typedef enum {
    CVBS_SCOUT_IDLE,
    CVBS_SCOUT_QUEUED,
    CVBS_SCOUT_READY,
} cvbs_scout_state_t;

typedef struct {
    double center, corner, threshold, span;
} cvbs_scout_result_t;

// One request per receiver. The display thread owns the input while idle;
// the worker owns it while queued. READY publishes the immutable result.
typedef struct {
    thrd_t thread;
    rb_event_t wake;
    atomic_int state;
    atomic_bool stop;
    float samples[CVBS_RECEIVER_SCOUT_SIZE];
    size_t count;
    unsigned tried_corners;
    double rate;
    const cvbs_baseband_profile_t *profile;
    cvbs_scout_result_t result;
    bool found;

    float integral[CVBS_RECEIVER_SCOUT_SIZE];
    float corrected[CVBS_RECEIVER_SCOUT_SIZE];
    double quantiles[CVBS_RECEIVER_SCOUT_SIZE / 8];
    double tips[1024], porches[1024];
    cvbs_sync_pulse_t pulses[CVBS_SCOUT_PULSES];
} cvbs_scout_worker_t;

// Fractional delay interpolation can straddle either edge of a line.
#define CVBS_COMB_PAD 8
typedef struct {
    int64_t start;
    int count;
    int16_t samples[FILTERED_LINE_MAX + 2 * CVBS_COMB_PAD];
} cvbs_corrected_line_t;

struct cvbs_receiver {
    cvbs_corrected_line_t comb_lines[3];  // Current, one-line NTSC and two-line PAL history
    unsigned comb_index;
    cvbs_scout_worker_t *worker;
    size_t scout_count, scout_end_pos;
    unsigned scout_phase;
    double scout_sum, scout_filter;
    double tail_integral, tail_weight;
    bool scout_pending;
    size_t sync_porch_pos, last_reslice_try;
    double sync_slice_step;
    double sync_corner, sync_center, sync_integral, sync_threshold, sync_span;
    double sync_lowpass, last_sync_sample, line_tip, applied_corner;
    bool sync_valid;
    size_t sync_attempt_pos, anchored_pos;
    size_t pending_vbi_pos, pending_eq, pending_h;
    unsigned tried_corners;
    cvbs_sync_pulse_t pulses[CVBS_LIVE_VBLANK_PULSES];
    unsigned pulse_head, pulse_count;
    double last_broad, last_wide_h, unconfirmed_h;
    size_t last_narrow_h;
    int wide_h_end;  // Trailing edge in the current raw line buffer
    int16_t raw_vblank[CVBS_VBLANK_SAMPLES];

    double corner, tip_shape[10];
    double last_fitted_corner, sync_fitted_corner;
    int measured_lines;
    double gains[5];
    unsigned gain_count;
    double gain_span;             // Last adaptive span used for a picture line
    double fixed_gain_span;       // Span locked by Levels: Fixed; zero until latched
    double gain_sum;              // Sum of this field's valid picture-line spans (valid_gains of them)
    cvbs_fixed_wait_t fixed_wait; // Levels: Fixed waiting to latch (cvbs_receiver_field)
    double front[CVBS_RECEIVER_FIELD_LINES];
    int front_count, eligible_lines, valid_gains;
    double common_front;
    bool common_front_valid;
};

// LEVELS: FIXED LATCHES AFTER LOCK, FROM WHOLE FIELDS (2026-12-17).
// What Fixed holds is measured once and never corrected, so it must not come
// from the start of a stream. It used to:
// - the direct path held the cold-start seed of one buffer
//   (cvbs_get_sync_threshold: the first 26 lines of the stream at 40 MSPS;
//   on the synthetic bars black 7 IRE low and white 9 IRE high, from every
//   start position);
// - the 50 ohm receiver held the span of the first line that had one, before
//   any vertical interval was found and before the coupling corner was fitted
//   (measured over random start positions: the held gain was anywhere from
//   0.08 to 3 times the right one; with a 6 kHz coupling corner 208 of 960
//   NTSC starts and 68 of 960 PAL starts gave a scrambled picture).
// The first field commits are no better. After the PLL locks, its line period
// is still converging (the integrator winds up while acquiring; the error
// decays over about three fields), so every line starts late and the porch
// window reads picture: measured 7 IRE and 5 IRE high in two whole verified
// fields in a row. The receiver's corner fit takes two or three fields as
// well, and its span moves 18 % between no correction and a 6 kHz corner.
// Auto heals from all of that by itself; a held level does not.
// So both latches wait for the same evidence: CVBS_FIXED_FIELDS whole fields
// in a row, each settled, that measure the same reference.
// - Whole: the field ended on a verified boundary (cadence and parity agree
//   with the boundary before it) and three quarters of its lines gave a
//   measurement under lock.
// - Settled (direct path only), two conditions:
//   - three quarters of the lines started within CVBS_PORCH_TRIM samples of
//     their sync, the margin the porch window is trimmed by, so the window
//     was on the porch;
//   - the decoder's own committed porch level, before this field, agrees
//     with what this field read, within the tolerance below. The porch
//     reading prefers the lines that sit on that committed level (the clean
//     subset, which keeps the post-VBI rise of an AC-coupled input out), so
//     while the committed level is still wrong the reading leans towards it.
//     Measured on a real capture (HackDAC PAL test card through the MISRC,
//     start sample 420,973): a partial first field seeded the level 6 IRE
//     high, the clean subset then held the lines of the post-VBI rise, and
//     the reading walked down from +3 IRE over 15 fields, 30 to 50 counts a
//     field: three fields agreed within the tolerance on the way, and Fixed
//     held black 2.1 IRE high. The all-lines mean of the same fields did not
//     move; only the choice of lines did.
// - The same: all of them within CVBS_FIXED_AGREE of the sync depth (direct:
//   back porch level; receiver: mean sync span). Both are independent of
//   picture content. On the receiver this also shows that the corner has
//   settled: the span moves 3 % per kHz of corner.
// Until then Fixed shows what Auto would show. Measured over 480 to 960
// random start positions per synthetic case (PAL, NTSC, SECAM; CVBS panel
// path, Tape Decode path, 50 ohm receiver DC-coupled and with 100 Hz, 6 kHz
// and 8 kHz corners) and 48 per real capture and path (HackDAC PAL and NTSC):
// numbers in cvbs_decoder_realtime_sync_rules.md, hard rule 11.
// With the 50 ohm input both latches run: the receiver's gain for the lines
// it restores, the levels below for the lines it cannot.
// If whole fields keep coming but never qualify (line timing that never
// settles, a level that changes from field to field: picture content through
// an AC-coupled input does that), there is no field to take the levels from.
// At the CVBS_FIXED_MAX_WAITth whole field Fixed then holds what Auto shows,
// as a switch to Fixed by hand would: Fixed must end up holding something,
// and Auto's levels average the fields. That is half a second, long after any
// acquisition. (Holding that field's own reading instead was 2 to 3 IRE off
// on an AC-coupled synthetic input whose picture level alternates by field.)
// The receiver's fallback holds the field's mean span, as its agreement does:
// the span does not follow picture content.
#define CVBS_FIXED_AGREE 0.015
enum { CVBS_FIXED_MAX_WAIT = 25, CVBS_PORCH_TRIM = 2 };

typedef enum {
    CVBS_FIXED_WAITING = 0,     // Keep waiting
    CVBS_FIXED_FROM_FIELD,      // The fields agree: hold what this field measured
    CVBS_FIXED_FROM_CURRENT,    // The wait is over without that: hold what Auto uses now
} cvbs_fixed_latch_t;

// One field has ended while Levels: Fixed waits: latch now, and from what?
static cvbs_fixed_latch_t cvbs_fixed_wait_field(cvbs_fixed_wait_t *wait, bool whole, bool settled,
                                                double reference, double tolerance) {
    if (!whole) {
        wait->count = 0;    // The fields that agree must be consecutive
        return CVBS_FIXED_WAITING;
    }
    bool agree = false;
    if (!settled) {
        wait->count = 0;
    } else {
        if (wait->count == CVBS_FIXED_FIELDS - 1) {
            double low = reference, high = reference;
            for (int i = 0; i < wait->count; i++) {
                if (wait->ref[i] < low) low = wait->ref[i];
                if (wait->ref[i] > high) high = wait->ref[i];
            }
            agree = high - low <= tolerance;
            for (int i = 1; i < wait->count; i++) wait->ref[i - 1] = wait->ref[i];
            wait->count--;
        }
        wait->ref[wait->count++] = reference;
    }
    if (wait->waited < CVBS_FIXED_MAX_WAIT) wait->waited++;
    if (agree) return CVBS_FIXED_FROM_FIELD;
    return wait->waited >= CVBS_FIXED_MAX_WAIT ? CVBS_FIXED_FROM_CURRENT : CVBS_FIXED_WAITING;
}

// Levels: Fixed on the receiver holds the gain (the sync span the picture is
// scaled by). Switching to Fixed while a picture is up holds the span in use.
// With no span yet (no signal, or straight after a reset) nothing is held
// here: cvbs_receiver_field latches once the signal is locked.
static void cvbs_receiver_set_level_mode(cvbs_decoder_t *decoder, cvbs_level_mode_t mode) {
    cvbs_receiver_t *receiver = decoder->receiver;
    if (receiver) {
        receiver->fixed_gain_span = mode == CVBS_LEVEL_MODE_FIXED ? receiver->gain_span : 0;
        memset(&receiver->fixed_wait, 0, sizeof(receiver->fixed_wait));
    }
}

static int cvbs_system_option_count(const cvbs_decoder_t *decoder) {
    return decoder->receiver ? 2 : 3;
}

static bool cvbs_receiver_supported(const cvbs_decoder_t *decoder) {
    return decoder->decoder_mode == CVBS_DECODER_MODE_CVBS &&
        (decoder->state.format == CVBS_FORMAT_PAL ||
         decoder->state.format == CVBS_FORMAT_NTSC);
}

static int cvbs_receiver_compare(const void *a, const void *b) {
    double left = *(const double *)a, right = *(const double *)b;
    return (left > right) - (left < right);
}

static double cvbs_receiver_median(double *values, size_t count) {
    qsort(values, count, sizeof(*values), cvbs_receiver_compare);
    return (values[(count - 1) / 2] + values[count / 2]) * 0.5;
}

static double cvbs_receiver_mean(const float *samples, int start, int stop) {
    double sum = 0;
    for (int i = start; i < stop; i++) sum += samples[i];
    return sum / (stop - start);
}

// Independent pulse widths, as in CvbsReceiver.RecoverBlanking. A wide
// H-sync must not inflate the range used for the equalizing pulses.
static const cvbs_sync_pulse_t *cvbs_nearest_pulse(const cvbs_sync_pulse_t *pulses,
                                                   int count, double at, double tolerance,
                                                   double min_width, double max_width) {
    int lo = 0, hi = count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (pulses[mid].start < at - tolerance) lo = mid + 1;
        else hi = mid;
    }
    const cvbs_sync_pulse_t *nearest = NULL;
    double best = tolerance;
    for (int i = lo; i < count && pulses[i].start <= at + tolerance; i++) {
        double distance = fabs(pulses[i].start - at);
        if (distance <= best && pulses[i].width_us >= min_width && pulses[i].width_us <= max_width) {
            nearest = &pulses[i];
            best = distance;
        }
    }
    return nearest;
}

static int cvbs_pulses_on_grid(const cvbs_sync_pulse_t *pulses, int count,
                               double start, double step, int length, double tolerance,
                               double min_width, double max_width) {
    int found = 0;
    for (int i = 0; i < length; i++) {
        found += cvbs_nearest_pulse(pulses, count, start + i * step, tolerance,
                                    min_width, max_width) != NULL;
    }
    return found;
}

static bool cvbs_match_vblank(const cvbs_sync_pulse_t *pulses, int count, double period,
                              const cvbs_baseband_profile_t *profile, double earliest_broad,
                              cvbs_vblank_match_t *match) {
    const int n = profile->eq_count;
    const double half = period * 0.5;
    const double section = n * half;
    const double tolerance = 0.075 * period;
    for (int i = 0; i < count; i++) {
        double broad = pulses[i].start;
        if (broad < earliest_broad || pulses[i].width_us < 18 || pulses[i].width_us > 31) continue;
        double before = broad - section;
        double after = broad + section;
        if (cvbs_pulses_on_grid(pulses, count, broad, half, n, tolerance, 18, 31) < n - 1 ||
            cvbs_pulses_on_grid(pulses, count, before, half, n, tolerance, 1.35, 3.45) < n - 2 ||
            cvbs_pulses_on_grid(pulses, count, after, half, n, tolerance, 1.35, 3.45) < n - 2) continue;

        int phases = 0;
        cvbs_vblank_match_t candidate = {0};
        for (int parity = 0; parity < 2; parity++) {
            double before_gap = profile->boundary_lines[parity];
            double after_gap = parity == 0 ? 0.5 : 1.0;
            double previous = before - before_gap * period;
            double following = after + section - half + after_gap * period;
            const cvbs_sync_pulse_t *first_h =
                cvbs_nearest_pulse(pulses, count, following, tolerance, 3.5, 13);
            if (!first_h ||
                cvbs_pulses_on_grid(pulses, count, previous, -period, 4, tolerance, 3.5, 13) < 3 ||
                cvbs_pulses_on_grid(pulses, count, following, period, 7, tolerance, 3.5, 13) < 6) continue;
            double line_zero = first_h->start - (before_gap + after_gap) * period - 3 * section + half;
            if (line_zero < 0) continue;
            candidate = (cvbs_vblank_match_t){before, line_zero, parity};
            phases++;
        }
        if (phases == 1) {
            *match = candidate;
            return true;
        }
    }
    return false;
}

// A sustained offset turns into a ramp in the inverse-filtered signal.
// Follow the local sync tip over line-sized windows. Interpolate between
// their centres so a window boundary cannot introduce a pulse edge.
static double cvbs_scout_remove_tip_drift(float *samples, int count, int line) {
    int previous_mid = 0;
    double previous_tip = 0;
    for (int start = 0; start + line <= count; start += line) {
        double tip = samples[start];
        for (int i = start + 1; i < start + line; i++) tip = fmin(tip, samples[i]);
        int mid = start + line / 2;
        if (start == 0) previous_tip = tip;
        double slope = (tip - previous_tip) / (mid - previous_mid);
        for (int i = previous_mid; i < mid; i++)
            samples[i] -= (float)(previous_tip + (i - previous_mid) * slope);
        previous_mid = mid;
        previous_tip = tip;
    }
    for (int i = previous_mid; i < count; i++) samples[i] -= (float)previous_tip;
    return previous_tip;
}

// The offline 50-ohm receiver tries these inverse AC-coupling corners on
// low-passed sync. Select a separator by horizontal and paired broad pulses.
static bool cvbs_receiver_try_corners(cvbs_scout_worker_t *worker, double mean, bool local_slice) {
    float *integral = worker->integral, *corrected = worker->corrected;
    double *quantiles = worker->quantiles, *tips = worker->tips, *porches = worker->porches;
    const int count = (int)worker->count;
    const double rate = worker->rate;
    const double us = rate / 1e6;
    double best_score = 0;
    double best_blanking = HUGE_VAL;
    const double period = worker->profile->line_us * us;
    bool found = false;
    for (int corner = 0; corner <= 10000; corner += 2000) {
        if (worker->tried_corners & (1u << (corner / 2000))) continue;
        double factor = 2 * M_PI * corner;
        for (int i = 0; i < count; i++) {
            corrected[i] = (float)(worker->samples[i] + factor * integral[i]);
        }
        double end_tip = local_slice
            ? cvbs_scout_remove_tip_drift(corrected, count, (int)llround(period)) : 0;
        const int nq = count / 8;
        for (int i = 0; i < nq; i++) quantiles[i] = corrected[i * 8];
        qsort(quantiles, (size_t)nq, sizeof(*quantiles), cvbs_receiver_compare);
        double low = quantiles[nq / 25], mid = quantiles[nq / 2];
        if (mid - low < 16) continue;
        double threshold = (low + mid) * 0.5;
        int start = -1, n = 0;
        for (int i = 1; i + (int)(10 * us) < count && n < 1024; i++) {
            if (corrected[i] <= threshold) {
                if (start < 0) start = i;
                continue;
            }
            if (start >= 0 && i - start >= 3.2 * us && i - start <= 13 * us) {
                tips[n] = cvbs_receiver_mean(corrected, start + (int)us,
                                             start + (int)(3 * us));
                int back_start = start + (int)(8.2 * us);
                int back_stop = start + (int)(9.1 * us);
                // Wide sync can extend past the nominal burst window. Sample
                // its early back porch relative to the measured trailing edge.
                if (i - start > 6.2 * us) {
                    back_start = i + (int)(0.6 * us);
                    back_stop = i + (int)(1.5 * us);
                }
                if (back_stop <= back_start) back_stop = back_start + 1;
                porches[n++] = cvbs_receiver_mean(corrected, back_start, back_stop);
            }
            start = -1;
        }
        if (n < 8) continue;
        double tip = cvbs_receiver_median(tips, (size_t)n);
        double blank = cvbs_receiver_median(porches, (size_t)n);
        if (blank - tip < 100) continue;
        threshold = (tip + blank) * 0.5;
        int broad = -count, pairs = 0, normal = 0, oversize = 0, pulse_count = 0;
        double broad_droop = 0;
        start = -1;
        for (int i = 1; i < count; i++) {
            if (corrected[i] <= threshold) {
                if (start < 0) start = i;
                continue;
            }
            if (start < 0) continue;
            double width = (i - start) / us;
            if (((width >= 1.35 && width <= 13) || (width >= 18 && width <= 31)) &&
                pulse_count < CVBS_SCOUT_PULSES) {
                worker->pulses[pulse_count++] = (cvbs_sync_pulse_t){start, width};
            }
            if (width > 22 && width < 30) {
                if (fabs(start - broad - period / 2) < 2 * us) {
                    pairs++;
                    if (local_slice) {
                        double early = cvbs_receiver_mean(corrected, start + (int)(3 * us), start + (int)(5 * us));
                        double late = cvbs_receiver_mean(corrected, start + (int)(19 * us), start + (int)(21 * us));
                        broad_droop += fabs(late - early);
                    }
                }
                broad = start;
            }
            normal += width > 3.5 && width < 6;
            oversize += width > 40;
            start = -1;
        }
        double score = 20 * pairs + 0.05 * normal - 10 * oversize;
        // Each verified pair contributes to the score. Charge its residual
        // tip droop on the same basis: averaging only the penalty lets
        // one long crossing outweigh a whole train of flat sync tips.
        if (local_slice) score -= 100 * broad_droop / (blank - tip);
        cvbs_vblank_match_t match;
        bool recovered = pulse_count < CVBS_SCOUT_PULSES &&
            cvbs_match_vblank(worker->pulses, pulse_count, period, worker->profile, 0, &match);
        double blanking = recovered ? match.equalizing_start : HUGE_VAL;
        if (!recovered && pairs < 2) continue;
        // Prefer a complete earlier train, then use the pulse score among
        // candidates that see the same field.
        if (blanking >= best_blanking - period / 2 &&
            (blanking > best_blanking + period / 2 || score <= best_score)) continue;
        best_score = score;
        best_blanking = blanking;
        // The live filter resumes at the end of the scout window in the
        // original sample domain, so undo the local tip subtraction here.
        worker->result = (cvbs_scout_result_t){mean, corner, threshold + end_tip, blank - tip};
        found = true;
    }
    return found;
}

static bool cvbs_receiver_acquire(cvbs_scout_worker_t *worker) {
    const int count = (int)worker->count;
    double mean = cvbs_receiver_mean(worker->samples, 0, count);
    double sum = 0;
    for (int i = 0; i < count; i++) {
        sum += (worker->samples[i] - mean) / worker->rate;
        worker->integral[i] = (float)sum;
    }
    // Keep the global slice when it works. A field-end step can move the
    // vertical train outside it even though the pulse edges remain intact.
    if (cvbs_receiver_try_corners(worker, mean, false)) return true;
    if (!cvbs_receiver_try_corners(worker, mean, true)) return false;
    // The stripe occupied only part of the field. Use the typical line
    // baseline for future integration rather than the biased window mean.
    int line = (int)llround(worker->profile->line_us * worker->rate / 1e6);
    int lines = count / line;
    for (int i = 0; i < lines; i++) {
        worker->quantiles[i] = cvbs_receiver_mean(worker->samples, i * line, (i + 1) * line);
    }
    worker->result.center = cvbs_receiver_median(worker->quantiles, lines);
    return true;
}

static int cvbs_scout_thread(void *opaque) {
    cvbs_scout_worker_t *worker = opaque;
    for (;;) {
        rb_event_wait(&worker->wake);
        if (atomic_load(&worker->stop)) return 0;
        if (atomic_load_explicit(&worker->state, memory_order_acquire) != CVBS_SCOUT_QUEUED) continue;
        worker->found = cvbs_receiver_acquire(worker);
        atomic_store_explicit(&worker->state, CVBS_SCOUT_READY, memory_order_release);
    }
}

static cvbs_receiver_t *cvbs_receiver_create(void) {
    cvbs_receiver_t *receiver = calloc(1, sizeof(*receiver));
    if (!receiver) return NULL;
    cvbs_scout_worker_t *worker = calloc(1, sizeof(*worker));
    if (!worker) {
        free(receiver);
        return NULL;
    }
    receiver->worker = worker;
    atomic_init(&worker->state, CVBS_SCOUT_IDLE);
    atomic_init(&worker->stop, false);
    if (rb_event_init(&worker->wake) != 0 ||
        thrd_create_with_priority(&worker->thread, cvbs_scout_thread, worker,
                                  THRD_PRIORITY_NORMAL) != thrd_success) {
        rb_event_destroy(&worker->wake);
        free(worker);
        free(receiver);
        return NULL;
    }
    return receiver;
}

static void cvbs_receiver_destroy(cvbs_receiver_t *receiver) {
    if (!receiver) return;
    cvbs_scout_worker_t *worker = receiver->worker;
    atomic_store(&worker->stop, true);
    rb_event_signal(&worker->wake);
    thrd_join(worker->thread, NULL);
    rb_event_destroy(&worker->wake);
    free(worker);
    free(receiver);
}

static void cvbs_receiver_reset(cvbs_receiver_t *receiver, bool keep_fixed_gain) {
    if (!receiver) return;
    // A queued job owns its storage until the worker publishes READY.
    // Clearing scout_pending makes that result stale without waiting.
    cvbs_scout_worker_t *worker = receiver->worker;
    double fixed_span = keep_fixed_gain ? receiver->fixed_gain_span : 0;
    memset(receiver, 0, sizeof(*receiver));
    receiver->fixed_gain_span = fixed_span;
    receiver->worker = worker;
}

static inline void cvbs_receiver_extend_tail(cvbs_receiver_t *r, double sample,
                                             double interval, double alpha) {
    r->scout_filter += alpha * (sample - r->scout_filter);
    r->tail_integral += interval * (r->scout_filter - 2 * M_PI * 80 * r->tail_integral);
    r->tail_weight += interval * (1 - 2 * M_PI * 80 * r->tail_weight);
}

static void cvbs_receiver_adopt_scout(cvbs_decoder_t *decoder, cvbs_receiver_t *r, double rate) {
    cvbs_scout_worker_t *worker = r->worker;
    if (atomic_load_explicit(&worker->state, memory_order_acquire) != CVBS_SCOUT_READY) return;

    size_t pos = decoder->global_sample_pos;
    bool usable = r->scout_pending && pos - r->scout_end_pos < 0.080 * rate &&
                  !(r->sync_valid && r->anchored_pos >= r->scout_end_pos);
    if (r->scout_pending) r->sync_attempt_pos = pos;
    if (usable) {
        if (worker->found) {
            cvbs_scout_result_t result = worker->result;
            if (r->scout_phase) {
                double interval = r->scout_phase / rate;
                double alpha = 1 - exp(-2 * M_PI * 500000 * interval);
                cvbs_receiver_extend_tail(r, r->scout_sum / r->scout_phase, interval, alpha);
            }
            // The scout's centered integral ends at zero. Advance from
            // there using just the tail already consumed by the decoder.
            // Both filter states now describe the sample before this block.
            r->sync_integral = r->tail_integral - result.center * r->tail_weight;
            r->sync_lowpass = r->scout_filter;
            r->last_sync_sample = r->sync_lowpass + 2 * M_PI * result.corner * r->sync_integral;
            r->sync_corner = r->applied_corner = result.corner;
            r->sync_center = result.center;
            r->sync_span = result.span;
            r->sync_threshold = result.threshold;
            r->sync_porch_pos = 0;
            r->sync_slice_step = 0;
            r->line_tip = 0;
            r->last_fitted_corner = r->sync_fitted_corner = 0;
            if (!r->sync_valid && r->anchored_pos == 0) {
                cvbs_ntsc_break_sequence(decoder);
                decoder->vsync.have_field = false;
            }
            r->sync_valid = true;
            r->tried_corners |= 1u << ((unsigned)result.corner / 2000);
            decoder->last_filtered_above = r->last_sync_sample > r->sync_threshold;
            decoder->vsync.eq_run = 0;
            decoder->vsync.v_run = 0;
            r->pulse_head = r->pulse_count = 0;
            r->last_broad = r->last_wide_h = r->unconfirmed_h = 0;
            r->pending_vbi_pos = 0;
        } else {
            r->tried_corners = 0;
            r->sync_valid = false;
            r->pulse_head = r->pulse_count = 0;
            r->last_broad = r->last_wide_h = r->unconfirmed_h = 0;
            r->pending_vbi_pos = 0;
        }
        decoder->vsync.in_pulse = false;
    }
    r->scout_pending = false;
    r->scout_count = r->scout_phase = 0;
    r->scout_sum = 0;
    atomic_store_explicit(&worker->state, CVBS_SCOUT_IDLE, memory_order_release);
}

// Feed only samples whose decode is already complete. This function does
// bounded decimation; the worker performs quantile sorting and scores corners.
static void cvbs_receiver_feed_scout(cvbs_decoder_t *decoder, cvbs_receiver_t *r,
                                    const int16_t *buf, size_t count, double rate) {
    cvbs_scout_worker_t *worker = r->worker;
    size_t pos = decoder->global_sample_pos;
    if (!r->scout_pending &&
        (atomic_load_explicit(&worker->state, memory_order_acquire) != CVBS_SCOUT_IDLE ||
         (r->sync_attempt_pos && pos - r->sync_attempt_pos <
             (r->sync_valid ? 0.080 * rate :
              cvbs_profile(decoder)->field_cadence_lines * cvbs_nominal_line_period(decoder))) ||
         (r->sync_valid && pos - r->anchored_pos < 0.080 * rate))) {
        r->scout_count = r->scout_phase = 0;
        r->scout_sum = 0;
        return;
    }

    unsigned stride = (unsigned)fmax(1.0, floor(rate / 2e6));
    double scout_rate = rate / stride;
    size_t target = (size_t)fmin(CVBS_RECEIVER_SCOUT_SIZE, ceil(scout_rate * 0.027));
    double alpha = 1.0 - exp(-2 * M_PI * 500000 / scout_rate);
    double interval = 1 / scout_rate;
    for (size_t i = 0; i < count; i++) {
        r->scout_sum += buf[i];
        if (++r->scout_phase < stride) continue;
        double sample = r->scout_sum / r->scout_phase;
        r->scout_phase = 0;
        r->scout_sum = 0;
        if (r->scout_pending) {
            cvbs_receiver_extend_tail(r, sample, interval, alpha);
            continue;
        }
        if (r->scout_count == 0) r->scout_filter = sample;
        r->scout_filter += alpha * (sample - r->scout_filter);
        worker->samples[r->scout_count++] = (float)r->scout_filter;
        if (r->scout_count < target) continue;

        worker->count = r->scout_count;
        worker->rate = scout_rate;
        worker->profile = cvbs_profile(decoder);
        worker->tried_corners = r->tried_corners;
        r->tail_integral = r->tail_weight = 0;
        r->scout_end_pos = pos - (count - i - 1);
        r->scout_pending = true;
        atomic_store_explicit(&worker->state, CVBS_SCOUT_QUEUED, memory_order_release);
        rb_event_signal(&worker->wake);
    }
}

// verified: the field ended on a verified boundary (cvbs_start_field_anchored).
static void cvbs_receiver_field(cvbs_decoder_t *decoder, bool verified) {
    cvbs_receiver_t *r = decoder->receiver;
    if (!r) return;
    double fitted_corner = -1;
    if (r->measured_lines >= 24) {
        double peak = 0, trough = 0;
        for (int i = 0; i < 10; i++) {
            peak = fmax(peak, -r->tip_shape[i]);
            trough = i == 0 ? -r->tip_shape[i] : fmin(trough, -r->tip_shape[i]);
        }
        if (trough > 0 && peak - trough < 0.005 * peak) {
            fitted_corner = 0;
        } else if (trough > 0) {
            double mean = 0, covariance = 0, variance = 0, error = 0;
            for (int i = 0; i < 10; i++) {
                r->tip_shape[i] = log(-r->tip_shape[i]);
                mean += r->tip_shape[i] / 10;
                covariance += (i - 4.5) * r->tip_shape[i];
            }
            double slope = covariance / 82.5;
            for (int i = 0; i < 10; i++) {
                double delta = r->tip_shape[i] - mean;
                double residual = delta - slope * (i - 4.5);
                variance += delta * delta;
                error += residual * residual;
            }
            // Four 4fsc samples per log-domain measurement in the reference.
            double corner = -slope * cvbs_profile(decoder)->fsc_hz / (2 * M_PI);
            if (corner >= 0 && corner <= 15000 && error < 0.05 * variance) {
                fitted_corner = corner;
            }
        }
    }
    if (fitted_corner >= 0) r->corner = fitted_corner;

    // A single field can overestimate the corner when sync-tip samples
    // are still settling. Require two agreeing fits before using it for
    // sync, then smooth further updates so the broad-pulse gaps stay open.
    if (fitted_corner > 0 && r->last_fitted_corner > 0 &&
        fabs(fitted_corner - r->last_fitted_corner) < 0.15 * r->last_fitted_corner) {
        if (r->sync_fitted_corner > 0) {
            r->sync_fitted_corner += 0.25 * (fitted_corner - r->sync_fitted_corner);
        } else {
            r->sync_fitted_corner = 0.5 * (fitted_corner + r->last_fitted_corner);
        }
    }
    r->last_fitted_corner = fitted_corner;
    memset(r->tip_shape, 0, sizeof(r->tip_shape));
    r->measured_lines = 0;
    r->common_front_valid = r->front_count >= 24 &&
        r->front_count >= 0.6 * r->eligible_lines;
    if (r->common_front_valid) {
        r->common_front = cvbs_receiver_median(r->front, (size_t)r->front_count);
    }
    r->front_count = 0;
    r->eligible_lines = 0;

    // Levels: Fixed takes its gain HERE, from whole fields, never from a line
    // (the rule and its reasons: above CVBS_FIXED_AGREE). Before the first
    // vertical interval is found the line counter is free-running and the
    // coupling corner is not fitted: a "picture line" can be any line, its
    // tip and porch windows can sit on picture content, and its span is
    // whatever is there.
    // The span also depends on the corner in use, and the corner fit takes
    // two or three fields to settle (measured from one start position: 8913
    // Hz, then 9566 Hz, spans 1134 and 1117, before 5901 Hz and a span of
    // 1278). Two fields can agree on a wrong span that way, to 1.6 % in that
    // start; three within CVBS_FIXED_AGREE did not in any of 4800 starts, and
    // an explicit "this field's fit confirms its corner" condition on top of
    // it changed nothing in any of them, so there is none.
    // Until the latch Fixed scales by the rolling median, exactly as Auto.
    if (decoder->level_mode == CVBS_LEVEL_MODE_FIXED && r->fixed_gain_span == 0) {
        const bool whole_field = verified &&
            4 * r->valid_gains >= 3 * cvbs_profile(decoder)->picture_lines;
        const double field_span = r->valid_gains > 0 ? r->gain_sum / r->valid_gains : 0;
        // Agreement or the end of the wait: either way this field's mean
        // span (the fallback reason: above CVBS_FIXED_AGREE).
        if (cvbs_fixed_wait_field(&r->fixed_wait, whole_field, true,
                                  field_span, CVBS_FIXED_AGREE * field_span) != CVBS_FIXED_WAITING) {
            r->fixed_gain_span = field_span;
        }
    }
    r->gain_sum = 0;

    if (r->valid_gains < 24) r->gain_count = 0;
    r->valid_gains = 0;
}

// Apply the offline receiver's trapezoidal inverse, porch clamp, sync-span
// gain and guarded front-porch ramp in line order. Use a trailing gain median
// and the previous field's front-porch median so no future lines are needed.
static bool cvbs_receiver_restore(cvbs_decoder_t *decoder, const int16_t *src,
                                  int n, int16_t *out, cvbs_levels_t *levels) {
    cvbs_receiver_t *r = decoder->receiver;
    if (!r || !decoder->pll.locked) return false;
    const cvbs_baseband_profile_t *p = cvbs_profile(decoder);
    const double rate = cvbs_rate(decoder);
    const int delay = CVBS_SYNC_EDGE_DELAY_SAMPLES;
    const int t0 = cvbs_us_to_samples(decoder, 1.25) - delay;
    const int t1 = cvbs_us_to_samples(decoder, 3.45) - delay;
    int b0 = cvbs_us_to_samples(decoder, p->burst_end_us + 0.4) - delay;
    int b1 = cvbs_us_to_samples(decoder, p->active_start_us - 0.2) - delay;
    if (r->wide_h_end > 0) {
        b0 = r->wide_h_end + cvbs_us_to_samples(decoder, 0.6);
        b1 = r->wide_h_end + cvbs_us_to_samples(decoder, 1.5);
    }
    const int f0 = cvbs_us_to_samples(decoder, p->active_end_us + 0.15) - delay;
    const int f1 = cvbs_us_to_samples(decoder, p->line_us - 0.2) - delay;
    if (t0 < 0 || t1 - t0 < 10 || b0 >= b1 || b1 >= n) return false;

    const int y = decoder->pll.current_line;
    double factor = 2 * M_PI * r->corner / rate;
    static float restored[FILTERED_LINE_MAX];
    double integral = 0;
    for (int x = 0; x < n; x++) {
        integral += src[x];
        restored[x] = (float)(src[x] + factor * (integral - 0.5 * src[x]));
    }
    double blank = cvbs_receiver_mean(restored, b0, b1);
    double span = blank - cvbs_receiver_mean(restored, t0, t1);
    unsigned count = r->gain_count < 5 ? r->gain_count : 5;
    double gains[5];
    memcpy(gains, r->gains, count * sizeof(*gains));
    double typical = count ? cvbs_receiver_median(gains, count) : span;
    bool picture = cvbs_picture_line(p, y);
    bool have_front = factor > 0 && picture && f0 > b1 && f1 <= n && f1 - f0 >= 4;
    double residual = 0, spread = 0, slope = 0, dc_offset = 0;
    int ramp_start = b1 - 1;
    if (have_front) {
        int mid = (f0 + f1) / 2;
        residual = cvbs_receiver_mean(restored, f0, f1) - blank;
        spread = fabs(cvbs_receiver_mean(restored, f0, mid) - cvbs_receiver_mean(restored, mid, f1));
        // Integrating ADC offset adds a linear ramp. A picture transition
        // can also move the line mean: require the two porches to corroborate
        // the predicted ramp before removing it from either sync or video.
        double porch_distance = 0.5 * (f0 + f1 - b0 - b1);
        double mean = integral / n;
        double predicted = mean * factor * porch_distance;
        if (fabs(residual) > 0.08 * typical && spread < 0.045 * typical &&
            fabs(predicted - residual) < 0.08 * typical) {
            slope = residual / porch_distance;
            dc_offset = slope / factor;
            blank -= slope * (0.5 * (b0 + b1 - 1));
            span -= slope * (0.5 * (b0 + b1 - t0 - t1));
            ramp_start = 0;
            residual = 0;
        }
    }
    if (y >= 20 && y < 250 && y < decoder->field_height - 12) {
        for (int i = 0; i < 10; i++) {
            double at = t0 + (i + 0.5) * rate / p->fsc_hz;
            int lo = (int)at;
            r->tip_shape[i] += src[lo] - dc_offset + (at - lo) * (src[lo + 1] - src[lo]);
        }
        r->measured_lines++;
    }
    if (span < 100) return false;
    if (!count) typical = span;
    bool valid_gain = span >= 0.6 * typical && span <= 1.5 * typical;
    // Fixed needs the measured porch even when a gain step is unsuitable
    // for updating the rolling gain estimate.
    if (!valid_gain && r->fixed_gain_span == 0) return false;
    if (valid_gain && picture) {
        r->gain_span = typical;
        r->valid_gains++;
        r->gain_sum += span;    // Fixed latches from the field mean (cvbs_receiver_field)
        memmove(r->gains + 1, r->gains, 4 * sizeof(*r->gains));
        r->gains[0] = span;
        if (r->gain_count < 5) r->gain_count++;
    }

    if (valid_gain && factor > 0 && picture) {
        r->eligible_lines++;
        if (have_front && fabs(residual) < 0.1 * typical && spread < 0.045 * typical) {
            if (r->front_count < CVBS_RECEIVER_FIELD_LINES) {
                r->front[r->front_count++] = residual;
            }
            double drift = residual - r->common_front;
            if (ramp_start != 0 && r->common_front_valid && fabs(drift) < 0.08 * typical) {
                slope = drift / (0.5 * (f0 + f1 - 1) - ramp_start);
            }
        }
    }
    // Fixed holds the gain only. The blanking reference still comes from
    // this line, and the rolling span still validates the porch measurements.
    double gain_span = r->fixed_gain_span > 0 ? r->fixed_gain_span : typical;
    const int32_t white = 20000;
    double scale = white * (decoder->state.format == CVBS_FORMAT_PAL ? 0.429 : 0.40) / gain_span;
    for (int x = 0; x < n; x++) {
        double sample = (restored[x] - blank - slope * (x > ramp_start ? x - ramp_start : 0)) * scale;
        out[x] = (int16_t)fmax(-32768, fmin(32767, sample));
    }
    levels->black_level = 0;
    levels->white_level = white;
    return true;
}

// Frame comb uses two previous visits to the same interlaced picture line.
// A and C have the same subcarrier phase, B the opposite. Store only the
// current sample-rate geometry. The spatial decoder is the allocation fallback.
enum { NTSC_FIELD_ROWS = (CVBS_NTSC_FULL_HEIGHT + 1) / 2 };
struct cvbs_ntsc_history {
    int stride;
    double phase_step;
    struct {
        int64_t start;
        int length;
        bool restored;
        double burst_phase, burst_amp;
    } line[2][2 * NTSC_FIELD_ROWS];
    uint8_t newest[2 * NTSC_FIELD_ROWS];
    int16_t aligned[2][FILTERED_LINE_MAX];
    uint8_t stationary[FILTERED_LINE_MAX];
    int16_t displayed_y[2 * NTSC_FIELD_ROWS][CVBS_NTSC_FULL_WIDTH_4FSC];
    _Alignas(double) unsigned char storage[];
};

static double (*cvbs_ntsc_carrier(struct cvbs_ntsc_history *h, double step))[2] {
    double (*carrier)[2] = (double (*)[2])h->storage;
    if (h->phase_step != step) {
        // Burst and picture use the same line-local reference.
        for (int k = 0; k < h->stride; k++) {
            carrier[k][0] = cos(k * step);
            carrier[k][1] = sin(k * step);
        }
        h->phase_step = step;
    }
    return carrier;
}

static void cvbs_align_frame_line(const int16_t *past, int n, int half, double shift, int16_t *aligned) {
    int offset = (int)floor(shift);
    double fraction = shift - offset;
    // Four-tap fractional delay, with fixed-point coefficients for the
    // sample loop. Only the interior is read by the motion/comb code.
    double f = fraction;
    int w0 = (int)lrint(-128 * f * (1 - f) * (1 - f));
    int w2 = (int)lrint(128 * f * (1 + 4 * f - 3 * f * f));
    int w3 = (int)lrint(-128 * f * f * (1 - f));
    int w1 = 256 - w0 - w2 - w3;
    const int16_t *q = past + half + 1 + offset;
    int k = half + 1, end = n - half - 2;
    if (w1 == 256 && !w0 && !w2 && !w3) {
        memcpy(aligned + k, q, (size_t)(end - k) * sizeof(*q));
        return;
    }
#if defined(__SSE2__)
    // The signed 8-bit-fraction cubic fits two tap pairs per 32-bit lane.
    // Pack with saturation, identical to the scalar tail.
    __m128i w01 = _mm_set_epi16(w1, w0, w1, w0, w1, w0, w1, w0);
    __m128i w23 = _mm_set_epi16(w3, w2, w3, w2, w3, w2, w3, w2);
    for (; k + 8 <= end; k += 8, q += 8) {
        __m128i a = _mm_loadu_si128((const __m128i *)(q - 1));
        __m128i b = _mm_loadu_si128((const __m128i *)q);
        __m128i c = _mm_loadu_si128((const __m128i *)(q + 1));
        __m128i d = _mm_loadu_si128((const __m128i *)(q + 2));
        __m128i lo = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(a, b), w01),
                                   _mm_madd_epi16(_mm_unpacklo_epi16(c, d), w23));
        __m128i hi = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(a, b), w01),
                                   _mm_madd_epi16(_mm_unpackhi_epi16(c, d), w23));
        _mm_storeu_si128((__m128i *)(aligned + k),
                         _mm_packs_epi32(_mm_srai_epi32(lo, 8), _mm_srai_epi32(hi, 8)));
    }
#endif
    for (; k < end; k++, q++) {
        int v = (w0 * q[-1] + w1 * q[0] + w2 * q[1] + w3 * q[2]) >> 8;
        aligned[k] = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
    }
}

static const uint8_t *cvbs_ntsc_frame_comb(cvbs_decoder_t *dec, const int16_t *src, int n, int64_t start,
                                           int active, int end, int half, int range, bool restored,
                                           double *chroma) {
    int row = dec->pll.current_line;
    if (row < 0 || row >= NTSC_FIELD_ROWS || half < 1 || !dec->vsync.have_field || dec->ntsc_wait_for_anchor) return NULL;
    row += dec->state.current_field ? NTSC_FIELD_ROWS : 0;
    int stride = cvbs_us_to_samples(dec, cvbs_profile(dec)->line_us) + 8;
    if (stride < n || stride > FILTERED_LINE_MAX + 8) return NULL;
    struct cvbs_ntsc_history *h = dec->ntsc_history;
    if (!h || h->stride != stride) {
        free(h);
        dec->ntsc_history = h =
            calloc(1, sizeof(*h) + stride * (2 * sizeof(double) + 4u * NTSC_FIELD_ROWS * sizeof(int16_t)));
        if (!h) return NULL;
        h->stride = stride;
    }
    int b = h->newest[row], c = b ^ 1;
    int16_t *samples = (int16_t *)(h->storage + 2 * sizeof(double) * stride);
    int16_t *prev = samples + (b * 2 * NTSC_FIELD_ROWS + row) * stride;
    int16_t *older = samples + (c * 2 * NTSC_FIELD_ROWS + row) * stride;
    double period = cvbs_rate(dec) * cvbs_profile(dec)->line_us / 1e6;
    bool used = false;
    int limit = n;
    for (int bank = 0; bank < 2; bank++) {
        if (h->line[bank][row].restored != restored ||
            fabs((start - h->line[bank][row].start) / period - (bank == b ? 525 : 1050)) > 0.3)
            limit = 0;
        else if (limit > h->line[bank][row].length)
            limit = h->line[bank][row].length;
    }
    int lo = cvbs_us_to_samples(dec, cvbs_profile(dec)->burst_start_us) + half;
    int hi = cvbs_us_to_samples(dec, cvbs_profile(dec)->burst_end_us) - 2 * half;
    double step = 2 * M_PI * cvbs_profile(dec)->fsc_hz / cvbs_rate(dec);
    double (*carrier)[2] = cvbs_ntsc_carrier(h, step);
    double phase = 0, amp = 0;
    if (hi > lo && lo >= 0 && hi + half <= n) {
        double re = 0, im = 0;
        for (int k = lo; k < hi; k++) {
            int v = src[k] - src[k + half]; // cancel porch DC
            re += v * carrier[k][0];
            im -= v * carrier[k][1];
        }
        phase = atan2(im, re);
        amp = hypot(re, im) / (hi - lo);
    }
    if (amp > range / 30 && limit > 4 * half + 4 && h->line[b][row].burst_amp > 0.5 * amp &&
        h->line[b][row].burst_amp < 2 * amp && h->line[c][row].burst_amp > 0.5 * amp &&
        h->line[c][row].burst_amp < 2 * amp) {
        int16_t *prev_line = h->aligned[0], *older_line = h->aligned[1];
        double db = remainder(phase - h->line[b][row].burst_phase + M_PI, 2 * M_PI) / step;
        double dc = remainder(phase - h->line[c][row].burst_phase, 2 * M_PI) / step;
        // Allow sub-sample jitter but never align to a different carrier cycle.
        if (fabs(db) <= half && fabs(dc) <= half) {
            cvbs_align_frame_line(prev, limit, half, db, prev_line);
            cvbs_align_frame_line(older, limit, half, dc, older_line);
            // Keep a half-cycle guard on both
            // sides of each motion decision so a moving edge cannot bleed in.
            memset(h->stationary, 0, n);
            int stop = limit - 3 * half - 2;
            if (stop > end) stop = end;
            for (int i = active; i < stop; i += 8 * half) {
                int next = i + 8 * half;
                if (next > stop) next = stop;
                int same = 0, motion = 0, luma_sum = 0, carrier_peak = 0;
                for (int k = i - half; k < next + half; k++) {
                    int diff = src[k] - prev_line[k];
                    int pair = diff + src[k + half] - prev_line[k + half];
                    int across = abs(src[k] + prev_line[k] - src[k + half] - prev_line[k + half]);
                    if (across > carrier_peak) carrier_peak = across;
                    luma_sum += pair;
                    int change = abs(src[k] - older_line[k]);
                    if (change > same) same = change;
                    if (abs(pair) > motion) motion = abs(pair);
                }
                // Detect a coherent luma step below the peak motion threshold.
                if (same > range / 10 || motion > range / 5 ||
                    abs(luma_sum) > (next - i + 2 * half) * (range / 40)) continue;
                // A one-frame hue flash can have unchanged luma and make
                // A match C exactly. In a spatially flat patch its colour
                // disagreement would become a carrier in temporal luma.
                bool flash = false;
                for (int k = i - half; carrier_peak > range / 5 && k < next + half; k++) {
                    int across = src[k] + prev_line[k] - src[k + half] - prev_line[k + half];
                    if (abs(across) > range / 5 &&
                        fabs((src[k] - chroma[k]) - (src[k + half] - chroma[k + half])) < range / 50) {
                        flash = true;
                        break;
                    }
                }
                if (flash) continue;
                memset(h->stationary + i, 1, next - i);
                used = true;
            }
            // Overlapping guards must all see the original spatial estimate.
            for (int i = active; i < stop; i += 8 * half) {
                if (!h->stationary[i]) continue;
                int next = i + 8 * half;
                if (next > stop) next = stop;
                for (int k = i; k < next; k++)
                    chroma[k] = 0.5 * (src[k] - prev_line[k]);
            }
        }
    }
    memcpy(older, src, n * sizeof(*src));
    h->line[c][row].burst_amp = amp;
    h->line[c][row].burst_phase = phase;
    h->line[c][row].length = n;
    h->line[c][row].start = start;
    h->line[c][row].restored = restored;
    h->newest[row] = c;
    return used ? h->stationary : NULL;
}

static inline double cvbs_ntsc_text_luma(double y, int left, int width, double f, double inv, double limit) {
    double sum = g_pf_y[left + 2 * width] - g_pf_y[left - width];
    double next = g_pf_y[left + 2 * width + 1] - g_pf_y[left - width + 1];
    double surround = (sum + f * (next - sum)) * (inv / 3.0);
    double detail = 0.28 * (y - surround);
    return y + (detail < -limit ? -limit : detail > limit ? limit : detail);
}

// Limit the residual dot crawl at a fixed display pixel only where the
// waveform motion test agrees. Drop the old value immediately on a step.
static inline double cvbs_ntsc_settle_y(double y, int16_t *history, bool stationary, int range) {
    double previous = *history;
    if (stationary && fabs(y - previous) < range / 30.0) y += 0.80 * (previous - y);
    *history = (int16_t)(y < -32768 ? -32768 : y > 32767 ? 32767 : y);
    return y;
}

// At the panel's NTSC rate, consecutive display pixels normally advance
// one sample each. Split at the occasional repeated/skipped sample, so the
// active-picture filter and RGB matrix can read contiguous vectors.
#if CVBS_AVX2
CVBS_AVX2_TARGET static inline __m256d cvbs_window4(const double *prefix, int width) {
    return _mm256_loadu_pd(prefix + width) - _mm256_loadu_pd(prefix);
}

CVBS_AVX2_TARGET static inline __m128i cvbs_code4(__m256d x) {
    x = _mm256_max_pd(_mm256_setzero_pd(), _mm256_min_pd(_mm256_set1_pd(255), x));
    return _mm256_cvttpd_epi32(x + _mm256_set1_pd(0.5));
}

// Four independent output pixels per vector. Prefix differences stay in
// double precision even on the far right of a bright line.
CVBS_AVX2_TARGET static int cvbs_ntsc_rgb4(uint8_t *pixels, int run, int ix, int cx, double g0, double ds,
                                           int half, int wl, int range, int black, double ri, double rq,
                                           double gi, double gq, double bi, double bq,
                                           const uint8_t *stationary, int16_t *history) {
    const __m256d inv = _mm256_set1_pd(1.0 / half), cap = _mm256_set1_pd(range / 64.0);
    __m256d f = _mm256_set1_pd(g0) + _mm256_setr_pd(0, 1, 2, 3) * _mm256_set1_pd(ds);
    int j = 0;
    for (; j + 4 <= run; j += 4) {
        const double *left = g_pf_y + cx + j - half / 2;
        __m256d mean = cvbs_window4(left, half);
        __m256d y = (mean + f * (cvbs_window4(left + 1, half) - mean)) * inv;
        __m256d wide = cvbs_window4(left - half, 3 * half);
        wide =
            (wide + f * (cvbs_window4(left - half + 1, 3 * half) - wide)) * _mm256_set1_pd(1.0 / (3 * half));
        y += _mm256_max_pd(-cap, _mm256_min_pd(cap, _mm256_set1_pd(0.28) * (y - wide)));
        if (history) {
            if (stationary) {
                uint32_t bits;
                memcpy(&bits, stationary + ix + j, sizeof(bits));
                __m256d still = _mm256_castsi256_pd(_mm256_cmpgt_epi64(
                    _mm256_cvtepu8_epi64(_mm_cvtsi32_si128((int)bits)), _mm256_setzero_si256()));
                __m256d prev =
                    _mm256_cvtepi32_pd(_mm_cvtepi16_epi32(_mm_loadl_epi64((const __m128i *)(history + j))));
                __m256d delta = prev - y, limit = _mm256_set1_pd(range / 30.0);
                still = _mm256_and_pd(still, _mm256_and_pd(_mm256_cmp_pd(delta, limit, _CMP_LT_OQ),
                                                           _mm256_cmp_pd(delta, -limit, _CMP_GT_OQ)));
                y += _mm256_and_pd(still, _mm256_set1_pd(0.8) * delta);
            }
            __m128i values = _mm256_cvttpd_epi32(y);
            _mm_storel_epi64((__m128i *)(history + j), _mm_packs_epi32(values, values));
        }
        __m256d floor = _mm256_set1_pd(RF_DISPLAY_BLACK_255);
        __m256d level = floor + (y - _mm256_set1_pd(black)) *
                                    _mm256_set1_pd((RF_DISPLAY_WHITE_255 - RF_DISPLAY_BLACK_255) / range);
        level = _mm256_max_pd(floor, _mm256_min_pd(_mm256_set1_pd(255), level));
        __m256d i = cvbs_window4(g_pf_i + cx + j - half, wl), q = cvbs_window4(g_pf_q + cx + j - half, wl);
        __m128i r = cvbs_code4(level + i * _mm256_set1_pd(ri) + q * _mm256_set1_pd(rq));
        __m128i g = cvbs_code4(level + i * _mm256_set1_pd(gi) + q * _mm256_set1_pd(gq));
        __m128i b = cvbs_code4(level + i * _mm256_set1_pd(bi) + q * _mm256_set1_pd(bq));
        __m128i rgb = _mm_or_si128(r, _mm_or_si128(_mm_slli_epi32(g, 8), _mm_slli_epi32(b, 16)));
        rgb = _mm_shuffle_epi8(rgb, _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1));
        _mm_storel_epi64((__m128i *)(pixels + 3 * j), rgb);
        int tail = _mm_extract_epi32(rgb, 2);
        memcpy(pixels + 3 * j + 8, &tail, 4);
        f += _mm256_set1_pd(4 * ds);
    }
    return j;
}
#endif

static bool cvbs_vector_supported(void) {
#if CVBS_AVX2
    return g_cvbs_vector && __builtin_cpu_supports("avx2") != 0;
#else
    (void)g_cvbs_vector;
    return false;
#endif
}

static void cvbs_ntsc_active_rgb(uint8_t *restrict pixels, int count, int32_t pos, int32_t step,
                                 double center, double spp, int half, int wl, int range, int black, double ca,
                                 double sa, double gain, const uint8_t *stationary, int16_t *restrict history,
                                 bool vectorized) {
    double chroma_scale = 510.0 * gain / wl;
    double ri = 1.140 * ca * chroma_scale, rq = -1.140 * sa * chroma_scale;
    double gi = (-0.395 * sa - 0.581 * ca) * chroma_scale;
    double gq = (-0.395 * ca + 0.581 * sa) * chroma_scale;
    double bi = 2.032 * sa * chroma_scale, bq = 2.032 * ca * chroma_scale;
    double inv_half = 1.0 / half;
    double ys = (RF_DISPLAY_WHITE_255 - RF_DISPLAY_BLACK_255) / range;
    while (count > 0) {
        int ix = pos >> 16, cx = (int)center;
        int run = count;
        while (run > 1 && (((pos + (run - 1) * step) >> 16) != ix + run - 1 ||
                           (int)(center + (run - 1) * spp) != cx + run - 1))
            run /= 2;
        double g0 = center - cx;
        int first = 0;
#if CVBS_AVX2
        if (vectorized)
            first = cvbs_ntsc_rgb4(pixels, run, ix, cx, g0, spp - 1, half, wl, range, black, ri, rq, gi, gq,
                                   bi, bq, stationary, history);
#else
        (void)vectorized;
#endif
        for (int j = first; j < run; j++) {
            int k = cx + j, p = ix + j;
            int left = k - half / 2;
            double mean = g_pf_y[left + half] - g_pf_y[left];
            double next = g_pf_y[left + half + 1] - g_pf_y[left + 1];
            double y = (mean + (g0 + j * (spp - 1)) * (next - mean)) * inv_half;
            bool still = stationary && stationary[p];
            y = cvbs_ntsc_text_luma(y, left, half, g0 + j * (spp - 1), inv_half, range / 64.0);
            if (history) y = cvbs_ntsc_settle_y(y, history + j, still, range);
            double level = RF_DISPLAY_BLACK_255 + (y - black) * ys;
            level = level < RF_DISPLAY_BLACK_255 ? RF_DISPLAY_BLACK_255 : level > 255 ? 255 : level;
            int c0 = k - half;
            double i = g_pf_i[c0 + wl] - g_pf_i[c0];
            double q = g_pf_q[c0 + wl] - g_pf_q[c0];
            double r = level + ri * i + rq * q, g = level + gi * i + gq * q, b = level + bi * i + bq * q;
            pixels[3 * j] = (uint8_t)((r < 0 ? 0 : r > 255 ? 255 : r) + 0.5);
            pixels[3 * j + 1] = (uint8_t)((g < 0 ? 0 : g > 255 ? 255 : g) + 0.5);
            pixels[3 * j + 2] = (uint8_t)((b < 0 ? 0 : b > 255 ? 255 : b) + 0.5);
        }
        count -= run;
        pixels += 3 * run;
        if (history) history += run;
        pos += run * step;
        center += run * spp;
    }
}

// The generic pixel loop's per-line constants, for cvbs_pixels4 below.
typedef struct {
    int n;                              // line samples (read bound)
    bool picture_line;
    int ax0, ax1;                       // leveled (active) pixel window
    double black, ire_per_count;        // luma -> IRE
    double hybrid_black_ire, inv_hybrid_span;
    bool colour;                        // burst-locked quadrature line (PAL, NTSC outside CVBS mode)
    int chroma_half, luma_width, wl;    // windows: I/Q half width, luma box, snapped I/Q length
    double luma_inv, norm, ca, sa, gain, vsw_gain;
    bool secam;                         // SECAM FM chroma line
    int secam_dec_count, secam_decim;
} cvbs_pixel_run_t;

#if CVBS_AVX2
// The generic pixel loop, four pixels per vector, for every line the NTSC
// path above does not take: PAL colour, SECAM and gray lines, full width
// (leveled active window and hybrid background alike). Same arithmetic as
// the scalar loop in decode_line_to_pixels, operation for operation.
//
// WHY (2026-12-17): the scalar loop measured 75% of the PAL line decode
// (~53 cycles per pixel, 3.6 s of every 10 s of signal on an i9-7980XE).
// With it the PAL panel decode cost 1.05x real time and SECAM 1.23x, the
// display thread fell behind and BUF_DISPLAY overran after 7 s (SECAM) /
// 20 s (PAL): the "unstable after 5-10 seconds" report. NTSC, which got
// its vector path on 2026-11-23, stayed at 0.73x.
//
// Handles whole groups of four interior pixels: consecutive pixels one
// sample apart with every window unclamped. Returns the pixels written
// (0 when the group at px is not eligible: a line edge, or the sample the
// nominal scale skips about every 107 pixels); the caller's scalar loop
// does that pixel and calls again. *xcf advances in colour mode only, as
// in the scalar loop.
CVBS_AVX2_TARGET static int cvbs_pixels4(uint8_t *pixels, int px, int px_end, int32_t pos, int32_t step,
                                         double *xcf, double spp, const cvbs_pixel_run_t *r) {
    const int n = r->n;
    const __m256d zero = _mm256_setzero_pd(), one = _mm256_set1_pd(1.0);
    const __m256d black = _mm256_set1_pd(r->black), ire_per_count = _mm256_set1_pd(r->ire_per_count);
    const __m256d ax0 = _mm256_set1_pd(r->ax0), ax1 = _mm256_set1_pd(r->ax1);
    const __m128i pack = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    const int lw = r->luma_width, half = r->chroma_half;
    double x = *xcf;
    int done = 0;
    for (; px + done + 4 <= px_end; done += 4) {
        __m256d ire, u01 = zero, v01 = zero;
        const __m256d pxd = _mm256_add_pd(_mm256_set1_pd(px + done), _mm256_setr_pd(0, 1, 2, 3));
        __m256d leveled = zero;
        if (r->picture_line)
            leveled = _mm256_and_pd(_mm256_cmp_pd(pxd, ax0, _CMP_GE_OQ), _mm256_cmp_pd(pxd, ax1, _CMP_LT_OQ));
        if (r->colour) {
            // The scalar loop adds spp once per pixel: keep its exact values.
            const double x1 = x + spp, x2 = x1 + spp, x3 = x2 + spp;
            const int cx = (int)x;
            if ((int)x3 != cx + 3 || cx - half < 1 || cx + 3 + half > n || cx - lw / 2 < 0 ||
                cx + 3 - lw / 2 >= n - lw)
                break;
            const __m256d f = _mm256_sub_pd(_mm256_setr_pd(x, x1, x2, x3),
                                            _mm256_add_pd(_mm256_set1_pd(cx), _mm256_setr_pd(0, 1, 2, 3)));
            const double *left = g_pf_y + cx - lw / 2;
            const __m256d mean = cvbs_window4(left, lw), next = cvbs_window4(left + 1, lw);
            const __m256d y = (mean + f * (next - mean)) * _mm256_set1_pd(r->luma_inv);
            ire = (y - black) * ire_per_count;
            const __m256d norm = _mm256_set1_pd(r->norm);
            const __m256d ic = cvbs_window4(g_pf_i + cx - half, r->wl) * norm;
            const __m256d qc = cvbs_window4(g_pf_q + cx - half, r->wl) * norm;
            const __m256d ca = _mm256_set1_pd(r->ca), sa = _mm256_set1_pd(r->sa);
            const __m256d uc = ic * ca - qc * sa, vc = ic * sa + qc * ca;
            u01 = vc * _mm256_set1_pd(r->gain);
            v01 = uc * _mm256_set1_pd(r->vsw_gain);
            x = x3 + spp;
        } else {
            const int32_t p = pos + done * step;
            const int idx = p >> 16;
            if (idx < 0 || ((p + 3 * step) >> 16) != idx + 3 || idx + 4 > n - 1) break;
            const __m128i a = _mm_cvtepi16_epi32(_mm_loadl_epi64((const __m128i *)(g_filtered_line + idx)));
            const __m128i b = _mm_cvtepi16_epi32(_mm_loadl_epi64((const __m128i *)(g_filtered_line + idx + 1)));
            const __m128i frac = _mm_and_si128(
                _mm_add_epi32(_mm_set1_epi32(p), _mm_mullo_epi32(_mm_set1_epi32(step), _mm_setr_epi32(0, 1, 2, 3))),
                _mm_set1_epi32(0xFFFF));
            const __m256d ft = _mm256_cvtepi32_pd(frac) * _mm256_set1_pd(1.0 / 65536.0);
            ire = (_mm256_cvtepi32_pd(a) + ft * _mm256_cvtepi32_pd(_mm_sub_epi32(b, a)) - black) * ire_per_count;
            if (r->secam && r->picture_line && r->secam_dec_count > 0 && px + done + 3 >= r->ax0 &&
                px + done < r->ax1) {
                // Nearest decimated sample per pixel, active window only.
                double u4[4] = {0, 0, 0, 0}, v4[4] = {0, 0, 0, 0};
                int dec = idx / r->secam_decim, rem = idx % r->secam_decim;
                for (int j = 0; j < 4; j++) {
                    if (px + done + j >= r->ax0 && px + done + j < r->ax1) {
                        const int d = dec < r->secam_dec_count ? dec : r->secam_dec_count - 1;
                        u4[j] = g_secam_u[d];
                        v4[j] = g_secam_v[d];
                    }
                    if (++rem == r->secam_decim) {
                        rem = 0;
                        dec++;
                    }
                }
                u01 = _mm256_loadu_pd(u4);
                v01 = _mm256_loadu_pd(v4);
            }
        }
        // Hybrid split: studio-swing mapping in the leveled window
        // (rf_display_level), the IRE-domain background mapping elsewhere.
        __m256d lev = _mm256_max_pd(ire * _mm256_set1_pd(0.01), zero);
        lev = _mm256_div_pd(_mm256_set1_pd(RF_DISPLAY_BLACK_255) +
                                _mm256_set1_pd(RF_DISPLAY_WHITE_255 - RF_DISPLAY_BLACK_255) * lev,
                            _mm256_set1_pd(255.0));
        lev = _mm256_min_pd(lev, one);
        const __m256d bg = (ire - _mm256_set1_pd(r->hybrid_black_ire)) * _mm256_set1_pd(r->inv_hybrid_span);
        __m256d dy = _mm256_blendv_pd(bg, lev, leveled);
        dy = _mm256_min_pd(_mm256_max_pd(dy, zero), one);
        __m256d r01 = dy + _mm256_set1_pd(1.140) * v01;
        __m256d g01 = dy - _mm256_set1_pd(0.395) * u01 - _mm256_set1_pd(0.581) * v01;
        __m256d b01 = dy + _mm256_set1_pd(2.032) * u01;
        r01 = _mm256_min_pd(_mm256_max_pd(r01, zero), one);
        g01 = _mm256_min_pd(_mm256_max_pd(g01, zero), one);
        b01 = _mm256_min_pd(_mm256_max_pd(b01, zero), one);
        const __m256d scale = _mm256_set1_pd(255.0), round = _mm256_set1_pd(0.5);
        const __m128i ri = _mm256_cvttpd_epi32(r01 * scale + round);
        const __m128i gi = _mm256_cvttpd_epi32(g01 * scale + round);
        const __m128i bi = _mm256_cvttpd_epi32(b01 * scale + round);
        __m128i rgb = _mm_or_si128(ri, _mm_or_si128(_mm_slli_epi32(gi, 8), _mm_slli_epi32(bi, 16)));
        rgb = _mm_shuffle_epi8(rgb, pack);
        uint8_t *out = pixels + 3 * (px + done);
        _mm_storel_epi64((__m128i *)out, rgb);
        const int tail = _mm_extract_epi32(rgb, 2);
        memcpy(out + 8, &tail, 4);
    }
    if (r->colour) *xcf = x;
    return done;
}

// Whether cvbs_pixels4 is worth calling at this pixel scale (samples per
// pixel). A group needs three steps to advance exactly three samples, which
// one start position in 1 - 3 |spp - 1| allows, and none at all from a third
// of a sample off: there every call returned 0 and the scalar loop still did
// every pixel. That is the capture-rate decode (Tape Decode, or the CVBS
// direct feed without a resampler): 40 MSPS is 2.26 samples per PAL pixel,
// and its line decode ran 31 % slower with the vector path offered
// (measured 2026-12-17, i9-7980XE). Line decode with / without it, PAL
// colour: 0.77 at 0.81 samples per pixel, 0.45 at 1.00, 0.55 at 1.13, 0.53
// at 1.24, then 1.05 at 1.30 and 1.41 at 1.35.
static bool cvbs_pixels4_scale_ok(double spp) {
    return fabs(spp - 1.0) < 0.25;
}
#endif

static void decode_line_to_pixels(cvbs_decoder_t *decoder,
                                  const int16_t *samples, size_t sample_count,
                                  const cvbs_levels_t *levels,
                                  uint8_t *pixels, int pixel_width) {
    if (!decoder || !samples || !levels || !pixels || pixel_width <= 0) return;

    // Always decode the full line (sync + blanking + active).
    // Active vs Full is decided at render time by cropping the src rectangle.
    if (sample_count < 16) return;

    const int16_t *src = samples;
    int n = (int)sample_count;

    // ABSOLUTE carrier anchor: the sample-stream position of the line
    // buffer's k=0 (the first sample after the previous wrap). Captured
    // before the trims below so it spans the buffer's real content.
    uint64_t carrier_anchor = decoder->global_sample_pos + 1
                               - (uint64_t)sample_count;

    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    int full_line_samples = cvbs_us_to_samples(decoder, profile->line_us);
    if (n > full_line_samples) n = full_line_samples;
    if (n > FILTERED_LINE_MAX) n = FILTERED_LINE_MAX;
    if (n < 16) return;
    const int64_t ring0 = (int64_t)decoder->global_sample_pos - (int64_t)sample_count;
    cvbs_receiver_t *receiver = decoder->receiver;
    cvbs_levels_t receiver_levels = *levels;
    bool receiver_restored = false;
    if (receiver && cvbs_receiver_supported(decoder)) {
        receiver->comb_index = (receiver->comb_index + 1) % 3;
        cvbs_corrected_line_t *line = &receiver->comb_lines[receiver->comb_index];
        int16_t *out = line->samples + CVBS_COMB_PAD;
        receiver_restored = cvbs_receiver_restore(decoder, src, n, out, &receiver_levels);
        line->count = receiver_restored ? n : 0;
        if (receiver_restored) {
            line->start = ring0;
            for (int k = 0; k < CVBS_COMB_PAD; k++) {
                line->samples[k] = out[0];
                out[n + k] = out[n - 1];
            }
            src = out;
        }
    }

    // SUB-SAMPLE LINE PLACEMENT (see g_cvbs_subsample_line): the buffer's
    // offset from this line's own sync origin, bounded so a stream jump or
    // an unsnapped VBI line can never shift a line by more than a few
    // samples. The pixel loop places LUMA by it (the fraction interpolated:
    // kernel output on gray lines, the box mean through the prefix sum on
    // colour lines); chroma takes the nearest whole-sample window, where a
    // half-sample position is far below its bandwidth. Ring index of src[0]
    // = global_sample_pos - sample_count (the loop stores each sample at
    // its pre-increment index and wraps after the increment).
    double line_off = 0.0;
    if (g_cvbs_subsample_line && decoder->pll.locked) {
        double off = decoder->pll.phase - (double)sample_count;
        if (off > -4.0 && off < 4.0) line_off = off;
    }


    // Pre-calculate level normalization (fixed-point: multiply by 255, divide by range)
    // DC restoration: this line's black is the committed black shifted by
    // the line's own measured back-porch offset (the mid-line clamp in
    // gui_cvbs_process_buffer), so a sagging baseline decodes at the right
    // brightness line by line. The gain (range) is the field's.
    int32_t black = receiver_levels.black_level;
    int32_t range = receiver_levels.white_level - black;
    if (range < 1) range = 1;
    if (!receiver_restored && decoder->pll.locked && decoder->dc_offset_valid) {
        black += (int32_t)lrint(decoder->dc_offset);
    }
    cvbs_luma_kernel_t kernel = cvbs_select_luma_kernel(decoder);
    const int half_taps = kernel.taps / 2;

    // =========================================================================
    // Pass 1: Apply kernel filter to entire line (one convolution per sample)
    // This is O(n * taps) but we only do it once, not per output pixel
    // =========================================================================

    // Handle left edge (first half_taps samples) - clamp to edge
    for (int i = 0; i < half_taps && i < n; i++) {
        int32_t sum = 0;
        for (int k = 0; k < kernel.taps; k++) {
            int idx = i - half_taps + k;
            if (idx < 0) idx = 0;
            sum += src[idx] * kernel.coeffs[k];
        }
        g_filtered_line[i] = (int16_t)(sum >> kernel.shift);
    }

    // Main body (cvbs_luma_kernel_body): skipped when the line will decode
    // in colour - the colour path takes its luma from the chroma window's
    // box mean and only reads the kernel output within chroma_half + 1 of
    // the line ends, which the edge passes cover (half_taps >= 5 > 4 + 1).
    // If the burst gate turns the line gray, the body runs then.
    int end = n - half_taps;
    const bool colour_possible = (decoder->colour_mode == CVBS_COLOUR_AUTO) &&
        !(decoder->state.format == CVBS_FORMAT_SECAM && decoder->pll.locked);
    // A vectorscope-only feed (pixels_wanted false) needs the sync, porch
    // and vectorscope work only: no luma kernel, chroma chain or pixel loop.
    // A shed frame (display-thread overload) skips the same work.
    const bool want_pixels = decoder->pixels_wanted && !decoder->shed_frame;
    bool luma_body_done = false;
    if (!colour_possible && want_pixels) {
        cvbs_luma_kernel_body(src, n, &kernel);
        luma_body_done = true;
    }

    // Handle right edge (last half_taps samples) - clamp to edge
    for (int i = end; i < n; i++) {
        int32_t sum = 0;
        for (int k = 0; k < kernel.taps; k++) {
            int idx = i - half_taps + k;
            if (idx >= n) idx = n - 1;
            sum += src[idx] * kernel.coeffs[k];
        }
        g_filtered_line[i] = (int16_t)(sum >> kernel.shift);
    }

    // =========================================================================
    // Full-frame hybrid split (tbc-tools analyse HYBRID mode): the active
    // horizontal window of PICTURE lines keeps the leveled studio-swing
    // mapping; everything else - VBI lines plus the blanking/sync/burst
    // regions of picture lines - uses the fixed IRE-domain hybrid
    // background mapping (constants shared with the RF preview, translated
    // from tbc-tools' OutputWriter offsets) so the EQ/broad pulse trains and
    // any VBI data (teletext/VITS) stay readable at CRT/production-panel
    // contrast BELOW active black. The background keeps the decoded chroma
    // wherever a usable burst gates the colour decode on that line (tbc's
    // hybrid chroma mode; burstless lines decode gray either way). The
    // split is POSITIONAL like tbc's activeVideoStart/End check and the RF
    // preview's verified active_x0/x1, derived from the SAME profile active
    // window (sync-edge-delay compensated) the render crop uses.
    // =========================================================================
    bool pal625 = (decoder->state.format != CVBS_FORMAT_NTSC);
    int line_now = decoder->pll.current_line;
    bool picture_line = cvbs_picture_line(profile, line_now);
    int s0 = cvbs_us_to_samples(decoder, profile->active_start_us)
             - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    int s1 = cvbs_us_to_samples(decoder, profile->active_end_us)
             - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    // NOMINAL horizontal scale: one line_us across the frame width (the
    // render crop's mapping, cvbs_render_frame). The buffer's actual count
    // n walks 908/909 (NTSC at 14.3 MHz; 1145/1146 PAL) as the whole-sample
    // wrap slides along the 908.84-sample period, so scaling by n stretched
    // each line by up to 1/909: measured on an exact analytic composite as
    // +0.7 px spikes at the right of the frame every ~6 lines (+0.25 px at
    // a quarter width). n is only the read bound below.
    const double map_n = profile->line_us * cvbs_rate(decoder) * 1e-6;
    const double spp = map_n / (double)pixel_width;   // samples per pixel
    int ax0 = (int)ceil((double)s0 / spp);
    int ax1 = (int)floor((double)s1 / spp);
    if (ax0 < 0) ax0 = 0;
    if (ax1 > pixel_width) ax1 = pixel_width;
    if (ax1 < ax0) ax1 = ax0;
    // Hybrid background mapping in the IRE domain (see gui_rf_preview.h):
    // PAL 0 IRE blanking renders ~57/255 dark grey; PAL's deep (-42.9 IRE)
    // sync tip clamps at the floor - the CRT/production-panel VBI contrast
    // of tbc-tools' hybrid mode (an earlier per-line contrast-stretch stood
    // in for this; the fixed IRE-domain mapping is the real tbc model).
    double hybrid_black_ire = pal625 ? RF_HYBRID_BLACK_IRE_PAL
                                     : RF_HYBRID_BLACK_IRE_NTSC;
    double hybrid_span_ire = pal625 ? RF_HYBRID_SPAN_IRE_PAL
                                    : RF_HYBRID_SPAN_IRE_NTSC;

    // =========================================================================
    // Chroma setup
    // =========================================================================
    // SECAM: the FM-chroma path replaces the burst-gated quadrature entirely
    // (the D'R/D'B block decoded per line; see the SECAM section). PAL/NTSC
    // keep the burst-locked demod below.
    bool secam_active = (decoder->colour_mode == CVBS_COLOUR_AUTO) &&
                        (decoder->state.format == CVBS_FORMAT_SECAM) &&
                        decoder->pll.locked;
    const uint8_t *stationary = NULL;
    bool pal = pal625;  // PAL/SECAM 625
    bool colour = !secam_active &&
                  (decoder->colour_mode == CVBS_COLOUR_AUTO);
    double burst_phase = 0.0, burst_amp = 0.0;
    int vswitch = 1;
    int secam_dec_count = 0;
    if (secam_active && (want_pixels || decoder->vscope)) {
        // The SECAM line decode fills g_secam_u/g_secam_v per decimated
        // sample (the pixel loop below samples them) and updates the field
        // accumulators. The luma takes the block-notch (no chroma dots).
        if (want_pixels) cvbs_secam_notch_line(g_filtered_line, n);
        cvbs_secam_decode_line(decoder, src, n, profile,
                               decoder->pll.current_line, picture_line);
        secam_dec_count = g_secam_dec_count;
        if (secam_dec_count > CVBS_SECAM_MAX_DEC) {
            secam_dec_count = CVBS_SECAM_MAX_DEC;
        }
        // Composite vectorscope, SECAM: the decoded colour difference of the
        // active picture as U/V - this line's own component plus the held
        // previous line's other one (the receiver's one-line pairing), the
        // same u01/v01 the picture renders, so 75% bars land on the PAL
        // 75% targets. SECAM has no burst: the plot is absolute (deviation),
        // not burst-referenced.
        // The demod runs decimated (~2.2 MHz, g_secam_decim panel samples
        // per point): plotted as-is a transition got one point or none and
        // the scope showed bar dots without the lines between them. Trace it
        // at the panel rate instead - a Catmull-Rom curve through the
        // decimated points (the D'x signals are band-limited well inside the
        // decimated Nyquist), one point per panel sample like PAL/NTSC.
        if (decoder->vscope && secam_dec_count > 1 &&
            decoder->vscope->mode == GUI_VSCOPE_MODE_ADVANCED) {
            cvbs_vscope_secam_advanced(decoder, src, n, picture_line, secam_dec_count);
        } else if (decoder->vscope && picture_line && secam_dec_count > 1 &&
                   decoder->secam.line_pair_valid) {
            int d0 = (s0 > 0 ? s0 : 0) / g_secam_decim;
            int d1 = (s1 > 0 ? s1 : 0) / g_secam_decim;
            if (d1 > secam_dec_count - 1) d1 = secam_dec_count - 1;
            if (cvbs_vscope_secam_points(decoder->vscope, g_secam_u, g_secam_v, d0, d1 + 1,
                                         0, secam_dec_count - 1, g_secam_decim) > 0) {
                gui_vectorscope_count_line(decoder->vscope);
            }
        }
    }
    // Composite vectorscope: this picture line's line-locked chroma
    // demod (PAL/NTSC quadrature only - SECAM's FM chroma has no burst).
    // The Advanced mode runs every line (its flywheel and oscillator stay
    // continuous through the VBI; the field range picks what plots).
    if (decoder->vscope && colour &&
        (picture_line || decoder->vscope->mode == GUI_VSCOPE_MODE_ADVANCED)) {
        cvbs_vscope_ll_line(decoder, samples, sample_count, carrier_anchor, range,
                            picture_line);
    }
    // Waveform monitor: this line on the monitor's fixed time grid. The
    // line buffer's 0H (the sync leading edge's 50% point) sits at
    // -CVBS_SYNC_EDGE_DELAY_SAMPLES - line_off (the pixel loop's placement);
    // the monitor reads the line, and the previous line's front porch, from
    // the raw-sample ring (src[0] = ring0).
    if (decoder->wfm && decoder->pll.locked) {
        gui_wfm_line_t wl = {
            .ring = decoder->vsync.h_ring,
            .ring_mask = CVBS_H_RING - 1,
            .ring0 = ring0,
            .off0h = -(double)CVBS_SYNC_EDGE_DELAY_SAMPLES - line_off,
            .rate = cvbs_rate(decoder),
            .line_us = profile->line_us,
            .burst_end_us = profile->burst_end_us,
            .active_start_us = profile->active_start_us,
            .active_end_us = profile->active_end_us,
            .swing_nom = decoder->adaptive.porch_valid
                ? (double)decoder->adaptive.porch_level - (double)decoder->levels.sig_min
                : 0.0,
            .system = decoder->state.format == CVBS_FORMAT_NTSC ? GUI_WFM_SYS_NTSC
                    : decoder->state.format == CVBS_FORMAT_SECAM ? GUI_WFM_SYS_SECAM
                    : GUI_WFM_SYS_PAL,
            .picture = picture_line,
        };
        gui_wfm_add_line(decoder->wfm, &wl);
    }
    if (colour && want_pixels) {
        double rate = cvbs_rate(decoder);
        double dphase = 2.0 * M_PI * profile->fsc_hz / rate;

        // Carrier table frame, by rate trust:
        // - TRUSTED declared rate (the panel plugin's fixed-rate resampler
        //   output, exact by construction): the ABSOLUTE sample-stream
        //   frame - the phase at buffer index k is (carrier_anchor + k) *
        //   dphase. A per-line k=0 reset carries every quantized wrap/snap
        //   offset of the line origin into the measured burst phase; at the
        //   panel's fixed 4x-fsc decode rate one sample of origin wobble is
        //   ~89 degrees, and the per-line burst-phase steps measured on the
        //   resampled EBU capture landed on a +-90-scattered grid instead
        //   of the true +-90 PAL alternation, flipping the V-switch on every
        //   other line and scrambling half the frame's hues. With the exact
        //   trusted rate the absolute frame is quantization-free: the
        //   sample positions are exact and dphase is exact, so the
        //   per-line steps are the true alternation (measured: every bar
        //   within +-0.2 deg of the EBU vectors, coherence 1.00).
        // - Self-calibrated rate (the direct input paths): the PER-LINE
        //   k=0 reset. The absolute frame demands an exact rate - the
        //   self-calibration's ~0.01% residual error accumulates into tens
        //   of degrees of per-line slip against the real carrier and
        //   scrambles the hues (measured on the direct-rate EBU decode
        //   after the absolute frame landed: FIXED-sync coherence 0.28) -
        //   while the per-line reset absorbs the rate residual per line
        //   (the direct-path decode measured every bar within +-0.7 deg
        //   through the refinement). Incremental rotation with a resync
        //   every 256 samples (drift far below the demod resolution).
        uint64_t table_anchor = decoder->rate_trusted ? carrier_anchor : 0;
        double cd = cos(dphase), sd = sin(dphase);
        double c = cos((double)table_anchor * dphase);
        double s = sin((double)table_anchor * dphase);
        // One pass over the line: the incremental carrier rotation feeds the
        // five prefix sums directly (no per-sample table store; every
        // window below reads prefix differences).
        // Picture chroma chain (see g_cvbs_pic_comb): comb, then bandpass,
        // into xc. The ring index of src[0] is global_sample_pos -
        // sample_count (the loop stores each sample at its pre-increment
        // index and wraps after the increment).
        const double spc = rate / profile->fsc_hz;
        const int bpd = (int)(spc * 0.5 + 0.5);
        double *xc = g_chroma_a, *bp = g_chroma_b;
        bool combed = false;
        if (g_cvbs_pic_comb && decoder->pll.locked) {
            const double D = (pal ? 2.0 : 1.0) * cvbs_effective_line_period(decoder);
            const int64_t gsp = (int64_t)decoder->global_sample_pos;
            // src[k] sits at ring position ring0 + k; its partner is D earlier.
            const double first = (double)ring0 - D;
            const double flr = floor(first);
            const int64_t fl = (int64_t)flr;
            // Each history below validates the delayed span against its own storage.
            if (fl - 1 >= 0 && D >= 8.0) {
                const double f = first - flr, f2 = f * f, f3 = f2 * f;
                const double w0 = -0.5 * f3 + f2 - 0.5 * f;
                const double w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
                const double w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
                const double w3 = 0.5 * f3 - 0.5 * f2;
                // Contiguous copy of the partner span, then a plain 4-tap
                // (vectorisable; four masked ring loads per sample were not).
                const int16_t *hr = decoder->vsync.h_ring;
                const uint64_t m = CVBS_H_RING - 1;
                const int16_t *sp = NULL;
                if (receiver_restored) {
                    const cvbs_corrected_line_t *past_line =
                        &receiver->comb_lines[(receiver->comb_index + (pal ? 1 : 2)) % 3];
                    int64_t offset = fl - 1 - past_line->start;
                    if (past_line->count && offset >= -CVBS_COMB_PAD &&
                        offset + n + 3 <= past_line->count + CVBS_COMB_PAD) {
                        sp = past_line->samples + (CVBS_COMB_PAD + offset);
                    }
                } else if (fl - 1 >= gsp - (int64_t)CVBS_H_RING) {
                    for (int k = 0; k < n + 3; k++) g_comb_span[k] = hr[(uint64_t)(fl - 1 + k) & m];
                    sp = g_comb_span;
                }
                if (sp) {
                    for (int k = 0; k < n; k++) {
                        double past = w0 * sp[k] + w1 * sp[k + 1] + w2 * sp[k + 2] + w3 * sp[k + 3];
                        xc[k] = 0.5 * ((double)src[k] - past);
                    }
                    combed = true;
                }
            }
        }
        if (!combed) {
            for (int k = 0; k < n; k++) xc[k] = (double)src[k];
        }
        if (!pal && picture_line && decoder->pll.locked && g_cvbs_pic_comb &&
            decoder->decoder_mode == CVBS_DECODER_MODE_CVBS && s0 > 3 * bpd)
            stationary = cvbs_ntsc_frame_comb(decoder, src, n, ring0, s0, s1, bpd,
                                              range, receiver_restored, xc);
        // Two cascaded half-cycle stages x[k] - (x[k-d] + x[k+d]) / 2, as one
        // 5-tap pass (gain 1 at fsc; exact zero for DC and for ramps, so the
        // output is mean-free and no window-mean term is needed below).
        {
            const int d2 = 2 * bpd;
            for (int k = 0; k < d2 && k < n; k++) bp[k] = 0.0;
            for (int k = d2; k + d2 < n; k++) {
                bp[k] = 0.375 * xc[k] - 0.25 * (xc[k - bpd] + xc[k + bpd])
                      + 0.0625 * (xc[k - d2] + xc[k + d2]);
            }
            for (int k = (n - d2 > d2 ? n - d2 : d2); k < n; k++) bp[k] = 0.0;
        }

        double acc_i = 0.0, acc_q = 0.0, acc_y = 0.0;
        g_pf_i[0] = g_pf_q[0] = g_pf_y[0] = 0.0;
        struct cvbs_ntsc_history *h = decoder->ntsc_history;
        if (!pal && h && n <= h->stride) {
            double (*carrier)[2] = cvbs_ntsc_carrier(h, dphase);
            for (int k = 0; k < n; k++) {
                acc_i += bp[k] * carrier[k][0];
                acc_q += bp[k] * carrier[k][1];
                acc_y += src[k] - bp[k];
                g_pf_i[k + 1] = acc_i;
                g_pf_q[k + 1] = acc_q;
                g_pf_y[k + 1] = acc_y;
            }
        } else {
            for (int k = 0; k < n; k++) {
                if ((k & 255) == 0) {
                    double ph = (double)(table_anchor + (uint64_t)k) * dphase;
                    c = cos(ph);
                    s = sin(ph);
                }
                double v = bp[k];
                acc_i += v * c;
                acc_q += v * s;
                // Luma = composite minus the separated chroma (comb Y, or the
                // notch when the comb has no history): the raw box mean left a
                // partial cycle wherever the chroma amplitude changed inside
                // the window, a dot column at every colour edge alternating
                // with the carrier's per-line phase.
                acc_y += (double)src[k] - v;
                g_pf_i[k + 1] = acc_i;
                g_pf_q[k + 1] = acc_q;
                g_pf_y[k + 1] = acc_y;
                double nc = c * cd - s * sd;
                s = s * cd + c * sd;
                c = nc;
            }
        }

        // Burst window from the profile (trim one settling sample at each
        // edge, like the RF decoder's burst trim). The window is measured
        // from the H-sync START, which is the line-local phase origin,
        // compensated for the sync-lowpass edge delay (see below).
        int b0 = cvbs_us_to_samples(decoder, profile->burst_start_us) + 1
                 - CVBS_SYNC_EDGE_DELAY_SAMPLES;
        int b1 = cvbs_us_to_samples(decoder, profile->burst_end_us) - 1
                 - CVBS_SYNC_EDGE_DELAY_SAMPLES;
        if (b0 < 1) b0 = 1;
        if (b1 > n) b1 = n;
        // Snap the burst window to WHOLE carrier cycles (shrink-only): a
        // fractional-cycle window leaves a truncation phasor in the burst
        // measurement (the NTSC window is 8.95 cycles at 40 MSPS - measured:
        // a few degrees of burst-phase bias rotating every hue slightly,
        // e.g. the red bar's blue channel +0.15). Whole cycles make both
        // the mean subtraction and the correlation exact, and the measured
        // burst amplitude becomes the TRUE amplitude (the gain exact).
        if (b1 - b0 >= 4) {
            double cyc = rate / profile->fsc_hz;
            int n_cyc = (int)((double)(b1 - b0) / cyc);
            if (n_cyc >= 1) b1 = b0 + (int)(n_cyc * cyc + 0.5);
        }
        if (b1 - b0 >= 4) {
            // Mean-subtracted correlation: the window spans a non-integer
            // number of carrier cycles (88 samples ~ 9.75 PAL cycles), so
            // WITHOUT mean removal the blanking DC (8192 counts) leaks a
            // ~240-count constant phasor into the measurement - measured:
            // amp 687/944 alternating around the true 640 with a 57 deg
            // phase step instead of the true +-90 deg (V-switch) - every
            // downstream hue wrong. Removing the window mean kills the DC
            // term exactly; the carrier term is unaffected.
            // sum (src - mean) * carrier = sum src*carrier - mean * sum carrier,
            // all four sums as prefix differences.
            double wlen = (double)(b1 - b0);
            // The chain output is mean-free (see the bandpass), so the
            // window-mean term that the raw composite needed is gone.
            double sum_i = g_pf_i[b1] - g_pf_i[b0];
            double sum_q = g_pf_q[b1] - g_pf_q[b0];
            double norm = 2.0 / wlen;
            double bi = sum_i * norm, bq = sum_q * norm;
            burst_amp = sqrt(bi * bi + bq * bq);
            burst_phase = atan2(bq, bi);
        }

        // Weak-burst gate: a healthy burst peaks at 20 IRE = 0.2 of the
        // black..white range; below 10% of that the line decodes gray
        // (never amplify noise into colour, mirroring the RF decoder's
        // burst-valid gating).
        if (burst_amp < 0.02 * (double)range) {
            colour = false;
        } else {
            // PAL V-switch from the burst phase alternation between lines
            // (+-90 degree steps). NTSC bursts sit on the -U axis with no
            // alternation (vswitch stays +1).
            if (pal && decoder->prev_burst_valid) {
                double step = burst_phase - decoder->prev_burst_phase;
                while (step > M_PI) step -= 2.0 * M_PI;
                while (step < -M_PI) step += 2.0 * M_PI;
                vswitch = (step >= 0.0) ? 1 : -1;
            }
            decoder->prev_burst_phase = burst_phase;
            decoder->prev_burst_valid = 1;
        }
    }
    if (!colour) {
        decoder->prev_burst_valid = 0;  // a gray line breaks the V-switch chain
        if (!luma_body_done && want_pixels) {
            cvbs_luma_kernel_body(src, n, &kernel);
            luma_body_done = true;
        }
    }

    // Back-porch mean (burst end .. active start, trimmed two samples at
    // each edge): ALWAYS true 0 IRE blanking - flat, chroma-free, ramp-free
    // (and blank on VBI lines too: the line is exactly two half-lines in
    // both profiles, so the local porch window never touches an EQ pulse;
    // only the ~2.5 broad-pulse lines contribute tip samples, <1% of the
    // field mean). Accumulated per field and committed as blanking/black/
    // threshold - the histogram's second-lowest peak runs below true blank
    // on saturated chroma (measured: -30.5 IRE on 100% bars). Gated on PLL
    // lock: acquisition-era wraps land mid-line and their "porch" windows
    // sit on arbitrary content.
    if (decoder->pll.locked) {
        int p0 = cvbs_us_to_samples(decoder, profile->burst_end_us) + 2
                 - CVBS_SYNC_EDGE_DELAY_SAMPLES;
        int p1 = cvbs_us_to_samples(decoder, profile->active_start_us) - 2
                 - CVBS_SYNC_EDGE_DELAY_SAMPLES;
        if (p0 < 1) p0 = 1;
        if (p1 > n) p1 = n;
        if (p1 - p0 >= 8) {
            int64_t psum = 0;
            for (int k = p0; k < p1; k++) psum += samples[k];
            decoder->adaptive.porch_sum += psum;
            decoder->adaptive.porch_count += (p1 - p0);
            decoder->adaptive.porch_lines++;
            // Was the window on the porch? It is placed from the line start,
            // and the line start is predicted from the sync before: while the
            // PLL's period is still converging after lock every line starts
            // late and the window slides onto the picture (measured: 12
            // samples late at lock, 3 a field later, the porch mean 7 and 5
            // IRE high). Levels: Fixed only latches from fields without that.
            if (fabs(decoder->pll.phase_error) <= CVBS_PORCH_TRIM) {
                decoder->adaptive.porch_settled_lines++;
            }
            // Clean subset: lines on the committed baseline (the per-line
            // clamp's offset within ~4 IRE). The field commit prefers this
            // subset so the ~30 sagging lines after a vertical interval do
            // not bias the committed blanking (measured: +1.5 IRE), and
            // falls back to all lines when most of the field moved.
            bool on_baseline = true;
            if (decoder->adaptive.porch_valid && decoder->dc_offset_valid) {
                double swing_nom = (double)decoder->adaptive.porch_level
                                   - (double)levels->sig_min;
                if (swing_nom > 0.0 && fabs(decoder->dc_offset) > 0.1 * swing_nom) {
                    on_baseline = false;
                }
            }
            if (on_baseline) {
                decoder->adaptive.porch_sum_clean += psum;
                decoder->adaptive.porch_count_clean += (p1 - p0);
            }
        }
    }

    // Burst-locked rotation. The measured burst angle carries ALL common-mode
    // line-start jitter (the line-local carrier frame is anchored at the PLL
    // wrap point, not the exact sync edge), and so does the measured chroma -
    // rotating by (expected burst angle - measured burst angle) cancels it.
    //
    // The expected angles follow the REAL ITU encoder convention (validated
    // on live captures - a self-invented convention here decoded U correctly
    // but V INVERTED on real signals, mirroring every hue): modulated chroma
    // is C = U sin(wt) + V cos(wt) (red at ~103 deg on the vectorscope), so
    // in this decoder's (cos, sin) correlation frame the measured pair is
    // R(-delta) * (V, U) - the axes are SWAPPED relative to the correlation
    // basis. The NTSC burst sits at 180 deg = -U, which in this frame is the
    // -sin axis = -90 deg; PAL's burst swings +/-45 deg about -U (i.e. -90
    // +/- 45 deg here) with its V component matching the transmitted V
    // inversion, so the vswitch-detected expected angle is -90 + vswitch*45.
    // The recovered (uc, vc) is then (V, U): the U/V assignment below swaps
    // them back, and vswitch unflips PAL's alternating transmitted V.
    if (!want_pixels) return;   // vectorscope-only feed: no picture pass

    double alpha = 0.0, gain = 0.0;
    if (colour) {
        double psi_expected = pal
            ? (-M_PI / 2.0 + (double)vswitch * (M_PI / 4.0))
            : -M_PI / 2.0;
        alpha = psi_expected - burst_phase;
        while (alpha > M_PI) alpha -= 2.0 * M_PI;
        while (alpha < -M_PI) alpha += 2.0 * M_PI;
        // Chroma gain: the burst peak maps to 20 IRE = 0.2 of the Y range,
        // exactly like the RF decoder's burst normalization AGC.
        gain = 0.2 / burst_amp;
    }
    // Carrier period in samples (PAL 9 / NTSC 11 at 40 MSPS): the per-pixel
    // chroma integration window half-width (see the pixel loop below).
    int chroma_half = (int)(cvbs_rate(decoder) / profile->fsc_hz + 0.5);
    if (chroma_half < 2) chroma_half = 2;

    // =========================================================================
    // Pass 2: Resample filtered line to output pixels (simple lookup) + chroma
    // =========================================================================
    //
    // THROUGHPUT CONTRACT. This loop runs for every output pixel of every
    // line (~18M pixels/s at the panel's 4x-fsc PAL rate), so nothing that
    // is constant per line may be computed here: no per-pixel divisions,
    // trig, rate lookups or window loops. The earlier form of this loop
    // (two window loops + ~5 divisions + cos/sin per pixel) measured 56 us
    // per line = 88% of the real-time budget by itself; the display thread
    // then fell behind the feed, the capture buffer overran after ~8-10 s
    // and every dropped chunk was a stream jump into the sync chain (the
    // live "decoder chokes after 8-10 s" + growing row shift). Every window
    // quantity is a prefix-sum difference; every reciprocal is a per-line
    // (or per-window-length) constant.

    // Per-line constants hoisted out of the pixel loop.
    const double ire_per_count = 100.0 / (double)range;
    const double inv_hybrid_span = 1.0 / hybrid_span_ire;
    const double ca = colour ? cos(alpha) : 1.0;
    const double sa = colour ? sin(alpha) : 0.0;
    const double vsw_gain = (double)vswitch * gain;

    // Whole-cycle window snap by window LENGTH (the burst block's rule: the
    // box mean and the I/Q correlation are exact over whole carrier cycles,
    // shrink-only). The nominal window is 2*chroma_half samples; only the
    // line edges clamp it shorter, so a small table indexed by the clamped
    // length replaces the per-pixel division + rounding. Alongside it the
    // per-length reciprocals (mean and 2/len correlation norm).
    enum { CVBS_WIN_TABLE = 256 };
    int snap_len[CVBS_WIN_TABLE];
    // One carrier cycle rejects residual subcarrier in Y while preserving
    // finer horizontal detail. I/Q still integrate over two cycles.
    int luma_width = chroma_half < n ? chroma_half : n - 1;
    double luma_inv = 1.0 / luma_width;
    double snap_norm[CVBS_WIN_TABLE];
    int win_nominal = 2 * chroma_half;
    if (win_nominal > CVBS_WIN_TABLE - 1) win_nominal = CVBS_WIN_TABLE - 1;
    if (colour) {
        double cyc = cvbs_rate(decoder) / profile->fsc_hz;
        for (int len = 0; len <= win_nominal; len++) {
            int n_cyc = (int)((double)len / cyc);
            int snapped = (n_cyc >= 1) ? (int)(n_cyc * cyc + 0.5) : 0;
            if (snapped > len) snapped = len;
            snap_len[len] = snapped;
            snap_norm[len] = snapped > 0 ? 2.0 / (double)snapped : 0.0;
        }
    }

    // Pixel -> sample on the NOMINAL scale, placed by the line's sub-sample
    // offset (16.16): luma reads the fraction, chroma the nearest window.
    const int32_t step = (int32_t)(spp * 65536.0);
    int32_t pos = (int32_t)(-line_off * 65536.0);
    double xcf = 0.5 * spp - line_off;   // chroma window centre (samples)

    int16_t *history_y = NULL;
    if (!pal && picture_line && decoder->ntsc_history && line_now >= 0 && line_now < NTSC_FIELD_ROWS &&
        pixel_width == CVBS_NTSC_FULL_WIDTH_4FSC)
        history_y = decoder->ntsc_history
                        ->displayed_y[line_now + (decoder->state.current_field ? NTSC_FIELD_ROWS : 0)];
    bool ntsc_cvbs = !pal && decoder->decoder_mode == CVBS_DECODER_MODE_CVBS;
    bool contiguous_ntsc = ntsc_cvbs && colour && picture_line && fabs(spp - 1.0) < 0.02 && ax1 > ax0 &&
                           xcf + ax0 * spp >= 2 * chroma_half + 2 &&
                           xcf + ax1 * spp < n - 2 * chroma_half - 2 && snap_len[win_nominal] > 0;
#if CVBS_AVX2
    // Every other line (PAL colour, SECAM, gray) at about one sample per
    // pixel: the interior pixels four per vector (cvbs_pixels4); this loop
    // keeps the line edges and the occasional skipped sample. NTSC colour
    // lines in CVBS mode keep their own path (text luma, settle history).
    cvbs_pixel_run_t run4 = {
        .n = n, .picture_line = picture_line, .ax0 = ax0, .ax1 = ax1,
        .black = (double)black, .ire_per_count = ire_per_count,
        .hybrid_black_ire = hybrid_black_ire, .inv_hybrid_span = inv_hybrid_span,
        .colour = colour, .chroma_half = chroma_half, .luma_width = luma_width,
        .wl = colour ? snap_len[win_nominal] : 0, .luma_inv = luma_inv,
        .norm = colour ? snap_norm[win_nominal] : 0.0, .ca = ca, .sa = sa, .gain = gain, .vsw_gain = vsw_gain,
        .secam = secam_active, .secam_dec_count = secam_dec_count, .secam_decim = g_secam_decim,
    };
    const bool vector4 = cvbs_vector_supported() && cvbs_pixels4_scale_ok(spp) &&
        (!colour || (!ntsc_cvbs && win_nominal == 2 * chroma_half && run4.wl > 0 && luma_width >= 2));
#endif
    for (int px = 0; px < pixel_width; px++) {
#if CVBS_AVX2
        if (vector4) {
            const int done = cvbs_pixels4(pixels, px, pixel_width, pos, step, &xcf, spp, &run4);
            if (done > 0) {
                pos += done * step;
                px += done - 1;
                continue;
            }
        }
#endif
        if (contiguous_ntsc && px == ax0) {
            int count = ax1 - ax0;
            cvbs_ntsc_active_rgb(pixels + 3 * px, count, pos, step, xcf, spp, chroma_half,
                                     snap_len[win_nominal], range, black, ca, sa, gain, stationary,
                                     history_y ? history_y + px : NULL, cvbs_vector_supported());
            pos += count * step;
            xcf += count * spp;
            px += count - 1;
            continue;
        }
        int idx = pos >> 16;              // arithmetic shift: floor
        int32_t frac = pos & 0xFFFF;
        if (idx < 0) { idx = 0; frac = 0; }
        if (idx >= n - 1) { idx = n - 1; frac = 0; }
        const int idx1 = idx + 1 < n ? idx + 1 : idx;
        const double ft = (double)frac * (1.0 / 65536.0);

        // Hybrid split (see the setup above): leveled studio-swing mapping
        // for the active window of picture lines, the fixed IRE-domain
        // hybrid background mapping everywhere else. Luma in the IRE domain
        // (black = 0 IRE blank, white = 100 IRE - the level path's model);
        // the colour path below refines it through the chroma window's box
        // mean where a window is available. Gray lines (no burst / Off /
        // SECAM) write R=G=B through the same split: chroma-free behaviour
        // unchanged, only the level transfer differs from the legacy raw
        // 0..255 mapping.
        bool leveled = picture_line && px >= ax0 && px < ax1;
        double ire = ((double)g_filtered_line[idx]
                      + ft * (double)(g_filtered_line[idx1] - g_filtered_line[idx])
                      - (double)black) * ire_per_count;

        // Chroma: integrate I/Q over a window of TWO carrier periods
        // centered on the pixel (chroma_half each side), clamped to the
        // LINE, not the active window: the hybrid background keeps the
        // decoded chroma (tbc's hybrid chroma mode) - VBI lines carrying a
        // burst (teletext-style) and the blanking/burst regions of picture
        // lines decode their true chroma. The pixel span alone
        // (n/pixel_width samples) is NARROWER than one carrier period, so
        // integrating only the span aliases the subcarrier into full-
        // saturation alternating pixels (measured: 255,255,0 / 0,255,0 /
        // 0,0,255 patterns). The wider window is the demod lowpass; the
        // line-local prefix sums carry the carrier phase.
        double u01 = 0.0, v01 = 0.0;
        if (secam_active) {
            // SECAM: sample the per-decimated-sample u/v (nearest decimated
            // sample). Chroma on the ACTIVE window of picture lines only:
            // the porch/VBI carriers render neutral (the reference's
            // V-interval neutralization; the horizontal blanking too).
            if (picture_line && px >= ax0 && px < ax1 && secam_dec_count > 0) {
                int dec = idx / g_secam_decim;
                if (dec >= secam_dec_count) dec = secam_dec_count - 1;
                u01 = g_secam_u[dec];
                v01 = g_secam_v[dec];
            }
        } else if (colour) {
            int x_center = (int)xcf;
            int c0 = x_center - chroma_half;
            int c1 = x_center + chroma_half;
            if (c0 < 1) c0 = 1;
            if (c1 > n) c1 = n;
            int len = c1 - c0;
            if (len > win_nominal) len = win_nominal;
            int wl = len > 0 ? snap_len[len] : 0;
            if (wl > 0) {
                c1 = c0 + wl;
                // Interpolate the moving average at the pixel position.
                int y0 = x_center - luma_width / 2;
                if (y0 < 0) y0 = 0;
                if (y0 >= n - luma_width) y0 = n - luma_width - 1;
                int y1 = y0 + luma_width;
                double mean = g_pf_y[y1] - g_pf_y[y0];
                double next = g_pf_y[y1 + 1] - g_pf_y[y0 + 1];
                double y = (mean + (xcf - x_center) * (next - mean)) * luma_inv;
                if (ntsc_cvbs && leveled && y0 >= luma_width && y0 + 2 * luma_width + 1 <= n) {
                    bool still = stationary && stationary[idx];
                    y = cvbs_ntsc_text_luma(y, y0, luma_width, xcf - x_center, luma_inv, range / 64.0);
                    if (history_y) y = cvbs_ntsc_settle_y(y, history_y + px, still, range);
                }
                ire = (y - (double)black) * ire_per_count;
                double sum_i = g_pf_i[c1] - g_pf_i[c0];
                double sum_q = g_pf_q[c1] - g_pf_q[c0];
                double norm = snap_norm[len];
                double ic = sum_i * norm, qc = sum_q * norm;
                // Correlation algebra for the REAL encoder convention
                // (C = U sin(wt) + V cos(wt)): the mean-subtracted pair is
                // (ic, qc) = R(-delta) * (V, U); alpha = expected_burst -
                // measured_burst = delta exactly, so R(+delta) recovers
                // (uc, vc) = (V, U) with NO residual rotation. The U/V
                // assignment swaps the axes back (u01 from vc, v01 from
                // uc) and vswitch unflips PAL's alternating V. Validated by
                // the synthetic bar-hue contract (red ~103 deg, burst 180
                // deg vectorscope) and the EBU capture (every bar within
                // +-0.3 deg).
                double uc = ic * ca - qc * sa;
                double vc = ic * sa + qc * ca;
                u01 = vc * gain;
                v01 = uc * vsw_gain;
            }
            xcf += spp;
        }

        // Display luma through the hybrid split: studio-swing mapping for
        // the leveled active window (shared rf_display_level contract -
        // sync below black clamps at the floor like a CRT), the fixed
        // IRE-domain hybrid background mapping everywhere else (clamped at
        // its own floor, so sync tips stay faintly visible below the
        // blanking band). + the standard YUV->RGB matrix the RF renderer
        // uses (u01/v01 are 0 on gray lines -> R=G=B).
        double dy = leveled
            ? rf_display_level(ire * 0.01)
            : (ire - hybrid_black_ire) * inv_hybrid_span;
        if (dy < 0.0) dy = 0.0;
        if (dy > 1.0) dy = 1.0;
        double r01 = dy + 1.140 * v01;
        double g01 = dy - 0.395 * u01 - 0.581 * v01;
        double b01 = dy + 2.032 * u01;
        if (r01 < 0.0) r01 = 0.0;
        if (r01 > 1.0) r01 = 1.0;
        if (g01 < 0.0) g01 = 0.0;
        if (g01 > 1.0) g01 = 1.0;
        if (b01 < 0.0) b01 = 0.0;
        if (b01 > 1.0) b01 = 1.0;
        pixels[px * 3 + 0] = (uint8_t)(r01 * 255.0 + 0.5);
        pixels[px * 3 + 1] = (uint8_t)(g01 * 255.0 + 0.5);
        pixels[px * 3 + 2] = (uint8_t)(b01 * 255.0 + 0.5);
        pos += step;
    }
}

//-----------------------------------------------------------------------------
// Initialization and Cleanup
//-----------------------------------------------------------------------------

bool gui_cvbs_init(cvbs_decoder_t *decoder) {
    if (!decoder) return false;

    memset(decoder, 0, sizeof(cvbs_decoder_t));

    // Colour decode defaults ON (burst-gated: signals without a usable
    // burst decode the exact legacy grayscale anyway; the Off mode is one
    // button click away).
    decoder->colour_mode = CVBS_COLOUR_AUTO;
    decoder->pixels_wanted = true;

    // Allocate field buffers (each field is half the frame height).
    // RGB24 rows (3 bytes per pixel) since the colour decode writes full
    // RGB per pixel; grayscale mode writes R=G=B so one buffer layout serves
    // both. Max field height: PAL 313 lines (taller parity).
    decoder->field_height = cvbs_baseband_profiles[0].field_lines[1];
    size_t field_size = (size_t)CVBS_MAX_WIDTH * 3u *
                        (size_t)((CVBS_MAX_HEIGHT + 1) / 2);

    decoder->field_buffer[0] = (uint8_t *)calloc(field_size, 1);
    if (!decoder->field_buffer[0]) {
        return false;
    }

    decoder->field_buffer[1] = (uint8_t *)calloc(field_size, 1);
    if (!decoder->field_buffer[1]) {
        free(decoder->field_buffer[0]);
        decoder->field_buffer[0] = NULL;
        return false;
    }

    // Allocate deinterlaced frame buffer at full-frame resolution (D1, RGB24)
    decoder->frame_width = CVBS_FRAME_WIDTH;
    decoder->frame_height = CVBS_PAL_HEIGHT;  // Start with PAL full-frame height
    decoder->frame_buffer = (uint8_t *)calloc((size_t)CVBS_MAX_WIDTH * (size_t)CVBS_MAX_HEIGHT * 3u, 1);
    if (!decoder->frame_buffer) {
        free(decoder->field_buffer[0]);
        free(decoder->field_buffer[1]);
        decoder->field_buffer[0] = NULL;
        decoder->field_buffer[1] = NULL;
        return false;
    }

    // Allocate double-buffered display buffers for thread safety (RGB24)
    // Display thread writes to back buffer, render thread reads from front
    decoder->display_front = (uint8_t *)calloc((size_t)CVBS_MAX_WIDTH * (size_t)CVBS_MAX_HEIGHT * 3u, 1);
    decoder->display_back = (uint8_t *)calloc((size_t)CVBS_MAX_WIDTH * (size_t)CVBS_MAX_HEIGHT * 3u, 1);
    if (!decoder->display_front || !decoder->display_back) {
        free(decoder->field_buffer[0]);
        free(decoder->field_buffer[1]);
        free(decoder->frame_buffer);
        free(decoder->display_front);
        free(decoder->display_back);
        decoder->field_buffer[0] = NULL;
        decoder->field_buffer[1] = NULL;
        decoder->frame_buffer = NULL;
        decoder->display_front = NULL;
        decoder->display_back = NULL;
        return false;
    }
    atomic_init(&decoder->display_ready, 0);

    // Create raylib Image for video display (RGBA format at full-frame resolution)
    // Allocate our own pixel buffer so we control the memory
    Color *frame_pixels = (Color *)calloc((size_t)CVBS_MAX_WIDTH * (size_t)CVBS_MAX_HEIGHT, sizeof(Color));
    if (!frame_pixels) {
        free(decoder->field_buffer[0]);
        free(decoder->field_buffer[1]);
        free(decoder->frame_buffer);
        free(decoder->display_front);
        free(decoder->display_back);
        decoder->field_buffer[0] = NULL;
        decoder->field_buffer[1] = NULL;
        decoder->frame_buffer = NULL;
        decoder->display_front = NULL;
        decoder->display_back = NULL;
        return false;
    }
    decoder->frame_image.data = frame_pixels;
    decoder->frame_image.width = CVBS_MAX_WIDTH;
    decoder->frame_image.height = CVBS_MAX_HEIGHT;
    decoder->frame_image.mipmaps = 1;
    decoder->frame_image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    decoder->texture_valid = false;

    // Allocate line buffer for cross-boundary line assembly
    decoder->line_buffer = (int16_t *)calloc(CVBS_LINE_BUFFER_SIZE, sizeof(int16_t));
    if (!decoder->line_buffer) {
        free(decoder->field_buffer[0]);
        free(decoder->field_buffer[1]);
        free(decoder->frame_buffer);
        free(decoder->display_front);
        free(decoder->display_back);
        free(decoder->frame_image.data);
        decoder->field_buffer[0] = NULL;
        decoder->field_buffer[1] = NULL;
        decoder->frame_buffer = NULL;
        decoder->display_front = NULL;
        decoder->display_back = NULL;
        decoder->frame_image.data = NULL;
        return false;
    }
    decoder->line_buffer_count = 0;

    // Initialize adaptive levels and allocate histogram sample buffer
    memset(&decoder->adaptive, 0, sizeof(decoder->adaptive));
    decoder->adaptive.level_sample_buf = (int16_t *)calloc(CVBS_LEVEL_SAMPLE_BUFFER_SIZE, sizeof(int16_t));
    if (!decoder->adaptive.level_sample_buf) {
        free(decoder->field_buffer[0]);
        free(decoder->field_buffer[1]);
        free(decoder->frame_buffer);
        free(decoder->display_front);
        free(decoder->display_back);
        free(decoder->frame_image.data);
        free(decoder->line_buffer);
        decoder->field_buffer[0] = NULL;
        decoder->field_buffer[1] = NULL;
        decoder->frame_buffer = NULL;
        decoder->display_front = NULL;
        decoder->display_back = NULL;
        decoder->frame_image.data = NULL;
        decoder->line_buffer = NULL;
        return false;
    }

    // Initialize software PLL with PAL default
    decoder->pll.phase = 0;
    decoder->pll.line_period = CVBS_SAMPLES_PER_LINE_PAL;
    decoder->pll.freq_adjust = 0;
    decoder->pll.phase_error = 0;
    decoder->pll.phase_integral = 0;
    decoder->pll.good_sync_count = 0;
    decoder->pll.bad_sync_count = 0;
    decoder->pll.locked = false;
    decoder->pll.current_line = 0;
    decoder->pll.samples_in_line = 0;
    decoder->pll.total_samples = 0;

    // Initialize lowpass filter state
    decoder->lpf_state = 0;

    // Initialize edge detection state (uses filtered signal)
    decoder->last_filtered_above = true;
    decoder->global_sample_pos = 0;

    // Initialize H-sync pulse tracking
    decoder->in_hsync_pulse = false;
    decoder->hsync_pulse_start = 0;

    // Initialize V-sync detector state
    decoder->vsync_last_edge_pos = 0;

    // Initialize V-sync detection state
    memset(&decoder->vsync, 0, sizeof(decoder->vsync));

    // Initialize legacy state
    decoder->lines_since_vsync = 0;

    // Initialize frame state
    decoder->state.format = CVBS_FORMAT_UNKNOWN;
    decoder->state.total_lines = 0;
    decoder->state.active_lines = 0;
    decoder->state.current_line = 0;
    decoder->state.current_field = 0;
    decoder->state.in_vsync = false;
    decoder->state.frame_complete = false;
    decoder->state.frames_decoded = 0;
    decoder->level_mode = CVBS_LEVEL_MODE_AUTO;
    decoder->sync_mode = CVBS_SYNC_MODE_AUTO;
    decoder->fixed_levels_valid = false;
    cvbs_reset_fixed_sync_lock(decoder);

    // SECAM state: the carrier pair starts at NOMINAL (the whole-struct
    // memset above zeroed it - a zero pair makes the mix block centre 0 Hz
    // on the first field) and the ident defaults to the studio D'R-on-even
    // convention until the first field's vote lands.
    decoder->secam.fob = CVBS_SECAM_FOB_HZ;
    decoder->secam.for_ = CVBS_SECAM_FOR_HZ;
    decoder->secam.dr_on_even = true;

    return true;
}

void gui_cvbs_cleanup(cvbs_decoder_t *decoder) {
    if (!decoder) return;
    cvbs_ntsc_break_sequence(decoder);
    cvbs_receiver_destroy(decoder->receiver);
    decoder->receiver = NULL;
    cvbs_vscope_ll_free(decoder);

    if (decoder->texture_valid) {
        UnloadTexture(decoder->frame_texture);
        decoder->texture_valid = false;
    }

    // Free frame image data (we allocated it ourselves)
    if (decoder->frame_image.data) {
        free(decoder->frame_image.data);
        decoder->frame_image.data = NULL;
    }

    free(decoder->field_buffer[0]);
    free(decoder->field_buffer[1]);
    free(decoder->frame_buffer);
    free(decoder->display_front);
    free(decoder->display_back);
    free(decoder->line_buffer);
    free(decoder->adaptive.level_sample_buf);

    decoder->field_buffer[0] = NULL;
    decoder->field_buffer[1] = NULL;
    decoder->frame_buffer = NULL;
    decoder->display_front = NULL;
    decoder->display_back = NULL;
    decoder->line_buffer = NULL;
    decoder->adaptive.level_sample_buf = NULL;
}

typedef enum { CVBS_RESET_FULL, CVBS_RESET_RECEIVER_SWITCH, CVBS_RESET_SYNC_LOSS } cvbs_reset_reason_t;

static bool cvbs_recent_adc_h(const cvbs_decoder_t *decoder, size_t now);

static void cvbs_reset_stream(cvbs_decoder_t *decoder, cvbs_reset_reason_t reason) {
    cvbs_ntsc_break_sequence(decoder);
    // An independent horizontal train can keep the raw picture rolling
    // while the slicer and vertical detector reacquire from scratch.
    bool rolling = reason == CVBS_RESET_SYNC_LOSS && !decoder->receiver &&
                   !decoder->vsync.raw_h_probe.reslice_on_train &&
                   decoder->decoder_mode == CVBS_DECODER_MODE_CVBS &&
                   cvbs_recent_adc_h(decoder, decoder->global_sample_pos);
    cvbs_receiver_reset(decoder->receiver, reason == CVBS_RESET_SYNC_LOSS);

    // Clear field buffers (RGB24)
    size_t field_size = (size_t)CVBS_MAX_WIDTH * 3u *
                        (size_t)((CVBS_MAX_HEIGHT + 1) / 2);
    if (!rolling) {
        if (decoder->field_buffer[0]) {
            memset(decoder->field_buffer[0], 0, field_size);
        }
        if (decoder->field_buffer[1]) {
            memset(decoder->field_buffer[1], 0, field_size);
        }

        // Clear frame buffers (RGB24)
        if (decoder->frame_buffer) {
            memset(decoder->frame_buffer, 0, (size_t)CVBS_MAX_WIDTH * 3u * (size_t)CVBS_MAX_HEIGHT);
        }

        decoder->field_ready[0] = false;
        decoder->field_ready[1] = false;
        decoder->field_line_count[0] = 0;
        decoder->field_line_count[1] = 0;
        decoder->field_sequence = 0;
        decoder->field_last_update_seq[0] = 0;
        decoder->field_last_update_seq[1] = 0;

        decoder->line_buffer_count = 0;
        decoder->global_sample_pos = 0;
        decoder->pll.phase = 0;
        decoder->pll.current_line = 0;
        decoder->pll.samples_in_line = 0;
        decoder->lines_since_vsync = 0;
        decoder->state.current_line = 0;
        decoder->state.current_field = 0;
    }
    // Reacquisition runs on the display worker. Keep the last published
    // picture and leave the render thread's display buffers alone.
    if (reason == CVBS_RESET_FULL) {
        if (decoder->display_front) {
            memset(decoder->display_front, 0, (size_t)CVBS_MAX_WIDTH * 3u * (size_t)CVBS_MAX_HEIGHT);
        }
        if (decoder->display_back) {
            memset(decoder->display_back, 0, (size_t)CVBS_MAX_WIDTH * 3u * (size_t)CVBS_MAX_HEIGHT);
        }
        atomic_store(&decoder->display_ready, 0);
        decoder->hold_frame_for_relock = decoder->receiver != NULL;
    } else {
        memset(&decoder->levels, 0, sizeof(decoder->levels));
    }

    // Reset the chroma reference chain (a stale V-switch would poison the
    // first post-reset line) and keep the colour MODE as configured.
    decoder->prev_burst_phase = 0.0;
    decoder->prev_burst_valid = 0;
    cvbs_vscope_ll_reset(decoder);

    // Reset the SECAM FM-chroma state (calibration, ident, rings) and the
    // file-scope filter cache (a format/rate switch rebuilds it lazily).
    // The carrier pair starts at NOMINAL (not zero: a zero pair makes the
    // mix block centre 0 Hz on the first field - garbage until the first
    // commit) and the ident defaults to the studio D'R-on-even convention
    // until the first field's vote lands.
    memset(&decoder->secam, 0, sizeof(decoder->secam));
    decoder->secam.fob = CVBS_SECAM_FOB_HZ;
    decoder->secam.for_ = CVBS_SECAM_FOR_HZ;
    decoder->secam.dr_on_even = true;
    g_secam_coeffs_valid = false;

    // Reset adaptive levels (preserve allocated buffer pointer)
    int16_t *level_buf = decoder->adaptive.level_sample_buf;
    memset(&decoder->adaptive, 0, sizeof(decoder->adaptive));
    decoder->adaptive.level_sample_buf = level_buf;

    if (!rolling) {
        decoder->measured_rate_hz = 0;
        decoder->measured_rate_valid = false;
    }
    // Reset software PLL (keep line period consistent with selected system)
    decoder->pll.line_period = cvbs_nominal_line_period(decoder);
    decoder->pll.freq_adjust = 0;
    decoder->pll.phase_error = 0;
    decoder->pll.phase_integral = 0;
    decoder->pll.good_sync_count = 0;
    decoder->pll.bad_sync_count = 0;
    decoder->pll.locked = false;
    // Don't reset total_samples - keep for debug

    // Reset lowpass filter state
    decoder->lpf_state = 0;

    // Reset edge detection state (uses filtered signal)
    decoder->last_filtered_above = true;

    // Reset H-sync pulse tracking
    decoder->in_hsync_pulse = false;
    decoder->hsync_pulse_start = 0;

    // Reset V-sync detector state
    decoder->vsync_last_edge_pos = 0;

    // Reset V-sync detection state
    cvbs_vsync_state_t fresh_vsync = {0};
    if (reason == CVBS_RESET_SYNC_LOSS) {
        // A signal interruption is part of the same playback session.
        fresh_vsync.vsync_candidates = decoder->vsync.vsync_candidates;
        fresh_vsync.fields_accepted = decoder->vsync.fields_accepted;
        fresh_vsync.fields_rejected = decoder->vsync.fields_rejected;
        fresh_vsync.reject_cadence = decoder->vsync.reject_cadence;
        fresh_vsync.reject_parity = decoder->vsync.reject_parity;
        memcpy(fresh_vsync.last_reject_reason, decoder->vsync.last_reject_reason,
               sizeof(fresh_vsync.last_reject_reason));
    }
    if (rolling) {
        fresh_vsync.raw_h_probe = decoder->vsync.raw_h_probe;
        fresh_vsync.raw_h_probe.reacquiring_slice = true;
    }
    decoder->vsync = fresh_vsync;

    if (reason != CVBS_RESET_SYNC_LOSS) {
        decoder->fixed_levels_valid = false;
        decoder->fixed_black_level = 0;
        decoder->fixed_white_level = 0;
    }
    decoder->hh_ring_count = 0;
    decoder->hh_period_samples = 0.0;
    decoder->hh_reject_streak = 0;
    cvbs_reset_fixed_sync_lock(decoder);

    // Reset legacy state
    decoder->dc_offset = 0.0;
    decoder->dc_offset_valid = false;

    // Reset frame state (preserve decoder->state.format set by gui_cvbs_set_format)
    decoder->state.in_vsync = false;
    decoder->state.frame_complete = false;

    // Reset statistics
    decoder->sync_errors = 0;
    decoder->format_changes = 0;
    decoder->stream_jumps = 0;

    // Reset debug statistics
    memset(&decoder->debug, 0, sizeof(decoder->debug));
}

void gui_cvbs_reset(cvbs_decoder_t *decoder) {
    if (decoder) cvbs_reset_stream(decoder, CVBS_RESET_FULL);
}

//-----------------------------------------------------------------------------
// Adaptive Level Estimation (Histogram-Based)
//-----------------------------------------------------------------------------

// Accumulate samples for histogram analysis (called from main processing loop)
// Subsamples to keep buffer size manageable while capturing signal distribution
// Uses per-decoder buffer to support multiple simultaneous decoders
static inline void accumulate_level_sample(cvbs_decoder_t *decoder, int16_t sample) {
    if (!decoder->adaptive.level_sample_buf) return;

    // Subsample: collect every 16th sample to spread across the field
    if (++decoder->adaptive.subsample_counter >= 16) {
        decoder->adaptive.subsample_counter = 0;
        if (decoder->adaptive.level_sample_count < CVBS_LEVEL_SAMPLE_BUFFER_SIZE) {
            decoder->adaptive.level_sample_buf[decoder->adaptive.level_sample_count++] = sample;
        }
    }
}

// Commit levels at end of field using histogram-based detection
// Uses trigger_analyze_cvbs_levels() for robust sync tip and blanking detection
// verified: the field ended on a verified boundary (cvbs_start_field_anchored).
static void commit_adaptive_levels(cvbs_decoder_t *decoder, bool verified) {
    if (!decoder->adaptive.level_sample_buf) return;

    // Need minimum samples for reliable histogram
    if (decoder->adaptive.level_sample_count < 1000) {
        decoder->adaptive.level_sample_count = 0;
        decoder->adaptive.fixed_wait.count = 0;     // Not a field: the agreeing ones must be consecutive
        return;
    }

    // Analyze collected samples using histogram-based detection
    cvbs_levels_t detected;
    trigger_analyze_cvbs_levels(decoder->adaptive.level_sample_buf,
                                decoder->adaptive.level_sample_count, &detected);

    // Reset sample buffer for next field
    decoder->adaptive.level_sample_count = 0;

    // Picker failure fallback: the x16 raw subsampling ALIASES the
    // subcarrier into pseudo-noise that breaks the two-peak picker on some
    // fields (measured: every NTSC field of the synthetic fixture). The
    // porch path below is self-sufficient for every level the commit uses
    // (tip = the raw min, which never fails; blanking/black/threshold = the
    // porch; white = porch + 90% of the filtered luma max), so a picker
    // failure only falls back to "keep previous levels" when there is no
    // porch data yet (before the first porch commit).
    bool picker_ok = (detected.range >= 100);


    // Porch-derived blanking + filtered-domain luma max. The back porch is
    // always true 0 IRE blanking (flat, chroma-free, ramp-free): once a
    // field's per-line porch mean has data it owns blanking/black/threshold
    // (the sync tip still comes from the raw histogram - chroma never
    // reaches the tip), and the white comes from the filtered luma max
    // (blank + 90% of the way to the true luma peak, so a 100 IRE white-bar
    // plateau maps to display white exactly).
    bool have_porch = (decoder->adaptive.porch_count >= 64);
    bool have_luma_max = decoder->adaptive.luma_max_valid;
    // What this field measured by itself, for the Levels: Fixed latch below.
    const int16_t field_luma_max = decoder->adaptive.luma_max;
    const bool whole_field = verified && have_porch &&
        4 * decoder->adaptive.porch_lines >= 3 * cvbs_profile(decoder)->field_lines[0];
    const bool settled_field =
        4 * decoder->adaptive.porch_settled_lines >= 3 * cvbs_profile(decoder)->field_lines[0];
    // The committed porch level this field's lines were measured against
    // (the clean subset below is chosen by it), before this field updates it.
    const bool porch_was_valid = decoder->adaptive.porch_valid;
    const int16_t porch_before = decoder->adaptive.porch_level;
    int16_t porch_now = 0;
    if (have_porch) {
        // Prefer the on-baseline subset when it covers at least half of the
        // field's porch samples (see decode_line_to_pixels).
        int64_t psum = decoder->adaptive.porch_sum;
        int pcount = decoder->adaptive.porch_count;
        if (decoder->adaptive.porch_count_clean >= 64 &&
            decoder->adaptive.porch_count_clean * 2 >= pcount) {
            psum = decoder->adaptive.porch_sum_clean;
            pcount = decoder->adaptive.porch_count_clean;
        }
        porch_now = (int16_t)(psum / (int64_t)pcount);
        if (!decoder->adaptive.porch_valid) {
            decoder->adaptive.porch_level = porch_now;
            decoder->adaptive.porch_valid = true;
        } else {
            decoder->adaptive.porch_level = (int16_t)(0.75f * decoder->adaptive.porch_level
                                                      + 0.25f * porch_now);
        }
    }
    int16_t blank_ref = decoder->adaptive.porch_valid
        ? decoder->adaptive.porch_level : detected.black_level;
    int16_t tip_ref = detected.sig_min;
    // Levels: Fixed waiting (the rule: above CVBS_FIXED_AGREE): is this the
    // field to latch from? Asked here, for every field that ends, so that the
    // fields that agree are consecutive ones. Settled means the line timing
    // AND the committed level the reading was made against.
    const double fixed_tolerance = CVBS_FIXED_AGREE * ((int)porch_now - (int)tip_ref);
    const bool porch_caught_up =
        porch_was_valid && fabs((double)porch_now - (double)porch_before) <= fixed_tolerance;
    const cvbs_fixed_latch_t fixed_latch =
        decoder->level_mode == CVBS_LEVEL_MODE_FIXED && !decoder->fixed_levels_valid
            ? cvbs_fixed_wait_field(&decoder->adaptive.fixed_wait, whole_field,
                                    settled_field && porch_caught_up, porch_now, fixed_tolerance)
            : CVBS_FIXED_WAITING;
    // The sync threshold is ALWAYS the tip-to-blank midpoint. The raw-domain
    // min is the one tip estimate that never fails (chroma never reaches the
    // sync tip), and the blank comes from the porch once it has data, from
    // the histogram's second peak before that. The picker's own
    // sync_threshold has been measured landing ABOVE true blanking on a real
    // capture (its two-peak "tip" landed on mid-level content: measured
    // threshold -9134 vs blank -10675 on the EBU PAL capture - blanking
    // itself then read LOW, the pulse classification degenerated into tens
    // of thousands of sub-us fragments, and every VBI train was rejected).
    // A threshold above blanking can never recover through the porch path
    // either (the PLL lock that gates the porch accumulation needs working
    // sync classification first), so the midpoint must not depend on
    // porch_valid - it must be correct from the very first commit.
    int16_t thresh_ref = (int16_t)(((int)tip_ref + (int)blank_ref) / 2);
    int16_t white_ref = detected.white_level;
    if (decoder->adaptive.porch_valid && have_luma_max) {
        int16_t lmax = decoder->adaptive.luma_max;
        if (lmax < blank_ref) lmax = blank_ref;
        white_ref = (int16_t)(blank_ref + (int)(((int)lmax - blank_ref) * 90) / 100);
    }
    // Reset the per-field accumulators for the next field.
    decoder->adaptive.porch_sum = 0;
    decoder->adaptive.porch_count = 0;
    decoder->adaptive.porch_lines = 0;
    decoder->adaptive.porch_settled_lines = 0;
    decoder->adaptive.porch_sum_clean = 0;
    decoder->adaptive.porch_count_clean = 0;
    decoder->adaptive.luma_max_valid = false;

    if (!picker_ok && !(decoder->adaptive.porch_valid && have_luma_max)) {
        // No picker result and no porch data yet - keep previous levels.
        return;
    }

    bool first_levels = (decoder->adaptive.sync_tip == 0 && decoder->adaptive.white == 0);
    bool scene_change = false;
    float alpha_sync = 0.15f;
    float alpha_luma = 0.15f;

    if (!first_levels && picker_ok) {
        int black_delta = abs((int)detected.black_level - (int)decoder->adaptive.black);
        int white_delta = abs((int)detected.white_level - (int)decoder->adaptive.white);
        int threshold_delta = abs((int)detected.sync_threshold - (int)decoder->adaptive.threshold);
        int luma_delta = (black_delta > white_delta) ? black_delta : white_delta;
        // Scene changes mostly affect luma distribution. Keep sync adaptation conservative
        // while allowing black/white levels to catch up faster.
        scene_change = (luma_delta > 220 && threshold_delta < 220);
        if (scene_change) {
            alpha_luma = 0.45f;
            alpha_sync = 0.08f;
        }
    }

    if (first_levels) {
        // First time - initialize directly from the reference levels
        decoder->adaptive.sync_tip = tip_ref;
        decoder->adaptive.blanking = blank_ref;
        decoder->adaptive.black = blank_ref;
        decoder->adaptive.white = white_ref;
        decoder->adaptive.threshold = thresh_ref;
    } else {
        // Smooth update toward the reference levels.
        // Sync domain tracks slowly and is step-limited to avoid scene-cut jitter.
        int16_t target_threshold = thresh_ref;
        int threshold_step = (int)target_threshold - (int)decoder->adaptive.threshold;
        int max_threshold_step = scene_change ? 20 : 56;
        if (threshold_step > max_threshold_step) {
            target_threshold = (int16_t)(decoder->adaptive.threshold + max_threshold_step);
        } else if (threshold_step < -max_threshold_step) {
            target_threshold = (int16_t)(decoder->adaptive.threshold - max_threshold_step);
        }

        decoder->adaptive.sync_tip = (int16_t)(decoder->adaptive.sync_tip * (1.0f - alpha_sync) +
                                               tip_ref * alpha_sync);
        decoder->adaptive.blanking = (int16_t)(decoder->adaptive.blanking * (1.0f - alpha_sync) +
                                               blank_ref * alpha_sync);
        decoder->adaptive.black = (int16_t)(decoder->adaptive.black * (1.0f - alpha_luma) +
                                            blank_ref * alpha_luma);
        decoder->adaptive.white = (int16_t)(decoder->adaptive.white * (1.0f - alpha_luma) +
                                            white_ref * alpha_luma);
        decoder->adaptive.threshold = (int16_t)(decoder->adaptive.threshold * (1.0f - alpha_sync) +
                                                target_threshold * alpha_sync);
    }
    // Keep sync tracking adaptive in both modes.
    decoder->levels.sig_min = decoder->adaptive.sync_tip;
    decoder->levels.sig_max = decoder->adaptive.white;
    decoder->levels.sync_threshold = decoder->adaptive.threshold;

    // Fixed mode holds display black/white levels to avoid visible pumping.
    // Auto mode continuously updates display levels each field.
    // Fixed takes them once, after lock (the rule: above CVBS_FIXED_AGREE):
    // black is the back porch of the last of the agreeing whole fields and
    // white that field's own luma peak, not the trackers' smoothed values,
    // which still carry the fields of the acquisition at that point. At the
    // end of the wait without agreement: what Auto shows now (updated above).
    if (decoder->level_mode == CVBS_LEVEL_MODE_FIXED) {
        if (fixed_latch != CVBS_FIXED_WAITING) {
            int32_t black = decoder->adaptive.black;
            int32_t white = decoder->adaptive.white;
            if (fixed_latch == CVBS_FIXED_FROM_FIELD) {
                black = porch_now;
                if (have_luma_max) {
                    const int32_t peak = field_luma_max > black ? field_luma_max : black;
                    white = black + ((peak - black) * 90) / 100;
                }
            }
            if (white <= black) white = black + 100;
            if (white > INT16_MAX) white = INT16_MAX;
            decoder->fixed_black_level = (int16_t)black;
            decoder->fixed_white_level = (int16_t)white;
            decoder->fixed_levels_valid = true;
        }
        if (decoder->fixed_levels_valid) {
            decoder->levels.black_level = decoder->fixed_black_level;
            decoder->levels.white_level = decoder->fixed_white_level;
        } else {
            // Not latched yet: show what Auto would show.
            decoder->levels.black_level = decoder->adaptive.black;
            decoder->levels.white_level = decoder->adaptive.white;
        }
    } else {
        decoder->fixed_levels_valid = false;
        decoder->levels.black_level = decoder->adaptive.black;
        decoder->levels.white_level = decoder->adaptive.white;
    }

    // Update compatibility range value (used as signal-validity guard).
    // Saturate: in the 16x s16 domain white - tip exceeds int16 and the
    // wrapped negative value used to clamp to 100 (measured: 38619 -> 100).
    int32_t range32 = (int32_t)decoder->levels.white_level
                      - (int32_t)decoder->levels.sig_min;
    if (range32 < 100) range32 = 100;
    if (range32 > 32767) range32 = 32767;
    decoder->levels.range = (int16_t)range32;

    // In FIXED sync mode, keep the lock threshold slowly tracking long-term gain shifts
    // (AGC/scene changes) without letting scene content cause abrupt threshold jumps.
    if (decoder->sync_mode == CVBS_SYNC_MODE_FIXED &&
        decoder->fixed_sync_locked &&
        decoder->adaptive.threshold != 0) {
        if (decoder->fixed_sync_threshold == 0) {
            decoder->fixed_sync_threshold = decoder->adaptive.threshold;
        } else {
            int delta = (int)decoder->adaptive.threshold - (int)decoder->fixed_sync_threshold;
            int max_step = scene_change ? 8 : 16;
            if (delta > max_step) delta = max_step;
            if (delta < -max_step) delta = -max_step;
            decoder->fixed_sync_threshold = (int16_t)(decoder->fixed_sync_threshold + delta);
        }
    }
}

//-----------------------------------------------------------------------------
// Software PLL-based CVBS Decoder
//
// This approach uses a software PLL to track H-sync timing:
// - PLL maintains a phase counter that represents position within a line
// - When H-sync edges are detected, PLL phase is corrected
// - Samples are written to frame buffer based on PLL line counter
// - V-sync detection resets the line counter to start a new field
// - Missing H-syncs don't break the display - PLL interpolates
//-----------------------------------------------------------------------------

// PLL tuning constants
#define PLL_LOCK_COUNT      10      // Good syncs needed to declare lock
#define PLL_UNLOCK_COUNT    5       // Bad syncs to lose lock
#define PLL_FIXED_UNLOCK_COUNT  20     // Bad syncs before fixed lock drops back to acquisition
#define PLL_FIXED_VSYNC_WINDOW  96     // Accept V-sync in fixed lock near expected line cadence
// Clamp the frozen fixed period to nominal ±5% (rate-relative, was a fixed
// 120-sample window that only made sense at 40 MSPS).
static inline double cvbs_fixed_period_clamp(const cvbs_decoder_t *decoder) {
    return cvbs_nominal_line_period(decoder) * 0.05;
}

// H-sync pulse validation is now profile-driven: pulses are classified in
// MICROSECONDS (EQ / H / broad) so any capture rate classifies correctly.
// The legacy fixed-sample HSYNC_MIN/MAX_WIDTH windows only worked at 40 MSPS
// (they would have treated EQ pulses as H-sync at higher rates).

// Lowpass filter coefficient (IIR single-pole) - Fixed-point Q8
// At 40 MSPS, a cutoff of ~500kHz gives alpha ≈ 0.08
// Lower alpha = more smoothing (removes HF noise while preserving sync edges)
// Fixed-point: alpha = 20/256 ≈ 0.078, (1-alpha) = 236/256 ≈ 0.922
#define LPF_ALPHA_FP        20      // 0.08 * 256 ≈ 20
#define LPF_ONE_MINUS_FP    236     // (1 - 0.08) * 256 ≈ 236
#define LPF_SHIFT           8       // Divide by 256

static inline double cvbs_nominal_line_period(const cvbs_decoder_t *decoder) {
    // Profile-derived at the live rate (default 40 MSPS before a rate arrives).
    if (!decoder) return cvbs_baseband_profiles[0].line_us * 40.0;  // 2560 samples
    return (double)cvbs_us_to_samples(decoder, cvbs_profile(decoder)->line_us);
}

static inline double cvbs_effective_line_period(const cvbs_decoder_t *decoder) {
    if (!decoder) return (double)CVBS_SAMPLES_PER_LINE_PAL;
    if (decoder->sync_mode == CVBS_SYNC_MODE_FIXED &&
        decoder->fixed_sync_locked &&
        decoder->fixed_line_period > 0.0) {
        // The frozen period is latched only AFTER the acquisition integral
        // has converged (see pll_process_hsync: ~1000 good syncs since lock,
        // leaving <0.01 samples of residual), so the frozen value itself is
        // sub-sample accurate - the wraps (and so every porch/burst/active
        // window) carry no systematic offset. An EMA correction fed back into
        // this value was measured UNSTABLE on the real EBU capture (the
        // wrap/EMA loop converged ~4 samples off, committing a 40.06 MHz
        // rate that scrambled every hue) - the residual is measured, not
        // fed back (see the rate refinement in pll_process_hsync).
        return decoder->fixed_line_period;
    }
    return decoder->pll.line_period + decoder->pll.freq_adjust;
}

static inline void cvbs_reset_fixed_sync_lock(cvbs_decoder_t *decoder) {
    if (!decoder) return;
    decoder->fixed_sync_locked = false;
    decoder->fixed_bad_syncs = 0;
    decoder->fixed_line_period = cvbs_nominal_line_period(decoder);
    decoder->fixed_sync_threshold = 0;
    decoder->fixed_period_ema = 0.0;
}

//-----------------------------------------------------------------------------
// Lowpass Filter for Sync Detection
//-----------------------------------------------------------------------------

// Apply IIR lowpass filter to a sample (fixed-point version)
// This smooths out high-frequency noise while preserving sync pulse edges
// Returns filtered value in original sample range (not shifted)
static inline int16_t apply_lowpass(cvbs_decoder_t *decoder, int16_t sample) {
    // Single-pole IIR: y[n] = alpha * x[n] + (1 - alpha) * y[n-1]
    // Fixed-point Q8: state is stored shifted left by 8
    // y[n] = (alpha * x[n] + (1-alpha) * y[n-1]) >> 8, but we keep state in Q8
    int32_t state = LPF_ALPHA_FP * (int32_t)sample + LPF_ONE_MINUS_FP * (decoder->lpf_state >> LPF_SHIFT);
    decoder->lpf_state = state;
    return (int16_t)(state >> LPF_SHIFT);
}

//-----------------------------------------------------------------------------
// Sync detector note
//-----------------------------------------------------------------------------

// Legacy standalone sync detector helpers were removed after the processing loop
// was consolidated into a single cadence-aware pass in gui_cvbs_process_buffer().

//-----------------------------------------------------------------------------
// Deinterlacer
//-----------------------------------------------------------------------------

// Deinterlace two fields into a full frame using weave with bob fallback
// - Weave: interleave even/odd fields (best quality when both present)
// - Bob: interpolate missing field lines (for partial frames)
//
// Field mapping (PAL/NTSC standard):
// - field_buffer[0] = odd field (field 1): contains lines 1, 3, 5... of the frame
// - field_buffer[1] = even field (field 2): contains lines 0, 2, 4... of the frame
// In the frame buffer, even field lines come first (0, 2, 4...), then odd (1, 3, 5...)
static void deinterlace_fields(cvbs_decoder_t *decoder) {
    if (!decoder || !decoder->field_buffer[0] || !decoder->field_buffer[1]) return;
    if (!decoder->frame_buffer) return;
    int frame_width = decoder->frame_width;
    int frame_height = decoder->frame_height;
    int max_field_height = (CVBS_MAX_HEIGHT + 1) / 2;
    int odd_height = decoder->field_line_count[0];
    int even_height = decoder->field_line_count[1];

    if (frame_width < 1 || frame_width > CVBS_MAX_WIDTH) return;
    if (frame_height < 1) return;
    if (frame_height > CVBS_MAX_HEIGHT) frame_height = CVBS_MAX_HEIGHT;
    if (odd_height < 0) odd_height = 0;
    if (even_height < 0) even_height = 0;
    if (odd_height > max_field_height) odd_height = max_field_height;
    if (even_height > max_field_height) even_height = max_field_height;

    uint8_t *odd_field = decoder->field_buffer[0];   // Odd field (frame lines 1, 3, 5...)
    uint8_t *even_field = decoder->field_buffer[1];  // Even field (frame lines 0, 2, 4...)
    uint8_t *frame = decoder->frame_buffer;

    // Check which fields are valid.
    // Weave only when both fields are temporally adjacent; otherwise one field is stale
    // and we should bob from the newest field to avoid old/offset field pairing.
    bool have_odd = decoder->field_ready[0];
    bool have_even = decoder->field_ready[1];
    if (have_odd && have_even) {
        uint64_t odd_seq = decoder->field_last_update_seq[0];
        uint64_t even_seq = decoder->field_last_update_seq[1];
        uint64_t seq_diff = (odd_seq > even_seq) ? (odd_seq - even_seq) : (even_seq - odd_seq);
        if (seq_diff > 1) {
            if (odd_seq >= even_seq) {
                have_even = false;
            } else {
                have_odd = false;
            }
        }
    }

    // RGB24 row stride (3 bytes per pixel since the colour decode).
    const size_t row_bytes = (size_t)frame_width * 3u;
    int generated_lines = 0;
    decoder->last_weave = have_odd && have_even;

    if (have_odd && have_even) {
        // Weave mode: keep each field's real row count so odd-height systems
        // render 625/525 rows correctly instead of collapsing to an even count.
        int max_rows = odd_height > even_height ? odd_height : even_height;
        for (int fl = 0; fl < max_rows; fl++) {
            int even_y = fl * 2;
            int odd_y = even_y + 1;
            if (fl < even_height && even_y < frame_height) {
                const uint8_t *src_even = even_field + (size_t)fl * row_bytes;
                uint8_t *dst_even = frame + (size_t)even_y * row_bytes;
                memcpy(dst_even, src_even, row_bytes);
                if (generated_lines < even_y + 1) generated_lines = even_y + 1;
            }
            if (fl < odd_height && odd_y < frame_height) {
                const uint8_t *src_odd = odd_field + (size_t)fl * row_bytes;
                uint8_t *dst_odd = frame + (size_t)odd_y * row_bytes;
                memcpy(dst_odd, src_odd, row_bytes);
                if (generated_lines < odd_y + 1) generated_lines = odd_y + 1;
            }
        }
    } else if (have_odd) {
        // Bob mode with odd field only: duplicate lines with interpolation.
        // Per-byte averaging keeps the RGB channels independent (the legacy
        // 32-bit word trick would now straddle pixel boundaries at x3).
        int field_height = odd_height;
        if (field_height < 1) return;
        if (frame_height > 0) memcpy(frame, odd_field, row_bytes);  // dst_even line 0
        if (frame_height > 1) memcpy(frame + row_bytes, odd_field, row_bytes);  // dst_odd line 0

        for (int fl = 1; fl < field_height; fl++) {
            const uint8_t *src = odd_field + (size_t)fl * row_bytes;
            const uint8_t *src_prev = odd_field + (size_t)(fl - 1) * row_bytes;
            int even_y = fl * 2;
            int odd_y = even_y + 1;

            if (odd_y < frame_height) {
                uint8_t *dst_odd = frame + (size_t)odd_y * row_bytes;
                memcpy(dst_odd, src, row_bytes);
            }
            if (even_y < frame_height) {
                uint8_t *dst_even = frame + (size_t)even_y * row_bytes;
                for (size_t x = 0; x < row_bytes; x++) {
                    dst_even[x] = (uint8_t)((src_prev[x] + src[x]) >> 1);
                }
            }
        }
        generated_lines = field_height * 2;
        if (generated_lines > frame_height) generated_lines = frame_height;
    } else if (have_even) {
        // Bob mode with even field only
        int field_height = even_height;
        if (field_height < 1) return;
        for (int fl = 0; fl < field_height - 1; fl++) {
            const uint8_t *src = even_field + (size_t)fl * row_bytes;
            const uint8_t *src_next = even_field + (size_t)(fl + 1) * row_bytes;
            int even_y = fl * 2;
            int odd_y = even_y + 1;

            if (even_y < frame_height) {
                uint8_t *dst_even = frame + (size_t)even_y * row_bytes;
                memcpy(dst_even, src, row_bytes);
            }
            if (odd_y < frame_height) {
                uint8_t *dst_odd = frame + (size_t)odd_y * row_bytes;
                for (size_t x = 0; x < row_bytes; x++) {
                    dst_odd[x] = (uint8_t)((src[x] + src_next[x]) >> 1);
                }
            }
        }
        // Last line: just duplicate
        int last_fl = field_height - 1;
        const uint8_t *src_last = even_field + (size_t)last_fl * row_bytes;
        int even_y = last_fl * 2;
        int odd_y = even_y + 1;
        if (even_y < frame_height) {
            uint8_t *dst_even_last = frame + (size_t)even_y * row_bytes;
            memcpy(dst_even_last, src_last, row_bytes);
        }
        if (odd_y < frame_height) {
            uint8_t *dst_odd_last = frame + (size_t)odd_y * row_bytes;
            memcpy(dst_odd_last, src_last, row_bytes);
        }
        generated_lines = field_height * 2;
        if (generated_lines > frame_height) generated_lines = frame_height;
    }

    // Full-frame line systems are odd-height (625/525). Duplicate final line if needed.
    if (generated_lines > 0 && frame_height > generated_lines) {
        const uint8_t *src_last = frame + (size_t)(generated_lines - 1) * row_bytes;
        for (int y = generated_lines; y < frame_height; y++) {
            memcpy(frame + (size_t)y * row_bytes, src_last, row_bytes);
        }
    }
    // If neither field ready, frame_buffer keeps its previous content
}

//-----------------------------------------------------------------------------
// Field Completion
//-----------------------------------------------------------------------------

// Display-thread load shedding. The Video panel decode runs on the display
// thread from the lossy display FIFO (BUF_DISPLAY). When it costs more than
// real time (measured 2026-12-16, i9-7980XE, PAL Test Gen at a paced
// 40 MSPS: ~1.7-1.9 ms per 1.64 ms block = resampler ~0.55 + sync pass
// ~0.43 + pixel decode ~0.82 ms) the FIFO used to fill in ~14 s and then
// drop single blocks ~75 times a second; every drop splices the sample
// stream (stream jump), so the line/field counters were wrong most of the
// time: a torn, rolling picture. Instead the decoders now skip the PIXEL
// pass of whole frames while the FIFO backs up and keep the per-sample
// sync/PLL/VBI pass on every sample, so the picture keeps its lock and
// only its update rate drops. Levels: 0 = every frame, 1 = 1 in 2,
// 2 = 1 in 4. Thresholds in queued 65536-sample blocks (1.64 ms each at
// 40 MSPS); level 1 starts above the hsdaoh delivery burst (~14 blocks),
// and only once the FIFO has not drained (to CVBS_SHED_OFF) for
// CVBS_SHED_L1_HOLD_US: a device that hands over a whole frame at once
// (Magewell 2048x2048 at 40 MSPS: 64 blocks every 105 ms) is not an
// overload while the thread clears each burst before the next.
#define CVBS_SHED_L1_ON 32u
#define CVBS_SHED_L1_HOLD_US 250000u
#define CVBS_SHED_L2_ON 128u
#define CVBS_SHED_L2_OFF 32u
#define CVBS_SHED_OFF 4u
static _Atomic int g_cvbs_shed_level;
static _Atomic uint64_t g_cvbs_shed_frames;   // display frames processed at level > 0

int gui_cvbs_set_display_backlog(unsigned frames) {
    // Display thread only: when the FIFO last drained.
    static uint64_t drained_us;
    const uint64_t now_us = get_time_us();
    if (frames <= CVBS_SHED_OFF || !drained_us) drained_us = now_us;
    int level = atomic_load_explicit(&g_cvbs_shed_level, memory_order_relaxed);
    if (frames >= CVBS_SHED_L2_ON) level = 2;
    else if (frames >= CVBS_SHED_L1_ON && level < 1 && now_us - drained_us >= CVBS_SHED_L1_HOLD_US) level = 1;
    else if (frames <= CVBS_SHED_OFF) level = 0;
    else if (frames <= CVBS_SHED_L2_OFF && level == 2) level = 1;
    atomic_store_explicit(&g_cvbs_shed_level, level, memory_order_relaxed);
    if (level) atomic_fetch_add_explicit(&g_cvbs_shed_frames, 1, memory_order_relaxed);
    return level;
}

uint64_t gui_cvbs_display_shed_frames(void) {
    return atomic_load_explicit(&g_cvbs_shed_frames, memory_order_relaxed);
}

// Display backlog cuts (gui_display_thread.c, display thread). When even
// the shed decode cannot keep up, the display thread discards queued
// blocks in one cut. A cut of arbitrary length splices the decode: the H
// phase re-snaps but the line / field counters are off by the gap mod a
// line until the next VBI (a torn field). Each panel feed therefore
// discards a little more input, up to the next whole colour sequence
// (625 lines: 4 frames, 525 lines: 2 frames) measured in the decoder's own
// line period, so the decode carries on phase-continuous across the cut.
static uint32_t g_cvbs_cut_seq;
static uint64_t g_cvbs_cut_samples;

void gui_cvbs_note_display_cut(uint64_t samples) {
    g_cvbs_cut_samples = samples;
    g_cvbs_cut_seq++;
}

// Input samples to discard after a cut of cut_samples input samples.
static uint64_t cvbs_cut_extension(const cvbs_decoder_t *decoder, uint64_t cut_samples,
                                   uint32_t in_rate, uint32_t out_rate) {
    if (!cut_samples || !in_rate || !out_rate) return 0;
    const double nominal = cvbs_nominal_line_period(decoder);
    double period = cvbs_effective_line_period(decoder);
    // The measured period while locked (the source clock against the
    // capture clock), else nominal.
    if (!decoder->pll.locked || !(period > nominal * 0.99 && period < nominal * 1.01))
        period = nominal;
    const bool ntsc = decoder->state.format == CVBS_FORMAT_NTSC;
    const double lines = ntsc ? 2.0 * 525.0 : 4.0 * 625.0;
    const double unit = lines * period * (double)in_rate / (double)out_rate;
    if (!(unit >= 1.0)) return 0;
    double rest = fmod((double)cut_samples, unit);
    if (rest < 0.5) return 0;
    return (uint64_t)llround(unit - rest);
}

int gui_cvbs_display_shed_level(void) {
    return atomic_load_explicit(&g_cvbs_shed_level, memory_order_relaxed);
}

// At a frame start (first field). Panel feeds only (shed_allowed); SECAM
// keeps the full decode (its per-field ident/calibration commit reads the
// rows the pixel pass records).
static void cvbs_shed_decide(cvbs_decoder_t *decoder) {
    int level = 0;
    if (decoder->shed_allowed && decoder->pixels_wanted &&
        decoder->state.format != CVBS_FORMAT_SECAM)
        level = atomic_load_explicit(&g_cvbs_shed_level, memory_order_relaxed);
    const unsigned every = level >= 2 ? 4u : level == 1 ? 2u : 1u;
    decoder->shed_phase = (uint8_t)((decoder->shed_phase + 1u) % every);
    decoder->shed_frame = decoder->shed_phase != 0;
    if (decoder->shed_frame) decoder->frames_shed++;
}

// Complete a field - deinterlace and copy to display buffer
static void complete_field_pll(cvbs_decoder_t *decoder) {
    if (!decoder) return;

    // Capture field decode timing and reset for next field
    if (cvbs_panel_accounting(decoder)) {
        g_field_decode_avg_ms = g_field_decode_us / 1000.0;
        g_field_decode_us = 0;
    }

    int line_count = decoder->pll.current_line;

    // Expected lines for THIS field's parity (PAL 312/313, NTSC 263/262 -
    // the legacy code assumed one count for both parities).
    int expected_lines = cvbs_profile(decoder)->field_lines[
        decoder->state.current_field ? 1 : 0];

    // Only accept if we got a reasonable field (at least 80% of expected lines)
    // This prevents accepting partial/corrupted fields after format switch
    int min_lines = expected_lines * 4 / 5;
    if (line_count < min_lines) return;

    if (decoder->hold_frame_for_relock) {
        if (!decoder->pll.locked || decoder->debug.hsyncs_last_field < min_lines) return;
        const cvbs_receiver_t *receiver = decoder->receiver;
        // Give the new separator a field to settle after the scout. If
        // scouting fails, the regular PLL may still lock on the raw signal.
        if (receiver) {
            bool scouting = !receiver->sync_valid && receiver->sync_attempt_pos == 0;
            double elapsed = (double)(decoder->global_sample_pos - receiver->sync_attempt_pos);
            if (scouting || elapsed < expected_lines * cvbs_nominal_line_period(decoder)) return;
        }
        decoder->hold_frame_for_relock = false;
    }

    // Mark this field as received
    int field_idx = decoder->state.current_field ? 1 : 0;
    if (line_count > decoder->field_height) line_count = decoder->field_height;
    decoder->field_ready[field_idx] = true;
    decoder->field_line_count[field_idx] = line_count;
    decoder->field_sequence++;
    decoder->field_last_update_seq[field_idx] = decoder->field_sequence;
    if (decoder->vscope) gui_vectorscope_end_field_parity(decoder->vscope, field_idx);
    // WFM locked to this decoder's fields: a frame is field 1 + field 2 of
    // one frame; in the Video panel's Field view, each field alone.
    if (decoder->wfm)
        gui_wfm_end_field_locked(decoder->wfm, field_idx, gui_cvbs_field1_parity(decoder),
                                 decoder->field_view == CVBS_FIELD_VIEW_FIELD);

    // Deinterlace and display - works with one or both fields
    // Bob mode is used until both fields are available, then weave takes over
    int frame_h = decoder->frame_height;
    int frame_w = decoder->frame_width;
    if (frame_h > CVBS_MAX_HEIGHT) frame_h = CVBS_MAX_HEIGHT;
    if (frame_w > CVBS_MAX_WIDTH) frame_w = CVBS_MAX_WIDTH;
    if (frame_w < 1) return;
    if (decoder->pixels_wanted && decoder->shed_frame) {
        // Shed field: its buffer holds no picture (cleared at the field
        // start). Never weave or bob it; the screen keeps the last picture.
        decoder->field_ready[field_idx] = false;
        decoder->shed_hold_publish = true;
    } else if (decoder->pixels_wanted && decoder->shed_hold_publish) {
        // First field decoded after a shed: publishing now would bob it
        // alone (a one-picture vertical-resolution flicker). Its pair
        // completes the next woven picture.
        decoder->shed_hold_publish = false;
    } else if (decoder->pixels_wanted) {
        deinterlace_fields(decoder);

        // Copy deinterlaced frame to back buffer (display thread writes here)
        memcpy(decoder->display_back, decoder->frame_buffer,
               (size_t)frame_w * 3u * (size_t)frame_h);
        decoder->display_back_field = field_idx;
        // Signal that new frame is ready for the render thread
        atomic_store(&decoder->display_ready, 1);
        /* No network or encoder work here: optional bounded frame handoff only.
         * The decoder owns display_back; callback must copy before returning. */
        if (decoder->monitor_frame_sink)
            decoder->monitor_frame_sink(decoder->monitor_frame_sink_context,
                decoder->display_back, (unsigned)frame_w, (unsigned)frame_h, get_time_us());
    }
    decoder->state.frame_complete = true;
    decoder->state.frames_decoded++;
    decoder->debug.fields_decoded++;
#if CVBS_LIVE_DIAG
    if (decoder->state.frames_decoded % CVBS_LIVE_DIAG_EVERY == 0) {
        cvbs_diag_dump(decoder);
    }
#endif
}

static bool cvbs_history_has_hits(uint32_t history, int minimum) {
    while (history) {
        if (--minimum == 0) return true;
        history &= history - 1;
    }
    return false;
}

static bool cvbs_recent_adc_h(const cvbs_decoder_t *decoder, size_t now) {
    const cvbs_raw_h_probe_t *probe = &decoder->vsync.raw_h_probe;
    double rate = cvbs_rate(decoder);
    if (now - probe->last_match >= 0.002 * rate) return false;
    // Require coverage across 8 ms and one of the last two windows. Stale
    // votes from before a dropout must not publish a field of sparse pulses.
    return (probe->matched_windows & 3u) && cvbs_history_has_hits(probe->matched_windows, 7);
}

// Commit a verified field boundary (the ported RF-decoder model; see
// cvbs_vbi_first_eq below). The previous field is completed, the new field
// is anchored at its exact boundary (first EQ - boundary*line), and the PLL
// phase / line counter are re-based so subsequent phase wraps number lines
// from the boundary - exactly the RF decoder's field_start + line*period map
// expressed in the PLL's streaming form.
// parity: 0 = first/odd field (buffer 0), 1 = second/even field (buffer 1).
// verified: this boundary passed the cadence and parity checks against the
// boundary before it. Only those fields count towards the Levels: Fixed latch
// (above CVBS_FIXED_AGREE); a recovery anchor, a first boundary after a hold
// and the line-count fallback are not measurements of a field.
static void cvbs_start_field_anchored(cvbs_decoder_t *decoder, int parity,
                                      size_t global_pos, double new_field_start,
                                      bool publish_previous, bool verified) {
    cvbs_pll_state_t *pll = &decoder->pll;
    double period = pll->line_period + pll->freq_adjust;
    if (period < 1.0) period = cvbs_nominal_line_period(decoder);

    // The free-running line counter can reach a field boundary without
    // any input sync. A 2 ms allowance covers the normal gap across VBI.
    size_t last_h = decoder->vsync.last_h_pos;
    bool sliced_h = last_h && global_pos - last_h < 0.002 * cvbs_rate(decoder);
    if (publish_previous && (sliced_h || cvbs_recent_adc_h(decoder, global_pos)))
        complete_field_pll(decoder);
    if (sliced_h) {
        commit_adaptive_levels(decoder, verified);
        if (cvbs_receiver_supported(decoder)) cvbs_receiver_field(decoder, verified);
        cvbs_secam_field_commit(decoder);
    }

    // Anchor line 0 at the field start. The detection happens at the first
    // EQ pulse, which sits boundary lines (0.5/1.0) INTO the new field.
    // A new frame starts with the first field: pick whether its two fields
    // decode pixels (the previous field was completed above, under the
    // previous frame's choice).
    if (!parity) cvbs_shed_decide(decoder);

    double into_field = (double)global_pos - new_field_start;
    if (into_field < 0.0) into_field = 0.0;
    int line = (int)(into_field / period);
    double phase = into_field - (double)line * period;
    int field_idx = parity ? 1 : 0;
    if (decoder->field_buffer[field_idx]) {
        size_t clear_bytes = (size_t)decoder->frame_width * 3u * (size_t)decoder->field_height;
        memset(decoder->field_buffer[field_idx], 0, clear_bytes);
    }
    if (!publish_previous) {
        decoder->field_ready[0] = decoder->field_ready[1] = false;
    }
    decoder->field_ready[field_idx] = false;
    decoder->field_line_count[field_idx] = 0;
    decoder->ntsc_wait_for_anchor = false;
    pll->current_line = line;
    pll->phase = phase;
    pll->samples_in_line = 0;
    decoder->state.current_field = parity ? 1 : 0;
    decoder->state.in_vsync = true;   // inside the vertical blanking interval
    decoder->lines_since_vsync = 0;
    decoder->debug.hsyncs_last_field = 0;
    decoder->debug.vsync_found++;
}

// Compare the raw leading and trailing edges when the sliced train
// disagrees with the established sequence. A missing initial EQ or broad
// pulse can shift that train by half a line and invert its parity.
static int cvbs_raw_pulse(const int16_t *ring, double pos, double width, int flank) {
    size_t a = (size_t)llround(pos), b = (size_t)llround(pos + width);
    const size_t mask = CVBS_VBLANK_SAMPLES - 1;
    return ring[(a - flank) & mask] - ring[(a + flank) & mask] +
           ring[(b + flank) & mask] - ring[(b - flank) & mask];
}

// Weakest of the leading and trailing edge swings at a raw sync pulse.
static int cvbs_raw_edge_strength(const int16_t *ring, size_t a, size_t b, int flank) {
    const size_t mask = CVBS_VBLANK_SAMPLES - 1;
    int down = ring[(a - flank) & mask] - ring[(a + flank) & mask];
    int up = ring[(b + flank) & mask] - ring[(b - flank) & mask];
    return down < up ? down : up;
}

static int cvbs_raw_parity(const cvbs_baseband_profile_t *p, const int16_t *ring, double first,
                           double period, double us, int flank, int train_score) {
    int n = p->eq_count;
    double half = period / 2;
    int pre[2] = {0}, post[2] = {0};
    for (int parity = 0; parity < 2; parity++) {
        double before = first - p->boundary_lines[parity] * period;
        double after = first + (3 * n + parity) * half;
        for (int j = 0; j < 3; j++) {
            pre[parity] += cvbs_raw_pulse(ring, before - j * period, p->h_pulse_us * us, flank);
            post[parity] += cvbs_raw_pulse(ring, after + j * period, p->h_pulse_us * us, flank);
        }
    }
    int parity = pre[1] > pre[0];
    if (post[parity] <= post[1 - parity] || pre[parity] <= 0 || post[parity] <= 0 ||
        pre[parity] - pre[1 - parity] < train_score / (3 * n) ||
        post[parity] - post[1 - parity] < train_score / (3 * n)) return -1;
    return parity;
}

// Edges alone can coincide with an interferer's zero crossings. After the
// two broads used by the early handshake, verify the low sync level
// persists across the interior of the remaining broads into their porch.
static bool cvbs_raw_late_broads(const cvbs_receiver_t *r, const cvbs_baseband_profile_t *p,
                                 double eq, double period) {
    const int16_t *ring = r->raw_vblank;
    const size_t mask = CVBS_VBLANK_SAMPLES - 1;
    double half = period / 2, width = p->broad_pulse_us * period / p->line_us;
    double porch = half - width;
    int hits = 0;
    for (int j = 2; j < p->eq_count; j++) {
        double start = eq + (p->eq_count + j) * half;
        int baseline = INT16_MAX;
        for (int k = 1; k <= 3; k++) {
            int sample = ring[(size_t)llround(start + width + k * porch / 4) & mask];
            if (sample < baseline) baseline = sample;
        }
        int low = 0;
        for (int k = 1; k <= 9; k++) {
            int sample = ring[(size_t)llround(start + k * width / 10) & mask];
            if (baseline - sample > 0.08 * r->sync_span) low++;
        }
        if (low >= 7) hits++;
    }
    return hits >= p->eq_count - 3;
}

static bool cvbs_raw_boundary(cvbs_decoder_t *decoder, double eq, double period,
                              size_t now, cvbs_vblank_match_t *match, double min_edge) {
    const cvbs_baseband_profile_t *p = cvbs_profile(decoder);
    const double us = period / p->line_us;
    const int n = p->eq_count, flank = (int)fmax(1, round(.6 * us));
    const double half = period / 2;
    const int16_t *ring = decoder->receiver->raw_vblank;
    double oldest = eq - 5 * period;
    if (oldest < 0 || now - oldest >= CVBS_VBLANK_SAMPLES ||
        eq + (3 * n + 1) * half + 3.2 * period >= now) return false;
    int best = 0;
    double first = 0;
    for (int shift = -2; shift <= 2; shift++) {
        for (int tick = -8; tick <= 8; tick++) {
            double start = eq + shift * half + tick * .25 * us;
            int score = 0;
            for (int j = 0; j < 3 * n; j++) {
                double width = j >= n && j < 2 * n ? p->broad_pulse_us : p->eq_pulse_us;
                double pos = start + j * half;
                if (min_edge > 0 && cvbs_raw_edge_strength(ring, (size_t)llround(pos),
                    (size_t)llround(pos + width * us), flank) <= min_edge) {
                    score = 0;
                    break;
                }
                score += cvbs_raw_pulse(ring, pos, width * us, flank);
            }
            // For an unsliced train, rank only candidates whose surrounding
            // H pulses agree on parity. A stronger unverified phase can
            // otherwise hide a complete train in the same search window.
            if (score > best && cvbs_raw_late_broads(decoder->receiver, p, start, period) && (min_edge <= 0 ||
                cvbs_raw_parity(p, ring, start, period, us, flank, score) >= 0)) {
                best = score;
                first = start;
            }
        }
    }
    if (!best) return false;
    int parity = cvbs_raw_parity(p, ring, first, period, us, flank, best);
    if (parity < 0) return false;
    *match = (cvbs_vblank_match_t){first, first - p->boundary_lines[parity] * period, parity};
    return true;
}

// Fold both flanks of the post-EQ pulses at half-line cadence. A weak
// train has a peak confined to the EQ slot. Periodic interference also
// produces peaks in the quiet interval between successive pulses.
static double cvbs_post_eq_score(const cvbs_receiver_t *r, int count, double start,
                                 double half_line, double width, double min_pulse) {
    const size_t mask = CVBS_VBLANK_SAMPLES - 1;
    const int16_t *ring = r->raw_vblank;
    int down = 0, up = 0, hits = 0;
    // Integrate the tip and its neighbouring porches. A single noisy
    // sample on either edge should not determine an entire pulse's vote.
    for (int j = 0; j < count; j++) {
        double pulse = start + j * half_line;
        int leading = 0, trailing = 0;
        for (int k = 0; k < 8; k++) {
            double pos = pulse + (k + 0.5) * width / 8;
            int tip = ring[(size_t)llround(pos) & mask];
            leading += ring[(size_t)llround(pos - width) & mask] - tip;
            trailing += ring[(size_t)llround(pos + width) & mask] - tip;
        }
        down += leading;
        up += trailing;
        if (leading > 8 * min_pulse && trailing > 8 * min_pulse) hits++;
    }
    // Do not let one surviving full-height pulse stand in for a weak train.
    if (min_pulse > 0 && hits < count - 2) return 0;
    return fmin(down, up) / (8 * count);
}

static bool cvbs_raw_post_eq(const cvbs_receiver_t *r, const cvbs_baseband_profile_t *p,
                             double first_eq, double period) {
    double us = period / p->line_us;
    double tail = first_eq + p->eq_count * period;
    double width = p->eq_pulse_us * us, half_line = 0.5 * period;
    double peak = 0;
    for (int tick = -8; tick <= 8; tick++) {
        double score = cvbs_post_eq_score(r, p->eq_count, tail + tick * 0.25 * us,
                                          half_line, width, 0.01 * r->sync_span);
        peak = fmax(peak, score);
    }
    if (peak <= 0.03 * r->sync_span || !cvbs_raw_late_broads(r, p, first_eq, period)) return false;
    // A lone noise excursion is not evidence of periodicity. Look for
    // comparable peaks in two non-overlapping off-slot pulse windows.
    double first_off = 0;
    for (double offset = 4 * us; offset < half_line - 5 * us; offset += 0.25 * us) {
        if (cvbs_post_eq_score(r, p->eq_count, tail + offset, half_line, width, 0) >= 0.8 * peak) {
            if (first_off > 0 && offset - first_off > 2 * width) return false;
            if (!first_off) first_off = offset;
        }
    }
    return true;
}

// If the slice has drifted outside the waveform, locate two consecutive H
// pulses directly in the recent ADC samples. Replay from the last H edge
// so the new slice and the live inverse filter use the same baseline.
static bool cvbs_reslice_horizontal(cvbs_decoder_t *decoder, cvbs_receiver_t *r, double rate) {
    const size_t mask = CVBS_VBLANK_SAMPLES - 1;
    size_t now = decoder->global_sample_pos;
    double us = rate / 1e6, period = cvbs_effective_line_period(decoder);
    size_t line = (size_t)llround(period);
    if (!line || now < 3 * line || 3 * line >= CVBS_VBLANK_SAMPLES) return false;
    const cvbs_baseband_profile_t *p = cvbs_profile(decoder);
    int flank = (int)fmax(1, round(0.5 * us));
    size_t width = (size_t)llround(p->h_pulse_us * us);
    size_t porch = (size_t)llround((p->burst_end_us + 0.4) * us);
    size_t best_edge = 0;
    double best = 0.4 * r->sync_span;
    for (size_t edge = now - porch - line - 1; edge < now - porch; edge += flank) {
        int current = cvbs_raw_edge_strength(r->raw_vblank, edge, edge + width, flank);
        int prior = cvbs_raw_edge_strength(r->raw_vblank, edge - line, edge - line + width, flank);
        int strength = current < prior ? current : prior;
        if (strength > best) {
            best = strength;
            best_edge = edge;
        }
    }
    if (!best_edge) return false;

    double alpha = 1 - exp(-2 * M_PI * 300000 / rate);
    double inverse = 2 * M_PI * r->applied_corner;
    double lowpass = r->raw_vblank[(best_edge - flank) & mask], integral = 0;
    double tip = 0, midpoint = 0, restored = 0;
    size_t tip_at = best_edge + width / 2;
    for (size_t pos = best_edge; pos < now; pos++) {
        lowpass += alpha * (r->raw_vblank[pos & mask] - lowpass);
        integral += (lowpass - r->sync_center - 2 * M_PI * 80 * integral) / rate;
        restored = lowpass + inverse * integral;
        if (pos == tip_at) tip = restored;
        if (pos == best_edge + porch) {
            double span = restored - tip;
            if (span < 0.6 * r->sync_span || span > 1.5 * r->sync_span) return false;
            midpoint = (tip + restored) * 0.5;
        }
    }
    r->sync_integral = integral;
    r->sync_lowpass = lowpass;
    r->last_sync_sample = restored;
    r->sync_threshold = midpoint;
    r->sync_slice_step = 0;
    r->sync_porch_pos = best_edge + porch;
    decoder->last_filtered_above = restored > midpoint;
    decoder->vsync.in_pulse = false;
    return true;
}

// A DC step can carry the inverse-filter slice past the vertical train.
// Look behind the current H phase for the actual leading AND trailing
// edges of all three sections. A predicted field time alone is insufficient.
static bool cvbs_raw_train(cvbs_decoder_t *decoder, size_t now, double period,
                           cvbs_vblank_match_t *match) {
    cvbs_receiver_t *r = decoder->receiver;
    const cvbs_baseband_profile_t *p = cvbs_profile(decoder);
    // A slipped slicer can move the horizontal PLL away from an intact
    // vertical train. Use the previous measured boundary for a second phase
    // reference, then require actual EQ, broad and flanking H edges in ADC.
    if (r->sync_valid && decoder->vsync.have_field) {
        int next = !decoder->vsync.field_parity;
        double expected = decoder->vsync.field_start +
            (p->field_cadence_lines + p->boundary_lines[next]) * period;
        double age = (now - expected) / period;
        if (age >= CVBS_RAW_TRAIN_DELAY_LINES - 1 && age < CVBS_RAW_TRAIN_DELAY_LINES + 1 &&
            cvbs_raw_boundary(decoder, expected, period, now, match, 0.15 * r->sync_span))
            return true;
    }
    if (!r->sync_valid || !decoder->pll.locked || now < 23 * period ||
        (decoder->vsync.have_field && now - decoder->vsync.field_start <
         (p->field_cadence_lines - 2) * period)) return false;
    double eq = now - CVBS_RAW_TRAIN_DELAY_LINES * period;
    double us = period / p->line_us;
    int flank = (int)fmax(1, round(0.6 * us));
    int n = p->eq_count;
    // At least one interior broad must straddle the predicted line or
    // half-line phase before running the full raw parity search.
    bool broad = false;
    for (int phase = 0; phase < 2 && !broad; phase++) {
        double pos = eq + (n + 2 + phase) * period * 0.5;
        for (int tick = -3; tick <= 3; tick++) {
            if (cvbs_raw_pulse(r->raw_vblank, pos + tick * 0.5 * us,
                               p->broad_pulse_us * us, flank) > r->sync_span) {
                broad = true;
                break;
            }
        }
    }
    return broad && cvbs_raw_boundary(decoder, eq, period, now, match, 0.25 * r->sync_span);
}

// A displaced train must repeat at H cadence before moving a locked PLL.
static bool cvbs_receiver_h_confirmed(cvbs_receiver_t *r, double start,
                                      double phase, double period) {
    if (fabs(remainder(phase, period)) <= 0.15 * period) {
        r->unconfirmed_h = 0;
        return true;
    }
    double last = r->unconfirmed_h;
    r->unconfirmed_h = start;
    if (last <= 0) return false;
    double spacing = (start - last) / period;
    return fabs(spacing - 1) < 0.075 ||
           (last == r->last_wide_h && fabs(spacing - 2) < 0.075);
}

// The first EQ pulse of a pre-EQ train: derive the field parity from the
// EQ-to-last-H phase (half-line vs integer-line), place the field boundary
// exactly (first_eq - boundary*line), and validate the previous field's
// cadence (312.5/262.5 lines) with explicit reject reasons - the ported
// gui_rf_preview.c rf_vertical_start model that replaced the interval
// half-line counting and the >=15-half-lines parity guess, which mis-framed
// whenever the EQ train was noisy.
static void cvbs_vbi_first_eq(cvbs_decoder_t *decoder, size_t first_eq_pos,
                              size_t before_h, size_t global_pos) {
    cvbs_vsync_state_t *vs = &decoder->vsync;
    cvbs_pll_state_t *pll = &decoder->pll;
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    bool pal = (decoder->state.format != CVBS_FORMAT_NTSC);
    double period = pll->line_period + pll->freq_adjust;
    if (period < 1.0) period = cvbs_nominal_line_period(decoder);

    // Raw slicing can mistake picture transitions for a vertical train
    // during initial 50-ohm acquisition. Keep rendering via the PLL while
    // the scout collects its first window. If it fails, allow raw VBI again.
    const cvbs_receiver_t *receiver = decoder->receiver;
    if (receiver && cvbs_receiver_supported(decoder) &&
        !receiver->sync_valid && receiver->sync_attempt_pos == 0) return;

    // Stream acquisition: no H pulse has ever been classified, so no parity
    // can be derived and no field is pending - this is not signal damage,
    // so it is not counted as a rejection. The next train establishes
    // everything (the RF decoder starts the same way).
    if (before_h == 0) {
        return;
    }
    // A valid first EQ needs a recent H reference (the pulse before the
    // train must be a normal H sync within ~2 lines).
    if ((double)(first_eq_pos - before_h) > period * 2.1) {
        vs->vsync_candidates++;
        vs->fields_rejected++;
        vs->reject_parity++;
        snprintf(vs->last_reject_reason, sizeof(vs->last_reject_reason),
                 "vertical EQ lacks recent H reference");
        // A stream jump (a display-buffer drop splicing the sample stream)
        // can land inside a train, leaving the last H reference across the
        // gap. Drop the stale boundary reference too, so the NEXT train
        // re-bootstraps the field sequence instead of failing its cadence
        // against a two-field-old reference (measured: two to three
        // rejected fields per gap before this - each reject anchoring via
        // the overflow fallback, shifting the picture's line numbering).
        cvbs_ntsc_break_sequence(decoder);
        vs->have_field = false;
        return;
    }

    // Parity from the EQ-to-last-H phase: half-line vs integer-line.
    double relative = (double)(first_eq_pos - before_h) / period;
    double half_distance = fabs(relative - (floor(relative) + 0.5));
    double integer_distance = fabs(relative - floor(relative + 0.5));
    bool half = half_distance < integer_distance;
    if (fmin(half_distance, integer_distance) > 0.18) {
        vs->vsync_candidates++;
        vs->fields_rejected++;
        vs->reject_parity++;
        snprintf(vs->last_reject_reason, sizeof(vs->last_reject_reason),
                 "vertical EQ/H parity phase uncertain");
        return;
    }

    int parity = pal ? (half ? 0 : 1) : (half ? 1 : 0);
    double boundary = pal ? (parity == 0 ? 0.5 : 1.0)
                          : (parity == 0 ? 1.0 : 0.5);
    double new_field_start = (double)first_eq_pos - boundary * period;
    cvbs_vblank_match_t raw;
    if (receiver && vs->have_field &&
        cvbs_raw_boundary(decoder, first_eq_pos, period, global_pos, &raw,
                          parity == vs->field_parity ? 0 : 0.15 * receiver->sync_span)) {
        parity = raw.parity;
        new_field_start = raw.line_zero;
    }

    if (vs->have_field) {
        vs->vsync_candidates++;
        double elapsed_lines =
            (new_field_start - (double)vs->field_start) / period;
        if (fabs(elapsed_lines - profile->field_cadence_lines) < 2.0 &&
            parity != vs->field_parity) {
            // Verified boundary: commit the completed field, anchor the new.
            cvbs_start_field_anchored(decoder, parity, global_pos, new_field_start, true, true);
            if (decoder->receiver) {
                decoder->receiver->anchored_pos = global_pos;
                decoder->receiver->tried_corners = 0;
            }
            vs->fields_accepted++;
        } else {
            cvbs_ntsc_break_sequence(decoder);
            vs->fields_rejected++;
            if (fabs(elapsed_lines - profile->field_cadence_lines) >= 2.0) {
                vs->reject_cadence++;
                snprintf(vs->last_reject_reason, sizeof(vs->last_reject_reason),
                         "vertical field cadence outside profile");
                // RECOVERY ANCHOR: a cadence-off candidate passed the
                // recent-H and parity-phase gates, so it is a real train
                // whose SEQUENCE broke - a stream jump (a display-buffer
                // drop splicing the sample stream) shifted the elapsed
                // sample count by the gap. Anchor the new field at the
                // MEASURED boundary anyway. The overflow fallback would otherwise re-anchor at
                // the line-count cap with a GUESSED parity and misplaced
                // line numbering - measured on the gap tests as the
                // shifted-top/weaving picture for a full field per gap.
                // The reject stays counted for the diagnostics; the
                // sequence reference below still tracks this candidate, so
                // the next train's cadence validates normally.
                cvbs_start_field_anchored(decoder, parity, global_pos,
                                          new_field_start, decoder->receiver == NULL && !decoder->hold_frame_for_relock,
                                          false);
                if (decoder->receiver) {
                    decoder->receiver->anchored_pos = global_pos;
                    decoder->receiver->tried_corners = 0;
                }
            } else {
                vs->reject_parity++;
                snprintf(vs->last_reject_reason, sizeof(vs->last_reject_reason),
                         "vertical fields repeat parity");
                // A parity-repeat candidate is ambiguous (a parity glitch
                // or a false candidate that passed the gates): do NOT
                // anchor on it - the old field continues to the overflow
                // fallback and the next train re-establishes.
            }
        }
    } else if (decoder->hold_frame_for_relock) {
        cvbs_start_field_anchored(decoder, parity, global_pos, new_field_start, false, false);
    }
    // The boundary state tracks the newest candidate whether accepted or
    // rejected (the RF decoder's behavior): a bad candidate never poisons
    // the NEXT field's cadence reference.
    vs->field_start = (size_t)new_field_start;
    vs->field_parity = parity;
    vs->have_field = true;
}

// Validate the full train against its pre- and post-blanking H syncs.
// Run the matcher only in the few lines when both sides can be present.
static bool cvbs_receiver_recover_vblank(cvbs_decoder_t *decoder, cvbs_receiver_t *r,
                                        double start, double width, double period,
                                        size_t global_pos, cvbs_vblank_match_t *match) {
    bool broad = width >= 18 && width <= 31;
    if (!broad && (width < 1.35 || width > 13)) return false;
    r->pulses[r->pulse_head] = (cvbs_sync_pulse_t){start, width};
    r->pulse_head = (r->pulse_head + 1) % CVBS_LIVE_VBLANK_PULSES;
    if (r->pulse_count < CVBS_LIVE_VBLANK_PULSES) r->pulse_count++;
    if (broad) r->last_broad = start;
    if (broad || width < 3.5 || r->last_broad == 0) return false;

    double age = start - r->last_broad;
    if (age < 7.75 * period || age > 11 * period ||
        (r->anchored_pos && global_pos - r->anchored_pos < 20 * period)) return false;

    cvbs_sync_pulse_t ordered[CVBS_LIVE_VBLANK_PULSES];
    unsigned first = (r->pulse_head + CVBS_LIVE_VBLANK_PULSES - r->pulse_count) % CVBS_LIVE_VBLANK_PULSES;
    for (unsigned i = 0; i < r->pulse_count; i++) {
        ordered[i] = r->pulses[(first + i) % CVBS_LIVE_VBLANK_PULSES];
    }
    return cvbs_match_vblank(ordered, (int)r->pulse_count, period, cvbs_profile(decoder),
                             start - 16 * period, match);
}

static void cvbs_recover_field(cvbs_decoder_t *decoder, cvbs_receiver_t *r,
                               const cvbs_vblank_match_t *match, double period, size_t pos) {
    cvbs_vsync_state_t *vs = &decoder->vsync;
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    bool publish_previous = false, verified = false;
    if (vs->have_field) {
        vs->vsync_candidates++;
        double lines = (match->line_zero - vs->field_start) / period;
        if (fabs(lines - profile->field_cadence_lines) >= 2) {
            vs->fields_rejected++;
            vs->reject_cadence++;
            snprintf(vs->last_reject_reason, sizeof(vs->last_reject_reason),
                     "vertical field cadence outside profile");
        } else if (match->parity == vs->field_parity) {
            vs->fields_rejected++;
            vs->reject_parity++;
            snprintf(vs->last_reject_reason, sizeof(vs->last_reject_reason),
                     "vertical fields repeat parity");
        } else {
            vs->fields_accepted++;
            verified = true;
            publish_previous = r->anchored_pos != 0 && decoder->state.current_field == vs->field_parity;
        }
    }
    if (!publish_previous) cvbs_ntsc_break_sequence(decoder);
    cvbs_start_field_anchored(decoder, match->parity, pos, match->line_zero, publish_previous, verified);
    vs->field_start = (size_t)match->line_zero;
    vs->field_parity = match->parity;
    vs->have_field = true;
    r->anchored_pos = pos;
    r->tried_corners = 0;
}

// Process a detected H-sync edge - update PLL
static void pll_process_hsync(cvbs_decoder_t *decoder, double phase_at_sync) {
    cvbs_pll_state_t *pll = &decoder->pll;
    cvbs_pll_tuning_t tuning = cvbs_select_pll_tuning(decoder);
    bool fixed_mode = (decoder->sync_mode == CVBS_SYNC_MODE_FIXED);
    bool fixed_locked = fixed_mode && decoder->fixed_sync_locked && decoder->fixed_line_period > 0.0;
    double line_period = fixed_locked ? decoder->fixed_line_period : pll->line_period;
    if (line_period < 1.0) line_period = cvbs_nominal_line_period(decoder);

    // Calculate phase error: how far off was our prediction?
    // Ideal sync should happen at phase = 0 (or line_period)
    double phase_error = phase_at_sync;

    // Wrap to -half_period to +half_period
    if (phase_error > line_period / 2) {
        phase_error -= line_period;
    }

#if CVBS_LIVE_DIAG
    cvbs_diag_record(pll->current_line, decoder->state.current_field,
                     phase_at_sync, phase_error);
#endif

    // Update PLL lock status based on phase error magnitude.
    // good_sync is ALSO the frequency-measurement gate below: once locked
    // (snap each line) a good sync's phase_error is a clean (true - model)
    // period measurement, while an out-of-threshold error on a width-valid
    // H is a STREAM JUMP (a dropped/duplicated feed chunk), not a period
    // error. The snap absorbs the jump; the integrators must not see it -
    // measured on the live path: each drop kicked the frozen-period EMA by
    // up to 0.57 samples and the period walked ~3.5 samples (3000 ppm) off
    // within seconds, shifting every post-VBI line horizontally.
    bool good_sync = fabs(phase_error) < tuning.lock_threshold;
    if (good_sync) {
        pll->good_sync_count++;
        pll->bad_sync_count = 0;
        if (pll->good_sync_count >= PLL_LOCK_COUNT) {
            pll->locked = true;
        }
    } else {
        pll->bad_sync_count++;
        pll->good_sync_count = 0;
        if (pll->bad_sync_count >= PLL_UNLOCK_COUNT) {
            cvbs_ntsc_break_sequence(decoder);
            pll->locked = false;
        }
    }
    if (fixed_mode) {
        if (fixed_locked && pll->locked) {
            // Locked + measured sync: SNAP so the NEXT line wrap lands
            // exactly on the next sync START (the RF decoder's per-line
            // measured-H anchor). phase_at_sync is the phase at the pulse
            // start, so phase - phase_at_sync = the pulse width; with the
            // phase at width on the rising edge, the wrap fires precisely
            // period-width later = the next sync start. The legacy gentle
            // gain left up to lock_threshold samples (~2.5 us at 40 MSPS) of
            // per-line residual jitter, smearing the profile's burst/active
            // sample windows and turning the colour decode into noise.
            //
            // ALWAYS snap, whatever the phase error magnitude: the pulse
            // was classified H by WIDTH (3.5-8 us) - that classification is
            // the noise filter, and a width-valid H with a huge phase error
            // is a STREAM JUMP (a display-buffer drop splices the sample
            // stream), not noise. The old wild-sync guard (drop syncs with
            // > 0.4 line of error, never snap to them) deadlocked after a
            // jump: the phase stayed off, every sync stayed wild, the lock
            // dropped to the transitional hold which never re-anchored, and
            // the decoder never re-locked (measured: random 1-8 ms gaps in
            // the EBU capture left it stuck at a constant -504-sample error
            // for the rest of the stream, ~300 lines and counting). Snapping
            // absorbs a jump in ONE sync line; the bad-sync accounting below
            // still tracks genuinely noisy stretches.
            if (fabs(phase_error) < tuning.lock_threshold) {
                if (decoder->fixed_bad_syncs > 0) decoder->fixed_bad_syncs--;
            } else if (fabs(phase_error) > line_period * 0.30) {
                int expected_lines = cvbs_profile(decoder)->field_lines[
                    decoder->state.current_field ? 1 : 0];
                bool near_field_boundary = (pll->current_line < 8) ||
                                           (pll->current_line > (expected_lines - 8));
                if (!near_field_boundary) {
                    decoder->fixed_bad_syncs++;
                }
                decoder->stream_jumps++;
            }
            pll->phase -= phase_at_sync;
            pll->line_period = decoder->fixed_line_period;
            pll->freq_adjust = 0.0;
            pll->phase_integral = 0.0;

            // Slow FROZEN-PERIOD DRIFT TRACKING. The always-snap makes each
            // line's phase_error a clean measurement of (true - frozen)
            // period error (the snap removes the origin, the sub-sample
            // edges remove the crossing quantization). A slow EMA of it,
            // fed back into the frozen period at a tiny per-line gain, lets
            // the frozen value track the TRUE line period as the input
            // device's clock drifts (a live capture's crystal/TMDS relock
            // drifts tens to hundreds of ppm over minutes) - WITHOUT the
            // fixed mode's stability intent being lost: the per-line wrap
            // change from the correction is <= 0.0005 samples (invisible),
            // and the correction is clamped to the fixed-period band. This
            // also drains the EQ-train freewheel error (7.5 un-snapped lines
            // per field accumulate (frozen - true) and shift the FIRST
            // picture lines after each train - the drifting top-side
            // horizontal shift, growing as the clock drifts).
            if (good_sync) {
                decoder->fixed_period_ema =
                    decoder->fixed_period_ema * 0.999 + phase_error * 0.001;
                if (fabs(decoder->fixed_period_ema) < 8.0) {
                    double nominal = cvbs_nominal_line_period(decoder);
                    double clamp = cvbs_fixed_period_clamp(decoder);
                    double tracked = decoder->fixed_line_period
                                     + decoder->fixed_period_ema * 0.001;
                    if (tracked > nominal - clamp && tracked < nominal + clamp) {
                        decoder->fixed_line_period = tracked;
                        pll->line_period = decoder->fixed_line_period;
                    }
                }
            }

            if (decoder->fixed_bad_syncs >= PLL_FIXED_UNLOCK_COUNT) {
                cvbs_ntsc_break_sequence(decoder);
                cvbs_reset_fixed_sync_lock(decoder);
                pll->locked = false;
                pll->good_sync_count = 0;
                pll->bad_sync_count = 0;
                pll->phase_integral = 0.0;
                pll->freq_adjust = 0.0;
                decoder->sync_errors++;
            }
        } else if (!fixed_locked) {
            // Acquisition phase for fixed mode: mirror the AUTO path
            // exactly (per-line snap once locked so the windows carry no
            // residual jitter, integral converging the period - and ALWAYS
            // snapping to width-classified H syncs, see the locked branch:
            // a huge phase error on a width-valid H is a stream jump, not
            // noise) and FREEZE only after the integral has CONVERGED:
            // ~1000 good syncs since lock leaves <0.01 samples of residual.
            // The freeze at the FIRST lock (10 syncs) latched a ~1.3-sample
            // residual (measured on the real EBU capture): every wrap - and
            // so every porch/burst/active window - then ran the same ~1.3
            // samples late, the porch mean caught sync residue, the
            // committed black ran ~2 IRE high, the sync threshold landed
            // ~300 counts shallow, and the resulting false fragments rejected
            // every second VBI train for cadence. A converged freeze has
            // none of that, and the frozen value stays as stable as the
            // first-lock freeze ever was.
            if (pll->locked) {
                pll->phase -= phase_at_sync;
                if (good_sync) {
                    pll->phase_integral += phase_error * tuning.integral_gain;
                    if (pll->phase_integral > 50) pll->phase_integral = 50;
                    if (pll->phase_integral < -50) pll->phase_integral = -50;
                    pll->freq_adjust = pll->phase_integral;
                }
                if (pll->lines_since_lock >= 1000) {
                    double nominal = cvbs_nominal_line_period(decoder);
                    double fixed_period = pll->line_period + pll->freq_adjust;
                    double clamp = cvbs_fixed_period_clamp(decoder);
                    double min_period = nominal - clamp;
                    double max_period = nominal + clamp;
                    if (fixed_period < min_period) fixed_period = min_period;
                    if (fixed_period > max_period) fixed_period = max_period;
                    decoder->fixed_line_period = fixed_period;
                    decoder->fixed_sync_locked = true;
                    decoder->fixed_bad_syncs = 0;
                    decoder->fixed_sync_threshold = decoder->adaptive.threshold;
                    if (decoder->fixed_sync_threshold == 0) {
                        decoder->fixed_sync_threshold = decoder->levels.sync_threshold;
                    }
                    pll->line_period = fixed_period;
                    pll->freq_adjust = 0.0;
                    pll->phase_integral = 0.0;
                }
            } else {
                pll->phase -= phase_error * tuning.phase_gain;
                pll->phase_integral += phase_error * tuning.integral_gain;
                if (pll->phase_integral > 50) pll->phase_integral = 50;
                if (pll->phase_integral < -50) pll->phase_integral = -50;
                pll->freq_adjust = pll->phase_integral;
            }
        } else {
            // fixed_locked but not re-locked yet (transitional): hold the
            // frozen period and KEEP SNAPPING to every width-classified H.
            // The old hold-without-snap deadlocked after a stream jump: the
            // phase stayed off, every sync stayed bad, and the re-lock (10
            // consecutive good syncs) could never happen - measured: stuck
            // at a constant -504-sample error for hundreds of lines. With
            // the snap, the phase re-anchors immediately and the re-lock
            // follows within ~10 lines. The drift-tracking EMA keeps
            // running (the phase_error stays a clean period measurement).
            pll->phase -= phase_at_sync;
            pll->line_period = decoder->fixed_line_period;
            pll->freq_adjust = 0.0;
            if (good_sync) {
                decoder->fixed_period_ema =
                    decoder->fixed_period_ema * 0.999 + phase_error * 0.001;
            }
        }
    } else {
        // AUTO mode: while ACQUIRING, adapt phase and frequency gently. Once
        // LOCKED, snap the phase to the measured sync start (the RF decoder's
        // per-line measured-H anchor) so the profile's burst/active sample
        // windows carry no per-line residual jitter (the legacy gentle-gain
        // approach smeared the windows by up to lock_threshold samples and
        // turned the burst-locked colour decode into noise).
        // ALWAYS snap to width-classified H syncs (see the fixed-locked
        // branch: a huge phase error on a width-valid H is a stream jump,
        // not noise - the old wild-sync guard deadlocked after one).
        if (pll->locked) {
            // Snap so the NEXT line wrap lands exactly on the next sync
            // START (phase - phase_at_sync = the pulse width; the wrap then
            // fires period-width after the rising edge = the next sync
            // start) - the RF decoder's per-line measured-H anchor. Keep
            // the frequency tracking alive: the next line's phase_error
            // measures the per-line drift, so the integral still converges
            // the period for off-nominal capture rates.
            pll->phase -= phase_at_sync;
            if (good_sync) {
                pll->phase_integral += phase_error * tuning.integral_gain;
                if (pll->phase_integral > 50) pll->phase_integral = 50;
                if (pll->phase_integral < -50) pll->phase_integral = -50;
                pll->freq_adjust = pll->phase_integral;
            } else if (fabs(phase_error) > line_period * 0.30) {
                decoder->stream_jumps++;
            }
        } else {
            pll->phase -= phase_error * tuning.phase_gain;
            pll->phase_integral += phase_error * tuning.integral_gain;
            if (pll->phase_integral > 50) pll->phase_integral = 50;
            if (pll->phase_integral < -50) pll->phase_integral = -50;
            pll->freq_adjust = pll->phase_integral;
        }
    }

    // Store for derivative term (not currently used)
    pll->phase_error = phase_error;

    // Rate refinement from the PLL's sub-sample period estimate (skipped
    // entirely when the declared rate is TRUSTED - the panel plugin's exact
    // resampler output; see cvbs_measure_hh_spacing). The
    // measured_rate bootstrap median is edge-quantized: real-capture jitter
    // biased it 39.98 MHz against a true 40.000 on the EBU PAL capture, and
    // a 0.05% rate error sweeps the line-local carrier ~0.02 deg/sample,
    // rotating the late-active hues by up to ~10 deg - measured A/B: the red
    // bar at 104.8 deg with the exact rate vs 95.8 deg at the median rate).
    // AUTO mode: the phase integral converges line_period+freq_adjust onto
    // the TRUE spacing. FIXED lock: the frozen period's per-line residual
    // appears directly as each good sync's phase_error, so a slow EMA of it
    // recovers the same sub-sample truth. Committed only after a sustained
    // lock (the estimate needs ~1000 lines to settle) and bounded to +-10%
    // of the running rate (a real stream change re-bootstraps through the
    // median path's reject escape instead, never through this refinement).
    // lines_since_lock always counts (the FIXED-mode freeze gate depends
    // on it); the rate commit itself is skipped under a TRUSTED declared
    // rate. (The frozen-period DRIFT-tracking EMA now lives in the FIXED
    // branches above - it must run under a trusted rate too, since a
    // trusted rate does not make a drifting input clock exact.)
    if (pll->locked && good_sync) {
        if (pll->lines_since_lock < 1000000) pll->lines_since_lock++;
        if (pll->lines_since_lock > 1000 && !decoder->rate_trusted) {
            double effective;
            if (fixed_mode && decoder->fixed_sync_locked) {
                effective = decoder->fixed_line_period;
            } else {
                effective = pll->line_period + pll->freq_adjust;
            }
            if (effective > 100.0) {
                double refined = effective * 1000000.0
                                 / cvbs_profile(decoder)->line_us;
                double cur = cvbs_rate(decoder);
                if (refined > 1000000.0 && refined < 250000000.0 &&
                    fabs(refined - cur) < 0.10 * cur) {
                    decoder->measured_rate_hz = (uint32_t)(refined + 0.5);
                    decoder->measured_rate_valid = true;
                }
            }
        }
    } else if (!pll->locked) {
        pll->lines_since_lock = 0;
        decoder->fixed_period_ema = 0.0;
    }

    decoder->debug.hsyncs_last_field++;
}

// Decode current line from line buffer to field buffer
static void decode_current_line(cvbs_decoder_t *decoder) {
    if (!decoder || !decoder->line_buffer) return;

    cvbs_pll_state_t *pll = &decoder->pll;
    int line_num = pll->current_line;
    int frame_width = decoder->frame_width;

    int max_field_lines = decoder->field_height;
    if (frame_width < 1 || frame_width > CVBS_MAX_WIDTH) return;
    if (max_field_lines < 1) return;

    // Decode all lines into the field buffer (Full and Active share the same decode path).
    if (line_num >= 0 && line_num < max_field_lines) {
        int field_line = line_num;

        // Write to the appropriate field buffer (not directly to frame)
        int field_idx = decoder->state.current_field ? 1 : 0;
        uint8_t *field_buf = decoder->field_buffer[field_idx];

        if (field_buf && field_line >= 0 && field_line < max_field_lines) {
            // RGB24 rows (3 bytes per pixel) since the colour decode.
            uint8_t *row_ptr = field_buf + ((size_t)field_line * (size_t)frame_width * 3u);

            // Use samples from line buffer
            int samples_available = decoder->line_buffer_count;
            if (samples_available > 100) {  // Need minimum samples
                decode_line_to_pixels(decoder,
                                      decoder->line_buffer, samples_available,
                                      &decoder->levels, row_ptr, frame_width);
                if (decoder->field_line_count[field_idx] < field_line + 1) {
                    decoder->field_line_count[field_idx] = field_line + 1;
                }
            }
        }
    }

    // Clear line buffer for next line
    if (decoder->receiver) decoder->receiver->wide_h_end = 0;
    decoder->line_buffer_count = 0;
}

// Resolve sync threshold with safe fallbacks:
// 1) adaptive threshold (preferred, field-tracked)
// 2) legacy levels threshold
// 3) one-shot histogram bootstrap from current buffer (startup only)
static inline int16_t cvbs_get_sync_threshold(cvbs_decoder_t *decoder,
                                              const int16_t *buf, size_t count) {
    if (!decoder) return 0;
    if (decoder->sync_mode == CVBS_SYNC_MODE_FIXED &&
        decoder->fixed_sync_locked &&
        decoder->fixed_sync_threshold != 0) {
        return decoder->fixed_sync_threshold;
    }

    int16_t threshold = decoder->adaptive.threshold;

    // Bootstrap when decoder starts with no committed adaptive levels yet.
    // The bootstrap threshold is ALWAYS the raw min + 25% of the min..max
    // span of the current buffer - NO two-peak picker. The picker's
    // peak-based threshold has been measured landing ABOVE true blanking
    // on real captures (its "tip" peak mispicked onto mid-level content:
    // measured -9134 against a true blank of -10675 on the EBU PAL capture
    // - blanking itself then read LOW and the pulse classification
    // degenerated into tens of thousands of sub-us fragments, rejecting
    // every VBI train), and a threshold above blanking can NEVER recover
    // through the porch path either (the PLL lock that gates the porch
    // accumulation needs working sync classification first) - so the
    // bootstrap must land inside the tip..blank window on ANY content.
    // min+25% does: on a normal signal (tip -40 IRE, white +100 IRE) it
    // sits ~5 IRE below blanking, and even an all-dark or all-bright
    // buffer keeps it between tip and blank. The picker stays available to
    // the field-commit path (with the porch once lock establishes) where
    // its whole-field histogram and the porch cross-check it.
    //
    // The bootstrap must NOT seed the adaptive level trackers: a level
    // guessed from a one-buffer window then EMA-smooths over ~15 fields
    // toward the truth (measured: 75 IRE after 8 fields on bars). Leaving
    // adaptive at zero lets the FIRST REAL field commit initialize directly
    // from a whole-field window (the fast, accurate path). The decode
    // levels get a rough one-shot seed (black at the threshold, white at
    // the raw max) only until that first commit - a display-only transient.
    if (threshold == 0 && buf && count >= 64) {
        // The min..max span comes from a SINGLE-POLE LOWPASSED copy of the
        // buffer (the decoder's ~500kHz sync filter): the FILTERED max is
        // the LUMA peak (the subcarrier is filtered out), so a saturated
        // bar's chroma overshoot can never push the max above the white
        // level and lift min+25% above blanking (measured on the synthetic
        // 100% bars: the raw max rides the yellow bar's +44.7 IRE chroma
        // peak and the raw min+25% lands ABOVE the blanking level - every
        // pulse then fragments and nothing ever locks). The filtered min
        // is the sync tip, the deepest content on any legal signal (ITU
        // 100% bars' chroma dips stop ~7 IRE above the tip).
        // The local filter restarts from buf[0] (a RAW sample): a chunk
        // starting on a chroma peak would carry that peak as the "filtered"
        // max for the first ~3 tau (~36 samples) and lift the threshold
        // above blanking (measured on the synthetic bars: a chunk starting
        // on the cyan bar's raw peak gave mx=12306, threshold=8260 ABOVE the
        // blanking level 8192 - blanking then read LOW and the black bar +
        // porches + sync tip fused into one ~15us blob whose fragments
        // spawned false first-EQ candidates that rejected real trains for
        // cadence). Skip the warm-up region before tracking min/max.
        int32_t lpf = buf[0];
        int16_t mn = 0, mx = 0;
        bool minmax_warm = false;
        for (size_t i = 1; i < count; i++) {
            lpf = (20 * (int32_t)buf[i] + 236 * lpf) >> 8;
            int16_t f = (int16_t)lpf;
            if (i < 64) continue;  // filter warm-up (5.4 tau)
            if (!minmax_warm) {
                mn = mx = f;
                minmax_warm = true;
            } else {
                if (f < mn) mn = f;
                if (f > mx) mx = f;
            }
        }
        int32_t span = minmax_warm ? (int32_t)mx - (int32_t)mn : 0;
        if (span >= 100) {
            threshold = (int16_t)((int32_t)mn + span / 4);
            if (decoder->levels.range < 100) {
                decoder->levels.sig_min = mn;
                decoder->levels.sig_max = mx;
                decoder->levels.range = (int16_t)(span > INT16_MAX ? INT16_MAX : span);
                decoder->levels.sync_threshold = threshold;
                // Levels: Fixed does NOT hold this seed (it did until
                // 2026-12-17: the comment above calls it a display-only
                // transient, and for Fixed it was permanent). Levels already
                // held, from before a signal loss, stay in use.
                decoder->levels.black_level = decoder->fixed_levels_valid ? decoder->fixed_black_level : threshold;
                decoder->levels.white_level = decoder->fixed_levels_valid ? decoder->fixed_white_level : mx;
            }
        }
    }

    // Degenerate-buffer fallback (span < 100): the last good bootstrap.
    if (threshold == 0) {
        threshold = decoder->levels.sync_threshold;
    }

    return threshold;
}

// Leave margin for quantization when tracking a ~62-count sync tip.
enum { CVBS_ADC_MIN_TRAIN_DEPTH = 32 };

// Compare both transitions with the depth of the same pulse so a moving DC
// level does not hide H. A real tip stays low between its sharp edges and
// has returned towards picture level beyond the back porch.
static bool cvbs_adc_h_pulse(const int16_t *edge, int width, int flank, int swing) {
    int before = edge[-flank], after = edge[width + flank];
    int middle = edge[width / 2];
    int porch = before < after ? before : after;
    int depth = porch - middle;
    int fall = before - edge[flank], rise = after - edge[width - flank];
    int recovery = edge[2 * width + width / 2] - middle;
    if (depth < swing || fall < swing || rise < swing || recovery < swing ||
        2 * recovery < depth || 10 * fall < 7 * (before - middle) ||
        10 * rise < 7 * (after - middle)) return false;
    for (int i = flank; i <= width - flank; i++) {
        if (2 * (porch - edge[i]) < depth) return false;
    }
    return true;
}

// Locate the trailing edge across the same width range as the H slicer.
static int cvbs_adc_h_width(const int16_t *edge, int nominal, int narrow, int wide,
                            int flank, int swing) {
    if (edge[-flank] - edge[flank] < swing) return 0;
    if (cvbs_adc_h_pulse(edge, nominal, flank, swing)) return nominal;
    for (int width = narrow; width <= wide; width++) {
        if (edge[width + flank] - edge[width - flank] >= swing &&
            cvbs_adc_h_pulse(edge, width, flank, swing)) return width;
    }
    return 0;
}

// A multiple of H also repeats at H. Compare the waveform at the shorter
// period with its opposite phase. Flat samples alone give no evidence.
static unsigned cvbs_adc_subperiods(const int16_t *samples, double period, int shortest, int length) {
    unsigned mask = 0;
    for (int multiple = 2; multiple * shortest <= period; multiple++) {
        int lag = (int)round(period / multiple);
        int half = (int)round(period / (2 * multiple));
        // Edge differences suppress slow baseline motion between pulse copies.
        int difference = 0, opposite = 0;
        int edge_difference = 0, edge_opposite = 0;
        int span = shortest / 2;
        for (int i = 0; i < length; i += 2) {
            difference += abs(samples[i] - samples[i + lag]);
            opposite += abs(samples[i] - samples[i + half]);
            int slope = samples[i + span] - samples[i];
            edge_difference += abs(slope - (samples[i + lag + span] - samples[i + lag]));
            edge_opposite += abs(slope - (samples[i + half + span] - samples[i + half]));
        }
        if (4 * difference < opposite || 4 * edge_difference < edge_opposite) mask |= 1u << multiple;
    }
    return mask;
}

static bool cvbs_adc_tip_repeats(const int16_t *samples, int count, int tip, int ceiling,
                                 double period, unsigned subperiods) {
    for (int m = 2; subperiods >> m; m++) {
        if (!(subperiods & (1u << m))) continue;
        int lag = (int)round(period / m);
        if ((tip + lag < count && samples[tip + lag] <= ceiling) ||
            (tip >= lag && samples[tip - lag] <= ceiling)) return true;
    }
    return false;
}

// At a free-running boundary the multi-line vote still describes the
// preceding picture. Check the completed line for a pulse before publishing.
// Wrap the small porch window so a tip split by the PLL wrap is visible.
typedef enum { CVBS_NO_EDGE, CVBS_FALLING_EDGE, CVBS_H_PULSE } cvbs_line_evidence_t;

// Independent noise can contain both edges by chance. Corroborate a
// damaged or displaced pulse with structure shared by adjacent lines.
// Positive squared correlation cancels line DC and gain differences.
static double cvbs_terminal_line_correlation(cvbs_raw_h_probe_t *probe, const int16_t *samples,
                                          int n, size_t start_pos, size_t end_pos, bool final_line) {
    const int bins = (int)(sizeof(probe->previous_line_means) / sizeof(probe->previous_line_means[0]));
    if (n < bins || (final_line && start_pos != probe->previous_line_end)) return 0;
    if (!final_line) probe->previous_line_end = end_pos;
    double x = 0, y = 0, xx = 0, yy = 0, xy = 0;
    int start = 0;
    for (int k = 0; k < bins; k++) {
        int end = (k + 1) * n / bins, sum = 0;
        for (int j = start; j < end; j++) sum += samples[j];
        int value = sum / (end - start);
        start = end;
        if (!final_line) {
            probe->previous_line_means[k] = (int16_t)value;
            continue;
        }
        double a = probe->previous_line_means[k], b = value;
        x += a; y += b;
        xx += a * a; yy += b * b; xy += a * b;
    }
    double covariance = bins * xy - x * y;
    double variance = (bins * xx - x * x) * (bins * yy - y * y);
    return covariance > 0 && variance > 0 ? covariance * covariance / variance : 0;
}

// A degraded pulse may lack a sharp trailing edge. Both porches must
// still stand above the tip across the width measured in the H train.
static int cvbs_terminal_tip_contrast(const int16_t *samples, int n, int i, int width, int flank) {
    int tip_sum = 0;
    for (int j = flank; j <= width - flank; j++) tip_sum += samples[i + j];
    int before = 0, after = 0;
    for (int j = 0; j < 2 * flank; j++) {
        before += samples[(n + i - flank - j) % n];
        after += samples[i + width + flank + j];
    }
    int porch_sum = before < after ? before : after;
    return porch_sum / (2 * flank) - tip_sum / (width - 2 * flank + 1);
}

// Check the learned H width against the current line even when adjacent
// pictures differ. A sync tip sits below both porches and the active video.
// Average over half a tip so that an isolated noise excursion does not count.
static bool cvbs_terminal_tip_isolated(const int16_t *samples, int n, int i, int width,
                                       int flank, int minimum_depth, int train_depth) {
    int contrast = cvbs_terminal_tip_contrast(samples, n, i, width, flank);
    if (contrast < minimum_depth) return false;
    int span = width / 2;
    int tip = 0, other = 0;
    for (int j = 0; j < span; j++) {
        tip += samples[i + width / 4 + j];
        other += samples[(i + width + flank + j) % n];
    }
    int ceiling = tip + span * contrast / 4;
    // A sync tip separates from the blanking level even in a black picture.
    // Require most of the line to clear half the learned pulse depth.
    int above_tip = 0, blank = tip + span * (train_depth / 2);
    for (int j = width + flank; j <= n - flank - span; j++) {
        if (other <= ceiling) return false;
        if (other >= blank) above_tip++;
        other += samples[(i + j + span) % n] - samples[(i + j) % n];
    }
    return above_tip >= n / 2;
}

// Even a detailed picture has a quiet interval in its horizontal blanking.
// Flag lines where even the quietest pulse-width interval varies by more
// than 1/64 of the full line swing per sample.
static bool cvbs_terminal_line_is_rough(const int16_t *samples, int count, int span) {
    int low = samples[0], high = low, variation = 0, quietest = INT_MAX;
    // The caller mirrors the prefix after the line so a quiet sync tip
    // split at the PLL wrap contributes the same window as any other tip.
    for (int i = 1; i < count + span; i++) {
        if (samples[i] < low) low = samples[i];
        if (samples[i] > high) high = samples[i];
        variation += abs(samples[i] - samples[i - 1]);
        if (i > span) variation -= abs(samples[i - span] - samples[i - span - 1]);
        if (i >= span && variation < quietest) {
            if (!variation) return false;
            quietest = variation;
        }
    }
    return 64 * quietest > span * (high - low);
}

static cvbs_line_evidence_t cvbs_raw_last_line_h(cvbs_decoder_t *decoder, int count,
                                                const cvbs_baseband_profile_t *profile, bool final_line) {
    double rate = cvbs_rate(decoder);
    unsigned stride = (unsigned)ceil(rate / 4e6);
    double us = rate / (stride * 1e6);
    // A PLL phase snap can leave only active video in line_buffer. Inspect
    // the last physical line (including its H) when the raw history spans it.
    int line_samples = (int)lround(profile->line_us * rate / 1e6);
    bool use_history = abs(count - line_samples) > (int)stride && line_samples <= CVBS_H_RING &&
                       decoder->global_sample_pos >= (size_t)line_samples;
    if (use_history) count = line_samples;
    size_t start = decoder->global_sample_pos - (size_t)count;
    int n = (int)ceil((double)count / stride);
    int flank = (int)fmax(1, round(0.6 * us));
    int narrow = (int)round(3.5 * us), wide = (int)round(8.0 * us);
    int nominal = (int)round(profile->h_pulse_us * us);
    int suffix = 2 * wide + wide / 2 + 1;
    int16_t line[512];
    if (n <= suffix || flank + n + suffix > (int)(sizeof(line) / sizeof(*line))) return CVBS_NO_EDGE;
    int16_t *samples = line + flank;
    for (int i = 0; i < n; i++) {
        unsigned offset = i * stride;
        samples[i] = use_history ? decoder->vsync.h_ring[(start + offset) & (CVBS_H_RING - 1)] :
                                   decoder->line_buffer[offset];
    }
    memcpy(line, samples + n - flank, flank * sizeof(*line));
    memcpy(samples + n, samples, suffix * sizeof(*line));
    cvbs_raw_h_probe_t *probe = &decoder->vsync.raw_h_probe;
    double correlation = cvbs_terminal_line_correlation(probe, samples, n, start,
                                                        decoder->global_sample_pos, final_line);
    bool corroborated = correlation > 0.25 * 0.25;
    // Noisy video can still retain the previous line's picture and sync.
    bool same_picture = correlation >= 0.75 * 0.75;
    bool rough = final_line && !same_picture && cvbs_terminal_line_is_rough(samples, n, narrow);
    // Estimate the sample-to-sample noise floor before accepting an edge.
    int variation = 0;
    for (int i = 1; i < n; i++) variation += abs(samples[i] - samples[i - 1]);
    int edge_noise = 4 * variation / (n - 1);
    // A dropout can leave only band-limited noise, with a much smaller
    // amplitude than the train that is still authorizing free-run.
    int floor = 64;
    bool anchored = probe->last_depth && decoder->global_sample_pos - probe->last_depth_pos < 0.002 * rate;
    if (anchored)
        floor = (int)fmax(floor, probe->last_depth / 8);
    double period = profile->line_us * us;
    int length = n - (int)ceil(period / 2) - (narrow + flank) / 2;
    unsigned subperiods = UINT_MAX;
    cvbs_line_evidence_t evidence = CVBS_NO_EDGE;
    for (int i = 0; i < n; i++) {
        int fall = samples[i - flank] - samples[i + flank];
        if (fall < CVBS_ADC_MIN_TRAIN_DEPTH) continue;
        size_t pos = start + i * stride;
        bool in_phase = anchored &&
            fabs(remainder((double)(pos - probe->last_edge), period * stride)) <= 1.25 * us * stride;
        if (!in_phase && (rough || fall < floor)) continue;
        // Detailed active video can dominate whole-line variation. For a
        // complete pulse, measure noise inside its tip instead.
        int tip_variation = 0;
        for (int j = flank + 1; j <= narrow - flank; j++)
            tip_variation += abs(samples[i + j] - samples[i + j - 1]);
        int tip_noise = 4 * tip_variation / (narrow - 2 * flank);
        int width = cvbs_adc_h_width(samples + i, nominal, narrow, wide, flank,
                                     (int)fmax(in_phase ? CVBS_ADC_MIN_TRAIN_DEPTH : floor, tip_noise));
        if (in_phase && final_line && (rough || !width)) {
            int depth = (int)fmax(3 * probe->last_depth / 8, edge_noise / 2);
            int lo = (int)fmax(narrow, probe->tip_width - flank - 1);
            int hi = (int)fmin(wide, probe->tip_width + flank + 1);
            int candidate = lo;
            for (; candidate <= hi; candidate++)
                if (cvbs_terminal_tip_isolated(samples, n, i, candidate, flank, depth, probe->last_depth)) break;
            if (candidate <= hi) width = candidate;
            else if (rough) continue;
        }
        // Admit a gain step immediately only when both edge timing and
        // width agree with the independent train.
        if (fall < floor && (!width || abs(width - probe->tip_width) > flank + 1)) continue;
        if (anchored && final_line && !in_phase && (!corroborated || fall < probe->last_depth / 2)) continue;
        if (!width) {
            if (anchored && !in_phase) continue;
            // In a noisy but coherent picture a single edge sample can be
            // weaker than the variation across the line. Confirm the learned
            // tip against both averaged porches before trusting that edge.
            bool noisy_edge = fall < edge_noise;
            if (noisy_edge && (!in_phase || !same_picture || fall < edge_noise / 2)) continue;
            if (anchored) {
                int contrast = noisy_edge || (final_line && !corroborated) ? probe->last_depth / 2 : floor;
                if (noisy_edge && contrast < edge_noise / 2) contrast = edge_noise / 2;
                if (cvbs_terminal_tip_contrast(samples, n, i, probe->tip_width, flank) < contrast) continue;
            }
        }
        if (subperiods == UINT_MAX)
            subperiods = length > 0 ? cvbs_adc_subperiods(samples, period, narrow + flank, length) : 0;
        // A repeated picture edge need not veto a distinct sync tip.
        int tip = (i + (width ? width : nominal) / 2) % n;
        int ceiling = (samples[i - flank] + samples[tip]) / 2;
        if (cvbs_adc_tip_repeats(samples, n, tip, ceiling, period, subperiods)) continue;
        if (width) return CVBS_H_PULSE;
        if (in_phase || (i >= flank && i + flank < n)) evidence = CVBS_FALLING_EDGE;
    }
    return evidence;
}

// A sync tip is below blanking. If much of the rest of the line is
// already at the candidate tip level, a dark stripe can mimic both edges.
static bool cvbs_adc_tip_below_picture(const int16_t *edge, int width, int flank,
                                       int period, int depth) {
    int ceiling = edge[width / 2] + depth / 3;
    // A smooth baseline can carry the whole picture below the sampled tip.
    // Count low shelves entered by a picture edge, ignoring smooth crossings.
    int dark = 0;
    bool shelf = false;
    for (int i = width + flank; i < period - flank; i++) {
        if (edge[i] > ceiling) shelf = false;
        else {
            if (edge[i - 2 * flank] - edge[i] > depth / 2) shelf = true;
            if (shelf) dark++;
        }
    }
    return dark * 8 < period - width;
}

// Require the same pulse phase on three of five lines, then exclude clocks
// whose fundamental period is shorter than H. Return its tip depth in ADC
// counts, or zero when the window contains no credible horizontal train.
static int cvbs_adc_h_train(const int16_t *s, int count, double period, double us,
                             const cvbs_baseband_profile_t *profile, bool *picture,
                            int *edge_offset, int *tip_width) {
    int low = s[0], high = s[0];
    for (int i = 1; i < count; i++) {
        if (s[i] < low) low = s[i];
        if (s[i] > high) high = s[i];
    }
    if (high - low < CVBS_ADC_MIN_TRAIN_DEPTH) return 0;
    int swing = (high - low) / 8;
    if (swing < CVBS_ADC_MIN_TRAIN_DEPTH) swing = CVBS_ADC_MIN_TRAIN_DEPTH;
    int flank = (int)fmax(1, round(0.6 * us));
    int nominal = (int)round(profile->h_pulse_us * us);
    int narrow = (int)round(3.5 * us), wide = (int)round(8.0 * us);
    int offsets[5];
    for (int i = 0; i < 5; i++) offsets[i] = (int)round(i * period);
    unsigned subperiods = UINT_MAX;
    int phases = (int)ceil(period);
    for (int phase = 0; phase < phases; phase++) {
        int hits = 0, matched_width = 0;
        const int16_t *matched = NULL;
        for (int i = 0; i < 5; i++) {
            const int16_t *edge = s + flank + phase + offsets[i];
            int width = cvbs_adc_h_width(edge, nominal, narrow, wide, flank, swing);
            if (width) {
                // The middle match has room on both sides for the lag check.
                if (hits == 1) {
                    matched = edge;
                    matched_width = width;
                }
                if (++hits == 3) break;
            }
            if (hits + 4 - i < 3) break;
        }
        if (hits < 3) continue;
        int porch = matched[-flank] < matched[matched_width + flank] ? matched[-flank] : matched[matched_width + flank];
        const int16_t *tip = matched + matched_width / 2;
        if (!cvbs_adc_tip_below_picture(matched, matched_width, flank, phases, porch - *tip)) {
            *picture = true;
            continue;
        }
        if (subperiods == UINT_MAX)
            subperiods = cvbs_adc_subperiods(s, period, narrow + flank, (int)round(2 * period));

        // Bright repeating bars can dominate the shorter-period comparison.
        // Require that the candidate tip itself repeats.
        int ceiling = (*tip + porch) / 2;
        if (!cvbs_adc_tip_repeats(s, count, (int)(tip - s), ceiling, period, subperiods)) {
            *edge_offset = (int)(matched - s);
            *tip_width = matched_width;
            return porch - *tip;
        }
    }
    return 0;
}

// Copy short windows from the lines already buffered for display. Preserve
// absolute sample spacing even when the PLL snaps between two line wraps.
static void cvbs_probe_adc_h(cvbs_decoder_t *decoder, size_t now, int count,
                             const cvbs_baseband_profile_t *profile) {
    cvbs_raw_h_probe_t *probe = &decoder->vsync.raw_h_probe;
    if (count <= 0) return;
    double rate = cvbs_rate(decoder);
    double window_interval = 8 * profile->line_us * rate / 1e6;
    if (probe->last_end != now - (size_t)count || count == CVBS_LINE_BUFFER_SIZE) {
        probe->count = 0;
        probe->skip = 0;
    }
    probe->last_end = now;
    if (count == CVBS_LINE_BUFFER_SIZE) return;
    unsigned stride = (unsigned)ceil(rate / 4e6);
    double us = rate / (1e6 * stride);
    double period = profile->line_us * us;
    int target = (int)ceil(5.5 * period);

    unsigned pos = probe->skip;
    while (pos < (unsigned)count) {
        probe->samples[probe->count++] = decoder->line_buffer[pos];
        pos += stride;
        if (probe->count < target) continue;
        // Age by physical time if intervening clean sliced lines skipped the probe.
        size_t elapsed = now - probe->last_window;
        unsigned slots = (unsigned)fmin(16, fmax(1, round(elapsed / window_interval)));
        probe->matched_windows = (uint16_t)((unsigned)probe->matched_windows << slots);
        probe->noisy_windows = (uint16_t)((unsigned)probe->noisy_windows << slots);
        probe->last_window = now;
        bool picture = false;
        int edge_offset, tip_width;
        int depth = cvbs_adc_h_train(probe->samples, target, period, us, profile, &picture, &edge_offset, &tip_width);
        bool rough_window = !depth && cvbs_terminal_line_is_rough(probe->samples, (int)round(period), (int)round(3.5 * us));
        // An established train may be visible through picture noise even
        // when individual ADC samples obscure one side of the pulse. A
        // symmetric filter preserves the edge position of the tracked train.
        if (!depth && !picture && probe->last_depth && now - probe->last_depth_pos < 0.002 * rate) {
            int previous = probe->samples[0];
            for (int j = 1; j + 1 < target; j++) {
                int sample = probe->samples[j];
                probe->samples[j] = (int16_t)((previous + 2 * sample + probe->samples[j + 1]) / 4);
                previous = sample;
            }
            bool filtered_picture = false;
            depth = cvbs_adc_h_train(probe->samples, target, period, us, profile,
                                     &filtered_picture, &edge_offset, &tip_width);
            if (depth) {
                size_t edge = now - (size_t)count + pos - (target - edge_offset) * stride;
                if (fabs(remainder((double)(edge - probe->last_edge), period * stride)) > 1.25 * us * stride)
                    depth = 0;
            }
        }
        if (depth > 0) {
            // pos is one stride beyond the last ADC sample copied.
            probe->last_edge = now - (size_t)count + pos - (target - edge_offset) * stride;
            probe->tip_width = tip_width;
            probe->last_depth = depth;
            probe->last_depth_pos = now;
            probe->picture_windows = 0;
            // The slicer already covers clean cadence. Do not bank ADC
            // credits from it that could outlive a subsequent signal loss.
            if (decoder->vsync.lines_at_h_cadence != UINT32_MAX) {
                probe->matched_windows |= 1u;
                probe->last_match = now;
            }
        } else {
            probe->picture_windows = (uint16_t)(((unsigned)probe->picture_windows << slots) | picture);
            // The rest of this 5.5-line window supplies the lookahead.
            if (rough_window)
                probe->noisy_windows |= 1u;
        }
        probe->count = 0;
        pos += (unsigned)round(2.5 * period * stride);
    }
    probe->skip = pos - (unsigned)count;
}

// For raw rolling preview, require H on at least half of the last 32
// lines (about 2 ms, including VBI). Counting lines avoids mistaking a
// cluster of crossings in one line for sustained horizontal sync.
static bool cvbs_raw_h_present(const cvbs_decoder_t *decoder,
                               const cvbs_baseband_profile_t *profile) {
    // A short burst cannot validate a mostly empty field. Conversely, when
    // competing crossings dominate an unlocked PLL, use the waveform probe.
    int pulses = decoder->debug.hsyncs_last_field;
    if (pulses < profile->field_cadence_lines * 0.25 ||
        (!decoder->pll.locked && pulses > profile->field_cadence_lines * 1.5)) return false;
    return !cvbs_history_has_hits(decoder->vsync.raw_h_probe.picture_windows, 3) &&
           cvbs_history_has_hits(decoder->vsync.lines_with_h, 16) &&
           cvbs_history_has_hits(decoder->vsync.lines_at_h_cadence, 8);
}

static bool cvbs_raw_can_free_run(const cvbs_decoder_t *decoder, const cvbs_baseband_profile_t *profile,
                                  cvbs_line_evidence_t terminal_h) {
    if (terminal_h == CVBS_NO_EDGE) return false;
    if (cvbs_raw_h_present(decoder, profile)) return true;
    // With no sliced cadence, allow one damaged tip when the previous line
    // still had a complete H and the current line has a falling edge.
    return (terminal_h == CVBS_H_PULSE || decoder->vsync.raw_h_probe.previous_line_h) &&
           cvbs_recent_adc_h(decoder, decoder->global_sample_pos);
}

void gui_cvbs_process_buffer(cvbs_decoder_t *decoder,
                              const int16_t *buf, size_t count,
                              uint32_t sample_rate) {
    if (!decoder || !buf || count < 100) return;
    // The display thread passes the LIVE rate; 0/invalid keeps the previous
    // (or the 40 MSPS default). Everything downstream derives from it - and
    // the self-calibrated rate (cvbs_measure_hh_spacing) overrides it once
    // the signal's own sync geometry establishes the truth (the declared
    // value has been measured wrong on live paths: the app-level rate stuck
    // at the 40 MSPS default while the stream is 20 MSPS).
    if (sample_rate > 1000000u && decoder->sample_rate_hz != sample_rate) {
        decoder->sample_rate_hz = sample_rate;
        // A wrong declared scale can NEVER track to the truth through the
        // +-50-sample period integral cap (measured: PAL @ 25 MSPS stuck at
        // period 2560.5 samples/line vs the true 1600). Re-derive the
        // sample-domain state on any rate change; a stable capture only
        // fires this once, and acquisition re-locks within a few lines.
        cvbs_rederive_sample_domain(decoder);
        cvbs_receiver_reset(decoder->receiver, true);
    }
    double rate_hz = cvbs_rate(decoder);
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    if (!decoder->line_buffer) return;

    // Start timing for this buffer processing
    uint64_t start_time = get_time_us();

    // PLL lock changes only when edges are classified. After a prolonged
    // lack of H-sync, discard the stale threshold and reacquire from the
    // incoming samples, which may return at a different DC level.
    cvbs_receiver_t *configured_receiver = cvbs_receiver_supported(decoder) ? decoder->receiver : NULL;
    const double loss_samples = configured_receiver
        ? cvbs_profile(decoder)->field_cadence_lines * cvbs_nominal_line_period(decoder)
        : 0.050 * rate_hz;
    size_t last_h = decoder->vsync.last_h_pos;
    size_t since_h = decoder->global_sample_pos - last_h;
    bool resliced = false;
    if (last_h && configured_receiver && configured_receiver->sync_valid && decoder->pll.locked) {
        double line = cvbs_nominal_line_period(decoder);
        size_t last_try = configured_receiver->last_reslice_try;
        // A normal vertical train fits inside 24 lines. Allow one attempt
        // per line afterwards, and retain the loss timeout if H never returns.
        if (since_h > 24 * line && decoder->global_sample_pos - last_try >= line &&
            (since_h < loss_samples || last_try <= last_h)) {
            configured_receiver->last_reslice_try = decoder->global_sample_pos;
            resliced = cvbs_reslice_horizontal(decoder, configured_receiver, rate_hz);
        }
    }
    // Following a rejected noise field, restart the slicer and its PLL
    // together once the ADC sees a train at the returning signal level.
    bool train_returned = decoder->vsync.raw_h_probe.reslice_on_train &&
                          since_h >= 0.002 * rate_hz &&
                          cvbs_recent_adc_h(decoder, decoder->global_sample_pos);
    if (train_returned || (!resliced && last_h && since_h >= loss_samples) ||
        (decoder->vsync.raw_h_probe.reacquiring_slice &&
         !cvbs_recent_adc_h(decoder, decoder->global_sample_pos))) {
        cvbs_reset_stream(decoder, CVBS_RESET_SYNC_LOSS);
        if (configured_receiver && decoder->state.frames_decoded > 0) {
            decoder->hold_frame_for_relock = true;
        }
        rate_hz = cvbs_rate(decoder);
    }

    if (configured_receiver) cvbs_receiver_adopt_scout(decoder, configured_receiver, rate_hz);
    cvbs_receiver_t *receiver = configured_receiver && configured_receiver->sync_valid
        ? configured_receiver : NULL;
    double inverse = 0;
    if (receiver) {
        double corner = receiver->sync_corner;
        if (receiver->sync_fitted_corner > 0) {
            // The scout verifies separator pulse widths while the fit
            // measures raw droop. Retain some of the scout's margin so a
            // high fit cannot merge consecutive broad pulses.
            corner += 0.75 * (receiver->sync_fitted_corner - corner);
        }
        // Keep the slice level continuous as the field-calibrated corner
        // replaces the startup estimate. The next porch updates the level.
        double shift = 2 * M_PI * (corner - receiver->applied_corner) * receiver->sync_integral;
        receiver->sync_threshold += shift;
        receiver->last_sync_sample += shift;
        receiver->line_tip += shift;
        receiver->applied_corner = corner;
        inverse = 2 * M_PI * corner;
    }
    const double seconds_per_sample = 1.0 / rate_hz;
    const double leak = 2 * M_PI * 80 * seconds_per_sample;
    // A causal single pole needs a tighter corner than the scout's
    // downsampled separator to suppress active-video transitions.
    const double sync_alpha = receiver ? 1.0 - exp(-2 * M_PI * 300000 * seconds_per_sample) : 0;

    // Cache frequently accessed values in local variables
    const int16_t base_threshold = cvbs_get_sync_threshold(decoder, buf, count);
    cvbs_pll_state_t *pll = &decoder->pll;
    int16_t *line_buffer = decoder->line_buffer;
    int line_buffer_count = decoder->line_buffer_count;
    size_t global_sample_pos = decoder->global_sample_pos;
    bool last_filtered_above = decoder->last_filtered_above;

    // Per-line DC restoration (back-porch clamp). The slicing threshold is
    // the committed tip/blank midpoint PLUS the latest line's measured DC
    // offset, so a baseline sag (AC-coupled source after the vertical broad
    // pulses) moves the threshold with the signal instead of leaving the
    // blanking below it. Measured mid-line from the raw line buffer the
    // moment the back porch is complete (dc_p1 samples into the line), so
    // the NEXT sync edge already slices at the corrected level and this
    // line's own luma black (decode_line_to_pixels) uses its own porch.
    // Windows relative to the line origin (the filtered falling-edge
    // crossing, CVBS_SYNC_EDGE_DELAY_SAMPLES after the true sync start):
    // tip interior 1.0..3.5 us into the 4.7 us pulse, porch = burst end +2
    // .. active start -2 (the field-commit porch window).
    const int dc_t0 = cvbs_us_to_samples(decoder, 1.0) - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    const int dc_t1 = cvbs_us_to_samples(decoder, 3.5) - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    const int dc_p0 = cvbs_us_to_samples(decoder, profile->burst_end_us) + 2
                      - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    const int dc_p1 = cvbs_us_to_samples(decoder, profile->active_start_us) - 2
                      - CVBS_SYNC_EDGE_DELAY_SAMPLES;
    const bool dc_windows_ok = dc_t0 >= 0 && dc_t1 > dc_t0 + 4 &&
                               dc_p0 > dc_t1 && dc_p1 > dc_p0 + 8 &&
                               dc_p1 < CVBS_LINE_BUFFER_SIZE;
    int16_t threshold = base_threshold;
    if (pll->locked && decoder->dc_offset_valid) {
        threshold = (int16_t)(base_threshold + lrint(decoder->dc_offset));
    }

    // Pre-calculate effective period (only changes on H-sync/state transitions)
    double effective_period = cvbs_effective_line_period(decoder);

    // Field-overflow cap: the current parity's line count plus VBI headroom
    // (a safety net - the verified VBI model normally re-anchors the field
    // long before this fires).
    int max_lines = profile->field_lines[decoder->state.current_field ? 1 : 0] + 24;

    // Cached VBI pulse state (same write-back pattern as the other locals).
    cvbs_vsync_state_t *vs = &decoder->vsync;
    // Field-period detector leak: 1% of the span per 64 us line.
    const double fp_leak = 0.01 / (64e-6 * rate_hz);

    // Process each sample
    for (size_t i = 0; i < count; i++) {
        int16_t sample = buf[i];
        if (configured_receiver) configured_receiver->raw_vblank[global_sample_pos & (CVBS_VBLANK_SAMPLES - 1)] = sample;
        vs->h_ring[global_sample_pos & (CVBS_H_RING - 1)] = sample;

        // Apply lowpass filter for cleaner sync detection (fixed-point).
        // prev_filtered is the filter's PREVIOUS output, read from the Q8
        // state before this sample's update - it feeds the sub-sample edge
        // interpolation below.
        int16_t prev_filtered = (int16_t)(decoder->lpf_state >> LPF_SHIFT);
        int16_t filtered = apply_lowpass(decoder, sample);
        cvbs_field_detect(vs, (double)filtered, global_sample_pos, rate_hz, fp_leak);

        // Accumulate samples for histogram-based level detection (raw
        // domain - the peak picker's historical domain: sync tip + max).
        // Blank/black/threshold come from the per-line porch measurement
        // and the white from the filtered luma max (see commit_adaptive_
        // levels): the raw histogram's second-lowest peak runs below true
        // blank on saturated chroma, and the filtered histogram's edge-ramp
        // clusters mask the blank plateau from the picker.
        accumulate_level_sample(decoder, sample);

        // Track the per-field FILTERED (luma-domain) maximum: the ~500kHz
        // sync lowpass removes the chroma, so this is the true luma peak
        // (the white-bar plateau), not the raw max's chroma/noise overshoot.
        if (!decoder->adaptive.luma_max_valid ||
            filtered > decoder->adaptive.luma_max) {
            decoder->adaptive.luma_max = filtered;
            decoder->adaptive.luma_max_valid = true;
        }

        // Store UNFILTERED sample in line buffer (for video decoding)
        if (line_buffer_count < CVBS_LINE_BUFFER_SIZE) {
            line_buffer[line_buffer_count++] = sample;
        }

        // Back porch complete for this line: measure the line's DC (porch)
        // and sync tip from the raw samples and re-slice from here on. Gated
        // on PLL lock (an unlocked wrap lands anywhere) and on a plausible
        // tip-to-porch swing (a VBI broad-pulse line puts the porch window
        // on the tip: swing ~0 -> keep the previous offset).
        if (line_buffer_count == dc_p1 && dc_windows_ok && pll->locked &&
            decoder->adaptive.porch_valid) {
            int64_t ps = 0, ts = 0;
            for (int k = dc_p0; k < dc_p1; k++) ps += line_buffer[k];
            for (int k = dc_t0; k < dc_t1; k++) ts += line_buffer[k];
            double porch = (double)ps / (double)(dc_p1 - dc_p0);
            double tip = (double)ts / (double)(dc_t1 - dc_t0);
            // Nominal tip-to-blank swing from the committed levels (int32:
            // levels.range is an int16 that saturates in the 16x s16 domain).
            double swing_nom = (double)decoder->adaptive.porch_level
                               - (double)decoder->levels.sig_min;
            double range32 = (double)((int32_t)decoder->levels.white_level
                                      - (int32_t)decoder->levels.sig_min);
            if (swing_nom < 0.1 * range32) swing_nom = 0.4 * range32;
            double swing = porch - tip;
            double offset = porch - (double)decoder->adaptive.porch_level;
            // Accept a line whose tip window holds a real sync pulse: a full
            // H sync reads ~1.0x the nominal swing, a post-EQ line ~0.45-0.55x
            // (the 2.35 us EQ pulse half-fills the 1.0-3.5 us window), a
            // broad-pulse line ~0 (porch window on the tip) and a misaligned
            // window on picture content well above 1.6x. The offset bound is
            // a full tip-to-blank swing (~40 IRE) of baseline wander.
            bool accept = swing > 0.35 * swing_nom && swing < 1.6 * swing_nom &&
                          fabs(offset) < 1.0 * swing_nom;
            if (accept) {
                decoder->dc_offset = offset;
                decoder->dc_offset_valid = true;
                threshold = (int16_t)(base_threshold + lrint(offset));
            }
#if CVBS_LIVE_DIAG
            if (pll->current_line < 64) {
                if (pll->current_line == 0 || g_diag_dc_count >= 64 ||
                    (g_diag_dc_count > 0 &&
                     g_diag_dc[g_diag_dc_count - 1].line > pll->current_line)) {
                    g_diag_dc_count = 0;
                }
                if (g_diag_dc_count < 64) {
                    g_diag_dc[g_diag_dc_count++] = (cvbs_diag_dc_t){
                        pll->current_line, porch, tip, swing, offset, accept ? 1 : 0,
                        (int)threshold };
                }
            }
#endif
        }

        // The recovered separator is independent of the raw video levels.
        // A small leak bounds the integral on a continuous stream.
        double sync_sample = filtered, previous_sync = prev_filtered;
        double slice = threshold;
        if (receiver) {
            previous_sync = receiver->last_sync_sample;
            receiver->sync_lowpass += sync_alpha * (sample - receiver->sync_lowpass);
            receiver->sync_integral += (receiver->sync_lowpass - receiver->sync_center) *
                seconds_per_sample - leak * receiver->sync_integral;
            sync_sample = receiver->sync_lowpass + inverse * receiver->sync_integral;
            receiver->last_sync_sample = sync_sample;
            if (pll->locked && dc_windows_ok) {
                if (line_buffer_count == dc_t1) receiver->line_tip = sync_sample;
                if (line_buffer_count == dc_p1) {
                    double span = sync_sample - receiver->line_tip;
                    if (span > 0.60 * receiver->sync_span && span < 1.5 * receiver->sync_span) {
                        double midpoint = (sync_sample + receiver->line_tip) * 0.5;
                        size_t elapsed = global_sample_pos - receiver->sync_porch_pos;
                        receiver->sync_slice_step = 0;
                        // ADC offset becomes a ramp in the inverse filter. A
                        // midpoint held from the back porch can miss the next
                        // H pulse entirely. Follow a measured line-to-line
                        // shift for at most one line, only in active video.
                        if (fabs(midpoint - receiver->sync_threshold) > 0.12 * receiver->sync_span &&
                            elapsed > 0.9 * effective_period && elapsed < 1.1 * effective_period &&
                            cvbs_picture_line(profile, pll->current_line)) {
                            receiver->sync_slice_step = (midpoint - receiver->sync_threshold) / elapsed;
                        }
                        receiver->sync_threshold = midpoint;
                        receiver->sync_porch_pos = global_sample_pos;
                    }
                }
            }
            slice = receiver->sync_threshold;
            if (receiver->sync_slice_step != 0) {
                double elapsed = (double)(global_sample_pos - receiver->sync_porch_pos);
                slice += receiver->sync_slice_step * fmin(elapsed, effective_period);
            }
        }

        // Advance PLL phase
        pll->phase += 1.0;
        pll->samples_in_line++;
        pll->total_samples++;
        global_sample_pos++;

        // Check for edge transitions (pulse classifier + PLL)
        bool is_above = (sync_sample > slice);
        bool falling_edge = last_filtered_above && !is_above;
        bool rising_edge = !last_filtered_above && is_above;

        // Falling edge: a low pulse begins. Record its start; the H-sync
        // phase anchor references the sync START (the profile's windows are
        // measured from it), reconstructed at the rising edge as the current
        // phase minus the pulse width (the PLL advances exactly one phase
        // count per sample and is only corrected at pulse ends).
        if (falling_edge) {
            vs->in_pulse = true;
            vs->pulse_start = global_sample_pos;
            // Sub-sample pulse start: linear interpolation of the threshold
            // crossing between the previous and current filtered samples.
            // The integer crossing quantizes +-0.5 samples per pulse, and
            // every sync edge feeds the PLL snap - the quantization bias
            // measurably corrupted the panel-rate decode chain (the frozen
            // period latched ~+0.5 samples, the refined rate ran ~0.04% off
            // and the carrier reference slipped against the real signal,
            // scrambling the hues; the 40 MSPS direct path hid it because a
            // half sample there is only ~20 degrees of carrier phase).
            double frac = (previous_sync > sync_sample)
                ? (previous_sync - slice) / (previous_sync - sync_sample)
                : 0.0;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            vs->pulse_start_sub = (double)global_sample_pos - 1.0 + frac;
        }

        // Rising edge: a low pulse ends - classify it by WIDTH IN
        // MICROSECONDS and feed the ported VBI model. The legacy logic
        // (fixed-sample windows + interval half-line counting + a >=15
        // half-lines parity guess) only worked at 40 MSPS and mis-framed
        // whenever the EQ train was noisy; the pulse-width classification,
        // first-EQ parity and cadence validation below are the RF decoder's
        // verified model.
        if (rising_edge && vs->in_pulse) {
            vs->in_pulse = false;
            // Sub-sample pulse end (same interpolation as the start): the
            // width and the PLL snap both carry sub-sample resolution.
            double frac_end = (sync_sample > previous_sync)
                ? (slice - previous_sync) / (sync_sample - previous_sync)
                : 0.0;
            if (frac_end < 0.0) frac_end = 0.0;
            if (frac_end > 1.0) frac_end = 1.0;
            double pulse_end_sub =
                (double)global_sample_pos - 1.0 + frac_end;
            double pulse_us = (pulse_end_sub - vs->pulse_start_sub) *
                              1000000.0 / rate_hz;
            double spacing = vs->last_pulse_pos
                ? (double)vs->pulse_start - (double)vs->last_pulse_pos
                : 0.0;
            bool half_line_cadence = vs->last_pulse_pos != 0 &&
                fabs(spacing - effective_period * 0.5) < effective_period * 0.12;
            cvbs_vblank_match_t recovered_blank;
            bool recovered = configured_receiver &&
                (configured_receiver->sync_valid || configured_receiver->sync_attempt_pos != 0) &&
                cvbs_receiver_recover_vblank(decoder, configured_receiver, vs->pulse_start_sub,
                                             pulse_us, effective_period, global_sample_pos, &recovered_blank);
            // A widened tip must repeat at line cadence. An isolated
            // picture edge or vertical pulse must not steer the PLL.
            bool wide_h = false;
            if (configured_receiver && pulse_us > 8 && pulse_us <= 13) {
                double start = vs->pulse_start_sub;
                // A wide pulse on the old phase cancels a displaced candidate.
                // A wide pulse on the candidate phase extends it; wait for
                // the next narrow H before steering the PLL onto that grid.
                double candidate_lines = (start - configured_receiver->unconfirmed_h) / effective_period;
                bool follows_displaced = receiver && receiver->unconfirmed_h > 0 &&
                    (fabs(candidate_lines - 1) < 0.075 || fabs(candidate_lines - 2) < 0.075);
                if (follows_displaced) receiver->unconfirmed_h = start;
                else if (receiver && fabs(remainder(pll->phase - (global_sample_pos - start),
                                                     effective_period)) <= 0.15 * effective_period)
                    receiver->unconfirmed_h = 0;
                wide_h = configured_receiver->sync_attempt_pos != 0 &&
                    global_sample_pos - configured_receiver->last_narrow_h > 6 * effective_period &&
                    configured_receiver->last_wide_h > 0 &&
                    fabs(start - configured_receiver->last_wide_h - effective_period) < 0.075 * effective_period &&
                    (!vs->last_h_pos || start - vs->last_h_pos > 0.9 * effective_period);
                configured_receiver->last_wide_h = start;
            }
            // CADENCE-ASSISTED TRAIN RECLASSIFICATION (measured on the
            // real HackDAC captures, 2026-10-21, the classifier diag): the
            // AC-coupling baseline sag through the vertical blanking
            // (+19-26 IRE over the train lines) lifts the DC-clamped
            // slicing threshold 9-16 IRE above the pulse midpoint, so
            // measured widths inflate/shrink and the fixed WIDTH bands
            // misclassify train members:
            //  - the 2.35 us EQs read 3.4-3.7 us, crossing the 3.5 EQ/H
            //    edge (PAL survived by margin; the deeper-sagged SECAM
            //    reset eq_run on every train EQ and produced ZERO field
            //    candidates = permanent rolling);
            //  - the LATER broads of the 5-broad train read 0.8-0.9 us
            //    (the recovering baseline lifts their floors above the
            //    per-line threshold; the 3-broad handshake never
            //    completes; the second train died exactly here on both
            //    measured runs).
            // The SPACING is threshold-invariant (every pulse start shifts
            // by the same flank ascent), so the cadence recovers the true
            // classification:
            //  1. Inside a building BROAD run (last_kind == broad,
            //     v_run >= 1) a 0.6-8 us pulse at half-line cadence is a
            //     sag-shallow BROAD, not an EQ/H: continue the run so the
            //     handshake completes.
            //  2. Inside a building PRE-EQ run (eq_run >= 1) an H-band
            //     (3.5-8 us) pulse at half-line cadence is a sag-inflated
            //     EQ, not an H sync: continue the run.
            // Real H syncs sit at FULL-line cadence and arrive with
            // eq_run 0 outside trains, so both gates stay tight; the
            // first train EQ (measured at the settled pre-train
            // threshold, 2.3-2.9 us) stays width-classified, so
            // first_eq_pos and the parity math are unchanged. Rule 1
            // covers the post-broad EQ train too (last_kind stays broad
            // there): those EQs count as broad-run continuations, which
            // only increments the already-fired v_run (benign) and the
            // next field's pre-EQ train starts fresh off the picture Hs.
            if (pulse_us >= 0.6 && pulse_us < 8.0 &&
                vs->last_kind == 3 && vs->v_run >= 1 && half_line_cadence) {
                pulse_us = 27.0;   // reclassified: a sag-shallow broad
            } else if (pulse_us >= 3.5 && pulse_us < 8.0 &&
                       vs->eq_run >= 1 && half_line_cadence) {
                pulse_us = 2.5;   // reclassified: a sag-inflated train EQ
            }
            if (receiver && pll->locked && pulse_us >= 3.5 && pulse_us <= 8 &&
                !cvbs_receiver_h_confirmed(receiver, vs->pulse_start_sub,
                    pll->phase - (global_sample_pos - vs->pulse_start_sub), effective_period))
                pulse_us = 0;
            if (pulse_us >= 0.6 && pulse_us < 3.5) {
                // Equalizing pulse: part of a vertical-blanking train. The
                // FIRST Eq after a normal H pulse starts a candidate train,
                // but it is not trusted until the expected broad-pulse cadence
                // appears - mirroring the verified RF decoder path.
                if (vs->last_kind == 1 && half_line_cadence) {
                    vs->eq_run++;
                } else {
                    vs->eq_run = 1;
                    vs->first_eq_pos = vs->pulse_start;
                }
                vs->v_run = 0;
                vs->last_kind = 1;
                vs->last_pulse_pos = vs->pulse_start;
            } else if ((pulse_us >= 3.5 && pulse_us <= 8.0) || wide_h) {
                // Normal H-sync tip: feeds the PLL (with the phase
                // reconstructed at the pulse START) and the VBI H reference.
                vs->eq_run = 0;
                vs->v_run = 0;
                double h_edge = vs->pulse_start_sub;
                double refined;
                if (g_cvbs_h_refine &&
                    cvbs_refine_h_edge(vs, rate_hz, (int64_t)global_sample_pos,
                                       vs->pulse_start_sub, &refined)) {
                    h_edge = refined;
                }
                double phase_at_start = pll->phase -
                    ((double)global_sample_pos - h_edge);
                pll_process_hsync(decoder, phase_at_start);
                vs->lines_with_h |= 1u;
                // Multiple H-width edges per line cannot establish line cadence.
                if (vs->last_h_pos && vs->pulse_start - vs->last_h_pos >= 0.85 * effective_period &&
                    vs->pulse_start - vs->last_h_pos <= 1.15 * effective_period)
                    vs->lines_at_h_cadence |= 1u;
                vs->last_h_pos = vs->pulse_start;
                if (vs->raw_h_probe.reslice_on_train && cvbs_history_has_hits(vs->lines_at_h_cadence, 16))
                    vs->raw_h_probe.reslice_on_train = false;
                vs->raw_h_probe.reacquiring_slice = false;
                if (configured_receiver) {
                    configured_receiver->unconfirmed_h = 0;
                    if (wide_h) configured_receiver->wide_h_end = line_buffer_count;
                    else configured_receiver->last_narrow_h = vs->pulse_start;
                }
                cvbs_vscope_ll_on_hsync(decoder, h_edge);
                vs->last_kind = 2;
                vs->last_pulse_pos = vs->pulse_start;
                // Update effective period after PLL adjustment
                effective_period = cvbs_effective_line_period(decoder);
            } else if (pulse_us >= 19.0 && pulse_us <= 36.0) {
                // Broad pulses confirm a real VBI train only after a valid
                // pre-EQ cadence. Trigger the field-boundary logic on the
                // SECOND broad pulse. The RF path fires on the third, but
                // the RF domain has no baseline sag; on the real BASEBAND
                // captures (measured, the classifier diag 2026-10-21) the
                // AC-coupling sag through the vertical blanking suppresses
                // the third and later broads ENTIRELY below the per-line
                // DC-clamped threshold on the deepest-sagged fields (the
                // next threshold crossing is a picture H six lines later,
                // halfcad=0 - no reclassification can recover it), so a
                // 3-broad handshake never completes on those fields and
                // the picture rolls permanently. Two broads at half-line
                // cadence after a >=3-EQ pre-train is still a signature
                // nothing outside the VBI produces (H syncs sit at
                // full-line cadence), and the anchor math is unchanged:
                // first_eq_pos (set at the pre-EQ train's FIRST EQ) and the
                // parity derivation use the pre-EQ train, not the broad
                // count. Exact-match == 2 fires once per train; later
                // broads (when they cross) only increment past it.
                if (vs->eq_run >= 3 && half_line_cadence) {
                    if (vs->last_kind == 3) {
                        vs->v_run++;
                    } else if (vs->last_kind == 1) {
                        vs->v_run = 1;
                    } else {
                        vs->v_run = 0;
                    }
                    if (vs->v_run == 2) {
                        decoder->line_buffer_count = line_buffer_count;
                        decoder->global_sample_pos = global_sample_pos;
                        decoder->last_filtered_above = is_above;
                        if (configured_receiver) {
                            // Give the post-blanking H syncs time to confirm
                            // parity before falling back to the early candidate.
                            configured_receiver->pending_vbi_pos = global_sample_pos;
                            configured_receiver->pending_eq = vs->first_eq_pos;
                            configured_receiver->pending_h = vs->last_h_pos;
                        } else {
                            cvbs_vbi_first_eq(decoder, vs->first_eq_pos, vs->last_h_pos,
                                              global_sample_pos);
                            effective_period = cvbs_effective_line_period(decoder);
                            line_buffer_count = decoder->line_buffer_count;
                        }
                    }
                } else {
                    vs->v_run = 0;
                }
                vs->last_kind = 3;
                vs->last_pulse_pos = vs->pulse_start;
            }
            // Broad pulses (19-36us) and anything unclassified: neither an H
            // reference nor a PLL correction - exactly the RF decoder's model.

            if (recovered) {
                decoder->line_buffer_count = line_buffer_count;
                decoder->global_sample_pos = global_sample_pos;
                configured_receiver->pending_vbi_pos = 0;
                if (vs->have_field && vs->field_parity == recovered_blank.parity) {
                    cvbs_raw_boundary(decoder, recovered_blank.equalizing_start, effective_period,
                                      global_sample_pos, &recovered_blank, 0);
                }
                cvbs_recover_field(decoder, configured_receiver, &recovered_blank,
                                   effective_period, global_sample_pos);
                effective_period = cvbs_effective_line_period(decoder);
                line_buffer_count = decoder->line_buffer_count;
            }

            // Rate self-calibration spacing (see cvbs_measure_hh_spacing):
            // fed from ANY EQ-or-H classified pulse, not just H - at a wrong
            // declared rate (e.g. 40 MSPS declared on a 20 MSPS stream, the
            // measured live-path failure) every pulse width halves in
            // microseconds, so the H syncs classify as EQ and an H-only feed
            // would never fire (chicken-and-egg: no H classification, no
            // measured rate). The active-area "EQs" still sit at FULL line
            // spacing, while the true train EQs sit at half-line spacing,
            // which the acceptance band rejects.
            if (wide_h || (pulse_us >= 0.6 && pulse_us <= 8.0)) {
                if (vs->last_classified_pos != 0) {
                    double hh = (double)(vs->pulse_start)
                              - (double)(vs->last_classified_pos);
                    if (hh > 0.0) {
                        cvbs_measure_hh_spacing(decoder, hh);
                        // A fresh rate commit re-derives the PLL; refresh the
                        // cached effective period the loop uses below.
                        effective_period = cvbs_effective_line_period(decoder);
                    }
                }
                vs->last_classified_pos = vs->pulse_start;
            }
        }

        last_filtered_above = is_above;

        // A field-end step can hide the last H before EQ. Let the raw
        // matcher search through its +/- one-line window around first EQ
        // before a stale sliced H reference can reject the same field.
        if (configured_receiver && configured_receiver->pending_vbi_pos &&
            pll->phase >= effective_period &&
            (double)(global_sample_pos - configured_receiver->pending_vbi_pos) >= 12 * effective_period &&
            (!receiver || (double)(global_sample_pos - receiver->pending_eq) >=
                          (CVBS_RAW_TRAIN_DELAY_LINES + 2) * effective_period)) {
            decoder->line_buffer_count = line_buffer_count;
            decoder->global_sample_pos = global_sample_pos;
            decoder->last_filtered_above = last_filtered_above;
            configured_receiver->pending_vbi_pos = 0;
            if (cvbs_raw_post_eq(configured_receiver, cvbs_profile(decoder),
                                 configured_receiver->pending_eq, effective_period))
                cvbs_vbi_first_eq(decoder, configured_receiver->pending_eq, configured_receiver->pending_h,
                                  global_sample_pos);
            effective_period = cvbs_effective_line_period(decoder);
            line_buffer_count = decoder->line_buffer_count;
        }

        // Check if PLL indicates line complete (phase >= line_period)
        if (pll->phase >= effective_period) {
            // Write back line_buffer_count (and the global position, which
            // decode_line_to_pixels reads as the ABSOLUTE carrier anchor)
            // before decode.
            decoder->line_buffer_count = line_buffer_count;
            decoder->global_sample_pos = global_sample_pos;

            // Clean sliced cadence needs a picture check only near free-run
            // publication. Leave six probe intervals before the deadline.
            if (!configured_receiver && decoder->decoder_mode == CVBS_DECODER_MODE_CVBS &&
                (vs->lines_at_h_cadence != UINT32_MAX || pll->current_line >= max_lines - 48))
                cvbs_probe_adc_h(decoder, global_sample_pos, line_buffer_count, profile);

            cvbs_line_evidence_t terminal_h = CVBS_NO_EDGE;
            if (!configured_receiver && decoder->decoder_mode == CVBS_DECODER_MODE_CVBS &&
                pll->current_line >= max_lines - 1)
                terminal_h = cvbs_raw_last_line_h(decoder, line_buffer_count, profile, pll->current_line >= max_lines);
            // Line complete - decode it
            {
                uint64_t t_line = get_time_us();
                decode_current_line(decoder);
                if (cvbs_panel_accounting(decoder)) {
                    g_prof_lines_us += get_time_us() - t_line;
                    g_prof_lines++;
                }
            }

            // Refresh line_buffer_count (decode_current_line resets it)
            line_buffer_count = decoder->line_buffer_count;

            // Advance to next line
            pll->current_line++;
            pll->phase -= effective_period;
            pll->samples_in_line = 0;
            decoder->lines_since_vsync++;

            cvbs_vblank_match_t raw_train;
            if (receiver && cvbs_raw_train(decoder, global_sample_pos, effective_period, &raw_train)) {
                receiver->pending_vbi_pos = 0;
                cvbs_recover_field(decoder, receiver, &raw_train, effective_period, global_sample_pos);
                effective_period = cvbs_effective_line_period(decoder);
                line_buffer_count = decoder->line_buffer_count;
            }

            // Check for field overflow (safety net: the VBI model normally
            // re-anchors long before this fires; alternates parity as the
            // best fallback without a verified boundary)
            if (pll->current_line > max_lines) {
                int next_parity = decoder->state.current_field ? 0 : 1;
                decoder->global_sample_pos = global_sample_pos;
                decoder->last_filtered_above = last_filtered_above;
                bool horizontal_lock = pll->locked &&
                    decoder->debug.hsyncs_last_field >= (max_lines - 24) * 4 / 5;
                bool can_free_run = configured_receiver ? horizontal_lock :
                    decoder->decoder_mode != CVBS_DECODER_MODE_CVBS ||
                    cvbs_raw_can_free_run(decoder, profile, terminal_h);
                // Bridge one missed VBI while H is stable. An overflow is
                // never a measured anchor for the next predicted field.
                if (configured_receiver && (!horizontal_lock || !configured_receiver->anchored_pos ||
                    global_sample_pos - configured_receiver->anchored_pos >=
                        2 * profile->field_cadence_lines * effective_period)) {
                    decoder->hold_frame_for_relock = true;
                    vs->have_field = false;
                    configured_receiver->anchored_pos = 0;
                }
                // Noise can leave spurious timing in the PLL. A flat picture
                // that merely lost H can still keep its rolling field clock.
                if (!configured_receiver && decoder->decoder_mode == CVBS_DECODER_MODE_CVBS &&
                    !can_free_run && (vs->raw_h_probe.noisy_windows & 3u) &&
                    global_sample_pos - vs->raw_h_probe.last_window < 0.002 * rate_hz &&
                    !cvbs_recent_adc_h(decoder, global_sample_pos))
                    vs->raw_h_probe.reslice_on_train = true;
                cvbs_start_field_anchored(decoder, next_parity,
                                          global_sample_pos, (double)global_sample_pos,
                                          !decoder->hold_frame_for_relock && can_free_run, false);
                // A line-count fallback establishes no measured frame reference.
                cvbs_ntsc_break_sequence(decoder);
                effective_period = cvbs_effective_line_period(decoder);
                line_buffer_count = decoder->line_buffer_count;
            }
            vs->raw_h_probe.previous_line_h = terminal_h == CVBS_H_PULSE;
            vs->lines_with_h <<= 1;
            vs->lines_at_h_cadence <<= 1;
        }
    }

    // Write back cached state
    decoder->line_buffer_count = line_buffer_count;
    decoder->global_sample_pos = global_sample_pos;
    decoder->last_filtered_above = last_filtered_above;
    if (configured_receiver) cvbs_receiver_feed_scout(decoder, configured_receiver, buf, count, rate_hz);

    // Accumulate total decode time for this field
    if (cvbs_panel_accounting(decoder)) {
        uint64_t spent = get_time_us() - start_time;
        g_field_decode_us += spent;
        g_prof_process_us += spent;
    }
}

/* Install a sink before starting decode; caller owns the sink lifetime. */
void gui_cvbs_set_monitor_frame_sink(cvbs_decoder_t *decoder,
    void (*callback)(void *, const uint8_t *, unsigned, unsigned, uint64_t),
    void *context) {
    if (!decoder) return;
    decoder->monitor_frame_sink = callback;
    decoder->monitor_frame_sink_context = context;
}

//-----------------------------------------------------------------------------
// Rendering
//-----------------------------------------------------------------------------

// Swap buffers if new frame available (called from render thread before rendering)
// Copies back buffer to front buffer if display_ready flag is set.
void gui_cvbs_swap_buffers(cvbs_decoder_t *decoder) {
    if (!decoder) return;

    // Check if new frame is available
    if (atomic_exchange(&decoder->display_ready, 0)) {
        // Copy back buffer to front buffer
        int frame_h = decoder->frame_height;
        int frame_w = decoder->frame_width;
        if (frame_h > CVBS_MAX_HEIGHT) frame_h = CVBS_MAX_HEIGHT;
        if (frame_w > CVBS_MAX_WIDTH) frame_w = CVBS_MAX_WIDTH;
        if (frame_w < 1) return;
        memcpy(decoder->display_front, decoder->display_back,
               (size_t)frame_w * 3u * (size_t)frame_h);
        decoder->display_front_field = decoder->display_back_field;
    }
}

// Draw on-screen status text depending on decoder->osd_mode. The text sits
// at the picture's left edge and bottom, so the picture width is not needed.
static void gui_cvbs_render_osd(cvbs_decoder_t *decoder,
                                float draw_x, float draw_y, float draw_h) {
    if (!decoder) return;

    if (decoder->osd_mode == CVBS_OSD_OFF) {
        return;
    }

    // The field being decoded has its ready flag cleared at its start, so
    // the flags alone always read as one field; report the mode the last
    // deinterlace pass actually used.
    const char *deint_mode = decoder->last_weave ? "weave" : "bob";

    float text_x = draw_x + 8.0f;
    float text_y = draw_y + draw_h - 24.0f;

    char osd_text[96];

    if (decoder->osd_mode == CVBS_OSD_MINIMAL) {
        // Minimal: deinterlacer + timing (existing behaviour)
        snprintf(osd_text, sizeof(osd_text), "%s | %.2f ms", deint_mode, g_field_decode_avg_ms);
        gui_text_draw_mono(osd_text, text_x + 1, text_y + 1, 14, BLACK);
        gui_text_draw_mono(osd_text, text_x, text_y, 14, (Color){255, 255, 100, 255});
        return;
    }

    // Detailed stats: include format, frames decoded and sync statistics.
    const char *fmt_name = gui_cvbs_get_format_name(decoder);

    // Line 1: format + deinterlacer + timing
    snprintf(osd_text, sizeof(osd_text), "%s | %s | %.2f ms",
             fmt_name, deint_mode, g_field_decode_avg_ms);
    gui_text_draw_mono(osd_text, text_x + 1, text_y + 1, 14, BLACK);
    gui_text_draw_mono(osd_text, text_x, text_y, 14, (Color){255, 255, 220, 255});

    // Line 2: frames + sync stats + the VBI model diagnostics. jumps = H
    // syncs that arrived > 0.3 line off the locked prediction = sample
    // stream discontinuities (feed-buffer drops); a clean feed reads 0.
    char osd_text2[128];
    snprintf(osd_text2, sizeof(osd_text2),
             "frames:%d sync_err:%d jumps:%d hsync/field:%d VBI %d/%d rej %d (cad %d/par %d)",
             decoder->state.frames_decoded,
             decoder->sync_errors,
             decoder->stream_jumps,
             decoder->debug.hsyncs_last_field,
             decoder->vsync.fields_accepted,
             decoder->vsync.vsync_candidates,
             decoder->vsync.fields_rejected,
             decoder->vsync.reject_cadence,
             decoder->vsync.reject_parity);

    // Line 3: live rate + the last VBI reject reason
    char osd_text3[112];
    snprintf(osd_text3, sizeof(osd_text3), "rate %.1f MHz | VBI rej: %s",
             cvbs_rate(decoder) / 1000000.0,
             decoder->vsync.last_reject_reason[0] ?
             decoder->vsync.last_reject_reason : "none");

    float text2_y = text_y - 18.0f;
    gui_text_draw_mono(osd_text2, text_x + 1, text2_y + 1, 14, BLACK);
    gui_text_draw_mono(osd_text2, text_x, text2_y, 14, (Color){200, 255, 200, 255});

    float text3_y = text2_y - 18.0f;
    gui_text_draw_mono(osd_text3, text_x + 1, text3_y + 1, 14, BLACK);
    gui_text_draw_mono(osd_text3, text_x, text3_y, 14, (Color){200, 200, 255, 255});

    // Line 4 (SECAM only): the FM-chroma diagnostics - the locked carrier
    // pair, the block offset, the line identification and its source, and
    // the cal/reuse/nominal field counters. All zeros until the first
    // field commits, so a freshly switched format reads cleanly.
    if (decoder->state.format == CVBS_FORMAT_SECAM) {
        double fob, forr, off, conf, mad;
        int dr_even, ident_src, fcal, freuse, fnom;
        gui_cvbs_get_secam_diag(decoder, &fob, &forr, &off, &dr_even,
                                &conf, &ident_src, &mad,
                                &fcal, &freuse, &fnom);
        static const char *ident_src_names[3] = {"porch", "content", "bottles"};
        int src_i = (ident_src >= 0 && ident_src < 3) ? ident_src : 0;
        char osd_text4[160];
        snprintf(osd_text4, sizeof(osd_text4),
                 "SECAM fB %.4f fR %.4f MHz off %+.1f kHz | D'R %s-even conf %.0f%% src %s cal/reuse/nom %d/%d/%d",
                 fob / 1000000.0, forr / 1000000.0, off / 1000.0,
                 dr_even ? "on" : "off", conf * 100.0,
                 ident_src_names[src_i], fcal, freuse, fnom);
        float text4_y = text3_y - 18.0f;
        gui_text_draw_mono(osd_text4, text_x + 1, text4_y + 1, 14, BLACK);
        gui_text_draw_mono(osd_text4, text_x, text4_y, 14, (Color){255, 200, 255, 255});
    }
}

// Pure RGB24 -> raylib Color blit for the render path. Kept a standalone
// pure function (no raylib drawing dependencies) so the test harness can
// contract-test its byte layout - the 2026-10-19 incident: a hand-packed
// uint32 conversion here (0xFF000000 | r<<16 | g<<8 | b, whose little-endian
// memory is b,g,r,a against raylib Color's r,g,b,a) displayed the decoded
// BLUE as red and RED as blue while every headless verification path -
// which read the RGB24 buffers directly, BYPASSING this conversion - was
// green. Byte-layout contract: test/gui_cvbs_test.c
// (run_render_conversion_contract); HARD rules:
// misrc_gui/dev/gui_output_verification_rules.md. dst_pitch is in Color
// pixels (the frame image's row pitch - MAX_WIDTH - so NTSC (width <
// MAX_WIDTH) does not shear).
static void cvbs_blit_rgb24_to_color(const uint8_t *src, Color *dst,
                                      int width, int height, int dst_pitch) {
    for (int py = 0; py < height; py++) {
        const uint8_t *src_row = src + (size_t)py * (size_t)width * 3u;
        Color *dst_row = dst + (size_t)py * (size_t)dst_pitch;
        for (int px = 0; px < width; px++) {
            dst_row[px].r = src_row[px * 3 + 0];
            dst_row[px].g = src_row[px * 3 + 1];
            dst_row[px].b = src_row[px * 3 + 2];
            dst_row[px].a = 255;
        }
    }
}

// ITU field 1's parity in this decoder's numbering (field_buffer index),
// the Spectro's f1 (gui_field_locate.c). Measured on the Test Gen (every
// frame opens with field 1's pre-EQ train) by gui_cvbs_field_order_test:
// parity 0 for PAL and NTSC (cvbs_vbi_first_eq's half-line phase rule).
int gui_cvbs_field1_parity(const cvbs_decoder_t *decoder) {
    (void)decoder;
    return 0;
}

// The weave (deinterlace_fields): field_buffer[1] fills frame rows 0,2,4..,
// field_buffer[0] rows 1,3,5..
int gui_cvbs_row_parity(int row) {
    return (row & 1) ? 0 : 1;
}

// Split / Field row order: frame row -> texture row, with the rows of
// top_parity's field as the top block (in order) and the other field's rows
// below. *top_rows (optional) receives the top block's height.
int gui_cvbs_split_row(int row, int frame_rows, int top_parity, int *top_rows) {
    const int odd_rows = frame_rows / 2, even_rows = frame_rows - odd_rows;
    const int top = top_parity == 1 ? even_rows : odd_rows;   // parity 1 = even rows
    if (top_rows) *top_rows = top;
    const int in_field = row >> 1;
    return gui_cvbs_row_parity(row) == top_parity ? in_field : top + in_field;
}

// The parity whose rows the Split view draws on top: field 1 (harrypm
// 2026-11-19: first field on top, second below - enforced by the test).
int gui_cvbs_split_top_parity(const cvbs_decoder_t *decoder) {
    return gui_cvbs_field1_parity(decoder);
}

// Render core shared by the public render (always with OSD) and the panel
// chrome-hide path: draw_osd=false keeps the decoded picture but hides the
// OSD text chrome with the rest of the controls.
static void gui_cvbs_render_frame_impl(cvbs_decoder_t *decoder,
                                       float x, float y, float width, float height,
                                       bool draw_osd) {
    if (!decoder || !decoder->display_front) {
        // No frame available - draw placeholder
        DrawRectangle((int)x, (int)y, (int)width, (int)height, (Color){20, 20, 30, 255});
        DrawText("No Signal", (int)(x + width/2 - 40), (int)(y + height/2 - 10),
                 20, (Color){100, 100, 100, 255});
        return;
    }

    // Update texture if needed
    if (!decoder->texture_valid) {
        decoder->frame_texture = LoadTextureFromImage(decoder->frame_image);
        SetTextureFilter(decoder->frame_texture, TEXTURE_FILTER_BILINEAR);
        decoder->texture_valid = true;
    }

    // Get frame height
    int field_h = decoder->frame_height;
    int frame_w = decoder->frame_width;
    if (field_h > CVBS_MAX_HEIGHT) field_h = CVBS_MAX_HEIGHT;
    if (frame_w > CVBS_MAX_WIDTH) frame_w = CVBS_MAX_WIDTH;
    if (frame_w < 1) return;

    // Active picture crop, derived from the SAME profile geometry the decode
    // windows use (including the sync-edge-delay compensation), so the crop
    // tracks the decoded content exactly. The legacy hardcoded 4fsc-ish
    // offsets (PAL x=120 w=900 of 1135 px) were up to ~90 px away from the
    // real active window - measured as a visibly off-center picture on the
    // EBU bars reference. Vertical: the weave maps field line fl to frame
    // rows 2*fl (+1), so the picture rows are twice the profile's picture
    // line range.
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    double delay_us = (double)CVBS_SYNC_EDGE_DELAY_SAMPLES * 1000000.0
                      / cvbs_rate(decoder);
    int ax0 = (int)((profile->active_start_us - delay_us)
                    / profile->line_us * (double)frame_w + 0.5);
    int ax1 = (int)((profile->active_end_us - delay_us)
                    / profile->line_us * (double)frame_w + 0.5);
    int active_x = ax0;
    int active_w = ax1 - ax0;
    int active_y = profile->picture_start_line * 2;
    int active_h = profile->picture_lines * 2;
    if (active_x < 0) active_x = 0;
    if (active_y < 0) active_y = 0;
    if (active_w < 1) active_w = 1;
    if (active_h < 1) active_h = 1;
    if (active_x + active_w > frame_w) active_w = frame_w - active_x;
    if (active_y + active_h > field_h) active_h = field_h - active_y;

    // Convert the decoded RGB24 frame to the image through the pure,
    // contract-tested blit (see cvbs_blit_rgb24_to_color): the GUI-consumed
    // conversion is code under test, not glue - the 2026-10-19 R/B swap
    // incident (dev/gui_output_verification_rules.md). The row pitch is the
    // image width (MAX_WIDTH) so NTSC (frame_w < MAX_WIDTH) does not shear.
    // Grayscale mode decoded R=G=B so the layout is shared.
    // Split / Field view (like tbc-analyse): the same blit writes the woven
    // rows in field order - field 1's rows (the Spectro's f1) as the top
    // block, field 2's below (gui_cvbs_split_row; enforced by
    // gui_cvbs_field_order_test) - so the views cost nothing over the frame.
    const int field_view = decoder->field_view;
    const int top_parity = gui_cvbs_split_top_parity(decoder);   // field 1 on top
    int top_rows = 0;
    (void)gui_cvbs_split_row(0, field_h, top_parity, &top_rows);
    if (field_view == CVBS_FIELD_VIEW_FRAME) {
        cvbs_blit_rgb24_to_color(decoder->display_front,
                                 (Color *)decoder->frame_image.data,
                                 frame_w, field_h, decoder->frame_image.width);
    } else {
        Color *img = (Color *)decoder->frame_image.data;
        const int pitch = decoder->frame_image.width;
        for (int r = 0; r < field_h; r++) {
            const int dr = gui_cvbs_split_row(r, field_h, top_parity, NULL);
            cvbs_blit_rgb24_to_color(decoder->display_front + (size_t)r * (size_t)frame_w * 3u,
                                     img + (size_t)dr * (size_t)pitch, frame_w, 1, pitch);
        }
    }

    // Upload to GPU
    UpdateTexture(decoder->frame_texture, decoder->frame_image.data);

    // Calculate the aspect-correct rectangle. Active mode (the picture crop)
    // is 4:3. Full mode draws the entire frame (full line period x full
    // field height) and uses the SAME shared full-frame display aspect as
    // the RF preview's Full mode (gui_rf_preview_full_frame_aspect), so
    // the two decoders' full-frame pictures align with each other — the
    // previous fixed 4:3 squeezed the full frame horizontally (~1.51 PAL
    // / ~1.456 NTSC real aspect stretched to 1.333).
    float aspect;
    if (decoder->frame_view_mode == CVBS_FRAME_VIEW_FULL) {
        aspect = (float)gui_rf_preview_full_frame_aspect(field_h);
    } else {
        aspect = 4.0f / 3.0f;
    }
    float display_aspect = width / height;

    float draw_w, draw_h;
    if (display_aspect > aspect) {
        // Height limited
        draw_h = height;
        draw_w = height * aspect;
    } else {
        // Width limited
        draw_w = width;
        draw_h = width / aspect;
    }

    float draw_x = x + (width - draw_w) / 2;
    float draw_y = y + (height - draw_h) / 2;

    // Active mode crops to the picture area only. Full mode draws the
    // entire frame: the tbc-tools-style hybrid active/background split is
    // baked into the decode (see decode_line_to_pixels) - the leveled
    // studio-swing mapping on the active window, the hybrid background
    // mapping (with decoded chroma) everywhere else.
    Rectangle src;
    if (decoder->frame_view_mode == CVBS_FRAME_VIEW_ACTIVE) {
        src = (Rectangle){(float)active_x, (float)active_y,
                          (float)active_w, (float)active_h};
    } else {
        src = (Rectangle){0.0f, 0.0f, (float)frame_w, (float)field_h};
    }
    Rectangle dst = {draw_x, draw_y, draw_w, draw_h};
    if (field_view == CVBS_FIELD_VIEW_FRAME) {
        DrawTexturePro(decoder->frame_texture, src, dst, (Vector2){0, 0}, 0, WHITE);
    } else {
        // The same picture window in field rows: top block / bottom block.
        const float fy = src.y * 0.5f, fh = src.height * 0.5f;
        const Rectangle top = {src.x, fy, src.width, fh};
        const Rectangle bottom = {src.x, (float)top_rows + fy, src.width, fh};
        if (field_view == CVBS_FIELD_VIEW_SPLIT) {
            DrawTexturePro(decoder->frame_texture, top,
                           (Rectangle){dst.x, dst.y, dst.width, dst.height * 0.5f}, (Vector2){0, 0}, 0, WHITE);
            DrawTexturePro(decoder->frame_texture, bottom,
                           (Rectangle){dst.x, dst.y + dst.height * 0.5f, dst.width, dst.height * 0.5f},
                           (Vector2){0, 0}, 0, WHITE);
        } else {
            // Field: the newest field, stretched to the frame height.
            const bool top_field = decoder->display_front_field == top_parity;
            DrawTexturePro(decoder->frame_texture, top_field ? top : bottom, dst, (Vector2){0, 0}, 0, WHITE);
        }
    }

    // Draw OSD overlay (mode-controlled)
    if (draw_osd) gui_cvbs_render_osd(decoder, draw_x, draw_y, draw_h);
}

void gui_cvbs_render_frame(cvbs_decoder_t *decoder,
                            float x, float y, float width, float height) {
    gui_cvbs_render_frame_impl(decoder, x, y, width, height, true);
}

//-----------------------------------------------------------------------------
// Status
//-----------------------------------------------------------------------------

void gui_cvbs_get_secam_diag(cvbs_decoder_t *decoder,
                             double *fob_hz, double *for_hz,
                             double *carrier_offset_hz, int *dr_on_even,
                             double *ident_confidence, int *ident_source,
                             double *noise_mad_hz,
                             int *fields_calibrated, int *fields_reused,
                             int *fields_nominal) {
    const cvbs_secam_state_t zero = {0};
    const cvbs_secam_state_t *s = decoder ? &decoder->secam : &zero;
    if (fob_hz) *fob_hz = s->fob;
    if (for_hz) *for_hz = s->for_;
    if (carrier_offset_hz) *carrier_offset_hz = s->carrier_offset;
    if (dr_on_even) *dr_on_even = s->dr_on_even ? 1 : 0;
    if (ident_confidence) *ident_confidence = s->ident_confidence;
    if (ident_source) *ident_source = s->ident_source;
    if (noise_mad_hz) *noise_mad_hz = s->noise_mad_hz;
    if (fields_calibrated) *fields_calibrated = s->fields_calibrated;
    if (fields_reused) *fields_reused = s->fields_reused;
    if (fields_nominal) *fields_nominal = s->fields_nominal;
}

cvbs_format_t gui_cvbs_get_format(cvbs_decoder_t *decoder) {
    if (!decoder) return CVBS_FORMAT_UNKNOWN;
    return decoder->state.format;
}

const char *gui_cvbs_get_format_name(cvbs_decoder_t *decoder) {
    if (!decoder) return "Unknown";

    switch (decoder->state.format) {
        case CVBS_FORMAT_PAL:   return "PAL 625-line";
        case CVBS_FORMAT_NTSC:  return "NTSC 525-line";
        case CVBS_FORMAT_SECAM: return "SECAM 625-line";
        default:                return "Detecting...";
    }
}
static void gui_cvbs_apply_geometry(cvbs_decoder_t *decoder) {
    if (!decoder) return;

    bool ntsc = (decoder->state.format == CVBS_FORMAT_NTSC);
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    decoder->state.total_lines = ntsc ? CVBS_NTSC_TOTAL_LINES : CVBS_PAL_TOTAL_LINES;
    decoder->state.active_lines = ntsc ? CVBS_NTSC_ACTIVE_LINES : CVBS_PAL_ACTIVE_LINES;
    decoder->pll.line_period = cvbs_nominal_line_period(decoder);

    // Always allocate/decode at full-frame dimensions.
    // Active vs Full is purely a render-time crop.
    decoder->frame_width = ntsc ? CVBS_NTSC_FULL_WIDTH_4FSC : CVBS_PAL_FULL_WIDTH_4FSC;
    decoder->frame_height = ntsc ? CVBS_NTSC_FULL_HEIGHT : CVBS_PAL_FULL_HEIGHT;
    // The taller parity's line count (PAL 313, NTSC 263): one buffer serves
    // both parities, matching the RF decoder's field line counts by parity
    // (the legacy code used 312/262 and silently dropped the taller parity's
    // last line).
    decoder->field_height = profile->field_lines[1] > profile->field_lines[0]
                            ? profile->field_lines[1] : profile->field_lines[0];

    if (decoder->frame_width > CVBS_MAX_WIDTH) decoder->frame_width = CVBS_MAX_WIDTH;
    if (decoder->frame_height > CVBS_MAX_HEIGHT) decoder->frame_height = CVBS_MAX_HEIGHT;
}

// TODO(dev): Add progressive scan display modes:
// - NTSC 240p single-field mode
// - PAL 288p single-field mode
// This requires a non-deinterlaced single-field display path plus dedicated mode controls.
static void gui_cvbs_set_frame_view_mode(cvbs_decoder_t *decoder, cvbs_frame_view_t mode) {
    if (!decoder) return;
    if (mode != CVBS_FRAME_VIEW_ACTIVE && mode != CVBS_FRAME_VIEW_FULL) {
        mode = CVBS_FRAME_VIEW_ACTIVE;
    }
    if (decoder->frame_view_mode == mode) return;

    // Purely a render-time crop: the decode always runs at full-frame
    // geometry (see gui_cvbs_apply_geometry - "Active vs Full is purely a
    // render-time crop"), so there is NO decoder reset here. The legacy
    // reset threw away the PLL/VBI/level lock on every switch and the
    // picture rolled through re-acquisition (real-GUI user report,
    // 2026-10-20). The next render simply crops the src rectangle
    // differently; the lock and the decoded frame carry over untouched.
    decoder->frame_view_mode = mode;
}

void gui_cvbs_set_format(cvbs_decoder_t *decoder, int format_select) {
    if (!decoder) return;
    // A 625-line SECAM source still needs PAL timing in the 50-ohm receiver.
    if (format_select == 2 && decoder->receiver) format_select = 0;

    // format_select: 0=PAL, 1=NTSC, 2=SECAM
    cvbs_format_t new_format = CVBS_FORMAT_NTSC;
    if (format_select == 0) new_format = CVBS_FORMAT_PAL;
    else if (format_select == 2) new_format = CVBS_FORMAT_SECAM;

    decoder->overlay.selected_system = (new_format == CVBS_FORMAT_PAL) ? 0 :
                                       (new_format == CVBS_FORMAT_SECAM) ? 2 : 1;
    if (decoder->state.format != new_format) {
        decoder->state.format = new_format;
        gui_cvbs_apply_geometry(decoder);

        // Reset decode state after changing system
        gui_cvbs_reset(decoder);
    }
}

static cvbs_receiver_t *cvbs_switch_receiver(cvbs_decoder_t *decoder,
                                               cvbs_receiver_t *replacement) {
    cvbs_receiver_t *retired = decoder->receiver;
    decoder->receiver = replacement;
    if (replacement && decoder->state.format == CVBS_FORMAT_SECAM) {
        // PAL is the supported 625-line mode and shares SECAM's
        // frame geometry, so the existing front buffer remains valid.
        decoder->overlay.selected_system = 0;
        decoder->state.format = CVBS_FORMAT_PAL;
        gui_cvbs_apply_geometry(decoder);
    }

    cvbs_reset_stream(decoder, CVBS_RESET_RECEIVER_SWITCH);
    // The corrected receiver waits for verified fields. Returning to raw
    // preview must also allow its ordinary H-timed display when VBI is lost.
    decoder->hold_frame_for_relock = replacement != NULL;
    // Keep the frame already on screen, even if the old mode has another
    // frame queued. The panel lock serializes this with sample processing.
    atomic_store(&decoder->display_ready, 0);
    return retired;
}

// DdD source query (gui_source_meta.c, registered by the app): gates the
// 50 Ω control. NULL (tests, tools): no DdD source, control hidden.
static bool (*s_ddd_query)(gui_app_t *app, int channel);

bool gui_cvbs_set_50ohms(cvbs_decoder_t *decoder, bool enabled) {
    if (!decoder || (enabled && decoder->decoder_mode != CVBS_DECODER_MODE_CVBS)) return false;
    if (enabled == (decoder->receiver != NULL)) return true;
    cvbs_receiver_t *replacement = enabled ? cvbs_receiver_create() : NULL;
    if (enabled && !replacement) return false;
    cvbs_receiver_destroy(cvbs_switch_receiver(decoder, replacement));
    return true;
}

//-----------------------------------------------------------------------------
// CVBS Panel Rendering (for panel system integration)
//-----------------------------------------------------------------------------

// Forward declaration needed for dropdown API (from gui_dropdown.h)
#include "../ui/gui_dropdown.h"
#include "../ui/gui_ui.h"

// Render the CVBS overlay controls in the top-right corner of the panel
// Uses the same style as sidebar dropdowns (FONT_SIZE_DROPDOWN_OPT, COLOR_BUTTON, etc.)
// Overlay hitbox state is stored in decoder->overlay for click detection.
// Layout (right-aligned vertical): [Decoder]
//                                  [OSD]
//                                  [Frame]
//                                  [Levels]
//                                  [Sync]
//                                  [System]
static void render_cvbs_system_overlay(cvbs_decoder_t *decoder,
                                        float panel_x, float panel_y, float panel_w,
                                        bool allow_50ohm) {
    if (!decoder) return;

    decoder->overlay.is_visible = true;
    bool show_tape_controls = (decoder->decoder_mode == CVBS_DECODER_MODE_TAPE);
    if (!show_tape_controls) {
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
    }

    // Clear optional rects so hidden controls don't capture stale clicks.
    decoder->overlay.tape_btn_rect = (Rectangle){0};
    decoder->overlay.tape_format_btn_rect = (Rectangle){0};
    decoder->overlay.tape_mode_btn_rect = (Rectangle){0};
    decoder->overlay.receiver_btn_rect = (Rectangle){0};

    // Button dimensions
    float btn_h = 18.0f;
    float gap = 6.0f;

    // System selector label (PAL/NTSC/SECAM). In CVBS mode the button shows
    // the ACTUAL decoder format (it tracks manual selection here and any
    // future auto-detection alike); in Tape mode it shows the tape-side
    // system pick (kept in sync with the tape format by the click handler
    // and video_tape_apply_runtime_args).
    const char *system_labels[] = {"PAL", "NTSC", "SECAM"};
    int sys;
    if (show_tape_controls) {
        sys = decoder->overlay.selected_system; // 0=PAL, 1=NTSC, 2=SECAM
    } else {
        sys = (decoder->state.format == CVBS_FORMAT_NTSC) ? 1 :
              (decoder->state.format == CVBS_FORMAT_SECAM) ? 2 : 0;
    }
    if (sys < 0 || sys > 2) sys = 0;
    const char *sys_name = system_labels[sys];
    const char *tape_format_labels[] = {"PAL", "NTSC", "SECAM"};
    int tape_fmt = decoder->overlay.selected_tape_format;
    if (tape_fmt < 0 || tape_fmt > 2) tape_fmt = 0;
    const char *tape_fmt_name = tape_format_labels[tape_fmt];

    char dec_label[32];
    snprintf(dec_label, sizeof(dec_label), "Decoder: %s", cvbs_decoder_mode_name(decoder->decoder_mode));
    char tape_label[40];
    snprintf(tape_label, sizeof(tape_label), "Tape: %s", cvbs_tape_format_name(decoder->tape_format));
    char tape_format_label[32];
    snprintf(tape_format_label, sizeof(tape_format_label), "Format: %s", tape_fmt_name);
    char tape_mode_label[24];
    snprintf(tape_mode_label, sizeof(tape_mode_label), "Mode: %s", cvbs_tape_mode_name(decoder->tape_mode));
    const char *frame_label = (decoder->frame_view_mode == CVBS_FRAME_VIEW_FULL)
                              ? "Frame: Full"
                              : "Frame: Active";
    static const char *const field_view_labels[3] = {"View: Frame", "View: Split", "View: Field"};
    const char *fields_label = field_view_labels[decoder->field_view >= 0 && decoder->field_view <= 2
                                                 ? decoder->field_view : 0];
    char level_label[40];
    char sync_label[40];
    char colour_label[40];
    cvbs_build_level_label(decoder, level_label, sizeof(level_label));
    cvbs_build_sync_label(decoder, sync_label, sizeof(sync_label));
    cvbs_build_colour_label(decoder, colour_label, sizeof(colour_label));

    // Compute button width large enough for all three labels so the box
    // does not change size when switching between PAL, NTSC and SECAM.
    // Floor 110 keeps it in line with the other boxes (Frame/OSD/Levels
    // land 110-136): the old 140 floor was sized for the former long
    // "PAL/SECAM" label and left the short 3-way labels swimming in a
    // too-wide box (user feedback, real-GUI 2026-10-20).
    float sys_text_w_max = 0.0f;
    for (int i = 0; i < 3; i++) {
        float w = (float)gui_text_measure(system_labels[i], FONT_SIZE_DROPDOWN_OPT);
        if (w > sys_text_w_max) sys_text_w_max = w;
    }
    float sys_btn_w = sys_text_w_max + 28.0f; // padding + arrow
    if (sys_btn_w < 110.0f) sys_btn_w = 110.0f;

    const char *osd_labels[] = {"OSD: Off", "OSD: Minimal", "OSD: Stats"};
    const char *osd_label = osd_labels[decoder->osd_mode];
    float osd_text_w = (float)gui_text_measure(osd_label, FONT_SIZE_DROPDOWN_OPT);
    float osd_btn_w = osd_text_w + 16.0f;
    if (osd_btn_w < 90.0f) osd_btn_w = 90.0f;

    float frame_text_w = (float)gui_text_measure(frame_label, FONT_SIZE_DROPDOWN_OPT);
    float frame_btn_w = frame_text_w + 16.0f;
    if (frame_btn_w < 110.0f) frame_btn_w = 110.0f;
    float fields_text_w = (float)gui_text_measure(fields_label, FONT_SIZE_DROPDOWN_OPT);
    float fields_btn_w = fields_text_w + 16.0f;
    if (fields_btn_w < 110.0f) fields_btn_w = 110.0f;
    float level_text_w = (float)gui_text_measure(level_label, FONT_SIZE_DROPDOWN_OPT);
    float level_btn_w = level_text_w + 16.0f;
    if (level_btn_w < 120.0f) level_btn_w = 120.0f;
    float sync_text_w = (float)gui_text_measure(sync_label, FONT_SIZE_DROPDOWN_OPT);
    float sync_btn_w = sync_text_w + 16.0f;
    if (sync_btn_w < 120.0f) sync_btn_w = 120.0f;
    float colour_text_w = (float)gui_text_measure(colour_label, FONT_SIZE_DROPDOWN_OPT);
    float colour_btn_w = colour_text_w + 16.0f;
    if (colour_btn_w < 120.0f) colour_btn_w = 120.0f;

    float dec_text_w = (float)gui_text_measure(dec_label, FONT_SIZE_DROPDOWN_OPT);
    float dec_btn_w = dec_text_w + 16.0f;
    if (dec_btn_w < 128.0f) dec_btn_w = 128.0f;

    float tape_text_w = (float)gui_text_measure(tape_label, FONT_SIZE_DROPDOWN_OPT);
    float tape_btn_w = tape_text_w + 28.0f;  // include dropdown arrow
    if (tape_btn_w < 130.0f) tape_btn_w = 130.0f;
    float tape_format_text_w = (float)gui_text_measure(tape_format_label, FONT_SIZE_DROPDOWN_OPT);
    float tape_format_btn_w = tape_format_text_w + 28.0f;  // include dropdown arrow
    if (tape_format_btn_w < 130.0f) tape_format_btn_w = 130.0f;
    float tape_mode_text_w = (float)gui_text_measure(tape_mode_label, FONT_SIZE_DROPDOWN_OPT);
    float tape_mode_btn_w = tape_mode_text_w + 16.0f;
    if (tape_mode_btn_w < 100.0f) tape_mode_btn_w = 100.0f;

    // Position buttons in a right-aligned vertical stack.
    float x_right = panel_x + panel_w - 8.0f;
    float btn_y0 = panel_y + 8.0f;
    float row_step = btn_h + gap;

    float col_btn_w = dec_btn_w;
    if (show_tape_controls && tape_btn_w > col_btn_w) col_btn_w = tape_btn_w;
    if (show_tape_controls && tape_format_btn_w > col_btn_w) col_btn_w = tape_format_btn_w;
    if (show_tape_controls && tape_mode_btn_w > col_btn_w) col_btn_w = tape_mode_btn_w;
    if (osd_btn_w > col_btn_w) col_btn_w = osd_btn_w;
    if (frame_btn_w > col_btn_w) col_btn_w = frame_btn_w;
    if (fields_btn_w > col_btn_w) col_btn_w = fields_btn_w;
    if (level_btn_w > col_btn_w) col_btn_w = level_btn_w;
    if (sync_btn_w > col_btn_w) col_btn_w = sync_btn_w;
    if (colour_btn_w > col_btn_w) col_btn_w = colour_btn_w;
    if (sys_btn_w > col_btn_w) col_btn_w = sys_btn_w;

    float col_x = x_right - col_btn_w;

    // Column order (harrypm 2026-11-19): Decoder, then the TV System box
    // right under it, ..., OSD last.
    int row = 0;
    float dec_btn_x = col_x + (col_btn_w - dec_btn_w);
    float dec_btn_y = btn_y0 + row_step * row++;
    float sys_btn_x = col_x + (col_btn_w - sys_btn_w);
    float sys_btn_y = btn_y0 + row_step * row++;

    float tape_btn_x = col_x + (col_btn_w - tape_btn_w);
    float tape_btn_y = btn_y0 + row_step * row;
    if (show_tape_controls) row++;

    float tape_format_btn_x = col_x + (col_btn_w - tape_format_btn_w);
    float tape_format_btn_y = btn_y0 + row_step * row;
    if (show_tape_controls) row++;

    float tape_mode_btn_x = col_x + (col_btn_w - tape_mode_btn_w);
    float tape_mode_btn_y = btn_y0 + row_step * row;
    if (show_tape_controls) row++;

    float frame_btn_x = col_x + (col_btn_w - frame_btn_w);
    float frame_btn_y = btn_y0 + row_step * row++;
    float fields_btn_x = col_x + (col_btn_w - fields_btn_w);
    float fields_btn_y = btn_y0 + row_step * row++;
    float level_btn_x = col_x + (col_btn_w - level_btn_w);
    float level_btn_y = btn_y0 + row_step * row++;
    float sync_btn_x = col_x + (col_btn_w - sync_btn_w);
    float sync_btn_y = btn_y0 + row_step * row++;
    float colour_btn_x = col_x + (col_btn_w - colour_btn_w);
    float colour_btn_y = btn_y0 + row_step * row++;
    // 50 Ω (DdD input correction): only for a DdD device or a DdD file
    // (harrypm 2026-11-25; gui_source_meta.c), never Test Gen / other inputs.
    if (!show_tape_controls && allow_50ohm) {
        decoder->overlay.receiver_btn_rect =
            (Rectangle){colour_btn_x, btn_y0 + row_step * row++, colour_btn_w, btn_h};
    }
    float osd_btn_x = col_x + (col_btn_w - osd_btn_w);
    float osd_btn_y = btn_y0 + row_step * row++;

    // Store hit boxes for click detection
    decoder->overlay.decoder_btn_rect = (Rectangle){dec_btn_x, dec_btn_y, dec_btn_w, btn_h};
    if (show_tape_controls) {
        decoder->overlay.tape_btn_rect = (Rectangle){tape_btn_x, tape_btn_y, tape_btn_w, btn_h};
        decoder->overlay.tape_format_btn_rect = (Rectangle){tape_format_btn_x, tape_format_btn_y, tape_format_btn_w, btn_h};
        decoder->overlay.tape_mode_btn_rect = (Rectangle){tape_mode_btn_x, tape_mode_btn_y, tape_mode_btn_w, btn_h};
    }
    decoder->overlay.osd_btn_rect     = (Rectangle){osd_btn_x, osd_btn_y, osd_btn_w, btn_h};
    decoder->overlay.frame_btn_rect   = (Rectangle){frame_btn_x, frame_btn_y, frame_btn_w, btn_h};
    decoder->overlay.fields_btn_rect  = (Rectangle){fields_btn_x, fields_btn_y, fields_btn_w, btn_h};
    decoder->overlay.level_btn_rect   = (Rectangle){level_btn_x, level_btn_y, level_btn_w, btn_h};
    decoder->overlay.sync_btn_rect    = (Rectangle){sync_btn_x, sync_btn_y, sync_btn_w, btn_h};
    decoder->overlay.colour_btn_rect  = (Rectangle){colour_btn_x, colour_btn_y, colour_btn_w, btn_h};
    decoder->overlay.system_btn_rect  = (Rectangle){sys_btn_x, sys_btn_y, sys_btn_w, btn_h};
    // Decoder mode button (CVBS <-> Tape)
    Color dec_bg = (decoder->decoder_mode == CVBS_DECODER_MODE_TAPE) ? COLOR_BUTTON_HOVER : COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.decoder_btn_rect, 0.15f, 4, dec_bg);
    float dec_text_x = dec_btn_x + (dec_btn_w - dec_text_w) / 2.0f;
    float dec_text_y = dec_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(dec_label, dec_text_x, dec_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);
    if (show_tape_controls) {
        // Tape family selector (dropdown)
        bool tape_open = decoder->overlay.tape_dropdown_open;
        Rectangle tape_btn_rect = decoder->overlay.tape_btn_rect;
        Color tape_bg = tape_open ? COLOR_BUTTON_HOVER : COLOR_BUTTON;
        DrawRectangleRounded(tape_btn_rect, 0.15f, 4, tape_bg);

        int tape_label_w = gui_text_measure(tape_label, FONT_SIZE_DROPDOWN_OPT);
        float tape_arrow_w = 8.0f;
        float tape_total_w = (float)tape_label_w + tape_arrow_w + 4.0f;
        float tape_text_x = tape_btn_rect.x + (tape_btn_rect.width - tape_total_w) / 2.0f;
        float tape_text_y = tape_btn_rect.y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
        gui_text_draw(tape_label, tape_text_x, tape_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

        float arrow_size = 5.0f;
        float arrow_x = tape_text_x + tape_label_w + 6.0f;
        float arrow_cy = tape_btn_rect.y + btn_h / 2.0f;
        if (tape_open) {
            Vector2 top = { arrow_x + arrow_size/2, arrow_cy - arrow_size/2 };
            Vector2 left = { arrow_x, arrow_cy + arrow_size/2 };
            Vector2 right = { arrow_x + arrow_size, arrow_cy + arrow_size/2 };
            DrawTriangle(top, left, right, COLOR_TEXT);
        } else {
            Vector2 bottom = { arrow_x + arrow_size/2, arrow_cy + arrow_size/2 };
            Vector2 left = { arrow_x, arrow_cy - arrow_size/2 };
            Vector2 right = { arrow_x + arrow_size, arrow_cy - arrow_size/2 };
            DrawTriangle(bottom, right, left, COLOR_TEXT);
        }

        // Format selector (PAL/NTSC/SECAM dropdown)
        bool tape_fmt_open = decoder->overlay.tape_format_dropdown_open;
        Rectangle tape_format_btn_rect = decoder->overlay.tape_format_btn_rect;
        Color tape_fmt_bg = tape_fmt_open ? COLOR_BUTTON_HOVER : COLOR_BUTTON;
        DrawRectangleRounded(tape_format_btn_rect, 0.15f, 4, tape_fmt_bg);

        int tape_fmt_label_w = gui_text_measure(tape_format_label, FONT_SIZE_DROPDOWN_OPT);
        float tape_fmt_total_w = (float)tape_fmt_label_w + tape_arrow_w + 4.0f;
        float tape_fmt_text_x = tape_format_btn_rect.x + (tape_format_btn_rect.width - tape_fmt_total_w) / 2.0f;
        float tape_fmt_text_y = tape_format_btn_rect.y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
        gui_text_draw(tape_format_label, tape_fmt_text_x, tape_fmt_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

        float fmt_arrow_x = tape_fmt_text_x + tape_fmt_label_w + 6.0f;
        float fmt_arrow_cy = tape_format_btn_rect.y + btn_h / 2.0f;
        if (tape_fmt_open) {
            Vector2 top = { fmt_arrow_x + arrow_size/2, fmt_arrow_cy - arrow_size/2 };
            Vector2 left = { fmt_arrow_x, fmt_arrow_cy + arrow_size/2 };
            Vector2 right = { fmt_arrow_x + arrow_size, fmt_arrow_cy + arrow_size/2 };
            DrawTriangle(top, left, right, COLOR_TEXT);
        } else {
            Vector2 bottom = { fmt_arrow_x + arrow_size/2, fmt_arrow_cy + arrow_size/2 };
            Vector2 left = { fmt_arrow_x, fmt_arrow_cy - arrow_size/2 };
            Vector2 right = { fmt_arrow_x + arrow_size, fmt_arrow_cy - arrow_size/2 };
            DrawTriangle(bottom, right, left, COLOR_TEXT);
        }

        // Tape speed mode button (SP/LP/ELP cycle)
        DrawRectangleRounded(decoder->overlay.tape_mode_btn_rect, 0.15f, 4, COLOR_BUTTON);
        float tape_mode_text_x = tape_mode_btn_x + (tape_mode_btn_w - tape_mode_text_w) / 2.0f;
        float tape_mode_text_y = tape_mode_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
        gui_text_draw(tape_mode_label, tape_mode_text_x, tape_mode_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);
    }

    // OSD mode button (cycles Off/Minimal/Stats)
    Color osd_bg = COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.osd_btn_rect, 0.15f, 4, osd_bg);
    float osd_text_x = osd_btn_x + (osd_btn_w - osd_text_w) / 2.0f;
    float osd_text_y = osd_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(osd_label, osd_text_x, osd_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    // Frame mode button (Active/Full)
    Color frame_bg = COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.frame_btn_rect, 0.15f, 4, frame_bg);
    float frame_text_x = frame_btn_x + (frame_btn_w - frame_text_w) / 2.0f;
    float frame_text_y = frame_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(frame_label, frame_text_x, frame_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    // Field view button (Frame / Split / Field)
    DrawRectangleRounded(decoder->overlay.fields_btn_rect, 0.15f, 4,
                         decoder->field_view != CVBS_FIELD_VIEW_FRAME ? COLOR_BUTTON_HOVER : COLOR_BUTTON);
    gui_text_draw(fields_label, fields_btn_x + (fields_btn_w - fields_text_w) / 2.0f,
                  fields_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    // Levels mode button (Auto/Fixed)
    Color level_bg = COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.level_btn_rect, 0.15f, 4, level_bg);
    float level_text_x = level_btn_x + (level_btn_w - level_text_w) / 2.0f;
    float level_text_y = level_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(level_label, level_text_x, level_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    // Sync mode button (Auto/Fixed)
    Color sync_bg = COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.sync_btn_rect, 0.15f, 4, sync_bg);
    float sync_text_x = sync_btn_x + (sync_btn_w - sync_text_w) / 2.0f;
    float sync_text_y = sync_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(sync_label, sync_text_x, sync_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    // Colour mode button (Auto/Off): burst-gated baseband chroma vs legacy
    // grayscale. Same chrome-gating as every other control.
    DrawRectangleRounded(decoder->overlay.colour_btn_rect, 0.15f, 4, COLOR_BUTTON);
    float colour_text_x = colour_btn_x + (colour_btn_w - colour_text_w) / 2.0f;
    float colour_text_y = colour_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(colour_label, colour_text_x, colour_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    if (decoder->overlay.receiver_btn_rect.width > 0.0f) {
        const char *label = decoder->receiver ? "50 \xCE\xA9: On" : "50 \xCE\xA9: Off";
        Rectangle button = decoder->overlay.receiver_btn_rect;
        float text_w = (float)gui_text_measure(label, FONT_SIZE_DROPDOWN_OPT);
        DrawRectangleRounded(button, 0.15f, 4, decoder->receiver ? COLOR_BUTTON_HOVER : COLOR_BUTTON);
        gui_text_draw(label, button.x + (button.width - text_w) / 2.0f,
                      button.y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f,
                      FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);
    }

    // System selector button with dropdown arrow
    bool is_open = decoder->overlay.system_dropdown_open;
    Color sys_bg = is_open ? COLOR_BUTTON_HOVER : COLOR_BUTTON;
    Rectangle sys_btn_rect = decoder->overlay.system_btn_rect;
    DrawRectangleRounded(sys_btn_rect, 0.15f, 4, sys_bg);

    int sys_label_w = gui_text_measure(sys_name, FONT_SIZE_DROPDOWN_OPT);
    float arrow_w = 8.0f;
    float total_w = (float)sys_label_w + arrow_w + 4.0f;
    float sys_text_x = sys_btn_rect.x + (sys_btn_rect.width - total_w) / 2.0f;
    float sys_text_y = sys_btn_y + (btn_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
    gui_text_draw(sys_name, sys_text_x, sys_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);

    // Arrow
    float arrow_size = 5.0f;
    float arrow_x = sys_text_x + sys_label_w + 6.0f;
    float arrow_cy = sys_btn_y + btn_h / 2.0f;
    if (is_open) {
        Vector2 top = { arrow_x + arrow_size/2, arrow_cy - arrow_size/2 };
        Vector2 left = { arrow_x, arrow_cy + arrow_size/2 };
        Vector2 right = { arrow_x + arrow_size, arrow_cy + arrow_size/2 };
        DrawTriangle(top, left, right, COLOR_TEXT);
    } else {
        Vector2 bottom = { arrow_x + arrow_size/2, arrow_cy + arrow_size/2 };
        Vector2 left = { arrow_x, arrow_cy - arrow_size/2 };
        Vector2 right = { arrow_x + arrow_size, arrow_cy - arrow_size/2 };
        DrawTriangle(bottom, right, left, COLOR_TEXT);
    }

    // Draw dropdown options for system if open (same 0/1/2 value space as
    // gui_cvbs_set_format, so an option click maps directly)
    if (is_open) {
        float opt_y = sys_btn_y + btn_h;
        const char *options[] = {"PAL", "NTSC", "SECAM"};
        int option_count = cvbs_system_option_count(decoder);
        float opt_h = 20.0f;

        // Background for dropdown container
        DrawRectangleRounded((Rectangle){sys_btn_rect.x, opt_y, sys_btn_rect.width, opt_h * option_count},
                             0.1f, 4, COLOR_PANEL_BG);

        for (int i = 0; i < option_count; i++) {
            Rectangle opt_rect = {sys_btn_rect.x, opt_y + i * opt_h, sys_btn_rect.width, opt_h};
            decoder->overlay.system_options_rect[i] = opt_rect;

            bool is_selected = (sys == i);
            Vector2 mouse = gui_ui_get_mouse_position();
            bool hover = CheckCollisionPointRec(mouse, opt_rect);

            Color opt_bg = gui_dropdown_option_color(is_selected, hover);
            DrawRectangleRec(opt_rect, opt_bg);

            int opt_text_w = gui_text_measure(options[i], FONT_SIZE_DROPDOWN_OPT);
            float opt_text_x = sys_btn_rect.x + sys_btn_rect.width/2.0f - opt_text_w/2.0f;
            float opt_text_y = opt_y + i * opt_h + (opt_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
            gui_text_draw(options[i], opt_text_x, opt_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);
        }
    }

    // Tape family dropdown options
    if (show_tape_controls && decoder->overlay.tape_dropdown_open) {
        Rectangle tape_btn_rect = decoder->overlay.tape_btn_rect;
        float opt_y = tape_btn_rect.y + btn_h;
        float opt_h = 20.0f;
        const char *options[] = {"VHS", "S-VHS", "Betamax", "Video8", "Hi8", "U-matic"};
        cvbs_tape_format_t values[] = {
            CVBS_TAPE_FORMAT_VHS,
            CVBS_TAPE_FORMAT_SVHS,
            CVBS_TAPE_FORMAT_BETAMAX,
            CVBS_TAPE_FORMAT_VIDEO8,
            CVBS_TAPE_FORMAT_HI8,
            CVBS_TAPE_FORMAT_UMATIC
        };
        DrawRectangleRounded((Rectangle){tape_btn_rect.x, opt_y, tape_btn_rect.width, opt_h * 6.0f},
                             0.1f, 4, COLOR_PANEL_BG);

        for (int i = 0; i < 6; i++) {
            Rectangle opt_rect = {tape_btn_rect.x, opt_y + i * opt_h, tape_btn_rect.width, opt_h};
            decoder->overlay.tape_options_rect[i] = opt_rect;

            bool is_selected = (decoder->tape_format == values[i]);
            Vector2 mouse = gui_ui_get_mouse_position();
            bool hover = CheckCollisionPointRec(mouse, opt_rect);

            Color opt_bg = gui_dropdown_option_color(is_selected, hover);
            DrawRectangleRec(opt_rect, opt_bg);

            int opt_text_w = gui_text_measure(options[i], FONT_SIZE_DROPDOWN_OPT);
            float opt_text_x = tape_btn_rect.x + tape_btn_rect.width/2.0f - opt_text_w/2.0f;
            float opt_text_y = opt_y + i * opt_h + (opt_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
            gui_text_draw(options[i], opt_text_x, opt_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);
        }
    }

    // Tape format dropdown options (PAL/NTSC/SECAM)
    if (show_tape_controls && decoder->overlay.tape_format_dropdown_open) {
        Rectangle fmt_btn_rect = decoder->overlay.tape_format_btn_rect;
        float opt_y = fmt_btn_rect.y + btn_h;
        float opt_h = 20.0f;
        const char *options[] = {"PAL", "NTSC", "SECAM"};

        DrawRectangleRounded((Rectangle){fmt_btn_rect.x, opt_y, fmt_btn_rect.width, opt_h * 3.0f},
                             0.1f, 4, COLOR_PANEL_BG);

        for (int i = 0; i < 3; i++) {
            Rectangle opt_rect = {fmt_btn_rect.x, opt_y + i * opt_h, fmt_btn_rect.width, opt_h};
            decoder->overlay.tape_format_options_rect[i] = opt_rect;

            bool is_selected = (tape_fmt == i);
            Vector2 mouse = gui_ui_get_mouse_position();
            bool hover = CheckCollisionPointRec(mouse, opt_rect);

            Color opt_bg = gui_dropdown_option_color(is_selected, hover);
            DrawRectangleRec(opt_rect, opt_bg);

            int opt_text_w = gui_text_measure(options[i], FONT_SIZE_DROPDOWN_OPT);
            float opt_text_x = fmt_btn_rect.x + fmt_btn_rect.width/2.0f - opt_text_w/2.0f;
            float opt_text_y = opt_y + i * opt_h + (opt_h - FONT_SIZE_DROPDOWN_OPT) / 2.0f;
            gui_text_draw(options[i], opt_text_x, opt_text_y, FONT_SIZE_DROPDOWN_OPT, COLOR_TEXT);
        }
    }
}

//=============================================================================
// Panel input resampler: rational polyphase FIR
//=============================================================================
// The Video panel decodes at a fixed rate just above 4x fsc (17.9 / 14.3
// MSPS, cvbs_panel_target_rate). libsoxr did that conversion at ~28 CPU
// cycles per INPUT sample whatever its quality setting (measured
// 2026-12-17, i9-7980XE: 3.1 s of every 10 s of 40 MSPS signal, 30% of the
// PAL decode and the largest single share of the display thread's field
// budget; HQ, MQ and LQ, passband 0.95 to 0.70: 3.1 to 2.6 s). When the two
// rates reduce to a small ratio (40 MSPS -> 17.9 MSPS is 179 / 400) the
// conversion is one FIR per OUTPUT sample from a table of out/gcd phases:
// int16 samples x Q14 coefficients, 8 (SSE2) or 16 (AVX2) taps per
// multiply-add. Other ratios keep libsoxr, and so does every input slower
// than the panel rate (see cvbs_poly_create).
//
// - Output k sits at input time k * M / L (L = out / gcd, M = in / gcd),
//   stepped in integers: the output rate is exact by construction, the
//   property the decoder's trusted-rate carrier frame depends on.
// - Kaiser-windowed sinc, linear phase (symmetric about each output's own
//   time, so sync edges keep their shape): flat to CVBS_POLY_PASS of the
//   output Nyquist (6.7 MHz at 17.9 MSPS, 5.4 MHz at 14.3 MSPS), stopband
//   from that Nyquist (no aliasing), CVBS_POLY_ATTEN_DB down. libsoxr ran
//   to 0.95; composite video ends at 6 MHz (PAL D/K) / 4.2 MHz (NTSC).
// - Every phase is normalised to unity DC gain after rounding, so a flat
//   level reads the same on every output sample (no phase-rate ripple).
// - Deterministic: integer arithmetic only. An output is at most 32768 x
//   its row's absolute coefficient sum, so the int32 accumulators cannot
//   overflow while that sum stays under 4.0 in Q14; the two panel ratios
//   sit well below it (check_panel_resampler prints and holds it), and
//   what rings past int16 is clipped (cvbs_poly_round).
#define CVBS_POLY_MAX_PHASES 1024
#define CVBS_POLY_MAX_TAPS 256
#define CVBS_POLY_PASS 0.75
#define CVBS_POLY_ATTEN_DB 70.0
#define CVBS_POLY_Q 14

typedef struct {
    uint32_t L, M;       // output k sits at input time k * M / L
    int taps;            // per phase, a multiple of 16
    int16_t *coef;       // L rows of taps, Q14, each row sums to 1 << CVBS_POLY_Q;
                         // in the order the outputs use them (row r = phase r * M mod L),
                         // so the filter walks the table front to back
    int16_t *buf;        // input window: the samples outputs still need + the new block
    size_t buf_cap, fill;
    size_t ipos;         // buf index of the next output's first tap
    uint32_t num;        // the next output's phase, 0 .. L - 1
    uint32_t row;        // and its coefficient row
    bool primed;         // false: the next block starts a new stream
} cvbs_poly_t;

static uint32_t cvbs_gcd_u32(uint32_t a, uint32_t b) {
    while (b) {
        const uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

// Modified Bessel function of the first kind, order 0 (Kaiser window).
static double cvbs_bessel_i0(double x) {
    double sum = 1.0, term = 1.0;
    const double q = 0.25 * x * x;
    for (int k = 1; k < 64; k++) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < 1e-14 * sum) break;
    }
    return sum;
}

static void cvbs_poly_destroy(cvbs_poly_t *p) {
    if (!p) return;
    free(p->coef);
    free(p->buf);
    free(p);
}

// The ratio L / M the filter steps by: out / in itself when that reduces to
// CVBS_POLY_MAX_PHASES phases, else, if `tolerance` allows one, the simplest
// ratio within that relative distance of it (the convergents of its
// continued fraction, which are its best approximations). A CX card's
// 28.636363 MSPS is declared as 28636363 Hz, which shares no factor with
// 20 MSPS; 44 / 63 gives 19,999,999.56 Hz, 0.02 ppm away.
static bool cvbs_poly_ratio(uint32_t in_rate, uint32_t out_rate, double tolerance,
                            uint32_t *L, uint32_t *M) {
    const uint32_t g = cvbs_gcd_u32(in_rate, out_rate);
    if (out_rate / g <= CVBS_POLY_MAX_PHASES) {
        *L = out_rate / g;
        *M = in_rate / g;
        return true;
    }
    if (!(tolerance > 0.0)) return false;
    uint64_t n = out_rate, d = in_rate;
    uint64_t h0 = 0, h1 = 1, k0 = 1, k1 = 0;   // convergents h / k of out / in
    while (d) {
        const uint64_t a = n / d, r = n % d;
        const uint64_t h2 = a * h1 + h0, k2 = a * k1 + k0;
        if (h2 > CVBS_POLY_MAX_PHASES) break;
        h0 = h1; h1 = h2;
        k0 = k1; k1 = k2;
        n = d;
        d = r;
        if (h1 && fabs((double)in_rate * (double)h1 / (double)k1 - (double)out_rate) <=
                      tolerance * (double)out_rate) {
            *L = (uint32_t)h1;
            *M = (uint32_t)k1;
            return true;
        }
    }
    return false;
}

// NULL (the caller keeps libsoxr) when this is not a rate reduction, when
// the ratio does not reduce to CVBS_POLY_MAX_PHASES phases, or when the
// filter would be longer than CVBS_POLY_MAX_TAPS.
//
// `tolerance` 0 takes the exact ratio only: the output rate is then exact
// by construction, which the CVBS plugin's trusted rate needs. Tape Decode,
// whose rate the decoder measures for itself, allows 1 ppm (cvbs_poly_ratio).
//
// Reductions only: for an input slower than the panel rate the lower
// Nyquist is the INPUT's, and CVBS_POLY_PASS of that cuts into the colour
// subcarrier where libsoxr's 0.95 did not. Measured 2026-12-17 with this
// filter on such inputs: PAL at 10 MSPS kept 0.37 of the 4.43 MHz carrier,
// NTSC bars at 8 MSPS decoded red with 0.47 blue (0.05 through libsoxr).
static cvbs_poly_t *cvbs_poly_create(uint32_t in_rate, uint32_t out_rate, double tolerance) {
    if (!out_rate || in_rate <= out_rate) return NULL;
    uint32_t L = 0, M = 0;
    if (!cvbs_poly_ratio(in_rate, out_rate, tolerance, &L, &M)) return NULL;
    if (M > 8u * L) return NULL;
    const double stop = 0.5 * (double)out_rate, pass = CVBS_POLY_PASS * stop;
    const double dw = 2.0 * M_PI * (stop - pass) / (double)in_rate;
    int taps = (int)ceil((CVBS_POLY_ATTEN_DB - 7.95) / (2.285 * dw));
    taps = (taps + 15) & ~15;
    if (taps < 16) taps = 16;
    if (taps > CVBS_POLY_MAX_TAPS) return NULL;
    cvbs_poly_t *p = (cvbs_poly_t *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    double *row = (double *)malloc((size_t)taps * sizeof(double));
    p->coef = (int16_t *)malloc((size_t)L * (size_t)taps * sizeof(int16_t));
    if (!row || !p->coef) {
        free(row);
        cvbs_poly_destroy(p);
        return NULL;
    }
    p->L = L;
    p->M = M;
    p->taps = taps;
    const double fc = 0.5 * (pass + stop) / (double)in_rate;   // cycles per input sample
    const double beta = 0.1102 * (CVBS_POLY_ATTEN_DB - 8.7);
    const double i0_beta = cvbs_bessel_i0(beta);
    const double half = 0.5 * (double)taps;
    for (uint32_t r = 0; r < L; r++) {
        // Tap j weighs the input sample (j - (taps / 2 - 1)) after the
        // output's base sample; the output itself sits ph / L past it.
        const uint32_t ph = (uint32_t)(((uint64_t)r * M) % L);
        const double phi = (double)ph / (double)L;
        double sum = 0.0;
        for (int j = 0; j < taps; j++) {
            const double tau = (double)(j - (taps / 2 - 1)) - phi;
            const double x = tau / half;
            const double w = fabs(x) < 1.0 ? cvbs_bessel_i0(beta * sqrt(1.0 - x * x)) / i0_beta : 0.0;
            const double v = fabs(tau) < 1e-12 ? 2.0 * fc : sin(2.0 * M_PI * fc * tau) / (M_PI * tau);
            row[j] = v * w;
            sum += row[j];
        }
        int16_t *q = p->coef + (size_t)r * (size_t)taps;
        int total = 0, peak = 0;
        for (int j = 0; j < taps; j++) {
            q[j] = (int16_t)lrint(row[j] / sum * (double)(1 << CVBS_POLY_Q));
            total += q[j];
            if (q[j] > q[peak]) peak = j;
        }
        q[peak] = (int16_t)(q[peak] + (1 << CVBS_POLY_Q) - total);   // unity DC gain exactly
    }
    free(row);
    return p;
}

static void cvbs_poly_clear(cvbs_poly_t *p) {
    if (!p) return;
    p->primed = false;
    p->fill = p->ipos = 0;
    p->num = p->row = 0;
}

static inline int16_t cvbs_poly_round(int32_t acc) {
    const int32_t v = (acc + (1 << (CVBS_POLY_Q - 1))) >> CVBS_POLY_Q;
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

// Every output whose taps are in the window. Returns the count written.
static size_t cvbs_poly_run(cvbs_poly_t *p, int16_t *out, size_t cap) {
    const int taps = p->taps;
    const uint32_t L = p->L, step = p->M / p->L, rem = p->M % p->L;
    size_t ipos = p->ipos, done = 0;
    uint32_t num = p->num, row = p->row;
    while (ipos + (size_t)taps <= p->fill && done < cap) {
        const int16_t *x = p->buf + ipos, *h = p->coef + (size_t)row * (size_t)taps;
#if CVBS_AVX2 && defined(__SSE2__)
        // x86 without AVX2. Kept as intrinsics on purpose: the compiler
        // vectorises the plain loop below to the same multiply-add, but its
        // version measured slower with branch placement held equal (dev
        // notes, 2026-12-17): 1.09 s per 10 s of 40 MSPS against 0.95 s at
        // 17.9 MSPS, 1.21 s against 1.04 s at 14.3 MSPS. It carries a
        // remainder path; here taps is a multiple of 16.
        __m128i a0 = _mm_setzero_si128(), a1 = _mm_setzero_si128();
        for (int t = 0; t < taps; t += 16) {
            a0 = _mm_add_epi32(a0, _mm_madd_epi16(_mm_loadu_si128((const __m128i *)(x + t)),
                                                  _mm_loadu_si128((const __m128i *)(h + t))));
            a1 = _mm_add_epi32(a1, _mm_madd_epi16(_mm_loadu_si128((const __m128i *)(x + t + 8)),
                                                  _mm_loadu_si128((const __m128i *)(h + t + 8))));
        }
        a0 = _mm_add_epi32(a0, a1);
        a0 = _mm_add_epi32(a0, _mm_shuffle_epi32(a0, 0x4E));
        a0 = _mm_add_epi32(a0, _mm_shuffle_epi32(a0, 0xB1));
        const int32_t acc = _mm_cvtsi128_si32(a0);
#else
        int32_t acc = 0;
        for (int t = 0; t < taps; t++) acc += (int32_t)x[t] * (int32_t)h[t];
#endif
        out[done++] = cvbs_poly_round(acc);
        // Next output: M / L input samples on, in integers (no division
        // here: two per output cost more than the filter itself).
        ipos += step;
        num += rem;
        if (num >= L) {
            num -= L;
            ipos++;
        }
        if (++row == L) row = 0;
    }
    p->ipos = ipos;
    p->num = num;
    p->row = row;
    return done;
}

#if CVBS_AVX2
CVBS_AVX2_TARGET static size_t cvbs_poly_run_avx2(cvbs_poly_t *p, int16_t *out, size_t cap) {
    const int taps = p->taps;
    const uint32_t L = p->L, step = p->M / p->L, rem = p->M % p->L;
    size_t ipos = p->ipos, done = 0;
    uint32_t num = p->num, row = p->row;
    while (ipos + (size_t)taps <= p->fill && done < cap) {
        const int16_t *x = p->buf + ipos, *h = p->coef + (size_t)row * (size_t)taps;
        __m256i a = _mm256_setzero_si256();
        for (int t = 0; t < taps; t += 16)
            a = _mm256_add_epi32(a, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i *)(x + t)),
                                                      _mm256_loadu_si256((const __m256i *)(h + t))));
        __m128i s4 = _mm_add_epi32(_mm256_castsi256_si128(a), _mm256_extracti128_si256(a, 1));
        s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0x4E));
        s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0xB1));
        out[done++] = cvbs_poly_round(_mm_cvtsi128_si32(s4));
        ipos += step;
        num += rem;
        if (num >= L) {
            num -= L;
            ipos++;
        }
        if (++row == L) row = 0;
    }
    p->ipos = ipos;
    p->num = num;
    p->row = row;
    return done;
}
#endif

// Streaming: every call takes the whole block and writes the outputs that
// are due. Latency taps / 2 input samples. False on allocation failure or a
// full output buffer (out_cap below count * L / M + 2).
static bool cvbs_poly_process(cvbs_poly_t *p, const int16_t *in, size_t count,
                              int16_t *out, size_t out_cap, size_t *out_count) {
    *out_count = 0;
    if (!p || !count) return p != NULL;
    const size_t lead = (size_t)(p->taps / 2 - 1);
    if (p->buf_cap < p->fill + count + lead + 1) {
        const size_t cap = p->fill + count + lead + 1 + (size_t)p->taps;
        int16_t *grown = (int16_t *)realloc(p->buf, cap * sizeof(int16_t));
        if (!grown) return false;
        p->buf = grown;
        p->buf_cap = cap;
    }
    if (!p->primed) {
        // A new stream: hold its first sample before it, so the filter
        // starts at the signal's level instead of stepping up from zero.
        for (size_t k = 0; k < lead; k++) p->buf[k] = in[0];
        p->fill = lead;
        p->ipos = 0;
        p->num = p->row = 0;
        p->primed = true;
    }
    memcpy(p->buf + p->fill, in, count * sizeof(int16_t));
    p->fill += count;
#if CVBS_AVX2
    *out_count = cvbs_vector_supported() ? cvbs_poly_run_avx2(p, out, out_cap)
                                         : cvbs_poly_run(p, out, out_cap);
#else
    *out_count = cvbs_poly_run(p, out, out_cap);
#endif
    const bool full = p->ipos + (size_t)p->taps <= p->fill;   // stopped on out_cap
    // Drop what no later output reads. M <= 8 L and taps >= 16 keep ipos
    // inside the window.
    const size_t drop = p->ipos < p->fill ? p->ipos : p->fill;
    memmove(p->buf, p->buf + drop, (p->fill - drop) * sizeof(int16_t));
    p->fill -= drop;
    p->ipos -= drop;
    return !full;
}

//=============================================================================
// Panel Interface (vtable) Implementation
//=============================================================================
typedef enum {
    VIDEO_PLUGIN_CVBS = 0,
    VIDEO_PLUGIN_TAPE_DECODE = 1,
    VIDEO_PLUGIN_VHS_FM = 2
} video_plugin_kind_t;

// A decoder plugin's input rate converter: the polyphase FIR when the rate
// pair reduces to a small ratio (cvbs_poly_create), else streaming soxr.
// The CVBS plugin decodes at a fixed rate just above 4x fsc
// (cvbs_panel_target_rate), Tape Decode at its tape family's rate
// (video_tape_target_rate).
typedef struct {
    cvbs_poly_t *poly;
    uint32_t in_rate;
    uint32_t out_rate;
    bool failed;
    bool stale;               // Skipped own resampling (cache hit): clear the resampler before resuming
    int16_t *scratch;         // The converted block
    size_t scratch_cap;
#if LIBSOXR_ENABLED
    soxr_t soxr;
    // FLOAT staging for the resampler output: soxr's INT16 output path
    // is NONDETERMINISTIC (its dither differs run to run on identical
    // input - measured on the MSYS2 build 2026-10-21, per-chunk checksums:
    // the decode outcome flipped 0 vs 282 accepted fields between runs),
    // so the resampler outputs FLOAT32 and the int16 conversion happens
    // here, deterministically (cvbs_resampler_block).
    float *f32;
    size_t f32_cap;
#endif
} cvbs_resampler_t;

typedef struct {
    cvbs_decoder_t decoder;
    cvbs_resampler_t rs;      // To the panel rate (video_cvbs_plugin_process)
    // Display backlog cuts (gui_cvbs_note_display_cut): the input still to
    // discard so the decoder sees the cut as a whole colour sequence.
    uint32_t cut_seq;
    bool cut_seq_synced;
    uint64_t cut_skip;
} video_cvbs_plugin_t;

typedef struct {
    cvbs_decoder_t decoder;
    cvbs_resampler_t rs;      // To the tape family's rate (video_tape_plugin_process)
    char active_profile[32];
    float active_frequency_mhz;
} video_tape_plugin_t;
typedef struct {
    vhs_fm_decoder_t decoder;
} video_vhs_fm_plugin_t;

typedef struct {
    video_cvbs_plugin_t cvbs;
    video_tape_plugin_t tape_decode;
    video_vhs_fm_plugin_t vhs_fm;
    atomic_int active_plugin;
    // Panel-wide chrome-hide shared by all three decoder modes (moved from
    // the VHS FM overlay): one flag + one double-click tracker, stored on
    // the panel itself so the hidden state survives decoder-mode cycling.
    struct {
        bool controls_hidden;      // Double-click toggles ALL overlay chrome.
        uint64_t last_click_ms;   // Double-click detection (ms + position).
        float last_click_x, last_click_y;
    } chrome;
} video_panel_state_t;

bool gui_video_panel_sync_source(const void *state, int *mode, int *lines_per_frame) {
    video_panel_state_t *p = (video_panel_state_t *)state;
    if (!p) return false;
    const int plugin = atomic_load(&p->active_plugin);
    int lines = 625;
    int m = GUI_FIELD_LOCATE_CVBS;
    if (plugin == VIDEO_PLUGIN_VHS_FM) {
        m = GUI_FIELD_LOCATE_FM;
        lines = p->vhs_fm.decoder.overlay.selected_system == 1 ? 525 : 625;
    } else if (plugin == VIDEO_PLUGIN_TAPE_DECODE) {
        m = GUI_FIELD_LOCATE_FM;
        lines = p->tape_decode.decoder.state.format == CVBS_FORMAT_NTSC ? 525 : 625;
    } else {
        lines = p->cvbs.decoder.state.format == CVBS_FORMAT_NTSC ? 525 : 625;
    }
    if (mode) *mode = m;
    if (lines_per_frame) *lines_per_frame = lines;
    return true;
}

static const char *video_plugin_name(video_plugin_kind_t plugin) {
    switch (plugin) {
        case VIDEO_PLUGIN_TAPE_DECODE: return "Tape Decode";
        case VIDEO_PLUGIN_VHS_FM:      return "RF Preview";
        case VIDEO_PLUGIN_CVBS:
        default:                       return "CVBS";
    }
}

// Tape Decode is hidden from the GUI until it works: set this to 1 to
// re-expose it in the Decoder cycle. All plugin code stays compiled (the
// vtable process/render paths and the mode's state remain); this is the
// single UI entry point - the Decoder button cycle - so gating it here
// makes the mode unreachable while keeping every line of the decoder.
#define VIDEO_TAPE_DECODE_UI_ENABLED 0

static inline video_plugin_kind_t video_panel_next_plugin(video_plugin_kind_t plugin) {
#if VIDEO_TAPE_DECODE_UI_ENABLED
    switch (plugin) {
        case VIDEO_PLUGIN_CVBS:        return VIDEO_PLUGIN_TAPE_DECODE;
        case VIDEO_PLUGIN_TAPE_DECODE: return VIDEO_PLUGIN_VHS_FM;
        case VIDEO_PLUGIN_VHS_FM:
        default:                       return VIDEO_PLUGIN_CVBS;
    }
#else
    switch (plugin) {
        case VIDEO_PLUGIN_CVBS:        return VIDEO_PLUGIN_VHS_FM;
        case VIDEO_PLUGIN_VHS_FM:
        default:                       return VIDEO_PLUGIN_CVBS;
    }
#endif
}

static inline cvbs_decoder_t *video_panel_decoder(video_panel_state_t *panel, video_plugin_kind_t plugin) {
    if (!panel) return NULL;
    if (plugin == VIDEO_PLUGIN_TAPE_DECODE) return &panel->tape_decode.decoder;
    if (plugin == VIDEO_PLUGIN_CVBS) return &panel->cvbs.decoder;
    return NULL;
}

static inline cvbs_decoder_t *video_panel_active_decoder(video_panel_state_t *panel) {
    if (!panel) return NULL;
    return video_panel_decoder(panel, panel->active_plugin);
}

// Persisted default system (0=PAL, 1=NTSC, 2=SECAM, 3=MESECAM):
// misrc_gui pushes the loaded app setting here once at startup
// (gui_cvbs_set_default_system) and every panel decoder is created in
// it. MESECAM is RF-only: the composite/tape decoders map it to SECAM at
// creation time (video_panel_init_decoder_common) while the RF preview
// keeps 3 = the MESECAM profile. The System dropdown's click handler
// writes the user's pick back to app->settings.video_system so the
// exit-time settings save persists it across launches (user request,
// real-GUI 2026-10-20: "the system config should be persistent based off
// what the user sets not just PAL always").
static int s_cvbs_default_system = 0;

void gui_cvbs_set_default_system(int system_select) {
    if (system_select >= 0 && system_select <= 3) {
        s_cvbs_default_system = system_select;
    }
}

static bool video_panel_init_decoder_common(cvbs_decoder_t *decoder,
                                            cvbs_decoder_mode_t mode,
                                            const char *trace_source) {
    if (!decoder) return false;
    if (!gui_cvbs_init(decoder)) return false;

    // CVBS opens with its OSD off (harrypm 2026-11-19); Tape Decode keeps Minimal.
    decoder->osd_mode = mode == CVBS_DECODER_MODE_CVBS ? CVBS_OSD_OFF : CVBS_OSD_MINIMAL;
    decoder->frame_view_mode = CVBS_FRAME_VIEW_ACTIVE;
    decoder->decoder_mode = mode;
    decoder->tape_format = CVBS_TAPE_FORMAT_VHS;
    decoder->tape_mode = CVBS_TAPE_MODE_SP;
    decoder->level_mode = CVBS_LEVEL_MODE_AUTO;
    // CVBS opens in Sync: Auto (harrypm 2026-11-19); Tape Decode keeps Fixed.
    decoder->sync_mode = mode == CVBS_DECODER_MODE_CVBS ? CVBS_SYNC_MODE_AUTO : CVBS_SYNC_MODE_FIXED;
    decoder->fixed_levels_valid = false;
    cvbs_reset_fixed_sync_lock(decoder);

    // Start in the USER'S persisted system pick, not hardcoded PAL (the
    // tape plugin's apply_runtime_args overrides its own decoder right
    // after this, so this only governs the CVBS-mode decoders). MESECAM
    // (3) is RF-only: the composite/tape side starts in SECAM (2).
    int composite_default = (s_cvbs_default_system == 3) ? 2 : s_cvbs_default_system;
    decoder->overlay.selected_system = composite_default;
    decoder->overlay.selected_tape_format = composite_default;  // 0=PAL, 1=NTSC, 2=SECAM
    decoder->overlay.system_dropdown_open = false;
    decoder->overlay.tape_dropdown_open = false;
    decoder->overlay.tape_format_dropdown_open = false;
    gui_cvbs_set_format(decoder, composite_default);
    cvbs_trace_mode_watch(decoder, trace_source);
    return true;
}

static bool video_cvbs_plugin_init(video_cvbs_plugin_t *plugin) {
    if (!plugin) return false;
    // The whole plugin, not only its decoder: the resampler members must
    // start empty (a harness plugin on the stack once reached the resampler
    // with garbage pointers: an access violation on the first block).
    memset(plugin, 0, sizeof(*plugin));
    return video_panel_init_decoder_common(&plugin->decoder, CVBS_DECODER_MODE_CVBS, "create_plugin_cvbs");
}

// Everything a resampler owns (either kind, and its scratch); leaves it
// empty, ready for cvbs_resampler_ensure.
static void cvbs_resampler_destroy(cvbs_resampler_t *rs) {
    if (!rs) return;
    cvbs_poly_destroy(rs->poly);
#if LIBSOXR_ENABLED
    if (rs->soxr) soxr_delete(rs->soxr);
    free(rs->f32);
#endif
    free(rs->scratch);
    memset(rs, 0, sizeof(*rs));
}

// Everything a CVBS plugin owns: its resampler and the decoder. The one
// teardown for every video_cvbs_plugin_t (panel, vector feed, harness), so
// a new member is freed in one place.
static void video_cvbs_plugin_destroy(video_cvbs_plugin_t *plugin) {
    if (!plugin) return;
    cvbs_resampler_destroy(&plugin->rs);
    gui_cvbs_cleanup(&plugin->decoder);
}

static bool video_vhs_fm_plugin_init(video_vhs_fm_plugin_t *plugin) {
    if (!plugin) return false;
    if (!gui_vhs_fm_init(&plugin->decoder)) return false;
    // Start in the generator's default system (0=PAL..3=MESECAM; Betamax
    // stays NTSC via set_format) instead of hardcoded PAL, so a panel
    // created after a Gen change - or at startup with a persisted
    // MESECAM pick - matches the live follow state.
    gui_vhs_fm_set_format(&plugin->decoder, s_cvbs_default_system);
    plugin->decoder.overlay.is_visible = false;
    plugin->decoder.overlay.dropdown_open = false;
    return true;
}

static const char *video_tape_profile_from_selection(const video_tape_plugin_t *plugin) {
    if (!plugin) return "PAL_VHS";
    const cvbs_decoder_t *decoder = &plugin->decoder;
    int system = decoder->overlay.selected_tape_format;  // 0=PAL 1=NTSC 2=SECAM
    cvbs_tape_format_t family = decoder->tape_format;
    cvbs_tape_mode_t mode = decoder->tape_mode;

    if (system == 1) { // NTSC
        switch (family) {
            case CVBS_TAPE_FORMAT_HI8:
                if (mode == CVBS_TAPE_MODE_LP) return "NTSC_HI8_LP";
                if (mode == CVBS_TAPE_MODE_ELP) return "NTSC_HI8_EP";
                return "NTSC_HI8";
            case CVBS_TAPE_FORMAT_VIDEO8:
                return "NTSC_VIDEO8";
            case CVBS_TAPE_FORMAT_SVHS:
                return "NTSC_SVHS";
            case CVBS_TAPE_FORMAT_BETAMAX:
                return "NTSC_BETAMAX";
            case CVBS_TAPE_FORMAT_UMATIC:
                return "NTSC_UMATIC";
            case CVBS_TAPE_FORMAT_VHS:
            default:
                if (mode == CVBS_TAPE_MODE_LP) return "NTSC_VHS_LP";
                if (mode == CVBS_TAPE_MODE_ELP) return "NTSC_VHS_EP";
                return "NTSC_VHS";
        }
    }

    if (system == 2) { // SECAM / MESECAM fallbacks
        if (family == CVBS_TAPE_FORMAT_VHS) {
            if (mode == CVBS_TAPE_MODE_LP) return "MESECAM_VHS_LP";
            if (mode == CVBS_TAPE_MODE_ELP) return "MESECAM_VHS_EP";
            return "MESECAM_VHS";
        }
        return "MESECAM_VHS";
    }

    // PAL
    switch (family) {
        case CVBS_TAPE_FORMAT_HI8:
            if (mode == CVBS_TAPE_MODE_LP) return "PAL_HI8_LP";
            if (mode == CVBS_TAPE_MODE_ELP) return "PAL_HI8_EP";
            return "PAL_HI8";
        case CVBS_TAPE_FORMAT_VIDEO8:
            return "PAL_VIDEO8";
        case CVBS_TAPE_FORMAT_SVHS:
            return "PAL_SVHS";
        case CVBS_TAPE_FORMAT_BETAMAX:
            return "PAL_BETAMAX";
        case CVBS_TAPE_FORMAT_UMATIC:
            return "PAL_UMATIC";
        case CVBS_TAPE_FORMAT_VHS:
        default:
            if (mode == CVBS_TAPE_MODE_LP) return "PAL_VHS_LP";
            if (mode == CVBS_TAPE_MODE_ELP) return "PAL_VHS_EP";
            return "PAL_VHS";
    }
}

static void video_tape_apply_runtime_args(video_tape_plugin_t *plugin, const char *source) {
    if (!plugin) return;
    cvbs_decoder_t *decoder = &plugin->decoder;
    int selected_format = decoder->overlay.selected_tape_format;
    if (selected_format < 0 || selected_format > 2) selected_format = 0;
    decoder->overlay.selected_tape_format = selected_format;

    // The system selector shares the tape format's 0=PAL/1=NTSC/2=SECAM
    // value space (the Tape-mode System dropdown syncs selected_tape_format
    // directly), so one mapping keeps both selectors and the decoder format
    // consistent - including SECAM, which the old 2-way system space
    // collapsed onto PAL.
    decoder->overlay.selected_system = selected_format;
    gui_cvbs_set_format(decoder, selected_format);

    const char *profile = video_tape_profile_from_selection(plugin);
    snprintf(plugin->active_profile, sizeof(plugin->active_profile), "%s", profile);
    plugin->active_frequency_mhz = 40.0f;
    bool ire0_adjust = (decoder->level_mode == CVBS_LEVEL_MODE_FIXED);
    const char *arg_ire0_adjust = ire0_adjust ? "--ire0-adjust" : "(disabled)";
    const char *system_name = (selected_format == 1) ? "NTSC"
                             : (selected_format == 2) ? "SECAM"
                             : "PAL";

    TraceLog(LOG_INFO,
             "TAPE DECODE ARGS: source=%s system=%s profile=%s frequency=%.1f input_format=s16le ire0_adjust=%d arg=%s",
             (source && source[0]) ? source : "unknown",
             system_name,
             plugin->active_profile,
             (double)plugin->active_frequency_mhz,
             ire0_adjust ? 1 : 0,
             arg_ire0_adjust);
}

static bool video_tape_plugin_init(video_tape_plugin_t *plugin) {
    if (!plugin) return false;
    // The whole plugin, as in video_cvbs_plugin_init: the resampler must
    // start empty.
    memset(plugin, 0, sizeof(*plugin));
    if (!video_panel_init_decoder_common(&plugin->decoder, CVBS_DECODER_MODE_TAPE, "create_plugin_tape_decode")) {
        return false;
    }
    plugin->active_profile[0] = '\0';
    plugin->active_frequency_mhz = 40.0f;
    video_tape_apply_runtime_args(plugin, "init");
    return true;
}

// The one teardown for a video_tape_plugin_t (panel, harness).
static void video_tape_plugin_destroy(video_tape_plugin_t *plugin) {
    if (!plugin) return;
    cvbs_resampler_destroy(&plugin->rs);
    gui_cvbs_cleanup(&plugin->decoder);
}

static void video_panel_close_all_dropdowns(video_panel_state_t *panel) {
    if (!panel) return;
    cvbs_decoder_t *cvbs = &panel->cvbs.decoder;
    cvbs_decoder_t *tape = &panel->tape_decode.decoder;
    vhs_fm_decoder_t *vhs = &panel->vhs_fm.decoder;
    cvbs->overlay.system_dropdown_open = false;
    cvbs->overlay.tape_dropdown_open = false;
    cvbs->overlay.tape_format_dropdown_open = false;
    tape->overlay.system_dropdown_open = false;
    tape->overlay.tape_dropdown_open = false;
    tape->overlay.tape_format_dropdown_open = false;
    vhs->overlay.dropdown_open = false;
    vhs->overlay.is_visible = false;
}

// Shared double-click chrome toggle (350 ms / 6 px, as first shipped in the
// VHS FM overlay, now panel-wide): every non-control click feeds this
// tracker; completing a double-click flips controls_hidden for ALL three
// decoder modes and closes any open dropdown so no stale options survive.
static bool video_panel_chrome_toggle_on_click(video_panel_state_t *panel, Vector2 mouse_pos) {
    if (!panel) return false;
    uint64_t now_ms = get_time_ms();
    bool double_click =
        panel->chrome.last_click_ms != 0 &&
        now_ms >= panel->chrome.last_click_ms &&
        now_ms - panel->chrome.last_click_ms <= 350 &&
        fabsf(mouse_pos.x - panel->chrome.last_click_x) <= 6.0f &&
        fabsf(mouse_pos.y - panel->chrome.last_click_y) <= 6.0f;
    panel->chrome.last_click_ms = now_ms;
    panel->chrome.last_click_x = mouse_pos.x;
    panel->chrome.last_click_y = mouse_pos.y;
    if (!double_click) return false;
    panel->chrome.controls_hidden = !panel->chrome.controls_hidden;
    video_panel_close_all_dropdowns(panel);
    panel->chrome.last_click_ms = 0;   // require two fresh clicks to toggle back
    return true;
}

static void video_detach_rf(vhs_fm_decoder_t *decoder);

static void video_panel_activate_plugin(video_panel_state_t *panel, video_plugin_kind_t plugin);

static int s_default_field_view = CVBS_FIELD_VIEW_FRAME;
// Frame (Active / Full) of new Video panels: Full by default (harrypm
// 2026-11-26); --video-frame active|full. A saved panel keeps its own.
static bool s_default_frame_full = true;

bool gui_video_apply_frame_arg(const char *value) {
    if (value && (strcmp(value, "active") == 0 || strcmp(value, "full") == 0)) {
        s_default_frame_full = strcmp(value, "full") == 0;
        fprintf(stderr, "[AUTO] --video-frame: %s\n", value);
        return true;
    }
    fprintf(stderr, "--video-frame: expected active|full (got '%s')\n", value ? value : "");
    return false;
}

bool gui_video_apply_field_view_arg(const char *value) {
    static const char *const names[3] = {"frame", "split", "field"};
    for (int i = 0; i < 3; i++) {
        if (value && strcmp(value, names[i]) == 0) {
            s_default_field_view = i;
            fprintf(stderr, "[AUTO] --video-fields: %s\n", names[i]);
            return true;
        }
    }
    fprintf(stderr, "--video-fields: expected frame|split|field (got '%s')\n", value ? value : "");
    return false;
}

int gui_video_panel_get_decoder(const void *state) {
    if (!state) return -1;
    return (int)atomic_load(&((const video_panel_state_t *)state)->active_plugin);
}

static const char *const s_video_sys_names[4] = { "pal", "ntsc", "secam", "mesecam" };
// The 8mm family's saved/launch token names its preset: video8 or hi8
// ("8mm" selects the family and keeps the preset).
static const char *const s_video_family_names[GUI_RF_FAMILY_COUNT] = { "vhs", "betamax", "laserdisc", "video8" };
static const char *video_family_token(int fam, int mm8_preset) {
    if (fam == GUI_RF_FAMILY_8MM)
        return mm8_preset == GUI_8MM_PRESET_HI8 ? "hi8" : mm8_preset == GUI_8MM_PRESET_VIDEO8 ? "video8" : "8mm";
    return fam >= 0 && fam < GUI_RF_FAMILY_COUNT ? s_video_family_names[fam] : "-";
}
static const char *const s_video_view_names[3] = { "frame", "split", "field" };
static const char *const s_video_decoder_names[3] = { "cvbs", "tape", "rf" };
static const char *const s_video_frame_names[2] = { "active", "full" };

static struct { int decoder, system, family, mm8_preset; bool set; } s_video_launch = { -1, -1, -1, -1, false };

bool gui_video_apply_decoder_arg(const char *value) {
    static const char *usage = "--video: expected comma-separated key=value pairs: decoder=cvbs|rf, "
                               "system=pal|ntsc|secam|mesecam, format=vhs|betamax|laserdisc|video8|hi8|8mm";
    const char *p = value;
    if (!p || !*p) goto bad;
    while (*p) {
        const char *comma = strchr(p, ',');
        const size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char kv[32];
        if (len == 0 || len >= sizeof(kv)) goto bad;
        memcpy(kv, p, len);
        kv[len] = 0;
        if (strcmp(kv, "decoder=cvbs") == 0) s_video_launch.decoder = VIDEO_PLUGIN_CVBS;
        else if (strcmp(kv, "decoder=rf") == 0) s_video_launch.decoder = VIDEO_PLUGIN_VHS_FM;
        else if (strcmp(kv, "system=pal") == 0) s_video_launch.system = 0;
        else if (strcmp(kv, "system=ntsc") == 0) s_video_launch.system = 1;
        else if (strcmp(kv, "system=secam") == 0) s_video_launch.system = 2;
        else if (strcmp(kv, "system=mesecam") == 0) s_video_launch.system = 3;
        else if (strcmp(kv, "format=vhs") == 0) s_video_launch.family = GUI_RF_FAMILY_VHS;
        else if (strcmp(kv, "format=betamax") == 0) s_video_launch.family = GUI_RF_FAMILY_BETAMAX;
        else if (strcmp(kv, "format=laserdisc") == 0) s_video_launch.family = GUI_RF_FAMILY_LASERDISC;
        else if (strcmp(kv, "format=video8") == 0) {
            s_video_launch.family = GUI_RF_FAMILY_8MM; s_video_launch.mm8_preset = GUI_8MM_PRESET_VIDEO8;
        } else if (strcmp(kv, "format=hi8") == 0) {
            s_video_launch.family = GUI_RF_FAMILY_8MM; s_video_launch.mm8_preset = GUI_8MM_PRESET_HI8;
        } else if (strcmp(kv, "format=8mm") == 0) s_video_launch.family = GUI_RF_FAMILY_8MM;
        else goto bad;
        p += len + (comma ? 1 : 0);
    }
    s_video_launch.set = true;
    fprintf(stderr, "[AUTO] --video: decoder=%d system=%d format=%d preset8mm=%d\n",
            s_video_launch.decoder, s_video_launch.system, s_video_launch.family,
            s_video_launch.mm8_preset);
    return true;
bad:
    fprintf(stderr, "%s (got '%s')\n", usage, value ? value : "");
    return false;
}

bool gui_video_launch_decoder_given(void) {
    return s_video_launch.set && s_video_launch.decoder >= 0;
}

void gui_video_panel_apply_launch(void *state) {
    if (!state || !s_video_launch.set) return;
    video_panel_state_t *panel = (video_panel_state_t *)state;
    const int d = s_video_launch.decoder >= 0 ? s_video_launch.decoder : (int)atomic_load(&panel->active_plugin);
    const int sys = s_video_launch.system == 3 && d != VIDEO_PLUGIN_VHS_FM ? 2 : s_video_launch.system;
    const int fam = d == VIDEO_PLUGIN_VHS_FM ? s_video_launch.family : -1;
    char spec[64];
    snprintf(spec, sizeof(spec), "%s:%s:%s", s_video_decoder_names[d],
             sys >= 0 ? s_video_sys_names[sys] : "-", video_family_token(fam, s_video_launch.mm8_preset));
    (void)gui_video_panel_restore(panel, spec, strlen(spec));
    fprintf(stderr, "[AUTO] Video panel: %s\n", spec);
}


void gui_video_panel_describe(const void *state, char *buf, size_t size) {
    if (!buf || size == 0) return;
    buf[0] = '\0';
    if (!state) return;
    const video_panel_state_t *panel = (const video_panel_state_t *)state;
    int d = (int)atomic_load(&panel->active_plugin);
    if (d < 0 || d > 2) d = 0;
    if (d == VIDEO_PLUGIN_VHS_FM) {
        const vhs_fm_decoder_t *v = &panel->vhs_fm.decoder;
        int sys = v->overlay.selected_system, fam = (int)v->overlay.selected_tape, view = v->overlay.field_view;
        snprintf(buf, size, "rf:%s:%s:%s:%s", s_video_sys_names[sys >= 0 && sys <= 3 ? sys : 0],
                 video_family_token(fam >= 0 && fam < GUI_RF_FAMILY_COUNT ? fam : 0,
                                    (int)v->overlay.mm8_preset),
                 s_video_view_names[view >= 0 && view <= 2 ? view : 0],
                 s_video_frame_names[v->overlay.frame_mode == 1 ? 1 : 0]);
    } else {
        const cvbs_decoder_t *c = d == VIDEO_PLUGIN_TAPE_DECODE ? &panel->tape_decode.decoder : &panel->cvbs.decoder;
        int sys = c->overlay.selected_system, view = c->field_view;
        snprintf(buf, size, "%s:%s:-:%s:%s", s_video_decoder_names[d], s_video_sys_names[sys >= 0 && sys <= 2 ? sys : 0],
                 s_video_view_names[view >= 0 && view <= 2 ? view : 0],
                 s_video_frame_names[c->frame_view_mode == CVBS_FRAME_VIEW_FULL ? 1 : 0]);
    }
}

static int video_spec_lookup(const char *tok, size_t len, const char *const *names, int count) {
    for (int i = 0; i < count; i++)
        if (strlen(names[i]) == len && strncmp(tok, names[i], len) == 0) return i;
    return -1;
}

bool gui_video_panel_restore(void *state, const char *spec, size_t len) {
    if (!state || !spec) return false;
    video_panel_state_t *panel = (video_panel_state_t *)state;
    const char *tok[5] = {0};
    size_t tl[5] = {0};
    int n = 0;
    for (size_t i = 0, b = 0; i <= len && n < 5; i++) {
        if (i == len || spec[i] == ':') { tok[n] = spec + b; tl[n] = i - b; n++; b = i + 1; }
    }
    const int d = n > 0 ? video_spec_lookup(tok[0], tl[0], s_video_decoder_names, 3) : -1;
    if (d < 0) return false;
    video_panel_activate_plugin(panel, (video_plugin_kind_t)d);
    const int sys = n > 1 ? video_spec_lookup(tok[1], tl[1], s_video_sys_names, 4) : -1;
    int fam = n > 2 ? video_spec_lookup(tok[2], tl[2], s_video_family_names, GUI_RF_FAMILY_COUNT) : -1;
    int mm8 = fam == GUI_RF_FAMILY_8MM ? GUI_8MM_PRESET_VIDEO8 : -1;
    if (fam < 0 && n > 2 && tl[2] == 3 && strncmp(tok[2], "hi8", 3) == 0) {
        fam = GUI_RF_FAMILY_8MM; mm8 = GUI_8MM_PRESET_HI8;
    } else if (fam < 0 && n > 2 && tl[2] == 3 && strncmp(tok[2], "8mm", 3) == 0) {
        fam = GUI_RF_FAMILY_8MM;
    }
    const int view = n > 3 ? video_spec_lookup(tok[3], tl[3], s_video_view_names, 3) : -1;
    const int frame = n > 4 ? video_spec_lookup(tok[4], tl[4], s_video_frame_names, 2) : -1;
    if (d == VIDEO_PLUGIN_VHS_FM) {
        vhs_fm_decoder_t *v = &panel->vhs_fm.decoder;
        if (fam >= 0) v->overlay.selected_tape = (gui_rf_family_t)fam;
        if (mm8 >= 0) gui_vhs_fm_set_8mm_preset(v, mm8);
        if (sys >= 0 || fam >= 0) gui_vhs_fm_set_format(v, sys >= 0 ? sys : v->overlay.selected_system);
        if (view >= 0) v->overlay.field_view = view;
        if (frame >= 0) gui_vhs_fm_set_frame_mode(v, frame);
    } else if (d == VIDEO_PLUGIN_TAPE_DECODE) {
        cvbs_decoder_t *c = &panel->tape_decode.decoder;
        if (sys >= 0 && sys <= 2) {
            c->overlay.selected_system = sys;
            c->overlay.selected_tape_format = sys;
            video_tape_apply_runtime_args(&panel->tape_decode, "saved_panels");
        }
        if (view >= 0) c->field_view = view;
        if (frame >= 0) gui_cvbs_set_frame_view_mode(c, frame ? CVBS_FRAME_VIEW_FULL : CVBS_FRAME_VIEW_ACTIVE);
    } else {
        cvbs_decoder_t *c = &panel->cvbs.decoder;
        if (sys >= 0 && sys <= 2) {
            c->overlay.selected_system = sys;
            gui_cvbs_set_format(c, sys);
        }
        if (view >= 0) c->field_view = view;
        if (frame >= 0) gui_cvbs_set_frame_view_mode(c, frame ? CVBS_FRAME_VIEW_FULL : CVBS_FRAME_VIEW_ACTIVE);
    }
    return true;
}

void gui_video_panel_set_decoder(void *state, int decoder) {
    if (!state || decoder < VIDEO_PLUGIN_CVBS || decoder > VIDEO_PLUGIN_VHS_FM) return;
    video_panel_activate_plugin((video_panel_state_t *)state, (video_plugin_kind_t)decoder);
}

static void video_panel_activate_plugin(video_panel_state_t *panel, video_plugin_kind_t plugin) {
    if (!panel) return;
    if (atomic_load(&panel->active_plugin) == (int)plugin) return;
    video_plugin_kind_t old_plugin = atomic_load(&panel->active_plugin);
    if (old_plugin == VIDEO_PLUGIN_VHS_FM) video_detach_rf(&panel->vhs_fm.decoder);
    video_panel_close_all_dropdowns(panel);
    gui_vhs_fm_reset(&panel->vhs_fm.decoder);
    panel->active_plugin = plugin;
    TraceLog(LOG_INFO,
             "VIDEO DECODER SWITCH: old=%s new=%s",
             video_plugin_name(old_plugin),
             video_plugin_name(panel->active_plugin));
}

//-----------------------------------------------------------------------------
// Lifecycle Functions
//-----------------------------------------------------------------------------

// UI reference counts own pooled worker lifetime. The producer only loads
// published workers under reader registration and never waits for the UI.
static _Atomic(gui_rf_preview_worker_t *) s_rf_routes[2][GUI_RF_PROFILE_COUNT];
static unsigned s_rf_references[2][GUI_RF_PROFILE_COUNT];
static vhs_fm_decoder_t *s_rf_bindings[2*PANEL_SLOT_MAX];   /* ch*PANEL_SLOT_MAX + slot */
static gui_rf_preview_worker_t *s_rf_audio_source;
static bool s_rf_audio_audible;
// Hi-Fi on CH3/4 hooks (set once at startup, before capture threads run).
static gui_video_rf_tap_fn s_rf_tap;
static gui_video_radio_tap_fn volatile s_radio_tap;   // Radio panel feed (gui_demod.c)
// Scopes on the RF Preview output (gui_rf_scopes.c): the channel's sink while used.
static const gui_rf_scope_sink_t *(*s_rf_scope_provider)(int channel);
static gui_rf_preview_worker_t *(*s_rf_monitor_override)(gui_app_t *app);
// Paused field / frame steps (gui_playback.c holds the picture until the
// decoder has decoded the step's lead-in): per channel, the stream epoch and
// end of the last RF block fed (extraction thread), and whether a bound RF
// Preview worker still has input to decode (main thread, once per frame:
// 0 = no RF Preview on the channel, 1 = idle, 2 = decoding).
static atomic_uint_fast64_t s_rf_fed_epoch[2], s_rf_fed_end[2];
static atomic_int s_rf_decode_state[2];
// The paused playhead (file samples + 1; 0 = none) whose picture a channel's
// RF Preview panel last showed from the worker's step history: that step
// has landed on screen whatever its lead-in is still doing.
static atomic_uint_fast64_t s_rf_step_shown[2];
static void video_rf_audio(void *context, const float *stereo, size_t frames, uint64_t end_sample) {
    if (!stereo || !frames) {
        gui_audio_reset_hifi(context);
    } else if (gui_rf_preview_worker_audio_is_ld(context)) {
        gui_audio_push_ld(context, stereo, frames, end_sample,
                          gui_rf_preview_worker_audio_is_current);
    } else {
        gui_audio_push_rf_checked(context, stereo, frames, end_sample,
                                  gui_rf_preview_worker_audio_is_current);
    }
}
static atomic_uint s_rf_route_readers;
static atomic_bool s_rf_pressure_paused;
static bool s_rf_input_supported = true; // The active RF producer owns this.
static gui_rf_preview_pressure_t s_rf_pressure;
/* Only workers in the s_rf_routes table are (re)enabled by the per-route
 * loop in gui_video_update_rf_routes. The gui_hifi34 override worker is
 * NOT in it: its lifetime and audio enable are owned by gui_hifi34.c
 * (enabled at creation, disabled+destroyed in hifi34_stop_channel).
 * Disabling it as the OUTGOING monitor source on a CH1/2 <-> CH3/4 (or
 * Audio Mon) cycle killed the whole Hi-Fi decode - nothing here re-enabled
 * it and the HiFi panel shares the audio path (2026-12-12 regression). */
static bool rf_routes_own_worker(const gui_rf_preview_worker_t *w) {
    for (int ch = 0; ch < 2; ch++)
        for (int p = 0; p < GUI_RF_PROFILE_COUNT; p++)
            if (atomic_load(&s_rf_routes[ch][p]) == w) return true;
    return false;
}

static void video_detach_rf(vhs_fm_decoder_t *decoder) {
    if (!decoder || !decoder->worker) return;
    int ch=decoder->bound_channel, sys=decoder->bound_profile;
    if (ch>=0 && ch<2 && sys>=0 && sys<GUI_RF_PROFILE_COUNT && s_rf_references[ch][sys]) {
        if (--s_rf_references[ch][sys]==0) {
            gui_rf_preview_worker_t *worker=atomic_exchange(&s_rf_routes[ch][sys],NULL);
            if (s_rf_audio_source == worker) {
                gui_rf_preview_worker_set_audio_enabled(worker,false);
                gui_audio_set_hifi_source(NULL);
                s_rf_audio_source = NULL;
                s_rf_audio_audible = false;
            }
            while (atomic_load(&s_rf_route_readers)) thrd_sleep_ms(1);
            gui_rf_preview_worker_destroy(worker);
        }
    }
    for (int i=0;i<2*PANEL_SLOT_MAX;++i) if (s_rf_bindings[i]==decoder) s_rf_bindings[i]=NULL;
    gui_vhs_fm_bind_worker(decoder,NULL);
    decoder->bound_channel=-1;
}
static vhs_fm_decoder_t *video_config_rf(panel_view_type_t view, void *state) {
    if (view!=PANEL_VIEW_CVBS || !state) return NULL;
    video_panel_state_t *panel=state;
    return atomic_load(&panel->active_plugin)==VIDEO_PLUGIN_VHS_FM ? &panel->vhs_fm.decoder : NULL;
}
// Shared CPU budget values (percent of one logical core). Above one core,
// bounded DSP lanes may run concurrently within the aggregate allowance.
static int vhs_budget_clamp(int percent) {
    switch (percent) {
        case 50: case 75: case 100: case 150: case 200: case 300:
            return percent;
        default:
            return 100;
    }
}
static int vhs_budget_next(int percent) {
    if (percent < 50) return 50;
    if (percent < 75) return 75;
    if (percent < 100) return 100;
    if (percent < 150) return 150;
    if (percent < 200) return 200;
    if (percent < 300) return 300;
    return 50;
}
void gui_video_update_rf_routes(gui_app_t *app) {
    if (!app) return;
    int budget=vhs_budget_clamp(app->settings.rf_preview_budget_percent);
    static int applied_budget;
    if (budget!=applied_budget) {
        gui_rf_preview_worker_set_budget(budget/100.0);
        applied_budget=budget;
    }
    channel_panel_config_t *configs[2]={&app->panel_config_a,&app->panel_config_b};
    vhs_fm_decoder_t *desired[2*PANEL_SLOT_MAX]={0};
    for (int ch=0;ch<2;++ch)
        for (int s=0;s<panel_slot_count(configs[ch]);++s)
            desired[ch*PANEL_SLOT_MAX+s]=video_config_rf(panel_slot_view(configs[ch],s),panel_slot_state(configs[ch],s));
    for (int i=0;i<2*PANEL_SLOT_MAX;++i) {
        vhs_fm_decoder_t *old=s_rf_bindings[i];
        if (!old) continue;
        bool present=false;
        for (int j=0;j<2*PANEL_SLOT_MAX;++j) if (desired[j]==old) present=true;
        if (!present) video_detach_rf(old);
    }
    memset(s_rf_bindings,0,sizeof(s_rf_bindings));
    for (int i=0;i<2*PANEL_SLOT_MAX;++i) {
        vhs_fm_decoder_t *decoder=desired[i];
        if (!decoder) continue;
        int ch=i/PANEL_SLOT_MAX, sys=(int)gui_vhs_fm_get_profile(decoder);
        if (decoder->worker && (decoder->bound_channel!=ch || decoder->bound_profile!=sys))
            video_detach_rf(decoder);
        if (!decoder->worker) {
            gui_rf_preview_worker_t *worker=atomic_load(&s_rf_routes[ch][sys]);
            bool created=worker==NULL;
            if (created) {
                worker=gui_rf_preview_worker_create_profile((gui_rf_profile_t)sys);
                if (worker) {
                    gui_rf_preview_worker_set_audio_callback(worker, video_rf_audio, worker);
                    gui_rf_preview_worker_set_audio_enabled(worker,false);
                }
            }
            if (!worker) continue;
            if (!gui_vhs_fm_bind_worker(decoder,worker)) {
                if (created) gui_rf_preview_worker_destroy(worker);
                continue;
            }
            decoder->bound_channel=ch; decoder->bound_profile=sys;
            decoder->bound_system=gui_rf_profile_format((gui_rf_profile_t)sys)==GUI_RF_NTSC;
            s_rf_references[ch][sys]++;
            gui_rf_preview_worker_set_paused(worker,atomic_load(&s_rf_pressure_paused));
            if (created) atomic_store(&s_rf_routes[ch][sys],worker);
        }
        s_rf_bindings[i]=decoder;
    }
    // Scope feed: the channel's first RF Video panel's worker gets the
    // channel's sink while a Vectorscope / WFM there uses it; every other
    // worker none (re-set each frame: cheap, and survives worker swaps).
    for (int ch=0; ch<2; ++ch) {
        const gui_rf_scope_sink_t *sink = s_rf_scope_provider ? s_rf_scope_provider(ch) : NULL;
        gui_rf_preview_worker_t *chosen = NULL;
        for (int i=ch*PANEL_SLOT_MAX; i<(ch+1)*PANEL_SLOT_MAX && !chosen; ++i)
            if (desired[i] && desired[i]->worker) chosen = desired[i]->worker;
        for (int sys=0; sys<GUI_RF_PROFILE_COUNT; ++sys) {
            gui_rf_preview_worker_t *worker = atomic_load(&s_rf_routes[ch][sys]);
            if (worker) gui_rf_preview_worker_set_scope_sink(worker, worker == chosen ? sink : NULL);
        }
    }
    // Step history: kept while a file plays, emptied when the file changes.
    {
        static bool was_playback;
        static char history_file[2][sizeof(app->settings.playback_file_a)];
        const bool playback = gui_playback_is_running(app);
        for (int ch=0; ch<2; ++ch) {
            const char *path = ch ? app->settings.playback_file_b : app->settings.playback_file_a;
            const bool changed = playback && (!was_playback || strcmp(path, history_file[ch]) != 0);
            if (changed) snprintf(history_file[ch], sizeof(history_file[ch]), "%s", path);
            for (int i=ch*PANEL_SLOT_MAX; i<(ch+1)*PANEL_SLOT_MAX; ++i) {
                if (!desired[i] || !desired[i]->worker) continue;
                gui_rf_preview_worker_set_step_history(desired[i]->worker, playback);
                if (changed) gui_rf_preview_worker_clear_step_history(desired[i]->worker);
            }
            if (changed || !playback) atomic_store(&s_rf_step_shown[ch], 0);
        }
        was_playback = playback;
    }
    for (int ch=0; ch<2; ++ch) {
        int state = 0;
        for (int i=ch*PANEL_SLOT_MAX; i<(ch+1)*PANEL_SLOT_MAX; ++i) {
            if (!desired[i] || !desired[i]->worker) continue;
            if (!gui_rf_preview_worker_wait_idle(desired[i]->worker, 0)) state = 2;
            else if (state == 0) state = 1;
        }
        atomic_store(&s_rf_decode_state[ch], state);
    }
    // Prefer the first playing RF audio panel (A before B). If all candidates
    // are paused, keep the first selected so monitoring stays on the RF route.
    const bool file_playback = gui_playback_is_running(app);
    const bool can_drain_ld = file_playback && !gui_audio_rf_output_unavailable();
    const bool rtl_input = atomic_load(&app->rf_source_is_rtlsdr);
    const uint32_t rtl_center_hz = (uint32_t)atomic_load(&app->rf_source_rtlsdr_tuning);
    const uint32_t rtl_rate_hz = (uint32_t)atomic_load(&app->sample_rate);
    struct {
        playback_rf_end_t state;
        uint64_t token;
        unsigned panels;
        bool video_done;
    } tails[2] = {0};
    unsigned ld_video_channels = 0;
    if (file_playback) {
        for (int i = 0; i < 2*PANEL_SLOT_MAX; ++i) {
            if (!desired[i] || !desired[i]->worker) continue;
            gui_rf_profile_t profile = gui_vhs_fm_get_profile(desired[i]);
            int channel = i / PANEL_SLOT_MAX;
            unsigned bit = 1u << channel;
            if (!gui_rf_profile_is_laserdisc(profile) ||
                !gui_rf_preview_worker_rate_supported(profile, atomic_load(&app->rf_source_rate_hz[channel])))
                continue;
            tails[channel].panels |= 1u << i;
            if (!(ld_video_channels & bit)) {
                tails[channel].state = gui_playback_get_channel_rf_end(app, channel, &tails[channel].token);
                tails[channel].video_done = true;
                ld_video_channels |= bit;
            } else {
                // Panels of one channel can share a worker (split / quad).
                bool shared = false;
                for (int j = channel * PANEL_SLOT_MAX; j < i && !shared; ++j)
                    shared = desired[j] && desired[j]->worker == desired[i]->worker;
                if (shared) continue;
            }
            if (tails[channel].state == PLAYBACK_RF_END_READY &&
                !gui_rf_preview_worker_finish_ld_video(desired[i]->worker))
                tails[channel].video_done = false;
        }
        gui_playback_set_ld_video_channels(app, ld_video_channels);
    }

    gui_rf_preview_worker_t *previous_audio = s_rf_audio_source;
    int audio_panel = -1, audio_tail_channel = -1;
    bool audio_paused = false, audio_tail_done = false;
    for (int i=0; i<2*PANEL_SLOT_MAX; ++i) {
        if (!desired[i] || !desired[i]->worker) continue;
        gui_rf_profile_t profile = gui_vhs_fm_get_profile(desired[i]);
        if (!gui_rf_profile_has_audio(profile)) continue;
        if (rtl_input && (!gui_rf_profile_is_audio_only(profile) || !rtl_center_hz ||
            !gui_vhs_hifi_iq_supported(gui_rf_profile_format(profile), rtl_rate_hz, rtl_center_hz))) continue;
        int channel = i / PANEL_SLOT_MAX;
        if (file_playback &&
            !gui_rf_preview_worker_rate_supported(profile, atomic_load(&app->rf_source_rate_hz[channel]))) continue;
        bool paused = file_playback && gui_playback_is_channel_paused(app, channel);
        if (can_drain_ld && s_rf_audio_audible && app->settings.audio_monitor_playback &&
            desired[i]->worker == previous_audio && gui_rf_profile_is_laserdisc(profile) &&
            tails[channel].state != PLAYBACK_RF_END_NONE) {
            audio_tail_channel = channel;
            audio_tail_done = tails[channel].state == PLAYBACK_RF_END_READY &&
                gui_rf_preview_worker_finish_ld_audio(previous_audio) &&
                gui_audio_finish_rf_source(previous_audio);
            // Finish the already audible tail before a higher-priority panel
            // can replace its monitor source and invalidate queued PCM.
            if (!audio_tail_done) {
                audio_panel = i;
                audio_paused = false;
                break;
            }
        }
        if (audio_panel >= 0 && (paused || !audio_paused)) continue;
        audio_panel = i;
        audio_paused = paused;
    }

    gui_rf_preview_worker_t *audio_source = NULL;
    bool burst_audio = false;
    bool ld_source = false, track_changed = false;
    if (audio_panel >= 0) {
        vhs_fm_decoder_t *selected = desired[audio_panel];
        audio_source = selected->worker;
        gui_rf_profile_t profile = gui_vhs_fm_get_profile(selected);
        if (gui_rf_profile_is_laserdisc(profile)) {
            ld_source = true;
            gui_rf_ld_audio_t mode = selected->overlay.ld_audio;
            if (mode == GUI_RF_LD_AUDIO_AC3 && profile == GUI_RF_PROFILE_PAL_LASERDISC)
                mode = GUI_RF_LD_AUDIO_ANALOG;
            track_changed = gui_rf_preview_worker_set_ld_audio(audio_source, mode);
            burst_audio = mode == GUI_RF_LD_AUDIO_AC3;
            for (int j=audio_panel+1; j<2*PANEL_SLOT_MAX; ++j)
                if (desired[j] && desired[j]->worker==audio_source)
                    desired[j]->overlay.ld_audio=selected->overlay.ld_audio;
        }
    }
    // Hi-Fi on CH3/4 (gui_hifi34.c): while CH3/4 is the monitor pair and
    // Hi-Fi owns it, its worker is the monitor source instead of a panel's.
    gui_rf_preview_worker_t *hifi34 = s_rf_monitor_override ? s_rf_monitor_override(app) : NULL;
    if (hifi34) {
        audio_source = hifi34;
        burst_audio = false;
        ld_source = false;
        audio_paused = false;
    }
    // Decoded audio is monitored on CH3/4 only (harrypm 2026-12-04): with
    // CH1/2 picked no decoder is the monitor source, so Audio Mon plays the
    // device's CH1/2 and no decoder spends time on audio.
    if (!app->settings.audio_monitor_ch34) {
        audio_source = NULL;
        burst_audio = false;
        ld_source = false;
        audio_paused = false;
    }
    // A replacement worker or track must not inherit an older tail on the same channel.
    if (file_playback && (!s_rf_audio_source || audio_source != s_rf_audio_source || track_changed))
        gui_playback_set_ld_audio_channel(app, -1);
    if (audio_source != s_rf_audio_source) {
        if (s_rf_audio_source && rf_routes_own_worker(s_rf_audio_source))
            gui_rf_preview_worker_set_audio_enabled(s_rf_audio_source,false);
        s_rf_audio_source=audio_source;
    }
    bool audible=audio_source && app->is_capturing && app->settings.audio_monitor_playback && !audio_paused;
    s_rf_audio_audible = audible;
    if (file_playback)
        gui_playback_set_ld_audio_channel(app, can_drain_ld && audible && ld_source ? audio_panel / PANEL_SLOT_MAX : -1);
    const bool ld_playback = ld_source && audible && file_playback;
    const bool ld_sync = ld_playback && gui_playback_get_speed(app) == PLAYBACK_SPEED_1X;
    gui_audio_rf_mode_t audio_mode = ld_sync ? GUI_AUDIO_RF_LD_TIMED :
                                     ld_playback ? GUI_AUDIO_RF_LD : GUI_AUDIO_RF_HIFI;
    gui_audio_set_rf_source(audio_source, burst_audio, audio_mode);
    if (track_changed) gui_audio_reset_hifi(audio_source);
    // Decode audio only for the selected, audible source.
    for (int ch=0;ch<2;++ch) for (int profile=0;profile<GUI_RF_PROFILE_COUNT;++profile) {
        if (!gui_rf_profile_has_audio((gui_rf_profile_t)profile)) continue;
        gui_rf_preview_worker_t *worker=atomic_load(&s_rf_routes[ch][profile]);
        if (!worker) continue;
        bool selected = worker == audio_source;
        if (gui_rf_profile_is_laserdisc((gui_rf_profile_t)profile))
            gui_rf_preview_worker_set_ld_sync(worker, ld_sync && selected);
        gui_rf_preview_worker_set_audio_enabled(worker, audible && selected);
    }
    for (int channel = 0; channel < 2; ++channel) {
        if (tails[channel].state == PLAYBACK_RF_END_READY && tails[channel].video_done &&
            (audio_tail_channel != channel || audio_tail_done || !audible ||
             audio_source != previous_audio || track_changed)) {
            for (int i = channel * PANEL_SLOT_MAX; i < (channel + 1) * PANEL_SLOT_MAX; ++i) {
                if (tails[channel].panels & (1u << i))
                    gui_vhs_fm_latch_ld_tail(desired[i]);
            }
            gui_playback_finish_ld_tail(app, channel, tails[channel].token);
        }
    }
}
static unsigned video_buffer_percent(gui_app_t *app, buffer_id_t id) {
    if (!app->buffers.initialized[id] || !app->buffers.buffers[id].buffer_size) return 0;
    uint64_t read=atomic_load(&app->buffers.stats[id].bytes_read);
    uint64_t written=atomic_load(&app->buffers.stats[id].bytes_written);
    return gui_rf_preview_pressure_fill_percent(written,read,app->buffers.buffers[id].buffer_size);
}
static void video_submit_rf(gui_app_t *app, const int16_t *samples_a, const int16_t *samples_b,
                            size_t count_a, size_t count_b, const gui_rf_block_info_t info[2],
                            bool input_supported, const uint8_t *iq) {
    if (!app || !info) return;
    unsigned raw=video_buffer_percent(app,BUF_CAPTURE_RF), record=0;
    // Keep the drop snapshot independent of recording toggles: re-enabling a
    // recording must not count its previous session history as a new drop.
    uint64_t drops=atomic_load(&app->buffers.stats[BUF_CAPTURE_RF].write_drops) +
                   atomic_load(&app->buffers.stats[BUF_RECORD_A].write_drops) +
                   atomic_load(&app->buffers.stats[BUF_RECORD_B].write_drops);
    if (gui_record_rtlsdr_active()) {
        record=video_buffer_percent(app,BUF_RECORD_A);
    } else if (app->is_recording) {
        for (int ch=0;ch<2;++ch) {
            if (!(ch ? app->settings.capture_b : app->settings.capture_a)) continue;
            buffer_id_t id=ch ? BUF_RECORD_B : BUF_RECORD_A;
            unsigned fill=video_buffer_percent(app,id);
            if (fill>record) record=fill;
        }
    }
    bool paused=gui_rf_preview_pressure_update(&s_rf_pressure,get_time_ms(),raw,record,drops,app->is_capturing);
    atomic_store(&s_rf_pressure_paused,paused);
    const int16_t *samples[2]={samples_a,samples_b};
    size_t counts[2]={count_a,count_b};
    bool support_changed=s_rf_input_supported!=input_supported;
    s_rf_input_supported=input_supported;
    atomic_fetch_add(&s_rf_route_readers,1);
    for (int ch=0;ch<2;++ch) for (int sys=0;sys<GUI_RF_PROFILE_COUNT;++sys) {
        gui_rf_preview_worker_t *worker=atomic_load(&s_rf_routes[ch][sys]);
        if (!worker) continue;
        gui_rf_preview_worker_set_paused(worker,paused);
        const bool have_input = input_supported && (iq || samples[ch]) && counts[ch];
        const bool ld_boundary = info[ch].discontinuity &&
            gui_rf_profile_is_laserdisc((gui_rf_profile_t)sys);
        if (support_changed || (info[ch].discontinuity && !counts[ch]) ||
            (ld_boundary && !have_input))
            gui_rf_preview_worker_reset(worker);
        if (have_input && iq) {
            gui_rf_preview_worker_submit_iq(worker, iq, counts[ch], &info[ch],
                info[ch].discontinuity ? gui_audio_reset_hifi : NULL);
        } else if (have_input) {
            gui_rf_preview_worker_submit_with_audio_reset(worker, samples[ch], counts[ch],
                &info[ch], ld_boundary ? gui_audio_reset_hifi : NULL);
        } else if (ld_boundary) {
            gui_audio_reset_hifi(worker);
        }
    }
    atomic_fetch_sub(&s_rf_route_readers,1);
}
void gui_video_submit_rf(gui_app_t *app, const int16_t *samples_a, const int16_t *samples_b,
                         size_t count_a, size_t count_b, const gui_rf_block_info_t info[2],
                         bool input_supported) {
    /* The RTL-SDR producer supplies original I/Q independently of channel mapping. */
    if (!app || atomic_load(&app->rf_source_is_rtlsdr)) return;
    // Input past the paused playhead (look-ahead) is for the RF Preview
    // workers only: the Radio and the Hi-Fi decoder do not follow it.
    const bool ahead = info && (count_a || count_b) &&
        (!count_a || (info[0].preview_only && info[0].step_ahead)) &&
        (!count_b || (info[1].preview_only && info[1].step_ahead));
    if (s_radio_tap && !ahead) s_radio_tap(app, samples_a, samples_b, count_a, count_b, NULL, 0, info);
    if (s_rf_tap && !ahead) s_rf_tap(app, samples_a, samples_b, count_a, count_b, info, input_supported);
    video_submit_rf(app, samples_a, samples_b, count_a, count_b, info, input_supported, NULL);
    // After the submit, so "fed" never runs ahead of the worker's queue.
    const size_t counts[2] = { count_a, count_b };
    for (int ch = 0; info && ch < 2; ++ch) {
        if (!counts[ch]) continue;
        atomic_store(&s_rf_fed_end[ch], info[ch].start_sample + counts[ch]);
        atomic_store(&s_rf_fed_epoch[ch], info[ch].epoch);
    }
}

// Look-ahead (gui_playback_set_step_ahead_query; playback thread): how many
// source samples past the paused playhead to feed the channel's RF Preview
// workers so that a step forward finds its picture kept. 0 when no worker
// keeps pictures there or enough are kept already.
#define RF_STEP_AHEAD_FRAMES 12u   /* pre-decoded past the playhead ... */
#define RF_STEP_AHEAD_MIN 6u       /* ... when fewer than this are kept there */
uint64_t gui_video_rf_step_ahead(int channel, uint64_t cue_sample, uint32_t rate_hz) {
    if (channel < 0 || channel > 1 || !rate_hz) return 0;
    uint64_t want = 0;
    const uint64_t at = (cue_sample / rate_hz) * GUI_RF_DECODE_RATE_HZ +
                        (cue_sample % rate_hz) * GUI_RF_DECODE_RATE_HZ / rate_hz;
    atomic_fetch_add(&s_rf_route_readers, 1);
    for (int sys = 0; sys < GUI_RF_PROFILE_COUNT; ++sys) {
        gui_rf_preview_worker_t *worker = atomic_load(&s_rf_routes[channel][sys]);
        if (!worker || gui_rf_profile_is_laserdisc((gui_rf_profile_t)sys) ||
            gui_rf_profile_is_audio_only((gui_rf_profile_t)sys)) continue;
        const uint64_t frame = gui_rf_profile_format((gui_rf_profile_t)sys) == GUI_RF_NTSC
            ? GUI_RF_DECODE_RATE_HZ / 30000u * 1001u : GUI_RF_DECODE_RATE_HZ / 25u;
        if (gui_rf_preview_worker_step_frames_ahead(worker, at, frame * RF_STEP_AHEAD_FRAMES) >= RF_STEP_AHEAD_MIN)
            continue;
        // Two more than wanted: the last pictures of a feed are still in the decoder.
        const uint64_t samples = (frame * (RF_STEP_AHEAD_FRAMES + 2u)) / (GUI_RF_DECODE_RATE_HZ / 1000u) *
                                 rate_hz / 1000u;
        if (samples > want) want = samples;
    }
    atomic_fetch_sub(&s_rf_route_readers, 1);
    return want;
}

void gui_video_rf_queue_status(uint64_t *queued_us, uint64_t *lost_blocks) {
    uint64_t queued = 0, lost = 0;
    atomic_fetch_add(&s_rf_route_readers, 1);
    for (int ch = 0; ch < 2; ++ch) for (int sys = 0; sys < GUI_RF_PROFILE_COUNT; ++sys) {
        gui_rf_preview_worker_t *worker = atomic_load(&s_rf_routes[ch][sys]);
        if (!worker) continue;
        const uint64_t q = gui_rf_preview_worker_queued_us(worker);
        if (q > queued) queued = q;
        lost += gui_rf_preview_worker_lost_blocks(worker);
    }
    atomic_fetch_sub(&s_rf_route_readers, 1);
    if (queued_us) *queued_us = queued;
    if (lost_blocks) *lost_blocks = lost;
}

bool gui_video_rf_preview_shown(int channel) {
    return atomic_load(&s_rf_decode_state[channel == 1 ? 1 : 0]) != 0;
}

bool gui_video_rf_step_shown(int channel, uint64_t cue_sample) {
    return atomic_load(&s_rf_step_shown[channel == 1 ? 1 : 0]) == cue_sample + 1;
}

bool gui_video_rf_decode_busy(int channel, uint64_t epoch, uint64_t through_sample) {
    const int ch = channel == 1 ? 1 : 0;
    const int state = atomic_load(&s_rf_decode_state[ch]);
    if (state == 0) return false;
    if (state == 2) return true;
    return atomic_load(&s_rf_fed_epoch[ch]) != epoch || atomic_load(&s_rf_fed_end[ch]) <= through_sample;
}

void gui_video_set_rf_tap(gui_video_rf_tap_fn tap,
                          gui_rf_preview_worker_t *(*monitor_override)(gui_app_t *app)) {
    s_rf_tap = tap;
    s_rf_monitor_override = monitor_override;
}

void gui_video_set_radio_tap(gui_video_radio_tap_fn tap) {
    s_radio_tap = tap;
}

void gui_video_set_rf_scope_provider(const gui_rf_scope_sink_t *(*provider)(int channel)) {
    s_rf_scope_provider = provider;
}

int gui_video_channel_rf_format(gui_app_t *app, int channel) {
    if (!app || channel < 0 || channel > 1) return -1;
    const channel_panel_config_t *cfg = channel ? &app->panel_config_b : &app->panel_config_a;
    vhs_fm_decoder_t *dec = NULL;
    for (int s = 0; s < panel_slot_count(cfg) && !dec; ++s)
        dec = video_config_rf(panel_slot_view(cfg, s), panel_slot_state(cfg, s));
    if (!dec || !dec->worker) return -1;
    const gui_rf_profile_t profile = gui_vhs_fm_get_profile(dec);
    // The field renderer feeds PAL / NTSC colour-under and LaserDisc; SECAM
    // has its own renderer and no feed.
    if (profile == GUI_RF_PROFILE_SECAM_VHS || profile == GUI_RF_PROFILE_MESECAM_VHS ||
        gui_rf_profile_is_audio_only(profile)) return -1;
    return (int)gui_rf_profile_format(profile);
}

static void video_frame_clamp_active(gui_video_frame_view_t *v) {
    if (v->active_x < 0) v->active_x = 0;
    if (v->active_y < 0) v->active_y = 0;
    if (v->active_x >= v->width) v->active_x = 0;
    if (v->active_y >= v->height) v->active_y = 0;
    if (v->active_w < 1 || v->active_x + v->active_w > v->width) v->active_w = v->width - v->active_x;
    if (v->active_h < 1 || v->active_y + v->active_h > v->height) v->active_h = v->height - v->active_y;
}

static bool video_panel_frame(video_panel_state_t *panel, gui_video_frame_view_t *out) {
    memset(out, 0, sizeof(*out));
    if (atomic_load(&panel->active_plugin) == VIDEO_PLUGIN_VHS_FM) {
        vhs_fm_decoder_t *d = &panel->vhs_fm.decoder;
        if (!d->rgba || d->width < 1 || d->height < 1) return false;
        out->pixels = d->rgba;
        out->width = d->width;
        out->height = d->height;
        out->stride = d->width * 4;
        out->bpp = 4;
        out->generation = d->generation;
        out->active_w = d->width;
        out->active_h = d->height;
        // Full mode (gui_rf_preview.c): whole line across the same width,
        // every field line from the field boundary (PAL 626 / NTSC 526
        // rows). The active window sits at the profile's active_start/end
        // and from active_first (PAL 22 / NTSC 20) for 576 / 480 rows.
        const bool pal_full = d->height == 2 * 313, ntsc_full = d->height == 2 * 263;
        if (pal_full || ntsc_full) {
            const double line_us = pal_full ? GUI_RF_PAL_LINE_US : GUI_RF_NTSC_LINE_US;
            const double a0 = pal_full ? GUI_RF_PAL_ACTIVE_START_US : GUI_RF_NTSC_ACTIVE_START_US;
            const double a1 = pal_full ? GUI_RF_PAL_ACTIVE_END_US : GUI_RF_NTSC_ACTIVE_END_US;
            const int x0 = (int)ceil(a0 * d->width / line_us - .5);
            const int x1 = (int)ceil(a1 * d->width / line_us - .5);
            out->active_x = x0;
            out->active_w = x1 - x0;
            out->active_y = 2 * (pal_full ? 22 : 20);
            out->active_h = pal_full ? GUI_RF_PAL_ACTIVE_HEIGHT : GUI_RF_NTSC_ACTIVE_HEIGHT;
        }
        video_frame_clamp_active(out);
        return true;
    }
    cvbs_decoder_t *decoder = video_panel_active_decoder(panel);
    if (!decoder || !decoder->display_front || decoder->frame_width < 1 || decoder->frame_height < 1) return false;
    int frame_w = decoder->frame_width, frame_h = decoder->frame_height;
    if (frame_w > CVBS_MAX_WIDTH) frame_w = CVBS_MAX_WIDTH;
    if (frame_h > CVBS_MAX_HEIGHT) frame_h = CVBS_MAX_HEIGHT;
    out->pixels = decoder->display_front;
    out->width = frame_w;
    out->height = frame_h;
    out->stride = decoder->frame_width * 3;
    out->bpp = 3;
    // Same crop as the Video panel's Active mode (cvbs render).
    const cvbs_baseband_profile_t *profile = cvbs_profile(decoder);
    const double delay_us = (double)CVBS_SYNC_EDGE_DELAY_SAMPLES * 1000000.0 / cvbs_rate(decoder);
    const int ax0 = (int)((profile->active_start_us - delay_us) / profile->line_us * (double)frame_w + 0.5);
    const int ax1 = (int)((profile->active_end_us - delay_us) / profile->line_us * (double)frame_w + 0.5);
    out->active_x = ax0;
    out->active_w = ax1 - ax0;
    out->active_y = profile->picture_start_line * 2;
    out->active_h = profile->picture_lines * 2;
    video_frame_clamp_active(out);
    return true;
}

bool gui_video_channel_frame(gui_app_t *app, int channel, gui_video_frame_view_t *out) {
    if (!app || !out || channel < 0 || channel > 1) return false;
    const channel_panel_config_t *cfg = channel ? &app->panel_config_b : &app->panel_config_a;
    for (int s = 0; s < panel_slot_count(cfg); ++s)
        if (panel_slot_view(cfg, s) == PANEL_VIEW_CVBS && panel_slot_state(cfg, s) &&
            video_panel_frame((video_panel_state_t *)panel_slot_state(cfg, s), out)) return true;
    return false;
}

static bool s_name_hints_enabled = true;   // --name-hints on|off

bool gui_video_apply_name_hints_arg(const char *value) {
    if (value && (strcmp(value, "on") == 0 || strcmp(value, "off") == 0)) {
        s_name_hints_enabled = value[1] == 'n';
        fprintf(stderr, "[AUTO] --name-hints: %s\n", s_name_hints_enabled ? "on" : "off");
        return true;
    }
    fprintf(stderr, "--name-hints: expected on|off (got '%s')\n", value ? value : "");
    return false;
}

static bool video_name_hint(const char *path, int *decoder, int *system, int *family, int *mm8_preset);
bool gui_video_name_hint(const char *path, int *decoder, int *system, int *family) {
    return video_name_hint(path, decoder, system, family, NULL);
}
static bool video_name_hint(const char *path, int *decoder, int *system, int *family, int *mm8_preset) {
    int dec = -1, sys = -1, fam = -1, mm8 = -1;
    bool cvbs = false, rf = false, hifi = false, video = false;
    if (path) {
        const char *base = path;
        for (const char *q = path; *q; q++) if (*q == '/' || *q == '\\') base = q + 1;
        const char *dot = strrchr(base, '.');
        const char *end = dot && dot != base ? dot : base + strlen(base);
        const char *t = base;
        while (t < end) {
            while (t < end && !isalnum((unsigned char)*t)) t++;
            const char *te = t;
            while (te < end && isalnum((unsigned char)*te)) te++;
            char tok[24];
            size_t n = (size_t)(te - t);
            if (n > 0 && n < sizeof(tok)) {
                for (size_t k = 0; k < n; k++) tok[k] = (char)tolower((unsigned char)t[k]);
                tok[n] = 0;
                #define NH_IS(lit) (strcmp(tok, lit) == 0)
                if (NH_IS("cvbs") || NH_IS("composite")) cvbs = true;
                else if (NH_IS("rf") || NH_IS("fm")) rf = true;
                else if (NH_IS("vhs") || NH_IS("svhs")) { rf = true; fam = GUI_RF_FAMILY_VHS; }
                else if (NH_IS("betamax") || NH_IS("beta") || NH_IS("superbeta")) { rf = true; fam = GUI_RF_FAMILY_BETAMAX; }
                else if (NH_IS("laserdisc") || NH_IS("ld")) { rf = true; fam = GUI_RF_FAMILY_LASERDISC; }
                else if (NH_IS("video8") || NH_IS("8mm")) { rf = true; fam = GUI_RF_FAMILY_8MM; mm8 = GUI_8MM_PRESET_VIDEO8; }
                else if (NH_IS("hi8")) { rf = true; fam = GUI_RF_FAMILY_8MM; mm8 = GUI_8MM_PRESET_HI8; }
                else if (NH_IS("hifi")) hifi = true;
                else if (NH_IS("video")) video = true;
                else if (NH_IS("pal")) sys = 0;
                else if (NH_IS("ntsc")) sys = 1;
                else if (NH_IS("secam")) sys = 2;
                else if (NH_IS("mesecam")) sys = 3;
                #undef NH_IS
            }
            t = te;
        }
    }
    if (cvbs) dec = VIDEO_PLUGIN_CVBS;
    else if (rf && !(hifi && !video && fam < 0)) dec = VIDEO_PLUGIN_VHS_FM;
    if (dec != VIDEO_PLUGIN_VHS_FM) fam = -1;
    if (decoder) *decoder = dec;
    if (system) *system = sys;
    if (family) *family = fam;
    if (mm8_preset) *mm8_preset = fam == GUI_RF_FAMILY_8MM ? mm8 : -1;
    return dec >= 0 || sys >= 0;
}

bool gui_video_apply_name_hints(gui_app_t *app, int channel, const char *path,
                                char *summary, size_t summary_size) {
    if (summary && summary_size) summary[0] = 0;
    if (!s_name_hints_enabled || !app || channel < 0 || channel > 1) return false;
    int dec, sys, fam, mm8;
    if (!video_name_hint(path, &dec, &sys, &fam, &mm8)) return false;
    bool any = false;
    while (atomic_flag_test_and_set(&app->panel_config_lock)) {
        /* spin */
    }
    channel_panel_config_t *cfg = channel ? &app->panel_config_b : &app->panel_config_a;
    for (int slot = 0; slot < panel_slot_count(cfg); slot++) {
        const panel_view_type_t view = panel_slot_view(cfg, slot);
        void *state = panel_slot_state(cfg, slot);
        if (view != PANEL_VIEW_CVBS || !state) continue;
        video_panel_state_t *panel = (video_panel_state_t *)state;
        const int d = dec >= 0 ? dec : (int)atomic_load(&panel->active_plugin);
        // Composite decoders have no MESECAM (it is SECAM there).
        const int s = sys == 3 && d != VIDEO_PLUGIN_VHS_FM ? 2 : sys;
        char spec[64];
        snprintf(spec, sizeof(spec), "%s:%s:%s", s_video_decoder_names[d],
                 s >= 0 ? s_video_sys_names[s] : "-", video_family_token(fam, mm8));
        if (gui_video_panel_restore(panel, spec, strlen(spec))) any = true;
    }
    atomic_flag_clear(&app->panel_config_lock);
    if (summary && summary_size) {
        static const char *const sys_ui[4] = { "PAL", "NTSC", "SECAM", "MESECAM" };
        static const char *const fam_ui[GUI_RF_FAMILY_COUNT] = { "VHS", "Betamax", "LaserDisc", "Video8" };
        snprintf(summary, summary_size, "%s%s%s%s%s",
                 dec == VIDEO_PLUGIN_VHS_FM ? "RF Preview" : dec == VIDEO_PLUGIN_CVBS ? "CVBS" : "",
                 fam >= 0 ? " " : "",
                 fam == GUI_RF_FAMILY_8MM && mm8 == GUI_8MM_PRESET_HI8 ? "Hi8" : fam >= 0 ? fam_ui[fam] : "",
                 sys >= 0 && dec >= 0 ? ", " : "", sys >= 0 ? sys_ui[sys] : "");
    }
    if (any) gui_video_update_rf_routes(app);
    return any;
}

void gui_video_forget_rf_audio_source(const void *worker) {
    if (worker && (const void *)s_rf_audio_source == worker) {
        s_rf_audio_source = NULL;
        s_rf_audio_audible = false;
        gui_audio_set_hifi_source(NULL);
    }
}

void gui_video_reset_rtlsdr(gui_app_t *app) {
    if (!app || app->headless_server) return;
    atomic_fetch_add(&s_rf_route_readers, 1);
    for (int ch = 0; ch < 2; ++ch) for (int profile = 0; profile < GUI_RF_PROFILE_COUNT; ++profile) {
        if (!gui_rf_profile_is_audio_only((gui_rf_profile_t)profile)) continue;
        gui_rf_preview_worker_t *worker = atomic_load(&s_rf_routes[ch][profile]);
        if (worker) {
            gui_rf_preview_worker_reset(worker);
            gui_audio_reset_hifi(worker);
        }
    }
    atomic_fetch_sub(&s_rf_route_readers, 1);
}

void gui_video_submit_rtlsdr(gui_app_t *app, const uint8_t *iq, size_t count,
                             const gui_rf_block_info_t *info) {
    if (!app || app->headless_server || !info || !iq) return;
    const gui_rf_block_info_t pair[2] = {*info, *info};
    if (s_radio_tap) s_radio_tap(app, NULL, NULL, 0, 0, iq, count, pair);
    video_submit_rf(app, NULL, NULL, count, count, pair, true, iq);
}

static void *cvbs_vtable_create(void) {
    video_panel_state_t *panel = calloc(1, sizeof(video_panel_state_t));
    if (!panel) return NULL;

    if (!video_cvbs_plugin_init(&panel->cvbs)) {
        free(panel);
        return NULL;
    }
    if (!video_tape_plugin_init(&panel->tape_decode)) {
        video_cvbs_plugin_destroy(&panel->cvbs);
        free(panel);
        return NULL;
    }
    if (!video_vhs_fm_plugin_init(&panel->vhs_fm)) {
        video_tape_plugin_destroy(&panel->tape_decode);
        video_cvbs_plugin_destroy(&panel->cvbs);
        free(panel);
        return NULL;
    }

    atomic_init(&panel->active_plugin, VIDEO_PLUGIN_CVBS);
    panel->cvbs.decoder.field_view = s_default_field_view;
    panel->tape_decode.decoder.field_view = s_default_field_view;
    panel->vhs_fm.decoder.overlay.field_view = s_default_field_view;
    if (s_default_frame_full) {
        gui_cvbs_set_frame_view_mode(&panel->cvbs.decoder, CVBS_FRAME_VIEW_FULL);
        gui_cvbs_set_frame_view_mode(&panel->tape_decode.decoder, CVBS_FRAME_VIEW_FULL);
        gui_vhs_fm_set_frame_mode(&panel->vhs_fm.decoder, 1);
    }
    gui_video_panel_apply_launch(panel);   // --video
    return panel;
}

static void cvbs_vtable_destroy(void *state) {
    if (!state) return;
    video_panel_state_t *panel = (video_panel_state_t *)state;
    video_detach_rf(&panel->vhs_fm.decoder);
    video_cvbs_plugin_destroy(&panel->cvbs);
    video_tape_plugin_destroy(&panel->tape_decode);
    gui_vhs_fm_cleanup(&panel->vhs_fm.decoder);
    free(panel);
}

static void cvbs_vtable_clear(void *state) {
    if (!state) return;
    video_panel_state_t *panel = (video_panel_state_t *)state;
    gui_cvbs_reset(&panel->cvbs.decoder);
    gui_cvbs_reset(&panel->tape_decode.decoder);
    gui_vhs_fm_reset(&panel->vhs_fm.decoder);
    video_tape_apply_runtime_args(&panel->tape_decode, "clear");
    video_panel_close_all_dropdowns(panel);
}

//-----------------------------------------------------------------------------
// Processing Function (called from display thread)
//-----------------------------------------------------------------------------

// Fixed decode-rate targets (the bandwidth spec): just above 4x fsc, the
// classic composite-decoder sample rate. Decoding at a FIXED target makes
// the decoder's declared rate the ACTUAL rate by construction (no dependence
// on the input path's rate plumbing, which has been measured stuck at the
// legacy 40 MSPS default), halves+ the decode bandwidth vs a 40 MSPS
// native stream, and keeps the display thread ahead of the lossy display
// buffer - drops there tear the decoder's stream and were measured
// destabilizing the sync of a pure reference source.
static uint32_t cvbs_panel_target_rate(const cvbs_decoder_t *decoder) {
    return (decoder && decoder->state.format == CVBS_FORMAT_NTSC)
               ? 14300000u : 17900000u;
}

static bool cvbs_resampler_has(const cvbs_resampler_t *rs) {
#if LIBSOXR_ENABLED
    if (rs->soxr) return true;
#endif
    return rs->poly != NULL;
}

// (Re)create the streaming resampler when either rate changes (a new input
// rate from the app, or a PAL/NTSC format flip changing the target).
static bool cvbs_resampler_ensure(cvbs_resampler_t *rs, uint32_t in_rate,
                                  uint32_t out_rate, double tolerance) {
    if (cvbs_resampler_has(rs) && !rs->failed &&
        rs->in_rate == in_rate &&
        rs->out_rate == out_rate) {
        return true;
    }
    cvbs_poly_destroy(rs->poly);
    rs->poly = NULL;
#if LIBSOXR_ENABLED
    if (rs->soxr) {
        soxr_delete(rs->soxr);
        rs->soxr = NULL;
    }
#endif
    rs->failed = false;
    rs->stale = false;
    rs->in_rate = in_rate;
    rs->out_rate = out_rate;
    rs->poly = cvbs_poly_create(in_rate, out_rate, tolerance);
    if (rs->poly) return true;
#if LIBSOXR_ENABLED
    // int16 input keeps the panel path allocation-free; FLOAT32 output
    // (converted to int16 deterministically in resample_block - soxr's
    // INT16 output dithers with a run-varying seed); linear phase (50)
    // preserves the sync edges; passband 95% of the output Nyquist retains
    // the subcarrier (4.43/3.58 MHz) plus luma detail (up to ~8.5 MHz).
    soxr_io_spec_t io = soxr_io_spec(SOXR_INT16_I, SOXR_FLOAT32_I);
    soxr_quality_spec_t quality = soxr_quality_spec(SOXR_HQ, 0);
    quality.passband_end = 0.95;
    quality.stopband_begin = 1.0;
    quality.phase_response = 50.0;
    soxr_runtime_spec_t runtime = soxr_runtime_spec(1);
    soxr_error_t error = NULL;
    rs->soxr = soxr_create(in_rate, out_rate, 1,
                                   &error, &io, &quality, &runtime);
    if (error || !rs->soxr) {
        rs->failed = true;
        return false;
    }
    return true;
#else
    // No polyphase ratio and no libsoxr: the direct feed at the input rate.
    rs->failed = true;
    return false;
#endif
}

// A feed that skipped its own resampler (resample-cache hit) restarts it.
static void cvbs_resampler_clear(cvbs_resampler_t *rs) {
    cvbs_poly_clear(rs->poly);
#if LIBSOXR_ENABLED
    if (rs->soxr) soxr_clear(rs->soxr);
#endif
}

static bool cvbs_resampler_grow(cvbs_resampler_t *rs, size_t need) {
    if (rs->scratch_cap < need) {
        size_t cap = rs->scratch_cap ? rs->scratch_cap : 4096;
        while (cap < need) cap *= 2;
        // realloc leaves the original block (and the plugin pointer)
        // intact on failure.
        int16_t *grown = (int16_t *)realloc(rs->scratch, cap * sizeof(int16_t));
        if (!grown) return false;
        rs->scratch = grown;
        rs->scratch_cap = cap;
    }
#if LIBSOXR_ENABLED
    if (rs->soxr && rs->f32_cap < rs->scratch_cap) {
        const size_t cap = rs->scratch_cap;
        float *grown_f = (float *)realloc(rs->f32, cap * sizeof(float));
        if (!grown_f) return false;
        rs->f32 = grown_f;
        rs->f32_cap = cap;
    }
#endif
    return true;
}

static bool cvbs_resampler_block(cvbs_resampler_t *rs,
                                 const int16_t *input, size_t input_count,
                                 size_t *out_count) {
    if (rs->poly) {
        if (cvbs_poly_process(rs->poly, input, input_count, rs->scratch,
                              rs->scratch_cap, out_count))
            return true;
        rs->failed = true;
        return false;
    }
#if LIBSOXR_ENABLED
    if (!rs->soxr) return false;
    size_t consumed = 0, produced = 0;
    while (consumed < input_count) {
        size_t in_done = 0, out_done = 0;
        soxr_error_t error = soxr_process(rs->soxr,
            (void *)(input + consumed), input_count - consumed, &in_done,
            rs->f32 + produced,
            rs->f32_cap - produced, &out_done);
        if (error || (!in_done && !out_done)) {
            rs->failed = true;
            return false;
        }
        consumed += in_done;
        produced += out_done;
    }
    // Deterministic float -> int16: soxr's INT16 output path dithers with
    // a run-varying seed (measured 2026-10-21), which flipped VBI pulse
    // classifications between runs on identical input. soxr's FLOAT32
    // domain is NORMALIZED +-1.0 (measured: chunk absum 0.16/sample vs
    // 8012 on the int16 path - the first FLOAT32 build rounded the whole
    // stream to 0/+-1 and the decoder saw a dead signal), so the
    // conversion rescales by 32768. Clamp, then round half away from zero
    // by add-and-truncate: deterministic like the lrintf it replaces (the
    // two differ only on exact .5 values) and vectorisable. lrintf was a
    // libm call per sample: 1.5 ms of the 1.64 ms frame budget at 40 MSPS
    // (measured 2026-11-16, MinGW UCRT) against 0.18 ms for the soxr HQ
    // filter itself - the whole preview resampler was 90% this loop.
    const float *f32 = rs->f32;
    int16_t *i16 = rs->scratch;
    for (size_t k = 0; k < produced; k++) {
        float v = f32[k] * 32768.0f;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        i16[k] = (int16_t)(v + (v >= 0.0f ? 0.5f : -0.5f));
    }
    *out_count = produced;
    return true;
#else
    (void)input;
    (void)input_count;
    (void)out_count;
    return false;
#endif
}

// Per-frame resample cache (display thread only). Two feeds on one channel
// (Video + Vector) resample the SAME frame to the SAME rate; the second
// reuses the first's output. Keyed on the display frame sequence that
// panel_process_all bumps per frame (0 = no sequence, e.g. the headless
// harnesses: cache disabled) plus the frame pointer, count and rates. A
// streaming soxr fed the identical sequence produces the identical output,
// so the reuse is exact apart from the filter transient after a reset; a
// feed that skipped its own resampler clears it before resuming. Measured
// live 2026-11-16: 0.25 ms of the 1.64 ms frame per feed at 40 MSPS.
uint64_t g_cvbs_display_frame_seq = 0;
static struct {
    uint64_t seq;
    const int16_t *src;
    size_t count;
    uint32_t in_rate, out_rate;
    const int16_t *data;
    size_t n;
} g_rs_cache;

// CVBS at the panel's fixed rate (cvbs_panel_target_rate), the rate
// TRUSTED. The Video panel's CVBS plugin and the network monitor
// (gui_cvbs_process_converted) both decode through here. `panel` is true on
// the panel's own feeds only: it turns on the per-frame resample cache and
// the panel's time accounting, display-thread state that the monitor's
// decode threads must not touch.
static void cvbs_decode_at_panel_rate(cvbs_decoder_t *decoder, cvbs_resampler_t *rs,
                                      const int16_t *samples, size_t count,
                                      uint32_t sample_rate, bool panel) {
    uint32_t in_rate = (sample_rate > 1000000u) ? sample_rate : 40000000u;
    uint32_t out_rate = cvbs_panel_target_rate(decoder);
    bool resampled = false;
    if (in_rate != out_rate &&
        cvbs_resampler_ensure(rs, in_rate, out_rate, 0.0)) {
        // Output bound: the ratio-scaled count plus the resampler's
        // delayed-output headroom (soxr's HQ filter buffers whole DFT blocks).
        size_t need = (size_t)((double)count * (double)out_rate /
                               (double)in_rate) + 8192u;
        size_t out_count = 0;
        const uint64_t t_rs = panel ? get_time_us() : 0;
        bool rs_ok;
        const int16_t *rs_data;
        const uint64_t seq = panel ? g_cvbs_display_frame_seq : 0;
        if (seq != 0 && g_rs_cache.seq == seq && g_rs_cache.src == samples &&
            g_rs_cache.count == count && g_rs_cache.in_rate == in_rate &&
            g_rs_cache.out_rate == out_rate && g_rs_cache.data) {
            rs_data = g_rs_cache.data;
            out_count = g_rs_cache.n;
            rs_ok = true;
            rs->stale = true;
        } else {
            if (rs->stale) {
                cvbs_resampler_clear(rs);
                rs->stale = false;
            }
            rs_ok = cvbs_resampler_grow(rs, need) &&
                    cvbs_resampler_block(rs, samples, count, &out_count);
            rs_data = rs->scratch;
            if (rs_ok && seq != 0) {
                g_rs_cache.seq = seq;
                g_rs_cache.src = samples;
                g_rs_cache.count = count;
                g_rs_cache.in_rate = in_rate;
                g_rs_cache.out_rate = out_rate;
                g_rs_cache.data = rs_data;   // valid until the owner's next call (same thread)
                g_rs_cache.n = out_count;
            }
        }
        if (panel) {
            const uint64_t rs_spent = get_time_us() - t_rs;
            g_prof_resample_us += rs_spent;
            // The OSD per-field "ms" is the WHOLE panel cost against the field
            // budget (PAL 20 ms / NTSC 16.7 ms): the resampler is part of it.
            g_field_decode_us += rs_spent;
        }
        if (rs_ok) {
            // The resampler's OUTPUT rate is exact by construction: mark the
            // declared rate TRUSTED so the decoder's rate self-calibration
            // (the H-spacing median + the PLL refinement, both ~0.01-0.06%
            // error) never overrides it - at this 4x-fsc decode rate that
            // error would slip the carrier reference tens of degrees per
            // line and scramble the hues (see cvbs_measure_hh_spacing).
            decoder->rate_trusted = true;
            gui_cvbs_process_buffer(decoder, rs_data, out_count, out_rate);
            resampled = true;
        }
    }
    if (!resampled) {
        // Passthrough (already at the target) or resampler failure: the
        // direct feed at the INPUT path's own rate claim (not exact by
        // construction) - clear the trust flag so a stale one from an
        // earlier resample cannot disable the self-calibration here. On
        // failure the decoder's rate self-calibration recovers whatever
        // rate the stream really is.
        decoder->rate_trusted = false;
        gui_cvbs_process_buffer(decoder, samples, count,
                                in_rate == out_rate ? out_rate : sample_rate);
    }
}

static void video_cvbs_plugin_process(video_cvbs_plugin_t *plugin,
                                      const int16_t *samples,
                                      size_t count, uint32_t sample_rate) {
    if (!plugin || !samples || count == 0) return;
    cvbs_decoder_t *decoder = &plugin->decoder;
    cvbs_trace_mode_watch(decoder, "process_enter_cvbs");
    // Load shedding follows the display FIFO; only the display thread's
    // frames carry a sequence (headless harnesses: 0 = never shed).
    decoder->shed_allowed = g_cvbs_display_frame_seq != 0;
    if (decoder->shed_allowed) {
        if (!plugin->cut_seq_synced) {
            plugin->cut_seq = g_cvbs_cut_seq;
            plugin->cut_seq_synced = true;
        } else if (plugin->cut_seq != g_cvbs_cut_seq) {
            plugin->cut_seq = g_cvbs_cut_seq;
            const uint32_t cut_in = (sample_rate > 1000000u) ? sample_rate : 40000000u;
            const uint32_t cut_out = cvbs_panel_target_rate(decoder);
            plugin->cut_skip = cvbs_cut_extension(decoder, g_cvbs_cut_samples, cut_in, cut_out);
        }
        if (plugin->cut_skip) {
            const size_t skip = plugin->cut_skip < count ? (size_t)plugin->cut_skip : count;
            plugin->cut_skip -= skip;
            samples += skip;
            count -= skip;
            if (!count) return;
        }
    }
    cvbs_decode_at_panel_rate(decoder, &plugin->rs, samples, count, sample_rate, true);
    cvbs_trace_mode_watch(decoder, "process_exit_cvbs");
}

// Tape Decode's working rate, by tape family (harrypm 2026-12-17: "all
// formats should be 20/24msps downsampling"). The table is the one the
// low-rate warning shows (gui_ui_warn_low_rate): 20 MSPS for VHS / Video8 /
// Betamax, 24 MSPS for S-VHS / Hi8 / U-matic.
static uint32_t video_tape_target_rate(const cvbs_decoder_t *decoder) {
    switch (decoder ? decoder->tape_format : CVBS_TAPE_FORMAT_VHS) {
        case CVBS_TAPE_FORMAT_SVHS:
        case CVBS_TAPE_FORMAT_HI8:
        case CVBS_TAPE_FORMAT_UMATIC:
            return 24000000u;
        case CVBS_TAPE_FORMAT_VHS:
        case CVBS_TAPE_FORMAT_BETAMAX:
        case CVBS_TAPE_FORMAT_VIDEO8:
        default:
            return 20000000u;
    }
}

// A capture faster than the tape family's rate is brought down to it before
// the decode; one at or below it is decoded as it comes. At 40 MSPS the
// direct decode ran above real time on one core (PAL 1.14x, NTSC 1.06x,
// i9-7980XE, 2026-12-17) and the display buffer overran, the mechanism of
// the CVBS decoder's incident 4 (cvbs_decoder_realtime_sync_rules.md).
// Within 2 % above the target nothing is converted: there is nothing to
// gain, and such a ratio does not reduce to a short filter.
//
// The converted rate may sit up to 1 ppm off the family rate, so that a
// capture rate with no common factor still gets the polyphase filter: a CX
// card's 28,636,363 Hz through libsoxr cost 0.31-0.37x of real time on its
// own, which put NTSC at 1.00x where the direct decode had been 0.75x
// (2026-12-17). The decoder measures a tape's rate for itself anyway.
#define VIDEO_TAPE_RATE_TOLERANCE 1e-6
static bool video_tape_wants_resample(uint32_t in_rate, uint32_t out_rate) {
    return in_rate > 1000000u && in_rate > out_rate + out_rate / 50u;
}

// Tape Decode at its tape family's rate (video_tape_target_rate) when the
// capture is faster, the rate UNTRUSTED. The Video panel's Tape Decode
// plugin and the network monitor (gui_cvbs_process_converted) both decode
// through here; `panel` as in cvbs_decode_at_panel_rate.
static void cvbs_decode_at_tape_rate(cvbs_decoder_t *decoder, cvbs_resampler_t *rs,
                                     const int16_t *samples, size_t count,
                                     uint32_t sample_rate, bool panel) {
    const uint32_t out_rate = video_tape_target_rate(decoder);
    // Never trusted, converted or not: a tape's line rate is the deck's,
    // not the capture clock's, and the decoder's self-calibration follows
    // it, exactly as it does on a capture made at this rate. Cleared here
    // because the monitor switches ONE decoder between CVBS and Tape Decode,
    // and the CVBS path leaves the flag set.
    decoder->rate_trusted = false;
    bool resampled = false;
    if (video_tape_wants_resample(sample_rate, out_rate) &&
        cvbs_resampler_ensure(rs, sample_rate, out_rate, VIDEO_TAPE_RATE_TOLERANCE)) {
        // Output bound as in cvbs_decode_at_panel_rate.
        const size_t need = (size_t)((double)count * (double)out_rate /
                                     (double)sample_rate) + 8192u;
        size_t out_count = 0;
        const uint64_t t_rs = panel ? get_time_us() : 0;
        const bool rs_ok = cvbs_resampler_grow(rs, need) &&
                           cvbs_resampler_block(rs, samples, count, &out_count);
        if (panel) {
            const uint64_t rs_spent = get_time_us() - t_rs;
            g_prof_resample_us += rs_spent;
            g_field_decode_us += rs_spent;   // The OSD "ms" is the whole cost per field
        }
        if (rs_ok) {
            gui_cvbs_process_buffer(decoder, rs->scratch, out_count, out_rate);
            resampled = true;
        }
    }
    if (!resampled) {
        // At or below the family rate, an undeclared rate, or a resampler
        // failure: the stream as it comes, at the rate it claims.
        gui_cvbs_process_buffer(decoder, samples, count, sample_rate);
    }
}

static void video_tape_plugin_process(video_tape_plugin_t *plugin,
                                      const int16_t *samples,
                                      size_t count, uint32_t sample_rate) {
    if (!plugin || !samples || count == 0) return;
    cvbs_decoder_t *decoder = &plugin->decoder;
    if (plugin->active_profile[0] == '\0') {
        video_tape_apply_runtime_args(plugin, "process_bootstrap");
    }
    cvbs_trace_mode_watch(decoder, "process_enter_tape_decode");
    cvbs_decode_at_tape_rate(decoder, &plugin->rs, samples, count, sample_rate, true);
    cvbs_trace_mode_watch(decoder, "process_exit_tape_decode");
}

// The network monitor's decoders (net/gui_monitor_video_server.c) go
// through the panel plugins' two conversion paths, picked by decoder mode,
// so a monitored channel decodes at the rates the local panel does.
struct gui_cvbs_converter {
    cvbs_resampler_t rs;
};

gui_cvbs_converter_t *gui_cvbs_converter_create(void) {
    return (gui_cvbs_converter_t *)calloc(1, sizeof(gui_cvbs_converter_t));
}

void gui_cvbs_converter_destroy(gui_cvbs_converter_t *converter) {
    if (!converter) return;
    cvbs_resampler_destroy(&converter->rs);
    free(converter);
}

void gui_cvbs_converter_reset(gui_cvbs_converter_t *converter) {
    if (!converter) return;
    cvbs_resampler_clear(&converter->rs);
    converter->rs.stale = false;
}

void gui_cvbs_process_converted(cvbs_decoder_t *decoder,
                                gui_cvbs_converter_t *converter,
                                const int16_t *buf, size_t count,
                                uint32_t sample_rate) {
    if (!decoder || !buf || count == 0) return;
    if (!converter) {
        decoder->rate_trusted = false;
        gui_cvbs_process_buffer(decoder, buf, count, sample_rate);
    } else if (decoder->decoder_mode == CVBS_DECODER_MODE_TAPE) {
        cvbs_decode_at_tape_rate(decoder, &converter->rs, buf, count, sample_rate, false);
    } else {
        cvbs_decode_at_panel_rate(decoder, &converter->rs, buf, count, sample_rate, false);
    }
}

static void cvbs_vtable_process(void *state, const int16_t *samples, size_t count, uint32_t sample_rate) {
    if (!state || !samples || count == 0) return;
    video_panel_state_t *panel = (video_panel_state_t *)state;
    // The LIVE rate flows through to the decoders: every timing window in
    // the baseband profile derives from it (the legacy path discarded it and
    // hardcoded 40 MSPS).
    switch (atomic_load(&panel->active_plugin)) {
        case VIDEO_PLUGIN_CVBS: video_cvbs_plugin_process(&panel->cvbs, samples, count, sample_rate); break;
        case VIDEO_PLUGIN_TAPE_DECODE: video_tape_plugin_process(&panel->tape_decode, samples, count, sample_rate); break;
        default: break; // RF receives continuous input directly from extraction.
    }
}

//-----------------------------------------------------------------------------
// Rendering Functions
//-----------------------------------------------------------------------------

static float rf_overlay_menu_y(Rectangle button, float height, float top, float bottom) {
    float below = button.y + button.height;
    if (below + height <= bottom) return below;
    if (button.y - height >= top) return button.y - height;
    return bottom - height;
}

static void render_vhs_decoder_overlay(video_panel_state_t *panel, gui_app_t *app, Rectangle bounds) {
    if (!panel || !app) return;
    vhs_fm_decoder_t *decoder = &panel->vhs_fm.decoder;
    decoder->overlay.is_visible = !panel->chrome.controls_hidden;
    // Double-click on the panel (cvbs_vtable_handle_click) toggles ALL the
    // overlay chrome — buttons + stats text — for a clean video preview.
    if (panel->chrome.controls_hidden) return;

    decoder->overlay.tape_rect = decoder->overlay.beta_preset_rect = (Rectangle){0};
    for (int i = 0; i < GUI_RF_FAMILY_COUNT; ++i) decoder->overlay.tape_opts_rect[i] = (Rectangle){0};
    decoder->overlay.vhs_preset_rect = decoder->overlay.mm8_preset_rect = (Rectangle){0};
    decoder->overlay.ld_audio_rect = (Rectangle){0};
    for (int i = 0; i < 3; ++i) decoder->overlay.stats_opts_rect[i] = (Rectangle){0};
    if (bounds.width <= 0 || bounds.height <= 0) {
        decoder->overlay.is_visible = false;
        return;
    }

    // Text measurements and rectangles use the same logical units.
    // The panel renderer scales both the glyphs and the controls.
    bool audio_only = gui_rf_profile_is_audio_only(gui_vhs_fm_get_profile(decoder));
    const int rows = audio_only ? 6 : 8;   // picture layouts: + View (Frame / Split / Field)
    const float pad_y = fminf(8.0f, bounds.height / 8.0f);
    const float pane_top = bounds.y + pad_y;
    const float pane_bottom = bounds.y + bounds.height - pad_y;
    const float available = pane_bottom - pane_top;
    // Keep all controls clickable when the pane is short. Use the normal
    // button height and text size as long as reducing the gaps is enough.
    const float btn_h = fminf(18.0f, available / rows);
    const float row_gap = fminf(6.0f, fmaxf(0.0f, (available - rows * btn_h) / (rows - 1)));
    const int font_size = (int)fminf(FONT_SIZE_DROPDOWN_OPT, floorf(btn_h - 2.0f));
    if (font_size < 1) {
        decoder->overlay.is_visible = false;
        return;
    }
    const char *label = "Decoder: RF Preview";
    float text_w = (float)gui_text_measure(label, font_size);
    float btn_w = text_w + 16.0f;
    if (btn_w < 128.0f) btn_w = 128.0f;

    float x_right = bounds.x + bounds.width - 8.0f;
    float btn_x = x_right - btn_w;
    float btn_y = pane_top;
    decoder->overlay.button_rect = (Rectangle){btn_x, btn_y, btn_w, btn_h};

    DrawRectangleRounded(decoder->overlay.button_rect, 0.15f, 4, COLOR_BUTTON_HOVER);
    float text_x = btn_x + (btn_w - text_w) * 0.5f;
    float text_y = btn_y + (btn_h - font_size) * 0.5f;
    gui_text_draw(label, text_x, text_y, font_size, COLOR_TEXT);
    float control_y = btn_y + btn_h + row_gap;
    // One compact control per row, ordered from recording format to options.
    static const char *const family_names[GUI_RF_FAMILY_COUNT] = { "VHS", "Betamax", "LaserDisc", "8mm" };
    gui_rf_family_t family = decoder->overlay.selected_tape;
    bool beta = family == GUI_RF_FAMILY_BETAMAX;
    bool mm8 = family == GUI_RF_FAMILY_8MM;
    char tape_label[32];
    snprintf(tape_label, sizeof(tape_label), "Format: %s", family_names[family]);
    float tape_w = (float)gui_text_measure(tape_label, font_size) + 24;
    float tape_y = control_y;
    decoder->overlay.tape_rect = (Rectangle){x_right - tape_w, tape_y, tape_w, btn_h};
    Color tape_bg = decoder->overlay.tape_dropdown_open ? COLOR_BUTTON_HOVER : COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.tape_rect, 0.15f, 4, tape_bg);
    gui_text_draw(tape_label, decoder->overlay.tape_rect.x + 8,
                  tape_y + (btn_h - font_size) * 0.5f,
                  font_size, COLOR_TEXT);
    // Dropdown arrow
    {
        float arrow_size = fminf(5.0f, btn_h - 2.0f);
        float arrow_x = decoder->overlay.tape_rect.x + tape_w - 14.0f;
        float arrow_cy = tape_y + btn_h * 0.5f;
        if (decoder->overlay.tape_dropdown_open) {
            Vector2 top = { arrow_x + arrow_size/2, arrow_cy - arrow_size/2 };
            Vector2 left = { arrow_x, arrow_cy + arrow_size/2 };
            Vector2 right = { arrow_x + arrow_size, arrow_cy + arrow_size/2 };
            DrawTriangle(top, left, right, COLOR_TEXT);
        } else {
            Vector2 bottom = { arrow_x + arrow_size/2, arrow_cy + arrow_size/2 };
            Vector2 left = { arrow_x, arrow_cy - arrow_size/2 };
            Vector2 right = { arrow_x + arrow_size, arrow_cy - arrow_size/2 };
            DrawTriangle(bottom, right, left, COLOR_TEXT);
        }
    }
    // NOTE: the Format dropdown OPTIONS are drawn at the very END of this
    // function (after every other control). Immediate-mode drawing means
    // anything drawn later paints over them - rendering the popup inline
    // here let the lower control rows overwrite
    // the options (user report 2026-11-03: "dropdown is broken (not
    // overlaying)").
    control_y += btn_h + row_gap;
    if (family != GUI_RF_FAMILY_LASERDISC) {
        char preset_label[40];
        snprintf(preset_label, sizeof(preset_label), "Preset: %s", beta
            ? gui_vhs_fm_get_beta_preset_name(decoder) : mm8 ? gui_vhs_fm_get_8mm_preset_name(decoder)
            : gui_vhs_fm_get_vhs_preset_name(decoder));
        float preset_w = (float)gui_text_measure(preset_label, font_size) + 16;
        Rectangle *preset_rect = beta ? &decoder->overlay.beta_preset_rect
            : mm8 ? &decoder->overlay.mm8_preset_rect : &decoder->overlay.vhs_preset_rect;
        *preset_rect = (Rectangle){x_right - preset_w, control_y, preset_w, btn_h};
        DrawRectangleRounded(*preset_rect, 0.15f, 4, COLOR_BUTTON_HOVER);
        gui_text_draw(preset_label, preset_rect->x + 8,
                      control_y + (btn_h - font_size) * 0.5f,
                      font_size, COLOR_TEXT);
        control_y += btn_h + row_gap;
    }
    // VHS cycles PAL -> NTSC -> SECAM -> MESECAM. MESECAM is a
    // first-class system (VHS SECAM tapes are MESECAM color-under);
    // native SECAM covers 2" quad / 1" Type-C sources. The old dedicated
    // MESECAM toggle was removed (user request 2026-11-03).
    int system = decoder->overlay.selected_system;
    if (audio_only && system != 1) system = 0;
    const char *format_label = beta ? "NTSC (fixed)"
        : system == 3 ? "System: MESECAM"
        : system == 2 ? "System: SECAM"
        : system == 1 ? "System: NTSC" : "System: PAL";
    float fmt_w = (float)gui_text_measure(format_label, font_size) + 16;
    decoder->overlay.format_rect = (Rectangle){x_right - fmt_w, control_y, fmt_w, btn_h};
    DrawRectangleRounded(decoder->overlay.format_rect, 0.15f, 4, COLOR_BUTTON_HOVER);
    text_y = control_y + (btn_h - font_size) * 0.5f;
    gui_text_draw(format_label, decoder->overlay.format_rect.x + 8, text_y,
                   font_size, COLOR_TEXT);
    control_y += btn_h + row_gap;
    if (family == GUI_RF_FAMILY_LASERDISC) {
        bool other=decoder->worker && s_rf_audio_source && decoder->worker!=s_rf_audio_source;
        const char *audio_label=other ? "Audio: Other panel" :
            decoder->overlay.ld_audio==GUI_RF_LD_AUDIO_DIGITAL ? "Audio: Digital PCM" :
            decoder->overlay.ld_audio==GUI_RF_LD_AUDIO_DTS ? "Audio: DTS" :
            decoder->overlay.ld_audio==GUI_RF_LD_AUDIO_AC3 &&
                gui_vhs_fm_get_profile(decoder)==GUI_RF_PROFILE_NTSC_LASERDISC
                ? "Audio: AC-3 RF" : "Audio: Analog FM";
        float audio_w=(float)gui_text_measure(audio_label,font_size)+16;
        Rectangle audio_rect={x_right-audio_w,control_y,audio_w,btn_h};
        if (!other) decoder->overlay.ld_audio_rect=audio_rect;
        DrawRectangleRounded(audio_rect,.15f,4,COLOR_BUTTON_HOVER);
        gui_text_draw(audio_label,audio_rect.x+8,
                      control_y+(btn_h-font_size)*.5f,font_size,COLOR_TEXT);
        control_y+=btn_h+row_gap;
    }
    // Frame display mode toggle (Active / Full): Full widens the horizontal
    // decode window to the whole line so VBI + sync tip + colour burst render
    // with decoded chroma instead of only the active picture area.
    decoder->overlay.frame_rect = (Rectangle){0};
    if (!audio_only) {
        const char *frame_label = decoder->overlay.frame_mode == 1 ? "Frame: Full" : "Frame: Active";
        float frame_w = (float)gui_text_measure(frame_label, font_size) + 24;
        if (frame_w < 118.0f) frame_w = 118.0f;
        decoder->overlay.frame_rect = (Rectangle){x_right - frame_w, control_y, frame_w, btn_h};
        DrawRectangleRounded(decoder->overlay.frame_rect, 0.15f, 4, COLOR_BUTTON_HOVER);
        text_y = control_y + (btn_h - font_size) * 0.5f;
        float fw = (float)gui_text_measure(frame_label, font_size);
        gui_text_draw(frame_label,
                      decoder->overlay.frame_rect.x + (frame_w - fw) * 0.5f,
                      text_y, font_size, COLOR_TEXT);
        control_y += btn_h + row_gap;
    }
    // Field view (Frame / Split / Field), as the CVBS decoders: its own row
    // under Frame in the control column (harrypm 2026-11-19). The row budget
    // above counts it, so short panes still fit (gui_rf_routes_test).
    decoder->overlay.fields_rect = (Rectangle){0};
    if (!audio_only) {
        static const char *const fv_labels[3] = {"View: Frame", "View: Split", "View: Field"};
        int fv = decoder->overlay.field_view;
        if (fv < 0 || fv > 2) fv = 0;
        float fv_w = (float)gui_text_measure(fv_labels[fv], font_size) + 24;
        if (fv_w < 118.0f) fv_w = 118.0f;
        const float fv_y = control_y;
        decoder->overlay.fields_rect = (Rectangle){x_right - fv_w, fv_y, fv_w, btn_h};
        DrawRectangleRounded(decoder->overlay.fields_rect, 0.15f, 4,
                             fv ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON_HOVER);
        float tw = (float)gui_text_measure(fv_labels[fv], font_size);
        gui_text_draw(fv_labels[fv], decoder->overlay.fields_rect.x + (fv_w - tw) * 0.5f,
                      fv_y + (btn_h - font_size) * 0.5f, font_size, COLOR_TEXT);
        control_y += btn_h + row_gap;
    }
    int budget=vhs_budget_clamp(app->settings.rf_preview_budget_percent);
    char budget_label[40]; snprintf(budget_label,sizeof(budget_label),"Cores : %.2f",budget/100.0);
    float budget_w=(float)gui_text_measure(budget_label,font_size)+16;
    decoder->overlay.budget_rect=(Rectangle){x_right-budget_w,control_y,budget_w,btn_h};
    DrawRectangleRounded(decoder->overlay.budget_rect,0.15f,4,COLOR_BUTTON_HOVER);
    gui_text_draw(budget_label,decoder->overlay.budget_rect.x+8,control_y+(btn_h-font_size)*.5f,
                  font_size,COLOR_TEXT);
    control_y += btn_h + row_gap;
    // OSD view selector (All / Basic / Off) — a real dropdown so the OSD
    // readout is user-selectable. Renamed from "Stats:" to match the CVBS
    // decoder's OSD naming (user request 2026-11-03). Its popup follows
    // the final control row.
    static const char *stats_names[3] = { "All", "Basic", "Off" };
    int stats_view = decoder->overlay.stats_view;
    if (stats_view < 0 || stats_view > 2) stats_view = 0;
    char stats_label[40];
    snprintf(stats_label, sizeof(stats_label), "OSD: %s", stats_names[stats_view]);
    float stats_w = (float)gui_text_measure(stats_label, font_size) + 16;
    if (stats_w < 96.0f) stats_w = 96.0f;
    decoder->overlay.stats_btn_rect =
        (Rectangle){x_right - stats_w, control_y, stats_w, btn_h};
    Color stats_bg = decoder->overlay.stats_dropdown_open ? COLOR_BUTTON_HOVER : COLOR_BUTTON;
    DrawRectangleRounded(decoder->overlay.stats_btn_rect, 0.15f, 4, stats_bg);
    // No dropdown arrow: it overlapped the centered label; the open state
    // is already indicated by the button highlight (stats_bg) above.
    {
        text_y = control_y + (btn_h - font_size) * 0.5f;
        float sw = (float)gui_text_measure(stats_label, font_size);
        gui_text_draw(stats_label,
                      decoder->overlay.stats_btn_rect.x + (stats_w - sw) * 0.5f,
                      text_y, font_size, COLOR_TEXT);
    }
    // Keep the popup inside shorter panels; hit-testing gives it priority.
    if (decoder->overlay.stats_dropdown_open) {
        const float opt_h = fminf(btn_h + 2.0f, available / 3);
        float menu_y = rf_overlay_menu_y(decoder->overlay.stats_btn_rect, 3 * opt_h, pane_top, pane_bottom);
        for (int i = 0; i < 3; i++) {
            Rectangle opt = {
                decoder->overlay.stats_btn_rect.x,
                menu_y + (float)i * opt_h,
                decoder->overlay.stats_btn_rect.width,
                opt_h
            };
            decoder->overlay.stats_opts_rect[i] = opt;
            bool selected = (stats_view == i);
            bool hover = CheckCollisionPointRec(gui_ui_get_mouse_position(), opt);
            DrawRectangleRec(opt, gui_dropdown_option_color(selected, hover));
            const char *opt_lbl = stats_names[i];
            float ow = (float)gui_text_measure(opt_lbl, font_size);
            gui_text_draw(opt_lbl,
                          opt.x + (opt.width - ow) * 0.5f,
                          opt.y + (opt_h - font_size) * 0.5f,
                          font_size, COLOR_TEXT);
        }
    }

    // Format dropdown options - drawn LAST so no later
    // control can overdraw the popup (see the note at the Format button).
    if (decoder->overlay.tape_dropdown_open) {
        const float opt_h = fminf(btn_h + 2.0f, available / GUI_RF_FAMILY_COUNT);
        float menu_y = rf_overlay_menu_y(decoder->overlay.tape_rect,
                                        GUI_RF_FAMILY_COUNT * opt_h, pane_top, pane_bottom);
        for (gui_rf_family_t i = GUI_RF_FAMILY_VHS; i < GUI_RF_FAMILY_COUNT; ++i) {
            Rectangle opt = { decoder->overlay.tape_rect.x,
                             menu_y + (float)i * opt_h,
                             decoder->overlay.tape_rect.width, opt_h };
            decoder->overlay.tape_opts_rect[i] = opt;
            bool selected = (family == i);
            bool hover = CheckCollisionPointRec(gui_ui_get_mouse_position(), opt);
            DrawRectangleRec(opt, gui_dropdown_option_color(selected, hover));
            float ow = (float)gui_text_measure(family_names[i], font_size);
            gui_text_draw(family_names[i],
                          opt.x + (opt.width - ow) * 0.5f,
                          opt.y + (opt_h - font_size) * 0.5f,
                          font_size, COLOR_TEXT);
        }
    }
}

static void cvbs_vtable_render(void *state, gui_app_t *app, int channel,
                                Rectangle bounds, Color channel_color) {
    (void)channel_color;

    video_panel_state_t *panel = (video_panel_state_t *)state;
    if (!panel) return;

    // Keep all decoders updated while preserving independent state. A
    // playback step-back lead-in is decoded but not shown: the previous
    // picture stays until the step lands (gui_playback_display_hold_channel).
    const bool hold = app && gui_playback_display_hold_channel(app, channel);
    atomic_store(&panel->vhs_fm.decoder.input_supported,atomic_load(&app->rf_preview_input_supported));
    // Paused file playback: the RF Preview picture for the playhead comes
    // from the worker's kept frames when it is there (harrypm 2026-12-04:
    // keep the frames around the playhead so steps are instant), else live.
    // The new picture goes on screen in the frame the channel's other paused
    // panels (the Spectro) show the same playhead (core/gui_step_sync.h).
    bool kept = false, present = true;
    uint64_t cue = 0, at = 0, frame = 0;
    const bool paused_file = app && channel >= 0 && channel < 2 && gui_playback_is_running(app) &&
                             gui_playback_is_channel_paused(app, channel);
    if (paused_file) {
        cue = gui_playback_get_cue_samples_channel(app, channel);
        const uint64_t rate = (uint64_t)atomic_load(&app->rf_source_rate_hz[channel]);
        bool ready = !hold;
        if (rate && panel->vhs_fm.decoder.worker) {
            at = (cue / rate) * GUI_RF_DECODE_RATE_HZ + (cue % rate) * GUI_RF_DECODE_RATE_HZ / rate;
            const bool ntsc = gui_rf_profile_format(gui_vhs_fm_get_profile(&panel->vhs_fm.decoder)) == GUI_RF_NTSC;
            frame = ntsc ? GUI_RF_DECODE_RATE_HZ / 30000u * 1001u : GUI_RF_DECODE_RATE_HZ / 25u;
            if (panel->active_plugin == VIDEO_PLUGIN_VHS_FM) {
                // Ready: the playhead's picture is kept, or (not kept) the
                // decoder has been fed past the playhead and has decoded it
                // all, so the live picture is the playhead's. A step forward
                // has no hold: without this the Spectro showed its window
                // before the frame was decoded.
                const bool caught_up = atomic_load(&s_rf_decode_state[channel]) != 2 &&
                                       atomic_load(&s_rf_fed_end[channel]) > cue;
                ready = gui_vhs_fm_has_step(&panel->vhs_fm.decoder, at, frame) || (!hold && caught_up);
            }
        }
        present = gui_step_sync_present(&app->step_sync, channel, panel, cue, ready);
    }
    if (present) {
        if (!hold) {
            gui_cvbs_swap_buffers(&panel->cvbs.decoder);
            gui_cvbs_swap_buffers(&panel->tape_decode.decoder);
        }
        if (frame) {
            kept = gui_vhs_fm_take_step(&panel->vhs_fm.decoder, at, frame);
            if (kept && panel->active_plugin == VIDEO_PLUGIN_VHS_FM) atomic_store(&s_rf_step_shown[channel], cue + 1);
        }
        if (!kept && !hold) gui_vhs_fm_swap_buffers(&panel->vhs_fm.decoder);
    }
    {   // MISRC_STEP_TRACE=1: the hold and the decoder's frames around a step.
        static int trace = -1;
        if (trace < 0) trace = getenv("MISRC_STEP_TRACE") != NULL;
        if (trace && app && panel->active_plugin == VIDEO_PLUGIN_VHS_FM && panel->vhs_fm.decoder.worker &&
            channel >= 0 && channel < 2) {
            static bool was_hold[2];
            static uint64_t last_gen[2], last_drop[2], last_shown[2];
            gui_rf_preview_stats_t st;
            gui_rf_preview_worker_get_stats(panel->vhs_fm.decoder.worker, &st);
            if (hold != was_hold[channel] || st.generation != last_gen[channel] ||
                st.blocks_dropped != last_drop[channel] ||
                panel->vhs_fm.decoder.generation != last_shown[channel]) {
                last_shown[channel] = panel->vhs_fm.decoder.generation;
                fprintf(stderr, "[STEP] t=%.3f ch=%d frame=%llu hold=%d present=%d kept=%d worker gen=%llu end=%llu shown gen=%llu end=%llu cue=%llu "
                        "dropped=%llu resets=%llu locked=%d\n", GetTime(), channel, (unsigned long long)app->step_sync.frame,
                        (int)hold, (int)present, (int)kept,
                        (unsigned long long)st.generation, (unsigned long long)st.frame_end_sample,
                        (unsigned long long)panel->vhs_fm.decoder.generation,
                        (unsigned long long)panel->vhs_fm.decoder.stats.frame_end_sample,
                        (unsigned long long)gui_playback_get_cue_samples_channel(app, channel),
                        (unsigned long long)st.blocks_dropped, (unsigned long long)st.resets,
                        (int)st.decode.h_locked);
                was_hold[channel] = hold;
                last_gen[channel] = st.generation;
                last_drop[channel] = st.blocks_dropped;
            }
        }
    }

    if (panel->active_plugin == VIDEO_PLUGIN_VHS_FM) {
        gui_vhs_fm_render_frame(&panel->vhs_fm.decoder, bounds.x, bounds.y,
                                bounds.width, bounds.height, panel->chrome.controls_hidden);
        render_vhs_decoder_overlay(panel, app, bounds);
        return;
    }

    cvbs_decoder_t *decoder = video_panel_active_decoder(panel);
    // 50 Ω mode only on a DdD source; a mode left on (e.g. the device or
    // file changed) is switched off, not left running hidden.
    const bool allow_50ohm = app && s_ddd_query && s_ddd_query(app, channel);
    if (decoder && !allow_50ohm && decoder->receiver) {
        while (atomic_flag_test_and_set(&app->panel_config_lock)) thrd_sleep_ms(1);
        cvbs_receiver_t *retired = cvbs_switch_receiver(decoder, NULL);
        atomic_flag_clear(&app->panel_config_lock);
        cvbs_receiver_destroy(retired);
    }
    if (!decoder) {
        const char *msg = "Video Decoder Not Available";
        int w = MeasureText(msg, 12);
        DrawRectangleRec(bounds, (Color){20, 20, 20, 255});
        DrawText(msg, (int)(bounds.x + bounds.width/2 - w/2),
                 (int)(bounds.y + bounds.height/2 - 6), 12, (Color){150, 150, 150, 255});
        return;
    }

    // Chrome-hide (shared panel state): the decoded picture stays, but the
    // OSD text and the control buttons hide until a double-click restores.
    gui_cvbs_render_frame_impl(decoder, bounds.x, bounds.y, bounds.width, bounds.height,
                               !panel->chrome.controls_hidden);
    if (panel->chrome.controls_hidden) {
        // No controls rendered this frame: keep click gating consistent.
        decoder->overlay.is_visible = false;
    } else {
        render_cvbs_system_overlay(decoder, bounds.x, bounds.y, bounds.width, allow_50ohm);
    }
}

void gui_cvbs_set_ddd_query(bool (*query)(gui_app_t *app, int channel)) {
    s_ddd_query = query;
}

//-----------------------------------------------------------------------------
// Interaction Functions
//-----------------------------------------------------------------------------

static gui_rf_ld_audio_t vhs_next_ld_audio(gui_rf_ld_audio_t mode, bool ntsc) {
    switch (mode) {
        case GUI_RF_LD_AUDIO_DIGITAL:
            if (gui_rf_preview_worker_ld_dts_available()) return GUI_RF_LD_AUDIO_DTS;
            /* fall through */
        case GUI_RF_LD_AUDIO_DTS:
            return ntsc ? GUI_RF_LD_AUDIO_AC3 : GUI_RF_LD_AUDIO_ANALOG;
        case GUI_RF_LD_AUDIO_AC3:
            return ntsc ? GUI_RF_LD_AUDIO_ANALOG : GUI_RF_LD_AUDIO_DIGITAL;
        default:
            return GUI_RF_LD_AUDIO_DIGITAL;
    }
}

static bool cvbs_vtable_handle_click(void *state, gui_app_t *app, int channel,
                                      Vector2 mouse_pos, Rectangle bounds) {
    (void)app;
    (void)channel;
    video_panel_state_t *panel = (video_panel_state_t *)state;
    if (!panel) return false;

    if (panel->active_plugin == VIDEO_PLUGIN_VHS_FM) {
        vhs_fm_decoder_t *vhs = &panel->vhs_fm.decoder;
        if (!CheckCollisionPointRec(mouse_pos, bounds)) {
            // Click outside the panel resets double-click tracking.
            panel->chrome.last_click_ms = 0;
            return false;
        }

        bool chrome_visible = vhs->overlay.is_visible && !panel->chrome.controls_hidden;
        // An open popup owns clicks, including when it opens above the button.
        if (chrome_visible && vhs->overlay.stats_dropdown_open) {
            panel->chrome.last_click_ms = 0;
            for (int i = 0; i < 3; i++) {
                if (CheckCollisionPointRec(mouse_pos, vhs->overlay.stats_opts_rect[i])) {
                    vhs->overlay.stats_view = i;
                    vhs->overlay.stats_dropdown_open = false;
                    return true;
                }
            }
            // Button or outside click closes the dropdown.
            vhs->overlay.stats_dropdown_open = false;
            return true;
        }
        // The open Format popup owns clicks, including when it overlaps controls.
        if (chrome_visible && vhs->overlay.tape_dropdown_open) {
            panel->chrome.last_click_ms = 0;
            for (gui_rf_family_t i = GUI_RF_FAMILY_VHS; i < GUI_RF_FAMILY_COUNT; ++i) {
                if (CheckCollisionPointRec(mouse_pos, vhs->overlay.tape_opts_rect[i])) {
                    if (i != vhs->overlay.selected_tape) {
                        vhs->overlay.selected_tape = i;
                        gui_vhs_fm_set_format(vhs, vhs->overlay.selected_system);
                    }
                    vhs->overlay.tape_dropdown_open = false;
                    return true;
                }
            }
            // Click outside the options closes the dropdown.
            vhs->overlay.tape_dropdown_open = false;
            return true;
        }
        // Control clicks first (only while the controls are shown) so a
        // double-click ON a control never toggles the chrome.
        if (chrome_visible && CheckCollisionPointRec(mouse_pos, vhs->overlay.button_rect)) {
            panel->chrome.last_click_ms = 0;
            video_panel_activate_plugin(panel, video_panel_next_plugin(panel->active_plugin));
            return true;
        }
        if (chrome_visible && CheckCollisionPointRec(mouse_pos,vhs->overlay.tape_rect)) {
            panel->chrome.last_click_ms=0;
            vhs->overlay.tape_dropdown_open = !vhs->overlay.tape_dropdown_open;
            return true;
        }
        if (chrome_visible && vhs->overlay.selected_tape == GUI_RF_FAMILY_BETAMAX &&
            CheckCollisionPointRec(mouse_pos,vhs->overlay.beta_preset_rect)) {
            panel->chrome.last_click_ms=0;
            gui_vhs_fm_set_beta_preset(vhs, (vhs->overlay.beta_preset + 1) % GUI_BETA_PRESET_COUNT);
            return true;
        }
        if (chrome_visible && vhs->overlay.selected_tape == GUI_RF_FAMILY_VHS &&
            CheckCollisionPointRec(mouse_pos,vhs->overlay.vhs_preset_rect)) {
            panel->chrome.last_click_ms=0;
            gui_vhs_fm_set_vhs_preset(vhs, (vhs->overlay.vhs_preset + 1) % GUI_VHS_PRESET_COUNT);
            return true;
        }
        if (chrome_visible && vhs->overlay.selected_tape == GUI_RF_FAMILY_8MM &&
            CheckCollisionPointRec(mouse_pos,vhs->overlay.mm8_preset_rect)) {
            panel->chrome.last_click_ms=0;
            gui_vhs_fm_set_8mm_preset(vhs, (vhs->overlay.mm8_preset + 1) % GUI_8MM_PRESET_COUNT);
            return true;
        }
        if (chrome_visible && vhs->overlay.selected_tape==GUI_RF_FAMILY_LASERDISC &&
            CheckCollisionPointRec(mouse_pos,vhs->overlay.ld_audio_rect)) {
            panel->chrome.last_click_ms=0;
            bool ntsc = gui_vhs_fm_get_profile(vhs) == GUI_RF_PROFILE_NTSC_LASERDISC;
            vhs->overlay.ld_audio = vhs_next_ld_audio(vhs->overlay.ld_audio, ntsc);
            if (vhs->worker && vhs->worker==s_rf_audio_source) {
                for (int i=0; i<2*PANEL_SLOT_MAX; ++i)
                    if (s_rf_bindings[i] && s_rf_bindings[i]->worker==vhs->worker)
                        s_rf_bindings[i]->overlay.ld_audio=vhs->overlay.ld_audio;
            }
            gui_video_update_rf_routes(app);
            return true;
        }
        if (chrome_visible && CheckCollisionPointRec(mouse_pos,vhs->overlay.budget_rect)) {
            panel->chrome.last_click_ms = 0;
            app->settings.rf_preview_budget_percent=
                vhs_budget_next(vhs_budget_clamp(app->settings.rf_preview_budget_percent));
            return true;
        }
        if (chrome_visible && CheckCollisionPointRec(mouse_pos, vhs->overlay.format_rect)) {
            panel->chrome.last_click_ms = 0;
            gui_vhs_fm_cycle_system(vhs);
            return true;
        }
        if (chrome_visible && CheckCollisionPointRec(mouse_pos, vhs->overlay.stats_btn_rect)) {
            panel->chrome.last_click_ms = 0;
            vhs->overlay.stats_dropdown_open = true;
            return true;
        }
        // Frame display mode: cycle Active <-> Full (whole-line decode window
        // for VBI + sync tip + colour burst).
        if (chrome_visible && CheckCollisionPointRec(mouse_pos, vhs->overlay.frame_rect)) {
            panel->chrome.last_click_ms = 0;
            gui_vhs_fm_set_frame_mode(vhs, vhs->overlay.frame_mode == 1 ? 0 : 1);
            return true;
        }
        if (chrome_visible && CheckCollisionPointRec(mouse_pos, vhs->overlay.fields_rect)) {
            panel->chrome.last_click_ms = 0;
            vhs->overlay.field_view = (vhs->overlay.field_view + 1) % 3;
            vhs->texture_dirty = true;   // re-upload the current frame in the new row order
            return true;
        }

        // Double-click anywhere else on the panel toggles ALL overlay
        // chrome (buttons + stats) for a clean video preview — and restores
        // it while hidden, since the control checks above are skipped then.
        return video_panel_chrome_toggle_on_click(panel, mouse_pos);
    }
    cvbs_decoder_t *decoder = video_panel_active_decoder(panel);
    if (!decoder) return false;
    // Click outside the panel resets double-click tracking (VHS FM parity).
    if (!CheckCollisionPointRec(mouse_pos, bounds)) {
        panel->chrome.last_click_ms = 0;
        return false;
    }
    bool tape_ui = (panel->active_plugin == VIDEO_PLUGIN_TAPE_DECODE);
    video_tape_plugin_t *tape_plugin = &panel->tape_decode;
    // Control clicks only while the overlay chrome is shown: is_visible is
    // set by the render path and cleared while hidden, and controls_hidden
    // closes the stale-rect window between a hide toggle and the next
    // render. Every control hit resets the double-click tracker so a
    // double-click ON a control never toggles the chrome; while hidden the
    // guards skip all control checks and the click falls through to the
    // shared double-click restore at the bottom.
    bool chrome_visible = decoder->overlay.is_visible && !panel->chrome.controls_hidden;
    // System dropdown options (0=PAL, 1=NTSC, 2=SECAM - the same value
    // space as gui_cvbs_set_format and the tape format selector). Checked
    // FIRST: System is the top control, so its open list lies over the
    // buttons below it and must own clicks there (harrypm 2026-11-19).
    if (chrome_visible && decoder->overlay.system_dropdown_open) {
        int option_count = cvbs_system_option_count(decoder);
        for (int i = 0; i < option_count; i++) {
            if (CheckCollisionPointRec(mouse_pos, decoder->overlay.system_options_rect[i])) {
                panel->chrome.last_click_ms = 0;
                while (atomic_flag_test_and_set(&app->panel_config_lock)) thrd_sleep_ms(1);
                decoder->overlay.selected_system = i;
                if (tape_ui) {
                    // Keep the tape format selector in sync (identical value
                    // space); apply_runtime_args re-derives everything.
                    decoder->overlay.selected_tape_format = i;
                    video_tape_apply_runtime_args(tape_plugin, "overlay_system_click");
                } else {
                    gui_cvbs_set_format(decoder, i);
                    // Persist the user's pick BOTH ways: the app setting
                    // (the budget button's pattern - the exit-time save
                    // writes it, and the next launch's panels start in this
                    // system) and the live session default (so a panel
                    // re-created mid-session - e.g. a genuinely fresh view
                    // state after a cache eviction - also starts in it).
                    if (app) app->settings.video_system = i;
                    gui_cvbs_set_default_system(i);
                }
                atomic_flag_clear(&app->panel_config_lock);
                decoder->overlay.system_dropdown_open = false;
                return true;
            }
        }
        // Click outside the list closes it (the System button's own
        // toggle below handles a click on the button).
        if (!CheckCollisionPointRec(mouse_pos, decoder->overlay.system_btn_rect))
            decoder->overlay.system_dropdown_open = false;
    }

    // Decoder button: cycle between independent plugin decoders.
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.decoder_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        video_plugin_kind_t next = video_panel_next_plugin(panel->active_plugin);
        video_panel_activate_plugin(panel, next);
        decoder = video_panel_active_decoder(panel);
        if (decoder) {
            cvbs_trace_mode_watch(decoder, "overlay_decoder_switch");
        }
        return true;
    }

    // Tape family dropdown button (Tape mode only)
    if (chrome_visible && tape_ui && CheckCollisionPointRec(mouse_pos, decoder->overlay.tape_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.tape_dropdown_open = !decoder->overlay.tape_dropdown_open;
        decoder->overlay.tape_format_dropdown_open = false;
        decoder->overlay.system_dropdown_open = false;
        return true;
    }

    // Tape format dropdown button (PAL/NTSC/SECAM, Tape mode only)
    if (chrome_visible && tape_ui && CheckCollisionPointRec(mouse_pos, decoder->overlay.tape_format_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.tape_format_dropdown_open = !decoder->overlay.tape_format_dropdown_open;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.system_dropdown_open = false;
        return true;
    }

    // Tape speed mode button (SP/LP/ELP, Tape mode only)
    if (chrome_visible && tape_ui && CheckCollisionPointRec(mouse_pos, decoder->overlay.tape_mode_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        cvbs_tape_mode_t old_mode = decoder->tape_mode;
        if (decoder->tape_mode == CVBS_TAPE_MODE_SP) {
            decoder->tape_mode = CVBS_TAPE_MODE_LP;
        } else if (decoder->tape_mode == CVBS_TAPE_MODE_LP) {
            decoder->tape_mode = CVBS_TAPE_MODE_ELP;
        } else {
            decoder->tape_mode = CVBS_TAPE_MODE_SP;
        }
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        decoder->overlay.system_dropdown_open = false;
        if (old_mode != decoder->tape_mode) {
            TraceLog(LOG_INFO,
                     "CVBS MODE TRACE: source=overlay_click field=tape_mode old=%s new=%s",
                     cvbs_tape_mode_name(old_mode),
                     cvbs_tape_mode_name(decoder->tape_mode));
        }
        video_tape_apply_runtime_args(tape_plugin, "overlay_tape_mode_click");
        cvbs_trace_mode_watch(decoder, "overlay_tape_mode_click");
        return true;
    }

    // Colour mode button: toggle Auto <-> Off (burst-gated baseband chroma
    // vs the exact legacy grayscale)
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.colour_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->colour_mode = (decoder->colour_mode == CVBS_COLOUR_AUTO)
                                ? CVBS_COLOUR_OFF : CVBS_COLOUR_AUTO;
        decoder->prev_burst_valid = 0;  // mode switch breaks the V-switch chain
        return true;
    }

    // OSD mode button: cycle OFF -> MINIMAL -> STATS -> OFF
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.osd_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.system_dropdown_open = false;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        if (decoder->osd_mode == CVBS_OSD_OFF) {
            decoder->osd_mode = CVBS_OSD_MINIMAL;
        } else if (decoder->osd_mode == CVBS_OSD_MINIMAL) {
            decoder->osd_mode = CVBS_OSD_STATS;
        } else {
            decoder->osd_mode = CVBS_OSD_OFF;
        }
        return true;
    }

    // Tape family dropdown options
    if (chrome_visible && tape_ui && decoder->overlay.tape_dropdown_open) {
        cvbs_tape_format_t values[] = {
            CVBS_TAPE_FORMAT_VHS,
            CVBS_TAPE_FORMAT_SVHS,
            CVBS_TAPE_FORMAT_BETAMAX,
            CVBS_TAPE_FORMAT_VIDEO8,
            CVBS_TAPE_FORMAT_HI8,
            CVBS_TAPE_FORMAT_UMATIC
        };
        for (int i = 0; i < 6; i++) {
            if (CheckCollisionPointRec(mouse_pos, decoder->overlay.tape_options_rect[i])) {
                panel->chrome.last_click_ms = 0;
                cvbs_tape_format_t old_format = decoder->tape_format;
                decoder->tape_format = values[i];
                decoder->overlay.tape_dropdown_open = false;
                if (old_format != decoder->tape_format) {
                    TraceLog(LOG_INFO,
                             "CVBS MODE TRACE: source=overlay_click field=tape_format old=%s new=%s",
                             cvbs_tape_format_name(old_format),
                             cvbs_tape_format_name(decoder->tape_format));
                }
                video_tape_apply_runtime_args(tape_plugin, "overlay_tape_format_click");
                cvbs_trace_mode_watch(decoder, "overlay_tape_format_click");
                return true;
            }
        }
        // Click outside dropdown closes it
        decoder->overlay.tape_dropdown_open = false;
    }

    // Tape format dropdown options (PAL/NTSC/SECAM)
    if (chrome_visible && tape_ui && decoder->overlay.tape_format_dropdown_open) {
        for (int i = 0; i < 3; i++) {
            if (CheckCollisionPointRec(mouse_pos, decoder->overlay.tape_format_options_rect[i])) {
                panel->chrome.last_click_ms = 0;
                decoder->overlay.selected_tape_format = i;
                decoder->overlay.system_dropdown_open = false;
                decoder->overlay.tape_format_dropdown_open = false;
                video_tape_apply_runtime_args(tape_plugin, "overlay_tape_system_click");
                cvbs_trace_mode_watch(decoder, "overlay_tape_system_click");
                return true;
            }
        }
        // Click outside dropdown closes it
        decoder->overlay.tape_format_dropdown_open = false;
    }

    // Frame mode button: toggle Active <-> Full
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.frame_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        cvbs_frame_view_t next_mode = (decoder->frame_view_mode == CVBS_FRAME_VIEW_ACTIVE)
                                      ? CVBS_FRAME_VIEW_FULL
                                      : CVBS_FRAME_VIEW_ACTIVE;
        decoder->overlay.system_dropdown_open = false;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        gui_cvbs_set_frame_view_mode(decoder, next_mode);
        return true;
    }

    if (chrome_visible && !tape_ui &&
        CheckCollisionPointRec(mouse_pos, decoder->overlay.receiver_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        video_panel_close_all_dropdowns(panel);
        bool enable = decoder->receiver == NULL;
        cvbs_receiver_t *replacement = enable ? cvbs_receiver_create() : NULL;
        if (enable && !replacement) return true;
        // Only swap decoder state under the panel lock. A retiring worker
        // may still be sorting a window, so join it after releasing the lock.
        while (atomic_flag_test_and_set(&app->panel_config_lock)) thrd_sleep_ms(1);
        cvbs_receiver_t *retired = cvbs_switch_receiver(decoder, replacement);
        atomic_flag_clear(&app->panel_config_lock);
        cvbs_receiver_destroy(retired);
        return true;
    }

    // Field view button: cycle Frame -> Split -> Field
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.fields_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.system_dropdown_open = false;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        decoder->field_view = (decoder->field_view + 1) % 3;
        return true;
    }

    // Levels mode button: toggle Auto <-> Fixed
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.level_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.system_dropdown_open = false;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        const char *source = tape_ui
                             ? "overlay_tape_level_click"
                             : "overlay_level_click";
        while (atomic_flag_test_and_set(&app->panel_config_lock)) thrd_sleep_ms(1);
        cvbs_decoder_cycle_level_mode(decoder, source);
        if (tape_ui) {
            video_tape_apply_runtime_args(tape_plugin, source);
        }
        atomic_flag_clear(&app->panel_config_lock);
        return true;
    }

    // Sync mode button: toggle Auto <-> Fixed
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.sync_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.system_dropdown_open = false;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        const char *source = tape_ui
                             ? "overlay_tape_sync_click"
                             : "overlay_sync_click";
        cvbs_decoder_cycle_sync_mode(decoder, source);
        return true;
    }

    // System button: toggle dropdown
    if (chrome_visible && CheckCollisionPointRec(mouse_pos, decoder->overlay.system_btn_rect)) {
        panel->chrome.last_click_ms = 0;
        decoder->overlay.system_dropdown_open = !decoder->overlay.system_dropdown_open;
        decoder->overlay.tape_dropdown_open = false;
        decoder->overlay.tape_format_dropdown_open = false;
        return true;
    }

    // Double-click anywhere else on the panel toggles ALL overlay chrome
    // (buttons + OSD text) for a clean video preview — and restores it while
    // hidden, since the control checks above are skipped when hidden.
    return video_panel_chrome_toggle_on_click(panel, mouse_pos);
}

//-----------------------------------------------------------------------------
// Vtable Definition
//-----------------------------------------------------------------------------

// Double-click chrome-hide state, for the grid's pop-out button.
static bool cvbs_vtable_chrome_hidden(void *state) {
    const video_panel_state_t *p = (const video_panel_state_t *)state;
    return p && p->chrome.controls_hidden;
}

static const panel_vtable_t s_cvbs_vtable = {
    .chrome_hidden = cvbs_vtable_chrome_hidden,
    .name = "Video",

    // Lifecycle
    .create = cvbs_vtable_create,
    .destroy = cvbs_vtable_destroy,
    .clear = cvbs_vtable_clear,

    // Processing
    .process = cvbs_vtable_process,

    // Rendering
    .render = cvbs_vtable_render,
    .render_overlay = NULL,  // Overlay is rendered in cvbs_vtable_render

    // Interaction
    .handle_click = cvbs_vtable_handle_click,
    .handle_scroll = NULL,

    // Menus (TODO: implement panel-owned system selector)
    .get_menu_count = NULL,
    .get_menu = NULL,
};

//-----------------------------------------------------------------------------
// Generator System Follow
//-----------------------------------------------------------------------------

// Switch EVERY Video panel's decoder previews to the Test Gen system
// (0=PAL, 1=NTSC, 2=SECAM, 3=MESECAM): the CVBS composite decoder, the
// Tape Decode plugin (same value space; MESECAM maps to SECAM there) and
// the tape RF preview profile (with worker rebinding; MESECAM takes the
// MESECAM_VHS profile). Called from the Gen box on the waveform panel
// (UI thread) after it updates settings.video_system. The user can
// override any panel manually at any time (the panel selectors keep
// working); the NEXT Gen change flips the panels again — "switch to the
// generator mode when the signal changes, allow user override once
// flipped". Also makes newly created panels start in the generator's
// system.
// Registered by the feed-driven panels (composite vectorscope, waveform
// monitor): runtime hooks so the decoder core never links their render code.
static void (*s_feed_follow[PANEL_VIEW_COUNT])(void *state, int system_select);

void gui_video_follow_generator_system(gui_app_t *app, int system) {
    // 0..3 (3=MESECAM, RF-only: composite decodes SECAM). The old <= 2
    // guard silently dropped the MESECAM Gen step so the FM decoder never
    // followed it (user report 2026-11-03).
    if (!app || system < 0 || system > 3) return;

    bool any = false;
    while (atomic_flag_test_and_set(&app->panel_config_lock)) {
        /* spin */
    }
    channel_panel_config_t *configs[2] = { &app->panel_config_a,
                                           &app->panel_config_b };
    for (int ch = 0; ch < 2; ch++) {
        channel_panel_config_t *cfg = configs[ch];
        for (int slot = 0; slot < panel_slot_count(cfg); slot++) {
            panel_view_type_t view = panel_slot_view(cfg, slot);
            void *state = panel_slot_state(cfg, slot);
            /* MESECAM (3) is RF-only - the composite side decodes SECAM. */
            int composite_system = (system == 3) ? 2 : system;
            if ((unsigned)view < PANEL_VIEW_COUNT && s_feed_follow[view] && state) {
                /* Feed-driven panels (vectorscope, waveform monitor):
                 * applied on their decode thread. */
                s_feed_follow[view](state, composite_system);
                continue;
            }
            if (view != PANEL_VIEW_CVBS || !state) continue;
            video_panel_state_t *panel = (video_panel_state_t *)state;

            /* CVBS composite decoder: mirror the System dropdown action. */
            gui_cvbs_set_format(&panel->cvbs.decoder, composite_system);

            /* Tape Decode plugin: same value space + runtime args. */
            panel->tape_decode.decoder.overlay.selected_system = composite_system;
            panel->tape_decode.decoder.overlay.selected_tape_format = composite_system;
            video_tape_apply_runtime_args(&panel->tape_decode,
                                          "generator_follow");

            /* The generator drives tape RF. Keep the selected LaserDisc system. */
            int profile_before = (int)gui_vhs_fm_get_profile(&panel->vhs_fm.decoder);
            if (panel->vhs_fm.decoder.overlay.selected_tape != GUI_RF_FAMILY_LASERDISC)
                gui_vhs_fm_set_format(&panel->vhs_fm.decoder, system);
            int profile_after = (int)gui_vhs_fm_get_profile(&panel->vhs_fm.decoder);
            TraceLog(LOG_INFO,
                     "GEN FOLLOW: ch=%d slot=%d system=%d rf_profile %d -> %d",
                     ch, slot, system, profile_before, profile_after);
            any = true;
        }
    }
    atomic_flag_clear(&app->panel_config_lock);

    /* Re-derive the per-channel RF preview worker routes so a changed VHS
     * FM profile rebinds its worker. Same call the overlay clicks rely on
     * the main loop for; invoked here on the UI thread. */
    if (any) {
        gui_video_update_rf_routes(app);
    }

    /* Panels created later this session start in the generator's system. */
    gui_cvbs_set_default_system(system);
}

int gui_video_testgen_rf(gui_app_t *app, int channel, int system, int gen_format, bool only_rf) {
    if (!app || channel < 0 || channel > 1 || system < 0 || system > 3) return 0;
    // Test Gen formats: 0 VHS, 1 S-VHS, 2 Betamax, 3 Video8, 4 Hi8.
    static const char *const fam_token[5] = { "vhs", "vhs", "betamax", "video8", "hi8" };
    if (gen_format < 0 || gen_format > 4) gen_format = 0;
    char spec[64];
    if (channel == 0)   // CH1 carries CVBS (composite has no MESECAM: SECAM)
        snprintf(spec, sizeof(spec), "cvbs:%s", s_video_sys_names[system == 3 ? 2 : system]);
    else
        snprintf(spec, sizeof(spec), "rf:%s:%s", s_video_sys_names[system], fam_token[gen_format]);
    int changed = 0;
    while (atomic_flag_test_and_set(&app->panel_config_lock)) {
        /* spin */
    }
    channel_panel_config_t *cfg = channel ? &app->panel_config_b : &app->panel_config_a;
    for (int slot = 0; slot < panel_slot_count(cfg); slot++) {
        if (panel_slot_view(cfg, slot) != PANEL_VIEW_CVBS) continue;
        video_panel_state_t *panel = (video_panel_state_t *)panel_slot_state(cfg, slot);
        if (!panel) continue;
        if (only_rf && (atomic_load(&panel->active_plugin) != VIDEO_PLUGIN_VHS_FM ||
                        panel->vhs_fm.decoder.overlay.selected_tape == GUI_RF_FAMILY_LASERDISC))
            continue;
        if (!gui_video_panel_restore(panel, spec, strlen(spec))) continue;
        if (channel == 1 && gen_format <= 1)
            gui_vhs_fm_set_vhs_preset(&panel->vhs_fm.decoder,
                                      gen_format == 1 ? GUI_VHS_PRESET_SVHS : GUI_VHS_PRESET_VHS);
        changed++;
    }
    atomic_flag_clear(&app->panel_config_lock);
    if (changed) {
        gui_video_update_rf_routes(app);
        fprintf(stderr, "[AUTO] Test Gen: CH%c Video -> %s\n", channel ? 'B' : 'A', spec);
    }
    return changed;
}

//-----------------------------------------------------------------------------
// Composite feed: the CVBS plugin's exact decode pipeline (fixed-rate soxr
// resampler + decoder) for panels that need a locked composite decode
// without the Video panel (the composite vectorscope).
//-----------------------------------------------------------------------------

struct gui_cvbs_feed {
    video_cvbs_plugin_t plugin;
};

void gui_cvbs_set_vectorscope_follow(void (*follow)(void *state, int system_select)) {
    s_feed_follow[PANEL_VIEW_VECTORSCOPE] = follow;
}

void gui_cvbs_set_feed_follow(panel_view_type_t view,
                              void (*follow)(void *state, int system_select)) {
    if ((unsigned)view < PANEL_VIEW_COUNT && view != PANEL_VIEW_CVBS) s_feed_follow[view] = follow;
}

gui_cvbs_feed_t *gui_cvbs_feed_create(void) {
    gui_cvbs_feed_t *feed = (gui_cvbs_feed_t *)calloc(1, sizeof(*feed));
    if (!feed) return NULL;
    if (!video_cvbs_plugin_init(&feed->plugin)) {
        free(feed);
        return NULL;
    }
    return feed;
}

void gui_cvbs_feed_destroy(gui_cvbs_feed_t *feed) {
    if (!feed) return;
    video_cvbs_plugin_destroy(&feed->plugin);
    free(feed);
}

void gui_cvbs_feed_process(gui_cvbs_feed_t *feed, const int16_t *samples,
                           size_t count, uint32_t sample_rate) {
    if (feed) video_cvbs_plugin_process(&feed->plugin, samples, count, sample_rate);
}

cvbs_decoder_t *gui_cvbs_feed_decoder(gui_cvbs_feed_t *feed) {
    return feed ? &feed->plugin.decoder : NULL;
}

void gui_cvbs_feed_set_pixels(gui_cvbs_feed_t *feed, bool wanted) {
    if (feed) feed->plugin.decoder.pixels_wanted = wanted;
}

void gui_cvbs_feed_set_system(gui_cvbs_feed_t *feed, int system_select) {
    if (!feed) return;
    gui_cvbs_set_format(&feed->plugin.decoder, system_select);
}

//-----------------------------------------------------------------------------
// Registration
//-----------------------------------------------------------------------------

void gui_cvbs_panel_register(void) {
    panel_register(PANEL_VIEW_CVBS, &s_cvbs_vtable);
}
