/*
 * MISRC Common - CRC of hsdaoh video lines
 *
 * CRC-16/CCITT-FALSE (polynomial 0x1021, initial value 0xFFFF, not
 * reflected) of one video line, as the hsdaoh FPGA core computes it.
 *
 * A capture checks every line: about 250 MB/s at 1080p60. The byte-wise
 * table needs most of one core for that on a desktop CPU and more than a
 * frame period on small ARM cores, so the line CRC uses carry-less
 * multiply folding where the CPU has it (PCLMULQDQ on x86-64, PMULL on
 * ARM64) and the table everywhere else. Both give the same value.
 *
 * The folding is adapted from libhsdaoh's crc_simd.c (Copyright (c) 2024,
 * BSD-3-Clause), after Intel's "Fast CRC Computation for Generic
 * Polynomials Using PCLMULQDQ Instruction".
 */

#ifndef MISRC_FRAME_CRC16_H
#define MISRC_FRAME_CRC16_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <hsdaoh_crc.h>

/* Byte-wise table CRC continuing from `crc`. */
static inline uint16_t frame_crc16_table(uint16_t crc, const uint8_t *data, size_t len)
{
    while (len-- > 0) {
        crc = (uint16_t)((crc << 8) ^ ccitt_hash[((crc >> 8) ^ *(data++)) & 0x00ff]);
    }
    return crc;
}

/* Folding constants: x^192 mod P (high lane) and x^128 mod P (low lane). */
#define FRAME_CRC16_K_HI UINT64_C(0x650b)
#define FRAME_CRC16_K_LO UINT64_C(0xaefc)
/* Shortest input the folded path handles: two 16-byte blocks. */
#define FRAME_CRC16_FOLD_MIN 32u

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
/*-----------------------------------------------------------------------------
 * x86-64: PCLMULQDQ, selected at run time
 *-----------------------------------------------------------------------------*/
#include <immintrin.h>
#define FRAME_CRC16_HAVE_FOLD 1

static inline bool frame_crc16_cpu_has_fold(void)
{
    return __builtin_cpu_supports("pclmul") && __builtin_cpu_supports("ssse3");
}

__attribute__((target("pclmul,ssse3")))
static uint16_t frame_crc16_fold(const uint8_t *data, size_t len)
{
    /* The CRC is not reflected: reverse each block so the first byte is the
     * most significant one. */
    const __m128i reverse = _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8,
                                          7, 6, 5, 4, 3, 2, 1, 0);
    const __m128i k = _mm_set_epi64x((long long)FRAME_CRC16_K_HI,
                                     (long long)FRAME_CRC16_K_LO);
    size_t blocks = len / 16;

    __m128i acc = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)data), reverse);
    /* Initial value 0xFFFF at the most significant end. */
    acc = _mm_xor_si128(acc, _mm_set_epi64x((long long)(UINT64_C(0xffff) << 48), 0));
    data += 16;

    for (size_t block = 1; block < blocks; block++) {
        __m128i next = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)data), reverse);
        __m128i hi = _mm_clmulepi64_si128(acc, k, 0x11);
        __m128i lo = _mm_clmulepi64_si128(acc, k, 0x00);
        acc = _mm_xor_si128(_mm_xor_si128(hi, lo), next);
        data += 16;
    }

    /* Reduce the folded 128 bits and the unfolded tail with the table. */
    uint8_t tail[32];
    size_t rest = len % 16;
    _mm_storeu_si128((__m128i *)tail, _mm_shuffle_epi8(acc, reverse));
    memcpy(tail + 16, data, rest);
    return frame_crc16_table(0, tail, 16 + rest);
}

#elif defined(__aarch64__) && \
      (defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO) || \
       (defined(__linux__) && defined(__GNUC__) && !defined(__clang__)))
/*-----------------------------------------------------------------------------
 * ARM64: PMULL. Part of the build baseline on Apple Silicon and with
 * -march=...+crypto; otherwise (GCC on Linux) built for this one function
 * and selected at run time, as boards without the crypto extension exist.
 *-----------------------------------------------------------------------------*/
#include <arm_neon.h>
#define FRAME_CRC16_HAVE_FOLD 1

#if defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO)
#define FRAME_CRC16_FOLD_TARGET
static inline bool frame_crc16_cpu_has_fold(void) { return true; }
#else
#include <sys/auxv.h>
#ifndef HWCAP_PMULL
#define HWCAP_PMULL (1UL << 4)
#endif
#define FRAME_CRC16_FOLD_TARGET __attribute__((target("+crypto")))
static inline bool frame_crc16_cpu_has_fold(void)
{
    return (getauxval(AT_HWCAP) & HWCAP_PMULL) != 0;
}
#endif

FRAME_CRC16_FOLD_TARGET
static uint16_t frame_crc16_fold(const uint8_t *data, size_t len)
{
    const poly64x2_t k = vreinterpretq_p64_u64(
        vcombine_u64(vcreate_u64(FRAME_CRC16_K_LO), vcreate_u64(FRAME_CRC16_K_HI)));
    size_t blocks = len / 16;

    /* The CRC is not reflected: reverse each block so the first byte is the
     * most significant one. */
    uint8x16_t bytes = vrev64q_u8(vld1q_u8(data));
    uint64x2_t acc = vreinterpretq_u64_u8(vextq_u8(bytes, bytes, 8));
    /* Initial value 0xFFFF at the most significant end. */
    acc = veorq_u64(acc, vcombine_u64(vcreate_u64(0), vcreate_u64(UINT64_C(0xffff) << 48)));
    data += 16;

    for (size_t block = 1; block < blocks; block++) {
        bytes = vrev64q_u8(vld1q_u8(data));
        uint64x2_t next = vreinterpretq_u64_u8(vextq_u8(bytes, bytes, 8));
        poly64x2_t acc_p = vreinterpretq_p64_u64(acc);
        uint64x2_t hi = vreinterpretq_u64_p128(vmull_high_p64(acc_p, k));
        uint64x2_t lo = vreinterpretq_u64_p128(
            vmull_p64(vgetq_lane_p64(acc_p, 0), vgetq_lane_p64(k, 0)));
        acc = veorq_u64(veorq_u64(hi, lo), next);
        data += 16;
    }

    /* Reduce the folded 128 bits and the unfolded tail with the table. */
    uint8_t tail[32];
    size_t rest = len % 16;
    bytes = vrev64q_u8(vreinterpretq_u8_u64(acc));
    vst1q_u8(tail, vextq_u8(bytes, bytes, 8));
    memcpy(tail + 16, data, rest);
    return frame_crc16_table(0, tail, 16 + rest);
}

#else
#define FRAME_CRC16_HAVE_FOLD 0
#endif

#if FRAME_CRC16_HAVE_FOLD
/* True when the folded path is usable: the CPU has the instructions and the
 * path reproduces the table on a line-sized pattern. The comparison runs
 * once, so a toolchain or CPU that gets the folding wrong falls back to the
 * table instead of failing every line of a capture. */
static inline bool frame_crc16_fold_usable(void)
{
    static int usable = -1;     /* benign race: every thread computes the same value */
    if (usable < 0) {
        bool ok = frame_crc16_cpu_has_fold();
        if (ok) {
            uint8_t probe[211];
            for (size_t i = 0; i < sizeof(probe); i++) {
                probe[i] = (uint8_t)(i * 151u + 43u);
            }
            ok = frame_crc16_fold(probe, sizeof(probe)) ==
                 frame_crc16_table(0xffff, probe, sizeof(probe));
        }
        usable = ok ? 1 : 0;
    }
    return usable == 1;
}
#else
static inline bool frame_crc16_fold_usable(void) { return false; }
#endif

/* CRC of one line (or any buffer). */
static inline uint16_t frame_crc16(const uint8_t *data, size_t len)
{
#if FRAME_CRC16_HAVE_FOLD
    if (len >= FRAME_CRC16_FOLD_MIN && frame_crc16_fold_usable()) {
        return frame_crc16_fold(data, len);
    }
#endif
    return frame_crc16_table(0xffff, data, len);
}

#endif /* MISRC_FRAME_CRC16_H */
