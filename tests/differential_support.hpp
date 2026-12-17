#pragma once
// Reference model and seeded op generator shared by the differential tests.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <ostream>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "ref_model.hpp"
#include "test_helpers.hpp"
#include "xmatch/matching_engine_api.hpp"

namespace xmatch::test::diff {

// Instruments straddle every tick-bracket boundary; id 3 has a 6-level ladder.
inline const std::vector<InstrumentConfig> kInstruments = {
    {.instrument_id = 7, .reference_price = Px(19, 5000), .band_bps = 1000},
    {.instrument_id = 1000, .reference_price = Px(48), .band_bps = 800},
    {.instrument_id = 42, .reference_price = Px(97), .band_bps = 500},
    {.instrument_id = 3, .reference_price = Px(0, 300), .band_bps = 10000},
};
inline constexpr InstrumentId kUnknownInstrument = 999'999;
inline constexpr OrderId kNeverUsedBase = OrderId{1} << 40; // above any generated fresh id

struct Profile {
    const char* name;
    std::uint64_t seed;
    int ops;
    std::uint32_t max_orders;
    int spread_pct; // price spread around reference, % of the band half-width
    bool expect_capacity;
};

inline void PrintTo(const Profile& p, std::ostream* os) { *os << p.name << "/seed" << p.seed; }

inline std::string profile_name(const ::testing::TestParamInfo<Profile>& info) {
    return std::string(info.param.name) + "_seed" + std::to_string(info.param.seed);
}

class OpGenerator {
public:
    OpGenerator(const Profile& p, const RefModel& model) : p_(p), model_(model), rng_(p.seed) {}

    Op next() {
        const std::uint64_t r = rng_.below(100);
        if (r < 60) return gen_new();
        if (r < 78) return gen_cancel();
        return gen_replace();
    }

private:
    const InstrumentConfig& pick_instrument() { return kInstruments[rng_.below(kInstruments.size())]; }

    OrderId fresh_id() { return next_id_++; }
    OrderId used_id() { return static_cast<OrderId>(rng_.between(1, static_cast<std::int64_t>(next_id_ - 1))); }

    Price snap_down(Price p) { return p - p % ref_tick(p); }

    Price gen_price(const InstrumentConfig& inst) {
        const Band& b = model_.band(inst.instrument_id);
        const std::uint64_t r = rng_.below(1000);
        if (r < 10) return snap_down(std::max<Price>(1, inst.reference_price)) + 1; // off tick
        if (r < 20) {                                                                // just below band
            const Price x = b.lo - 1;
            return x > 0 ? snap_down(x) : x;
        }
        if (r < 30) {                                                                // just above band
            Price x = b.hi + 1;
            while (!ref_aligned(x)) ++x;
            return x;
        }
        if (r < 40) return b.lo;
        if (r < 50) return b.hi;
        if (r < 55) return -rng_.between(0, 1000);
        const Price half = inst.reference_price * static_cast<Price>(inst.band_bps) / 10000;
        const Price span = std::max(half * p_.spread_pct / 100, 2 * ref_tick(inst.reference_price));
        Price raw = inst.reference_price + rng_.between(-span, span);
        if (raw < 1) raw = 1;
        const Price snapped = snap_down(raw);
        return snapped > 0 ? snapped : ref_tick(1);
    }

    Quantity gen_qty() {
        if (rng_.per_mille(10)) return 0;
        if (rng_.per_mille(10)) {
            return static_cast<Quantity>(rng_.between(1'000'000'000, std::numeric_limits<Quantity>::max()));
        }
        return static_cast<Quantity>(rng_.between(1, 100));
    }

    NewOrder gen_new() {
        NewOrder o{};
        const InstrumentConfig& inst = pick_instrument();
        o.instrument_id = rng_.per_mille(20) ? kUnknownInstrument : inst.instrument_id;
        o.order_id = (rng_.per_mille(20) && next_id_ > 1) ? used_id() : fresh_id();
        o.side = rng_.chance(50) ? Side::kBuy : Side::kSell;
        if (rng_.per_mille(10)) o.side = static_cast<Side>(rng_.between(2, 255));
        const bool market = rng_.chance(15);
        o.type = market ? OrderType::kMarket : OrderType::kLimit;
        if (rng_.per_mille(10)) o.type = static_cast<OrderType>(rng_.between(2, 255));
        const std::uint64_t t = rng_.below(100);
        if (market) {
            o.tif = t < 50 ? TimeInForce::kIoc : t < 95 ? TimeInForce::kFok : TimeInForce::kDay;
            o.price = rng_.between(-5, Px(500)); // must be ignored
        } else {
            o.tif = t < 60 ? TimeInForce::kDay : t < 85 ? TimeInForce::kIoc : TimeInForce::kFok;
            o.price = gen_price(inst);
        }
        if (rng_.per_mille(10)) o.tif = static_cast<TimeInForce>(rng_.between(3, 255));
        o.quantity = gen_qty();
        return o;
    }

    CancelOrder gen_cancel() {
        const std::uint64_t r = rng_.below(100);
        if (r < 85) {
            if (auto id = model_.random_open(rng_)) return CancelOrder{*id};
        }
        if (r < 95 && next_id_ > 1) return CancelOrder{used_id()};
        return CancelOrder{kNeverUsedBase + rng_.below(1000)};
    }

    ReplaceOrder gen_replace() {
        ReplaceOrder r{};
        std::optional<OpenView> view;
        if (rng_.chance(85)) {
            if (auto id = model_.random_open(rng_)) view = model_.find_open(*id);
        }
        if (view) {
            r.order_id = view->order.id;
        } else {
            r.order_id = (rng_.chance(70) && next_id_ > 1) ? used_id() : kNeverUsedBase + rng_.below(1000);
        }

        const std::uint64_t id_pick = rng_.below(100);
        if (id_pick < 55) r.new_order_id = fresh_id();
        else if (id_pick < 85) r.new_order_id = r.order_id;
        else r.new_order_id = next_id_ > 1 ? used_id() : fresh_id();

        const InstrumentConfig* inst = &pick_instrument();
        if (view) {
            for (const InstrumentConfig& c : kInstruments) {
                if (c.instrument_id == view->instrument_id) inst = &c;
            }
        }
        r.new_price = (view && rng_.chance(50)) ? view->order.price : gen_price(*inst);

        if (!view) {
            r.new_quantity = static_cast<Quantity>(rng_.between(0, 100));
            return r;
        }
        const std::uint64_t filled = view->order.filled;
        const std::uint64_t total = filled + view->order.open;
        const std::uint64_t max_q = std::numeric_limits<Quantity>::max();
        std::uint64_t q = total;
        const std::uint64_t k = rng_.below(100);
        if (k < 20) q = total;                                                                   // same size
        else if (k < 45) q = total - static_cast<std::uint64_t>(rng_.between(1, view->order.open)); // reduce
        else if (k < 70) q = std::min(max_q, total + static_cast<std::uint64_t>(rng_.between(1, 50))); // increase
        else if (k < 80) q = filled == 0 ? 0 : static_cast<std::uint64_t>(rng_.between(0, static_cast<std::int64_t>(filled)));
        else q = static_cast<std::uint64_t>(rng_.between(1, 200));
        r.new_quantity = static_cast<Quantity>(q);
        return r;
    }

    const Profile& p_;
    const RefModel& model_;
    Rng rng_;
    OrderId next_id_ = 1;
};

inline std::string tob_str(const TopOfBook& t) {
    std::ostringstream os;
    os << "bid " << t.bid_quantity << "@" << t.bid_price << " ask " << t.ask_quantity << "@" << t.ask_price;
    return os.str();
}

// Prices are only meaningful when the side has quantity.
inline bool tob_equal(const TopOfBook& a, const TopOfBook& b) {
    return a.bid_quantity == b.bid_quantity && a.ask_quantity == b.ask_quantity &&
           (a.bid_quantity == 0 || a.bid_price == b.bid_price) &&
           (a.ask_quantity == 0 || a.ask_price == b.ask_price);
}

// Engine vs. model top of book on every instrument (and an unknown one).
inline ::testing::AssertionResult tob_matches(const IMatchingEngine& engine, const RefModel& model) {
    for (const InstrumentConfig& c : kInstruments) {
        const TopOfBook got = engine.top_of_book(c.instrument_id);
        const TopOfBook want = model.top_of_book(c.instrument_id);
        if (!tob_equal(got, want)) {
            return ::testing::AssertionFailure() << "instrument " << c.instrument_id << "\n  engine: "
                                                 << tob_str(got) << "\n  model:  " << tob_str(want);
        }
    }
    if (!tob_equal(engine.top_of_book(kUnknownInstrument), TopOfBook{})) {
        return ::testing::AssertionFailure() << "unknown instrument has a non-empty top of book";
    }
    return ::testing::AssertionSuccess();
}

// Tallies which outcomes a run exercised, so a generator change cannot silently hollow it out.
struct Coverage {
    std::array<int, 10> rejects{};
    std::array<int, 4> cancels{};
    int trades = 0;
    int replaces = 0;

    void add(const std::vector<RecordedEvent>& evs) {
        for (const RecordedEvent& e : evs) {
            if (e.kind == EventKind::kRejected) ++rejects[std::to_underlying(e.reject_reason)];
            if (e.kind == EventKind::kCanceled) ++cancels[std::to_underlying(e.cancel_reason)];
            if (e.kind == EventKind::kTrade) ++trades;
            if (e.kind == EventKind::kReplaced) ++replaces;
        }
    }

    void expect_exercised(bool expect_capacity) const {
        EXPECT_GT(trades, 0);
        EXPECT_GT(replaces, 0);
        if (expect_capacity) {
            EXPECT_GT(rejects[std::to_underlying(RejectReason::kCapacityExceeded)], 0);
            return;
        }
        for (std::size_t r = 0; r < rejects.size(); ++r) {
            if (r == std::to_underlying(RejectReason::kCapacityExceeded)) continue;
            EXPECT_GT(rejects[r], 0) << "reject reason " << r << " never exercised";
        }
        for (std::size_t c = 0; c < cancels.size(); ++c) {
            EXPECT_GT(cancels[c], 0) << "cancel reason " << c << " never exercised";
        }
    }
};

} // namespace xmatch::test::diff
