/* SenFS grow: a volume takes in more of its device. Files stay as they were, the new space is usable to the
 * last block, a power cut or a failure leaves the old size or the new one, and a grown volume keeps its middle
 * superblock group where it was, which the checker, repair and an ordinary mount have to know.
 *
 * Usage: test_grow [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

#define SMALL 1024u                          /* blocks at mkfs */
#define DEVICE 4096u                         /* blocks of the device */
#define ROOT SENFS_ROOT_INO
#define FILES 6

/* ---- a device that fails on order ---- */

enum { NEVER, ONCE, FROM_THERE_ON };

static struct {
    struct memdev *m;
    int mode, result;
    uint64_t at, calls, failed;
    bool memory;
} f;

static bool fails(bool memory)
{
    if (f.mode == NEVER || memory != f.memory) return false;
    if (++f.calls != f.at && !(f.mode == FROM_THERE_ON && f.calls > f.at)) return false;
    f.failed++;
    return true;
}

static int d_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    (void)ctx;
    if (fails(false)) return f.result;
    if (block >= f.m->blocks || count > f.m->blocks - block) return -1;
    memcpy(buf, f.m->img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int d_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    (void)ctx;
    if (fails(false)) return f.result;
    if (block >= f.m->blocks || count > f.m->blocks - block) return -1;
    memcpy(f.m->img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int d_flush(void *ctx) { (void)ctx; return fails(false) ? f.result : 0; }
static uint64_t d_size(void *ctx) { (void)ctx; return f.m->blocks; }
static bool no_memory(void) { return fails(true); }

static struct senfs_bdev faulty(struct memdev *m)
{
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, SENFS_MAX_RUN };

    f.m = m;
    f.mode = NEVER;
    return dev;
}

static void arm(int mode, uint64_t at, bool memory, int result)
{
    f.mode = mode;
    f.at = at;
    f.memory = memory;
    f.result = result;
    f.calls = f.failed = 0;
}

/* ---- volumes and their files ---- */

static uint8_t data[64 * 4096], back[64 * 4096];

static size_t file_size(int i) { return (size_t)(i * 9 + 1) * 4096 - (size_t)i * 700; }

static void content(int i, size_t n)
{
    for (size_t k = 0; k < n; k++) data[k] = (uint8_t)((k + 1) * 2654435761u >> (7 + i));
}

static struct senfs *mount_at(struct senfs_bdev *dev, uint32_t flags)
{
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .flags = flags, .cache_bytes = 1 };
    struct senfs *fs = NULL;

    CHECK(senfs_mount(dev, &mem, &o, &fs) == 0);
    REQUIRE(fs != NULL);
    return fs;
}

/* A volume of `total` blocks on a device of `device` blocks, holding FILES files. */
static void make_volume(struct memdev *m, uint64_t total, uint64_t device)
{
    struct senfs_mkfs_opts mk = { .total_blocks = total, .uuid = { 4, 2 } };
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev;
    struct senfs *fs;
    uint64_t ino;
    char name[8];

    memdev_init(m, device);
    dev = memdev_bdev(m);
    REQUIRE(senfs_mkfs(&dev, &mem, &mk) == 0);
    fs = mount_at(&dev, 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    for (int i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        content(i, file_size(i));
        REQUIRE(senfs_create(fs, ROOT, name, strlen(name), &init, NULL, 0, &ino) == 0);
        REQUIRE(senfs_write(fs, ino, 0, data, file_size(i)) == 0);
    }
    REQUIRE(senfs_tx_commit(fs) == 0);
    senfs_unmount(fs);
}

static void files_intact(struct senfs *fs)
{
    uint64_t ino;
    char name[8];
    size_t got;

    for (int i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        content(i, file_size(i));
        CHECK(senfs_lookup(fs, ROOT, name, strlen(name), &ino) == 0);
        CHECK(senfs_read(fs, ino, 0, back, sizeof(back), &got) == 0 && got == file_size(i) && !memcmp(back, data, got));
    }
}

static struct senfs_info info_of(struct senfs *fs)
{
    struct senfs_info info;

    senfs_stat(fs, &info);
    return info;
}

/* Write until the volume says it is full. Returns the blocks that went in; the file stays. */
static uint64_t fill(struct senfs *fs, const char *name)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    uint64_t ino, blocks = 0;
    int r = 0;

    content(1, sizeof(data));
    CHECK(senfs_create(fs, ROOT, name, strlen(name), &init, NULL, 0, &ino) == 0);
    for (uint32_t step = 64; step; step /= 2) {
        while (!(r = senfs_write(fs, ino, blocks * 4096, data, (size_t)step * 4096))) blocks += step;
        CHECK(r == SENFS_ERR_NOSPC);
    }
    return blocks;
}

static void sound(struct senfs *fs, const char *tag)
{
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, tag, NULL) == 0);
    files_intact(fs);
}

/* ---- tests ---- */

static void test_sizes(void)
{
    /* One block; a little; the old middle group's place becomes less than the new middle; far more. */
    static const uint64_t sizes[] = { SMALL + 1, SMALL + 7, 2 * SMALL + 100, DEVICE };
    struct memdev base, m;

    make_volume(&base, SMALL, DEVICE);
    for (int full = 0; full < 2; full++) {
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            struct senfs_bdev dev;
            struct senfs *fs;
            struct senfs_info before, after;
            uint64_t ino;

            memdev_clone(&m, &base);
            dev = memdev_bdev(&m);
            fs = mount_at(&dev, 0);
            REQUIRE(senfs_tx_begin(fs) == 0);
            if (full) fill(fs, "ballast");
            /* Work that is pending goes in before the growth. */
            CHECK(senfs_create(fs, ROOT, "pending", 7, &(struct senfs_attr){ .mode = SENFS_S_IFREG | 0600 }, NULL, 0,
                               NULL) == 0);
            before = info_of(fs);
            CHECK(senfs_grow(fs, sizes[s]) == 0);
            after = info_of(fs);
            CHECK(after.total_blocks == sizes[s] && after.tx_open && !after.tx_changed);
            CHECK(senfs_lookup(fs, ROOT, "pending", 7, &ino) == 0);
            CHECK(after.free_blocks + 64 >= before.free_blocks + sizes[s] - SMALL);
            sound(fs, "grown");
            senfs_unmount(fs);

            fs = mount_at(&dev, 0);
            CHECK(info_of(fs).total_blocks == sizes[s] && fs->middle == SMALL / 2 && fs->grown);
            REQUIRE(senfs_tx_begin(fs) == 0);
            sound(fs, "grown, mounted again");
            /* Every new block can be used: what stays free is the reserve and what a step sets aside for metadata. */
            fill(fs, "rest");
            after = info_of(fs);
            CHECK(after.ready_blocks <= after.reserve_blocks + 160 && after.reserve_blocks == senfs_reserve_for(sizes[s]));
            sound(fs, "grown and filled");
            /* Many generations, so that every slot holds the new size, and another growth. */
            for (int i = 0; i < 10; i++) CHECK(senfs_tx_rewrite(fs) == 0);
            if (sizes[s] < DEVICE) {
                CHECK(senfs_grow(fs, DEVICE) == 0 && info_of(fs).total_blocks == DEVICE);
                sound(fs, "grown twice");
            }
            senfs_unmount(fs);
            fs = mount_at(&dev, SENFS_MOUNT_RDONLY);
            files_intact(fs);
            CHECK(fs_check(fs, "read-only", NULL) == 0);
            senfs_unmount(fs);
            memdev_free(&m);
        }
    }
    memdev_free(&base);
}

static void test_refusals(void)
{
    struct memdev m;
    struct senfs_bdev dev;
    struct senfs *fs;
    uint64_t gen;

    make_volume(&m, SMALL, DEVICE);
    dev = memdev_bdev(&m);
    fs = mount_at(&dev, 0);
    gen = info_of(fs).generation;
    CHECK(senfs_grow(fs, SMALL) == 0);
    CHECK(senfs_grow(fs, SMALL - 1) == SENFS_ERR_INVAL);
    CHECK(senfs_grow(fs, DEVICE + 1) == SENFS_ERR_INVAL);
    CHECK(info_of(fs).generation == gen && info_of(fs).total_blocks == SMALL && !info_of(fs).tx_open);
    CHECK(senfs_grow(fs, SMALL + 8) == 0 && !info_of(fs).tx_open);      /* closed before, closed after */
    senfs_unmount(fs);
    fs = mount_at(&dev, SENFS_MOUNT_RDONLY);
    CHECK(senfs_grow(fs, DEVICE) == SENFS_ERR_ROFS);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* A failure at every device call and every allocation of a grow: the old size and counters, or done. */
static void test_faults_during_grow(void)
{
    struct memdev base, m;
    uint64_t runs = 0;
    int failed = t_failed;

    make_volume(&base, SMALL, DEVICE);
    for (int kind = 0; kind < 3; kind++) {                   /* I/O error, device gone, no memory */
        for (int mode = ONCE; mode <= FROM_THERE_ON; mode++) {
            bool more = true;

            for (uint64_t at = 1; more && at < 500 && t_failed == failed; at++, runs++) {
                struct senfs_bdev dev;
                struct senfs *fs;
                struct senfs_info before, after;
                uint64_t total;
                int r;

                memdev_clone(&m, &base);
                dev = faulty(&m);
                fs = mount_at(&dev, 0);
                REQUIRE(senfs_tx_begin(fs) == 0);
                before = info_of(fs);
                arm(mode, at, kind == 2, kind == 1 ? SENFS_ERR_NODEV : -1);
                r = senfs_grow(fs, DEVICE);
                more = f.failed > 0;
                f.mode = NEVER;
                after = info_of(fs);
                if (!r) {
                    CHECK(after.total_blocks == DEVICE);
                } else {
                    CHECK(r == (kind == 0 ? SENFS_ERR_IO : kind == 1 ? SENFS_ERR_NODEV : SENFS_ERR_NOMEM));
                    CHECK(after.total_blocks == before.total_blocks && after.free_blocks == before.free_blocks &&
                          after.ready_blocks == before.ready_blocks && after.reserve_blocks == before.reserve_blocks);
                    /* Without a sticky error the volume goes on, and can still grow. */
                    if (!senfs_error(fs)) {
                        CHECK(after.tx_open);
                        files_intact(fs);
                        CHECK(senfs_grow(fs, DEVICE) == 0);
                    } else {
                        files_intact(fs);
                    }
                }
                senfs_unmount(fs);
                fs = mount_at(&dev, 0);
                total = info_of(fs).total_blocks;
                CHECK(total == SMALL || total == DEVICE);
                REQUIRE(senfs_tx_begin(fs) == 0);
                sound(fs, "after a failed grow");
                senfs_unmount(fs);
                memdev_free(&m);
            }
        }
    }
    printf("test_grow: %llu grows with a failure\n", (unsigned long long)runs);
    memdev_free(&base);
}

/* A power cut at every write of a grow: what is left mounts with the old size or the new one. */
static void test_crash_during_grow(uint64_t seed)
{
    static const uint64_t sizes[] = { SMALL + 1, DEVICE };
    struct rng rng;
    uint64_t images = 0, grown = 0;
    int failed = t_failed;

    rng_seed(&rng, seed);
    for (size_t s = 0; s < 2; s++) {
        struct memdev start, img, cut;
        struct recorder rec;
        struct senfs_bdev dev;
        struct senfs *fs;
        size_t tail = 0;

        memset(&rec, 0, sizeof(rec));
        make_volume(&rec.dev, SMALL, DEVICE);
        memdev_clone(&start, &rec.dev);
        dev = recorder_bdev(&rec);
        fs = mount_at(&dev, 0);
        CHECK(senfs_grow(fs, sizes[s]) == 0);
        senfs_unmount(fs);

        memdev_clone(&img, &start);
        for (size_t i = 0; i <= rec.n && t_failed == failed; i++) {
            /* img holds what was durable at the last flush; log[tail..i) may be there in part and any order. */
            for (int v = 0; v < 40; v++, images++) {
                struct senfs_bdev cd;
                uint64_t total;

                memdev_clone(&cut, &img);
                if (v) recorder_apply_tail(&cut, rec.log, tail, i, &rng);
                cd = memdev_bdev(&cut);
                fs = mount_at(&cd, 0);
                total = info_of(fs).total_blocks;
                CHECK(total == SMALL || total == sizes[s]);
                grown += total != SMALL;
                files_intact(fs);
                CHECK(fs_check(fs, "cut grow", NULL) == 0);
                senfs_unmount(fs);
                memdev_free(&cut);
            }
            if (i < rec.n && rec.log[i].flush) {
                for (size_t j = tail; j < i; j++) memcpy(img.img + rec.log[j].block * 4096, rec.log[j].data, 4096);
                tail = i + 1;
            }
        }
        memdev_free(&img);
        memdev_free(&start);
        recorder_free(&rec);
    }
    CHECK(grown > 0 && grown < images);
    printf("test_grow: %llu images of a cut grow, %llu of them with the new size\n", (unsigned long long)images,
           (unsigned long long)grown);
}

static uint8_t *superblock(struct memdev *m, uint64_t middle, int slot)
{
    return m->img + senfs_slot_block(middle, slot) * 4096;
}

static void seal(uint8_t *sb)
{
    senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, SENFS_BLOCK_SIZE - SB_CRC_START));
}

/* What a grown volume records, and that a never grown one records nothing new. */
static void test_format(void)
{
    static const uint64_t bad[] = { 0, 1, 5, SENFS_MIN_BLOCKS / 2 - 1, DEVICE / 2 + 1, DEVICE, UINT64_MAX };
    struct senfs_mem mem = test_mem();
    struct senfs_probe_info probe;
    struct memdev m, copy;
    struct senfs_bdev dev;
    struct senfs *fs = NULL;

    make_volume(&m, SMALL, DEVICE);
    dev = memdev_bdev(&m);
    for (int s = 0; s < SENFS_SB_SLOTS; s++) {
        const uint8_t *sb = superblock(&m, SMALL / 2, s);

        CHECK(!senfs_get64(sb + SB_INCOMPAT) && !senfs_get64(sb + SB_MIDDLE));
    }
    fs = mount_at(&dev, 0);
    CHECK(senfs_grow(fs, DEVICE) == 0 && senfs_tx_begin(fs) == 0);
    for (int i = 0; i < 9; i++) CHECK(senfs_tx_rewrite(fs) == 0);
    senfs_unmount(fs);
    for (int s = 0; s < SENFS_SB_SLOTS; s++) {
        const uint8_t *sb = superblock(&m, SMALL / 2, s);

        CHECK(senfs_get64(sb + SB_INCOMPAT) == SENFS_INCOMPAT_GROWN && senfs_get64(sb + SB_MIDDLE) == SMALL / 2);
    }
    CHECK(senfs_probe(&dev, &mem, &probe) == 0 && probe.kind == SENFS_PROBE_SENFS && probe.total_blocks == DEVICE);
    /* A middle group that cannot be there, under a good checksum: such a superblock is not used. */
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int r;

        memdev_clone(&copy, &m);
        for (int s = 0; s < SENFS_SB_SLOTS; s++) {
            senfs_put64(superblock(&copy, SMALL / 2, s) + SB_MIDDLE, bad[i]);
            seal(superblock(&copy, SMALL / 2, s));
        }
        dev = memdev_bdev(&copy);
        r = senfs_mount(&dev, &mem, NULL, &fs);
        CHECK(r == SENFS_ERR_CORRUPT);
        if (!r) senfs_unmount(fs);
        memdev_free(&copy);
    }
    /* A feature this code does not know still refuses. */
    for (int s = 0; s < SENFS_SB_SLOTS; s++) {
        senfs_put64(superblock(&m, SMALL / 2, s) + SB_INCOMPAT, SENFS_INCOMPAT_GROWN | 2);
        seal(superblock(&m, SMALL / 2, s));
    }
    dev = memdev_bdev(&m);
    CHECK(senfs_mount(&dev, &mem, NULL, &fs) == SENFS_ERR_NOTSUP);
    memdev_free(&m);
}

/* All four superblocks at the start are gone: repair searches for the middle group and writes them again. */
static void test_lost_start(void)
{
    static const uint64_t sizes[] = { SMALL, SMALL + 1, DEVICE };
    struct senfs_mem mem = test_mem();

    for (size_t s = 0; s < 3; s++) {                         /* SMALL: never grown, on a larger device */
        struct senfs_repair_opts o = { 0 };
        struct senfs_repair_result res;
        struct memdev m;
        struct senfs_bdev dev;
        struct senfs *fs = NULL;
        uint8_t zero[4096] = { 0 };

        make_volume(&m, SMALL, DEVICE);
        dev = memdev_bdev(&m);
        fs = mount_at(&dev, 0);
        CHECK(senfs_grow(fs, sizes[s]) == 0 && senfs_tx_begin(fs) == 0);
        for (int i = 0; i < 9; i++) CHECK(senfs_tx_rewrite(fs) == 0);
        senfs_unmount(fs);
        for (int k = 0; k < SENFS_SB_GROUP; k++) memcpy(superblock(&m, SMALL / 2, 2 * k), zero, 4096);
        CHECK(senfs_mount(&dev, &mem, NULL, &fs) == SENFS_ERR_CORRUPT);

        CHECK(senfs_repair(&dev, &mem, &o, &res) == SENFS_ERR_CORRUPT && res.problems_before > 0);
        CHECK(!memcmp(superblock(&m, SMALL / 2, 0), zero, 4096));       /* only looked */
        o.write = true;
        CHECK(senfs_repair(&dev, &mem, &o, &res) == 0);
        for (int k = 0; k < SENFS_SB_GROUP; k++) {
            CHECK(!memcmp(superblock(&m, SMALL / 2, 2 * k), SENFS_SB_MAGIC, 8));
        }
        fs = mount_at(&dev, 0);
        CHECK(info_of(fs).total_blocks == sizes[s]);
        REQUIRE(senfs_tx_begin(fs) == 0);
        sound(fs, "repaired");
        senfs_unmount(fs);
        memdev_free(&m);
    }
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 10) : 1;

    t_mem_fail = no_memory;
    test_sizes();
    test_refusals();
    test_faults_during_grow();
    test_crash_during_grow(seed);
    test_format();
    test_lost_start();
    t_mem_fail = NULL;
    CHECK(t_mem_live == 0);
    printf("test_grow: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
