/* SenFS unit tests: CRC32C, mkfs and mount, the key-value interface, transactions, the shared tree, the
 * superblock ring and the format rules a mount must enforce. Small, fixed, no randomness. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_format.h"

#define BLOCKS 2048u                         /* 8 MiB image */

static struct senfs *mount_dev(struct memdev *m, uint32_t flags, uint64_t max_gen, int *err)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .flags = flags, .max_generation = max_gen };
    struct senfs *fs = NULL;
    int r = senfs_mount(&dev, &mem, &o, &fs);

    if (err) *err = r;
    return r ? NULL : fs;
}

static struct senfs_key K(uint64_t obj, uint64_t off)
{
    struct senfs_key k = { obj, 0x80, off };
    return k;
}

static struct senfs_key X(uint64_t obj)
{
    struct senfs_key k = { obj, SENFS_ITEM_EXTENT, 0 };
    return k;
}

static void test_crc(void)
{
    CHECK(senfs_crc32c(0, "123456789", 9) == 0xE3069283u);
    CHECK(senfs_crc32c(0, "", 0) == 0);
    CHECK(senfs_crc32c(senfs_crc32c(0, "1234", 4), "56789", 5) == 0xE3069283u);
}

static void test_mkfs_mount(void)
{
    struct memdev m;
    struct senfs_info info;
    struct senfs_check_result res;
    struct senfs *fs;
    int err;

    memdev_init(&m, BLOCKS);
    CHECK(mount_dev(&m, 0, 0, &err) == NULL && err == SENFS_ERR_CORRUPT);     /* blank device */
    REQUIRE(mkfs_default(&m) == 0);
    fs = mount_dev(&m, 0, 0, &err);
    REQUIRE(fs != NULL);
    senfs_stat(fs, &info);
    CHECK(info.generation == 1 && info.total_blocks == BLOCKS);
    CHECK(info.free_blocks == BLOCKS - 14 && info.ready_blocks == info.free_blocks);
    CHECK(info.reserve_blocks == 256);                   /* the floor for small volumes */
    CHECK(fs_check(fs, "fresh", &res) == 0);
    CHECK(res.nodes == 5 && res.referenced_blocks == 5 && res.free_blocks == BLOCKS - 14);
    senfs_unmount(fs);
    CHECK(t_mem_live == 0);
    memdev_free(&m);
}

static void test_kv_basic(void)
{
    struct memdev m;
    struct senfs *fs;
    struct senfs_key k = K(1, 0), found;
    uint8_t buf[1000], big[SENFS_MAX_VALUE];
    uint32_t len;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    REQUIRE((fs = mount_dev(&m, 0, 0, NULL)) != NULL);
    memset(big, 0xAB, sizeof(big));

    CHECK(senfs_kv_put(fs, &k, "a", 1) == SENFS_ERR_INVAL);                    /* no transaction */
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == SENFS_ERR_NOENT);
    CHECK(senfs_tx_commit(fs) == SENFS_ERR_INVAL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_tx_begin(fs) == SENFS_ERR_BUSY);
    CHECK(senfs_kv_put(fs, &k, "hello", 5) == 0);
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == 0 && len == 5 && memcmp(buf, "hello", 5) == 0);
    CHECK(senfs_kv_put(fs, &k, "HELLO", 5) == 0);                              /* same size: in place */
    CHECK(senfs_kv_put(fs, &k, big, sizeof(big)) == 0);                        /* other size */
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == 0 && len == sizeof(big) && buf[994] == 0xAB);
    CHECK(senfs_kv_put(fs, &k, big, sizeof(big) + 1) == SENFS_ERR_INVAL);
    k.type = 0x20;
    CHECK(senfs_kv_put(fs, &k, "x", 1) == SENFS_ERR_INVAL);                    /* not a test type */
    k = K(2, 7);
    CHECK(senfs_kv_put(fs, &k, "", 0) == 0);                                   /* empty value */
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == 0 && len == 0);
    k = K(1, 1);
    CHECK(senfs_kv_next(fs, &k, &found, buf, sizeof(buf), &len) == 0 && found.obj == 2 && found.off == 7);
    k = K(3, 0);
    CHECK(senfs_kv_next(fs, &k, &found, buf, sizeof(buf), &len) == SENFS_ERR_NOENT);
    CHECK(senfs_kv_del(fs, &k) == SENFS_ERR_NOENT);
    CHECK(senfs_check(fs, NULL, NULL) == SENFS_ERR_BUSY);                      /* uncommitted changes */
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "kv", NULL) == 0);

    /* Abort throws the change away; unmount without commit does the same. */
    REQUIRE(senfs_tx_begin(fs) == 0);
    k = K(1, 0);
    CHECK(senfs_kv_del(fs, &k) == 0);
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == SENFS_ERR_NOENT);
    CHECK(senfs_tx_abort(fs) == 0);
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == 0 && len == sizeof(big));
    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_kv_del(fs, &k) == 0);
    senfs_unmount(fs);
    REQUIRE((fs = mount_dev(&m, SENFS_MOUNT_RDONLY, 0, NULL)) != NULL);
    CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == 0 && len == sizeof(big));
    CHECK(senfs_tx_begin(fs) == SENFS_ERR_ROFS);
    CHECK(fs_check(fs, "ro", NULL) == 0);
    senfs_unmount(fs);
    CHECK(t_mem_live == 0);
    memdev_free(&m);
}

/* Values that change their length where they are: every key gets longer, shorter and empty in turns, in leaves
 * that fill up and split and in ones that empty and merge, and the tree must hold exactly what was put. */
static void test_kv_resize(void)
{
    enum { KEYS = 300, ROUNDS = 12 };
    static const uint32_t sizes[] = { 0, 1, 40, 41, 7, 300, 0, 995, 64, 2, 500, 33 };
    struct memdev m;
    struct senfs *fs;
    uint32_t have[KEYS], len;
    uint8_t val[SENFS_MAX_VALUE], buf[SENFS_MAX_VALUE];

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    REQUIRE((fs = mount_dev(&m, 0, 0, NULL)) != NULL);
    for (unsigned round = 0; round < ROUNDS; round++) {
        REQUIRE(senfs_tx_begin(fs) == 0);
        for (unsigned i = 0; i < KEYS; i++) {
            struct senfs_key k = K(1 + i % 7, i);

            have[i] = sizes[(round + i * 5) % 12];
            memset(val, (int)(round * 31 + i), sizeof(val));
            CHECK(senfs_kv_put(fs, &k, val, have[i]) == 0);
        }
        for (unsigned i = 0; i < KEYS; i++) {
            struct senfs_key k = K(1 + i % 7, i);

            CHECK(senfs_kv_get(fs, &k, buf, sizeof(buf), &len) == 0 && len == have[i]);
            memset(val, (int)(round * 31 + i), sizeof(val));
            CHECK(memcmp(buf, val, have[i]) == 0);
        }
        CHECK(senfs_tx_commit(fs) == 0);
        CHECK(fs_check(fs, "resize", NULL) == 0);
    }
    senfs_unmount(fs);
    CHECK(t_mem_live == 0);
    memdev_free(&m);
}

/* Reference counts: extents are cloned and dropped in every order; the checker recounts each time. */
static void test_shared(void)
{
    struct memdev m;
    struct senfs *fs;
    struct senfs_check_result res;
    struct senfs_key a = X(10), b = X(11), c = X(12), d = X(13), e = X(14);
    uint64_t got, total = 0;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    REQUIRE((fs = mount_dev(&m, 0, 0, NULL)) != NULL);
    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_kv_put_extent(fs, &a, 4, &got) == 0 && got == 4);
    total += got;
    CHECK(senfs_kv_put_extent(fs, &b, 3, &got) == 0 && got == 3);              /* adjacent to a */
    total += got;
    CHECK(senfs_kv_put_extent(fs, &a, 1, &got) == SENFS_ERR_EXIST);
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "extents", &res) == 0 && res.shared_blocks == 0);

    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_kv_clone(fs, &a, &c) == 0);                                    /* a: 2 */
    CHECK(senfs_kv_clone(fs, &b, &d) == 0);                                    /* b: 2, merges with a */
    CHECK(senfs_kv_clone(fs, &a, &c) == SENFS_ERR_EXIST);
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "cloned", &res) == 0 && res.shared_blocks == total);

    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_kv_clone(fs, &b, &e) == 0);                                    /* b: 3, splits the item */
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "three", &res) == 0 && res.shared_blocks == total);

    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_kv_del(fs, &a) == 0);                                          /* a: 1 */
    CHECK(senfs_kv_del(fs, &e) == 0);                                          /* b: 2 */
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "dropped", &res) == 0 && res.shared_blocks == 3);

    REQUIRE(senfs_tx_begin(fs) == 0);
    CHECK(senfs_kv_del(fs, &c) == 0);                                          /* a: released */
    CHECK(senfs_kv_del(fs, &b) == 0);
    CHECK(senfs_kv_del(fs, &d) == 0);                                          /* b: released */
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "released", &res) == 0 && res.shared_blocks == 0 && res.pending_blocks >= total);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* Released blocks stay pending for three commits, and every slot of the ring gets used. */
static void test_generations(void)
{
    struct memdev m;
    struct senfs *fs;
    struct senfs_info info;
    struct senfs_check_result res;
    struct senfs_key k = K(1, 0);
    uint8_t sb[4096];
    int err;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    REQUIRE((fs = mount_dev(&m, 0, 0, NULL)) != NULL);
    for (int i = 0; i < 20; i++) {
        REQUIRE(senfs_tx_begin(fs) == 0);
        CHECK(senfs_kv_put(fs, &k, &i, sizeof(i)) == 0);
        CHECK(senfs_tx_commit(fs) == 0);
        CHECK(fs_check(fs, "gen", &res) == 0);
    }
    senfs_stat(fs, &info);
    CHECK(info.generation == 21 && info.commits == 20 && info.commit_failures == 0);
    CHECK(res.pending_blocks > 0 && info.free_blocks == res.free_blocks + res.pending_blocks);
    /* A commit with nothing to commit writes nothing. */
    uint64_t writes = m.writes;
    for (int i = 0; i < 3; i++) {
        REQUIRE(senfs_tx_begin(fs) == 0);
        CHECK(senfs_tx_commit(fs) == 0);
    }
    senfs_stat(fs, &info);
    CHECK(info.generation == 21 && m.writes == writes);
    senfs_unmount(fs);

    /* All eight slots hold a valid superblock and the newest wins. */
    for (int s = 0; s < 8; s++) {
        memcpy(sb, m.img + senfs_slot_block(BLOCKS / 2, s) * 4096, 4096);
        CHECK(memcmp(sb, SENFS_SB_MAGIC, 8) == 0 && senfs_get64(sb + SB_GENERATION) % 8 == (uint64_t)s);
    }
    REQUIRE((fs = mount_dev(&m, SENFS_MOUNT_RDONLY, 0, NULL)) != NULL);
    senfs_stat(fs, &info);
    CHECK(info.generation == info.newest_seen);
    senfs_unmount(fs);

    /* An explicit older generation is still complete. */
    REQUIRE((fs = mount_dev(&m, SENFS_MOUNT_RDONLY, info.generation - 2, &err)) != NULL);
    CHECK(fs_check(fs, "older", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* Feature words and version: unknown incompat refuses, unknown ro_compat forces read-only. */
static void test_features(void)
{
    struct memdev m, c;
    struct senfs *fs;
    struct senfs_info info;
    uint8_t *sb;
    int err;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);

    memdev_clone(&c, &m);
    sb = c.img + senfs_slot_block(BLOCKS / 2, 1) * 4096;
    senfs_put64(sb + SB_INCOMPAT, 2);                      /* bit 0 is GROWN, known */
    senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, 4096 - SB_CRC_START));
    CHECK(mount_dev(&c, 0, 0, &err) == NULL && err == SENFS_ERR_NOTSUP);
    memdev_free(&c);

    memdev_clone(&c, &m);
    sb = c.img + senfs_slot_block(BLOCKS / 2, 1) * 4096;
    senfs_put32(sb + SB_VERSION, 2);
    senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, 4096 - SB_CRC_START));
    CHECK(mount_dev(&c, 0, 0, &err) == NULL && err == SENFS_ERR_NOTSUP);
    memdev_free(&c);

    memdev_clone(&c, &m);
    sb = c.img + senfs_slot_block(BLOCKS / 2, 1) * 4096;
    senfs_put64(sb + SB_RO_COMPAT, 4);
    senfs_put64(sb + SB_COMPAT, 8);
    senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, 4096 - SB_CRC_START));
    REQUIRE((fs = mount_dev(&c, 0, 0, &err)) != NULL);
    senfs_stat(fs, &info);
    CHECK(info.read_only && senfs_tx_begin(fs) == SENFS_ERR_ROFS);
    senfs_unmount(fs);
    memdev_free(&c);

    /* Too small a device, and a volume smaller than its device. */
    memdev_init(&c, 100);
    CHECK(mkfs_default(&c) == SENFS_ERR_INVAL);
    memdev_free(&c);
    memdev_free(&m);
}

/* Probe, label, and a volume on a sector-addressed partition through the adapter. */
static void test_probe_and_sectors(void)
{
    static const uint32_t shapes[][2] = { { 512, 3 }, { 512, 8 }, { 512, 64 }, { 4096, 1 } };
    struct senfs_mem mem = test_mem();
    struct senfs_probe_info info;
    struct senfs_info st;
    struct memdev m;
    uint8_t buf[9000], back[9000];
    size_t got;

    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(i * 11);
    for (size_t shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]); shape++) {
        struct senfs_mkfs_opts mk = { .uuid = { 9, 8, 7 }, .label = "data volume", .now = 5 };
        struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
        struct secdev sd = { &m, shapes[shape][0], shapes[shape][1], 0, 0, 0, 0 };
        struct senfs_bdev dev = secdev_bdev(&sd);
        struct senfs *fs = NULL;
        uint64_t ino;

        memdev_init(&m, BLOCKS + 16);
        sd.first_sector = 40960 / sd.sector_size;                    /* the partition starts 40 KiB in */
        sd.sectors = (uint64_t)BLOCKS * 4096 / sd.sector_size;
        CHECK(senfs_probe(&dev, &mem, &info) == 0 && info.kind == SENFS_PROBE_BLANK);
        m.img[40960 + 4096 * 3 + 7] = 0x55;                           /* something in a slot block */
        CHECK(senfs_probe(&dev, &mem, &info) == 0 && info.kind == SENFS_PROBE_OTHER);
        REQUIRE(senfs_mkfs(&dev, &mem, &mk) == 0);
        CHECK(senfs_probe(&dev, &mem, &info) == 0 && info.kind == SENFS_PROBE_SENFS && info.generation == 1);
        CHECK(info.total_blocks == BLOCKS && info.uuid[0] == 9 && !strcmp(info.label, "data volume"));
        CHECK(sd.biggest <= sd.max_count);

        REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0 && senfs_tx_begin(fs) == 0);
        senfs_stat(fs, &st);
        CHECK(!strcmp(st.label, "data volume") && st.total_blocks == BLOCKS && st.error == 0);
        CHECK(senfs_create(fs, SENFS_ROOT_INO, "f", 1, &init, NULL, 0, &ino) == 0);
        CHECK(senfs_write(fs, ino, 100, buf, sizeof(buf)) == 0 && senfs_sync(fs) == 0);
        CHECK(fs_check(fs, "sectors", NULL) == 0);
        senfs_unmount(fs);
        REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);
        CHECK(senfs_read(fs, ino, 100, back, sizeof(back), &got) == 0 && got == sizeof(buf) && !memcmp(buf, back, got));
        senfs_unmount(fs);
        CHECK(senfs_probe(&dev, &mem, &info) == 0 && info.kind == SENFS_PROBE_SENFS && info.generation == 2);
        CHECK(sd.biggest <= sd.max_count && sd.calls > 20);
        CHECK(m.img[0] == 0 && m.img[40959] == 0);                    /* nothing outside the partition */

        /* Damage every superblock: still recognisably SenFS, but not mountable. */
        for (int s = 0; s < 8; s++) m.img[40960 + senfs_slot_block(BLOCKS / 2, s) * 4096 + 100] ^= 0xFF;
        CHECK(senfs_probe(&dev, &mem, &info) == 0 && info.kind == SENFS_PROBE_DAMAGED);
        CHECK(senfs_mount(&dev, &mem, NULL, &fs) == SENFS_ERR_CORRUPT);
        memdev_free(&m);
    }
    /* A newer format version is reported as such, not as damage. */
    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    {
        struct senfs_bdev dev = memdev_bdev(&m);
        uint8_t *sb = m.img + senfs_slot_block(BLOCKS / 2, 1) * 4096;

        senfs_put32(sb + SB_VERSION, 2);
        senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, 4096 - SB_CRC_START));
        CHECK(senfs_probe(&dev, &mem, &info) == 0 && info.kind == SENFS_PROBE_UNSUPPORTED);
    }
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

/* The sticky state when the device goes away, and that a bad data block fails only its read. */
static int gone_read(void *ctx, uint64_t block, uint32_t count, void *buf);
static int gone_write(void *ctx, uint64_t block, uint32_t count, const void *buf);
static int gone_flush(void *ctx);
static uint64_t gone_size(void *ctx) { return ((struct memdev *)ctx)->blocks; }
static bool gone;

static int gone_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    if (gone) return SENFS_ERR_NODEV;
    memcpy(buf, ((struct memdev *)ctx)->img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int gone_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    if (gone) return SENFS_ERR_NODEV;
    memcpy(((struct memdev *)ctx)->img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int gone_flush(void *ctx) { (void)ctx; return gone ? SENFS_ERR_NODEV : 0; }

static void test_errors(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 }, a;
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev;
    struct senfs_info st;
    struct memdev m;
    struct senfs *fs = NULL;
    uint64_t good, bad, phys = 0, other;
    uint8_t buf[8192], back[8192];
    size_t got;

    memset(buf, 0x3C, sizeof(buf));
    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    dev = (struct senfs_bdev){ gone_read, gone_write, gone_flush, gone_size, &m, SENFS_MAX_RUN };
    gone = false;
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0 && senfs_tx_begin(fs) == 0);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "good", 4, &init, NULL, 0, &good) == 0);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "bad", 3, &init, NULL, 0, &bad) == 0);
    CHECK(senfs_write(fs, good, 0, buf, sizeof(buf)) == 0 && senfs_write(fs, bad, 0, buf, sizeof(buf)) == 0);
    CHECK(senfs_sync(fs) == 0);

    /* A damaged data block: only reads of that block fail. No rollback, no read-only switch: an
     * uncommitted change made before the bad read is still there afterwards and can be committed. */
    for (uint64_t b = 0; b < BLOCKS && !phys; b++) {
        if (!memcmp(m.img + b * 4096, buf, 4096)) phys = b;          /* the first data block written: of "good" */
    }
    senfs_unmount(fs);
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0 && senfs_tx_begin(fs) == 0);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "pending", 7, &init, NULL, 0, &other) == 0);
    m.img[phys * 4096 + 9] ^= 1;
    CHECK(senfs_read(fs, good, 0, back, 4096, &got) == SENFS_ERR_IO);
    CHECK(senfs_read(fs, good, 4096, back, 4096, &got) == 0 && got == 4096);                /* its other block */
    CHECK(senfs_read(fs, bad, 0, back, sizeof(back), &got) == 0 && got == sizeof(back));    /* another file */
    senfs_stat(fs, &st);
    CHECK(st.error == 0 && !st.read_only && st.tx_open && st.data_errors == 1);
    CHECK(senfs_getattr(fs, other, &a) == 0 && senfs_sync(fs) == 0 && senfs_getattr(fs, other, &a) == 0);
    CHECK(senfs_write(fs, good, 0, buf, 100) == SENFS_ERR_IO);       /* a partial overwrite must read the bad block */
    CHECK(senfs_write(fs, good, 0, buf, 4096) == 0);                 /* a whole-block overwrite replaces it */
    CHECK(senfs_read(fs, good, 0, back, 4096, &got) == 0 && senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "data-error", NULL) == 0);

    /* The device goes away: sticky, changes refused with that error, the volume is done until remounted. */
    CHECK(senfs_write(fs, bad, 0, buf, 4096) == 0);                  /* not committed */
    gone = true;
    CHECK(senfs_sync(fs) == SENFS_ERR_NODEV);
    CHECK(senfs_error(fs) == SENFS_ERR_NODEV);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "x", 1, &init, NULL, 0, &other) == SENFS_ERR_NODEV);
    CHECK(senfs_tx_begin(fs) == SENFS_ERR_NODEV && senfs_sync(fs) == SENFS_ERR_NODEV);
    senfs_stat(fs, &st);
    CHECK(st.read_only && st.error == SENFS_ERR_NODEV && !st.tx_open);
    senfs_unmount(fs);
    gone = false;
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);                /* the last commit is all there */
    CHECK(fs_check(fs, "after-gone", NULL) == 0 && senfs_getattr(fs, good, &a) == 0 && a.size == sizeof(buf));
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

int main(void)
{
    test_crc();
    test_mkfs_mount();
    test_kv_basic();
    test_kv_resize();
    test_shared();
    test_generations();
    test_features();
    test_probe_and_sectors();
    test_errors();
    CHECK(t_mem_live == 0);
    printf("test_unit: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
