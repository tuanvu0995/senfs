/* SenFS model test: a long random sequence of put, delete, get, extent, clone, commit, abort and remount
 * against an in-memory reference map. After every batch the volume must hold exactly the map; after every
 * commit the checker must find nothing. The cache and the dirty cap are tiny so that eviction and early
 * commits happen all the time. At some commits the three generations before the new one are mounted
 * read-only as well: each must still be complete and hold what was committed then (the reuse rule).
 *
 * Usage: test_model [seed [operations]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

#define BLOCKS 4096u                         /* 16 MiB image: small, so freed blocks are reused soon */
#define BATCH  64

/* Content hash of every generation, for looking back. */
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
        hashes_cap = cap;
    }
    hashes[gen] = hash;
}

/* The three generations before `newest` must still be whole on the device. */
static void look_back(struct memdev *m, uint64_t newest)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();

    for (uint64_t g = newest > 3 ? newest - 3 : 1; g < newest; g++) {
        struct senfs_mount_opts o = { .flags = SENFS_MOUNT_RDONLY, .cache_bytes = 64 * 4096, .max_generation = g };
        struct senfs_info info;
        struct senfs *old = NULL;
        int err;

        REQUIRE(senfs_mount(&dev, &mem, &o, &old) == 0);
        senfs_stat(old, &info);
        CHECK(info.generation == g);
        CHECK(fs_check(old, "older generation", NULL) == 0);
        CHECK(fs_hash(old, NULL, &err) == hashes[g] && err == 0);
        senfs_unmount(old);
        lookbacks++;
    }
}

static struct senfs *mount_small(struct memdev *m)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .cache_bytes = 64 * 4096, .dirty_bytes = 24 * 4096 };
    struct senfs *fs = NULL;

    test_cache_opts(&o);
    REQUIRE(senfs_mount(&dev, &mem, &o, &fs) == 0);
    return fs;
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, ops = argc > 2 ? strtoull(argv[2], NULL, 0) : 20000;
    uint64_t commits = 0, aborts = 0, remounts = 0, checks = 0, compares = 0;
    struct senfs_check_result res = { 0 };
    struct senfs_info info;
    struct workload w;
    struct memdev m;
    struct senfs *fs;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    fs = mount_small(&m);
    wl_init(&w, fs, seed, 3000);
    w.on_commit = on_commit;
    on_commit(NULL, 1, model_hash(&w.model));
    REQUIRE(senfs_tx_begin(fs) == 0);

    for (uint64_t done = 0; done < ops && !t_failed; done += BATCH) {
        uint64_t action;

        for (int i = 0; i < BATCH; i++) wl_op(&w);
        CHECK(fs_equals(w.fs, &w.model));
        compares++;
        action = rng_below(&w.rng, 10);
        if (action < 5) {
            wl_commit(&w);
            commits++;
            CHECK(fs_check(w.fs, "model", &res) == 0);
            checks++;
            if (commits % 4 == 0) look_back(&m, w.committed_gen);
        } else if (action == 5) {
            wl_abort(&w);
            aborts++;
            CHECK(fs_equals(w.fs, &w.model));
        } else if (action == 6) {
            senfs_unmount(w.fs);
            wl_reverted(&w, mount_small(&m));
            remounts++;
            CHECK(fs_equals(w.fs, &w.model));
            CHECK(fs_check(w.fs, "remount", NULL) == 0);
            checks++;
            REQUIRE(senfs_tx_begin(w.fs) == 0);
        }
    }
    wl_commit(&w);
    CHECK(fs_equals(w.fs, &w.model));
    CHECK(fs_check(w.fs, "final", &res) == 0);
    senfs_stat(w.fs, &info);
    CHECK(info.commit_failures == 0);
    CHECK(info.cache_peak <= 64 + 24 + 64);              /* target, dirty cap, one operation and a commit */
    printf("test_model: seed %llu, %llu operations (%llu put, %llu delete, %llu get, %llu extent, %llu clone, "
           "%llu refused for space)\n", (unsigned long long)seed, (unsigned long long)w.ops,
           (unsigned long long)w.puts, (unsigned long long)w.dels, (unsigned long long)w.gets,
           (unsigned long long)w.extents, (unsigned long long)w.clones, (unsigned long long)w.nospc);
    printf("  %llu compares, %llu commits (+%llu early), %llu aborts, %llu remounts, %llu checker runs\n",
           (unsigned long long)compares, (unsigned long long)commits, (unsigned long long)info.early_commits,
           (unsigned long long)aborts, (unsigned long long)remounts, (unsigned long long)checks);
    printf("  %llu older generations re-mounted and verified\n", (unsigned long long)lookbacks);
    printf("  final: generation %llu, %zu items, %llu nodes, %llu shared blocks, cache peak %llu nodes\n",
           (unsigned long long)info.generation, w.model.n, (unsigned long long)res.nodes,
           (unsigned long long)res.shared_blocks, (unsigned long long)info.cache_peak);
    senfs_unmount(w.fs);
    wl_free(&w);
    free(hashes);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
    printf("test_model: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
