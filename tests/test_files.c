/* SenFS file layer tests with fixed scenarios: names and directories, rename in all its cases, links,
 * symlinks, data across holes and block boundaries, truncate, clones and their space accounting, extended
 * attributes, orphans, commits inside a deletion, a sparse file beyond 4 GiB, and name hash collisions. The checker runs after every
 * scenario. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

#define BLOCKS 4096u                         /* 16 MiB image */
#define ROOT SENFS_ROOT_INO
#define L(s) (s), strlen(s)

static int64_t clock_ns = 1000;
static int64_t tick(void *ctx) { (void)ctx; return clock_ns += 10; }

static struct memdev m;
static struct senfs *fs;

static void mount_it(uint32_t hash_bits)
{
    struct senfs_bdev dev = memdev_bdev(&m);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .cache_bytes = 128 * 4096, .now = tick, .test_hash_bits = hash_bits };

    test_cache_opts(&o);
    REQUIRE(senfs_mount(&dev, &mem, &o, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_recover(fs) == 0);
}

static void start(uint32_t hash_bits)
{
    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    mount_it(hash_bits);
}

/* Commit, check, remount, check: what is tested must also be what is on the device. */
static void settle(const char *tag, uint32_t hash_bits)
{
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, tag, NULL) == 0);
    senfs_unmount(fs);
    mount_it(hash_bits);
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, tag, NULL) == 0);
}

static void finish(void)
{
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
}

static uint64_t mk(uint64_t dir, const char *name, uint32_t mode)
{
    struct senfs_attr init = { .mode = mode, .uid = 1000, .gid = 100 };
    uint64_t ino = 0;

    CHECK(senfs_create(fs, dir, L(name), &init, NULL, 0, &ino) == 0);
    return ino;
}

static uint64_t look(uint64_t dir, const char *name)
{
    uint64_t ino = 0;

    return senfs_lookup(fs, dir, L(name), &ino) ? 0 : ino;
}

static struct senfs_attr attr(uint64_t ino)
{
    struct senfs_attr a;

    memset(&a, 0, sizeof(a));
    CHECK(senfs_getattr(fs, ino, &a) == 0);
    return a;
}

static unsigned count_dir(uint64_t dir)
{
    struct senfs_dir_cursor c = { 0 };
    struct senfs_dirent e;
    unsigned n = 0;

    while (senfs_readdir(fs, dir, &c, &e) == 0) n++;
    return n;
}

static uint64_t free_blocks(void)
{
    struct senfs_info info;

    senfs_stat(fs, &info);
    return info.free_blocks;
}

static void test_names(void)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 }, a;
    uint64_t d, f, s, ino;
    char buf[64], longname[300];
    size_t len;

    start(0);
    a = attr(ROOT);
    CHECK((a.mode & SENFS_S_IFMT) == SENFS_S_IFDIR && a.nlink == 2 && a.size == 0);
    d = mk(ROOT, "docs", SENFS_S_IFDIR | 0755);
    f = mk(d, "a.txt", SENFS_S_IFREG | 0640);
    CHECK(d >= 16 && f == d + 1);
    CHECK(look(ROOT, "docs") == d && look(d, "a.txt") == f && look(d, "A.txt") == 0);      /* case matters */
    CHECK(look(d, ".") == d && look(d, "..") == ROOT && look(ROOT, "..") == ROOT);
    a = attr(f);
    CHECK(a.mode == (SENFS_S_IFREG | 0640) && a.uid == 1000 && a.gid == 100 && a.nlink == 1 && a.btime > 1000);
    CHECK(attr(ROOT).nlink == 3 && attr(ROOT).size == 1 && attr(d).nlink == 2 && attr(d).size == 1);

    CHECK(senfs_create(fs, d, L("a.txt"), &init, NULL, 0, &ino) == SENFS_ERR_EXIST);
    CHECK(senfs_create(fs, f, L("x"), &init, NULL, 0, &ino) == SENFS_ERR_NOTDIR);
    CHECK(senfs_create(fs, d, L("a/b"), &init, NULL, 0, &ino) == SENFS_ERR_INVAL);
    CHECK(senfs_create(fs, d, L(".."), &init, NULL, 0, &ino) == SENFS_ERR_INVAL);
    memset(longname, 'n', sizeof(longname));
    CHECK(senfs_create(fs, d, longname, 256, &init, NULL, 0, &ino) == SENFS_ERR_INVAL);
    CHECK(senfs_create(fs, d, longname, 255, &init, NULL, 0, &ino) == 0);
    CHECK(senfs_lookup(fs, d, longname, 255, &f) == 0 && f == ino);

    /* Symlink, hard link, unlink. */
    init.mode = SENFS_S_IFLNK | 0777;
    CHECK(senfs_create(fs, d, L("link"), &init, L("../docs/a.txt"), &s) == 0);
    CHECK(senfs_readlink(fs, s, buf, sizeof(buf), &len) == 0 && len == 13 && !memcmp(buf, "../docs/a.txt", 13));
    CHECK(attr(s).size == 13);
    f = look(d, "a.txt");
    CHECK(senfs_link(fs, f, ROOT, L("hard")) == 0 && attr(f).nlink == 2 && look(ROOT, "hard") == f);
    CHECK(senfs_link(fs, d, ROOT, L("dirlink")) == SENFS_ERR_PERM);
    CHECK(senfs_unlink(fs, ROOT, L("docs"), 0) == SENFS_ERR_ISDIR);
    CHECK(senfs_rmdir(fs, ROOT, L("hard")) == SENFS_ERR_NOTDIR);
    CHECK(senfs_rmdir(fs, ROOT, L("docs")) == SENFS_ERR_NOTEMPTY);
    CHECK(senfs_unlink(fs, d, L("a.txt"), 0) == 0 && attr(f).nlink == 1 && look(d, "a.txt") == 0);
    CHECK(senfs_unlink(fs, ROOT, L("hard"), 0) == 0 && senfs_getattr(fs, f, &a) == SENFS_ERR_NOENT);
    CHECK(senfs_unlink(fs, ROOT, L("hard"), 0) == SENFS_ERR_NOENT);
    CHECK(count_dir(d) == 2 && attr(d).size == 2);
    settle("names", 0);

    /* setattr. */
    f = mk(ROOT, "perm", SENFS_S_IFREG | 0600);
    a.mode = 04755;
    a.uid = 7;
    a.gid = 8;
    a.atime = -5;
    a.mtime = 123456789012345;
    a.flags = 0xF00;
    CHECK(senfs_setattr(fs, f, SENFS_SET_MODE | SENFS_SET_UID | SENFS_SET_GID | SENFS_SET_ATIME | SENFS_SET_MTIME |
                        SENFS_SET_FLAGS, &a) == 0);
    a = attr(f);
    CHECK(a.mode == (SENFS_S_IFREG | 04755) && a.uid == 7 && a.gid == 8 && a.atime == -5 &&
          a.mtime == 123456789012345 && a.flags == 0xF00 && a.ctime > a.btime);
    settle("setattr", 0);
    CHECK(attr(look(ROOT, "perm")).mtime == 123456789012345);
    finish();
}

static void test_rename(void)
{
    uint64_t a, b, f, g, sub;

    start(0);
    a = mk(ROOT, "a", SENFS_S_IFDIR | 0755);
    b = mk(ROOT, "b", SENFS_S_IFDIR | 0755);
    f = mk(a, "f", SENFS_S_IFREG | 0644);
    g = mk(b, "g", SENFS_S_IFREG | 0644);
    sub = mk(a, "sub", SENFS_S_IFDIR | 0755);

    CHECK(senfs_rename(fs, a, L("f"), a, L("f2"), 0) == 0 && look(a, "f") == 0 && look(a, "f2") == f);
    CHECK(senfs_rename(fs, a, L("f2"), b, L("f"), 0) == 0 && look(b, "f") == f && attr(a).size == 1);
    CHECK(senfs_rename(fs, b, L("f"), b, L("g"), 0) == 0);                                  /* replaces g */
    CHECK(look(b, "g") == f && attr(b).size == 1 && senfs_getattr(fs, g, &(struct senfs_attr){ 0 }) == SENFS_ERR_NOENT);
    CHECK(senfs_rename(fs, b, L("nope"), a, L("x"), 0) == SENFS_ERR_NOENT);

    /* Directories: move, loop refusal, replace only an empty directory, type mismatches. */
    CHECK(senfs_rename(fs, a, L("sub"), b, L("sub"), 0) == 0);
    CHECK(attr(a).nlink == 2 && attr(b).nlink == 3 && look(sub, "..") == b);
    CHECK(senfs_rename(fs, ROOT, L("b"), sub, L("b"), 0) == SENFS_ERR_INVAL);               /* into itself */
    CHECK(senfs_rename(fs, ROOT, L("b"), b, L("b"), 0) == SENFS_ERR_INVAL);
    CHECK(senfs_rename(fs, ROOT, L("a"), ROOT, L("b"), 0) == SENFS_ERR_NOTEMPTY);
    CHECK(senfs_rename(fs, b, L("g"), ROOT, L("a"), 0) == SENFS_ERR_ISDIR);
    CHECK(senfs_rename(fs, ROOT, L("a"), b, L("g"), 0) == SENFS_ERR_NOTDIR);
    CHECK(senfs_rename(fs, ROOT, L("a"), b, L("sub"), 0) == 0);                             /* replaces empty sub */
    CHECK(look(b, "sub") == a && look(ROOT, "a") == 0 && attr(ROOT).nlink == 3 && attr(b).nlink == 3);
    CHECK(senfs_getattr(fs, sub, &(struct senfs_attr){ 0 }) == SENFS_ERR_NOENT);

    /* Two names of one inode: rename between them does nothing. */
    CHECK(senfs_link(fs, f, ROOT, L("f-again")) == 0);
    CHECK(senfs_rename(fs, ROOT, L("f-again"), b, L("g"), 0) == 0 && look(ROOT, "f-again") == f && attr(f).nlink == 2);
    CHECK(senfs_rmdir(fs, b, L("sub")) == 0 && attr(b).nlink == 2);
    settle("rename", 0);
    finish();
}

/* Data: a reference buffer mirrors every write; reads must match everywhere. */
static uint8_t ref[600000], got[600000];
static uint64_t ref_size;

static void wr(uint64_t f, uint64_t off, size_t len, uint8_t seed)
{
    static uint8_t buf[300000];

    for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(seed + i * 7 + (i >> 8));
    CHECK(senfs_write(fs, f, off, buf, len) == 0);
    if (off > ref_size) memset(ref + ref_size, 0, off - ref_size);
    memcpy(ref + off, buf, len);
    if (off + len > ref_size) ref_size = off + len;
}

static void trunc_to(uint64_t f, uint64_t size)
{
    struct senfs_attr a = { .size = size };

    CHECK(senfs_setattr(fs, f, SENFS_SET_SIZE, &a) == 0);
    if (size > ref_size) memset(ref + ref_size, 0, size - ref_size);
    ref_size = size;
}

static void same(uint64_t f)
{
    size_t n = 0;

    CHECK(attr(f).size == ref_size);
    CHECK(senfs_read(fs, f, 0, got, sizeof(got), &n) == 0 && n == ref_size && memcmp(got, ref, n) == 0);
    /* An unaligned read from the middle. */
    if (ref_size > 9000) {
        CHECK(senfs_read(fs, f, 4097, got, 4500, &n) == 0 && n == 4500 && memcmp(got, ref + 4097, n) == 0);
    }
}

static void test_data(void)
{
    uint64_t f;
    size_t n;

    start(0);
    f = mk(ROOT, "data", SENFS_S_IFREG | 0644);
    ref_size = 0;
    CHECK(senfs_read(fs, f, 0, got, 10, &n) == 0 && n == 0);
    wr(f, 0, 10, 1);                         /* a few bytes */
    same(f);
    wr(f, 5, 4096, 2);                       /* across a block boundary, overwriting */
    wr(f, 20000, 100, 3);                    /* leaves a hole */
    same(f);
    CHECK(attr(f).blocks == 3);
    wr(f, 8190, 12000, 4);                   /* fills part of the hole, partial blocks at both ends */
    wr(f, 0, 300000, 5);                     /* large: several steps, replaces everything */
    same(f);
    wr(f, 123456, 1, 6);
    wr(f, 299999, 2, 7);                     /* extends by one byte */
    same(f);
    settle("data", 0);
    f = look(ROOT, "data");
    same(f);

    trunc_to(f, 150001);                     /* down, mid-block: the tail must read as zeros after growing */
    trunc_to(f, 400000);
    same(f);
    trunc_to(f, 4096);
    trunc_to(f, 0);
    CHECK(attr(f).blocks == 0);
    trunc_to(f, 50000);                      /* all hole */
    same(f);
    wr(f, 49999, 3, 8);
    same(f);
    settle("truncate", 0);
    same(look(ROOT, "data"));

    CHECK(senfs_write(fs, ROOT, 0, "x", 1) == SENFS_ERR_ISDIR);
    CHECK(senfs_write(fs, f, SENFS_MAX_FILE_SIZE, "xy", 2) == SENFS_ERR_FBIG);
    finish();
}

/* Space accounting of clones: a clone costs no data blocks, an overwrite costs what it writes, and space
 * comes back only with the last reference. Free space is compared after draining pending blocks. */
static void test_clone(void)
{
    static uint8_t buf[40 * 4096 + 100];
    uint64_t a, b = 0, c, base, with_a, bytes, excl;
    size_t n, size = sizeof(buf);

    start(0);
    for (size_t i = 0; i < size; i++) buf[i] = (uint8_t)(i * 13 + (i >> 9));
    a = mk(ROOT, "a", SENFS_S_IFREG | 0644);
    c = mk(ROOT, "c", SENFS_S_IFREG | 0600);
    CHECK(senfs_sync(fs) == 0);
    base = free_blocks();
    CHECK(senfs_write(fs, a, 0, buf, size) == 0);
    CHECK(senfs_sync(fs) == 0);
    with_a = free_blocks();
    CHECK(base - with_a >= 41 && base - with_a <= 41 + 8);                   /* 41 data blocks and metadata */
    CHECK(senfs_exclusive_bytes(fs, a, &excl) == 0 && excl == 41 * 4096);

    /* Whole-file clone: same content, own metadata, no data blocks used. */
    CHECK(senfs_clone_file(fs, a, ROOT, L("b"), &(struct senfs_attr){ .mode = 0600 }, 0, &b) == 0);
    CHECK(senfs_sync(fs) == 0);
    CHECK(with_a - free_blocks() <= 6);
    CHECK(attr(b).size == size && attr(b).blocks == 41 && attr(b).mode == (SENFS_S_IFREG | 0600));
    CHECK(senfs_read(fs, b, 0, got, sizeof(got), &n) == 0 && n == size && memcmp(got, buf, size) == 0);
    CHECK(senfs_exclusive_bytes(fs, a, &excl) == 0 && excl == 0);
    CHECK(fs_check(fs, "cloned", NULL) == 0);
    /* Onto an existing name: that file is replaced as a whole and its inode goes away. */
    {
        uint64_t victim = mk(ROOT, "victim", SENFS_S_IFREG | 0644), fresh = 0;
        struct senfs_attr gone;

        CHECK(senfs_write(fs, victim, 0, "old content", 11) == 0);
        CHECK(senfs_clone_file(fs, a, ROOT, L("victim"), &(struct senfs_attr){ .mode = 0444 }, 0, &fresh) == 0);
        CHECK(fresh != victim && look(ROOT, "victim") == fresh && senfs_getattr(fs, victim, &gone) == SENFS_ERR_NOENT);
        CHECK(attr(fresh).size == size && attr(fresh).mode == (SENFS_S_IFREG | 0444) && attr(fresh).nlink == 1);
        CHECK(senfs_clone_file(fs, a, ROOT, L("a"), &gone, 0, NULL) == SENFS_ERR_INVAL);       /* onto itself */
        CHECK(senfs_clone_file(fs, ROOT, ROOT, L("x"), &gone, 0, NULL) == SENFS_ERR_ISDIR);
        CHECK(senfs_unlink(fs, ROOT, L("victim"), 0) == 0);
        CHECK(senfs_sync(fs) == 0);
        CHECK(fs_check(fs, "clone-over", NULL) == 0);
    }

    /* Overwrite 3 blocks of the clone: only those are consumed, and a keeps its content. */
    memset(got, 0x5A, 3 * 4096);
    CHECK(senfs_write(fs, b, 8 * 4096, got, 3 * 4096) == 0);
    CHECK(senfs_sync(fs) == 0);
    CHECK(with_a - free_blocks() >= 3 && with_a - free_blocks() <= 3 + 10);
    CHECK(senfs_exclusive_bytes(fs, b, &excl) == 0 && excl == 3 * 4096);
    CHECK(senfs_exclusive_bytes(fs, a, &excl) == 0 && excl == 3 * 4096);
    CHECK(senfs_read(fs, a, 0, got, sizeof(got), &n) == 0 && n == size && memcmp(got, buf, size) == 0);

    /* Range clone into the middle of another file, and the rules for offsets. */
    CHECK(senfs_write(fs, c, 0, buf, 20 * 4096) == 0);
    CHECK(senfs_clone_range(fs, a, 4096, c, 5 * 4096, 4 * 4096) == 0);
    CHECK(senfs_read(fs, c, 5 * 4096, got, 4 * 4096, &n) == 0 && memcmp(got, buf + 4096, 4 * 4096) == 0);
    CHECK(senfs_read(fs, c, 9 * 4096, got, 4096, &n) == 0 && memcmp(got, buf + 9 * 4096, 4096) == 0);
    CHECK(senfs_clone_range(fs, a, 100, c, 0, 4096) == SENFS_ERR_INVAL);
    CHECK(senfs_clone_range(fs, a, 0, c, 0, 100) == SENFS_ERR_INVAL);                   /* not at the end of a */
    CHECK(senfs_clone_range(fs, a, 0, a, 4096, 8192) == SENFS_ERR_INVAL);               /* overlaps itself */
    CHECK(senfs_clone_range(fs, a, 40 * 4096, c, 30 * 4096, 100) == 0);                 /* the unaligned tail */
    CHECK(attr(c).size == 30 * 4096 + 100);
    CHECK(senfs_read(fs, c, 30 * 4096, got, 4096, &n) == 0 && n == 100 && memcmp(got, buf + 40 * 4096, 100) == 0);
    CHECK(senfs_clone_range(fs, a, 0, a, 100 * 4096, 2 * 4096) == 0);                   /* within one file */
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "ranges", NULL) == 0);
    settle("clone", 0);
    a = look(ROOT, "a");
    b = look(ROOT, "b");

    /* Deleting a returns only what nothing else references; deleting everything returns everything. */
    CHECK(senfs_exclusive_bytes(fs, a, &bytes) == 0);
    with_a = free_blocks();
    CHECK(senfs_unlink(fs, ROOT, L("a"), 0) == 0);
    CHECK(senfs_sync(fs) == 0);
    CHECK(free_blocks() - with_a >= bytes / 4096 && free_blocks() - with_a <= bytes / 4096 + 8);
    CHECK(senfs_read(fs, b, 0, got, 4096, &n) == 0 && memcmp(got, buf, 4096) == 0);
    CHECK(senfs_unlink(fs, ROOT, L("b"), 0) == 0 && senfs_unlink(fs, ROOT, L("c"), 0) == 0);
    CHECK(senfs_sync(fs) == 0);
    CHECK(base - free_blocks() <= 4 || free_blocks() >= base);
    settle("clone-deleted", 0);
    finish();
}

static void test_xattr(void)
{
    uint64_t f;
    char buf[600], big[990];
    size_t len;

    start(4);                                /* 4 hash bits: most names collide */
    f = mk(ROOT, "x", SENFS_S_IFREG | 0644);
    CHECK(senfs_xattr_get(fs, f, L("user.a"), buf, sizeof(buf), &len) == SENFS_ERR_NODATA);
    CHECK(senfs_xattr_set(fs, f, L("user.a"), "one", 3) == 0);
    for (int i = 0; i < 40; i++) {
        char name[64] = { 0 };

        snprintf(name, sizeof(name), "user.attr%d", i);
        CHECK(senfs_xattr_set(fs, f, name, strlen(name), name, (size_t)i) == 0);
    }
    CHECK(senfs_xattr_set(fs, f, L("user.a"), "second value", 12) == 0);                    /* replace */
    CHECK(senfs_xattr_get(fs, f, L("user.a"), buf, sizeof(buf), &len) == 0 && len == 12);
    CHECK(!memcmp(buf, "second value", 12));
    CHECK(senfs_xattr_get(fs, f, L("user.attr7"), buf, sizeof(buf), &len) == 0 && len == 7);
    CHECK(!memcmp(buf, "user.at", 7));
    CHECK(senfs_xattr_list(fs, f, buf, sizeof(buf), &len) == 0 && len > 400 && len <= sizeof(buf));
    CHECK(senfs_xattr_remove(fs, f, L("user.attr7")) == 0);
    CHECK(senfs_xattr_remove(fs, f, L("user.attr7")) == SENFS_ERR_NODATA);
    memset(big, 'v', sizeof(big));
    CHECK(senfs_xattr_set(fs, f, L("user.big"), big, sizeof(big)) != 0);                     /* too large */
    settle("xattr", 4);
    f = look(ROOT, "x");
    CHECK(senfs_xattr_get(fs, f, L("user.attr39"), buf, sizeof(buf), &len) == 0 && len == 39);
    CHECK(senfs_unlink(fs, ROOT, L("x"), 0) == 0);                                          /* attributes go with it */
    settle("xattr-gone", 4);
    finish();
}

/* Many names under 3 hash bits: every item holds several entries; listing while deleting stays exact. */
static void test_collisions(void)
{
    struct senfs_dir_cursor c = { 0 };
    struct senfs_dirent e;
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0644 };
    char name[300];
    bool seen[80] = { false };
    uint64_t d, ino;
    unsigned listed = 0;
    int r = 0;

    start(3);
    d = mk(ROOT, "d", SENFS_S_IFDIR | 0755);
    for (int i = 0; i < 80; i++) {
        snprintf(name, sizeof(name), "file-%02d", i);
        mk(d, name, SENFS_S_IFREG | 0644);
    }
    CHECK(attr(d).size == 80 && count_dir(d) == 80);
    settle("collide", 3);
    d = look(ROOT, "d");
    /* List; after every entry delete another one that was not listed yet (the even ones, from the top). */
    for (int victim = 78; senfs_readdir(fs, d, &c, &e) == 0;) {
        int i = atoi(e.name + 5);

        CHECK(i >= 0 && i < 80 && !seen[i]);
        seen[i] = true;
        listed++;
        while (victim >= 0 && seen[victim]) victim -= 2;
        if (victim >= 0) {
            snprintf(name, sizeof(name), "file-%02d", victim);
            CHECK(senfs_unlink(fs, d, name, strlen(name), 0) == 0);
            seen[victim] = true;
            victim -= 2;
        }
    }
    for (int i = 1; i < 80; i += 2) CHECK(seen[i]);                  /* every entry that stayed was listed once */
    CHECK(listed >= 40 && count_dir(d) == attr(d).size);

    /* Names too long to share one item: the third 255-byte name of a hash still fits, the fourth cannot. */
    for (int i = 0; i < 40 && !r; i++) {
        memset(name, 'a' + i % 26, 255);
        name[0] = (char)('A' + i);
        r = senfs_create(fs, d, name, 255, &init, NULL, 0, &ino);
    }
    CHECK(r == SENFS_ERR_OVERFLOW);
    settle("collide-after", 3);
    finish();
}

/* An unlinked file that is still open, and a deletion interrupted by a crash. */
static void test_orphans(void)
{
    static uint8_t buf[200 * 4096];
    struct senfs_attr a;
    struct memdev snap;
    uint64_t f, g, before;
    size_t n;

    start(0);
    memset(buf, 0xC3, sizeof(buf));
    CHECK(senfs_sync(fs) == 0);
    before = free_blocks();
    f = mk(ROOT, "open", SENFS_S_IFREG | 0644);
    CHECK(senfs_write(fs, f, 0, buf, sizeof(buf)) == 0);
    CHECK(senfs_unlink(fs, ROOT, L("open"), SENFS_KEEP_OPEN) == 0);
    CHECK(look(ROOT, "open") == 0 && attr(f).nlink == 0);
    CHECK(senfs_read(fs, f, 4096, got, 4096, &n) == 0 && n == 4096 && got[5] == 0xC3);      /* still readable */
    CHECK(senfs_write(fs, f, 0, "still", 5) == 0);                                          /* and writable */
    CHECK(senfs_link(fs, f, ROOT, L("back")) == SENFS_ERR_NOENT);
    CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "orphan-open", NULL) == 0);

    /* "Crash" now: the image has the orphan. A remount with recover deletes it. */
    memdev_clone(&snap, &m);
    CHECK(senfs_reap(fs, f) == 0 && senfs_getattr(fs, f, &a) == SENFS_ERR_NOENT);
    CHECK(senfs_reap(fs, f) == SENFS_ERR_NOENT);
    settle("orphan-reaped", 0);
    senfs_unmount(fs);
    memdev_free(&m);
    m = snap;
    mount_it(0);                             /* runs senfs_recover */
    CHECK(senfs_getattr(fs, f, &a) == SENFS_ERR_NOENT);
    for (int i = 0; i < 5; i++) CHECK(senfs_sync(fs) == 0);
    CHECK(fs_check(fs, "orphan-recovered", NULL) == 0);

    /* A truncate that was interrupted: size is already small, extents remain, the orphan item says so. */
    g = mk(ROOT, "big", SENFS_S_IFREG | 0644);
    CHECK(senfs_write(fs, g, 0, buf, sizeof(buf)) == 0);
    CHECK(senfs_sync(fs) == 0);
    a.size = 5000;
    CHECK(senfs_setattr(fs, g, SENFS_SET_SIZE, &a) == 0);
    CHECK(attr(g).size == 5000 && attr(g).blocks == 2);
    settle("truncated", 0);
    CHECK(senfs_unlink(fs, ROOT, L("big"), 0) == 0);
    for (int i = 0; i < 6; i++) {
        mk(ROOT, "tick", SENFS_S_IFREG | 0644);                      /* real commits, so pending blocks drain */
        CHECK(senfs_unlink(fs, ROOT, L("tick"), 0) == 0);
        CHECK(senfs_sync(fs) == 0);
    }
    CHECK(free_blocks() + 12 >= before);
    CHECK(fs_check(fs, "orphans-end", NULL) == 0);
    finish();
}

/* Deleting a symlink takes several steps, and a commit can fall between any two of them: every generation
 * written must still pass the checker. Long targets and a small dirty cap make such commits frequent. */
static unsigned unclean;

static void check_generation(void *ctx, uint64_t generation)
{
    (void)ctx;
    (void)generation;
    unclean += fs_check(fs, NULL, NULL) != 0;
}

static void test_symlink_delete(void)
{
    enum { LINKS = 100 };
    static char target[SENFS_SYMLINK_MAX];
    struct senfs_attr init = { .mode = SENFS_S_IFLNK | 0777 };
    struct senfs_mount_opts o = { .cache_bytes = 64 * 4096, .dirty_bytes = 8 * 4096, .now = tick,
                                  .committed = check_generation };
    struct senfs_bdev dev;
    struct senfs_mem mem = test_mem();
    struct senfs_info before, after;
    char name[16];
    uint64_t ino;

    memset(target, 't', sizeof(target));
    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    dev = memdev_bdev(&m);
    test_cache_opts(&o);
    REQUIRE(senfs_mount(&dev, &mem, &o, &fs) == 0);
    REQUIRE(senfs_tx_begin(fs) == 0);
    for (int i = 0; i < LINKS; i++) {
        snprintf(name, sizeof(name), "l%d", i);
        CHECK(senfs_create(fs, ROOT, L(name), &init, target, sizeof(target), &ino) == 0);
    }
    CHECK(senfs_sync(fs) == 0);
    senfs_stat(fs, &before);
    for (int i = 0; i < LINKS; i++) {
        snprintf(name, sizeof(name), "l%d", i * 37 % LINKS);             /* every name once, scattered */
        CHECK(senfs_unlink(fs, ROOT, L(name), 0) == 0);
    }
    CHECK(senfs_sync(fs) == 0);
    senfs_stat(fs, &after);
    CHECK(after.early_commits > before.early_commits);                   /* commits did fall inside deletions */
    CHECK(unclean == 0);
    finish();
}

/* One file beyond 4 GiB, sparse: offsets and sizes are 64-bit all the way. */
static void test_large(void)
{
    static const uint64_t at[] = { 0, 0xFFFF0000ull, 0x100000000ull, 0x123456789ull, 0x1F00000000ull };
    uint64_t f, big = 0x2000000000ull;       /* 128 GiB */
    struct senfs_attr a = { .size = big };
    uint8_t buf[9000];
    size_t n;

    start(0);
    f = mk(ROOT, "huge", SENFS_S_IFREG | 0644);
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        memset(buf, (int)(0x10 + i), sizeof(buf));
        CHECK(senfs_write(fs, f, at[i] + 100, buf, sizeof(buf)) == 0);
    }
    CHECK(attr(f).size == 0x1F00000000ull + 100 + 9000 && attr(f).blocks == 5 * 3);
    CHECK(senfs_setattr(fs, f, SENFS_SET_SIZE, &a) == 0 && attr(f).size == big);
    settle("large", 0);
    f = look(ROOT, "huge");
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        CHECK(senfs_read(fs, f, at[i] + 100, buf, sizeof(buf), &n) == 0 && n == sizeof(buf));
        CHECK(buf[0] == 0x10 + i && buf[8999] == 0x10 + i);
    }
    CHECK(senfs_read(fs, f, 0x180000000ull, buf, 4096, &n) == 0 && n == 4096 && buf[0] == 0 && buf[4095] == 0);
    CHECK(senfs_read(fs, f, big - 10, buf, 4096, &n) == 0 && n == 10);
    a.size = 0x100000000ull + 200;                                   /* cut inside the third piece */
    CHECK(senfs_setattr(fs, f, SENFS_SET_SIZE, &a) == 0 && attr(f).blocks == 2 * 3 + 1);
    CHECK(senfs_read(fs, f, 0x100000000ull + 100, buf, 4096, &n) == 0 && n == 100 && buf[99] == 0x12);
    settle("large-cut", 0);
    CHECK(senfs_unlink(fs, ROOT, L("huge"), 0) == 0);
    settle("large-gone", 0);
    finish();
}

int main(void)
{
    test_names();
    test_rename();
    test_data();
    test_clone();
    test_xattr();
    test_collisions();
    test_orphans();
    test_symlink_delete();
    test_large();
    printf("test_files: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
