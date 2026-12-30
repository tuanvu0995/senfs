/* SenFS savepoints: a failed operation undoes only itself.
 *
 * Many operations share one uncommitted transaction, and each has already reported success. When a later
 * one fails half-way (an I/O error on a tree node, no memory, damage found) it must not take the earlier
 * ones with it. senfs_tx_reserve() therefore takes a savepoint before every atomic step: a copy of the
 * working state and of the allocator's position. From then on a dirty node is copied aside before the step
 * changes it (senfs_save_node), nodes the step creates carry its number, and dirty nodes it removes are kept
 * instead of freed. senfs_tx_fail() puts all of that back. The next savepoint, or a commit, lets it go.
 *
 * A rollback needs no memory and no device, so it cannot fail. The savepoint stays in force after one, so
 * a second failure report of the same step is harmless. */
#include "senfs_internal.h"

/* A device that is gone does not come back under this mount. */
static int dev_result(struct senfs *fs, int e)
{
    e = senfs_bdev_err(e);
    if (e == SENFS_ERR_NODEV) {
        fs->sticky = e;
        fs->read_only = true;
    }
    return e;
}

int senfs_dev_read_run(struct senfs *fs, uint64_t block, uint32_t count, void *buf)
{
    return dev_result(fs, fs->dev.read(fs->dev.ctx, block, count, buf));
}

int senfs_dev_write_run(struct senfs *fs, uint64_t block, uint32_t count, const void *buf)
{
    return dev_result(fs, fs->dev.write(fs->dev.ctx, block, count, buf));
}

int senfs_dev_read(struct senfs *fs, uint64_t block, void *buf) { return senfs_dev_read_run(fs, block, 1, buf); }

int senfs_dev_write(struct senfs *fs, uint64_t block, const void *buf)
{
    return senfs_dev_write_run(fs, block, 1, buf);
}

int senfs_dev_flush(struct senfs *fs)
{
    return dev_result(fs, fs->dev.flush(fs->dev.ctx));
}

int senfs_error(const struct senfs *fs)
{
    return fs->sticky;
}

void senfs_save_release(struct senfs *fs)
{
    while (fs->save.undo) {
        struct senfs_undo *u = fs->save.undo;

        fs->save.undo = u->next;
        senfs_mfree(fs, u);
    }
    while (fs->save.dropped) {
        struct senfs_node *n = fs->save.dropped;

        fs->save.dropped = n->hnext;
        senfs_mfree(fs, n);
    }
    fs->save.active = false;
}

/* Keep, or put back, the last two entries of a range list: the ones a push may grow (alloc.c). */
static void last_two(struct senfs_rlist *l, struct senfs_range kept[2], bool restore)
{
    for (size_t i = 0; i < 2 && i < l->n; i++) {
        if (restore) l->v[l->n - 1 - i] = kept[i];
        else kept[i] = l->v[l->n - 1 - i];
    }
}

void senfs_save_begin(struct senfs *fs)
{
    senfs_save_release(fs);
    fs->op_id++;
    fs->save.active = true;
    fs->save.w = fs->w;
    fs->save.tx_changed = fs->tx_changed;
    fs->save.scan_pos = fs->scan_pos;
    fs->save.wrapped = fs->wrapped;
    fs->save.exhausted = fs->exhausted;
    memcpy(fs->save.buf, fs->buf, sizeof(fs->buf));
    fs->save.buf_head = fs->buf_head;
    fs->save.buf_count = fs->buf_count;
    fs->save.buf_blocks = fs->buf_blocks;
    fs->save.tx_alloc = fs->tx_alloc;
    fs->save.tx_freed = fs->tx_freed;
    fs->save.tx_free_items = fs->tx_free_items;
    fs->save.pend_seq = fs->pend_seq;
    fs->save.alog_n = fs->alloc_log.n;
    fs->save.alog_applied = fs->alloc_log.applied;
    last_two(&fs->alloc_log, fs->save.alog_last, false);
    fs->save.fq_n = fs->free_queue.n;
    fs->save.fq_applied = fs->free_queue.applied;
    last_two(&fs->free_queue, fs->save.fq_last, false);
}

int senfs_save_node(struct senfs *fs, struct senfs_node *n)
{
    struct senfs_undo *u;

    if (!fs->save.active || n->born == fs->op_id || n->saved == fs->op_id) return 0;
    u = senfs_malloc(fs, sizeof(*u));
    if (!u) return SENFS_ERR_NOMEM;
    u->addr = n->addr;
    memcpy(u->d, n->d, SENFS_BLOCK_SIZE);
    u->next = fs->save.undo;
    fs->save.undo = u;
    n->saved = fs->op_id;
    return 0;
}

void senfs_save_rollback(struct senfs *fs)
{
    if (!fs->save.active) return;
    /* Nodes the step created go; nodes it removed come back; nodes it changed get their content back. */
    senfs_cache_drop_born(fs, fs->op_id);
    while (fs->save.dropped) {
        struct senfs_node *n = fs->save.dropped;

        fs->save.dropped = n->hnext;
        senfs_cache_readd(fs, n);
    }
    while (fs->save.undo) {
        struct senfs_undo *u = fs->save.undo;
        struct senfs_node *n = senfs_cache_find(fs, u->addr);

        if (n) {
            memcpy(n->d, u->d, SENFS_BLOCK_SIZE);
            n->saved = 0;
        }
        fs->save.undo = u->next;
        senfs_mfree(fs, u);
    }
    fs->w = fs->save.w;
    fs->tx_changed = fs->save.tx_changed;
    fs->scan_pos = fs->save.scan_pos;
    fs->wrapped = fs->save.wrapped;
    fs->exhausted = fs->save.exhausted;
    memcpy(fs->buf, fs->save.buf, sizeof(fs->buf));
    fs->buf_head = fs->save.buf_head;
    fs->buf_count = fs->save.buf_count;
    fs->buf_blocks = fs->save.buf_blocks;
    fs->tx_alloc = fs->save.tx_alloc;
    fs->tx_freed = fs->save.tx_freed;
    fs->tx_free_items = fs->save.tx_free_items;
    fs->pend_seq = fs->save.pend_seq;
    fs->alloc_log.n = fs->save.alog_n;
    fs->alloc_log.applied = fs->save.alog_applied;
    last_two(&fs->alloc_log, fs->save.alog_last, true);
    fs->free_queue.n = fs->save.fq_n;
    fs->free_queue.applied = fs->save.fq_applied;
    last_two(&fs->free_queue, fs->save.fq_last, true);
    senfs_csum_forget(fs);
}

int senfs_tx_fail(struct senfs *fs, int r)
{
    if (!r) return 0;
    if (r == SENFS_ERR_CORRUPT) fs->corrupt_seen++;
    if (fs->save.active) senfs_save_rollback(fs);
    else senfs_give_up(fs, r == SENFS_ERR_CORRUPT ? SENFS_ERR_NEEDS_REPAIR : SENFS_ERR_IO);  /* nothing to return to */
    return r;
}
