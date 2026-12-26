/* senfs tool: commands for damaged or suspect images: scrub, extract, repair. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#define _DARWIN_C_SOURCE        /* O_NOFOLLOW on macOS */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tool.h"

/* ---- extract: copy a tree out of an image, skipping what cannot be read ---- */

static const char *reason(int r)
{
    return r == SENFS_ERR_IO ? "damaged data" : r == SENFS_ERR_CORRUPT ? "damaged structure"
         : r == SENFS_ERR_NOENT ? "its inode is missing" : "cannot be read";
}

static unsigned extracted, skipped;

/* Below the folder the user named (`top` is that folder itself) nothing is written through a symbolic link that
 * is already on the host: an earlier extraction may have left one that leads anywhere. */
static void extract(struct senfs *fs, uint64_t ino, const char *inside, const char *host, bool top)
{
    struct stat at;
    static char buf[1 << 16];
    struct senfs_dir_cursor cur = { 0 };
    struct senfs_dirent e;
    struct senfs_attr a;
    char target[SENFS_SYMLINK_MAX + 1];
    size_t got, len;
    int r = senfs_getattr(fs, ino, &a);

    if (r) {
        printf("skipped %s: %s\n", inside, reason(r));
        skipped++;
        return;
    }
    if ((a.mode & SENFS_S_IFMT) == SENFS_S_IFDIR) {
        if (mkdir(host, 0755)) {
            if (errno != EEXIST) {
                perror(host);
                skipped++;
                return;
            }
            if (!top && (lstat(host, &at) || !S_ISDIR(at.st_mode))) {
                printf("skipped %s: %s is there and is not a folder\n", inside, host);
                skipped++;
                return;
            }
        }
        while ((r = senfs_readdir(fs, ino, &cur, &e)) == 0) {
            size_t need_in = strlen(inside) + e.name_len + 2, need_host = strlen(host) + e.name_len + 2;
            char *child_in = malloc(need_in), *child_host = malloc(need_host);

            if (child_in && child_host) {
                snprintf(child_in, need_in, "%s/%s", strcmp(inside, "/") ? inside : "", e.name);
                snprintf(child_host, need_host, "%s/%s", host, e.name);
                extract(fs, e.ino, child_in, child_host, false);
            }
            free(child_in);
            free(child_host);
        }
        if (r != SENFS_ERR_NOENT) {
            printf("directory %s could not be listed completely: %s\n", inside, reason(r));
            skipped++;
        }
    } else if ((a.mode & SENFS_S_IFMT) == SENFS_S_IFLNK) {
        if (senfs_readlink(fs, ino, target, sizeof(target) - 1, &len) || (target[len] = 0, symlink(target, host))) {
            printf("skipped symlink %s\n", inside);
            skipped++;
        } else {
            extracted++;
        }
    } else if ((a.mode & SENFS_S_IFMT) == SENFS_S_IFREG) {
        int fd = open(host, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0666);
        FILE *out = fd < 0 ? NULL : fdopen(fd, "wb");
        uint64_t off = 0;

        if (!out) {
            printf("skipped %s: cannot write %s: %s\n", inside, host, strerror(errno));
            if (fd >= 0) close(fd);
            skipped++;
            return;
        }
        while ((r = senfs_read(fs, ino, off, buf, sizeof(buf), &got)) == 0 && got) {
            fwrite(buf, 1, got, out);
            off += got;
        }
        fflush(out);
        if (!r && fchmod(fd, a.mode & 0777)) perror(host);
        fclose(out);
        if (r) {
            /* Never leave a partial file that looks whole. */
            remove(host);
            printf("skipped %s: unreadable at offset %llu (%s)\n", inside, ULL(off), reason(r));
            skipped++;
        } else {
            extracted++;
        }
    } else {
        printf("skipped %s: not a file, directory or symlink\n", inside);
        skipped++;
    }
}

int cmd_extract(struct image *im, const struct options *o, int argc, char **argv)
{
    (void)o;
    (void)argc;
    extracted = skipped = 0;
    extract(im->fs, SENFS_ROOT_INO, "/", argv[0], true);
    printf("%u files and symlinks extracted, %u items skipped\n", extracted, skipped);
    return skipped ? say(XC_DAMAGED, "extract: %u items could not be copied", skipped) : XC_OK;
}

/* ---- repair ---- */

static void repair_log(void *ctx, const char *what, uint64_t a, uint64_t b, const char *name)
{
    (void)ctx;
    printf("%s: %llu %llu%s%s\n", what, ULL(a), ULL(b), name ? " " : "", name ? name : "");
}

int cmd_repair(struct image *im, const struct options *o)
{
    struct senfs_repair_opts ro = { .write = o->write, .rebuild_checksums = o->rebuild_checksums,
                                    .generation = o->generation, .log = repair_log, .now = tool_now };
    struct senfs_repair_result res;
    struct senfs_mem mem = tool_mem();
    int r = senfs_repair(&im->dev, &mem, &ro, &res);

    if (r && r != SENFS_ERR_CORRUPT) return say_error(im, "repair", im->path, r);
    if (!res.generation) return say(XC_DAMAGED, "%s: no usable SenFS state found", im->path);
    printf("generation %llu: %llu problems found", ULL(res.generation), ULL(res.problems_before));
    if (res.unreadable_nodes) {
        printf(", %llu tree nodes cannot be read: not repairable, nothing was written.\n"
               "Use 'senfs extract' to copy out what is readable, or '--generation N' to go back to an older state.\n",
               ULL(res.unreadable_nodes));
    } else if (!o->write) {
        printf("%s\n", res.problems_before ? "; nothing was written (run again with --write to repair)" : "");
    } else {
        printf("; free-space and shared trees %s, %llu changes to the file tree, %llu problems remain\n",
               res.rebuilt_space ? "rebuilt" : "kept", ULL(res.fixes), ULL(res.problems_after));
    }
    if (res.damaged_data) {
        printf("%llu data blocks are damaged and cannot be restored; the files are listed above.\n",
               ULL(res.damaged_data));
    }
    return r ? say(XC_DAMAGED, "repair: %s still has problems", im->path) : XC_OK;
}

/* ---- scrub ---- */

static void scrub_report(void *ctx, const struct senfs_scrub_error *e)
{
    (void)ctx;
    if (e->kind == SENFS_SCRUB_DATA) {
        printf("damaged data: %s (inode %llu), offset %llu, device block %llu\n", e->path ? e->path : "(no name)",
               ULL(e->ino), ULL(e->offset), ULL(e->block));
    } else if (e->ino || e->ino_last) {
        printf("damaged tree node: device block %llu of tree %u; inodes %llu to %llu cannot be read\n",
               ULL(e->block), e->tree, ULL(e->ino), ULL(e->ino_last));
    } else {
        printf("damaged tree node: device block %llu of tree %u\n", ULL(e->block), e->tree);
    }
}

int cmd_scrub(struct image *im, const struct options *o, int argc, char **argv)
{
    struct senfs_scrub_stats st;
    struct senfs_scrub *s;
    bool done = false;
    int r = senfs_scrub_start(im->fs, scrub_report, NULL, &s);

    (void)o;
    (void)argc;
    (void)argv;
    if (r) return say_error(im, "scrub", im->path, r);
    while (!r && !done) r = senfs_scrub_step(s, 1024, &done);
    senfs_scrub_stats(s, &st);
    senfs_scrub_end(s);
    if (r) return say_error(im, "scrub", im->path, r);
    printf("%llu tree nodes and %llu data blocks read: %llu damaged nodes, %llu damaged data blocks\n",
           ULL(st.nodes), ULL(st.data_blocks), ULL(st.bad_nodes), ULL(st.bad_data));
    return st.bad_nodes || st.bad_data ? say(XC_DAMAGED, "scrub: %s is damaged", im->path) : XC_OK;
}
