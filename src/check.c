/* SenFS checker: verifies a committed state against docs/senfs-format.md section 9.
 *
 * It reads every node from the device (the cache is not trusted), walks all trees from all roots, counts
 * the references to every block, and compares the result with the free-space tree, the shared tree and the
 * counters in the superblock. Memory: three bytes per block of the volume plus one block per tree level,
 * from the mount's memory hooks. Read-only. */
#include "senfs_internal.h"

enum { ST_FREE = 1, ST_PENDING = 2, ST_DATA = 0x20, ST_CSUM = 0x40, ST_SHARED = 0x80 };    /* bits in state[] */

struct ck {
    struct senfs *fs;
    const struct senfs_check_opts *opts;
    struct senfs_check_result *res;
    uint16_t *refs;                          /* references found per block, saturating */
    uint8_t *state;                          /* what the free-space and shared trees say per block */
    uint8_t *bufs[SENFS_MAX_LEVEL + 1];      /* one node per level of the walk */
    uint64_t max_reports;
    uint64_t tree_nodes;                     /* nodes in the tree being walked */
    uint64_t free_blocks, pending_blocks, pending_items;
    uint64_t prev_end;                       /* end of the previous free or shared extent */
    uint32_t prev_count;
    bool items_only;                         /* second walk of the shared tree: compare counts only */
    struct senfs_tree listed[2];             /* roots found in the root tree: file tree, test tree */
    struct senfs_fsck *fsck;                 /* set while the file tree is walked */
};

static void bad(struct ck *ck, const char *what, uint64_t a, uint64_t b);
static void bad_cb(void *ctx, const char *what, uint64_t a, uint64_t b) { bad(ctx, what, a, b); }

static void bad(struct ck *ck, const char *what, uint64_t a, uint64_t b)
{
    if (ck->res->errors++ < ck->max_reports && ck->opts && ck->opts->report) {
        ck->opts->report(ck->opts->ctx, what, a, b);
    }
}

static bool range_ok(const struct ck *ck, uint64_t start, uint64_t len)
{
    return len > 0 && start < ck->fs->total_blocks && len <= ck->fs->total_blocks - start;
}

static void add_refs(struct ck *ck, uint64_t start, uint64_t len)
{
    for (uint64_t b = start; b < start + len; b++) {
        if (ck->refs[b] < UINT16_MAX) ck->refs[b]++;
    }
}

static void item_root(struct ck *ck, const struct senfs_key *k, const uint8_t *val, unsigned len)
{
    int idx = k->obj == SENFS_TREE_FS ? 0 : k->obj == SENFS_TREE_TEST ? 1 : -1;

    if (k->type != SENFS_ITEM_ROOT || k->off != 0 || len != SENFS_ROOT_PTR_SIZE || idx < 0) {
        bad(ck, "unexpected item in the root tree (object, type)", k->obj, k->type);
        return;
    }
    senfs_rootptr_get(val, &ck->listed[idx]);
    ck->listed[idx].id = (uint32_t)k->obj;
}

static void item_free(struct ck *ck, const struct senfs_key *k, const uint8_t *val, unsigned len)
{
    uint64_t gen = ck->fs->c.generation, start, n;
    bool pending = k->type == SENFS_ITEM_PENDING;

    if (k->type == SENFS_ITEM_FREE && k->obj == 0 && len == 8) {
        start = k->off;
        n = senfs_get64(val);
    } else if (pending && len == 16 && k->obj >= 1 && k->obj <= gen && k->obj + 2 >= gen) {
        start = senfs_get64(val);
        n = senfs_get64(val + 8);
    } else {
        bad(ck, "malformed item in the free-space tree (object, type)", k->obj, k->type);
        return;
    }
    if (!range_ok(ck, start, n)) {
        bad(ck, "free or pending extent outside the volume (start, length)", start, n);
        return;
    }
    if (!pending) {
        if (start <= ck->prev_end && ck->prev_end) bad(ck, "free extents overlap or touch (start)", start, 0);
        ck->prev_end = start + n;
        ck->free_blocks += n;
    } else {
        ck->pending_blocks += n;
        ck->pending_items++;
    }
    for (uint64_t b = start; b < start + n; b++) {
        if (ck->state[b]) bad(ck, "block is in two free or pending extents", b, 0);
        ck->state[b] |= pending ? ST_PENDING : ST_FREE;
    }
}

static void item_shared(struct ck *ck, const struct senfs_key *k, const uint8_t *val, unsigned len)
{
    uint64_t start = k->off, n = len == 16 ? senfs_get64(val) : 0;
    uint32_t count = len == 16 ? senfs_get32(val + 8) : 0;

    if (k->obj != 0 || k->type != SENFS_ITEM_SHARED || count < 2 || !range_ok(ck, start, n)) {
        if (!ck->items_only) bad(ck, "malformed item in the shared tree (start, count)", start, count);
        return;
    }
    if (!ck->items_only) {
        if (start < ck->prev_end) bad(ck, "shared extents overlap (start)", start, 0);
        if (start == ck->prev_end && count == ck->prev_count) {
            bad(ck, "shared extents with the same count touch (start)", start, count);
        }
        ck->prev_end = start + n;
        ck->prev_count = count;
        return;
    }
    for (uint64_t b = start; b < start + n; b++) {
        if (ck->refs[b] != count) bad(ck, "shared tree count differs from references found (block, found)", b,
                                      ck->refs[b]);
        ck->state[b] |= ST_SHARED;
    }
}

/* Checksum items: well-formed, not overlapping, merged where they fit; marks the blocks they cover. */
static void item_csum(struct ck *ck, const struct senfs_key *k, const uint8_t *val, unsigned len)
{
    uint64_t start = k->off, n = len / 4;

    (void)val;
    if (k->obj != 0 || k->type != SENFS_ITEM_CSUM || !len || len % 4 || n > SENFS_CSUM_PER_ITEM ||
        !range_ok(ck, start, n)) {
        bad(ck, "malformed item in the checksum tree (block, bytes)", start, len);
        return;
    }
    if (start < ck->prev_end) bad(ck, "checksum items overlap (block)", start, 0);
    if (start == ck->prev_end && ck->prev_count + n <= SENFS_CSUM_PER_ITEM && ck->prev_end) {
        bad(ck, "checksum items that touch are not merged (block)", start, n);
    }
    ck->prev_end = start + n;
    ck->prev_count = (uint32_t)n;
    for (uint64_t b = start; b < start + n; b++) ck->state[b] |= ST_CSUM;
}

static void item_file(struct ck *ck, const struct senfs_key *k, const uint8_t *val, unsigned len, bool data)
{
    uint64_t start, n;

    if (k->type != SENFS_ITEM_EXTENT) return;
    start = len >= 16 ? senfs_get64(val) : 0;
    n = len >= 16 ? senfs_get64(val + 8) : 0;
    if (!range_ok(ck, start, n)) {
        bad(ck, "extent item outside the volume (start, length)", start, n);
        return;
    }
    add_refs(ck, start, n);
    for (uint64_t b = start; data && b < start + n; b++) ck->state[b] |= ST_DATA;
}

static void walk(struct ck *ck, const struct senfs_tree *t, uint64_t addr, uint64_t gen, int level,
                 const struct senfs_key *lo, const struct senfs_key *hi, bool is_root)
{
    struct senfs *fs = ck->fs;
    uint8_t *d = ck->bufs[level];
    struct senfs_key k, next;
    unsigned n, len;
    uint64_t caddr, cgen;

    if (addr >= fs->total_blocks || senfs_block_reserved(fs->middle, addr)) {
        if (!ck->items_only) bad(ck, "node pointer outside the usable area (address)", addr, 0);
        return;
    }
    if (senfs_dev_read(fs, addr, d)) {
        if (!ck->items_only) bad(ck, "cannot read node (address)", addr, 0);
        return;
    }
    if (senfs_node_verify(d, addr, gen, t->id, level)) {
        if (!ck->items_only) bad(ck, "node fails verification (address, expected generation)", addr, gen);
        return;
    }
    n = senfs_nitems(d);
    if (!ck->items_only) {
        add_refs(ck, addr, 1);
        ck->tree_nodes++;
        ck->res->nodes++;
        /* hi == NULL: nothing lies to the right, this is the last node of its level. */
        if (level > 0 ? n < (is_root ? 2u : SENFS_INT_MIN)
                      : (!is_root && (hi ? senfs_leaf_used(d) < SENFS_LEAF_MIN : n == 0))) {
            bad(ck, "node is under-full (address, entries)", addr, n);
        }
        if (n) {
            senfs_node_key(d, 0, &k);
            if (lo && senfs_key_cmp(&k, lo) < 0) bad(ck, "key below the parent's bound (address)", addr, 0);
            senfs_node_key(d, n - 1, &k);
            if (hi && senfs_key_cmp(&k, hi) >= 0) bad(ck, "key above the parent's bound (address)", addr, 0);
        }
    }
    for (unsigned i = 0; i < n; i++) {
        if (level > 0) {
            senfs_int_get(d, i, &k, &caddr, &cgen);
            if (senfs_int_mirror(d, i) && !ck->items_only) {
                bad(ck, "mirror address without the feature (node, entry)", addr, i);
            }
            if (i + 1 < n) senfs_node_key(d, i + 1, &next);
            walk(ck, t, caddr, cgen, level - 1, &k, i + 1 < n ? &next : hi, false);
            continue;
        }
        const uint8_t *val = senfs_leaf_val(d, i, &len);

        senfs_node_key(d, i, &k);
        if (!ck->items_only) ck->res->items++;
        if (t->id == SENFS_TREE_SHARED) item_shared(ck, &k, val, len);
        else if (ck->items_only) continue;
        else if (t->id == SENFS_TREE_ROOT) item_root(ck, &k, val, len);
        else if (t->id == SENFS_TREE_FREE) item_free(ck, &k, val, len);
        else if (t->id == SENFS_TREE_CSUM) item_csum(ck, &k, val, len);
        else {
            item_file(ck, &k, val, len, t->id == SENFS_TREE_FS);
            if (ck->fsck) senfs_fsck_item(ck->fsck, &k, val, len);
        }
    }
}

static void walk_tree(struct ck *ck, const struct senfs_tree *t)
{
    if (!t->exists) return;
    ck->tree_nodes = 0;
    ck->prev_end = 0;
    ck->prev_count = 0;
    if (t->level > SENFS_MAX_LEVEL) {
        bad(ck, "root level too high (tree, level)", t->id, t->level);
        return;
    }
    if (t->mirror && !ck->items_only) bad(ck, "mirror address without the feature (tree)", t->id, t->mirror);
    walk(ck, t, t->addr, t->gen, t->level, NULL, NULL, true);
    if (!ck->items_only && ck->tree_nodes != t->nodes) {
        bad(ck, "node count in the root pointer is wrong (tree, found)", t->id, ck->tree_nodes);
    }
}

static void sweep(struct ck *ck)
{
    struct senfs *fs = ck->fs;

    for (uint64_t b = 0; b < fs->total_blocks; b++) {
        unsigned refs = ck->refs[b], st = ck->state[b];
        bool listed = (st & (ST_FREE | ST_PENDING)) != 0;

        if (senfs_block_reserved(fs->middle, b)) {
            if (refs || st) bad(ck, "reserved block is in use or listed as free (block)", b, refs);
            continue;
        }
        if (!refs && !listed) bad(ck, "block is neither referenced nor free (block)", b, 0);
        if (refs && listed) bad(ck, "referenced block is listed as free (block, refs)", b, refs);
        if (refs >= 2 && !(st & ST_SHARED)) bad(ck, "block with several references is not shared (block)", b, refs);
        if (refs) ck->res->referenced_blocks++;
        if (refs >= 2) ck->res->shared_blocks++;
        if (fs->c.trees[SENFS_T_CSUM].exists && ((st & ST_DATA) != 0) != ((st & ST_CSUM) != 0)) {
            bad(ck, st & ST_DATA ? "data block without a checksum (block)"
                                 : "checksum for a block that holds no file data (block)", b, 0);
        }
    }
    ck->res->free_blocks = ck->free_blocks;
    ck->res->pending_blocks = ck->pending_blocks;
    if (ck->free_blocks != fs->c.ready_blocks) {
        bad(ck, "ready_blocks is wrong (found, stored)", ck->free_blocks, fs->c.ready_blocks);
    }
    if (ck->free_blocks + ck->pending_blocks != fs->c.free_blocks) {
        bad(ck, "free_blocks is wrong (found, stored)", ck->free_blocks + ck->pending_blocks, fs->c.free_blocks);
    }
    if (ck->pending_items != fs->c.pending_items) {
        bad(ck, "pending_items is wrong (found, stored)", ck->pending_items, fs->c.pending_items);
    }
}

int senfs_check(struct senfs *fs, const struct senfs_check_opts *opts, struct senfs_check_result *res)
{
    struct senfs_check_result local;
    struct ck ck;
    int r = 0;

    if (fs->tx_open && fs->tx_changed) return SENFS_ERR_BUSY;
    if (!res) res = &local;
    memset(res, 0, sizeof(*res));
    memset(&ck, 0, sizeof(ck));
    ck.fs = fs;
    ck.opts = opts;
    ck.res = res;
    ck.max_reports = opts && opts->max_reports ? opts->max_reports : 100;
    ck.refs = senfs_malloc(fs, (size_t)fs->total_blocks * sizeof(uint16_t));
    ck.state = senfs_malloc(fs, (size_t)fs->total_blocks);
    if (!ck.refs || !ck.state) r = SENFS_ERR_NOMEM;
    for (int i = 0; !r && i <= SENFS_MAX_LEVEL; i++) {
        ck.bufs[i] = senfs_malloc(fs, SENFS_BLOCK_SIZE);
        if (!ck.bufs[i]) r = SENFS_ERR_NOMEM;
    }
    if (!r) {
        memset(ck.refs, 0, (size_t)fs->total_blocks * sizeof(uint16_t));
        memset(ck.state, 0, (size_t)fs->total_blocks);
        walk_tree(&ck, &fs->c.trees[SENFS_T_ROOT]);
        walk_tree(&ck, &fs->c.trees[SENFS_T_FREE]);
        if (!ck.listed[0].exists) bad(&ck, "the root tree does not list the file tree", SENFS_TREE_FS, 0);
        if (ck.listed[0].exists) r = senfs_fsck_begin(fs, &ck.fsck, bad_cb, &ck);
    }
    if (!r) {
        if (ck.fsck) {
            walk_tree(&ck, &ck.listed[0]);
            senfs_fsck_end(ck.fsck);
            ck.fsck = NULL;
        }
        walk_tree(&ck, &ck.listed[1]);
        walk_tree(&ck, &fs->c.trees[SENFS_T_CSUM]);
        walk_tree(&ck, &fs->c.trees[SENFS_T_SHARED]);
        ck.items_only = true;
        walk_tree(&ck, &fs->c.trees[SENFS_T_SHARED]);
        sweep(&ck);
    }
    senfs_mfree(fs, ck.refs);
    senfs_mfree(fs, ck.state);
    for (int i = 0; i <= SENFS_MAX_LEVEL; i++) senfs_mfree(fs, ck.bufs[i]);
    if (fs->sticky == SENFS_ERR_NODEV) r = fs->sticky;
    if (r) return r;
    return res->errors ? SENFS_ERR_CORRUPT : 0;
}
