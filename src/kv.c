/* SenFS key-value interface on the test tree (tree 6).
 *
 * This is how the storage core is exercised before files exist: opaque values test the B-tree, extent items
 * test allocation and the shared tree the way file extents and clones will use them. Every function that
 * changes something is one atomic operation: it reserves its worst case first (tx.c) and then cannot run
 * out of space. Not part of the file system proper: files live in the file tree (inode.c, dir.c, file.c). */
#include "senfs_internal.h"

#define EXTENT_VAL 16u                       /* u64 start, u64 length */

static struct senfs_tree *test_tree(struct senfs *fs) { return &fs->w.trees[SENFS_T_TEST]; }
static struct senfs_tree *shared_tree(struct senfs *fs) { return &fs->w.trees[SENFS_T_SHARED]; }

/* Blocks one insert or delete in the test tree may allocate, creating the tree if needed. */
static uint64_t test_cost(struct senfs *fs) { return senfs_bt_cost(test_tree(fs)) + 1; }

/* Replacing a value with one of another size is a delete and an insert. */
uint64_t senfs_kv_put_cost(struct senfs *fs) { return 2 * test_cost(fs); }

static int ensure_tree(struct senfs *fs)
{
    struct senfs_tree *t = test_tree(fs);

    if (t->exists) return 0;
    t->id = SENFS_TREE_TEST;
    return senfs_bt_create(fs, t);
}

int senfs_kv_get(struct senfs *fs, const struct senfs_key *key, void *buf, uint32_t cap, uint32_t *len)
{
    return senfs_bt_lookup(fs, test_tree(fs), key, SENFS_EQ, NULL, buf, cap, len);
}

int senfs_kv_next(struct senfs *fs, const struct senfs_key *from, struct senfs_key *found, void *buf,
                  uint32_t cap, uint32_t *len)
{
    return senfs_bt_lookup(fs, test_tree(fs), from, SENFS_GE, found, buf, cap, len);
}

int senfs_kv_put(struct senfs *fs, const struct senfs_key *key, const void *val, uint32_t len)
{
    uint64_t cost = senfs_kv_put_cost(fs);
    int r;

    if (key->type < SENFS_ITEM_TEST_MIN || len > SENFS_MAX_VALUE) return SENFS_ERR_INVAL;
    r = senfs_tx_reserve(fs, cost, cost, false);
    if (!r) r = ensure_tree(fs);
    if (!r) r = senfs_bt_put(fs, test_tree(fs), key, val, len);
    return r;
}

int senfs_kv_put_extent(struct senfs *fs, const struct senfs_key *key, uint64_t blocks, uint64_t *got)
{
    uint64_t start, cost = test_cost(fs);
    uint8_t val[EXTENT_VAL];
    int r;

    if (key->type != SENFS_ITEM_EXTENT || !blocks) return SENFS_ERR_INVAL;
    if (senfs_kv_get(fs, key, NULL, 0, NULL) == 0) return SENFS_ERR_EXIST;
    r = senfs_tx_reserve(fs, cost + blocks, cost, false);
    if (!r) r = ensure_tree(fs);
    if (r) return r;
    r = senfs_alloc_extent(fs, blocks, &start, got);
    if (r) return senfs_tx_fail(fs, r);
    senfs_put64(val, start);
    senfs_put64(val + 8, *got);
    return senfs_tx_fail(fs, senfs_bt_insert(fs, test_tree(fs), key, val, sizeof(val)));
}

int senfs_kv_clone(struct senfs *fs, const struct senfs_key *src, const struct senfs_key *dst)
{
    uint64_t cost = test_cost(fs) + SENFS_REF_TREE_OPS * senfs_bt_cost(shared_tree(fs));
    uint8_t *val;
    uint32_t len;
    int r;

    if (dst->type != src->type) return SENFS_ERR_INVAL;
    if (senfs_kv_get(fs, dst, NULL, 0, NULL) == 0) return SENFS_ERR_EXIST;
    r = senfs_kv_get(fs, src, NULL, 0, &len);
    if (r) return r;
    if (src->type == SENFS_ITEM_EXTENT && len < EXTENT_VAL) return SENFS_ERR_CORRUPT;
    r = senfs_tx_reserve(fs, cost, cost, false);
    if (r) return r;
    val = senfs_malloc(fs, SENFS_MAX_VALUE);
    if (!val) return SENFS_ERR_NOMEM;
    r = senfs_kv_get(fs, src, val, SENFS_MAX_VALUE, &len);
    if (!r && src->type == SENFS_ITEM_EXTENT) r = senfs_ref_inc(fs, senfs_get64(val), senfs_get64(val + 8));
    if (!r) r = senfs_bt_insert(fs, test_tree(fs), dst, val, len);
    senfs_mfree(fs, val);
    return senfs_tx_fail(fs, r);
}

int senfs_kv_del(struct senfs *fs, const struct senfs_key *key)
{
    uint64_t cost = test_cost(fs) + SENFS_REF_TREE_OPS * senfs_bt_cost(shared_tree(fs));
    uint8_t ext[EXTENT_VAL];
    uint32_t len;
    int r = senfs_kv_get(fs, key, ext, sizeof(ext), &len);

    if (r) return r;
    if (key->type == SENFS_ITEM_EXTENT && len < EXTENT_VAL) return SENFS_ERR_CORRUPT;
    r = senfs_tx_reserve(fs, cost, cost, true);
    if (r) return r;
    r = senfs_bt_delete(fs, test_tree(fs), key);
    if (!r && key->type == SENFS_ITEM_EXTENT) r = senfs_ref_dec(fs, senfs_get64(ext), senfs_get64(ext + 8));
    return senfs_tx_fail(fs, r);
}
