#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "recorded_event.hpp"
#include "xmatch/matching_engine_api.hpp"

namespace xmatch::test {

class RecordingListener final : public IEventListener {
public:
    std::vector<RecordedEvent> events;
    TradeId next_expected_trade_id = 1;

    void on_accepted(OrderId order_id) noexcept override {
        events.push_back(RecordedEvent{.kind = EventKind::kAccepted, .order_id = order_id});
    }
    void on_rejected(OrderId order_id, RejectReason reason) noexcept override {
        events.push_back(RecordedEvent{.kind = EventKind::kRejected, .order_id = order_id, .reject_reason = reason});
    }
    void on_trade(TradeId trade_id, InstrumentId instrument_id, Price price, Quantity quantity,
                  OrderId resting_order_id, OrderId aggressive_order_id, Side aggressor_side) noexcept override {
        EXPECT_EQ(trade_id, next_expected_trade_id) << "trade ids must start at 1 and increment by 1";
        ++next_expected_trade_id;
        events.push_back(RecordedEvent{.kind = EventKind::kTrade,
                                        .trade_id = trade_id,
                                        .instrument_id = instrument_id,
                                        .price = price,
                                        .quantity = quantity,
                                        .resting_order_id = resting_order_id,
                                        .aggressive_order_id = aggressive_order_id,
                                        .aggressor_side = aggressor_side});
    }
    void on_canceled(OrderId order_id, Quantity canceled_quantity, CancelReason reason) noexcept override {
        events.push_back(RecordedEvent{.kind = EventKind::kCanceled,
                                        .order_id = order_id,
                                        .quantity = canceled_quantity,
                                        .cancel_reason = reason});
    }
    void on_replaced(OrderId old_order_id, OrderId new_order_id, Price new_price,
                      Quantity new_open_quantity) noexcept override {
        events.push_back(RecordedEvent{.kind = EventKind::kReplaced,
                                        .order_id = old_order_id,
                                        .price = new_price,
                                        .new_order_id = new_order_id,
                                        .new_open_quantity = new_open_quantity});
    }
};

// Listener methods are noexcept (API v3).
static_assert(noexcept(std::declval<IEventListener&>().on_accepted(OrderId{})));
static_assert(noexcept(std::declval<IEventListener&>().on_rejected(OrderId{}, RejectReason{})));
static_assert(noexcept(std::declval<IEventListener&>().on_trade(
    TradeId{}, InstrumentId{}, Price{}, Quantity{}, OrderId{}, OrderId{}, Side{})));
static_assert(noexcept(std::declval<IEventListener&>().on_canceled(OrderId{}, Quantity{}, CancelReason{})));
static_assert(noexcept(std::declval<IEventListener&>().on_replaced(OrderId{}, OrderId{}, Price{}, Quantity{})));

// Order entry returns ApiCallStatus (API v6).
static_assert(std::is_same_v<decltype(std::declval<IMatchingEngine&>().submit(NewOrder{})), ApiCallStatus>);
static_assert(std::is_same_v<decltype(std::declval<IMatchingEngine&>().cancel(CancelOrder{})), ApiCallStatus>);
static_assert(std::is_same_v<decltype(std::declval<IMatchingEngine&>().replace(ReplaceOrder{})), ApiCallStatus>);

inline NewOrder MakeLimit(OrderId id, InstrumentId inst, Side side, TimeInForce tif, Price price, Quantity qty) {
    return NewOrder{.order_id = id, .instrument_id = inst, .side = side, .type = OrderType::kLimit,
                     .tif = tif, .price = price, .quantity = qty};
}
inline NewOrder MakeMarket(OrderId id, InstrumentId inst, Side side, TimeInForce tif, Quantity qty) {
    return NewOrder{.order_id = id, .instrument_id = inst, .side = side, .type = OrderType::kMarket,
                     .tif = tif, .price = 0, .quantity = qty};
}

// Ample for every test, only a few MB.
inline constexpr std::uint32_t kTestMaxOrders = 1u << 16;

// Forwards calls, EXPECTing ApiCallStatus::kOk on submit/cancel/replace.
class CheckedEngine {
public:
    explicit CheckedEngine(IMatchingEngine* engine) : engine_(engine) {}

    [[nodiscard]] ConfigureResult configure(const InstrumentConfig* instruments, std::size_t count,
                                            std::uint32_t max_orders) {
        return engine_->configure(instruments, count, max_orders);
    }
    void submit(const NewOrder& order) { EXPECT_EQ(engine_->submit(order), ApiCallStatus::kOk); }
    void cancel(const CancelOrder& request) { EXPECT_EQ(engine_->cancel(request), ApiCallStatus::kOk); }
    void replace(const ReplaceOrder& request) { EXPECT_EQ(engine_->replace(request), ApiCallStatus::kOk); }
    TopOfBook top_of_book(InstrumentId instrument_id) const { return engine_->top_of_book(instrument_id); }

private:
    IMatchingEngine* engine_;
};

// RAII xmatch_create/destroy. `->` is checked; raw() for non-kOk asserts.
class EngineHandle {
public:
    explicit EngineHandle(IEventListener* listener)
        : engine_(xmatch_create(listener)), checked_(engine_) {}
    ~EngineHandle() { xmatch_destroy(engine_); }
    EngineHandle(const EngineHandle&) = delete;
    EngineHandle& operator=(const EngineHandle&) = delete;

    CheckedEngine* operator->() { return &checked_; }
    IMatchingEngine& raw() { return *engine_; }

private:
    IMatchingEngine* engine_;
    CheckedEngine checked_;
};

} // namespace xmatch::test
