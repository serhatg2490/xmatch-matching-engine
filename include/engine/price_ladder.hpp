#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "xmatch/matching_engine_api.hpp"
#include "engine/tick_table.hpp"

namespace xmatch::detail {

// Tick-aligned price in the band <-> dense index, so the book can use flat
// arrays. One segment per tick bracket the band touches (at most 4).
// The kMaxPriceLevels cap keeps every index in uint32.
static_assert(kMaxPriceLevels < UINT32_MAX, "ladder indices must fit in uint32 with room to spare");

class PriceLadder {
public:
    // Throws length_error above kMaxPriceLevels; may throw bad_alloc.
    void build(Price band_lo, Price band_hi);

    // -1 if out of band or off-tick.
    std::int64_t price_to_index(Price price) const noexcept;

    Price index_to_price(std::uint32_t index) const noexcept;

    std::uint32_t size() const noexcept { return total_count_; }

    Price band_lo() const noexcept { return band_lo_; }
    Price band_hi() const noexcept { return band_hi_; }

private:
    // span.lo + k * span.tick sits at first_index + k.
    struct Segment {
        TickSpan span;
        std::uint32_t first_index;
    };

    std::vector<Segment> segments_; // ascending, at most 4
    std::uint32_t total_count_ = 0;
    Price band_lo_ = 0;
    Price band_hi_ = 0;
};

} // namespace xmatch::detail
