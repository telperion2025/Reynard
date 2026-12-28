/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_prg.c
 * @brief libFuzzer target for the lexer and parser: any text may be a broken
 *        program, none may crash the interpreter. Nothing is run.
 */
#include "fuzz_util.h"
#include "lang/lang.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    char* src = malloc(size + 1);
    if (!src) {
        return 0;
    }
    memcpy(src, data, size);
    src[size] = '\0';
    r_err err;
    memset(&err, 0, sizeof(err));
    rx_tok* toks = NULL;
    size_t ntok = 0;
    if (rx_lex(src, "fuzz", &toks, &ntok, &err) == R_OK) {
        rx_stmt* stmts = NULL;
        size_t n = 0;
        if (rx_parse_src(toks, ntok, src, &stmts, &n, &err) == R_OK) {
            for (size_t i = 0; i < n; i++) {
                rx_stmt_free(&stmts[i]);
            }
            free(stmts);
        }
        rx_lex_free(toks, ntok);
    }
    free(src);
    return 0;
}
