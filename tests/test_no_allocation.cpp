// No heap allocation on submit/cancel/replace: global operator new is replaced
// in this binary (the .so's calls bind to it) and counted while armed.
// Own binary, not built under sanitizers (they replace operator new too).
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "engine/tick_table.hpp"
#include "test_helpers.hpp"

namespace {

std::atomic<bool> g_armed{false};
std::atomic<std::size_t> g_allocs{0};

void* counted_alloc(std::size_t n, std::size_t align) noexcept {
    if (g_armed.load(std::memory_order_relaxed)) g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) n = 1;
    if (align <= alignof(std::max_align_t)) return std::malloc(n);
    return std::aligned_alloc(align, (n + align - 1) / align * align);
}

void* throwing_alloc(std::size_t n, std::size_t align) {
    if (void* p = counted_alloc(n, align)) return p;
    throw std::bad_alloc();
}

} // namespace

void* operator new(std::size_t n) { return throwing_alloc(n, 0); }
void* operator new[](std::size_t n) { return throwing_alloc(n, 0); }
void* operator new(std::size_t n, std::align_val_t a) { return throwing_alloc(n, static_cast<std::size_t>(a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return throwing_alloc(n, static_cast<std::size_t>(a)); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return counted_alloc(n, 0); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return counted_alloc(n, 0); }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_alloc(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_alloc(n, static_cast<std::size_t>(a));
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }

namespace xmatch::test {
namespace {

// Counts allocations made inside f().
template <class F>
std::size_t allocations_in(F&& f) {
    const std::size_t before = g_allocs.load(std::memory_order_relaxed);
    g_armed.store(true, std::memory_order_relaxed);
    f();
    g_armed.store(false, std::memory_order_relaxed);
    return g_allocs.load(std::memory_order_relaxed) - before;
}

// Counting only: a recording listener would allocate inside the armed window.
struct CountingListener final : IEventListener {
    std::uint64_t accepted = 0, trades = 0, canceled = 0, replaced = 0;
    std::array<std::uint64_t, 10> rejects{};
    void on_accepted(OrderId) noexcept override { ++accepted; }
    void on_rejected(OrderId, RejectReason r) noexcept override { ++rejects[static_cast<std::size_t>(r)]; }
    void on_trade(TradeId, InstrumentId, Price, Quantity, OrderId, OrderId, Side) noexcept override { ++trades; }
    void on_canceled(OrderId, Quantity, CancelReason) noexcept override { ++canceled; }
    void on_replaced(OrderId, OrderId, Price, Quantity) noexcept override { ++replaced; }
};

constexpr InstrumentId kInst = 7;
constexpr Price kRef = Px(100);
constexpr Price kTick = detail::tick_size(kRef);
constexpr std::uint32_t kMaxOrders = 4096;

class NoAllocationTest : public ::testing::Test {
protected:
    void SetUp() override {
        const InstrumentConfig cfg{kInst, kRef, 1000};
        ASSERT_EQ(engine_.raw().configure(&cfg, 1, kMaxOrders), ConfigureResult::kOk);
    }

    // Every engine call is checked: no allocation, ApiCallStatus::kOk.
    template <class F>
    void call(F&& f) {
        ApiCallStatus status{};
        ASSERT_EQ(allocations_in([&] { status = f(engine_.raw()); }), 0u) << "op " << ops_;
        ASSERT_EQ(status, ApiCallStatus::kOk) << "op " << ops_;
        ++ops_;
    }

    NewOrder limit(Side side, Price price, Quantity qty, TimeInForce tif = TimeInForce::kDay) {
        return NewOrder{next_id_++, kInst, side, OrderType::kLimit, tif, price, qty};
    }

    CountingListener listener_;
    EngineHandle engine_{&listener_};
    OrderId next_id_ = 1;
    std::uint64_t ops_ = 0;
};

TEST(NoAllocationSanity, ConfigureAllocatesThroughTheSo) {
    CountingListener listener;
    EngineHandle engine(&listener);
    const InstrumentConfig cfg{kInst, kRef, 1000};
    EXPECT_GT(allocations_in([&] { (void)engine.raw().configure(&cfg, 1, kMaxOrders); }), 0u);
}

TEST_F(NoAllocationTest, OrderEntryNeverAllocates) {
    std::mt19937_64 rng(1);
    auto pick = [&](std::uint64_t n) { return rng() % n; };
    std::vector<OrderId> ids;
    ids.reserve(kMaxOrders);

    // Mixed flow: resting, sweeps, IOC/FOK/market, cancels, both replace kinds.
    for (int i = 0; i < 3000 && !HasFatalFailure(); ++i) {
        const Side side = pick(2) ? Side::kSell : Side::kBuy;
        const Price away = static_cast<Price>(1 + pick(10)) * kTick;
        const Price passive = side == Side::kBuy ? kRef - away : kRef + away;
        const Price crossing = side == Side::kBuy ? kRef + away : kRef - away;
        const auto qty = static_cast<Quantity>(1 + pick(300));
        switch (pick(8)) {
            case 0: case 1: case 2: {
                NewOrder o = limit(side, passive, qty);
                call([&](IMatchingEngine& e) { return e.submit(o); });
                ids.push_back(o.order_id);
                break;
            }
            case 3: {
                const TimeInForce tif = pick(2) ? TimeInForce::kIoc : TimeInForce::kFok;
                NewOrder o = limit(side, crossing, qty, tif);
                if (pick(2)) o.type = OrderType::kMarket;
                call([&](IMatchingEngine& e) { return e.submit(o); });
                break;
            }
            case 4: case 5: {
                if (ids.empty()) break;
                const CancelOrder c{ids[pick(ids.size())]};
                call([&](IMatchingEngine& e) { return e.cancel(c); });
                break;
            }
            default: {
                if (ids.empty()) break;
                const std::size_t k = pick(ids.size());
                // Same price, smaller size keeps its place; otherwise requeue.
                const ReplaceOrder r{ids[k], next_id_++, pick(2) ? passive : kRef - kTick, qty};
                call([&](IMatchingEngine& e) { return e.replace(r); });
                ids[k] = r.new_order_id;
                break;
            }
        }
    }

    // Every reject reason but capacity.
    std::vector<NewOrder> bad;
    bad.push_back(NewOrder{next_id_++, 999, Side::kBuy, OrderType::kLimit, TimeInForce::kDay, kRef, 1});
    bad.push_back(NewOrder{1, kInst, Side::kBuy, OrderType::kLimit, TimeInForce::kDay, kRef, 1});
    bad.push_back(limit(Side::kBuy, kRef, 0));
    bad.push_back(limit(static_cast<Side>(9), kRef, 1));
    bad.push_back(NewOrder{next_id_++, kInst, Side::kBuy, static_cast<OrderType>(9), TimeInForce::kDay, kRef, 1});
    bad.push_back(limit(Side::kBuy, kRef, 1, static_cast<TimeInForce>(9)));
    bad.push_back(limit(Side::kBuy, kRef + 1, 1));
    bad.push_back(limit(Side::kBuy, kRef * 2, 1));
    for (const NewOrder& o : bad) call([&](IMatchingEngine& e) { return e.submit(o); });
    const CancelOrder unknown{kMaxOrders * 2};
    call([&](IMatchingEngine& e) { return e.cancel(unknown); });

    // Fill the pool, then hit kCapacityExceeded.
    while (listener_.rejects[static_cast<std::size_t>(RejectReason::kCapacityExceeded)] == 0 &&
           !HasFatalFailure()) {
        NewOrder o = limit(Side::kBuy, kRef - kTick, 1);
        call([&](IMatchingEngine& e) { return e.submit(o); });
    }

    EXPECT_GT(listener_.trades, 0u);
    EXPECT_GT(listener_.canceled, 0u);
    EXPECT_GT(listener_.replaced, 0u);
    for (std::size_t r = 0; r < listener_.rejects.size(); ++r) {
        EXPECT_GT(listener_.rejects[r], 0u) << "RejectReason " << r << " not exercised";
    }
}

} // namespace
} // namespace xmatch::test
