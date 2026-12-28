/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file ntx_read.c
 * @brief Read-only import of Clipper .ntx and dBase III .ndx indexes
 *        (spec \u00a78.4). The keys become one tag named after the file; use
 *        INDEX ON to turn it into a FoxPro index.
 *
 * NTX: 1024-byte pages, little-endian. Header: u16 type, u16 version, u32
 * root page offset, u32 free page, u16 item size, u16 key size, u16
 * decimals, u16 max items, u16 half page, char[256] key expression, u8
 * unique. Page: u16 count, then count+1 u16 item offsets; item: u32 child
 * page offset, u32 record number, key.
 *
 * NDX: 512-byte pages. Header: u32 root page number, u32 page count, u32
 * reserved, u16 key length, u16 keys per page, u16 key type (0 character,
 * 1 numeric or date), u16 entry size, 3 reserved bytes, u8 unique, char[488]
 * key expression. Page: u32 count, then entries of u32 child page, u32
 * record number and key; leaves have child 0, interior pages one extra
 * child after the last key.
 *
 * No genuine files of either kind were available for testing (see
 * docs/DEVIATIONS.md); anything inconsistent gives R_ERR_CDX_VARIANT.
 */
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "data/cdx_internal.h"

#define NTX_PAGE 1024
#define NDX_PAGE 512
#define MAX_DEPTH 32

typedef struct {
    rx_dbf* dbf;
    rx_tag* t;
    int fd;
    size_t keylen;
    int numeric; /* NDX only: keys are doubles */
    size_t seen; /* pages read; bounded by the file size */
    size_t max_pages;
} walk;

static uint16_t g16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t g32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int add_key(walk* w, const uint8_t* key, uint32_t recno) {
    if (!w->numeric) {
        rx_tag_load_ent(w->dbf, w->t, key, w->keylen, recno);
        return R_OK;
    }
    /* IEEE little-endian to the sortable form */
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = key[7 - i];
    }
    int neg = b[0] & 0x80;
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(neg ? ~b[i] : b[i]);
    }
    if (!neg) {
        b[0] |= 0x80;
    }
    rx_tag_load_ent(w->dbf, w->t, b, 8, recno);
    return R_OK;
}

static int ntx_page(walk* w, uint32_t off, int depth) {
    uint8_t p[NTX_PAGE];
    if (depth > MAX_DEPTH || ++w->seen > w->max_pages || off % NTX_PAGE ||
        pread(w->fd, p, sizeof(p), (off_t)off) != (ssize_t)sizeof(p)) {
        return R_ERR_CDX_NODE;
    }
    size_t n = g16(p);
    if (2 + (n + 1) * 2 > NTX_PAGE) {
        return R_ERR_CDX_NODE;
    }
    for (size_t i = 0; i <= n; i++) {
        size_t at = g16(p + 2 + i * 2);
        if (at + 8 + (i < n ? w->keylen : 0) > NTX_PAGE) {
            return R_ERR_CDX_NODE;
        }
        uint32_t child = g32(p + at);
        int rc = child ? ntx_page(w, child, depth + 1) : R_OK;
        if (rc == R_OK && i < n) {
            rc = add_key(w, p + at + 8, g32(p + at + 4));
        }
        if (rc != R_OK) {
            return rc;
        }
    }
    return R_OK;
}

static int ndx_page(walk* w, uint32_t page, size_t entry, int depth) {
    uint8_t p[NDX_PAGE];
    if (depth > MAX_DEPTH || ++w->seen > w->max_pages ||
        pread(w->fd, p, sizeof(p), (off_t)page * NDX_PAGE) != (ssize_t)sizeof(p)) {
        return R_ERR_CDX_NODE;
    }
    size_t n = g32(p);
    if (n > NDX_PAGE / entry || 4 + n * entry > NDX_PAGE) {
        return R_ERR_CDX_NODE;
    }
    int interior = 0;
    for (size_t i = 0; i <= n; i++) {
        const uint8_t* e = p + 4 + i * entry;
        if (e + (i < n ? entry : 4) > p + NDX_PAGE) {
            break;
        }
        uint32_t child = g32(e);
        if (i < n && child) {
            interior = 1;
        }
        int rc = R_OK;
        if (child && (i < n || interior)) {
            rc = ndx_page(w, child, entry, depth + 1);
        } else if (i < n) {
            rc = add_key(w, e + 8, g32(e + 4));
        }
        if (rc != R_OK) {
            return rc;
        }
    }
    return R_OK;
}

int rx_ntx_load(rx_dbf* dbf, rx_idx* ix) {
    int fd = open(ix->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return R_ERR_IO_NOTFOUND;
    }
    off_t size = lseek(fd, 0, SEEK_END);
    uint8_t h[NTX_PAGE];
    memset(h, 0, sizeof(h));
    ssize_t got = pread(fd, h, sizeof(h), 0);
    size_t l = strlen(ix->path);
    int ndx = l > 4 && rx_strcasecmp(ix->path + l - 4, ".ndx") == 0;
    walk w = {dbf, NULL, fd, 0, 0, 0, 0};
    char expr[RX_CDX_POOL] = "";
    uint32_t root;
    int unique;
    size_t entry = 0;
    if (ndx) {
        root = g32(h);
        w.keylen = g16(h + 12);
        w.numeric = g16(h + 16) != 0;
        entry = g16(h + 18);
        unique = h[23];
        memcpy(expr, h + 24, 488);
        w.max_pages = (size_t)(size / NDX_PAGE) + 1;
    } else {
        root = g32(h + 4);
        w.keylen = g16(h + 14);
        unique = h[278];
        memcpy(expr, h + 22, 256);
        w.max_pages = (size_t)(size / NTX_PAGE) + 1;
    }
    if (got < NDX_PAGE || root == 0 || w.keylen < 1 || w.keylen > RX_CDX_MAXKEY ||
        (w.numeric && w.keylen != 8) || (ndx && entry < 8 + w.keylen) ||
        (!ndx && g16(h + 12) != w.keylen + 8)) {
        close(fd);
        return R_ERR_CDX_VARIANT;
    }
    for (size_t n = strlen(expr); n > 0 && expr[n - 1] == ' ';) {
        expr[--n] = '\0';
    }
    char stem[RX_TAG_NAME_LEN + 1];
    rx_idx_stem(ix->path, stem);
    w.t = rx_idx_tag_new(ix, stem, expr, "", unique ? RX_TAG_UNIQUE : 0);
    w.t->keylen = w.keylen;
    w.t->ktype = w.numeric ? 'N' : 'C';
    int rc = ndx ? ndx_page(&w, root, entry, 0) : ntx_page(&w, root, 0);
    close(fd);
    w.t->dirty = 0;
    return rc == R_OK ? R_OK : R_ERR_CDX_VARIANT;
}
