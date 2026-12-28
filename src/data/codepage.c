/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file codepage.c
 * @brief DBF language-driver byte -> code page mapping (spec §8.2).
 *        Mark 0: no conversion, one-time warning (rx_log).
 */
#include "data/data.h"

#include "util/util.h"

int rx_mark_to_cp(uint8_t mark) {
    switch (mark) {
    case 0x00:
        return 0; /* no mark: no conversion */
    case 0x01:
        return RX_CP437;
    case 0x02:
        return RX_CP850;
    case 0x03:
    case 0x57: /* Windows ANSI */
        return RX_CP1252;
    case 0x64:
        return RX_CP852;
    case 0x65:
        return RX_CP866;
    case 0xC9:
        return RX_CP1251; /* Windows Cyrillic */
    case 0xC8:
        return RX_CP1250; /* Windows Central European */
    default:
        return -1; /* unknown mark */
    }
}

uint8_t rx_cp_to_mark(int cp) {
    switch (cp) {
    case RX_CP437:
        return 0x01;
    case RX_CP850:
        return 0x02;
    case RX_CP1252:
        return 0x03;
    case RX_CP1250:
        return 0xC8;
    case RX_CP1251:
        return 0xC9;
    case RX_CP852:
        return 0x64;
    case RX_CP866:
        return 0x65;
    default:
        return 0; /* no conversion */
    }
}
