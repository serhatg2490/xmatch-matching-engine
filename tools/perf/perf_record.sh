#!/usr/bin/env bash
# Sampling profile of the bench: pinned perf record, per-symbol summary.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: tools/perf/perf_record.sh [-c CORE] [-e EVENT] [-F FREQ] [-g fp|dwarf|lbr] [-G] [-I] [-b BENCH] [-o OUTDIR] [-- BENCH_ARGS...]

Runs BENCH pinned to CORE under `perf record` and writes perf.data plus a
flat per-symbol self-time summary (report.txt) to OUTDIR. -g adds call
graphs; Release builds have no frame pointers, so prefer dwarf or lbr.
-e samples EVENT instead of cycles, e.g. cpu_core/LLC-load-misses/ (append
:pp for precise sampling where supported); shares are then per event.
-G also writes flame.svg (call graph defaults to lbr) with Brendan Gregg's
FlameGraph scripts, found in $FLAMEGRAPH_DIR or PATH. -I splits inlined
frames (addr2line; needs a build with -g).
Samples cover only the bench's timed loop (generator and tracking included).

Defaults: CORE=4  EVENT=cycles  FREQ=4000  no call graph  BENCH=build/engine_bench  OUTDIR=bench-results/<utc>-<sha>-perfrecord
EOF
}

HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/perf_common.sh"

CORE=4
EVENT=""
FREQ=4000
CALLGRAPH=""
FLAME=0
UNINLINE=0
BENCH=build/engine_bench
OUTDIR=""
while getopts "c:e:F:g:GIb:o:h" opt; do
    case $opt in
        c) CORE=$OPTARG ;;
        e) EVENT=$OPTARG ;;
        F) FREQ=$OPTARG ;;
        g) CALLGRAPH=$OPTARG ;;
        G) FLAME=1 ;;
        I) UNINLINE=1 ;;
        b) BENCH=$OPTARG ;;
        o) OUTDIR=$OPTARG ;;
        *) usage; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[[ ${1:-} == "--" ]] && shift

perf_preflight "$BENCH" 2
if ((FLAME)); then
    flamegraph_preflight
    CALLGRAPH=${CALLGRAPH:-lbr}
fi
OUTDIR=${OUTDIR:-$(default_outdir perfrecord)}
mkdir -p "$OUTDIR"
perf_window_setup "$OUTDIR"

record=(perf record "${PERF_WINDOW[@]}" -F "$FREQ" -o "$OUTDIR/perf.data")
[[ -n $EVENT ]] && record+=(-e "$EVENT")
[[ -n $CALLGRAPH ]] && record+=(--call-graph "$CALLGRAPH")
taskset -c "$CORE" "${record[@]}" -- "$BENCH" "$@" | tee "$OUTDIR/bench.txt"

perf report -i "$OUTDIR/perf.data" --stdio --no-children -g none -s dso,symbol --percent-limit 0.5 \
    >"$OUTDIR/report.txt" 2>/dev/null
grep -v '^#' "$OUTDIR/report.txt" | grep -v '^$' | head -30 | cut -c1-150

if ((FLAME)); then
    collapse_opts=()
    ((UNINLINE)) && collapse_opts+=(--inline)
    perf script -i "$OUTDIR/perf.data" 2>/dev/null |
        "$FG_COLLAPSE" "${collapse_opts[@]}" >"$OUTDIR/out.folded"
    "$FG_RENDER" --title "engine_bench $* (${EVENT:-cycles})" --hash "$OUTDIR/out.folded" >"$OUTDIR/flame.svg"
    echo "flame graph: $OUTDIR/flame.svg"
fi
echo "results: $OUTDIR"
