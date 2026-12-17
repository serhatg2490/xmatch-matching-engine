#pragma once
// Reference model: a slow, obviously-correct book built from the API spec.
// gtest-free so the fuzzer can use it; a broken model invariant throws.

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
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

#include "recorded_event.hpp"
#include "xmatch/matching_engine_api.hpp"

namespace xmatch::test::diff {

// Tick ladder from the spec, written independently of detail::kTickSchedule.
inline Price ref_tick(Price p) {
    if (p < Px(20)) return 100;
    if (p < Px(50)) return 200;
    if (p < Px(100)) return 500;
    return 1000;
}

inline bool ref_aligned(Price p) { return p > 0 && p % ref_tick(p) == 0; }

struct Band {
    Price lo;
    Price hi;
};

// Brute-force inward rounding; both loops stop at the aligned reference at worst.
inline Band ref_band(Price reference, std::uint32_t bps) {
    const Price delta = reference * static_cast<Price>(bps) / 10000;
    Price lo = std::max<Price>(reference - delta, 1);
    Price hi = reference + delta;
    while (!ref_aligned(lo)) ++lo;
    while (!ref_aligned(hi)) --hi;
    return {lo, hi};
}

constexpr std::size_t side_index(Side s) { return std::to_underlying(s); }
constexpr Side opposite(Side s) { return s == Side::kBuy ? Side::kSell : Side::kBuy; }

inline bool crosses(Side aggressor, Price limit, Price resting) {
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

inline std::string describe(const Op& op) {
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

// Same op on engine and model; returns the engine's call status.
inline ApiCallStatus apply(IMatchingEngine& engine, RefModel& model, const Op& op) {
    if (const auto* o = std::get_if<NewOrder>(&op)) {
        model.submit(*o);
        return engine.submit(*o);
    }
    if (const auto* c = std::get_if<CancelOrder>(&op)) {
        model.cancel(*c);
        return engine.cancel(*c);
    }
    model.replace(std::get<ReplaceOrder>(op));
    return engine.replace(std::get<ReplaceOrder>(op));
}

} // namespace xmatch::test::diff
