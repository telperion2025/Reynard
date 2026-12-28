/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file fuzz_util.h
 * @brief Shared parts of the fuzz targets: a scratch directory, the fixtures
 *        damaged files are paired with, and a pass over a whole table.
 */
#ifndef REYNARD_FUZZ_UTIL_H
#define REYNARD_FUZZ_UTIL_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "reynard/dbf.h"
#include "reynard/status.h"
#include "util/util.h"

/** The scratch directory of this process, created on first use. */
static inline const char* fz_dir(void) {
    static char dir[] = "/tmp/rx-fuzz-XXXXXX";
    static int made = 0;
    if (!made) {
        if (!mkdtemp(dir)) {
            perror("mkdtemp");
            abort();
        }
        made = 1;
    }
    return dir;
}

static inline void fz_path(char* out, size_t outsz, const char* name) {
    snprintf(out, outsz, "%s/%s", fz_dir(), name);
}

static inline void fz_write(const char* name, const void* data, size_t n) {
    char path[300];
    fz_path(path, sizeof(path), name);
    FILE* f = fopen(path, "wb");
    if (!f || fwrite(data, 1, n, f) != n || fclose(f) != 0) {
        perror(path);
        abort();
    }
}

static inline void fz_remove(const char* name) {
    char path[300];
    fz_path(path, sizeof(path), name);
    unlink(path);
}

/** A file of testdata/gen (RX_FIXTURES is set by the build), read once. */
typedef struct fz_blob {
    uint8_t* data;
    size_t n;
} fz_blob;

static inline fz_blob fz_fixture(const char* name) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", RX_FIXTURES, name);
    fz_blob b = {malloc(1 << 20), 0};
    FILE* f = fopen(path, "rb");
    if (!f || !b.data) {
        perror(path);
        abort();
    }
    b.n = fread(b.data, 1, 1 << 20, f);
    fclose(f);
    return b;
}

/** Read up to 64 records in the current order, every field of each. */
static inline void fz_walk(rx_dbf* dbf) {
    size_t nf = 0;
    int eof = 0;
    rx_dbf_field_count(dbf, &nf);
    rx_dbf_goto(dbf, 1);
    for (int i = 0; i < 64 && rx_dbf_eof(dbf, &eof) == R_OK && !eof; i++) {
        for (size_t f = 0; f < nf; f++) {
            rval v;
            rx_rval_undef(&v);
            if (rx_dbf_get(dbf, f, &v) == R_OK) {
                rx_rval_free(&v);
            }
        }
        if (rx_dbf_skip(dbf, 1) != R_OK) {
            break;
        }
    }
}

#endif /* REYNARD_FUZZ_UTIL_H */
