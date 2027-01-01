# BENCHMARK.md

## Environment

- CPU: Intel Core Ultra 5 125H (hybrid P+E cores), 18 logical CPUs, up to 4.5 GHz.
- RAM: 16 GB. On AC power.
- OS: Linux 7.0 (Ubuntu 24.04 userspace), GCC 13.3, `-O3 -DNDEBUG`, C++23.
- A shared development machine, not an isolated benchmark box: no
  `isolcpus`/`nohz_full`, no real-time scheduling, frequency scaling on.
  Runs are pinned with `taskset -c 4`. This mainly affects the `max` and
  `p99.9` columns.

## Method

`bench/benchmark_main.cpp` configures 120 instruments with reference prices
spread over 5–480, so several tick regimes are used. It then runs a seeded
(`std::mt19937_64`), deterministic mix:

- 55% new Day limit orders, priced near the reference so most rest
- 25% cancels
- 10% replaces (same instrument and side, new price and quantity)
- 10% aggressive Limit IOC, Market IOC, Limit FOK and Market FOK

Open orders are tracked from the events, so cancels and replaces target only
resting orders. Callbacks only append to a buffer; the tracking runs after the
timer stops.

500,000 warm-up ops run untimed. Each of the 10,000,000 timed ops is one
`submit`/`cancel`/`replace` call, timed on its own with
`std::chrono::steady_clock`, single-threaded. The returned `ApiCallStatus`
is checked outside the timed window; the run exits non-zero if any call
did not return `kOk` or any cancel/replace hit `kUnknownOrder`. Throughput is
timed ops over the loop's wall time, generator and tracking included.

## Results

Median of 3 runs per seed:

| seed | p50 (ns) | p90 (ns) | p99 (ns) | p99.9 (ns) | max (ns) | throughput (ops/s) |
|---|---|---|---|---|---|---|
| 42  | 241 | 438 | 608 | 849 | 50,964 | 2,238,826 |
| 123 | 240 | 437 | 598 | 826 | 37,153 | 2,258,782 |
| 777 | 241 | 438 | 604 | 842 | 69,136 | 2,253,927 |

By op type (seed 42, run 1):

| op | count | p50 (ns) | p90 (ns) | p99 (ns) | p99.9 (ns) |
|---|---|---|---|---|---|
| passive submit | 5.50M | 215 | 255 | 380 | 477 |
| cancel | 2.50M | 414 | 457 | 659 | 848 |
| replace | 1.00M | 429 | 482 | 688 | 871 |
| aggressive | 1.00M | 243 | 452 | 767 | 1,073 |

Timer overhead (empty `steady_clock::now()` pair, p50): 13 ns, included in
every sample, not subtracted.

- RSS is ~1028 MB before and after the timed loop. The benchmark passes
  `max_orders = warmup_ops + num_ops` (10.5M) to `configure()`, which
  reserves the pool and id index once; nothing grows afterwards. The
  open-order tracking adds ~130 MB of that.
- Event mix (seed 42, warm-up included): 6.81M accepted, 16.5K rejected (all
  `kInvalidPriceTick`), 2.08M trades, 2.63M canceled, 1.05M replaced.

## Order-flow profiles

`--profile=NAME`, seed 42, median of 3 runs. Mix is
passive/cancel/replace/aggressive:

| profile | mix (%) | other difference |
|---|---|---|
| `default` | 55/25/10/10 | the mix above |
| `cancel-heavy` | 35/32/32/1 | |
| `aggressive-heavy` | 60/10/5/25 | aggressive quantity 500–5,000 (default 1–500) |
| `deep-book` | 55/25/10/10 | passive prices up to 200 ticks from the reference, within the band (default 20) |
| `hot-instrument` | 55/25/10/10 | instrument popularity Zipf, s = 1 |

| profile | p50 (ns) | p90 (ns) | p99 (ns) | p99.9 (ns) | throughput (ops/s) | open orders, start → end |
|---|---|---|---|---|---|---|
| `default` | 239 | 436 | 584 | 811 | 2,303,229 | 101K → 2.09M |
| `cancel-heavy` | 242 | 421 | 539 | 694 | 2,760,931 | 9.7K → 204K |
| `aggressive-heavy` | 218 | 280 | 503 | 873 | 3,768,689 | 937 → 880 |
| `deep-book` | 241 | 444 | 608 | 861 | 2,265,913 | 101K → 2.06M |
| `hot-instrument` | 235 | 430 | 573 | 795 | 2,234,728 | 100K → 2.09M |

- `cancel-heavy` and `aggressive-heavy` hold far fewer open orders than
  `default`, and their cancels are faster: p50 255 and 59 ns, against 413 ns
  (run 1). Their speed comes from the mix and the smaller book together.
- `aggressive-heavy` keeps the book thin: in a 2M-op run 52% of aggressive
  orders traded nothing; the rest mostly swept 1–8 price levels (`default`: 1–2).
- `deep-book`: 83 of 120 instruments use the full 200 ticks; the band limits
  the rest to 104–199.

Aggressive orders by type (2M-op runs, seed 42); each type is 25% of them.
"Traded" is the share of that type's orders with at least one trade; "filled
quantity" is the type's share of all quantity filled by aggressive orders:

| type | traded, `default` | traded, `aggressive-heavy` | filled quantity, `aggressive-heavy` |
|---|---|---|---|
| Limit IOC | 99.2% | 83.9% | 41.7% |
| Market IOC | 100% | 84.5% | 41.9% |
| Limit FOK | 99.2% | 12.6% | 8.1% |
| Market FOK | 100% | 12.9% | 8.3% |

## Drift within a run

The bench also reports 10 equal windows of the timed loop (1M ops each).
`default` profile, seed 42, median of 3 runs:

| window | p50 (ns) | p90 (ns) | p99 (ns) | p99.9 (ns) | throughput (ops/s) | open orders at end |
|---|---|---|---|---|---|---|
| 1 | 224 | 414 | 485 | 680 | 2,695,391 | 300K |
| 5 | 237 | 436 | 583 | 826 | 2,248,668 | 1.10M |
| 10 | 255 | 451 | 650 | 886 | 2,135,099 | 2.09M |

## Latency under a fixed rate

`--rate=N`: ops are due at fixed intervals and latency counts from the due
time, so waiting behind a slow op is included. `default` profile, seed 42,
median of 3 runs:

| offered (ops/s) | achieved (ops/s) | p50 | p90 | p99 | p99.9 | started late |
|---|---|---|---|---|---|---|
| back to back (no `--rate`) | 2,274,082 | 241 ns | 437 ns | 597 ns | 832 ns | – |
| 500,000 | 500,000 | 274 ns | 483 ns | 764 ns | 3.2 µs | 0.3% |
| 1,000,000 | 1,000,000 | 265 ns | 469 ns | 747 ns | 3.8 µs | 1.3% |
| 1,500,000 | 1,500,000 | 275 ns | 528 ns | 1.5 µs | 6.0 µs | 19% |
| 2,000,000 | 2,000,000 | 472 ns | 1.6 µs | 6.9 µs | 559 µs | 64% |
| 2,200,000 | 2,163,623 | 227 µs | 53 ms | 73 ms | 76 ms | 91% |
| 2,500,000 | 2,250,014 | 128 ms | 372 ms | 437 ms | 444 ms | 98% |

The generator and the open-order tracking run between calls and use part of
each interval, so the limit (between 2.0M and 2.2M ops/s) is that of the whole
loop, not of the engine alone. p99.9 at 2.0M ranged from 18 µs to 1.4 ms.

## Hardware counters

`tools/perf/perf_stat.sh -r 1`, 20 runs (`default` profile, seed 42), median. Counted over the
timed loop only, generator and tracking included:

| per timed op | median | range (20 runs) |
|---|---|---|
| cycles | 1,926 (4.47 GHz) | 1,887–1,938 |
| instructions | 1,031 (IPC 0.54) | IPC 0.53–0.55 |
| L1d load misses | 11.3 | 11.3–11.5 |
| LLC load misses | 2.16 | 2.14–2.22 |
| branch misses | 2.53 (1.8% of 142 branches) | 2.52–2.53 |

Per run: 0 page faults, 0 migrations, 43–58 context switches. p99.9 stayed at
804–907 ns in all 20 runs. `tools/strace_loop.sh` (10M ops): 0 syscalls in the
timed loop.

## Memory loads

`tools/perf/perf_mem.sh` (`default` profile, seed 42, `-g` build): loads slower than 30 cycles
in the timed loop, PEBS-sampled, latency-weighted:

| loaded from | share | source |
|---|---|---|
| id index slot (`FlatHashMap`) | 36% | `occupied`/`key` check in `find` |
| the order's pool record | 41% | `is_open`, `instrument_id`, `open_qty`, `side`, `level_index` |
| FIFO neighbour's record | 5% | unlink in `remove_resting` |
| bench (tracking, generator) | 15% | |

By level: 44% RAM, 55% LFB (a line already in flight), ~1% L1–L3. Mean
latency of these loads ~680 cycles (~150 ns). `instrument_id` is booked on
`find_book` (`engine.cpp:100`) by inlining; the instruction is the record's
`instrument_id` load.

## Flame graph

[`bench/flame.svg`](bench/flame.svg): timed loop, `default` profile, seed 42, inlined frames
split, frame names shortened (`perf_record.sh -G`, `-g` build). Share of
cycles:

| | share |
|---|---|
| engine (`submit`/`cancel`/`replace`) | 63.4% |
| of which `FlatHashMap` | 41.8% |
| bench: open-order tracking | 14.4% |
| bench: generator and loop | 15.4% |
| timer (`steady_clock::now`) | 6.9% |

![flame graph](bench/flame.svg)

## Interpretation

- **p50–p99 are stable** across seeds and runs: ~241 ns median, ~2.25M ops/s.
- **p99.9 and `max` vary:** p99.9 is ~830 ns in most runs, 2.5–6 µs in some,
  also with the SMT sibling idle; cause not yet identified.
- **By op type:** passive submit is cheapest (p50 215 ns), cancel and replace
  ~2×, aggressive has the widest tail (p99.9 ~1.1 µs).

## Reproducing

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
taskset -c <idle-core> ./build/engine_bench 10000000 120 500000 42
```

`tools/bench_env.sh` checks the machine, then pins and repeats the run:

```sh
tools/bench_env.sh check
tools/bench_env.sh run -n 3 -- 10000000 120 500000 42
```

- `check`: warns on battery, a non-P-core, or a busy core/SMT sibling; reports
  governor, turbo and max frequency.
- `run`: refuses on warnings (`-f` overrides); writes each run's output,
  `runs.csv`, `summary.csv` (median/min/max/spread) and `meta.json`
  (environment) to `bench-results/<utc>-<sha>/`.

The table above was produced this way on the machine's defaults (`powersave`,
turbo on). Runs within a seed differed by ~2% at p50; p99.9 occasionally
jumped to 2.5–6 µs (see Interpretation).

## Profiling

```sh
tools/perf/perf_stat.sh -r 3 -- 10000000 120 500000 42    # needs perf_event_paranoid <= 1
tools/perf/perf_record.sh -g lbr -- 10000000 120 500000 42 # needs <= 2
tools/perf/perf_mem.sh -b <build-with-g>/engine_bench -- 10000000 120 500000 42  # needs <= 1
```

- `perf_stat.sh`: pinned `perf stat` over a fixed P-core event list (cycles,
  instructions, cache, branch, page faults, context switches, migrations);
  writes `perf-stat.csv` (`;`-separated).
- `perf_record.sh`: pinned `perf record`; writes `perf.data` and a per-symbol
  summary `report.txt`. `-e` samples another event than cycles (e.g.
  `cpu_core/LLC-load-misses/pp`). `-G` adds `flame.svg` (LBR call graphs, Brendan
  Gregg's FlameGraph scripts via `$FLAMEGRAPH_DIR`); inlined functions get
  their own frames on a build with `-DCMAKE_CXX_FLAGS=-g`.
- `perf_mem.sh`: pinned PEBS load sampling (`cpu_core/mem-loads`, `ldlat` 30);
  writes shares by source line, file and memory level. Needs a `-g` build
  for source lines.
- All three count only the timed loop (the bench toggles perf through
  `--control` fifos) and write to `bench-results/<utc>-<sha>-perf{stat,record,mem}/`.
