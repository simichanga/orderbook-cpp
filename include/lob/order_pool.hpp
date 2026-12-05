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
// as the free-list link). every slot carries a generation that is bumped on
// both alloc() and free(), so it is odd exactly while the slot holds an order.
// a handle is live only if it names an occupied slot with the same
// generation; a free slot can never match, whatever generation is guessed.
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
            s.generation = g + 1; // even (free) -> odd (live)
        }
        else
        {
            assert(slab_.size() < NIL.value && "pool index space exhausted");
            idx = Index{ static_cast<std::uint32_t>(slab_.size()) };
            slab_.push_back(order);
            slab_.back().generation = 1;
        }
        ++live_;
        return { idx.value, slab_[idx.value].generation };
    }

    void free(Index idx) noexcept
    {
        Order& s = slab_[idx.value];
        assert(occupied(s) && "double free");
        ++s.generation; // odd (live) -> even (free): every handle to this slot is now stale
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
        return h.index < slab_.size() && occupied(slab_[h.index]) && slab_[h.index].generation == h.generation;
    }

    [[nodiscard]] std::size_t live_count() const noexcept { return live_; }

    // O(capacity) recount of occupied slots, independent of live_. for
    // validate(): a double free leaves live_ and the level walk agreeing
    // with each other, and only a scan of the slab notices.
    [[nodiscard]] std::size_t count_occupied() const noexcept
    {
        std::size_t n = 0;
        for (const Order& s : slab_) n += occupied(s);
        return n;
    }

    [[nodiscard]] static constexpr bool occupied(const Order& s) noexcept { return (s.generation & 1u) != 0; }

    [[nodiscard]] std::size_t capacity() const noexcept { return slab_.size(); }

    Order&       operator[](Index i) noexcept { return slab_[i.value]; }
    const Order& operator[](Index i) const noexcept { return slab_[i.value]; }

private:
    std::vector<Order> slab_;
    Index              free_head_{ NIL };
    std::size_t        live_{};
};

} // namespace lob
