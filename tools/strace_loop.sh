#!/usr/bin/env bash
# Syscalls inside the bench's timed loop, via strace: the two /proc/self/status
# reads that bracket the loop are the markers. Expect 0.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: tools/strace_loop.sh [-c CORE] [-b BENCH] [-o OUTDIR] [-- BENCH_ARGS...]

Runs BENCH pinned to CORE under strace, counts the syscalls between the end of
the RSS read before the timed loop and the RSS read after it, and lists them.
Saves the trace (strace.txt) and the bench output (bench.txt) in OUTDIR.
Exits 1 if the loop made any syscall.

Defaults: CORE=4  BENCH=build/engine_bench  OUTDIR=bench-results/<utc>-<sha>-strace
EOF
}

CORE=4
BENCH=build/engine_bench
OUTDIR=""
while getopts "c:b:o:h" opt; do
    case $opt in
        c) CORE=$OPTARG ;;
        b) BENCH=$OPTARG ;;
        o) OUTDIR=$OPTARG ;;
        *) usage; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[[ ${1:-} == "--" ]] && shift

command -v strace >/dev/null || { echo "strace not found" >&2; exit 1; }
[[ -x $BENCH ]] || { echo "$BENCH not found; build it first" >&2; exit 1; }
OUTDIR=${OUTDIR:-bench-results/$(date -u +%Y%m%dT%H%M%SZ)-$(git rev-parse --short HEAD 2>/dev/null || echo nogit)-strace}
mkdir -p "$OUTDIR"

strace -o "$OUTDIR/strace.txt" taskset -c "$CORE" "$BENCH" "$@" >"$OUTDIR/bench.txt"
grep '^RESULT' "$OUTDIR/bench.txt"

# Loop = after close(<fd of 1st status read>), before the 2nd status openat.
awk '
    /"\/proc\/self\/status"/ && /openat/ {
        n++
        if (n == 1) { fd = $NF; next }
        if (n == 2) exit
    }
    n == 1 && !in_loop && $0 ~ ("^close\\(" fd "\\)") { in_loop = 1; next }
    in_loop { print }
' "$OUTDIR/strace.txt" >"$OUTDIR/loop-syscalls.txt"

count=$(wc -l <"$OUTDIR/loop-syscalls.txt")
echo "syscalls in timed loop: $count"
if ((count > 0)); then
    sed 's/(.*//' "$OUTDIR/loop-syscalls.txt" | sort | uniq -c | sort -nr | head
    exit 1
fi
echo "results: $OUTDIR"
