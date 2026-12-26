/* CRC32C (Castagnoli), bitwise-reflected. Written for this project from the polynomial definition.
 * Check value: senfs_crc32c(0, "123456789", 9) == 0xE3069283.
 *
 * Two versions with the same results:
 *   - ARM64 CRC32 instructions. They work in the general registers only.
 *   - tables, eight bytes a step ("slicing by 8"), on any processor.
 * What the library holds is decided when it is compiled:
 *   - the compiler targets the extension (__ARM_FEATURE_CRC32): the instructions, with no check at run time;
 *   - ARM64 without it (-march=...+nocrc): both, the tables until senfs_crc32c_use_instructions(true);
 *   - another processor, or SENFS_CRC32C_PORTABLE defined: the tables. */
#include "senfs.h"

#if defined(__aarch64__) && !defined(SENFS_CRC32C_PORTABLE)
#define HARDWARE 1
#if defined(__ARM_FEATURE_CRC32)
#define ONLY_HARDWARE 1
#define HW_TARGET
#elif defined(__clang__)
#define HW_TARGET __attribute__((target("crc")))
#else
#define HW_TARGET __attribute__((target("+crc")))
#endif
#endif

#ifdef HARDWARE
#include <arm_acle.h>

HW_TARGET static uint32_t hardware(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = data;

    crc = ~crc;
    while (len && ((uintptr_t)p & 7)) {                  /* up to the first aligned word */
        crc = __crc32cb(crc, *p++);
        len--;
    }
    while (len >= 8) {
        uint64_t word;

        __builtin_memcpy(&word, __builtin_assume_aligned(p, 8), 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        word = __builtin_bswap64(word);                  /* the instruction takes the first byte as the lowest */
#endif
        crc = __crc32cd(crc, word);
        p += 8;
        len -= 8;
    }
    while (len--) crc = __crc32cb(crc, *p++);
    return ~crc;
}
#endif

#ifndef ONLY_HARDWARE
#include "crc32c_table.h"

/* Four bytes as a little-endian number, whatever the processor's byte order and wherever they lie. */
static inline uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t tables(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = data;

    crc = ~crc;
    while (len >= 8) {
        uint32_t a = crc ^ le32(p), b = le32(p + 4);

        crc = crc32c_table[7][a & 0xFF] ^ crc32c_table[6][a >> 8 & 0xFF] ^ crc32c_table[5][a >> 16 & 0xFF] ^
              crc32c_table[4][a >> 24] ^ crc32c_table[3][b & 0xFF] ^ crc32c_table[2][b >> 8 & 0xFF] ^
              crc32c_table[1][b >> 16 & 0xFF] ^ crc32c_table[0][b >> 24];
        p += 8;
        len -= 8;
    }
    while (len--) crc = crc32c_table[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
#endif

#if defined(ONLY_HARDWARE)

uint32_t senfs_crc32c(uint32_t crc, const void *data, size_t len) { return hardware(crc, data, len); }
bool senfs_crc32c_use_instructions(bool have) { (void)have; return true; }

#elif defined(HARDWARE)

static bool instructions;               /* set once, before the first use (senfs.h) */

uint32_t senfs_crc32c(uint32_t crc, const void *data, size_t len)
{
    return instructions ? hardware(crc, data, len) : tables(crc, data, len);
}

bool senfs_crc32c_use_instructions(bool have)
{
    instructions = have;
    return have;
}

#else

uint32_t senfs_crc32c(uint32_t crc, const void *data, size_t len) { return tables(crc, data, len); }
bool senfs_crc32c_use_instructions(bool have) { (void)have; return false; }

#endif
