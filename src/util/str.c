/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file str.c
 * @brief r_str helpers and small C-string utilities.
 */
/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "util/util.h"

int rx_file_readable(const char* path) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    int ok = fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode);
    close(fd);
    return ok;
}

int rstr_dup(r_str* dst, const char* utf8, size_t n) {
    char* copy = malloc(n + 1);
    if (!copy) {
        RX_FATAL("out of memory");
    }
    if (n) {
        memcpy(copy, utf8, n);
    }
    copy[n] = '\0';
    dst->n = n;
    dst->utf8 = copy;
    return R_OK;
}

int rstr_cmp(const r_str* a, const r_str* b) {
    size_t n = a->n < b->n ? a->n : b->n;
    int c = memcmp(a->utf8, b->utf8, n);
    if (c != 0) {
        return c;
    }
    if (a->n < b->n) {
        return -1;
    }
    if (a->n > b->n) {
        return 1;
    }
    return 0;
}

void rval_set_str(rval* v, char* utf8, size_t n) {
    rx_rval_free(v);
    v->t = RX_T_C;
    v->u.c.utf8 = utf8;
    v->u.c.n = n;
}

int rx_strcasecmp(const char* a, const char* b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) {
            return ca - cb;
        }
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

int rx_strncasecmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb || ca == 0) {
            return ca - cb;
        }
    }
    return 0;
}

void rx_strtoupper(char* s) {
    for (; *s; s++) {
        *s = (char)toupper((unsigned char)*s);
    }
}

int rx_file_find(char* path) {
    if (access(path, F_OK) == 0) {
        return 1;
    }
    char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!*base) {
        return 0;
    }
    char keep = *base;
    *base = '\0';
    DIR* d = opendir(*path ? path : ".");
    *base = keep;
    if (!d) {
        return 0;
    }
    char asked[256], best[256] = "";
    size_t n = strlen(base);
    if (n >= sizeof(asked)) {
        closedir(d);
        return 0;
    }
    memcpy(asked, base, n + 1);
    for (struct dirent* e; (e = readdir(d)) != NULL;) {
        if (rx_strcasecmp(e->d_name, asked) != 0 || (best[0] && strcmp(e->d_name, best) > 0)) {
            continue;
        }
        struct stat st;
        memcpy(base, e->d_name, n); /* the same length */
        if (stat(path, &st) == 0 && !S_ISDIR(st.st_mode)) {
            memcpy(best, base, n + 1);
        }
    }
    closedir(d);
    memcpy(base, best[0] ? best : asked, n);
    return best[0] != '\0';
}

char* rx_strdup(const char* s) {
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s);
    char* copy = malloc(n + 1);
    if (!copy) {
        RX_FATAL("out of memory");
    }
    memcpy(copy, s, n + 1);
    return copy;
}

char* rx_memdup0(const char* s, size_t n) {
    if (!s) {
        return NULL;
    }
    char* copy = malloc(n + 1);
    if (!copy) {
        RX_FATAL("out of memory");
    }
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

int rx_mkdtemp(char* tmpl) {
    size_t n = strlen(tmpl);
    if (n < 6 || strcmp(tmpl + n - 6, "XXXXXX") != 0) {
        return -1;
    }
    static unsigned counter = 0;
    for (unsigned i = 0; i < 10000; i++) {
        snprintf(tmpl + n - 6, 7, "%05u%u", (unsigned)(getpid() % 100000),
                 (unsigned)(counter++ % 10));
        if (mkdir(tmpl, 0700) == 0) {
            return 0;
        }
    }
    return -1;
}

int rx_mkstemp(char* tmpl) {
    size_t n = strlen(tmpl);
    if (n < 6 || strcmp(tmpl + n - 6, "XXXXXX") != 0) {
        return -1;
    }
    static unsigned counter = 0;
    for (unsigned i = 0; i < 10000; i++) {
        snprintf(tmpl + n - 6, 7, "%05u%u", (unsigned)(getpid() % 100000),
                 (unsigned)(counter++ % 10));
        int fd = open(tmpl, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd >= 0) {
            return fd;
        }
    }
    return -1;
}

int rx_ftruncate(int fd, long len) {
    return ftruncate(fd, (off_t)len);
}

int rx_unlink(const char* path) {
    return unlink(path);
}

/* FoxPro-style wildcard match for LIKE/EXCEPT patterns: * and ? (M5) */
int rx_wildmatch(const char* pat, const char* str) {
    const char *p = pat, *s = str;
    const char *star = NULL, *ss = NULL;
    while (*s) {
        if (*p == '?' || toupper((unsigned char)*p) == toupper((unsigned char)*s)) {
            p++;
            s++;
        } else if (*p == '*') {
            star = p++;
            ss = s;
        } else if (star) {
            p = star + 1;
            s = ++ss;
        } else {
            return 0;
        }
    }
    while (*p == '*') {
        p++;
    }
    return *p == '\0';
}
