/*
 * MISRC - hsdaoh-rp2350 GUI - Playback Mode Implementation
 *
 * Reads FLAC files and plays them back as if being captured live.
 * Uses libFLAC stream decoder for reading.
 */

#include "gui_playback.h"
#include "gui_playback_length_cache.h"
#include "../core/gui_app.h"
#include "../net/gui_net.h"  // GUI_NET_MODE_CLIENT / MONITOR_CLIENT: remote drops never open kept files locally
#include "../visualization/gui_fft.h"
#if LIBFLAC_ENABLED == 1
#if LIBFFTW_ENABLED
#include <fftw3.h>
#endif
#endif
#include "../processing/gui_extract.h"
#include "../signal/gui_vhs_hifi.h"
#include "../processing/gui_display_thread.h"
#include "../output/gui_audio.h"
#include "../../common/buffer_manager.h"
#include "../../common/file_utils.h"
#include "../../common/threading.h"
#include "../../common/misrc_debug.h"  // gated conv16 decision logging

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <time.h>
#if defined(_WIN32) || defined(_WIN64)
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define Rectangle Win32_Rectangle
#define CloseWindow Win32_CloseWindow
#define ShowCursor Win32_ShowCursor
#include <windows.h>
#undef ShowCursor
#undef CloseWindow
#undef Rectangle
#else
#include <dirent.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#if LIBFLAC_ENABLED == 1
#include "FLAC/stream_decoder.h"
#include "FLAC/metadata.h"
#endif

//-----------------------------------------------------------------------------
// Playback State
//-----------------------------------------------------------------------------

typedef struct {
    uint16_t min_block_size;
    uint16_t max_block_size;
    uint32_t min_frame_size;
    uint32_t max_frame_size;
    uint32_t channels;
} playback_streaminfo_aux_t;

// Decoder IO layer state for libFLAC init_stream callbacks (see the LIBFLAC
// section for the callbacks and the STREAMINFO patch rationale). Deliberately
// FLAC-type-free so it can be embedded in the shared playback context.
typedef struct playback_io_ctx {
    FILE *file;
    void *owner;                // playback_ctx_t* — decoder client_data
    const atomic_bool *cancel;  // Private loader/analysis cancellation; NULL while playing
    // Staged first-bytes serving with in-memory STREAMINFO total patch
    int stage;                  // 0=off (plain fread), 1=serving staged head, 2=seek file to head_len first
    uint64_t bytes_served;      // Sequential bytes served since decoder init (valid pre-seek)
    uint64_t patch_total;       // TRUE stream total written into the STREAMINFO field
    uint64_t header_total;      // Raw STREAMINFO total before the in-memory patch
    uint8_t head[26];           // Patched file bytes 0..25 (fLaC + block header + SI up to total field)
    size_t head_len;
} playback_io_t;

// Headerless raw PCM / PCM WAV / packed .lds reader state (one per channel;
// the FILE handle is ctx->file_a/file_b itself). Everything is derived once at
// open: the audio byte span (whole file for headerless formats, the RIFF data
// chunk for WAV), the exact sample count, and the resolved real rate. Reads
// convert bytes straight into the 12-bit display container; .lds keeps a
// group-aligned cursor with a leading intra-group skip after a mid-group seek
// and a small carry for the group mates a bounded read leaves behind.
typedef struct {
    playback_input_format_t format;
    FILE *file;                 // Audio file handle (aliases ctx->file_a/file_b)
    uint32_t bits;              // On-disk width (8/16/24/32; 10 for .lds)
    bool hifi_rf_pcm16;         // Recorder mono Hi-Fi RF uses full-range signed PCM
    uint64_t data_offset;       // First audio byte (data chunk body for WAV, else 0)
    uint64_t data_bytes;        // Audio bytes present (clamped to EOF for WAV)
    uint64_t file_size;
    uint64_t total_samples;     // Exact (size-derived; lds drops a trailing partial group)
    uint64_t cursor_sample;     // Next sample index a read converts
    uint32_t skip;              // .lds only: leading group mates to drop after a mid-group seek (0..3)
    int16_t carry[3];           // .lds only: unconsumed mates of a partially read group
    uint32_t carry_len;
} playback_raw_reader_t;

typedef struct playback_ctx {
    // File handles and decoders
#if LIBFLAC_ENABLED == 1
    FLAC__StreamDecoder *decoder_a;
    FLAC__StreamDecoder *decoder_b;
    playback_io_t io_a;         // Per-channel IO layer (callbacks + patch state)
    playback_io_t io_b;
    // Drag-and-drop audio source (settings.playback_audio_file): a private
    // WAV reader or FLAC decoder feeding the 48 k stereo monitor queue,
    // position-synced to the RF playhead (see the audio-feed section).
    struct playback_audio_source *audio;
#endif
    FILE *file_a;
    FILE *file_b;
    bool decoder_owns_file_a;
    bool decoder_owns_file_b;

    // File info
    playback_file_info_t info_a;
    playback_file_info_t info_b;
    playback_streaminfo_aux_t stream_a;
    playback_streaminfo_aux_t stream_b;
    gui_playback_length_cache_key_t loaded_key[2];
    bool loaded_key_valid[2]; // Captured from and matched against the held producer FILE
    bool seek_recovery_failed[2]; // Producer-only; failed seek could not restore its old cursor

    // Sniffed input container per channel: native FLAC keeps the libFLAC
    // decoder path verbatim; Ogg FLAC remuxes to a session temp native FLAC;
    // the raw formats (u8/s8/u16/s16/lds/WAV) drive the sample readers with
    // no libFLAC decoder at all (see the input reader section).
    int input_format[2];        // playback_input_format_t
    bool input_is_raw[2];       // Raw/WAV/.lds reader channels (no FLAC decoder)
    playback_raw_reader_t raw[2]; // Reader state (the FILE* aliases file_a/file_b)
    // Actual decode-source path per channel (the Ogg-FLAC session remux);
    // equals the info filepath for every on-disk native format. FLAC-domain
    // work (loaded-file identity, paused-analysis decoders) uses this path.
    char decode_path[2][512];
    bool decode_path_temp[2];   // decode_path is a session temp file (unlink on release)
    // 16-bit source sample-convention state per channel (FLAC frames and raw
    // s16/WAV16 reads share one sticky detector; see the conversion section).
    int conv16_state[2];

    // Decode buffers (filled by FLAC decoder callbacks)
    int16_t *decode_buf_a;
    int16_t *decode_buf_b;
    size_t decode_buf_size;        // Allocated size
    size_t decode_available_a;     // Samples available in buffer
    size_t decode_available_b;
    size_t decode_pos_a;           // Current read position in buffer
    size_t decode_pos_b;

    // Playback state
    atomic_int state;              // playback_state_t
    atomic_int speed;              // playback_speed_t
    atomic_bool loop_enabled;
    // Per-channel loop (effective only in independent mixed-rate mode with
    // Link: Separate); Synced mode uses loop_enabled for both channels.
    atomic_bool channel_loop[2];
    // An odd token identifies one pending endpoint and its RF stamp cursor.
    atomic_uint_fast64_t channel_rf_end[2], channel_rf_end_cursor[2];
    atomic_int ld_audio_channel;  // 0 when unmonitored, 1 for A, 2 for B
    atomic_uint ld_video_channels;  // bitmask of visible LD routes
    // Gated diagnostics (MISRC_DEBUG): one-shot on the first conv16
    // decision, plus a line on every later PROMOTION (quiet-head fix).
    bool conv16_logged[2];
    int conv16_prev[2];
    // Seek-while-paused backfill: decode the window ENDING at the seek target
    // and push it through the pipeline so the panels show the real timeline at
    // the playhead (DAW-style non-linear scrub), then hold. The spectrogram
    // clears its rolling history on the position jump (gui_spectrogram.c).
    bool backfill_active_a;
    bool backfill_resume_a;
    uint64_t backfill_target_a;
    bool backfill_active_b;
    bool backfill_resume_b;
    uint64_t backfill_target_b;
    atomic_uint_fast64_t seek_seq_a;  // Incremented on every successful CH A seek
    atomic_uint_fast64_t seek_seq_b;  // Incremented on every successful CH B seek
    atomic_uint_fast64_t pending_seek[2];
    // Cue: the exact sample a paused seek asked for. A paused seek rewinds
    // to target - preview window and plays a preroll up to (and up to one
    // batch past) the target, so current_sample is not where the user put
    // the playhead while paused. PLAYBACK_NO_SEEK while the channel plays.
    atomic_uint_fast64_t cue_sample[2];
    // Field / frame step requests (arrow keys): see the seek intake.
    atomic_uint_fast64_t pending_step[2];
    // Step-back lead-in in progress, and the end of its display settle
    // (gui_playback_display_hold_channel).
    atomic_bool step_lead_in[2];
    atomic_uint_fast64_t step_hold_until_ms[2];
    // After the settle: the hold lasts until the channel's RF Preview decoder
    // has decoded the lead-in (s_decode_busy_query), at most until this time.
    atomic_uint_fast64_t step_busy_until_ms[2];
    atomic_uint_fast64_t step_epoch[2];   // RF stream epoch of the last step seek
    bool step_feed[2];                    // playback thread: the running preroll is a step's
    // Look-ahead (playback thread): once a step has landed, the preroll runs
    // on past the playhead for the RF Preview workers only, so a step
    // forward finds its picture kept (s_step_ahead_query).
    uint64_t backfill_ahead[2];           // samples past backfill_target still to feed
    bool ahead_want[2];                   // a step landed: ask whether to look ahead
    bool ahead_feed[2];                   // the running preroll is the look-ahead
    bool ahead_dirty[2];                  // the reader is past the playhead: the next step must seek
    uint64_t ahead_idle_since_ms[2];      // when the landed step was first seen idle (0 = not yet)

    // Position tracking
    atomic_uint_fast64_t current_sample;
    atomic_uint_fast64_t current_sample_a;
    atomic_uint_fast64_t current_sample_b;
    atomic_uint_fast64_t channel_total_samples[2]; // UI publishes to producer
    uint64_t total_samples;        // Max of file_a and file_b totals
    double total_duration_seconds; // Duration derived from resolved real sample rate
    double realtime_sample_rate_hz;
    double channel_rate_hz[2];

    // Thread
    void *playback_thread;
    atomic_bool running;

    // App reference
    gui_app_t *app;
} playback_ctx_t;

// A valid seek is always below the file's total sample count.
#define PLAYBACK_NO_SEEK UINT64_MAX
// The TV system a field locator MEASURED per channel this session (head
// switches / V-sync spacing; 0 = none yet): the Spectro and Waveform share
// it as the hint for runs too short to measure (a 1-field span).
static atomic_int s_measured_lines[2];

// Hysteresis: the first measurement sets it; a different one replaces it
// only when two in a row agree (one stray read must not flip both panels).
static atomic_int s_measured_pending[2];
static void gui_playback_note_measured(int channel, const gui_field_locate_t *fl) {
    const int c = channel == 1 ? 1 : 0;
    if (!fl || !fl->found_measured || (fl->found_lines != 525 && fl->found_lines != 625)) return;
    const int cur = atomic_load(&s_measured_lines[c]);
    if (cur == 0 || cur == fl->found_lines) {
        atomic_store(&s_measured_lines[c], fl->found_lines);
        atomic_store(&s_measured_pending[c], 0);
    } else if (atomic_load(&s_measured_pending[c]) == fl->found_lines) {
        atomic_store(&s_measured_lines[c], fl->found_lines);
        atomic_store(&s_measured_pending[c], 0);
    } else {
        atomic_store(&s_measured_pending[c], fl->found_lines);
    }
}

int gui_playback_measured_lines(gui_app_t *app, int channel) {
    (void)app;
    return atomic_load(&s_measured_lines[channel == 1 ? 1 : 0]);
}

static playback_ctx_t s_idle_playback = {.pending_seek = {PLAYBACK_NO_SEEK, PLAYBACK_NO_SEEK},
                                         .cue_sample = {PLAYBACK_NO_SEEK, PLAYBACK_NO_SEEK},
                                         .pending_step = {PLAYBACK_NO_SEEK, PLAYBACK_NO_SEEK}};
static playback_ctx_t *s_playback = &s_idle_playback;
static atomic_uint_fast64_t s_rf_end_sequence;

// The UI can abandon a loader even while the OS is blocked in file I/O.
typedef enum {
    PLAYBACK_LOAD_PREPARING,
    PLAYBACK_LOAD_PREPARED,
    PLAYBACK_LOAD_VERIFY,
    PLAYBACK_LOAD_DONE,
    PLAYBACK_LOAD_DISCARD,
    PLAYBACK_LOAD_ACCEPT,
} playback_load_state_t;

typedef struct {
    atomic_int state;
    atomic_bool cancel;
    int result;
    playback_ctx_t *prepared;
    char files[3][FILE_PATH_MAX]; // RF A, RF B, optional monitor audio
    char (*drop_paths)[FILE_PATH_MAX];
    size_t drop_count;
    int drop_zone;
    bool drop_picked[3];
    /* Kept slot (not replaced by this drop) whose saved file failed the same
     * content classifier on the worker: apply clears it from the settings so
     * a stale path cannot veto the drop or survive to the next start
     * (2026-12-12 Linux player regression: a saved channel A whose file had
     * been moved aborted every fresh drop with "Playback A failed: open
     * failed" before the dropped file ever opened). */
    bool drop_stale[3];
    size_t drop_stale_cleared;
    /* Client / Monitor & Remote dispatch the start to the server and never
     * open the kept files locally: their saved paths are NOT locally
     * validated (a client without the volume mounted still dispatches). */
    bool drop_remote;
    size_t drop_rejected;
    size_t drop_extras;
} playback_load_job_t;

static playback_load_job_t *s_playback_start;
static atomic_uint s_playback_load_workers;

// A separate reader finds missing lengths after playback starts. Only the UI
// changes active metadata; each done flag publishes that channel's result.
static struct {
    thrd_t thread;
    bool pending;
    playback_ctx_t *owner; // Stable until join; worker reads immutable rates/app and atomics
    bool requested[2];
    bool published[2];
    playback_file_info_t info[2];
    playback_streaminfo_aux_t aux[2];
    uint64_t samples[2];
    atomic_bool channel_done[2];
    atomic_uint_fast64_t bytes_scanned[2];
    atomic_uint_fast64_t total_bytes[2];
    atomic_bool queued[2];
    atomic_bool waiting[2];
    atomic_bool done;
    atomic_bool cancel;
} s_playback_index;

//-----------------------------------------------------------------------------
// Raw Format Encoding
//-----------------------------------------------------------------------------

// Encode int16_t samples to the raw 32-bit capture format
// This mirrors the decoding done in extract.c
// Raw format:
//   Bits 0-11:  Channel A (12-bit, stored as 2047 - sample)
//   Bits 12-19: AUX data (8 bits, we set to 0)
//   Bits 20-31: Channel B (12-bit, stored as 2047 - sample)
static inline uint32_t encode_raw_sample(int16_t sample_a, int16_t sample_b) {
    // Clamp samples to 12-bit signed range
    if (sample_a > 2047) sample_a = 2047;
    if (sample_a < -2048) sample_a = -2048;
    if (sample_b > 2047) sample_b = 2047;
    if (sample_b < -2048) sample_b = -2048;

    // Encode: store as (2047 - sample) to match extract.c decoding
    uint32_t ch_a = (uint32_t)((2047 - sample_a) & 0xFFF);
    uint32_t ch_b = (uint32_t)((2047 - sample_b) & 0xFFF);
    uint32_t aux = 0;  // No AUX data during playback

    return ch_a | (aux << 12) | (ch_b << 20);
}

//-----------------------------------------------------------------------------
// Speed Multipliers
//-----------------------------------------------------------------------------

static const float speed_multipliers[] = {
    0.25f,   // PLAYBACK_SPEED_0_25X
    0.5f,    // PLAYBACK_SPEED_0_5X
    1.0f,    // PLAYBACK_SPEED_1X
    2.0f,    // PLAYBACK_SPEED_2X
    4.0f,    // PLAYBACK_SPEED_4X
    0.0f     // PLAYBACK_SPEED_MAX (no delay)
};

const char* gui_playback_speed_name(playback_speed_t speed) {
    switch (speed) {
        case PLAYBACK_SPEED_0_25X: return "0.25x";
        case PLAYBACK_SPEED_0_5X:  return "0.5x";
        case PLAYBACK_SPEED_1X:    return "1x";
        case PLAYBACK_SPEED_2X:    return "2x";
        case PLAYBACK_SPEED_4X:    return "4x";
        case PLAYBACK_SPEED_MAX:   return "Max";
        default: return "?";
    }
}

//-----------------------------------------------------------------------------
// Input Sample Conversion (16-bit source conventions)
//-----------------------------------------------------------------------------

// The display/extraction pipeline consumes one fixed 12-bit container per
// sample (encode_raw_sample's raw packing, the extraction (2047 - field) << 4
// into the 16-bit display container, VU meters, peaks and clipping all match
// the live capture preview on that grid). 16-bit sources occur in TWO
// real-world conventions (measured on real captures): the MISRC recorder
// stores the 12-bit ADC container << 4 (every sample sits on a 16-grid,
// +-32752 span), while generic tools (the 20 kHz NTSC tape FLAC) store sample
// values DIRECTLY - a +-2190 peak file whose samples are 93.8% non-multiples
// of 16. A blanket >> 4 crushed the second kind to 1/16 amplitude (the
// waveform-playback accuracy bug); the detector below decides the convention
// from the first non-silent block and is sticky for the channel's session.
#define PLAYBACK_CONV16_PENDING 0
#define PLAYBACK_CONV16_SHIFT4 1  // recorder 12-bit << 4 restore (or full-range display downscale)
#define PLAYBACK_CONV16_PASS   2  // container-domain values stored raw (incl. externally RESAMPLED captures): clamp overshoot to the container rails
#define PLAYBACK_CONV16_DECIDE_FLOOR 16  // a block peaking below this is inconclusive (silence)
#define PLAYBACK_CONV16_DIRECT_MAX 4096 // above this a non-grid file is full-range generic 16-bit
// These constants and the unguarded ctx->conv16_state member are
// dependency-independent (FLAC frames and raw s16/WAV16 reads share the
// sticky detector) and gui_playback_release_context() resets the state
// OUTSIDE the LIBFLAC guard - keep these defines outside it. Found by the
// LIBFLAC_ENABLED=0 translation proof, 2026-10-19.

#if LIBFLAC_ENABLED == 1

#if defined(_WIN32) || defined(_WIN64)
typedef __int64 playback_file_off_t;
#define PLAYBACK_FSEEK _fseeki64
#define PLAYBACK_FTELL _ftelli64
#define PLAYBACK_PATH_SEPARATOR '\\'
#else
typedef off_t playback_file_off_t;
#define PLAYBACK_FSEEK fseeko
#define PLAYBACK_FTELL ftello
#define PLAYBACK_PATH_SEPARATOR '/'
#endif

#define PLAYBACK_FLAC_TOTAL_SAMPLES_FIELD_MOD (1ULL << 36)
#define PLAYBACK_FRAME_SCAN_CHUNK_BYTES (8u << 20)
#define PLAYBACK_FRAME_SCAN_YIELD_BYTES (64u << 20)
#define PLAYBACK_MAX_HEADER_LEN 17u
#define PLAYBACK_TAIL_METADATA_BYTES (1u << 20)
#define PLAYBACK_TAIL_MAX_BYTES (8u << 20)
#define PLAYBACK_TAIL_READ_BYTES 65536u
#define PLAYBACK_TAIL_BUDGET_US 250000u
#define PLAYBACK_COMPANION_READ_LIMIT (64u * 1024u)
#define PLAYBACK_AUDIO_RATE_MATCH_TOLERANCE 0.05

typedef enum {
    PLAYBACK_TOTAL_SOURCE_UNRESOLVED = 0,
    PLAYBACK_TOTAL_SOURCE_STREAMINFO,
    PLAYBACK_TOTAL_SOURCE_VORBIS_TAG,
    PLAYBACK_TOTAL_SOURCE_VORBIS_DURATION,
    PLAYBACK_TOTAL_SOURCE_STREAMINFO_WRAP_CORRECTED,
    PLAYBACK_TOTAL_SOURCE_STREAMINFO_WRAP_ESTIMATED,
    PLAYBACK_TOTAL_SOURCE_COMPANION,
    PLAYBACK_TOTAL_SOURCE_LENGTH_CACHE,
    PLAYBACK_TOTAL_SOURCE_TAIL_ENDPOINT
} playback_total_source_t;

typedef struct {
    bool has_rf_total_samples;
    bool has_rf_sample_rate;
    bool has_duration_seconds;
    uint64_t rf_total_samples;
    uint64_t rf_sample_rate;
    double duration_seconds;
} playback_vorbis_rf_tags_t;

static const uint8_t playback_crc8_table[256] = {
    0x00, 0x07, 0x0e, 0x09, 0x1c, 0x1b, 0x12, 0x15, 0x38, 0x3f, 0x36, 0x31, 0x24, 0x23, 0x2a, 0x2d,
    0x70, 0x77, 0x7e, 0x79, 0x6c, 0x6b, 0x62, 0x65, 0x48, 0x4f, 0x46, 0x41, 0x54, 0x53, 0x5a, 0x5d,
    0xe0, 0xe7, 0xee, 0xe9, 0xfc, 0xfb, 0xf2, 0xf5, 0xd8, 0xdf, 0xd6, 0xd1, 0xc4, 0xc3, 0xca, 0xcd,
    0x90, 0x97, 0x9e, 0x99, 0x8c, 0x8b, 0x82, 0x85, 0xa8, 0xaf, 0xa6, 0xa1, 0xb4, 0xb3, 0xba, 0xbd,
    0xc7, 0xc0, 0xc9, 0xce, 0xdb, 0xdc, 0xd5, 0xd2, 0xff, 0xf8, 0xf1, 0xf6, 0xe3, 0xe4, 0xed, 0xea,
    0xb7, 0xb0, 0xb9, 0xbe, 0xab, 0xac, 0xa5, 0xa2, 0x8f, 0x88, 0x81, 0x86, 0x93, 0x94, 0x9d, 0x9a,
    0x27, 0x20, 0x29, 0x2e, 0x3b, 0x3c, 0x35, 0x32, 0x1f, 0x18, 0x11, 0x16, 0x03, 0x04, 0x0d, 0x0a,
    0x57, 0x50, 0x59, 0x5e, 0x4b, 0x4c, 0x45, 0x42, 0x6f, 0x68, 0x61, 0x66, 0x73, 0x74, 0x7d, 0x7a,
    0x89, 0x8e, 0x87, 0x80, 0x95, 0x92, 0x9b, 0x9c, 0xb1, 0xb6, 0xbf, 0xb8, 0xad, 0xaa, 0xa3, 0xa4,
    0xf9, 0xfe, 0xf7, 0xf0, 0xe5, 0xe2, 0xeb, 0xec, 0xc1, 0xc6, 0xcf, 0xc8, 0xdd, 0xda, 0xd3, 0xd4,
    0x69, 0x6e, 0x67, 0x60, 0x75, 0x72, 0x7b, 0x7c, 0x51, 0x56, 0x5f, 0x58, 0x4d, 0x4a, 0x43, 0x44,
    0x19, 0x1e, 0x17, 0x10, 0x05, 0x02, 0x0b, 0x0c, 0x21, 0x26, 0x2f, 0x28, 0x3d, 0x3a, 0x33, 0x34,
    0x4e, 0x49, 0x40, 0x47, 0x52, 0x55, 0x5c, 0x5b, 0x76, 0x71, 0x78, 0x7f, 0x6a, 0x6d, 0x64, 0x63,
    0x3e, 0x39, 0x30, 0x37, 0x22, 0x25, 0x2c, 0x2b, 0x06, 0x01, 0x08, 0x0f, 0x1a, 0x1d, 0x14, 0x13,
    0xae, 0xa9, 0xa0, 0xa7, 0xb2, 0xb5, 0xbc, 0xbb, 0x96, 0x91, 0x98, 0x9f, 0x8a, 0x8d, 0x84, 0x83,
    0xde, 0xd9, 0xd0, 0xd7, 0xc2, 0xc5, 0xcc, 0xcb, 0xe6, 0xe1, 0xe8, 0xef, 0xfa, 0xfd, 0xf4, 0xf3,
};

static const char *gui_playback_total_source_name(playback_total_source_t source) {
    switch (source) {
        case PLAYBACK_TOTAL_SOURCE_STREAMINFO: return "STREAMINFO";
        case PLAYBACK_TOTAL_SOURCE_VORBIS_TAG: return "VORBIS_RF_TOTAL_SAMPLES";
        case PLAYBACK_TOTAL_SOURCE_VORBIS_DURATION: return "VORBIS_DURATION_SECONDS";
        case PLAYBACK_TOTAL_SOURCE_STREAMINFO_WRAP_CORRECTED: return "STREAMINFO_WRAP_CORRECTED";
        case PLAYBACK_TOTAL_SOURCE_STREAMINFO_WRAP_ESTIMATED: return "STREAMINFO_WRAP_ESTIMATED";
        case PLAYBACK_TOTAL_SOURCE_COMPANION: return "COMPANION_LOG_OR_WAV";
        case PLAYBACK_TOTAL_SOURCE_LENGTH_CACHE: return "VERIFIED_LENGTH_CACHE";
        case PLAYBACK_TOTAL_SOURCE_TAIL_ENDPOINT: return "PROVISIONAL_TAIL_ENDPOINT";
        default: return "UNRESOLVED";
    }
}

static uint64_t gui_playback_round_positive_ld(long double v) {
    if (!(v > 0.0L) || !isfinite((double)v)) {
        return 0;
    }
    if (v >= (long double)UINT64_MAX) {
        return UINT64_MAX;
    }
    return (uint64_t)(v + 0.5L);
}

static bool gui_playback_is_audio_sample_rate(uint32_t header_sample_rate) {
    if (header_sample_rate == 0) return false;
    static const uint32_t audio_rates[] = {
        22050u, 24000u, 32000u, 44100u, 48000u, 64000u, 88200u, 96000u, 176400u, 192000u, 352800u, 384000u
    };
    for (size_t i = 0; i < sizeof(audio_rates) / sizeof(audio_rates[0]); i++) {
        double target = (double)audio_rates[i];
        if (fabs((double)header_sample_rate - target) <= (target * PLAYBACK_AUDIO_RATE_MATCH_TOLERANCE)) {
            return true;
        }
    }
    return false;
}

static bool gui_playback_extract_msps_hint(const char *path, double *out_msps) {
    if (!path || !out_msps) return false;
    const unsigned char *b = (const unsigned char *)path;
    size_t len = strlen(path);
    size_t i = 0;
    while (i < len) {
        if (!isdigit(b[i])) {
            i++;
            continue;
        }
        size_t start = i;
        bool seen_dot = false;
        while (i < len) {
            if (isdigit(b[i])) {
                i++;
            } else if (b[i] == '.' && !seen_dot) {
                seen_dot = true;
                i++;
            } else {
                break;
            }
        }

        if (i + 4 <= len &&
            tolower(b[i]) == 'm' &&
            tolower(b[i + 1]) == 's' &&
            tolower(b[i + 2]) == 'p' &&
            tolower(b[i + 3]) == 's') {
            size_t n = i - start;
            if (n > 0 && n < 64) {
                char temp[64];
                memcpy(temp, &path[start], n);
                temp[n] = '\0';
                char *endptr = NULL;
                errno = 0;
                double v = strtod(temp, &endptr);
                if (errno == 0 && endptr != temp && *endptr == '\0' && isfinite(v) && v > 0.0) {
                    *out_msps = v;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool gui_playback_eq_ascii_ci_char(char a, char b) {
    if (a == b) return true;
    return (char)tolower((unsigned char)a) == (char)tolower((unsigned char)b);
}

static bool gui_playback_eq_ascii_ci_bytes(const uint8_t *lhs, size_t lhs_len, const char *rhs) {
    if (!lhs || !rhs) return false;
    size_t rhs_len = strlen(rhs);
    if (lhs_len != rhs_len) return false;
    for (size_t i = 0; i < lhs_len; i++) {
        if (!gui_playback_eq_ascii_ci_char((char)lhs[i], rhs[i])) {
            return false;
        }
    }
    return true;
}

// Only the mono recorder's basename suffix outranks an earlier rate hint.
static uint32_t gui_playback_hifi_rf_filename_rate(const char *path, const char *extension) {
    static const char marker[] = "_hifi_rf_16-bit";
    if (!path) return 0;
    const char *slash = strrchr(path, '/');
#if defined(_WIN32) || defined(_WIN64)
    const char *backslash = strrchr(path, '\\');
    if (backslash && (!slash || backslash > slash)) slash = backslash;
#endif
    const char *name = slash ? slash + 1 : path;
    const char *separator = strrchr(name, '_');
    size_t marker_len = sizeof(marker) - 1;
    if (!separator || (size_t)(separator - name) <= marker_len ||
        !gui_playback_eq_ascii_ci_bytes((const uint8_t *)separator - marker_len,
                                       marker_len, marker)) {
        return 0;
    }

    const char *rate = separator + 1;
    const char *dot = strchr(rate, '.');
    if (!dot || dot - rate < 1 || dot - rate > 2 || strlen(dot) < 9 ||
        !gui_playback_eq_ascii_ci_bytes((const uint8_t *)dot + 4, 5, "msps.") ||
        !gui_playback_eq_ascii_ci_bytes((const uint8_t *)dot + 9, strlen(dot + 9), extension)) {
        return 0;
    }

    uint32_t rate_khz = 0;
    for (const char *c = rate; c < dot + 4; ++c) {
        if (c == dot) continue;
        if (*c < '0' || *c > '9') return 0;
        rate_khz = rate_khz * 10u + (uint32_t)(*c - '0');
    }
    uint32_t rate_hz = rate_khz * 1000u;
    return rate_hz >= GUI_VHS_HIFI_LOW_RF_MIN_RATE_HZ && rate_hz <= GUI_VHS_HIFI_LOW_RF_MAX_RATE_HZ
        ? rate_hz : 0;
}

static double gui_playback_resolve_real_rate_hz(const char *filepath,
                                                 uint32_t header_sample_rate,
                                                 const playback_vorbis_rf_tags_t *tags) {
    if (tags && tags->has_rf_sample_rate && tags->rf_sample_rate > 0) {
        return (double)tags->rf_sample_rate;
    }
    if (header_sample_rate == 0) {
        return 0.0;
    }
    uint32_t hifi_rate = gui_playback_hifi_rf_filename_rate(filepath, "flac");
    if (hifi_rate && header_sample_rate == hifi_rate / 1000u) {
        return (double)hifi_rate;
    }
    if (gui_playback_is_audio_sample_rate(header_sample_rate)) {
        return (double)header_sample_rate;
    }
    double msps_hint = 0.0;
    if (gui_playback_extract_msps_hint(filepath, &msps_hint) && msps_hint > 0.0) {
        return msps_hint * 1000000.0;
    }
    return (double)header_sample_rate * 1000.0;
}

static bool gui_playback_parse_u64_bytes(const uint8_t *src, size_t len, uint64_t *out_value) {
    if (!src || !out_value) return false;
    size_t start = 0;
    size_t end = len;
    while (start < end && isspace((unsigned char)src[start])) start++;
    while (end > start && isspace((unsigned char)src[end - 1])) end--;
    if (start >= end) return false;
    uint64_t value = 0;
    for (size_t i = start; i < end; i++) {
        if (src[i] < '0' || src[i] > '9') return false;
        uint64_t digit = (uint64_t)(src[i] - '0');
        if (value > (UINT64_MAX - digit) / 10ULL) {
            return false;
        }
        value = value * 10ULL + digit;
    }
    *out_value = value;
    return true;
}

static bool gui_playback_has_positive_flac_tag(const FLAC__StreamMetadata *metadata,
                                              const char *key) {
    int index = FLAC__metadata_object_vorbiscomment_find_entry_from(metadata, 0, key);
    if (index < 0) return false;
    const FLAC__StreamMetadata_VorbisComment_Entry *entry =
        &metadata->data.vorbis_comment.comments[index];
    size_t prefix_len = strlen(key) + 1;
    uint64_t value = 0;
    return entry->length > prefix_len &&
           gui_playback_parse_u64_bytes(entry->entry + prefix_len, entry->length - prefix_len, &value) &&
           value > 0;
}

static bool gui_playback_flac_is_hifi_rf(const FLAC__StreamMetadata *metadata,
                                        uint32_t header_rate) {
    static const char source[] = "RF_SOURCE";
    int index = FLAC__metadata_object_vorbiscomment_find_entry_from(metadata, 0, source);
    if (index >= 0) {
        const FLAC__StreamMetadata_VorbisComment_Entry *entry =
            &metadata->data.vorbis_comment.comments[index];
        size_t prefix_len = sizeof(source);
        return entry->length > prefix_len &&
               gui_playback_eq_ascii_ci_bytes(entry->entry + prefix_len, entry->length - prefix_len,
                                              "RTLSDR_HIFI");
    }
    // Early mono captures recorded the source rate and center without RF_SOURCE.
    return header_rate >= GUI_VHS_HIFI_LOW_RF_MIN_RATE_HZ / 1000u &&
           header_rate <= GUI_VHS_HIFI_LOW_RF_MAX_RATE_HZ / 1000u &&
           gui_playback_has_positive_flac_tag(metadata, "SOURCE_SAMPLE_RATE") &&
           gui_playback_has_positive_flac_tag(metadata, "SOURCE_CENTER_FREQUENCY");
}

static bool gui_playback_parse_f64_bytes(const uint8_t *src, size_t len, double *out_value) {
    if (!src || !out_value || len == 0) return false;
    while (len > 0 && isspace((unsigned char)*src)) {
        src++;
        len--;
    }
    while (len > 0 && isspace((unsigned char)src[len - 1])) {
        len--;
    }
    if (len == 0 || len >= 128) {
        return false;
    }
    char temp[128];
    memcpy(temp, src, len);
    temp[len] = '\0';
    char *endptr = NULL;
    errno = 0;
    double value = strtod(temp, &endptr);
    if (errno != 0 || endptr == temp || *endptr != '\0' || !isfinite(value)) {
        return false;
    }
    *out_value = value;
    return true;
}

static bool gui_playback_read_vorbis_rf_tags(const char *filepath, playback_vorbis_rf_tags_t *out_tags) {
    if (!filepath || !out_tags) return false;
    memset(out_tags, 0, sizeof(*out_tags));

    FLAC__StreamMetadata *tags_block = NULL;
    if (!FLAC__metadata_get_tags(filepath, &tags_block)) {
        return false;
    }
    if (!tags_block || tags_block->type != FLAC__METADATA_TYPE_VORBIS_COMMENT) {
        if (tags_block) {
            FLAC__metadata_object_delete(tags_block);
        }
        return false;
    }

    FLAC__StreamMetadata_VorbisComment *vc = &tags_block->data.vorbis_comment;
    for (uint32_t i = 0; i < vc->num_comments; i++) {
        FLAC__StreamMetadata_VorbisComment_Entry *entry = &vc->comments[i];
        if (!entry->entry || entry->length == 0) continue;
        uint32_t split = 0;
        while (split < entry->length && entry->entry[split] != '=') split++;
        if (split == 0 || split >= entry->length) continue;

        const uint8_t *key = entry->entry;
        size_t key_len = split;
        const uint8_t *value = entry->entry + split + 1;
        size_t value_len = (size_t)entry->length - (size_t)split - 1u;

        if (!out_tags->has_rf_total_samples &&
            gui_playback_eq_ascii_ci_bytes(key, key_len, "RF_TOTAL_SAMPLES")) {
            uint64_t parsed = 0;
            if (gui_playback_parse_u64_bytes(value, value_len, &parsed) && parsed > 0) {
                out_tags->has_rf_total_samples = true;
                out_tags->rf_total_samples = parsed;
            }
        } else if (!out_tags->has_rf_sample_rate &&
                   gui_playback_eq_ascii_ci_bytes(key, key_len, "RF_SAMPLE_RATE")) {
            uint64_t parsed = 0;
            if (gui_playback_parse_u64_bytes(value, value_len, &parsed) && parsed > 0) {
                out_tags->has_rf_sample_rate = true;
                out_tags->rf_sample_rate = parsed;
            }
        } else if (!out_tags->has_duration_seconds &&
                   gui_playback_eq_ascii_ci_bytes(key, key_len, "DURATION_SECONDS")) {
            double parsed = 0.0;
            if (gui_playback_parse_f64_bytes(value, value_len, &parsed) && parsed > 0.0) {
                out_tags->has_duration_seconds = true;
                out_tags->duration_seconds = parsed;
            }
        }
    }

    FLAC__metadata_object_delete(tags_block);
    return out_tags->has_rf_total_samples || out_tags->has_rf_sample_rate || out_tags->has_duration_seconds;
}

static bool gui_playback_file_seek_abs(FILE *file, uint64_t offset) {
    if (!file) return false;
    if (offset > (uint64_t)INT64_MAX) return false;
    return PLAYBACK_FSEEK(file, (playback_file_off_t)offset, SEEK_SET) == 0;
}

static bool gui_playback_file_seek_rel(FILE *file, uint64_t offset) {
    if (!file) return false;
    if (offset > (uint64_t)INT64_MAX) return false;
    return PLAYBACK_FSEEK(file, (playback_file_off_t)offset, SEEK_CUR) == 0;
}

static bool gui_playback_file_tell(FILE *file, uint64_t *out_offset) {
    if (!file || !out_offset) return false;
    playback_file_off_t pos = PLAYBACK_FTELL(file);
    if (pos < 0) return false;
    *out_offset = (uint64_t)pos;
    return true;
}

 //-----------------------------------------------------------------------------
// Decoder IO Layer (libFLAC init_stream callbacks + STREAMINFO patch)
 //-----------------------------------------------------------------------------
 /* The recorder stores the RF sample rate in the FLAC header as a kHz-domain
 * value (20 MSPS -> 20000 Hz) and, on finalized files, scales STREAMINFO
 * total_samples to RF/1000 so the header duration matches real time. The
 * audio stream still contains one FLAC sample per RF sample, so finalized
 * files hold ~1000x more samples than their header claims. libFLAC
 * refuses seeks to any sample >= STREAMINFO total_samples and ignores
 * seektable points beyond it, which silently broke timeline scrubbing on
 * finalized captures (seek_absolute returned false; the old code ignored
 * the return value and desynced the position tracker).
 *
 * Feeding the decoder through our own read callback lets us serve a PATCHED
 * copy of the first 26 file bytes (the STREAMINFO total_samples field, file
 * offsets 18..25, low 36 bits) with the probe-resolved TRUE stream total —
 * the file on disk is never modified. Seeking, the seektable and EOF
 * handling then all operate on real stream positions. */

#define PLAYBACK_IO_HEAD_LEN 26u
#define PLAYBACK_IO_SI_TOTAL_OFF 18u
#define PLAYBACK_IO_SI_TOTAL_END 25u /* inclusive */
#define PLAYBACK_IO_SI_TOTAL_MASK 0xFFFFFFFFFULL
#define PLAYBACK_IO_SI_TOTAL_MOD (1ULL << 36)   /* STREAMINFO total_samples field width */
#define PLAYBACK_IO_STAGE_OFF 0
#define PLAYBACK_IO_STAGE_SERVING 1
#define PLAYBACK_IO_STAGE_SEEK_FILE 2

static void gui_playback_io_reset(playback_io_t *io, FILE *file, void *owner,
                                  uint64_t patch_total) {
    if (!io) return;
    memset(io, 0, sizeof(*io));
    io->file = file;
    io->owner = owner;
    io->patch_total = patch_total;
    io->stage = PLAYBACK_IO_STAGE_OFF;
    io->head_len = 0;

    if (!io->file || patch_total == 0) {
        return;
    }

    /* Stage + patch the STREAMINFO header region. The file is expected at
     * offset 0 (fresh open); rewind defensively before reading. */
    if (PLAYBACK_FSEEK(io->file, 0, SEEK_SET) != 0) {
        return;
    }
    io->head_len = fread(io->head, 1, PLAYBACK_IO_HEAD_LEN, io->file);
    if (PLAYBACK_FSEEK(io->file, 0, SEEK_SET) != 0) {
        io->head_len = 0;
        return;
    }
    if (io->head_len != PLAYBACK_IO_HEAD_LEN) {
        io->head_len = 0;
        return;
    }
    /* Sanity: "fLaC" magic and first metadata block must be STREAMINFO. */
    if (memcmp(io->head, "fLaC", 4) != 0 || (io->head[4] & 0x7Fu) != 0x00u) {
        io->head_len = 0;
        return;
    }

    /* The STREAMINFO total_samples field is only 36 bits (max ~68.7G
     * samples). Long captures exceed it (~28 min at 40 MSPS, ~57 min at
     * 20 MSPS, ~3h49m at 5 MSPS), so the TRUE stream total cannot always be
     * represented. When it cannot, write 0 ("unknown") instead: libFLAC
     * then applies NO seek clamp (seek_absolute rejects targets >= the
     * claimed total only when a total is claimed) and resolves seeks via
     * the seektable / binary search over the real stream. Verified against
     * a 130 GB / 225G-sample capture where patching the true count truncated
     * to total % 2^36 and rejected every seek past that point. */
    uint64_t field_total = (patch_total >= PLAYBACK_IO_SI_TOTAL_MOD) ? 0 : patch_total;

    uint64_t v = 0;
    for (size_t k = 0; k < 8; k++) {
        v = (v << 8) | (uint64_t)io->head[PLAYBACK_IO_SI_TOTAL_OFF + k];
    }
    io->header_total = v & PLAYBACK_IO_SI_TOTAL_MASK;
    v = (v & ~PLAYBACK_IO_SI_TOTAL_MASK) | (field_total & PLAYBACK_IO_SI_TOTAL_MASK);
    for (size_t k = 0; k < 8; k++) {
        io->head[PLAYBACK_IO_SI_TOTAL_OFF + k] =
            (uint8_t)(v >> (56u - 8u * (unsigned)k));
    }
    io->stage = PLAYBACK_IO_STAGE_SERVING;
}

static FLAC__StreamDecoderReadStatus gui_playback_io_read_cb(
    const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes, void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    if (!io || !io->file || !buffer || !bytes || *bytes == 0 ||
        (io->cancel && atomic_load(io->cancel))) {
        return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    }

    size_t want = *bytes;
    size_t n = 0;

    if (io->stage == PLAYBACK_IO_STAGE_SERVING && io->bytes_served < (uint64_t)io->head_len) {
        size_t staged_left = (size_t)((uint64_t)io->head_len - io->bytes_served);
        n = (want < staged_left) ? want : staged_left;
        if (n > 0) {
            memcpy(buffer, io->head + (size_t)io->bytes_served, n);
        }
        if (io->bytes_served + (uint64_t)n >= (uint64_t)io->head_len) {
            io->stage = PLAYBACK_IO_STAGE_SEEK_FILE;
        }
    } else {
        if (io->stage == PLAYBACK_IO_STAGE_SEEK_FILE) {
            /* Staged head fully served: resume real reads after the staged
             * region (the underlying file handle is still at offset 0). */
            if (PLAYBACK_FSEEK(io->file, (playback_file_off_t)io->head_len, SEEK_SET) != 0) {
                return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
            }
            io->stage = PLAYBACK_IO_STAGE_OFF;
        }
        n = fread(buffer, 1, want, io->file);
    }

    *bytes = n;
    if (n == 0) {
        return feof(io->file) ? FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM
                              : FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    }
    io->bytes_served += (uint64_t)n;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

static FLAC__StreamDecoderSeekStatus gui_playback_io_seek_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 absolute_byte_offset, void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    if (!io || !io->file || (io->cancel && atomic_load(io->cancel)))
        return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    if (absolute_byte_offset > (FLAC__uint64)INT64_MAX) {
        return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    }
    if (PLAYBACK_FSEEK(io->file, (playback_file_off_t)absolute_byte_offset, SEEK_SET) != 0) {
        return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    }
    /* Any seek ends staged-head serving semantics (none occur before the
     * initial metadata pass completes, but be safe). */
    if (io->stage != PLAYBACK_IO_STAGE_OFF) {
        io->stage = PLAYBACK_IO_STAGE_OFF;
    }
    return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

static FLAC__StreamDecoderTellStatus gui_playback_io_tell_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 *absolute_byte_offset, void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    if (!io || !io->file || !absolute_byte_offset) {
        return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
    }
    if (io->stage != PLAYBACK_IO_STAGE_OFF) {
        /* While serving the staged head, the reported stream position is the
         * logical position, not the underlying handle position. */
        *absolute_byte_offset = io->bytes_served;
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }
    uint64_t off = 0;
    if (!gui_playback_file_tell(io->file, &off)) {
        return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
    }
    *absolute_byte_offset = off;
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

static FLAC__StreamDecoderLengthStatus gui_playback_io_length_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 *stream_length, void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    if (!io || !io->file || !stream_length) {
        return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
    }
    uint64_t cur = 0;
    if (!gui_playback_file_tell(io->file, &cur)) {
        return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
    }
    uint64_t size = 0;
    if (PLAYBACK_FSEEK(io->file, 0, SEEK_END) != 0 ||
        !gui_playback_file_tell(io->file, &size) ||
        !gui_playback_file_seek_abs(io->file, cur)) {
        return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
    }
    *stream_length = size;
    return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool gui_playback_io_eof_cb(const FLAC__StreamDecoder *decoder, void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    return (io && io->file) ? (feof(io->file) != 0) : true;
}

//-----------------------------------------------------------------------------
// DAW-style paused analysis window — state types (implementation at the end)
//-----------------------------------------------------------------------------
// A dedicated analysis decoder pool per channel renders windows straight from
// the FLAC file while paused (the rolling pipeline only carries one
// 65,536-sample display frame — see the full notes at the end of this file).
// The window decode is split across seek-aligned segment decoders so span
// changes render in a fraction of the sequential decode time.
#define PLAYBACK_ANALYSIS_DECODE_SEGMENTS 8

// One parallel decode segment: its own FILE handle + IO layer + decoder
// (libFLAC decoders are single-threaded), plus its own FFTW plan/scratch.
typedef struct playback_analysis_segment {
    // Persistent segment decoder (created once, reused across windows)
    FILE *file;
    playback_io_t io;
    FLAC__StreamDecoder *decoder;
    bool decoder_ready;
    // FFTW engine (worker side): plans created/re-created in the WORKER
    // thread sequentially (FFTW plan creation is not thread-safe; executing
    // distinct plans IS thread-safe). One true FFT per column over the
    // column's full contiguous samples — the render thread never FFTs.
    fftwf_plan fft_plan;
    int fft_plan_size;            // Padded FFT size of the current plan (0 = none)
    float *fft_in;                 // Column scratch: PLAYBACK_ANALYSIS_HOP_MAX floats
    fftwf_complex *fft_out;        // (HOP_MAX/2+1) complex
    float *frame_buf;              // Magnitude scratch: (HOP_MAX/2+1) floats (NEVER
                                   // a stack array: hop_bins reaches 131073 and a
                                   // 2049-float stack buffer caused a stack-smashing
                                   // segfault on the first flush at 3s/20MSPS)
    // Per-request decode state (worker/segment thread only)
    uint64_t seg_start;          // Absolute sample position of the segment
    uint64_t seg_span;           // Samples this segment decodes
    size_t slice_first;          // First global slice index it captures
    size_t slice_count;          // Slices this segment captures
    size_t hop;                   // Contiguous samples per column (shared)
    uint64_t decoded;           // Samples decoded since seg_start
    size_t slices_done;         // Columns completed so far (local, 0-based)
    size_t col_pos;              // Samples accumulated in the current column
    int64_t col_dc_sum;          // DC accumulator for the current column
    float *dst;                  // Target magnitude buffer (unpublished)
    gui_field_locate_t *fl;      // Field locator fed this segment's samples (NULL = off)
    uint32_t errors_logged;
} playback_analysis_segment_t;

typedef struct {
    atomic_bool inited;          // Decoders + worker ready
    atomic_bool failed;          // Could not be created (logged once)
    uint64_t total_samples;      // Worker snapshot of the latest requested total
    char session_path[FILE_PATH_MAX];         // Immutable session path, copied before thread start
    playback_ctx_t *owner;       // Held until analysis shutdown joins the worker

    // Request (render thread writes params, then bumps req_seq)
    uint64_t req_center;
    uint64_t req_span;           // Span in SAMPLES (computed from duration)
    uint64_t req_total;          // Render-thread length publication snapshot
    int req_sync_mode;           // GUI_FIELD_LOCATE_* (0 = no field marks)
    int req_lines;               // 625 / 525
    double req_rate;             // The file's true rate (the locator's time base)
    atomic_bool locked;         // Short request/result publication critical section
    atomic_uint_fast64_t req_seq;

    // Worker + results (worker fills the unpublished buffer, publishes the
    // index, then bumps done_seq; the render thread reads the published one)
    atomic_bool worker_stop;
    thrd_t worker;
    bool worker_valid;
    atomic_uint_fast64_t done_seq;
    atomic_int publish_idx;      // Latest completed magnitude buffer
    int reader_idx;             // Pinned by render until the next successful poll
    float *mag_buf[3];          // Published, render-pinned, and worker buffers
    // Field starts of each buffer's window (published with it)
    gui_field_mark_t marks[3][64];
    size_t mark_count[3];
    int found_mode[3], found_lines[3];   // What the locator found (AUTO)
    uint64_t hs_pos[3][GUI_FIELD_LOCATE_MAX_HS];   // FM head switches per buffer
    int hs_head[3][GUI_FIELD_LOCATE_MAX_HS];
    size_t hs_n[3];
    gui_field_locate_t fl;      // Worker-owned locator (trace reused across windows)
    // Per-request bookkeeping (worker only)
    uint64_t win_start;
    uint64_t win_span;
    size_t hop;                   // Contiguous samples per column
    // Parallel decode segments (persistent decoders, dispatched per request)
    playback_analysis_segment_t segs[PLAYBACK_ANALYSIS_DECODE_SEGMENTS];
    size_t seg_count;            // Segments successfully initialized
} playback_analysis_t;

static playback_analysis_t s_analysis[2] = {0};

static void gui_playback_analysis_shutdown(playback_analysis_t *a);
static void gui_playback_analysis_release(playback_analysis_t *a);
static void gui_playback_rawwin_shutdown_all(void);
static void gui_playback_analysis_lock(playback_analysis_t *a) {
    while (atomic_exchange(&a->locked, true)) thrd_sleep_ms(1);
}
static void gui_playback_analysis_unlock(playback_analysis_t *a) {
    atomic_store(&a->locked, false);
}

static bool gui_playback_find_audio_offset_and_size(const char *filepath, uint64_t *out_audio_offset, uint64_t *out_file_size) {
    if (!filepath || !out_audio_offset || !out_file_size) return false;
    *out_audio_offset = 0;
    *out_file_size = 0;

    FILE *file = file_open_read_utf8(filepath);
    if (!file) return false;

    bool ok = false;
    do {
        if (PLAYBACK_FSEEK(file, 0, SEEK_END) != 0) break;
        if (!gui_playback_file_tell(file, out_file_size)) break;
        if (!gui_playback_file_seek_abs(file, 0)) break;

        uint8_t magic[4];
        if (fread(magic, 1, sizeof(magic), file) != sizeof(magic)) break;
        if (memcmp(magic, "fLaC", 4) != 0) break;

        while (true) {
            uint8_t header[4];
            if (fread(header, 1, sizeof(header), file) != sizeof(header)) {
                goto done_audio_offset;
            }
            bool is_last = (header[0] & 0x80u) != 0;
            uint32_t length = ((uint32_t)header[1] << 16) |
                              ((uint32_t)header[2] << 8) |
                              (uint32_t)header[3];
            if (!gui_playback_file_seek_rel(file, length)) {
                goto done_audio_offset;
            }
            if (is_last) {
                if (!gui_playback_file_tell(file, out_audio_offset)) {
                    goto done_audio_offset;
                }
                ok = true;
                goto done_audio_offset;
            }
        }
    } while (0);

done_audio_offset:
    fclose(file);
    return ok;
}

static bool gui_playback_read_utf8_coded(const uint8_t *w, size_t len, uint64_t *out_value, size_t *out_consumed) {
    if (!w || len == 0 || !out_value || !out_consumed) return false;
    uint8_t first = w[0];
    uint8_t read_additional = 0;
    uint8_t mask_data = 0x7F;
    uint8_t mask_mark = 0x80;
    while (first & mask_mark) {
        read_additional++;
        mask_data >>= 1;
        mask_mark >>= 1;
    }
    if (read_additional > 0) {
        if (read_additional == 1) {
            return false;
        }
        read_additional--;
    }
    size_t total = 1u + (size_t)read_additional;
    if (total > len) return false;

    uint64_t value = ((uint64_t)(first & mask_data)) << (6u * (unsigned)read_additional);
    for (size_t k = 0; k < (size_t)read_additional; k++) {
        uint8_t byte = w[1 + k];
        if ((byte & 0xC0u) != 0x80u) return false;
        size_t shift = 6u * ((size_t)read_additional - 1u - k);
        value |= ((uint64_t)(byte & 0x3Fu)) << shift;
    }
    *out_value = value;
    *out_consumed = total;
    return true;
}

static bool gui_playback_parse_frame_header(const uint8_t *w, size_t len,
                                            uint16_t *out_block_size, size_t *out_header_len,
                                            uint64_t *out_number, bool *out_variable) {
    if (!w || len < 4 || !out_block_size || !out_header_len || !out_number || !out_variable) {
        return false;
    }

    uint16_t sync = (uint16_t)(((uint16_t)w[0] << 8) | (uint16_t)w[1]);
    if ((sync & 0xFFFEu) != 0xFFF8u) return false;
    if (sync & 0x0002u) return false;
    bool variable = (sync & 0x0001u) != 0;

    uint8_t bs_sr = w[2];
    uint16_t block_size = 0;
    bool read_8bit_bs = false;
    bool read_16bit_bs = false;
    uint8_t block_code = (uint8_t)(bs_sr >> 4);
    if (block_code == 0x0u) {
        return false;
    } else if (block_code == 0x1u) {
        block_size = 192;
    } else if (block_code >= 0x2u && block_code <= 0x5u) {
        block_size = (uint16_t)(576u * (1u << (block_code - 2u)));
    } else if (block_code == 0x6u) {
        read_8bit_bs = true;
    } else if (block_code == 0x7u) {
        read_16bit_bs = true;
    } else {
        block_size = (uint16_t)(256u * (1u << (block_code - 8u)));
    }

    bool read_8bit_sr = false;
    bool read_16bit_sr = false;
    bool read_16bit_sr_ten = false;
    uint8_t sample_rate_code = (uint8_t)(bs_sr & 0x0Fu);
    if (sample_rate_code == 0xCu) {
        read_8bit_sr = true;
    } else if (sample_rate_code == 0xDu) {
        read_16bit_sr = true;
    } else if (sample_rate_code == 0xEu) {
        read_16bit_sr_ten = true;
    } else if (sample_rate_code == 0xFu) {
        return false;
    }

    uint8_t chan_bps_res = w[3];
    if ((chan_bps_res >> 4) >= 0xBu) return false;
    uint8_t bps_code = (uint8_t)((chan_bps_res & 0x0Eu) >> 1);
    if (!(bps_code == 0 || bps_code == 1 || bps_code == 2 || bps_code == 4 || bps_code == 5 || bps_code == 6)) {
        return false;
    }
    if (chan_bps_res & 0x01u) return false;

    uint64_t number = 0;
    size_t utf8_len = 0;
    if (!gui_playback_read_utf8_coded(&w[4], len - 4u, &number, &utf8_len)) {
        return false;
    }
    size_t pos = 4u + utf8_len;

    if (read_8bit_bs) {
        if (pos + 1u > len) return false;
        block_size = (uint16_t)w[pos] + 1u;
        pos += 1u;
    }
    if (read_16bit_bs) {
        if (pos + 2u > len) return false;
        uint16_t bs = (uint16_t)(((uint16_t)w[pos] << 8) | (uint16_t)w[pos + 1u]);
        if (bs == 0xFFFFu) return false;
        block_size = (uint16_t)(bs + 1u);
        pos += 2u;
    }
    if (read_8bit_sr) {
        if (pos + 1u > len) return false;
        pos += 1u;
    }
    if (read_16bit_sr || read_16bit_sr_ten) {
        if (pos + 2u > len) return false;
        pos += 2u;
    }

    if (pos + 1u > len) return false;
    uint8_t crc = 0;
    for (size_t i = 0; i < pos; i++) {
        crc = playback_crc8_table[(uint8_t)(crc ^ w[i])];
    }
    if (crc != w[pos]) return false;

    *out_block_size = block_size;
    *out_header_len = pos + 1u;
    *out_number = number;
    *out_variable = variable;
    return true;
}

// Decide (or keep) the 16-bit conversion mode from one frame/block of
// samples. EVERY convention normalizes into the 12-bit display container so
// playback always shows the capture at its live scale (user rule 2026-11-03:
// "captures should always look like live ... 8/12/16-bit in/out should
// match"). Thresholds, chosen from the measured files:
//   - every sample == 0 (mod 16): the recorder's << 4 grid -> >> 4 restore
//     (RF noise never lands on that grid by chance; a quiet recorder capture
//     is still all-mod-16, so this decision never depends on level)
//   - non-grid peak <= 4096: container-domain values stored raw. This is
//     the RESAMPLED-capture class (user-confirmed 2026-11-03: "it is 8-bit
//     data" - an 8/12-bit capture externally resampled, e.g. 40->20 msps):
//     the resample broke the 16-grid (93.75% non-mod-16 on the measured
//     file) and its filter ripple overshoots the capture's rails (~+9%,
//     peak +-2216 on +-2032 rails). Pass through at container scale;
//     apply_conv16 clamps the overshoot to the container rails exactly like
//     the recorder's own resample path (convert_i16_to_flac_i32: "the soxr
//     resampler can overshoot the 12-bit range on clipped input ... Clamp
//     to the signed 12-bit range").
//   - otherwise (peak > 4096): full-range generic 16-bit -> >> 4 display-
//     container downscale
// A block whose peak stays under 16 (digital silence) leaves the decision
// pending: zero samples convert identically under every convention, so a
// silent lead can never mislead the detector.
static void gui_playback_decide_conv16(int *state, const int32_t *in, uint32_t samples) {
    if (!state || *state != PLAYBACK_CONV16_PENDING || !in || samples == 0) return;
    int32_t peak = 0;
    bool all_mod16 = true;
    for (uint32_t i = 0; i < samples; i++) {
        int32_t v = in[i];
        int32_t mag = v < 0 ? -v : v;
        if (mag > peak) peak = mag;
        if (v & 0xF) all_mod16 = false;
    }
    if (peak < PLAYBACK_CONV16_DECIDE_FLOOR) return;
    *state = (all_mod16 || peak > PLAYBACK_CONV16_DIRECT_MAX)
        ? PLAYBACK_CONV16_SHIFT4 : PLAYBACK_CONV16_PASS;
}

static int16_t gui_playback_apply_conv16(int state, int32_t v) {
    // PASS: container-domain values, with resampler overshoot clamped back
    // to the container rails - the same clamp the recorder's resample path
    // applies when writing (so an externally-resampled capture plays back
    // exactly as if the recorder had resampled it). SHIFT4 covers both the
    // recorder restore and the full-range display downscale. Every branch's
    // output lives in the 12-bit container (in = out at every bit depth),
    // so nothing downstream needs to know the source convention.
    if (state == PLAYBACK_CONV16_PASS) {
        if (v > 2047) v = 2047;
        if (v < -2048) v = -2048;
        return (int16_t)v;
    }
    return (int16_t)(v >> 4);
}

// Publish whether this channel's container rail is a PASS clamp (see
// gui_app.h rf_clip_rail_clamped) once the sticky detector has decided.
static void gui_playback_note_conv16(playback_ctx_t *ctx, int channel) {
    if (!ctx || !ctx->app) return;
    atomic_store(&ctx->app->rf_clip_rail_clamped[channel == 1 ? 1 : 0],
                 ctx->conv16_state[channel == 1 ? 1 : 0] == PLAYBACK_CONV16_PASS);
}

// Map a signed sample of `bits` width (<= 12) into the 12-bit container by
// left-justification (8-bit << 4, 10-bit << 2); wider depths take the top 12
// bits (24-bit >> 12, 32-bit >> 20). Callers center unsigned formats first
// (WAV 8-bit at 128, cxadc u16 ten-bit at 512).
static int16_t gui_playback_scale_to_container(int32_t v, int bits) {
    if (bits >= 12) return (int16_t)(v >> (bits - 12));
    return (int16_t)(v << (12 - bits));
}

//-----------------------------------------------------------------------------
// Input Container Sniffing (content first, extension only for raw PCM)
//-----------------------------------------------------------------------------

// FLAC-Chop's model: the container is ALWAYS decided by the first bytes
// (fLaC -> native FLAC, OggS + 0x7F "FLAC" mapping -> Ogg FLAC, RIFF/WAVE ->
// PCM WAV), so renamed captures just work; the extension is only consulted
// for headerless raw PCM (which carries no magic at all) and the packed .lds.
// Known container extensions WITHOUT their magic still route to the matching
// prober so the failure names what the file actually is ("no Ogg capture
// pattern at offset 0"), never a generic "unsupported".
static bool gui_playback_ext_equals(const char *filename, const char *ext) {
    if (!filename || !ext) return false;
    const char *dot = strrchr(filename, '.');
    if (!dot || dot == filename || !dot[1]) return false;
    return gui_playback_eq_ascii_ci_bytes((const uint8_t *)(dot + 1), strlen(dot + 1), ext);
}

// Sniff the container of `filepath`. Returns true with *out_fmt set (and the
// first four bytes copied to out_magic for precise error text); returns false
// with a specific, actionable message in `err` for files playback cannot read
// at all (non-FLAC Ogg codecs, ID3-prefixed FLAC, unknown types).
static bool gui_playback_sniff_format(const char *filepath, playback_input_format_t *out_fmt,
                                      uint8_t out_magic[4], char *err, size_t err_len) {
    if (!filepath || !out_fmt || !out_magic || !err || err_len == 0) return false;
    err[0] = '\0';
    *out_fmt = PLAYBACK_INPUT_FLAC;
    out_magic[0] = out_magic[1] = out_magic[2] = out_magic[3] = 0;

    const char *filename = filepath;
    const char *slash = strrchr(filepath, '/');
    const char *backslash = strrchr(filepath, '\\');
    if (backslash && (!slash || backslash > slash)) slash = backslash;
    if (slash) filename = slash + 1;

    FILE *file = file_open_read_utf8(filepath);
    if (!file) {
        snprintf(err, err_len, "open failed: %s", filepath);
        return false;
    }
    uint8_t head[64] = {0};
    size_t n = fread(head, 1, sizeof(head), file);
    fclose(file);
    memcpy(out_magic, head, 4);

    if (n >= 4 && memcmp(head, "fLaC", 4) == 0) {
        *out_fmt = PLAYBACK_INPUT_FLAC;
        return true;
    }
    if (n >= 4 && memcmp(head, "OggS", 4) == 0) {
        // Classify from the first page payload (never by extension): only an
        // Ogg FLAC mapping header is playable; name the codec otherwise so
        // the user gets a real error instead of a decode failure.
        const char *codec = "unknown";
        bool classified = false;
        if (n > 27u + head[26]) {
            const uint8_t *payload = head + 27u + head[26];
            size_t payload_len = n - (size_t)(27u + head[26]);
            if (payload_len >= 5 && payload[0] == 0x7F && memcmp(payload + 1, "FLAC", 4) == 0) {
                *out_fmt = PLAYBACK_INPUT_OGG_FLAC;
                return true;
            }
            if (payload_len >= 7 && payload[0] == 0x01 && memcmp(payload + 1, "vorbis", 6) == 0) {
                codec = "Vorbis";
            } else if (payload_len >= 8 && memcmp(payload, "OpusHead", 8) == 0) {
                codec = "Opus";
            } else if (payload_len >= 8 && memcmp(payload, "Speex   ", 8) == 0) {
                codec = "Speex";
            } else if (payload_len >= 7 && payload[0] == 0x80 && memcmp(payload + 1, "theora", 6) == 0) {
                codec = "Theora";
            }
            classified = payload_len > 0;
        }
        (void)classified;
        snprintf(err, err_len,
                 "this is an Ogg %s stream, not Ogg FLAC - playback only cuts FLAC RF/audio captures",
                 codec);
        return false;
    }
    if (n >= 3 && memcmp(head, "ID3", 3) == 0) {
        snprintf(err, err_len,
                 "this FLAC carries a leading ID3v2 tag, which playback cannot read - strip it first, "
                 "e.g. `ffmpeg -i in.flac -c copy -map_metadata -1 -write_id3v2 0 out.flac`");
        return false;
    }
    if (n >= 12 && memcmp(head, "RIFF", 4) == 0 && memcmp(head + 8, "WAVE", 4) == 0) {
        *out_fmt = PLAYBACK_INPUT_WAV;
        return true;
    }

    // Headerless from here: only the raw PCM extensions and the packed .lds.
    if (gui_playback_ext_equals(filename, "u8") || gui_playback_ext_equals(filename, "r8") ||
        gui_playback_ext_equals(filename, "8u")) {
        *out_fmt = PLAYBACK_INPUT_U8;
        return true;
    }
    if (gui_playback_ext_equals(filename, "s8") || gui_playback_ext_equals(filename, "8s")) {
        *out_fmt = PLAYBACK_INPUT_S8;
        return true;
    }
    if (gui_playback_ext_equals(filename, "u16") || gui_playback_ext_equals(filename, "r16") ||
        gui_playback_ext_equals(filename, "16u")) {
        *out_fmt = PLAYBACK_INPUT_U16;
        return true;
    }
    if (gui_playback_ext_equals(filename, "s16") || gui_playback_ext_equals(filename, "16s")) {
        *out_fmt = PLAYBACK_INPUT_S16;
        return true;
    }
    if (gui_playback_ext_equals(filename, "lds")) {
        *out_fmt = PLAYBACK_INPUT_LDS;
        return true;
    }
    if (gui_playback_ext_equals(filename, "raw") || gui_playback_ext_equals(filename, "bin") ||
        gui_playback_ext_equals(filename, "pcm")) {
        // 8-bit vs 16-bit is ambiguous without a header; the cxadc 8-bit mode
        // is by far the most common, so default to u8 and warn (FLAC-Chop's
        // choice). Use .u8/.s8/.u16/.s16 to disambiguate.
        fprintf(stderr,
                "[PLAYBACK] headerless .raw/.bin/.pcm: assumed unsigned 8-bit mono; "
                "use .u8/.s8/.u16/.s16 extensions to disambiguate\n");
        *out_fmt = PLAYBACK_INPUT_U8;
        return true;
    }
    // Known container extensions without their magic still go to the matching
    // prober for a precise error naming the actual first bytes.
    if (gui_playback_ext_equals(filename, "flac")) {
        *out_fmt = PLAYBACK_INPUT_FLAC;
        return true;
    }
    if (gui_playback_ext_equals(filename, "wav")) {
        *out_fmt = PLAYBACK_INPUT_WAV;
        return true;
    }
    if (gui_playback_ext_equals(filename, "ldf") || gui_playback_ext_equals(filename, "oga") ||
        gui_playback_ext_equals(filename, "ogg")) {
        *out_fmt = PLAYBACK_INPUT_OGG_FLAC;
        return true;
    }
    snprintf(err, err_len,
             "unsupported file type (%s): expected FLAC (fLaC marker), Ogg FLAC (OggS), WAV (RIFF), "
             "or raw u8/s8/u16/s16 RF data (also .8u/.8s/.16u/.16s/.raw/.bin/.pcm/.lds)",
             filename);
    return false;
}

//-----------------------------------------------------------------------------
// Raw / WAV / .lds sample readers
//-----------------------------------------------------------------------------

#define PLAYBACK_LDS_GROUP_BYTES 5u     // one DdD packing group: 4 samples
#define PLAYBACK_LDS_GROUP_SAMPLES 4u
#define PLAYBACK_LDS_DEFAULT_MSPS 40.0   // every .lds is a 40 MSPS ld-decode RF capture
                                        // (ld-lds-converter's own default rate, used
                                        // silently); an <n>msps hint overrides

// Parse a PCM RIFF/WAVE header: walk the chunk list (skipping unknown chunks
// like JUNK/LIST/bext, honouring the odd-chunk pad byte) to find `fmt ` and
// `data`. Streaming writers store 0 or 0xFFFFFFFF as the data size; the data
// span is clamped to EOF in every case. Only PCM (0x0001) and
// WAVE_FORMAT_EXTENSIBLE (0xFFFE) are accepted, 8/16/24/32-bit mono.
static bool gui_playback_parse_wav(FILE *file, uint64_t file_size,
                                   uint32_t *out_rate, uint32_t *out_bits,
                                   uint16_t *out_channels,
                                   uint64_t *out_data_offset, uint64_t *out_data_bytes,
                                   char *err, size_t err_len) {
    uint8_t riff[12];
    if (!gui_playback_file_seek_abs(file, 0) || fread(riff, 1, 12, file) != 12 ||
        memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        snprintf(err, err_len, "not a RIFF/WAVE file");
        return false;
    }
    bool have_fmt = false, have_data = false;
    uint32_t rate = 0, bits = 0;
    uint16_t wav_channels = 0;   // fmt-branch value published to the tail
    uint64_t data_offset = 0, data_bytes = 0;
    uint64_t pos = 12;
    while (!have_fmt || !have_data) {
        if (pos + 8 > file_size) break;
        uint8_t hdr[8];
        if (!gui_playback_file_seek_abs(file, pos) || fread(hdr, 1, 8, file) != 8) break;
        uint64_t len = (uint64_t)hdr[4] | ((uint64_t)hdr[5] << 8) |
                      ((uint64_t)hdr[6] << 16) | ((uint64_t)hdr[7] << 24);
        uint64_t body = pos + 8;
        if (memcmp(hdr, "fmt ", 4) == 0) {
            uint8_t fmt[40];
            uint64_t want = len < sizeof(fmt) ? len : sizeof(fmt);
            if (want < 16 || fread(fmt, 1, (size_t)want, file) != (size_t)want) break;
            uint16_t audio_format = (uint16_t)((uint16_t)fmt[0] | ((uint16_t)fmt[1] << 8));
            uint16_t channels = (uint16_t)((uint16_t)fmt[2] | ((uint16_t)fmt[3] << 8));
            rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                   ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            bits = (uint32_t)fmt[14] | ((uint32_t)fmt[15] << 8);
            if (audio_format != 0x0001 && audio_format != 0xFFFE) {
                snprintf(err, err_len,
                         "WAV fmt is not PCM (format tag 0x%04x) - only PCM WAV is supported",
                         audio_format);
                return false;
            }
            if (bits != 8 && bits != 16 && bits != 24 && bits != 32) {
                snprintf(err, err_len,
                         "WAV: unsupported PCM layout (%u-bit, %u ch) - expected 8/16/24/32-bit",
                         bits, channels);
                return false;
            }
            if (out_channels) {
                // Audio-slot caller (the drag-and-drop monitor source): the
                // clockgen PCM1802 capture is 3/4-channel interleaved; the
                // feed takes CH1/CH2 (mono duplicates to both ears).
                if (channels == 0 || channels > 8) {
                    snprintf(err, err_len,
                             "WAV has %u channels - expected 1-8", channels);
                    return false;
                }
            } else if (channels != 1) {
                snprintf(err, err_len,
                         "WAV has %u channels (expected mono - one playback file per RF channel)",
                         channels);
                return false;
            }
            wav_channels = channels;
            have_fmt = true;
        } else if (memcmp(hdr, "data", 4) == 0) {
            uint64_t avail = file_size > body ? file_size - body : 0;
            // Streaming writers store 0 or 0xFFFFFFFF as the data size; clamp
            // the span to EOF in every case.
            uint64_t span = (len == 0 || len == 0xFFFFFFFFu) ? avail : len;
            if (span > avail) span = avail;
            data_offset = body;
            data_bytes = span;
            have_data = true;
            break;
        }
        pos = body + len + (len & 1);  // chunk body + the odd-size pad byte
    }
    if (!have_fmt) {
        snprintf(err, err_len, "WAV: no fmt chunk (not a PCM WAV)");
        return false;
    }
    if (!have_data) {
        snprintf(err, err_len, "WAV: no data chunk");
        return false;
    }
    if (rate == 0 || bits == 0) {
        snprintf(err, err_len, "WAV: zero sample rate or bit depth in fmt chunk");
        return false;
    }
    *out_rate = rate;
    *out_bits = bits;
    if (out_channels) *out_channels = wav_channels;
    *out_data_offset = data_offset;
    *out_data_bytes = data_bytes;
    return true;
}

// Open + fully resolve a raw/WAV/.lds channel file: everything the reader and
// the file info need is derived once here (byte span, exact total, real
// rate). `r` receives the reader state with its FILE* assigned (the caller
// aliases it into ctx->file_a/file_b); `info` receives the resolved metadata
// including a specific error message on failure.
static bool gui_playback_raw_open(playback_raw_reader_t *r, playback_file_info_t *info,
                                  const char *filepath, playback_input_format_t fmt,
                                  char *err, size_t err_len) {
    memset(r, 0, sizeof(*r));
    r->format = fmt;
    if (err && err_len) err[0] = '\0';
    if (!info) {
        snprintf(err, err_len, "internal: no file info");
        return false;
    }

    FILE *file = file_open_read_utf8(filepath);
    if (!file) {
        snprintf(err, err_len, "open failed: %s", filepath);
        goto fail;
    }
    if (PLAYBACK_FSEEK(file, 0, SEEK_END) != 0 ||
        !gui_playback_file_tell(file, &r->file_size) ||
        !gui_playback_file_seek_abs(file, 0)) {
        snprintf(err, err_len, "stat failed: %s", filepath);
        fclose(file);
        goto fail;
    }

    uint32_t hifi_rate = fmt == PLAYBACK_INPUT_S16
        ? gui_playback_hifi_rf_filename_rate(filepath, "s16") : 0;
    double msps = 0.0;
    r->hifi_rf_pcm16 = hifi_rate != 0;
    bool have_msps = r->hifi_rf_pcm16 || gui_playback_extract_msps_hint(filepath, &msps);

    if (fmt == PLAYBACK_INPUT_WAV) {
        uint32_t rate = 0, bits = 0;
        if (!gui_playback_parse_wav(file, r->file_size, &rate, &bits, NULL,
                                    &r->data_offset, &r->data_bytes, err, err_len)) {
            fclose(file);
            goto fail;
        }
        r->bits = bits;
        r->total_samples = r->data_bytes / (uint64_t)(bits / 8);  // mono: one byte frame per sample
        // WAV rate resolution (FLAC-Chop's rule): a standard audio rate is
        // real audio as-is; a header rate above 1 MHz is a real RF rate (some
        // cxadc/DdD wav writers record the true MHz rate); anything else
        // (e.g. 20000) is the RF /1000 convention.
        if (gui_playback_is_audio_sample_rate(rate) || rate > 1000000u) {
            info->real_sample_rate_hz = (double)rate;
        } else {
            info->real_sample_rate_hz = (double)rate * 1000.0;
            fprintf(stderr,
                    "[PLAYBACK] WAV header rate %u Hz is the RF /1000 convention (%.0f Hz real)\n",
                    rate, info->real_sample_rate_hz);
        }
        info->sample_rate = rate;
        info->bits_per_sample = (uint8_t)bits;
    } else if (fmt == PLAYBACK_INPUT_LDS) {
        // Packed 10-bit DdD RF: the packing is fully defined (4 samples per 5
        // bytes, centre 512), so the totals are exact from the file size. Like
        // raw PCM there is no header, but the format has exactly one rate:
        // every .lds is a 40 MSPS ld-decode capture - used silently, not a
        // guess; an explicit <n>msps hint still wins for renamed files.
        if (!have_msps) msps = PLAYBACK_LDS_DEFAULT_MSPS;
        r->bits = 10;
        r->data_offset = 0;
        r->data_bytes = r->file_size;
        r->total_samples = (r->file_size / PLAYBACK_LDS_GROUP_BYTES) * PLAYBACK_LDS_GROUP_SAMPLES;
        if (r->file_size % PLAYBACK_LDS_GROUP_BYTES) {
            fprintf(stderr,
                    "[PLAYBACK] packed .lds file size is not a multiple of 5: dropping %llu "
                    "trailing byte(s) that don't form a whole 4-sample group\n",
                    (unsigned long long)(r->file_size % PLAYBACK_LDS_GROUP_BYTES));
        }
        info->real_sample_rate_hz = msps * 1000000.0;
        info->sample_rate = (uint32_t)(msps * 1000.0);  // kHz-domain equivalent (40 MSPS -> 40000)
        info->bits_per_sample = 10;                     // the true source depth (packed 4-per-5)
    } else {
        // Headerless raw PCM: width/signedness come from the sniffed
        // extension, the count is exact from the file size, and the REAL rate
        // can only come from an <n>msps filename hint - without it the rate
        // is unknowable, which is a hard error (never guess).
        if (!have_msps) {
            snprintf(err, err_len,
                     "raw %s audio has no header, so the sample rate is unknowable: rename the file "
                     "with the rate (e.g. ..._8-bit_20msps.u8) - the <n>msps hint is required",
                     fmt == PLAYBACK_INPUT_U8 ? "u8" : fmt == PLAYBACK_INPUT_S8 ? "s8"
                     : fmt == PLAYBACK_INPUT_U16 ? "u16" : "s16");
            fclose(file);
            goto fail;
        }
        r->bits = (fmt == PLAYBACK_INPUT_U8 || fmt == PLAYBACK_INPUT_S8) ? 8 : 16;
        r->data_offset = 0;
        r->data_bytes = r->file_size;
        r->total_samples = r->file_size / (uint64_t)(r->bits / 8);
        info->real_sample_rate_hz = hifi_rate ? (double)hifi_rate : msps * 1000000.0;
        info->sample_rate = hifi_rate ? hifi_rate / 1000u : (uint32_t)(msps * 1000.0);
        info->bits_per_sample = (uint8_t)r->bits;
    }

    if (r->total_samples == 0) {
        snprintf(err, err_len, "no audio data in %s", filepath);
        fclose(file);
        goto fail;
    }
    if (!gui_playback_file_seek_abs(file, r->data_offset)) {
        snprintf(err, err_len, "seek failed: %s", filepath);
        fclose(file);
        goto fail;
    }
    r->file = file;
    info->format = (int)fmt;
    info->total_samples = r->total_samples;
    info->header_total_samples = r->total_samples;  // no header lies in these formats
    info->duration_seconds = info->real_sample_rate_hz > 0.0
        ? (double)r->total_samples / info->real_sample_rate_hz : 0.0;
    info->valid = true;
    return true;

fail:
    snprintf(info->error, sizeof(info->error), "%s", err ? err : "open failed");
    info->valid = false;
    return false;
}

// Convert up to `want` samples at the reader cursor into the 12-bit display
// container; returns the number produced (0 = end of the audio span). Reads
// stay bounded (never more than the requested samples, plus at most three
// carried .lds group mates from a previous partial group).
static size_t gui_playback_raw_read(playback_ctx_t *ctx, int channel, int16_t *out, size_t want) {
    playback_raw_reader_t *r = &ctx->raw[channel];
    if (!r->file || !out || want == 0 || r->total_samples == 0 ||
        r->cursor_sample >= r->total_samples) {
        return 0;
    }
    uint64_t remaining = r->total_samples - r->cursor_sample;
    size_t chunk = want < remaining ? want : (size_t)remaining;
    size_t produced = 0;
    uint8_t buf[5120];  // 4096 s16 samples per pass; >= one max .lds group batch

    // .lds group mates a previous bounded read left behind come first (they
    // are exactly the samples at the cursor).
    while (r->carry_len > 0 && produced < chunk) {
        out[produced++] = r->carry[0];
        r->carry[0] = r->carry[1];
        r->carry[1] = r->carry[2];
        r->carry_len--;
    }

    switch (r->format) {
        case PLAYBACK_INPUT_U8:
        case PLAYBACK_INPUT_S8: {
            while (produced < chunk) {
                size_t n = chunk - produced;
                if (n > sizeof(buf)) n = sizeof(buf);
                size_t got = fread(buf, 1, n, r->file);
                if (got == 0) break;
                for (size_t i = 0; i < got; i++) {
                    // u8: cxadc unsigned, centre 128; s8: signed. Both are the
                    // 8-bit top of the 12-bit container -> << 4.
                    int32_t v = (r->format == PLAYBACK_INPUT_U8)
                        ? ((int32_t)buf[i] - 128) : (int32_t)(int8_t)buf[i];
                    out[produced++] = gui_playback_scale_to_container(v, 8);
                }
            }
            break;
        }
        case PLAYBACK_INPUT_U16:
        case PLAYBACK_INPUT_S16:
        case PLAYBACK_INPUT_WAV: {
            uint32_t width = (r->format == PLAYBACK_INPUT_WAV) ? (r->bits / 8u) : 2u;
            while (produced < chunk) {
                size_t samples = chunk - produced;
                if (samples > sizeof(buf) / width) samples = sizeof(buf) / width;
                size_t items = fread(buf, width, samples, r->file);
                if (items == 0) break;
                if (r->format == PLAYBACK_INPUT_U16) {
                    // cxadc tenbit: unsigned 10-bit word, centre 512 -> << 2
                    // into the 12-bit container (the exact (value-512)*64 s16
                    // grid >> 4). Values beyond the 10-bit grid clamp.
                    for (size_t i = 0; i < items; i++) {
                        uint32_t w = (uint32_t)buf[2 * i] | ((uint32_t)buf[2 * i + 1] << 8);
                        int32_t v = (int32_t)w - 512;
                        if (v > 511) v = 511;
                        if (v < -512) v = -512;
                        out[produced++] = (int16_t)(v << 2);
                    }
                } else if (r->format == PLAYBACK_INPUT_WAV && r->bits == 8) {
                    // WAV 8-bit PCM is unsigned, centred at 128.
                    for (size_t i = 0; i < items; i++) {
                        out[produced++] =
                            gui_playback_scale_to_container((int32_t)buf[i] - 128, 8);
                    }
                } else if (width == 2) {
                    // 16-bit signed sources (raw s16 / WAV16) share the FLAC
                    // write-callback convention detector: recorder 12-bit
                    // << 4 grid (>> 4 restore) vs container-compatible
                    // direct values (pass through) vs 13-bit domain (>> 1)
                    // vs full-range (>> 4 display downscale). Every branch
                    // lands in the 12-bit container.
                    int32_t wide[sizeof(buf) / 2];
                    for (size_t i = 0; i < items; i++) {
                        wide[i] = (int32_t)(int16_t)((uint16_t)buf[2 * i] | ((uint16_t)buf[2 * i + 1] << 8));
                    }
                    gui_playback_decide_conv16(&ctx->conv16_state[channel], wide, (uint32_t)items);
                    gui_playback_note_conv16(ctx, channel);
                    for (size_t i = 0; i < items; i++) {
                        out[produced++] =
                            gui_playback_apply_conv16(ctx->conv16_state[channel], wide[i]);
                    }
                } else {
                    // WAV 24/32-bit: take the top 12 bits of the signed value.
                    for (size_t i = 0; i < items; i++) {
                        const uint8_t *b = buf + i * width;
                        uint32_t u;
                        int32_t v;
                        if (r->bits == 24) {
                            u = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16);
                            // Sign-extend from 24 bits in the unsigned domain.
                            if (u & 0x800000u) u |= 0xFF000000u;
                        } else {
                            u = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                                ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
                        }
                        // unsigned -> signed without impl-defined conversion:
                        // values below 2^31 map directly; the rest shift down
                        // and add INT32_MIN (both sides stay in range).
                        v = (u & 0x80000000u)
                            ? (int32_t)(u - 0x80000000u) + INT32_MIN
                            : (int32_t)u;
                        out[produced++] = (int16_t)(v >> (r->bits - 12));
                    }
                }
            }
            break;
        }
        case PLAYBACK_INPUT_LDS: {
            while (produced < chunk) {
                // One 5-byte group -> 4 ten-bit words, centre 512, scaled
                // (value - 512) * 4 into the 12-bit container (the exact
                // 16-bit (value-512)*64 grid >> 4 of the reference unpacker).
                uint8_t group[PLAYBACK_LDS_GROUP_BYTES];
                if (fread(group, 1, sizeof(group), r->file) != sizeof(group)) break;
                uint32_t w[PLAYBACK_LDS_GROUP_SAMPLES];
                w[0] = ((uint32_t)group[0] * 4u) + ((uint32_t)(group[1] & 0xC0) >> 6);
                w[1] = ((uint32_t)(group[1] & 0x3F) * 16u) + ((uint32_t)(group[2] & 0xF0) >> 4);
                w[2] = ((uint32_t)(group[2] & 0x0F) * 64u) + ((uint32_t)(group[3] & 0xFC) >> 2);
                w[3] = ((uint32_t)(group[3] & 0x03) * 256u) + (uint32_t)group[4];
                for (uint32_t i = 0; i < PLAYBACK_LDS_GROUP_SAMPLES; i++) {
                    if (r->skip > 0) {
                        // Mid-group seek target: the leading group mates
                        // before the cursor sample are dropped, never counted.
                        r->skip--;
                        continue;
                    }
                    int32_t v = (int32_t)w[i] - 512;
                    if (v > 511) v = 511;
                    if (v < -512) v = -512;
                    int16_t s = (int16_t)(v << 2);
                    if (produced < chunk) {
                        out[produced++] = s;
                    } else {
                        // Bounded read ended inside the group: keep the
                        // unconsumed mates for the next call.
                        r->carry[r->carry_len++] = s;
                    }
                }
            }
            break;
        }
        default:
            break;
    }
    r->cursor_sample += produced;
    return produced;
}

// Position a raw channel at an exact sample (whole-sample boundaries for the
// byte formats; group-aligned with a leading skip for packed .lds). The next
// read then starts exactly at `sample` - the raw analogue of the FLAC seek
// attempt's exact-target-slice property.
static bool gui_playback_raw_seek(playback_ctx_t *ctx, int channel, uint64_t sample) {
    playback_raw_reader_t *r = &ctx->raw[channel];
    if (!r->file || r->total_samples == 0) return false;
    if (sample >= r->total_samples) sample = r->total_samples - 1;
    uint64_t byte = r->data_offset;
    if (r->format == PLAYBACK_INPUT_LDS) {
        byte += (sample / PLAYBACK_LDS_GROUP_SAMPLES) * PLAYBACK_LDS_GROUP_BYTES;
        r->skip = (uint32_t)(sample % PLAYBACK_LDS_GROUP_SAMPLES);
    } else {
        byte += sample * (uint64_t)(r->bits / 8);
        r->skip = 0;
    }
    if (!gui_playback_file_seek_abs(r->file, byte)) return false;
    r->cursor_sample = sample;
    r->carry_len = 0;
    return true;
}

static bool gui_playback_raw_eof(const playback_ctx_t *ctx, int channel) {
    const playback_raw_reader_t *r = &ctx->raw[channel];
    return r->total_samples == 0 || r->cursor_sample >= r->total_samples;
}

//-----------------------------------------------------------------------------
// Ogg FLAC (.ldf/.oga/.ogg) demux + remux
//-----------------------------------------------------------------------------

// The vhs-decode / ld-decode `.ldf` RF capture format is Ogg-wrapped FLAC
// (ffmpeg ... -acodec flac -f ogg), not native FLAC. Playback bridges it
// with a full-file remux into a session temp NATIVE FLAC (the FLAC-Chop
// window-remux model, simplified: a whole-file remux starts at frame 0, so
// frame packets are copied verbatim - no renumbering, no CRC recompute):
// the existing native machinery (IO-layer seeks, length resolution,
// paused-analysis decoders) then works on the temp unchanged, while
// playback stays streaming (bounded-memory page/packet buffers) and the
// temp is unlinked on release. The EXACT length comes from the remux's own
// copied-frame sum (cross-checked against the last Ogg page's 64-bit
// granule position, which is correct even when a piped ffmpeg writer left
// STREAMINFO total_samples = 0 - the real-world .ldf case).

#define PLAYBACK_OGG_PAGE_HEADER_BYTES 27u
#define PLAYBACK_OGG_MAX_SEGMENTS 255u
#define PLAYBACK_OGG_MAX_PAGE_BYTES \
    (PLAYBACK_OGG_PAGE_HEADER_BYTES + PLAYBACK_OGG_MAX_SEGMENTS + PLAYBACK_OGG_MAX_SEGMENTS * 255u)
#define PLAYBACK_OGG_NO_GRANULE UINT64_MAX
#define PLAYBACK_OGG_HEADER_PAGE_LIMIT 4096u
#define PLAYBACK_OGG_MAX_COMMENT_BYTES (64u * 1024u)   // larger comments are parsed but not carried into the remux
#define PLAYBACK_OGG_SCAN_CHUNK_BYTES (1u << 20)
// One FLAC frame packet (an Ogg packet): a page payload holds at most 255 x
// 255 bytes, but a frame SPANS pages - the worst case is a 65535-sample
// 32-bit verbatim frame (~262 KB), so packet buffers/limits use this bound,
// not the page bound.
#define PLAYBACK_OGG_MAX_PACKET_BYTES (65535u * 4u + 4096u)

// Ogg page CRC-32 (poly 0x04C11DB7, init 0, MSB-first, no final xor). The
// table is generated on first use; concurrent first uses (an idle validate
// on the render thread racing the background loader) both compute identical
// values into the static table, and the ready flag is an atomic, so the
// result is published only after the full table is in place.
static uint32_t s_ogg_crc_table[256];
static atomic_int s_ogg_crc_table_ready;

static uint32_t gui_playback_ogg_crc(uint32_t crc, const uint8_t *data, size_t len) {
    if (!atomic_load(&s_ogg_crc_table_ready)) {
        uint32_t table[256];
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t r = i << 24;
            for (int k = 0; k < 8; k++) {
                r = (r & 0x80000000u) ? ((r << 1) ^ 0x04C11DB7u) : (r << 1);
            }
            table[i] = r;
        }
        memcpy(s_ogg_crc_table, table, sizeof(table));
        atomic_store(&s_ogg_crc_table_ready, 1);
    }
    for (size_t i = 0; i < len; i++) {
        crc = (crc << 8) ^ s_ogg_crc_table[((crc >> 24) ^ data[i]) & 0xFFu];
    }
    return crc;
}

typedef enum {
    PLAYBACK_OGG_PAGE_OK = 0,
    PLAYBACK_OGG_PAGE_EOF,        // clean end of file exactly at a page boundary
    PLAYBACK_OGG_PAGE_TRUNCATED,  // file ends inside a page (interrupted capture)
    PLAYBACK_OGG_PAGE_BAD,        // not a valid page (no capture pattern, bad version, CRC mismatch)
} playback_ogg_page_status_t;

typedef struct {
    FILE *file;
    uint64_t file_size;
    uint64_t offset;              // file offset of the page most recently read
    uint64_t page_len;            // total bytes of that page (header + lacing + payload)
    uint8_t header_type;
    uint64_t granule;             // PLAYBACK_OGG_NO_GRANULE when no packet completes here
    uint32_t serial;
    uint32_t nseg;                // lacing value count
    uint8_t *buf;                 // heap page buffer (max page size)
    const uint8_t *segments;      // nseg lacing values (inside buf)
    const uint8_t *payload;       // payload bytes (inside buf)
    size_t payload_len;
} playback_ogg_page_t;

static size_t gui_playback_read_full(FILE *file, void *dst, size_t len) {
    uint8_t *p = (uint8_t *)dst;
    size_t got = 0;
    while (got < len) {
        size_t n = fread(p + got, 1, len - got, file);
        if (n == 0) break;
        got += n;
    }
    return got;
}

// Read + CRC-verify one Ogg page at the file's current position.
static playback_ogg_page_status_t gui_playback_ogg_read_page(playback_ogg_page_t *pg) {
    uint64_t at = 0;
    if (!gui_playback_file_tell(pg->file, &at)) return PLAYBACK_OGG_PAGE_BAD;
    if (at >= pg->file_size) return PLAYBACK_OGG_PAGE_EOF;

    uint8_t header[PLAYBACK_OGG_PAGE_HEADER_BYTES];
    if (gui_playback_read_full(pg->file, header, sizeof(header)) != sizeof(header)) {
        return PLAYBACK_OGG_PAGE_TRUNCATED;
    }
    if (memcmp(header, "OggS", 4) != 0 || header[4] != 0) return PLAYBACK_OGG_PAGE_BAD;

    // The lacing table follows the 27-byte header (it is NOT part of it): read
    // it into the page buffer, derive the payload length from its values.
    uint32_t nseg = header[26];
    if ((uint64_t)PLAYBACK_OGG_PAGE_HEADER_BYTES + nseg > PLAYBACK_OGG_MAX_PAGE_BYTES) {
        return PLAYBACK_OGG_PAGE_BAD;
    }
    memcpy(pg->buf, header, sizeof(header));
    if (nseg > 0 &&
        gui_playback_read_full(pg->file, pg->buf + PLAYBACK_OGG_PAGE_HEADER_BYTES, nseg) != nseg) {
        return PLAYBACK_OGG_PAGE_TRUNCATED;
    }
    uint64_t payload_len = 0;
    for (uint32_t i = 0; i < nseg; i++) {
        payload_len += pg->buf[PLAYBACK_OGG_PAGE_HEADER_BYTES + i];
    }
    uint64_t total = (uint64_t)PLAYBACK_OGG_PAGE_HEADER_BYTES + nseg + payload_len;
    if (total > PLAYBACK_OGG_MAX_PAGE_BYTES) return PLAYBACK_OGG_PAGE_BAD;
    if (at + total > pg->file_size) return PLAYBACK_OGG_PAGE_TRUNCATED;
    if (payload_len > 0 &&
        gui_playback_read_full(pg->file, pg->buf + PLAYBACK_OGG_PAGE_HEADER_BYTES + nseg,
                               (size_t)payload_len) != (size_t)payload_len) {
        return PLAYBACK_OGG_PAGE_TRUNCATED;
    }

    // Verify the page CRC (computed over the page with the CRC field zeroed).
    uint32_t stored = (uint32_t)header[22] | ((uint32_t)header[23] << 8) |
                      ((uint32_t)header[24] << 16) | ((uint32_t)header[25] << 24);
    memset(pg->buf + 22, 0, 4);
    if (gui_playback_ogg_crc(0, pg->buf, (size_t)total) != stored) {
        return PLAYBACK_OGG_PAGE_BAD;
    }

    pg->offset = at;
    pg->page_len = total;
    pg->header_type = header[5];
    pg->granule = 0;
    for (int k = 7; k >= 0; k--) {
        pg->granule = (pg->granule << 8) | (uint64_t)header[6 + k];
    }
    pg->serial = (uint32_t)header[14] | ((uint32_t)header[15] << 8) |
                 ((uint32_t)header[16] << 16) | ((uint32_t)header[17] << 24);
    pg->nseg = nseg;
    pg->segments = pg->buf + PLAYBACK_OGG_PAGE_HEADER_BYTES;
    pg->payload = pg->segments + nseg;
    pg->payload_len = (size_t)payload_len;
    return PLAYBACK_OGG_PAGE_OK;
}

// STREAMINFO payload offsets (the packed 64-bit rate/ch/bps/total word sits
// at payload bytes 10..17; the 36-bit total is its low bits).
#define PLAYBACK_OGG_SI_PACKED_OFF 10u
#define PLAYBACK_OGG_SI_TOTAL_MASK 0xFFFFFFFFFULL

// Parsed Ogg FLAC headers: the FLAC logical stream's serial, its metadata
// blocks (STREAMINFO + the first VORBIS_COMMENT), and where audio starts.
typedef struct {
    uint32_t serial;
    uint64_t audio_offset;         // file offset of the first audio page
    bool have_si;
    uint8_t streaminfo[34];
    bool has_vorbis_comment;
    uint8_t *vorbis_comment;        // heap copy (<= PLAYBACK_OGG_MAX_COMMENT_BYTES)
    size_t vorbis_comment_len;
    playback_vorbis_rf_tags_t tags; // RF tags parsed from that comment block
    bool has_tags;
} playback_ogg_header_t;

static void gui_playback_ogg_header_cleanup(playback_ogg_header_t *h) {
    if (!h) return;
    free(h->vorbis_comment);
    memset(h, 0, sizeof(*h));
}

// Parse the RF tag triple from a VORBIS_COMMENT block payload (little-endian
// lengths: vendor, count, entries). The same key matching as
// gui_playback_read_vorbis_rf_tags, from the raw bytes the Ogg header carries.
static bool gui_playback_parse_vorbis_rf_tags_payload(const uint8_t *p, size_t len,
                                                       playback_vorbis_rf_tags_t *out) {
    memset(out, 0, sizeof(*out));
    if (!p || !out || len < 8) return false;
    uint32_t vendor_len = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    size_t pos = 4;
    if ((uint64_t)vendor_len > len || pos + (uint64_t)vendor_len + 4 > len) return false;
    pos += vendor_len;
    uint32_t count = (uint32_t)p[pos] | ((uint32_t)p[pos + 1] << 8) |
                     ((uint32_t)p[pos + 2] << 16) | ((uint32_t)p[pos + 3] << 24);
    pos += 4;
    for (uint32_t i = 0; i < count && pos + 4 <= len; i++) {
        uint32_t clen = (uint32_t)p[pos] | ((uint32_t)p[pos + 1] << 8) |
                        ((uint32_t)p[pos + 2] << 16) | ((uint32_t)p[pos + 3] << 24);
        pos += 4;
        if (clen > len - pos) return false;  // malformed: keep what was parsed
        const uint8_t *entry = p + pos;
        uint32_t split = 0;
        while (split < clen && entry[split] != '=') split++;
        if (split > 0 && split < clen) {
            const uint8_t *key = entry;
            size_t key_len = split;
            const uint8_t *value = entry + split + 1;
            size_t value_len = (size_t)clen - (size_t)split - 1u;
            if (!out->has_rf_total_samples &&
                gui_playback_eq_ascii_ci_bytes(key, key_len, "RF_TOTAL_SAMPLES")) {
                uint64_t parsed = 0;
                if (gui_playback_parse_u64_bytes(value, value_len, &parsed) && parsed > 0) {
                    out->has_rf_total_samples = true;
                    out->rf_total_samples = parsed;
                }
            } else if (!out->has_rf_sample_rate &&
                       gui_playback_eq_ascii_ci_bytes(key, key_len, "RF_SAMPLE_RATE")) {
                uint64_t parsed = 0;
                if (gui_playback_parse_u64_bytes(value, value_len, &parsed) && parsed > 0) {
                    out->has_rf_sample_rate = true;
                    out->rf_sample_rate = parsed;
                }
            } else if (!out->has_duration_seconds &&
                       gui_playback_eq_ascii_ci_bytes(key, key_len, "DURATION_SECONDS")) {
                double parsed = 0.0;
                if (gui_playback_parse_f64_bytes(value, value_len, &parsed) && parsed > 0.0) {
                    out->has_duration_seconds = true;
                    out->duration_seconds = parsed;
                }
            }
        }
        pos += clen;
    }
    return out->has_rf_total_samples || out->has_rf_sample_rate || out->has_duration_seconds;
}

// Collect one metadata block from the mapping header / header packets.
// Only STREAMINFO and VORBIS_COMMENT are kept: a SEEKTABLE's byte offsets
// reference the native FLAC stream domain and would actively mis-seek the
// remux; padding is useless. Returns false only on structural errors.
static bool gui_playback_ogg_collect_block(playback_ogg_header_t *h, uint8_t type,
                                            const uint8_t *payload, size_t len,
                                            char *err, size_t err_len) {
    if (type == 0) {
        if (len != 34) {
            snprintf(err, err_len, "Ogg FLAC: STREAMINFO block is not 34 bytes");
            return false;
        }
        memcpy(h->streaminfo, payload, 34);
        h->have_si = true;
        return true;
    }
    if (type == 4) {
        if (h->has_vorbis_comment) return true;  // the first comment block wins
        if (len > PLAYBACK_OGG_MAX_COMMENT_BYTES) {
            fprintf(stderr,
                    "[PLAYBACK] Ogg FLAC: VORBIS_COMMENT larger than %u bytes; not carried into the remux\n",
                    PLAYBACK_OGG_MAX_COMMENT_BYTES);
            h->has_tags = gui_playback_parse_vorbis_rf_tags_payload(payload, len, &h->tags);
            return true;
        }
        free(h->vorbis_comment);
        h->vorbis_comment = (uint8_t *)malloc(len);
        if (!h->vorbis_comment) {
            snprintf(err, err_len, "out of memory reading Ogg FLAC metadata");
            return false;
        }
        memcpy(h->vorbis_comment, payload, len);
        h->vorbis_comment_len = len;
        h->has_vorbis_comment = true;
        h->has_tags = gui_playback_parse_vorbis_rf_tags_payload(payload, len, &h->tags);
        return true;
    }
    return true;
}

// Parse the Ogg FLAC mapping header: pages from offset 0 through the last
// metadata-block flag. Mirrors the FLAC-Chop demuxer's layout rules (BOS
// first page, 0x7F "FLAC" mapping packet, one metadata block per further
// header packet, foreign logical streams skipped by serial).
static bool gui_playback_ogg_read_header(const char *filepath, playback_ogg_header_t *h,
                                         char *err, size_t err_len) {
    memset(h, 0, sizeof(*h));
    if (err && err_len) err[0] = '\0';
    FILE *file = file_open_read_utf8(filepath);
    if (!file) {
        snprintf(err, err_len, "open failed: %s", filepath);
        return false;
    }
    uint64_t file_size = 0;
    playback_ogg_page_t pg = {.file = file};
    uint8_t *carry = NULL;
    bool ok = false;

    do {
        if (PLAYBACK_FSEEK(file, 0, SEEK_END) != 0 ||
            !gui_playback_file_tell(file, &file_size) ||
            !gui_playback_file_seek_abs(file, 0)) {
            snprintf(err, err_len, "stat failed: %s", filepath);
            break;
        }
        pg.file_size = file_size;
        pg.buf = (uint8_t *)malloc(PLAYBACK_OGG_MAX_PAGE_BYTES);
        carry = (uint8_t *)malloc(PLAYBACK_OGG_MAX_PACKET_BYTES);  // header packets, but sized for any packet
        if (!pg.buf || !carry) {
            snprintf(err, err_len, "out of memory reading the Ogg FLAC header");
            break;
        }

        bool have_serial = false;
        bool done = false;
        uint32_t packets_seen = 0;
        size_t carry_len = 0;
        for (uint32_t page_count = 0;
             page_count < PLAYBACK_OGG_HEADER_PAGE_LIMIT && !done;
             page_count++) {
            playback_ogg_page_status_t st = gui_playback_ogg_read_page(&pg);
            if (st == PLAYBACK_OGG_PAGE_EOF) {
                snprintf(err, err_len, "Ogg FLAC header: unexpected end of file");
                goto finish;
            }
            if (st == PLAYBACK_OGG_PAGE_TRUNCATED) {
                snprintf(err, err_len, "Ogg FLAC header: file ends inside an Ogg page");
                goto finish;
            }
            if (st == PLAYBACK_OGG_PAGE_BAD) {
                snprintf(err, err_len,
                         "Ogg FLAC header: damaged page at offset %llu (no capture pattern / bad version / CRC mismatch)",
                         (unsigned long long)pg.offset);
                goto finish;
            }
            if (!have_serial) {
                if (!(pg.header_type & 0x02)) {
                    snprintf(err, err_len,
                             "not an Ogg FLAC stream: the first Ogg page is not a BOS page");
                    goto finish;
                }
                h->serial = pg.serial;
                have_serial = true;
            } else if (pg.serial != h->serial) {
                continue;  // a multiplexed foreign logical stream: skip its pages
            }

            // Split the page payload into packets using the lacing values: a
            // value < 255 completes a packet. A page that does not continue an
            // unfinished packet means the stream was damaged - drop the partial.
            if (!(pg.header_type & 0x01) && carry_len != 0) carry_len = 0;
            size_t pos = 0;
            for (uint32_t s = 0; s < pg.nseg; s++) {
                size_t seg = pg.segments[s];
                if (carry_len + seg > PLAYBACK_OGG_MAX_PACKET_BYTES) {
                    snprintf(err, err_len, "Ogg FLAC: header packet too large");
                    goto finish;
                }
                memcpy(carry + carry_len, pg.payload + pos, seg);
                carry_len += seg;
                pos += seg;
                if (pg.segments[s] == 255) continue;  // packet continues on the next page

                if (done) {
                    snprintf(err, err_len,
                             "Ogg FLAC audio data shares a page with the header packets (unsupported layout)");
                    goto finish;
                }
                if (packets_seen == 0) {
                    // Mapping header: 0x7F "FLAC" major minor nheaders(BE16)
                    // "fLaC", then the first metadata block (STREAMINFO).
                    if (carry_len < 13 + 4 + 34 || carry[0] != 0x7F ||
                        memcmp(carry + 1, "FLAC", 4) != 0 || memcmp(carry + 9, "fLaC", 4) != 0) {
                        snprintf(err, err_len, "not an Ogg FLAC stream (bad mapping header)");
                        goto finish;
                    }
                    size_t p = 13;
                    bool first_block = true;
                    while (p + 4 <= carry_len) {
                        uint8_t type = carry[p] & 0x7F;
                        bool last = (carry[p] & 0x80) != 0;
                        size_t len = ((size_t)carry[p + 1] << 16) | ((size_t)carry[p + 2] << 8) |
                                     (size_t)carry[p + 3];
                        if (p + 4 + len > carry_len) {
                            snprintf(err, err_len,
                                     "Ogg FLAC mapping header: metadata block overruns the packet");
                            goto finish;
                        }
                        if (first_block && type != 0) {
                            snprintf(err, err_len,
                                     "Ogg FLAC: first metadata block is not a STREAMINFO");
                            goto finish;
                        }
                        first_block = false;
                        if (!gui_playback_ogg_collect_block(h, type, carry + p + 4, len, err, err_len)) {
                            goto finish;
                        }
                        p += 4 + len;
                        if (last) done = true;
                        if (p >= carry_len || last) break;
                    }
                } else {
                    // Subsequent header packets: one metadata block each.
                    if (carry_len < 4) {
                        snprintf(err, err_len, "Ogg FLAC: truncated metadata packet");
                        goto finish;
                    }
                    uint8_t type = carry[0] & 0x7F;
                    bool last = (carry[0] & 0x80) != 0;
                    size_t len = ((size_t)carry[1] << 16) | ((size_t)carry[2] << 8) | (size_t)carry[3];
                    if (4 + len != carry_len) {
                        snprintf(err, err_len,
                                 "Ogg FLAC: metadata packet length mismatch (header says %llu, packet holds %llu)",
                                 (unsigned long long)len, (unsigned long long)(carry_len - 4));
                        goto finish;
                    }
                    if (!gui_playback_ogg_collect_block(h, type, carry + 4, len, err, err_len)) {
                        goto finish;
                    }
                    if (last) done = true;
                }
                packets_seen++;
                carry_len = 0;
            }
        }
        if (!done) {
            snprintf(err, err_len,
                     "Ogg FLAC header is incomplete (no last-metadata-block flag found)");
            break;
        }
        if (carry_len != 0) {
            snprintf(err, err_len,
                     "Ogg FLAC audio data shares a page with the header packets (unsupported layout)");
            break;
        }
        h->audio_offset = pg.offset + pg.page_len;
        ok = true;
    } while (0);

finish:
    free(carry);
    free(pg.buf);
    fclose(file);
    if (!ok) {
        gui_playback_ogg_header_cleanup(h);
    }
    return ok;
}

typedef enum {
    PLAYBACK_OGG_BUF_PAGE_VALID,
    PLAYBACK_OGG_BUF_PAGE_INVALID,
    PLAYBACK_OGG_BUF_PAGE_INCOMPLETE,  // structurally sound; continues past the buffered range
} playback_ogg_buf_page_status_t;

// Validate one candidate page fully inside a byte buffer (used by the
// streaming tail scan; the page bytes need not be page-aligned in the file).
static playback_ogg_buf_page_status_t gui_playback_ogg_parse_page_in_buffer(
    const uint8_t *p, size_t avail, size_t *out_page_len, uint64_t *out_granule,
    uint32_t *out_serial) {
    if (avail < PLAYBACK_OGG_PAGE_HEADER_BYTES) return PLAYBACK_OGG_BUF_PAGE_INCOMPLETE;
    if (memcmp(p, "OggS", 4) != 0 || p[4] != 0) return PLAYBACK_OGG_BUF_PAGE_INVALID;
    uint32_t nseg = p[26];
    size_t seg_end = PLAYBACK_OGG_PAGE_HEADER_BYTES + (size_t)nseg;
    if (seg_end > avail) return PLAYBACK_OGG_BUF_PAGE_INCOMPLETE;
    uint64_t payload_len = 0;
    for (uint32_t i = 0; i < nseg; i++) {
        payload_len += p[PLAYBACK_OGG_PAGE_HEADER_BYTES + i];
    }
    uint64_t total = (uint64_t)seg_end + payload_len;
    if (total > PLAYBACK_OGG_MAX_PAGE_BYTES) return PLAYBACK_OGG_BUF_PAGE_INVALID;
    if (total > avail) return PLAYBACK_OGG_BUF_PAGE_INCOMPLETE;

    // Verify the CRC over the in-buffer page with the field zeroed.
    uint32_t stored = (uint32_t)p[22] | ((uint32_t)p[23] << 8) |
                      ((uint32_t)p[24] << 16) | ((uint32_t)p[25] << 24);
    uint32_t crc = 0;
    crc = gui_playback_ogg_crc(crc, p, 22);
    static const uint8_t zeros[4] = {0};
    crc = gui_playback_ogg_crc(crc, zeros, 4);
    crc = gui_playback_ogg_crc(crc, p + 26, total - 26);
    if (crc != stored) return PLAYBACK_OGG_BUF_PAGE_INVALID;

    *out_page_len = (size_t)total;
    *out_granule = 0;
    for (int k = 7; k >= 0; k--) {
        *out_granule = (*out_granule << 8) | (uint64_t)p[6 + k];
    }
    *out_serial = (uint32_t)p[14] | ((uint32_t)p[15] << 8) |
                  ((uint32_t)p[16] << 16) | ((uint32_t)p[17] << 24);
    return PLAYBACK_OGG_BUF_PAGE_VALID;
}

// Byte-scan [start, end) for CRC-valid pages of `serial` with a granule,
// reading in bounded chunks (the FLAC-Chop windowed scan kept whole windows
// in memory; this form never holds more than a chunk + one page). Returns
// true with the LAST such page's granule (the exact sample count of the
// audio physically present - a truncated tail still yields the length of
// the complete pages before it).
static bool gui_playback_ogg_scan_window(const char *filepath, uint64_t start, uint64_t end,
                                         uint32_t serial, uint64_t *out_granule) {
    *out_granule = 0;
    if (start >= end) return false;
    FILE *file = file_open_read_utf8(filepath);
    if (!file) return false;
    size_t const cap = PLAYBACK_OGG_SCAN_CHUNK_BYTES + PLAYBACK_OGG_MAX_PAGE_BYTES;
    uint8_t *buf = (uint8_t *)malloc(cap);
    uint64_t best = 0;
    bool found = false;
    if (buf && gui_playback_file_seek_abs(file, start)) {
        uint64_t base = start;  // file offset of buf[0]
        size_t fill = 0;
        while (base + fill < end) {
            uint64_t left = end - (base + fill);
            size_t want = left < (uint64_t)(cap - fill) ? (size_t)left : (cap - fill);
            size_t got = fread(buf + fill, 1, want, file);
            if (got == 0) break;
            fill += got;

            size_t i = 0;
            while (i + PLAYBACK_OGG_PAGE_HEADER_BYTES <= fill) {
                size_t page_len = 0;
                uint64_t granule = 0;
                uint32_t page_serial = 0;
                playback_ogg_buf_page_status_t st = gui_playback_ogg_parse_page_in_buffer(
                    buf + i, fill - i, &page_len, &granule, &page_serial);
                if (st == PLAYBACK_OGG_BUF_PAGE_INCOMPLETE) break;  // keep as the carried tail
                if (st == PLAYBACK_OGG_BUF_PAGE_VALID && base + i + page_len <= end) {
                    if (page_serial == serial && granule != PLAYBACK_OGG_NO_GRANULE) {
                        best = granule;
                        found = true;
                    }
                    i += page_len;
                } else {
                    i++;
                }
            }
            if (i < fill) {
                memmove(buf, buf + i, fill - i);
                fill -= i;
            } else {
                fill = 0;
            }
            base += i;
        }
    }
    free(buf);
    fclose(file);
    if (found) *out_granule = best;
    return found;
}

// Exact total sample count: the granule of the last CRC-valid FLAC-serial
// page that carries one. Tail windows grow (the last page of a healthy
// capture is in the first window); the final fallback scans the whole audio
// span (full I/O, still bounded memory) for damaged captures.
static bool gui_playback_ogg_last_granule(const char *filepath, const playback_ogg_header_t *h,
                                         uint64_t file_size, uint64_t *out_granule) {
    *out_granule = 0;
    if (file_size <= h->audio_offset) return false;
    static const uint64_t windows[3] = {
        (uint64_t)256 << 10, (uint64_t)4 << 20, (uint64_t)64 << 20
    };
    for (int w = 0; w < 3; w++) {
        uint64_t start = file_size > windows[w] ? file_size - windows[w] : 0;
        if (start < h->audio_offset) break;
        if (gui_playback_ogg_scan_window(filepath, start, file_size, h->serial, out_granule)) {
            return true;
        }
    }
    return gui_playback_ogg_scan_window(filepath, h->audio_offset, file_size, h->serial,
                                        out_granule);
}

static bool gui_playback_stat_file_size(const char *filepath, uint64_t *out_size) {
    if (!filepath || !out_size) return false;
    FILE *file = file_open_read_utf8(filepath);
    if (!file) return false;
    bool ok = PLAYBACK_FSEEK(file, 0, SEEK_END) == 0 && gui_playback_file_tell(file, out_size);
    fclose(file);
    return ok;
}

// Remux the whole Ogg FLAC file into a standalone native FLAC at `dst`:
// "fLaC" + the source STREAMINFO (total field patched from the copied frame
// sum once known) + the VORBIS_COMMENT block, then every frame packet copied
// verbatim - Ogg packets ARE FLAC frames and a whole-file remux starts at
// frame 0, so no renumbering or CRC recompute is needed. Each packet's frame
// header is validated (sync + CRC-8) like the FLAC-Chop demuxer, and the
// block sizes sum to the exact sample count that is patched into the
// header. The remux is streaming (one page buffer + one packet buffer).
static bool gui_playback_ogg_remux(const char *src, uint64_t file_size,
                                   const playback_ogg_header_t *h, const char *dst,
                                   const atomic_bool *cancel, uint64_t *out_total_samples,
                                   char *err, size_t err_len) {
    *out_total_samples = 0;
    if (err && err_len) err[0] = '\0';
    FILE *in = file_open_read_utf8(src);
    FILE *out = NULL;
    playback_ogg_page_t pg = {.file = in};
    uint8_t *packet = NULL;
    bool ok = false;

    do {
        if (!in) {
            snprintf(err, err_len, "open failed: %s", src);
            break;
        }
        pg.file_size = file_size;
        pg.buf = (uint8_t *)malloc(PLAYBACK_OGG_MAX_PAGE_BYTES);
        packet = (uint8_t *)malloc(PLAYBACK_OGG_MAX_PACKET_BYTES);
        if (!pg.buf || !packet) {
            snprintf(err, err_len, "out of memory for the Ogg FLAC remux");
            break;
        }
        if (!gui_playback_file_seek_abs(in, h->audio_offset)) {
            snprintf(err, err_len, "seek failed: %s", src);
            break;
        }
        // "w+b": the STREAMINFO total is patched in place afterwards, which
        // needs read access (seek between the write and the read flushes).
        out = file_open_utf8(dst, "w+b");
        if (!out) {
            snprintf(err, err_len, "cannot create %s", dst);
            break;
        }

        // Native header: fLaC + STREAMINFO (+ VORBIS_COMMENT). The total
        // field is zeroed now and patched from the frame sum at the end.
        uint8_t si[34];
        memcpy(si, h->streaminfo, sizeof(si));
        uint64_t packed = 0;
        for (int k = 0; k < 8; k++) {
            packed = (packed << 8) | si[PLAYBACK_OGG_SI_PACKED_OFF + k];
        }
        packed &= ~PLAYBACK_OGG_SI_TOTAL_MASK;  // total = 0 (unknown) for now
        for (int k = 0; k < 8; k++) {
            si[PLAYBACK_OGG_SI_PACKED_OFF + k] = (uint8_t)(packed >> (56 - 8 * k));
        }
        bool last_block = !h->has_vorbis_comment;
        uint8_t block_hdr[4] = {(uint8_t)(last_block ? 0x80u : 0x00u), 0, 0, 34};
        if (fwrite("fLaC", 1, 4, out) != 4 || fwrite(block_hdr, 1, 4, out) != 4 ||
            fwrite(si, 1, sizeof(si), out) != sizeof(si)) {
            snprintf(err, err_len, "write failed: %s", dst);
            break;
        }
        if (h->has_vorbis_comment) {
            uint8_t vc_hdr[4] = {0x84, (uint8_t)(h->vorbis_comment_len >> 16),
                                  (uint8_t)(h->vorbis_comment_len >> 8),
                                  (uint8_t)h->vorbis_comment_len};
            if (fwrite(vc_hdr, 1, 4, out) != 4 ||
                fwrite(h->vorbis_comment, 1, h->vorbis_comment_len, out) != h->vorbis_comment_len) {
                snprintf(err, err_len, "write failed: %s", dst);
                break;
            }
        }

        // Frames: copy packets verbatim, validating each frame header.
        uint64_t sum = 0;
        uint64_t frames = 0;
        size_t carry_len = 0;
        while (true) {
            if (cancel && atomic_load(cancel)) {
                snprintf(err, err_len, "cancelled");
                goto remux_finish;
            }
            playback_ogg_page_status_t st = gui_playback_ogg_read_page(&pg);
            if (st == PLAYBACK_OGG_PAGE_EOF) break;
            if (st == PLAYBACK_OGG_PAGE_TRUNCATED || st == PLAYBACK_OGG_PAGE_BAD) {
                // Stop at the damage: the pages before it are intact and form
                // a complete FLAC prefix; the total reflects exactly what the
                // temp holds (the honest playable length).
                fprintf(stderr,
                        "[PLAYBACK] Ogg FLAC remux stopped at %s page at offset %llu; "
                        "keeping the intact prefix\n",
                        st == PLAYBACK_OGG_PAGE_TRUNCATED ? "a truncated" : "a damaged",
                        (unsigned long long)pg.offset);
                break;
            }
            if (pg.serial != h->serial) continue;  // foreign logical stream
            if (!(pg.header_type & 0x01) && carry_len != 0) carry_len = 0;
            size_t pos = 0;
            for (uint32_t s = 0; s < pg.nseg; s++) {
                size_t seg = pg.segments[s];
                if (carry_len + seg > PLAYBACK_OGG_MAX_PACKET_BYTES) {
                    snprintf(err, err_len, "Ogg FLAC: frame packet too large");
                    goto remux_finish;
                }
                memcpy(packet + carry_len, pg.payload + pos, seg);
                carry_len += seg;
                pos += seg;
                if (pg.segments[s] == 255) continue;
                // Ogg permits nil packets, including an empty EOS terminator.
                // A zero lace also completes nonempty packets of size 255*n;
                // only the accumulated packet length distinguishes the two.
                if (carry_len == 0) continue;

                uint16_t block_size = 0;
                size_t header_len = 0;
                uint64_t number = 0;
                bool variable = false;
                if (!gui_playback_parse_frame_header(packet, carry_len, &block_size,
                                                     &header_len, &number, &variable)) {
                    snprintf(err, err_len,
                             "Ogg packet at offset %llu is not a valid FLAC frame (bad sync / header CRC-8)",
                             (unsigned long long)pg.offset);
                    goto remux_finish;
                }
                if (frames == 0 && number != 0) {
                    // Whole-file remux assumes stream-position frame numbers;
                    // a mid-stream starting file still plays sequentially.
                    fprintf(stderr,
                            "[PLAYBACK] Ogg FLAC: first frame number is %llu (not 0); "
                            "seeking may be offset on this capture\n",
                            (unsigned long long)number);
                }
                if (fwrite(packet, 1, carry_len, out) != carry_len) {
                    snprintf(err, err_len, "write failed: %s", dst);
                    goto remux_finish;
                }
                sum += block_size;
                frames++;
                carry_len = 0;
            }
        }
        if (frames == 0) {
            snprintf(err, err_len, "Ogg FLAC stream holds no audio frames");
            break;
        }
        if (fflush(out) != 0) {
            snprintf(err, err_len, "write failed: %s", dst);
            break;
        }
        // Patch the STREAMINFO total (36-bit field; 0 = unknown when the sum
        // cannot fit - the file info keeps the exact 64-bit sum).
        uint64_t field = sum < PLAYBACK_IO_SI_TOTAL_MOD ? sum : 0;
        uint8_t word[8];
        if (!gui_playback_file_seek_abs(out, PLAYBACK_IO_SI_TOTAL_OFF) ||
            fread(word, 1, 8, out) != 8) {
            snprintf(err, err_len, "cannot patch the remux STREAMINFO total");
            break;
        }
        packed = 0;
        for (int k = 0; k < 8; k++) {
            packed = (packed << 8) | word[k];
        }
        packed = (packed & ~PLAYBACK_OGG_SI_TOTAL_MASK) | (field & PLAYBACK_OGG_SI_TOTAL_MASK);
        for (int k = 0; k < 8; k++) {
            word[k] = (uint8_t)(packed >> (56 - 8 * k));
        }
        if (!gui_playback_file_seek_abs(out, PLAYBACK_IO_SI_TOTAL_OFF) ||
            fwrite(word, 1, 8, out) != 8 || fflush(out) != 0) {
            snprintf(err, err_len, "cannot patch the remux STREAMINFO total");
            break;
        }
        *out_total_samples = sum;
        ok = true;
    } while (0);

remux_finish:
    if (out) fclose(out);
    free(packet);
    free(pg.buf);
    if (in) fclose(in);
    return ok;
}

static const char *gui_playback_input_format_name(playback_input_format_t fmt) {
    switch (fmt) {
        case PLAYBACK_INPUT_FLAC: return "flac";
        case PLAYBACK_INPUT_OGG_FLAC: return "ogg-flac";
        case PLAYBACK_INPUT_WAV: return "wav";
        case PLAYBACK_INPUT_U8: return "u8";
        case PLAYBACK_INPUT_S8: return "s8";
        case PLAYBACK_INPUT_U16: return "u16";
        case PLAYBACK_INPUT_S16: return "s16";
        case PLAYBACK_INPUT_LDS: return "lds";
        default: return "?";
    }
}

// Probe an Ogg FLAC file for validation (no remux, no whole-file work): the
// mapping header gives rate/bits/channels and the RF tags, and the last
// CRC-valid page's granule position gives the EXACT 64-bit sample count -
// correct even when a piped ffmpeg writer left STREAMINFO total_samples = 0
// (the real-world .ldf case). Cheap: header pages plus a bounded tail scan.
static bool gui_playback_ogg_probe(playback_file_info_t *info, const char *filepath,
                                   char *err, size_t err_len) {
    if (!info) return false;
    playback_ogg_header_t h;
    if (!gui_playback_ogg_read_header(filepath, &h, err, err_len)) {
        snprintf(info->error, sizeof(info->error), "%s", err ? err : "unreadable Ogg FLAC");
        return false;
    }
    // STREAMINFO payload: min/max block (4) + min/max frame (6) + the packed
    // 64-bit word (rate 20 bits, channels-1 3, bps-1 5, total 36) + MD5 (16).
    uint64_t packed = 0;
    for (int k = 0; k < 8; k++) {
        packed = (packed << 8) | h.streaminfo[PLAYBACK_OGG_SI_PACKED_OFF + k];
    }
    uint32_t rate = (uint32_t)(packed >> 44);
    uint32_t channels = (uint32_t)((packed >> 41) & 0x7u) + 1;
    uint32_t bits = (uint32_t)((packed >> 36) & 0x1Fu) + 1;
    uint64_t declared = packed & PLAYBACK_OGG_SI_TOTAL_MASK;

    uint64_t file_size = 0;
    uint64_t granule = 0;
    bool have_granule = gui_playback_stat_file_size(filepath, &file_size) &&
                        gui_playback_ogg_last_granule(filepath, &h, file_size, &granule);

    info->format = PLAYBACK_INPUT_OGG_FLAC;
    info->sample_rate = rate;
    info->bits_per_sample = (uint8_t)bits;
    info->header_total_samples = declared;  // the raw source STREAMINFO total
    info->total_samples = have_granule ? granule : declared;
    info->real_sample_rate_hz =
        gui_playback_resolve_real_rate_hz(filepath, rate, h.has_tags ? &h.tags : NULL);
    info->duration_seconds = info->real_sample_rate_hz > 0.0 && info->total_samples > 0
        ? (double)info->total_samples / info->real_sample_rate_hz : 0.0;
    if (channels != 1) {
        snprintf(info->error, sizeof(info->error),
                 "Ogg FLAC has %u channels (expected mono - one playback file per RF channel)",
                 channels);
        info->valid = false;
    } else {
        info->valid = true;
    }
    gui_playback_ogg_header_cleanup(&h);
    return true;  // the info carries the verdict (mono check) like the FLAC probe
}

// Build the session temp path for an Ogg-FLAC remux (per process + channel;
// a previous session's temp was unlinked on release, so no collision).
static bool gui_playback_temp_path(char *out, size_t out_len, int channel) {
#if defined(_WIN32) || defined(_WIN64)
    /* The temp path must be UTF-8 like every other path in the file pipeline
     * (the remux temp is created and removed through the UTF-8 file helpers),
     * so a non-ASCII TEMP directory has to round-trip via the wide API. */
    wchar_t wide_dir[MAX_PATH + 1];
    DWORD n = GetTempPathW(sizeof(wide_dir) / sizeof(*wide_dir), wide_dir);
    if (n == 0 || n >= sizeof(wide_dir) / sizeof(*wide_dir)) return false;
    char dir[MAX_PATH * 3 + 1];
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide_dir, -1,
                                    dir, sizeof(dir), NULL, NULL);
    if (bytes <= 0) return false;
    dir[bytes - 1] = '\0';  /* drop the converted terminator for concatenation */
    int w = snprintf(out, out_len, "%smisrc_playback_ogg_%lu_%d.flac",
                     dir, (unsigned long)GetCurrentProcessId(), channel);
#else
    const char *dir = getenv("TMPDIR");
    if (!dir || !dir[0]) dir = getenv("TMP");
    if (!dir || !dir[0]) dir = getenv("TEMP");
    if (!dir || !dir[0]) dir = "/tmp";
    int w = snprintf(out, out_len, "%s/misrc_playback_ogg_%d_%d.flac",
                     dir, (int)getpid(), channel);
#endif
    return w > 0 && (size_t)w < out_len;
}

static uint64_t gui_playback_clock_us(void);

// This is a bounded endpoint hint, not a frame-chain/integrity validator.
// find_total_samples seeks and may suppress recoverable decoder errors. Only
// the separate reader below may publish a verified result or persist V2 cache.
typedef struct {
    FILE *file;
    uint64_t file_size, tail_start, metadata_bytes_read, tail_bytes_read, deadline_us;
    const atomic_bool *cancel;
    bool tail, failed, metadata_error;
} playback_tail_io_t;

static bool gui_playback_tail_allowed(playback_tail_io_t *io) {
    if (io->failed || (io->cancel && atomic_load(io->cancel)) ||
        gui_playback_clock_us() >= io->deadline_us) {
        io->failed = true;
        return false;
    }
    return true;
}

static FLAC__StreamDecoderReadStatus gui_playback_tail_read_cb(
    const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes, void *userdata) {
    (void)decoder;
    playback_tail_io_t *io = userdata;
    uint64_t position = 0;
    if (!bytes || !*bytes || !gui_playback_tail_allowed(io) ||
        !gui_playback_file_tell(io->file, &position) || position > io->file_size ||
        (io->tail && position < io->tail_start)) goto abort_tail;
    if (position == io->file_size) {
        *bytes = 0; return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
    }
    uint64_t used = io->tail ? io->tail_bytes_read : io->metadata_bytes_read;
    uint64_t limit = io->tail ? PLAYBACK_TAIL_MAX_BYTES : PLAYBACK_TAIL_METADATA_BYTES;
    if (used >= limit) goto abort_tail;
    if (*bytes > PLAYBACK_TAIL_READ_BYTES) *bytes = PLAYBACK_TAIL_READ_BYTES;
    if (*bytes > limit - used) *bytes = (size_t)(limit - used);
    if (*bytes > io->file_size - position) *bytes = (size_t)(io->file_size - position);
    size_t n = fread(buffer, 1, *bytes, io->file);
    if (io->tail) io->tail_bytes_read += n; else io->metadata_bytes_read += n;
    if (ferror(io->file) || !n || !gui_playback_tail_allowed(io)) goto abort_tail;
    *bytes = n;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
abort_tail:
    io->failed = true;
    if (bytes) *bytes = 0;
    return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
}

static FLAC__StreamDecoderSeekStatus gui_playback_tail_seek_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 position, void *userdata) {
    (void)decoder;
    playback_tail_io_t *io = userdata;
    if (!gui_playback_tail_allowed(io) || position > io->file_size ||
        (io->tail && position < io->tail_start) ||
        (!io->tail && position > PLAYBACK_TAIL_METADATA_BYTES) ||
        !gui_playback_file_seek_abs(io->file, position) || !gui_playback_tail_allowed(io)) {
        io->failed = true; return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    }
    return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

static FLAC__StreamDecoderTellStatus gui_playback_tail_tell_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 *position, void *userdata) {
    (void)decoder;
    playback_tail_io_t *io = userdata;
    return gui_playback_tail_allowed(io) && gui_playback_file_tell(io->file, position)
        ? FLAC__STREAM_DECODER_TELL_STATUS_OK : FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
}

static FLAC__StreamDecoderLengthStatus gui_playback_tail_length_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 *size, void *userdata) {
    (void)decoder;
    playback_tail_io_t *io = userdata;
    *size = io->file_size;
    return gui_playback_tail_allowed(io) ? FLAC__STREAM_DECODER_LENGTH_STATUS_OK
        : FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
}

static FLAC__bool gui_playback_tail_eof_cb(const FLAC__StreamDecoder *decoder, void *userdata) {
    (void)decoder;
    playback_tail_io_t *io = userdata;
    uint64_t position = 0;
    return !gui_playback_tail_allowed(io) ||
        !gui_playback_file_tell(io->file, &position) || position >= io->file_size;
}

static FLAC__StreamDecoderWriteStatus gui_playback_tail_write_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const samples[], void *userdata) {
    (void)decoder; (void)frame; (void)samples;
    return gui_playback_tail_allowed(userdata) ? FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE
        : FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
}

static void gui_playback_tail_error_cb(const FLAC__StreamDecoder *decoder,
    FLAC__StreamDecoderErrorStatus error, void *userdata) {
    (void)decoder; (void)error;
    playback_tail_io_t *io = userdata;
    if (!io->tail) io->metadata_error = true;
}

static bool gui_playback_tail_samples(const char *filepath, FILE *held_source,
    const gui_playback_length_cache_key_t *loaded_key, const atomic_bool *cancel,
    uint64_t *out_samples) {
    if (!out_samples) return false;
    *out_samples = 0;
    // Optional length discovery never turns unavailable fingerprints into a
    // playback failure, and never binds a path result to a different open FILE.
    if (!filepath || !held_source || !loaded_key || (cancel && atomic_load(cancel))) return false;
    playback_tail_io_t io = {.cancel = cancel,
        .deadline_us = gui_playback_clock_us() + PLAYBACK_TAIL_BUDGET_US};
    gui_playback_length_cache_key_t before, after;
    FLAC__StreamDecoder *decoder = NULL;
    bool initialized = false, ok = false;
    if (!gui_playback_length_cache_snapshot(filepath, &before) ||
        !gui_playback_length_cache_keys_equal(&before, loaded_key) ||
        !gui_playback_length_cache_matches_open_file(held_source, loaded_key)) return false;
    io.file_size = loaded_key->file_size;
    io.tail_start = io.file_size > PLAYBACK_TAIL_MAX_BYTES
        ? io.file_size - PLAYBACK_TAIL_MAX_BYTES : 0;
    io.file = file_open_read_utf8(filepath);
    if (!io.file) return false;
    if (!gui_playback_length_cache_matches_open_file(io.file, loaded_key) ||
        !gui_playback_tail_allowed(&io)) goto done_tail;
    // Avoid unobserved stdio read-ahead outside the declared windows/budgets.
    if (setvbuf(io.file, NULL, _IONBF, 0) != 0) goto done_tail;
    decoder = FLAC__stream_decoder_new();
    if (!decoder) goto done_tail;
    FLAC__stream_decoder_set_md5_checking(decoder, false);
    if (FLAC__stream_decoder_init_stream(decoder, gui_playback_tail_read_cb,
        gui_playback_tail_seek_cb, gui_playback_tail_tell_cb, gui_playback_tail_length_cb,
        gui_playback_tail_eof_cb, gui_playback_tail_write_cb, NULL,
        gui_playback_tail_error_cb, &io) != FLAC__STREAM_DECODER_INIT_STATUS_OK) goto done_tail;
    initialized = true;
    if (!FLAC__stream_decoder_process_until_end_of_metadata(decoder) ||
        io.metadata_error || !gui_playback_tail_allowed(&io)) goto done_tail;
    io.tail = true;
    uint64_t samples = FLAC__stream_decoder_find_total_samples(decoder);
    if (!samples || !gui_playback_tail_allowed(&io) ||
        FLAC__stream_decoder_get_state(decoder) != FLAC__STREAM_DECODER_END_OF_STREAM ||
        !gui_playback_length_cache_matches_open_file(io.file, loaded_key) ||
        !gui_playback_length_cache_matches_open_file(held_source, loaded_key) ||
        !gui_playback_length_cache_snapshot(filepath, &after) ||
        !gui_playback_length_cache_keys_equal(&before, &after) ||
        !gui_playback_tail_allowed(&io)) goto done_tail;
    *out_samples = samples;
    ok = true;
done_tail:
    if (initialized) FLAC__stream_decoder_finish(decoder);
    if (decoder) FLAC__stream_decoder_delete(decoder);
    fclose(io.file);
    return ok;
}

typedef struct {
    buffer_manager_t *scan_buffers;
    const atomic_int *state;
    uint64_t bytes_per_second[3]; // RF, record A, record B; immutable source rates
    uint64_t last_written;
    uint64_t last_progress_us;
    uint64_t last_drops;
    uint64_t drop_until_us;
    bool initialized;
} playback_scan_pressure_t;

typedef struct {
    atomic_uint_fast64_t *bytes_scanned;
    atomic_bool *waiting;
    playback_scan_pressure_t *pressure;
    const gui_playback_length_cache_key_t *expected_key;
    FILE *held_source_file;
} playback_scan_observer_t;

// Read monotonically advancing atomic counters in consumer-before-producer
// order. No ringbuffer size/initialized flag or ordinary app state is accessed:
// record buffers may be lazily allocated while this reader is running.
static bool gui_playback_scan_has_pressure(playback_scan_pressure_t *pressure, uint64_t now) {
    if (!pressure || !pressure->scan_buffers) return false;
    static const buffer_id_t ids[3] = {BUF_CAPTURE_RF, BUF_RECORD_A, BUF_RECORD_B};
    uint64_t backlog[3], written = 0, drops = 0;
    for (int n = 0; n < 3; ++n) {
        const buffer_stats_t *stats = &pressure->scan_buffers->stats[ids[n]];
        uint64_t read = atomic_load(&stats->bytes_read);
        uint64_t output = atomic_load(&stats->bytes_written);
        backlog[n] = output > read ? output - read : 0;
        drops += atomic_load(&stats->write_drops);
        if (n == 0) written = output;
    }
    if (!pressure->initialized) {
        pressure->initialized = true;
        pressure->last_written = written;
        pressure->last_progress_us = now;
        pressure->last_drops = drops;
    }
    if (drops != pressure->last_drops) {
        pressure->last_drops = drops;
        pressure->drop_until_us = now + 250000u;
    }
    int state = pressure->state ? atomic_load(pressure->state) : PLAYBACK_STATE_STOPPED;
    if (written != pressure->last_written || state != PLAYBACK_STATE_PLAYING) {
        pressure->last_written = written;
        pressure->last_progress_us = now;
    }
    for (int n = 0; n < 3; ++n) {
        uint64_t rate = pressure->bytes_per_second[n];
        // Prefer the active readers before RF has 200 ms, or a recorder has
        // 500 ms, waiting. The thresholds use source Hz, not container Hz.
        if (rate && backlog[n] >= rate / (n == 0 ? 5u : 2u)) return true;
    }
    uint64_t raw_rate = pressure->bytes_per_second[0];
    bool starved = state == PLAYBACK_STATE_PLAYING && raw_rate &&
                   backlog[0] < raw_rate / 20u &&
                   now - pressure->last_progress_us >= 250000u;
    return starved || now < pressure->drop_until_us;
}

static bool gui_playback_scan_wait(const atomic_bool *cancel, unsigned milliseconds,
                                   atomic_bool *waiting) {
    if (waiting) atomic_store(waiting, true);
    uint64_t deadline = gui_playback_clock_us() + (uint64_t)milliseconds * 1000u;
    bool ok = true;
    do {
        if (cancel && atomic_load(cancel)) { ok = false; break; }
        thrd_sleep_ms(10); // Cancellation is checked between bounded sleeps.
    } while (gui_playback_clock_us() < deadline);
    if (waiting) atomic_store(waiting, false);
    return ok && !(cancel && atomic_load(cancel));
}

// libFLAC establishes actual frame boundaries without PCM reconstruction.
// The input remains a single 8 MiB sequential cache owned by this scanner.
typedef struct {
    FILE *file;
    uint8_t *window;
    size_t window_size;
    size_t window_position;
    uint64_t window_offset;
    uint64_t file_size;
    uint64_t file_read_offset;
    uint64_t delivered_offset;
    uint64_t audio_offset;
    uint64_t since_yield;
    const atomic_bool *cancel;
    playback_scan_observer_t *observer;
    bool background;
    bool failed;
} playback_scan_io_t;

static FLAC__StreamDecoderReadStatus gui_playback_scan_read_cb(
    const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes, void *userdata) {
    (void)decoder;
    playback_scan_io_t *io = userdata;
    if (!bytes || *bytes == 0 || io->failed || (io->cancel && atomic_load(io->cancel))) {
        if (bytes) *bytes = 0;
        io->failed = true;
        return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    }
    if (io->window_position == io->window_size) {
        if (io->file_read_offset >= io->file_size) {
            *bytes = 0;
            return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
        }
        io->window_offset = io->file_read_offset;
        size_t n = fread(io->window, 1, PLAYBACK_FRAME_SCAN_CHUNK_BYTES, io->file);
        if (ferror(io->file) || n == 0 || n > io->file_size - io->file_read_offset) {
            io->failed = true; *bytes = 0;
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        }
        io->window_size = n;
        io->window_position = 0;
        uint64_t previous_audio = io->file_read_offset > io->audio_offset
            ? io->file_read_offset - io->audio_offset : 0;
        io->file_read_offset += n;
        uint64_t audio = io->file_read_offset > io->audio_offset
            ? io->file_read_offset - io->audio_offset : 0;
        if (io->observer && io->observer->bytes_scanned)
            atomic_store(io->observer->bytes_scanned, audio);
        if (io->background) {
            if (io->observer && gui_playback_scan_has_pressure(io->observer->pressure, gui_playback_clock_us()) &&
                !gui_playback_scan_wait(io->cancel, 50u, io->observer->waiting)) {
                io->failed = true; *bytes = 0;
                return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
            }
            io->since_yield += audio - previous_audio;
            if (io->since_yield >= PLAYBACK_FRAME_SCAN_YIELD_BYTES) {
                io->since_yield %= PLAYBACK_FRAME_SCAN_YIELD_BYTES;
                if (!gui_playback_scan_wait(io->cancel, 10u, NULL)) {
                    io->failed = true; *bytes = 0;
                    return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
                }
            }
        }
    }
    if (io->cancel && atomic_load(io->cancel)) {
        io->failed = true; *bytes = 0;
        return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    }
    size_t available = io->window_size - io->window_position;
    if (*bytes > available) *bytes = available;
    memcpy(buffer, io->window + io->window_position, *bytes);
    io->window_position += *bytes;
    io->delivered_offset += *bytes;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

static FLAC__StreamDecoderTellStatus gui_playback_scan_tell_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 *offset, void *userdata) {
    (void)decoder;
    // Report bytes supplied to libFLAC, not physical 8 MiB read-ahead. libFLAC
    // subtracts its own bitreader's remaining input for get_decode_position().
    *offset = ((playback_scan_io_t *)userdata)->delivered_offset;
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

static FLAC__StreamDecoderLengthStatus gui_playback_scan_length_cb(
    const FLAC__StreamDecoder *decoder, FLAC__uint64 *length, void *userdata) {
    (void)decoder;
    *length = ((playback_scan_io_t *)userdata)->file_size;
    return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool gui_playback_scan_eof_cb(const FLAC__StreamDecoder *decoder, void *userdata) {
    (void)decoder;
    playback_scan_io_t *io = userdata;
    return io->delivered_offset >= io->file_size;
}

static FLAC__StreamDecoderWriteStatus gui_playback_scan_write_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const samples[], void *userdata) {
    (void)decoder; (void)frame; (void)samples;
    // skip_single_frame must not reconstruct/output PCM. Never quietly turn
    // this background boundary reader into another playback decoder.
    ((playback_scan_io_t *)userdata)->failed = true;
    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
}

static void gui_playback_scan_error_cb(const FLAC__StreamDecoder *decoder,
    FLAC__StreamDecoderErrorStatus error, void *userdata) {
    (void)decoder; (void)error;
    // Even a recoverable lost-sync/CRC error makes this full-length result
    // unavailable. libFLAC resynchronization cannot validate a partial count.
    ((playback_scan_io_t *)userdata)->failed = true;
}

static bool gui_playback_scan_header(playback_scan_io_t *io, uint64_t position,
                                      uint8_t header[PLAYBACK_MAX_HEADER_LEN], size_t *size) {
    if (position >= io->file_size) return false;
    *size = io->file_size - position < PLAYBACK_MAX_HEADER_LEN
        ? (size_t)(io->file_size - position) : PLAYBACK_MAX_HEADER_LEN;
    if (position >= io->window_offset && position - io->window_offset <= io->window_size &&
        *size <= io->window_size - (size_t)(position - io->window_offset)) {
        memcpy(header, io->window + (size_t)(position - io->window_offset), *size);
        return true;
    }
    // Rare header crossing an 8 MiB cache boundary, or decoder read-ahead.
    // Preserve the FILE's physical cache-refill offset; do not move its codec
    // cursor or replace the cache being consumed by libFLAC.
    uint64_t restore = 0;
    if (!gui_playback_file_tell(io->file, &restore) || !gui_playback_file_seek_abs(io->file, position)) return false;
    bool ok = fread(header, 1, *size, io->file) == *size && !ferror(io->file);
    if (!gui_playback_file_seek_abs(io->file, restore)) ok = false;
    return ok;
}

static bool gui_playback_scan_samples(const char *filepath, uint64_t audio_offset,
                                      uint32_t min_frame_size, uint32_t max_frame_size,
                                      uint64_t *out_samples, const atomic_bool *cancel,
                                      bool background, playback_scan_observer_t *observer) {
    (void)min_frame_size; (void)max_frame_size; // Unknown frame-size metadata is legal.
    if (!filepath || !out_samples) return false;
    *out_samples = 0;
    if (cancel && atomic_load(cancel)) return false;
    FILE *file = file_open_read_utf8(filepath);
    if (!file) return false;
    FLAC__StreamDecoder *decoder = NULL;
    bool initialized = false;
    bool ok = false;
    playback_scan_io_t io = {.file = file, .audio_offset = audio_offset, .cancel = cancel,
                             .observer = observer, .background = background};
    if (observer && observer->expected_key &&
        (!gui_playback_length_cache_matches_open_file(file, observer->expected_key) ||
         (observer->held_source_file &&
          !gui_playback_length_cache_matches_open_file(observer->held_source_file, observer->expected_key)))) goto done_scan;
    if (PLAYBACK_FSEEK(file, 0, SEEK_END) != 0 || !gui_playback_file_tell(file, &io.file_size) ||
        io.file_size <= audio_offset || !gui_playback_file_seek_abs(file, 0)) goto done_scan;
    io.window = (uint8_t *)malloc(PLAYBACK_FRAME_SCAN_CHUNK_BYTES + 64u);
    if (!io.window) goto done_scan;
    decoder = FLAC__stream_decoder_new();
    if (!decoder) goto done_scan;
    FLAC__stream_decoder_set_md5_checking(decoder, false);
    if (FLAC__stream_decoder_init_stream(decoder, gui_playback_scan_read_cb, NULL,
        gui_playback_scan_tell_cb, gui_playback_scan_length_cb, gui_playback_scan_eof_cb,
        gui_playback_scan_write_cb, NULL, gui_playback_scan_error_cb, &io) !=
        FLAC__STREAM_DECODER_INIT_STATUS_OK) goto done_scan;
    initialized = true;
    if (!FLAC__stream_decoder_process_until_end_of_metadata(decoder) || io.failed) goto done_scan;
    FLAC__uint64 position = 0;
    if (!FLAC__stream_decoder_get_decode_position(decoder, &position) || position != audio_offset) goto done_scan;
    uint64_t running = 0, frame_index = 0, last_complete = audio_offset;
    while (true) {
        if (io.failed || (cancel && atomic_load(cancel))) goto done_scan;
        bool has_header = position < io.file_size;
        uint16_t block = 0;
        size_t header_len = 0, bytes = 0;
        uint64_t number = 0;
        bool variable = false;
        if (has_header) {
            uint8_t header[PLAYBACK_MAX_HEADER_LEN];
            if (!gui_playback_scan_header(&io, position, header, &bytes) ||
                !gui_playback_parse_frame_header(header, bytes, &block, &header_len, &number, &variable) ||
                number != (variable ? running : frame_index)) goto done_scan;
        }
        if (!FLAC__stream_decoder_skip_single_frame(decoder) || io.failed ||
            (cancel && atomic_load(cancel))) goto done_scan;
        FLAC__StreamDecoderState state = FLAC__stream_decoder_get_state(decoder);
        if (state == FLAC__STREAM_DECODER_END_OF_STREAM) {
            // EOS retains the old blocksize and can consume an incomplete
            // next header without an error callback. Require the last fully
            // completed grammar boundary, not EOS's current cursor, at EOF.
            if (has_header || last_complete != io.file_size || running == 0) goto done_scan;
            break;
        }
        uint32_t decoded_block = FLAC__stream_decoder_get_blocksize(decoder);
        FLAC__uint64 next = 0;
        if (!has_header || decoded_block != block || decoded_block == 0 ||
            !FLAC__stream_decoder_get_decode_position(decoder, &next) ||
            next <= position || next > io.file_size || UINT64_MAX - running < decoded_block) goto done_scan;
        running += decoded_block;
        ++frame_index;
        last_complete = next;
        position = next;
    }
    if (observer && observer->expected_key &&
        (!gui_playback_length_cache_matches_open_file(file, observer->expected_key) ||
         (observer->held_source_file &&
          !gui_playback_length_cache_matches_open_file(observer->held_source_file, observer->expected_key)))) goto done_scan;
    if (cancel && atomic_load(cancel)) goto done_scan;
    *out_samples = running;
    ok = true;

done_scan:
    if (observer && observer->waiting) atomic_store(observer->waiting, false);
    if (initialized) FLAC__stream_decoder_finish(decoder);
    if (decoder) FLAC__stream_decoder_delete(decoder);
    free(io.window);
    fclose(file);
    return ok;
}

static bool gui_playback_check_total_samples(uint64_t declared, uint64_t audio_bytes,
                                             uint16_t min_block, uint16_t max_block,
                                             uint32_t min_frame, uint32_t max_frame,
                                             uint32_t channels, uint32_t bps,
                                             uint64_t *out_corrected) {
    if (out_corrected) *out_corrected = 0;
    if (audio_bytes == 0) return true;
    if (declared == 0) return false;

    long double bytes_per_sample = (long double)channels * (long double)((bps + 7u) / 8u);
    if (bytes_per_sample <= 0.0L) bytes_per_sample = 1.0L;

    long double declared_max_bytes = 0.0L;
    if (min_block > 0 && max_frame > 0) {
        declared_max_bytes = (((long double)declared / (long double)min_block) + 1.0L) * (long double)max_frame;
    } else {
        declared_max_bytes = ((long double)declared * bytes_per_sample * 1.05L) + 65536.0L;
    }

    if ((long double)audio_bytes <= declared_max_bytes) {
        return true;
    }

    if (min_block > 0 && max_block > 0 && min_frame > 0 && max_frame > 0) {
        long double lower = ((long double)audio_bytes / (long double)max_frame) * (long double)min_block;
        long double upper = ((long double)audio_bytes / (long double)min_frame) * (long double)max_block;
        uint64_t unique = 0;
        int candidates = 0;
        for (uint64_t k = 1; k < 4096; k++) {
            uint64_t candidate = declared + k * PLAYBACK_FLAC_TOTAL_SAMPLES_FIELD_MOD;
            long double cand_ld = (long double)candidate;
            if (cand_ld > upper) break;
            if (cand_ld >= lower) {
                unique = candidate;
                candidates++;
                if (candidates > 1) break;
            }
        }
        if (candidates == 1 && out_corrected) {
            *out_corrected = unique;
        }
    }

    return false;
}

static bool gui_playback_has_timestamp_at(const char *s, size_t i, size_t len) {
    if (!s || i + 19u > len) return false;
    const unsigned char *b = (const unsigned char *)s;
    return isdigit(b[i + 0]) && isdigit(b[i + 1]) && isdigit(b[i + 2]) && isdigit(b[i + 3]) &&
           b[i + 4] == '.' &&
           isdigit(b[i + 5]) && isdigit(b[i + 6]) &&
           b[i + 7] == '.' &&
           isdigit(b[i + 8]) && isdigit(b[i + 9]) &&
           b[i + 10] == '_' &&
           isdigit(b[i + 11]) && isdigit(b[i + 12]) &&
           b[i + 13] == '.' &&
           isdigit(b[i + 14]) && isdigit(b[i + 15]) &&
           b[i + 16] == '.' &&
           isdigit(b[i + 17]) && isdigit(b[i + 18]);
}

static void gui_playback_capture_base(const char *stem, char *out_base, size_t out_size) {
    if (!out_base || out_size == 0) return;
    out_base[0] = '\0';
    if (!stem || !stem[0]) return;
    size_t len = strlen(stem);
    size_t keep_len = len;
    for (size_t i = 0; i + 19u <= len; i++) {
        if (gui_playback_has_timestamp_at(stem, i, len)) {
            keep_len = i + 19u;
            break;
        }
    }
    if (keep_len >= out_size) keep_len = out_size - 1u;
    memcpy(out_base, stem, keep_len);
    out_base[keep_len] = '\0';
}

static bool gui_playback_split_path(const char *filepath,
                                    char *out_dir, size_t out_dir_size,
                                    char *out_stem, size_t out_stem_size) {
    if (!filepath || !out_dir || out_dir_size == 0 || !out_stem || out_stem_size == 0) {
        return false;
    }

    const char *last_slash = strrchr(filepath, '/');
    const char *sep = last_slash;
#if defined(_WIN32) || defined(_WIN64)
    const char *last_backslash = strrchr(filepath, '\\');
    if (last_backslash && (!sep || last_backslash > sep)) sep = last_backslash;
#endif

    const char *filename = filepath;
    if (sep) {
        size_t dir_len = (size_t)(sep - filepath);
        if (dir_len == 0) {
            snprintf(out_dir, out_dir_size, "%c", PLAYBACK_PATH_SEPARATOR);
        } else {
            if (dir_len >= out_dir_size) return false;
            memcpy(out_dir, filepath, dir_len);
            out_dir[dir_len] = '\0';
        }
        filename = sep + 1;
    } else {
        snprintf(out_dir, out_dir_size, ".");
    }

    const char *dot = strrchr(filename, '.');
    size_t stem_len = dot ? (size_t)(dot - filename) : strlen(filename);
    if (stem_len == 0) {
        return false;
    }
    if (stem_len >= out_stem_size) return false;
    memcpy(out_stem, filename, stem_len);
    out_stem[stem_len] = '\0';
    return true;
}

static bool gui_playback_filename_matches(const char *name, const char *base_prefix, const char *ext_without_dot) {
    if (!name || !base_prefix || !ext_without_dot) return false;
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || dot[1] == '\0') return false;
    if (strncmp(name, base_prefix, strlen(base_prefix)) != 0) return false;
    return gui_playback_eq_ascii_ci_bytes((const uint8_t *)(dot + 1), strlen(dot + 1), ext_without_dot);
}

static bool gui_playback_parse_log_duration_text(const uint8_t *text, size_t len, double *out_seconds) {
    if (!text || !out_seconds) return false;
    size_t limit = (len < PLAYBACK_COMPANION_READ_LIMIT) ? len : PLAYBACK_COMPANION_READ_LIMIT;
    const char needle[] = "duration";
    const size_t needle_len = sizeof(needle) - 1u;

    for (size_t i = 0; i + needle_len <= limit; i++) {
        if (!gui_playback_eq_ascii_ci_bytes(text + i, needle_len, needle)) continue;
        size_t j = i + needle_len;
        while (j < limit && (text[j] == ':' || text[j] == '=' || isspace((unsigned char)text[j]))) j++;
        size_t num_start = j;
        while (j < limit && (isdigit((unsigned char)text[j]) || text[j] == '.')) j++;
        if (j <= num_start) continue;
        double secs = 0.0;
        if (gui_playback_parse_f64_bytes(text + num_start, j - num_start, &secs) && secs > 0.0) {
            *out_seconds = secs;
            return true;
        }
    }
    return false;
}

static bool gui_playback_read_log_duration_seconds(const char *path, double *out_seconds) {
    if (!path || !out_seconds) return false;
    FILE *file = file_open_read_utf8(path);
    if (!file) return false;
    uint8_t *buf = (uint8_t *)malloc(PLAYBACK_COMPANION_READ_LIMIT);
    if (!buf) {
        fclose(file);
        return false;
    }
    size_t n = fread(buf, 1, PLAYBACK_COMPANION_READ_LIMIT, file);
    fclose(file);
    bool ok = gui_playback_parse_log_duration_text(buf, n, out_seconds);
    free(buf);
    return ok;
}

static bool gui_playback_read_wav_duration_seconds(const char *path, double *out_seconds) {
    if (!path || !out_seconds) return false;
    FILE *file = file_open_read_utf8(path);
    if (!file) return false;

    uint8_t head[128];
    size_t n = fread(head, 1, sizeof(head), file);
    fclose(file);
    if (n < 12) return false;
    if (memcmp(head, "RIFF", 4) != 0 || memcmp(head + 8, "WAVE", 4) != 0) return false;

    size_t i = 12;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t bits_per_sample = 0;
    uint32_t data_size = 0;
    bool have_fmt = false;
    bool have_data = false;
    while (i + 8 <= n) {
        const uint8_t *id = &head[i];
        uint32_t chunk_size = (uint32_t)head[i + 4] |
                              ((uint32_t)head[i + 5] << 8) |
                              ((uint32_t)head[i + 6] << 16) |
                              ((uint32_t)head[i + 7] << 24);
        size_t body = i + 8u;
        if (memcmp(id, "fmt ", 4) == 0 && body + 16u <= n) {
            channels = (uint16_t)head[body + 2] | (uint16_t)((uint16_t)head[body + 3] << 8);
            sample_rate = (uint32_t)head[body + 4] |
                          ((uint32_t)head[body + 5] << 8) |
                          ((uint32_t)head[body + 6] << 16) |
                          ((uint32_t)head[body + 7] << 24);
            bits_per_sample = (uint16_t)head[body + 14] | (uint16_t)((uint16_t)head[body + 15] << 8);
            have_fmt = true;
        } else if (memcmp(id, "data", 4) == 0) {
            data_size = chunk_size;
            have_data = true;
            break;
        }

        size_t next = body + (size_t)chunk_size + ((chunk_size & 1u) ? 1u : 0u);
        if (next <= i) break;
        i = next;
    }

    if (!have_fmt || !have_data || sample_rate == 0 || channels == 0 || bits_per_sample == 0) {
        return false;
    }
    long double bytes_per_frame = (long double)channels * ((long double)bits_per_sample / 8.0L);
    if (bytes_per_frame <= 0.0L) return false;
    long double frames = (long double)data_size / bytes_per_frame;
    long double duration = frames / (long double)sample_rate;
    if (!(duration > 0.0L) || !isfinite((double)duration)) return false;
    *out_seconds = (double)duration;
    return true;
}

static bool gui_playback_try_companion_duration(const char *filepath, double *out_seconds) {
    if (!filepath || !out_seconds) return false;

    char dir[FILE_PATH_MAX];
    char stem[FILE_PATH_MAX];
    char base[FILE_PATH_MAX];
    if (!gui_playback_split_path(filepath, dir, sizeof(dir), stem, sizeof(stem))) {
        return false;
    }
    gui_playback_capture_base(stem, base, sizeof(base));
    if (base[0] == '\0') return false;

#if defined(_WIN32) || defined(_WIN64)
    char pattern[FILE_PATH_MAX];
    int length = snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    wchar_t wide_pattern[FILE_PATH_MAX];
    if (length < 0 || (size_t)length >= sizeof(pattern) ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pattern, -1,
                             wide_pattern, sizeof(wide_pattern) / sizeof(*wide_pattern))) {
        return false;
    }
    /* Keep LOG preferred over WAV, with both names and directories in UTF-8. */
    for (unsigned int kind = 0; kind < 2; kind++) {
        struct _wfinddata_t entry;
        intptr_t handle = _wfindfirst(wide_pattern, &entry);
        if (handle == -1) continue;
        do {
            if (entry.attrib & _A_SUBDIR) continue;
            char name[3 * MAX_PATH];
            if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.name, -1,
                                     name, sizeof(name), NULL, NULL)) continue;
            if (!gui_playback_filename_matches(name, base, kind == 0 ? "log" : "wav")) continue;
            char candidate[FILE_PATH_MAX];
            length = snprintf(candidate, sizeof(candidate), "%s\\%s", dir, name);
            if (length < 0 || (size_t)length >= sizeof(candidate)) continue;
            bool found = kind == 0
                ? gui_playback_read_log_duration_seconds(candidate, out_seconds)
                : gui_playback_read_wav_duration_seconds(candidate, out_seconds);
            if (found && *out_seconds > 0.0) {
                _findclose(handle);
                return true;
            }
        } while (_wfindnext(handle, &entry) == 0);
        _findclose(handle);
    }
#else
    DIR *dp = opendir(dir);
    if (dp) {
        struct dirent *entry = NULL;
        while ((entry = readdir(dp)) != NULL) {
            if (!gui_playback_filename_matches(entry->d_name, base, "log")) continue;
            char candidate[FILE_PATH_MAX];
            int length = snprintf(candidate, sizeof(candidate), "%s/%s", dir, entry->d_name);
            if (length < 0 || (size_t)length >= sizeof(candidate)) continue;
            if (gui_playback_read_log_duration_seconds(candidate, out_seconds) && *out_seconds > 0.0) {
                closedir(dp);
                return true;
            }
        }
        closedir(dp);
    }

    dp = opendir(dir);
    if (dp) {
        struct dirent *entry = NULL;
        while ((entry = readdir(dp)) != NULL) {
            if (!gui_playback_filename_matches(entry->d_name, base, "wav")) continue;
            char candidate[FILE_PATH_MAX];
            int length = snprintf(candidate, sizeof(candidate), "%s/%s", dir, entry->d_name);
            if (length < 0 || (size_t)length >= sizeof(candidate)) continue;
            if (gui_playback_read_wav_duration_seconds(candidate, out_seconds) && *out_seconds > 0.0) {
                closedir(dp);
                return true;
            }
        }
        closedir(dp);
    }
#endif

    return false;
}

static uint64_t gui_playback_resolve_total_samples(const char *filepath,
                                                   uint32_t header_sample_rate,
                                                   uint8_t bits_per_sample,
                                                   uint64_t declared_total_samples,
                                                   const playback_streaminfo_aux_t *aux,
                                                   playback_total_source_t *out_source,
                                                   double *out_real_rate_hz,
                                                   const atomic_bool *cancel,
                                                   const gui_playback_length_cache_key_t *loaded_key,
                                                   FILE *held_source_file) {
    if (out_source) {
        *out_source = (declared_total_samples > 0)
            ? PLAYBACK_TOTAL_SOURCE_STREAMINFO
            : PLAYBACK_TOTAL_SOURCE_UNRESOLVED;
    }
    if (out_real_rate_hz) {
        *out_real_rate_hz = gui_playback_resolve_real_rate_hz(filepath, header_sample_rate, NULL);
    }
    if (!filepath || !aux) {
        return declared_total_samples;
    }

    playback_vorbis_rf_tags_t tags = {0};
    (void)gui_playback_read_vorbis_rf_tags(filepath, &tags);
    double real_rate_hz = gui_playback_resolve_real_rate_hz(filepath, header_sample_rate, &tags);
    if (out_real_rate_hz) {
        *out_real_rate_hz = real_rate_hz;
    }

    if (tags.has_rf_total_samples || tags.has_rf_sample_rate || tags.has_duration_seconds) {
        if (tags.has_rf_total_samples) {
            if (tags.rf_total_samples > 0) {
                if (out_source) *out_source = PLAYBACK_TOTAL_SOURCE_VORBIS_TAG;
                return tags.rf_total_samples;
            }
        }
        if (tags.has_duration_seconds && real_rate_hz > 0.0) {
            uint64_t resolved = gui_playback_round_positive_ld((long double)tags.duration_seconds * (long double)real_rate_hz);
            if (resolved > 0) {
                if (out_source) *out_source = PLAYBACK_TOTAL_SOURCE_VORBIS_DURATION;
                return resolved;
            }
        }
    }

    uint64_t audio_offset = 0;
    uint64_t file_size = 0;
    bool have_audio_bounds = gui_playback_find_audio_offset_and_size(filepath, &audio_offset, &file_size) &&
                             file_size > audio_offset;
    uint64_t resolved_total = declared_total_samples;

    if (declared_total_samples > 0 && have_audio_bounds) {
        uint64_t corrected = 0;
        bool trustworthy = gui_playback_check_total_samples(
            declared_total_samples,
            file_size - audio_offset,
            aux->min_block_size,
            aux->max_block_size,
            aux->min_frame_size,
            aux->max_frame_size,
            aux->channels,
            bits_per_sample,
            &corrected);

        if (!trustworthy) {
            if (corrected > 0) {
                resolved_total = corrected;
                if (out_source) *out_source = PLAYBACK_TOTAL_SOURCE_STREAMINFO_WRAP_CORRECTED;
            } else {
                uint64_t bytes_per_sample = (uint64_t)aux->channels * (uint64_t)((bits_per_sample + 7u) / 8u);
                if (bytes_per_sample > 0) {
                    uint64_t audio_bytes = file_size - audio_offset;
                    uint64_t lower = (audio_bytes + bytes_per_sample - 1u) / bytes_per_sample;
                    for (uint64_t k = 1; k <= 4096; k++) {
                        uint64_t candidate = declared_total_samples + k * PLAYBACK_FLAC_TOTAL_SAMPLES_FIELD_MOD;
                        if (candidate >= lower) {
                            resolved_total = candidate;
                            if (out_source) *out_source = PLAYBACK_TOTAL_SOURCE_STREAMINFO_WRAP_ESTIMATED;
                            break;
                        }
                    }
                }
            }
        }
    }

    if (resolved_total == 0 && real_rate_hz > 0.0) {
        double companion_seconds = 0.0;
        if (gui_playback_try_companion_duration(filepath, &companion_seconds) &&
            companion_seconds > 0.0 && isfinite(companion_seconds)) {
            resolved_total = gui_playback_round_positive_ld((long double)companion_seconds * (long double)real_rate_hz);
            if (resolved_total > 0 && out_source) {
                *out_source = PLAYBACK_TOTAL_SOURCE_COMPANION;
            }
        }
    }

    if (resolved_total == 0 && (!held_source_file || loaded_key) && !(cancel && atomic_load(cancel))) {
        gui_playback_length_cache_key_t key;
        uint64_t cached_total = 0;
        if (gui_playback_length_cache_snapshot(filepath, &key) &&
            (!loaded_key || gui_playback_length_cache_keys_equal(loaded_key, &key)) &&
            (!held_source_file || gui_playback_length_cache_matches_open_file(held_source_file, &key)) &&
            gui_playback_length_cache_lookup(&key, &cached_total) && cached_total > 0) {
            resolved_total = cached_total;
            if (out_source) *out_source = PLAYBACK_TOTAL_SOURCE_LENGTH_CACHE;
        }
    }

    return resolved_total;
}

static double gui_playback_apply_resolved_file_info(playback_file_info_t *info,
                                                   const playback_streaminfo_aux_t *aux,
                                                   const char *channel_label,
                                                   const atomic_bool *cancel,
                                                   const gui_playback_length_cache_key_t *loaded_key,
                                                   FILE *held_source_file) {
    if (!info || !aux) return 0.0;
    playback_total_source_t source = PLAYBACK_TOTAL_SOURCE_UNRESOLVED;
    double real_rate_hz = 0.0;
    uint64_t resolved_total = gui_playback_resolve_total_samples(
        info->filepath,
        info->sample_rate,
        info->bits_per_sample,
        info->header_total_samples,
        aux,
        &source,
        &real_rate_hz, cancel, loaded_key, held_source_file);

    if (resolved_total > 0) {
        info->total_samples = resolved_total;
    }
    // Finalized RF captures may advertise RF/1000 totals in STREAMINFO. A
    // bounded tail read also handles that convention without delaying startup
    // for a full scan or trusting a too-small seek clamp. Persist only the
    // separate verifier's result; a disagreeing endpoint remains provisional.
    uint64_t tail_total = 0;
    if (source != PLAYBACK_TOTAL_SOURCE_LENGTH_CACHE &&
        gui_playback_tail_samples(info->filepath, held_source_file, loaded_key, cancel, &tail_total) &&
        tail_total != info->total_samples) {
        info->total_samples = tail_total;
        info->length_provisional = true;
        source = PLAYBACK_TOTAL_SOURCE_TAIL_ENDPOINT;
    }
    if (real_rate_hz <= 0.0) {
        real_rate_hz = gui_playback_resolve_real_rate_hz(info->filepath, info->sample_rate, NULL);
    }
    if (real_rate_hz > 0.0 && isfinite(real_rate_hz)) {
        info->real_sample_rate_hz = real_rate_hz;
    } else {
        info->real_sample_rate_hz = 0.0;
        real_rate_hz = 0.0;
    }
    if (real_rate_hz > 0.0 && info->total_samples > 0) {
        info->duration_seconds = (double)info->total_samples / real_rate_hz;
    } else {
        info->duration_seconds = 0.0;
    }

    fprintf(stderr,
            "[PLAYBACK] %s header total=%" PRIu64 " resolved total=%" PRIu64
            " (source=%s, real_rate=%.0fHz, %.2f sec)\n",
            channel_label ? channel_label : "File",
            info->header_total_samples,
            info->total_samples,
            gui_playback_total_source_name(source),
            real_rate_hz,
            info->duration_seconds);
    // The RF rate is independent of whether a timeline length is available.
    return real_rate_hz;
}

#endif // LIBFLAC_ENABLED

//-----------------------------------------------------------------------------
// FLAC Decoder Callbacks
//-----------------------------------------------------------------------------

#if LIBFLAC_ENABLED == 1

// Channel A write callback
static FLAC__StreamDecoderWriteStatus decoder_write_cb_a(
    const FLAC__StreamDecoder *decoder,
    const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[],
    void *client_data)
{
    (void)decoder;
    playback_ctx_t *ctx = (playback_ctx_t *)client_data;
    if (!ctx) {
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }

    uint32_t samples = frame->header.blocksize;
    uint8_t bps = frame->header.bits_per_sample;

    // Ensure buffer space
    if (ctx->decode_available_a + samples > ctx->decode_buf_size) {
        // Buffer overflow - shouldn't happen with proper flow control
        fprintf(stderr, "[PLAYBACK] Channel A decode buffer overflow\n");
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }

    // Convert to int16 and store
    int16_t *out = ctx->decode_buf_a + ctx->decode_available_a;
    const FLAC__int32 *in = buffer[0];  // Mono FLAC

    // Debug: print first frame's sample info
    static int debug_count_a = 0;
    if (debug_count_a < 5) {
        int32_t min_val = in[0], max_val = in[0];
        for (uint32_t i = 1; i < samples && i < 1000; i++) {
            if (in[i] < min_val) min_val = in[i];
            if (in[i] > max_val) max_val = in[i];
        }
        fprintf(stderr, "[PLAYBACK] Ch A frame %d: bps=%u, samples=%u, range=[%d, %d]\n",
                debug_count_a, bps, samples, min_val, max_val);
        debug_count_a++;
    }

    // FLAC returns samples as int32 with the full bit depth. The 12-bit
    // display container (raw packing, extraction ((2047 - field) << 4), VU
    // meters, peaks and clipping) matches the live capture preview 1:1 for
    // recorder files. 16-bit files now carry TWO real-world conventions
    // (measured on real captures): the recorder's 12-bit container << 4
    // (every sample on a 16-grid) AND generic tools writing the sample
    // values DIRECTLY (a 20000 Hz tape FLAC with +-2190 peaks, 93.8%
    // non-multiples of 16). A blanket >> 4 crushed the second kind to 1/16
    // amplitude - the waveform-playback accuracy bug - so the convention
    // is detected from the first non-silent frame for unmarked files and
    // is sticky per channel (see gui_playback_decide_conv16). The recorder's
    // mono Hi-Fi RF format declares full-range signed 16-bit PCM up front:
    //   16-bit FLAC: recorder 12-bit container << 4 -> >> 4 restore;
    //               container-domain values stored raw (incl. externally
    //               resampled 8/12-bit captures; overshoot clamped to the
    //               container rails); full-range generic -> >> 4
    //   12-bit FLAC: 12-bit container as-is (range -2048 to 2047)
    //   8-bit FLAC:  12-bit container >> 4 -> << 4 restore (also the correct
    //               display scaling for generic full-range 8-bit audio)
    if (bps == 16) {
        // Every convention lands in the 12-bit container via the single
        // shared converter (recorder >>4 restore, container-domain raw
        // with rail clamp, full-range >>4 downscale).
        gui_playback_decide_conv16(&ctx->conv16_state[0], in, samples);
        gui_playback_note_conv16(ctx, 0);
        if (ctx->conv16_state[0] != ctx->conv16_prev[0]) {
            if (misrc_debug_enabled() &&
                (ctx->conv16_state[0] != PLAYBACK_CONV16_PENDING ||
                 !ctx->conv16_logged[0])) {
                fprintf(stderr, "[PLAYBACK] conv16 CH A -> %s\n",
                        ctx->conv16_state[0] == PLAYBACK_CONV16_SHIFT4 ? "SHIFT4 (>>4)"
                        : ctx->conv16_state[0] == PLAYBACK_CONV16_PASS ? "PASS (raw, rail-clamped)"
                        : "PENDING");
            }
            ctx->conv16_prev[0] = ctx->conv16_state[0];
            ctx->conv16_logged[0] = true;
        }
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = gui_playback_apply_conv16(ctx->conv16_state[0], in[i]);
        }
    } else if (bps == 12) {
        // 12-bit FLAC: already in 12-bit range, just cast
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = (int16_t)in[i];
        }
    } else if (bps == 8) {
        // 8-bit FLAC: shift left 4 to restore the 12-bit container the live
        // capture pipeline used (8-bit was stored as container >> 4)
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = (int16_t)(in[i] << 4);
        }
    } else {
        // Unknown bit depth - just cast
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = (int16_t)in[i];
        }
    }

    ctx->decode_available_a += samples;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

// Channel B write callback
static FLAC__StreamDecoderWriteStatus decoder_write_cb_b(
    const FLAC__StreamDecoder *decoder,
    const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[],
    void *client_data)
{
    (void)decoder;
    playback_ctx_t *ctx = (playback_ctx_t *)client_data;
    if (!ctx) {
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }

    uint32_t samples = frame->header.blocksize;
    uint8_t bps = frame->header.bits_per_sample;

    if (ctx->decode_available_b + samples > ctx->decode_buf_size) {
        fprintf(stderr, "[PLAYBACK] Channel B decode buffer overflow\n");
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }

    int16_t *out = ctx->decode_buf_b + ctx->decode_available_b;
    const FLAC__int32 *in = buffer[0];

    // Debug: print first frame's sample info
    static int debug_count_b = 0;
    if (debug_count_b < 5) {
        int32_t min_val = in[0], max_val = in[0];
        for (uint32_t i = 1; i < samples && i < 1000; i++) {
            if (in[i] < min_val) min_val = in[i];
            if (in[i] > max_val) max_val = in[i];
        }
        fprintf(stderr, "[PLAYBACK] Ch B frame %d: bps=%u, samples=%u, range=[%d, %d]\n",
                debug_count_b, bps, samples, min_val, max_val);
        debug_count_b++;
    }

    // Same convention handling as Channel A (see the write-callback note
    // there): every 16-bit convention lands in the 12-bit container via the
    // single shared converter.
    if (bps == 16) {
        gui_playback_decide_conv16(&ctx->conv16_state[1], in, samples);
        gui_playback_note_conv16(ctx, 1);
        if (ctx->conv16_state[1] != ctx->conv16_prev[1]) {
            if (misrc_debug_enabled() &&
                (ctx->conv16_state[1] != PLAYBACK_CONV16_PENDING ||
                 !ctx->conv16_logged[1])) {
                fprintf(stderr, "[PLAYBACK] conv16 CH B -> %s\n",
                        ctx->conv16_state[1] == PLAYBACK_CONV16_SHIFT4 ? "SHIFT4 (>>4)"
                        : ctx->conv16_state[1] == PLAYBACK_CONV16_PASS ? "PASS (raw, rail-clamped)"
                        : "PENDING");
            }
            ctx->conv16_prev[1] = ctx->conv16_state[1];
            ctx->conv16_logged[1] = true;
        }
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = gui_playback_apply_conv16(ctx->conv16_state[1], in[i]);
        }
    } else if (bps == 12) {
        // 12-bit FLAC: already in 12-bit range, just cast
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = (int16_t)in[i];
        }
    } else if (bps == 8) {
        // 8-bit FLAC: shift left 4 to restore the 12-bit container
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = (int16_t)(in[i] << 4);
        }
    } else {
        // Unknown bit depth - just cast
        for (uint32_t i = 0; i < samples; i++) {
            out[i] = (int16_t)in[i];
        }
    }

    ctx->decode_available_b += samples;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

// Metadata callback (extracts stream info)
static void decoder_metadata_cb_a(
    const FLAC__StreamDecoder *decoder,
    const FLAC__StreamMetadata *metadata,
    void *client_data)
{
    (void)decoder;
    playback_ctx_t *ctx = (playback_ctx_t *)client_data;
    if (!ctx) return;

    if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
        ctx->info_a.sample_rate = metadata->data.stream_info.sample_rate;
        ctx->info_a.bits_per_sample = metadata->data.stream_info.bits_per_sample;
        ctx->info_a.header_total_samples = ctx->io_a.file
            ? ctx->io_a.header_total : metadata->data.stream_info.total_samples;
        ctx->info_a.total_samples = ctx->info_a.header_total_samples;
        ctx->stream_a.min_block_size = metadata->data.stream_info.min_blocksize;
        ctx->stream_a.max_block_size = metadata->data.stream_info.max_blocksize;
        ctx->stream_a.min_frame_size = metadata->data.stream_info.min_framesize;
        ctx->stream_a.max_frame_size = metadata->data.stream_info.max_framesize;
        ctx->stream_a.channels = metadata->data.stream_info.channels;
        if (ctx->info_a.sample_rate > 0) {
            ctx->info_a.duration_seconds = (double)ctx->info_a.total_samples / ctx->info_a.sample_rate;
        }
        ctx->info_a.valid = true;
        fprintf(stderr, "[PLAYBACK] File A header: %u Hz, %u-bit, %u ch, %" PRIu64 " samples\n",
                ctx->info_a.sample_rate, ctx->info_a.bits_per_sample,
                ctx->stream_a.channels, ctx->info_a.total_samples);
    } else if (metadata->type == FLAC__METADATA_TYPE_VORBIS_COMMENT &&
               ctx->info_a.bits_per_sample == 16 &&
               gui_playback_flac_is_hifi_rf(metadata, ctx->info_a.sample_rate)) {
        ctx->conv16_state[0] = PLAYBACK_CONV16_SHIFT4;
    }
}

static void decoder_metadata_cb_b(
    const FLAC__StreamDecoder *decoder,
    const FLAC__StreamMetadata *metadata,
    void *client_data)
{
    (void)decoder;
    playback_ctx_t *ctx = (playback_ctx_t *)client_data;
    if (!ctx) return;

    if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
        ctx->info_b.sample_rate = metadata->data.stream_info.sample_rate;
        ctx->info_b.bits_per_sample = metadata->data.stream_info.bits_per_sample;
        ctx->info_b.header_total_samples = ctx->io_b.file
            ? ctx->io_b.header_total : metadata->data.stream_info.total_samples;
        ctx->info_b.total_samples = ctx->info_b.header_total_samples;
        ctx->stream_b.min_block_size = metadata->data.stream_info.min_blocksize;
        ctx->stream_b.max_block_size = metadata->data.stream_info.max_blocksize;
        ctx->stream_b.min_frame_size = metadata->data.stream_info.min_framesize;
        ctx->stream_b.max_frame_size = metadata->data.stream_info.max_framesize;
        ctx->stream_b.channels = metadata->data.stream_info.channels;
        if (ctx->info_b.sample_rate > 0) {
            ctx->info_b.duration_seconds = (double)ctx->info_b.total_samples / ctx->info_b.sample_rate;
        }
        ctx->info_b.valid = true;
        fprintf(stderr, "[PLAYBACK] File B header: %u Hz, %u-bit, %u ch, %" PRIu64 " samples\n",
                ctx->info_b.sample_rate, ctx->info_b.bits_per_sample,
                ctx->stream_b.channels, ctx->info_b.total_samples);
    } else if (metadata->type == FLAC__METADATA_TYPE_VORBIS_COMMENT &&
               ctx->info_b.bits_per_sample == 16 &&
               gui_playback_flac_is_hifi_rf(metadata, ctx->info_b.sample_rate)) {
        ctx->conv16_state[1] = PLAYBACK_CONV16_SHIFT4;
    }
}

// Error callback
static void decoder_error_cb(
    const FLAC__StreamDecoder *decoder,
    FLAC__StreamDecoderErrorStatus status,
    void *client_data)
{
    (void)decoder;
    (void)client_data;
    fprintf(stderr, "[PLAYBACK] FLAC decoder error: %s\n",
            FLAC__StreamDecoderErrorStatusString[status]);
}

// Forward IO callbacks to the owning per-channel decode buffers.
static FLAC__StreamDecoderWriteStatus decoder_io_write_cb_a(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *userdata) {
    playback_io_t *io = userdata;
    return decoder_write_cb_a(decoder, frame, buffer, io ? io->owner : NULL);
}
static void decoder_io_metadata_cb_a(const FLAC__StreamDecoder *decoder,
    const FLAC__StreamMetadata *metadata, void *userdata) {
    playback_io_t *io = userdata;
    decoder_metadata_cb_a(decoder, metadata, io ? io->owner : NULL);
}

// Forward IO callbacks to the owning per-channel decode buffers.
static FLAC__StreamDecoderWriteStatus decoder_io_write_cb_b(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *userdata) {
    playback_io_t *io = userdata;
    return decoder_write_cb_b(decoder, frame, buffer, io ? io->owner : NULL);
}
static void decoder_io_metadata_cb_b(const FLAC__StreamDecoder *decoder,
    const FLAC__StreamMetadata *metadata, void *userdata) {
    playback_io_t *io = userdata;
    decoder_metadata_cb_b(decoder, metadata, io ? io->owner : NULL);
}

#endif // LIBFLAC_ENABLED

//-----------------------------------------------------------------------------
// File Validation
//-----------------------------------------------------------------------------

bool gui_playback_validate_file(const char *filepath, playback_file_info_t *info) {
    if (!filepath || !info) return false;

    memset(info, 0, sizeof(*info));
    if (strlen(filepath) >= sizeof(info->filepath)) return false;
    strcpy(info->filepath, filepath);

#if LIBFLAC_ENABLED == 1
    // Sniff the container first (content, then extension for headerless raw
    // PCM): native FLAC keeps the metadata-API probe below; Ogg FLAC, WAV and
    // the raw formats have their own probes. Unsupported containers get a
    // specific, actionable error instead of a FLAC parse failure.
    {
        char probe_err[192] = {0};
        playback_input_format_t fmt = PLAYBACK_INPUT_FLAC;
        uint8_t magic[4] = {0};
        if (!gui_playback_sniff_format(filepath, &fmt, magic, probe_err, sizeof(probe_err))) {
            snprintf(info->error, sizeof(info->error), "%s", probe_err);
            fprintf(stderr, "[PLAYBACK] %s (%s)\n", probe_err, filepath);
            return false;
        }
        info->format = (int)fmt;
        if (fmt != PLAYBACK_INPUT_FLAC) {
            if (fmt == PLAYBACK_INPUT_OGG_FLAC) {
                if (!gui_playback_ogg_probe(info, filepath, probe_err, sizeof(probe_err))) {
                    fprintf(stderr, "[PLAYBACK] %s (%s)\n",
                            info->error[0] ? info->error : probe_err, filepath);
                    return false;
                }
            } else {
                playback_raw_reader_t r;
                if (!gui_playback_raw_open(&r, info, filepath, fmt, probe_err, sizeof(probe_err))) {
                    fprintf(stderr, "[PLAYBACK] %s (%s)\n",
                            info->error[0] ? info->error : probe_err, filepath);
                    return false;
                }
                if (r.file) {
                    fclose(r.file);
                    r.file = NULL;
                }
            }
            fprintf(stderr,
                    "[PLAYBACK] Validate: format=%s, total=%" PRIu64
                    " (real_rate=%.0fHz, %.2f sec)\n",
                    gui_playback_input_format_name((playback_input_format_t)info->format),
                    info->total_samples, info->real_sample_rate_hz, info->duration_seconds);
            return info->valid;
        }
    }

    // Use FLAC metadata API to read stream info without full decode
    // FLAC__metadata_get_streaminfo fills in an existing struct
    FLAC__StreamMetadata metadata;

    if (!FLAC__metadata_get_streaminfo(filepath, &metadata)) {
        fprintf(stderr, "[PLAYBACK] Failed to read FLAC metadata from: %s\n", filepath);
        return false;
    }

    FLAC__StreamMetadata_StreamInfo *si = &metadata.data.stream_info;
    playback_streaminfo_aux_t stream = {
        .min_block_size = si->min_blocksize,
        .max_block_size = si->max_blocksize,
        .min_frame_size = si->min_framesize,
        .max_frame_size = si->max_framesize,
        .channels = si->channels
    };

    info->sample_rate = si->sample_rate;
    info->bits_per_sample = si->bits_per_sample;
    info->header_total_samples = si->total_samples;
    info->total_samples = si->total_samples;
    playback_total_source_t source = PLAYBACK_TOTAL_SOURCE_UNRESOLVED;
    double real_rate_hz = 0.0;
    uint64_t resolved_total = gui_playback_resolve_total_samples(
        filepath,
        info->sample_rate,
        info->bits_per_sample,
        info->total_samples,
        &stream,
        &source,
        &real_rate_hz, NULL, NULL, NULL);
    if (resolved_total > 0) {
        info->total_samples = resolved_total;
    }

    if (real_rate_hz <= 0.0) {
        real_rate_hz = gui_playback_resolve_real_rate_hz(filepath, info->sample_rate, NULL);
    }
    info->real_sample_rate_hz = real_rate_hz > 0.0 && isfinite(real_rate_hz) ? real_rate_hz : 0.0;
    if (real_rate_hz > 0.0 && info->total_samples > 0) {
        info->duration_seconds = (double)info->total_samples / real_rate_hz;
    } else {
        info->duration_seconds = 0.0;
    }
    fprintf(stderr,
            "[PLAYBACK] Validate: resolved total=%" PRIu64 " (source=%s, real_rate=%.0fHz, %.2f sec)\n",
            info->total_samples,
            gui_playback_total_source_name(source),
            real_rate_hz,
            info->duration_seconds);

    // Validate compatibility with MISRC format
    // Expected: 40kHz, 8/12/16-bit, mono
    bool compatible = true;

    if (info->sample_rate != 40000) {
        fprintf(stderr, "[PLAYBACK] Warning: Sample rate %u Hz (expected 40000 Hz)\n", info->sample_rate);
        // Allow non-40kHz files, but warn
    }

    if (stream.channels != 1) {
        fprintf(stderr, "[PLAYBACK] Error: FLAC has %u channels (expected mono)\n", stream.channels);
        compatible = false;
    }

    if (info->bits_per_sample != 8 && info->bits_per_sample != 12 && info->bits_per_sample != 16) {
        fprintf(stderr, "[PLAYBACK] Warning: Bit depth %u (expected 8, 12, or 16)\n", info->bits_per_sample);
        // Still allow, will attempt conversion
    }

    info->valid = compatible;
    return compatible;

#else
    fprintf(stderr, "[PLAYBACK] FLAC support not compiled in\n");
    return false;
#endif
}

//-----------------------------------------------------------------------------
// Drag-and-drop: audio source + file loading (the full capture set)
//-----------------------------------------------------------------------------
// A complete capture set is RF A + RF B + clockgen audio. The drop handler
// classifies every dropped file by CONTENT (audio-rate vs RF-domain) and
// routes it: audio -> the playback monitor source (48 k stereo via the same
// play_q the Demod panel feeds; Audio Mon gates audibility), RF -> the file
// of the channel whose panel zone the drop landed on. The audio feed is
// POSITION-DRIVEN (target = playhead seconds x audio rate), so seeks, loop
// resets, speed changes and pause all follow the RF timeline; a jump flushes
// the monitor queue so stale audio never plays after a scrub.

#if LIBFLAC_ENABLED == 1

#define PLAYBACK_AUDIO_CLASSIFY_MAX_HZ 400000u  // RF files resolve to MHz; audio <= 384 k
#define PLAYBACK_AUDIO_FEED_LOOKAHEAD_MS 50     // feed ahead of the playhead (rides jitter)
#define PLAYBACK_AUDIO_FEED_SPAN_MAX_FRAMES 2400 // <= 50 ms decoded per span call
#define PLAYBACK_AUDIO_OUT48_CAP 65536           // push buffer (any rate >= 8k at 0.25x)

typedef struct playback_audio_source {
    FILE *file;                  // Owned FILE (WAV direct; FLAC via the IO layer)
    bool is_wav;                 // WAV direct reads vs private FLAC decoder
    uint32_t rate_hz;            // Resolved TRUE audio rate (Hz domain)
    uint32_t channels;           // Source channels (the feed takes CH1/CH2; mono -> both)
    uint8_t bits;                // Source bits per sample (8/16/24/32)
    uint64_t total_frames;       // Audio frames in the span
    uint64_t fed_frames;         // Frames already fed (position-synced cursor)
    double out_pos;              // Fractional 48 k output cursor, in source frames
    bool exhausted;              // Decoder/reader hit EOF mid-timeline
    // WAV path
    uint64_t data_offset;        // First audio byte (data chunk body)
    uint64_t data_bytes;         // Audio bytes present
    uint32_t frame_bytes;        // channels * bits/8
    // FLAC path
    FLAC__StreamDecoder *decoder; // Private decoder (analysis-worker pattern)
    playback_io_t io;              // IO layer + owner back-pointer (no SI patch:
                                   // audio STREAMINFO is honest)
    uint64_t flac_next;           // Decoder position after the last span (skip
                                   // the seek when the next span is contiguous)
    // Staging + push buffers
    int16_t *stage;               // Converted STEREO int16 frames per span
    size_t stage_cap;              // Capacity in frames
    size_t staged;                // Frames staged in the current span
    size_t want;                  // Frames requested for the current span
    int16_t *out48;               // Linear-resampled 48 k stereo push buffer
    size_t out48_cap;              // Capacity in frames
    size_t out48_used;             // Frames filled since the last push
} playback_audio_source_t;

static int16_t gui_playback_audio_to_i16(int32_t v, unsigned bits) {
    switch (bits) {
        case 8:  return (int16_t)(v << 8);   // caller pre-centres unsigned
        case 16: return (int16_t)v;
        case 24: return (int16_t)(v >> 8);
        default: return (int16_t)(v >> 16); // 32
    }
}

static FLAC__StreamDecoderWriteStatus gui_playback_audio_write_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    playback_audio_source_t *a = io ? (playback_audio_source_t *)io->owner : NULL;
    if (!a || !frame || !buffer || !buffer[0] || !a->stage) {
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    const FLAC__int32 *ch0 = buffer[0];
    const FLAC__int32 *ch1 = (a->channels > 1 && buffer[1]) ? buffer[1] : ch0;
    int shift = (a->bits > 16) ? (int)a->bits - 16 : 0;
    uint32_t n = frame->header.blocksize;
    for (uint32_t i = 0; i < n; i++) {
        if (a->staged >= a->want) break;
        a->stage[2 * a->staged] = (int16_t)(ch0[i] >> shift);
        a->stage[2 * a->staged + 1] = (int16_t)(ch1[i] >> shift);
        a->staged++;
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void gui_playback_audio_meta_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__StreamMetadata *metadata,
    void *client_data)
{
    (void)decoder; (void)metadata; (void)client_data;
}

static void gui_playback_audio_error_cb(
    const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status,
    void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    playback_audio_source_t *a = io ? (playback_audio_source_t *)io->owner : NULL;
    if (a && !a->exhausted) {
        fprintf(stderr, "[PLAYBACK] Audio decoder error: %s\n",
                FLAC__StreamDecoderErrorStatusString[status]);
    }
}

static void gui_playback_audio_destroy(playback_audio_source_t **ap) {
    if (!ap || !*ap) return;
    playback_audio_source_t *a = *ap;
    if (a->decoder) {
        FLAC__stream_decoder_finish(a->decoder);
        FLAC__stream_decoder_delete(a->decoder);
    }
    if (a->file) fclose(a->file);
    free(a->stage);
    free(a->out48);
    free(a);
    *ap = NULL;
}

// Open + resolve the monitor audio source. WAV (the clockgen PCM1802
// captures, 1-8 ch) reads frames directly; native FLAC uses a private
// decoder + the shared IO layer (seek_absolute + process_single, the
// analysis-worker pattern). Ogg-FLAC audio is rejected (remux the RF way
// is not worth it for monitor audio).
static playback_audio_source_t *gui_playback_audio_open(const char *filepath,
                                                          char *err, size_t err_len) {
    playback_audio_source_t *a = NULL;
    FILE *file = NULL;
    if (err && err_len) err[0] = '\0';
    if (!filepath || !filepath[0]) {
        snprintf(err, err_len, "no audio file");
        return NULL;
    }
    playback_input_format_t fmt = PLAYBACK_INPUT_FLAC;
    uint8_t magic[4] = {0};
    if (!gui_playback_sniff_format(filepath, &fmt, magic, err, err_len)) {
        return NULL;
    }
    a = calloc(1, sizeof(*a));
    if (!a) {
        snprintf(err, err_len, "out of memory");
        return NULL;
    }

    if (fmt == PLAYBACK_INPUT_WAV) {
        uint64_t file_size = 0;
        uint32_t rate = 0, bits = 0;
        uint16_t channels = 0;
        file = file_open_read_utf8(filepath);
        if (!file ||
            PLAYBACK_FSEEK(file, 0, SEEK_END) != 0 ||
            !gui_playback_file_tell(file, &file_size) ||
            !gui_playback_file_seek_abs(file, 0) ||
            !gui_playback_parse_wav(file, file_size, &rate, &bits, &channels,
                                     &a->data_offset, &a->data_bytes, err, err_len)) {
            if (file) fclose(file);
            goto fail;
        }
        // Same rate convention as the raw reader (FLAC-Chop's rule): a
        // standard audio rate is real audio as-is; > 1 MHz is a true RF
        // rate; anything else is the RF /1000 convention.
        double real_hz = (gui_playback_is_audio_sample_rate(rate) || rate > 1000000u)
                         ? (double)rate : (double)rate * 1000.0;
        if (!gui_playback_is_audio_sample_rate((uint32_t)llround(real_hz))) {
            snprintf(err, err_len, "WAV rate %u Hz is not an audio rate", rate);
            fclose(file);
            goto fail;
        }
        a->is_wav = true;
        a->rate_hz = (uint32_t)llround(real_hz);
        a->channels = channels;
        a->bits = (uint8_t)bits;
        a->frame_bytes = (uint32_t)channels * (bits / 8u);
        a->total_frames = a->frame_bytes ? a->data_bytes / a->frame_bytes : 0;
        if (a->total_frames == 0) {
            snprintf(err, err_len, "WAV has no audio data: %s", filepath);
            fclose(file);
            goto fail;
        }
        if (!gui_playback_file_seek_abs(file, a->data_offset)) {
            snprintf(err, err_len, "seek failed: %s", filepath);
            fclose(file);
            goto fail;
        }
        a->file = file;
    } else if (fmt == PLAYBACK_INPUT_FLAC) {
        FLAC__StreamMetadata si;
        if (!FLAC__metadata_get_streaminfo(filepath, &si)) {
            snprintf(err, err_len, "not a valid FLAC stream: %s", filepath);
            goto fail;
        }
        playback_vorbis_rf_tags_t tags = {0};
        (void)gui_playback_read_vorbis_rf_tags(filepath, &tags);
        double real_hz = gui_playback_resolve_real_rate_hz(
            filepath, si.data.stream_info.sample_rate, &tags);
        if (real_hz > PLAYBACK_AUDIO_CLASSIFY_MAX_HZ ||
            !gui_playback_is_audio_sample_rate((uint32_t)llround(real_hz))) {
            snprintf(err, err_len,
                     "FLAC rate %u Hz is not an audio rate (RF file?)",
                     si.data.stream_info.sample_rate);
            goto fail;
        }
        if (si.data.stream_info.total_samples == 0) {
            snprintf(err, err_len, "audio FLAC has an unknown/zero length (streaming write?)");
            goto fail;
        }
        if (si.data.stream_info.channels == 0 || si.data.stream_info.channels > 8) {
            snprintf(err, err_len, "FLAC has %u channels (expected 1-8)",
                     si.data.stream_info.channels);
            goto fail;
        }
        if (si.data.stream_info.bits_per_sample < 8 ||
            si.data.stream_info.bits_per_sample > 32) {
            snprintf(err, err_len, "FLAC bit depth %u is not 8-32",
                     si.data.stream_info.bits_per_sample);
            goto fail;
        }
        file = file_open_read_utf8(filepath);
        if (!file) {
            snprintf(err, err_len, "open failed: %s", filepath);
            goto fail;
        }
        a->rate_hz = (uint32_t)llround(real_hz);
        a->channels = si.data.stream_info.channels;
        a->bits = (uint8_t)si.data.stream_info.bits_per_sample;
        a->total_frames = si.data.stream_info.total_samples;
        // Audio STREAMINFO is honest (audio-rate domain, true total): no
        // STREAMINFO patch (patch_total = 0 -> plain fread IO layer).
        gui_playback_io_reset(&a->io, file, a, 0);
        a->io.cancel = NULL;
        a->decoder = FLAC__stream_decoder_new();
        if (!a->decoder ||
            FLAC__stream_decoder_init_stream(
                a->decoder,
                gui_playback_io_read_cb, gui_playback_io_seek_cb,
                gui_playback_io_tell_cb, gui_playback_io_length_cb,
                gui_playback_io_eof_cb,
                gui_playback_audio_write_cb, gui_playback_audio_meta_cb,
                gui_playback_audio_error_cb, &a->io) != FLAC__STREAM_DECODER_INIT_STATUS_OK ||
            !FLAC__stream_decoder_process_until_end_of_metadata(a->decoder)) {
            snprintf(err, err_len, "failed to init the audio decoder: %s", filepath);
            if (a->decoder) {
                FLAC__stream_decoder_finish(a->decoder);
                FLAC__stream_decoder_delete(a->decoder);
                a->decoder = NULL;
            }
            fclose(file);
            goto fail;
        }
        a->file = file;  // owned here for the destroy path (IO layer reads it)
    } else {
        snprintf(err, err_len,
                 "unsupported audio container (%s) - use WAV or native FLAC",
                 gui_playback_input_format_name(fmt));
        goto fail;
    }

    a->stage = malloc((size_t)PLAYBACK_AUDIO_FEED_SPAN_MAX_FRAMES * 2 * sizeof(int16_t));
    a->out48 = malloc((size_t)PLAYBACK_AUDIO_OUT48_CAP * 2 * sizeof(int16_t));
    if (!a->stage || !a->out48) {
        snprintf(err, err_len, "out of memory for the audio feed buffers");
        goto fail;
    }
    a->stage_cap = PLAYBACK_AUDIO_FEED_SPAN_MAX_FRAMES;
    a->out48_cap = PLAYBACK_AUDIO_OUT48_CAP;
    a->out48_used = 0;
    a->fed_frames = 0;
    a->out_pos = 0.0;
    return a;

fail:
    // The pre-open failure paths fclosed `file` with a->file still NULL; the
    // post-open failures (staging malloc) leave a->file owned by `a` - the
    // destroy closes exactly the owned handle either way.
    gui_playback_audio_destroy(&a);
    return NULL;
}

// Decode the next `want` WAV frames at fed_frames into the stereo staging.
static size_t gui_playback_audio_wav_span(playback_audio_source_t *a, size_t want) {
    if (!a || !a->file || !a->stage || want == 0 || a->frame_bytes == 0) return 0;
    if (a->fed_frames >= a->total_frames) return 0;
    uint64_t remaining = a->total_frames - a->fed_frames;
    if (want > remaining) want = (size_t)remaining;
    if (want > a->stage_cap) want = a->stage_cap;
    if (!gui_playback_file_seek_abs(a->file,
            a->data_offset + a->fed_frames * (uint64_t)a->frame_bytes)) {
        return 0;
    }
    size_t got = 0;
    uint8_t buf[8192];
    while (got < want) {
        size_t frames = want - got;
        if (frames > sizeof(buf) / a->frame_bytes) frames = sizeof(buf) / a->frame_bytes;
        size_t items = fread(buf, a->frame_bytes, frames, a->file);
        if (items == 0) break;
        for (size_t i = 0; i < items; i++) {
            const uint8_t *b = buf + i * a->frame_bytes;
            int32_t l, r;
            switch (a->bits) {
                case 8: {
                    l = (int32_t)b[0] - 128;
                    r = (a->channels > 1) ? (int32_t)b[1] - 128 : l;
                    break;
                }
                case 16: {
                    l = (int32_t)(int16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
                    r = (a->channels > 1)
                        ? (int32_t)(int16_t)((uint16_t)b[2] | ((uint16_t)b[3] << 8))
                        : l;
                    break;
                }
                case 24: {
                    uint32_t ul = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16);
                    if (ul & 0x800000u) ul |= 0xFF000000u;
                    l = (int32_t)ul;
                    if (a->channels > 1) {
                        const uint8_t *c = b + 3;
                        uint32_t ur = (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16);
                        if (ur & 0x800000u) ur |= 0xFF000000u;
                        r = (int32_t)ur;
                    } else {
                        r = l;
                    }
                    break;
                }
                default: {  // 32
                    uint32_t ul = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                                  ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
                    l = (ul & 0x80000000u)
                        ? (int32_t)(ul - 0x80000000u) + INT32_MIN : (int32_t)ul;
                    if (a->channels > 1) {
                        const uint8_t *c = b + 4;
                        uint32_t ur = (uint32_t)c[0] | ((uint32_t)c[1] << 8) |
                                      ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24);
                        r = (ur & 0x80000000u)
                            ? (int32_t)(ur - 0x80000000u) + INT32_MIN : (int32_t)ur;
                    } else {
                        r = l;
                    }
                    break;
                }
            }
            a->stage[2 * got] = gui_playback_audio_to_i16(l, a->bits);
            a->stage[2 * got + 1] = gui_playback_audio_to_i16(r, a->bits);
            got++;
        }
    }
    return got;
}

// Decode the next `want` FLAC frames at fed_frames into the stereo staging
// (seek_absolute then process_single until the span is staged or EOF; the
// contiguous case skips the seek).
static size_t gui_playback_audio_flac_span(playback_audio_source_t *a, size_t want) {
    if (!a || !a->decoder || !a->stage || want == 0) return 0;
    if (a->fed_frames >= a->total_frames) return 0;
    if (want > a->stage_cap) want = a->stage_cap;
    if (a->fed_frames != a->flac_next) {
        if (!FLAC__stream_decoder_seek_absolute(a->decoder, a->fed_frames)) {
            return 0;
        }
    }
    a->staged = 0;
    a->want = want;
    while (a->staged < a->want &&
           FLAC__stream_decoder_get_state(a->decoder) != FLAC__STREAM_DECODER_END_OF_STREAM) {
        if (!FLAC__stream_decoder_process_single(a->decoder)) break;
    }
    a->flac_next = a->fed_frames + a->staged;
    return a->staged;
}

// Linear-resample the staged span [fed, fed+got) into the 48 k push buffer
// and push it. The step folds in the CURRENT playback speed: the source
// span covers got/(rate*mult) seconds of wall time, so producing exactly
// 48000 * that many frames keeps the queue at 48 k frames/s at EVERY speed
// (the pitch shifts with the speed, like a tape; slow motion plays pitched
// down, 2x/4x plays pitched up - never gaps, never queue overflow).
static void gui_playback_audio_push_span(playback_audio_source_t *a, size_t got,
                                         float speed_mult) {
    if (!a || !a->stage || !a->out48 || got == 0 || speed_mult <= 0.0f) return;
    double out_per_src = 48000.0 / ((double)a->rate_hz * (double)speed_mult);
    if (!(out_per_src > 0.0) || !isfinite(out_per_src)) return;
    double end = (double)(a->fed_frames + got);
    while (a->out_pos < end) {
        if (a->out48_used >= a->out48_cap) {
            gui_audio_push_playback(a->out48, a->out48_used);
            a->out48_used = 0;
        }
        double p = a->out_pos - (double)a->fed_frames;
        if (p < 0.0) p = 0.0;                 // re-anchor landed inside the span
        size_t i0 = (size_t)p;
        int16_t l, r;
        if (i0 >= got) {
            // Defensive: out_pos at/after the span end (rounding) - stop.
            break;
        }
        double frac = p - (double)i0;
        if (frac > 0.0 && i0 + 1 < got) {
            l = (int16_t)((double)a->stage[2 * i0] * (1.0 - frac) +
                          (double)a->stage[2 * (i0 + 1)] * frac);
            r = (int16_t)((double)a->stage[2 * i0 + 1] * (1.0 - frac) +
                          (double)a->stage[2 * (i0 + 1) + 1] * frac);
        } else {
            // Integral position or the span's last frame (the next sample
            // arrives with the next span): exact copy / hold.
            l = a->stage[2 * i0];
            r = a->stage[2 * i0 + 1];
        }
        a->out48[2 * a->out48_used] = l;
        a->out48[2 * a->out48_used + 1] = r;
        a->out48_used++;
        a->out_pos += out_per_src;
    }
    if (a->out48_used > 0) {
        gui_audio_push_playback(a->out48, a->out48_used);
        a->out48_used = 0;
    }
}

// Position-driven feed (called from the playback thread after each paced
// batch). target = playhead seconds x audio rate, so seeks/loops/speed/pause
// all follow the RF timeline; a jump (seek back, loop reset, big forward
// scrub) flushes the monitor queue and re-anchors the feed. Max speed skips
// audio (the timeline runs free); every other speed feeds smoothly.
static void gui_playback_audio_feed(playback_ctx_t *ctx) {
    playback_audio_source_t *a = ctx->audio;
    if (!a || a->exhausted || a->rate_hz == 0) return;
    if (atomic_load(&ctx->state) != PLAYBACK_STATE_PLAYING) return;
    playback_speed_t speed = (playback_speed_t)atomic_load(&ctx->speed);
    float mult = speed_multipliers[speed];
    if (mult <= 0.0f) return;  // Max: the timeline runs free; no audio
    double rate = ctx->realtime_sample_rate_hz > 0.0 ? ctx->realtime_sample_rate_hz : 1.0;
    double pos_s = (double)atomic_load(&ctx->current_sample) / rate;
    uint64_t target = (uint64_t)(pos_s * (double)a->rate_hz);
    if (target >= a->total_frames) return;  // audio shorter than the RF timeline
    uint64_t slack_back = (uint64_t)a->rate_hz / 20u;   // 50 ms behind tolerance
    uint64_t slack_fwd = (uint64_t)a->rate_hz * 4u;     // 4 s catch-up bound
    if (a->fed_frames > target + slack_back || target > a->fed_frames + slack_fwd) {
        // Seek/loop/speed jump: drop the stale queued audio, re-anchor. A
        // loop restart (or a seek back before an exhausted EOF) resumes the
        // audio from the new playhead.
        gui_audio_reset_playback_queue();
        a->fed_frames = target;
        a->out_pos = (double)target;
        a->exhausted = false;
    }
    uint64_t lookahead = (uint64_t)a->rate_hz * (uint64_t)PLAYBACK_AUDIO_FEED_LOOKAHEAD_MS / 1000u;
    if (lookahead == 0) lookahead = 1;
    if (target + lookahead > a->total_frames) lookahead = a->total_frames - target;
    while (a->fed_frames < target + lookahead) {
        uint64_t want64 = target + lookahead - a->fed_frames;
        size_t want = want64 > (uint64_t)PLAYBACK_AUDIO_FEED_SPAN_MAX_FRAMES
                    ? PLAYBACK_AUDIO_FEED_SPAN_MAX_FRAMES : (size_t)want64;
        size_t got = a->is_wav ? gui_playback_audio_wav_span(a, want)
                               : gui_playback_audio_flac_span(a, want);
        gui_playback_audio_push_span(a, got, mult);
        a->fed_frames += got;
        if (got < want) {
            // EOF (or a failed seek) mid-span: stop feeding for this session
            // (the queue drains to silence; the RF timeline keeps playing).
            a->exhausted = true;
            break;
        }
    }
}

// The drop zone: the union of each channel's cached panel bounds (logical
// coordinates, refreshed every render by render_channel_panels); a drop
// outside the canvases (VU/stats/timeline rows) takes the vertically nearest
// channel row.
static Rectangle gui_playback_drop_zone_rect(const channel_panel_config_t *cfg) {
    Rectangle r = cfg->left_bounds;
    for (int slot = 1; slot < panel_slot_count(cfg); ++slot) {   /* split / quad */
        Rectangle rr = panel_slot_bounds(cfg, slot);
        if (rr.width > 0 && rr.height > 0) {
            if (r.width <= 0 || r.height <= 0) {
                r = rr;
            } else {
                float x0 = r.x < rr.x ? r.x : rr.x;
                float y0 = r.y < rr.y ? r.y : rr.y;
                float x1 = (r.x + r.width) > (rr.x + rr.width) ? (r.x + r.width) : (rr.x + rr.width);
                float y1 = (r.y + r.height) > (rr.y + rr.height) ? (r.y + r.height) : (rr.y + rr.height);
                r.x = x0; r.y = y0; r.width = x1 - x0; r.height = y1 - y0;
            }
        }
    }
    return r;
}

static int gui_playback_drop_zone(gui_app_t *app, Vector2 point) {
    if (!app) return 0;
    Rectangle ra = gui_playback_drop_zone_rect(&app->panel_config_a);
    Rectangle rb = gui_playback_drop_zone_rect(&app->panel_config_b);
    bool have_a = ra.width > 0 && ra.height > 0;
    bool have_b = rb.width > 0 && rb.height > 0;
    if (have_a && CheckCollisionPointRec(point, ra)) return 0;
    if (have_b && CheckCollisionPointRec(point, rb)) return 1;
    if (!have_a && !have_b) return 0;  // no rendered bounds yet (first frame)
    if (!have_a) return 1;
    if (!have_b) return 0;
    float ca = ra.y + ra.height * 0.5f;
    float cb = rb.y + rb.height * 0.5f;
    float da = point.y - ca;
    float db = point.y - cb;
    return (da * da) <= (db * db) ? 0 : 1;
}

typedef enum {
    PLAYBACK_DROP_REJECT = 0,
    PLAYBACK_DROP_RF,
    PLAYBACK_DROP_AUDIO,
} playback_drop_kind_t;

// Classify one dropped file by CONTENT. Audio-rate -> the monitor source
// slot; RF-domain -> the zone channel; unsupported -> REJECT with the
// sniffer/probe's specific reason. The rate domains are unambiguous (RF
// files resolve to MHz via headers/tags/hints; audio <= 384 k).
static playback_drop_kind_t gui_playback_classify_drop(const char *filepath,
                                                       char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    playback_input_format_t fmt = PLAYBACK_INPUT_FLAC;
    uint8_t magic[4] = {0};
    if (!gui_playback_sniff_format(filepath, &fmt, magic, err, err_len)) {
        return PLAYBACK_DROP_REJECT;
    }
    if (fmt == PLAYBACK_INPUT_WAV) {
        FILE *file = file_open_read_utf8(filepath);
        if (!file) {
            snprintf(err, err_len, "open failed: %s", filepath);
            return PLAYBACK_DROP_REJECT;
        }
        uint64_t file_size = 0, off = 0, span = 0;
        uint32_t rate = 0, bits = 0;
        uint16_t channels = 0;
        bool ok = PLAYBACK_FSEEK(file, 0, SEEK_END) == 0 &&
                  gui_playback_file_tell(file, &file_size) &&
                  gui_playback_file_seek_abs(file, 0) &&
                  gui_playback_parse_wav(file, file_size, &rate, &bits, &channels,
                                         &off, &span, err, err_len) && span > 0;
        fclose(file);
        if (!ok) {
            if (err && err[0] == '\0') {
                snprintf(err, err_len, "WAV has no audio data: %s", filepath);
            }
            return PLAYBACK_DROP_REJECT;
        }
        double real_hz = (gui_playback_is_audio_sample_rate(rate) || rate > 1000000u)
                         ? (double)rate : (double)rate * 1000.0;
        return (real_hz > 0.0 && real_hz <= (double)PLAYBACK_AUDIO_CLASSIFY_MAX_HZ)
                   ? PLAYBACK_DROP_AUDIO : PLAYBACK_DROP_RF;
    }
    if (fmt == PLAYBACK_INPUT_FLAC) {
        FLAC__StreamMetadata si;
        if (!FLAC__metadata_get_streaminfo(filepath, &si)) {
            snprintf(err, err_len, "not a valid FLAC stream: %s", filepath);
            return PLAYBACK_DROP_REJECT;
        }
        playback_vorbis_rf_tags_t tags = {0};
        (void)gui_playback_read_vorbis_rf_tags(filepath, &tags);
        double real_hz = gui_playback_resolve_real_rate_hz(
            filepath, si.data.stream_info.sample_rate, &tags);
        if (real_hz > 0.0 && real_hz <= (double)PLAYBACK_AUDIO_CLASSIFY_MAX_HZ) {
            if (si.data.stream_info.total_samples == 0) {
                snprintf(err, err_len, "audio FLAC has an unknown/zero length: %s", filepath);
                return PLAYBACK_DROP_REJECT;
            }
            if (si.data.stream_info.channels == 0 || si.data.stream_info.channels > 8) {
                snprintf(err, err_len, "audio FLAC has %u channels (expected 1-8)",
                         si.data.stream_info.channels);
                return PLAYBACK_DROP_REJECT;
            }
            return PLAYBACK_DROP_AUDIO;
        }
        if (si.data.stream_info.channels != 1) {
            snprintf(err, err_len,
                     "FLAC has %u channels (RF playback needs mono)",
                     si.data.stream_info.channels);
            return PLAYBACK_DROP_REJECT;
        }
        return PLAYBACK_DROP_RF;
    }
    if (fmt == PLAYBACK_INPUT_OGG_FLAC) {
        playback_file_info_t info = {0};
        if (!gui_playback_ogg_probe(&info, filepath, err, err_len)) {
            return PLAYBACK_DROP_REJECT;
        }
        if (info.real_sample_rate_hz > 0.0 &&
            info.real_sample_rate_hz <= (double)PLAYBACK_AUDIO_CLASSIFY_MAX_HZ) {
            snprintf(err, err_len,
                     "Ogg FLAC audio is not supported as the audio source - use WAV or native FLAC");
            return PLAYBACK_DROP_REJECT;
        }
        return PLAYBACK_DROP_RF;
    }
    // Headerless raw PCM widths + packed .lds: RF domain by definition.
    return PLAYBACK_DROP_RF;
}

#endif // LIBFLAC_ENABLED

#if LIBFLAC_ENABLED == 1
static void gui_playback_classify_job(playback_load_job_t *job) {
    for (size_t i = 0; i < job->drop_count && !atomic_load(&job->cancel); i++) {
        const char *path = job->drop_paths[i];
        if (!path[0]) continue;
        char err[192] = {0};
        playback_drop_kind_t kind = gui_playback_classify_drop(path, err, sizeof(err));
        if (kind == PLAYBACK_DROP_REJECT) {
            ++job->drop_rejected;
            fprintf(stderr, "[PLAYBACK] Drop rejected: %s (%s)\n", err, path);
            continue;
        }

        int slot = kind == PLAYBACK_DROP_AUDIO ? 2 : job->drop_zone;
        if (kind == PLAYBACK_DROP_RF && slot == 0 && job->drop_picked[0]) slot = 1;
        if (job->drop_picked[slot]) {
            ++job->drop_extras;
            continue;
        }
        snprintf(job->files[slot], sizeof(job->files[slot]), "%s", path);
        job->drop_picked[slot] = true;
    }

    /* A kept slot's saved file must not veto the drop: re-run the SAME
     * content classifier on every kept path (header-level I/O only, already
     * off the UI thread). One that no longer reads - moved/renamed file,
     * unmounted volume, overwritten content - is marked stale, cleared at
     * apply time and named on stderr, so the drop starts with the files
     * that are real on disk right now instead of aborting on the saved
     * paths. Remote modes dispatch the start to the server and never open
     * these paths locally, so their kept paths stay untouched. */
    if (job->drop_remote) return;
    static const char slot_names[3][16] = {"channel A", "channel B", "monitor audio"};
    for (int slot = 0; slot < 3; slot++) {
        if (job->drop_picked[slot] || !job->files[slot][0]) continue;
        if (atomic_load(&job->cancel)) break;
        char keep_err[192] = {0};
        if (gui_playback_classify_drop(job->files[slot], keep_err, sizeof(keep_err)) ==
            PLAYBACK_DROP_REJECT) {
            job->drop_stale[slot] = true;
            job->drop_stale_cleared++;
            fprintf(stderr, "[PLAYBACK] Drop: kept %s is unreadable - clearing it (%s)\n",
                    slot_names[slot], keep_err);
            job->files[slot][0] = '\0';
        }
    }
}
#endif


//-----------------------------------------------------------------------------
// Playback Thread
//-----------------------------------------------------------------------------

// Raw buffer write size (must match extraction thread's expected read size)
#define RAW_BUFFER_SAMPLES 65536
#define RAW_BUFFER_BYTES (RAW_BUFFER_SAMPLES * sizeof(uint32_t))
// Paused-scrub backfill window. DURATION-based (sample rates vary across
// files: 5/10/20/40 MSPS): converted to samples via the channel's resolved
// real rate, capped by the spectrogram panel's slice capacity (one display
// frame per batch = one history slice, 256 slices = SPEC_TIME_BINS in
// gui_spectrogram.c; keep in sync) and floored at one batch.
#define PLAYBACK_PREVIEW_WINDOW_SECONDS 3.0
#define PLAYBACK_PREVIEW_WINDOW_BATCHES 256
// Field / frame steps (harrypm 2026-11-19: the 3 s / 256-batch scrub lead-in
// replayed ~0.84 s through the panels on every arrow tap). A step seek keeps
// 0.2 s (10 PAL fields) so the decoders lock; a forward step of up to 1 s
// from where the paused preroll stopped just runs on, without a seek.
#define PLAYBACK_STEP_PREVIEW_SECONDS 0.2
#define PLAYBACK_STEP_FORWARD_MAX_SECONDS 1.0
// After a step seek's lead-in completes, the Video panel keeps its previous
// picture this much longer while the decoders drain the lead-in (harrypm
// 2026-11-19: stepping back replayed the lead-in like the old 1 s loop).
#define PLAYBACK_STEP_HOLD_SETTLE_MS 80
// ... and then until the channel's RF Preview decoder has decoded the lead-in
// (harrypm 2026-12-04: stepping back on the RF Preview showed the lead-in's
// last frames before landing). The decoder runs at about real time, so this
// is about the lead-in's length; the cap covers a decoder that never drains.
#define PLAYBACK_STEP_DECODE_WAIT_MS 2000
// Look-ahead starts only once a landed step has sat this long with nothing
// queued: a held key (a step every 150 ms) keeps stepping without it, since
// each step would cut the look-ahead short and cost a seek instead of a hop.
#define PLAYBACK_STEP_AHEAD_IDLE_MS 250
// A step feeds the RF Preview this far past the playhead, so the frame that
// holds the playhead is complete: the Video panel shows that frame, the one
// the Spectro's window is in (harrypm 2026-12-04: "The lines should match up
// with dropouts"). One PAL frame (40 ms) plus the next field's sync.
#define PLAYBACK_STEP_TAIL_SECONDS 0.045
static bool (*s_decode_busy_query)(int channel, uint64_t epoch, uint64_t through_sample);
static uint64_t (*s_step_ahead_query)(int channel, uint64_t cue_sample, uint32_t rate_hz);
static bool (*s_rf_preview_query)(int channel);

#if LIBFLAC_ENABLED == 1
// libFLAC seek synchronously supplies the exact target slice to write_cb.
static bool gui_playback_seek_attempt(playback_ctx_t *ctx, int channel, uint64_t target) {
    FLAC__StreamDecoder *decoder = channel == 1 ? ctx->decoder_b : ctx->decoder_a;
    if (!decoder) return false;
    if (channel == 1) { ctx->decode_available_b = 0; ctx->decode_pos_b = 0; }
    else { ctx->decode_available_a = 0; ctx->decode_pos_a = 0; }
    if (!FLAC__stream_decoder_seek_absolute(decoder, target)) return false;
    FLAC__StreamDecoderState state = FLAC__stream_decoder_get_state(decoder);
    size_t available = channel == 1 ? ctx->decode_available_b : ctx->decode_available_a;
    return state == FLAC__STREAM_DECODER_SEARCH_FOR_FRAME_SYNC && available > 0;
}

// A provisional endpoint may be too long. Never leave SEEK_ERROR, an empty
// apparent success, or a made-up target cursor behind. Flush retains immutable
// STREAMINFO and avoids re-running metadata callbacks on active UI-owned info.
static bool gui_playback_seek_decoder(playback_ctx_t *ctx, int channel,
                                      uint64_t target, uint64_t start) {
    FLAC__StreamDecoder *decoder = channel == 1 ? ctx->decoder_b : ctx->decoder_a;
    if (!decoder) return false;
    uint64_t previous = atomic_load(channel == 1 ? &ctx->current_sample_b : &ctx->current_sample_a);
    bool empty = channel == 1 ? ctx->decode_available_b == ctx->decode_pos_b : ctx->decode_available_a == ctx->decode_pos_a;
    FLAC__uint64 boundary = 0;
    bool previous_eof = empty && (FLAC__stream_decoder_get_state(decoder) == FLAC__STREAM_DECODER_END_OF_STREAM ||
        (ctx->loaded_key_valid[channel] && FLAC__stream_decoder_get_decode_position(decoder, &boundary) &&
         boundary == ctx->loaded_key[channel].file_size));
    ctx->seek_recovery_failed[channel] = false;
    // Validate the exact target before an optional preroll. Restore the
    // original cursor if either step fails, even if validation left PCM
    // buffered where the decoder was previously at EOF.
    if (gui_playback_seek_attempt(ctx, channel, target) &&
        (start == target || gui_playback_seek_attempt(ctx, channel, start))) return true;
    bool restored = FLAC__stream_decoder_flush(decoder) &&
        gui_playback_seek_attempt(ctx, channel, previous_eof && previous ? previous - 1 : previous);
    if (restored && previous_eof) {
        size_t available = channel == 1 ? ctx->decode_available_b : ctx->decode_available_a;
        // Saved EOF has no buffered samples. Its last real sample must be the
        // sole callback slice, then process exactly to the real endpoint.
        restored = previous > 0 && available == 1;
        if (channel == 1) { ctx->decode_available_b = 0; ctx->decode_pos_b = 0; }
        else { ctx->decode_available_a = 0; ctx->decode_pos_a = 0; }
        restored = restored && FLAC__stream_decoder_process_single(decoder) &&
            FLAC__stream_decoder_get_state(decoder) == FLAC__STREAM_DECODER_END_OF_STREAM;
    }
    if (!restored) {
        if (channel == 1) { ctx->decode_available_b = 0; ctx->decode_pos_b = 0; }
        else { ctx->decode_available_a = 0; ctx->decode_pos_a = 0; }
    }
    ctx->seek_recovery_failed[channel] = !restored;
    return false;
}
#endif
static uint64_t gui_playback_clock_us(void) {
#ifdef _WIN32
    LARGE_INTEGER frequency, counter;
    QueryPerformanceFrequency(&frequency); QueryPerformanceCounter(&counter);
    uint64_t hz = (uint64_t)frequency.QuadPart, ticks = (uint64_t)counter.QuadPart;
    return ticks/hz*1000000u + ticks%hz*1000000u/hz;
#else
    return get_time_us();
#endif
}
static void gui_playback_wait_clock(playback_ctx_t *ctx, uint64_t deadline, void *timer) {
    while (atomic_load(&ctx->running)) {
        uint64_t now = gui_playback_clock_us();
        if (now >= deadline) break;
        uint64_t remain = deadline-now;
        if (remain > 10000) remain = 10000;
#ifdef _WIN32
        if (timer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(remain*10u);
            if (SetWaitableTimer((HANDLE)timer,&due,0,NULL,NULL,FALSE)) {
                WaitForSingleObject((HANDLE)timer,20); continue;
            }
        }
        if (remain > 1500) Sleep((DWORD)(remain/1000u)); else Sleep(0);
#else
        (void)timer;
        struct timespec delay = {0,(long)(remain*1000u)};
        nanosleep(&delay,NULL);
#endif
    }
}
// Bound the hold if the monitor device or GUI can no longer acknowledge EOF.
#define PLAYBACK_LD_LOOP_DRAIN_US UINT64_C(2000000)

static uint_fast64_t gui_playback_next_rf_end_token(void) {
    return (atomic_fetch_add(&s_rf_end_sequence, 1) + 1u) * 2u;
}

static void gui_playback_cancel_rf_end(playback_ctx_t *ctx, int channel) {
    // Advance even when idle, so a producer that sampled pre-pause state
    // cannot publish a pending marker after this control canceled it.
    atomic_store(&ctx->channel_rf_end[channel], gui_playback_next_rf_end_token());
}

static bool gui_playback_transport_paused(const playback_ctx_t *ctx, int channel) {
    return atomic_load(&ctx->state) != PLAYBACK_STATE_PLAYING ||
           atomic_load(&ctx->app->playback_channel_paused[channel]);
}

static bool gui_playback_ld_tail_needed(const playback_ctx_t *ctx, int channel) {
    return (atomic_load(&ctx->ld_video_channels) & (1u << channel)) ||
           atomic_load(&ctx->ld_audio_channel) == channel + 1;
}

static bool gui_playback_hold_ld_loop_tail(playback_ctx_t *ctx, int channel,
                                           uint64_t deadline) {
    if ((atomic_load(&ctx->channel_rf_end[channel]) & 1u) &&
        gui_playback_ld_tail_needed(ctx, channel) &&
        atomic_load(&ctx->channel_loop[channel]) &&
        (gui_playback_clock_us() < deadline ||
         (atomic_load(&ctx->ld_audio_channel) == channel + 1 && gui_audio_ld_tail_pending())))
        return true;
    // A canceled endpoint can mean Pause, rather than an ACK to rewind.
    // Read the current flags after reading the endpoint, before advancing.
    return gui_playback_transport_paused(ctx, channel);
}

#if LIBFLAC_ENABLED == 1
static bool gui_playback_publish_rf_end(playback_ctx_t *ctx, int channel,
                                        bool independent, uint_fast64_t expected) {
    if (gui_playback_transport_paused(ctx, channel)) return false;
    if (expected & 1u) return atomic_load(&ctx->channel_rf_end[channel]) == expected;
    atomic_store(&ctx->channel_rf_end_cursor[channel],
                 gui_extract_playback_stamps_written(independent ? channel : -1));
    uint_fast64_t token = gui_playback_next_rf_end_token() | 1u;
    return atomic_compare_exchange_strong(&ctx->channel_rf_end[channel], &expected, token);
}

static bool gui_playback_start_ld_loop_tail(playback_ctx_t *ctx, int channel,
                                            bool independent, uint_fast64_t expected,
                                            uint64_t *deadline) {
    if (!gui_playback_ld_tail_needed(ctx, channel)) return false;
    if (gui_playback_publish_rf_end(ctx, channel, independent, expected))
        *deadline = gui_playback_clock_us() + PLAYBACK_LD_LOOP_DRAIN_US;
    return true;  // Hold this batch even if a concurrent control canceled publication.
}

static bool gui_playback_same_duration(uint64_t samples_a, uint64_t rate_a,
                                       uint64_t samples_b, uint64_t rate_b) {
    if (!rate_a || !rate_b) return false;
    // A capture or resample can round the same time to different native
    // samples. Allow one sample of the slower clock, including across a
    // whole-second boundary. Scale only the fractional parts to compare.
    uint64_t second_a = samples_a / rate_a, second_b = samples_b / rate_b;
    uint64_t phase_a = samples_a % rate_a * rate_b;
    uint64_t phase_b = samples_b % rate_b * rate_a;
    uint64_t tolerance = rate_a > rate_b ? rate_a : rate_b;
    if (second_a == second_b)
        return (phase_a > phase_b ? phase_a - phase_b : phase_b - phase_a) <= tolerance;
    if (second_a < second_b) {
        uint64_t gap = rate_a * rate_b - phase_a;
        return second_b - second_a == 1u && gap <= tolerance && phase_b <= tolerance - gap;
    }
    uint64_t gap = rate_a * rate_b - phase_b;
    return second_a - second_b == 1u && gap <= tolerance && phase_a <= tolerance - gap;
}
#endif

static void gui_playback_compact_rf_buffer(playback_ctx_t *ctx, int channel) {
    size_t *position = channel ? &ctx->decode_pos_b : &ctx->decode_pos_a;
    if (*position <= ctx->decode_buf_size / 2) return;
    size_t *available = channel ? &ctx->decode_available_b : &ctx->decode_available_a;
    int16_t *buffer = channel ? ctx->decode_buf_b : ctx->decode_buf_a;
    size_t remaining = *available - *position;
    if (remaining) memmove(buffer, buffer + *position, remaining * sizeof(*buffer));
    *available = remaining;
    *position = 0;
}

static int playback_thread_func(void *ctx_ptr) {
    playback_ctx_t *ctx = (playback_ctx_t *)ctx_ptr;
    gui_app_t *app = ctx->app;
    thrd_set_priority(THRD_PRIORITY_CRITICAL);

    fprintf(stderr, "[PLAYBACK] Playback thread started (writing to BUF_CAPTURE_RF)\n");

    // Allocate decode buffers for FLAC output
    int16_t *buf_a = (int16_t *)malloc(RAW_BUFFER_SAMPLES * sizeof(int16_t));
    int16_t *buf_b = (int16_t *)malloc(RAW_BUFFER_SAMPLES * sizeof(int16_t));

    if (!buf_a || !buf_b) {
        fprintf(stderr, "[PLAYBACK] Failed to allocate output buffers\n");
        free(buf_a);
        free(buf_b);
        atomic_store(&ctx->state, PLAYBACK_STATE_STOPPED);
        return -1;
    }

    atomic_store(&app->stream_synced, true);
    uint32_t runtime_rate_hz = (uint32_t)llround(ctx->realtime_sample_rate_hz);
    if (runtime_rate_hz == 0) runtime_rate_hz = PLAYBACK_SAMPLE_RATE * 1000u;
    atomic_store(&app->sample_rate, runtime_rate_hz);

    // Independent mixed-rate mode: each file feeds its own RF FIFO at its
    // own true rate (see gui_playback_commit). The batch axis is the FASTER
    // file's clock (the pacing clock); the slower channel consumes a
    // proportional sample count per batch via the remainder accumulators.
    const bool independent = atomic_load(&app->playback_independent_mode);
    const uint64_t max_rate_hz = runtime_rate_hz;
    uint64_t rate_hz[2] = {(uint64_t)llround(ctx->channel_rate_hz[0]),
                           (uint64_t)llround(ctx->channel_rate_hz[1])};
    uint64_t consume_rem[2] = {0, 0};
    uint64_t ld_loop_drain_deadline[2] = {0, 0};
    bool ld_loop_linked = false;
    bool rf_discontinuity[2] = {false, false};

    uint64_t batch_count = 0;
    uint64_t epochs[2] = {atomic_load(&app->rf_stream_epoch), atomic_load(&app->rf_stream_epoch)};
    const uint32_t raw_silence = encode_raw_sample(0, 0);
    double deadline_us = 0;
    playback_speed_t clock_speed = PLAYBACK_SPEED_MAX;
    void *pace_timer = NULL;
#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    pace_timer = CreateWaitableTimerEx(NULL,NULL,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
#endif

    bool pause_was[2] = {true, true};
    bool rf_was[2] = {false, false};
    while (atomic_load(&ctx->running)) {
        // Paused from Play with an RF Preview on the channel: re-read the
        // playhead as a step (lead-in + tail), so the paused picture is the
        // frame the playhead is in, as the Spectro's window (harrypm
        // 2026-12-04: "The lines should match up with dropouts"); the live
        // picture runs ~0.25 s behind the reader.
        // Also when an RF Preview appears on a paused channel (a panel switched
        // to it, or opened paused at a --seek): it was not fed the paused
        // read and would stay empty until the next step.
        for (int c = 0; c < 2; c++) {
            const bool now_paused = gui_playback_transport_paused(ctx, c);
            const bool rf_now = s_rf_preview_query && s_rf_preview_query(c);
            if (now_paused && rf_now && (!pause_was[c] || !rf_was[c]) &&
                atomic_load(&ctx->channel_total_samples[c]) > 0 &&
                atomic_load(&ctx->pending_seek[c]) == PLAYBACK_NO_SEEK &&
                atomic_load(&ctx->pending_step[c]) == PLAYBACK_NO_SEEK) {
                uint64_t here = atomic_load(&ctx->cue_sample[c]);
                if (here == PLAYBACK_NO_SEEK || !pause_was[c])
                    here = c ? atomic_load(&ctx->current_sample_b) : atomic_load(&ctx->current_sample_a);
                atomic_store(&ctx->pending_step[c], here);
            }
            pause_was[c] = now_paused;
            rf_was[c] = rf_now;
        }
        // Seek while paused previews a preroll. Play always starts at its exact target.
        uint64_t requested_a = atomic_exchange(&ctx->pending_seek[0], PLAYBACK_NO_SEEK);
        bool paused_a = gui_playback_transport_paused(ctx, 0);
        if (!paused_a) atomic_store(&ctx->cue_sample[0], PLAYBACK_NO_SEEK);
        // Field / frame step (gui_playback_step_sample_channel). A seek
        // queued alongside wins. Paused and a short hop forward of the
        // preroll's end: run the preroll on to the new target - no rewind,
        // no discontinuity. Otherwise a seek with the short step lead-in.
        bool step_a = false;
        {
            uint64_t step = atomic_exchange(&ctx->pending_step[0], PLAYBACK_NO_SEEK);
            if (step != PLAYBACK_NO_SEEK && requested_a == PLAYBACK_NO_SEEK) {
                const uint64_t at = atomic_load(&ctx->current_sample_a);
                const uint64_t hop = (uint64_t)(PLAYBACK_STEP_FORWARD_MAX_SECONDS * ctx->channel_rate_hz[0]);
                const uint64_t tail = (uint64_t)(PLAYBACK_STEP_TAIL_SECONDS * ctx->channel_rate_hz[0]);
                // The last step's tail may already be past the new playhead:
                // the decoder has those samples, the preroll runs on from there.
                if (paused_a && step > ctx->backfill_target_a && step + tail > at && step + tail - at <= hop + tail &&
                    !ctx->seek_recovery_failed[0] && !ctx->ahead_dirty[0]) {
                    const uint64_t total = atomic_load(&ctx->channel_total_samples[0]);
                    ctx->backfill_ahead[0] = total && step + tail >= total ? 0 : tail;
                    ctx->backfill_active_a = ctx->backfill_resume_a = true;
                    ctx->step_feed[0] = true;
                    ctx->ahead_want[0] = true;
                    ctx->ahead_idle_since_ms[0] = 0;
                    ctx->backfill_target_a = step;
                    atomic_store(&ctx->cue_sample[0], step);
                    deadline_us = 0;
                    continue;
                }
                requested_a = step;
                step_a = true;
            }
        }
        bool seek_a = requested_a != PLAYBACK_NO_SEEK;
        bool resume_a = !seek_a && ctx->backfill_resume_a && !paused_a;
        if (seek_a || resume_a) {
            uint64_t target = seek_a ? requested_a : ctx->backfill_target_a;
            uint64_t total_a = atomic_load(&ctx->channel_total_samples[0]);
            if (total_a > 0 && target >= total_a) {
                target = total_a - 1;
            }
            bool paused = seek_a && paused_a;
            uint64_t seek_target = target;
#if LIBFLAC_ENABLED == 1
            if (paused) {
                uint64_t window = (uint64_t)((step_a ? PLAYBACK_STEP_PREVIEW_SECONDS
                                                     : PLAYBACK_PREVIEW_WINDOW_SECONDS) * ctx->channel_rate_hz[0]);
                uint64_t cap = (uint64_t)PLAYBACK_PREVIEW_WINDOW_BATCHES * RAW_BUFFER_SAMPLES;
                if (window > cap) window = cap;
                if (window < RAW_BUFFER_SAMPLES) window = RAW_BUFFER_SAMPLES;
                seek_target = target > window ? target - window : 0;
            }
            bool seek_ok;
            if (ctx->input_is_raw[0]) {
                // Raw readers position exactly at the target sample (the raw
                // analogue of the FLAC seek attempt's exact-target slice;
                // totals are exact so no provisional-endpoint validation).
                seek_ok = gui_playback_raw_seek(ctx, 0, seek_target);
                if (seek_ok) {
                    ctx->decode_available_a = 0;
                    ctx->decode_pos_a = 0;
                }
            } else {
                seek_ok = gui_playback_seek_decoder(ctx, 0, target, seek_target);
            }
            if (!seek_ok) {
                fprintf(stderr,"[PLAYBACK] Channel A seek failed at sample %llu\n",(unsigned long long)target);
                if (resume_a || (paused && ctx->seek_recovery_failed[0])) {
                    ctx->backfill_active_a = false;
                    atomic_store(&app->playback_channel_paused[0], true);
                } else if (ctx->seek_recovery_failed[0]) {
                    atomic_store(&ctx->state, PLAYBACK_STATE_PAUSED);
                }
                deadline_us = 0; continue;
            }
#endif
            gui_playback_cancel_rf_end(ctx, 0);
            atomic_store(&ctx->cue_sample[0], paused ? target : PLAYBACK_NO_SEEK);
            atomic_store(&ctx->current_sample_a, seek_target);
            if (seek_a) atomic_fetch_add(&ctx->seek_seq_a, 1);
            ctx->backfill_active_a = ctx->backfill_resume_a = paused;
            ctx->backfill_target_a = target;
            atomic_store(&ctx->step_lead_in[0], paused && step_a);
            ctx->step_feed[0] = paused && step_a;
            // Any paused seek (a step, a click on the timeline, --seek): its
            // picture is the frame the playhead is in, as the Spectro's window.
            ctx->backfill_ahead[0] = paused
                ? (uint64_t)(PLAYBACK_STEP_TAIL_SECONDS * ctx->channel_rate_hz[0]) : 0;
            if (total_a && target + ctx->backfill_ahead[0] >= total_a) ctx->backfill_ahead[0] = 0;
            ctx->ahead_feed[0] = ctx->ahead_dirty[0] = false;
            ctx->ahead_want[0] = paused && step_a;
            ctx->ahead_idle_since_ms[0] = 0;
            epochs[0] = atomic_fetch_add(&app->rf_stream_epoch, 1) + 1;
            atomic_store(&ctx->step_epoch[0], epochs[0]);
            rf_discontinuity[0] = true;
            ld_loop_drain_deadline[0] = 0;
            consume_rem[0] = 0;
            ld_loop_linked = false;
            deadline_us = 0;
            if (!ctx->file_b) {
                atomic_store(&ctx->current_sample, seek_target);
            }
            continue;
        }

        uint64_t requested_b = atomic_exchange(&ctx->pending_seek[1], PLAYBACK_NO_SEEK);
        bool paused_b = gui_playback_transport_paused(ctx, 1);
        if (!paused_b) atomic_store(&ctx->cue_sample[1], PLAYBACK_NO_SEEK);
        // Field / frame step (gui_playback_step_sample_channel). A seek
        // queued alongside wins. Paused and a short hop forward of the
        // preroll's end: run the preroll on to the new target - no rewind,
        // no discontinuity. Otherwise a seek with the short step lead-in.
        bool step_b = false;
        {
            uint64_t step = atomic_exchange(&ctx->pending_step[1], PLAYBACK_NO_SEEK);
            if (step != PLAYBACK_NO_SEEK && requested_b == PLAYBACK_NO_SEEK) {
                const uint64_t at = atomic_load(&ctx->current_sample_b);
                const uint64_t hop = (uint64_t)(PLAYBACK_STEP_FORWARD_MAX_SECONDS * ctx->channel_rate_hz[1]);
                const uint64_t tail = (uint64_t)(PLAYBACK_STEP_TAIL_SECONDS * ctx->channel_rate_hz[1]);
                // The last step's tail may already be past the new playhead:
                // the decoder has those samples, the preroll runs on from there.
                if (paused_b && step > ctx->backfill_target_b && step + tail > at && step + tail - at <= hop + tail &&
                    !ctx->seek_recovery_failed[1] && !ctx->ahead_dirty[1]) {
                    const uint64_t total = atomic_load(&ctx->channel_total_samples[1]);
                    ctx->backfill_ahead[1] = total && step + tail >= total ? 0 : tail;
                    ctx->backfill_active_b = ctx->backfill_resume_b = true;
                    ctx->step_feed[1] = true;
                    ctx->ahead_want[1] = true;
                    ctx->ahead_idle_since_ms[1] = 0;
                    ctx->backfill_target_b = step;
                    atomic_store(&ctx->cue_sample[1], step);
                    deadline_us = 0;
                    continue;
                }
                requested_b = step;
                step_b = true;
            }
        }
        bool seek_b = requested_b != PLAYBACK_NO_SEEK;
        bool resume_b = !seek_b && ctx->backfill_resume_b && !paused_b;
        if (seek_b || resume_b) {
            uint64_t target = seek_b ? requested_b : ctx->backfill_target_b;
            uint64_t total_b = atomic_load(&ctx->channel_total_samples[1]);
            if (total_b > 0 && target >= total_b) {
                target = total_b - 1;
            }
            bool paused = seek_b && paused_b;
            uint64_t seek_target = target;
#if LIBFLAC_ENABLED == 1
            if (paused) {
                uint64_t window = (uint64_t)((step_b ? PLAYBACK_STEP_PREVIEW_SECONDS
                                                     : PLAYBACK_PREVIEW_WINDOW_SECONDS) * ctx->channel_rate_hz[1]);
                uint64_t cap = (uint64_t)PLAYBACK_PREVIEW_WINDOW_BATCHES * RAW_BUFFER_SAMPLES;
                if (window > cap) window = cap;
                if (window < RAW_BUFFER_SAMPLES) window = RAW_BUFFER_SAMPLES;
                seek_target = target > window ? target - window : 0;
            }
            bool seek_ok;
            if (ctx->input_is_raw[1]) {
                seek_ok = gui_playback_raw_seek(ctx, 1, seek_target);
                if (seek_ok) {
                    ctx->decode_available_b = 0;
                    ctx->decode_pos_b = 0;
                }
            } else {
                seek_ok = gui_playback_seek_decoder(ctx, 1, target, seek_target);
            }
            if (!seek_ok) {
                fprintf(stderr,"[PLAYBACK] Channel B seek failed at sample %llu\n",(unsigned long long)target);
                if (resume_b || (paused && ctx->seek_recovery_failed[1])) {
                    ctx->backfill_active_b = false;
                    atomic_store(&app->playback_channel_paused[1], true);
                } else if (ctx->seek_recovery_failed[1]) {
                    atomic_store(&ctx->state, PLAYBACK_STATE_PAUSED);
                }
                deadline_us = 0; continue;
            }
#endif
            gui_playback_cancel_rf_end(ctx, 1);
            atomic_store(&ctx->cue_sample[1], paused ? target : PLAYBACK_NO_SEEK);
            atomic_store(&ctx->current_sample_b, seek_target);
            if (seek_b) atomic_fetch_add(&ctx->seek_seq_b, 1);
            ctx->backfill_active_b = ctx->backfill_resume_b = paused;
            ctx->backfill_target_b = target;
            atomic_store(&ctx->step_lead_in[1], paused && step_b);
            ctx->step_feed[1] = paused && step_b;
            // Any paused seek (a step, a click on the timeline, --seek): its
            // picture is the frame the playhead is in, as the Spectro's window.
            ctx->backfill_ahead[1] = paused
                ? (uint64_t)(PLAYBACK_STEP_TAIL_SECONDS * ctx->channel_rate_hz[1]) : 0;
            if (total_b && target + ctx->backfill_ahead[1] >= total_b) ctx->backfill_ahead[1] = 0;
            ctx->ahead_feed[1] = ctx->ahead_dirty[1] = false;
            ctx->ahead_want[1] = paused && step_b;
            ctx->ahead_idle_since_ms[1] = 0;
            epochs[1] = atomic_fetch_add(&app->rf_stream_epoch, 1) + 1;
            atomic_store(&ctx->step_epoch[1], epochs[1]);
            rf_discontinuity[1] = true;
            ld_loop_drain_deadline[1] = 0;
            consume_rem[1] = 0;
            ld_loop_linked = false;
            deadline_us = 0;
            if (!ctx->file_a) {
                atomic_store(&ctx->current_sample, seek_target);
            }
            continue;
        }

        // A scrub can backfill a paused track while its peer keeps playing.
        // Complete each window independently; a scrub never clears pause.
        if (ctx->backfill_active_a &&
            atomic_load(&ctx->current_sample_a) > ctx->backfill_target_a + ctx->backfill_ahead[0]) {
            ctx->backfill_active_a = false;
            ctx->backfill_ahead[0] = 0;
            ctx->ahead_feed[0] = false;
        }
        if (ctx->backfill_active_b &&
            atomic_load(&ctx->current_sample_b) > ctx->backfill_target_b + ctx->backfill_ahead[1]) {
            ctx->backfill_active_b = false;
            ctx->backfill_ahead[1] = 0;
            ctx->ahead_feed[1] = false;
        }
        for (int c = 0; c < 2; c++) {
            const bool active = c ? ctx->backfill_active_b : ctx->backfill_active_a;
            if (!active && atomic_load(&ctx->step_lead_in[c])) {
                atomic_store(&ctx->step_hold_until_ms[c], get_time_ms() + PLAYBACK_STEP_HOLD_SETTLE_MS);
                atomic_store(&ctx->step_busy_until_ms[c], get_time_ms() + PLAYBACK_STEP_DECODE_WAIT_MS);
                atomic_store(&ctx->step_lead_in[c], false);
            }
        }

        // Look-ahead: a step has landed (its hold is over) and nothing else is
        // queued: run the preroll on past the playhead for the RF Preview
        // workers only. Never near the end of the file (no EOF handling here).
        for (int c = 0; c < 2; c++) {
            const bool active = c ? ctx->backfill_active_b : ctx->backfill_active_a;
            if (!ctx->ahead_want[c] || active) continue;
            if (!gui_playback_transport_paused(ctx, c)) { ctx->ahead_want[c] = false; continue; }
            if (atomic_load(&ctx->pending_step[c]) != PLAYBACK_NO_SEEK ||
                atomic_load(&ctx->pending_seek[c]) != PLAYBACK_NO_SEEK ||
                gui_playback_display_hold_channel(app, c)) { ctx->ahead_idle_since_ms[c] = 0; continue; }
            if (!ctx->ahead_idle_since_ms[c]) ctx->ahead_idle_since_ms[c] = get_time_ms();
            if (get_time_ms() - ctx->ahead_idle_since_ms[c] < PLAYBACK_STEP_AHEAD_IDLE_MS) continue;
            ctx->ahead_idle_since_ms[c] = 0;
            ctx->ahead_want[c] = false;
            const uint64_t cue = atomic_load(&ctx->cue_sample[c]);
            const uint64_t total = atomic_load(&ctx->channel_total_samples[c]);
            const double rate = ctx->channel_rate_hz[c];
            if (!s_step_ahead_query || cue == PLAYBACK_NO_SEEK || !(rate > 0.0)) continue;
            const uint64_t ahead = s_step_ahead_query(c, cue, (uint32_t)rate);
            if (!ahead || (total && cue + ahead + (uint64_t)rate >= total)) continue;
            ctx->backfill_ahead[c] = ahead;
            ctx->ahead_feed[c] = ctx->ahead_dirty[c] = true;
            if (c) ctx->backfill_active_b = true; else ctx->backfill_active_a = true;
            atomic_store(&ctx->step_busy_until_ms[c], 0);   // the step has landed: no hold for this
            if (getenv("MISRC_STEP_TRACE"))
                fprintf(stderr, "[STEP] look-ahead ch=%d playhead=%llu samples=%llu\n", c,
                        (unsigned long long)cue, (unsigned long long)ahead);
        }

#if LIBFLAC_ENABLED == 1
        uint_fast64_t end_token_a = atomic_load(&ctx->channel_rf_end[0]);
        uint_fast64_t end_token_b = atomic_load(&ctx->channel_rf_end[1]);
#endif
        bool paused_output = atomic_load(&ctx->state) == PLAYBACK_STATE_PAUSED;
        bool ch_pause_a = atomic_load(&app->playback_channel_paused[0]);
        bool ch_pause_b = atomic_load(&app->playback_channel_paused[1]);
        const bool scrub_a = ctx->backfill_active_a;
        const bool scrub_b = ctx->backfill_active_b;
        bool channel_a_active = ctx->file_a &&
            (scrub_a || (!paused_output && !ch_pause_a && !ctx->backfill_resume_a));
        bool channel_b_active = ctx->file_b &&
            (scrub_b || (!paused_output && !ch_pause_b && !ctx->backfill_resume_b));
        const bool loop_tail_a = channel_a_active && ld_loop_drain_deadline[0];
        const bool loop_tail_b = channel_b_active && ld_loop_drain_deadline[1];
        const bool hold_tail_a = loop_tail_a &&
            gui_playback_hold_ld_loop_tail(ctx, 0, ld_loop_drain_deadline[0]);
        const bool hold_tail_b = loop_tail_b &&
            gui_playback_hold_ld_loop_tail(ctx, 1, ld_loop_drain_deadline[1]);
        const bool separate = atomic_load(&app->playback_link_separate);
        if (ld_loop_linked && (separate || !atomic_load(&ctx->channel_loop[0]) ||
                               !atomic_load(&ctx->channel_loop[1])))
            ld_loop_linked = false;
        if (hold_tail_a || (ld_loop_linked && hold_tail_b)) channel_a_active = false;
        if (hold_tail_b || (ld_loop_linked && hold_tail_a)) channel_b_active = false;
        if (!channel_a_active && !channel_b_active) {
            deadline_us = 0;
            atomic_store(&app->last_callback_time_ms, get_time_ms());
            thrd_sleep_ms(10);
            continue;
        }

        // Decode more samples if needed
#if LIBFLAC_ENABLED == 1
        // Decode channel A
        while (channel_a_active && ctx->decoder_a && ctx->decode_available_a - ctx->decode_pos_a < RAW_BUFFER_SAMPLES) {
            if (FLAC__stream_decoder_get_state(ctx->decoder_a) == FLAC__STREAM_DECODER_END_OF_STREAM) {
                break;
            }
            if (!FLAC__stream_decoder_process_single(ctx->decoder_a)) {
                break;
            }
        }

        // Raw readers (u8/s8/u16/s16/.lds/WAV): convert bytes straight into
        // the decode buffer; these channels have no libFLAC decoder. Reads
        // stop exactly at the size-derived total (the exact audio span).
        if (channel_a_active && ctx->input_is_raw[0]) {
            while (ctx->decode_available_a - ctx->decode_pos_a < RAW_BUFFER_SAMPLES) {
                size_t space = ctx->decode_buf_size - ctx->decode_available_a;
                size_t got = gui_playback_raw_read(ctx, 0,
                                                   ctx->decode_buf_a + ctx->decode_available_a, space);
                ctx->decode_available_a += got;
                if (got == 0) break;
            }
        }

        // Decode channel B
        while (channel_b_active && ctx->decoder_b && ctx->decode_available_b - ctx->decode_pos_b < RAW_BUFFER_SAMPLES) {
            if (FLAC__stream_decoder_get_state(ctx->decoder_b) == FLAC__STREAM_DECODER_END_OF_STREAM) {
                break;
            }
            if (!FLAC__stream_decoder_process_single(ctx->decoder_b)) {
                break;
            }
        }

        if (channel_b_active && ctx->input_is_raw[1]) {
            while (ctx->decode_available_b - ctx->decode_pos_b < RAW_BUFFER_SAMPLES) {
                size_t space = ctx->decode_buf_size - ctx->decode_available_b;
                size_t got = gui_playback_raw_read(ctx, 1,
                                                   ctx->decode_buf_b + ctx->decode_available_b, space);
                ctx->decode_available_b += got;
                if (got == 0) break;
            }
        }
#endif

        // Calculate how many samples we can output
        size_t avail_a = ctx->decode_available_a - ctx->decode_pos_a;
        size_t avail_b = ctx->decode_available_b - ctx->decode_pos_b;
        size_t samples_to_output = RAW_BUFFER_SAMPLES;

        // Check for EOF on each channel independently and loop each one
#if LIBFLAC_ENABLED == 1
        // Raw channels end when their reader consumed the exact size-derived
        // total; FLAC channels when the decoder reached end-of-stream.
        bool at_end_a = channel_a_active &&
                        ((ctx->input_is_raw[0] && gui_playback_raw_eof(ctx, 0)) ||
                         (ctx->decoder_a != NULL &&
                          FLAC__stream_decoder_get_state(ctx->decoder_a) == FLAC__STREAM_DECODER_END_OF_STREAM));
        bool at_end_b = channel_b_active &&
                        ((ctx->input_is_raw[1] && gui_playback_raw_eof(ctx, 1)) ||
                         (ctx->decoder_b != NULL &&
                          FLAC__stream_decoder_get_state(ctx->decoder_b) == FLAC__STREAM_DECODER_END_OF_STREAM));
        bool eof_a = at_end_a && avail_a == 0;
        bool eof_b = at_end_b && avail_b == 0;

        // End a scrub at EOF without looping it or interrupting its peer.
        if (eof_a && scrub_a) {
            ctx->backfill_active_a = false;
            channel_a_active = eof_a = false;
        }
        if (eof_b && scrub_b) {
            ctx->backfill_active_b = false;
            channel_b_active = eof_b = false;
        }
        // Per-channel loop: each channel honours its own loop flag in BOTH
        // link modes (Synced sets both flags together, so the shared
        // loop_enabled stays in sync; Separate drives them individually).
        bool loop_a = atomic_load(&ctx->channel_loop[0]);
        bool loop_b = atomic_load(&ctx->channel_loop[1]);
        if ((eof_a && !loop_a) || (eof_b && !loop_b)) {
            // A tape that ends pauses ONLY its own channel (DAW per-track
            // transport, both link modes); the other file keeps rolling.
            // Seek/replay stays available via the channel's buttons.
            if (eof_a && !loop_a && gui_playback_publish_rf_end(ctx, 0, independent, end_token_a)) {
                ld_loop_drain_deadline[0] = 0;
                ctx->backfill_active_a = false;
                atomic_store(&app->playback_channel_paused[0], true);
                fprintf(stderr, "[PLAYBACK] CH A end of file (channel pause)\n");
            }
            if (eof_b && !loop_b && gui_playback_publish_rf_end(ctx, 1, independent, end_token_b)) {
                ld_loop_drain_deadline[1] = 0;
                ctx->backfill_active_b = false;
                atomic_store(&app->playback_channel_paused[1], true);
                fprintf(stderr, "[PLAYBACK] CH B end of file (channel pause)\n");
            }
            continue;
        }
        // Rounding a seek or a fractional sample ratio can leave one final
        // batch outstanding for an equal-duration linked peer. Let it publish
        // that batch before either channel rewinds. Different lengths stay
        // independent, even if one channel is draining its tail.
        if (independent && !separate && !scrub_a && !scrub_b &&
            loop_a && loop_b && eof_a != eof_b &&
            at_end_a && at_end_b &&
            (gui_playback_ld_tail_needed(ctx, 0) || gui_playback_ld_tail_needed(ctx, 1)) &&
            gui_playback_same_duration(atomic_load(&ctx->current_sample_a) + avail_a, rate_hz[0],
                                       atomic_load(&ctx->current_sample_b) + avail_b, rate_hz[1])) {
            int peer = eof_a ? 1 : 0;
            uint64_t next = ((uint64_t)RAW_BUFFER_SAMPLES * rate_hz[peer] + consume_rem[peer]) / max_rate_hz;
            if ((eof_a ? avail_b : avail_a) <= next) {
                if (eof_a) channel_a_active = false;
                else channel_b_active = false;
                eof_a = eof_b = false;
            }
        }

        const bool linked_end = !separate && eof_a && eof_b;
        bool new_tail_a = !ld_loop_linked && eof_a && !loop_tail_a &&
            gui_playback_start_ld_loop_tail(ctx, 0, independent, end_token_a, &ld_loop_drain_deadline[0]);
        bool new_tail_b = !ld_loop_linked && eof_b && !loop_tail_b &&
            gui_playback_start_ld_loop_tail(ctx, 1, independent, end_token_b, &ld_loop_drain_deadline[1]);
        if (linked_end && (new_tail_a || new_tail_b)) {
            ld_loop_linked = ld_loop_drain_deadline[0] || ld_loop_drain_deadline[1];
            continue;
        }
        if (new_tail_a) {
            channel_a_active = false;
            eof_a = false;
        }
        if (new_tail_b) {
            channel_b_active = false;
            eof_b = false;
        }
        if (!channel_a_active && !channel_b_active) continue;

        const bool linked_rewind = ld_loop_linked && linked_end;
        if (linked_rewind && (gui_playback_transport_paused(ctx, 0) ||
                              gui_playback_transport_paused(ctx, 1)))
            continue;

        if (eof_a && (linked_rewind || !gui_playback_transport_paused(ctx, 0))) {
            if (loop_tail_a) gui_playback_cancel_rf_end(ctx, 0);
            fprintf(stderr, "[PLAYBACK] Channel A EOF, looping\n");
            bool loop_ok = ctx->input_is_raw[0] ? gui_playback_raw_seek(ctx, 0, 0)
                                                : gui_playback_seek_decoder(ctx, 0, 0, 0);
            if (loop_ok && ctx->input_is_raw[0]) {
                ctx->decode_available_a = 0;
                ctx->decode_pos_a = 0;
            }
            if (!loop_ok) {
                fprintf(stderr,"[PLAYBACK] Channel A loop seek failed\n");
                atomic_store(&ctx->state,PLAYBACK_STATE_PAUSED); continue;
            }
            ld_loop_drain_deadline[0] = 0;
            atomic_store(&ctx->current_sample_a, 0);
            epochs[0] = atomic_fetch_add(&app->rf_stream_epoch, 1) + 1;
            rf_discontinuity[0] = true;
            deadline_us = 0;
        }

        if (eof_b && (linked_rewind || !gui_playback_transport_paused(ctx, 1))) {
            if (loop_tail_b) gui_playback_cancel_rf_end(ctx, 1);
            fprintf(stderr, "[PLAYBACK] Channel B EOF, looping\n");
            bool loop_ok = ctx->input_is_raw[1] ? gui_playback_raw_seek(ctx, 1, 0)
                                                : gui_playback_seek_decoder(ctx, 1, 0, 0);
            if (loop_ok && ctx->input_is_raw[1]) {
                ctx->decode_available_b = 0;
                ctx->decode_pos_b = 0;
            }
            if (!loop_ok) {
                fprintf(stderr,"[PLAYBACK] Channel B loop seek failed\n");
                atomic_store(&ctx->state,PLAYBACK_STATE_PAUSED); continue;
            }
            ld_loop_drain_deadline[1] = 0;
            atomic_store(&ctx->current_sample_b, 0);
            epochs[1] = atomic_fetch_add(&app->rf_stream_epoch, 1) + 1;
            rf_discontinuity[1] = true;
            deadline_us = 0;
        }

        // Begin a linked lap at the same phase on both native clocks.
        if (linked_end) consume_rem[0] = consume_rem[1] = 0;
        // If either channel just looped, continue to refill buffers.
        if (eof_a || eof_b) {
            ld_loop_linked = false;
            continue;
        }
#endif

        const bool live_a = channel_a_active && !scrub_a;
        const bool live_b = channel_b_active && !scrub_b;
        const bool playing_batch = live_a || live_b;
        const bool master_a = live_a || (channel_a_active && !live_b);
        // Limit output to available samples
        if (channel_a_active && avail_a < samples_to_output) {
            samples_to_output = avail_a;
        }
        if (channel_b_active && avail_b < samples_to_output) {
            samples_to_output = avail_b;
        }

        if (samples_to_output == 0) {
            thrd_sleep_ms(1);
            continue;
        }

        //--------------------------------------------------------------------
        // INDEPENDENT mixed-rate batch: per-channel FIFOs, no pairing.
        //--------------------------------------------------------------------
        if (independent) {
            const int ch_active[2] = {channel_a_active, channel_b_active};
            const size_t avail[2] = {avail_a, avail_b};
            for (int ch = 0; ch < 2; ++ch) {
                if (!ch_active[ch]) continue;
                // Samples this channel owes on this max-axis batch:
                // batch_ticks * rate_ch / max_rate, fraction carried over.
                uint64_t num = (uint64_t)RAW_BUFFER_SAMPLES * rate_hz[ch] + consume_rem[ch];
                uint64_t n_ch = num / max_rate_hz;
                consume_rem[ch] = num % max_rate_hz;
                size_t out = (size_t)n_ch;
                if (out > RAW_BUFFER_SAMPLES) out = RAW_BUFFER_SAMPLES;
                if (out > avail[ch]) out = avail[ch];
                if (out == 0) continue;

                int16_t *ch_buf = ch ? buf_b : buf_a;
                if (ch) {
                    memcpy(ch_buf, ctx->decode_buf_b + ctx->decode_pos_b, out * sizeof(int16_t));
                    ctx->decode_pos_b += out;
                } else {
                    memcpy(ch_buf, ctx->decode_buf_a + ctx->decode_pos_a, out * sizeof(int16_t));
                    ctx->decode_pos_a += out;
                }

                gui_playback_compact_rf_buffer(ctx, ch);
                size_t bytes = out * sizeof(int16_t);
                buffer_id_t rf_id = ch ? BUF_CAPTURE_RF_B : BUF_CAPTURE_RF_A;
                void *raw = bufmgr_write_begin(&app->buffers, rf_id, bytes, NULL);
                if (raw) {
                    memcpy(raw, ch_buf, bytes);
                    uint64_t pos = ch ? atomic_load(&ctx->current_sample_b)
                                      : atomic_load(&ctx->current_sample_a);
                    gui_rf_block_info_t info = {
                        .sample_rate_hz = (uint32_t)rate_hz[ch],
                        .start_sample = pos,
                        .epoch = epochs[ch],
                        .discontinuity = rf_discontinuity[ch],
                        .preview_only = ch ? scrub_b : scrub_a,
                        .step_preview = (ch ? scrub_b : scrub_a) && ctx->step_feed[ch],
                        .step_ahead = (ch ? scrub_b : scrub_a) && ctx->ahead_feed[ch],
                    };
                    if (gui_extract_stamp_playback_channel(ch, &info, out)) {
                        bufmgr_write_end(&app->buffers, rf_id, bytes);
                        rf_discontinuity[ch] = false;
                    } else {
                        fprintf(stderr, "[PLAYBACK] RF stamp queue full; CH %c block discarded\n",
                                ch ? 'B' : 'A');
                    }
                } else {
                    fprintf(stderr, "[PLAYBACK] Warning: CH %c RF FIFO full, block dropped\n",
                            ch ? 'B' : 'A');
                }

                if (ch) {
                    atomic_store(&ctx->current_sample_b,
                                 atomic_load(&ctx->current_sample_b) + out);
                } else {
                    atomic_store(&ctx->current_sample_a,
                                 atomic_load(&ctx->current_sample_a) + out);
                }
            }
            if (master_a) {
                atomic_store(&ctx->current_sample, atomic_load(&ctx->current_sample_a));
            } else if (channel_b_active) {
                atomic_store(&ctx->current_sample, atomic_load(&ctx->current_sample_b));
            }
            atomic_store(&app->last_callback_time_ms, get_time_ms());

#if LIBFLAC_ENABLED == 1
            // Position-synced monitor audio (unchanged: follows the playhead)
            if (playing_batch) gui_playback_audio_feed(ctx);
#endif

            batch_count++;

            // Pacing: the batch axis is RAW_BUFFER_SAMPLES ticks of the
            // faster file's clock (the realtime rate).
            playback_speed_t speed = atomic_load(&ctx->speed);
            if (speed == PLAYBACK_SPEED_MAX || !playing_batch) deadline_us = 0;
            else {
                float multiplier = speed_multipliers[speed];
                if (multiplier > 0) {
                    uint64_t now = gui_playback_clock_us();
                    if (!deadline_us || clock_speed != speed || deadline_us+100000.0 < now) deadline_us = (double)now;
                    deadline_us += (double)RAW_BUFFER_SAMPLES*1000000.0/(double)max_rate_hz/multiplier;
                    gui_playback_wait_clock(ctx,(uint64_t)deadline_us,pace_timer);
                }
            }
            clock_speed = speed;
            continue;
        }

        // Fill output buffers
        if (channel_a_active && avail_a > 0) {
            size_t to_copy = (avail_a < samples_to_output) ? avail_a : samples_to_output;
            memcpy(buf_a, ctx->decode_buf_a + ctx->decode_pos_a, to_copy * sizeof(int16_t));
            ctx->decode_pos_a += to_copy;
            // Zero-pad if needed
            if (to_copy < samples_to_output) {
                memset(buf_a + to_copy, 0, (samples_to_output - to_copy) * sizeof(int16_t));
            }
        } else {
            memset(buf_a, 0, samples_to_output * sizeof(int16_t));
        }

        if (channel_b_active && avail_b > 0) {
            size_t to_copy = (avail_b < samples_to_output) ? avail_b : samples_to_output;
            memcpy(buf_b, ctx->decode_buf_b + ctx->decode_pos_b, to_copy * sizeof(int16_t));
            ctx->decode_pos_b += to_copy;
            if (to_copy < samples_to_output) {
                memset(buf_b + to_copy, 0, (samples_to_output - to_copy) * sizeof(int16_t));
            }
        } else {
            memset(buf_b, 0, samples_to_output * sizeof(int16_t));
        }

        if (channel_a_active) gui_playback_compact_rf_buffer(ctx, 0);
        if (channel_b_active) gui_playback_compact_rf_buffer(ctx, 1);

        // Encode decoded samples to raw 32-bit format and write to BUF_CAPTURE_RF
        // The extraction thread will read this, update statistics, display, CVBS, and recording
        uint32_t *raw_buf = (uint32_t *)bufmgr_write_begin(&app->buffers, BUF_CAPTURE_RF,
                                                           RAW_BUFFER_BYTES, NULL);
        if (raw_buf) {
            // Encode int16 samples to raw format
            for (size_t i = 0; i < samples_to_output; i++) {
                raw_buf[i] = encode_raw_sample(buf_a[i], buf_b[i]);
            }
            for (size_t i = samples_to_output; i < RAW_BUFFER_SAMPLES; i++) {
                raw_buf[i] = raw_silence;
            }
            gui_rf_block_info_t info[2] = {
                {.sample_rate_hz = atomic_load(&app->rf_source_rate_hz[0]),
                 .start_sample = atomic_load(&ctx->current_sample_a), .epoch = epochs[0],
                 .discontinuity = channel_a_active && rf_discontinuity[0],
                  .preview_only = scrub_a, .step_preview = scrub_a && ctx->step_feed[0],
                  .step_ahead = scrub_a && ctx->ahead_feed[0]},
                {.sample_rate_hz = atomic_load(&app->rf_source_rate_hz[1]),
                 .start_sample = atomic_load(&ctx->current_sample_b), .epoch = epochs[1],
                 .discontinuity = channel_b_active && rf_discontinuity[1],
                  .preview_only = scrub_b, .step_preview = scrub_b && ctx->step_feed[1],
                  .step_ahead = scrub_b && ctx->ahead_feed[1]}
            };
            size_t counts[2] = {channel_a_active ? samples_to_output : 0,
                                channel_b_active ? samples_to_output : 0};
            if (gui_extract_stamp_playback(info, counts)) {
                bufmgr_write_end(&app->buffers, BUF_CAPTURE_RF, RAW_BUFFER_BYTES);
                if (counts[0]) rf_discontinuity[0] = false;
                if (counts[1]) rf_discontinuity[1] = false;
            } else {
                fprintf(stderr, "[PLAYBACK] RF stamp queue full; uncommitted block discarded\n");
            }
        } else {
            // Buffer full - this shouldn't happen often with proper sizing
            // The extraction thread may be slow or not running
            fprintf(stderr, "[PLAYBACK] Warning: BUF_CAPTURE_RF full, frame dropped\n");
        }

        // Update playback position (extraction thread updates total_samples, etc.)
        // Keep the endpoint visible until an actual loop seek resets it. A
        // newly published length must not turn an EOF position into zero.
        if (channel_a_active) {
            uint64_t next_a = atomic_load(&ctx->current_sample_a) + (uint64_t)samples_to_output;
            atomic_store(&ctx->current_sample_a, next_a);
        }
        if (channel_b_active) {
            uint64_t next_b = atomic_load(&ctx->current_sample_b) + (uint64_t)samples_to_output;
            atomic_store(&ctx->current_sample_b, next_b);
        }
        if (master_a) {
            atomic_store(&ctx->current_sample, atomic_load(&ctx->current_sample_a));
        } else if (channel_b_active) {
            atomic_store(&ctx->current_sample, atomic_load(&ctx->current_sample_b));
        } else {
            atomic_fetch_add(&ctx->current_sample, samples_to_output);
        }
        atomic_store(&app->last_callback_time_ms, get_time_ms());

#if LIBFLAC_ENABLED == 1
        // Position-synced monitor audio (the drag-and-drop source): follows
        // the playhead through seeks/loops/speed changes; a jump flushes the
        // monitor queue (see the drag-and-drop section above).
        if (playing_batch) gui_playback_audio_feed(ctx);
#endif

        batch_count++;

        // Accumulate an absolute source-sample clock. A fractional millisecond
        // block (80 MHz) retains its duration; speed/pause/seek changes re-anchor.
        playback_speed_t speed = atomic_load(&ctx->speed);
        if (speed == PLAYBACK_SPEED_MAX || !playing_batch) deadline_us = 0;
        else {
            float multiplier = speed_multipliers[speed];
            if (multiplier > 0) {
                uint64_t now = gui_playback_clock_us();
                if (!deadline_us || clock_speed != speed || deadline_us+100000.0 < now) deadline_us = (double)now;
                deadline_us += (double)samples_to_output*1000000.0/ctx->realtime_sample_rate_hz/multiplier;
                gui_playback_wait_clock(ctx,(uint64_t)deadline_us,pace_timer);
            }
        }
        clock_speed = speed;
    }

    fprintf(stderr, "[PLAYBACK] Playback thread exiting after %llu batches\n",
            (unsigned long long)batch_count);

#ifdef _WIN32
    if (pace_timer) CloseHandle((HANDLE)pace_timer);
#endif
    free(buf_a);
    free(buf_b);

    return 0;
}

//-----------------------------------------------------------------------------
// Public API
//-----------------------------------------------------------------------------

static void gui_playback_update_length(playback_ctx_t *ctx) {
    ctx->total_samples = ctx->info_a.total_samples;
    if (ctx->info_b.total_samples > ctx->total_samples) {
        ctx->total_samples = ctx->info_b.total_samples;
    }
    ctx->total_duration_seconds = ctx->realtime_sample_rate_hz > 0.0
        ? (double)ctx->total_samples / ctx->realtime_sample_rate_hz : 0.0;
}

static void gui_playback_finish_index(void) {
    if (!s_playback_index.pending) return;
    atomic_store(&s_playback_index.cancel, true);
    thrd_join(s_playback_index.thread, NULL);
    s_playback_index.pending = false;
    s_playback_index.owner = NULL;
    for (int channel = 0; channel < 2; ++channel) {
        atomic_store(&s_playback_index.bytes_scanned[channel], 0);
        atomic_store(&s_playback_index.total_bytes[channel], 0);
        atomic_store(&s_playback_index.queued[channel], false);
        atomic_store(&s_playback_index.waiting[channel], false);
    }
}

static void gui_playback_poll_index(void) {
#if LIBFLAC_ENABLED == 1
    if (!s_playback_index.pending) return;
    // Observe completion before results so the final channel cannot finish
    // between the loop and join and lose its last publication.
    bool finished = atomic_load(&s_playback_index.done);
    for (int channel = 0; channel < 2; ++channel) {
        if (!s_playback_index.requested[channel] || s_playback_index.published[channel] ||
            !atomic_load(&s_playback_index.channel_done[channel])) continue;
        s_playback_index.published[channel] = true;
        uint64_t samples = s_playback_index.samples[channel];
        if (s_playback_index.owner == s_playback && !atomic_load(&s_playback_index.cancel)) {
            playback_file_info_t *info = channel == 1 ? &s_playback->info_b : &s_playback->info_a;
            info->total_samples = samples;
            info->duration_seconds = samples / s_playback->channel_rate_hz[channel];
            info->length_verification_failed = samples == 0;
            info->length_provisional = false;
            atomic_store(&s_playback->channel_total_samples[channel], samples);
            gui_playback_update_length(s_playback);
            fprintf(stderr, "[PLAYBACK] Channel %c length ready: %" PRIu64 " samples (%.2f sec)\n",
                    channel == 1 ? 'B' : 'A', samples, info->duration_seconds);
        }
    }
    if (finished) {
        thrd_join(s_playback_index.thread, NULL);
        s_playback_index.pending = false;
        s_playback_index.owner = NULL;
    }
#endif
}

#if LIBFLAC_ENABLED == 1
static int gui_playback_index_thread(void *unused) {
    (void)unused;
#if defined(_WIN32) || defined(_WIN64)
    // Windows background mode also lowers this reader's I/O and memory priority.
    if (!SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN)) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }
#elif defined(__APPLE__)
    (void)pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#elif defined(__linux__)
    (void)thrd_set_nice_target(10);
#endif
    playback_ctx_t *ctx = s_playback_index.owner;
    playback_scan_pressure_t pressure = {.scan_buffers = &ctx->app->buffers, .state = &ctx->state};
    double raw_rate = fmax(ctx->channel_rate_hz[0], ctx->channel_rate_hz[1]);
    pressure.bytes_per_second[0] = raw_rate > 0.0 ? (uint64_t)(raw_rate * 4.0) : 0;
    for (int channel = 0; channel < 2; ++channel)
        pressure.bytes_per_second[channel + 1] = ctx->channel_rate_hz[channel] > 0.0
            ? (uint64_t)(ctx->channel_rate_hz[channel] * 2.0) : 0;
    for (int channel = 0; channel < 2; ++channel) {
        if (!s_playback_index.requested[channel]) continue;
        atomic_store(&s_playback_index.queued[channel], false);
        uint64_t offset = 0, size = 0, samples = 0;
        gui_playback_length_cache_key_t before, after;
        playback_scan_observer_t observer = {
            .bytes_scanned = &s_playback_index.bytes_scanned[channel],
            .waiting = &s_playback_index.waiting[channel], .pressure = &pressure,
            .expected_key = &ctx->loaded_key[channel],
            .held_source_file = channel == 1 ? ctx->file_b : ctx->file_a};
        if (!atomic_load(&s_playback_index.cancel) &&
            ctx->loaded_key_valid[channel] &&
            gui_playback_length_cache_matches_open_file(observer.held_source_file, observer.expected_key) &&
            gui_playback_length_cache_snapshot(s_playback_index.info[channel].filepath, &before) &&
            gui_playback_length_cache_keys_equal(&before, observer.expected_key) &&
            gui_playback_find_audio_offset_and_size(s_playback_index.info[channel].filepath, &offset, &size) &&
            size > offset) {
            atomic_store(&s_playback_index.total_bytes[channel], size - offset);
            if (gui_playback_scan_samples(s_playback_index.info[channel].filepath, offset,
                                      s_playback_index.aux[channel].min_frame_size,
                                      s_playback_index.aux[channel].max_frame_size, &samples,
                                      &s_playback_index.cancel, true, &observer) &&
                !atomic_load(&s_playback_index.cancel) &&
                gui_playback_length_cache_matches_open_file(observer.held_source_file, observer.expected_key) &&
                gui_playback_length_cache_snapshot(s_playback_index.info[channel].filepath, &after) &&
                gui_playback_length_cache_keys_equal(&after, observer.expected_key) &&
                gui_playback_length_cache_keys_equal(&before, &after)) {
                s_playback_index.samples[channel] = samples;
                if (!atomic_load(&s_playback_index.cancel))
                    (void)gui_playback_length_cache_store(&after, samples);
            }
        }
        if (s_playback_index.samples[channel] == 0 && !atomic_load(&s_playback_index.cancel)) {
            fprintf(stderr, "[PLAYBACK] Channel %c length unavailable; continuing playback\n",
                    channel == 1 ? 'B' : 'A');
        }
        atomic_store(&s_playback_index.channel_done[channel], true);
    }
    atomic_store(&s_playback_index.done, true);
    return 0;
}
#endif

static void gui_playback_start_index(playback_ctx_t *ctx) {
#if LIBFLAC_ENABLED == 1
    s_playback_index.info[0] = ctx->info_a;
    s_playback_index.info[1] = ctx->info_b;
    s_playback_index.aux[0] = ctx->stream_a;
    s_playback_index.aux[1] = ctx->stream_b;
    bool needed = false;
    for (int channel = 0; channel < 2; ++channel) {
        s_playback_index.requested[channel] = s_playback_index.info[channel].valid &&
                                             (s_playback_index.info[channel].total_samples == 0 ||
                                              s_playback_index.info[channel].length_provisional) &&
                                             ctx->loaded_key_valid[channel];
        needed = needed || s_playback_index.requested[channel];
        s_playback_index.published[channel] = false;
        s_playback_index.samples[channel] = 0;
        atomic_store(&s_playback_index.channel_done[channel], false);
        atomic_store(&s_playback_index.bytes_scanned[channel], 0);
        atomic_store(&s_playback_index.total_bytes[channel], 0);
        atomic_store(&s_playback_index.queued[channel], s_playback_index.requested[channel]);
        atomic_store(&s_playback_index.waiting[channel], false);
    }
    if (!needed) return;
    s_playback_index.owner = ctx;
    atomic_store(&s_playback_index.cancel, false);
    atomic_store(&s_playback_index.done, false);
    if (thrd_create(&s_playback_index.thread, gui_playback_index_thread, NULL) == thrd_success) {
        s_playback_index.pending = true;
    } else {
        s_playback_index.owner = NULL;
        for (int channel = 0; channel < 2; ++channel) {
            playback_file_info_t *info = channel == 1 ? &ctx->info_b : &ctx->info_a;
            if (!info->length_provisional) continue;
            info->total_samples = 0; info->duration_seconds = 0;
            info->length_provisional = false; info->length_verification_failed = true;
            atomic_store(&ctx->channel_total_samples[channel], 0);
        }
        gui_playback_update_length(ctx);
        fprintf(stderr, "[PLAYBACK] Length reader unavailable; continuing with unknown length\n");
    }
#else
    (void)ctx;
#endif
}

static void gui_playback_release_context(playback_ctx_t *ctx) {
    if (!ctx) return;
#if LIBFLAC_ENABLED == 1
    if (ctx->decoder_a) {
        FLAC__stream_decoder_finish(ctx->decoder_a);
        FLAC__stream_decoder_delete(ctx->decoder_a);
        ctx->decoder_a = NULL;
    }
    if (ctx->decoder_b) {
        FLAC__stream_decoder_finish(ctx->decoder_b);
        FLAC__stream_decoder_delete(ctx->decoder_b);
        ctx->decoder_b = NULL;
    }
    // Drag-and-drop audio source (NULL when none was set/loaded)
    gui_playback_audio_destroy(&ctx->audio);
#endif
    if (ctx->file_a && !ctx->decoder_owns_file_a) fclose(ctx->file_a);
    if (ctx->file_b && !ctx->decoder_owns_file_b) fclose(ctx->file_b);
    ctx->file_a = NULL; ctx->file_b = NULL;
    free(ctx->decode_buf_a); free(ctx->decode_buf_b);
    ctx->decode_buf_a = NULL; ctx->decode_buf_b = NULL;
    // Raw-reader + Ogg-remux session state: the FILE handles were closed above
    // via file_a/file_b. Drop the reader state and unlink any session temp
    // remux (decode_path equals the original path for every on-disk format,
    // so nothing is removed for FLAC/raw channels).
    for (int ch = 0; ch < 2; ch++) {
        if (ctx->decode_path_temp[ch] && ctx->decode_path[ch][0]) {
            file_remove_utf8(ctx->decode_path[ch]);
        }
        ctx->decode_path[ch][0] = '\0';
        ctx->decode_path_temp[ch] = false;
        ctx->input_is_raw[ch] = false;
        ctx->input_format[ch] = PLAYBACK_INPUT_FLAC;
        ctx->conv16_state[ch] = PLAYBACK_CONV16_PENDING;
        memset(&ctx->raw[ch], 0, sizeof(ctx->raw[ch]));
    }
    atomic_store(&ctx->running, false);
    atomic_store(&ctx->state, PLAYBACK_STATE_STOPPED);
}

static void gui_playback_retire_context(void) {
    gui_playback_finish_index();
#if LIBFLAC_ENABLED == 1
    // Analysis workers retain private decoder resources and immutable session
    // snapshots; join before releasing the active playback context.
    gui_playback_analysis_shutdown(&s_analysis[0]);
    gui_playback_analysis_shutdown(&s_analysis[1]);
    gui_playback_rawwin_shutdown_all();
#endif
    gui_playback_release_context(s_playback);
    if (s_playback != &s_idle_playback) {
        // Keep stopped timeline metadata, but release the loaded context itself.
        s_idle_playback = *s_playback;
        free(s_playback);
        s_playback = &s_idle_playback;
    }
}

#if LIBFLAC_ENABLED == 1
static bool gui_playback_loaded_file_matches(playback_ctx_t *ctx, int channel) {
    playback_file_info_t *info = channel == 1 ? &ctx->info_b : &ctx->info_a;
    FILE *file = channel == 1 ? ctx->file_b : ctx->file_a;
    gui_playback_length_cache_key_t path_key;
    if (!file) return false;
    // Length is optional: unavailable keys/path fingerprints disable cache or
    // the index, but must not prevent a usable already-open decoder playing.
    if (!ctx->loaded_key_valid[channel]) return true;
    if (!gui_playback_length_cache_matches_open_file(file, &ctx->loaded_key[channel])) return false;
    // Identity is checked in the DECODE domain (the Ogg-FLAC session remux),
    // which is what the loaded key was fingerprinted from; every on-disk
    // native format keeps decode_path == the info filepath, so behavior is
    // unchanged for FLAC/raw channels.
    const char *decode = ctx->decode_path[channel][0] ? ctx->decode_path[channel] : info->filepath;
    if (!gui_playback_length_cache_snapshot(decode, &path_key)) return true;
    return gui_playback_length_cache_keys_equal(&path_key, &ctx->loaded_key[channel]);
}
#endif

// The three channel-preparation helpers are libFLAC-only as a block:
// open_native_flac drives the FLAC decoder API and the guarded ctx members
// (decoder_a/b, io_a/b), prepare_ogg remuxes through it (the Ogg header
// model also lives in the guarded region above), and prepare_raw's reader
// (gui_playback_raw_open) is defined inside that same guarded region.
// gui_playback_prepare() below rejects startup entirely when
// LIBFLAC_ENABLED != 1, so none of this is reachable without libFLAC;
// keeping the block unguarded broke the dep-less build (CI optional-dep
// guard, 2026-10-19).
#if LIBFLAC_ENABLED == 1
// Open + init the libFLAC decoder for one channel against a native FLAC path
// (the original file, or the Ogg-FLAC session remux): the IO layer stages the
// STREAMINFO patch, and the metadata pass fills the file info header fields.
// Identical operation order to the previous inline prepare path.
static bool gui_playback_open_native_flac(playback_ctx_t *ctx, int channel, const char *path,
                                          const atomic_bool *cancel, char *err, size_t err_len) {
    bool channel_b = channel == 1;
    FILE **file = channel_b ? &ctx->file_b : &ctx->file_a;
    FLAC__StreamDecoder **decoder = channel_b ? &ctx->decoder_b : &ctx->decoder_a;
    playback_io_t *io = channel_b ? &ctx->io_b : &ctx->io_a;
    playback_file_info_t *info = channel_b ? &ctx->info_b : &ctx->info_a;
    playback_streaminfo_aux_t *stream = channel_b ? &ctx->stream_b : &ctx->stream_a;
    gui_playback_length_cache_key_t *loaded_key = &ctx->loaded_key[channel];
    bool *loaded_key_valid = &ctx->loaded_key_valid[channel];

    if (err && err_len) err[0] = '\0';
    *file = file_open_read_utf8(path);
    if (!*file) {
        snprintf(err, err_len, "open failed: %s", path);
        return false;
    }
    if (gui_playback_length_cache_snapshot(path, loaded_key)) {
        if (!gui_playback_length_cache_matches_open_file(*file, loaded_key)) {
            snprintf(err, err_len, "file changed while loading: %s", path);
            return false;
        }
        *loaded_key_valid = true;
    }

    *decoder = FLAC__stream_decoder_new();
    if (!*decoder) {
        snprintf(err, err_len, "failed to create the decoder");
        return false;
    }

    FLAC__stream_decoder_set_md5_checking(*decoder, false);
    FLAC__stream_decoder_set_metadata_respond(*decoder, FLAC__METADATA_TYPE_VORBIS_COMMENT);

    // Unknown STREAMINFO total removes finalized RF/provisional endpoint
    // clamps while the UI independently tracks the resolved true length.
    gui_playback_io_reset(io, *file, ctx, PLAYBACK_IO_SI_TOTAL_MOD);
    io->cancel = cancel;
    FLAC__StreamDecoderInitStatus status = FLAC__stream_decoder_init_stream(
        *decoder,
        gui_playback_io_read_cb,
        gui_playback_io_seek_cb,
        gui_playback_io_tell_cb,
        gui_playback_io_length_cb,
        gui_playback_io_eof_cb,
        channel_b ? decoder_io_write_cb_b : decoder_io_write_cb_a,
        channel_b ? decoder_io_metadata_cb_b : decoder_io_metadata_cb_a,
        decoder_error_cb,
        io
    );

    if (status != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        snprintf(err, err_len, "failed to init decoder: %s",
                 FLAC__StreamDecoderInitStatusString[status]);
        return false;
    }

    // Process metadata to get file info
    if (!FLAC__stream_decoder_process_until_end_of_metadata(*decoder) || !info->valid) {
        snprintf(err, err_len, "not a valid FLAC stream (unreadable metadata)");
        return false;
    }
    if (stream->channels != 1) {
        snprintf(err, err_len, "FLAC has %u channels (expected mono)", stream->channels);
        return false;
    }
    // An unfinalized capture may still have only the generated name.
    uint32_t hifi_rate = gui_playback_hifi_rf_filename_rate(path, "flac");
    if (info->bits_per_sample == 16 && hifi_rate && info->sample_rate == hifi_rate / 1000u) {
        ctx->conv16_state[channel] = PLAYBACK_CONV16_SHIFT4;
    }
    if (cancel && atomic_load(cancel)) {
        snprintf(err, err_len, "cancelled");
        return false;
    }
    return true;
}

// Raw / WAV / .lds channel preparation: open the sample reader and publish
// its resolved metadata (rate, exact total). No libFLAC decoder exists for
// this channel; the playback thread's raw branches drive the reader.
static bool gui_playback_prepare_raw(playback_ctx_t *ctx, int channel, const char *filepath,
                                     playback_input_format_t fmt, char *err, size_t err_len) {
    playback_raw_reader_t *r = &ctx->raw[channel];
    playback_file_info_t *info = channel ? &ctx->info_b : &ctx->info_a;
    if (err && err_len) err[0] = '\0';
    if (!gui_playback_raw_open(r, info, filepath, fmt, err, err_len)) {
        if (err && err[0]) {
            snprintf(info->error, sizeof(info->error), "%s", err);
        }
        return false;
    }
    if (channel) ctx->file_b = r->file;
    else ctx->file_a = r->file;
    ctx->input_is_raw[channel] = true;
    if (r->hifi_rf_pcm16) ctx->conv16_state[channel] = PLAYBACK_CONV16_SHIFT4;
    ctx->channel_rate_hz[channel] = info->real_sample_rate_hz;
    fprintf(stderr,
            "[PLAYBACK] File %c (%s): header rate=%u Hz, %u-bit, total=%" PRIu64
            " (real_rate=%.0fHz, %.2f sec)\n",
            channel ? 'B' : 'A', gui_playback_input_format_name(fmt),
            info->sample_rate, info->bits_per_sample, info->total_samples,
            info->real_sample_rate_hz, info->duration_seconds);
    return true;
}

// Ogg FLAC channel preparation: remux the whole file into a session temp
// native FLAC, then run the ordinary native-FLAC open path on the temp (the
// existing machinery - IO-layer seeks, the length resolution, the paused
// analysis decoders - then works on it unchanged). The temp path is
// registered BEFORE the remux writes, so any failure path unlinks the
// partial file on release; the exact length is the copied-frame sum (the
// last-page granule only cross-checks - it describes the source, the sum
// describes exactly what the temp holds).
static bool gui_playback_prepare_ogg(playback_ctx_t *ctx, int channel, const char *filepath,
                                     const atomic_bool *cancel, char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    playback_ogg_header_t h;
    if (!gui_playback_ogg_read_header(filepath, &h, err, err_len)) {
        return false;
    }
    bool ok = false;
    uint64_t file_size = 0;
    uint64_t granule = 0;
    uint64_t sum = 0;
    do {
        if (!gui_playback_stat_file_size(filepath, &file_size)) {
            snprintf(err, err_len, "stat failed: %s", filepath);
            break;
        }
        bool have_granule = gui_playback_ogg_last_granule(filepath, &h, file_size, &granule);
        if (!gui_playback_temp_path(ctx->decode_path[channel],
                                    sizeof(ctx->decode_path[channel]), channel)) {
            snprintf(err, err_len, "cannot build a temp path for the Ogg FLAC remux");
            break;
        }
        ctx->decode_path_temp[channel] = true;
        if (!gui_playback_ogg_remux(filepath, file_size, &h, ctx->decode_path[channel],
                                   cancel, &sum, err, err_len)) {
            break;
        }
        if (have_granule && granule != sum) {
            fprintf(stderr,
                    "[PLAYBACK] Ogg FLAC: last-page granule (%" PRIu64
                    ") differs from the copied frames (%" PRIu64 " samples); using the copied frames\n",
                    granule, sum);
        }
        if (!gui_playback_open_native_flac(ctx, channel, ctx->decode_path[channel],
                                           cancel, err, err_len)) {
            break;
        }
        playback_file_info_t *info = channel ? &ctx->info_b : &ctx->info_a;
        info->format = PLAYBACK_INPUT_OGG_FLAC;
        info->total_samples = sum;  // the remux is the authority (its STREAMINFO
                                    // total already holds the sum when it fits)
        double real_rate = gui_playback_resolve_real_rate_hz(
            filepath, info->sample_rate, h.has_tags ? &h.tags : NULL);
        info->real_sample_rate_hz = real_rate > 0.0 ? real_rate : 0.0;
        info->duration_seconds = info->real_sample_rate_hz > 0.0
            ? (double)sum / info->real_sample_rate_hz : 0.0;
        ctx->channel_rate_hz[channel] = info->real_sample_rate_hz;
        fprintf(stderr,
                "[PLAYBACK] File %c (Ogg FLAC remux): header rate=%u Hz, %u-bit, total=%" PRIu64
                " (real_rate=%.0fHz, %.2f sec)\n",
                channel ? 'B' : 'A', info->sample_rate, info->bits_per_sample, sum,
                info->real_sample_rate_hz, info->duration_seconds);
        ok = true;
    } while (0);
    gui_playback_ogg_header_cleanup(&h);
    return ok;
}
#endif // LIBFLAC_ENABLED

static int gui_playback_prepare(playback_ctx_t *ctx, const char *audio_path,
                                const char *file_a, const char *file_b,
                                const atomic_bool *cancel) {
    if (!ctx || (!file_a && !file_b) || (cancel && atomic_load(cancel))) return -1;
#if LIBFLAC_ENABLED != 1
    (void)audio_path;
    return -1;
#else
    fprintf(stderr, "[PLAYBACK] Starting playback\n");
    if (file_a) fprintf(stderr, "[PLAYBACK]   Channel A: %s\n", file_a);
    if (file_b) fprintf(stderr, "[PLAYBACK]   Channel B: %s\n", file_b);

    if ((file_a && strlen(file_a) >= sizeof(ctx->info_a.filepath)) ||
        (file_b && strlen(file_b) >= sizeof(ctx->info_b.filepath))) return -1;

    // Allocate decode buffers (larger than output buffer to allow streaming)
    ctx->decode_buf_size = PLAYBACK_BUFFER_SIZE * 8;
    ctx->decode_buf_a = (int16_t *)malloc(ctx->decode_buf_size * sizeof(int16_t));
    ctx->decode_buf_b = (int16_t *)malloc(ctx->decode_buf_size * sizeof(int16_t));

    if (!ctx->decode_buf_a || !ctx->decode_buf_b) {
        fprintf(stderr, "[PLAYBACK] Failed to allocate decode buffers\n");
        return -1;
    }

    // Open and initialize the per-channel readers/decoders
    if (file_a) {
        if (file_a != ctx->info_a.filepath)
            snprintf(ctx->info_a.filepath, sizeof(ctx->info_a.filepath), "%s", file_a);

        // Sniff the container (content first, then the raw extensions):
        // native FLAC keeps the libFLAC path verbatim; Ogg FLAC remuxes to a
        // session temp native FLAC; the raw formats open the sample readers
        // with no decoder at all. Unsupported containers fail with the
        // sniffer's specific message instead of a FLAC parse failure.
        char open_err[192] = {0};
        playback_input_format_t fmt = PLAYBACK_INPUT_FLAC;
        uint8_t magic[4] = {0};
        if (!gui_playback_sniff_format(file_a, &fmt, magic, open_err, sizeof(open_err))) {
            fprintf(stderr, "[PLAYBACK] Channel A rejected: %s (%s)\n", open_err, file_a);
            snprintf(ctx->info_a.error, sizeof(ctx->info_a.error), "%s", open_err);
            return -1;
        }
        ctx->input_format[0] = (int)fmt;
        ctx->info_a.format = (int)fmt;
        snprintf(ctx->decode_path[0], sizeof(ctx->decode_path[0]), "%s", file_a);

        if (fmt == PLAYBACK_INPUT_OGG_FLAC) {
            if (!gui_playback_prepare_ogg(ctx, 0, file_a, cancel, open_err, sizeof(open_err))) {
                fprintf(stderr, "[PLAYBACK] Channel A (Ogg FLAC): %s (%s)\n", open_err, file_a);
                snprintf(ctx->info_a.error, sizeof(ctx->info_a.error), "%s", open_err);
                return -1;
            }
        } else if (fmt != PLAYBACK_INPUT_FLAC) {
            if (!gui_playback_prepare_raw(ctx, 0, file_a, fmt, open_err, sizeof(open_err))) {
                fprintf(stderr, "[PLAYBACK] Channel A (%s): %s (%s)\n",
                        gui_playback_input_format_name(fmt), open_err, file_a);
                snprintf(ctx->info_a.error, sizeof(ctx->info_a.error), "%s", open_err);
                return -1;
            }
        } else {
            // Native FLAC (fLaC magic): the original decoder path, unchanged
            // behavior through the shared open helper + length resolution.
            if (!gui_playback_open_native_flac(ctx, 0, file_a, cancel, open_err, sizeof(open_err))) {
                fprintf(stderr, "[PLAYBACK] Channel A: %s (%s)\n", open_err, file_a);
                snprintf(ctx->info_a.error, sizeof(ctx->info_a.error), "%s", open_err);
                return -1;
            }
            if (cancel && atomic_load(cancel)) return -1;
            ctx->channel_rate_hz[0] = gui_playback_apply_resolved_file_info(
                &ctx->info_a, &ctx->stream_a, "File A", cancel,
                ctx->loaded_key_valid[0] ? &ctx->loaded_key[0] : NULL, ctx->file_a);
        }
    }

    if (cancel && atomic_load(cancel)) return -1;

    if (file_b) {
        if (file_b != ctx->info_b.filepath)
            snprintf(ctx->info_b.filepath, sizeof(ctx->info_b.filepath), "%s", file_b);

        char open_err[192] = {0};
        playback_input_format_t fmt = PLAYBACK_INPUT_FLAC;
        uint8_t magic[4] = {0};
        if (!gui_playback_sniff_format(file_b, &fmt, magic, open_err, sizeof(open_err))) {
            fprintf(stderr, "[PLAYBACK] Channel B rejected: %s (%s)\n", open_err, file_b);
            snprintf(ctx->info_b.error, sizeof(ctx->info_b.error), "%s", open_err);
            return -1;
        }
        ctx->input_format[1] = (int)fmt;
        ctx->info_b.format = (int)fmt;
        snprintf(ctx->decode_path[1], sizeof(ctx->decode_path[1]), "%s", file_b);

        if (fmt == PLAYBACK_INPUT_OGG_FLAC) {
            if (!gui_playback_prepare_ogg(ctx, 1, file_b, cancel, open_err, sizeof(open_err))) {
                fprintf(stderr, "[PLAYBACK] Channel B (Ogg FLAC): %s (%s)\n", open_err, file_b);
                snprintf(ctx->info_b.error, sizeof(ctx->info_b.error), "%s", open_err);
                return -1;
            }
        } else if (fmt != PLAYBACK_INPUT_FLAC) {
            if (!gui_playback_prepare_raw(ctx, 1, file_b, fmt, open_err, sizeof(open_err))) {
                fprintf(stderr, "[PLAYBACK] Channel B (%s): %s (%s)\n",
                        gui_playback_input_format_name(fmt), open_err, file_b);
                snprintf(ctx->info_b.error, sizeof(ctx->info_b.error), "%s", open_err);
                return -1;
            }
        } else {
            if (!gui_playback_open_native_flac(ctx, 1, file_b, cancel, open_err, sizeof(open_err))) {
                fprintf(stderr, "[PLAYBACK] Channel B: %s (%s)\n", open_err, file_b);
                snprintf(ctx->info_b.error, sizeof(ctx->info_b.error), "%s", open_err);
                return -1;
            }
            if (cancel && atomic_load(cancel)) return -1;
            ctx->channel_rate_hz[1] = gui_playback_apply_resolved_file_info(
                &ctx->info_b, &ctx->stream_b, "File B", cancel,
                ctx->loaded_key_valid[1] ? &ctx->loaded_key[1] : NULL, ctx->file_b);
        }
    }

    // Drag-and-drop audio source (settings.playback_audio_file): opened
    // off-thread with the channels. A failure is non-fatal (playback works
    // without the monitor audio); the error names the file + reason.
    if (cancel && atomic_load(cancel)) return -1;
    if (audio_path && audio_path[0]) {
        char audio_err[192] = {0};
        ctx->audio = gui_playback_audio_open(audio_path,
                                             audio_err, sizeof(audio_err));
        if (ctx->audio) {
            fprintf(stderr,
                    "[PLAYBACK] Audio source: %u Hz, %u ch, %u-bit, %" PRIu64 " frames (%s)\n",
                    ctx->audio->rate_hz, ctx->audio->channels, ctx->audio->bits,
                    ctx->audio->total_frames, audio_path);
        } else {
            fprintf(stderr, "[PLAYBACK] Audio source unavailable: %s (%s)\n",
                    audio_err[0] ? audio_err : "open failed",
                    audio_path);
        }
    }

    if ((file_a && !gui_playback_loaded_file_matches(ctx, 0)) ||
        (file_b && !gui_playback_loaded_file_matches(ctx, 1))) return -1;
    return cancel && atomic_load(cancel) ? -1 : 0;
#endif
}

static int gui_playback_commit_prepared(gui_app_t *app, playback_ctx_t *prepared) {
    prepared->app = app;
    if (gui_playback_is_running(app)) gui_playback_stop(app);
    gui_playback_retire_context();
    s_playback = prepared;
#if LIBFLAC_ENABLED == 1
    // Active playback no longer belongs to the loader's cancel job.
    s_playback->io_a.cancel = NULL;
    s_playback->io_b.cancel = NULL;
#endif
    gui_extract_prepare_stream(app);

    atomic_store(&s_playback->channel_total_samples[0], s_playback->info_a.total_samples);
    atomic_store(&s_playback->channel_total_samples[1], s_playback->info_b.total_samples);

    double rate_a_hz = s_playback->channel_rate_hz[0];
    double rate_b_hz = s_playback->channel_rate_hz[1];
    s_playback->realtime_sample_rate_hz = 0.0;
    if (rate_a_hz > 0.0) {
        s_playback->realtime_sample_rate_hz = rate_a_hz;
    }
    if (rate_b_hz > 0.0 &&
        (s_playback->realtime_sample_rate_hz <= 0.0 || rate_b_hz > s_playback->realtime_sample_rate_hz)) {
        s_playback->realtime_sample_rate_hz = rate_b_hz;
    }
    if (s_playback->realtime_sample_rate_hz <= 0.0) {
        s_playback->realtime_sample_rate_hz = (double)PLAYBACK_SAMPLE_RATE * 1000.0;
    }
    gui_playback_update_length(s_playback);
    fprintf(stderr,
            "[PLAYBACK] Runtime rate=%.0fHz total_samples=%" PRIu64 " duration=%.2f sec\n",
            s_playback->realtime_sample_rate_hz,
            s_playback->total_samples,
            s_playback->total_duration_seconds);
    bufmgr_reset_stats(&app->buffers, BUF_COUNT);

    // Reset app statistics
    atomic_store(&app->total_samples, 0);
    atomic_store(&app->samples_a, 0);
    atomic_store(&app->samples_b, 0);
    atomic_store(&app->frame_count, 0);
    atomic_store(&app->missed_frame_count, 0);
    atomic_store(&app->error_count, 0);
    atomic_store(&app->parser_error_count, 0);
    atomic_store(&app->system_error_count, 0);
    atomic_store(&app->error_count_a, 0);
    atomic_store(&app->error_count_b, 0);
    atomic_store(&app->clip_count_a_pos, 0);
    atomic_store(&app->clip_count_a_neg, 0);
    atomic_store(&app->clip_count_b_pos, 0);
    atomic_store(&app->clip_count_b_neg, 0);
    atomic_store(&app->rb_wait_count, 0);
    atomic_store(&app->rb_drop_count, 0);
    atomic_store(&app->stream_synced, false);
    // Stop requests belong to the preceding session. The idle render loop
    // leaves them unconsumed; clear them before this session becomes active.
    atomic_store(&app->dropout_stop_requested, false);
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    app->low_signal_time = 0.0f;
    app->low_signal_armed = false;
    uint32_t playback_rate_hz = (uint32_t)llround(s_playback->realtime_sample_rate_hz);
    if (playback_rate_hz == 0) playback_rate_hz = PLAYBACK_SAMPLE_RATE * 1000u;
    atomic_store(&app->sample_rate, playback_rate_hz);
    atomic_store(&app->rf_source_rate_hz[0], s_playback->file_a ? (uint32_t)llround(rate_a_hz) : 0);
    atomic_store(&app->rf_source_rate_hz[1], s_playback->file_b ? (uint32_t)llround(rate_b_hz) : 0);
    // Display-container full scale per channel. The paired pipeline crushes
    // every convention into the 12-bit container (2048), but the INDEPENDENT
    // mixed-rate pipeline carries native-domain samples: a file detected as
    // DIRECT-DOMAIN 16-bit (conv16 PASS, peak ceiling 4096) must display
    // against a 4096 full scale or it falsely rails. The producer raises the
    // value to 4096 once the sticky conv16 detector resolves PASS; every
    // other convention (12-bit as-is, 8-bit <<4, 16-bit >>4, raw readers)
    // lands in the 12-bit container.
    atomic_store(&app->rf_display_full_scale[0], 2048);
    atomic_store(&app->rf_display_full_scale[1], 2048);
    atomic_store(&app->rf_clip_rail_clamped[0], false);
    atomic_store(&app->rf_clip_rail_clamped[1], false);
    // Independent mixed-rate mode (user request 2026-11-03: "Player should
    // run files independently"): both files with RESOLVED, DIFFERENT rates
    // run as per-channel FIFOs at their own true clocks, so the RF Preview
    // decoders run on BOTH channels (the old gate starved them with
    // "Mixed-rate pair: independent input reader required"). Same-rate sets
    // and single-file loads keep the paired pipeline; an unresolved rate (0)
    // keeps the conservative unsupported gate.
    bool mixed_rate = s_playback->file_a && s_playback->file_b &&
                      rate_a_hz > 0.0 && rate_b_hz > 0.0 &&
                      llround(rate_a_hz) != llround(rate_b_hz);
    atomic_store(&app->playback_independent_mode, mixed_rate);
    atomic_store(&app->playback_channel_paused[0], false);
    atomic_store(&app->playback_channel_paused[1], false);
    // Files of different duration are different recordings (harrypm
    // 2026-11-28: "if duration not equal independent channel play/pause
    // applies separately"): start with Link: Separate so each file's
    // Play/Pause and Loop act on that file only. One capture's A/B pair has
    // the same length and keeps the shared transport. Unknown length
    // (0 samples / unresolved rate) keeps Synced. The Link toggle overrides.
    bool other_length = false;
    double dur_a = 0.0, dur_b = 0.0;
    if (s_playback->file_a && s_playback->file_b &&
        s_playback->info_a.total_samples && s_playback->info_b.total_samples) {
        if (rate_a_hz > 0.0 && rate_b_hz > 0.0) {
            dur_a = (double)s_playback->info_a.total_samples / rate_a_hz;
            dur_b = (double)s_playback->info_b.total_samples / rate_b_hz;
            other_length = fabs(dur_a - dur_b) > 0.1;   // > 0.1 s apart
        } else {
            other_length = s_playback->info_a.total_samples != s_playback->info_b.total_samples;
        }
    }
    atomic_store(&app->playback_link_separate, other_length);
    if (other_length)
        fprintf(stderr, "[PLAYBACK] Link mode: SEPARATE (A %.2f s, B %.2f s: different durations)\n",
                dur_a, dur_b);
    if (mixed_rate) {
        fprintf(stderr, "[PLAYBACK] Independent mixed-rate mode: A=%.0fHz B=%.0fHz "
                "(per-channel FIFOs, per-channel preview)\n", rate_a_hz, rate_b_hz);
    }
    atomic_store(&app->rf_preview_input_supported,
                  !s_playback->file_a || !s_playback->file_b ||
                  llround(rate_a_hz) == llround(rate_b_hz) || mixed_rate);
    atomic_store(&app->last_callback_time_ms, get_time_ms());
    app->capture_backend_upstream = false;
    app->capture_has_channel_b = (s_playback->file_b != NULL);
    /* Playback files are their own fixed A/B mapping (file A = channel A;
     * the per-channel seek sliders scrub their own file). The MISRC
     * hardware-input swap must never leak into playback — it crossed the
     * panel feeds against the sliders. */
    app->capture_mode_runtime_misrc = false;
    app->capture_start_time = GetTime();
    app->reconnect_pending = false;
    app->reconnect_attempts = 0;
    {
        time_t t = time(NULL);
        struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                 (tmv.tm_year + 1900),
                 tmv.tm_mon + 1,
                 tmv.tm_mday,
                 tmv.tm_hour,
                 tmv.tm_min,
                 tmv.tm_sec);
    }

    app->display_samples_available_a = 0;
    app->display_samples_available_b = 0;

    // Initialize playback state
    atomic_store(&s_playback->state, PLAYBACK_STATE_PLAYING);
    atomic_store(&s_playback->speed, PLAYBACK_SPEED_1X);
    atomic_store(&s_playback->loop_enabled, true);  // Loop by default
    atomic_store(&s_playback->channel_loop[0], true);
    atomic_store(&s_playback->channel_loop[1], true);
    atomic_store(&s_playback->pending_seek[0], PLAYBACK_NO_SEEK);
    atomic_store(&s_playback->pending_seek[1], PLAYBACK_NO_SEEK);
    atomic_store(&s_playback->cue_sample[0], PLAYBACK_NO_SEEK);
    atomic_store(&s_playback->cue_sample[1], PLAYBACK_NO_SEEK);
    atomic_store(&s_playback->pending_step[0], PLAYBACK_NO_SEEK);
    atomic_store(&s_playback->pending_step[1], PLAYBACK_NO_SEEK);
    atomic_store(&s_measured_lines[0], 0);   // a new session: measure again
    atomic_store(&s_measured_lines[1], 0);
    atomic_store(&s_playback->current_sample, 0);
    atomic_store(&s_playback->current_sample_a, 0);
    atomic_store(&s_playback->current_sample_b, 0);
    atomic_store(&s_playback->running, true);

    app->is_capturing = true;

    // Start extraction thread - reads from BUF_CAPTURE_RF, writes to BUF_DISPLAY
    // Also handles statistics, peak detection, and recording if enabled
    int r = gui_extract_start_tagged(app);
    if (r < 0) {
        fprintf(stderr, "[PLAYBACK] Failed to start extraction thread\n");
        gui_app_set_status(app, "Failed to start extraction");
        goto commit_failed;
    }

    // Start display thread - processes BUF_DISPLAY for oscilloscope/CVBS
    if (app->display_thread) {
        r = gui_display_thread_start(app->display_thread, app, &app->buffers);
        if (r < 0) {
            fprintf(stderr, "[PLAYBACK] Failed to start display thread (non-fatal)\n");
            // Non-fatal - display will use legacy path
        }
    }

    // Start playback thread - decodes FLAC and writes to BUF_CAPTURE_RF
    thrd_t thread;
    if (thrd_create_with_priority(&thread,
                                  playback_thread_func,
                                  s_playback,
                                  THRD_PRIORITY_CRITICAL) != thrd_success) {
        fprintf(stderr, "[PLAYBACK] Failed to create playback thread\n");
        // Stop extraction thread before cleanup
        gui_extract_stop();
        if (app->display_thread) {
            gui_display_thread_stop(app->display_thread);
        }
        app->is_capturing = false;
        goto commit_failed;
    }
    s_playback->playback_thread = (void *)(uintptr_t)thread;
    gui_playback_start_index(s_playback);

    gui_app_set_status(app, "Playback started");

    return 0;

commit_failed:
    app->is_capturing = false;
    app->capture_timestamp[0] = '\0';
    app->capture_backend_upstream = false;
    app->capture_has_channel_b = true;
    gui_playback_retire_context();
    gui_app_set_status(app, "Playback failed to start");
    return -1;
}

static void gui_playback_format_start_error(const playback_ctx_t *ctx,
                                             char *message, size_t capacity) {
    if (ctx && ctx->info_a.error[0])
        snprintf(message, capacity, "Playback A failed: %s", ctx->info_a.error);
    else if (ctx && ctx->info_b.error[0])
        snprintf(message, capacity, "Playback B failed: %s", ctx->info_b.error);
    else
        snprintf(message, capacity, "Playback failed to start");
}

static int gui_playback_commit(gui_app_t *app, playback_ctx_t *prepared) {
#if LIBFLAC_ENABLED == 1
    // The private loader may have completed several UI frames ago. Reject an
    // observed path/held-file change before cached lengths become active.
    if ((prepared->info_a.valid && !gui_playback_loaded_file_matches(prepared, 0)) ||
        (prepared->info_b.valid && !gui_playback_loaded_file_matches(prepared, 1))) {
        gui_playback_release_context(prepared);
        free(prepared);
        gui_app_set_status(app, "Playback file changed while loading");
        return -1;
    }
#endif
    return gui_playback_commit_prepared(app, prepared);
}

int gui_playback_start(gui_app_t *app, const char *file_a, const char *file_b) {
    if (!app || s_playback_start || (!file_a && !file_b)) return -1;
    playback_ctx_t *prepared = calloc(1, sizeof(*prepared));
    if (!prepared) return -1;
    if (gui_playback_prepare(prepared, app->settings.playback_audio_file, file_a, file_b, NULL) != 0) {
        char message[256];
        gui_playback_format_start_error(prepared, message, sizeof(message));
        gui_playback_release_context(prepared); free(prepared);
        gui_app_set_status(app, message); return -1;
    }
    return gui_playback_commit(app, prepared);
}

static int gui_playback_prepare_thread(void *opaque) {
    playback_load_job_t *job = opaque;
    playback_ctx_t *ctx = job->prepared;
    const bool classifying = job->drop_count != 0;
    if (classifying) {
#if LIBFLAC_ENABLED == 1
        gui_playback_classify_job(job);
#endif
        // Classification owns no readers after it returns. Release the worker
        // slot before publishing the drop so playback can queue preparation.
        atomic_fetch_sub(&s_playback_load_workers, 1);
    } else {
        const char *file_a = job->files[0][0] ? job->files[0] : NULL;
        const char *file_b = job->files[1][0] ? job->files[1] : NULL;
        job->result = gui_playback_prepare(ctx, job->files[2], file_a, file_b, &job->cancel);
    }

    // The UI requests the final identity check after observing preparation.
    // File identity checks can read the filesystem too, so both checks run here.
    int next = !classifying && job->result == 0 ? PLAYBACK_LOAD_PREPARED : PLAYBACK_LOAD_DONE;
    int expected = PLAYBACK_LOAD_PREPARING;
    atomic_compare_exchange_strong(&job->state, &expected, next);

    for (;;) {
        int state = atomic_load(&job->state);
        if (state == PLAYBACK_LOAD_VERIFY) {
#if LIBFLAC_ENABLED == 1
            if ((ctx->info_a.valid && !gui_playback_loaded_file_matches(ctx, 0)) ||
                (ctx->info_b.valid && !gui_playback_loaded_file_matches(ctx, 1))) {
                job->result = -1;
            }
#endif
            expected = PLAYBACK_LOAD_VERIFY;
            atomic_compare_exchange_strong(&job->state, &expected, PLAYBACK_LOAD_DONE);
        } else if (state == PLAYBACK_LOAD_DISCARD) {
            gui_playback_release_context(ctx);
            free(ctx);
            break;
        } else if (state == PLAYBACK_LOAD_ACCEPT) {
            break;
        } else {
            thrd_sleep_ms(1);
        }
    }
    free(job->drop_paths);
    free(job);
    if (!classifying) atomic_fetch_sub(&s_playback_load_workers, 1);
    return 0;
}

bool gui_playback_is_starting(gui_app_t *app) {
    (void)app;
    return s_playback_start != NULL;
}

static bool gui_playback_queue_load(gui_app_t *app, playback_load_job_t *job) {
    if (!job->drop_count) job->prepared = calloc(1, sizeof(*job->prepared));
    if (job->drop_count || job->prepared) {
        thrd_t thread;
        atomic_init(&job->state, PLAYBACK_LOAD_PREPARING);
        atomic_init(&job->cancel, false);
        atomic_fetch_add(&s_playback_load_workers, 1);
        if (thrd_create_with_priority(&thread, gui_playback_prepare_thread,
                                      job, THRD_PRIORITY_NORMAL) == thrd_success) {
            thrd_detach(thread);
            s_playback_start = job;
            gui_app_set_status(app, "Loading playback...");
            return true;
        }
        atomic_fetch_sub(&s_playback_load_workers, 1);
    }
    free(job->prepared);
    free(job->drop_paths);
    free(job);
    gui_app_set_status(app, "Failed to start playback loader");
    return false;
}

static playback_load_job_t *gui_playback_new_load(gui_app_t *app) {
    // A cancelled request can still be inside an OS file call. Bound the
    // number of outstanding workers while allowing a different path to retry.
    if (atomic_load(&s_playback_load_workers) >= 4) {
        gui_app_set_status(app, "Playback readers are waiting for the filesystem");
        return NULL;
    }
    playback_load_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        gui_app_set_status(app, "Failed to allocate playback loader");
        return NULL;
    }
    snprintf(job->files[0], sizeof(job->files[0]), "%s", app->settings.playback_file_a);
    snprintf(job->files[1], sizeof(job->files[1]), "%s", app->settings.playback_file_b);
    snprintf(job->files[2], sizeof(job->files[2]), "%s", app->settings.playback_audio_file);
    return job;
}

int gui_playback_start_async(gui_app_t *app, const char *file_a, const char *file_b) {
    if (!app || s_playback_start || app->is_capturing || (!file_a && !file_b)) return -1;
    if ((file_a && strlen(file_a) >= FILE_PATH_MAX) ||
        (file_b && strlen(file_b) >= FILE_PATH_MAX)) {
        gui_app_set_status(app, "Playback path is too long");
        return -1;
    }

    playback_load_job_t *job = gui_playback_new_load(app);
    if (!job) return -1;
    snprintf(job->files[0], sizeof(job->files[0]), "%s", file_a ? file_a : "");
    snprintf(job->files[1], sizeof(job->files[1]), "%s", file_b ? file_b : "");
    return gui_playback_queue_load(app, job) ? 0 : -1;
}

bool gui_playback_handle_dropped_files(gui_app_t *app, const char *const *paths,
                                       size_t count, float point_x, float point_y) {
    if (!app || !paths || count == 0) return false;
#if LIBFLAC_ENABLED == 1
    if (s_playback_start) {
        gui_app_set_status(app, "Playback is still loading - wait for it to finish");
        return false;
    }
    playback_load_job_t *job = gui_playback_new_load(app);
    if (!job) return false;
    job->drop_paths = calloc(count, sizeof(*job->drop_paths));
    if (!job->drop_paths) {
        free(job);
        gui_app_set_status(app, "Failed to allocate playback paths");
        return false;
    }
    job->drop_count = count;
    job->drop_zone = gui_playback_drop_zone(app, (Vector2){point_x, point_y});
    job->drop_remote = app->settings.net_mode == GUI_NET_MODE_CLIENT ||
                       app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT;
    for (size_t i = 0; i < count; i++) {
        if (paths[i] && strlen(paths[i]) < sizeof(*job->drop_paths)) {
            snprintf(job->drop_paths[i], sizeof(*job->drop_paths), "%s", paths[i]);
        }
    }
    return gui_playback_queue_load(app, job);
#else
    (void)point_x; (void)point_y;
    gui_app_set_status(app, "Playback drag-and-drop needs FLAC support (not compiled in)");
    return false;
#endif
}

static bool gui_playback_apply_drop(gui_app_t *app, const playback_load_job_t *job) {
    /* Kept-slot self-heal FIRST (drop_stale is only ever set by the classify
     * worker - no UI-thread I/O): a saved file this drop did not replace but
     * that no longer opens/classifies is cleared from the settings. Runs
     * before the no-playable-files gate so a rejected-only drop still heals
     * the stale path out. */
    for (int slot = 0; slot < 3; slot++) {
        if (!job->drop_stale[slot]) continue;
        char *dst = slot == 0 ? app->settings.playback_file_a
                  : slot == 1 ? app->settings.playback_file_b
                              : app->settings.playback_audio_file;
        dst[0] = '\0';
    }
    if (!job->drop_picked[0] && !job->drop_picked[1] && !job->drop_picked[2]) {
        if (job->drop_stale_cleared) gui_settings_save(&app->settings);
        gui_app_set_status(app, "No playable files in the drop (see the log)");
        return false;
    }
    if (job->drop_picked[0]) {
        snprintf(app->settings.playback_file_a, sizeof(app->settings.playback_file_a), "%s", job->files[0]);
    }
    if (job->drop_picked[1]) {
        snprintf(app->settings.playback_file_b, sizeof(app->settings.playback_file_b), "%s", job->files[1]);
    }
    if (job->drop_picked[2]) {
        snprintf(app->settings.playback_audio_file, sizeof(app->settings.playback_audio_file), "%s", job->files[2]);
    }
    gui_settings_save(&app->settings);
    fprintf(stderr, "[PLAYBACK] Drop: zone=%c A=%s B=%s audio=%s (%zu rejected, %zu extra, %zu stale cleared)\n",
            job->drop_zone == 0 ? 'A' : 'B',
            job->drop_stale[0] ? "(cleared: unreadable)"
                : app->settings.playback_file_a[0] ? app->settings.playback_file_a : "(keep)",
            job->drop_stale[1] ? "(cleared: unreadable)"
                : app->settings.playback_file_b[0] ? app->settings.playback_file_b : "(keep)",
            job->drop_stale[2] ? "(cleared: unreadable)"
                : app->settings.playback_audio_file[0] ? app->settings.playback_audio_file : "(none)",
            job->drop_rejected, job->drop_extras, job->drop_stale_cleared);

    for (int i = 0; i < app->device_count; i++) {
        if (app->devices[i].type == DEVICE_TYPE_PLAYBACK) {
            if (app->is_capturing || gui_playback_is_running(app)) gui_app_stop_capture(app);
            app->selected_device = i;
            return true;
        }
    }
    gui_app_set_status(app, "No playback device available");
    return false;
}

void gui_playback_finish_start(gui_app_t *app) {
    (void)app;
    playback_load_job_t *job = s_playback_start;
    if (!job) return;
    s_playback_start = NULL;
    atomic_store(&job->cancel, true);
    atomic_store(&job->state, PLAYBACK_LOAD_DISCARD);
}

bool gui_playback_has_load_workers(void) {
    return atomic_load(&s_playback_load_workers) != 0;
}

void gui_playback_cancel_start(gui_app_t *app) {
    if (!s_playback_start) return;
    gui_playback_finish_start(app);
    if (app) gui_app_set_status(app, "Playback load cancelled");
}

int gui_playback_poll_start(gui_app_t *app) {
    gui_playback_poll_index();
    playback_load_job_t *job = s_playback_start;
    if (!job) return 0;

    int state = atomic_load(&job->state);
    if (state == PLAYBACK_LOAD_PREPARED) {
        atomic_store(&job->state, PLAYBACK_LOAD_VERIFY);
        return 0;
    }
    if (state != PLAYBACK_LOAD_DONE) return 0;

    s_playback_start = NULL;
    if (job->drop_count) {
        bool applied = gui_playback_apply_drop(app, job);
        atomic_store(&job->state, PLAYBACK_LOAD_DISCARD);
        if (!applied) return -1;
        if (!app->settings.playback_file_a[0] && !app->settings.playback_file_b[0]) {
            gui_app_set_status(app, "Audio loaded - drop RF files on a channel panel to play");
            return -1;
        }
        // Keep normal capture dispatch, including forwarding remote starts.
        int drop_started = gui_app_start_capture(app) == 0 && gui_playback_is_starting(app) ? 0 : -1;
        if (drop_started == 0 && job->drop_stale_cleared) {
            // The worker healed out kept file(s) that no longer read; say so
            // in the status bar (paths + reasons are on stderr) so a
            // self-healed drop is never silent.
            gui_app_set_status(app,
                job->drop_stale_cleared == 1
                    ? "Loading playback - cleared 1 unreadable saved file (see the log)"
                    : "Loading playback - cleared unreadable saved files (see the log)");
        }
        return drop_started;
    }

    playback_ctx_t *prepared = job->prepared;
    if (job->result != 0) {
        char message[256];
        gui_playback_format_start_error(prepared, message, sizeof(message));
        atomic_store(&job->state, PLAYBACK_LOAD_DISCARD);
        gui_app_set_status(app, message);
        return -1;
    }

    atomic_store(&job->state, PLAYBACK_LOAD_ACCEPT);
    return gui_playback_commit_prepared(app, prepared) == 0 ? 1 : -1;
}

void gui_playback_stop(gui_app_t *app) {
    if (!atomic_load(&s_playback->running)) return;

    fprintf(stderr, "[PLAYBACK] Stopping playback\n");

    // Set is_capturing to false BEFORE stopping extraction thread
    // The extraction thread checks this flag to know when to exit
    app->is_capturing = false;

    atomic_store(&s_playback->running, false);
    atomic_store(&s_playback->state, PLAYBACK_STATE_STOPPED);
    // Let both readers wind down together before any active context is freed.
    if (s_playback_index.pending) atomic_store(&s_playback_index.cancel, true);

    // Stop playback thread first (it writes to BUF_CAPTURE_RF)
    if (s_playback->playback_thread) {
        thrd_t thread = (thrd_t)(uintptr_t)s_playback->playback_thread;
        thrd_join(thread, NULL);
        s_playback->playback_thread = NULL;
    }

    // Stop display thread (reads from BUF_DISPLAY written by extraction)
    if (app->display_thread) {
        gui_display_thread_stop(app->display_thread);
    }

    // Stop extraction thread (reads BUF_CAPTURE_RF, writes BUF_DISPLAY)
    gui_extract_stop();

    gui_playback_retire_context();

    // Independent mixed-rate mode is a per-session pipeline shape; make sure
    // no later session (capture or same-rate playback) inherits it.
    atomic_store(&app->playback_independent_mode, false);
    atomic_store(&app->playback_channel_paused[0], false);
    atomic_store(&app->playback_channel_paused[1], false);
    atomic_store(&app->playback_link_separate, false);

    // All old producer/extraction posts have stopped before clearing flags.
    atomic_store(&app->dropout_stop_requested, false);
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    app->low_signal_time = 0.0f;
    app->low_signal_armed = false;
    app->capture_timestamp[0] = '\0';
    app->capture_backend_upstream = false;
    app->capture_has_channel_b = true;

    atomic_store(&app->stream_synced, false);

    gui_app_set_status(app, "Playback stopped");
}

bool gui_playback_is_running(gui_app_t *app) {
    (void)app;
    return atomic_load(&s_playback->running);
}

bool gui_playback_is_indexing(gui_app_t *app, int channel) {
    (void)app;
    return channel >= 0 && channel < 2 && s_playback_index.pending &&
           s_playback_index.owner == s_playback && s_playback_index.requested[channel] &&
           !s_playback_index.published[channel];
}

bool gui_playback_get_index_progress(gui_app_t *app, int channel, playback_index_progress_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!gui_playback_is_indexing(app, channel)) return false;
    out->active = true;
    out->queued = atomic_load(&s_playback_index.queued[channel]);
    out->waiting = atomic_load(&s_playback_index.waiting[channel]);
    out->total_bytes = atomic_load(&s_playback_index.total_bytes[channel]);
    out->bytes_scanned = atomic_load(&s_playback_index.bytes_scanned[channel]);
    if (out->bytes_scanned > out->total_bytes) out->bytes_scanned = out->total_bytes;
    return true;
}

double gui_playback_get_channel_rate_hz(gui_app_t *app, int channel) {
    (void)app;
    return channel >= 0 && channel < 2 ? s_playback->channel_rate_hz[channel] : 0.0;
}

playback_state_t gui_playback_get_state(gui_app_t *app) {
    (void)app;
    return (playback_state_t)atomic_load(&s_playback->state);
}

void gui_playback_pause(gui_app_t *app) {
    (void)app;
    if (atomic_load(&s_playback->state) == PLAYBACK_STATE_PLAYING) {
        atomic_store(&s_playback->state, PLAYBACK_STATE_PAUSED);
        gui_playback_cancel_rf_end(s_playback, 0);
        gui_playback_cancel_rf_end(s_playback, 1);
    }
}

void gui_playback_resume(gui_app_t *app) {
    (void)app;
    if (atomic_load(&s_playback->state) == PLAYBACK_STATE_PAUSED) {
        atomic_store(&s_playback->state, PLAYBACK_STATE_PLAYING);
    }
}

void gui_playback_toggle_pause(gui_app_t *app) {
    playback_state_t state = gui_playback_get_state(app);
    if (state == PLAYBACK_STATE_PLAYING) {
        gui_playback_pause(app);
    } else if (state == PLAYBACK_STATE_PAUSED) {
        gui_playback_resume(app);
    }
}

void gui_playback_seek_normalized(gui_app_t *app, double position) {
    if (position < 0.0) position = 0.0;
    if (position > 1.0) position = 1.0;
    if (s_playback->info_a.total_samples > 0) {
        uint64_t target_a = (uint64_t)floor(position * (double)s_playback->info_a.total_samples);
        if (target_a >= s_playback->info_a.total_samples) {
            target_a = s_playback->info_a.total_samples - 1;
        }
        gui_playback_seek_sample_channel(app, 0, target_a);
    }
    if (s_playback->info_b.total_samples > 0) {
        uint64_t target_b = (uint64_t)floor(position * (double)s_playback->info_b.total_samples);
        if (target_b >= s_playback->info_b.total_samples) {
            target_b = s_playback->info_b.total_samples - 1;
        }
        gui_playback_seek_sample_channel(app, 1, target_b);
    }
}

void gui_playback_seek_sample_channel(gui_app_t *app, int channel, uint64_t sample) {
    (void)app;
    bool channel_b = (channel == 1);
    uint64_t total_samples = channel_b ? s_playback->info_b.total_samples : s_playback->info_a.total_samples;
    if (total_samples == 0) {
        return;
    }
    if (sample >= total_samples) {
        sample = total_samples - 1;
    }
    atomic_store(&s_playback->pending_seek[channel_b], sample);
}

void gui_playback_seek_linked_channel(gui_app_t *app, int channel, uint64_t sample) {
    if (!app || (channel != 0 && channel != 1)) return;
    gui_playback_seek_sample_channel(app, channel, sample);
    if (atomic_load(&app->playback_link_separate)) return;   // Separate: per-channel
    // Link: Synced locks the player position of BOTH channels (harrypm
    // 2026-12-12: "link synced does not lock the player pos of both
    // channels"): map the clamped target through stream TIME onto the peer
    // file - the pair can carry different RF rates (20 MSPS video +
    // 10 MSPS Hi-Fi), so samples do not map 1:1, seconds do.
    const int peer = channel == 0 ? 1 : 0;
    const uint64_t total = channel == 1 ? s_playback->info_b.total_samples
                                        : s_playback->info_a.total_samples;
    const uint64_t peer_total = peer == 1 ? s_playback->info_b.total_samples
                                          : s_playback->info_a.total_samples;
    const double rate = s_playback->channel_rate_hz[channel];
    const double peer_rate = s_playback->channel_rate_hz[peer];
    if (total == 0 || peer_total == 0 || !(rate > 0.0) || !(peer_rate > 0.0)) return;
    if (sample >= total) sample = total - 1;   // same clamp the primitive applied
    const double seconds = (double)sample / rate;
    uint64_t peer_sample = (uint64_t)(seconds * peer_rate + 0.5);
    if (peer_sample >= peer_total) peer_sample = peer_total - 1;
    gui_playback_seek_sample_channel(app, peer, peer_sample);
}

bool gui_playback_display_hold_channel(gui_app_t *app, int channel) {
    (void)app;
    const int c = channel == 1 ? 1 : 0;
    if (atomic_load(&s_playback->pending_step[c]) != PLAYBACK_NO_SEEK) return true;
    if (atomic_load(&s_playback->step_lead_in[c])) return true;
    const uint64_t now = get_time_ms();
    if (now < atomic_load(&s_playback->step_hold_until_ms[c])) return true;
    // The lead-in has been fed: hold until the RF Preview decoder has decoded it.
    const uint64_t cue = atomic_load(&s_playback->cue_sample[c]);
    return s_decode_busy_query && cue != PLAYBACK_NO_SEEK &&
           now < atomic_load(&s_playback->step_busy_until_ms[c]) &&
           s_decode_busy_query(c, atomic_load(&s_playback->step_epoch[c]), cue);
}

void gui_playback_set_decode_busy_query(bool (*query)(int channel, uint64_t epoch, uint64_t through_sample)) {
    s_decode_busy_query = query;
}

void gui_playback_set_step_ahead_query(uint64_t (*query)(int channel, uint64_t cue_sample, uint32_t rate_hz)) {
    s_step_ahead_query = query;
}

void gui_playback_set_rf_preview_query(bool (*query)(int channel)) {
    s_rf_preview_query = query;
}

void gui_playback_refresh_channel(gui_app_t *app, int channel) {
    // A step to the cue itself is never a forward hop (step > at), so it
    // seeks with the short step lead-in and lands on the same frame.
    gui_playback_step_sample_channel(app, channel, gui_playback_get_cue_samples_channel(app, channel));
}

void gui_playback_step_sample_channel(gui_app_t *app, int channel, uint64_t sample) {
    (void)app;
    bool channel_b = (channel == 1);
    uint64_t total_samples = channel_b ? s_playback->info_b.total_samples : s_playback->info_a.total_samples;
    if (total_samples == 0) {
        return;
    }
    if (sample >= total_samples) {
        sample = total_samples - 1;
    }
    atomic_store(&s_playback->pending_step[channel_b], sample);
}

void gui_playback_seek_sample(gui_app_t *app, uint64_t sample) {
    (void)app;
    if (s_playback->info_a.total_samples > 0) {
        gui_playback_seek_sample_channel(app, 0, sample);
    }
    if (s_playback->info_b.total_samples > 0) {
        gui_playback_seek_sample_channel(app, 1, sample);
    }
}

uint64_t gui_playback_get_cue_samples_channel(gui_app_t *app, int channel) {
    // Paused: where the user put the playhead (a queued seek, else the cue),
    // not the preroll that is still running up to it.
    const int c = channel == 1 ? 1 : 0;
    if (s_playback->app && gui_playback_transport_paused(s_playback, c)) {
        uint64_t want = atomic_load(&s_playback->pending_seek[c]);
        if (want == PLAYBACK_NO_SEEK) want = atomic_load(&s_playback->pending_step[c]);
        if (want == PLAYBACK_NO_SEEK) want = atomic_load(&s_playback->cue_sample[c]);
        if (want != PLAYBACK_NO_SEEK) return want;
    }
    return gui_playback_get_position_samples_channel(app, channel);
}

uint64_t gui_playback_get_position_samples_channel(gui_app_t *app, int channel) {
    (void)app;
    if (channel == 1) {
        return atomic_load(&s_playback->current_sample_b);
    }
    return atomic_load(&s_playback->current_sample_a);
}

uint64_t gui_playback_get_seek_seq_channel(gui_app_t *app, int channel) {
    (void)app;
    if (channel == 1) {
        return atomic_load(&s_playback->seek_seq_b);
    }
    return atomic_load(&s_playback->seek_seq_a);
}

uint64_t gui_playback_get_position_samples(gui_app_t *app) {
    (void)app;
    if (s_playback->file_a != NULL) {
        return atomic_load(&s_playback->current_sample_a);
    }
    if (s_playback->file_b != NULL) {
        return atomic_load(&s_playback->current_sample_b);
    }
    return atomic_load(&s_playback->current_sample);
}

double gui_playback_get_position_normalized(gui_app_t *app) {
    (void)app;
    if (s_playback->total_samples == 0) return 0.0;
    uint64_t sample = atomic_load(&s_playback->current_sample);
    if (sample >= s_playback->total_samples) {
        sample = s_playback->total_samples;
    }
    return (double)sample / (double)s_playback->total_samples;
}

double gui_playback_get_position_seconds(gui_app_t *app) {
    (void)app;
    uint64_t samples = atomic_load(&s_playback->current_sample);
    bool provisional = s_playback->info_a.length_provisional || s_playback->info_b.length_provisional;
    if (!provisional && s_playback->total_samples > 0 && samples >= s_playback->total_samples)
        samples = s_playback->total_samples;
    if (s_playback->realtime_sample_rate_hz > 0.0)
        return (double)samples / s_playback->realtime_sample_rate_hz;
    return (double)samples / ((double)PLAYBACK_SAMPLE_RATE * 1000.0);
}

uint64_t gui_playback_get_total_samples(gui_app_t *app) {
    (void)app;
    return s_playback->total_samples;
}

double gui_playback_get_duration_seconds(gui_app_t *app) {
    (void)app;
    if (s_playback->total_duration_seconds > 0.0) {
        return s_playback->total_duration_seconds;
    }
    if (s_playback->realtime_sample_rate_hz > 0.0 && s_playback->total_samples > 0) {
        return (double)s_playback->total_samples / s_playback->realtime_sample_rate_hz;
    }
    return (double)s_playback->total_samples / ((double)PLAYBACK_SAMPLE_RATE * 1000.0);
}

void gui_playback_set_speed(gui_app_t *app, playback_speed_t speed) {
    (void)app;
    if (speed >= PLAYBACK_SPEED_COUNT) speed = PLAYBACK_SPEED_1X;
    atomic_store(&s_playback->speed, speed);
}

playback_speed_t gui_playback_get_speed(gui_app_t *app) {
    (void)app;
    return (playback_speed_t)atomic_load(&s_playback->speed);
}

bool gui_playback_get_file_info_a(gui_app_t *app, playback_file_info_t *info) {
    (void)app;
    if (!info) return false;
    *info = s_playback->info_a;
    return s_playback->info_a.valid;
}

bool gui_playback_get_file_info_b(gui_app_t *app, playback_file_info_t *info) {
    (void)app;
    if (!info) return false;
    *info = s_playback->info_b;
    return s_playback->info_b.valid;
}

// UI getters never probe files. Keep the last loaded timeline for the same
// selection after Stop; an unprobed path gets its metadata when loaded.
bool gui_playback_get_selected_file_info(gui_app_t *app, int channel, playback_file_info_t *info) {
    if (!app || !info || (channel != 0 && channel != 1)) return false;
    memset(info, 0, sizeof(*info));

    const playback_file_info_t *loaded = channel == 0 ? &s_playback->info_a : &s_playback->info_b;
    const char *path = channel == 0 ? app->settings.playback_file_a : app->settings.playback_file_b;
    if (!loaded->valid || (!gui_playback_is_running(app) && strcmp(path, loaded->filepath) != 0)) {
        return false;
    }
    *info = *loaded;
    return true;
}

void gui_playback_set_loop(gui_app_t *app, bool loop) {
    (void)app;
    atomic_store(&s_playback->channel_loop[0], loop);
    atomic_store(&s_playback->channel_loop[1], loop);
    atomic_store(&s_playback->loop_enabled, loop);
}

bool gui_playback_get_loop(gui_app_t *app) {
    (void)app;
    return atomic_load(&s_playback->loop_enabled);
}

//-----------------------------------------------------------------------------
// Per-channel transport + link mode (player)
//-----------------------------------------------------------------------------
// Link: Synced (default) keeps ONE shared transport for both files (legacy
// behaviour); Separate gives each file its own play/pause + loop. True
// per-channel pipelines exist only in independent mixed-rate mode; in every
// other session shape the per-channel controls drive the shared transport
// (and the shared loop flag), so the buttons always do something coherent.

void gui_playback_set_link_separate(gui_app_t *app, bool separate) {
    if (!app) return;
    bool current = atomic_load(&app->playback_link_separate);
    if (current == separate) return;
    atomic_store(&app->playback_link_separate, separate);
    // Switching modes clears per-channel holds so both files start even.
    gui_playback_cancel_rf_end(s_playback, 0);
    gui_playback_cancel_rf_end(s_playback, 1);
    atomic_store(&app->playback_channel_paused[0], false);
    atomic_store(&app->playback_channel_paused[1], false);
    fprintf(stderr, "[PLAYBACK] Link mode: %s\n", separate ? "SEPARATE" : "SYNCED");
}

bool gui_playback_get_link_separate(gui_app_t *app) {
    return app ? atomic_load(&app->playback_link_separate) : false;
}

void gui_playback_toggle_pause_channel(gui_app_t *app, int channel) {
    if (!app || channel < 0 || channel > 1) return;
    // Master (shared) pause first: clicking a track's Play while the whole
    // transport is paused resumes the transport (DAW behavior) instead of
    // toggling an invisible per-channel flag.
    if (atomic_load(&s_playback->state) == PLAYBACK_STATE_PAUSED) {
        gui_playback_cancel_rf_end(s_playback, 0);
        gui_playback_cancel_rf_end(s_playback, 1);
        atomic_store(&s_playback->state, PLAYBACK_STATE_PLAYING);
        atomic_store(&app->playback_channel_paused[0], false);
        atomic_store(&app->playback_channel_paused[1], false);
        return;
    }
    if (!atomic_load(&app->playback_link_separate)) {
        // Synced link: the channels act as a group - pause both if either
        // is playing, resume both when both are paused.
        bool any_playing = !atomic_load(&app->playback_channel_paused[0]) ||
                           !atomic_load(&app->playback_channel_paused[1]);
        atomic_store(&app->playback_channel_paused[0], any_playing);
        atomic_store(&app->playback_channel_paused[1], any_playing);
        gui_playback_cancel_rf_end(s_playback, 0);
        gui_playback_cancel_rf_end(s_playback, 1);
        return;
    }
    // Separate link: toggle only this channel.
    bool was_paused = atomic_load(&app->playback_channel_paused[channel]);
    atomic_store(&app->playback_channel_paused[channel], !was_paused);
    gui_playback_cancel_rf_end(s_playback, channel);
}

bool gui_playback_is_channel_paused(gui_app_t *app, int channel) {
    if (!app || channel < 0 || channel > 1) return true;
    // A master pause pauses every track; otherwise the channel's own flag.
    if (gui_playback_get_state(app) != PLAYBACK_STATE_PLAYING) return true;
    return atomic_load(&app->playback_channel_paused[channel]);
}

playback_rf_end_t gui_playback_get_channel_rf_end(gui_app_t *app, int channel, uint64_t *token) {
    if (token) *token = 0;
    if (!app || channel < 0 || channel > 1 || gui_playback_get_state(app) != PLAYBACK_STATE_PLAYING)
        return PLAYBACK_RF_END_NONE;
    uint_fast64_t end = atomic_load(&s_playback->channel_rf_end[channel]);
    if (!(end & 1u)) return PLAYBACK_RF_END_NONE;
    int fifo = atomic_load(&app->playback_independent_mode) ? channel : -1;
    uint64_t cursor = atomic_load(&s_playback->channel_rf_end_cursor[channel]);
    bool ready = gui_extract_playback_stamps_forwarded(fifo) >= cursor;
    if (end != atomic_load(&s_playback->channel_rf_end[channel])) return PLAYBACK_RF_END_NONE;
    if (token) *token = end;
    return ready ? PLAYBACK_RF_END_READY : PLAYBACK_RF_END_PENDING;
}

void gui_playback_set_ld_audio_channel(gui_app_t *app, int channel) {
    if (!app || channel < -1 || channel > 1) return;
    int previous = atomic_exchange(&s_playback->ld_audio_channel, channel + 1);
    if (previous && previous != channel + 1 &&
        !(atomic_load(&s_playback->ld_video_channels) & (1u << (previous - 1))))
        gui_playback_cancel_rf_end(s_playback, previous - 1);
}

void gui_playback_set_ld_video_channels(gui_app_t *app, unsigned channels) {
    if (app) atomic_store(&s_playback->ld_video_channels, channels & 3u);
}

void gui_playback_finish_ld_tail(gui_app_t *app, int channel, uint64_t token) {
    uint64_t observed;
    if (gui_playback_get_channel_rf_end(app, channel, &observed) == PLAYBACK_RF_END_READY && observed == token) {
        uint_fast64_t expected = token;
        atomic_compare_exchange_strong(&s_playback->channel_rf_end[channel], &expected, token - 1u);
    }
}

void gui_playback_set_channel_loop(gui_app_t *app, int channel, bool loop) {
    if (!app || channel < 0 || channel > 1) return;
    if (!atomic_load(&app->playback_link_separate)) {
        // Synced link: both channels share the master loop setting.
        gui_playback_set_loop(app, loop);
        return;
    }
    atomic_store(&s_playback->channel_loop[channel], loop);
}

bool gui_playback_get_channel_loop(gui_app_t *app, int channel) {
    if (!app || channel < 0 || channel > 1) return false;
    // Per-channel flags are authoritative in both link modes (Synced keeps
    // them equal by setting them together).
    return atomic_load(&s_playback->channel_loop[channel]);
}

//-----------------------------------------------------------------------------
// DAW-Style Paused Analysis Window (direct file random access)
//-----------------------------------------------------------------------------
/* While PAUSED the display panels render analysis windows straight from the
 * FLAC file: the rolling live pipeline only carries one 65,536-sample display
 * frame (3.3 ms at 20 MSPS) — 1:1-correct for playing, far too small for
 * paused analysis. Each channel gets a dedicated analysis decoder (own FILE
 * handle + IO layer + STREAMINFO patch, fully isolated from the playback
 * thread's decoders) plus a background worker:
 *   - request (render thread): stores center + span (duration-based; sample
 *     rates vary across files 5/10/20/40 MSPS) and bumps req_seq (release).
 *   - worker: one seek to the window start, sequential decode across the
 *     span (per-slice seeks would re-decode seektable gaps), capturing one
 *     FFT-sized slice at each strided boundary; publishes the double-
 *     buffered slices, bumps done_seq (release).
 *   - poll (render thread): takes the newest completed result via the
 *     seq-ordered acquire chain, or returns false.
 */
#if LIBFLAC_ENABLED == 1

// Floor below one field (16.7 / 20 ms): the Spectro panel's frame / field
// spans (1 field .. 25 frames) are requested as they are. It was 0.1 s, which
// silently widened a 1-field / 1-frame request to 5 fields while the panel
// labelled and marked the short span (harrypm 2026-11-19: markers off).
#define PLAYBACK_ANALYSIS_SPAN_MIN_SECONDS 0.005
#define PLAYBACK_ANALYSIS_SPAN_MAX_SECONDS 60.0

// Segment seektable gap (the recorder's seektable point spacing — see
// flac_writer.c seektable spacing; keep in sync). Each parallel segment pays
// one gap of forward decode after its seek; parallel decoding only wins when
// the window span amortizes that cost across segments.
#define PLAYBACK_ANALYSIS_SEEK_GAP_SAMPLES (8388608ULL)

// playback_analysis_t, s_analysis and the shutdown forward declaration
// live at the IO layer section above (gui_playback_stop calls the shutdown).

#if LIBFFTW_ENABLED
static void gui_playback_analysis_flush_column(playback_analysis_segment_t *s);
#endif
static bool gui_playback_analysis_init(playback_analysis_t *a);

// Linear resample of a magnitude frame (src -> dst bins), same math as the
// spectrogram panel's resample_magnitude so analysis spectra render 1:1.
static void gui_playback_analysis_resample(const float *src, int n_src, float *dst, int n_dst) {
    if (!dst || n_dst <= 0) return;
    if (!src || n_src <= 0) {
        for (int i = 0; i < n_dst; i++) dst[i] = 0.0f;
        return;
    }
    if (n_src == 1) {
        for (int i = 0; i < n_dst; i++) dst[i] = src[0];
        return;
    }
    if (n_dst == 1) {
        dst[0] = src[n_src / 2];
        return;
    }
    for (int i = 0; i < n_dst; i++) {
        float pos = (float)i * (float)(n_src - 1) / (float)(n_dst - 1);
        if (pos < 0.0f) pos = 0.0f;
        int i0 = (int)pos;
        if (i0 >= n_src - 1) { dst[i] = src[n_src - 1]; continue; }
        float frac = pos - (float)i0;
        dst[i] = src[i0] * (1.0f - frac) + src[i0 + 1] * frac;
    }
}

// Segment write callback: accumulate EVERY decoded sample contiguously into
// the current column's scratch; when the column's hop is full, flush it (one
// true FFT over the column's full contiguous samples). No sub-window
// sampling, no averaging, no max-hold — the result is a true full-resolution
// spectrogram column, exactly like an FFT-size setting in a DAW (the span
// trades time vs frequency resolution, never detail).
static FLAC__StreamDecoderWriteStatus gui_playback_analysis_write_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    playback_analysis_segment_t *s = io ? (playback_analysis_segment_t *)io->owner : NULL;
    if (!s || !frame || !buffer || !buffer[0] || !s->dst) {
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
#if LIBFFTW_ENABLED
    uint32_t samples = frame->header.blocksize;
    if (samples == 0) {
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }
    const FLAC__int32 *in = buffer[0];
    if (s->fl && s->decoded < s->seg_span) {
        uint64_t left = s->seg_span - s->decoded;
        gui_field_locate_push(s->fl, in, left < samples ? (size_t)left : (size_t)samples);
    }
    for (uint32_t i = 0; i < samples; i++) {
        if (s->slices_done >= s->slice_count) break;
        if (s->col_pos < s->hop) {
            s->fft_in[s->col_pos] = (float)in[i];
            s->col_dc_sum += (int64_t)in[i];
            s->col_pos++;
            if (s->col_pos == s->hop) {
                gui_playback_analysis_flush_column(s);
            }
        } else {
            // Defensive: hop already filled (flush pending); skip.
            s->col_pos++;
        }
    }
#endif
    s->decoded += samples;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void gui_playback_analysis_meta_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__StreamMetadata *metadata, void *client_data)
{
    (void)decoder; (void)metadata; (void)client_data;
}

static void gui_playback_analysis_error_cb(
    const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status, void *client_data)
{
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    playback_analysis_segment_t *s = io ? (playback_analysis_segment_t *)io->owner : NULL;
    if (s && s->errors_logged < 5) {
        s->errors_logged++;
        fprintf(stderr, "[PLAYBACK] Analysis decoder error: %s\n",
                FLAC__StreamDecoderErrorStatusString[status]);
    }
}

// Decode one segment: seek to its start, decode its span. The final
// PARTIAL column (EOF or segment end) is flushed zero-padded so no sample
// is dropped; columns an EOF cut short stay zero (buffer pre-zeroed).
static void gui_playback_analysis_segment_decode(playback_analysis_segment_t *s) {
    if (!s || !s->decoder_ready || !s->decoder || s->slice_count == 0) return;
    if (!FLAC__stream_decoder_seek_absolute(s->decoder, s->seg_start)) {
        return;
    }
    while (s->decoded < s->seg_span &&
           FLAC__stream_decoder_get_state(s->decoder) !=
                FLAC__STREAM_DECODER_END_OF_STREAM) {
        if (!FLAC__stream_decoder_process_single(s->decoder)) break;
    }
#if LIBFFTW_ENABLED
    if (s->col_pos > 0 && s->slices_done < s->slice_count) {
        gui_playback_analysis_flush_column(s);
    }
#endif
}

#if LIBFFTW_ENABLED
// Flush the current column: DC-remove + Hanning-window the accumulated
// contiguous samples, zero-pad to the plan size, execute ONE true FFT,
// normalize to 0-1 intensity (same dB scale as gui_fft), and resample the
// hop/2+1 meaningful bins into the fixed-width result frame. This is the
// full-resolution core: one FFT per column covering the column's entire
// contiguous sample span.
static void gui_playback_analysis_flush_column(playback_analysis_segment_t *s) {
    if (!s || !s->dst || !s->fft_plan || !s->fft_in || !s->fft_out || !s->frame_buf) return;
    size_t n = s->col_pos;
    if (n > s->hop) n = s->hop;
    if (n == 0) return;
    int pad = s->fft_plan_size;

    // DC removal over the ACTUAL samples.
    float dc = (float)s->col_dc_sum / (float)n;
    const float scale = 1.0f / 2048.0f;   // matches gui_fft int16 normalization
    // Hanning window + normalize (same shape as gui_fft: hann(i) = 0.5*(1-cos)).
    for (size_t i = 0; i < n; i++) {
        float w = n > 1 ? 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(n - 1))) : 1.0f;
        s->fft_in[i] = (s->fft_in[i] - dc) * scale * w;
    }
    // Zero-pad to the plan size.
    for (int i = (int)n; i < pad; i++) {
        s->fft_in[i] = 0.0f;
    }

    fftwf_execute(s->fft_plan);

    // Magnitude in dB -> 0-1 intensity (same normalization as gui_fft).
    // hop_bins scales with the span (up to HOP_MAX/2+1 = 131073): use the
    // per-segment HEAP frame_buf — a fixed 2049-float stack buffer here
    // overflowed the thread stack on large spans (verified segfault).
    const int db_min = -120;
    const int db_max = 0;
    int hop_bins = (int)(s->hop / 2) + 1;
    if (hop_bins > pad / 2 + 1) hop_bins = pad / 2 + 1;
    if (hop_bins > (int)(PLAYBACK_ANALYSIS_HOP_MAX / 2 + 1)) {
        hop_bins = (int)(PLAYBACK_ANALYSIS_HOP_MAX / 2 + 1);
    }
    for (int j = 0; j < hop_bins; j++) {
        float re = s->fft_out[j][0];
        float im = s->fft_out[j][1];
        float mag = sqrtf(re * re + im * im);
        mag /= (float)n;       // normalize by actual sample count
        mag *= 2.0f;          // Hanning coherent gain correction
        float db = 20.0f * log10f(mag + 1e-10f);
        if (db < (float)db_min) db = (float)db_min;
        if (db > (float)db_max) db = (float)db_max;
        s->frame_buf[j] = (db - (float)db_min) / (float)(db_max - db_min);
    }
    float *cell = s->dst +
        (size_t)(s->slice_first + s->slices_done) * (size_t)PLAYBACK_ANALYSIS_BINS;
    gui_playback_analysis_resample(s->frame_buf, hop_bins, cell, PLAYBACK_ANALYSIS_BINS);

    s->slices_done++;
    s->col_pos = 0;
    s->col_dc_sum = 0;
}
#endif

static int gui_playback_analysis_segment_thread(void *arg) {
    gui_playback_analysis_segment_decode((playback_analysis_segment_t *)arg);
    return 0;
}

static int gui_playback_analysis_worker(void *arg) {
    playback_analysis_t *a = (playback_analysis_t *)arg;
    while (!atomic_load(&a->worker_stop)) {
        gui_playback_analysis_lock(a);
        uint64_t req = atomic_load(&a->req_seq);
        uint64_t span = a->req_span;
        uint64_t center = a->req_center;
        uint64_t total = a->req_total;
        const int sync_mode = a->req_sync_mode;
        const int sync_lines = a->req_lines;
        const double sync_rate = a->req_rate;
        gui_playback_analysis_unlock(a);
        if (req == 0 || req == atomic_load(&a->done_seq)) {
            thrd_sleep_ms(10);
            continue;
        }
        // Lazy RESOURCE init runs HERE (worker thread), never on the render
        // thread: the init opens the file 8x + parses metadata per handle,
        // which is file IO the render loop must never block on. (The worker
        // thread itself is created separately — init creates no threads.)
        if (!a->inited && !a->failed) {
            a->total_samples = total;
            if (!gui_playback_analysis_init(a)) {
                atomic_store(&a->done_seq, req);
                continue;
            }
        }
        if (!a->inited) {
            atomic_store(&a->done_seq, req);
            continue;
        }
        // Request params were published before req_seq was bumped.
        if (total == 0) {
            atomic_store(&a->done_seq, req);
            continue;
        }
        if (span > total) span = total;
        if (span == 0) span = 1;
        if (center >= total) center = total - 1;
        uint64_t half = span / 2;
        uint64_t start = (center > half) ? (center - half) : 0;
        if (start + span > total) {
            start = (total > span) ? (total - span) : 0;
        }
        a->win_start = start;
        a->win_span = span;
        // Full-resolution contiguous hop: each column = ONE FFT over the
        // column's entire contiguous samples. hop caps at HOP_MAX (per-column
        // FFT budget); spans beyond the cap clamp to hop = HOP_MAX coverage.
        size_t hop = (size_t)((span + PLAYBACK_ANALYSIS_SLICES - 1) /
                            (uint64_t)PLAYBACK_ANALYSIS_SLICES);
        if (hop == 0) hop = 1;
        if (hop > PLAYBACK_ANALYSIS_HOP_MAX) hop = PLAYBACK_ANALYSIS_HOP_MAX;
        a->hop = hop;

        // Pre-zero the unpublished magnitude buffer.
        gui_playback_analysis_lock(a);
        int dst_idx = 0;
        while (dst_idx == atomic_load(&a->publish_idx) || dst_idx == a->reader_idx) dst_idx++;
        gui_playback_analysis_unlock(a);
        float *dst = a->mag_buf[dst_idx];
        memset(dst, 0, (size_t)PLAYBACK_ANALYSIS_SLICES *
                              (size_t)PLAYBACK_ANALYSIS_BINS * sizeof(float));

        // Padded FFT size (next power of two >= hop).
        int pad = 1;
        while (pad < (int)hop) pad <<= 1;

        // Column-aligned segment layout (segments never share columns).
        size_t segs = (a->seg_count > 0) ? a->seg_count : 1;
        size_t per = (PLAYBACK_ANALYSIS_SLICES + segs - 1) / segs;
        size_t active = 0;
        for (size_t i = 0; i < a->seg_count; i++) {
            playback_analysis_segment_t *s = &a->segs[i];
            size_t first = i * per;
            if (first >= PLAYBACK_ANALYSIS_SLICES || !s->decoder_ready) {
                s->slice_count = 0;
                continue;
            }
            size_t count = per;
            if (first + count > PLAYBACK_ANALYSIS_SLICES) {
                count = PLAYBACK_ANALYSIS_SLICES - first;
            }
            s->slice_first = first;
            s->slice_count = count;
            s->hop = hop;
#if LIBFFTW_ENABLED
            // (Re)create this segment's FFTW plan for the padded size — in
            // THIS worker thread, sequentially (plan creation is not
            // thread-safe; executing distinct plans is).
            if (s->fft_plan_size != pad) {
                if (s->fft_plan) {
                    gui_fft_plan_destroy(s->fft_plan);
                    s->fft_plan = NULL;
                }
                s->fft_plan = gui_fft_plan_create_r2c(pad, s->fft_in, s->fft_out,
                                                    FFTW_ESTIMATE | FFTW_DESTROY_INPUT);
                s->fft_plan_size = s->fft_plan ? pad : 0;
            }
#endif
            s->seg_start = start + (uint64_t)first * (uint64_t)hop;
            s->seg_span = (uint64_t)count * (uint64_t)hop;
            active++;
        }
        // Extend the FINAL active segment to the window end so the last
        // slice's FFT data is complete even when stride < slice samples.
        if (active > 0) {
            for (size_t i = a->seg_count; i > 0; i--) {
                playback_analysis_segment_t *s = &a->segs[i - 1];
                if (s->slice_count == 0) continue;
                uint64_t seg_end = s->seg_start + s->seg_span;
                uint64_t win_end = start + span;
                if (seg_end < win_end) s->seg_span += win_end - seg_end;
                break;
            }
        }
        // Field starts (frame / field spans): one locator over the whole
        // window, fed in order - so the decode stays sequential below.
        const bool locate = sync_mode != 0 && sync_rate > 0.0 &&
            gui_field_locate_begin(&a->fl, sync_mode, sync_rate, sync_lines, start, span);
        for (size_t i = 0; i < a->seg_count; i++) {
            playback_analysis_segment_t *s = &a->segs[i];
            if (s->slice_count == 0) continue;
            s->decoded = 0;
            s->slices_done = 0;
            s->col_pos = 0;
            s->col_dc_sum = 0;
            s->dst = dst;
            s->fl = locate ? &a->fl : NULL;
        }
        a->mark_count[dst_idx] = 0;

        if (active == 0) {
            for (size_t i = 0; i < a->seg_count; i++) a->segs[i].fl = NULL;
            gui_playback_analysis_lock(a);
            atomic_store(&a->publish_idx, dst_idx);
            atomic_store(&a->done_seq, req);
            gui_playback_analysis_unlock(a);
            continue;
        }

        // Parallel decode when the window is large enough to amortize each
        // segment's seektable-gap forward decode; sequential for small
        // windows (the per-segment gap cost would exceed the window itself).
        bool parallel =
            !locate && span > (2 * PLAYBACK_ANALYSIS_SEEK_GAP_SAMPLES) && active > 1;
        thrd_t tids[PLAYBACK_ANALYSIS_DECODE_SEGMENTS];
        size_t spawned = 0;
        const uint64_t trace_t0 = get_time_us();
        for (size_t i = 0; i < a->seg_count; i++) {
            playback_analysis_segment_t *s = &a->segs[i];
            if (s->slice_count == 0) continue;
            if (parallel &&
                thrd_create_with_priority(&tids[spawned],
                                          gui_playback_analysis_segment_thread,
                                          s, THRD_PRIORITY_NORMAL) == thrd_success) {
                spawned++;
            } else {
                gui_playback_analysis_segment_decode(s);
            }
        }
        for (size_t i = 0; i < spawned; i++) {
            thrd_join(tids[i], NULL);
        }
        const uint64_t trace_t1 = get_time_us();
        if (locate) {
            a->mark_count[dst_idx] = gui_field_locate_finish(&a->fl, a->marks[dst_idx], 64);
            a->found_mode[dst_idx] = a->fl.found_mode;
            a->found_lines[dst_idx] = a->fl.found_lines;
            gui_playback_note_measured(a == &s_analysis[1] ? 1 : 0, &a->fl);
            a->hs_n[dst_idx] = a->fl.hs_n;
            memcpy(a->hs_pos[dst_idx], a->fl.hs_pos, a->fl.hs_n * sizeof(uint64_t));
            memcpy(a->hs_head[dst_idx], a->fl.hs_head, a->fl.hs_n * sizeof(int));
        }
        for (size_t i = 0; i < a->seg_count; i++) a->segs[i].fl = NULL;
        if (getenv("MISRC_PAUSED_TRACE"))
            fprintf(stderr, "[TRACE] analysis window: span %.1f ms, read + FFT %.0f ms, field lock %.0f ms%s\n",
                    sync_rate > 0.0 ? 1000.0 * (double)span / sync_rate : 0.0,
                    (double)(trace_t1 - trace_t0) / 1000.0, (double)(get_time_us() - trace_t1) / 1000.0,
                    locate ? "" : " (off)");
        gui_playback_analysis_lock(a);
        atomic_store(&a->publish_idx, dst_idx);
        atomic_store(&a->done_seq, req);
        gui_playback_analysis_unlock(a);
    }
    return 0;
}

static void gui_playback_analysis_shutdown(playback_analysis_t *a) {
    if (!a) return;
    if (a->worker_valid) {
        atomic_store(&a->worker_stop, true);
        thrd_join(a->worker, NULL);
        a->worker_valid = false;
    }
    gui_playback_analysis_release(a);
    memset(a, 0, sizeof(*a));
}

static void gui_playback_analysis_release(playback_analysis_t *a) {
    gui_field_locate_free(&a->fl);
    if (!a) return;
    for (size_t i = 0; i < PLAYBACK_ANALYSIS_DECODE_SEGMENTS; i++) {
        playback_analysis_segment_t *s = &a->segs[i];
        if (s->decoder) {
            FLAC__stream_decoder_finish(s->decoder);
            FLAC__stream_decoder_delete(s->decoder);
            s->decoder = NULL;
        }
        if (s->file) {
            fclose(s->file);
            s->file = NULL;
        }
#if LIBFFTW_ENABLED
        if (s->fft_plan) {
            gui_fft_plan_destroy(s->fft_plan);
            s->fft_plan = NULL;
        }
        if (s->fft_in) {
            gui_fft_free(s->fft_in);
            s->fft_in = NULL;
        }
        if (s->fft_out) {
            gui_fft_free(s->fft_out);
            s->fft_out = NULL;
        }
        free(s->frame_buf);
        s->frame_buf = NULL;
        s->fft_plan_size = 0;
#endif
        s->decoder_ready = false;
    }
    for (size_t i = 0; i < 3; i++) {
        free(a->mag_buf[i]);
        a->mag_buf[i] = NULL;
    }
    a->seg_count = 0;
    atomic_store(&a->inited, false);
}

static bool gui_playback_analysis_init(playback_analysis_t *a) {
    const char *path = a->session_path;
    uint64_t total = a->total_samples;
    if (!path || !path[0] || total == 0) {
        a->failed = true;
        return false;
    }
    for (size_t i = 0; i < 3; i++) {
        a->mag_buf[i] = (float *)calloc(
            (size_t)PLAYBACK_ANALYSIS_SLICES * PLAYBACK_ANALYSIS_BINS, sizeof(float));
    }
    if (!a->mag_buf[0] || !a->mag_buf[1] || !a->mag_buf[2]) {
        fprintf(stderr, "[PLAYBACK] Analysis: failed to allocate magnitude buffers\n");
        gui_playback_analysis_release(a);
        a->failed = true;
        return false;
    }
    a->total_samples = total;

    // One decoder + FILE handle per parallel segment (libFLAC decoders are
    // single-threaded; segments decode disjoint slice ranges concurrently).
    // Partial pools work: fewer segments = less parallelism, same result.
    for (size_t i = 0; i < PLAYBACK_ANALYSIS_DECODE_SEGMENTS; i++) {
        playback_analysis_segment_t *s = &a->segs[i];
        s->file = file_open_read_utf8(path);
        if (!s->file) break;
        int channel = a == &s_analysis[0] ? 0 : 1;
        if (a->owner->loaded_key_valid[channel] &&
            !gui_playback_length_cache_matches_open_file(s->file, &a->owner->loaded_key[channel])) {
            fclose(s->file);
            s->file = NULL;
            break;
        }
        // The IO layer patches the STREAMINFO total with the TRUE stream
        // total (writing 0 when it exceeds the 36-bit field) so seeks work
        // across the real stream — same rules as the playback decoders.
        gui_playback_io_reset(&s->io, s->file, s, PLAYBACK_IO_SI_TOTAL_MOD);
        s->io.cancel = &a->worker_stop;
        s->decoder = FLAC__stream_decoder_new();
        if (!s->decoder) break;
        FLAC__stream_decoder_set_md5_checking(s->decoder, false);
        FLAC__StreamDecoderInitStatus st = FLAC__stream_decoder_init_stream(
            s->decoder,
            gui_playback_io_read_cb,
            gui_playback_io_seek_cb,
            gui_playback_io_tell_cb,
            gui_playback_io_length_cb,
            gui_playback_io_eof_cb,
            gui_playback_analysis_write_cb,
            gui_playback_analysis_meta_cb,
            gui_playback_analysis_error_cb,
            &s->io);
        if (st != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            fprintf(stderr, "[PLAYBACK] Analysis: segment init failed: %s\n",
                    FLAC__StreamDecoderInitStatusString[st]);
            break;
        }
        if (!FLAC__stream_decoder_process_until_end_of_metadata(s->decoder)) {
            fprintf(stderr, "[PLAYBACK] Analysis: segment metadata pass failed\n");
            break;
        }
#if LIBFFTW_ENABLED
        // Per-segment FFTW scratch (max-hop sized once; plans are created
        // per-request in the worker thread where creation is sequential).
        s->fft_in = (float *)gui_fft_alloc(sizeof(float) * (size_t)PLAYBACK_ANALYSIS_HOP_MAX);
        s->fft_out = (fftwf_complex *)gui_fft_alloc(
            sizeof(fftwf_complex) * (size_t)(PLAYBACK_ANALYSIS_HOP_MAX / 2 + 1));
        s->frame_buf = (float *)malloc(
            sizeof(float) * (size_t)(PLAYBACK_ANALYSIS_HOP_MAX / 2 + 1));
        if (!s->fft_in || !s->fft_out || !s->frame_buf) {
            fprintf(stderr, "[PLAYBACK] Analysis: segment FFT scratch alloc failed\n");
            break;
        }
        s->fft_plan = NULL;
        s->fft_plan_size = 0;
#endif
        s->hop = 1;
        s->col_pos = 0;
        s->col_dc_sum = 0;
        s->decoder_ready = true;
        a->seg_count++;
    }
    if (a->seg_count == 0) {
        fprintf(stderr, "[PLAYBACK] Analysis: no segment decoders (%s)\n", path);
        gui_playback_analysis_release(a);
        a->failed = true;
        return false;
    }
    // Resources ready. The WORKER thread is created separately (cheap, no
    // file IO) by the request path; this init creates no threads.
    a->inited = true;
    return true;
}

#endif // LIBFLAC_ENABLED

void gui_playback_request_analysis_window(gui_app_t *app, int channel,
                                           uint64_t center_sample,
                                           double span_seconds) {
    gui_playback_request_analysis_window_fields(app, channel, center_sample, span_seconds, 0, 625);
}

void gui_playback_request_analysis_window_fields(gui_app_t *app, int channel,
                                                 uint64_t center_sample, double span_seconds,
                                                 int sync_mode, int lines_per_frame) {
    (void)app;
    if (channel != 0 && channel != 1) return;
#if LIBFLAC_ENABLED == 1
    playback_analysis_t *a = &s_analysis[channel];
    if (a->failed) return;
    if (!(span_seconds >= PLAYBACK_ANALYSIS_SPAN_MIN_SECONDS)) {
        span_seconds = PLAYBACK_ANALYSIS_SPAN_MIN_SECONDS;
    }
    double rate = (channel == 0) ? (double)s_playback->info_a.real_sample_rate_hz
                                  : (double)s_playback->info_b.real_sample_rate_hz;
    uint64_t total = (channel == 0) ? s_playback->info_a.total_samples
                                    : s_playback->info_b.total_samples;
    FILE *file = channel == 1 ? s_playback->file_b : s_playback->file_a;
    if (!atomic_load(&s_playback->running) || !file || !(rate > 0.0) || total == 0) return;
    if (!a->worker_valid) {
        a->owner = s_playback;
        // The analysis decoders need a NATIVE FLAC path: the Ogg-FLAC session
        // remux (decode_path), which equals the info filepath for every
        // on-disk format. Raw channels have no FLAC analysis (their session
        // init fails cleanly and reports unavailability).
        const char *session = channel == 1
            ? (s_playback->decode_path[1][0] ? s_playback->decode_path[1] : s_playback->info_b.filepath)
            : (s_playback->decode_path[0][0] ? s_playback->decode_path[0] : s_playback->info_a.filepath);
        snprintf(a->session_path, sizeof(a->session_path), "%s", session);
        a->reader_idx = -1;
    }
    // Worker thread creation is cheap (no file IO): safe on the render
    // thread. The worker lazily does the file-IO init on the first request.
    if (!a->worker_valid) {
        atomic_store(&a->worker_stop, false);
        if (thrd_create_with_priority(&a->worker, gui_playback_analysis_worker, a,
                                      THRD_PRIORITY_NORMAL) != thrd_success) {
            fprintf(stderr, "[PLAYBACK] Analysis: worker create failed\n");
            a->failed = true;
            return;
        }
        a->worker_valid = true;
    }

    // Full-resolution span cap: the contiguous model needs hop = span/SLICES
    // <= HOP_MAX samples per column FFT, so the span caps at
    // SLICES x HOP_MAX / rate (duration-based: rate-dependent, e.g. ~6.7 s
    // at 20 MSPS, ~13.4 s at 10 MSPS, ~26.8 s at 5 MSPS).
    double span_max =
        (double)PLAYBACK_ANALYSIS_SLICES * (double)PLAYBACK_ANALYSIS_HOP_MAX / rate;
    if (span_seconds > span_max) {
        span_seconds = span_max;
    }
    if (center_sample >= total) center_sample = total - 1;
    gui_playback_analysis_lock(a);
    a->req_center = center_sample;
    a->req_total = total;
    a->req_span = (uint64_t)(span_seconds * rate);
    if (a->req_span == 0) a->req_span = 1;
    a->req_sync_mode = sync_mode;
    a->req_lines = (lines_per_frame == 525 || lines_per_frame == 625) ? lines_per_frame : 0;   // 0 = measured
    a->req_rate = rate;
    atomic_fetch_add(&a->req_seq, 1);
    gui_playback_analysis_unlock(a);
#else
    (void)center_sample;
    (void)span_seconds;
    (void)sync_mode;
    (void)lines_per_frame;
#endif
}

bool gui_playback_analysis_field_info(gui_app_t *app, int channel, int *mode, int *lines) {
    (void)app;
    if (mode) *mode = 0;
    if (lines) *lines = 0;
    if (channel != 0 && channel != 1) return false;
#if LIBFLAC_ENABLED == 1
    playback_analysis_t *a = &s_analysis[channel];
    bool ok = false;
    gui_playback_analysis_lock(a);
    if (a->reader_idx >= 0 && a->reader_idx < 3 && a->found_mode[a->reader_idx]) {
        if (mode) *mode = a->found_mode[a->reader_idx];
        if (lines) *lines = a->found_lines[a->reader_idx];
        ok = true;
    }
    gui_playback_analysis_unlock(a);
    return ok;
#else
    return false;
#endif
}

size_t gui_playback_analysis_head_switches(gui_app_t *app, int channel, uint64_t *pos, int *head,
                                           size_t max) {
    (void)app;
    if ((channel != 0 && channel != 1) || !pos || max == 0) return 0;
#if LIBFLAC_ENABLED == 1
    playback_analysis_t *a = &s_analysis[channel];
    size_t n = 0;
    gui_playback_analysis_lock(a);
    if (a->reader_idx >= 0 && a->reader_idx < 3) {
        n = a->hs_n[a->reader_idx];
        if (n > max) n = max;
        memcpy(pos, a->hs_pos[a->reader_idx], n * sizeof(uint64_t));
        if (head) memcpy(head, a->hs_head[a->reader_idx], n * sizeof(int));
    }
    gui_playback_analysis_unlock(a);
    return n;
#else
    (void)head;
    return 0;
#endif
}

size_t gui_playback_analysis_field_marks(gui_app_t *app, int channel,
                                         gui_field_mark_t *out, size_t max) {
    (void)app;
    if ((channel != 0 && channel != 1) || !out || max == 0) return 0;
#if LIBFLAC_ENABLED == 1
    playback_analysis_t *a = &s_analysis[channel];
    gui_playback_analysis_lock(a);
    size_t n = 0;
    if (a->reader_idx >= 0 && a->reader_idx < 3) {
        n = a->mark_count[a->reader_idx];
        if (n > max) n = max;
        memcpy(out, a->marks[a->reader_idx], n * sizeof(*out));
    }
    gui_playback_analysis_unlock(a);
    return n;
#else
    return 0;
#endif
}

bool gui_playback_analysis_window_pending(gui_app_t *app, int channel) {
    (void)app;
    if (channel != 0 && channel != 1) return false;
#if LIBFLAC_ENABLED == 1
    playback_analysis_t *a = &s_analysis[channel];
    if (!atomic_load(&s_playback->running) || a->owner != s_playback || a->failed) return false;
    return atomic_load(&a->req_seq) != atomic_load(&a->done_seq);
#else
    return false;
#endif
}

bool gui_playback_poll_analysis_window(gui_app_t *app, int channel,
                                        uint64_t *io_seq,
                                        const float **out_magnitudes,
                                        size_t *out_slice_count,
                                        size_t *out_bins) {
    (void)app;
    if (channel != 0 && channel != 1) return false;
#if LIBFLAC_ENABLED == 1
    playback_analysis_t *a = &s_analysis[channel];
    FILE *file = channel == 1 ? s_playback->file_b : s_playback->file_a;
    const playback_file_info_t *info = channel == 1 ? &s_playback->info_b : &s_playback->info_a;
    if (!atomic_load(&s_playback->running) || !file || !info->valid || info->total_samples == 0 ||
        a->owner != s_playback || !atomic_load(&a->inited)) return false;
    gui_playback_analysis_lock(a);
    uint64_t done = atomic_load(&a->done_seq);
    uint64_t seen = (io_seq ? *io_seq : 0);
    if (done == 0 || done <= seen) {
        gui_playback_analysis_unlock(a);
        return false;
    }
    if (io_seq) *io_seq = done;
    a->reader_idx = atomic_load(&a->publish_idx);
    if (out_magnitudes) *out_magnitudes = a->mag_buf[a->reader_idx];
    if (out_slice_count) *out_slice_count = PLAYBACK_ANALYSIS_SLICES;
    if (out_bins) *out_bins = (size_t)PLAYBACK_ANALYSIS_BINS;
    gui_playback_analysis_unlock(a);
    return true;
#else
    (void)io_seq; (void)out_magnitudes; (void)out_slice_count; (void)out_bins;
    return false;
#endif
}

// ---------------------------------------------------------------------------
// Paused raw window (harrypm 2026-11-19: "use field data to also add pos
// markings for waveform in player mode" - paused only). While paused the
// Waveform panel shows samples read straight from the file around the
// playhead, so every point has an exact file position, plus the field
// starts of the stretch before it (the Spectro's field locator) for the
// field / line marks. One worker + private FLAC decoder per channel,
// created on the first request, shut down with the session. Samples land
// in the same 12-bit display container playback uses (conv16 snapshot).
// ---------------------------------------------------------------------------
#if LIBFLAC_ENABLED == 1
#define PLAYBACK_RAWWIN_MAX ((size_t)1u << 21)

typedef struct {
    bool worker_valid;
    thrd_t worker;
    atomic_bool stop;
    atomic_bool failed;
    char path[FILE_PATH_MAX];
    atomic_flag lock;
    // Request (render thread)
    uint64_t req_start, req_pre, req_total;
    size_t req_count;
    int req_mode, req_lines, req_conv;
    double req_rate;
    atomic_uint_fast64_t req_seq;
    // Result (worker publishes under lock)
    int16_t *res, *work;
    size_t res_count;
    uint64_t res_start, res_seq;
    double res_rate;
    gui_field_mark_t res_marks[GUI_PLAYBACK_RAWWIN_MARKS];
    size_t res_marks_n;
    int res_mode, res_lines;
    uint64_t res_hs_pos[GUI_FIELD_LOCATE_MAX_HS];
    int res_hs_head[GUI_FIELD_LOCATE_MAX_HS];
    size_t res_hs_n;
    // Worker decoder + per-request decode state
    FILE *file;
    playback_io_t io;
    FLAC__StreamDecoder *dec;
    bool dec_ready;
    uint64_t dec_start, dec_count, decoded, dst_from;
    size_t dst_n, dst_got;
    int conv;
    bool fl_on;
    gui_field_locate_t fl;
} playback_rawwin_t;

static playback_rawwin_t s_rawwin[2];

static void rawwin_lock(playback_rawwin_t *r) {
    while (atomic_flag_test_and_set_explicit(&r->lock, memory_order_acquire)) {}
}
static void rawwin_unlock(playback_rawwin_t *r) {
    atomic_flag_clear_explicit(&r->lock, memory_order_release);
}

static FLAC__StreamDecoderWriteStatus rawwin_write_cb(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data) {
    (void)decoder;
    playback_io_t *io = (playback_io_t *)client_data;
    playback_rawwin_t *r = io ? (playback_rawwin_t *)io->owner : NULL;
    if (!r || !frame || !buffer || !buffer[0]) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    const uint32_t samples = frame->header.blocksize;
    const unsigned bps = frame->header.bits_per_sample;
    const FLAC__int32 *in = buffer[0];
    if (r->decoded >= r->dec_count) return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    const uint64_t left = r->dec_count - r->decoded;
    const size_t use = left < samples ? (size_t)left : (size_t)samples;
    if (r->fl_on) gui_field_locate_push(&r->fl, in, use);
    const uint64_t base = r->dec_start + r->decoded;
    for (size_t i = 0; i < use; i++) {
        const uint64_t abs = base + i;
        if (abs < r->dst_from || abs >= r->dst_from + r->dst_n) continue;
        int32_t v = in[i];
        int16_t out;
        if (bps == 16) out = gui_playback_apply_conv16(r->conv, v);
        else if (bps == 8) out = (int16_t)(v << 4);
        else out = (int16_t)v;
        r->work[abs - r->dst_from] = out;
        r->dst_got = (size_t)(abs - r->dst_from) + 1;
    }
    r->decoded += use;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void rawwin_meta_cb(const FLAC__StreamDecoder *decoder,
                           const FLAC__StreamMetadata *metadata, void *client_data) {
    (void)decoder; (void)metadata; (void)client_data;
}

static void rawwin_error_cb(const FLAC__StreamDecoder *decoder,
                            FLAC__StreamDecoderErrorStatus status, void *client_data) {
    (void)decoder; (void)status; (void)client_data;
}

static bool rawwin_init(playback_rawwin_t *r) {
    r->res = (int16_t *)calloc(PLAYBACK_RAWWIN_MAX, sizeof(int16_t));
    r->work = (int16_t *)calloc(PLAYBACK_RAWWIN_MAX, sizeof(int16_t));
    if (!r->res || !r->work) return false;
    r->file = file_open_read_utf8(r->path);
    if (!r->file) return false;
    gui_playback_io_reset(&r->io, r->file, r, PLAYBACK_IO_SI_TOTAL_MOD);
    r->io.cancel = &r->stop;
    r->dec = FLAC__stream_decoder_new();
    if (!r->dec) return false;
    FLAC__stream_decoder_set_md5_checking(r->dec, false);
    if (FLAC__stream_decoder_init_stream(r->dec, gui_playback_io_read_cb, gui_playback_io_seek_cb,
            gui_playback_io_tell_cb, gui_playback_io_length_cb, gui_playback_io_eof_cb,
            rawwin_write_cb, rawwin_meta_cb, rawwin_error_cb, &r->io) !=
        FLAC__STREAM_DECODER_INIT_STATUS_OK)
        return false;
    if (!FLAC__stream_decoder_process_until_end_of_metadata(r->dec)) return false;
    r->dec_ready = true;
    return true;
}

static int rawwin_worker(void *arg) {
    playback_rawwin_t *r = (playback_rawwin_t *)arg;
    uint64_t done = 0;
    while (!atomic_load(&r->stop)) {
        const uint64_t seq = atomic_load(&r->req_seq);
        if (seq == done) {
            thrd_sleep_ms(4);
            continue;
        }
        rawwin_lock(r);
        const uint64_t start = r->req_start, pre = r->req_pre, total = r->req_total;
        const size_t count = r->req_count;
        const int mode = r->req_mode, lines = r->req_lines;
        const double rate = r->req_rate;
        r->conv = r->req_conv;
        rawwin_unlock(r);
        done = seq;
        if (!r->dec_ready && !rawwin_init(r)) {
            fprintf(stderr, "[PLAYBACK] Raw window: decoder init failed (FLAC files only)\n");
            atomic_store(&r->failed, true);
            break;
        }
        uint64_t from = start > pre ? start - pre : 0;
        uint64_t end = start + count;
        if (end > total) end = total;
        if (from >= end) continue;
        r->dec_start = from;
        r->dec_count = end - from;
        r->decoded = 0;
        r->dst_from = start;
        r->dst_n = count;
        r->dst_got = 0;
        r->fl_on = mode != 0;
        if (r->fl_on) gui_field_locate_begin(&r->fl, mode, rate, lines, from, (size_t)r->dec_count);
        if (!FLAC__stream_decoder_seek_absolute(r->dec, from)) {
            FLAC__stream_decoder_flush(r->dec);
            continue;
        }
        bool superseded = false;
        while (r->decoded < r->dec_count &&
               FLAC__stream_decoder_get_state(r->dec) != FLAC__STREAM_DECODER_END_OF_STREAM) {
            if (atomic_load(&r->stop)) break;
            if (atomic_load(&r->req_seq) != done) { superseded = true; break; }
            if (!FLAC__stream_decoder_process_single(r->dec)) break;
        }
        if (superseded || atomic_load(&r->stop)) continue;
        gui_field_mark_t marks[GUI_PLAYBACK_RAWWIN_MARKS];
        size_t nm = r->fl_on ? gui_field_locate_finish(&r->fl, marks, GUI_PLAYBACK_RAWWIN_MARKS) : 0;
        const int found_mode = r->fl_on ? r->fl.found_mode : 0, found_lines = r->fl_on ? r->fl.found_lines : 0;
        if (r->fl_on) gui_playback_note_measured(r == &s_rawwin[1] ? 1 : 0, &r->fl);
        rawwin_lock(r);
        int16_t *swap = r->res;
        r->res = r->work;
        r->work = swap;
        r->res_count = r->dst_got;
        r->res_start = start;
        r->res_rate = rate;
        memcpy(r->res_marks, marks, nm * sizeof(marks[0]));
        r->res_marks_n = nm;
        r->res_mode = found_mode;
        r->res_lines = found_lines;
        r->res_hs_n = r->fl_on ? r->fl.hs_n : 0;
        memcpy(r->res_hs_pos, r->fl.hs_pos, r->res_hs_n * sizeof(uint64_t));
        memcpy(r->res_hs_head, r->fl.hs_head, r->res_hs_n * sizeof(int));
        r->res_seq = done;
        rawwin_unlock(r);
    }
    return 0;
}

static void rawwin_shutdown(playback_rawwin_t *r) {
    if (r->worker_valid) {
        atomic_store(&r->stop, true);
        thrd_join(r->worker, NULL);
        r->worker_valid = false;
    }
    if (r->dec) {
        FLAC__stream_decoder_finish(r->dec);
        FLAC__stream_decoder_delete(r->dec);
    }
    if (r->file) fclose(r->file);
    free(r->res);
    free(r->work);
    gui_field_locate_free(&r->fl);
    memset(r, 0, sizeof(*r));
}
#endif

void gui_playback_request_raw_window(gui_app_t *app, int channel, uint64_t start, size_t count,
                                     size_t field_lead, int sync_mode, int lines_per_frame) {
    (void)app;
    if (channel != 0 && channel != 1) return;
#if LIBFLAC_ENABLED == 1
    playback_rawwin_t *r = &s_rawwin[channel];
    if (atomic_load(&r->failed) || count == 0) return;
    if (count > PLAYBACK_RAWWIN_MAX) count = PLAYBACK_RAWWIN_MAX;
    const double rate = channel == 0 ? (double)s_playback->info_a.real_sample_rate_hz
                                     : (double)s_playback->info_b.real_sample_rate_hz;
    const uint64_t total = channel == 0 ? s_playback->info_a.total_samples
                                        : s_playback->info_b.total_samples;
    FILE *file = channel == 1 ? s_playback->file_b : s_playback->file_a;
    if (!atomic_load(&s_playback->running) || !file || !(rate > 0.0) || total == 0) return;
    if (!r->worker_valid) {
        const char *session = channel == 1
            ? (s_playback->decode_path[1][0] ? s_playback->decode_path[1] : s_playback->info_b.filepath)
            : (s_playback->decode_path[0][0] ? s_playback->decode_path[0] : s_playback->info_a.filepath);
        snprintf(r->path, sizeof(r->path), "%s", session);
        atomic_store(&r->stop, false);
        atomic_flag_clear(&r->lock);
        if (thrd_create_with_priority(&r->worker, rawwin_worker, r, THRD_PRIORITY_NORMAL) != thrd_success) {
            atomic_store(&r->failed, true);
            return;
        }
        r->worker_valid = true;
    }
    rawwin_lock(r);
    r->req_start = start;
    r->req_count = count;
    r->req_pre = field_lead;
    r->req_total = total;
    r->req_mode = sync_mode;
    r->req_lines = (lines_per_frame == 525 || lines_per_frame == 625) ? lines_per_frame : 0;   // 0 = measured
    r->req_rate = rate;
    r->req_conv = s_playback->conv16_state[channel];
    atomic_fetch_add(&r->req_seq, 1);
    rawwin_unlock(r);
#else
    (void)start; (void)count; (void)field_lead; (void)sync_mode; (void)lines_per_frame;
#endif
}

bool gui_playback_poll_raw_window(gui_app_t *app, int channel, uint64_t seen_seq,
                                  int16_t *dst, size_t cap, gui_playback_raw_window_t *info) {
    (void)app;
    if ((channel != 0 && channel != 1) || !dst || !info) return false;
#if LIBFLAC_ENABLED == 1
    playback_rawwin_t *r = &s_rawwin[channel];
    if (!r->worker_valid) return false;
    bool fresh = false;
    rawwin_lock(r);
    if (r->res_seq != 0 && r->res_seq != seen_seq && r->res) {
        size_t n = r->res_count < cap ? r->res_count : cap;
        memcpy(dst, r->res, n * sizeof(int16_t));
        info->start = r->res_start;
        info->count = n;
        info->rate = r->res_rate;
        info->seq = r->res_seq;
        info->mark_count = r->res_marks_n;
        info->found_mode = r->res_mode;
        info->found_lines = r->res_lines;
        info->hs_n = r->res_hs_n;
        memcpy(info->hs_pos, r->res_hs_pos, r->res_hs_n * sizeof(uint64_t));
        memcpy(info->hs_head, r->res_hs_head, r->res_hs_n * sizeof(int));
        memcpy(info->marks, r->res_marks, r->res_marks_n * sizeof(r->res_marks[0]));
        fresh = true;
    }
    rawwin_unlock(r);
    return fresh;
#else
    (void)seen_seq; (void)cap;
    return false;
#endif
}

static void gui_playback_rawwin_shutdown_all(void) {
#if LIBFLAC_ENABLED == 1
    rawwin_shutdown(&s_rawwin[0]);
    rawwin_shutdown(&s_rawwin[1]);
#endif
}
