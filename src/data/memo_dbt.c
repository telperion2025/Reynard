/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file memo_dbt.c
 * @brief dBase DBT memo files (spec \u00a78.3): 512-byte blocks; block 0 is the
 *        header with a little-endian next-free block number at offset 0.
 *        dBase III memos run to the first 0x1A terminator. dBase IV memos
 *        (table version 0x8B) start with FF FF 08 00 and a little-endian
 *        length that includes those 8 bytes, and the file header holds the
 *        block size. The writer always appends; old blocks are abandoned.
 *        The caller holds the header lock (rx_hdr_lock).
 */
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "data/data.h"
#include "util/util.h"

#define DBT_BLK 512

static const uint8_t dbt4_mark[4] = {0xFF, 0xFF, 0x08, 0x00};

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

int rx_memo_dbt_read(rx_dbf* dbf, uint32_t blk, r_str** out) {
    off_t off = (off_t)blk * dbf->memo_bs;
    strbuf sb;
    sb_init(&sb);
    uint8_t chunk[DBT_BLK];
    int terminated = 0;
    if (pread(dbf->memo_fd, chunk, 8, off) == 8 && memcmp(chunk, dbt4_mark, 4) == 0) {
        uint32_t left = le32(chunk + 4);
        left = left > 8 ? left - 8 : 0;
        for (off_t p = off + 8; left > 0;) {
            size_t want = left < DBT_BLK ? left : DBT_BLK;
            ssize_t got = pread(dbf->memo_fd, chunk, want, p);
            if (got <= 0) {
                sb_free(&sb);
                return R_ERR_DBF_MEMO;
            }
            sb_put(&sb, (const char*)chunk, (size_t)got);
            left -= (uint32_t)got;
            p += got;
        }
        terminated = 1;
    }
    for (off_t p = off; !terminated; p += DBT_BLK) {
        ssize_t got = pread(dbf->memo_fd, chunk, DBT_BLK, p);
        if (got <= 0) {
            break;
        }
        for (ssize_t i = 0; i < got; i++) {
            if (chunk[i] == 0x1A) {
                terminated = 1;
                break;
            }
            sb_putc(&sb, (char)chunk[i]);
        }
        if (terminated) {
            break;
        }
    }
    if (!terminated) {
        /* no terminator: strip trailing NUL/0x1A padding */
        while (sb.len > 0 && (sb.buf[sb.len - 1] == '\0' || (uint8_t)sb.buf[sb.len - 1] == 0x1A)) {
            sb.len--;
        }
        if (sb.buf) {
            sb.buf[sb.len] = '\0';
        }
    }
    r_str* s = calloc(1, sizeof(r_str));
    if (!s) {
        sb_free(&sb);
        RX_FATAL("out of memory");
    }
    int rc = R_OK;
    if (dbf->codepage > 0) {
        char* u8 = NULL;
        size_t un = 0;
        rc = cp_to_utf8(dbf->codepage, (const uint8_t*)(sb.buf ? sb.buf : ""), sb.len, &u8, &un);
        if (rc == R_OK) {
            s->utf8 = u8;
            s->n = un;
        }
    } else {
        char* u8 = malloc(sb.len + 1);
        if (!u8) {
            sb_free(&sb);
            free(s);
            RX_FATAL("out of memory");
        }
        if (sb.buf) {
            memcpy(u8, sb.buf, sb.len);
        }
        u8[sb.len] = '\0';
        s->utf8 = u8;
        s->n = sb.len;
    }
    sb_free(&sb);
    if (rc != R_OK) {
        free(s);
        return rc;
    }
    *out = s;
    return R_OK;
}

int rx_memo_dbt_write(rx_dbf* dbf, const char* data, size_t n, uint32_t old_blk,
                      uint32_t* blk_out) {
    (void)old_blk; /* DBT writer is append-per-write: old block is abandoned */
    uint8_t* cp = NULL;
    size_t cn = 0;
    int rc = R_OK;
    if (dbf->codepage > 0) {
        cp = malloc(n ? n : 1); /* UTF-8 -> single byte never expands */
        if (!cp) {
            RX_FATAL("out of memory");
        }
        rc = utf8_to_cp(dbf->codepage, data, n, cp, &cn);
    } else {
        cp = malloc(n + 1);
        if (!cp) {
            RX_FATAL("out of memory");
        }
        memcpy(cp, data, n);
        cn = n;
    }
    if (rc != R_OK) {
        free(cp);
        return rc;
    }
    struct stat st;
    off_t size = 0;
    if (fstat(dbf->memo_fd, &st) == 0) {
        size = st.st_size;
    }
    int v4 = dbf->version == 0x8B;
    if (!v4 && memchr(cp, 0x1A, cn)) {
        free(cp);
        return R_ERR_DBF_UNSUPPORTED; /* the terminator cannot be stored */
    }
    uint32_t bs = dbf->memo_bs;
    uint32_t blk = (uint32_t)((size + bs - 1) / bs);
    size_t total = v4 ? cn + 8 : cn + 1;
    size_t padded = (total + bs - 1) / bs * bs;
    uint8_t* block = calloc(1, padded);
    if (!block) {
        RX_FATAL("out of memory");
    }
    if (v4) {
        memcpy(block, dbt4_mark, 4);
        put_le32(block + 4, (uint32_t)total);
        memcpy(block + 8, cp, cn);
    } else {
        memcpy(block, cp, cn);
        block[cn] = 0x1A;
    }
    free(cp);
    rc = rx_memo_pwrite(dbf, block, padded, (int64_t)blk * bs);
    free(block);
    if (rc == R_OK) {
        uint8_t nh[4];
        put_le32(nh, blk + (uint32_t)(padded / bs));
        rc = rx_memo_pwrite(dbf, nh, 4, 0);
    }
    if (rc == R_OK) {
        *blk_out = blk;
    }
    return rc;
}
