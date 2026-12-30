/* SenFS node layout: keys, internal entries and the slotted leaf page (docs/senfs-format.md section 4).
 *
 * These functions work on one block in memory and know nothing about trees, the cache or transactions.
 * The mutating ones trust their caller: the node is sane, the position is valid and the item fits. */
#include "senfs_internal.h"

void senfs_key_put(uint8_t *p, const struct senfs_key *k)
{
    senfs_put64(p, k->obj);
    p[8] = k->type;
    senfs_put64(p + 9, k->off);
}

void senfs_key_get(const uint8_t *p, struct senfs_key *k)
{
    k->obj = senfs_get64(p);
    k->type = p[8];
    k->off = senfs_get64(p + 9);
}

int senfs_key_cmp(const struct senfs_key *a, const struct senfs_key *b)
{
    if (a->obj != b->obj) return a->obj < b->obj ? -1 : 1;
    if (a->type != b->type) return a->type < b->type ? -1 : 1;
    if (a->off != b->off) return a->off < b->off ? -1 : 1;
    return 0;
}

static unsigned entry_size(const uint8_t *d) { return senfs_level(d) ? SENFS_INT_ENTRY : SENFS_SLOT_SIZE; }

static uint8_t *entry(const uint8_t *d, unsigned i)
{
    return (uint8_t *)d + SENFS_NODE_HDR + i * entry_size(d);
}

static void set_nitems(uint8_t *d, unsigned n) { senfs_put16(d + NH_NITEMS, (uint16_t)n); }

void senfs_node_init(uint8_t *d, uint64_t addr, uint64_t gen, uint32_t tree, unsigned level)
{
    memset(d, 0, SENFS_BLOCK_SIZE);
    senfs_put32(d + NH_MAGIC, SENFS_NODE_MAGIC);
    senfs_put64(d + NH_ADDR, addr);
    senfs_put64(d + NH_GENERATION, gen);
    senfs_put32(d + NH_TREE, tree);
    d[NH_LEVEL] = (uint8_t)level;
}

void senfs_node_key(const uint8_t *d, unsigned i, struct senfs_key *k)
{
    senfs_key_get(entry(d, i), k);
}

unsigned senfs_node_search(const uint8_t *d, const struct senfs_key *k, bool *exact)
{
    unsigned lo = 0, hi = senfs_nitems(d), size = entry_size(d);
    const uint8_t *first = d + SENFS_NODE_HDR;

    *exact = false;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        const uint8_t *e = first + mid * size;
        uint64_t obj = senfs_get64(e), off;
        bool less;

        /* Most steps are decided by the object alone. */
        if (obj != k->obj) {
            less = obj < k->obj;
        } else if (e[8] != k->type) {
            less = e[8] < k->type;
        } else {
            off = senfs_get64(e + 9);
            if (off == k->off) {
                *exact = true;
                return mid;
            }
            less = off < k->off;
        }
        if (less) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool senfs_node_sane(const uint8_t *d)
{
    unsigned n = senfs_nitems(d), level = senfs_level(d);
    struct senfs_key prev, cur;

    if (senfs_get32(d + NH_MAGIC) != SENFS_NODE_MAGIC || level > SENFS_MAX_LEVEL) return false;
    if (level > 0) {
        if (n == 0 || n > SENFS_INT_MAX) return false;
    } else {
        unsigned slots_end = SENFS_NODE_HDR + n * SENFS_SLOT_SIZE, low = SENFS_BLOCK_SIZE, sum = 0;

        if (slots_end > SENFS_BLOCK_SIZE) return false;
        for (unsigned i = 0; i < n; i++) {
            unsigned off = senfs_get16(entry(d, i) + 17), len = senfs_get16(entry(d, i) + 19);

            if (len == 0) continue;                              /* data_off means nothing then */
            if (len > SENFS_MAX_VALUE || off < slots_end || off + len > SENFS_BLOCK_SIZE) return false;
            if (off < low) low = off;
            sum += len;
        }
        if (sum != SENFS_BLOCK_SIZE - low) return false;         /* values packed, no gaps or overlaps */
    }
    for (unsigned i = 0; i < n; i++) {
        senfs_node_key(d, i, &cur);
        if (i > 0 && senfs_key_cmp(&prev, &cur) >= 0) return false;
        prev = cur;
    }
    return true;
}

/* ---- leaves ---- */

static unsigned slot_off(const uint8_t *d, unsigned i) { return senfs_get16(entry(d, i) + 17); }
static unsigned slot_len(const uint8_t *d, unsigned i) { return senfs_get16(entry(d, i) + 19); }

/* Lowest byte used by a value. */
static unsigned data_start(const uint8_t *d)
{
    unsigned n = senfs_nitems(d), low = SENFS_BLOCK_SIZE;

    for (unsigned i = 0; i < n; i++) {
        if (slot_len(d, i) > 0 && slot_off(d, i) < low) low = slot_off(d, i);
    }
    return low;
}

unsigned senfs_leaf_used(const uint8_t *d)
{
    return senfs_nitems(d) * SENFS_SLOT_SIZE + (SENFS_BLOCK_SIZE - data_start(d));
}

unsigned senfs_leaf_item_size(const uint8_t *d, unsigned i) { return SENFS_SLOT_SIZE + slot_len(d, i); }

const uint8_t *senfs_leaf_val(const uint8_t *d, unsigned i, unsigned *len)
{
    *len = slot_len(d, i);
    return d + slot_off(d, i);
}

void senfs_leaf_insert(uint8_t *d, unsigned pos, const struct senfs_key *k, const void *val, unsigned len)
{
    unsigned n = senfs_nitems(d), off = data_start(d) - len;
    uint8_t *s = entry(d, pos);

    memmove(s + SENFS_SLOT_SIZE, s, (n - pos) * SENFS_SLOT_SIZE);
    senfs_key_put(s, k);
    senfs_put16(s + 17, (uint16_t)off);
    senfs_put16(s + 19, (uint16_t)len);
    if (len) memcpy(d + off, val, len);
    set_nitems(d, n + 1);
}

void senfs_leaf_delete(uint8_t *d, unsigned pos)
{
    unsigned n = senfs_nitems(d), off = slot_off(d, pos), len = slot_len(d, pos), low = data_start(d);
    uint8_t *s = entry(d, pos);

    if (len) {
        /* Close the gap: values below the removed one move up by its length. */
        memmove(d + low + len, d + low, off - low);
        memset(d + low, 0, len);
        for (unsigned i = 0; i < n; i++) {
            if (i != pos && slot_off(d, i) < off) senfs_put16(entry(d, i) + 17, (uint16_t)(slot_off(d, i) + len));
        }
    }
    memmove(s, s + SENFS_SLOT_SIZE, (n - pos - 1) * SENFS_SLOT_SIZE);
    memset(entry(d, n - 1), 0, SENFS_SLOT_SIZE);
    set_nitems(d, n - 1);
}

void senfs_leaf_replace(uint8_t *d, unsigned pos, const void *val, unsigned len)
{
    unsigned n = senfs_nitems(d), old = slot_len(d, pos), low = data_start(d);
    unsigned off = old ? slot_off(d, pos) : low;         /* an empty value has no place yet: it goes lowest */

    if (old != len) {
        /* The value keeps its end; the values below it move by the difference. */
        memmove(d + low + old - len, d + low, off - low);
        if (len < old) memset(d + low, 0, old - len);
        for (unsigned i = 0; i < n; i++) {
            if (i != pos && slot_len(d, i) && slot_off(d, i) < off) {
                senfs_put16(entry(d, i) + 17, (uint16_t)(slot_off(d, i) + old - len));
            }
        }
        off = off + old - len;
        senfs_put16(entry(d, pos) + 17, (uint16_t)off);
        senfs_put16(entry(d, pos) + 19, (uint16_t)len);
    }
    if (len) memcpy(d + off, val, len);
}

void senfs_leaf_append(uint8_t *dst, const uint8_t *src, unsigned from, unsigned to)
{
    unsigned n = senfs_nitems(dst), low = data_start(dst);

    for (unsigned i = from; i < to; i++, n++) {
        unsigned len = slot_len(src, i);
        uint8_t *s = entry(dst, n);

        low -= len;
        memcpy(s, entry(src, i), 17);
        senfs_put16(s + 17, (uint16_t)low);
        senfs_put16(s + 19, (uint16_t)len);
        memcpy(dst + low, src + slot_off(src, i), len);
    }
    set_nitems(dst, n);
}

void senfs_leaf_keep(uint8_t *d, unsigned from, unsigned to, uint8_t *scratch)
{
    memset(scratch, 0, SENFS_BLOCK_SIZE);
    memcpy(scratch, d, SENFS_NODE_HDR);
    set_nitems(scratch, 0);
    senfs_leaf_append(scratch, d, from, to);
    memcpy(d, scratch, SENFS_BLOCK_SIZE);
}

/* ---- internal nodes ---- */

void senfs_int_get(const uint8_t *d, unsigned i, struct senfs_key *k, uint64_t *addr, uint64_t *gen)
{
    const uint8_t *e = entry(d, i);

    if (k) senfs_key_get(e, k);
    *addr = senfs_get64(e + IE_ADDR);
    *gen = senfs_get64(e + IE_GENERATION);
}

uint64_t senfs_int_mirror(const uint8_t *d, unsigned i) { return senfs_get64(entry(d, i) + IE_MIRROR); }

void senfs_int_set_ptr(uint8_t *d, unsigned i, uint64_t addr, uint64_t gen)
{
    senfs_put64(entry(d, i) + IE_ADDR, addr);
    senfs_put64(entry(d, i) + IE_MIRROR, 0);
    senfs_put64(entry(d, i) + IE_GENERATION, gen);
}

void senfs_int_set_key(uint8_t *d, unsigned i, const struct senfs_key *k)
{
    senfs_key_put(entry(d, i), k);
}

void senfs_int_insert(uint8_t *d, unsigned pos, const struct senfs_key *k, uint64_t addr, uint64_t gen)
{
    unsigned n = senfs_nitems(d);
    uint8_t *e = entry(d, pos);

    memmove(e + SENFS_INT_ENTRY, e, (n - pos) * SENFS_INT_ENTRY);
    senfs_key_put(e, k);
    senfs_put64(e + IE_ADDR, addr);
    senfs_put64(e + IE_MIRROR, 0);
    senfs_put64(e + IE_GENERATION, gen);
    set_nitems(d, n + 1);
}

void senfs_int_delete(uint8_t *d, unsigned pos)
{
    unsigned n = senfs_nitems(d);
    uint8_t *e = entry(d, pos);

    memmove(e, e + SENFS_INT_ENTRY, (n - pos - 1) * SENFS_INT_ENTRY);
    memset(entry(d, n - 1), 0, SENFS_INT_ENTRY);
    set_nitems(d, n - 1);
}

void senfs_int_move(uint8_t *dst, uint8_t *src, unsigned count, bool to_front)
{
    unsigned nd = senfs_nitems(dst), ns = senfs_nitems(src);

    if (to_front) {
        memmove(entry(dst, count), entry(dst, 0), nd * SENFS_INT_ENTRY);
        memcpy(entry(dst, 0), entry(src, ns - count), count * SENFS_INT_ENTRY);
        memset(entry(src, ns - count), 0, count * SENFS_INT_ENTRY);
    } else {
        memcpy(entry(dst, nd), entry(src, 0), count * SENFS_INT_ENTRY);
        memmove(entry(src, 0), entry(src, count), (ns - count) * SENFS_INT_ENTRY);
        memset(entry(src, ns - count), 0, count * SENFS_INT_ENTRY);
    }
    set_nitems(dst, nd + count);
    set_nitems(src, ns - count);
}
