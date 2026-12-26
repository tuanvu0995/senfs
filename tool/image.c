/* senfs tool: the image file, the volume inside it, mounting, messages and exit codes.
 *
 * An image is a bare volume, or a whole SenOS disk with two system slots and a data partition (an A/B disk).
 * The disk layout is known here only as far as finding that partition needs it. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "tool.h"

#define BLOCK 4096u
#define SECTOR 512u

int say(int code, const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "senfs: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    return code;
}

int say_error(const struct image *im, const char *what, const char *path, int r)
{
    if (im->host_error) return say(XC_HOST, "%s %s: the image file cannot be read or written", what, path);
    switch (r) {
    case SENFS_ERR_NOENT: return say(XC_NOT_FOUND, "%s %s: no such file or directory", what, path);
    case SENFS_ERR_NOTDIR: return say(XC_NOT_FOUND, "%s %s: a part of the path is not a directory", what, path);
    case SENFS_ERR_EXIST: return say(XC_EXISTS, "%s %s: already exists", what, path);
    case SENFS_ERR_ISDIR: return say(XC_EXISTS, "%s %s: is a directory", what, path);
    case SENFS_ERR_NOTEMPTY: return say(XC_EXISTS, "%s %s: directory not empty", what, path);
    case SENFS_ERR_NOSPC: return say(XC_NO_SPACE, "%s %s: no space left on the volume", what, path);
    case SENFS_ERR_IO: return say(XC_DAMAGED, "%s %s: damaged data (checksum mismatch)", what, path);
    case SENFS_ERR_CORRUPT: return say(XC_DAMAGED, "%s %s: damaged file system structure", what, path);
    case SENFS_ERR_NEEDS_REPAIR: return say(XC_DAMAGED, "%s %s: the volume needs repair", what, path);
    case SENFS_ERR_NOTSUP: return say(XC_DAMAGED, "%s %s: SenFS version or feature not supported", what, path);
    case SENFS_ERR_ROFS: return say(XC_DAMAGED, "%s %s: this volume can only be read by this tool", what, path);
    case SENFS_ERR_NOMEM: return say(XC_HOST, "%s %s: out of memory", what, path);
    case SENFS_ERR_INVAL: return say(XC_USAGE, "%s %s: not possible (bad name, wrong kind of file, or a directory "
                                     "into itself)", what, path);
    default: return say(XC_USAGE, "%s %s: refused (error %d)", what, path, r);
    }
}

/* ---- the volume as a block device ---- */

static int img_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    struct image *im = ctx;
    size_t n = (size_t)count * BLOCK;

    if (pread(im->fd, buf, n, (off_t)(im->base + block * BLOCK)) == (ssize_t)n) return 0;
    im->host_error = true;
    return -1;
}

static int img_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    struct image *im = ctx;
    size_t n = (size_t)count * BLOCK;

    if (pwrite(im->fd, buf, n, (off_t)(im->base + block * BLOCK)) == (ssize_t)n) return 0;
    im->host_error = true;
    return -1;
}

static int img_flush(void *ctx)
{
    struct image *im = ctx;

    if (!fsync(im->fd)) return 0;
    im->host_error = true;
    return -1;
}

static uint64_t img_size(void *ctx) { return ((struct image *)ctx)->blocks; }

static void *mem_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void mem_free(void *ctx, void *p) { (void)ctx; free(p); }

struct senfs_mem tool_mem(void)
{
    struct senfs_mem mem = { mem_alloc, mem_free, NULL };
    return mem;
}

int64_t tool_now(void *ctx)
{
    struct timespec ts;

    (void)ctx;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* ---- finding the volume ---- */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* CRC-32 as in zlib (not the CRC-32C of SenFS). */
static uint32_t crc32_zlib(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;

    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = c & 1 ? c >> 1 ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

/* The superblock of an A/B system disk, 64 bytes at the start of the disk, little-endian:
 *   0 magic "C3OSDSK2"   8 u32 format (2)   12 u32 block (4096)   16 u64 slot_off[2]   32 u64 slot_size
 *   40 u64 data_off   48 u64 data_size   56 u32 flags (0)   60 u32 CRC-32 of the 60 bytes before
 * Offsets and sizes are bytes, whole blocks, in the order: first megabyte, slot A, slot B, data.
 * Returns 1 and the data partition, 0 when this is no A/B disk, -1 when it is one that cannot be used. */
static int ab_partition(const uint8_t *d, uint64_t *off, uint64_t *size, const char **why)
{
    uint64_t a, b, slot;

    if (!memcmp(d, "C3OSDISK", 8)) {
        *why = "a system disk in the old A/B format 1, which is not supported";
        return -1;
    }
    if (memcmp(d, "C3OSDSK2", 8)) return 0;
    *why = "a system disk (A/B format 2) with a damaged superblock";
    a = le64(d + 16);
    b = le64(d + 24);
    slot = le64(d + 32);
    *off = le64(d + 40);
    *size = le64(d + 48);
    if (le32(d + 60) != crc32_zlib(d, 60) || le32(d + 8) != 2 || le32(d + 12) != BLOCK || le32(d + 56)) return -1;
    if (a % BLOCK || b % BLOCK || slot % BLOCK || *off % BLOCK || *size % BLOCK || !slot || !*size) return -1;
    if (a < 1u << 20 || a > UINT64_MAX - slot || b < a + slot || b > UINT64_MAX - slot || *off < b + slot ||
        *off > UINT64_MAX - *size) {
        return -1;
    }
    return 1;
}

int image_open(struct image *im, const char *path, const struct options *o, bool write)
{
    uint64_t bytes, size;
    uint8_t head[64] = { 0 };
    const char *why = "";
    off_t end;
    int found;

    memset(im, 0, sizeof(*im));
    im->path = path;
    im->fd = open(path, write ? O_RDWR : O_RDONLY);
    if (im->fd < 0) return say(XC_HOST, "cannot open %s: %s", path, strerror(errno));
    end = lseek(im->fd, 0, SEEK_END);
    if (end < 0) {
        image_close(im);
        return say(XC_HOST, "cannot find the size of %s", path);
    }
    bytes = size = (uint64_t)end;
    im->file_bytes = bytes;
    if (o->has_offset || o->has_size) {
        im->base = o->offset;
        if (im->base % SECTOR) {
            image_close(im);
            return say(XC_USAGE, "--offset must be a multiple of %u", SECTOR);
        }
        if (im->base > bytes || (o->has_size && o->size > bytes - im->base)) {
            image_close(im);
            return say(XC_USAGE, "--offset and --size reach beyond the end of %s", path);
        }
        size = o->has_size ? o->size : bytes - im->base;
    } else if (bytes >= sizeof(head)) {
        if (pread(im->fd, head, sizeof(head), 0) != (ssize_t)sizeof(head)) {
            image_close(im);
            return say(XC_HOST, "cannot read %s", path);
        }
        found = ab_partition(head, &im->base, &size, &why);
        if (found > 0 && (im->base > bytes || size > bytes - im->base)) {
            found = -1;
            why = "a system disk whose data partition reaches beyond the end of the file";
        }
        if (found < 0) {
            image_close(im);
            return say(XC_DAMAGED, "%s is %s", path, why);
        }
        im->ab = found > 0;
        if (!found) {
            im->base = 0;
            size = bytes;
        }
    }
    im->bytes = size;
    im->blocks = size / BLOCK;
    im->dev = (struct senfs_bdev){ img_read, img_write, img_flush, img_size, im, SENFS_MAX_RUN };
    return XC_OK;
}

/* Blank as the SenOS kernel understands it: every byte of the first 2 MB and of the last 64 KB is zero,
 * also in a last piece that is too short for a block. */
int image_is_blank(struct image *im, bool *blank)
{
    static uint8_t buf[BLOCK];
    const uint64_t head = 2u << 20, tail = 64u << 10;

    *blank = true;
    for (uint64_t at = 0; *blank && at < im->bytes;) {
        uint64_t left = im->bytes - at;
        size_t n = left < BLOCK ? (size_t)left : BLOCK;

        if (at >= head && left > tail) {
            at = im->bytes - tail;
            continue;
        }
        if (pread(im->fd, buf, n, (off_t)(im->base + at)) != (ssize_t)n) {
            return say(XC_HOST, "cannot read %s", im->path);
        }
        for (size_t i = 0; *blank && i < n; i++) *blank = buf[i] == 0;
        at += n;
    }
    return XC_OK;
}

/* ---- changing the image itself (grow) ---- */

int image_lock(struct image *im)
{
    struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };          /* length 0: the whole file */

    /* Emulators that lock their disks take fcntl locks on parts of the file; this conflicts with them, and
     * keeps them out while the tool runs. A file system without locks is not a reason to refuse. */
    if (fcntl(im->fd, F_SETLK, &lock) && (errno == EAGAIN || errno == EACCES)) {
        return say(XC_HOST, "%s is in use by another program (it holds a lock on the file)", im->path);
    }
    return XC_OK;
}

int image_extend(struct image *im, uint64_t bytes)
{
    if (bytes <= im->file_bytes) return XC_OK;
    if (ftruncate(im->fd, (off_t)bytes) || fsync(im->fd)) {
        return say(XC_HOST, "cannot make %s %llu bytes long: %s", im->path, ULL(bytes), strerror(errno));
    }
    im->file_bytes = bytes;
    return XC_OK;
}

static void put_le(uint8_t *p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

int image_set_data_size(struct image *im, uint64_t data_size)
{
    uint8_t sb[BLOCK];

    if (pread(im->fd, sb, BLOCK, 0) != BLOCK) return say(XC_HOST, "cannot read %s", im->path);
    put_le(sb + 48, data_size, 8);
    put_le(sb + 60, crc32_zlib(sb, 60), 4);
    /* One block at once: the 64 bytes that matter lie in its first sector. */
    if (pwrite(im->fd, sb, BLOCK, 0) != BLOCK || fsync(im->fd)) {
        return say(XC_HOST, "cannot write the disk superblock of %s: %s", im->path, strerror(errno));
    }
    return XC_OK;
}

void image_close(struct image *im)
{
    if (im->fs) senfs_unmount(im->fs);
    if (im->fd >= 0) close(im->fd);
    im->fs = NULL;
    im->fd = -1;
}

/* ---- mounting ---- */

int image_mount(struct image *im, const struct options *o, bool write)
{
    struct senfs_mount_opts mo = { .flags = SENFS_MOUNT_RDONLY, .max_generation = o->generation, .now = tool_now };
    struct senfs_mem mem = tool_mem();
    struct senfs_probe_info probe;
    struct senfs_info info;
    bool unfinished = false;
    int r = senfs_probe(&im->dev, &mem, &probe);

    if (r) return say_error(im, "open", im->path, r);
    if (probe.kind == SENFS_PROBE_OTHER) return say(XC_DAMAGED, "%s holds no SenFS volume", im->path);
    if (probe.kind == SENFS_PROBE_BLANK) {
        return say(XC_DAMAGED, "%s is blank: format it with 'senfs mkfs' first", im->path);
    }
    r = senfs_mount(&im->dev, &mem, &mo, &im->fs);
    if (r) return say_error(im, "open", im->path, r);
    if (!write) return XC_OK;

    /* Look before writing: a writable mount of a volume that fell back to an older state would give the
     * newer one up for good. */
    senfs_stat(im->fs, &info);
    r = senfs_needs_recovery(im->fs, &unfinished);
    senfs_unmount(im->fs);
    im->fs = NULL;
    if (r) return say_error(im, "open", im->path, r);
    if (info.generation < info.newest_seen) {
        return say(XC_DAMAGED, "%s: the newest state of the volume is damaged; see 'senfs repair'", im->path);
    }
    if (unfinished && o->no_recover) {
        return say(XC_NEEDS_RECOVERY, "%s was not shut down cleanly and needs recovery", im->path);
    }
    mo.flags = 0;
    r = senfs_mount(&im->dev, &mem, &mo, &im->fs);
    if (!r) r = senfs_tx_begin(im->fs);
    if (!r) r = senfs_recover(im->fs);
    if (!r) r = senfs_sync(im->fs);
    return r ? say_error(im, "open", im->path, r) : XC_OK;
}

int image_finish(struct image *im, int status, bool write)
{
    int r = 0;

    if (write && im->fs) {
        if (status == XC_OK) {
            r = senfs_tx_commit(im->fs);
        } else if (!senfs_error(im->fs)) {
            /* Drop what is not committed, and what an early commit left half done. */
            senfs_tx_abort(im->fs);
            if (!senfs_tx_begin(im->fs) && !senfs_recover(im->fs)) senfs_tx_commit(im->fs);
        }
        if (r) status = say_error(im, "write", im->path, r);
    }
    image_close(im);
    return status;
}
