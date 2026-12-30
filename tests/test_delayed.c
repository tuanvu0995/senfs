/* SenFS delayed writes: space reserved for data the host still holds, no commit while there is any, and the
 * calls that would need one answering SENFS_ERR_AGAIN having changed nothing.
 *
 * Usage: test_delayed [seed [operations]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

#define BS SENFS_BLOCK_SIZE
#define ROOT SENFS_ROOT_INO

static struct memdev m;
static const struct senfs_attr reg = { .mode = SENFS_S_IFREG | 0644 }, folder = { .mode = SENFS_S_IFDIR | 0755 };
static uint8_t page[64 * BS];

static struct senfs *mount_it(uint64_t dirty_bytes)
{
    struct senfs_bdev dev = memdev_bdev(&m);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .dirty_bytes = dirty_bytes };
    struct senfs *fs = NULL;

    return senfs_mount(&dev, &mem, &o, &fs) ? NULL : fs;
}

static struct senfs *fresh(uint64_t blocks, uint64_t volume, uint64_t dirty_bytes)
{
    struct senfs_bdev dev;
    struct senfs_mem mem = test_mem();
    struct senfs_mkfs_opts mk = { .total_blocks = volume };
    struct senfs *fs;

    memdev_free(&m);
    memdev_init(&m, blocks);
    dev = memdev_bdev(&m);
    REQUIRE(senfs_mkfs(&dev, &mem, &mk) == 0);
    fs = mount_it(dirty_bytes);
    REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
    return fs;
}

static uint64_t make(struct senfs *fs, const char *name)
{
    uint64_t ino = 0;

    CHECK(senfs_create(fs, ROOT, name, strlen(name), &reg, NULL, 0, &ino) == 0);
    return ino;
}

/* Everything the open transaction holds: every item of every tree, and the counters an operation moves. */
static uint64_t state(struct senfs *fs)
{
    uint64_t h = 1469598103934665603ull;
    static uint8_t val[SENFS_MAX_VALUE];

#define ADD(p, n) for (size_t i_ = 0; i_ < (n); i_++) h = (h ^ ((const uint8_t *)(p))[i_]) * 1099511628211ull
    for (int t = 0; t < SENFS_T_COUNT; t++) {
        struct senfs_key from = { 0, 0, 0 }, found;
        uint32_t len;

        while (!senfs_bt_lookup(fs, &fs->w.trees[t], &from, SENFS_GE, &found, val, sizeof(val), &len)) {
            ADD(&found.obj, 8);
            ADD(&found.type, 1);
            ADD(&found.off, 8);
            ADD(val, len);
            from = found;
            if (++from.off == 0 && ++from.type == 0) from.obj++;
        }
    }
    ADD(&fs->tx_alloc, 8);
    ADD(&fs->tx_freed, 8);
    ADD(&fs->w.next_ino, 8);
    ADD(&fs->tx_changed, sizeof(fs->tx_changed));
    ADD(&fs->c.generation, 8);
    return h;
}

/* Every call of one step, on a volume that needs a commit and may not have one. */
static void test_again_changes_nothing(void)
{
    struct senfs *fs = fresh(8192, 4096, 8 * BS);
    struct senfs_attr mode = { .mode = 0600 }, cut = { .size = 10 };
    struct senfs_key key = { 7, SENFS_ITEM_TEST_MIN, 1 }, copy = { 8, SENFS_ITEM_TEST_MIN, 1 };
    uint64_t a, b, dir, gone, before, ino;
    struct senfs_info in;
    char name[24];
    int n = 0;

    a = make(fs, "a");
    b = make(fs, "b");
    gone = make(fs, "gone");
    CHECK(senfs_create(fs, ROOT, "d", 1, &folder, NULL, 0, &dir) == 0);
    CHECK(senfs_write(fs, a, 0, page, 3 * BS) == 0 && senfs_write(fs, gone, 0, page, BS) == 0);
    CHECK(senfs_xattr_set(fs, a, "x", 1, "1", 1) == 0);
    CHECK(senfs_kv_put(fs, &key, "v", 1) == 0);
    CHECK(senfs_unlink(fs, ROOT, "gone", 4, SENFS_KEEP_OPEN) == 0);
    CHECK(senfs_sync(fs) == 0);

    CHECK(senfs_delayed_reserve(fs, 4, 4) == 0);
    do {                                                     /* dirty nodes up to the cap */
        snprintf(name, sizeof(name), "fill%d", n++);
        senfs_stat(fs, &in);
    } while (in.dirty_nodes < 8 && senfs_create(fs, ROOT, name, strlen(name), &reg, NULL, 0, &ino) == 0);
    senfs_stat(fs, &in);
    REQUIRE(in.dirty_nodes >= 8 && in.delayed_blocks == 8);

    before = state(fs);
#define AGAIN(call) do { CHECK((call) == SENFS_ERR_AGAIN); CHECK(state(fs) == before); } while (0)
    AGAIN(senfs_create(fs, ROOT, "new", 3, &reg, NULL, 0, &ino));
    AGAIN(senfs_create(fs, ROOT, "sl", 2, &(struct senfs_attr){ .mode = SENFS_S_IFLNK | 0777 }, "t", 1, &ino));
    AGAIN(senfs_link(fs, a, dir, "l", 1));
    AGAIN(senfs_unlink(fs, ROOT, "b", 1, SENFS_KEEP_OPEN));
    AGAIN(senfs_rmdir(fs, ROOT, "d", 1));
    AGAIN(senfs_rename(fs, ROOT, "a", 1, dir, "a2", 2, SENFS_KEEP_OPEN));
    AGAIN(senfs_setattr(fs, a, SENFS_SET_MODE, &mode));
    AGAIN(senfs_setattr(fs, a, SENFS_SET_SIZE, &cut));
    AGAIN(senfs_write(fs, a, 0, page, BS));
    AGAIN(senfs_write(fs, b, 0, page, 100));
    AGAIN(senfs_clone_range(fs, a, 0, b, 0, BS));
    AGAIN(senfs_clone_file(fs, a, ROOT, "c", 1, &reg, 0, &ino));
    AGAIN(senfs_xattr_set(fs, a, "y", 1, "2", 1));
    AGAIN(senfs_xattr_remove(fs, a, "x", 1));
    AGAIN(senfs_reap(fs, gone));
    AGAIN(senfs_kv_put(fs, &copy, "w", 1));
    AGAIN(senfs_kv_clone(fs, &key, &copy));
    AGAIN(senfs_kv_del(fs, &key));
    AGAIN(senfs_sync(fs));
    AGAIN(senfs_tx_commit(fs));
    AGAIN(senfs_grow(fs, 8192));

    /* What the host then does: hand over, commit, repeat. */
    senfs_delayed_release(fs, 4, 4);
    CHECK(senfs_sync(fs) == 0);
    CHECK(senfs_create(fs, ROOT, "new", 3, &reg, NULL, 0, &ino) == 0);
    CHECK(senfs_reap(fs, gone) == 0);
    CHECK(senfs_grow(fs, 8192) == 0);
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "again", NULL) == 0);
    senfs_unmount(fs);
}

/* Placing data does not commit whatever the dirty cap says, and gives the file the times it is told. */
static void test_placing(void)
{
    struct senfs *fs = fresh(8192, 0, 8 * BS);
    uint64_t a = make(fs, "a"), generation;
    struct senfs_attr at;
    struct senfs_info in;
    char name[24];
    size_t got;
    int n = 0;

    CHECK(senfs_sync(fs) == 0);
    CHECK(senfs_delayed_reserve(fs, 64, 16) == 0);
    senfs_stat(fs, &in);
    generation = in.generation;
    do {
        uint64_t ino;
        snprintf(name, sizeof(name), "fill%d", n++);
        if (senfs_create(fs, ROOT, name, strlen(name), &reg, NULL, 0, &ino)) break;
        senfs_stat(fs, &in);
    } while (in.dirty_nodes < 8);
    senfs_delayed_release(fs, 63, 16);                       /* one block stays held: placing may not commit */
    for (size_t i = 0; i < sizeof(page); i++) page[i] = (uint8_t)(i * 7);
    CHECK(senfs_write_delayed(fs, a, 0, page, 63 * BS, 1111, 2222) == 0);
    senfs_stat(fs, &in);
    CHECK(in.generation == generation);
    CHECK(senfs_getattr(fs, a, &at) == 0 && at.mtime == 1111 && at.ctime == 2222 && at.size == 63 * BS);
    static uint8_t back[63 * BS];
    CHECK(senfs_read(fs, a, 0, back, sizeof(back), &got) == 0 && got == sizeof(back) && !memcmp(back, page, got));
    senfs_delayed_release(fs, 1, 0);
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "placing", NULL) == 0);
    senfs_unmount(fs);
}

/* A small volume: what is granted can always be placed, however full the volume then is. */
static void test_full(uint64_t blocks, uint64_t stride, bool over, bool compete)
{
    static uint64_t offs[4096];
    struct senfs *fs = fresh(blocks, 0, 0);
    uint64_t a = make(fs, "a"), other = make(fs, "other"), granted = 0, i;
    struct senfs_info in;
    int r;

    if (over) {                                              /* a file already there, then overwritten */
        for (i = 0; i < blocks / 4; i++) CHECK(senfs_write(fs, a, i * BS, page, BS) == 0);
    }
    CHECK(senfs_sync(fs) == 0);
    while (granted < 4096 && !(r = senfs_delayed_reserve(fs, 1, stride > 1 ? 3 : 0))) {
        offs[granted] = over ? (granted * 7 % (blocks / 4)) * BS : granted * stride * BS;
        granted++;
    }
    CHECK(granted > 0 && (granted == 4096 || r == SENFS_ERR_NOSPC));
    senfs_stat(fs, &in);
    CHECK(in.delayed_blocks >= granted && in.avail_blocks + in.delayed_blocks <= in.free_blocks);
    if (compete) {                       /* others fill what is left: they may not take what is promised */
        uint64_t off = 0;

        while (!(r = senfs_write(fs, other, off, page, BS))) off += BS;
        CHECK(r == SENFS_ERR_NOSPC || r == SENFS_ERR_AGAIN);
    }
    for (i = 0; i < granted; i++) {
        senfs_delayed_release(fs, 1, stride > 1 ? 3 : 0);
        r = senfs_write_delayed(fs, a, offs[i], page, BS, 1, 1);
        if (r) break;
    }
    CHECK(i == granted);
    if (i != granted) printf("  full: %llu of %llu placed, then %d\n", (unsigned long long)i, (unsigned long long)granted, r);
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "full", NULL) == 0);
    senfs_unmount(fs);
}

/* A host with a write-back cache of its own, small: pages are held back, handed over before every commit, and
 * what a commit holds is what the host had written by then. */
#define FILES 3
#define PAGES 200
static struct { uint8_t data[PAGES * BS]; bool dirty[PAGES]; uint64_t size, ino; } f[FILES];

static void write_out(struct senfs *fs)
{
    for (int i = 0; i < FILES; i++) {
        for (uint64_t p = 0; p < PAGES; p++) {
            uint64_t len;

            if (!f[i].dirty[p]) continue;
            len = f[i].size - p * BS < BS ? f[i].size - p * BS : BS;
            senfs_delayed_release(fs, 1, 3);
            CHECK(senfs_write_delayed(fs, f[i].ino, p * BS, f[i].data + p * BS, len, 5, 5) == 0);
            f[i].dirty[p] = false;
        }
    }
}

static bool holds(struct senfs *fs)
{
    static uint8_t back[PAGES * BS];

    for (int i = 0; i < FILES; i++) {
        struct senfs_attr at;
        size_t got;

        if (senfs_getattr(fs, f[i].ino, &at) || at.size != f[i].size) return false;
        if (senfs_read(fs, f[i].ino, 0, back, sizeof(back), &got) || got != f[i].size || memcmp(back, f[i].data, got)) return false;
    }
    return true;
}

static void test_cache(uint64_t seed, unsigned ops, uint64_t blocks)
{
    struct senfs *fs = fresh(blocks, 0, 8 * BS);
    unsigned again = 0, through = 0, small = 0;
    struct rng rng;
    char name[24];

    rng_seed(&rng, seed);
    memset(f, 0, sizeof(f));
    for (int i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "p%d", i);
        f[i].ino = make(fs, name);
    }
    CHECK(senfs_sync(fs) == 0);
    for (unsigned k = 0; k < ops && !t_failed; k++) {
        unsigned what = (unsigned)rng_below(&rng, 100), i = (unsigned)rng_below(&rng, FILES);

        if (what < 75) {                                     /* a write of part of a page */
            uint64_t p = rng_below(&rng, PAGES), in = rng_below(&rng, BS), len = 1 + rng_below(&rng, BS - in);
            uint64_t end = p * BS + in + len;
            uint8_t v = (uint8_t)rng_next(&rng);
            int r = f[i].dirty[p] ? 0 : senfs_delayed_reserve(fs, 1, 3);

            CHECK(r == 0 || r == SENFS_ERR_NOSPC);
            memset(f[i].data + p * BS + in, v, len);
            if (end > f[i].size) f[i].size = end;
            if (!r) {
                f[i].dirty[p] = true;
            } else {                                         /* written through, after all that is held */
                write_out(fs);
                r = senfs_write(fs, f[i].ino, p * BS + in, f[i].data + p * BS + in, len);
                CHECK(r == 0);
                through++;
            }
        } else if (what < 98) {                              /* another call, repeated if it must be */
            uint64_t ino;
            int r;

            snprintf(name, sizeof(name), "s%llu", (unsigned long long)rng_below(&rng, 400));
            r = senfs_lookup(fs, ROOT, name, strlen(name), &ino)
                    ? senfs_create(fs, ROOT, name, strlen(name), &reg, NULL, 0, &ino)
                    : senfs_unlink(fs, ROOT, name, strlen(name), 0);
            if (r == SENFS_ERR_AGAIN) {
                again++;
                write_out(fs);
                CHECK(senfs_sync(fs) == 0);
                r = senfs_lookup(fs, ROOT, name, strlen(name), &ino)
                        ? senfs_create(fs, ROOT, name, strlen(name), &reg, NULL, 0, &ino)
                        : senfs_unlink(fs, ROOT, name, strlen(name), 0);
            }
            CHECK(r == 0);
            small++;
        } else {                                             /* commit, and see what a power cut would leave */
            write_out(fs);
            CHECK(senfs_sync(fs) == 0);
            if (what > 98) {
                senfs_unmount(fs);
                fs = mount_it(8 * BS);
                REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
                CHECK(holds(fs));
            }
        }
    }
    write_out(fs);
    CHECK(senfs_sync(fs) == 0 && holds(fs) && fs_check(fs, "cache", NULL) == 0);
    printf("  cache on %llu blocks: %u calls repeated after AGAIN, %u writes through, %u other calls\n",
           (unsigned long long)blocks, again, through, small);
    senfs_unmount(fs);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
    unsigned ops = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 3000;

    test_again_changes_nothing();
    test_placing();
    for (uint64_t blocks = 1024; blocks <= 8192; blocks *= 2) {
        for (int compete = 0; compete < 2; compete++) {
            test_full(blocks, 1, false, compete);
            test_full(blocks, 9, false, compete);
            test_full(blocks, 1, true, compete);
        }
    }
    test_cache(seed, ops, 16384);
    test_cache(seed + 1, ops, 1500);
    CHECK(t_mem_live == 0);
    memdev_free(&m);
    printf("test_delayed: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
