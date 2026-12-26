/* SenFS "no space" tests: how much of a volume can be filled by a caller that never commits, how often a
 * full volume commits, and the commit a reservation makes to shrink a large transaction (design: "Space
 * reservation") under power cuts and device or memory errors.
 *
 * Usage: test_full [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

#define ROOT   SENFS_ROOT_INO
#define CHUNK  (64u << 10)               /* what a kernel driver writes per call */

static uint8_t zeros[CHUNK], pattern[CHUNK], got[CHUNK];

/* ---- a large volume that costs little memory ----
 *
 * The image comes from calloc and a block of zeros is not copied over a block of zeros, so file data of zeros
 * takes no memory: only tree nodes and superblocks do. */
static int sparse_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    struct memdev *m = ctx;

    if (block >= m->blocks || count > m->blocks - block) return -1;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *to = m->img + (block + i) * 4096;
        const uint8_t *from = (const uint8_t *)buf + (size_t)i * 4096;

        if (memcmp(to, from, 4096)) memcpy(to, from, 4096);
    }
    return 0;
}

static struct senfs *mount_dev(struct senfs_bdev dev, uint64_t dirty_bytes, uint32_t flags)
{
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .flags = flags, .cache_bytes = 8 * dirty_bytes, .dirty_bytes = dirty_bytes };
    struct senfs *fs = NULL;

    test_cache_opts(&o);
    return senfs_mount(&dev, &mem, &o, &fs) ? NULL : fs;
}

static struct senfs_info stat_of(struct senfs *fs)
{
    struct senfs_info in;

    senfs_stat(fs, &in);
    return in;
}

static int make(struct senfs *fs, const char *name, uint64_t *ino)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };

    return senfs_create(fs, ROOT, name, strlen(name), &init, NULL, 0, ino);
}

/* ---- filling ---- */

/* Fill a volume without ever syncing: one file (`per_file` 0) or files of `per_file` bytes each. Then, on the
 * full volume, count the commits of further refused calls and see that deleting and truncating work. */
static void fill(uint64_t blocks, uint64_t dirty_bytes, size_t per_file)
{
    struct senfs_info in;
    struct memdev m;
    uint64_t ino = 0, first = 0, files = 0, off = 0, before;
    char name[24];
    int r = 0;

    memdev_init(&m, blocks);
    REQUIRE(mkfs_default(&m) == 0);
    struct senfs_bdev dev = memdev_bdev(&m);
    dev.write = sparse_write;
    struct senfs *fs = mount_dev(dev, dirty_bytes, 0);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(make(fs, "first", &first) == 0);
    REQUIRE(senfs_write(fs, first, 0, zeros, CHUNK) == 0);
    ino = first;
    off = CHUNK;
    while (!r) {
        if (per_file && off >= per_file) {
            snprintf(name, sizeof(name), "f%llu", (unsigned long long)files++);
            r = make(fs, name, &ino);
            off = 0;
        }
        if (!r) {
            size_t n = per_file && per_file < CHUNK ? per_file : CHUNK;

            r = senfs_write(fs, ino, off, zeros, n);
            if (!r) off += n;
        }
    }
    CHECK(r == SENFS_ERR_NOSPC);
    /* Smaller writes still fit where a large one did not. */
    while (!(r = senfs_write(fs, ino, off, zeros, 4096))) off += 4096;
    CHECK(r == SENFS_ERR_NOSPC);
    CHECK(senfs_sync(fs) == 0);
    in = stat_of(fs);
    printf("  %6llu MiB, %s: %llu files, %llu commits; unusable %.1f MiB (reserve %.1f MiB)\n",
           (unsigned long long)(blocks / 256), per_file ? "small files" : "one file   ",
           (unsigned long long)files + 1, (unsigned long long)in.commits, in.free_blocks / 256.0,
           in.reserve_blocks / 256.0);
    CHECK(in.free_blocks <= in.reserve_blocks + 256);       /* within 1 MiB of the reserve */

    /* A program that keeps writing on a full volume. */
    before = in.commits;
    for (int i = 0; i < 1000; i++) {
        CHECK(senfs_write(fs, ino, off, zeros, 4096) == SENFS_ERR_NOSPC);
    }
    CHECK(senfs_sync(fs) == 0);
    printf("          1000 refused writes: %llu commits\n", (unsigned long long)(stat_of(fs).commits - before));
    CHECK(stat_of(fs).commits - before <= 6);                 /* at most to get pending blocks back once */

    /* Deleting and truncating work, and give the space back. */
    struct senfs_attr cut = { .size = 4096 };

    CHECK(senfs_setattr(fs, ino, SENFS_SET_SIZE, &cut) == 0);
    CHECK(senfs_unlink(fs, ROOT, "first", 5, 0) == 0);
    CHECK(senfs_sync(fs) == 0);
    REQUIRE(make(fs, "again", &ino) == 0);
    CHECK(senfs_write(fs, ino, 0, zeros, 4096) == 0);
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "full", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

/* ---- what senfs_stat calls available ---- */

/* The blocks a file can really still take: write one until "no space", then take it away again. */
static uint64_t probe(struct senfs *fs)
{
    uint64_t ino, off = 0;

    if (make(fs, "probe", &ino)) return 0;
    for (size_t n = CHUNK; n >= 4096; n = n > 4096 ? 4096 : 0) {
        while (!senfs_write(fs, ino, off, zeros, n)) off += n;
    }
    struct senfs_attr a = { 0 };

    /* The size, not the sum: a refused write keeps the steps it had completed, and with a write buffer a
     * write of a few blocks can be two steps. */
    CHECK(senfs_getattr(fs, ino, &a) == 0 && a.size >= off);
    off = a.size;
    CHECK(senfs_unlink(fs, ROOT, "probe", 5, 0) == 0);
    CHECK(senfs_sync(fs) == 0);
    return off / 4096;
}

/* Never more than can be written, and not much less: a 64th and 64 blocks. */
static void check_avail(struct senfs *fs, uint64_t *worst_short)
{
    struct senfs_info in;

    CHECK(senfs_sync(fs) == 0);
    senfs_stat(fs, &in);
    uint64_t avail = in.avail_blocks, real = probe(fs);

    if (avail > real || real - avail > real / 64 + 64) {
        printf("  available %llu, written %llu, free %llu, reserve %llu\n", (unsigned long long)avail,
               (unsigned long long)real, (unsigned long long)in.free_blocks, (unsigned long long)in.reserve_blocks);
    }
    CHECK(avail <= real);
    CHECK(real - avail <= real / 64 + 64);
    if (real - avail > *worst_short) *worst_short = real - avail;
}

/* Fill in eight steps, by one file (`per_file` 0) or by files of `per_file` bytes, and look at every step and
 * on the full volume. */
static void available(uint64_t blocks, uint64_t dirty_bytes, size_t per_file)
{
    struct senfs_info in;
    struct memdev m;
    uint64_t ino = 0, off = 0, files = 0, worst = 0, first, data = 0;
    char name[24];
    int r = 0;

    memdev_init(&m, blocks);
    REQUIRE(mkfs_default(&m) == 0);
    struct senfs_bdev dev = memdev_bdev(&m);
    dev.write = sparse_write;
    struct senfs *fs = mount_dev(dev, dirty_bytes, 0);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(make(fs, "data", &ino) == 0);
    CHECK(senfs_sync(fs) == 0);
    senfs_stat(fs, &in);
    first = in.avail_blocks;
    while (!r && !t_failed) {
        check_avail(fs, &worst);
        senfs_stat(fs, &in);
        uint64_t stop = data + in.avail_blocks / 4 * 4096 + 64 * 4096;      /* a quarter of what is left */

        while (!r && data < stop) {
            size_t n = per_file ? per_file : CHUNK;

            if (per_file) {
                snprintf(name, sizeof(name), "f%llu", (unsigned long long)files++);
                r = make(fs, name, &ino);
                off = 0;
            }
            if (!r) r = senfs_write(fs, ino, off, zeros, n);
            if (!r) off += n, data += n;
        }
        CHECK(r == 0 || r == SENFS_ERR_NOSPC);
    }
    /* what is left takes single blocks: after those, nothing may be called available */
    while (!senfs_write(fs, ino, off, zeros, 4096)) off += 4096;
    CHECK(senfs_sync(fs) == 0);
    senfs_stat(fs, &in);
    CHECK(in.avail_blocks == 0);
    printf("  %6llu MiB, %s: available when empty %llu blocks, %llu of data written, at most %llu short\n",
           (unsigned long long)(blocks / 256), per_file ? "small files" : "one file   ", (unsigned long long)first,
           (unsigned long long)(data / 4096), (unsigned long long)worst);
    /* and deleting shows at once */
    if (!per_file) CHECK(senfs_unlink(fs, ROOT, "data", 4, 0) == 0);
    else for (uint64_t i = 0; i < files / 2; i++) {
        snprintf(name, sizeof(name), "f%llu", (unsigned long long)i);
        CHECK(senfs_unlink(fs, ROOT, name, strlen(name), 0) == 0);
    }
    check_avail(fs, &worst);
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

/* ---- the forced commit under power cuts and errors ----
 *
 * One transaction writes a file until "no space". The dirty cap is too large to force a commit, so every
 * commit on the way is one the reservation makes. */
#define SMALL_BLOCKS  2048u              /* 8 MiB */
#define NO_CAP        (16u << 20)

static uint64_t written;                 /* bytes of "f" that were reported written */

static int fill_small(struct senfs *fs, uint64_t *ino)
{
    int r = senfs_lookup(fs, ROOT, "f", 1, ino);

    written = 0;
    if (r) return r;
    while (!(r = senfs_write(fs, *ino, written, pattern, CHUNK))) written += CHUNK;
    return r;
}

/* Every state on the device must be clean and hold in "f" a beginning of what was written: whole blocks (one
 * call is several steps on a fragmented volume, and a commit can fall between them). */
static void look(struct memdev *m)
{
    struct senfs *fs = mount_dev(memdev_bdev(m), NO_CAP, SENFS_MOUNT_RDONLY);
    struct senfs_attr a;
    uint64_t ino;
    size_t n;

    CHECK(fs != NULL);
    if (!fs) return;
    CHECK(fs_check(fs, "cut", NULL) == 0);
    CHECK(senfs_lookup(fs, ROOT, "f", 1, &ino) == 0);
    CHECK(senfs_getattr(fs, ino, &a) == 0 && a.size % 4096 == 0);
    for (uint64_t off = 0; off < a.size && !t_failed; off += CHUNK) {
        size_t part = a.size - off < CHUNK ? (size_t)(a.size - off) : CHUNK;

        CHECK(senfs_read(fs, ino, off, got, part, &n) == 0 && n == part && !memcmp(got, pattern, part));
    }
    senfs_unmount(fs);
}

/* A volume with the empty file "f", committed. */
static void small_volume(struct memdev *m)
{
    uint64_t ino;

    memdev_init(m, SMALL_BLOCKS);
    REQUIRE(mkfs_default(m) == 0);
    struct senfs *fs = mount_dev(memdev_bdev(m), NO_CAP, 0);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(make(fs, "f", &ino) == 0);
    REQUIRE(senfs_tx_commit(fs) == 0);
    senfs_unmount(fs);
}

static void power_cuts(uint64_t seed)
{
    struct memdev start, img, cut;
    struct recorder rec;
    struct rng rng;
    uint64_t ino, commits, points = 0;
    size_t tail = 0;

    memset(&rec, 0, sizeof(rec));
    rng_seed(&rng, seed);
    small_volume(&start);
    memdev_clone(&rec.dev, &start);
    rec.last_sb = 1;
    struct senfs *fs = mount_dev(recorder_bdev(&rec), NO_CAP, 0);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(fill_small(fs, &ino) == SENFS_ERR_NOSPC);
    commits = stat_of(fs).commits;
    CHECK(commits > 0);                                  /* the reservation committed on the way */
    senfs_unmount(fs);                                   /* what it did not commit is dropped */

    memdev_clone(&img, &start);                          /* everything up to the last flush */
    for (size_t i = 0; i <= rec.n && !t_failed; i++) {
        /* A cut just before write i: the writes since the last flush, all of them, then some and torn. */
        memdev_clone(&cut, &img);
        for (size_t k = tail; k < i; k++) {
            if (!rec.log[k].flush) memcpy(cut.img + rec.log[k].block * 4096, rec.log[k].data, 4096);
        }
        look(&cut);
        memdev_free(&cut);
        memdev_clone(&cut, &img);
        recorder_apply_tail(&cut, rec.log, tail, i, &rng);
        look(&cut);
        memdev_free(&cut);
        points++;
        if (i < rec.n && rec.log[i].flush) {
            for (size_t k = tail; k < i; k++) {
                if (!rec.log[k].flush) memcpy(img.img + rec.log[k].block * 4096, rec.log[k].data, 4096);
            }
            tail = i + 1;
        }
    }
    printf("  power cut at each of %llu points across %llu forced commits\n", (unsigned long long)points,
           (unsigned long long)commits);
    memdev_free(&img);
    memdev_free(&start);
    recorder_free(&rec);
    CHECK(t_mem_live == 0);
}

/* Fails the n-th write or flush and every one after the call it hits, or one allocation. */
static struct { struct senfs_bdev real; uint64_t calls, fail_at; } io;
static struct { uint64_t calls, fail_at; } alloc;

static int f_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    return ++io.calls == io.fail_at ? -1 : io.real.write(ctx, block, count, buf);
}

static int f_flush(void *ctx) { return ++io.calls == io.fail_at ? -1 : io.real.flush(ctx); }
static bool fail_alloc(void) { return ++alloc.calls == alloc.fail_at; }

/* One run with a fault armed only while the transaction is filled; returns the calls of that kind it made. */
static uint64_t faulty_fill(const struct memdev *start, uint64_t io_at, uint64_t alloc_at)
{
    struct memdev m;
    uint64_t ino, made;
    int r, sticky;

    memdev_clone(&m, start);
    io.real = memdev_bdev(&m);
    struct senfs_bdev dev = io.real;
    dev.write = f_write;
    dev.flush = f_flush;
    io.fail_at = alloc.fail_at = 0;
    struct senfs *fs = mount_dev(dev, NO_CAP, 0);
    REQUIRE(fs != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    io.calls = alloc.calls = 0;
    io.fail_at = io_at;
    alloc.fail_at = alloc_at;
    t_mem_fail = fail_alloc;
    r = fill_small(fs, &ino);
    t_mem_fail = NULL;
    made = io_at ? io.calls : alloc.calls;
    io.fail_at = 0;
    sticky = senfs_error(fs);
    if (sticky) {                                        /* a commit failed while writing: nothing more */
        CHECK(senfs_write(fs, ino, 0, pattern, CHUNK) == sticky);
        CHECK(senfs_unlink(fs, ROOT, "f", 1, 0) == sticky);
    } else {                                             /* the transaction is open and works */
        CHECK(r != 0);
        int next = senfs_write(fs, ino, 0, pattern, CHUNK);

        CHECK(next == 0 || next == SENFS_ERR_NOSPC);
        CHECK(senfs_sync(fs) == 0);
        CHECK(fs_check(fs, "after-error", NULL) == 0);
    }
    senfs_unmount(fs);
    look(&m);                                            /* and a remount finds a clean state */
    memdev_free(&m);
    return made;
}

static void errors(void)
{
    struct memdev start;
    uint64_t calls, allocs, step;

    small_volume(&start);
    calls = faulty_fill(&start, UINT64_MAX, 0);
    allocs = faulty_fill(&start, 0, UINT64_MAX);
    /* The commits are at the end of the run: every call of its last quarter, and a sample before that. */
    step = calls / 40 + 1;
    for (uint64_t n = 1; n <= calls && !t_failed; n += n > calls - calls / 4 ? 1 : step) faulty_fill(&start, n, 0);
    step = allocs / 40 + 1;
    for (uint64_t n = 1; n <= allocs && !t_failed; n += n > allocs - allocs / 4 ? 1 : step) faulty_fill(&start, 0, n);
    printf("  a failed write or flush (of %llu) and a failed allocation (of %llu) on the way\n",
           (unsigned long long)calls, (unsigned long long)allocs);
    memdev_free(&start);
    CHECK(t_mem_live == 0);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;

    for (size_t i = 0; i < sizeof(pattern); i++) pattern[i] = (uint8_t)(i * 7 + (i >> 8) + 1);
    /* Sizes of a small and a large disk, with the dirty caps a kernel would use for them. */
    fill(32768, 256u << 10, 0);
    fill(32768, 256u << 10, 4096);
    fill(524288, 2u << 20, 0);
    fill(524288, 2u << 20, CHUNK);
    available(1024, 64u << 10, 0);
    available(1024, 64u << 10, 4096);
    available(32768, 256u << 10, 0);
    available(32768, 256u << 10, 4096);
    available(524288, 2u << 20, 0);
    available(524288, 2u << 20, CHUNK);
    power_cuts(seed);
    errors();
    printf("test_full: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
