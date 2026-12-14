#pragma once

#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "xmatch/matching_engine_api.hpp"

namespace xmatch::detail {

inline constexpr std::uint32_t kInvalidSlot = 0xFFFFFFFFu;

// One order's state. Slots are never recycled (ids are unique), so replace()
// takes a fresh slot for new_order_id.
// Closed record: open_qty 0, level_index/prev/next kInvalidSlot; price, side,
// instrument_id and filled_qty stay as history (price 0 for market orders).
// A record rejected after the capacity check holds only id and instrument_id.
struct OrderRecord {
    OrderId id = 0;
    Price price = 0;
    InstrumentId instrument_id = 0;
    Quantity open_qty = 0;
    Quantity filled_qty = 0;                  // cumulative
    std::uint32_t prev = kInvalidSlot;        // FIFO links within the level
    std::uint32_t next = kInvalidSlot;
    std::uint32_t level_index = kInvalidSlot; // kInvalidSlot unless resting
    Side side = Side::kBuy;
    bool is_open = false;                     // resting on the book
};

// 48 B (no padding) is what DESIGN.md/BENCHMARK.md memory figures assume.
static_assert(sizeof(OrderRecord) == 48,
              "OrderRecord must stay 48 bytes; see the memory layout section of DESIGN.md");
static_assert(alignof(OrderRecord) == 8, "OrderRecord should need no more than 8-byte alignment");
static_assert(std::is_nothrow_move_constructible_v<std::unique_ptr<OrderRecord[]>>,
              "std::unique_ptr<OrderRecord[]> must be nothrow move constructible");

static_assert(kMaxOrderCapacity < kInvalidSlot, "a real slot index must never equal kInvalidSlot");

// Fixed-capacity, chunked, append-only. Allocates only in the constructor;
// chunks never move, so slot references stay valid.
class OrderPool {
public:
    static constexpr std::size_t kChunkSize = 1u << 20;

    OrderPool() noexcept = default; // capacity 0

    // May throw bad_alloc. Last chunk holds only the remainder.
    explicit OrderPool(std::uint32_t capacity) {
        std::size_t remaining = capacity;
        chunks_.reserve((remaining + kChunkSize - 1) / kChunkSize);
        while (remaining > 0) {
            std::size_t n = remaining < kChunkSize ? remaining : kChunkSize;
            chunks_.push_back(std::make_unique<OrderRecord[]>(n));
            remaining -= n;
        }
        capacity_ = capacity;
    }

    // Next slot, default-initialized; kInvalidSlot when full.
    std::uint32_t try_allocate() noexcept {
        if (size_ >= capacity_) return kInvalidSlot;
        std::uint32_t idx = size_++;
        (*this)[idx] = OrderRecord{};
        return idx;
    }

    OrderRecord& operator[](std::uint32_t idx) noexcept {
        return chunks_[idx / kChunkSize][idx % kChunkSize];
    }
    const OrderRecord& operator[](std::uint32_t idx) const noexcept {
        return chunks_[idx / kChunkSize][idx % kChunkSize];
    }

    std::uint32_t size() const noexcept { return size_; }
    std::uint32_t capacity() const noexcept { return capacity_; }
    bool full() const noexcept { return size_ >= capacity_; }

private:
    std::vector<std::unique_ptr<OrderRecord[]>> chunks_;
    std::uint32_t size_ = 0;
    std::uint32_t capacity_ = 0;
};

} // namespace xmatch::detail
