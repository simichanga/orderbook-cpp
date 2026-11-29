// walks a gateway through the basic order types and prints the book after
// each step. not a test (see tests/), just something to read.

#include "lob/gateway.hpp"
#include "lob/meta.hpp"

#include <print>
#include <vector>

using namespace lob;

namespace {

template <typename Book>
void print_book(const Book& book)
{
    std::println("  {:<6} {:>8} {:>8} {:>6}", "", "price", "qty", "orders");
    // asks are printed worst-first so the spread sits in the middle
    std::vector<LevelView> asks;
    book.template for_each_level<Side::Sell>([&](const LevelView& l) { asks.push_back(l); });
    for (auto it = asks.rbegin(); it != asks.rend(); ++it)
        std::println("  {:<6} {:>8} {:>8} {:>6}", "ask", it->price, it->quantity, it->orders);
    std::println("  ------ -------- -------- ------");
    book.template for_each_level<Side::Buy>([](const LevelView& l) {
        std::println("  {:<6} {:>8} {:>8} {:>6}", "bid", l.price, l.quantity, l.orders);
    });
    std::println();
}

void print_fill(const Trade& t)
{
    std::println("  fill {} @ {} ({} aggressor)", t.quantity, t.price, meta::enum_name(t.aggressor));
}

void print_result(const SubmitResult& r)
{
    std::println("  -> {}, filled {}, {}\n", meta::enum_name(r.status), r.filled_quantity,
                 r.resting_handle ? "remainder rests" : "nothing rests");
}

const char* outcome(bool cancelled) { return cancelled ? "cancelled" : "rejected"; }

} // namespace

int main()
{
    OrderGateway<OrderLimits> gw{ OrderLimits{ .max_quantity = 1'000 } };

    const auto b1 = gw.submit({ .side = Side::Buy, .price = 99, .quantity = 10 });
    gw.submit({ .side = Side::Buy, .price = 99, .quantity = 5 });
    gw.submit({ .side = Side::Buy, .price = 98, .quantity = 8 });
    const auto a1 = gw.submit({ .side = Side::Sell, .price = 101, .quantity = 12 });
    gw.submit({ .side = Side::Sell, .price = 102, .quantity = 3 });
    gw.submit({ .side = Side::Sell, .price = 101, .quantity = 6 });

    std::println("initial book");
    print_book(gw.book());

    std::println("sell 12 @ 99 (crosses; takes the 10 then 2 of the 5, FIFO)");
    print_result(gw.submit({ .side = Side::Sell, .price = 99, .quantity = 12 }, print_fill));
    print_book(gw.book());

    std::println("cancel first bid (already filled, handle is stale) -> {}", outcome(gw.cancel(*b1.resting_handle)));
    std::println("cancel first ask -> {}", outcome(gw.cancel(*a1.resting_handle)));
    std::println("cancel first ask again -> {}\n", outcome(gw.cancel(*a1.resting_handle)));
    print_book(gw.book());

    std::println("FOK buy 20 @ 102 (only 9 available, killed, book untouched)");
    print_result(gw.submit({ .tif = TimeInForce::FOK, .side = Side::Buy, .price = 102, .quantity = 20 }));

    std::println("IOC buy 7 @ 101 (6 fill, 1 is dropped)");
    print_result(gw.submit({ .tif = TimeInForce::IOC, .side = Side::Buy, .price = 101, .quantity = 7 }, print_fill));

    std::println("market sell 50 (sweeps all bids, rest dropped)");
    print_result(gw.submit({ .type = OrderType::Market, .side = Side::Sell, .quantity = 50 }, print_fill));

    std::println("buy 5000 @ 100 (over the 1000 size limit)");
    print_result(gw.submit({ .side = Side::Buy, .price = 100, .quantity = 5'000 }));

    std::println("final book");
    print_book(gw.book());
    std::println("requests sequenced: {}", gw.sequencer().next());
}
