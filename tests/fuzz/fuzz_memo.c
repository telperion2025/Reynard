/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_memo.c
 * @brief libFuzzer target for damaged memo files: a good table next to the
 *        fuzzed bytes as its .fpt or .dbt (the first byte chooses).
 */
#include "fuzz_util.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static fz_blob fpt, dbt;
    if (!fpt.data) {
        fpt = fz_fixture("memo.dbf");
        dbt = fz_fixture("dbtmemo.dbf");
    }
    if (size < 1) {
        return 0;
    }
    int is_dbt = data[0] & 1;
    fz_write("m.dbf", is_dbt ? dbt.data : fpt.data, is_dbt ? dbt.n : fpt.n);
    fz_write(is_dbt ? "m.DBT" : "m.FPT", data + 1, size - 1);
    fz_remove(is_dbt ? "m.FPT" : "m.DBT");
    char path[300];
    fz_path(path, sizeof(path), "m.dbf");
    rx_dbf* dbf = NULL;
    if (rx_dbf_open(path, RD_EXCLUSIVE, &dbf) != R_OK) {
        return 0;
    }
    fz_walk(dbf);
    /* write a memo too: the free block pointer in the file is not trusted */
    size_t nf = 0;
    rx_dbf_field_count(dbf, &nf);
    rx_dbf_goto(dbf, 1);
    for (size_t i = 0; i < nf; i++) {
        rx_fielddef fd;
        if (rx_dbf_field_def(dbf, i, &fd) == R_OK && fd.type == 'M') {
            char text[] = "a new memo text";
            rval v;
            rx_rval_undef(&v);
            v.t = RX_T_C;
            v.u.c.utf8 = text;
            v.u.c.n = sizeof(text) - 1;
            rx_dbf_put(dbf, i, &v);
        }
    }
    rx_dbf_close(dbf);
    return 0;
}
