// libFuzzer target: bytes -> configure + op stream, run on detail::Engine and
// RefModel. Any event, top-of-book or invariant mismatch aborts (a crash).

#include <fuzzer/FuzzedDataProvider.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "engine/engine.hpp"
#include "engine_invariants.hpp"
#include "recorded_event.hpp"
#include "ref_model.hpp"
#include "xmatch/matching_engine_api.hpp"

using namespace xmatch;
using namespace xmatch::test;
using namespace xmatch::test::diff;

namespace {

// Each input uses a prefix of this list; ladders stay small so a run is fast.
constexpr InstrumentConfig kCandidates[] = {
    {.instrument_id = 7, .reference_price = Px(19, 5000), .band_bps = 1000},  // crosses 20.00
    {.instrument_id = 3, .reference_price = Px(0, 300), .band_bps = 10000},   // 6 levels, lo clamped to 1
    {.instrument_id = 1000, .reference_price = Px(48), .band_bps = 800},      // crosses 50.00
    {.instrument_id = 42, .reference_price = Px(97), .band_bps = 500},        // crosses 100.00
    {.instrument_id = 0, .reference_price = Px(250), .band_bps = 200},        // id 0, coarsest tick
};
constexpr InstrumentId kUnknownInstrument = 999'999;
constexpr int kMaxOpsPerInput = 1000;

class CollectingListener final : public IEventListener {
public:
    std::vector<RecordedEvent> events;
    TradeId next_trade_id = 1;
    bool trade_id_broken = false;

    void on_accepted(OrderId id) noexcept override { events.push_back(Accepted(id)); }
    void on_rejected(OrderId id, RejectReason r) noexcept override { events.push_back(Rejected(id, r)); }
    void on_trade(TradeId trade_id, InstrumentId inst, Price px, Quantity qty, OrderId resting, OrderId aggr,
                  Side side) noexcept override {
        if (trade_id != next_trade_id++) trade_id_broken = true;
        events.push_back(Trade(inst, px, qty, resting, aggr, side));
    }
    void on_canceled(OrderId id, Quantity qty, CancelReason r) noexcept override {
        events.push_back(Canceled(id, qty, r));
    }
    void on_replaced(OrderId old_id, OrderId new_id, Price px, Quantity open_qty) noexcept override {
        events.push_back(Replaced(old_id, new_id, px, open_qty));
    }
};

[[noreturn]] void fail(int op_index, const Op* op, const std::string& what) {
    std::fprintf(stderr, "\nxmatch fuzz mismatch at op #%d%s%s\n%s\n", op_index, op ? ": " : "",
                 op ? describe(*op).c_str() : "", what.c_str());
    std::abort();
}

std::string events_str(const std::vector<RecordedEvent>& evs) {
    std::ostringstream os;
    for (const RecordedEvent& e : evs) os << "  " << e << "\n";
    return os.str();
}

bool tob_equal(const TopOfBook& a, const TopOfBook& b) {
    return a.bid_quantity == b.bid_quantity && a.ask_quantity == b.ask_quantity &&
           (a.bid_quantity == 0 || a.bid_price == b.bid_price) &&
           (a.ask_quantity == 0 || a.ask_price == b.ask_price);
}

// Mostly valid values (raw < 240), otherwise the raw byte (>= 240, always out of range).
template <typename E>
E pick_enum(FuzzedDataProvider& fdp, std::uint8_t valid_count) {
    const std::uint8_t raw = fdp.ConsumeIntegral<std::uint8_t>();
    return static_cast<E>(raw < 240 ? raw % valid_count : raw);
}

class Decoder {
public:
    Decoder(FuzzedDataProvider& fdp, const std::vector<InstrumentConfig>& cfgs, const RefModel& model)
        : fdp_(fdp), cfgs_(cfgs), model_(model) {}

    Op next() {
        const std::uint8_t kind = fdp_.ConsumeIntegral<std::uint8_t>();
        if (kind < 128) return next_submit();
        if (kind < 176) return CancelOrder{order_id()};
        return next_replace();
    }

private:
    // Small id space: duplicates, same-id replaces and unknown ids come naturally.
    OrderId order_id() { return fdp_.ConsumeIntegral<std::uint8_t>(); }

    const InstrumentConfig& config_for(InstrumentId id) const {
        for (const InstrumentConfig& c : cfgs_) {
            if (c.instrument_id == id) return c;
        }
        return cfgs_.front();
    }

    Price price(const InstrumentConfig& cfg) {
        const Band& band = model_.band(cfg.instrument_id);
        switch (fdp_.ConsumeIntegralInRange<int>(0, 15)) {
            case 0: return fdp_.ConsumeIntegral<Price>();
            case 1: return band.lo;
            case 2: return band.hi;
            case 3: return band.lo - ref_tick(band.lo);
            case 4: return band.hi + ref_tick(band.hi);
            default: // ticks around the reference; may land off-tick across a bracket
                return cfg.reference_price + ref_tick(cfg.reference_price) * fdp_.ConsumeIntegral<std::int8_t>();
        }
    }

    Quantity quantity() {
        const std::uint8_t q = fdp_.ConsumeIntegral<std::uint8_t>();
        return q == 255 ? fdp_.ConsumeIntegral<Quantity>() : q;
    }

    NewOrder next_submit() {
        NewOrder o{};
        o.order_id = order_id();
        const std::size_t pick = fdp_.ConsumeIntegralInRange<std::size_t>(0, cfgs_.size());
        o.instrument_id = pick < cfgs_.size() ? cfgs_[pick].instrument_id : kUnknownInstrument;
        o.side = pick_enum<Side>(fdp_, 2);
        o.type = pick_enum<OrderType>(fdp_, 2);
        o.tif = pick_enum<TimeInForce>(fdp_, 3);
        o.price = price(config_for(o.instrument_id));
        o.quantity = quantity();
        return o;
    }

    ReplaceOrder next_replace() {
        ReplaceOrder r{};
        r.order_id = order_id();
        r.new_order_id = fdp_.ConsumeBool() ? r.order_id : order_id();
        const auto view = model_.find_open(r.order_id);
        r.new_price = price(view ? config_for(view->instrument_id) : cfgs_.front());
        r.new_quantity = quantity();
        return r;
    }

    FuzzedDataProvider& fdp_;
    const std::vector<InstrumentConfig>& cfgs_;
    const RefModel& model_;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    FuzzedDataProvider fdp(data, size);
    const std::size_t n_inst = fdp.ConsumeIntegralInRange<std::size_t>(1, std::size(kCandidates));
    const std::vector<InstrumentConfig> cfgs(std::begin(kCandidates), std::begin(kCandidates) + n_inst);
    const std::uint32_t max_orders = fdp.ConsumeIntegralInRange<std::uint32_t>(1, 256);

    CollectingListener listener;
    detail::Engine engine{&listener};
    if (engine.configure(cfgs.data(), cfgs.size(), max_orders) != ConfigureResult::kOk) {
        fail(-1, nullptr, "configure() rejected a valid configuration");
    }
    RefModel model(cfgs, max_orders);
    Decoder decoder(fdp, cfgs, model);

    for (int i = 0; i < kMaxOpsPerInput && fdp.remaining_bytes() > 0; ++i) {
        const Op op = decoder.next();
        if (apply(engine, model, op) != ApiCallStatus::kOk) fail(i, &op, "call status not kOk");
        if (listener.trade_id_broken) fail(i, &op, "trade ids not 1, 2, 3, ...");
        if (!(listener.events == model.events)) {
            fail(i, &op, "events differ\nengine:\n" + events_str(listener.events) + "model:\n" +
                             events_str(model.events));
        }
        for (const InstrumentConfig& c : cfgs) {
            if (!tob_equal(engine.top_of_book(c.instrument_id), model.top_of_book(c.instrument_id))) {
                fail(i, &op, "top of book differs on instrument " + std::to_string(c.instrument_id));
            }
        }
        if (std::string err = check_invariants(engine, /*full=*/true); !err.empty()) fail(i, &op, err);
        listener.events.clear();
        model.events.clear();
    }
    return 0;
}
