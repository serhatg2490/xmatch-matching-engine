#!/usr/bin/env bash
# Hardware counters for the bench: pinned, fixed event list, CSV, repeated.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: tools/perf/perf_stat.sh [-c CORE] [-r REPEAT] [-b BENCH] [-o OUTDIR] [-- BENCH_ARGS...]

Runs BENCH pinned to CORE under `perf stat -r REPEAT` with a fixed P-core
event list. Saves counters (perf-stat.csv, `;`-separated), the bench output
(bench.txt) and the environment check (env.txt) in OUTDIR. Counts cover only
the bench's timed loop (generator and tracking included).

Defaults: CORE=4  REPEAT=3  BENCH=build/engine_bench  OUTDIR=bench-results/<utc>-<sha>-perfstat
EOF
}

HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/perf_common.sh"

CORE=4
REPEAT=3
BENCH=build/engine_bench
OUTDIR=""
while getopts "c:r:b:o:h" opt; do
    case $opt in
        c) CORE=$OPTARG ;;
        r) REPEAT=$OPTARG ;;
        b) BENCH=$OPTARG ;;
        o) OUTDIR=$OPTARG ;;
        *) usage; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[[ ${1:-} == "--" ]] && shift

EVENTS=(
    cpu_core/cycles/ cpu_core/instructions/
    cpu_core/cache-references/ cpu_core/cache-misses/
    cpu_core/L1-dcache-load-misses/ cpu_core/LLC-load-misses/
    cpu_core/branches/ cpu_core/branch-misses/
    page-faults context-switches cpu-migrations
)

# Level 1: kernel-side counts too (context switches, migrations, fault handling).
perf_preflight "$BENCH" 1
OUTDIR=${OUTDIR:-$(default_outdir perfstat)}
mkdir -p "$OUTDIR"
"$HERE/../bench_env.sh" check -c "$CORE" | tee "$OUTDIR/env.txt" || true
perf_window_setup "$OUTDIR"

events=$(IFS=,; echo "${EVENTS[*]}")
taskset -c "$CORE" perf stat "${PERF_WINDOW[@]}" -x ';' -r "$REPEAT" -e "$events" \
    -o "$OUTDIR/perf-stat.csv" -- "$BENCH" "$@" | tee "$OUTDIR/bench.txt"

echo
cat "$OUTDIR/perf-stat.csv"
echo "results: $OUTDIR"
