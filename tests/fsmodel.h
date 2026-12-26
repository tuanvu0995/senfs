/* In-memory model of a file tree for the SenFS file tests, and a random workload that drives a volume and
 * the model together.
 *
 * The model is a set of inodes by number: attributes, file content, symlink target, extended attributes,
 * directory entries. It can be loaded from a volume through the public interface, compared with another
 * model and hashed. The workload (fswl.c) predicts the result of every operation from the model and applies
 * the operation to both; with its own clock it also checks which mtime and ctime each operation changes.
 *
 * Operations such as a large write are several atomic steps and the library may commit between two of
 * them. The state of such a commit is a valid file system that the model cannot predict, so the snapshot
 * of "what was committed" is loaded from the volume inside the commit hook; at every commit the workload
 * itself asks for, that snapshot is checked against the independent model. */
#pragma once

#include "testlib.h"

#define FSM_NAME 256
#define FSM_XATTRS 6

struct fsm_ent {
    char name[FSM_NAME];
    uint64_t ino;
};

struct fsm_xattr {
    char name[24];
    uint8_t val[48];
    uint32_t len;
};

struct fsm_node {
    uint64_t ino;
    uint32_t mode, uid, gid, nlink;
    uint64_t size;                           /* regular: bytes of data; symlink: bytes of target */
    int64_t mtime, ctime;
    uint8_t *data;                           /* file content or symlink target */
    struct fsm_ent *ents;                    /* directory entries, unordered */
    size_t nents, cap_ents;
    struct fsm_xattr xattrs[FSM_XATTRS];
    int nxattrs;
};

struct fsmodel {
    struct fsm_node **nodes;                 /* sorted by inode number */
    size_t n, cap;
    bool timed;                              /* mtime and ctime are known and compared */
};

#define ISDIR(n) (((n)->mode & SENFS_S_IFMT) == SENFS_S_IFDIR)
#define ISREG(n) (((n)->mode & SENFS_S_IFMT) == SENFS_S_IFREG)
#define ISLNK(n) (((n)->mode & SENFS_S_IFMT) == SENFS_S_IFLNK)

void fsm_init(struct fsmodel *m);            /* just the root directory */
/* Editing a model (used by the workload in fswl.c). */
struct fsm_node *fsm_add(struct fsmodel *m, uint64_t ino, uint32_t mode);
void fsm_remove(struct fsmodel *m, uint64_t ino);
struct fsm_node *fsm_detach(struct fsmodel *m, uint64_t ino);    /* take a node out without freeing it */
void fsm_node_free(struct fsm_node *n);
struct fsm_ent *fsm_ent_find(struct fsm_node *d, const char *name);
void fsm_ent_add(struct fsm_node *d, const char *name, uint64_t ino);
void fsm_ent_del(struct fsm_node *d, const char *name);
/* Sort entries and attributes and set directory link counts, so equal trees are equal byte for byte. */
void fsm_normalize(struct fsmodel *m);
void fsm_free(struct fsmodel *m);
void fsm_copy(struct fsmodel *dst, const struct fsmodel *src);
struct fsm_node *fsm_get(const struct fsmodel *m, uint64_t ino);
/* Build a model from everything reachable from the root of a volume. False on a read error. */
bool fsm_load(struct senfs *fs, struct fsmodel *m);
/* True when both hold the same tree; otherwise prints the first difference found. */
bool fsm_equal(const struct fsmodel *a, const struct fsmodel *b, const char *tag);
uint64_t fsm_hash(const struct fsmodel *m);
/* Hash of the tree on a volume (fsm_hash of what fsm_load reads); *err is set when reading fails. */
uint64_t fsm_fs_hash(struct senfs *fs, int *err);
/* Load the volume and compare it with the model. */
bool fsm_matches(struct senfs *fs, const struct fsmodel *m, const char *tag);

struct fswl {
    struct senfs *fs;
    struct rng rng;
    struct fsmodel model;                    /* what the volume must contain now */
    struct fsmodel committed;                /* what the last commit contained (loaded in the hook) */
    uint64_t committed_gen;
    bool have_committed;
    bool tolerate;                           /* error injection: unexpected results are counted in faults */
    uint64_t faults;                         /* operations that failed with an injected error */
    void (*quiet)(void *ctx, bool on);       /* error injection off (on = true) and on again */
    void *quiet_ctx;
    uint64_t max_file;                       /* largest file size the workload creates, bytes */
    size_t max_nodes;
    bool check_times;                        /* the volume's clock is fswl_clock: check mtime/ctime rules */
    int64_t clock, t0;                       /* ticks; t0: value when the current operation started */
    struct fsm_node *open[4];                /* unlinked files kept open (SENFS_KEEP_OPEN) */
    int nopen;
    void (*on_commit)(void *ctx, uint64_t gen, uint64_t hash);
    void *ctx;
    uint64_t ops, nospc, refused, commits, kept_open, regrown;
    uint64_t by_op[17];
};

/* The commit hook to put into the mount options, with the workload as context. */
void fswl_committed(void *ctx, uint64_t generation);
void fswl_init(struct fswl *w, uint64_t seed);
/* Attach a freshly mounted volume: opens a transaction and finishes orphans. With `reverted`, the model
 * goes back to the committed snapshot (after an abort, a remount without commit, or a crash). */
bool fswl_attach(struct fswl *w, struct senfs *fs, bool reverted);
void fswl_free(struct fswl *w);
void fswl_op(struct fswl *w);
bool fswl_commit(struct fswl *w);            /* sync; the committed snapshot must equal the model */
void fswl_abort(struct fswl *w);
extern const char *const fswl_op_names[17];
/* Clock for the mount options (context: the workload): one tick per call. */
int64_t fswl_clock(void *ctx);
