/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file data.h
 * @brief Internal data-engine header. data/ includes nothing upward
 *        (spec \u00a73.1) and returns exactly one Appendix D code per call.
 *        M2 adds the write path, memo files, locking, journaling, scopes
 *        and SDF/DELIMITED serializers (spec \u00a78.2-\u00a78.8).
 */
#ifndef REYNARD_DATA_H
#define REYNARD_DATA_H

#ifndef _POSIX_C_SOURCE /* newer systems set a later one for _GNU_SOURCE */
#define _POSIX_C_SOURCE 200809L
#endif

#include <stddef.h>
#include <stdint.h>

#include "reynard/dbf.h"
#include "reynard/status.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RX_FLD_NULLABLE 0x02 /**< VFP field flag: column can store NULL */
#define RX_MEMO_FPT 1
#define RX_MEMO_DBT 2

struct rx_dbf {
    int fd;
    int mode;
    int readonly;  /**< RD_READONLY: no writes at all */
    int exclusive; /**< RD_EXCLUSIVE: no fcntl locks needed for writes */
    char path[260];
    char alias[11];
    uint8_t version;
    uint8_t lang_driver;            /**< code page mark (header byte 29) */
    int codepage;                   /**< resolved RX_CP*, 0 = no conversion */
    uint8_t hdr_yy, hdr_mm, hdr_dd; /**< last-update date from the header */
    uint8_t hdr_flags;              /**< header byte 28: 1 = structural CDX, 2 = memo, 4 = DBC */
    uint32_t nrec; /**< cached; authoritative only while exclusive (rx_dbf_refresh) */
    uint16_t header_size;
    uint16_t rec_size;
    size_t nfld;
    rx_fielddef* fields;
    size_t* foff; /**< byte offset of each field within a record */
    /* VFP _NullFlags column: bit positions per field, -1 = none */
    int16_t* null_bit;
    int16_t* var_bit;
    size_t null_off, null_len;
    uint32_t recno; /**< 1-based current record; nrec+1 when EOF */
    int bof;
    int eof;
    int deleted; /**< delete flag of current record */
    uint8_t* recbuf;
    int dirty;           /**< recbuf holds unflushed changes */
    uint32_t loaded_rec; /**< recno currently held in recbuf (M10) */
    uint8_t* rcache;     /**< read-ahead block cache over the record area (M10 11.3) */
    int64_t rcache_off;  /**< file offset of rcache[0] */
    size_t rcache_len;   /**< valid bytes in rcache; 0 = invalid */
    int64_t rcache_ms;   /**< when rcache was filled; shared tables expire it */
    int found;           /**< FOUND() flag (LOCATE/CONTINUE; SEEK at M6) */
    /* memo file (lazy) */
    int has_memo;
    int memo_kind; /**< RX_MEMO_FPT / RX_MEMO_DBT */
    int memo_fd;   /**< -1 until first memo access */
    int memo_ro;   /**< memo fd opened read-only; upgrade on first write */
    char memo_path[264];
    uint32_t memo_bs; /**< memo block size from the memo file header */
    /* record/file locks held by this handle (spec \u00a78.5) */
    uint32_t* locks;
    size_t nlocks, caplocks;
    int flock_held;
    uint32_t autolock; /**< record locked on behalf of the running command, 0 = none */
    int hdr_held;      /**< nesting count of the header (append/memo allocation) lock */
    int ilock_held;    /**< index lock held until the next rx_index_flush */
    int txn_locked;    /**< transaction-owner lock held */
    /* registry of handles open in this process (rlock.c) */
    struct rx_dbf* next_open;
    uint64_t dev, ino;
    int peers; /**< other handles of this process on the same file */
    /* transaction journal (spec \u00a78.6) */
    int in_txn;
    int rjn_fd; /**< -1 when no journal open */
    char rjn_path[264];
    uint8_t* jbits; /**< bitmap of records already journaled this txn */
    size_t njbits;
    uint32_t jnext, jahead; /**< sequential read-ahead of before-images */
    uint32_t jfirst_append; /**< first record appended by this txn, 0 = none */
    int jmemo;              /**< memo header/size already journaled */
    int64_t jmemo_size;     /**< memo file size when jmemo was set */
    int idx_stale;          /**< indexes need a rebuild (recovery, rollback, old
                             format): 1 = soon, 2 = tried and failed */
    /* indexes (spec \u00a78.4, M6) */
    struct rx_idx** idxs; /**< attached index files; [0] = structural CDX */
    size_t nidxs, capidxs;
    int order_file; /**< idxs[] entry controlling order, -1 = natural */
    int order_tag;  /**< tag within that file, -1 = natural */
};

/* ---- session state (set once from main via rx_data_session) ---- */
/** test_mode freezes the header last-update date (2000-01-01) and
 *  cp_mark is the default code page mark for rx_dbf_create. */
void rx_data_session(int test_mode, int cp_mark);
/** Read back the session values (create + lock retry policy). */
int rx_data_default_mark(void);
int rx_data_test_mode(void);
int rx_data_reprocess(void);

/* ---- dbf.c ---- */
/** Stamp today's date into the header (a no-op in -t mode). */
int rx_dbf_touch(rx_dbf* dbf);
/** Rewrite the record count; the caller holds the header lock. */
int rx_dbf_write_nrec(rx_dbf* dbf);
/** Set or clear header byte 28 bits (structural CDX / memo present). */
int rx_dbf_header_flag(rx_dbf* dbf, uint8_t bit, int on);
/** Re-read the record count when another handle may have changed it. */
int rx_dbf_refresh(rx_dbf* dbf);
/** Nonzero when another process or handle may write this file. */
int rx_dbf_multi(const rx_dbf* dbf);
/** Fill @p rec with a blank record (spaces; zeros for binary fields). */
void rx_dbf_blank(const rx_dbf* dbf, uint8_t* rec);
/** Memo block number stored in a record: 10 ASCII digits or 4-byte LE. */
uint32_t rx_blk_get(const rx_fielddef* f, const uint8_t* raw);
void rx_blk_set(const rx_fielddef* f, uint8_t* raw, uint32_t blk);
/** Fill in a fresh 512-byte memo file header for this table. */
void rx_memo_header(const rx_dbf* dbf, uint32_t next, uint8_t h[512]);
/** First usable block of an empty memo file. */
uint32_t rx_memo_first(const rx_dbf* dbf);
/** Today as header bytes 1-3 for a table of the given version. */
void rx_data_today(uint8_t version, uint8_t ymd[3]);
/** fsync, unless the session runs in deterministic test mode. */
int rx_data_sync(int fd);
/** fsync the directory that holds @p path (makes renames durable). */
void rx_data_sync_dir(const char* path);
/** Load the current record into recbuf (internal). */
int rx_dbf_load_rec(rx_dbf* dbf);
/** Invalidate the read-ahead cache (internal; call on every file write). */
void rx_dbf_cache_inv(rx_dbf* dbf);
/** Write recbuf at the current record and clear dirty (internal). */
int rx_dbf_write_rec(rx_dbf* dbf);
/** Raw record access for the round-trip suite (internal). */
/* open the memo sidecar lazily; kind/path prepared at open/create */
int rx_memo_open(rx_dbf* dbf, int for_write);

/* ---- dbf_create.c ---- */

/* ---- codepage.c ---- */
/** Map a DBF language-driver byte (spec \u00a78.2) to an RX_CP* id; 0 = none. */
int rx_mark_to_cp(uint8_t mark);
/** True when the mark is known but has no conversion table yet. */
int rx_mark_known_no_table(uint8_t mark);

/* ---- field.c ---- */
/** Decode raw record bytes of one field into an rval (spec \u00a78.2). */
int rx_field_decode(const rx_dbf* dbf, size_t fldidx, const uint8_t* raw, rval* out);
/** Encode an rval into raw field bytes (inverse of decode). Memo (M)
 *  fields are handled by the caller via the memo files. *used (optional)
 *  receives the bytes a character value filled. Returns R_ERR_DBF_UNSUPPORTED for
 *  G/P puts (read-only in v1.0). */
int rx_field_encode(const rx_dbf* dbf, size_t fldidx, const rval* in, uint8_t* raw, size_t* used);
/** Decode n raw character bytes, applying the table's code page. */
int rx_field_decode_char(const rx_dbf* dbf, const uint8_t* raw, size_t n, rval* out);

/* ---- memo_fpt.c / memo_dbt.c ---- */
/** Read memo block blk into a freshly allocated r_str (UTF-8), or NULL
 *  for a blank memo. *out may stay NULL with R_OK for blk==0. */
int rx_memo_fpt_read(rx_dbf* dbf, uint32_t blk, r_str** out);
/** Write text as a memo, returning the block number in *blk_out. */
int rx_memo_fpt_write(rx_dbf* dbf, const char* data, size_t n, uint32_t old_blk, uint32_t* blk_out);
int rx_memo_dbt_read(rx_dbf* dbf, uint32_t blk, r_str** out);
int rx_memo_dbt_write(rx_dbf* dbf, const char* data, size_t n, uint32_t old_blk, uint32_t* blk_out);
/** Read a G/B/P payload block raw (read-only v1.0). */
int rx_memo_fpt_read_raw(rx_dbf* dbf, uint32_t blk, uint8_t** bytes, size_t* n);

/* ---- cdx.c (spec \u00a78.4, M6) ---- */
/** Attach the structural CDX (same stem as the DBF) if present (internal). */
int rx_index_attach_structural(rx_dbf* dbf);
/** Mark every attached index file as being changed (before PACK/ZAP). */
int rx_index_mark_all(rx_dbf* dbf);

/* ---- pack.c ---- */
/** Finish a PACK/ZAP that was interrupted after its commit point. */
int rx_pack_recover(const char* dbf_path, const char* rjn_path);

/* ---- rlock.c: internal locks and the open-handle registry ---- */
/** Take the open-mode lock and register the handle. */
int rx_open_register(rx_dbf* dbf);
void rx_open_unregister(rx_dbf* dbf);
/** Header lock: serialises appends and memo allocation. Nestable. */
int rx_hdr_lock(rx_dbf* dbf);
void rx_hdr_unlock(rx_dbf* dbf);
/** Index lock: held from the first key change to rx_index_flush. */
int rx_idx_lock(rx_dbf* dbf);
void rx_idx_unlock(rx_dbf* dbf);
/** Nonzero when another handle holds the index lock. */
int rx_idx_busy(const rx_dbf* dbf);
/** Transaction-owner lock: never waits. Held = a live transaction. */
/** Mark the index files as being changed, before writing a record. */
int rx_index_before_write(rx_dbf* dbf);
/** How often SET REPROCESS lets a lock be retried, 10 ms apart. */
int rx_lock_retries(void);
int rx_txn_lock(rx_dbf* dbf);
void rx_txn_unlock(rx_dbf* dbf);
/** Nonzero when another handle holds the transaction-owner lock. */
int rx_txn_busy(const rx_dbf* dbf);
/** Release every record/file lock, including those a transaction kept. */
void rx_unlock_all(rx_dbf* dbf);
/** Milliseconds from a monotonic clock. */
int64_t rx_now_ms(void);

/* ---- journal.c (spec \u00a78.6) ---- */
/** Journal a record before-image (idempotent per recno per txn). */
int rx_journal_rec(rx_dbf* dbf, uint32_t recno);
/** Journal an append (recno is the new record). */
int rx_journal_append(rx_dbf* dbf, uint32_t recno);
/** Write to the memo file, journaling whatever the write destroys. */
int rx_memo_pwrite(rx_dbf* dbf, const void* buf, size_t n, int64_t off);
/** Roll back (or finish) a transaction whose owner is gone. Returns R_OK
 *  when nothing needs doing, including while the owner is still alive. */
int rx_journal_recover(rx_dbf* dbf);

#ifdef __cplusplus
}
#endif

#endif /* REYNARD_DATA_H */
