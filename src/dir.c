/* SenFS directories: entries keyed by name hash, back references, and the operations on names
 * (docs/senfs-format.md sections 6.2 and 6.3).
 *
 * Every public function here that changes something is one atomic operation: it checks everything that
 * can be refused (missing names, wrong types, items that would overflow) before it reserves, and after the
 * reservation nothing can fail short of an I/O error. An inode that loses its last name gets an orphan item
 * in the same operation and is deleted afterwards by senfs_reap() (orphan.c), in steps.
 *
 * fs->item_a holds the directory entry item being edited, fs->item_b the back reference item. */
#include "senfs_internal.h"

uint64_t senfs_name_hash(const struct senfs *fs, const char *name, size_t len)
{
    uint64_t h = 0xCBF29CE484222325ull;

    for (size_t i = 0; i < len; i++) h = (h ^ (uint8_t)name[i]) * 0x100000001B3ull;
    return fs->hash_bits && fs->hash_bits < 64 ? h & ((1ull << fs->hash_bits) - 1) : h;
}

bool senfs_name_ok(const char *name, size_t len)
{
    if (len == 0 || len > SENFS_NAME_MAX) return false;
    if (name[0] == '.' && (len == 1 || (len == 2 && name[1] == '.'))) return false;
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '/' || name[i] == 0) return false;
    }
    return true;
}

/* ---- directory entry items ---- */

/* Load the entry item for `name` into item_a; *total is its length (0 when there is none). */
static int dent_load(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint32_t *total)
{
    struct senfs_key key = { dir, SENFS_ITEM_DIRENT, senfs_name_hash(fs, name, len) };
    int r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_EQ, NULL, fs->item_a, SENFS_MAX_VALUE, total);

    if (r == SENFS_ERR_NOENT) {
        *total = 0;
        return 0;
    }
    return r;
}

/* Offset of the entry for `name` in item_a, or -1. Returns SENFS_ERR_CORRUPT through *bad. */
static int dent_scan(const uint8_t *item, uint32_t total, const char *name, size_t len, bool *bad)
{
    uint32_t pos = 0;

    *bad = false;
    while (pos < total) {
        uint32_t nl = pos + SENFS_DENT_HDR <= total ? item[pos + 10] : 0;

        if (!nl || pos + SENFS_DENT_HDR + nl > total) {
            *bad = true;
            return -1;
        }
        if (nl == len && memcmp(item + pos + SENFS_DENT_HDR, name, len) == 0) return (int)pos;
        pos += SENFS_DENT_HDR + nl;
    }
    return -1;
}

static int dent_store(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint32_t total)
{
    struct senfs_key key = { dir, SENFS_ITEM_DIRENT, senfs_name_hash(fs, name, len) };

    return total ? senfs_bt_put(fs, senfs_ft(fs), &key, fs->item_a, total)
                 : senfs_bt_delete(fs, senfs_ft(fs), &key);
}

/* Look a name up. 0, SENFS_ERR_NOENT, or an error. */
int senfs_dent_find(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint64_t *ino, uint32_t *type)
{
    uint32_t total;
    bool bad;
    int r = dent_load(fs, dir, name, len, &total), pos;

    if (r) return r;
    pos = dent_scan(fs->item_a, total, name, len, &bad);
    if (bad) return SENFS_ERR_CORRUPT;
    if (pos < 0) return SENFS_ERR_NOENT;
    *ino = senfs_get64(fs->item_a + pos);
    *type = (uint32_t)fs->item_a[pos + 8] << 12;
    return 0;
}

/* Can `name` be added to `dir`? 0, SENFS_ERR_EXIST or SENFS_ERR_OVERFLOW. */
int senfs_dent_room(struct senfs *fs, uint64_t dir, const char *name, size_t len)
{
    uint32_t total;
    bool bad;
    int r = dent_load(fs, dir, name, len, &total);

    if (r) return r;
    if (dent_scan(fs->item_a, total, name, len, &bad) >= 0) return SENFS_ERR_EXIST;
    if (bad) return SENFS_ERR_CORRUPT;
    return total + SENFS_DENT_HDR + len <= SENFS_MAX_VALUE ? 0 : SENFS_ERR_OVERFLOW;
}

int senfs_dent_add(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint64_t ino, uint32_t type)
{
    uint32_t total, pos;
    unsigned tag, top = 0;
    bool taken = true;
    uint8_t *e;
    int r = dent_load(fs, dir, name, len, &total);

    if (r) return r;
    if (total + SENFS_DENT_HDR + len > SENFS_MAX_VALUE) return SENFS_ERR_OVERFLOW;
    for (pos = 0; pos + SENFS_DENT_HDR <= total; pos += SENFS_DENT_HDR + fs->item_a[pos + 10]) {
        if (fs->item_a[pos + 9] > top) top = fs->item_a[pos + 9];
    }
    /* One above the highest tag; once that is 255, the lowest one that is free (an item holds few entries). */
    tag = top < 255 ? top + 1 : 0;
    while (taken && top == 255) {
        tag++;
        taken = false;
        for (pos = 0; pos + SENFS_DENT_HDR <= total; pos += SENFS_DENT_HDR + fs->item_a[pos + 10]) {
            if (fs->item_a[pos + 9] == tag) taken = true;
        }
    }
    e = fs->item_a + total;
    senfs_put64(e, ino);
    e[8] = (uint8_t)(type >> 12);
    e[9] = (uint8_t)tag;
    e[10] = (uint8_t)len;
    memcpy(e + SENFS_DENT_HDR, name, len);
    return dent_store(fs, dir, name, len, total + SENFS_DENT_HDR + (uint32_t)len);
}

/* Remove the entry, or with `replace` point it at another inode (the tag stays: same name, same place). */
int senfs_dent_change(struct senfs *fs, uint64_t dir, const char *name, size_t len, bool replace,
                       uint64_t ino, uint32_t type)
{
    uint32_t total, size = SENFS_DENT_HDR + (uint32_t)len;
    bool bad;
    int r = dent_load(fs, dir, name, len, &total), pos;

    if (r) return r;
    pos = dent_scan(fs->item_a, total, name, len, &bad);
    if (pos < 0) return SENFS_ERR_CORRUPT;
    if (replace) {
        senfs_put64(fs->item_a + pos, ino);
        fs->item_a[pos + 8] = (uint8_t)(type >> 12);
        return dent_store(fs, dir, name, len, total);
    }
    memmove(fs->item_a + pos, fs->item_a + pos + size, total - (uint32_t)pos - size);
    return dent_store(fs, dir, name, len, total - size);
}

/* ---- back reference items ---- */

static int bref_load(struct senfs *fs, uint64_t ino, uint64_t parent, uint32_t *total)
{
    struct senfs_key key = { ino, SENFS_ITEM_BACKREF, parent };
    int r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_EQ, NULL, fs->item_b, SENFS_MAX_VALUE, total);

    if (r == SENFS_ERR_NOENT) {
        *total = 0;
        return 0;
    }
    return r;
}

int senfs_bref_room(struct senfs *fs, uint64_t ino, uint64_t parent, size_t len)
{
    uint32_t total;
    int r = bref_load(fs, ino, parent, &total);

    if (r) return r;
    return total + 1 + len <= SENFS_MAX_VALUE ? 0 : SENFS_ERR_MLINK;
}

int senfs_bref_change(struct senfs *fs, uint64_t ino, uint64_t parent, const char *name, size_t len, bool add)
{
    struct senfs_key key = { ino, SENFS_ITEM_BACKREF, parent };
    uint32_t total, pos = 0;
    int r = bref_load(fs, ino, parent, &total);

    if (r) return r;
    if (add) {
        if (total + 1 + len > SENFS_MAX_VALUE) return SENFS_ERR_MLINK;
        fs->item_b[total] = (uint8_t)len;
        memcpy(fs->item_b + total + 1, name, len);
        return senfs_bt_put(fs, senfs_ft(fs), &key, fs->item_b, total + 1 + (uint32_t)len);
    }
    while (pos < total) {
        uint32_t nl = fs->item_b[pos];

        if (!nl || pos + 1 + nl > total) return SENFS_ERR_CORRUPT;
        if (nl == len && memcmp(fs->item_b + pos + 1, name, len) == 0) break;
        pos += 1 + nl;
    }
    if (pos >= total) return SENFS_ERR_CORRUPT;
    memmove(fs->item_b + pos, fs->item_b + pos + 1 + len, total - pos - 1 - (uint32_t)len);
    total -= 1 + (uint32_t)len;
    return total ? senfs_bt_put(fs, senfs_ft(fs), &key, fs->item_b, total)
                 : senfs_bt_delete(fs, senfs_ft(fs), &key);
}

int senfs_bref_has(struct senfs *fs, uint64_t ino, uint64_t parent, const char *name, size_t len)
{
    uint32_t total, pos = 0;
    int r = bref_load(fs, ino, parent, &total);

    while (!r && pos < total) {
        uint32_t nl = fs->item_b[pos];

        if (!nl || pos + 1 + nl > total) return SENFS_ERR_CORRUPT;
        if (nl == len && memcmp(fs->item_b + pos + 1, name, len) == 0) return 0;
        pos += 1 + nl;
    }
    return r ? r : SENFS_ERR_NOENT;
}

int senfs_dir_parent(struct senfs *fs, uint64_t dir, uint64_t *parent)
{
    struct senfs_key key = { dir, SENFS_ITEM_BACKREF, 0 }, found;
    int r;

    if (dir == SENFS_ROOT_INO) {
        *parent = dir;
        return 0;
    }
    r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_GE, &found, NULL, 0, NULL);
    if (r == SENFS_ERR_NOENT || (!r && (found.obj != dir || found.type != SENFS_ITEM_BACKREF))) {
        return SENFS_ERR_CORRUPT;
    }
    if (!r) *parent = found.off;
    return r;
}

/* ---- lookups ---- */

/* The attributes of a directory that can take or lose names. */
int senfs_dir_get(struct senfs *fs, uint64_t dir, struct senfs_attr *a)
{
    int r = senfs_getattr(fs, dir, a);

    if (r) return r;
    if (senfs_type(a->mode) != SENFS_S_IFDIR) return SENFS_ERR_NOTDIR;
    return a->nlink ? 0 : SENFS_ERR_NOENT;               /* a removed directory takes no new names */
}

int senfs_lookup(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint64_t *ino)
{
    struct senfs_attr d;
    uint32_t type;
    int r = senfs_getattr(fs, dir, &d);

    if (r) return r;
    if (senfs_type(d.mode) != SENFS_S_IFDIR) return SENFS_ERR_NOTDIR;
    if (len == 1 && name[0] == '.') {
        *ino = dir;
        return 0;
    }
    if (len == 2 && name[0] == '.' && name[1] == '.') {
        /* A removed directory that is still open has no parent; that is not damage. */
        return d.nlink ? senfs_dir_parent(fs, dir, ino) : SENFS_ERR_NOENT;
    }
    if (!senfs_name_ok(name, len)) return len > SENFS_NAME_MAX ? SENFS_ERR_INVAL : SENFS_ERR_NOENT;
    return senfs_dent_find(fs, dir, name, len, ino, &type);
}

int senfs_readdir(struct senfs *fs, uint64_t dir, struct senfs_dir_cursor *cur, struct senfs_dirent *out)
{
    struct senfs_attr d;
    int r = senfs_getattr(fs, dir, &d);

    if (r) return r;
    if (senfs_type(d.mode) != SENFS_S_IFDIR) return SENFS_ERR_NOTDIR;
    while (!cur->eof) {
        struct senfs_key key = { dir, SENFS_ITEM_DIRENT, cur->hash }, found;
        uint32_t total, pos = 0, best = 0, best_tag = 256, after;

        r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_GE, &found, fs->item_a, SENFS_MAX_VALUE, &total);
        if (r && r != SENFS_ERR_NOENT) return r;
        if (r || found.obj != dir || found.type != SENFS_ITEM_DIRENT) break;
        after = found.off == cur->hash ? cur->tag : 0;
        while (pos + SENFS_DENT_HDR <= total) {
            uint32_t tag = fs->item_a[pos + 9], nl = fs->item_a[pos + 10];

            if (!nl || pos + SENFS_DENT_HDR + nl > total) return SENFS_ERR_CORRUPT;
            if (tag > after && tag < best_tag) {
                best = pos;
                best_tag = tag;
            }
            pos += SENFS_DENT_HDR + nl;
        }
        if (pos != total) return SENFS_ERR_CORRUPT;      /* a torn entry at the end */
        if (best_tag < 256) {
            out->ino = senfs_get64(fs->item_a + best);
            out->type = (uint32_t)fs->item_a[best + 8] << 12;
            out->name_len = fs->item_a[best + 10];
            memcpy(out->name, fs->item_a + best + SENFS_DENT_HDR, out->name_len);
            out->name[out->name_len] = 0;
            cur->hash = found.off;
            cur->tag = best_tag;
            return 0;
        }
        if (found.off == UINT64_MAX) break;
        cur->hash = found.off + 1;
        cur->tag = 0;
    }
    cur->eof = true;
    return SENFS_ERR_NOENT;
}

int senfs_readlink(struct senfs *fs, uint64_t ino, char *buf, size_t cap, size_t *len)
{
    struct senfs_key key = { ino, SENFS_ITEM_SYMLINK, 0 };
    struct senfs_attr a;
    uint32_t total;
    int r = senfs_getattr(fs, ino, &a);

    if (r) return r;
    if (senfs_type(a.mode) != SENFS_S_IFLNK) return SENFS_ERR_INVAL;
    r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_EQ, NULL, buf, (uint32_t)(cap < UINT32_MAX ? cap : UINT32_MAX), &total);
    if (r) return r == SENFS_ERR_NOENT ? SENFS_ERR_CORRUPT : r;
    *len = total;
    return 0;
}

/* ---- changes ---- */

int senfs_create(struct senfs *fs, uint64_t dir, const char *name, size_t len, const struct senfs_attr *init,
                 const char *target, size_t target_len, uint64_t *ino)
{
    uint32_t type = senfs_type(init->mode);
    struct senfs_attr d, a;
    int64_t now;
    int r;

    if (!senfs_name_ok(name, len)) return SENFS_ERR_INVAL;
    if (type != SENFS_S_IFREG && type != SENFS_S_IFDIR && type != SENFS_S_IFLNK && type != SENFS_S_IFCHR &&
        type != SENFS_S_IFBLK && type != SENFS_S_IFIFO && type != SENFS_S_IFSOCK) {
        return SENFS_ERR_INVAL;
    }
    if (type == SENFS_S_IFLNK && (!target || !target_len || target_len > SENFS_SYMLINK_MAX)) {
        return SENFS_ERR_INVAL;
    }
    r = senfs_dir_get(fs, dir, &d);
    if (!r) r = senfs_dent_room(fs, dir, name, len);
    if (!r && type == SENFS_S_IFDIR && d.nlink == UINT32_MAX) r = SENFS_ERR_MLINK;
    if (!r) r = senfs_fs_reserve(fs, 3, 6, 0, 0, false);
    if (r) return r;

    now = senfs_now(fs);
    memset(&a, 0, sizeof(a));
    a.ino = fs->w.next_ino++;
    a.mode = init->mode & (SENFS_S_IFMT | 07777u);
    a.uid = init->uid;
    a.gid = init->gid;
    a.rdev = type == SENFS_S_IFCHR || type == SENFS_S_IFBLK ? init->rdev : 0;
    a.nlink = type == SENFS_S_IFDIR ? 2 : 1;
    a.size = type == SENFS_S_IFLNK ? target_len : 0;
    a.generation = fs->c.generation + 1;
    a.atime = a.mtime = a.ctime = a.btime = now;
    fs->tx_changed = true;
    r = senfs_inode_put(fs, &a);
    if (!r && type == SENFS_S_IFLNK) {
        struct senfs_key key = { a.ino, SENFS_ITEM_SYMLINK, 0 };

        r = senfs_bt_insert(fs, senfs_ft(fs), &key, target, (uint32_t)target_len);
    }
    if (!r) r = senfs_dent_add(fs, dir, name, len, a.ino, type);
    if (!r) r = senfs_bref_change(fs, a.ino, dir, name, len, true);
    d.size++;
    if (type == SENFS_S_IFDIR) d.nlink++;
    d.mtime = d.ctime = now;
    if (!r) r = senfs_inode_put(fs, &d);
    if (!r && ino) *ino = a.ino;
    return senfs_tx_fail(fs, r);
}

int senfs_link(struct senfs *fs, uint64_t ino, uint64_t dir, const char *name, size_t len)
{
    struct senfs_attr d, a;
    int r;

    if (!senfs_name_ok(name, len)) return SENFS_ERR_INVAL;
    r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    if (senfs_type(a.mode) == SENFS_S_IFDIR) return SENFS_ERR_PERM;
    if (a.nlink == 0) return SENFS_ERR_NOENT;
    if (a.nlink == UINT32_MAX) return SENFS_ERR_MLINK;
    r = senfs_dir_get(fs, dir, &d);
    if (!r) r = senfs_dent_room(fs, dir, name, len);
    if (!r) r = senfs_bref_room(fs, ino, dir, len);
    if (!r) r = senfs_fs_reserve(fs, 3, 5, 0, 0, false);
    if (r) return r;
    r = senfs_dent_add(fs, dir, name, len, ino, senfs_type(a.mode));
    if (!r) r = senfs_bref_change(fs, ino, dir, name, len, true);
    a.nlink++;
    a.ctime = d.mtime = d.ctime = senfs_now(fs);
    d.size++;
    if (!r) r = senfs_inode_put(fs, &a);
    if (!r) r = senfs_inode_put(fs, &d);
    return senfs_tx_fail(fs, r);
}

/* Take the name (dir, name) away from inode `a` and write both inodes. The caller reserved. */
static int drop_name(struct senfs *fs, struct senfs_attr *d, const char *name, size_t len, struct senfs_attr *a)
{
    bool is_dir = senfs_type(a->mode) == SENFS_S_IFDIR;
    int r = senfs_dent_change(fs, d->ino, name, len, false, 0, 0);

    if (!r) r = senfs_bref_change(fs, a->ino, d->ino, name, len, false);
    a->nlink = is_dir ? 0 : a->nlink - 1;
    a->ctime = d->mtime = d->ctime = senfs_now(fs);
    d->size--;
    if (is_dir) d->nlink--;
    if (!r && a->nlink == 0) r = senfs_orphan_add(fs, a->ino, SENFS_ORPHAN_DELETE);
    if (!r) r = senfs_inode_put(fs, a);
    if (!r) r = senfs_inode_put(fs, d);
    return r;
}

static int remove_name(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint32_t flags, bool want_dir)
{
    struct senfs_attr d, a;
    uint64_t ino;
    uint32_t type;
    int r;

    if (!senfs_name_ok(name, len)) return SENFS_ERR_INVAL;
    r = senfs_getattr(fs, dir, &d);
    if (!r && senfs_type(d.mode) != SENFS_S_IFDIR) r = SENFS_ERR_NOTDIR;
    if (!r) r = senfs_dent_find(fs, dir, name, len, &ino, &type);
    if (!r) r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    if (want_dir) {
        if (type != SENFS_S_IFDIR) return SENFS_ERR_NOTDIR;
        if (a.size) return SENFS_ERR_NOTEMPTY;
    } else if (type == SENFS_S_IFDIR) {
        return SENFS_ERR_ISDIR;
    }
    r = senfs_fs_reserve(fs, 4, 6, 0, 0, true);
    if (r) return r;
    r = senfs_tx_fail(fs, drop_name(fs, &d, name, len, &a));
    /* The name is gone, which is what was asked. If freeing the inode fails now, its orphan item sees
     * to it later (senfs_reap, senfs_recover). */
    if (!r && a.nlink == 0 && !(flags & SENFS_KEEP_OPEN)) senfs_reap(fs, ino);
    return r;
}

int senfs_unlink(struct senfs *fs, uint64_t dir, const char *name, size_t len, uint32_t flags)
{
    return remove_name(fs, dir, name, len, flags, false);
}

int senfs_rmdir(struct senfs *fs, uint64_t dir, const char *name, size_t len)
{
    return remove_name(fs, dir, name, len, 0, true);
}

/* Is directory `inner` the directory `outer` or somewhere below it? */
static int is_below(struct senfs *fs, uint64_t inner, uint64_t outer, bool *below)
{
    uint64_t p = inner;
    int r = 0;

    *below = false;
    for (unsigned depth = 0; !r && p != SENFS_ROOT_INO; depth++) {
        if (p == outer) {
            *below = true;
            return 0;
        }
        if (depth > SENFS_MAX_DEPTH) return SENFS_ERR_CORRUPT;
        r = senfs_dir_parent(fs, p, &p);
    }
    return r;
}

int senfs_rename(struct senfs *fs, uint64_t old_dir, const char *old_name, size_t old_len, uint64_t new_dir,
                 const char *new_name, size_t new_len, uint32_t flags)
{
    struct senfs_attr od, nd, src, dst;
    uint64_t src_ino, dst_ino = 0;
    uint32_t type, dst_type;
    bool same_dir = old_dir == new_dir, have_dst, src_dir, below;
    int64_t now;
    int r;

    if (!senfs_name_ok(old_name, old_len) || !senfs_name_ok(new_name, new_len)) return SENFS_ERR_INVAL;
    r = senfs_getattr(fs, old_dir, &od);
    if (!r && senfs_type(od.mode) != SENFS_S_IFDIR) r = SENFS_ERR_NOTDIR;
    if (!r) r = senfs_dir_get(fs, new_dir, &nd);
    if (!r) r = senfs_dent_find(fs, old_dir, old_name, old_len, &src_ino, &type);
    if (!r) r = senfs_getattr(fs, src_ino, &src);
    if (r) return r;
    src_dir = type == SENFS_S_IFDIR;
    r = senfs_dent_find(fs, new_dir, new_name, new_len, &dst_ino, &dst_type);
    if (r && r != SENFS_ERR_NOENT) return r;
    have_dst = r == 0;
    if (have_dst) {
        if (dst_ino == src_ino) return 0;                /* two names of one inode: nothing to do */
        r = senfs_getattr(fs, dst_ino, &dst);
        if (r) return r;
        if (src_dir && dst_type != SENFS_S_IFDIR) return SENFS_ERR_NOTDIR;
        if (!src_dir && dst_type == SENFS_S_IFDIR) return SENFS_ERR_ISDIR;
        if (src_dir && dst.size) return SENFS_ERR_NOTEMPTY;
    } else {
        r = senfs_dent_room(fs, new_dir, new_name, new_len);
        if (r) return r;
    }
    if (src_dir && !same_dir) {
        r = is_below(fs, new_dir, src_ino, &below);
        if (r) return r;
        if (below) return SENFS_ERR_INVAL;               /* a directory cannot move into itself */
        if (!have_dst && nd.nlink == UINT32_MAX) return SENFS_ERR_MLINK;
    }
    if (!same_dir) r = senfs_bref_room(fs, src_ino, new_dir, new_len);
    if (!r) r = senfs_fs_reserve(fs, 7, 14, 0, 0, have_dst);
    if (r) return r;

    now = senfs_now(fs);
    if (have_dst) {
        r = senfs_dent_change(fs, new_dir, new_name, new_len, true, src_ino, type);
        if (!r) r = senfs_bref_change(fs, dst_ino, new_dir, new_name, new_len, false);
        dst.nlink = src_dir ? 0 : dst.nlink - 1;
        dst.ctime = now;
        if (!r && dst.nlink == 0) r = senfs_orphan_add(fs, dst_ino, SENFS_ORPHAN_DELETE);
        if (!r) r = senfs_inode_put(fs, &dst);
    } else {
        r = senfs_dent_add(fs, new_dir, new_name, new_len, src_ino, type);
    }
    if (!r) r = senfs_dent_change(fs, old_dir, old_name, old_len, false, 0, 0);
    if (!r) r = senfs_bref_change(fs, src_ino, old_dir, old_name, old_len, false);
    if (!r) r = senfs_bref_change(fs, src_ino, new_dir, new_name, new_len, true);
    src.ctime = now;
    if (!r) r = senfs_inode_put(fs, &src);

    /* Directory counters: one entry leaves the old directory; the new one gains an entry unless a
     * target was replaced; subdirectory counts follow a moved or replaced directory. */
    if (same_dir) {
        if (have_dst) {
            od.size--;
            if (src_dir) od.nlink--;
        }
    } else {
        od.size--;
        if (!have_dst) nd.size++;
        if (src_dir) {
            od.nlink--;
            if (!have_dst) nd.nlink++;
        }
        nd.mtime = nd.ctime = now;
        if (!r) r = senfs_inode_put(fs, &nd);
    }
    od.mtime = od.ctime = now;
    if (!r) r = senfs_inode_put(fs, &od);
    r = senfs_tx_fail(fs, r);
    if (!r && have_dst && dst.nlink == 0 && !(flags & SENFS_KEEP_OPEN)) senfs_reap(fs, dst_ino);
    return r;
}
