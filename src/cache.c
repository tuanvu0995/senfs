/* SenFS node cache: tree nodes in memory, found by block address.
 *
 * Clean nodes are on an LRU list and are evicted when the cache is over its target size. Dirty nodes belong
 * to the open transaction, live only here until commit and are never evicted; the dirty cap (tx.c) bounds
 * them. A node handed out stays valid until the next senfs_op_enter(): nodes used by the current operation
 * are skipped by eviction, so the cache may exceed its target by what one operation touches. */
#include "senfs_internal.h"

static size_t bucket_of(const struct senfs *fs, uint64_t addr)
{
    return (size_t)((addr * 0x9E3779B97F4A7C15ull) >> 32) & (fs->nbuckets - 1);
}

static void lru_remove(struct senfs *fs, struct senfs_node *n)
{
    if (n->lprev) n->lprev->lnext = n->lnext;
    else fs->lru_head = n->lnext;
    if (n->lnext) n->lnext->lprev = n->lprev;
    else fs->lru_tail = n->lprev;
    n->lprev = n->lnext = NULL;
}

static void lru_push(struct senfs *fs, struct senfs_node *n)
{
    n->lprev = NULL;
    n->lnext = fs->lru_head;
    if (fs->lru_head) fs->lru_head->lprev = n;
    else fs->lru_tail = n;
    fs->lru_head = n;
}

static struct senfs_node *find(const struct senfs *fs, uint64_t addr)
{
    struct senfs_node *n = fs->buckets[bucket_of(fs, addr)];

    while (n && n->addr != addr) n = n->hnext;
    return n;
}

static void unhash(struct senfs *fs, struct senfs_node *n)
{
    struct senfs_node **pp = &fs->buckets[bucket_of(fs, n->addr)];

    while (*pp != n) pp = &(*pp)->hnext;
    *pp = n->hnext;
    fs->cache_nodes--;
}

static void evict(struct senfs *fs)
{
    struct senfs_node *n = fs->lru_tail;

    while (n && fs->cache_nodes >= fs->cache_max) {
        struct senfs_node *prev = n->lprev;

        if (n->epoch != fs->epoch) {
            lru_remove(fs, n);
            unhash(fs, n);
            senfs_mfree(fs, n);
        }
        n = prev;
    }
}

/* A node object for `addr`, hashed, not yet on the LRU list. Reuses a clean cached node of that address. */
static struct senfs_node *obtain(struct senfs *fs, uint64_t addr)
{
    struct senfs_node *n = find(fs, addr);
    size_t b;

    if (n) {
        if (!n->dirty) lru_remove(fs, n);
        else fs->dirty_nodes--;
        n->dirty = false;
        n->epoch = fs->epoch;
        return n;
    }
    evict(fs);
    n = senfs_malloc(fs, sizeof(*n));
    if (!n) return NULL;
    n->addr = addr;
    n->dirty = false;
    n->born = n->saved = 0;
    n->epoch = fs->epoch;
    n->lprev = n->lnext = NULL;
    b = bucket_of(fs, addr);
    n->hnext = fs->buckets[b];
    fs->buckets[b] = n;
    fs->cache_nodes++;
    if (fs->cache_nodes > fs->cache_peak) fs->cache_peak = fs->cache_nodes;
    return n;
}

int senfs_cache_init(struct senfs *fs, uint64_t cache_bytes, uint64_t dirty_bytes)
{
    if (!cache_bytes) cache_bytes = 32u << 20;
    if (!dirty_bytes) dirty_bytes = 16u << 20;
    fs->cache_max = (size_t)(cache_bytes / SENFS_BLOCK_SIZE);
    if (fs->cache_max < SENFS_MIN_CACHE) fs->cache_max = SENFS_MIN_CACHE;
    fs->dirty_max = (size_t)(dirty_bytes / SENFS_BLOCK_SIZE);
    if (fs->dirty_max < 8) fs->dirty_max = 8;
    fs->nbuckets = 64;
    while (fs->nbuckets < fs->cache_max && fs->nbuckets < (1u << 20)) fs->nbuckets *= 2;
    fs->buckets = senfs_malloc(fs, fs->nbuckets * sizeof(*fs->buckets));
    fs->scratch = senfs_malloc(fs, SENFS_BLOCK_SIZE);
    if (fs->buckets) memset(fs->buckets, 0, fs->nbuckets * sizeof(*fs->buckets));
    return fs->buckets && fs->scratch ? 0 : SENFS_ERR_NOMEM;
}

void senfs_cache_destroy(struct senfs *fs)
{
    for (size_t b = 0; fs->buckets && b < fs->nbuckets; b++) {
        struct senfs_node *n = fs->buckets[b];

        while (n) {
            struct senfs_node *next = n->hnext;

            senfs_mfree(fs, n);
            n = next;
        }
    }
    senfs_mfree(fs, fs->buckets);
    senfs_mfree(fs, fs->scratch);
    fs->buckets = NULL;
    fs->scratch = NULL;
}

void senfs_op_enter(struct senfs *fs)
{
    fs->epoch++;
}

int senfs_node_verify(const uint8_t *d, uint64_t addr, uint64_t gen, uint32_t tree, int level)
{
    if (senfs_get32(d + NH_MAGIC) != SENFS_NODE_MAGIC) return SENFS_ERR_CORRUPT;
    if (senfs_get32(d + NH_CRC) != senfs_crc32c(0, d + NH_CRC_START, SENFS_BLOCK_SIZE - NH_CRC_START)) {
        return SENFS_ERR_CORRUPT;
    }
    if (senfs_get64(d + NH_ADDR) != addr || senfs_get64(d + NH_GENERATION) != gen) return SENFS_ERR_CORRUPT;
    if (senfs_get32(d + NH_TREE) != tree) return SENFS_ERR_CORRUPT;
    if (level >= 0 && senfs_level(d) != (unsigned)level) return SENFS_ERR_CORRUPT;
    return senfs_node_sane(d) ? 0 : SENFS_ERR_CORRUPT;
}

int senfs_node_read(struct senfs *fs, uint64_t addr, uint64_t gen, uint32_t tree, int level,
                    struct senfs_node **out)
{
    struct senfs_node *n = find(fs, addr);
    int r;

    if (n) {
        /* Verified when it was loaded or created; the pointer must still describe it. */
        if (senfs_get64(n->d + NH_GENERATION) != gen || senfs_get32(n->d + NH_TREE) != tree ||
            (level >= 0 && senfs_level(n->d) != (unsigned)level)) {
            return SENFS_ERR_CORRUPT;
        }
        n->epoch = fs->epoch;
        if (!n->dirty) {
            lru_remove(fs, n);
            lru_push(fs, n);
        }
        *out = n;
        return 0;
    }
    if (addr >= fs->total_blocks || senfs_block_reserved(fs->middle, addr)) return SENFS_ERR_CORRUPT;
    n = obtain(fs, addr);
    if (!n) return SENFS_ERR_NOMEM;
    r = senfs_dev_read(fs, addr, n->d);
    if (!r) r = senfs_node_verify(n->d, addr, gen, tree, level);
    if (r) {
        unhash(fs, n);
        senfs_mfree(fs, n);
        return r;
    }
    lru_push(fs, n);
    *out = n;
    return 0;
}

int senfs_node_new(struct senfs *fs, uint64_t addr, uint32_t tree, unsigned level, struct senfs_node **out)
{
    struct senfs_node *n = obtain(fs, addr);

    if (!n) return SENFS_ERR_NOMEM;
    senfs_node_init(n->d, addr, fs->c.generation + 1, tree, level);
    n->dirty = true;
    n->born = fs->op_id;
    n->saved = 0;
    fs->dirty_nodes++;
    *out = n;
    return 0;
}

void senfs_node_discard(struct senfs *fs, struct senfs_node *n)
{
    if (n->dirty) fs->dirty_nodes--;
    else lru_remove(fs, n);
    unhash(fs, n);
    if (n->dirty && fs->save.active && n->born != fs->op_id) {
        /* It existed before the running step: a rollback must be able to bring it back. */
        n->hnext = fs->save.dropped;
        fs->save.dropped = n;
        return;
    }
    senfs_mfree(fs, n);
}

struct senfs_node *senfs_cache_find(const struct senfs *fs, uint64_t addr)
{
    return find(fs, addr);
}

void senfs_cache_readd(struct senfs *fs, struct senfs_node *n)
{
    size_t b = bucket_of(fs, n->addr);

    n->hnext = fs->buckets[b];
    fs->buckets[b] = n;
    fs->cache_nodes++;
    fs->dirty_nodes++;
}

void senfs_cache_drop_born(struct senfs *fs, uint32_t op)
{
    for (size_t b = 0; b < fs->nbuckets; b++) {
        struct senfs_node **pp = &fs->buckets[b];

        while (*pp) {
            struct senfs_node *n = *pp;

            if (!n->dirty || n->born != op) {
                pp = &n->hnext;
                continue;
            }
            *pp = n->hnext;
            fs->cache_nodes--;
            fs->dirty_nodes--;
            senfs_mfree(fs, n);
        }
    }
}

void senfs_cache_drop_dirty(struct senfs *fs)
{
    for (size_t b = 0; b < fs->nbuckets; b++) {
        struct senfs_node **pp = &fs->buckets[b];

        while (*pp) {
            struct senfs_node *n = *pp;

            if (!n->dirty) {
                pp = &n->hnext;
                continue;
            }
            *pp = n->hnext;
            fs->cache_nodes--;
            fs->dirty_nodes--;
            senfs_mfree(fs, n);
        }
    }
}

static struct senfs_node *find_dirty(const struct senfs *fs, uint64_t addr)
{
    struct senfs_node *n = find(fs, addr);

    return n && n->dirty ? n : NULL;
}

/* Write the dirty node that begins a run of them on the device, and those that follow it: as many to a call as
 * the buffer for file data takes, which nobody holds during a commit. Without that buffer, one at a time. */
static int write_run(struct senfs *fs, struct senfs_node *n)
{
    while (n) {
        uint64_t at = n->addr;
        uint32_t k = 0;
        const uint8_t *from = n->d;
        int r;

        do {
            senfs_put32(n->d + NH_CRC, senfs_crc32c(0, n->d + NH_CRC_START, SENFS_BLOCK_SIZE - NH_CRC_START));
            if (fs->io_blocks > 1) memcpy(fs->iobuf + (size_t)k * SENFS_BLOCK_SIZE, n->d, SENFS_BLOCK_SIZE);
            k++;
            n = find_dirty(fs, at + k);
        } while (n && k < fs->io_blocks);
        if (fs->io_blocks > 1) from = fs->iobuf;
        r = senfs_dev_write_run(fs, at, k, from);
        if (r) return r;
    }
    return 0;
}

/* Every dirty node, neighbours together. The order among them does not matter: all of them are flushed before
 * the superblock that refers to them is written. */
int senfs_cache_write_dirty(struct senfs *fs)
{
    int r;

    for (size_t b = 0; b < fs->nbuckets; b++) {
        for (struct senfs_node *n = fs->buckets[b]; n; n = n->hnext) {
            if (!n->dirty || find_dirty(fs, n->addr - 1)) continue;
            r = write_run(fs, n);
            if (r) return r;
        }
    }
    return 0;
}

void senfs_cache_mark_clean(struct senfs *fs)
{
    for (size_t b = 0; b < fs->nbuckets; b++) {
        for (struct senfs_node *n = fs->buckets[b]; n; n = n->hnext) {
            if (!n->dirty) continue;
            n->dirty = false;
            lru_push(fs, n);
        }
    }
    fs->dirty_nodes = 0;
}
