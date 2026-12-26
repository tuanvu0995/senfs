/* SenFS out-of-space test on a 16 MiB image. Each round fills the volume until it refuses more, deletes
 * everything, and checks that the space comes back. The rules: "no space" is answered before an operation
 * changes anything (the content always equals the reference map); a delete never fails; no commit ever
 * fails; the checker stays clean; and each fill gets about as much in as the first one.
 *
 * The second half does the same with files: write files to about half of the volume, add clones of them
 * until the files together are larger than the device (they fit, because they share the data), overwrite
 * parts of the shared files until that is refused (an overwrite of a shared range needs new blocks), verify
 * every byte, then delete everything.
 *
 * Usage: test_enospc [seed [rounds]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

#define BLOCKS 4096u                         /* 16 MiB image */

/* Fill until both a large value and a one-block extent are refused; returns the number of items stored. */
static uint64_t fill(struct workload *w, uint64_t round)
{
    uint64_t stored = 0, refused_in_a_row = 0;

    for (uint64_t i = 0; refused_in_a_row < 40 && !t_failed; i++) {
        struct senfs_key k = { round * 1000000 + i, 0x80, 0 };
        uint64_t sel = rng_below(&w->rng, 8);
        int r;

        if (sel < 5) {
            r = wl_put(w, &k, refused_in_a_row ? (uint32_t)rng_below(&w->rng, 996) : 995);
        } else if (sel < 7) {
            k.type = SENFS_ITEM_EXTENT;
            r = wl_extent(w, &k, refused_in_a_row ? 1 : 1 + rng_below(&w->rng, 8));
        } else if (w->model.n) {
            /* A clone of an earlier item: shares blocks when that is an extent. */
            struct senfs_key src = w->model.v[rng_below(&w->rng, w->model.n)].key, dst = k;

            dst.type = src.type;
            r = wl_clone(w, &src, &dst);
        } else {
            continue;
        }
        if (r == SENFS_ERR_NOSPC) refused_in_a_row++;
        else if (!r) { stored++; refused_in_a_row = 0; }
        if (i % 150 == 149) wl_commit(w);
    }
    return stored;
}

/* ---- files ---- */

#define MAX_FILES 400
#define FILE_MAX  (160 * 1024)

struct efile {
    uint64_t ino;
    char name[24];
    size_t size;
    uint8_t *data;                           /* what the file must contain */
};

static struct efile ef[MAX_FILES];
static size_t nef;
static uint64_t f_written, f_clones, f_overwrites, f_refused_writes, f_refused_over, f_deleted;

static int64_t tick(void *ctx) { (void)ctx; static int64_t t = 5000; return t += 7; }

static struct efile *efile_new(struct senfs *fs, uint64_t round)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct efile *e = &ef[nef];

    snprintf(e->name, sizeof(e->name), "r%llu-f%zu", (unsigned long long)round, nef);
    if (senfs_create(fs, SENFS_ROOT_INO, e->name, strlen(e->name), &init, NULL, 0, &e->ino)) return NULL;
    e->size = 0;
    e->data = calloc(1, FILE_MAX);
    REQUIRE(e->data != NULL);
    nef++;
    return e;
}

/* After a refused write of new[0..len) at off: every block of the range holds either the new or the old
 * bytes (a write is whole steps from the front). Bring the expectation in line and check exactly that. */
static void after_refusal(struct senfs *fs, struct efile *e, uint64_t off, const uint8_t *new, size_t len)
{
    static uint8_t got[FILE_MAX];
    struct senfs_attr a;
    size_t n = 0;
    bool still_new = true;

    REQUIRE(senfs_getattr(fs, e->ino, &a) == 0 && a.size <= FILE_MAX && a.size >= e->size);
    REQUIRE(senfs_read(fs, e->ino, 0, got, a.size, &n) == 0 && n == a.size);
    for (uint64_t pos = off; pos < off + len && pos < a.size;) {
        size_t chunk = (size_t)(4096 - pos % 4096);

        if (pos + chunk > off + len) chunk = (size_t)(off + len - pos);
        if (pos + chunk > a.size) chunk = (size_t)(a.size - pos);
        if (still_new && memcmp(got + pos, new + (pos - off), chunk) == 0) memcpy(e->data + pos, got + pos, chunk);
        else still_new = false;              /* from here on the old content must be there */
        pos += chunk;
    }
    e->size = a.size;
    CHECK(memcmp(got, e->data, a.size) == 0);
}

static void files_round(struct senfs *fs, struct rng *rng, uint64_t round, uint64_t *stored_bytes)
{
    static uint8_t buf[FILE_MAX], got[FILE_MAX];
    size_t originals, n;
    uint64_t logical = 0;
    int r = 0, refused = 0;

    /* 1. Fill about half of the volume with data. */
    nef = 0;
    *stored_bytes = 0;
    while (nef < 70 && refused < 6) {
        struct efile *e = efile_new(fs, round);
        size_t len = 20000 + (size_t)rng_below(rng, FILE_MAX - 20000);

        if (!e) { refused++; continue; }
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)rng_next(rng);
        r = senfs_write(fs, e->ino, 0, buf, len);
        CHECK(r == 0 || r == SENFS_ERR_NOSPC);
        if (r) {
            f_refused_writes++;
            refused++;
            after_refusal(fs, e, 0, buf, len);
        } else {
            memcpy(e->data, buf, len);
            e->size = len;
            f_written++;
        }
        *stored_bytes += e->size;
        if (nef % 8 == 0) CHECK(senfs_sync(fs) == 0);
    }
    originals = nef;
    CHECK(senfs_sync(fs) == 0);

    /* 2. Clones still fit: they share the data. A refused clone leaves no file behind. */
    for (size_t i = 0; i < originals * 3 && nef < MAX_FILES; i++) {
        struct senfs_attr init = { .mode = 0644 };
        struct efile *src = &ef[rng_below(rng, originals)], *e = &ef[nef];
        uint64_t unused;

        snprintf(e->name, sizeof(e->name), "r%llu-f%zu", (unsigned long long)round, nef);
        r = senfs_clone_file(fs, src->ino, SENFS_ROOT_INO, e->name, strlen(e->name), &init, 0, &e->ino);
        CHECK(r == 0 || r == SENFS_ERR_NOSPC);
        if (r) {
            CHECK(senfs_lookup(fs, SENFS_ROOT_INO, e->name, strlen(e->name), &unused) == SENFS_ERR_NOENT);
            break;
        }
        e->data = calloc(1, FILE_MAX);
        REQUIRE(e->data != NULL);
        memcpy(e->data, src->data, src->size);
        e->size = src->size;
        nef++;
        f_clones++;
    }
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "files-cloned", NULL) == 0);
    for (size_t i = 0; i < nef; i++) logical += ef[i].size;
    CHECK(logical > (uint64_t)BLOCKS * 4096);                /* more file data than the device has blocks */

    /* 3. Overwrite shared ranges until that is refused: each overwrite needs blocks of its own. */
    for (refused = 0; refused < 25;) {
        struct efile *e = &ef[rng_below(rng, nef)];
        uint64_t off;
        size_t len = 4096 * (size_t)(1 + rng_below(rng, 12));

        if (e->size < 4096) { refused++; continue; }
        off = rng_below(rng, e->size / 4096) * 4096;
        if (off + len > FILE_MAX) len = FILE_MAX - (size_t)off;
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)rng_next(rng);
        r = senfs_write(fs, e->ino, off, buf, len);
        CHECK(r == 0 || r == SENFS_ERR_NOSPC);
        if (r) {
            f_refused_over++;
            refused++;
            after_refusal(fs, e, off, buf, len);
        } else {
            memcpy(e->data + off, buf, len);
            if (off + len > e->size) e->size = (size_t)(off + len);
            f_overwrites++;
        }
    }
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "files-full", NULL) == 0);

    /* 4. Every byte of every file is what was written or cloned. */
    for (size_t i = 0; i < nef; i++) {
        CHECK(senfs_read(fs, ef[i].ino, 0, got, FILE_MAX, &n) == 0 && n == ef[i].size);
        CHECK(memcmp(got, ef[i].data, n) == 0);
    }

    /* 5. Delete everything: never refused. */
    for (size_t i = 0; i < nef; i++) {
        CHECK(senfs_unlink(fs, SENFS_ROOT_INO, ef[i].name, strlen(ef[i].name), 0) == 0);
        free(ef[i].data);
        f_deleted++;
        if (i % 50 == 49) CHECK(senfs_sync(fs) == 0);
    }
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "files-deleted", NULL) == 0);
}

static void files_test(uint64_t seed, uint64_t rounds)
{
    struct senfs_mount_opts mo = { .dirty_bytes = 96 * 4096, .now = tick };
    struct senfs_mem mem = test_mem();
    struct senfs_check_result res;
    struct senfs_info info;
    struct senfs_bdev dev;
    struct memdev m;
    struct senfs *fs = NULL;
    struct rng rng;
    uint64_t first = 0, stored = 0;

    rng_seed(&rng, seed ^ 0xF11E);
    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    dev = memdev_bdev(&m);
    test_cache_opts(&mo);
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    for (uint64_t round = 1; round <= rounds && !t_failed; round++) {
        files_round(fs, &rng, round, &stored);
        if (round == 1) first = stored;
        CHECK(stored * 10 >= first * 8);                     /* the space of the last round came back */
        /* A few small real commits let the pending blocks drain; then nearly everything is free again. */
        for (int i = 0; i < 5; i++) {
            struct senfs_attr a = { .mode = (uint32_t)i };

            CHECK(senfs_setattr(fs, SENFS_ROOT_INO, SENFS_SET_MODE, &a) == 0 && senfs_sync(fs) == 0);
        }
        senfs_stat(fs, &info);
        CHECK(info.free_blocks >= BLOCKS - 13 - 64 && info.commit_failures == 0);
        CHECK(fs_check(fs, "files-empty", &res) == 0 && res.shared_blocks == 0);
        if (round % 2 == 0) {
            senfs_unmount(fs);
            REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0 && senfs_tx_begin(fs) == 0 && senfs_recover(fs) == 0);
        }
    }
    printf("test_enospc (files): %llu rounds: %llu files written (%llu KiB in the first fill), %llu clones, "
           "%llu overwrites of shared ranges;\n  refused for space: %llu writes, %llu overwrites; %llu files "
           "deleted (none refused)\n", (unsigned long long)rounds, (unsigned long long)f_written,
           (unsigned long long)(first / 1024), (unsigned long long)f_clones, (unsigned long long)f_overwrites,
           (unsigned long long)f_refused_writes, (unsigned long long)f_refused_over, (unsigned long long)f_deleted);
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, rounds = argc > 2 ? strtoull(argv[2], NULL, 0) : 3;
    uint64_t first = 0, stored, deleted = 0, total_stored = 0, refused = 0, least_free = BLOCKS;
    struct senfs_mount_opts mo = { .dirty_bytes = 96 * 4096 };
    struct senfs_mem mem = test_mem();
    struct senfs_check_result res;
    struct senfs_info info;
    struct senfs_bdev dev;
    struct workload w;
    struct memdev m;
    struct senfs *fs = NULL;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    dev = memdev_bdev(&m);
    test_cache_opts(&mo);
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0);
    wl_init(&w, fs, seed, 1);
    REQUIRE(senfs_tx_begin(fs) == 0);

    for (uint64_t round = 1; round <= rounds && !t_failed; round++) {
        stored = fill(&w, round);
        total_stored += stored;
        if (round == 1) first = stored;
        CHECK(stored * 10 >= first * 9);                     /* the space of the last round came back */
        CHECK(fs_equals(fs, &w.model));
        wl_commit(&w);
        CHECK(fs_check(fs, "full", &res) == 0);
        senfs_stat(fs, &info);
        if (info.ready_blocks < least_free) least_free = info.ready_blocks;

        /* Half the rounds delete in the transaction that filled up, half after a remount. */
        if (round % 2 == 0) {
            senfs_unmount(fs);
            REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0);
            wl_reverted(&w, fs);
            REQUIRE(senfs_tx_begin(fs) == 0);
        }
        for (uint64_t i = 0; wl_del_any(&w) && !t_failed; i++) {
            deleted++;
            if (i % 200 == 199) {
                wl_commit(&w);
                CHECK(fs_check(fs, "deleting", NULL) == 0);
            }
        }
        CHECK(fs_equals(fs, &w.model) && w.model.n == 0);
        wl_commit(&w);
        CHECK(fs_check(fs, "empty", &res) == 0);
        senfs_stat(fs, &info);
        CHECK(info.commit_failures == 0);
        CHECK(info.free_blocks >= BLOCKS - 13 - 64);         /* all but a handful of tree nodes */
        CHECK(res.shared_blocks == 0);
    }
    refused = w.nospc;
    printf("test_enospc: seed %llu, %llu rounds on a %u-block image: %llu items stored (%llu in the first fill), "
           "%llu deletes (none refused), %llu operations refused for space\n", (unsigned long long)seed,
           (unsigned long long)rounds, BLOCKS, (unsigned long long)total_stored, (unsigned long long)first,
           (unsigned long long)deleted, (unsigned long long)refused);
    printf("  reserve %llu blocks; fewest allocatable blocks at a full commit: %llu; generation %llu\n",
           (unsigned long long)info.reserve_blocks, (unsigned long long)least_free,
           (unsigned long long)info.generation);
    senfs_unmount(fs);
    wl_free(&w);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
    files_test(seed, rounds);
    printf("test_enospc: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
