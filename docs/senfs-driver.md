# Using the SenFS library from a kernel driver

How a kernel's file system driver uses the library in `src/`; the SenOS kernel has one. The design of the file system is in [senfs-design.md](senfs-design.md), the disk layout in
[senfs-format.md](senfs-format.md).

**The contract.** `include/senfs.h` is the only header a driver includes. Everything else in `src/`
is internal and may change without notice. A change to `senfs.h` that alters a call the driver uses is
announced to the library's users before it is committed, and listed in the commit message.

## 1. What the library needs from its environment

- From the C library only `memcpy`, `memmove`, `memset` and `memcmp`. No `printf`, no `assert`, no floating
  point, no division helpers, no host headers beyond `stdint.h`, `stddef.h`, `stdbool.h` and `string.h`.
  `make freestanding` compiles it that way and lists the symbols it imports.
- **One lock.** The library is single-threaded: the caller holds one lock per mounted volume around every
  call, reads included. Calls may write to the device and may flush it while the lock is held (section 6).
- **Stack.** Measured on arm64 at -O2 by `test_limits` (every library function reports its frame on entry):
  2.5 KB under a file workload whose trees have up to 3 levels, the frame of the deepest function included.
  The only recursion on the paths a driver uses is the tree lookup, 112 bytes per level and at most 8
  levels, so the bound for the tallest tree the format allows is about 3.0 KB. No block-sized buffer is on
  the stack. Give the tasks that call the library at least 4 KB above their own use; the kernel's default
  8 KB task stack is enough. Checker and repair are host tools and use more (a 1.7 KB frame in repair).
- **Memory hooks** (`struct senfs_mem`): `alloc` may return NULL at any time. The call that needed the
  memory then fails with `SENFS_ERR_NOMEM` and undoes only itself (section 5); nothing leaks.

### The checksum and the processor

Every block read or written is checksummed with CRC32C, so its speed matters. `src/crc32c.c` has two versions
with identical results:

| Version | Size | 4 KiB blocks, Apple M-series host, `-O2` |
|---|---|---|
| the ARM64 CRC32C instructions | about 130 bytes | about 8400 MB/s |
| the x86-64 CRC32 instructions (SSE4.2), same host under Rosetta | about 130 bytes | about 6900 MB/s (tables there: about 1600 MB/s) |
| tables, slicing by 8 | 8 KiB of `const` tables | about 2000 MB/s |

What the library holds is decided by how it is compiled:

| Compiled for | The library holds |
|---|---|
| ARM64 with the CRC32 extension (`__ARM_FEATURE_CRC32`) | the instructions; **faults on a processor without them** |
| ARM64 without it (`+nocrc` in `-mcpu` or `-march`) | both, the tables until the driver asks for the instructions |
| x86-64 with SSE4.2 (`__SSE4_2__`) | the instructions; **faults on a processor without them** |
| x86-64 without it (plain `-march=x86-64`) | both, the tables until the driver asks for the instructions |
| anything else, or `-DSENFS_CRC32C_PORTABLE` | the tables |

The extension is optional in ARMv8.0. A kernel that is to run on any ARM64 processor is compiled with `+nocrc`
and, once, before its first call of the library, tells it what the processor has:

```c
senfs_crc32c_use_instructions(cpu_has_crc32);   /* ID_AA64ISAR0_EL1, bits 19:16, not zero */
```

It returns whether the instructions are used. Pass true only if every core has them. The SenOS ARM64 build
does this (`-mcpu=cortex-a53+nocrc`, `fs/senfs_drv.c`). The instructions use the general registers only, so
`-mgeneral-regs-only` is fine.

The same holds for x86-64: SSE4.2 is not part of the base instruction set, so a kernel for any PC is compiled
without it and passes what CPUID says (leaf 1, ECX bit 20). The two instructions are written out in the
library rather than taken from the compiler's SSE header, so they need neither `-msse4.2` nor the vector
registers.

## 2. The block device

The library talks to a device of 4096-byte blocks through `struct senfs_bdev`:

```c
int (*read)(void *ctx, uint64_t block, uint32_t count, void *buf);
int (*write)(void *ctx, uint64_t block, uint32_t count, const void *buf);
int (*flush)(void *ctx);
uint64_t (*size)(void *ctx);
void *ctx;
uint32_t max_blocks;
```

`read` and `write` move `count` consecutive blocks starting at the 64-bit block number `block`.
`max_blocks` is the longest run the driver accepts: 0 means 1, and the library never asks for more than
`SENFS_MAX_RUN` (256). Writes are no longer than `SENFS_MAX_WRITE_RUN` (32), the length of the library's write
buffer. The SenOS driver uses 256 (1 MiB). Two things move in runs: whole blocks of a file that lie one after
the other on the device, and the tree nodes of a commit that do. Tree nodes that are read, superblocks and the
partial blocks at the ends of a read or write move one at a time.

A failed call says nothing about which of its blocks were moved. A failed read of several blocks is repeated
block by block, so that only a bad block fails; `SENFS_ERR_NODEV` is never retried. A failed write is not
retried.

Where the bytes go:

- a write of file data is first copied into a buffer of the library, then checksummed and written from there,
  so the caller's memory may change while the call runs (user pages shared between processes, another core);
- a read of whole blocks goes straight into the caller's buffer, so `buf` must be memory the device can fill.
  A block whose checksum does not match there is read again into a buffer of the library and verified in that
  copy before anything is reported.

A kernel device is addressed in sectors, so the driver supplies a small adapter:

- block `b` is sectors `b * (4096 / sector_size)` onwards, plus the partition's first sector; a run of `count`
  blocks is `count * 8` sectors of 512 bytes or `count` of 4096. A device whose `max_count` is smaller than
  that needs the call split, which the adapter does in a loop;
- `size` is the partition's sector count divided down to whole blocks;
- `flush` must be a real flush: the commit protocol depends on it;
- a write guard, if the system has one, belongs in `write`: return an error and the library treats it like any
  failed write;
- return 0 on success. Return `SENFS_ERR_NODEV` (-19, the value of `BLK_ENODEV`) when the device is gone:
  the library then shuts the volume at once (section 5). Any other non-zero value is an I/O error.

`tests/testdev.c` has this adapter for a test device with 512-byte sectors and a small `max_count`
(`secdev`), and `test_unit` runs a volume on it.

## 3. Finding out what is on a disk, and formatting

`senfs_probe(dev, mem, &info)` reads block 0 and the eight superblock slots, nothing else, and reports:

| `info.kind` | Meaning | What the driver does |
|---|---|---|
| `SENFS_PROBE_SENFS` | at least one valid superblock; `info` has generation, size, UUID, label | mount |
| `SENFS_PROBE_DAMAGED` | SenFS superblock magic found, but no valid superblock | do not format silently; report, offer repair from the host |
| `SENFS_PROBE_UNSUPPORTED` | a valid superblock of a format version or feature this code does not know | refuse; do not format |
| `SENFS_PROBE_BLANK` | all nine blocks are zero | the driver may still want to look at more of the disk before it calls the disk blank |
| `SENFS_PROBE_OTHER` | none of the above: something else is on the disk | never format without an explicit request |

`senfs_mkfs(dev, mem, &opts)` formats: `total_blocks` (0: the whole device), `uuid` (16 bytes from the
kernel's random source), `label` (up to 31 bytes), `now` for the root directory's times, `no_data_csum` to
leave out data checksums. It needs one block of memory and writes 15 blocks (16 when the volume is smaller than
the device).

## 4. Mount and the life of a volume

```c
struct senfs_mount_opts o = {
    .cache_bytes = ...,          /* section 7 */
    .dirty_bytes = ...,
    .wbuf_bytes = ...,           /* write buffer for small appends, 0: none (section 7) */
    .now = clock_ns,             /* nanoseconds since 1970, 0 when the clock is not set */
    .data_error = log_bad_block, /* optional: inode, offset, device block of a failed checksum */
};
r = senfs_mount(&dev, &mem, &o, &fs);
r = senfs_tx_begin(fs);          /* one transaction is always open from here on */
r = senfs_recover(fs);           /* finish deletions and truncates a crash interrupted */
```

- **One open transaction.** Every changing call needs it. The driver opens one after mount and never closes
  it; `senfs_sync(fs)` commits and opens the next.
- **When to commit.** About every 5 seconds when something changed (`senfs_stat` gives `dirty_nodes` and
  `tx_changed`; a commit with nothing to do writes nothing); on `fsync`, `sync`, unmount and shutdown.
- **The library commits too, at any time.** A changing call commits on its own before one of its steps when
  the dirty cap is reached, or when it would otherwise answer "no space" and a commit helps: released blocks
  come back, or a large transaction stops weighing on the reservation. This happens in ordinary use, not only
  on a full volume, so **a commit can fall between any two library calls**.
- **What must be atomic has to be one call.** Never create an object and then fix it in a second call: a power
  cut could keep the first without the second. `senfs_create` takes the mode (with the type), owner, group
  and device number in `init`, and a symlink's target, and makes the object complete in one step.
  `senfs_setattr` changes mode, owner, group, times and flags together when its mask names them together.
  A call of several steps (a large write, a truncate, a clone of a range, deleting a large file) can be cut
  between its steps: every state is consistent, but a write may have reached only its first blocks. Content
  that must appear whole or not at all is written under another name and renamed.
- **What a commit guarantees.** When `senfs_sync` returns 0, everything done before it, data and metadata of
  all files, is durable, and the device holds exactly one whole generation. `fsync` of one file is therefore
  a commit of everything. A power cut leaves the state of the last commit that completed: if an operation
  survived, every operation before it survived too.
- **Unmount.** `senfs_sync`, then `senfs_unmount`. `senfs_unmount` alone drops what is not committed.
- **Owners, modes, times.** The library stores uid, gid and mode in the inode and returns them; it checks no
  permissions. The driver passes the caller's uid and gid in the `init` attributes of `senfs_create` and
  does the permission checks itself. Times come from the `now` hook.
- **Names.** Calls take an inode number and one name. The driver walks a path with `senfs_lookup`, which also
  answers `.` and `..`.

### Open files

The library has no file handles. The driver counts opens per inode number:

- `senfs_unlink(fs, dir, name, len, flags)`, `senfs_rename(...)` over an existing file and
  `senfs_clone_file(...)` over an existing file take `SENFS_KEEP_OPEN`: pass it when the inode that loses its
  name is open. The name goes at once; the inode stays readable and writable by number.
- When the last handle of such an inode closes, call `senfs_reap(fs, ino)`: that frees its space.
- Without the flag these calls free the inode themselves. If freeing fails half-way (an I/O error) the call
  has still succeeded: the name is gone, and the rest is finished by a later `senfs_reap` or by
  `senfs_recover` at the next mount.
- After a crash nobody has anything open: `senfs_recover` deletes every inode without a name.
- If one deletion or truncate cannot be finished (a node cannot be read, the volume is damaged there),
  `senfs_recover` finishes all the others and then returns that error; the one it left is tried again at the
  next mount. No memory, no space and a sticky error stop it at once.
- A removed directory is deleted at once; a handle on it then gets `SENFS_ERR_NOENT`.
- The kernel's page cache of mapped files (`fs/pagecache.c`) opens a second handle per cached file
  (`fsd_map_open`), so a mapped file keeps its inode when it loses its name. The inode number names the file for
  the cache: SenFS does not give a number out again within a mount.

### Growing

A device may be larger than the volume; a mount leaves it so. `senfs_grow(fs, new_total_blocks)` makes the
volume take in more of it, up to what the device's `size` says now. It commits what is pending, grows in one
commit of its own, and leaves a transaction open if one was. The same size does nothing. Errors:
`SENFS_ERR_INVAL` (smaller than the volume or larger than the device), `SENFS_ERR_ROFS`, `SENFS_ERR_NOMEM`,
`SENFS_ERR_NOSPC`, `SENFS_ERR_IO` or the sticky error; the volume then keeps its old size. A full volume can
grow: the reserve pays for it.

**A grown volume is refused by a SenOS build from before this call existed, also by one started through a
rollback to the other system slot.** Whoever calls it decides that for the user. Such a build reports
`SENFS_ERR_NOTSUP` (the driver logs "a SenFS volume of a newer version", the VFS "the disk was not changed and is
not used") and boots with only `/proc` and `/dev`; a littlefs build finds no file system, leaves the disk
alone because it is not blank, and suggests `mkfs --erase-disk`. Neither writes to the volume by itself, so the
files stay intact; `mkfs --erase-disk` destroys them. A confirmed slot is not checked, so such a boot is not
rolled back; a system on trial that cannot mount the volume is not confirmed
(in SenOS: `docs/updates.md`, "The data partition and the trial").

## 5. Errors

Many operations share one uncommitted transaction and each has already told its caller that it succeeded.
The library therefore keeps failures small:

| What happened | Result |
|---|---|
| refused before anything changed: no space (`SENFS_ERR_NOSPC`, decided by reservation), a bad argument, a name that exists | nothing changed |
| a failure in the middle of a changing call: a tree node cannot be read or fails verification, no memory | the call returns the error and **undoes only itself**; every earlier operation, committed or not, is intact; the transaction stays open. A call of several steps (a large write, truncate, clone of a range, deleting a large file) keeps the steps that completed |
| a data block fails its checksum, or the device cannot read it | the call that needed it (a read, or a write or truncate that keeps part of the block) returns `SENFS_ERR_IO` and the `data_error` hook is told; nothing else is affected. A failed read leaves no unverified data in the caller's buffer |
| a commit fails before it writes anything (no memory, a tree node cannot be read) | the commit returns the error (a changing call that committed on its own returns it, and has not started the step); the transaction is as it was, stays open and can be committed again |
| `SENFS_ERR_AGAIN` | only with a delayed reservation: write out what is held, commit, repeat the call ([senfs-design.md](senfs-design.md#8-transactions-and-space-reservation), "Delayed writes") |
| a write or flush fails during a commit, or a write of the write buffer | **sticky `SENFS_ERR_IO`**: what was not committed is lost, the volume takes no more changes |
| the device returns `SENFS_ERR_NODEV` anywhere | **sticky `SENFS_ERR_NODEV`**, the same |
| the commit finds its allocation metadata damaged | **sticky `SENFS_ERR_NEEDS_REPAIR`**, the same; run `senfs repair` from the host |

In the sticky state `senfs_error(fs)` returns the reason, every changing call and every commit return it,
and reads keep working where they can and show the last committed content. When it is a read that finds the
device gone, that call returns `SENFS_ERR_NODEV` and the uncommitted changes are dropped by the next call that
looks at the volume, before it returns anything; the transaction is closed then, so `senfs_tx_abort` may
answer `SENFS_ERR_INVAL`. The device then holds the last committed
generation, or, after a failed superblock write, possibly the next one, complete either way. The way out is
unmount and mount.

A tree node that fails verification makes the calls that need it fail with `SENFS_ERR_CORRUPT`; the volume
stays writable elsewhere. `senfs_stat` counts such calls (`corrupt_seen`): a non-zero value is a reason to
tell the user to check the disk.

**What to report as free space.** `avail_blocks`, not `free_blocks`: the second includes the delete reserve and
what a reservation keeps back, which no program can write. A `statfs` gives `avail_blocks` as the blocks
available to programs.

## 6. How long the lock is held

- **Data is written as the call runs**, straight to newly allocated blocks; it is not kept for the commit.
  A write of n blocks does n block writes under the lock.
- **A commit writes the dirty tree nodes, flushes, writes one superblock block, flushes again.** The number
  of nodes is at most the dirty cap, plus what the last step added (some tens), plus the nodes of the
  free-space tree the commit itself changes (at most that tree's size; a few in practice), in blocks of
  4 KiB. The first flush also has to push out the data written since the last commit.
- **The dirty cap is the knob**: `dirty_bytes` in the mount options, in 4 KiB nodes, at least 8 nodes. A
  smaller cap means more, smaller commits.
- A commit is one call and cannot be split to release the lock in between.

Measured commit sizes are in section 7 (`test_limits`); what checksums add per commit is in
[senfs-design.md section 10](senfs-design.md#10-checksums-and-scrub).

**A write-back cache** holds data back with `senfs_delayed_reserve` when it takes it and hands it over with
`senfs_delayed_release` and `senfs_write_delayed`. Before every commit it must hand over all it holds: the
library refuses the commit while anything is reserved, but cannot know of data that was never reserved. With
something reserved, pass `SENFS_KEEP_OPEN` to rename and unlink and call `senfs_reap` yourself.

## 7. Memory settings

`wbuf_bytes` is the write buffer
([senfs-design.md, "Write buffer"](senfs-design.md#write-buffer)): 512 KiB gives four slots of 128 KiB, 128 KiB
two of 64 KiB. It comes from the memory hooks at mount and is not counted in `cache_bytes`. A driver that sets
it must know two things: `senfs_write` may succeed for data that only a later call sends to the device, and
`senfs_read` may write.

`cache_bytes` is the target size of the node cache (clean nodes are evicted above it), `dirty_bytes` the
dirty cap. Each node takes 4136 bytes. Fixed memory per mount is about 20 KiB (the volume structure, eight
small buffers, the hash table), plus the buffer file data is written from: `max_blocks` times 4 KiB, at most
`SENFS_MAX_WRITE_RUN` of them (128 KiB from 32 up, nothing extra at 1). It is allocated at mount; when that fails the library tries half the
size, down to none, and writes in shorter runs instead of failing the mount. Reads still use `max_blocks`.
To these come the copies a savepoint keeps while one step runs (one node each for the
dirty nodes that step changes, some tens at most). The cache is a target, not a hard limit: dirty nodes are
never evicted, so the peak is the cache target, or the dirty cap plus one step and one commit, whichever is
larger. With the smallest settings `test_limits` measures a peak of 558 KiB under a file workload with
`max_blocks` 64, of which 256 KiB are the write buffer.

A commit writes at most the dirty cap plus about 80 nodes (one step and the commit's own changes).

| Machine | `cache_bytes` | `dirty_bytes` | Nodes per commit: bound | measured (mean, most) |
|---|---|---|---|---|
| smallest that works | 256 KiB (64 nodes, the minimum) | 32 KiB (8 nodes, the minimum) | 88 (0.35 MiB) | 13, 19 |
| 128 MB of RAM | 2 MiB | 256 KiB (64 nodes) | 144 (0.6 MiB) | 36, 55 |
| 2 GB of RAM | 32 MiB (the default) | 2 MiB (512 nodes) | 592 (2.3 MiB) | 36, 55 (the test commits every 100 operations) |

The defaults (32 MiB and 16 MiB) suit a host tool, not a kernel that wants short commits: set both.

## 8. Checking a volume

- `senfs_scrub_start` / `senfs_scrub_step` / `senfs_scrub_end` verify every tree node and every data block
  in steps of a bounded number of block reads, with memory for three blocks. This is the check to run inside
  the kernel, in the background, and it needs no transaction.
- A step that returns `SENFS_ERR_NOMEM` can be repeated; it continues where it was. When the checksum tree
  itself cannot be read or is damaged, the data blocks it should vouch for are not reported as damaged and not
  counted: the scrub goes on, and the step that sets `done` returns `SENFS_ERR_IO` or `SENFS_ERR_CORRUPT`.
- `senfs_check` and `senfs_repair` need three bytes of memory per block of the volume. They are meant for
  the host tool (`senfs check`, `senfs repair`) and should not be called from the kernel.

## 9. Calls a driver uses

`senfs_probe`, `senfs_mkfs`, `senfs_mount`, `senfs_unmount`, `senfs_stat`, `senfs_error`,
`senfs_grow`, `senfs_tx_begin`, `senfs_sync`, `senfs_recover`, `senfs_needs_recovery`, `senfs_reap`; `senfs_lookup`, `senfs_getattr`,
`senfs_setattr` (mode, owner, times, size), `senfs_create` (file, directory, symlink, device node),
`senfs_link`, `senfs_unlink`, `senfs_rmdir`, `senfs_rename`, `senfs_readlink`, `senfs_readdir`;
`senfs_read`, `senfs_write`; `senfs_clone_range`, `senfs_clone_file`, `senfs_exclusive_bytes`;
`senfs_xattr_set`, `senfs_xattr_get`, `senfs_xattr_remove`, `senfs_xattr_list`; `senfs_path_of`; the scrub
calls. Each is described at its declaration in `include/senfs.h`.
