/*
 * MISRC FLAC Writer - Shared FLAC encoding library
 *
 * Provides a unified API for FLAC encoding used by both CLI and GUI tools.
 * Supports configurable bit depth, compression, multi-threading, and seektables.
 */

#ifndef FLAC_WRITER_H
#define FLAC_WRITER_H

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>

/* ============================================================================
 * Error Codes
 * ============================================================================ */
typedef enum {
    FLAC_WRITER_OK = 0,
    FLAC_WRITER_ERR_ALLOC,           // Failed to allocate encoder
    FLAC_WRITER_ERR_CONFIG,          // Failed to configure encoder
    FLAC_WRITER_ERR_THREADS,         // Failed to set thread count
    FLAC_WRITER_ERR_AFFINITY,        // Failed to parse/apply CPU affinity
    FLAC_WRITER_ERR_SEEKTABLE,       // Failed to create seektable
    FLAC_WRITER_ERR_INIT,            // Failed to initialize encoder
    FLAC_WRITER_ERR_PROCESS,         // Failed during encoding
    FLAC_WRITER_ERR_FINISH,          // Failed during finalization
    FLAC_WRITER_ERR_DISABLED         // FLAC support not compiled in
} flac_writer_error_t;

/* ============================================================================
 * Callback Types
 * ============================================================================ */

// Error reporting callback - allows consumer to handle errors their own way
// CLI: fprintf(stderr, ...)
// GUI: gui_app_set_status(app, ...)
typedef void (*flac_error_callback_t)(
    void *user_data,
    flac_writer_error_t error,
    const char *message
);

// Bytes written callback - for tracking compressed output size
// GUI uses this to update atomic counter for compression ratio display
typedef void (*flac_bytes_written_callback_t)(
    void *user_data,
    size_t bytes_written
);

/* ============================================================================
 * Configuration Structure
 * ============================================================================ */
typedef struct {
    // Core encoder settings
    uint32_t sample_rate;            // Sample rate in Hz (default: 40000)
    uint8_t bits_per_sample;         // 8, 12, or 16 (default: 16)
    uint8_t compression_level;       // 0-8 (default: 1)
    uint32_t blocksize;              // 16-65535 (default: 0 = libFLAC's choice)
    bool verify;                     // Enable verification (default: false)

    // Multi-threading (FLAC API v14+, requires libflac >= 1.5.0)
    uint32_t num_threads;            // 0 = auto-detect, 1 = single-threaded

    // CPU affinity for encoder work threads on Linux and supported Windows builds.
    // When enabled, caller can pin FLAC worker context to selected CPUs.
    bool affinity_enabled;           // Linux and supported Windows builds
    char affinity_cpu_list[64];      // e.g. "10-17,20"

    // Seektable configuration
    bool enable_seektable;           // Generate seektable metadata (default: true)
    uint32_t seektable_spacing;      // Samples between seek points (0 = default: 1<<18)

    // Callbacks (all optional - NULL disables)
    flac_error_callback_t error_cb;
    flac_bytes_written_callback_t bytes_cb;
    void *callback_user_data;        // Passed to all callbacks

    /* Optional client-owned file sink for M-Client Local Save. NULL = stdio. */
    size_t (*sink_write)(const void *data, size_t size, size_t count, FILE *file);
    int (*sink_seek)(FILE *file, int64_t offset, int whence);
    int64_t (*sink_tell)(FILE *file);

    /* Background output queue (stream mode; default 0 = off).
     * Off: libFLAC's write callback writes each frame on the thread that
     * calls flac_writer_process(), the thread that also runs verify, so a
     * slow or stalling target (ntfs-3g, SMB, USB disks, SD cards) stalls the
     * encoder itself.
     * On: the callback copies the output into FLAC_WRITER_OUTPUT_CHUNK_BYTES
     * chunks and a thread of the writer's own writes whole chunks to the
     * file (sink_write when set, else fwrite). The encoder only waits when
     * this many bytes are allocated to the queue. Chunks are allocated as
     * the backlog grows and freed as it drains, so memory follows the
     * backlog, not the limit. Rounded down to whole chunks, at least two.
     * libFLAC's metadata update at finish drains the queue first. A failed
     * write fails the next process() call, as a direct write would. */
    size_t async_output_bytes;
} flac_writer_config_t;

#define FLAC_WRITER_OUTPUT_CHUNK_BYTES ((size_t)8 * 1024 * 1024)

/* The output queue's state (flac_writer_get_output_stats). */
typedef struct {
    size_t limit_bytes;        // queue size (0 = off: direct writes)
    size_t queued_bytes;       // handed to the queue, not on the file yet
    size_t peak_bytes;         // most bytes queued at once
    uint64_t encoder_waits;    // times the encoder found the queue full
    double encoder_wait_s;     // time the encoder spent waiting for room
    double longest_write_s;    // longest single chunk write (a target stall)
} flac_writer_output_stats_t;

/* ============================================================================
 * Writer Context (Opaque)
 * ============================================================================ */
typedef struct flac_writer flac_writer_t;

/* ============================================================================
 * API Functions
 * ============================================================================ */

// Create default configuration with sensible defaults
// Returns config: 40kHz, 16-bit, level 1, no verify, auto threads, seektable enabled
flac_writer_config_t flac_writer_default_config(void);

// Create writer and initialize encoder for FILE* output
// Uses FLAC__stream_encoder_init_FILE (CLI-style, simpler)
// The FILE* is NOT owned by the writer - caller must close it
flac_writer_t *flac_writer_create_file(
    FILE *output_file,
    const flac_writer_config_t *config
);

// Create writer and initialize encoder with stream callbacks
// Uses FLAC__stream_encoder_init_stream (GUI-style, enables byte tracking)
// The FILE* is NOT owned by the writer - caller must close it
flac_writer_t *flac_writer_create_stream(
    FILE *output_file,
    const flac_writer_config_t *config
);

// Process samples - samples are in int32_t format
// For 12-bit: samples should be sign-extended 12-bit values in int32_t
// For 16-bit: samples should be sign-extended 16-bit values in int32_t
// Returns number of samples successfully processed, or -1 on error
int flac_writer_process(
    flac_writer_t *writer,
    const int32_t *samples,
    uint32_t num_samples
);

// Process int16_t samples (convenience function)
// Internally converts to int32_t and calls flac_writer_process
// Use this when your buffer contains int16_t data
int flac_writer_process_int16(
    flac_writer_t *writer,
    const int16_t *samples,
    uint32_t num_samples
);

// Finalize encoding and clean up (writes final frames, fixes seektable)
// Returns FLAC_WRITER_OK on success
// After this call, the writer is destroyed and should not be used
flac_writer_error_t flac_writer_finish(flac_writer_t *writer);

// Finish like flac_writer_finish, then let the caller edit the file's
// metadata blocks and write them back IN PLACE through the writer's own
// output handle (stream mode only; the caller still closes the FILE).
//
// Why: the usual post-close edit reopens the finished file read-write,
// which FUSE network mounts refuse (GVfs SMB: ENOTSUP on O_RDWR, and any
// second open of the file, even read-only, also stops the still-open write
// handle from seeking back). The writer keeps an in-memory copy of every
// byte it wrote before the first audio frame (including libFLAC's own
// metadata update at finish), parses the metadata chain from that copy,
// calls edit(block, user) for each block in file order, then edit(NULL,
// user) once (returning false there, or for any block, cancels the write),
// and rewrites the chain through the output handle with seek + write only.
// Padding absorbs size changes; when it cannot, nothing is written.
// *metadata_written reports whether the edited metadata reached the file:
// false means the caller should use its own fallback. The return value is
// the encode result, as flac_writer_finish returns it.
struct FLAC__StreamMetadata;
typedef bool (*flac_writer_metadata_edit_t)(struct FLAC__StreamMetadata *block, void *user);
flac_writer_error_t flac_writer_finish_with_metadata(flac_writer_t *writer,
                                                     flac_writer_metadata_edit_t edit,
                                                     void *user,
                                                     bool *metadata_written);

// Abort without finalizing (useful for error paths)
// Does not write final frames or fix seektable
void flac_writer_abort(flac_writer_t *writer);

// Get last error message (for detailed diagnostics)
const char *flac_writer_get_error_string(flac_writer_t *writer);

// Get total samples written so far
uint64_t flac_writer_get_samples_written(flac_writer_t *writer);

// Get total compressed bytes written so far (stream mode only)
uint64_t flac_writer_get_bytes_written(flac_writer_t *writer);

// The output queue's state (all zero when it is off). Safe from any thread
// while the writer exists.
void flac_writer_get_output_stats(flac_writer_t *writer, flac_writer_output_stats_t *stats);

// Check if FLAC support is compiled in
bool flac_writer_available(void);

// Get FLAC library version string (for diagnostics)
const char *flac_writer_get_flac_version(void);

// Check if multi-threading is available (requires FLAC API v14+)
bool flac_writer_multithreading_available(void);

// Check if CPU affinity control is supported on this platform.
bool flac_writer_affinity_supported(void);

#ifdef _WIN32
// Returns NULL when affinity is available, or a message for the settings UI.
const char *flac_writer_affinity_unavailable_reason(void);
#endif

// Validate a CPU list/range for Linux or a supported Windows build (e.g. "10-17,20").
// On success returns true. On failure returns false and writes a message.
bool flac_writer_validate_affinity_cpu_list(
    const char *cpu_list,
    char *error_message,
    size_t error_message_size
);

// Apply configured CPU affinity to the current thread.
// Call on the writer thread before encoding starts.
flac_writer_error_t flac_writer_apply_thread_affinity(flac_writer_t *writer);

#endif // FLAC_WRITER_H
