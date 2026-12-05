#include "lob/itch.hpp"
#include "lob/itch_books.hpp"
#include "lob/itch_format.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using namespace lob;
using namespace lob::itch;

namespace {

Header hdr(std::uint16_t locate, std::uint64_t ns = 0)
{
    return { .stock_locate = locate, .tracking_number = 0, .timestamp = { ns } };
}

struct Describe
{
    std::vector<std::string> out;
    void operator()(const auto& m) { out.push_back(describe(m)); }
};

struct Reencode
{
    std::vector<std::uint8_t>& out;
    void operator()(const auto& m) { append_framed(out, m); }
};

} // namespace

// bytes typed in by hand from the field table in the spec (section 1.3.1),
// so the decoder is checked against the spec and not against our own encoder
TEST(Itch, DecodesAddOrderFromSpecLayout)
{
    const std::vector<std::uint8_t> wire = {
        0x00, 0x24,                               // length 36
        'A',                                      // message type
        0x00, 0x0D,                               // stock locate 13
        0x00, 0x02,                               // tracking number 2
        0x00, 0x00, 0x1A, 0x2B, 0x3C, 0x4D,       // timestamp
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, // order ref 258
        'B',                                      // buy
        0x00, 0x00, 0x01, 0x2C,                   // 300 shares
        'A', 'A', 'P', 'L', ' ', ' ', ' ', ' ',   // stock
        0x00, 0x19, 0x5A, 0x5C,                   // price 1661532 -> 166.1532
    };

    struct Capture
    {
        std::vector<AddOrder> adds;
        void operator()(const AddOrder& m) { adds.push_back(m); }
    } cap;

    const auto stats = parse(wire, cap);
    EXPECT_EQ(stats.consumed, wire.size());
    EXPECT_EQ(stats.messages, 1u);
    EXPECT_EQ(stats.decoded, 1u);
    ASSERT_EQ(cap.adds.size(), 1u);

    const AddOrder& m = cap.adds[0];
    EXPECT_EQ(m.header.message_type, 'A');
    EXPECT_EQ(m.header.stock_locate, 13);
    EXPECT_EQ(m.header.tracking_number, 2);
    EXPECT_EQ(m.header.timestamp.ns, 0x1A2B3C4Dull);
    EXPECT_EQ(m.order_reference_number, 258u);
    EXPECT_EQ(m.buy_sell_indicator, 'B');
    EXPECT_EQ(m.shares, 300u);
    EXPECT_EQ(trim(m.stock), "AAPL");
    EXPECT_EQ(m.price.raw, 1'661'532u);
}

TEST(Itch, RoundTripsEveryMessageType)
{
    std::vector<std::uint8_t> wire;
    append_framed(wire, SystemEvent{ .header = hdr(0, 1), .event_code = 'Q' });
    append_framed(wire, StockDirectory{ .header = hdr(7, 2), .stock = make_stock("MSFT"), .round_lot_size = 100 });
    append_framed(wire, AddOrder{ .header = hdr(7, 3), .order_reference_number = 1, .buy_sell_indicator = 'S',
                                  .shares = 50, .stock = make_stock("MSFT"), .price = { 1'000'000 } });
    append_framed(wire, AddOrderMpid{ .header = hdr(7, 4), .order_reference_number = 2, .buy_sell_indicator = 'B',
                                      .shares = 10, .stock = make_stock("MSFT"), .price = { 990'000 },
                                      .attribution = { 'G', 'S', 'C', 'O' } });
    append_framed(wire, OrderExecuted{ .header = hdr(7, 5), .order_reference_number = 1, .executed_shares = 5, .match_number = 77 });
    append_framed(wire, OrderExecutedWithPrice{ .header = hdr(7, 6), .order_reference_number = 1, .executed_shares = 5,
                                                .match_number = 78, .printable = 'Y', .execution_price = { 1'000'100 } });
    append_framed(wire, OrderCancel{ .header = hdr(7, 7), .order_reference_number = 1, .cancelled_shares = 3 });
    append_framed(wire, OrderReplace{ .header = hdr(7, 8), .original_order_reference_number = 2,
                                      .new_order_reference_number = 3, .shares = 20, .price = { 995'000 } });
    append_framed(wire, OrderDelete{ .header = hdr(7, 9), .order_reference_number = 3 });
    append_framed(wire, TradeMessage{ .header = hdr(7, 10), .order_reference_number = 0, .buy_sell_indicator = 'B',
                                      .shares = 1, .stock = make_stock("MSFT"), .price = { 1'000'000 }, .match_number = 79 });

    // decode everything and print it back; describe() covers every field
    Describe got;
    const auto stats = parse(wire, got);
    EXPECT_EQ(stats.consumed, wire.size());
    EXPECT_EQ(stats.messages, 10u);
    EXPECT_EQ(stats.decoded, 10u);
    EXPECT_EQ(stats.malformed, 0u);
    ASSERT_EQ(got.out.size(), 10u);

    EXPECT_NE(got.out[2].find("AddOrder"), std::string::npos);
    EXPECT_NE(got.out[2].find("100.0000"), std::string::npos);
    EXPECT_NE(got.out[2].find("\"MSFT\""), std::string::npos);
    EXPECT_NE(got.out[7].find("99.5000"), std::string::npos);
#if LOB_HAS_REFLECTION
    EXPECT_NE(got.out[4].find("executed_shares=5"), std::string::npos) << got.out[4];
#endif

    // re-encode what came back and it must be byte-identical
    std::vector<std::uint8_t> again;
    Reencode re{ again };
    parse(wire, re);
    EXPECT_EQ(again, wire);
}

TEST(Itch, SkipsUnknownAndUnwantedMessages)
{
    std::vector<std::uint8_t> wire = { 0x00, 0x03, 'Z', 1, 2 }; // unknown type
    append_framed(wire, OrderDelete{ .header = hdr(1), .order_reference_number = 9 });
    append_framed(wire, OrderCancel{ .header = hdr(1), .order_reference_number = 9 });

    struct OnlyDeletes
    {
        int n = 0;
        void operator()(const OrderDelete&) { ++n; }
    } h;
    const auto stats = parse(wire, h);
    EXPECT_EQ(stats.messages, 3u);
    EXPECT_EQ(stats.decoded, 1u);
    EXPECT_EQ(h.n, 1);
}

TEST(Itch, StopsAtPartialMessage)
{
    std::vector<std::uint8_t> wire;
    append_framed(wire, OrderDelete{ .header = hdr(1), .order_reference_number = 1 });
    const std::size_t one = wire.size();
    append_framed(wire, OrderDelete{ .header = hdr(1), .order_reference_number = 2 });
    wire.resize(wire.size() - 3);

    struct Count
    {
        int n = 0;
        void operator()(const OrderDelete&) { ++n; }
    } h;
    const auto stats = parse(wire, h);
    EXPECT_EQ(stats.consumed, one);
    EXPECT_EQ(h.n, 1);
}

TEST(Itch, CountsTruncatedKnownMessagesAsMalformed)
{
    // claims to be an AddOrder but is only 12 bytes long
    std::vector<std::uint8_t> wire = { 0x00, 0x0C, 'A', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    struct Adds
    {
        int n = 0;
        void operator()(const AddOrder&) { ++n; }
    } h;
    const auto stats = parse(wire, h);
    EXPECT_EQ(stats.malformed, 1u);
    EXPECT_EQ(h.n, 0);
}

TEST(FeedBooks, AppliesOrderLifecycle)
{
    std::vector<std::uint8_t> wire;
    append_framed(wire, StockDirectory{ .header = hdr(5), .stock = make_stock("XYZ") });
    append_framed(wire, AddOrder{ .header = hdr(5), .order_reference_number = 1, .buy_sell_indicator = 'B',
                                  .shares = 100, .stock = make_stock("XYZ"), .price = { 100'0000 } });
    append_framed(wire, AddOrder{ .header = hdr(5), .order_reference_number = 2, .buy_sell_indicator = 'B',
                                  .shares = 200, .stock = make_stock("XYZ"), .price = { 100'0000 } });
    append_framed(wire, AddOrderMpid{ .header = hdr(5), .order_reference_number = 3, .buy_sell_indicator = 'S',
                                      .shares = 50, .stock = make_stock("XYZ"), .price = { 101'0000 } });
    append_framed(wire, OrderExecuted{ .header = hdr(5), .order_reference_number = 1, .executed_shares = 100 });
    append_framed(wire, OrderCancel{ .header = hdr(5), .order_reference_number = 2, .cancelled_shares = 50 });
    append_framed(wire, OrderReplace{ .header = hdr(5), .original_order_reference_number = 3,
                                      .new_order_reference_number = 4, .shares = 70, .price = { 100'5000 } });
    append_framed(wire, OrderExecutedWithPrice{ .header = hdr(5), .order_reference_number = 4, .executed_shares = 20 });
    append_framed(wire, OrderDelete{ .header = hdr(5), .order_reference_number = 999 }); // never seen

    FeedBooks<> feed;
    parse(wire, feed);

    EXPECT_EQ(feed.symbol(5), "XYZ");
    EXPECT_EQ(feed.locate_of("XYZ"), 5);
    const OrderBook* book = feed.find_book(5);
    ASSERT_NE(book, nullptr);
    EXPECT_TRUE(book->validate());

    ASSERT_TRUE(book->best_bid());
    EXPECT_EQ(book->best_bid()->price, 100'0000);
    EXPECT_EQ(book->best_bid()->quantity, 150u); // ref 1 fully executed, ref 2 cut to 150
    EXPECT_EQ(book->best_bid()->orders, 1u);

    ASSERT_TRUE(book->best_ask());
    EXPECT_EQ(book->best_ask()->price, 100'5000); // ref 3 replaced by ref 4
    EXPECT_EQ(book->best_ask()->quantity, 50u);

    EXPECT_EQ(feed.live_orders(), 2u);
    EXPECT_EQ(feed.stats().adds, 3u);
    EXPECT_EQ(feed.stats().executions, 2u);
    EXPECT_EQ(feed.stats().replaces, 1u);
    EXPECT_EQ(feed.stats().unknown_refs, 1u);
}

// a corrupt or replayed feed must not leave unreachable orders in a book
TEST(FeedBooks, RefusesZeroAndDuplicateRefs)
{
    std::vector<std::uint8_t> wire;
    append_framed(wire, AddOrder{ .header = hdr(5), .order_reference_number = 0, .buy_sell_indicator = 'B',
                                  .shares = 100, .stock = make_stock("XYZ"), .price = { 100'0000 } });
    append_framed(wire, AddOrder{ .header = hdr(5), .order_reference_number = 7, .buy_sell_indicator = 'B',
                                  .shares = 100, .stock = make_stock("XYZ"), .price = { 100'0000 } });
    append_framed(wire, AddOrder{ .header = hdr(5), .order_reference_number = 7, .buy_sell_indicator = 'S',
                                  .shares = 30, .stock = make_stock("XYZ"), .price = { 101'0000 } });
    append_framed(wire, OrderDelete{ .header = hdr(5), .order_reference_number = 0 });

    FeedBooks<> feed;
    parse(wire, feed);

    EXPECT_EQ(feed.stats().adds, 3u);
    EXPECT_EQ(feed.stats().zero_refs, 1u);
    EXPECT_EQ(feed.stats().duplicate_refs, 1u);
    EXPECT_EQ(feed.stats().unknown_refs, 1u); // the delete of ref 0
    EXPECT_EQ(feed.live_orders(), 1u);

    const OrderBook* book = feed.find_book(5);
    ASSERT_NE(book, nullptr);
    EXPECT_TRUE(book->validate());
    EXPECT_EQ(book->order_count(), 1u);
    EXPECT_FALSE(book->best_bid()); // the first ref 7 left when its duplicate arrived
    ASSERT_TRUE(book->best_ask());
    EXPECT_EQ(book->best_ask()->quantity, 30u);
}
