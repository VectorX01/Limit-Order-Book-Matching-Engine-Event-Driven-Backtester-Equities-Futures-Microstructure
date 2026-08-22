// SPDX-License-Identifier: MIT
#pragma once
#include <cassert>
#include <cstdint>
#include <vector>

#include "lob/types.hpp"

namespace lob {

using OrderRef = std::uint32_t;                 // index into OrderPool, not a pointer
inline constexpr OrderRef kNullRef = 0xFFFFFFFFu;

// ---------------------------------------------------------------------------
// A resting order. Deliberately laid out to fit in a single cache line and to
// carry its own intrusive FIFO links, so a cancel is an O(1) pointer splice
// with no container lookup and no allocation.
// ---------------------------------------------------------------------------
struct alignas(64) Order {
    OrderId  id        {kInvalidOrderId};
    Qty      qty_open  {0};      // remaining quantity
    Qty      qty_orig  {0};      // original quantity (for fill-ratio stats)
    Ts       ts_entry  {0};      // engine timestamp when it gained its queue position
    SeqNum   seq       {0};      // tie-break for equal timestamps -> total order
    Price    price     {kInvalidPrice};
    ClientId client    {0};
    OrderRef next      {kNullRef};
    OrderRef prev      {kNullRef};
    Side     side      {Side::Buy};
    TIF      tif       {TIF::GTC};
    bool     resting   {false};  // currently linked into a price level

    [[nodiscard]] Qty filled() const noexcept { return qty_orig - qty_open; }
};

static_assert(sizeof(Order) == 64, "Order should occupy exactly one cache line");

// ---------------------------------------------------------------------------
// Slab allocator with an intrusive free list. Orders are never individually
// new'd/deleted on the hot path; recycling a slot is two stores. Handing out
// 32-bit refs instead of pointers keeps the links half the size and survives
// reallocation of the backing storage.
// ---------------------------------------------------------------------------
class OrderPool {
public:
    explicit OrderPool(std::size_t reserve = 1u << 16) {
        slots_.reserve(reserve);
    }

    [[nodiscard]] OrderRef acquire() {
        if (free_head_ != kNullRef) {
            const OrderRef r = free_head_;
            free_head_ = slots_[r].next;
            slots_[r] = Order{};          // reset to a clean state
            ++live_;
            return r;
        }
        slots_.emplace_back();
        ++live_;
        return static_cast<OrderRef>(slots_.size() - 1);
    }

    void release(OrderRef r) noexcept {
        assert(r < slots_.size());
        slots_[r].resting = false;
        slots_[r].id      = kInvalidOrderId;
        slots_[r].next    = free_head_;
        free_head_        = r;
        --live_;
    }

    [[nodiscard]] Order&       operator[](OrderRef r)       noexcept { return slots_[r]; }
    [[nodiscard]] const Order& operator[](OrderRef r) const noexcept { return slots_[r]; }

    [[nodiscard]] std::size_t live() const noexcept { return live_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.capacity(); }

    void reset() noexcept {
        slots_.clear();
        free_head_ = kNullRef;
        live_ = 0;
    }

private:
    std::vector<Order> slots_;
    OrderRef    free_head_{kNullRef};
    std::size_t live_{0};
};

}  // namespace lob
