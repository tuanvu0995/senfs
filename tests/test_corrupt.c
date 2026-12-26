/* SenFS corruption test. A healthy image with a few dozen generations is damaged in one place per case:
 * a flipped bit, a zeroed block, garbage, two blocks swapped, or a block put back to an older content (a
 * lost write). Mounting, checking and reading the damaged image must never crash or hang (run it under
 * ASan/UBSan), and must end in one of three ways: the mount is refused; the checker reports the damage; or
 * the checker is clean and the content is exactly that of the generation that was mounted (the damage hit
 * nothing that generation uses, or the mount fell back to an older generation). Clean survivors are then
 * mounted read-write and changed.
 *
 * It runs twice: on a key-value image and on an image with files. In the file run the damage is aimed only
 * at metadata (tree nodes, old or current, and superblocks): file data has no checksum yet, so damage to a
 * data block would not be seen by mount or the checker. A third run does exactly that: it damages one data
 * block per case and requires that reading the affected files fails for that block (and only for it), that
 * the data_error hook names the right inode and offset, and that scrub reports every file that uses the
 * block, by a path that leads to it.
 *
 * Usage: test_corrupt [seed [cases]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include "fsmodel.h"
#include "senfs_internal.h"

#define BLOCKS 1024u                         /* 4 MiB image */

static uint64_t hashes[4096];
static bool files;                           /* which of the two runs this is */

static void on_commit(void *ctx, uint64_t gen, uint64_t hash)
{
    (void)ctx;
    REQUIRE(gen < sizeof(hashes) / sizeof(hashes[0]));
    hashes[gen] = hash;
}

static void on_alarm(int sig)
{
    static const char msg[] = "FATAL: test_corrupt timed out (a hang on a damaged image?)\n";

    (void)sig;
    if (write(2, msg, sizeof(msg) - 1) < 0) _exit(3);
    _exit(3);
}

/* Blocks the newest generation uses: its superblock slot and every node of its trees. */
static uint64_t live[BLOCKS];
static size_t live_n;

static void collect(const struct memdev *m, uint64_t addr, uint32_t tree)
{
    const uint8_t *d = m->img + addr * 4096;
    struct senfs_tree sub;
    struct senfs_key k;
    uint64_t caddr, cgen;
    unsigned len;

    REQUIRE(addr < m->blocks && live_n < BLOCKS && senfs_node_sane(d));
    live[live_n++] = addr;
    for (unsigned i = 0; i < senfs_nitems(d); i++) {
        if (senfs_level(d)) {
            senfs_int_get(d, i, &k, &caddr, &cgen);
            collect(m, caddr, tree);
        } else if (tree == SENFS_TREE_ROOT) {
            senfs_rootptr_get(senfs_leaf_val(d, i, &len), &sub);
            senfs_node_key(d, i, &k);
            collect(m, sub.addr, (uint32_t)k.obj);
        }
    }
}

static void collect_live(const struct memdev *m, uint64_t generation)
{
    uint64_t slot = senfs_slot_block(m->blocks / 2, (int)(generation % SENFS_SB_SLOTS));
    const uint8_t *sb = m->img + slot * 4096;

    live_n = 0;
    live[live_n++] = slot;
    collect(m, senfs_get64(sb + SB_ROOT_TREE + RP_ADDR), SENFS_TREE_ROOT);
    collect(m, senfs_get64(sb + SB_FREE_TREE + RP_ADDR), SENFS_TREE_FREE);
    collect(m, senfs_get64(sb + SB_SHARED_TREE + RP_ADDR), SENFS_TREE_SHARED);
}

/* A block number: mostly one the newest generation uses, sometimes a superblock slot or any block. */
static uint64_t pick_block(const struct memdev *m, struct rng *rng)
{
    uint64_t sel = rng_below(rng, 10), b = rng_below(rng, m->blocks);

    if (sel < 6) return live[rng_below(rng, live_n)];
    if (sel < 8) return senfs_slot_block(m->blocks / 2, (int)rng_below(rng, SENFS_SB_SLOTS));
    if (!files) return b;
    /* With files: any block that holds a tree node of some generation, never a data block. */
    for (uint64_t i = 0; i < m->blocks; i++, b = (b + 1) % m->blocks) {
        if (senfs_get32(m->img + b * 4096) == SENFS_NODE_MAGIC) break;
    }
    return b;
}

static const char *const kinds[] = { "bit flip", "zeroed block", "garbage", "swapped blocks", "lost write" };
enum { KINDS = 5 };

static void damage(struct memdev *m, const struct memdev *older, struct rng *rng, int kind)
{
    uint64_t a = pick_block(m, rng), b;
    uint8_t *pa = m->img + a * 4096, tmp[4096];

    switch (kind) {
    case 0:
        for (uint64_t n = 1 + rng_below(rng, 3); n; n--) pa[rng_below(rng, 4096)] ^= (uint8_t)(1u << rng_below(rng, 8));
        break;
    case 1:
        memset(pa, 0, 4096);
        break;
    case 2:
        for (uint64_t off = rng_below(rng, 4096 - 64), i = 0; i < 64; i++) pa[off + i] = (uint8_t)rng_next(rng);
        break;
    case 3:
        b = pick_block(m, rng);
        memcpy(tmp, pa, 4096);
        memcpy(pa, m->img + b * 4096, 4096);
        memcpy(m->img + b * 4096, tmp, 4096);
        break;
    default:
        /* Put back what an older state of the device had there. */
        memcpy(pa, older->img + a * 4096, 4096);
        break;
    }
}

static void run(uint64_t seed, uint64_t cases)
{
    uint64_t refused = 0, detected = 0, unaffected = 0, fell_back = 0, rewritten = 0, newest;
    uint64_t by_kind[KINDS][3] = { { 0 } };
    struct senfs_mount_opts ro = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs_mem mem = test_mem();
    struct memdev good, older, bad;
    struct senfs_bdev dev;
    struct senfs_info info;
    struct workload w;
    struct fswl fw;
    struct senfs *fs = NULL;
    struct rng rng;

    rng_seed(&rng, seed ^ 0xBADB10C);
    memset(hashes, 0, sizeof(hashes));

    /* A healthy image, and a copy from half-way for the lost-write cases. */
    memdev_init(&good, BLOCKS);
    REQUIRE(mkfs_default(&good) == 0);
    dev = memdev_bdev(&good);
    if (files) {
        struct senfs_mount_opts mo = { .committed = fswl_committed, .committed_ctx = &fw };

        fswl_init(&fw, seed);
        fw.on_commit = on_commit;
        fw.max_file = 30000;
        fw.max_nodes = 40;
        REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0);
        REQUIRE(fswl_attach(&fw, fs, false));
        on_commit(NULL, 1, fsm_fs_hash(fs, &(int){ 0 }));
        for (int i = 0; i < 600; i++) {
            fswl_op(&fw);
            if (i % 30 == 29) CHECK(fswl_commit(&fw));
            if (i == 449) memdev_clone(&older, &good);
        }
        CHECK(fswl_commit(&fw));
        senfs_stat(fs, &info);
        newest = info.generation;
        senfs_unmount(fs);
        fswl_free(&fw);
    } else {
        REQUIRE(senfs_mount(&dev, &mem, NULL, &fs) == 0);
        wl_init(&w, fs, seed, 300);
        w.on_commit = on_commit;
        w.max_extent = 3;
        on_commit(NULL, 1, model_hash(&w.model));
        REQUIRE(senfs_tx_begin(fs) == 0);
        for (int i = 0; i < 1200; i++) {
            wl_op(&w);
            if (i % 30 == 29) wl_commit(&w);
            if (i == 899) memdev_clone(&older, &good);
        }
        wl_commit(&w);
        senfs_stat(fs, &info);
        newest = info.generation;
        senfs_unmount(fs);
        wl_free(&w);
    }
    REQUIRE(t_failed == 0);
    collect_live(&good, newest);

    for (uint64_t c = 0; c < cases && !t_failed; c++) {
        int kind = (int)(c % KINDS), err = 0, outcome;
        long errors;
        uint64_t h;

        memdev_clone(&bad, &good);
        damage(&bad, &older, &rng, kind);
        dev = memdev_bdev(&bad);
        if (senfs_mount(&dev, &mem, &ro, &fs)) {
            refused++;
            by_kind[kind][0]++;
            memdev_free(&bad);
            continue;
        }
        senfs_stat(fs, &info);
        errors = fs_check(fs, NULL, NULL);
        /* Reading everything must be safe either way. */
        h = files ? fsm_fs_hash(fs, &err) : fs_hash(fs, NULL, &err);
        if (errors != 0) {
            detected++;
            outcome = 1;
        } else {
            CHECK(err == 0 && h == hashes[info.generation]);
            if (info.generation == newest) unaffected++;
            else fell_back++;
            outcome = 2;
        }
        by_kind[kind][outcome]++;
        senfs_unmount(fs);

        /* Writing to the image: never a crash; on a clean survivor it must simply work. */
        if (!senfs_mount(&dev, &mem, NULL, &fs)) {
            int r = senfs_tx_begin(fs);

            if (!r && files) r = senfs_recover(fs);
            for (int i = 0; !r && i < 12; i++) {
                struct senfs_key k = { 1 + rng_below(&rng, 300), 0x80, rng_below(&rng, 3) };
                uint8_t val[300];

                memset(val, i, sizeof(val));
                if (files) {
                    struct senfs_attr init = { .mode = (i % 3 ? SENFS_S_IFREG : SENFS_S_IFDIR) | 0755 };
                    char name[32];
                    uint64_t ino = 0;

                    snprintf(name, sizeof(name), "after-damage-%d", i);
                    r = senfs_create(fs, SENFS_ROOT_INO, name, strlen(name), &init, NULL, 0, &ino);
                    if (!r && i % 3) r = senfs_write(fs, ino, rng_below(&rng, 9000), val, sizeof(val));
                    continue;
                }
                r = i % 3 == 2 ? senfs_kv_del(fs, &k) : senfs_kv_put(fs, &k, val, (uint32_t)rng_below(&rng, 300));
                if (r == SENFS_ERR_NOENT) r = 0;
            }
            if (!r) r = senfs_tx_commit(fs);
            if (outcome == 2) {
                CHECK(r == 0);
                CHECK(fs_check(fs, "corrupt-rw", NULL) == 0);
                rewritten++;
            }
            senfs_unmount(fs);
        } else {
            CHECK(outcome != 2);
        }
        memdev_free(&bad);
    }

    printf("test_corrupt (%s): seed %llu, %llu cases on an image of %llu generations\n",
           files ? "files" : "key-value", (unsigned long long)seed, (unsigned long long)cases,
           (unsigned long long)newest);
    printf("  %llu mount refused, %llu reported by the checker, %llu harmless (content intact), %llu fell back to "
           "an older generation (content intact); %llu survivors rewritten\n", (unsigned long long)refused,
           (unsigned long long)detected, (unsigned long long)unaffected, (unsigned long long)fell_back,
           (unsigned long long)rewritten);
    for (int k = 0; k < KINDS; k++) {
        printf("  %-15s refused %llu, reported %llu, intact %llu\n", kinds[k], (unsigned long long)by_kind[k][0],
               (unsigned long long)by_kind[k][1], (unsigned long long)by_kind[k][2]);
    }
    memdev_free(&good);
    memdev_free(&older);
    CHECK(t_mem_live == 0);
}

/* ---- damaged data blocks ---- */

struct owner {
    uint64_t block, ino, off;
};

static struct owner *owners;                 /* every (file, offset) that maps a data block, in the good image */
static size_t nowners;
static struct owner seen[64];                /* what the hook or the scrub reported in this case */
static int nseen;
static uint64_t scrub_paths_ok, scrub_node_errors;
static struct senfs *scrub_fs;

static void see(uint64_t ino, uint64_t off, uint64_t block)
{
    if (nseen < 64) seen[nseen++] = (struct owner){ block, ino, off };
}

static void data_hook(void *ctx, uint64_t ino, uint64_t offset, uint64_t block)
{
    (void)ctx;
    see(ino, offset, block);
}

/* Follow a path from the root with lookups. */
static uint64_t resolve(struct senfs *fs, const char *path)
{
    uint64_t ino = SENFS_ROOT_INO;

    while (*path == '/') {
        const char *end = strchr(++path, '/');
        size_t len = end ? (size_t)(end - path) : strlen(path);

        if (!len || senfs_lookup(fs, ino, path, len, &ino)) return 0;
        path += len;
    }
    return ino;
}

static void scrub_hook(void *ctx, const struct senfs_scrub_error *e)
{
    (void)ctx;
    if (e->kind != SENFS_SCRUB_DATA) {
        scrub_node_errors++;
        return;
    }
    see(e->ino, e->offset, e->block);
    if (e->path && resolve(scrub_fs, e->path) == e->ino) scrub_paths_ok++;
}

/* True when `seen` is exactly the owners of `block`. */
static bool seen_is(uint64_t block)
{
    int want = 0;

    for (size_t i = 0; i < nowners; i++) {
        bool found = false;

        if (owners[i].block != block) continue;
        want++;
        for (int k = 0; k < nseen; k++) {
            found = found || (seen[k].block == block && seen[k].ino == owners[i].ino && seen[k].off == owners[i].off);
        }
        if (!found) return false;
    }
    return want == nseen;
}

static bool is_owner(uint64_t block, uint64_t ino, uint64_t off)
{
    for (size_t i = 0; i < nowners; i++) {
        if (owners[i].block == block && owners[i].ino == ino && owners[i].off == off) return true;
    }
    return false;
}

static void run_data(uint64_t seed, uint64_t cases)
{
    struct senfs_mount_opts mo = { .committed = fswl_committed }, ro = { .flags = SENFS_MOUNT_RDONLY,
                                                                         .data_error = data_hook };
    struct senfs_mem mem = test_mem();
    struct senfs_scrub_stats st;
    struct senfs_scrub *scrub;
    struct memdev good, bad;
    struct senfs_bdev dev;
    struct fsmodel model;
    struct fswl fw;
    struct senfs *fs = NULL;
    struct rng rng;
    uint64_t shared_cases = 0, reads_failed = 0, tested = 0;
    static uint8_t blk[4096];
    bool done;

    rng_seed(&rng, seed ^ 0xDA7A);
    memdev_init(&good, 2048);
    REQUIRE(mkfs_default(&good) == 0);
    dev = memdev_bdev(&good);
    fswl_init(&fw, seed);
    fw.max_file = 60000;
    fw.max_nodes = 60;
    mo.committed_ctx = &fw;
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0 && fswl_attach(&fw, fs, false));
    for (int i = 0; i < 700; i++) {
        fswl_op(&fw);
        if (i % 40 == 39) CHECK(fswl_commit(&fw));
    }
    CHECK(fswl_commit(&fw));
    senfs_unmount(fs);
    /* A remount deletes what was unlinked while open, so every data block left belongs to a named file. */
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0 && fswl_attach(&fw, fs, true) && fswl_commit(&fw));
    REQUIRE(fsm_load(fs, &model) && fs_check(fs, "data-good", NULL) == 0);

    /* Who uses which data block. */
    owners = malloc(good.blocks * 8 * sizeof(*owners));
    REQUIRE(owners != NULL);
    nowners = 0;
    for (size_t i = 0; i < model.n; i++) {
        struct fsm_node *n = model.nodes[i];

        for (uint64_t b = 0; ISREG(n) && b * 4096 < n->size; b++) {
            uint64_t phys, run;

            REQUIRE(senfs_map_lookup(fs, n->ino, b, &phys, &run) == 0 && nowners < good.blocks * 8);
            if (phys) owners[nowners++] = (struct owner){ phys, n->ino, b * 4096 };
        }
    }
    /* The undamaged image scrubs clean, in small steps, and the scrub sees every block once per user. */
    REQUIRE(senfs_scrub_start(fs, scrub_hook, NULL, &scrub) == 0);
    scrub_fs = fs;
    nseen = 0;
    for (done = false; !done;) REQUIRE(senfs_scrub_step(scrub, 7, &done) == 0);
    senfs_scrub_stats(scrub, &st);
    CHECK(st.bad_nodes == 0 && st.bad_data == 0 && st.data_blocks == nowners && st.nodes > 4);
    senfs_scrub_end(scrub);
    senfs_unmount(fs);
    fswl_free(&fw);
    REQUIRE(nowners > 50 && t_failed == 0);

    for (uint64_t c = 0; c < cases && !t_failed; c++) {
        uint64_t block = owners[rng_below(&rng, nowners)].block;
        uint8_t *p;

        memdev_clone(&bad, &good);
        p = bad.img + block * 4096;
        if (c % 3 == 0) p[rng_below(&rng, 4096)] ^= (uint8_t)(1u << rng_below(&rng, 8));
        else if (c % 3 == 1) memset(p, 0, 4096);
        else for (int i = 0; i < 4096; i++) p[i] = (uint8_t)rng_next(&rng);
        if (!memcmp(p, good.img + block * 4096, 4096)) {     /* the block was all zero already */
            memdev_free(&bad);
            continue;
        }
        tested++;
        dev = memdev_bdev(&bad);
        REQUIRE(senfs_mount(&dev, &mem, &ro, &fs) == 0);
        CHECK(fs_check(fs, "data-damaged", NULL) == 0);      /* the metadata is fine */

        /* Read everything block by block: only the damaged block fails, for every file that uses it. */
        nseen = 0;
        for (size_t i = 0; i < model.n; i++) {
            struct fsm_node *n = model.nodes[i];

            for (uint64_t off = 0; ISREG(n) && off < n->size; off += 4096) {
                size_t want = n->size - off < 4096 ? (size_t)(n->size - off) : 4096, got = 0;
                int r = senfs_read(fs, n->ino, off, blk, want, &got);

                if (is_owner(block, n->ino, off)) {
                    CHECK(r == SENFS_ERR_IO);
                    reads_failed++;
                } else {
                    CHECK(r == 0 && got == want && memcmp(blk, n->data + off, want) == 0);
                }
            }
        }
        CHECK(seen_is(block));
        if (nseen > 1) shared_cases++;

        /* Scrub finds the same, and names each file by a path that leads to it. */
        nseen = 0;
        scrub_fs = fs;
        scrub_paths_ok = scrub_node_errors = 0;
        REQUIRE(senfs_scrub_start(fs, scrub_hook, NULL, &scrub) == 0);
        for (done = false; !done;) REQUIRE(senfs_scrub_step(scrub, 29, &done) == 0);
        senfs_scrub_stats(scrub, &st);
        CHECK(seen_is(block) && st.bad_data == (uint64_t)nseen && st.bad_nodes == 0 && scrub_node_errors == 0);
        CHECK(scrub_paths_ok == (uint64_t)nseen);
        senfs_scrub_end(scrub);
        senfs_unmount(fs);
        memdev_free(&bad);
    }
    printf("test_corrupt (data blocks): seed %llu, %llu cases on an image with %zu data block uses: every damaged "
           "block failed its reads (%llu reads) and was reported by scrub with a valid path;\n  %llu cases hit a "
           "block shared by clones and were reported for every file\n", (unsigned long long)seed,
           (unsigned long long)tested, nowners, (unsigned long long)reads_failed, (unsigned long long)shared_cases);
    free(owners);
    fsm_free(&model);
    memdev_free(&good);
    CHECK(t_mem_live == 0);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, cases = argc > 2 ? strtoull(argv[2], NULL, 0) : 400;

    signal(SIGALRM, on_alarm);
    alarm(120 + (unsigned)(cases / 10));
    run(seed, cases);
    files = true;
    run(seed, cases);
    run_data(seed, cases / 2);
    printf("test_corrupt: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
