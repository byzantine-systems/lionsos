/*
 * The rename intent record.
 *
 * f_rename registers the new directory entry, then removes the old one. A
 * crash between the two leaves both names on one cluster chain. So before it
 * registers anything, f_rename writes this record to the last reserved sector
 * and flushes it. A mount that finds the record, the old entry still live and
 * another entry of the new directory on the same chain removes the old entry,
 * which completes the rename.
 *
 * One copy is enough. A torn write of a record happens before any entry
 * changes, so a record that does not decode means there is nothing to finish.
 * A torn clear happens after the removal is on the disk.
 *
 * The record is one sector, zero past its 48 bytes, little-endian:
 *
 *    0  magic "CHRYRNM1"
 *    8  version (1)
 *   12  old directory's start cluster: a FAT32 root by its own cluster, a
 *       FAT12/16 root as 0
 *   16  blk_ofs: byte offset of the old entry block's first entry, or
 *       RENAME_INTENT_NO_LFN when the entry has no long name
 *   20  dptr: byte offset of the old short entry in its directory
 *   24  the old entry's 11-byte short name, then one zero byte
 *   36  the object's start cluster
 *   40  new directory's start cluster
 *   44  CRC-32 (IEEE 802.3, as zlib computes it) of bytes 0 to 43
 *
 * tools/testbed's renaming.py holds the same layout, and both decode the same
 * bytes to the same result. This header is pure: no FatFs types, no I/O and no
 * mutable state, with every volume limit passed in.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define RENAME_INTENT_MUST_USE __attribute__((__warn_unused_result__))

enum {
    RENAME_INTENT_VERSION = 1,
    RENAME_INTENT_NAME = 11,  /* bytes of a short name */
    RENAME_INTENT_ENTRY = 32, /* bytes of one directory entry */
    RENAME_INTENT_SIZE = 48,  /* bytes of the record, CRC included */
    /* Reserved sectors a volume needs for the record, which sits in the last
     * one, clear of the boot sector, FSInfo and their backups at 0, 1, 6, 7. */
    RENAME_INTENT_MIN_RESERVED = 9,
};

/* Field offsets in the record. */
enum {
    RENAME_INTENT_AT_VERSION = 8,
    RENAME_INTENT_AT_OLD_DIR = 12,
    RENAME_INTENT_AT_BLK_OFS = 16,
    RENAME_INTENT_AT_DPTR = 20,
    RENAME_INTENT_AT_SFN = 24,
    RENAME_INTENT_AT_CLUSTER = 36,
    RENAME_INTENT_AT_NEW_DIR = 40,
    RENAME_INTENT_AT_CRC = 44,
};

static const uint8_t rename_intent_magic[8] = { 'C', 'H', 'R', 'Y', 'R', 'N', 'M', '1' };

/* blk_ofs of an entry with no long name, as FatFs marks it. */
static const uint32_t RENAME_INTENT_NO_LFN = UINT32_C(0xFFFFFFFF);

struct rename_intent {
    uint32_t old_dir;
    uint32_t blk_ofs;
    uint32_t dptr;
    uint8_t sfn[RENAME_INTENT_NAME];
    uint32_t cluster;
    uint32_t new_dir;
};

enum rename_intent_status {
    RENAME_INTENT_ABSENT,  /* the sector is all zero */
    RENAME_INTENT_VALID,   /* ours and intact */
    RENAME_INTENT_FOREIGN, /* someone else's bytes, never to be touched */
    RENAME_INTENT_CORRUPT, /* ours but torn, to be cleared */
};

enum rename_intent_action {
    RENAME_INTENT_CLEAR,    /* nothing to finish */
    RENAME_INTENT_COMPLETE, /* remove the old entry, then clear */
};

static inline uint32_t rename_intent_load(const uint8_t *at)
{
    return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

/* The casts keep one byte each, which is the intent. */
static inline void rename_intent_store(uint8_t *at, uint32_t value)
{
    at[0] = (uint8_t)value;
    at[1] = (uint8_t)(value >> 8);
    at[2] = (uint8_t)(value >> 16);
    at[3] = (uint8_t)(value >> 24);
}

/*
 * CRC-32, reflected polynomial 0xEDB88320, bit by bit. The record is 44 bytes
 * written once per rename, so a 1 KiB table would cost more than it saves.
 */
static inline uint32_t rename_intent_crc(const uint8_t *bytes, size_t len)
{
    uint32_t crc = UINT32_C(0xFFFFFFFF);
    for (size_t i = 0; i < len; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) {
            uint32_t mask = UINT32_C(0) - (crc & 1u); /* all ones when the low bit is set */
            crc = (crc >> 1) ^ (UINT32_C(0xEDB88320) & mask);
        }
    }
    return ~crc;
}

/*
 * Write `intent` over the whole of `sector`, which holds `size` bytes and stays
 * the caller's. Returns false, writing nothing, when `size` cannot hold a record.
 */
RENAME_INTENT_MUST_USE static inline bool rename_intent_encode(uint8_t *sector, size_t size,
                                                               const struct rename_intent *intent)
{
    if (size < RENAME_INTENT_SIZE) {
        return false;
    }
    memset(sector, 0, size);
    memcpy(sector, rename_intent_magic, sizeof rename_intent_magic);
    rename_intent_store(sector + RENAME_INTENT_AT_VERSION, RENAME_INTENT_VERSION);
    rename_intent_store(sector + RENAME_INTENT_AT_OLD_DIR, intent->old_dir);
    rename_intent_store(sector + RENAME_INTENT_AT_BLK_OFS, intent->blk_ofs);
    rename_intent_store(sector + RENAME_INTENT_AT_DPTR, intent->dptr);
    memcpy(sector + RENAME_INTENT_AT_SFN, intent->sfn, RENAME_INTENT_NAME);
    rename_intent_store(sector + RENAME_INTENT_AT_CLUSTER, intent->cluster);
    rename_intent_store(sector + RENAME_INTENT_AT_NEW_DIR, intent->new_dir);
    rename_intent_store(sector + RENAME_INTENT_AT_CRC, rename_intent_crc(sector, RENAME_INTENT_AT_CRC));
    return true;
}

/*
 * Read the record in `sector` (`size` bytes, the caller's, not retained). The
 * format only: all zero is absent, anything not ours is foreign, ours with a
 * bad CRC or a nonzero tail is corrupt. `out` is written only for a valid
 * record. Whether its fields fit the volume is rename_intent_in_bounds's
 * question.
 */
RENAME_INTENT_MUST_USE static inline enum rename_intent_status
rename_intent_decode(const uint8_t *sector, size_t size, struct rename_intent *out)
{
    bool zero = true;
    for (size_t i = 0; i < size && zero; i++) {
        zero = sector[i] == 0;
    }
    if (zero) {
        return RENAME_INTENT_ABSENT;
    }
    if (size < RENAME_INTENT_SIZE || memcmp(sector, rename_intent_magic, sizeof rename_intent_magic) != 0
        || rename_intent_load(sector + RENAME_INTENT_AT_VERSION) != RENAME_INTENT_VERSION) {
        return RENAME_INTENT_FOREIGN;
    }
    if (rename_intent_load(sector + RENAME_INTENT_AT_CRC) != rename_intent_crc(sector, RENAME_INTENT_AT_CRC)) {
        return RENAME_INTENT_CORRUPT;
    }
    for (size_t i = RENAME_INTENT_SIZE; i < size; i++) {
        if (sector[i] != 0) {
            return RENAME_INTENT_CORRUPT;
        }
    }
    struct rename_intent intent = { 0 };
    intent.old_dir = rename_intent_load(sector + RENAME_INTENT_AT_OLD_DIR);
    intent.blk_ofs = rename_intent_load(sector + RENAME_INTENT_AT_BLK_OFS);
    intent.dptr = rename_intent_load(sector + RENAME_INTENT_AT_DPTR);
    memcpy(intent.sfn, sector + RENAME_INTENT_AT_SFN, RENAME_INTENT_NAME);
    intent.cluster = rename_intent_load(sector + RENAME_INTENT_AT_CLUSTER);
    intent.new_dir = rename_intent_load(sector + RENAME_INTENT_AT_NEW_DIR);
    *out = intent;
    return RENAME_INTENT_VALID;
}

/* A cluster number a FAT with `clusters` entries can name. */
static inline bool rename_intent_cluster_ok(uint32_t cluster, uint32_t clusters)
{
    return cluster >= 2 && cluster < clusters;
}

/*
 * Whether a decoded record fits the volume: `clusters` is the FAT's entry count
 * and `dir_bytes` the largest byte offset a directory may reach. The object
 * must have a chain, since an empty one has nothing to share and gets no
 * record. A record that decodes but does not fit is treated as corrupt.
 */
static inline bool rename_intent_in_bounds(const struct rename_intent *intent, uint32_t clusters, uint32_t dir_bytes)
{
    bool dirs = (intent->old_dir == 0 || rename_intent_cluster_ok(intent->old_dir, clusters))
             && (intent->new_dir == 0 || rename_intent_cluster_ok(intent->new_dir, clusters));
    bool slot = intent->dptr % RENAME_INTENT_ENTRY == 0 && intent->dptr < dir_bytes;
    bool block = intent->blk_ofs == RENAME_INTENT_NO_LFN
              || (intent->blk_ofs % RENAME_INTENT_ENTRY == 0 && intent->blk_ofs <= intent->dptr);
    return dirs && slot && block && rename_intent_cluster_ok(intent->cluster, clusters);
}

/*
 * What a mount does with a valid record. `old_matches`: the old slot still
 * holds a live entry with the recorded name and cluster. `twin_found`: another
 * live entry of the new directory starts at that cluster. Both together are the
 * cross-link a cut rename leaves, and only then is the old entry removed.
 */
static inline enum rename_intent_action rename_intent_decide(bool old_matches, bool twin_found)
{
    return old_matches && twin_found ? RENAME_INTENT_COMPLETE : RENAME_INTENT_CLEAR;
}
