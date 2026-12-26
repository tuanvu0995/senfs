/* senfs tool: put, copying host files and directory trees into an image.
 *
 * A file is written to an inode that has no name yet and is then cloned (sharing the data, nothing is copied) to
 * its name in one atomic step. A target therefore holds its old content or the complete new one, also when the
 * tool is killed in between; what is left over then is an unfinished deletion, which the next writing
 * command, or the next mount, completes. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#define _DARWIN_C_SOURCE        /* O_NOFOLLOW on macOS */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tool.h"

struct put {
    struct image *im;
    const struct options *o;
    unsigned skipped;                        /* host files that are neither file, directory nor symlink */
};

static uint32_t file_mode(const struct options *o) { return o->has_mode ? o->mode : 0644; }

/* A directory needs search permission where a file has read permission. */
static uint32_t dir_mode(const struct options *o)
{
    return o->has_mode ? o->mode | (o->mode & 0444) >> 2 : 0755;
}

/* An empty file without a name: created under a spare name that is taken away again at once. */
static int nameless_file(struct senfs *fs, uint64_t dir, uint64_t *ino)
{
    struct senfs_attr init = { .mode = SENFS_S_IFREG | 0600 };
    char name[32];
    int r = SENFS_ERR_EXIST;

    for (unsigned n = 0; r == SENFS_ERR_EXIST && n < 1000; n++) {
        snprintf(name, sizeof(name), ".senfs-put-%u", n);
        r = senfs_create(fs, dir, name, strlen(name), &init, NULL, 0, ino);
    }
    return r ? r : senfs_unlink(fs, dir, name, strlen(name), SENFS_KEEP_OPEN);
}

/* `shown` is the path inside the image, for messages. `walked`: found by put -r as a plain file; should it be a
 * link by now, it is not followed. A file the user named is opened as named. */
static int put_file(struct put *p, const char *host, uint64_t dir, const char *name, size_t len, const char *shown,
                    bool walked)
{
    static char buf[1 << 18];
    struct senfs_attr init = { .mode = file_mode(p->o), .uid = p->o->uid, .gid = p->o->gid };
    struct senfs *fs = p->im->fs;
    uint64_t ino = 0, off = 0;
    struct stat st;
    size_t n;
    int fd = open(host, O_RDONLY | (walked ? O_NOFOLLOW : 0));
    FILE *in = fd < 0 ? NULL : fdopen(fd, "rb");
    int r;

    if (!in) return say(XC_HOST, "cannot read %s: %s", host, strerror(errno));
    if (fstat(fileno(in), &st) || S_ISDIR(st.st_mode)) {
        fclose(in);
        return say(XC_HOST, "%s is a directory (use put -r)", host);
    }
    r = nameless_file(fs, dir, &ino);
    while (!r && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
        r = senfs_write(fs, ino, off, buf, n);
        off += n;
    }
    if (!r && ferror(in)) {
        fclose(in);
        return say(XC_HOST, "cannot read %s: %s", host, strerror(errno));
    }
    fclose(in);
    if (!r) r = senfs_clone_file(fs, ino, dir, name, len, &init, 0, NULL);
    if (!r) r = senfs_reap(fs, ino);
    return r ? say_error(p->im, "put", shown, r) : XC_OK;
}

static int put_symlink(struct put *p, const char *host, uint64_t dir, const char *name, const char *shown)
{
    struct senfs_attr init = { .mode = SENFS_S_IFLNK | 0777, .uid = p->o->uid, .gid = p->o->gid };
    char target[SENFS_SYMLINK_MAX + 1];
    ssize_t len = readlink(host, target, sizeof(target));
    int r;

    if (len < 0) return say(XC_HOST, "cannot read the symlink %s: %s", host, strerror(errno));
    if (len > (ssize_t)SENFS_SYMLINK_MAX) return say(XC_HOST, "the target of the symlink %s is too long", host);
    r = senfs_unlink(p->im->fs, dir, name, strlen(name), 0);
    if (!r || r == SENFS_ERR_NOENT) {
        r = senfs_create(p->im->fs, dir, name, strlen(name), &init, target, (size_t)len, NULL);
    }
    return r ? say_error(p->im, "put", shown, r) : XC_OK;
}

static char *join(const char *dir, const char *name)
{
    size_t len = strlen(dir) + strlen(name) + 2;
    char *s = malloc(len);

    if (s) snprintf(s, len, "%s%s%s", dir, *dir && dir[strlen(dir) - 1] == '/' ? "" : "/", name);
    return s;
}

static int put_entry(struct put *p, const char *host, uint64_t dir, const char *name, const char *shown);

/* The content of host directory `host` into directory `ino`, in name order. */
static int put_tree(struct put *p, const char *host, uint64_t ino, const char *shown)
{
    struct dirent **list = NULL;
    int status = XC_OK, n = scandir(host, &list, NULL, alphasort);

    if (n < 0) return say(XC_HOST, "cannot read the directory %s: %s", host, strerror(errno));
    for (int i = 0; i < n; i++) {
        const char *name = list[i]->d_name;

        if (!status && strcmp(name, ".") && strcmp(name, "..")) {
            char *from = join(host, name), *to = join(shown, name);

            status = from && to ? put_entry(p, from, ino, name, to) : say(XC_HOST, "out of memory");
            free(from);
            free(to);
        }
        free(list[i]);
    }
    free(list);
    return status;
}

static int put_entry(struct put *p, const char *host, uint64_t dir, const char *name, const char *shown)
{
    struct senfs_attr init = { .mode = SENFS_S_IFDIR | dir_mode(p->o), .uid = p->o->uid, .gid = p->o->gid }, a;
    struct stat st;
    uint64_t ino;
    int r;

    if (lstat(host, &st)) return say(XC_HOST, "cannot read %s: %s", host, strerror(errno));
    if (S_ISREG(st.st_mode)) return put_file(p, host, dir, name, strlen(name), shown, true);
    if (S_ISLNK(st.st_mode)) return put_symlink(p, host, dir, name, shown);
    if (!S_ISDIR(st.st_mode)) {
        p->skipped++;
        say(XC_HOST, "skipped %s: not a file, directory or symlink", host);
        return XC_OK;
    }
    r = senfs_lookup(p->im->fs, dir, name, strlen(name), &ino);
    if (r == SENFS_ERR_NOENT) r = senfs_create(p->im->fs, dir, name, strlen(name), &init, NULL, 0, &ino);
    if (!r) r = senfs_getattr(p->im->fs, ino, &a);
    if (!r && (a.mode & SENFS_S_IFMT) != SENFS_S_IFDIR) r = SENFS_ERR_EXIST;
    return r ? say_error(p->im, "put", shown, r) : put_tree(p, host, ino, shown);
}

int cmd_put(struct image *im, const struct options *o, int argc, char **argv)
{
    struct put p = { im, o, 0 };
    const char *host = argv[0], *path = argv[1], *leaf;
    struct stat st;
    uint64_t dir;
    size_t len;
    int r, status;

    (void)argc;
    if (stat(host, &st)) return say(XC_HOST, "cannot read %s: %s", host, strerror(errno));
    if (o->recursive) {
        if (!S_ISDIR(st.st_mode)) return say(XC_HOST, "%s is not a directory", host);
        r = path_make_dir(im->fs, path, o->parents, o, dir_mode(o), &dir);
        if (r) return say_error(im, "put", path, r);
        status = put_tree(&p, host, dir, path);
        if (!status && p.skipped) {
            /* Keep what was copied, but do not call it a success. */
            r = senfs_sync(im->fs);
            status = r ? say_error(im, "put", path, r) : XC_HOST;
        }
        return status;
    }
    if (S_ISDIR(st.st_mode)) return say(XC_HOST, "%s is a directory (use put -r)", host);
    r = path_parent(im->fs, path, o->parents, o, &dir, &leaf, &len);
    return r ? say_error(im, "put", path, r) : put_file(&p, host, dir, leaf, len, path, false);
}
