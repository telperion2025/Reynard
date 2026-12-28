/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file cdx_file.c
 * @brief FoxPro index files: compound .cdx, compact .idx and (for reading)
 *        the older uncompressed .idx.
 *
 * Every index starts with a 1024-byte header (512 bytes in uncompressed
 * files) that gives the root node, key length, options and the key and FOR
 * expressions. Nodes are 512 bytes. A compound file is a compact index over
 * 10-byte tag names whose "record numbers" are the file offsets of the tag
 * headers. Leaves of compact indexes pack each key as record number,
 * count of leading bytes shared with the previous key and count of stripped
 * trailing pad bytes; the remaining key bytes fill the node from its end.
 *
 * Header bytes 400-407 are unused by FoxPro. Reynard keeps 'R','X', a flag
 * and a change counter (at 404) there. The flag is set in the existing file
 * before the table changes and is absent from the file a flush writes, so an
 * index whose writer died is recognised and rebuilt. The counter tells two
 * versions apart when inode, size and time happen to repeat.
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

#include "data/cdx_internal.h"

#define NODE 512
#define HDR 1024
#define LEAF_HDR 24
#define INT_HDR 12
#define NIL 0xFFFFFFFFu

#define OPT_UNIQUE 0x01
#define OPT_FOR 0x08
#define OPT_COMPACT 0x20
#define OPT_COMPOUND 0x40
#define OPT_DIRECTORY 0x80

#define ATTR_ROOT 1
#define ATTR_LEAF 2

#define MARK_OFF 400

#define MAX_INDEX_FILE (1ll << 31)
#define MAX_DEPTH 32

static uint16_t g16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t g32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t gbe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void s16(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void s32(uint8_t* p, uint32_t v) {
    s16(p, v);
    s16(p + 2, v >> 16);
}

static void sbe32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ============================ reading ============================ */

typedef int (*key_fn)(void* ud, const uint8_t* key, uint32_t recno);

/* walk the leaves of one tree from left to right */
static int walk_tree(const uint8_t* f, size_t len, uint32_t root, size_t keylen, int compact,
                     uint8_t pad, key_fn fn, void* ud) {
    const size_t entry = keylen + (compact ? 8 : 4);
    uint32_t at = root;
    int depth = 0;
    /* down the left edge */
    for (;;) {
        if (len < NODE || at > len - NODE || ++depth > MAX_DEPTH) {
            return R_ERR_CDX_NODE;
        }
        const uint8_t* n = f + at;
        if (g16(n) & ATTR_LEAF) {
            break;
        }
        if (g16(n + 2) == 0 || INT_HDR + entry > NODE) {
            return R_ERR_CDX_NODE;
        }
        at = gbe32(n + INT_HDR + entry - 4);
    }
    uint8_t key[256] = {0};
    size_t nodes = 0;
    while (at != NIL) {
        if (at > len - NODE || ++nodes > len / NODE) {
            return R_ERR_CDX_NODE; /* outside the file, or a loop */
        }
        const uint8_t* n = f + at;
        size_t nk = g16(n + 2);
        if (!(g16(n) & ATTR_LEAF)) {
            return R_ERR_CDX_NODE;
        }
        if (!compact) {
            if (INT_HDR + nk * entry > NODE) {
                return R_ERR_CDX_NODE;
            }
            for (size_t i = 0; i < nk; i++) {
                const uint8_t* e = n + INT_HDR + i * entry;
                int rc = fn(ud, e, gbe32(e + keylen));
                if (rc != R_OK) {
                    return rc;
                }
            }
        } else {
            uint32_t rmask = g32(n + 14);
            uint32_t dmask = n[18], tmask = n[19];
            unsigned rbits = n[20], dbits = n[21];
            size_t es = n[23];
            size_t low = LEAF_HDR + nk * es, pos = NODE;
            if (nk && (es < 1 || es > 8 || low > NODE || rbits > 32 || rbits + dbits > 56)) {
                return R_ERR_CDX_NODE;
            }
            for (size_t i = 0; i < nk; i++) {
                uint64_t v = 0;
                for (size_t b = es; b-- > 0;) {
                    v = (v << 8) | n[LEAF_HDR + i * es + b];
                }
                size_t dup = (size_t)(v >> rbits) & dmask;
                size_t trail = (size_t)(v >> (rbits + dbits)) & tmask;
                if (dup + trail > keylen || (i == 0 && dup > 0)) {
                    return R_ERR_CDX_NODE;
                }
                size_t own = keylen - dup - trail;
                if (pos < low + own) {
                    return R_ERR_CDX_NODE;
                }
                pos -= own;
                memcpy(key + dup, n + pos, own);
                memset(key + dup + own, pad, trail);
                int rc = fn(ud, key, (uint32_t)v & rmask);
                if (rc != R_OK) {
                    return rc;
                }
            }
        }
        at = g32(n + 8);
        if (at == 0) {
            at = NIL; /* some writers end the chain with 0 */
        }
    }
    return R_OK;
}

/* copy a NUL-terminated expression out of a fixed-size area */
static void get_text(char* out, size_t outsz, const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n && i + 1 < outsz && p[i]) {
        out[i] = (char)p[i];
        i++;
    }
    while (i > 0 && out[i - 1] == ' ') {
        i--;
    }
    out[i] = '\0';
}

/* key type of an expression that is just a field name; 0 = needs evaluating */
static char field_ktype(const rx_dbf* dbf, const char* expr, size_t* width) {
    size_t fi;
    if (strlen(expr) > 10 || rx_dbf_field_index(dbf, expr, &fi) != R_OK) {
        return 0;
    }
    const rx_fielddef* f = &dbf->fields[fi];
    *width = 8;
    switch (f->type) {
    case RFT_C:
        *width = f->len < RX_CDX_MAXKEY ? f->len : RX_CDX_MAXKEY;
        return 'C';
    case RFT_I:
        *width = 4;
        return 'I';
    case RFT_N:
    case RFT_F:
    case RFT_B:
    case RFT_Y:
        return 'N';
    case RFT_D:
    case RFT_T:
        return 'D';
    case RFT_L:
        *width = 1;
        return 'L';
    default:
        return 0;
    }
}

void rx_tag_infer_type(const rx_dbf* dbf, rx_tag* t) {
    size_t w = 0;
    char k = field_ktype(dbf, t->key_expr, &w);
    if (k && (t->keylen == 0 || t->keylen == w)) {
        t->ktype = k;
        t->keylen = w;
    } else if (t->keylen && t->keylen != 8 && t->keylen != 4 && t->keylen != 1) {
        t->ktype = 'C'; /* no other type has this width */
    }
}

/* read one tag header at off and append the tag */
static int read_tag_header(rx_dbf* dbf, rx_idx* ix, size_t off, const char* name) {
    if (ix->image_len < NODE || off > ix->image_len - NODE) {
        return R_ERR_CDX_NODE;
    }
    const uint8_t* h = ix->image + off;
    int compact = (h[14] & OPT_COMPACT) != 0;
    char key[RX_CDX_POOL], fore[RX_CDX_POOL];
    int flags = h[14] & OPT_UNIQUE ? RX_TAG_UNIQUE : 0;
    if (compact) {
        if (ix->image_len - off < HDR) {
            return R_ERR_CDX_NODE;
        }
        size_t klen = g16(h + 510), foff = g16(h + 508), flen = g16(h + 506);
        const uint8_t* pool = h + 512;
        get_text(key, sizeof(key), pool, klen < RX_CDX_POOL ? klen : RX_CDX_POOL);
        /* the FOR text follows the key text; some writers store its offset */
        size_t fat = foff ? foff : klen;
        fore[0] = '\0';
        if ((h[14] & OPT_FOR) && fat < RX_CDX_POOL) {
            size_t room = RX_CDX_POOL - fat;
            get_text(fore, sizeof(fore), pool + fat, flen && flen < room ? flen : room);
        }
        if (g16(h + 502) != 0) {
            flags |= RX_TAG_DESC;
        }
    } else {
        get_text(key, sizeof(key), h + 16, 220);
        get_text(fore, sizeof(fore), h + 236, h[14] & OPT_FOR ? 220 : 0);
    }
    size_t keylen = g16(h + 12);
    if (keylen < 1 || keylen > RX_CDX_MAXKEY || key[0] == '\0') {
        return R_ERR_CDX_VARIANT;
    }
    rx_tag* t = rx_idx_tag_new(ix, name, key, fore, flags);
    t->keylen = keylen;
    t->file_compact = compact;
    t->file_off = (uint32_t)off + 1; /* 0 means loaded */
    t->dirty = 0;
    rx_tag_infer_type(dbf, t);
    return R_OK;
}

typedef struct {
    char name[RX_TAG_NAME_LEN + 1];
    uint32_t off;
} dir_ent;

typedef struct {
    dir_ent* v;
    size_t n, cap;
} dir_list;

static int dir_key(void* ud, const uint8_t* key, uint32_t off) {
    dir_list* d = ud;
    if (d->n == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 16;
        dir_ent* nv = realloc(d->v, d->cap * sizeof(dir_ent));
        if (!nv) {
            RX_FATAL("out of memory");
        }
        d->v = nv;
    }
    get_text(d->v[d->n].name, sizeof(d->v[d->n].name), key, RX_TAG_NAME_LEN);
    d->v[d->n++].off = off;
    return R_OK;
}

/* ---- index files written by Reynard 1.0.0 and earlier ---- */

/* Those used a private layout under the same extensions. Only the tag
   definitions are taken over; the caller rebuilds the keys. */
static int read_legacy(rx_dbf* dbf, rx_idx* ix) {
    const uint8_t* f = ix->image;
    char key[RX_CDX_POOL], fore[RX_CDX_POOL], name[RX_TAG_NAME_LEN + 2];
    if (memcmp(f, "IDDX", 4) == 0) {
        get_text(key, sizeof(key), f + 8, 128);
        get_text(fore, sizeof(fore), f + 136, 64);
        rx_idx_stem(ix->path, name);
        rx_idx_tag_new(ix, name, key, fore, g16(f + 200));
    } else {
        uint32_t blk = 0;
        for (size_t guard = 0; guard < ix->image_len / 500; guard++) {
            size_t at = (size_t)blk * 500;
            if (at + 500 > ix->image_len || memcmp(f + at, "RCDX", 4) != 0) {
                return R_ERR_CDX_NODE;
            }
            for (size_t i = 0; i < g16(f + at + 6) && i < 2; i++) {
                const uint8_t* h = f + at + 24 + i * 236;
                get_text(name, sizeof(name), h, 11);
                get_text(key, sizeof(key), h + 12, 128);
                get_text(fore, sizeof(fore), h + 140, 64);
                rx_idx_tag_new(ix, name, key, fore, g16(h + 204));
            }
            blk = g32(f + at + 8);
            if (blk == 0) {
                break;
            }
        }
    }
    for (size_t i = 0; i < ix->ntags; i++) {
        rx_tag_infer_type(dbf, &ix->tags[i]);
    }
    ix->tags_dirty = 1;
    ix->legacy = 1;
    dbf->idx_stale = 1;
    return ix->ntags ? R_OK : R_ERR_CDX_NODE;
}

/* ---- file identity ---- */

static int64_t mtime_ns(const struct stat* st) {
#if defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000 + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
#endif
}

/* read our own fields; a file without them counts as unmarked version 0 */
static void peek(const rx_idx* ix, int* flag, uint32_t* gen) {
    uint8_t m[8] = {0};
    int fd = open(ix->path, O_RDONLY | O_CLOEXEC);
    *flag = 0;
    *gen = 0;
    if (fd >= 0) {
        if (pread(fd, m, sizeof(m), MARK_OFF) == (ssize_t)sizeof(m) && m[0] == 'R' && m[1] == 'X') {
            *flag = m[2] != 0;
            *gen =
                (uint32_t)m[4] | (uint32_t)m[5] << 8 | (uint32_t)m[6] << 16 | (uint32_t)m[7] << 24;
        }
        close(fd);
    }
}

int rx_cdx_abandoned(rx_idx* ix) {
    int flag;
    uint32_t gen;
    if (ix->marked || ix->legacy || ix->is_ntx) {
        return 0;
    }
    peek(ix, &flag, &gen);
    return flag;
}

static void set_identity(rx_idx* ix, const struct stat* st) {
    ix->f_dev = (uint64_t)st->st_dev;
    ix->f_ino = (uint64_t)st->st_ino;
    ix->f_size = (int64_t)st->st_size;
    ix->f_mtime_ns = mtime_ns(st);
}

void rx_cdx_identity(rx_idx* ix) {
    struct stat st;
    if (stat(ix->path, &st) == 0) {
        set_identity(ix, &st);
    }
}

int rx_cdx_changed(const rx_idx* ix) {
    struct stat st;
    if (stat(ix->path, &st) != 0) {
        return 0; /* nothing better to load */
    }
    if (!ix->on_disk || (uint64_t)st.st_dev != ix->f_dev || (uint64_t)st.st_ino != ix->f_ino ||
        (int64_t)st.st_size != ix->f_size || mtime_ns(&st) != ix->f_mtime_ns) {
        return 1;
    }
    int flag;
    uint32_t gen;
    peek(ix, &flag, &gen);
    return !ix->legacy && gen != ix->gen;
}

static int cmp_dir(const void* a, const void* b) {
    uint32_t x = ((const dir_ent*)a)->off, y = ((const dir_ent*)b)->off;
    return x < y ? -1 : x > y;
}

int rx_cdx_load(rx_dbf* dbf, rx_idx* ix) {
    int fd = open(ix->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? R_ERR_IO_NOTFOUND : R_ERR_IO_OPEN;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size > MAX_INDEX_FILE) {
        close(fd);
        return R_ERR_IO_READ;
    }
    size_t len = (size_t)st.st_size, got = 0;
    ix->image = malloc(len + 1);
    if (!ix->image) {
        RX_FATAL("out of memory");
    }
    while (got < len) {
        ssize_t r = pread(fd, ix->image + got, len - got, (off_t)got);
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    close(fd);
    ix->image_len = got;
    ix->on_disk = 1;
    ix->marked = 0;
    ix->legacy = 0;
    ix->gen = 0;
    set_identity(ix, &st);
    if (got != len) {
        return R_ERR_IO_READ;
    }
    if (len >= 500 && (memcmp(ix->image, "RCDX", 4) == 0 || memcmp(ix->image, "IDDX", 4) == 0)) {
        return read_legacy(dbf, ix);
    }
    if (len < NODE) {
        return R_ERR_CDX_VARIANT;
    }
    const uint8_t* h = ix->image;
    int rc;
    if (h[MARK_OFF] == 'R' && h[MARK_OFF + 1] == 'X') {
        ix->gen = g32(h + MARK_OFF + 4);
    }
    if (!(h[14] & OPT_COMPOUND)) {
        char stem[RX_TAG_NAME_LEN + 1];
        rx_idx_stem(ix->path, stem);
        ix->is_cdx = 0;
        rc = read_tag_header(dbf, ix, 0, stem);
    } else {
        if (len < HDR || !(h[14] & OPT_COMPACT) || g16(h + 12) != RX_TAG_NAME_LEN) {
            return R_ERR_CDX_VARIANT;
        }
        ix->is_cdx = 1;
        dir_list d = {NULL, 0, 0};
        rc = walk_tree(h, len, g32(h), RX_TAG_NAME_LEN, 1, ' ', dir_key, &d);
        /* the directory is alphabetical; TAG(n) counts in creation order,
           which is the order of the tags in the file */
        if (d.n > 1) {
            qsort(d.v, d.n, sizeof(dir_ent), cmp_dir);
        }
        for (size_t i = 0; i < d.n && rc == R_OK; i++) {
            rc = read_tag_header(dbf, ix, d.v[i].off, d.v[i].name);
        }
        free(d.v);
    }
    if (rc == R_OK && h[MARK_OFF] == 'R' && h[MARK_OFF + 1] == 'X' && h[MARK_OFF + 2] &&
        !rx_idx_busy(dbf) && !rx_cdx_changed(ix)) {
        rx_log(RX_LOG_WARN, "%s: the last change was interrupted; rebuilding", ix->path);
        dbf->idx_stale = 1;
    }
    return rc;
}

typedef struct {
    rx_dbf* dbf;
    rx_tag* t;
} load_ud;

static int load_key(void* ud, const uint8_t* key, uint32_t recno) {
    load_ud* u = ud;
    rx_tag_load_ent(u->dbf, u->t, key, u->t->keylen, recno);
    return R_OK;
}

int rx_cdx_load_keys(rx_dbf* dbf, rx_idx* ix, rx_tag* t) {
    if (!t->file_off) {
        return R_OK;
    }
    if (!ix->image) {
        return R_ERR_CDX_NODE;
    }
    const uint8_t* h = ix->image + (t->file_off - 1);
    load_ud u = {dbf, t};
    t->file_off = 0;
    if (!t->ktype) {
        t->ktype = 'C'; /* nobody could tell; bytes compare the same way */
    }
    int rc = walk_tree(ix->image, ix->image_len, g32(h), t->keylen, t->file_compact, rx_tag_pad(t),
                       load_key, &u);
    if (rc != R_OK) {
        rx_log(RX_LOG_WARN, "%s: tag %s is damaged; rebuilding", ix->path, t->name);
        rx_tag_clear(t);
        dbf->idx_stale = 1;
        rc = R_OK;
    }
    return rc;
}

static int write_flag(rx_idx* ix, int on) {
    int fd = open(ix->path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? R_OK : R_ERR_IO_OPEN;
    }
    const uint8_t m[3] = {'R', 'X', (uint8_t)on};
    int rc = pwrite(fd, m, sizeof(m), MARK_OFF) == (ssize_t)sizeof(m) ? R_OK : R_ERR_IO_WRITE;
    close(fd);
    if (rc == R_OK) {
        ix->marked = on;
        rx_cdx_identity(ix);
    }
    return rc;
}

int rx_cdx_mark(rx_idx* ix) {
    if (ix->marked || ix->legacy || !ix->on_disk || !ix->writable) {
        return R_OK;
    }
    return write_flag(ix, 1);
}

int rx_cdx_unmark(rx_idx* ix) {
    return ix->marked ? write_flag(ix, 0) : R_OK;
}

/* ============================ writing ============================ */

/* one key as it goes into a node: keylen bytes, padded */
typedef struct {
    const uint8_t* key;
    size_t n;
    uint32_t recno;
} wkey;

typedef struct {
    const wkey* v; /* explicit list (the directory) */
    const rx_tag* t;
} wsrc;

static wkey src_at(const wsrc* s, size_t i) {
    if (s->v) {
        return s->v[i];
    }
    const rx_ent* e = s->t->ents[i];
    return (wkey){e->key, e->klen, e->recno};
}

static void pad_key(uint8_t* out, const wkey* k, size_t keylen, uint8_t pad) {
    size_t n = k->n < keylen ? k->n : keylen;
    memcpy(out, k->key, n);
    memset(out + n, pad, keylen - n);
}

static unsigned bits_for(uint32_t v) {
    unsigned b = 0;
    while (v) {
        b++;
        v >>= 1;
    }
    return b ? b : 1;
}

static uint8_t* sb_extend(strbuf* sb, size_t n) {
    static const char zero[NODE] = {0};
    size_t at = sb->len;
    while (n > 0) {
        size_t k = n < NODE ? n : NODE;
        sb_put(sb, zero, k);
        n -= k;
    }
    return (uint8_t*)sb->buf + at;
}

/* append a tree of n keys to the file image; returns the root's offset */
static uint32_t write_tree(strbuf* f, const wsrc* src, size_t n, size_t keylen, uint8_t pad,
                           unsigned min_rbits) {
    uint32_t maxrec = 1;
    for (size_t i = 0; i < n; i++) {
        uint32_t r = src_at(src, i).recno;
        maxrec = r > maxrec ? r : maxrec;
    }
    const unsigned kbits = bits_for((uint32_t)keylen);
    unsigned rbits = bits_for(maxrec);
    rbits = rbits < min_rbits ? min_rbits : rbits;
    const size_t es = (rbits + 2 * kbits + 7) / 8;
    rbits = (unsigned)(es * 8) - 2 * kbits; /* spare bits go to the record number */
    if (rbits > 32) {
        rbits = 32;
    }
    /* last key of each node of the level being built */
    size_t* last = malloc((n + 1) * sizeof(size_t));
    uint8_t* prev = malloc(keylen);
    uint8_t* cur = malloc(keylen);
    if (!last || !prev || !cur) {
        RX_FATAL("out of memory");
    }
    uint32_t level = (uint32_t)f->len;
    size_t nodes = 0, i = 0;
    do {
        uint8_t* nd = sb_extend(f, NODE);
        size_t cnt = 0, pos = NODE;
        while (i < n) {
            wkey k = src_at(src, i);
            pad_key(cur, &k, keylen, pad);
            size_t trail = 0, dup = 0;
            while (trail < keylen && cur[keylen - 1 - trail] == pad) {
                trail++;
            }
            if (cnt) {
                while (dup < keylen - trail && cur[dup] == prev[dup]) {
                    dup++;
                }
            }
            size_t own = keylen - trail - dup;
            if (LEAF_HDR + (cnt + 1) * es + own > pos) {
                break; /* node full */
            }
            pos -= own;
            memcpy(nd + pos, cur + dup, own);
            uint64_t v =
                (uint64_t)k.recno | ((uint64_t)dup << rbits) | ((uint64_t)trail << (rbits + kbits));
            for (size_t b = 0; b < es; b++) {
                nd[LEAF_HDR + cnt * es + b] = (uint8_t)(v >> (8 * b));
            }
            uint8_t* sw = prev;
            prev = cur;
            cur = sw;
            cnt++;
            i++;
        }
        s16(nd, ATTR_LEAF);
        s16(nd + 2, (uint32_t)cnt);
        s32(nd + 4, nodes ? (uint32_t)(f->len - 2 * NODE) : NIL);
        s32(nd + 8, i < n ? (uint32_t)f->len : NIL);
        s16(nd + 12, (uint32_t)(pos - LEAF_HDR - cnt * es));
        s32(nd + 14, rbits >= 32 ? NIL : (1u << rbits) - 1);
        nd[18] = nd[19] = (uint8_t)((1u << kbits) - 1);
        nd[20] = (uint8_t)rbits;
        nd[21] = nd[22] = (uint8_t)kbits;
        nd[23] = (uint8_t)es;
        last[nodes++] = i ? i - 1 : 0;
    } while (i < n);
    /* interior levels: last key, its record and the offset of each child */
    const size_t entry = keylen + 8, fan = (NODE - INT_HDR) / entry;
    while (nodes > 1) {
        uint32_t above = (uint32_t)f->len;
        size_t up = (nodes + fan - 1) / fan;
        for (size_t u = 0; u < up; u++) {
            uint8_t* nd = sb_extend(f, NODE);
            size_t c0 = u * fan, c1 = c0 + fan < nodes ? c0 + fan : nodes;
            s16(nd + 2, (uint32_t)(c1 - c0));
            s32(nd + 4, u ? above + (uint32_t)((u - 1) * NODE) : NIL);
            s32(nd + 8, u + 1 < up ? above + (uint32_t)((u + 1) * NODE) : NIL);
            for (size_t c = c0; c < c1; c++) {
                uint8_t* e = nd + INT_HDR + (c - c0) * entry;
                wkey k = src_at(src, last[c]);
                pad_key(e, &k, keylen, pad);
                sbe32(e + keylen, k.recno);
                sbe32(e + keylen + 4, level + (uint32_t)(c * NODE));
            }
            last[u] = last[c1 - 1];
        }
        nodes = up;
        level = above;
    }
    uint8_t* root = (uint8_t*)f->buf + level;
    s16(root, g16(root) | ATTR_ROOT);
    free(last);
    free(prev);
    free(cur);
    return level;
}

static void write_header(uint8_t* h, uint32_t root, size_t keylen, unsigned opts, int desc,
                         const char* key, const char* fore) {
    size_t kn = strlen(key) + 1, fn = strlen(fore) + 1;
    s32(h, root);
    s16(h + 12, (uint32_t)keylen);
    h[14] = (uint8_t)opts;
    h[15] = 1;
    s16(h + 502, desc ? 1 : 0);
    s16(h + 504, (uint32_t)kn);
    s16(h + 506, (uint32_t)fn);
    s16(h + 510, (uint32_t)kn);
    memcpy(h + 512, key, kn);
    memcpy(h + 512 + kn, fore, fn);
}

static uint32_t write_tag(strbuf* f, rx_tag* t, unsigned opts) {
    uint32_t at = (uint32_t)f->len;
    sb_extend(f, HDR);
    rx_tag_sort(t);
    wsrc src = {NULL, t};
    size_t keylen = t->keylen ? t->keylen : 1;
    uint32_t root = write_tree(f, &src, t->n, keylen, rx_tag_pad(t), 0);
    opts |=
        OPT_COMPACT | (t->flags & RX_TAG_UNIQUE ? OPT_UNIQUE : 0) | (t->for_expr[0] ? OPT_FOR : 0);
    write_header((uint8_t*)f->buf + at, root, keylen, opts, (t->flags & RX_TAG_DESC) != 0,
                 t->key_expr, t->for_expr);
    return at;
}

static int cmp_wkey(const void* a, const void* b) {
    return memcmp(((const wkey*)a)->key, ((const wkey*)b)->key, RX_TAG_NAME_LEN);
}

static void write_compound(strbuf* f, rx_idx* ix) {
    sb_extend(f, HDR);
    wkey* dir = calloc(ix->ntags + 1, sizeof(wkey));
    uint8_t* names = malloc((ix->ntags + 1) * RX_TAG_NAME_LEN);
    if (!dir || !names) {
        RX_FATAL("out of memory");
    }
    /* one node holds at least 32 names; keep the directory up front then */
    int inplace = ix->ntags <= 32;
    if (inplace) {
        sb_extend(f, NODE);
    }
    for (size_t i = 0; i < ix->ntags; i++) {
        uint8_t* nm = names + i * RX_TAG_NAME_LEN;
        size_t l = strlen(ix->tags[i].name);
        memset(nm, ' ', RX_TAG_NAME_LEN);
        memcpy(nm, ix->tags[i].name, l < RX_TAG_NAME_LEN ? l : RX_TAG_NAME_LEN);
        dir[i] = (wkey){nm, RX_TAG_NAME_LEN, write_tag(f, &ix->tags[i], OPT_COMPOUND)};
    }
    qsort(dir, ix->ntags, sizeof(wkey), cmp_wkey);
    wsrc src = {dir, NULL};
    uint32_t root;
    if (inplace) {
        strbuf d;
        sb_init(&d);
        write_tree(&d, &src, ix->ntags, RX_TAG_NAME_LEN, ' ', 16);
        memcpy(f->buf + HDR, d.buf, NODE);
        sb_free(&d);
        root = HDR;
    } else {
        root = write_tree(f, &src, ix->ntags, RX_TAG_NAME_LEN, ' ', 16);
    }
    write_header((uint8_t*)f->buf, root, RX_TAG_NAME_LEN,
                 OPT_COMPACT | OPT_COMPOUND | OPT_DIRECTORY, 0, "", "");
    free(dir);
    free(names);
}

int rx_cdx_save(rx_idx* ix) {
    strbuf f;
    int flag;
    uint32_t gen;
    sb_init(&f);
    peek(ix, &flag, &gen);
    gen++;
    if (ix->is_cdx) {
        write_compound(&f, ix);
    } else if (ix->ntags == 1) {
        write_tag(&f, &ix->tags[0], 0);
    } else {
        sb_free(&f);
        return R_ERR_CDX_TAG;
    }
    uint8_t m[8] = {'R', 'X', 0, 0};
    for (int i = 0; i < 4; i++) {
        m[4 + i] = (uint8_t)(gen >> (8 * i));
    }
    memcpy(f.buf + MARK_OFF, m, sizeof(m));
    /* write beside the target, then replace it: readers and a crash see
       either the old file or the new one */
    char* real = realpath(ix->path, NULL); /* follow a symlinked index */
    char tmp[4096 + 16];
    snprintf(tmp, sizeof(tmp), "%s.%ld", real ? real : ix->path, (long)getpid());
    mode_t mode = 0666;
    struct stat st;
    int have_mode = stat(ix->path, &st) == 0;
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    int rc = fd < 0 ? R_ERR_IO_OPEN : R_OK;
    if (rc == R_OK && have_mode && fchmod(fd, st.st_mode & 07777) != 0) {
        rx_log(RX_LOG_WARN, "%s: cannot copy the file permissions", tmp);
    }
    for (size_t at = 0; rc == R_OK && at < f.len;) {
        ssize_t w = pwrite(fd, f.buf + at, f.len - at, (off_t)at);
        if (w <= 0) {
            rc = R_ERR_IO_WRITE;
        } else {
            at += (size_t)w;
        }
    }
    sb_free(&f);
    if (fd >= 0) {
        close(fd);
    }
    if (rc == R_OK && rename(tmp, real ? real : ix->path) != 0) {
        rc = R_ERR_IO_WRITE;
    }
    if (rc != R_OK) {
        rx_unlink(tmp);
    } else {
        ix->on_disk = 1;
        ix->marked = 0;
        ix->legacy = 0;
        ix->gen = gen;
        rx_cdx_identity(ix);
    }
    free(real);
    return rc;
}
