/* Random file workload, the operations on file content: write, truncate, read, files that are unlinked
 * while open, clones. See fsmodel.h and fswl.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fswl_internal.h"

void fswl_set_size(struct fsm_node *n, uint64_t size)
{
    n->data = realloc(n->data, size ? size : 1);
    REQUIRE(n->data != NULL);
    if (size > n->size) memset(n->data + n->size, 0, size - n->size);
    n->size = size;
}

/* A write or clone that was refused for space half-way keeps the steps it had finished; the volume tells
 * how far it got. */
static void resync_file(struct fswl *w, struct fsm_node *n)
{
    struct senfs_attr a;
    size_t got = 0;
    bool ok;

    /* A volume that has shut itself shows its last commit; the caller of the workload checks that. */
    if (senfs_error(w->fs)) return;
    fswl_quiet(w, true);
    ok = senfs_getattr(w->fs, n->ino, &a) == 0;
    if (ok) {
        fswl_set_size(n, a.size);
        n->mtime = a.mtime;
        n->ctime = a.ctime;
        ok = senfs_read(w->fs, n->ino, 0, n->data, a.size, &got) == 0 && got == a.size;
    }
    fswl_quiet(w, false);
    CHECK(ok);
}

void fswl_op_write(struct fswl *w)
{
    static uint8_t buf[70000];
    struct fsm_node *n = fswl_pick(w, SENFS_S_IFREG);
    uint64_t off, sel = rng_below(&w->rng, 10);
    size_t len;
    int r;

    if (!n) return;
    len = (size_t)(1 + rng_below(&w->rng, sel < 5 ? 300 : sel < 9 ? 9000 : sizeof(buf)));
    off = rng_below(&w->rng, 4) ? rng_below(&w->rng, n->size + 6000) : n->size;      /* often an append */
    if (rng_below(&w->rng, 3) == 0) off &= ~4095ull;
    if (off + len > w->max_file) return;
    for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)rng_next(&w->rng);
    r = senfs_write(w->fs, n->ino, off, buf, len);
    EXPECT(w, r == 0 || r == SENFS_ERR_NOSPC);
    if (r) resync_file(w, n);                /* the steps that completed stay */
    if (r == SENFS_ERR_NOSPC && w->check_times) {
        struct senfs_attr a;                 /* steps that completed before the refusal set the times */

        if (!senfs_getattr(w->fs, n->ino, &a)) { n->mtime = a.mtime; n->ctime = a.ctime; }
    }
    if (r) return;
    if (off + len > n->size) fswl_set_size(n, off + len);
    memcpy(n->data + off, buf, len);
    fswl_stamp(w, n, true, true);
}

/* The model does not take the volume's word for a file whose truncate failed: it has its old size or the new
 * one, its content up to there is what it was, and when it grows again the new part is zeros. */
static void after_failed_truncate(struct fswl *w, struct fsm_node *n, uint64_t asked)
{
    struct senfs_attr a;
    uint8_t *back;
    size_t got = 0;

    fswl_quiet(w, true);
    CHECK(senfs_getattr(w->fs, n->ino, &a) == 0 && (a.size == n->size || a.size == asked));
    fswl_set_size(n, a.size);
    a.size += 20000;
    if (a.size <= w->max_file && senfs_setattr(w->fs, n->ino, SENFS_SET_SIZE, &a) == 0) {
        fswl_set_size(n, a.size);
        w->regrown++;
    }
    back = malloc(n->size ? n->size : 1);
    REQUIRE(back != NULL);
    CHECK(senfs_read(w->fs, n->ino, 0, back, n->size, &got) == 0 && got == n->size && !memcmp(back, n->data, got));
    free(back);
    CHECK(senfs_getattr(w->fs, n->ino, &a) == 0);
    n->mtime = a.mtime;
    n->ctime = a.ctime;
    fswl_quiet(w, false);
}

void fswl_op_truncate(struct fswl *w)
{
    struct fsm_node *n = fswl_pick(w, SENFS_S_IFREG);
    struct senfs_attr a;
    int r;

    if (!n) return;
    a.size = rng_below(&w->rng, 3) ? rng_below(&w->rng, n->size + 5000) : rng_below(&w->rng, 20) * 4096;
    if (a.size > w->max_file) return;
    r = senfs_setattr(w->fs, n->ino, SENFS_SET_SIZE, &a);
    EXPECT(w, r == 0 || r == SENFS_ERR_NOSPC);
    if (r && !senfs_error(w->fs)) after_failed_truncate(w, n, a.size);
    if (!r) fswl_set_size(n, a.size);
    if (!r) fswl_stamp(w, n, true, true);
}

void fswl_op_read(struct fswl *w)
{
    static uint8_t buf[20000];
    struct fsm_node *n = fswl_pick(w, SENFS_S_IFREG);
    uint64_t off;
    size_t len, got = 0, want;
    int r;

    if (!n) return;
    off = rng_below(&w->rng, n->size + 100);
    len = (size_t)rng_below(&w->rng, sizeof(buf));
    want = off >= n->size ? 0 : (n->size - off < len ? (size_t)(n->size - off) : len);
    r = senfs_read(w->fs, n->ino, off, buf, len, &got);
    EXPECT(w, r == 0);
    if (!r) CHECK(got == want && (want == 0 || memcmp(buf, n->data + off, want) == 0));
}

/* An unlinked file that is still open: it can be read and written by number, and goes when it is reaped. */
void fswl_op_open(struct fswl *w)
{
    static uint8_t buf[70000];
    struct senfs_attr a;
    struct fsm_node *n;
    uint64_t off, sel = rng_below(&w->rng, 3);
    size_t len, got = 0;
    int slot, r;

    if (!w->nopen) return;
    slot = (int)rng_below(&w->rng, (uint64_t)w->nopen);
    n = w->open[slot];
    if (sel == 0) {
        len = (size_t)(1 + rng_below(&w->rng, 6000));
        off = rng_below(&w->rng, n->size + 3000);
        if (off + len > w->max_file) return;
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)rng_next(&w->rng);
        r = senfs_write(w->fs, n->ino, off, buf, len);
        EXPECT(w, r == 0 || r == SENFS_ERR_NOSPC);
        if (r) resync_file(w, n);
        if (r) return;
        if (off + len > n->size) fswl_set_size(n, off + len);
        memcpy(n->data + off, buf, len);
    } else if (sel == 1) {
        if (n->size > sizeof(buf)) return;
        r = senfs_read(w->fs, n->ino, 0, buf, sizeof(buf), &got);
        EXPECT(w, r == 0);
        if (!r) CHECK(got == n->size && memcmp(buf, n->data, got) == 0);
        fswl_quiet(w, true);
        CHECK(senfs_getattr(w->fs, n->ino, &a) == 0 && a.nlink == 0);
        fswl_quiet(w, false);
    } else {
        r = senfs_reap(w->fs, n->ino);
        EXPECT(w, r == 0);
        /* A reap that failed half-way leaves an orphan for recovery; either way the file is closed. */
        fswl_quiet(w, true);
        if (!r) CHECK(senfs_getattr(w->fs, n->ino, &a) == SENFS_ERR_NOENT);
        fswl_quiet(w, false);
        fsm_node_free(n);
        w->open[slot] = w->open[--w->nopen];
    }
}

/* Whole-file clone to a name: all or nothing, replacing what has the name. */
void fswl_op_clone_file(struct fswl *w)
{
    struct fsm_node *s = fswl_pick(w, SENFS_S_IFREG), *d = fswl_pick(w, SENFS_S_IFDIR), *old = NULL, *n;
    struct senfs_attr init = { .mode = (uint32_t)rng_below(&w->rng, 01000), .uid = (uint32_t)rng_below(&w->rng, 5),
                               .gid = (uint32_t)rng_below(&w->rng, 5) };
    char name[FSM_NAME];
    struct fsm_ent *e;
    uint64_t ino = 0;
    int r, want = 0;

    if (!s || w->model.n >= w->max_nodes) return;
    fswl_pick_name(w, name);
    e = fsm_ent_find(d, name);
    if (e) old = fsm_get(&w->model, e->ino);
    if (old && ISDIR(old)) want = SENFS_ERR_ISDIR;
    else if (old == s) want = SENFS_ERR_INVAL;
    r = senfs_clone_file(w->fs, s->ino, d->ino, name, strlen(name), &init, 0, &ino);
    EXPECT(w, r == want || (want == 0 && REFUSED(r)));
    if (r) return;
    if (old) fswl_stamp(w, fswl_model_unlink(w, d, name), false, true);
    n = fsm_add(&w->model, ino, SENFS_S_IFREG | init.mode);
    n->uid = init.uid;
    n->gid = init.gid;
    fswl_set_size(n, s->size);
    memcpy(n->data, s->data, s->size);
    fsm_ent_add(d, name, ino);
    n->mtime = n->ctime = -1;
    fswl_stamp(w, n, true, true);
    fswl_stamp(w, d, true, true);
}

void fswl_op_clone_range(struct fswl *w)
{
    struct fsm_node *s = fswl_pick(w, SENFS_S_IFREG), *d = fswl_pick(w, SENFS_S_IFREG);
    uint64_t soff, doff, len;
    int r;

    if (!s || !d || s == d || !s->size) return;
    soff = rng_below(&w->rng, s->size / 4096 + 1) * 4096;
    if (soff >= s->size) soff = 0;
    len = (1 + rng_below(&w->rng, (s->size - soff) / 4096 + 1)) * 4096;
    doff = rng_below(&w->rng, d->size / 4096 + 3) * 4096;
    if (soff + len >= s->size) {
        len = s->size - soff;                /* to the end of the source: the end may be unaligned ... */
        if (len % 4096 && doff + len < d->size) len -= len % 4096;       /* ... only at the end of dst */
    }
    if (!len || doff + len > w->max_file) return;
    r = senfs_clone_range(w->fs, s->ino, soff, d->ino, doff, len);
    EXPECT(w, r == 0 || r == SENFS_ERR_NOSPC);
    if (r) resync_file(w, d);
    if (r) return;
    if (doff + len > d->size) fswl_set_size(d, doff + len);
    memcpy(d->data + doff, s->data + soff, len);
    fswl_stamp(w, d, true, true);
}
