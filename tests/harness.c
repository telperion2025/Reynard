/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2025 The Reynard contributors */
/**
 * @file harness.c
 * @brief Purpose-built test harness (spec §12).
 *   reynard-harness selftest
 *       term_script backend self-test: replay events, blit a known grid,
 *       dump cells, compare; plus mouse protocol decoder checks (M0 gate).
 *   reynard-harness conformance <dir> <reynard-bin> <fixtures-dir> <work-root>
 *       runs each tests/conformance case (.prg) in -t mode inside a fresh sandbox
 *       workdir with fixtures copied in, then diffs stdout against
 *       <case>.expected and stderr against <case>.expected.err (error
 *       cases require exit code 1).
 */
/* sanitizer builds are exempt from time and memory budgets. The two tests
   must not share a line: GCC before 14 has no __has_feature and rejects the
   call even behind defined(). */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__)
#define HARNESS_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define HARNESS_SANITIZED 1
#endif
#endif

#define _POSIX_C_SOURCE 200809L

/* POSIX system headers come before project headers here: <unistd.h>
   defines R_OK for access(2), and reynard/status.h must own R_OK (=0). */
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lang/lang.h"
#include "reynard/dbf.h"
#include "term/mouse.h"
#include "term/term_if.h"
#include "ui/ui.h"
#include "util/scrfmt.h"
#include "util/util.h"

static int failures = 0;

static void rm_rf(const char* path);

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

/* ---------------- selftest ---------------- */

static int pairs_seen = 0;

static void count_pair(int idx, uint8_t fg, uint8_t bg) {
    (void)idx;
    (void)fg;
    (void)bg;
    pairs_seen++;
}

static int write_file(const char* path, const char* content) {
    FILE* f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fputs(content, f);
    fclose(f);
    return 0;
}

static char* read_file(const char* path, size_t* n) {
    FILE* f = fopen(path, "r");
    if (!f) {
        return NULL;
    }
    strbuf sb;
    sb_init(&sb);
    char buf[4096];
    size_t k;
    while ((k = fread(buf, 1, sizeof(buf), f)) > 0) {
        sb_put(&sb, buf, k);
    }
    fclose(f);
    if (!sb.buf) {
        sb_putc(&sb, '\0');
        sb.len = 0;
    }
    *n = sb.len;
    return sb.buf;
}

static int selftest_term(void) {
    char dir[] = "/tmp/rx-selftest-XXXXXX";
    if (rx_mkdtemp(dir) != 0) {
        perror("mkdtemp");
        return 1;
    }
    char evpath[300], dumppath[300];
    snprintf(evpath, sizeof(evpath), "%s/t.events", dir);
    snprintf(dumppath, sizeof(dumppath), "%s/t.dump", dir);
    write_file(evpath, "# comment line\n"
                       "key a\n"
                       "key enter\n"
                       "key f5\n"
                       "key ctrl-a\n"
                       "text hi\n"
                       "mouse press 3 4 1\n"
                       "mouse release 3 4 1\n"
                       "mouse wheelup 0 0 0\n"
                       "resize 40 10\n"
                       "eof\n");
    setenv("RX_EVENTS", evpath, 1);
    setenv("RX_DUMP", dumppath, 1);

    const term_backend* tb = rx_term_script();
    CHECK(tb != NULL, "script backend exists");
    CHECK(tb->init() == R_OK, "script init");

    revent ev;
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_KEY && ev.u.k.cp == 'a', "key a");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_KEY && ev.u.k.sym == RXK_ENTER, "enter");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_KEY && ev.u.k.sym == RXK_F5, "f5");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_KEY && ev.u.k.sym == RXK_CTL('A'), "ctrl-a");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_KEY && ev.u.k.cp == 'h', "text h");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_KEY && ev.u.k.cp == 'i', "text i");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_MOUSE && ev.u.m.kind == RM_PRESS &&
              ev.u.m.x == 3 && ev.u.m.y == 4 && ev.u.m.button == 1,
          "mouse press");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_MOUSE && ev.u.m.kind == RM_RELEASE, "release");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_MOUSE && ev.u.m.kind == RM_WHEEL_UP, "wheel");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_RESIZE && ev.u.m.x == 40 && ev.u.m.y == 10,
          "resize");
    CHECK(tb->poll(&ev, 0) == R_OK && ev.kind == EV_EOF, "eof");

    /* blit a known 4x2 grid */
    rcell cells[8];
    memset(cells, 0, sizeof(cells));
    cells[0].ch = 'R';
    cells[1].ch = 'e';
    cells[2].ch = 'y';
    cells[3].ch = '!';
    cells[4].ch = 'f';
    cells[5].ch = 'o';
    cells[6].ch = 'x';
    cells[7].ch = 0; /* renders as space */
    CHECK(tb->blit(cells, 4, 2, NULL, 0) == R_OK, "blit");
    CHECK(rx_term_script_blit_count() == 1, "blit counted");

    CHECK(tb->palette(count_pair) == R_OK, "palette callback");
    CHECK(pairs_seen == 256, "palette has 256 slots (16 fg x 16 bg)");

    tb->shutdown();
    size_t n;
    char* dump = read_file(dumppath, &n);
    CHECK(dump != NULL, "dump written");
    if (dump) {
        CHECK(strcmp(dump, "Rey!\nfox\n") == 0, "dump content matches grid");
        free(dump);
    }
    unsetenv("RX_EVENTS");
    unsetenv("RX_DUMP");
    rm_rf(dir);
    return failures;
}

/* reynard.cfg: what is kept, what is turned into commands, what is reported */
static void selftest_cfg(void) {
    char path[] = "/tmp/rx-cfg-XXXXXX";
    int fd = rx_mkstemp(path);
    static const char text[] = "# a comment\nHISTORY = 25\nMOUSE = sgr\nUTF8 = off\n"
                               "SET EXACT ON\nCENTURY = ON\nDECIMALS = 4\nnonsense\nUTF8 = maybe\n";
    CHECK(fd >= 0 && write(fd, text, sizeof(text) - 1) == (ssize_t)sizeof(text) - 1, "write cfg");
    close(fd);
    rx_cfg cfg;
    CHECK(rx_cfg_load(&cfg, path) == R_OK, "load cfg");
    unlink(path);
    CHECK(cfg.history == 25 && strcmp(cfg.mouse, "sgr") == 0 && cfg.utf8 == 0, "cfg values");
    CHECK(cfg.n_warnings == 2, "cfg reports the two bad lines");
    static const char* const want[] = {"SET EXACT ON", "SET CENTURY ON", "SET DECIMALS TO 4"};
    CHECK(cfg.n_set == 3, "cfg keeps the SET lines");
    for (size_t i = 0; i < cfg.n_set && i < 3; i++) {
        char* cmd = rx_cfg_command(cfg.set_lines[i]);
        CHECK(strcmp(cmd, want[i]) == 0, want[i]);
        free(cmd);
    }
    rx_cfg_free(&cfg);
    CHECK(rx_ui_color_scheme(3, "W+/B, N/W") == R_OK, "color scheme");
    CHECK(rx_ui_color_scheme(3, "W+/B, X/W") == R_ERR_SYNTAX, "unknown color");
    CHECK(rx_ui_color_scheme(99, "W/B") == R_ERR_RANGE, "unknown scheme");
    CHECK(rx_term_configure("1002", -1) == R_OK && strstr(rx_term_mouse_seq(1), "?1002h") &&
              !strstr(rx_term_mouse_seq(1), "?1006h"),
          "--mouse=1002 asks for that protocol only");
    CHECK(rx_term_configure("nope", -1) == R_ERR_RANGE, "unknown mouse protocol");
    rx_term_configure("auto", -1);
}

static int selftest_mouse(void) {
    /* SGR 1006 press: ESC [ < 0 ; 11 ; 6 M  -> button 1 at (10,5) */
    const uint8_t sgr_press[] = {0x1B, '[', '<', '0', ';', '1', '1', ';', '6', 'M'};
    rmouse m;
    size_t used = 0;
    CHECK(mouse_decode(sgr_press, sizeof(sgr_press), &m, &used) == 1, "sgr press decodes");
    CHECK(used == sizeof(sgr_press) && m.kind == RM_PRESS && m.button == 1 && m.x == 10 && m.y == 5,
          "sgr press fields");
    /* SGR release: ... m */
    const uint8_t sgr_rel[] = {0x1B, '[', '<', '0', ';', '1', '1', ';', '6', 'm'};
    CHECK(mouse_decode(sgr_rel, sizeof(sgr_rel), &m, &used) == 1 && m.kind == RM_RELEASE,
          "sgr release");
    /* SGR wheel up: button 64 */
    const uint8_t sgr_wheel[] = {0x1B, '[', '<', '6', '4', ';', '1', ';', '1', 'M'};
    CHECK(mouse_decode(sgr_wheel, sizeof(sgr_wheel), &m, &used) == 1 && m.kind == RM_WHEEL_UP,
          "sgr wheel up");
    /* legacy 1000: ESC [ M C! 4  -> b=67-32=35? use b=32(' ')+0 -> button1, x=33+32... */
    const uint8_t legacy[] = {
        0x1B, '[', 'M', (uint8_t)(' ' + 0), (uint8_t)(' ' + 10), (uint8_t)(' ' + 5)};
    CHECK(mouse_decode(legacy, sizeof(legacy), &m, &used) == 1 && used == 6 && m.kind == RM_PRESS &&
              m.button == 1 && m.x == 9 && m.y == 4,
          "legacy 1000 decodes");
    /* urxvt 1015: ESC [ 32 ; 11 ; 6 M; ESC [ 1 ; 5 A is Ctrl+Up, not a mouse */
    const uint8_t urxvt[] = {0x1B, '[', '3', '2', ';', '1', '1', ';', '6', 'M'};
    CHECK(mouse_decode(urxvt, sizeof(urxvt), &m, &used) == 1 && m.kind == RM_PRESS && m.x == 10 &&
              m.y == 5,
          "urxvt 1015 decodes");
    const uint8_t ctrl_up[] = {0x1B, '[', '1', ';', '5', 'A'};
    CHECK(mouse_decode(ctrl_up, sizeof(ctrl_up), &m, &used) == -1, "a key is not a mouse event");
    /* SGR drag: motion (32) + button1 (0) -> b=32 */
    const uint8_t sgr_drag[] = {0x1B, '[', '<', '3', '2', ';', '1', '1', ';', '6', 'M'};
    CHECK(mouse_decode(sgr_drag, sizeof(sgr_drag), &m, &used) == 1 && m.kind == RM_DRAG &&
              m.button == 1 && m.x == 10 && m.y == 5,
          "sgr drag decodes");
    /* SGR hover: motion with no button -> b=35 */
    const uint8_t sgr_move[] = {0x1B, '[', '<', '3', '5', ';', '1', ';', '1', 'M'};
    CHECK(mouse_decode(sgr_move, sizeof(sgr_move), &m, &used) == 1 && m.kind == RM_MOVE &&
              m.button == 0,
          "sgr hover decodes");
    /* legacy 1002/1003 drag: b = 32|0 -> byte 64 ('@') */
    const uint8_t legacy_drag[] = {
        0x1B, '[', 'M', (uint8_t)('@'), (uint8_t)(' ' + 10), (uint8_t)(' ' + 5)};
    CHECK(mouse_decode(legacy_drag, sizeof(legacy_drag), &m, &used) == 1 && used == 6 &&
              m.kind == RM_DRAG && m.button == 1 && m.x == 9 && m.y == 4,
          "legacy drag decodes");
    /* legacy X10 release: b = 3 -> byte 35 ('#') */
    const uint8_t legacy_rel[] = {
        0x1B, '[', 'M', (uint8_t)('#'), (uint8_t)(' ' + 10), (uint8_t)(' ' + 5)};
    CHECK(mouse_decode(legacy_rel, sizeof(legacy_rel), &m, &used) == 1 && m.kind == RM_RELEASE,
          "legacy release decodes");
    /* incomplete: needs more bytes */
    const uint8_t part[] = {0x1B, '[', '<', '0', ';'};
    CHECK(mouse_decode(part, sizeof(part), &m, &used) == 0, "incomplete returns 0");
    /* garbage */
    const uint8_t bad[] = {'x', 'y', 'z'};
    CHECK(mouse_decode(bad, sizeof(bad), &m, &used) == -1, "garbage rejected");
    return failures;
}

/* ---------------- conformance ---------------- */

static int cmp_files(const char* a, const char* b, char* diffbuf, size_t diffsz) {
    size_t na, nb;
    char* ca = read_file(a, &na);
    char* cb = read_file(b, &nb);
    if (!ca || !cb) {
        free(ca);
        free(cb);
        snprintf(diffbuf, diffsz, "cannot read files");
        return -1;
    }
    int eq = na == nb && memcmp(ca, cb, na) == 0;
    if (!eq) {
        snprintf(diffbuf, diffsz, "first difference at byte %zu (sizes %zu vs %zu)",
                 na < nb ? na : nb, na, nb);
    }
    free(ca);
    free(cb);
    return eq ? 0 : 1;
}

static void copy_file(const char* src, const char* dst) {
    FILE* in = fopen(src, "r");
    if (!in) {
        return;
    }
    FILE* out = fopen(dst, "w");
    if (!out) {
        fclose(in);
        return;
    }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        fwrite(buf, 1, n, out);
    }
    fclose(in);
    fclose(out);
}

static void rm_rf(const char* path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
                    continue;
                }
                char sub[1400];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                rm_rf(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static int filter_prg(const struct dirent* d) {
    size_t n = strlen(d->d_name);
    return n > 4 && strcmp(d->d_name + n - 4, ".prg") == 0;
}

static int conformance(const char* dir, const char* bin, const char* fixtures,
                       const char* workroot) {
    /* the child chdir()s into its sandbox, so the binary path must be absolute */
    char absbin[1200];
    if (bin[0] == '/') {
        snprintf(absbin, sizeof(absbin), "%s", bin);
    } else {
        char cwd[600];
        if (!getcwd(cwd, sizeof(cwd))) {
            perror("getcwd");
            return 1;
        }
        snprintf(absbin, sizeof(absbin), "%s/%s", cwd, bin);
    }
    bin = absbin;
    char absroot[1000];
    if (workroot[0] == '/') {
        snprintf(absroot, sizeof(absroot), "%s", workroot);
    } else {
        char cwd[600];
        if (!getcwd(cwd, sizeof(cwd))) {
            perror("getcwd");
            return 1;
        }
        snprintf(absroot, sizeof(absroot), "%s/%s", cwd, workroot);
    }
    mkdir(absroot, 0755); /* may exist */
    struct dirent** names = NULL;
    int n = scandir(dir, &names, filter_prg, NULL);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    /* sort by name */
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(names[i]->d_name, names[j]->d_name) > 0) {
                struct dirent* t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    /* Every case runs twice, each time with fresh files: from source, then
       from the compiled program (.rxp) the first run left. Both have to give
       the expected output. */
    char kept[1100];
    snprintf(kept, sizeof(kept), "%s/kept-%ld.rxp", absroot, (long)getpid());
    int ran = 0;
    for (int turn = 0; turn < 2 * n; turn++) {
        int i = turn / 2;
        int cached = turn % 2;
        if (cached && access(kept, F_OK) != 0) {
            free(names[i]); /* a syntax error leaves no compiled program */
            continue;
        }
        char base[1000], prg[1100], expected[1100], expectederr[1100];
        snprintf(base, sizeof(base), "%s/%s", dir, names[i]->d_name);
        base[strlen(base) - 4] = '\0';
        snprintf(prg, sizeof(prg), "%s.prg", base);
        snprintf(expected, sizeof(expected), "%s.expected", base);
        snprintf(expectederr, sizeof(expectederr), "%s.expected.err", base);
        char stdinf[1100];
        snprintf(stdinf, sizeof(stdinf), "%s.stdin", base);

        char wd[1100];
        snprintf(wd, sizeof(wd), "%s/case-XXXXXX", absroot);
        if (rx_mkdtemp(wd) != 0) {
            perror("mkdtemp");
            failures++;
            continue;
        }
        /* copy fixtures */
        struct dirent** fx = NULL;
        int nf = scandir(fixtures, &fx, NULL, alphasort);
        if (nf > 0) {
            for (int k = 0; k < nf; k++) {
                char s[1400], d[1400];
                snprintf(s, sizeof(s), "%s/%s", fixtures, fx[k]->d_name);
                snprintf(d, sizeof(d), "%s/%s", wd, fx[k]->d_name);
                struct stat st;
                if (fx[k]->d_name[0] != '.' && stat(s, &st) == 0 && S_ISREG(st.st_mode)) {
                    copy_file(s, d);
                }
                free(fx[k]);
            }
            free(fx);
        }

        /* copy the case into the sandbox under a stable name so error
           diagnostics ("of case.prg") are machine-independent */
        char caseprg[1200];
        snprintf(caseprg, sizeof(caseprg), "%s/case.prg", wd);
        copy_file(prg, caseprg);
        char rxp[1200];
        snprintf(rxp, sizeof(rxp), "%s/case.rxp", wd);
        if (cached) {
            copy_file(kept, rxp);
            unlink(kept);
        }
        /* per-case form siblings ship as case.scr / case.frm / case.rlb */
        static const char* exts3[5] = {"scr", "frm", "rlb", "rpj",
                                       "mpr"}; /* M9: project + menu siblings */
        for (int ei = 0; ei < 5; ei++) {
            char srcf[1200], dstf[1200];
            snprintf(srcf, sizeof(srcf), "%s.%s", base, exts3[ei]);
            if (access(srcf, F_OK) == 0) {
                snprintf(dstf, sizeof(dstf), "%s/case.%s", wd, exts3[ei]);
                copy_file(srcf, dstf);
            }
        }
        int has_stdin = access(stdinf, F_OK) == 0;
        if (has_stdin) {
            char stdind[1200];
            snprintf(stdind, sizeof(stdind), "%s/stdin.txt", wd);
            copy_file(stdinf, stdind);
        }
        char outp[1200], errp[1200];
        snprintf(outp, sizeof(outp), "%s/out.txt", wd);
        snprintf(errp, sizeof(errp), "%s/err.txt", wd);
        pid_t pid = fork();
        if (pid == 0) {
            if (chdir(wd) != 0) {
                _exit(99);
            }
            setenv("HOME", wd, 1); /* isolate the .RXP fallback cache */
            if (has_stdin) {
                FILE* fi = freopen("stdin.txt", "r", stdin);
                (void)fi;
            }
            FILE* fe = freopen(errp, "w", stderr);
            (void)fe;
            execl(bin, "reynard", "-t", "-o", "out.txt", "case.prg", (char*)NULL);
            _exit(127);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        int exitcode = WIFEXITED(status) ? WEXITSTATUS(status) : 128;

        ran++;
        int err_case = access(expectederr, F_OK) == 0;
        char diff[300] = "";
        int bad = 0;
        if (err_case) {
            if (exitcode == 0) {
                snprintf(diff, sizeof(diff), "expected failure but exit code 0");
                bad = 1;
            }
            int r = cmp_files(errp, expectederr, diff, sizeof(diff));
            if (r != 0) {
                bad = 1;
            }
        } else {
            if (exitcode != 0) {
                size_t ne;
                char* e = read_file(errp, &ne);
                snprintf(diff, sizeof(diff), "exit code %d; stderr: %s", exitcode,
                         e ? e : "(none)");
                free(e);
                bad = 1;
            }
            if (!bad) {
                int r = cmp_files(outp, expected, diff, sizeof(diff));
                if (r != 0) {
                    bad = 1;
                }
            }
        }
        if (bad) {
            printf("FAIL %s%s: %s\n", names[i]->d_name, cached ? " (compiled)" : "", diff);
            failures++;
        } else {
            printf("PASS %s%s\n", names[i]->d_name, cached ? " (compiled)" : "");
        }
        if (!cached && access(rxp, F_OK) == 0) {
            copy_file(rxp, kept);
        }
        rm_rf(wd);
        if (cached) {
            free(names[i]);
        }
    }
    free(names);
    printf("conformance: %d cases, %d failures\n", ran, failures);
    return failures ? 1 : 0;
}

/* ---------------- roundtrip (M2 gate: byte-identical read/write) ---------------- */

static int filter_dbf(const struct dirent* d) {
    size_t n = strlen(d->d_name);
    return n > 4 && strcmp(d->d_name + n - 4, ".dbf") == 0;
}

/* read the raw 32-byte header of a dbf file */
static int read_hdr32(const char* path, uint8_t hdr[32]) {
    FILE* f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    size_t n = fread(hdr, 1, 32, f);
    fclose(f);
    return n == 32 ? 0 : -1;
}

static int roundtrip(const char* fixtures, const char* workroot) {
    rx_data_session(1, 0x01); /* frozen header date: byte-identical output */
    char absroot[1000];
    if (workroot[0] == '/') {
        snprintf(absroot, sizeof(absroot), "%s", workroot);
    } else {
        char cwd[600];
        if (!getcwd(cwd, sizeof(cwd))) {
            perror("getcwd");
            return 1;
        }
        snprintf(absroot, sizeof(absroot), "%s/%s", cwd, workroot);
    }
    mkdir(absroot, 0755);
    struct dirent** names = NULL;
    int n = scandir(fixtures, &names, filter_dbf, alphasort);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    int ran = 0;
    for (int i = 0; i < n; i++) {
        char src[1400], dst[1400];
        snprintf(src, sizeof(src), "%s/%s", fixtures, names[i]->d_name);
        snprintf(dst, sizeof(dst), "%s/rt-%s", absroot, names[i]->d_name);
        unlink(dst);
        ran++;
        uint8_t hdr[32];
        if (read_hdr32(src, hdr) != 0) {
            printf("FAIL %s: cannot read header\n", names[i]->d_name);
            failures++;
            free(names[i]);
            continue;
        }
        uint8_t version = hdr[0], mark = hdr[29];
        /* Visual FoxPro stores a two-digit year, older versions year - 1900 */
        int vfp = version >= 0x30 && version <= 0x32;
        int yy = (vfp && hdr[1] < 80 ? 2000 : 1900) + hdr[1], mm = hdr[2], dd = hdr[3];
        rx_dbf* in = NULL;
        int rc = rx_dbf_open(src, RD_READONLY, &in);
        if (rc != R_OK) {
            printf("FAIL %s: open %d\n", names[i]->d_name, rc);
            failures++;
            free(names[i]);
            continue;
        }
        size_t nf;
        rx_dbf_field_count(in, &nf);
        rx_fielddef* defs = calloc(nf, sizeof(rx_fielddef));
        for (size_t k = 0; k < nf; k++) {
            rx_dbf_field_def(in, k, &defs[k]);
        }
        rx_dbf* out = NULL;
        rc = rx_dbf_create_full(dst, defs, nf, version, mark, yy, mm, dd, &out);
        free(defs);
        if (rc != R_OK) {
            printf("FAIL %s: create %d\n", names[i]->d_name, rc);
            failures++;
            rx_dbf_close(in);
            free(names[i]);
            continue;
        }
        uint32_t nrec;
        rx_dbf_recount(in, &nrec);
        uint16_t rsz;
        rx_dbf_recsize(in, &rsz);
        uint8_t* raw = malloc(rsz);
        for (uint32_t r = 1; r <= nrec; r++) {
            rc = rx_dbf_read_raw(in, r, raw);
            if (rc != R_OK) {
                break;
            }
            uint32_t nr;
            rc = rx_dbf_append(out, &nr);
            if (rc != R_OK) {
                break;
            }
            rc = rx_dbf_put_raw(out, raw);
            if (rc != R_OK) {
                break;
            }
            rc = rx_flush(out);
            if (rc != R_OK) {
                break;
            }
        }
        free(raw);
        rx_dbf_close(in);
        rx_dbf_close(out);
        if (rc != R_OK) {
            printf("FAIL %s: copy rc=%d\n", names[i]->d_name, rc);
            failures++;
            free(names[i]);
            continue;
        }
        /* byte-identical check */
        size_t na, nb;
        char* ca = read_file(src, &na);
        char* cb = read_file(dst, &nb);
        int eq = ca && cb && na == nb && memcmp(ca, cb, na) == 0;
        free(ca);
        free(cb);
        /* determinism: write the same content again, must be identical */
        char dst2[1400];
        snprintf(dst2, sizeof(dst2), "%s/rt2-%s", absroot, names[i]->d_name);
        unlink(dst2);
        rx_dbf* in2 = NULL;
        rx_dbf_open(src, RD_READONLY, &in2);
        size_t nf2;
        rx_dbf_field_count(in2, &nf2);
        rx_fielddef* defs2 = calloc(nf2, sizeof(rx_fielddef));
        for (size_t k = 0; k < nf2; k++) {
            rx_dbf_field_def(in2, k, &defs2[k]);
        }
        rx_dbf* out2 = NULL;
        rx_dbf_create_full(dst2, defs2, nf2, version, mark, yy, mm, dd, &out2);
        free(defs2);
        uint32_t nrec2;
        rx_dbf_recount(in2, &nrec2);
        uint8_t* raw2 = malloc(rsz);
        for (uint32_t r = 1; r <= nrec2; r++) {
            rx_dbf_read_raw(in2, r, raw2);
            uint32_t nr;
            rx_dbf_append(out2, &nr);
            rx_dbf_put_raw(out2, raw2);
            rx_flush(out2);
        }
        free(raw2);
        rx_dbf_close(in2);
        rx_dbf_close(out2);
        size_t nc;
        char* cc = read_file(dst, &na);
        char* cd = read_file(dst2, &nc);
        int det = cc && cd && na == nc && memcmp(cc, cd, na) == 0;
        free(cc);
        free(cd);
        if (eq && det) {
            printf("PASS %s (byte-identical, deterministic)\n", names[i]->d_name);
        } else {
            printf("FAIL %s: byte-identical=%d deterministic=%d\n", names[i]->d_name, eq, det);
            failures++;
        }
        free(names[i]);
    }
    free(names);

    /* memo round trip through the public API: create FPT dbf, write memos,
       reopen, compare text; write twice and require byte-identical files */
    char wd[1100];
    snprintf(wd, sizeof(wd), "%s/rt-memo-XXXXXX", absroot);
    if (rx_mkdtemp(wd) == 0) {
        ran++;
        char p1[1200], p2[1200];
        snprintf(p1, sizeof(p1), "%s/m1.dbf", wd);
        snprintf(p2, sizeof(p2), "%s/m2.dbf", wd);
        rx_fielddef mf[2] = {{"ID", RFT_N, 4, 0, 0}, {"NOTES", RFT_M, 10, 0, 0}};
        const char* texts[3] = {"alpha memo",
                                "a much longer memo payload that spans "
                                "multiple 64-byte FPT blocks for sure........"
                                "..............................................",
                                ""};
        int ok = 1;
        for (int pass = 0; pass < 2 && ok; pass++) {
            const char* pp = pass == 0 ? p1 : p2;
            rx_dbf* d = NULL;
            int rc = rx_dbf_create(pp, mf, 2, &d);
            if (rc != R_OK) {
                ok = 0;
                break;
            }
            for (int i = 0; i < 3; i++) {
                uint32_t nr;
                rx_dbf_append(d, &nr);
                rval v;
                rx_rval_undef(&v);
                char num[16];
                snprintf(num, sizeof(num), "%d", i + 1);
                rval_set_str(&v, rx_strdup(num), strlen(num));
                rx_dbf_put(d, 0, &v);
                rx_rval_free(&v);
                rx_rval_undef(&v);
                rval_set_str(&v, rx_strdup(texts[i]), strlen(texts[i]));
                rx_dbf_put(d, 1, &v);
                rx_rval_free(&v);
                rx_flush(d);
            }
            rx_dbf_close(d);
        }
        if (ok) {
            /* reopen p1 and verify memo text */
            rx_dbf* d = NULL;
            if (rx_dbf_open(p1, RD_READONLY, &d) == R_OK) {
                for (int i = 0; i < 3; i++) {
                    rx_dbf_goto(d, (uint32_t)(i + 1));
                    rval v;
                    rx_rval_undef(&v);
                    if (rx_dbf_get(d, 1, &v) == R_OK) {
                        const char* s = "";
                        size_t sn = 0;
                        if (v.t == RX_T_M && v.u.memo.loaded) {
                            s = v.u.memo.loaded->utf8 ? v.u.memo.loaded->utf8 : "";
                            sn = v.u.memo.loaded->n;
                        }
                        if (sn != strlen(texts[i]) || memcmp(s, texts[i], sn) != 0) {
                            ok = 0;
                        }
                        rx_rval_free(&v);
                    } else {
                        ok = 0;
                    }
                }
                rx_dbf_close(d);
            } else {
                ok = 0;
            }
        }
        if (ok) {
            /* byte-identical determinism of dbf + fpt */
            char f1[1200], f2[1200];
            snprintf(f1, sizeof(f1), "%s/m1.FPT", wd);
            snprintf(f2, sizeof(f2), "%s/m2.FPT", wd);
            size_t n1, n2, n3, n4;
            char* b1 = read_file(p1, &n1);
            char* b2 = read_file(p2, &n2);
            char* g1 = read_file(f1, &n3);
            char* g2 = read_file(f2, &n4);
            /* fpt may be created with uppercase ext; find it */
            if (!g1) {
                snprintf(f1, sizeof(f1), "%s/m1.fpt", wd);
                g1 = read_file(f1, &n3);
            }
            if (!g2) {
                snprintf(f2, sizeof(f2), "%s/m2.fpt", wd);
                g2 = read_file(f2, &n4);
            }
            if (!b1 || !b2 || n1 != n2 || memcmp(b1, b2, n1) != 0 || !g1 || !g2 || n3 != n4 ||
                memcmp(g1, g2, n3) != 0) {
                ok = 0;
            }
            free(b1);
            free(b2);
            free(g1);
            free(g2);
        }
        if (ok) {
            printf("PASS memo-fpt (text round-trip, byte-identical)\n");
        } else {
            printf("FAIL memo-fpt\n");
            failures++;
        }
        rm_rf(wd);
    }

    /* delete/pack round trip: copy people.dbf, delete rec 2, pack, verify */
    {
        char src[1400], dst[1400];
        snprintf(src, sizeof(src), "%s/people.dbf", fixtures);
        snprintf(dst, sizeof(dst), "%s/rt-pack.dbf", absroot);
        struct stat st;
        if (stat(src, &st) == 0) {
            ran++;
            copy_file(src, dst);
            rx_dbf* d = NULL;
            int ok = 1;
            if (rx_dbf_open(dst, RD_EXCLUSIVE, &d) == R_OK) {
                if (rx_dbf_goto(d, 2) != R_OK || rx_dbf_set_deleted(d, 1) != R_OK ||
                    rx_dbf_pack(d) != R_OK) {
                    ok = 0;
                }
                uint32_t n;
                rx_dbf_recount(d, &n);
                if (n != 3) { /* people.dbf has Dave deleted already: 5 - Bob - Dave */
                    ok = 0;
                }
                rx_dbf_close(d);
            } else {
                ok = 0;
            }
            if (ok && rx_dbf_open(dst, RD_READONLY, &d) == R_OK) {
                rval v;
                rx_rval_undef(&v);
                rx_dbf_goto(d, 2);
                if (rx_dbf_get(d, 0, &v) == R_OK) {
                    const char* s = v.t == RX_T_C ? v.u.c.utf8 : "";
                    if (strncmp(s, "Bob", 3) == 0) {
                        ok = 0; /* Bob must be gone */
                    }
                    rx_rval_free(&v);
                }
                rx_dbf_goto(d, 2);
                rx_rval_undef(&v);
                if (rx_dbf_get(d, 0, &v) == R_OK) {
                    const char* s = v.t == RX_T_C ? v.u.c.utf8 : "";
                    if (strncmp(s, "Carol", 5) != 0) {
                        ok = 0;
                    }
                    rx_rval_free(&v);
                }
                rx_dbf_close(d);
            }
            if (ok) {
                printf("PASS pack (delete+pack+reopen)\n");
            } else {
                printf("FAIL pack\n");
                failures++;
            }
            unlink(dst);
        }
    }

    printf("roundtrip: %d cases, %d failures\n", ran, failures);
    return failures ? 1 : 0;
}

/* ---------------- lockrace (M2 gate: forked-process lock race) ---------------- */

#define RACE_ITERS 200

static int lockrace(const char* workroot) {
    rx_data_session(1, 0x01);
    rx_data_set_reprocess(-1); /* AUTOMATIC: exercise the retry policy (spec §7.4) */
    char absroot[1000];
    if (workroot[0] == '/') {
        snprintf(absroot, sizeof(absroot), "%s", workroot);
    } else {
        char cwd[600];
        if (!getcwd(cwd, sizeof(cwd))) {
            perror("getcwd");
            return 1;
        }
        snprintf(absroot, sizeof(absroot), "%s/%s", cwd, workroot);
    }
    mkdir(absroot, 0755);
    char path[1200];
    snprintf(path, sizeof(path), "%s/race.dbf", absroot);
    unlink(path);
    rx_fielddef f[1] = {{"N1", RFT_N, 10, 0, 0}};
    rx_dbf* d = NULL;
    int rc = rx_dbf_create(path, f, 1, &d);
    CHECK(rc == R_OK, "race.dbf created");
    uint32_t nr;
    CHECK(rx_dbf_append(d, &nr) == R_OK, "race append");
    rval v;
    rx_rval_undef(&v);
    v.t = RX_T_N;
    v.u.n.d = 0;
    v.u.n.dec = 0;
    CHECK(rx_dbf_put(d, 0, &v) == R_OK, "race put 0");
    CHECK(rx_flush(d) == R_OK, "race flush");
    rx_dbf_close(d);

    /* phase 1: mutual exclusion — parent holds rec 1, child must conflict */
    /* fork first: a child forked later would share the parent's lock */
    int ready[2];
    CHECK(pipe(ready) == 0, "pipe");
    pid_t pid = fork();
    if (pid == 0) {
        char go;
        rx_dbf* cd = NULL;
        close(ready[1]);
        if (read(ready[0], &go, 1) != 1) {
            _exit(9);
        }
        if (rx_dbf_open(path, RD_SHARED, &cd) != R_OK) {
            _exit(10);
        }
        if (rx_rlock_query(cd, 1) != 1) {
            _exit(11); /* foreign lock not visible */
        }
        if (rx_rlock(cd, 1) != R_ERR_LOCK_CONFLICT) {
            _exit(12); /* must conflict */
        }
        if (rx_rlock(cd, 2) != R_OK) {
            _exit(13); /* other record free */
        }
        rx_unlock(cd, 2);
        rx_dbf_close(cd);
        _exit(0);
    }
    rx_dbf* pd = NULL;
    CHECK(rx_dbf_open(path, RD_SHARED, &pd) == R_OK, "parent open shared");
    CHECK(rx_rlock(pd, 1) == R_OK, "parent rlock 1");
    CHECK(rx_rlock_query(pd, 1) == 0, "own lock not reported as foreign");
    CHECK(write(ready[1], "x", 1) == 1, "release child");
    close(ready[0]);
    close(ready[1]);
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child conflict detection");
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        printf("  child exit status=%d\n", status);
    }
    rx_unlock(pd, 0);
    rx_dbf_close(pd);

    /* phase 2: counter race — two children increment rec 1 under RLOCK */
    for (int c = 0; c < 2; c++) {
        pid = fork();
        if (pid == 0) {
            rx_dbf* cd = NULL;
            if (rx_dbf_open(path, RD_SHARED, &cd) != R_OK) {
                _exit(20);
            }
            for (int i = 0; i < RACE_ITERS; i++) {
                if (rx_rlock(cd, 1) != R_OK) {
                    _exit(21);
                }
                if (rx_dbf_goto(cd, 1) != R_OK) {
                    _exit(22);
                }
                rval v;
                rx_rval_undef(&v);
                if (rx_dbf_get(cd, 0, &v) != R_OK) {
                    _exit(23);
                }
                double cur = 0;
                if (v.t == RX_T_N) {
                    cur = v.u.n.d;
                }
                rx_rval_free(&v);
                v.t = RX_T_N;
                v.u.n.d = cur + 1;
                v.u.n.dec = 0;
                if (rx_dbf_put(cd, 0, &v) != R_OK) {
                    _exit(24);
                }
                if (rx_flush(cd) != R_OK) {
                    _exit(25);
                }
                rx_unlock(cd, 1);
            }
            rx_dbf_close(cd);
            _exit(0);
        }
    }
    int bad = 0;
    for (int c = 0; c < 2; c++) {
        waitpid(-1, &status, 0);
        if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
            bad = 1;
            printf("  race child status=%d\n", status);
        }
    }
    CHECK(!bad, "race children clean");
    rx_dbf* vd = NULL;
    CHECK(rx_dbf_open(path, RD_READONLY, &vd) == R_OK, "verify open");
    rx_dbf_goto(vd, 1);
    rval vv;
    rx_rval_undef(&vv);
    CHECK(rx_dbf_get(vd, 0, &vv) == R_OK, "verify get");
    double final = vv.u.n.d;
    rx_rval_free(&vv);
    rx_dbf_close(vd);
    CHECK(final == 2.0 * RACE_ITERS, "no lost updates under RLOCK");
    if (final != 2.0 * RACE_ITERS) {
        printf("  counter final=%f expected=%d\n", final, 2 * RACE_ITERS);
    }
    unlink(path);
    if (failures == 0) {
        printf("lockrace: PASS\n");
        return 0;
    }
    printf("lockrace: %d failures\n", failures);
    return 1;
}

/* ---------------- golden screens (M3 gate: §12 event replay + cell dumps) ---------------- */

static int filter_events(const struct dirent* d) {
    size_t n = strlen(d->d_name);
    return n > 7 && strcmp(d->d_name + n - 7, ".events") == 0;
}

static int cmp_lines(const char* a, const char* b, char* diffbuf, size_t diffsz) {
    size_t na = 0, nb = 0;
    char* ca = read_file(a, &na);
    char* cb = read_file(b, &nb);
    if (!ca || !cb) {
        free(ca);
        free(cb);
        snprintf(diffbuf, diffsz, "cannot read dump/golden");
        return -1;
    }
    size_t la = 1;
    char *pa = ca, *pb = cb;
    char *enda = ca + na, *endb = cb + nb;
    while (pa < enda && pb < endb) {
        char* nla = memchr(pa, '\n', (size_t)(enda - pa));
        char* nlb = memchr(pb, '\n', (size_t)(endb - pb));
        size_t sa = nla ? (size_t)(nla - pa) : (size_t)(enda - pa);
        size_t sb = nlb ? (size_t)(nlb - pb) : (size_t)(endb - pb);
        if (sa != sb || memcmp(pa, pb, sa) != 0) {
            snprintf(diffbuf, diffsz, "line %zu differs: dump=\"%.*s\" golden=\"%.*s\"", la,
                     (int)(sa > 120 ? 120 : sa), pa, (int)(sb > 120 ? 120 : sb), pb);
            free(ca);
            free(cb);
            return 1;
        }
        la++;
        pa = nla ? nla + 1 : enda;
        pb = nlb ? nlb + 1 : endb;
    }
    if (pa < enda || pb < endb) {
        snprintf(diffbuf, diffsz, "line count differs at line %zu (dump has %s lines)", la,
                 pa < enda ? "more" : "fewer");
        free(ca);
        free(cb);
        return 1;
    }
    free(ca);
    free(cb);
    return 0;
}

static void abs_path(const char* p, char* out, size_t outsz) {
    if (p[0] == '/') {
        snprintf(out, outsz, "%s", p);
        return;
    }
    char cwd[600];
    if (!getcwd(cwd, sizeof(cwd))) {
        perror("getcwd");
        snprintf(out, outsz, "%s", p);
        return;
    }
    {
        size_t cl = strlen(cwd), pl = strlen(p);
        if (cl + 1 + pl < outsz) {
            memcpy(out, cwd, cl);
            out[cl] = '/';
            memcpy(out + cl + 1, p, pl + 1);
        } else {
            size_t n = pl < outsz - 1 ? pl : outsz - 1;
            memcpy(out, p, n);
            out[n] = '\0';
        }
    }
}

static int golden(const char* dir, const char* bin, const char* fixtures, const char* workroot,
                  int update) {
    char absbin[1200], absroot[1000];
    abs_path(bin, absbin, sizeof(absbin));
    abs_path(workroot, absroot, sizeof(absroot));
    mkdir(absroot, 0755);
    struct dirent** names = NULL;
    int n = scandir(dir, &names, filter_events, NULL);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(names[i]->d_name, names[j]->d_name) > 0) {
                struct dirent* t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    int ran = 0;
    for (int i = 0; i < n; i++) {
        char base[1100];
        snprintf(base, sizeof(base), "%s/%s", dir, names[i]->d_name);
        base[strlen(base) - 7] = '\0';
        char evp[1200], goldp[1200], sizep[1200], exitp[1200], absev[1400];
        snprintf(evp, sizeof(evp), "%s.events", base);
        snprintf(goldp, sizeof(goldp), "%s.golden", base);
        snprintf(sizep, sizeof(sizep), "%s.size", base);
        snprintf(exitp, sizeof(exitp), "%s.exit", base);
        abs_path(evp, absev, sizeof(absev)); /* the child chdirs into its sandbox */

        char wd[1100];
        snprintf(wd, sizeof(wd), "%s/golden-XXXXXX", absroot);
        if (rx_mkdtemp(wd) != 0) {
            perror("mkdtemp");
            failures++;
            continue;
        }
        struct dirent** fx = NULL;
        int nf = scandir(fixtures, &fx, NULL, alphasort);
        if (nf > 0) {
            for (int k = 0; k < nf; k++) {
                char s[1400], d[1400];
                snprintf(s, sizeof(s), "%s/%s", fixtures, fx[k]->d_name);
                snprintf(d, sizeof(d), "%s/%s", wd, fx[k]->d_name);
                struct stat st;
                if (fx[k]->d_name[0] != '.' && stat(s, &st) == 0 && S_ISREG(st.st_mode)) {
                    copy_file(s, d);
                }
                free(fx[k]);
            }
            free(fx);
        }
        char home[1200], dump[1200], outp[1200], errp[1200];
        snprintf(home, sizeof(home), "%s/home", wd);
        mkdir(home, 0755);
        snprintf(dump, sizeof(dump), "%s/dump.txt", wd);
        snprintf(outp, sizeof(outp), "%s/out.txt", wd);
        snprintf(errp, sizeof(errp), "%s/err.txt", wd);

        int cols = 0, rows = 0;
        size_t sn;
        char* sz = read_file(sizep, &sn);
        if (sz) {
            sscanf(sz, "%d %d", &cols, &rows);
            free(sz);
        }
        int want_exit = 0;
        char* ex = read_file(exitp, &sn);
        if (ex) {
            want_exit = (int)strtol(ex, NULL, 10);
            free(ex);
        }

        pid_t pid = fork();
        if (pid == 0) {
            if (chdir(wd) != 0) {
                _exit(99);
            }
            FILE* fo = freopen(outp, "w", stdout);
            FILE* fe = freopen(errp, "w", stderr);
            (void)fo;
            (void)fe;
            setenv("RX_EVENTS", absev, 1);
            setenv("RX_DUMP", dump, 1);
            setenv("HOME", home, 1);
            char xdg[1400];
            snprintf(xdg, sizeof(xdg), "%s/.cache", home);
            setenv("XDG_CACHE_HOME", xdg, 1);
            if (cols > 0 && rows > 0) {
                char cb[16], rb[16];
                snprintf(cb, sizeof(cb), "%d", cols);
                snprintf(rb, sizeof(rb), "%d", rows);
                setenv("RX_COLS", cb, 1);
                setenv("RX_ROWS", rb, 1);
            }
            execl(absbin, "reynard", "-t", (char*)NULL);
            _exit(127);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        int exitcode = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        ran++;
        char diff[400] = "";
        int bad = 0;
        if (exitcode != want_exit) {
            size_t ne;
            char* e = read_file(errp, &ne);
            snprintf(diff, sizeof(diff), "exit code %d (want %d); stderr: %s", exitcode, want_exit,
                     e ? e : "(none)");
            free(e);
            bad = 1;
        } else if (access(goldp, F_OK) != 0) {
            snprintf(diff, sizeof(diff), "missing .golden file");
            bad = 1;
        } else if (!bad) {
            int r = cmp_lines(dump, goldp, diff, sizeof(diff));
            if (r != 0) {
                bad = 1;
            }
        }
        if (bad && update && access(dump, F_OK) == 0) {
            copy_file(dump, goldp);
            printf("UPDATE %s\n", names[i]->d_name);
            bad = 0;
        } else if (bad) {
            printf("FAIL %s: %s\n", names[i]->d_name, diff);
            failures++;
        } else {
            printf("PASS %s\n", names[i]->d_name);
        }
        rm_rf(wd);
        free(names[i]);
    }
    free(names);
    printf("golden: %d scenarios, %d failures\n", ran, failures);
    return failures ? 1 : 0;
}

/* M4 gate (spec §11.3): browse relayout must stay under 16ms/keystroke on a
   100k-record DBF. Generates large.dbf deterministically, replays a scripted
   BROWSE + 300 PgDn session through the script backend with RX_PERF timing,
   and asserts the average per-event handle+render time. */
/* Write a valid 100k-record DBF (v0x03, no memo) with a few block writes;
   shared by browseperf and the perf gate mode (spec 11.3). */
static int write_large_dbf(const char* dbfpath) {
    static const char* fnames[] = {"ID", "NAME", "SCORE", "BORN", "MARRIED"};
    static const char ftypes[] = {'N', 'C', 'N', 'D', 'L'};
    static const uint8_t flens[] = {8, 20, 8, 8, 1};
    const size_t nf = 5;
    const uint16_t hdr_size = (uint16_t)(32 + 32 * nf + 1);
    const uint16_t rec_size = (uint16_t)(1 + 8 + 20 + 8 + 8 + 1);
    const uint32_t nrec = 100000;
    uint8_t* buf = malloc((size_t)hdr_size + (size_t)nrec * rec_size + 1);
    if (!buf) {
        fprintf(stderr, "write_large_dbf: out of memory\n");
        return 1;
    }
    memset(buf, 0, hdr_size);
    buf[0] = 0x03;
    buf[1] = 100;
    buf[2] = 1;
    buf[3] = 1;
    buf[4] = (uint8_t)(nrec & 0xFF);
    buf[5] = (uint8_t)((nrec >> 8) & 0xFF);
    buf[6] = (uint8_t)((nrec >> 16) & 0xFF);
    buf[7] = (uint8_t)((nrec >> 24) & 0xFF);
    buf[8] = (uint8_t)(hdr_size & 0xFF);
    buf[9] = (uint8_t)(hdr_size >> 8);
    buf[10] = (uint8_t)(rec_size & 0xFF);
    buf[11] = (uint8_t)(rec_size >> 8);
    uint8_t* fd = buf + 32;
    for (size_t i = 0; i < nf; i++) {
        memset(fd, 0, 32);
        memcpy(fd, fnames[i], strlen(fnames[i]));
        fd[11] = (uint8_t)ftypes[i];
        fd[16] = flens[i];
        fd[17] = (uint8_t)(i == 2 ? 2 : 0);
        fd += 32;
    }
    buf[32 + 32 * nf] = 0x0D;
    uint8_t* rec = buf + hdr_size;
    for (uint32_t i = 1; i <= nrec; i++) {
        memset(rec, ' ', rec_size);
        rec[0] = ' ';
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%8u", i);
        memcpy(rec + 1, tmp, 8);
        char nm[32];
        snprintf(nm, sizeof(nm), "name-%u", i);
        memcpy(rec + 9, nm, strlen(nm) < 20 ? strlen(nm) : 20);
        snprintf(tmp, sizeof(tmp), "%8.2f", (double)(i % 1000) / 10.0);
        memcpy(rec + 29, tmp, 8);
        snprintf(tmp, sizeof(tmp), "%04d%02d%02d", 1990 + (int)(i % 30), 1 + (int)(i % 12),
                 1 + (int)(i % 28));
        memcpy(rec + 37, tmp, 8);
        rec[45] = (i % 2) ? 'T' : 'F';
        rec += rec_size;
    }
    *rec = 0x1A;
    FILE* df = fopen(dbfpath, "wb");
    if (!df) {
        perror("fopen large.dbf");
        free(buf);
        return 1;
    }
    size_t total = (size_t)hdr_size + (size_t)nrec * rec_size + 1;
    if (fwrite(buf, 1, total, df) != total) {
        fprintf(stderr, "write_large_dbf: short write\n");
        fclose(df);
        free(buf);
        return 1;
    }
    fclose(df);
    free(buf);
    return 0;
}

static int browseperf(const char* workroot, const char* bin) {
    char absbin[1200], absroot[1000];
    abs_path(bin, absbin, sizeof(absbin));
    abs_path(workroot, absroot, sizeof(absroot));
    mkdir(absroot, 0755);
    char wd[1100];
    snprintf(wd, sizeof(wd), "%s/perf-XXXXXX", absroot);
    if (rx_mkdtemp(wd) != 0) {
        perror("mkdtemp");
        return 1;
    }
    /* Write a valid 100k-record DBF (v0x03, no memo, CP mark 0) with a few
       block writes instead of 100k append+flush round-trips. */
    char dbfpath[1200];
    snprintf(dbfpath, sizeof(dbfpath), "%s/large.dbf", wd);
    if (write_large_dbf(dbfpath) != 0) {
        return 1;
    }

    char evp[1200], dump[1200], perf[1200], home[1200], outp[1200], errp[1200];
    snprintf(evp, sizeof(evp), "%s/ev.events", wd);
    snprintf(dump, sizeof(dump), "%s/dump.txt", wd);
    snprintf(perf, sizeof(perf), "%s/perf.txt", wd);
    snprintf(home, sizeof(home), "%s/home", wd);
    snprintf(outp, sizeof(outp), "%s/out.txt", wd);
    snprintf(errp, sizeof(errp), "%s/err.txt", wd);
    FILE* f = fopen(evp, "w");
    if (!f) {
        perror("fopen");
        return 1;
    }
    fprintf(f, "text USE large\nkey enter\ntext BROWSE\nkey enter\n");
    for (int i = 0; i < 300; i++) {
        fprintf(f, "key pgdn\n");
    }
    fprintf(f, "key down\nkey up\nkey left\nkey right\nkey tab\nkey pgup\neof\n");
    fclose(f);
    mkdir(home, 0755);

    char absev[1400];
    abs_path(evp, absev, sizeof(absev));
    pid_t pid = fork();
    if (pid == 0) {
        if (chdir(wd) != 0) {
            _exit(99);
        }
        FILE* fo = freopen(outp, "w", stdout);
        FILE* fe = freopen(errp, "w", stderr);
        (void)fo;
        (void)fe;
        setenv("RX_EVENTS", absev, 1);
        setenv("RX_DUMP", dump, 1);
        setenv("RX_PERF", perf, 1);
        setenv("HOME", home, 1);
        char xdg[1400];
        snprintf(xdg, sizeof(xdg), "%s/.cache", home);
        setenv("XDG_CACHE_HOME", xdg, 1);
        execl(absbin, "reynard", "-t", (char*)NULL);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    int exitcode = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    size_t pn = 0;
    char* ptxt = read_file(perf, &pn);
    unsigned long n = 0;
    double avg = 0, max = 0;
    if (ptxt) {
        sscanf(ptxt, "n=%lu avg=%lf max=%lf", &n, &avg, &max);
        free(ptxt);
    }
    int ok = exitcode == 0 && n >= 300 && avg <= 16.0;
    printf("browseperf: %s (exit=%d, %lu events on 100k-record dbf, avg=%.3fms max=%.3fms, gate "
           "16ms)\n",
           ok ? "PASS" : "FAIL", exitcode, n, avg, max);
    if (!ok && exitcode != 0) {
        size_t en;
        char* e = read_file(errp, &en);
        if (e) {
            fprintf(stderr, "stderr: %s\n", e);
            free(e);
        }
    }
    rm_rf(wd);
    return ok ? 0 : 1;
}

/* ---------------- rxp (M5 gate: byte-reproducible .RXP cache) ----------------
 * For each <case>.prg: run it in two fresh sandboxes, require identical
 * stdout/stderr/exit code AND byte-identical case.rxp; then re-run in the
 * first sandbox (cache hit) and require identical output again. */
static int run_in_sandbox(const char* bin, const char* wd, const char* fixtures, const char* prg,
                          const char* caseprg, char* outp, char* errp, size_t sz) {
    struct dirent** fx = NULL;
    int nf = scandir(fixtures, &fx, NULL, alphasort);
    if (nf > 0) {
        for (int k = 0; k < nf; k++) {
            char s[1400], d[1400];
            snprintf(s, sizeof(s), "%s/%s", fixtures, fx[k]->d_name);
            snprintf(d, sizeof(d), "%s/%s", wd, fx[k]->d_name);
            struct stat st;
            if (fx[k]->d_name[0] != '.' && stat(s, &st) == 0 && S_ISREG(st.st_mode)) {
                copy_file(s, d);
            }
            free(fx[k]);
        }
        free(fx);
    }
    copy_file(prg, caseprg);
    snprintf(outp, sz, "%s/out.txt", wd);
    snprintf(errp, sz, "%s/err.txt", wd);
    pid_t pid = fork();
    if (pid == 0) {
        if (chdir(wd) != 0) {
            _exit(99);
        }
        setenv("HOME", wd, 1);
        FILE* fe = freopen(errp, "w", stderr);
        (void)fe;
        execl(bin, "reynard", "-t", "-o", "out.txt", "case.prg", (char*)NULL);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

/* 1 when a compiled program loads, and compiles to the same bytes again */
static int rxp_loads(const char* path) {
    size_t n = 0, nstmt = 0, n2 = 0;
    char* buf = read_file(path, &n);
    char* again = NULL;
    rx_stmt* stmts = NULL;
    uint8_t hash[32];
    int ok = 0;
    if (buf && n >= 40) {
        memcpy(hash, buf + 8, sizeof(hash)); /* of the source it was made from */
        if (rx_rxp_unpack(buf, n, hash, &stmts, &nstmt) == R_OK) {
            ok = rx_rxp_pack(hash, stmts, nstmt, &again, &n2) == R_OK && n2 == n &&
                 memcmp(buf, again, n) == 0;
        }
    }
    for (size_t i = 0; i < nstmt; i++) {
        rx_stmt_free(&stmts[i]);
    }
    free(stmts);
    free(again);
    free(buf);
    return ok;
}

static int rxp_mode(const char* dir, const char* bin, const char* fixtures, const char* workroot) {
    char absbin[1200];
    if (bin[0] == '/') {
        snprintf(absbin, sizeof(absbin), "%s", bin);
    } else {
        char cwd[600];
        if (!getcwd(cwd, sizeof(cwd))) {
            perror("getcwd");
            return 1;
        }
        snprintf(absbin, sizeof(absbin), "%s/%s", cwd, bin);
    }
    char absroot[1000];
    if (workroot[0] == '/') {
        snprintf(absroot, sizeof(absroot), "%s", workroot);
    } else {
        char cwd[600];
        if (!getcwd(cwd, sizeof(cwd))) {
            perror("getcwd");
            return 1;
        }
        snprintf(absroot, sizeof(absroot), "%s/%s", cwd, workroot);
    }
    mkdir(absroot, 0755);
    struct dirent** names = NULL;
    int n = scandir(dir, &names, filter_prg, NULL);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(names[i]->d_name, names[j]->d_name) > 0) {
                struct dirent* t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    int ran = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        char base[1000], prg[1100];
        snprintf(base, sizeof(base), "%s/%s", dir, names[i]->d_name);
        base[strlen(base) - 4] = '\0';
        snprintf(prg, sizeof(prg), "%s.prg", base);
        char wdA[1100], wdB[1100];
        snprintf(wdA, sizeof(wdA), "%s/rxpA-XXXXXX", absroot);
        snprintf(wdB, sizeof(wdB), "%s/rxpB-XXXXXX", absroot);
        if (rx_mkdtemp(wdA) != 0 || rx_mkdtemp(wdB) != 0) {
            perror("mkdtemp");
            bad++;
            free(names[i]);
            continue;
        }
        char ca[1200], cb[1200], oa[1200], ob[1200], ea[1200], eb[1200];
        snprintf(ca, sizeof(ca), "%s/case.prg", wdA);
        snprintf(cb, sizeof(cb), "%s/case.prg", wdB);
        int rcA = run_in_sandbox(absbin, wdA, fixtures, prg, ca, oa, ea, sizeof(oa));
        int rcB = run_in_sandbox(absbin, wdB, fixtures, prg, cb, ob, eb, sizeof(ob));
        /* cache-hit re-run in sandbox A */
        int rcA2 = run_in_sandbox(absbin, wdA, fixtures, prg, ca, oa, ea, sizeof(oa));
        char rxpA[1200], rxpB[1200];
        snprintf(rxpA, sizeof(rxpA), "%s/case.rxp", wdA);
        snprintf(rxpB, sizeof(rxpB), "%s/case.rxp", wdB);
        char diff[600] = "";
        int fail = 0;
        if (rcA != rcB || rcA != rcA2) {
            snprintf(diff, sizeof(diff), "exit codes %d/%d/%d", rcA, rcB, rcA2);
            fail = 1;
        } else {
            char d2[300] = "";
            if (cmp_files(oa, ob, d2, sizeof(d2)) != 0) {
                snprintf(diff, sizeof(diff), "stdout differs run1 vs run2: %.*s", 250, d2);
                fail = 1;
            }
        }
        if (!fail && access(rxpA, F_OK) != 0) {
            snprintf(diff, sizeof(diff), "no case.rxp written");
            fail = 1;
        }
        if (!fail) {
            char d2[300] = "";
            if (cmp_files(rxpA, rxpB, d2, sizeof(d2)) != 0) {
                snprintf(diff, sizeof(diff), ".rxp not byte-reproducible: %.*s", 250, d2);
                fail = 1;
            }
        }
        if (!fail && !rxp_loads(rxpA)) {
            snprintf(diff, sizeof(diff), "case.rxp does not load back as written");
            fail = 1;
        }
        ran++;
        if (fail) {
            printf("FAIL %s: %s\n", names[i]->d_name, diff);
            bad++;
        } else {
            printf("PASS %s\n", names[i]->d_name);
        }
        rm_rf(wdA);
        rm_rf(wdB);
        free(names[i]);
    }
    free(names);
    printf("rxp: %d cases, %d failures\n", ran, bad);
    return bad ? 1 : 0;
}

/* ---------------- cdx (M6 gates: byte-level interop validator, deterministic
   round-trip, CDX build perf < 2s for 100k keys, spec §11.3) ----------------
   The validator below is an independent recursive parser of FoxPro's compact
   index layout (docs/formats.md §4): it shares no code with src/data. */

#define HNODE 512
#define HTAGHDR 1024
#define HKEYMAX 240

static uint32_t h_le(const uint8_t* p, int n) {
    uint32_t u = 0;
    for (int i = n - 1; i >= 0; i--) {
        u = (u << 8) | p[i];
    }
    return u;
}
static uint32_t h_be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

typedef struct {
    const uint8_t* d; /* whole file */
    size_t n;
    size_t klen;
    uint8_t pad;           /* what a trimmed key tail stands for */
    uint32_t nrec;         /* highest legal record, 0 = directory (offsets) */
    uint64_t count;        /* keys seen */
    uint8_t prev[HKEYMAX]; /* last key seen */
    uint32_t prevrec;      /* its record */
    int leafdepth;         /* level of the first leaf, -1 before it */
    uint32_t lastleaf;     /* previous leaf, for the sibling chain */
    uint32_t lastright;    /* right pointer of that leaf */
    uint32_t tags[64];     /* directory: tag header offsets */
    char* err;
    size_t errsz;
} h_walk;

#define HFAIL(...)                                                                                 \
    do {                                                                                           \
        snprintf(w->err, w->errsz, __VA_ARGS__);                                                   \
        return -1;                                                                                 \
    } while (0)

static int h_leaf(h_walk* w, uint32_t off, const uint8_t* n, uint32_t nk) {
    uint32_t nfree = h_le(n + 12, 2), recmask = h_le(n + 14, 4);
    uint32_t dupmask = n[18], trailmask = n[19];
    uint32_t recbits = n[20], dupbits = n[21], trailbits = n[22], ebytes = n[23];
    if (ebytes < 1 || ebytes > 8 || recbits + dupbits + trailbits != ebytes * 8) {
        HFAIL("leaf %u: %u+%u+%u bits in %u bytes", off, recbits, dupbits, trailbits, ebytes);
    }
    if (recmask != (recbits >= 32 ? 0xFFFFFFFFu : (1u << recbits) - 1) ||
        dupmask != (1u << dupbits) - 1 || trailmask != (1u << trailbits) - 1) {
        HFAIL("leaf %u: masks do not match bit counts", off);
    }
    size_t end = HNODE, used = 24 + (size_t)nk * ebytes;
    for (uint32_t i = 0; i < nk; i++) {
        if (24 + (size_t)(i + 1) * ebytes > HNODE) {
            HFAIL("leaf %u: entry %u outside the node", off, i);
        }
        uint64_t e = 0;
        for (uint32_t b = ebytes; b-- > 0;) {
            e = (e << 8) | n[24 + (size_t)i * ebytes + b];
        }
        uint32_t rec = (uint32_t)(e & recmask);
        uint32_t dup = (uint32_t)(e >> recbits) & dupmask;
        uint32_t trail = (uint32_t)(e >> (recbits + dupbits)) & trailmask;
        if (dup + trail > w->klen || w->klen - dup - trail > end - used || (i == 0 && dup)) {
            HFAIL("leaf %u: entry %u overruns the node", off, i);
        }
        uint8_t key[HKEYMAX];
        size_t mid = w->klen - dup - trail;
        end -= mid;
        memcpy(key, w->prev, dup);
        memcpy(key + dup, n + end, mid);
        memset(key + dup + mid, w->pad, trail);
        if (w->nrec) {
            if (rec < 1 || rec > w->nrec) {
                HFAIL("leaf %u: record %u out of range 1..%u", off, rec, w->nrec);
            }
        } else if (w->count < 64) {
            w->tags[w->count] = rec;
        }
        if (w->count) {
            int c = memcmp(w->prev, key, w->klen);
            if (c > 0 || (c == 0 && w->prevrec >= rec)) {
                HFAIL("leaf %u: keys out of order at entry %u", off, i);
            }
        }
        memcpy(w->prev, key, w->klen);
        w->prevrec = rec;
        w->count++;
    }
    if (nfree != end - used) {
        HFAIL("leaf %u: free count %u, really %zu", off, nfree, end - used);
    }
    return 0;
}

static int h_node(h_walk* w, uint32_t off, int depth) {
    if (off % HNODE || off < HTAGHDR || (size_t)off + HNODE > w->n || depth > 32) {
        HFAIL("node offset %u invalid", off);
    }
    const uint8_t* n = w->d + off;
    uint32_t attr = h_le(n, 2), nk = h_le(n + 2, 2);
    /* 1 root, 2 leaf; FoxPro also sets 4, whose meaning is not documented */
    if (attr > 7 || ((attr & 1) != 0) != (depth == 0)) {
        HFAIL("node %u: attribute %u at depth %d", off, attr, depth);
    }
    if (attr & 2) {
        if (w->leafdepth >= 0 && w->leafdepth != depth) {
            HFAIL("leaf %u at depth %d, others at %d", off, depth, w->leafdepth);
        }
        uint32_t want = w->leafdepth < 0 ? 0xFFFFFFFFu : w->lastleaf;
        if (h_le(n + 4, 4) != want || (w->leafdepth >= 0 && w->lastright != off)) {
            HFAIL("leaf %u: broken sibling chain", off);
        }
        w->leafdepth = depth;
        w->lastleaf = off;
        w->lastright = h_le(n + 8, 4);
        return h_leaf(w, off, n, nk);
    }
    if (nk == 0 || 12 + nk * (w->klen + 8) > HNODE) {
        HFAIL("node %u: %u keys", off, nk);
    }
    for (uint32_t i = 0; i < nk; i++) {
        const uint8_t* e = n + 12 + i * (w->klen + 8);
        if (h_node(w, h_be(e + w->klen + 4), depth + 1) != 0) {
            return -1;
        }
        /* the entry repeats the last key below it */
        if (memcmp(e, w->prev, w->klen) != 0 || h_be(e + w->klen) != w->prevrec) {
            HFAIL("node %u: entry %u is not the last key of its child", off, i);
        }
    }
    return 0;
}

static int h_tree(h_walk* w, uint32_t hdr) {
    if (hdr % HNODE || (size_t)hdr + HTAGHDR > w->n) {
        HFAIL("tag header offset %u invalid", hdr);
    }
    const uint8_t* h = w->d + hdr;
    w->klen = h_le(h + 12, 2);
    if (w->klen < 1 || w->klen > HKEYMAX || !(h[14] & 0x20) || h[15] != 1) {
        HFAIL("tag header %u: key length %zu, options %02x, signature %02x", hdr, w->klen, h[14],
              h[15]);
    }
    uint32_t forlen = h_le(h + 506, 2), keylen = h_le(h + 510, 2);
    if (keylen < 1 || keylen + forlen > 512 || h[512 + keylen - 1] != 0) {
        HFAIL("tag header %u: expression lengths %u, %u", hdr, keylen, forlen);
    }
    w->count = 0;
    w->leafdepth = -1;
    if (h_node(w, h_le(h, 4), 0) != 0) {
        return -1;
    }
    if (w->lastright != 0xFFFFFFFFu) {
        HFAIL("tag header %u: last leaf has a right sibling", hdr);
    }
    return 0;
}

/* validate one index file (CDX or IDX) end to end; returns tags/keys */
static int cdxcheck_file(const char* path, uint32_t nrec, int* ntags_out, uint64_t* keys_out,
                         char* err, size_t errsz) {
    size_t n = 0;
    char* d = read_file(path, &n);
    if (!d || n < HTAGHDR + HNODE || n % HNODE != 0) {
        snprintf(err, errsz, "%s: missing, or bad size %zu", path, n);
        free(d);
        return -1;
    }
    h_walk* w = calloc(1, sizeof(*w));
    if (!w) {
        free(d);
        return -1;
    }
    w->d = (const uint8_t*)d;
    w->n = n;
    w->err = err;
    w->errsz = errsz;
    int rc, ntags = 1;
    uint64_t keys;
    if (w->d[14] & 0x80) { /* a tree of tag names holding header offsets */
        w->pad = ' ';
        rc = h_tree(w, 0);
        ntags = (int)w->count;
        keys = 0;
        if (ntags > 64) {
            snprintf(err, errsz, "too many tags for this check");
            rc = -1;
        }
        w->nrec = nrec;
        for (int t = 0; t < ntags && rc == 0; t++) {
            uint32_t klen = h_le(w->d + (w->tags[t] < n ? w->tags[t] : 0) + 12, 2);
            w->pad = klen == 8 || klen == 4 ? 0 : ' '; /* binary keys, in these tests */
            rc = h_tree(w, w->tags[t]);
            keys += w->count;
        }
    } else {
        w->nrec = nrec;
        w->pad = 0;
        rc = h_tree(w, 0);
        keys = w->count;
    }
    free(w);
    free(d);
    if (ntags_out) {
        *ntags_out = ntags;
    }
    if (keys_out) {
        *keys_out = keys;
    }
    return rc;
}

/* build a table of n records (NAME C20, SCORE N(8,2)) + fill the given tags;
 *ms_out receives the index build (insert+flush) wall time */
static int build_table(const char* dir, const char* stem, uint32_t n, const char** tags,
                       const char** exprs, const int* tagflags, size_t ntags, double* ms_out) {
    char path[700];
    snprintf(path, sizeof(path), "%.660s/%.31s.dbf", dir, stem);
    rx_fielddef flds[2];
    memset(flds, 0, sizeof(flds));
    snprintf(flds[0].name, sizeof(flds[0].name), "NAME");
    flds[0].type = RFT_C;
    flds[0].len = 20;
    snprintf(flds[1].name, sizeof(flds[1].name), "SCORE");
    flds[1].type = RFT_N;
    flds[1].len = 8;
    flds[1].dec = 2;
    rx_dbf* dbf = NULL;
    int rc = rx_dbf_create(path, flds, 2, &dbf);
    if (rc != R_OK) {
        return rc;
    }
    for (uint32_t i = 1; i <= n; i++) {
        uint32_t h = i * 2654435761u;
        uint32_t recno;
        rc = rx_dbf_append(dbf, &recno);
        if (rc != R_OK) {
            break;
        }
        char nm[24];
        snprintf(nm, sizeof(nm), "N%07u", h % 10000000u);
        rval v;
        rx_rval_undef(&v);
        rval_set_str(&v, rx_strdup(nm), strlen(nm));
        rc = rx_dbf_put(dbf, 0, &v);
        rx_rval_free(&v);
        if (rc != R_OK) {
            break;
        }
        double score = (double)(h % 100000u) / 100.0;
        rx_rval_undef(&v);
        v.t = RX_T_N;
        v.u.n.d = score;
        v.u.n.dec = 2;
        rc = rx_dbf_put(dbf, 1, &v);
        rx_rval_free(&v);
        if (rc != R_OK) {
            break;
        }
        rc = rx_flush(dbf);
        if (rc != R_OK) {
            break;
        }
    }
    if (rc != R_OK) {
        rx_dbf_close(dbf);
        return rc;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (size_t t = 0; t < ntags; t++) {
        rc = rx_index_create(dbf, tags[t], NULL, exprs[t], NULL, tagflags[t], 0);
        if (rc != R_OK) {
            rx_dbf_close(dbf);
            return rc;
        }
    }
    for (uint32_t r = 1; r <= n; r++) {
        rc = rx_dbf_goto(dbf, r);
        if (rc != R_OK) {
            break;
        }
        for (size_t t = 0; t < ntags; t++) {
            int fi = 0, ti = (int)t; /* structural CDX tags in creation order */
            size_t fld = strcmp(exprs[t], "NAME") == 0 ? 0 : 1;
            rval v;
            rx_rval_undef(&v);
            rc = rx_dbf_get(dbf, fld, &v);
            if (rc != R_OK) {
                break;
            }
            rc = rx_index_insert(dbf, fi, ti, &v, r);
            rx_rval_free(&v);
            if (rc != R_OK) {
                break;
            }
        }
        if (rc != R_OK) {
            break;
        }
    }
    if (rc == R_OK) {
        rc = rx_index_flush(dbf);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    *ms_out = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    rx_dbf_close(dbf);
    return rc;
}

static int cdx_mode(const char* workroot) {
    rx_data_session(1, 0x01); /* frozen header date: byte-identical output */
    mkdir(workroot, 0755);    /* may exist */
    char dirA[700], dirB[700];
    snprintf(dirA, sizeof(dirA), "%.687s/cdxA-XXXXXX", workroot);
    snprintf(dirB, sizeof(dirB), "%.687s/cdxB-XXXXXX", workroot);
    if (rx_mkdtemp(dirA) != 0 || rx_mkdtemp(dirB) != 0) {
        perror("mkdtemp");
        return 1;
    }
    int ran = 0, bad = 0;
#define CDXCHK(cond, msg)                                                                          \
    do {                                                                                           \
        ran++;                                                                                     \
        if (!(cond)) {                                                                             \
            printf("FAIL %s\n", msg);                                                              \
            bad++;                                                                                 \
        }                                                                                          \
    } while (0)

    /* 1. 100k-key structural CDX build, timed (spec §11.3 gate: < 2s for the
       index build itself: tag create + key insert + tree write) */
    const char* tags1[] = {"SCORE"};
    const char* exprs1[] = {"SCORE"};
    const int flags1[] = {0};
    double ms = 0;
    int rc = build_table(dirA, "big", 100000, tags1, exprs1, flags1, 1, &ms);
    CDXCHK(rc == R_OK, "build big.dbf + big.cdx (100k keys)");
    printf("cdx: 100k-key CDX build %.1f ms (gate < 2000 ms)\n", ms);
    if (!getenv("RX_NO_PERF_GATES")) { /* valgrind.yml: nothing is fast there */
        CDXCHK(ms < 2000.0, "perf gate: 100k CDX build < 2s");
    }
    char fA[800], dA[800];
    snprintf(fA, sizeof(fA), "%.791s/big.cdx", dirA);
    snprintf(dA, sizeof(dA), "%.791s/big.dbf", dirA);

    /* 2. determinism: identical 5k multi-tag build in a second dir ->
       byte-identical CDX and DBF */
    const char* tags3[] = {"NM", "SCORE", "SCD"};
    const char* exprs3[] = {"NAME", "SCORE", "SCORE"};
    const int flags3[] = {0, 0, 1 /* RX_TAG_DESC */};
    double ms3 = 0;
    rc = build_table(dirA, "multi", 5000, tags3, exprs3, flags3, 3, &ms3);
    CDXCHK(rc == R_OK, "build multi.dbf with 3 tags (dirA)");
    double ms3b = 0;
    rc = build_table(dirB, "multi", 5000, tags3, exprs3, flags3, 3, &ms3b);
    CDXCHK(rc == R_OK, "build multi.dbf with 3 tags (dirB)");
    char fM[800], fMB[800], dM[800], dMB[800];
    snprintf(fM, sizeof(fM), "%.790s/multi.cdx", dirA);
    snprintf(fMB, sizeof(fMB), "%.790s/multi.cdx", dirB);
    snprintf(dM, sizeof(dM), "%.790s/multi.dbf", dirA);
    snprintf(dMB, sizeof(dMB), "%.790s/multi.dbf", dirB);
    char diff[300] = "";
    CDXCHK(cmp_files(fM, fMB, diff, sizeof(diff)) == 0, "CDX byte-reproducible across runs");
    CDXCHK(cmp_files(dM, dMB, diff, sizeof(diff)) == 0, "DBF byte-reproducible across runs");

    /* 3. reopen + API verification: counts, monotonic order, seeks */
    rx_dbf* dbf = NULL;
    rc = rx_dbf_open(dA, RD_EXCLUSIVE, &dbf);
    CDXCHK(rc == R_OK, "reopen big.dbf");
    if (rc == R_OK) {
        int nf = rx_index_file_count(dbf);
        CDXCHK(nf == 1, "structural CDX auto-attached");
        CDXCHK(rx_tag_count(dbf, 0) == 1, "one tag in structural CDX");
        uint32_t kc = 0;
        rx_index_key_count(dbf, 0, 0, &kc);
        CDXCHK(kc == 100000, "KEYCOUNT == 100000");
        int fi, ti;
        rx_index_order_get(dbf, &fi, &ti);
        CDXCHK(fi == 0 && ti == 0, "first structural tag is the default order");
        /* monotonic scan of the controlling order */
        double prev = -1.0;
        int mono = 1;
        for (uint32_t p = 0; p < kc; p++) {
            uint32_t r = 0;
            if (rx_index_recno_at(dbf, p, &r) != R_OK) {
                mono = 0;
                break;
            }
            if (rx_dbf_goto(dbf, r) != R_OK) {
                mono = 0;
                break;
            }
            rval v;
            rx_rval_undef(&v);
            if (rx_dbf_get(dbf, 1, &v) != R_OK || v.t != RX_T_N || v.u.n.d < prev) {
                rx_rval_free(&v);
                mono = 0;
                break;
            }
            prev = v.u.n.d;
            rx_rval_free(&v);
        }
        CDXCHK(mono, "controlling order is monotonic over 100k keys");
        /* seeks: exact present + absent */
        rval probe;
        rx_rval_undef(&probe);
        probe.t = RX_T_N;
        probe.u.n.d = 500.00;
        probe.u.n.dec = 2;
        uint32_t recno = 0;
        int found = 0;
        rc = rx_index_seek(dbf, &probe, 0, &recno, &found); /* EXACT OFF: first >= probe */
        CDXCHK(rc == R_OK && found && recno >= 1 && recno <= 100000, "SEEK approximate hit");
        probe.u.n.d = -1.0;
        rc = rx_index_seek(dbf, &probe, 1, &recno, &found);
        CDXCHK(rc == R_OK && !found, "SEEK exact miss");
        rx_dbf_close(dbf);
    }

    /* 4. byte-level interop validator on the CDX */
    int ntags = 0;
    uint64_t keys = 0;
    char err[300] = "";
    rc = cdxcheck_file(fA, 100000, &ntags, &keys, err, sizeof(err));
    CDXCHK(rc == 0, "cdxcheck big.cdx structure");
    if (rc != 0) {
        printf("  cdxcheck: %s\n", err);
    }
    CDXCHK(ntags == 1 && keys == 100000, "cdxcheck tag/key counts");

    /* 5. byte-level validator on the multi-tag CDX (asc + desc tags) */
    rc = cdxcheck_file(fM, 5000, &ntags, &keys, err, sizeof(err));
    CDXCHK(rc == 0, "cdxcheck multi.cdx (asc + desc tags)");
    if (rc != 0) {
        printf("  cdxcheck: %s\n", err);
    }
    CDXCHK(ntags == 3 && keys == 15000, "cdxcheck multi tag/key counts");

    /* 6. standalone IDX round-trip through the public API */
    {
        char spath[700];
        snprintf(spath, sizeof(spath), "%.689s/small.dbf", dirA);
        rx_fielddef flds[1];
        memset(flds, 0, sizeof(flds));
        snprintf(flds[0].name, sizeof(flds[0].name), "K");
        flds[0].type = RFT_N;
        flds[0].len = 6;
        flds[0].dec = 0;
        rx_dbf* sd = NULL;
        rc = rx_dbf_create(spath, flds, 1, &sd);
        CDXCHK(rc == R_OK, "create small.dbf");
        if (rc == R_OK) {
            for (uint32_t i = 1; i <= 1000; i++) {
                uint32_t rn;
                rc = rx_dbf_append(sd, &rn);
                rval v;
                rx_rval_undef(&v);
                v.t = RX_T_N;
                v.u.n.d = (double)((i * 7919u) % 1000u);
                v.u.n.dec = 0;
                if (rc == R_OK) {
                    rc = rx_dbf_put(sd, 0, &v);
                }
                rx_rval_free(&v);
                if (rc == R_OK) {
                    rc = rx_flush(sd);
                }
                if (rc != R_OK) {
                    break;
                }
            }
            char ipath[700];
            snprintf(ipath, sizeof(ipath), "%.689s/small.idx", dirA);
            rc = rx_index_create(sd, "SMALL", ipath, "K", NULL, 0, 0);
            CDXCHK(rc == R_OK, "create standalone IDX tag");
            int fi = rx_index_file_count(sd) - 1, ti = 0; /* attached IDX file */
            for (uint32_t r = 1; r <= 1000 && rc == R_OK; r++) {
                rx_dbf_goto(sd, r);
                rval v;
                rx_rval_undef(&v);
                if (rx_dbf_get(sd, 0, &v) == R_OK) {
                    rc = rx_index_insert(sd, fi, ti, &v, r);
                    rx_rval_free(&v);
                }
            }
            CDXCHK(rc == R_OK, "fill small.idx");
            rx_index_flush(sd);
            rx_dbf_close(sd);
            rc = cdxcheck_file(ipath, 1000, &ntags, &keys, err, sizeof(err));
            CDXCHK(rc == 0, "cdxcheck small.idx structure");
            if (rc != 0) {
                printf("  cdxcheck: %s\n", err);
            }
            CDXCHK(ntags == 1 && keys == 1000, "cdxcheck IDX counts");
            /* reopen + attach + seek */
            rx_dbf* sd2 = NULL;
            rc = rx_dbf_open(spath, RD_EXCLUSIVE, &sd2);
            CDXCHK(rc == R_OK, "reopen small.dbf");
            if (rc == R_OK) {
                rx_idx* ix = NULL;
                rc = rx_index_attach(sd2, ipath, &ix);
                CDXCHK(rc == R_OK, "attach small.idx");
                if (rc == R_OK) {
                    int sfi = rx_index_file_count(sd2) - 1; /* the attached IDX */
                    uint32_t kc = 0;
                    rx_index_key_count(sd2, sfi, 0, &kc);
                    CDXCHK(kc == 1000, "IDX key count after reopen");
                    rx_index_order_set(sd2, sfi, 0);
                    rval probe;
                    rx_rval_undef(&probe);
                    probe.t = RX_T_N;
                    probe.u.n.d = 500;
                    probe.u.n.dec = 0;
                    uint32_t recno = 0;
                    int found = 0;
                    rc = rx_index_seek(sd2, &probe, 0, &recno, &found); /* first >= 500 */
                    CDXCHK(rc == R_OK && found, "IDX SEEK after reopen");
                }
                rx_dbf_close(sd2);
            }
        }
    }

    printf("cdx: %d checks, %d failures\n", ran, bad);
    rm_rf(dirA);
    rm_rf(dirB);
    return bad ? 1 : 0;
#undef CDXCHK
}

/* ---------------- shared (several programs on one table, and crashes) ----------------
 * Everything here runs the reynard binary in processes of its own, because
 * the locks and the crash recovery are about processes:
 *   1. several programs append, update a counter and look up their own
 *      records at the same time; some use transactions;
 *   2. a program is killed inside a transaction: the next one undoes it;
 *   3. PACK is killed at various moments: the table is either untouched or
 *      packed, never something in between.
 * The .cdx files are read with the checker of the cdx mode. */

static int g_shared_bad;

static void sh_check(int ok, const char* what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_shared_bad += !ok;
}

static void sh_write(const char* wd, const char* name, const char* text) {
    char path[1300];
    snprintf(path, sizeof(path), "%s/%s", wd, name);
    FILE* f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) {
        perror(path);
        exit(1);
    }
}

/* start "reynard <prg>" in wd; its output goes to <prg>.out */
static pid_t sh_start(const char* bin, const char* wd, const char* prg) {
    fflush(stdout); /* or the child prints it a second time */
    pid_t pid = fork();
    if (pid == 0) {
        char out[300];
        snprintf(out, sizeof(out), "%s.out", prg);
        if (chdir(wd) != 0 || !freopen(out, "w", stdout) ||
            dup2(STDOUT_FILENO, STDERR_FILENO) < 0) {
            _exit(99);
        }
        setenv("HOME", wd, 1);
        execl(bin, "reynard", "-t", prg, (char*)NULL);
        _exit(127);
    }
    return pid;
}

/* run a program to its end; its output (caller frees) */
static char* sh_run(const char* bin, const char* wd, const char* prg, const char* text) {
    sh_write(wd, prg, text);
    int status = 0;
    waitpid(sh_start(bin, wd, prg), &status, 0);
    char path[1300];
    size_t n = 0;
    snprintf(path, sizeof(path), "%s/%s.out", wd, prg);
    char* out = read_file(path, &n);
    return out ? out : rx_strdup("");
}

static void sh_expect(const char* bin, const char* wd, const char* prg, const char* text,
                      const char* want, const char* what) {
    char* out = sh_run(bin, wd, prg, text);
    int ok = strcmp(out, want) == 0;
    sh_check(ok, what);
    if (!ok) {
        printf("  wanted: %s\n  got:    %s\n", want, out);
    }
    free(out);
}

static void sh_wait_ms(long ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static void sh_index_ok(const char* wd, const char* cdx, uint32_t nrec, const char* what) {
    char path[1300], err[300] = "";
    int ntags = 0;
    uint64_t keys = 0;
    snprintf(path, sizeof(path), "%s/%s", wd, cdx);
    int ok = cdxcheck_file(path, nrec, &ntags, &keys, err, sizeof(err)) == 0;
    sh_check(ok, what);
    if (!ok) {
        printf("  %s\n", err);
    }
}

#define SH_WRITERS 4
#define SH_ROUNDS 25

static void sh_writers(const char* bin, const char* wd) {
    static const rx_fielddef flds[] = {{"WHO", 'N', 3, 0, 0},
                                       {"SEQ", 'N', 6, 0, 0},
                                       {"NM", 'C', 12, 0, 0},
                                       {"CNT", 'N', 8, 0, 0},
                                       {"NOTE", 'M', 10, 0, 0}};
    char path[1300];
    snprintf(path, sizeof(path), "%s/st.dbf", wd);
    rx_dbf* dbf = NULL;
    if (rx_dbf_create_full(path, flds, 5, 0xF5, 0x01, 2026, 1, 1, &dbf) != R_OK) {
        sh_check(0, "create the shared table");
        return;
    }
    rx_dbf_close(dbf);
    free(sh_run(bin, wd, "make.prg",
                "USE st EXCLUSIVE\nAPPEND BLANK\nINDEX ON nm TAG nm\n"
                "INDEX ON who * 100000 + seq TAG ws\nINDEX ON seq TAG ev FOR MOD(seq, 2) = 0\n"));
    pid_t pid[SH_WRITERS];
    for (int w = 0; w < SH_WRITERS; w++) {
        char prg[40], text[1500];
        const char* begin = w % 2 ? "BEGIN TRANSACTION\n" : "";
        const char* end = w % 2 ? "END TRANSACTION\n" : "";
        snprintf(prg, sizeof(prg), "w%d.prg", w);
        snprintf(text, sizeof(text),
                 "SET TALK OFF\nSET EXCLUSIVE OFF\nSET REPROCESS TO AUTOMATIC\nUSE st SHARED\n"
                 "FOR i = 1 TO %d\n%sAPPEND BLANK\n"
                 "REPLACE who WITH %d, seq WITH i, nm WITH \"w%d-\" + LTRIM(STR(i))\n"
                 "REPLACE note WITH \"memo \" + nm\n"
                 "GO 1\nIF RLOCK()\nREPLACE cnt WITH cnt + 1\nUNLOCK\nELSE\n? \"no lock\"\nENDIF\n"
                 "%sSET ORDER TO TAG nm\nSEEK \"w%d-\" + LTRIM(STR(i))\n"
                 "IF NOT FOUND()\n? \"lost\", i\nENDIF\nSET ORDER TO 0\nENDFOR\n? \"done\"\n",
                 SH_ROUNDS, begin, w, w, end, w);
        sh_write(wd, prg, text);
        pid[w] = sh_start(bin, wd, prg);
    }
    int clean = 1;
    for (int w = 0; w < SH_WRITERS; w++) {
        int status = 0;
        char out[1300];
        size_t n = 0;
        waitpid(pid[w], &status, 0);
        snprintf(out, sizeof(out), "%s/w%d.prg.out", wd, w);
        char* got = read_file(out, &n);
        if (!got || !strstr(got, "done") || strstr(got, "lost") || strstr(got, "no lock") ||
            strstr(got, "Error")) {
            printf("  writer %d: %s\n", w, got ? got : "(no output)");
            clean = 0;
        }
        free(got);
    }
    sh_check(clean, "four programs write to one table at the same time");
    char want[200];
    snprintf(want, sizeof(want), "%d %d\n%d %d %d\n0\n", SH_WRITERS * SH_ROUNDS + 1,
             SH_WRITERS * SH_ROUNDS, SH_WRITERS * SH_ROUNDS + 1, SH_WRITERS * SH_ROUNDS + 1,
             SH_WRITERS * (SH_ROUNDS / 2) + 1);
    sh_expect(
        bin, wd, "check.prg",
        "SET TALK OFF\nUSE st EXCLUSIVE\nGO 1\n? RECCOUNT(), cnt\nSET ORDER TO 1\na = KEYCOUNT()\n"
        "SET ORDER TO 2\nb = KEYCOUNT()\nSET ORDER TO 3\n? a, b, KEYCOUNT()\nSET ORDER TO 0\n"
        "COUNT FOR seq > 0 AND NOT (nm = \"w\" + LTRIM(STR(who)) + \"-\" + LTRIM(STR(seq)) "
        "AND note = \"memo \" + nm) TO wrong\n? wrong\n",
        want, "no record, memo or count is lost");
    sh_index_ok(wd, "st.cdx", SH_WRITERS * SH_ROUNDS + 1, "the indexes match the records");
}

static void sh_txn_crash(const char* bin, const char* wd) {
    free(sh_run(bin, wd, "prep.prg", "USE people EXCLUSIVE\nINDEX ON name TAG nm\n"));
    /* the last line never ends: the program is killed there */
    sh_write(wd, "crash.prg",
             "SET TALK OFF\nUSE people SHARED\nBEGIN TRANSACTION\nREPLACE ALL name WITH \"Zorro\"\n"
             "APPEND BLANK\nREPLACE name WITH \"New\"\nFLUSH\nCOPY TO ready SDF\n"
             "DO WHILE .T.\nENDDO\n");
    char ready[1300];
    snprintf(ready, sizeof(ready), "%s/ready.txt", wd);
    pid_t pid = sh_start(bin, wd, "crash.prg");
    int tries = 0;
    while (access(ready, F_OK) != 0 && tries++ < 1000) {
        sh_wait_ms(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    sh_check(access(ready, F_OK) == 0, "a program is killed inside a transaction");
    sh_expect(
        bin, wd, "after.prg",
        "SET TALK OFF\nUSE people SHARED\n? RECCOUNT()\nSCAN\n? TRIM(name)\nENDSCAN\n"
        "SET ORDER TO TAG nm\nSEEK \"Zorro\"\n? FOUND(), KEYCOUNT()\nSEEK \"Eve\"\n? FOUND()\n",
        "5\nAlice\nBob\nCarol\nDave\nEve\nF 5\nT\n", "the next program finds it undone");
    char rjn[1300];
    snprintf(rjn, sizeof(rjn), "%s/people.RJN", wd);
    sh_check(access(rjn, F_OK) != 0, "and the journal is gone");
    sh_index_ok(wd, "people.cdx", 5, "and the index matches");
}

#define SH_PACK_RECS 4000

static void sh_pack_crash(const char* bin, const char* wd) {
    char text[700];
    snprintf(text, sizeof(text),
             "SET TALK OFF\nUSE st EXCLUSIVE\nZAP\nFOR i = 1 TO %d\nAPPEND BLANK\n"
             "REPLACE seq WITH i, note WITH \"memo \" + LTRIM(STR(i))\nENDFOR\n"
             "DELETE FOR MOD(seq, 4) = 0\n",
             SH_PACK_RECS);
    free(sh_run(bin, wd, "fill.prg", text));
    static const char* const parts[] = {"st.dbf", "st.FPT", "st.cdx"};
    char from[1300], to[1300];
    int bad = 0, before = 0, after = 0;
    sh_write(wd, "pack.prg", "USE p EXCLUSIVE\nPACK\n");
    for (int round = 0; round < 12; round++) {
        for (int k = 0; k < 3; k++) {
            snprintf(from, sizeof(from), "%s/%s", wd, parts[k]);
            snprintf(to, sizeof(to), "%s/p%s", wd, parts[k] + 2);
            copy_file(from, to);
        }
        pid_t pid = sh_start(bin, wd, "pack.prg");
        sh_wait_ms(4 + 3 * round);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        char* out = sh_run(bin, wd, "look.prg",
                           "SET TALK OFF\nUSE p EXCLUSIVE\n"
                           "COUNT FOR note = \"memo \" + LTRIM(STR(seq)) TO good\n"
                           "SET ORDER TO TAG ws\n? RECCOUNT() - good, KEYCOUNT() - good, good\n");
        char all[60], packed[60];
        snprintf(all, sizeof(all), "0 0 %d\n", SH_PACK_RECS);
        snprintf(packed, sizeof(packed), "0 0 %d\n", SH_PACK_RECS / 4 * 3);
        if (strcmp(out, all) == 0) {
            before++;
        } else if (strcmp(out, packed) == 0) {
            after++;
        } else {
            printf("  killed after %d ms: %s\n", 4 + 3 * round, out);
            bad++;
        }
        free(out);
    }
    printf("  12 times killed: %d not packed yet, %d packed\n", before, after);
    sh_check(bad == 0, "PACK is killed: the table is either as before or packed");
}

static int shared_mode(const char* bin, const char* fixtures, const char* workroot) {
    char absbin[1200], cwd[600], wd[1100], from[1400], to[1400];
    if (!getcwd(cwd, sizeof(cwd))) {
        perror("getcwd");
        return 1;
    }
    snprintf(absbin, sizeof(absbin), "%s%s%s", bin[0] == '/' ? "" : cwd, bin[0] == '/' ? "" : "/",
             bin);
    mkdir(workroot, 0755); /* may exist */
    snprintf(wd, sizeof(wd), "%s%s%.450s/shared-XXXXXX", workroot[0] == '/' ? "" : cwd,
             workroot[0] == '/' ? "" : "/", workroot);
    if (rx_mkdtemp(wd) != 0) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(from, sizeof(from), "%s/people.dbf", fixtures);
    snprintf(to, sizeof(to), "%s/people.dbf", wd);
    copy_file(from, to);
    sh_writers(absbin, wd);
    sh_txn_crash(absbin, wd);
    sh_pack_crash(absbin, wd);
    printf("shared: %s\n", g_shared_bad ? "FAIL" : "PASS");
    if (!g_shared_bad) {
        rm_rf(wd);
    }
    return g_shared_bad ? 1 : 0;
}

/* ---------------- foxpro (files made by Visual FoxPro and Clipper) ----------------
 * testdata/reference: Reynard has to read them, add to them, and leave indexes
 * that still have FoxPro's layout. */
static int foxpro_mode(const char* bin, const char* dir, const char* workroot) {
    char absbin[1200], cwd[600], wd[1100], from[1400], to[1400];
    if (!getcwd(cwd, sizeof(cwd))) {
        perror("getcwd");
        return 1;
    }
    snprintf(absbin, sizeof(absbin), "%s%s%s", bin[0] == '/' ? "" : cwd, bin[0] == '/' ? "" : "/",
             bin);
    mkdir(workroot, 0755); /* may exist */
    snprintf(wd, sizeof(wd), "%s%s%.450s/foxpro-XXXXXX", workroot[0] == '/' ? "" : cwd,
             workroot[0] == '/' ? "" : "/", workroot);
    if (rx_mkdtemp(wd) != 0) {
        perror("mkdtemp");
        return 1;
    }
    static const char* const files[] = {"types.dbf",
                                        "types.CDX",
                                        "setup.dbf",
                                        "setup.CDX",
                                        "calls.dbf",
                                        "calls.CDX",
                                        "calls.FPT",
                                        "cp1251.dbf",
                                        "go-dbase/employees.dbf",
                                        "go-dbase/employees.CDX",
                                        "go-dbase/employees.FPT",
                                        "go-dbase/EXPENSES.DBC",
                                        "go-dbase/EXPENSES.DCT",
                                        "go-dbase/EXPENSES.DCX",
                                        "go-dbase/TEST.DBF",
                                        "go-dbase/TEST.FPT",
                                        "blipper/CDATA.DBF",
                                        "blipper/CDATA.CDX",
                                        "blipper/BYCODE.IDX"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        const char* base = strrchr(files[i], '/');
        snprintf(from, sizeof(from), "%s/%s", dir, files[i]);
        snprintf(to, sizeof(to), "%s/%s", wd, base ? base + 1 : files[i]);
        copy_file(from, to);
    }
    sh_index_ok(wd, "calls.CDX", 16, "the checker accepts an index made by FoxPro");
    sh_expect(absbin, wd, "read.prg",
              "SET TALK OFF\nUSE types\n? RECCOUNT(), TAG(1), KEY(1), TRIM(contact_t2)\n"
              "USE setup\nSET ORDER TO 1\nSCAN\n? TRIM(key_name), value\nENDSCAN\n"
              "SEEK \"CONTACTS\"\n? FOUND(), value\n"
              "USE calls\n? TAGCOUNT(), KEY(1), KEY(2)\nGO 4\n? call_date, TRIM(subject)\n"
              "? LEN(notes) > 0\n",
              "2 TYPE_ID contact_type_id Buyer\nCALLS 21\nCONTACTS 8\nCONTACT_TYPES 2\nT 8\n"
              "2 call_id contact_id\n01/13/1994 16:10:00 Buy flavored coffees.\nT\n",
              "Reynard reads the tables, memos and indexes");
    sh_expect(
        absbin, wd, "add.prg",
        "SET TALK OFF\nUSE setup\nAPPEND BLANK\nREPLACE key_name WITH \"CITIES\", value WITH 4\n"
        "SET ORDER TO 1\nSCAN\n? TRIM(key_name), value\nENDSCAN\n",
        "CALLS 21\nCITIES 4\nCONTACTS 8\nCONTACT_TYPES 2\n", "and adds a record in index order");
    sh_index_ok(wd, "setup.CDX", 4, "leaving an index in FoxPro's layout");
    /* tags on fields whose full names only the database knows */
    sh_expect(absbin, wd, "names.prg",
              "SET TALK OFF\nUSE employees\n? KEY(2)\nSET ORDER TO TAG department\nSCAN\n"
              "? TRIM(department), TRIM(lastname)\nENDSCAN\nAPPEND BLANK\n"
              "REPLACE department WITH \"Nursery\", lastname WITH \"Pan\"\nSCAN\n"
              "?? TRIM(lastname) + \";\"\nENDSCAN\n?\n",
              "departmentname\nMarketing Buchanan\nPurchasing Leverling\nSales Davolio\n"
              "Buchanan;Pan;Leverling;Davolio;\n",
              "Reynard follows keys on long field names");
    sh_index_ok(wd, "employees.CDX", 4, "and keeps their index right");
    sh_expect(
        absbin, wd, "upper.prg",
        "SET TALK OFF\nUSE test\n? RECCOUNT(), TRIM(prodname), TRIM(desc)\n? FILE(\"test.dbf\")\n"
        "USE expenses.dbc\n? TAGCOUNT(), RECCOUNT()\nLOCATE FOR objecttype = \"Table\"\n"
        "? TRIM(objectname), LEN(property) > 0\n",
        "3 TEST PRODUCT PRODUCT DESCRIPTION\nT\n2 59\nemployees T\n",
        "file names match in any case, as in DOS; databases open as tables");
    sh_expect(absbin, wd, "cyr.prg",
              "SET TALK OFF\nUSE cp1251\nGO 2\n? TRIM(name)\n"
              "REPLACE name WITH \"Аптека\"\n"
              "USE cp1251\nGO 2\n? TRIM(name), LEN(TRIM(name))\n",
              "больничное\nАптека 6\n", "Cyrillic text is read and written");
    sh_expect(
        absbin, wd, "idx.prg",
        "SET TALK OFF\nUSE cdata\nSET ORDER TO TAG bynval\nSCAN\n?? TRIM(code) + "
        "\";\"\nENDSCAN\n?\n"
        "COPY STRUCTURE TO four\nUSE four\n"
        "APPEND BLANK\nREPLACE code WITH \"DELTA\"\nAPPEND BLANK\nREPLACE code WITH \"ALPHA\"\n"
        "APPEND BLANK\nREPLACE code WITH \"CHARLIE\"\nAPPEND BLANK\n"
        "REPLACE code WITH \"BRAVO\"\nSET INDEX TO bycode\nSCAN\n?? TRIM(code) + "
        "\";\"\nENDSCAN\n?\n"
        "SEEK \"CHARLIE\"\n? FOUND(), RECNO()\n",
        "BRAVO;ALPHA;CHARLIE;\nALPHA;BRAVO;CHARLIE;DELTA;\nT 3\n",
        "Reynard uses an .IDX file made by another program");
    printf("foxpro: %s\n", g_shared_bad ? "FAIL" : "PASS");
    if (!g_shared_bad) {
        rm_rf(wd);
    }
    return g_shared_bad ? 1 : 0;
}

/* ---------------- scrcheck (M7 gate: .SCR round-trip + .RSO + codegen) ---------------- */

static int filter_scr(const struct dirent* d) {
    size_t n = strlen(d->d_name);
    return n > 4 && strcmp(d->d_name + n - 4, ".scr") == 0;
}

static int scrcheck(const char* dir, const char* workroot) {
    char absroot[1000];
    abs_path(workroot, absroot, sizeof(absroot));
    mkdir(absroot, 0755);
    struct dirent** names = NULL;
    int n = scandir(dir, &names, filter_scr, NULL);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(names[i]->d_name, names[j]->d_name) > 0) {
                struct dirent* t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    int ran = 0;
    for (int i = 0; i < n; i++) {
        char base[1100], scrp[1200], goldp[1200];
        snprintf(base, sizeof(base), "%s/%s", dir, names[i]->d_name);
        base[strlen(base) - 4] = '\0';
        snprintf(scrp, sizeof(scrp), "%s.scr", base);
        snprintf(goldp, sizeof(goldp), "%s.prg.golden", base);
        char wd[1100];
        snprintf(wd, sizeof(wd), "%s/scr-XXXXXX", absroot);
        if (rx_mkdtemp(wd) != 0) {
            perror("mkdtemp");
            failures++;
            continue;
        }
        ran++;
        char rt[1200], rso[1200], rt2[1200], prg[1200];
        snprintf(rt, sizeof(rt), "%s/rt.scr", wd);
        snprintf(rso, sizeof(rso), "%s/x.rso", wd);
        snprintf(rt2, sizeof(rt2), "%s/rt2.scr", wd);
        snprintf(prg, sizeof(prg), "%s/x.prg", wd);
        char diff[300] = "";
        int bad = 0;
        scr_file sf;
        int rc = scrf_load(scrp, &sf);
        if (rc != R_OK) {
            snprintf(diff, sizeof(diff), "load failed rc=%d", rc);
            bad = 1;
        } else {
            /* 1. .SCR text round-trip must be byte-identical */
            if (scrf_save(rt, &sf) != R_OK || cmp_files(scrp, rt, diff, sizeof(diff)) != 0) {
                if (!diff[0]) {
                    snprintf(diff, sizeof(diff), "save failed");
                }
                bad = 1;
            }
            /* 2. .RSO compile + load must serialize identically */
            if (!bad && (scrf_compile(rso, &sf) != R_OK)) {
                snprintf(diff, sizeof(diff), "rso compile failed");
                bad = 1;
            }
            if (!bad) {
                scr_file sf2;
                if (scrf_load_rso(rso, &sf2) != R_OK) {
                    snprintf(diff, sizeof(diff), "rso load failed");
                    bad = 1;
                } else if (scrf_save(rt2, &sf2) != R_OK ||
                           cmp_files(rt, rt2, diff, sizeof(diff)) != 0) {
                    if (!diff[0]) {
                        snprintf(diff, sizeof(diff), "rso round-trip differs");
                    }
                    bad = 1;
                    scrf_free(&sf2);
                } else {
                    scrf_free(&sf2);
                }
            }
            /* 3. codegen snapshot */
            if (!bad) {
                strbuf sb;
                sb_init(&sb);
                if (scrf_generate(&sf, &sb) != R_OK) {
                    snprintf(diff, sizeof(diff), "generate failed");
                    bad = 1;
                } else {
                    FILE* f = fopen(prg, "w");
                    if (!f || fwrite(sb.buf ? sb.buf : "", 1, sb.len, f) != sb.len) {
                        snprintf(diff, sizeof(diff), "prg write failed");
                        bad = 1;
                    }
                    if (f) {
                        fclose(f);
                    }
                    sb_free(&sb);
                }
                if (!bad && access(goldp, F_OK) == 0 &&
                    cmp_files(prg, goldp, diff, sizeof(diff)) != 0) {
                    bad = 1;
                }
            }
            scrf_free(&sf);
        }
        if (bad) {
            printf("FAIL %s: %s\n", names[i]->d_name, diff);
            failures++;
        } else {
            printf("PASS %s\n", names[i]->d_name);
        }
        rm_rf(wd);
        free(names[i]);
    }
    free(names);
    printf("scrcheck: %d cases, %d failures\n", ran, failures);
    return failures ? 1 : 0;
}

/* ---------------- rptcheck (M8 gate: emitter determinism) ---------------- */

static int filter_frm(const struct dirent* d) {
    size_t n = strlen(d->d_name);
    return (n > 4 && strcmp(d->d_name + n - 4, ".frm") == 0) ||
           (n > 4 && strcmp(d->d_name + n - 4, ".rlb") == 0);
}

static int rptcheck(const char* dir, const char* bin, const char* fixtures, const char* workroot) {
    char absbin[1200], absroot[1000];
    abs_path(bin, absbin, sizeof(absbin));
    abs_path(workroot, absroot, sizeof(absroot));
    mkdir(absroot, 0755);
    struct dirent** names = NULL;
    int n = scandir(dir, &names, filter_frm, NULL);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(names[i]->d_name, names[j]->d_name) > 0) {
                struct dirent* t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    int ran = 0;
    for (int i = 0; i < n; i++) {
        char base[1100];
        snprintf(base, sizeof(base), "%s/%s", dir, names[i]->d_name);
        size_t bl = strlen(base);
        int is_label = strcmp(base + bl - 4, ".rlb") == 0;
        base[bl - 4] = '\0';
        char wd[1100];
        snprintf(wd, sizeof(wd), "%s/rpt-XXXXXX", absroot);
        if (rx_mkdtemp(wd) != 0) {
            perror("mkdtemp");
            failures++;
            continue;
        }
        ran++;
        /* copy fixtures + the form as case.frm/case.rlb */
        struct dirent** fx = NULL;
        int nf = scandir(fixtures, &fx, NULL, alphasort);
        if (nf > 0) {
            for (int k = 0; k < nf; k++) {
                char sp[1400], dp[1400];
                snprintf(sp, sizeof(sp), "%s/%s", fixtures, fx[k]->d_name);
                snprintf(dp, sizeof(dp), "%s/%s", wd, fx[k]->d_name);
                struct stat st;
                if (fx[k]->d_name[0] != '.' && stat(sp, &st) == 0 && S_ISREG(st.st_mode)) {
                    copy_file(sp, dp);
                }
                free(fx[k]);
            }
            free(fx);
        }
        char formpath[1200], dstform[1200];
        snprintf(formpath, sizeof(formpath), "%s.%s", base, is_label ? "rlb" : "frm");
        snprintf(dstform, sizeof(dstform), "%s/case.%s", wd, is_label ? "rlb" : "frm");
        copy_file(formpath, dstform);
        /* driver program: run the form to every emitter */
        char prg[1200];
        snprintf(prg, sizeof(prg), "%s/case.prg", wd);
        FILE* pf = fopen(prg, "w");
        fprintf(pf, "USE people\n%s FORM case TO FILE out.txt\n", is_label ? "LABEL" : "REPORT");
        fprintf(pf, "%s FORM case TO FILE out.ps\n", is_label ? "LABEL" : "REPORT");
        fprintf(pf, "%s FORM case TO FILE out.pdf\n", is_label ? "LABEL" : "REPORT");
        fprintf(pf, "%s FORM case TO FILE out.html\n", is_label ? "LABEL" : "REPORT");
        fprintf(pf, "%s FORM case TO FILE out.csv\n", is_label ? "LABEL" : "REPORT");
        fclose(pf);
        char outp[1200], errp[1200];
        snprintf(outp, sizeof(outp), "%s/out.txt.log", wd);
        snprintf(errp, sizeof(errp), "%s/err.txt", wd);
        pid_t pid = fork();
        if (pid == 0) {
            if (chdir(wd) != 0) {
                _exit(99);
            }
            setenv("HOME", wd, 1);
            FILE* fe = freopen(errp, "w", stderr);
            (void)fe;
            execl(absbin, "reynard", "-t", "-o", "stdout.txt", "case.prg", (char*)NULL);
            _exit(127);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        int bad = 0;
        char diff[300] = "";
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            size_t ne;
            char* e = read_file(errp, &ne);
            snprintf(diff, sizeof(diff), "run failed; stderr: %s", e ? e : "(none)");
            free(e);
            bad = 1;
        }
        /* compare: .txt.golden byte-exact; .ps/.pdf/.html/.csv.<sha256> hash-stable */
        static const char* exts[5] = {"txt", "ps", "pdf", "html", "csv"};
        for (int ei = 0; ei < 5 && !bad; ei++) {
            char gp[1200], op[1200];
            snprintf(gp, sizeof(gp), "%s.%s.golden", base, exts[ei]);
            snprintf(op, sizeof(op), "%s/out.%s", wd, exts[ei]);
            if (access(gp, F_OK) != 0) {
                continue; /* no golden for this emitter */
            }
            if (ei == 0) {
                if (cmp_files(op, gp, diff, sizeof(diff)) != 0) {
                    bad = 1;
                }
            } else {
                /* hash compare: golden holds the sha256 hex of the output */
                size_t gn = 0;
                char* want = read_file(gp, &gn);
                size_t on = 0;
                char* ob = read_file(op, &on);
                uint8_t h[32];
                char hex[65];
                rx_sha256(ob ? ob : "", on, h);
                for (int hi = 0; hi < 32; hi++) {
                    snprintf(hex + hi * 2, 3, "%02x", h[hi]);
                }
                /* trim want */
                size_t wl = gn;
                while (wl &&
                       (want[wl - 1] == '\n' || want[wl - 1] == '\r' || want[wl - 1] == ' ')) {
                    wl--;
                }
                if (!want || strncmp(want, hex, wl < 64 ? wl : 64) != 0 || wl != 64) {
                    snprintf(diff, sizeof(diff), "%s hash mismatch (got %.16s...)", exts[ei], hex);
                    bad = 1;
                }
                free(want);
                free(ob);
            }
        }
        if (bad) {
            printf("FAIL %s: %s\n", names[i]->d_name, diff);
            failures++;
        } else {
            printf("PASS %s\n", names[i]->d_name);
        }
        rm_rf(wd);
        free(names[i]);
    }
    free(names);
    printf("rptcheck: %d cases, %d failures\n", ran, failures);
    return failures ? 1 : 0;
}

/* ---------------- projcheck (M9 9.6 gate: .RPJ -> .RPP -> --run) ---------------- */

static int filter_rpj(const struct dirent* d) {
    size_t n = strlen(d->d_name);
    return n > 4 && strcmp(d->d_name + n - 4, ".rpj") == 0;
}

static int run_child(const char* bin, const char* wd, const char* home, const char* outp,
                     const char* errp, char* const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        if (chdir(wd) != 0) {
            _exit(99);
        }
        setenv("HOME", home, 1);
        char xdg[1400];
        snprintf(xdg, sizeof(xdg), "%s/.cache", home);
        setenv("XDG_CACHE_HOME", xdg, 1);
        FILE* fo = freopen(outp, "w", stdout);
        FILE* fe = freopen(errp, "w", stderr);
        (void)fo;
        (void)fe;
        execv(bin, argv);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

static void sha256_file_hex(const char* path, char out[65]) {
    size_t n;
    char* b = read_file(path, &n);
    uint8_t h[32];
    if (b) {
        rx_sha256(b, n, h);
        free(b);
    } else {
        memset(h, 0, sizeof(h));
    }
    for (int i = 0; i < 32; i++) {
        snprintf(out + i * 2, 3, "%02x", h[i]);
    }
}

static int projcheck(const char* dir, const char* bin, const char* fixtures, const char* workroot) {
    char absbin[1200], absroot[1000];
    abs_path(bin, absbin, sizeof(absbin));
    abs_path(workroot, absroot, sizeof(absroot));
    mkdir(absroot, 0755);
    struct dirent** names = NULL;
    int n = scandir(dir, &names, filter_rpj, NULL);
    if (n < 0) {
        perror("scandir");
        return 1;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(names[i]->d_name, names[j]->d_name) > 0) {
                struct dirent* t = names[i];
                names[i] = names[j];
                names[j] = t;
            }
        }
    }
    int ran = 0;
    for (int i = 0; i < n; i++) {
        char base[1100];
        snprintf(base, sizeof(base), "%s/%s", dir, names[i]->d_name);
        size_t bl = strlen(base);
        base[bl - 4] = '\0'; /* strip .rpj */
        char casename[64];
        const char* slash = strrchr(base, '/');
        snprintf(casename, sizeof(casename), "%.63s", slash ? slash + 1 : base);
        char wd[1100];
        snprintf(wd, sizeof(wd), "%s/proj-XXXXXX", absroot);
        if (rx_mkdtemp(wd) != 0) {
            perror("mkdtemp");
            failures++;
            continue;
        }
        ran++;
        /* copy fixtures + all regular files from the case dir (skip goldens) */
        struct dirent** fx = NULL;
        int nf = scandir(fixtures, &fx, NULL, alphasort);
        if (nf > 0) {
            for (int k = 0; k < nf; k++) {
                char sp[1400], dp[1400];
                snprintf(sp, sizeof(sp), "%s/%s", fixtures, fx[k]->d_name);
                snprintf(dp, sizeof(dp), "%s/%s", wd, fx[k]->d_name);
                struct stat st;
                if (fx[k]->d_name[0] != '.' && stat(sp, &st) == 0 && S_ISREG(st.st_mode)) {
                    copy_file(sp, dp);
                }
                free(fx[k]);
            }
            free(fx);
        }
        struct dirent** cs = NULL;
        int nc = scandir(dir, &cs, NULL, alphasort);
        if (nc > 0) {
            for (int k = 0; k < nc; k++) {
                const char* nm = cs[k]->d_name;
                size_t l = strlen(nm);
                int skip = (l > 7 && strcmp(nm + l - 7, ".golden") == 0) ||
                           (l > 8 && strcmp(nm + l - 8, ".sha256") == 0);
                char sp[1400], dp[1400];
                snprintf(sp, sizeof(sp), "%s/%s", dir, nm);
                snprintf(dp, sizeof(dp), "%s/%s", wd, nm);
                struct stat st;
                if (!skip && nm[0] != '.' && stat(sp, &st) == 0 && S_ISREG(st.st_mode)) {
                    copy_file(sp, dp);
                }
                free(cs[k]);
            }
            free(cs);
        }
        char home[1200];
        snprintf(home, sizeof(home), "%s/home", wd);
        mkdir(home, 0755);
        char buildout[1200], builderr[1200], runout[1200], runerr[1200], rbout[1200], rberr[1200];
        snprintf(buildout, sizeof(buildout), "%s/build.txt", wd);
        snprintf(builderr, sizeof(builderr), "%s/build.err", wd);
        snprintf(runout, sizeof(runout), "%s/run.txt", wd);
        snprintf(runerr, sizeof(runerr), "%s/run.err", wd);
        snprintf(rbout, sizeof(rbout), "%s/rebuild.txt", wd);
        snprintf(rberr, sizeof(rberr), "%s/rebuild.err", wd);
        char rpp[1400], sh[1400];
        snprintf(rpp, sizeof(rpp), "%s/%.63s.rpp", wd, casename);
        snprintf(sh, sizeof(sh), "%s/%.58s-app.sh", wd, casename);

        int bad = 0;
        char diff[300] = "";
        /* 1. BUILD PROJECT */
        char bcmd[600];
        snprintf(bcmd, sizeof(bcmd), "BUILD PROJECT %s FROM %s.rpj", casename, casename);
        char* bargv[] = {(char*)"reynard", (char*)"-t", (char*)"-o", (char*)"build.txt",
                         (char*)"-c",      bcmd,        NULL};
        int rc = run_child(absbin, wd, home, buildout, builderr, bargv);
        if (rc != 0) {
            size_t ne;
            char* e = read_file(builderr, &ne);
            snprintf(diff, sizeof(diff), "build failed rc=%d; stderr: %.200s", rc,
                     e ? e : "(none)");
            free(e);
            bad = 1;
        }
        /* build stdout golden */
        char gp[1300];
        snprintf(gp, sizeof(gp), "%s.build.golden", base);
        if (!bad && access(gp, F_OK) == 0) {
            if (cmp_files(buildout, gp, diff, sizeof(diff)) != 0) {
                bad = 1;
            }
        }
        /* 2. .rpp exists + deterministic sha256 golden */
        if (!bad && access(rpp, F_OK) != 0) {
            snprintf(diff, sizeof(diff), "no %.63s.rpp produced", casename);
            bad = 1;
        }
        snprintf(gp, sizeof(gp), "%s.rpp.sha256", base);
        if (!bad && access(gp, F_OK) == 0) {
            char hex[65];
            sha256_file_hex(rpp, hex);
            size_t gn;
            char* g = read_file(gp, &gn);
            char want[80];
            snprintf(want, sizeof(want), "%s", hex);
            if (!g || strncmp(g, want, 64) != 0) {
                snprintf(diff, sizeof(diff), "rpp sha mismatch: got %.64s want %.64s", hex,
                         g ? g : "(none)");
                bad = 1;
            }
            free(g);
        }
        /* 3. launcher golden */
        snprintf(gp, sizeof(gp), "%s.sh.golden", base);
        if (!bad && access(gp, F_OK) == 0) {
            if (cmp_files(sh, gp, diff, sizeof(diff)) != 0) {
                if (!diff[0]) {
                    snprintf(diff, sizeof(diff), "launcher mismatch");
                }
                bad = 1;
            }
        }
        /* 4. rebuild is a no-op (content-based up-to-date) + same bytes */
        if (!bad) {
            char hex1[65];
            sha256_file_hex(rpp, hex1);
            char rcmd[600];
            snprintf(rcmd, sizeof(rcmd), "BUILD PROJECT %s FROM %s.rpj", casename, casename);
            char* rargv[] = {(char*)"reynard", (char*)"-t", (char*)"-o", (char*)"rebuild.txt",
                             (char*)"-c",      rcmd,        NULL};
            rc = run_child(absbin, wd, home, rbout, rberr, rargv);
            char hex2[65];
            sha256_file_hex(rpp, hex2);
            if (rc != 0 || strcmp(hex1, hex2) != 0) {
                snprintf(diff, sizeof(diff), "rebuild not stable rc=%d", rc);
                bad = 1;
            }
            snprintf(gp, sizeof(gp), "%s.rebuild.golden", base);
            if (!bad && access(gp, F_OK) == 0 && cmp_files(rbout, gp, diff, sizeof(diff)) != 0) {
                bad = 1;
            }
        }
        /* 5. --run executes the packed app */
        if (!bad) {
            char rpparg[400];
            snprintf(rpparg, sizeof(rpparg), "%s.rpp", casename);
            char* runargv[] = {(char*)"reynard", (char*)"-t", (char*)"-o", (char*)"run.txt",
                               (char*)"--run",   rpparg,      NULL};
            rc = run_child(absbin, wd, home, runout, runerr, runargv);
            if (rc != 0) {
                size_t ne;
                char* e = read_file(runerr, &ne);
                snprintf(diff, sizeof(diff), "run failed rc=%d; stderr: %.200s", rc,
                         e ? e : "(none)");
                free(e);
                bad = 1;
            } else {
                snprintf(gp, sizeof(gp), "%s.run.golden", base);
                if (access(gp, F_OK) == 0 && cmp_files(runout, gp, diff, sizeof(diff)) != 0) {
                    bad = 1;
                }
            }
        }
        if (bad) {
            printf("FAIL %s: %s\n", names[i]->d_name, diff);
            failures++;
        } else {
            printf("PASS %s\n", names[i]->d_name);
        }
        rm_rf(wd);
        free(names[i]);
    }
    free(names);
    printf("projcheck: %d cases, %d failures\n", ran, failures);
    return failures ? 1 : 0;
}

/* ---------------- perf gates (spec 11.3, M10) ---------------- */

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* run the child binary in wd with the given argv; returns wall ms and exit code.
   When maxrss_kb is requested, a dedicated watcher process measures the
   child's peak RSS (RUSAGE_CHILDREN would otherwise aggregate every child
   this process has waited for). */
static double run_timed(const char* bin, const char* wd, const char* home, char* const argv[],
                        int* exitcode, long* maxrss_kb) {
    double t0 = now_ms();
    int pipefd[2];
    if (maxrss_kb && pipe(pipefd) != 0) {
        maxrss_kb = NULL;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (maxrss_kb) {
            /* watcher: fork the real child so its rusage is isolated */
            close(pipefd[0]);
            pid_t c = fork();
            if (c == 0) {
                if (chdir(wd) != 0) {
                    _exit(99);
                }
                setenv("HOME", home, 1);
                char xdg[1400];
                snprintf(xdg, sizeof(xdg), "%s/.cache", home);
                setenv("XDG_CACHE_HOME", xdg, 1);
                FILE* fo = freopen("perf-child.out", "w", stdout);
                (void)fo;
                execv(bin, argv);
                _exit(127);
            }
            int st = 0;
            waitpid(c, &st, 0);
            struct rusage ru;
            long rss = 0;
#if defined(__linux__)
            if (getrusage(RUSAGE_CHILDREN, &ru) == 0) {
                rss = ru.ru_maxrss; /* KiB on Linux */
            }
#else
            /* ru_maxrss is hidden on macOS under _POSIX_C_SOURCE; the RSS
               gate (< 8 MB) is enforced on Linux runners. */
            (void)ru;
#endif
            if (write(pipefd[1], &rss, sizeof(rss)) != (ssize_t)sizeof(rss)) {
                /* ignore */
            }
            int ec = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
            if (write(pipefd[1], &ec, sizeof(ec)) != (ssize_t)sizeof(ec)) {
                /* ignore */
            }
            close(pipefd[1]);
            _exit(0);
        }
        if (chdir(wd) != 0) {
            _exit(99);
        }
        setenv("HOME", home, 1);
        char xdg[1400];
        snprintf(xdg, sizeof(xdg), "%s/.cache", home);
        setenv("XDG_CACHE_HOME", xdg, 1);
        FILE* fo = freopen("perf-child.out", "w", stdout);
        (void)fo;
        execv(bin, argv);
        _exit(127);
    }
    int status = 0;
    if (maxrss_kb) {
        close(pipefd[1]);
        long rss = 0;
        int ec = 0;
        if (read(pipefd[0], &rss, sizeof(rss)) == (ssize_t)sizeof(rss) &&
            read(pipefd[0], &ec, sizeof(ec)) == (ssize_t)sizeof(ec)) {
            *maxrss_kb = rss;
            status = ec; /* pack exit code into status */
            waitpid(pid, NULL, 0);
            close(pipefd[0]);
            double ms = now_ms() - t0;
            if (exitcode) {
                *exitcode = status;
            }
            return ms;
        }
        close(pipefd[0]);
    }
    waitpid(pid, &status, 0);
    double ms = now_ms() - t0;
    if (exitcode) {
        *exitcode = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    }
    return ms;
}

static int perf_mode(const char* workroot, const char* bin) {
    char absbin[1200], absroot[1000];
    abs_path(bin, absbin, sizeof(absbin));
    abs_path(workroot, absroot, sizeof(absroot));
    mkdir(absroot, 0755);
    char wd[1100];
    snprintf(wd, sizeof(wd), "%s/perfgate-XXXXXX", absroot);
    if (rx_mkdtemp(wd) != 0) {
        perror("mkdtemp");
        return 1;
    }
    char home[1200];
    snprintf(home, sizeof(home), "%s/home", wd);
    mkdir(home, 0755);
    /* Sanitizer builds are exempt from the wall-clock gates (spec 11.3 gates
       target the release build; the ASan runtime alone costs >20 ms of
       startup). They still run through the same code for memory checking. */
#ifdef HARNESS_SANITIZED
    /* still smoke-run --version once so the timing helper stays exercised */
    {
        char* av[] = {(char*)"reynard", (char*)"--version", NULL};
        int ec = 0;
        run_timed(absbin, wd, home, av, &ec, NULL);
    }
    printf("perf gates: SKIP (sanitizer build; spec 11.3 wall-clock gates run on the release "
           "build)\n");
    rm_rf(wd);
    return 0;
#else
    char dbfpath[1200];
    snprintf(dbfpath, sizeof(dbfpath), "%s/large.dbf", wd);
    if (write_large_dbf(dbfpath) != 0) {
        return 1;
    }
    int bad = 0;

    /* 1. LIST of 100k records to file: > 60 MB/s (spec 11.3) */
    {
        char prg[1200];
        snprintf(prg, sizeof(prg), "%s/list.prg", wd);
        FILE* f = fopen(prg, "w");
        fprintf(f, "USE large\nLIST TO FILE list.txt\n");
        fclose(f);
        char* av[] = {(char*)"reynard", (char*)"-t", (char*)"list.prg", NULL};
        int ec;
        double ms = run_timed(absbin, wd, home, av, &ec, NULL);
        char lp[1200];
        snprintf(lp, sizeof(lp), "%s/list.txt", wd);
        struct stat st;
        double mb = (stat(lp, &st) == 0 ? (double)st.st_size : 0) / (1024.0 * 1024.0);
        double mbs = ms > 0 ? mb / (ms / 1000.0) : 0;
        int ok = ec == 0 && mbs > 60.0;
        printf("perf LIST 100k: %s (%.1f MB in %.1f ms = %.1f MB/s, gate >60)\n",
               ok ? "PASS" : "FAIL", mb, ms, mbs);
        if (!ok) {
            bad = 1;
        }
    }

    /* 2. CDX build of 100k keys: < 2 s (spec 11.3) */
    {
        char prg[1200];
        snprintf(prg, sizeof(prg), "%s/idx.prg", wd);
        FILE* f = fopen(prg, "w");
        fprintf(f, "USE large\nSET TALK OFF\nINDEX ON id TAG id\n");
        fclose(f);
        char* av[] = {(char*)"reynard", (char*)"-t", (char*)"idx.prg", NULL};
        int ec;
        double ms = run_timed(absbin, wd, home, av, &ec, NULL);
        int ok = ec == 0 && ms < 2000.0;
        printf("perf CDX build 100k: %s (%.1f ms, gate <2000 ms)\n", ok ? "PASS" : "FAIL", ms);
        if (!ok) {
            bad = 1;
        }
    }

    /* 3. Program parse: > 5 MB/s (spec 11.3). A ~6 MB comment-heavy .prg is
       lexed+parsed; execution is trivial, so wall time ~= parse time. */
    {
        char prg[1200];
        snprintf(prg, sizeof(prg), "%s/big.prg", wd);
        FILE* f = fopen(prg, "w");
        size_t written = 0;
        while (written < 6u * 1024 * 1024) {
            written += fprintf(f, "* %s\n",
                               "lorem ipsum dolor sit amet consectetur adipiscing elit sed do");
        }
        fprintf(f, "? \"parsed\"\n");
        fclose(f);
        struct stat st;
        stat(prg, &st);
        char* av[] = {(char*)"reynard", (char*)"-t", (char*)"big.prg", NULL};
        int ec;
        double ms = run_timed(absbin, wd, home, av, &ec, NULL);
        double mbs = ms > 0 ? (double)st.st_size / (1024.0 * 1024.0) / (ms / 1000.0) : 0;
        int ok = ec == 0 && mbs > 5.0;
        printf("perf parse: %s (%.1f MB in %.1f ms = %.1f MB/s, gate >5)\n", ok ? "PASS" : "FAIL",
               (double)st.st_size / (1024.0 * 1024.0), ms, mbs);
        if (!ok) {
            bad = 1;
        }
    }

    /* 4. Startup --version: < 20 ms (spec 11.3), best of 5 */
    {
        double best = 1e9;
        for (int i = 0; i < 5; i++) {
            char* av[] = {(char*)"reynard", (char*)"--version", NULL};
            int ec;
            double ms = run_timed(absbin, wd, home, av, &ec, NULL);
            if (ms < best) {
                best = ms;
            }
        }
        int ok = best < 20.0;
        printf("perf startup --version: %s (%.2f ms best of 5, gate <20 ms)\n",
               ok ? "PASS" : "FAIL", best);
        if (!ok) {
            bad = 1;
        }
    }

    /* 5. RSS batch: < 8 MB (spec 11.3). Sanitizer builds are exempt (ASan
       runtime alone exceeds the budget). */
#ifdef HARNESS_SANITIZED
    printf("perf RSS batch: SKIP (sanitizer build)\n");
#else
    {
        char* av[] = {(char*)"reynard", (char*)"-t", (char*)"-c", (char*)"? 1+1", NULL};
        int ec;
        long rss = 0;
        run_timed(absbin, wd, home, av, &ec, &rss);
        double mb = rss / 1024.0;
        int ok = ec == 0 && mb < 8.0;
        printf("perf RSS batch: %s (%.1f MB, gate <8 MB)\n", ok ? "PASS" : "FAIL", mb);
        if (!ok) {
            bad = 1;
        }
    }
#endif

    printf("perf gates: %s\n", bad ? "FAIL" : "PASS");
    rm_rf(wd);
    return bad ? 1 : 0;
#endif
}

int main(int argc, char** argv) {
    rx_log_init();
    /* programs under test inherit this: none may wait for the keyboard */
    if (!freopen("/dev/null", "r", stdin)) {
        perror("/dev/null");
        return 1;
    }
    if (argc >= 2 && strcmp(argv[1], "selftest") == 0) {
        int before = failures;
        selftest_mouse();
        selftest_term();
        selftest_cfg();
        if (failures == before) {
            printf("selftest: PASS\n");
            return 0;
        }
        printf("selftest: %d failures\n", failures - before);
        return 1;
    }
    if (argc >= 6 && strcmp(argv[1], "conformance") == 0) {
        return conformance(argv[2], argv[3], argv[4], argv[5]);
    }
    if (argc >= 6 && strcmp(argv[1], "rxp") == 0) {
        return rxp_mode(argv[2], argv[3], argv[4], argv[5]);
    }
    if (argc >= 4 && strcmp(argv[1], "roundtrip") == 0) {
        return roundtrip(argv[2], argv[3]);
    }
    if (argc >= 3 && strcmp(argv[1], "lockrace") == 0) {
        return lockrace(argv[2]);
    }
    if (argc >= 6 && strcmp(argv[1], "golden") == 0) {
        int update = argc >= 7 && strcmp(argv[6], "update") == 0;
        return golden(argv[2], argv[3], argv[4], argv[5], update);
    }
    if (argc >= 4 && strcmp(argv[1], "browseperf") == 0) {
        return browseperf(argv[2], argv[3]);
    }
    if (argc >= 4 && strcmp(argv[1], "perf") == 0) {
        return perf_mode(argv[2], argv[3]);
    }
    if (argc >= 3 && strcmp(argv[1], "cdx") == 0) {
        return cdx_mode(argv[2]);
    }
    if (argc >= 5 && strcmp(argv[1], "shared") == 0) {
        return shared_mode(argv[2], argv[3], argv[4]);
    }
    if (argc >= 5 && strcmp(argv[1], "foxpro") == 0) {
        return foxpro_mode(argv[2], argv[3], argv[4]);
    }
    if (argc >= 4 && strcmp(argv[1], "scrcheck") == 0) {
        return scrcheck(argv[2], argv[3]);
    }
    if (argc >= 6 && strcmp(argv[1], "rptcheck") == 0) {
        return rptcheck(argv[2], argv[3], argv[4], argv[5]);
    }
    if (argc >= 6 && strcmp(argv[1], "projcheck") == 0) {
        return projcheck(argv[2], argv[3], argv[4], argv[5]);
    }
    fprintf(stderr,
            "usage: %s selftest | conformance <dir> <reynard> <fixtures> <workroot>"
            " | rxp <dir> <reynard> <fixtures> <workroot>"
            " | roundtrip <fixtures> <workroot> | lockrace <workroot>"
            " | golden <dir> <reynard> <fixtures> <workroot> [update]"
            " | browseperf <workroot> <reynard> | perf <workroot> <reynard> | cdx <workroot> | "
            "scrcheck <dir> <workroot>\n"
            " | rptcheck <dir> <reynard> <fixtures> <workroot>"
            " | projcheck <dir> <reynard> <fixtures> <workroot>\n",
            argv[0]);
    return 2;
}
