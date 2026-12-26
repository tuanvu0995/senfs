/* SenFS file system model test: a long random sequence of file operations (create, mkdir, symlink, write
 * at random offsets and sizes, truncate, read, unlink, rmdir, rename, link, chmod/chown/utimes, extended
 * attributes, clone of whole files and ranges, files unlinked while open) with commits, aborts and
 * remounts, against an in-memory model (fsmodel.c, fswl.c). After every batch the whole tree, every file's
 * content and all metadata including mtime and ctime are compared; after every commit the checker runs,
 * and now and then the three previous generations are mounted and must hold what was committed then.
 * The cache and dirty cap are tiny.
 *
 * Two runs: a roomy volume with 5-bit name hashes (collisions are the normal case), and a small volume
 * with 2-bit hashes that keeps running out of space and out of room in its hash items, where every
 * refusal must leave things as they were.
 *
 * Usage: test_fsmodel [seed [operations]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsmodel.h"

#define BATCH 40

static uint32_t hash_bits;
static uint64_t *hashes;
static size_t hashes_cap;
static uint64_t lookbacks;

static void on_commit(void *ctx, uint64_t gen, uint64_t hash)
{
    (void)ctx;
    if (gen >= hashes_cap) {
        size_t cap = hashes_cap ? hashes_cap * 2 : 1024;

        while (cap <= gen) cap *= 2;
        hashes = realloc(hashes, cap * sizeof(*hashes));
        REQUIRE(hashes != NULL);
        memset(hashes + hashes_cap, 0, (cap - hashes_cap) * sizeof(*hashes));
        hashes_cap = cap;
    }
    hashes[gen] = hash;
}

static struct senfs *mount_small(struct memdev *m, struct fswl *w, uint32_t flags, uint64_t gen)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .flags = flags, .cache_bytes = 64 * 4096, .dirty_bytes = 12 * 4096,
                                  .max_generation = gen, .now = w ? fswl_clock : NULL, .now_ctx = w,
                                  .test_hash_bits = hash_bits, .committed = w ? fswl_committed : NULL,
                                  .committed_ctx = w };
    struct senfs *fs = NULL;

    test_cache_opts(&o);
    REQUIRE(senfs_mount(&dev, &mem, &o, &fs) == 0);
    return fs;
}

static void look_back(struct memdev *m, uint64_t newest)
{
    for (uint64_t g = newest > 3 ? newest - 3 : 1; g < newest; g++) {
        struct senfs *old = mount_small(m, NULL, SENFS_MOUNT_RDONLY, g);
        struct senfs_info info;
        struct fsmodel loaded;

        senfs_stat(old, &info);
        CHECK(info.generation == g);
        CHECK(fs_check(old, "older generation", NULL) == 0);
        CHECK(fsm_load(old, &loaded));
        if (hashes[g]) CHECK(fsm_hash(&loaded) == hashes[g]);
        fsm_free(&loaded);
        senfs_unmount(old);
        lookbacks++;
    }
}

static void run(uint64_t seed, uint64_t ops, uint64_t blocks, uint32_t bits, uint64_t max_file)
{
    uint64_t commits = 0, aborts = 0, remounts = 0, checks = 0, compares = 0;
    struct senfs_check_result res = { 0 };
    struct senfs_info info;
    struct fswl w;
    struct memdev m;

    hash_bits = bits;
    lookbacks = 0;
    memdev_init(&m, blocks);
    REQUIRE(mkfs_default(&m) == 0);
    fswl_init(&w, seed);
    w.on_commit = on_commit;
    w.check_times = true;
    w.max_file = max_file;
    REQUIRE(fswl_attach(&w, mount_small(&m, &w, 0, 0), false));

    for (uint64_t done = 0; done < ops && !t_failed; done += BATCH) {
        uint64_t action;

        for (int i = 0; i < BATCH && !t_failed; i++) fswl_op(&w);
        CHECK(fsm_matches(w.fs, &w.model, "batch"));
        compares++;
        action = rng_below(&w.rng, 10);
        if (action < 5) {
            CHECK(fswl_commit(&w));
            commits++;
            CHECK(fs_check(w.fs, "fsmodel", &res) == 0);
            checks++;
            if (commits % 5 == 0) look_back(&m, w.committed_gen);
        } else if (action == 5) {
            fswl_abort(&w);
            aborts++;
            CHECK(fsm_matches(w.fs, &w.model, "abort"));
        } else if (action == 6) {
            senfs_unmount(w.fs);
            REQUIRE(fswl_attach(&w, mount_small(&m, &w, 0, 0), true));
            remounts++;
            CHECK(fsm_matches(w.fs, &w.model, "remount"));
        }
    }
    CHECK(fswl_commit(&w));
    CHECK(fsm_matches(w.fs, &w.model, "final"));
    CHECK(fs_check(w.fs, "final", &res) == 0);
    senfs_stat(w.fs, &info);
    CHECK(info.commit_failures == 0);
    printf("test_fsmodel (%llu blocks, %u-bit name hashes): seed %llu, %llu operations; refused: %llu for space, "
           "%llu for a full hash item\n ", (unsigned long long)blocks, bits, (unsigned long long)seed,
           (unsigned long long)w.ops, (unsigned long long)w.nospc, (unsigned long long)w.refused);
    for (int i = 0; i < 16; i++) {
        printf(" %s %llu%s", fswl_op_names[i], (unsigned long long)w.by_op[i], i == 7 ? "\n " : "");
    }
    printf("\n  %llu full compares, %llu commits (%llu generations), %llu aborts, %llu remounts, %llu checker runs, "
           "%llu older generations verified, %llu files unlinked while open\n", (unsigned long long)compares,
           (unsigned long long)commits, (unsigned long long)info.generation, (unsigned long long)aborts,
           (unsigned long long)remounts, (unsigned long long)checks, (unsigned long long)lookbacks,
           (unsigned long long)w.kept_open);
    printf("  final: %zu inodes, %llu tree nodes, %llu blocks referenced (%llu shared), cache peak %llu nodes\n",
           w.model.n, (unsigned long long)res.nodes, (unsigned long long)res.referenced_blocks,
           (unsigned long long)res.shared_blocks, (unsigned long long)info.cache_peak);
    senfs_unmount(w.fs);
    fswl_free(&w);
    free(hashes);
    hashes = NULL;
    hashes_cap = 0;
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, ops = argc > 2 ? strtoull(argv[2], NULL, 0) : 6000;

    run(seed, ops, 4096, 5, 200000);         /* 16 MiB */
    run(seed, ops / 2, 768, 2, 120000);      /* 3 MiB: space and hash items run out all the time */
    printf("test_fsmodel: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
