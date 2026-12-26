/* SenFS grow: a volume takes in more of its device (docs/senfs-format.md section 2).
 *
 * The new blocks become free extents and the size in the superblock rises, in one commit: a power cut leaves
 * the volume with the old size or the new one. The middle superblock group stays where mkfs put it, so no
 * block has to move; the superblocks of a grown volume record where that is. */
#include "senfs_internal.h"

int senfs_grow(struct senfs *fs, uint64_t new_total_blocks)
{
    uint64_t old_total = fs->total_blocks;
    bool was_open = fs->tx_open, was_grown = fs->grown;
    int r = 0;

    if (fs->sticky) return fs->sticky;
    if (fs->read_only || fs->no_tx) return SENFS_ERR_ROFS;
    if (new_total_blocks == old_total) return 0;
    if (new_total_blocks < old_total || new_total_blocks > fs->dev.size(fs->dev.ctx)) return SENFS_ERR_INVAL;

    /* What is pending is committed on its own, so that a failed grow cannot take it along. */
    if (was_open) r = senfs_tx_commit(fs);
    if (r) return r;
    r = senfs_tx_begin(fs);
    if (r) return r;
    /* Releasing: the reserve is there for this, so a full volume can grow. */
    r = senfs_tx_reserve(fs, 2 * senfs_bt_cost(&fs->w.trees[SENFS_T_FREE]), 1, true);
    if (!r) {
        fs->total_blocks = new_total_blocks;
        fs->grown = true;
        r = senfs_alloc_grow(fs, old_total, new_total_blocks - old_total);
        if (!r) r = senfs_tx_commit(fs);
    }
    if (r) {
        if (fs->tx_open) senfs_tx_abort(fs);
        fs->total_blocks = old_total;
        fs->grown = was_grown;
    } else {
        fs->reserve_blocks = senfs_reserve_for(new_total_blocks);
    }
    /* Refused only when the volume has shut itself, which the result already says. */
    if (was_open) senfs_tx_begin(fs);
    return r;
}
