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
    # MIN_THREADS: first thread count (default 1; 16 for SIZE_MB >= 1000 to keep big runs short)
    if [ "$SIZE_MB" -ge 1000 ]; then MIN_THREADS=${MIN_THREADS:-16}; else MIN_THREADS=${MIN_THREADS:-1}; fi
    [ "$MIN_THREADS" -gt "$NPROC" ] && MIN_THREADS=$NPROC
    THREADS=""; t=$MIN_THREADS; while [ $t -le "$NPROC" ]; do THREADS="$THREADS $t"; t=$((t*2)); done
    case " $THREADS " in *" $NPROC "*) ;; *) THREADS="$THREADS $NPROC";; esac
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

# gen_data KIND SIZE_MB: generate in 16 MB chunks (seed = chunk number), in parallel
# with GNU Parallel if installed, else with background jobs; output order is fixed.
gen_data() {
    local kind=$1 mb=$2 chunk=16 n i
    n=$(( (mb + chunk - 1) / chunk ))
    chunk_bytes() { local r=$(( mb - ($1 - 1) * chunk )); [ $r -gt $chunk ] && r=$chunk; echo $((r * 1024 * 1024)); }
    if command -v parallel >/dev/null 2>&1 && parallel --version 2>/dev/null | grep -q 'GNU parallel'; then
        for i in $(seq 1 "$n"); do echo "$i $(chunk_bytes "$i")"; done |
            parallel -k -j"$NPROC" --colsep ' ' python3 -I "$HERE/test/gen.py" --kind "$kind" \
            --bytes {2} --seed {1}
    else
        local d; d=$(mktemp -d "$DATADIR/gen.XXXXXX")
        for i in $(seq 1 "$n"); do
            python3 -I "$HERE/test/gen.py" --kind "$kind" --bytes "$(chunk_bytes "$i")" --seed "$i" > "$d/$i" &
            [ $((i % NPROC)) -eq 0 ] && wait
        done; wait
        for i in $(seq 1 "$n"); do cat "$d/$i"; done
        rm -rf "$d"
    fi
}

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

MACHINE="$(uname -srm), nproc=$NPROC, $(grep MemTotal /proc/meminfo | tr -s ' '), $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //'), physical cores: $(lscpu -p=core,socket 2>/dev/null | grep -v '^#' | sort -u | wc -l), loadavg: $(cut -d' ' -f1-3 /proc/loadavg), swap used: $(free -m | awk '/Swap/{print $3}') MB"
echo "machine: $MACHINE"
# Columns:
#  parsort_s/gnu_s     best wall time;  speedup_vs_gnu = gnu_s/parsort_s;  parsort_scaling = T(1)/T(P)
#  engine,read_s,sort_s,write_s   parsort's own phase times (PARSORT_VERBOSE) for one extra run
#  io_only_s           parsort with the sort skipped (PARSORT_ENGINE=none): read+split+write = the
#                      part that does not sort (Amdahl: compare with parsort_s)
#  cat_s               cat FILE > /dev/null (raw read from page cache, single thread)
#  runs_s              parsort with PARSORT_PSS=runs (P sequential string sorts + parallel merge)
#                      instead of the default pS5 - to decide which strategy to use
GITV=$(cd "$HERE" && git log -1 --format='%h %cd' --date=format:%Y-%m-%dT%H:%M 2>/dev/null)$(cd "$HERE" && git diff --quiet 2>/dev/null || echo ' +dirty')
echo "# machine: $MACHINE" > "$OUT"
echo "# version: parsort git ${GITV:-unknown}; $("$P" --version 2>&1 | head -1); binary $(date -r "$P" +%Y-%m-%dT%H:%M); ref $("$SORT" --version | head -1); size ${SIZE_MB}MB; repeat $REPEAT; date $(date +%Y-%m-%dT%H:%M)" >> "$OUT"
echo "kind,locale,args,threads,parsort_s,gnu_s,speedup_vs_gnu,parsort_scaling,engine,read_s,sort_s,write_s,io_only_s,cat_s,runs_s" >> "$OUT"
for kind in $KINDS; do
    f="$DATADIR/$kind-${SIZE_MB}M-v2.txt"
    if [ ! -s "$f" ]; then
        echo "generating $f ..."
        gen_data "$kind" "$SIZE_MB" > "$f.tmp" && mv "$f.tmp" "$f"
    fi
    cat "$f" > /dev/null   # warm page cache
    tcat=$(best_time cat "$f")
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
            # shellcheck disable=SC2086
            tio=$(best_time env PARSORT_ENGINE=none LC_ALL=$loc "$P" $a --parallel=$th "$f")
            # shellcheck disable=SC2086
            truns=$(best_time env PARSORT_PSS=runs LC_ALL=$loc "$P" $a --parallel=$th "$f")
            # shellcheck disable=SC2086
            ph=$(env PARSORT_VERBOSE=1 LC_ALL=$loc "$P" $a --parallel=$th "$f" 2>&1 >/dev/null | grep 'engine=' | tail -1)
            eng=$(echo "$ph" | sed -n 's/.*engine=\([^ ]*\).*/\1/p')
            rd=$(echo "$ph" | sed -n 's/.*read=\([0-9.]*\)s.*/\1/p')
            so=$(echo "$ph" | sed -n 's/.*sort=\([0-9.]*\)s.*/\1/p')
            wr=$(echo "$ph" | sed -n 's/.*write=\([0-9.]*\)s.*/\1/p')
            sp=$(echo "scale=2; $tg / $tp" | bc); sc=$(echo "scale=2; $t1 / $tp" | bc)
            printf '%-9s %-8s %-12s P=%-3s parsort=%7ss gnu=%7ss vs-gnu=%5sx scaling=%5sx  [%s read=%s sort=%s write=%s io-only=%s cat=%s runs=%s]\n' \
                "$kind" "$loc" "${a:-(none)}" "$th" "$tp" "$tg" "$sp" "$sc" "$eng" "$rd" "$so" "$wr" "$tio" "$tcat" "$truns"
            echo "$kind,$loc,$a,$th,$tp,$tg,$sp,$sc,$eng,$rd,$so,$wr,$tio,$tcat,$truns" >> "$OUT"
        done
    done
done
echo "results written to $OUT"
