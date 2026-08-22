// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <random>
#include <set>

#include "lob/bitmap_index.hpp"

using lob::BitmapIndex;

TEST(BitmapIndex, EmptyOnConstruction) {
    BitmapIndex b;
    EXPECT_TRUE(b.empty());
    EXPECT_EQ(b.count(), 0u);
    EXPECT_EQ(b.find_min(), BitmapIndex::kNone);
    EXPECT_EQ(b.find_max(), BitmapIndex::kNone);
}

TEST(BitmapIndex, SetClearRoundTrip) {
    BitmapIndex b;
    b.set(0);
    b.set(BitmapIndex::kCapacity - 1);
    b.set(12345);
    EXPECT_EQ(b.count(), 3u);
    EXPECT_EQ(b.find_min(), 0u);
    EXPECT_EQ(b.find_max(), BitmapIndex::kCapacity - 1);
    EXPECT_TRUE(b.test(12345));

    b.clear(0);
    EXPECT_EQ(b.find_min(), 12345u);
    b.clear(BitmapIndex::kCapacity - 1);
    EXPECT_EQ(b.find_max(), 12345u);
    b.clear(12345);
    EXPECT_TRUE(b.empty());
}

TEST(BitmapIndex, IdempotentSetAndClear) {
    BitmapIndex b;
    b.set(77); b.set(77); b.set(77);
    EXPECT_EQ(b.count(), 1u);
    b.clear(77); b.clear(77);
    EXPECT_EQ(b.count(), 0u);
    EXPECT_TRUE(b.empty());
}

// Every word boundary is a chance to get the hierarchical summaries wrong.
TEST(BitmapIndex, WordBoundaries) {
    for (std::size_t base : {std::size_t{63}, std::size_t{64}, std::size_t{65},
                             std::size_t{4095}, std::size_t{4096}, std::size_t{4097},
                             std::size_t{262143}}) {
        BitmapIndex b;
        b.set(base);
        EXPECT_EQ(b.find_min(), base) << "base=" << base;
        EXPECT_EQ(b.find_max(), base) << "base=" << base;
        b.clear(base);
        EXPECT_TRUE(b.empty()) << "base=" << base;
    }
}

TEST(BitmapIndex, NextAboveAndPrevBelow) {
    BitmapIndex b;
    const std::vector<std::size_t> slots = {5, 63, 64, 200, 4095, 4096, 100000, 262143};
    for (auto s : slots) b.set(s);

    // Walk up.
    std::vector<std::size_t> up;
    for (std::size_t s = b.find_min(); s != BitmapIndex::kNone; s = b.next_above(s))
        up.push_back(s);
    EXPECT_EQ(up, slots);

    // Walk down.
    std::vector<std::size_t> down;
    for (std::size_t s = b.find_max(); s != BitmapIndex::kNone; s = b.prev_below(s))
        down.push_back(s);
    std::vector<std::size_t> expect_down(slots.rbegin(), slots.rend());
    EXPECT_EQ(down, expect_down);
}

TEST(BitmapIndex, NavigationOffTheEnds) {
    BitmapIndex b;
    b.set(10);
    EXPECT_EQ(b.next_above(10), BitmapIndex::kNone);
    EXPECT_EQ(b.prev_below(10), BitmapIndex::kNone);
    EXPECT_EQ(b.next_above(BitmapIndex::kCapacity - 1), BitmapIndex::kNone);
    EXPECT_EQ(b.prev_below(0), BitmapIndex::kNone);
    EXPECT_EQ(b.next_above(0), 10u);
    EXPECT_EQ(b.prev_below(BitmapIndex::kCapacity - 1), 10u);
}

// The reference implementation is a std::set. Randomised differential testing
// is the only practical way to be confident about three levels of bit tricks.
TEST(BitmapIndex, DifferentialAgainstStdSet) {
    BitmapIndex b;
    std::set<std::size_t> ref;
    std::mt19937_64 rng(20240501);
    std::uniform_int_distribution<std::size_t> slot(0, BitmapIndex::kCapacity - 1);

    for (int step = 0; step < 200000; ++step) {
        const std::size_t s = slot(rng);
        if (rng() & 1) { b.set(s); ref.insert(s); }
        else           { b.clear(s); ref.erase(s); }

        if ((step & 0x3FF) != 0) continue;   // full comparison is O(n); sample it

        ASSERT_EQ(b.count(), ref.size()) << "step " << step;
        ASSERT_EQ(b.empty(), ref.empty()) << "step " << step;
        if (ref.empty()) {
            ASSERT_EQ(b.find_min(), BitmapIndex::kNone);
            ASSERT_EQ(b.find_max(), BitmapIndex::kNone);
            continue;
        }
        ASSERT_EQ(b.find_min(), *ref.begin()) << "step " << step;
        ASSERT_EQ(b.find_max(), *ref.rbegin()) << "step " << step;

        // Spot-check navigation against std::set::upper_bound / lower_bound.
        for (int k = 0; k < 8; ++k) {
            const std::size_t q = slot(rng);
            auto up = ref.upper_bound(q);
            const std::size_t want_up = (up == ref.end()) ? BitmapIndex::kNone : *up;
            ASSERT_EQ(b.next_above(q), want_up) << "step " << step << " q=" << q;

            auto lo = ref.lower_bound(q);
            const std::size_t want_down =
                (lo == ref.begin()) ? BitmapIndex::kNone : *std::prev(lo);
            ASSERT_EQ(b.prev_below(q), want_down) << "step " << step << " q=" << q;
        }
    }
}

TEST(BitmapIndex, DenseFillAndDrain) {
    BitmapIndex b;
    for (std::size_t i = 0; i < 5000; ++i) b.set(i);
    EXPECT_EQ(b.count(), 5000u);
    EXPECT_EQ(b.find_min(), 0u);
    EXPECT_EQ(b.find_max(), 4999u);
    for (std::size_t i = 0; i < 5000; ++i) {
        EXPECT_EQ(b.find_min(), i);
        b.clear(i);
    }
    EXPECT_TRUE(b.empty());
}
