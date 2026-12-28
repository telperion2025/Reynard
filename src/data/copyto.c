/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file copyto.c
 * @brief SDF / DELIMITED import-export serializers (spec \u00a78.8). They work
 *        on raw record bytes, so files land in the DBF's own code page with
 *        no re-conversion. Layout choices (documented in docs/formats.md):
 *        SDF = fixed-width fields + CRLF; DELIMITED = comma separator with
 *        double-quoted character fields (quotes doubled); WITH BLANK/TAB use
 *        space/tab separators; dates are YYYYMMDD, logicals T/F, memo and
 *        G/P fields are skipped. Binary fields are written as text: I 11
 *        wide, Y 21 with 4 decimals, B 20, T as YYYYMMDDhhmmss.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "data/data.h"
#include "util/util.h"

static int is_memoish(uint8_t t) {
    return t == RFT_M || t == RFT_G || t == RFT_P;
}

#define BIN_MAX 32 /* longest text form of a binary field, with its NUL */

/* column width in a text file */
static size_t text_width(const rx_fielddef* f) {
    switch (f->type) {
    case RFT_I:
        return 11;
    case RFT_Y:
        return 21;
    case RFT_B:
        return 20;
    case RFT_T:
        return 14;
    default:
        return f->len;
    }
}

static int is_binary(uint8_t t) {
    return t == RFT_I || t == RFT_Y || t == RFT_B || t == RFT_T;
}

/* text of a binary field, right-aligned to its column width */
static size_t binary_text(const rx_dbf* dbf, size_t fi, const uint8_t* rec, char out[BIN_MAX]) {
    const rx_fielddef* f = &dbf->fields[fi];
    int w = (int)text_width(f);
    rval v;
    if (rx_field_decode(dbf, fi, rec + dbf->foff[fi], &v) != R_OK) {
        return (size_t)snprintf(out, BIN_MAX, "%*s", w, "");
    }
    int n = 0;
    switch (v.t) {
    case RX_T_I:
        n = snprintf(out, BIN_MAX, "%*d", w, (int)v.u.i);
        break;
    case RX_T_Y: {
        uint64_t a = v.u.y < 0 ? 0 - (uint64_t)v.u.y : (uint64_t)v.u.y;
        char num[BIN_MAX];
        snprintf(num, sizeof(num), "%s%llu.%04u", v.u.y < 0 ? "-" : "",
                 (unsigned long long)(a / 10000), (unsigned)(a % 10000));
        n = snprintf(out, BIN_MAX, "%*s", w, num);
        break;
    }
    case RX_T_B: {
        char num[400]; /* DBL_MAX has 309 digits */
        n = snprintf(num, sizeof(num), "%.*f", f->dec <= 15 ? f->dec : 15, v.u.b);
        if (n > w) {
            snprintf(num, sizeof(num), "%.11e", v.u.b);
        }
        n = snprintf(out, BIN_MAX, "%*.*s", w, w, num);
        break;
    }
    case RX_T_T:
        if (v.u.tm.d.y == 0) {
            n = snprintf(out, BIN_MAX, "%*s", w, "");
        } else {
            unsigned sec = (unsigned)v.u.tm.ms / 1000;
            n = snprintf(out, BIN_MAX, "%04u%02u%02u%02u%02u%02u", (unsigned)v.u.tm.d.y % 10000,
                         (unsigned)v.u.tm.d.m % 100, (unsigned)v.u.tm.d.d % 100, sec / 3600 % 100,
                         sec / 60 % 60, sec % 60);
        }
        break;
    default:
        n = snprintf(out, BIN_MAX, "%*s", w, "");
        break;
    }
    return n < 0 ? 0 : n >= BIN_MAX ? BIN_MAX - 1 : (size_t)n;
}

size_t rx_text_line_max(const rx_dbf* dbf, const size_t* flds, size_t nf) {
    size_t n = 2; /* CRLF */
    for (size_t i = 0; i < nf; i++) {
        /* separator, two quotes, and every character may be a doubled quote */
        n += 3 + 2 * text_width(&dbf->fields[flds[i]]);
    }
    return n;
}

int rx_sdf_write_line(const rx_dbf* dbf, const size_t* flds, size_t nf, const uint8_t* rec,
                      char* out, size_t outsz, size_t* outn) {
    if (outsz < rx_text_line_max(dbf, flds, nf)) {
        return R_ERR_RANGE;
    }
    size_t p = 0;
    for (size_t i = 0; i < nf; i++) {
        const rx_fielddef* f = &dbf->fields[flds[i]];
        if (is_memoish(f->type)) {
            continue;
        }
        if (is_binary(f->type)) {
            char txt[BIN_MAX];
            size_t tn = binary_text(dbf, flds[i], rec, txt);
            memcpy(out + p, txt, tn);
            p += tn;
            continue;
        }
        memcpy(out + p, rec + dbf->foff[flds[i]], f->len);
        p += f->len;
    }
    out[p++] = '\r';
    out[p++] = '\n';
    *outn = p;
    return R_OK;
}

static int digits(const char* s, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

/* parse the text form of a binary field; unreadable text leaves it empty */
static void store_binary(const rx_dbf* dbf, size_t fi, const char* tok, size_t tn, uint8_t* dst) {
    const rx_fielddef* f = &dbf->fields[fi];
    rval v;
    rx_rval_undef(&v);
    if (f->type == RFT_T) {
        int y = tn >= 8 ? digits(tok, 4) : -1, m = tn >= 8 ? digits(tok + 4, 2) : -1;
        int d = tn >= 8 ? digits(tok + 6, 2) : -1;
        if (rx_date_valid(y, m, d)) {
            v.t = RX_T_T;
            v.u.tm.d = (r_date){(int16_t)y, (int16_t)m, (int16_t)d};
            int hh = tn >= 14 ? digits(tok + 8, 2) : 0, mi = tn >= 14 ? digits(tok + 10, 2) : 0;
            int ss = tn >= 14 ? digits(tok + 12, 2) : 0;
            if (hh >= 0 && hh < 24 && mi >= 0 && mi < 60 && ss >= 0 && ss < 60) {
                v.u.tm.ms = (hh * 3600 + mi * 60 + ss) * 1000;
            }
        }
    } else {
        int blank = 1;
        double d = rx_parse_num(tok, tn, &blank);
        if (!blank) {
            v.t = RX_T_N;
            v.u.n.d = d;
        }
    }
    if (rx_field_encode(dbf, fi, &v, dst, NULL) != R_OK) {
        memset(dst, 0, f->len);
    }
}

/* store a token into a raw field: C left-aligned padded, N/F right-aligned,
   D/L single-char or 8-char formats, overflow fills '*' */
static void store_token(const rx_dbf* dbf, size_t fi, const char* tok, size_t tn, uint8_t* raw) {
    const rx_fielddef* f = &dbf->fields[fi];
    uint8_t* dst = raw + dbf->foff[fi];
    if (is_binary(f->type)) {
        store_binary(dbf, fi, tok, tn, dst);
        return;
    }
    memset(dst, ' ', f->len);
    /* trim surrounding spaces */
    while (tn > 0 && tok[0] == ' ') {
        tok++;
        tn--;
    }
    while (tn > 0 && tok[tn - 1] == ' ') {
        tn--;
    }
    if (tn == 0) {
        if (f->type == RFT_L) {
            dst[0] = '?';
        }
        if (f->type == RFT_D) {
            memset(dst, ' ', 8);
        }
        return;
    }
    switch (f->type) {
    case RFT_C:
        if (tn > f->len) {
            tn = f->len;
        }
        memcpy(dst, tok, tn);
        break;
    case RFT_N:
    case RFT_F:
        if (tn > f->len) {
            memset(dst, '*', f->len);
        } else {
            memcpy(dst + (f->len - tn), tok, tn);
        }
        break;
    case RFT_D:
        if (tn >= 8) {
            memcpy(dst, tok, 8);
        } else {
            memset(dst, '*', 8);
        }
        break;
    case RFT_L:
        switch (tok[0]) {
        case 'T':
        case 't':
        case 'Y':
        case 'y':
            dst[0] = 'T';
            break;
        case 'F':
        case 'f':
        case 'N':
        case 'n':
            dst[0] = 'F';
            break;
        default:
            dst[0] = '?';
            break;
        }
        break;
    default:
        if (tn > f->len) {
            tn = f->len;
        }
        memcpy(dst, tok, tn);
        break;
    }
}

int rx_sdf_parse_line(const rx_dbf* dbf, const size_t* flds, size_t nf, const char* line, size_t n,
                      uint8_t* rec) {
    size_t pos = 0;
    for (size_t i = 0; i < nf; i++) {
        size_t fi = flds[i];
        const rx_fielddef* f = &dbf->fields[fi];
        if (is_memoish(f->type)) {
            continue; /* stays blank */
        }
        size_t take = text_width(f);
        if (pos + take > n) {
            take = n - pos;
        }
        uint8_t* dst = rec + dbf->foff[fi];
        if (is_binary(f->type)) {
            store_binary(dbf, fi, line + pos, take, dst);
            pos += take;
            continue;
        }
        memset(dst, ' ', f->len);
        if (take) {
            memcpy(dst, line + pos, take);
        }
        pos += f->len;
        if (pos > n) {
            pos = n;
        }
    }
    return R_OK;
}

int rx_delim_write_line(const rx_dbf* dbf, const size_t* flds, size_t nf, const uint8_t* rec,
                        char delim, int quote, char* out, size_t outsz, size_t* outn) {
    if (outsz < rx_text_line_max(dbf, flds, nf)) {
        return R_ERR_RANGE;
    }
    size_t p = 0;
    int first = 1;
    for (size_t i = 0; i < nf; i++) {
        size_t fi = flds[i];
        const rx_fielddef* f = &dbf->fields[fi];
        if (is_memoish(f->type)) {
            continue;
        }
        if (!first) {
            out[p++] = delim;
        }
        first = 0;
        const uint8_t* raw = rec + dbf->foff[fi];
        if (is_binary(f->type)) {
            char txt[BIN_MAX];
            size_t tn = binary_text(dbf, fi, rec, txt), st = 0;
            while (st < tn && txt[st] == ' ') {
                st++;
            }
            memcpy(out + p, txt + st, tn - st);
            p += tn - st;
            continue;
        }
        if (f->type == RFT_C && quote) {
            out[p++] = '"';
            for (size_t k = 0; k < f->len; k++) {
                if (raw[k] == '"') {
                    out[p++] = '"'; /* double embedded quotes */
                }
                out[p++] = (char)raw[k];
            }
            out[p++] = '"';
        } else if (f->type == RFT_C && delim == ' ') {
            /* WITH BLANK: unquoted, trailing spaces trimmed */
            size_t e = f->len;
            while (e > 0 && raw[e - 1] == ' ') {
                e--;
            }
            memcpy(out + p, raw, e);
            p += e;
        } else if (f->type == RFT_N || f->type == RFT_F) {
            /* numeric fields export trimmed in DELIMITED (leading blanks off) */
            size_t st = 0;
            while (st < f->len && raw[st] == ' ') {
                st++;
            }
            memcpy(out + p, raw + st, f->len - st);
            p += f->len - st;
        } else {
            memcpy(out + p, raw, f->len);
            p += f->len;
        }
    }
    out[p++] = '\r';
    out[p++] = '\n';
    *outn = p;
    return R_OK;
}

int rx_delim_parse_line(const rx_dbf* dbf, const size_t* flds, size_t nf, const char* line,
                        size_t n, char delim, int quote, uint8_t* rec) {
    size_t pos = 0;
    for (size_t i = 0; i < nf; i++) {
        size_t fi = flds[i];
        const rx_fielddef* f = &dbf->fields[fi];
        /* extract the next token (heap copy only on the quoted path) */
        const char* tok = "";
        size_t tn = 0;
        char* owned = NULL;
        if (pos < n && quote && line[pos] == '"') {
            pos++;
            strbuf sb;
            sb_init(&sb);
            while (pos < n) {
                if (line[pos] == '"') {
                    if (pos + 1 < n && line[pos + 1] == '"') {
                        sb_putc(&sb, '"');
                        pos += 2;
                        continue;
                    }
                    pos++;
                    break;
                }
                sb_putc(&sb, line[pos++]);
            }
            if (!sb.buf) {
                sb_putc(&sb, '\0');
                sb.len = 0;
            }
            owned = sb.buf;
            tok = sb.buf;
            tn = sb.len;
            if (pos < n && line[pos] == delim) {
                pos++;
            }
        } else if (pos < n) {
            size_t start = pos;
            while (pos < n && line[pos] != delim) {
                pos++;
            }
            tok = line + start;
            tn = pos - start;
            if (pos < n) {
                pos++; /* separator */
            }
        }
        if (!is_memoish(f->type)) { /* memos stay blank */
            store_token(dbf, fi, tok, tn, rec);
        }
        free(owned);
    }
    return R_OK;
}
