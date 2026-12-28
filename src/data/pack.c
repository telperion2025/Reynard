/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file pack.c
 * @brief PACK and ZAP (spec \u00a78.6). Both build complete replacement files
 *        next to the originals and swap them in with rename(2), so an
 *        interruption leaves either the old table or the new one:
 *
 *   1. write and sync <table>.RPK and, with memos, <memo>.RPK
 *   2. write and sync a "RJP1" marker in <stem>.RJN   (the commit point)
 *   3. rename both files over the originals, remove the marker
 *
 *        The next open finishes step 3 when it finds the marker
 *        (rx_pack_recover) and ignores leftovers from step 1. Memos are
 *        copied as raw bytes together with their type, so general and
 *        picture data and code pages pass through untouched.
 */
#define _XOPEN_SOURCE 700 /* realpath */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE /* st_mtimespec, which the line above hides */
#endif
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "data/data.h"
#include "util/util.h"

#define PACK_MAGIC "RJP1"
#define PACK_BUF (256u * 1024u)

typedef struct {
    int fd;
    int64_t off; /* file offset of buf[0] */
    size_t n;
    uint8_t* buf;
} out_file;

static int out_flush(out_file* o) {
    if (o->n && pwrite(o->fd, o->buf, o->n, (off_t)o->off) != (ssize_t)o->n) {
        return R_ERR_IO_WRITE;
    }
    o->off += (int64_t)o->n;
    o->n = 0;
    return R_OK;
}

static int out_put(out_file* o, const void* p, size_t n) {
    if (o->n + n > PACK_BUF) {
        int rc = out_flush(o);
        if (rc != R_OK) {
            return rc;
        }
    }
    if (n > PACK_BUF) {
        if (pwrite(o->fd, p, n, (off_t)o->off) != (ssize_t)n) {
            return R_ERR_IO_WRITE;
        }
        o->off += (int64_t)n;
        return R_OK;
    }
    memcpy(o->buf + o->n, p, n);
    o->n += n;
    return R_OK;
}

/* a replacement file with the original's permissions */
static int out_open(out_file* o, const char* path, int like_fd) {
    memset(o, 0, sizeof(*o));
    rx_unlink(path); /* leftover of an interrupted PACK */
    o->fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (o->fd < 0) {
        return R_ERR_IO_OPEN;
    }
    struct stat st;
    if (fstat(like_fd, &st) == 0 && fchmod(o->fd, st.st_mode & 07777) != 0) {
        rx_log(RX_LOG_WARN, "%s: cannot copy the file permissions", path);
    }
    o->buf = malloc(PACK_BUF);
    if (!o->buf) {
        RX_FATAL("out of memory");
    }
    return R_OK;
}

static int out_sync(out_file* o) {
    int rc = out_flush(o);
    return rc == R_OK ? rx_data_sync(o->fd) : rc;
}

/* the file a table name leads to: rename must not replace a symlink */
static void real_path(const char* path, char* out, size_t outsz) {
    char* r = realpath(path, NULL);
    snprintf(out, outsz, "%s", r ? r : path);
    free(r);
}

/* bytes occupied by memo blk, including its block header */
static int memo_extent(rx_dbf* dbf, uint32_t blk, size_t* n) {
    uint32_t bs = dbf->memo_bs;
    off_t off = (off_t)blk * bs;
    uint8_t h[8];
    ssize_t got = pread(dbf->memo_fd, h, sizeof(h), off);
    if (got < 1) {
        return R_ERR_DBF_MEMO;
    }
    struct stat st;
    if (fstat(dbf->memo_fd, &st) != 0) {
        return R_ERR_IO_READ;
    }
    uint64_t left = (uint64_t)(st.st_size - off);
    uint64_t len;
    if (dbf->memo_kind == RX_MEMO_FPT) {
        len = 8 + (((uint64_t)h[4] << 24) | ((uint64_t)h[5] << 16) | ((uint64_t)h[6] << 8) | h[7]);
    } else if (got == 8 && h[0] == 0xFF && h[1] == 0xFF && h[2] == 0x08 && h[3] == 0) {
        len = (uint64_t)h[4] | ((uint64_t)h[5] << 8) | ((uint64_t)h[6] << 16) |
              ((uint64_t)h[7] << 24);
    } else {
        /* dBase III: up to and including the 0x1A terminator */
        uint8_t b[512];
        len = left;
        for (uint64_t p = 0; p < left; p += sizeof(b)) {
            got = pread(dbf->memo_fd, b, sizeof(b), off + (off_t)p);
            const uint8_t* e = got > 0 ? memchr(b, 0x1A, (size_t)got) : NULL;
            if (e || got <= 0) {
                len = e ? p + (uint64_t)(e - b) + 1 : left;
                break;
            }
        }
    }
    if (len > left) {
        return R_ERR_DBF_MEMO;
    }
    *n = (size_t)len;
    return R_OK;
}

/* copy one memo to the end of m; *blk_io becomes its new block number */
static int copy_memo(rx_dbf* dbf, out_file* m, uint32_t* blk_io) {
    size_t n = 0;
    int rc = memo_extent(dbf, *blk_io, &n);
    if (rc != R_OK) {
        return rc;
    }
    uint32_t bs = dbf->memo_bs;
    size_t padded = (n + bs - 1) / bs * bs;
    uint8_t* b = calloc(1, padded ? padded : 1);
    if (!b) {
        RX_FATAL("out of memory");
    }
    if (pread(dbf->memo_fd, b, n, (off_t)*blk_io * bs) != (ssize_t)n) {
        rc = R_ERR_IO_READ;
    } else {
        *blk_io = (uint32_t)((m->off + (int64_t)m->n) / bs);
        rc = out_put(m, b, padded);
    }
    free(b);
    return rc;
}

static int is_memo(const rx_fielddef* f) {
    return f->type == RFT_M || f->type == RFT_G || f->type == RFT_P;
}

/* write the surviving records and their memos; keep=0 drops everything */
static int build(rx_dbf* dbf, out_file* o, out_file* m, int keep, uint32_t* kept_out) {
    uint8_t* hdr = malloc(dbf->header_size);
    uint8_t* rec = malloc(dbf->rec_size);
    if (!hdr || !rec) {
        RX_FATAL("out of memory");
    }
    int rc = pread(dbf->fd, hdr, dbf->header_size, 0) == (ssize_t)dbf->header_size ? R_OK
                                                                                   : R_ERR_IO_READ;
    if (rc == R_OK) {
        rc = out_put(o, hdr, dbf->header_size);
    }
    if (rc == R_OK && m) {
        uint32_t first = rx_memo_first(dbf);
        uint8_t mh[512];
        rx_memo_header(dbf, first, mh);
        rc = out_put(m, mh, sizeof(mh));
        uint8_t zero[512] = {0};
        for (int64_t at = 512; rc == R_OK && at < (int64_t)first * dbf->memo_bs; at += 512) {
            rc = out_put(m, zero, sizeof(zero));
        }
        if (rc == R_OK) {
            rc = out_flush(m);
            m->off = (int64_t)first * dbf->memo_bs;
        }
    }
    uint32_t kept = 0;
    for (uint32_t r = 1; keep && r <= dbf->nrec && rc == R_OK; r++) {
        rc = rx_dbf_read_raw(dbf, r, rec);
        if (rc != R_OK || rec[0] == 0x2A) {
            continue;
        }
        for (size_t fi = 0; m && fi < dbf->nfld && rc == R_OK; fi++) {
            const rx_fielddef* f = &dbf->fields[fi];
            uint8_t* raw = rec + dbf->foff[fi];
            uint32_t blk = is_memo(f) ? rx_blk_get(f, raw) : 0;
            if (blk) {
                rc = copy_memo(dbf, m, &blk);
                rx_blk_set(f, raw, blk);
            }
        }
        if (rc == R_OK) {
            rc = out_put(o, rec, dbf->rec_size);
            kept++;
        }
    }
    if (rc == R_OK) {
        uint8_t eofm = 0x1A;
        rc = out_put(o, &eofm, 1);
    }
    if (rc == R_OK) {
        rc = out_flush(o);
    }
    uint8_t c[4] = {(uint8_t)kept, (uint8_t)(kept >> 8), (uint8_t)(kept >> 16),
                    (uint8_t)(kept >> 24)};
    if (rc == R_OK && pwrite(o->fd, c, 4, 4) != 4) {
        rc = R_ERR_IO_WRITE;
    }
    if (rc == R_OK && m) {
        rc = out_flush(m);
        uint8_t mh[512];
        rx_memo_header(dbf, (uint32_t)(m->off / dbf->memo_bs), mh);
        if (rc == R_OK && pwrite(m->fd, mh, sizeof(mh), 0) != (ssize_t)sizeof(mh)) {
            rc = R_ERR_IO_WRITE;
        }
    }
    free(hdr);
    free(rec);
    *kept_out = kept;
    return rc;
}

/* marker: magic, then the NUL-terminated memo path ("" = no memo file) */
static int write_marker(const char* rjn, const char* memo) {
    int fd = open(rjn, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        return R_ERR_IO_OPEN;
    }
    size_t n = strlen(memo) + 1;
    int rc = R_OK;
    if (write(fd, PACK_MAGIC, 4) != 4 || write(fd, memo, n) != (ssize_t)n) {
        rc = R_ERR_IO_WRITE;
    }
    if (rc == R_OK) {
        rc = rx_data_sync(fd);
    }
    close(fd);
    if (rc != R_OK) {
        rx_unlink(rjn);
    }
    return rc;
}

/* rename the replacement over the original unless that already happened */
static int swap_in(const char* path) {
    char tmp[4096 + 8];
    snprintf(tmp, sizeof(tmp), "%s.RPK", path);
    return rename(tmp, path) == 0 || errno == ENOENT ? R_OK : R_ERR_IO_WRITE;
}

static int finish(const char* table, const char* memo, const char* rjn) {
    int rc = memo[0] ? swap_in(memo) : R_OK;
    if (rc == R_OK) {
        rc = swap_in(table);
    }
    if (rc == R_OK) {
        rx_data_sync_dir(table);
        rx_unlink(rjn);
        rx_data_sync_dir(rjn);
    }
    return rc;
}

int rx_pack_recover(const char* dbf_path, const char* rjn_path) {
    int fd = open(rjn_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return R_OK;
    }
    char b[4 + 4096];
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n < 5 || memcmp(b, PACK_MAGIC, 4) != 0) {
        return R_OK; /* a transaction journal */
    }
    if (b[n - 1] != '\0') {
        rx_unlink(rjn_path); /* the marker itself was cut short: not committed */
        return R_OK;
    }
    char table[4096];
    real_path(dbf_path, table, sizeof(table));
    return finish(table, b + 4, rjn_path);
}

static int rewrite(rx_dbf* dbf, int keep) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    if (!dbf->exclusive || dbf->peers) {
        return R_ERR_FILE_IN_USE; /* FoxPro: PACK and ZAP require exclusive use */
    }
    if (dbf->in_txn) {
        return R_ERR_DBF_UNSUPPORTED; /* documented: not inside a transaction */
    }
    rx_dbf_cache_inv(dbf);
    int rc = rx_flush(dbf);
    int memo = dbf->has_memo;
    if (rc == R_OK && memo) {
        rc = rx_memo_open(dbf, 1);
    }
    if (rc != R_OK) {
        return rc;
    }
    char table[4096], mpath[4096] = "", ttmp[4096 + 8], mtmp[4096 + 8] = "";
    real_path(dbf->path, table, sizeof(table));
    snprintf(ttmp, sizeof(ttmp), "%s.RPK", table);
    out_file o, m;
    memset(&m, 0, sizeof(m));
    m.fd = -1;
    rc = out_open(&o, ttmp, dbf->fd);
    if (rc == R_OK && memo) {
        real_path(dbf->memo_path, mpath, sizeof(mpath));
        snprintf(mtmp, sizeof(mtmp), "%s.RPK", mpath);
        rc = out_open(&m, mtmp, dbf->memo_fd);
    }
    uint32_t kept = 0;
    if (rc == R_OK) {
        rc = build(dbf, &o, memo ? &m : NULL, keep, &kept);
    }
    if (rc == R_OK) {
        rc = out_sync(&o);
    }
    if (rc == R_OK && memo) {
        rc = out_sync(&m);
    }
    free(o.buf);
    free(m.buf);
    if (rc == R_OK) {
        rc = rx_index_mark_all(dbf); /* record numbers are about to change */
    }
    if (rc == R_OK) {
        rc = write_marker(dbf->rjn_path, mpath);
    }
    if (rc != R_OK) {
        if (o.fd >= 0) {
            close(o.fd);
            rx_unlink(ttmp);
        }
        if (m.fd >= 0) {
            close(m.fd);
            rx_unlink(mtmp);
        }
        return rc;
    }
    /* carry on with the new files; lock the table before it has a name */
    rx_open_unregister(dbf);
    close(dbf->fd);
    dbf->fd = o.fd;
    if (memo) {
        close(dbf->memo_fd);
        dbf->memo_fd = m.fd;
        dbf->memo_ro = 0;
    }
    rc = rx_open_register(dbf);
    if (rc == R_OK) {
        rc = finish(table, mpath, dbf->rjn_path);
    }
    dbf->nrec = kept;
    dbf->dirty = 0;
    dbf->loaded_rec = 0;
    dbf->deleted = 0;
    dbf->recno = 1;
    dbf->bof = dbf->eof = kept == 0;
    if (rc == R_OK && kept) {
        rc = rx_dbf_load_rec(dbf);
    }
    return rc == R_OK ? rx_dbf_touch(dbf) : rc;
}

int rx_dbf_pack(rx_dbf* dbf) {
    return rewrite(dbf, 1);
}

int rx_dbf_zap(rx_dbf* dbf) {
    return rewrite(dbf, 0);
}
