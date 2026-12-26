/* Helper of test_tool.py: put a volume into the state a forced stop leaves, which the tool itself never does.
 *
 *     toolstate IMAGE OFFSET BLOCKS
 *
 * Adds /half (a truncate to 4096 bytes that was committed but whose extents were not removed yet) and a
 * deleted file that was still open, both committed, and then stops without any clean-up. */
#define _POSIX_C_SOURCE 200809L              /* pread, pwrite */
#define _FILE_OFFSET_BITS 64
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "senfs_internal.h"

static int fd;
static uint64_t base, blocks;

static int d_read(void *c, uint64_t b, uint32_t count, void *buf)
{
    (void)c;
    return pread(fd, buf, count * 4096ull, (off_t)(base + b * 4096)) == count * 4096ll ? 0 : -1;
}

static int d_write(void *c, uint64_t b, uint32_t count, const void *buf)
{
    (void)c;
    return pwrite(fd, buf, count * 4096ull, (off_t)(base + b * 4096)) == count * 4096ll ? 0 : -1;
}

static int d_flush(void *c) { (void)c; return 0; }
static uint64_t d_size(void *c) { (void)c; return blocks; }
static void *m_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void m_free(void *c, void *p) { (void)c; free(p); }

#define MUST(e) do { int r_ = (e); if (r_) { fprintf(stderr, "toolstate: %s: %d\n", #e, r_); return 1; } } while (0)

int main(int argc, char **argv)
{
    static uint8_t data[300000];
    struct senfs_bdev dev = { d_read, d_write, d_flush, d_size, NULL, 1 };
    struct senfs_mem mem = { m_alloc, m_free, NULL };
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 }, a;
    struct senfs *fs;
    uint64_t half, open_file;

    if (argc != 4 || (fd = open(argv[1], O_RDWR)) < 0) return 2;
    base = strtoull(argv[2], NULL, 0);
    blocks = strtoull(argv[3], NULL, 0);
    memset(data, 'x', sizeof(data));
    MUST(senfs_mount(&dev, &mem, NULL, &fs));
    MUST(senfs_tx_begin(fs));
    MUST(senfs_create(fs, SENFS_ROOT_INO, "half", 4, &init, NULL, 0, &half));
    MUST(senfs_write(fs, half, 0, data, sizeof(data)));
    MUST(senfs_create(fs, SENFS_ROOT_INO, "open", 4, &init, NULL, 0, &open_file));
    MUST(senfs_write(fs, open_file, 0, data, sizeof(data)));
    MUST(senfs_unlink(fs, SENFS_ROOT_INO, "open", 4, SENFS_KEEP_OPEN));
    /* The first step of a truncate, by hand: at a block boundary it only sets the size and the note. */
    MUST(senfs_getattr(fs, half, &a));
    a.size = 4096;
    MUST(senfs_orphan_add(fs, half, SENFS_ORPHAN_TRUNC));
    MUST(senfs_inode_put(fs, &a));
    MUST(senfs_tx_commit(fs));
    senfs_unmount(fs);
    return 0;
}
