#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "xmatch/matching_engine_api.hpp"

namespace xmatch::detail {

// Tick schedule, integer price units of 1/10000:
//
//   0        <= price <  200000  (20.00) -> tick  100  (0.01)
//   200000   <= price <  500000  (50.00) -> tick  200  (0.02)
//   500000   <= price < 1000000 (100.00) -> tick  500  (0.05)
//   1000000  <= price                    -> tick 1000  (0.10)
//
// Single source of truth: PriceLadder walks the same brackets, so another
// schedule means editing only kTickSchedule. Consistency is static_asserted
// in tick_table.cpp.
struct TickBracket {
    Price upper_exclusive; // covers prices < upper_exclusive
    Price tick;
};

inline constexpr TickBracket kTickSchedule[] = {
    {200000, 100},
    {500000, 200},
    {1000000, 500},
    {std::numeric_limits<Price>::max(), 1000},
};

inline constexpr std::size_t kTickBracketCount =
    sizeof(kTickSchedule) / sizeof(kTickSchedule[0]);

// Tick of the open-ended top bracket.
inline constexpr Price kCoarsestTick = kTickSchedule[kTickBracketCount - 1].tick;

constexpr Price tick_size(Price price) noexcept {
    for (const TickBracket& bracket : kTickSchedule) {
        if (price < bracket.upper_exclusive) return bracket.tick;
    }
    return kCoarsestTick; // unreachable: the last bracket is open-ended
}

// price > 0 and on its bracket's tick.
constexpr bool is_tick_aligned(Price price) noexcept {
    if (price <= 0) return false;
    return price % tick_size(price) == 0;
}

// Round up to a tick.
constexpr Price ceil_to_tick(Price price) noexcept {
    if (price <= 0) return tick_size(0);
    Price step = tick_size(price);
    Price rem = price % step;
    return rem == 0 ? price : price + (step - rem);
}

// Round down to a tick.
constexpr Price floor_to_tick(Price price) noexcept {
    if (price <= 0) return 0;
    Price step = tick_size(price);
    Price rem = price % step;
    return price - rem;
}

// Daily band, both ends tick-aligned and inclusive.
struct BandLimits {
    Price lo;
    Price hi;
};

// reference * (1 +/- bps/10000), rounded inward onto ticks. Requires
// 0 < reference <= INT64_MAX / kMaxBandBps and bps <= kMaxBandBps (no overflow).
constexpr BandLimits band_limits(Price reference_price, std::uint32_t band_bps) noexcept {
    const Price delta = (reference_price * static_cast<Price>(band_bps)) / kBpsPerUnit;
    Price raw_lo = reference_price - delta;
    const Price raw_hi = reference_price + delta;
    if (raw_lo < 1) raw_lo = 1;
    return BandLimits{ceil_to_tick(raw_lo), floor_to_tick(raw_hi)};
}

// The part of a band inside one bracket: lo, lo + tick, ..., hi (inclusive).
struct TickSpan {
    Price lo;
    Price hi;
    Price tick;
    std::uint64_t count; // 64-bit: cannot wrap
};

// Span from tick-aligned `lo` to the end of its bracket or band_hi. Shared by
// PriceLadder::build and price_level_count so validation matches allocation.
constexpr TickSpan tick_span_at(Price lo, Price band_hi) noexcept {
    for (const TickBracket& bracket : kTickSchedule) {
        if (lo < bracket.upper_exclusive) {
            const Price hi = (bracket.upper_exclusive == std::numeric_limits<Price>::max())
                                 ? band_hi
                                 : std::min(band_hi, bracket.upper_exclusive - bracket.tick);
            return TickSpan{lo, hi, bracket.tick,
                            static_cast<std::uint64_t>((hi - lo) / bracket.tick) + 1};
        }
    }
    // unreachable: the last bracket is open-ended
    return TickSpan{lo, band_hi, kCoarsestTick,
                    static_cast<std::uint64_t>((band_hi - lo) / kCoarsestTick) + 1};
}

// Tick-aligned prices in [lo, hi] (ladder size); 64-bit, safe on any band.
constexpr std::uint64_t price_level_count(Price lo, Price hi) noexcept {
    std::uint64_t total = 0;
    for (Price cur = lo; cur <= hi;) {
        const TickSpan span = tick_span_at(cur, hi);
        total += span.count;
        cur = span.hi + span.tick;
    }
    return total;
}

} // namespace xmatch::detail
