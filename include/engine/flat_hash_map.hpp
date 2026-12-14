#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <vector>
#include <cassert>

namespace xmatch::detail {

// Linear-probing map, uint64 key -> uint32 value. Insert/find only (ids are
// never forgotten), grow-only. Keys are splitmix64-mixed so sequential ids
// don't cluster. See DESIGN.md.
class FlatHashMap {
public:
    static constexpr std::uint32_t kEmpty = 0xFFFFFFFFu;

    FlatHashMap() { rehash(1u << 4); }

    // No-op at or below current capacity.
    void reserve(std::size_t n) {
        std::size_t cap = capacity_for(n);
        if (cap > capacity_) rehash(cap);
    }

    // nullptr if absent.
    std::uint32_t* find(std::uint64_t key) noexcept {
        std::size_t idx = mix(key) & mask_;
        for (;;) {
            Slot& s = slots_[idx];
            if (!s.occupied) return nullptr;
            if (s.key == key) return &s.value;
            idx = (idx + 1) & mask_;
        }
    }

    const std::uint32_t* find(std::uint64_t key) const noexcept {
        return const_cast<FlatHashMap*>(this)->find(key);
    }

    bool contains(std::uint64_t key) const noexcept { return find(key) != nullptr; }

    // Overwrites an existing key's value (same-id replace).
    void assign_existing(std::uint64_t key, std::uint32_t value) noexcept {
        std::uint32_t* v = find(key);
        assert(v && "assign_existing called on absent key");
        *v = value;
    }

    // May double the table (bad_alloc). Not for the hot path. Key must be new.
    void insert(std::uint64_t key, std::uint32_t value) {
        if (!has_room_for(1)) rehash(capacity_ << 1);
        place(key, value);
    }

    // Hot path: never allocates. Requires has_room_for(1) and a new key.
    void insert_no_grow(std::uint64_t key, std::uint32_t value) noexcept {
        assert(has_room_for(1) && "insert_no_grow on a FlatHashMap at its load limit");
        place(key, value);
    }

    // n more entries fit under kMaxLoadFactor.
    bool has_room_for(std::size_t n) const noexcept {
        return size_ + n <= static_cast<std::size_t>(static_cast<double>(capacity_) * kMaxLoadFactor);
    }

    std::size_t size() const noexcept { return size_; }

private:
    struct Slot {
        std::uint64_t key = 0;
        std::uint32_t value = kEmpty;
        bool occupied = false;
    };

    static constexpr double kMaxLoadFactor = 0.7;

    // Smallest power of two holding n entries (probing masks with capacity - 1).
    static std::size_t capacity_for(std::size_t n) {
        std::size_t needed = static_cast<std::size_t>(static_cast<double>(n) / kMaxLoadFactor) + 1;
        return std::bit_ceil(needed);
    }

    static std::uint64_t mix(std::uint64_t x) noexcept {
        // splitmix64 finalizer
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    }

    void rehash(std::size_t new_capacity) {
        assert(std::has_single_bit(new_capacity) && "FlatHashMap capacity must be a power of two");
        // Too small is a caller bug: assert in debug, clamp in release.
        assert(new_capacity >= capacity_for(size_) && "FlatHashMap never shrinks below what its entries need");
        new_capacity = std::max(new_capacity, capacity_for(size_));
        // Allocate first: bad_alloc leaves the map intact.
        std::vector<Slot> old(new_capacity, Slot{});
        std::swap(slots_, old);
        capacity_ = new_capacity;
        mask_ = capacity_ - 1;
        size_ = 0;
        // place(), not insert(): no nested rehash, nothing throws from here.
        for (Slot& s : old) {
            if (s.occupied) place(s.key, s.value);
        }
    }

    // Stores in the first free slot; caller guarantees room.
    void place(std::uint64_t key, std::uint32_t value) noexcept {
        std::size_t idx = mix(key) & mask_;
        for (;;) {
            Slot& s = slots_[idx];
            if (!s.occupied) {
                s.occupied = true;
                s.key = key;
                s.value = value;
                ++size_;
                return;
            }
            assert(s.key != key && "duplicate insert into FlatHashMap");
            idx = (idx + 1) & mask_;
        }
    }

    std::vector<Slot> slots_;
    std::size_t capacity_ = 0;
    std::size_t mask_ = 0;
    std::size_t size_ = 0;
};

} // namespace xmatch::detail
