#!/usr/bin/env bash
# Where slow loads come from: pinned PEBS load sampling over the timed loop,
# reported by source line, source file and memory level.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: tools/perf/perf_mem.sh [-c CORE] [-L LDLAT] [-b BENCH] [-o OUTDIR] [-- BENCH_ARGS...]

Samples P-core loads slower than LDLAT cycles (cpu_core/mem-loads, PEBS) in
the bench's timed loop and writes perf.data plus mem-lines.txt (share by
source line: samples, mean latency in cycles), mem-files.txt (share by file)
and mem-levels.txt (L1/LFB/L2/L3/RAM). Shares are latency-weighted. Source
lines need a build with -DCMAKE_CXX_FLAGS=-g; inlined loads may be booked on
the caller's line.

Defaults: CORE=4  LDLAT=30  BENCH=build/engine_bench  OUTDIR=bench-results/<utc>-<sha>-perfmem
EOF
}

HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/perf_common.sh"

CORE=4
LDLAT=30
BENCH=build/engine_bench
OUTDIR=""
while getopts "c:L:b:o:h" opt; do
    case $opt in
        c) CORE=$OPTARG ;;
        L) LDLAT=$OPTARG ;;
        b) BENCH=$OPTARG ;;
        o) OUTDIR=$OPTARG ;;
        *) usage; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[[ ${1:-} == "--" ]] && shift

perf_preflight "$BENCH" 1
OUTDIR=${OUTDIR:-$(default_outdir perfmem)}
mkdir -p "$OUTDIR"
perf_window_setup "$OUTDIR"

# cpu_core only: perf mem's default also opens cpu_atom, which fails when pinned to a P-core.
taskset -c "$CORE" perf record "${PERF_WINDOW[@]}" -d -W -e "cpu_core/mem-loads,ldlat=$LDLAT/P" \
    -o "$OUTDIR/perf.data" -- "$BENCH" "$@" | tee "$OUTDIR/bench.txt"

report() { perf report -i "$OUTDIR/perf.data" --mem-mode --stdio --no-children "$@" 2>/dev/null | grep '%'; }
report -F overhead,sample,weight1,srcline --percent-limit 0 >"$OUTDIR/mem-lines.txt"
report -s mem >"$OUTDIR/mem-levels.txt"
awk '{ p = $1; sub("%", "", p); split($NF, a, ":"); f[a[1]] += p }
     END { for (k in f) printf "%6.2f%%  %s\n", f[k], k }' "$OUTDIR/mem-lines.txt" |
    sort -nr >"$OUTDIR/mem-files.txt"

echo "--- by source line (share, samples, mean cycles)"
head -15 "$OUTDIR/mem-lines.txt"
echo "--- by file"
head -6 "$OUTDIR/mem-files.txt"
echo "--- by memory level"
head -6 "$OUTDIR/mem-levels.txt"
echo "results: $OUTDIR"
