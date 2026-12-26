#!/usr/bin/env bash
# Sampling profile of the bench: pinned perf record, per-symbol summary.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: tools/perf/perf_record.sh [-c CORE] [-e EVENT] [-F FREQ] [-g fp|dwarf|lbr] [-G] [-b BENCH] [-o OUTDIR] [-- BENCH_ARGS...]

Runs BENCH pinned to CORE under `perf record` and writes perf.data plus a
flat per-symbol self-time summary (report.txt) to OUTDIR. -g adds call
graphs; Release builds have no frame pointers, so prefer dwarf or lbr.
-e samples EVENT instead of cycles, e.g. cpu_core/LLC-load-misses/ (append
:pp for precise sampling where supported); shares are then per event.
-G also writes flame.svg (call graph defaults to lbr) with Brendan Gregg's
FlameGraph scripts, found in $FLAMEGRAPH_DIR or PATH. Inlined functions get
their own frames when BENCH is built with -g (perf script emits them).
Samples cover only the bench's timed loop (generator and tracking included).

Defaults: CORE=4  EVENT=cycles  FREQ=4000  no call graph  BENCH=build/engine_bench  OUTDIR=bench-results/<utc>-<sha>-perfrecord
EOF
}

# Shorter flame graph frames: drop template arguments, leading return types,
# namespaces, Engine:: and symbol versions; name the bench's run_one and inlined lambdas;
# merge a frame repeated by inlining into one.
simplify_frames() {
    local f='(^|;)' e='(;| [0-9]+$)'
    sed -E -e ':a' -e 's/<[^<>;]*>//g' -e 'ta' \
        -e "s/$f[a-z_ ]+[&*]* (std::|__gnu_cxx::)/\1\2/g" \
        -e 's/(xmatch::detail|std::chrono::_V2|std|__gnu_cxx|Engine):://g' \
        -e 's/@@?GLIBC[_0-9.]*//g' \
        -e "s/${f}main::\{lambda$e/\1run_one\2/g" \
        -e "s/${f}operator$e/\1{lambda}\2/g" -e "s/${f}operator$e/\1{lambda}\2/g" |
        awk '{
            match($0, / [0-9]+$/)
            n = split(substr($0, 1, RSTART - 1), fr, ";")
            out = fr[1]
            for (i = 2; i <= n; i++) if (fr[i] != fr[i - 1]) out = out ";" fr[i]
            print out substr($0, RSTART)
        }'
}

HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/perf_common.sh"

CORE=4
EVENT=""
FREQ=4000
CALLGRAPH=""
FLAME=0
BENCH=build/engine_bench
OUTDIR=""
while getopts "c:e:F:g:Gb:o:h" opt; do
    case $opt in
        c) CORE=$OPTARG ;;
        e) EVENT=$OPTARG ;;
        F) FREQ=$OPTARG ;;
        g) CALLGRAPH=$OPTARG ;;
        G) FLAME=1 ;;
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
    perf script -i "$OUTDIR/perf.data" 2>/dev/null | "$FG_COLLAPSE" | simplify_frames >"$OUTDIR/out.folded"
    "$FG_RENDER" --title "engine_bench $* (${EVENT:-cycles})" --hash --minwidth 0.5% --fontsize 11 "$OUTDIR/out.folded" >"$OUTDIR/flame.svg"
    echo "flame graph: $OUTDIR/flame.svg"
fi
echo "results: $OUTDIR"
