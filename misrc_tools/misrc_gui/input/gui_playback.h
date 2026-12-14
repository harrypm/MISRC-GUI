/*
 * MISRC GUI - Playback Mode
 *
 * Provides playback of previously recorded FLAC files as if they were being
 * captured live from a device. This allows reviewing recordings with the same
 * visualization and analysis tools available during live capture.
 *
 * Features:
 * - Reads FLAC files recorded by MISRC (40kHz sample rate, 8/12/16-bit)
 * - Plays back at real-time rate to simulate live capture
 * - Supports separate files for Channel A and Channel B
 * - Integrates with display, VU meters, and recording pipeline
 * - Playback controls: play, pause, seek, speed adjustment
 */

#ifndef GUI_PLAYBACK_H
#define GUI_PLAYBACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../common/file_utils.h"
#include "../signal/gui_field_locate.h"

// Forward declaration
typedef struct gui_app gui_app_t;

//-----------------------------------------------------------------------------
// Playback Configuration
//-----------------------------------------------------------------------------

#define PLAYBACK_SAMPLE_RATE      40000     // 40 kHz - matches MISRC recordings
#define PLAYBACK_BUFFER_SIZE      65536     // Samples per batch (matches simulated)
#define PLAYBACK_UPDATE_INTERVAL_MS  2      // Time between batches (matches simulated)

// Playback speed presets
typedef enum {
    PLAYBACK_SPEED_0_25X = 0,   // 0.25x speed (slow motion)
    PLAYBACK_SPEED_0_5X,        // 0.5x speed
    PLAYBACK_SPEED_1X,          // Real-time (default)
    PLAYBACK_SPEED_2X,          // 2x speed
    PLAYBACK_SPEED_4X,          // 4x speed
    PLAYBACK_SPEED_MAX,         // As fast as possible (no throttling)
    PLAYBACK_SPEED_COUNT
} playback_speed_t;

// Playback state
typedef enum {
    PLAYBACK_STATE_STOPPED = 0,
    PLAYBACK_STATE_PLAYING,
    PLAYBACK_STATE_PAUSED,
    PLAYBACK_STATE_EOF           // End of file reached
} playback_state_t;

//-----------------------------------------------------------------------------
// Playback File Info
//-----------------------------------------------------------------------------

// Input container formats accepted by the playback reader (sniffed by
// content, FLAC-Chop's model): native FLAC (fLaC magic), Ogg-wrapped FLAC
// (.ldf/.oga/.ogg by OggS magic + a FLAC mapping header, never the extension
// alone), PCM RIFF/WAVE, headerless raw PCM (.u8/.s8/.u16/.s16, also
// .r8/.r16, the reversed .8u/.8s/.16u/.16s, and .raw/.bin/.pcm which default
// to unsigned 8-bit), and the DdD/ld-decode packed 10-bit .lds (4 samples per
// 5 bytes).
typedef enum {
    PLAYBACK_INPUT_FLAC = 0,
    PLAYBACK_INPUT_OGG_FLAC,
    PLAYBACK_INPUT_WAV,
    PLAYBACK_INPUT_U8,
    PLAYBACK_INPUT_S8,
    PLAYBACK_INPUT_U16,
    PLAYBACK_INPUT_S16,
    PLAYBACK_INPUT_LDS,
} playback_input_format_t;

typedef struct {
    char filepath[FILE_PATH_MAX];          // Full path to FLAC file
    uint32_t sample_rate;        // Sample rate from FLAC STREAMINFO header
                                 // (kHz-domain value for RF captures, e.g. 20000 = 20 MSPS)
    uint8_t bits_per_sample;     // Bits per sample on disk (8, 12, 16 FLAC/WAV; 10 for .lds)
    uint64_t total_samples;      // TRUE total samples in the stream (probe/tag resolved,
                                 // NOT the raw header value on finalized files)
    uint64_t header_total_samples; // Raw STREAMINFO total_samples value (diagnostics:
                                 // kHz-domain RF/1000 on finalized files, may be 0)
    double duration_seconds;     // TRUE total duration (total_samples / real_sample_rate_hz)
    double real_sample_rate_hz;  // Resolved real sample rate in Hz (e.g. 20000000 for a
                                 // 20 MSPS RF capture, or 44100 for a true audio file)
    bool valid;                  // File was successfully opened/validated
    bool length_provisional;     // Bounded tail endpoint; full reader still verifies it
    bool length_verification_failed; // Full reader rejected/retracted that endpoint
    // Sniffed input container (see gui_playback.c): native FLAC, Ogg-wrapped
    // FLAC, PCM WAV, headerless raw PCM widths, packed 10-bit DdD .lds. The
    // container is always decided by content (magic) first; the extension is
    // only consulted for headerless raw PCM.
    int format;                  // playback_input_format_t (int keeps this struct assignable across the enum)
    // Specific probe rejection detail (empty when the probe succeeded). The
    // startup status includes this detail and the failing channel; this field
    // also carries the actionable reason (missing <n>msps hint, non-FLAC Ogg codec,
    // ID3-prefixed FLAC, unsupported extension, non-mono layout...).
    char error[192];
} playback_file_info_t;

//-----------------------------------------------------------------------------
// Playback API
//-----------------------------------------------------------------------------

// Start playback with specified FLAC files for each channel
// Either file_a or file_b can be NULL for single-channel playback
// Returns 0 on success, -1 on error
int gui_playback_start(gui_app_t *app, const char *file_a, const char *file_b);

// UI startup: a background loader owns the request paths and readers.
// Poll every render frame (also publishes background lengths):
// 1 startup committed, -1 load ended without starting playback, 0 no result.
int gui_playback_start_async(gui_app_t *app, const char *file_a, const char *file_b);
bool gui_playback_is_starting(gui_app_t *app);
int gui_playback_poll_start(gui_app_t *app);
void gui_playback_cancel_start(gui_app_t *app);
// Shutdown: abandon the loader without waiting for pending file I/O.
void gui_playback_finish_start(gui_app_t *app);
// Windows and desktop Linux may bypass stdio cleanup while a reader is blocked.
bool gui_playback_has_load_workers(void);


// Stop playback and close files
void gui_playback_stop(gui_app_t *app);

// Check if playback is currently active
bool gui_playback_is_running(gui_app_t *app);

// A valid file may have zero/unknown length while the independent reader runs.
// These getters, file-info getters and poll/stop belong to the render thread.
bool gui_playback_is_indexing(gui_app_t *app, int channel); // 0=A, 1=B
typedef struct {
    uint64_t bytes_scanned;       // Audio bytes read, excluding FLAC metadata
    uint64_t total_bytes;
    bool active;                 // Includes a requested channel waiting its turn
    bool queued;
    bool waiting;                // Yielding to capture/record/playback pressure
} playback_index_progress_t;
// Render-thread snapshot; returns false and zeros out when no work is pending.
bool gui_playback_get_index_progress(gui_app_t *app, int channel,
                                     playback_index_progress_t *out);
double gui_playback_get_channel_rate_hz(gui_app_t *app, int channel);

// Get current playback state
playback_state_t gui_playback_get_state(gui_app_t *app);

// Pause/resume playback
void gui_playback_pause(gui_app_t *app);
void gui_playback_resume(gui_app_t *app);

// Toggle pause state
void gui_playback_toggle_pause(gui_app_t *app);

// Seek to position (0.0 to 1.0 normalized, or absolute sample position)
void gui_playback_seek_normalized(gui_app_t *app, double position);
void gui_playback_seek_sample(gui_app_t *app, uint64_t sample);
void gui_playback_seek_sample_channel(gui_app_t *app, int channel, uint64_t sample); // channel: 0=A, 1=B
/* User-facing seek (timeline scrub / wheel / cut-marker goto). Link: Synced
 * LOCKS the player position of both channels: the target sample (in
 * `channel`'s resolved rate domain) is mapped through stream time onto the
 * peer file (mixed-rate pairs map correctly) and both channels seek. Link:
 * Separate keeps it per-channel. */
void gui_playback_seek_linked_channel(gui_app_t *app, int channel, uint64_t sample);
// Field / frame step to sample: while paused, a short hop forward runs the
// preview on to it (no rewind); otherwise a seek with a 0.2 s lead-in
// instead of the scrub's 3 s / 256-batch one.
void gui_playback_step_sample_channel(gui_app_t *app, int channel, uint64_t sample);
// True while a step seek's lead-in (and its short settle) runs on the
// channel: the Video panel keeps its previous picture instead of showing
// the lead-in.
bool gui_playback_display_hold_channel(gui_app_t *app, int channel);
// Optional: lets the hold above last until the channel's decoder has decoded
// the lead-in. The query (any thread) is true while a decoder on the channel
// has not yet received the stream `epoch` through `through_sample`, or still
// has input to decode. Unset, the hold ends after the settle.
void gui_playback_set_decode_busy_query(bool (*query)(int channel, uint64_t epoch, uint64_t through_sample));
// Optional look-ahead: once a paused step has landed, the playback thread
// asks how many samples past the playhead to feed on (0 = none). Those blocks
// are marked step_ahead and reach the RF Preview workers only.
void gui_playback_set_step_ahead_query(uint64_t (*query)(int channel, uint64_t cue_sample, uint32_t rate_hz));
// Whether a channel shows an RF Preview (gui_video_rf_preview_shown): a pause
// from Play then re-reads the playhead like a step, so the paused picture is
// the playhead's frame and not the decoder's last live one (~0.25 s behind).
void gui_playback_set_rf_preview_query(bool (*query)(int channel));
// Paused raw window (Waveform player-mode position marks): samples
// [start, start+count) read from the file in the playback display container,
// plus the field starts the field locator (GUI_FIELD_LOCATE_*; 0 = none)
// finds from field_lead samples before start. Non-blocking: the request
// goes to a per-channel worker; poll returns the newest result not yet seen
// (seq != seen_seq). FLAC files only.
#define GUI_PLAYBACK_RAWWIN_MARKS 16
typedef struct {
    uint64_t start;
    size_t count;
    double rate;
    uint64_t seq;
    size_t mark_count;
    gui_field_mark_t marks[GUI_PLAYBACK_RAWWIN_MARKS];
    int found_mode, found_lines;   // What the locator locked to (0 = no lock)
    // FM head switches in the decoded stretch (absolute samples; head 0 / 1).
    uint64_t hs_pos[GUI_FIELD_LOCATE_MAX_HS];
    int hs_head[GUI_FIELD_LOCATE_MAX_HS];
    size_t hs_n;
} gui_playback_raw_window_t;
void gui_playback_request_raw_window(gui_app_t *app, int channel, uint64_t start, size_t count,
                                     size_t field_lead, int sync_mode, int lines_per_frame);
bool gui_playback_poll_raw_window(gui_app_t *app, int channel, uint64_t seen_seq,
                                  int16_t *dst, size_t cap, gui_playback_raw_window_t *info);
// Paused: replay the lead-in up to the current cue (same frame) so a panel
// enabled while paused - its own decoder fed nothing yet - shows the frame
// at the playhead (harrypm 2026-11-19).
void gui_playback_refresh_channel(gui_app_t *app, int channel);

// Get current position
uint64_t gui_playback_get_position_samples(gui_app_t *app);
uint64_t gui_playback_get_position_samples_channel(gui_app_t *app, int channel); // channel: 0=A, 1=B
// The user's playhead: while the channel is paused, the cued sample (the
// seek target) rather than the preview preroll that runs up to it (and up
// to one batch past it); playing, the same as the position above.
uint64_t gui_playback_get_cue_samples_channel(gui_app_t *app, int channel);
double gui_playback_get_position_normalized(gui_app_t *app);
double gui_playback_get_position_seconds(gui_app_t *app);

// Per-channel seek sequence: increments on every successful seek of that
// channel (scrub / wheel / paused backfill). Display panels use it to detect
// NON-LINEAR playhead moves exactly (a fixed sample-count threshold cannot
// work: the per-slice position advance scales with the playback speed and
// the file's sample rate) and clear rolling history on a jump.
uint64_t gui_playback_get_seek_seq_channel(gui_app_t *app, int channel); // channel: 0=A, 1=B

// Get total duration
uint64_t gui_playback_get_total_samples(gui_app_t *app);
double gui_playback_get_duration_seconds(gui_app_t *app);

// Playback speed control
void gui_playback_set_speed(gui_app_t *app, playback_speed_t speed);
playback_speed_t gui_playback_get_speed(gui_app_t *app);
const char* gui_playback_speed_name(playback_speed_t speed);

// Get file info for loaded files
bool gui_playback_get_file_info_a(gui_app_t *app, playback_file_info_t *info);
bool gui_playback_get_file_info_b(gui_app_t *app, playback_file_info_t *info);

// Get file info for the playback file selected in settings (channel: 0=A, 1=B).
// Returns live playback info, or the last loaded info if the stopped
// selection matches. Safe to call every frame: this never opens a file.
bool gui_playback_get_selected_file_info(gui_app_t *app, int channel, playback_file_info_t *info);

// Validate a FLAC file before playback (check format compatibility)
// Returns true if file is compatible with MISRC playback
bool gui_playback_validate_file(const char *filepath, playback_file_info_t *info);

// Drag-and-drop loading (raylib drop event, render thread): classify every
// dropped file by CONTENT - an audio-rate file (WAV or native FLAC, e.g. the
// clockgen PCM1802 capture) becomes the playback monitor source; any RF
// container (FLAC/Ogg-FLAC/raw/.lds) becomes the file for the channel whose
// PANEL ZONE the drop landed on (point = the logical pointer position from
// gui_ui_get_mouse_position; x/y instead of Vector2 keeps this header
// raylib-free). Copies the paths and queues classification on a worker.
// Poll applies the drop and calls the normal capture start entry point when
// RF is selected. Returns true when queued. Audio plays through Audio Mon (no
// auto-enable, mirroring device-audio monitoring).
bool gui_playback_handle_dropped_files(gui_app_t *app, const char *const *paths,
                                       size_t count, float point_x, float point_y);

// Loop mode: restart from beginning when EOF reached
void gui_playback_set_loop(gui_app_t *app, bool loop);
bool gui_playback_get_loop(gui_app_t *app);

// Per-channel transport + link mode (player). Link: Synced (default) keeps
// ONE shared transport for both files; Separate gives each file its own
// play/pause + loop next to its file input row. True per-channel pipelines
// exist only in independent mixed-rate mode (both files, different rates);
// every other session shape maps the per-channel controls onto the shared
// transport so the buttons always behave coherently.
void gui_playback_set_link_separate(gui_app_t *app, bool separate);
bool gui_playback_get_link_separate(gui_app_t *app);
// channel: 0=A, 1=B. In Synced mode these drive the shared transport.
void gui_playback_toggle_pause_channel(gui_app_t *app, int channel);
bool gui_playback_is_channel_paused(gui_app_t *app, int channel);
typedef enum {
    PLAYBACK_RF_END_NONE,
    PLAYBACK_RF_END_PENDING,
    PLAYBACK_RF_END_READY
} playback_rf_end_t;
// Natural EOF and visible/monitored LD loops. READY means the final RF input was forwarded.
// token identifies this endpoint for ACK, and may be NULL when only polling state.
playback_rf_end_t gui_playback_get_channel_rf_end(gui_app_t *app, int channel, uint64_t *token);
// GUI monitor route, -1 when no LD file is audible.
void gui_playback_set_ld_audio_channel(gui_app_t *app, int channel);
// Bits 0 and 1 select channels with a visible LD decoder.
void gui_playback_set_ld_video_channels(gui_app_t *app, unsigned channels);
// Acknowledge after video and any selected audio have drained.
void gui_playback_finish_ld_tail(gui_app_t *app, int channel, uint64_t token);
void gui_playback_set_channel_loop(gui_app_t *app, int channel, bool loop);
bool gui_playback_get_channel_loop(gui_app_t *app, int channel);

//-----------------------------------------------------------------------------
// DAW-Style Paused Analysis Window (direct file random access)
//-----------------------------------------------------------------------------
// While PAUSED the display panels render analysis windows straight from the
// FLAC file (the rolling live pipeline only carries one 65,536-sample display
// frame — 3.3 ms at 20 MSPS — which is 1:1-correct for playing, but far too
// small for paused analysis). A dedicated analysis decoder per channel
// (own FILE handle + IO layer + STREAMINFO patch, isolated from the playback
// thread's decoders) decodes the requested window asynchronously:
//   gui_playback_request_analysis_window: center/span -> worker (non-blocking)
//   gui_playback_poll_analysis_window:    newest completed result (or false)
// The span is DURATION-based (sample rates vary across files: 5/10/20/40
// MSPS) and centered on the playhead. Results are SLICE_COUNT FFT-sized
// sample slices strided across the window; the spectrogram panel FFTs and
// renders them across its full history width.

#define PLAYBACK_ANALYSIS_SLICES 512        // == SPEC_TIME_BINS (gui_spectrogram.c); keep in sync
#define PLAYBACK_ANALYSIS_SLICE_SAMPLES 4096
#define PLAYBACK_ANALYSIS_BINS (PLAYBACK_ANALYSIS_SLICE_SAMPLES / 2 + 1)  // 2049

// FULL-RESOLUTION contiguous model: each column of the result is ONE true
// FFT over that column's entire contiguous sample span (hop = span/SLICES,
// zero-padded to the next power of two for FFTW). No sub-window sampling,
// no averaging, no max-hold — the span simply trades time vs frequency
// resolution exactly like an FFT-size setting in a DAW. Longer spans are
// capped by the per-column FFT budget (rate-dependent, duration-based).
#define PLAYBACK_ANALYSIS_HOP_MAX 262144   // Max samples per column FFT (2^18)

void gui_playback_request_analysis_window(gui_app_t *app, int channel,
                                           uint64_t center_sample,
                                           double span_seconds);
// The same, also locating the window's field starts (sync_mode
// GUI_FIELD_LOCATE_CVBS / _FM, 0 = off; lines_per_frame 625 / 525): the
// Spectro panel's frame / field spans. The marks publish with the window.
void gui_playback_request_analysis_window_fields(gui_app_t *app, int channel,
                                                 uint64_t center_sample, double span_seconds,
                                                 int sync_mode, int lines_per_frame);
// The field starts of the window the last successful poll returned (copied
// into out, at most max). 0 when none were requested or found.
// The mode (GUI_FIELD_LOCATE_CVBS / _FM) and system (625 / 525) the paused
// window's field locator locked to; false while nothing locked.
bool gui_playback_analysis_field_info(gui_app_t *app, int channel, int *mode, int *lines);
// The TV system (625 / 525) a field locator measured on this channel this
// session, from any panel's paused reads; 0 = none yet.
int gui_playback_measured_lines(gui_app_t *app, int channel);
// The FM head switches the paused window's locator found (absolute samples,
// head 0 / 1 in hs_head); the count.
size_t gui_playback_analysis_head_switches(gui_app_t *app, int channel, uint64_t *pos, int *head,
                                           size_t max);
size_t gui_playback_analysis_field_marks(gui_app_t *app, int channel,
                                         gui_field_mark_t *out, size_t max);
// Returns true when a result newer than *io_seq is available; updates *io_seq
// and points the outputs at the published per-slice magnitude frames: a
// slice_count x BINS float array (normalized 0-1 intensities, max-hold across
// the slice's sub-windows — see the HARD DEV NOTE in gui_playback.c). The
// render thread only resamples + LUT-maps these (no FFTs on the render path).
// The array is pinned until the next successful poll on this channel or stop;
// do not retain it across disconnect/reconnect.
// True while the newest request's window is not finished yet (the poll
// below would still return an older one, or nothing).
bool gui_playback_analysis_window_pending(gui_app_t *app, int channel);
bool gui_playback_poll_analysis_window(gui_app_t *app, int channel,
                                        uint64_t *io_seq,
                                        const float **out_magnitudes,
                                        size_t *out_slice_count,
                                        size_t *out_bins);

#endif // GUI_PLAYBACK_H
