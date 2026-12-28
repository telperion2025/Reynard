/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file cdx_internal.h
 * @brief Internal index-engine structures shared by cdx.c (tags, keys,
 *        seeking), cdx_file.c (FoxPro .cdx/.idx files) and ntx_read.c
 *        (read-only Clipper/dBase import). Not part of the public API.
 *
 * A tag is held in memory as a sorted array. The on-disk format, described
 * in docs/formats.md section 4, is read completely on attach and written
 * completely, to a new file that replaces the old one, on flush.
 */
#ifndef REYNARD_CDX_INTERNAL_H
#define REYNARD_CDX_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "data/data.h"
#include "util/util.h"

#define RX_CDX_MAXKEY 240  /**< longest key a compact index can hold */
#define RX_CDX_POOL 512    /**< key + FOR expression text, with their NULs */
#define RX_TAG_NAME_LEN 10 /**< longest tag name */

/** One key. Character keys are stored without trailing blanks. */
typedef struct rx_ent {
    uint32_t recno;
    uint16_t klen;
    uint8_t key[];
} rx_ent;

typedef struct rx_tag {
    char name[RX_TAG_NAME_LEN + 2];
    char key_expr[RX_CDX_POOL];
    char for_expr[RX_CDX_POOL];
    int flags;     /**< RX_TAG_DESC / RX_TAG_UNIQUE */
    char ktype;    /**< C, N (double), D (date as double), I (int32), L; 0 = unknown */
    size_t keylen; /**< fixed key length on disk */
    int building;  /**< filled since the last clear: over-long keys are errors */
    rx_ent** ents; /**< ascending by key, then recno; valid when sorted */
    size_t n, cap;
    int sorted;
    rx_ent** byrec; /**< entry of each record, NULL = none; owns the entries */
    size_t nbyrec;
    int dirty;
    uint32_t file_off; /**< header offset in the file; not yet loaded when != 0 */
    int file_compact;
} rx_tag;

struct rx_idx {
    char path[264];
    int is_cdx;     /**< compound .cdx, as opposed to a single-tag .idx */
    int is_ntx;     /**< read-only NTX/NDX import */
    int structural; /**< opened automatically with the DBF */
    int writable;
    int on_disk;    /**< the file exists (or existed when last looked at) */
    int marked;     /**< the on-disk "being changed" mark is set by us */
    int legacy;     /**< old layout without a place for the mark */
    uint32_t gen;   /**< change counter kept in the file */
    int tags_dirty; /**< a tag was added or removed since the last flush */
    uint8_t* image; /**< file contents while some tag is not loaded yet */
    size_t image_len;
    uint64_t f_dev, f_ino; /**< identity of the file version in memory */
    int64_t f_size, f_mtime_ns;
    rx_tag* tags;
    size_t ntags, captags;
};

/* cdx.c */
/** The file is marked, and not by us: its last writer never finished. */
int rx_cdx_abandoned(rx_idx* ix);
/** Take our mark off again after a change that touched no key. */
int rx_cdx_unmark(rx_idx* ix);
/** Append an empty tag to @p ix. */
rx_tag* rx_idx_tag_new(rx_idx* ix, const char* name, const char* key, const char* for_expr,
                       int flags);
/** Add an entry read from a file; ignores records the table does not have. */
void rx_tag_load_ent(rx_dbf* dbf, rx_tag* t, const uint8_t* key, size_t klen, uint32_t recno);
/** Build the sorted array (and drop UNIQUE duplicates). */
void rx_tag_sort(rx_tag* t);
/** Drop every entry. */
void rx_tag_clear(rx_tag* t);
/** Padding byte that compact files strip from the end of keys. */
uint8_t rx_tag_pad(const rx_tag* t);
/** Name of the implicit tag of a single-index file: the file stem. */
void rx_idx_stem(const char* path, char out[RX_TAG_NAME_LEN + 1]);

/* cdx_file.c */
/** Settle the key type where the expression or key width decides it. */
void rx_tag_infer_type(const rx_dbf* dbf, rx_tag* t);
/** Read the tag definitions of ix->path. Keys are decoded on first use. */
int rx_cdx_load(rx_dbf* dbf, rx_idx* ix);
/** Decode the keys of one tag from ix->image. */
int rx_cdx_load_keys(rx_dbf* dbf, rx_idx* ix, rx_tag* t);
/** Write all tags to a new file and move it into place. */
int rx_cdx_save(rx_idx* ix);
/** Set the "being changed" mark in the existing file. */
int rx_cdx_mark(rx_idx* ix);
/** Remember which version of the file is in memory. */
void rx_cdx_identity(rx_idx* ix);
/** Nonzero when the file differs from the version in memory. */
int rx_cdx_changed(const rx_idx* ix);

/* ntx_read.c */
int rx_ntx_load(rx_dbf* dbf, rx_idx* ix);

#endif /* REYNARD_CDX_INTERNAL_H */
