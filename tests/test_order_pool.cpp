#include "lob/order_pool.hpp"

#include <gtest/gtest.h>

using namespace lob;

TEST(OrderPool, AllocIssuesLiveHandles)
{
    OrderPool pool;
    auto a = pool.alloc(Order{ .price = 1, .quantity = 1, .remaining = 1 });
    auto b = pool.alloc(Order{ .price = 2, .quantity = 1, .remaining = 1 });
    EXPECT_NE(a.index, b.index);
    EXPECT_TRUE(pool.is_live(a));
    EXPECT_TRUE(pool.is_live(b));
    EXPECT_EQ(pool.live_count(), 2u);
    EXPECT_EQ(pool[Index{ b.index }].price, 2);
}

TEST(OrderPool, FreeMakesHandleStaleAndSlotIsReused)
{
    OrderPool pool;
    auto a = pool.alloc(Order{ .price = 1 });
    pool.free(Index{ a.index });
    EXPECT_FALSE(pool.is_live(a));
    EXPECT_EQ(pool.live_count(), 0u);

    auto b = pool.alloc(Order{ .price = 7 });
    EXPECT_EQ(b.index, a.index);
    EXPECT_EQ(b.generation, a.generation + 2); // +1 on free, +1 on alloc
    EXPECT_TRUE(pool.is_live(b));
    EXPECT_FALSE(pool.is_live(a));
    EXPECT_EQ(pool[Index{ b.index }].price, 7);
}

// a free slot must not accept any generation, including the one the next
// alloc() will issue
TEST(OrderPool, FreeSlotIsNeverLive)
{
    OrderPool pool;
    auto a = pool.alloc(Order{ .price = 1, .quantity = 1, .remaining = 1 });
    pool.free(Index{ a.index });
    for (Generation g = a.generation; g < a.generation + 4; ++g)
        EXPECT_FALSE(pool.is_live(OrderHandle{ a.index, g })) << g;
    EXPECT_EQ(pool.count_occupied(), 0u);
}

TEST(OrderPool, FreeListIsLifo)
{
    OrderPool pool;
    auto a = pool.alloc({});
    auto b = pool.alloc({});
    auto c = pool.alloc({});
    pool.free(Index{ a.index });
    pool.free(Index{ c.index });
    EXPECT_EQ(pool.alloc({}).index, c.index);
    EXPECT_EQ(pool.alloc({}).index, a.index);
    EXPECT_EQ(pool.alloc({}).index, 3u); // free list empty, grows
    EXPECT_TRUE(pool.is_live(b));
    EXPECT_EQ(pool.capacity(), 4u);
}

TEST(OrderPool, OutOfRangeHandleIsNotLive)
{
    OrderPool pool;
    EXPECT_FALSE(pool.is_live(OrderHandle{}));
    EXPECT_FALSE(pool.is_live(OrderHandle{ 0, 0 }));
}

TEST(OrderHandle, BitsRoundTrip)
{
    const OrderHandle h{ 0xDEADBEEF, 0x12345678 };
    EXPECT_EQ(OrderHandle::from_bits(h.bits()), h);
    EXPECT_EQ(h.bits(), 0x12345678DEADBEEFull);
}
