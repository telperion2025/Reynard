/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file scheme.c
 * @brief The screen colors, and the FoxPro COLOR SCHEME lines that change
 *        them. A scheme is a list of color pairs ("W+/B, W+/BG, ..."); each
 *        pair has a fixed meaning that depends on the scheme.
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "ui/ui_internal.h"

uint16_t rx_ui_colors[RXS_COUNT] = {
    [RXS_DESKTOP] = RXA(RXC_WHITE, RXC_BLUE),
    [RXS_MENU] = RXA(RXC_BLACK, RXC_WHITE),
    [RXS_MENU_HOT] = RXA(RXC_BWHITE, RXC_WHITE),
    [RXS_MENU_OPEN] = RXA(RXC_BLACK, RXC_BCYAN),
    [RXS_PULL] = RXA(RXC_BLACK, RXC_WHITE),
    [RXS_PULL_SEL] = RXA(RXC_BLACK, RXC_BCYAN),
    [RXS_PULL_DIS] = RXA(RXC_GRAY, RXC_WHITE),
    [RXS_PULL_HOT] = RXA(RXC_BYELLOW, RXC_WHITE),
    [RXS_STATUS] = RXA(RXC_BLACK, RXC_WHITE),
    [RXS_MSG] = RXA(RXC_BRED, RXC_WHITE),
    [RXS_DLG] = RXA(RXC_BLACK, RXC_WHITE),
    [RXS_DLG_BORDER] = RXA(RXC_BLACK, RXC_WHITE),
    [RXS_DLG_TITLE] = RXA(RXC_BWHITE, RXC_BLUE),
    [RXS_CMD] = RXA(RXC_BLACK, RXC_BCYAN),
    [RXS_CMD_BORDER] = RXA(RXC_BLACK, RXC_BCYAN),
    [RXS_CMD_TITLE] = RXA(RXC_BLACK, RXC_BCYAN),
    [RXS_BROWSE] = RXA(RXC_WHITE, RXC_BLUE),
    [RXS_BROWSE_HDR] = RXA(RXC_BLACK, RXC_WHITE),
    [RXS_BROWSE_HDR_ACT] = RXA(RXC_BLACK, RXC_BCYAN),
    [RXS_BROWSE_BORDER] = RXA(RXC_BLACK, RXC_BLUE),
    [RXS_BROWSE_TITLE] = RXA(RXC_BWHITE, RXC_BLUE),
    [RXS_BROWSE_SEL] = RXA(RXC_BLACK, RXC_BYELLOW),
};

/* which pair of which scheme colors what (pairs count from 1) */
static const struct {
    uint8_t scheme, pair, slot;
} g_map[] = {
    {1, 1, RXS_DESKTOP},                                                        /* user windows */
    {3, 2, RXS_MENU},          {3, 6, RXS_MENU_OPEN},   {3, 7, RXS_MENU_HOT},   /* menu bar */
    {4, 1, RXS_PULL_DIS},      {4, 2, RXS_PULL},        {4, 6, RXS_PULL_SEL},   /* pulldowns */
    {4, 7, RXS_PULL_HOT},      {5, 1, RXS_DLG},         {5, 3, RXS_DLG_BORDER}, /* dialogs */
    {5, 4, RXS_DLG_TITLE},     {8, 1, RXS_CMD},         {8, 3, RXS_CMD_BORDER}, /* Command window */
    {8, 4, RXS_CMD_TITLE},     {10, 1, RXS_BROWSE},     {10, 3, RXS_BROWSE_BORDER}, /* Browse */
    {10, 4, RXS_BROWSE_TITLE}, {10, 6, RXS_BROWSE_SEL},
};

/* "BG+" and friends; -1 when s is not a color. An empty color is black. */
static int color_of(const char* s, size_t n) {
    static const struct {
        const char* name;
        int color;
    } names[] = {{"N", RXC_BLACK},   {"B", RXC_BLUE},    {"G", RXC_GREEN},    {"BG", RXC_CYAN},
                 {"GB", RXC_CYAN},   {"R", RXC_RED},     {"RB", RXC_MAGENTA}, {"BR", RXC_MAGENTA},
                 {"GR", RXC_YELLOW}, {"RG", RXC_YELLOW}, {"W", RXC_WHITE},    {"", RXC_BLACK}};
    char name[4];
    size_t k = 0;
    int bright = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '+' || s[i] == '*') {
            bright = 8;
        } else if (!isspace((unsigned char)s[i])) {
            if (k >= sizeof(name) - 1) {
                return -1;
            }
            name[k++] = (char)toupper((unsigned char)s[i]);
        }
    }
    name[k] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(names[i].name, name) == 0) {
            return names[i].color | bright;
        }
    }
    return -1;
}

int rx_ui_color_scheme(int scheme, const char* pairs) {
    if (scheme < 1 || scheme > 24) {
        return R_ERR_RANGE;
    }
    uint16_t next[RXS_COUNT];
    memcpy(next, rx_ui_colors, sizeof(next));
    int pair = 0;
    const char* p = pairs;
    while (*p) {
        size_t len = strcspn(p, ",");
        pair++;
        const char* slash = memchr(p, '/', len);
        size_t blanks = strspn(p, " \t");
        if (slash) {
            int fg = color_of(p, (size_t)(slash - p));
            int bg = color_of(slash + 1, len - (size_t)(slash + 1 - p));
            if (fg < 0 || bg < 0) {
                return R_ERR_SYNTAX;
            }
            for (size_t i = 0; i < sizeof(g_map) / sizeof(g_map[0]); i++) {
                if (g_map[i].scheme == scheme && g_map[i].pair == pair) {
                    next[g_map[i].slot] = RXA(fg, bg);
                }
            }
        } else if (blanks < len) {
            return R_ERR_SYNTAX; /* only an empty pair keeps the old color */
        }
        p += len;
        if (*p == ',') {
            p++;
        }
    }
    memcpy(rx_ui_colors, next, sizeof(next));
    return R_OK;
}
