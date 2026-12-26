/* SenFS checksum tree test: random runs of blocks gain and lose checksums, directly through csum.c, against a
 * plain array. After every change each block has exactly the checksum it should have, and the items are in
 * their one canonical form: at most 240 checksums each, not overlapping, and touching items merged whenever they
 * fit in one. Long runs, front to back and in pieces, as large files make them; the file tests use files too
 * small for items to fill up.
 *
 * Usage: test_csum [seed [changes]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

#define BLOCKS 8192u
#define SPAN   4000u                         /* checksums are given to blocks [0, SPAN); never dereferenced */

static uint32_t want[SPAN];                  /* 0: none */

static bool matches(struct senfs *fs)
{
    struct senfs_tree *t = &fs->w.trees[SENFS_T_CSUM];
    struct senfs_key key = { 0, SENFS_ITEM_CSUM, 0 }, found;
    uint8_t val[SENFS_CSUM_PER_ITEM * 4];
    uint64_t pos = 0, prev_end = 0;
    uint32_t len, prev_n = 0;

    while (!senfs_bt_lookup(fs, t, &key, SENFS_GE, &found, val, sizeof(val), &len)) {
        uint32_t n = len / 4;

        if (!n || len % 4 || n > SENFS_CSUM_PER_ITEM || found.off < pos || found.off + n > SPAN) return false;
        if (prev_n && found.off == prev_end && prev_n + n <= SENFS_CSUM_PER_ITEM) {
            printf("  items %llu (%u) and %llu (%u) touch and would fit in one\n",
                   (unsigned long long)(prev_end - prev_n), prev_n, (unsigned long long)found.off, n);
            return false;
        }
        for (; pos < found.off; pos++) if (want[pos]) return false;
        for (uint32_t i = 0; i < n; i++, pos++) if (!want[pos] || senfs_get32(val + i * 4) != want[pos]) return false;
        prev_end = pos;
        prev_n = n;
        key.off = pos;
    }
    for (; pos < SPAN; pos++) if (want[pos]) return false;
    return true;
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, changes = argc > 2 ? strtoull(argv[2], NULL, 0) : 6000;
    uint64_t adds = 0, dels = 0;
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev;
    struct senfs *fs = NULL;
    struct memdev m;
    struct rng rng;

    rng_seed(&rng, seed);
    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    dev = memdev_bdev(&m);
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0 && senfs_tx_begin(fs) == 0 && senfs_has_csum(fs));
    for (uint64_t c = 0; c < changes && !t_failed; c++) {
        /* Phases that mostly fill and phases that mostly empty, so items become full and are cut again. */
        bool add = rng_below(&rng, 10) < (c / 400 % 2 ? 3u : 8u);
        uint64_t start = rng_below(&rng, SPAN), n = 1 + rng_below(&rng, rng_below(&rng, 4) ? SENFS_STEP_BLOCKS : 5);
        uint32_t crc[SENFS_STEP_BLOCKS];

        /* A run of blocks that all lack (or all have) a checksum, from the first such block on. */
        while (start < SPAN && (want[start] != 0) == add) start++;
        for (uint64_t i = 0; i < n; i++) if (start + i >= SPAN || (want[start + i] != 0) == add) n = i;
        if (!n) continue;
        REQUIRE(senfs_tx_reserve(fs, 60, 60, true) == 0);
        if (add) {
            for (uint64_t i = 0; i < n; i++) crc[i] = want[start + i] = (uint32_t)rng_next(&rng) | 1;
            CHECK(senfs_csum_add(fs, start, n, crc) == 0);
            adds++;
        } else {
            for (uint64_t i = 0; i < n; i++) want[start + i] = 0;
            CHECK(senfs_csum_del(fs, start, n) == 0);
            dels++;
        }
        CHECK(matches(fs));
        if (c % 200 == 199) CHECK(senfs_sync(fs) == 0);
    }
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
    printf("test_csum: seed %llu, %llu runs added, %llu removed; %d checks, %d failed\n", (unsigned long long)seed,
           (unsigned long long)adds, (unsigned long long)dels, t_checks, t_failed);
    return t_failed ? 1 : 0;
}
