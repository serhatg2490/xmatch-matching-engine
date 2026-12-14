#include "engine/order_book.hpp"

#include "engine/tick_table.hpp"

#include <type_traits>
#include <utility>

namespace xmatch::detail {

static_assert(std::is_nothrow_swappable_v<PriceLadder>, "PriceLadder must be nothrow swappable");
static_assert(std::is_nothrow_swappable_v<LevelBitset>, "LevelBitset must be nothrow swappable");

void OrderBook::configure(InstrumentId instrument_id, Price reference_price, std::uint32_t band_bps) {
    PriceLadder ladder;
    std::vector<Level> bid_levels;
    std::vector<Level> ask_levels;
    LevelBitset bid_bitmap;
    LevelBitset ask_bitmap;

    // Same helper Engine::configure used to validate this band's level count.
    const BandLimits band = band_limits(reference_price, band_bps);
    ladder.build(band.lo, band.hi);

    std::uint32_t n = ladder.size();
    bid_levels.assign(n, Level{});
    ask_levels.assign(n, Level{});
    bid_bitmap.resize(n);
    ask_bitmap.resize(n);

    std::swap(ladder_, ladder);
    std::swap(bid_levels_, bid_levels);
    std::swap(ask_levels_, ask_levels);
    std::swap(bid_bitmap_, bid_bitmap);
    std::swap(ask_bitmap_, ask_bitmap);

    instrument_id_ = instrument_id;
    reference_price_ = reference_price;
    best_bid_idx_ = -1;
    best_ask_idx_ = -1;
}

TopOfBook OrderBook::top_of_book() const noexcept {
    TopOfBook tob{};
    if (best_bid_idx_ >= 0) {
        const Level& lvl = bid_levels_[static_cast<std::uint32_t>(best_bid_idx_)];
        tob.bid_price = ladder_.index_to_price(static_cast<std::uint32_t>(best_bid_idx_));
        tob.bid_quantity = lvl.total_qty;
    }
    if (best_ask_idx_ >= 0) {
        const Level& lvl = ask_levels_[static_cast<std::uint32_t>(best_ask_idx_)];
        tob.ask_price = ladder_.index_to_price(static_cast<std::uint32_t>(best_ask_idx_));
        tob.ask_quantity = lvl.total_qty;
    }
    return tob;
}

void OrderBook::add_resting(OrderPool& pool, std::uint32_t slot, Side side, Price price) noexcept {
    std::int64_t signed_idx = ladder_.price_to_index(price);
    std::uint32_t idx = static_cast<std::uint32_t>(signed_idx);

    OrderRecord& rec = pool[slot];
    rec.side = side;
    rec.price = price;
    rec.level_index = idx;
    rec.is_open = true;

    Level& lvl = level_at(side, idx);
    rec.prev = lvl.tail;
    rec.next = kInvalidSlot;
    if (lvl.tail != kInvalidSlot) {
        pool[lvl.tail].next = slot;
    } else {
        lvl.head = slot;
    }
    lvl.tail = slot;
    lvl.total_qty += rec.open_qty;

    // rec.prev is the old tail: invalid means the level was empty until now.
    LevelBitset& bitmap = (side == Side::kBuy) ? bid_bitmap_ : ask_bitmap_;
    if (rec.prev == kInvalidSlot) bitmap.set(idx);

    if (side == Side::kBuy) {
        if (best_bid_idx_ < 0 || static_cast<std::int64_t>(idx) > best_bid_idx_) best_bid_idx_ = idx;
    } else {
        if (best_ask_idx_ < 0 || static_cast<std::int64_t>(idx) < best_ask_idx_) best_ask_idx_ = idx;
    }
}

void OrderBook::remove_resting(OrderPool& pool, std::uint32_t slot) noexcept {
    OrderRecord& rec = pool[slot];
    Side side = rec.side;
    std::uint32_t idx = rec.level_index;

    Level& lvl = level_at(side, idx);
    if (rec.prev != kInvalidSlot) pool[rec.prev].next = rec.next; else lvl.head = rec.next;
    if (rec.next != kInvalidSlot) pool[rec.next].prev = rec.prev; else lvl.tail = rec.prev;
    lvl.total_qty -= rec.open_qty; // safe no-op if already fully filled (open_qty == 0)

    // Closed record: no open quantity, no level, no links. Callers that
    // report the canceled quantity must read open_qty before this call.
    rec.is_open = false;
    rec.open_qty = 0;
    rec.level_index = kInvalidSlot;
    rec.prev = kInvalidSlot;
    rec.next = kInvalidSlot;

    if (lvl.head == kInvalidSlot) { // that was the level's last order
        LevelBitset& bitmap = (side == Side::kBuy) ? bid_bitmap_ : ask_bitmap_;
        bitmap.clear(idx);
        if (side == Side::kBuy && best_bid_idx_ == static_cast<std::int64_t>(idx)) {
            best_bid_idx_ = bitmap.find_highest_le(static_cast<std::int64_t>(idx) - 1);
        } else if (side == Side::kSell && best_ask_idx_ == static_cast<std::int64_t>(idx)) {
            best_ask_idx_ = bitmap.find_lowest_ge(static_cast<std::int64_t>(idx) + 1);
        }
    }
}

void OrderBook::replace_in_place(OrderPool& pool, std::uint32_t old_slot, std::uint32_t new_slot) noexcept {
    OrderRecord& old_rec = pool[old_slot];
    OrderRecord& new_rec = pool[new_slot];
    Side side = old_rec.side;
    std::uint32_t idx = old_rec.level_index;
    Level& lvl = level_at(side, idx);

    new_rec.side = side;
    new_rec.price = old_rec.price;
    new_rec.level_index = idx;
    new_rec.is_open = true;
    new_rec.prev = old_rec.prev;
    new_rec.next = old_rec.next;

    if (old_rec.prev != kInvalidSlot) pool[old_rec.prev].next = new_slot; else lvl.head = new_slot;
    if (old_rec.next != kInvalidSlot) pool[old_rec.next].prev = new_slot; else lvl.tail = new_slot;

    lvl.total_qty = lvl.total_qty - old_rec.open_qty + new_rec.open_qty;
    // Bitmap and best index are unchanged: the level held
    // exactly one occupant before and holds exactly one (the new slot) now.

    old_rec.is_open = false;
    old_rec.open_qty = 0;
    old_rec.level_index = kInvalidSlot;
    old_rec.prev = kInvalidSlot;
    old_rec.next = kInvalidSlot;
}

} // namespace xmatch::detail
