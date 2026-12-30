/* SenFS CRC32C: every version of senfs_crc32c gives what the plain byte-by-byte definition gives, for any
 * start address and length. The library is linked as built (the processor's instructions where the build
 * machine has them; tables in the sanitizer build); the table version is also compiled into this test.
 *
 * Usage: test_crc32c [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

#ifndef SENFS_CRC32C_PORTABLE
#define SENFS_CRC32C_PORTABLE
#endif
#define senfs_crc32c crc32c_tables
#define senfs_crc32c_use_instructions crc32c_tables_switch
#include "../src/crc32c.c"
#undef senfs_crc32c
#undef senfs_crc32c_use_instructions
/* the library's are declared by senfs.h, which testlib.h includes */

/* The definition, a bit at a time: the reference. */
static uint32_t reference(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = data;

    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = crc & 1 ? crc >> 1 ^ 0x82F63B78u : crc >> 1;
    }
    return ~crc;
}

typedef uint32_t crc_fn(uint32_t crc, const void *data, size_t len);

static void test_known(crc_fn *crc)
{
    uint8_t b[32];

    CHECK(crc(0, "123456789", 9) == 0xE3069283u);
    CHECK(crc(0, "", 0) == 0);
    CHECK(crc(crc(0, "1234", 4), "56789", 5) == 0xE3069283u);
    /* RFC 3720, appendix B.4 */
    memset(b, 0, sizeof(b));
    CHECK(crc(0, b, sizeof(b)) == 0x8A9136AAu);
    memset(b, 0xFF, sizeof(b));
    CHECK(crc(0, b, sizeof(b)) == 0x62A8AB43u);
    for (int i = 0; i < 32; i++) b[i] = (uint8_t)i;
    CHECK(crc(0, b, sizeof(b)) == 0x46DD794Eu);
    for (int i = 0; i < 32; i++) b[i] = (uint8_t)(31 - i);
    CHECK(crc(0, b, sizeof(b)) == 0x113FDB5Cu);
}

static void compare(const uint8_t *p, size_t len, uint32_t start)
{
    uint32_t want = reference(start, p, len);

    CHECK(senfs_crc32c(start, p, len) == want);
    CHECK(crc32c_tables(start, p, len) == want);
}

int main(int argc, char **argv)
{
    static uint64_t words[(4096 + 64) / 8];
    uint8_t *buf = (uint8_t *)words;                 /* aligned: the offsets below are the alignments */
    struct rng rng;

    rng_seed(&rng, argc > 1 ? strtoull(argv[1], NULL, 10) : 1);
    for (size_t i = 0; i < sizeof(words); i++) buf[i] = (uint8_t)rng_next(&rng);
    test_known(reference);
    test_known(crc32c_tables);
    /* The library's, as built: before the switch, with the instructions asked for, and with them off again.
     * Where the version was fixed at compile time the switch changes nothing and says which one it is. */
    for (int pass = 0; pass < 3; pass++) {
        if (pass) {
            bool used = senfs_crc32c_use_instructions(pass == 1);
#if (defined(__ARM_FEATURE_CRC32) || defined(__SSE4_2__)) && !defined(SENFS_TEST_PORTABLE_LIBRARY)
            CHECK(used);
#elif (defined(__aarch64__) || defined(__x86_64__)) && !defined(SENFS_TEST_PORTABLE_LIBRARY)
            CHECK(used == (pass == 1));
#else
            CHECK(!used);
#endif
        }
        test_known(senfs_crc32c);
        for (size_t at = 0; at < 16; at++) {
            for (size_t len = 0; len <= 300; len++) compare(buf + at, len, len % 3 ? (uint32_t)rng_next(&rng) : 0);
            compare(buf + at, 4096, 0);
            compare(buf + at, 4096, (uint32_t)rng_next(&rng));
            compare(buf + at, 4084, 0);                  /* a tree node without its header */
        }
    }
    printf("test_crc32c: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
