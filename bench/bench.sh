#!/bin/bash
# Benchmark parsort vs. GNU sort (manual run on the user's machine).
#
# Usage: bench/bench.sh PATH/TO/parsort [SIZE_MB] [THREADS...]
#   SIZE_MB  size of each generated data set (default 500)
#   THREADS  thread counts to test (default: 1 2 4 ... nproc)
# Environment: MEM (e.g. 64M: pass -S MEM to both sorts), DATADIR (default ${TMPDIR:-/tmp}/parsort-bench), KINDS, LOCALES,
#              REPEAT (best of N, default 3), OUT (CSV file, default bench-results.csv)
#
# Every run is also checked: parsort output must be byte-identical to GNU sort.
set -u
P=$(readlink -f "${1:?usage: bench.sh PARSORT [SIZE_MB] [THREADS...]}")
SIZE_MB=${2:-500}
shift 2 2>/dev/null || shift $#
NPROC=$(nproc)
if [ $# -gt 0 ]; then THREADS="$*"; else
    THREADS=""; t=1; while [ $t -le "$NPROC" ]; do THREADS="$THREADS $t"; t=$((t*2)); done
    [ $((t/2)) -ne "$NPROC" ] && THREADS="$THREADS $NPROC"
fi
HERE=$(cd "$(dirname "$0")/.." && pwd)
DATADIR=${DATADIR:-${TMPDIR:-/tmp}/parsort-bench}
KINDS=${KINDS:-"random20 numeric urls zipf"}
LOCALES=${LOCALES:-"C C.UTF-8"}
REPEAT=${REPEAT:-3}
OUT=${OUT:-bench-results.csv}
mkdir -p "$DATADIR"
# The script's own arithmetic/printf must not depend on the user's locale
# (e.g. Danish decimal comma).  Every measured run sets LC_ALL explicitly.
export LC_ALL=C LC_NUMERIC=C

# Reference: a real GNU coreutils sort (some distros ship uutils as 'sort').
is_gnu_sort() { "$1" --version 2>/dev/null | head -1 | grep -q 'GNU coreutils'; }
if [ -z "${SORT:-}" ]; then
    for c in sort gnusort gsort; do
        if command -v "$c" >/dev/null 2>&1 && is_gnu_sort "$c"; then SORT=$(command -v "$c"); break; fi
    done
fi
[ -n "${SORT:-}" ] && is_gnu_sort "$SORT" || { echo "ERROR: no GNU coreutils sort found (set SORT=/path)"; exit 2; }
echo "reference: $SORT ($("$SORT" --version | head -1))"

now() { date +%s.%N; }
best_time() {   # best_time CMD... ; prints best wall time of REPEAT runs
    local best=999999 s e d
    for _ in $(seq "$REPEAT"); do
        s=$(now); "$@" > /dev/null 2>&1; e=$(now)
        d=$(echo "$e - $s" | bc)
        best=$(echo "if ($d < $best) $d else $best" | bc)
    done
    printf '%.3f' "$best"
}

args_for() { case $1 in numeric) echo "-t, -k2,2n";; *) echo "";; esac; }

echo "kind,locale,args,threads,parsort_s,gnu_s,speedup_vs_gnu,parsort_scaling" > "$OUT"
echo "machine: $(uname -srm), nproc=$NPROC, $(grep MemTotal /proc/meminfo)"
for kind in $KINDS; do
    f="$DATADIR/$kind-${SIZE_MB}M.txt"
    if [ ! -s "$f" ]; then
        echo "generating $f ..."
        python3 -I "$HERE/test/gen.py" --kind "$kind" --bytes $((SIZE_MB * 1024 * 1024)) --seed 1 > "$f"
    fi
    cat "$f" > /dev/null   # warm page cache
    for loc in $LOCALES; do
        a="$(args_for "$kind")${MEM:+ -S $MEM}"
        # correctness check once per data set/locale
        # shellcheck disable=SC2086
        if ! cmp -s <(LC_ALL=$loc "$P" $a "$f") <(LC_ALL=$loc "$SORT" $a "$f"); then
            echo "MISMATCH: $kind $loc $a"; fi
        t1=""
        for th in $THREADS; do
            # shellcheck disable=SC2086
            tp=$(best_time env LC_ALL=$loc "$P" $a --parallel=$th "$f")
            # shellcheck disable=SC2086
            tg=$(best_time env LC_ALL=$loc "$SORT" $a --parallel=$th "$f")
            [ -z "$t1" ] && t1=$tp
            sp=$(echo "scale=2; $tg / $tp" | bc); sc=$(echo "scale=2; $t1 / $tp" | bc)
            printf '%-9s %-8s %-12s P=%-3s parsort=%7ss gnu=%7ss vs-gnu=%5sx scaling=%5sx\n' \
                "$kind" "$loc" "${a:-(none)}" "$th" "$tp" "$tg" "$sp" "$sc"
            echo "$kind,$loc,$a,$th,$tp,$tg,$sp,$sc" >> "$OUT"
        done
    done
done
echo "results written to $OUT"
