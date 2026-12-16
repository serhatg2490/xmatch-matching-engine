#pragma once
// Structural invariants of detail::Engine (test-only).

#include <gtest/gtest.h>

#include <cstdint>

#include "engine/engine.hpp"

namespace xmatch::test {

// Levels, bitsets, best indices, FIFO links and id index of every book.
// Adds the number of resting orders to *resting.
inline ::testing::AssertionResult check_books(const detail::Engine& engine, std::uint64_t* resting) {
    using namespace detail;
    const OrderPool& pool = engine.pool();
    for (const OrderBook& book : engine.books()) {
        const std::uint32_t n = book.level_count();
        for (const Side side : {Side::kBuy, Side::kSell}) {
            std::int64_t best = -1;
            for (std::uint32_t idx = 0; idx < n; ++idx) {
                const Level& lvl = book.level_at(side, idx);
                const bool occupied = lvl.head != kInvalidSlot;
                auto fail = [&] {
                    return ::testing::AssertionFailure()
                           << "instrument " << book.instrument_id() << " side " << static_cast<int>(side)
                           << " level " << idx << " (px " << book.index_to_price(idx) << "): ";
                };
                if (book.level_marked(side, idx) != occupied) return fail() << "bitset disagrees with occupancy";
                if (!occupied) {
                    if (lvl.tail != kInvalidSlot || lvl.total_qty != 0) return fail() << "empty level has tail or qty";
                    continue;
                }
                if (side == Side::kBuy || best < 0) best = idx; // bid: highest, ask: lowest

                AggregateQuantity sum = 0;
                std::uint32_t prev = kInvalidSlot;
                std::uint64_t count = 0;
                for (std::uint32_t s = lvl.head; s != kInvalidSlot; s = pool[s].next) {
                    if (s >= pool.size()) return fail() << "slot " << s << " beyond pool size";
                    if (++count > pool.size()) return fail() << "FIFO cycle";
                    const OrderRecord& r = pool[s];
                    if (r.prev != prev) return fail() << "slot " << s << " prev " << r.prev << ", expected " << prev;
                    if (!r.is_open || r.side != side || r.level_index != idx || r.open_qty == 0 ||
                        r.price != book.index_to_price(idx) || r.instrument_id != book.instrument_id()) {
                        return fail() << "inconsistent resting record, id " << r.id;
                    }
                    if (engine.find_record(r.id) != &r) return fail() << "id " << r.id << " not indexed to its slot";
                    sum += r.open_qty;
                    prev = s;
                }
                if (lvl.tail != prev) return fail() << "tail " << lvl.tail << ", last linked " << prev;
                if (lvl.total_qty != sum) return fail() << "total_qty " << lvl.total_qty << ", sum " << sum;
                *resting += count;
            }
            if (book.best_index(side) != best) {
                return ::testing::AssertionFailure()
                       << "instrument " << book.instrument_id() << " side " << static_cast<int>(side)
                       << ": best index " << book.best_index(side) << ", expected " << best;
            }
        }
    }
    return ::testing::AssertionSuccess();
}

// Book checks, plus (if full) a pool scan: every open record is linked into a
// level, every closed one fully unlinked. The scan is O(pool size).
inline ::testing::AssertionResult check_invariants(const detail::Engine& engine, bool full) {
    using namespace detail;
    std::uint64_t resting = 0;
    if (auto r = check_books(engine, &resting); !r) return r;
    if (!full) return ::testing::AssertionSuccess();

    const OrderPool& pool = engine.pool();
    std::uint64_t open = 0;
    for (std::uint32_t s = 0; s < pool.size(); ++s) {
        const OrderRecord& r = pool[s];
        if (r.is_open) {
            ++open;
            continue;
        }
        if (r.open_qty != 0 || r.level_index != kInvalidSlot || r.prev != kInvalidSlot || r.next != kInvalidSlot) {
            return ::testing::AssertionFailure() << "closed record not unlinked: slot " << s << ", id " << r.id;
        }
    }
    if (open != resting) {
        return ::testing::AssertionFailure() << open << " open records, " << resting << " linked into levels";
    }
    return ::testing::AssertionSuccess();
}

} // namespace xmatch::test
