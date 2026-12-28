/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file utf8.c
 * @brief Minimal UTF-8 codec. Decode is strict; invalid bytes decode as
 *        U+FFFD consuming one byte so corrupt input never loops forever.
 */
#include "util/util.h"

size_t utf8_decode(const char* s, size_t n, uint32_t* cp) {
    if (n == 0) {
        *cp = 0;
        return 0;
    }
    uint8_t c = (uint8_t)s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF && n >= 2) {
        *cp = ((uint32_t)(c & 0x1F) << 6) | ((uint8_t)s[1] & 0x3F);
        return 2;
    }
    if (c >= 0xE0 && c <= 0xEF && n >= 3) {
        *cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)((uint8_t)s[1] & 0x3F) << 6) |
              ((uint8_t)s[2] & 0x3F);
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4 && n >= 4) {
        *cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)((uint8_t)s[1] & 0x3F) << 12) |
              ((uint32_t)((uint8_t)s[2] & 0x3F) << 6) | ((uint8_t)s[3] & 0x3F);
        return 4;
    }
    *cp = 0xFFFD;
    return 1;
}

size_t utf8_encode(uint32_t cp, char* out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

size_t utf8_length(const char* s, size_t n) {
    size_t count = 0;
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        size_t used = utf8_decode(s + i, n - i, &cp);
        if (used == 0) {
            break;
        }
        i += used;
        count++;
    }
    return count;
}

size_t utf8_offset(const char* s, size_t n, size_t k) {
    size_t i = 0;
    uint32_t cp;
    while (k-- > 0 && i < n) {
        i += utf8_decode(s + i, n - i, &cp);
    }
    return i;
}

/* Letters whose case pair encodes in the same number of bytes: Latin-1,
   Latin Extended-A, Greek and Cyrillic, which covers the DOS and Windows code
   pages FoxPro tables use. */
static uint32_t cp_case(uint32_t c, int up) {
    uint32_t lo = up ? c : 0, hi = up ? 0 : c;
    if (c < 0x80) {
        return up ? (c >= 'a' && c <= 'z' ? c - 32 : c) : (c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    if ((lo >= 0xE0 && lo <= 0xFE && lo != 0xF7) || (lo >= 0x3B1 && lo <= 0x3C9 && lo != 0x3C2) ||
        (lo >= 0x430 && lo <= 0x44F)) {
        return c - 0x20;
    }
    if ((hi >= 0xC0 && hi <= 0xDE && hi != 0xD7) || (hi >= 0x391 && hi <= 0x3A9 && hi != 0x3A2) ||
        (hi >= 0x410 && hi <= 0x42F)) {
        return c + 0x20;
    }
    if (lo >= 0x450 && lo <= 0x45F) {
        return c - 0x50;
    }
    if (hi >= 0x400 && hi <= 0x40F) {
        return c + 0x50;
    }
    if (c >= 0x100 && c <= 0x17E && c != 0x130 && c != 0x131 && c != 0x138 && c != 0x149 &&
        c != 0x178) {
        /* neighbours: capitals are even, but odd in these two stretches */
        int odd = (c >= 0x139 && c <= 0x148) || c >= 0x179;
        int is_upper = ((c & 1) != 0) == odd;
        return up == is_upper ? c : up ? c - 1 : c + 1;
    }
    return c;
}

void utf8_setcase(char* s, size_t n, int up) {
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t used = utf8_decode(s + i, n - i, &cp);
        uint32_t t = cp_case(cp, up);
        if (t != cp) {
            utf8_encode(t, s + i);
        }
        i += used;
    }
}

int utf8_is_letter(uint32_t cp) {
    return cp_case(cp, 1) != cp || cp_case(cp, 0) != cp || cp == 0xDF || cp == 0xFF || cp == 0xAA ||
           cp == 0xBA;
}

int utf8_cp_width(uint32_t cp) {
    /* Combining diacriticals and zero-width joiners are width 0. */
    if (cp >= 0x0300 && cp <= 0x036F) {
        return 0;
    }
    if (cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F)) {
        return 0;
    }
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
        return 0;
    }
    return 1;
}
