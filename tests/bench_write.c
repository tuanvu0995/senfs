/* SenFS measurement, not a test: what small appends cost on the device. A file is written front to back with
 * fixed-size writes and a commit after about 5 seconds' worth of data, on a volume in memory that counts every
 * device command, without the write buffer and with it. Latency is not measured but estimated from the counts (the constants below).
 * Run with: make bench-write */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "testlib.h"
#include "senfs_internal.h"

#define VOLUME    (1u << 18)                 /* blocks: 1 GiB */
#define MAX_RUN   32u                        /* as fs/senfs_drv.c */

/* The estimate, fitted to a USB 3 stick: milliseconds per command and per 4 KiB block. */
#define MS_WRITE_CMD   1.1
#define MS_WRITE_BLOCK 0.27
#define MS_READ_CMD    0.4
#define MS_READ_BLOCK  0.1
#define MS_FLUSH       5.0

struct counts {
    uint64_t rcmds, rblocks, wcmds, wblocks, flushes;
    uint64_t data_blocks, nodes[8], supers, jumps;   /* nodes by tree id; jumps: a write not where the last ended */
    uint64_t next;
};

struct dev { struct memdev m; struct counts n; };

static int d_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    struct dev *d = ctx;

    d->n.rcmds++;
    d->n.rblocks += count;
    memcpy(buf, d->m.img + block * 4096, (size_t)count * 4096);
    return 0;
}

static int d_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    struct dev *d = ctx;

    d->n.wcmds++;
    d->n.wblocks += count;
    if (block != d->n.next) d->n.jumps++;
    d->n.next = block + count;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *p = (const uint8_t *)buf + (size_t)i * 4096;

        if (senfs_get32(p + NH_MAGIC) == SENFS_NODE_MAGIC) d->n.nodes[senfs_get32(p + NH_TREE) & 7]++;
        else if (!memcmp(p, SENFS_SB_MAGIC, 8)) d->n.supers++;
        else d->n.data_blocks++;
    }
    memcpy(d->m.img + block * 4096, buf, (size_t)count * 4096);
    return 0;
}

static int d_flush(void *ctx) { ((struct dev *)ctx)->n.flushes++; return 0; }
static uint64_t d_size(void *ctx) { return ((struct dev *)ctx)->m.blocks; }

static double estimate(const struct counts *n)
{
    return (n->wcmds * MS_WRITE_CMD + n->wblocks * MS_WRITE_BLOCK + n->rcmds * MS_READ_CMD +
            n->rblocks * MS_READ_BLOCK + n->flushes * MS_FLUSH) / 1000.0;
}

/* Pieces of the file on the device: runs of file blocks that lie one after the other. */
static uint64_t pieces(struct senfs *fs, uint64_t ino, uint64_t blocks)
{
    uint64_t b = 0, n = 0, end = UINT64_MAX;

    while (b < blocks) {
        uint64_t phys, run;

        REQUIRE(senfs_map_lookup(fs, ino, b, &phys, &run) == 0 && phys);
        if (phys != end) n++;
        end = phys + run;
        b += run;
    }
    return n;
}

static void run(uint32_t size, uint32_t mb, uint32_t commit_kb, uint32_t cache_kb, uint32_t dirty_kb, uint32_t wbuf_kb,
                bool slices)
{
    static uint8_t buf[65536];
    struct senfs_mount_opts mo = { .cache_bytes = (uint64_t)cache_kb << 10, .dirty_bytes = (uint64_t)dirty_kb << 10,
                                   .wbuf_bytes = (uint64_t)wbuf_kb << 10 };
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_mem mem = test_mem();
    struct senfs_mkfs_opts mk = { 0 };
    struct senfs_info before, in;
    struct senfs *fs = NULL;
    struct dev d;
    struct senfs_bdev bd = { d_read, d_write, d_flush, d_size, &d, MAX_RUN };
    uint64_t ino, total = (uint64_t)mb << 20, last_commit = 0;
    struct counts mark = { 0 };
    uint64_t mark_commits = 0;

    memset(&d, 0, sizeof(d));
    memdev_init(&d.m, VOLUME);
    memset(buf, 0x5A, sizeof(buf));
    REQUIRE(senfs_mkfs(&bd, &mem, &mk) == 0 && senfs_mount(&bd, &mem, &mo, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "f", 1, &init, NULL, 0, &ino) == 0);
    REQUIRE(senfs_sync(fs) == 0);
    senfs_stat(fs, &before);
    memset(&d.n, 0, sizeof(d.n));
    clock_t t0 = clock();

    for (uint64_t off = 0; off < total; off += size) {
        REQUIRE(senfs_write(fs, ino, off, buf, size) == 0);
        if (off + size - last_commit >= (uint64_t)commit_kb << 10 || off + size >= total) {
            REQUIRE(senfs_sync(fs) == 0);
            last_commit = off + size;
        }
        if (slices && (off + size) % (total / 10) < size) {
            struct counts n = d.n;
            uint64_t commits, nodes = 0, mark_nodes = 0;

            senfs_stat(fs, &in);
            commits = in.commits - before.commits;
            for (int i = 0; i < 8; i++) { nodes += n.nodes[i]; mark_nodes += mark.nodes[i]; }
            n.wcmds -= mark.wcmds; n.wblocks -= mark.wblocks; n.rcmds -= mark.rcmds;
            n.rblocks -= mark.rblocks; n.flushes -= mark.flushes;
            printf("    at %3llu MB: %.2f s, %llu nodes written per commit, free tree %llu nodes, %llu pending\n",
                   (unsigned long long)((off + size) >> 20), estimate(&n),
                   (unsigned long long)((nodes - mark_nodes) / (commits - mark_commits)),
                   (unsigned long long)in.tree_nodes[1], (unsigned long long)in.pending_items);
            mark = d.n;
            mark_commits = commits;
        }
    }
    double cpu = (double)(clock() - t0) / CLOCKS_PER_SEC;
    struct counts w = d.n;                   /* the writing alone */

    senfs_stat(fs, &in);
    uint64_t blocks = total / 4096, ext = pieces(fs, ino, blocks), size_nodes = fs->c.trees[SENFS_T_FS].nodes;

    memset(&d.n, 0, sizeof(d.n));
    for (uint64_t off = 0; off < total; off += sizeof(buf)) {
        size_t got;

        REQUIRE(senfs_read(fs, ino, off, buf, sizeof(buf), &got) == 0 && got == sizeof(buf));
    }
    uint64_t read_cmds = d.n.rcmds;

    uint64_t nodes = 0;
    for (int i = 0; i < 8; i++) nodes += w.nodes[i];
    printf("  %5u B x %3u MB: write cmds %llu (data %llu blocks, nodes %llu: fs %llu, free %llu, csum %llu, shared %llu),\n"
           "      %llu jumps, read cmds %llu, commits %llu (early %llu), file in %llu pieces, fs tree %llu nodes,\n"
           "      csum %llu, free %llu, pending %llu; reading it back: %llu cmds; CPU %.2f s; estimate %.1f s = %.2f MB/s\n",
           size, mb, (unsigned long long)w.wcmds, (unsigned long long)w.data_blocks, (unsigned long long)nodes,
           (unsigned long long)w.nodes[SENFS_TREE_FS], (unsigned long long)w.nodes[SENFS_TREE_FREE],
           (unsigned long long)w.nodes[SENFS_TREE_CSUM], (unsigned long long)w.nodes[SENFS_TREE_SHARED],
           (unsigned long long)w.jumps, (unsigned long long)w.rcmds,
           (unsigned long long)(in.commits - before.commits),
           (unsigned long long)(in.early_commits - before.early_commits), (unsigned long long)ext,
           (unsigned long long)size_nodes, (unsigned long long)in.csum_nodes, (unsigned long long)in.tree_nodes[1],
           (unsigned long long)in.pending_items, (unsigned long long)read_cmds, cpu, estimate(&w),
           (double)total / 1e6 / estimate(&w));
    fflush(stdout);
    senfs_unmount(fs);
    memdev_free(&d.m);
}

/* Small writes into a file that is already there: `count` writes of 4 KiB at random blocks of the first `span`
 * blocks of a 1 MiB file, with a commit after every quarter of them. */
static void overwrite(uint32_t count, uint32_t span, uint32_t wbuf_kb)
{
    static uint8_t buf[4096];
    struct senfs_mount_opts mo = { .cache_bytes = 32u << 20, .dirty_bytes = 2u << 20,
                                   .wbuf_bytes = (uint64_t)wbuf_kb << 10 };
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_mem mem = test_mem();
    struct senfs_mkfs_opts mk = { 0 };
    struct senfs *fs;
    struct dev d;
    struct senfs_bdev bd = { d_read, d_write, d_flush, d_size, &d, MAX_RUN };
    uint64_t ino, seed = 1;

    memset(&d, 0, sizeof(d));
    memdev_init(&d.m, VOLUME);
    memset(buf, 0x5A, sizeof(buf));
    REQUIRE(senfs_mkfs(&bd, &mem, &mk) == 0 && senfs_mount(&bd, &mem, &mo, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "f", 1, &init, NULL, 0, &ino) == 0);
    for (uint32_t b = 0; b < 256; b++) REQUIRE(senfs_write(fs, ino, (uint64_t)b * 4096, buf, 4096) == 0);
    REQUIRE(senfs_sync(fs) == 0);
    memset(&d.n, 0, sizeof(d.n));
    clock_t t0 = clock();

    for (uint32_t i = 0; i < count; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        buf[0] = (uint8_t)i;
        REQUIRE(senfs_write(fs, ino, (seed >> 33) % span * 4096, buf, 4096) == 0);
        if ((i + 1) % (count / 4) == 0) REQUIRE(senfs_sync(fs) == 0);
    }
    printf("  %5u x 4 KiB into %3u blocks: write cmds %llu (data %llu blocks), read cmds %llu, file in %llu pieces;\n"
           "      CPU %.2f s; estimate %.1f s\n",
           count, span, (unsigned long long)d.n.wcmds, (unsigned long long)d.n.data_blocks,
           (unsigned long long)d.n.rcmds, (unsigned long long)pieces(fs, ino, 256),
           (double)(clock() - t0) / CLOCKS_PER_SEC, estimate(&d.n));
    fflush(stdout);
    senfs_unmount(fs);
    memdev_free(&d.m);
}

int main(void)
{
    /* The write sizes with what the stick took of each in 5 s, so that commits fall as they did there. */
    static const struct { uint32_t size, commit_kb; } w[] = { { 1024, 2560 }, { 4096, 13312 }, { 65536, 40960 } };

    for (uint32_t wbuf = 0; wbuf <= 512; wbuf += 512) {
        printf("driver settings of a large machine (32 MiB nodes, 2 MiB dirty, %u KiB write buffer):\n", wbuf);
        for (int i = 0; i < 3; i++) {
            run(w[i].size, 10, w[i].commit_kb, 32768, 2048, wbuf, false);
            run(w[i].size, 100, w[i].commit_kb, 32768, 2048, wbuf, false);
        }
    }
    printf("driver settings with 128 MB of RAM (2 MiB nodes, 256 KiB dirty, 128 KiB write buffer):\n");
    run(1024, 10, w[0].commit_kb, 2048, 256, 128, false);
    run(1024, 100, w[0].commit_kb, 2048, 256, 128, false);
    for (uint32_t wbuf = 0; wbuf <= 512; wbuf += 512) {
        printf("writes into a file that is there (%u KiB write buffer):\n", wbuf);
        overwrite(10000, 256, wbuf);
        overwrite(10000, 4, wbuf);
    }
    return 0;
}
