# The senfs host tool

`senfs` works on SenFS volumes in disk images from the host, without the kernel and without mounting: format,
copy files and trees in and out, change them, check, rescue, repair. It replaces `lfsput`, which only knew
littlefs. Do not use it on an image that a virtual machine is running from.

```sh
make tool                                              # builds build/senfs
cc -std=c11 -O2 -Iinclude -Isrc -o senfs src/*.c tool/*.c      # the same, without make
```

The second line is all there is to it: a C11 compiler, no other dependency. Somebody who carries the tool
elsewhere needs `include/senfs.h`, `src/*.c`, `src/*.h`, `tool/*.c` and `tool/tool.h`.

## 1. Commands

`senfs COMMAND IMAGE ...`; options may stand anywhere, `--` ends them. Paths inside the image start with `/`;
symbolic links in them are not followed.

| Command | What it does |
|---|---|
| `mkfs IMAGE [--create N[K\|M\|G]] [--label NAME] [--uuid HEX] [--no-checksums] [--force]` | format. `--create` makes a new image file first. Defaults: no label, a random UUID, data checksums on. A target that is not blank is refused unless `--force` is given; blank means that the first 2 MB and the last 64 KB are zero, the rule the kernel uses |
| `put IMAGE HOSTFILE /PATH [--parents] [--uid N] [--gid N] [--mode OCTAL]` | copy a host file in, replacing what has that name. Defaults: owner 0:0, mode 0644, whatever the host file has. `--parents` makes missing directories, mode 0755, same owner. Never formats |
| `put -r IMAGE HOSTDIR /PATH [...]` | copy the content of a host directory into `/PATH`, which is made if it is missing. Existing directories are kept and filled, existing files replaced. Files get the mode, directories the mode plus search permission where it has read permission (0755 by default); symbolic links are copied as links |
| `get IMAGE /PATH HOSTFILE` | copy a file out. The host file is only replaced once everything was read |
| `cat IMAGE /PATH` | write a file to standard output |
| `ls IMAGE [/PATH] [-l]` | names; `-l`: type and mode, links, uid, gid, size, time of change (UTC), name |
| `mkdir IMAGE /PATH [-p] [--uid N] [--gid N] [--mode OCTAL]` | `-p`: parents too, and no error if it exists |
| `rm IMAGE /PATH [-r]` | remove a file or an empty directory; `-r`: with everything in it |
| `mv IMAGE /OLD /NEW` | rename. `/NEW` is the new name itself; a file that has it is replaced |
| `chown IMAGE UID:GID /PATH`, `chmod IMAGE OCTAL /PATH` | owner, permission bits |
| `clone IMAGE /SRC /DST` | copy a file without copying its data |
| `df IMAGE` | label and space |
| `check IMAGE` | verify the whole structure. Never writes |
| `scrub IMAGE` | read and verify every tree node and data block; names damaged files |
| `extract IMAGE HOSTDIR` | copy out everything that can be read, skipping and naming the rest. Below `HOSTDIR` nothing is written through a symbolic link that is already there: such an entry is skipped and named |
| `repair IMAGE [--write] [--rebuild-checksums] [--generation N]` | [senfs-design.md section 11](senfs-design.md#11-repair); without `--write` it only reports |
| `grow IMAGE [SIZE[K\|M\|G]]` | make the volume larger (section 2.1). Never shrinks anything |
| `dump IMAGE [--brief]` | the superblocks and trees in readable form |

`get`, `cat`, `ls`, `df`, `check`, `scrub`, `extract` and `dump` take `--generation N` to look at an older state.

**Atomic.** `put` of a file is all or nothing: until it is complete the name holds what it held before, also
when the tool is killed. A `put -r` or `rm -r` that is killed can leave part of the tree done, each file whole.
A command that fails leaves the volume as it was, except that a very large `put -r` or `rm -r` may keep a part
that had to be committed on the way.

## 2. Which part of the image

1. `--offset BYTES` and `--size BYTES`, plain numbers: exactly that part. The offset is a multiple of 512;
   without `--size` the volume may use the rest of the file.
2. Otherwise, if the image starts with the superblock of an A/B system disk (magic `C3OSDSK2`, format 2):
   its data partition. A disk with the old format 1, a damaged superblock or a partition that
   reaches beyond the end of the file is refused, also by `mkfs --force`.
3. Otherwise the whole file.

Sizes are rounded down to whole blocks of 4096 bytes.

### 2.1 Growing

`senfs grow IMAGE SIZE` makes the whole image file `SIZE` bytes long and the volume fill it; without `SIZE`
the volume fills the space the image already has. Files stay as they are.

**A grown disk is refused by a SenOS build from before this feature, also by one started through a rollback to
the other system slot.** The command says so before it writes anything; a grow that is refused or has nothing
to do writes nothing. What such a build does (established by reading its code, not by running it):

- Neither a build with the SenFS driver nor an older one with littlefs as default formats, repairs or writes to
  the data partition by itself. The files stay intact, and a newer SenOS reads them.
- It boots with only `/proc` and `/dev`: no files, no accounts, root on the console without a password. The
  message is in the kernel log.
- A confirmed slot is not checked again, so growing causes no rollback by itself. A system on trial that cannot
  mount the volume is not confirmed and rolls back, possibly to a slot that cannot mount it either
  (in SenOS: `docs/updates.md`, "The data partition and the trial").
- **Do not run `mkfs --erase-disk` there.** It formats without looking, and the littlefs builds suggest it
  ("To erase it and start fresh, run: mkfs --erase-disk").

- In an A/B system disk the data partition must be the last area (the only layout a valid disk superblock
  allows). Its `data_size` is raised and the superblock's CRC written again, in one 4 KiB write. The system
  slots are not touched.
- With `--offset` or `--size` the A/B superblock is left alone. With `--size`, give no `SIZE`: the volume fills
  the bytes `--size` names, which must be inside the file already.
- The steps are: make the file longer, raise `data_size`, grow the volume, each durable before the next. A
  stop between any two leaves a disk that mounts with all its files, and the same command finishes the job.
- A volume never written to since `mkfs` gets one more generation before the file is made longer, so that it
  can still be found then.
- The image is locked (`fcntl`) while the command runs, and refused when another program holds a lock on it.
  This sees only programs that lock: whether an emulator does depends on the emulator and the host. **Do not
  grow the disk of a running machine.**
- An image that needs recovery is recovered first, or refused with `--no-recover`, as by every writing command.

## 3. An image from a machine that was stopped by force

Quitting the virtual machine is a power cut for the volume. That is not damage: the last commit is intact, and
at most some deletions are unfinished. Every writing command finishes them first, as a mount does, and then
does its work. `check` reports such an image with exit code 7 and changes nothing. With `--no-recover` a
writing command refuses it with exit code 7 instead.

A writing command refuses an image whose newest state is damaged (exit code 5), because writing would give
that state up; reading commands show the newest state that is intact.

## 4. Exit codes

| Code | Meaning |
|---|---|
| 0 | done; `check`: clean |
| 1 | wrong command line, or a request that makes no sense (a directory into itself, a name that is too long) |
| 2 | a path in the image does not exist, or a part of it is not a directory |
| 3 | something is in the way: the name exists, is a directory, or a directory is not empty; `mkfs`: not blank |
| 4 | no space on the volume |
| 5 | not a SenFS volume, or damaged (structure or data) |
| 6 | a host file or the image file cannot be read or written; `put -r`: something was skipped |
| 7 | the image needs recovery (`check`, or a writing command with `--no-recover`) |

Errors are lines on standard error that start with `senfs: `, normally one.

## 5. Tests

`make test-tool` runs `test_tool.py` (Python 3, standard library) on the normal and the
sanitizer build: every command and every exit code, trees compared byte for byte, volumes inside a system disk
and inside a foreign layout, damaged and foreign images, images with unfinished work, and the tool killed in
the middle of a `put`.
