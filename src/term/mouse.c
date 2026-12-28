/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file mouse.c
 * @brief Normalizes all mouse wire protocols into rmouse (spec §5.4).
 *
 * Decodes SGR 1006 (ESC [ < b ; x ; y M/m), legacy 1000 (ESC [ M b x y),
 * and urxvt 1015 (ESC [ b ; x ; y M). Returns 1 when a full event was
 * decoded, 0 when more bytes are needed, -1 on malformed input.
 */
#include "term/mouse.h"

#include <ctype.h>
#include <string.h>

#include "util/util.h"

static int parse_num(const uint8_t* buf, size_t n, size_t* pos, long* out) {
    if (*pos >= n || !isdigit(buf[*pos])) {
        return -1;
    }
    long v = 0;
    while (*pos < n && isdigit(buf[*pos])) {
        v = v * 10 + (buf[*pos] - '0');
        if (v > 1000000) {
            return -1;
        }
        (*pos)++;
    }
    *out = v;
    return 0;
}

static void fill(rmouse* m, long btn, long x, long y, int release) {
    memset(m, 0, sizeof(*m));
    long b = btn;
    if (b & 64) { /* wheel */
        m->kind = (b & 1) ? RM_WHEEL_DN : RM_WHEEL_UP;
        m->button = 0;
    } else if (b & 32) { /* motion: b&3 == 3 means no button held */
        if ((b & 3) == 3) {
            m->kind = RM_MOVE;
        } else {
            m->kind = RM_DRAG;
            m->button = (uint8_t)((b & 3) + 1);
        }
    } else if (release || (b & 3) == 3) { /* SGR 'm' or legacy X10 release */
        m->kind = RM_RELEASE;
        m->button = (b & 3) == 3 ? 0 : (uint8_t)((b & 3) + 1);
    } else {
        m->kind = RM_PRESS;
        m->button = (uint8_t)((b & 3) + 1);
    }
    if (x > 0) {
        m->x = (uint16_t)(x - 1);
    }
    if (y > 0) {
        m->y = (uint16_t)(y - 1);
    }
}

/* ---- protocol choice (--mouse, MOUSE in reynard.cfg) ---- */

static const struct {
    const char* name;
    const char* on;
    const char* off;
} g_protocols[] = {
    /* auto: every tier; the terminal uses the best one it knows (spec §5.4) */
    {"auto", "\x1B[?1000h\x1B[?1002h\x1B[?1003h\x1B[?1015h\x1B[?1006h",
     "\x1B[?1006l\x1B[?1015l\x1B[?1003l\x1B[?1002l\x1B[?1000l"},
    {"sgr", "\x1B[?1000h\x1B[?1002h\x1B[?1003h\x1B[?1006h",
     "\x1B[?1006l\x1B[?1003l\x1B[?1002l\x1B[?1000l"},
    {"u1000", "\x1B[?1000h", "\x1B[?1000l"},
    {"1002", "\x1B[?1000h\x1B[?1002h", "\x1B[?1002l\x1B[?1000l"},
    {"1015", "\x1B[?1000h\x1B[?1002h\x1B[?1015h", "\x1B[?1015l\x1B[?1002l\x1B[?1000l"},
    {"gpm", "", ""},
    {"sysmouse", "", ""},
    {"off", "", ""},
};
static size_t g_protocol = 0;
static int g_utf8 = -1;

int rx_term_configure(const char* mouse, int utf8) {
    g_utf8 = utf8;
    for (size_t i = 0; i < sizeof(g_protocols) / sizeof(g_protocols[0]); i++) {
        if (rx_strcasecmp(g_protocols[i].name, mouse) == 0) {
            g_protocol = i;
            return R_OK;
        }
    }
    return R_ERR_RANGE;
}

const char* rx_term_mouse_seq(int enable) {
    return enable ? g_protocols[g_protocol].on : g_protocols[g_protocol].off;
}

int rx_term_mouse_on(void) {
    return strcmp(g_protocols[g_protocol].name, "off") != 0;
}

int rx_term_utf8(void) {
    return g_utf8;
}

int mouse_decode(const uint8_t* buf, size_t n, rmouse* out, size_t* used) {
    if (n < 3 || buf[0] != 0x1B || buf[1] != '[') {
        return -1;
    }
    if (buf[2] == '<') { /* SGR 1006 */
        size_t i = 3;
        long b, x, y;
        if (parse_num(buf, n, &i, &b) != 0) {
            return n < 12 ? 0 : -1; /* possibly incomplete */
        }
        if (i >= n || buf[i] != ';') {
            return 0;
        }
        i++;
        if (parse_num(buf, n, &i, &x) != 0) {
            return 0;
        }
        if (i >= n || buf[i] != ';') {
            return 0;
        }
        i++;
        if (parse_num(buf, n, &i, &y) != 0) {
            return 0;
        }
        if (i >= n || (buf[i] != 'M' && buf[i] != 'm')) {
            return n < 24 ? 0 : -1;
        }
        int release = buf[i] == 'm';
        i++;
        fill(out, b, x, y, release);
        *used = i;
        return 1;
    }
    if (buf[2] == 'M') { /* legacy 1000: ESC [ M b x y (bytes, +32) */
        if (n < 6) {
            return 0;
        }
        long b = buf[3] - 32;
        long x = buf[4] - 32;
        long y = buf[5] - 32;
        fill(out, b, x, y, 0);
        *used = 6;
        return 1;
    }
    if (isdigit(buf[2])) { /* urxvt 1015: ESC [ b ; x ; y M, b as in 1000 */
        long v[3];
        size_t i = 2;
        for (int k = 0; k < 3; k++) {
            if (i >= n) {
                return 0;
            }
            if (parse_num(buf, n, &i, &v[k]) != 0) {
                return -1;
            }
            if (i >= n) {
                return 0;
            }
            if (buf[i++] != (k < 2 ? ';' : 'M')) {
                return -1; /* some other key sequence */
            }
        }
        if (v[0] < 32) {
            return -1;
        }
        fill(out, v[0] - 32, v[1], v[2], 0);
        *used = i;
        return 1;
    }
    return -1;
}
