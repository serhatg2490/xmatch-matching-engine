#pragma once

#include <cstdint>
#include <vector>

#include "xmatch/matching_engine_api.hpp"
#include "engine/level_bitset.hpp"
#include "engine/order_pool.hpp"
#include "engine/price_ladder.hpp"

namespace xmatch::detail {

// One price level: intrusive FIFO over the pool plus its total open quantity.
// Empty iff head == kInvalidSlot (no order count, to stay 16 B).
struct Level {
    std::uint32_t head = kInvalidSlot; // oldest (highest priority)
    std::uint32_t tail = kInvalidSlot; // newest
    AggregateQuantity total_qty = 0;   // sum of open_qty; 64-bit, cannot wrap
};

// Allocated per price level, per side, per instrument.
static_assert(sizeof(Level) == 16, "Level must stay 16 bytes: it is allocated per price level, per side");

// Per-instrument book: flat level arrays indexed by PriceLadder, a
// LevelBitset per side for best-price relocation. See DESIGN.md.
class OrderBook {
public:
    void configure(InstrumentId instrument_id, Price reference_price, std::uint32_t band_bps);

    InstrumentId instrument_id() const noexcept { return instrument_id_; }
    Price band_lo() const noexcept { return ladder_.band_lo(); }
    Price band_hi() const noexcept { return ladder_.band_hi(); }

    // -1 if out of band or off-tick.
    std::int64_t price_to_index(Price price) const noexcept { return ladder_.price_to_index(price); }
    Price index_to_price(std::uint32_t index) const noexcept { return ladder_.index_to_price(index); }

    TopOfBook top_of_book() const noexcept;

    bool has_best(Side side) const noexcept {
        return (side == Side::kBuy) ? best_bid_idx_ >= 0 : best_ask_idx_ >= 0;
    }
    std::int64_t best_index(Side side) const noexcept {
        return (side == Side::kBuy) ? best_bid_idx_ : best_ask_idx_;
    }
    Price best_price(Side side) const noexcept {
        return ladder_.index_to_price(static_cast<std::uint32_t>(best_index(side)));
    }

    // Next occupied level after `after` in priority order, or -1 (FOK pre-check).
    std::int64_t next_index(Side side, std::int64_t after) const noexcept {
        return (side == Side::kBuy) ? bid_bitmap_.find_highest_le(after - 1)
                                     : ask_bitmap_.find_lowest_ge(after + 1);
    }

    Level& level_at(Side side, std::uint32_t idx) noexcept {
        return (side == Side::kBuy) ? bid_levels_[idx] : ask_levels_[idx];
    }
    const Level& level_at(Side side, std::uint32_t idx) const noexcept {
        return (side == Side::kBuy) ? bid_levels_[idx] : ask_levels_[idx];
    }

    // Read-only state for the internal invariant checker.
    std::uint32_t level_count() const noexcept { return ladder_.size(); }
    bool level_marked(Side side, std::uint32_t idx) const noexcept {
        return (side == Side::kBuy) ? bid_bitmap_.test(idx) : ask_bitmap_.test(idx);
    }

    // Appends to the level's tail. open_qty must already be set.
    void add_resting(OrderPool& pool, std::uint32_t slot, Side side, Price price) noexcept;

    // Unlinks a resting order (open_qty may already be 0) and closes the
    // record: open_qty 0, level_index/links kInvalidSlot. Read open_qty first.
    void remove_resting(OrderPool& pool, std::uint32_t slot) noexcept;

    // Puts resting `old_slot`'s FIFO position on `new_slot` (which carries its
    // open_qty) and closes `old_slot`. Keeps priority on a same-price reduction.
    void replace_in_place(OrderPool& pool, std::uint32_t old_slot, std::uint32_t new_slot) noexcept;

private:
    InstrumentId instrument_id_ = 0;
    Price reference_price_ = 0;
    PriceLadder ladder_;

    std::vector<Level> bid_levels_;
    std::vector<Level> ask_levels_;
    LevelBitset bid_bitmap_;
    LevelBitset ask_bitmap_;
    std::int64_t best_bid_idx_ = -1; // highest occupied index, -1 = empty
    std::int64_t best_ask_idx_ = -1; // lowest occupied index, -1 = empty
};

} // namespace xmatch::detail
