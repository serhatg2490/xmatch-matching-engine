// ============================================================================
//  xmatch — public API of libmatching_engine.so (API version 8)
//  Copyright (c) 2025 Serhat Gul. MIT License; see LICENSE.
//
//  Link directly or dlopen(); a host needs only the three extern "C" symbols
//  at the bottom: xmatch_api_version, xmatch_create, xmatch_destroy.
//  Host must be C++ (GCC/Clang); there is no plain C API.
//  Requires C++20, Linux x86-64, GCC >= 12 or Clang >= 16 (CI-tested).
//
//  Threading: single-threaded, no internal locking; call every method from
//  one thread.
//
//  Events: listener callbacks run synchronously on the caller's thread and
//  have all fired before submit()/cancel()/replace() returns. No queue.
//
//  Callbacks: noexcept; a throw calls std::terminate. top_of_book() is
//  callable and shows the book as processed so far (an order still being
//  processed is not on it yet). submit()/cancel()/replace() return
//  kReentrantCall and do nothing; configure() returns kAlreadyConfigured.
//  xmatch_destroy() from a callback is undefined behaviour.
//
//  Determinism: same configure() + same operations => same events, every
//  run. No dependence on wall-clock, addresses, hash order or uninitialized
//  memory.
// ============================================================================

#pragma once

#include <cstddef>
#include <cstdint>

namespace xmatch {

// Prices are fixed-point with four implied decimals (25.48 == 254800).
// No float/double anywhere in price or band math.
using Price = std::int64_t;     // 1 unit = 0.0001
using Quantity = std::uint32_t; // lots (1 lot = 1 share)
using OrderId = std::uint64_t;  // caller-assigned, unique per engine
using TradeId = std::uint64_t;  // engine-assigned: 1, 2, 3, ...
using InstrumentId = std::uint32_t;
using AggregateQuantity = std::uint64_t; // sum of Quantity values; cannot wrap

inline constexpr std::uint32_t kApiVersion = 8;
inline constexpr Price kPriceScale = 10000;               // price units per 1.00
inline constexpr std::uint32_t kBpsPerUnit = 10000;       // bps in 100%
inline constexpr std::uint32_t kMaxBandBps = kBpsPerUnit; // widest band (100%)
// Max max_orders (2^32 - 2); 0xFFFFFFFF is the internal "no order" sentinel.
inline constexpr std::uint32_t kMaxOrderCapacity = 0xFFFFFFFEu;
// Max tick-aligned prices in one band, per side (2^24, ~512 MB of levels).
// Caps the level count, not the price.
inline constexpr std::uint32_t kMaxPriceLevels = 1u << 24;

enum class Side : std::uint8_t {
    kBuy = 0,
    kSell = 1,
};

enum class OrderType : std::uint8_t {
    kLimit = 0,
    kMarket = 1, // price unused; tif must be kIoc or kFok
};

enum class TimeInForce : std::uint8_t {
    kDay = 0, // remainder rests until filled or canceled
    kIoc = 1, // fill what is available, cancel the rest
    kFok = 2, // fill in full or not at all
};

// Outcome of the call itself, not of its order. Anything but kOk: no state
// change, no event, no order_id consumed. Checked in this order, before
// order validation.
enum class ApiCallStatus : std::uint8_t {
    kOk = 0,            // processed; outcome delivered as events (maybe on_rejected)
    kReentrantCall = 1, // called from inside a listener callback
    kNotConfigured = 2, // configure() has not succeeded yet
};

// Why an order was refused. submit() checks in this order.
enum class RejectReason : std::uint8_t {
    kUnknownInstrument = 0,
    kDuplicateOrderId = 1,
    kCapacityExceeded = 2,   // id not consumed
    kInvalidQuantity = 3,    // zero; id consumed from here on
    kInvalidSide = 4,
    kInvalidOrderType = 5,
    kInvalidTimeInForce = 6, // out of range, or market with kDay
    kInvalidPriceTick = 7,   // limit only
    kPriceOutOfBand = 8,     // limit only
    kUnknownOrder = 9,       // cancel/replace
};

// Why an order (or its remainder) left the book.
enum class CancelReason : std::uint8_t {
    kUserRequested = 0, // cancel(), or replace down to zero
    kIocRemainder = 1,  // unfilled part of an IOC
    kFokUnfillable = 2, // FOK could not fill in full; no trades
    kNoLiquidity = 3,   // market order exhausted the opposite side
};

enum class ConfigureResult : std::uint8_t {
    kOk = 0,                // configured and usable
    kAlreadyConfigured = 1, // already configured; call ignored
    kInvalidArgument = 2,   // see IMatchingEngine::configure()
    kOutOfMemory = 3,       // allocation failed
    kInternalError = 4,     // unexpected exception; engine stays unconfigured
};

// Daily band: reference_price * (1 +/- band_bps/10000), both ends rounded
// inward onto a tick. Limit prices outside it are rejected; market orders are
// not band-checked. Tick ladder: include/engine/tick_table.hpp.
struct InstrumentConfig {
    InstrumentId instrument_id;
    Price reference_price;  // tick-aligned, e.g. previous close
    std::uint32_t band_bps; // 1000 = +/- 10%
};

struct NewOrder {
    OrderId order_id; // unique within the engine
    InstrumentId instrument_id;
    Side side;
    OrderType type;
    TimeInForce tif;
    Price price;       // unused for kMarket
    Quantity quantity; // > 0
};

struct CancelOrder {
    OrderId order_id; // open order to withdraw
};

// Atomic change of price and/or quantity; the order is never off the book.
//   * new_order_id must be unused; the order answers to it afterwards.
//   * Price change or quantity increase: back of the queue. Quantity
//     decrease at the same price: keeps its place.
//   * new_quantity includes filled quantity: open = max(0, new_quantity -
//     filled). Zero means plain cancel.
//   * New price is re-checked (tick, band); on failure the original order
//     stays exactly as it was.
//   * A crossing new price matches immediately, after on_replaced.
//   * max_orders reached: kCapacityExceeded (after tick/band checks), the
//     original order stays exactly as it was.
struct ReplaceOrder {
    OrderId order_id;      // open order to modify
    OrderId new_order_id;  // its id afterwards
    Price new_price;
    Quantity new_quantity; // total, including filled
};

// Quantities are summed over every order at the best price.
struct TopOfBook {
    Price bid_price;                // valid only if bid_quantity > 0
    AggregateQuantity bid_quantity; // 0 = no bids
    Price ask_price;                // valid only if ask_quantity > 0
    AggregateQuantity ask_quantity; // 0 = no asks
};

// Implemented by the host. For a valid new order: on_accepted, then one
// on_trade per matched resting order, then on_canceled for any remainder
// that cannot rest. All callbacks are noexcept (see top of file).
class IEventListener {
public:
    virtual ~IEventListener() = default;

    // Order passed validation; precedes its fills.
    virtual void on_accepted(OrderId order_id) noexcept = 0;

    virtual void on_rejected(OrderId order_id, RejectReason reason) noexcept = 0;

    // One fill against one resting order, in match order. Price is always the
    // resting order's.
    virtual void on_trade(TradeId trade_id,
                          InstrumentId instrument_id,
                          Price price,
                          Quantity quantity,
                          OrderId resting_order_id,
                          OrderId aggressive_order_id,
                          Side aggressor_side) noexcept = 0;

    // The order (or its unfilled part) left the book for good.
    virtual void on_canceled(OrderId order_id,
                             Quantity canceled_quantity,
                             CancelReason reason) noexcept = 0;

    // A replace took effect; precedes any trades it triggers.
    virtual void on_replaced(OrderId old_order_id,
                             OrderId new_order_id,
                             Price new_price,
                             Quantity new_open_quantity) noexcept = 0;
};

class IMatchingEngine {
public:
    // Declares the instruments; call first. The pointer is not retained.
    // Only the first successful call counts; later calls are ignored. A failed
    // call has no effect and may be retried.
    // kInvalidArgument if:
    //   1) instruments is nullptr
    //   2) duplicate instrument id
    //   3) reference price not tick-aligned or > INT64_MAX / kMaxBandBps
    //   4) band_bps > kMaxBandBps
    //   5) count == 0 or count > UINT32_MAX
    //   6) max_orders == 0 or max_orders > kMaxOrderCapacity
    //   7) a band spans more than kMaxPriceLevels tick-aligned prices
    // max_orders caps the order ids ever recorded: each submit() past the
    // duplicate-id check and each replace() installing a new order uses one.
    // All memory is reserved here, so order entry never allocates; at the cap
    // it rejects with kCapacityExceeded. Until success, order entry returns
    // kNotConfigured with no event.
    [[nodiscard]] virtual ConfigureResult configure(const InstrumentConfig* instruments,
                           std::size_t count,
                           std::uint32_t max_orders) noexcept = 0;

    // Continuous session, price-time priority. kOk once every event has been
    // delivered; any other status means nothing happened.
    [[nodiscard]] virtual ApiCallStatus submit(const NewOrder& order) noexcept = 0;

    [[nodiscard]] virtual ApiCallStatus cancel(const CancelOrder& request) noexcept = 0;

    [[nodiscard]] virtual ApiCallStatus replace(const ReplaceOrder& request) noexcept = 0;

    // Best bid/ask with aggregate sizes, O(1). Callable from callbacks.
    // Unknown instrument or not configured: all zero.
    virtual TopOfBook top_of_book(InstrumentId instrument_id) const noexcept = 0;

protected:
    virtual ~IMatchingEngine() = default; // use xmatch_destroy()
};

} // namespace xmatch

// C entry points: the only symbols the library exports (hidden visibility).
#define XMATCH_EXPORT __attribute__((visibility("default")))

extern "C" {

// Returns xmatch::kApiVersion.
XMATCH_EXPORT std::uint32_t xmatch_api_version();

// `listener`: non-null, not owned, valid until xmatch_destroy() returns.
// Never throws; nullptr on failure.
XMATCH_EXPORT xmatch::IMatchingEngine* xmatch_create(xmatch::IEventListener* listener);

// Only way to free an engine from xmatch_create(). nullptr: no-op. Twice, or
// from a callback: UB. No events; resting orders are dropped. Never throws.
// Call before dlclose().
XMATCH_EXPORT void xmatch_destroy(xmatch::IMatchingEngine* engine);

} // extern "C"
