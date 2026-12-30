/* SenFS: a copy-on-write file system. The public interface of the library, and the ONLY header a kernel
 * driver or a tool includes; everything in src/ is internal. A change to a call in this file is
 * announced to the users of the library before it lands and named in the commit message.
 *
 * The library has two layers: the storage core (superblock ring, copy-on-write B-trees, block allocation
 * with reference counts, transactions, and a key-value interface on a test tree) and the file layer on top
 * (inodes, directories, file data in extents with checksums, clones, extended attributes). Design:
 * docs/senfs-design.md. On-disk format: docs/senfs-format.md. How a kernel driver uses it:
 * docs/senfs-driver.md.
 *
 * Rules for every call, unless its comment says otherwise:
 *  - Environment. Nothing from a C library but memcpy, memmove, memset and memcmp; all memory comes from
 *    the hooks in struct senfs_mem, which may return NULL at any time.
 *  - Locking. The library is single-threaded: the caller holds one lock per mounted volume around every
 *    call on it, reads included. senfs_probe and senfs_mkfs take a device, not a volume, and need nobody
 *    else to use that device meanwhile.
 *  - Blocking. Any call may read from the device. A call that changes something may also write to it and
 *    may commit, which flushes it twice; so may senfs_tx_commit and senfs_sync, always. With a write buffer
 *    senfs_read may write too: what is buffered for the file, before it reads it.
 *  - Results. 0, or a negative SENFS_ERR_* value (the numbers are those of errno
 *    where one exists). SENFS_ERR_NOSPC and argument errors are decided before
 *    anything changes. A call that fails later undoes only itself: operations that succeeded before it,
 *    committed or not, are unaffected (a call of several steps keeps the steps that completed; its comment
 *    says so). The exceptions are the sticky errors of senfs_error().
 *  - Durability. What a call did is durable once a later senfs_tx_commit or senfs_sync returns 0. A power
 *    cut leaves exactly the state of the last commit that completed. */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum {
    SENFS_ERR_PERM    = -1,     /* not allowed for this kind of file (hard link to a directory) */
    SENFS_ERR_NOENT   = -2,     /* key, name or inode not found */
    SENFS_ERR_IO      = -5,     /* the block device reported an error */
    SENFS_ERR_AGAIN   = -11,    /* a commit is needed and delayed writes forbid it (senfs_delayed_reserve) */
    SENFS_ERR_NOMEM   = -12,
    SENFS_ERR_BUSY    = -16,    /* a transaction is open (or, for a call that needs one, is not) */
    SENFS_ERR_EXIST   = -17,
    SENFS_ERR_NOTDIR  = -20,
    SENFS_ERR_ISDIR   = -21,
    SENFS_ERR_INVAL   = -22,
    SENFS_ERR_FBIG    = -27,    /* beyond the largest file size */
    SENFS_ERR_NOSPC   = -28,
    SENFS_ERR_ROFS    = -30,
    SENFS_ERR_MLINK   = -31,    /* too many links to one inode from one directory, or in total */
    SENFS_ERR_NOTEMPTY = -39,
    SENFS_ERR_NODATA  = -61,    /* no such extended attribute */
    SENFS_ERR_OVERFLOW = -75,   /* too many names with the same hash to store */
    SENFS_ERR_NODEV   = -19,    /* the block device is gone (a device call returned this value) */
    SENFS_ERR_NOTSUP  = -95,    /* unknown format version or feature bit */
    SENFS_ERR_CORRUPT = -117,   /* an on-disk structure failed verification */
    SENFS_ERR_NEEDS_REPAIR = -131       /* the volume stopped accepting changes: run repair */
};

#define SENFS_MAX_VALUE 995u    /* largest item value, bytes */

/* The most blocks one device call moves, whatever max_blocks says: reads go straight into the caller's buffer.
 * Writes go through a buffer of the library's own, allocated at mount, and are shorter. */
#define SENFS_MAX_RUN       256u
#define SENFS_MAX_WRITE_RUN 32u

/* Block device: blocks are 4096 bytes. read and write move the `count` consecutive blocks that start at
 * `block`, 1 <= count <= max_blocks, and return 0 or negative. A failed call says nothing about which of its
 * blocks were moved; SENFS_ERR_NODEV means the device is gone. */
struct senfs_bdev {
    int (*read)(void *ctx, uint64_t block, uint32_t count, void *buf);
    int (*write)(void *ctx, uint64_t block, uint32_t count, const void *buf);
    int (*flush)(void *ctx);
    uint64_t (*size)(void *ctx);            /* device size in blocks */
    void *ctx;
    uint32_t max_blocks;                    /* most blocks per call, 0: 1; capped at SENFS_MAX_RUN */
};

/* Memory hooks. alloc returns NULL on failure; free accepts only pointers from alloc. */
struct senfs_mem {
    void *(*alloc)(void *ctx, size_t size);
    void (*free)(void *ctx, void *ptr);
    void *ctx;
};

struct senfs_key {
    uint64_t obj;
    uint8_t type;
    uint64_t off;
};

/* Item types usable through the key-value interface. */
#define SENFS_ITEM_EXTENT    0x30u          /* value: u64 start, u64 length; holds one reference to the range */
#define SENFS_ITEM_TEST_MIN  0x80u          /* 0x80..0xFF: opaque values */

struct senfs_mkfs_opts {
    uint64_t total_blocks;                  /* 0: use the whole device */
    uint8_t uuid[16];
    char label[32];                         /* volume label, NUL-terminated (at most 31 bytes) */
    int64_t now;                            /* timestamps of the root directory */
    bool no_data_csum;                      /* leave out checksums of file data (for comparison) */
};

#define SENFS_MOUNT_RDONLY   1u

struct senfs_mount_opts {
    uint32_t flags;
    uint64_t cache_bytes;                   /* node cache target, 0: 32 MiB */
    uint64_t dirty_bytes;                   /* dirty nodes that force an early commit, 0: 16 MiB */
    /* Memory for joining small appends, and repeated small writes into one block, in the library (at most 4
     * runs of 256 KiB), taken at mount; 0: no buffer. With it, senfs_write may succeed for data that reaches
     * the device later: at the latest at the next commit. If that write fails, the volume takes no more
     * changes (senfs_error). Without the memory the volume is mounted without the buffer. */
    uint64_t wbuf_bytes;
    uint64_t max_generation;                /* 0: newest; else newest state with generation <= this */
    int64_t (*now)(void *ctx);              /* clock for timestamps, nanoseconds since 1970; NULL: time 0 */
    void *now_ctx;
    uint32_t test_hash_bits;                /* tests only: keep this many bits of name hashes, 0: all 64 */
    /* Called after every commit that became durable, early ones included. It may read the volume and
     * must not change it. */
    void (*committed)(void *ctx, uint64_t generation);
    void *committed_ctx;
    /* Called when the device cannot read a data block or it fails its checksum: the inode, the byte offset
     * of the block in the file and the device block. The call that needed the block fails with
     * SENFS_ERR_IO. (A scrub reports such blocks through its own callback.) */
    void (*data_error)(void *ctx, uint64_t ino, uint64_t offset, uint64_t block);
    void *data_error_ctx;
};

struct senfs_info {
    uint64_t generation;                    /* last committed generation */
    uint64_t newest_seen;                   /* highest generation of a valid slot at mount */
    uint64_t total_blocks;
    uint64_t free_blocks;                   /* committed: free plus pending */
    uint64_t ready_blocks;                  /* committed: allocatable */
    uint64_t reserve_blocks;                /* kept back for operations that release space */
    uint64_t avail_blocks;                  /* file data that writes can still take, after a commit: never more
                                               (many small files get less: their metadata takes space too) */
    uint64_t tree_nodes[3];                 /* committed node counts: root, free-space, shared tree */
    uint64_t pending_items;
    uint64_t delayed_blocks;                /* held for delayed writes, data and tree nodes */
    uint64_t cache_nodes;                   /* nodes in the cache now */
    uint64_t cache_peak;                    /* most nodes ever in the cache */
    uint64_t dirty_nodes;
    uint64_t commits;                       /* commits since mount */
    uint64_t early_commits;                 /* of those, forced by the dirty cap or to recover space */
    uint64_t commit_failures;               /* commits that failed */
    /* For a diagnosis after a failed commit: the bytes of the last refused allocation, how far the replay of the
     * allocation lists had come and how long they were. */
    uint64_t failed_alloc, failed_rounds, failed_log, failed_queue;
    uint64_t replay_rounds;                 /* rounds of the last commit's replay */
    int error;                              /* the sticky error, as senfs_error() */
    uint64_t corrupt_seen;                  /* operations that met a damaged tree node since mount */
    uint64_t data_errors;                   /* data blocks reported to data_error since mount */
    uint64_t csum_nodes;                    /* nodes of the checksum tree (0 without the feature) */
    bool data_csum;                         /* the volume has data checksums */
    uint64_t wbuf_bytes;                    /* memory the write buffer holds */
    uint8_t uuid[16];
    char label[32];
    bool read_only;
    bool tx_open;
    bool tx_changed;                        /* the open transaction has something to commit */
};

struct senfs;

/* What is on a device, from block 0 and the eight superblock slots alone. Needs memory for one block and
 * no lock; writes nothing. Returns 0 (the answer is in *out) or an error if the device cannot be read. */
enum {
    SENFS_PROBE_OTHER = 0,                  /* not SenFS, and not blank */
    SENFS_PROBE_SENFS,                      /* at least one valid superblock: mount it */
    SENFS_PROBE_DAMAGED,                    /* the superblock magic is there but no superblock is valid */
    SENFS_PROBE_UNSUPPORTED,                /* a valid superblock of a version or feature this code lacks */
    SENFS_PROBE_BLANK                       /* all nine blocks are zero */
};
struct senfs_probe_info {
    int kind;
    uint64_t generation;                    /* SENFS: of the newest valid superblock */
    uint64_t total_blocks;
    uint8_t uuid[16];
    char label[32];
};
int senfs_probe(const struct senfs_bdev *dev, const struct senfs_mem *mem, struct senfs_probe_info *out);

/* Format. Usable from a kernel: needs memory for one block; writes block 0, the superblock slots and the
 * first tree nodes (15 blocks) and flushes twice. Whatever was on the device is gone. */
int senfs_mkfs(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_mkfs_opts *opts);
int senfs_mount(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_mount_opts *opts,
                struct senfs **out);
/* Make the volume take in more of its device: new_total_blocks is its new size, at most what the device's
 * size() says now. An open transaction is committed first and one is open again afterwards; the growth is one
 * commit of its own, so a power cut leaves the old size or the new one. The same size does nothing.
 * SENFS_ERR_INVAL: smaller than the volume, or larger than the device; SENFS_ERR_ROFS; SENFS_ERR_NOMEM,
 * SENFS_ERR_NOSPC, SENFS_ERR_IO or the sticky error: the volume keeps its old size (after a failed
 * superblock write the device may hold the new one, complete). A grown volume records an incompatible
 * feature: code from before senfs_grow refuses it. */
int senfs_grow(struct senfs *fs, uint64_t new_total_blocks);
/* Releases everything. An open transaction is aborted, not committed. */
void senfs_unmount(struct senfs *fs);
void senfs_stat(const struct senfs *fs, struct senfs_info *out);
/* The sticky error of the volume: 0, or the reason it no longer accepts changes until it is mounted again
 * (SENFS_ERR_IO: a write or flush failed during a commit; SENFS_ERR_NODEV: the device is gone;
 * SENFS_ERR_NEEDS_REPAIR: its allocation metadata is damaged; SENFS_ERR_NOMEM: several commits in a row found
 * no memory; SENFS_ERR_OVERFLOW: a commit would not end). Every changing call and every commit
 * returns this value from then on; what was not committed is lost; reads keep working where they can. */
int senfs_error(const struct senfs *fs);

/* Transactions. Exactly one may be open, and every changing call needs it. Changes become durable at
 * commit. The library also commits on its own inside a changing call, before one of its atomic steps, when
 * the dirty cap is reached, or when it would answer SENFS_ERR_NOSPC and a commit helps (released blocks come
 * back, or a large transaction weighs less on the reservation). So a commit can fall between any two calls.
 *
 * senfs_tx_commit: on success the transaction is closed. If it fails before writing (SENFS_ERR_NOMEM, or
 * SENFS_ERR_IO because a tree node could not be read) the transaction stays open with all its changes and
 * can be committed again. If a write or flush fails, the changes are lost and the volume enters its sticky
 * error state (senfs_error). A commit with nothing to commit writes nothing.
 * senfs_tx_abort: drops everything since the last commit (which may be later than the begin, see above). */
int senfs_tx_begin(struct senfs *fs);
int senfs_tx_commit(struct senfs *fs);
int senfs_tx_abort(struct senfs *fs);

/* Key-value interface on the test tree (tree 6). Reads need no transaction; changes need an open one.
 * put stores an opaque value (type 0x80..0xFF), replacing an existing one. put_extent allocates up to
 * `blocks` contiguous blocks and stores an extent item for them at a new key; *got is the length allocated.
 * clone copies an item to a new key and, for an extent item, adds a reference to its blocks. del removes an
 * item and, for an extent item, drops its reference (the blocks are released with the last one).
 * next finds the first item with key >= *from. Values longer than `cap` are truncated; *len is the full
 * length. */
int senfs_kv_put(struct senfs *fs, const struct senfs_key *key, const void *val, uint32_t len);
int senfs_kv_put_extent(struct senfs *fs, const struct senfs_key *key, uint64_t blocks, uint64_t *got);
int senfs_kv_clone(struct senfs *fs, const struct senfs_key *src, const struct senfs_key *dst);
int senfs_kv_del(struct senfs *fs, const struct senfs_key *key);
int senfs_kv_get(struct senfs *fs, const struct senfs_key *key, void *buf, uint32_t cap, uint32_t *len);
int senfs_kv_next(struct senfs *fs, const struct senfs_key *from, struct senfs_key *found, void *buf,
                  uint32_t cap, uint32_t *len);

/* ---- Files ----
 *
 * Inodes are named by number; SENFS_ROOT_INO is the root directory. The library stores owners and modes but
 * does not check permissions: that is the caller's job. Every call that changes something needs an open
 * transaction and is atomic unless noted; data and metadata become durable at commit (fsync is a commit).
 * Names are 1 to SENFS_NAME_MAX bytes without '/' or NUL; "." and ".." are understood by senfs_lookup only. */
#define SENFS_ROOT_INO      2u
#define SENFS_NAME_MAX      255u
#define SENFS_SYMLINK_MAX   995u
#define SENFS_MAX_FILE_SIZE 0x7FFFFFFFFFFFF000ull

#define SENFS_S_IFMT   0170000u
#define SENFS_S_IFREG  0100000u
#define SENFS_S_IFDIR  0040000u
#define SENFS_S_IFLNK  0120000u
#define SENFS_S_IFCHR  0020000u
#define SENFS_S_IFBLK  0060000u
#define SENFS_S_IFIFO  0010000u
#define SENFS_S_IFSOCK 0140000u

struct senfs_attr {
    uint64_t ino;
    uint32_t mode;                          /* type and permission bits */
    uint32_t uid, gid;
    uint32_t nlink;
    uint64_t size;
    uint64_t blocks;                        /* 4096-byte blocks mapped by the file */
    uint64_t flags;
    uint64_t generation;
    uint64_t rdev;
    int64_t atime, mtime, ctime, btime;     /* nanoseconds since 1970 */
};

int senfs_getattr(struct senfs *fs, uint64_t ino, struct senfs_attr *out);

/* Change the fields selected by `mask`. SENFS_SET_SIZE truncates or extends a regular file; shrinking a
 * large file spans several transactions (an orphan item makes it resume after a crash). */
#define SENFS_SET_MODE   1u                 /* permission bits only; the type cannot change */
#define SENFS_SET_UID    2u
#define SENFS_SET_GID    4u
#define SENFS_SET_SIZE   8u
#define SENFS_SET_ATIME  16u
#define SENFS_SET_MTIME  32u
#define SENFS_SET_FLAGS  64u
int senfs_setattr(struct senfs *fs, uint64_t ino, uint32_t mask, const struct senfs_attr *in);

int senfs_lookup(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint64_t *ino);
/* Create a file of the type in init->mode (regular, directory, symlink, device, FIFO, socket) with
 * init->mode, uid, gid and rdev. A symlink takes its target (1 to SENFS_SYMLINK_MAX bytes). */
int senfs_create(struct senfs *fs, uint64_t dir, const char *name, size_t len, const struct senfs_attr *init,
                 const char *target, size_t target_len, uint64_t *ino);
int senfs_link(struct senfs *fs, uint64_t ino, uint64_t dir, const char *name, size_t len);
/* Remove a name. When it was the last one the inode is deleted, in steps for a large file. With
 * SENFS_KEEP_OPEN it stays (usable by number) until senfs_reap() or the next senfs_recover(). */
#define SENFS_KEEP_OPEN  1u
int senfs_unlink(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint32_t flags);
int senfs_rmdir(struct senfs *fs, uint64_t dir, const char *name, size_t len);
/* Move a name; an existing target is replaced atomically (flags: SENFS_KEEP_OPEN for the replaced inode). */
int senfs_rename(struct senfs *fs, uint64_t old_dir, const char *old_name, size_t old_len, uint64_t new_dir,
                 const char *new_name, size_t new_len, uint32_t flags);
int senfs_readlink(struct senfs *fs, uint64_t ino, char *buf, size_t cap, size_t *len);

/* Directory listing. Start with a zeroed cursor; each call returns one entry or SENFS_ERR_NOENT at the end.
 * The cursor stays valid while the directory changes: entries that remain are returned exactly once.
 * "." and ".." are not returned. */
struct senfs_dir_cursor {
    uint64_t hash;
    uint32_t tag;
    bool eof;
};
struct senfs_dirent {
    uint64_t ino;
    uint32_t type;                          /* SENFS_S_IF* */
    uint32_t name_len;
    char name[SENFS_NAME_MAX + 1];          /* NUL-terminated */
};
int senfs_readdir(struct senfs *fs, uint64_t dir, struct senfs_dir_cursor *cur, struct senfs_dirent *out);

/* File data. read returns fewer bytes at end of file; holes read as zeros. write never changes a block of the
 * last commit: it goes to newly allocated blocks. A large write is several atomic steps, each of which also
 * updates the size. "No space" is always the answer of the write itself, also with a write buffer. */
int senfs_read(struct senfs *fs, uint64_t ino, uint64_t off, void *buf, size_t len, size_t *got);
int senfs_write(struct senfs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len);
/* Make everything durable: commit and open the next transaction. */
int senfs_sync(struct senfs *fs);

/* Delayed writes: a host that keeps written data in its own memory and hands it over later, such as a write-back
 * page cache. It reserves the space when it takes the data, so that "no space" is the answer at that moment and
 * not later, and hands the data over with senfs_write_delayed().
 *
 * reserve: room for `blocks` data blocks (also for those that will overwrite) and `nodes` tree nodes, the
 * host's estimate of what placing them dirties. SENFS_ERR_NOSPC: not granted, write through (senfs_write) and
 * let that answer. It is granted only with room to spare, so near a full volume it is refused early.
 * release: give back what was reserved; the host does so just before it hands those blocks over, or when it
 * drops them.
 *
 * While anything is reserved the library does not commit, neither on its own nor when asked: a call that would
 * have to, and senfs_tx_commit, senfs_sync and senfs_grow, answer SENFS_ERR_AGAIN. The host then writes out all
 * it holds, commits, and repeats the call. A call of one step has changed nothing then. A call of several
 * steps (write, truncate, clone, reap) may have completed some; repeating it finishes it. rename and unlink
 * free an inode that lost its last name in such steps and do not report their failure: pass SENFS_KEEP_OPEN
 * and call senfs_reap() yourself. What is committed never holds a size without its data, as long as the host
 * commits only after it has handed everything over. A volume that shuts itself forgets the reservations. */
int senfs_delayed_reserve(struct senfs *fs, uint64_t blocks, uint64_t nodes);
void senfs_delayed_release(struct senfs *fs, uint64_t blocks, uint64_t nodes);
/* senfs_write() for data whose reservation was just released: it does not commit, the dirty cap does not stop
 * it, and the file gets the times it was really written at. SENFS_ERR_AGAIN only if space that was granted
 * cannot be had without a commit, which should not happen. */
int senfs_write_delayed(struct senfs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len, int64_t mtime,
                        int64_t ctime);

/* Make dst[dst_off, +len) share the blocks of src[src_off, +len) without copying. Offsets must be multiples
 * of 4096; so must len, unless the range ends at the end of src and at or beyond the end of dst. The old
 * content of the destination range is released. A large range is several atomic steps: after a crash the
 * destination holds a completed prefix of the range. */
int senfs_clone_range(struct senfs *fs, uint64_t src, uint64_t src_off, uint64_t dst, uint64_t dst_off,
                      uint64_t len);
/* Copy a whole regular file to the name (dir, name) without copying data. All or nothing: the copy is
 * built on an inode without a name and gets the name in one last atomic step, replacing a file that has
 * the name (as rename does; flags: SENFS_KEEP_OPEN for the replaced inode). A crash or a refusal for space
 * before that leaves the name as it was. The new file takes mode, uid and gid from init. */
int senfs_clone_file(struct senfs *fs, uint64_t src, uint64_t dir, const char *name, size_t len,
                     const struct senfs_attr *init, uint32_t flags, uint64_t *ino);
/* Bytes of device space that only this file uses: what deleting it frees, at least. */
int senfs_exclusive_bytes(struct senfs *fs, uint64_t ino, uint64_t *bytes);

/* Extended attributes: names 1 to 255 bytes, name plus value at most 992 bytes. get returns the full
 * length in *len; list writes the names, each followed by a NUL, and returns the space needed in *len. */
int senfs_xattr_set(struct senfs *fs, uint64_t ino, const char *name, size_t name_len, const void *val,
                    size_t len);
int senfs_xattr_get(struct senfs *fs, uint64_t ino, const char *name, size_t name_len, void *buf, size_t cap,
                    size_t *len);
int senfs_xattr_remove(struct senfs *fs, uint64_t ino, const char *name, size_t name_len);
int senfs_xattr_list(struct senfs *fs, uint64_t ino, char *buf, size_t cap, size_t *len);

/* Orphans. reap deletes an unlinked inode that was kept open. recover finishes every deletion and
 * truncate that was interrupted; call it after a read-write mount, before anything is opened. */
int senfs_reap(struct senfs *fs, uint64_t ino);
int senfs_recover(struct senfs *fs);
/* Does the volume hold unfinished deletions or truncates, as a forced stop leaves them? Changes nothing; works
 * on a read-only mount. That state is not damage: senfs_recover finishes the work. */
int senfs_needs_recovery(struct senfs *fs, bool *needed);

/* The path of an inode from the root, built from back references ("/" for the root; for a file with
 * several names, one of them). The result is NUL-terminated; SENFS_ERR_INVAL when it does not fit. */
int senfs_path_of(struct senfs *fs, uint64_t ino, char *buf, size_t cap);

/* Scrub: read every tree node and every data block of the last committed generation from the device and
 * verify them. It works in steps of at most `budget` block reads, so it can run in the background between
 * other calls; it follows the volume as it changes and needs no transaction. Each problem is reported once
 * through `report`. A damaged tree node makes everything below it unreadable: for the file tree the report
 * gives the range of inode numbers that node covered. */
enum { SENFS_SCRUB_NODE = 1, SENFS_SCRUB_DATA = 2 };
struct senfs_scrub_error {
    int kind;                               /* SENFS_SCRUB_NODE or SENFS_SCRUB_DATA */
    uint64_t block;                         /* device block that failed */
    uint32_t tree;                          /* NODE: id of the tree */
    uint64_t ino, ino_last;                 /* DATA: the file. NODE in the file tree: inode numbers affected */
    uint64_t offset;                        /* DATA: byte offset of the block in the file */
    const char *path;                       /* DATA: a path of the file, or NULL if it has none */
};
struct senfs_scrub_stats {
    uint64_t nodes, data_blocks;            /* verified so far */
    uint64_t bad_nodes, bad_data;
};
struct senfs_scrub;
int senfs_scrub_start(struct senfs *fs, void (*report)(void *ctx, const struct senfs_scrub_error *e), void *ctx,
                      struct senfs_scrub **out);
int senfs_scrub_step(struct senfs_scrub *s, uint64_t budget, bool *done);
void senfs_scrub_stats(const struct senfs_scrub *s, struct senfs_scrub_stats *out);
void senfs_scrub_end(struct senfs_scrub *s);

/* Repair. Deliberately narrow, and nothing is written unless opts->write is set.
 *
 * It starts from the newest generation whose root, file (and checksum) trees can be read in full (or the
 * newest one not above opts->generation). It then (1) rebuilds the free-space tree, the shared tree and the
 * free counters from a walk of the other trees, written to free blocks and made current by one new
 * superblock, so an interruption leaves the previous state; (2) in ordinary transactions removes orphan items
 * that are invalid, directory entries whose inode is missing and back references without an entry, adds
 * missing back references, moves inodes without a parent into /lost+found, and corrects link counts,
 * directory sizes and block counts; (3) with rebuild_checksums, throws the checksum tree away and computes
 * every checksum again from the data as it is (it cannot know that the data is good). It finishes with the
 * checker.
 *
 * What it does not repair is reported through `log` and left alone: an unreadable node of the root, file,
 * test or checksum tree (for the file tree with the inode numbers it covered and the names that point into
 * them) and damaged data blocks. In that case nothing is written. `what` is a static string; a, b and name
 * belong to it. Returns 0 when the volume is clean at the end, SENFS_ERR_CORRUPT when problems remain (always
 * so for a report-only run that found some), or another error. */
struct senfs_repair_opts {
    bool write;
    bool rebuild_checksums;
    uint64_t generation;                    /* 0: newest; else roll back to the newest one <= this */
    void (*log)(void *ctx, const char *what, uint64_t a, uint64_t b, const char *name);
    void *ctx;
    int64_t (*now)(void *ctx);              /* clock for what repair creates and touches */
    void *now_ctx;
};
struct senfs_repair_result {
    uint64_t generation;                    /* generation repair started from */
    uint64_t problems_before, problems_after;       /* as counted by the checker */
    uint64_t unreadable_nodes;
    uint64_t fixes;                         /* changes made to the file tree */
    uint64_t damaged_data;                  /* data blocks that fail their checksum (listed, not repaired) */
    bool rebuilt_space;                     /* free-space and shared trees were rebuilt */
    bool wrote;
};
int senfs_repair(const struct senfs_bdev *dev, const struct senfs_mem *mem, const struct senfs_repair_opts *opts,
                 struct senfs_repair_result *res);

/* Checker. Verifies the committed state from the device (not from the cache); see docs/senfs-format.md
 * section 9. Needs no open transaction. Each problem is passed to `report`; `what` is a static string and
 * a, b are numbers that belong to it (usually a block address and a value). Returns 0 when the volume is
 * clean, SENFS_ERR_CORRUPT when problems were reported, or another error if the check could not run. */
struct senfs_check_opts {
    void (*report)(void *ctx, const char *what, uint64_t a, uint64_t b);
    void *ctx;
    uint64_t max_reports;                   /* stop reporting after this many, 0: 100 */
};

struct senfs_check_result {
    uint64_t errors;
    uint64_t nodes;                         /* tree nodes verified */
    uint64_t items;                         /* leaf items verified */
    uint64_t referenced_blocks;
    uint64_t shared_blocks;                 /* blocks with a reference count of 2 or more */
    uint64_t free_blocks;                   /* in free extents */
    uint64_t pending_blocks;
};

int senfs_check(struct senfs *fs, const struct senfs_check_opts *opts, struct senfs_check_result *res);

/* CRC32C (Castagnoli). Start with crc = 0; feed the previous result to continue. */
uint32_t senfs_crc32c(uint32_t crc, const void *data, size_t len);

/* Where the library holds both versions of senfs_crc32c() (built for ARM64 without the CRC32 extension or for
 * x86-64 without SSE4.2), use
 * the processor's instructions if `have` is true. The default is the table version, which runs on every
 * processor. Pass true only if every processor the library will run on has the instructions. Call before any
 * other call of the library, not while one runs. Returns whether the instructions are used; where the version
 * was fixed at compile time the call changes nothing. */
bool senfs_crc32c_use_instructions(bool have);
