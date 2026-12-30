/* SenFS write buffer: small appends are joined in memory and written as one run of blocks
 * (docs/senfs-design.md section "Write buffer").
 *
 * A slot is a run of contiguous device blocks allocated by the open transaction for the end of one file. The
 * first `used` of them are mapped into the file, with extent item, checksum items and size in place like any
 * written data; only their content is still in memory, and their checksums are placeholders. The other
 * `got - used` are allocated and not mapped: room for what is appended next. Since no committed state refers
 * to any block of a slot, its blocks may be written at any time, and again after they changed.
 *
 *   flush: write the changed blocks and set their checksums. It allocates nothing, so it cannot fail for
 *          space; a device error shuts the volume, as a failed commit does.
 *   close: flush, release the unmapped blocks, free the slot.
 *
 * Rules that keep this safe, all of them here or one call into here:
 *  - A commit closes every slot first (tx.c), so committed metadata never points at unwritten data.
 *  - Whatever reads a file's data flushes its slots first (senfs_read).
 *  - Whatever releases, shares or replaces blocks of a file closes its slots first (truncate, reap, clone, a
 *    large write).
 *
 * A small write to a block that is on the device replaces it by a new block, as without the buffer, and that
 * block's content stays in a slot of its own: one block, all of it mapped. Writing the same block again then
 * changes memory only.
 * Flush and close are only called between atomic steps, never inside one: they end the savepoint, and
 * what they change is not undone by a later rollback. */
#include "senfs_internal.h"

#define BLOCK SENFS_BLOCK_SIZE

void senfs_wb_init(struct senfs *fs, uint64_t bytes)
{
    unsigned n = bytes >= (256u << 10) ? SENFS_WB_SLOTS : bytes >= (64u << 10) ? 2 : 1;
    uint64_t cap = bytes / n / BLOCK;

    if (cap > SENFS_STEP_BLOCKS) cap = SENFS_STEP_BLOCKS;        /* one csum_add, one fs->crcs */
    if (!cap) return;
    for (unsigned i = 0; i < n; i++) {
        fs->wb[i].data = senfs_malloc(fs, (size_t)cap * BLOCK);
        if (!fs->wb[i].data) {                                  /* without memory: without the buffer */
            senfs_wb_destroy(fs);
            return;
        }
    }
    fs->wb_n = n;
    fs->wb_cap = (uint32_t)cap;
}

void senfs_wb_destroy(struct senfs *fs)
{
    for (unsigned i = 0; i < SENFS_WB_SLOTS; i++) {
        senfs_mfree(fs, fs->wb[i].data);
        fs->wb[i].data = NULL;
        fs->wb[i].got = 0;
    }
    fs->wb_n = 0;
    fs->wb_cap = 0;
}

void senfs_wb_drop(struct senfs *fs)
{
    for (unsigned i = 0; i < fs->wb_n; i++) fs->wb[i].got = 0;
    fs->wb_epoch++;
}

unsigned senfs_wb_open(const struct senfs *fs)
{
    unsigned n = 0;

    for (unsigned i = 0; i < fs->wb_n; i++) n += fs->wb[i].got != 0;
    return n;
}

static int flush_slot(struct senfs *fs, struct senfs_wslot *s)
{
    int r = 0;

    if (s->lo >= s->hi) return 0;
    senfs_save_release(fs);
    for (uint32_t i = s->lo, k; !r && i < s->hi; i += k) {
        const uint8_t *data = s->data + (size_t)i * BLOCK;

        k = s->hi - i < fs->run_max ? s->hi - i : fs->run_max;
        r = senfs_dev_write_run(fs, s->start + i, k, data);
        for (uint32_t j = 0; !r && senfs_has_csum(fs) && j < k; j++) {
            fs->crcs[j] = senfs_crc32c(0, data + (size_t)j * BLOCK, BLOCK);
        }
        if (!r) r = senfs_csum_set(fs, s->start + i, k, fs->crcs);
    }
    /* The writes that filled the slot have reported success: there is nobody to give this error to but
     * everybody who asks from now on. */
    if (r) return senfs_give_up(fs, r == SENFS_ERR_CORRUPT ? SENFS_ERR_NEEDS_REPAIR : SENFS_ERR_IO);
    s->lo = s->hi = 0;
    return 0;
}

static int close_slot(struct senfs *fs, struct senfs_wslot *s)
{
    int r = flush_slot(fs, s);

    if (r || !s->got) return r;                              /* a failed flush has dropped every slot */
    senfs_save_release(fs);
    if (s->got > s->used) {
        uint64_t freed = fs->tx_freed, items = fs->tx_free_items;

        r = senfs_free_range(fs, s->start + s->used, s->got - s->used);
        if (r) {                                             /* no memory: the slot stays, to try again */
            fs->tx_freed = freed;
            fs->tx_free_items = items;
            return r;
        }
    }
    s->got = 0;
    fs->wb_epoch++;
    return 0;
}

int senfs_wb_flush(struct senfs *fs, uint64_t ino)
{
    int r = 0;

    for (unsigned i = 0; !r && i < fs->wb_n; i++) {
        if (fs->wb[i].got && (!ino || fs->wb[i].ino == ino)) r = flush_slot(fs, &fs->wb[i]);
    }
    return r;
}

int senfs_wb_close(struct senfs *fs, uint64_t ino)
{
    int r = 0;

    for (unsigned i = 0; !r && i < fs->wb_n; i++) {
        if (fs->wb[i].got && (!ino || fs->wb[i].ino == ino)) r = close_slot(fs, &fs->wb[i]);
    }
    return r;
}

int senfs_wb_close_joined(struct senfs *fs, uint64_t ino)
{
    int r = 0;

    for (unsigned i = 0; !r && i < fs->wb_n; i++) {
        if (fs->wb[i].got && fs->wb[i].ino == ino && fs->wb[i].pre) r = close_slot(fs, &fs->wb[i]);
    }
    return r;
}

bool senfs_wb_grows(const struct senfs *fs, uint64_t ino, uint64_t fb)
{
    for (unsigned i = 0; i < fs->wb_n; i++) {
        const struct senfs_wslot *s = &fs->wb[i];

        if (s->got && s->ino == ino && s->efb == fb && s->used < s->got) return true;
    }
    return false;
}

/* The slot that takes a write to file block b: b is mapped by it, or is the next one of its room. */
static struct senfs_wslot *slot_for(struct senfs *fs, uint64_t ino, uint64_t b)
{
    for (unsigned i = 0; i < fs->wb_n; i++) {
        struct senfs_wslot *s = &fs->wb[i];

        if (s->got && s->ino == ino && b >= s->first && b - s->first <= s->used && b - s->first < s->got) return s;
    }
    return NULL;
}

int senfs_wb_spare(struct senfs *fs, struct senfs_wslot **out)
{
    struct senfs_wslot *s = NULL;

    for (unsigned i = 0; i < fs->wb_n; i++) {
        struct senfs_wslot *w = &fs->wb[i];

        if (!s || (s->got && (!w->got || w->stamp < s->stamp))) s = w;
    }
    *out = s;
    return s->got ? close_slot(fs, s) : 0;
}

/* A slot for a new run at file block b. Slots of the file that still have room are closed, so that no two
 * can come to map the same block; *run is how long the run that ends at b was. */
static int slot_take(struct senfs *fs, uint64_t ino, uint64_t b, struct senfs_wslot **out, uint32_t *run)
{
    int r;

    *run = 0;
    for (unsigned i = 0; i < fs->wb_n; i++) {
        struct senfs_wslot *w = &fs->wb[i];

        if (!w->got || w->ino != ino) continue;
        if (w->first + w->got == b) *run = w->got;
        if (w->used < w->got) {
            r = close_slot(fs, w);
            if (r) return r;
        }
    }
    return senfs_wb_spare(fs, out);
}

void senfs_wb_hold(struct senfs *fs, struct senfs_wslot *s, uint64_t ino, uint64_t b, uint64_t start)
{
    s->ino = ino;
    s->first = s->efb = b;
    s->start = s->estart = start;
    s->pre = 0;
    s->got = s->used = s->hi = 1;
    s->lo = 0;
    s->stamp = ++fs->wb_stamp;
}

/* Take the start of the write of `len` bytes at `off` into the buffer: *done bytes of it, or none when it
 * has to be written the ordinary way, which is the case unless it appends to the file or changes what is
 * still in a slot. One atomic step, as a step of senfs_write. */
int senfs_wb_write(struct senfs *fs, uint64_t ino, uint64_t off, const uint8_t *src, size_t len, size_t *done)
{
    uint64_t b = off / BLOCK, end, start = 0, got = 0, want, first, base, used, newly, need, efb, estart, pre;
    size_t in = (size_t)(off % BLOCK), n;
    struct senfs_wslot *s;
    struct senfs_attr a;
    bool fresh;
    int r;

    *done = 0;
    need = (in + len + BLOCK - 1) / BLOCK;
    if (need > fs->wb_cap) need = fs->wb_cap;
    for (;;) {
        uint32_t run = 0, epoch;
        bool inside;

        s = slot_for(fs, ino, b);
        fresh = !s;
        want = 0;
        inside = s && b - s->first + need <= s->used;
        if (fresh) {
            r = senfs_getattr(fs, ino, &a);
            if (r) return r;
            /* A block that the file already reaches is on the device: not for the buffer. */
            if (b < (a.size + BLOCK - 1) / BLOCK) return 0;
            r = slot_take(fs, ino, b, &s, &run);
            if (r) return r;
            want = 2u * (uint64_t)run > need ? 2u * (uint64_t)run : need;
            if (want > fs->wb_cap) want = fs->wb_cap;
        }
        for (;;) {
            epoch = fs->wb_epoch;
            r = senfs_fs_reserve(fs, 3, 3, 0, fresh ? want : 1, inside);
            if (r != SENFS_ERR_NOSPC || want <= 1) break;
            want = 1;                                        /* nearly full: no room in advance */
        }
        if (r) return r;
        if (fs->wb_epoch == epoch) break;                    /* else the reservation closed slots: look again */
    }
    r = senfs_getattr(fs, ino, &a);
    if (r) return r;
    if (fresh) {
        r = senfs_alloc_extent(fs, want, &start, &got);
        if (r) return senfs_tx_fail(fs, r);
        first = b;
        used = 0;
        /* Blocks that follow the file's last extent on the device too: the slot grows that item. */
        if (!senfs_extent_before(fs, ino, b, start, &efb, &estart, &pre)) {
            efb = b;
            estart = start;
            pre = 0;
        }
    } else {
        efb = s->efb;
        estart = s->estart;
        pre = s->pre;
        first = s->first;
        start = s->start;
        got = s->got;
        used = s->used;
    }
    base = b - first;
    n = (size_t)(got - base) * BLOCK - in < len ? (size_t)(got - base) * BLOCK - in : len;
    end = base + (in + n + BLOCK - 1) / BLOCK;                /* slot blocks that are mapped afterwards */
    newly = end > used ? end - used : 0;
    if (newly) {
        memset(fs->crcs, 0, (size_t)newly * sizeof(fs->crcs[0]));
        r = senfs_extent_insert(fs, ino, efb, estart, pre + used + newly);
        if (!r) r = senfs_csum_add(fs, start + used, newly, fs->crcs);
        a.blocks += newly;
    }
    if (off + n > a.size) a.size = off + n;
    a.mtime = a.ctime = senfs_now(fs);
    if (!r) r = senfs_inode_put(fs, &a);
    if (r) return senfs_tx_fail(fs, r);

    if (fresh) {
        s->ino = ino;
        s->first = first;
        s->start = start;
        s->efb = efb;
        s->estart = estart;
        s->pre = pre;
        s->got = (uint32_t)got;
        s->used = s->lo = s->hi = 0;
    }
    if (newly) {
        memset(s->data + (size_t)used * BLOCK, 0, (size_t)newly * BLOCK);
        s->used = (uint32_t)end;
    }
    memcpy(s->data + (size_t)base * BLOCK + in, src, n);
    if (s->lo >= s->hi || base < s->lo) s->lo = (uint32_t)base;
    if (end > s->hi) s->hi = (uint32_t)end;
    s->stamp = ++fs->wb_stamp;
    *done = n;
    return 0;
}
