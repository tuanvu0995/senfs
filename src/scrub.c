/* SenFS scrub: verify every tree node and every data block of the committed generation against the device,
 * in bounded steps (docs/senfs-design.md, "Checksums and scrub").
 *
 * The position is a tree and a key, nothing that points into memory, so the volume may change between two
 * steps: each step starts again from the roots that are committed at that moment. Nodes are read from the
 * device, not from the cache, and verified like any read through a pointer; data blocks are compared with
 * the committed checksum tree. A node that fails hides its subtree; the scrub reports it and continues
 * behind it. */
#include "senfs_internal.h"

static const int order[] = { SENFS_T_ROOT, SENFS_T_FREE, SENFS_T_SHARED, SENFS_T_CSUM, SENFS_T_FS, SENFS_T_TEST };
#define TREES (sizeof(order) / sizeof(order[0]))
#define PATH_MAX_LEN 1024u

struct senfs_scrub {
    struct senfs *fs;
    void (*report)(void *ctx, const struct senfs_scrub_error *e);
    void *ctx;
    struct senfs_scrub_stats st;
    unsigned tree;                           /* index into order[] */
    struct senfs_key cur;                    /* next key to look at in that tree */
    uint64_t skip;                           /* blocks of the extent at `cur` that are already verified */
    int unverified;                          /* why some data block could not be verified, or 0 */
    uint64_t seen[SENFS_MAX_LEVEL + 1];      /* last internal node counted per level */
    uint8_t *node, *data;
    char *path;
};

/* A path of `ino` in the committed file tree, written at the end of buf; NULL when it has no name. */
static const char *path_in(struct senfs *fs, struct senfs_tree *t, uint64_t ino, char *buf, size_t cap)
{
    size_t at = cap - 1;
    uint8_t names[SENFS_NAME_MAX + 2];

    buf[at] = 0;
    if (ino == SENFS_ROOT_INO) {
        buf[--at] = '/';
        return buf + at;
    }
    for (unsigned depth = 0; ino != SENFS_ROOT_INO; depth++) {
        struct senfs_key key = { ino, SENFS_ITEM_BACKREF, 0 }, found;
        uint32_t len;

        if (depth > SENFS_MAX_DEPTH || senfs_bt_lookup(fs, t, &key, SENFS_GE, &found, names, sizeof(names), &len) ||
            found.obj != ino || found.type != SENFS_ITEM_BACKREF || !len || !names[0] || names[0] + 1u > len ||
            names[0] + 1u > at) {
            return NULL;
        }
        at -= names[0];
        memcpy(buf + at, names + 1, names[0]);
        buf[--at] = '/';
        ino = found.off;
    }
    return buf + at;
}

int senfs_path_of(struct senfs *fs, uint64_t ino, char *buf, size_t cap)
{
    struct senfs_attr a;
    const char *p;
    int r = senfs_getattr(fs, ino, &a);

    if (r) return r;
    if (cap < 2) return SENFS_ERR_INVAL;
    p = path_in(fs, senfs_ft(fs), ino, buf, cap);
    if (!p) return a.nlink ? SENFS_ERR_INVAL : SENFS_ERR_NOENT;
    memmove(buf, p, senfs_strlen(p) + 1);
    return 0;
}

int senfs_scrub_start(struct senfs *fs, void (*report)(void *ctx, const struct senfs_scrub_error *e), void *ctx,
                      struct senfs_scrub **out)
{
    struct senfs_scrub *s = senfs_malloc(fs, sizeof(*s));

    if (!s) return SENFS_ERR_NOMEM;
    memset(s, 0, sizeof(*s));
    s->fs = fs;
    s->report = report;
    s->ctx = ctx;
    s->node = senfs_malloc(fs, SENFS_BLOCK_SIZE);
    s->data = senfs_malloc(fs, SENFS_BLOCK_SIZE);
    s->path = senfs_malloc(fs, PATH_MAX_LEN);
    if (!s->node || !s->data || !s->path) {
        senfs_scrub_end(s);
        return SENFS_ERR_NOMEM;
    }
    *out = s;
    return 0;
}

void senfs_scrub_end(struct senfs_scrub *s)
{
    struct senfs *fs = s->fs;

    senfs_mfree(fs, s->node);
    senfs_mfree(fs, s->data);
    senfs_mfree(fs, s->path);
    senfs_mfree(fs, s);
}

void senfs_scrub_stats(const struct senfs_scrub *s, struct senfs_scrub_stats *out)
{
    *out = s->st;
}

static void bad_node(struct senfs_scrub *s, const struct senfs_tree *t, uint64_t block, const struct senfs_key *next)
{
    struct senfs_scrub_error e = { .kind = SENFS_SCRUB_NODE, .block = block, .tree = t->id };

    if (t->id == SENFS_TREE_FS) {
        e.ino = s->cur.obj;
        e.ino_last = next ? next->obj : UINT64_MAX;
    }
    s->st.bad_nodes++;
    if (s->report) s->report(s->ctx, &e);
}

/* Read the leaf that holds s->cur from the device into s->node. *next is the first key behind that leaf's
 * subtree (when *has_next). Returns 1 when a node on the way failed (reported; the caller skips to *next),
 * 0 with the leaf, or a negative error. */
static int load_leaf(struct senfs_scrub *s, const struct senfs_tree *t, struct senfs_key *next, bool *has_next,
                     uint64_t *budget)
{
    struct senfs *fs = s->fs;
    uint64_t addr = t->addr, gen = t->gen;
    int level = t->level;

    *has_next = false;
    if (level > SENFS_MAX_LEVEL) return SENFS_ERR_CORRUPT;
    for (;;) {
        unsigned n, pos;
        bool exact;
        int r;

        if (*budget) (*budget)--;
        r = addr < fs->total_blocks ? senfs_dev_read(fs, addr, s->node) : SENFS_ERR_CORRUPT;
        if (r == SENFS_ERR_NODEV) return r;
        if (r || senfs_node_verify(s->node, addr, gen, t->id, level)) {
            bad_node(s, t, addr, *has_next ? next : NULL);
            return 1;
        }
        if (level == 0) {
            s->st.nodes++;
            return 0;
        }
        if (s->seen[level] != addr) {
            s->seen[level] = addr;
            s->st.nodes++;
        }
        n = senfs_nitems(s->node);
        pos = senfs_node_search(s->node, &s->cur, &exact);
        if (!exact && pos > 0) pos--;
        if (pos + 1 < n) {
            senfs_node_key(s->node, pos + 1, next);
            *has_next = true;
        }
        senfs_int_get(s->node, pos, NULL, &addr, &gen);
        level--;
    }
}

/* Verify the data blocks of one extent item from s->skip on. Returns 0 when done, 1 when the budget ran out, or
 * an error that ends the step (no memory, the device is gone). */
static int scrub_extent(struct senfs_scrub *s, uint64_t ino, uint64_t fb, uint64_t start, uint64_t len,
                         uint64_t *budget)
{
    struct senfs *fs = s->fs;
    struct senfs_tree *ct = &fs->c.trees[SENFS_T_CSUM], *ft = &fs->c.trees[SENFS_T_FS];

    if (start >= fs->total_blocks || len > fs->total_blocks - start) return 0;           /* the checker's business */
    for (; s->skip < len; s->skip++) {
        uint64_t block = start + s->skip;
        uint32_t want;
        bool ok;
        int r;

        if (!*budget) return 1;
        (*budget)--;
        r = senfs_dev_read(fs, block, s->data);
        if (r == SENFS_ERR_NODEV) return r;
        ok = !r;                             /* a block the device cannot read is damaged */
        if (ok) {
            r = senfs_csum_lookup(fs, ct, block, &want);
            if (r == SENFS_ERR_NOMEM || r == SENFS_ERR_NODEV) return r;
            if (r && r != SENFS_ERR_NOENT) {     /* the checksum tree is at fault, not this block */
                if (!s->unverified) s->unverified = r;
                continue;
            }
            ok = !r && want == senfs_crc32c(0, s->data, SENFS_BLOCK_SIZE);
        }
        s->st.data_blocks++;
        if (!ok) {
            struct senfs_scrub_error e = { .kind = SENFS_SCRUB_DATA, .block = block, .ino = ino, .ino_last = ino,
                                           .offset = (fb + s->skip) * SENFS_BLOCK_SIZE };

            e.path = path_in(fs, ft, ino, s->path, PATH_MAX_LEN);
            s->st.bad_data++;
            if (s->report) s->report(s->ctx, &e);
        }
    }
    return 0;
}

static bool key_next(struct senfs_key *k)
{
    if (++k->off) return true;
    if (++k->type) return true;
    return ++k->obj != 0;
}

int senfs_scrub_step(struct senfs_scrub *s, uint64_t budget, bool *done)
{
    struct senfs *fs = s->fs;

    *done = false;
    if (fs->sticky == SENFS_ERR_NODEV) return fs->sticky;
    if (!budget) budget = 1;
    while (s->tree < TREES) {
        struct senfs_tree *t = &fs->c.trees[order[s->tree]];
        struct senfs_key next = { 0, 0, 0 }, k;
        bool has_next, exact, more = true;
        unsigned n, pos;
        int r;

        if (!t->exists) {
            s->tree++;
            continue;
        }
        if (!budget) return 0;
        r = load_leaf(s, t, &next, &has_next, &budget);
        if (r < 0) return r;
        if (r == 0) {
            n = senfs_nitems(s->node);
            for (pos = senfs_node_search(s->node, &s->cur, &exact); pos < n; pos++) {
                unsigned len;
                const uint8_t *val = senfs_leaf_val(s->node, pos, &len);

                senfs_node_key(s->node, pos, &k);
                if (senfs_key_cmp(&k, &s->cur) != 0) s->skip = 0;
                s->cur = k;
                if (t->id == SENFS_TREE_FS && k.type == SENFS_ITEM_EXTENT && len == SENFS_EXTENT_SIZE &&
                    fs->c.trees[SENFS_T_CSUM].exists &&
                    (r = scrub_extent(s, k.obj, k.off, senfs_get64(val), senfs_get64(val + 8), &budget)) != 0) {
                    return r < 0 ? r : 0;                /* stopped inside this extent */
                }
                s->skip = 0;
                more = key_next(&s->cur);
                if (!more) break;
            }
        }
        /* Behind this leaf (or behind the subtree that could not be read). */
        if (has_next && more) {
            if (senfs_key_cmp(&next, &s->cur) > 0) {
                s->cur = next;
                s->skip = 0;
            }
        } else {
            s->tree++;
            s->cur = (struct senfs_key){ 0, 0, 0 };
            s->skip = 0;
            memset(s->seen, 0, sizeof(s->seen));
        }
    }
    *done = true;
    return s->unverified;
}
