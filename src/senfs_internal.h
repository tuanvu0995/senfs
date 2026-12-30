/* SenFS internals shared by the files in src/. Not for users of the library (see senfs.h), except the
 * host tool tool/, which reads nodes to print them.
 *
 * Reading order: super.c (mount), cache.c (nodes in memory), node.c (node layout), btree.c (trees),
 * alloc.c (free space), shared.c (reference counts), tx.c (transactions), kv.c, check.c. */
#pragma once

#include "senfs.h"
#include "senfs_format.h"

/* Trees held open by a mounted volume, as indexes into senfs_state.trees. */
enum { SENFS_T_ROOT, SENFS_T_FREE, SENFS_T_SHARED, SENFS_T_FS, SENFS_T_TEST, SENFS_T_CSUM, SENFS_T_COUNT };

/* On-disk tree ids, in the order of the enum above. */
#define SENFS_TREE_ROOT      1u
#define SENFS_TREE_FREE      2u
#define SENFS_TREE_SHARED    3u
#define SENFS_TREE_CSUM      4u
#define SENFS_TREE_FS        5u
#define SENFS_TREE_TEST      6u

#define SENFS_ITEM_ROOT      0x01u
#define SENFS_ITEM_FREE      0x10u
#define SENFS_ITEM_PENDING   0x11u
#define SENFS_ITEM_SHARED    0x18u
#define SENFS_ITEM_INODE     0x20u
#define SENFS_ITEM_DIRENT    0x21u
#define SENFS_ITEM_BACKREF   0x22u
#define SENFS_ITEM_XATTR     0x23u
#define SENFS_ITEM_ORPHAN    0x24u
#define SENFS_ITEM_INFO      0x25u
#define SENFS_ITEM_SYMLINK   0x26u
#define SENFS_ITEM_CSUM      0x38u

#define SENFS_FIRST_INO      16u             /* first inode number mkfs hands out */
#define SENFS_INODE_SIZE     128u
#define SENFS_INFO_SIZE      32u
#define SENFS_EXTENT_SIZE    24u
#define SENFS_DENT_HDR       11u             /* directory entry before the name */
#define SENFS_ORPHAN_DELETE  1u
#define SENFS_ORPHAN_TRUNC   2u
#define SENFS_STEP_BLOCKS    64u             /* most data blocks one atomic write step allocates */
#define SENFS_MAX_DEPTH      65536u          /* directory nesting the loop checks accept */

/* Inode item field offsets. */
#define IN_MODE 0
#define IN_UID 4
#define IN_GID 8
#define IN_NLINK 12
#define IN_SIZE 16
#define IN_BLOCKS 24
#define IN_FLAGS 32
#define IN_GENERATION 40
#define IN_RDEV 48
#define IN_ATIME 56
#define IN_MTIME 64
#define IN_CTIME 72
#define IN_BTIME 80

/* Mount flags for repair only: do not verify the free-space and shared trees (they are about to be
 * rebuilt), nor the checksum tree; no transaction can be opened on such a mount. */
#define SENFS_MOUNT_REPAIR       0x40000000u
#define SENFS_MOUNT_REPAIR_CSUM  0x20000000u
/* Mount exactly max_generation or fail: what repair found on its first look is what it then changes. */
#define SENFS_MOUNT_EXACT        0x10000000u
/* Search the device for the middle group when no superblock of the start group can be read. */
#define SENFS_MOUNT_SCAN         0x08000000u

#define SENFS_NOMEM_COMMITS  4u              /* commits in a row without memory before the volume is shut */
#define SENFS_REUSE_DELAY    3u              /* commit T frees what generation <= T - 3 released */
#define SENFS_ALLOC_BUF      64              /* free ranges read ahead of the allocation cursor */
#define SENFS_MIN_CACHE      64u             /* smallest node cache, nodes */

struct senfs_tree {
    uint32_t id;
    bool exists;
    bool root_dirty;                         /* root changed in this transaction (root tree item is stale) */
    uint8_t level;
    uint64_t addr;
    uint64_t mirror;                         /* second copy of the root; always 0 (not implemented) */
    uint64_t gen;
    uint64_t nodes;
};

/* Everything a superblock describes. `c` in struct senfs is the committed copy, `w` the working copy. */
struct senfs_state {
    uint64_t generation;
    uint64_t free_blocks;
    uint64_t ready_blocks;
    uint64_t pending_items;
    uint64_t next_ino;                       /* tree info item of the file tree */
    uint64_t ro_compat;                      /* feature bits of the volume */
    struct senfs_tree trees[SENFS_T_COUNT];
};

/* A cached node. `d` is the block as on disk except for the CRC, which is filled in when it is written. */
struct senfs_node {
    uint64_t addr;
    struct senfs_node *hnext;                /* hash chain */
    struct senfs_node *lprev, *lnext;        /* LRU list; dirty nodes are not on it */
    uint32_t epoch;                          /* operation that last used it; such nodes are not evicted */
    uint32_t born;                           /* savepoint in which it became dirty (save.c) */
    uint32_t saved;                          /* savepoint that holds a copy of its earlier content */
    bool dirty;
    uint8_t d[SENFS_BLOCK_SIZE];
};

struct senfs_range {
    uint64_t start;
    uint64_t len;
};

struct senfs_rlist {
    struct senfs_range *v;
    size_t n, cap;
    size_t applied;                          /* entries the commit has already put into the tree */
};

/* The content a dirty node had when the current savepoint was taken. */
struct senfs_undo {
    struct senfs_undo *next;
    uint64_t addr;
    uint8_t d[SENFS_BLOCK_SIZE];
};

/* One run of blocks of the write buffer (wbuf.c); free while got is 0. */
#define SENFS_WB_SLOTS 4u
struct senfs_wslot {
    uint64_t ino;
    uint64_t first;                          /* file block that `start` holds */
    uint64_t start;                          /* device block */
    uint64_t efb, estart, pre;               /* its extent item: key, device block, blocks before the slot's */
    uint32_t got, used;                      /* blocks allocated, of them mapped */
    uint32_t lo, hi;                         /* blocks [lo, hi) are not written yet; lo >= hi: none */
    uint64_t stamp;                          /* last use, to pick the slot to close */
    uint8_t *data;
};

struct senfs {
    struct senfs_bdev dev;
    struct senfs_mem mem;
    uint64_t total_blocks;
    uint64_t middle;                         /* first block of the middle superblock group */
    bool grown;                              /* larger than at mkfs: superblocks record `middle` */
    bool scanned;                            /* the middle group was found by searching (repair mounts) */
    bool any_read;                           /* mount read at least one superblock slot */
    uint64_t reserve_blocks;
    uint64_t newest_seen;
    uint8_t uuid[16];
    char label[SENFS_LABEL_SIZE];
    bool read_only;
    bool no_tx;                              /* repair mount: trees are not trusted, no transactions */
    uint32_t mount_flags;
    bool slot_trouble;                       /* mount could not read a superblock slot */
    bool root_trouble;                       /* mount passed over a state because a node could not be read */
    bool tx_open;
    bool tx_changed;                         /* the open transaction modified something */
    int sticky;                              /* senfs_error(): the volume takes no more changes */
    uint64_t corrupt_seen;

    struct senfs_state c, w;

    /* Node cache (cache.c). */
    struct senfs_node **buckets;
    size_t nbuckets;
    struct senfs_node *lru_head, *lru_tail;  /* head: most recently used */
    size_t cache_nodes, cache_max, cache_peak;
    size_t dirty_nodes, dirty_max;
    uint32_t epoch;
    uint8_t *scratch;                        /* one block, for rebuilding leaves */
    uint8_t *item_a, *item_b;                /* item values being edited (SENFS_MAX_VALUE bytes each) */
    uint8_t *dbuf;                           /* one data block being composed or read */
    uint8_t *iobuf;                          /* io_blocks blocks that file data is written from; may be dbuf */
    uint32_t io_blocks;
    uint32_t run_max;                        /* most blocks per device call, 1..SENFS_MAX_RUN */
    uint8_t *cs_work;                        /* checksum items being merged (csum.c) */
    uint32_t *crcs;                          /* checksums of the blocks one write step makes */
    uint8_t *cs_val;                         /* the checksum item looked up last, for reads */
    uint64_t cs_start;                       /* first block cs_val covers */
    uint32_t cs_n;                           /* checksums in cs_val; 0: nothing cached */
    void (*data_error)(void *ctx, uint64_t ino, uint64_t offset, uint64_t block);
    void *data_error_ctx;
    uint64_t data_errors;
    int64_t (*now)(void *ctx);
    void *now_ctx;
    uint32_t hash_bits;
    void (*committed)(void *ctx, uint64_t generation);
    void *committed_ctx;

    /* Allocator (alloc.c). Allocation walks the free extents once per transaction, from tx_start round
     * to tx_start; everything behind the cursor is allocated. */
    uint64_t tx_start;
    uint64_t scan_pos;
    bool wrapped, exhausted;
    struct senfs_range buf[SENFS_ALLOC_BUF];
    int buf_head, buf_count;
    uint64_t buf_blocks;
    uint64_t tx_alloc, tx_freed;             /* blocks allocated and released by the open transaction */
    uint64_t tx_added;                       /* blocks the open transaction adds to the volume (grow) */
    uint64_t tx_free_items;                  /* ranges released by the open transaction */
    uint64_t pend_seq;
    struct senfs_rlist alloc_log;            /* allocated, not yet removed from the free-space tree */
    struct senfs_rlist free_queue;           /* released, not yet recorded as pending extents */

    uint64_t commits, early_commits, commit_failures;
    unsigned nomem_streak;                  /* commits in a row that failed for memory */
    uint64_t failed_alloc;                  /* bytes of the last allocation that was refused */
    uint64_t failed_rounds, failed_log, failed_queue;   /* the replay when a commit last failed */
    uint64_t replay_rounds;                 /* of the last replay */
    /* A "no space" that commits could not help, so that repeating the call does not commit again (tx.c). */
    uint64_t refused_generation, refused_want;

    /* Write buffer (wbuf.c). */
    struct senfs_wslot wb[SENFS_WB_SLOTS];
    unsigned wb_n;                           /* slots; 0: no buffer */
    uint32_t wb_cap;                         /* blocks per slot */
    uint32_t wb_epoch;                       /* counts slots closed, for those that hold one */
    uint64_t wb_stamp;
    /* Delayed writes (tx.c): space the host holds for data it has not handed over yet. */
    uint64_t delayed_blocks, delayed_nodes;
    bool placing;                            /* inside senfs_write_delayed(): no commit of its own */

    /* Savepoint of the running operation (save.c). */
    struct {
        bool active;
        struct senfs_state w;
        bool tx_changed;
        uint64_t scan_pos;
        bool wrapped, exhausted;
        struct senfs_range buf[SENFS_ALLOC_BUF];
        int buf_head, buf_count;
        uint64_t buf_blocks, tx_alloc, tx_freed, tx_free_items, pend_seq;
        size_t alog_n, alog_applied, fq_n, fq_applied;
        struct senfs_range alog_last[2], fq_last[2];     /* the entries a later push may have grown */
        struct senfs_undo *undo;             /* earlier content of dirty nodes this operation changed */
        struct senfs_node *dropped;          /* dirty nodes this operation removed from the cache */
    } save;
    uint32_t op_id;                          /* number of the current savepoint */
};

/* Worst case number of blocks one insert or delete in `t` allocates: the path is copied, every level may
 * split or pull in a sibling, and the root may grow. */
static inline uint64_t senfs_bt_cost(const struct senfs_tree *t) { return 2u * t->level + 4u; }

/* Length of a NUL-terminated string (the library uses no strlen). */
static inline size_t senfs_strlen(const char *s)
{
    size_t n = 0;

    while (s[n]) n++;
    return n;
}

static inline void *senfs_malloc(struct senfs *fs, size_t n)
{
    void *p = fs->mem.alloc(fs->mem.ctx, n);

    if (!p) fs->failed_alloc = n;
    return p;
}
static inline void senfs_mfree(struct senfs *fs, void *p) { if (p) fs->mem.free(fs->mem.ctx, p); }

/* node.c: keys and node layout. `d` is always a whole block. */
void senfs_key_put(uint8_t *p, const struct senfs_key *k);
void senfs_key_get(const uint8_t *p, struct senfs_key *k);
int senfs_key_cmp(const struct senfs_key *a, const struct senfs_key *b);
static inline unsigned senfs_nitems(const uint8_t *d) { return senfs_get16(d + NH_NITEMS); }
static inline unsigned senfs_level(const uint8_t *d) { return d[NH_LEVEL]; }
void senfs_node_init(uint8_t *d, uint64_t addr, uint64_t gen, uint32_t tree, unsigned level);
void senfs_node_key(const uint8_t *d, unsigned i, struct senfs_key *k);
/* First index whose key is >= k (nitems if none); *exact tells whether that key equals k. */
unsigned senfs_node_search(const uint8_t *d, const struct senfs_key *k, bool *exact);
/* Structural checks that need no context: magic, level, item count, slot and value bounds, key order. */
bool senfs_node_sane(const uint8_t *d);

unsigned senfs_leaf_used(const uint8_t *d);
unsigned senfs_leaf_item_size(const uint8_t *d, unsigned i);       /* slot plus value */
const uint8_t *senfs_leaf_val(const uint8_t *d, unsigned i, unsigned *len);
void senfs_leaf_insert(uint8_t *d, unsigned pos, const struct senfs_key *k, const void *val, unsigned len);
void senfs_leaf_delete(uint8_t *d, unsigned pos);
/* Give item `pos` another value, of any length the leaf has room for. */
void senfs_leaf_replace(uint8_t *d, unsigned pos, const void *val, unsigned len);
/* Append items [from, to) of src to dst. */
void senfs_leaf_append(uint8_t *dst, const uint8_t *src, unsigned from, unsigned to);
/* Keep only items [from, to), using `scratch` (one block). */
void senfs_leaf_keep(uint8_t *d, unsigned from, unsigned to, uint8_t *scratch);

void senfs_int_get(const uint8_t *d, unsigned i, struct senfs_key *k, uint64_t *addr, uint64_t *gen);
uint64_t senfs_int_mirror(const uint8_t *d, unsigned i);     /* second copy of the child; 0: none */
void senfs_int_set_ptr(uint8_t *d, unsigned i, uint64_t addr, uint64_t gen);
void senfs_int_set_key(uint8_t *d, unsigned i, const struct senfs_key *k);
void senfs_int_insert(uint8_t *d, unsigned pos, const struct senfs_key *k, uint64_t addr, uint64_t gen);
void senfs_int_delete(uint8_t *d, unsigned pos);
/* Move `count` entries from the end of src to the front of dst (to_front) or from the front of src to the
 * end of dst. */
void senfs_int_move(uint8_t *dst, uint8_t *src, unsigned count, bool to_front);

/* cache.c */
int senfs_cache_init(struct senfs *fs, uint64_t cache_bytes, uint64_t dirty_bytes);
void senfs_cache_destroy(struct senfs *fs);
/* Start of an operation: nodes obtained from here on stay valid until the next call. */
void senfs_op_enter(struct senfs *fs);
/* Verify a raw block against what its pointer promised. level < 0: any level. */
int senfs_node_verify(const uint8_t *d, uint64_t addr, uint64_t gen, uint32_t tree, int level);
int senfs_node_read(struct senfs *fs, uint64_t addr, uint64_t gen, uint32_t tree, int level,
                    struct senfs_node **out);
/* A new dirty node at `addr`, initialised empty for the open transaction. */
int senfs_node_new(struct senfs *fs, uint64_t addr, uint32_t tree, unsigned level, struct senfs_node **out);
void senfs_node_discard(struct senfs *fs, struct senfs_node *n);
/* For savepoints: look a cached node up, drop the dirty nodes one savepoint created, put a node back. */
struct senfs_node *senfs_cache_find(const struct senfs *fs, uint64_t addr);
void senfs_cache_drop_born(struct senfs *fs, uint32_t op);
void senfs_cache_readd(struct senfs *fs, struct senfs_node *n);
void senfs_cache_drop_dirty(struct senfs *fs);
int senfs_cache_write_dirty(struct senfs *fs);
void senfs_cache_mark_clean(struct senfs *fs);

/* save.c: savepoints. senfs_tx_reserve() takes one before every atomic step; a failure inside the step
 * returns the volume to it, so a failed operation undoes only itself.
 *
 * senfs_tx_fail(fs, r): r is an error met after the step began changing things; the step is rolled back.
 * Returns r. It must only be called between senfs_tx_reserve() and the end of the same step, and nothing
 * may touch a node after it without a new reservation. */
int senfs_tx_fail(struct senfs *fs, int r);
/* tx.c: drop what is not committed and refuse all further changes with a sticky error. Returns it. */
int senfs_give_up(struct senfs *fs, int why);
void senfs_save_begin(struct senfs *fs);
void senfs_save_release(struct senfs *fs);
void senfs_save_rollback(struct senfs *fs);
/* Keep the content of a dirty node before the running step changes it. */
int senfs_save_node(struct senfs *fs, struct senfs_node *n);

/* What a driver's return value means: 0, SENFS_ERR_NODEV, or SENFS_ERR_IO for everything else. */
static inline int senfs_bdev_err(int e) { return !e ? 0 : e == SENFS_ERR_NODEV ? SENFS_ERR_NODEV : SENFS_ERR_IO; }
/* Device calls: 0, SENFS_ERR_IO, or SENFS_ERR_NODEV, which also puts the volume into its sticky state.
 * The _run forms move count consecutive blocks, at most fs->run_max; the others one. */
int senfs_dev_read(struct senfs *fs, uint64_t block, void *buf);
int senfs_dev_write(struct senfs *fs, uint64_t block, const void *buf);
int senfs_dev_read_run(struct senfs *fs, uint64_t block, uint32_t count, void *buf);
int senfs_dev_write_run(struct senfs *fs, uint64_t block, uint32_t count, const void *buf);
int senfs_dev_flush(struct senfs *fs);

/* btree.c. Lookup modes: exact key, greatest key <= k, smallest key >= k. */
enum { SENFS_EQ, SENFS_LE, SENFS_GE };
int senfs_bt_lookup(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, int mode,
                    struct senfs_key *found, void *buf, uint32_t cap, uint32_t *len);
int senfs_bt_insert(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, const void *val,
                    uint32_t len);
int senfs_bt_delete(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k);
int senfs_bt_put(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, const void *val,
                 uint32_t len);
int senfs_bt_create(struct senfs *fs, struct senfs_tree *t);
/* Change bytes [at, at + len) of the value of an item that the open transaction has written. No block is
 * allocated and nothing is read from the device. */
int senfs_bt_poke(struct senfs *fs, struct senfs_tree *t, const struct senfs_key *k, uint32_t at, const void *val,
                  uint32_t len);

/* alloc.c */
void senfs_rlist_free(struct senfs *fs, struct senfs_rlist *l);
void senfs_alloc_reset(struct senfs *fs, bool keep_cursor);
int senfs_alloc_prefetch(struct senfs *fs, uint64_t blocks);
int senfs_alloc_block(struct senfs *fs, uint64_t *addr);
int senfs_alloc_extent(struct senfs *fs, uint64_t want, uint64_t *start, uint64_t *got);
int senfs_free_range(struct senfs *fs, uint64_t start, uint64_t len);
/* Bring the free-space tree up to date with the open transaction; `matured` gets the blocks that moved
 * from pending to free. */
int senfs_alloc_commit(struct senfs *fs, uint64_t *matured);

/* shared.c: add or drop one reference on every block of a range. */
int senfs_ref_inc(struct senfs *fs, uint64_t start, uint64_t len);
int senfs_ref_dec(struct senfs *fs, uint64_t start, uint64_t len);
/* Longest prefix of the range that consists of at most `pieces` runs of equal reference count. */
int senfs_ref_prefix(struct senfs *fs, uint64_t start, uint64_t len, unsigned pieces, uint64_t *prefix);
/* End of the run of equal reference count that starts at pos, cut at `end`; *shared: count is 2 or more. */
int senfs_ref_next_run(struct senfs *fs, uint64_t pos, uint64_t end, uint64_t *run_end, bool *shared);
/* Number of blocks of the range that have exactly one reference. */
int senfs_ref_exclusive(struct senfs *fs, uint64_t start, uint64_t len, uint64_t *blocks);
#define SENFS_REF_TREE_OPS 10u               /* most tree operations one uniform range needs */

/* tx.c. Reserve before an operation: `need` blocks it may allocate, `frees` ranges it may release.
 * `releasing` operations may use the delete reserve. May commit early; never fails after it returns 0. */
int senfs_tx_reserve(struct senfs *fs, uint64_t need, uint64_t frees, bool releasing);
/* The allocatable blocks that call asks for, as the volume is now. */
uint64_t senfs_tx_want(const struct senfs *fs, uint64_t need, uint64_t frees, bool releasing);

/* The blocks of file data that writes can still take (senfs_info.avail_blocks). */
uint64_t senfs_tx_avail(const struct senfs *fs);

static inline uint64_t senfs_delayed(const struct senfs *fs) { return fs->delayed_blocks + fs->delayed_nodes; }

/* kv.c: the blocks a put reserves. */
uint64_t senfs_kv_put_cost(struct senfs *fs);

/* inode.c */
static inline struct senfs_tree *senfs_ft(struct senfs *fs) { return &fs->w.trees[SENFS_T_FS]; }
static inline uint32_t senfs_type(uint32_t mode) { return mode & SENFS_S_IFMT; }
static inline int64_t senfs_now(struct senfs *fs) { return fs->now ? fs->now(fs->now_ctx) : 0; }
void senfs_inode_encode(uint8_t *p, const struct senfs_attr *a);
void senfs_inode_decode(const uint8_t *p, uint64_t ino, struct senfs_attr *a);
int senfs_inode_put(struct senfs *fs, const struct senfs_attr *a);
/* Reserve for one atomic step of the file layer: `fs_ops` inserts or deletes in the file tree that fall on
 * at most `paths` different places of it, `pieces` uniform ranges whose reference count changes (an even
 * number: each change is made on at most two), `data` new data blocks. */
uint64_t senfs_fs_need(const struct senfs *fs, unsigned paths, unsigned fs_ops, unsigned pieces, uint64_t data);
int senfs_fs_reserve(struct senfs *fs, unsigned paths, unsigned fs_ops, unsigned pieces, uint64_t data,
                     bool releasing);
int senfs_orphan_add(struct senfs *fs, uint64_t ino, uint8_t kind);
int senfs_orphan_get(struct senfs *fs, uint64_t ino, uint8_t *kind);

/* dir.c */
uint64_t senfs_name_hash(const struct senfs *fs, const char *name, size_t len);
/* Names and the two items that hold them; used by the operations in dir.c and by the whole-file clone.
 * The item being edited lives in fs->item_a (entries) or fs->item_b (back references). */
bool senfs_name_ok(const char *name, size_t len);
/* Attributes of a directory that can take or lose names. */
int senfs_dir_get(struct senfs *fs, uint64_t dir, struct senfs_attr *a);
int senfs_dent_find(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint64_t *ino, uint32_t *type);
/* Can `name` be added? 0, SENFS_ERR_EXIST or SENFS_ERR_OVERFLOW. */
int senfs_dent_room(struct senfs *fs, uint64_t dir, const char *name, size_t len);
int senfs_dent_add(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint64_t ino, uint32_t type);
/* Remove an entry, or with `replace` point it at another inode. */
int senfs_dent_change(struct senfs *fs, uint64_t dir, const char *name, size_t len, bool replace, uint64_t ino,
                      uint32_t type);
int senfs_bref_room(struct senfs *fs, uint64_t ino, uint64_t parent, size_t len);
int senfs_bref_change(struct senfs *fs, uint64_t ino, uint64_t parent, const char *name, size_t len, bool add);
/* 0 when the back reference (ino, parent) holds `name`, SENFS_ERR_NOENT when not. */
int senfs_bref_has(struct senfs *fs, uint64_t ino, uint64_t parent, const char *name, size_t len);
/* Parent of a directory from its back reference; the root is its own parent. */
int senfs_dir_parent(struct senfs *fs, uint64_t dir, uint64_t *parent);

/* file.c */
/* Find the mapping of file block b: *phys is the device block or 0 for a hole, *run the number of file
 * blocks from b in the same extent or hole (UINT64_MAX for a hole without end). */
int senfs_map_lookup(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t *phys, uint64_t *run);
/* Remove the mapping of file blocks [b, b + n) as far as one reserved step goes (3 file tree operations,
 * 2 pieces); *done >= 1 is how many blocks were handled. Updates a->blocks, not the inode item. */
int senfs_unmap_step(struct senfs *fs, struct senfs_attr *a, uint64_t b, uint64_t n, uint64_t *done);
int senfs_extent_insert(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t start, uint64_t len);
/* The same, joined to the extent before it when the two touch in the file and on the device. */
int senfs_extent_append(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t start, uint64_t n);
/* Is there such an extent before file block b and device block `start`? Then *fb, *pstart, *plen are it. */
bool senfs_extent_before(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t start, uint64_t *fb, uint64_t *pstart,
                         uint64_t *plen);
int senfs_truncate(struct senfs *fs, uint64_t ino, uint64_t size);
/* Remove every extent from file block `first` on, in steps; then the truncate orphan item, if any. */
int senfs_truncate_finish(struct senfs *fs, uint64_t ino, uint64_t first);

/* csum.c: checksums of file data, keyed by device block. All are no-ops on a volume without the feature.
 * add and del take at most SENFS_STEP_BLOCKS blocks. */
static inline bool senfs_has_csum(const struct senfs *fs) { return fs->w.trees[SENFS_T_CSUM].exists; }
int senfs_csum_add(struct senfs *fs, uint64_t start, uint64_t n, const uint32_t *crc);
int senfs_csum_del(struct senfs *fs, uint64_t start, uint64_t n);
/* Replace the checksums of blocks that got theirs in the open transaction. */
int senfs_csum_set(struct senfs *fs, uint64_t start, uint64_t n, const uint32_t *crc);
/* The stored checksum of a block in tree `t` (working or committed). SENFS_ERR_NOENT when there is none. */
int senfs_csum_lookup(struct senfs *fs, struct senfs_tree *t, uint64_t block, uint32_t *crc);
/* Does the block hold what its checksum says? 0 yes (or the volume has none), 1 no, negative: the checksum
 * could not be looked up. Reports nothing. */
int senfs_csum_match(struct senfs *fs, struct senfs_tree *t, uint64_t block, const uint8_t *data);
/* Count a data block that cannot be trusted and tell the data_error hook. Returns SENFS_ERR_IO. */
int senfs_data_bad(struct senfs *fs, uint64_t ino, uint64_t offset, uint64_t block);
/* Read one data block of the open transaction into a library buffer and verify it; a block the device cannot
 * read or that fails its checksum is reported. */
int senfs_data_read(struct senfs *fs, uint64_t ino, uint64_t offset, uint64_t block, uint8_t *buf);
static inline void senfs_csum_forget(struct senfs *fs) { fs->cs_n = 0; }

/* wbuf.c: the write buffer. Flush writes what slots of `ino` (0: all) hold; close also frees them. Neither is
 * called inside an atomic step. senfs_wb_drop forgets the slots of a transaction that is thrown away. */
void senfs_wb_init(struct senfs *fs, uint64_t bytes);
void senfs_wb_destroy(struct senfs *fs);
void senfs_wb_drop(struct senfs *fs);
unsigned senfs_wb_open(const struct senfs *fs);
int senfs_wb_flush(struct senfs *fs, uint64_t ino);
int senfs_wb_close(struct senfs *fs, uint64_t ino);
/* Close the slots of the file whose extent item also maps blocks from before the slot. */
int senfs_wb_close_joined(struct senfs *fs, uint64_t ino);
/* Does an open slot with room left keep the extent item (ino, fb)? It rewrites that item as it fills. */
bool senfs_wb_grows(const struct senfs *fs, uint64_t ino, uint64_t fb);
int senfs_wb_write(struct senfs *fs, uint64_t ino, uint64_t off, const uint8_t *src, size_t len, size_t *done);
/* A free slot, for one block that replaces one on the device: the slot unused longest is closed for it. The
 * caller builds the block in its `data` inside an atomic step and, once the step has mapped device block
 * `start` at file block `b`, hands it over with senfs_wb_hold. A slot that is not handed over stays free. */
int senfs_wb_spare(struct senfs *fs, struct senfs_wslot **out);
void senfs_wb_hold(struct senfs *fs, struct senfs_wslot *s, uint64_t ino, uint64_t b, uint64_t start);

/* fscheck.c: the file tree part of the checker, driven by check.c for every item in key order. */
struct senfs_fsck;
int senfs_fsck_begin(struct senfs *fs, struct senfs_fsck **out,
                     void (*bad)(void *ctx, const char *what, uint64_t a, uint64_t b), void *ctx);
void senfs_fsck_item(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len);
void senfs_fsck_end(struct senfs_fsck *k);

/* alloc.c: put [start, start + len), blocks the volume did not have so far, into the free extents. */
int senfs_alloc_grow(struct senfs *fs, uint64_t start, uint64_t len);
/* tx.c: write the open transaction's state as a new generation even if it changes nothing. */
int senfs_tx_rewrite(struct senfs *fs);

/* repair.c, repair_fs.c */
struct senfs_repair_ctx {
    const struct senfs_repair_opts *opts;
    struct senfs_repair_result *res;
};
void senfs_repair_log(struct senfs_repair_ctx *rc, const char *what, uint64_t a, uint64_t b, const char *name);
/* The second part of repair: fixes in the file tree, in the open transaction of a normally mounted volume. */
int senfs_repair_files(struct senfs *fs, struct senfs_repair_ctx *rc);

/* super.c */
void senfs_rootptr_put(uint8_t *p, const struct senfs_tree *t);
void senfs_rootptr_get(const uint8_t *p, struct senfs_tree *t);
/* grown_middle: 0 for a volume as mkfs made it, else the block where its middle group stayed. */
void senfs_sb_encode(uint8_t *d, const struct senfs_state *s, uint64_t total_blocks, uint64_t grown_middle,
                     const uint8_t *uuid, const char *label);
uint64_t senfs_reserve_for(uint64_t total_blocks);
