// Dependency-free benchmark: seeded mix over 100+ instruments (--profile picks
// the mix, see kProfiles), warm-up discarded, every call timed; open orders
// tracked from events. Results: BENCHMARK.md.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "xmatch/matching_engine_api.hpp"
#include "engine/tick_table.hpp"

using namespace xmatch;

namespace {

enum class EvKind : std::uint8_t { kAccepted, kTrade, kCanceled, kReplaced };

struct Ev {
    EvKind kind;
    OrderId a;    // the order; trade: resting; replaced: old
    OrderId b;    // trade: aggressive; replaced: new
    Quantity qty; // trade: filled; replaced: new open quantity
};

constexpr std::size_t kRejectReasons = static_cast<std::size_t>(RejectReason::kUnknownOrder) + 1;

// Callbacks run inside the timed call, so they only append; state is updated after.
struct BufferListener final : IEventListener {
    std::vector<Ev> buf;
    std::uint64_t accepted = 0, rejected = 0, trades = 0, canceled = 0, replaced = 0;
    std::array<std::uint64_t, kRejectReasons> rejects{};

    // At most max_qty trades + 2 events per call.
    explicit BufferListener(Quantity max_qty) { buf.reserve(std::size_t{max_qty} + 2); }

    void on_accepted(OrderId id) noexcept override {
        ++accepted;
        buf.push_back({EvKind::kAccepted, id, 0, 0});
    }
    void on_rejected(OrderId, RejectReason r) noexcept override {
        ++rejected;
        ++rejects[static_cast<std::size_t>(r)];
    }
    void on_trade(TradeId, InstrumentId, Price, Quantity q, OrderId resting, OrderId aggressive,
                  Side) noexcept override {
        ++trades;
        buf.push_back({EvKind::kTrade, resting, aggressive, q});
    }
    void on_canceled(OrderId id, Quantity, CancelReason) noexcept override {
        ++canceled;
        buf.push_back({EvKind::kCanceled, id, 0, 0});
    }
    void on_replaced(OrderId old_id, OrderId new_id, Price, Quantity open_qty) noexcept override {
        ++replaced;
        buf.push_back({EvKind::kReplaced, old_id, new_id, open_qty});
    }
};

struct OpenOrder {
    OrderId id;
    Quantity remaining;
    std::uint16_t inst_idx;
    Side side;
};

// Resting orders, rebuilt from events; O(1) add/remove by id.
class OpenBook {
public:
    explicit OpenBook(std::size_t max_id) : pos_of_(max_id + 1, kNone) {
        open_.resize(max_id); // pre-fault, as for the other buffers
        open_.clear();
    }

    bool empty() const { return open_.empty(); }
    std::size_t size() const { return open_.size(); }
    const OpenOrder& at(std::size_t i) const { return open_[i]; }

    // `candidate`: the Day limit just submitted; it rests if accepted and not filled.
    void apply(const std::vector<Ev>& evs, const OpenOrder* candidate) {
        for (const Ev& e : evs) {
            switch (e.kind) {
                case EvKind::kAccepted:
                    if (candidate && candidate->id == e.a) add(*candidate);
                    break;
                case EvKind::kTrade:
                    fill(e.a, e.qty);
                    fill(e.b, e.qty);
                    break;
                case EvKind::kCanceled:
                    remove(e.a);
                    break;
                case EvKind::kReplaced: {
                    OpenOrder n = open_[pos_of_[e.a]]; // only open orders are replaced
                    remove(e.a);
                    n.id = e.b;
                    n.remaining = e.qty;
                    add(n);
                    break;
                }
            }
        }
    }

private:
    static constexpr std::uint32_t kNone = UINT32_MAX;

    void add(const OpenOrder& o) {
        pos_of_[o.id] = static_cast<std::uint32_t>(open_.size());
        open_.push_back(o);
    }
    void fill(OrderId id, Quantity q) {
        std::uint32_t p = pos_of_[id];
        if (p != kNone && (open_[p].remaining -= q) == 0) remove(id);
    }
    void remove(OrderId id) {
        std::uint32_t p = pos_of_[id];
        if (p == kNone) return; // IOC/FOK remainder: never rested
        pos_of_[open_.back().id] = p;
        open_[p] = open_.back();
        open_.pop_back();
        pos_of_[id] = kNone;
    }

    std::vector<OpenOrder> open_;
    std::vector<std::uint32_t> pos_of_;
};

enum class OpKind : std::uint8_t { kPassive, kCancel, kReplace, kAggressive };
constexpr std::array<const char*, 4> kOpKindNames{"passive", "cancel", "replace", "aggressive"};

// Empty now() pair: the floor in every sample; reported, not subtracted.
double timer_overhead_ns() {
    std::vector<std::uint64_t> s(1'000'000);
    for (auto& v : s) {
        auto t0 = std::chrono::steady_clock::now();
        v = static_cast<std::uint64_t>((std::chrono::steady_clock::now() - t0).count());
    }
    std::sort(s.begin(), s.end());
    return static_cast<double>(s[s.size() / 2]);
}

// perf --control fifo pair from tools/perf; limits counting to the timed loop.
class PerfControl {
public:
    PerfControl() {
        const char* ctl = std::getenv("XMATCH_PERF_CTL");
        const char* ack = std::getenv("XMATCH_PERF_ACK");
        if (!ctl || !ack) return;
        ctl_ = ::open(ctl, O_WRONLY | O_CLOEXEC);
        ack_ = ::open(ack, O_RDONLY | O_CLOEXEC);
        if (ctl_ < 0 || ack_ < 0) {
            std::fprintf(stderr, "cannot open perf control fifos\n");
            std::exit(1);
        }
    }
    ~PerfControl() {
        if (ctl_ >= 0) ::close(ctl_);
        if (ack_ >= 0) ::close(ack_);
    }
    PerfControl(const PerfControl&) = delete;
    PerfControl& operator=(const PerfControl&) = delete;

    void enable() { send("enable\n"); }
    void disable() { send("disable\n"); }

private:
    // Blocks until perf acks, so the switch happens exactly here.
    void send(const char* cmd) {
        if (ctl_ < 0) return;
        char ack[8];
        if (::write(ctl_, cmd, std::strlen(cmd)) < 0 || ::read(ack_, ack, sizeof ack) <= 0) {
            std::fprintf(stderr, "perf control: %s failed\n", cmd);
            std::exit(1);
        }
    }

    int ctl_ = -1;
    int ack_ = -1;
};

std::size_t current_rss_bytes() {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.compare(0, 6, "VmRSS:") == 0) {
            return static_cast<std::size_t>(std::strtoull(line.c_str() + 6, nullptr, 10)) * 1024;
        }
    }
    return 0;
}

double percentile(const std::vector<std::uint64_t>& sorted_ns, double p) {
    if (sorted_ns.empty()) return 0.0;
    double idx = p * static_cast<double>(sorted_ns.size() - 1);
    std::size_t lo = static_cast<std::size_t>(idx);
    std::size_t hi = std::min(lo + 1, sorted_ns.size() - 1);
    double frac = idx - static_cast<double>(lo);
    return static_cast<double>(sorted_ns[lo]) * (1.0 - frac) + static_cast<double>(sorted_ns[hi]) * frac;
}

constexpr int kPassiveQtyMax = 500;
constexpr std::size_t kWindows = 10; // equal slices of the timed loop

// State at the end of a window.
struct WindowEnd {
    std::uint64_t op;
    std::chrono::steady_clock::time_point time;
    std::size_t open_orders;
};

struct Profile {
    const char* name;
    int passive, cancel, replace, aggressive; // percent of ops
    int aggr_qty_min, aggr_qty_max;
    int passive_ticks; // max distance from the reference
    bool zipf;         // instrument popularity ~ 1/rank
};

constexpr std::array<Profile, 5> kProfiles{{
    {"default", 55, 25, 10, 10, 1, 500, 20, false},
    {"cancel-heavy", 35, 32, 32, 1, 1, 500, 20, false},
    {"aggressive-heavy", 60, 10, 5, 25, 500, 5000, 20, false},
    {"deep-book", 55, 25, 10, 10, 1, 500, 200, false},
    {"hot-instrument", 55, 25, 10, 10, 1, 500, 20, true},
}};
static_assert(std::all_of(kProfiles.begin(), kProfiles.end(), [](const Profile& p) {
    return p.passive + p.cancel + p.replace + p.aggressive == 100;
}));

struct Args {
    const Profile* profile = &kProfiles[0];
    std::uint64_t rate = 0; // ops/s, open loop; 0: back to back
    std::uint64_t num_ops = 10'000'000;
    std::size_t num_instruments = 120;
    std::uint64_t warmup_ops = 500'000;
    std::uint64_t seed = 42;
};

Args parse_args(int argc, char** argv) {
    Args a;
    std::vector<const char*> pos;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--", 0) != 0) {
            pos.push_back(argv[i]);
            continue;
        }
        if (arg.rfind("--rate=", 0) == 0) {
            a.rate = std::strtoull(arg.c_str() + 7, nullptr, 10);
            if (a.rate == 0 || a.rate > 1'000'000'000) {
                std::fprintf(stderr, "--rate must be in [1, 1000000000] ops/s\n");
                std::exit(1);
            }
            continue;
        }
        const auto it = std::find_if(kProfiles.begin(), kProfiles.end(), [&](const Profile& p) {
            return arg == std::string("--profile=") + p.name;
        });
        if (it == kProfiles.end()) {
            std::fprintf(stderr, "unknown option: %s\noptions: --rate=OPS_PER_SEC --profile=NAME, one of:", arg.c_str());
            for (const Profile& p : kProfiles) std::fprintf(stderr, " %s", p.name);
            std::fprintf(stderr, "\n");
            std::exit(1);
        }
        a.profile = &*it;
    }
    if (pos.size() > 0) a.num_ops = std::strtoull(pos[0], nullptr, 10);
    if (pos.size() > 1) a.num_instruments = static_cast<std::size_t>(std::strtoull(pos[1], nullptr, 10));
    if (pos.size() > 2) a.warmup_ops = std::strtoull(pos[2], nullptr, 10);
    if (pos.size() > 3) a.seed = std::strtoull(pos[3], nullptr, 10);
    return a;
}

} // namespace

int main(int argc, char** argv) {
    Args args = parse_args(argc, argv);
    const Profile& prof = *args.profile;

    std::printf("xmatch matching engine benchmark\n");
    std::printf("  profile=%s ops=%llu warmup=%llu instruments=%zu seed=%llu\n", prof.name,
                 static_cast<unsigned long long>(args.num_ops),
                 static_cast<unsigned long long>(args.warmup_ops),
                 args.num_instruments,
                 static_cast<unsigned long long>(args.seed));

    if (args.num_instruments == 0 || args.num_instruments > UINT16_MAX) {
        std::fprintf(stderr, "num_instruments must be in [1, %u]\n", UINT16_MAX);
        return 1;
    }

    BufferListener listener(static_cast<Quantity>(std::max(kPassiveQtyMax, prof.aggr_qty_max)));
    IMatchingEngine* engine = xmatch_create(&listener);
    if (!engine) {
        std::fprintf(stderr, "xmatch_create failed\n");
        return 1;
    }

    // --- instrument setup (not timed; configure() is called once) --------
    std::mt19937_64 setup_rng(args.seed);
    std::uniform_real_distribution<double> price_try_dist(5.0, 480.0);

    std::vector<InstrumentConfig> configs;
    configs.reserve(args.num_instruments);
    for (std::size_t i = 0; i < args.num_instruments; ++i) {
        Price ref = static_cast<Price>(price_try_dist(setup_rng) * 10000.0);
        Price step = xmatch::detail::tick_size(ref);
        ref -= ref % step;
        if (ref <= 0) ref = step;
        configs.push_back(InstrumentConfig{static_cast<InstrumentId>(i + 1), ref, 1000u});
    }
    
    // At most one id per op: warmup + timed ops never hits kCapacityExceeded.
    const std::uint64_t max_orders = args.warmup_ops + args.num_ops;
    if (max_orders == 0 || max_orders > kMaxOrderCapacity) {
        std::fprintf(stderr, "warmup_ops + num_ops must be in [1, %u]\n", kMaxOrderCapacity);
        return 1;
    }
    if (engine->configure(configs.data(), configs.size(),
                          static_cast<std::uint32_t>(max_orders)) != ConfigureResult::kOk) {
        std::fprintf(stderr, "Engine configuration failed\n");
        return 1;
    }

    std::vector<Price> inst_tick(args.num_instruments);
    std::vector<int> inst_depth(args.num_instruments); // passive_ticks, cut to the band
    for (std::size_t i = 0; i < args.num_instruments; ++i) {
        const Price ref = configs[i].reference_price;
        const auto band = xmatch::detail::band_limits(ref, configs[i].band_bps);
        inst_tick[i] = xmatch::detail::tick_size(ref);
        const Price room = std::min(ref - band.lo, band.hi - ref) / inst_tick[i];
        inst_depth[i] = static_cast<int>(std::clamp<Price>(room, 1, prof.passive_ticks));
    }

    // --- workload generator state ------------------------------------------
    std::mt19937_64 rng(args.seed ^ 0x9E3779B97F4A7C15ULL);
    std::uniform_int_distribution<int> op_pct(0, 99);
    std::uniform_int_distribution<std::size_t> inst_pick(0, args.num_instruments - 1);
    std::uniform_int_distribution<int> side_pick(0, 1);
    std::vector<double> zipf_weights(args.num_instruments);
    for (std::size_t i = 0; i < zipf_weights.size(); ++i) zipf_weights[i] = 1.0 / static_cast<double>(i + 1);
    std::discrete_distribution<std::size_t> zipf_pick(zipf_weights.begin(), zipf_weights.end());
    std::uniform_int_distribution<int> aggressive_offset_pick(20, 60);
    std::uniform_int_distribution<int> qty_pick(1, kPassiveQtyMax);
    std::uniform_int_distribution<int> aggr_qty_pick(prof.aggr_qty_min, prof.aggr_qty_max);
    std::uniform_int_distribution<int> submarket_pick(0, 3);

    // resize()+clear() pre-faults the pages so first-touch faults stay out
    // of the timed loop.
    OpenBook book(max_orders);
    OrderId next_id = 1;

    // Passive quotes: bids below, asks above the reference, so they rest.
    auto gen_passive_price = [&](std::size_t inst_idx, Side side) -> Price {
        Price ref = configs[inst_idx].reference_price;
        std::uniform_int_distribution<int> offset_pick(1, inst_depth[inst_idx]);
        Price delta = static_cast<Price>(offset_pick(rng)) * inst_tick[inst_idx];
        Price p = (side == Side::kBuy) ? (ref - delta) : (ref + delta);
        if (p <= 0) p = inst_tick[inst_idx];
        return p;
    };
    // Aggressive quotes: well past the reference, so they cross.
    auto gen_aggressive_price = [&](std::size_t inst_idx, Side side) -> Price {
        Price ref = configs[inst_idx].reference_price;
        Price delta = static_cast<Price>(aggressive_offset_pick(rng)) * inst_tick[inst_idx];
        Price p = (side == Side::kBuy) ? (ref + delta) : (ref - delta);
        if (p <= 0) p = inst_tick[inst_idx];
        return p;
    };

    std::vector<std::uint64_t> latencies_ns;
    latencies_ns.resize(args.num_ops); // pre-fault; see OpenBook comment above
    latencies_ns.clear();
    std::vector<OpKind> kinds;
    kinds.resize(args.num_ops);
    kinds.clear();

    // Non-kOk calls; checked after the run.
    std::uint64_t failed_calls = 0;
    // Open loop: op i is due at pace_start + i / rate; latency counts from there.
    std::chrono::steady_clock::time_point pace_start;
    std::uint64_t late_starts = 0;
    auto wait_until_due = [&] {
        const auto due = pace_start + std::chrono::nanoseconds(latencies_ns.size() * 1'000'000'000 / args.rate);
        if (std::chrono::steady_clock::now() > due) {
            ++late_starts;
        } else {
            while (std::chrono::steady_clock::now() < due) {}
        }
        return due;
    };
    // Only the engine call is timed; events are applied to `book` after.
    auto call = [&](bool timed, OpKind kind, const OpenOrder* candidate, auto&& engine_call) {
        auto t0 = (timed && args.rate != 0) ? wait_until_due() : std::chrono::steady_clock::now();
        ApiCallStatus status = engine_call();
        auto t1 = std::chrono::steady_clock::now();
        if (timed) {
            latencies_ns.push_back(static_cast<std::uint64_t>((t1 - t0).count()));
            kinds.push_back(kind);
        }
        if (status != ApiCallStatus::kOk) ++failed_calls;
        book.apply(listener.buf, candidate);
        listener.buf.clear();
    };
    auto run_one = [&](bool timed) {
        int r = op_pct(rng);
        if (r >= prof.passive && book.empty()) r = 0; // no cancel/replace targets yet; fall back to a new order
        std::size_t inst_idx = prof.zipf ? zipf_pick(rng) : inst_pick(rng);
        InstrumentId inst = static_cast<InstrumentId>(inst_idx + 1);

        if (r < prof.passive) { // new limit day order
            NewOrder o{};
            o.order_id = next_id++;
            o.instrument_id = inst;
            o.side = side_pick(rng) ? Side::kSell : Side::kBuy;
            o.type = OrderType::kLimit;
            o.tif = TimeInForce::kDay;
            o.price = gen_passive_price(inst_idx, o.side);
            o.quantity = static_cast<Quantity>(qty_pick(rng));

            const OpenOrder candidate{o.order_id, o.quantity, static_cast<std::uint16_t>(inst_idx), o.side};
            call(timed, OpKind::kPassive, &candidate, [&] { return engine->submit(o); });

        } else if (r < prof.passive + prof.cancel) { // cancel
            std::uniform_int_distribution<std::size_t> pick(0, book.size() - 1);
            CancelOrder c{book.at(pick(rng)).id};
            call(timed, OpKind::kCancel, nullptr, [&] { return engine->cancel(c); });

        } else if (r < 100 - prof.aggressive) { // replace
            std::uniform_int_distribution<std::size_t> pick(0, book.size() - 1);
            const OpenOrder target = book.at(pick(rng));
            ReplaceOrder req{};
            req.order_id = target.id;
            req.new_order_id = next_id++;
            req.new_price = gen_passive_price(target.inst_idx, target.side);
            req.new_quantity = static_cast<Quantity>(qty_pick(rng));
            call(timed, OpKind::kReplace, nullptr, [&] { return engine->replace(req); });

        } else { // marketable / IOC / market flow
            int kind = submarket_pick(rng);
            NewOrder o{};
            o.order_id = next_id++;
            o.instrument_id = inst;
            o.side = side_pick(rng) ? Side::kSell : Side::kBuy;
            o.quantity = static_cast<Quantity>(aggr_qty_pick(rng));
            switch (kind) {
                case 0: // aggressive limit IOC, biased to cross
                    o.type = OrderType::kLimit;
                    o.tif = TimeInForce::kIoc;
                    o.price = gen_aggressive_price(inst_idx, o.side);
                    break;
                case 1: // market IOC
                    o.type = OrderType::kMarket;
                    o.tif = TimeInForce::kIoc;
                    o.price = 0;
                    break;
                case 2: // aggressive limit FOK
                    o.type = OrderType::kLimit;
                    o.tif = TimeInForce::kFok;
                    o.price = gen_aggressive_price(inst_idx, o.side);
                    break;
                default: // market FOK
                    o.type = OrderType::kMarket;
                    o.tif = TimeInForce::kFok;
                    o.price = 0;
                    break;
            }

            // IOC/FOK never rest: no candidate.
            call(timed, OpKind::kAggressive, nullptr, [&] { return engine->submit(o); });
        }
    };

    const double timer_ns = timer_overhead_ns();
    for (std::uint64_t i = 0; i < args.warmup_ops; ++i) run_one(false);

    PerfControl perf;
    std::size_t rss_before = current_rss_bytes();
    const std::size_t open_before = book.size();
    std::array<WindowEnd, kWindows> windows{};
    perf.enable();
    auto wall_start = std::chrono::steady_clock::now();
    pace_start = wall_start;
    std::uint64_t op = 0;
    for (std::size_t w = 0; w < kWindows; ++w) {
        const std::uint64_t end = args.num_ops * (w + 1) / kWindows;
        for (; op < end; ++op) run_one(true);
        windows[w] = {end, std::chrono::steady_clock::now(), book.size()};
    }
    auto wall_end = windows.back().time;
    perf.disable();
    std::size_t rss_after = current_rss_bytes();

    double wall_seconds = std::chrono::duration<double>(wall_end - wall_start).count();
    double throughput = static_cast<double>(latencies_ns.size()) / wall_seconds;

    std::vector<std::uint64_t> sorted = latencies_ns;
    std::sort(sorted.begin(), sorted.end());
    std::uint64_t max_ns = sorted.empty() ? 0 : sorted.back();

    std::printf("\n--- results (%zu timed ops, wall=%.3fs) ---\n", sorted.size(), wall_seconds);
    std::printf("throughput: %.0f ops/sec\n", throughput);
    const double late_pct =
        sorted.empty() ? 0.0 : 100.0 * static_cast<double>(late_starts) / static_cast<double>(sorted.size());
    if (args.rate != 0) {
        std::printf("open loop: %llu ops/sec target, %.2f%% started late; latency from due time\n",
                    static_cast<unsigned long long>(args.rate), late_pct);
    }
    std::printf("p50:   %8.0f ns\n", percentile(sorted, 0.50));
    std::printf("p90:   %8.0f ns\n", percentile(sorted, 0.90));
    std::printf("p99:   %8.0f ns\n", percentile(sorted, 0.99));
    std::printf("p99.9: %8.0f ns\n", percentile(sorted, 0.999));
    std::printf("max:   %8llu ns\n", static_cast<unsigned long long>(max_ns));
    std::printf("timer overhead (empty now() pair, p50): %.0f ns, included above\n", timer_ns);

    std::printf("\n%-10s %10s %8s %8s %8s %8s %10s\n", "op", "count", "p50", "p90", "p99", "p99.9", "max");
    for (std::size_t k = 0; k < kOpKindNames.size(); ++k) {
        std::vector<std::uint64_t> sub;
        for (std::size_t i = 0; i < latencies_ns.size(); ++i) {
            if (static_cast<std::size_t>(kinds[i]) == k) sub.push_back(latencies_ns[i]);
        }
        std::sort(sub.begin(), sub.end());
        std::printf("%-10s %10zu %8.0f %8.0f %8.0f %8.0f %10llu\n", kOpKindNames[k], sub.size(),
                    percentile(sub, 0.50), percentile(sub, 0.90), percentile(sub, 0.99), percentile(sub, 0.999),
                    static_cast<unsigned long long>(sub.empty() ? 0 : sub.back()));
    }

    // Drift within the run.
    std::printf("\n%-10s %10s %8s %8s %8s %8s %10s %10s %12s\n", "window", "count", "p50", "p90", "p99", "p99.9",
                "max", "ops/sec", "open orders");
    WindowEnd prev{0, wall_start, open_before};
    for (std::size_t w = 0; w < kWindows; ++w) {
        const WindowEnd& cur = windows[w];
        std::vector<std::uint64_t> sub(latencies_ns.begin() + static_cast<std::ptrdiff_t>(prev.op),
                                       latencies_ns.begin() + static_cast<std::ptrdiff_t>(cur.op));
        std::sort(sub.begin(), sub.end());
        const double secs = std::chrono::duration<double>(cur.time - prev.time).count();
        std::printf("%-10zu %10zu %8.0f %8.0f %8.0f %8.0f %10llu %10.0f %12zu\n", w + 1, sub.size(),
                    percentile(sub, 0.50), percentile(sub, 0.90), percentile(sub, 0.99), percentile(sub, 0.999),
                    static_cast<unsigned long long>(sub.empty() ? 0 : sub.back()),
                    static_cast<double>(sub.size()) / secs, cur.open_orders);
        prev = cur;
    }
    std::printf("\nRSS before timed loop: %.1f MB\n", rss_before / (1024.0 * 1024.0));
    std::printf("RSS after timed loop:  %.1f MB\n", rss_after / (1024.0 * 1024.0));
    std::printf("open orders: %zu before, %zu after timed loop\n", open_before, book.size());
    std::printf("events: accepted=%llu rejected=%llu trades=%llu canceled=%llu replaced=%llu\n",
                 static_cast<unsigned long long>(listener.accepted),
                 static_cast<unsigned long long>(listener.rejected),
                 static_cast<unsigned long long>(listener.trades),
                 static_cast<unsigned long long>(listener.canceled),
                 static_cast<unsigned long long>(listener.replaced));
    std::printf("rejects by reason:");
    for (std::size_t r = 0; r < kRejectReasons; ++r) {
        if (listener.rejects[r] != 0) {
            std::printf(" %zu=%llu", r, static_cast<unsigned long long>(listener.rejects[r]));
        }
    }
    std::printf("%s\n", listener.rejected == 0 ? " none" : "");
    // Machine-readable summary (key=value); tools/bench_env.sh aggregates it.
    std::printf("RESULT ops=%zu ops_per_sec=%.0f p50_ns=%.0f p90_ns=%.0f p99_ns=%.0f p999_ns=%.0f max_ns=%llu"
                " rss_mb=%.1f timer_ns=%.0f rate=%llu late_pct=%.2f\n",
                sorted.size(), throughput, percentile(sorted, 0.50), percentile(sorted, 0.90),
                percentile(sorted, 0.99), percentile(sorted, 0.999), static_cast<unsigned long long>(max_ns),
                rss_after / (1024.0 * 1024.0), timer_ns, static_cast<unsigned long long>(args.rate), late_pct);

    xmatch_destroy(engine);
    // Exact tracking: cancel/replace only target open orders.
    const auto unknown = listener.rejects[static_cast<std::size_t>(RejectReason::kUnknownOrder)];
    if (unknown != 0) {
        std::fprintf(stderr, "%llu kUnknownOrder rejects: open-order tracking is wrong\n",
                     static_cast<unsigned long long>(unknown));
        return 1;
    }
    if (failed_calls != 0) {
        // Any non-kOk call invalidates the numbers.
        std::fprintf(stderr, "%llu calls did not return ApiCallStatus::kOk\n",
                     static_cast<unsigned long long>(failed_calls));
        return 1;
    }
    return 0;
}
