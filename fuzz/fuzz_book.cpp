// command-stream fuzzer for the order book. the input decodes into submits,
// cancels, reduces, modifies and guessed handles; the same stream runs
// against each level storage and against the reference book in
// tests/reference_book.hpp, and any difference in status, fills, depth or
// validate() is a crash.
//
// guessed handles matter because handles come off the wire
// (OrderHandle::from_bits): a client can send any 64 bits, and the book has
// to refuse every handle it did not issue without changing anything.

#include "reference_book.hpp"

#include "lob/order_book.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace lob;
using namespace lob::test;

// reads fields off the input. reading past the end yields 0, so every input
// is some command stream
class Input
{
public:
    Input(const std::uint8_t* data, std::size_t size) noexcept : p_{ data }, end_{ data + size } {}

    [[nodiscard]] bool done() const noexcept { return p_ == end_; }

    std::uint8_t byte() noexcept { return p_ == end_ ? std::uint8_t{ 0 } : *p_++; }

    std::uint16_t u16() noexcept
    {
        const std::uint16_t lo = byte(); // two statements: the order of the
        const std::uint16_t hi = byte(); // reads must not be unspecified
        return static_cast<std::uint16_t>(lo | hi << 8);
    }

private:
    const std::uint8_t* p_;
    const std::uint8_t* end_;
};

[[noreturn]] void fail(const char* book, std::size_t command, const char* what)
{
    std::fprintf(stderr, "fuzz_book: %s book, command %zu: %s\n", book, command, what);
    std::abort();
}

struct TradeLog
{
    std::vector<Trade> trades;
    void operator()(const Trade& t) { trades.push_back(t); }
};

template <Side S, typename Book>
std::vector<LevelView> depth(const Book& book)
{
    std::vector<LevelView> out;
    book.template for_each_level<S>([&](const LevelView& l) { out.push_back(l); });
    return out;
}

template <typename Book>
class Run
{
public:
    Run(const char* name, Book book) : name_{ name }, book_{ std::move(book) } {}

    void operator()(Input in)
    {
        while (!in.done() && command_ < kMaxCommands)
        {
            step(in);
            if (++command_ % 32 == 0) compare_state();
        }
        compare_state();
    }

private:
    // keeps each input fast; the reference book is linear in everything
    static constexpr std::size_t kMaxCommands = 2048;

    const char*   name_;
    Book          book_;
    ReferenceBook ref_;
    std::size_t   command_ = 0;

    std::unordered_map<Id, OrderHandle>   handle_of_;
    std::unordered_map<std::uint64_t, Id> id_of_; // handle bits -> id, for every handle ever issued
    std::vector<Id>                       issued_;
    Id                                    next_id_ = 1;

    void check(bool ok, const char* what) const
    {
        if (!ok) fail(name_, command_, what);
    }

    // most prices sit in a narrow band so orders cross; some go anywhere in
    // the tick book's band [1, 1000]
    static Price price(Input& in)
    {
        const std::uint8_t b = in.byte();
        if ((b & 0x80) != 0) return 1 + static_cast<Price>(in.u16() % 1000);
        return 90 + static_cast<Price>(b % 21);
    }

    Id pick(Input& in) { return issued_[in.u16() % issued_.size()]; }

    void step(Input& in)
    {
        const unsigned op = in.byte() % 16u;
        if (issued_.empty() || op < 7) return submit(in);
        if (op < 10) return cancel(in);
        if (op < 12) return reduce(in);
        if (op < 14) return modify(in);
        guessed(in);
    }

    void submit(Input& in)
    {
        const std::uint8_t flags = in.byte();
        const unsigned     tif   = flags >> 3 & 0x03u;
        const OrderRequest req{
            .type     = (flags & 0x07) == 0 ? OrderType::Market : OrderType::Limit,
            .tif      = tif == 1 ? TimeInForce::IOC : tif == 2 ? TimeInForce::FOK : TimeInForce::GTC,
            .side     = (flags & 0x20) != 0 ? Side::Buy : Side::Sell,
            .price    = price(in),
            .quantity = static_cast<Quantity>(in.byte() % 32),
        };

        TradeLog   log;
        const auto got    = book_.submit(req, log);
        const Id   new_id = next_id_;
        const auto want   = ref_.submit(req, new_id);
        if (got.resting_handle) remember(*got.resting_handle);
        compare(got, log, want, new_id);
    }

    void cancel(Input& in)
    {
        const Id id = pick(in);
        check(book_.cancel(handle_of_.at(id)) == ref_.cancel(id), "cancel result differs");
    }

    void reduce(Input& in)
    {
        const Id       id = pick(in);
        const Quantity by = static_cast<Quantity>(in.byte() % 40);
        check(book_.reduce(handle_of_.at(id), by) == ref_.reduce(id, by), "reduce result differs");
    }

    void modify(Input& in)
    {
        const Id           id  = pick(in);
        const OrderHandle  h   = handle_of_.at(id);
        const std::uint8_t how = in.byte();
        // half the time keep the price, so in-place size changes get covered
        const Price    p = (how & 1) != 0 ? book_.find(h).value_or(OrderView{}).price : price(in);
        const Quantity q = static_cast<Quantity>(in.byte() % 40);

        TradeLog   log;
        const auto got    = book_.modify(h, p, q, log);
        const Id   new_id = next_id_;
        const auto want   = ref_.modify(id, p, q, new_id);
        if (got.resting_handle && *got.resting_handle != h) remember(*got.resting_handle);
        compare(got, log, want, new_id);
    }

    // a real handle with its generation moved by -2..+2, and sometimes a
    // different slot index altogether
    void guessed(Input& in)
    {
        const OrderHandle  real  = handle_of_.at(pick(in));
        const std::uint8_t how   = in.byte();
        const std::uint32_t index = (how & 0x80) != 0 ? std::uint32_t{ in.u16() } : real.index;
        const OrderHandle  guess{ index, real.generation + static_cast<Generation>(how % 5) - 2u };

        if (const auto it = id_of_.find(guess.bits()); it != id_of_.end())
        {
            // a handle the book really issued, live or dead: a legal request
            if ((how & 0x40) != 0)
                check(book_.cancel(guess) == ref_.cancel(it->second), "cancel of an issued handle differs");
            else
                check(book_.reduce(guess, 1) == ref_.reduce(it->second, 1), "reduce of an issued handle differs");
            return;
        }

        // never issued: every entry point must refuse it and change nothing
        check(!book_.find(guess), "find() accepted a handle never issued");
        check(!book_.cancel(guess), "cancel() accepted a handle never issued");
        check(!book_.reduce(guess, 1), "reduce() accepted a handle never issued");
        check(book_.modify(guess, 100, 1).status == SubmitStatus::RejectedUnknownOrder,
              "modify() accepted a handle never issued");
    }

    void remember(OrderHandle h)
    {
        const Id id      = next_id_++;
        handle_of_[id]   = h;
        id_of_[h.bits()] = id;
        issued_.push_back(id);
    }

    void compare(const SubmitResult& got, const TradeLog& log, const Outcome& want, Id new_id) const
    {
        check(got.status == want.status, "status differs");
        check(got.filled_quantity == want.filled, "filled quantity differs");
        check(got.resting_handle.has_value() == want.rested.has_value(), "resting differs");
        if (want.rested && *want.rested != new_id)
        {
            // an in-place modify keeps the order's handle
            const auto it = handle_of_.find(*want.rested);
            check(it != handle_of_.end() && it->second == *got.resting_handle, "resting handle differs");
        }

        std::vector<Fill> fills;
        for (const Trade& t : log.trades)
        {
            const OrderHandle resting = t.aggressor == Side::Buy ? t.sell_order : t.buy_order;
            const auto        it      = id_of_.find(resting.bits());
            check(it != id_of_.end(), "a fill names a handle that was never issued");
            fills.push_back({ it->second, t.price, t.quantity, t.aggressor });
        }
        check(fills == want.fills, "fills differ");
    }

    void compare_state() const
    {
        check(book_.validate(), "validate() failed");
        check(book_.order_count() == ref_.size(), "order count differs");
        check(same_depth(depth<Side::Buy>(book_), ref_.depth(Side::Buy)), "bid depth differs");
        check(same_depth(depth<Side::Sell>(book_), ref_.depth(Side::Sell)), "ask depth differs");
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    Run{ "map", OrderBook{} }(Input{ data, size });
    Run{ "vector", VectorOrderBook{} }(Input{ data, size });
    Run{ "tick", TickOrderBook{ BookConfig{ .min_price = 1, .max_price = 1'000 } } }(Input{ data, size });
    return 0;
}
