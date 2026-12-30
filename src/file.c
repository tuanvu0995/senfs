/* SenFS file data: the extent map, read, write, truncate and clone (docs/senfs-format.md section 6.6).
 *
 * Data is always written to newly allocated blocks, straight to the device, and the extent items are
 * switched in the same transaction; the commit flushes before it writes the superblock, so committed
 * metadata never points at unwritten data. Old blocks are released through the shared tree: freed when
 * this was their last reference.
 *
 * Long operations are cut into steps. One step changes the mapping of a run of file blocks that was, before
 * the step, a single hole or part of a single extent whose device blocks form at most two runs of equal
 * reference count. That bounds what a step can cost, so each step is reserved and atomic, and a commit may
 * fall between two steps. Every step leaves the inode consistent (size and block count). */
#include "senfs_internal.h"

#define BLOCK SENFS_BLOCK_SIZE

static int extent_get(struct senfs *fs, uint64_t ino, uint64_t b, int mode, uint64_t *fb, uint64_t *start,
                      uint64_t *len)
{
    struct senfs_key key = { ino, SENFS_ITEM_EXTENT, b }, found;
    uint8_t val[SENFS_EXTENT_SIZE];
    uint32_t vlen;
    int r = senfs_bt_lookup(fs, senfs_ft(fs), &key, mode, &found, val, sizeof(val), &vlen);

    if (r) return r;
    if (found.obj != ino || found.type != SENFS_ITEM_EXTENT) return SENFS_ERR_NOENT;
    *fb = found.off;
    *start = senfs_get64(val);
    *len = senfs_get64(val + 8);
    if (vlen != SENFS_EXTENT_SIZE || !*len || *start >= fs->total_blocks || *len > fs->total_blocks - *start ||
        *len > UINT64_MAX - *fb) {
        return SENFS_ERR_CORRUPT;
    }
    return 0;
}

int senfs_extent_insert(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t start, uint64_t len)
{
    struct senfs_key key = { ino, SENFS_ITEM_EXTENT, b };
    uint8_t val[SENFS_EXTENT_SIZE] = { 0 };

    senfs_put64(val, start);
    senfs_put64(val + 8, len);
    return senfs_bt_put(fs, senfs_ft(fs), &key, val, sizeof(val));
}

/* Map the file blocks [b, b + n) to the device blocks from `start`. When the extent before them ends at b in
 * the file and at `start` on the device, that item grows instead: a file written piece after piece to blocks
 * that follow each other keeps one item. A rewrite of an item of the same size: it costs a step no more than
 * the insert it stands for. The item of a write-buffer slot that still grows is left alone (wbuf.c). */
int senfs_extent_append(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t start, uint64_t n)
{
    uint64_t fb, pstart, plen;

    if (!senfs_extent_before(fs, ino, b, start, &fb, &pstart, &plen)) return senfs_extent_insert(fs, ino, b, start, n);
    return senfs_extent_insert(fs, ino, fb, pstart, plen + n);
}

bool senfs_extent_before(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t start, uint64_t *fb, uint64_t *pstart,
                         uint64_t *plen)
{
    if (!b || extent_get(fs, ino, b - 1, SENFS_LE, fb, pstart, plen)) return false;
    return *fb + *plen == b && *pstart + *plen == start && !senfs_wb_grows(fs, ino, *fb);
}

int senfs_map_lookup(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t *phys, uint64_t *run)
{
    uint64_t fb, start, len;
    int r = extent_get(fs, ino, b, SENFS_LE, &fb, &start, &len);

    if (r && r != SENFS_ERR_NOENT) return r;
    if (!r && fb + len > b) {
        *phys = start + (b - fb);
        *run = fb + len - b;
        return 0;
    }
    r = extent_get(fs, ino, b, SENFS_GE, &fb, &start, &len);
    if (r && r != SENFS_ERR_NOENT) return r;
    *phys = 0;
    *run = r ? UINT64_MAX : fb - b;
    return 0;
}

int senfs_unmap_step(struct senfs *fs, struct senfs_attr *a, uint64_t b, uint64_t n, uint64_t *done)
{
    struct senfs_key key = { a->ino, SENFS_ITEM_EXTENT, 0 };
    uint64_t fb, start, len, phys, plen, tail;
    int r = extent_get(fs, a->ino, b, SENFS_LE, &fb, &start, &len);

    if (r && r != SENFS_ERR_NOENT) return r;
    if (r || fb + len <= b) {
        /* A hole: skip to the next extent. */
        r = extent_get(fs, a->ino, b, SENFS_GE, &fb, &start, &len);
        if (r && r != SENFS_ERR_NOENT) return r;
        *done = (!r && fb - b < n) ? fb - b : n;
        return 0;
    }
    phys = start + (b - fb);
    plen = fb + len - b < n ? fb + len - b : n;
    if (plen > SENFS_STEP_BLOCKS) plen = SENFS_STEP_BLOCKS;     /* an extent may be long; a step stays bounded */
    r = senfs_ref_prefix(fs, phys, plen, 2, &plen);
    if (r) return r;
    tail = fb + len - (b + plen);
    key.off = fb;
    r = b > fb ? senfs_extent_insert(fs, a->ino, fb, start, b - fb) : senfs_bt_delete(fs, senfs_ft(fs), &key);
    if (!r && tail) r = senfs_extent_insert(fs, a->ino, b + plen, phys + plen, tail);
    /* Blocks with a single reference are about to be released: their checksums go with them. */
    for (uint64_t pos = phys, run_end; !r && senfs_has_csum(fs) && pos < phys + plen; pos = run_end) {
        bool shared;

        r = senfs_ref_next_run(fs, pos, phys + plen, &run_end, &shared);
        if (!r && !shared) r = senfs_csum_del(fs, pos, run_end - pos);
    }
    if (!r) r = senfs_ref_dec(fs, phys, plen);
    a->blocks -= plen;
    *done = plen;
    return r;
}

/* ---- read ---- */

/* Read the k consecutive data blocks at device block `at`, which are file blocks b onwards, straight into
 * the caller's buffer. A failed run is read again block by block, and a block that fails its checksum is read
 * again too, both through fs->dbuf: the caller's memory may be changed by others while the call runs, and
 * that must not make a good block look damaged. On failure nothing unverified is left in `out`. */
static int read_blocks(struct senfs *fs, uint64_t ino, uint64_t b, uint64_t at, uint32_t k, uint8_t *out)
{
    int r = senfs_dev_read_run(fs, at, k, out);
    bool failed = r != 0;
    uint32_t i = 0;

    if (r == SENFS_ERR_IO && k == 1) r = senfs_data_bad(fs, ino, b * BLOCK, at);     /* that was the block */
    if (failed && (r == SENFS_ERR_NODEV || k == 1)) goto fail;
    for (; i < k; i++) {
        if (!failed) {
            r = senfs_csum_match(fs, &fs->w.trees[SENFS_T_CSUM], at + i, out + (size_t)i * BLOCK);
            if (r < 0) goto fail;
            if (!r) continue;
        }
        r = senfs_data_read(fs, ino, (b + i) * BLOCK, at + i, fs->dbuf);
        if (r) goto fail;
        memcpy(out + (size_t)i * BLOCK, fs->dbuf, BLOCK);
    }
    return 0;
fail:
    memset(out + (size_t)i * BLOCK, 0, (size_t)(k - i) * BLOCK);
    return r;
}

int senfs_read(struct senfs *fs, uint64_t ino, uint64_t off, void *buf, size_t len, size_t *got)
{
    struct senfs_attr a;
    uint8_t *out = buf;
    uint64_t phys = 0, run = 0, mapped_from = 0;
    size_t done = 0;
    int r = senfs_getattr(fs, ino, &a);

    *got = 0;
    if (r) return r;
    if (senfs_type(a.mode) == SENFS_S_IFDIR) return SENFS_ERR_ISDIR;
    if (senfs_type(a.mode) != SENFS_S_IFREG) return SENFS_ERR_INVAL;
    if (off >= a.size) return 0;
    r = senfs_wb_flush(fs, ino);
    if (r) return r;
    if (len > a.size - off) len = (size_t)(a.size - off);
    while (done < len) {
        uint64_t pos = off + done, b = pos / BLOCK;
        size_t in = (size_t)(pos % BLOCK), n = BLOCK - in < len - done ? BLOCK - in : len - done;

        if (b - mapped_from >= run || done == 0) {
            r = senfs_map_lookup(fs, ino, b, &phys, &run);
            if (r) return r;
            mapped_from = b;
        }
        if (!phys) {
            memset(out + done, 0, n);
        } else if (n != BLOCK) {
            r = senfs_data_read(fs, ino, b * BLOCK, phys + (b - mapped_from), fs->dbuf);
            if (r) return r;
            memcpy(out + done, fs->dbuf + in, n);
        } else {
            /* Whole blocks that lie one after the other on the device, in one call, across extents. */
            uint64_t at = phys + (b - mapped_from), have = run - (b - mapped_from), want = (len - done) / BLOCK;

            if (want > fs->run_max) want = fs->run_max;
            while (have < want) {
                uint64_t next, next_run;

                r = senfs_map_lookup(fs, ino, b + have, &next, &next_run);
                if (r) return r;
                if (next != at + have) break;
                have += next_run;
            }
            if (have < want) want = have;
            r = read_blocks(fs, ino, b, at, (uint32_t)want, out + done);
            if (r) return r;
            n = (size_t)want * BLOCK;
            run = 0;                                             /* look up again for what follows */
        }
        done += n;
    }
    *got = done;
    return 0;
}

/* ---- extents beyond the end ---- */

/* A truncate that failed or was cut off by a crash leaves extents beyond the end of the file. Nothing shows them
 * while the size stays; an operation that makes the file reach further must remove them first, or the old
 * data would come back. `end` is how far the file is going to reach, in bytes. */
static int clear_beyond_end(struct senfs *fs, const struct senfs_attr *a, uint64_t end)
{
    uint64_t first = (a->size + BLOCK - 1) / BLOCK, phys, run;
    int r;

    if (end <= first * BLOCK) return 0;                  /* stays in the last block, whose tail is zero */
    r = senfs_map_lookup(fs, a->ino, first, &phys, &run);
    if (r || (!phys && run == UINT64_MAX)) return r;     /* nothing there: the usual case, one lookup */
    return senfs_truncate_finish(fs, a->ino, first);
}

/* ---- write ---- */

/* Build one file block (byte offset `off` of inode `ino`) in `out`. The bytes [in, in + n) come from `src`;
 * the rest is the old content (device block `old`, 0 for a hole), which is verified before it is carried
 * over. */
static int build_block(struct senfs *fs, uint64_t ino, uint64_t off, uint64_t old, const uint8_t *src, size_t in,
                       size_t n, uint8_t *out)
{
    if (n < BLOCK && old) {
        int r = senfs_data_read(fs, ino, off, old, out);

        if (r) return r;
    } else if (n < BLOCK) {
        memset(out, 0, BLOCK);
    }
    memcpy(out + in, src, n);
    return 0;
}

/* Write part of one file block to device block `dst`; *crc is the checksum of what was written. */
static int write_part(struct senfs *fs, uint64_t ino, uint64_t off, uint64_t dst, uint64_t old,
                      const uint8_t *src, size_t in, size_t n, uint32_t *crc)
{
    int r = build_block(fs, ino, off, old, src, in, n, fs->dbuf);

    if (r) return r;
    *crc = senfs_has_csum(fs) ? senfs_crc32c(0, fs->dbuf, BLOCK) : 0;
    return senfs_dev_write(fs, dst, fs->dbuf);
}

/* Write k whole blocks to the device blocks from `dst` on. They are copied first, and checksummed and written
 * from the copy: the caller's memory may change while the call runs. */
static int write_whole(struct senfs *fs, uint64_t dst, const uint8_t *src, uint32_t k, uint32_t *crc)
{
    memcpy(fs->iobuf, src, (size_t)k * BLOCK);
    for (uint32_t i = 0; i < k; i++) {
        crc[i] = senfs_has_csum(fs) ? senfs_crc32c(0, fs->iobuf + (size_t)i * BLOCK, BLOCK) : 0;
    }
    return senfs_dev_write_run(fs, dst, k, fs->iobuf);
}

/* times: NULL for the clock, or mtime and ctime. */
static int write_at(struct senfs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len, const int64_t *times)
{
    const uint8_t *src = buf;
    struct senfs_attr a;
    size_t done = 0;
    bool buffered;
    int r = senfs_getattr(fs, ino, &a);

    if (r) return r;
    if (senfs_type(a.mode) == SENFS_S_IFDIR) return SENFS_ERR_ISDIR;
    if (senfs_type(a.mode) != SENFS_S_IFREG) return SENFS_ERR_INVAL;
    if (off > SENFS_MAX_FILE_SIZE || len > SENFS_MAX_FILE_SIZE - off) return SENFS_ERR_FBIG;
    if (len) r = clear_beyond_end(fs, &a, off + len);
    if (r) return r;
    /* Small writes go through the write buffer where they can. A large one replaces blocks as it likes, and
     * so does delayed data, which comes in whole blocks with times of its own. */
    buffered = fs->wb_n && !times && len < (size_t)fs->wb_cap * BLOCK;
    if (!buffered) r = senfs_wb_close(fs, ino);
    if (r) return r;
    while (done < len) {
        uint64_t pos = off + done, b = pos / BLOCK, last = (off + len - 1) / BLOCK, nb = last - b + 1;
        uint64_t old, run, start, got, unmapped;
        uint32_t *crcs = fs->crcs;           /* one per block of the step; not on the stack */
        struct senfs_wslot *slot = NULL;     /* takes the block instead of the device */
        size_t step = 0;

        if (nb > SENFS_STEP_BLOCKS) nb = SENFS_STEP_BLOCKS;
        if (buffered) {
            r = senfs_wb_write(fs, ino, pos, src + done, len - done, &step);
            if (r) return r;
            if (step) {
                done += step;
                continue;
            }
            nb = 1;                          /* a block on the device; what follows may be appended */
            r = senfs_wb_close_joined(fs, ino);          /* the step may cut the extent such a slot grows */
            if (!r) r = senfs_wb_spare(fs, &slot);
            if (r) return r;
        }
        /* Look first: a step into a hole replaces nothing and needs far less than an overwrite. The
         * reservation may commit, which does not change the mapping, so it is looked up again after. */
        r = senfs_map_lookup(fs, ino, b, &old, &run);
        if (!r) r = senfs_fs_reserve(fs, 3, old ? 6 : 3, old ? 2 : 0, nb, false);
        if (!r) r = senfs_getattr(fs, ino, &a);
        if (!r) r = senfs_map_lookup(fs, ino, b, &old, &run);
        if (!r && run < nb) nb = run;
        if (!r && old) r = senfs_ref_prefix(fs, old, nb, 2, &nb);
        if (r) return r;
        r = senfs_alloc_extent(fs, nb, &start, &got);
        if (r) return senfs_tx_fail(fs, r);
        nb = got;
        for (uint64_t i = 0; !r && i < nb;) {
            size_t in = (size_t)((pos + step) % BLOCK), left = len - done - step;

            if (slot) {                      /* one block: its checksum is set when the slot is written */
                size_t n = BLOCK - in < left ? BLOCK - in : left;

                r = build_block(fs, ino, b * BLOCK, old, src + done, in, n, slot->data);
                crcs[i++] = 0;
                step = n;
            } else if (!in && left >= BLOCK) {
                uint64_t k = left / BLOCK;

                if (k > nb - i) k = nb - i;
                if (k > fs->io_blocks) k = fs->io_blocks;
                r = write_whole(fs, start + i, src + done + step, (uint32_t)k, &crcs[i]);
                i += k;
                step += (size_t)k * BLOCK;
            } else {
                size_t n = BLOCK - in < left ? BLOCK - in : left;

                r = write_part(fs, ino, (b + i) * BLOCK, start + i, old ? old + i : 0, src + done + step, in, n,
                               &crcs[i]);
                i++;
                step += n;
            }
        }
        if (!r && old) {
            r = senfs_unmap_step(fs, &a, b, nb, &unmapped);
            if (!r && unmapped != nb) r = SENFS_ERR_CORRUPT;
        }
        if (!r) r = senfs_extent_append(fs, ino, b, start, nb);
        if (!r) r = senfs_csum_add(fs, start, nb, crcs);
        a.blocks += nb;
        if (pos + step > a.size) a.size = pos + step;
        a.mtime = times ? times[0] : senfs_now(fs);
        a.ctime = times ? times[1] : a.mtime;
        if (!r) r = senfs_inode_put(fs, &a);
        if (r) return senfs_tx_fail(fs, r);
        if (slot) senfs_wb_hold(fs, slot, ino, b, start);
        done += step;
    }
    return 0;
}

int senfs_write(struct senfs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len)
{
    return write_at(fs, ino, off, buf, len, NULL);
}

int senfs_write_delayed(struct senfs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len, int64_t mtime,
                        int64_t ctime)
{
    const int64_t times[2] = { mtime, ctime };
    int r;

    fs->placing = true;
    r = write_at(fs, ino, off, buf, len, times);
    fs->placing = false;
    return r;
}

/* ---- truncate ---- */

int senfs_truncate_finish(struct senfs *fs, uint64_t ino, uint64_t first)
{
    struct senfs_key orphan = { 0, SENFS_ITEM_ORPHAN, ino };
    struct senfs_attr a;
    uint64_t fb, start, len, done;
    uint8_t kind;
    int r;

    r = senfs_wb_close(fs, ino);
    if (r) return r;
    for (;;) {
        r = senfs_fs_reserve(fs, 3, 5, 2, 0, true);
        if (!r) r = senfs_getattr(fs, ino, &a);
        if (r) return r;
        r = extent_get(fs, ino, first, SENFS_LE, &fb, &start, &len);
        if (r == SENFS_ERR_NOENT || (!r && fb + len <= first)) {
            r = extent_get(fs, ino, first, SENFS_GE, &fb, &start, &len);
        }
        if (r == SENFS_ERR_NOENT) break;
        if (r) return r;
        if (fb < first) {
            len -= first - fb;
            fb = first;
        }
        r = senfs_unmap_step(fs, &a, fb, len, &done);
        if (!r) r = senfs_inode_put(fs, &a);
        if (r) return senfs_tx_fail(fs, r);
    }
    r = senfs_orphan_get(fs, ino, &kind);
    if (!r && kind == SENFS_ORPHAN_TRUNC) r = senfs_tx_fail(fs, senfs_bt_delete(fs, senfs_ft(fs), &orphan));
    return r == SENFS_ERR_NOENT ? 0 : r;
}

int senfs_truncate(struct senfs *fs, uint64_t ino, uint64_t size)
{
    uint64_t first = (size + BLOCK - 1) / BLOCK, old, run, start, got, done;
    size_t keep = (size_t)(size % BLOCK);
    struct senfs_attr a;
    uint8_t kind;
    int r = senfs_getattr(fs, ino, &a);

    if (!r) r = senfs_wb_close(fs, ino);
    if (!r && size >= a.size) r = clear_beyond_end(fs, &a, size);
    if (!r) r = senfs_fs_reserve(fs, 4, 8, 2, 1, true);
    if (!r) r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    a.mtime = a.ctime = senfs_now(fs);
    if (size >= a.size) {
        a.size = size;
        return senfs_tx_fail(fs, senfs_inode_put(fs, &a));
    }
    /* First step, atomic: the new size, the tail of the last block zeroed (in a new block, as every write),
     * and a note that extents beyond the size are still to be removed. */
    if (keep) {
        r = senfs_map_lookup(fs, ino, size / BLOCK, &old, &run);
        if (r) return r;
        if (old) {
            uint32_t crc = 0;

            r = senfs_alloc_extent(fs, 1, &start, &got);
            if (!r) r = senfs_data_read(fs, ino, size - keep, old, fs->dbuf);
            if (!r) {
                memset(fs->dbuf + keep, 0, BLOCK - keep);
                crc = senfs_crc32c(0, fs->dbuf, BLOCK);
                r = senfs_dev_write(fs, start, fs->dbuf);
            }
            if (!r) r = senfs_unmap_step(fs, &a, size / BLOCK, 1, &done);
            if (!r) r = senfs_extent_insert(fs, ino, size / BLOCK, start, 1);
            if (!r) r = senfs_csum_add(fs, start, 1, &crc);
            a.blocks++;
            if (r) return senfs_tx_fail(fs, r);
        }
    }
    a.size = size;
    r = senfs_orphan_get(fs, ino, &kind);
    if (r == SENFS_ERR_NOENT) r = senfs_orphan_add(fs, ino, SENFS_ORPHAN_TRUNC);
    if (!r) r = senfs_inode_put(fs, &a);
    if (r) return senfs_tx_fail(fs, r);
    return senfs_truncate_finish(fs, ino, first);
}

/* ---- clone ---- */

int senfs_clone_range(struct senfs *fs, uint64_t src, uint64_t src_off, uint64_t dst, uint64_t dst_off,
                      uint64_t len)
{
    struct senfs_attr s, d;
    uint64_t sb = src_off / BLOCK, db = dst_off / BLOCK, nblocks, end, i = 0;
    int r = senfs_getattr(fs, src, &s);

    if (!r) r = senfs_getattr(fs, dst, &d);
    if (r) return r;
    if (senfs_type(s.mode) != SENFS_S_IFREG || senfs_type(d.mode) != SENFS_S_IFREG) return SENFS_ERR_INVAL;
    if (src_off % BLOCK || dst_off % BLOCK || src_off > s.size || len > s.size - src_off) return SENFS_ERR_INVAL;
    if (dst_off > SENFS_MAX_FILE_SIZE || len > SENFS_MAX_FILE_SIZE - dst_off) return SENFS_ERR_FBIG;
    end = dst_off + len;
    if (len % BLOCK && (src_off + len != s.size || end < d.size)) return SENFS_ERR_INVAL;
    nblocks = (len + BLOCK - 1) / BLOCK;
    if (src == dst && sb < db + nblocks && db < sb + nblocks) return SENFS_ERR_INVAL;      /* overlap */
    if (len) r = clear_beyond_end(fs, &d, end);
    /* Blocks of a slot are written again in place: they must not be shared, nor released. */
    if (!r) r = senfs_wb_close(fs, src);
    if (!r) r = senfs_wb_close(fs, dst);
    if (r) return r;

    while (i < nblocks) {
        uint64_t phys, run, old, old_run, done, n = nblocks - i, reach;

        r = senfs_map_lookup(fs, src, sb + i, &phys, &run);
        if (!r) r = senfs_map_lookup(fs, dst, db + i, &old, &old_run);
        if (!r) r = senfs_fs_reserve(fs, 3, 3 + (old ? 3 : 0), (phys ? 2 : 0) + (old ? 2 : 0), 0, false);
        if (!r) r = senfs_getattr(fs, dst, &d);
        if (!r) r = senfs_map_lookup(fs, src, sb + i, &phys, &run);
        if (!r && run < n) n = run;
        if (!r && phys) r = senfs_ref_prefix(fs, phys, n, 2, &n);
        if (!r) r = senfs_map_lookup(fs, dst, db + i, &old, &old_run);
        if (!r && old_run < n) n = old_run;
        if (!r && old) r = senfs_ref_prefix(fs, old, n, 2, &n);
        if (r) return r;
        if (old && n > SENFS_STEP_BLOCKS) n = SENFS_STEP_BLOCKS;        /* what one step unmaps */
        /* Old and new device ranges that intersect change each other's reference runs: go block by block. */
        if (phys && old && phys < old + n && old < phys + n) n = 1;
        /* Take the new reference before the old one is dropped: they may be the same blocks. */
        if (phys) r = senfs_ref_inc(fs, phys, n);
        if (!r && old) {
            r = senfs_unmap_step(fs, &d, db + i, n, &done);
            if (!r && done != n) r = SENFS_ERR_CORRUPT;
        }
        if (!r && phys) {
            r = senfs_extent_append(fs, dst, db + i, phys, n);
            d.blocks += n;
        }
        reach = (db + i + n) * BLOCK < end ? (db + i + n) * BLOCK : end;
        if (reach > d.size) d.size = reach;
        d.mtime = d.ctime = senfs_now(fs);
        if (!r) r = senfs_inode_put(fs, &d);
        if (r) return senfs_tx_fail(fs, r);
        i += n;
    }
    return 0;
}

int senfs_clone_file(struct senfs *fs, uint64_t src, uint64_t dir, const char *name, size_t len,
                     const struct senfs_attr *init, uint32_t flags, uint64_t *ino)
{
    struct senfs_key orphan = { 0, SENFS_ITEM_ORPHAN, 0 };
    struct senfs_attr s, d, t, old;
    uint64_t old_ino = 0;
    uint32_t old_type;
    bool have_old;
    int64_t now;
    int r;

    if (!senfs_name_ok(name, len)) return SENFS_ERR_INVAL;
    r = senfs_getattr(fs, src, &s);
    if (!r && senfs_type(s.mode) == SENFS_S_IFDIR) r = SENFS_ERR_ISDIR;
    if (!r && senfs_type(s.mode) != SENFS_S_IFREG) r = SENFS_ERR_INVAL;
    if (!r) r = senfs_dir_get(fs, dir, &d);
    if (r) return r;
    r = senfs_dent_find(fs, dir, name, len, &old_ino, &old_type);
    if (r && r != SENFS_ERR_NOENT) return r;
    have_old = r == 0;
    if (have_old && old_type == SENFS_S_IFDIR) return SENFS_ERR_ISDIR;
    if (have_old && old_ino == src) return SENFS_ERR_INVAL;
    if (!have_old) {
        r = senfs_dent_room(fs, dir, name, len);
        if (r) return r;
    }

    /* 1. An inode without a name, held by an orphan item: a crash from here on deletes it at recovery. */
    r = senfs_fs_reserve(fs, 2, 3, 0, 0, false);
    if (r) return r;
    now = senfs_now(fs);
    memset(&t, 0, sizeof(t));
    t.ino = fs->w.next_ino++;
    t.mode = SENFS_S_IFREG | (init->mode & 07777u);
    t.uid = init->uid;
    t.gid = init->gid;
    t.generation = fs->c.generation + 1;
    t.atime = t.mtime = t.ctime = t.btime = now;
    fs->tx_changed = true;
    r = senfs_inode_put(fs, &t);
    if (!r) r = senfs_orphan_add(fs, t.ino, SENFS_ORPHAN_DELETE);
    if (r) return senfs_tx_fail(fs, r);

    /* 2. The data, in steps. 3. The name, in one step. If either is refused, the inode goes away again. */
    r = senfs_clone_range(fs, src, 0, t.ino, 0, s.size);
    if (!r) r = senfs_fs_reserve(fs, 6, 12, 0, 0, have_old);
    if (r) {
        senfs_reap(fs, t.ino);                           /* if this fails too, recovery deletes it */
        return r;
    }
    r = senfs_getattr(fs, dir, &d);
    if (!r) r = senfs_getattr(fs, t.ino, &t);
    now = senfs_now(fs);
    if (!r && have_old) {
        r = senfs_getattr(fs, old_ino, &old);
        if (!r) r = senfs_dent_change(fs, dir, name, len, true, t.ino, SENFS_S_IFREG);
        if (!r) r = senfs_bref_change(fs, old_ino, dir, name, len, false);
        old.nlink--;
        old.ctime = now;
        if (!r && old.nlink == 0) r = senfs_orphan_add(fs, old_ino, SENFS_ORPHAN_DELETE);
        if (!r) r = senfs_inode_put(fs, &old);
    } else if (!r) {
        r = senfs_dent_add(fs, dir, name, len, t.ino, SENFS_S_IFREG);
        d.size++;
    }
    if (!r) r = senfs_bref_change(fs, t.ino, dir, name, len, true);
    t.nlink = 1;
    t.ctime = d.mtime = d.ctime = now;
    if (!r) r = senfs_inode_put(fs, &t);
    orphan.off = t.ino;
    if (!r) r = senfs_bt_delete(fs, senfs_ft(fs), &orphan);
    if (!r) r = senfs_inode_put(fs, &d);
    if (r) return senfs_tx_fail(fs, r);
    if (ino) *ino = t.ino;
    if (have_old && old.nlink == 0 && !(flags & SENFS_KEEP_OPEN)) senfs_reap(fs, old_ino);
    return 0;
}

int senfs_exclusive_bytes(struct senfs *fs, uint64_t ino, uint64_t *bytes)
{
    uint64_t b = 0, fb, start, len, n, total = 0;
    struct senfs_attr a;
    int r = senfs_getattr(fs, ino, &a);

    while (!r) {
        r = extent_get(fs, ino, b, SENFS_GE, &fb, &start, &len);
        if (r) break;
        r = senfs_ref_exclusive(fs, start, len, &n);
        total += n;
        b = fb + len;
    }
    if (r && r != SENFS_ERR_NOENT) return r;
    *bytes = total * BLOCK;
    return 0;
}
