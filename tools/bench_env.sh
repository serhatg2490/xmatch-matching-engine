#!/usr/bin/env bash
# Reproducible benchmark runs: check the machine, pin the bench, record
# metadata, repeat, aggregate. Never changes system settings itself.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage:
  tools/bench_env.sh check [-c CORE]
  tools/bench_env.sh run   [-c CORE] [-n RUNS] [-b BENCH] [-o OUTDIR] [-f] [-- BENCH_ARGS...]

check  Report whether the machine is set up for stable numbers and print the
       command that fixes each warning. Warns on battery power, an E-core or a
       busy core/SMT sibling; governor, turbo and max frequency are reported
       (and saved in meta.json), not enforced.
run    Run check, then BENCH pinned to CORE, RUNS times. Saves each run's
       output (run-N.txt), its RESULT values (runs.csv), median/min/max/spread
       across runs (summary.csv) and environment metadata (meta.json) in
       OUTDIR. Refuses to start if check warns, unless -f.

Defaults: CORE=4  RUNS=3  BENCH=build/engine_bench  OUTDIR=bench-results/<utc>-<sha>
EOF
}

CORE=4
RUNS=3
BENCH=build/engine_bench
OUTDIR=""
FORCE=0
WARNINGS=0
CPU=/sys/devices/system/cpu

ok()   { printf '  ok    %s\n' "$1"; }
info() { printf '  info  %s\n' "$1"; }
warn() {
    printf '  WARN  %s\n' "$1"
    [[ $# -gt 1 ]] && printf '        fix: %s\n' "$2"
    WARNINGS=$((WARNINGS + 1))
}

read_or() { [[ -r $1 ]] && cat "$1" || printf '%s' "$2"; }

# in_cpulist 4 "0-7,9" -> true
in_cpulist() {
    local cpu=$1 part lo hi
    IFS=',' read -ra parts <<<"$2"
    for part in "${parts[@]}"; do
        [[ -z $part ]] && continue
        lo=${part%-*}
        hi=${part#*-}
        ((cpu >= lo && cpu <= hi)) && return 0
    done
    return 1
}

# Busy % of each listed CPU over one second, from /proc/stat.
busy_percent() {
    local cpus=("$@") before after
    before=$(grep -E '^cpu[0-9]+ ' /proc/stat)
    sleep 1
    after=$(grep -E '^cpu[0-9]+ ' /proc/stat)
    for c in "${cpus[@]}"; do
        awk -v c="cpu$c" '
            $1 == c { n++; idle[n] = $5 + $6; total[n] = 0; for (i = 2; i <= NF; i++) total[n] += $i }
            END {
                dt = total[2] - total[1]
                printf "%d %.0f\n", substr(c, 4), (dt > 0 ? 100 * (dt - (idle[2] - idle[1])) / dt : 0)
            }' <(printf '%s\n%s\n' "$before" "$after")
    done
}

check() {
    echo "bench environment, core $CORE:"
    local dir=$CPU/cpu$CORE
    if [[ ! -d $dir ]]; then
        warn "cpu$CORE does not exist" "pick another core with -c"
        return
    fi
    if [[ $(read_or "$dir/online" 1) != 1 ]]; then
        warn "cpu$CORE is offline" "echo 1 | sudo tee $dir/online"
    fi

    # Hybrid CPUs: E-cores are slower and have different caches.
    if [[ -r /sys/devices/cpu_core/cpus ]]; then
        if in_cpulist "$CORE" "$(cat /sys/devices/cpu_core/cpus)"; then
            ok "cpu$CORE is a P-core"
        else
            warn "cpu$CORE is not a P-core (P-cores: $(cat /sys/devices/cpu_core/cpus))" "pick a P-core with -c"
        fi
    fi

    # Battery power throttles: 2-3x slower here.
    local mains=0 mains_online=0 battery=0 ps
    for ps in /sys/class/power_supply/*; do
        [[ -e $ps/type ]] || continue
        case $(cat "$ps/type") in
            Mains) mains=1; [[ $(read_or "$ps/online" 0) == 1 ]] && mains_online=1 ;;
            Battery) battery=1 ;;
        esac
    done
    if ((mains_online)); then
        ok "on AC power"
    elif ((battery)); then
        warn "on battery power (numbers are 2-3x slower)" "plug in AC power"
    else
        ok "no battery"
    fi

    # Governor and turbo are recorded, not enforced: long runs (10M ops) are
    # stable with powersave + turbo here (p50 spread 0%, p99 1% over 3 runs).
    # Short runs (~50 ms) are skewed by frequency ramp-up; keep runs long.
    # Results taken under different settings are not comparable (meta.json).
    info "governor: $(read_or "$dir/cpufreq/scaling_governor" unknown)"
    [[ -r $dir/cpufreq/energy_performance_preference ]] &&
        info "energy_performance_preference: $(cat "$dir/cpufreq/energy_performance_preference")"
    if [[ -r $CPU/intel_pstate/no_turbo ]]; then
        info "turbo: $([[ $(cat $CPU/intel_pstate/no_turbo) == 1 ]] && echo off || echo on)"
    elif [[ -r $CPU/cpufreq/boost ]]; then
        info "boost: $([[ $(cat $CPU/cpufreq/boost) == 0 ]] && echo off || echo on)"
    else
        info "turbo/boost control not found"
    fi
    info "max frequency: $(read_or "$dir/cpufreq/scaling_max_freq" unknown) kHz"

    if in_cpulist "$CORE" "$(read_or $CPU/isolated '')"; then
        ok "cpu$CORE is isolated (isolcpus)"
    else
        info "cpu$CORE not isolated; for tail latency boot with isolcpus=$CORE nohz_full=$CORE"
    fi

    # The core and its SMT siblings must be idle.
    local siblings
    siblings=$(read_or "$dir/topology/thread_siblings_list" "$CORE")
    local cpus=() part c lo hi
    IFS=',' read -ra parts <<<"$siblings"
    for part in "${parts[@]}"; do
        lo=${part%-*}
        hi=${part#*-}
        for ((c = lo; c <= hi; c++)); do cpus+=("$c"); done
    done
    while read -r c pct; do
        if ((pct <= 5)); then
            ok "cpu$c busy ${pct}% (core or SMT sibling)"
        else
            warn "cpu$c busy ${pct}% (core or SMT sibling)" "stop other work, or pick another core with -c"
        fi
    done < <(busy_percent "${cpus[@]}")
}

json_escape() { local s=${1//\\/\\\\}; printf '%s' "${s//\"/\\\"}"; }

write_meta() {
    local cache cxx="" build_type="" native="" sha dirty
    cache=$(dirname "$BENCH")/CMakeCache.txt
    if [[ -r $cache ]]; then
        cxx=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' "$cache")
        build_type=$(sed -n 's/^CMAKE_BUILD_TYPE:[A-Z]*=//p' "$cache")
        native=$(sed -n 's/^ENGINE_NATIVE_ARCH:[A-Z]*=//p' "$cache")
    fi
    sha=$(git rev-parse HEAD 2>/dev/null || echo unknown)
    dirty=$([[ -n $(git status --porcelain --untracked-files=no 2>/dev/null) ]] && echo true || echo false)
    local -A m=(
        [date_utc]=$(date -u +%Y-%m-%dT%H:%M:%SZ)
        [git_sha]=$sha
        [cpu_model]=$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | head -1)
        [kernel]=$(uname -r)
        [compiler]=$([[ -n $cxx ]] && "$cxx" --version | head -1 || echo unknown)
        [build_type]=$build_type
        [native_arch]=$native
        [core]=$CORE
        [smt_siblings]=$(read_or "$CPU/cpu$CORE/topology/thread_siblings_list" '')
        [governor]=$(read_or "$CPU/cpu$CORE/cpufreq/scaling_governor" unknown)
        [no_turbo]=$(read_or $CPU/intel_pstate/no_turbo unknown)
        [energy_performance_preference]=$(read_or "$CPU/cpu$CORE/cpufreq/energy_performance_preference" unknown)
        [max_freq_khz]=$(read_or "$CPU/cpu$CORE/cpufreq/scaling_max_freq" unknown)
        [isolated]=$(read_or $CPU/isolated '')
        [bench]=$BENCH
        [bench_args]="${BENCH_ARGS[*]:-}"
        [runs]=$RUNS
        [check_warnings]=$WARNINGS
    )
    {
        printf '{\n  "git_dirty": %s' "$dirty"
        local k
        for k in $(printf '%s\n' "${!m[@]}" | sort); do
            printf ',\n  "%s": "%s"' "$k" "$(json_escape "${m[$k]}")"
        done
        printf '\n}\n'
    } >"$OUTDIR/meta.json"
}

# runs.csv from the RESULT line of each run-N.txt.
collect() {
    local header="" i line kv keys vals
    for ((i = 1; i <= RUNS; i++)); do
        line=$(grep -m1 '^RESULT ' "$OUTDIR/run-$i.txt") || { echo "run $i: no RESULT line" >&2; exit 1; }
        keys="run" vals="$i"
        for kv in ${line#RESULT }; do
            keys+=",${kv%%=*}"
            vals+=",${kv#*=}"
        done
        if [[ -z $header ]]; then
            header=$keys
            echo "$header" >"$OUTDIR/runs.csv"
        elif [[ $keys != "$header" ]]; then
            echo "run $i: RESULT keys differ from run 1" >&2
            exit 1
        fi
        echo "$vals" >>"$OUTDIR/runs.csv"
    done
}

# summary.csv: median/min/max/spread% per metric across runs.
summarize() {
    local ncol col name
    ncol=$(head -1 "$OUTDIR/runs.csv" | awk -F, '{print NF}')
    echo "metric,median,min,max,spread_pct" >"$OUTDIR/summary.csv"
    for ((col = 2; col <= ncol; col++)); do
        name=$(head -1 "$OUTDIR/runs.csv" | cut -d, -f"$col")
        tail -n +2 "$OUTDIR/runs.csv" | cut -d, -f"$col" | sort -g | awk -v name="$name" '
            { v[NR] = $1 }
            END {
                med = (NR % 2) ? v[(NR + 1) / 2] : (v[NR / 2] + v[NR / 2 + 1]) / 2
                spread = (med != 0 ? 100 * (v[NR] - v[1]) / med : 0)
                printf "%s,%.10g,%.10g,%.10g,%.1f\n", name, med, v[1], v[NR], spread
            }' >>"$OUTDIR/summary.csv"
    done
    column -s, -t "$OUTDIR/summary.csv"
}

run() {
    check
    if ((WARNINGS > 0 && !FORCE)); then
        echo "check found $WARNINGS warning(s); fix them or pass -f to run anyway" >&2
        exit 2
    fi
    [[ -x $BENCH ]] || { echo "bench binary not found: $BENCH (build first)" >&2; exit 1; }
    [[ -n $OUTDIR ]] || OUTDIR=bench-results/$(date -u +%Y%m%dT%H%M%SZ)-$(git rev-parse --short HEAD 2>/dev/null || echo nogit)
    mkdir -p "$OUTDIR"
    write_meta

    local i
    for ((i = 1; i <= RUNS; i++)); do
        echo "run $i/$RUNS: taskset -c $CORE $BENCH ${BENCH_ARGS[*]:-}"
        taskset -c "$CORE" "$BENCH" "${BENCH_ARGS[@]}" >"$OUTDIR/run-$i.txt" ||
            { echo "run $i failed; see $OUTDIR/run-$i.txt" >&2; exit 1; }
    done
    collect
    echo
    summarize
    echo
    echo "results: $OUTDIR"
}

cmd=${1:-}
[[ -n $cmd ]] && shift
BENCH_ARGS=()
while [[ $# -gt 0 ]]; do
    case $1 in
        -c) CORE=$2; shift 2 ;;
        -n) RUNS=$2; shift 2 ;;
        -b) BENCH=$2; shift 2 ;;
        -o) OUTDIR=$2; shift 2 ;;
        -f) FORCE=1; shift ;;
        --) shift; BENCH_ARGS=("$@"); break ;;
        -h | --help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done
[[ $CORE =~ ^[0-9]+$ ]] || { echo "-c needs a core number" >&2; exit 1; }
[[ $RUNS =~ ^[1-9][0-9]*$ ]] || { echo "-n needs a positive count" >&2; exit 1; }

case $cmd in
    check) check; ((WARNINGS == 0)) || exit 1 ;;
    run) run ;;
    -h | --help | "") usage ;;
    *) echo "unknown command: $cmd" >&2; usage >&2; exit 1 ;;
esac
