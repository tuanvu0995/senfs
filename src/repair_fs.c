/* SenFS repair, second part: the file tree. Runs inside an open transaction on a normally mounted volume,
 * after the free-space and shared trees were rebuilt, and uses the same item functions as ordinary
 * operations, so every change goes through copy-on-write and a commit.
 *
 * It makes three passes by key, never holding a node: orphan items; directory entries (an entry needs its
 * inode, and the inode a back reference for it); then every inode (back references need their entry, an
 * inode needs a parent, a directory a path to the root, and the counters must match what was found).
 * Anything it changes is logged. It does not try to mend what the walk in repair.c could not read. */
#include "senfs_internal.h"

struct fix {
    struct senfs *fs;
    struct senfs_repair_ctx *rc;
    uint8_t *item;                           /* a private copy of the item being examined */
    uint64_t lost_found;                     /* inode of /lost+found once it is needed */
    uint64_t max_ino;
};

static void fixed(struct fix *f, const char *what, uint64_t a, uint64_t b, const char *name)
{
    f->rc->res->fixes++;
    senfs_repair_log(f->rc, what, a, b, name);
}

/* Reserve for one small change; repairs may use the delete reserve. */
static int room(struct fix *f)
{
    return senfs_fs_reserve(f->fs, 4, 10, 0, 0, true);
}

/* The item at or after *cur; advances *cur behind it. SENFS_ERR_NOENT at the end of the tree. */
static int next_item(struct fix *f, struct senfs_key *cur, struct senfs_key *found, uint32_t *len)
{
    int r = senfs_bt_lookup(f->fs, senfs_ft(f->fs), cur, SENFS_GE, found, f->item, SENFS_MAX_VALUE, len);

    if (r) return r;
    *cur = *found;
    if (++cur->off == 0 && ++cur->type == 0) cur->obj++;
    return 0;
}

static int drop_item(struct fix *f, const struct senfs_key *key, const char *what)
{
    int r = room(f);

    if (!r) r = senfs_bt_delete(f->fs, senfs_ft(f->fs), key);
    if (!r) fixed(f, what, key->obj, key->off, NULL);
    return r;
}

/* ---- pass 0: orphan items ---- */

static int fix_orphans(struct fix *f)
{
    struct senfs_key cur = { 0, SENFS_ITEM_ORPHAN, 0 }, found;
    struct senfs_attr a;
    uint32_t len;
    int r;

    while ((r = next_item(f, &cur, &found, &len)) == 0) {
        bool valid;

        if (found.obj != 0 || found.type != SENFS_ITEM_ORPHAN) break;
        r = senfs_getattr(f->fs, found.off, &a);
        if (r && r != SENFS_ERR_NOENT) return r;
        valid = !r && len == 1 && (f->item[0] == SENFS_ORPHAN_DELETE || f->item[0] == SENFS_ORPHAN_TRUNC);
        if (valid && f->item[0] == SENFS_ORPHAN_DELETE) valid = a.nlink == 0;
        if (valid && f->item[0] == SENFS_ORPHAN_TRUNC) valid = senfs_type(a.mode) == SENFS_S_IFREG;
        if (!valid) {
            r = drop_item(f, &found, "removed an orphan item that matches no inode (object, inode)");
            if (r) return r;
        }
    }
    return r == SENFS_ERR_NOENT ? 0 : r;
}

/* ---- pass 1: directory entries ---- */

static int fix_entries(struct fix *f)
{
    struct senfs *fs = f->fs;
    struct senfs_key cur = { 1, 0, 0 }, found;
    struct senfs_attr d, t;
    char name[SENFS_NAME_MAX + 1];
    uint32_t len;
    int r;

    while ((r = next_item(f, &cur, &found, &len)) == 0) {
        if (found.type == SENFS_ITEM_INODE) continue;
        r = senfs_getattr(fs, found.obj, &d);
        if (r == SENFS_ERR_NOENT) {
            /* An item that belongs to no inode. An extent among them still holds blocks: those stay
             * allocated and are left to the checker to report rather than guessed at. */
            if (found.type == SENFS_ITEM_EXTENT) continue;
            r = drop_item(f, &found, "removed an item that belongs to no inode (object, offset)");
        }
        if (r) return r;
        if (found.type != SENFS_ITEM_DIRENT) continue;
        for (uint32_t pos = 0; pos + SENFS_DENT_HDR <= len;) {
            uint32_t nl = f->item[pos + 10], type = (uint32_t)f->item[pos + 8] << 12;
            uint64_t ino = senfs_get64(f->item + pos);

            if (!nl || pos + SENFS_DENT_HDR + nl > len) break;           /* malformed: the checker reports it */
            memcpy(name, f->item + pos + SENFS_DENT_HDR, nl);
            name[nl] = 0;
            pos += SENFS_DENT_HDR + nl;
            r = senfs_getattr(fs, ino, &t);
            if (r && r != SENFS_ERR_NOENT) return r;
            if (r || senfs_type(t.mode) != type) {
                /* The inode is gone (or is something else): the entry cannot be kept. */
                r = room(f);
                if (!r) r = senfs_dent_change(fs, found.obj, name, nl, false, 0, 0);
                if (r) return r;
                fixed(f, "removed a directory entry whose inode is missing (directory, inode)", found.obj, ino,
                      name);
                continue;
            }
            r = senfs_bref_has(fs, ino, found.obj, name, nl);
            if (r == SENFS_ERR_NOENT) {
                r = room(f);
                if (!r) r = senfs_bref_change(fs, ino, found.obj, name, nl, true);
                if (r) return r;
                fixed(f, "added a missing back reference (inode, directory)", ino, found.obj, name);
            } else if (r) {
                return r;
            }
        }
    }
    return r == SENFS_ERR_NOENT ? 0 : r;
}

/* ---- pass 2: inodes ---- */

static int lost_found(struct fix *f, uint64_t *ino)
{
    struct senfs_attr init = { .mode = SENFS_S_IFDIR | 0700 };
    int r;

    if (f->lost_found) {
        *ino = f->lost_found;
        return 0;
    }
    r = senfs_lookup(f->fs, SENFS_ROOT_INO, "lost+found", 10, ino);
    if (r == SENFS_ERR_NOENT) {
        r = senfs_create(f->fs, SENFS_ROOT_INO, "lost+found", 10, &init, NULL, 0, ino);
        if (!r) fixed(f, "created /lost+found (inode)", *ino, 0, NULL);
    }
    if (!r) f->lost_found = *ino;
    return r;
}

/* Give inode `a` a name in /lost+found: `hint` if it is free there, else one made from the number. */
static int adopt(struct fix *f, struct senfs_attr *a, const char *hint)
{
    struct senfs *fs = f->fs;
    struct senfs_attr lf;
    char name[SENFS_NAME_MAX + 1];
    uint64_t dir, n = a->ino;
    size_t len = 0;
    int r = lost_found(f, &dir);

    if (r) return r;
    if (hint && senfs_name_ok(hint, senfs_strlen(hint)) && senfs_dent_room(fs, dir, hint, senfs_strlen(hint)) == 0) {
        len = senfs_strlen(hint);
        memcpy(name, hint, len + 1);
    } else {
        char digits[24];
        int nd = 0;

        do { digits[nd++] = (char)('0' + n % 10); } while (n /= 10);
        memcpy(name, "inode-", 6);
        for (len = 6; nd; len++) name[len] = digits[--nd];
        name[len] = 0;
    }
    r = room(f);
    if (!r) r = senfs_dent_room(fs, dir, name, len);
    if (!r) r = senfs_dent_add(fs, dir, name, len, a->ino, senfs_type(a->mode));
    if (!r) r = senfs_bref_change(fs, a->ino, dir, name, len, true);
    if (!r) r = senfs_getattr(fs, dir, &lf);
    if (r) return r;
    lf.size++;
    if (senfs_type(a->mode) == SENFS_S_IFDIR) lf.nlink++;
    lf.mtime = lf.ctime = senfs_now(fs);
    r = senfs_inode_put(fs, &lf);
    if (!r) fixed(f, "moved an inode without a parent into /lost+found (inode)", a->ino, 0, name);
    return r;
}

/* Does the chain of parents of directory `ino` end at the root? */
static int reaches_root(struct senfs *fs, uint64_t ino, bool *ok)
{
    uint64_t p = ino;

    *ok = true;
    for (unsigned depth = 0; p != SENFS_ROOT_INO; depth++) {
        int r = senfs_dir_parent(fs, p, &p);

        if (r == SENFS_ERR_CORRUPT || depth > SENFS_MAX_DEPTH || p == ino) {
            *ok = false;
            return 0;
        }
        if (r) return r;
    }
    return 0;
}

static int fix_inode(struct fix *f, uint64_t ino)
{
    struct senfs *fs = f->fs;
    struct senfs_key cur = { ino, SENFS_ITEM_INODE + 1, 0 }, found;
    struct senfs_attr a;
    uint64_t entries = 0, subdirs = 0, names = 0, blocks = 0, parent = 0, got;
    char name[SENFS_NAME_MAX + 1], stale[SENFS_NAME_MAX + 1], kept[SENFS_NAME_MAX + 1];
    bool is_dir, have_stale = false, ok;
    uint32_t len, type;
    uint8_t kind;
    int r = senfs_getattr(fs, ino, &a);

    if (r) return r;
    is_dir = senfs_type(a.mode) == SENFS_S_IFDIR;
    kept[0] = 0;
    while ((r = next_item(f, &cur, &found, &len)) == 0 && found.obj == ino) {
        if (found.type == SENFS_ITEM_DIRENT) {
            for (uint32_t pos = 0; pos + SENFS_DENT_HDR <= len && f->item[pos + 10];) {
                entries++;
                if (f->item[pos + 8] == (SENFS_S_IFDIR >> 12)) subdirs++;
                pos += SENFS_DENT_HDR + f->item[pos + 10];
            }
        } else if (found.type == SENFS_ITEM_EXTENT && len >= 16) {
            blocks += senfs_get64(f->item + 8);
        } else if (found.type == SENFS_ITEM_BACKREF) {
            uint32_t total = len;

            for (uint32_t pos = 0; pos < total && f->item[pos] && pos + 1 + f->item[pos] <= total;) {
                uint32_t nl = f->item[pos];

                memcpy(name, f->item + pos + 1, nl);
                name[nl] = 0;
                pos += 1 + nl;
                r = senfs_dent_find(fs, found.off, name, nl, &got, &type);
                if (r && r != SENFS_ERR_NOENT) return r;
                if (!r && got == ino) {
                    names++;
                    parent = found.off;
                    memcpy(kept, name, nl + 1);
                    continue;
                }
                /* No entry says this: the back reference goes, its name is kept for /lost+found. */
                if (!have_stale) memcpy(stale, name, nl + 1);
                have_stale = true;
                r = room(f);
                if (!r) r = senfs_bref_change(fs, ino, found.off, name, nl, false);
                if (r) return r;
                fixed(f, "removed a back reference without a directory entry (inode, directory)", ino, found.off,
                      name);
            }
        }
    }
    if (r && r != SENFS_ERR_NOENT) return r;

    r = senfs_orphan_get(fs, ino, &kind);
    if (r && r != SENFS_ERR_NOENT) return r;
    if (!r && kind == SENFS_ORPHAN_DELETE) {
        struct senfs_key orphan = { 0, SENFS_ITEM_ORPHAN, ino };

        if (!names) return 0;                                /* being deleted: recovery finishes it */
        r = drop_item(f, &orphan, "removed the orphan item of an inode that has a name (object, inode)");
        if (r) return r;
    }
    if (is_dir && names == 1 && ino != SENFS_ROOT_INO) {
        r = reaches_root(fs, ino, &ok);
        if (r) return r;
        if (!ok) {
            /* Part of a loop or of a branch that hangs nowhere: cut it loose here. */
            struct senfs_attr p;

            r = room(f);
            if (!r) r = senfs_dent_change(fs, parent, kept, senfs_strlen(kept), false, 0, 0);
            if (!r) r = senfs_bref_change(fs, ino, parent, kept, senfs_strlen(kept), false);
            if (!r && !senfs_getattr(fs, parent, &p)) {
                p.size--;
                p.nlink--;
                r = senfs_inode_put(fs, &p);
            }
            if (r) return r;
            fixed(f, "detached a directory that does not lead to the root (inode, parent)", ino, parent, kept);
            memcpy(stale, kept, sizeof(stale));
            have_stale = true;
            names = 0;
        }
    }
    if (names == 0 && ino != SENFS_ROOT_INO) {
        r = adopt(f, &a, have_stale ? stale : NULL);
        if (r) return r;
        names = 1;
    }
    r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    if (a.nlink != (is_dir ? 2 + subdirs : names) || a.blocks != blocks || (is_dir && a.size != entries)) {
        r = room(f);
        if (r) return r;
        a.nlink = (uint32_t)(is_dir ? 2 + subdirs : names);
        a.blocks = blocks;
        if (is_dir) a.size = entries;
        r = senfs_inode_put(fs, &a);
        if (r) return r;
        fixed(f, "corrected the counters of an inode (inode, links)", ino, a.nlink, NULL);
    }
    return 0;
}

static int fix_inodes(struct fix *f)
{
    struct senfs_key cur = { 1, 0, 0 }, found;
    uint64_t skip_obj = 0;
    uint32_t len;
    int r;

    while ((r = next_item(f, &cur, &found, &len)) == 0) {
        if (found.obj == skip_obj) continue;
        if (found.type != SENFS_ITEM_INODE || len != SENFS_INODE_SIZE) continue;     /* pass 1 dealt with these */
        skip_obj = found.obj;
        if (found.obj > f->max_ino) f->max_ino = found.obj;
        r = fix_inode(f, found.obj);
        if (r) return r;
        cur = (struct senfs_key){ found.obj + 1, 0, 0 };
    }
    return r == SENFS_ERR_NOENT ? 0 : r;
}

/* ---- checksums from the data as it is ---- */

static int rebuild_checksums(struct fix *f)
{
    struct senfs *fs = f->fs;
    struct senfs_key cur = { 1, 0, 0 }, found;
    uint32_t crcs[SENFS_STEP_BLOCKS], len, have;
    uint64_t added = 0;
    int r;

    while ((r = next_item(f, &cur, &found, &len)) == 0) {
        uint64_t start, n;

        if (found.type != SENFS_ITEM_EXTENT || len != SENFS_EXTENT_SIZE) continue;
        start = senfs_get64(f->item);
        n = senfs_get64(f->item + 8);
        for (uint64_t i = 0; i < n;) {
            unsigned run = 0;

            /* Blocks that a clone shares already got theirs from the first extent that named them. */
            r = senfs_csum_lookup(fs, &fs->w.trees[SENFS_T_CSUM], start + i, &have);
            if (!r) {
                i++;
                continue;
            }
            if (r != SENFS_ERR_NOENT) return r;
            while (run < SENFS_STEP_BLOCKS && i + run < n) {
                if (run && senfs_csum_lookup(fs, &fs->w.trees[SENFS_T_CSUM], start + i + run, &have) == 0) break;
                r = senfs_dev_read(fs, start + i + run, fs->dbuf);
                if (r) return r;
                crcs[run++] = senfs_crc32c(0, fs->dbuf, SENFS_BLOCK_SIZE);
            }
            r = senfs_tx_reserve(fs, 64, 64, true);
            if (r) return r;
            r = senfs_csum_add(fs, start + i, run, crcs);
            if (r) return senfs_tx_fail(fs, r);
            added += run;
            i += run;
        }
    }
    if (r != SENFS_ERR_NOENT) return r;
    fixed(f, "computed checksums from the data as it is (blocks)", added, 0, NULL);
    return 0;
}

int senfs_repair_files(struct senfs *fs, struct senfs_repair_ctx *rc)
{
    struct fix f = { .fs = fs, .rc = rc };
    int r;

    f.item = senfs_malloc(fs, SENFS_MAX_VALUE);
    if (!f.item) return SENFS_ERR_NOMEM;
    r = fix_orphans(&f);
    if (!r) r = fix_entries(&f);
    if (!r) r = fix_inodes(&f);
    if (!r && f.max_ino >= fs->w.next_ino) {
        fs->w.next_ino = f.max_ino + 1;
        fs->tx_changed = true;
        fixed(&f, "raised the next inode number (to)", fs->w.next_ino, 0, NULL);
    }
    if (!r && rc->opts->rebuild_checksums && senfs_has_csum(fs)) r = rebuild_checksums(&f);
    senfs_mfree(fs, f.item);
    return r;
}
