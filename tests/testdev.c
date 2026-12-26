/* Block devices for the SenFS host tests: in memory, addressed in sectors, recording; see testlib.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

/* ---- block device ---- */

/* The longest run the test devices take; the environment variable sets another for a whole test run. */
uint32_t test_max_blocks(void)
{
    const char *e = getenv("SENFS_TEST_MAX_BLOCKS");

    return e ? (uint32_t)atoi(e) : SENFS_MAX_RUN;
}

static int md_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    struct memdev *m = ctx;

    if (block >= m->blocks || count > m->blocks - block) return -1;
    memcpy(buf, m->img + block * 4096, (size_t)count * 4096);
    m->reads += count;
    return 0;
}

static int md_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    struct memdev *m = ctx;

    if (block >= m->blocks || count > m->blocks - block) return -1;
    memcpy(m->img + block * 4096, buf, (size_t)count * 4096);
    m->writes += count;
    return 0;
}

static int md_flush(void *ctx) { ((struct memdev *)ctx)->flushes++; return 0; }
static uint64_t md_size(void *ctx) { return ((struct memdev *)ctx)->blocks; }

void memdev_init(struct memdev *m, uint64_t blocks)
{
    memset(m, 0, sizeof(*m));
    m->blocks = blocks;
    m->img = calloc(blocks, 4096);
    if (!m->img) { printf("out of memory\n"); exit(2); }
}

void memdev_clone(struct memdev *dst, const struct memdev *src)
{
    memdev_init(dst, src->blocks);
    memcpy(dst->img, src->img, src->blocks * 4096);
}

void memdev_free(struct memdev *m) { free(m->img); m->img = NULL; }

struct senfs_bdev memdev_bdev(struct memdev *m)
{
    struct senfs_bdev d = { md_read, md_write, md_flush, md_size, m, test_max_blocks() };
    return d;
}

/* ---- sector device and the adapter on top of it ---- */

/* The "kernel" side: whole sectors, never more than max_count. */
static int sec_io(struct secdev *s, bool write, uint64_t sector, uint8_t *buf, uint32_t count)
{
    if (!count || count > s->max_count || sector + count > s->sectors) return -22;
    s->calls++;
    if (count > s->biggest) s->biggest = count;
    sector += s->first_sector;
    if (write) memcpy(s->m->img + sector * s->sector_size, buf, (size_t)count * s->sector_size);
    else memcpy(buf, s->m->img + sector * s->sector_size, (size_t)count * s->sector_size);
    return 0;
}

/* The adapter: one 4096-byte block is 4096 / sector_size sectors, moved in pieces of at most max_count. */
static int sec_blocks(struct secdev *s, bool write, uint64_t block, uint32_t count, uint8_t *buf)
{
    uint32_t per_block = 4096 / s->sector_size, total = count * per_block, done = 0;

    while (done < total) {
        uint32_t n = total - done < s->max_count ? total - done : s->max_count;
        int r = sec_io(s, write, block * per_block + done, buf + (size_t)done * s->sector_size, n);

        if (r) return r;
        done += n;
    }
    return 0;
}

static int sec_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    return sec_blocks(ctx, false, block, count, buf);
}

static int sec_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    return sec_blocks(ctx, true, block, count, (uint8_t *)buf);
}
static int sec_flush(void *ctx) { (void)ctx; return 0; }

static uint64_t sec_size(void *ctx)
{
    struct secdev *s = ctx;

    return s->sectors / (4096 / s->sector_size);
}

struct senfs_bdev secdev_bdev(struct secdev *s)
{
    struct senfs_bdev d = { sec_read, sec_write, sec_flush, sec_size, s, test_max_blocks() };
    return d;
}

/* ---- recording device ---- */

uint64_t t_torn_writes;

static struct event *rec_add(struct recorder *r)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 1024;
        r->log = realloc(r->log, r->cap * sizeof(*r->log));
        REQUIRE(r->log != NULL);
    }
    memset(&r->log[r->n], 0, sizeof(r->log[0]));
    return &r->log[r->n++];
}

static int rec_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    struct recorder *r = ctx;

    if (block >= r->dev.blocks || count > r->dev.blocks - block) return -1;
    memcpy(buf, r->dev.img + block * 4096, (size_t)count * 4096);
    return 0;
}

static void rec_one(struct recorder *r, uint64_t block, const void *buf)
{
    struct event *e;

    memcpy(r->dev.img + block * 4096, buf, 4096);
    e = rec_add(r);
    e->block = block;
    e->data = malloc(4096);
    REQUIRE(e->data != NULL);
    memcpy(e->data, buf, 4096);
    /* Superblock magic at offset 0, generation at offset 48 (docs/senfs-format.md section 3). */
    if (memcmp(buf, "SenFS sb", 8) == 0) {
        r->last_sb = 0;
        for (int i = 7; i >= 0; i--) r->last_sb = (r->last_sb << 8) | ((const uint8_t *)buf)[48 + i];
    }
}

/* A run is recorded as its single blocks: a crash may leave any part of it, in any order. */
static int rec_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    struct recorder *r = ctx;

    if (block >= r->dev.blocks || count > r->dev.blocks - block) return -1;
    for (uint32_t i = 0; i < count; i++) rec_one(r, block + i, (const uint8_t *)buf + (size_t)i * 4096);
    return 0;
}

static int rec_flush(void *ctx)
{
    struct recorder *r = ctx;
    struct event *e = rec_add(r);

    e->flush = true;
    e->durable = r->last_sb;
    return 0;
}

static uint64_t rec_size(void *ctx) { return ((struct recorder *)ctx)->dev.blocks; }

struct senfs_bdev recorder_bdev(struct recorder *r)
{
    struct senfs_bdev d = { rec_read, rec_write, rec_flush, rec_size, r, test_max_blocks() };
    return d;
}

void recorder_free(struct recorder *r)
{
    for (size_t i = 0; i < r->n; i++) free(r->log[i].data);
    free(r->log);
    memdev_free(&r->dev);
    memset(r, 0, sizeof(*r));
}

/* Apply the writes log[from..to) to img the way a dying device might. */
void recorder_apply_tail(struct memdev *img, const struct event *log, size_t from, size_t to, struct rng *rng)
{
    size_t n = to - from, *order = malloc((n ? n : 1) * sizeof(*order));

    REQUIRE(order != NULL);
    for (size_t i = 0; i < n; i++) order[i] = from + i;
    for (size_t i = n; i > 1; i--) {
        size_t j = rng_below(rng, i), t = order[i - 1];

        order[i - 1] = order[j];
        order[j] = t;
    }
    for (size_t i = 0; i < n; i++) {
        const struct event *e = &log[order[i]];
        uint8_t *dst = img->img + e->block * 4096;
        uint64_t fate = rng_below(rng, 8);

        if (fate < 3) continue;                              /* lost */
        if (fate < 6) {
            memcpy(dst, e->data, 4096);                      /* written */
        } else if (fate == 6) {
            memcpy(dst, e->data, 512 * (1 + rng_below(rng, 7)));     /* torn: only the first sectors */
            t_torn_writes++;
        } else {
            for (int s = 0; s < 8; s++) {                    /* torn: some sectors */
                if (rng_below(rng, 2)) memcpy(dst + 512 * s, e->data + 512 * s, 512);
            }
            t_torn_writes++;
        }
    }
    free(order);
}
