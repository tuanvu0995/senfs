/* SenFS shared tree: reference counts of 2 or more (docs/senfs-format.md section 5.2).
 *
 * A block that is allocated and not listed here has one reference. Adding a reference to such a block
 * creates a shared extent with count 2; dropping the reference of an unlisted block releases it.
 * Items are kept canonical: no overlap, and neighbours that touch have different counts.
 *
 * A range whose blocks all have the same count needs at most SENFS_REF_TREE_OPS tree operations; callers
 * reserve per such range. */
#include "senfs_internal.h"

static struct senfs_tree *shared_tree(struct senfs *fs) { return &fs->w.trees[SENFS_T_SHARED]; }

static int sh_get(struct senfs *fs, uint64_t pos, int mode, uint64_t *start, uint64_t *len, uint32_t *count)
{
    struct senfs_key key = { 0, SENFS_ITEM_SHARED, pos }, found;
    uint8_t val[16];
    uint32_t vlen;
    int r = senfs_bt_lookup(fs, shared_tree(fs), &key, mode, &found, val, sizeof(val), &vlen);

    if (r) return r;
    *start = found.off;
    *len = senfs_get64(val);
    *count = senfs_get32(val + 8);
    if (found.obj != 0 || found.type != SENFS_ITEM_SHARED || vlen != 16 || *len == 0 || *count < 2 ||
        *start >= fs->total_blocks || *len > fs->total_blocks - *start) {
        return SENFS_ERR_CORRUPT;
    }
    return 0;
}

static int sh_put(struct senfs *fs, uint64_t start, uint64_t len, uint32_t count)
{
    struct senfs_key key = { 0, SENFS_ITEM_SHARED, start };
    uint8_t val[16] = { 0 };

    senfs_put64(val, len);
    senfs_put32(val + 8, count);
    return senfs_bt_put(fs, shared_tree(fs), &key, val, sizeof(val));
}

static int sh_del(struct senfs *fs, uint64_t start)
{
    struct senfs_key key = { 0, SENFS_ITEM_SHARED, start };

    return senfs_bt_delete(fs, shared_tree(fs), &key);
}

/* Merge the item that ends at x with the item that starts at x when their counts are equal. */
static int coalesce(struct senfs *fs, uint64_t x)
{
    uint64_t s1, l1, s2, l2;
    uint32_t c1, c2;
    int r;

    if (x == 0) return 0;
    r = sh_get(fs, x - 1, SENFS_LE, &s1, &l1, &c1);
    if (r == SENFS_ERR_NOENT || (!r && s1 + l1 != x)) return 0;
    if (!r) r = sh_get(fs, x, SENFS_EQ, &s2, &l2, &c2);
    if (r == SENFS_ERR_NOENT || (!r && c1 != c2)) return 0;
    if (!r) r = sh_put(fs, s1, l1 + l2, c1);
    if (!r) r = sh_del(fs, s2);
    return r;
}

static int change(struct senfs *fs, uint64_t start, uint64_t len, int delta)
{
    uint64_t pos = start, end = start + len, s, l, a, b, e;
    uint32_t c, nc;
    int r;

    if (!len || start >= fs->total_blocks || len > fs->total_blocks - start) return SENFS_ERR_INVAL;
    while (pos < end) {
        a = pos;
        r = sh_get(fs, pos, SENFS_LE, &s, &l, &c);
        if (r && r != SENFS_ERR_NOENT) return r;
        if (!r && s + l > pos) {
            /* [a, b) lies inside the item [s, e) with count c: rewrite it as up to three items. */
            e = s + l;
            b = end < e ? end : e;
            nc = (uint32_t)((int)c + delta);
            if (a > s) {
                r = sh_put(fs, s, a - s, c);
                if (!r && nc >= 2) r = sh_put(fs, a, b - a, nc);
            } else {
                r = nc >= 2 ? sh_put(fs, s, b - a, nc) : sh_del(fs, s);
            }
            if (!r && b < e) r = sh_put(fs, b, e - b, c);
        } else {
            /* [a, b) has one reference. */
            r = sh_get(fs, pos, SENFS_GE, &s, &l, &c);
            if (r && r != SENFS_ERR_NOENT) return r;
            b = (!r && s < end) ? s : end;
            r = delta > 0 ? sh_put(fs, a, b - a, 2) : senfs_free_range(fs, a, b - a);
        }
        if (r) return r;
        pos = b;
    }
    r = coalesce(fs, start);
    return r ? r : coalesce(fs, end);
}

int senfs_ref_inc(struct senfs *fs, uint64_t start, uint64_t len)
{
    return senfs_tx_fail(fs, change(fs, start, len, 1));
}

int senfs_ref_dec(struct senfs *fs, uint64_t start, uint64_t len)
{
    return senfs_tx_fail(fs, change(fs, start, len, -1));
}

int senfs_ref_next_run(struct senfs *fs, uint64_t pos, uint64_t end, uint64_t *run_end, bool *shared)
{
    uint64_t s, l;
    uint32_t c;
    int r = sh_get(fs, pos, SENFS_LE, &s, &l, &c);

    if (r && r != SENFS_ERR_NOENT) return r;
    if (!r && s + l > pos) {
        *shared = true;
        *run_end = s + l < end ? s + l : end;
        return 0;
    }
    r = sh_get(fs, pos, SENFS_GE, &s, &l, &c);
    if (r && r != SENFS_ERR_NOENT) return r;
    *shared = false;
    *run_end = (!r && s < end) ? s : end;
    return 0;
}

int senfs_ref_prefix(struct senfs *fs, uint64_t start, uint64_t len, unsigned pieces, uint64_t *prefix)
{
    uint64_t pos = start, end = start + len;
    bool shared;
    int r = 0;

    while (!r && pos < end && pieces--) r = senfs_ref_next_run(fs, pos, end, &pos, &shared);
    *prefix = pos - start;
    return r;
}

int senfs_ref_exclusive(struct senfs *fs, uint64_t start, uint64_t len, uint64_t *blocks)
{
    uint64_t pos = start, end = start + len, next;
    bool shared;
    int r = 0;

    *blocks = 0;
    while (!r && pos < end) {
        r = senfs_ref_next_run(fs, pos, end, &next, &shared);
        if (!r && !shared) *blocks += next - pos;
        pos = next;
    }
    return r;
}
