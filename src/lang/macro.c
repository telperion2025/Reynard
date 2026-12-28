/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file macro.c
 * @brief Textual macro substitution, &var (spec §7.2, depth <= 16). A
 *        statement that holds a macro is expanded, lexed and parsed again each
 *        time it runs. For a block (IF, FOR, DO CASE ...) only its own
 *        condition lines are expanded; the statements inside follow when they
 *        run themselves, so they see the values of that moment.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "lang/lang.h"
#include "util/util.h"

/* End of the logical line starting at i: past its newline, with ; joining
   lines. A quote that is still open ends with the line. */
static size_t line_end(const char* s, size_t i, size_t n) {
    char q = 0, last = 0;
    for (; i < n; i++) {
        char c = s[i];
        if (c == '\n') {
            if (last != ';') {
                return i + 1;
            }
            last = q = 0;
        } else if (q) {
            q = c == q ? 0 : q;
            last = c;
        } else if (c == '&' && i + 1 < n && s[i + 1] == '&') {
            while (i + 1 < n && s[i + 1] != '\n') {
                i++;
            }
        } else if (!isspace((unsigned char)c)) {
            q = c == '"' || c == '\'' ? c : 0;
            last = c;
        }
    }
    return n;
}

/* is the word at *i equal to w? steps over it when it is */
static int take_word(const char* s, size_t n, size_t* i, const char* w) {
    size_t a = *i, l = strlen(w);
    while (a < n && isspace((unsigned char)s[a])) {
        a++;
    }
    if (a + l > n || strncasecmp(s + a, w, l) != 0 ||
        (a + l < n && (isalnum((unsigned char)s[a + l]) || s[a + l] == '_'))) {
        return 0;
    }
    *i = a + l;
    return 1;
}

typedef struct {
    int kind;  /* statement kind the text belongs to; ST_EMPTY = all of it */
    int depth; /* open blocks of that kind */
    int first; /* no line seen yet */
} scan;

/* does this line belong to the statement itself rather than its body? */
static int own_line(scan* sc, const char* s, size_t i, size_t e) {
    int first = sc->first;
    sc->first = 0;
    switch (sc->kind) {
    case ST_IF:
        if (take_word(s, e, &i, "IF")) {
            return ++sc->depth == 1;
        }
        if (take_word(s, e, &i, "ENDIF")) {
            sc->depth--;
            return 0;
        }
        return sc->depth == 1 && take_word(s, e, &i, "ELSEIF");
    case ST_CASE:
        if (take_word(s, e, &i, "DO")) {
            sc->depth += take_word(s, e, &i, "CASE");
            return 0;
        }
        if (take_word(s, e, &i, "ENDCASE")) {
            sc->depth--;
            return 0;
        }
        return sc->depth == 1 && take_word(s, e, &i, "CASE");
    case ST_WHILE:
    case ST_FOR:
    case ST_SCAN:
        return first;
    case ST_PROC:
        return 0;
    default:
        return 1;
    }
}

static int name_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

/* length of the variable name after an &, with an optional m. in front */
static size_t name_len(const char* s, size_t n) {
    size_t j = n > 2 && (s[0] == 'm' || s[0] == 'M') && s[1] == '.' && name_start(s[2]) ? 2 : 0;
    while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) {
        j++;
    }
    return j;
}

/* expand one logical line into out (NULL: only look); returns the number of
   macros, or -1 with err set */
static int expand_line(rx_ctx* ctx, const char* s, size_t n, strbuf* out, r_err* err) {
    int found = 0;
    char q = 0;
    for (size_t i = 0; i < n;) {
        char c = s[i];
        if (q) {
            q = c == q ? 0 : q; /* a doubled quote closes and opens again */
        } else if (c == '"' || c == '\'') {
            q = c;
        } else if (c == '&' && i + 1 < n && s[i + 1] == '&') {
            while (i < n && s[i] != '\n') {
                if (out) {
                    sb_putc(out, s[i]);
                }
                i++;
            }
            continue;
        } else if (c == '&' && i + 1 < n && name_start(s[i + 1])) {
            found++;
            size_t l = name_len(s + i + 1, n - i - 1);
            if (out) {
                char name[128];
                snprintf(name, sizeof(name), "%.*s", (int)(l < 127 ? l : 127), s + i + 1);
                rx_memvar* mv = rx_memvar_lookup(ctx, name);
                if (!mv || mv->is_array || mv->val.t != RX_T_C || !mv->val.u.c.utf8) {
                    err->code = R_ERR_VAR;
                    snprintf(err->msg, sizeof(err->msg), "Variable not found: %s", name);
                    return -1;
                }
                sb_puts(out, mv->val.u.c.utf8);
            }
            i += 1 + l;
            if (i < n && s[i] == '.') {
                i++; /* a period ends the name: &dir..dbf, &tbl.->name */
            }
            continue;
        }
        if (out) {
            sb_putc(out, c);
        }
        i++;
    }
    return found;
}

int rx_macro_present(const char* src, int kind) {
    if (!strchr(src, '&')) {
        return 0;
    }
    scan sc = {kind, 0, 1};
    size_t n = strlen(src);
    for (size_t i = 0; i < n;) {
        size_t e = line_end(src, i, n);
        if (own_line(&sc, src, i, e) && expand_line(NULL, src + i, e - i, NULL, NULL) > 0) {
            return 1;
        }
        i = e;
    }
    return 0;
}

char* rx_macro_expand(rx_ctx* ctx, const char* src, int kind, r_err* err) {
    char* cur = rx_strdup(src);
    for (int pass = 0; rx_macro_present(cur, kind); pass++) {
        if (pass >= 16) {
            err->code = R_ERR_MACRO_DEPTH;
            snprintf(err->msg, sizeof(err->msg), "Macro expansion depth limit (16)");
            free(cur);
            return NULL;
        }
        strbuf out;
        sb_init(&out);
        scan sc = {kind, 0, 1};
        size_t n = strlen(cur);
        for (size_t i = 0; i < n;) {
            size_t e = line_end(cur, i, n);
            if (own_line(&sc, cur, i, e)) {
                if (expand_line(ctx, cur + i, e - i, &out, err) < 0) {
                    sb_free(&out);
                    free(cur);
                    return NULL;
                }
            } else {
                for (size_t k = i; k < e; k++) {
                    sb_putc(&out, cur[k]);
                }
            }
            i = e;
        }
        free(cur);
        cur = out.buf ? out.buf : rx_strdup("");
    }
    return cur;
}
