# SenFS on-disk format, version 1

This is the exact layout of a SenFS volume. It is the contract between `senfs mkfs`, the library in
`src/` and `senfs check`; the reasons behind it are in [senfs-design.md](senfs-design.md).

**Status.** Built as a host-side library with tests: the superblock ring, copy-on-write B-trees, the root
tree, the free-space tree, the shared tree, transactions, and the file tree (inodes, directories, file
extents, clones, extended attributes, orphans; section 6). It is not part of the OS image and the kernel does
not mount it. File data has checksums (section 6.8). Snapshots and the second copy of metadata are
**Planned**; the identifiers
reserved for them are listed so later stages do not collide.

## 1. Conventions

- All integers are unsigned and little-endian. There is no padding other than what the tables show.
- A **block** is 4096 bytes. A **block address** is a 64-bit block number counted from the start of the device.
- `u8/u16/u32/u64` are 1, 2, 4 and 8 bytes.
- CRC32C is the Castagnoli CRC (reflected polynomial `0x82F63B78`, initial value and final XOR `0xFFFFFFFF`).
  The CRC32C of the nine ASCII bytes `123456789` is `0xE3069283`.
- Reserved fields and unused bytes are written as zero and ignored when read, unless stated otherwise.
- A volume is at least 256 blocks (1 MiB). The size in the superblock is authoritative; a device larger than
  that is allowed and the tail is unused until the volume is grown (section 2.1). Mounting never grows it.

## 2. Device layout

| Blocks | Content |
|---|---|
| 0 | Reserved, never used by SenFS (left for a boot sector or partition probe). `mkfs` zeroes it. |
| 1 to 4 | Superblock slots, start group (group index 0 to 3) |
| `M` to `M+3`, `M = total_blocks / 2` (rounded down) as `mkfs` sets it | Superblock slots, middle group (group index 0 to 3) |
| everything else | Tree nodes and data extents, handed out by the allocator |

There are 8 superblock **slots**, numbered 0 to 7. Slot `s` is block `1 + s/2` when `s` is even and block
`M + (s-1)/2` when `s` is odd, so consecutive slots alternate between the two groups. The superblock of
generation `g` lives in slot `g mod 8`.

The 9 blocks above are *reserved blocks*: they are never in the free-space tree and never referenced by a
tree.

### 2.1 Grown volumes

A volume can grow, never shrink. One commit adds the blocks from the old `total_blocks` to the new one to the
free extents (merged with a free extent that ends there), raises `free_blocks` and `ready_blocks` by their
number and writes the new `total_blocks`. The blocks are usable at once: no older state refers to them.

**The middle group does not move.** `M` stays where `mkfs` put it, so no block has to be relocated. Every
superblock written from the growth on has the `incompat` bit `GROWN` and records `M` in `middle_block`; code
that does not know the bit refuses the volume. A volume that was never grown has neither, and is byte for byte
what it was before this feature existed. `M` must lie between 128 and `total_blocks / 2`; a superblock that
says otherwise is not valid.

All superblocks of one volume agree on `M`. A reader learns it from the start group. When none of the four
start slots can be read, half the device size is tried, which is wrong for a grown volume: an ordinary mount
then fails, and repair searches the device for a superblock of the middle group (one that lies at the block
its own `middle_block` and slot give, and whose root tree verifies) and writes the start group again.

## 3. Superblock

One block. Fields not listed are zero.

| Offset | Type | Field | Meaning |
|---|---|---|---|
| 0 | 8 bytes | `magic` | ASCII `SenFS sb` (`53 65 6E 46 53 20 73 62`) |
| 8 | u32 | `crc` | CRC32C of bytes 12 to 4095 |
| 12 | u32 | `version` | Format version, `1` |
| 16 | u32 | `block_size` | `4096` |
| 20 | u32 | `slot` | The slot this copy was written to (0 to 7) |
| 24 | u64 | `compat` | Feature bits a reader may ignore |
| 32 | u64 | `ro_compat` | Feature bits: a reader that does not know one may mount read-only only |
| 40 | u64 | `incompat` | Feature bits: a reader that does not know one must refuse to mount |
| 48 | u64 | `generation` | Generation of this state, 1 for a fresh volume |
| 56 | u64 | `total_blocks` | Size of the volume in blocks |
| 64 | u64 | `free_blocks` | Blocks referenced by nothing: free extents plus pending extents |
| 72 | u64 | `ready_blocks` | Blocks in free extents only (allocatable by the next transaction) |
| 80 | 16 bytes | `uuid` | Volume identifier, chosen at `mkfs` |
| 96 | root pointer | `root_tree` | Root of the root tree (tree 1) |
| 136 | root pointer | `free_tree` | Root of the free-space tree (tree 2) |
| 176 | root pointer | `shared_tree` | Root of the shared tree (tree 3) |
| 216 | root pointer | `csum_tree` | Root of the data checksum tree (tree 4); all zero when the volume has no data checksums |
| 256 | u64 | `pending_items` | Number of pending extent items in the free-space tree |
| 264 | 32 bytes | `label` | Volume label chosen at `mkfs`: UTF-8, padded with zero bytes, at most 31 bytes used |
| 296 | u64 | `middle_block` | With the `GROWN` bit: `M`, the first block of the middle group (section 2.1). Zero without |

Feature bits of version 1:

| Word | Bit | Name | Meaning |
|---|---|---|---|
| `ro_compat` | 0 | `META_DUP` | Tree nodes are stored twice (section 4.7). **Planned**: the bit and the fields are reserved, no code writes a second copy, and a volume with the bit set is mounted read-only |

| `ro_compat` | 1 | `DATA_CSUM` | File data has checksums in the checksum tree (section 6.8). Set by `mkfs` unless told otherwise. A writer that does not know the bit would leave checksums behind that no longer match, so it may only mount read-only |

| `incompat` | 0 | `GROWN` | The volume is larger than `mkfs` made it; `middle_block` says where the middle group is (section 2.1) |

All other bits are zero.

A **root pointer** is 40 bytes:

| Offset | Type | Field |
|---|---|---|
| 0 | u64 | `addr`: block address of the root node |
| 8 | u64 | `mirror`: block address of its second copy, 0 when there is none |
| 16 | u64 | `generation`: generation stored in that node |
| 24 | u64 | `nodes`: number of nodes in the tree |
| 32 | u8 | `level`: level of the root node (0 when the root is a leaf) |
| 33 | 7 bytes | zero |

A slot is **valid** when the magic and CRC match, `version` is 1, `block_size` is 4096, `slot` equals the slot
it was read from, `generation >= 1`, `generation mod 8 == slot`, `256 <= total_blocks <= device size`, and
`incompat` has no unknown bit.

## 4. Tree nodes

Every tree is a B+tree whose nodes are one block each. Level 0 nodes are leaves; a node at level `n > 0`
points at nodes of level `n - 1`. The largest level is 7.

### 4.1 Keys

A key is 17 bytes: `u64 object`, `u8 type`, `u64 offset`. Keys are ordered by `object`, then `type`, then
`offset`, each compared as an unsigned number. Keys in a tree are unique.

### 4.2 Node header (32 bytes)

| Offset | Type | Field | Meaning |
|---|---|---|---|
| 0 | u32 | `magic` | `0x444F4E53` (the bytes `S N O D`) |
| 4 | u32 | `crc` | CRC32C of bytes 8 to 4095 |
| 8 | u64 | `addr` | Block address this node was written to |
| 16 | u64 | `generation` | Generation of the transaction that wrote it |
| 24 | u32 | `tree` | Tree id |
| 28 | u16 | `nitems` | Number of entries |
| 30 | u8 | `level` | 0 for a leaf |
| 31 | u8 | reserved | zero |

### 4.3 Internal node (level > 0)

Entries follow the header, 41 bytes each, sorted by key, at most 99:

| Offset in entry | Type | Field |
|---|---|---|
| 0 | key | Lower bound of the keys in the child: `entry key <= every key in the child subtree` |
| 17 | u64 | `child_addr` |
| 25 | u64 | `child_mirror`: block address of the child's second copy, 0 when there is none |
| 33 | u64 | `child_generation`: the `generation` field of the child node |

All keys in the subtree of entry `i` are smaller than the key of entry `i + 1`. Bytes after the last entry are
zero.

### 4.4 Leaf (level 0)

A slotted page. Slots follow the header, 21 bytes each, sorted by key:

| Offset in slot | Type | Field |
|---|---|---|
| 0 | key | Item key |
| 17 | u16 | `data_off`: offset of the value from the start of the block |
| 19 | u16 | `data_len`: length of the value, 0 to 995 |

Values are packed at the end of the block with no gaps: they occupy exactly the bytes from the smallest
`data_off` of a non-empty value to 4095. The `data_off` of a zero-length value carries no meaning and is not
checked. The bytes between the last slot and the first value are zero.

The **used size** of a leaf is the sum of `21 + data_len` over its items; the capacity is 4064. One item is at
most 1016 bytes (a quarter of the capacity).

### 4.5 Shape rules

- All leaves of a tree are at the same depth: a child of a level `n` node has level `n - 1`.
- A root may be an empty leaf. A root that is an internal node has at least 2 entries.
- An internal node that is not the root has at least 49 entries.
- A leaf that is not the root has a used size of at least 1016, except the last leaf of the tree (the one
  with the greatest keys), which only has to hold one item: a tree whose keys keep growing fills its leaves
  completely and starts each new one with a single item.
- `nodes` in the root pointer equals the number of nodes reachable from the root.

### 4.6 What a reader verifies for every node

Reading a node through a pointer (a root pointer or an internal entry) checks: `magic`, `crc`, `addr` equals
the block it was read from, `generation` equals the generation in the pointer, `tree` equals the tree being
walked, `level` equals the pointer holder's level minus one (or the root pointer's level), and `nitems` fits
the node type. Any mismatch is reported as corruption. This catches bit rot (CRC), a write that landed on the
wrong block (`addr`), and a write that was lost (`generation`).

### 4.7 Second copy of a node (reserved, **Planned**)

Every pointer to a node (root pointer, internal entry) has a `mirror` field so that metadata can later be
stored twice without a format change. The rule, for when it is built: with `META_DUP` set, a non-zero
`mirror` is the address of a block with exactly the same bytes as the node at `addr` (its header still
carries `addr`); a reader that fails to verify the first copy reads the second and may rewrite the first.
Both blocks are referenced by the tree. With `META_DUP` clear, which is every volume today, all `mirror`
fields are zero and the checker reports any other value.

## 5. Trees and items

| Tree id | Tree | Root is stored in |
|---|---|---|
| 1 | Root tree | superblock |
| 2 | Free-space tree | superblock |
| 3 | Shared tree | superblock |
| 4 | Data checksum tree (section 6.8), present with `DATA_CSUM` | superblock |
| 5 | File tree (section 6) | root tree |
| 6 | Test tree (created on first use by the key-value test interface) | root tree |
| 256 and up | Snapshots (**Planned**) | root tree |

Item types:

| Type | Name | Tree | Key | Value |
|---|---|---|---|---|
| `0x01` | root item | root | `(tree id, 0x01, 0)` | root pointer (40 bytes) |
| `0x10` | free extent | free-space | `(0, 0x10, start)` | `u64 length` |
| `0x11` | pending extent | free-space | `(generation, 0x11, sequence)` | `u64 start`, `u64 length` |
| `0x18` | shared extent | shared | `(0, 0x18, start)` | `u64 length`, `u32 count`, `u32` zero |
| `0x20` to `0x27` | inode, directory entry, back reference, xattr, orphan, tree info, symlink | file | section 6 | |
| `0x30` | extent | file, test | section 6.6; any key in the test tree | `u64 start`, `u64 length`, `u32 flags`, `u32` zero. The test tree may store only the first 16 bytes |
| `0x38` | data checksums | checksum | `(0, 0x38, first device block)` | one `u32` CRC32C per block, 1 to 240 of them (section 6.8) |
| `0x80` to `0xFF` | opaque test values | test | any | any bytes |

### 5.1 Free-space tree

A block is in exactly one of four states: reserved (section 2), **referenced** (by one or more tree nodes or
extent items), in a **free extent**, or in a **pending extent**.

- Free extents do not overlap, have `length >= 1`, and two free extents never touch: `start + length` of one is
  never the `start` of another (they would have been merged).
- A pending extent `(generation g, sequence n)` records blocks released by the transaction that produced
  generation `g`. Sequences are unique within a generation and carry no other meaning. Pending extents do not
  overlap each other or free extents. In a committed state of generation `G` every pending extent has
  `G - 2 <= g <= G`.
- `free_blocks` and `ready_blocks` in the superblock are the totals described in section 3.

### 5.2 Shared tree

The reference count of a block is the number of tree nodes at that address (0 or 1) plus the number of extent
items whose range covers it. A shared extent `(start, length, count)` states that each of its blocks has
reference count `count`, and `count >= 2`. A referenced block that is in no shared extent has count 1.
Shared extents do not overlap, and two that touch have different counts.

In version 1 tree nodes always have count 1 (there are no snapshots), so only blocks of extent items appear
here.

### 5.3 Root tree

One root item per tree whose root is not in the superblock. `mkfs` writes the item for tree 5.

## 6. File tree

The file tree (tree 5) holds everything about files. The `object` of a key is an inode number, except for
object 0, which holds items about the tree as a whole. Inode numbers are 64-bit and never reused. Inode 2
is the root directory; numbers 1 and 3 to 15 are reserved; `mkfs` starts handing out numbers at 16.

| Type | Item | Key | Value |
|---|---|---|---|
| `0x20` | inode | `(ino, 0x20, 0)` | section 6.1, 128 bytes |
| `0x21` | directory entries | `(directory ino, 0x21, name hash)` | section 6.2 |
| `0x22` | back references | `(ino, 0x22, parent directory ino)` | section 6.3 |
| `0x23` | extended attributes | `(ino, 0x23, name hash)` | section 6.4 |
| `0x24` | orphan | `(0, 0x24, ino)` | `u8 kind`: 1 delete the inode, 2 finish a truncate (section 6.7) |
| `0x25` | tree info | `(0, 0x25, 0)` | `u64 next_ino`, then 24 zero bytes |
| `0x26` | symlink target | `(ino, 0x26, 0)` | the target, 1 to 995 bytes, no terminator |
| `0x30` | extent | `(ino, 0x30, file block)` | section 6.6, 24 bytes |

All items of an inode are next to each other in key order, the inode item first.

**Name hash.** FNV-1a, 64 bits, over the bytes of the name: start with `0xCBF29CE484222325`; for each byte,
XOR it in and multiply by `0x100000001B3` modulo 2^64. Names are byte strings of 1 to 255 bytes, compared
byte for byte (case-sensitive); they are expected to be UTF-8 but that is not enforced here. A name may not
contain `/` or a zero byte, and `.` and `..` are never stored.

### 6.1 Inode

| Offset | Type | Field | Meaning |
|---|---|---|---|
| 0 | u32 | `mode` | File type in bits 12 to 15 (`0x8` regular, `0x4` directory, `0xA` symlink, `0x2` character device, `0x6` block device, `0x1` FIFO, `0xC` socket), permission bits 0 to 11 (rwx for owner, group, other; setuid `04000`, setgid `02000`, sticky `01000`) |
| 4 | u32 | `uid` | |
| 8 | u32 | `gid` | |
| 12 | u32 | `nlink` | Regular files and others: number of names. Directory: 2 plus the number of its subdirectories. 0: unlinked, waiting for deletion (has an orphan item) |
| 16 | u64 | `size` | Regular file: length in bytes. Symlink: length of the target. Directory: number of entries |
| 24 | u64 | `blocks` | Sum of the lengths of the inode's extent items, in blocks |
| 32 | u64 | `flags` | Free for the layer above; stored and returned |
| 40 | u64 | `generation` | Generation of the transaction that created the inode |
| 48 | u64 | `rdev` | Device number for device nodes, otherwise 0 |
| 56 | i64 | `atime` | Nanoseconds since 1970-01-01 00:00 UTC, two's complement |
| 64 | i64 | `mtime` | |
| 72 | i64 | `ctime` | |
| 80 | i64 | `btime` | Creation time |
| 88 | 40 bytes | | zero |

There are no access control lists. Permissions are stored here and enforced by the layer above.

### 6.2 Directory entries

The value is one or more entries, back to back, for the names whose hash is the key offset:

| Offset | Type | Field |
|---|---|---|
| 0 | u64 | `ino` |
| 8 | u8 | `type`: bits 12 to 15 of the inode's mode |
| 9 | u8 | `tag`: 1 to 255, unique among the entries of this item |
| 10 | u8 | `name_len` |
| 11 | bytes | the name |

A new entry gets a tag one above the highest tag in the item (or the lowest unused one when that is 255).
A reader that lists a directory remembers `(hash, tag)` of the last entry it returned and continues with the
entry that has the next higher tag in that item, then with the next item; entries that stay in the directory
are therefore returned exactly once however the directory changes in between. An item whose last entry is
removed is deleted. The names of one hash must fit in one item (995 bytes).

### 6.3 Back references

For every directory entry `(D, name) -> ino` the item `(ino, 0x22, D)` contains the name. The value is one
or more names back to back, each as `u8 name_len` and the bytes. A directory other than the root has exactly
one back reference with one name, which gives its parent; the root has none. The names of one inode in one
directory must fit in one item.

### 6.4 Extended attributes

The value is one or more attributes whose name hash is the key offset, back to back:

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | `name_len`, 1 to 255 |
| 1 | u16 | `value_len` |
| 3 | bytes | the name, then the value |

All attributes of one hash must fit in one item, so name plus value is at most 992 bytes.

### 6.5 Counters

`nlink`, the `size` of a directory and `blocks` are redundant with the items they count; they are kept exact
and the checker recomputes them.

### 6.6 Extents

An extent item `(ino, 0x30, B)` with value `start`, `length`, `flags` says that file blocks `B` to
`B + length - 1` are the device blocks `start` to `start + length - 1`. It holds one reference to each of
those device blocks (section 5.2). `flags` is zero in version 1.

- Extents of one file do not overlap. A file block that no extent covers is a hole and reads as zeros.
- No extent starts at or beyond `ceil(size / 4096)`, unless the inode has an orphan item (a truncate or a
  deletion is in progress).
- In the last block of a file the bytes at and after `size` are zero.
- Only regular files have extents.

A write never changes a device block that is in use: it writes the new data to newly allocated blocks,
flushed before the superblock, and replaces the extent items in the same transaction. A clone adds extent
items that point at the same device blocks and raises their reference count in the shared tree.

### 6.7 Orphans

An inode whose last name is removed keeps its items and gets an orphan item of kind 1 in the same
transaction. Its items are then deleted piece by piece, in as many transactions as needed, the inode item
and the orphan item last and together. A symlink's target item is deleted in that last transaction too, so
that every generation holds the target of every symlink inode (section 9). A truncate first sets the new `size` and adds an orphan item of kind
2, then removes the extents beyond the new size piece by piece and finally the orphan item. After a crash
the orphan items say what is left to do. Extents at or beyond the end of a file never hold data of the file: they
are removed before the file is made longer.

### 6.8 Data checksums

With the feature `DATA_CSUM` every device block that an extent item of the file tree refers to has one
checksum: the CRC32C of its 4096 bytes. Checksums are keyed by **device** block, not by file, so the blocks
that clones share have one checksum however many files use them.

An item `(0, 0x38, B)` with a value of `n` checksums (4 bytes each, `1 <= n <= 240`) covers the device blocks
`B` to `B + n - 1`. Items do not overlap, and two items that touch (`B + n` of one is the `B` of the next)
hold more than 240 checksums together, otherwise they would have been merged. The cost is 4 bytes per 4096
bytes of data plus the item and node overhead: about 1 MiB of checksums per GiB of file data.

- A block gets its checksum in the transaction that writes the extent item pointing at it, and loses it in
  the transaction that releases the block (when its last reference goes).
- Holes have no blocks and no checksums. Blocks of the test tree's extent items, tree nodes, free and pending
  blocks have none either.
- A reader verifies the checksum of every data block it reads and returns an error instead of data that
  does not match.

Without the feature the root pointer `csum_tree` is zero and there is no checksum tree.

## 7. Commit protocol

A transaction turns the committed state of generation `G` into generation `G + 1`:

1. Every node the transaction changes is written to a block that was in a free extent of generation `G`
   (or, for the last part of the commit, an extent that became free in this commit), with
   `generation = G + 1`. A referenced block is never overwritten.
2. The device is flushed.
3. The superblock of generation `G + 1` is written to slot `(G + 1) mod 8`.
4. The device is flushed. The transaction is durable when this flush returns.

**Reuse rule.** Blocks released by the transaction of generation `N` are recorded as pending extents of
generation `N`. The commit of generation `T` turns the pending extents with generation `<= T - 3` into free
extents. A block released in generation `N` is therefore never written before generation `N + 2` is committed,
and while generation `T` is being written the states `T - 1`, `T - 2` and `T - 3` are intact on disk.

## 8. Mount

1. Read the 8 slots. If any of them holds a valid superblock with an unknown version or `incompat` bit, refuse:
   newer code has changed the volume, and the older states beside it are its past. The middle group is found
   from a valid start-group slot (`middle_block`, or `total_blocks / 2` without the `GROWN` bit), or from half
   the device size when no start-group slot is valid. `mkfs` of a volume smaller than its device therefore
   writes a second generation, into the start group.
2. Take the valid slots in order of decreasing generation. For each, read the root nodes of the root,
   free-space and shared trees and verify them as in section 4.6. The first slot whose roots verify is the
   mounted state. There is no log to replay.
3. If no slot qualifies the mount fails.
4. A read-write mount that selected a slot while valid slots of a higher generation exist (their roots did not
   verify) overwrites those slots with zeros and flushes before the first transaction, so that an abandoned
   state can never be selected later. Only slots that were read and found valid and
   newer are overwritten, and, when the caller asked for an older generation, slots that stay unreadable. If a
   slot that could not be read at first then turns out to hold a state within what was asked for, the mount
   fails and writes nothing.
5. A read error (the device refuses the read) is not proof of damage. A read-write mount that met one while
   reading slots, or while verifying a state newer than the one it would select, fails instead of abandoning
   that state; an unreadable slot is passed over when the caller asked for an older generation, an unreadable
   state within what was asked for is not. A read-only mount falls back in both cases. When no state can be used,
   the result is "corrupt" only if everything could be read.

A caller may also ask for the newest state with a generation not above a given number (used to step back
past damage that is deeper than the roots). Rule 4 applies to that mount as well, rule 5 does not.

## 9. Invariants checked by `senfs check`

For the mounted generation: every rule in sections 4.5, 4.6, 5.1 and 5.2; sorted unique keys in every node and
key ranges that respect the parent entry; leaf slots and values inside the block and packed; item value sizes
that match their type; every block reserved, referenced, free or pending and exactly one of these; the
recomputed reference count of every block equal to what the shared tree states; `nodes`, `free_blocks`,
`ready_blocks` and `pending_items` equal to the recomputed values.

For the file tree, every rule of section 6: item sizes and contents; no item without its inode; every
directory entry has its inode (of the stated type) and its back reference, and every back reference its
directory entry; `nlink`, directory `size` and `blocks` equal to what was counted; every directory reachable
from the root by following parents, without loops; extents inside the volume, not overlapping within a file
and consistent with `size`; a symlink has its target item of the right length; every orphan item names an
inode in the matching state, and every inode with `nlink` 0 has one; `next_ino` above every inode number.

For data checksums (section 6.8): with the feature, every device block of an extent item in the file tree
has exactly one checksum and no other block has one; touching items are merged as far as they fit; without
the feature there is no checksum tree.
