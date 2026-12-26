/* senfs tool: dump, the trees of an image in readable form. It reads the blocks directly, without mounting, so it
 * also works on a volume that no longer mounts. The only part of the tool that uses the library's internals. */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include "senfs_internal.h"
#include "tool.h"

static const char *tree_name(uint64_t id)
{
    static const char *names[] = { "?", "root", "free-space", "shared", "checksum", "file", "test" };

    return id < sizeof(names) / sizeof(names[0]) ? names[id] : "?";
}

static void dump_item(uint32_t tree, const struct senfs_key *k, const uint8_t *val, unsigned len)
{
    printf("      (%llu, 0x%02x, %llu) ", ULL(k->obj), k->type, ULL(k->off));
    if (tree == SENFS_TREE_ROOT && len == SENFS_ROOT_PTR_SIZE) {
        printf("root of %s tree: block %llu generation %llu, %llu nodes, level %u\n", tree_name(k->obj),
               ULL(senfs_get64(val + RP_ADDR)), ULL(senfs_get64(val + RP_GENERATION)),
               ULL(senfs_get64(val + RP_NODES)), val[RP_LEVEL]);
    } else if (k->type == SENFS_ITEM_FREE && len == 8) {
        printf("free: %llu blocks from %llu\n", ULL(senfs_get64(val)), ULL(k->off));
    } else if (k->type == SENFS_ITEM_PENDING && len == 16) {
        printf("pending since generation %llu: %llu blocks from %llu\n", ULL(k->obj), ULL(senfs_get64(val + 8)),
               ULL(senfs_get64(val)));
    } else if (k->type == SENFS_ITEM_SHARED && len == 16) {
        printf("shared: %llu blocks from %llu, count %u\n", ULL(senfs_get64(val)), ULL(k->off),
               senfs_get32(val + 8));
    } else if (k->type == SENFS_ITEM_EXTENT && len >= 16) {
        printf("extent: file block %llu, %llu blocks from %llu\n", ULL(k->off), ULL(senfs_get64(val + 8)),
               ULL(senfs_get64(val)));
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_INODE && len == SENFS_INODE_SIZE) {
        printf("inode: mode %o, uid %u, gid %u, links %u, size %llu, %llu blocks\n", senfs_get32(val + IN_MODE),
               senfs_get32(val + IN_UID), senfs_get32(val + IN_GID), senfs_get32(val + IN_NLINK),
               ULL(senfs_get64(val + IN_SIZE)), ULL(senfs_get64(val + IN_BLOCKS)));
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_DIRENT) {
        printf("entries:");
        for (unsigned p = 0; p + SENFS_DENT_HDR <= len && val[p + 10]; p += SENFS_DENT_HDR + val[p + 10]) {
            if (p + SENFS_DENT_HDR + val[p + 10] > len) break;
            printf(" %.*s -> %llu", (int)val[p + 10], (const char *)val + p + SENFS_DENT_HDR,
                   ULL(senfs_get64(val + p)));
        }
        printf("\n");
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_BACKREF) {
        printf("named in directory %llu:", ULL(k->off));
        for (unsigned p = 0; p < len && val[p] && p + 1 + val[p] <= len; p += 1 + val[p]) {
            printf(" %.*s", (int)val[p], (const char *)val + p + 1);
        }
        printf("\n");
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_SYMLINK) {
        printf("symlink to %.*s\n", (int)len, (const char *)val);
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_ORPHAN && len == 1) {
        printf("orphan: inode %llu, %s\n", ULL(k->off), val[0] == SENFS_ORPHAN_DELETE ? "to delete" : "truncate");
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_INFO && len == SENFS_INFO_SIZE) {
        printf("tree info: next inode number %llu\n", ULL(senfs_get64(val)));
    } else if (k->type == SENFS_ITEM_CSUM) {
        printf("checksums of %u blocks from %llu\n", len / 4, ULL(k->off));
    } else if (tree == SENFS_TREE_FS && k->type == SENFS_ITEM_XATTR) {
        printf("extended attributes, %u bytes\n", len);
    } else {
        printf("%u bytes\n", len);
    }
}

/* Print the subtree at `addr`; returns the number of nodes that could be read. */
static uint64_t dump_node(struct image *f, uint32_t tree, uint64_t addr, uint64_t gen, int level, bool brief,
                          struct senfs_tree *listed)
{
    uint8_t *d = malloc(4096);
    struct senfs_key k;
    uint64_t caddr, cgen, count = 1;
    unsigned n, len;

    if (!d || addr >= f->blocks || f->dev.read(f, addr, 1, d)) {
        printf("    block %llu: cannot read\n", ULL(addr));
        free(d);
        return 0;
    }
    if (senfs_node_verify(d, addr, gen, tree, level)) {
        printf("    block %llu: FAILS VERIFICATION (expected generation %llu, level %d)\n", ULL(addr), ULL(gen),
               level);
        free(d);
        return 0;
    }
    n = senfs_nitems(d);
    if (!brief) {
        printf("    block %llu: level %d, generation %llu, %u entries", ULL(addr), level, ULL(gen), n);
        if (level == 0) printf(", %u of %u bytes used", senfs_leaf_used(d), SENFS_LEAF_CAP);
        printf("\n");
    }
    for (unsigned i = 0; i < n; i++) {
        if (level > 0) {
            senfs_int_get(d, i, &k, &caddr, &cgen);
            count += dump_node(f, tree, caddr, cgen, level - 1, brief, listed);
            continue;
        }
        const uint8_t *val = senfs_leaf_val(d, i, &len);

        senfs_node_key(d, i, &k);
        if (!brief) dump_item(tree, &k, val, len);
        if (tree == SENFS_TREE_ROOT && len == SENFS_ROOT_PTR_SIZE && listed &&
            (k.obj == SENFS_TREE_FS || k.obj == SENFS_TREE_TEST)) {
            senfs_rootptr_get(val, &listed[k.obj - SENFS_TREE_FS]);
            listed[k.obj - SENFS_TREE_FS].id = (uint32_t)k.obj;
        }
    }
    free(d);
    return count;
}

static void dump_tree(struct image *f, const struct senfs_tree *t, bool brief, struct senfs_tree *listed)
{
    uint64_t found;

    printf("  %s tree (id %u): root block %llu, generation %llu, level %u, %llu nodes\n", tree_name(t->id), t->id,
           ULL(t->addr), ULL(t->gen), t->level, ULL(t->nodes));
    if (t->level > SENFS_MAX_LEVEL) {
        printf("    level out of range\n");
        return;
    }
    found = dump_node(f, t->id, t->addr, t->gen, t->level, brief, listed);
    if (found != t->nodes) printf("    %llu nodes readable, root pointer says %llu\n", ULL(found), ULL(t->nodes));
}

int cmd_dump(struct image *f, const struct options *o)
{
    uint64_t generation = o->generation;
    static const int sb_roots[] = { SB_ROOT_TREE, SB_FREE_TREE, SB_SHARED_TREE, SB_CSUM_TREE };  /* offsets */
    static const uint32_t sb_ids[] = { SENFS_TREE_ROOT, SENFS_TREE_FREE, SENFS_TREE_SHARED, SENFS_TREE_CSUM };
    struct senfs_tree listed[2], t;
    uint64_t total = 0, middle = f->blocks / 2, best = 0;
    uint8_t sb[4096], pick[4096];

    memset(listed, 0, sizeof(listed));
    printf("%s: %llu blocks\nsuperblock slots:\n", f->path, ULL(f->blocks));
    for (int pass = 0; pass < 2; pass++) {
        for (int s = pass; s < SENFS_SB_SLOTS; s += 2) {
            uint64_t at = senfs_slot_block(middle, s), gen;
            bool ok;

            if (at >= f->blocks || f->dev.read(f, at, 1, sb)) {
                printf("  slot %d (block %llu): cannot read\n", s, ULL(at));
                continue;
            }
            ok = memcmp(sb + SB_MAGIC, SENFS_SB_MAGIC, 8) == 0 &&
                 senfs_get32(sb + SB_CRC) == senfs_crc32c(0, sb + SB_CRC_START, 4096 - SB_CRC_START);
            gen = senfs_get64(sb + SB_GENERATION);
            if (!ok) {
                printf("  slot %d (block %llu): not a valid superblock\n", s, ULL(at));
                continue;
            }
            printf("  slot %d (block %llu): generation %llu, version %u, %llu blocks, %llu free, %llu ready\n", s,
                   ULL(at), ULL(gen), senfs_get32(sb + SB_VERSION), ULL(senfs_get64(sb + SB_TOTAL_BLOCKS)),
                   ULL(senfs_get64(sb + SB_FREE_BLOCKS)), ULL(senfs_get64(sb + SB_READY_BLOCKS)));
            if (!total) {
                total = senfs_get64(sb + SB_TOTAL_BLOCKS);
                middle = senfs_get64(sb + SB_INCOMPAT) & SENFS_INCOMPAT_GROWN ? senfs_get64(sb + SB_MIDDLE)
                                                                              : total / 2;
            }
            if (gen > best && (!generation || gen <= generation)) {
                best = gen;
                memcpy(pick, sb, 4096);
            }
        }
    }
    if (!best) {
        printf("no valid superblock%s\n", generation ? " at or below that generation" : "");
        return say(XC_DAMAGED, "%s holds no valid SenFS superblock", f->path);
    }
    printf("generation %llu: uuid ", ULL(best));
    for (int i = 0; i < 16; i++) printf("%02x", pick[SB_UUID + i]);
    printf(", features compat 0x%llx ro_compat 0x%llx incompat 0x%llx, %llu pending items\n",
           ULL(senfs_get64(pick + SB_COMPAT)), ULL(senfs_get64(pick + SB_RO_COMPAT)),
           ULL(senfs_get64(pick + SB_INCOMPAT)), ULL(senfs_get64(pick + SB_PENDING_ITEMS)));
    if (senfs_get64(pick + SB_INCOMPAT) & SENFS_INCOMPAT_GROWN) {
        printf("grown volume: the middle superblock group is at block %llu\n", ULL(senfs_get64(pick + SB_MIDDLE)));
    }
    for (int i = 0; i < 4; i++) {
        if (i == 3 && !(senfs_get64(pick + SB_RO_COMPAT) & SENFS_RO_COMPAT_DATA_CSUM)) break;
        senfs_rootptr_get(pick + sb_roots[i], &t);
        t.id = sb_ids[i];
        dump_tree(f, &t, o->brief, i == 0 ? listed : NULL);
    }
    for (int i = 0; i < 2; i++) {
        if (listed[i].exists) dump_tree(f, &listed[i], o->brief, NULL);
    }
    return 0;
}
