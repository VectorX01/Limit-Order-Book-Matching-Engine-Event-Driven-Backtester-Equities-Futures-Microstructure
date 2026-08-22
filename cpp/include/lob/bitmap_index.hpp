// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>

namespace lob {

// ---------------------------------------------------------------------------
// Three-level hierarchical bitmap over a dense index space of 64^3 = 262,144
// slots. Each slot maps to one price tick in the book's price band.
//
//   L0: 4096 words, bit i of word w  -> slot w*64 + i is occupied
//   L1:   64 words, bit i of word w  -> L0 word w*64 + i is non-zero
//   L2:    1 word,  bit i            -> L1 word i is non-zero
//
// set / clear / find_max / find_min are all O(3) word operations -- constant
// time, no data-dependent loops. This is the standard trick for keeping
// best-bid/best-ask lookup O(1) when a price level empties out, instead of
// linearly scanning the price array (which degrades badly on sparse books) or
// paying log n for a std::map (which is what most toy order books do).
//
// Memory: 4096*8 + 64*8 + 8 = ~33 KB per side. Both sides fit in L2 cache.
// ---------------------------------------------------------------------------
class BitmapIndex {
public:
    static constexpr std::size_t kWordBits = 64;
    static constexpr std::size_t kL0Words  = 4096;                 // 262144 / 64
    static constexpr std::size_t kL1Words  = kL0Words / kWordBits; // 64
    static constexpr std::size_t kCapacity = kL0Words * kWordBits; // 262144

    BitmapIndex() noexcept { clear_all(); }

    void clear_all() noexcept {
        std::memset(l0_.data(), 0, sizeof(std::uint64_t) * kL0Words);
        std::memset(l1_.data(), 0, sizeof(std::uint64_t) * kL1Words);
        l2_ = 0;
        count_ = 0;
    }

    [[nodiscard]] static constexpr bool in_range(std::int64_t slot) noexcept {
        return slot >= 0 && slot < static_cast<std::int64_t>(kCapacity);
    }

    [[nodiscard]] bool test(std::size_t slot) const noexcept {
        assert(slot < kCapacity);
        return (l0_[slot >> 6] >> (slot & 63)) & 1ULL;
    }

    void set(std::size_t slot) noexcept {
        assert(slot < kCapacity);
        const std::size_t w0 = slot >> 6;
        const std::uint64_t bit = 1ULL << (slot & 63);
        if (l0_[w0] & bit) return;          // already set
        l0_[w0] |= bit;
        const std::size_t w1 = w0 >> 6;
        l1_[w1] |= 1ULL << (w0 & 63);
        l2_     |= 1ULL << (w1 & 63);
        ++count_;
    }

    void clear(std::size_t slot) noexcept {
        assert(slot < kCapacity);
        const std::size_t w0 = slot >> 6;
        const std::uint64_t bit = 1ULL << (slot & 63);
        if (!(l0_[w0] & bit)) return;       // already clear
        l0_[w0] &= ~bit;
        --count_;
        if (l0_[w0]) return;                // L0 word still non-empty, summaries stand
        const std::size_t w1 = w0 >> 6;
        l1_[w1] &= ~(1ULL << (w0 & 63));
        if (l1_[w1]) return;
        l2_ &= ~(1ULL << (w1 & 63));
    }

    [[nodiscard]] bool empty() const noexcept { return l2_ == 0; }
    [[nodiscard]] std::size_t count() const noexcept { return count_; }

    // Highest occupied slot, or kNone if empty. O(1).
    static constexpr std::size_t kNone = ~std::size_t{0};

    [[nodiscard]] std::size_t find_max() const noexcept {
        if (l2_ == 0) return kNone;
        const std::size_t w1 = 63 - static_cast<std::size_t>(std::countl_zero(l2_));
        const std::size_t w0 = (w1 << 6) +
            (63 - static_cast<std::size_t>(std::countl_zero(l1_[w1])));
        return (w0 << 6) + (63 - static_cast<std::size_t>(std::countl_zero(l0_[w0])));
    }

    // Lowest occupied slot, or kNone if empty. O(1).
    [[nodiscard]] std::size_t find_min() const noexcept {
        if (l2_ == 0) return kNone;
        const std::size_t w1 = static_cast<std::size_t>(std::countr_zero(l2_));
        const std::size_t w0 = (w1 << 6) +
            static_cast<std::size_t>(std::countr_zero(l1_[w1]));
        return (w0 << 6) + static_cast<std::size_t>(std::countr_zero(l0_[w0]));
    }

    // Next occupied slot strictly below `slot` (walking down the book), or kNone.
    // Used to iterate price levels for depth snapshots. Worst case O(kL0Words/64)
    // but in practice a couple of word probes because books are dense near the top.
    [[nodiscard]] std::size_t prev_below(std::size_t slot) const noexcept {
        if (slot == 0) return kNone;
        std::size_t w0 = (slot - 1) >> 6;
        const unsigned b = static_cast<unsigned>((slot - 1) & 63);
        std::uint64_t masked = l0_[w0] & mask_lo_incl(b);
        if (masked) return (w0 << 6) + (63 - static_cast<std::size_t>(std::countl_zero(masked)));
        // Climb: find a previous non-empty L0 word using the L1/L2 summaries.
        // One pass suffices -- the summaries answer the question directly, so
        // every branch below returns.
        if (w0 > 0) {
            std::size_t w1 = w0 >> 6;
            const unsigned wb = static_cast<unsigned>(w0 & 63);
            std::uint64_t m1 = (wb == 0) ? 0 : (l1_[w1] & mask_lo_excl(wb));
            if (m1) {
                const std::size_t nw0 = (w1 << 6) +
                    (63 - static_cast<std::size_t>(std::countl_zero(m1)));
                return (nw0 << 6) + (63 - static_cast<std::size_t>(std::countl_zero(l0_[nw0])));
            }
            if (w1 == 0) return kNone;
            std::uint64_t m2 = l2_ & mask_lo_excl(static_cast<unsigned>(w1 & 63));
            if (!m2) return kNone;
            const std::size_t nw1 = 63 - static_cast<std::size_t>(std::countl_zero(m2));
            const std::size_t nw0 = (nw1 << 6) +
                (63 - static_cast<std::size_t>(std::countl_zero(l1_[nw1])));
            return (nw0 << 6) + (63 - static_cast<std::size_t>(std::countl_zero(l0_[nw0])));
        }
        return kNone;
    }

    // Next occupied slot strictly above `slot`, or kNone.
    [[nodiscard]] std::size_t next_above(std::size_t slot) const noexcept {
        if (slot + 1 >= kCapacity) return kNone;
        std::size_t w0 = (slot + 1) >> 6;
        const unsigned b = static_cast<unsigned>((slot + 1) & 63);
        std::uint64_t masked = l0_[w0] & mask_hi_incl(b);
        if (masked) return (w0 << 6) + static_cast<std::size_t>(std::countr_zero(masked));
        std::size_t w1 = w0 >> 6;
        const unsigned wb = static_cast<unsigned>(w0 & 63);
        std::uint64_t m1 = (wb == 63) ? 0 : (l1_[w1] & mask_hi_excl(wb));
        if (m1) {
            const std::size_t nw0 = (w1 << 6) + static_cast<std::size_t>(std::countr_zero(m1));
            return (nw0 << 6) + static_cast<std::size_t>(std::countr_zero(l0_[nw0]));
        }
        if (w1 == 63) return kNone;
        std::uint64_t m2 = l2_ & mask_hi_excl(static_cast<unsigned>(w1 & 63));
        if (!m2) return kNone;
        const std::size_t nw1 = static_cast<std::size_t>(std::countr_zero(m2));
        const std::size_t nw0 = (nw1 << 6) + static_cast<std::size_t>(std::countr_zero(l1_[nw1]));
        return (nw0 << 6) + static_cast<std::size_t>(std::countr_zero(l0_[nw0]));
    }

private:
    // bits [0..b] inclusive
    static constexpr std::uint64_t mask_lo_incl(unsigned b) noexcept {
        return (b == 63) ? ~0ULL : ((1ULL << (b + 1)) - 1);
    }
    // bits [0..b) exclusive
    static constexpr std::uint64_t mask_lo_excl(unsigned b) noexcept {
        return (b == 0) ? 0ULL : ((1ULL << b) - 1);
    }
    // bits [b..63] inclusive
    static constexpr std::uint64_t mask_hi_incl(unsigned b) noexcept { return ~0ULL << b; }
    // bits (b..63] exclusive
    static constexpr std::uint64_t mask_hi_excl(unsigned b) noexcept {
        return (b == 63) ? 0ULL : (~0ULL << (b + 1));
    }

    alignas(64) std::array<std::uint64_t, kL0Words> l0_{};
    alignas(64) std::array<std::uint64_t, kL1Words> l1_{};
    std::uint64_t l2_{0};
    std::size_t   count_{0};
};

}  // namespace lob
