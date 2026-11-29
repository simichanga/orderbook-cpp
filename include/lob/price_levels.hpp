#pragma once

#include "lob/core.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace lob {

// construction parameters for a book. only TickLevels uses the price band,
// since it preallocates one slot per tick.
struct BookConfig
{
    Price       min_price{ 0 };
    Price       max_price{ 0 };
    std::size_t reserve_orders{ 0 };
    std::size_t reserve_levels{ 0 };
};

// one side of the book: the non-empty price levels in priority order (best
// first). OrderBook is written against this concept, so storage is a template
// parameter and every strategy runs the same tests and benchmarks.
//
// a PriceLevel* returned by best/find/get_or_create is only valid until the
// next get_or_create or erase on the same side (VectorLevels moves levels
// around). the book never holds one across those calls.
template <typename L>
concept PriceLevels =
    std::constructible_from<L, const BookConfig&> &&
    requires(L& l, const L& cl, Price p, const PriceLevel& lvl, bool (*visit)(const PriceLevel&)) {
        { cl.accepts(p) } -> std::same_as<bool>;
        { cl.empty() } -> std::same_as<bool>;
        { cl.size() } -> std::same_as<std::size_t>;
        { l.best() } -> std::same_as<PriceLevel*>;
        { cl.best() } -> std::same_as<const PriceLevel*>;
        { l.find(p) } -> std::same_as<PriceLevel*>;
        { l.get_or_create(p) } -> std::same_as<PriceLevel&>;
        l.erase(lvl);
        cl.for_each(visit);
    };

// ---------------------------------------------------------------------------
// MapLevels: std::map keyed by price. no range limit, memory proportional to
// live levels, but each new level is a node allocation and each lookup a
// tree walk through cold memory.
// ---------------------------------------------------------------------------
template <Side S>
class MapLevels
{
    using Compare = std::conditional_t<S == Side::Buy, std::greater<Price>, std::less<Price>>;

public:
    explicit MapLevels(const BookConfig& = {}) {}

    [[nodiscard]] bool        accepts(Price) const noexcept { return true; }
    [[nodiscard]] bool        empty() const noexcept { return levels_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return levels_.size(); }

    [[nodiscard]] auto* best(this auto& self) noexcept
    {
        return self.levels_.empty() ? nullptr : &self.levels_.begin()->second;
    }

    [[nodiscard]] PriceLevel* find(Price p) noexcept
    {
        auto it = levels_.find(p);
        return it == levels_.end() ? nullptr : &it->second;
    }

    PriceLevel& get_or_create(Price p)
    {
        auto [it, inserted] = levels_.try_emplace(p);
        if (inserted) it->second.price = p;
        return it->second;
    }

    void erase(const PriceLevel& level)
    {
        // the best level is by far the most common one to empty, and
        // erase(begin()) skips the search
        if (auto first = levels_.begin(); &first->second == &level)
            levels_.erase(first);
        else
            levels_.erase(level.price);
    }

    // visits levels best-first; stops early if f returns false
    template <typename F>
    void for_each(F&& f) const
    {
        for (const auto& [_, level] : levels_)
            if (!f(level)) return;
    }

private:
    std::map<Price, PriceLevel, Compare> levels_;
};

// ---------------------------------------------------------------------------
// VectorLevels: a sorted std::vector stored worst-to-best, so the best level
// is back(). most activity happens at or near the touch, which is the end of
// the vector: erasing the best level is a pop_back and inserting near the top
// shifts only a few elements. lookups scan a few levels back from the touch
// before falling back to binary search. contiguous, no per-level allocation
// once capacity is reached, no price band.
// ---------------------------------------------------------------------------
template <Side S>
class VectorLevels
{
    static constexpr std::size_t kLinearScan = 8;

public:
    explicit VectorLevels(const BookConfig& cfg = {}) { levels_.reserve(cfg.reserve_levels); }

    [[nodiscard]] bool        accepts(Price) const noexcept { return true; }
    [[nodiscard]] bool        empty() const noexcept { return levels_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return levels_.size(); }

    [[nodiscard]] auto* best(this auto& self) noexcept
    {
        return self.levels_.empty() ? nullptr : &self.levels_.back();
    }

    [[nodiscard]] PriceLevel* find(Price p) noexcept
    {
        const std::size_t i = position(p);
        return i < levels_.size() && levels_[i].price == p ? &levels_[i] : nullptr;
    }

    PriceLevel& get_or_create(Price p)
    {
        const std::size_t i = position(p);
        if (i < levels_.size() && levels_[i].price == p) return levels_[i];
        return *levels_.insert(levels_.begin() + static_cast<std::ptrdiff_t>(i), PriceLevel{ .price = p });
    }

    void erase(const PriceLevel& level)
    {
        if (&level == &levels_.back())
            levels_.pop_back();
        else
            levels_.erase(levels_.begin() + (&level - levels_.data()));
    }

    template <typename F>
    void for_each(F&& f) const
    {
        for (auto it = levels_.rbegin(); it != levels_.rend(); ++it)
            if (!f(*it)) return;
    }

private:
    std::vector<PriceLevel> levels_; // worst ... best

    // index of the first level whose price is p or better than p
    [[nodiscard]] std::size_t position(Price p) const noexcept
    {
        const std::size_t n = levels_.size();
        // near the touch: walk down from the best level
        for (std::size_t k = 0; k < std::min(n, kLinearScan); ++k)
        {
            const std::size_t i = n - 1 - k;
            if (is_better<S>(p, levels_[i].price)) return i + 1;
            if (levels_[i].price == p) return i;
        }
        if (n <= kLinearScan) return 0;
        const auto it = std::lower_bound(
            levels_.begin(), levels_.end() - static_cast<std::ptrdiff_t>(kLinearScan), p,
            [](const PriceLevel& l, Price x) { return is_better<S>(x, l.price); });
        return static_cast<std::size_t>(it - levels_.begin());
    }
};

// ---------------------------------------------------------------------------
// TickLevels: a flat array with one PriceLevel per tick in a fixed band, plus
// a bitmap of occupied ticks. lookup is an index computation; when the best
// level empties, the next one is found by scanning the bitmap 64 ticks at a
// time with countr_zero / countl_zero.
//
// the cost is memory (a PriceLevel per tick per side, used or not) and a hard
// price band; orders outside it are rejected. exchanges enforce price limits
// anyway, so this is a common design in real engines.
// ---------------------------------------------------------------------------
template <Side S>
class TickLevels
{
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

public:
    explicit TickLevels(const BookConfig& cfg)
        : lo_{ cfg.min_price }, hi_{ cfg.max_price }
    {
        if (cfg.max_price < cfg.min_price)
            throw std::invalid_argument("TickLevels: max_price < min_price");

        const auto n = static_cast<std::size_t>(hi_ - lo_) + 1;
        levels_.resize(n);
        for (std::size_t i = 0; i < n; ++i)
            levels_[i].price = lo_ + static_cast<Price>(i);
        bits_.assign((n + 63) / 64, 0);
    }

    [[nodiscard]] bool        accepts(Price p) const noexcept { return p >= lo_ && p <= hi_; }
    [[nodiscard]] bool        empty() const noexcept { return count_ == 0; }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }

    [[nodiscard]] auto* best(this auto& self) noexcept
    {
        return self.count_ ? &self.levels_[self.best_] : nullptr;
    }

    [[nodiscard]] PriceLevel* find(Price p) noexcept
    {
        if (!accepts(p)) return nullptr;
        const std::size_t i = index_of(p);
        return occupied(i) ? &levels_[i] : nullptr;
    }

    PriceLevel& get_or_create(Price p)
    {
        assert(accepts(p));
        const std::size_t i = index_of(p);
        if (!occupied(i))
        {
            bits_[i >> 6] |= std::uint64_t{ 1 } << (i & 63);
            if (count_ == 0 || is_better<S>(p, levels_[best_].price))
                best_ = i;
            ++count_;
        }
        return levels_[i];
    }

    void erase(const PriceLevel& level)
    {
        const std::size_t i = index_of(level.price);
        assert(occupied(i));
        bits_[i >> 6] &= ~(std::uint64_t{ 1 } << (i & 63));
        levels_[i] = PriceLevel{ .price = level.price };
        if (--count_ != 0 && i == best_)
            best_ = next_worse(i);
    }

    template <typename F>
    void for_each(F&& f) const
    {
        if (count_ == 0) return;
        for (std::size_t i = best_; i != npos; i = next_worse(i))
            if (!f(levels_[i])) return;
    }

private:
    Price                      lo_;
    Price                      hi_;
    std::vector<PriceLevel>    levels_;
    std::vector<std::uint64_t> bits_;
    std::size_t                best_{ 0 };
    std::size_t                count_{ 0 };

    [[nodiscard]] std::size_t index_of(Price p) const noexcept
    {
        return static_cast<std::size_t>(p - lo_);
    }

    [[nodiscard]] bool occupied(std::size_t i) const noexcept
    {
        return (bits_[i >> 6] >> (i & 63)) & 1u;
    }

    // first occupied index strictly worse than i (higher for asks, lower for
    // bids), or npos
    [[nodiscard]] std::size_t next_worse(std::size_t i) const noexcept
    {
        if constexpr (S == Side::Sell)
        {
            if (++i >= levels_.size()) return npos;
            std::size_t   w    = i >> 6;
            std::uint64_t word = bits_[w] & (~std::uint64_t{ 0 } << (i & 63));
            while (word == 0)
            {
                if (++w == bits_.size()) return npos;
                word = bits_[w];
            }
            return (w << 6) + static_cast<std::size_t>(std::countr_zero(word));
        }
        else
        {
            if (i == 0) return npos;
            --i;
            std::size_t   w    = i >> 6;
            std::uint64_t word = bits_[w] & (~std::uint64_t{ 0 } >> (63 - (i & 63)));
            while (word == 0)
            {
                if (w == 0) return npos;
                word = bits_[--w];
            }
            return (w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(word));
        }
    }
};

} // namespace lob
