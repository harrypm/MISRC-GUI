#ifndef GUI_APP_H
#define GUI_APP_H

#include "../net/gui_stop_callout.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stddef.h>
#include <time.h>
#include "raylib.h"
#ifdef __EMSCRIPTEN__
#include <emscripten/threading.h>
#endif
#include "../../common/buffer_manager.h"
#include "gui_step_sync.h"
#include "../../common/file_utils.h"
#ifdef ENABLE_DDD
#include "../../common/ddd_protocol.h"
#endif

// Forward declarations
typedef struct hsdaoh_dev hsdaoh_dev_t;
typedef struct sc_handle sc_handle_t;
typedef struct phosphor_rt phosphor_rt_t;
typedef struct display_thread display_thread_t;

//-----------------------------------------------------------------------------
// Panel View Types (defined here to avoid circular includes)
//-----------------------------------------------------------------------------

typedef enum {
    PANEL_VIEW_WAVEFORM,           // Waveform oscilloscope (line or phosphor mode)
    PANEL_VIEW_FFT,                // FFT spectrum analysis
    PANEL_VIEW_CVBS,               // CVBS luma decoder view
    PANEL_VIEW_HISTOGRAM,          // Amplitude histogram
    PANEL_VIEW_WATERFALL,          // LEGACY id: merged into Spectro (Dir: Vertical) 2026-11-18;
                                   // never registered or listed - set_*_view maps it to SPECTROGRAPH.
                                   // Kept so the ids after it (and per-type tables) do not move.
    PANEL_VIEW_SPECTROGRAPH,       // Scrolling FFT spectrogram "Spectro" (Dir: Horizontal = time X,
                                   // freq Y; Vertical = freq X, time Y newest at top)
    PANEL_VIEW_DEMOD,              // Demodulator (WFM/NFM/AM/USB/LSB) view on I/Q samples
    PANEL_VIEW_VECTORSCOPE,        // Composite vectorscope (burst-locked chroma U/V)
    PANEL_VIEW_WFM,                // Composite waveform monitor (tbc-analyse raster)
    PANEL_VIEW_HIFI,               // Decoded Hi-Fi audio (CH3/4): stereo waveform + levels
    PANEL_VIEW_COUNT
    // Future: PANEL_VIEW_XY
} panel_view_type_t;

// Waveform render modes (selected via dropdown on panel)
typedef enum {
    WAVEFORM_MODE_LINE,            // Simple line waveform (fast)
    WAVEFORM_MODE_PHOSPHOR,        // Digital phosphor with persistence
    WAVEFORM_MODE_COUNT
} waveform_render_mode_t;

// Per-Channel Panel Configuration
typedef struct channel_panel_config {
    bool split;                    // false = single panel, true = split view
    panel_view_type_t left_view;   // View for left panel (or only panel if not split)
    panel_view_type_t right_view;  // View for right panel (only used if split)
    void *left_state;              // View-specific state (created via panel_create_view_state)
    void *right_state;             // View-specific state for right panel
    Rectangle left_bounds;         // Cached bounds from last render (for click handling)
    Rectangle right_bounds;        // Cached bounds for right panel
    // One-slot view-state cache per side: switching views PARKS the live
    // state here instead of destroying it, so switching back restores the
    // live state - the video panel keeps its decoder sync lock and system
    // selection, the waveform keeps its zoom - instead of re-creating and
    // re-acquiring from scratch (user report 2026-10-20: switching panel
    // modes lost sync and reset the system to PAL). A switch to a different
    // view evicts the parked state. Managed by gui_panel.c; cached_state
    // NULL means the slot is empty.
    panel_view_type_t left_cached_view;
    void *left_cached_state;
    panel_view_type_t right_cached_view;
    void *right_cached_state;
    // Quad layout (harrypm 2026-12-07: "Add Quad Pannel to the layout mode
    // so 1ch can have 4 pannels"): a 2x2 grid. The top row is the left /
    // right pair above (split stays true in quad, so every split path still
    // covers the top-right panel); the bottom row is slots 2 / 3 here. Walk
    // a channel's panels with panel_slot_count / panel_slot_view /
    // panel_slot_state, not left/right alone.
    bool quad;
    // Quad Full: with quad, this channel's grid takes both channel rows (the
    // other channel's row is hidden; harrypm 2026-12-07).
    bool whole;
    panel_view_type_t bottom_view[2];
    void *bottom_state[2];
    Rectangle bottom_bounds[2];
    panel_view_type_t bottom_cached_view[2];
    void *bottom_cached_state[2];
} channel_panel_config_t;

#define PANEL_SLOT_MAX 4   // panels per channel: 0 left, 1 right, 2 bottom-left, 3 bottom-right

static inline int panel_slot_count(const channel_panel_config_t *c) {
    return c->quad ? 4 : c->split ? 2 : 1;
}
static inline panel_view_type_t panel_slot_view(const channel_panel_config_t *c, int slot) {
    return slot == 0 ? c->left_view : slot == 1 ? c->right_view : c->bottom_view[slot - 2];
}
static inline void *panel_slot_state(const channel_panel_config_t *c, int slot) {
    if (slot >= panel_slot_count(c)) return NULL;
    return slot == 0 ? c->left_state : slot == 1 ? c->right_state : c->bottom_state[slot - 2];
}
static inline Rectangle panel_slot_bounds(const channel_panel_config_t *c, int slot) {
    return slot == 0 ? c->left_bounds : slot == 1 ? c->right_bounds : c->bottom_bounds[slot - 2];
}
// Any active slot showing `view`.
static inline bool panel_has_view(const channel_panel_config_t *c, panel_view_type_t view) {
    for (int s = 0; s < panel_slot_count(c); ++s)
        if (panel_slot_view(c, s) == view) return true;
    return false;
}
// First active slot showing `view` (its state), or NULL.
static inline void *panel_find_view_state(const channel_panel_config_t *c, panel_view_type_t view) {
    for (int s = 0; s < panel_slot_count(c); ++s)
        if (panel_slot_view(c, s) == view && panel_slot_state(c, s)) return panel_slot_state(c, s);
    return NULL;
}

// Display buffer size (samples per channel for oscilloscope)
#define DISPLAY_BUFFER_SIZE 4096
#define MAX_DEVICES 16
#define MAX_FILENAME_LEN 256

// Waveform display sample - resampled via libsoxr with anti-aliasing
// Values are normalized floats in range -1.0 to 1.0
typedef struct {
    float value;              // Resampled waveform value (via libsoxr)
} waveform_sample_t;

// VU meter state - tracks positive and negative separately for AC signals
typedef struct vu_meter_state {
    float level_pos;          // Current smoothed positive level (0-1)
    float level_neg;          // Current smoothed negative level (0-1)
    float peak_pos;           // Peak hold positive (0-1)
    float peak_neg;           // Peak hold negative (0-1)
    float peak_hold_time_pos; // Time since positive peak was captured
    float peak_hold_time_neg; // Time since negative peak was captured
} vu_meter_state_t;

// Oscilloscope display modes (per-channel)
typedef enum {
    SCOPE_MODE_LINE,      // Basic line waveform (fast, simple)
    SCOPE_MODE_PHOSPHOR,  // Digital phosphor with heatmap persistence
    SCOPE_MODE_SPLIT,     // Split view: waveform left, FFT waterfall right
    SCOPE_MODE_CVBS,      // CVBS luma decoder view
    SCOPE_MODE_COUNT      // Number of modes (for cycling)
} scope_display_mode_t;

// Phosphor color modes
typedef enum {
    PHOSPHOR_COLOR_HEATMAP,   // Blue-green-yellow-red heatmap based on intensity
    PHOSPHOR_COLOR_OPACITY,   // Channel color with intensity as opacity
    PHOSPHOR_COLOR_COUNT
} phosphor_color_mode_t;

// Trigger modes (per-channel)
typedef enum {
    TRIGGER_MODE_RISING,      // Rising edge crossing level
    TRIGGER_MODE_FALLING,     // Falling edge crossing level
    TRIGGER_MODE_SYNC,        // Sync-locked trigger (CH3 headswitch phase lock)
    TRIGGER_MODE_CVBS_HSYNC,  // CVBS horizontal sync (auto PAL/NTSC)
    TRIGGER_MODE_HEADSWITCH,  // Tape RF head switch: the envelope step (gui_hs_trigger.c)
    TRIGGER_MODE_COUNT
} trigger_mode_t;
// Trigger source selection (absolute channels)
typedef enum {
    TRIGGER_SOURCE_CH1,       // RF channel 1 / Channel A
    TRIGGER_SOURCE_CH2,       // RF channel 2 / Channel B
    TRIGGER_SOURCE_CH3,       // Clockgen headswitch channel
    TRIGGER_SOURCE_COUNT
} trigger_source_t;

// Per-channel trigger configuration and state
typedef struct {
    bool enabled;              // Trigger enabled for this channel
    int16_t level;             // Trigger level (-2048 to +2047, 12-bit range)
    float zoom_scale;          // Samples per pixel (1.0 = max zoom, higher = more zoomed out)
    int trigger_display_pos;   // Where trigger appears in display buffer (-1 if not triggered)
    atomic_int display_width;  // Actual pixel width of oscilloscope display (updated by renderer, read by extraction thread)
    scope_display_mode_t scope_mode;       // Display mode for this channel (line or phosphor)
    trigger_mode_t trigger_mode;           // Trigger mode (rising edge, falling edge, CVBS)
    trigger_source_t trigger_source;       // Trigger source channel (CH1/CH2/CH3)
    phosphor_color_mode_t phosphor_color;  // Phosphor color mode (heatmap or opacity)

    // Resampler state (managed by gui_oscilloscope.c)
    void *resampler;           // soxr_t handle (NULL if not initialized)
    float resampler_ratio;     // Current decimation ratio the resampler is configured for
} channel_trigger_t;

// Zoom limits
#define ZOOM_SCALE_MIN 1.0f    // 1 sample per pixel (max zoom in)
#define ZOOM_SCALE_MAX 128.0f  // 128 samples per pixel (max zoom out)
#define ZOOM_SCALE_DEFAULT 32.0f

// Default sample rate (40 MSPS per channel)
#define DEFAULT_SAMPLE_RATE 40000000

// Digital phosphor display settings
#define PHOSPHOR_MAX_WIDTH 4096   // Maximum phosphor buffer width (pixels)
#define PHOSPHOR_MAX_HEIGHT 512   // Maximum phosphor buffer height (pixels)
#define PHOSPHOR_DECAY_RATE 0.80f // Base decay multiplier per frame (0-1, higher = slower fade)
#define PHOSPHOR_HIT_INCREMENT 0.5f // Intensity added per waveform hit (0-1)

// Device info for enumeration
// Device type enumeration
typedef enum {
    DEVICE_TYPE_HSDAOH,                  // Hardware device via hsdaoh
    DEVICE_TYPE_SIMPLE_CAPTURE,           // OS video capture
    DEVICE_TYPE_CXADC,                   // CXADC RF capture card(s)
    DEVICE_TYPE_MISRC_CLOCKGEN,          // MISRC Clockgen: pure USB-audio clockgen
                                         // (MISRC v1.5 + shared-clock clockgen),
                                         // distinct from CXADC (no PCI RF cards,
                                         // no DC-offset/tenbit profile)
    DEVICE_TYPE_SIMULATED,               // Simulated device for testing
    DEVICE_TYPE_PLAYBACK,                // Playback from recorded FLAC files
#ifdef ENABLE_FX3
    DEVICE_TYPE_FX3,                     // Cypress FX3 USB device
#endif
#ifdef ENABLE_DDD
    DEVICE_TYPE_DDD,                     // DomesdayDuplicator USB device
#endif
    DEVICE_TYPE_RTLSDR,                  // RTL-SDR (RTL2832) USB receiver (always declared: shared code compares against it)
#ifdef ENABLE_MWADC
    DEVICE_TYPE_MWADC,                   // Magewell Pro Capture HDMI raw ADC (mwadc_ffi.dll)
#endif
} device_type_t;

typedef struct {
    char name[64];
    char serial[64];
    device_type_t type;
    int index;
    bool rtlsdr_blog_v4;
#ifdef ENABLE_DDD
    ddd_device_profile_t ddd_profile;
    uint16_t ddd_vendor_id;
    uint16_t ddd_product_id;
    uint16_t ddd_bcd_device;
    char ddd_usb_path[DDD_STABLE_ID_MAX];
    bool ddd_capture_supported;
    bool ddd_clockgen;
#endif
    bool sim_standin;   // --simulate-device stand-in (gui_device_sim_standin.c), not a real device
} device_info_t;

// GUI settings (bound to UI controls) - mirrors all CLI options
typedef struct {
    // Basic settings
    int device_index;
    char output_filename_a[MAX_FILENAME_LEN];
    char output_filename_b[MAX_FILENAME_LEN];
    char output_path[FILE_PATH_MAX];        // Default save path (Desktop)
    bool capture_a;
    bool capture_b;

    // Auto naming
    bool auto_names_enabled;                   // If true, derive filenames from output_base_name + parameters
    char output_base_name[MAX_FILENAME_LEN];   // Base name for outputs (no extension)

    // Timestamp behavior
    // If true, append a system-time timestamp captured at *record start* to the base name when generating output filenames.
    // This does not mutate output_base_name; it only affects derived filenames.
    bool append_timestamp_on_capture_start;

    // Capture duration limit (0 = no limit)
    uint32_t capture_limit_seconds;

    // Recording duration limit (0 = no limit)
    uint32_t record_limit_seconds;

    // RF bit depth selection (per-channel)
    // FLAC supports 8/12/16; RAW supports 8/16 (12 is disabled in RAW UI).
    bool titlebar_app;                         // Windows: app-drawn title bar (true) or system dark caption; internal (config key / --titlebar), no menu option
    int rf_preview_budget_percent;            // Shared preview budget: 50..300% of one logical core (machine-scaled default).
    uint8_t rf_bits_a;
    uint8_t rf_bits_b;
    // CXADC capture mode per card: false=8-bit @ base 40 MSPS,
    // true=driver tenbit (16-bit samples @ base 20 MSPS).
    // [0]=card A (cxadc0), [1]=card B (cxadc1).
    bool cxadc_tenbit_mode_card[2];
    // CXADC gain per card, written to the card at capture start and live
    // from the sidebar Gain:/6dB: rows. -1 = never picked by the user: the
    // driver's current value is left alone (shown, not overwritten).
    // level 0..31 (driver `level`), sixdb 0/1 (driver `sixdb`).
    int cxadc_level_card[2];
    int cxadc_sixdb_card[2];
    // Optional per-channel RF tags used in auto naming (e.g. "luma", "chroma")
    char rf_channel_tags[2][32];

    // Capture control
    uint64_t sample_count;                     // Number of samples (0 = infinite)
    char capture_time[32];                     // Time string (e.g., "5:30" or "1:30:00")
    bool overwrite_files;                      // Overwrite without asking

    // Output files (used when auto_names_enabled=false, or as fallbacks)
    char aux_filename[MAX_FILENAME_LEN];
    char raw_filename[MAX_FILENAME_LEN];
    char audio_4ch_filename[MAX_FILENAME_LEN];
    char audio_2ch_12_filename[MAX_FILENAME_LEN];
    char audio_2ch_34_filename[MAX_FILENAME_LEN];
    char audio_1ch_filenames[4][MAX_FILENAME_LEN]; // Individual channel files

    // Processing options
    bool pad_lower_bits;                       // Pad lower 4 bits instead of upper
    bool show_peak_levels;                     // Display peak levels
    bool suppress_clip_a;                      // Suppress clipping messages A
    bool suppress_clip_b;                      // Suppress clipping messages B

    // Legacy flags (kept for backward-compatible settings load)
    bool reduce_8bit_a;                        // Reduce A to 8-bit
    bool reduce_8bit_b;                        // Reduce B to 8-bit

    // Resampling (if SOXR enabled)
    bool enable_resample_a;
    bool enable_resample_b;
    float resample_rate_a;                     // kHz
    float resample_rate_b;                     // kHz
    int resample_quality_a;                    // 0-4
    int resample_quality_b;                    // 0-4
    float resample_gain_a;                     // dB
    float resample_gain_b;                     // dB
#ifdef ENABLE_DDD
    uint8_t ddd_decimation;                    // Firmware 3.1 only: 1=40, 2=20 MSPS
    bool ddd_use_winusb;                        // Windows DdD v1 USB transport preference
    bool ddd_libusb_raw_io;                     // Windows DdD v1 libusb RAW_IO preference
#endif

    // FLAC compression
    bool use_flac;
    bool flac_12bit;                           // Legacy (kept for backward-compatible load)
    int flac_level;                            // 0-8
    int flac_blocksize;                        // 16-65535, settings file only
    bool flac_verification;                    // Verify encoder output
    int flac_threads;                          // Number of threads
    bool flac_affinity_enabled;                // Pin FLAC work on Linux and supported Windows builds
    char flac_affinity_cpu_list[64];           // Linux/Windows affinity list, e.g. "10-17,20"

    // Audio output options
    bool enable_audio_4ch;
    bool enable_audio_2ch_12;
    bool enable_audio_2ch_34;
    bool enable_audio_1ch[4];                  // Individual channel enables

    // Audio monitoring
    bool audio_monitor_playback;               // If true, play monitored audio to system output
    bool audio_monitor_ch34;                   // If true, monitor CH3/4; if false, monitor CH1/2
    // Hi-Fi decode on CH3/4 (processing/gui_hifi34.c) when the device has no
    // real CH3/4 audio. Source: 0 = Auto (carrier probe), 1 = RF A, 2 = RF B.
    // Format: 0 = Auto (VHS NTSC / PAL by carrier pair), 1 = VHS PAL,
    // 2 = VHS NTSC, 3 = Beta NTSC. Flag: --hifi src=,fmt=
    int hifi34_source;
    int hifi34_format;
    // Hi-Fi decode runs only when picked by hand (HiFi panel Decoder button,
    // --hifi decode=; harrypm 2026-11-26). Default off.
    bool hifi34_enabled;
    // Pop-out panels (gui_popout.c): per slot "slot:open,x,y,w,h,fullscreen" ';'-joined.
    char popout_windows[192];
    bool misrc_mode;                           // If true, MISRC mode (default) with A/B channel swap
    bool misrc_v15_v25_ab_swap;               // If true, invert MISRC A/B mapping for V1.5/V2.5 hardware swap variants
    bool stop_on_dropout;                      // If true, automatically stop capture when stream dropout is detected

    // Level autostop: stop capture/recording when signal level stays below a
    // configurable percentage for a configurable duration (tape-end detection).
    // Independent from the digital dropout (frame error/missed frame) logic above.
    bool level_autostop_enabled;               // Enable/disable the level-based autostop
    // Stop callout (net/gui_stop_callout.h): stop this recording when another
    // capture app on this machine announces its stop. MISRC GUI's own stops
    // are always announced; this only decides whether it follows others.
    // Machine-local: not part of the Monitor & Remote settings sync.
    bool stop_callout_follow;
    // Level threshold as a normalized 0.X string (range 0.1-0.8). Historically
    // an integer percent string (e.g. "33"); loaded values are migrated to 0.X
    // on settings load (see gui_settings.c backward-compat path).
    char level_autostop_level_str[16];         // Normalized level threshold (e.g. "0.4")
    char level_autostop_duration_str[16];      // Sustain duration as a seconds string (e.g. "5.0")
    // ADC full-scale peak-to-peak voltage for the level-autostop mV readout.
    // Device-specific (hsdaoh selectable 1/2 Vpp via hardware jumper, CXADC/DdD
    // 2 Vpp, FX3 1 Vpp). Re-defaulted to the backend default when the selected
    // device changes. level_autostop_vpp_hsdaoh remembers the hsdaoh hardware
    // 1/2 jumper setting across backend switches so switching away and back
    // restores the user's physical jumper value.
    float level_autostop_vpp;                  // Effective ADC full-scale Vpp (e.g. 2.0)
    float level_autostop_vpp_hsdaoh;           // hsdaoh hardware 1/2 Vpp jumper memory (1.0 or 2.0)
    int level_autostop_channel;                // Trigger channel: 0 = A, 1 = B (A/B box in the timer window)

    // Per-channel audio labels (for auto naming, e.g. "linear", "baseband")
    char audio_1ch_labels[4][32];
    // Optional tags for non-mono audio outputs: [0]=4ch, [1]=stereo ch1/2, [2]=stereo ch3/4
    char audio_output_tags[3][32];
    // Ingest metadata (saved to settings and written to capture log at record start)
    char ingest_project[128];
    char ingest_tape_id[128];
    char ingest_tape_format[128];
    char ingest_tape_size[128];
    char ingest_tape_speed[128];
    char ingest_tape_condition[128];
    char ingest_operator[128];
    char ingest_location[128];
    char ingest_notes[256];

    // Display settings (existing)
    bool show_grid;
    float time_scale;         // Time per division (ms)
    float amplitude_scale;    // Amplitude scale factor
    int ui_scale_percent;     // Ctrl/Cmd+wheel or +/- UI zoom, persisted as 75-200
    // Waveform amplitude scale mode (0=Basic majors-only, 1=Expanded thinned,
    // 2=Full all 0.1-0.8, 3=mV/1Vpp, 4=mV/2Vpp). Selected via a dropdown
    // on the waveform panel overlay beside the CH A/CH B label. Grid lines and
    // waveform stay put; only the tick labels (and tick density) change. The
    // mV modes also fix the ADC Vpp used by the level-autostop mV readout.
    int waveform_scale_mode;

    // Device discovery: V4L2/simple_capture device enumeration is opt-in.
    // Disabled by default since most users use hsdaoh/CXADC/DdD/FX3 backends;
    // enabling it lists OS video capture devices (e.g. MS2130 HDMI capture)
    // in the device dropdown.
    bool discover_simple_capture;
    // Advanced settings visibility: show/hide core-pinning controls in Settings.
    bool show_core_pinning_in_settings;

    // Max total capture/playback buffer RAM budget in GB (1-16). Applied at
    // buffer-manager init and re-applied on change when idle. Default 4 GB
    // mirrors the older code's ~4 GB target. Record A/B get the remainder
    // after fixed RF/Audio/Display allocations; record buffers stay lazy.
    uint32_t memory_budget_gb;

    // Update check metadata (GitHub releases). last_check_unix_s is persisted
    // so the automatic checker runs at most once every 7 days.
    uint64_t update_last_check_unix_s;
    char update_last_release_tag[64];
    bool update_available_cached;

    // RTL-SDR settings (only relevant when an RTL-SDR device is selected)
    uint64_t rtlsdr_freq_hz;              // Center frequency (Hz), default 100.0 MHz
    int     rtlsdr_gain_mode;             // 0 = auto, 1 = manual
    int     rtlsdr_gain_tenths_db;        // Manual gain in tenths of dB (0 = auto when auto mode)
    int     rtlsdr_vga_index;             // Blog V4 manual VGA register index (0 to 8)
    uint32_t rtlsdr_sample_rate_hz;       // Sample rate (Hz), default 2400000 (2.4 MSPS)
    bool    rtlsdr_agc;                   // RTL2832 AGC on/off
    bool    rtlsdr_offset_corr;           // RTL offset tuning correction on/off
    bool    rtlsdr_hifi_rf_record;        // Record mono real RF instead of native I/Q
    char    rtlsdr_hifi_rf_tag[32];       // Optional mono RF filename label

    // Magewell Pro Capture raw-ADC backend (mwadc). Kept on all platforms so
    // settings files stay portable; only used when ENABLE_MWADC is built.
    int      mwadc_input_a;               // index into gui_mwadc_inputs[] for CH A
    int      mwadc_input_b;               // index for CH B, -1 = off
    int      mwadc_aa_mhz;                // anti-alias corner (MHz), 0 = filter off
    int      mwadc_input_offset;          // analog input offset before the ADCs, ADC codes: 120, 60, 0, -60
    // Levels, in signal order (docs/14 of the mwadc project): analog gain (shared) -> ADC ->
    // digital CP gain -> CP offset. Gain and offset are per ADC (0..2), not per GUI channel, since
    // ADC0 and ADC1/ADC2 scale differently. Raw register values; applied live while capturing.
    int      mwadc_afe_gain;              // AFE 0x0C[4:0] analog gain 0..31 (31 = normal, 0 = widest range)
    int      mwadc_gain[3];               // CP gain per ADC, 2.8 fixed point (0x100 = 1.0)
    int      mwadc_offset[3];             // offset per ADC before the gain, quarter ADC codes -2047..+2048
    uint32_t mwadc_rate_hz;               // sample rate
    int      mwadc_bits;                  // 10, or 8: two channels as RGB24 (3 bytes/sample, up to 120 MSPS)

    // Demod view settings (device-agnostic; apply to the Demod panel)
    int     demod_mode;                   // 0=WFM, 1=NFM, 2=AM, 3=USB, 4=LSB
    int     demod_bandwidth_hz;           // Approx target bandwidth (Hz), 0 = mode default
    float   demod_squelch;                // 0.0-1.0 squelch level (0 = open)
    float   demod_volume;                 // 0.0-2.0 output volume (1.0 = unity)
    int     demod_output_pair;            // 0 = CH1/2, 1 = CH3/4 (audio monitor output pair)
    int     demod_region;                 // 0 Auto (TV system: NTSC -> Americas, else Europe/UK),
                                          // 1 Europe/UK, 2 Americas, 3 Japan: WFM de-emphasis + AM raster

    // Video panel: the CVBS System selector's persisted pick
    // (0=PAL, 1=NTSC, 2=SECAM - gui_cvbs_set_format's value space).
    // Applied to every CVBS panel decoder at create; the System dropdown
    // writes the user's selection back here (saved with the normal
    // exit-time settings save). The generator Gen box writes 0-3 here
    // (3 = MESECAM, RF-only; composite maps it to SECAM).
    int     video_system;

    // Test Gen tape format family (0=VHS, 1=S-VHS, 2=Betamax, 3=Video8,
    // 4=Hi8 - gui_testgen_format_t). Drives the Channel B RF modulation
    // parameters; persisted so the generator reopens in the last pick.
    int     gen_tape_format;

    // Playback settings
    char playback_file_a[FILE_PATH_MAX];   // FLAC file for channel A playback
    char playback_file_b[FILE_PATH_MAX];   // FLAC file for channel B playback
    // Per-channel panel setup restored at launch (harrypm 2026-11-19: keep
    // the monitoring config, e.g. FM RF on A and CVBS on B). Same view names
    // as --panel-view: "<left>[,<right>]"; per Video slot (left, right; "-" =
    // not a Video panel) the decoder, system, RF format and field view:
    // "<cvbs|tape|rf>:<system>:<format|->:<frame|split|field>" (gui_cvbs.h).
    char panel_view_a[64];       // 1 / 2 / 4 comma-separated views (Single / Split / Quad)
    char panel_view_b[64];
    char video_decoder_a[192];   // one decoder spec per panel, comma-separated
    char video_decoder_b[192];
    char playback_audio_file[FILE_PATH_MAX]; // Audio-rate file for the playback
                                             // monitor (drag-and-drop; the
                                             // position-synced feed in
                                             // gui_playback.c plays it via
                                             // Audio Mon)
    char flac_chop_path[FILE_PATH_MAX];      // FLAC-Chop executable (or .app) for
                                             // the copied cut command; empty =
                                             // look in its install locations

    // Server/Client networking (cxadc_vhs_server-style peer mode).
    // net_mode: 0=Local (default, no networking), 1=Server (host/master),
    // 2=Client (connect to a host server, slave),
    // 3=M-Server and 4=M-Client (separate preview-only protocol).
    int  net_mode;
    uint16_t net_server_port;                 // Port to listen on when Server.
    char net_server_port_str[16];             // Editable string mirror of net_server_port.
    char net_client_host[128];                // Host to connect to when Client.
    char net_client_port_str[16];             // Editable string mirror of net_client_port.
    uint16_t net_client_port;                 // Port to connect to when Client.
    /* M-Client ONLY: local output selection. Does not activate file transfer.
     * Never include this path in monitor HTTP commands or server settings. */
    char monitor_local_save_path[FILE_PATH_MAX];
    bool monitor_local_save_enabled;  /* M-Client only; never synced to M-Server */
} gui_settings_t;

typedef enum {
    GUI_DROPOUT_NONE = 0,
    GUI_DROPOUT_MISSED_FRAME = 1,
    GUI_DROPOUT_FRAME_ERROR = 2,
    GUI_DROPOUT_ERROR_BURST = 3,
    GUI_DROPOUT_CALLBACK_GAP = 4,
    GUI_DROPOUT_DEVICE_ERROR = 5,
    GUI_DROPOUT_BACKPRESSURE = 6,
    GUI_DROPOUT_DISK_SPACE = 7,
    GUI_DROPOUT_LOW_SIGNAL = 8,   // Level autostop: sustained low/no signal (tape end)
} gui_dropout_reason_t;

// Main application state
typedef struct gui_app {
    // Device handles
    hsdaoh_dev_t *hs_dev;
    sc_handle_t *sc_dev;

    // Simulated device state
    void *sim_thread;          // Simulated capture thread handle
    atomic_bool sim_running;   // Flag to stop simulated capture

    // Playback device state
    atomic_bool playback_running;  // Flag for playback mode
    /* Independent mixed-rate playback mode (player only): both files loaded
     * with DIFFERENT rates. The producer feeds BUF_CAPTURE_RF_A/B and the
     * extraction/display pipelines consume per-channel FIFOs
     * (BUF_DISPLAY_A/B) so each file plays at its own true rate and the RF
     * Preview decoders run on both channels. Same-rate sets and capture
     * devices keep the paired BUF_CAPTURE_RF/BUF_DISPLAY paths. Set once at
     * playback commit; read by extraction/display threads. */
    atomic_bool playback_independent_mode;
    /* Per-channel transport (player Link: Separate mode): true pauses that
     * channel's file while the other keeps playing. Ignored in Synced mode. */
    atomic_bool playback_channel_paused[2];
    /* Player link mode: false = Synced (default, one shared transport),
     * true = Separate (per-channel transport). Session state, not persisted. */
    atomic_bool playback_link_separate;

#ifdef ENABLE_FX3
    // FX3 device state
    void *fx3_dev;                 // FX3 device handle (cyusb_handle *)
    void *fx3_thread;              // FX3 capture thread handle
    atomic_bool fx3_running;       // Flag for FX3 capture mode
#endif

#ifdef ENABLE_DDD
    // DdD device state
    void *ddd_dev;                 // DdD device handle (libusb_device_handle *)
    void *ddd_thread;              // DdD capture thread handle
    atomic_bool ddd_running;       // Flag for DdD capture mode
#endif

    // Capture state
#ifdef __ANDROID__
    atomic_bool is_capturing;   // Published by the Android capture worker.
#else
    bool is_capturing;
#endif
    bool is_recording;
    bool user_capture_mode_misrc;      // Authoritative user-selected mode (changes only via mode toggle)
    bool capture_mode_runtime_misrc;   // Mode latched at recording start (stable for recording session)
    bool capture_backend_upstream;     // Active backend for current capture session (true=upstream callback)
    bool capture_has_channel_b;        // Runtime capability flag used by extraction/display mapping

    // Device enumeration
    device_info_t devices[MAX_DEVICES];
    int device_count;
    int selected_device;

    // Per-channel display buffers for waveform
    waveform_sample_t display_samples_a[DISPLAY_BUFFER_SIZE];
    waveform_sample_t display_samples_b[DISPLAY_BUFFER_SIZE];
    size_t display_samples_available_a;
    size_t display_samples_available_b;

    // VU meter state (updated on main thread from atomic values)
    vu_meter_state_t vu_a;
    vu_meter_state_t vu_b;

    // Atomic values from capture thread (separate pos/neg for AC signals)
    atomic_uint_fast16_t peak_a_pos;  // Maximum positive sample (0-2047)
    atomic_uint_fast16_t peak_a_neg;  // Maximum negative sample (0-2048, stored as positive)
    atomic_uint_fast16_t peak_b_pos;
    atomic_uint_fast16_t peak_b_neg;

    // Statistics (atomic, updated by capture thread)
    atomic_uint_fast64_t total_samples;
    atomic_uint_fast64_t samples_a;         // Per-channel sample count
    atomic_uint_fast64_t samples_b;
    atomic_uint_fast32_t frame_count;
    atomic_uint_fast32_t missed_frame_count;  // Missed frames from sync events
    atomic_uint_fast32_t error_count;       // Combined total (parser + system events)
    atomic_uint_fast32_t parser_error_count; // Frame/parser error totals
    atomic_uint_fast32_t system_error_count; // FLAC/device/sync/system event totals
    atomic_uint_fast32_t error_count_a;     // Per-channel error counts
    atomic_uint_fast32_t error_count_b;
    atomic_uint_fast32_t clip_count_a_pos;  // Positive clipping (sample >= 2047)
    atomic_uint_fast32_t clip_count_a_neg;  // Negative clipping (sample <= -2048)
    atomic_uint_fast32_t clip_count_b_pos;
    atomic_uint_fast32_t clip_count_b_neg;
    atomic_bool stream_synced;
    atomic_uint_fast32_t sample_rate;
    // Zero per-channel rate falls back to the live shared rate; explicit rates
    // describe independent hardware/file clocks even when preview is gated.
    atomic_uint_fast32_t rf_source_rate_hz[2];
    atomic_bool rf_source_is_rtlsdr;
    atomic_uint_fast64_t rf_source_rtlsdr_tuning;  // center Hz in low word, retune generation in high word
    atomic_bool rf_preview_input_supported;
    // Per-channel FULL SCALE of the display-sample container (the magnitude
    // that rails the panel). Playback decode normalizes EVERY input
    // convention into the 12-bit container (in = out at 8/12/16-bit; user
    // rule 2026-11-03), so playback sessions keep 2048 here; capture
    // backends with a different container (DdD 512) publish their own scale
    // (see gui_app_level_autostop_full_scale).
    atomic_uint_fast32_t rf_display_full_scale[2];
    // Playback channel whose 16-bit source is clamped INTO the 12-bit
    // container (conv16 PASS: direct-value files peaking past +-2047, e.g.
    // the Daimler NTSC tape FLAC at about +-2200 of its own +-32767). The
    // container rail is then the clamp, not a source clip: the extractor
    // does not count it (harrypm 2026-11-19: clip indicators lit on files
    // that clearly are not clipping).
    atomic_bool rf_clip_rail_clamped[2];
    atomic_uint_fast64_t rf_stream_epoch;
    atomic_uint_fast32_t audio_sample_rate;
    atomic_bool cxadc_audio_ready;

    // Audio monitoring peaks (24-bit audio magnitude, per channel 1..4)
    atomic_uint_fast32_t audio_peak[4];
    // Last time (get_time_ms) a device audio block arrived: real CH3/4 audio
    // is only assumed while this is recent (gui_hifi34.c).
    atomic_uint_fast64_t audio_rx_ms;
    // Decoded Hi-Fi owns CH3/4 (meters + monitor): written by gui_hifi34.c,
    // read by the toolbar. Peaks use the audio_peak scale (24-bit magnitude).
    atomic_bool hifi34_owns_ch34;
    // Paused field / frame steps: the channel's panels show a new playhead
    // in the same frame (core/gui_step_sync.h; render thread only).
    gui_step_sync_t step_sync;
    atomic_uint_fast32_t hifi34_peak[2];
    // Radio panel audio level on the CH3/4 meters (harrypm 2026-11-27: "working
    // level meters in Ch3/4 when decoding FM like HiFi-Decoding"): peak of the
    // last block pushed (24-bit scale) and when (ms); stale = meters fall back.
    atomic_uint_fast32_t radio_peak;
    atomic_uint_fast64_t radio_peak_ms;

    // Buffer manager (centralized ringbuffer management)
    buffer_manager_t buffers;

    // Display thread (decoupled from recording path)
    display_thread_t *display_thread;

    // Backpressure statistics (for debugging buffer contention)
    atomic_uint_fast32_t rb_wait_count;     // Times callback had to wait for buffer space
    atomic_uint_fast32_t rb_drop_count;     // Frames dropped due to full buffer (after timeout)

    // Recording state
    double recording_start_time;
    double last_recording_duration_s;

    // Capture session timing
    double capture_start_time;
    char capture_timestamp[32];                  // yyyy.mm.dd_hh.mm.ss at capture start (empty if not set)
    atomic_uint_fast64_t recording_bytes;        // Total raw bytes recorded
    atomic_uint_fast64_t recording_raw_a;        // Raw input bytes channel A
    atomic_uint_fast64_t recording_raw_b;        // Raw input bytes channel B
    atomic_uint_fast64_t recording_compressed_a; // Compressed output bytes channel A
    atomic_uint_fast64_t recording_compressed_b; // Compressed output bytes channel B

    // GUI settings
    gui_settings_t settings;

    // UI state
    bool settings_panel_open;
    char status_message[256];
    double status_message_time;

    // hsdaoh status message cache (written from hsdaoh thread, applied by UI thread)
    // Support hsdaoh-rp2350 error handling & stats
    atomic_bool hs_msg_pending;
    atomic_int hs_msg_level;
    atomic_flag hs_msg_lock;
    char hs_msg_buf[512];

    // UI-side poll timing (UI thread only)
    uint64_t hs_ui_last_poll_ms;

    // Auto-reconnect state
    bool auto_reconnect_enabled;
    bool reconnect_pending;
    double reconnect_attempt_time;
    int reconnect_attempts;

    // Stop-on-dropout request path (set from capture thread, consumed on main thread)
    atomic_bool dropout_stop_requested;
    atomic_uint_fast32_t dropout_stop_reason;

    // Level autostop state (main thread only): tracks sustained low signal
    float low_signal_time;     // Seconds signal has stayed below the level threshold
    bool low_signal_armed;     // True once a real signal level has been seen above the threshold

    // CXADC 10-bit sysfs permission help: set by the capture thread when a
    // 10-bit mode sysfs write is denied (EACCES/EPERM); consumed by the UI
    // thread to show a help popup with the one-time chgrp setup instructions.
    atomic_bool cxadc_perm_help_pending;
    // CXADC /dev/cxadcN open permission help: set by the capture
    // thread when opening the card device fails with EACCES/EPERM (the
    // /dev/cxadcN nodes are root:root 0600 by default); consumed by the
    // UI thread to show a help popup with the udev/group setup instructions.
    atomic_bool cxadc_open_perm_help_pending;

    // Device disconnect detection (timestamp of last successful callback)
    atomic_uint_fast64_t last_callback_time_ms;

    // Fonts
    Font *fonts;

    // Per-channel trigger configuration (includes zoom level per channel)
    channel_trigger_t trigger_a;
    channel_trigger_t trigger_b;

    // Digital phosphor - uses shared phosphor_rt module
    phosphor_rt_t *phosphor_a;         // Phosphor render texture for channel A
    phosphor_rt_t *phosphor_b;         // Phosphor render texture for channel B

    // Panel configuration (per-channel, each panel owns its state)
    // FFT state is now owned by panel_config_*.left_state or right_state
    // CVBS decoder state is also owned by panel's left_state or right_state
    // NOTE: Accessed from both UI thread and display thread; protect with panel_config_lock.
    channel_panel_config_t panel_config_a, panel_config_b;

    // Protects panel_config_{a,b} and their *state pointers against concurrent access
    // between UI interactions and the display thread.
    atomic_flag panel_config_lock;

    // True only for headless (no-raylib-window) legacy server launch.
    bool headless_server;

    // Server/Client networking state (opaque; implemented in net/gui_net.c).
    // NULL when net_mode == Local. Owned by gui_app_t; created/destroyed by
    // gui_net_apply_mode(). Accessed from the UI/main thread only for control;
    // the server/client worker threads read gui_app_t atomics + this handle.
    void *net_state;

    // Net control command queue: HTTP endpoints (server) and the client mirror
    // thread set these atomic flags; the main loop polls them and executes the
    // corresponding control action on the main thread (safe, like
    // dropout_stop_requested). Pending integer arguments follow each flag.
    atomic_bool net_cmd_start;          // /start requested
    atomic_bool net_cmd_stop;           // /stop requested
    atomic_bool net_cmd_record_on;      // /record?on=1 requested
    atomic_bool net_cmd_record_off;     // /record?on=0 requested
    atomic_bool net_cmd_select_device;  // /device?N requested (arg in net_cmd_device_index)
    atomic_int  net_cmd_device_index;   // Legacy Client device argument.
    /* The unified Server keeps monitor-specific commands separate. Otherwise
     * a legacy /device request could restart a running capture (M behaviour),
     * or a legacy /record could accidentally use M-Client Local Save. */
    atomic_bool net_cmd_monitor_select_device;
    atomic_int  net_cmd_monitor_device_index;
    atomic_int  net_cmd_monitor_record; // 0=none, 1=server ON, 2=Local Save ON, 3=OFF

    // Net mirrored state snapshot (written by client mirror thread, read by UI).
    // Server mode also writes these so the local UI reflects remote-driven state.
    atomic_int  net_peer_state;         // 0=idle,1=capturing,2=recording
    atomic_int  net_peer_sample_rate;   // Hz reported by peer /stats.
    atomic_int  net_peer_device_count;  // device count from peer /devices.
    atomic_int  net_peer_selected;      // selected_device from peer.
    atomic_bool net_connected;          // server listening / client connected.
    atomic_bool net_error;               // last operation failed (see net_status).
    /* RF transport diagnostics, published atomically by server/client threads.
     * The two counters are deliberately separate: the client cannot know
     * whether a stream interruption came from server queue pressure. */
    atomic_uint_fast64_t net_rf_server_stream_drops;
    atomic_uint_fast64_t net_rf_client_interruptions;
    atomic_uint_fast64_t net_audio_server_stream_drops;
    atomic_uint_fast64_t net_audio_client_interruptions;
    atomic_size_t net_rf_server_queue_bytes;
    atomic_size_t net_audio_server_queue_bytes;
    atomic_bool net_rf_client_stream_live;
    atomic_int net_rf_client_discard_state;
    /* Slow stream: a client on a link slower than the capture gets the RF
     * late, from spool files on the server (net/gui_net_fanout.c). The
     * server publishes its own numbers; a client mirrors the server's fault
     * state from /stats and publishes how far behind it is itself. */
    atomic_uint_fast64_t net_rf_server_backlog_bytes;  // largest backlog of a late client
    atomic_uint_fast64_t net_rf_server_spool_bytes;    // bytes in the server's spool files
    atomic_int net_rf_server_spool_fault;              // net_fanout_drop_t; 0 = spool fine
    atomic_int net_rf_server_last_drop;                // net_fanout_drop_t of the latest cut stream
    atomic_uint_fast64_t net_rf_client_behind_bytes;   // RF the server holds that has not arrived
    atomic_uint_fast64_t net_rf_client_rate_bytes;     // receive rate of the RF stream, bytes/s
    atomic_bool net_rf_client_draining;                // server capture ended, the rest is arriving
    /* Set by the async net mode transition worker (gui_net_request_apply_mode)
     * when the main loop should re-enumerate local devices once (leaving a
     * client mode / returning to Local). Consumed on the main thread; the
     * device array itself is main-thread-owned. */
    atomic_bool net_reenumerate_pending;
#ifdef __ANDROID__
    atomic_uint net_device_catalogue_generation;  // Odd during local enumeration.
#endif

    // Dedicated network status line, shown ONLY in the info window's Network
    // section. Net code writes this via gui_net_set_status() and must NEVER
    // touch the bottom status bar (app->status_message), which is owned by the
    // capture/record/device path. This keeps server/client activity from
    // clobbering the bottom bar.
    char net_status[160];
    double net_status_time;  // unused placeholder (mirrors status_message pattern)
} gui_app_t;

// Take app->panel_config_lock (release it with atomic_flag_clear). In the
// browser a worker that holds the lock may be waiting on the main thread,
// where its console and file writes run, so the waiting thread runs those
// queued calls instead of spinning on them. Elsewhere it is a plain spin.
static inline void gui_panel_config_lock(gui_app_t *app) {
    while (atomic_flag_test_and_set(&app->panel_config_lock)) {
#ifdef __EMSCRIPTEN__
        emscripten_current_thread_process_queued_calls();
#endif
    }
}

static inline void gui_app_count_parser_errors(gui_app_t *app, uint32_t count) {
    if (!app || count == 0) return;
    atomic_fetch_add(&app->parser_error_count, count);
    atomic_fetch_add(&app->error_count, count);
}

static inline void gui_app_count_system_errors(gui_app_t *app, uint32_t count) {
    if (!app || count == 0) return;
    atomic_fetch_add(&app->system_error_count, count);
    atomic_fetch_add(&app->error_count, count);
}

// Application lifecycle
void gui_runtime_set_headless(bool enabled);
double gui_runtime_time(void);
void gui_app_init(gui_app_t *app);
void gui_app_cleanup(gui_app_t *app);

// Device management
void gui_app_enumerate_devices(gui_app_t *app);
int gui_app_start_capture(gui_app_t *app);
/* Commit a prepared FLAC playback start on the UI thread. Call every frame. */
void gui_app_poll_capture_start(gui_app_t *app);
#if defined(__ANDROID__)
/* Main-thread control for Android USB permission and capture workers.
 * FLAC uses its own preparation worker. */
#ifdef ENABLE_RTLSDR
#include "../input/android_rtlsdr_usb.h"
bool gui_app_rtlsdr_reconnect_identity(int device_id, android_rtlsdr_usb_identity_t *identity);
void gui_app_start_rtlsdr_reconnect_async(gui_app_t *app, const char *expected_serial);
#endif
void gui_app_start_capture_async(gui_app_t *app);
void gui_app_stop_capture_async(gui_app_t *app);
void gui_app_stop_server_capture_async(gui_app_t *app);
void gui_app_stop_capture_on_dropout_async(gui_app_t *app, const char *status);
void gui_app_select_capture_device_async(gui_app_t *app, int selection, bool persist, bool restart);
bool gui_app_capture_busy(void);
bool gui_app_defer_remote_mode(gui_app_t *app, int mode);
void gui_app_finish_capture_transitions(gui_app_t *app);
#endif
void gui_app_stop_capture(gui_app_t *app);
int gui_app_start_recording(gui_app_t *app);
void gui_app_stop_recording(gui_app_t *app);
// Same, saying why (gui_stop_reason_t): logged and sent to the other
// capture apps on this machine by the stop callout (net/gui_stop_callout.h).
void gui_app_stop_recording_for(gui_app_t *app, gui_stop_reason_t reason);

// Update functions (called each frame)
void gui_app_update_vu_meters(gui_app_t *app, float dt);

// Clear display (called when device disconnects)
void gui_app_clear_display(gui_app_t *app);

// Status messages
void gui_app_set_status(gui_app_t *app, const char *message);

// Settings persistence
void gui_settings_load(gui_settings_t *settings);
void gui_settings_save(const gui_settings_t *settings);
/* Restore local recording profile after leaving M-Client; never touches other modes. */
void gui_settings_restore_monitor_profile(gui_settings_t *settings);
void gui_settings_init_defaults(gui_settings_t *settings);
// Override the settings file path (e.g. from --config <path>). When set,
// gui_settings_load/save use this path instead of the platform default.
void gui_settings_set_override_path(const char *path);
// True when a --config override path is active (so startup logic can
// respect the config instead of forcing defaults like Local mode).
bool gui_settings_override_active(void);
// The settings file in use: the --config path, else the platform default.
const char *gui_settings_file_path(void);
const char* gui_settings_get_desktop_path(void);

// Best-effort folder picker for output_path. Returns true if changed.
bool gui_settings_choose_output_folder(gui_settings_t *settings);

// Best-effort file picker for playback_file_{a,b}. channel: 0=A, 1=B.
// Returns true if changed.
bool gui_settings_choose_playback_file(gui_settings_t *settings, int channel);

// Constants for VU meter
#define VU_ATTACK_TIME 0.01f      // 10ms attack
#define VU_RELEASE_TIME 0.3f      // 300ms release
#define PEAK_HOLD_DURATION 2.0f   // 2 second peak hold
#define PEAK_DECAY_RATE 0.5f      // Decay rate after hold

// Note: Color definitions are in gui_ui.h

#endif // GUI_APP_H
