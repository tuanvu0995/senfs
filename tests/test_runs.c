/* SenFS runs: file data moving as several blocks per device call. What is read back when the device or the
 * caller misbehaves during such a call, what the data_error hook hears, and how many calls are made.
 *
 * Usage: test_runs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

#define BLOCKS 2048u                         /* 8 MiB image */
#define ROOT SENFS_ROOT_INO
#define N 40u                                /* blocks of the test file */
#define NONE UINT64_MAX

/* ---- a device that misbehaves on order ---- */

static struct {
    struct memdev m;
    uint64_t bad;                            /* a block no read call that covers it succeeds for */
    int fail_read, fail_write;               /* fail the next data run with this result, 0: none */
    uint64_t reads, writes, biggest;         /* calls since the last reset, most blocks in one */
    uint64_t *blocks;                        /* if set, the blocks written are added up here */
    uint8_t *scribble;                       /* the caller's buffer, changed while a call runs */
    size_t scribble_len;
    uint32_t errors;                         /* data_error calls, and the last one */
    uint64_t error_offset, error_block;
} d;

static void count_call(uint64_t *calls, uint32_t count)
{
    (*calls)++;
    if (count > d.biggest) d.biggest = count;
}

static void scribble(void)
{
    for (size_t i = 7; d.scribble && i < d.scribble_len; i += 4096) d.scribble[i] ^= 0xFF;
}

static int d_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    (void)ctx;
    count_call(&d.reads, count);
    if (d.fail_read) {
        int r = d.fail_read;

        d.fail_read = 0;
        return r;
    }
    if (d.bad >= block && d.bad < block + count) return -1;
    memcpy(buf, d.m.img + block * 4096, (size_t)count * 4096);
    /* Another thread writes into the caller's memory, after the device did and before anybody looks. */
    if (d.scribble && (uint8_t *)buf >= d.scribble && (uint8_t *)buf < d.scribble + d.scribble_len) {
        for (uint32_t i = 0; i < count; i++) ((uint8_t *)buf)[(size_t)i * 4096 + 7] ^= 0xFF;
    }
    return 0;
}

static int d_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    (void)ctx;
    count_call(&d.writes, count);
    if (d.blocks) *d.blocks += count;
    if (d.fail_write && count > 1) {
        int r = d.fail_write;

        d.fail_write = 0;
        for (uint32_t i = 1; i < count; i += 2) {            /* some of it arrives, and not the first */
            memcpy(d.m.img + (block + i) * 4096, (const uint8_t *)buf + (size_t)i * 4096, 4096);
        }
        return r;
    }
    scribble();                              /* the caller's memory changes before the device reads ours */
    memcpy(d.m.img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int d_flush(void *ctx) { (void)ctx; return 0; }
static uint64_t d_size(void *ctx) { (void)ctx; return d.m.blocks; }

static void on_data_error(void *ctx, uint64_t ino, uint64_t offset, uint64_t block)
{
    (void)ctx;
    (void)ino;
    d.errors++;
    d.error_offset = offset;
    d.error_block = block;
}

static void reset(void)
{
    d.reads = d.writes = d.biggest = d.errors = 0;
    d.error_offset = d.error_block = NONE;
}

/* ---- the volume ---- */

static uint8_t data[N * 4096], back[N * 4096];

static int mount_dev(uint32_t max_blocks, struct senfs **fs)
{
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, max_blocks };
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .data_error = on_data_error };

    return senfs_mount(&dev, &mem, &o, fs);
}

static struct senfs *start(uint32_t max_blocks, uint64_t *ino)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs *fs = NULL;

    memset(&d, 0, sizeof(d));
    d.bad = NONE;
    memdev_init(&d.m, BLOCKS);
    REQUIRE(mkfs_default(&d.m) == 0);
    REQUIRE(mount_dev(max_blocks, &fs) == 0 && senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_create(fs, ROOT, "f", 1, &init, NULL, 0, ino) == 0);
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 2654435761u >> 11);
    reset();
    return fs;
}

static void stop(struct senfs *fs)
{
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "runs", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&d.m);
}

static uint64_t device_block(struct senfs *fs, uint64_t ino, uint64_t b)
{
    uint64_t phys = 0, run = 0;

    REQUIRE(senfs_map_lookup(fs, ino, b, &phys, &run) == 0 && phys);
    return phys;
}

static int read_all(struct senfs *fs, uint64_t ino, size_t *got)
{
    memset(back, 0xAA, sizeof(back));
    return senfs_read(fs, ino, 0, back, sizeof(back), got);
}

static bool zeros(const uint8_t *p, size_t n)
{
    while (n && !*p) p++, n--;
    return !n;
}

/* ---- tests ---- */

/* One block or many per call: the same file, and no call longer than the driver said. */
static void test_sizes(void)
{
    static const uint32_t sizes[] = { 0, 1, 3, 32, 64, 1000 };

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        uint32_t most = !sizes[s] ? 1 : sizes[s] < SENFS_MAX_RUN ? sizes[s] : SENFS_MAX_RUN;
        uint64_t ino;
        struct senfs *fs = start(sizes[s], &ino);
        size_t got;

        /* Written in several calls, so several extents that lie one after the other. */
        for (uint32_t b = 0; b < N; b += 8) CHECK(senfs_write(fs, ino, b * 4096, data + b * 4096, 8 * 4096) == 0);
        CHECK(d.writes == 5 * ((8 + most - 1) / most));
        reset();
        CHECK(read_all(fs, ino, &got) == 0 && got == sizeof(data) && !memcmp(back, data, got));
        CHECK(d.biggest <= most);
        if (most >= N) CHECK(d.reads < 5);   /* runs reach across extents */
        /* Unaligned: whole blocks in runs, the two ends one block each. */
        CHECK(senfs_write(fs, ino, 100, data + 5000, 10 * 4096) == 0);
        CHECK(senfs_read(fs, ino, 100, back, 10 * 4096, &got) == 0 && !memcmp(back, data + 5000, got));
        CHECK(d.biggest <= most);
        stop(fs);
    }
}

/* A kernel-like device that takes only a few sectors per call: the driver's adapter cuts the runs up. */
static void test_small_adapter(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_mem mem = test_mem();
    struct memdev m;
    struct secdev sd = { &m, 512, 3, 0, 0, 0, 0 };
    struct senfs_bdev dev;
    struct senfs *fs = NULL;
    uint64_t ino;
    size_t got;

    memdev_init(&m, BLOCKS);
    sd.sectors = (uint64_t)BLOCKS * 8;
    dev = secdev_bdev(&sd);
    REQUIRE(senfs_mkfs(&dev, &mem, &(struct senfs_mkfs_opts){ 0 }) == 0);
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0 && senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_create(fs, ROOT, "f", 1, &init, NULL, 0, &ino) == 0);
    CHECK(senfs_write(fs, ino, 0, data, sizeof(data)) == 0);
    CHECK(read_all(fs, ino, &got) == 0 && got == sizeof(data) && !memcmp(back, data, got));
    CHECK(sd.biggest == 3);
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "adapter", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* The caller's memory changes during the call: what was stored and what is read stay good. */
static void test_caller_changes_buffer(void)
{
    static uint8_t mine[N * 4096];
    uint64_t ino;
    struct senfs *fs = start(64, &ino);       /* the whole file in one read, its start in one write */
    size_t got, first = SENFS_MAX_WRITE_RUN * 4096;

    memcpy(mine, data, sizeof(mine));
    d.scribble = mine;
    d.scribble_len = sizeof(mine);
    CHECK(senfs_write(fs, ino, 0, mine, first) == 0 && d.biggest == SENFS_MAX_WRITE_RUN);
    d.scribble = NULL;
    CHECK(senfs_write(fs, ino, first, data + first, sizeof(data) - first) == 0);
    CHECK(read_all(fs, ino, &got) == 0 && got == sizeof(data) && d.errors == 0);
    CHECK(!memcmp(back, data, got));         /* the content from before the first change */

    d.scribble = back;
    d.scribble_len = sizeof(back);
    CHECK(read_all(fs, ino, &got) == 0 && got == sizeof(data) && d.errors == 0);
    CHECK(!memcmp(back, data, got));
    d.scribble = NULL;
    stop(fs);
}

/* A run with one block the device cannot read, and one with a block that fails its checksum. */
static void test_bad_block(void)
{
    for (int checksum = 0; checksum < 2; checksum++) {
        uint64_t ino, bad;
        struct senfs *fs = start(64, &ino);
        size_t got;

        CHECK(senfs_write(fs, ino, 0, data, sizeof(data)) == 0 && senfs_sync(fs) == 0);
        bad = device_block(fs, ino, 10);
        if (checksum) d.m.img[bad * 4096 + 9] ^= 1;
        else d.bad = bad;
        reset();
        CHECK(read_all(fs, ino, &got) == SENFS_ERR_IO && got == 0);
        CHECK(d.errors == 1 && d.error_offset == 10 * 4096 && d.error_block == bad);
        CHECK(!memcmp(back, data, 10 * 4096) && zeros(back + 10 * 4096, sizeof(back) - 10 * 4096));
        /* The other blocks still read, and a read of the bad one alone, or of part of it, is reported too. */
        CHECK(senfs_read(fs, ino, 11 * 4096, back, 4096, &got) == 0 && !memcmp(back, data + 11 * 4096, 4096));
        reset();
        CHECK(senfs_read(fs, ino, 10 * 4096, back, 4096, &got) == SENFS_ERR_IO && d.errors == 1);
        reset();
        CHECK(senfs_read(fs, ino, 10 * 4096 + 1, back, 10, &got) == SENFS_ERR_IO && d.errors == 1);
        /* So are a write and a truncate that have to carry part of it over. */
        reset();
        CHECK(senfs_write(fs, ino, 10 * 4096 + 1, "x", 1) == SENFS_ERR_IO && d.errors == 1);
        reset();
        CHECK(senfs_setattr(fs, ino, SENFS_SET_SIZE, &(struct senfs_attr){ .size = 10 * 4096 + 5 }) == SENFS_ERR_IO);
        CHECK(d.errors == 1);
        d.bad = NONE;
        if (checksum) d.m.img[bad * 4096 + 9] ^= 1;
        stop(fs);
    }
}

/* A run that fails once is read again block by block; a device that is gone is not asked again. */
static void test_failed_run(void)
{
    uint64_t ino;
    struct senfs *fs = start(64, &ino);
    size_t got;

    CHECK(senfs_write(fs, ino, 0, data, sizeof(data)) == 0 && senfs_sync(fs) == 0);
    CHECK(read_all(fs, ino, &got) == 0);     /* the tree nodes are cached from here on */
    reset();
    d.fail_read = -1;
    CHECK(read_all(fs, ino, &got) == 0 && !memcmp(back, data, sizeof(data)));
    CHECK(d.reads == 1 + N && d.errors == 0);
    reset();
    d.fail_read = SENFS_ERR_NODEV;
    CHECK(read_all(fs, ino, &got) == SENFS_ERR_NODEV && got == 0);
    CHECK(d.reads == 1 && d.errors == 0 && zeros(back, sizeof(back)));
    CHECK(senfs_error(fs) == SENFS_ERR_NODEV);
    senfs_unmount(fs);
    memdev_free(&d.m);
}

/* A write run that fails after part of it arrived: the call fails and the file is as before. */
static void test_failed_write(void)
{
    for (int gone = 0; gone < 2; gone++) {
        uint64_t ino;
        struct senfs *fs = start(64, &ino);
        size_t got;

        CHECK(senfs_write(fs, ino, 0, data, sizeof(data)) == 0 && senfs_sync(fs) == 0);
        d.fail_write = gone ? SENFS_ERR_NODEV : -1;
        CHECK(senfs_write(fs, ino, 0, data + 4096, 8 * 4096) == (gone ? SENFS_ERR_NODEV : SENFS_ERR_IO));
        CHECK(read_all(fs, ino, &got) == 0 && got == sizeof(data) && !memcmp(back, data, got));
        if (gone) {
            senfs_unmount(fs);
            memdev_free(&d.m);
            continue;
        }
        CHECK(senfs_write(fs, ino, 0, data + 4096, 8 * 4096) == 0);
        CHECK(senfs_read(fs, ino, 0, back, 8 * 4096, &got) == 0 && !memcmp(back, data + 4096, got));
        stop(fs);
    }
}

/* ---- too little memory for the write buffer ---- */

static int fail_at, allocs;
static bool nth_fails(void) { return ++allocs == fail_at; }

/* Whichever allocation of a mount fails, the mount either succeeds, with shorter runs, or says why not. */
static void test_small_memory(void)
{
    uint64_t ino, shorter = 0;
    struct senfs *fs = start(64, &ino);
    size_t got;

    CHECK(senfs_sync(fs) == 0);
    senfs_unmount(fs);
    for (fail_at = 1; fail_at < 200; fail_at++) {
        int r;

        allocs = 0;
        t_mem_fail = nth_fails;
        r = mount_dev(64, &fs);
        t_mem_fail = NULL;
        if (allocs < fail_at) {
            if (!r) senfs_unmount(fs);
            break;
        }
        CHECK(r == 0 || r == SENFS_ERR_NOMEM);
        if (r) continue;
        REQUIRE(senfs_tx_begin(fs) == 0);
        reset();
        CHECK(senfs_write(fs, ino, 0, data, sizeof(data)) == 0);
        if (d.biggest < N) shorter++;
        CHECK(read_all(fs, ino, &got) == 0 && !memcmp(back, data, sizeof(data)));
        senfs_unmount(fs);                   /* nothing committed: the next round starts from the same state */
    }
    CHECK(shorter > 0);
    memdev_free(&d.m);
}

/* A commit moves tree nodes that lie together in one call. */
static void test_commit_calls(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    uint64_t ino, other, blocks = 0;
    struct senfs *fs = start(64, &ino);
    char name[24];

    for (int i = 0; i < 500; i++) {
        snprintf(name, sizeof(name), "file%03d", i);
        REQUIRE(senfs_create(fs, ROOT, name, strlen(name), &init, NULL, 0, &other) == 0);
    }
    reset();
    d.blocks = &blocks;
    CHECK(senfs_sync(fs) == 0);
    CHECK(blocks > 20);                      /* nodes and the superblock */
    CHECK(d.writes * 4 < blocks);
    d.blocks = NULL;
    stop(fs);
}

/* A read longer than 64 blocks in one call, with a bad block and with a wrong checksum far into the run. */
static void test_long_run(void)
{
    enum { LONG = 200, AT = 150 };
    static uint8_t mine[LONG * 4096], got_back[LONG * 4096];
    uint64_t ino, phys, run;
    struct senfs *fs = start(SENFS_MAX_RUN, &ino);
    size_t got;

    for (size_t i = 0; i < sizeof(mine); i++) mine[i] = (uint8_t)(i * 2654435761u >> 9);
    CHECK(senfs_write(fs, ino, 0, mine, sizeof(mine)) == 0 && senfs_sync(fs) == 0);
    reset();
    CHECK(senfs_read(fs, ino, 0, got_back, sizeof(got_back), &got) == 0 && got == sizeof(mine));
    CHECK(!memcmp(got_back, mine, got) && d.biggest > 64);
    REQUIRE(senfs_map_lookup(fs, ino, AT, &phys, &run) == 0);
    d.bad = phys;
    CHECK(senfs_read(fs, ino, 0, got_back, sizeof(got_back), &got) == SENFS_ERR_IO);
    CHECK(!memcmp(got_back, mine, AT * 4096) && zeros(got_back + AT * 4096, 4096));
    d.bad = NONE;
    d.m.img[phys * 4096 + 5] ^= 1;
    CHECK(senfs_read(fs, ino, 0, got_back, sizeof(got_back), &got) == SENFS_ERR_IO);
    d.m.img[phys * 4096 + 5] ^= 1;
    stop(fs);
}

int main(void)
{
    test_sizes();
    test_small_adapter();
    test_caller_changes_buffer();
    test_bad_block();
    test_failed_run();
    test_failed_write();
    test_small_memory();
    test_commit_calls();
    test_long_run();
    CHECK(t_mem_live == 0);
    printf("test_runs: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
