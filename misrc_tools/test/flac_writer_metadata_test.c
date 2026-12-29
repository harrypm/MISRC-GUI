/*
 * flac_writer_finish_with_metadata: metadata edits written in place
 * through the writer's own output handle.
 *
 * The case behind it (2026-12-14): recordings to a GVfs SMB share (the
 * Linux file manager's smb:// mount) kept the encoder's raw STREAMINFO
 * count under a kHz-rate header (a duration 1000x too long) and no
 * duration tags. The post-close finalize reopens the file read-write,
 * which GVfs refuses (ENOTSUP), and any second open of a file being
 * written there also breaks the write handle's seek-back. The writer now
 * edits a copy of the metadata it wrote and rewrites it through the
 * handle it already holds.
 *
 * Checks, with the output queue off and on: the edits reach the file
 * (STREAMINFO total + sample rate, an appended Vorbis comment); padding
 * absorbs the tag, so the file size and every audio byte match a plain
 * finish of the same input; an edit cancelled at the final call leaves
 * the file byte-identical to a plain finish.
 */
#include "../common/flac_writer.h"

#include <FLAC/metadata.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define TEST_SAMPLES 1500000u

typedef struct {
    bool cancel;
    bool saw_streaminfo;
    bool saw_tags;
} edit_t;

static bool edit_block(struct FLAC__StreamMetadata *block, void *user) {
    edit_t *e = (edit_t *)user;
    if (!block) return !e->cancel && e->saw_streaminfo && e->saw_tags;
    if (block->type == FLAC__METADATA_TYPE_STREAMINFO) {
        block->data.stream_info.total_samples = (TEST_SAMPLES + 500u) / 1000u;
        block->data.stream_info.sample_rate = 10000;
        e->saw_streaminfo = true;
    } else if (block->type == FLAC__METADATA_TYPE_VORBIS_COMMENT) {
        FLAC__StreamMetadata_VorbisComment_Entry entry;
        CHECK(FLAC__metadata_object_vorbiscomment_entry_from_name_value_pair(
            &entry, "RF_TOTAL_SAMPLES", "1500000"));
        CHECK(FLAC__metadata_object_vorbiscomment_append_comment(block, entry, false));
        e->saw_tags = true;
    }
    return true;
}

/* mode 0 = flac_writer_finish, 1 = with metadata, 2 = with a cancelled edit */
static bool encode(const char *path, size_t async_bytes, int mode) {
    FILE *out = fopen(path, "w+b");
    CHECK(out != NULL);
    flac_writer_config_t config = flac_writer_default_config();
    config.sample_rate = 40000;
    config.bits_per_sample = 12;
    config.compression_level = 1;
    config.blocksize = 65535;
    config.num_threads = 1;
    config.async_output_bytes = async_bytes;
    flac_writer_t *writer = flac_writer_create_stream(out, &config);
    CHECK(writer != NULL);
    int32_t *block = malloc(sizeof(int32_t) * 65536);
    CHECK(block != NULL);
    uint32_t state = 12345u;
    for (uint32_t done = 0; done < TEST_SAMPLES;) {
        uint32_t n = TEST_SAMPLES - done < 65536u ? TEST_SAMPLES - done : 65536u;
        for (uint32_t i = 0; i < n; i++) {
            state = state * 1664525u + 1013904223u;
            block[i] = (int32_t)((state >> 20) & 0xFFFu) - 2048;
        }
        CHECK(flac_writer_process(writer, block, n) == (int)n);
        done += n;
    }
    free(block);
    bool written = false;
    if (mode == 0) {
        CHECK(flac_writer_finish(writer) == FLAC_WRITER_OK);
    } else {
        edit_t e = { mode == 2, false, false };
        CHECK(flac_writer_finish_with_metadata(writer, edit_block, &e, &written) == FLAC_WRITER_OK);
        CHECK(e.saw_streaminfo && e.saw_tags);
    }
    CHECK(fclose(out) == 0);
    return written;
}

static unsigned char *slurp(const char *path, long *size) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    *size = ftell(f);
    CHECK(*size > 0);
    rewind(f);
    unsigned char *data = malloc((size_t)*size);
    CHECK(data != NULL);
    CHECK(fread(data, 1, (size_t)*size, f) == (size_t)*size);
    fclose(f);
    return data;
}

/* Offset of the first audio frame: after the metadata block whose header has
 * the last-block flag. */
static long audio_offset(const unsigned char *data, long size) {
    CHECK(size > 8 && memcmp(data, "fLaC", 4) == 0);
    long pos = 4;
    for (;;) {
        CHECK(pos + 4 <= size);
        bool last = (data[pos] & 0x80) != 0;
        long len = ((long)data[pos + 1] << 16) | ((long)data[pos + 2] << 8) | data[pos + 3];
        pos += 4 + len;
        if (last) return pos;
    }
}

static void run(size_t async_bytes) {
    const char *plain = "flac_writer_metadata_plain.flac";
    const char *edited = "flac_writer_metadata_edited.flac";
    const char *cancelled = "flac_writer_metadata_cancelled.flac";
    CHECK(!encode(plain, async_bytes, 0));
    CHECK(encode(edited, async_bytes, 1));
    CHECK(!encode(cancelled, async_bytes, 2));

    FLAC__StreamMetadata info;
    CHECK(FLAC__metadata_get_streaminfo(edited, &info));
    CHECK(info.data.stream_info.total_samples == 1500u);
    CHECK(info.data.stream_info.sample_rate == 10000u);
    CHECK(info.data.stream_info.max_blocksize == 65535u);
    FLAC__StreamMetadata *tags = NULL;
    CHECK(FLAC__metadata_get_tags(edited, &tags) && tags);
    CHECK(FLAC__metadata_object_vorbiscomment_find_entry_from(tags, 0, "RF_TOTAL_SAMPLES") >= 0);
    FLAC__metadata_object_delete(tags);

    long plain_size, edited_size, cancelled_size;
    unsigned char *p = slurp(plain, &plain_size);
    unsigned char *e = slurp(edited, &edited_size);
    unsigned char *c = slurp(cancelled, &cancelled_size);
    CHECK(edited_size == plain_size);
    long audio = audio_offset(p, plain_size);
    CHECK(audio_offset(e, edited_size) == audio);
    CHECK(memcmp(p + audio, e + audio, (size_t)(plain_size - audio)) == 0);
    CHECK(cancelled_size == plain_size && memcmp(p, c, (size_t)plain_size) == 0);
    free(p); free(e); free(c);
    remove(plain); remove(edited); remove(cancelled);
    printf("PASS in-place metadata finalize (output queue %s)\n", async_bytes ? "on" : "off");
}

int main(void) {
    run(0);
    run((size_t)2 * FLAC_WRITER_OUTPUT_CHUNK_BYTES);
    return 0;
}
