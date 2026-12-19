#!/bin/bash
# Test parsort GNU sort option compatibility against LC_ALL=C sort.
# Usage: ./test-options.sh /path/to/parsort
set -u

P=${1:-parsort}
PASS=0; FAIL=0

col() { printf '%-44s' "$1"; }

# Compare parsort output against GNU sort for the same input and options.
check() {
    local name=$1 input=$2 pargs=$3 sargs=$4
    local actual expected
    actual=$(printf '%s' "$input"   | LC_ALL=C "$P"    $pargs 2>/dev/null); prc=$?
    expected=$(printf '%s' "$input" | LC_ALL=C sort $sargs 2>/dev/null)
    if [ $prc -ne 0 ]; then
        col "$name"; echo "FAIL (parsort exited $prc)"
        FAIL=$((FAIL+1)); return
    fi
    if [ "$actual" = "$expected" ]; then
        col "$name"; echo "PASS"
        PASS=$((PASS+1))
    else
        col "$name"; echo "FAIL"
        echo "  expected: $(printf '%s\n' "$expected" | head -4 | tr '\n' '|')"
        echo "  actual:   $(printf '%s\n' "$actual"   | head -4 | tr '\n' '|')"
        FAIL=$((FAIL+1))
    fi
}

# Verify output is sorted and has the right number of unique lines (for -u tests).
check_unique() {
    local name=$1 input=$2 pargs=$3 sargs=$4
    local actual expected_count expected_sorted
    actual=$(printf '%s' "$input" | LC_ALL=C "$P" $pargs 2>/dev/null); prc=$?
    if [ $prc -ne 0 ]; then
        col "$name"; echo "FAIL (parsort exited $prc)"
        FAIL=$((FAIL+1)); return
    fi
    # Verify: same set of unique lines as GNU sort -u
    expected_sorted=$(printf '%s' "$input" | LC_ALL=C sort $sargs 2>/dev/null)
    if [ "$actual" = "$expected_sorted" ]; then
        col "$name"; echo "PASS"
        PASS=$((PASS+1))
    else
        col "$name"; echo "FAIL"
        echo "  expected: $(printf '%s\n' "$expected_sorted" | head -4 | tr '\n' '|')"
        echo "  actual:   $(printf '%s\n' "$actual"          | head -4 | tr '\n' '|')"
        FAIL=$((FAIL+1))
    fi
}

# Test -z: convert NUL-terminated input to newline for comparison.
check_z() {
    local name=$1 input_nl=$2 pargs=$3 sargs=$4
    local input actual expected
    input=$(printf '%s' "$input_nl" | tr '\n' '\0')
    actual=$(printf '%s' "$input"   | LC_ALL=C "$P"    $pargs 2>/dev/null | tr '\0' '\n')
    expected=$(printf '%s' "$input" | LC_ALL=C sort $sargs 2>/dev/null    | tr '\0' '\n')
    if [ "$actual" = "$expected" ]; then
        col "$name"; echo "PASS"
        PASS=$((PASS+1))
    else
        col "$name"; echo "FAIL"
        echo "  expected: $(printf '%s\n' "$expected" | head -4 | tr '\n' '|')"
        echo "  actual:   $(printf '%s\n' "$actual"   | head -4 | tr '\n' '|')"
        FAIL=$((FAIL+1))
    fi
}

# Test -c/-C: verify exit code; optionally verify silence.
check_c() {
    local name=$1 input=$2 pargs=$3 want_exit=$4 want_silent=${5:-0}
    local out
    out=$(printf '%s' "$input" | LC_ALL=C "$P" $pargs 2>&1)
    local got=$?
    if [ $got -ne $want_exit ]; then
        col "$name"; echo "FAIL (expected exit $want_exit, got $got)"
        FAIL=$((FAIL+1)); return
    fi
    if [ $want_silent -eq 1 ] && [ -n "$out" ]; then
        col "$name"; echo "FAIL (expected no output, got: $out)"
        FAIL=$((FAIL+1)); return
    fi
    col "$name"; echo "PASS"
    PASS=$((PASS+1))
}

# ── Test data ──────────────────────────────────────────────────────────────────

# Mixed-case data, NO two strings are case-insensitively equal — unambiguous for -f
WORDS_F="Cherry
Apple
date
FIG
BANANA"

# Data with exact duplicates for -u tests (all same case, so no -f ambiguity)
WORDS_DUP="banana
apple
cherry
date
apple
banana
cherry"

# Mixed-case with case-exact duplicates for -fu (each word appears with one casing only)
WORDS_FU="Cherry
apple
Date
apple
cherry
Date"

# Numeric and float data
NUMS="10
2
100
20
3
-5
0"

FLOATS="3.14
-2.7
100.0
0
1e3
-inf
NaN"

BLANKS="  zebra
apple
  mango
banana"

SORTED="apple
banana
cherry
date"

UNSORTED="cherry
apple
date
banana"

# ── Basic sort ─────────────────────────────────────────────────────────────────
echo "=== Basic sort ==="
check "plain sort"                   "$WORDS_DUP"  ""               ""

# ── -r / --reverse ─────────────────────────────────────────────────────────────
echo "=== Reverse (-r / --reverse) ==="
check "-r"                           "$WORDS_DUP"  "-r"             "-r"
check "--reverse"                    "$WORDS_DUP"  "--reverse"      "-r"

# ── -u / --unique ──────────────────────────────────────────────────────────────
echo "=== Unique (-u / --unique) ==="
check_unique "-u"                    "$WORDS_DUP"  "-u"             "-u"
check_unique "--unique"              "$WORDS_DUP"  "--unique"       "-u"
check_unique "-u identical lines"    "a
a
a
b
b" "-u" "-u"
check_unique "-u single word"        "x
x
x" "-u" "-u"

# ── -n / --numeric-sort ────────────────────────────────────────────────────────
echo "=== Numeric sort (-n / --numeric-sort) ==="
check "-n"                           "$NUMS"   "-n"             "-n"
check "--numeric-sort"               "$NUMS"   "--numeric-sort" "-n"

# ── -g / --general-numeric-sort ───────────────────────────────────────────────
echo "=== General numeric sort (-g / --general-numeric-sort) ==="
check "-g"                           "$FLOATS" "-g"             "-g"
check "--general-numeric-sort"       "$FLOATS" "--general-numeric-sort" "-g"

# ── -f / --ignore-case ────────────────────────────────────────────────────────
# Use WORDS_F which has no case-insensitive duplicates — result is deterministic.
echo "=== Ignore case (-f / --ignore-case) ==="
check "-f"                           "$WORDS_F"  "-f"             "-f"
check "--ignore-case"                "$WORDS_F"  "--ignore-case"  "-f"

# ── -b / --ignore-leading-blanks ──────────────────────────────────────────────
echo "=== Ignore leading blanks (-b / --ignore-leading-blanks) ==="
check "-b"                           "$BLANKS" "-b"             "-b"
check "--ignore-leading-blanks"      "$BLANKS" "--ignore-leading-blanks" "-b"

# ── -u -r combined ────────────────────────────────────────────────────────────
echo "=== Combined flags ==="
check_unique "-ru combined"          "$WORDS_DUP"  "-ru"            "-ru"
check_unique "-rnu combined"         "$NUMS"       "-rnu"           "-rnu"
# -fu: use WORDS_FU with one-casing-per-word so dedup result is unambiguous
check_unique "-fu combined"          "$WORDS_FU"   "-fu"            "-fu"

# ── -s / --stable ─────────────────────────────────────────────────────────────
echo "=== Stable sort (-s / --stable) ==="
check "-s"                           "$WORDS_DUP"  "-s"             "-s"
check "--stable"                     "$WORDS_DUP"  "--stable"       "-s"
check "-rs"                          "$WORDS_DUP"  "-rs"            "-rs"

# ── -z / --zero-terminated ────────────────────────────────────────────────────
echo "=== Zero-terminated (-z / --zero-terminated) ==="
check_z "-z"                         "$WORDS_DUP"  "-z"             "-z"
check_z "--zero-terminated"          "$WORDS_DUP"  "--zero-terminated" "-z"
check_z "-rz combined"               "$WORDS_DUP"  "-rz"            "-rz"

# ── -c / -C / --check ─────────────────────────────────────────────────────────
echo "=== Check mode (-c / -C / --check) ==="
check_c "-c sorted → exit 0"        "$SORTED"   "-c" 0
check_c "-c unsorted → exit 1"      "$UNSORTED" "-c" 1
check_c "-C sorted → exit 0"        "$SORTED"   "-C" 0 1
check_c "-C unsorted → exit 1 silent" "$UNSORTED" "-C" 1 1
check_c "--check sorted → exit 0"   "$SORTED"   "--check" 0
check_c "--check=quiet unsorted → exit 1 silent" "$UNSORTED" "--check=quiet" 1 1

# ── -o / --output ─────────────────────────────────────────────────────────────
echo "=== Output to file (-o / --output) ==="
OUTF=$(mktemp)
printf '%s' "$WORDS_DUP" | LC_ALL=C "$P" -o "$OUTF" 2>/dev/null
expected_out=$(printf '%s' "$WORDS_DUP" | LC_ALL=C sort)
actual_out=$(cat "$OUTF")
rm -f "$OUTF"
if [ "$actual_out" = "$expected_out" ]; then
    col "-o FILE"; echo "PASS"; PASS=$((PASS+1))
else
    col "-o FILE"; echo "FAIL"; FAIL=$((FAIL+1))
fi

OUTF=$(mktemp)
printf '%s' "$WORDS_DUP" | LC_ALL=C "$P" --output="$OUTF" 2>/dev/null
actual_out=$(cat "$OUTF")
rm -f "$OUTF"
if [ "$actual_out" = "$expected_out" ]; then
    col "--output=FILE"; echo "PASS"; PASS=$((PASS+1))
else
    col "--output=FILE"; echo "FAIL"; FAIL=$((FAIL+1))
fi

# ── --sort-algo ───────────────────────────────────────────────────────────────
echo "=== --sort-algo ==="
n_algos=$(LC_ALL=C "$P" --sort-algo list 2>/dev/null | wc -l)
if [ "$n_algos" -ge 6 ]; then
    col "--sort-algo list (>=6 algos)"; echo "PASS"; PASS=$((PASS+1))
else
    col "--sort-algo list"; echo "FAIL (got $n_algos algos)"; FAIL=$((FAIL+1))
fi

SMALL="banana
apple
cherry
date"
while IFS=$'\t' read -r algo _rest; do
    actual=$(printf '%s' "$SMALL" | LC_ALL=C "$P" --sort-algo "$algo" 2>/dev/null)
    expected=$(printf '%s' "$SMALL" | LC_ALL=C sort)
    if [ "$actual" = "$expected" ]; then
        col "--sort-algo $algo"; echo "PASS"; PASS=$((PASS+1))
    else
        col "--sort-algo $algo"; echo "FAIL"; FAIL=$((FAIL+1))
    fi
done < <(LC_ALL=C "$P" --sort-algo list 2>/dev/null)

LC_ALL=C "$P" --sort-algo nonexistent /dev/null 2>/dev/null
if [ $? -ne 0 ]; then
    col "--sort-algo unknown → non-zero exit"; echo "PASS"; PASS=$((PASS+1))
else
    col "--sort-algo unknown → non-zero exit"; echo "FAIL"; FAIL=$((FAIL+1))
fi

# ── --workers ─────────────────────────────────────────────────────────────────
echo "=== --workers ==="
check "--workers 1"    "$WORDS_DUP" "--workers 1"   ""
check "--workers 2"    "$WORDS_DUP" "--workers 2"   ""

# ── -S (memory budget) ────────────────────────────────────────────────────────
echo "=== -S (memory budget) ==="
check "-S 10M"         "$WORDS_DUP" "-S 10M"        ""
check "-S 1G"          "$WORDS_DUP" "-S 1G"         ""

# ── Edge cases ────────────────────────────────────────────────────────────────
echo "=== Edge cases ==="
check "empty input"    ""       ""              ""
check "single line"    "hello"  ""              ""
check "single line -r" "hello"  "-r"            "-r"
check_unique "-u all dupes"  "x
x
x" "-u" "-u"

# ── Summary ───────────────────────────────────────────────────────────────────
echo ""
echo "------------------------------------------------------"
printf "PASSED: %d  FAILED: %d  TOTAL: %d\n" $PASS $FAIL $((PASS+FAIL))
[ $FAIL -eq 0 ]
