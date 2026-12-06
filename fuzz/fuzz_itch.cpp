// arbitrary bytes into the ITCH framing decoder and FeedBooks, the
// per-symbol book builder. a feed handler reads whatever the wire delivers,
// so nothing here may crash or trip a sanitizer, every book must validate
// afterwards, and the map and vector storages, fed the same messages, must
// end up with the same books and the same counters.

#include "lob/itch.hpp"
#include "lob/itch_books.hpp"
#include "lob/order_book.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>

namespace {

using namespace lob;

[[noreturn]] void fail(const char* what, unsigned locate)
{
    std::fprintf(stderr, "fuzz_itch: %s (stock locate %u)\n", what, locate);
    std::abort();
}

template <Side S, typename Book>
std::vector<LevelView> depth(const Book& book)
{
    std::vector<LevelView> out;
    book.template for_each_level<S>([&](const LevelView& l) { out.push_back(l); });
    return out;
}

bool same_levels(const std::vector<LevelView>& a, const std::vector<LevelView>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].price != b[i].price || a[i].quantity != b[i].quantity || a[i].orders != b[i].orders) return false;
    return true;
}

bool same_stats(const itch::FeedStats& a, const itch::FeedStats& b)
{
    return a.adds == b.adds && a.executions == b.executions && a.cancels == b.cancels && a.deletes == b.deletes &&
           a.replaces == b.replaces && a.unknown_refs == b.unknown_refs && a.rejected == b.rejected &&
           a.zero_refs == b.zero_refs && a.duplicate_refs == b.duplicate_refs;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::span<const std::uint8_t> wire{ data, size };

    itch::FeedBooks<OrderBook>       by_map{ 64 };
    itch::FeedBooks<VectorOrderBook> by_vector{ 64 };
    itch::parse(wire, by_map);
    itch::parse(wire, by_vector);

    if (by_map.live_orders() != by_vector.live_orders()) fail("live order counts differ between storages", 0);
    if (!same_stats(by_map.stats(), by_vector.stats())) fail("feed counters differ between storages", 0);

    std::size_t books = 0;
    by_map.for_each_book([&](std::uint16_t locate, const OrderBook& book) {
        ++books;
        if (!book.validate()) fail("a map book failed validate()", locate);
        const VectorOrderBook* other = by_vector.find_book(locate);
        if (other == nullptr) fail("a book exists only in the map storage", locate);
        if (!other->validate()) fail("a vector book failed validate()", locate);
        if (book.order_count() != other->order_count()) fail("order counts differ between storages", locate);
        if (!same_levels(depth<Side::Buy>(book), depth<Side::Buy>(*other))) fail("bids differ between storages", locate);
        if (!same_levels(depth<Side::Sell>(book), depth<Side::Sell>(*other))) fail("asks differ between storages", locate);
    });
    by_vector.for_each_book([&](std::uint16_t, const VectorOrderBook&) { --books; });
    if (books != 0) fail("the storages built different sets of books", 0);
    return 0;
}
