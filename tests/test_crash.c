/* SenFS crash test. A workload runs on a device that records every write and flush. The test then rebuilds
 * the image as it could look after a power cut: at every flush boundary, and with the writes after that
 * boundary applied as a random subset, in random order, some of them torn. Every such image must mount,
 * pass the checker, hold exactly the content of the generation it mounted as, and that generation must be
 * the last one made durable or the one being written: what was committed (or fsynced, which is a commit)
 * survives, and nothing half-done is ever visible. A sample is then mounted read-write, changed, committed
 * and checked again.
 *
 * This is also the proof of ordering: the content compared for a generation is the reference map after
 * exactly the operations made before that commit, in order. An image that holds a later operation therefore
 * holds every earlier one, and never part of one.
 *
 * It runs twice: on the key-value interface, and on files (random file operations from fsmodel.c, where
 * the content compared is the whole tree with every file's data and metadata).
 *
 * A third run proves that a whole-file clone is all or nothing: large fragmented files are cloned to new
 * and to existing names while the library commits in the middle of the clones, and in every crash image
 * every clone name holds the complete content of one of the sources or does not exist.
 *
 * Usage: test_crash [seed [operations]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsmodel.h"
#include "senfs_format.h"
#include "senfs_internal.h"                /* the library's own space limit */

#define BLOCKS   1024u                       /* 4 MiB image */
#define CLONE_BLOCKS 2048u                   /* 8 MiB image for the clone run */
#define VARIANTS 6                           /* random tails per flush boundary */

/* Content hash of every generation the workload committed. */
static uint64_t *hashes;
static size_t hashes_cap;

static void on_commit(void *ctx, uint64_t gen, uint64_t hash)
{
    (void)ctx;
    if (gen >= hashes_cap) {
        size_t cap = hashes_cap ? hashes_cap * 2 : 256;

        while (cap <= gen) cap *= 2;
        hashes = realloc(hashes, cap * sizeof(*hashes));
        REQUIRE(hashes != NULL);
        memset(hashes + hashes_cap, 0, (cap - hashes_cap) * sizeof(*hashes));
        hashes_cap = cap;
    }
    hashes[gen] = hash;
}

static uint64_t images, rw_images, in_flight;
static bool files;                           /* which of the two runs this is */

static uint64_t puts_refused;

/* A put on a survivor. The recorded workload can leave this 4 MiB volume full: "no space" is then the right
 * answer, but only below the limit the library itself states for this put, after it committed to get pending
 * blocks back, and with deletes still working. */
static void put_after_crash(struct senfs *fs, const struct senfs_key *k, const void *val, uint32_t len)
{
    int r = senfs_kv_put(fs, k, val, len);
    struct senfs_key first = { 0, 0, 0 }, found;
    struct senfs_info info;
    uint64_t cost, want, pending;

    if (r != SENFS_ERR_NOSPC) {
        CHECK(r == 0);
        return;
    }
    puts_refused++;
    senfs_stat(fs, &info);
    cost = senfs_kv_put_cost(fs);
    want = senfs_tx_want(fs, cost, cost, false);
    CHECK(info.ready_blocks - fs->tx_alloc < want);
    CHECK(info.reserve_blocks == 256);                      /* 1 MiB, the smallest delete reserve */
    CHECK(want - info.reserve_blocks <= BLOCKS / 8);        /* what one small put may ask beyond it */
    /* Waiting for pending blocks would not have helped, or the commits that bring them back were made and what
     * is still pending is only what they released themselves. */
    pending = info.free_blocks - info.ready_blocks + fs->tx_freed;
    CHECK(info.ready_blocks - fs->tx_alloc + pending < want || pending <= 32);
    CHECK(senfs_kv_next(fs, &first, &found, NULL, 0, NULL) == 0 && senfs_kv_del(fs, &found) == 0);
}

/* Mount a crash image and hold it to the rules. `durable` is the generation that must have survived;
 * `exact` when nothing after the flush boundary was applied. */
static void verify(struct memdev *img, uint64_t durable, bool exact, bool also_write, struct rng *rng)
{
    struct senfs_bdev dev = memdev_bdev(img);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts ro = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs_info info;
    struct senfs *fs = NULL;
    size_t count;
    uint64_t h;
    int err, r;

    images++;
    r = senfs_mount(&dev, &mem, &ro, &fs);
    CHECK(r == 0);
    if (r) return;
    senfs_stat(fs, &info);
    CHECK(info.generation == durable || (!exact && info.generation == durable + 1));
    if (info.generation != durable && (exact || info.generation != durable + 1)) {
        printf("  mounted generation %llu (newest slot %llu), durable %llu, exact %d\n",
               (unsigned long long)info.generation, (unsigned long long)info.newest_seen,
               (unsigned long long)durable, exact);
    }
    if (info.generation == durable + 1) in_flight++;
    CHECK(fs_check(fs, "crash", NULL) == 0);
    h = files ? fsm_fs_hash(fs, &err) : fs_hash(fs, &count, &err);
    CHECK(err == 0 && info.generation < hashes_cap && h == hashes[info.generation]);
    senfs_unmount(fs);
    if (!also_write || t_failed) return;

    /* The survivor must be a working volume. Work on a copy: the caller keeps replaying onto img. */
    struct memdev copy;

    memdev_clone(&copy, img);
    dev = memdev_bdev(&copy);
    rw_images++;
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    if (files) CHECK(senfs_recover(fs) == 0);            /* deletions the crash interrupted */
    for (int i = 0; i < 8; i++) {
        struct senfs_key k = { 1 + rng_below(rng, 300), 0x80, rng_below(rng, 3) };
        uint8_t val[200];

        memset(val, i, sizeof(val));
        if (files) {
            struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
            char name[32];
            uint64_t ino;

            snprintf(name, sizeof(name), "after-crash-%d", i);
            CHECK(senfs_create(fs, SENFS_ROOT_INO, name, strlen(name), &init, NULL, 0, &ino) == 0);
            CHECK(senfs_write(fs, ino, rng_below(rng, 10000), val, sizeof(val)) == 0);
        } else {
            put_after_crash(fs, &k, val, (uint32_t)rng_below(rng, sizeof(val)));
        }
        if (i == 4) CHECK(senfs_tx_commit(fs) == 0 && senfs_tx_begin(fs) == 0);
    }
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "crash-rw", NULL) == 0);
    senfs_unmount(fs);
    REQUIRE(senfs_mount(&dev, &mem, &ro, &fs) == 0);
    CHECK(fs_check(fs, "crash-rw-remount", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&copy);
}

static void run(uint64_t seed, uint64_t ops)
{
    struct senfs_mount_opts mo = { .cache_bytes = 64 * 4096, .dirty_bytes = 24 * 4096 };
    struct recorder rec;
    struct memdev start, img, variant;
    struct senfs_bdev dev;
    struct senfs_mem mem = test_mem();
    struct workload w;
    struct fswl fw;
    struct senfs *fs = NULL;
    struct rng rng;
    uint64_t durable = 1, boundaries = 0;
    size_t tail_start = 0;

    images = rw_images = in_flight = t_torn_writes = puts_refused = 0;
    test_cache_opts(&mo);
    rng_seed(&rng, seed ^ 0xC0FFEE);
    memset(&rec, 0, sizeof(rec));
    memdev_init(&rec.dev, BLOCKS);
    REQUIRE(mkfs_default(&rec.dev) == 0);
    memdev_clone(&start, &rec.dev);
    rec.last_sb = 1;
    dev = recorder_bdev(&rec);

    /* Phase 1: record a workload. */
    if (files) {
        fswl_init(&fw, seed);
        fw.on_commit = on_commit;
        fw.max_file = 30000;
        fw.max_nodes = 40;
        mo.committed = fswl_committed;
        mo.committed_ctx = &fw;
        REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0);
        REQUIRE(fswl_attach(&fw, fs, false));
        on_commit(NULL, 1, fsm_fs_hash(fs, &(int){ 0 }));
        for (uint64_t i = 0; i < ops; i++) {
            fswl_op(&fw);
            if (rng_below(&fw.rng, 25) == 0) CHECK(fswl_commit(&fw));
        }
        CHECK(fswl_commit(&fw));
        senfs_unmount(fs);
        fswl_free(&fw);
    } else {
        REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0);
        wl_init(&w, fs, seed, 300);
        w.on_commit = on_commit;
        w.max_extent = 3;
        on_commit(NULL, 1, model_hash(&w.model));
        REQUIRE(senfs_tx_begin(fs) == 0);
        for (uint64_t i = 0; i < ops; i++) {
            wl_op(&w);
            if (rng_below(&w.rng, 25) == 0) wl_commit(&w);
        }
        wl_commit(&w);
        senfs_unmount(fs);
        wl_free(&w);
    }
    REQUIRE(t_failed == 0);

    /* Phase 2: replay, stopping at every flush. `img` holds everything up to the last flush seen. */
    memdev_clone(&img, &start);
    for (size_t i = 0; i <= rec.n && !t_failed; i++) {
        if (i < rec.n && !rec.log[i].flush) continue;
        /* log[tail_start..i) are the writes since the previous flush; none of them is durable yet. */
        boundaries++;
        verify(&img, durable, true, boundaries % 16 == 0, &rng);
        for (int v = 0; v < VARIANTS && i > tail_start; v++) {
            memdev_clone(&variant, &img);
            recorder_apply_tail(&variant, rec.log, tail_start, i, &rng);
            verify(&variant, durable, false, v == 0 && boundaries % 4 == 0, &rng);
            memdev_free(&variant);
        }
        if (i == rec.n) break;
        for (size_t j = tail_start; j < i; j++) memcpy(img.img + rec.log[j].block * 4096, rec.log[j].data, 4096);
        durable = rec.log[i].durable;
        tail_start = i + 1;
    }

    printf("test_crash (%s): seed %llu, %llu operations recorded as %zu writes and flushes, %llu generations\n",
           files ? "files" : "key-value", (unsigned long long)seed, (unsigned long long)ops, rec.n,
           (unsigned long long)durable);
    printf("  %llu flush boundaries, %llu crash images verified (%llu torn writes; %llu came up as the generation "
           "being written), %llu continued read-write, %llu puts refused for space there\n", (unsigned long long)boundaries,
           (unsigned long long)images, (unsigned long long)t_torn_writes, (unsigned long long)in_flight,
           (unsigned long long)rw_images, (unsigned long long)puts_refused);
    recorder_free(&rec);
    free(hashes);
    hashes = NULL;
    hashes_cap = 0;
    memdev_free(&img);
    memdev_free(&start);
    CHECK(t_mem_live == 0);
}

/* ---- whole-file clone is all or nothing ---- */

#define SOURCES 3
#define CLONE_NAMES 5
#define SRC_MAX 260000

static uint64_t src_hash[SOURCES], src_size[SOURCES];
static bool in_clone;
static bool mid_clone_gen[4096];             /* generations committed while a clone was running */

static uint64_t fnv_bytes(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;

    while (n--) h = (h ^ *p++) * 0x100000001B3ull;
    return h;
}

static void clone_hook(void *ctx, uint64_t generation)
{
    (void)ctx;
    if (in_clone && generation < sizeof(mid_clone_gen)) mid_clone_gen[generation] = true;
}

/* Every clone name in a crash image is a whole copy of a source, or absent. Returns how many exist. */
static unsigned clones_whole(struct senfs *fs)
{
    static uint8_t buf[SRC_MAX];
    unsigned found = 0;

    for (int k = 0; k < CLONE_NAMES; k++) {
        struct senfs_attr a;
        char name[8];
        uint64_t ino;
        size_t n = 0;
        bool whole = false;

        snprintf(name, sizeof(name), "c%d", k);
        if (senfs_lookup(fs, SENFS_ROOT_INO, name, strlen(name), &ino)) continue;
        found++;
        CHECK(senfs_getattr(fs, ino, &a) == 0 && a.nlink == 1 && a.size <= SRC_MAX);
        CHECK(senfs_read(fs, ino, 0, buf, sizeof(buf), &n) == 0 && n == a.size);
        for (int i = 0; i < SOURCES; i++) whole = whole || (n == src_size[i] && fnv_bytes(buf, n) == src_hash[i]);
        CHECK(whole);
    }
    return found;
}

static void clone_verify(struct memdev *img, uint64_t durable, bool exact, bool also_write, uint64_t *mid)
{
    struct senfs_bdev dev = memdev_bdev(img);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts ro = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs_info info;
    struct senfs *fs = NULL;
    struct memdev copy;
    unsigned before;

    images++;
    REQUIRE(senfs_mount(&dev, &mem, &ro, &fs) == 0);
    senfs_stat(fs, &info);
    CHECK(info.generation == durable || (!exact && info.generation == durable + 1));
    CHECK(fs_check(fs, "clone-crash", NULL) == 0);
    before = clones_whole(fs);
    if (info.generation < sizeof(mid_clone_gen) && mid_clone_gen[info.generation]) (*mid)++;
    senfs_unmount(fs);
    if (!also_write || t_failed) return;

    /* Recovery deletes the half-built copy; the names are as they were. */
    memdev_clone(&copy, img);
    dev = memdev_bdev(&copy);
    rw_images++;
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0 && senfs_recover(fs) == 0 && senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "clone-recovered", NULL) == 0);
    CHECK(clones_whole(fs) == before);
    senfs_unmount(fs);
    memdev_free(&copy);
}

static void run_clone(uint64_t seed)
{
    static uint8_t data[SRC_MAX];
    struct senfs_mount_opts mo = { .cache_bytes = 64 * 4096, .dirty_bytes = 8 * 4096, .committed = clone_hook };
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct recorder rec;
    struct memdev start, img, variant;
    struct senfs_bdev dev;
    struct senfs_mem mem = test_mem();
    struct senfs *fs = NULL;
    struct rng rng;
    uint64_t src[SOURCES], durable = 1, boundaries = 0, mid = 0, clones = 0, replaced = 0;
    size_t tail_start = 0;

    images = rw_images = t_torn_writes = 0;
    rng_seed(&rng, seed ^ 0xC10E);
    memset(&rec, 0, sizeof(rec));
    memset(mid_clone_gen, 0, sizeof(mid_clone_gen));
    memdev_init(&rec.dev, CLONE_BLOCKS);
    REQUIRE(mkfs_default(&rec.dev) == 0);
    memdev_clone(&start, &rec.dev);
    rec.last_sb = 1;
    dev = recorder_bdev(&rec);
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0 && senfs_tx_begin(fs) == 0);

    /* Sources written block by block in random order, so each is hundreds of extents. */
    for (int i = 0; i < SOURCES; i++) {
        char name[8];
        size_t size = 150000 + (size_t)rng_below(&rng, SRC_MAX - 150000), nblocks = (size + 4095) / 4096;

        snprintf(name, sizeof(name), "s%d", i);
        REQUIRE(senfs_create(fs, SENFS_ROOT_INO, name, strlen(name), &init, NULL, 0, &src[i]) == 0);
        for (size_t b = 0; b < size; b++) data[b] = (uint8_t)rng_next(&rng);
        for (size_t done = 0; done < nblocks; done++) {
            size_t b = (done * 37 + 11) % nblocks, off = b * 4096, len = off + 4096 > size ? size - off : 4096;

            REQUIRE(senfs_write(fs, src[i], off, data + off, len) == 0);
        }
        src_size[i] = size;
        src_hash[i] = fnv_bytes(data, size);
    }
    REQUIRE(senfs_sync(fs) == 0);
    for (int k = 0; k < 30 && !t_failed; k++) {
        char name[8];
        uint64_t unused;

        snprintf(name, sizeof(name), "c%d", (int)rng_below(&rng, CLONE_NAMES));
        if (senfs_lookup(fs, SENFS_ROOT_INO, name, strlen(name), &unused) == 0) replaced++;
        in_clone = true;
        CHECK(senfs_clone_file(fs, src[rng_below(&rng, SOURCES)], SENFS_ROOT_INO, name, strlen(name), &init, 0,
                               NULL) == 0);
        in_clone = false;
        clones++;
        if (k % 3 == 2) CHECK(senfs_sync(fs) == 0);
    }
    CHECK(senfs_sync(fs) == 0);
    senfs_unmount(fs);

    memdev_clone(&img, &start);
    for (size_t i = 0; i <= rec.n && !t_failed; i++) {
        if (i < rec.n && !rec.log[i].flush) continue;
        boundaries++;
        clone_verify(&img, durable, true, boundaries % 8 == 0, &mid);
        if (i > tail_start && boundaries % 2 == 0) {
            memdev_clone(&variant, &img);
            recorder_apply_tail(&variant, rec.log, tail_start, i, &rng);
            clone_verify(&variant, durable, false, boundaries % 16 == 0, &mid);
            memdev_free(&variant);
        }
        if (i == rec.n) break;
        for (size_t j = tail_start; j < i; j++) memcpy(img.img + rec.log[j].block * 4096, rec.log[j].data, 4096);
        durable = rec.log[i].durable;
        tail_start = i + 1;
    }
    CHECK(mid > 0);                          /* the run did cut clones in the middle */
    printf("test_crash (whole-file clone): %llu clones of %d fragmented files (%llu onto an existing name), "
           "%llu generations\n  %llu crash images verified, %llu of them at a commit in the middle of a clone: "
           "every clone was whole or absent; %llu recovered read-write\n", (unsigned long long)clones, SOURCES,
           (unsigned long long)replaced, (unsigned long long)durable, (unsigned long long)images,
           (unsigned long long)mid, (unsigned long long)rw_images);
    recorder_free(&rec);
    memdev_free(&img);
    memdev_free(&start);
    CHECK(t_mem_live == 0);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, ops = argc > 2 ? strtoull(argv[2], NULL, 0) : 1500;

    run(seed, ops);
    files = true;
    run(seed, ops / 2);
    run_clone(seed);
    printf("test_crash: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
