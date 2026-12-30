/* SenFS block allocator and the free-space tree (docs/senfs-format.md section 5.1, design in
 * docs/senfs-design.md section "Allocation").
 *
 * Inside a transaction nothing here changes the free-space tree. Allocation walks the free extents once,
 * from tx_start round the device back to tx_start, through a small read-ahead buffer; what it hands out is
 * appended to alloc_log. File data is taken from the front of the first buffered range and tree nodes from
 * its end, so the nodes of each commit do not cut a file that is being written into pieces, and the two meet
 * without a gap when the range is used up. Released ranges go to free_queue. senfs_alloc_commit() then replays both lists
 * into the tree. Replaying copies tree nodes, which allocates and releases more blocks, so it loops until
 * both lists are empty.
 *
 * The read-ahead buffer is refilled only by senfs_alloc_prefetch(), which tree operations call before they
 * touch a node. The tree is therefore never read while it is half changed, and a tree operation cannot run
 * out of blocks half-way. */
#include "senfs_internal.h"

/* ---- range lists ---- */

static int rlist_push(struct senfs *fs, struct senfs_rlist *l, uint64_t start, uint64_t len)
{
    /* Grow one of the last two entries at either end, unless the commit has already put it into the tree:
     * data runs upwards and tree nodes downwards, in turns. */
    for (size_t i = l->n; i > l->applied && i + 2 > l->n; i--) {
        struct senfs_range *e = &l->v[i - 1];

        if (e->start + e->len == start || start + len == e->start) {
            if (start < e->start) e->start = start;
            e->len += len;
            return 0;
        }
    }
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        struct senfs_range *v = senfs_malloc(fs, cap * sizeof(*v));

        if (!v) return SENFS_ERR_NOMEM;
        if (l->n) memcpy(v, l->v, l->n * sizeof(*v));
        senfs_mfree(fs, l->v);
        l->v = v;
        l->cap = cap;
    }
    l->v[l->n].start = start;
    l->v[l->n].len = len;
    l->n++;
    return 0;
}

void senfs_rlist_free(struct senfs *fs, struct senfs_rlist *l)
{
    senfs_mfree(fs, l->v);
    l->v = NULL;
    l->n = l->cap = l->applied = 0;
}

/* ---- free extent items ---- */

static struct senfs_tree *free_tree(struct senfs *fs) { return &fs->w.trees[SENFS_T_FREE]; }

/* Find a free extent by start address. 0, SENFS_ERR_NOENT, or an error. */
static int ft_get(struct senfs *fs, uint64_t pos, int mode, uint64_t *start, uint64_t *len)
{
    struct senfs_key key = { 0, SENFS_ITEM_FREE, pos }, found;
    uint8_t val[8];
    uint32_t vlen;
    int r = senfs_bt_lookup(fs, free_tree(fs), &key, mode, &found, val, sizeof(val), &vlen);

    if (r) return r;
    if (found.obj != 0 || found.type != SENFS_ITEM_FREE) return SENFS_ERR_NOENT;   /* ran into pending items */
    *start = found.off;
    *len = senfs_get64(val);
    if (vlen != 8 || *len == 0 || *start >= fs->total_blocks || *len > fs->total_blocks - *start) {
        return SENFS_ERR_CORRUPT;
    }
    return 0;
}

static int ft_put(struct senfs *fs, uint64_t start, uint64_t len)
{
    struct senfs_key key = { 0, SENFS_ITEM_FREE, start };
    uint8_t val[8];

    senfs_put64(val, len);
    return senfs_bt_put(fs, free_tree(fs), &key, val, sizeof(val));
}

static int ft_del(struct senfs *fs, uint64_t start)
{
    struct senfs_key key = { 0, SENFS_ITEM_FREE, start };

    return senfs_bt_delete(fs, free_tree(fs), &key);
}

/* Take [start, start + len) out of the free extent that contains it. The remainder on the right is
 * inserted before the original item shrinks, so a scan never sees less free space than there is. */
static int free_remove(struct senfs *fs, uint64_t start, uint64_t len)
{
    uint64_t s, l, end = start + len;
    int r = ft_get(fs, start, SENFS_LE, &s, &l);

    if (r == SENFS_ERR_NOENT || (!r && s + l < end)) r = SENFS_ERR_CORRUPT;
    if (r) return senfs_tx_fail(fs, r);
    if (end < s + l) {
        r = ft_put(fs, end, s + l - end);
        if (r) return r;
    }
    return s < start ? ft_put(fs, s, start - s) : ft_del(fs, s);
}

/* Add [start, start + len) to the free extents, merging with the neighbours it touches. */
static int free_add(struct senfs *fs, uint64_t start, uint64_t len)
{
    uint64_t s, l, end = start + len;
    bool right;
    int r;

    r = ft_get(fs, start, SENFS_GE, &s, &l);
    if (r && r != SENFS_ERR_NOENT) return senfs_tx_fail(fs, r);
    if (!r && s < end) return senfs_tx_fail(fs, SENFS_ERR_CORRUPT);
    right = !r && s == end;
    if (right) len += l;
    r = ft_get(fs, start, SENFS_LE, &s, &l);
    if (r && r != SENFS_ERR_NOENT) return senfs_tx_fail(fs, r);
    if (!r && s + l > start) return senfs_tx_fail(fs, SENFS_ERR_CORRUPT);
    if (!r && s + l == start) r = ft_put(fs, s, l + len);
    else r = ft_put(fs, start, len);
    if (!r && right) r = ft_del(fs, end);
    return r;
}

int senfs_alloc_grow(struct senfs *fs, uint64_t start, uint64_t len)
{
    int r = free_add(fs, start, len);

    if (r) return r;
    fs->tx_added = len;
    fs->tx_changed = true;
    return 0;
}

/* ---- allocation ---- */

void senfs_alloc_reset(struct senfs *fs, bool keep_cursor)
{
    if (keep_cursor && !fs->exhausted) {
        fs->tx_start = fs->buf_count ? fs->buf[fs->buf_head].start : fs->scan_pos;
        if (fs->tx_start >= fs->total_blocks) fs->tx_start = 0;
    }
    fs->scan_pos = fs->tx_start;
    fs->wrapped = fs->exhausted = false;
    fs->buf_head = fs->buf_count = 0;
    fs->buf_blocks = 0;
    fs->tx_alloc = fs->tx_freed = fs->tx_free_items = fs->tx_added = 0;
    fs->pend_seq = 0;
    fs->alloc_log.n = fs->free_queue.n = 0;
    fs->alloc_log.applied = fs->free_queue.applied = 0;
}

/* Next free range at or after scan_pos in walk order. SENFS_ERR_NOENT when the walk is complete. */
static int scan_next(struct senfs *fs, struct senfs_range *out)
{
    for (;;) {
        uint64_t limit = fs->wrapped ? fs->tx_start : fs->total_blocks, s = 0, l = 0, begin, end;
        int r = SENFS_ERR_NOENT;

        if (fs->exhausted) return SENFS_ERR_NOENT;
        if (fs->scan_pos < limit) {
            r = ft_get(fs, fs->scan_pos, SENFS_LE, &s, &l);
            if (r && r != SENFS_ERR_NOENT) return r;
            if (r || s + l <= fs->scan_pos) {
                r = ft_get(fs, fs->scan_pos, SENFS_GE, &s, &l);
                if (r && r != SENFS_ERR_NOENT) return r;
            }
        }
        if (r || s >= limit) {
            /* Nothing more in this part of the walk. */
            if (fs->wrapped || fs->tx_start == 0) fs->exhausted = true;
            fs->wrapped = true;
            fs->scan_pos = 0;
            continue;
        }
        begin = s > fs->scan_pos ? s : fs->scan_pos;
        end = s + l < limit ? s + l : limit;
        out->start = begin;
        out->len = end - begin;
        fs->scan_pos = end;
        return 0;
    }
}

int senfs_alloc_prefetch(struct senfs *fs, uint64_t blocks)
{
    struct senfs_range rg;
    int r;

    if (blocks > SENFS_ALLOC_BUF) return SENFS_ERR_INVAL;
    while (fs->buf_blocks < blocks) {
        if (fs->buf_head + fs->buf_count == SENFS_ALLOC_BUF) {
            memmove(fs->buf, fs->buf + fs->buf_head, (size_t)fs->buf_count * sizeof(fs->buf[0]));
            fs->buf_head = 0;
        }
        r = scan_next(fs, &rg);
        if (r) return r == SENFS_ERR_NOENT ? SENFS_ERR_NOSPC : r;
        fs->buf[fs->buf_head + fs->buf_count++] = rg;
        fs->buf_blocks += rg.len;
    }
    return 0;
}

/* The first buffered range is used up. */
static void range_used(struct senfs *fs)
{
    fs->buf_count--;
    fs->buf_head = fs->buf_count ? fs->buf_head + 1 : 0;
}

static int taken(struct senfs *fs, uint64_t start, uint64_t len)
{
    fs->buf_blocks -= len;
    fs->tx_alloc += len;
    fs->tx_changed = true;
    return rlist_push(fs, &fs->alloc_log, start, len);
}

int senfs_alloc_extent(struct senfs *fs, uint64_t want, uint64_t *start, uint64_t *got)
{
    struct senfs_range *rg;
    int r;

    if (!want) return SENFS_ERR_INVAL;
    if (!fs->buf_blocks) {
        r = senfs_alloc_prefetch(fs, 1);
        if (r) return r;
    }
    rg = &fs->buf[fs->buf_head];
    if (want > rg->len) want = rg->len;
    *start = rg->start;
    *got = want;
    rg->start += want;
    rg->len -= want;
    if (!rg->len) range_used(fs);
    return taken(fs, *start, want);
}

/* One block for a tree node. Only called between senfs_alloc_prefetch() and the end of a tree operation,
 * so it must not read the tree: an empty buffer here means the caller reserved too little. */
int senfs_alloc_block(struct senfs *fs, uint64_t *addr)
{
    struct senfs_range *rg = &fs->buf[fs->buf_head];

    if (!fs->buf_blocks) return SENFS_ERR_NOSPC;
    *addr = rg->start + --rg->len;                       /* the last block of the range data is taken from */
    if (!rg->len) range_used(fs);
    return taken(fs, *addr, 1);
}

int senfs_free_range(struct senfs *fs, uint64_t start, uint64_t len)
{
    fs->tx_freed += len;
    fs->tx_free_items++;
    fs->tx_changed = true;
    return rlist_push(fs, &fs->free_queue, start, len);
}

/* ---- commit ---- */

static int pending_append(struct senfs *fs, uint64_t start, uint64_t len)
{
    struct senfs_key key = { fs->c.generation + 1, SENFS_ITEM_PENDING, fs->pend_seq++ };
    uint8_t val[16];
    int r;

    senfs_put64(val, start);
    senfs_put64(val + 8, len);
    r = senfs_bt_insert(fs, free_tree(fs), &key, val, sizeof(val));
    if (r) return senfs_tx_fail(fs, r);
    fs->w.pending_items++;
    return 0;
}

/* Turn pending extents that are old enough into free extents. */
static int mature(struct senfs *fs, uint64_t *matured)
{
    static const struct senfs_key first = { 1, 0, 0 };
    uint64_t txgen = fs->c.generation + 1, start, len;
    struct senfs_key found;
    uint8_t val[16];
    uint32_t vlen;
    int r;

    *matured = 0;
    if (txgen <= SENFS_REUSE_DELAY) return 0;
    for (;;) {
        r = senfs_bt_lookup(fs, free_tree(fs), &first, SENFS_GE, &found, val, sizeof(val), &vlen);
        if (r == SENFS_ERR_NOENT) return 0;
        if (r) return senfs_tx_fail(fs, r);
        if (found.obj > txgen - SENFS_REUSE_DELAY) return 0;
        start = senfs_get64(val);
        len = senfs_get64(val + 8);
        if (found.type != SENFS_ITEM_PENDING || vlen != 16 || !len || start >= fs->total_blocks ||
            len > fs->total_blocks - start || !fs->w.pending_items) {
            return senfs_tx_fail(fs, SENFS_ERR_CORRUPT);
        }
        r = senfs_bt_delete(fs, free_tree(fs), &found);
        if (!r) r = free_add(fs, start, len);
        if (r) return senfs_tx_fail(fs, r);
        fs->w.pending_items--;
        *matured += len;
    }
}

int senfs_alloc_commit(struct senfs *fs, uint64_t *matured)
{
    struct senfs_range rg;
    int r = mature(fs, matured);

    /* The replay ends (senfs-design.md, "Why a commit's replay ends"). The limit is far above what that
     * argument allows, so that a tree that does not behave ends in an error and not in all the memory: every
     * entry that is there now, and two for every node of the tree (copied once), several times over. */
    uint64_t rounds = 0, limit = 4 * ((uint64_t)fs->alloc_log.n + fs->free_queue.n + 2 * free_tree(fs)->nodes) + 1024;

    /* Entries stay in the lists (a failed commit is rolled back and tried again); `applied` counts them. */
    while (!r && (fs->alloc_log.applied < fs->alloc_log.n || fs->free_queue.applied < fs->free_queue.n)) {
        if (fs->alloc_log.applied < fs->alloc_log.n) {
            rg = fs->alloc_log.v[fs->alloc_log.applied++];
            r = free_remove(fs, rg.start, rg.len);
        } else {
            rg = fs->free_queue.v[fs->free_queue.applied++];
            r = pending_append(fs, rg.start, rg.len);
        }
        if (!r && ++rounds > limit) r = SENFS_ERR_OVERFLOW;
    }
    fs->replay_rounds = rounds;
    if (r) {
        fs->failed_rounds = rounds;
        fs->failed_log = fs->alloc_log.n;
        fs->failed_queue = fs->free_queue.n;
    }
    return r;
}
