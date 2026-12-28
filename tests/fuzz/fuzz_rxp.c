/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_rxp.c
 * @brief libFuzzer target for damaged .rxp files (compiled programs). The
 *        statements are decoded and freed, never run: a program may do
 *        anything to the machine that runs the fuzzer.
 */
#include "fuzz_util.h"
#include "lang/lang.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 40) {
        return 0;
    }
    rx_stmt* stmts = NULL;
    size_t n = 0;
    /* the source hash is at bytes 8-39; pass it back so that it matches */
    if (rx_rxp_unpack((const char*)data, size, data + 8, &stmts, &n) == R_OK) {
        for (size_t i = 0; i < n; i++) {
            rx_stmt_free(&stmts[i]);
        }
        free(stmts);
    }
    return 0;
}
