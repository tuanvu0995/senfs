/* SenFS repair, first part: choose the generation to start from, walk the trees that hold the truth (root,
 * file, test and checksum tree), and rebuild the free-space tree, the shared tree and the free counters
 * from that walk (docs/senfs-design.md, "Repair").
 *
 * The rebuilt trees are written to blocks that nothing uses, bottom-up, and become current with one new
 * superblock: until that superblock is durable the volume is exactly what it was. Blocks of older
 * generations count as free afterwards (all pending extents are dropped), so a repaired volume cannot fall
 * back past the repair. The second part (repair_fs.c) then works in ordinary transactions. */
#include "senfs_internal.h"

enum { B_DATA = 1, B_AVOID = 2 };            /* bits in flags[] */
#define FREE_PER_LEAF   105u                 /* items per leaf when a tree is built: about three quarters */
#define SHARED_PER_LEAF 82u
#define INT_PER_NODE    98u

struct walk {
    struct senfs *fs;
    struct senfs_repair_ctx *rc;
    uint16_t *refs;                          /* references per block, saturating */
    uint8_t *flags;
    uint8_t *bufs[SENFS_MAX_LEVEL + 1];
    uint8_t *out;                            /* node being built */
    uint64_t unreadable;
    bool quiet;                              /* walking a tree that is being replaced: mark, do not report */
    uint64_t next_addr;                      /* next block for a node being built */
    uint64_t carve_start, carve_len;
};

void senfs_repair_log(struct senfs_repair_ctx *rc, const char *what, uint64_t a, uint64_t b, const char *name)
{
    if (rc->opts->log) rc->opts->log(rc->opts->ctx, what, a, b, name);
}

static void add_refs(struct walk *w, uint64_t start, uint64_t len, uint8_t flag)
{
    for (uint64_t b = start; b < start + len; b++) {
        if (w->refs[b] < UINT16_MAX) w->refs[b]++;
        w->flags[b] |= flag;
    }
}

/* Read a subtree from the device. Every node and every extent it holds is counted; a node that fails is
 * reported with the range of objects it covered. */
static void walk_tree(struct walk *w, const struct senfs_tree *t, uint64_t addr, uint64_t gen, int level,
                      uint64_t lo_obj, uint64_t hi_obj)
{
    struct senfs *fs = w->fs;
    uint8_t *d = w->bufs[level];
    struct senfs_key k, next;
    uint64_t caddr, cgen;
    unsigned n, len;

    if (addr >= fs->total_blocks || senfs_block_reserved(fs->middle, addr) ||
        senfs_dev_read(fs, addr, d) || senfs_node_verify(d, addr, gen, t->id, level)) {
        if (w->quiet) return;
        w->unreadable++;
        senfs_repair_log(w->rc, t->id == SENFS_TREE_FS ? "unreadable node of the file tree (block, first inode)"
                                                       : "unreadable tree node (block, tree)",
                         addr, t->id == SENFS_TREE_FS ? lo_obj : t->id, NULL);
        if (t->id == SENFS_TREE_FS) {
            senfs_repair_log(w->rc, "inodes in this range are lost (first, last)", lo_obj, hi_obj, NULL);
        }
        return;
    }
    if (w->quiet) {
        w->flags[addr] |= B_AVOID;
    } else {
        add_refs(w, addr, 1, 0);
    }
    n = senfs_nitems(d);
    for (unsigned i = 0; i < n; i++) {
        if (level > 0) {
            senfs_int_get(d, i, &k, &caddr, &cgen);
            if (i + 1 < n) senfs_node_key(d, i + 1, &next);
            walk_tree(w, t, caddr, cgen, level - 1, i ? k.obj : lo_obj, i + 1 < n ? next.obj : hi_obj);
            continue;
        }
        const uint8_t *val = senfs_leaf_val(d, i, &len);

        senfs_node_key(d, i, &k);
        if (w->quiet || k.type != SENFS_ITEM_EXTENT || len < 16) continue;
        if (t->id != SENFS_TREE_FS && t->id != SENFS_TREE_TEST) continue;
        caddr = senfs_get64(val);
        cgen = senfs_get64(val + 8);                         /* the length */
        if (cgen && caddr < fs->total_blocks && cgen <= fs->total_blocks - caddr) {
            add_refs(w, caddr, cgen, t->id == SENFS_TREE_FS ? B_DATA : 0);
        }
    }
}

static void walk_root(struct walk *w, int idx, bool quiet)
{
    const struct senfs_tree *t = &w->fs->c.trees[idx];

    if (!t->exists || t->level > SENFS_MAX_LEVEL) return;
    w->quiet = quiet;
    walk_tree(w, t, t->addr, t->gen, t->level, 0, UINT64_MAX);
    w->quiet = false;
}

/* ---- building a tree from sorted items ---- */

static uint64_t nodes_for(uint64_t items, unsigned per_leaf)
{
    uint64_t level = items ? (items + per_leaf - 1) / per_leaf : 1, total = level;

    while (level > 1) {
        level = (level + INT_PER_NODE - 1) / INT_PER_NODE;
        total += level;
    }
    return total;
}

static bool is_free(const struct walk *w, uint64_t b)
{
    return !w->refs[b] && !senfs_block_reserved(w->fs->middle, b) &&
           !(b >= w->carve_start && b - w->carve_start < w->carve_len);
}

/* The next run of blocks from *pos on that is free (count 0) or shared (same count >= 2). False at the end. */
static bool next_run(const struct walk *w, bool shared, uint64_t *pos, uint64_t *start, uint64_t *len, uint32_t *count)
{
    uint64_t total = w->fs->total_blocks, b = *pos;

    while (b < total && (shared ? w->refs[b] < 2 : !is_free(w, b))) b++;
    if (b == total) return false;
    *start = b;
    *count = w->refs[b];
    while (b < total && (shared ? w->refs[b] == *count : is_free(w, b))) b++;
    *len = b - *start;
    *pos = b;
    return true;
}

static uint64_t count_runs(const struct walk *w, bool shared, uint64_t *blocks)
{
    uint64_t pos = 0, start, len, n = 0;
    uint32_t count;

    *blocks = 0;
    while (next_run(w, shared, &pos, &start, &len, &count)) {
        n++;
        *blocks += len;
    }
    return n;
}

static int put_node(struct walk *w)
{
    uint8_t *d = w->out;

    senfs_put32(d + NH_CRC, senfs_crc32c(0, d + NH_CRC_START, SENFS_BLOCK_SIZE - NH_CRC_START));
    return senfs_dev_write(w->fs, senfs_get64(d + NH_ADDR), d);
}

/* Build the free-space tree (shared == false) or the shared tree from the runs in refs[], evenly filled
 * nodes level by level, and describe it in *t. `items` is the number of runs. */
static int build_tree(struct walk *w, bool shared, uint64_t items, struct senfs_tree *t)
{
    struct senfs *fs = w->fs;
    unsigned per_leaf = shared ? SHARED_PER_LEAF : FREE_PER_LEAF, level = 0;
    uint64_t gen = fs->c.generation + 1, count = items ? (items + per_leaf - 1) / per_leaf : 1, pos = 0, made = 0;
    struct senfs_key *keys = senfs_malloc(fs, (size_t)count * sizeof(*keys));
    uint64_t *addrs = senfs_malloc(fs, (size_t)count * sizeof(*addrs));
    uint8_t val[16] = { 0 };
    int r = keys && addrs ? 0 : SENFS_ERR_NOMEM;

    /* Leaves. */
    for (uint64_t i = 0; !r && i < count; i++) {
        uint64_t take = items / count + (i < items % count ? 1 : 0), start, len;
        uint32_t refs;

        senfs_node_init(w->out, w->next_addr, gen, t->id, 0);
        for (uint64_t k = 0; k < take; k++) {
            struct senfs_key key = { 0, shared ? SENFS_ITEM_SHARED : SENFS_ITEM_FREE, 0 };

            next_run(w, shared, &pos, &start, &len, &refs);
            key.off = start;
            senfs_put64(val, len);
            senfs_put32(val + 8, refs);
            senfs_leaf_insert(w->out, (unsigned)k, &key, val, shared ? 16 : 8);
            if (k == 0) keys[i] = key;
        }
        if (!take) keys[i] = (struct senfs_key){ 0, 0, 0 };
        addrs[i] = w->next_addr++;
        r = put_node(w);
        made++;
    }
    /* Internal levels, until one node is left. */
    while (!r && count > 1) {
        uint64_t parents = (count + INT_PER_NODE - 1) / INT_PER_NODE, child = 0;

        level++;
        for (uint64_t i = 0; !r && i < parents; i++) {
            uint64_t take = count / parents + (i < count % parents ? 1 : 0), first = child;

            senfs_node_init(w->out, w->next_addr, gen, t->id, level);
            for (uint64_t k = 0; k < take; k++, child++) {
                senfs_int_insert(w->out, (unsigned)k, &keys[child], addrs[child], gen);
            }
            keys[i] = keys[first];
            addrs[i] = w->next_addr++;
            r = put_node(w);
            made++;
        }
        count = parents;
    }
    if (!r) {
        t->exists = true;
        t->addr = addrs[0];
        t->mirror = 0;
        t->gen = gen;
        t->level = (uint8_t)level;
        t->nodes = made;
    }
    senfs_mfree(fs, keys);
    senfs_mfree(fs, addrs);
    return r;
}

/* Choose where the new nodes go: the end of the longest run of blocks that nothing uses and that no node
 * of the trees being replaced occupies. Taking the end of a run does not change the number of free runs
 * (unless the run is cut by a block to avoid, which the recount below handles). */
static int carve(struct walk *w, uint64_t extra_nodes, uint64_t *free_runs, uint64_t *shared_runs)
{
    uint64_t total = w->fs->total_blocks, best = 0, best_len = 0, run = 0, blocks, need = 0;

    for (uint64_t b = 0; b <= total; b++) {
        if (b < total && is_free(w, b) && !(w->flags[b] & B_AVOID)) {
            run++;
            continue;
        }
        if (run > best_len) {
            best_len = run;
            best = b - run;
        }
        run = 0;
    }
    *shared_runs = count_runs(w, true, &blocks);
    /* The size depends on the number of free runs, which depends on the carving by at most one. */
    for (int attempt = 0; attempt < 4; attempt++) {
        uint64_t guess = need ? need : nodes_for(count_runs(w, false, &blocks) + 1, FREE_PER_LEAF) +
                                       nodes_for(*shared_runs, SHARED_PER_LEAF) + extra_nodes;

        if (guess >= best_len) return SENFS_ERR_NOSPC;
        w->carve_start = best + best_len - guess;
        w->carve_len = guess;
        *free_runs = count_runs(w, false, &blocks);
        need = nodes_for(*free_runs, FREE_PER_LEAF) + nodes_for(*shared_runs, SHARED_PER_LEAF) + extra_nodes;
        if (need == guess) return 0;
    }
    return SENFS_ERR_NOSPC;
}

/* Walk, and if asked and possible, rebuild. `fs` is a repair mount. */
static int rebuild(struct senfs *fs, struct senfs_repair_ctx *rc, bool write)
{
    bool drop_csum = rc->opts->rebuild_checksums && fs->c.trees[SENFS_T_CSUM].exists;
    uint64_t free_runs = 0, shared_runs = 0, free_blocks = 0;
    struct senfs_state st = fs->c;
    struct walk w;
    int r = 0;

    memset(&w, 0, sizeof(w));
    w.fs = fs;
    w.rc = rc;
    w.refs = senfs_malloc(fs, (size_t)fs->total_blocks * sizeof(uint16_t));
    w.flags = senfs_malloc(fs, (size_t)fs->total_blocks);
    w.out = senfs_malloc(fs, SENFS_BLOCK_SIZE);
    if (!w.refs || !w.flags || !w.out) r = SENFS_ERR_NOMEM;
    for (int i = 0; !r && i <= SENFS_MAX_LEVEL; i++) {
        w.bufs[i] = senfs_malloc(fs, SENFS_BLOCK_SIZE);
        if (!w.bufs[i]) r = SENFS_ERR_NOMEM;
    }
    if (!r) {
        memset(w.refs, 0, (size_t)fs->total_blocks * sizeof(uint16_t));
        memset(w.flags, 0, (size_t)fs->total_blocks);
        walk_root(&w, SENFS_T_ROOT, false);
        walk_root(&w, SENFS_T_FS, false);
        walk_root(&w, SENFS_T_TEST, false);
        walk_root(&w, SENFS_T_CSUM, drop_csum);
        /* What can still be read of the trees being replaced is not overwritten before the switch. */
        walk_root(&w, SENFS_T_FREE, true);
        walk_root(&w, SENFS_T_SHARED, true);
        rc->res->unreadable_nodes = w.unreadable;
        if (w.unreadable) r = SENFS_ERR_CORRUPT;
    }
    if (!r && write) r = carve(&w, drop_csum ? 1 : 0, &free_runs, &shared_runs);
    if (!r && write) {
        w.next_addr = w.carve_start;
        r = build_tree(&w, false, free_runs, &st.trees[SENFS_T_FREE]);
        if (!r) r = build_tree(&w, true, shared_runs, &st.trees[SENFS_T_SHARED]);
        if (!r && drop_csum) {
            struct senfs_tree *ct = &st.trees[SENFS_T_CSUM];

            senfs_node_init(w.out, w.next_addr, fs->c.generation + 1, SENFS_TREE_CSUM, 0);
            ct->addr = w.next_addr++;
            ct->gen = fs->c.generation + 1;
            ct->level = 0;
            ct->nodes = 1;
            r = put_node(&w);
        }
        if (!r && w.next_addr != w.carve_start + w.carve_len) r = SENFS_ERR_CORRUPT;
        count_runs(&w, false, &free_blocks);
        st.generation = fs->c.generation + 1;
        st.free_blocks = st.ready_blocks = free_blocks;
        st.pending_items = 0;
        if (!r) r = senfs_dev_flush(fs);
        if (!r) {
            senfs_sb_encode(w.out, &st, fs->total_blocks, fs->grown ? fs->middle : 0, fs->uuid, fs->label);
            r = senfs_dev_write(fs, senfs_slot_block(fs->middle, (int)(st.generation % SENFS_SB_SLOTS)), w.out);
            if (!r) r = senfs_dev_flush(fs);
        }
        if (!r) rc->res->rebuilt_space = rc->res->wrote = true;
    }
    senfs_mfree(fs, w.refs);
    senfs_mfree(fs, w.flags);
    senfs_mfree(fs, w.out);
    for (int i = 0; i <= SENFS_MAX_LEVEL; i++) senfs_mfree(fs, w.bufs[i]);
    return r;
}

/* ---- the whole repair ---- */

static void check_report(void *ctx, const char *what, uint64_t a, uint64_t b)
{
    senfs_repair_log(ctx, what, a, b, NULL);
}

static int count_problems(struct senfs *fs, struct senfs_repair_ctx *rc, bool report, uint64_t *problems)
{
    struct senfs_check_opts co = { report ? check_report : NULL, rc, 50 };
    struct senfs_check_result cr;
    int r = senfs_check(fs, &co, &cr);

    *problems = cr.errors;
    return r == SENFS_ERR_CORRUPT ? 0 : r;
}

/* Data blocks that fail their checksum cannot be restored; they are listed with the files they belong to. */
static void scrub_report(void *ctx, const struct senfs_scrub_error *e)
{
    struct senfs_repair_ctx *rc = ctx;

    if (e->kind != SENFS_SCRUB_DATA) return;                 /* nodes were judged by the checker */
    rc->res->damaged_data++;
    senfs_repair_log(rc, "damaged data block, not repairable (inode, offset)", e->ino, e->offset, e->path);
}

static int list_damaged_data(struct senfs *fs, struct senfs_repair_ctx *rc)
{
    struct senfs_scrub *s;
    bool done = false;
    int r = senfs_scrub_start(fs, scrub_report, rc, &s);

    if (r) return r;
    rc->res->damaged_data = 0;
    while (!r && !done) r = senfs_scrub_step(s, 4096, &done);
    senfs_scrub_end(s);
    return r;
}

static int repair_volume(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_repair_opts *opts,
                 struct senfs_repair_result *res)
{
    struct senfs_mount_opts mo = { .flags = SENFS_MOUNT_RDONLY | SENFS_MOUNT_SCAN, .max_generation = opts->generation,
                                   .now = opts->now, .now_ctx = opts->now_ctx };
    struct senfs_repair_result local;
    struct senfs_repair_ctx rc = { opts, res ? res : &local };
    struct senfs *fs = NULL;
    uint64_t newest = 0;
    bool plain, trouble = false;             /* trouble: a read error, not damage, decided what was found */
    int r;

    res = rc.res;
    memset(res, 0, sizeof(*res));

    /* 1. Look. An ordinary read-only mount falls back to an older generation when the free-space or shared
     * tree of a newer one is damaged; those are exactly the trees repair can rebuild, so a mount that does
     * not need them is tried as well and the newer generation wins. */
    r = senfs_mount(dev, mem, &mo, &fs);
    plain = r == 0;
    if (plain) {
        res->generation = fs->c.generation;
        newest = fs->newest_seen;
        trouble = fs->root_trouble || (fs->slot_trouble && !opts->generation);
        senfs_unmount(fs);
    }
    if (!plain || (res->generation < newest && !opts->generation)) {
        mo.flags |= SENFS_MOUNT_REPAIR | (opts->rebuild_checksums ? SENFS_MOUNT_REPAIR_CSUM : 0);
        r = senfs_mount(dev, mem, &mo, &fs);
        if (r && !plain) return r;
        if (!r) {
            if (!plain || fs->c.generation > res->generation) {
                res->generation = fs->c.generation;
                plain = false;
            }
            trouble = trouble || fs->root_trouble || (fs->slot_trouble && !opts->generation);
            senfs_unmount(fs);
        }
        mo.flags = SENFS_MOUNT_RDONLY | SENFS_MOUNT_SCAN;
    }
    if (plain) {
        r = senfs_mount(dev, mem, &mo, &fs);
        if (!r) {
            r = count_problems(fs, &rc, true, &res->problems_before);
            if (!r && !res->problems_before && !opts->rebuild_checksums) r = list_damaged_data(fs, &rc);
            senfs_unmount(fs);
        }
        if (r) return r;
        if (!res->problems_before && !opts->rebuild_checksums && !opts->generation) {
            return res->damaged_data ? SENFS_ERR_CORRUPT : 0;        /* nothing that repair can change */
        }
    } else {
        res->problems_before = 1;
        senfs_repair_log(&rc, "the free-space or shared tree of this generation cannot be read (generation)",
                         res->generation, 0, NULL);
    }

    /* Writing gives up everything newer than the generation chosen above. If a read error had a part in that
     * choice, the newest state may be fine: try again later rather than write now. */
    if (opts->write && trouble) return SENFS_ERR_IO;

    /* 2. Walk and rebuild on a repair mount of exactly that generation. A writing mount of a chosen
     * generation also retires the slots of newer ones. */
    mo.flags = SENFS_MOUNT_SCAN | SENFS_MOUNT_EXACT | SENFS_MOUNT_REPAIR | (opts->rebuild_checksums ? SENFS_MOUNT_REPAIR_CSUM : 0) |
               (opts->write ? 0 : SENFS_MOUNT_RDONLY);
    mo.max_generation = res->generation;
    r = senfs_mount(dev, mem, &mo, &fs);
    if (r) return r;
    r = rebuild(fs, &rc, opts->write);
    senfs_unmount(fs);
    if (r == SENFS_ERR_CORRUPT || !opts->write) {
        res->problems_after = res->problems_before + res->unreadable_nodes;
        if (!res->problems_after) res->problems_after = 1;
        return r ? r : SENFS_ERR_CORRUPT;                    /* cannot or may not write */
    }
    if (r) return r;

    /* 3. The file tree, in ordinary transactions on an ordinary mount; then the verdict. */
    mo.flags = SENFS_MOUNT_SCAN;
    mo.max_generation = 0;
    r = senfs_mount(dev, mem, &mo, &fs);
    if (r) return r;
    r = senfs_tx_begin(fs);
    if (!r) r = senfs_repair_files(fs, &rc);
    if (!r) r = senfs_tx_commit(fs);
    if (!r) r = senfs_tx_begin(fs);
    if (!r) r = senfs_recover(fs);
    if (!r) r = senfs_tx_commit(fs);
    if (!r) r = count_problems(fs, &rc, true, &res->problems_after);
    if (!r) r = list_damaged_data(fs, &rc);
    senfs_unmount(fs);
    if (r) return r;
    return res->problems_after || res->damaged_data ? SENFS_ERR_CORRUPT : 0;
}

/* Whether only the middle group of superblocks is left, so that no ordinary mount finds the volume. */
static int start_group_lost(const struct senfs_bdev *dev, const struct senfs_mem *mem, bool *lost)
{
    struct senfs_mount_opts mo = { .flags = SENFS_MOUNT_RDONLY | SENFS_MOUNT_SCAN, .cache_bytes = 1 };
    struct senfs *fs;
    int r = senfs_mount(dev, mem, &mo, &fs);

    *lost = !r && fs->scanned;
    if (!r) senfs_unmount(fs);
    return r;
}

/* Write new generations until every superblock slot, those of the start group included, is current. */
static int write_all_slots(const struct senfs_bdev *dev, const struct senfs_mem *mem, int64_t (*now)(void *),
                           void *now_ctx)
{
    struct senfs_mount_opts mo = { .flags = SENFS_MOUNT_SCAN, .now = now, .now_ctx = now_ctx };
    struct senfs *fs;
    int r = senfs_mount(dev, mem, &mo, &fs);

    if (r) return r;
    r = senfs_tx_begin(fs);
    for (int i = 0; !r && i < SENFS_SB_SLOTS; i++) r = senfs_tx_rewrite(fs);
    senfs_unmount(fs);
    return r;
}

int senfs_repair(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_repair_opts *opts,
                 struct senfs_repair_result *res)
{
    struct senfs_repair_result local;
    struct senfs_repair_ctx rc = { opts, res ? res : &local };
    bool lost = false;
    int r;

    /* A grown volume whose first superblocks are gone: its middle group has to be searched for, and the
     * first ones written again. A device that is not found that way either is left to what follows. */
    r = start_group_lost(dev, mem, &lost);
    if (r == SENFS_ERR_NOMEM || r == SENFS_ERR_NODEV) return r;
    r = repair_volume(dev, mem, opts, rc.res);
    if (!lost || (r && r != SENFS_ERR_CORRUPT)) return r;
    senfs_repair_log(&rc, "no superblock at the start of the device: found in the middle group", 0, 0, NULL);
    rc.res->problems_before++;
    if (!opts->write) return SENFS_ERR_CORRUPT;
    int w = write_all_slots(dev, mem, opts->now, opts->now_ctx);
    return w ? w : r;
}
