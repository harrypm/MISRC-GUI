/*
 * Line CRC: the folded (PCLMULQDQ / PMULL) path must give the table's value
 * for every length and alignment, since a wrong CRC fails every line of a
 * capture.
 */

#include "frame_crc16.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s failed\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

int main(void)
{
    enum { SIZE = 16384 };
    static uint8_t data[SIZE + 64];
    uint32_t rng = 0x1234567u;
    for (size_t i = 0; i < sizeof(data); i++) {
        rng = rng * 1664525u + 1013904223u;
        data[i] = (uint8_t)(rng >> 24);
    }

    /* Reference value of CRC-16/CCITT-FALSE and of the hsdaoh table. */
    const uint8_t check[] = "123456789";
    CHECK(frame_crc16_table(0xffff, check, 9) == 0x29b1);
    CHECK(frame_crc16(check, 9) == 0x29b1);
    CHECK(crc16_ccitt(check, 9) == 0x29b1);
    CHECK(frame_crc16(data, 0) == 0xffff);

    /* Dispatching entry point: every short length, then line-sized ones,
     * at every alignment of the 16-byte blocks. */
    for (size_t offset = 0; offset < 17; offset++) {
        for (size_t len = 0; len <= 600; len++) {
            CHECK(frame_crc16(data + offset, len) == frame_crc16_table(0xffff, data + offset, len));
        }
        const size_t lines[] = {1280 * 2, 1920 * 2, 1920 * 2 + 1, 3840 * 2, 4095, 4096, 4097, SIZE};
        for (size_t n = 0; n < sizeof(lines) / sizeof(lines[0]); n++) {
            CHECK(frame_crc16(data + offset, lines[n]) ==
                  crc16_ccitt(data + offset, lines[n]));
        }
    }

#if FRAME_CRC16_HAVE_FOLD
    if (frame_crc16_cpu_has_fold()) {
        /* The folded path itself, not just whatever the dispatcher chose. */
        CHECK(frame_crc16_fold_usable());
        for (size_t len = FRAME_CRC16_FOLD_MIN; len <= 4100; len += (len < 300 ? 1 : 37)) {
            CHECK(frame_crc16_fold(data + 3, len) == frame_crc16_table(0xffff, data + 3, len));
        }
        /* A single flipped bit anywhere in a line changes the CRC. */
        uint16_t clean = frame_crc16_fold(data, 3840);
        for (size_t byte = 0; byte < 3840; byte += 97) {
            data[byte] ^= 0x04;
            CHECK(frame_crc16_fold(data, 3840) != clean);
            data[byte] ^= 0x04;
        }
        puts("frame crc16: ok (folded path)");
        return 0;
    }
#endif
    puts("frame crc16: ok (table only)");
    return 0;
}
