#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2025 The Reynard contributors
#
# Write a starting corpus for every fuzz target: files Reynard itself makes,
# so that the seeds always match the current file formats.
#
# usage: make_seeds.sh <reynard binary> <output directory>
set -eu
[ $# -eq 2 ] || { echo "usage: $0 reynard outdir" >&2; exit 2; }
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
REYNARD="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
mkdir -p "$2"
OUT="$(cd "$2" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
export HOME="$WORK"
for t in dbf memo index journal rxp rpp prg; do
    mkdir -p "$OUT/$t"
done
cp "$ROOT"/testdata/gen/fuzz-seeds/* "$OUT/dbf/"
for f in "$ROOT"/testdata/gen/*.dbf; do
    cp "$f" "$OUT/dbf/gen-$(basename "$f")"
done
cp "$ROOT"/testdata/gen/people.dbf .

# memo and index seeds start with the byte that names the file kind
{ printf '\000'; cat "$ROOT/testdata/gen/memo.fpt"; } > "$OUT/memo/fpt"
{ printf '\001'; cat "$ROOT/testdata/gen/dbtmemo.dbt"; } > "$OUT/memo/dbt"
"$REYNARD" -t -c 'USE people; INDEX ON name TAG byname; INDEX ON UPPER(name) TAG up DESCENDING'
"$REYNARD" -t -c 'USE people; INDEX ON name TO single'
{ printf '\000'; cat people.cdx; } > "$OUT/index/cdx"
{ printf '\001'; cat single.idx; } > "$OUT/index/idx"
rm -f people.cdx

# a journal is only on disk while a transaction runs: copy it from inside one
cat > txn.prg <<'P'
USE people EXCLUSIVE
BEGIN TRANSACTION
REPLACE name WITH "changed"
APPEND BLANK
REPLACE name WITH "new"
FLUSH
COPY TO ready SDF
ACCEPT TO dummy
ROLLBACK
P
mkfifo go
"$REYNARD" -t txn.prg < go > /dev/null &
exec 3> go
n=0
while [ ! -s ready.txt ] && [ $n -lt 50 ]; do
    sleep 0.1
    n=$((n + 1))
done
sleep 0.2
cp people.RJN "$OUT/journal/txn"
echo > go
exec 3>&-
wait

i=0
for f in "$ROOT"/tests/conformance/*.prg; do
    cp "$f" "$OUT/prg/"
    i=$((i + 1))
    if [ $((i % 8)) -eq 0 ]; then
        cp "$f" case.prg
        rm -f case.rxp
        "$REYNARD" -t case.prg < /dev/null > /dev/null 2>&1 || true
        if [ -f case.rxp ]; then
            cp case.rxp "$OUT/rxp/$(basename "$f" .prg)"
        fi
    fi
done
cp "$ROOT"/tests/proj/* .
"$REYNARD" -t -c 'BUILD PROJECT demo' > /dev/null
cp demo.rpp "$OUT/rpp/demo"
