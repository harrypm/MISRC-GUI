/*
 * MISRC GUI - HSDAOH mode (upstream libhsdaoh backend) sample -> capture ring field.
 *
 * The capture ring holds MISRC words (A in bits 0-11, B in bits 20-31), and
 * extract.c decodes every field as 2047 - field, because the MISRC front end
 * inverts. Every other backend stores 2047 - sample to match (CXADC, DdD, FX3,
 * Magewell, RTL-SDR, Test Gen, Playback).
 *
 * libhsdaoh hands over the ADC's own 12-bit code: offset binary (0..4095,
 * mid-scale 2048) or, when data_info->is_signed, two's complement. Before
 * this helper the code went into the ring as it came, so extraction showed
 * HSDAOH captures upside down (CVBS sync tips at the top), on screen and in
 * recordings.
 *
 *   offset binary: 2047 - (code - 2048) = 4095 - code = code ^ 0xFFF
 *   signed:        2047 - sign_extend(code)          = code ^ 0x7FF
 */
#ifndef GUI_HSDAOH_FIELD_H
#define GUI_HSDAOH_FIELD_H

#include <stdbool.h>
#include <stdint.h>

// XOR mask that turns one libhsdaoh 12-bit code into a ring field.
static inline uint16_t gui_hsdaoh_field_mask(bool is_signed)
{
    return is_signed ? 0x07FFu : 0x0FFFu;
}

// Ring field for one libhsdaoh sample (bits above the 12-bit code are dropped).
static inline uint32_t gui_hsdaoh_field(uint16_t code, uint16_t mask)
{
    return (uint32_t)((code ^ mask) & 0x0FFFu);
}

#endif
