/* File tree model for the SenFS tests; see fsmodel.h. The random workload that uses it is in fswl.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsmodel.h"

#define ROOT SENFS_ROOT_INO

/* ---- model ---- */

static size_t fsm_lower(const struct fsmodel *m, uint64_t ino)
{
    size_t lo = 0, hi = m->n;

    while (lo < hi) {
        size_t mid = (lo + hi) / 2;

        if (m->nodes[mid]->ino < ino) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

struct fsm_node *fsm_get(const struct fsmodel *m, uint64_t ino)
{
    size_t i = fsm_lower(m, ino);

    return i < m->n && m->nodes[i]->ino == ino ? m->nodes[i] : NULL;
}

struct fsm_node *fsm_add(struct fsmodel *m, uint64_t ino, uint32_t mode)
{
    size_t i = fsm_lower(m, ino);
    struct fsm_node *n = calloc(1, sizeof(*n));

    REQUIRE(n != NULL);
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 64;
        m->nodes = realloc(m->nodes, m->cap * sizeof(*m->nodes));
        REQUIRE(m->nodes != NULL);
    }
    memmove(&m->nodes[i + 1], &m->nodes[i], (m->n - i) * sizeof(*m->nodes));
    m->nodes[i] = n;
    m->n++;
    n->ino = ino;
    n->mode = mode;
    n->nlink = 1;
    return n;
}

void fsm_node_free(struct fsm_node *n)
{
    free(n->data);
    free(n->ents);
    free(n);
}

struct fsm_node *fsm_detach(struct fsmodel *m, uint64_t ino)
{
    size_t i = fsm_lower(m, ino);
    struct fsm_node *n = m->nodes[i];

    memmove(&m->nodes[i], &m->nodes[i + 1], (m->n - i - 1) * sizeof(*m->nodes));
    m->n--;
    return n;
}

void fsm_remove(struct fsmodel *m, uint64_t ino)
{
    fsm_node_free(fsm_detach(m, ino));
}

void fsm_init(struct fsmodel *m)
{
    memset(m, 0, sizeof(*m));
    fsm_add(m, ROOT, SENFS_S_IFDIR | 0755);
}

void fsm_free(struct fsmodel *m)
{
    for (size_t i = 0; i < m->n; i++) fsm_node_free(m->nodes[i]);
    free(m->nodes);
    memset(m, 0, sizeof(*m));
}

void fsm_copy(struct fsmodel *dst, const struct fsmodel *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->timed = src->timed;
    for (size_t i = 0; i < src->n; i++) {
        const struct fsm_node *s = src->nodes[i];
        struct fsm_node *d = fsm_add(dst, s->ino, s->mode);

        *d = *s;
        d->data = NULL;
        d->ents = NULL;
        d->cap_ents = s->nents;
        if (s->data) {
            d->data = malloc(s->size ? s->size : 1);
            REQUIRE(d->data != NULL);
            memcpy(d->data, s->data, s->size);
        }
        if (s->nents) {
            d->ents = malloc(s->nents * sizeof(*d->ents));
            REQUIRE(d->ents != NULL);
            memcpy(d->ents, s->ents, s->nents * sizeof(*d->ents));
        }
    }
}

struct fsm_ent *fsm_ent_find(struct fsm_node *d, const char *name)
{
    for (size_t i = 0; i < d->nents; i++) {
        if (!strcmp(d->ents[i].name, name)) return &d->ents[i];
    }
    return NULL;
}

void fsm_ent_add(struct fsm_node *d, const char *name, uint64_t ino)
{
    if (d->nents == d->cap_ents) {
        d->cap_ents = d->cap_ents ? d->cap_ents * 2 : 8;
        d->ents = realloc(d->ents, d->cap_ents * sizeof(*d->ents));
        REQUIRE(d->ents != NULL);
    }
    memset(&d->ents[d->nents], 0, sizeof(d->ents[0]));       /* entries are compared as bytes */
    snprintf(d->ents[d->nents].name, FSM_NAME, "%s", name);
    d->ents[d->nents++].ino = ino;
}

void fsm_ent_del(struct fsm_node *d, const char *name)
{
    struct fsm_ent *e = fsm_ent_find(d, name);

    *e = d->ents[--d->nents];
}

/* Link count a directory must have: 2 plus its subdirectories. */
static uint32_t dir_nlink(const struct fsmodel *m, const struct fsm_node *d)
{
    uint32_t n = 2;

    for (size_t i = 0; i < d->nents; i++) {
        const struct fsm_node *c = fsm_get(m, d->ents[i].ino);

        if (c && ISDIR(c)) n++;
    }
    return n;
}

static int ent_cmp(const void *a, const void *b)
{
    return strcmp(((const struct fsm_ent *)a)->name, ((const struct fsm_ent *)b)->name);
}

static int xattr_cmp(const void *a, const void *b)
{
    return strcmp(((const struct fsm_xattr *)a)->name, ((const struct fsm_xattr *)b)->name);
}

/* Entries and attributes in a fixed order, so that two equal trees are equal byte for byte. */
void fsm_normalize(struct fsmodel *m)
{
    for (size_t i = 0; i < m->n; i++) {
        struct fsm_node *n = m->nodes[i];

        if (n->nents) qsort(n->ents, n->nents, sizeof(*n->ents), ent_cmp);
        if (n->nxattrs) qsort(n->xattrs, (size_t)n->nxattrs, sizeof(n->xattrs[0]), xattr_cmp);
        if (ISDIR(n)) n->nlink = dir_nlink(m, n);
    }
}

bool fsm_load(struct senfs *fs, struct fsmodel *m)
{
    uint64_t *queue = NULL;
    size_t head = 0, tail = 0, cap = 0;
    bool ok = true;

    memset(m, 0, sizeof(*m));
    queue = malloc(64 * sizeof(*queue));
    cap = 64;
    queue[tail++] = ROOT;
    while (ok && head < tail) {
        uint64_t ino = queue[head++];
        struct senfs_dir_cursor cur = { 0 };
        struct senfs_dirent e;
        struct senfs_attr a;
        struct fsm_node *n;
        char names[512];
        size_t got = 0, need = 0;

        if (fsm_get(m, ino)) continue;                       /* a second name of the same inode */
        if (senfs_getattr(fs, ino, &a)) { ok = false; break; }
        n = fsm_add(m, ino, a.mode);
        n->uid = a.uid;
        n->gid = a.gid;
        n->nlink = a.nlink;
        n->mtime = a.mtime;
        n->ctime = a.ctime;
        n->size = ISDIR(n) ? 0 : a.size;
        if (ISREG(n) || ISLNK(n)) {
            n->data = malloc(a.size ? a.size : 1);
            REQUIRE(n->data != NULL);
            if (ISREG(n)) ok = senfs_read(fs, ino, 0, n->data, a.size, &got) == 0 && got == a.size;
            else ok = senfs_readlink(fs, ino, (char *)n->data, a.size, &got) == 0 && got == a.size;
        }
        if (ok && senfs_xattr_list(fs, ino, names, sizeof(names), &need) == 0 && need <= sizeof(names)) {
            for (size_t p = 0; p < need && n->nxattrs < FSM_XATTRS; p += strlen(names + p) + 1) {
                struct fsm_xattr *x = &n->xattrs[n->nxattrs++];
                size_t len = 0;

                snprintf(x->name, sizeof(x->name), "%s", names + p);
                if (senfs_xattr_get(fs, ino, x->name, strlen(x->name), x->val, sizeof(x->val), &len) ||
                    len > sizeof(x->val)) {
                    ok = false;
                }
                x->len = (uint32_t)len;
            }
        } else {
            ok = false;
        }
        while (ok && ISDIR(n)) {
            int r = senfs_readdir(fs, ino, &cur, &e);

            if (r == SENFS_ERR_NOENT) break;
            if (r) { ok = false; break; }
            fsm_ent_add(n, e.name, e.ino);
            if (tail == cap) {
                cap *= 2;
                queue = realloc(queue, cap * sizeof(*queue));
                REQUIRE(queue != NULL);
            }
            queue[tail++] = e.ino;
        }
        if (ok && ISDIR(n) && a.size != n->nents) ok = false;
    }
    free(queue);
    m->timed = true;
    if (ok) fsm_normalize(m);
    return ok;
}

bool fsm_equal(const struct fsmodel *a, const struct fsmodel *b, const char *tag)
{
    if (a->n != b->n) {
        printf("  %s: %zu inodes against %zu\n", tag, a->n, b->n);
        for (size_t i = 0; i < a->n || i < b->n; i++) {
            uint64_t x = i < a->n ? a->nodes[i]->ino : 0, y = i < b->n ? b->nodes[i]->ino : 0;

            if (x != y) {
                printf("  %s: first difference: inode %llu against %llu\n", tag, (unsigned long long)x,
                       (unsigned long long)y);
                break;
            }
        }
        return false;
    }
    for (size_t i = 0; i < a->n; i++) {
        const struct fsm_node *x = a->nodes[i], *y = b->nodes[i];
        const char *what = NULL;

        if (x->ino != y->ino) what = "inode number";
        else if (x->mode != y->mode) what = "mode";
        else if (x->uid != y->uid || x->gid != y->gid) what = "owner";
        else if (x->nlink != y->nlink) what = "link count";
        else if (x->size != y->size) what = "size";
        else if (a->timed && b->timed && x->mtime != y->mtime) what = "mtime";
        else if (a->timed && b->timed && x->ctime != y->ctime) what = "ctime";
        else if (x->data && memcmp(x->data, y->data, x->size)) what = "content";
        else if (x->nents != y->nents) what = "number of entries";
        else if (x->nents && memcmp(x->ents, y->ents, x->nents * sizeof(*x->ents))) what = "entries";
        else if (x->nxattrs != y->nxattrs) what = "number of attributes";
        else if (memcmp(x->xattrs, y->xattrs, (size_t)x->nxattrs * sizeof(x->xattrs[0]))) what = "attributes";
        if (what) {
            printf("  %s: inode %llu differs in %s (mode %o, size %llu against %llu, links %u against %u)\n", tag,
                   (unsigned long long)x->ino, what, x->mode, (unsigned long long)x->size,
                   (unsigned long long)y->size, x->nlink, y->nlink);
            if (!strcmp(what, "content")) {
                uint64_t at = 0;

                while (x->data[at] == y->data[at]) at++;
                printf("    first differing byte at %llu: %02x against %02x\n", (unsigned long long)at,
                       x->data[at], y->data[at]);
            }
            return false;
        }
    }
    return true;
}

uint64_t fsm_hash(const struct fsmodel *m)
{
    uint64_t h = 0xCBF29CE484222325ull;
#define MIX(p, len) do { \
    const uint8_t *q_ = (const uint8_t *)(p); \
    for (size_t i_ = 0; i_ < (len); i_++) h = (h ^ q_[i_]) * 0x100000001B3ull; \
} while (0)

    for (size_t i = 0; i < m->n; i++) {
        const struct fsm_node *n = m->nodes[i];

        MIX(&n->ino, 8);
        MIX(&n->mode, 4);
        MIX(&n->uid, 4);
        MIX(&n->gid, 4);
        MIX(&n->nlink, 4);
        MIX(&n->size, 8);
        MIX(&n->mtime, 8);
        MIX(&n->ctime, 8);
        if (n->data) MIX(n->data, n->size);
        for (size_t e = 0; e < n->nents; e++) {
            MIX(n->ents[e].name, strlen(n->ents[e].name) + 1);
            MIX(&n->ents[e].ino, 8);
        }
        for (int x = 0; x < n->nxattrs; x++) {
            MIX(n->xattrs[x].name, strlen(n->xattrs[x].name) + 1);
            MIX(n->xattrs[x].val, n->xattrs[x].len);
        }
    }
#undef MIX
    return h;
}

uint64_t fsm_fs_hash(struct senfs *fs, int *err)
{
    struct fsmodel loaded;
    uint64_t h = 0;

    *err = fsm_load(fs, &loaded) ? 0 : SENFS_ERR_IO;
    if (!*err) h = fsm_hash(&loaded);
    fsm_free(&loaded);
    return h;
}

bool fsm_matches(struct senfs *fs, const struct fsmodel *m, const char *tag)
{
    struct fsmodel loaded, want;
    bool ok;

    if (!fsm_load(fs, &loaded)) {
        printf("  %s: cannot read the volume\n", tag);
        fsm_free(&loaded);
        return false;
    }
    fsm_copy(&want, m);
    fsm_normalize(&want);
    ok = fsm_equal(&want, &loaded, tag);
    fsm_free(&want);
    fsm_free(&loaded);
    return ok;
}
