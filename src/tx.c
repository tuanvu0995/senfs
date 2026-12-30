/* SenFS transactions: begin, commit, abort, and the space reservation that makes "no space" an answer
 * given before an operation starts, never in the middle of one (design: docs/senfs-design.md sections
 * "Transactions" and "Space reservation").
 *
 * The working state `w` starts as a copy of the committed state `c`. A commit writes the dirty nodes,
 * flushes, writes the next superblock slot and flushes again; only then does `w` become `c`. Any failure
 * before that throws the working state away, which is all an abort is.
 *
 * A commit can happen inside senfs_tx_reserve(), and its `committed` hook may read the volume. Callers
 * therefore reserve before they load anything into the shared buffers (item_a, item_b, dbuf) and before
 * they hold a node. */
#include "senfs_internal.h"

/* Throw away everything that is not committed. */
static void rollback(struct senfs *fs)
{
    senfs_save_release(fs);
    senfs_cache_drop_dirty(fs);
    senfs_csum_forget(fs);
    senfs_wb_drop(fs);
    fs->w = fs->c;
    senfs_alloc_reset(fs, false);
    fs->tx_changed = false;
}

/* The volume can no longer be trusted to take changes: drop what is not committed, refuse everything that
 * changes from now on, and remember why (senfs_error). */
int senfs_give_up(struct senfs *fs, int why)
{
    if (!fs->sticky) fs->sticky = why;
    fs->delayed_blocks = fs->delayed_nodes = 0;       /* there is nothing left to place them in */
    fs->read_only = true;
    fs->tx_open = false;
    rollback(fs);
    fs->commit_failures++;
    return fs->sticky;
}

/* Upper bound on the blocks one commit allocates for the free-space tree, given that the transaction
 * allocated `a` blocks and released `f` ranges so far. Two bounds hold and the smaller is used:
 * b1, every node of the tree is copied once and the inserts split some; b2, each range that lands at an
 * arbitrary place costs a path, and the rest is appended or removed in key order. */
static uint64_t commit_need_with(const struct senfs *fs, uint64_t pending, uint64_t a, uint64_t f)
{
    const struct senfs_tree *ft = &fs->w.trees[SENFS_T_FREE];
    uint64_t h = ft->level + 2u, m = pending + f, w = m + f + a;
    uint64_t b1 = ft->nodes + ft->nodes / 8 + w / 16 + 3 * h + 8;
    uint64_t b2 = (2 * h + 3) * (2 * m + 6) + w / 8 + 8;

    return b1 < b2 ? b1 : b2;
}

static uint64_t commit_need(const struct senfs *fs, uint64_t a, uint64_t f)
{
    return commit_need_with(fs, fs->w.pending_items, a, f);
}

/* `force`: write a new generation even when nothing changed, to move pending extents towards free
 * (FORCE_PENDING: only if there are any; FORCE_ALWAYS: in any case). */
enum { FORCE_NO, FORCE_PENDING, FORCE_ALWAYS };

static int commit(struct senfs *fs, int force)
{
    static const int listed[] = { SENFS_T_FS, SENFS_T_TEST };
    struct senfs_tree *root = &fs->w.trees[SENFS_T_ROOT];
    uint64_t matured = 0, gen = fs->c.generation + 1;
    uint8_t ptr[SENFS_ROOT_PTR_SIZE];
    int r = 0;

    if (fs->sticky) return senfs_give_up(fs, fs->sticky);
    /* Data that the host still holds was written before what would be committed now. */
    if (senfs_delayed(fs) || fs->placing) return SENFS_ERR_AGAIN;
    if (!fs->tx_changed && force != FORCE_ALWAYS && !(force == FORCE_PENDING && fs->w.pending_items)) return 0;

    /* 0. What the write buffer holds: the metadata about to be committed points at it. A failed write has
     * shut the volume; without memory the transaction stays as it is. */
    r = senfs_wb_close(fs, 0);
    if (r) {
        if (!fs->sticky) fs->commit_failures++;
        return r;
    }

    /* 1. Bring the trees up to date. This changes nodes only in memory, under a savepoint of its own: if
     * it fails (no memory, a tree node that cannot be read) the transaction is as it was and the commit
     * can be tried again. Damage found here leaves no way to commit at all. */
    senfs_save_begin(fs);
    if (fs->w.next_ino != fs->c.next_ino) {
        static const struct senfs_key info = { 0, SENFS_ITEM_INFO, 0 };
        uint8_t val[SENFS_INFO_SIZE] = { 0 };

        senfs_put64(val, fs->w.next_ino);
        r = senfs_bt_put(fs, senfs_ft(fs), &info, val, sizeof(val));
    }
    for (size_t i = 0; !r && i < sizeof(listed) / sizeof(listed[0]); i++) {
        struct senfs_tree *t = &fs->w.trees[listed[i]];
        struct senfs_key key = { t->id, SENFS_ITEM_ROOT, 0 };

        if (!t->exists || !t->root_dirty) continue;
        senfs_rootptr_put(ptr, t);
        r = senfs_bt_put(fs, root, &key, ptr, sizeof(ptr));
        t->root_dirty = false;
    }
    if (!r) r = senfs_alloc_commit(fs, &matured);
    if (r) {
        senfs_save_rollback(fs);
        if (fs->sticky) return senfs_give_up(fs, fs->sticky);
        if (r == SENFS_ERR_CORRUPT) return senfs_give_up(fs, SENFS_ERR_NEEDS_REPAIR);
        /* A replay over its limit would do the same again. Without memory a later try may do better; a few in a
         * row and the volume stops taking changes, so that nothing piles up that can never be written. */
        if (r == SENFS_ERR_OVERFLOW) return senfs_give_up(fs, r);
        if (r == SENFS_ERR_NOMEM && ++fs->nomem_streak >= SENFS_NOMEM_COMMITS) return senfs_give_up(fs, r);
        fs->commit_failures++;
        return r;
    }
    fs->w.generation = gen;
    fs->w.free_blocks = fs->c.free_blocks + fs->tx_freed - fs->tx_alloc + fs->tx_added;
    fs->w.ready_blocks = fs->c.ready_blocks + matured - fs->tx_alloc + fs->tx_added;
    for (int i = 0; i < SENFS_T_COUNT; i++) fs->w.trees[i].root_dirty = false;

    /* 2. Write: the nodes, a flush, the superblock, a flush. A failure here leaves the device with the old
     * generation or the new one, and blocks of the new one half written: nothing more is changed until the
     * volume is mounted again. */
    r = senfs_cache_write_dirty(fs);
    if (!r) r = senfs_dev_flush(fs);
    if (!r) {
        senfs_sb_encode(fs->scratch, &fs->w, fs->total_blocks, fs->grown ? fs->middle : 0, fs->uuid, fs->label);
        r = senfs_dev_write(fs, senfs_slot_block(fs->middle, (int)(gen % SENFS_SB_SLOTS)), fs->scratch);
    }
    if (!r) r = senfs_dev_flush(fs);
    if (r) return senfs_give_up(fs, SENFS_ERR_IO);

    senfs_save_release(fs);
    senfs_cache_mark_clean(fs);
    fs->nomem_streak = 0;
    fs->c = fs->w;
    senfs_alloc_reset(fs, true);
    fs->tx_changed = false;
    fs->commits++;
    if (fs->committed) fs->committed(fs->committed_ctx, fs->c.generation);
    return 0;
}

int senfs_tx_begin(struct senfs *fs)
{
    if (fs->sticky) return fs->sticky;
    if (fs->read_only || fs->no_tx) return SENFS_ERR_ROFS;
    if (fs->tx_open) return SENFS_ERR_BUSY;
    fs->tx_open = true;
    return 0;
}

/* On success the transaction is closed. After a failure that left the changes in place (no memory, a
 * node that could not be read) it stays open, to be committed again or aborted. */
int senfs_tx_commit(struct senfs *fs)
{
    int r;

    if (!fs->tx_open) return fs->sticky ? fs->sticky : SENFS_ERR_INVAL;
    r = commit(fs, FORCE_NO);
    if (!r) {
        senfs_save_release(fs);
        fs->tx_open = false;
    }
    return r;
}

int senfs_tx_rewrite(struct senfs *fs)
{
    return fs->tx_open ? commit(fs, FORCE_ALWAYS) : SENFS_ERR_INVAL;
}

int senfs_tx_abort(struct senfs *fs)
{
    if (!fs->tx_open) return SENFS_ERR_INVAL;
    fs->tx_open = false;
    rollback(fs);
    return 0;
}

/* The reservation for a transaction that so far allocated `a` blocks and released `f` ranges. */
static uint64_t want_for(const struct senfs *fs, uint64_t need, uint64_t frees, bool releasing, uint64_t a,
                         uint64_t f)
{
    return need + 2 * senfs_bt_cost(&fs->w.trees[SENFS_T_ROOT]) + 3 * commit_need(fs, a + need, f + frees + senfs_wb_open(fs)) +
           (releasing ? 0 : fs->reserve_blocks);
}

/* What senfs_tx_reserve() asks to be allocatable before it admits a step (design: "Space reservation"). */
uint64_t senfs_tx_want(const struct senfs *fs, uint64_t need, uint64_t frees, bool releasing)
{
    return want_for(fs, need, frees, releasing, fs->tx_alloc, fs->tx_free_items);
}

/* Blocks that the commits of the reservation release themselves and cannot get back in time. */
#define SENFS_COMMIT_CHURN 16u

/* What is free, pending included since a reservation commits to get it back, less what a write of one block is
 * asked to leave: the delete reserve and the bound on the commits, as it is once nothing waits, with the trees
 * a write changes one level higher than now (3 paths in the file tree and 2 in the checksum tree, 2 blocks a
 * level each): filling the space can make them grow. The rest of the data's metadata (checksums, extent items,
 * tree nodes) is under a 256th in large files; many small files need much more and get less than this. */
uint64_t senfs_tx_avail(const struct senfs *fs)
{
    uint64_t need = senfs_fs_need(fs, 3, 3, 0, 1) + 3 * 2 + (senfs_has_csum(fs) ? 2 * 2 : 0), held = senfs_delayed(fs);
    uint64_t kept = need - 1 + 2 * senfs_bt_cost(&fs->w.trees[SENFS_T_ROOT]) +
                    3 * commit_need_with(fs, 0, need, need + fs->wb_n) + fs->reserve_blocks + SENFS_COMMIT_CHURN + fs->tx_alloc;

    if (fs->c.free_blocks <= kept) return 0;
    kept = fs->c.free_blocks - kept;
    kept -= kept / 256;
    return kept > held ? kept - held : 0;
}

/* The allocatable blocks that must be there for `total` delayed blocks to be placed later without a commit:
 * twice their number, two of the largest write steps, and what commits need once all has been allocated. */
static uint64_t delayed_want(const struct senfs *fs, uint64_t total)
{
    uint64_t step = senfs_fs_need(fs, 3, 6, 2, SENFS_STEP_BLOCKS);

    return want_for(fs, step, step, false, fs->tx_alloc + total, fs->tx_free_items + total) + step + 2 * total;
}

int senfs_delayed_reserve(struct senfs *fs, uint64_t blocks, uint64_t nodes)
{
    if (fs->sticky) return fs->sticky;
    if (fs->read_only) return SENFS_ERR_ROFS;
    if (!fs->tx_open) return SENFS_ERR_INVAL;
    if (blocks > fs->total_blocks || nodes > fs->total_blocks) return SENFS_ERR_NOSPC;
    /* Only what is allocatable now counts: placing cannot commit to get pending blocks back. */
    if (fs->c.ready_blocks - fs->tx_alloc < delayed_want(fs, senfs_delayed(fs) + blocks + nodes)) {
        return SENFS_ERR_NOSPC;
    }
    fs->delayed_blocks += blocks;
    fs->delayed_nodes += nodes;
    return 0;
}

void senfs_delayed_release(struct senfs *fs, uint64_t blocks, uint64_t nodes)
{
    fs->delayed_blocks -= blocks < fs->delayed_blocks ? blocks : fs->delayed_blocks;
    fs->delayed_nodes -= nodes < fs->delayed_nodes ? nodes : fs->delayed_nodes;
}

int senfs_tx_reserve(struct senfs *fs, uint64_t need, uint64_t frees, bool releasing)
{
    int r;

    if (fs->sticky) return fs->sticky;
    if (fs->read_only) return SENFS_ERR_ROFS;
    if (!fs->tx_open) return SENFS_ERR_INVAL;
    /* Placing delayed data never commits: its nodes may pass the cap, and the host commits afterwards. */
    if (fs->dirty_nodes >= fs->dirty_max && !fs->placing) {
        r = commit(fs, FORCE_NO);
        if (r) return r;
        fs->early_commits++;
    }
    /* Two things a commit can give back before "no space" is the answer. Released blocks become allocatable
     * SENFS_REUSE_DELAY commits later, so commit until they have come back. And the bound on a commit grows
     * with what the transaction has allocated and released, so committing a large one lowers what is asked.
     * Neither is tried when the volume would still be short afterwards: a full volume does not keep
     * committing. */
    for (int attempt = 0;; attempt++) {
        uint64_t avail = fs->c.ready_blocks - fs->tx_alloc;
        /* What delayed writes are promised stays untouched, except by those writes. A call that releases space
         * is told to have them placed first too, and after that is never refused. */
        uint64_t held = fs->placing || !senfs_delayed(fs) ? 0 : delayed_want(fs, senfs_delayed(fs));
        uint64_t want = senfs_tx_want(fs, need, frees, releasing) + held;
        uint64_t pending = fs->c.free_blocks - fs->c.ready_blocks + fs->tx_freed;
        uint64_t light = want_for(fs, need, frees, releasing, 0, 0);             /* just after a commit */
        int force = FORCE_PENDING;

        if (avail >= want) break;
        /* Slots hold room in advance and closing them changes what is asked: first that, then look again. */
        if (senfs_wb_open(fs)) {
            r = senfs_wb_close(fs, 0);
            if (r) return r;
            attempt--;
            continue;
        }
        if (senfs_delayed(fs) || fs->placing) return SENFS_ERR_AGAIN;
        /* The same or more was refused at this generation and nothing has changed since. */
        if (!fs->tx_changed && fs->c.generation == fs->refused_generation && want >= fs->refused_want) {
            return SENFS_ERR_NOSPC;
        }
        if (avail + pending < want) {
            if (light >= want || avail + pending < light) return SENFS_ERR_NOSPC;
            force = FORCE_NO;
        }
        if (attempt > (int)SENFS_REUSE_DELAY + 1) {
            fs->refused_generation = fs->c.generation;
            fs->refused_want = want;
            return SENFS_ERR_NOSPC;
        }
        r = commit(fs, force);
        if (r) return r;
        fs->early_commits++;
    }
    senfs_save_begin(fs);                                    /* the step that follows can be undone */
    return 0;
}
