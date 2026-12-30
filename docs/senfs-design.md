# SenFS design

SenFS is the copy-on-write file system of SenOS. This document explains how it works and why;
the exact bytes on disk are in [senfs-format.md](senfs-format.md).

**Status.** A young project: see the [README](../README.md) for what works and what does not. What exists is the
library, built and tested on the build machine: the storage core, the file layer on top of it (inodes,
directories, file data, clones, extended attributes), checksums for file data with scrub, and a narrow repair,
in `src/` and `include/`, with the `senfs` tool in `tool/` and tests in `tests/`. The kernel driver that mounts
it is part of SenOS, not of this repository, and is written against [senfs-driver.md](senfs-driver.md).
Everything in section 15 is **Planned**. The long random, crash and fault runs listed in section 14 are
recommended before a release.

## 1. Goals

- A copy of a file costs no space: two files share blocks until one of them is changed.
- A power cut at any moment leaves a volume that mounts without repair or log replay.
- Damage is detected, not returned as data: every tree node carries a checksum, its own address and its
  generation.
- Bounded memory and no surprises when the disk is full: "no space" is answered before an operation starts,
  and deleting always works.
- Small code with no dependencies, the same source for the host tools and, later, the kernel.

## 2. The idea in one page

The volume is a set of B+trees whose nodes are 4 KiB blocks. Nothing that is in use is ever overwritten. To
change a leaf, the leaf and every node on the path up to the root are written to free blocks; the old blocks
stay as they were. A **superblock** records the roots. Writing a new superblock is therefore the single
moment at which the volume moves from one consistent state, a **generation**, to the next:

1. write all new nodes to free blocks, 2. flush, 3. write the superblock of the new generation, 4. flush.

A power cut before step 3 completes leaves the old superblock and all blocks it refers to untouched. There is
nothing to replay.

Superblocks are written round-robin into 8 slots, 4 near the start of the device and 4 in the middle,
alternating between the two groups, so the last 8 generations each have a superblock and no single damaged
area takes them all. Mount takes the newest slot whose checksum is good and whose tree roots verify.

Blocks released by a generation are not reused at once. They wait as *pending extents* for three commits
(section 6). At any moment the newest generation and the three before it are complete on disk, so a mount
can fall back when the newest state is damaged.

## 3. Trees

| Tree | Holds | State |
|---|---|---|
| Root tree | the roots of the trees that are not in the superblock | built |
| Free-space tree | free extents and pending extents | built |
| Shared tree | extents with a reference count of 2 or more | built |
| Test tree | keys and values of the key-value test interface | built |
| File tree | inodes, directory entries, back references, extent items, xattrs, orphans | built (section 9) |
| Checksum tree | one checksum per data block | built (section 10) |

One generic B+tree implementation (`btree.c`) serves all of them. Keys are `(object, type, offset)`; leaves
are slotted pages with values of 0 to 995 bytes.

**Changes are top-down and single-pass.** The path is copied as it is walked. Insert splits a full internal
node before entering it; delete merges or refills an internal node that is at its minimum before entering
it. When the leaf is reached its parent always has room for one more entry (insert) or one to spare
(delete), so no change climbs back up. Leaves are balanced by used bytes: an item is at most a quarter of a
leaf, a split puts half of the bytes on each side, and a leaf that drops below a quarter after a delete is
merged with a sibling or evened out with it. This keeps the shape rules of the format (every leaf at least a
quarter full, every internal node at least 49 of 99 entries), which the space reservation relies on.

A parent stores for each child its address and its generation. Reading a child verifies checksum, address,
generation, tree id and level. A block that was never written (lost write) has the wrong generation, a block
written to the wrong place has the wrong address, and a stale node of another tree has the wrong tree id.

Storing a value (`senfs_bt_put`, for a key that may or may not exist) is one walk that copies the path and
changes the leaf in place: a new item is inserted, a value of another length moves the values below it. Only
when the leaf has no room for what is added, or a shorter value would leave it under its minimum fill, is
it a delete and an insert, which split or refill on their way down. Leaves are searched by comparing the
stored keys as they lie; splitting or merging a leaf copies each item once.

Keys that only grow (new inodes, pending extents, checksums of data allocated front to back) would leave
every leaf half empty if a full leaf were always split in the middle. An item that goes behind everything in
the last leaf of a tree therefore starts a new leaf and leaves the old one full, and the last leaf is exempt
from the minimum fill and is not refilled from its neighbour when a delete empties it partly.

## 4. Node cache

`cache.c` keeps nodes in memory, found by block address. Clean nodes sit on an LRU list and are evicted when
the cache is above its target (default 32 MiB, `cache_bytes` at mount, minimum 64 nodes). Nodes changed by
the open transaction are dirty; they exist only in memory until the commit and are never evicted. The dirty
cap (default 16 MiB, `dirty_bytes`) bounds them: an operation that starts above the cap commits first.

The library is single-threaded, so there is no pinning. A node obtained during an operation stays valid until
the next operation starts; eviction skips nodes used by the current operation. Memory is therefore bounded by
the cache target, plus the dirty cap, plus what one operation and one commit touch.

## 5. Allocation

Inside a transaction the free-space tree is not changed at all:

- **Allocating.** The allocator walks the free extents once per transaction, from where the last transaction
  stopped, round the device and back to that point. It reads a few extents ahead into a buffer of 64 ranges
  and hands out file data from the front of the first of them and tree nodes from its end, one block at a
  time. The nodes that every commit writes then do not land between the data of a file that is being written,
  which stays one run (100 MiB appended over 40 commits: 40 runs before, 1 now), and the two meet without a
  gap when the range is used up. Everything behind the cursor is allocated, so no extra structure is needed
  to remember what was taken. What was handed out is appended to an in-memory *allocation log*.
- **Releasing.** Released ranges are appended to an in-memory *free queue*.

At commit, `senfs_alloc_commit()` replays both lists into the free-space tree: allocated ranges are removed
from the free extents, released ranges are inserted as pending extents. Changing the tree copies tree nodes,
which allocates and releases more blocks; these go to the same two lists, and the replay loops until both are
empty.

**Why a commit's replay ends.** An entry of the two lists comes from three things. A node that existed before
the transaction is copied when it is first changed: at most once, so these add at most two entries per node of
the tree. A full node splits and takes a block. Two nodes are merged and give one back. The first kind is bounded
by the tree; the other two are paid for only if a split or a merge cannot be undone by the next change:

* *Leaves.* A leaf is filled again from a neighbour when it holds less than a quarter. A split leaves about half
  in each, so at least a quarter of a leaf has to be deleted before either is merged. A merge may make a full
  leaf that the next insert splits, once; the halves then need that quarter deleted again. The last leaf, under
  the appending rule, is only merged when it is empty.
* *Internal nodes.* A split gives 49 and 50 entries. A merge is made only when the result has at most 98, one
  below full; otherwise an entry moves over from the neighbour, which touches no block. After a split both halves
  cannot be merged until the larger one has lost a child, and after a merge the node splits only when it has
  gained one. So each turn needs a leaf to be split or merged in between, which the rule above pays for with many
  items. (A wider gap is not possible: a node other than the root holds at least 49 entries, so two neighbours
  always have 98 or more.)

So new entries are far fewer than the entries replayed, and the lists stop growing. Before this rule a merge into
a full node was allowed: a split and a merge undid each other for as long as the replay went on, and each turn
fed it. As a guard the replay stops with `SENFS_ERR_OVERFLOW` after four times the entries it started with and
eight times the nodes of the free-space tree (plus 1024), which leaves the volume as it was committed and takes
no more changes. A commit that fails for memory is rolled back and can be tried again; after four in a row the
volume takes no more changes (`SENFS_ERR_NOMEM`).

Two rules keep this safe:

- A tree operation calls `senfs_alloc_prefetch()` before it touches a node, with its worst case
  (`2 * level + 4` blocks). After that it takes blocks only from the buffer. The free-space tree is never
  read while it is half changed, and a tree operation cannot run out of blocks half-way.
- When a free extent is cut, the remaining part on the right is inserted before the original item shrinks, so
  a scan never sees less free space than exists.

## 6. The reuse rule

The transaction that produces generation `N` records what it releases as pending extents of generation `N`.
The commit of generation `T` turns the pending extents of generation `T - 3` and older into free extents.
Pending extents are keyed `(generation, sequence)`, so the oldest ones are at the front and are removed in
order; new ones are appended.

Consequences: a block released in `N` is first writable during the commit of `N + 3` and for ordinary
allocation in `N + 4`. While generation `T` is being written, `T - 1`, `T - 2` and `T - 3` are intact.

This is one generation later than the original plan ("reusable once `N + 2` is committed"). The reason:
pending extents become free extents *during* a commit, and that commit allocates blocks for its own tree
nodes. With a delay of 2 those nodes could land on blocks that generation `T - 3` still needs, while the
state three back was supposed to survive. A delay of 3 needs no special case and costs one more generation of
waiting for released space.

A commit with nothing to commit writes nothing, so an idle volume is quiet; pending extents then simply wait
for the next real commit. When an operation is short of space and the pending blocks would cover the
shortfall, it commits up to five times to bring them back (section 8).

## 7. Reference counts

A block is free, pending, or referenced. Its reference count is the number of tree nodes and extent items
that point at it. The shared tree lists only extents with a count of 2 or more; an allocated block that is
not listed has exactly one reference. Most blocks are never shared, so most blocks cost nothing here.

`senfs_ref_inc()` adds a reference to every block of a range (an unlisted range becomes a shared extent with
count 2) and `senfs_ref_dec()` drops one (count 2 goes back to unlisted; an unlisted range is released).
Items are split where a range covers only part of one and merged again when neighbours end up with the same
count.

Tree nodes always have one reference today: there are no snapshots, so the copy-on-write of a node simply
releases the old block. Snapshots (**Planned**) will share whole subtrees and need the count of a node
to be looked up before it is released.

## 8. Transactions and space reservation

One transaction is open at a time: `senfs_tx_begin`, operations, `senfs_tx_commit` or `senfs_tx_abort`.

- **Operations are atomic.** Each operation of the interface first reserves its worst case
  (`senfs_tx_reserve`) and is refused with `SENFS_ERR_NOSPC` before it changes anything if that cannot be
  guaranteed.
- **Early commits.** An operation, or a later step of a long one, that starts above the dirty cap, or that
  would be refused for space and can be admitted after a commit, commits first. A transaction is therefore
  the unit of durability, not of rollback: `senfs_tx_abort` returns the volume to the last committed
  generation, which may be newer than the one at `senfs_tx_begin`. Early commits happen only between steps,
  where every tree is consistent.
- **Failures stay small.** Many operations share one uncommitted transaction, and each has already
  reported success, so one that fails must not take the others with it. `senfs_tx_reserve` takes a
  **savepoint** before every atomic step: a copy of the working state (tree roots, counters) and of the
  allocator's position. From then on a dirty node is copied aside before the step changes it, nodes the step
  creates are marked, and dirty nodes it removes are kept. If the step fails (a tree node cannot be read or
  fails verification, the allocator hook returns NULL) all of that is put back, which needs neither memory
  nor the device, and the call returns its error. A commit prepares its own tree changes under a savepoint
  too: if that fails, the transaction is as it was and can be committed again.
- **Sticky errors.** Three things cannot be undone, and then the volume stops taking changes until it is
  mounted again, `senfs_error` says why, and what was not committed is lost: a write or flush that fails
  during a commit, or a write of the write buffer (`SENFS_ERR_IO`; the device may hold the old generation or the new one, both complete,
  and blocks of the new one half written), a device that reports it is gone (`SENFS_ERR_NODEV`), and
  allocation metadata found damaged by a commit (`SENFS_ERR_NEEDS_REPAIR`). Reads keep working.

**What a reservation checks.** `avail` is the number of allocatable blocks not yet taken by the transaction.
An operation that may allocate `need` blocks is admitted when

```
avail >= need + 2 * cost(root tree) + 3 * commit_need + reserve      (reserve is 0 for operations that release)
```

`commit_need` bounds what one commit allocates for the free-space tree, as the smaller of two bounds: every
node of that tree copied once plus splits, or one path per range that lands at an arbitrary place plus the
in-order work. It is taken three times because the commits that follow must be able to turn pending extents
into free ones even if nothing else is free. The numbers are in `tx.c`.

**Delete reserve.** 1% of the volume, at least 8 MiB (or an eighth of the volume if that is less) and at
most 256 MiB, is kept back from operations that consume space. Operations that release space may use it,
which is why a delete does not fail on a full volume. One deletion step and the commits behind it need
about 1 MiB whatever the size of the volume, so the reserve is never below that, except that it is never
more than a third of the volume: volumes of a few MiB give up a large share to it, and on the smallest ones
a delete can still be refused.

**Estimates of the file layer.** A step of the file layer names how many tree operations it makes and on
how many different places of each tree they fall (the items of one inode, or the checksums and reference
counts of one run of blocks, are neighbours). A place costs one copied path with a split or a pulled-in
sibling at every level; each further operation costs at most one more block.

On a volume of a few MiB the reserve and the three commits dominate. On 4 MiB (1024 blocks) the reserve is
256 blocks and a put of a few hundred bytes asks for about 94 more, so it is refused while about a third of
the volume is still free; `test_crash` holds such refusals to exactly this limit.

**Available.** `senfs_info.avail_blocks` is the file data that writes can still take after a commit, never
more: what is free (pending blocks included, a reservation commits to get them back), less the delete reserve,
the commit bound of a one-block write with the file and checksum trees a level higher than they are (filling
the space can make them grow) and 16 blocks that commits release themselves, less a 256th for the
data's own metadata. `free_blocks` includes all of that and is not what a program can use. On a full volume
`avail_blocks` is 0 while `free_blocks` is the reserve and about half a MiB. Many small files need more
metadata than the 256th: on 4 MiB and 128 MiB, 4 KiB files got 93 % of the figure an empty volume reported.

**Before "no space".** The commit bound also grows with what the open transaction has allocated (three times
a sixteenth of it). So a reservation that fails first asks what a commit would give back: pending blocks
(`SENFS_REUSE_DELAY` commits later), and the weight of the transaction. If the volume would then have room, it
commits and tries again; if not, it refuses at once. After a refusal that commits did not cure, the same or a
larger request is refused without committing until something changes. What stays unusable on a disk is the
reserve and about half a MiB (128 MiB: 8.5 MiB; 2 GiB: 21 MiB), and a caller that keeps writing to a full
volume causes no commits.

The reservation is deliberately generous; the tests assert that no operation and no commit ever runs out of
space after a reservation was granted. If the bound were ever wrong, the effect is a failed commit and a
rollback to the last generation, not a damaged volume.

**Delayed writes.** A host may keep written data in its own memory and place it later
(`senfs_delayed_reserve`, `senfs_write_delayed`), and "no space" is still the answer at the time of the
write. A reservation names data blocks, also for overwrites, and an estimate of the tree nodes placing them
dirties. It is granted only while what can be allocated now covers twice the held amount, two of the largest
write steps and what commits need once all of it is allocated: blocks that wait for the reuse rule do not
count, because placing may not commit. Every other reservation keeps that much free, whether it takes or
releases space, and placing alone may use it.

While anything is held the library does not commit: what would be committed is newer than the data the host
still holds. A call that needs a commit, and `senfs_tx_commit`, `senfs_sync` and `senfs_grow`, answer
`SENFS_ERR_AGAIN`; a call of one step has then changed nothing, a call of several may have completed some and
finishes when repeated. The host writes out everything, commits and repeats. `senfs_write_delayed` never
commits and is not stopped by the dirty cap, so the cap can be passed by the nodes of what is placed. Nothing
of this changes the format, and with nothing reserved the library behaves as without it.

## 9. Files

The file layer stores everything in the file tree, keyed by inode number
([senfs-format.md section 6](senfs-format.md#6-file-tree)). The library is handle-less: every call names an
inode by number. It stores owner, group and mode but never checks permissions; that is the job of the layer
above (the VFS). There are no access control lists.

**Names.** A directory entry is found by the 64-bit FNV-1a hash of its name; names with the same hash share
one item and are told apart by comparing the name. Each entry carries a small tag, which is what makes a
directory listing stable: the cursor is `(hash, tag)`, so entries that stay are returned exactly once while
others come and go. Every entry has a back reference `(inode, parent)` holding the name; it gives a
directory its parent (`..`) and lets the checker verify link counts from both sides. Rename is one atomic
operation including the replacement of an existing target; a directory may not move into its own subtree
(checked by walking up from the new parent) and only replaces an empty directory.

**Data.** A file's data is described by extent items `(inode, file block) -> (device block, length)`;
anything not covered is a hole. A write never touches a block in use: it allocates new blocks, writes the
data to them at once, and replaces the extent items in the same transaction. The commit flushes before it
writes the superblock, so committed metadata never points at unwritten data, and after a crash a file holds
either the old or the new content of each committed step. Data that lands right behind the file's last
extent, in the file and on the device, makes that extent item longer instead of adding one, so a file written
front to back has one item for every run of blocks the device gave it, whatever the size of the writes. A
write that covers part of a block reads the old
block and writes the merged block to a new place. The old device blocks lose one reference: they are released
if that was the last one. `senfs_sync` (fsync) is a commit.

**Clones.** A clone adds extent items to the destination that point at the source's device
blocks and raises their reference count in the shared tree; no data is copied or read. Counts are kept per
block range, not per extent, so after part of a shared extent is overwritten only the blocks still used by
someone stay allocated. A clone has its own inode: owner, mode, times and later changes are independent.
`senfs_exclusive_bytes` reports how much of a file no other reference shares.

**Steps, and what a power loss leaves.** A large write, truncate, range clone or deletion is cut into steps.
One step changes the mapping of a run of file blocks that was a single hole or part of a single extent with
at most two runs of equal reference count, and at most 64 blocks (an extent may be much longer than that: it
is then cut, shared or released 64 blocks a step). That bounds its cost, so each step is
reserved and atomic, and each leaves the inode consistent. The library may commit between two steps (when
the dirty cap is reached or to recover space), so these operations are not atomic as a whole:

| Interrupted operation | What is on disk after a power loss |
|---|---|
| `senfs_write` | the old file with a prefix of the new data: the first whole steps of the write, never part of a step; the size covers what was written |
| `senfs_clone_range` | the destination with a prefix of the range cloned and the rest as it was |
| truncate to a smaller size | the new size is already in force and the tail of its last block is zero; extents beyond it that were not removed yet are invisible. `senfs_recover` removes them, and so does any operation that makes the file longer before it does so, also after a truncate that failed without a crash: the grown part always reads as zeros |
| unlink, rmdir, rename over a file | the name change is complete; an inode that lost its last name is invisible and its remaining blocks are released by `senfs_recover` |
| `senfs_clone_file` | **all or nothing**: the name holds the complete copy or is as it was before |

Everything that was committed before the operation began is unaffected in every case, and a state that was
committed is never lost.

**Whole-file clone.** `senfs_clone_file` builds the copy on an inode that has no name and is held by an
orphan item, clones the data into it in the usual steps, and adds the directory entry in one last atomic
step, replacing a file that already has the name the way rename does (that file's inode goes away; the copy
is a new inode). A crash before the last step leaves an orphan that recovery deletes, and a refusal for space
deletes it at once. `test_crash` cuts such clones at commits in their middle and finds every name whole or
absent.

**Orphans.** An inode that loses its last name keeps its items and gets an orphan item in the same step;
`senfs_reap` then deletes it piece by piece, the inode and the orphan item last, a symlink's target together
with them (the checker accepts no symlink inode without one). A shrinking truncate sets
the new size and adds an orphan item first, then removes extents. After a crash `senfs_recover` finishes
both kinds. With `SENFS_KEEP_OPEN` an unlinked file stays usable by number until it is reaped, which is how
a VFS keeps an open, deleted file alive.

**Space.** Operations that consume space are refused up front when their worst case does not fit above the
delete reserve; this includes an overwrite of a shared range, which needs new blocks. Operations that
release space (unlink, rmdir, truncate, removing an attribute) may use the reserve. On very small volumes
the worst-case estimates are large compared to the volume: an overwrite of one block wants on the order of
a hundred blocks free although it uses a handful.

**Limits.** Names up to 255 bytes; symlink targets up to 995 bytes; an extended attribute's name plus value
up to 992 bytes; the names that share one hash must fit in one item of 995 bytes (three names of 255 bytes;
otherwise the operation is refused with `SENFS_ERR_OVERFLOW`, which a 64-bit hash makes a theoretical case);
all names of one inode inside one directory must fit in one item (`SENFS_ERR_MLINK`); files up to
2^63 - 4096 bytes; timestamps are signed 64-bit nanoseconds. File data is not cached by the library; the only
data it holds back is in the write buffer.

### Write buffer

Without it every write goes to the device while the call runs, into newly allocated blocks: a program that
appends 1 KiB at a time makes the library read and write each block four times, each time at a new place,
and the file ends up in one piece per block. With `wbuf_bytes` in the mount options (`wbuf.c`) small
appends are joined in memory and leave as one write per run of blocks.

**Slots.** The memory is at most four slots, taken at mount; if it cannot be had, the volume is mounted
without the buffer. A slot is a run of contiguous device blocks, allocated by the open transaction, for the
end of one file. The blocks that hold data are mapped into the file at once, with extent item, size and
checksum items like any written data; only their content is still in memory and their checksums are
placeholders. The rest of the run is allocated and not mapped: room for what comes next. A file's first run
is what the write needs, each following one twice the last, up to the slot; so a small file takes no more
than it needs, and files appended in turns still get long runs. A run that begins where the file's last
extent ends is joined to that extent: the slot then makes that item longer, and is closed before anything
else cuts the item. Nothing in the format changes.

**What is buffered.** A write shorter than a slot, where it appends to the file (it starts beyond the last
block the file reaches) or changes blocks that are still in a slot. No committed state refers to a slot's
blocks, so they may be written at any time and again. Everything else is written the ordinary way; of a
write that begins in a block already on the device, the rest is buffered.

**A block that is on the device.** A write of part of such a block is an ordinary step in everything but the
device write: the block gets its new place, extent and checksum items, with the same reservation, and its
content (the old block, read and verified, with the new bytes) stays in a slot of one block. Writes to it
that follow, until the slot is closed, change memory only: a record written again and again, the header of a
file that grows, reaches the device once per commit. Blocks written in turns gain as long as there are no
more of them than slots; random writes over many blocks gain nothing here.

**Flush and close.** A flush writes the changed blocks of a slot and sets their checksums. It allocates
nothing: space, extent, checksum and free-space entries were all reserved by the write that put the data
there, so "no space" is the write's answer and a flush cannot fail for it. A close flushes, releases the
unmapped blocks and frees the slot. Both happen only between atomic steps, never inside one, and end the
savepoint, so a later operation that fails does not undo them.

| When | What happens |
|---|---|
| any commit: `senfs_sync`, `senfs_tx_commit`, `senfs_grow`, the library's own early commits | every slot is closed first, so committed metadata never points at unwritten data and the order of operations after a power cut is as without the buffer |
| `senfs_read` of the file | its slots are flushed, then read from the device; they stay |
| `senfs_setattr` with a size (truncate), `senfs_reap` and whatever deletes through it, `senfs_recover`, `senfs_clone_range` and `senfs_clone_file` (source and destination), a `senfs_write` of a slot's length or more | the file's slots are closed first: its blocks are about to be released, shared or replaced |
| a reservation that does not fit | every slot is closed, then the reservation is tried again, then the answer is `SENFS_ERR_NOSPC` |
| all four slots in use and another run wanted | the one unused longest is closed |
| `senfs_tx_abort`, a volume that shuts itself | slots are forgotten with the rest of the transaction |

A commit cannot recurse into itself through a close: a close allocates no block and dirties no node that is
not dirty already (the checksum items are changed in place, `senfs_bt_poke`), so it asks for no commit. It
can need a little memory to record the released blocks; without it the commit fails with `SENFS_ERR_NOMEM`
before writing and can be tried again. `senfs_getattr`, the directory calls and the extended attributes see
the newest state without any of this. Scrub and check read the committed state only.

**Errors.** A write that was buffered has reported success before its data reached the device, as a write
on Linux does. If the flush fails, the volume takes no more changes (`SENFS_ERR_IO`, as for a failed
commit): reads show the last commit, and `senfs_sync` and every later change report the error.

**What it gains**, counted by `make bench-write` (a file written front to back with a commit about every 5 s
of data; the speeds are estimates from the counts, for a USB stick):

| 100 MiB written in pieces of | write commands | pieces of the file | estimate |
|---|---|---|---|
| 1 KiB, no buffer | 104,055 (and 76,800 reads) | 25,600 | 0.6 MB/s |
| 1 KiB, 512 KiB buffer | 1,367 | 120 | 11.8 MB/s |
| 4 KiB, no buffer | 25,990 | 331 | 2.9 MB/s |
| 4 KiB, 512 KiB buffer | 941 | 52 | 13.0 MB/s |

Small writes at random places gain nothing.

## 10. Checksums and scrub

A volume made by `mkfs` has the feature `DATA_CSUM` unless `--no-checksums` (`no_data_csum`) asks otherwise.
Every data block then has a CRC32C in the checksum tree
([senfs-format.md section 6.8](senfs-format.md#68-data-checksums)), keyed by **device** block:

- The step that writes data computes the checksums while it writes and stores them in the same transaction
  as the extent item, so a committed extent always has its checksums.
- Clones share blocks and therefore checksums; nothing is written for a clone. A block loses its checksum in
  the step that releases its last reference.
- Every read verifies each block it returns, also the read of an old block that a partial write merges into
  a new one and the tail block a truncate rewrites (otherwise damage would be carried into a block with a
  fresh checksum). A mismatch, or a missing checksum, makes the call fail with `SENFS_ERR_IO`; the
  `data_error` hook of the mount options is told the inode, the byte offset and the device block. Wrong data
  is never returned.
- Holes have no blocks and no checksums. Tree nodes carry their own checksum.

Up to 240 checksums are packed into one item and touching items are merged, so a run of blocks spans few
items and a step stays bounded.

**Cost, measured** (see `tests/measure.c`, `make measure`):

| Workload (64 MiB volume) | Checksum tree | Tree nodes written per commit |
|---|---|---|
| one file of 32 MiB written front to back in 64 KiB pieces, a commit every 4 MiB (8 commits) | 11 nodes, 44 KiB: 0.13% of the data, 1.4 MiB per GiB | 8.4 with checksums, 5.2 without: 3.1 more |
| 1000 files of 6 KiB in one directory, a commit every 50 files (20 commits) | 4 nodes, 16 KiB: 0.20% of the data, 2.0 MiB per GiB | 10.9 with checksums, 9.2 without: 1.7 more |

The checksums themselves are 4 bytes per block, 1.0 MiB per GiB. The rest is the tree: on a large file the
root and the leaves that are still filling (the share shrinks as the data grows), on small files one item
per run of blocks, since their data is not contiguous. A commit writes the path to the changed checksum
leaves in addition, two to three nodes in these workloads.

**Scrub.** `senfs_scrub_start`, `senfs_scrub_step` and `senfs_scrub_end` read every tree node and every data
block of the last committed generation from the device (not from the cache) and verify them: nodes like any
read through a pointer, data against the committed checksum tree. A step reads at most a given number of
blocks and remembers only a tree and a key, so a kernel can run it in the background between other calls
while the volume changes. A damaged data block is reported once for every file that uses it, with inode,
offset and a path built from the back references; a damaged tree node with its block and, in the file tree,
the inode numbers it covered. `senfs scrub IMAGE` is the same from the tool.

## 11. Repair

`senfs repair IMAGE` (`senfs_repair`) is deliberately narrow. It mends structures that can be recomputed
from others and reports the rest. Without `--write` it changes nothing.

**Where it starts.** From the newest generation whose root, file, test and checksum trees can be read in
full. An ordinary mount would step back to an older generation when the free-space or shared tree of the
newest one is unreadable; repair does not, because those are the trees it rebuilds. `--generation N` starts
from an older state instead and gives up everything newer.

**What it does**, in this order:

1. Walks the trusted trees and counts the references to every block. If a node of those trees cannot be
   read, it stops here: nothing is written, the node is reported, and for the file tree the range of inode
   numbers that were in it.
2. Builds a new free-space tree and a new shared tree from the counts, bottom-up, in blocks that nothing
   uses (the end of the longest free run, avoiding what is still readable of the trees being replaced), and
   switches to them with one new superblock that also carries the recomputed counters. Until that superblock
   is durable the volume is exactly what it was. All pending extents are dropped: after a repair the older
   generations are no longer protected, so there is no falling back past it.
3. On an ordinary mount, in ordinary transactions: removes orphan items that match no inode; removes items
   that belong to no inode (extents excepted) and directory entries whose inode is missing; adds missing
   back references and removes those without an entry; gives every inode that has no name, and every
   directory that does not lead to the root, a name in `/lost+found` (the name from its last back reference
   when there is one, else `inode-N`); corrects link counts, directory sizes, block counts and the next
   inode number. Then lets recovery finish interrupted deletions.
4. With `--rebuild-checksums` only: throws the checksum tree away and computes every checksum again from the
   data as it is. Repair cannot know that the data is good, which is why this must be asked for; without it,
   missing checksums stay a reported problem.
5. Runs the checker, and a scrub that lists every damaged data block with its file.

**What it does not do.** It does not rebuild the file tree. A destroyed leaf of the file tree loses the
inodes in it, and repair says which numbers; a damaged data block stays damaged and is listed with its path.
In both cases `senfs extract IMAGE HOSTDIR [--generation N]` copies out everything that can still be read,
from the current or an older generation, skips what cannot, says so, and never writes to the image. Extents
that belong to no inode keep their blocks allocated and stay a reported problem.

**Interruptions.** Step 2 is one superblock write; step 3 and 4 are ordinary commits. `test_repair` cuts a
repair at every flush and requires that a second run finishes the job.

## 12. Mount, fallback and damage

Mount reads the 8 slots, takes the valid one with the highest generation whose roots verify, and falls back
to older slots otherwise ([senfs-format.md section 8](senfs-format.md#8-mount)). `max_generation` in the
mount options selects an older state on purpose.

When a read-write mount selects a state although slots of a higher generation exist, it first overwrites
those slots with zeros. Without this, a later transaction could reuse blocks of the abandoned state with the
same generation number and make its stale superblock verify again.

**Errors while mounted** are handled as follows (the full table for drivers is in
[senfs-driver.md section 5](senfs-driver.md#5-errors)):

| Where | What happens |
|---|---|
| read during a lookup | the call returns `SENFS_ERR_IO`; nothing changed |
| a data block that fails its checksum or cannot be read | only that read fails |
| any error inside a changing call (a node cannot be read, no memory, damage) | the call returns the error and undoes only itself; earlier operations, committed or not, are intact |
| a commit, before it writes | the commit fails; the transaction is unchanged and can be committed again |
| a write or flush during a commit, or the device gone | sticky error: uncommitted work is lost, the volume takes no more changes until remounted; the device holds a complete generation |
| read during a read-write mount | the mount fails rather than fall back, because falling back abandons the newer state; a read-only mount, or one with `max_generation`, does fall back |

`test_ioerr` injects single, periodic and random device failures and allocation failures and checks exactly
these outcomes against an independent model.

Damage below the roots is found when the node is read (the operation returns `SENFS_ERR_CORRUPT`) or by the
checker. Limits of the fallback:

- Tree nodes are stored once. Generations share every node that did not change, so a damaged block that all
  recent generations use (for example the root of a tree that was not modified lately) cannot be avoided by
  going back; the mount is refused or the checker reports it. Keeping two copies of metadata is **Planned**;
  the format already has the fields for it (a `mirror` address in every node pointer and the `META_DUP`
  feature bit, [senfs-format.md section 4.7](senfs-format.md#47-second-copy-of-a-node-reserved-planned)).
- A damaged data block is detected (section 10) but cannot be restored: there is one copy of the data.
- If all four start-group slots are destroyed *and* the device is larger than the volume, the middle group
  cannot be located.

## 13. Interface and code map

The public interface is `include/senfs.h`: a block device of four functions (`read`, `write`, `flush`,
`size`), memory hooks (the library never calls `malloc`), `senfs_mkfs`, `senfs_mount`, `senfs_unmount`,
`senfs_stat` (which also gives the volume totals: size, free, reserve, available), the three transaction
calls, the file calls (`getattr`, `setattr`, `lookup`, `create`, `link`, `unlink`, `rmdir`, `rename`,
`readlink`, `readdir`, `read`, `write`, `sync`, `clone_range`, `clone_file`, `exclusive_bytes`, the four
`xattr` calls, `reap`, `recover`, `path_of`), the scrub calls, `senfs_repair`, the key-value interface on the
test tree, and `senfs_check`. Mount options carry a clock for timestamps, a hook that is called after every
durable commit and one that is told about data blocks that fail their checksum. The caller holds
one lock per mounted volume around every call.

The key-value interface exists to exercise the core before files do: `put`/`get`/`del`/`next` for opaque
values, `put_extent` (allocate blocks and store an extent item), `clone` (copy an item; an extent gains a
reference) and `del` of an extent (drop the reference, release the blocks with the last one). It is how the
shared tree is tested the way file clones will use it.

| File | Content |
|---|---|
| `senfs.h` | public interface |
| `senfs_format.h` | on-disk constants and little-endian accessors |
| `senfs_internal.h` | structures and prototypes shared inside the library |
| `crc32c.c` | CRC32C: the processor's instructions (ARM64, x86-64) and tables |
| `super.c` | superblock encode and decode, `mkfs`, mount, unmount |
| `cache.c` | node cache, node verification |
| `node.c` | node layout: keys, internal entries, slotted leaf |
| `btree.c` | lookup, insert, delete, replace, copy-on-write |
| `alloc.c` | allocator, free and pending extents, commit replay |
| `shared.c` | reference counts |
| `tx.c` | begin, commit, abort, reservation |
| `inode.c` | inode item, `getattr`, `setattr`, reservation helper of the file layer |
| `dir.c` | directory entries, back references, `lookup`, `readdir`, `create`, `link`, `unlink`, `rmdir`, `rename` |
| `file.c` | extent map, `read`, `write`, truncate, clone |
| `wbuf.c` | write buffer: slots, flush, close |
| `orphan.c` | `reap`, `recover`, extended attributes |
| `csum.c` | checksum tree: add, remove, look up, verify |
| `scrub.c` | scrub in steps; paths from back references |
| `repair.c` | repair: choice of generation, walk, rebuilding the free-space and shared trees |
| `repair_fs.c` | repair: the file tree |
| `kv.c` | key-value test interface |
| `check.c` | checker: trees, reference counts, counters |
| `fscheck.c` | checker: the file tree |

The library uses only `memcpy`, `memmove`, `memset` and `memcmp` from the C library, no floating point, no
large stack objects and recursion bounded by the tree height (8). Nothing in this
folder includes a file from outside it.

## 14. Tool and tests

`senfs mkfs IMAGE [--size N[K|M|G]] [--uuid HEX] [--no-checksums]`, `senfs check IMAGE [--generation N]` and
`senfs dump IMAGE [--generation N] [--brief]` work on image files or block devices. `check` and `dump` never
write. To use an image from the host without the kernel: `senfs ls IMAGE [PATH]`, `senfs cat IMAGE PATH`,
`senfs put IMAGE HOSTFILE PATH`, `senfs mkdir IMAGE PATH`, `senfs rm IMAGE PATH`, `senfs clone IMAGE SRC DST`
and `senfs df IMAGE`; paths are absolute inside the image and symlinks are not followed. `senfs scrub IMAGE`
(section 10), `senfs repair IMAGE [--write] [--rebuild-checksums] [--generation N]` and
`senfs extract IMAGE HOSTDIR [--generation N]` (section 11) deal with damage.

`check` verifies the rules in
[senfs-format.md section 9](senfs-format.md#9-invariants-checked-by-senfs-check)
and exits 0 (clean), 1 (problems) or 2 (could not run). It needs three bytes of memory per block of the
volume and counts up to 65535 references per block.

```sh
make test                                           # build library, tool and tests; run the short tests
make tool                            # only the tool: build/senfs
make test SEED=7 OPS=200000 FS_OPS=100000 CRASH_OPS=20000 CASES=5000 ROUNDS=20 FAULT_RUNS=2000
```

The random file tests run once more on volumes made without checksums and once more with the smallest
node cache and dirty cap, and the tests that work with files once more with a write buffer of 512 KiB, of
one slot of two blocks, and with the smallest node cache; `make freestanding` (part of the test target) compiles the library
with no C library in reach and checks that it imports only `memcpy`, `memmove`, `memset` and `memcmp`. Everything is built twice, normally
and with the address and undefined-behaviour sanitizers, into
`build/`, with `-std=c11 -Wall -Wextra -Werror`. Only the build machine's C compiler is needed
(`HOSTCC=` selects another one). Every test is determined by its seed.

| Test | What it proves |
|---|---|
| `test_unit` | CRC32C check value, mkfs and mount, the interface and its errors, reference counts step by step, the slot ring, feature words, `senfs_probe` and the label, a volume on a 512-byte-sector partition through the sector adapter, a bad data block that fails only its read, a device that goes away |
| `test_csum` | the checksum tree alone: random runs of blocks gain and lose checksums against a plain array; after every change each block has its checksum and the items are packed in their one canonical form |
| `test_tool.py` | the host tool: every command and exit code ([senfs-tool.md](senfs-tool.md)) |
| `test_files` | the file layer in fixed scenarios: names, links, symlinks, every rename case, data across holes and block boundaries, truncate, clone space accounting (a clone costs no data blocks, an overwrite costs what it writes, space returns with the last reference), extended attributes, hash collisions with a listing that stays exact while entries are deleted, orphans, commits falling inside the deletion of symlinks, a sparse file of 128 GiB |
| `test_grow` | growing: by one block and far, full volumes, twice; every block new and old usable; a failure at every device call and allocation; a power cut at every write; the recorded middle group, damaged values of it, and repair after the start group is lost |
| `test_crc32c` | every version of the checksum against the bit-by-bit definition: known values, every start address modulo 16, lengths from 0 to 300 and whole blocks. The sanitizer build of the whole suite runs on the table version |
| `test_runs` | several blocks per device call: a commit's neighbouring tree nodes in one call, a bad block or a checksum mismatch inside a run, a failed run, a device that is gone, the caller's buffer changing during a call, short of memory, a device that takes few sectors at a time |
| `test_faults` | one situation at a time with a fault at every point of it: a truncate that fails or is cut off by a crash, followed by every way to make the file longer |
| `test_fsmodel` | random file operations against an in-memory model of the whole tree (`fsmodel.c`, `fswl.c`): every file's content and all metadata compared after every batch, the mtime and ctime each operation must and must not change, files unlinked while open, with commits, aborts, remounts, the checker, and the three previous generations. Run on a roomy volume with 5-bit name hashes and on a 3 MiB volume with 2-bit hashes, where operations are refused for space and for full hash items all the time |
| `test_model` | random operations, commits, aborts and remounts against a reference map: equal content after every batch, clean checker after every commit, tiny cache and dirty cap, and the three previous generations still complete and correct |
| `test_crash` | a recording device replays a workload up to every flush, then with the unflushed writes as a random subset, reordered, some torn: every image mounts, is clean, and is exactly the last durable generation or the one being written; survivors are written to again. Run on the key-value interface and on files; a third run cuts whole-file clones at commits in their middle and finds every clone name whole or absent |
| `test_corrupt` | bit flips, zeroed blocks, garbage, swapped blocks and lost writes, aimed mostly at blocks in use: mount refuses, or the checker reports, or the content is intact; never a crash or hang. Run on a key-value image and on a file image. A third run damages one data block per case: its reads fail for every file that uses it and for nothing else, the `data_error` hook names inode and offset, and scrub reports each user by a path that resolves to it |
| `test_ioerr` | the device fails one chosen read, write or flush (swept over the run), every Nth, or at random, and in further passes the allocator returns NULL the same way: a failed call undoes only itself (the volume equals the model, earlier uncommitted operations included), a commit that failed before writing can be retried, a failed write or flush in a commit gives the sticky error state, nothing leaks, and the image is a clean committed state afterwards. Run with both workloads |
| `test_limits` | with the smallest node cache (64 nodes) and dirty caps of 8, 64 and 512 nodes: the file workload behaves as always, peak memory stays under 1 MiB, tree nodes written per commit stay within the cap plus one step, and the library's deepest stack is measured by function-entry instrumentation |
| `test_repair` | one class of repairable damage per case (unreadable or wrong free-space tree and shared tree, wrong counters, link count, directory size, entry without inode, inode without entry, missing back reference, orphan item without inode, missing checksums, several at once): a report-only run changes nothing, a writing run ends with a clean checker and every file intact, a file that lost its place is in `/lost+found` under its name. A destroyed file-tree leaf is refused and named while the other inodes stay readable; a damaged data block is listed with its path; a repair cut by power loss at every flush is finished by a second run |
| `test_full` | a 128 MiB and a 2 GiB volume filled without a sync, by one file and by many: all but the reserve and 1 MiB is usable, 1000 further refused writes commit almost never, delete and truncate work. The commit a reservation makes: a power cut at every write around it, and a failed write, flush or allocation at calls on the way |
| `test_enospc` | fill a 16 MiB volume until refused, delete everything, repeat: refusals change nothing, deletes never fail, commits never fail, space comes back. Then with files: clones until the files together exceed the device, overwrites of shared ranges until refused, every byte verified, everything deleted |
| `test_wbuf` | the write buffer on purpose: appends become few large writes, two files and more files than slots appended in turns, a block on the device written again and again, clone, truncate, holes and removal with data in a slot, abort, a failure at every device write, a volume filled to the last block, a mount without the memory; extents much longer than a step: one item per run of blocks, then overwritten, cloned, cut and released |
| `test_delayed` | delayed writes: every call that would need a commit answers `SENFS_ERR_AGAIN` and leaves every item as it was; placing passes the dirty cap without committing and sets the times it is given; small volumes reserved until refused and then filled by other calls still take all that was granted; a small write-back cache against a model, with remounts |
| `test_golden` | `tests/golden-v1.simg`, written by format version 1, mounts, is clean, holds the recorded content (key-value items and a file tree with a symlink, a hard link and a cloned pair) and can be written to |

## 15. Planned

Not built; nothing below works today.

- **Later, order not fixed:** snapshots (shared subtrees, tree ids from 256); an option to keep two copies
  of metadata (the format has the fields), which would let scrub and repair restore damaged nodes; rebuilding
  the file tree from its surviving leaves; a checker and a repair that do not need memory per block; tighter
  space estimates for very small volumes.
- Long random, crash and fault runs on real workloads (recommended before a release).
