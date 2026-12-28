/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file cdx.c
 * @brief Index engine (spec \u00a78.4): tags, key encoding, ordered access and
 *        seeking. cdx_file.c reads and writes the FoxPro file formats.
 *
 * Keys use FoxPro's encoding, so memcmp gives the right order: character
 * keys are the bytes in the table's code page, numbers, dates and datetimes
 * are big-endian IEEE doubles with the sign bit flipped (all bits for
 * negatives), integer fields are big-endian with the sign bit flipped.
 *
 * Coherence: while a table is open for exclusive use, changes gather in
 * memory and reach the file on a flush. On a shared table a change first
 * takes the index lock and reloads the file if another process replaced it;
 * the flush at the end of the command writes the file and drops the lock.
 */
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "data/cdx_internal.h"

/* ============================ key encoding ============================ */

static void put_be(uint8_t* out, uint64_t v, int n) {
    for (int i = 0; i < n; i++) {
        out[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
    }
}

static void encode_double(double d, uint8_t out[8]) {
    uint64_t u;
    if (d == 0) {
        d = 0; /* -0.0 and 0.0 are the same key */
    }
    memcpy(&u, &d, 8);
    u = u >> 63 ? ~u : u | 0x8000000000000000ull;
    put_be(out, u, 8);
}

static int numeric_value(const rval* v, double* d) {
    switch (v->t) {
    case RX_T_N:
        *d = v->u.n.d;
        return 1;
    case RX_T_B:
        *d = v->u.b;
        return 1;
    case RX_T_I:
        *d = v->u.i;
        return 1;
    case RX_T_Y:
        *d = (double)v->u.y / 10000.0;
        return 1;
    default:
        return 0;
    }
}

/* Julian day number, plus the fraction of the day for datetimes; the empty
   date is 0 and sorts first */
static double day_value(const rval* v) {
    const r_date* d = v->t == RX_T_D ? &v->u.d : &v->u.tm.d;
    if (d->y == 0) {
        return 0;
    }
    double j = (double)rx_julian(d->y, d->m, d->d) + 2440588.0;
    return v->t == RX_T_T ? j + v->u.tm.ms / 86400000.0 : j;
}

static char value_ktype(const rval* v) {
    switch (v->t) {
    case RX_T_C:
    case RX_T_M:
    case RX_T_G:
        return 'C';
    case RX_T_N:
    case RX_T_B:
    case RX_T_I:
    case RX_T_Y:
        return 'N';
    case RX_T_D:
    case RX_T_T:
        return 'D';
    case RX_T_L:
        return 'L';
    default:
        return 0;
    }
}

/* the bytes of a character-like value, in place */
static const char* text_of(const rval* v, size_t* n) {
    const char* s = NULL;
    *n = 0;
    if (v->t == RX_T_C) {
        s = v->u.c.utf8;
        *n = v->u.c.n;
    } else if (v->t == RX_T_M && v->u.memo.loaded) {
        s = v->u.memo.loaded->utf8;
        *n = v->u.memo.loaded->n;
    } else if (v->t == RX_T_G) {
        s = (const char*)v->u.g.bytes;
        *n = v->u.g.n;
    }
    if (!s) {
        *n = 0;
        return "";
    }
    return s;
}

/* encode v as a key of type ktype into kb; character keys keep their
   trailing blanks. Undefined values become blank keys. */
static int encode_key(const rx_dbf* dbf, char ktype, const rval* v, strbuf* kb) {
    uint8_t b[8];
    char vt = value_ktype(v);
    if (vt && vt != ktype && !(ktype == 'I' && vt == 'N')) {
        return R_ERR_TYPE;
    }
    switch (ktype) {
    case 'C': {
        size_t n;
        const char* s = text_of(v, &n);
        if (dbf && dbf->codepage > 0 && v->t != RX_T_G) {
            uint8_t* cp = malloc(n + 1);
            if (!cp) {
                RX_FATAL("out of memory");
            }
            size_t cn = 0;
            int rc = utf8_to_cp(dbf->codepage, s, n, cp, &cn);
            if (rc == R_OK) {
                sb_put(kb, (const char*)cp, cn);
            }
            free(cp);
            return rc;
        }
        sb_put(kb, s, n);
        return R_OK;
    }
    case 'N': {
        double d = 0;
        numeric_value(v, &d);
        encode_double(d, b);
        sb_put(kb, (const char*)b, 8);
        return R_OK;
    }
    case 'D':
        encode_double(vt ? day_value(v) : 0, b);
        sb_put(kb, (const char*)b, 8);
        return R_OK;
    case 'I': {
        double d = 0;
        numeric_value(v, &d);
        if (!(d >= -2147483648.0 && d <= 2147483647.0) || d != (double)(int32_t)d) {
            return R_ERR_RANGE; /* no integer field holds this */
        }
        put_be(b, (uint32_t)(int32_t)d ^ 0x80000000u, 4);
        sb_put(kb, (const char*)b, 4);
        return R_OK;
    }
    case 'L':
        sb_putc(kb, v->t == RX_T_L && v->u.l == L_T ? 'T' : 'F');
        return R_OK;
    default:
        return R_ERR_TYPE;
    }
}

int rx_key_encode(const rval* v, strbuf* out) {
    char t = value_ktype(v);
    sb_putc(out, t ? t : 'U');
    if (!t) {
        return R_OK;
    }
    int rc = encode_key(NULL, t, v, out);
    while (t == 'C' && out->len > 1 && out->buf[out->len - 1] == ' ') {
        out->buf[--out->len] = '\0';
    }
    return rc;
}

/* compare with the shorter key extended by pad bytes */
static int key_cmp(const uint8_t* a, size_t an, const uint8_t* b, size_t bn, uint8_t pad) {
    size_t m = an < bn ? an : bn;
    int c = memcmp(a, b, m);
    for (size_t i = m; c == 0 && i < an; i++) {
        c = (int)a[i] - (int)pad;
    }
    for (size_t i = m; c == 0 && i < bn; i++) {
        c = (int)pad - (int)b[i];
    }
    return c;
}

uint8_t rx_tag_pad(const rx_tag* t) {
    return t->ktype == 'C' || t->ktype == 0 ? ' ' : 0;
}

/* ============================ entries ============================ */

static rx_ent* ent_new(const uint8_t* key, size_t klen, uint32_t recno) {
    rx_ent* e = malloc(sizeof(rx_ent) + klen);
    if (!e) {
        RX_FATAL("out of memory");
    }
    e->recno = recno;
    e->klen = (uint16_t)klen;
    memcpy(e->key, key, klen);
    return e;
}

static int ent_cmp(const rx_ent* a, const rx_ent* b, uint8_t pad) {
    int c = key_cmp(a->key, a->klen, b->key, b->klen, pad);
    return c ? c : a->recno < b->recno ? -1 : a->recno > b->recno;
}

static uint8_t g_sort_pad; /* qsort context (the engine is single-threaded) */

static int ent_qsort_cmp(const void* a, const void* b) {
    return ent_cmp(*(rx_ent* const*)a, *(rx_ent* const*)b, g_sort_pad);
}

static void byrec_reserve(rx_tag* t, uint32_t recno) {
    if (recno < t->nbyrec) {
        return;
    }
    size_t nn = (size_t)recno + recno / 2 + 64;
    rx_ent** nb = realloc(t->byrec, nn * sizeof(rx_ent*));
    if (!nb) {
        RX_FATAL("out of memory");
    }
    memset(nb + t->nbyrec, 0, (nn - t->nbyrec) * sizeof(rx_ent*));
    t->byrec = nb;
    t->nbyrec = nn;
}

static void ents_reserve(rx_tag* t, size_t want) {
    if (want <= t->cap) {
        return;
    }
    size_t nc = want + want / 2 + 64;
    rx_ent** ne = realloc(t->ents, nc * sizeof(rx_ent*));
    if (!ne) {
        RX_FATAL("out of memory");
    }
    t->ents = ne;
    t->cap = nc;
}

void rx_tag_clear(rx_tag* t) {
    for (size_t i = 0; i < t->nbyrec; i++) {
        free(t->byrec[i]);
    }
    free(t->byrec);
    free(t->ents);
    t->byrec = t->ents = NULL;
    t->nbyrec = t->n = t->cap = 0;
    t->sorted = 0;
    t->building = 1;
    t->file_off = 0;
    t->dirty = 1;
}

void rx_tag_sort(rx_tag* t) {
    if (t->sorted) {
        return;
    }
    const uint8_t pad = rx_tag_pad(t);
    size_t n = 0;
    for (size_t r = 0; r < t->nbyrec; r++) {
        n += t->byrec[r] != NULL;
    }
    ents_reserve(t, n);
    t->n = 0;
    int in_order = 1;
    for (size_t r = 0; r < t->nbyrec; r++) {
        if (t->byrec[r]) {
            if (in_order && t->n && ent_cmp(t->ents[t->n - 1], t->byrec[r], pad) > 0) {
                in_order = 0;
            }
            t->ents[t->n++] = t->byrec[r];
        }
    }
    if (!in_order) {
        g_sort_pad = pad;
        qsort(t->ents, t->n, sizeof(rx_ent*), ent_qsort_cmp);
    }
    if (t->flags & RX_TAG_UNIQUE) {
        size_t w = 0;
        for (size_t i = 0; i < t->n; i++) {
            rx_ent* e = t->ents[i];
            if (w &&
                key_cmp(t->ents[w - 1]->key, t->ents[w - 1]->klen, e->key, e->klen, pad) == 0) {
                t->byrec[e->recno] = NULL; /* the lowest record number wins */
                free(e);
                continue;
            }
            t->ents[w++] = e;
        }
        t->n = w;
    }
    t->sorted = 1;
    t->building = 0;
}

/* first position whose entry is >= (key, recno) */
static size_t lower_bound(const rx_tag* t, const rx_ent* probe) {
    const uint8_t pad = rx_tag_pad(t);
    size_t lo = 0, hi = t->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ent_cmp(t->ents[mid], probe, pad) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static void ent_remove(rx_tag* t, uint32_t recno) {
    rx_ent* e = t->byrec[recno];
    if (t->sorted) {
        size_t p = lower_bound(t, e);
        memmove(&t->ents[p], &t->ents[p + 1], (t->n - p - 1) * sizeof(rx_ent*));
        t->n--;
    }
    t->byrec[recno] = NULL;
    free(e);
}

static void ent_insert(rx_tag* t, const uint8_t* key, size_t klen, uint32_t recno) {
    rx_ent* e = ent_new(key, klen, recno);
    byrec_reserve(t, recno);
    if (t->sorted) {
        size_t p = lower_bound(t, e);
        if (t->flags & RX_TAG_UNIQUE) {
            const uint8_t pad = rx_tag_pad(t);
            if ((p > 0 &&
                 key_cmp(t->ents[p - 1]->key, t->ents[p - 1]->klen, key, klen, pad) == 0) ||
                (p < t->n && key_cmp(t->ents[p]->key, t->ents[p]->klen, key, klen, pad) == 0)) {
                free(e);
                return;
            }
        }
        ents_reserve(t, t->n + 1);
        memmove(&t->ents[p + 1], &t->ents[p], (t->n - p) * sizeof(rx_ent*));
        t->ents[p] = e;
        t->n++;
    }
    t->byrec[recno] = e;
}

void rx_tag_load_ent(rx_dbf* dbf, rx_tag* t, const uint8_t* key, size_t klen, uint32_t recno) {
    if (recno < 1 || recno > dbf->nrec) {
        if (dbf->exclusive) {
            dbf->idx_stale = 1; /* the index belongs to a different table state */
        }
        return;
    }
    if (rx_tag_pad(t) == ' ') {
        while (klen && key[klen - 1] == ' ') {
            klen--;
        }
    }
    byrec_reserve(t, recno);
    if (t->byrec[recno]) {
        dbf->idx_stale = 1; /* one record, one key */
        return;
    }
    t->byrec[recno] = ent_new(key, klen, recno);
}

/* ============================ files and tags ============================ */

void rx_idx_stem(const char* path, char out[RX_TAG_NAME_LEN + 1]) {
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t n = 0;
    while (base[n] && base[n] != '.' && n < RX_TAG_NAME_LEN) {
        out[n] = (char)toupper((unsigned char)base[n]);
        n++;
    }
    out[n] = '\0';
}

rx_tag* rx_idx_tag_new(rx_idx* ix, const char* name, const char* key, const char* for_expr,
                       int flags) {
    if (ix->ntags == ix->captags) {
        size_t nc = ix->captags ? ix->captags * 2 : 8;
        rx_tag* nt = realloc(ix->tags, nc * sizeof(rx_tag));
        if (!nt) {
            RX_FATAL("out of memory");
        }
        ix->tags = nt;
        ix->captags = nc;
    }
    rx_tag* t = &ix->tags[ix->ntags++];
    memset(t, 0, sizeof(*t));
    snprintf(t->name, sizeof(t->name), "%.*s", RX_TAG_NAME_LEN, name);
    for (char* c = t->name; *c; c++) {
        *c = (char)toupper((unsigned char)*c);
    }
    snprintf(t->key_expr, sizeof(t->key_expr), "%s", key);
    snprintf(t->for_expr, sizeof(t->for_expr), "%s", for_expr);
    t->flags = flags & (RX_TAG_DESC | RX_TAG_UNIQUE);
    t->building = 1;
    t->dirty = 1;
    return t;
}

static void drop_tags(rx_idx* ix) {
    for (size_t i = 0; i < ix->ntags; i++) {
        rx_tag_clear(&ix->tags[i]);
    }
    free(ix->tags);
    free(ix->image);
    ix->tags = NULL;
    ix->image = NULL;
    ix->ntags = ix->captags = ix->image_len = 0;
}

static void idx_free(rx_idx* ix) {
    drop_tags(ix);
    free(ix);
}

static rx_idx* idx_get(const rx_dbf* dbf, int fi) {
    return dbf && fi >= 0 && (size_t)fi < dbf->nidxs ? dbf->idxs[fi] : NULL;
}

static rx_tag* tag_get(const rx_dbf* dbf, int fi, int ti) {
    rx_idx* ix = idx_get(dbf, fi);
    return ix && ti >= 0 && (size_t)ti < ix->ntags ? &ix->tags[ti] : NULL;
}

static int idx_dirty(const rx_idx* ix) {
    int d = ix->tags_dirty;
    for (size_t i = 0; i < ix->ntags; i++) {
        d |= ix->tags[i].dirty;
    }
    return d;
}

/* pick up the version another process wrote; keeps the controlling order */
static int idx_refresh(rx_dbf* dbf, int fi) {
    rx_idx* ix = dbf->idxs[fi];
    if (ix->is_ntx || !rx_dbf_multi(dbf) || idx_dirty(ix) || !rx_cdx_changed(ix)) {
        return R_OK;
    }
    char order[RX_TAG_NAME_LEN + 2] = "";
    if (dbf->order_file == fi) {
        snprintf(order, sizeof(order), "%s", ix->tags[dbf->order_tag].name);
    }
    char* types = calloc(ix->ntags + 1, 1);
    rx_tag* old = ix->tags;
    size_t nold = ix->ntags;
    if (!types) {
        RX_FATAL("out of memory");
    }
    ix->tags = NULL;
    ix->ntags = ix->captags = 0;
    free(ix->image);
    ix->image = NULL;
    rx_dbf_refresh(dbf);
    int rc = rx_cdx_load(dbf, ix);
    for (size_t i = 0; i < nold; i++) {
        /* key types found by evaluation stay valid for the same expression */
        for (size_t j = 0; j < ix->ntags; j++) {
            if (!ix->tags[j].ktype && strcmp(ix->tags[j].key_expr, old[i].key_expr) == 0) {
                ix->tags[j].ktype = old[i].ktype;
            }
        }
        rx_tag_clear(&old[i]);
    }
    free(old);
    free(types);
    if (order[0]) {
        dbf->order_file = dbf->order_tag = -1;
        for (size_t j = 0; j < ix->ntags; j++) {
            if (strcmp(ix->tags[j].name, order) == 0) {
                dbf->order_file = fi;
                dbf->order_tag = (int)j;
            }
        }
    }
    return rc;
}

/* a tag ready for reading: current, decoded and sorted */
static rx_tag* tag_ready(const rx_dbf* cdbf, int fi, int ti) {
    rx_dbf* dbf = (rx_dbf*)cdbf; /* loading is logically const */
    if (!tag_get(dbf, fi, ti) || idx_refresh(dbf, fi) != R_OK) {
        return NULL;
    }
    rx_tag* t = tag_get(dbf, fi, ti);
    if (t) {
        if (rx_cdx_load_keys(dbf, dbf->idxs[fi], t) != R_OK) {
            return NULL;
        }
        rx_tag_sort(t);
    }
    return t;
}

/* before changing any key: take the index lock, then look at the files */
int rx_index_begin_change(rx_dbf* dbf) {
    if (dbf->ilock_held) {
        return R_OK;
    }
    int rc = rx_idx_lock(dbf);
    if (rc != R_OK || !dbf->ilock_held) {
        return rc;
    }
    for (size_t f = 0; f < dbf->nidxs && rc == R_OK; f++) {
        rc = idx_refresh(dbf, (int)f);
        if (rc == R_OK && !dbf->idx_stale && rx_cdx_abandoned(dbf->idxs[f])) {
            rx_log(RX_LOG_WARN, "%s: the last change was interrupted; rebuilding",
                   dbf->idxs[f]->path);
            dbf->idx_stale = 1;
        }
    }
    return rc;
}

/* Called before a record is written: from here until the flush the files say
   that they are behind the table, in case this program never gets to it. */
int rx_index_before_write(rx_dbf* dbf) {
    if (dbf->nidxs == 0 || dbf->readonly) {
        return R_OK;
    }
    int rc = rx_index_begin_change(dbf);
    return rc == R_OK ? rx_index_mark_all(dbf) : rc;
}

int rx_index_file_count(const rx_dbf* dbf) {
    return dbf ? (int)dbf->nidxs : 0;
}

int rx_index_file_path(const rx_dbf* dbf, int fi, const char** out) {
    rx_idx* ix = idx_get(dbf, fi);
    if (!ix) {
        return R_ERR_CDX_TAG;
    }
    *out = ix->path;
    return R_OK;
}

int rx_index_file_is_cdx(const rx_dbf* dbf, int fi) {
    rx_idx* ix = idx_get(dbf, fi);
    return ix ? ix->is_cdx : 0;
}

int rx_tag_count(const rx_dbf* dbf, int fi) {
    rx_idx* ix = idx_get(dbf, fi);
    return ix ? (int)ix->ntags : 0;
}

int rx_tag_info(const rx_dbf* dbf, int fi, int ti, const char** name, const char** key,
                int* flags) {
    rx_tag* t = tag_get(dbf, fi, ti);
    if (!t) {
        return R_ERR_CDX_TAG;
    }
    if (name) {
        *name = t->name;
    }
    if (key) {
        *key = t->key_expr;
    }
    if (flags) {
        *flags = t->flags;
    }
    return R_OK;
}

int rx_tag_for_expr(const rx_dbf* dbf, int fi, int ti, const char** for_expr) {
    rx_tag* t = tag_get(dbf, fi, ti);
    if (!t) {
        return R_ERR_CDX_TAG;
    }
    *for_expr = t->for_expr;
    return R_OK;
}

int rx_tag_key_type(const rx_dbf* dbf, int fi, int ti) {
    rx_tag* t = tag_get(dbf, fi, ti);
    return t ? t->ktype : 0;
}

void rx_tag_set_key_type(rx_dbf* dbf, int fi, int ti, const rval* sample) {
    rx_tag* t = tag_get(dbf, fi, ti);
    char k = sample ? value_ktype(sample) : 0;
    if (!t || t->ktype || !k) {
        return;
    }
    if (k == 'N' && t->keylen == 4) {
        k = 'I'; /* an expression Visual FoxPro evaluated as integer */
    }
    size_t want = k == 'I' ? 4 : k == 'L' ? 1 : 8;
    if (k != 'C' && t->keylen && t->keylen != want) {
        return; /* the file disagrees with the expression */
    }
    t->ktype = k;
    if (k != 'C') {
        t->keylen = want;
    }
}

int rx_index_stale(const rx_dbf* dbf) {
    return dbf ? dbf->idx_stale : 0;
}

void rx_index_set_stale(rx_dbf* dbf, int stale) {
    if (dbf) {
        dbf->idx_stale = stale;
    }
}

int rx_index_order_set(rx_dbf* dbf, int fi, int ti) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (fi == -1 && ti == -1) {
        dbf->order_file = -1;
        dbf->order_tag = -1;
        return R_OK;
    }
    if (!tag_get(dbf, fi, ti)) {
        return R_ERR_CDX_TAG;
    }
    dbf->order_file = fi;
    dbf->order_tag = ti;
    return R_OK;
}

int rx_index_order_get(const rx_dbf* dbf, int* fi, int* ti) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    if (fi) {
        *fi = dbf->order_file;
    }
    if (ti) {
        *ti = dbf->order_tag;
    }
    return R_OK;
}

/* insert ix at position at (structural indexes go first) */
static void idx_add(rx_dbf* dbf, rx_idx* ix, size_t at) {
    if (dbf->nidxs == dbf->capidxs) {
        size_t nc = dbf->capidxs ? dbf->capidxs * 2 : 4;
        rx_idx** ni = realloc(dbf->idxs, nc * sizeof(rx_idx*));
        if (!ni) {
            RX_FATAL("out of memory");
        }
        dbf->idxs = ni;
        dbf->capidxs = nc;
    }
    memmove(&dbf->idxs[at + 1], &dbf->idxs[at], (dbf->nidxs - at) * sizeof(rx_idx*));
    dbf->idxs[at] = ix;
    dbf->nidxs++;
    if (dbf->order_file >= (int)at) {
        dbf->order_file++;
    }
}

/* path of the structural CDX: the table's name with .cdx, whichever case
   the file on disk uses. Returns 1 when it exists. */
static int structural_path(const rx_dbf* dbf, char* out, size_t outsz) {
    static const char* const exts[] = {".cdx", ".CDX", ".Cdx"};
    size_t l = strlen(dbf->path);
    if (l >= 4 && rx_strcasecmp(dbf->path + l - 4, ".dbf") == 0) {
        l -= 4;
    }
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        snprintf(out, outsz, "%.*s%s", (int)l, dbf->path, exts[i]);
        if (access(out, F_OK) == 0) {
            return 1;
        }
    }
    snprintf(out, outsz, "%.*s.cdx", (int)l, dbf->path);
    return 0;
}

static int has_ext(const char* path, const char* ext) {
    size_t l = strlen(path), e = strlen(ext);
    return l >= e && rx_strcasecmp(path + l - e, ext) == 0;
}

static int attach_at(rx_dbf* dbf, const char* path, int structural, rx_idx** out) {
    rx_idx* ix = calloc(1, sizeof(rx_idx));
    if (!ix) {
        RX_FATAL("out of memory");
    }
    snprintf(ix->path, sizeof(ix->path), "%s", path);
    ix->is_ntx = has_ext(path, ".ntx") || has_ext(path, ".ndx");
    ix->is_cdx = !ix->is_ntx && !has_ext(path, ".idx");
    ix->writable = !ix->is_ntx && !dbf->readonly;
    ix->structural = structural;
    int rc = ix->is_ntx ? rx_ntx_load(dbf, ix) : rx_cdx_load(dbf, ix);
    if (rc == R_ERR_IO_NOTFOUND && !ix->is_ntx) {
        rc = R_OK; /* about to be created */
    }
    if (rc != R_OK) {
        idx_free(ix);
        return rc;
    }
    idx_add(dbf, ix, structural ? 0 : dbf->nidxs);
    if (out) {
        *out = ix;
    }
    return R_OK;
}

int rx_index_attach(rx_dbf* dbf, const char* path, rx_idx** out) {
    if (!dbf || !path) {
        return R_ERR_RANGE;
    }
    for (size_t i = 0; i < dbf->nidxs; i++) {
        if (strcmp(dbf->idxs[i]->path, path) == 0) {
            if (out) {
                *out = dbf->idxs[i];
            }
            return R_OK;
        }
    }
    return attach_at(dbf, path, 0, out);
}

int rx_index_attach_structural(rx_dbf* dbf) {
    char path[264];
    if (!structural_path(dbf, path, sizeof(path))) {
        return R_OK; /* no structural index: fine */
    }
    int rc = attach_at(dbf, path, 1, NULL);
    /* FoxPro rule: the first tag of the structural CDX is the controlling
       order when the table is opened */
    if (rc == R_OK && dbf->order_file == -1 && dbf->idxs[0]->ntags > 0) {
        dbf->order_file = 0;
        dbf->order_tag = 0;
    }
    return rc;
}

int rx_index_create(rx_dbf* dbf, const char* tag, const char* cdx_path, const char* expr,
                    const char* for_expr, int flags, int additive) {
    (void)additive;
    if (!dbf || !tag || !expr) {
        return R_ERR_RANGE;
    }
    if (strlen(expr) + (for_expr ? strlen(for_expr) : 0) + 2 > RX_CDX_POOL) {
        return R_ERR_STR_OVERFLOW; /* no room for the text in the file */
    }
    int fi = -1;
    char spath[264];
    if (!cdx_path) {
        structural_path(dbf, spath, sizeof(spath));
    }
    for (size_t i = 0; i < dbf->nidxs && fi < 0; i++) {
        if (cdx_path ? strcmp(dbf->idxs[i]->path, cdx_path) == 0 : dbf->idxs[i]->structural) {
            fi = (int)i;
        }
    }
    if (fi < 0) {
        /* an existing file is read first: other tags in it must survive, and
           one we cannot read must not be overwritten */
        int rc = attach_at(dbf, cdx_path ? cdx_path : spath, !cdx_path, NULL);
        if (rc != R_OK) {
            return rc;
        }
        fi = cdx_path ? (int)dbf->nidxs - 1 : 0;
    }
    int rc = rx_index_begin_change(dbf);
    if (rc != R_OK) {
        return rc;
    }
    rx_idx* ix = dbf->idxs[fi];
    if (!ix->writable && !dbf->readonly) {
        return R_ERR_CDX_VARIANT; /* NTX/NDX files are read-only */
    }
    char name[RX_TAG_NAME_LEN + 1];
    snprintf(name, sizeof(name), "%.*s", RX_TAG_NAME_LEN, tag);
    int ti = -1;
    for (size_t i = 0; i < ix->ntags; i++) {
        if (!ix->is_cdx || rx_strcasecmp(ix->tags[i].name, name) == 0) {
            ti = (int)i;
        }
    }
    rx_tag* t;
    if (ti >= 0) { /* redefine in place */
        t = &ix->tags[ti];
        rx_tag_clear(t);
        snprintf(t->key_expr, sizeof(t->key_expr), "%s", expr);
        snprintf(t->for_expr, sizeof(t->for_expr), "%s", for_expr ? for_expr : "");
        t->flags = flags & (RX_TAG_DESC | RX_TAG_UNIQUE);
        t->ktype = 0;
        t->keylen = 0;
    } else {
        t = rx_idx_tag_new(ix, name, expr, for_expr ? for_expr : "", flags);
        ti = (int)ix->ntags - 1;
    }
    rx_tag_infer_type(dbf, t);
    ix->tags_dirty = 1;
    if (dbf->order_file == -1) {
        dbf->order_file = fi;
        dbf->order_tag = ti;
    }
    return R_OK;
}

int rx_index_clear(rx_dbf* dbf, int fi, int ti) {
    if (!tag_get(dbf, fi, ti)) {
        return R_ERR_CDX_TAG;
    }
    int rc = rx_index_begin_change(dbf);
    rx_tag* t = tag_get(dbf, fi, ti);
    if (rc != R_OK || !t) {
        return rc != R_OK ? rc : R_ERR_CDX_TAG;
    }
    rx_tag_clear(t);
    if (t->ktype == 'C') {
        size_t w = t->keylen;
        t->keylen = 0;
        rx_tag_infer_type(dbf, t); /* a field gives its width */
        t->keylen = t->keylen ? t->keylen : w;
    }
    return rx_cdx_mark(dbf->idxs[fi]);
}

int rx_index_insert(rx_dbf* dbf, int fi, int ti, const rval* key, uint32_t recno) {
    if (!tag_get(dbf, fi, ti) || recno == 0) {
        return R_ERR_CDX_TAG;
    }
    if (dbf->idxs[fi]->is_ntx) {
        return R_OK; /* imported for reading only */
    }
    int rc = rx_index_begin_change(dbf);
    rx_tag* t = tag_get(dbf, fi, ti);
    if (rc == R_OK && t) {
        rc = rx_cdx_load_keys(dbf, dbf->idxs[fi], t);
    }
    if (rc != R_OK || !t) {
        return rc != R_OK ? rc : R_ERR_CDX_TAG;
    }
    if (!t->building) {
        rx_tag_sort(t);
    }
    rx_ent* old = recno < t->nbyrec ? t->byrec[recno] : NULL;
    if (!key) {
        if (!old) {
            return R_OK;
        }
        rc = rx_cdx_mark(dbf->idxs[fi]);
        if (rc == R_OK) {
            ent_remove(t, recno);
            t->dirty = 1;
        }
        return rc;
    }
    if (!t->ktype) {
        rx_tag_set_key_type(dbf, fi, ti, key);
        if (!t->ktype) {
            t->ktype = 'C';
        }
    }
    strbuf kb;
    sb_init(&kb);
    rc = encode_key(dbf, t->ktype, key, &kb);
    const uint8_t* k = (const uint8_t*)(kb.buf ? kb.buf : "");
    size_t n = kb.len;
    if (rc == R_OK && t->ktype == 'C') {
        size_t width = n;
        while (n && k[n - 1] == ' ') {
            n--;
        }
        if (n > RX_CDX_MAXKEY) {
            if (t->building) {
                rc = R_ERR_STR_OVERFLOW;
            }
            n = RX_CDX_MAXKEY; /* later keys are cut, as FoxPro does */
        }
        width = width > RX_CDX_MAXKEY ? RX_CDX_MAXKEY : width;
        if (width > t->keylen) {
            t->keylen = width;
        }
    } else if (rc == R_OK) {
        t->keylen = n;
    }
    if (rc == R_OK && !(old && old->klen == n && memcmp(old->key, k, n) == 0)) {
        rc = rx_cdx_mark(dbf->idxs[fi]);
        if (rc == R_OK) {
            if (old) {
                ent_remove(t, recno);
            }
            ent_insert(t, k, n, recno);
            t->dirty = 1;
        }
    }
    sb_free(&kb);
    return rc;
}

/* ============================ seeking and order ============================ */

/* Entries are stored ascending; a descending tag is read backwards. */
static size_t view_pos(const rx_tag* t, size_t pos) {
    return t->flags & RX_TAG_DESC ? t->n - 1 - pos : pos;
}

int rx_index_seek_tag(rx_dbf* dbf, int fi, int ti, const rval* key, int exact, uint32_t* recno_out,
                      int* found) {
    rx_tag* t = tag_ready(dbf, fi, ti);
    *found = 0;
    if (recno_out) {
        *recno_out = 0;
    }
    if (!t || !key) {
        return R_ERR_CDX_TAG;
    }
    strbuf kb;
    sb_init(&kb);
    char ktype = t->ktype ? t->ktype : 'C';
    int rc = encode_key(dbf, ktype, key, &kb);
    if (rc != R_OK) {
        sb_free(&kb);
        return rc == R_ERR_RANGE ? R_OK : rc; /* 2.5 is in no integer index */
    }
    const uint8_t* k = (const uint8_t*)(kb.buf ? kb.buf : "");
    size_t kn = kb.len;
    const uint8_t pad = rx_tag_pad(t);
    int prefix = ktype == 'C' && !exact;
    if (dbf->idxs[fi]->is_ntx == 0 && prefix && kn > t->keylen) {
        kn = t->keylen; /* longer than any key: compare what a key can hold */
    }
    /* [lo, hi) = the matching entries */
    size_t bound[2];
    for (int up = 0; up < 2; up++) {
        size_t lo = 0, hi = t->n;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            const rx_ent* e = t->ents[mid];
            size_t en = prefix && e->klen > kn ? kn : e->klen;
            int c = key_cmp(e->key, en, k, kn, pad);
            if (up ? c <= 0 : c < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        bound[up] = lo;
    }
    *found = bound[1] > bound[0];
    if (recno_out) {
        int desc = (t->flags & RX_TAG_DESC) != 0;
        /* on a miss: the next record in the direction of the tag */
        size_t at = desc ? bound[1] - 1 : bound[0]; /* wraps to SIZE_MAX at the end */
        if (at < t->n) {
            *recno_out = t->ents[at]->recno;
        }
    }
    sb_free(&kb);
    return R_OK;
}

int rx_index_seek(rx_dbf* dbf, const rval* key, int exact, uint32_t* recno_out, int* found) {
    if (!dbf || dbf->order_file < 0) {
        return R_ERR_CDX_TAG;
    }
    return rx_index_seek_tag(dbf, dbf->order_file, dbf->order_tag, key, exact, recno_out, found);
}

int rx_index_key_count(const rx_dbf* dbf, int fi, int ti, uint32_t* out) {
    rx_tag* t = tag_ready(dbf, fi, ti);
    if (!t) {
        return R_ERR_CDX_TAG;
    }
    *out = (uint32_t)t->n;
    return R_OK;
}

/* the controlling tag for positional access: no freshness check here, or a
   scan would change under its caller between two positions */
static rx_tag* order_tag(const rx_dbf* dbf) {
    if (!dbf || dbf->order_file < 0) {
        return NULL;
    }
    rx_tag* t = tag_get(dbf, dbf->order_file, dbf->order_tag);
    if (t && (t->file_off || !t->sorted)) {
        t = tag_ready(dbf, dbf->order_file, dbf->order_tag);
    }
    return t;
}

int rx_index_recno_at(const rx_dbf* dbf, uint32_t pos, uint32_t* recno_out) {
    rx_tag* t = order_tag(dbf);
    if (!t) {
        return R_ERR_CDX_TAG;
    }
    if (pos >= t->n) {
        return R_ERR_RANGE;
    }
    *recno_out = t->ents[view_pos(t, pos)]->recno;
    return R_OK;
}

int rx_index_pos_of(const rx_dbf* dbf, uint32_t recno, int64_t* pos_out) {
    if (!dbf || dbf->order_file < 0) {
        *pos_out = dbf ? (int64_t)recno - 1 : -1; /* natural order */
        return dbf ? R_OK : R_ERR_RANGE;
    }
    rx_tag* t = order_tag(dbf);
    if (!t) {
        return R_ERR_CDX_TAG;
    }
    const rx_ent* e = recno < t->nbyrec ? t->byrec[recno] : NULL;
    *pos_out = e ? (int64_t)view_pos(t, lower_bound(t, e)) : -1;
    return R_OK;
}

/* ============================ flush and close ============================ */

int rx_index_flush(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    int rc = R_OK;
    if (dbf->idx_stale && !dbf->readonly) {
        /* what is in memory is known to be wrong: do not write it, and leave
           the files marked until somebody has rebuilt them */
        rc = rx_index_mark_all(dbf);
        for (size_t f = 0; f < dbf->nidxs; f++) {
            dbf->idxs[f]->marked = 0; /* whoever gets the lock next may clear it */
        }
        rx_idx_unlock(dbf);
        return rc;
    }
    for (size_t f = 0; f < dbf->nidxs; f++) {
        rx_idx* ix = dbf->idxs[f];
        if (!ix->writable || !idx_dirty(ix)) {
            int u = rx_cdx_unmark(ix);
            rc = u != R_OK ? u : rc;
            continue;
        }
        int w = R_OK;
        for (size_t i = 0; i < ix->ntags && w == R_OK; i++) {
            w = rx_cdx_load_keys(dbf, ix, &ix->tags[i]);
        }
        if (w == R_OK) {
            w = rx_cdx_save(ix);
        }
        if (w == R_OK && ix->structural) {
            w = rx_dbf_header_flag(dbf, 1, 1); /* tells FoxPro to open it */
        }
        if (w != R_OK) {
            rc = w;
            continue;
        }
        ix->tags_dirty = 0;
        for (size_t i = 0; i < ix->ntags; i++) {
            ix->tags[i].dirty = 0;
        }
        free(ix->image);
        ix->image = NULL;
        ix->image_len = 0;
    }
    rx_idx_unlock(dbf);
    return rc;
}

int rx_index_mark_all(rx_dbf* dbf) {
    int rc = R_OK;
    for (size_t f = 0; f < dbf->nidxs && rc == R_OK; f++) {
        rc = rx_cdx_mark(dbf->idxs[f]);
    }
    return rc;
}

int rx_index_close_all(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    int rc = rx_index_flush(dbf);
    for (size_t f = 0; f < dbf->nidxs; f++) {
        idx_free(dbf->idxs[f]);
    }
    free(dbf->idxs);
    dbf->idxs = NULL;
    dbf->nidxs = dbf->capidxs = 0;
    dbf->order_file = -1;
    dbf->order_tag = -1;
    return rc;
}

int rx_index_close_nonsstructural(rx_dbf* dbf) {
    if (!dbf) {
        return R_ERR_RANGE;
    }
    int rc = rx_index_flush(dbf);
    size_t w = 0;
    int order = -1;
    for (size_t f = 0; f < dbf->nidxs; f++) {
        rx_idx* ix = dbf->idxs[f];
        if (ix->structural) {
            order = dbf->order_file == (int)f ? (int)w : order;
            dbf->idxs[w++] = ix;
        } else {
            idx_free(ix);
        }
    }
    dbf->nidxs = w;
    dbf->order_file = order;
    dbf->order_tag = order < 0 ? -1 : dbf->order_tag;
    return rc;
}
