#pragma once

#include <vector>

#include "xmatch/matching_engine_api.hpp"
#include "engine/flat_hash_map.hpp"
#include "engine/order_book.hpp"
#include "engine/order_pool.hpp"

namespace xmatch::detail {

// IMatchingEngine implementation; see DESIGN.md.
class Engine final : public IMatchingEngine {
public:
    explicit Engine(IEventListener* listener);

    // The only allocating method; maps every exception to a ConfigureResult.
    ConfigureResult configure(const InstrumentConfig* instruments, std::size_t count,
                              std::uint32_t max_orders) noexcept override;
    // Nothing below throws. Each checks entry_status(), then runs do_* under
    // a DispatchGuard.
    ApiCallStatus submit(const NewOrder& order) noexcept override;
    ApiCallStatus cancel(const CancelOrder& request) noexcept override;
    ApiCallStatus replace(const ReplaceOrder& request) noexcept override;
    TopOfBook top_of_book(InstrumentId instrument_id) const noexcept override;

    // Read-only record lookup for internal tests; nullptr if the id is unknown.
    const OrderRecord* find_record(OrderId id) const noexcept;
    // Read-only state for the internal invariant checker.
    const OrderPool& pool() const noexcept { return pool_; }
    const std::vector<OrderBook>& books() const noexcept { return books_; }

private:
    // Sets dispatching_ for one call, so re-entry gets kReentrantCall.
    class DispatchGuard {
    public:
        explicit DispatchGuard(bool& flag) noexcept : flag_(flag) { flag_ = true; }
        ~DispatchGuard() { flag_ = false; }
        DispatchGuard(const DispatchGuard&) = delete;
        DispatchGuard& operator=(const DispatchGuard&) = delete;
    private:
        bool& flag_;
    };

    // kReentrantCall / kNotConfigured / kOk.
    ApiCallStatus entry_status() const noexcept;

    void do_submit(const NewOrder& order) noexcept;
    void do_cancel(const CancelOrder& request) noexcept;
    void do_replace(const ReplaceOrder& request) noexcept;

    OrderBook* find_book(InstrumentId id) noexcept;
    const OrderBook* find_book(InstrumentId id) const noexcept;

    static bool crosses(Side aggressor_side, Price limit_price, Price resting_price) noexcept;

    // Matches the aggressor against `book`, emitting on_trade; the unfilled
    // rest stays in its open_qty.
    void run_matching(OrderBook& book, InstrumentId instrument_id,
                       std::uint32_t aggressor_slot, Side side,
                       Price limit_price, bool is_market) noexcept;

    // FOK pre-check (read-only): can `needed` fill at limit_price or better?
    bool can_fully_fill(const OrderBook& book, Side side, bool is_market,
                         Price limit_price, Quantity needed) const noexcept;

    IEventListener* listener_;
    FlatHashMap order_index_;      // order_id -> pool slot
    FlatHashMap instrument_index_; // instrument_id -> books_ index
    OrderPool pool_;
    std::vector<OrderBook> books_;
    TradeId next_trade_id_ = 1;
    bool configured_ = false;  // set by the first successful configure()
    bool dispatching_ = false; // inside an order-entry call
};

} // namespace xmatch::detail
