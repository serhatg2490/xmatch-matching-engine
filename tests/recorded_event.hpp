#pragma once
// Event records and constructors; gtest-free so the fuzzer can use them.

#include <cstdint>
#include <ostream>

#include "xmatch/matching_engine_api.hpp"

namespace xmatch::test {

constexpr Price try_price(std::int64_t whole_x10000) { return whole_x10000; }
// Px(25, 1000) == 25.1000 == 251000.
constexpr Price Px(std::int64_t major, std::int64_t minor4 = 0) {
    return major * 10000 + minor4;
}

enum class EventKind { kAccepted, kRejected, kTrade, kCanceled, kReplaced };

struct RecordedEvent {
    EventKind kind;
    OrderId order_id = 0;         // accepted / rejected / canceled
    RejectReason reject_reason{};
    TradeId trade_id = 0;         // trade
    InstrumentId instrument_id = 0;
    Price price = 0;
    Quantity quantity = 0;
    OrderId resting_order_id = 0;
    OrderId aggressive_order_id = 0;
    Side aggressor_side{};
    CancelReason cancel_reason{};
    OrderId new_order_id = 0;     // replaced
    Quantity new_open_quantity = 0;

    bool operator==(const RecordedEvent& o) const {
        if (kind != o.kind) return false;
        switch (kind) {
            case EventKind::kAccepted:
                return order_id == o.order_id;
            case EventKind::kRejected:
                return order_id == o.order_id && reject_reason == o.reject_reason;
            case EventKind::kTrade:
                return price == o.price && quantity == o.quantity &&
                       resting_order_id == o.resting_order_id &&
                       aggressive_order_id == o.aggressive_order_id &&
                       aggressor_side == o.aggressor_side &&
                       instrument_id == o.instrument_id;
            case EventKind::kCanceled:
                return order_id == o.order_id && quantity == o.quantity &&
                       cancel_reason == o.cancel_reason;
            case EventKind::kReplaced:
                return order_id == o.order_id && new_order_id == o.new_order_id &&
                       price == o.price && new_open_quantity == o.new_open_quantity;
        }
        return false;
    }
};

inline std::ostream& operator<<(std::ostream& os, const RecordedEvent& e) {
    switch (e.kind) {
        case EventKind::kAccepted: return os << "accepted(" << e.order_id << ")";
        case EventKind::kRejected:
            return os << "rejected(" << e.order_id << ", " << static_cast<int>(e.reject_reason) << ")";
        case EventKind::kTrade:
            return os << "trade(px=" << e.price << ", qty=" << e.quantity
                       << ", resting=" << e.resting_order_id << ", aggr=" << e.aggressive_order_id << ")";
        case EventKind::kCanceled:
            return os << "canceled(" << e.order_id << ", " << e.quantity << ", "
                       << static_cast<int>(e.cancel_reason) << ")";
        case EventKind::kReplaced:
            return os << "replaced(" << e.order_id << "->" << e.new_order_id << ", " << e.price
                       << ", " << e.new_open_quantity << ")";
    }
    return os;
}

inline RecordedEvent Accepted(OrderId id) {
    return RecordedEvent{.kind = EventKind::kAccepted, .order_id = id};
}
inline RecordedEvent Rejected(OrderId id, RejectReason r) {
    return RecordedEvent{.kind = EventKind::kRejected, .order_id = id, .reject_reason = r};
}
inline RecordedEvent Trade(InstrumentId inst, Price px, Quantity qty, OrderId resting, OrderId aggr, Side side) {
    return RecordedEvent{.kind = EventKind::kTrade, .instrument_id = inst, .price = px, .quantity = qty,
                          .resting_order_id = resting, .aggressive_order_id = aggr, .aggressor_side = side};
}
inline RecordedEvent Canceled(OrderId id, Quantity qty, CancelReason r) {
    return RecordedEvent{.kind = EventKind::kCanceled, .order_id = id, .quantity = qty, .cancel_reason = r};
}
inline RecordedEvent Replaced(OrderId old_id, OrderId new_id, Price px, Quantity open_qty) {
    return RecordedEvent{.kind = EventKind::kReplaced, .order_id = old_id,
                          .price = px, .new_order_id = new_id, .new_open_quantity = open_qty};
}

} // namespace xmatch::test
