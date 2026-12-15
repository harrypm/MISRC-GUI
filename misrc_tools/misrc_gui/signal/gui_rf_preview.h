#ifndef GUI_RF_PREVIEW_H
#define GUI_RF_PREVIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GUI_RF_DECODE_RATE_HZ 20000000u
#define GUI_RF_ED_BETA_RATE_HZ 20000000u
#define GUI_RF_FRAME_MAX_WIDTH 768
/* Full-frame mode weaves every field line: PAL needs 2x313 = 626 rows. */
#define GUI_RF_FRAME_MAX_HEIGHT 640

/* VHS/CVBS studio-swing display mapping for the ACTIVE area (Active and Full
 * modes alike). Beta profiles retain their validated full-range active mapping. tbc-tools' makeYuvRangeScale convention — black lifted above the
 * display floor like a production monitor, white with headroom, sync below
 * black clamped at the floor — punched up from the pure 16..235 transfer per
 * user GUI feedback (the picture read as washed out): blacks sit a little
 * deeper and whites a little hotter while ~4% footroom and headroom remain
 * (sync tip -40 IRE still clamps at 0, ~110 IRE overshoots still reach 255).
 * Single source shared by the renderer and the synthetic-test oracle so the
 * two can never drift apart. */
#define RF_DISPLAY_BLACK_255 10.0
#define RF_DISPLAY_WHITE_255 245.0
static inline double rf_display_level(double y01) {
    if (y01 < 0.0) y01 = 0.0;
    double level = (RF_DISPLAY_BLACK_255
                    + (RF_DISPLAY_WHITE_255 - RF_DISPLAY_BLACK_255) * y01) / 255.0;
    return level > 1.0 ? 1.0 : level;
}

/* Hybrid Full-mode background levels, in the IRE domain - shared by the RF
 * preview's profiles and the CVBS full-frame decode so the two decoders can
 * never drift apart. Translated from tbc-tools OutputWriter's fixed 16-bit
 * TBC offsets (commit 063d83e: NTSC 0x0d48, PAL 0x0708) through the canonical
 * VHS-composite IRE calibration in tbc-tools' sample metadata (NTSC 0 IRE
 * = 18048 / 100 IRE = 51200, PAL 0 IRE = 16384 / 100 IRE = 54016), then into
 * each decoder's own level domain. NTSC: (3400-18048)/331.52 = -44.1843 IRE;
 * PAL: (1800-16384)/376.32 = -38.7543 IRE. Like tbc-tools' full-range RGB
 * hybrid path, the span maps the whole demod range onto display 0..1:
 * 65535/331.52 = 197.680 IRE (NTSC), 65535/376.32 = 174.147 IRE (PAL).
 * Result: 0 IRE blanking renders as a ~57/255 dark grey band; NTSC sync
 * tips (-40 IRE) sit ~4 IRE above the background black and stay faintly
 * visible, while PAL's deeper tip clamps at the floor - the
 * CRT/production-panel VBI contrast of tbc-tools' hybrid mode.
 * Full-frame DISPLAY ASPECT now lives in gui_rf_preview_geometry.h
 * (gui_rf_preview_full_frame_aspect), shared with the CVBS full-frame
 * view so the two decoders' Full modes render identical geometry. */
#define RF_HYBRID_BLACK_IRE_PAL  (-38.7543)
#define RF_HYBRID_SPAN_IRE_PAL   (174.147)
#define RF_HYBRID_BLACK_IRE_NTSC (-44.1843)
#define RF_HYBRID_SPAN_IRE_NTSC  (197.680)

typedef enum { GUI_RF_PAL = 0, GUI_RF_NTSC = 1 } gui_rf_format_t;
/* RF modulation profiles are independent of PAL/NTSC field geometry. */
typedef enum {
    GUI_RF_PROFILE_PAL_VHS = 0,
    GUI_RF_PROFILE_NTSC_VHS,
    GUI_RF_PROFILE_NTSC_BETAMAX,
    GUI_RF_PROFILE_NTSC_BETAMAX_HIFI,
    GUI_RF_PROFILE_NTSC_SUPERBETA,
    GUI_RF_PROFILE_NTSC_SUPERBETA_HIFI,
    GUI_RF_PROFILE_SECAM_VHS,
    GUI_RF_PROFILE_MESECAM_VHS,
    GUI_RF_PROFILE_NTSC_ED_BETA,
    GUI_RF_PROFILE_PAL_SVHS,
    GUI_RF_PROFILE_NTSC_SVHS,
    GUI_RF_PROFILE_PAL_LASERDISC,
    GUI_RF_PROFILE_NTSC_LASERDISC,
    GUI_RF_PROFILE_NTSC_VHS_HIFI,
    GUI_RF_PROFILE_PAL_VHS_HIFI,
    /* 8mm video with its in-band AFM Hi-Fi (1.5 / 1.7 MHz). Appended so the
     * persisted and network profile IDs above never move. */
    GUI_RF_PROFILE_PAL_VIDEO8,
    GUI_RF_PROFILE_NTSC_VIDEO8,
    GUI_RF_PROFILE_PAL_HI8,
    GUI_RF_PROFILE_NTSC_HI8,
    GUI_RF_PROFILE_COUNT
} gui_rf_profile_t;

static inline bool gui_rf_profile_is_audio_only(gui_rf_profile_t profile) {
    return profile == GUI_RF_PROFILE_NTSC_VHS_HIFI || profile == GUI_RF_PROFILE_PAL_VHS_HIFI;
}
static inline bool gui_rf_profile_is_hi8(gui_rf_profile_t profile) {
    return profile == GUI_RF_PROFILE_PAL_HI8 || profile == GUI_RF_PROFILE_NTSC_HI8;
}
static inline bool gui_rf_profile_is_8mm(gui_rf_profile_t profile) {
    return profile == GUI_RF_PROFILE_PAL_VIDEO8 || profile == GUI_RF_PROFILE_NTSC_VIDEO8 ||
           gui_rf_profile_is_hi8(profile);
}
typedef struct gui_rf_decoder gui_rf_decoder_t;

/* Scope feed (harrypm 2026-11-26: the Vectorscope and WFM work on the RF
 * Preview's decoded output on the same channel). While a sink is set, the
 * field renderer hands it every rendered row of PAL / NTSC (VHS, S-VHS,
 * Beta, ED Beta, LaserDisc) fields: the time-base-corrected luma in IRE and
 * the burst-locked chroma U / V (BT.601, units of the 100 IRE span - the
 * decoder's burst-normalised colour, PAL V-switch removed). Callbacks run
 * on the decoder (RF worker) thread and must not block. SECAM has no feed. */
typedef struct {
    const float *ire, *u, *v;     /* count samples each */
    int count;
    double t0_us, dt_us;          /* sample i at t0 + i*dt us after 0H */
    double line_us, active_start_us, active_end_us;
    int line;                     /* field line number */
    int format;                   /* gui_rf_format_t */
    bool picture;                 /* an active-picture line */
    bool color;                   /* u / v valid (burst locked) */
} gui_rf_scope_line_t;
typedef struct {
    void *ctx;
    void (*begin_field)(void *ctx);
    void (*line)(void *ctx, const gui_rf_scope_line_t *line);
    /* parity: the ending field's frame-row parity; field1_parity: ITU field 1's. */
    void (*end_field)(void *ctx, int parity, int field1_parity);
} gui_rf_scope_sink_t;
/* Any thread; the sink must outlive its use (gui_rf_scopes.c: static). */
/* Decode thread only: while muted, decoded fields are not sent to the scope
 * sink (input decoded ahead of a paused playhead). */
void gui_rf_decoder_set_scope_muted(gui_rf_decoder_t *decoder, bool muted);
/* Decode thread only: while on, a frame is always field 1 then field 2 (the
 * Spectro's frame), whichever field the decoder locked on first; a field 2
 * then field 1 pair is not published. Paused file stepping only (harrypm
 * 2026-12-04: Spectro lines must match the dropouts in the picture). */
void gui_rf_decoder_set_field1_first(gui_rf_decoder_t *decoder, bool on);
void gui_rf_decoder_set_scope_sink(gui_rf_decoder_t *decoder, const gui_rf_scope_sink_t *sink);

typedef struct {
    bool h_locked;
    bool v_locked;
    bool color_locked;
    uint64_t hsync_count;
    uint64_t vsync_count;
    uint64_t fields_decoded;
    int last_field_parity;   // parity of the newest rendered field (0 = even frame rows)
    double line_period_us;
    uint64_t frames_decoded;
    /* Reset-scoped diagnostic events. A V candidate is three consecutive
     * broad pulses at half-line cadence. Accepted fields have a measured line
     * map; rejected counts discarded candidate/reconstruction attempts, with
     * mutually exclusive cadence, parity/reference, and line-map reasons.
     * Color losses count transitions from locked to unlocked, not gray rows.
     * The worker accumulates deltas across resets for session totals. */
    uint64_t vsync_candidates;
    uint64_t fields_accepted;
    uint64_t fields_rejected;
    uint64_t reject_cadence;
    uint64_t reject_parity;
    uint64_t reject_line_map;
    uint64_t color_losses;
    char last_reject_reason[96];
    char last_color_loss_reason[96];
    char reason[96];
} gui_rf_decode_status_t;

/* RGBA is borrowed for the duration of the callback. Rows retain their
 * original field parity: no bob, interpolation, or deinterlacing is applied. */
typedef void (*gui_rf_frame_callback_t)(void *context, const uint8_t *rgba,
                                      int width, int height, uint64_t end_sample,
                                      const gui_rf_decode_status_t *status);

/* Invalid profiles are rejected; reset_profile leaves existing state intact. */
gui_rf_decoder_t *gui_rf_decoder_create_profile(gui_rf_profile_t profile);
/* ITU field 1's parity (frame rows y*2+parity) - the Spectro's f1 - and the
 * Split / Field texture row of a frame row with top_parity's rows on top. */
int gui_rf_field1_parity(gui_rf_profile_t profile);
int gui_rf_split_row(int row, int frame_rows, int top_parity, int *top_rows);
void gui_rf_decoder_reset_profile(gui_rf_decoder_t *decoder, gui_rf_profile_t profile);
// RF input rate required by the decoder. All profiles use 20 MSPS; ED Beta
// and S-VHS use a wide-passband converter before reduced-rate preview filters.
uint32_t gui_rf_profile_video_rate_hz(gui_rf_profile_t profile);
gui_rf_format_t gui_rf_profile_format(gui_rf_profile_t profile);
const char *gui_rf_profile_name(gui_rf_profile_t profile);
/* Only these profiles enable the separate Beta Hi-Fi audio path. */
bool gui_rf_profile_has_hifi(gui_rf_profile_t profile);
/* Compatibility entry points select the original VHS SP profiles. */
gui_rf_decoder_t *gui_rf_decoder_create(gui_rf_format_t format);
void gui_rf_decoder_destroy(gui_rf_decoder_t *decoder);
void gui_rf_decoder_reset(gui_rf_decoder_t *decoder, gui_rf_format_t format);
/* Frame display mode: Active (profile active lines/horizontal window, the
 * default) or Full (whole frame from the field boundary including the VBI,
 * with the horizontal window widened to the full line so the sync tip and
 * the color burst render with their decoded chroma). Full weaves every
 * field line, so the frame height is twice the taller parity's line count
 * (PAL 626, NTSC 526 rows). Unmeasured VBI lines (EQ/broad pulse rows
 * carry no H anchors) use nominal line positions. */
void gui_rf_decoder_set_frame_mode(gui_rf_decoder_t *decoder, bool full_frame);
// first_sample/count use the profile's video input rate. Frame callback
// end_sample always uses the common 20 MSPS media clock, including ED Beta.
void gui_rf_decoder_process(gui_rf_decoder_t *decoder, const float *samples,
                            size_t count, uint64_t first_sample,
                            gui_rf_frame_callback_t callback, void *context);
void gui_rf_decoder_get_status(const gui_rf_decoder_t *decoder,
                               gui_rf_decode_status_t *status);

/* Optional second thread that pipelines the decoder: the runner computes the
 * 20 MSPS front end (RF band, Y/C mixers and lowpass filters) of the next
 * chunk while the caller's thread runs the 5 MSPS back end of the current
 * one. start() must run job(arg) on another thread and return; wait()
 * returns once that job has finished. Both are called only from inside
 * gui_rf_decoder_process, on the caller's thread, strictly paired. Frame
 * callbacks and all sync/field state stay on the caller's thread and each
 * block still completes before process returns (no added latency). The
 * staged front end runs with or without a runner on SSE2 builds (inline
 * when absent), so x86 output never depends on thread availability; scalar
 * (ARM) builds stage only while a runner is attached. Versus the older fused
 * loop only last-bit float rounding moves (-ffast-math codegen, SSE2 4-lane
 * IQ filters). Packed-SIMD Beta/SECAM and ED Beta keep their fused loop.
 * NULL detaches; the caller owns the runner's lifetime. */
typedef struct {
    void (*start)(void *context, void (*job)(void *arg), void *arg);
    void (*wait)(void *context);
    void *context;
} gui_rf_lane_runner_t;
void gui_rf_decoder_set_lane_runner(gui_rf_decoder_t *decoder,
                                    const gui_rf_lane_runner_t *runner);

#endif
