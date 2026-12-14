#pragma once

#include <bit>
#include <cstdint>
#include <vector>

namespace xmatch::detail {

// Level occupancy bitmap; relocates the best price with a word-skipping scan.
// O(1 + d/64), d = ticks to the next occupied level (not amortized).
// Keep the `if (w)` guard before countl/countr_zero: it lets the compiler
// emit a bare bsr/tzcnt with no zero test.
class LevelBitset {
public:
    void resize(std::size_t n_bits) {
        words_.assign((n_bits + 63) / 64, 0ULL);
    }

    void set(std::uint32_t bit) noexcept { words_[bit >> 6] |= (1ULL << (bit & 63)); }
    void clear(std::uint32_t bit) noexcept { words_[bit >> 6] &= ~(1ULL << (bit & 63)); }
    bool test(std::uint32_t bit) const noexcept { return (words_[bit >> 6] >> (bit & 63)) & 1ULL; }

    // Highest set bit at index <= start; -1 if none.
    std::int64_t find_highest_le(std::int64_t start) const noexcept {
        if (start < 0) return -1;
        std::int64_t word_idx = start >> 6;
        int bit_idx = static_cast<int>(start & 63);
        std::uint64_t mask = (bit_idx == 63) ? ~0ULL : ((1ULL << (bit_idx + 1)) - 1);
        std::uint64_t w = words_[static_cast<std::size_t>(word_idx)] & mask;
        for (;;) {
            if (w) return word_idx * 64 + (63 - std::countl_zero(w));
            --word_idx;
            if (word_idx < 0) return -1;
            w = words_[static_cast<std::size_t>(word_idx)];
        }
    }

    // Lowest set bit at index >= start; -1 if none.
    std::int64_t find_lowest_ge(std::int64_t start) const noexcept {
        std::int64_t n_words = static_cast<std::int64_t>(words_.size());
        if (start < 0) start = 0;
        std::int64_t word_idx = start >> 6;
        if (word_idx >= n_words) return -1;
        int bit_idx = static_cast<int>(start & 63);
        std::uint64_t mask = (bit_idx == 0) ? ~0ULL : (~0ULL << bit_idx);
        std::uint64_t w = words_[static_cast<std::size_t>(word_idx)] & mask;
        for (;;) {
            if (w) return word_idx * 64 + std::countr_zero(w);
            ++word_idx;
            if (word_idx >= n_words) return -1;
            w = words_[static_cast<std::size_t>(word_idx)];
        }
    }

private:
    std::vector<std::uint64_t> words_;
};

} // namespace xmatch::detail
