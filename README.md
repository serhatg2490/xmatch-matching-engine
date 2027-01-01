# xmatch — a low-latency equity matching engine in C++23

A single-threaded, price/time-priority matching engine for a continuous
cash-equity session. It ships as a shared library (`libmatching_engine.so`)
behind three `extern "C"` factory functions, so a host can link it or
`dlopen()` it. The host must be C++, built with GCC or Clang on Linux; there
is no plain C API.

`submit`/`cancel`/`replace` do no heap allocation, syscalls, logging or
exception handling. On a laptop-class x86-64 core they run at a ~241 ns
median, p99.9 under 1 µs, ~2.25M ops/sec. See [`BENCHMARK.md`](BENCHMARK.md)
for the method and numbers, and [`DESIGN.md`](DESIGN.md) for the data
structures.

## Features

- Price/time priority across many instruments.
- Limit and market orders; Day, IOC and FOK time-in-force.
- Atomic cancel and replace. A reprice or size increase goes to the back of
  the queue; a size reduction at the same price keeps its place.
- Tick-size ladder and a daily price band around a reference price, enforced
  on entry and on replace.
- Validated, retryable `configure()` that returns a `ConfigureResult`.
- `submit`/`cancel`/`replace` return an `ApiCallStatus` for the call itself:
  `kNotConfigured` before `configure()` succeeds, `kReentrantCall` when made
  from inside a listener callback. Either way the call does nothing and
  delivers no event; the order's own outcome still arrives as events.
- Fixed order capacity: memory for `max_orders` is reserved up front; once
  it is used up, orders are rejected with `kCapacityExceeded`.
- Overflow-safe sizes: a band spans at most `kMaxPriceLevels` (2²⁴) price
  levels, and aggregate quantities are 64-bit (`AggregateQuantity`).
- Integer fixed-point prices; no floating point in price math.
- Deterministic: the same inputs always produce the same event stream.
- Synchronous events: every callback fires before the triggering call
  returns. A callback may read `top_of_book()`.
- Explicit lifetime: the engine does not own the listener; only
  `xmatch_destroy()` frees an engine, emits no events and drops resting orders.

Out of scope: auctions, circuit breakers, self-trade prevention,
accounts/positions, persistence, networking, multithreading.

## Build

Requires CMake ≥ 3.20 and GCC ≥ 12 or Clang ≥ 16 on Linux x86-64 (the
library builds as C++23; hosts need only C++20 for the public header).

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

This builds `build/libmatching_engine.so`, which exports only
`xmatch_api_version`, `xmatch_create` and `xmatch_destroy`. The engine uses
only the standard library. Tests fetch GoogleTest via `FetchContent` (network
needed once). To build just the library:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DENGINE_BUILD_TESTS=OFF -DENGINE_BUILD_BENCH=OFF
```

## Usage

The whole public API (version 8) is
[`include/xmatch/matching_engine_api.hpp`](include/xmatch/matching_engine_api.hpp);
its comments are the specification.

```cpp
#include "xmatch/matching_engine_api.hpp"

using namespace xmatch;

struct MyListener final : IEventListener {
    void on_accepted(OrderId) noexcept override {}
    void on_rejected(OrderId, RejectReason) noexcept override {}
    void on_trade(TradeId, InstrumentId, Price, Quantity,
                  OrderId, OrderId, Side) noexcept override {}
    void on_canceled(OrderId, Quantity, CancelReason) noexcept override {}
    void on_replaced(OrderId, OrderId, Price, Quantity) noexcept override {}
};

MyListener listener;
IMatchingEngine* engine = xmatch_create(&listener);

InstrumentConfig cfg{.instrument_id = 1,
                     .reference_price = 250000, // 25.0000
                     .band_bps = 1000};         // +/- 10%
if (engine->configure(&cfg, 1, /*max_orders=*/1'000'000) != ConfigureResult::kOk) {
    // nothing was applied; fix the configuration and call configure() again
}

ApiCallStatus status = engine->submit(NewOrder{.order_id = 1,
                                               .instrument_id = 1,
                                               .side = Side::kBuy,
                                               .type = OrderType::kLimit,
                                               .tif = TimeInForce::kDay,
                                               .price = 251000, // 25.1000
                                               .quantity = 100});
// kOk: the order's outcome (accepted/rejected, trades) has been delivered to
// the listener. Anything else: the call did nothing.

xmatch_destroy(engine);
```

### Memory

`configure()` reserves all memory up front; it does not grow afterwards.

- Orders: 71–94 B × `max_orders` (1M ≈ 78 MB).
- Instruments: ~32 B per tick-aligned price in the band (≤ 2²⁴, so ≤ ~516 MB each).
- If it does not fit, `configure()` returns `kOutOfMemory`; retry with smaller values.

## Tests

```sh
./build/engine_api_tests       # public API, through libmatching_engine.so
./build/engine_internal_tests  # internal building blocks
./build/engine_alloc_tests     # no heap allocation on order entry
ctest --test-dir build         # all
```

They cover an end-to-end session asserted event for event, configuration
validation, reject reasons and their order, matching and TIF semantics,
cancel/replace edge cases, multi-instrument isolation, overflow limits,
listeners that call back into the engine, and the internal building blocks.
A randomized differential test also replays seeded order flow (valid and
invalid) through the engine and a simple reference model, comparing every
event and the top of book after each call; an internal variant also checks the
book's structural invariants after every call. `engine_alloc_tests` replaces
global `operator new` and asserts that no `submit`/`cancel`/`replace` call
allocates (not built under sanitizers, which replace it too).

Sanitizer builds (`address`, `undefined` or `thread`; every target, GoogleTest
included, is instrumented and any UB report is fatal):

```sh
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DENGINE_SANITIZER=address
cmake --build build-asan -j && ctest --test-dir build-asan
```

On kernels with 32-bit mmap ASLR entropy, TSan aborts with "unexpected memory
mapping"; run it under `setarch -R` or lower `vm.mmap_rnd_bits` to 28.

Fuzzing (Clang, libFuzzer): `fuzz/fuzz_engine.cpp` turns bytes into a
configuration and an op stream, runs them on the engine and the reference
model, and aborts on any event, top-of-book or structural-invariant mismatch.
`fuzz/corpus` is a minimized seed corpus.

```sh
cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug \
      -DENGINE_SANITIZER=address,undefined -DENGINE_BUILD_FUZZ=ON \
      -DENGINE_BUILD_TESTS=OFF -DENGINE_BUILD_BENCH=OFF
cmake --build build-fuzz -j --target engine_fuzz
mkdir -p fuzz-new && ./build-fuzz/engine_fuzz -max_total_time=60 -max_len=4096 fuzz-new fuzz/corpus
./build-fuzz/engine_fuzz crash-<sha1>   # replay a saved failing input
```

CI ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) builds GCC and
Clang in Release and Debug (`-Werror`, `_GLIBCXX_ASSERTIONS` in Debug), runs
ASan, UBSan and TSan builds, smoke-runs the benchmark in every job, checks that
the `.so` exports exactly the three C entry points, builds the
library-only configuration on both compilers, and builds and tests with the
minimum supported compilers (GCC 12, Clang 16), and fuzzes for 60 s under
ASan+UBSan (failing inputs are uploaded as an artifact). Every test build also
compiles the public header alone as C++20.

## Benchmark

```sh
taskset -c 4 ./build/engine_bench [num_ops] [num_instruments] [warmup_ops] [seed] [--profile=NAME] [--rate=OPS_PER_SEC]
# defaults:                        10000000  120               500000       42     default
# profiles: default cancel-heavy aggressive-heavy deep-book hot-instrument
# --rate: fixed op rate, latency from each op's due time; without it ops run back to back
```

Runs a seeded mix of new orders, cancels, replaces and aggressive IOC/FOK/
market orders, times every call, and prints latency percentiles (overall, by op
type and by window of the run), throughput and RSS. Pin it to an idle core. `tools/bench_env.sh check` reports whether the
machine is set up for stable numbers; `tools/bench_env.sh run -n 5 -- <args>`
repeats pinned runs and saves per-run results, a median/spread summary and the
environment metadata (see [`BENCHMARK.md`](BENCHMARK.md)). `tools/perf/`
wraps `perf stat`, `perf record`, flame graphs and PEBS load sampling for the
same pinned run.

## Layout

```
include/xmatch/   public API header
include/engine/   internal headers (tick table, price ladder, order book, pool, hash map, engine)
src/              implementation and the extern "C" entry points
tests/            GoogleTest suites
bench/            latency/throughput benchmark
fuzz/             libFuzzer target and seed corpus
tools/            bench_env.sh: environment check and repeated pinned bench runs;
                  perf/: perf stat, perf record, flame graph and perf mem wrappers;
                  strace_loop.sh: syscalls inside the bench's timed loop
```

## Tools

C++23, GCC 13, CMake 3.28, GoogleTest 1.15.2. Developed with Claude
(Anthropic) as a pair-programming aid; all design decisions, code and
documentation were reviewed by the author.

## License

MIT — see [`LICENSE`](LICENSE). Copyright (c) 2025 Serhat Gul.
