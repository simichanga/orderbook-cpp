#include "lob/id_map.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

using namespace lob;

TEST(IdMap, Basics)
{
    IdMap<int> m;
    EXPECT_TRUE(m.empty());
    EXPECT_EQ(m.find(1), nullptr);
    EXPECT_TRUE(m.insert_or_assign(1, 10));
    EXPECT_FALSE(m.insert_or_assign(1, 11));
    ASSERT_NE(m.find(1), nullptr);
    EXPECT_EQ(*m.find(1), 11);
    EXPECT_EQ(m.size(), 1u);
    EXPECT_TRUE(m.erase(1));
    EXPECT_FALSE(m.erase(1));
    EXPECT_EQ(m.find(1), nullptr);
    EXPECT_TRUE(m.empty());
}

TEST(IdMap, GrowsAndKeepsEverything)
{
    IdMap<std::uint64_t> m{ 4 };
    for (std::uint64_t k = 1; k <= 100'000; ++k) m.insert_or_assign(k, k * 3);
    EXPECT_EQ(m.size(), 100'000u);
    EXPECT_GE(m.capacity(), 200'000u);
    for (std::uint64_t k = 1; k <= 100'000; ++k)
    {
        ASSERT_NE(m.find(k), nullptr) << k;
        ASSERT_EQ(*m.find(k), k * 3);
    }
}

// random inserts and erases against std::unordered_map. keys come from a
// small range so probe chains collide and wrap, which is what exercises the
// backward-shift erase.
TEST(IdMap, MatchesUnorderedMap)
{
    for (std::uint64_t range : { 50ull, 5'000ull, 1ull << 40 })
    {
        IdMap<std::uint32_t>                         m{ 8 };
        std::unordered_map<std::uint64_t, std::uint32_t> ref;
        std::mt19937_64                              rng{ range };
        std::uniform_int_distribution<std::uint64_t> key{ 1, range };
        std::vector<std::uint64_t>                   seen;

        for (int step = 0; step < 200'000; ++step)
        {
            const std::uint64_t k = (step % 3 == 0 && !seen.empty()) ? seen[rng() % seen.size()] : key(rng);
            if (rng() % 2)
            {
                const auto v = static_cast<std::uint32_t>(rng());
                ASSERT_EQ(m.insert_or_assign(k, v), ref.insert_or_assign(k, v).second);
                seen.push_back(k);
            }
            else
            {
                ASSERT_EQ(m.erase(k), ref.erase(k) == 1);
            }
            ASSERT_EQ(m.size(), ref.size());
            if (step % 1000 == 0)
                for (const auto& [rk, rv] : ref)
                {
                    const auto* got = m.find(rk);
                    ASSERT_NE(got, nullptr);
                    ASSERT_EQ(*got, rv);
                }
        }
    }
}
