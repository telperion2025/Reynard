/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file journal.c
 * @brief Before-image transaction journal (spec \u00a78.6). BEGIN TRANSACTION
 *        opens a <dbfstem>.RJN sidecar and stamps header byte 30; every
 *        write inside the transaction first records what it destroys;
 *        COMMIT appends a commit marker, clears the stamp and removes the
 *        sidecar; ROLLBACK replays the sidecar in reverse.
 *
 * Ordering: a journal entry reaches the disk before the write it protects,
 * and the table reaches the disk before the commit marker. An interrupted
 * transaction is therefore rolled back when the marker is missing and kept
 * when it is present. The owner holds the transaction lock (rlock.c), so
 * another process that finds the stamp can tell a live transaction, which
 * it leaves alone, from a crashed one, which it rolls back.
 *
 * Sidecar layout: "RJN2" then entries, each a tag byte, a u32le payload
 * length, a u32le checksum and the payload. Reading stops at the first
 * entry that is cut short or fails its checksum: the write it announces
 * never happened.
 *   'R' u32le recno + u32le count + count records of rec_size bytes
 *   'A' u32le recno (first appended record)
 *   'S' i64le memo file size + its 512-byte header
 *   'M' i64le memo file offset + the bytes that were there
 *   'C' commit marker
 * "RJN1" sidecars left behind by version 1.0.0 are still rolled back.
 */
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "data/data.h"
#include "util/util.h"

#define JHDR 9           /* tag + length + checksum */
#define JAHEAD_MAX 256u  /* most before-images written by one entry */
#define MEMO_HDR 512     /* memo file header block */
#define TXN_STAMP_OFF 30 /* header byte: incomplete transaction */
#define MAX_JOURNAL (1ull << 31)

static void w32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint32_t r32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void w64(uint8_t* p, uint64_t v) {
    w32(p, (uint32_t)v);
    w32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t r64(const uint8_t* p) {
    return r32(p) | ((uint64_t)r32(p + 4) << 32);
}

/* FNV-1a over the tag and the payload */
static uint32_t checksum(char tag, const uint8_t* p, size_t n) {
    uint32_t h = (2166136261u ^ (uint8_t)tag) * 16777619u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static off_t rec_offset(const rx_dbf* dbf, uint32_t recno) {
    return (off_t)dbf->header_size + (off_t)(recno - 1) * dbf->rec_size;
}

/* append one entry (buf has JHDR spare bytes in front of n payload bytes)
   and make it durable */
static int jentry(rx_dbf* dbf, char tag, uint8_t* buf, size_t n) {
    buf[0] = (uint8_t)tag;
    w32(buf + 1, (uint32_t)n);
    w32(buf + 5, checksum(tag, buf + JHDR, n));
    if (write(dbf->rjn_fd, buf, JHDR + n) != (ssize_t)(JHDR + n)) {
        return R_ERR_IO_WRITE;
    }
    return rx_data_sync(dbf->rjn_fd);
}

static int stamp(rx_dbf* dbf, int on) {
    uint8_t b = on ? 1 : 0;
    return pwrite(dbf->fd, &b, 1, TXN_STAMP_OFF) == 1 ? R_OK : R_ERR_IO_WRITE;
}

static int jbit_get(const rx_dbf* dbf, uint32_t recno) {
    return recno / 8 < dbf->njbits && (dbf->jbits[recno / 8] >> (recno % 8)) & 1;
}

static void jbit_set(rx_dbf* dbf, uint32_t recno) {
    size_t need = (size_t)recno / 8 + 1;
    if (need > dbf->njbits) {
        size_t nn = need * 2 + 64;
        uint8_t* nb = realloc(dbf->jbits, nn);
        if (!nb) {
            RX_FATAL("out of memory");
        }
        memset(nb + dbf->njbits, 0, nn - dbf->njbits);
        dbf->jbits = nb;
        dbf->njbits = nn;
    }
    dbf->jbits[recno / 8] |= (uint8_t)(1u << (recno % 8));
}

int rx_journal_rec(rx_dbf* dbf, uint32_t recno) {
    if (!dbf || !dbf->in_txn || jbit_get(dbf, recno)) {
        return R_OK; /* first before-image wins */
    }
    if (dbf->jfirst_append && recno >= dbf->jfirst_append) {
        return R_OK; /* rollback cuts appended records off */
    }
    int rc = rx_rlock(dbf, recno); /* held to the end of the transaction */
    if (rc != R_OK) {
        return rc;
    }
    /* A sequential pass over a table nobody else can edit journals ahead in
       growing chunks, so REPLACE ALL does not wait for the disk per record. */
    uint32_t count = 1;
    if (dbf->exclusive || dbf->flock_held) {
        dbf->jahead =
            recno == dbf->jnext && dbf->jahead < JAHEAD_MAX ? dbf->jahead * 2 : dbf->jahead;
        if (recno != dbf->jnext || dbf->jahead == 0) {
            dbf->jahead = 1;
        }
        uint32_t last = dbf->jfirst_append ? dbf->jfirst_append - 1 : dbf->nrec;
        while (count < dbf->jahead && recno + count <= last && !jbit_get(dbf, recno + count)) {
            count++;
        }
    }
    dbf->jnext = recno + count;
    /* the before-image is what the disk holds now: rx_dbf_put has already
       changed recbuf by the time rx_flush gets here */
    size_t body = (size_t)count * dbf->rec_size;
    uint8_t* buf = malloc(JHDR + 8 + body);
    if (!buf) {
        RX_FATAL("out of memory");
    }
    w32(buf + JHDR, recno);
    w32(buf + JHDR + 4, count);
    if (pread(dbf->fd, buf + JHDR + 8, body, rec_offset(dbf, recno)) != (ssize_t)body) {
        free(buf);
        return R_ERR_IO_READ;
    }
    rc = jentry(dbf, 'R', buf, 8 + body);
    free(buf);
    for (uint32_t i = 0; rc == R_OK && i < count; i++) {
        jbit_set(dbf, recno + i);
    }
    return rc;
}

int rx_journal_append(rx_dbf* dbf, uint32_t recno) {
    if (!dbf || !dbf->in_txn || dbf->jfirst_append) {
        return R_OK;
    }
    uint8_t b[JHDR + 4];
    w32(b + JHDR, recno);
    int rc = jentry(dbf, 'A', b, 4);
    if (rc == R_OK) {
        dbf->jfirst_append = recno;
        dbf->hdr_held++; /* nobody else may append behind our records */
    }
    return rc;
}

/* record the memo file's size and header before its first change */
static int journal_memo_state(rx_dbf* dbf) {
    if (dbf->jmemo) {
        return R_OK;
    }
    int rc = rx_hdr_lock(dbf); /* no other allocation until we are done */
    if (rc != R_OK) {
        return rc;
    }
    struct stat st;
    uint8_t b[JHDR + 8 + MEMO_HDR];
    memset(b, 0, sizeof(b));
    if (fstat(dbf->memo_fd, &st) != 0 || pread(dbf->memo_fd, b + JHDR + 8, MEMO_HDR, 0) < 0) {
        rc = R_ERR_IO_READ;
    } else {
        w64(b + JHDR, (uint64_t)st.st_size);
        rc = jentry(dbf, 'S', b, 8 + MEMO_HDR);
    }
    if (rc != R_OK) {
        rx_hdr_unlock(dbf);
        return rc;
    }
    dbf->jmemo = 1;
    dbf->jmemo_size = (int64_t)st.st_size;
    return R_OK;
}

int rx_memo_pwrite(rx_dbf* dbf, const void* data, size_t n, int64_t off) {
    if (dbf->in_txn) {
        int rc = journal_memo_state(dbf);
        if (rc != R_OK) {
            return rc;
        }
        /* bytes past the old end vanish on rollback; the rest is saved. The
           header (offset < 512) is already in the 'S' entry. */
        if (off >= MEMO_HDR && off < dbf->jmemo_size) {
            size_t old = n;
            if (off + (int64_t)n > dbf->jmemo_size) {
                old = (size_t)(dbf->jmemo_size - off);
            }
            uint8_t* b = malloc(JHDR + 8 + old);
            if (!b) {
                RX_FATAL("out of memory");
            }
            w64(b + JHDR, (uint64_t)off);
            rc = pread(dbf->memo_fd, b + JHDR + 8, old, (off_t)off) == (ssize_t)old
                     ? jentry(dbf, 'M', b, 8 + old)
                     : R_ERR_IO_READ;
            free(b);
            if (rc != R_OK) {
                return rc;
            }
        }
    }
    return pwrite(dbf->memo_fd, data, n, (off_t)off) == (ssize_t)n ? R_OK : R_ERR_IO_WRITE;
}

/* forget the transaction's in-memory state and release what it held */
static void txn_reset(rx_dbf* dbf) {
    int extra = (dbf->jfirst_append ? 1 : 0) + (dbf->jmemo ? 1 : 0);
    if (dbf->rjn_fd >= 0) {
        close(dbf->rjn_fd);
        dbf->rjn_fd = -1;
    }
    free(dbf->jbits);
    dbf->jbits = NULL;
    dbf->njbits = 0;
    dbf->jnext = dbf->jahead = 0;
    dbf->jfirst_append = 0;
    dbf->jmemo = 0;
    dbf->jmemo_size = 0;
    dbf->in_txn = 0;
    while (extra-- > 0) {
        rx_hdr_unlock(dbf);
    }
}

static int drop_sidecar(rx_dbf* dbf) {
    if (rx_unlink(dbf->rjn_path) != 0 && errno != ENOENT) {
        return R_ERR_IO_WRITE;
    }
    rx_data_sync_dir(dbf->rjn_path);
    return R_OK;
}

int rx_begin(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->readonly) {
        return R_ERR_IO_PERM;
    }
    if (dbf->in_txn) {
        return R_ERR_DBF_UNSUPPORTED; /* no nested transactions */
    }
    int rc = rx_flush(dbf); /* earlier edits are not part of the transaction */
    if (rc != R_OK) {
        return rc;
    }
    /* One transaction per table at a time; wait for the current one as SET
       REPROCESS says. If its owner died it must be rolled back before its
       journal is overwritten, so check the stamp with the lock held. */
    for (int tries = rx_lock_retries();; tries--) {
        uint8_t stamped = 0;
        rc = rx_journal_recover(dbf);
        if (rc != R_OK) {
            return rc;
        }
        rc = rx_txn_lock(dbf);
        if (rc != R_ERR_LOCK_CONFLICT) {
            if (pread(dbf->fd, &stamped, 1, TXN_STAMP_OFF) != 1 || stamped == 0) {
                break;
            }
            rx_txn_unlock(dbf);
        }
        if (tries <= 0) {
            return R_ERR_LOCK_CONFLICT;
        }
        struct timespec ts = {0, 10 * 1000 * 1000}; /* 10 ms */
        nanosleep(&ts, NULL);
    }
    /* no transaction is open, so a sidecar still lying here is a finished one */
    int fd = open(dbf->rjn_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        rx_txn_unlock(dbf);
        return R_ERR_IO_OPEN;
    }
    dbf->rjn_fd = fd;
    dbf->in_txn = 1;
    rx_dbf_refresh(dbf);
    rc = write(fd, "RJN2", 4) == 4 ? rx_data_sync(fd) : R_ERR_IO_WRITE;
    if (rc == R_OK) {
        rx_data_sync_dir(dbf->rjn_path);
        rc = stamp(dbf, 1);
    }
    if (rc != R_OK) {
        txn_reset(dbf);
        rx_unlink(dbf->rjn_path);
        rx_txn_unlock(dbf);
    }
    return rc;
}

/* ============================ replay ============================ */

typedef struct {
    size_t at; /* payload offset */
    size_t n;
    char tag;
} jent;

/* parse the sidecar into entries; stops at the first damaged one */
static size_t parse_entries(const rx_dbf* dbf, const uint8_t* buf, size_t total, jent** out) {
    int v1 = memcmp(buf, "RJN1", 4) == 0;
    jent* list = NULL;
    size_t n = 0, cap = 0, p = 4;
    while (p < total) {
        jent e = {0, 0, (char)buf[p]};
        size_t left = total - p - 1;
        if (v1) {
            e.at = p + 1;
            switch (e.tag) {
            case 'R':
                e.n = 4 + (size_t)dbf->rec_size;
                break;
            case 'H':
                e.n = 32;
                break;
            case 'A':
                e.n = 4;
                break;
            case 'M':
                e.n = left >= 20 ? 20 + (size_t)r32(buf + p + 9) : left + 1;
                break;
            case 'C':
                e.n = 0;
                break;
            default:
                e.n = left + 1;
                break;
            }
            if (e.n > left) {
                break;
            }
        } else {
            if (left < JHDR - 1) {
                break;
            }
            e.at = p + JHDR;
            e.n = r32(buf + p + 1);
            if (e.n > total - e.at || checksum(e.tag, buf + e.at, e.n) != r32(buf + p + 5)) {
                break;
            }
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            jent* nl = realloc(list, cap * sizeof(jent));
            if (!nl) {
                RX_FATAL("out of memory");
            }
            list = nl;
        }
        list[n++] = e;
        p = e.at + e.n;
    }
    *out = list;
    return n;
}

static int put(int fd, const void* b, size_t n, off_t off) {
    return pwrite(fd, b, n, off) == (ssize_t)n ? R_OK : R_ERR_IO_WRITE;
}

/* cut the table back to nrec records */
static int cut_table(rx_dbf* dbf, uint32_t nrec) {
    uint8_t c[4], eofm = 0x1A;
    w32(c, nrec);
    off_t end = rec_offset(dbf, nrec + 1);
    int rc = put(dbf->fd, c, 4, 4);
    if (rc == R_OK) {
        rc = put(dbf->fd, &eofm, 1, end);
    }
    if (rc == R_OK && rx_ftruncate(dbf->fd, (long)(end + 1)) != 0) {
        rc = R_ERR_IO_WRITE;
    }
    return rc;
}

static int undo(rx_dbf* dbf, const jent* e, const uint8_t* pl, int v1, uint32_t disk_nrec) {
    switch (e->tag) {
    case 'R': {
        if (e->n < 4) {
            return R_OK;
        }
        uint32_t recno = r32(pl), count = 1;
        size_t skip = 4;
        if (!v1) {
            count = e->n >= 8 ? r32(pl + 4) : 0;
            skip = 8;
        }
        if (recno < 1 || recno > disk_nrec || count > disk_nrec - recno + 1 ||
            e->n - skip != (size_t)count * dbf->rec_size) {
            return R_OK; /* not a record of this table */
        }
        return put(dbf->fd, pl + skip, e->n - skip, rec_offset(dbf, recno));
    }
    case 'A': {
        uint32_t recno = e->n == 4 ? r32(pl) : 0;
        return recno >= 1 && recno <= disk_nrec + 1 ? cut_table(dbf, recno - 1) : R_OK;
    }
    case 'S': {
        if (e->n != 8 + MEMO_HDR || !dbf->has_memo) {
            return R_OK;
        }
        int rc = rx_memo_open(dbf, 1);
        uint64_t size = r64(pl);
        size_t hn = size < MEMO_HDR ? (size_t)size : MEMO_HDR;
        if (rc == R_OK) {
            rc = put(dbf->memo_fd, pl + 8, hn, 0);
        }
        if (rc == R_OK && rx_ftruncate(dbf->memo_fd, (long)size) != 0) {
            rc = R_ERR_IO_WRITE;
        }
        return rc;
    }
    case 'M': {
        if (!dbf->has_memo) {
            return R_OK;
        }
        int rc = rx_memo_open(dbf, 1);
        if (rc != R_OK) {
            return rc;
        }
        if (!v1) {
            return e->n > 8 ? put(dbf->memo_fd, pl + 8, e->n - 8, (off_t)r64(pl)) : R_OK;
        }
        uint32_t oldn = r32(pl + 8);
        off_t unit = dbf->memo_kind == RX_MEMO_FPT ? (off_t)dbf->memo_bs : 512;
        if (r32(pl + 4) && oldn) {
            rc = put(dbf->memo_fd, pl + 20, oldn, (off_t)r32(pl) * unit + 8);
        }
        if (rc == R_OK && rx_ftruncate(dbf->memo_fd, (long)r64(pl + 12)) != 0) {
            rc = R_ERR_IO_WRITE;
        }
        return rc;
    }
    default:
        return R_OK;
    }
}

/* replay the sidecar in reverse, or keep the changes when it carries a
   commit marker; the table is durable and unstamped on success */
static int replay(rx_dbf* dbf, int* rolled_back) {
    rx_dbf_cache_inv(dbf);
    *rolled_back = 0;
    struct stat st;
    if (fstat(dbf->rjn_fd, &st) != 0) {
        return R_ERR_IO_READ;
    }
    size_t total = (size_t)st.st_size;
    if ((uint64_t)st.st_size > MAX_JOURNAL) {
        return R_ERR_IO_READ;
    }
    uint8_t* buf = malloc(total + 1);
    if (!buf) {
        RX_FATAL("out of memory");
    }
    if (pread(dbf->rjn_fd, buf, total, 0) != (ssize_t)total) {
        free(buf);
        return R_ERR_IO_READ;
    }
    int rc = R_OK;
    if (total >= 4) {
        int v1 = memcmp(buf, "RJN1", 4) == 0;
        if (!v1 && memcmp(buf, "RJN2", 4) != 0) {
            free(buf);
            return R_ERR_DBF_TRUNCATED; /* not a journal: leave it alone */
        }
        uint8_t c[4];
        uint32_t disk_nrec = dbf->nrec;
        if (pread(dbf->fd, c, 4, 4) == 4) {
            disk_nrec = r32(c);
        }
        jent* list = NULL;
        size_t n = parse_entries(dbf, buf, total, &list);
        if (n == 0 || list[n - 1].tag != 'C') {
            if (n > 0) { /* the keys go back with a rebuild; say so first */
                rc = rx_index_before_write(dbf);
            }
            for (size_t i = n; i-- > 0 && rc == R_OK;) {
                rc = undo(dbf, &list[i], buf + list[i].at, v1, disk_nrec);
            }
            *rolled_back = n > 0;
        }
        free(list);
    } /* shorter: the crash came before anything was written */
    free(buf);
    if (rc == R_OK) {
        rc = rx_data_sync(dbf->fd);
    }
    if (rc == R_OK && dbf->memo_fd >= 0 && !dbf->memo_ro) {
        rc = rx_data_sync(dbf->memo_fd);
    }
    if (rc == R_OK) {
        rc = stamp(dbf, 0);
    }
    if (rc != R_OK) {
        return rc;
    }
    uint8_t c[4];
    if (pread(dbf->fd, c, 4, 4) == 4) {
        dbf->nrec = r32(c);
    }
    dbf->dirty = 0;
    dbf->loaded_rec = 0;
    if (dbf->nrec == 0 || dbf->recno > dbf->nrec) {
        dbf->recno = dbf->nrec + 1;
        dbf->eof = 1;
    } else if (!dbf->eof && dbf->recbuf) {
        rx_dbf_load_rec(dbf);
    }
    return R_OK;
}

int rx_rollback(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (!dbf->in_txn) {
        return R_ERR_DBF_UNSUPPORTED; /* ROLLBACK without BEGIN (App. D surface) */
    }
    int undone = 0;
    int rc = replay(dbf, &undone);
    if (rc == R_OK) {
        rc = drop_sidecar(dbf);
    } /* otherwise the stamp and the sidecar stay for the next open */
    if (undone) {
        dbf->idx_stale = 1;
    }
    txn_reset(dbf);
    rx_txn_unlock(dbf);
    rx_unlock_all(dbf);
    return rc;
}

int rx_commit(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (!dbf->in_txn) {
        return R_ERR_DBF_UNSUPPORTED;
    }
    int rc = rx_flush(dbf);
    if (rc == R_OK) {
        rc = rx_data_sync(dbf->fd);
    }
    if (rc == R_OK && dbf->memo_fd >= 0 && !dbf->memo_ro) {
        rc = rx_data_sync(dbf->memo_fd);
    }
    if (rc == R_OK) {
        uint8_t c[JHDR];
        rc = jentry(dbf, 'C', c, 0); /* the commit point */
    }
    if (rc != R_OK) {
        return rc; /* still open: the caller can retry or roll back */
    }
    rc = stamp(dbf, 0);
    if (rc == R_OK) {
        rc = drop_sidecar(dbf);
    }
    txn_reset(dbf);
    rx_txn_unlock(dbf);
    rx_unlock_all(dbf);
    return rc;
}

int rx_journal_recover(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    uint8_t b = 0;
    if (dbf->in_txn || dbf->readonly || pread(dbf->fd, &b, 1, TXN_STAMP_OFF) != 1 || b == 0) {
        return R_OK;
    }
    if (rx_txn_busy(dbf)) {
        return R_OK; /* the owner is alive, or someone else is recovering */
    }
    /* Header lock before transaction lock: an appender holds the first and
       tests the second, so it can never mistake a recovery for a live owner. */
    int rc = rx_hdr_lock(dbf);
    if (rc != R_OK) {
        return rc;
    }
    if (rx_txn_lock(dbf) == R_ERR_LOCK_CONFLICT) {
        rx_hdr_unlock(dbf);
        return R_OK;
    }
    /* the owner may have finished, or someone else recovered, just now */
    if (pread(dbf->fd, &b, 1, TXN_STAMP_OFF) == 1 && b != 0) {
        int fd = open(dbf->rjn_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            /* finished except for the stamp */
            rc = errno == ENOENT ? stamp(dbf, 0) : R_ERR_IO_OPEN;
        } else {
            int undone = 0;
            dbf->rjn_fd = fd;
            rc = replay(dbf, &undone);
            close(fd);
            dbf->rjn_fd = -1;
            if (rc == R_OK) {
                rc = drop_sidecar(dbf);
            }
            if (undone) {
                dbf->idx_stale = 1;
            }
        }
    }
    rx_txn_unlock(dbf);
    rx_hdr_unlock(dbf);
    return rc;
}
