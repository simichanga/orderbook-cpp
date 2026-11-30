#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace lob {

// bounded single-producer / single-consumer ring buffer, lock-free and
// wait-free on both ends: try_push and try_pop finish in a bounded number of
// steps whatever the other thread is doing.
//
// how it works
//   head_ and tail_ are monotonically increasing counters (64-bit, so they
//   never wrap in practice); the slot is counter & (Capacity - 1). only the
//   consumer stores head_, only the producer stores tail_.
//
//   producer: construct the element in slot tail, then tail_.store(release).
//   consumer: tail_.load(acquire), then read the slot.
//   the release/acquire pair is what makes the constructed element visible
//   to the consumer before it sees the new tail.
//
//   the same pair runs the other way for freeing slots: the consumer
//   destroys the element, then head_.store(release); the producer's
//   head_.load(acquire) guarantees that destruction happened-before it
//   constructs a new element in that slot.
//
//   each side also keeps a plain (non-atomic) cached copy of the other
//   side's counter and only reloads the atomic when the cache says
//   full/empty. in steady state that keeps each thread reading its own cache
//   line and not the other side's.
//
// Padded = false packs the counters next to each other, so producer and
// consumer write to the same cache line (false sharing). it exists only so
// the benchmark can measure what the padding buys.
template <typename T, std::size_t Capacity, bool Padded = true>
    requires(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0 && std::is_nothrow_destructible_v<T>)
class SpscQueue
{
    // 64 on x86-64 and most ARM cores. not using
    // std::hardware_destructive_interference_size because GCC warns that its
    // value can differ between translation units built with different -mtune.
    static constexpr std::size_t kCacheLine = 64;
    static constexpr std::size_t kAlign     = Padded ? kCacheLine : alignof(std::atomic<std::size_t>);
    static constexpr std::size_t kMask      = Capacity - 1;

    struct Slot
    {
        alignas(T) std::byte storage[sizeof(T)];
    };

public:
    SpscQueue() : slots_{ std::make_unique<Slot[]>(Capacity) } {}

    SpscQueue(const SpscQueue&)            = delete("a queue has exactly one producer and one consumer; copying would break that");
    SpscQueue& operator=(const SpscQueue&) = delete("a queue has exactly one producer and one consumer; copying would break that");

    ~SpscQueue()
    {
        // single-threaded by now; destroy whatever was never popped
        for (std::size_t i = head_.load(std::memory_order_relaxed),
                         e = tail_.load(std::memory_order_relaxed);
             i != e; ++i)
            std::destroy_at(slot(i));
    }

    static constexpr std::size_t capacity() noexcept { return Capacity; }

    // ---- producer ---------------------------------------------------------

    template <typename... Args>
        requires std::is_constructible_v<T, Args...>
    bool try_emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    {
        const std::size_t tail = tail_.load(std::memory_order_relaxed); // we are the only writer
        if (tail - head_cache_ == Capacity)
        {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ == Capacity) return false;
        }
        std::construct_at(raw(tail), std::forward<Args>(args)...);
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    bool try_push(const T& v) noexcept(std::is_nothrow_copy_constructible_v<T>) { return try_emplace(v); }
    bool try_push(T&& v) noexcept(std::is_nothrow_move_constructible_v<T>) { return try_emplace(std::move(v)); }

    // ---- consumer ---------------------------------------------------------

    // pointer to the oldest element, or nullptr if empty. valid until pop().
    [[nodiscard]] T* front() noexcept
    {
        const std::size_t head = head_.load(std::memory_order_relaxed); // we are the only writer
        if (head == tail_cache_)
        {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return nullptr;
        }
        return slot(head);
    }

    // drops the element front() returned. precondition: front() != nullptr
    void pop() noexcept
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        std::destroy_at(slot(head));
        head_.store(head + 1, std::memory_order_release);
    }

    [[nodiscard]] std::optional<T> try_pop() noexcept(std::is_nothrow_move_constructible_v<T>)
    {
        T* p = front();
        if (!p) return std::nullopt;
        std::optional<T> out{ std::move(*p) };
        pop();
        return out;
    }

    // calls f on every element available, oldest first, and frees them all
    // with a single head store at the end: one release store per batch
    // instead of one per element, so the producer sees the head cache line
    // change far less often. returns how many it took.
    // f must not throw.
    template <typename F>
    std::size_t consume_all(F&& f)
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        // like front(): only go to the producer's cache line when our copy
        // of tail says there is nothing left
        if (head == tail_cache_) tail_cache_ = tail_.load(std::memory_order_acquire);
        const std::size_t n = tail_cache_ - head;
        for (std::size_t i = head; i != tail_cache_; ++i)
        {
            T* p = slot(i);
            f(*p);
            std::destroy_at(p);
        }
        if (n) head_.store(tail_cache_, std::memory_order_release);
        return n;
    }

    // ---- either side ------------------------------------------------------

    // a snapshot; may be stale by the time the caller looks at it
    [[nodiscard]] std::size_t size_approx() const noexcept
    {
        const std::size_t head = head_.load(std::memory_order_acquire);
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        return tail >= head ? tail - head : 0;
    }

private:
    // consumer-owned
    alignas(kAlign) std::atomic<std::size_t> head_{ 0 };
    alignas(kAlign) std::size_t tail_cache_{ 0 };
    // producer-owned
    alignas(kAlign) std::atomic<std::size_t> tail_{ 0 };
    alignas(kAlign) std::size_t head_cache_{ 0 };

    std::unique_ptr<Slot[]> slots_;

    // storage for slot i, for constructing into (no object there yet)
    T* raw(std::size_t i) const noexcept
    {
        return reinterpret_cast<T*>(slots_[i & kMask].storage);
    }

    // the live object in slot i
    T* slot(std::size_t i) const noexcept { return std::launder(raw(i)); }
};

} // namespace lob
