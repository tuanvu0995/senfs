/* SenFS measurement, not a test: what data checksums cost. Two simple workloads run on a volume with and
 * without checksums; printed are the size of the checksum tree against the data it covers and the tree
 * nodes written per commit. Run with: make measure */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

#define BLOCKS 16384u                        /* 64 MiB image */

struct result {
    uint64_t data_blocks, commits, node_writes, csum_nodes, used_blocks;
};

static struct result run(bool checksums, bool small_files)
{
    static uint8_t buf[65536];
    struct senfs_mkfs_opts mk = { .no_data_csum = !checksums };
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev;
    struct senfs_info before, after;
    struct result res = { 0 };
    struct senfs *fs = NULL;
    struct memdev m;
    uint64_t ino;

    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(i * 2654435761u >> 13);
    memdev_init(&m, BLOCKS);
    dev = memdev_bdev(&m);
    REQUIRE(senfs_mkfs(&dev, &mem, &mk) == 0 && senfs_mount(&dev, &mem, NULL, &fs) == 0);
    senfs_stat(fs, &before);
    m.writes = 0;
    REQUIRE(senfs_tx_begin(fs) == 0);
    if (small_files) {
        /* 1000 files of 6 KiB in one directory, a commit every 50 files. */
        for (int i = 0; i < 1000; i++) {
            char name[16];

            snprintf(name, sizeof(name), "file%04d", i);
            REQUIRE(senfs_create(fs, SENFS_ROOT_INO, name, strlen(name), &init, NULL, 0, &ino) == 0);
            REQUIRE(senfs_write(fs, ino, 0, buf, 6144) == 0);
            res.data_blocks += 2;
            if (i % 50 == 49) REQUIRE(senfs_sync(fs) == 0);
        }
    } else {
        /* One file of 32 MiB written front to back in 64 KiB pieces, a commit every 4 MiB. */
        REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "big", 3, &init, NULL, 0, &ino) == 0);
        for (uint64_t off = 0; off < (32u << 20); off += sizeof(buf)) {
            REQUIRE(senfs_write(fs, ino, off, buf, sizeof(buf)) == 0);
            res.data_blocks += sizeof(buf) / 4096;
            if ((off + sizeof(buf)) % (4u << 20) == 0) REQUIRE(senfs_sync(fs) == 0);
        }
    }
    REQUIRE(senfs_sync(fs) == 0);
    senfs_stat(fs, &after);
    res.commits = after.generation - before.generation;
    res.node_writes = m.writes - res.data_blocks - res.commits;      /* all writes but data and superblocks */
    res.csum_nodes = after.csum_nodes;
    res.used_blocks = before.free_blocks - after.free_blocks;
    REQUIRE(fs_check(fs, "measure", NULL) == 0);
    senfs_unmount(fs);
    memdev_free(&m);
    return res;
}

int main(void)
{
    static const char *const names[] = { "one 32 MiB file, 64 KiB writes, commit every 4 MiB",
                                         "1000 files of 6 KiB, commit every 50 files" };

    for (int w = 0; w < 2; w++) {
        struct result on = run(true, w == 1), off = run(false, w == 1);

        printf("%s\n", names[w]);
        printf("  data: %llu blocks (%llu KiB), %llu commits\n", (unsigned long long)on.data_blocks,
               (unsigned long long)on.data_blocks * 4, (unsigned long long)on.commits);
        printf("  checksum tree: %llu nodes = %llu KiB = %.2f%% of the data (%.2f MiB per GiB)\n",
               (unsigned long long)on.csum_nodes, (unsigned long long)on.csum_nodes * 4,
               100.0 * (double)on.csum_nodes / (double)on.data_blocks,
               1024.0 * (double)on.csum_nodes / (double)on.data_blocks);
        printf("  blocks in use beyond the data (after the last commit): %llu with checksums, %llu without\n",
               (unsigned long long)(on.used_blocks - on.data_blocks),
               (unsigned long long)(off.used_blocks - off.data_blocks));
        printf("  tree nodes written per commit: %.1f with checksums, %.1f without (+%.1f)\n",
               (double)on.node_writes / (double)on.commits, (double)off.node_writes / (double)off.commits,
               (double)on.node_writes / (double)on.commits - (double)off.node_writes / (double)off.commits);
    }
    return 0;
}
