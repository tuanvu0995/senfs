/* senfs tool: looking at and changing files inside an image: ls, cat, get, mkdir, rm, mv, chown, chmod, clone, df;
 * and the path functions the other files use. Each command does one thing in one transaction, which
 * image_finish() commits. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "tool.h"

#define FMT(a) ((a)->mode & SENFS_S_IFMT)

/* ---- numbers and paths ---- */

bool parse_number(const char *s, uint64_t max, uint64_t *out, const char **end)
{
    uint64_t v = 0;

    if (*s < '0' || *s > '9') return false;
    for (; *s >= '0' && *s <= '9'; s++) {
        uint64_t digit = (uint64_t)(*s - '0');

        if (v > (max - digit) / 10) return false;
        v = v * 10 + digit;
    }
    *out = v;
    if (end) *end = s;
    return end || !*s;
}

bool parse_mode(const char *s, uint32_t *mode)
{
    uint32_t v = 0;

    if (!*s) return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '7') return false;
        v = v * 8 + (uint32_t)(*s - '0');
        if (v > 07777) return false;
    }
    *mode = v;
    return true;
}

/* The next component of *p; false at the end. Steps *p behind it. */
static bool component(const char **p, const char **name, size_t *len)
{
    const char *s = *p;

    while (*s == '/') s++;
    *name = s;
    while (*s && *s != '/') s++;
    *len = (size_t)(s - *name);
    *p = s;
    return *len > 0;
}

static bool more(const char *p)
{
    while (*p == '/') p++;
    return *p != 0;
}

int path_find(struct senfs *fs, const char *path, uint64_t *ino)
{
    const char *name;
    size_t len;
    int r = 0;

    *ino = SENFS_ROOT_INO;
    while (!r && component(&path, &name, &len)) r = senfs_lookup(fs, *ino, name, len, ino);
    return r;
}

static int make_dir(struct senfs *fs, uint64_t dir, const char *name, size_t len, const struct options *o,
                    uint32_t mode, uint64_t *ino)
{
    struct senfs_attr init = { .mode = SENFS_S_IFDIR | mode, .uid = o->uid, .gid = o->gid };

    return senfs_create(fs, dir, name, len, &init, NULL, 0, ino);
}

int path_parent(struct senfs *fs, const char *path, bool make, const struct options *o, uint64_t *dir,
                const char **leaf, size_t *leaf_len)
{
    *dir = SENFS_ROOT_INO;
    for (;;) {
        uint64_t next;
        int r;

        if (!component(&path, leaf, leaf_len)) return SENFS_ERR_INVAL;       /* the root has no name */
        if (!more(path)) return 0;
        r = senfs_lookup(fs, *dir, *leaf, *leaf_len, &next);
        if (r == SENFS_ERR_NOENT && make) r = make_dir(fs, *dir, *leaf, *leaf_len, o, 0755, &next);
        if (r) return r;
        *dir = next;
    }
}

int path_make_dir(struct senfs *fs, const char *path, bool make, const struct options *o, uint32_t mode,
                  uint64_t *ino)
{
    struct senfs_attr a;
    const char *leaf;
    uint64_t dir;
    size_t len;
    int r;

    *ino = SENFS_ROOT_INO;
    if (!more(path)) return 0;
    r = path_parent(fs, path, make, o, &dir, &leaf, &len);
    if (!r) r = senfs_lookup(fs, dir, leaf, len, ino);
    if (r == SENFS_ERR_NOENT) {
        /* Missing: the parent was found (or made), or this lookup fails again and says so. */
        r = path_parent(fs, path, make, o, &dir, &leaf, &len);
        return r ? r : make_dir(fs, dir, leaf, len, o, mode, ino);
    }
    if (!r) r = senfs_getattr(fs, *ino, &a);
    return r ? r : FMT(&a) == SENFS_S_IFDIR ? 0 : SENFS_ERR_EXIST;
}

/* ---- looking ---- */

static void print_entry(struct senfs *fs, uint64_t ino, const char *name, bool longform)
{
    static const char types[] = "?pc?d?b?-?l?s???";
    struct senfs_attr a;
    char target[SENFS_SYMLINK_MAX + 1], when[32] = "-";
    size_t len = 0;
    time_t t;
    struct tm tm;

    if (!longform) {
        printf("%s\n", name);
        return;
    }
    if (senfs_getattr(fs, ino, &a)) {
        printf("?????  (cannot be read)  %s\n", name);
        return;
    }
    t = (time_t)(a.mtime / 1000000000);
    if (a.mtime > 0 && gmtime_r(&t, &tm)) strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
    printf("%c%04o %3u %5u %5u %12llu %20s  %s", types[a.mode >> 12 & 15], a.mode & 07777, a.nlink, a.uid, a.gid,
           ULL(a.size), when, name);
    if (FMT(&a) == SENFS_S_IFLNK && !senfs_readlink(fs, ino, target, sizeof(target), &len)) {
        printf(" -> %.*s", (int)len, target);
    }
    printf("\n");
}

int cmd_ls(struct image *im, const struct options *o, int argc, char **argv)
{
    const char *path = argc ? argv[0] : "/";
    struct senfs_dir_cursor cur = { 0 };
    struct senfs_dirent e;
    struct senfs_attr a;
    uint64_t ino;
    int r = path_find(im->fs, path, &ino);

    if (!r) r = senfs_getattr(im->fs, ino, &a);
    if (r) return say_error(im, "ls", path, r);
    if (FMT(&a) != SENFS_S_IFDIR) {
        print_entry(im->fs, ino, path, o->longform);
        return XC_OK;
    }
    while (!(r = senfs_readdir(im->fs, ino, &cur, &e))) print_entry(im->fs, e.ino, e.name, o->longform);
    return r == SENFS_ERR_NOENT ? XC_OK : say_error(im, "ls", path, r);
}

/* Copy a file's content to a host stream. */
static int copy_out(struct image *im, const char *what, const char *path, FILE *out, const char *host)
{
    static char buf[1 << 16];
    uint64_t ino, off = 0;
    size_t got;
    int r = path_find(im->fs, path, &ino);

    while (!r) {
        r = senfs_read(im->fs, ino, off, buf, sizeof(buf), &got);
        if (r || !got) break;
        if (fwrite(buf, 1, got, out) != got) return say(XC_HOST, "cannot write %s: %s", host, strerror(errno));
        off += got;
    }
    if (r) return say_error(im, what, path, r);
    return fflush(out) ? say(XC_HOST, "cannot write %s: %s", host, strerror(errno)) : XC_OK;
}

int cmd_cat(struct image *im, const struct options *o, int argc, char **argv)
{
    (void)o;
    (void)argc;
    return copy_out(im, "cat", argv[0], stdout, "standard output");
}

/* Through a temporary file beside the target: a failure leaves an existing host file as it was. */
int cmd_get(struct image *im, const struct options *o, int argc, char **argv)
{
    const char *host = argv[1];
    char *tmp = malloc(strlen(host) + 32);
    FILE *out;
    int status;

    (void)o;
    (void)argc;
    if (!tmp) return say(XC_HOST, "out of memory");
    sprintf(tmp, "%s.senfs-%ld", host, (long)getpid());
    out = fopen(tmp, "wb");
    if (!out) {
        status = say(XC_HOST, "cannot write %s: %s", host, strerror(errno));
        free(tmp);
        return status;
    }
    status = copy_out(im, "get", argv[0], out, host);
    if (fclose(out) && !status) status = say(XC_HOST, "cannot write %s: %s", host, strerror(errno));
    if (!status && rename(tmp, host)) status = say(XC_HOST, "cannot write %s: %s", host, strerror(errno));
    if (status) remove(tmp);
    free(tmp);
    return status;
}

int cmd_df(struct image *im, const struct options *o, int argc, char **argv)
{
    struct senfs_info info;

    (void)o;
    (void)argc;
    (void)argv;
    senfs_stat(im->fs, &info);
    if (info.label[0]) printf("label %s\n", info.label);
    printf("generation %llu\n%12llu KiB total\n%12llu KiB free (of which %llu KiB wait to be reusable)\n"
           "%12llu KiB kept in reserve for deletions\n%12llu KiB available\n", ULL(info.generation),
           ULL(info.total_blocks * 4), ULL(info.free_blocks * 4), ULL((info.free_blocks - info.ready_blocks) * 4),
           ULL(info.reserve_blocks * 4), ULL(info.avail_blocks * 4));
    return XC_OK;
}

/* ---- changing ---- */

int cmd_mkdir(struct image *im, const struct options *o, int argc, char **argv)
{
    uint32_t mode = o->has_mode ? o->mode : 0755;
    const char *leaf;
    uint64_t dir, ino;
    size_t len;
    int r;

    (void)argc;
    if (o->parents) {
        r = path_make_dir(im->fs, argv[0], true, o, mode, &ino);
    } else {
        r = path_parent(im->fs, argv[0], false, o, &dir, &leaf, &len);
        if (!r) r = make_dir(im->fs, dir, leaf, len, o, mode, &ino);
    }
    return r ? say_error(im, "mkdir", argv[0], r) : XC_OK;
}

/* Remove a name and, for a directory with `recursive`, everything below it first. */
static int remove_tree(struct senfs *fs, uint64_t dir, const char *name, size_t len, bool recursive)
{
    struct senfs_dir_cursor cur = { 0 };
    struct senfs_dirent e;
    uint64_t ino;
    int r = senfs_unlink(fs, dir, name, len, 0);

    if (r != SENFS_ERR_ISDIR) return r;
    r = senfs_rmdir(fs, dir, name, len);
    if (r != SENFS_ERR_NOTEMPTY || !recursive) return r;
    r = senfs_lookup(fs, dir, name, len, &ino);
    while (!r) {
        r = senfs_readdir(fs, ino, &cur, &e);
        if (!r) r = remove_tree(fs, ino, e.name, e.name_len, true);
    }
    return r == SENFS_ERR_NOENT ? senfs_rmdir(fs, dir, name, len) : r;
}

int cmd_rm(struct image *im, const struct options *o, int argc, char **argv)
{
    const char *leaf;
    uint64_t dir;
    size_t len;
    int r = path_parent(im->fs, argv[0], false, o, &dir, &leaf, &len);

    (void)argc;
    if (!r) r = remove_tree(im->fs, dir, leaf, len, o->recursive);
    return r ? say_error(im, "rm", argv[0], r) : XC_OK;
}

int cmd_mv(struct image *im, const struct options *o, int argc, char **argv)
{
    const char *from, *to;
    size_t from_len, to_len;
    uint64_t from_dir, to_dir, ino;
    int r = path_find(im->fs, argv[0], &ino);

    (void)argc;
    if (!r) r = path_parent(im->fs, argv[0], false, o, &from_dir, &from, &from_len);
    if (r) return say_error(im, "mv", argv[0], r);
    r = path_parent(im->fs, argv[1], false, o, &to_dir, &to, &to_len);
    if (!r) r = senfs_rename(im->fs, from_dir, from, from_len, to_dir, to, to_len, 0);
    /* A directory onto a file: the file is what is in the way. */
    if (r == SENFS_ERR_NOTDIR && !path_find(im->fs, argv[1], &ino)) r = SENFS_ERR_EXIST;
    return r ? say_error(im, "mv", argv[1], r) : XC_OK;
}

int cmd_chown(struct image *im, const struct options *o, int argc, char **argv)
{
    struct senfs_attr a = { 0 };
    uint64_t uid, gid, ino;
    const char *end;
    int r;

    (void)o;
    (void)argc;
    if (!parse_number(argv[0], UINT32_MAX, &uid, &end) || *end != ':' ||
        !parse_number(end + 1, UINT32_MAX, &gid, NULL)) {
        return say(XC_USAGE, "chown takes UID:GID as two numbers, not '%s'", argv[0]);
    }
    a.uid = (uint32_t)uid;
    a.gid = (uint32_t)gid;
    r = path_find(im->fs, argv[1], &ino);
    if (!r) r = senfs_setattr(im->fs, ino, SENFS_SET_UID | SENFS_SET_GID, &a);
    return r ? say_error(im, "chown", argv[1], r) : XC_OK;
}

int cmd_chmod(struct image *im, const struct options *o, int argc, char **argv)
{
    struct senfs_attr a = { 0 };
    uint64_t ino;
    int r;

    (void)o;
    (void)argc;
    if (!parse_mode(argv[0], &a.mode)) return say(XC_USAGE, "chmod takes an octal mode, not '%s'", argv[0]);
    r = path_find(im->fs, argv[1], &ino);
    if (!r) r = senfs_setattr(im->fs, ino, SENFS_SET_MODE, &a);
    return r ? say_error(im, "chmod", argv[1], r) : XC_OK;
}

int cmd_clone(struct image *im, const struct options *o, int argc, char **argv)
{
    struct senfs_attr a;
    const char *leaf;
    uint64_t src, dir;
    size_t len;
    int r = path_find(im->fs, argv[0], &src);

    (void)argc;
    if (!r) r = senfs_getattr(im->fs, src, &a);
    if (r) return say_error(im, "clone", argv[0], r);
    r = path_parent(im->fs, argv[1], false, o, &dir, &leaf, &len);
    if (!r) r = senfs_clone_file(im->fs, src, dir, leaf, len, &a, 0, NULL);
    return r ? say_error(im, "clone", argv[1], r) : XC_OK;
}
