#!/bin/bash
# Benchmark parsort vs. GNU sort (manual run on the user's machine).
#
# Usage: bench/bench.sh PATH/TO/parsort [SIZE_MB] [THREADS...]
#   SIZE_MB  size of each generated data set (default 500)
#   THREADS  thread counts to test (default: 1 2 4 ... nproc)
# Environment: MEM (e.g. 64M: pass -S MEM to both sorts = external sort path),
#              BENCH_COMPRESS (e.g. zstd or gzip: --compress-program for both, with MEM), DATADIR (default ${TMPDIR:-/tmp}/parsort-bench), KINDS, LOCALES,
#              REPEAT (best of N, default 3), OUT (CSV file, default bench-results.csv),
#              PHASES (phase-tree side file, default bench-results-phases.txt),
#              BENCH_CONCURRENT=1: run the measurements of several thread counts at the
#                same time, each pinned (taskset) to its own disjoint set of cores, packed so
#                that the sum of threads <= nproc (default thread list then: 4 8 16 32 + nproc;
#                nproc runs alone).  Faster, but runs share memory bandwidth / page cache,
#                so times can be pessimistic.  BENCH_NPROC overrides nproc (for testing).
#
# Every run is also checked: parsort output must be byte-identical to GNU sort.
set -u
trap 'echo "interrupted" >&2; kill 0 2>/dev/null; exit 130' INT TERM
P=$(readlink -f "${1:?usage: bench.sh PARSORT [SIZE_MB] [THREADS...]}")
SIZE_MB=${2:-500}
shift 2 2>/dev/null || shift $#
NPROC=${BENCH_NPROC:-$(nproc)}
CONC=${BENCH_CONCURRENT:-0}
if [ $# -gt 0 ]; then THREADS="$*"
elif [ "$CONC" = 1 ]; then
    THREADS=""; for t in 4 8 16 32; do [ $t -lt "$NPROC" ] && THREADS="$THREADS $t"; done
    THREADS="$THREADS $NPROC"
else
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
PHASES=${PHASES:-${OUT%.csv}-phases.txt}   # full PARSORT_VERBOSE=2 phase trees per run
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
# run_out MODE OUTFILE CMD... : run CMD with its output going to a real file
#   file: stdout redirected to OUTFILE   o: CMD -o OUTFILE (parallel pwrite)
#   pipe: stdout | cat > OUTFILE         null: /dev/null
run_out() {
    local mode=$1 of=$2; shift 2
    case $mode in
        o)    "$@" -o "$of" 2>/dev/null ;;
        pipe) "$@" 2>/dev/null | cat > "$of" ;;
        null) "$@" > /dev/null 2>&1 ;;
        *)    "$@" > "$of" 2>/dev/null ;;
    esac
    rm -f "$of"
}
best_time() {   # best_time CMD... ; prints best wall time of REPEAT runs (output: $BT_MODE to $BT_OUT)
    local best=999999 s e d
    for _ in $(seq "$REPEAT"); do
        s=$(now); run_out "${BT_MODE:-file}" "${BT_OUT:-/dev/null}" "$@"; e=$(now)
        d=$(echo "$e - $s" | bc)
        best=$(echo "if ($d < $best) $d else $best" | bc)
    done
    printf '%.3f' "$best"
}

args_for() { case $1 in numeric) echo "-t, -k2,2n";; *) echo "";; esac; }

MACHINE="$(uname -srm), nproc=$NPROC, $(grep MemTotal /proc/meminfo | tr -s ' '), $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //'), physical cores: $(lscpu -p=core,socket 2>/dev/null | grep -v '^#' | sort -u | wc -l), loadavg: $(cut -d' ' -f1-3 /proc/loadavg), swap used: $(free -m | awk '/Swap/{print $3}') MB"
echo "machine: $MACHINE"
# Output: parsort_s and gnu_s write stdout to a real file (> FILE in DATADIR, deleted after
# each run); parsort_o_file_s uses -o FILE (parallel pwrite), parsort_pipe_s uses | cat > FILE.
# Columns:
#  parsort_s/gnu_s     best wall time;  speedup_vs_gnu = gnu_s/parsort_s;  parsort_scaling = T(1)/T(P)
#  engine,read_s,sort_s,write_s   parsort's own phase times (PARSORT_VERBOSE) for one extra run
#  io_only_s           parsort with the sort skipped (PARSORT_ENGINE=none): read+split+write = the
#                      part that does not sort (Amdahl: compare with parsort_s)
#  cat_s               cat FILE > /dev/null (raw read from page cache, single thread)
#  runs_s              parsort with PARSORT_PSS=runs (P sequential string sorts + parallel merge)
#                      instead of the default pS5 - to decide which strategy to use
if (cd "$HERE" && git rev-parse --git-dir >/dev/null 2>&1); then
    GITV=$(cd "$HERE" && git log -1 --format='%h %cd' --date=format:%Y-%m-%dT%H:%M 2>/dev/null)$(cd "$HERE" && git diff --quiet 2>/dev/null || echo ' +dirty')
else
    GITV="$(head -1 "$HERE/../VERSION" 2>/dev/null | grep -v Format:) (no git)"
fi
echo "# machine: $MACHINE" > "$OUT"
echo "# version: parsort git ${GITV:-unknown}; $("$P" --version 2>&1 | head -1); binary $(date -r "$P" +%Y-%m-%dT%H:%M); ref $("$SORT" --version | head -1); size ${SIZE_MB}MB; repeat $REPEAT; date $(date +%Y-%m-%dT%H:%M)" >> "$OUT"
if [ "$CONC" = 1 ]; then
    echo "# NOTE: BENCH_CONCURRENT=1 - thread counts were measured at the same time on disjoint pinned cores (shared memory bandwidth/page cache: times may be pessimistic)" >> "$OUT"
fi
echo "kind,locale,args,threads,parsort_s,gnu_s,speedup_vs_gnu,parsort_scaling,engine,read_s,sort_s,write_s,io_only_s,cat_s,runs_s,serial_s,unaccounted_s,cpu_s,minflt,cpus,parsort_o_file_s,parsort_pipe_s" >> "$OUT"
{ echo "# machine: $MACHINE"; echo "# parsort git ${GITV:-unknown}; $("$P" --version 2>&1 | head -1)"; } > "$PHASES"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/parsort-bench.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# CPU ids ordered by NUMA node (so that a contiguous slice stays within a node
# whenever it fits).  With BENCH_NPROC larger than the real CPU count the ids wrap.
mapfile -t CPUS < <(lscpu -p=cpu,node 2>/dev/null | grep -v '^#' | sort -t, -k2,2n -k1,1n | cut -d, -f1)
[ ${#CPUS[@]} -eq 0 ] && mapfile -t CPUS < <(seq 0 $(( $(nproc) - 1 )))
cpu_slice() {   # cpu_slice START COUNT -> "a,b,c"
    local i out=""
    for ((i = $1; i < $1 + $2; i++)); do out="$out${out:+,}${CPUS[$((i % ${#CPUS[@]}))]}"; done
    echo "$out"
}

# measure KIND LOC ARGS TH FILE CPULIST RESULTFILE: all timings for one thread count
measure() {
    local kind=$1 loc=$2 a=$3 th=$4 f=$5 cpus=$6 res=$7
    local pin=""
    [ -n "$cpus" ] && command -v taskset >/dev/null 2>&1 && pin="taskset -c $cpus"
    local tp tg tio truns full ph sm eng rd so wr ser una cpu mf to tpipe
    # output goes to a real file in the data directory (deleted after each run)
    local BT_OUT="$DATADIR/out.$th.$$" BT_MODE=file
    # shellcheck disable=SC2086
    tp=$(best_time env LC_ALL=$loc $pin "$P" $a --parallel=$th "$f")
    # shellcheck disable=SC2086
    tg=$(best_time env LC_ALL=$loc $pin "$SORT" $a --parallel=$th "$f")
    # shellcheck disable=SC2086
    tio=$(best_time env PARSORT_ENGINE=none LC_ALL=$loc $pin "$P" $a --parallel=$th "$f")
    # shellcheck disable=SC2086
    truns=$(best_time env PARSORT_PSS=runs LC_ALL=$loc $pin "$P" $a --parallel=$th "$f")
    # shellcheck disable=SC2086
    to=$(BT_MODE=o best_time env LC_ALL=$loc $pin "$P" $a --parallel=$th "$f")
    # shellcheck disable=SC2086
    tpipe=$(BT_MODE=pipe best_time env LC_ALL=$loc $pin "$P" $a --parallel=$th "$f")
    # shellcheck disable=SC2086
    full=$(env PARSORT_VERBOSE=2 LC_ALL=$loc $pin "$P" $a --parallel=$th "$f" 2>&1 >"$BT_OUT"); rm -f "$BT_OUT"
    # shellcheck disable=SC2086
    fullo=$(env PARSORT_VERBOSE=2 LC_ALL=$loc $pin "$P" $a --parallel=$th -o "$BT_OUT" "$f" 2>&1); rm -f "$BT_OUT"
    # shellcheck disable=SC2086
    fullp=$( { env PARSORT_VERBOSE=2 LC_ALL=$loc $pin "$P" $a --parallel=$th "$f" | cat > "$BT_OUT"; } 2>&1 ); rm -f "$BT_OUT"
    { echo; echo "=== $kind $loc ${a:-(none)} P=$th cpus=${cpus:-any} output: > file"; echo "$full"
      echo; echo "=== $kind $loc ${a:-(none)} P=$th cpus=${cpus:-any} output: -o file"; echo "$fullo"
      echo; echo "=== $kind $loc ${a:-(none)} P=$th cpus=${cpus:-any} output: | cat > file"; echo "$fullp"; } > "$res.phases"
    ph=$(echo "$full" | grep 'engine=' | tail -1)
    sm=$(echo "$full" | grep 'serial_wall=' | tail -1)
    eng=$(echo "$ph" | sed -n 's/.*engine=\([^ ]*\).*/\1/p')
    rd=$(echo "$ph" | sed -n 's/.*read=\([0-9.]*\)s.*/\1/p')
    so=$(echo "$ph" | sed -n 's/.*sort=\([0-9.]*\)s.*/\1/p')
    wr=$(echo "$ph" | sed -n 's/.*write=\([0-9.]*\)s.*/\1/p')
    ser=$(echo "$sm" | sed -n 's/.*serial_wall=\([0-9.]*\).*/\1/p')
    una=$(echo "$sm" | sed -n 's/.*unaccounted=\([-0-9.]*\).*/\1/p')
    cpu=$(echo "$sm" | sed -n 's/.* cpu=\([0-9.]*\).*/\1/p')
    mf=$(echo "$sm" | sed -n 's/.*minflt=\([0-9]*\).*/\1/p')
    echo "$tp|$tg|$eng|$rd|$so|$wr|$tio|$truns|$ser|$una|$cpu|$mf|${cpus//,/ }|$to|$tpipe" > "$res"
}

for kind in $KINDS; do
    f="$DATADIR/$kind-${SIZE_MB}M-v2.txt"
    if [ ! -s "$f" ]; then
        echo "generating $f ..."
        gen_data "$kind" "$SIZE_MB" > "$f.tmp" && mv "$f.tmp" "$f"
    fi
    cat "$f" > /dev/null   # warm page cache
    tcat=$(BT_MODE=null best_time cat "$f")
    for loc in $LOCALES; do
        a="$(args_for "$kind")${MEM:+ -S $MEM}${BENCH_COMPRESS:+ --compress-program=$BENCH_COMPRESS}"
        # correctness check once per data set/locale (in the background in concurrent mode)
        check() {
            # shellcheck disable=SC2086
            if ! cmp -s <(LC_ALL=$loc "$P" $a "$f") <(LC_ALL=$loc "$SORT" $a "$f"); then
                echo "MISMATCH: $kind $loc $a"; fi
        }
        if [ "$CONC" = 1 ]; then
            # jobs packed into batches with sum(threads) <= NPROC, each on its own cores
            check &
            batch=(); used=0
            run_batch() {
                local start=0 th
                for th in "${batch[@]}"; do
                    measure "$kind" "$loc" "$a" "$th" "$f" "$(cpu_slice $start "$th")" "$WORK/r.$th" &
                    start=$((start + th))
                done
                wait
                batch=(); used=0
            }
            for th in $THREADS; do
                if [ $((used + th)) -gt "$NPROC" ]; then run_batch; fi
                batch+=("$th"); used=$((used + th))
            done
            [ ${#batch[@]} -gt 0 ] && run_batch
            wait
        else
            check
            for th in $THREADS; do measure "$kind" "$loc" "$a" "$th" "$f" "" "$WORK/r.$th"; done
        fi
        t1=""
        for th in $THREADS; do
            IFS='|' read -r tp tg eng rd so wr tio truns ser una cpu mf cpus to tpipe < "$WORK/r.$th"
            cat "$WORK/r.$th.phases" >> "$PHASES"
            [ -z "$t1" ] && t1=$tp
            sp=$(echo "scale=2; $tg / $tp" | bc); sc=$(echo "scale=2; $t1 / $tp" | bc)
            printf '%-9s %-8s %-12s P=%-3s parsort=%7ss gnu=%7ss vs-gnu=%5sx scaling=%5sx  [%s read=%s sort=%s write=%s io-only=%s cat=%s runs=%s serial=%s -o=%s pipe=%s]\n' \
                "$kind" "$loc" "${a:-(none)}" "$th" "$tp" "$tg" "$sp" "$sc" "$eng" "$rd" "$so" "$wr" "$tio" "$tcat" "$truns" "$ser" "$to" "$tpipe"
            echo "$kind,$loc,\"$a\",$th,$tp,$tg,$sp,$sc,$eng,$rd,$so,$wr,$tio,$tcat,$truns,$ser,$una,$cpu,$mf,$cpus,$to,$tpipe" >> "$OUT"
        done
    done
done
echo "results written to $OUT and $PHASES (please upload both)"
