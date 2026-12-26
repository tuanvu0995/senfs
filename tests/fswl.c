/* Random file workload for the SenFS tests: drives a volume and the model of fsmodel.c together, predicting
 * the result of every operation from the model; see fsmodel.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fswl_internal.h"

const char *const fswl_op_names[17] = { "create", "mkdir", "symlink", "write", "truncate", "read", "unlink",
                                        "rmdir", "rename", "link", "setattr", "xattr", "clone", "clone-range",
                                        "lookup", "open-unlinked", "" };
enum { OP_CREATE, OP_MKDIR, OP_SYMLINK, OP_WRITE, OP_TRUNC, OP_READ, OP_UNLINK, OP_RMDIR, OP_RENAME, OP_LINK,
       OP_SETATTR, OP_XATTR, OP_CLONE, OP_CLONE_RANGE, OP_LOOKUP, OP_OPEN };

int64_t fswl_clock(void *ctx)
{
    return ++((struct fswl *)ctx)->clock;
}

/* The rules for timestamps: after an operation, node `n` must have a new mtime (m) and ctime (c), taken
 * from the clock during this operation, and must have kept the ones that are not named. */
void fswl_stamp(struct fswl *w, struct fsm_node *n, bool m, bool c)
{
    struct senfs_attr a;

    if (!w->check_times || !n) return;
    if (senfs_getattr(w->fs, n->ino, &a)) {
        w->faults++;
        return;
    }
    CHECK(m ? (a.mtime > w->t0 && a.mtime <= w->clock) : a.mtime == n->mtime);
    CHECK(c ? (a.ctime > w->t0 && a.ctime <= w->clock) : a.ctime == n->ctime);
    n->mtime = a.mtime;
    n->ctime = a.ctime;
}

void fswl_quiet(struct fswl *w, bool on)
{
    if (w->quiet) w->quiet(w->quiet_ctx, on);
}

void fswl_committed(void *ctx, uint64_t generation)
{
    struct fswl *w = ctx;
    bool loaded;

    fsm_free(&w->committed);
    fswl_quiet(w, true);
    loaded = fsm_load(w->fs, &w->committed);
    fswl_quiet(w, false);
    if (!loaded) {
        /* Under error injection the snapshot can be unreadable; the caller then cannot verify reverts. */
        fsm_free(&w->committed);
        w->have_committed = false;
        if (!w->tolerate) CHECK(!"commit hook could not read the volume");
        else w->faults++;
    } else {
        w->have_committed = true;
    }
    w->committed_gen = generation;
    w->commits++;
    if (w->on_commit && w->have_committed) w->on_commit(w->ctx, generation, fsm_hash(&w->committed));
}

void fswl_init(struct fswl *w, uint64_t seed)
{
    memset(w, 0, sizeof(*w));
    rng_seed(&w->rng, seed);
    fsm_init(&w->model);
    fsm_init(&w->committed);
    w->have_committed = true;
    w->max_file = 200000;
    w->max_nodes = 300;
}

void fswl_free(struct fswl *w)
{
    while (w->nopen) fsm_node_free(w->open[--w->nopen]);
    fsm_free(&w->model);
    fsm_free(&w->committed);
}

bool fswl_attach(struct fswl *w, struct senfs *fs, bool reverted)
{
    struct senfs_info info;

    w->fs = fs;
    senfs_stat(fs, &info);
    if (reverted) {
        if (!w->have_committed || info.generation != w->committed_gen) {
            /* The snapshot is missing or the volume is at another generation than the last hook saw
             * (a commit that reported failure but was durable): take the volume's word for it. */
            fsm_free(&w->committed);
            if (!fsm_load(fs, &w->committed)) return false;
            w->have_committed = true;
            w->committed_gen = info.generation;
        }
        fsm_free(&w->model);
        fsm_copy(&w->model, &w->committed);
    } else if (!w->committed_gen) {
        /* First attach: what mkfs made is the committed state. */
        fsm_free(&w->committed);
        if (!fsm_load(fs, &w->committed)) return false;
        w->committed_gen = info.generation;
        fsm_free(&w->model);
        fsm_copy(&w->model, &w->committed);
    }
    w->model.timed = w->check_times;
    /* Whatever was unlinked and kept open is deleted by the recovery below. */
    while (w->nopen) fsm_node_free(w->open[--w->nopen]);
    if (!info.tx_open && senfs_tx_begin(fs)) return false;
    return senfs_recover(fs) == 0;
}

struct fsm_node *fswl_pick(struct fswl *w, uint32_t type)
{
    size_t start = (size_t)rng_below(&w->rng, w->model.n);

    for (size_t i = 0; i < w->model.n; i++) {
        struct fsm_node *n = w->model.nodes[(start + i) % w->model.n];

        if (!type || (n->mode & SENFS_S_IFMT) == type) return n;
    }
    return NULL;
}

void fswl_pick_name(struct fswl *w, char *name)
{
    uint64_t sel = rng_below(&w->rng, 12);

    if (sel == 0) {
        /* A long name: with few hash bits several of these cannot share one item. */
        memset(name, 'L', 240);
        snprintf(name + 240, 16, "-%u", (unsigned)rng_below(&w->rng, 16));
    } else {
        snprintf(name, FSM_NAME, "n%u", (unsigned)rng_below(&w->rng, 24));
    }
}

/* Pick an existing entry: its directory and name. False when the tree is empty. */
static bool pick_entry(struct fswl *w, struct fsm_node **dir, char *name)
{
    size_t start = (size_t)rng_below(&w->rng, w->model.n);

    for (size_t i = 0; i < w->model.n; i++) {
        struct fsm_node *d = w->model.nodes[(start + i) % w->model.n];

        if (ISDIR(d) && d->nents) {
            snprintf(name, FSM_NAME, "%s", d->ents[rng_below(&w->rng, d->nents)].name);
            *dir = d;
            return true;
        }
    }
    return false;
}

/* The model side of losing a name. Returns the inode if it still has other names. */
struct fsm_node *fswl_model_unlink(struct fswl *w, struct fsm_node *d, const char *name)
{
    struct fsm_node *n = fsm_get(&w->model, fsm_ent_find(d, name)->ino);

    fsm_ent_del(d, name);
    if (ISDIR(n) || --n->nlink == 0) {
        fsm_remove(&w->model, n->ino);
        return NULL;
    }
    return n;
}

static bool is_below(struct fswl *w, struct fsm_node *inner, struct fsm_node *outer)
{
    /* Walk down from `outer`: the tree is small. */
    if (inner == outer) return true;
    for (size_t i = 0; i < outer->nents; i++) {
        struct fsm_node *c = fsm_get(&w->model, outer->ents[i].ino);

        if (ISDIR(c) && is_below(w, inner, c)) return true;
    }
    return false;
}

static void op_create(struct fswl *w, int op)
{
    static const uint32_t types[] = { SENFS_S_IFREG, SENFS_S_IFDIR, SENFS_S_IFLNK };
    struct fsm_node *d = fswl_pick(w, SENFS_S_IFDIR), *n;
    struct senfs_attr init = { .mode = types[op] | (uint32_t)rng_below(&w->rng, 01000),
                               .uid = (uint32_t)rng_below(&w->rng, 5), .gid = (uint32_t)rng_below(&w->rng, 5) };
    char name[FSM_NAME], target[64];
    uint64_t ino = 0;
    bool exists;
    int r;

    if (w->model.n >= w->max_nodes) return;
    fswl_pick_name(w, name);
    if (name[0] == 'L') d = fsm_get(&w->model, ROOT);        /* long names gather where they can collide */
    snprintf(target, sizeof(target), "../target-%u", (unsigned)rng_below(&w->rng, 100000));
    exists = fsm_ent_find(d, name) != NULL;
    r = senfs_create(w->fs, d->ino, name, strlen(name), &init, op == OP_SYMLINK ? target : NULL,
                     op == OP_SYMLINK ? strlen(target) : 0, &ino);
    EXPECT(w, exists ? r == SENFS_ERR_EXIST : (r == 0 || REFUSED(r)));
    if (r) return;
    n = fsm_add(&w->model, ino, init.mode);
    n->uid = init.uid;
    n->gid = init.gid;
    if (op == OP_SYMLINK) {
        fswl_set_size(n, strlen(target));
        memcpy(n->data, target, n->size);
    } else if (op == OP_CREATE) {
        fswl_set_size(n, 0);
    }
    fsm_ent_add(d, name, ino);
    n->mtime = n->ctime = -1;                /* any value it cannot have: both must be set now */
    fswl_stamp(w, n, true, true);
    fswl_stamp(w, d, true, true);
}

static void op_remove(struct fswl *w, bool dir)
{
    struct fsm_node *d, *n;
    char name[FSM_NAME];
    bool keep;
    int r, want;

    if (!pick_entry(w, &d, name)) return;
    n = fsm_get(&w->model, fsm_ent_find(d, name)->ino);
    /* Now and then the last name of a file goes while the file stays "open". */
    keep = !dir && ISREG(n) && n->nlink == 1 && w->nopen < 4 && rng_below(&w->rng, 3) == 0;
    if (dir) {
        want = !ISDIR(n) ? SENFS_ERR_NOTDIR : n->nents ? SENFS_ERR_NOTEMPTY : 0;
        r = senfs_rmdir(w->fs, d->ino, name, strlen(name));
    } else {
        want = ISDIR(n) ? SENFS_ERR_ISDIR : 0;
        r = senfs_unlink(w->fs, d->ino, name, strlen(name), keep ? SENFS_KEEP_OPEN : 0);
    }
    EXPECT(w, r == want);                    /* removing a name is never refused for space */
    if (r) return;
    if (keep) {
        fsm_ent_del(d, name);
        w->open[w->nopen++] = fsm_detach(&w->model, n->ino);
        w->kept_open++;
    } else {
        fswl_stamp(w, fswl_model_unlink(w, d, name), false, true);
    }
    fswl_stamp(w, d, true, true);
}

static void op_rename(struct fswl *w)
{
    struct fsm_node *od, *nd = fswl_pick(w, SENFS_S_IFDIR), *src, *dst = NULL;
    char oname[FSM_NAME], nname[FSM_NAME];
    struct fsm_ent *de;
    uint64_t src_ino;
    int r, want = 0;

    if (!pick_entry(w, &od, oname)) return;
    fswl_pick_name(w, nname);
    if (rng_below(&w->rng, 4) == 0) nd = od;
    src = fsm_get(&w->model, fsm_ent_find(od, oname)->ino);
    src_ino = src->ino;
    de = fsm_ent_find(nd, nname);
    if (de) dst = fsm_get(&w->model, de->ino);
    if (dst == src) {
        want = 0;
    } else {
        if (dst && ISDIR(src) && !ISDIR(dst)) want = SENFS_ERR_NOTDIR;
        else if (dst && !ISDIR(src) && ISDIR(dst)) want = SENFS_ERR_ISDIR;
        else if (dst && ISDIR(src) && dst->nents) want = SENFS_ERR_NOTEMPTY;
        else if (ISDIR(src) && nd != od && is_below(w, nd, src)) want = SENFS_ERR_INVAL;
    }
    r = senfs_rename(w->fs, od->ino, oname, strlen(oname), nd->ino, nname, strlen(nname), 0);
    EXPECT(w, r == want || (want == 0 && REFUSED(r)));
    if (r || dst == src) return;
    if (dst) fswl_stamp(w, fswl_model_unlink(w, nd, nname), false, true);
    fsm_ent_del(od, oname);
    fsm_ent_add(nd, nname, src_ino);
    fswl_stamp(w, src, false, true);
    fswl_stamp(w, od, true, true);
    if (nd != od) fswl_stamp(w, nd, true, true);
}

static void op_link(struct fswl *w)
{
    struct fsm_node *n = fswl_pick(w, 0), *d = fswl_pick(w, SENFS_S_IFDIR);
    char name[FSM_NAME];
    int r, want;

    if (n->ino == ROOT) return;
    fswl_pick_name(w, name);
    want = ISDIR(n) ? SENFS_ERR_PERM : fsm_ent_find(d, name) ? SENFS_ERR_EXIST : 0;
    r = senfs_link(w->fs, n->ino, d->ino, name, strlen(name));
    EXPECT(w, r == want || (want == 0 && REFUSED(r)));
    if (r) return;
    n->nlink++;
    fsm_ent_add(d, name, n->ino);
    fswl_stamp(w, n, false, true);
    fswl_stamp(w, d, true, true);
}

static void op_setattr(struct fswl *w)
{
    struct fsm_node *n = fswl_pick(w, 0);
    struct senfs_attr a = { .mode = (uint32_t)rng_below(&w->rng, 010000), .uid = (uint32_t)rng_below(&w->rng, 9),
                            .gid = (uint32_t)rng_below(&w->rng, 9), .atime = (int64_t)rng_next(&w->rng),
                            .mtime = (int64_t)rng_next(&w->rng) };
    uint32_t mask = (uint32_t)rng_below(&w->rng, 8) | SENFS_SET_ATIME | SENFS_SET_MTIME;
    struct senfs_attr back;
    int r = senfs_setattr(w->fs, n->ino, mask, &a);

    EXPECT(w, r == 0 || r == SENFS_ERR_NOSPC);
    if (r) return;
    if (mask & SENFS_SET_MODE) n->mode = (n->mode & SENFS_S_IFMT) | (a.mode & 07777);
    if (mask & SENFS_SET_UID) n->uid = a.uid;
    if (mask & SENFS_SET_GID) n->gid = a.gid;
    fswl_quiet(w, true);
    CHECK(senfs_getattr(w->fs, n->ino, &back) == 0 && back.atime == a.atime && back.mtime == a.mtime);
    fswl_quiet(w, false);
    n->mtime = a.mtime;                      /* set explicitly; ctime is the time of the change */
    fswl_stamp(w, n, false, true);
}

static void op_xattr(struct fswl *w)
{
    struct fsm_node *n = fswl_pick(w, 0);
    char name[24];
    uint8_t val[48];
    uint32_t len = (uint32_t)rng_below(&w->rng, sizeof(val) + 1);
    int at = -1, r;

    snprintf(name, sizeof(name), "user.x%u", (unsigned)rng_below(&w->rng, 8));
    for (int i = 0; i < n->nxattrs; i++) {
        if (!strcmp(n->xattrs[i].name, name)) at = i;
    }
    for (uint32_t i = 0; i < len; i++) val[i] = (uint8_t)rng_next(&w->rng);
    if (rng_below(&w->rng, 3) == 0) {
        r = senfs_xattr_remove(w->fs, n->ino, name, strlen(name));
        EXPECT(w, r == (at < 0 ? SENFS_ERR_NODATA : 0));
        if (!r) n->xattrs[at] = n->xattrs[--n->nxattrs];
        if (!r) fswl_stamp(w, n, false, true);
        return;
    }
    if (at < 0 && n->nxattrs == FSM_XATTRS) return;
    r = senfs_xattr_set(w->fs, n->ino, name, strlen(name), val, len);
    EXPECT(w, r == 0 || REFUSED(r));
    if (r) return;
    if (at < 0) at = n->nxattrs++;
    memset(&n->xattrs[at], 0, sizeof(n->xattrs[at]));
    snprintf(n->xattrs[at].name, sizeof(n->xattrs[at].name), "%s", name);
    memcpy(n->xattrs[at].val, val, len);
    n->xattrs[at].len = len;
    fswl_stamp(w, n, false, true);
}

static void op_lookup(struct fswl *w)
{
    struct fsm_node *d = fswl_pick(w, SENFS_S_IFDIR);
    struct fsm_ent *e;
    char name[FSM_NAME];
    uint64_t ino = 0;
    int r;

    fswl_pick_name(w, name);
    e = fsm_ent_find(d, name);
    r = senfs_lookup(w->fs, d->ino, name, strlen(name), &ino);
    EXPECT(w, r == (e ? 0 : SENFS_ERR_NOENT));
    if (!r && e) CHECK(ino == e->ino);
}

void fswl_op(struct fswl *w)
{
    /* Weights out of 100. */
    static const struct { int op, weight; } table[] = {
        { OP_CREATE, 10 }, { OP_MKDIR, 5 }, { OP_SYMLINK, 3 }, { OP_WRITE, 24 }, { OP_TRUNC, 6 }, { OP_READ, 8 },
        { OP_UNLINK, 8 }, { OP_RMDIR, 3 }, { OP_RENAME, 9 }, { OP_LINK, 4 }, { OP_SETATTR, 4 }, { OP_XATTR, 5 },
        { OP_CLONE, 3 }, { OP_CLONE_RANGE, 5 }, { OP_LOOKUP, 1 }, { OP_OPEN, 2 },
    };
    int pick_w = (int)rng_below(&w->rng, 100), op = OP_LOOKUP;

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (pick_w < table[i].weight) {
            op = table[i].op;
            break;
        }
        pick_w -= table[i].weight;
    }
    w->ops++;
    w->by_op[op]++;
    w->t0 = w->clock;
    switch (op) {
    case OP_CREATE: case OP_MKDIR: case OP_SYMLINK: op_create(w, op); break;
    case OP_WRITE: fswl_op_write(w); break;
    case OP_TRUNC: fswl_op_truncate(w); break;
    case OP_READ: fswl_op_read(w); break;
    case OP_UNLINK: op_remove(w, false); break;
    case OP_RMDIR: op_remove(w, true); break;
    case OP_RENAME: op_rename(w); break;
    case OP_LINK: op_link(w); break;
    case OP_SETATTR: op_setattr(w); break;
    case OP_XATTR: op_xattr(w); break;
    case OP_CLONE: fswl_op_clone_file(w); break;
    case OP_CLONE_RANGE: fswl_op_clone_range(w); break;
    case OP_OPEN: fswl_op_open(w); break;
    default: op_lookup(w); break;
    }
}

bool fswl_commit(struct fswl *w)
{
    uint64_t before = w->committed_gen;
    struct fsmodel want;
    int r = senfs_sync(w->fs);
    bool ok;

    EXPECT(w, r == 0);
    if (r) return false;
    if (w->committed_gen == before) return true;             /* nothing had changed */
    /* The snapshot the hook took from the volume must be what the independent model says. */
    fsm_copy(&want, &w->model);
    fsm_normalize(&want);
    ok = w->have_committed && fsm_equal(&want, &w->committed, "commit");
    if (!w->tolerate || w->have_committed) CHECK(ok);
    fsm_free(&want);
    return ok;
}

void fswl_abort(struct fswl *w)
{
    CHECK(senfs_tx_abort(w->fs) == 0);
    CHECK(fswl_attach(w, w->fs, true));
}
