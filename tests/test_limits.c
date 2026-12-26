/* SenFS limits test: what the library costs a kernel, measured, with the smallest settings it accepts.
 *
 *  - Stack: the library objects of this test are compiled with -finstrument-functions-after-inlining, so
 *    every library function reports its frame on entry; the figure is the distance from the outermost
 *    library call to the deepest one, with nothing of the test in between (the commit hook is not used here).
 *    The frame of the deepest function itself is not included; its size is added as a margin.
 *  - Memory: fixed per mount, and the peak under a file workload with the minimum node cache (64 nodes) and
 *    dirty cap (8 nodes); the workload must behave exactly as with a large cache.
 *  - Commit size: tree nodes written per commit for several dirty caps, which is what bounds the time the
 *    volume lock is held by a commit.
 *
 * The numbers are printed; the bounds asserted are the ones docs/senfs-driver.md states. Stack depth is only
 * asserted in the build without sanitizers, which inflate frames.
 *
 * Usage: test_limits [seed [operations]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsmodel.h"

#define BLOCKS 4096u                         /* 16 MiB image */

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SANITIZED 1
#endif
#endif
#ifndef SANITIZED
#define SANITIZED 0
#endif

#define NOPROF __attribute__((no_instrument_function))
#define LEAF_MARGIN 256u                     /* frame of the deepest function, not seen by the hook */

static struct memdev m;
static uintptr_t outer, deepest_seen;        /* frame of the outermost library call; greatest depth */
static int level;

/* Called by every instrumented (library) function. */
NOPROF void __cyg_profile_func_enter(void *fn, void *site);
NOPROF void __cyg_profile_func_exit(void *fn, void *site);

void __cyg_profile_func_enter(void *fn, void *site)
{
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);

    (void)fn;
    (void)site;
    if (level++ == 0) outer = here;
    else if (outer - here > deepest_seen) deepest_seen = outer - here;
}

void __cyg_profile_func_exit(void *fn, void *site)
{
    (void)fn;
    (void)site;
    level--;
}

static uint64_t nodes_now, commits, nodes_sum, nodes_max, data_writes;
static bool flushed_once;

static int d_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    (void)ctx;
    memcpy(buf, m.img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int d_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    static const uint8_t node_magic[4] = { 'S', 'N', 'O', 'D' };

    (void)ctx;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *b = (const uint8_t *)buf + (size_t)i * 4096;

        if (!memcmp(b, node_magic, 4)) nodes_now++;
        else if (memcmp(b, "SenFS sb", 8)) data_writes++;
    }
    memcpy(m.img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

/* A commit is: nodes, flush, superblock, flush. The first of the two flushes closes the count. */
static int d_flush(void *ctx)
{
    (void)ctx;
    flushed_once = !flushed_once;
    if (flushed_once) {
        commits++;
        nodes_sum += nodes_now;
        if (nodes_now > nodes_max) nodes_max = nodes_now;
        nodes_now = 0;
    }
    return 0;
}

static uint64_t d_size(void *ctx) { (void)ctx; return m.blocks; }

static struct senfs *mount_with(struct fswl *w, uint64_t cache_bytes, uint64_t dirty_bytes)
{
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, SENFS_MAX_RUN };
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .cache_bytes = cache_bytes, .dirty_bytes = dirty_bytes, .now = fswl_clock,
                                  .now_ctx = w };
    struct senfs *fs = NULL;

    REQUIRE(senfs_mount(&dev, &mem, &o, &fs) == 0);
    return fs;
}

/* A file workload with the given dirty cap (in nodes); cache at its minimum. Returns the peak memory. */
static long run(uint64_t seed, uint64_t ops, uint64_t dirty_nodes, long *fixed)
{
    struct senfs_scrub_stats st;
    struct senfs_scrub *scrub;
    struct senfs_info info;
    struct fswl w;
    bool done = false;
    long peak;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    fswl_init(&w, seed);
    w.check_times = true;
    t_mem_peak = 0;
    nodes_now = commits = nodes_sum = nodes_max = data_writes = 0;
    flushed_once = false;
    REQUIRE(fswl_attach(&w, mount_with(&w, 1, dirty_nodes * 4096), false));
    *fixed = t_mem_bytes;                                    /* nothing cached but the roots yet */

    for (uint64_t i = 0; i < ops && !t_failed; i++) {
        fswl_op(&w);
        if (i % 40 == 39) CHECK(fsm_matches(w.fs, &w.model, "limits"));
        if (i % 100 == 99) CHECK(fswl_commit(&w));
        if (i % 700 == 699) {
            senfs_unmount(w.fs);
            REQUIRE(fswl_attach(&w, mount_with(&w, 1, dirty_nodes * 4096), true));
        }
    }
    CHECK(fswl_commit(&w));
    REQUIRE(senfs_scrub_start(w.fs, NULL, NULL, &scrub) == 0);
    while (!done) REQUIRE(senfs_scrub_step(scrub, 64, &done) == 0);
    senfs_scrub_stats(scrub, &st);
    CHECK(st.bad_nodes == 0 && st.bad_data == 0);
    senfs_scrub_end(scrub);
    peak = t_mem_peak;

    senfs_stat(w.fs, &info);
    CHECK(info.commit_failures == 0 && info.error == 0);
    CHECK(fsm_matches(w.fs, &w.model, "limits-end") && fs_check(w.fs, "limits", NULL) == 0);
    senfs_unmount(w.fs);
    fswl_free(&w);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
    return peak;
}

int main(int argc, char **argv)
{
    static const uint64_t caps[] = { 8, 64, 512 };
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, ops = argc > 2 ? strtoull(argv[2], NULL, 0) : 3000;
    long fixed = 0, peak;

    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        peak = run(seed, ops, caps[i], &fixed);
        printf("test_limits: dirty cap %llu nodes: %llu commits, tree nodes written per commit: mean %.1f, most "
               "%llu; %llu data blocks written; peak memory %ld KiB\n", (unsigned long long)caps[i],
               (unsigned long long)commits, commits ? (double)nodes_sum / (double)commits : 0.0,
               (unsigned long long)nodes_max, (unsigned long long)data_writes, peak / 1024);
        /* What docs/senfs-driver.md promises: a commit writes at most about the cap plus one step. */
        CHECK(nodes_max <= caps[i] + 80);
        if (i == 0) {
            printf("  smallest settings (cache 64 nodes, dirty cap 8): fixed memory after mount %ld KiB, peak "
                   "%ld KiB\n", fixed / 1024, peak / 1024);
            CHECK(peak < 1024 * 1024);                       /* under 1 MiB */
        }
    }
    if (deepest_seen) {
        printf("  deepest library stack: %lu bytes measured + %u for the last frame = %lu bytes (trees of up to 3 "
               "levels here; each further level adds 112)\n", (unsigned long)deepest_seen, LEAF_MARGIN,
               (unsigned long)deepest_seen + LEAF_MARGIN);
        if (!SANITIZED) CHECK(deepest_seen + LEAF_MARGIN < 4096);
    } else {
        printf("  stack: not measured in this build (the library objects are not instrumented)\n");
    }
    printf("test_limits: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
