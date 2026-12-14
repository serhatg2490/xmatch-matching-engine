// Unit tests for the detail:: building blocks.
#include <gtest/gtest.h>

#include <stdexcept>

#include "engine/engine.hpp"
#include "engine/flat_hash_map.hpp"
#include "engine/level_bitset.hpp"
#include "engine/order_book.hpp"
#include "engine/order_pool.hpp"
#include "engine/price_ladder.hpp"
#include "engine/tick_table.hpp"

using namespace xmatch;
using namespace xmatch::detail;

// --------------------------------------------------------------------- //
// tick_table
// --------------------------------------------------------------------- //

TEST(TickTable, BracketBoundaries) {
    EXPECT_EQ(tick_size(1), 100);
    EXPECT_EQ(tick_size(199900), 100);
    EXPECT_EQ(tick_size(200000), 200);
    EXPECT_EQ(tick_size(499800), 200);
    EXPECT_EQ(tick_size(500000), 500);
    EXPECT_EQ(tick_size(999500), 500);
    EXPECT_EQ(tick_size(1000000), 1000);
    EXPECT_EQ(tick_size(5000000), 1000);
}

TEST(TickTable, AlignmentChecks) {
    EXPECT_TRUE(is_tick_aligned(251000));  // 25.10, tick 0.02
    EXPECT_FALSE(is_tick_aligned(251100)); // 25.11, not a multiple of 0.02
    EXPECT_TRUE(is_tick_aligned(100));     // 0.01, smallest bracket
    EXPECT_FALSE(is_tick_aligned(0));
    EXPECT_FALSE(is_tick_aligned(-100));
    EXPECT_TRUE(is_tick_aligned(1000000)); // exactly at the 100 TRY boundary, tick 0.10
    EXPECT_FALSE(is_tick_aligned(1000050));
}

TEST(TickTable, CeilAndFloorToTick) {
    EXPECT_EQ(ceil_to_tick(251001), 251200);  // next 0.02 step up
    EXPECT_EQ(ceil_to_tick(251000), 251000);  // already aligned
    EXPECT_EQ(floor_to_tick(251199), 251000);
    EXPECT_EQ(floor_to_tick(251000), 251000);
}

// --------------------------------------------------------------------- //
// PriceLadder
// --------------------------------------------------------------------- //

TEST(PriceLadderTest, RoundTripWithinSingleRegime) {
    PriceLadder ladder;
    ladder.build(225000, 275000); // 25.00 reference, +/-10% band
    ASSERT_GT(ladder.size(), 0u);
    for (Price p = 225000; p <= 275000; p += 200) {
        auto idx = ladder.price_to_index(p);
        ASSERT_GE(idx, 0) << p;
        EXPECT_EQ(ladder.index_to_price(static_cast<std::uint32_t>(idx)), p);
    }
}

TEST(PriceLadderTest, OutOfBandAndMisalignedReturnNegativeOne) {
    PriceLadder ladder;
    ladder.build(225000, 275000);
    EXPECT_EQ(ladder.price_to_index(224800), -1); // just below band
    EXPECT_EQ(ladder.price_to_index(275200), -1); // just above band
    EXPECT_EQ(ladder.price_to_index(225100), -1); // inside band, wrong tick
}

TEST(PriceLadderTest, BandSpanningTwoTickRegimes) {
    // Band straddles the 20.00 breakpoint (0.01 / 0.02).
    PriceLadder ladder;
    Price lo = ceil_to_tick(180000);  // 18.00
    Price hi = floor_to_tick(220000); // 22.00
    ladder.build(lo, hi);

    // Just below the breakpoint: tick 0.01.
    auto below = ladder.price_to_index(199900);
    ASSERT_GE(below, 0);
    EXPECT_EQ(ladder.index_to_price(static_cast<std::uint32_t>(below)), 199900);

    // At/after the breakpoint: tick 0.02.
    auto at = ladder.price_to_index(200000);
    ASSERT_GE(at, 0);
    EXPECT_EQ(ladder.index_to_price(static_cast<std::uint32_t>(at)), 200000);
    EXPECT_EQ(ladder.price_to_index(200100), -1) << "200100 is not a 0.02 multiple past the breakpoint";

    auto above = ladder.price_to_index(200200);
    ASSERT_GE(above, 0);
    EXPECT_EQ(static_cast<std::uint32_t>(above), static_cast<std::uint32_t>(at) + 1)
        << "indices must stay contiguous across the regime boundary";
}

TEST(PriceLadderTest, SizeMatchesLadderLevelCount) {
    // price_level_count() must equal PriceLadder::size(), near every bracket edge.
    const Price refs[] = {50000, 199000, 200000, 498000, 999500, 1000000, 4500000};
    const std::uint32_t bands[] = {0, 1, 500, 1000, 5000, kMaxBandBps};
    for (Price ref : refs) {
        for (std::uint32_t bps : bands) {
            const BandLimits band = band_limits(ref, bps);
            PriceLadder ladder;
            ladder.build(band.lo, band.hi);
            EXPECT_EQ(ladder.size(), price_level_count(band.lo, band.hi)) << ref << " " << bps;
            // Last index maps to band top.
            ASSERT_GT(ladder.size(), 0u);
            EXPECT_EQ(ladder.index_to_price(ladder.size() - 1), band.hi) << ref << " " << bps;
        }
    }
}

TEST(PriceLadderTest, BuildAcceptsBandJustBelowLevelCap) {
    // Tick 0.10: kMaxPriceLevels - 1 levels; ladder stores only segments.
    const BandLimits band = band_limits(16777214000, 5000);
    ASSERT_EQ(price_level_count(band.lo, band.hi), kMaxPriceLevels - 1u);
    PriceLadder ladder;
    ladder.build(band.lo, band.hi);
    EXPECT_EQ(ladder.size(), kMaxPriceLevels - 1u);
    EXPECT_EQ(ladder.price_to_index(band.hi), static_cast<std::int64_t>(kMaxPriceLevels) - 2);
    EXPECT_EQ(ladder.index_to_price(kMaxPriceLevels - 2u), band.hi);
}

TEST(PriceLadderTest, BuildRejectsBandOverLevelCap) {
    const BandLimits over = band_limits(16777216000, 5000);
    ASSERT_EQ(price_level_count(over.lo, over.hi), kMaxPriceLevels + 1u);
    PriceLadder ladder;
    EXPECT_THROW(ladder.build(over.lo, over.hi), std::length_error);

    // Count once wrapped uint32.
    const BandLimits wrapping = band_limits(2147484148000, 10000);
    EXPECT_THROW(ladder.build(wrapping.lo, wrapping.hi), std::length_error);

    // Strong guarantee.
    ladder.build(225000, 275000);
    EXPECT_THROW(ladder.build(over.lo, over.hi), std::length_error);
    EXPECT_EQ(ladder.size(), 251u);
    EXPECT_EQ(ladder.band_lo(), 225000);
}

// --------------------------------------------------------------------- //
// LevelBitset
// --------------------------------------------------------------------- //

TEST(LevelBitsetTest, FindHighestAndLowestAcrossWordBoundaries) {
    LevelBitset bs;
    bs.resize(200);
    bs.set(5);
    bs.set(63);
    bs.set(64);
    bs.set(150);

    EXPECT_EQ(bs.find_highest_le(199), 150);
    EXPECT_EQ(bs.find_highest_le(149), 64);
    EXPECT_EQ(bs.find_highest_le(64), 64);
    EXPECT_EQ(bs.find_highest_le(63), 63);
    EXPECT_EQ(bs.find_highest_le(5), 5);
    EXPECT_EQ(bs.find_highest_le(4), -1);

    EXPECT_EQ(bs.find_lowest_ge(0), 5);
    EXPECT_EQ(bs.find_lowest_ge(6), 63);
    EXPECT_EQ(bs.find_lowest_ge(64), 64);
    EXPECT_EQ(bs.find_lowest_ge(65), 150);
    EXPECT_EQ(bs.find_lowest_ge(151), -1);

    bs.clear(63);
    EXPECT_EQ(bs.find_lowest_ge(6), 64);
}

// --------------------------------------------------------------------- //
// FlatHashMap
// --------------------------------------------------------------------- //

TEST(FlatHashMapTest, InsertFindContains) {
    FlatHashMap map;
    map.insert(42, 7);
    map.insert(1000, 8);
    EXPECT_TRUE(map.contains(42));
    EXPECT_TRUE(map.contains(1000));
    EXPECT_FALSE(map.contains(43));
    ASSERT_NE(map.find(42), nullptr);
    EXPECT_EQ(*map.find(42), 7u);
}

TEST(FlatHashMapTest, AssignExistingUpdatesValueOnly) {
    FlatHashMap map;
    map.insert(5, 1);
    map.assign_existing(5, 2);
    ASSERT_NE(map.find(5), nullptr);
    EXPECT_EQ(*map.find(5), 2u);
}

TEST(FlatHashMapTest, GrowsCorrectlyUnderManyInsertsWithSequentialKeys) {
    FlatHashMap map;
    constexpr std::uint64_t kN = 200000; // forces several rehashes from the default capacity
    for (std::uint64_t i = 0; i < kN; ++i) {
        map.insert(i, static_cast<std::uint32_t>(i));
    }
    EXPECT_EQ(map.size(), kN);
    for (std::uint64_t i = 0; i < kN; i += 997) { // sparse spot-check, full scan would be slow
        ASSERT_NE(map.find(i), nullptr) << i;
        EXPECT_EQ(*map.find(i), i);
    }
    EXPECT_EQ(map.find(kN + 1), nullptr);
}

TEST(FlatHashMapTest, ReserveAvoidsNeedingLaterGrowthButStillWorks) {
    FlatHashMap map;
    map.reserve(10000);
    for (std::uint64_t i = 0; i < 5000; ++i) map.insert(i * 3 + 1, static_cast<std::uint32_t>(i));
    for (std::uint64_t i = 0; i < 5000; ++i) {
        ASSERT_NE(map.find(i * 3 + 1), nullptr);
        EXPECT_EQ(*map.find(i * 3 + 1), i);
    }
}

TEST(FlatHashMapTest, ReserveSmallerThanCurrentIsNoOp) {
    FlatHashMap map;
    for (std::uint64_t i = 0; i < 1000; ++i) map.insert(i, static_cast<std::uint32_t>(i));
    std::uint32_t* v = map.find(500);

    map.reserve(0);
    map.reserve(1);
    map.reserve(10);

    EXPECT_EQ(map.find(500), v) << "a smaller reserve must not rehash";
    EXPECT_EQ(map.size(), 1000u);
    for (std::uint64_t i = 0; i < 1000; ++i) {
        ASSERT_NE(map.find(i), nullptr);
        EXPECT_EQ(*map.find(i), i);
    }
}

TEST(FlatHashMapTest, FailedReserveLeavesMapUnchanged) {
    FlatHashMap map;
    for (std::uint64_t i = 0; i < 1000; ++i) map.insert(i, static_cast<std::uint32_t>(i));
    std::uint32_t* v = map.find(500);

    // 2^61 > vector::max_size(): throws.
    EXPECT_THROW(map.reserve(std::size_t{1} << 60), std::exception);

    EXPECT_EQ(map.find(500), v) << "a failed reserve must leave the slot array in place";
    EXPECT_EQ(map.size(), 1000u);
    for (std::uint64_t i = 0; i < 1000; ++i) {
        ASSERT_NE(map.find(i), nullptr);
        EXPECT_EQ(*map.find(i), i);
    }
    map.insert(5000, 5000);
    ASSERT_NE(map.find(5000), nullptr);
    EXPECT_EQ(*map.find(5000), 5000u);
}

TEST(FlatHashMapTest, HasRoomForTracksLoadLimit) {
    FlatHashMap map;
    map.reserve(100);
    EXPECT_TRUE(map.has_room_for(100)) << "reserve(n) must leave room for n entries";
    for (std::uint64_t i = 0; i < 100; ++i) map.insert_no_grow(i, static_cast<std::uint32_t>(i));
    EXPECT_TRUE(map.has_room_for(0));
    EXPECT_FALSE(map.has_room_for(std::size_t{1} << 20));
}

TEST(FlatHashMapTest, InsertNoGrowNeverRehashes) {
    FlatHashMap map;
    map.reserve(1000);
    map.insert_no_grow(0, 0);
    std::uint32_t* v = map.find(0);
    for (std::uint64_t i = 1; i < 1000; ++i) map.insert_no_grow(i * 7, static_cast<std::uint32_t>(i));
    EXPECT_EQ(map.find(0), v) << "insert_no_grow must not move the slot array";
    EXPECT_EQ(map.size(), 1000u);
    for (std::uint64_t i = 1; i < 1000; ++i) {
        ASSERT_NE(map.find(i * 7), nullptr);
        EXPECT_EQ(*map.find(i * 7), i);
    }
}

// --------------------------------------------------------------------- //
// OrderPool
// --------------------------------------------------------------------- //

static_assert(kMaxOrderCapacity < kInvalidSlot);

TEST(OrderPoolTest, DefaultPoolHasNoCapacity) {
    OrderPool pool;
    EXPECT_EQ(pool.capacity(), 0u);
    EXPECT_TRUE(pool.full());
    EXPECT_EQ(pool.try_allocate(), kInvalidSlot);
    EXPECT_EQ(pool.size(), 0u);
}

TEST(OrderPoolTest, AllocateReturnsStableIndicesAndData) {
    OrderPool pool(4);
    std::uint32_t a = pool.try_allocate();
    std::uint32_t b = pool.try_allocate();
    EXPECT_NE(a, b);
    pool[a].id = 111;
    pool[b].id = 222;
    EXPECT_EQ(pool[a].id, 111u);
    EXPECT_EQ(pool[b].id, 222u);
    EXPECT_EQ(pool.size(), 2u);
    EXPECT_EQ(pool.capacity(), 4u);
}

TEST(OrderPoolTest, TryAllocateReturnsInvalidSlotWhenFull) {
    OrderPool pool(2);
    std::uint32_t a = pool.try_allocate();
    std::uint32_t b = pool.try_allocate();
    pool[a].id = 123;
    pool[b].id = 456;
    EXPECT_TRUE(pool.full());

    EXPECT_EQ(pool.try_allocate(), kInvalidSlot);
    EXPECT_EQ(pool.try_allocate(), kInvalidSlot) << "a full pool stays full";

    EXPECT_EQ(pool.size(), 2u);
    EXPECT_EQ(pool[a].id, 123u) << "a failed allocation must not touch existing slots";
    EXPECT_EQ(pool[b].id, 456u);
}

TEST(OrderPoolTest, SpansSeveralChunksWithAPartialLastChunk) {
    // One full chunk + 10-slot remainder.
    constexpr std::uint32_t kCapacity = static_cast<std::uint32_t>(OrderPool::kChunkSize) + 10;
    OrderPool pool(kCapacity);
    std::uint32_t first = pool.try_allocate();
    pool[first].id = 999;
    OrderRecord* first_rec = &pool[first];
    for (std::uint32_t i = 1; i < kCapacity; ++i) {
        std::uint32_t idx = pool.try_allocate();
        ASSERT_EQ(idx, i);
        pool[idx].id = idx;
    }
    EXPECT_EQ(&pool[first], first_rec) << "slots never move";
    EXPECT_EQ(pool[first].id, 999u);
    EXPECT_EQ(pool.size(), kCapacity);
    EXPECT_EQ(pool[kCapacity - 1].id, kCapacity - 1);
    EXPECT_EQ(pool.try_allocate(), kInvalidSlot);
}

// --------------------------------------------------------------------- //
// OrderBook: closed-record state
// --------------------------------------------------------------------- //

namespace {

constexpr Price kRef = 250000; // 25.00, +/-10% band, 0.02 tick

std::uint32_t rest(OrderBook& book, OrderPool& pool, Price price, Quantity qty) {
    std::uint32_t slot = pool.try_allocate();
    pool[slot].open_qty = qty;
    book.add_resting(pool, slot, Side::kBuy, price);
    return slot;
}

const Level& level(const OrderBook& book, Price price) {
    return book.level_at(Side::kBuy, static_cast<std::uint32_t>(book.price_to_index(price)));
}

// Full fill as the matching loop does it, before remove_resting().
void fill_fully(OrderBook& book, OrderPool& pool, std::uint32_t slot) {
    OrderRecord& rec = pool[slot];
    book.level_at(rec.side, rec.level_index).total_qty -= rec.open_qty;
    rec.filled_qty += rec.open_qty;
    rec.open_qty = 0;
}

void expect_closed(const OrderRecord& rec, Price price) {
    EXPECT_FALSE(rec.is_open);
    EXPECT_EQ(rec.open_qty, 0u);
    EXPECT_EQ(rec.level_index, kInvalidSlot);
    EXPECT_EQ(rec.prev, kInvalidSlot);
    EXPECT_EQ(rec.next, kInvalidSlot);
    EXPECT_EQ(rec.price, price) << "price is kept as history";
}

} // namespace

TEST(OrderBookTest, RemoveRestingLeavesRecordClosed) {
    OrderBook book;
    book.configure(1, kRef, 1000);
    OrderPool pool(4);
    std::uint32_t a = rest(book, pool, kRef, 100);
    std::uint32_t b = rest(book, pool, kRef, 50);

    // Cancel: removed with open quantity.
    book.remove_resting(pool, a);
    expect_closed(pool[a], kRef);
    EXPECT_EQ(level(book, kRef).total_qty, 50u);

    // Full fill: removed with open_qty 0.
    fill_fully(book, pool, b);
    book.remove_resting(pool, b);
    expect_closed(pool[b], kRef);
    EXPECT_EQ(pool[b].filled_qty, 50u) << "fill history is kept";
    EXPECT_EQ(level(book, kRef).total_qty, 0u);
    EXPECT_EQ(level(book, kRef).head, kInvalidSlot);
    EXPECT_FALSE(book.has_best(Side::kBuy));
}

TEST(OrderBookTest, ReplaceInPlaceLeavesOldRecordClosed) {
    OrderBook book;
    book.configure(1, kRef, 1000);
    OrderPool pool(4);
    std::uint32_t old_slot = rest(book, pool, kRef, 100);

    // Same-price reduction 100 -> 60; new slot carries its qty (as do_replace sets).
    std::uint32_t new_slot = pool.try_allocate();
    pool[new_slot].open_qty = 60;
    book.replace_in_place(pool, old_slot, new_slot);

    expect_closed(pool[old_slot], kRef);
    EXPECT_TRUE(pool[new_slot].is_open);
    EXPECT_EQ(pool[new_slot].open_qty, 60u);
    EXPECT_EQ(pool[new_slot].level_index, static_cast<std::uint32_t>(book.price_to_index(kRef)));
    EXPECT_EQ(level(book, kRef).head, new_slot);
    EXPECT_EQ(level(book, kRef).total_qty, 60u);
}

// --------------------------------------------------------------------- //
// Engine: closed records keep price and side
// --------------------------------------------------------------------- //

namespace {

class NullListener final : public IEventListener {
public:
    void on_accepted(OrderId) noexcept override {}
    void on_rejected(OrderId, RejectReason) noexcept override {}
    void on_trade(TradeId, InstrumentId, Price, Quantity, OrderId, OrderId, Side) noexcept override {}
    void on_canceled(OrderId, Quantity, CancelReason) noexcept override {}
    void on_replaced(OrderId, OrderId, Price, Quantity) noexcept override {}
};

constexpr InstrumentId kInst = 1;
constexpr Price kTick = 200; // 0.02 at 25.00

struct EngineFixture : ::testing::Test {
    NullListener listener;
    Engine engine{&listener};

    void SetUp() override {
        InstrumentConfig cfg{kInst, kRef, 1000};
        ASSERT_EQ(engine.configure(&cfg, 1, 64), ConfigureResult::kOk);
    }
    void submit(OrderId id, Side side, OrderType type, TimeInForce tif, Price px, Quantity qty) {
        ASSERT_EQ(engine.submit(NewOrder{id, kInst, side, type, tif, px, qty}), ApiCallStatus::kOk);
    }
    const OrderRecord& record(OrderId id) {
        const OrderRecord* rec = engine.find_record(id);
        EXPECT_NE(rec, nullptr);
        return *rec;
    }
    void expect_closed_with(OrderId id, Side side, Price price) {
        const OrderRecord& rec = record(id);
        expect_closed(rec, price);
        EXPECT_EQ(rec.side, side);
        EXPECT_EQ(rec.instrument_id, kInst);
    }
};

} // namespace

TEST_F(EngineFixture, FullyFilledAggressorKeepsPriceAndSide) {
    submit(1, Side::kBuy, OrderType::kLimit, TimeInForce::kDay, kRef, 100);
    submit(2, Side::kSell, OrderType::kLimit, TimeInForce::kDay, kRef - kTick, 100);
    expect_closed_with(2, Side::kSell, kRef - kTick);
    expect_closed_with(1, Side::kBuy, kRef);
    EXPECT_EQ(record(2).filled_qty, 100u);
}

TEST_F(EngineFixture, IocRemainderKeepsPriceAndSide) {
    submit(1, Side::kSell, OrderType::kLimit, TimeInForce::kIoc, kRef + kTick, 100);
    expect_closed_with(1, Side::kSell, kRef + kTick);
}

TEST_F(EngineFixture, FokPrecheckCancelKeepsPriceAndSide) {
    submit(1, Side::kSell, OrderType::kLimit, TimeInForce::kDay, kRef, 50);
    submit(2, Side::kBuy, OrderType::kLimit, TimeInForce::kFok, kRef, 100);
    expect_closed_with(2, Side::kBuy, kRef);
    EXPECT_EQ(record(2).filled_qty, 0u);
}

TEST_F(EngineFixture, MarketOrderClosesWithPriceZero) {
    submit(1, Side::kSell, OrderType::kMarket, TimeInForce::kIoc, kRef, 100);
    expect_closed_with(1, Side::kSell, 0);
}

TEST_F(EngineFixture, RepricedReplaceThatFillsKeepsNewPrice) {
    submit(1, Side::kSell, OrderType::kLimit, TimeInForce::kDay, kRef, 100);
    submit(2, Side::kBuy, OrderType::kLimit, TimeInForce::kDay, kRef - kTick, 100);
    ASSERT_EQ(engine.replace(ReplaceOrder{2, 3, kRef, 100}), ApiCallStatus::kOk);
    expect_closed_with(2, Side::kBuy, kRef - kTick);
    expect_closed_with(3, Side::kBuy, kRef);
}

TEST_F(EngineFixture, RejectAfterCapacityCheckHoldsOnlyIds) {
    submit(1, Side::kSell, OrderType::kLimit, TimeInForce::kDay, kRef + 1, 100); // off-tick
    const OrderRecord& rec = record(1);
    expect_closed(rec, 0);
    EXPECT_EQ(rec.id, 1u);
    EXPECT_EQ(rec.instrument_id, kInst);
    EXPECT_EQ(rec.side, Side::kBuy) << "default, never written";
}
