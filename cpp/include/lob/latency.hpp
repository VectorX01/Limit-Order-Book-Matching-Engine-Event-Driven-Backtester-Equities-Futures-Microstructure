// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

namespace lob {

// ---------------------------------------------------------------------------
// Fixed-bucket latency histogram, HdrHistogram-style: exact for the first 1024
// nanoseconds, then log-linear with 128 sub-buckets per octave out to ~34s.
// Recording is a shift, a couple of ALU ops and one increment -- ~2ns, so the
// measurement itself does not distort the numbers it reports.
//
// Deliberately NOT a vector of samples: storing 50M timestamps would blow the
// cache and turn the benchmark into a memory-bandwidth test.
// ---------------------------------------------------------------------------
class LatencyHistogram {
public:
    static constexpr int kSubBits   = 7;                 // 128 buckets per octave
    static constexpr int kSubCount  = 1 << kSubBits;
    static constexpr int kOctaves   = 36;
    static constexpr std::size_t kBuckets = kSubCount * kOctaves;

    LatencyHistogram() : counts_(kBuckets, 0) {}

    void record(std::uint64_t ns) noexcept {
        ++total_;
        sum_ += ns;
        if (ns > max_) max_ = ns;
        counts_[bucket_of(ns)]++;
    }

    void reset() noexcept {
        std::fill(counts_.begin(), counts_.end(), 0);
        total_ = 0; sum_ = 0; max_ = 0;
    }

    [[nodiscard]] std::uint64_t count() const noexcept { return total_; }
    [[nodiscard]] std::uint64_t max() const noexcept { return max_; }
    [[nodiscard]] double mean() const noexcept {
        return total_ ? static_cast<double>(sum_) / static_cast<double>(total_) : 0.0;
    }

    // Value at the given quantile in [0,1], in nanoseconds.
    [[nodiscard]] std::uint64_t percentile(double q) const noexcept {
        if (total_ == 0) return 0;
        const std::uint64_t target =
            static_cast<std::uint64_t>(q * static_cast<double>(total_) + 0.5);
        std::uint64_t cum = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            cum += counts_[i];
            if (cum >= target && counts_[i]) return bucket_upper(i);
        }
        return max_;
    }

    void merge(const LatencyHistogram& other) noexcept {
        for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += other.counts_[i];
        total_ += other.total_;
        sum_   += other.sum_;
        max_    = std::max(max_, other.max_);
    }

private:
    static std::size_t bucket_of(std::uint64_t ns) noexcept {
        if (ns < static_cast<std::uint64_t>(kSubCount)) return static_cast<std::size_t>(ns);
        const int msb = 63 - __builtin_clzll(ns);
        const int octave = msb - kSubBits + 1;
        const std::size_t sub =
            static_cast<std::size_t>((ns >> (octave)) & (kSubCount - 1));
        const std::size_t idx = static_cast<std::size_t>(octave) * kSubCount + sub;
        return std::min(idx, kBuckets - 1);
    }

    static std::uint64_t bucket_upper(std::size_t idx) noexcept {
        if (idx < static_cast<std::size_t>(kSubCount)) return idx;
        const std::size_t octave = idx / kSubCount;
        const std::size_t sub    = idx % kSubCount;
        return ((static_cast<std::uint64_t>(sub) + 1) << octave) - 1;
    }

    std::vector<std::uint64_t> counts_;
    std::uint64_t total_{0}, sum_{0}, max_{0};
};

// Monotonic nanosecond clock. steady_clock on Apple silicon reads the
// virtual counter (CNTVCT_EL0) directly, so this is ~20ns with no syscall.
[[nodiscard]] inline std::uint64_t now_ns() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace lob
