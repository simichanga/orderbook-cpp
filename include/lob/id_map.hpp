#pragma once

// IdMap<V>: an open-addressing hash map from a nonzero 64-bit id to V.
//
// built for the ITCH replay, where every add inserts an order reference and
// every delete or final execution erases one, tens of millions of times a
// day. std::unordered_map allocates a node per insert and chases a pointer
// per lookup; this keeps keys and values inline in one array, probes
// linearly (adjacent slots, usually the same cache line), and erases with
// backward shifting, so there are no tombstones and probe chains stay short
// however long it runs.
//
// key 0 marks an empty slot and cannot be stored: find(0) and erase(0) miss
// and insert_or_assign(0, v) is refused, in every build mode, so a zero id
// from a feed can't alias an empty slot. V must be trivially copyable. load
// factor is kept at or below 1/2.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace lob {

template <typename V>
    requires std::is_trivially_copyable_v<V>
class IdMap
{
public:
    using Key = std::uint64_t;

    explicit IdMap(std::size_t expected = 16) { rehash(capacity_for(expected)); }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool        empty() const noexcept { return size_ == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

    [[nodiscard]] V* find(Key k) noexcept
    {
        if (k == 0) [[unlikely]] return nullptr;
        for (std::size_t i = home(k);; i = (i + 1) & mask_)
        {
            if (slots_[i].key == k) return &slots_[i].value;
            if (slots_[i].key == 0) return nullptr;
        }
    }

    // inserts or overwrites; returns true if the key was new. key 0 is
    // refused (returns false, nothing stored)
    bool insert_or_assign(Key k, const V& v)
    {
        if (k == 0) [[unlikely]] return false;
        if ((size_ + 1) * 2 > slots_.size()) rehash(slots_.size() * 2);
        for (std::size_t i = home(k);; i = (i + 1) & mask_)
        {
            if (slots_[i].key == k)
            {
                slots_[i].value = v;
                return false;
            }
            if (slots_[i].key == 0)
            {
                slots_[i] = { k, v };
                ++size_;
                return true;
            }
        }
    }

    bool erase(Key k) noexcept
    {
        if (k == 0) [[unlikely]] return false;
        std::size_t i = home(k);
        while (slots_[i].key != k)
        {
            if (slots_[i].key == 0) return false;
            i = (i + 1) & mask_;
        }
        // backward shift: pull later entries of the probe chain into the hole
        // when the hole lies between their home slot and where they sit now
        for (std::size_t j = (i + 1) & mask_; slots_[j].key != 0; j = (j + 1) & mask_)
        {
            const std::size_t h = home(slots_[j].key);
            if (((j - h) & mask_) >= ((j - i) & mask_))
            {
                slots_[i] = slots_[j];
                i         = j;
            }
        }
        slots_[i].key = 0;
        --size_;
        return true;
    }

private:
    struct Slot
    {
        Key key{};
        V   value{};
    };

    std::vector<Slot> slots_;
    std::size_t       mask_{};
    unsigned          shift_{};
    std::size_t       size_{};

    static std::size_t capacity_for(std::size_t n) { return std::bit_ceil(n < 8 ? std::size_t{ 16 } : n * 2); }

    // fibonacci hashing: multiply by 2^64/phi and keep the top bits
    [[nodiscard]] std::size_t home(Key k) const noexcept
    {
        return static_cast<std::size_t>((k * 0x9E37'79B9'7F4A'7C15ull) >> shift_);
    }

    void rehash(std::size_t cap)
    {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(cap, Slot{});
        mask_  = cap - 1;
        shift_ = 64u - static_cast<unsigned>(std::countr_zero(cap));
        size_  = 0;
        for (const Slot& s : old)
            if (s.key != 0) insert_or_assign(s.key, s.value);
    }
};

} // namespace lob
