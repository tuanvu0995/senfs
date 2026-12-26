/* The memory of a commit: its replay of the allocation lists must end, also on a fragmented volume whose
 * free-space tree has internal nodes below its root, and a commit that finds no memory must either succeed
 * later or shut the volume after a few tries. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

static size_t largest;                      /* the biggest single allocation since the last reset */
static bool refuse_all;

static void *count_alloc(void *ctx, size_t n)
{
    (void)ctx;
    if (refuse_all) return NULL;
    if (n > largest) largest = n;
    return malloc(n);
}

static void count_free(void *ctx, void *p)
{
    (void)ctx;
    free(p);
}

static const struct senfs_mem count_mem = { count_alloc, count_free, NULL };

static struct senfs *mount_counted(struct memdev *m)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mount_opts o = { .cache_bytes = 32u << 20, .dirty_bytes = 2u << 20 };
    struct senfs *fs;

    return senfs_mount(&dev, &count_mem, &o, &fs) ? NULL : fs;
}

/* Many one-block files, then creating and removing at random with commits now and then: the free space breaks
 * into single blocks and the free-space tree grows past one internal node. The lists a commit replays hold
 * what the transaction did, a few thousand ranges at most; when the replay feeds itself they grow far beyond
 * that. */
static void test_replay_ends(unsigned files, unsigned every, uint64_t seed, unsigned commits)
{
    static const struct senfs_attr reg = { .mode = SENFS_S_IFREG | 0644 };
    static unsigned char live[40000], data[65536];
    struct memdev m;
    struct senfs *fs;
    struct rng rng;
    char name[24];
    uint64_t ino;
    unsigned count = 0, done = 0;
    int r = 0;

    memdev_init(&m, 262144);
    REQUIRE(mkfs_default(&m) == 0);
    fs = mount_counted(&m);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    rng_seed(&rng, seed);
    memset(live, 0, sizeof(live));
    largest = 0;
    for (uint64_t op = 0; !r && done < commits && op < 2000000; op++) {
        unsigned i = (unsigned)rng_below(&rng, files * 2);
        size_t len = (size_t)snprintf(name, sizeof(name), "f%u", i);

        if (!live[i] && (count < files || rng_below(&rng, 2))) {
            size_t blocks = rng_below(&rng, 20) ? 1 : 1 + rng_below(&rng, 16);

            r = senfs_create(fs, SENFS_ROOT_INO, name, len, &reg, NULL, 0, &ino);
            if (!r) r = senfs_write(fs, ino, 0, data, blocks * SENFS_BLOCK_SIZE);
            if (!r) { live[i] = 1; count++; }
        } else if (live[i]) {
            r = senfs_unlink(fs, SENFS_ROOT_INO, name, len, 0);
            if (!r) { live[i] = 0; count--; }
        }
        if (r == SENFS_ERR_NOSPC) r = 0;
        if (!r && op > files && !rng_below(&rng, every)) {
            r = senfs_sync(fs);
            done++;
        }
    }
    CHECK(r == 0);
    CHECK(largest <= 128u << 10);           /* a list of at most 8192 ranges */
    senfs_unmount(fs);
    fs = mount_counted(&m);
    REQUIRE(fs != NULL);
    CHECK(fs_check(fs, "after churn", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* Without memory: the commit fails and keeps the changes, a later one with memory succeeds; when none comes,
 * the volume stops taking changes after SENFS_NOMEM_COMMITS tries and says so to every sync. */
static void test_no_memory(void)
{
    static const struct senfs_attr reg = { .mode = SENFS_S_IFREG | 0644 };
    struct memdev m;
    struct senfs *fs;
    struct senfs_info in;
    uint64_t ino;
    int r;

    memdev_init(&m, 4096);
    REQUIRE(mkfs_default(&m) == 0);
    fs = mount_counted(&m);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "kept", 4, &reg, NULL, 0, &ino) == 0);
    refuse_all = true;
    for (unsigned i = 1; i < SENFS_NOMEM_COMMITS; i++) {
        CHECK(senfs_sync(fs) == SENFS_ERR_NOMEM);
        CHECK(senfs_error(fs) == 0);
    }
    senfs_stat(fs, &in);
    CHECK(in.failed_alloc > 0);
    refuse_all = false;
    CHECK(senfs_sync(fs) == 0);             /* nothing was lost, and the row of failures starts again */

    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "lost", 4, &reg, NULL, 0, &ino) == 0);
    refuse_all = true;
    r = 0;
    for (unsigned i = 0; i < SENFS_NOMEM_COMMITS; i++) r = senfs_sync(fs);
    CHECK(r == SENFS_ERR_NOMEM);
    refuse_all = false;
    CHECK(senfs_error(fs) == SENFS_ERR_NOMEM);
    CHECK(senfs_sync(fs) == SENFS_ERR_NOMEM);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "new", 3, &reg, NULL, 0, &ino) == SENFS_ERR_NOMEM);
    CHECK(senfs_lookup(fs, SENFS_ROOT_INO, "kept", 4, &ino) == 0);          /* reading goes on */
    senfs_unmount(fs);
    fs = mount_counted(&m);
    REQUIRE(fs != NULL);
    CHECK(fs_check(fs, "after no memory", NULL) == 0);
    CHECK(senfs_lookup(fs, SENFS_ROOT_INO, "kept", 4, &ino) == 0);
    CHECK(senfs_lookup(fs, SENFS_ROOT_INO, "lost", 4, &ino) == SENFS_ERR_NOENT);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* A tree three levels high and more, grown and shrunk at random: large values, so that few items fill a leaf.
 * Every merge and split of internal nodes leaves a tree the checker accepts. */
static void test_deep_tree(void)
{
    static unsigned char val[900];
    struct memdev m;
    struct senfs *fs;
    struct rng rng;
    struct senfs_info in;
    static unsigned char have[60000];
    unsigned live = 0;

    memdev_init(&m, 131072);
    REQUIRE(mkfs_default(&m) == 0);
    fs = mount_counted(&m);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    rng_seed(&rng, 7);
    for (unsigned round = 0; round < 8; round++) {
        unsigned want = round % 2 ? 9000 : 30000;           /* shrink and grow: splits and merges at every level */

        for (unsigned op = 0; op < 60000 && live != want; op++) {
            struct senfs_key k = { 1 + rng_below(&rng, sizeof(have) - 1), 0x80, 0 };
            unsigned at = (unsigned)k.obj;

            if (live < want && !have[at]) {
                REQUIRE(senfs_kv_put(fs, &k, val, sizeof(val)) == 0);
                have[at] = 1;
                live++;
            } else if (live > want && have[at]) {
                REQUIRE(senfs_kv_del(fs, &k) == 0);
                have[at] = 0;
                live--;
            }
            if (op % 500 == 499) REQUIRE(senfs_sync(fs) == 0);
        }
        REQUIRE(senfs_sync(fs) == 0);
        CHECK(fs_check(fs, "deep tree", NULL) == 0);
    }
    senfs_stat(fs, &in);
    CHECK(in.commit_failures == 0);
    senfs_unmount(fs);
    memdev_free(&m);
}

int main(void)
{
    test_replay_ends(9000, 600, 1, 3600);       /* a split and a merge undid each other from about here on */
    test_no_memory();
    test_deep_tree();
    printf("test_commit: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
