// TickLevels and VectorLevels do their own bookkeeping for "where is the next best level",
// which is the part most likely to be subtly wrong, so it gets checked
// against MapLevels directly. the band sizes are chosen so the bitmap scan
// crosses 64-tick words and VectorLevels goes past its linear-scan window.

#include "lob/price_levels.hpp"

#include <gtest/gtest.h>

#include <random>
#include <vector>

using namespace lob;

namespace {

template <typename L>
std::vector<Price> prices(const L& l)
{
    std::vector<Price> out;
    l.for_each([&](const PriceLevel& lvl) {
        out.push_back(lvl.price);
        return true;
    });
    return out;
}

template <template <Side> class Levels, Side S>
void run_against_map(Price lo, Price hi, unsigned seed)
{
    const BookConfig cfg{ .min_price = lo, .max_price = hi };
    MapLevels<S> ref{ cfg };
    Levels<S>    tick{ cfg };

    std::mt19937_64                      rng{ seed };
    std::uniform_int_distribution<Price> price{ lo, hi };

    for (int step = 0; step < 20'000; ++step)
    {
        const Price p = price(rng);
        if (ref.find(p))
        {
            ASSERT_NE(tick.find(p), nullptr);
            ref.erase(*ref.find(p));
            tick.erase(*tick.find(p));
        }
        else
        {
            ASSERT_EQ(tick.find(p), nullptr);
            ref.get_or_create(p).total_quantity = 1;
            tick.get_or_create(p).total_quantity = 1;
        }

        ASSERT_EQ(ref.size(), tick.size());
        ASSERT_EQ(ref.empty(), tick.empty());
        if (!ref.empty())
        {
            ASSERT_EQ(ref.best()->price, tick.best()->price) << "step " << step;
        }
        if (step % 97 == 0)
        {
            ASSERT_EQ(prices(ref), prices(tick)) << "step " << step;
        }
    }
}

} // namespace

TEST(TickLevels, MatchesMapBids) { run_against_map<TickLevels, Side::Buy>(1000, 1300, 1); }
TEST(TickLevels, MatchesMapAsks) { run_against_map<TickLevels, Side::Sell>(1000, 1300, 2); }
TEST(TickLevels, MatchesMapSparseBids) { run_against_map<TickLevels, Side::Buy>(-5000, 5000, 3); }
TEST(TickLevels, MatchesMapSparseAsks) { run_against_map<TickLevels, Side::Sell>(-5000, 5000, 4); }
TEST(TickLevels, SingleTickBand) { run_against_map<TickLevels, Side::Sell>(7, 7, 5); }

TEST(VectorLevels, MatchesMapBids) { run_against_map<VectorLevels, Side::Buy>(1000, 1300, 6); }
TEST(VectorLevels, MatchesMapAsks) { run_against_map<VectorLevels, Side::Sell>(1000, 1300, 7); }
TEST(VectorLevels, MatchesMapSparse) { run_against_map<VectorLevels, Side::Sell>(-5000, 5000, 8); }
TEST(VectorLevels, MatchesMapFewLevels) { run_against_map<VectorLevels, Side::Buy>(1, 6, 9); }

TEST(TickLevels, BandEdges)
{
    TickLevels<Side::Buy> bids{ BookConfig{ .min_price = 0, .max_price = 127 } };
    bids.get_or_create(0);
    bids.get_or_create(127);
    EXPECT_EQ(bids.best()->price, 127);
    bids.erase(*bids.best());
    EXPECT_EQ(bids.best()->price, 0);
    bids.erase(*bids.best());
    EXPECT_TRUE(bids.empty());
    EXPECT_EQ(bids.best(), nullptr);
    EXPECT_FALSE(bids.accepts(-1));
    EXPECT_FALSE(bids.accepts(128));
}
