#include <gtest/gtest.h>

#include <functional>
#include <vector>

#include "xmatch/matching_engine_api.hpp"
#include "test_helpers.hpp"

using namespace xmatch;
using namespace xmatch::test;

namespace {

// Records every event into `rec`, then runs `hook` against the engine from
// inside the callback -- a listener that calls back into the engine. Events
// raised while the hook runs do not run it again, so an engine that let the
// nested call through fails the event assertions instead of recursing.
class ReentrantListener final : public IEventListener {
public:
    RecordingListener rec;
    IMatchingEngine* engine = nullptr;
    std::function<void(IMatchingEngine&)> hook;

    void on_accepted(OrderId order_id) noexcept override {
        rec.on_accepted(order_id);
        poke();
    }
    void on_rejected(OrderId order_id, RejectReason reason) noexcept override {
        rec.on_rejected(order_id, reason);
        poke();
    }
    void on_trade(TradeId trade_id, InstrumentId instrument_id, Price price, Quantity quantity,
                  OrderId resting_order_id, OrderId aggressive_order_id, Side aggressor_side) noexcept override {
        rec.on_trade(trade_id, instrument_id, price, quantity, resting_order_id, aggressive_order_id,
                     aggressor_side);
        poke();
    }
    void on_canceled(OrderId order_id, Quantity canceled_quantity, CancelReason reason) noexcept override {
        rec.on_canceled(order_id, canceled_quantity, reason);
        poke();
    }
    void on_replaced(OrderId old_order_id, OrderId new_order_id, Price new_price,
                     Quantity new_open_quantity) noexcept override {
        rec.on_replaced(old_order_id, new_order_id, new_price, new_open_quantity);
        poke();
    }

private:
    void poke() noexcept {
        if (!engine || !hook || in_hook_) return;
        in_hook_ = true;
        hook(*engine);
        in_hook_ = false;
    }

    bool in_hook_ = false;
};

class ReentrancyTest : public ::testing::Test {
protected:
    ReentrantListener listener;
    EngineHandle engine{&listener};

    void SetUp() override {
        InstrumentConfig cfg{.instrument_id = 1, .reference_price = Px(25), .band_bps = 1000};
        ASSERT_EQ(engine->configure(&cfg, 1, kTestMaxOrders), ConfigureResult::kOk);
        listener.engine = &engine.raw();
    }

    void ExpectEvents(const std::vector<RecordedEvent>& expected) {
        ASSERT_EQ(listener.rec.events.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) EXPECT_EQ(listener.rec.events[i], expected[i]) << i;
    }
};

TEST_F(ReentrancyTest, CallsFromEveryCallbackReturnReentrantAndDoNothing) {
    engine->submit(MakeLimit(1, 1, Side::kSell, TimeInForce::kDay, Px(25), 10));
    listener.rec.events.clear();

    // From every callback: try to add liquidity, pull liquidity, modify an
    // order, and reconfigure. None of it may take effect.
    std::vector<ApiCallStatus> statuses;
    std::vector<ConfigureResult> configure_results;
    InstrumentConfig other{.instrument_id = 2, .reference_price = Px(25), .band_bps = 1000};
    listener.hook = [&](IMatchingEngine& e) {
        statuses.push_back(e.submit(MakeLimit(100, 1, Side::kSell, TimeInForce::kDay, Px(25), 1)));
        statuses.push_back(e.cancel(CancelOrder{.order_id = 1}));
        statuses.push_back(e.replace(ReplaceOrder{.order_id = 1, .new_order_id = 101,
                                                   .new_price = Px(25, 200), .new_quantity = 10}));
        configure_results.push_back(e.configure(&other, 1, kTestMaxOrders));
    };

    engine->submit(MakeLimit(2, 1, Side::kBuy, TimeInForce::kDay, Px(25), 15)); // accepted, trade; rests 5
    engine->replace(ReplaceOrder{.order_id = 2, .new_order_id = 3, .new_price = Px(24, 9800),
                                 .new_quantity = 20});                         // replaced, 10 open
    engine->cancel(CancelOrder{.order_id = 3});                                // canceled
    engine->submit(MakeLimit(2, 1, Side::kBuy, TimeInForce::kDay, Px(25), 1)); // rejected: duplicate id

    // Only the outer calls' events, in their contract order.
    ExpectEvents({
        Accepted(2),
        Trade(1, Px(25), 10, /*resting=*/1, /*aggr=*/2, Side::kBuy),
        Replaced(2, 3, Px(24, 9800), 10),
        Canceled(3, 10, CancelReason::kUserRequested),
        Rejected(2, RejectReason::kDuplicateOrderId),
    });
    ASSERT_EQ(statuses.size(), 5u * 3u);
    for (std::size_t i = 0; i < statuses.size(); ++i) {
        EXPECT_EQ(statuses[i], ApiCallStatus::kReentrantCall) << i;
    }
    ASSERT_EQ(configure_results.size(), 5u);
    for (ConfigureResult r : configure_results) EXPECT_EQ(r, ConfigureResult::kAlreadyConfigured);

    // The book saw none of the nested calls, and their ids were not consumed.
    listener.hook = nullptr;
    TopOfBook tob = engine->top_of_book(1);
    EXPECT_EQ(tob.bid_quantity, 0u);
    EXPECT_EQ(tob.ask_quantity, 0u);
    listener.rec.events.clear();
    engine->submit(MakeLimit(100, 1, Side::kSell, TimeInForce::kDay, Px(25), 1));
    engine->submit(MakeLimit(101, 1, Side::kSell, TimeInForce::kDay, Px(25), 1));
    ExpectEvents({Accepted(100), Accepted(101)});
}

TEST_F(ReentrancyTest, FokStaysAllOrNothingWhenListenerPullsLiquidity) {
    engine->submit(MakeLimit(1, 1, Side::kSell, TimeInForce::kDay, Px(25), 5));
    engine->submit(MakeLimit(2, 1, Side::kSell, TimeInForce::kDay, Px(25, 200), 5));
    listener.rec.events.clear();

    // The FOK pre-check counted order 2. A listener that cancelled it from a
    // callback would otherwise leave the FOK half-filled.
    std::vector<ApiCallStatus> statuses;
    listener.hook = [&](IMatchingEngine& e) { statuses.push_back(e.cancel(CancelOrder{.order_id = 2})); };

    engine->submit(MakeLimit(3, 1, Side::kBuy, TimeInForce::kFok, Px(25, 200), 10));

    ExpectEvents({
        Accepted(3),
        Trade(1, Px(25), 5, /*resting=*/1, /*aggr=*/3, Side::kBuy),
        Trade(1, Px(25, 200), 5, /*resting=*/2, /*aggr=*/3, Side::kBuy),
    });
    ASSERT_EQ(statuses.size(), 3u);
    for (ApiCallStatus s : statuses) EXPECT_EQ(s, ApiCallStatus::kReentrantCall);
}

TEST_F(ReentrancyTest, TopOfBookFromCallbackShowsBookAsProcessingLeftIt) {
    engine->submit(MakeLimit(1, 1, Side::kSell, TimeInForce::kDay, Px(25), 5));
    engine->submit(MakeLimit(2, 1, Side::kSell, TimeInForce::kDay, Px(25, 200), 5));
    listener.rec.events.clear();

    std::vector<TopOfBook> seen;
    listener.hook = [&](IMatchingEngine& e) { seen.push_back(e.top_of_book(1)); };

    // Sweeps both asks, then rests 2 at 25.02.
    engine->submit(MakeLimit(3, 1, Side::kBuy, TimeInForce::kDay, Px(25, 200), 12));

    ASSERT_EQ(seen.size(), 3u); // accepted, trade, trade
    // on_accepted: nothing has matched yet.
    EXPECT_EQ(seen[0].ask_price, Px(25));
    EXPECT_EQ(seen[0].ask_quantity, 5u);
    EXPECT_EQ(seen[0].bid_quantity, 0u);
    // First fill: order 1 is gone, order 2 is best.
    EXPECT_EQ(seen[1].ask_price, Px(25, 200));
    EXPECT_EQ(seen[1].ask_quantity, 5u);
    EXPECT_EQ(seen[1].bid_quantity, 0u);
    // Second fill: the ask side is empty and the incoming order, still being
    // processed, is not resting yet.
    EXPECT_EQ(seen[2].ask_quantity, 0u);
    EXPECT_EQ(seen[2].bid_quantity, 0u);

    listener.hook = nullptr;
    TopOfBook tob = engine->top_of_book(1);
    EXPECT_EQ(tob.bid_price, Px(25, 200));
    EXPECT_EQ(tob.bid_quantity, 2u);
}

} // namespace
