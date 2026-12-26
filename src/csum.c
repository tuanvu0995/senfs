/* SenFS data checksums: one CRC32C per data block in the checksum tree, keyed by device block
 * (docs/senfs-format.md section 6.8).
 *
 * Checksums belong to device blocks, so clones share them: a block gets its checksum when it is written and
 * loses it when its last reference goes (file.c decides both). Items hold up to 240 checksums; touching
 * items are merged as far as they fit, which keeps the number of items a run of blocks can span small and
 * the cost of a step bounded.
 *
 * fs->cs_work holds the items being merged or cut; fs->cs_val caches the item found by the last lookup in
 * the working tree, because reads are mostly sequential. Any change forgets the cache. */
#include "senfs_internal.h"

#define PER SENFS_CSUM_PER_ITEM

static struct senfs_tree *csum_tree(struct senfs *fs) { return &fs->w.trees[SENFS_T_CSUM]; }

/* Find a checksum item by first block; the checksums go to `val` (room for PER of them). */
static int cs_get(struct senfs *fs, struct senfs_tree *t, uint64_t pos, int mode, uint64_t *start, uint32_t *n,
                  uint8_t *val)
{
    struct senfs_key key = { 0, SENFS_ITEM_CSUM, pos }, found;
    uint32_t len;
    int r = senfs_bt_lookup(fs, t, &key, mode, &found, val, PER * 4, &len);

    if (r) return r;
    if (found.obj != 0 || found.type != SENFS_ITEM_CSUM || !len || len % 4 || len > PER * 4 ||
        found.off >= fs->total_blocks || len / 4 > fs->total_blocks - found.off) {
        return SENFS_ERR_CORRUPT;
    }
    *start = found.off;
    *n = len / 4;
    return 0;
}

static int cs_put(struct senfs *fs, uint64_t start, const uint8_t *val, uint32_t n)
{
    struct senfs_key key = { 0, SENFS_ITEM_CSUM, start };

    return senfs_bt_put(fs, csum_tree(fs), &key, val, n * 4);
}

static int cs_del(struct senfs *fs, uint64_t start)
{
    struct senfs_key key = { 0, SENFS_ITEM_CSUM, start };

    return senfs_bt_delete(fs, csum_tree(fs), &key);
}

int senfs_csum_add(struct senfs *fs, uint64_t start, uint64_t n, const uint32_t *crc)
{
    uint8_t *w = fs->cs_work;
    uint64_t base = start, ps, ns;
    uint32_t pn, nn, total = 0, done = 0;
    bool merge_next;
    int r;

    if (!senfs_has_csum(fs)) return 0;
    if (!n || n > SENFS_STEP_BLOCKS) return SENFS_ERR_INVAL;
    senfs_csum_forget(fs);
    /* The item before, when it ends exactly here and has room: it is rewritten with the new ones appended. */
    r = start ? cs_get(fs, csum_tree(fs), start - 1, SENFS_LE, &ps, &pn, w) : SENFS_ERR_NOENT;
    if (r && r != SENFS_ERR_NOENT) return r;
    if (!r && ps + pn > start) return SENFS_ERR_CORRUPT;         /* the blocks already have checksums */
    if (!r && ps + pn == start && pn < PER) {
        base = ps;
        total = pn;
    }
    for (uint64_t i = 0; i < n; i++) senfs_put32(w + (total + i) * 4, crc[i]);
    total += (uint32_t)n;
    /* The item after: it must not begin inside the new range; when it begins exactly at the end and the
     * last piece plus it fit in one item, it is merged in. */
    r = cs_get(fs, csum_tree(fs), start, SENFS_GE, &ns, &nn, w + total * 4);
    if (r && r != SENFS_ERR_NOENT) return r;
    if (!r && ns < start + n) return SENFS_ERR_CORRUPT;
    merge_next = !r && ns == start + n && (total % PER ? total % PER : PER) + nn <= PER;
    if (merge_next) {
        r = cs_del(fs, ns);
        if (r) return r;
        total += nn;
    }
    while (done < total) {
        uint32_t piece = total - done < PER ? total - done : PER;

        r = cs_put(fs, base + done, w + done * 4, piece);
        if (r) return r;
        done += piece;
    }
    return 0;
}

/* Merge the item that ends at block x with the one that starts there when they fit in one item. */
static int cs_join(struct senfs *fs, uint64_t x)
{
    uint8_t *w = fs->cs_work;
    uint64_t ps, ns;
    uint32_t pn, nn;
    int r;

    if (!x) return 0;
    r = cs_get(fs, csum_tree(fs), x - 1, SENFS_LE, &ps, &pn, w);
    if (r == SENFS_ERR_NOENT || (!r && ps + pn != x)) return 0;
    if (!r) r = cs_get(fs, csum_tree(fs), x, SENFS_EQ, &ns, &nn, w + pn * 4);
    if (r == SENFS_ERR_NOENT || (!r && pn + nn > PER)) return 0;
    if (!r) r = cs_del(fs, ns);
    return r ? r : cs_put(fs, ps, w, pn + nn);
}

int senfs_csum_del(struct senfs *fs, uint64_t start, uint64_t n)
{
    uint8_t *w = fs->cs_work;
    uint64_t pos = start, end = start + n, s, from, to, left = 0, right = 0;
    uint32_t len;
    int r = 0;

    if (!senfs_has_csum(fs)) return 0;
    senfs_csum_forget(fs);
    while (pos < end) {
        r = cs_get(fs, csum_tree(fs), pos, SENFS_LE, &s, &len, w);
        if (r == SENFS_ERR_NOENT || (!r && s + len <= pos)) r = cs_get(fs, csum_tree(fs), pos, SENFS_GE, &s, &len, w);
        if (r == SENFS_ERR_NOENT || (!r && s >= end)) break;
        if (r) return r;
        if (!right) left = s;
        right = s + len;
        /* Cut [from, to) out of the item [s, s + len): what is left is a head, a tail, or both. */
        from = s > pos ? s : pos;
        to = s + len < end ? s + len : end;
        if (to < s + len) r = cs_put(fs, to, w + (to - s) * 4, (uint32_t)(s + len - to));
        if (!r) r = from > s ? cs_put(fs, s, w, (uint32_t)(from - s)) : cs_del(fs, s);
        if (r) return r;
        pos = to;
    }
    /* What is left of the first and the last item is shorter now and may fit together with its neighbour. */
    if (!right) return 0;
    r = cs_join(fs, left);
    return r ? r : cs_join(fs, right);
}

int senfs_csum_set(struct senfs *fs, uint64_t start, uint64_t n, const uint32_t *crc)
{
    uint8_t *w = fs->cs_work;
    uint64_t end = start + n, s;
    uint32_t len;
    int r;

    if (!senfs_has_csum(fs)) return 0;
    senfs_csum_forget(fs);
    while (start < end) {
        struct senfs_key key = { 0, SENFS_ITEM_CSUM, 0 };
        uint32_t k;

        r = cs_get(fs, csum_tree(fs), start, SENFS_LE, &s, &len, w);
        if (!r && s + len <= start) r = SENFS_ERR_CORRUPT;
        if (r) return r == SENFS_ERR_NOENT ? SENFS_ERR_CORRUPT : r;
        k = (uint32_t)((end < s + len ? end : s + len) - start);
        for (uint32_t i = 0; i < k; i++) senfs_put32(w + i * 4, *crc++);
        key.off = s;
        r = senfs_bt_poke(fs, csum_tree(fs), &key, (uint32_t)(start - s) * 4, w, k * 4);
        if (r) return r;
        start += k;
    }
    return 0;
}

int senfs_csum_lookup(struct senfs *fs, struct senfs_tree *t, uint64_t block, uint32_t *crc)
{
    bool working = t == csum_tree(fs);
    uint64_t s;
    uint32_t n;
    int r;

    if (working && fs->cs_n && block >= fs->cs_start && block - fs->cs_start < fs->cs_n) {
        *crc = senfs_get32(fs->cs_val + (block - fs->cs_start) * 4);
        return 0;
    }
    fs->cs_n = 0;
    r = cs_get(fs, t, block, SENFS_LE, &s, &n, fs->cs_val);
    if (r) return r;
    if (s + n <= block) return SENFS_ERR_NOENT;
    *crc = senfs_get32(fs->cs_val + (block - s) * 4);
    if (working) {
        fs->cs_start = s;
        fs->cs_n = n;
    }
    return 0;
}

int senfs_csum_match(struct senfs *fs, struct senfs_tree *t, uint64_t block, const uint8_t *data)
{
    uint32_t want;
    int r;

    if (!t->exists) return 0;
    r = senfs_csum_lookup(fs, t, block, &want);
    if (r == SENFS_ERR_NOENT) return 1;      /* no checksum at all: the data cannot be trusted either */
    if (r) return r;
    return want != senfs_crc32c(0, data, SENFS_BLOCK_SIZE);
}

int senfs_data_bad(struct senfs *fs, uint64_t ino, uint64_t offset, uint64_t block)
{
    fs->data_errors++;
    if (fs->data_error) fs->data_error(fs->data_error_ctx, ino, offset, block);
    return SENFS_ERR_IO;
}

int senfs_data_read(struct senfs *fs, uint64_t ino, uint64_t offset, uint64_t block, uint8_t *buf)
{
    int r = senfs_dev_read(fs, block, buf);

    if (r == SENFS_ERR_IO) return senfs_data_bad(fs, ino, offset, block);
    if (r) return r;
    r = senfs_csum_match(fs, &fs->w.trees[SENFS_T_CSUM], block, buf);
    return r > 0 ? senfs_data_bad(fs, ino, offset, block) : r;
}
