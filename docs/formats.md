# Reynard Binary Formats (spec §8)

Reynard reads and writes standard xBase files byte-compatibly. This
document is the authoritative layout reference; `testdata/reference/`
holds real-tool fixtures with `PROVENANCE.txt` (spec §8.9).

## 1. DBF table file (§8.2)

All integers little-endian.

**Header (32 bytes):**

| Offset | Size | Meaning |
| --- | --- | --- |
| 0 | 1 | version byte: 0x02 dBase II (v1.1), 0x03 dBase III+/Clipper, 0x04 dBase IV, 0x30 FoxPro, 0x31/0x32 VFP, 0x83/0x8B/0xF5 with memo |
| 1 | 3 | last update YYMMDD (binary); the year counts from 1900, in Visual FoxPro tables it is the two-digit year |
| 4 | 4 | record count |
| 8 | 2 | header size (bytes) |
| 10 | 2 | record size (bytes) |
| 12 | 20 | reserved (byte 28 = 1 when the table has a structural .CDX, byte 29 = language driver / code page mark, byte 30 = Reynard transaction stamp, see 3a) |

**Field descriptor (32 bytes each, starting at offset 32, terminated by 0x0D):**
name[11] (NUL-padded), type char at 11, data address at 12 (4, ignored on
read), length at 16, decimal count at 17, flags at 18 (Visual FoxPro), rest
reserved. Versions 0x30-0x32 have 263 more bytes after the 0x0D (the name of
the database the table belongs to); they are kept as they are.

**Record:** 1 delete flag (0x20 intact, 0x2A deleted) + raw field bytes,
contiguous. File ends with 0x1A.

**Field encodings:**

| Type | Storage |
| --- | --- |
| C | space-padded ASCII/code-page bytes, len <= 254 |
| N/F | right-aligned ASCII, len 1-20, dec 0-15; all-blank = 0 |
| D | 8 ASCII `YYYYMMDD`; all spaces = empty date |
| L | 1 byte: `YyTt` true, `NnFf` false, else unset |
| M/G/P | 10 ASCII digits: FPT/DBT block number (4-byte LE integer in Visual FoxPro tables) |
| I | 4-byte LE int32 |
| Y | 8-byte LE int64 scaled by 10000 |
| B | 8-byte IEEE double |
| T | 4-byte LE julian day + 4-byte LE milliseconds since midnight |

**Code page marks (byte 29):** 0x00 none, 0x01 CP437, 0x02 CP850,
0x03/0x57/0xC8 CP1252, 0x64 CP852 (table pending — no conversion +
warning, see DEVIATIONS), 0x65 CP866. Unknown marks: no conversion, one
warning. `SET CODEPAGE` / `REYNARD_CODEPAGE` override session conversion.
Character data converts at the DBF boundary; UTF-8 internally.

## 2. FPT memo (§8.3)

512-byte header block: bytes 0-3 next-free block number (BE), bytes 6-7
block size (BE, power of two 32-65536, default 64), rest reserved. Block
number n occupies bytes [n*bs, (n+1)*bs); the header occupies blocks
0..ceil(512/bs)-1, so the first memo block is ceil(512/bs).
Each block: 4-byte BE type signature (0 text, 1 picture, 2 object),
4-byte BE payload length, payload, zero padding to the block boundary.
Writes update in place when the new memo fits the old allocation, else
extend from the free list (next-free bumped in the header). PACK rewrites
the sidecar from scratch with only live memos. Memo text is stored in the
DBF code page and converted to UTF-8 on read (lazy, on first access).

## 3. DBT memo (§8.3)

512-byte blocks; block 0 is the header with a 4-byte LE next-free block
at offset 0. Reader: payload runs from blk*512 to the first 0x1A
terminator (trailing NUL/0x1A padding stripped when absent). Writer:
append-per-write for compatibility — data + 0x1A, zero-padded to the
512-byte boundary, next-free updated. PACK rewrites the sidecar.

## 3a. RJN transaction journal (§8.6)

`<dbfstem>.RJN`, created by BEGIN TRANSACTION: magic `RJN2`, then entries of a
tag byte, u32le payload length, u32le checksum and the payload. Reading stops
at the first entry that is cut short or fails its checksum.

- `R` u32le recno, u32le count, then that many records as they were
- `A` u32le recno of the first appended record
- `S` i64le memo file size and the 512-byte memo header
- `M` i64le memo file offset and the bytes that were there
- `C` commit marker

An entry is on disk before the write it protects. DBF header byte 30 is set
while a transaction runs. A table with the stamp and without a live owner (see
3b) is rolled back when it is next opened for writing, or by the next writer
that has it open; with the commit marker the changes are kept. `RJN1` journals
of version 1.0.0 are still rolled back. PACK/ZAP are refused inside a
transaction.

PACK and ZAP write complete new files, `<table>.RPK` and `<memo>.RPK`, then a
`RJP1` marker in `<dbfstem>.RJN`, then rename the new files over the old ones.
The next open finishes the renames when it finds the marker, and ignores
leftover `.RPK` files without one.

## 3b. Locks (§8.5)

Advisory fcntl byte-range locks on the DBF file. Record n is locked at offset
100000000 + n; FLOCK covers byte 0 and all record offsets. Just below the
record range Reynard keeps four locks for itself: -1 header (appending, memo
allocation), -2 transaction owner, -3 open mode (shared or exclusive), -4
index files. Linux builds use open-file-description locks. Elsewhere classic
POSIX locks are used, and those have a catch: a process loses its locks on a
file when it closes any other descriptor of the same file, so do not open one
table twice in one program there when other programs write to it.

## 5a. SDF / DELIMITED text export (§8.8)

SDF: fixed-width fields concatenated in field order, CRLF record
terminator; memo/G/B/P fields skipped. DELIMITED: separator `,` (default),
custom char with `WITH c`, space with `WITH BLANK` (unquoted, trailing
blanks trimmed), tab with `WITH TAB`; character fields are double-quoted
with embedded quotes doubled (except WITH BLANK); numeric fields export
trimmed; dates as `YYYYMMDD`; logicals as `T`/`F`; memo fields skipped.
Files are written in the DBF code page. Default extension: `.txt`.
APPEND FROM parses the same layouts back; default extension lookup tries
the name as given, then `.txt` (text) / `.dbf` (tables).

## 4. CDX and IDX indexes (§8.4)

FoxPro's own layout, checked against files made by Visual FoxPro
(`testdata/reference`, ctest `foxpro_files`) and by an independent reader in
the test harness. Integers are little-endian unless marked BE.

**Header, 1024 bytes:** root node offset @0 (4), free list @4 (4), key length
@12 (2), options @14 (1: 0x01 unique, 0x08 FOR, 0x20 compact, 0x40 compound,
0x80 directory), descending flag @502 (2), FOR and key expression offsets and
lengths @504-511, key expression then FOR expression as NUL-terminated text
from @512.

**Nodes, 512 bytes:** attributes @0 (2: 1 root, 2 leaf), key count @2 (2),
left sibling @4 (4), right sibling @8 (4), -1 for none.

- Interior node: from @12, per key: key bytes, record number (4, BE), child
  node offset (4, BE).
- Leaf node: free bytes @12 (2), record number mask @14 (4), duplicate and
  trail masks @18 and @19, bits used for each @20-22, bytes per entry @23.
  Entries from @24 pack record number, count of leading bytes shared with the
  previous key and count of trailing pad bytes left out; the rest of each key
  fills the node from its end backwards.

**Compound files (.cdx)** are a compact index of 10-byte tag names whose
"record numbers" are the file offsets of the tag headers. Standalone `.idx`
files are written compact; the older uncompressed `.idx` is read, and becomes
compact when it changes.

**Keys** compare as bytes: characters in the table's code page, blank-padded
and case-sensitive (MACHINE order); numbers, dates and datetimes as big-endian
IEEE doubles with the sign bit flipped (all bits for negative numbers);
integer fields as big-endian with the sign bit flipped.

**Reynard's mark.** FoxPro does not use header bytes 400-407. Reynard keeps
`RX`, a flag and a change counter there. The flag is set before a table
changes and cleared when the index is up to date again. An index found with
the flag and no live writer is rebuilt. FoxPro ignores the mark, so after a
crash open the table in Reynard, or REINDEX, before using it in FoxPro.

The structural index (same stem as the DBF) opens with USE and its first tag
becomes the controlling order. When a `.cdx` cannot be read, the table opens
with NOUPDATE only, so that the index is never left behind.

NTX/NDX: read-only import of uncompressed indexes; other variants give error
303. The `RCDX`/`IDDX` files of Reynard 1.0.0 were not FoxPro indexes. They
are read, and written back in FoxPro's layout on the next change.

## 5. Other formats

- `.RXP` compiled program cache (spec §7.4): magic `RXP1`, version (u32, now
  2), sha256 of the source, statement count (u64), then the parsed statements.
  A file of another version, for another source, or damaged is ignored and
  written again.
- `.SCR` screen / `.RSO` compiled screen, `.RLB` label, `.RPJ` project /
  `.RPP` packed application (zip container with manifest.json) — text
  formats specified here at their milestones (M7-M9).
- Import/export: SDF, DELIMITED [WITH del|BLANK|TAB], XLS (BIFF5) —
  spec §8.8.


## 6. Screen files: .SCR text and .RSO compiled form (spec \u00a79.2, M7)

Not FoxPro .SCX (binary table) \u2014 Reynard uses its own formats.

**.SCR (text, canonical, one directive per line):**

```
REYNARD SCREEN 1
NAME <NAME>
SIZE <h>,<w>
ITEM SAY <r>,<c> SCHEME <n> "<text>"
ITEM GET <r>,<c> VAR <var> [SAY "<label>"] SIZE <h>,<w> [PICTURE "<p>"] [FUNCTION "<f>"] [WHEN <e>] [VALID <e>] [RANGE <a>[,<b>]] [DEFAULT <e>] SCHEME <n>
ITEM BOX <r1>,<c1> TO <r2>,<c2> SCHEME <n>
ITEM LINE <r1>,<c1> TO <r2>,<c2> SCHEME <n>
ITEM BUTTON|RADIO|CHECK|POPUP <r>,<c> PROMPT "<p>" VAR <var> SCHEME <n>
ITEM SPIN <r>,<c> VAR <var> SCHEME <n>
ITEM INVB <r>,<c> SIZE <h>,<w> VAR <var> SCHEME <n>
END
```

The writer emits exactly this field order, so load\u2192save is
byte-identical (gate: harness `scrcheck`). Strings are double-quoted with
`\\` and `\"` escapes. WHEN/VALID/RANGE/DEFAULT are raw expression text
running to the next clause keyword (canonical order WHEN, VALID, RANGE,
DEFAULT, SCHEME).

**.RSO (binary, byte-reproducible):** header 120 bytes \u2014 u32 LE magic
`RRSO` (0x4F535252), u32 LE version=1, name[64] NUL-padded, u32 h, u32 w,
u32 nitems, u32 item record size (896), sha256[32] of the canonical .SCR
bytes; then nitems fixed 896-byte records, all integers LE: u16 type
(SAY=1 GET=2 BOX=3 LINE=4 BUTTON=5 RADIO=6 CHECK=7 POPUP=8 SPIN=9 INVB=10),
u16 row, u16 col, u16 row2, u16 col2, u16 h, u16 w, u16 scheme, then NUL-padded
strings at fixed offsets: text[256] @16, var[64] @272, pic[64] @336,
func[16] @400, when[128] @416, valid[128] @544, rang[96] @672, deflt[96]
@768.

**GENERATE SCREEN** emits .PRG: `@ r,c SAY "t"`, `@ r,c [SAY "l"] GET var
SIZE h,w [PICTURE..] [WHEN..] [VALID..] [RANGE..] [DEFAULT..]`,
`@ r1,c1 BOX TO r2,c2`, controls as comments (DEVIATIONS #46), and a final
`READ CYCLE`.


## 7. Report (.FRM) and label (.RLB) text forms (spec \u00a79.3/9.4, M8)

Canonical line-based text (writer emits exactly what the parser accepts;
load\u2192save round-trips byte-identically):

```
REYNARD REPORT 1
NAME <NAME>
PAGE <w>,<h>            # default 80,66
MARGIN <l>,<r>,<t>,<b>
BAND TITLE <height>
BAND PAGEHEADER <height>
BAND GROUPHEADER <height> "<group expr>"
BAND DETAIL <height>
BAND GROUPFOOTER <height> "<group expr>"
BAND PAGEFOOTER <height>
BAND SUMMARY <height>
OBJ TEXT <row>,<col> "<literal>"
OBJ FIELD <row>,<col> <expr>          # raw expression text
OBJ LINE <r>,<c> TO <r2>,<c2>
OBJ BOX <r1>,<c1> TO <r2>,<c2>
VAR <name> SUM|COUNT|AVG|MIN|MAX|NONE <expr> RESET REPORT|PAGE|GROUP [INITIAL <e>]
END
```

Labels (.RLB): `REYNARD LABEL 1`, NAME, `STOCK <name>`,
`SIZE <h>,<w> SPACING <r>,<c> MARGINS <l>,<t>`, then one `BAND DETAIL <h>`
with OBJ lines, `END`. One label per page at runtime (DEVIATIONS #51).

Emitters: TO FILE extension picks text (.txt) / PostScript (.ps) / PDF (.pdf,
minimal writer, base-14 Helvetica, content-hash /ID) / HTML (.html, tables) /
CSV (.csv, detail-band field rows). TO PRINTER spools text to reynard.prn.

## 8. Project files: .RPJ text and .RPP package (spec 9.6, M9)

.RPJ is a line-based text file (keywords case-insensitive, `#` or `*` start a
comment line, values may be "quoted"):

    REYNARD PROJECT 1
    NAME demo
    MAIN main.prg
    PRG main.prg
    MENU app.mpr          # menu-generator source (.mpr = program source)
    SCREEN cust.scr
    REPORT rep.frm
    LABEL tags.rlb
    DBF people.dbf
    END

Paths resolve against the .RPJ's directory. BUILD PROJECT name FROM f.rpj
checks every listed file exists (all missing ones are reported in one
diagnostic), then writes <name>.rpp plus a <name>-app.sh launcher.

.RPP is a ZIP archive with STORED (uncompressed) entries only, written
byte-deterministically: fixed DOS date 1980-01-01, no extra fields, entries
in project order, CRC32 per entry (src/util/rpp.c). Layout:

    manifest.json          {"format":"RPP1","name":...,"main":...,
                           "files":[{"path","kind","sha256","size"},...]}
    src/<rel>              raw program/menu source (.prg/.mpr)
    bin/<stem>.rxp         RXP1 compiled blob (sha256 of its source as hash)
    res/<rel>              raw .scr/.frm/.rlb
    data/<rel>             raw .dbf
    data/dictionary.json   {"databases":[{"file","sha256","fields":[...]}]}

`reynard --run app.rpp` runs bin/<main-stem>.rxp (source fallback), registers
all src/ entries as packed sources (DO finds them), and extracts res/ and data/
into $XDG_CACHE_HOME/reynard/rpp/<sha256-of-rpp>/ which is prepended to
SET PATH. Rebuilds skip when every source sha256 in manifest.json matches
(content-based recompile; keeps builds byte-reproducible).
