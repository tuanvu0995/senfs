# SenFS

A copy-on-write file system, written for [SenOS](https://github.com/tuanvu0995/SenOS): a library in C, with no
dependencies, that a kernel or a program embeds.

**SenFS is a young hobby project. It comes with no warranty and no promise for your data: keep a copy of
anything you care about.** The on-disk format has a version number (1); the code is changing.

## What works

- Files and directories with owners and modes, hard links, symbolic links, extended attributes, sparse files.
- Copy-on-write: nothing that the last commit refers to is overwritten. A power cut leaves the volume as the
  last complete commit left it; there is no journal to replay.
- Clones: a copy of a file or of a range takes no data space until one side changes.
- Checksums on all metadata and, unless turned off at format time, on all file data; scrub reads and checks
  everything.
- "No space" is answered before an operation changes anything, and deleting works on a full volume.
- A checker, a deliberately narrow repair, and growing a volume.
- `senfs`, a tool that formats, checks, reads and writes disk images on the host.

## What does not work yet

- No snapshots, compression, encryption or quotas, and one copy of each block: damage is detected, not healed.
- Volumes can grow but not shrink.
- One lock per volume: the library is single-threaded and the caller serialises every call.
- Small writes are slow: each one goes to newly allocated blocks while the call runs, so a program that
  appends a little at a time pays several device writes per block and leaves its file in many pieces.
- The checker and repair need memory per block of the volume.
- It has been tested by its own tests and, under SenOS, mostly in virtual machines. It has no history of use
  on real disks.

## Build and test

A C11 compiler and `make`; the tests of the tool also need Python 3. It is developed with Clang on macOS.

```sh
make tool        # build/senfs
make test        # library, tool and all tests, normal and sanitizer builds; several minutes
```

`make test` needs no root and no device: the tests run on images in memory and in temporary files.
What each test covers: [senfs-design.md, "Tool and tests"](docs/senfs-design.md#14-tool-and-tests).

## Using the library

Compile the files in `src/` and include `include/senfs.h`, the only public header. The library calls nothing
from a C library but `memcpy`, `memmove`, `memset` and `memcmp`. The host gives it:

- a **block device** (`struct senfs_bdev`): read and write of 4096-byte blocks, `flush`, which must not return
  before what was written is on the medium, and the size;
- **memory** (`struct senfs_mem`): `alloc` and `free`; `alloc` may fail at any time;
- **a lock** of its own around every call on one mounted volume, and, if it wants timestamps, a clock.

How a file system driver uses it, with the rules for commits and errors: [senfs-driver.md](docs/senfs-driver.md).

## Contents

| Folder | Content |
|---|---|
| `include/` | the public interface |
| `src/` | the library |
| `tool/` | the `senfs` host tool |
| `tests/` | tests, and an image of format version 1 that must stay readable |
| `docs/` | [design](docs/senfs-design.md), [on-disk format](docs/senfs-format.md), [driver guide](docs/senfs-driver.md), [tool](docs/senfs-tool.md) |

## Licence

Copyright (C) 2026 Pixalab Team. SenFS, that is everything in this repository, is free software under the GNU
Lesser General Public License, version 2.1 or, at your option, any later version (`LGPL-2.1-or-later`), and
comes without any warranty: see [LICENSE](LICENSE).
