/* senfs: host tool for SenFS volumes in disk images. "senfs help" prints the usage; docs/senfs-tool.md
 * describes every command. This file: the command line, mkfs and check. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tool.h"

/* ---- mkfs ---- */

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int fill_uuid(const char *hex, uint8_t *uuid)
{
    FILE *rnd;
    size_t got;

    if (hex) {
        if (strlen(hex) != 32) return say(XC_USAGE, "--uuid takes 32 hex digits");
        for (int i = 0; i < 16; i++) {
            int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);

            if (hi < 0 || lo < 0) return say(XC_USAGE, "--uuid takes 32 hex digits");
            uuid[i] = (uint8_t)(hi << 4 | lo);
        }
        return XC_OK;
    }
    rnd = fopen("/dev/urandom", "rb");
    got = rnd ? fread(uuid, 1, 16, rnd) : 0;
    if (rnd) fclose(rnd);
    return got == 16 ? XC_OK : say(XC_HOST, "cannot read /dev/urandom; pass --uuid");
}

static int create_image(const char *path, uint64_t bytes)
{
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644), bad;

    if (fd < 0) return say(errno == EEXIST ? XC_EXISTS : XC_HOST, "cannot create %s: %s", path, strerror(errno));
    bad = ftruncate(fd, (off_t)bytes);
    if (close(fd) || bad) {
        remove(path);
        return say(XC_HOST, "cannot create %s with %llu bytes", path, ULL(bytes));
    }
    return XC_OK;
}

static int cmd_mkfs(const char *path, const struct options *o)
{
    struct senfs_mkfs_opts mk = { .now = tool_now(NULL), .no_data_csum = o->no_checksums };
    struct senfs_mem mem = tool_mem();
    struct image im;
    bool blank;
    int status = fill_uuid(o->uuid, mk.uuid), r;

    if (status) return status;
    if (o->label) {
        if (strlen(o->label) >= sizeof(mk.label)) return say(XC_USAGE, "a label has at most 31 bytes");
        strcpy(mk.label, o->label);
    }
    if (o->create) status = create_image(path, o->create);
    if (!status) status = image_open(&im, path, o, true);
    if (status) return status;
    if (im.blocks < 256) {
        image_close(&im);
        return say(XC_USAGE, "%s: a volume needs at least 1 MiB", path);
    }
    if (!o->force) {
        status = image_is_blank(&im, &blank);
        if (!status && !blank) {
            status = say(XC_EXISTS, "%s is not blank; mkfs --force erases what it holds", path);
        }
        if (status) {
            image_close(&im);
            return status;
        }
    }
    r = senfs_mkfs(&im.dev, &mem, &mk);
    if (r) status = say_error(&im, "mkfs", path, r);
    else printf("%s: SenFS, %llu blocks of 4096 bytes\n", path, ULL(im.blocks));
    image_close(&im);
    return status;
}

/* ---- check ---- */

static void check_report(void *ctx, const char *what, uint64_t a, uint64_t b)
{
    (void)ctx;
    printf("error: %s: %llu %llu\n", what, ULL(a), ULL(b));
}

static int cmd_check(struct image *im, const struct options *o, int argc, char **argv)
{
    struct senfs_check_opts co = { .report = check_report };
    struct senfs_check_result res;
    struct senfs_info info;
    bool unfinished = false;
    int r;

    (void)argc;
    (void)argv;
    senfs_stat(im->fs, &info);
    r = senfs_check(im->fs, &co, &res);
    if (r && r != SENFS_ERR_CORRUPT) return say_error(im, "check", im->path, r);
    printf("generation %llu: %llu nodes, %llu items, %llu blocks referenced (%llu shared), %llu free, %llu pending\n",
           ULL(info.generation), ULL(res.nodes), ULL(res.items), ULL(res.referenced_blocks), ULL(res.shared_blocks),
           ULL(res.free_blocks), ULL(res.pending_blocks));
    if (res.errors) return say(XC_DAMAGED, "%s is damaged: %llu problems found", im->path, ULL(res.errors));
    if (!o->generation && info.generation < info.newest_seen) {
        return say(XC_DAMAGED, "%s is damaged: generation %llu cannot be read, %llu is intact", im->path,
                   ULL(info.newest_seen), ULL(info.generation));
    }
    r = senfs_needs_recovery(im->fs, &unfinished);
    if (r) return say_error(im, "check", im->path, r);
    if (unfinished) {
        return say(XC_NEEDS_RECOVERY, "%s was not shut down cleanly and needs recovery (the next mount or writing "
                   "command does it)", im->path);
    }
    printf("clean\n");
    return XC_OK;
}

/* ---- the command line ---- */

enum {                                       /* options a command accepts */
    O_PLACE = 1, O_GEN = 2, O_NOREC = 4, O_PARENTS = 8, O_RECURSIVE = 16, O_OWNER = 32, O_MKFS = 64, O_LONG = 128,
    O_REPAIR = 256, O_BRIEF = 512
};

static const struct command {
    const char *name;
    int (*run)(struct image *im, const struct options *o, int argc, char **argv);
    int min, max;                            /* positional arguments after IMAGE */
    bool writes;
    unsigned options;
    const char *args, *help;
} commands[] = {
    { "mkfs", NULL, 0, 0, true, O_PLACE | O_MKFS, "[--create N[K|M|G]] [--label NAME] [--uuid HEX] [--no-checksums] "
      "[--force]", "format; refuses a target that is not blank unless --force" },
    { "put", cmd_put, 2, 2, true, O_PLACE | O_NOREC | O_PARENTS | O_RECURSIVE | O_OWNER,
      "[-r] [--parents] [--uid N] [--gid N] [--mode OCTAL] HOSTFILE /PATH", "copy a host file, or with -r a tree, in" },
    { "get", cmd_get, 2, 2, false, O_PLACE | O_GEN, "/PATH HOSTFILE", "copy a file out" },
    { "cat", cmd_cat, 1, 1, false, O_PLACE | O_GEN, "/PATH", "write a file to standard output" },
    { "ls", cmd_ls, 0, 1, false, O_PLACE | O_GEN | O_LONG, "[-l] [/PATH]", "list a directory" },
    { "mkdir", cmd_mkdir, 1, 1, true, O_PLACE | O_NOREC | O_PARENTS | O_OWNER,
      "[-p] [--uid N] [--gid N] [--mode OCTAL] /PATH", "make a directory; -p: its parents too" },
    { "rm", cmd_rm, 1, 1, true, O_PLACE | O_NOREC | O_RECURSIVE, "[-r] /PATH",
      "remove a file or an empty directory; -r: a tree" },
    { "mv", cmd_mv, 2, 2, true, O_PLACE | O_NOREC, "/OLD /NEW", "rename; replaces a file at /NEW" },
    { "chown", cmd_chown, 2, 2, true, O_PLACE | O_NOREC, "UID:GID /PATH", "change the owner" },
    { "chmod", cmd_chmod, 2, 2, true, O_PLACE | O_NOREC, "OCTAL /PATH", "change the permission bits" },
    { "clone", cmd_clone, 2, 2, true, O_PLACE | O_NOREC, "/SRC /DST", "copy a file without copying its data" },
    { "grow", cmd_grow, 0, 1, true, O_PLACE | O_NOREC, "[SIZE[K|M|G]]",
      "make the image file SIZE bytes and the volume fill it; without SIZE, fill what is there; never shrinks" },
    { "df", cmd_df, 0, 0, false, O_PLACE | O_GEN, "", "space on the volume" },
    { "check", cmd_check, 0, 0, false, O_PLACE | O_GEN, "", "verify the structure; never writes" },
    { "scrub", cmd_scrub, 0, 0, false, O_PLACE | O_GEN, "", "read and verify every node and data block" },
    { "extract", cmd_extract, 1, 1, false, O_PLACE | O_GEN, "HOSTDIR", "copy out everything that can be read" },
    { "repair", NULL, 0, 0, true, O_PLACE | O_GEN | O_REPAIR, "[--write] [--rebuild-checksums]",
      "repair the structure; only reports without --write" },
    { "dump", NULL, 0, 0, false, O_PLACE | O_GEN | O_BRIEF, "[--brief]", "print the trees" },
};

static void usage(FILE *out)
{
    fprintf(out, "usage: senfs COMMAND IMAGE ...\n");
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        fprintf(out, "  %-7s IMAGE %s%s\n          %s\n", commands[i].name, commands[i].args,
                commands[i].options & O_GEN ? " [--generation N]" : "", commands[i].help);
    }
    fprintf(out, "Every command: --offset BYTES --size BYTES, the volume inside a larger image (found by itself in a\n"
                 "SenOS system disk). Writing commands: --no-recover, refuse an image that needs recovery.\n"
                 "Exit codes: 0 done, 1 usage, 2 not found, 3 exists, 4 no space, 5 not SenFS or damaged,\n"
                 "6 host file error, 7 needs recovery.\n");
}

bool parse_size(const char *s, uint64_t *out)
{
    const char *end;
    unsigned shift = 0;

    if (!parse_number(s, INT64_MAX, out, &end)) return false;
    if (*end == 'K') shift = 10;
    else if (*end == 'M') shift = 20;
    else if (*end == 'G') shift = 30;
    if (shift) end++;
    if (*end || *out > (uint64_t)INT64_MAX >> shift) return false;
    *out <<= shift;
    return *out > 0;
}

/* Options may stand anywhere; "--" ends them. Leaves the positional arguments in args[]. */
static int parse(int argc, char **argv, const struct command *c, struct options *o, char **args, int *nargs)
{
    static const struct { const char *name; unsigned group; bool value; } known[] = {
        { "--offset", O_PLACE, true }, { "--size", O_PLACE, true }, { "--generation", O_GEN, true },
        { "--no-recover", O_NOREC, false }, { "--parents", O_PARENTS, false }, { "-p", O_PARENTS, false },
        { "-r", O_RECURSIVE, false }, { "--uid", O_OWNER, true }, { "--gid", O_OWNER, true },
        { "--mode", O_OWNER, true }, { "-l", O_LONG, false }, { "--create", O_MKFS, true },
        { "--label", O_MKFS, true }, { "--uuid", O_MKFS, true }, { "--no-checksums", O_MKFS, false },
        { "--force", O_MKFS, false }, { "--write", O_REPAIR, false }, { "--rebuild-checksums", O_REPAIR, false },
        { "--brief", O_BRIEF, false },
    };
    enum { N = sizeof(known) / sizeof(known[0]) };
    bool ended = false;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *v = NULL;
        uint64_t n = 0;
        size_t k = 0;
        bool good = true;

        if (ended || a[0] != '-' || !a[1]) {
            args[(*nargs)++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            ended = true;
            continue;
        }
        while (k < N && strcmp(a, known[k].name)) k++;
        if (k == N || !(known[k].group & c->options)) {
            return say(XC_USAGE, "%s does not take the option %s", c->name, a);
        }
        if (known[k].value) {
            if (++i >= argc) return say(XC_USAGE, "%s needs a value", a);
            v = argv[i];
        }
        if (!strcmp(a, "--offset")) o->has_offset = good = parse_number(v, INT64_MAX, &o->offset, NULL);
        else if (!strcmp(a, "--size")) o->has_size = good = parse_number(v, INT64_MAX, &o->size, NULL) && o->size;
        else if (!strcmp(a, "--generation")) good = parse_number(v, UINT64_MAX, &o->generation, NULL) && o->generation;
        else if (!strcmp(a, "--no-recover")) o->no_recover = true;
        else if (known[k].group == O_PARENTS) o->parents = true;
        else if (!strcmp(a, "-r")) o->recursive = true;
        else if (!strcmp(a, "--uid")) { good = parse_number(v, UINT32_MAX, &n, NULL); o->uid = (uint32_t)n; }
        else if (!strcmp(a, "--gid")) { good = parse_number(v, UINT32_MAX, &n, NULL); o->gid = (uint32_t)n; }
        else if (!strcmp(a, "--mode")) o->has_mode = good = parse_mode(v, &o->mode);
        else if (!strcmp(a, "-l")) o->longform = true;
        else if (!strcmp(a, "--create")) good = parse_size(v, &o->create);
        else if (!strcmp(a, "--label")) o->label = v;
        else if (!strcmp(a, "--uuid")) o->uuid = v;
        else if (!strcmp(a, "--no-checksums")) o->no_checksums = true;
        else if (!strcmp(a, "--force")) o->force = true;
        else if (!strcmp(a, "--write")) o->write = true;
        else if (!strcmp(a, "--rebuild-checksums")) o->rebuild_checksums = true;
        else if (!strcmp(a, "--brief")) o->brief = true;
        if (!good) return say(XC_USAGE, "%s: bad value '%s'", a, v);
    }
    return XC_OK;
}

int main(int argc, char **argv)
{
    const struct command *c = NULL;
    struct options o = { 0 };
    struct image im;
    char **args, **rest;
    int nargs = 0, status;

    if (argc > 1 && (!strcmp(argv[1], "help") || !strcmp(argv[1], "--help"))) {
        usage(stdout);
        return XC_OK;
    }
    for (size_t i = 0; argc > 1 && i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (!strcmp(argv[1], commands[i].name)) c = &commands[i];
    }
    if (!c) return say(XC_USAGE, argc > 1 ? "no command '%s'; see 'senfs help'" : "no command given; see 'senfs help'",
                       argc > 1 ? argv[1] : "");
    args = calloc((size_t)argc, sizeof(*args));
    if (!args) return say(XC_HOST, "out of memory");
    status = parse(argc - 2, argv + 2, c, &o, args, &nargs);
    if (!status && (nargs < 1 + c->min || nargs > 1 + c->max)) {
        status = say(XC_USAGE, "usage: senfs %s IMAGE %s", c->name, c->args);
    }
    rest = args + 1;
    /* Paths inside the image are absolute; the host side of put, get and extract is not one of them. */
    for (int i = 0; !status && i < nargs - 1; i++) {
        bool inside = (c->run == cmd_put && i == 1) || (c->run == cmd_get && i == 0) ||
                      ((c->run == cmd_chown || c->run == cmd_chmod) && i == 1) || c->run == cmd_cat ||
                      c->run == cmd_ls || c->run == cmd_mkdir || c->run == cmd_rm || c->run == cmd_mv ||
                      c->run == cmd_clone;

        if (inside && rest[i][0] != '/') status = say(XC_USAGE, "the path '%s' must start with '/'", rest[i]);
    }
    if (status) {
        free(args);
        return status;
    }
    if (!strcmp(c->name, "mkfs")) {
        status = cmd_mkfs(args[0], &o);
    } else {
        status = image_open(&im, args[0], &o, c->run ? c->writes : o.write);
        if (!status) {
            if (c->run == cmd_grow) status = image_lock(&im);       /* before mounting, which may write */
            if (status) {}
            else if (!strcmp(c->name, "repair")) status = cmd_repair(&im, &o);
            else if (!strcmp(c->name, "dump")) status = cmd_dump(&im, &o);
            else if (c->run != cmd_grow) status = image_mount(&im, &o, c->writes);      /* grow mounts itself */
            if (!status && c->run) status = c->run(&im, &o, nargs - 1, rest);
            status = image_finish(&im, status, c->run && c->writes);
        }
    }
    free(args);
    if (fflush(stdout) && !status) status = say(XC_HOST, "cannot write to standard output");
    return status;
}
