/* SenFS inodes: the inode item, attributes, orphan items and the reservation helper of the file layer
 * (docs/senfs-format.md sections 6.1 and 6.7).
 *
 * The library stores owner and mode but never checks permissions; that belongs to the layer above. */
#include "senfs_internal.h"

void senfs_inode_encode(uint8_t *p, const struct senfs_attr *a)
{
    memset(p, 0, SENFS_INODE_SIZE);
    senfs_put32(p + IN_MODE, a->mode);
    senfs_put32(p + IN_UID, a->uid);
    senfs_put32(p + IN_GID, a->gid);
    senfs_put32(p + IN_NLINK, a->nlink);
    senfs_put64(p + IN_SIZE, a->size);
    senfs_put64(p + IN_BLOCKS, a->blocks);
    senfs_put64(p + IN_FLAGS, a->flags);
    senfs_put64(p + IN_GENERATION, a->generation);
    senfs_put64(p + IN_RDEV, a->rdev);
    senfs_put64(p + IN_ATIME, (uint64_t)a->atime);
    senfs_put64(p + IN_MTIME, (uint64_t)a->mtime);
    senfs_put64(p + IN_CTIME, (uint64_t)a->ctime);
    senfs_put64(p + IN_BTIME, (uint64_t)a->btime);
}

void senfs_inode_decode(const uint8_t *p, uint64_t ino, struct senfs_attr *a)
{
    a->ino = ino;
    a->mode = senfs_get32(p + IN_MODE);
    a->uid = senfs_get32(p + IN_UID);
    a->gid = senfs_get32(p + IN_GID);
    a->nlink = senfs_get32(p + IN_NLINK);
    a->size = senfs_get64(p + IN_SIZE);
    a->blocks = senfs_get64(p + IN_BLOCKS);
    a->flags = senfs_get64(p + IN_FLAGS);
    a->generation = senfs_get64(p + IN_GENERATION);
    a->rdev = senfs_get64(p + IN_RDEV);
    a->atime = (int64_t)senfs_get64(p + IN_ATIME);
    a->mtime = (int64_t)senfs_get64(p + IN_MTIME);
    a->ctime = (int64_t)senfs_get64(p + IN_CTIME);
    a->btime = (int64_t)senfs_get64(p + IN_BTIME);
}

int senfs_getattr(struct senfs *fs, uint64_t ino, struct senfs_attr *out)
{
    struct senfs_key key = { ino, SENFS_ITEM_INODE, 0 };
    uint8_t item[SENFS_INODE_SIZE];
    uint32_t len;
    int r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_EQ, NULL, item, sizeof(item), &len);

    if (r) return r;
    if (len != SENFS_INODE_SIZE) return SENFS_ERR_CORRUPT;
    senfs_inode_decode(item, ino, out);
    return 0;
}

int senfs_inode_put(struct senfs *fs, const struct senfs_attr *a)
{
    struct senfs_key key = { a->ino, SENFS_ITEM_INODE, 0 };
    uint8_t item[SENFS_INODE_SIZE];

    senfs_inode_encode(item, a);
    return senfs_bt_put(fs, senfs_ft(fs), &key, item, sizeof(item));
}

/* Blocks that `ops` inserts or deletes in tree `t` can allocate when they fall on at most `paths` different
 * leaves: each path is copied once, with a split or a sibling pulled in at every level (the tree may also
 * be one level higher by then); every further operation adds at most a leaf split or a sibling. */
static uint64_t ops_cost(const struct senfs_tree *t, uint64_t paths, uint64_t ops)
{
    if (paths > t->nodes + 1) paths = t->nodes + 1;          /* there are no more leaves than nodes */
    return paths * (2u * t->level + 4u) + ops + 1;
}

uint64_t senfs_fs_need(const struct senfs *fs, unsigned paths, unsigned fs_ops, unsigned pieces, uint64_t data)
{
    uint64_t need = ops_cost(&fs->w.trees[SENFS_T_FS], paths, fs_ops) + data + 1;

    /* A reference change on up to two uniform pieces is at most 3 item changes per piece and 2 at each
     * end of the range for merging: 5 a piece, on neighbouring keys. */
    if (pieces) need += ops_cost(&fs->w.trees[SENFS_T_SHARED], pieces, pieces * 5u);
    /* Checksums: adding those of new data rewrites at most 3 items around one place (7 operations); a
     * change on two pieces releases at most one run of blocks, whose checksums are cut out of at most 3
     * neighbouring items, and what is left is merged with the items around it (9 operations: 5 a piece). */
    if (senfs_has_csum(fs) && (data || pieces)) {
        need += ops_cost(&fs->w.trees[SENFS_T_CSUM], (data ? 2u : 0u) + pieces * 2u, (data ? 7u : 0u) + pieces * 5u);
    }
    return need;
}

int senfs_fs_reserve(struct senfs *fs, unsigned paths, unsigned fs_ops, unsigned pieces, uint64_t data,
                     bool releasing)
{
    uint64_t need = senfs_fs_need(fs, paths, fs_ops, pieces, data);

    return senfs_tx_reserve(fs, need, need, releasing);
}

int senfs_orphan_add(struct senfs *fs, uint64_t ino, uint8_t kind)
{
    struct senfs_key key = { 0, SENFS_ITEM_ORPHAN, ino };

    return senfs_bt_put(fs, senfs_ft(fs), &key, &kind, 1);
}

int senfs_orphan_get(struct senfs *fs, uint64_t ino, uint8_t *kind)
{
    struct senfs_key key = { 0, SENFS_ITEM_ORPHAN, ino };
    uint32_t len;
    int r = senfs_bt_lookup(fs, senfs_ft(fs), &key, SENFS_EQ, NULL, kind, 1, &len);

    return !r && len != 1 ? SENFS_ERR_CORRUPT : r;
}

int senfs_setattr(struct senfs *fs, uint64_t ino, uint32_t mask, const struct senfs_attr *in)
{
    struct senfs_attr a;
    int r = senfs_getattr(fs, ino, &a);

    if (r) return r;
    if (mask & SENFS_SET_SIZE) {
        if (senfs_type(a.mode) == SENFS_S_IFDIR) return SENFS_ERR_ISDIR;
        if (senfs_type(a.mode) != SENFS_S_IFREG || in->size > SENFS_MAX_FILE_SIZE) return SENFS_ERR_INVAL;
        r = senfs_truncate(fs, ino, in->size);
        if (r || !(mask & ~SENFS_SET_SIZE)) return r;
    }
    r = senfs_fs_reserve(fs, 1, 2, 0, 0, true);
    if (!r) r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    if (mask & SENFS_SET_MODE) a.mode = (a.mode & SENFS_S_IFMT) | (in->mode & 07777u);
    if (mask & SENFS_SET_UID) a.uid = in->uid;
    if (mask & SENFS_SET_GID) a.gid = in->gid;
    if (mask & SENFS_SET_ATIME) a.atime = in->atime;
    if (mask & SENFS_SET_MTIME) a.mtime = in->mtime;
    if (mask & SENFS_SET_FLAGS) a.flags = in->flags;
    a.ctime = senfs_now(fs);
    return senfs_inode_put(fs, &a);
}

int senfs_sync(struct senfs *fs)
{
    int r = senfs_tx_commit(fs);

    if (r == SENFS_ERR_INVAL) return r;                  /* no transaction was open */
    if (!r) r = senfs_tx_begin(fs);                      /* after a failure it is still open, or the volume is shut */
    return r;
}
