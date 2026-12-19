#!/bin/bash
# Scaling regression test: compares parsort --parallel=1 with --parallel=2 (or
# more) on generated data.  Uses the best of several runs of each phase, and
# conservative thresholds, so it is not flaky on a quiet machine.
# Usage: test/scaling.sh PATH/TO/parsort [THREADS]
set -u
trap 'echo "interrupted" >&2; kill 0 2>/dev/null; exit 130' INT TERM
export LC_ALL=C
P=$(readlink -f "${1:?usage: scaling.sh PARSORT [THREADS]}")
TH=${2:-2}
NP=$(nproc)
if [ "$NP" -lt 2 ]; then echo "SKIP: only $NP CPU"; exit 0; fi
[ "$TH" -gt "$NP" ] && TH=$NP
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/parsort-scal.XXXXXX"); trap 'rm -rf "$T"' EXIT
REPEAT=${REPEAT:-5}
FAIL=0

best_phase() {   # best_phase FIELD THREADS FILE ARGS... -> best value of FIELD (read|sort|write|total)
    local field=$1 th=$2 f=$3; shift 3
    local best=999 v
    for _ in $(seq "$REPEAT"); do
        local s e line
        s=$(date +%s.%N)
        line=$(PARSORT_VERBOSE=1 "$P" "$@" --parallel="$th" "$f" 2>&1 >/dev/null | grep 'engine=' | tail -1)
        e=$(date +%s.%N)
        if [ "$field" = total ]; then v=$(echo "$e - $s" | bc)
        else v=$(echo "$line" | sed -n "s/.*$field=\([0-9.]*\)s.*/\1/p"); fi
        best=$(echo "if ($v < $best) $v else $best" | bc)
    done
    echo "$best"
}

check() {  # check NAME FILE FIELD MIN_SPEEDUP ARGS...
    local name=$1 f=$2 field=$3 min=$4; shift 4
    local t1 tp sp
    t1=$(best_phase "$field" 1 "$f" "$@")
    tp=$(best_phase "$field" "$TH" "$f" "$@")
    sp=$(echo "scale=2; $t1 / $tp" | bc)
    if [ "$(echo "$sp >= $min" | bc)" = 1 ]; then r=PASS; else r=FAIL; FAIL=$((FAIL+1)); fi
    printf '%-4s %-34s %-6s P=1 %6.3fs  P=%d %6.3fs  speedup %5sx (min %sx)\n' "$r" "$name" "$field" "$t1" "$TH" "$tp" "$sp" "$min"
}

python3 -I "$HERE/gen.py" --kind zipf     --bytes 50000000 --seed 1 > "$T/zipf"
python3 -I "$HERE/gen.py" --kind random20 --bytes 50000000 --seed 1 > "$T/rand"
python3 -I "$HERE/gen.py" --kind numeric  --bytes 30000000 --seed 1 > "$T/num"
cat "$T"/* > /dev/null
# thresholds are for 2 threads; measured on a 2 vCPU VM (2026-12-19):
#   read 1.65-1.9x, zipf total 1.5x, key encoding 1.9x
check "read+split (random20 C)"      "$T/rand" read  1.35
check "read+split (zipf C)"          "$T/zipf" read  1.35
check "total (zipf C)"               "$T/zipf" total 1.25
check "sort incl. key encoding (-k2n)" "$T/num" sort 1.35 -t, -k2,2n
check "total (random20 C) no regression" "$T/rand" total 0.95
echo "scaling: $FAIL failure(s)"
[ "$FAIL" -eq 0 ]
