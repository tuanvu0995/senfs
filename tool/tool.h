/* Shared by the source files of the senfs host tool. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "senfs.h"

#define ULL(x) ((unsigned long long)(x))

/* Exit codes. They are part of the interface: scripts depend on them (docs/senfs-tool.md). */
enum {
    XC_OK = 0,
    XC_USAGE = 1,                             /* wrong command line, or a request that makes no sense */
    XC_NOT_FOUND = 2,                         /* a path inside the image does not exist */
    XC_EXISTS = 3,                            /* something is in the way: a name, a directory, data on the target */
    XC_NO_SPACE = 4,
    XC_DAMAGED = 5,                           /* not a SenFS image, or a damaged one */
    XC_HOST = 6,                              /* a host file, the image file included, cannot be read or written */
    XC_NEEDS_RECOVERY = 7                     /* a forced stop left unfinished work (check, --no-recover) */
};

struct options {
    bool has_offset, has_size;
    uint64_t offset, size;                   /* the volume inside the image, bytes */
    uint64_t create;                         /* mkfs: make an image file of this many bytes first */
    uint64_t generation;                     /* read-only commands: look at this older state */
    bool no_recover, parents, recursive, longform, force, write, rebuild_checksums, no_checksums, brief;
    bool has_mode;
    uint32_t uid, gid, mode;
    const char *label, *uuid;
};

struct image {
    int fd;
    const char *path;
    uint64_t base;                           /* first byte of the volume in the image file */
    uint64_t bytes;                          /* size of the volume's space */
    uint64_t file_bytes;                     /* size of the whole image file */
    bool ab;                                 /* the volume is the data partition of an A/B system disk */
    uint64_t blocks;                         /* the same in whole 4096-byte blocks */
    bool host_error;                         /* reading or writing the image file itself failed */
    struct senfs_bdev dev;
    struct senfs *fs;                        /* set by image_mount */
};

/* ---- image.c ---- */

/* Print one line "senfs: ..." on stderr and return `code`. */
int say(int code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* The same for a library error `r` met while doing `what` to `path`; picks the exit code. */
int say_error(const struct image *im, const char *what, const char *path, int r);

struct senfs_mem tool_mem(void);
int64_t tool_now(void *ctx);
/* Open the image file and find the volume in it: --offset/--size, else the data partition of an A/B system
 * disk, else the whole file. Returns an exit code. */
int image_open(struct image *im, const char *path, const struct options *o, bool write);
/* Mount what image_open found. For writing: refuses a volume whose newest state is damaged; finishes the work
 * a forced stop left, or refuses with XC_NEEDS_RECOVERY under --no-recover; opens a transaction. */
int image_mount(struct image *im, const struct options *o, bool write);
/* Commit when status is XC_OK, else drop what is not committed; unmount and close. Returns the exit code. */
int image_finish(struct image *im, int status, bool write);
int image_is_blank(struct image *im, bool *blank);
/* Lock the whole image file for this process. Refuses when another program holds a lock on it. */
int image_lock(struct image *im);
/* Make the image file `bytes` long, never shorter, and durable. */
int image_extend(struct image *im, uint64_t bytes);
/* Set the size of the data partition in an A/B disk's superblock, durably. */
int image_set_data_size(struct image *im, uint64_t data_size);
void image_close(struct image *im);

/* ---- commands: each gets its positional arguments after IMAGE ---- */

/* files.c */
int cmd_ls(struct image *im, const struct options *o, int argc, char **argv);
int cmd_cat(struct image *im, const struct options *o, int argc, char **argv);
int cmd_get(struct image *im, const struct options *o, int argc, char **argv);
int cmd_mkdir(struct image *im, const struct options *o, int argc, char **argv);
int cmd_rm(struct image *im, const struct options *o, int argc, char **argv);
int cmd_mv(struct image *im, const struct options *o, int argc, char **argv);
int cmd_chown(struct image *im, const struct options *o, int argc, char **argv);
int cmd_chmod(struct image *im, const struct options *o, int argc, char **argv);
int cmd_clone(struct image *im, const struct options *o, int argc, char **argv);
int cmd_df(struct image *im, const struct options *o, int argc, char **argv);
/* put.c */
int cmd_put(struct image *im, const struct options *o, int argc, char **argv);
/* rescue.c */
int cmd_scrub(struct image *im, const struct options *o, int argc, char **argv);
int cmd_extract(struct image *im, const struct options *o, int argc, char **argv);
int cmd_repair(struct image *im, const struct options *o);
/* grow.c */
int cmd_grow(struct image *im, const struct options *o, int argc, char **argv);
/* dump.c */
int cmd_dump(struct image *im, const struct options *o);

/* ---- paths inside the image (files.c) ---- */

/* Paths start with '/'; symbolic links are not followed. These return a library error. */
int path_find(struct senfs *fs, const char *path, uint64_t *ino);
/* The directory that holds the last component, and that component. With `make`, missing directories on the
 * way are created with mode 0755 and o's owner. */
int path_parent(struct senfs *fs, const char *path, bool make, const struct options *o, uint64_t *dir,
                const char **leaf, size_t *leaf_len);
/* The directory at `path`, created if it is missing (its parents too, with `make`). */
int path_make_dir(struct senfs *fs, const char *path, bool make, const struct options *o, uint32_t mode,
                  uint64_t *ino);
/* True when `s` is a decimal number up to max with nothing behind it (or the character *end points at). */
bool parse_number(const char *s, uint64_t max, uint64_t *out, const char **end);
bool parse_mode(const char *s, uint32_t *mode);
/* A number of bytes above zero, optionally followed by K, M or G. */
bool parse_size(const char *s, uint64_t *out);
