# Quality Plan and Status (spec §11/§12)

## Binding standards

- C17, zero compiler warnings under `-Wall -Wextra -Wpedantic`
  (`-DRX_WERROR=on` in CI), sanitizer-clean (ASan+UBSan per commit on
  Linux/macOS in CI; valgrind weekly; MSan monthly).
- 4-space indent, K&R braces, snake_case, 100-column limit;
  `.editorconfig` + `.clang-format` checked in and enforced in CI.
- Every public function has a doxygen comment; every module has a
  README one-pager; every milestone updates CHANGELOG.md.
- License header in every file; REUSE.toml checked in CI.
- No `#if 0`; feature flags live in flags.h with an issue number.

## Verification (current status at M10 / v1.0.0)

- `ctest --test-dir build` (and the ASan+UBSan+LSan build on Linux): 14 tests:
  harness selftest, 106 conformance cases (each run from source and again from
  its compiled `.rxp`), DBF round trips, RXP cache, lockrace, shared tables
  with killed programs, files made by Visual FoxPro, golden screens, browse
  and spec §11.3 perf gates, report emitters, screen round trips, CDX engine,
  project manager.
- Both build systems (`CMakeLists.txt`, `Makefile.simple`) build with zero
  warnings under `-Wall -Wextra -Wpedantic` in Debug (CI, `-DRX_WERROR=on`)
  and Release; ASan/UBSan clean per commit on ubuntu + macOS, gcc + clang.
- Performance gates (spec §11.3, `reynard-harness perf`): LIST 100k
  141.7 MB/s (gate >60), CDX build 100k 0.66 s (gate <2 s), parse 55 MB/s
  (gate >5), `--version` startup 5.5 ms (gate <20 ms), batch RSS 2.3 MB
  (gate <8 MB). Sanitizer builds skip the wall-clock gates (DEVIATIONS 61).
- CI topology: ubuntu runs as a gcc x clang matrix; the two macOS legs
  run sequentially in one `build-test-macos` job because three parallel
  macos-latest jobs got one job evicted from the runner queue (observed as
  `cancelled`); coverage is unchanged (macOS gcc AND clang).
- Sanitizers: ASan+UBSan per commit (ci.yml build-test + build-test-macos, both OS x both CC);
  valgrind memcheck weekly, including the reynard processes the harness
  starts (`.github/workflows/valgrind.yml`);
  MSan monthly (`.github/workflows/msan.yml`); daily soak loop
  (`.github/workflows/soak.yml`, 6 h Actions cap, DEVIATIONS 63).
- Static analysis: cppcheck (`--enable=warning,performance,portability`,
  XML report) and clang-tidy (`run-clang-tidy`) run in the advisory
  `static-analysis` CI job with reports uploaded as artifacts
  (DEVIATIONS 70). Current known advisory findings: gcc `-Wmaybe-uninitialized`
  in `src/lang/cmds_form.c` under `-O2` without `-Werror` was fixed at M10;
  remaining cppcheck notes are style-level (long functions in the VM) and
  tracked as follow-ups.
- Fuzzing: seven libFuzzer targets in `tests/fuzz` behind `-DENABLE_FUZZ=on`
  (Clang): tables, memos, indexes, journals, compiled programs, packaged
  applications, program text. `tests/fuzz/make_seeds.sh` writes the starting
  corpus with the build under test, so it always has the current formats. The
  CI `fuzz` job runs each for up to three minutes under ASan+UBSan and fails
  on any crash, leak or hang.
- Formatting/licensing: `.clang-format` (pinned clang-format 23.1.5) +
  `.editorconfig` enforced by the CI `format` job
  (`scripts/check_editorconfig.py`); `reuse lint` clean
  (BSD-2-Clause; the FoxPro reference files are MIT).
- Docs: Doxygen via `make docs` / `cmake --build build --target docs`
  (Doxyfile); CI `docs` job runs `scripts/check_doxygen_public.py`
  (100% of include/reynard/*.h declarations documented), builds HTML and
  publishes to the `docs` branch best-effort + artifact.
- Packaging: CPack DEB/RPM/TGZ/ZIP plus `packaging/` recipes (debian, rpm,
  BSD ports, Homebrew, Alpine/musl, macOS universal2 zip); DEB/TGZ payload
  verified locally, all artifacts built+uploaded by the CI `package` job.
