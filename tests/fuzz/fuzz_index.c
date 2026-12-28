/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_index.c
 * @brief libFuzzer target for damaged index files: people.dbf with the fuzzed
 *        bytes as its .cdx, or as an .idx/.ntx/.ndx opened by hand (the first
 *        byte chooses).
 */
#include "fuzz_util.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const char* const names[] = {"people.cdx", "x.idx", "x.ntx", "x.ndx"};
    static fz_blob people;
    if (!people.data) {
        people = fz_fixture("people.dbf");
    }
    if (size < 1) {
        return 0;
    }
    int kind = data[0] & 3;
    fz_remove("people.cdx");
    fz_write("people.dbf", people.data, people.n);
    fz_write(names[kind], data + 1, size - 1);
    char path[300], ipath[300];
    fz_path(path, sizeof(path), "people.dbf");
    fz_path(ipath, sizeof(ipath), names[kind]);
    rx_dbf* dbf = NULL;
    if (rx_dbf_open(path, RD_EXCLUSIVE, &dbf) != R_OK) {
        return 0;
    }
    if (kind != 0) {
        rx_idx* ix = NULL;
        rx_index_attach(dbf, ipath, &ix);
    }
    if (rx_index_file_count(dbf) > 0 && rx_index_order_set(dbf, 0, 0) == R_OK) {
        fz_walk(dbf);
        char text[] = "Smith";
        rval key;
        rx_rval_undef(&key);
        key.t = RX_T_C;
        key.u.c.utf8 = text;
        key.u.c.n = sizeof(text) - 1;
        uint32_t recno = 0;
        int found = 0;
        rx_index_seek(dbf, &key, 0, &recno, &found);
        rx_index_insert(dbf, 0, 0, &key, 3);
        rx_index_flush(dbf);
    }
    rx_dbf_close(dbf);
    return 0;
}
