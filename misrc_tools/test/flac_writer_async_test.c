/*
 * The FLAC writer's background output queue (config.async_output_bytes).
 *
 * The case behind it (2026-12-04): libFLAC calls the write callback on the
 * thread that encodes and verifies, so every write to a slow target (a
 * 20 TB NTFS disk through ntfs-3g) stalled the encoder; channel A reached
 * half of real time and the capture failed. With the queue, a thread of
 * the writer's own does the writes.
 *
 * Checks: the file is byte-identical to direct writes (frames, seektable,
 * STREAMINFO rewritten at finish); a slow target makes the encoder wait
 * only when the queue is full; a failed write fails the encode instead of
 * leaving a gap; abort and the smallest queue work; the result decodes with
 * a good MD5.
 */
#include "../common/flac_writer.h"

#include <FLAC/stream_decoder.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
static void pause_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static void pause_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

/* 16-bit white noise barely compresses: about 2 bytes per sample, so the
 * output spans several 8 MB chunks. */
enum { SAMPLES = 20 * 1000 * 1000 + 4321, BLOCK = 1048576 };

static uint32_t next_random(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static int32_t sample_at(uint32_t *state) {
    return (int32_t)(int16_t)(next_random(state) >> 16);
}

/* A file sink that can be slow or fail, as a stalling or full target. */
typedef struct {
    size_t written;
    size_t fail_after;  /* 0 = never */
    int slow_ms;
    unsigned calls;
    flac_writer_t *gate;  /* first write holds until this writer's encoder waited */
} sink_t;
static sink_t g_sink;

static size_t test_sink_write(const void *data, size_t size, size_t count, FILE *file) {
    size_t bytes = size * count;
    g_sink.calls++;
    if (g_sink.gate && g_sink.calls == 1) {
        /* a stalled target: the queue fills and the encoder has to wait,
         * however fast the encoder runs on this machine (or under TSan) */
        for (int i = 0; i < 20000; i++) {
            flac_writer_output_stats_t stats;
            flac_writer_get_output_stats(g_sink.gate, &stats);
            if (stats.encoder_waits > 0) break;
            pause_ms(1);
        }
    }
    if (g_sink.slow_ms) pause_ms(g_sink.slow_ms);
    if (g_sink.fail_after && g_sink.written + bytes > g_sink.fail_after) {
        errno = ENOSPC;
        return 0;
    }
    size_t n = fwrite(data, size, count, file);
    g_sink.written += n * size;
    return n;
}

static int test_sink_seek(FILE *file, int64_t offset, int whence) {
    return fseek(file, (long)offset, whence);
}

static int64_t test_sink_tell(FILE *file) {
    return (int64_t)ftell(file);
}

static char g_last_error[256];
static void record_error(void *user, flac_writer_error_t error, const char *message) {
    (void)user;
    (void)error;
    snprintf(g_last_error, sizeof(g_last_error), "%s", message);
}

typedef struct {
    size_t async_bytes;
    bool use_sink;
    int slow_ms;
    size_t fail_after;
    bool abort_early;
    bool gate;
} run_t;

typedef struct {
    FILE *file;
    bool process_failed;
    flac_writer_error_t finish;
    flac_writer_output_stats_t stats;
} result_t;

static result_t encode(const run_t *run) {
    result_t result = {0};
    int32_t *block = malloc(BLOCK * sizeof(int32_t));
    CHECK(block != NULL);
    result.file = tmpfile();
    CHECK(result.file != NULL);
    memset(&g_sink, 0, sizeof(g_sink));
    g_sink.slow_ms = run->slow_ms;
    g_sink.fail_after = run->fail_after;
    g_last_error[0] = '\0';

    flac_writer_config_t config = flac_writer_default_config();
    config.sample_rate = 40000;
    config.bits_per_sample = 16;
    config.compression_level = 0;
    config.num_threads = 2;
    config.enable_seektable = true;
    config.error_cb = record_error;
    config.async_output_bytes = run->async_bytes;
    if (run->use_sink) {
        config.sink_write = test_sink_write;
        config.sink_seek = test_sink_seek;
        config.sink_tell = test_sink_tell;
    }
    flac_writer_t *writer = flac_writer_create_stream(result.file, &config);
    CHECK(writer != NULL);
    if (run->gate) g_sink.gate = writer;

    uint32_t state = 12345;
    for (uint32_t done = 0; done < SAMPLES;) {
        uint32_t n = SAMPLES - done < BLOCK ? SAMPLES - done : BLOCK;
        for (uint32_t i = 0; i < n; i++) block[i] = sample_at(&state);
        if (flac_writer_process(writer, block, n) < 0) {
            result.process_failed = true;
            break;
        }
        done += n;
        if (run->abort_early && done >= 2 * BLOCK) break;
    }
    flac_writer_get_output_stats(writer, &result.stats);
    if (run->abort_early) {
        flac_writer_abort(writer);
        result.finish = FLAC_WRITER_OK;
    } else {
        result.finish = flac_writer_finish(writer);
    }
    g_sink.gate = NULL;  /* the queue thread has ended */
    fflush(result.file);
    free(block);
    return result;
}

static unsigned char *slurp(FILE *file, long *size) {
    CHECK(fseek(file, 0, SEEK_END) == 0);
    *size = ftell(file);
    CHECK(*size > 0);
    unsigned char *data = malloc((size_t)*size);
    CHECK(data != NULL);
    rewind(file);
    CHECK(fread(data, 1, (size_t)*size, file) == (size_t)*size);
    return data;
}

static void check_identical(FILE *a, FILE *b) {
    long size_a, size_b;
    unsigned char *data_a = slurp(a, &size_a);
    unsigned char *data_b = slurp(b, &size_b);
    CHECK(size_a == size_b);
    CHECK(memcmp(data_a, data_b, (size_t)size_a) == 0);
    free(data_a);
    free(data_b);
}

/* Decode with MD5 checking: every sample back, in order. */
typedef struct {
    uint32_t state;
    uint64_t samples;
    bool mismatch;
} decode_t;

static FLAC__StreamDecoderWriteStatus decode_write(const FLAC__StreamDecoder *decoder,
                                                   const FLAC__Frame *frame,
                                                   const FLAC__int32 *const buffer[],
                                                   void *user) {
    (void)decoder;
    decode_t *decode = user;
    for (uint32_t i = 0; i < frame->header.blocksize; i++) {
        if (buffer[0][i] != sample_at(&decode->state)) decode->mismatch = true;
    }
    decode->samples += frame->header.blocksize;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void decode_error(const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status,
                         void *user) {
    (void)decoder;
    (void)user;
    fprintf(stderr, "decode error: %s\n", FLAC__StreamDecoderErrorStatusString[status]);
    exit(EXIT_FAILURE);
}

static void check_decodes(FILE *file) {
    decode_t decode = { .state = 12345 };
    FLAC__StreamDecoder *decoder = FLAC__stream_decoder_new();
    CHECK(decoder != NULL);
    CHECK(FLAC__stream_decoder_set_md5_checking(decoder, true));
    rewind(file);
    /* init_FILE takes the FILE over; hand it a duplicate handle's worth by
     * reopening is not portable, so decode the caller's FILE last */
    CHECK(FLAC__stream_decoder_init_FILE(decoder, file, decode_write, NULL, decode_error, &decode) ==
          FLAC__STREAM_DECODER_INIT_STATUS_OK);
    CHECK(FLAC__stream_decoder_process_until_end_of_stream(decoder));
    CHECK(FLAC__stream_decoder_get_total_samples(decoder) == SAMPLES);
    CHECK(FLAC__stream_decoder_finish(decoder));  /* false on an MD5 mismatch */
    FLAC__stream_decoder_delete(decoder);         /* closes the FILE */
    CHECK(decode.samples == SAMPLES);
    CHECK(!decode.mismatch);
}

int main(void) {
    const size_t mb = 1024 * 1024;

    /* direct writes: the reference */
    run_t direct = {0};
    result_t reference = encode(&direct);
    CHECK(!reference.process_failed && reference.finish == FLAC_WRITER_OK);
    CHECK(reference.stats.limit_bytes == 0 && reference.stats.peak_bytes == 0);

    /* queue on stdio, room for the whole output: identical */
    run_t roomy = { .async_bytes = 256 * mb };
    result_t queued = encode(&roomy);
    CHECK(!queued.process_failed && queued.finish == FLAC_WRITER_OK);
    CHECK(queued.stats.limit_bytes == 256 * mb);
    check_identical(reference.file, queued.file);
    fclose(queued.file);

    /* the smallest queue (requests below two chunks round up to two) on a
     * target that stalls, then takes 40 ms per write: the encoder waits for
     * room, the queue never holds more than its limit, the file is
     * identical */
    run_t slow = { .async_bytes = 1, .use_sink = true, .slow_ms = 40, .gate = true };
    result_t stalled = encode(&slow);
    CHECK(!stalled.process_failed && stalled.finish == FLAC_WRITER_OK);
    CHECK(stalled.stats.limit_bytes == 2 * FLAC_WRITER_OUTPUT_CHUNK_BYTES);
    CHECK(stalled.stats.peak_bytes > 0 && stalled.stats.peak_bytes <= stalled.stats.limit_bytes);
    CHECK(stalled.stats.encoder_waits > 0 && stalled.stats.encoder_wait_s > 0.0);
    CHECK(stalled.stats.longest_write_s >= 0.035);
    /* whole chunks: far fewer writes than libFLAC's frames */
    CHECK(g_sink.calls < 64);
    check_identical(reference.file, stalled.file);
    printf("slow target: peak %.0f MB of %.0f MB, encoder waited %.2f s (%llu times), "
           "longest write %.0f ms\n",
           (double)stalled.stats.peak_bytes / (double)mb, (double)stalled.stats.limit_bytes / (double)mb,
           stalled.stats.encoder_wait_s, (unsigned long long)stalled.stats.encoder_waits,
           stalled.stats.longest_write_s * 1000.0);
    check_decodes(stalled.file);  /* closes it */

    /* the target fills up after 20 MB: the encode fails with the reason,
     * nothing after the failed chunk is written, no hang */
    run_t full = { .async_bytes = 64 * mb, .use_sink = true, .fail_after = 20 * mb };
    result_t failed = encode(&full);
    CHECK(failed.process_failed || failed.finish != FLAC_WRITER_OK);
    CHECK(strstr(g_last_error, "FLAC output write failed") != NULL ||
          strstr(g_last_error, "FLAC finish error") != NULL);
    CHECK(g_sink.written <= 20 * mb && g_sink.written % FLAC_WRITER_OUTPUT_CHUNK_BYTES == 0);
    printf("full target: \"%s\", %zu MB written\n", g_last_error, g_sink.written / mb);
    fclose(failed.file);

    /* abort with data queued: returns, writes what was queued */
    run_t aborted = { .async_bytes = 64 * mb, .use_sink = true, .slow_ms = 20, .abort_early = true };
    result_t gone = encode(&aborted);
    CHECK(!gone.process_failed);
    CHECK(g_sink.written > 0);
    fclose(gone.file);

    check_decodes(reference.file);  /* closes it */
    puts("FLAC output queue: identical files, waits only when full, write errors fail the encode, "
         "abort and the smallest queue work passed");
    return 0;
}
