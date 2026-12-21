# Shared by perf_stat.sh and perf_record.sh; sourced, not run.

# Exits with a fix hint unless perf can profile BENCH as this user with
# perf_event_paranoid <= MAX_LEVEL.
perf_preflight() {
    local bench=$1 max_level=$2 paranoid
    command -v perf >/dev/null || { echo "perf not found (install linux-tools for this kernel)" >&2; exit 1; }
    [[ -x $bench ]] || { echo "$bench not found; build it first" >&2; exit 1; }
    paranoid=$(cat /proc/sys/kernel/perf_event_paranoid)
    if ((EUID != 0 && paranoid > max_level)); then
        cat >&2 <<EOF
kernel.perf_event_paranoid=$paranoid; this script needs <= $max_level.
fix (until reboot): sudo sysctl kernel.perf_event_paranoid=$max_level
EOF
        exit 1
    fi
}

# Sets PERF_WINDOW: counting starts disabled; the bench enables it around its
# timed loop through two fifos in DIR (removed on exit).
perf_window_setup() {
    local dir=$1
    export XMATCH_PERF_CTL=$dir/perf-ctl.fifo XMATCH_PERF_ACK=$dir/perf-ack.fifo
    mkfifo "$XMATCH_PERF_CTL" "$XMATCH_PERF_ACK"
    trap 'rm -f "$XMATCH_PERF_CTL" "$XMATCH_PERF_ACK"' EXIT
    PERF_WINDOW=(-D -1 --control "fifo:$XMATCH_PERF_CTL,$XMATCH_PERF_ACK")
}

# bench-results/<utc>-<sha>-<suffix>
default_outdir() {
    printf 'bench-results/%s-%s-%s' "$(date -u +%Y%m%dT%H%M%SZ)" \
        "$(git rev-parse --short HEAD 2>/dev/null || echo nogit)" "$1"
}
