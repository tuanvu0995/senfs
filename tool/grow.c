/* senfs tool: grow, a volume takes in more of its image. In an A/B system disk the data partition, which is
 * the last area of the disk, grows with it. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <stdlib.h>
#include "tool.h"

#define BLOCK 4096u

/* What a grow is going to do, worked out before anything is written. */
struct plan {
    uint64_t file;                           /* bytes the image file is to have */
    uint64_t space;                          /* bytes the volume may then take */
    uint64_t total;                          /* blocks the volume has now */
};

static int plan_grow(struct image *im, const struct options *o, int argc, char **argv, struct plan *p)
{
    struct senfs_info info;

    p->file = im->file_bytes;
    if (argc) {
        if (!parse_size(argv[0], &p->file)) return say(XC_USAGE, "'%s' is not a size", argv[0]);
        if (o->has_size) return say(XC_USAGE, "with --size the volume fills that many bytes: give no SIZE");
        if (p->file < im->file_bytes) {
            return say(XC_USAGE, "%s has %llu bytes; grow never makes it shorter", im->path, ULL(im->file_bytes));
        }
    }
    p->space = o->has_size ? o->size : p->file - im->base;
    if (im->ab && p->space < im->bytes) p->space = im->bytes;
    senfs_stat(im->fs, &info);
    p->total = info.total_blocks;
    if (argc && p->space / BLOCK < p->total) {
        return say(XC_USAGE, "%s: the volume is larger than that already", im->path);
    }
    return XC_OK;
}

/* The steps are ordered so that a stop between any two leaves a disk that mounts with all its files, and the
 * same command finishes the job: the file is made longer, then the partition, then the volume. */
static int do_grow(struct image *im, const struct plan *p)
{
    uint64_t blocks = p->space / BLOCK;
    struct senfs_info info;
    int status, r;

    /* A volume that was never written to has its only superblock where half its size says. Once the image is
     * longer nothing would look there, so write one more generation, which lands at the start, first. */
    senfs_stat(im->fs, &info);
    if (info.generation == 1) {
        struct senfs_attr root;

        r = senfs_getattr(im->fs, SENFS_ROOT_INO, &root);
        if (!r) r = senfs_setattr(im->fs, SENFS_ROOT_INO, SENFS_SET_MODE, &root);
        if (!r) r = senfs_sync(im->fs);
        if (r) return say_error(im, "grow", im->path, r);
    }

    status = image_extend(im, p->file);
    if (!status && im->ab && blocks * BLOCK > im->bytes) status = image_set_data_size(im, blocks * BLOCK);
    if (status) return status;
    im->bytes = p->space;
    im->blocks = blocks;                     /* what the device's size() answers from now on */
    r = senfs_grow(im->fs, blocks);
    if (r) return say_error(im, "grow", im->path, r);
    printf("%s: grown from %llu to %llu blocks of 4096 bytes\n", im->path, ULL(p->total), ULL(blocks));
    return XC_OK;
}

int cmd_grow(struct image *im, const struct options *o, int argc, char **argv)
{
    struct plan p;
    int status;

    /* Look first: a grow that is refused, or has nothing to do, must write nothing, and whoever runs the
     * command must have been told what it means before the first write. */
    status = image_mount(im, o, false);
    if (!status) status = plan_grow(im, o, argc, argv, &p);
    if (im->fs) senfs_unmount(im->fs);
    im->fs = NULL;
    if (status) return status;
    if (p.space / BLOCK <= p.total) {
        printf("%s: the volume already fills its space (%llu blocks of 4096 bytes); nothing was written\n", im->path,
               ULL(p.total));
        return XC_OK;
    }
    printf("warning: once grown, this disk is refused by an older SenOS, also one started by a rollback to the "
           "other system slot: its files cannot be reached from there but stay intact, and a newer SenOS reads "
           "them; never run 'mkfs --erase-disk' there, even if it is suggested\n");
    if (fflush(stdout)) return say(XC_HOST, "cannot write to standard output");
    status = image_mount(im, o, true);       /* recovers first, when the volume needs it */
    return status ? status : do_grow(im, &p);
}
