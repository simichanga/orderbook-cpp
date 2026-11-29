#include "lob/gateway.hpp"

#include <gtest/gtest.h>

#include <vector>

using namespace lob;

TEST(Gateway, ForwardsToEngine)
{
    OrderGateway<> gw;
    auto r = gw.submit({ .side = Side::Buy, .price = 10, .quantity = 5 });
    ASSERT_TRUE(r);
    EXPECT_EQ(gw.book().best_bid()->price, 10);
    EXPECT_TRUE(gw.cancel(*r.resting_handle));
    EXPECT_FALSE(gw.book().best_bid());
}

TEST(Gateway, RiskRejectStillConsumesASequenceNumber)
{
    OrderGateway<OrderLimits> gw{ OrderLimits{ .max_quantity = 100 } };

    EXPECT_EQ(gw.submit({ .side = Side::Buy, .price = 10, .quantity = 101 }).status,
              SubmitStatus::RejectedByRisk);
    EXPECT_EQ(gw.sequencer().next(), 1u);
    EXPECT_EQ(gw.book().order_count(), 0u);

    EXPECT_TRUE(gw.submit({ .side = Side::Buy, .price = 10, .quantity = 100 }));
    EXPECT_EQ(gw.sequencer().next(), 2u);
}

TEST(Gateway, PriceCollarAppliesToLimitsOnly)
{
    OrderGateway<OrderLimits> gw{ OrderLimits{ .min_price = 90, .max_price = 110 } };
    gw.submit({ .side = Side::Sell, .price = 100, .quantity = 5 });

    EXPECT_EQ(gw.submit({ .side = Side::Buy, .price = 200, .quantity = 1 }).status,
              SubmitStatus::RejectedByRisk);
    EXPECT_EQ(gw.submit({ .side = Side::Buy, .price = 80, .quantity = 1 }).status,
              SubmitStatus::RejectedByRisk);
    EXPECT_EQ(gw.submit({ .type = OrderType::Market, .side = Side::Buy, .quantity = 1 }).status,
              SubmitStatus::Accepted);
}

namespace {

// a stateful check, to show that policies can hold state: allows n orders
struct Budget
{
    int left;
    bool operator()(const OrderRequest&) { return left-- > 0; }
};

// a sequencer that records what it saw
struct RecordingSequencer
{
    std::vector<ClientOrderId> seen;
    SequenceId operator()(const OrderRequest& r)
    {
        seen.push_back(r.client_order_id);
        return seen.size();
    }
};

} // namespace

TEST(Gateway, CustomPolicies)
{
    OrderGateway<Budget, RecordingSequencer> gw{ Budget{ 2 } };
    for (ClientOrderId id = 1; id <= 4; ++id)
        gw.submit({ .side = Side::Buy, .price = 10, .quantity = 1, .client_order_id = id });

    EXPECT_EQ(gw.book().order_count(), 2u);
    EXPECT_EQ(gw.sequencer().seen, (std::vector<ClientOrderId>{ 1, 2, 3, 4 }));
}

TEST(Gateway, WorksWithTickBook)
{
    OrderGateway<NoRiskCheck, MonotonicSequencer, TickOrderBook> gw{
        NoRiskCheck{}, MonotonicSequencer{}, TickOrderBook{ BookConfig{ .min_price = 1, .max_price = 100 } }
    };
    EXPECT_TRUE(gw.submit({ .side = Side::Buy, .price = 50, .quantity = 1 }));
    EXPECT_EQ(gw.submit({ .side = Side::Buy, .price = 500, .quantity = 1 }).status,
              SubmitStatus::RejectedPriceOutOfRange);
}
