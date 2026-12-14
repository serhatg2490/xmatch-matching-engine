#include <gtest/gtest.h>

#include "xmatch/matching_engine_api.hpp"
#include "test_helpers.hpp"

using namespace xmatch;
using namespace xmatch::test;

namespace {

class ValidationTest : public ::testing::Test {
protected:
    RecordingListener listener;
    EngineHandle engine{&listener};

    void SetUp() override {
        InstrumentConfig cfg{.instrument_id = 1, .reference_price = Px(25), .band_bps = 1000};
        ASSERT_EQ(engine->configure(&cfg, 1, kTestMaxOrders), ConfigureResult::kOk);
    }
};

TEST_F(ValidationTest, UnknownInstrumentRejected) {
    engine->submit(MakeLimit(1, /*inst=*/999, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kUnknownInstrument));
}

TEST_F(ValidationTest, DuplicateOrderIdRejected) {
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 20));
    ASSERT_EQ(listener.events.size(), 2u);
    EXPECT_EQ(listener.events[1], Rejected(1, RejectReason::kDuplicateOrderId));
}

TEST_F(ValidationTest, DuplicateIdStillRejectedAfterFirstAttemptWasItselfRejected) {
    // id 1 is consumed even though a later check (band) rejected it.
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(28), 10));
    ASSERT_EQ(listener.events.back(), Rejected(1, RejectReason::kPriceOutOfBand));
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    EXPECT_EQ(listener.events.back(), Rejected(1, RejectReason::kDuplicateOrderId));
}

TEST_F(ValidationTest, ZeroQuantityRejected) {
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 0));
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidQuantity));
}

TEST_F(ValidationTest, MarketDayRejected) {
    engine->submit(NewOrder{.order_id = 1, .instrument_id = 1, .side = Side::kBuy, .type = OrderType::kMarket,
                             .tif = TimeInForce::kDay, .price = 0, .quantity = 10});
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidTimeInForce));
}

TEST_F(ValidationTest, InvalidSideRejected) {
    engine->submit(MakeLimit(1, 1, static_cast<Side>(255), TimeInForce::kDay, Px(25), 10));
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidSide));
    EXPECT_EQ(engine->top_of_book(1).ask_quantity, 0u);
}

TEST_F(ValidationTest, InvalidOrderTypeRejected) {
    engine->submit(NewOrder{.order_id = 1, .instrument_id = 1, .side = Side::kBuy,
                            .type = static_cast<OrderType>(255), .tif = TimeInForce::kDay,
                            .price = Px(25), .quantity = 10});
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidOrderType));
    EXPECT_EQ(engine->top_of_book(1).bid_quantity, 0u);
}

TEST_F(ValidationTest, OutOfRangeTimeInForceRejected) {
    engine->submit(MakeLimit(1, 1, Side::kBuy, static_cast<TimeInForce>(255), Px(25), 10));
    engine->submit(MakeMarket(2, 1, Side::kBuy, static_cast<TimeInForce>(3), 10));
    ASSERT_EQ(listener.events.size(), 2u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidTimeInForce));
    EXPECT_EQ(listener.events[1], Rejected(2, RejectReason::kInvalidTimeInForce));
}

TEST_F(ValidationTest, EnumChecksFollowQuantityAndPrecedeTick) {
    const auto bad_side = static_cast<Side>(2);
    const auto bad_tif = static_cast<TimeInForce>(9);
    engine->submit(MakeLimit(1, 1, bad_side, TimeInForce::kDay, Px(25), 0));
    engine->submit(NewOrder{.order_id = 2, .instrument_id = 1, .side = bad_side,
                            .type = static_cast<OrderType>(7), .tif = bad_tif,
                            .price = Px(25), .quantity = 10});
    engine->submit(NewOrder{.order_id = 3, .instrument_id = 1, .side = Side::kBuy,
                            .type = static_cast<OrderType>(7), .tif = bad_tif,
                            .price = Px(25), .quantity = 10});
    engine->submit(MakeLimit(4, 1, Side::kBuy, bad_tif, Px(27, 5100), 10)); // off-tick, out of band
    ASSERT_EQ(listener.events.size(), 4u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidQuantity));
    EXPECT_EQ(listener.events[1], Rejected(2, RejectReason::kInvalidSide));
    EXPECT_EQ(listener.events[2], Rejected(3, RejectReason::kInvalidOrderType));
    EXPECT_EQ(listener.events[3], Rejected(4, RejectReason::kInvalidTimeInForce));
}

TEST_F(ValidationTest, EnumRejectConsumesId) {
    engine->submit(MakeLimit(1, 1, static_cast<Side>(255), TimeInForce::kDay, Px(25), 10));
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    ASSERT_EQ(listener.events.size(), 2u);
    EXPECT_EQ(listener.events[1], Rejected(1, RejectReason::kDuplicateOrderId));
}

TEST_F(ValidationTest, InvalidTickRejected) {
    // 25.11: off the 0.02 tick.
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25, 1100), 10));
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidPriceTick));
}

TEST_F(ValidationTest, PriceOutOfBandRejected) {
    // Band [22.50, 27.50]; 27.52 on-tick but outside.
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(27, 5200), 10));
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kPriceOutOfBand));
}

TEST_F(ValidationTest, BandLimitsAreInclusive) {
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(22, 5000), 10)); // lower edge
    engine->submit(MakeLimit(2, 1, Side::kSell, TimeInForce::kDay, Px(27, 5000), 10)); // upper edge
    ASSERT_EQ(listener.events.size(), 2u);
    EXPECT_EQ(listener.events[0], Accepted(1));
    EXPECT_EQ(listener.events[1], Accepted(2));
}

TEST_F(ValidationTest, TickCheckedBeforeBand) {
    // 27.51: off-tick and out of band; tick wins.
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(27, 5100), 10));
    ASSERT_EQ(listener.events.size(), 1u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kInvalidPriceTick));
}

TEST_F(ValidationTest, MarketOrderSkipsTickAndBandChecks) {
    // Market orders skip tick/band: canceled for no liquidity.
    engine->submit(MakeMarket(1, 1, Side::kBuy, TimeInForce::kIoc, 10));
    ASSERT_EQ(listener.events.size(), 2u);
    EXPECT_EQ(listener.events[0], Accepted(1));
    EXPECT_EQ(listener.events[1], Canceled(1, 10, CancelReason::kNoLiquidity));
}

TEST_F(ValidationTest, ValidationOrderInstrumentBeforeDuplicateId) {
    // Unknown instrument is checked first: id not consumed.
    engine->submit(MakeLimit(1, 999, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    ASSERT_EQ(listener.events.size(), 2u);
    EXPECT_EQ(listener.events[0], Rejected(1, RejectReason::kUnknownInstrument));
    EXPECT_EQ(listener.events[1], Accepted(1));
}

TEST(CapacityTest, CapacityExceededRejectsAndDoesNotConsumeId) {
    RecordingListener listener;
    EngineHandle engine(&listener);
    InstrumentConfig cfg{.instrument_id = 1, .reference_price = Px(25), .band_bps = 1000};
    ASSERT_EQ(engine->configure(&cfg, 1, /*max_orders=*/2), ConfigureResult::kOk);

    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10));
    engine->submit(MakeLimit(2, 1, Side::kBuy, TimeInForce::kDay, Px(25), 0)); // rejected, but its id is recorded
    engine->submit(MakeLimit(3, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10)); // no slot left
    engine->submit(MakeLimit(3, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10)); // id 3 was never recorded
    engine->submit(MakeLimit(1, 1, Side::kBuy, TimeInForce::kDay, Px(25), 10)); // duplicate is checked first
    engine->submit(MakeLimit(4, 999, Side::kBuy, TimeInForce::kDay, Px(25), 10)); // unknown instrument first

    ASSERT_EQ(listener.events.size(), 6u);
    EXPECT_EQ(listener.events[0], Accepted(1));
    EXPECT_EQ(listener.events[1], Rejected(2, RejectReason::kInvalidQuantity));
    EXPECT_EQ(listener.events[2], Rejected(3, RejectReason::kCapacityExceeded));
    EXPECT_EQ(listener.events[3], Rejected(3, RejectReason::kCapacityExceeded));
    EXPECT_EQ(listener.events[4], Rejected(1, RejectReason::kDuplicateOrderId));
    EXPECT_EQ(listener.events[5], Rejected(4, RejectReason::kUnknownInstrument));

    // Book untouched.
    EXPECT_EQ(engine->top_of_book(1).bid_quantity, 10u);
}

} // namespace
