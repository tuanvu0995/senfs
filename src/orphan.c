/* SenFS orphans and extended attributes.
 *
 * Orphans (docs/senfs-format.md section 6.7): an inode without a name is deleted item by item, each step
 * reserved and atomic, the inode item and the orphan item last and together, a symlink's target with them. A
 * crash in between leaves the orphan item, and senfs_recover() continues from it.
 *
 * Extended attributes (section 6.4) are kept minimal: small values, one item per name hash. */
#include "senfs_internal.h"

int senfs_reap(struct senfs *fs, uint64_t ino)
{
    struct senfs_key next = { ino, SENFS_ITEM_INODE + 1, 0 }, found;
    struct senfs_key target = { ino, SENFS_ITEM_SYMLINK, 0 };
    struct senfs_key inode = { ino, SENFS_ITEM_INODE, 0 }, orphan = { 0, SENFS_ITEM_ORPHAN, ino };
    struct senfs_attr a;
    uint64_t done;
    uint8_t kind;
    int r = senfs_orphan_get(fs, ino, &kind);

    if (!r) r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    if (kind != SENFS_ORPHAN_DELETE || a.nlink) return SENFS_ERR_INVAL;
    r = senfs_wb_close(fs, ino);
    if (r) return r;
    for (;;) {
        r = senfs_fs_reserve(fs, 3, 5, 2, 0, true);
        if (!r) r = senfs_getattr(fs, ino, &a);
        if (!r) r = senfs_bt_lookup(fs, senfs_ft(fs), &next, SENFS_GE, &found, NULL, 0, NULL);
        if (r && r != SENFS_ERR_NOENT) return r;
        if (r || found.obj != ino) break;
        if (found.type == SENFS_ITEM_SYMLINK && senfs_type(a.mode) == SENFS_S_IFLNK) {      /* goes with the inode */
            next.type = SENFS_ITEM_SYMLINK + 1;
            continue;
        }
        if (found.type == SENFS_ITEM_EXTENT) {
            r = senfs_unmap_step(fs, &a, found.off, UINT64_MAX - found.off, &done);
            if (!r) r = senfs_inode_put(fs, &a);
        } else {
            r = senfs_bt_delete(fs, senfs_ft(fs), &found);
        }
        if (r) return senfs_tx_fail(fs, r);
    }
    r = 0;
    if (senfs_type(a.mode) == SENFS_S_IFLNK) {
        r = senfs_bt_delete(fs, senfs_ft(fs), &target);
        if (r == SENFS_ERR_NOENT) r = 0;            /* left without one by an earlier version of this code */
    }
    if (!r) r = senfs_bt_delete(fs, senfs_ft(fs), &inode);
    if (!r) r = senfs_bt_delete(fs, senfs_ft(fs), &orphan);
    return senfs_tx_fail(fs, r);
}

int senfs_needs_recovery(struct senfs *fs, bool *needed)
{
    struct senfs_key from = { 0, SENFS_ITEM_ORPHAN, 0 }, found;
    int r = senfs_bt_lookup(fs, senfs_ft(fs), &from, SENFS_GE, &found, NULL, 0, NULL);

    *needed = !r && found.obj == 0 && found.type == SENFS_ITEM_ORPHAN;
    return r == SENFS_ERR_NOENT ? 0 : r;
}

int senfs_recover(struct senfs *fs)
{
    struct senfs_key from = { 0, SENFS_ITEM_ORPHAN, 0 }, found;
    struct senfs_attr a;
    uint8_t kind;
    uint32_t len;
    int r, first = 0;                                    /* the first orphan that could not be finished */

    for (;;) {
        r = senfs_bt_lookup(fs, senfs_ft(fs), &from, SENFS_GE, &found, &kind, 1, &len);
        if (r == SENFS_ERR_NOENT || (!r && (found.obj != 0 || found.type != SENFS_ITEM_ORPHAN))) return first;
        if (r) return r;
        if (len == 1 && kind == SENFS_ORPHAN_DELETE) {
            r = senfs_reap(fs, found.off);
        } else if (len == 1 && kind == SENFS_ORPHAN_TRUNC) {
            r = senfs_getattr(fs, found.off, &a);
            if (!r) r = senfs_truncate_finish(fs, found.off, (a.size + SENFS_BLOCK_SIZE - 1) / SENFS_BLOCK_SIZE);
        } else {
            r = SENFS_ERR_CORRUPT;
        }
        /* These concern the whole volume; everything else only this orphan, which stays for a later try. */
        if (r && (fs->sticky || r == SENFS_ERR_NOMEM || r == SENFS_ERR_NOSPC || r == SENFS_ERR_ROFS)) return r;
        if (r == SENFS_ERR_NOENT || r == SENFS_ERR_INVAL) r = SENFS_ERR_CORRUPT;     /* its inode is missing or in use */
        if (r && !first) first = r;
        if (found.off == UINT64_MAX) return first;
        from.off = found.off + 1;
    }
}

/* ---- extended attributes ---- */

/* Find `name` in the attribute item in item_a; returns its offset or -1. */
static int xattr_scan(const uint8_t *item, uint32_t total, const char *name, size_t name_len, uint32_t *size)
{
    uint32_t pos = 0;

    while (pos + 3 <= total) {
        uint32_t nl = item[pos], vl = senfs_get16(item + pos + 1), sz = 3 + nl + vl;

        if (!nl || pos + sz > total) return -2;
        if (nl == name_len && memcmp(item + pos + 3, name, name_len) == 0) {
            *size = sz;
            return (int)pos;
        }
        pos += sz;
    }
    return pos == total ? -1 : -2;
}

static int xattr_load(struct senfs *fs, uint64_t ino, const char *name, size_t name_len, struct senfs_key *key,
                      uint32_t *total)
{
    struct senfs_attr a;
    int r = senfs_getattr(fs, ino, &a);

    if (r) return r;
    if (!name_len || name_len > 255) return SENFS_ERR_INVAL;
    *key = (struct senfs_key){ ino, SENFS_ITEM_XATTR, senfs_name_hash(fs, name, name_len) };
    r = senfs_bt_lookup(fs, senfs_ft(fs), key, SENFS_EQ, NULL, fs->item_a, SENFS_MAX_VALUE, total);
    if (r == SENFS_ERR_NOENT) {
        *total = 0;
        return 0;
    }
    return r;
}

/* Set (val != NULL or len == 0 with set) or remove one attribute: reserve, edit the item, touch ctime. */
static int xattr_change(struct senfs *fs, uint64_t ino, const char *name, size_t name_len, const void *val,
                        size_t len, bool set)
{
    struct senfs_key key;
    struct senfs_attr a;
    uint32_t total, old_size = 0;
    uint8_t *e;
    int pos, r;

    if (!name_len || name_len > 255) return SENFS_ERR_INVAL;
    r = senfs_fs_reserve(fs, 2, 4, 0, 0, !set);
    if (!r) r = senfs_getattr(fs, ino, &a);
    if (!r) r = xattr_load(fs, ino, name, name_len, &key, &total);
    if (r) return r;
    pos = xattr_scan(fs->item_a, total, name, name_len, &old_size);
    if (pos == -2) return SENFS_ERR_CORRUPT;
    if (!set && pos < 0) return SENFS_ERR_NODATA;
    if (set && (len > SENFS_MAX_VALUE || total - old_size + 3 + name_len + len > SENFS_MAX_VALUE)) {
        return total - old_size ? SENFS_ERR_OVERFLOW : SENFS_ERR_INVAL;
    }
    if (pos >= 0) {
        memmove(fs->item_a + pos, fs->item_a + pos + old_size, total - (uint32_t)pos - old_size);
        total -= old_size;
    }
    if (set) {
        e = fs->item_a + total;
        e[0] = (uint8_t)name_len;
        senfs_put16(e + 1, (uint16_t)len);
        memcpy(e + 3, name, name_len);
        if (len) memcpy(e + 3 + name_len, val, len);
        total += 3 + (uint32_t)name_len + (uint32_t)len;
    }
    r = total ? senfs_bt_put(fs, senfs_ft(fs), &key, fs->item_a, total) : senfs_bt_delete(fs, senfs_ft(fs), &key);
    a.ctime = senfs_now(fs);
    if (!r) r = senfs_inode_put(fs, &a);
    return senfs_tx_fail(fs, r);
}

int senfs_xattr_set(struct senfs *fs, uint64_t ino, const char *name, size_t name_len, const void *val,
                    size_t len)
{
    return xattr_change(fs, ino, name, name_len, val, len, true);
}

int senfs_xattr_remove(struct senfs *fs, uint64_t ino, const char *name, size_t name_len)
{
    return xattr_change(fs, ino, name, name_len, NULL, 0, false);
}

int senfs_xattr_get(struct senfs *fs, uint64_t ino, const char *name, size_t name_len, void *buf, size_t cap,
                    size_t *len)
{
    struct senfs_key key;
    uint32_t total, size = 0, vl;
    int r = xattr_load(fs, ino, name, name_len, &key, &total), pos;

    if (r) return r;
    pos = xattr_scan(fs->item_a, total, name, name_len, &size);
    if (pos == -2) return SENFS_ERR_CORRUPT;
    if (pos < 0) return SENFS_ERR_NODATA;
    vl = senfs_get16(fs->item_a + pos + 1);
    *len = vl;
    if (buf && cap) memcpy(buf, fs->item_a + pos + 3 + name_len, vl < cap ? vl : cap);
    return 0;
}

int senfs_xattr_list(struct senfs *fs, uint64_t ino, char *buf, size_t cap, size_t *len)
{
    struct senfs_key from = { ino, SENFS_ITEM_XATTR, 0 }, found;
    struct senfs_attr a;
    uint32_t total;
    size_t need = 0;
    int r = senfs_getattr(fs, ino, &a);

    while (!r) {
        r = senfs_bt_lookup(fs, senfs_ft(fs), &from, SENFS_GE, &found, fs->item_a, SENFS_MAX_VALUE, &total);
        if (r || found.obj != ino || found.type != SENFS_ITEM_XATTR) break;
        for (uint32_t pos = 0; pos + 3 <= total;) {
            uint32_t nl = fs->item_a[pos], vl = senfs_get16(fs->item_a + pos + 1);

            if (!nl || pos + 3 + nl + vl > total) return SENFS_ERR_CORRUPT;
            if (need + nl + 1 <= cap) {
                memcpy(buf + need, fs->item_a + pos + 3, nl);
                buf[need + nl] = 0;
            }
            need += nl + 1;
            pos += 3 + nl + vl;
        }
        if (found.off == UINT64_MAX) break;
        from.off = found.off + 1;
    }
    if (r && r != SENFS_ERR_NOENT) return r;
    *len = need;
    return 0;
}
