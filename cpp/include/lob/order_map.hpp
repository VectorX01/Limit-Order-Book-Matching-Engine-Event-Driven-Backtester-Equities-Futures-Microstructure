// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <vector>

#include "lob/order.hpp"
#include "lob/types.hpp"

namespace lob {

// ---------------------------------------------------------------------------
// Open-addressing hash map from OrderId -> OrderRef, with linear probing and
// backward-shift deletion (no tombstones, so probe chains stay short under a
// heavy add/cancel churn -- which is exactly what an order book sees; real
// venues run 90%+ cancel rates).
//
// std::unordered_map would cost a pointer chase per node plus an allocation
// per insert. This is a flat array of 16-byte entries: one cache miss on a hit.
// ---------------------------------------------------------------------------
class OrderMap {
public:
    explicit OrderMap(std::size_t capacity_pow2 = 1u << 17) {
        std::size_t cap = 1;
        while (cap < capacity_pow2) cap <<= 1;
        buckets_.assign(cap, Entry{});
        mask_ = cap - 1;
    }

    void insert(OrderId id, OrderRef ref) {
        if ((size_ + 1) * 10 >= (mask_ + 1) * 7) grow();   // keep load factor < 0.7
        std::size_t i = slot_of(id);
        while (buckets_[i].occupied) {
            if (buckets_[i].id == id) { buckets_[i].ref = ref; return; }  // overwrite
            i = (i + 1) & mask_;
        }
        buckets_[i] = Entry{id, ref, true};
        ++size_;
    }

    [[nodiscard]] OrderRef find(OrderId id) const noexcept {
        std::size_t i = slot_of(id);
        while (buckets_[i].occupied) {
            if (buckets_[i].id == id) return buckets_[i].ref;
            i = (i + 1) & mask_;
        }
        return kNullRef;
    }

    bool erase(OrderId id) noexcept {
        std::size_t i = slot_of(id);
        while (buckets_[i].occupied) {
            if (buckets_[i].id == id) { erase_at(i); return true; }
            i = (i + 1) & mask_;
        }
        return false;
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    void clear() noexcept {
        std::fill(buckets_.begin(), buckets_.end(), Entry{});
        size_ = 0;
    }

private:
    struct Entry {
        OrderId  id{0};
        OrderRef ref{kNullRef};
        bool     occupied{false};
    };

    // Fibonacci hashing: cheap, and mixes the low bits of sequential order ids
    // (which are the common case) across the whole table.
    [[nodiscard]] std::size_t slot_of(OrderId id) const noexcept {
        return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ULL) >> 32) & mask_;
    }

    void erase_at(std::size_t i) noexcept {
        // Backward-shift deletion: pull forward any entry that probed past `i`.
        std::size_t j = i;
        for (;;) {
            buckets_[j].occupied = false;
            std::size_t k = j;
            for (;;) {
                k = (k + 1) & mask_;
                if (!buckets_[k].occupied) { --size_; return; }
                const std::size_t home = slot_of(buckets_[k].id);
                // Does entry k belong at or before j (cyclically)?
                if (((k - home) & mask_) >= ((k - j) & mask_)) break;
            }
            buckets_[j] = buckets_[k];
            j = k;
        }
    }

    void grow() {
        std::vector<Entry> old = std::move(buckets_);
        buckets_.assign((mask_ + 1) * 2, Entry{});
        mask_ = buckets_.size() - 1;
        size_ = 0;
        for (const auto& e : old) {
            if (e.occupied) insert(e.id, e.ref);
        }
    }

    std::vector<Entry> buckets_;
    std::size_t mask_{0};
    std::size_t size_{0};
};

}  // namespace lob
