/* Helpers for the SenFS host tests; see testlib.h. The block devices are in testdev.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testlib.h"

int t_failed, t_checks;
long t_mem_live, t_mem_bytes, t_mem_peak;
bool (*t_mem_fail)(void);

void rng_seed(struct rng *r, uint64_t seed) { r->s = seed * 0x9E3779B97F4A7C15ull + 0x1234567ull; if (!r->s) r->s = 1; }

uint64_t rng_next(struct rng *r)
{
    r->s ^= r->s >> 12;
    r->s ^= r->s << 25;
    r->s ^= r->s >> 27;
    return r->s * 0x2545F4914F6CDD1Dull;
}

uint64_t rng_below(struct rng *r, uint64_t n) { return n ? (rng_next(r) >> 11) % n : 0; }

/* ---- memory ---- */

static void *tm_alloc(void *ctx, size_t n)
{
    size_t *p;

    (void)ctx;
    if (t_mem_fail && t_mem_fail()) return NULL;
    p = malloc(n + 16);
    if (!p) return NULL;
    p[0] = n;
    t_mem_live++;
    t_mem_bytes += (long)n;
    if (t_mem_bytes > t_mem_peak) t_mem_peak = t_mem_bytes;
    return (char *)p + 16;
}

static void tm_free(void *ctx, void *ptr)
{
    size_t *p = (size_t *)((char *)ptr - 16);

    (void)ctx;
    t_mem_live--;
    t_mem_bytes -= (long)p[0];
    free(p);
}

struct senfs_mem test_mem(void)
{
    struct senfs_mem m = { tm_alloc, tm_free, NULL };
    return m;
}

/* ---- model ---- */

static int key_cmp(const struct senfs_key *a, const struct senfs_key *b)
{
    if (a->obj != b->obj) return a->obj < b->obj ? -1 : 1;
    if (a->type != b->type) return a->type < b->type ? -1 : 1;
    if (a->off != b->off) return a->off < b->off ? -1 : 1;
    return 0;
}

static size_t model_lower(const struct model *m, const struct senfs_key *k)
{
    size_t lo = 0, hi = m->n;

    while (lo < hi) {
        size_t mid = (lo + hi) / 2;

        if (key_cmp(&m->v[mid].key, k) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

struct mentry *model_find(struct model *m, const struct senfs_key *k)
{
    size_t i = model_lower(m, k);

    return i < m->n && key_cmp(&m->v[i].key, k) == 0 ? &m->v[i] : NULL;
}

void model_put(struct model *m, const struct senfs_key *k, const void *val, uint32_t len)
{
    size_t i = model_lower(m, k);
    uint8_t *copy = malloc(len ? len : 1);

    if (len) memcpy(copy, val, len);
    if (i < m->n && key_cmp(&m->v[i].key, k) == 0) {
        free(m->v[i].val);
    } else {
        if (m->n == m->cap) {
            m->cap = m->cap ? m->cap * 2 : 256;
            m->v = realloc(m->v, m->cap * sizeof(*m->v));
        }
        memmove(&m->v[i + 1], &m->v[i], (m->n - i) * sizeof(*m->v));
        m->n++;
        m->v[i].key = *k;
    }
    m->v[i].val = copy;
    m->v[i].len = len;
}

bool model_del(struct model *m, const struct senfs_key *k)
{
    size_t i = model_lower(m, k);

    if (i >= m->n || key_cmp(&m->v[i].key, k) != 0) return false;
    free(m->v[i].val);
    memmove(&m->v[i], &m->v[i + 1], (m->n - i - 1) * sizeof(*m->v));
    m->n--;
    return true;
}

void model_copy(struct model *dst, const struct model *src)
{
    dst->n = dst->cap = src->n;
    dst->v = malloc((src->n ? src->n : 1) * sizeof(*dst->v));
    for (size_t i = 0; i < src->n; i++) {
        dst->v[i] = src->v[i];
        dst->v[i].val = malloc(src->v[i].len ? src->v[i].len : 1);
        memcpy(dst->v[i].val, src->v[i].val, src->v[i].len);
    }
}

void model_free(struct model *m)
{
    for (size_t i = 0; i < m->n; i++) free(m->v[i].val);
    free(m->v);
    memset(m, 0, sizeof(*m));
}

static uint64_t fnv(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = data;

    while (len--) h = (h ^ *p++) * 0x100000001B3ull;
    return h;
}

static uint64_t hash_item(uint64_t h, const struct senfs_key *k, const void *val, uint32_t len)
{
    h = fnv(h, &k->obj, 8);
    h = fnv(h, &k->type, 1);
    h = fnv(h, &k->off, 8);
    h = fnv(h, &len, 4);
    return fnv(h, val, len);
}

uint64_t model_hash(const struct model *m)
{
    uint64_t h = 0xCBF29CE484222325ull;

    for (size_t i = 0; i < m->n; i++) h = hash_item(h, &m->v[i].key, m->v[i].val, m->v[i].len);
    return h;
}

/* Step to the key after k in key order; false when k is the last possible key. */
static bool key_inc(struct senfs_key *k)
{
    if (++k->off) return true;
    if (++k->type) return true;
    return ++k->obj != 0;
}

uint64_t fs_hash(struct senfs *fs, size_t *count, int *err)
{
    struct senfs_key from = { 0, 0, 0 }, found;
    uint64_t h = 0xCBF29CE484222325ull;
    uint8_t val[SENFS_MAX_VALUE];
    uint32_t len;
    size_t n = 0;
    int r;

    *err = 0;
    while ((r = senfs_kv_next(fs, &from, &found, val, sizeof(val), &len)) == 0) {
        if (len > sizeof(val)) { *err = SENFS_ERR_CORRUPT; return 0; }
        h = hash_item(h, &found, val, len);
        n++;
        from = found;
        if (!key_inc(&from)) break;
    }
    if (r && r != SENFS_ERR_NOENT) { *err = r; return 0; }
    if (count) *count = n;
    return h;
}

bool fs_equals(struct senfs *fs, struct model *m)
{
    struct senfs_key from = { 0, 0, 0 }, found;
    uint8_t val[SENFS_MAX_VALUE];
    uint32_t len;
    size_t i = 0;
    int r;

    while ((r = senfs_kv_next(fs, &from, &found, val, sizeof(val), &len)) == 0) {
        if (i >= m->n || key_cmp(&m->v[i].key, &found) != 0 || m->v[i].len != len ||
            memcmp(m->v[i].val, val, len) != 0) {
            printf("  mismatch at item %zu: volume has (%llu,%u,%llu) len %u\n", i, (unsigned long long)found.obj,
                   found.type, (unsigned long long)found.off, len);
            return false;
        }
        i++;
        from = found;
        if (!key_inc(&from)) break;
    }
    if (r && r != SENFS_ERR_NOENT) { printf("  read error %d\n", r); return false; }
    if (i != m->n) { printf("  volume has %zu items, model %zu\n", i, m->n); return false; }
    return true;
}

static void report(void *ctx, const char *what, uint64_t a, uint64_t b)
{
    printf("  check[%s]: %s: %llu %llu\n", (const char *)ctx, what, (unsigned long long)a, (unsigned long long)b);
}

long fs_check(struct senfs *fs, const char *tag, struct senfs_check_result *res)
{
    struct senfs_check_opts o = { tag ? report : NULL, (void *)tag, 10 };
    struct senfs_check_result local;
    int r;

    if (!res) res = &local;
    r = senfs_check(fs, &o, res);
    if (r && r != SENFS_ERR_CORRUPT) return -1;
    return (long)res->errors;
}

int mkfs_default(struct memdev *m)
{
    struct senfs_bdev dev = memdev_bdev(m);
    struct senfs_mem mem = test_mem();
    struct senfs_mkfs_opts o = { .uuid = { 0x53, 0x65, 0x6E, 0x46, 0x53, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 },
                                 .now = 1000000000 };

    /* One configuration of the test suite runs without data checksums. */
    o.no_data_csum = getenv("SENFS_TEST_NO_CSUM") != NULL;

    return senfs_mkfs(&dev, &mem, &o);
}

/* ---- workload ---- */

/* An expectation about a result code. With `tolerate` set (error injection) a miss is counted in
 * w->faults for the caller to handle instead of failing the test. */
#define WL_EXPECT(w, c) do { if ((w)->tolerate) { if (!(c)) (w)->faults++; } else CHECK(c); } while (0)

static uint64_t fs_generation(struct senfs *fs)
{
    struct senfs_info info;

    senfs_stat(fs, &info);
    return info.generation;
}

/* Call after every library call that may commit, before the map is updated with its effect. */
static void wl_sync(struct workload *w)
{
    uint64_t gen = fs_generation(w->fs), hash;

    if (gen == w->committed_gen) return;
    model_free(&w->committed);
    model_copy(&w->committed, &w->model);
    hash = w->on_commit ? model_hash(&w->model) : 0;
    while (w->committed_gen < gen) {
        w->committed_gen++;
        if (w->on_commit) w->on_commit(w->ctx, w->committed_gen, hash);
    }
}

void wl_init(struct workload *w, struct senfs *fs, uint64_t seed, uint64_t key_space)
{
    memset(w, 0, sizeof(*w));
    w->fs = fs;
    w->key_space = key_space;
    w->max_extent = 6;
    w->committed_gen = fs_generation(fs);
    rng_seed(&w->rng, seed);
}

void wl_free(struct workload *w)
{
    model_free(&w->model);
    model_free(&w->committed);
}

static struct senfs_key wl_key(struct workload *w, uint8_t type)
{
    struct senfs_key k = { 1 + rng_below(&w->rng, w->key_space), type, rng_below(&w->rng, 3) };

    if (!type) k.type = (uint8_t)(0x80 + rng_below(&w->rng, 2));
    return k;
}

static void wl_do_del(struct workload *w, const struct senfs_key *k)
{
    bool exists = model_find(&w->model, k) != NULL;
    int r = senfs_kv_del(w->fs, k);

    wl_sync(w);
    WL_EXPECT(w, r == (exists ? 0 : SENFS_ERR_NOENT));   /* a delete never runs out of space */
    if (!r) model_del(&w->model, k);
    w->dels++;
}

bool wl_del_any(struct workload *w)
{
    struct senfs_key k;

    if (!w->model.n) return false;
    k = w->model.v[rng_below(&w->rng, w->model.n)].key;
    wl_do_del(w, &k);
    return true;
}

int wl_put(struct workload *w, const struct senfs_key *k, uint32_t len)
{
    uint8_t val[SENFS_MAX_VALUE];
    int r;

    for (uint32_t i = 0; i < len; i++) val[i] = (uint8_t)rng_next(&w->rng);
    r = senfs_kv_put(w->fs, k, val, len);
    wl_sync(w);
    WL_EXPECT(w, r == 0 || r == SENFS_ERR_NOSPC);
    if (!r) model_put(&w->model, k, val, len);
    else if (r == SENFS_ERR_NOSPC) w->nospc++;
    w->puts++;
    return r;
}

int wl_extent(struct workload *w, const struct senfs_key *k, uint64_t blocks)
{
    bool exists = model_find(&w->model, k) != NULL;
    uint8_t out[16];
    uint64_t got;
    uint32_t len;
    int r = senfs_kv_put_extent(w->fs, k, blocks, &got);

    wl_sync(w);
    WL_EXPECT(w, r == (exists ? SENFS_ERR_EXIST : 0) || (!exists && r == SENFS_ERR_NOSPC));
    if (!r) {
        /* Read back where the extent landed: that is part of the model. */
        if (w->quiet) w->quiet(w->ctx, true);
        r = senfs_kv_get(w->fs, k, out, sizeof(out), &len);
        if (w->quiet) w->quiet(w->ctx, false);
        WL_EXPECT(w, r == 0 && len == 16);
        if (!r) model_put(&w->model, k, out, 16);
    } else if (r == SENFS_ERR_NOSPC) {
        w->nospc++;
    }
    w->extents++;
    return r;
}

int wl_clone(struct workload *w, const struct senfs_key *src, const struct senfs_key *dst)
{
    struct mentry *e = model_find(&w->model, src);
    bool exists = model_find(&w->model, dst) != NULL;
    uint8_t val[SENFS_MAX_VALUE];
    uint32_t len = e->len;
    int r;

    memcpy(val, e->val, len);
    r = senfs_kv_clone(w->fs, src, dst);
    wl_sync(w);
    WL_EXPECT(w, r == (exists ? SENFS_ERR_EXIST : 0) || (!exists && r == SENFS_ERR_NOSPC));
    if (!r) model_put(&w->model, dst, val, len);
    else if (r == SENFS_ERR_NOSPC) w->nospc++;
    w->clones++;
    return r;
}

void wl_op(struct workload *w)
{
    uint64_t pick = rng_below(&w->rng, 100);
    uint8_t out[SENFS_MAX_VALUE];
    struct senfs_key k, dst;
    struct mentry *e;
    uint32_t len, sel;
    int r;

    w->ops++;
    if (pick < 45) {
        k = wl_key(w, 0);
        sel = (uint32_t)rng_below(&w->rng, 10);
        wl_put(w, &k, (uint32_t)rng_below(&w->rng, sel < 6 ? 49 : sel < 9 ? 301 : SENFS_MAX_VALUE + 1));
    } else if (pick < 65) {
        if (rng_below(&w->rng, 5) && wl_del_any(w)) return;
        k = wl_key(w, rng_below(&w->rng, 4) ? 0 : SENFS_ITEM_EXTENT);
        wl_do_del(w, &k);
    } else if (pick < 75) {
        k = w->model.n && rng_below(&w->rng, 4) ? w->model.v[rng_below(&w->rng, w->model.n)].key : wl_key(w, 0);
        e = model_find(&w->model, &k);
        r = senfs_kv_get(w->fs, &k, out, sizeof(out), &len);
        WL_EXPECT(w, r == (e ? 0 : SENFS_ERR_NOENT));
        if (!r && e) CHECK(len == e->len && memcmp(out, e->val, len) == 0);
        w->gets++;
    } else if (pick < 87) {
        k = wl_key(w, SENFS_ITEM_EXTENT);
        wl_extent(w, &k, 1 + rng_below(&w->rng, w->max_extent));
    } else if (w->model.n) {
        k = w->model.v[rng_below(&w->rng, w->model.n)].key;
        dst = wl_key(w, k.type);
        wl_clone(w, &k, &dst);
    }
}

void wl_commit(struct workload *w)
{
    int r = senfs_tx_commit(w->fs);

    wl_sync(w);
    WL_EXPECT(w, r == 0);
    if (r) return;                                       /* only with tolerate: the caller recovers */
    REQUIRE(senfs_tx_begin(w->fs) == 0);
}

void wl_abort(struct workload *w)
{
    CHECK(senfs_tx_abort(w->fs) == 0);
    wl_reverted(w, w->fs);
    REQUIRE(senfs_tx_begin(w->fs) == 0);
}

void wl_reverted(struct workload *w, struct senfs *fs)
{
    w->fs = fs;
    if (fs_generation(fs) == w->committed_gen + 1 && w->tolerate) {
        /* A commit that reported failure after its superblock write turned out to be durable. */
        wl_sync(w);
        return;
    }
    CHECK(fs_generation(fs) == w->committed_gen);
    model_free(&w->model);
    model_copy(&w->model, &w->committed);
}

void test_cache_opts(struct senfs_mount_opts *o)
{
    const char *wbuf = getenv("SENFS_TEST_WBUF");           /* bytes of write buffer */

    if (wbuf) o->wbuf_bytes = strtoull(wbuf, NULL, 0);
    if (!getenv("SENFS_TEST_MIN_CACHE")) return;
    o->cache_bytes = 1;                                      /* raised to the minimum: 64 nodes */
    o->dirty_bytes = 1;                                      /* 8 nodes */
}
