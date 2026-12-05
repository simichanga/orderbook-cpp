#include "book_types.hpp"

#include <new>
#include <utility>

using namespace lob;
using namespace lob::test;

template <typename Book>
class OrderBookTest : public ::testing::Test
{
protected:
    Book     book = make_book<Book>();
    TradeLog log;

    void TearDown() override { EXPECT_TRUE(book.validate()); }
};

TYPED_TEST_SUITE(OrderBookTest, BookTypes);

TYPED_TEST(OrderBookTest, EmptyBook)
{
    EXPECT_FALSE(this->book.best_bid());
    EXPECT_FALSE(this->book.best_ask());
    EXPECT_EQ(this->book.order_count(), 0u);
}

TYPED_TEST(OrderBookTest, ZeroQuantityIsRejected)
{
    auto r = this->book.submit(limit(Side::Buy, 100, 0));
    EXPECT_EQ(r.status, SubmitStatus::RejectedZeroQty);
    EXPECT_FALSE(r.resting_handle);
    EXPECT_EQ(this->book.order_count(), 0u);
}

TYPED_TEST(OrderBookTest, NonCrossingOrdersRest)
{
    auto b = this->book.submit(limit(Side::Buy, 99, 10));
    auto a = this->book.submit(limit(Side::Sell, 101, 7));
    ASSERT_TRUE(b && a);
    ASSERT_TRUE(b.resting_handle && a.resting_handle);
    EXPECT_EQ(b.filled_quantity, 0u);

    EXPECT_EQ(this->book.best_bid()->price, 99);
    EXPECT_EQ(this->book.best_bid()->quantity, 10u);
    EXPECT_EQ(this->book.best_ask()->price, 101);
    EXPECT_EQ(this->book.best_ask()->quantity, 7u);
    EXPECT_EQ(this->book.order_count(), 2u);
}

TYPED_TEST(OrderBookTest, LevelsAreSortedBestFirst)
{
    for (Price p : { 97, 99, 98 }) this->book.submit(limit(Side::Buy, p, 1));
    for (Price p : { 103, 101, 102 }) this->book.submit(limit(Side::Sell, p, 1));

    auto bids = depth<Side::Buy>(this->book);
    auto asks = depth<Side::Sell>(this->book);
    ASSERT_EQ(bids.size(), 3u);
    ASSERT_EQ(asks.size(), 3u);
    EXPECT_EQ(bids[0].price, 99);
    EXPECT_EQ(bids[1].price, 98);
    EXPECT_EQ(bids[2].price, 97);
    EXPECT_EQ(asks[0].price, 101);
    EXPECT_EQ(asks[1].price, 102);
    EXPECT_EQ(asks[2].price, 103);
}

TYPED_TEST(OrderBookTest, FillsAtRestingPriceInFifoOrder)
{
    auto first  = this->book.submit(limit(Side::Sell, 100, 5));
    auto second = this->book.submit(limit(Side::Sell, 100, 5));

    auto r = this->book.submit(limit(Side::Buy, 105, 7), this->log);
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    EXPECT_EQ(r.filled_quantity, 7u);
    EXPECT_FALSE(r.resting_handle);

    ASSERT_EQ(this->log.trades.size(), 2u);
    EXPECT_EQ(this->log.trades[0].sell_order, *first.resting_handle);
    EXPECT_EQ(this->log.trades[0].quantity, 5u);
    EXPECT_EQ(this->log.trades[0].price, 100); // resting price, not 105
    EXPECT_EQ(this->log.trades[0].aggressor, Side::Buy);
    EXPECT_EQ(this->log.trades[0].buy_order, OrderHandle{});
    EXPECT_EQ(this->log.trades[1].sell_order, *second.resting_handle);
    EXPECT_EQ(this->log.trades[1].quantity, 2u);

    // first is gone, second has 3 left and keeps its handle
    EXPECT_FALSE(this->book.find(*first.resting_handle));
    auto v = this->book.find(*second.resting_handle);
    ASSERT_TRUE(v);
    EXPECT_EQ(v->remaining, 3u);
    EXPECT_EQ(v->quantity, 5u);
}

TYPED_TEST(OrderBookTest, SweepsMultipleLevelsAndRestsRemainder)
{
    this->book.submit(limit(Side::Sell, 101, 3));
    this->book.submit(limit(Side::Sell, 102, 4));
    this->book.submit(limit(Side::Sell, 104, 9)); // beyond the limit

    auto r = this->book.submit(limit(Side::Buy, 103, 10), this->log);
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    EXPECT_EQ(r.filled_quantity, 7u);
    ASSERT_TRUE(r.resting_handle);

    ASSERT_EQ(this->log.trades.size(), 2u);
    EXPECT_EQ(this->log.trades[0].price, 101);
    EXPECT_EQ(this->log.trades[1].price, 102);

    EXPECT_EQ(this->book.best_bid()->price, 103);
    EXPECT_EQ(this->book.best_bid()->quantity, 3u);
    EXPECT_EQ(this->book.best_ask()->price, 104);
}

TYPED_TEST(OrderBookTest, SellAggressorMatchesHighestBidFirst)
{
    this->book.submit(limit(Side::Buy, 98, 5));
    this->book.submit(limit(Side::Buy, 100, 5));
    this->book.submit(limit(Side::Buy, 99, 5));

    this->book.submit(limit(Side::Sell, 99, 8), this->log);
    ASSERT_EQ(this->log.trades.size(), 2u);
    EXPECT_EQ(this->log.trades[0].price, 100);
    EXPECT_EQ(this->log.trades[1].price, 99);
    EXPECT_EQ(this->log.trades[1].quantity, 3u);
    EXPECT_EQ(this->book.best_bid()->price, 99);
    EXPECT_EQ(this->book.best_bid()->quantity, 2u);
}

TYPED_TEST(OrderBookTest, MarketOrderSweepsAndDropsRemainder)
{
    this->book.submit(limit(Side::Sell, 101, 3));
    this->book.submit(limit(Side::Sell, 900, 2));

    auto r = this->book.submit(market(Side::Buy, 10), this->log);
    EXPECT_EQ(r.status, SubmitStatus::Unfilled);
    EXPECT_EQ(r.filled_quantity, 5u);
    EXPECT_FALSE(r.resting_handle);
    EXPECT_FALSE(this->book.best_ask());
    EXPECT_FALSE(this->book.best_bid()); // a market order never rests
}

TYPED_TEST(OrderBookTest, MarketOrderOnEmptyBookIsUnfilled)
{
    auto r = this->book.submit(market(Side::Sell, 10));
    EXPECT_EQ(r.status, SubmitStatus::Unfilled);
    EXPECT_EQ(r.filled_quantity, 0u);
    EXPECT_EQ(this->book.order_count(), 0u);
}

TYPED_TEST(OrderBookTest, IocFillsWhatItCanAndNeverRests)
{
    this->book.submit(limit(Side::Sell, 100, 4));

    auto r = this->book.submit(limit(Side::Buy, 100, 10, TimeInForce::IOC), this->log);
    EXPECT_EQ(r.status, SubmitStatus::Unfilled);
    EXPECT_EQ(r.filled_quantity, 4u);
    EXPECT_FALSE(r.resting_handle);
    EXPECT_FALSE(this->book.best_bid());

    auto full = this->book.submit(limit(Side::Buy, 100, 1, TimeInForce::IOC));
    EXPECT_EQ(full.status, SubmitStatus::Unfilled); // nothing left to hit
}

TYPED_TEST(OrderBookTest, IocFullyFilledIsAccepted)
{
    this->book.submit(limit(Side::Sell, 100, 4));
    auto r = this->book.submit(limit(Side::Buy, 100, 4, TimeInForce::IOC));
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    EXPECT_EQ(r.filled_quantity, 4u);
}

TYPED_TEST(OrderBookTest, FokKillLeavesBookUntouched)
{
    this->book.submit(limit(Side::Sell, 100, 3));
    this->book.submit(limit(Side::Sell, 101, 3));
    this->book.submit(limit(Side::Sell, 103, 50)); // not reachable at 102
    const auto before = depth<Side::Sell>(this->book);

    auto r = this->book.submit(limit(Side::Buy, 102, 7, TimeInForce::FOK), this->log);
    EXPECT_EQ(r.status, SubmitStatus::Unfilled);
    EXPECT_EQ(r.filled_quantity, 0u);
    EXPECT_TRUE(this->log.trades.empty());

    const auto after = depth<Side::Sell>(this->book);
    ASSERT_EQ(before.size(), after.size());
    for (std::size_t i = 0; i < before.size(); ++i)
    {
        EXPECT_EQ(before[i].price, after[i].price);
        EXPECT_EQ(before[i].quantity, after[i].quantity);
        EXPECT_EQ(before[i].orders, after[i].orders);
    }
}

TYPED_TEST(OrderBookTest, FokFillsWhenExactlyEnough)
{
    this->book.submit(limit(Side::Sell, 100, 3));
    this->book.submit(limit(Side::Sell, 101, 4));
    auto r = this->book.submit(limit(Side::Buy, 101, 7, TimeInForce::FOK), this->log);
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    EXPECT_EQ(r.filled_quantity, 7u);
    EXPECT_EQ(this->log.trades.size(), 2u);
    EXPECT_FALSE(this->book.best_ask());
}

TYPED_TEST(OrderBookTest, MarketFok)
{
    this->book.submit(limit(Side::Buy, 50, 5));
    EXPECT_EQ(this->book.submit(market(Side::Sell, 6, TimeInForce::FOK)).status, SubmitStatus::Unfilled);
    EXPECT_EQ(this->book.best_bid()->quantity, 5u);
    EXPECT_EQ(this->book.submit(market(Side::Sell, 5, TimeInForce::FOK)).status, SubmitStatus::Accepted);
    EXPECT_FALSE(this->book.best_bid());
}

TYPED_TEST(OrderBookTest, CancelRemovesOrderAndEmptyLevel)
{
    auto a = this->book.submit(limit(Side::Buy, 99, 10));
    auto b = this->book.submit(limit(Side::Buy, 99, 5));
    auto c = this->book.submit(limit(Side::Buy, 98, 1));

    EXPECT_TRUE(this->book.cancel(*a.resting_handle));
    EXPECT_EQ(this->book.best_bid()->quantity, 5u);
    EXPECT_EQ(this->book.best_bid()->orders, 1u);

    EXPECT_TRUE(this->book.cancel(*b.resting_handle));
    EXPECT_EQ(this->book.best_bid()->price, 98); // level 99 is gone

    EXPECT_TRUE(this->book.cancel(*c.resting_handle));
    EXPECT_FALSE(this->book.best_bid());
}

TYPED_TEST(OrderBookTest, CancelFromMiddleOfQueueKeepsFifo)
{
    auto a = this->book.submit(limit(Side::Sell, 100, 1));
    auto b = this->book.submit(limit(Side::Sell, 100, 1));
    auto c = this->book.submit(limit(Side::Sell, 100, 1));
    EXPECT_TRUE(this->book.cancel(*b.resting_handle));

    this->book.submit(limit(Side::Buy, 100, 2), this->log);
    ASSERT_EQ(this->log.trades.size(), 2u);
    EXPECT_EQ(this->log.trades[0].sell_order, *a.resting_handle);
    EXPECT_EQ(this->log.trades[1].sell_order, *c.resting_handle);
}

TYPED_TEST(OrderBookTest, StaleHandlesAreRejected)
{
    auto a = this->book.submit(limit(Side::Buy, 99, 10));
    const OrderHandle h = *a.resting_handle;

    EXPECT_TRUE(this->book.cancel(h));
    EXPECT_FALSE(this->book.cancel(h));
    EXPECT_FALSE(this->book.find(h));
    EXPECT_FALSE(this->book.reduce(h, 1));
    EXPECT_EQ(this->book.modify(h, 99, 5).status, SubmitStatus::RejectedUnknownOrder);

    // the slot gets reused, but the old handle still must not reach the new order
    auto b = this->book.submit(limit(Side::Buy, 97, 3));
    ASSERT_TRUE(b.resting_handle);
    EXPECT_EQ(b.resting_handle->index, h.index);
    EXPECT_NE(b.resting_handle->generation, h.generation);
    EXPECT_FALSE(this->book.cancel(h));
    EXPECT_TRUE(this->book.find(*b.resting_handle));

    EXPECT_FALSE(this->book.cancel(OrderHandle{})); // never issued
    EXPECT_FALSE(this->book.cancel(OrderHandle{ 12345, 0 }));
}

// handles arrive from the wire (OrderHandle::from_bits), so the book has to
// survive guessed ones: every generation near a freed slot's, with another
// order resting at the same price that a bad unlink would orphan
TYPED_TEST(OrderBookTest, GuessedHandlesOnAFreedSlotAreRejected)
{
    auto a = this->book.submit(limit(Side::Buy, 99, 10));
    auto b = this->book.submit(limit(Side::Buy, 99, 7));
    const OrderHandle h = *a.resting_handle;
    ASSERT_TRUE(this->book.cancel(h));

    for (Generation g = h.generation; g < h.generation + 4; ++g)
    {
        const OrderHandle guess{ h.index, g };
        EXPECT_FALSE(this->book.cancel(guess)) << g;
        EXPECT_FALSE(this->book.reduce(guess, 1)) << g;
        EXPECT_FALSE(this->book.find(guess)) << g;
        EXPECT_EQ(this->book.modify(guess, 98, 1).status, SubmitStatus::RejectedUnknownOrder) << g;
    }
    ASSERT_TRUE(this->book.validate());
    EXPECT_EQ(this->book.best_bid()->quantity, 7u);
    EXPECT_TRUE(this->book.find(*b.resting_handle));
}

TYPED_TEST(OrderBookTest, FilledOrderHandleIsStale)
{
    auto a = this->book.submit(limit(Side::Sell, 100, 5));
    this->book.submit(limit(Side::Buy, 100, 5));
    EXPECT_FALSE(this->book.cancel(*a.resting_handle));
}

TYPED_TEST(OrderBookTest, ReduceKeepsPriority)
{
    auto a = this->book.submit(limit(Side::Sell, 100, 10));
    auto b = this->book.submit(limit(Side::Sell, 100, 10));

    auto left = this->book.reduce(*a.resting_handle, 6);
    ASSERT_TRUE(left);
    EXPECT_EQ(*left, 4u);
    EXPECT_EQ(this->book.best_ask()->quantity, 14u);

    this->book.submit(limit(Side::Buy, 100, 4), this->log);
    ASSERT_EQ(this->log.trades.size(), 1u);
    EXPECT_EQ(this->log.trades[0].sell_order, *a.resting_handle); // still first in line
    EXPECT_TRUE(this->book.find(*b.resting_handle));
}

TYPED_TEST(OrderBookTest, ReduceToZeroRemoves)
{
    auto a = this->book.submit(limit(Side::Sell, 100, 10));
    auto left = this->book.reduce(*a.resting_handle, 25);
    ASSERT_TRUE(left);
    EXPECT_EQ(*left, 0u);
    EXPECT_FALSE(this->book.best_ask());
    EXPECT_EQ(this->book.order_count(), 0u);
}

TYPED_TEST(OrderBookTest, ModifyDownInPlaceKeepsHandleAndPriority)
{
    auto a = this->book.submit(limit(Side::Buy, 99, 10));
    auto b = this->book.submit(limit(Side::Buy, 99, 10));

    auto r = this->book.modify(*a.resting_handle, 99, 3);
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    ASSERT_TRUE(r.resting_handle);
    EXPECT_EQ(*r.resting_handle, *a.resting_handle);
    EXPECT_EQ(this->book.best_bid()->quantity, 13u);

    this->book.submit(limit(Side::Sell, 99, 3), this->log);
    ASSERT_EQ(this->log.trades.size(), 1u);
    EXPECT_EQ(this->log.trades[0].buy_order, *a.resting_handle);
    EXPECT_TRUE(this->book.find(*b.resting_handle));
}

TYPED_TEST(OrderBookTest, ModifyUpLosesPriority)
{
    auto a = this->book.submit(limit(Side::Buy, 99, 10));
    auto b = this->book.submit(limit(Side::Buy, 99, 10));

    auto r = this->book.modify(*a.resting_handle, 99, 20);
    ASSERT_TRUE(r.resting_handle);
    EXPECT_NE(*r.resting_handle, *a.resting_handle);
    EXPECT_FALSE(this->book.find(*a.resting_handle));

    this->book.submit(limit(Side::Sell, 99, 1), this->log);
    ASSERT_EQ(this->log.trades.size(), 1u);
    EXPECT_EQ(this->log.trades[0].buy_order, *b.resting_handle);
}

TYPED_TEST(OrderBookTest, ModifyPriceCanTrade)
{
    auto bid = this->book.submit(limit(Side::Buy, 95, 10));
    this->book.submit(limit(Side::Sell, 100, 4));

    auto r = this->book.modify(*bid.resting_handle, 100, 10, this->log);
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    EXPECT_EQ(r.filled_quantity, 4u);
    ASSERT_TRUE(r.resting_handle);
    EXPECT_EQ(this->book.best_bid()->price, 100);
    EXPECT_EQ(this->book.best_bid()->quantity, 6u);
    EXPECT_FALSE(this->book.best_ask());
}

TYPED_TEST(OrderBookTest, ModifyToZeroIsRejected)
{
    auto a = this->book.submit(limit(Side::Buy, 99, 10));
    EXPECT_EQ(this->book.modify(*a.resting_handle, 99, 0).status, SubmitStatus::RejectedZeroQty);
    EXPECT_TRUE(this->book.find(*a.resting_handle));
}

TYPED_TEST(OrderBookTest, AddRestingDoesNotMatch)
{
    this->book.submit(limit(Side::Sell, 100, 5));
    auto h = this->book.add_resting(Side::Buy, 101, 5); // would cross via submit()
    ASSERT_TRUE(h);
    EXPECT_EQ(this->book.best_bid()->price, 101);
    EXPECT_EQ(this->book.best_ask()->price, 100);
    EXPECT_FALSE(this->book.add_resting(Side::Buy, 101, 0));
}

TYPED_TEST(OrderBookTest, LargeLevelTotalsDoNotOverflow)
{
    const Quantity big = 4'000'000'000u;
    this->book.submit(limit(Side::Buy, 99, big));
    this->book.submit(limit(Side::Buy, 99, big));
    EXPECT_EQ(this->book.best_bid()->quantity, Volume{ big } * 2);

    auto r = this->book.submit(limit(Side::Sell, 99, big, TimeInForce::FOK));
    EXPECT_EQ(r.status, SubmitStatus::Accepted);
    EXPECT_EQ(this->book.best_bid()->quantity, Volume{ big });
}

TYPED_TEST(OrderBookTest, ReusesPoolSlots)
{
    for (int i = 0; i < 1000; ++i)
    {
        auto r = this->book.submit(limit(Side::Buy, 50, 1));
        ASSERT_TRUE(this->book.cancel(*r.resting_handle));
    }
    EXPECT_EQ(this->book.order_count(), 0u);
}

namespace {

// level storage whose next new level throws, standing in for bad_alloc from
// a std::map node or std::vector growth
bool fail_next_level = false;

template <Side S>
struct FlakyLevels : MapLevels<S>
{
    using MapLevels<S>::MapLevels;

    PriceLevel& get_or_create(Price p)
    {
        if (!this->find(p) && std::exchange(fail_next_level, false)) throw std::bad_alloc{};
        return MapLevels<S>::get_or_create(p);
    }
};

} // namespace

// an allocation failure while an order rests would leave a pool slot that no
// level links to, so it stops the process instead of corrupting the book
TEST(OrderBookDeathTest, AllocationFailureWhileRestingIsFatal)
{
    BasicOrderBook<FlakyLevels> book;
    book.submit(limit(Side::Buy, 100, 10));
    fail_next_level = true;
    EXPECT_DEATH(book.submit(limit(Side::Buy, 99, 5)), "bad_alloc");
}

// tick-book specific: the price band
TEST(TickOrderBook, RejectsPricesOutsideBand)
{
    TickOrderBook book{ BookConfig{ .min_price = 100, .max_price = 200 } };
    EXPECT_EQ(book.submit(limit(Side::Buy, 99, 1)).status, SubmitStatus::RejectedPriceOutOfRange);
    EXPECT_EQ(book.submit(limit(Side::Sell, 201, 1)).status, SubmitStatus::RejectedPriceOutOfRange);
    EXPECT_TRUE(book.submit(limit(Side::Buy, 100, 1)));
    EXPECT_TRUE(book.submit(limit(Side::Sell, 200, 1)));
    EXPECT_FALSE(book.add_resting(Side::Buy, 50, 1));

    // market orders carry no price, so the band does not apply
    EXPECT_EQ(book.submit(market(Side::Sell, 1)).status, SubmitStatus::Accepted);
    EXPECT_TRUE(book.validate());
}

TEST(TickOrderBook, InvalidBandThrows)
{
    EXPECT_THROW((TickOrderBook{ BookConfig{ .min_price = 10, .max_price = 5 } }), std::invalid_argument);
}

// a sink runs mid-match: on the fill that empties a level, that level is
// still there with nothing in it. so the book refuses calls from inside a
// sink; the check is an assert, so it only exists in debug builds
TEST(OrderBookDeathTest, SinkMayNotCallBackIntoTheBook)
{
#ifdef NDEBUG
    GTEST_SKIP() << "the re-entrancy check is an assert";
#else
    OrderBook book;
    book.submit(limit(Side::Sell, 100, 5));
    EXPECT_DEATH(book.submit(limit(Side::Buy, 100, 5), [&](const Trade&) { (void)book.best_ask(); }),
                 "called back into the book");
#endif
}
