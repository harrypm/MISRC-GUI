/*
 * HSDAOH mode polarity: every libhsdaoh 12-bit code, packed by
 * gui_hsdaoh_field.h and decoded by the extraction function the GUI picks
 * (gui_extract.c: get_conv_function(0, 0, 0, 0, 1, 1)), must come out as the
 * ADC's own reading, the same way up as the DdD / FX3 backends.
 */
#include "../misrc_gui/input/gui_hsdaoh_field.h"
#include "../common/extract.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #condition); \
        return 1; \
    } \
} while (0)

#define CODES 4096

// DdD's ring packing, as gui_ddd.h DDD_PACK_12BIT (that header needs ENABLE_DDD
// and gui_app.h, so it is restated here).
#define DDD_PACK_12BIT_REF(sample10) ((uint32_t)(4095 - ((uint32_t)(sample10) << 2)))

static _Alignas(32) uint32_t s_words[CODES];
static _Alignas(32) int16_t s_out_a[CODES];
static _Alignas(32) int16_t s_out_b[CODES];
static _Alignas(32) uint8_t s_aux[CODES];

static int decode(conv_function_t fn)
{
    size_t clip[2] = {0, 0};
    uint16_t peak[2] = {0, 0};
    memset(s_out_a, 0x55, sizeof(s_out_a));
    memset(s_out_b, 0x55, sizeof(s_out_b));
    fn(s_words, CODES, clip, s_aux, s_out_a, s_out_b, peak);
    return 0;
}

int main(void)
{
    // The A+B function gui_extract.c uses for every hsdaoh capture.
    conv_function_t gui_fn = get_conv_function(0, 0, 0, 0, (void *)1, (void *)1);
    CHECK(gui_fn != NULL);

    // Offset binary (PIO_12BIT, PIO_12BIT_DUAL, FPGA_12BIT_DUAL): code - 2048.
    // B carries the reversed ramp so a lane swap or a shared mask shows up.
    const uint16_t mask_u = gui_hsdaoh_field_mask(false);
    for (int c = 0; c < CODES; c++) {
        s_words[c] = gui_hsdaoh_field((uint16_t)c, mask_u) |
                     (gui_hsdaoh_field((uint16_t)(4095 - c), mask_u) << 20);
    }
    for (int pass = 0; pass < 2; pass++) {
        CHECK(decode(pass ? gui_fn : (conv_function_t)extract_AB_C) == 0);
        for (int c = 0; c < CODES; c++) {
            if (s_out_a[c] != c - 2048 || s_out_b[c] != 2047 - c) {
                fprintf(stderr, "%s offset binary code %d: A %d (want %d) B %d (want %d)\n",
                        pass ? "GUI" : "C", c, s_out_a[c], c - 2048, s_out_b[c], 2047 - c);
                return 1;
            }
        }
    }
    // Upright: the lowest code is the most negative sample (CVBS sync tip).
    CHECK(s_out_a[0] == -2048 && s_out_a[4095] == 2047);

    // Two's complement (PIO_DUALCHAN_12BIT reports is_signed).
    const uint16_t mask_s = gui_hsdaoh_field_mask(true);
    for (int c = 0; c < CODES; c++) {
        uint32_t field = gui_hsdaoh_field((uint16_t)c, mask_s);
        s_words[c] = field | (field << 20);
    }
    CHECK(decode(gui_fn) == 0);
    for (int c = 0; c < CODES; c++) {
        int want = c < 2048 ? c : c - 4096;
        if (s_out_a[c] != want || s_out_b[c] != want) {
            fprintf(stderr, "signed code %d: A %d B %d (want %d)\n",
                    c, s_out_a[c], s_out_b[c], want);
            return 1;
        }
    }

    // Same ring field as DdD's 10-bit codes at the same level.
    for (uint32_t s10 = 0; s10 < 1024; s10++) {
        CHECK(gui_hsdaoh_field((uint16_t)(s10 << 2), mask_u) == DDD_PACK_12BIT_REF(s10));
    }

    // Bits above the 12-bit code never reach the aux byte or channel B.
    CHECK(gui_hsdaoh_field(0xF000u, mask_u) == 0x0FFFu);
    CHECK(gui_hsdaoh_field(0xFFFFu, mask_s) == 0x0800u);

    printf("gui_hsdaoh_field: OK\n");
    return 0;
}
