#!/bin/bash
# Collect debug information into ONE tarball for upload.  No root, no network;
# missing tools are skipped.  Usage: scripts/debug-info.sh [PARSORT]
trap 'echo "interrupted" >&2; kill 0 2>/dev/null; exit 130' INT TERM
P=${1:-build/parsort}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1
NAME=parsort-debug-$(hostname 2>/dev/null || echo host)-$(date +%Y%m%d-%H%M)
W=$(mktemp -d "${TMPDIR:-/tmp}/$NAME.XXXXXX")/$NAME
mkdir -p "$W"
TEST_TIMEOUT=${TEST_TIMEOUT:-1800}   # whole test-quick
HANG_AFTER=${HANG_AFTER:-120}        # a parsort/sort process older than this is dumped

run() { # run TITLE CMD... -> appended to system.txt
    { echo "===== $1"; shift; timeout --foreground 60 "$@" 2>&1 || echo "(exit $? / not available)"; echo; } >> "$W/system.txt"
}
run "git HEAD" git rev-parse HEAD
run "git status" git status --short
run "VERSION file" cat VERSION
run "git version" git --version
run "sort --version" sort --version
run "type sort" bash -c 'type -a sort; command -v gnusort gsort'
run "parsort --version" "$P" --version
run "uname -a" uname -a
run "ldd --version" ldd --version
run "cmake --version" cmake --version
run "gcc --version" gcc --version
run "g++ --version" g++ --version
run "nproc" nproc
run "lscpu" lscpu
run "free -m" free -m
run "df -h TMPDIR" df -h "${TMPDIR:-/tmp}"
run "ulimit -a" bash -c 'ulimit -a'
run "locale" locale
run "locale -a" locale -a
run "env LANG/LC_*/TMPDIR/LOCPATH/OMP" bash -c 'env | grep -E "^(LANG|LC_|TMPDIR|LOCPATH|OMP_)" || true'
run "CMakeCache" bash -c 'grep -E "^(CMAKE_BUILD_TYPE|CMAKE_CXX_FLAGS|CMAKE_C_FLAGS|CMAKE_CXX_COMPILER|OpenMP)" build/CMakeCache.txt'

# hang watchdog: dump stacks of long-running parsort/sort processes
watchdog() {
    while sleep 20; do
        for pid in $(pgrep -u "$(id -u)" -x parsort; pgrep -u "$(id -u)" -x sort); do
            et=$(ps -o etimes= -p "$pid" 2>/dev/null | tr -d ' ')
            [ -n "$et" ] && [ "$et" -ge "$HANG_AFTER" ] || continue
            f="$W/hang-$pid.txt"; [ -e "$f" ] && continue
            { echo "pid $pid elapsed ${et}s: $(tr '\0' ' ' < /proc/$pid/cmdline)"
              if command -v gdb >/dev/null; then timeout --foreground 60 gdb -batch -p "$pid" -ex 'thread apply all bt' 2>&1
              else for t in /proc/$pid/task/*; do echo "task $t wchan=$(cat $t/wchan 2>/dev/null) stat=$(cut -d' ' -f3 $t/stat 2>/dev/null)"; cat $t/stack 2>/dev/null; done; fi
            } > "$f" 2>&1
        done
    done
}
watchdog & WD=$!
export FAILDIR="$W/fail"
echo "running make test-quick (max ${TEST_TIMEOUT}s) ..."
timeout --foreground "$TEST_TIMEOUT" make test-quick > "$W/test-quick.txt" 2>&1
echo "make test-quick exit: $? (124 = timeout)" >> "$W/test-quick.txt"
kill $WD 2>/dev/null
rm -f "$W/fail.tar.gz"
# keep failing cases small: truncate any big input files
find "$W" -type f -size +2M -exec truncate -s 2M {} \;
OUTF="$ROOT/$NAME.tar.gz"
tar czf "$OUTF" -C "$(dirname "$W")" "$NAME"
rm -rf "$(dirname "$W")"
echo
echo "Please upload this file: $OUTF ($(du -h "$OUTF" | cut -f1))"
