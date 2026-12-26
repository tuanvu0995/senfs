/* SenFS on-disk format, version 1: constants and little-endian accessors.
 *
 * The layouts are specified in docs/senfs-format.md; change both together. Nothing here depends on the host
 * byte order or on structure layout: every field is read and written through the accessors below. */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#define SENFS_BLOCK_SIZE     4096u
#define SENFS_VERSION        1u
#define SENFS_MIN_BLOCKS     256u            /* smallest volume, in blocks (1 MiB) */
#define SENFS_SB_SLOTS       8               /* superblock slots: 4 at the start, 4 at the middle */
#define SENFS_SB_GROUP       4               /* slots per group */
#define SENFS_SB_START       1u              /* first block of the start group */
#define SENFS_SB_MAGIC       "SenFS sb"      /* 8 bytes, no terminator on disk */
#define SENFS_NODE_MAGIC     0x444F4E53u     /* "SNOD" */

#define SENFS_INCOMPAT_GROWN 1ull            /* the middle group is where the superblock says */

/* Superblock field offsets (bytes). */
#define SB_MAGIC             0
#define SB_CRC               8
#define SB_VERSION           12
#define SB_BLOCK_SIZE        16
#define SB_SLOT              20
#define SB_COMPAT            24
#define SB_RO_COMPAT         32
#define SB_INCOMPAT          40
#define SB_GENERATION        48
#define SB_TOTAL_BLOCKS      56
#define SB_FREE_BLOCKS       64
#define SB_READY_BLOCKS      72
#define SB_UUID              80
#define SB_ROOT_TREE         96
#define SB_FREE_TREE         136
#define SB_SHARED_TREE       176
#define SB_CSUM_TREE         216
#define SB_PENDING_ITEMS     256
#define SB_LABEL             264
#define SB_MIDDLE            296             /* u64, with SENFS_INCOMPAT_GROWN */
#define SENFS_LABEL_SIZE     32
#define SB_CRC_START         12

/* Feature bits. META_DUP: tree nodes have a second copy at the mirror address of their pointer. Defined
 * so that it can be added without a format change; this code never sets it and mounts read-only if set. */
#define SENFS_RO_COMPAT_META_DUP  1ull
/* DATA_CSUM: file data has checksums in the checksum tree (docs/senfs-format.md section 6.8). */
#define SENFS_RO_COMPAT_DATA_CSUM 2ull
#define SENFS_CSUM_PER_ITEM       240u      /* checksums in one item, at most */

/* Root pointer (40 bytes). */
#define RP_ADDR              0
#define RP_MIRROR            8
#define RP_GENERATION        16
#define RP_NODES             24
#define RP_LEVEL             32
#define SENFS_ROOT_PTR_SIZE  40

/* Node header (32 bytes). */
#define NH_MAGIC             0
#define NH_CRC               4
#define NH_ADDR              8
#define NH_GENERATION        16
#define NH_TREE              24
#define NH_NITEMS            28
#define NH_LEVEL             30
#define NH_CRC_START         8
#define SENFS_NODE_HDR       32

#define SENFS_KEY_SIZE       17
#define SENFS_INT_ENTRY      41              /* key, child address, mirror address, child generation */
#define IE_ADDR              17
#define IE_MIRROR            25
#define IE_GENERATION        33
#define SENFS_INT_MAX        99              /* entries in an internal node */
#define SENFS_INT_MIN        49              /* fewest entries in an internal node that is not the root */
#define SENFS_SLOT_SIZE      21              /* key, data offset, data length */
#define SENFS_LEAF_CAP       4064u           /* bytes for slots and values in a leaf */
#define SENFS_ITEM_MAX       1016u           /* largest slot plus value: a quarter of a leaf */
#define SENFS_LEAF_MIN       1016u           /* smallest used size of a leaf that is not the root */
#define SENFS_MAX_LEVEL      7               /* highest level a root may have */

static inline uint16_t senfs_get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t senfs_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t senfs_get64(const uint8_t *p)
{
    return (uint64_t)senfs_get32(p) | ((uint64_t)senfs_get32(p + 4) << 32);
}
static inline void senfs_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void senfs_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void senfs_put64(uint8_t *p, uint64_t v)
{
    senfs_put32(p, (uint32_t)v);
    senfs_put32(p + 4, (uint32_t)(v >> 32));
}

/* `middle` is the first block of the middle group: total_blocks / 2 as made by mkfs, and it stays there when
 * the volume grows. */
/* Block address of superblock slot `slot` on a volume of `total` blocks. */
static inline uint64_t senfs_slot_block(uint64_t middle, int slot)
{
    return (slot & 1) ? middle + (uint64_t)(slot / 2) : SENFS_SB_START + (uint64_t)(slot / 2);
}

/* True for block 0 and the eight superblock slots. */
static inline bool senfs_block_reserved(uint64_t middle, uint64_t block)
{
    return block < SENFS_SB_START + SENFS_SB_GROUP || (block >= middle && block < middle + SENFS_SB_GROUP);
}
