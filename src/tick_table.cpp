#include "engine/tick_table.hpp"

// No runtime code: compile-time checks on the tick schedule.

namespace xmatch::detail {
namespace {

// Ascending brackets, positive ticks, open-ended last bracket.
constexpr bool schedule_is_well_formed() {
    for (std::size_t i = 0; i < kTickBracketCount; ++i) {
        if (kTickSchedule[i].tick <= 0) return false;
        if (i > 0 && kTickSchedule[i].upper_exclusive <= kTickSchedule[i - 1].upper_exclusive) {
            return false;
        }
    }
    return kTickSchedule[kTickBracketCount - 1].upper_exclusive ==
           std::numeric_limits<Price>::max();
}

// Each bracket's lower edge is on its own tick (else a segment starts off-tick).
constexpr bool bracket_edges_are_tick_aligned() {
    for (std::size_t i = 1; i < kTickBracketCount; ++i) {
        const Price edge = kTickSchedule[i - 1].upper_exclusive;
        if (edge % kTickSchedule[i].tick != 0) return false;
    }
    return true;
}

static_assert(kTickBracketCount >= 1, "the tick schedule must have a bracket");
static_assert(schedule_is_well_formed(),
              "kTickSchedule must be ascending, positively ticked, and open-ended at the top");
static_assert(bracket_edges_are_tick_aligned(),
              "each tick bracket must begin on a multiple of its own tick");

// Spot checks of the documented ladder.
static_assert(tick_size(1) == 100);
static_assert(tick_size(199900) == 100);
static_assert(tick_size(200000) == 200);
static_assert(tick_size(499800) == 200);
static_assert(tick_size(500000) == 500);
static_assert(tick_size(999500) == 500);
static_assert(tick_size(1000000) == 1000);

static_assert(is_tick_aligned(251000));
static_assert(!is_tick_aligned(251100));
static_assert(!is_tick_aligned(0));
static_assert(!is_tick_aligned(-100));

static_assert(ceil_to_tick(251001) == 251200);
static_assert(ceil_to_tick(251000) == 251000);
static_assert(floor_to_tick(251199) == 251000);
static_assert(floor_to_tick(251000) == 251000);

// Band limits and ladder sizes.
static_assert(band_limits(250000, 1000).lo == 225000);   // 25.00 +/- 10%
static_assert(band_limits(250000, 1000).hi == 275000);
static_assert(band_limits(250000, 10000).lo == 100);     // +/-100%: floored at 1, then ceiled
static_assert(price_level_count(225000, 275000) == 251);  // one regime, tick 0.02
static_assert(price_level_count(180000, 220000) == 301);  // 200 at 0.01 + 101 at 0.02
static_assert(price_level_count(100, 1000000) == 4500);   // all four regimes
static_assert(price_level_count(250000, 250000) == 1);    // band_bps = 0
// Regression: this count once wrapped in uint32.
static_assert(price_level_count(band_limits(2147484148000, 10000).lo,
                                band_limits(2147484148000, 10000).hi) == 4294971796ull);

} // namespace
} // namespace xmatch::detail
