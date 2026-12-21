/*
 * MISRC GUI - CVBS Video Decoder Module
 *
 * Decodes composite video (PAL/NTSC) from raw ADC samples.
 * Uses software PLL for H-sync tracking and provides frame buffer display.
 */

#ifndef GUI_CVBS_H
#define GUI_CVBS_H

#include "../core/gui_app.h"
#include "gui_trigger.h"
#include "../visualization/panel_interface.h"
#include "raylib.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>

//-----------------------------------------------------------------------------
// Panel Interface Registration
//-----------------------------------------------------------------------------

// Register the CVBS panel vtable with the panel registry.
// Call this once at startup.
void gui_cvbs_panel_register(void);

//-----------------------------------------------------------------------------
// Video Format Constants
//-----------------------------------------------------------------------------

// Video format detection
typedef enum {
    CVBS_FORMAT_UNKNOWN,
    CVBS_FORMAT_PAL,
    CVBS_FORMAT_NTSC,
    CVBS_FORMAT_SECAM
} cvbs_format_t;

// Frame dimensions
#define CVBS_FRAME_WIDTH      720   // Active-area horizontal resolution
#define CVBS_PAL_HEIGHT       576   // 625-line PAL/SECAM active lines
#define CVBS_NTSC_HEIGHT      486   // 525-line NTSC active lines
#define CVBS_PAL_FULL_WIDTH_4FSC   1135  // Full PAL line width at 4fsc
#define CVBS_NTSC_FULL_WIDTH_4FSC   910  // Full NTSC line width at 4fsc
#define CVBS_PAL_FULL_HEIGHT        625  // Full PAL frame lines
#define CVBS_NTSC_FULL_HEIGHT       525  // Full NTSC frame lines
#define CVBS_MAX_WIDTH         CVBS_PAL_FULL_WIDTH_4FSC
#define CVBS_MAX_HEIGHT        CVBS_PAL_FULL_HEIGHT

// Line counts (used for 625-line / 525-line mode naming)
#define CVBS_PAL_TOTAL_LINES  625   // 625-line PAL/SECAM
#define CVBS_NTSC_TOTAL_LINES 525   // 525-line NTSC
#define CVBS_PAL_ACTIVE_LINES 576
#define CVBS_NTSC_ACTIVE_LINES 486

// Timing at 40 MSPS (from gui_trigger.h constants)
#define CVBS_SAMPLES_PER_LINE_PAL   CVBS_PAL_LINE_SAMPLES    // 2560
#define CVBS_SAMPLES_PER_LINE_NTSC  CVBS_NTSC_LINE_SAMPLES   // 2540

//-----------------------------------------------------------------------------
// Decoder State Structures
//-----------------------------------------------------------------------------

// Frame synchronization state
typedef struct {
    cvbs_format_t format;          // Detected video format
    int total_lines;               // Total lines per frame (525/625)
    int active_lines;              // Active video lines (486/576)
    int current_line;              // Current line being decoded (0-based)
    int current_field;             // Current field (0=odd/first, 1=even/second)
    bool in_vsync;                 // Currently in vertical sync region
    bool frame_complete;           // A complete frame is ready for display
    int frames_decoded;            // Total frames decoded
} cvbs_frame_state_t;

// OSD mode controls how much status text is overlaid on the video.
typedef enum {
    CVBS_OSD_OFF     = 0,  // no overlay
    CVBS_OSD_MINIMAL = 1,  // deinterlacer + timing
    CVBS_OSD_STATS   = 2,  // detailed statistics
} cvbs_osd_mode_t;

// Frame view mode controls active-area vs full-frame geometry.
typedef enum {
    CVBS_FRAME_VIEW_ACTIVE = 0,  // Active video only (720x576 / 720x486)
    CVBS_FRAME_VIEW_FULL   = 1,  // Full line/frame geometry (4fsc width, 625/525 lines)
} cvbs_frame_view_t;

// Video level mode controls whether black/white/sync levels keep adapting
// each field (AUTO) or are held fixed after lock (FIXED).
// "After lock" is literal: Fixed shows the adapting levels until
// CVBS_FIXED_FIELDS whole fields in a row have measured the same reference
// with the line timing and the decoder's own levels settled, takes its levels
// from the last of them, and holds them from then on (through a signal loss
// too). If no such run comes within CVBS_FIXED_MAX_WAIT whole fields, it
// holds what Auto shows then. Switching to Fixed while a picture is up holds
// what is on screen. The rule and what it was measured against: "LEVELS:
// FIXED LATCHES AFTER LOCK" in gui_cvbs.c.
typedef enum {
    CVBS_LEVEL_MODE_AUTO  = 0,
    CVBS_LEVEL_MODE_FIXED = 1,
} cvbs_level_mode_t;
// Sync mode controls whether H/V lock timing keeps adapting (AUTO)
// or uses a fixed lock profile once stable (FIXED).
typedef enum {
    CVBS_SYNC_MODE_AUTO  = 0,
    CVBS_SYNC_MODE_FIXED = 1,
} cvbs_sync_mode_t;

// Decoder family used by preview path.
// CVBS preserves existing behavior; TAPE enables tape-oriented preview tuning.
typedef enum {
    CVBS_DECODER_MODE_CVBS = 0,
    CVBS_DECODER_MODE_TAPE = 1,
} cvbs_decoder_mode_t;

// Tape family selector (aligned with tape-decode-rs family naming where practical).
typedef enum {
    CVBS_TAPE_FORMAT_VHS = 0,
    CVBS_TAPE_FORMAT_SVHS,
    CVBS_TAPE_FORMAT_BETAMAX,
    CVBS_TAPE_FORMAT_VIDEO8,
    CVBS_TAPE_FORMAT_HI8,
    CVBS_TAPE_FORMAT_UMATIC,
} cvbs_tape_format_t;

// Tape speed mode selector.
typedef enum {
    CVBS_TAPE_MODE_SP = 0,
    CVBS_TAPE_MODE_LP,
    CVBS_TAPE_MODE_ELP,
} cvbs_tape_mode_t;

// Software PLL state for H-sync tracking
typedef struct {
    // Core PLL state
    double phase;                  // Current phase within line (0 to line_period)
    double line_period;            // Nominal line period in samples (2560 PAL, 2540 NTSC)
    double freq_adjust;            // Fine frequency adjustment (±small value)

    // Phase correction
    double phase_error;            // Last phase error (for derivative term)
    double phase_integral;         // Integrated phase error (for I term)

    // Lock detection
    int good_sync_count;           // Consecutive syncs within tolerance
    int bad_sync_count;            // Consecutive syncs out of tolerance
    bool locked;                   // True if PLL is locked
    int lines_since_lock;          // Good syncs since the last lock (rate
                                   // refinement settle gate)

    // Line tracking
    int current_line;              // Current line number in field (0-312 for PAL)
    int samples_in_line;           // Samples processed in current line
    size_t total_samples;          // Total samples processed (for debug)
} cvbs_pll_state_t;

// Colour decode mode: Auto decodes burst-gated baseband chroma; Off keeps
// the legacy grayscale output exactly.
typedef enum {
    CVBS_COLOUR_OFF = 0,
    CVBS_COLOUR_AUTO = 1,
} cvbs_colour_mode_t;

// SECAM FM-chroma decimated-line capacity: a full 4fsc line (1135) decimated
// by 4 plus the FIR settle margin.
#define CVBS_SECAM_MAX_DEC 304

// SECAM FM-chroma state (the tbc-tools secamdecoder pipeline ported to the
// streaming real-time decode; see the SECAM section in gui_cvbs.c and the
// reference tbc-tools/src/tbc-chroma-decoder/secamdecoder.cpp). Field-level
// calibration locks ONE FIELD BEHIND (the reference's last-good-reuse
// semantics adapted to a live stream): the previous field's porch
// measurements fix the carrier pair / block offset / line identification
// that demodulates the current field, while each line's own porch median
// still tracks wow/flutter per line (the reference's smoothed rowZero).
typedef struct {
    // Per-field accumulators (reset at each field boundary)
    double porch_freq[320];      // Median discriminated porch Hz per field line
    double porch_env[320];       // Mean analytic envelope per field line
    bool   row_valid[320];       // Porch envelope over the validity gate
    int    rows;                 // Field lines recorded
    double centre_env_median;    // Median active-envelope (killer reference)
    double centre_freq[320];     // Mean discriminated centre frequency (ident)
    double centre_env[320];      // Mean centre envelope (ident gates)

    // Locked for the current field (committed at field start)
    double fob, for_;            // Locked (or nominal) rest carriers
    double carrier_offset;       // Hz from the nominal block centre
    bool   calibrated;           // The locked pair is a measurement
    bool   dr_on_even;           // D'R on even field lines (identification)
    double ident_confidence;     // The winning vote's majority share
    int    ident_source;         // 0 porch, 1 content median, 2 bottles
    double noise_mad_hz;         // Porch MAD (concealment overshoot term)

    // Last-good reuse (a field whose pair fails the gates keeps the last)
    bool   have_last_good;
    double last_good_fob, last_good_for;

    // Per-line streaming rings: the CONCEALED DEMOD of the previous
    // same-component line (deviation units - the click-concealment row-2
    // borrow domain).
    float  prev_demod[2][CVBS_SECAM_MAX_DEC]; // [0] last D'B, [1] last D'R
    int    prev_dec_count[2];    // Decimated samples held per ring row
    // One-line hold: the previous same-component line's FINAL (u01/v01
    // units) - [0] D'B, [1] D'R - and the de-emphasis IIR state carried
    // across lines. Per decoder: as file-scope copies, the Video and Vector
    // panels' SECAM decoders (both on the display thread, chunk after
    // chunk) handed each other their last line at every chunk boundary.
    float  hold_final[2][CVBS_SECAM_MAX_DEC];
    int    hold_count[2];
    bool   hold_picture[2];      // That held line was a picture line (its colour is real)
    bool   line_pair_valid;      // This line's held component came from a picture line
    double deemph_x1, deemph_y1;
    unsigned filters_gen;        // Shared filter-cache generation this state follows

    // Filter cache: rebuilt when the locked carrier offset moves
    bool   filters_ready;
    double filter_offset;        // The offset the coefficients were built for

    // Diagnostics (SECAMDIAG-equivalent, surfaced via get_secam_diag)
    int    fields_calibrated;
    int    fields_reused;
    int    fields_nominal;
} cvbs_secam_state_t;

// Short, uniformly sampled ADC windows for raw rolling preview.
typedef struct {
    int16_t samples[6 * 256];      // Six 64 us lines at up to 4 MSPS
    int count;
    unsigned skip;
    size_t last_end, last_window, last_match;
    uint16_t matched_windows;
    uint16_t picture_windows;
    uint16_t noisy_windows; // Failed ADC windows without a quiet pulse-width interval
    bool reacquiring_slice;
    bool reslice_on_train; // Raw field ended without credible horizontal sync
    size_t last_depth_pos, last_edge;
    int tip_width; // In decimated samples at the current probe rate
    int last_depth;  // ADC counts from the most recent matching window
    size_t previous_line_end;
    int16_t previous_line_means[64]; // Binned ADC line preceding a free-running field boundary
    bool previous_line_h;
} cvbs_raw_h_probe_t;

// VBI / field sync state (persistent across buffers). Ported from the
// verified VHS FM decoder model (gui_rf_preview.c): pulses are classified
// by WIDTH (EQ 2.35us / H 4.7us / broad ~27.3us), field parity comes from the
// first-EQ-to-last-H phase (half-line vs integer), the field boundary is
// placed exactly (first_eq - boundary*line), and the next train's cadence
// is validated against 312.5/262.5 lines per field.
typedef struct {
    int last_kind;                 // 0 none, 1 EQ, 2 H, 3 broad
    size_t last_pulse_pos;         // Start position of the last classified pulse
    // Pulse classification state (per low pulse, driven on its rising edge)
    bool in_pulse;                 // Currently inside a low pulse
    size_t pulse_start;            // Sample position where the pulse began
    double pulse_start_sub;        // Sub-sample pulse-start position (linear
                                   // threshold-crossing interpolation): the
                                   // integer crossing quantization is
                                   // +-0.5 samples per pulse and every sync
                                   // edge feeds the PLL snap, so without it
                                   // the converged line period carries the
                                   // quantization bias
    size_t last_h_pos;             // Start of the last classified H pulse
    cvbs_raw_h_probe_t raw_h_probe;
    uint32_t lines_with_h;         // One bit per PLL line with at least one classified H pulse
    uint32_t lines_at_h_cadence;   // H edges separated by one physical line
    size_t last_classified_pos;    // Start of the last EQ-or-H classified pulse
                                   // (rate self-calibration spacing source; any
                                   // classified pulse counts because a wrong
                                   // declared rate reclassifies H as EQ)
    // Pre-EQ train tracking
    int eq_run;                     // Consecutive EQ pulses in the current train
    int good_h;                     // H pulses seen since the last EQ/broad pulse
    int v_run;                      // Consecutive broad pulses in the confirmed VBI train
    size_t first_eq_pos;            // Start of the first EQ in the current candidate train
    // Candidate / committed field geometry (global sample positions)
    bool have_field;                // A field start has been committed
    size_t field_start;             // Committed field start position
    int field_parity;               // 0 = first/odd field, 1 = second/even field
    // Diagnostics (surfaced in the OSD stats)
    int vsync_candidates;           // EQ trains observed
    int fields_accepted;           // Field boundaries committed
    int fields_rejected;            // Rejected boundary candidates
    int reject_cadence;             // Rejected for cadence outside profile
    int reject_parity;              // Rejected for parity phase/cadence errors
    char last_reject_reason[80];    // Last rejection reason
    // Measured time between consecutive vertical-interval broad-pulse
    // trains (us), from a slicer of its own (cvbs_field_detect), so it is
    // valid when the decoder runs the wrong standard (PAL ~20000, NTSC
    // ~16683). Read by the composite vectorscope's Auto system detection.
    // Field-period detector (Auto system): its own tip-relative slicer,
    // independent of the decoder's standard and committed levels.
    double fp_tip, fp_peak;         // Peak-hold sync tip / signal peak
    bool fp_init, fp_in_low;
    size_t fp_low_start;            // Current low run's start
    size_t fp_last_broad;           // Last broad pulse start
    size_t fp_pair_pos;             // Newest broad of a half-line PAIR
    size_t broad_train_pos;         // First broad of the last train
    double last_field_us;
    uint32_t field_measures;        // Increments with each measurement
    // Raw-sample ring (by global sample index) for the H-edge refinement
    // (cvbs_refine_h_edge): the classified pulse's own tip / front porch.
    int16_t h_ring[8192];          // CVBS_H_RING: raw samples by global index
                                   // (H-edge refinement; picture chroma comb
                                   // reads 1-2 lines back)
} cvbs_vsync_state_t;

// Histogram-based level detection buffer size
#define CVBS_LEVEL_SAMPLE_BUFFER_SIZE  16384  // ~0.4ms of samples at 40 MSPS

// Levels: Fixed waiting to latch: what the last whole, settled fields measured
// (the back porch level on the direct path, the mean sync span on the 50 ohm
// receiver) and how many whole fields have gone by. One rule for both latches:
// cvbs_fixed_wait_field in gui_cvbs.c.
#define CVBS_FIXED_FIELDS 3
typedef struct {
    double ref[CVBS_FIXED_FIELDS - 1]; // The fields before this one, oldest first
    int count;                     // How many of them are there (consecutive)
    int waited;                    // Whole fields seen since the wait began
} cvbs_fixed_wait_t;

// Adaptive threshold state (histogram-based)
typedef struct {
    int16_t sync_tip;              // Estimated sync tip level (lowest ~5%)
    int16_t blanking;              // Estimated blanking level (~30%)
    int16_t black;                 // Estimated black level
    int16_t white;                 // Estimated white level (highest ~95%)
    int16_t threshold;             // Current sync threshold
    // Per-field porch (back porch, true 0 IRE blanking) accumulation: the
    // porch is flat, chroma-free and ramp-free, so its mean is the most
    // robust blanking estimate on colour signals (the histogram's
    // second-lowest peak runs below true blank on saturated chroma).
    // Gated on PLL lock, which keeps acquisition lines out of it. The first
    // fields after lock can still read high: the line period is converging
    // and the window sits a few samples late (porch_settled_lines).
    int64_t porch_sum;             // Per-field porch sample sum
    int porch_count;               // Per-field porch sample count
    int porch_lines;               // Per-field count of the lines behind porch_sum (lines
                                   // decoded under PLL lock): tells a whole locked field
                                   // from a partial one for the Levels: Fixed latch
    int porch_settled_lines;       // Those of them whose porch window was where it belongs
                                   // (line start within the window's trim of the sync)
    cvbs_fixed_wait_t fixed_wait;  // Levels: Fixed waiting to latch (commit_adaptive_levels)
    int64_t porch_sum_clean;       // Same, lines within ~4 IRE of the committed
    int porch_count_clean;         // blanking (excludes a post-VBI baseline sag)
    int16_t porch_level;           // Committed porch estimate (EMA-smoothed)
    bool porch_valid;              // At least one field committed porch data
    // Per-field FILTERED (luma-domain) maximum: the sync lowpass removes the
    // chroma, so this tracks the true luma peak (the white-bar plateau),
    // immune to the raw max's chroma/noise overshoot.
    int16_t luma_max;              // Per-field filtered-domain maximum
    bool luma_max_valid;           // Filtered max seen this field
    // Per-field sample buffer for histogram analysis
    int16_t *level_sample_buf;     // Buffer for histogram samples (allocated)
    size_t level_sample_count;     // Current count of samples in buffer
    int subsample_counter;         // Counter for subsampling
} cvbs_adaptive_levels_t;

// Line buffer size - stores one complete line of samples for decoding
// We need this because H-sync edges may not align with buffer boundaries.
// Sized for a full PAL line at the highest supported rate (200 MSPS = 12800
// samples) so rate awareness never truncates the line.
#define CVBS_LINE_BUFFER_SIZE   13100

// Main decoder structure
typedef struct cvbs_receiver cvbs_receiver_t;

typedef struct cvbs_decoder {
    // Track whether we've received each field for the current frame
    bool field_ready[2];
    int field_line_count[2];         // Valid decoded row count in each field buffer
    bool last_weave;                 // Last deinterlace pass wove both fields (OSD)
    uint64_t field_sequence;          // Monotonic sequence number for completed fields
    uint64_t field_last_update_seq[2];// Last sequence value written to each field buffer
    // Frame state
    struct cvbs_ntsc_history *ntsc_history;
    bool ntsc_wait_for_anchor;
    cvbs_receiver_t *receiver;     // Opt-in NTSC/PAL 50-ohm receiver
    cvbs_frame_state_t state;

    // Decoder configuration
    cvbs_decoder_mode_t decoder_mode;   // CVBS vs Tape decoder path
    cvbs_tape_format_t tape_format;     // Tape family preset
    cvbs_tape_mode_t tape_mode;         // SP/LP/ELP
    cvbs_osd_mode_t osd_mode;           // Off / Minimal / Stats
    cvbs_frame_view_t frame_view_mode;  // Active-only vs full-frame view
    int field_view;                     // CVBS_FIELD_VIEW_*: Frame / Split / Field
    cvbs_level_mode_t level_mode;       // Auto-adaptive vs fixed video levels
    cvbs_sync_mode_t sync_mode;         // Auto-adaptive vs fixed H/V sync behavior
    bool fixed_levels_valid;            // Fixed mode has latched levels from signal
                                        // (false in Fixed = not locked yet: adapting levels shown)
    int16_t fixed_black_level;          // Latched black level used in fixed mode
    int16_t fixed_white_level;          // Latched white level used in fixed mode
    bool fixed_sync_locked;             // FIXED mode has acquired lock and frozen line period
    double fixed_line_period;           // Frozen line period used while fixed sync lock is active
    double fixed_period_ema;            // Slow EMA of good-sync phase error = the frozen
                                       // period's sub-sample residual (rate refinement)
    int fixed_bad_syncs;                // Consecutive bad H-syncs while fixed lock is active
    int16_t fixed_sync_threshold;      // Latched sync threshold used while fixed lock is active

    // Field buffers (grayscale, 720 x field_height each)
    // Each field buffer stores half the vertical resolution
    uint8_t *field_buffer[2];      // [0]=even/first field, [1]=odd/second field
    int field_height;              // Height of each field (288 PAL, 243 NTSC)

    // Deinterlaced frame buffer (720 x full_height)
    uint8_t *frame_buffer;         // Deinterlaced output frame
    int frame_width;               // Active: 720, Full: 910/1135 (NTSC/PAL 4fsc)
    int frame_height;              // Active: 486/576, Full: 525/625

    // Double buffering for thread-safe display
    // Display thread writes to back buffer, render thread reads from front
    uint8_t *display_front;        // Front buffer - read by render thread
    uint8_t *display_back;         // Back buffer - written by display thread
    atomic_int display_ready;      // 1 when back buffer has new frame to swap
    bool hold_frame_for_relock;    // Keep the front buffer through a 50-ohm switch
    int display_back_field;        // field_buffer index of the field that completed display_back
    int display_front_field;       // ... and of display_front (Field view picks its rows)

    /* Optional borrowed RGB24 frame callback; set only while decode is stopped. */
    void (*monitor_frame_sink)(void *context, const uint8_t *rgb,
                               unsigned width, unsigned height, uint64_t timestamp_us);
    void *monitor_frame_sink_context;

    // GPU resources for video display
    Image frame_image;
    Texture2D frame_texture;
    bool texture_valid;

    // Line buffer for cross-boundary line assembly
    int16_t *line_buffer;          // Buffer for current line samples
    int line_buffer_count;         // Samples currently in line buffer

    // Live capture rate (Hz). 0 = not yet known: all timing falls back to the
    // 40 MSPS legacy default until the display thread reports a real rate.
    uint32_t sample_rate_hz;

    // Self-calibrated capture rate (Hz), measured from the H-to-H sync
    // spacing (median-filtered) and refined by the locked PLL's converged
    // line period (AUTO mode: the converged line_period+freq_adjust; FIXED
    // lock: the frozen period plus the good-sync phase-error EMA). The
    // median alone is edge-quantized (real-capture jitter biased it 39.98
    // MHz against a true 40.000 - enough to rotate late-line hues ~10 deg),
    // so the refinement is what makes the hue decode exact. The declared
    // rate above is only a bootstrap: input paths
    // have been measured feeding a 20 MSPS stream while the app-level rate
    // stays at the legacy 40 MSPS default (live capture AND playback) - a
    // wrong declared rate leaves the geometry scale-invariant (every
    // window derives through the same rate) so the picture still looks
    // structurally perfect, but the subcarrier demod's carrier table runs
    // at the wrong frequency and every hue decodes wrong. The measured rate
    // overrides the declared value for every window, the PLL nominal and
    // the demod carrier as soon as it is established.
    uint32_t measured_rate_hz;
    bool measured_rate_valid;
    bool rate_trusted;            // The DECLARED rate is exact by construction
                                   // (the panel plugin's fixed-rate soxr
                                   // resampler output): the rate self-
                                   // calibration (median + refinement) is
                                   // disabled - its own error would override
                                   // an exact rate
    double hh_ring[64];            // Recent classified-pulse spacings (samples)
    int hh_ring_count;
    double hh_period_samples;      // Median spacing = the line period estimate
    int hh_reject_streak;          // Consecutive band rejections (rate-change escape)

    // Colour decode control + per-line chroma reference state. The burst
    // vector is measured per decoded line in the line-local carrier frame;
    // prev_burst_phase carries the PAL V-switch alternation between lines.
    cvbs_colour_mode_t colour_mode; // Auto: burst-gated baseband chroma
    // false = no picture consumer (a vectorscope-only feed): the line decode
    // stops after the sync/porch/vectorscope work and the per-field
    // deinterlace + frame copies are skipped. Measured live 2026-11-16: the
    // Vector panel's own feed cost 1.1 ms of the 1.64 ms frame budget at
    // 40 MSPS with the picture pass it never displayed.
    bool pixels_wanted;
    // Display-thread load shedding (gui_cvbs_set_display_backlog). While
    // the display FIFO backs up, whole frames (both fields) skip the pixel
    // decode; the resampler, sync, PLL, VBI, levels and the vectorscope /
    // WFM taps still see every sample, so the decode is never spliced. The
    // first field decoded after a shed is held until its pair completes:
    // every published picture stays a woven pair of adjacent fields.
    // shed_allowed: set per call by the panel plugin (display thread only).
    bool shed_allowed;
    bool shed_frame;                // this frame's fields skip the pixel decode
    bool shed_hold_publish;         // next decoded field waits for its pair
    uint8_t shed_phase;             // frame counter for the 1-in-N picture pass
    uint32_t frames_shed;           // frames without a picture pass (diagnostics)
    double prev_burst_phase;       // Previous line's burst phase (PAL V-switch)
    int prev_burst_valid;           // Previous line had a usable burst

    // Optional composite vectorscope sink (Vectorscope panel only; NULL =
    // no per-pixel cost). Receives the burst-locked U/V of every active
    // picture pixel and a field-end publish. Set only while stopped.
    struct gui_vectorscope *vscope;
    // Line-locked chroma state for the vectorscope sink (gui_cvbs.c;
    // allocated on the first staged line, freed by gui_cvbs_cleanup).
    struct cvbs_vscope_ll *vscope_ll;
    // Optional waveform monitor sink (WFM panel only; NULL = no per-line
    // cost): every locked line on its sub-sample 0H grid plus a field-end
    // publish (gui_wfm.h). Set only while stopped.
    struct gui_wfm *wfm;

    // SECAM FM-chroma state (active when the format is CVBS_FORMAT_SECAM and
    // colour_mode is AUTO; see cvbs_secam_state_t above)
    cvbs_secam_state_t secam;

    // Software PLL and sync detection (persistent across buffers)
    cvbs_adaptive_levels_t adaptive;   // Adaptive threshold tracking
    cvbs_pll_state_t pll;              // Software PLL for H-sync
    cvbs_vsync_state_t vsync;          // V-sync detection state

    // Lowpass filter state for sync detection (fixed-point Q16)
    int32_t lpf_state;             // IIR lowpass filter accumulator (Q16 fixed-point)

    // Edge detection state (persistent across buffers)
    bool last_filtered_above;      // Was last filtered sample above threshold?
    size_t global_sample_pos;      // Global sample position counter

    // H-sync pulse tracking
    bool in_hsync_pulse;           // Currently inside a potential H-sync pulse
    size_t hsync_pulse_start;      // Sample position where H-sync pulse started

    // V-sync detector state (separate from H-sync)
    size_t vsync_last_edge_pos;    // Position of last falling edge for V-sync

    // Sync tracking state
    cvbs_levels_t levels;          // Current signal levels
    int lines_since_vsync;         // Lines counted since last V-sync detection

    // Per-line DC restoration (the back-porch clamp a hardware sync
    // separator performs). dc_offset = this line's measured back-porch
    // level minus the field-committed blanking (adaptive.porch_level), in
    // raw counts; it shifts the sync slicing threshold for the following
    // edges and the line's own luma black. Measured on the EBU HackDAC
    // capture: the signal baseline sags >20 IRE right after the vertical
    // broad pulses (AC coupling) and recovers over ~30 lines - with a fixed
    // threshold the H syncs of field lines 8-31 were never seen (blanking
    // below the threshold) and lines 32-55 sliced 11..1 samples late, each
    // decoded line's origin following that error (the top-of-picture
    // horizontal shift decaying over ~20 rows).
    double dc_offset;
    bool dc_offset_valid;

    // Statistics
    int sync_errors;               // Count of sync detection failures
    int format_changes;            // Count of format auto-detections
    int stream_jumps;              // Locked H syncs > 0.3 line off prediction =
                                   // sample-stream discontinuities (feed drops)

    // Debug statistics
    struct {
        int fields_decoded;            // Total fields successfully decoded
        int vsync_found;               // V-sync detection count
        int hsyncs_last_field;         // H-syncs found in last field
        int last_half_line_count;      // Half-line count from last V-sync
        int log_counter;               // Per-instance debug log counter
        bool mode_trace_initialized;   // CVBS mode transition trace initialized
        int last_decoder_mode;         // Last observed cvbs_decoder_mode_t value
        int last_tape_format;          // Last observed cvbs_tape_format_t value
        int last_tape_mode;            // Last observed cvbs_tape_mode_t value
        int last_level_mode;           // Last observed cvbs_level_mode_t value
        int last_sync_mode;            // Last observed cvbs_sync_mode_t value
        bool last_fixed_sync_locked;   // Last observed fixed-sync lock state
        bool last_fixed_levels_valid;  // Last observed fixed-level latch state
    } debug;

    // UI overlay state (for panel-top controls)
    struct {
        // Buttons (right-aligned vertical): [Decoder], [OSD], [Frame], [Levels], [Sync], [System]
        Rectangle decoder_btn_rect;    // Hit box for decoder mode button
        Rectangle osd_btn_rect;        // Hit box for OSD mode button
        Rectangle frame_btn_rect;      // Hit box for frame mode button
        Rectangle fields_btn_rect;     // Hit box for the field view button
        Rectangle level_btn_rect;      // Hit box for levels mode button
        Rectangle sync_btn_rect;       // Hit box for sync mode button
        Rectangle receiver_btn_rect;
        Rectangle colour_btn_rect;    // Hit box for colour mode button
        Rectangle system_btn_rect;     // Hit box for system selector button
        Rectangle tape_btn_rect;       // Hit box for tape family selector button
        Rectangle tape_format_btn_rect;// Hit box for tape format selector button
        Rectangle tape_mode_btn_rect;  // Hit box for tape mode cycle button

        // Dropdown options for system selector (0=PAL, 1=NTSC, 2=SECAM)
        Rectangle system_options_rect[3];
        // Dropdown options for tape family selector.
        Rectangle tape_options_rect[6];
        // Dropdown options for tape format selector (PAL/NTSC/SECAM).
        Rectangle tape_format_options_rect[3];

        bool is_visible;               // Whether overlay was rendered (for click detection)
        bool system_dropdown_open;     // Whether system dropdown is currently open
        bool tape_dropdown_open;       // Whether tape family dropdown is currently open
        bool tape_format_dropdown_open;// Whether tape format dropdown is currently open
        int selected_system;           // 0=PAL, 1=NTSC, 2=SECAM (the CVBS-mode
                                       // System selector's pick; the button
                                       // label itself tracks the decoder's
                                       // ACTUAL format)
        int selected_tape_format;      // 0=PAL, 1=NTSC, 2=SECAM
    } overlay;
} cvbs_decoder_t;

//-----------------------------------------------------------------------------
// Initialization and Cleanup
//-----------------------------------------------------------------------------

// Initialize decoder with maximum dimensions
// Returns true on success, false on allocation failure
bool gui_cvbs_init(cvbs_decoder_t *decoder);

/* Callback executes synchronously on decoder worker; must not block.
 * Set/unset only before/after decoding, never concurrently with processing.
 * Pixel pointer is borrowed for the duration of the callback only. */
void gui_cvbs_set_monitor_frame_sink(cvbs_decoder_t *decoder,
    void (*callback)(void *, const uint8_t *, unsigned, unsigned, uint64_t),
    void *context);

// Cleanup decoder resources
void gui_cvbs_cleanup(cvbs_decoder_t *decoder);

// Reset decoder state (clear frame, reset sync)
void gui_cvbs_reset(cvbs_decoder_t *decoder);

// Enable the software 50-ohm receiver for NTSC/PAL CVBS. SECAM switches to PAL.
// Serialize with sample processing and other decoder configuration changes.
bool gui_cvbs_set_50ohms(cvbs_decoder_t *decoder, bool enabled);
// The Video panel shows the 50 Ω control only where query(app, channel)
// says the channel's source is a DdD (device or DdD file); without a query
// it is hidden (harrypm 2026-11-25). App: gui_source_is_ddd.
void gui_cvbs_set_ddd_query(bool (*query)(gui_app_t *app, int channel));

//-----------------------------------------------------------------------------
// Decoding
//-----------------------------------------------------------------------------

// Process a buffer of raw ADC samples at the LIVE capture rate
// (0/invalid falls back to the last known / 40 MSPS default). Every
// profile timing window derives from the rate.
void gui_cvbs_process_buffer(cvbs_decoder_t *decoder,
                              const int16_t *buf, size_t count,
                              uint32_t sample_rate);

// The Video panel's rate conversion in front of gui_cvbs_process_buffer,
// for a decoder fed outside the panel (the network monitor), so it decodes
// at the rates the panel does. By decoder->decoder_mode:
//   CVBS         at the panel's rate just above 4x fsc (14.3 MSPS NTSC,
//                17.9 MSPS PAL / SECAM), the rate trusted;
//   Tape Decode  at its tape family's rate (20 MSPS VHS / Betamax / Video8,
//                24 MSPS S-VHS / Hi8 / U-matic) when the capture is faster,
//                the rate self-calibrated.
// One converter per decoder, used on that decoder's thread only. Reset it
// wherever the decoder is reset (a gap, a mode or settings change), so the
// filter does not carry samples across the cut.
typedef struct gui_cvbs_converter gui_cvbs_converter_t;
gui_cvbs_converter_t *gui_cvbs_converter_create(void);
void gui_cvbs_converter_destroy(gui_cvbs_converter_t *converter);
void gui_cvbs_converter_reset(gui_cvbs_converter_t *converter);
void gui_cvbs_process_converted(cvbs_decoder_t *decoder,
                                gui_cvbs_converter_t *converter,
                                const int16_t *buf, size_t count,
                                uint32_t sample_rate);

// Cumulative throughput profile (microseconds since process start): the
// panel resampler, the per-sample process_buffer pass, the per-line pixel
// decode inside it, and the number of decoded lines. Headless harness
// readout for the real-time budget split; any pointer may be NULL.
void gui_cvbs_profile_get(uint64_t *resample_us, uint64_t *process_us,
                          uint64_t *lines_us, uint64_t *lines);

//-----------------------------------------------------------------------------
// Rendering
//-----------------------------------------------------------------------------

// Swap buffers if new frame available (called from render thread before rendering)
// Copies back buffer to front buffer if display_ready flag is set.
void gui_cvbs_swap_buffers(cvbs_decoder_t *decoder);

// Render the decoded video frame
// Scales to fit within the given rectangle while maintaining aspect ratio
// Call gui_cvbs_swap_buffers() before this to get latest frame.
void gui_cvbs_render_frame(cvbs_decoder_t *decoder,
                            float x, float y, float width, float height);

//-----------------------------------------------------------------------------
// Configuration
//-----------------------------------------------------------------------------

// Set video format manually (PAL/NTSC)
// Uses cvbs_format_select_t from gui_app.h (CVBS_SELECT_PAL/CVBS_SELECT_NTSC)
void gui_cvbs_set_format(cvbs_decoder_t *decoder, int format_select);

// Startup default for the System selector (0=PAL, 1=NTSC, 2=SECAM,
// 3=MESECAM), pushed once from the persisted app settings after
// gui_settings_load; every panel decoder is created in this system
// (MESECAM is RF-only: composite decoders start in SECAM, the RF preview
// starts in the MESECAM profile). The System dropdown's click handler
// persists the user's pick back into the settings.
void gui_cvbs_set_default_system(int system_select);

// Switch every Video panel's decoder previews (CVBS, Tape Decode, VHS FM
// RF) to the Test Gen system (0=PAL, 1=NTSC, 2=SECAM, 3=MESECAM).
// Called by the Gen box on the waveform panel after it changes
// settings.video_system. Manual panel selections keep working between
// generator changes; the next Gen change flips the panels again.
void gui_video_follow_generator_system(gui_app_t *app, int system);
// Test Gen decoders: channel 0 (CVBS) gets the CVBS decoder in the given
// system (0 PAL .. 3 MESECAM, composite MESECAM = SECAM); channel 1 (tape FM
// RF) gets RF Preview in that system with the family / preset of the Test
// Gen tape format (0 VHS, 1 S-VHS, 2 Betamax, 3 Video8, 4 Hi8). only_rf:
// change only panels already on RF Preview (not LaserDisc), for the Gen Fmt
// button.
// Returns the number of Video panels changed.
int gui_video_testgen_rf(gui_app_t *app, int channel, int system, int gen_format, bool only_rf);
// True when --video named a decoder (it then beats the Test Gen default).
bool gui_video_launch_decoder_given(void);

//-----------------------------------------------------------------------------
// Status
//-----------------------------------------------------------------------------

// Get detected format
cvbs_format_t gui_cvbs_get_format(cvbs_decoder_t *decoder);

// Get format name string
const char *gui_cvbs_get_format_name(cvbs_decoder_t *decoder);

// SECAM diagnostics for the OSD/harness: the locked carrier pair, the block
// offset, the identification (D'R-on-even, confidence, source 0/1/2), the
// porch noise MAD, and the cal/reuse/nominal field counters. All zeros
// until the first field commits.
void gui_cvbs_get_secam_diag(cvbs_decoder_t *decoder,
                             double *fob_hz, double *for_hz,
                             double *carrier_offset_hz, int *dr_on_even,
                             double *ident_confidence, int *ident_source,
                             double *noise_mad_hz,
                             int *fields_calibrated, int *fields_reused,
                             int *fields_nominal);

//-----------------------------------------------------------------------------
// Composite feed (the CVBS plugin's decode pipeline without the Video panel)
//-----------------------------------------------------------------------------

// The CVBS plugin's exact decode chain (fixed-rate resampler + decoder),
// created in the persisted default system. Used by the composite vectorscope
// and waveform monitor panels. Not thread-safe: create/destroy/set_system/process on one thread
// (the display thread) or while that thread is not processing.
typedef struct gui_cvbs_feed gui_cvbs_feed_t;
gui_cvbs_feed_t *gui_cvbs_feed_create(void);
void gui_cvbs_feed_destroy(gui_cvbs_feed_t *feed);
void gui_cvbs_feed_process(gui_cvbs_feed_t *feed, const int16_t *samples,
                           size_t count, uint32_t sample_rate);
cvbs_decoder_t *gui_cvbs_feed_decoder(gui_cvbs_feed_t *feed);
// 0=PAL, 1=NTSC, 2=SECAM (the System selector's value space).
void gui_cvbs_feed_set_system(gui_cvbs_feed_t *feed, int system_select);
// Display frame sequence, bumped by panel_process_all once per frame: keys
// the per-frame resample cache shared by the Video and Vector feeds.
extern uint64_t g_cvbs_display_frame_seq;
// Display thread, once per frame: frames queued in the display FIFO
// (including the one about to be processed). Sets the load-shedding level
// the Video panel decoders apply at their next frame start (see
// cvbs_decoder_t.shed_frame). Returns the level (0 = full decode).
int gui_cvbs_set_display_backlog(unsigned frames);
int gui_cvbs_display_shed_level(void);   // the current level (diagnostics)
uint64_t gui_cvbs_display_shed_frames(void);   // display frames processed at level > 0
// Display thread: it discarded `samples` queued input samples per channel
// in one cut (backlog bound). The Video panel feeds extend the cut to a
// whole colour sequence so their decode stays phase-continuous.
void gui_cvbs_note_display_cut(uint64_t samples);
// false: the feed drives a vectorscope only (no picture decode, see
// cvbs_decoder_t.pixels_wanted). Default true.
void gui_cvbs_feed_set_pixels(gui_cvbs_feed_t *feed, bool wanted);

// The composite vectorscope panel registers its Test Gen follow hook here
// (queues a system change 0..2, applied on the panel's decode thread).
void gui_cvbs_set_vectorscope_follow(void (*follow)(void *state, int system_select));

// A Video panel's (PANEL_VIEW_CVBS state) active decoder mode as a field
// locator input (GUI_FIELD_LOCATE_CVBS / _FM: RF Preview and Tape Decode)
// and its system's lines per frame (625 / 525). The Spectro panel keys its
// paused window's field / frame markers to it.
bool gui_video_panel_sync_source(const void *state, int *mode, int *lines_per_frame);
// A Video panel's decoder (0 CVBS, 1 Tape Decode, 2 RF Preview; -1 no
// state) and switching it, as the panel's decoder button does. Saved per
// channel in the settings (video_decoder_a / _b).
int gui_video_panel_get_decoder(const void *state);
// ITU field 1's parity (field_buffer index) in this decoder - the Spectro's
// f1 - and the parity Split draws on top (field 1; gui_cvbs_field_order_test).
int gui_cvbs_field1_parity(const cvbs_decoder_t *decoder);
int gui_cvbs_split_top_parity(const cvbs_decoder_t *decoder);
// Weave row -> parity, and the Split / Field texture row of a frame row.
int gui_cvbs_row_parity(int row);
int gui_cvbs_split_row(int row, int frame_rows, int top_parity, int *top_rows);
// Field view of the Video panel decoders (harrypm 2026-11-19, like
// tbc-analyse): Frame = the woven frame; Split = the two fields stacked
// (the frame-top field above the other, each at field height); Field = the
// newest field alone, stretched (line-doubled) to the frame height.
#define CVBS_FIELD_VIEW_FRAME 0
#define CVBS_FIELD_VIEW_SPLIT 1
#define CVBS_FIELD_VIEW_FIELD 2
// --video-fields frame|split|field: launch state of new Video panels.
bool gui_video_apply_field_view_arg(const char *value);
// --video-frame active|full: Frame of new Video panels (default Full).
bool gui_video_apply_frame_arg(const char *value);
// --video <key=value,...>: decoder mode of new Video panels (harrypm
// 2026-11-27: "all modes should have CLI load commands"): decoder=cvbs|rf,
// system=pal|ntsc|secam|mesecam, format=vhs|betamax|laserdisc (RF Preview).
// Applied at creation and again after a saved setup is restored (the flag
// wins).
bool gui_video_apply_decoder_arg(const char *value);
void gui_video_panel_apply_launch(void *state);
void gui_video_panel_set_decoder(void *state, int decoder);
// A Video slot's saved setup as "<cvbs|tape|rf>:<pal|ntsc|secam|mesecam>:
// <vhs|betamax|laserdisc|->:<frame|split|field>:<active|full>" (the active
// decoder's system, RF format family, field view and Frame mode), and
// restoring one (missing or unknown parts keep the panel's defaults; older
// shorter specs and a bare "rf" still load).
void gui_video_panel_describe(const void *state, char *buf, size_t size);
bool gui_video_panel_restore(void *state, const char *spec, size_t len);
// Same hook for any other panel view driven by its own composite feed (the
// waveform monitor).
void gui_cvbs_set_feed_follow(panel_view_type_t view,
                              void (*follow)(void *state, int system_select));

// UI publishes active routes once per frame. Extraction does not use the display DSP lock.
void gui_video_update_rf_routes(gui_app_t *app);
// For gui_playback_set_decode_busy_query: true while an RF Preview decoder on
// the channel has not yet been fed the stream `epoch` through
// `through_sample`, or still has input to decode. False without one.
bool gui_video_rf_decode_busy(int channel, uint64_t epoch, uint64_t through_sample);
// True when the channel's RF Preview panel is showing the picture for the
// paused playhead `cue_sample` from its kept frames (the step has landed).
bool gui_video_rf_step_shown(int channel, uint64_t cue_sample);
// For gui_playback_set_step_ahead_query (any thread): source samples to feed
// past the paused playhead for the channel's RF Preview workers; 0 = none.
uint64_t gui_video_rf_step_ahead(int channel, uint64_t cue_sample, uint32_t rate_hz);
// For gui_playback_set_rf_preview_query (any thread): an RF Preview panel
// showed the channel in the last drawn frame.
bool gui_video_rf_preview_shown(int channel);
// Any thread (the simulated sources' backpressure): the largest input backlog
// of the routed RF Preview workers in signal us, and their lost input blocks.
void gui_video_rf_queue_status(uint64_t *queued_us, uint64_t *lost_blocks);
// Continuous RF input from extraction; samples are copied into bounded workers.
#include "../processing/gui_rf_preview_worker.h"
void gui_video_reset_rtlsdr(gui_app_t *app);
void gui_video_submit_rtlsdr(gui_app_t *app, const uint8_t *iq, size_t count,
                             const gui_rf_block_info_t *info);
void gui_video_submit_rf(gui_app_t *app, const int16_t *samples_a, const int16_t *samples_b,
                          size_t count_a, size_t count_b, const gui_rf_block_info_t info[2],
                          bool input_supported);
// Hi-Fi on CH3/4 (processing/gui_hifi34.c). The tap sees every RF block
// gui_video_submit_rf gets (extraction thread, must not wait); the monitor
// override (main thread, per frame) names the worker that replaces the
// panels' RF audio source, or NULL. Set once at startup.
typedef void (*gui_video_rf_tap_fn)(gui_app_t *app, const int16_t *samples_a,
                                    const int16_t *samples_b, size_t count_a, size_t count_b,
                                    const gui_rf_block_info_t info[2], bool input_supported);
void gui_video_set_rf_tap(gui_video_rf_tap_fn tap,
                          gui_rf_preview_worker_t *(*monitor_override)(gui_app_t *app));
// Before destroying a worker that may be the monitor source (main thread).
void gui_video_forget_rf_audio_source(const void *worker);
// Scopes on the RF Preview output (signal/gui_rf_scopes.c): provider of a
// channel's scope sink while used (set once at startup).
void gui_video_set_rf_scope_provider(const gui_rf_scope_sink_t *(*provider)(int channel));
// Radio panel feed (signal/gui_demod.c): every capture block, continuous,
// on the extraction / RTL-SDR thread (must not wait). Real RF: a / b per
// channel; RTL-SDR: interleaved u8 I/Q pairs. Set once by the Radio panel.
typedef void (*gui_video_radio_tap_fn)(gui_app_t *app, const int16_t *a, const int16_t *b,
                                       size_t count_a, size_t count_b,
                                       const uint8_t *iq_u8, size_t iq_pairs,
                                       const gui_rf_block_info_t info[2]);
void gui_video_set_radio_tap(gui_video_radio_tap_fn tap);
// Format (GUI_RF_PAL / GUI_RF_NTSC) of the RF Preview a Video panel on this
// channel runs, -1 if none (or SECAM: no scope feed). Main thread.
int gui_video_channel_rf_format(gui_app_t *app, int channel);
// The decoded picture of the first Video panel on this channel (CVBS RGB24
// display buffer or the RF Preview RGBA frame) plus the active picture
// rectangle inside it (the Video panel's Active crop). Main thread only;
// the pixels stay valid until the next Video render. False if none.
typedef struct {
    const uint8_t *pixels;
    int width, height, stride, bpp;     // bpp 3 (RGB) or 4 (RGBA)
    int active_x, active_y, active_w, active_h;
    uint64_t generation;                // RF frame serial, 0 for CVBS
} gui_video_frame_view_t;
bool gui_video_channel_frame(gui_app_t *app, int channel, gui_video_frame_view_t *out);
// Player mode: the decoder and TV system a playback file's NAME implies
// (harrypm 2026-11-26). Tokens split on non-alphanumerics, any case:
// cvbs / composite -> CVBS (wins over rf: MISRC names CVBS captures
// "..._Video_RF_..."); rf / fm / vhs / svhs / betamax / beta / superbeta /
// laserdisc / ld -> RF Preview (+ its format family); pal / ntsc / secam /
// mesecam -> system. A hifi file with no video token gives no decoder.
// decoder -1 / system -1 / family -1 = no hint. True if anything matched.
bool gui_video_name_hint(const char *path, int *decoder, int *system, int *family);
// Apply those hints to every Video panel on the channel (main thread, the
// first time a file is opened); summary gets e.g. "RF Preview, NTSC".
// Off with --name-hints off.
bool gui_video_apply_name_hints(gui_app_t *app, int channel, const char *path,
                                char *summary, size_t summary_size);
bool gui_video_apply_name_hints_arg(const char *value);
#endif // GUI_CVBS_H
