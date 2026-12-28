/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_journal.c
 * @brief libFuzzer target for damaged transaction journals: people.dbf with
 *        the fuzzed bytes as the journal a crashed program left behind.
 */
#include "fuzz_util.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static fz_blob people;
    if (!people.data) {
        people = fz_fixture("people.dbf");
        people.data[30] = 1; /* header byte 30: a transaction was running */
    }
    fz_write("people.dbf", people.data, people.n);
    fz_write("people.RJN", data, size);
    char path[300];
    fz_path(path, sizeof(path), "people.dbf");
    rx_dbf* dbf = NULL;
    if (rx_dbf_open(path, RD_EXCLUSIVE, &dbf) == R_OK) {
        fz_walk(dbf);
        rx_dbf_close(dbf);
    }
    return 0;
}
