/* SenFS copy-on-write B+tree: lookup, insert, delete, replace.
 *
 * Changes work top-down in one pass. The path from the root is copied to new blocks as it is walked (a node
 * already written by the open transaction is changed in place), and room is made on the way down: insert
 * splits a full internal node before entering it, delete refills an internal node that could underflow, so
 * a change at the bottom never has to climb back up. Leaves hold values of different sizes and are split,
 * merged or evened out by used bytes. Replace changes the leaf in place when the value fits there and falls
 * back to delete and insert when it does not.
 *
 * Every change starts with senfs_alloc_prefetch(), which reads the free-space tree; after that the
 * operation takes blocks only from memory. This is what makes it safe to change the free-space tree itself.
 * Node pointers are valid until the next senfs_op_enter() (see cache.c), so no function here keeps one
 * across a call to another tree operation. */
#include "senfs_internal.h"

static uint64_t txgen(const struct senfs *fs) { return fs->c.generation + 1; }

static int read_root(struct senfs *fs, struct senfs_tree *t, struct senfs_node **out)
{
    return senfs_node_read(fs, t->addr, t->gen, t->id, t->level, out);
}

static int read_child(struct senfs *fs, struct senfs_tree *t, struct senfs_node *parent, unsigned idx,
                      struct senfs_node **out)
{
    uint64_t addr, gen;

    senfs_int_get(parent->d, idx, NULL, &addr, &gen);
    return senfs_node_read(fs, addr, gen, t->id, (int)senfs_level(parent->d) - 1, out);
}

/* ---- lookup ---- */

struct result {
    struct senfs_key *found;
    void *buf;
    uint32_t cap;
    uint32_t *len;
};

static int take(const uint8_t *d, unsigned i, struct result *res)
{
    unsigned len;
    const uint8_t *val = senfs_leaf_val(d, i, &len);

    if (res->found) senfs_node_key(d, i, res->found);
    if (res->len) *res->len = len;
    if (res->buf && res->cap) memcpy(res->buf, val, len < res->cap ? len : res->cap);
    return 0;
}

static int lookup_rec(struct senfs *fs, struct senfs_tree *t, uint64_t addr, uint64_t gen, int level,
                      const struct senfs_key *k, int mode, struct result *res)
{
    static const struct senfs_key max_key = { UINT64_MAX, 0xFF, UINT64_MAX };
    struct senfs_node *n;
    uint64_t caddr, cgen;
    unsigned lb, count;
    bool exact;
    int i, r;

    r = senfs_node_read(fs, addr, gen, t->id, level, &n);
    if (r) return r;
    count = senfs_nitems(n->d);
    lb = senfs_node_search(n->d, k, &exact);
    if (level == 0) {
        if (exact) return take(n->d, lb, res);
        if (mode == SENFS_GE && lb < count) return take(n->d, lb, res);
        if (mode == SENFS_LE && lb > 0) return take(n->d, lb - 1, res);
        return SENFS_ERR_NOENT;
    }
    i = exact ? (int)lb : (int)lb - 1;                   /* last entry whose key is <= k */
    if (i < 0) {
        if (mode != SENFS_GE) return SENFS_ERR_NOENT;
        i = 0;
    }
    senfs_int_get(n->d, (unsigned)i, NULL, &caddr, &cgen);
    r = lookup_rec(fs, t, caddr, cgen, level - 1, k, mode, res);
    if (r != SENFS_ERR_NOENT || mode == SENFS_EQ) return r;
    /* The neighbour subtree holds the answer when this one has nothing on the wanted side. */
    if (mode == SENFS_LE) {
        if (i == 0) return r;
        senfs_int_get(n->d, (unsigned)i - 1, NULL, &caddr, &cgen);
        return lookup_rec(fs, t, caddr, cgen, level - 1, &max_key, SENFS_LE, res);
    }
    if ((unsigned)i + 1 >= count) return r;
    senfs_int_get(n->d, (unsigned)i + 1, NULL, &caddr, &cgen);
    return lookup_rec(fs, t, caddr, cgen, level - 1, k, SENFS_GE, res);
}

int senfs_bt_lookup(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, int mode,
                    struct senfs_key *found, void *buf, uint32_t cap, uint32_t *len)
{
    struct result res = { found, buf, cap, len };

    /* The device may have gone while a call was reading. What is not committed is dropped here, where nobody
     * holds a node, so that reads show the committed content from now on. */
    if (fs->sticky && fs->tx_open) senfs_give_up(fs, fs->sticky);
    if (!t->exists) return SENFS_ERR_NOENT;
    senfs_op_enter(fs);
    return lookup_rec(fs, t, t->addr, t->gen, t->level, k, mode, &res);
}

int senfs_bt_poke(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, uint32_t at, const void *val,
                  uint32_t len)
{
    uint64_t addr = t->addr, gen = t->gen;
    int level = t->level;

    senfs_op_enter(fs);
    for (;;) {
        struct senfs_node *n;
        unsigned lb, vlen;
        bool exact;
        int r = senfs_node_read(fs, addr, gen, t->id, level, &n);

        if (r) return r;
        /* The transaction has written the item, so it has copied the way to it. */
        if (!n->dirty) return SENFS_ERR_CORRUPT;
        lb = senfs_node_search(n->d, k, &exact);
        if (!level) {
            const uint8_t *v;

            if (!exact) return SENFS_ERR_CORRUPT;
            v = senfs_leaf_val(n->d, lb, &vlen);
            if (at > vlen || len > vlen - at) return SENFS_ERR_CORRUPT;
            memcpy(n->d + (v - n->d) + at, val, len);
            return 0;
        }
        if (!exact && !lb) return SENFS_ERR_CORRUPT;
        senfs_int_get(n->d, exact ? lb : lb - 1, NULL, &addr, &gen);
        level--;
    }
}

/* ---- copy on write ---- */

/* Make *np writable by the open transaction: a copy at a new block unless it already is one. */
static int cow(struct senfs *fs, struct senfs_tree *t, struct senfs_node **np)
{
    struct senfs_node *old = *np, *n;
    uint64_t addr;
    int r;

    if (old->dirty) return senfs_save_node(fs, old);     /* changed in place; kept for a rollback */
    r = senfs_alloc_block(fs, &addr);
    if (r) return r;
    r = senfs_node_new(fs, addr, t->id, senfs_level(old->d), &n);
    if (r) return r;
    memcpy(n->d, old->d, SENFS_BLOCK_SIZE);
    senfs_put64(n->d + NH_ADDR, addr);
    senfs_put64(n->d + NH_GENERATION, txgen(fs));
    *np = n;
    return senfs_free_range(fs, old->addr, 1);
}

static int cow_root(struct senfs *fs, struct senfs_tree *t, struct senfs_node **out)
{
    int r = read_root(fs, t, out);

    if (!r) r = cow(fs, t, out);
    if (r) return r;
    t->addr = (*out)->addr;
    t->gen = txgen(fs);
    t->root_dirty = true;
    fs->tx_changed = true;
    return 0;
}

static int cow_child(struct senfs *fs, struct senfs_tree *t, struct senfs_node *parent, unsigned idx,
                     struct senfs_node **out)
{
    int r = read_child(fs, t, parent, idx, out);

    if (!r) r = cow(fs, t, out);
    if (r) return r;
    senfs_int_set_ptr(parent->d, idx, (*out)->addr, txgen(fs));
    return 0;
}

static int new_node(struct senfs *fs, struct senfs_tree *t, unsigned level, struct senfs_node **out)
{
    uint64_t addr;
    int r = senfs_alloc_block(fs, &addr);

    if (r) return r;
    r = senfs_node_new(fs, addr, t->id, level, out);
    if (!r) t->nodes++;
    return r;
}

/* ---- insert ---- */

/* Put a new root above *node (the current root, already writable). */
static int grow_root(struct senfs *fs, struct senfs_tree *t, struct senfs_node **node)
{
    struct senfs_node *root;
    struct senfs_key first = { 0, 0, 0 };
    int r;

    if (t->level >= SENFS_MAX_LEVEL) return SENFS_ERR_NOSPC;
    r = new_node(fs, t, senfs_level((*node)->d) + 1u, &root);
    if (r) return r;
    if (senfs_nitems((*node)->d)) senfs_node_key((*node)->d, 0, &first);
    senfs_int_insert(root->d, 0, &first, (*node)->addr, txgen(fs));
    t->addr = root->addr;
    t->level++;
    *node = root;
    return 0;
}

static int split_internal(struct senfs *fs, struct senfs_tree *t, struct senfs_node *parent, unsigned idx,
                          struct senfs_node *child, struct senfs_node **right)
{
    struct senfs_key sep;
    int r = new_node(fs, t, senfs_level(child->d), right);

    if (r) return r;
    senfs_int_move((*right)->d, child->d, senfs_nitems(child->d) - SENFS_INT_MIN, true);
    senfs_node_key((*right)->d, 0, &sep);
    senfs_int_insert(parent->d, idx + 1, &sep, (*right)->addr, txgen(fs));
    return 0;
}

/* Split `leaf` so that an item of `need` bytes with key k fits; *target is the half it belongs to.
 * The split point is chosen on the items as they will be after the insert, at half of the used bytes.
 * With `append` (the item goes behind everything in the last leaf of the tree) the leaf stays as it is and
 * the item starts a new one: keys that only grow then fill their leaves instead of leaving them half empty. */
static int split_leaf(struct senfs *fs, struct senfs_tree *t, struct senfs_node *parent, unsigned idx,
                      struct senfs_node *leaf, const struct senfs_key *k, unsigned need,
                      struct senfs_node **target, bool append)
{
    unsigned n = senfs_nitems(leaf->d), total = senfs_leaf_used(leaf->d) + need, acc = 0, left = n, keep;
    struct senfs_node *right;
    struct senfs_key sep;
    bool exact, new_left;
    unsigned pos = senfs_node_search(leaf->d, k, &exact);
    int r;

    for (unsigned v = 0; v <= n; v++) {
        acc += v == pos ? need : senfs_leaf_item_size(leaf->d, v < pos ? v : v - 1);
        if (acc * 2 >= total) {
            left = v + 1;
            break;
        }
    }
    if (left > n || append) left = n;                    /* the right half gets at least one item */
    new_left = pos < left;
    keep = new_left ? left - 1 : left;                   /* existing items that stay */
    r = new_node(fs, t, 0, &right);
    if (r) return r;
    senfs_leaf_append(right->d, leaf->d, keep, n);
    senfs_leaf_keep(leaf->d, 0, keep, fs->scratch);
    if (!new_left && pos == keep) sep = *k;
    else senfs_node_key(right->d, 0, &sep);
    senfs_int_insert(parent->d, idx + 1, &sep, right->addr, txgen(fs));
    *target = new_left ? leaf : right;
    return SENFS_LEAF_CAP - senfs_leaf_used((*target)->d) >= need ? 0 : SENFS_ERR_CORRUPT;
}

static int insert(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, const void *val,
                  uint32_t len)
{
    unsigned need = SENFS_SLOT_SIZE + len, pos;
    struct senfs_node *node, *child, *right;
    struct senfs_key rk;
    bool exact, full, last = true;                       /* last: on the rightmost path of the tree */
    int r, i;

    r = cow_root(fs, t, &node);
    if (r) return r;
    if (senfs_level(node->d)) {
        full = senfs_nitems(node->d) == SENFS_INT_MAX;
    } else {
        senfs_node_search(node->d, k, &exact);
        if (exact) return SENFS_ERR_EXIST;
        full = SENFS_LEAF_CAP - senfs_leaf_used(node->d) < need;
    }
    if (full) {
        r = grow_root(fs, t, &node);
        if (r) return r;
    }
    while (senfs_level(node->d) > 0) {
        pos = senfs_node_search(node->d, k, &exact);
        i = exact ? (int)pos : (int)pos - 1;
        if (i < 0) {
            i = 0;                                       /* smaller than everything: lower the bound */
            senfs_int_set_key(node->d, 0, k);
        }
        r = cow_child(fs, t, node, (unsigned)i, &child);
        if (r) return r;
        if (senfs_level(child->d) > 0) {
            if (senfs_nitems(child->d) == SENFS_INT_MAX) {
                r = split_internal(fs, t, node, (unsigned)i, child, &right);
                if (r) return r;
                senfs_node_key(right->d, 0, &rk);
                if (senfs_key_cmp(k, &rk) >= 0) {
                    child = right;
                    i++;
                }
            }
        } else if (SENFS_LEAF_CAP - senfs_leaf_used(child->d) < need) {
            senfs_node_search(child->d, k, &exact);
            if (exact) return SENFS_ERR_EXIST;
            pos = senfs_node_search(child->d, k, &exact);
            r = split_leaf(fs, t, node, (unsigned)i, child, k, need, &child,
                           last && (unsigned)i + 1 == senfs_nitems(node->d) && pos == senfs_nitems(child->d));
            if (r) return r;
        }
        last = last && (unsigned)i + 1 == senfs_nitems(node->d);
        node = child;
    }
    pos = senfs_node_search(node->d, k, &exact);
    if (exact) return SENFS_ERR_EXIST;
    senfs_leaf_insert(node->d, pos, k, val, len);
    return 0;
}

int senfs_bt_insert(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, const void *val,
                    uint32_t len)
{
    int r;

    if (len > SENFS_MAX_VALUE || !t->exists) return SENFS_ERR_INVAL;
    r = senfs_alloc_prefetch(fs, senfs_bt_cost(t));
    if (r) return senfs_tx_fail(fs, r);
    senfs_op_enter(fs);
    r = insert(fs, t, k, val, len);
    return r == SENFS_ERR_EXIST ? r : senfs_tx_fail(fs, r);
}

/* ---- delete ---- */

/* The root has one child left: the child becomes the root. */
static int collapse_root(struct senfs *fs, struct senfs_tree *t, struct senfs_node *root,
                         struct senfs_node *child)
{
    uint64_t addr = root->addr;

    t->addr = child->addr;
    t->gen = txgen(fs);
    t->level--;
    t->nodes--;
    senfs_node_discard(fs, root);
    return senfs_free_range(fs, addr, 1);
}

/* Items to move from `sib` into the smaller `child` so that the two leaves are about even. */
static unsigned leaf_share(const uint8_t *child, const uint8_t *sib, bool sib_left)
{
    unsigned cu = senfs_leaf_used(child), su = senfs_leaf_used(sib), ns = senfs_nitems(sib), m = 0;

    while (m < ns) {
        unsigned sz = senfs_leaf_item_size(sib, sib_left ? ns - 1 - m : m);

        if (cu + sz > su - sz) break;
        cu += sz;
        su -= sz;
        m++;
    }
    return m;
}

/* *childp (entry *idx of parent, already writable) is too empty: merge it with a sibling, or take items
 * from the sibling when the two do not fit in one node. Afterwards *childp still holds every key it held
 * before and *idx is its entry. */
static int fix_child(struct senfs *fs, struct senfs_tree *t, struct senfs_node *parent, unsigned *idx,
                     struct senfs_node **childp)
{
    struct senfs_node *child = *childp, *sib, *l, *rt;
    unsigned i = *idx, si, m, ns;
    bool leaf = senfs_level(child->d) == 0, sib_left, merge;
    struct senfs_key key;
    uint64_t addr;
    int r;

    if (senfs_nitems(parent->d) < 2) return 0;
    sib_left = i > 0;
    si = sib_left ? i - 1 : i + 1;
    r = read_child(fs, t, parent, si, &sib);
    if (r) return r;
    /* Internal nodes are merged only if the result is not full. A node that splits gives SENFS_INT_MIN and
     * SENFS_INT_MIN + 1 entries, which a merge into a full node would undo at once; the next insert would split
     * it again, and in a commit's replay every such turn adds to the lists being replayed (senfs-design.md,
     * "Why a commit's replay ends"). */
    merge = leaf ? senfs_leaf_used(child->d) + senfs_leaf_used(sib->d) <= SENFS_LEAF_CAP
                 : senfs_nitems(child->d) + senfs_nitems(sib->d) < SENFS_INT_MAX;
    if (merge && !sib_left) {
        /* The right sibling is only read, so it needs no copy. */
        l = child;
        rt = sib;
    } else {
        r = cow_child(fs, t, parent, si, &sib);
        if (r) return r;
        l = sib_left ? sib : child;
        rt = sib_left ? child : sib;
    }
    if (merge) {
        if (rt->dirty) {                                 /* emptied below, then dropped */
            r = senfs_save_node(fs, rt);
            if (r) return r;
        }
        if (leaf) senfs_leaf_append(l->d, rt->d, 0, senfs_nitems(rt->d));
        else senfs_int_move(l->d, rt->d, senfs_nitems(rt->d), false);
        addr = rt->addr;
        senfs_node_discard(fs, rt);                      /* also when clean: its copy here was emptied */
        senfs_int_delete(parent->d, sib_left ? i : si);
        t->nodes--;
        *childp = l;
        *idx = sib_left ? si : i;
        return senfs_free_range(fs, addr, 1);
    }
    ns = senfs_nitems(sib->d);
    if (leaf) {
        m = leaf_share(child->d, sib->d, sib_left);
        if (sib_left) {
            memset(fs->scratch, 0, SENFS_BLOCK_SIZE);
            memcpy(fs->scratch, child->d, SENFS_NODE_HDR);
            senfs_put16(fs->scratch + NH_NITEMS, 0);
            senfs_leaf_append(fs->scratch, sib->d, ns - m, ns);
            senfs_leaf_append(fs->scratch, child->d, 0, senfs_nitems(child->d));
            memcpy(child->d, fs->scratch, SENFS_BLOCK_SIZE);
            senfs_leaf_keep(sib->d, 0, ns - m, fs->scratch);
        } else {
            senfs_leaf_append(child->d, sib->d, 0, m);
            senfs_leaf_keep(sib->d, m, ns, fs->scratch);
        }
    } else {
        m = (ns - senfs_nitems(child->d) + 1) / 2;  /* rounded up: at least one entry comes over */
        senfs_int_move(child->d, sib->d, m, sib_left);
    }
    senfs_node_key(rt->d, 0, &key);
    senfs_int_set_key(parent->d, sib_left ? i : si, &key);
    return 0;
}

static int delete(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k)
{
    struct senfs_node *node, *child, *parent = NULL;
    unsigned pos, pidx = 0, i;
    bool exact, last = true;                             /* last: on the rightmost path of the tree */
    int r;

    r = cow_root(fs, t, &node);
    if (r) return r;
    while (senfs_level(node->d) > 0) {
        pos = senfs_node_search(node->d, k, &exact);
        if (!exact && pos == 0) return SENFS_ERR_CORRUPT;
        i = exact ? pos : pos - 1;
        last = last && i + 1 == senfs_nitems(node->d);
        r = cow_child(fs, t, node, i, &child);
        if (r) return r;
        if (senfs_level(child->d) > 0 && senfs_nitems(child->d) <= SENFS_INT_MIN) {
            r = fix_child(fs, t, node, &i, &child);
            if (r) return r;
        }
        if (node->addr == t->addr && senfs_nitems(node->d) == 1) {
            r = collapse_root(fs, t, node, child);
            if (r) return r;
            parent = NULL;
        } else {
            parent = node;
            pidx = i;
        }
        node = child;
    }
    pos = senfs_node_search(node->d, k, &exact);
    if (!exact) return SENFS_ERR_CORRUPT;
    senfs_leaf_delete(node->d, pos);
    /* The last leaf of the tree may be as empty as it likes, short of empty: refilling it from its
     * neighbour would undo the dense packing of keys that only grow. */
    if (parent && senfs_leaf_used(node->d) < SENFS_LEAF_MIN && !(last && senfs_nitems(node->d))) {
        r = fix_child(fs, t, parent, &pidx, &node);
        if (r) return r;
        if (parent->addr == t->addr && senfs_nitems(parent->d) == 1) return collapse_root(fs, t, parent, node);
    }
    return 0;
}

int senfs_bt_delete(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k)
{
    int r = senfs_bt_lookup(fs, t, k, SENFS_EQ, NULL, NULL, 0, NULL);

    if (r) return r == SENFS_ERR_NOENT ? r : senfs_tx_fail(fs, r);
    r = senfs_alloc_prefetch(fs, senfs_bt_cost(t));
    if (r) return senfs_tx_fail(fs, r);
    senfs_op_enter(fs);
    return senfs_tx_fail(fs, delete(fs, t, k));
}

/* ---- replace ---- */

#define PUT_NEEDS_ROOM 1                                 /* put_in_leaf(): nothing stored, the leaf cannot take it */

/* Store the value of k, new or instead of the one it has, when its leaf can take that as it is: with room for
 * what is added and, for a shorter value, without getting too empty. One walk; only the path is copied. */
static int put_in_leaf(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, const void *val,
                       uint32_t len)
{
    struct senfs_node *node, *child;
    unsigned pos, old, used;
    bool exact, last = true;                             /* last: on the rightmost path of the tree */
    int r;

    r = cow_root(fs, t, &node);
    if (r) return r;
    while (senfs_level(node->d) > 0) {
        pos = senfs_node_search(node->d, k, &exact);
        if (!exact && pos == 0) senfs_int_set_key(node->d, 0, k);    /* smaller than everything: lower the bound */
        else if (!exact) pos--;
        last = last && pos + 1 == senfs_nitems(node->d);
        r = cow_child(fs, t, node, pos, &child);
        if (r) return r;
        node = child;
    }
    pos = senfs_node_search(node->d, k, &exact);
    used = senfs_leaf_used(node->d);
    if (!exact) {
        if (SENFS_LEAF_CAP - used < SENFS_SLOT_SIZE + len) return PUT_NEEDS_ROOM;
        senfs_leaf_insert(node->d, pos, k, val, len);
        return 0;
    }
    senfs_leaf_val(node->d, pos, &old);
    if (len > old ? SENFS_LEAF_CAP - used < len - old
                  : node->addr != t->addr && !last && used - (old - len) < SENFS_LEAF_MIN) {
        return PUT_NEEDS_ROOM;
    }
    senfs_leaf_replace(node->d, pos, val, len);
    return 0;
}

int senfs_bt_put(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, const void *val,
                 uint32_t len)
{
    int r;

    if (len > SENFS_MAX_VALUE || !t->exists) return SENFS_ERR_INVAL;
    r = senfs_alloc_prefetch(fs, senfs_bt_cost(t));
    if (r) return senfs_tx_fail(fs, r);
    senfs_op_enter(fs);
    r = put_in_leaf(fs, t, k, val, len);
    if (r != PUT_NEEDS_ROOM) return senfs_tx_fail(fs, r);
    /* Rare: the leaf has to be split, or refilled from its neighbour. */
    r = senfs_bt_delete(fs, t, k);
    return r && r != SENFS_ERR_NOENT ? r : senfs_bt_insert(fs, t, k, val, len);
}

int senfs_bt_create(struct senfs *fs, struct senfs_tree *t)
{
    struct senfs_node *n;
    int r = senfs_alloc_prefetch(fs, 1);

    if (r) return senfs_tx_fail(fs, r);
    senfs_op_enter(fs);
    t->nodes = 0;
    r = new_node(fs, t, 0, &n);
    if (r) return senfs_tx_fail(fs, r);
    t->exists = true;
    t->addr = n->addr;
    t->gen = txgen(fs);
    t->level = 0;
    t->root_dirty = true;
    fs->tx_changed = true;
    return 0;
}
