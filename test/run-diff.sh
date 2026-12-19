#!/bin/bash
# Differential test suite: parsort vs. GNU sort.
# Usage: test/run-diff.sh PATH/TO/parsort [quick|full]
set -u
P=$(readlink -f "${1:?usage: run-diff.sh PARSORT [quick|full]}")
MODE=${2:-quick}
HERE=$(cd "$(dirname "$0")" && pwd)
# --- find a real GNU sort (some distros ship uutils/rust "sort" as default) ---
is_gnu_sort() { "$1" --version 2>/dev/null | head -1 | grep -q 'GNU coreutils'; }
if [ -n "${SORT:-}" ]; then
    is_gnu_sort "$SORT" || { echo "ERROR: SORT=$SORT is not GNU coreutils sort:"; "$SORT" --version 2>&1 | head -2; exit 2; }
else
    SORT=""
    for c in sort gnusort gsort /usr/bin/sort /bin/sort /usr/local/bin/gsort; do
        if command -v "$c" >/dev/null 2>&1 && is_gnu_sort "$c"; then SORT=$(command -v "$c"); break; fi
    done
    if [ -z "$SORT" ]; then
        echo "ERROR: no GNU coreutils sort found. 'sort --version' says:"; sort --version 2>&1 | head -2
        echo "Install GNU coreutils (e.g. Ubuntu: apt install coreutils-from-gnu -> 'gnusort')"
        echo "or point SORT=/path/to/gnu/sort."
        exit 2
    fi
fi
echo "reference: $SORT ($("$SORT" --version | head -1))"
[ -n "${LOCPATH:-}" ] && echo "LOCPATH=$LOCPATH"
STEP_TIMEOUT=${STEP_TIMEOUT:-300}     # seconds per test step; a hang is reported as FAIL
FAILDIR=${FAILDIR:-${TMPDIR:-/tmp}/parsort-fail}
rm -rf "$FAILDIR"; mkdir -p "$FAILDIR"
LOCALES=${LOCALES:-C,C.UTF-8}
T=$(mktemp -d "${TMPDIR:-/tmp}/parsort-test.XXXXXX")
trap 'rm -rf "$T"' EXIT
PASS=0; FAIL=0

ok()   { PASS=$((PASS+1)); }
bad()  { FAIL=$((FAIL+1)); echo "FAIL: $*"; }

# same <description> <args...> : compares stdout+exit code on $T/in
same() {
    local d=$1; shift
    local g p gr pr
    g=$(LC_ALL=C timeout "$STEP_TIMEOUT" "$SORT" "$@" < "$T/in" 2>/dev/null | od -An -tx1 | md5sum); gr=${PIPESTATUS[0]}
    p=$(LC_ALL=C timeout "$STEP_TIMEOUT" "$P"    "$@" < "$T/in" 2>/dev/null | od -An -tx1 | md5sum); pr=${PIPESTATUS[0]}
    [ "$pr" = 124 ] && { bad "$d ($*) TIMEOUT after ${STEP_TIMEOUT}s (parsort hang?)"; return; }
    if [ "$g" = "$p" ] && [ "$gr" = "$pr" ]; then ok; else bad "$d ($*) gnu_rc=$gr parsort_rc=$pr"; fi
}

echo "$(date +%T) == targeted tests"
printf 'b\nc\na\nb\n' > "$T/in"
same "plain"
same "multiple files"        "$T/in" "$T/in"
same "stdin dash"            - "$T/in"
same "obsolete +POS"         +1 -2
same "nonexistent file"      "$T/nonexistent"
same "-k0 error"             -k0
same "-t multi error"        -t ab
same "incompatible -nM"      -n -M
printf '3\n1\n2' > "$T/in"
same "missing final newline"
printf '' > "$T/in"
same "empty input"
same "empty input -c"        -c

# -o to the input file itself
printf 'z\ny\nx\n' > "$T/f"; cp "$T/f" "$T/g"
LC_ALL=C "$P" -o "$T/f" "$T/f"; LC_ALL=C "$SORT" -o "$T/g" "$T/g"
if cmp -s "$T/f" "$T/g"; then ok; else bad "-o same as input"; fi

# --files0-from
printf 'b\na\n' > "$T/x1"; printf 'd\nc\n' > "$T/x2"
printf '%s\0%s\0' "$T/x1" "$T/x2" > "$T/list"
if cmp -s <(LC_ALL=C "$SORT" --files0-from="$T/list") <(LC_ALL=C "$P" --files0-from="$T/list"); then ok; else bad "--files0-from"; fi

# -m on sorted inputs
LC_ALL=C sort "$T/x1" > "$T/s1"; LC_ALL=C sort "$T/x2" > "$T/s2"
if cmp -s <(LC_ALL=C "$SORT" -m "$T/s1" "$T/s2") <(LC_ALL=C "$P" -m "$T/s1" "$T/s2"); then ok; else bad "-m"; fi

# -R: output must be a permutation, equal keys adjacent, deterministic with --random-source
seq 1 2000 | sed 's/$/ x/' > "$T/r"; seq 1 500 >> "$T/r"
head -c 4096 /dev/urandom > "$T/rs"
a=$(LC_ALL=C "$P" -R --random-source="$T/rs" "$T/r" | md5sum)
b=$(LC_ALL=C "$P" -R --random-source="$T/rs" "$T/r" | md5sum)
c=$(LC_ALL=C "$P" -R "$T/r" | LC_ALL=C "$SORT" | md5sum); d=$(LC_ALL=C "$SORT" "$T/r" | md5sum)
if [ "$a" = "$b" ] && [ "$c" = "$d" ]; then ok; else bad "-R permutation/determinism"; fi
printf 'a\nb\na\nb\na\n' | LC_ALL=C "$P" -R | uniq | wc -l | grep -qx 2 && ok || bad "-R groups equal keys"

# larger generated inputs, several option sets
python3 -I "$HERE/gen.py" --lines 50000 --kind mixed --seed 7 > "$T/in"
for args in "" "-n" "-k2,2n -t," "-u" "-s -k1,1" "-r -f" "-g" "-h" "-V" "-M" "-b -k3" "-d -u" "-i -r"; do
    # shellcheck disable=SC2086
    same "50k lines" $args
done

echo "$(date +%T) == randomised differential tests"
if [ "$MODE" = full ]; then SEEDS="1 2 3 4 5 6 7 8 9 10"; CASES=2000; else SEEDS="1 2"; CASES=400; fi
for s in $SEEDS; do
    if timeout $((STEP_TIMEOUT * 4)) python3 -I "$HERE/difftest.py" "$P" --sort "$SORT" --keep "$FAILDIR/seed-$s" --cases $CASES --seed $s \
            --locales "$LOCALES" ${EXTRA:+--extra "$EXTRA"} ${THREADS:+--threads "$THREADS"}; then ok; else bad "difftest seed $s"; fi
done

echo "$(date +%T) == parallel code paths forced on small inputs (PARSORT_TINY_CHUNKS=1)"
for s in $SEEDS; do
    if PARSORT_TINY_CHUNKS=1 timeout $((STEP_TIMEOUT * 4)) python3 -I "$HERE/difftest.py" "$P" --sort "$SORT" --keep "$FAILDIR/seed-$s" --cases $CASES \
            --seed $((s + 100)) --locales "$LOCALES" --threads 1,2,3,4,7; then ok; else bad "difftest tiny seed $s"; fi
done
echo "$(date +%T) == external sort (small -S), -T, --batch-size, --compress-program"
EXT_TMP=$T/exttmp; mkdir -p "$EXT_TMP/a" "$EXT_TMP/b" "$EXT_TMP/c"
ZIP=""; for z in zstd gzip; do command -v $z >/dev/null 2>&1 && ZIP="$ZIP $z"; done
EXTCASES=$((CASES / 2))
i=0
for ex in "-S 1K" "-S 300b" "-S 4K -T $EXT_TMP/a -T $EXT_TMP/b -T $EXT_TMP/c" \
          "-S 2K --batch-size 2" "B1:-S 3K --batch-size 2" "B1:-S 1K" \
          "-S 2K --compress-program=$HERE/compress-cat.sh" $(for z in $ZIP; do echo "-S_2K_--compress-program=$z"; done); do
    ex=${ex//_/ }
    envb=""
    case $ex in B1:*) envb="PARSORT_BUCKETS=1"; ex=${ex#B1:};; esac
    i=$((i + 1))
    if env $envb TMPDIR="$EXT_TMP" timeout $((STEP_TIMEOUT * 4)) python3 -I "$HERE/difftest.py" "$P" --sort "$SORT" \
            --keep "$FAILDIR/ext-$i" --cases $EXTCASES --seed $((300 + i)) --locales "$LOCALES" --extra "$ex"; then ok
    else bad "difftest external: $envb $ex"; fi
done
# no temporary files may be left behind
left=$(find "$EXT_TMP" -type f | wc -l)
[ "$left" -eq 0 ] && ok || bad "external sort left $left temporary files in $EXT_TMP"

# sequential tmp I/O only: LD_PRELOAD shim logs seeks/pread/pwrite on tmp files
SK=$T/seekcheck.so
if cc -shared -fPIC -O2 -o "$SK" "$HERE/seekcheck.c" -ldl 2>/dev/null; then
    python3 -I "$HERE/gen.py" --lines 20000 --kind mixed --seed 3 > "$T/sk.in"
    rm -f "$T/sk.log"
    for ex in "-S 4K" "-S 2K --batch-size 2" "-S 8K -k2,2n" "-m"; do
        # shellcheck disable=SC2086
        if [ "$ex" = "-m" ]; then
            LC_ALL=C "$SORT" "$T/sk.in" > "$T/sk.s1"; cp "$T/sk.s1" "$T/sk.s2"
            SEEKCHECK_DIR="$EXT_TMP" SEEKCHECK_LOG="$T/sk.log" LD_PRELOAD="$SK" TMPDIR="$EXT_TMP" \
                LC_ALL=C "$P" -m --batch-size 2 "$T/sk.s1" "$T/sk.s2" "$T/sk.s1" > /dev/null
        else
            SEEKCHECK_DIR="$EXT_TMP" SEEKCHECK_LOG="$T/sk.log" LD_PRELOAD="$SK" TMPDIR="$EXT_TMP" \
                PARSORT_BUCKETS=${PB:-2} LC_ALL=C "$P" $ex "$T/sk.in" > /dev/null
        fi
    done
    n=$( [ -f "$T/sk.log" ] && wc -l < "$T/sk.log" || echo 0)
    [ "$n" -eq 0 ] && ok || { bad "seeks in temporary files: $n (see $FAILDIR/seeks.log)"; cp "$T/sk.log" "$FAILDIR/seeks.log"; }
    # positive control: the shim must see a pread on a file in that directory
    cp "$T/sk.in" "$EXT_TMP/control"; rm -f "$T/sk.log"
    SEEKCHECK_DIR="$EXT_TMP" SEEKCHECK_LOG="$T/sk.log" LD_PRELOAD="$SK" LC_ALL=C "$P" "$EXT_TMP/control" > /dev/null
    [ -s "$T/sk.log" ] && ok || bad "seek-check shim does not work (positive control)"
    rm -f "$EXT_TMP/control"
else
    echo "(no C compiler: seek check skipped)"
fi

# failing / missing compressor: must fail (exit != 0) and leave no temporary files
python3 -I "$HERE/gen.py" --lines 5000 --kind random20 --seed 4 > "$T/cf.in"
for prog in "$HERE/compress-fail.sh" /nonexistent/compressor; do
    TMPDIR="$EXT_TMP" timeout "$STEP_TIMEOUT" "$P" -S 2K --compress-program="$prog" "$T/cf.in" > /dev/null 2>&1; pr=$?
    TMPDIR="$EXT_TMP" timeout "$STEP_TIMEOUT" "$SORT" -S 2K --compress-program="$prog" "$T/cf.in" > /dev/null 2>&1; gr=$?
    left=$(find "$EXT_TMP" -type f | wc -l)
    if [ "$pr" -ne 0 ] && [ "$gr" -ne 0 ] && [ "$left" -eq 0 ]; then ok
    else bad "compressor $prog: parsort rc=$pr gnu rc=$gr, $left tmp files left"; fi
    find "$EXT_TMP" -type f -delete
done

# killed by a signal in the middle of an external sort: no tmp files, no children
python3 -I "$HERE/gen.py" --lines 200000 --kind random20 --seed 5 > "$T/sig.in"
TMPDIR="$EXT_TMP" "$P" -S 64K --compress-program="$HERE/compress-slow.sh" "$T/sig.in" > /dev/null 2>&1 &
pid=$!
sleep 1
kill -TERM $pid 2>/dev/null; wait $pid 2>/dev/null
sleep 0.5
left=$(find "$EXT_TMP" -type f | wc -l)
kids=$(pgrep -f compress-slow.sh | wc -l)
[ "$left" -eq 0 ] && [ "$kids" -eq 0 ] && ok || bad "after SIGTERM: $left tmp files, $kids compressor processes left"
find "$EXT_TMP" -type f -delete

# lines longer than -S, empty input files, missing final newline, low fd limit
python3 -I -c 'import sys; sys.stdout.write("".join(("x"*20000 if i%7==0 else str(i*7919%1000))+"\n" for i in range(300)))' > "$T/long.in"
printf 'b\na' > "$T/nonl.in"; : > "$T/empty.in"
for ex in "-S 1K" "-S 1K -u" "-S 1K -r -s -k1,1"; do
    # shellcheck disable=SC2086
    g=$(LC_ALL=C "$SORT" $ex "$T/long.in" "$T/empty.in" "$T/nonl.in" | md5sum)
    # shellcheck disable=SC2086
    p=$(TMPDIR="$EXT_TMP" LC_ALL=C "$P" $ex "$T/long.in" "$T/empty.in" "$T/nonl.in" | md5sum)
    [ "$g" = "$p" ] && ok || bad "long lines/empty/no-newline files ($ex)"
done
g=$(LC_ALL=C "$SORT" "$T/sig.in" | md5sum)
p=$( (ulimit -n 20; TMPDIR="$EXT_TMP" PARSORT_BUCKETS=1 LC_ALL=C "$P" -S 32K "$T/sig.in") | md5sum)
[ "$g" = "$p" ] && ok || bad "external sort with ulimit -n 20"

echo "$(date +%T) == engine forced: normalized keys (PARSORT_ENGINE=keys) and comparator mode"
for eng in keys compare; do
    if PARSORT_ENGINE=$eng timeout $((STEP_TIMEOUT * 4)) python3 -I "$HERE/difftest.py" "$P" --sort "$SORT" --keep "$FAILDIR/engine-$eng" \
            --cases $CASES --seed 201 --locales "$LOCALES" --threads 1,2,3; then ok; else bad "difftest engine=$eng"; fi
done
UNIT="$(dirname "$P")/unit_keyenc"
if [ -x "$UNIT" ]; then
    echo "$(date +%T) == unit test: key encoding preserves GNU order"
    for loc in ${LOCALES//,/ }; do
        if LC_ALL=$loc timeout "$STEP_TIMEOUT" "$UNIT" 1500 3; then ok; else bad "unit_keyenc $loc"; fi
    done
fi
# large inputs with several thread counts
echo "$(date +%T) == 100k lines, --parallel 1/2/3/8"
python3 -I "$HERE/gen.py" --lines 100000 --kind mixed --seed 9 > "$T/in"
for th in 1 2 3 8; do
    for args in "" "-n" "-u" "-s -k2,2" "-r" "-f -u"; do
        # shellcheck disable=SC2086
        same "100k lines --parallel=$th" $args --parallel=$th
    done
done

echo "------------------------------------------------------------"
if [ "$FAIL" -ne 0 ]; then
    { echo "reference: $SORT"; "$SORT" --version | head -1; uname -a; nproc; locale -a 2>/dev/null | head -50; } > "$FAILDIR/system-info.txt"
    tar czf "$FAILDIR.tar.gz" -C "$(dirname "$FAILDIR")" "$(basename "$FAILDIR")"
    echo "Failing cases collected in: $FAILDIR.tar.gz  (please send this file)"
fi
echo "PASSED: $PASS  FAILED: $FAIL"
[ "$FAIL" -eq 0 ]
