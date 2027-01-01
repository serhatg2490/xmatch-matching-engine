# CLAUDE.md

Keep your replies extremely concise and focus on conveying the key information. No unnecessary fluff, no long code snippets.

Whenever working with any third-party library or something similar, you MUST look up the official documentation to ensure that you're working with up-to-date information.

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

`xmatch` — a single-threaded, price/time-priority matching engine for a continuous
cash-equity session, shipped as `libmatching_engine.so` behind three `extern "C"` factory functions
(`xmatch_api_version`, `xmatch_create`, `xmatch_destroy`). Host must be C++ (GCC/Clang); no plain C API. C++23, Linux x86-64,
standard library only; GoogleTest is built only for the test target.

`README.md` is the usage/feature overview 
`DESIGN.md` the data-structure design and the
`BENCHMARK.md` the measured numbers and method.
Keep all three in sync when behaviour or structure changes.

## Build, test, benchmark

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

./build/engine_api_tests    # public-API suite (links the .so)
./build/engine_internal_tests    # detail:: building blocks (links the core)
./build/engine_alloc_tests    # no allocation on order entry (replaced operator new; not under sanitizers)
./build/engine_api_tests --gtest_filter='CancelReplaceTest.*'   # one suite
./build/engine_api_tests --gtest_filter='SessionScenario.*'    # one test
ctest --test-dir build    # all test binaries via gtest_discover_tests

./build/engine_bench [num_ops] [num_instruments] [warmup_ops] [seed] [--profile=NAME] [--rate=OPS_PER_SEC]   # defaults 10000000 120 500000 42 default, back to back; profiles: kProfiles in bench/benchmark_main.cpp; --rate: open loop, latency from due time
taskset -c <idle-core> ./build/engine_bench   # pin for meaningful latency numbers
tools/bench_env.sh check                     # warns: battery, E-core, busy core/SMT sibling; reports governor/turbo
tools/bench_env.sh run -n 5 -- 10000000 120 500000 42   # pinned repeats -> bench-results/<utc>-<sha>/
tools/strace_loop.sh -- <bench args>   # syscalls inside the timed loop (expect 0; exits 1 otherwise)
tools/perf/perf_stat.sh -r 3 -- <bench args>   # pinned perf stat, CSV; perf_event_paranoid <= 1
tools/perf/perf_record.sh -g lbr -- <bench args>   # pinned perf record + per-symbol report.txt; <= 2
tools/perf/perf_mem.sh -b <build-with-g>/engine_bench -- <bench args>   # slow loads by source line/file/memory level (PEBS); <= 1
tools/perf/perf_record.sh -G -b <build-with-g>/engine_bench -- <bench args>   # + flame.svg (inlined frames from -g); FLAMEGRAPH_DIR=FlameGraph clone; -e EVENT samples e.g. cpu_core/LLC-load-misses/pp
```

Library only build (no network requirement, no GoogleTest):

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DENGINE_BUILD_TESTS=OFF -DENGINE_BUILD_BENCH=OFF
```

`-DENGINE_NATIVE_ARCH=ON` adds `-march=native`; it is off by default so builds stay portable.
`-DENGINE_WERROR=ON` makes warnings errors in xmatch's own targets (not GoogleTest).
`-DENGINE_SANITIZER=address|undefined|thread` instruments every target (use with `Debug`;
UBSan is non-recoverable; gtest discovery moves to ctest time). Locally, TSan needs
`setarch -R` (32-bit mmap ASLR entropy → "unexpected memory mapping"). `ENGINE_SANITIZER` also
accepts `address,undefined`.

Fuzzing: `-DENGINE_BUILD_FUZZ=ON` (Clang only) adds `-fsanitize=fuzzer-no-link` to every target
and builds `engine_fuzz` (`fuzz/fuzz_engine.cpp`, links `matching_engine_core`). Build it with
`-DCMAKE_BUILD_TYPE=Debug -DENGINE_SANITIZER=address,undefined -DENGINE_BUILD_TESTS=OFF`, run
`./build-fuzz/engine_fuzz -max_total_time=60 -max_len=4096 fuzz-new fuzz/corpus` (new inputs go to
the first dir; `fuzz/corpus` is the checked-in seed corpus, refresh with `-merge=1`), and replay
one input with `./build-fuzz/engine_fuzz <file>`.

CI (`.github/workflows/ci.yml`): GCC/Clang × Release/Debug with `-Werror` (Debug adds
`_GLIBCXX_ASSERTIONS`), clang ASan/UBSan/TSan, a bench smoke run per job, an
exported-symbol check (exactly the three C entry points), the library-only build on both compilers,
and a minimum-toolchain job (GCC 12, Clang 16 — the versions the API header and README claim).
Test builds also compile `tests/api_header_cxx20.cpp` (the public header alone, as C++20): keep the
header free of C++23 features. A `fuzz` job runs `engine_fuzz` for 60 s under ASan+UBSan from
`fuzz/corpus` and uploads crash inputs as an artifact.

Binaries get a build-tree RUNPATH, so `./build/engine_api_tests` resolves the `.so` with no
`LD_LIBRARY_PATH`.

`configure(instruments, count, max_orders)` reserves `max_orders` pool slots plus the id
index up front (48 B pool + 23–46 B index per order, depending on power-of-two rounding). The bench passes `warmup_ops + num_ops` (10.5M by default, ~1 GB RSS with the bench's buffers);
tests pass `kTestMaxOrders` (2^16, a few MB). That is by design (no hot-path allocation),
not a leak.

## Architecture

Layering, outermost first:

- `include/xmatch/matching_engine_api.hpp` — the entire public contract: scalar types,
  enums, `IEventListener`, `IMatchingEngine`, and the `extern "C"` entry points. It also
  carries the normative prose (validation order, replace semantics, event ordering,
  determinism guarantee). Treat its comments as the spec; the tests assert against them.
- `src/engine_api.cpp` — the C ABI factory. Exports exactly the three symbols.
- `src/engine.cpp` / `include/engine/engine.hpp` — `detail::Engine`: validation, the
  matching loop, FOK feasibility pre-check, cancel and replace. Owns the shared
  `OrderPool`, the `order_id → slot` index, the `instrument_id → book` index, and the
  `TradeId` counter.
- `src/order_book.cpp` / `order_book.hpp` — one book per instrument: two flat
  `std::vector<Level>` arrays (bid/ask) indexed by ladder index, two `LevelBitset`s,
  and a cached best index per side.
- Building blocks in `include/engine/`: `PriceLadder` (price↔dense index, up to 4
  tick-regime segments), `TickTable` (`kTickSchedule`, the single source of truth
  for the 4-bracket tick ladder, plus `constexpr` free functions over it;
  `src/tick_table.cpp` holds only compile-time `static_assert`s on the table,
  and `PriceLadder` segments bands by walking that same table),
  `OrderPool` (fixed-capacity chunked append-only `OrderRecord` store, intrusive FIFO links),
  `LevelBitset` (word-skipping occupancy bitmap), `FlatHashMap` (open-addressing,
  insert/find only).

The load-bearing idea: an instrument's daily price band, fixed at `configure()` time,
bounds the set of prices a resting order can ever have. So the book is an array indexed
by arithmetic instead of a tree — `price_to_index`, `add_resting` and `top_of_book` are
worst-case O(1); `remove_resting` is O(1) except when it empties the best level, where the
bitset scan costs O(1 + d/64) (d = ticks to the next occupied level; not amortized). Everything else (bitset for best-price relocation, intrusive
list for FIFO, append-only pool, custom hash map) exists to keep that path allocation-free.

## Invariants to preserve

These are contract, not style. Changing any of them means changing the API header's
prose and the tests together.

- **No heap allocation, syscall, lock, logging or exception on `submit`/`cancel`/`replace`
  success paths.** All allocation belongs in `configure()`.
- **Fixed order capacity (API v4).** The pool and id index never grow after `configure()`:
  `OrderPool::try_allocate()` returns `kInvalidSlot` when full and the engine rejects with
  `kCapacityExceeded`; the hot path inserts with `FlatHashMap::insert_no_grow()`.
  `kMaxOrderCapacity` (2^32-2) `< kInvalidSlot` keeps every real slot index off the sentinel.
- **No exception crosses the C ABI.** `submit`/`cancel`/`replace`/`top_of_book` are
  `noexcept` with no `try/catch` — nothing they call throws, and the building blocks are
  `static_assert(noexcept(...))`ed in `src/engine.cpp`. Keep it that way: a throwing call
  there terminates rather than being swallowed. Only `configure()` and `xmatch_create()`
  catch exceptions.
- **Listener callbacks are `noexcept` (API v3).** A throwing listener calls `std::terminate`.
- **Order entry returns `[[nodiscard]] ApiCallStatus` (API v6)** — the call's outcome, kept
  apart from `RejectReason` (the order's outcome). `kReentrantCall` (a `dispatching_` flag held
  by `DispatchGuard` for the whole call) is checked first, then `kNotConfigured`; either means
  no state change, no event, no id consumed. Never let a callback mutate the book mid-call: it
  breaks the FOK pre-check and price/time priority. `top_of_book()` stays callable from callbacks.
- **`configure()` gives the strong exception guarantee.** It builds books, indexes and pool
  into locals and commits them with nothrow moves (`static_assert`ed for `OrderPool` and
  `FlatHashMap`), setting `configured_` last. A failed call leaves the engine unconfigured
  and may be retried; only the first *successful* call takes effect.
- **`configure()` reports its outcome** as a `[[nodiscard]] ConfigureResult` (API v2).
  All input validation (pointer, count, `max_orders`, reference price, `band_bps`, ladder size,
  duplicate ids) runs before any book is built and returns `kInvalidArgument`; `bad_alloc` maps to
  `kOutOfMemory`, any other exception to `kInternalError`.
- **Ladder size is capped by level count, not by price (API v5).** A band may span at most
  `kMaxPriceLevels` (2^24) tick-aligned prices. `configure()` checks `price_level_count()`
  (64-bit, `tick_table.hpp`), which walks the band with the same `tick_span_at()` that
  `PriceLadder::build` uses, so validation and allocation cannot disagree; `build` re-checks and
  throws `std::length_error`. This keeps every ladder index in `uint32_t`.
- **Aggregates are 64-bit (API v5).** `Quantity` (one order) is `uint32_t`; any sum of
  quantities — `Level::total_qty`, the FOK pre-check, `TopOfBook` — is `AggregateQuantity`
  (`uint64_t`), which cannot wrap. `Level` stays 16 B because it keeps no order count
  (empty ⇔ `head == kInvalidSlot`).
- **Destruction goes through `xmatch_destroy()` only (API v8).** `~IMatchingEngine` is
  protected (still virtual); `xmatch_destroy` deletes via `detail::Engine*`, accepts
  `nullptr`, and emits no events. The listener is not owned and must stay valid until it returns.
- **Integer price arithmetic only** — `Price` is `int64_t` at 1/10000 units. No `float`
  or `double` anywhere near tick, band, or trade-price math. The band divisor is
  `kBpsPerUnit`, never `kPriceScale` — equal today, unrelated in meaning.
- **Pool slots are never recycled and `FlatHashMap` never erases.** `order_id` is unique
  for the engine's lifetime, so `replace()` allocates a *fresh* slot for `new_order_id`
  rather than renaming the old record.
- **Validation order is fixed** and `submit()` follows the `RejectReason` enum order exactly
  (API v7): instrument, duplicate id, capacity, quantity, side, type, TIF, tick, band.
  Out-of-range `Side`/`OrderType`/`TimeInForce` values are rejected, never defaulted.
  `replace()` checks unknown order, duplicate id, tick, band, capacity. The `order_id` is
  consumed once the order passes the capacity check; it stays spent even if a later step
  rejects the submission.
- **`replace()` re-validates tick/band before registering `new_order_id` or allocating**,
  so a failed same-id replace leaves the original order open and reachable under its own id.
  Priority is judged against *current open* quantity: reprice or size increase goes to the
  back of the queue; a same-price size reduction keeps its place via
  `OrderBook::replace_in_place`, which splices the new slot into the old one's exact
  list position. A `new_quantity` that collapses open quantity to zero is a plain cancel
  and never touches `new_order_id`.
- **Events are synchronous** — all callbacks fire before the triggering call returns.
  That is what makes call-site latency timing meaningful; don't introduce queuing.
- **Determinism**: no dependence on wall-clock, addresses, hash iteration order, or
  uninitialized memory. `TradeId` starts at 1 and increments by 1 (the test listener
  asserts this on every trade).

## Tests

`tests/test_helpers.hpp` carries `RecordingListener` (captures an event stream),
`RecordedEvent` with kind-aware equality, the `Accepted`/`Rejected`/`Trade`/`Canceled`/
`Replaced` constructors, `Px(major, minor4)`, and the `EngineHandle` RAII wrapper around
`xmatch_create`/`xmatch_destroy`. `engine->submit/cancel/replace` go through `CheckedEngine`,
which `EXPECT`s `ApiCallStatus::kOk` on every call; use `engine.raw()` to assert another
status. Re-entrant listener behaviour lives in `test_reentrancy.cpp`. Tests drive the engine through the public API only —
except `test_internal_structures.cpp`, which unit-tests the `detail::` building blocks
directly and checks closed `OrderRecord` state through `detail::Engine::find_record()`. The `.so` builds with hidden visibility plus the `src/matching_engine.map` version script (only the `XMATCH_EXPORT` C entry points
are exported), so the tests are split: `engine_api_tests` links only the `.so`, and
`engine_internal_tests` links `matching_engine_core` — a static library of every source
except `engine_api.cpp`, which the `.so` is also built from. Keep `engine_api.cpp` out of
the core so no test binary can carry its own `xmatch_create` and shadow the `.so`'s.

`test_session_scenario.cpp` asserts one end-to-end run event-for-event against an exact
expected vector; it is the regression net for event ordering and replace semantics, so
expect it to fail first when either changes. New behaviour that the API header describes
should also get a targeted test in the matching/validation/cancel-replace/configure file it
belongs to.

`test_differential.cpp` runs seeded random order flow through the engine and `RefModel`
(a `std::map`/`std::deque` book with its own tick/band rules) and asserts identical events
and `top_of_book()` after every call. A contract change must be mirrored in `RefModel`.
A failure prints the seed and op index; profiles also assert that every reject/cancel
reason was exercised. `RefModel` lives in `tests/ref_model.hpp`, the generator and gtest glue in
`tests/differential_support.hpp`. `ref_model.hpp`, `recorded_event.hpp` (event records and
constructors, included by `test_helpers.hpp`) and `engine_invariants.hpp` must stay gtest-free:
the fuzzer includes them. A broken model invariant throws (`model_bug`), failing the test.
`test_internal_invariants.cpp` replays the same flow on `detail::Engine` and runs
`tests/engine_invariants.hpp` after every op (level sums, bitset ⇔ occupancy, best indices,
FIFO links, id index; a full pool scan every 512 ops) through the read-only
`Engine::pool()/books()` and `OrderBook::level_count()/level_marked()` accessors. It catches
book corruption at the op that causes it, before it surfaces as a wrong event or a hang.

`test_no_allocation.cpp` is its own binary, `engine_alloc_tests` (links the `.so`): it
replaces every global `operator new`, counts only while an engine call runs, and asserts 0
over a flow that hits every reject reason; a sanity test checks that `configure()` does
count (the `.so`'s `new` binds to the replacement). Its listener only counts — recording
events would allocate inside the window. CMake skips it when `ENGINE_SANITIZER` is set.

## Scope

Deliberately out of scope, and should stay that way unless asked: opening/closing
auctions, circuit breakers, self-trade prevention, accounts/positions, persistence,
networking, multithreading.

## Documentation

### Feed Documentation

If the user prompts to generate project documentation for posting to feeds, use the FeedImageCreator.md subagent for creation of visual image files and use the FeedTextCreator.md subagent for creation of text files.

Put all the files in the docs folder in the main directory of the project. If does not exist, create
that folder.
