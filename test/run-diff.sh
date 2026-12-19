#!/bin/bash
# Differential test suite: parsort vs. GNU sort.
# Usage: test/run-diff.sh PATH/TO/parsort [quick|full]
set -u
P=$(readlink -f "${1:?usage: run-diff.sh PARSORT [quick|full]}")
MODE=${2:-quick}
HERE=$(cd "$(dirname "$0")" && pwd)
SORT=${SORT:-sort}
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
    g=$(LC_ALL=C "$SORT" "$@" < "$T/in" 2>/dev/null | od -An -tx1 | md5sum); gr=${PIPESTATUS[0]}
    p=$(LC_ALL=C "$P"    "$@" < "$T/in" 2>/dev/null | od -An -tx1 | md5sum); pr=${PIPESTATUS[0]}
    if [ "$g" = "$p" ] && [ "$gr" = "$pr" ]; then ok; else bad "$d ($*) gnu_rc=$gr parsort_rc=$pr"; fi
}

echo "== targeted tests"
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
c=$(LC_ALL=C "$P" -R "$T/r" | sort | md5sum); d=$(sort "$T/r" | md5sum)
if [ "$a" = "$b" ] && [ "$c" = "$d" ]; then ok; else bad "-R permutation/determinism"; fi
printf 'a\nb\na\nb\na\n' | LC_ALL=C "$P" -R | uniq | wc -l | grep -qx 2 && ok || bad "-R groups equal keys"

# larger generated inputs, several option sets
python3 -I "$HERE/gen.py" --lines 200000 --kind mixed --seed 7 > "$T/in"
for args in "" "-n" "-k2,2n -t," "-u" "-s -k1,1" "-r -f" "-g" "-h" "-V" "-M" "-b -k3" "-d -u" "-i -r"; do
    # shellcheck disable=SC2086
    same "200k lines" $args
done

echo "== randomised differential tests"
if [ "$MODE" = full ]; then SEEDS="1 2 3 4 5 6 7 8 9 10"; CASES=2000; else SEEDS="1 2"; CASES=400; fi
for s in $SEEDS; do
    if python3 -I "$HERE/difftest.py" "$P" --sort "$SORT" --cases $CASES --seed $s \
            --locales "$LOCALES" ${EXTRA:+--extra "$EXTRA"} ${THREADS:+--threads "$THREADS"}; then ok; else bad "difftest seed $s"; fi
done

echo "== parallel code paths forced on small inputs (PARSORT_TINY_CHUNKS=1)"
for s in $SEEDS; do
    if PARSORT_TINY_CHUNKS=1 python3 -I "$HERE/difftest.py" "$P" --sort "$SORT" --cases $CASES \
            --seed $((s + 100)) --locales "$LOCALES" --threads 1,2,3,4,7; then ok; else bad "difftest tiny seed $s"; fi
done
# large inputs with several thread counts
python3 -I "$HERE/gen.py" --lines 300000 --kind mixed --seed 9 > "$T/in"
for th in 1 2 3 8; do
    for args in "" "-n" "-u" "-s -k2,2" "-r" "-f -u"; do
        # shellcheck disable=SC2086
        same "300k lines --parallel=$th" $args --parallel=$th
    done
done

echo "------------------------------------------------------------"
echo "PASSED: $PASS  FAILED: $FAIL"
[ "$FAIL" -eq 0 ]
