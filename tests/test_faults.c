/* SenFS targeted fault tests: one situation at a time, with a fault at every possible point of it, where the
 * random runs of test_ioerr meet it too rarely. Each test says what must hold afterwards.
 *
 * Usage: test_faults [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"
#include "senfs_internal.h"

#define BLOCKS 1024u                         /* 4 MiB image */
#define ROOT SENFS_ROOT_INO

/* ---- a device and an allocator that fail on order ---- */

enum { NEVER, ONCE, FROM_THERE_ON };

static struct {
    struct memdev *m;
    int mode, result;                        /* when to fail, and with what */
    uint64_t at, calls;                      /* fail the call with this number (1-based); calls so far */
    bool memory;                             /* fail allocations instead of device calls */
    uint64_t failed, writes, failed_read;     /* failed_read: the last block a read failed on */
} f;

static bool fails(bool memory)
{
    if (f.mode == NEVER || memory != f.memory) return false;
    f.calls++;
    if (f.calls != f.at && !(f.mode == FROM_THERE_ON && f.calls > f.at)) return false;
    f.failed++;
    return true;
}

static int d_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    (void)ctx;
    if (fails(false)) {
        f.failed_read = block;
        return f.result;
    }
    memcpy(buf, f.m->img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int d_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    (void)ctx;
    if (fails(false)) return f.result;
    f.writes++;
    memcpy(f.m->img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int d_flush(void *ctx) { (void)ctx; return fails(false) ? f.result : 0; }
static uint64_t d_size(void *ctx) { (void)ctx; return f.m->blocks; }
static bool no_memory(void) { return fails(true); }

static void arm(int mode, uint64_t at, bool memory, int result)
{
    f.mode = mode;
    f.at = at;
    f.memory = memory;
    f.result = result;
    f.calls = f.failed = 0;
}

static void disarm(void) { f.mode = NEVER; }

static int try_mount(uint32_t flags, uint64_t max_gen, struct senfs **fs)
{
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, SENFS_MAX_RUN };
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .flags = flags, .cache_bytes = 1, .max_generation = max_gen };

    test_cache_opts(&o);
    *fs = NULL;
    return senfs_mount(&dev, &mem, &o, fs);
}

static struct senfs *mount_rw(void)
{
    struct senfs *fs;

    REQUIRE(try_mount(0, 0, &fs) == 0 && senfs_tx_begin(fs) == 0);
    return fs;
}

/* ---- a truncate that does not finish ---- */

#define FILE_BLOCKS 60u
#define SHORT 5000u                          /* what the file is cut to: into its second block */

static uint8_t want[(FILE_BLOCKS + 8) * 4096], got[(FILE_BLOCKS + 8) * 4096], junk[4096];

/* A volume with "victim" (a file of many extents, all bytes 'x') and "other" (full of 'o'). */
static void make_victim(struct memdev *m, uint64_t *victim, uint64_t *other)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs *fs;

    memdev_init(m, BLOCKS);
    REQUIRE(mkfs_default(m) == 0);
    f.m = m;
    disarm();
    fs = mount_rw();
    REQUIRE(senfs_create(fs, ROOT, "victim", 6, &init, NULL, 0, victim) == 0);
    REQUIRE(senfs_create(fs, ROOT, "other", 5, &init, NULL, 0, other) == 0);
    memset(junk, 'x', sizeof(junk));
    for (uint32_t i = 0; i < FILE_BLOCKS; i++) {
        REQUIRE(senfs_write(fs, *victim, (uint64_t)(i * 7 % FILE_BLOCKS) * 4096, junk, 4096) == 0);
    }
    memset(junk, 'o', sizeof(junk));
    for (uint32_t i = 0; i < 8; i++) REQUIRE(senfs_write(fs, *other, i * 4096, junk, 4096) == 0);
    REQUIRE(senfs_tx_commit(fs) == 0);
    senfs_unmount(fs);
}

/* Every way to make a file reach further. Returns the new size; fills in what the grown part must hold. */
enum { GROW_TRUNCATE, GROW_WRITE_FAR, GROW_WRITE_INSIDE, GROW_CLONE, GROW_WAYS };

static uint64_t grow(struct senfs *fs, int way, uint64_t victim, uint64_t other, uint64_t size)
{
    struct senfs_attr a = { .size = (FILE_BLOCKS + 2) * 4096 };
    uint64_t next = (size + 4095) / 4096;    /* the first whole block beyond the end */

    memset(want + size, 0, sizeof(want) - size);
    switch (way) {
    case GROW_TRUNCATE:
        CHECK(senfs_setattr(fs, victim, SENFS_SET_SIZE, &a) == 0);
        return a.size;
    case GROW_WRITE_FAR:                     /* leaves a gap that must read as zeros */
        CHECK(senfs_write(fs, victim, (FILE_BLOCKS + 1) * 4096, "end", 3) == 0);
        memcpy(want + (FILE_BLOCKS + 1) * 4096, "end", 3);
        return (FILE_BLOCKS + 1) * 4096 + 3;
    case GROW_WRITE_INSIDE:                  /* part of a block that held data before */
        CHECK(senfs_write(fs, victim, (next + 3) * 4096 + 100, "mid", 3) == 0);
        memcpy(want + (next + 3) * 4096 + 100, "mid", 3);
        return (next + 3) * 4096 + 103;
    default:                                 /* a gap, then shared blocks */
        CHECK(senfs_clone_range(fs, other, 0, victim, (next + 2) * 4096, 4 * 4096) == 0);
        memset(want + (next + 2) * 4096, 'o', 4 * 4096);
        return (next + 6) * 4096;
    }
}

static void holds(struct senfs *fs, uint64_t ino, uint64_t size, const char *when)
{
    struct senfs_attr a;
    size_t n = 0;
    bool same;

    CHECK(senfs_getattr(fs, ino, &a) == 0 && a.size == size);
    CHECK(senfs_read(fs, ino, 0, got, sizeof(got), &n) == 0 && n == size);
    same = memcmp(got, want, size) == 0;
    if (!same) {
        uint64_t at = 0;

        while (got[at] == want[at]) at++;
        printf("  %s: byte %llu is %02x, must be %02x\n", when, (unsigned long long)at, got[at], want[at]);
    }
    CHECK(same);
}

static uint64_t t_cut, t_leftover;

/* Cut the file with a fault from call `at` on. False when the fault came too late to matter. */
static bool cut(struct senfs *fs, uint64_t victim, uint64_t at, bool memory, uint64_t *size, bool *leftover)
{
    struct senfs_attr a = { .size = SHORT };
    int r;

    arm(FROM_THERE_ON, at, memory, -1);
    r = senfs_setattr(fs, victim, SENFS_SET_SIZE, &a);
    disarm();
    CHECK((r == 0) == (f.failed == 0));
    REQUIRE(senfs_error(fs) == 0 && senfs_getattr(fs, victim, &a) == 0);
    CHECK(a.size == SHORT || (r && a.size == FILE_BLOCKS * 4096));       /* all of the new size or none of it */
    memset(want, 'x', FILE_BLOCKS * 4096);
    *size = a.size;
    *leftover = a.size == SHORT && a.blocks > 2;
    t_cut++;
    if (*leftover) t_leftover++;
    return r != 0;
}

/* After a truncate that failed at any point, and after one that a crash cut off (with and without the
 * recovery a driver should run), whatever makes the file longer finds zeros behind the end, not the old data. */
static void test_truncate(void)
{
    struct memdev base, m, crashed;
    uint64_t victim, other, size;
    struct senfs *fs;
    bool leftover, more;

    make_victim(&base, &victim, &other);
    for (int memory = 0; memory < 2; memory++) {
        for (int way = 0; way < GROW_WAYS; way++) {
            for (uint64_t at = 1; at < 400 && !t_failed; at++) {
                memdev_clone(&m, &base);
                f.m = &m;
                fs = mount_rw();
                /* An unlinked file that is still open has another kind of orphan item: same rule. */
                if (at % 3 == 0) CHECK(senfs_unlink(fs, ROOT, "victim", 6, SENFS_KEEP_OPEN) == 0);
                more = cut(fs, victim, at, memory, &size, &leftover);
                holds(fs, victim, size, "after the cut");
                if (size == SHORT) size = grow(fs, way, victim, other, size);
                holds(fs, victim, size, "grown after a failed truncate");
                CHECK(senfs_sync(fs) == 0 && fs_check(fs, "truncate", NULL) == 0);
                holds(fs, victim, size, "committed");
                senfs_unmount(fs);

                if (leftover && at % 3 && at % 4 < 2) {
                    /* The same cut, committed as it is, then a crash. */
                    memdev_free(&m);
                    memdev_clone(&m, &base);
                    fs = mount_rw();
                    cut(fs, victim, at, memory, &size, &leftover);
                    CHECK(senfs_sync(fs) == 0);
                    memdev_clone(&crashed, &m);
                    senfs_unmount(fs);
                    f.m = &crashed;
                    fs = mount_rw();
                    if (at % 2) CHECK(senfs_recover(fs) == 0);
                    size = grow(fs, way, victim, other, SHORT);
                    holds(fs, victim, size, "grown after a crash");
                    CHECK(senfs_recover(fs) == 0);
                    holds(fs, victim, size, "recovered after it grew");
                    CHECK(senfs_sync(fs) == 0 && fs_check(fs, "truncate-crash", NULL) == 0);
                    senfs_unmount(fs);
                    memdev_free(&crashed);
                }
                memdev_free(&m);
                if (!more) break;
            }
        }
    }
    CHECK(t_leftover > 20);                  /* the situation did come up */
    memdev_free(&base);
    printf("test_faults: %llu truncates cut off, %llu left old data beyond the end of the file\n",
           (unsigned long long)t_cut, (unsigned long long)t_leftover);
}

/* ---- mounting a device with errors ---- */

/* A volume of several generations with one small file per generation. Returns the newest generation. */
static uint64_t make_history(struct memdev *m)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_info info;
    struct senfs *fs;
    char name[8];

    memdev_init(m, BLOCKS);
    REQUIRE(mkfs_default(m) == 0);
    f.m = m;
    disarm();
    fs = mount_rw();
    for (int i = 0; i < 12; i++) {
        snprintf(name, sizeof(name), "g%d", i);
        REQUIRE(senfs_create(fs, ROOT, name, strlen(name), &init, NULL, 0, NULL) == 0 && senfs_sync(fs) == 0);
    }
    senfs_stat(fs, &info);
    senfs_unmount(fs);
    return info.generation;
}

static bool same_image(const struct memdev *a, const struct memdev *b)
{
    return memcmp(a->img, b->img, (size_t)a->blocks * 4096) == 0;
}

static uint8_t *slot(struct memdev *m, uint64_t generation)
{
    return m->img + senfs_slot_block(m->blocks / 2, (int)(generation % 8)) * 4096;
}

static uint64_t mounted_generation(struct senfs *fs)
{
    struct senfs_info info;

    senfs_stat(fs, &info);
    return info.generation;
}

/* A read error, passing or lasting, at any point of a mount: the mount says so or succeeds with the newest state,
 * and it never writes anything. A device that is gone is reported as gone. */
static void test_mount_errors(void)
{
    struct senfs_probe_info probe;
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, SENFS_MAX_RUN };
    struct memdev base, m;
    struct senfs *fs;
    uint64_t newest = make_history(&base), mounts = 0;
    bool more;
    int r;

    for (int mode = ONCE; mode <= FROM_THERE_ON; mode++) {
        for (int gone = 0; gone < 2; gone++) {
            for (uint64_t at = more = 1; more && at < 200; at++) {
                memdev_clone(&m, &base);
                f.m = &m;
                arm(mode, at, false, gone ? SENFS_ERR_NODEV : -1);
                r = try_mount(0, 0, &fs);
                disarm();
                more = f.failed > 0;
                CHECK(r == (!more ? 0 : gone ? SENFS_ERR_NODEV : SENFS_ERR_IO));
                if (!r) {
                    CHECK(mounted_generation(fs) == newest);
                    senfs_unmount(fs);
                }
                CHECK(same_image(&m, &base));
                mounts++;

                /* Read-only it may fall back, or fail with the right error; never "damaged". */
                arm(mode, at, false, gone ? SENFS_ERR_NODEV : -1);
                r = try_mount(SENFS_MOUNT_RDONLY, 0, &fs);
                disarm();
                CHECK(gone && f.failed ? r == SENFS_ERR_NODEV : r == 0 || r == SENFS_ERR_IO);
                if (!r) senfs_unmount(fs);

                /* Nothing that cannot be read is ever called blank, or something else. */
                arm(mode, at, false, gone ? SENFS_ERR_NODEV : -1);
                r = senfs_probe(&dev, &mem, &probe);
                disarm();
                if (f.failed) CHECK(r == (gone ? SENFS_ERR_NODEV : SENFS_ERR_IO));
                else CHECK(r == 0 && probe.kind == SENFS_PROBE_SENFS);
                memdev_free(&m);
            }
        }
    }
    /* A device that reports no size at all: nothing was read, so nothing is known. */
    m = base;
    m.blocks = 0;
    f.m = &m;
    CHECK(senfs_probe(&dev, &mem, &probe) == SENFS_ERR_IO);
    CHECK(try_mount(0, 0, &fs) == SENFS_ERR_IO);

    /* Asked for an older state, a mount wipes the newer ones and nothing else. If the one read error hits the
     * slot of the state asked for, the mount fails and writes nothing. */
    for (uint64_t at = 1; at <= 8; at++) {
        memdev_clone(&m, &base);
        f.m = &m;
        arm(ONCE, at, false, -1);
        r = try_mount(0, newest - 2, &fs);
        disarm();
        if (!r) {
            CHECK(mounted_generation(fs) == newest - 2);
            senfs_unmount(fs);
            for (uint64_t g = newest - 7; g <= newest - 2; g++) {
                CHECK(memcmp(slot(&m, g), slot(&base, g), 4096) == 0);
            }
            for (uint64_t g = newest - 1; g <= newest; g++) CHECK(memcmp(slot(&m, g), "\0\0\0\0\0\0\0", 8) == 0);
        } else {
            CHECK(r == SENFS_ERR_IO && same_image(&m, &base));
        }
        memdev_free(&m);
    }

    /* The newest superblock is of a newer kind: older ones beside it are not an invitation to go back. */
    memdev_clone(&m, &base);
    f.m = &m;
    senfs_put64(slot(&m, newest) + SB_INCOMPAT, 2);            /* an unknown bit */
    senfs_put32(slot(&m, newest) + SB_CRC,
                senfs_crc32c(0, slot(&m, newest) + SB_CRC_START, SENFS_BLOCK_SIZE - SB_CRC_START));
    CHECK(try_mount(0, 0, &fs) == SENFS_ERR_NOTSUP);
    CHECK(try_mount(SENFS_MOUNT_RDONLY, 0, &fs) == SENFS_ERR_NOTSUP);
    CHECK(senfs_probe(&dev, &mem, &probe) == 0 && probe.kind == SENFS_PROBE_UNSUPPORTED);
    memdev_free(&m);
    printf("test_faults: %llu mounts with a read error or a vanished device, none changed the volume\n",
           (unsigned long long)mounts);
    memdev_free(&base);
}

/* Repair with one passing error at any device call: it must not take an older state for the newest and give the
 * newest up. Afterwards the newest state is still there, or the repair of it is. */
static void test_repair_errors(void)
{
    struct senfs_repair_opts o = { .write = true };
    struct senfs_repair_result res;
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, SENFS_MAX_RUN };
    struct memdev base, m;
    struct senfs_attr a;
    struct senfs *fs;
    uint64_t newest = make_history(&base), ino, runs = 0;
    uint8_t *sb;
    int before = t_failed;

    /* Something for repair to do: wrong counters in the newest superblock. */
    sb = slot(&base, newest);
    senfs_put64(sb + SB_FREE_BLOCKS, senfs_get64(sb + SB_FREE_BLOCKS) - 3);
    senfs_put64(sb + SB_READY_BLOCKS, senfs_get64(sb + SB_READY_BLOCKS) - 3);
    senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, SENFS_BLOCK_SIZE - SB_CRC_START));
    for (uint64_t at = 1; at < 1000 && t_failed == before; at++) {
        memdev_clone(&m, &base);
        f.m = &m;
        arm(ONCE, at, false, -1);
        senfs_repair(&dev, &mem, &o, &res);
        disarm();
        fs = mount_rw();
        CHECK(mounted_generation(fs) >= newest);
        CHECK(senfs_lookup(fs, ROOT, "g11", 3, &ino) == 0 && senfs_getattr(fs, ino, &a) == 0);
        senfs_unmount(fs);
        CHECK(senfs_repair(&dev, &mem, &o, &res) == 0);      /* and the job can be finished */
        memdev_free(&m);
        runs++;
        if (!f.failed) break;
    }
    printf("test_faults: %llu repairs with one device error, none lost the newest state\n", (unsigned long long)runs);
    memdev_free(&base);
}

/* ---- recovery meets an orphan it cannot finish ---- */

/* One broken orphan item does not keep the others from being finished, and the failure is still reported. */
static void test_recover_broken(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 }, a;
    struct memdev m;
    struct senfs *fs;
    uint64_t kept, used, gone;
    static const uint8_t kinds[] = { SENFS_ORPHAN_DELETE, SENFS_ORPHAN_TRUNC, 77 };
    bool needed;

    for (size_t i = 0; i < sizeof(kinds); i++) {
        make_victim(&m, &kept, &used);
        fs = mount_rw();
        /* An orphan item for an inode that does not exist, ahead of a real one. */
        struct senfs_key bad = { 0, SENFS_ITEM_ORPHAN, 0 };
        CHECK(senfs_create(fs, ROOT, "gone", 4, &init, NULL, 0, &gone) == 0);
        CHECK(senfs_unlink(fs, ROOT, "gone", 4, SENFS_KEEP_OPEN) == 0);
        CHECK(senfs_fs_reserve(fs, 1, 1, 0, 0, false) == 0);
        CHECK(senfs_bt_insert(fs, senfs_ft(fs), &bad, &kinds[i], 1) == 0);
        CHECK(senfs_recover(fs) == SENFS_ERR_CORRUPT);
        CHECK(senfs_getattr(fs, gone, &a) == SENFS_ERR_NOENT);
        CHECK(senfs_needs_recovery(fs, &needed) == 0 && needed);     /* the broken one stays */
        senfs_unmount(fs);
        memdev_free(&m);
    }
}

/* ---- the device vanishes under a mounted volume ---- */

/* A read that finds the device gone says so, and from then on reads show the committed content only. */
static void test_vanished(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_info info;
    struct memdev m;
    struct senfs *fs;
    uint64_t victim, other, ino;
    size_t n;

    make_victim(&m, &victim, &other);
    fs = mount_rw();
    CHECK(senfs_create(fs, ROOT, "new", 3, &init, NULL, 0, NULL) == 0);
    arm(FROM_THERE_ON, 1, false, SENFS_ERR_NODEV);
    CHECK(senfs_read(fs, victim, 0, got, 4096, &n) == SENFS_ERR_NODEV);
    CHECK(senfs_error(fs) == SENFS_ERR_NODEV);
    CHECK(senfs_lookup(fs, ROOT, "new", 3, &ino) == SENFS_ERR_NOENT);
    CHECK(senfs_lookup(fs, ROOT, "victim", 6, &ino) == 0 && ino == victim);
    CHECK(senfs_sync(fs) == SENFS_ERR_NODEV);
    senfs_stat(fs, &info);
    CHECK(!info.tx_open && info.dirty_nodes == 0);
    disarm();
    senfs_unmount(fs);
    memdev_free(&m);
}

/* A failure reported when there is nothing to roll back to must not leave a commit that quietly drops work. */
static void test_no_savepoint(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct memdev m;
    struct senfs *fs;
    uint64_t victim, other;
    int r;

    make_victim(&m, &victim, &other);
    fs = mount_rw();
    CHECK(senfs_create(fs, ROOT, "new", 3, &init, NULL, 0, NULL) == 0);
    senfs_save_release(fs);
    CHECK(senfs_tx_fail(fs, SENFS_ERR_IO) == SENFS_ERR_IO);
    r = senfs_tx_commit(fs);
    CHECK(r == SENFS_ERR_IO && senfs_error(fs) == SENFS_ERR_IO);
    senfs_unmount(fs);
    memdev_free(&m);
}

/* ---- scrub and check say what really went wrong ---- */

static uint64_t t_bad_data;

static void count_bad(void *ctx, const struct senfs_scrub_error *e)
{
    (void)ctx;
    if (e->kind == SENFS_SCRUB_DATA) t_bad_data++;
}

/* Run a scrub to its end; a step that fails is repeated once the fault is gone. Returns the first error. */
static int scrub_all(struct senfs *fs, struct senfs_scrub_stats *st)
{
    struct senfs_scrub *s;
    bool done = false;
    int r, first = 0;

    r = senfs_scrub_start(fs, count_bad, NULL, &s);
    if (r) return r;
    while (!done) {
        r = senfs_scrub_step(s, 4, &done);
        if (r && !first) first = r;
        if (r && f.mode == NEVER) break;
        if (r) disarm();
    }
    senfs_scrub_stats(s, st);
    senfs_scrub_end(s);
    return first;
}

static void forget_node(struct senfs *fs, uint64_t addr)
{
    REQUIRE(senfs_cache_find(fs, addr) != NULL);
    senfs_node_discard(fs, senfs_cache_find(fs, addr));
}

static void test_scrub_and_check(void)
{
    struct senfs_scrub_stats st;
    struct memdev base, m;
    struct senfs *fs;
    uint64_t victim, other, csum_root;
    bool more;
    int r, before = t_failed;

    make_victim(&base, &victim, &other);
    for (int memory = 0; memory < 2; memory++) {
        for (uint64_t at = more = 1; more && at < 500 && t_failed == before; at++) {
            memdev_clone(&m, &base);
            f.m = &m;
            fs = mount_rw();
            forget_node(fs, fs->c.trees[SENFS_T_CSUM].addr);     /* so that the scrub has to load it */

            t_bad_data = 0;
            arm(FROM_THERE_ON, at, memory, memory ? -1 : SENFS_ERR_NODEV);
            r = scrub_all(fs, &st);
            more = f.failed > 0;
            disarm();
            CHECK(t_bad_data == 0);
            CHECK(r == 0 || r == (memory ? SENFS_ERR_NOMEM : SENFS_ERR_NODEV));
            senfs_unmount(fs);

            fs = mount_rw();
            arm(FROM_THERE_ON, at, memory, memory ? -1 : SENFS_ERR_NODEV);
            r = senfs_check(fs, NULL, NULL);
            more = more || f.failed > 0;
            CHECK(f.failed ? r == (memory ? SENFS_ERR_NOMEM : SENFS_ERR_NODEV) : r == 0);
            disarm();
            senfs_unmount(fs);
            memdev_free(&m);
        }
    }
    /* The checksum tree cannot be read once: the scrub says that, and calls no data block damaged. */
    for (uint64_t at = more = 1; more && at < 500 && t_failed == before; at++) {
        memdev_clone(&m, &base);
        f.m = &m;
        fs = mount_rw();
        csum_root = fs->c.trees[SENFS_T_CSUM].addr;
        forget_node(fs, csum_root);
        t_bad_data = 0;
        f.failed_read = 0;
        arm(ONCE, at, false, -1);
        r = scrub_all(fs, &st);
        more = f.failed > 0;
        disarm();
        if (f.failed_read == csum_root && r) CHECK(r == SENFS_ERR_IO && t_bad_data == 0);
        CHECK(!t_bad_data || f.failed_read != csum_root);
        senfs_unmount(fs);
        memdev_free(&m);
    }
    /* A damaged node of the checksum tree: the node is reported, the data under it is not called damaged. */
    memdev_clone(&m, &base);
    f.m = &m;
    fs = mount_rw();
    csum_root = fs->c.trees[SENFS_T_CSUM].addr;
    /* Damaged after the mount verified it, and no longer cached. */
    m.img[csum_root * 4096 + 100] ^= 1;
    forget_node(fs, csum_root);
    t_bad_data = 0;
    r = scrub_all(fs, &st);
    CHECK(r == SENFS_ERR_CORRUPT && st.bad_nodes > 0 && st.bad_data == 0 && t_bad_data == 0);
    senfs_unmount(fs);
    memdev_free(&m);
    memdev_free(&base);
}

/* ---- directory calls on unusual objects ---- */

static void test_dir_answers(void)
{
    struct senfs_attr dir = { .mode = SENFS_S_IFDIR | 0755 }, link = { .mode = SENFS_S_IFLNK | 0777 };
    struct memdev m;
    struct senfs *fs;
    uint64_t victim, other, old, ino, parent;
    char target[8] = "";
    size_t n = 0;

    make_victim(&m, &victim, &other);
    fs = mount_rw();
    /* A directory replaced while open has no parent any more: "not there", not "damaged". */
    CHECK(senfs_create(fs, ROOT, "old", 3, &dir, NULL, 0, &old) == 0);
    CHECK(senfs_create(fs, ROOT, "new", 3, &dir, NULL, 0, NULL) == 0);
    CHECK(senfs_rename(fs, ROOT, "new", 3, ROOT, "old", 3, SENFS_KEEP_OPEN) == 0);
    CHECK(senfs_lookup(fs, old, "..", 2, &parent) == SENFS_ERR_NOENT);
    /* A buffer of "any size" gets the link target. */
    CHECK(senfs_create(fs, ROOT, "link", 4, &link, "there", 5, &ino) == 0);
    CHECK(senfs_readlink(fs, ino, target, SIZE_MAX, &n) == 0 && n == 5 && memcmp(target, "there", 5) == 0);
    senfs_unmount(fs);
    memdev_free(&m);
}

int main(void)
{
    t_mem_fail = no_memory;
    test_truncate();
    test_mount_errors();
    test_repair_errors();
    test_recover_broken();
    test_vanished();
    test_no_savepoint();
    test_scrub_and_check();
    test_dir_answers();
    t_mem_fail = NULL;
    CHECK(t_mem_live == 0);
    printf("test_faults: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
