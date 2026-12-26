/* SenFS repair test. A healthy image with files, clones and directories is damaged in one way per case,
 * each way one class that repair claims to mend: an unreadable or wrong free-space tree, an unreadable or
 * wrong shared tree, wrong counters in the superblock, a wrong link count, a wrong directory size, a
 * directory entry that points at no inode, an inode that lost its entry, a missing back reference, an orphan
 * item for no inode, missing checksums. For every case: a report-only run finds the problem and changes
 * nothing; a writing run ends with a clean checker; and every file still has its content (the model),
 * with a file that lost its place found again in /lost+found under its old name.
 *
 * What repair cannot mend must be said, not hidden: a destroyed leaf of the file tree makes it refuse to
 * write and name the inodes that are lost, while all others stay readable; a damaged data block is listed
 * with its file. Finally repair itself is cut by power losses at every flush, and running it again must
 * always finish the job.
 *
 * Usage: test_repair [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsmodel.h"
#include "senfs_internal.h"

#define BLOCKS 2048u                         /* 8 MiB image */
#define ROOT SENFS_ROOT_INO

static struct memdev good;
static struct fsmodel model;                 /* what the good image holds */
static struct senfs_state top;               /* its newest generation: roots and counters */
static uint64_t lost_lo, lost_hi, logged, logged_data;
static bool log_print;

static void log_cb(void *ctx, const char *what, uint64_t a, uint64_t b, const char *name)
{
    (void)ctx;
    logged++;
    if (strstr(what, "inodes in this range are lost")) { lost_lo = a; lost_hi = b; }
    if (strstr(what, "damaged data block") && name && name[0] == '/') logged_data++;
    if (log_print) {
        printf("    %s: %llu %llu %s\n", what, (unsigned long long)a, (unsigned long long)b, name ? name : "");
    }
}

static struct senfs *mount_img(struct memdev *m, uint32_t flags)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();
    struct senfs_mount_opts o = { .flags = flags };
    struct senfs *fs = NULL;

    test_cache_opts(&o);
    return senfs_mount(&dev, &mem, &o, &fs) ? NULL : fs;
}

static int repair(struct memdev *m, bool write, bool checksums, struct senfs_repair_result *res)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();
    struct senfs_repair_opts o = { .write = write, .rebuild_checksums = checksums, .log = log_cb };

    logged = logged_data = 0;
    return senfs_repair(&dev, &mem, &o, res);
}

/* ---- editing the image directly ---- */

static uint8_t *blk(struct memdev *m, uint64_t b) { return m->img + b * 4096; }

static void reseal(uint8_t *node)
{
    senfs_put32(node + NH_CRC, senfs_crc32c(0, node + NH_CRC_START, 4096 - NH_CRC_START));
}

/* The first (or last) leaf of a tree. */
static uint64_t edge_leaf(struct memdev *m, const struct senfs_tree *t, bool last)
{
    uint64_t addr = t->addr, gen;

    while (senfs_level(blk(m, addr))) {
        senfs_int_get(blk(m, addr), last ? senfs_nitems(blk(m, addr)) - 1 : 0, NULL, &addr, &gen);
    }
    return addr;
}

static void garbage(struct memdev *m, uint64_t b, struct rng *rng)
{
    for (int i = 0; i < 4096; i++) blk(m, b)[i] = (uint8_t)rng_next(rng);
}

/* A regular file with one name, and where that name is. */
static struct fsm_node *victim(struct rng *rng, struct fsm_node **dir, char *name)
{
    for (size_t tries = 0; tries < 10000; tries++) {
        struct fsm_node *d = model.nodes[rng_below(rng, model.n)];

        if (!ISDIR(d) || !d->nents) continue;
        for (size_t i = 0; i < d->nents; i++) {
            struct fsm_node *n = fsm_get(&model, d->ents[i].ino);

            if (ISREG(n) && n->nlink == 1 && n->size > 0 && strlen(d->ents[i].name) < 100) {
                snprintf(name, FSM_NAME, "%s", d->ents[i].name);
                *dir = d;
                return n;
            }
        }
    }
    REQUIRE(!"no file with a single name");
    return NULL;
}

/* A device block that holds data of some regular file (files may be sparse: not every one has one). */
static uint64_t some_data_block(struct senfs *fs, struct rng *rng)
{
    size_t start = (size_t)rng_below(rng, model.n);

    for (size_t i = 0; i < model.n; i++) {
        struct fsm_node *n = model.nodes[(start + i) % model.n];

        for (uint64_t b = 0; ISREG(n) && b * 4096 < n->size; b++) {
            uint64_t phys, run;

            REQUIRE(senfs_map_lookup(fs, n->ino, b, &phys, &run) == 0);
            if (phys) return phys;
        }
    }
    REQUIRE(!"no data block");
    return 0;
}

/* ---- comparison ---- */

/* Every file of the model is in the volume with its content; directories hold what they held. `moved`,
 * if set, is an inode that was expected to end up in /lost+found under `name` instead of in `from`. */
static void same_files(struct memdev *m, const char *tag, uint64_t moved, uint64_t from, const char *name)
{
    struct senfs *fs = mount_img(m, SENFS_MOUNT_RDONLY);
    struct fsmodel now;
    struct fsm_node *lf = NULL;

    REQUIRE(fs != NULL);
    CHECK(fs_check(fs, tag, NULL) == 0);
    REQUIRE(fsm_load(fs, &now));
    for (size_t i = 0; i < model.n; i++) {
        struct fsm_node *g = model.nodes[i], *n = fsm_get(&now, g->ino);

        CHECK(n != NULL);
        if (!n) continue;
        CHECK(n->mode == g->mode && n->uid == g->uid && n->gid == g->gid && n->size == g->size);
        if (g->data) CHECK(memcmp(n->data, g->data, g->size) == 0);
        if (!ISDIR(g)) CHECK(n->nlink == g->nlink);
        for (size_t e = 0; e < g->nents; e++) {
            struct fsm_ent *have = fsm_ent_find(n, g->ents[e].name);

            if (g->ino == from && g->ents[e].ino == moved) CHECK(have == NULL);
            else CHECK(have && have->ino == g->ents[e].ino);
        }
        if (g->ino != ROOT) CHECK(n->nents == g->nents - (g->ino == from && moved ? 1 : 0));
    }
    if (moved) {
        struct fsm_ent *e = fsm_ent_find(fsm_get(&now, ROOT), "lost+found");

        CHECK(e != NULL);
        if (e) lf = fsm_get(&now, e->ino);
        CHECK(lf && ISDIR(lf) && fsm_ent_find(lf, name) && fsm_ent_find(lf, name)->ino == moved);
        CHECK(now.n == model.n + 1);
    } else {
        CHECK(now.n == model.n);
    }
    fsm_free(&now);
    senfs_unmount(fs);
}

/* ---- the cases ---- */

enum { FREE_ROOT, SHARED_ROOT, FREE_ITEM, SHARED_COUNT, SB_COUNTERS, LINK_COUNT, DIR_SIZE, DANGLING, NO_ENTRY,
       NO_BACKREF, BAD_ORPHAN, NO_CSUM, COMBINED, CLASSES };
static const char *const class_names[CLASSES] = {
    "unreadable free-space tree", "unreadable shared tree", "wrong free extent", "wrong shared count",
    "wrong superblock counters", "wrong link count", "wrong directory size", "entry without inode",
    "inode without entry", "missing back reference", "orphan item without inode", "missing checksums",
    "several at once",
};

/* Damage `m` (a copy of the good image). For the cases that move a file: which, from where, under what name. */
static void damage(struct memdev *m, int class, struct rng *rng, uint64_t *moved, uint64_t *from, char *name)
{
    struct fsm_node *dir = NULL, *v = victim(rng, &dir, name);
    struct senfs_attr a;
    struct senfs *fs;
    uint8_t *leaf, *sb;
    unsigned len;

    *moved = *from = 0;
    switch (class) {
    case FREE_ROOT: garbage(m, top.trees[SENFS_T_FREE].addr, rng); return;
    case SHARED_ROOT: garbage(m, top.trees[SENFS_T_SHARED].addr, rng); return;
    case FREE_ITEM:                          /* the first free extent claims one block too many */
        leaf = blk(m, edge_leaf(m, &top.trees[SENFS_T_FREE], false));
        senfs_put64((uint8_t *)senfs_leaf_val(leaf, 0, &len), senfs_get64(senfs_leaf_val(leaf, 0, &len)) + 1);
        reseal(leaf);
        return;
    case SHARED_COUNT:
        leaf = blk(m, edge_leaf(m, &top.trees[SENFS_T_SHARED], false));
        REQUIRE(senfs_nitems(leaf) > 0);
        senfs_put32((uint8_t *)senfs_leaf_val(leaf, 0, &len) + 8, senfs_get32(senfs_leaf_val(leaf, 0, &len) + 8) + 1);
        reseal(leaf);
        return;
    case SB_COUNTERS:
        sb = blk(m, senfs_slot_block(m->blocks / 2, (int)(top.generation % SENFS_SB_SLOTS)));
        senfs_put64(sb + SB_FREE_BLOCKS, senfs_get64(sb + SB_FREE_BLOCKS) - 7);
        senfs_put64(sb + SB_READY_BLOCKS, senfs_get64(sb + SB_READY_BLOCKS) - 7);
        senfs_put32(sb + SB_CRC, senfs_crc32c(0, sb + SB_CRC_START, 4096 - SB_CRC_START));
        return;
    default: break;
    }
    /* The rest is damage to items, made with the library's own item functions and committed. */
    REQUIRE((fs = mount_img(m, 0)) != NULL && senfs_tx_begin(fs) == 0);
    if (class == LINK_COUNT || class == COMBINED) {
        REQUIRE(senfs_getattr(fs, v->ino, &a) == 0);
        a.nlink += 2;
        REQUIRE(senfs_inode_put(fs, &a) == 0);
    }
    if (class == DIR_SIZE || class == COMBINED) {
        REQUIRE(senfs_getattr(fs, dir->ino, &a) == 0);
        a.size += 3;
        REQUIRE(senfs_inode_put(fs, &a) == 0);
    }
    if (class == DANGLING) {
        REQUIRE(senfs_dent_change(fs, dir->ino, name, strlen(name), true, 999999, SENFS_S_IFREG) == 0);
        *moved = v->ino;
        *from = dir->ino;
    }
    if (class == NO_ENTRY || class == COMBINED) {
        REQUIRE(senfs_dent_change(fs, dir->ino, name, strlen(name), false, 0, 0) == 0);
        *moved = v->ino;
        *from = dir->ino;
    }
    if (class == NO_BACKREF) REQUIRE(senfs_bref_change(fs, v->ino, dir->ino, name, strlen(name), false) == 0);
    if (class == BAD_ORPHAN || class == COMBINED) REQUIRE(senfs_orphan_add(fs, 888888, SENFS_ORPHAN_DELETE) == 0);
    if (class == NO_CSUM) {
        REQUIRE(senfs_csum_del(fs, some_data_block(fs, rng), 1) == 0);
    }
    fs->tx_changed = true;
    REQUIRE(senfs_tx_commit(fs) == 0);
    senfs_unmount(fs);
    if (class == COMBINED) {
        /* On top of the item damage: the free-space tree of the newest generation is gone. */
        struct senfs *again = mount_img(m, SENFS_MOUNT_RDONLY);
        struct senfs_info info;
        uint64_t root;

        REQUIRE(again != NULL);
        senfs_stat(again, &info);
        root = again->c.trees[SENFS_T_FREE].addr;
        senfs_unmount(again);
        garbage(m, root, rng);
    }
}

static uint64_t repaired[CLASSES], fixes_total;

static void run_class(int class, struct rng *rng)
{
    struct senfs_repair_result res;
    struct memdev m, before;
    uint64_t moved, from;
    char name[FSM_NAME];
    struct senfs *fs;

    memdev_clone(&m, &good);
    damage(&m, class, rng, &moved, &from, name);
    memdev_clone(&before, &m);

    /* The damage is visible: the checker (or the mount, by falling back) notices. */
    fs = mount_img(&m, SENFS_MOUNT_RDONLY);
    if (fs) {
        struct senfs_info info;

        senfs_stat(fs, &info);
        CHECK(fs_check(fs, NULL, NULL) != 0 || info.generation < info.newest_seen);
        senfs_unmount(fs);
    }
    /* Looking does not write. */
    CHECK(repair(&m, false, false, &res) == SENFS_ERR_CORRUPT && !res.wrote && res.problems_before > 0);
    CHECK(memcmp(m.img, before.img, (size_t)BLOCKS * 4096) == 0);

    if (class == NO_CSUM) {
        /* Without being asked, repair does not invent checksums: the problem stays and is reported. */
        CHECK(repair(&m, true, false, &res) == SENFS_ERR_CORRUPT && res.problems_after > 0);
        CHECK(repair(&m, true, true, &res) == 0 && res.problems_after == 0);
    } else {
        CHECK(repair(&m, true, false, &res) == 0 && res.problems_after == 0 && res.wrote);
    }
    CHECK(res.unreadable_nodes == 0 && res.damaged_data == 0);
    fixes_total += res.fixes;
    same_files(&m, class_names[class], moved, from, name);
    /* A second run finds nothing to do. */
    CHECK(repair(&m, false, false, &res) == 0 && res.problems_before == 0);
    repaired[class]++;
    memdev_free(&m);
    memdev_free(&before);
}

/* A destroyed leaf of the file tree: nothing is written, the loss is named, the rest stays readable. */
static void run_unrepairable(struct rng *rng, uint64_t *readable, uint64_t *lost)
{
    static uint8_t buf[70000];
    struct senfs_repair_result res;
    struct memdev m, before;
    struct senfs *fs;

    REQUIRE(top.trees[SENFS_T_FS].level > 0);
    memdev_clone(&m, &good);
    garbage(&m, edge_leaf(&m, &top.trees[SENFS_T_FS], true), rng);
    memdev_clone(&before, &m);
    lost_lo = lost_hi = 0;
    CHECK(repair(&m, true, false, &res) == SENFS_ERR_CORRUPT);
    CHECK(!res.wrote && res.unreadable_nodes == 1 && lost_lo > ROOT && lost_hi >= lost_lo);
    CHECK(memcmp(m.img, before.img, (size_t)BLOCKS * 4096) == 0);
    REQUIRE((fs = mount_img(&m, SENFS_MOUNT_RDONLY)) != NULL);
    for (size_t i = 0; i < model.n; i++) {
        struct fsm_node *g = model.nodes[i];
        struct senfs_attr a;
        size_t got = 0;

        if (g->ino >= lost_lo) {             /* its inode item was in the lost leaf, or might have been */
            (*lost)++;
            continue;
        }
        CHECK(senfs_getattr(fs, g->ino, &a) == 0 && a.mode == g->mode);
        if (ISREG(g) && g->size <= sizeof(buf)) {
            CHECK(senfs_read(fs, g->ino, 0, buf, sizeof(buf), &got) == 0 && got == g->size);
            CHECK(memcmp(buf, g->data, got) == 0);
        }
        (*readable)++;
    }
    senfs_unmount(fs);
    memdev_free(&m);
    memdev_free(&before);
}

/* A damaged data block: listed with its file, nothing else touched. */
static void run_data_damage(struct rng *rng)
{
    struct senfs_repair_result res;
    struct memdev m, before;
    uint64_t phys;
    struct senfs *fs;

    memdev_clone(&m, &good);
    REQUIRE((fs = mount_img(&m, SENFS_MOUNT_RDONLY)) != NULL);
    phys = some_data_block(fs, rng);
    senfs_unmount(fs);
    blk(&m, phys)[17] ^= 0x40;
    memdev_clone(&before, &m);
    CHECK(repair(&m, true, false, &res) == SENFS_ERR_CORRUPT);
    CHECK(res.damaged_data >= 1 && logged_data == res.damaged_data && res.problems_before == 0 && !res.wrote);
    CHECK(memcmp(m.img, before.img, (size_t)BLOCKS * 4096) == 0);
    memdev_free(&m);
    memdev_free(&before);
}

/* Power losses during repair: whatever is on the device then, another run of repair finishes the job. */
static void run_crash(struct rng *rng, uint64_t *images)
{
    struct senfs_repair_opts o = { .write = true, .log = log_cb };
    struct senfs_repair_result res;
    struct senfs_mem mem = test_mem();
    struct senfs_bdev dev;
    struct memdev start, img, variant;
    struct recorder rec;
    uint64_t moved, from;
    char name[FSM_NAME];
    size_t tail = 0;

    memset(&rec, 0, sizeof(rec));
    memdev_clone(&rec.dev, &good);
    damage(&rec.dev, COMBINED, rng, &moved, &from, name);
    memdev_clone(&start, &rec.dev);
    dev = recorder_bdev(&rec);
    REQUIRE(senfs_repair(&dev, &mem, &o, &res) == 0 && res.rebuilt_space && res.fixes > 0);
    same_files(&rec.dev, "repair-recorded", moved, from, name);

    memdev_clone(&img, &start);
    for (size_t i = 0; i <= rec.n && !t_failed; i++) {
        if (i < rec.n && !rec.log[i].flush) continue;
        for (int v = 0; v < 3; v++) {
            if (v && i == tail) break;       /* nothing unflushed to vary */
            memdev_clone(&variant, &img);
            if (v) recorder_apply_tail(&variant, rec.log, tail, i, rng);
            CHECK(repair(&variant, true, false, &res) == 0 && res.problems_after == 0);
            same_files(&variant, "repair-after-crash", moved, from, name);
            memdev_free(&variant);
            (*images)++;
        }
        if (i == rec.n) break;
        for (size_t j = tail; j < i; j++) memcpy(blk(&img, rec.log[j].block), rec.log[j].data, 4096);
        tail = i + 1;
    }
    memdev_free(&img);
    memdev_free(&start);
    recorder_free(&rec);
}

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, readable = 0, lost = 0, images = 0;
    struct senfs_mount_opts mo = { .committed = fswl_committed };
    struct senfs_bdev dev;
    struct senfs_mem mem = test_mem();
    struct senfs *fs = NULL;
    struct fswl fw;
    struct rng rng;

    rng_seed(&rng, seed ^ 0x4E9A14);
    memdev_init(&good, BLOCKS);
    REQUIRE(mkfs_default(&good) == 0);
    dev = memdev_bdev(&good);
    fswl_init(&fw, seed);
    fw.max_file = 40000;
    fw.max_nodes = 90;
    mo.committed_ctx = &fw;
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0 && fswl_attach(&fw, fs, false));
    for (int i = 0; i < 900; i++) {
        fswl_op(&fw);
        if (i % 50 == 49) CHECK(fswl_commit(&fw));
    }
    CHECK(fswl_commit(&fw));
    senfs_unmount(fs);
    REQUIRE(senfs_mount(&dev, &mem, &mo, &fs) == 0 && fswl_attach(&fw, fs, true) && fswl_commit(&fw));
    REQUIRE(fsm_load(fs, &model) && fs_check(fs, "repair-good", NULL) == 0);
    top = fs->c;
    senfs_unmount(fs);
    fswl_free(&fw);
    REQUIRE(t_failed == 0);

    for (int round = 0; round < 3 && !t_failed; round++) {
        for (int class = 0; class < CLASSES && !t_failed; class++) run_class(class, &rng);
    }
    run_unrepairable(&rng, &readable, &lost);
    run_data_damage(&rng);
    if (!t_failed) run_crash(&rng, &images);

    printf("test_repair: seed %llu, image with %zu inodes; %d classes of damage, 3 cases each, all repaired to a "
           "clean check with every file intact (%llu changes to the file tree in total):\n", (unsigned long long)seed,
           model.n, CLASSES, (unsigned long long)fixes_total);
    for (int c = 0; c < CLASSES; c++) {
        printf("  %-28s %llu repaired\n", class_names[c], (unsigned long long)repaired[c]);
    }
    printf("  destroyed file-tree leaf: refused to write, named the lost inodes; %llu other inodes verified readable, "
           "%llu in the lost range\n  damaged data block: listed with its path, nothing written\n  repair cut by "
           "power loss: %llu crash images, each repaired by a second run\n", (unsigned long long)readable,
           (unsigned long long)lost, (unsigned long long)images);
    fsm_free(&model);
    memdev_free(&good);
    CHECK(t_mem_live == 0);
    printf("test_repair: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed ? 1 : 0;
}
