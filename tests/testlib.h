/* Shared helpers for the SenFS host tests: an in-memory block device, counting memory hooks, a seeded
 * random generator, an in-memory reference map and comparison of a volume against it. */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "senfs.h"

extern int t_failed, t_checks;
#define CHECK(c) do { \
    t_checks++; \
    if (!(c)) { t_failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
} while (0)
/* For conditions whose failure makes the rest of the test meaningless. */
#define REQUIRE(c) do { \
    t_checks++; \
    if (!(c)) { printf("FATAL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(2); } \
} while (0)

/* Random numbers: xorshift64*, fully determined by the seed. */
struct rng { uint64_t s; };
void rng_seed(struct rng *r, uint64_t seed);
uint64_t rng_next(struct rng *r);
uint64_t rng_below(struct rng *r, uint64_t n);            /* 0 .. n-1 */

/* In-memory block device. */
struct memdev {
    uint8_t *img;
    uint64_t blocks;
    uint64_t reads, writes, flushes;
};
void memdev_init(struct memdev *m, uint64_t blocks);
void memdev_clone(struct memdev *dst, const struct memdev *src);
void memdev_free(struct memdev *m);
struct senfs_bdev memdev_bdev(struct memdev *m);
uint32_t test_max_blocks(void);

/* A device addressed in sectors, as a kernel block device is: 512 or 4096-byte sectors, at most max_count
 * sectors per call, starting first_sector into the image (a partition). secdev_bdev() is the adapter a
 * kernel driver needs: SenFS blocks of 4096 bytes on top of such a device (docs/senfs-driver.md). */
struct secdev {
    struct memdev *m;
    uint32_t sector_size, max_count;
    uint64_t first_sector, sectors;
    uint64_t calls, biggest;                 /* sector calls made, most sectors in one */
};
struct senfs_bdev secdev_bdev(struct secdev *s);

/* A block device that records every write and flush, for rebuilding what a power cut could leave. */
struct event {
    bool flush;
    uint64_t block;
    uint8_t *data;                           /* one block, for a write */
    uint64_t durable;                        /* for a flush: newest generation durable after it */
};

struct recorder {
    struct memdev dev;
    struct event *log;
    size_t n, cap;
    uint64_t last_sb;                        /* generation of the last superblock written */
};

struct senfs_bdev recorder_bdev(struct recorder *r);     /* r->dev must be initialised */
void recorder_free(struct recorder *r);
/* Apply the writes log[from..to) to img the way a dying device might: some lost, some torn, any order. */
void recorder_apply_tail(struct memdev *img, const struct event *log, size_t from, size_t to, struct rng *rng);
extern uint64_t t_torn_writes;

/* Memory hooks that count what is outstanding. */
extern long t_mem_live, t_mem_bytes, t_mem_peak;
/* Allocation failure injection: when set, called before every allocation; true makes it return NULL. */
extern bool (*t_mem_fail)(void);
struct senfs_mem test_mem(void);

/* Reference map: what the volume must contain. */
struct mentry {
    struct senfs_key key;
    uint32_t len;
    uint8_t *val;
};
struct model {
    struct mentry *v;
    size_t n, cap;
};
struct mentry *model_find(struct model *m, const struct senfs_key *k);
void model_put(struct model *m, const struct senfs_key *k, const void *val, uint32_t len);
bool model_del(struct model *m, const struct senfs_key *k);
void model_copy(struct model *dst, const struct model *src);     /* dst must be empty or freed */
void model_free(struct model *m);
uint64_t model_hash(const struct model *m);

/* Hash of everything in the test tree, in key order; equals model_hash() of the same content.
 * Returns 0 and sets *err when reading fails. */
uint64_t fs_hash(struct senfs *fs, size_t *count, int *err);
/* True when the test tree holds exactly the model's items. Prints the first difference. */
bool fs_equals(struct senfs *fs, struct model *m);
/* Run the checker, print its reports with `tag`, return the number of errors (or -1 if it could not run). */
long fs_check(struct senfs *fs, const char *tag, struct senfs_check_result *res);
int mkfs_default(struct memdev *m);
/* One configuration of the suite runs with the smallest node cache and dirty cap the library accepts
 * (SENFS_TEST_MIN_CACHE in the environment), others with a write buffer (SENFS_TEST_WBUF, in bytes): this sets
 * both in the mount options. */
void test_cache_opts(struct senfs_mount_opts *o);

/* A random workload on the test tree with its reference map. `committed` is the map as of the last
 * committed generation, kept current by watching the generation after every call into the library
 * (operations may commit early). on_commit, when set, is told the content hash of every new generation. */
struct workload {
    struct senfs *fs;
    struct rng rng;
    struct model model, committed;
    uint64_t committed_gen;
    uint64_t key_space;                      /* object ids 1..key_space */
    unsigned max_extent;                     /* largest extent to ask for, blocks */
    void (*on_commit)(void *ctx, uint64_t gen, uint64_t hash);
    void *ctx;
    uint64_t ops, puts, dels, gets, extents, clones, nospc;
    bool tolerate;                           /* error injection: unexpected results are counted, not failed */
    uint64_t faults;                         /* operations that failed with an injected error */
    /* Error injection: switch the faults off (on = true) and on again around calls the test itself needs. */
    void (*quiet)(void *ctx, bool on);
};
void wl_init(struct workload *w, struct senfs *fs, uint64_t seed, uint64_t key_space);
void wl_free(struct workload *w);
/* Store `len` random bytes, or allocate an extent, at k; the result is 0 or SENFS_ERR_NOSPC (or
 * SENFS_ERR_EXIST for an extent key in use). Anything else is counted as a failure. */
int wl_put(struct workload *w, const struct senfs_key *k, uint32_t len);
int wl_extent(struct workload *w, const struct senfs_key *k, uint64_t blocks);
/* Clone an item that is in the map to dst. */
int wl_clone(struct workload *w, const struct senfs_key *src, const struct senfs_key *dst);
/* One random operation. Unexpected results are counted as failures. */
void wl_op(struct workload *w);
/* Delete one existing item (the first at or after a random position); false when the map is empty. */
bool wl_del_any(struct workload *w);
void wl_commit(struct workload *w);          /* commit and begin again */
void wl_abort(struct workload *w);           /* abort and begin again */
/* The volume was remounted, or aborted, without a commit: go back to the committed map. With `tolerate`,
 * a volume that is one generation ahead keeps the current map: its last commit was durable after all. */
void wl_reverted(struct workload *w, struct senfs *fs);
