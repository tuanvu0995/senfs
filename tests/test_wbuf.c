/* SenFS write buffer: what small appends cost on the device and what the buffer promises. Random operations
 * with a buffer are the other tests' business (they run again with one, see the Makefile); here are the cases
 * they do not reach on purpose.
 *
 * Usage: test_wbuf */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

#define BLOCKS 4096u                         /* 16 MiB image */
#define ROOT SENFS_ROOT_INO
#define WBUF (512u << 10)

/* ---- a device that counts, and fails on order ---- */

static struct {
    struct memdev m;
    uint64_t writes, flushes;
    uint64_t fail_at;                        /* the write call, counted from 1, that fails; 0: none */
} d;

static int d_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    (void)ctx;
    memcpy(buf, d.m.img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int d_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    (void)ctx;
    if (++d.writes == d.fail_at) return -1;
    memcpy(d.m.img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int d_flush(void *ctx) { (void)ctx; d.flushes++; return 0; }
static uint64_t d_size(void *ctx) { (void)ctx; return d.m.blocks; }

/* ---- the volume ---- */

static struct senfs *mount_it(uint64_t wbuf, uint64_t dirty_bytes)
{
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, SENFS_MAX_RUN };
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .wbuf_bytes = wbuf, .dirty_bytes = dirty_bytes };
    struct senfs *fs = NULL;

    return senfs_mount(&dev, &mem, &o, &fs) ? NULL : fs;
}

static struct senfs *fresh(uint64_t wbuf, uint64_t blocks)
{
    struct senfs *fs;

    memdev_free(&d.m);
    memset(&d, 0, sizeof(d));
    memdev_init(&d.m, blocks);
    REQUIRE(mkfs_default(&d.m) == 0);
    fs = mount_it(wbuf, 0);
    REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
    return fs;
}

static uint64_t make(struct senfs *fs, const char *name)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    uint64_t ino = 0;

    CHECK(senfs_create(fs, ROOT, name, strlen(name), &init, NULL, 0, &ino) == 0);
    return ino;
}

/* The content of file `id` at byte `off`. */
static uint8_t byte_at(unsigned id, uint64_t off) { return (uint8_t)(id * 31 + off / 4096 * 7 + off); }

static int append(struct senfs *fs, uint64_t ino, unsigned id, uint64_t off, size_t len)
{
    static uint8_t buf[1 << 17];

    for (size_t i = 0; i < len; i++) buf[i] = byte_at(id, off + i);
    return senfs_write(fs, ino, off, buf, len);
}

/* Is the file `len` bytes of its own content? */
static bool holds(struct senfs *fs, uint64_t ino, unsigned id, uint64_t len)
{
    static uint8_t buf[8192];
    struct senfs_attr a;
    size_t got;

    if (senfs_getattr(fs, ino, &a) || a.size != len) return false;
    for (uint64_t off = 0; off < len; off += got) {
        if (senfs_read(fs, ino, off, buf, sizeof(buf), &got) || !got) return false;
        for (size_t i = 0; i < got; i++) {
            if (buf[i] != byte_at(id, off + i)) return false;
        }
    }
    return true;
}

static uint64_t pieces(struct senfs *fs, uint64_t ino)
{
    uint64_t b = 0, n = 0, end = UINT64_MAX;

    for (;;) {
        uint64_t phys, run;

        if (senfs_map_lookup(fs, ino, b, &phys, &run) || !phys) return n;
        if (phys != end) n++;
        end = phys + run;
        b += run;
    }
}

/* Extent items of the file. */
static uint64_t items(struct senfs *fs, uint64_t ino)
{
    uint64_t b = 0, n = 0;

    for (;;) {
        uint64_t phys, run;

        if (senfs_map_lookup(fs, ino, b, &phys, &run) || (!phys && run == UINT64_MAX)) return n;
        n += phys != 0;
        b += run;
    }
}

static void done(struct senfs *fs)
{
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "wbuf", NULL) == 0);
    senfs_unmount(fs);
    CHECK(t_mem_live == 0);
}

/* Small appends become few large writes, and fsync puts them on the device. */
static void joined(void)
{
    struct senfs *fs = fresh(WBUF, BLOCKS);
    uint64_t ino = make(fs, "a"), writes, len = 1u << 20;
    struct senfs_info in;

    senfs_stat(fs, &in);
    CHECK(in.wbuf_bytes == WBUF);
    CHECK(senfs_sync(fs) == 0);
    writes = d.writes;
    for (uint64_t off = 0; off < len; off += 1024) CHECK(append(fs, ino, 1, off, 1024) == 0);
    CHECK(d.writes - writes < 24);                           /* 1024 appends, 256 blocks */
    CHECK(holds(fs, ino, 1, len));
    CHECK(senfs_sync(fs) == 0);
    CHECK(d.writes - writes < 48);
    CHECK(pieces(fs, ino) < 8);
    /* What fsync returned for is there after the power goes. */
    senfs_unmount(fs);
    fs = mount_it(0, 0);
    REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
    CHECK(holds(fs, ino, 1, len));
    done(fs);
}

/* Appends in turns, to two files and to more files than there are slots. */
static void in_turns(unsigned files)
{
    struct senfs *fs = fresh(WBUF, BLOCKS);
    uint64_t ino[9];
    char name[8];

    for (unsigned i = 0; i < files; i++) {
        snprintf(name, sizeof(name), "f%u", i);
        ino[i] = make(fs, name);
    }
    for (uint64_t off = 0; off < 200u * 700; off += 700) {
        for (unsigned i = 0; i < files; i++) CHECK(append(fs, ino[i], i, off, 700) == 0);
    }
    for (unsigned i = 0; i < files; i++) {
        CHECK(holds(fs, ino[i], i, 200u * 700));
        if (files <= SENFS_WB_SLOTS) CHECK(pieces(fs, ino[i]) < 16);
    }
    done(fs);
}

/* Data still in a slot, and then everything that can be done to its file. */
static void with_a_slot_open(void)
{
    struct senfs *fs = fresh(WBUF, BLOCKS);
    uint64_t a = make(fs, "a"), b = make(fs, "b"), c = make(fs, "c"), copy;
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 }, cut = { .size = 5000 };
    static uint8_t patch[10];
    uint8_t back[10];
    size_t got;

    /* A clone takes what is buffered, and later writes to either file leave the other alone. */
    CHECK(append(fs, a, 1, 0, 10000) == 0);
    CHECK(senfs_clone_file(fs, a, ROOT, "copy", 4, &init, 0, &copy) == 0);
    CHECK(append(fs, a, 1, 10000, 3000) == 0);
    CHECK(holds(fs, copy, 1, 10000) && holds(fs, a, 1, 13000));
    memset(patch, 0xEE, sizeof(patch));
    CHECK(senfs_write(fs, a, 100, patch, sizeof(patch)) == 0);
    CHECK(holds(fs, copy, 1, 10000));
    CHECK(senfs_read(fs, a, 100, back, sizeof(back), &got) == 0 && got == 10 && !memcmp(back, patch, 10));

    /* Truncate, then append again. */
    CHECK(append(fs, b, 2, 0, 9000) == 0);
    CHECK(senfs_setattr(fs, b, SENFS_SET_SIZE, &cut) == 0);
    CHECK(holds(fs, b, 2, 5000));
    CHECK(append(fs, b, 2, 5000, 500) == 0);
    CHECK(holds(fs, b, 2, 5500));

    /* A write beyond the end leaves a hole, also beyond the room of the slot. */
    CHECK(append(fs, c, 3, 0, 100) == 0);
    CHECK(append(fs, c, 3, 4096 * 3, 100) == 0);
    CHECK(senfs_read(fs, c, 4096, back, sizeof(back), &got) == 0 && got == 10 && back[0] == 0 && back[9] == 0);
    CHECK(append(fs, c, 3, 4096, 8192) == 0);
    CHECK(append(fs, c, 3, 100, 3996) == 0);
    CHECK(append(fs, c, 3, 4096 * 3, 100) == 0);
    CHECK(holds(fs, c, 3, 4096 * 3 + 100));

    /* A file removed with data in a slot. */
    CHECK(append(fs, make(fs, "tmp"), 4, 0, 2000) == 0);
    CHECK(senfs_unlink(fs, ROOT, "tmp", 3, 0) == 0);
    done(fs);
}

/* A file written piece after piece to blocks that follow each other has one extent item, however long, and
 * everything that cuts, shares or releases part of a long extent works in steps. */
static void long_extents(uint64_t wbuf, size_t piece)
{
    struct senfs *fs = fresh(wbuf, BLOCKS);
    uint64_t a = make(fs, "a"), copy, len = 3u << 20, bytes;
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 }, cut = { .size = (1u << 20) + 5000 }, at;
    static uint8_t patch[3 * 4096];
    uint8_t back[16];
    size_t got;

    CHECK(senfs_sync(fs) == 0);
    for (uint64_t off = 0; off < len; off += piece) CHECK(append(fs, a, 1, off, piece) == 0);
    CHECK(holds(fs, a, 1, len));
    printf("  long extents, buffer %llu, pieces of %zu: %llu extent items, %llu runs\n", (unsigned long long)wbuf,
           piece, (unsigned long long)items(fs, a), (unsigned long long)pieces(fs, a));
    CHECK(items(fs, a) == pieces(fs, a));
    CHECK(items(fs, a) == 1);                    /* tree nodes are taken from the other end of the free range */
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "long", NULL) == 0);

    /* More appended after a commit, with a slot open and joined to the long extent; then a write into the
     * old part of that extent, and one that the slot holds. */
    for (uint64_t off = len; off < len + 40000; off += 1000) CHECK(append(fs, a, 1, off, 1000) == 0);
    memset(patch, 0xEE, sizeof(patch));
    CHECK(senfs_write(fs, a, 70000, patch, 10) == 0);
    CHECK(senfs_write(fs, a, len + 100, patch, 10) == 0);
    CHECK(append(fs, a, 1, len + 40000, 1000) == 0);
    CHECK(senfs_read(fs, a, 70000, back, 16, &got) == 0 && got == 16 && back[0] == 0xEE && back[9] == 0xEE &&
          back[10] == byte_at(1, 70010));
    CHECK(senfs_read(fs, a, len + 100, back, 16, &got) == 0 && got == 16 && back[9] == 0xEE &&
          back[10] == byte_at(1, len + 110));
    CHECK(append(fs, a, 1, 70000, 10) == 0 && append(fs, a, 1, len + 100, 10) == 0);
    CHECK(holds(fs, a, 1, len + 41000));
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "long patched", NULL) == 0);

    /* A clone shares the long extents; a write of several blocks into the copy cuts one of them. */
    CHECK(senfs_clone_file(fs, a, ROOT, "copy", 4, &init, 0, &copy) == 0);
    CHECK(items(fs, copy) == items(fs, a));
    CHECK(senfs_write(fs, copy, 2u << 20, patch, sizeof(patch)) == 0);
    CHECK(holds(fs, a, 1, len + 41000));
    CHECK(senfs_read(fs, copy, (2u << 20) + 4096, back, 16, &got) == 0 && got == 16 && back[15] == 0xEE);
    CHECK(senfs_exclusive_bytes(fs, copy, &bytes) == 0 && bytes == sizeof(patch));
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "long cloned", NULL) == 0);

    /* Cut inside a long extent, the original gone, the copy alone with what was shared. */
    CHECK(senfs_setattr(fs, a, SENFS_SET_SIZE, &cut) == 0);
    CHECK(holds(fs, a, 1, cut.size));
    CHECK(senfs_getattr(fs, a, &at) == 0 && at.blocks == (cut.size + 4095) / 4096);
    CHECK(append(fs, a, 1, cut.size, 9000) == 0 && holds(fs, a, 1, cut.size + 9000));
    CHECK(senfs_unlink(fs, ROOT, "a", 1, 0) == 0);
    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "long cut", NULL) == 0);
    CHECK(senfs_exclusive_bytes(fs, copy, &bytes) == 0 && bytes == (len + 41000 + 4095) / 4096 * 4096);
    CHECK(senfs_unlink(fs, ROOT, "copy", 4, 0) == 0);
    done(fs);
}

/* Abort and a failed operation: the one drops the buffered writes, the other keeps them. */
/* Small writes into blocks that are on the device: a block written again and again is held in memory and
 * reaches the device once, the last content wins, and a rollback gives the committed content back. */
static void overwrites(void)
{
    struct senfs *fs = fresh(WBUF, BLOCKS);
    uint64_t ino = make(fs, "a"), len = 64 * 4096, writes;
    static uint8_t rec[300], back[300];
    size_t got;

    for (uint64_t off = 0; off < len; off += 65536) CHECK(append(fs, ino, 1, off, 65536) == 0);
    CHECK(senfs_sync(fs) == 0);
    writes = d.writes;
    for (unsigned i = 0; i < 500; i++) {                     /* one record, across a block border too */
        memset(rec, (int)i, sizeof(rec));
        CHECK(senfs_write(fs, ino, 2 * 4096 - 100, rec, sizeof(rec)) == 0);
    }
    CHECK(d.writes - writes < 8);
    CHECK(senfs_read(fs, ino, 2 * 4096 - 100, back, sizeof(back), &got) == 0 && got == sizeof(back));
    CHECK(memcmp(rec, back, sizeof(rec)) == 0);
    CHECK(senfs_tx_abort(fs) == 0 && senfs_tx_begin(fs) == 0);
    CHECK(holds(fs, ino, 1, len));

    /* More blocks in turns than there are slots, then the file is cut inside one of them and grows again. */
    for (unsigned i = 0; i < 400; i++) {
        memset(rec, (int)(i + 7), 100);
        CHECK(senfs_write(fs, ino, (uint64_t)(i % 6) * 8192 + 50, rec, 100) == 0);
    }
    for (unsigned b = 0; b < 6; b++) {
        CHECK(senfs_read(fs, ino, (uint64_t)b * 8192 + 50, back, 100, &got) == 0 && got == 100);
        memset(rec, (int)(394 + (b + 2) % 6 + 7), 100);        /* the last of the 400 that went to this block */
        CHECK(memcmp(rec, back, 100) == 0);
    }
    CHECK(senfs_write(fs, ino, 5 * 8192 + 50, rec, 100) == 0);
    CHECK(senfs_truncate(fs, ino, 5 * 8192 + 60) == 0);
    CHECK(senfs_write(fs, ino, 5 * 8192 + 10, rec, 20) == 0);
    CHECK(senfs_truncate(fs, ino, 8192) == 0);
    CHECK(append(fs, ino, 1, 50, 100) == 0);                 /* the pattern again where the records were */
    CHECK(append(fs, ino, 1, 8192, 3 * 4096) == 0);
    CHECK(senfs_sync(fs) == 0);
    senfs_unmount(fs);
    fs = mount_it(0, 0);
    REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
    CHECK(holds(fs, ino, 1, 8192 + 3 * 4096));

    /* A file with a held block is removed. */
    senfs_unmount(fs);
    fs = mount_it(WBUF, 0);
    REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
    CHECK(senfs_write(fs, ino, 100, rec, 100) == 0);
    CHECK(senfs_unlink(fs, ROOT, "a", 1, 0) == 0);
    done(fs);
}

static void rollbacks(void)
{
    struct senfs *fs = fresh(WBUF, BLOCKS);
    uint64_t a = make(fs, "a");

    CHECK(append(fs, a, 1, 0, 3000) == 0);
    CHECK(senfs_sync(fs) == 0);
    CHECK(append(fs, a, 1, 3000, 3000) == 0);
    CHECK(senfs_tx_abort(fs) == 0 && senfs_tx_begin(fs) == 0);
    CHECK(holds(fs, a, 1, 3000));

    CHECK(append(fs, a, 1, 3000, 3000) == 0);
    CHECK(senfs_unlink(fs, ROOT, "none", 4, 0) == SENFS_ERR_NOENT);
    CHECK(holds(fs, a, 1, 6000));
    done(fs);
}

/* Every device write of a run of small appends fails once: whoever writes or syncs afterwards hears of it,
 * and the device keeps a committed state. */
static void io_errors(void)
{
    uint64_t clean = 0;                      /* device writes of the run without a failure */

    for (uint64_t n = 0; !n || n <= clean; n++) {
        struct senfs *fs = fresh(WBUF, BLOCKS);
        uint64_t a = make(fs, "a"), off = 0, safe = 0;
        struct senfs_attr at;
        unsigned refused = 0;
        int r = senfs_sync(fs);

        d.writes = 0;
        d.fail_at = n;
        for (int i = 0; !r && i < 400; i++) {
            r = append(fs, a, 1, off, 1500);
            /* A write that went to the device itself and failed there is only refused. */
            if (r && !senfs_error(fs)) {
                CHECK(r == SENFS_ERR_IO);
                refused++;
                r = append(fs, a, 1, off, 1500);
            }
            if (!r) off += 1500;
            if (!r && i % 90 == 89) {
                r = senfs_sync(fs);
                if (!r) safe = off;
            }
        }
        if (!r) r = senfs_sync(fs);
        if (!n) {
            CHECK(r == 0 && !refused);
            clean = d.writes;
        } else if (!refused) {
            /* The failed write was one of a flush or of a commit: the volume says so from then on. */
            CHECK(r == SENFS_ERR_IO && senfs_error(fs) == SENFS_ERR_IO);
            CHECK(append(fs, a, 1, off, 10) == SENFS_ERR_IO && senfs_sync(fs) == SENFS_ERR_IO);
            senfs_unmount(fs);
            d.fail_at = 0;
            fs = mount_it(WBUF, 0);
            REQUIRE(fs != NULL && senfs_tx_begin(fs) == 0);
            /* At least what the last successful sync had. */
            CHECK(senfs_getattr(fs, a, &at) == 0 && at.size >= safe && holds(fs, a, 1, at.size));
        } else {
            CHECK(r == 0 && holds(fs, a, 1, off));
        }
        d.fail_at = 0;
        done(fs);
    }
}

/* Filled to the last block: "no space" is what a write says, and no commit fails after it. */
static void full(uint64_t wbuf, size_t piece)
{
    struct senfs *fs = fresh(wbuf, 1024);
    uint64_t a = make(fs, "a"), b = make(fs, "b"), off = 0;
    struct senfs_attr at;
    int r = 0;

    while (!r) {
        r = append(fs, a, 1, off, piece);
        if (!r) r = append(fs, b, 2, off, piece);
        if (!r) off += piece;
    }
    CHECK(r == SENFS_ERR_NOSPC && !senfs_error(fs));
    printf("  full, buffer %llu: %llu bytes in each of two files\n", (unsigned long long)wbuf, (unsigned long long)off);
    CHECK(senfs_sync(fs) == 0);
    CHECK(senfs_getattr(fs, a, &at) == 0 && at.size >= off && holds(fs, a, 1, at.size));
    CHECK(senfs_getattr(fs, b, &at) == 0 && at.size >= off && holds(fs, b, 2, at.size));
    CHECK(off > 192 * 4096);
    done(fs);
}

/* Without the memory for it the volume is mounted without the buffer. */
static long allocations, refuse_from;
static bool refuse(void) { return refuse_from && ++allocations >= refuse_from; }

static void no_memory(void)
{
    struct senfs *fs = fresh(0, BLOCKS);

    senfs_unmount(fs);
    t_mem_fail = refuse;
    for (long n = 1;; n++) {
        struct senfs_info in;

        allocations = 0;
        refuse_from = n;
        fs = mount_it(WBUF, 0);
        refuse_from = 0;
        if (!fs) {
            CHECK(t_mem_live == 0);
            continue;
        }
        senfs_stat(fs, &in);
        CHECK(in.wbuf_bytes == WBUF || in.wbuf_bytes == 0);
        CHECK(senfs_tx_begin(fs) == 0);
        uint64_t a = make(fs, "a");
        CHECK(append(fs, a, 1, 0, 100) == 0 && holds(fs, a, 1, 100));
        CHECK(senfs_unlink(fs, ROOT, "a", 1, 0) == 0);
        done(fs);
        if (in.wbuf_bytes) break;
    }
    t_mem_fail = NULL;
}

int main(void)
{
    joined();
    in_turns(2);
    in_turns(9);
    with_a_slot_open();
    long_extents(WBUF, 1024);
    long_extents(WBUF, 65536);
    long_extents(0, 65536);
    long_extents(0, 4096);
    overwrites();
    rollbacks();
    io_errors();
    full(WBUF, 1024);
    full(WBUF, 30000);
    full(8192, 1024);
    full(0, 1024);
    no_memory();
    memdev_free(&d.m);
    printf("test_wbuf: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
