#include "engine/price_ladder.hpp"

#include <cstdint>
#include <stdexcept>

#include "engine/tick_table.hpp"

namespace xmatch::detail {

void PriceLadder::build(Price band_lo, Price band_hi) {
    // configure() already rejects this; re-check so uint32 indices can't wrap.
    if (price_level_count(band_lo, band_hi) > kMaxPriceLevels) {
        throw std::length_error("PriceLadder: band spans more than kMaxPriceLevels levels");
    }

    std::vector<Segment> segments;
    segments.reserve(kTickBracketCount);

    // Same tick_span_at() walk as price_level_count(), so the two agree.
    std::uint64_t next_index = 0;
    for (Price cur = band_lo; cur <= band_hi;) {
        const TickSpan span = tick_span_at(cur, band_hi);
        // <= kMaxPriceLevels, fits uint32.
        segments.push_back(Segment{span, static_cast<std::uint32_t>(next_index)});
        next_index += span.count;
        cur = span.hi + span.tick;
    }
    // Commit after all allocation (strong guarantee).
    segments_.swap(segments);
    total_count_ = static_cast<std::uint32_t>(next_index);
    band_lo_ = band_lo;
    band_hi_ = band_hi;
}

std::int64_t PriceLadder::price_to_index(Price price) const noexcept {
    if (price < band_lo_ || price > band_hi_) return -1;
    for (const Segment& seg : segments_) {
        if (price >= seg.span.lo && price <= seg.span.hi) {
            Price rem = price - seg.span.lo;
            if (rem % seg.span.tick != 0) return -1;
            return static_cast<std::int64_t>(seg.first_index + rem / seg.span.tick);
        }
    }
    return -1;
}

Price PriceLadder::index_to_price(std::uint32_t index) const noexcept {
    for (const Segment& seg : segments_) {
        if (index >= seg.first_index && index < seg.first_index + seg.span.count) {
            return seg.span.lo + static_cast<Price>(index - seg.first_index) * seg.span.tick;
        }
    }
    return 0;
}

} // namespace xmatch::detail
