/* SenFS checker, file tree part (docs/senfs-format.md section 9, second paragraph).
 *
 * check.c walks the file tree and hands every item over in key order. All items of an inode are adjacent
 * with the inode item first, so the rules about one inode are checked in one pass with a small state;
 * rules that connect two inodes (entry and back reference, entry and target, a directory and its parents)
 * are checked by looking the other side up. Reference counting of extents stays in check.c. */
#include "senfs_internal.h"

struct senfs_fsck {
    struct senfs *fs;
    void (*bad)(void *ctx, const char *what, uint64_t a, uint64_t b);
    void *ctx;
    bool have;                               /* an inode is open; its items are being counted */
    bool skip;                               /* items of an object without an inode item: reported once */
    struct senfs_attr a;
    uint64_t skip_obj;
    uint64_t entries, subdirs, names, blocks, extent_end;
    bool symlink_seen, orphan;
    uint8_t orphan_kind;
    uint64_t max_ino, next_ino;
    bool info_seen;
};

static bool type_known(uint32_t type)
{
    return type == SENFS_S_IFREG || type == SENFS_S_IFDIR || type == SENFS_S_IFLNK || type == SENFS_S_IFCHR ||
           type == SENFS_S_IFBLK || type == SENFS_S_IFIFO || type == SENFS_S_IFSOCK;
}

static void finish_inode(struct senfs_fsck *k)
{
    struct senfs_attr *a = &k->a;
    uint32_t type = senfs_type(a->mode);
    bool deleting = k->orphan && k->orphan_kind == SENFS_ORPHAN_DELETE;

    if (!k->have) return;
    k->have = false;
    if (type == SENFS_S_IFDIR) {
        if (a->size != k->entries) {
            k->bad(k->ctx, "directory size is not its entry count (inode, found)",
                   a->ino, k->entries);
        }
        if (a->nlink != (deleting ? 0 : 2 + k->subdirs)) {
            k->bad(k->ctx, "directory link count is wrong (inode, subdirectories)", a->ino, k->subdirs);
        }
        if (k->names != (a->ino == SENFS_ROOT_INO || deleting ? 0u : 1u)) {
            k->bad(k->ctx, "directory does not have exactly one parent (inode, found)", a->ino, k->names);
        }
    } else if (a->nlink != k->names) {
        k->bad(k->ctx, "link count differs from the names found (inode, found)", a->ino, k->names);
    }
    if (a->blocks != k->blocks) k->bad(k->ctx, "block count of the inode is wrong (inode, found)", a->ino, k->blocks);
    if ((type == SENFS_S_IFLNK) != k->symlink_seen) {
        k->bad(k->ctx, "symlink target missing or misplaced (inode)",
               a->ino, 0);
    }
    if ((a->nlink == 0) != deleting) {
        k->bad(k->ctx, "unlinked inode and orphan item do not match (inode)",
               a->ino, a->nlink);
    }
}

static void start_inode(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    struct senfs *fs = k->fs;
    int r;

    k->skip = false;
    if (key->type != SENFS_ITEM_INODE || key->off != 0 || len != SENFS_INODE_SIZE) {
        k->bad(k->ctx, "item without an inode item (object, type)", key->obj, key->type);
        k->skip = true;
        k->skip_obj = key->obj;
        return;
    }
    senfs_inode_decode(val, key->obj, &k->a);
    k->have = true;
    k->entries = k->subdirs = k->names = k->blocks = k->extent_end = 0;
    k->symlink_seen = false;
    if (key->obj != SENFS_ROOT_INO && key->obj < SENFS_FIRST_INO) {
        k->bad(k->ctx, "reserved inode number in use",
               key->obj, 0);
    }
    if (key->obj > k->max_ino) k->max_ino = key->obj;
    if (!type_known(senfs_type(k->a.mode)) || (k->a.mode & ~(SENFS_S_IFMT | 07777u))) {
        k->bad(k->ctx, "inode has an invalid mode (inode, mode)", key->obj, k->a.mode);
    }
    if (key->obj == SENFS_ROOT_INO && senfs_type(k->a.mode) != SENFS_S_IFDIR) {
        k->bad(k->ctx, "root is not a directory",
               2, 0);
    }
    r = senfs_orphan_get(fs, key->obj, &k->orphan_kind);
    k->orphan = r == 0;
    if (r && r != SENFS_ERR_NOENT) k->bad(k->ctx, "cannot read the orphan item of an inode (inode)", key->obj, 0);
}

static void check_dirent(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    struct senfs *fs = k->fs;
    struct senfs_attr t;
    bool tags[256] = { false };
    unsigned pos = 0;

    if (senfs_type(k->a.mode) != SENFS_S_IFDIR || !len) {
        k->bad(k->ctx, "directory entries outside a directory, or empty (inode)", key->obj, 0);
        return;
    }
    while (pos < len) {
        unsigned nl = pos + SENFS_DENT_HDR <= len ? val[pos + 10] : 0, tag = nl ? val[pos + 9] : 0;
        const char *name = (const char *)val + pos + SENFS_DENT_HDR;
        uint64_t ino;
        uint32_t type;

        if (!nl || pos + SENFS_DENT_HDR + nl > len || !tag || tags[tag]) {
            k->bad(k->ctx, "malformed directory entry item (directory, hash)", key->obj, key->off);
            return;
        }
        tags[tag] = true;
        ino = senfs_get64(val + pos);
        type = (uint32_t)val[pos + 8] << 12;
        if (senfs_name_hash(fs, name, nl) != key->off || !senfs_name_ok(name, nl)) {
            k->bad(k->ctx, "directory entry with a bad name or under the wrong hash (directory, hash)",
                   key->obj, key->off);
        }
        if (senfs_getattr(fs, ino, &t) || senfs_type(t.mode) != type) {
            k->bad(k->ctx, "directory entry points at a missing inode or states the wrong type (directory, inode)",
                   key->obj, ino);
        } else if (senfs_bref_has(fs, ino, key->obj, name, nl)) {
            k->bad(k->ctx, "directory entry without a back reference (directory, inode)", key->obj, ino);
        }
        k->entries++;
        if (type == SENFS_S_IFDIR) k->subdirs++;
        pos += SENFS_DENT_HDR + nl;
    }
}

static void check_backref(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    struct senfs *fs = k->fs;
    uint64_t ino, p = key->off;
    uint32_t type;
    unsigned pos = 0, depth = 0;

    if (!len) k->bad(k->ctx, "empty back reference item (inode)", key->obj, 0);
    while (pos < len) {
        unsigned nl = val[pos];

        if (!nl || pos + 1 + nl > len) {
            k->bad(k->ctx, "malformed back reference item (inode, parent)", key->obj, key->off);
            return;
        }
        if (senfs_dent_find(fs, key->off, (const char *)val + pos + 1, nl, &ino, &type) || ino != key->obj) {
            k->bad(k->ctx, "back reference without a directory entry (inode, parent)", key->obj, key->off);
        }
        k->names++;
        pos += 1 + nl;
    }
    if (senfs_type(k->a.mode) != SENFS_S_IFDIR) return;
    /* A directory must hang below the root: follow the parents up. */
    while (p != SENFS_ROOT_INO) {
        if (p == key->obj || ++depth > SENFS_MAX_DEPTH || senfs_dir_parent(fs, p, &p)) {
            k->bad(k->ctx, "directory is not reachable from the root (inode)", key->obj, 0);
            return;
        }
    }
}

static void check_xattr(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    unsigned pos = 0;

    while (pos + 3 <= len) {
        unsigned nl = val[pos], vl = senfs_get16(val + pos + 1);

        if (!nl || pos + 3 + nl + vl > len) break;
        if (senfs_name_hash(k->fs, (const char *)val + pos + 3, nl) != key->off) break;
        pos += 3 + nl + vl;
    }
    if (pos != len || !len) k->bad(k->ctx, "malformed extended attribute item (inode, hash)", key->obj, key->off);
}

static void check_extent(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    uint64_t n = len == SENFS_EXTENT_SIZE ? senfs_get64(val + 8) : 0;
    uint64_t limit = (k->a.size + SENFS_BLOCK_SIZE - 1) / SENFS_BLOCK_SIZE;

    if (senfs_type(k->a.mode) != SENFS_S_IFREG || !n || n > UINT64_MAX - key->off || senfs_get32(val + 16)) {
        k->bad(k->ctx, "malformed extent item or extent outside a regular file (inode, block)", key->obj, key->off);
        return;
    }
    if (key->off < k->extent_end) k->bad(k->ctx, "extents of a file overlap (inode, block)", key->obj, key->off);
    if (key->off >= limit && !k->orphan) {
        k->bad(k->ctx, "extent beyond the end of the file (inode, block)",
               key->obj, key->off);
    }
    k->extent_end = key->off + n;
    k->blocks += n;
}

static void check_global(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    struct senfs_attr a;

    if (key->type == SENFS_ITEM_INFO && key->off == 0 && len == SENFS_INFO_SIZE && !k->info_seen) {
        k->info_seen = true;
        k->next_ino = senfs_get64(val);
        return;
    }
    if (key->type != SENFS_ITEM_ORPHAN || len != 1 || (val[0] != SENFS_ORPHAN_DELETE && val[0] != SENFS_ORPHAN_TRUNC)) {
        k->bad(k->ctx, "unexpected item of object 0 in the file tree (type, offset)", key->type, key->off);
        return;
    }
    if (senfs_getattr(k->fs, key->off, &a) || (val[0] == SENFS_ORPHAN_DELETE ? a.nlink != 0
                                                                             : senfs_type(a.mode) != SENFS_S_IFREG)) {
        k->bad(k->ctx, "orphan item for a missing inode or one in the wrong state (inode, kind)", key->off, val[0]);
    }
}

int senfs_fsck_begin(struct senfs *fs, struct senfs_fsck **out,
                     void (*bad)(void *ctx, const char *what, uint64_t a, uint64_t b), void *ctx)
{
    struct senfs_fsck *k = senfs_malloc(fs, sizeof(*k));

    if (!k) return SENFS_ERR_NOMEM;
    memset(k, 0, sizeof(*k));
    k->fs = fs;
    k->bad = bad;
    k->ctx = ctx;
    *out = k;
    return 0;
}

void senfs_fsck_item(struct senfs_fsck *k, const struct senfs_key *key, const uint8_t *val, unsigned len)
{
    if (key->obj == 0) {
        check_global(k, key, val, len);
        return;
    }
    if (k->skip && key->obj == k->skip_obj) return;
    if (!k->have || key->obj != k->a.ino) {
        finish_inode(k);
        start_inode(k, key, val, len);
        return;
    }
    switch (key->type) {
    case SENFS_ITEM_DIRENT: check_dirent(k, key, val, len); break;
    case SENFS_ITEM_BACKREF: check_backref(k, key, val, len); break;
    case SENFS_ITEM_XATTR: check_xattr(k, key, val, len); break;
    case SENFS_ITEM_EXTENT: check_extent(k, key, val, len); break;
    case SENFS_ITEM_SYMLINK:
        if (senfs_type(k->a.mode) != SENFS_S_IFLNK || key->off != 0 || len != k->a.size || !len || k->symlink_seen) {
            k->bad(k->ctx, "symlink target item is wrong (inode, length)", key->obj, len);
        }
        k->symlink_seen = true;
        break;
    default:
        k->bad(k->ctx, "unknown item type in the file tree (inode, type)", key->obj, key->type);
    }
}

void senfs_fsck_end(struct senfs_fsck *k)
{
    struct senfs *fs = k->fs;
    struct senfs_attr root;

    finish_inode(k);
    if (!k->info_seen) k->bad(k->ctx, "the file tree has no info item", 0, 0);
    else if (k->next_ino <= k->max_ino || k->next_ino < SENFS_FIRST_INO || k->next_ino != fs->c.next_ino) {
        k->bad(k->ctx, "next inode number is wrong (stored, highest inode)", k->next_ino, k->max_ino);
    }
    if (senfs_getattr(fs, SENFS_ROOT_INO, &root)) k->bad(k->ctx, "there is no root directory", 0, 0);
    senfs_mfree(fs, k);
}
