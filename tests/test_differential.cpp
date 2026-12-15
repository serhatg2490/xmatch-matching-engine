// Randomized differential test: engine vs. a slow, obviously-correct model.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "test_helpers.hpp"
#include "xmatch/matching_engine_api.hpp"

using namespace xmatch;
using namespace xmatch::test;

namespace {

// Tick ladder from the spec, written independently of detail::kTickSchedule.
Price ref_tick(Price p) {
    if (p < Px(20)) return 100;
    if (p < Px(50)) return 200;
    if (p < Px(100)) return 500;
    return 1000;
}

bool ref_aligned(Price p) { return p > 0 && p % ref_tick(p) == 0; }

struct Band {
    Price lo;
    Price hi;
};

// Brute-force inward rounding; both loops stop at the aligned reference at worst.
Band ref_band(Price reference, std::uint32_t bps) {
    const Price delta = reference * static_cast<Price>(bps) / 10000;
    Price lo = std::max<Price>(reference - delta, 1);
    Price hi = reference + delta;
    while (!ref_aligned(lo)) ++lo;
    while (!ref_aligned(hi)) --hi;
    return {lo, hi};
}

constexpr std::size_t side_index(Side s) { return std::to_underlying(s); }
constexpr Side opposite(Side s) { return s == Side::kBuy ? Side::kSell : Side::kBuy; }

bool crosses(Side aggressor, Price limit, Price resting) {
    return aggressor == Side::kBuy ? limit >= resting : limit <= resting;
}

struct RefOrder {
    OrderId id;
    Side side;
    Price price;
    Quantity open;
    Quantity filled;
};

struct RefBook {
    Band band;
    std::array<std::map<Price, std::deque<RefOrder>>, 2> levels; // [Side]
};

struct OpenView {
    InstrumentId instrument_id;
    RefOrder order;
};

// Small, deterministic RNG helpers (no std distributions: their output is stdlib-specific).
class Rng {
public:
    explicit Rng(std::uint64_t seed) : engine_(seed) {}
    std::uint64_t below(std::uint64_t n) { return engine_() % n; }
    std::int64_t between(std::int64_t lo, std::int64_t hi) {
        return lo + static_cast<std::int64_t>(below(static_cast<std::uint64_t>(hi - lo) + 1));
    }
    bool chance(std::uint64_t percent) { return below(100) < percent; }
    bool per_mille(std::uint64_t n) { return below(1000) < n; }

private:
    std::mt19937_64 engine_;
};

class RefModel {
public:
    std::vector<RecordedEvent> events;

    RefModel(const std::vector<InstrumentConfig>& configs, std::uint32_t max_orders)
        : max_orders_(max_orders) {
        for (const InstrumentConfig& c : configs) {
            books_[c.instrument_id].band = ref_band(c.reference_price, c.band_bps);
        }
    }

    const Band& band(InstrumentId id) const { return books_.at(id).band; }

    void submit(const NewOrder& o) {
        auto book_it = books_.find(o.instrument_id);
        if (book_it == books_.end()) return reject(o.order_id, RejectReason::kUnknownInstrument);
        if (used_ids_.contains(o.order_id)) return reject(o.order_id, RejectReason::kDuplicateOrderId);
        if (used_slots_ >= max_orders_) return reject(o.order_id, RejectReason::kCapacityExceeded);
        used_ids_.insert(o.order_id);
        ++used_slots_;

        if (o.quantity == 0) return reject(o.order_id, RejectReason::kInvalidQuantity);
        if (std::to_underlying(o.side) > 1) return reject(o.order_id, RejectReason::kInvalidSide);
        if (std::to_underlying(o.type) > 1) return reject(o.order_id, RejectReason::kInvalidOrderType);
        const bool market = o.type == OrderType::kMarket;
        if (std::to_underlying(o.tif) > 2 || (market && o.tif == TimeInForce::kDay)) {
            return reject(o.order_id, RejectReason::kInvalidTimeInForce);
        }
        RefBook& book = book_it->second;
        if (!market) {
            if (!ref_aligned(o.price)) return reject(o.order_id, RejectReason::kInvalidPriceTick);
            if (o.price < book.band.lo || o.price > book.band.hi) {
                return reject(o.order_id, RejectReason::kPriceOutOfBand);
            }
        }

        events.push_back(Accepted(o.order_id));
        RefOrder agg{o.order_id, o.side, market ? 0 : o.price, o.quantity, 0};
        if (o.tif == TimeInForce::kFok && available(book, agg, market) < o.quantity) {
            events.push_back(Canceled(o.order_id, o.quantity, CancelReason::kFokUnfillable));
            return;
        }
        match(book, o.instrument_id, agg, market);
        if (agg.open == 0) return;
        if (o.tif == TimeInForce::kDay) return rest(o.instrument_id, book, agg);
        const CancelReason reason = market                        ? CancelReason::kNoLiquidity
                                    : o.tif == TimeInForce::kIoc ? CancelReason::kIocRemainder
                                                                 : CancelReason::kFokUnfillable;
        events.push_back(Canceled(o.order_id, agg.open, reason));
    }

    void cancel(const CancelOrder& c) {
        if (!open_.contains(c.order_id)) return reject(c.order_id, RejectReason::kUnknownOrder);
        const RefOrder o = take(c.order_id);
        events.push_back(Canceled(c.order_id, o.open, CancelReason::kUserRequested));
    }

    void replace(const ReplaceOrder& r) {
        auto open_it = open_.find(r.order_id);
        if (open_it == open_.end()) return reject(r.new_order_id, RejectReason::kUnknownOrder);
        const InstrumentId inst = open_it->second.instrument_id;
        RefBook& book = books_.at(inst);
        RefOrder& cur = locate(r.order_id);

        const Quantity new_open = r.new_quantity > cur.filled ? r.new_quantity - cur.filled : 0;
        if (new_open == 0) {
            const RefOrder o = take(r.order_id);
            events.push_back(Canceled(r.order_id, o.open, CancelReason::kUserRequested));
            return;
        }
        const bool same_id = r.new_order_id == r.order_id;
        if (!same_id && used_ids_.contains(r.new_order_id)) {
            return reject(r.new_order_id, RejectReason::kDuplicateOrderId);
        }
        if (!ref_aligned(r.new_price)) return reject(r.new_order_id, RejectReason::kInvalidPriceTick);
        if (r.new_price < book.band.lo || r.new_price > book.band.hi) {
            return reject(r.new_order_id, RejectReason::kPriceOutOfBand);
        }
        if (used_slots_ >= max_orders_) return reject(r.new_order_id, RejectReason::kCapacityExceeded);
        used_ids_.insert(r.new_order_id);
        ++used_slots_;

        if (r.new_price == cur.price && new_open <= cur.open) {
            // Keeps its queue position under the new id.
            const Location loc = open_it->second;
            remove_open(r.order_id);
            cur.id = r.new_order_id;
            cur.open = new_open;
            add_open(r.new_order_id, loc);
            events.push_back(Replaced(r.order_id, r.new_order_id, r.new_price, new_open));
            return;
        }
        const RefOrder old = take(r.order_id);
        RefOrder fresh{r.new_order_id, old.side, r.new_price, new_open, old.filled};
        events.push_back(Replaced(r.order_id, r.new_order_id, r.new_price, new_open));
        if (r.new_price != old.price) match(book, inst, fresh, /*market=*/false);
        if (fresh.open > 0) rest(inst, book, fresh);
    }

    TopOfBook top_of_book(InstrumentId id) const {
        TopOfBook t{};
        auto it = books_.find(id);
        if (it == books_.end()) return t;
        const auto& bids = it->second.levels[side_index(Side::kBuy)];
        const auto& asks = it->second.levels[side_index(Side::kSell)];
        if (!bids.empty()) {
            t.bid_price = bids.rbegin()->first;
            for (const RefOrder& o : bids.rbegin()->second) t.bid_quantity += o.open;
        }
        if (!asks.empty()) {
            t.ask_price = asks.begin()->first;
            for (const RefOrder& o : asks.begin()->second) t.ask_quantity += o.open;
        }
        return t;
    }

    std::optional<OrderId> random_open(Rng& rng) const {
        if (open_list_.empty()) return std::nullopt;
        return open_list_[rng.below(open_list_.size())];
    }

    std::optional<OpenView> find_open(OrderId id) const {
        auto it = open_.find(id);
        if (it == open_.end()) return std::nullopt;
        return OpenView{it->second.instrument_id, const_cast<RefModel*>(this)->locate(id)};
    }

private:
    struct Location {
        InstrumentId instrument_id;
        Side side;
        Price price;
        std::size_t list_pos = 0;
    };

    void reject(OrderId id, RejectReason reason) { events.push_back(Rejected(id, reason)); }

    // Sums live orders, not a cached level total.
    static AggregateQuantity available(const RefBook& book, const RefOrder& agg, bool market) {
        AggregateQuantity sum = 0;
        auto add = [&](Price px, const std::deque<RefOrder>& q) {
            if (!market && !crosses(agg.side, agg.price, px)) return false;
            for (const RefOrder& o : q) sum += o.open;
            return true;
        };
        const auto& opp = book.levels[side_index(opposite(agg.side))];
        if (agg.side == Side::kBuy) {
            for (const auto& [px, q] : opp) if (!add(px, q)) break;
        } else {
            for (auto it = opp.rbegin(); it != opp.rend(); ++it) if (!add(it->first, it->second)) break;
        }
        return sum;
    }

    void match(RefBook& book, InstrumentId inst, RefOrder& agg, bool market) {
        auto& opp = book.levels[side_index(opposite(agg.side))];
        while (agg.open > 0 && !opp.empty()) {
            auto level = agg.side == Side::kBuy ? opp.begin() : std::prev(opp.end());
            if (!market && !crosses(agg.side, agg.price, level->first)) break;
            auto& queue = level->second;
            while (agg.open > 0 && !queue.empty()) {
                RefOrder& resting = queue.front();
                const Quantity fill = std::min(agg.open, resting.open);
                agg.open -= fill;
                agg.filled += fill;
                resting.open -= fill;
                resting.filled += fill;
                events.push_back(Trade(inst, level->first, fill, resting.id, agg.id, agg.side));
                if (resting.open == 0) {
                    remove_open(resting.id);
                    queue.pop_front();
                }
            }
            if (queue.empty()) opp.erase(level);
        }
    }

    void rest(InstrumentId inst, RefBook& book, const RefOrder& o) {
        book.levels[side_index(o.side)][o.price].push_back(o);
        add_open(o.id, Location{inst, o.side, o.price});
    }

    // Throws: a broken model invariant must fail the test, not hit UB.
    [[noreturn]] static void model_bug(const char* what, OrderId id) {
        throw std::logic_error(std::string("RefModel: ") + what + ", order " + std::to_string(id));
    }

    static std::deque<RefOrder>::iterator find_in(std::deque<RefOrder>& queue, OrderId id) {
        auto it = std::find_if(queue.begin(), queue.end(), [&](const RefOrder& o) { return o.id == id; });
        if (it == queue.end()) model_bug("open order missing from its level", id);
        return it;
    }

    RefOrder& locate(OrderId id) {
        const Location& loc = open_.at(id);
        auto& queue = books_.at(loc.instrument_id).levels[side_index(loc.side)].at(loc.price);
        return *find_in(queue, id);
    }

    // Removes an open order from its level and the open set.
    RefOrder take(OrderId id) {
        const Location loc = open_.at(id);
        auto& side_levels = books_.at(loc.instrument_id).levels[side_index(loc.side)];
        auto level = side_levels.find(loc.price);
        if (level == side_levels.end()) model_bug("open order's level missing", id);
        auto& queue = level->second;
        auto it = find_in(queue, id);
        const RefOrder copy = *it;
        queue.erase(it);
        if (queue.empty()) side_levels.erase(level);
        remove_open(id);
        return copy;
    }

    void add_open(OrderId id, Location loc) {
        loc.list_pos = open_list_.size();
        open_list_.push_back(id);
        open_.emplace(id, loc);
    }

    void remove_open(OrderId id) {
        auto it = open_.find(id);
        if (it == open_.end()) model_bug("removing an order that is not open", id);
        const std::size_t pos = it->second.list_pos;
        const OrderId moved = open_list_.back();
        open_list_[pos] = moved;
        open_.at(moved).list_pos = pos;
        open_list_.pop_back();
        open_.erase(it);
    }

    std::map<InstrumentId, RefBook> books_;
    std::unordered_set<OrderId> used_ids_;
    std::unordered_map<OrderId, Location> open_;
    std::vector<OrderId> open_list_; // for uniform random picks
    std::uint64_t used_slots_ = 0;
    std::uint32_t max_orders_;
};

using Op = std::variant<NewOrder, CancelOrder, ReplaceOrder>;

std::string describe(const Op& op) {
    std::ostringstream os;
    auto u = [](auto e) { return static_cast<int>(std::to_underlying(e)); };
    if (const auto* o = std::get_if<NewOrder>(&op)) {
        os << "submit(id=" << o->order_id << " inst=" << o->instrument_id << " side=" << u(o->side)
           << " type=" << u(o->type) << " tif=" << u(o->tif) << " px=" << o->price << " qty=" << o->quantity << ")";
    } else if (const auto* c = std::get_if<CancelOrder>(&op)) {
        os << "cancel(id=" << c->order_id << ")";
    } else {
        const auto& r = std::get<ReplaceOrder>(op);
        os << "replace(id=" << r.order_id << " new_id=" << r.new_order_id << " px=" << r.new_price
           << " qty=" << r.new_quantity << ")";
    }
    return os.str();
}

// Instruments straddle every tick-bracket boundary; id 3 has a 6-level ladder.
const std::vector<InstrumentConfig> kInstruments = {
    {.instrument_id = 7, .reference_price = Px(19, 5000), .band_bps = 1000},
    {.instrument_id = 1000, .reference_price = Px(48), .band_bps = 800},
    {.instrument_id = 42, .reference_price = Px(97), .band_bps = 500},
    {.instrument_id = 3, .reference_price = Px(0, 300), .band_bps = 10000},
};
constexpr InstrumentId kUnknownInstrument = 999'999;
constexpr OrderId kNeverUsedBase = OrderId{1} << 40; // above any generated fresh id

struct Profile {
    const char* name;
    std::uint64_t seed;
    int ops;
    std::uint32_t max_orders;
    int spread_pct; // price spread around reference, % of the band half-width
    bool expect_capacity;
};

void PrintTo(const Profile& p, std::ostream* os) { *os << p.name << "/seed" << p.seed; }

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

std::string tob_str(const TopOfBook& t) {
    std::ostringstream os;
    os << "bid " << t.bid_quantity << "@" << t.bid_price << " ask " << t.ask_quantity << "@" << t.ask_price;
    return os.str();
}

// Prices are only meaningful when the side has quantity.
bool tob_equal(const TopOfBook& a, const TopOfBook& b) {
    return a.bid_quantity == b.bid_quantity && a.ask_quantity == b.ask_quantity &&
           (a.bid_quantity == 0 || a.bid_price == b.bid_price) &&
           (a.ask_quantity == 0 || a.ask_price == b.ask_price);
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
};

class DifferentialTest : public ::testing::TestWithParam<Profile> {};

TEST_P(DifferentialTest, MatchesReferenceModel) {
    const Profile& p = GetParam();
    RecordingListener listener;
    EngineHandle engine(&listener);
    ASSERT_EQ(engine->configure(kInstruments.data(), kInstruments.size(), p.max_orders), ConfigureResult::kOk);
    RefModel model(kInstruments, p.max_orders);
    OpGenerator gen(p, model);
    Coverage coverage;

    for (int i = 0; i < p.ops; ++i) {
        const Op op = gen.next();
        ApiCallStatus status{};
        if (const auto* o = std::get_if<NewOrder>(&op)) {
            status = engine.raw().submit(*o);
            model.submit(*o);
        } else if (const auto* c = std::get_if<CancelOrder>(&op)) {
            status = engine.raw().cancel(*c);
            model.cancel(*c);
        } else {
            status = engine.raw().replace(std::get<ReplaceOrder>(op));
            model.replace(std::get<ReplaceOrder>(op));
        }
        const std::string where = "seed " + std::to_string(p.seed) + ", op #" + std::to_string(i) + ": " + describe(op);
        ASSERT_EQ(status, ApiCallStatus::kOk) << where;
        ASSERT_EQ(listener.events, model.events) << where;

        for (const InstrumentConfig& c : kInstruments) {
            const TopOfBook got = engine->top_of_book(c.instrument_id);
            const TopOfBook want = model.top_of_book(c.instrument_id);
            ASSERT_TRUE(tob_equal(got, want)) << where << "\n  instrument " << c.instrument_id
                                              << "\n  engine: " << tob_str(got) << "\n  model:  " << tob_str(want);
        }
        ASSERT_TRUE(tob_equal(engine->top_of_book(kUnknownInstrument), TopOfBook{})) << where;

        coverage.add(model.events);
        listener.events.clear();
        model.events.clear();
    }

    EXPECT_GT(coverage.trades, 0);
    EXPECT_GT(coverage.replaces, 0);
    if (p.expect_capacity) {
        EXPECT_GT(coverage.rejects[std::to_underlying(RejectReason::kCapacityExceeded)], 0);
        return;
    }
    for (std::size_t r = 0; r < coverage.rejects.size(); ++r) {
        if (r == std::to_underlying(RejectReason::kCapacityExceeded)) continue;
        EXPECT_GT(coverage.rejects[r], 0) << "reject reason " << r << " never exercised";
    }
    for (std::size_t c = 0; c < coverage.cancels.size(); ++c) {
        EXPECT_GT(coverage.cancels[c], 0) << "cancel reason " << c << " never exercised";
    }
}

INSTANTIATE_TEST_SUITE_P(
    Profiles, DifferentialTest,
    ::testing::Values(Profile{"wide", 1, 100'000, 1u << 18, 120, false},
                      Profile{"wide", 2, 100'000, 1u << 18, 120, false},
                      Profile{"tight", 3, 100'000, 1u << 18, 3, false},
                      Profile{"tight", 4, 100'000, 1u << 18, 3, false},
                      Profile{"capacity", 5, 4'000, 400, 10, true},
                      Profile{"capacity", 6, 4'000, 400, 10, true}),
    [](const ::testing::TestParamInfo<Profile>& info) {
        return std::string(info.param.name) + "_seed" + std::to_string(info.param.seed);
    });

} // namespace
