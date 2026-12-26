/* SenFS fault test: the block device fails chosen reads, writes and flushes, or the allocator returns
 * NULL for chosen allocations: one single fault (swept across the whole run), every Nth, or at random.
 * A failed device write is either not done at all or done and still reported as failed.
 *
 * The rules, as a kernel driver needs them. Many operations share one uncommitted transaction and each has
 * already reported success, so:
 *  - a call that fails returns an error and undoes only itself: the volume then holds exactly what the
 *    model holds, including every earlier uncommitted operation (for an operation of several steps: the
 *    steps that completed);
 *  - a commit that fails before it writes (no memory, a tree node that cannot be read) leaves the
 *    transaction as it was, and committing again works;
 *  - only a failed write or flush during a commit loses uncommitted work: the volume then refuses all
 *    changes with a sticky error (senfs_error), still answers reads with the last committed content, and a
 *    remount shows the old generation or the new one, complete;
 *  - nothing crashes, hangs or leaks, and at the end of every run the image mounts, passes the checker and
 *    equals the model.
 *
 * Every fault plan runs with the key-value workload and with random file operations (fswl.c).
 *
 * Usage: test_ioerr [seed [runs]]   (runs: single-fault runs in each sweep, default 120) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include "fsmodel.h"

#define BLOCKS 1024u                         /* 4 MiB image */

enum { DEVICE, MEMORY };

static struct {
    struct memdev *m;
    struct rng rng;
    int source;                              /* what fails: DEVICE or MEMORY */
    int quiet;                               /* > 0: faults are switched off */
    bool armed;
    uint64_t count;                          /* device calls or allocations seen while armed */
    uint64_t fail_at, every, one_in;         /* the plan: one of them is set */
    uint64_t injected[4];                    /* read, write, flush, allocation */
} f;

static bool should_fail(int kind)
{
    bool fail;

    if (!f.armed || f.quiet || (kind == 3) != (f.source == MEMORY)) return false;
    f.count++;
    fail = (f.fail_at && f.count == f.fail_at) || (f.every && f.count % f.every == 0) ||
           (f.one_in && rng_below(&f.rng, f.one_in) == 0);
    if (fail) f.injected[kind]++;
    return fail;
}

static int fd_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    (void)ctx;
    if (should_fail(0)) return -1;
    memcpy(buf, f.m->img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int fd_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    (void)ctx;
    if (should_fail(1)) {
        for (uint32_t i = 0; i < count; i++) {               /* any part written, yet "failed" */
            if (rng_below(&f.rng, 2)) {
                memcpy(f.m->img + (block + i) * 4096, (const uint8_t *)buf + (size_t)i * 4096, 4096);
            }
        }
        return -1;
    }
    memcpy(f.m->img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int fd_flush(void *ctx) { (void)ctx; return should_fail(2) ? -1 : 0; }
static uint64_t fd_size(void *ctx) { (void)ctx; return f.m->blocks; }
static bool alloc_fails(void) { return should_fail(3); }
static void quiet(void *ctx, bool on) { (void)ctx; f.quiet += on ? 1 : -1; }

static void on_alarm(int sig)
{
    static const char msg[] = "FATAL: test_ioerr timed out (a hang after an injected fault?)\n";

    (void)sig;
    if (write(2, msg, sizeof(msg) - 1) < 0) _exit(3);
    _exit(3);
}

static uint64_t regrown, failed_ops, kept_work, sticky, durable_after_error, mount_errors, commit_retries;
static bool files;                           /* which workload this pass uses */
static struct workload kw;
static struct fswl fw;

static struct senfs *mount_tiny(void)
{
    struct senfs_bdev dev = { fd_read, fd_write, fd_flush, fd_size, NULL, test_max_blocks() };
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .cache_bytes = 64 * 4096, .dirty_bytes = 24 * 4096,
                                  .committed = files ? fswl_committed : NULL, .committed_ctx = &fw };
    struct senfs *fs = NULL;

    test_cache_opts(&o);
    return senfs_mount(&dev, &mem, &o, &fs) ? NULL : fs;
}

/* A mount that may be hit by faults; then it simply happens again without them. */
static struct senfs *mount_under_fire(void)
{
    struct senfs *fs = mount_tiny();

    if (fs) return fs;
    mount_errors++;
    quiet(NULL, true);
    fs = mount_tiny();
    quiet(NULL, false);
    REQUIRE(fs != NULL);
    return fs;
}

static struct senfs *cur(void) { return files ? fw.fs : kw.fs; }

static bool matches_model(const char *tag)
{
    return files ? fsm_matches(fw.fs, &fw.model, tag) : fs_equals(kw.fs, &kw.model);
}

static bool matches_committed(void)
{
    if (files) return !fw.have_committed || fsm_matches(fw.fs, &fw.committed, "sticky");
    return fs_equals(kw.fs, &kw.committed);
}

/* The model goes back to what was committed and follows a freshly mounted volume. */
static void reattach(struct senfs *fs)
{
    uint64_t before = files ? fw.committed_gen : kw.committed_gen;

    if (files) {
        REQUIRE(fswl_attach(&fw, fs, true));
    } else {
        wl_reverted(&kw, fs);
        REQUIRE(senfs_tx_begin(fs) == 0);
    }
    if ((files ? fw.committed_gen : kw.committed_gen) != before) durable_after_error++;
}

/* An operation or a commit failed. Hold the volume to the rules, with the faults switched off. */
static void settle(void)
{
    struct senfs_key probe = { 1, 0x80, 0 };
    struct senfs_info info;
    struct senfs *fs = cur();
    int err;

    quiet(NULL, true);
    failed_ops++;
    kw.faults = fw.faults = 0;
    err = senfs_error(fs);
    senfs_stat(fs, &info);
    if (err) {
        /* Sticky: changes are refused with that error, reads show the last committed content. */
        sticky++;
        CHECK(err == SENFS_ERR_IO && info.error == err && info.read_only);
        CHECK(senfs_kv_put(fs, &probe, "x", 1) == err || info.tx_open);
        CHECK(senfs_tx_commit(fs) == err);
        CHECK(senfs_tx_begin(fs) == err);
        CHECK(matches_committed());
        senfs_unmount(fs);
        fs = mount_tiny();
        REQUIRE(fs != NULL);
        reattach(fs);
        CHECK(matches_model("after a sticky error"));
    } else {
        /* Not sticky: only the failed call is undone; everything before it is still there, and the
         * transaction is still open and can be committed. */
        CHECK(info.tx_open && !info.read_only);
        CHECK(matches_model("after a failed operation"));
        kept_work++;
        if (rng_below(&f.rng, 4) == 0) {
            if (files) CHECK(fswl_commit(&fw));
            else wl_commit(&kw);
            CHECK((files ? fw.faults : kw.faults) == 0);
            commit_retries++;
        }
    }
    kw.faults = fw.faults = 0;
    quiet(NULL, false);
}

/* One run of `ops` operations on a fresh volume under the fault plan. Returns the fault counter. */
static uint64_t run(uint64_t seed, uint64_t ops)
{
    struct memdev m;
    struct senfs *fs;
    uint64_t count;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    f.m = &m;
    f.count = 0;
    f.armed = false;
    fs = mount_tiny();
    REQUIRE(fs != NULL);
    if (files) {
        fswl_init(&fw, seed);
        fw.max_file = 30000;
        fw.max_nodes = 40;
        fw.tolerate = true;
        fw.quiet = quiet;
        REQUIRE(fswl_attach(&fw, fs, false));
    } else {
        wl_init(&kw, fs, seed, 200);
        kw.max_extent = 3;
        kw.tolerate = true;
        kw.quiet = quiet;
        REQUIRE(senfs_tx_begin(fs) == 0);
    }
    f.armed = true;
    for (uint64_t i = 0; i < ops && !t_failed; i++) {
        if (files) fswl_op(&fw);
        else wl_op(&kw);
        if (!kw.faults && !fw.faults && i % 20 == 19) {
            if (files) fswl_commit(&fw);
            else wl_commit(&kw);
        }
        if (!kw.faults && !fw.faults && i % 97 == 96) {
            /* A remount under fire; what was not committed is given up on purpose. */
            senfs_unmount(cur());
            fs = mount_under_fire();
            quiet(NULL, true);
            reattach(fs);
            quiet(NULL, false);
        }
        if (kw.faults || fw.faults) settle();
    }
    f.armed = false;
    count = f.count;

    /* Whatever happened, what is on the device is a committed state and a healthy volume. */
    senfs_unmount(cur());
    fs = mount_tiny();
    REQUIRE(fs != NULL);
    reattach(fs);
    CHECK(matches_model("at the end"));
    CHECK(senfs_sync(fs) == 0);                              /* the recovery may have deleted orphans */
    CHECK(fs_check(fs, "fault", NULL) == 0);
    kw.tolerate = fw.tolerate = false;
    for (int i = 0; i < 20; i++) {
        if (files) fswl_op(&fw);
        else wl_op(&kw);
    }
    if (files) CHECK(fswl_commit(&fw));
    else wl_commit(&kw);
    CHECK(matches_model("after the run") && fs_check(fs, "fault-after", NULL) == 0);
    senfs_unmount(fs);
    regrown += files ? fw.regrown : 0;
    if (files) fswl_free(&fw);
    else wl_free(&kw);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
    return count;
}

int main(int argc, char **argv)
{
    static const uint64_t periods[] = { 2, 3, 5, 11, 23, 47, 97, 211 }, odds[] = { 20, 100, 400 };
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, sweep = argc > 2 ? strtoull(argv[2], NULL, 0) : 120;

    signal(SIGALRM, on_alarm);
    alarm(480 + 4 * (unsigned)sweep);
    t_mem_fail = alloc_fails;
    for (int pass = 0; pass < 4; pass++) {
        uint64_t total, runs = 0;

        files = pass & 1;
        regrown = failed_ops = kept_work = sticky = durable_after_error = mount_errors = commit_retries = 0;
        memset(&f, 0, sizeof(f));
        f.source = pass < 2 ? DEVICE : MEMORY;
        rng_seed(&f.rng, seed ^ 0x10E44);

        /* How many device calls or allocations a clean run makes; then one fault at a time across them. */
        f.armed = false;
        total = run(seed, files ? 150 : 300);
        for (uint64_t i = 0; i < sweep && !t_failed; i++, runs++) {
            f.fail_at = 1 + (sweep > 1 ? i * (total - 1) / (sweep - 1) : 0);
            run(seed, files ? 150 : 300);
        }
        f.fail_at = 0;
        for (size_t i = 0; i < sizeof(periods) / sizeof(periods[0]) && !t_failed; i++, runs++) {
            f.every = periods[i];
            run(seed + i, files ? 200 : 400);
        }
        f.every = 0;
        for (size_t i = 0; i < sizeof(odds) / sizeof(odds[0]) && !t_failed; i++, runs++) {
            f.one_in = odds[i];
            run(seed + 100 + i, files ? 200 : 400);
        }
        f.one_in = 0;
        printf("test_ioerr (%s, %s): seed %llu, %llu runs (%llu single-fault over %llu %s, %zu periodic, %zu random)\n",
               f.source == DEVICE ? "device faults" : "allocation failures", files ? "files" : "key-value",
               (unsigned long long)seed, (unsigned long long)runs, (unsigned long long)sweep,
               (unsigned long long)total, f.source == DEVICE ? "device calls" : "allocations",
               sizeof(periods) / sizeof(periods[0]), sizeof(odds) / sizeof(odds[0]));
        printf("  injected: %llu read, %llu write, %llu flush, %llu allocation; %llu failed calls: %llu undid only "
               "themselves (model intact, %llu commits retried), %llu sticky errors (%llu of those commits were "
               "durable), %llu failed mounts, %llu files grown again after a failed truncate\n", (unsigned long long)f.injected[0], (unsigned long long)f.injected[1],
               (unsigned long long)f.injected[2], (unsigned long long)f.injected[3], (unsigned long long)failed_ops,
               (unsigned long long)kept_work, (unsigned long long)commit_retries, (unsigned long long)sticky,
               (unsigned long long)durable_after_error, (unsigned long long)mount_errors, (unsigned long long)regrown);
    }
    t_mem_fail = NULL;
    printf("test_ioerr: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
