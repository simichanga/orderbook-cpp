#include "lob/core.hpp"
#include "lob/itch.hpp"
#include "lob/meta.hpp"

#include <gtest/gtest.h>

using namespace lob;

static_assert(meta::enum_name(Side::Sell) == "Sell");
static_assert(meta::enum_name(SubmitStatus::RejectedByRisk) == "RejectedByRisk");
static_assert(meta::enum_name(static_cast<Side>(9)).empty());
static_assert(meta::type_name<itch::AddOrder>() == "AddOrder");
static_assert(meta::field_count<itch::OrderDelete>() == 2);

TEST(Meta, EnumNamesAtRuntime)
{
    for (auto s : { SubmitStatus::Accepted, SubmitStatus::Unfilled, SubmitStatus::RejectedZeroQty,
                    SubmitStatus::RejectedPriceOutOfRange, SubmitStatus::RejectedUnknownOrder,
                    SubmitStatus::RejectedByRisk })
        EXPECT_FALSE(meta::enum_name(s).empty());
    EXPECT_EQ(meta::enum_name(TimeInForce::FOK), "FOK");
    EXPECT_EQ(meta::enum_name(OrderType::Market), "Market");
}

TEST(Meta, ForEachFieldVisitsInOrder)
{
    struct P { int a; double b; char c; };
    P p{ 1, 2.5, 'x' };
    int n = 0;
    meta::for_each_field(p, [&](auto& f) {
        using F = std::remove_cvref_t<decltype(f)>;
        if constexpr (std::is_same_v<F, int>) { EXPECT_EQ(n, 0); }
        if constexpr (std::is_same_v<F, char>) { EXPECT_EQ(n, 2); }
        ++n;
    });
    EXPECT_EQ(n, 3);
}

#if LOB_HAS_REFLECTION
static_assert(meta::field_name<itch::OrderCancel, 2>() == "cancelled_shares");
#endif
