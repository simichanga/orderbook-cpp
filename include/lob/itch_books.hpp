#pragma once

// rebuilds per-symbol order books from an ITCH 5.0 stream.
//
// ITCH is the exchange's view after matching, so this does not match
// anything: adds go in with add_resting(), executions and partial cancels
// are reduce(), deletes are cancel(), and a replace is a cancel plus a new
// add (Nasdaq gives the new order a new reference number and it loses
// priority). the book's own matching logic is not involved; what this
// exercises is the bookkeeping side of the engine on real order flow.
//
// order reference -> (symbol, handle) lives in an IdMap (open addressing,
// no allocation per order). replacing std::unordered_map with it took a
// full-day BX replay from 2.9 to 3.5 M msg/s with map levels and from 4.1 to
// 5.0 M msg/s with vector levels (median of 3 runs). it has to be sized for
// the live order count, not the day's total: oversized, every probe misses
// cache and it is slower than the std::unordered_map it replaced.
//
// pass an instance to itch::parse() as the handler.

#include "lob/id_map.hpp"
#include "lob/itch.hpp"
#include "lob/order_book.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lob::itch {

struct FeedStats
{
    std::uint64_t adds{};
    std::uint64_t executions{};
    std::uint64_t cancels{};
    std::uint64_t deletes{};
    std::uint64_t replaces{};
    std::uint64_t unknown_refs{};   // referenced an order we never saw (file started mid-session)
    std::uint64_t rejected{};       // the book refused an add (e.g. outside a tick band)
    std::uint64_t zero_refs{};      // an add with order reference 0, which no order can have
    std::uint64_t duplicate_refs{}; // an add whose reference was already live; the older order is removed
};

template <typename Book = OrderBook>
class FeedBooks
{
public:
    explicit FeedBooks(std::size_t expected_live_orders = 1 << 16)
    {
        orders_ = IdMap<Entry>{ expected_live_orders };
    }

    void operator()(const StockDirectory& m)
    {
        const auto locate = m.header.stock_locate;
        if (symbols_.size() <= locate) symbols_.resize(std::size_t{ locate } + 1);
        symbols_[locate] = std::string{ trim(m.stock) };
    }

    void operator()(const AddOrder& m) { add(m.header.stock_locate, m.order_reference_number, m.buy_sell_indicator, m.shares, m.price); }
    void operator()(const AddOrderMpid& m) { add(m.header.stock_locate, m.order_reference_number, m.buy_sell_indicator, m.shares, m.price); }

    void operator()(const OrderExecuted& m) { execute(m.order_reference_number, m.executed_shares); }
    void operator()(const OrderExecutedWithPrice& m) { execute(m.order_reference_number, m.executed_shares); }

    void operator()(const OrderCancel& m)
    {
        ++stats_.cancels;
        reduce(m.order_reference_number, m.cancelled_shares);
    }

    void operator()(const OrderDelete& m)
    {
        ++stats_.deletes;
        const Entry* e = orders_.find(m.order_reference_number);
        if (!e) { ++stats_.unknown_refs; return; }
        book(e->locate).cancel(e->handle);
        orders_.erase(m.order_reference_number);
    }

    void operator()(const OrderReplace& m)
    {
        ++stats_.replaces;
        const Entry* found = orders_.find(m.original_order_reference_number);
        if (!found) { ++stats_.unknown_refs; return; }
        const Entry e    = *found;
        Book&       b    = book(e.locate);
        const auto  view = b.find(e.handle);
        orders_.erase(m.original_order_reference_number);
        if (!view) return;
        b.cancel(e.handle);
        insert(e.locate, m.new_order_reference_number, view->side, m.shares, m.price);
    }

    // ---- results ----------------------------------------------------------

    [[nodiscard]] const FeedStats& stats() const noexcept { return stats_; }
    [[nodiscard]] std::size_t      live_orders() const noexcept { return orders_.size(); }

    // nullptr if nothing was ever added for this locate
    [[nodiscard]] const Book* find_book(std::uint16_t locate) const noexcept
    {
        return locate < books_.size() ? books_[locate].get() : nullptr;
    }

    [[nodiscard]] std::string_view symbol(std::uint16_t locate) const noexcept
    {
        return locate < symbols_.size() ? std::string_view{ symbols_[locate] } : std::string_view{};
    }

    // locate code for a ticker, or -1
    [[nodiscard]] int locate_of(std::string_view sym) const noexcept
    {
        for (std::size_t i = 0; i < symbols_.size(); ++i)
            if (symbols_[i] == sym) return static_cast<int>(i);
        return -1;
    }

    template <typename F>
    void for_each_book(F&& f) const
    {
        for (std::size_t i = 0; i < books_.size(); ++i)
            if (books_[i]) f(static_cast<std::uint16_t>(i), *books_[i]);
    }

private:
    struct Entry
    {
        std::uint16_t locate;
        OrderHandle   handle;
    };

    std::vector<std::unique_ptr<Book>>        books_;
    std::vector<std::string>                  symbols_;
    IdMap<Entry>                              orders_;
    FeedStats                                 stats_;

    Book& book(std::uint16_t locate)
    {
        if (books_.size() <= locate) books_.resize(std::size_t{ locate } + 1);
        if (!books_[locate]) books_[locate] = std::make_unique<Book>();
        return *books_[locate];
    }

    void add(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares, Price4 price)
    {
        ++stats_.adds;
        insert(locate, ref, side_of(side), shares, price);
    }

    void insert(std::uint16_t locate, std::uint64_t ref, Side side, std::uint32_t shares, Price4 price)
    {
        // a feed we can't trust must not leave orders in a book that no
        // later message can reach. ref 0 can't be stored (IdMap uses it for
        // empty slots), and refs are unique for the day, so a repeat means a
        // corrupt or replayed feed: the newer add wins and the older order
        // leaves its book.
        if (ref == 0)
        {
            ++stats_.zero_refs;
            return;
        }
        if (const Entry* old = orders_.find(ref))
        {
            ++stats_.duplicate_refs;
            book(old->locate).cancel(old->handle);
            orders_.erase(ref);
        }
        if (auto h = book(locate).add_resting(side, price.ticks(), shares))
            orders_.insert_or_assign(ref, Entry{ locate, *h });
        else
            ++stats_.rejected;
    }

    void execute(std::uint64_t ref, std::uint32_t shares)
    {
        ++stats_.executions;
        reduce(ref, shares);
    }

    void reduce(std::uint64_t ref, std::uint32_t shares)
    {
        const Entry* e = orders_.find(ref);
        if (!e) { ++stats_.unknown_refs; return; }
        const auto left = book(e->locate).reduce(e->handle, shares);
        if (!left || *left == 0) orders_.erase(ref);
    }
};

} // namespace lob::itch
