/* CRC32C (Castagnoli), bitwise-reflected. Written for this project from the polynomial definition.
 * Check value: senfs_crc32c(0, "123456789", 9) == 0xE3069283.
 *
 * Two versions with the same results:
 *   - the processor's CRC32 instructions: ARM64 (CRC32 extension) and x86-64 (SSE4.2). Both work in the
 *     general registers only, so a kernel that keeps away from the vector registers can use them.
 *   - tables, eight bytes a step ("slicing by 8"), on any processor.
 * What the library holds is decided when it is compiled:
 *   - the compiler targets the instructions (__ARM_FEATURE_CRC32, __SSE4_2__): them, with no check at run time;
 *   - ARM64 or x86-64 without (-march=...+nocrc, -march=x86-64): both, the tables until
 *     senfs_crc32c_use_instructions(true);
 *   - another processor, or SENFS_CRC32C_PORTABLE defined: the tables. */
#include "senfs.h"

#if !defined(SENFS_CRC32C_PORTABLE) && (defined(__aarch64__) || defined(__x86_64__))
#define HARDWARE 1
#if defined(__ARM_FEATURE_CRC32) || defined(__SSE4_2__)
#define ONLY_HARDWARE 1
#endif
#endif

#if defined(HARDWARE) && defined(__aarch64__)
#include <arm_acle.h>
#if defined(ONLY_HARDWARE)
#define HW_TARGET
#elif defined(__clang__)
#define HW_TARGET __attribute__((target("crc")))
#else
#define HW_TARGET __attribute__((target("+crc")))
#endif
#define STEP8(crc, word) __crc32cd(crc, word)
#define STEP1(crc, byte) __crc32cb(crc, byte)
#elif defined(HARDWARE)
/* Written as the instructions themselves: the compiler's intrinsics for them need SSE switched on, which a
 * kernel build has not. */
#define HW_TARGET
static inline uint32_t STEP8(uint32_t crc, uint64_t word)
{
    uint64_t c = crc;

    __asm__("crc32q %1, %0" : "+r"(c) : "rm"(word));
    return (uint32_t)c;
}
static inline uint32_t STEP1(uint32_t crc, uint8_t byte)
{
    __asm__("crc32b %1, %0" : "+r"(crc) : "rm"(byte));
    return crc;
}
#endif

#ifdef HARDWARE
HW_TARGET static uint32_t hardware(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = data;

    crc = ~crc;
    while (len && ((uintptr_t)p & 7)) {                  /* up to the first aligned word */
        crc = STEP1(crc, *p++);
        len--;
    }
    while (len >= 8) {
        uint64_t word;

        __builtin_memcpy(&word, p, 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        word = __builtin_bswap64(word);                  /* the instruction takes the first byte as the lowest */
#endif
        crc = STEP8(crc, word);
        p += 8;
        len -= 8;
    }
    while (len--) crc = STEP1(crc, *p++);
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
