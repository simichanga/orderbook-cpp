#pragma once

#include "lob/core.hpp"

#include <cassert>
#include <cstddef>
#include <type_traits>
#include <vector>

namespace lob {

template <typename T>
concept PoolStorable =
    std::is_trivially_copyable_v<T> &&
    std::is_trivially_destructible_v<T>;

// contiguous slab of orders with an intrusive free list (Order::next doubles
// as the free-list link). every slot carries a generation; free() bumps it,
// which is what turns any handle still pointing at the slot stale.
//
// single writer by design: no atomics, no locks. the intended deployment is
// one pool per book per thread.
//
// note: alloc() may grow the vector, so references into the pool must not be
// held across an alloc() call.
class OrderPool
{
    static_assert(PoolStorable<Order>, "Order must stay trivially copyable for the slab");

public:
    void reserve(std::size_t n) { slab_.reserve(n); }

    // places `order` in a free slot and returns the handle for it
    OrderHandle alloc(const Order& order)
    {
        Index idx;
        if (free_head_ != NIL)
        {
            idx        = free_head_;
            Order& s   = slab_[idx.value];
            free_head_ = s.next;
            const Generation g = s.generation; // survives the overwrite
            s            = order;
            s.generation = g;
        }
        else
        {
            assert(slab_.size() < NIL.value && "pool index space exhausted");
            idx = Index{ static_cast<std::uint32_t>(slab_.size()) };
            slab_.push_back(order);
            slab_.back().generation = 0;
        }
        ++live_;
        return { idx.value, slab_[idx.value].generation };
    }

    void free(Index idx) noexcept
    {
        Order& s = slab_[idx.value];
        ++s.generation; // any lingering handle to this slot is now stale
#ifndef NDEBUG
        s.prev      = NIL;
        s.remaining = 0;
#endif
        s.next     = free_head_;
        free_head_ = idx;
        --live_;
    }

    // true if the handle still refers to the order it was issued for
    [[nodiscard]] bool is_live(OrderHandle h) const noexcept
    {
        return h.index < slab_.size() && slab_[h.index].generation == h.generation;
    }

    [[nodiscard]] std::size_t live_count() const noexcept { return live_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return slab_.size(); }

    Order&       operator[](Index i) noexcept { return slab_[i.value]; }
    const Order& operator[](Index i) const noexcept { return slab_[i.value]; }

private:
    std::vector<Order> slab_;
    Index              free_head_{ NIL };
    std::size_t        live_{};
};

} // namespace lob
