/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_rpp.c
 * @brief libFuzzer target for damaged .rpp files (packaged applications).
 */
#include "fuzz_util.h"
#include "util/rpp.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    rx_rpp r;
    memset(&r, 0, sizeof(r));
    if (rx_rpp_open_mem(data, size, &r) != R_OK) {
        return 0;
    }
    for (size_t i = 0; i < r.nents; i++) {
        uint8_t* out = NULL;
        size_t n = 0;
        if (rx_rpp_read(&r, &r.ents[i], &out, &n) == R_OK) {
            free(out);
        }
    }
    rx_rpp_close(&r);
    return 0;
}
