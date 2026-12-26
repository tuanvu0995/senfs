/* SenFS golden image test: an image written by format version 1 code is kept in the repository and must
 * stay readable, clean and writable by every later version of the library.
 *
 * The image holds key-value items in the test tree and a small file tree: directories, files, a sparse
 * file, a symlink, a hard link, an extended attribute and a cloned pair.
 *
 * The image file is sparse: the line "SENFS-SPARSE-1", the block count as a 64-bit little-endian number,
 * then for every block that is not all zero its number (64-bit little-endian) and its 4096 bytes.
 *
 * Usage: test_golden FILE              verify
 *        test_golden --generate FILE   write a new golden image and print the constants to paste below.
 *                                      Only for a new format version: an existing golden file never changes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsmodel.h"

#define BLOCKS 256u                          /* 1 MiB: the smallest volume */
#define HEADER "SENFS-SPARSE-1\n"

/* What golden-v1.simg holds, as printed by --generate. */
#define GOLDEN_GENERATION 9u
#define GOLDEN_ITEMS      73u
#define GOLDEN_HASH       0x8dacf73fb968796dull
#define GOLDEN_FS_HASH    0x9940ea31bb7ce57full            /* fsm_hash of the file tree (little-endian hosts) */
#define GOLDEN_INODES     8u

static void put64(FILE *f, uint64_t v)
{
    for (int i = 0; i < 8; i++) fputc((int)(v >> (8 * i)) & 0xFF, f);
}

static bool get64(FILE *f, uint64_t *v)
{
    *v = 0;
    for (int i = 0; i < 8; i++) {
        int c = fgetc(f);

        if (c == EOF) return false;
        *v |= (uint64_t)c << (8 * i);
    }
    return true;
}

static void save(const struct memdev *m, const char *path)
{
    static const uint8_t zero[4096];
    FILE *f = fopen(path, "wb");

    REQUIRE(f != NULL);
    fputs(HEADER, f);
    put64(f, m->blocks);
    for (uint64_t b = 0; b < m->blocks; b++) {
        if (memcmp(m->img + b * 4096, zero, 4096) == 0) continue;
        put64(f, b);
        fwrite(m->img + b * 4096, 1, 4096, f);
    }
    REQUIRE(fclose(f) == 0);
}

static void load(struct memdev *m, const char *path)
{
    char header[sizeof(HEADER)] = { 0 };
    uint64_t blocks, b;
    FILE *f = fopen(path, "rb");

    if (!f) {
        perror(path);
        exit(2);
    }
    REQUIRE(fread(header, 1, sizeof(HEADER) - 1, f) == sizeof(HEADER) - 1 && strcmp(header, HEADER) == 0);
    REQUIRE(get64(f, &blocks) && blocks == BLOCKS);
    memdev_init(m, blocks);
    while (get64(f, &b)) {
        REQUIRE(b < blocks && fread(m->img + b * 4096, 1, 4096, f) == 4096);
    }
    fclose(f);
}

/* The files of the golden image: directories, files of several shapes, a symlink, a hard link, an extended
 * attribute, and a cloned pair of which one half was changed afterwards. */
static void generate_files(struct senfs *fs)
{
    struct senfs_attr dir = { .mode = SENFS_S_IFDIR | 0755 }, reg = { .mode = SENFS_S_IFREG | 0640, .uid = 1000,
                              .gid = 100 }, lnk = { .mode = SENFS_S_IFLNK | 0777 }, size = { .size = 70000 };
    static uint8_t data[30000];
    uint64_t docs, sub, a, b, hello, sparse, link;

    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 31 + (i >> 7));
    REQUIRE(senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "docs", 4, &dir, NULL, 0, &docs) == 0);
    REQUIRE(senfs_create(fs, docs, "nested", 6, &dir, NULL, 0, &sub) == 0);
    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "hello.txt", 9, &reg, NULL, 0, &hello) == 0);
    REQUIRE(senfs_write(fs, hello, 0, "Hello from SenFS format version 1\n", 34) == 0);
    REQUIRE(senfs_create(fs, docs, "original.bin", 12, &reg, NULL, 0, &a) == 0);
    REQUIRE(senfs_write(fs, a, 0, data, sizeof(data)) == 0);
    REQUIRE(senfs_tx_commit(fs) == 0 && senfs_tx_begin(fs) == 0);
    REQUIRE(senfs_clone_file(fs, a, docs, "clone.bin", 9, &reg, 0, &b) == 0);
    REQUIRE(senfs_write(fs, b, 8192, "changed in the clone only", 25) == 0);
    REQUIRE(senfs_create(fs, sub, "sparse", 6, &reg, NULL, 0, &sparse) == 0);
    REQUIRE(senfs_write(fs, sparse, 50000, data, 5000) == 0);
    REQUIRE(senfs_setattr(fs, sparse, SENFS_SET_SIZE, &size) == 0);
    REQUIRE(senfs_create(fs, SENFS_ROOT_INO, "link", 4, &lnk, "docs/original.bin", 17, &link) == 0);
    REQUIRE(senfs_link(fs, hello, sub, "hello-again", 11) == 0);
    REQUIRE(senfs_xattr_set(fs, hello, "user.note", 9, "golden", 6) == 0);
    REQUIRE(senfs_tx_commit(fs) == 0);
}

/* The fixed history of the golden image: values of every size class, extents, clones (shared blocks),
 * deletes, and enough commits that pending extents of several generations are on disk. */
static void generate(const char *path)
{
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev;
    struct senfs *fs = NULL;
    struct memdev m;
    uint8_t val[SENFS_MAX_VALUE];
    uint64_t got, hash, fs_hash_value;
    struct senfs_info info;
    struct fsmodel tree;
    size_t count;
    int err;

    memdev_init(&m, BLOCKS);
    REQUIRE(mkfs_default(&m) == 0);
    dev = memdev_bdev(&m);
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);
    generate_files(fs);
    for (unsigned round = 0; round < 6; round++) {
        REQUIRE(senfs_tx_begin(fs) == 0);
        for (unsigned i = 0; i < 12; i++) {
            struct senfs_key k = { 100 + round * 12 + i, (uint8_t)(0x80 + i % 2), i % 3 };
            uint32_t len = (round * 131 + i * 89) % (i % 4 == 3 ? 996 : 120);

            for (uint32_t j = 0; j < len; j++) val[j] = (uint8_t)(round * 7 + i * 13 + j);
            REQUIRE(senfs_kv_put(fs, &k, val, len) == 0);
        }
        if (round >= 1) {
            struct senfs_key x = { 10 + round, SENFS_ITEM_EXTENT, 0 }, y = { 50 + round, SENFS_ITEM_EXTENT, 0 };
            struct senfs_key old = { 100 + (round - 1) * 12 + round, (uint8_t)(0x80 + round % 2), round % 3 };

            REQUIRE(senfs_kv_put_extent(fs, &x, 1 + round % 3, &got) == 0);
            if (round % 2) REQUIRE(senfs_kv_clone(fs, &x, &y) == 0);
            REQUIRE(senfs_kv_del(fs, &old) == 0);
            if (round == 5) {
                x.obj = 12;                              /* an extent of round 2, never cloned */
                REQUIRE(senfs_kv_del(fs, &x) == 0);
                y.obj = 53;                              /* one of the two references of round 3 */
                REQUIRE(senfs_kv_del(fs, &y) == 0);
            }
        }
        REQUIRE(senfs_tx_commit(fs) == 0);
    }
    REQUIRE(fs_check(fs, "generate", NULL) == 0);
    hash = fs_hash(fs, &count, &err);
    REQUIRE(err == 0 && fsm_load(fs, &tree));
    fs_hash_value = fsm_hash(&tree);
    senfs_stat(fs, &info);
    senfs_unmount(fs);
    save(&m, path);
    printf("wrote %s\n#define GOLDEN_GENERATION %lluu\n#define GOLDEN_ITEMS      %zuu\n#define GOLDEN_HASH       "
           "0x%llxull\n#define GOLDEN_FS_HASH    0x%llxull\n#define GOLDEN_INODES     %zuu\n", path,
           (unsigned long long)info.generation, count, (unsigned long long)hash, (unsigned long long)fs_hash_value,
           tree.n);
    fsm_free(&tree);
    memdev_free(&m);
}

/* The files: the whole tree by hash, and the telling details by hand. */
static void verify_files(struct senfs *fs)
{
    struct fsmodel tree;
    struct senfs_attr a;
    uint64_t docs = 0, orig = 0, clone = 0, link = 0, sparse = 0, sub = 0, excl = 0;
    char buf[64];
    size_t n;

    CHECK(fsm_load(fs, &tree) && tree.n == GOLDEN_INODES && fsm_hash(&tree) == GOLDEN_FS_HASH);
    fsm_free(&tree);
    CHECK(senfs_lookup(fs, SENFS_ROOT_INO, "docs", 4, &docs) == 0);
    CHECK(senfs_lookup(fs, docs, "original.bin", 12, &orig) == 0);
    CHECK(senfs_lookup(fs, docs, "clone.bin", 9, &clone) == 0);
    CHECK(senfs_getattr(fs, orig, &a) == 0 && a.size == 30000 && a.mode == (SENFS_S_IFREG | 0640) && a.uid == 1000);
    CHECK(senfs_read(fs, clone, 8192, buf, 25, &n) == 0 && n == 25 && !memcmp(buf, "changed in the clone only", 25));
    CHECK(senfs_read(fs, orig, 8192, buf, 25, &n) == 0 && (uint8_t)buf[0] == (uint8_t)(8192 * 31 + (8192 >> 7)));
    CHECK(senfs_exclusive_bytes(fs, orig, &excl) == 0 && excl == 4096);          /* the block the clone replaced */
    CHECK(senfs_lookup(fs, SENFS_ROOT_INO, "link", 4, &link) == 0);
    CHECK(senfs_readlink(fs, link, buf, sizeof(buf), &n) == 0 && n == 17 && !memcmp(buf, "docs/original.bin", 17));
    CHECK(senfs_lookup(fs, docs, "nested", 6, &sub) == 0 && senfs_lookup(fs, sub, "sparse", 6, &sparse) == 0);
    CHECK(senfs_getattr(fs, sparse, &a) == 0 && a.size == 70000 && a.blocks == 2);
    CHECK(senfs_lookup(fs, sub, "hello-again", 11, &link) == 0 && senfs_getattr(fs, link, &a) == 0 && a.nlink == 2);
    CHECK(senfs_xattr_get(fs, link, "user.note", 9, buf, sizeof(buf), &n) == 0 && n == 6 && !memcmp(buf, "golden", 6));
}

int main(int argc, char **argv)
{
    struct senfs_mount_opts ro = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs_mem mem = test_mem();
    struct senfs_check_result res;
    struct senfs_info info;
    struct senfs_bdev dev;
    struct senfs *fs = NULL;
    struct memdev m;
    struct senfs_key k = { 1, 0x80, 0 };
    size_t count = 0;
    uint64_t hash;
    int err;

    if (argc == 3 && !strcmp(argv[1], "--generate")) {
        generate(argv[2]);
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: test_golden FILE | test_golden --generate FILE\n");
        return 2;
    }
    load(&m, argv[1]);
    dev = memdev_bdev(&m);

    /* Read-only: nothing may be written, everything must be there. */
    REQUIRE(senfs_mount(&dev, &mem, &ro, &fs) == 0);
    senfs_stat(fs, &info);
    CHECK(info.generation == GOLDEN_GENERATION && info.total_blocks == BLOCKS);
    CHECK(fs_check(fs, "golden", &res) == 0);
    CHECK(res.shared_blocks > 0 && res.pending_blocks > 0);
    hash = fs_hash(fs, &count, &err);
    CHECK(err == 0 && count == GOLDEN_ITEMS && hash == GOLDEN_HASH);
    verify_files(fs);
    senfs_unmount(fs);
    CHECK(m.writes == 0);

    /* Each of the two generations before it is complete as well. */
    for (uint64_t g = GOLDEN_GENERATION - 2; g < GOLDEN_GENERATION; g++) {
        struct senfs_mount_opts older = { .flags = SENFS_MOUNT_RDONLY, .max_generation = g };

        REQUIRE(senfs_mount(&dev, &mem, &older, &fs) == 0);
        senfs_stat(fs, &info);
        CHECK(info.generation == g && fs_check(fs, "golden-older", NULL) == 0);
        senfs_unmount(fs);
    }

    /* Read-write: today's code continues the old volume. */
    REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);
    for (int i = 0; i < 5; i++) {
        REQUIRE(senfs_tx_begin(fs) == 0);
        k.off = (uint64_t)i;
        CHECK(senfs_kv_put(fs, &k, "golden", 6) == 0);
        CHECK(senfs_tx_commit(fs) == 0);
    }
    REQUIRE(senfs_tx_begin(fs) == 0 && senfs_recover(fs) == 0);
    CHECK(senfs_unlink(fs, SENFS_ROOT_INO, "hello.txt", 9, 0) == 0);
    CHECK(senfs_rename(fs, SENFS_ROOT_INO, "link", 4, SENFS_ROOT_INO, "moved", 5, 0) == 0);
    CHECK(senfs_tx_commit(fs) == 0);
    CHECK(fs_check(fs, "golden-rw", NULL) == 0);
    fs_hash(fs, &count, &err);
    CHECK(err == 0 && count == GOLDEN_ITEMS + 5);
    senfs_unmount(fs);
    memdev_free(&m);
    CHECK(t_mem_live == 0);
    printf("test_golden: %s: generation %u, %u items; %d checks, %d failed\n", argv[1], GOLDEN_GENERATION,
           GOLDEN_ITEMS, t_checks, t_failed);
    return t_failed ? 1 : 0;
}
