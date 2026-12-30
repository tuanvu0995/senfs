/* SenFS superblock ring, mkfs, mount and unmount (docs/senfs-format.md sections 2, 3 and 8). */
#include "senfs_internal.h"

static const uint32_t tree_ids[SENFS_T_COUNT] = {
    SENFS_TREE_ROOT, SENFS_TREE_FREE, SENFS_TREE_SHARED, SENFS_TREE_FS, SENFS_TREE_TEST, SENFS_TREE_CSUM
};

void senfs_rootptr_put(uint8_t *p, const struct senfs_tree *t)
{
    memset(p, 0, SENFS_ROOT_PTR_SIZE);
    senfs_put64(p + RP_ADDR, t->addr);
    senfs_put64(p + RP_GENERATION, t->gen);
    senfs_put64(p + RP_NODES, t->nodes);
    p[RP_LEVEL] = t->level;
}

void senfs_rootptr_get(const uint8_t *p, struct senfs_tree *t)
{
    t->addr = senfs_get64(p + RP_ADDR);
    t->mirror = senfs_get64(p + RP_MIRROR);
    t->gen = senfs_get64(p + RP_GENERATION);
    t->nodes = senfs_get64(p + RP_NODES);
    t->level = p[RP_LEVEL];
    t->exists = true;
    t->root_dirty = false;
}

void senfs_sb_encode(uint8_t *d, const struct senfs_state *s, uint64_t total_blocks, uint64_t grown_middle,
                     const uint8_t *uuid, const char *label)
{
    memset(d, 0, SENFS_BLOCK_SIZE);
    if (grown_middle) {
        senfs_put64(d + SB_INCOMPAT, SENFS_INCOMPAT_GROWN);
        senfs_put64(d + SB_MIDDLE, grown_middle);
    }
    memcpy(d + SB_MAGIC, SENFS_SB_MAGIC, 8);
    senfs_put32(d + SB_VERSION, SENFS_VERSION);
    senfs_put32(d + SB_BLOCK_SIZE, SENFS_BLOCK_SIZE);
    senfs_put32(d + SB_SLOT, (uint32_t)(s->generation % SENFS_SB_SLOTS));
    senfs_put64(d + SB_RO_COMPAT, s->ro_compat);
    senfs_put64(d + SB_GENERATION, s->generation);
    senfs_put64(d + SB_TOTAL_BLOCKS, total_blocks);
    senfs_put64(d + SB_FREE_BLOCKS, s->free_blocks);
    senfs_put64(d + SB_READY_BLOCKS, s->ready_blocks);
    memcpy(d + SB_UUID, uuid, 16);
    senfs_rootptr_put(d + SB_ROOT_TREE, &s->trees[SENFS_T_ROOT]);
    senfs_rootptr_put(d + SB_FREE_TREE, &s->trees[SENFS_T_FREE]);
    senfs_rootptr_put(d + SB_SHARED_TREE, &s->trees[SENFS_T_SHARED]);
    if (s->trees[SENFS_T_CSUM].exists) senfs_rootptr_put(d + SB_CSUM_TREE, &s->trees[SENFS_T_CSUM]);
    senfs_put64(d + SB_PENDING_ITEMS, s->pending_items);
    for (unsigned i = 0; i < SENFS_LABEL_SIZE - 1 && label[i]; i++) d[SB_LABEL + i] = (uint8_t)label[i];
    senfs_put32(d + SB_CRC, senfs_crc32c(0, d + SB_CRC_START, SENFS_BLOCK_SIZE - SB_CRC_START));
}

struct slot_info {
    bool valid;
    bool seen;                               /* was valid when the slots were read (mount) */
    bool unreadable;                         /* the device could not read it (mount) */
    bool wipe;                               /* to be overwritten: an abandoned newer state (mount) */
    bool ro_only;                            /* has an unknown ro_compat bit */
    bool grown;
    uint64_t total, middle;
    uint8_t uuid[16];
    char label[SENFS_LABEL_SIZE];
    struct senfs_state st;
};

/* Decode and validate one slot. Returns 0 when valid, SENFS_ERR_NOTSUP for a good superblock of a format
 * this code does not know, SENFS_ERR_CORRUPT otherwise. */
static int sb_decode(const uint8_t *d, int slot, uint64_t dev_blocks, struct slot_info *o)
{
    memset(o, 0, sizeof(*o));
    if (memcmp(d + SB_MAGIC, SENFS_SB_MAGIC, 8) != 0) return SENFS_ERR_CORRUPT;
    if (senfs_get32(d + SB_CRC) != senfs_crc32c(0, d + SB_CRC_START, SENFS_BLOCK_SIZE - SB_CRC_START)) {
        return SENFS_ERR_CORRUPT;
    }
    if (senfs_get32(d + SB_VERSION) != SENFS_VERSION || (senfs_get64(d + SB_INCOMPAT) & ~SENFS_INCOMPAT_GROWN)) {
        return SENFS_ERR_NOTSUP;
    }
    o->st.generation = senfs_get64(d + SB_GENERATION);
    o->total = senfs_get64(d + SB_TOTAL_BLOCKS);
    if (senfs_get32(d + SB_BLOCK_SIZE) != SENFS_BLOCK_SIZE || senfs_get32(d + SB_SLOT) != (uint32_t)slot ||
        o->st.generation == 0 || o->st.generation % SENFS_SB_SLOTS != (uint64_t)slot ||
        o->total < SENFS_MIN_BLOCKS || o->total > dev_blocks) {
        return SENFS_ERR_CORRUPT;
    }
    o->grown = (senfs_get64(d + SB_INCOMPAT) & SENFS_INCOMPAT_GROWN) != 0;
    o->middle = o->grown ? senfs_get64(d + SB_MIDDLE) : o->total / 2;
    /* Where mkfs put it: not below the middle of the smallest volume, not above the middle of this one. */
    if (o->middle < SENFS_MIN_BLOCKS / 2 || o->middle > o->total / 2) return SENFS_ERR_CORRUPT;
    o->st.ro_compat = senfs_get64(d + SB_RO_COMPAT);
    o->ro_only = (o->st.ro_compat & ~SENFS_RO_COMPAT_DATA_CSUM) != 0;
    o->st.free_blocks = senfs_get64(d + SB_FREE_BLOCKS);
    o->st.ready_blocks = senfs_get64(d + SB_READY_BLOCKS);
    o->st.pending_items = senfs_get64(d + SB_PENDING_ITEMS);
    memcpy(o->uuid, d + SB_UUID, 16);
    memcpy(o->label, d + SB_LABEL, SENFS_LABEL_SIZE - 1);
    senfs_rootptr_get(d + SB_ROOT_TREE, &o->st.trees[SENFS_T_ROOT]);
    senfs_rootptr_get(d + SB_FREE_TREE, &o->st.trees[SENFS_T_FREE]);
    senfs_rootptr_get(d + SB_SHARED_TREE, &o->st.trees[SENFS_T_SHARED]);
    if (o->st.ro_compat & SENFS_RO_COMPAT_DATA_CSUM) {
        senfs_rootptr_get(d + SB_CSUM_TREE, &o->st.trees[SENFS_T_CSUM]);
    }
    for (int i = 0; i < SENFS_T_COUNT; i++) o->st.trees[i].id = tree_ids[i];
    if (o->st.free_blocks > o->total || o->st.ready_blocks > o->st.free_blocks) return SENFS_ERR_CORRUPT;
    o->valid = true;
    return 0;
}

uint64_t senfs_reserve_for(uint64_t total_blocks)
{
    /* 8 MiB, or an eighth of a small volume; never below what one deletion step and the commits after it
     * need (about 1 MiB), unless that is more than a third of the volume. */
    uint64_t lo = total_blocks / 8 < 2048 ? total_blocks / 8 : 2048;
    uint64_t r = total_blocks / 100;

    if (lo < 256) lo = total_blocks / 3 < 256 ? total_blocks / 3 : 256;
    if (r < lo) r = lo;
    if (r > 65536) r = 65536;                                           /* 256 MiB */
    return r;
}

/* ---- probe ---- */

int senfs_probe(const struct senfs_bdev *dev, const struct senfs_mem *mem, struct senfs_probe_info *out)
{
    uint64_t dev_blocks = dev->size(dev->ctx), middle = dev_blocks / 2;
    bool blank = true, magic = false, unsupported = false;
    struct slot_info info;
    uint8_t *d = mem->alloc(mem->ctx, SENFS_BLOCK_SIZE);
    int r = 0;

    memset(out, 0, sizeof(*out));
    if (!d) return SENFS_ERR_NOMEM;
    if (!dev_blocks) r = SENFS_ERR_IO;                   /* nothing can be read: not the same as blank */
    /* Block 0, then the start group, which says where the middle group is, then the middle group. */
    for (int i = -1; !r && i < SENFS_SB_SLOTS; i++) {
        int slot = i < 0 ? -1 : i < SENFS_SB_GROUP ? 2 * i : 2 * (i - SENFS_SB_GROUP) + 1, e;
        uint64_t at = slot < 0 ? 0 : senfs_slot_block(middle, slot);

        if (at >= dev_blocks) continue;
        e = dev->read(dev->ctx, at, 1, d);
        if (e) {
            r = senfs_bdev_err(e);
            break;
        }
        for (unsigned k = 0; blank && k < SENFS_BLOCK_SIZE; k++) blank = d[k] == 0;
        if (slot < 0) continue;
        if (memcmp(d + SB_MAGIC, SENFS_SB_MAGIC, 8) == 0) magic = true;
        e = sb_decode(d, slot, dev_blocks, &info);
        if (e == SENFS_ERR_NOTSUP) unsupported = true;
        if (e || info.st.generation <= out->generation) continue;
        out->generation = info.st.generation;
        out->total_blocks = info.total;
        middle = info.middle;
        memcpy(out->uuid, info.uuid, 16);
        memcpy(out->label, info.label, SENFS_LABEL_SIZE);
    }
    mem->free(mem->ctx, d);
    if (r) return r;
    /* One superblock of a newer kind is enough: the older ones beside it are its past. */
    out->kind = unsupported ? SENFS_PROBE_UNSUPPORTED : out->generation ? SENFS_PROBE_SENFS
              : magic ? SENFS_PROBE_DAMAGED : blank ? SENFS_PROBE_BLANK : SENFS_PROBE_OTHER;
    return 0;
}

/* ---- mkfs ---- */

static int write_node(const struct senfs_bdev *dev, uint8_t *d)
{
    senfs_put32(d + NH_CRC, senfs_crc32c(0, d + NH_CRC_START, SENFS_BLOCK_SIZE - NH_CRC_START));
    return senfs_bdev_err(dev->write(dev->ctx, senfs_get64(d + NH_ADDR), 1, d));
}

int senfs_mkfs(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_mkfs_opts *opts)
{
    /* The first nodes sit right after the start group. */
    enum { ROOT_AT = 5, FREE_AT, SHARED_AT, FS_AT, CSUM_AT };
    static const int at[SENFS_T_COUNT] = { ROOT_AT, FREE_AT, SHARED_AT, FS_AT, 0, CSUM_AT };
    uint64_t first_free = opts->no_data_csum ? CSUM_AT : CSUM_AT + 1;
    uint64_t total = opts->total_blocks ? opts->total_blocks : dev->size(dev->ctx), mid = total / 2;
    struct senfs_key key;
    struct senfs_state st;
    uint8_t val[SENFS_ROOT_PTR_SIZE], *d;
    int r = 0;

    if (total < SENFS_MIN_BLOCKS || total > dev->size(dev->ctx)) return SENFS_ERR_INVAL;
    d = mem->alloc(mem->ctx, SENFS_BLOCK_SIZE);
    if (!d) return SENFS_ERR_NOMEM;
    memset(&st, 0, sizeof(st));
    st.generation = 1;
    st.free_blocks = st.ready_blocks = total - first_free - SENFS_SB_GROUP;
    st.ro_compat = opts->no_data_csum ? 0 : SENFS_RO_COMPAT_DATA_CSUM;
    for (int i = 0; i < SENFS_T_COUNT; i++) {
        st.trees[i].id = tree_ids[i];
        st.trees[i].exists = i != SENFS_T_TEST && (i != SENFS_T_CSUM || !opts->no_data_csum);
        st.trees[i].addr = (uint64_t)at[i];
        st.trees[i].gen = 1;
        st.trees[i].nodes = 1;
    }

    /* Invalidate whatever was there before anything new is written. */
    memset(d, 0, SENFS_BLOCK_SIZE);
    r = senfs_bdev_err(dev->write(dev->ctx, 0, 1, d));
    for (int s = 0; !r && s < SENFS_SB_SLOTS; s++) {
        r = senfs_bdev_err(dev->write(dev->ctx, senfs_slot_block(total / 2, s), 1, d));
    }
    if (!r) r = senfs_bdev_err(dev->flush(dev->ctx));

    if (!r) {
        senfs_node_init(d, ROOT_AT, 1, SENFS_TREE_ROOT, 0);
        key = (struct senfs_key){ SENFS_TREE_FS, SENFS_ITEM_ROOT, 0 };
        senfs_rootptr_put(val, &st.trees[SENFS_T_FS]);
        senfs_leaf_insert(d, 0, &key, val, sizeof(val));
        r = write_node(dev, d);
    }
    if (!r) {
        senfs_node_init(d, FREE_AT, 1, SENFS_TREE_FREE, 0);
        key = (struct senfs_key){ 0, SENFS_ITEM_FREE, first_free };
        senfs_put64(val, mid - first_free);
        senfs_leaf_insert(d, 0, &key, val, 8);
        key.off = mid + SENFS_SB_GROUP;
        senfs_put64(val, total - key.off);
        senfs_leaf_insert(d, 1, &key, val, 8);
        r = write_node(dev, d);
    }
    if (!r) {
        senfs_node_init(d, SHARED_AT, 1, SENFS_TREE_SHARED, 0);
        r = write_node(dev, d);
    }
    if (!r) {
        struct senfs_attr root = { .ino = SENFS_ROOT_INO, .mode = SENFS_S_IFDIR | 0755, .nlink = 2,
                                   .generation = 1, .atime = opts->now, .mtime = opts->now,
                                   .ctime = opts->now, .btime = opts->now };
        uint8_t item[SENFS_INODE_SIZE];

        senfs_node_init(d, FS_AT, 1, SENFS_TREE_FS, 0);
        key = (struct senfs_key){ 0, SENFS_ITEM_INFO, 0 };
        memset(item, 0, sizeof(item));
        senfs_put64(item, SENFS_FIRST_INO);
        senfs_leaf_insert(d, 0, &key, item, SENFS_INFO_SIZE);
        key = (struct senfs_key){ SENFS_ROOT_INO, SENFS_ITEM_INODE, 0 };
        senfs_inode_encode(item, &root);
        senfs_leaf_insert(d, 1, &key, item, sizeof(item));
        r = write_node(dev, d);
    }
    if (!r && !opts->no_data_csum) {
        senfs_node_init(d, CSUM_AT, 1, SENFS_TREE_CSUM, 0);
        r = write_node(dev, d);
    }
    if (!r) r = senfs_bdev_err(dev->flush(dev->ctx));
    if (!r) {
        senfs_sb_encode(d, &st, total, 0, opts->uuid, opts->label);
        r = senfs_bdev_err(dev->write(dev->ctx, senfs_slot_block(total / 2, 1), 1, d));
        if (!r) r = senfs_bdev_err(dev->flush(dev->ctx));
    }
    /* A mount finds the middle group through the start group, or at half the device. A volume smaller than
     * its device needs a second generation, in the start group, to be found at all. */
    if (!r && total < dev->size(dev->ctx)) {
        st.generation = 2;
        senfs_sb_encode(d, &st, total, 0, opts->uuid, opts->label);
        r = senfs_bdev_err(dev->write(dev->ctx, senfs_slot_block(total / 2, 2), 1, d));
        if (!r) r = senfs_bdev_err(dev->flush(dev->ctx));
    }
    mem->free(mem->ctx, d);
    return r;
}

/* ---- mount ---- */

/* Load one of the trees listed in the root tree; a missing test tree is not an error. */
static int load_listed(struct senfs *fs, int idx)
{
    struct senfs_tree *t = &fs->c.trees[idx];
    struct senfs_key key = { tree_ids[idx], SENFS_ITEM_ROOT, 0 };
    uint8_t val[SENFS_ROOT_PTR_SIZE];
    uint32_t len;
    int r = senfs_bt_lookup(fs, &fs->c.trees[SENFS_T_ROOT], &key, SENFS_EQ, NULL, val, sizeof(val), &len);

    t->id = tree_ids[idx];
    t->exists = false;
    if (r == SENFS_ERR_NOENT) return idx == SENFS_T_TEST ? 0 : SENFS_ERR_CORRUPT;
    if (r) return r;
    if (len != SENFS_ROOT_PTR_SIZE) return SENFS_ERR_CORRUPT;
    senfs_rootptr_get(val, t);
    return t->level <= SENFS_MAX_LEVEL ? 0 : SENFS_ERR_CORRUPT;
}

/* Section 8 step 2: the roots of a candidate state must verify. */
static int verify_roots(struct senfs *fs)
{
    struct senfs_node *n;
    int r = 0;

    for (int i = 0; !r && i < SENFS_T_COUNT; i++) {
        struct senfs_tree *t = &fs->c.trees[i];

        if (i == SENFS_T_FS || i == SENFS_T_TEST) r = load_listed(fs, i);
        if ((fs->mount_flags & SENFS_MOUNT_REPAIR) && (i == SENFS_T_FREE || i == SENFS_T_SHARED)) continue;
        if ((fs->mount_flags & SENFS_MOUNT_REPAIR_CSUM) && i == SENFS_T_CSUM) continue;
        if (r || !t->exists) continue;
        if (t->level > SENFS_MAX_LEVEL) return SENFS_ERR_CORRUPT;
        senfs_op_enter(fs);
        r = senfs_node_read(fs, t->addr, t->gen, t->id, t->level, &n);
    }
    if (!r) {
        static const struct senfs_key info = { 0, SENFS_ITEM_INFO, 0 };
        uint8_t val[SENFS_INFO_SIZE];
        uint32_t len;

        r = senfs_bt_lookup(fs, &fs->c.trees[SENFS_T_FS], &info, SENFS_EQ, NULL, val, sizeof(val), &len);
        if (r == SENFS_ERR_NOENT || (!r && len != SENFS_INFO_SIZE)) r = SENFS_ERR_CORRUPT;
        if (!r) fs->c.next_ino = senfs_get64(val);
    }
    return r;
}

/* Read the slots of one group (0: start, 1: middle, which begins at `middle`) into slots[]. *best is the
 * newest generation seen so far; *its_middle follows it. */
static int read_group(struct senfs *fs, struct slot_info *slots, uint8_t *blk, int group, uint64_t middle,
                      uint64_t *best, uint64_t *its_middle)
{
    uint64_t dev_blocks = fs->dev.size(fs->dev.ctx);

    for (int s = group; s < SENFS_SB_SLOTS; s += 2) {
        uint64_t at = senfs_slot_block(middle, s);
        int e;

        if (at >= dev_blocks) continue;
        e = senfs_bdev_err(fs->dev.read(fs->dev.ctx, at, 1, blk));
        if (e == SENFS_ERR_NODEV) return e;
        if (e) {
            slots[s].unreadable = fs->slot_trouble = true;
            continue;
        }
        fs->any_read = true;
        e = sb_decode(blk, s, dev_blocks, &slots[s]);
        /* A superblock of a newer kind means that the volume was changed by newer code. The older states
         * beside it must not be used: a writable mount would give the newer one up. */
        if (e == SENFS_ERR_NOTSUP) return e;
        if (e) continue;
        slots[s].seen = true;
        if (slots[s].st.generation > *best) {
            *best = slots[s].st.generation;
            if (its_middle) *its_middle = slots[s].middle;
        }
    }
    return 0;
}

/* Search the device for a superblock of the middle group: one that lies where it says its group is and whose
 * root tree verifies. *middle is the group's first block, of the newest one found, or 0. */
static int find_middle(struct senfs *fs, uint8_t *blk, uint64_t *middle)
{
    uint64_t dev_blocks = fs->dev.size(fs->dev.ctx), newest = 0;
    struct slot_info info;

    *middle = 0;
    for (uint64_t b = SENFS_MIN_BLOCKS / 2; b < dev_blocks; b++) {
        const struct senfs_tree *root = &info.st.trees[SENFS_T_ROOT];
        uint32_t slot;
        int e = senfs_bdev_err(fs->dev.read(fs->dev.ctx, b, 1, blk));

        if (e == SENFS_ERR_NODEV) return e;
        if (e || memcmp(blk + SB_MAGIC, SENFS_SB_MAGIC, 8) != 0) continue;
        slot = senfs_get32(blk + SB_SLOT);
        if (slot >= SENFS_SB_SLOTS || !(slot & 1) || sb_decode(blk, (int)slot, dev_blocks, &info)) continue;
        if (b != senfs_slot_block(info.middle, (int)slot) || info.st.generation <= newest) continue;
        if (root->addr >= dev_blocks || fs->dev.read(fs->dev.ctx, root->addr, 1, fs->scratch) ||
            senfs_node_verify(fs->scratch, root->addr, root->gen, SENFS_TREE_ROOT, root->level)) {
            continue;
        }
        newest = info.st.generation;
        *middle = info.middle;
    }
    return 0;
}

int senfs_mount(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_mount_opts *opts,
                struct senfs **out)
{
    static const struct senfs_mount_opts defaults = { 0 };
    uint64_t dev_blocks = dev->size(dev->ctx), middle = dev->size(dev->ctx) / 2, best = 0, limit, chosen = 0;
    struct slot_info *slots;
    struct senfs *fs;
    uint8_t *blk;
    int r = 0;

    if (!opts) opts = &defaults;
    limit = opts->max_generation ? opts->max_generation : UINT64_MAX;
    fs = mem->alloc(mem->ctx, sizeof(*fs));
    if (!fs) return SENFS_ERR_NOMEM;
    memset(fs, 0, sizeof(*fs));
    fs->dev = *dev;
    fs->mem = *mem;
    fs->read_only = (opts->flags & SENFS_MOUNT_RDONLY) != 0;
    fs->mount_flags = opts->flags;
    fs->no_tx = (opts->flags & SENFS_MOUNT_REPAIR) != 0;
    slots = senfs_malloc(fs, SENFS_SB_SLOTS * sizeof(*slots));
    blk = senfs_malloc(fs, SENFS_BLOCK_SIZE);
    fs->item_a = senfs_malloc(fs, SENFS_MAX_VALUE);
    fs->item_b = senfs_malloc(fs, SENFS_MAX_VALUE);
    fs->dbuf = senfs_malloc(fs, SENFS_BLOCK_SIZE);
    fs->cs_work = senfs_malloc(fs, (2 * SENFS_CSUM_PER_ITEM + SENFS_STEP_BLOCKS) * 4);
    fs->cs_val = senfs_malloc(fs, SENFS_CSUM_PER_ITEM * 4);
    fs->crcs = senfs_malloc(fs, SENFS_STEP_BLOCKS * sizeof(uint32_t));
    fs->data_error = opts->data_error;
    fs->data_error_ctx = opts->data_error_ctx;
    fs->now = opts->now;
    fs->now_ctx = opts->now_ctx;
    fs->hash_bits = opts->test_hash_bits;
    fs->committed = opts->committed;
    fs->committed_ctx = opts->committed_ctx;
    if (!slots || !blk || !fs->item_a || !fs->item_b || !fs->dbuf || !fs->cs_work || !fs->cs_val || !fs->crcs) {
        r = SENFS_ERR_NOMEM;
    }
    /* The buffer for file data writes: as long as the longest run, or what memory there is for it. */
    fs->run_max = !dev->max_blocks ? 1 : dev->max_blocks < SENFS_MAX_RUN ? dev->max_blocks : SENFS_MAX_RUN;
    fs->io_blocks = fs->run_max < SENFS_MAX_WRITE_RUN ? fs->run_max : SENFS_MAX_WRITE_RUN;
    for (; !r && fs->io_blocks > 1; fs->io_blocks /= 2) {
        fs->iobuf = senfs_malloc(fs, (size_t)fs->io_blocks * SENFS_BLOCK_SIZE);
        if (fs->iobuf) break;
    }
    if (!fs->iobuf) {
        fs->iobuf = fs->dbuf;
        fs->io_blocks = 1;
    }
    if (!r) r = senfs_cache_init(fs, opts->cache_bytes, opts->dirty_bytes);
    if (slots) memset(slots, 0, SENFS_SB_SLOTS * sizeof(*slots));

    /* Start group first: it tells where the middle group is. */
    if (!r) r = read_group(fs, slots, blk, 0, 0, &best, &middle);
    if (!r) r = read_group(fs, slots, blk, 1, middle, &best, NULL);
    if (!r && !best && (fs->mount_flags & SENFS_MOUNT_SCAN)) {
        /* Nothing at the start and nothing at half the device: a grown volume keeps its middle group where
         * mkfs put it, so search for it. */
        r = find_middle(fs, blk, &middle);
        if (!r && middle) {
            fs->scanned = true;
            r = read_group(fs, slots, blk, 1, middle, &best, NULL);
        }
    }
    fs->newest_seen = best;

    /* Newest first, until one has roots that verify. */
    while (!r) {
        int pick = -1;

        for (int s = 0; s < SENFS_SB_SLOTS; s++) {
            if (slots[s].valid && slots[s].st.generation <= limit &&
                (pick < 0 || slots[s].st.generation > slots[pick].st.generation)) {
                pick = s;
            }
        }
        if (pick < 0) {
            /* Corrupt only if everything was read: a slot or a node that could not be read may be good. */
            r = fs->any_read && !fs->slot_trouble && !fs->root_trouble ? SENFS_ERR_CORRUPT : SENFS_ERR_IO;
            break;
        }
        fs->c = slots[pick].st;
        fs->total_blocks = slots[pick].total;
        fs->middle = slots[pick].middle;
        fs->grown = slots[pick].grown;
        memcpy(fs->uuid, slots[pick].uuid, 16);
        memcpy(fs->label, slots[pick].label, SENFS_LABEL_SIZE);
        r = verify_roots(fs);
        if (r == 0) {
            chosen = fs->c.generation;
            if (slots[pick].ro_only) fs->read_only = true;
            break;
        }
        if (r == SENFS_ERR_NOMEM || r == SENFS_ERR_NODEV) break;
        if (r == SENFS_ERR_IO) fs->root_trouble = true;
        r = 0;
        slots[pick].valid = false;
    }

    /* Falling back abandons newer states for good on a read-write mount (step 4). A read error is not
     * proof of damage, so a state that could not be read is never passed over that way, and an unreadable
     * slot, which may hold a newer state, only when the caller asked for an older generation. */
    if (!r && !fs->read_only && (fs->root_trouble || (fs->slot_trouble && !opts->max_generation))) r = SENFS_ERR_IO;
    if (!r && (fs->mount_flags & SENFS_MOUNT_EXACT) && chosen != limit) r = SENFS_ERR_CORRUPT;

    /* Section 8 step 4: slots of abandoned newer states must not be selectable later. */
    if (!r && !fs->read_only) {
        bool wiped = false;

        /* Decide everything before the first write. Slots are judged by what was read above; one that could
         * be read is not read again, so a passing read error cannot cost a good superblock. An unreadable one
         * gets here only when the caller asked for an older generation: it may hold a newer one, so it is
         * tried once more and wiped if it stays unreadable. If it now turns out to hold a state that was
         * asked for, the mount fails instead of giving that state up. */
        for (int s = 0; !r && s < SENFS_SB_SLOTS; s++) {
            struct slot_info *si = &slots[s];
            int e;

            si->wipe = si->seen && si->st.generation > chosen;
            if (!si->unreadable) continue;
            e = senfs_bdev_err(dev->read(dev->ctx, senfs_slot_block(fs->middle, s), 1, fs->scratch));
            if (e == SENFS_ERR_NODEV) {
                r = e;
            } else if (e) {
                si->wipe = true;
            } else {
                e = sb_decode(fs->scratch, s, dev_blocks, si);
                if (e == SENFS_ERR_NOTSUP) r = e;
                if (!e && si->st.generation > chosen) {
                    if (si->st.generation <= limit) r = SENFS_ERR_IO;
                    else si->wipe = true;
                }
            }
        }
        memset(blk, 0, SENFS_BLOCK_SIZE);
        for (int s = 0; !r && s < SENFS_SB_SLOTS; s++) {
            if (!slots[s].wipe) continue;
            r = senfs_bdev_err(dev->write(dev->ctx, senfs_slot_block(fs->middle, s), 1, blk));
            wiped = true;
        }
        if (!r && wiped) r = senfs_bdev_err(dev->flush(dev->ctx));
    }

    if (slots) senfs_mfree(fs, slots);
    if (blk) senfs_mfree(fs, blk);
    if (r) {
        senfs_unmount(fs);
        return r;
    }
    fs->w = fs->c;
    fs->reserve_blocks = senfs_reserve_for(fs->total_blocks);
    if (!fs->read_only && !fs->no_tx) senfs_wb_init(fs, opts->wbuf_bytes);
    senfs_alloc_reset(fs, false);
    *out = fs;
    return 0;
}

void senfs_unmount(struct senfs *fs)
{
    struct senfs_mem mem = fs->mem;

    senfs_save_release(fs);
    senfs_wb_destroy(fs);
    senfs_cache_destroy(fs);
    senfs_mfree(fs, fs->item_a);
    senfs_mfree(fs, fs->item_b);
    if (fs->iobuf != fs->dbuf) senfs_mfree(fs, fs->iobuf);
    senfs_mfree(fs, fs->dbuf);
    senfs_mfree(fs, fs->cs_work);
    senfs_mfree(fs, fs->cs_val);
    senfs_mfree(fs, fs->crcs);
    senfs_rlist_free(fs, &fs->alloc_log);
    senfs_rlist_free(fs, &fs->free_queue);
    mem.free(mem.ctx, fs);
}

void senfs_stat(const struct senfs *fs, struct senfs_info *out)
{
    memset(out, 0, sizeof(*out));
    out->generation = fs->c.generation;
    out->newest_seen = fs->newest_seen;
    out->total_blocks = fs->total_blocks;
    out->free_blocks = fs->c.free_blocks;
    out->ready_blocks = fs->c.ready_blocks;
    out->reserve_blocks = fs->reserve_blocks;
    out->avail_blocks = senfs_tx_avail(fs);
    for (int i = 0; i < 3; i++) out->tree_nodes[i] = fs->c.trees[i].nodes;
    out->pending_items = fs->c.pending_items;
    out->delayed_blocks = senfs_delayed(fs);
    out->cache_nodes = fs->cache_nodes;
    out->cache_peak = fs->cache_peak;
    out->dirty_nodes = fs->dirty_nodes;
    out->commits = fs->commits;
    out->early_commits = fs->early_commits;
    out->commit_failures = fs->commit_failures;
    out->failed_alloc = fs->failed_alloc;
    out->failed_rounds = fs->failed_rounds;
    out->failed_log = fs->failed_log;
    out->failed_queue = fs->failed_queue;
    out->replay_rounds = fs->replay_rounds;
    out->data_errors = fs->data_errors;
    out->error = fs->sticky;
    out->corrupt_seen = fs->corrupt_seen;
    out->data_csum = fs->c.trees[SENFS_T_CSUM].exists;
    out->csum_nodes = out->data_csum ? fs->c.trees[SENFS_T_CSUM].nodes : 0;
    memcpy(out->uuid, fs->uuid, 16);
    memcpy(out->label, fs->label, sizeof(out->label));
    out->wbuf_bytes = (uint64_t)fs->wb_n * fs->wb_cap * SENFS_BLOCK_SIZE;
    out->tx_changed = fs->tx_changed;
    out->read_only = fs->read_only;
    out->tx_open = fs->tx_open;
}
