/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file dbf.c
 * @brief DBF engine (spec \u00a78.2): tolerant read of dBase III+/IV, FoxPro and
 *        VFP-structural files, plus the M2 write path (create/append/put/
 *        flush/delete) with header maintenance, lazy memo files, fcntl
 *        locking (rlock.c) and transaction journaling (journal.c). PACK and
 *        ZAP live in pack.c.
 *
 *        Sharing rule: the record count in the file is authoritative.
 *        Appends re-read it under the header lock, edits never write it.
 *        Diagnostics on corruption \u2014 never silent best guesses.
 */
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "data/data.h"
#include "util/util.h"

/* ---- session state (spec \u00a78.1: only the work-area table is global; this
   pair is the documented session configuration set once from main) ---- */
static int g_test_mode = 0;
static int g_cp_mark = 0x01;
static int g_reprocess = 0;

void rx_data_session(int test_mode, int cp_mark) {
    g_test_mode = test_mode;
    g_cp_mark = cp_mark ? cp_mark : 0x01;
}

int rx_data_default_mark(void) {
    return g_cp_mark;
}

int rx_data_test_mode(void) {
    return g_test_mode;
}

void rx_data_set_reprocess(int n) {
    g_reprocess = n;
}

int rx_data_reprocess(void) {
    return g_reprocess;
}

int rx_data_sync(int fd) {
    return g_test_mode || fsync(fd) == 0 || errno == EINVAL ? R_OK : R_ERR_IO_WRITE;
}

void rx_data_sync_dir(const char* path) {
    if (g_test_mode) {
        return;
    }
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (slash) {
        slash[slash == dir ? 1 : 0] = '\0';
    }
    int fd = open(slash ? dir : ".", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)fsync(fd); /* best effort: not every filesystem allows it */
        close(fd);
    }
}

static int accepted_version(uint8_t v) {
    switch (v) {
    case 0x03: /* dBase III+ */
    case 0x04: /* dBase IV */
    case 0x30: /* Visual FoxPro */
    case 0x31: /* VFP with autoincrement fields */
    case 0x32: /* VFP with varchar/varbinary fields */
    case 0x83: /* dBase III+ with memo */
    case 0x8B: /* dBase IV with memo */
    case 0xF5: /* FoxPro 2.x with memo */
        return 1;
    default:
        return 0;
    }
}

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* memo kind implied by the version byte (spec \u00a78.2/\u00a78.3) */
static int memo_kind_for(uint8_t version) {
    switch (version) {
    case 0xF5:
    case 0x30:
    case 0x31:
    case 0x32:
        return RX_MEMO_FPT;
    default:
        return RX_MEMO_DBT;
    }
}

/* dbf path with the extension replaced by the memo extension: people.dbf has
   people.FPT, and FoxPro's own tables end in T, as in main.scx and main.sct */
static void memo_path_for(const char* path, int kind, char* out, size_t outsz) {
    static const char* const own[] = {".scx", ".frx", ".lbx", ".mnx", ".pjx", ".vcx"};
    snprintf(out, outsz, "%s", path);
    char* dot = strrchr(out, '.');
    char* slash = strrchr(out, '/');
    if (dot && (!slash || dot > slash)) {
        for (size_t i = 0; kind == RX_MEMO_FPT && i < sizeof(own) / sizeof(own[0]); i++) {
            if (rx_strcasecmp(dot, own[i]) == 0) {
                dot[3] = 't';
                return;
            }
        }
        if (kind == RX_MEMO_FPT && rx_strcasecmp(dot, ".dbc") == 0) {
            memcpy(dot, ".dct", 4);
            return;
        }
        *dot = '\0';
    }
    snprintf(out + strlen(out), outsz - strlen(out), ".%s", kind == RX_MEMO_FPT ? "FPT" : "DBT");
}

static void rjn_path_for(const char* path, char* out, size_t outsz) {
    snprintf(out, outsz, "%s", path);
    char* dot = strrchr(out, '.');
    char* slash = strrchr(out, '/');
    if (dot && (!slash || dot > slash)) {
        *dot = '\0';
    }
    snprintf(out + strlen(out), outsz - strlen(out), ".RJN");
}

/* today's date as header bytes 1-3. dBase and FoxPro 2.x count years from
   1900, Visual FoxPro stores two digits; rx_dbf_lupdate reads both. */
void rx_data_today(uint8_t version, uint8_t ymd[3]) {
    time_t t = time(NULL);
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) {
        return;
    }
    int vfp = version >= 0x30 && version <= 0x32;
    ymd[0] = (uint8_t)(vfp ? tmv.tm_year % 100 : tmv.tm_year);
    ymd[1] = (uint8_t)(tmv.tm_mon + 1);
    ymd[2] = (uint8_t)tmv.tm_mday;
}

int rx_dbf_touch(rx_dbf* dbf) {
    if (g_test_mode) {
        return R_OK;
    }
    uint8_t d[3] = {dbf->hdr_yy, dbf->hdr_mm, dbf->hdr_dd};
    rx_data_today(dbf->version, d);
    if (d[0] == dbf->hdr_yy && d[1] == dbf->hdr_mm && d[2] == dbf->hdr_dd) {
        return R_OK;
    }
    if (pwrite(dbf->fd, d, 3, 1) != 3) {
        return R_ERR_IO_WRITE;
    }
    dbf->hdr_yy = d[0];
    dbf->hdr_mm = d[1];
    dbf->hdr_dd = d[2];
    return R_OK;
}

int rx_dbf_write_nrec(rx_dbf* dbf) {
    uint8_t c[4];
    wr32(c, dbf->nrec);
    return pwrite(dbf->fd, c, 4, 4) == 4 ? R_OK : R_ERR_IO_WRITE;
}

int rx_dbf_header_flag(rx_dbf* dbf, uint8_t bit, int on) {
    uint8_t b = 0;
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    if (pread(dbf->fd, &b, 1, 28) != 1) {
        return R_ERR_IO_READ;
    }
    uint8_t nb = (uint8_t)(on ? b | bit : b & ~bit);
    dbf->hdr_flags = nb;
    return nb == b || pwrite(dbf->fd, &nb, 1, 28) == 1 ? R_OK : R_ERR_IO_WRITE;
}

/* whole records the file has room for */
static uint32_t file_capacity(const rx_dbf* dbf) {
    struct stat st;
    if (fstat(dbf->fd, &st) != 0 || st.st_size < dbf->header_size) {
        return 0;
    }
    uint64_t n = ((uint64_t)st.st_size - dbf->header_size) / dbf->rec_size;
    return n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
}

int rx_dbf_refresh(rx_dbf* dbf) {
    if (!rx_dbf_multi(dbf)) {
        return R_OK;
    }
    uint8_t c[4];
    if (pread(dbf->fd, c, 4, 4) != 4) {
        return R_ERR_IO_READ;
    }
    uint32_t n = rd32(c);
    if (n == dbf->nrec) {
        return R_OK;
    }
    if (n > dbf->nrec && n > file_capacity(dbf)) {
        return R_ERR_DBF_TRUNCATED; /* records are written before they count */
    }
    rx_dbf_cache_inv(dbf);
    dbf->nrec = n;
    if (dbf->eof || dbf->recno > n) {
        dbf->recno = n + 1;
        dbf->eof = 1;
    }
    return R_OK;
}

uint32_t rx_blk_get(const rx_fielddef* f, const uint8_t* raw) {
    if (f->len == 4) {
        return rd32(raw);
    }
    char tmp[11];
    memcpy(tmp, raw, 10);
    tmp[10] = '\0';
    return (uint32_t)strtoul(tmp, NULL, 10);
}

void rx_blk_set(const rx_fielddef* f, uint8_t* raw, uint32_t blk) {
    if (f->len == 4) {
        wr32(raw, blk);
        return;
    }
    char tmp[11];
    if (blk) {
        snprintf(tmp, sizeof(tmp), "%10u", blk);
    } else {
        memset(tmp, ' ', 10); /* no memo */
    }
    memcpy(raw, tmp, 10);
}

/* binary columns hold zeros, not spaces, when blank */
static int is_binary_field(const rx_fielddef* f) {
    switch (f->type) {
    case RFT_I:
    case RFT_Y:
    case RFT_B:
    case RFT_T:
        return 1;
    case RFT_M:
    case RFT_G:
    case RFT_P:
        return f->len == 4;
    default:
        return 0;
    }
}

void rx_dbf_blank(const rx_dbf* dbf, uint8_t* rec) {
    memset(rec, ' ', dbf->rec_size);
    for (size_t i = 0; i < dbf->nfld; i++) {
        if (is_binary_field(&dbf->fields[i])) {
            memset(rec + dbf->foff[i], 0, dbf->fields[i].len);
        }
    }
    if (dbf->null_len) {
        memset(rec + dbf->null_off, 0, dbf->null_len);
    }
}

/* ---- _NullFlags bits (VFP nullable and variable-length columns) ---- */

static int flag_bit(const rx_dbf* dbf, const uint8_t* rec, int bit) {
    return bit >= 0 && (size_t)bit / 8 < dbf->null_len &&
           (rec[dbf->null_off + (size_t)bit / 8] >> (bit % 8)) & 1;
}

static void set_flag_bit(const rx_dbf* dbf, uint8_t* rec, int bit, int on) {
    if (bit < 0 || (size_t)bit / 8 >= dbf->null_len) {
        return;
    }
    uint8_t* b = &rec[dbf->null_off + (size_t)bit / 8];
    uint8_t m = (uint8_t)(1u << (bit % 8));
    *b = (uint8_t)(on ? *b | m : *b & ~m);
}

/* the value of a field past EOF, or of a NULL column */
static void blank_value(const rx_fielddef* f, rval* out) {
    rx_rval_undef(out);
    switch (f->type) {
    case RFT_C:
        rval_set_str(out, rx_strdup(""), 0);
        break;
    case RFT_N:
    case RFT_F:
        out->t = RX_T_N;
        out->u.n.dec = f->dec;
        break;
    case RFT_I:
        out->t = RX_T_I;
        break;
    case RFT_Y:
        out->t = RX_T_Y;
        break;
    case RFT_B:
        out->t = RX_T_B;
        break;
    case RFT_L:
        out->t = RX_T_L;
        out->u.l = L_UNDEF;
        break;
    case RFT_D:
        out->t = RX_T_D;
        break;
    case RFT_T:
        out->t = RX_T_T;
        break;
    case RFT_M:
        out->t = RX_T_M;
        out->u.memo.loaded = calloc(1, sizeof(r_str));
        if (!out->u.memo.loaded) {
            RX_FATAL("out of memory");
        }
        out->u.memo.loaded->utf8 = rx_strdup("");
        break;
    case RFT_G:
    case RFT_P:
        out->t = RX_T_G;
        break;
    default:
        break;
    }
}

/* ---- memo file headers ---- */

uint32_t rx_memo_first(const rx_dbf* dbf) {
    return (512 + dbf->memo_bs - 1) / dbf->memo_bs;
}

void rx_memo_header(const rx_dbf* dbf, uint32_t next, uint8_t h[512]) {
    memset(h, 0, 512);
    if (dbf->memo_kind == RX_MEMO_FPT) { /* big-endian */
        h[0] = (uint8_t)(next >> 24);
        h[1] = (uint8_t)(next >> 16);
        h[2] = (uint8_t)(next >> 8);
        h[3] = (uint8_t)next;
        h[6] = (uint8_t)(dbf->memo_bs >> 8);
        h[7] = (uint8_t)dbf->memo_bs;
        return;
    }
    wr32(h, next);
    if (dbf->version == 0x8B) { /* dBase IV records its block size */
        h[20] = (uint8_t)dbf->memo_bs;
        h[21] = (uint8_t)(dbf->memo_bs >> 8);
    }
}

static int open_flags_for(int mode) {
    return (mode & RD_READONLY) ? O_RDONLY : O_RDWR;
}

/* Field descriptors start at offset 32, 32 bytes each, up to a 0x0D
   terminator. Visual FoxPro pads the header with a 263-byte database
   backlink after the terminator, so the header size says little. */
static int read_fields(rx_dbf* dbf) {
    size_t fsize = (size_t)dbf->header_size - 32;
    size_t maxf = fsize / 32;
    uint8_t* desc = malloc(fsize);
    dbf->fields = calloc(maxf, sizeof(rx_fielddef));
    dbf->foff = calloc(maxf, sizeof(size_t));
    dbf->null_bit = malloc(maxf * sizeof(int16_t));
    dbf->var_bit = malloc(maxf * sizeof(int16_t));
    if (!desc || !dbf->fields || !dbf->foff || !dbf->null_bit || !dbf->var_bit) {
        RX_FATAL("out of memory");
    }
    if (pread(dbf->fd, desc, fsize, 32) != (ssize_t)fsize) {
        free(desc);
        return R_ERR_DBF_TRUNCATED;
    }
    int vfp = dbf->version >= 0x30 && dbf->version <= 0x32;
    size_t nf = 0;
    size_t rec_off = 1; /* delete flag */
    int16_t bits = 0;   /* next free _NullFlags bit */
    int rc = R_OK;
    for (size_t k = 0; k < maxf && desc[k * 32] != 0x0D; k++) {
        const uint8_t* d = desc + k * 32;
        rx_fielddef* f = &dbf->fields[nf];
        memcpy(f->name, d, 11);
        f->name[10] = '\0';
        f->type = d[11];
        f->len = d[16];
        f->dec = d[17];
        f->flags = vfp ? d[18] : 0;
        rx_strtoupper(f->name);
        dbf->null_bit[nf] = dbf->var_bit[nf] = -1;
        if (vfp && f->type == '0') { /* hidden _NullFlags column */
            dbf->null_off = rec_off;
            dbf->null_len = f->len;
            rec_off += f->len;
            memset(f, 0, sizeof(*f));
            continue;
        }
        if (vfp && (f->type == 'V' || f->type == 'Q')) {
            f->type = RFT_C; /* varchar/varbinary: a flag bit marks short values */
            dbf->var_bit[nf] = bits++;
        } else if (vfp && f->type == 'W') {
            f->type = RFT_G; /* blob */
        }
        if (f->flags & RX_FLD_NULLABLE) {
            dbf->null_bit[nf] = bits++;
        }
        switch (f->type) {
        case RFT_C:
            if (f->len == 0) {
                f->len = 1;
            }
            break;
        case RFT_N:
        case RFT_F:
            /* FoxPro stops at 20 digits; other programs write wider fields */
            if (f->len < 1 || f->len > 50 || f->dec > 18) {
                rc = R_ERR_DBF_FIELDS;
            }
            break;
        case RFT_L:
            f->len = 1;
            break;
        case RFT_M:
        case RFT_G:
        case RFT_P:
            f->len = vfp && f->len == 4 ? 4 : 10;
            dbf->has_memo = 1;
            break;
        case RFT_I:
            f->len = 4;
            break;
        case RFT_D:
        case RFT_Y:
        case RFT_B:
        case RFT_T:
            f->len = 8;
            break;
        default:
            rc = R_ERR_DBF_FIELDS;
            break;
        }
        if (rc != R_OK) {
            break;
        }
        dbf->foff[nf] = rec_off;
        rec_off += f->len;
        nf++;
    }
    free(desc);
    dbf->nfld = nf;
    if (rc != R_OK || nf == 0) {
        return R_ERR_DBF_FIELDS;
    }
    if (rec_off > dbf->rec_size) {
        rx_log(RX_LOG_ERROR, "%s: fields need %zu bytes but records hold %u", dbf->path, rec_off,
               dbf->rec_size);
        return R_ERR_DBF_HEADER; /* reading such a record would overrun it */
    }
    if (rec_off != dbf->rec_size) {
        rx_log(RX_LOG_WARN, "%s: computed record size %zu != header %u", dbf->path, rec_off,
               dbf->rec_size);
    }
    return R_OK;
}

int rx_dbf_open(const char* path, int mode, rx_dbf** out) {
    if (!path || !out) {
        return R_ERR_RANGE;
    }
    *out = NULL;
    char rjn[264];
    rjn_path_for(path, rjn, sizeof(rjn));
    int prc = (mode & RD_READONLY) ? R_OK : rx_pack_recover(path, rjn);
    if (prc != R_OK) {
        return prc;
    }
    int fd = open(path, open_flags_for(mode) | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return R_ERR_IO_NOTFOUND;
        }
        if (errno == EACCES || errno == EBUSY) {
            return R_ERR_FILE_IN_USE;
        }
        if (errno == EROFS) {
            return R_ERR_IO_PERM;
        }
        return R_ERR_IO_OPEN;
    }
    rx_dbf* dbf = calloc(1, sizeof(*dbf));
    if (!dbf) {
        RX_FATAL("out of memory");
    }
    dbf->order_file = -1;
    dbf->order_tag = -1;
    dbf->fd = fd;
    dbf->mode = mode;
    dbf->readonly = (mode & RD_READONLY) != 0;
    dbf->exclusive = (mode & RD_EXCLUSIVE) != 0;
    dbf->memo_fd = -1;
    dbf->memo_ro = 0;
    dbf->rjn_fd = -1;
    if (strlen(path) >= sizeof(dbf->path)) {
        rx_dbf_close(dbf);
        return R_ERR_IO_OPEN;
    }
    snprintf(dbf->path, sizeof(dbf->path), "%s", path);
    memcpy(dbf->rjn_path, rjn, sizeof(rjn));
    int lrc = rx_open_register(dbf);
    if (lrc != R_OK) {
        rx_dbf_close(dbf);
        return lrc;
    }

    uint8_t hdr[32];
    ssize_t got = read(fd, hdr, sizeof(hdr));
    if (got < 32) {
        rx_dbf_close(dbf);
        return got < 0 ? R_ERR_IO_READ : R_ERR_DBF_TRUNCATED;
    }
    dbf->version = hdr[0];
    if (!accepted_version(dbf->version)) {
        rx_dbf_close(dbf);
        return R_ERR_DBF_MAGIC;
    }
    dbf->hdr_yy = hdr[1];
    dbf->hdr_mm = hdr[2];
    dbf->hdr_dd = hdr[3];
    dbf->nrec = rd32(hdr + 4);
    dbf->header_size = rd16(hdr + 8);
    dbf->rec_size = rd16(hdr + 10);
    dbf->hdr_flags = hdr[28];
    dbf->lang_driver = hdr[29];
    if (dbf->header_size < 65 || dbf->rec_size < 1) {
        rx_dbf_close(dbf);
        return R_ERR_DBF_HEADER;
    }
    int cp = rx_mark_to_cp(dbf->lang_driver);
    if (cp == -1) {
        rx_log(RX_LOG_WARN, "%s: unknown code page mark 0x%02X, no conversion", path,
               dbf->lang_driver);
        cp = 0;
    }
    dbf->codepage = cp;

    lrc = read_fields(dbf);
    if (lrc != R_OK) {
        rx_dbf_close(dbf);
        return lrc;
    }
    dbf->recbuf = malloc(dbf->rec_size);
    if (!dbf->recbuf) {
        rx_dbf_close(dbf);
        RX_FATAL("out of memory");
    }
    if (dbf->has_memo) {
        dbf->memo_kind = memo_kind_for(dbf->version);
        dbf->memo_bs = dbf->memo_kind == RX_MEMO_FPT ? 64 : 512;
        memo_path_for(path, dbf->memo_kind, dbf->memo_path, sizeof(dbf->memo_path));
    }

    /* Default alias: file stem, uppercased. */
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char stem[11];
    size_t sn = 0;
    for (size_t i = 0; base[i] && base[i] != '.' && sn < 10; i++) {
        stem[sn++] = base[i];
    }
    stem[sn] = '\0';
    rx_strtoupper(stem);
    snprintf(dbf->alias, sizeof(dbf->alias), "%s", stem);

    /* Initial position: record 1; empty table is both BOF and EOF. */
    dbf->recno = 1;
    dbf->bof = 0;
    dbf->eof = dbf->nrec == 0;
    dbf->deleted = 0;

    lrc = rx_index_attach_structural(dbf);
    if (lrc != R_OK) {
        rx_log(RX_LOG_WARN, "%s: the structural index cannot be read (%d)", path, lrc);
        if (!dbf->readonly) {
            rx_dbf_close(dbf); /* edits would leave it out of date */
            return R_ERR_CDX_VARIANT;
        }
    }
    /* a transaction whose owner died is rolled back; a live one is not */
    if (hdr[30] != 0) {
        if (dbf->readonly) {
            rx_log(RX_LOG_WARN, "%s: table has an unfinished transaction", path);
        } else if ((lrc = rx_journal_recover(dbf)) != R_OK) {
            rx_dbf_close(dbf);
            return lrc;
        }
    }
    uint32_t cap = file_capacity(dbf);
    if (dbf->nrec > cap) {
        rx_log(RX_LOG_WARN, "%s: header counts %u records, the file holds %u", path, dbf->nrec,
               cap);
        if (!dbf->readonly) {
            rx_dbf_close(dbf);
            return R_ERR_DBF_TRUNCATED;
        }
        dbf->nrec = cap;
        dbf->eof = cap == 0;
    }
    *out = dbf;
    return R_OK;
}

int rx_dbf_close(rx_dbf* dbf) {
    if (!dbf) {
        return R_OK;
    }
    if (dbf->in_txn) {
        rx_rollback(dbf); /* closing with an open transaction rolls back */
    }
    int rc = rx_flush(dbf);
    int irc = rx_index_close_all(dbf);
    rx_unlock_all(dbf);
    rx_open_unregister(dbf); /* closing the descriptor drops its locks */
    if (dbf->memo_fd >= 0) {
        close(dbf->memo_fd);
    }
    if (dbf->fd >= 0) {
        close(dbf->fd);
    }
    free(dbf->fields);
    free(dbf->foff);
    free(dbf->null_bit);
    free(dbf->var_bit);
    free(dbf->rcache);
    free(dbf->recbuf);
    free(dbf->locks);
    free(dbf->jbits);
    free(dbf);
    return rc != R_OK ? rc : irc;
}

int rx_dbf_reopen(rx_dbf* dbf, int newmode) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->mode == newmode) {
        return R_OK;
    }
    if (dbf->in_txn) {
        return R_ERR_DBF_UNSUPPORTED;
    }
    int rc = rx_flush(dbf);
    if (rc == R_OK) {
        rc = rx_index_flush(dbf);
    }
    if (rc != R_OK) {
        return rc;
    }
    int fd = open(dbf->path, open_flags_for(newmode) | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? R_ERR_IO_NOTFOUND : R_ERR_IO_OPEN;
    }
    rx_unlock_all(dbf);
    rx_open_unregister(dbf);
    close(dbf->fd);
    dbf->fd = fd;
    dbf->mode = newmode;
    dbf->readonly = (newmode & RD_READONLY) != 0;
    dbf->exclusive = (newmode & RD_EXCLUSIVE) != 0;
    if (dbf->memo_fd >= 0) {
        close(dbf->memo_fd);
        dbf->memo_fd = -1;
        dbf->memo_ro = 0;
    }
    rc = rx_open_register(dbf);
    if (rc != R_OK) {
        /* someone else got in between: fall back to a reader of the file */
        dbf->mode = RD_READONLY;
        dbf->readonly = 1;
        dbf->exclusive = 0;
        rx_open_register(dbf);
    }
    uint8_t c[4];
    rx_dbf_cache_inv(dbf);
    if (pread(fd, c, 4, 4) == 4) { /* others may have appended records */
        dbf->nrec = rd32(c);
        if (dbf->recno > dbf->nrec) {
            dbf->recno = dbf->nrec + 1;
            dbf->eof = 1;
        }
    }
    return rc;
}

#define RX_DBCACHE (256u * 1024u) /**< read-ahead block, spec 11.3 LIST gate (M10) */
#define RX_CACHE_MS 100           /**< how long a shared table may serve cached records */

void rx_dbf_cache_inv(rx_dbf* dbf) {
    if (dbf) {
        dbf->rcache_len = 0;
    }
}

int rx_dbf_load_rec(rx_dbf* dbf) {
    if (dbf->eof || dbf->recno < 1 || dbf->recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    off_t off = (off_t)dbf->header_size + (off_t)(dbf->recno - 1) * dbf->rec_size;
    /* M10 11.3: sequential record walks (LIST/SCAN/BROWSE over 100k+ rows) go
       through a 256 KiB read-ahead block instead of one pread per record.
       Every write and every lock drops it (rx_dbf_cache_inv); on a table that
       others may write it also expires, so their changes show up promptly. */
    if (!dbf->rcache) {
        dbf->rcache = malloc(RX_DBCACHE);
        if (!dbf->rcache) {
            RX_FATAL("out of memory");
        }
        dbf->rcache_len = 0;
    }
    if (dbf->rcache_len && rx_dbf_multi(dbf) && rx_now_ms() - dbf->rcache_ms > RX_CACHE_MS) {
        dbf->rcache_len = 0;
    }
    if (!(off >= dbf->rcache_off &&
          off + (off_t)dbf->rec_size <= dbf->rcache_off + (off_t)dbf->rcache_len)) {
        ssize_t got = pread(dbf->fd, dbf->rcache, RX_DBCACHE, off);
        if (got < 0) {
            return R_ERR_IO_READ;
        }
        if ((size_t)got < dbf->rec_size) {
            return R_ERR_DBF_TRUNCATED;
        }
        dbf->rcache_off = off;
        dbf->rcache_len = (size_t)got;
        dbf->rcache_ms = rx_now_ms();
    }
    memcpy(dbf->recbuf, dbf->rcache + (off - dbf->rcache_off), dbf->rec_size);
    dbf->deleted = dbf->recbuf[0] == 0x2A;
    dbf->loaded_rec = dbf->recno;
    return R_OK;
}

/* M10 (spec 11.3 perf): recbuf accessor that is only valid while it holds the
   current record; returns NULL otherwise so callers can fall back to
   rx_dbf_get (which re-reads from disk). recbuf always holds record
   loaded_rec, so a direct recno change without a load is detected. */
const uint8_t* rx_dbf_cur_recbuf(const rx_dbf* dbf, size_t* reclen) {
    if (!dbf || !dbf->recbuf) {
        return NULL;
    }
    if (dbf->eof || dbf->recno < 1 || dbf->recno > dbf->nrec) {
        return NULL;
    }
    if (dbf->loaded_rec != dbf->recno) {
        return NULL;
    }
    if (reclen) {
        *reclen = dbf->rec_size;
    }
    return dbf->recbuf;
}

int rx_dbf_write_rec(rx_dbf* dbf) {
    rx_dbf_cache_inv(dbf);
    if (dbf->recno < 1 || dbf->recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    off_t off = (off_t)dbf->header_size + (off_t)(dbf->recno - 1) * dbf->rec_size;
    ssize_t put = pwrite(dbf->fd, dbf->recbuf, dbf->rec_size, off);
    if (put != (ssize_t)dbf->rec_size) {
        return R_ERR_IO_WRITE;
    }
    dbf->dirty = 0;
    return R_OK;
}

int rx_dbf_read_raw(const rx_dbf* dbf, uint32_t recno, uint8_t* buf) {
    if (!dbf || recno < 1 || recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    off_t off = (off_t)dbf->header_size + (off_t)(recno - 1) * dbf->rec_size;
    ssize_t got = pread(dbf->fd, buf, dbf->rec_size, off);
    if (got != (ssize_t)dbf->rec_size) {
        return got < 0 ? R_ERR_IO_READ : R_ERR_DBF_TRUNCATED;
    }
    return R_OK;
}

int rx_dbf_goto(rx_dbf* dbf, uint32_t recno) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (recno > dbf->nrec || dbf->nrec == 0) {
        rx_dbf_refresh(dbf); /* someone may have appended it */
    }
    if (dbf->nrec == 0) {
        dbf->recno = 1;
        dbf->bof = 1;
        dbf->eof = 1;
        return R_OK;
    }
    if (recno < 1 || recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    dbf->recno = recno;
    dbf->bof = 0;
    dbf->eof = 0;
    dbf->dirty = 0;
    return rx_dbf_load_rec(dbf);
}

int rx_dbf_skip(rx_dbf* dbf, int32_t delta) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->eof || (int64_t)dbf->recno + delta > (int64_t)dbf->nrec) {
        rx_dbf_refresh(dbf);
    }
    if (dbf->nrec == 0) {
        dbf->recno = 1;
        dbf->bof = 1;
        dbf->eof = 1;
        return R_OK;
    }
    /* logical position: past-end counts as nrec+1 (spec \u00a77.6 BOF/EOF rules) */
    int64_t base = dbf->eof ? (int64_t)dbf->nrec + 1 : (int64_t)dbf->recno;
    int64_t target = base + delta;
    if (target < 1) {
        dbf->recno = 1;
        dbf->bof = 1;
        dbf->eof = 0;
        dbf->dirty = 0;
        return rx_dbf_load_rec(dbf);
    }
    if (target > (int64_t)dbf->nrec) {
        dbf->recno = dbf->nrec + 1;
        dbf->eof = 1;
        dbf->bof = 0;
        dbf->deleted = 0;
        dbf->dirty = 0;
        return R_OK;
    }
    dbf->recno = (uint32_t)target;
    dbf->bof = 0;
    dbf->eof = 0;
    dbf->dirty = 0;
    return rx_dbf_load_rec(dbf);
}

int rx_dbf_bof(const rx_dbf* dbf, int* out) {
    *out = dbf ? dbf->bof : 1;
    return R_OK;
}

int rx_dbf_eof(const rx_dbf* dbf, int* out) {
    *out = dbf ? dbf->eof : 1;
    return R_OK;
}

int rx_dbf_recount(rx_dbf* dbf, uint32_t* out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    rx_dbf_refresh(dbf);
    *out = dbf->nrec;
    return R_OK;
}

int rx_dbf_recno(const rx_dbf* dbf, uint32_t* out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->recno;
    return R_OK;
}

int rx_dbf_get(rx_dbf* dbf, size_t fldidx, rval* out) {
    if (!dbf || !out) {
        return R_ERR_RANGE;
    }
    if (fldidx >= dbf->nfld) {
        return R_ERR_FIELD;
    }
    const rx_fielddef* f = &dbf->fields[fldidx];
    if (dbf->eof || dbf->nrec == 0) {
        /* FoxPro: reading fields past EOF yields blank values, not an error */
        blank_value(f, out);
        return R_OK;
    }
    /* a dirty buffer holds not-yet-flushed writes (rx_dbf_put); do not
       reload it from disk, or reads would not see pending writes */
    int rc;
    if (!dbf->dirty) {
        rc = rx_dbf_load_rec(dbf);
        if (rc != R_OK) {
            return rc;
        }
    }
    const uint8_t* raw = dbf->recbuf + dbf->foff[fldidx];
    if (flag_bit(dbf, dbf->recbuf, dbf->null_bit[fldidx])) {
        blank_value(f, out); /* no NULL in this language: it reads as empty */
        return R_OK;
    }
    if (flag_bit(dbf, dbf->recbuf, dbf->var_bit[fldidx])) {
        /* short varchar: the last byte is the length */
        uint8_t n = raw[f->len - 1];
        return rx_field_decode_char(dbf, raw, n < f->len ? n : f->len, out);
    }
    if (f->type == RFT_M) {
        uint32_t blk = rx_blk_get(f, raw);
        out->t = RX_T_M;
        out->u.memo.blk = blk;
        out->u.memo.loaded = NULL;
        if (blk == 0) {
            r_str* e = calloc(1, sizeof(r_str));
            if (!e) {
                RX_FATAL("out of memory");
            }
            e->utf8 = rx_strdup("");
            e->n = 0;
            out->u.memo.loaded = e;
            return R_OK;
        }
        rc = rx_memo_open(dbf, 0);
        if (rc != R_OK) {
            return rc;
        }
        r_str* txt = NULL;
        if (dbf->memo_kind == RX_MEMO_FPT) {
            rc = rx_memo_fpt_read(dbf, blk, &txt);
        } else {
            rc = rx_memo_dbt_read(dbf, blk, &txt);
        }
        if (rc != R_OK) {
            return rc;
        }
        if (!txt) {
            txt = calloc(1, sizeof(r_str));
            if (!txt) {
                RX_FATAL("out of memory");
            }
            txt->utf8 = rx_strdup("");
            txt->n = 0;
        }
        out->u.memo.loaded = txt;
        return R_OK;
    }
    if (f->type == RFT_G || f->type == RFT_P) {
        uint32_t blk = rx_blk_get(f, raw);
        out->t = RX_T_G;
        out->u.g.n = 0;
        out->u.g.bytes = NULL;
        if (blk == 0) {
            return R_OK;
        }
        rc = rx_memo_open(dbf, 0);
        if (rc != R_OK) {
            return rc;
        }
        if (dbf->memo_kind == RX_MEMO_FPT) {
            uint8_t* bytes = NULL;
            size_t n = 0;
            rc = rx_memo_fpt_read_raw(dbf, blk, &bytes, &n);
            if (rc == R_OK) {
                out->u.g.bytes = bytes;
                out->u.g.n = n;
            }
        }
        return rc;
    }
    return rx_field_decode(dbf, fldidx, raw, out);
}

int rx_dbf_put(rx_dbf* dbf, size_t fldidx, const rval* in) {
    if (!dbf || !in) {
        return R_ERR_RANGE;
    }
    if (fldidx >= dbf->nfld) {
        return R_ERR_FIELD;
    }
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    if (dbf->eof || dbf->nrec == 0 || dbf->recno < 1 || dbf->recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    if (!dbf->dirty) {
        int rc = rx_dbf_load_rec(dbf);
        if (rc != R_OK) {
            return rc;
        }
    }
    const rx_fielddef* f = &dbf->fields[fldidx];
    uint8_t* raw = dbf->recbuf + dbf->foff[fldidx];
    if (f->type == RFT_M) {
        /* memo write goes through the sidecar; store the block number */
        const char* txt = "";
        size_t tn = 0;
        if (in->t == RX_T_C) {
            txt = in->u.c.utf8 ? in->u.c.utf8 : "";
            tn = in->u.c.n;
        } else if (in->t == RX_T_M && in->u.memo.loaded) {
            txt = in->u.memo.loaded->utf8 ? in->u.memo.loaded->utf8 : "";
            tn = in->u.memo.loaded->n;
        } else if (in->t == RX_T_U) {
            txt = "";
            tn = 0;
        } else {
            return R_ERR_TYPE; /* memos take character values only */
        }
        uint32_t old_blk = rx_blk_get(f, raw);
        int rc = rx_memo_open(dbf, 1);
        if (rc != R_OK) {
            return rc;
        }
        uint32_t new_blk = old_blk;
        rc = rx_journal_rec(dbf, dbf->recno);
        if (rc == R_OK) {
            rc = rx_hdr_lock(dbf); /* one allocation at a time */
        }
        if (rc != R_OK) {
            return rc;
        }
        if (tn == 0) {
            new_blk = 0; /* an empty memo occupies no block */
        } else if (dbf->memo_kind == RX_MEMO_FPT) {
            rc = rx_memo_fpt_write(dbf, txt, tn, old_blk, &new_blk);
        } else {
            rc = rx_memo_dbt_write(dbf, txt, tn, old_blk, &new_blk);
        }
        rx_hdr_unlock(dbf);
        if (rc != R_OK) {
            return rc;
        }
        rx_blk_set(f, raw, new_blk);
        set_flag_bit(dbf, dbf->recbuf, dbf->null_bit[fldidx], 0);
        dbf->dirty = 1;
        return R_OK;
    }
    if (f->type == RFT_G || f->type == RFT_P) {
        return R_ERR_DBF_UNSUPPORTED; /* read-only in v1.0 (spec \u00a78.2) */
    }
    size_t used = 0;
    int rc = rx_field_encode(dbf, fldidx, in, raw, &used);
    if (rc == R_OK) {
        set_flag_bit(dbf, dbf->recbuf, dbf->null_bit[fldidx], 0);
        if (dbf->var_bit[fldidx] >= 0) {
            int shorter = used < f->len;
            set_flag_bit(dbf, dbf->recbuf, dbf->var_bit[fldidx], shorter);
            if (shorter) {
                raw[f->len - 1] = (uint8_t)used;
            }
        }
        dbf->dirty = 1;
    }
    return rc;
}

int rx_flush(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->readonly) {
        return R_OK; /* nothing can be dirty */
    }
    if (dbf->dirty) {
        int rc = rx_index_before_write(dbf);
        if (rc == R_OK) {
            rc = rx_journal_rec(dbf, dbf->recno);
        }
        if (rc != R_OK) {
            return rc;
        }
        rc = rx_dbf_write_rec(dbf);
        if (rc != R_OK) {
            return rc;
        }
        return rx_dbf_touch(dbf);
    }
    return R_OK;
}

/* ---- M2 write operations ---- */

/* the header lock is held: extend the file by one blank record */
static int append_blank(rx_dbf* dbf) {
    int rc = rx_index_before_write(dbf);
    if (rc != R_OK) {
        return rc;
    }
    rx_dbf_refresh(dbf);
    uint32_t recno = dbf->nrec + 1;
    if (dbf->nrec == UINT32_MAX) {
        return R_ERR_RANGE;
    }
    rc = rx_autolock(dbf, recno); /* fails while someone holds the file lock */
    if (rc != R_OK) {
        return rc;
    }
    off_t rec_off = (off_t)dbf->header_size + (off_t)dbf->nrec * dbf->rec_size;
    struct stat st;
    if (fstat(dbf->fd, &st) != 0 || st.st_size < rec_off) {
        return R_ERR_DBF_TRUNCATED;
    }
    rc = rx_journal_append(dbf, recno);
    if (rc != R_OK) {
        return rc;
    }
    uint8_t* rec = malloc((size_t)dbf->rec_size + 1);
    if (!rec) {
        RX_FATAL("out of memory");
    }
    rx_dbf_blank(dbf, rec);
    rec[dbf->rec_size] = 0x1A; /* end-of-file marker */
    memcpy(dbf->recbuf, rec, dbf->rec_size);
    ssize_t want = (ssize_t)dbf->rec_size + 1;
    rc = pwrite(dbf->fd, rec, (size_t)want, rec_off) == want ? R_OK : R_ERR_IO_WRITE;
    free(rec);
    if (rc != R_OK) {
        return rc;
    }
    dbf->nrec = recno;
    dbf->recno = recno;
    dbf->loaded_rec = recno;
    dbf->bof = 0;
    dbf->eof = 0;
    dbf->deleted = 0;
    dbf->dirty = 0;
    return rx_dbf_write_nrec(dbf);
}

int rx_dbf_append(rx_dbf* dbf, uint32_t* recno) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    rx_dbf_cache_inv(dbf);
    int rc = rx_hdr_lock(dbf);
    if (rc != R_OK) {
        return rc;
    }
    rc = append_blank(dbf);
    rx_hdr_unlock(dbf);
    if (rc == R_OK) {
        rc = rx_dbf_touch(dbf);
    }
    if (rc == R_OK && recno) {
        *recno = dbf->nrec;
    }
    return rc;
}

int rx_dbf_put_raw(rx_dbf* dbf, const uint8_t* raw) {
    rx_dbf_cache_inv(dbf);
    if (!dbf || !raw) {
        return R_ERR_RANGE;
    }
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    if (dbf->recno < 1 || dbf->recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    memcpy(dbf->recbuf, raw, dbf->rec_size);
    dbf->deleted = dbf->recbuf[0] == 0x2A;
    dbf->dirty = 1;
    return R_OK;
}

int rx_dbf_set_deleted(rx_dbf* dbf, int del) {
    rx_dbf_cache_inv(dbf);
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    if (dbf->eof || dbf->recno < 1 || dbf->recno > dbf->nrec) {
        return R_ERR_DBF_RECNO;
    }
    if (!dbf->dirty) {
        int rc = rx_dbf_load_rec(dbf);
        if (rc != R_OK) {
            return rc;
        }
    }
    int rc = rx_index_before_write(dbf);
    if (rc == R_OK) {
        rc = rx_journal_rec(dbf, dbf->recno);
    }
    if (rc != R_OK) {
        return rc;
    }
    dbf->recbuf[0] = del ? 0x2A : 0x20;
    dbf->deleted = del ? 1 : 0;
    rc = rx_dbf_write_rec(dbf);
    if (rc != R_OK) {
        return rc;
    }
    return rx_dbf_touch(dbf);
}

void rx_dbf_set_found(rx_dbf* dbf, int found) {
    if (dbf) {
        dbf->found = found;
    }
}

int rx_dbf_found(const rx_dbf* dbf) {
    return dbf ? dbf->found : 0;
}

int rx_dbf_lupdate(const rx_dbf* dbf, int* y, int* m, int* d) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *y = dbf->hdr_yy < 80 ? 2000 + dbf->hdr_yy : 1900 + dbf->hdr_yy;
    *m = dbf->hdr_mm;
    *d = dbf->hdr_dd;
    return R_OK;
}

/* ---- memo sidecar open (lazy) ---- */

int rx_memo_open(rx_dbf* dbf, int for_write) {
    if (!dbf->has_memo) {
        return R_ERR_DBF_MEMO;
    }
    if (dbf->memo_fd >= 0) {
        if (for_write && dbf->memo_ro && !dbf->readonly) {
            /* upgrade the sidecar handle to read-write for the first write */
            close(dbf->memo_fd);
            dbf->memo_fd = -1;
            dbf->memo_ro = 0;
        } else {
            return R_OK;
        }
    }
    int flags = (for_write && !dbf->readonly) ? O_RDWR : O_RDONLY;
    int fd = open(dbf->memo_path, flags | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        /* another case, as in MEMO.FPT beside memo.dbf */
        if (rx_file_find(dbf->memo_path)) {
            fd = open(dbf->memo_path, flags | O_CLOEXEC);
        } else {
            errno = ENOENT;
        }
    }
    int fresh = 0;
    if (fd < 0 && errno == ENOENT && for_write && !dbf->readonly) {
        fd = open(dbf->memo_path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        fresh = fd >= 0;
    }
    if (fd < 0) {
        return errno == ENOENT ? R_ERR_DBF_MEMO : R_ERR_IO_OPEN;
    }
    uint8_t h[512];
    ssize_t got = pread(fd, h, sizeof(h), 0);
    if (got < 8 && got >= 0 && for_write && !dbf->readonly) {
        /* new or empty: write the header, once */
        int rc = rx_hdr_lock(dbf);
        if (rc == R_OK) {
            got = pread(fd, h, sizeof(h), 0);
            if (got < 8) {
                rx_memo_header(dbf, rx_memo_first(dbf), h);
                got = pwrite(fd, h, sizeof(h), 0);
                rc = got == (ssize_t)sizeof(h) ? R_OK : R_ERR_IO_WRITE;
            }
            rx_hdr_unlock(dbf);
        }
        if (rc != R_OK) {
            close(fd);
            return rc;
        }
    }
    if (got < 8) {
        close(fd);
        return R_ERR_DBF_MEMO;
    }
    if (fresh && dbf->version >= 0x30 && dbf->version <= 0x32) {
        rx_dbf_header_flag(dbf, 2, 1);
    }
    dbf->memo_fd = fd;
    dbf->memo_ro = (flags == O_RDONLY);
    if (dbf->memo_kind == RX_MEMO_FPT) {
        uint32_t bs = ((uint32_t)h[6] << 8) | h[7];
        dbf->memo_bs = bs ? bs : 64;
    } else {
        uint32_t bs =
            got >= 22 && dbf->version == 0x8B ? (uint32_t)h[20] | ((uint32_t)h[21] << 8) : 0;
        dbf->memo_bs = bs ? bs : 512;
    }
    return R_OK;
}

/* ---- header introspection ---- */

int rx_dbf_field_count(const rx_dbf* dbf, size_t* out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->nfld;
    return R_OK;
}

int rx_dbf_field_def(const rx_dbf* dbf, size_t fldidx, rx_fielddef* out) {
    if (!dbf || fldidx >= dbf->nfld) {
        return R_ERR_FIELD;
    }
    *out = dbf->fields[fldidx];
    return R_OK;
}

int rx_dbf_field_index(const rx_dbf* dbf, const char* name, size_t* out) {
    if (!dbf || !name) {
        return R_ERR_RANGE;
    }
    char up[11];
    snprintf(up, sizeof(up), "%s", name);
    rx_strtoupper(up);
    for (size_t i = 0; i < dbf->nfld; i++) {
        if (strcmp(dbf->fields[i].name, up) == 0) {
            *out = i;
            return R_OK;
        }
    }
    return R_ERR_FIELD;
}

int rx_dbf_alias(const rx_dbf* dbf, const char** out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->alias;
    return R_OK;
}

int rx_dbf_set_alias(rx_dbf* dbf, const char* alias) {
    if (!dbf || !alias) {
        return R_ERR_RANGE;
    }
    char up[11];
    snprintf(up, sizeof(up), "%s", alias);
    rx_strtoupper(up);
    snprintf(dbf->alias, sizeof(dbf->alias), "%s", up);
    return R_OK;
}

int rx_dbf_deleted(const rx_dbf* dbf, int* out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->deleted;
    return R_OK;
}

int rx_dbf_path(const rx_dbf* dbf, const char** out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->path;
    return R_OK;
}

int rx_dbf_codepage(const rx_dbf* dbf, int* out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->codepage;
    return R_OK;
}

/* ---- locks / transactions in rlock.c / journal.c; indexes in cdx.c ---- */

int rx_dbf_is_exclusive(const rx_dbf* dbf) {
    return dbf ? dbf->exclusive : 0;
}

int rx_dbf_is_readonly(const rx_dbf* dbf) {
    return dbf ? dbf->readonly : 1;
}

int rx_dbf_version_mark(const rx_dbf* dbf, uint8_t* version, uint8_t* mark) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (version) {
        *version = dbf->version;
    }
    if (mark) {
        *mark = dbf->lang_driver;
    }
    return R_OK;
}

const uint8_t* rx_dbf_recbuf(const rx_dbf* dbf) {
    return dbf ? dbf->recbuf : NULL;
}

int rx_dbf_recsize(const rx_dbf* dbf, uint16_t* out) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    *out = dbf->rec_size;
    return R_OK;
}
