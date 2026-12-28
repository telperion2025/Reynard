/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file rlock.c
 * @brief fcntl byte-range advisory locking (spec \u00a78.5) and the registry of
 *        tables open in this process.
 *
 * Record locks live at 100000000 + recno; the file lock covers byte 0 and
 * the whole record range, so it excludes other users' record locks. Four
 * more bytes just below the record range coordinate the engine itself:
 *
 *   base-1  header lock: appends and memo block allocation
 *   base-2  transaction owner: held from BEGIN to COMMIT/ROLLBACK, so an
 *           open can tell a live transaction from a crashed one
 *   base-3  open mode: shared opens hold it for reading, exclusive for writing
 *   base-4  index lock: held from the first key change until the flush
 *
 * Lock order is record, index, header. Open-file-description locks are used
 * where the system has them: classic POSIX locks vanish as soon as any
 * descriptor for the same file is closed, which happens whenever a table is
 * open twice. The two kinds conflict with each other correctly.
 */
#ifdef __linux__
#define _GNU_SOURCE /* F_OFD_SETLK */
#endif
/* POSIX system headers come before project headers here: <fcntl.h> and
   <unistd.h> define R_OK; reynard/status.h owns it. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "data/data.h"
#include "util/util.h"

#define RX_LOCK_BASE 100000000L
#define RX_LOCK_HDR (RX_LOCK_BASE - 1)
#define RX_LOCK_TXN (RX_LOCK_BASE - 2)
#define RX_LOCK_MODE (RX_LOCK_BASE - 3)
#define RX_LOCK_IDX (RX_LOCK_BASE - 4)

/* short engine-internal locks wait at least this long (10 ms steps) */
#define RX_INTERNAL_TRIES 1000

static rx_dbf* g_open;    /* every handle open in this process */
static int g_command_end; /* some handle holds an index or automatic lock */

int64_t rx_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- primitives ---- */

static int lk_fcntl(int fd, int get, struct flock* fl) {
#ifdef F_OFD_SETLK
    static int no_ofd;
    if (!no_ofd) {
        fl->l_pid = 0;
        int rc = fcntl(fd, get ? F_OFD_GETLK : F_OFD_SETLK, fl);
        if (rc == 0 || errno != EINVAL) {
            return rc;
        }
        no_ofd = 1; /* kernel older than the headers */
    }
#endif
    return fcntl(fd, get ? F_GETLK : F_SETLK, fl);
}

/* lock [off, off+len); len 0 = to infinity. Retries every 10 ms. */
static int lock_range(int fd, off_t off, off_t len, int type, int retries) {
    for (;;) {
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = (short)type;
        fl.l_whence = SEEK_SET;
        fl.l_start = off;
        fl.l_len = len;
        if (lk_fcntl(fd, 0, &fl) == 0) {
            return R_OK;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EACCES && errno != EAGAIN) {
            return R_ERR_LOCK_PERM;
        }
        if (retries-- <= 0) {
            return R_ERR_LOCK_CONFLICT;
        }
        struct timespec ts = {0, 10 * 1000 * 1000}; /* 10 ms */
        nanosleep(&ts, NULL);
    }
}

static void unlock_range(int fd, off_t off, off_t len) {
    (void)lock_range(fd, off, len, F_UNLCK, 0); /* best effort */
}

int rx_lock_retries(void) {
    int n = rx_data_reprocess();
    return n < 0 ? 600 : n; /* AUTOMATIC: the default retry policy (spec \u00a77.4) */
}

static int internal_retries(void) {
    int n = rx_lock_retries();
    return n > RX_INTERNAL_TRIES ? n : RX_INTERNAL_TRIES;
}

/* ---- registry of open handles ---- */

static int same_file(const rx_dbf* a, const rx_dbf* b) {
    return a->dev == b->dev && a->ino == b->ino;
}

static void count_peers(void) {
    for (rx_dbf* a = g_open; a; a = a->next_open) {
        a->peers = 0;
        for (rx_dbf* b = g_open; b; b = b->next_open) {
            if (a != b && same_file(a, b)) {
                a->peers++;
            }
        }
    }
}

int rx_open_register(rx_dbf* dbf) {
    struct stat st;
    if (fstat(dbf->fd, &st) != 0) {
        return R_ERR_IO_OPEN;
    }
    dbf->dev = (uint64_t)st.st_dev;
    dbf->ino = (uint64_t)st.st_ino;
    int peer = 0;
    for (rx_dbf* o = g_open; o; o = o->next_open) {
        peer |= same_file(o, dbf);
    }
    int rc = lock_range(dbf->fd, RX_LOCK_MODE, 1, dbf->exclusive ? F_WRLCK : F_RDLCK, 0);
    /* a second open inside this process (COPY from an open table, the same
       table in two work areas) is coordinated through the registry instead */
    if (rc == R_ERR_LOCK_CONFLICT && !peer) {
        return R_ERR_FILE_IN_USE;
    }
    /* any other failure means the filesystem has no locks: carry on without */
    dbf->next_open = g_open;
    g_open = dbf;
    count_peers();
    return R_OK;
}

void rx_open_unregister(rx_dbf* dbf) {
    for (rx_dbf** p = &g_open; *p; p = &(*p)->next_open) {
        if (*p == dbf) {
            *p = dbf->next_open;
            dbf->next_open = NULL;
            /* another handle of this process may have been let in without its
               own open-mode lock; it has to get one now */
            unlock_range(dbf->fd, RX_LOCK_MODE, 1);
            for (rx_dbf* o = g_open; o; o = o->next_open) {
                if (same_file(o, dbf)) {
                    (void)lock_range(o->fd, RX_LOCK_MODE, 1, o->exclusive ? F_WRLCK : F_RDLCK, 0);
                }
            }
            dbf->peers = 0;
            count_peers();
            return;
        }
    }
}

int rx_dbf_multi(const rx_dbf* dbf) {
    return !dbf->exclusive || dbf->peers > 0;
}

static int tracked(const rx_dbf* dbf, uint32_t recno) {
    if (dbf->flock_held) {
        return 1;
    }
    for (size_t i = 0; i < dbf->nlocks; i++) {
        if (dbf->locks[i] == recno) {
            return 1;
        }
    }
    return 0;
}

/* another work area of this session holds the record */
static int peer_holds(const rx_dbf* dbf, uint32_t recno) {
    if (!dbf->peers) {
        return 0;
    }
    for (const rx_dbf* o = g_open; o; o = o->next_open) {
        if (o != dbf && same_file(o, dbf) && tracked(o, recno)) {
            return 1;
        }
    }
    return 0;
}

/* ---- record and file locks ---- */

static void track_lock(rx_dbf* dbf, uint32_t recno) {
    for (size_t i = 0; i < dbf->nlocks; i++) {
        if (dbf->locks[i] == recno) {
            return;
        }
    }
    if (dbf->nlocks == dbf->caplocks) {
        size_t nc = dbf->caplocks ? dbf->caplocks * 2 : 8;
        uint32_t* nl = realloc(dbf->locks, nc * sizeof(uint32_t));
        if (!nl) {
            RX_FATAL("out of memory");
        }
        dbf->locks = nl;
        dbf->caplocks = nc;
    }
    dbf->locks[dbf->nlocks++] = recno;
}

static void untrack_lock(rx_dbf* dbf, uint32_t recno) {
    for (size_t i = 0; i < dbf->nlocks; i++) {
        if (dbf->locks[i] == recno) {
            dbf->locks[i] = dbf->locks[--dbf->nlocks];
            return;
        }
    }
}

int rx_rlock(rx_dbf* dbf, uint32_t recno) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->exclusive) {
        track_lock(dbf, recno); /* exclusive open implies all locks */
        return R_OK;
    }
    if (dbf->readonly) {
        return R_ERR_LOCK_CONFLICT;
    }
    if (!dbf->flock_held) {
        int rc = lock_range(dbf->fd, (off_t)RX_LOCK_BASE + recno, 1, F_WRLCK, 0);
        if (rc == R_ERR_LOCK_CONFLICT && !peer_holds(dbf, recno)) {
            if (rx_lock_retries() > 0) {
                rx_index_flush(dbf); /* never wait while holding a later lock */
            }
            rc = lock_range(dbf->fd, (off_t)RX_LOCK_BASE + recno, 1, F_WRLCK, rx_lock_retries());
            if (rc != R_OK) {
                return rc;
            }
        } else if (rc != R_OK && rc != R_ERR_LOCK_CONFLICT) {
            return rc;
        }
    }
    track_lock(dbf, recno);
    rx_dbf_cache_inv(dbf); /* read what the previous owner wrote */
    return dbf->in_txn ? R_OK : rx_journal_recover(dbf);
}

int rx_autolock(rx_dbf* dbf, uint32_t recno) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->exclusive || tracked(dbf, recno)) {
        return R_OK;
    }
    rx_autounlock(dbf);
    int rc = rx_rlock(dbf, recno);
    if (rc == R_OK) {
        dbf->autolock = recno;
        g_command_end = 1;
    }
    return rc;
}

void rx_autounlock(rx_dbf* dbf) {
    if (dbf && dbf->autolock) {
        uint32_t r = dbf->autolock;
        dbf->autolock = 0;
        rx_unlock(dbf, r);
    }
}

int rx_flock(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (dbf->exclusive) {
        dbf->flock_held = 1;
        return R_OK;
    }
    if (dbf->readonly) {
        return R_ERR_LOCK_CONFLICT;
    }
    int rc = lock_range(dbf->fd, 0, 1, F_WRLCK, rx_lock_retries());
    if (rc != R_OK) {
        return rc;
    }
    rc = lock_range(dbf->fd, RX_LOCK_BASE, 0, F_WRLCK, rx_lock_retries());
    if (rc != R_OK) {
        unlock_range(dbf->fd, 0, 1);
        return rc;
    }
    dbf->flock_held = 1;
    rx_dbf_cache_inv(dbf);
    return dbf->in_txn ? R_OK : rx_journal_recover(dbf);
}

static int cmp_u32(const void* a, const void* b) {
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : x > y;
}

/* drop the file lock but keep the individually locked records */
static void release_flock(rx_dbf* dbf) {
    if (!dbf->flock_held) {
        return;
    }
    dbf->flock_held = 0;
    if (dbf->exclusive) {
        return;
    }
    if (dbf->nlocks > 1) {
        qsort(dbf->locks, dbf->nlocks, sizeof(uint32_t), cmp_u32);
    }
    off_t from = RX_LOCK_BASE;
    for (size_t i = 0; i < dbf->nlocks; i++) {
        off_t at = (off_t)RX_LOCK_BASE + dbf->locks[i];
        if (at > from) {
            unlock_range(dbf->fd, from, at - from);
        }
        from = at + 1;
    }
    unlock_range(dbf->fd, from, 0);
    unlock_range(dbf->fd, 0, 1);
}

int rx_funlock(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (!dbf->in_txn) { /* a transaction keeps its locks to the end */
        release_flock(dbf);
    }
    return R_OK;
}

void rx_unlock_all(rx_dbf* dbf) {
    dbf->autolock = 0;
    if (!dbf->exclusive) {
        for (size_t i = 0; i < dbf->nlocks && !dbf->flock_held; i++) {
            unlock_range(dbf->fd, (off_t)RX_LOCK_BASE + dbf->locks[i], 1);
        }
    }
    dbf->nlocks = 0;
    release_flock(dbf);
}

void rx_unlock(rx_dbf* dbf, uint32_t recno) {
    if (!dbf || (dbf->in_txn && !dbf->exclusive)) {
        return; /* locks taken in a shared transaction are held to its end */
    }
    if (recno == 0) {
        rx_unlock_all(dbf);
        return;
    }
    if (!dbf->exclusive && !dbf->flock_held) {
        unlock_range(dbf->fd, (off_t)RX_LOCK_BASE + recno, 1);
    }
    untrack_lock(dbf, recno);
}

int rx_rlock_query(const rx_dbf* dbf, uint32_t recno) {
    if (!dbf || dbf->exclusive) {
        return 0; /* we hold everything */
    }
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = (off_t)RX_LOCK_BASE + recno;
    fl.l_len = 1;
    if (lk_fcntl(dbf->fd, 1, &fl) != 0 || fl.l_type == F_UNLCK) {
        return 0;
    }
    return !peer_holds(dbf, recno); /* held by another process */
}

/* ---- engine-internal locks ---- */

static int held_elsewhere(const rx_dbf* dbf, off_t off) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = off;
    fl.l_len = 1;
    return lk_fcntl(dbf->fd, 1, &fl) == 0 && fl.l_type != F_UNLCK;
}

int rx_txn_busy(const rx_dbf* dbf) {
    return held_elsewhere(dbf, RX_LOCK_TXN);
}

int rx_idx_busy(const rx_dbf* dbf) {
    return held_elsewhere(dbf, RX_LOCK_IDX);
}

int rx_hdr_lock(rx_dbf* dbf) {
    if (dbf->hdr_held++ > 0 || dbf->exclusive) {
        return R_OK;
    }
    int rc = lock_range(dbf->fd, RX_LOCK_HDR, 1, F_WRLCK, 0);
    if (rc == R_ERR_LOCK_CONFLICT) {
        /* a transaction elsewhere may hold this and want the index lock */
        rx_index_flush(dbf);
        rc = lock_range(dbf->fd, RX_LOCK_HDR, 1, F_WRLCK, internal_retries());
    }
    if (rc != R_OK) {
        dbf->hdr_held--;
        return rc;
    }
    /* a transaction whose owner died is undone before anything is added */
    if (!dbf->in_txn && (rc = rx_journal_recover(dbf)) != R_OK) {
        rx_hdr_unlock(dbf);
    }
    return rc;
}

void rx_hdr_unlock(rx_dbf* dbf) {
    if (dbf->hdr_held > 0 && --dbf->hdr_held == 0 && !dbf->exclusive) {
        unlock_range(dbf->fd, RX_LOCK_HDR, 1);
    }
}

int rx_idx_lock(rx_dbf* dbf) {
    if (dbf->ilock_held) {
        return R_OK;
    }
    if (dbf->readonly || (dbf->exclusive && !dbf->peers)) {
        return R_OK; /* index changes stay in memory until a flush */
    }
    for (rx_dbf* o = g_open; o && dbf->peers; o = o->next_open) {
        if (o != dbf && o->ilock_held && same_file(o, dbf)) {
            int frc = rx_index_flush(o); /* hand the lock over between work areas */
            if (frc != R_OK) {
                return frc;
            }
        }
    }
    if (!dbf->exclusive) {
        int rc = lock_range(dbf->fd, RX_LOCK_IDX, 1, F_WRLCK, internal_retries());
        if (rc != R_OK) {
            return rc;
        }
    }
    dbf->ilock_held = 1;
    rx_dbf_cache_inv(dbf); /* keys are made from records: read them afresh */
    g_command_end = 1;
    return R_OK;
}

void rx_idx_unlock(rx_dbf* dbf) {
    if (dbf->ilock_held) {
        dbf->ilock_held = 0;
        if (!dbf->exclusive) {
            unlock_range(dbf->fd, RX_LOCK_IDX, 1);
        }
    }
}

int rx_txn_lock(rx_dbf* dbf) {
    if (dbf->txn_locked) {
        return R_OK;
    }
    int rc = lock_range(dbf->fd, RX_LOCK_TXN, 1, F_WRLCK, 0);
    if (rc == R_OK) {
        dbf->txn_locked = 1;
    }
    return rc;
}

void rx_txn_unlock(rx_dbf* dbf) {
    if (dbf->txn_locked) {
        dbf->txn_locked = 0;
        unlock_range(dbf->fd, RX_LOCK_TXN, 1);
    }
}

int rx_data_command_end(void) {
    if (!g_command_end) {
        return R_OK;
    }
    g_command_end = 0;
    int rc = R_OK;
    for (rx_dbf* d = g_open; d; d = d->next_open) {
        if (d->ilock_held) {
            int frc = rx_index_flush(d);
            if (frc != R_OK) {
                rc = frc;
            }
        }
        rx_autounlock(d);
    }
    return rc;
}

rx_dbf* rx_data_next_stale(void) {
    for (rx_dbf* d = g_open; d; d = d->next_open) {
        if (d->idx_stale == 1 && d->nidxs > 0) {
            return d;
        }
    }
    return NULL;
}
