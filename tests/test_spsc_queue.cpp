// the threaded tests are the interesting ones; build with
// -DLOB_SANITIZE=thread to have TSan check the memory ordering.

#include "lob/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

using namespace lob;

TEST(SpscQueue, FifoAndCapacity)
{
    SpscQueue<int, 4> q;
    EXPECT_EQ(q.front(), nullptr);
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.try_push(99)); // full
    EXPECT_EQ(q.size_approx(), 4u);

    for (int i = 0; i < 4; ++i)
    {
        auto v = q.try_pop();
        ASSERT_TRUE(v);
        EXPECT_EQ(*v, i);
    }
    EXPECT_FALSE(q.try_pop());
}

TEST(SpscQueue, WrapsAround)
{
    SpscQueue<std::uint64_t, 8> q;
    std::uint64_t next_in = 0, next_out = 0;
    for (int round = 0; round < 1000; ++round)
    {
        while (q.try_push(next_in)) ++next_in;
        for (int k = 0; k < 5; ++k)
        {
            auto v = q.try_pop();
            ASSERT_TRUE(v);
            ASSERT_EQ(*v, next_out++);
        }
    }
}

TEST(SpscQueue, FrontAndPopAvoidCopies)
{
    SpscQueue<std::unique_ptr<int>, 2> q;
    ASSERT_TRUE(q.try_emplace(std::make_unique<int>(7)));
    std::unique_ptr<int>* p = q.front();
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(**p, 7);
    q.pop();
    EXPECT_EQ(q.front(), nullptr);
}

namespace {

struct Counted
{
    static inline std::atomic<int> alive{ 0 };
    std::string payload;
    explicit Counted(std::string s) : payload(std::move(s)) { ++alive; }
    Counted(Counted&& o) noexcept : payload(std::move(o.payload)) { ++alive; }
    Counted(const Counted&) = delete;
    ~Counted() { --alive; }
};

} // namespace

TEST(SpscQueue, DestroysEverythingExactlyOnce)
{
    {
        SpscQueue<Counted, 16> q;
        for (int i = 0; i < 10; ++i) ASSERT_TRUE(q.try_emplace("value number " + std::to_string(i)));
        for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.try_pop());
        EXPECT_EQ(Counted::alive.load(), 6);
    } // 6 still queued, destroyed by the queue
    EXPECT_EQ(Counted::alive.load(), 0);
}

template <bool Padded>
void producer_consumer()
{
    constexpr std::uint64_t N = 2'000'000;
    auto q = std::make_unique<SpscQueue<std::uint64_t, 1024, Padded>>();

    std::thread producer([&] {
        for (std::uint64_t i = 1; i <= N; ++i)
            while (!q->try_push(i)) std::this_thread::yield();
    });

    std::uint64_t expected = 1, sum = 0;
    while (expected <= N)
    {
        if (auto v = q->try_pop())
        {
            ASSERT_EQ(*v, expected);
            sum += *v;
            ++expected;
        }
    }
    producer.join();
    EXPECT_EQ(sum, N * (N + 1) / 2);
    EXPECT_FALSE(q->try_pop());
}

TEST(SpscQueue, TwoThreadsPadded) { producer_consumer<true>(); }
TEST(SpscQueue, TwoThreadsUnpadded) { producer_consumer<false>(); }

TEST(SpscQueue, ConsumeAllTakesWhatIsThere)
{
    SpscQueue<int, 8> q;
    EXPECT_EQ(q.consume_all([](int) {}), 0u);
    for (int i = 0; i < 5; ++i) ASSERT_TRUE(q.try_push(i));
    int expected = 0;
    EXPECT_EQ(q.consume_all([&](int v) { EXPECT_EQ(v, expected++); }), 5u);
    EXPECT_FALSE(q.try_pop());
    for (int i = 0; i < 8; ++i) ASSERT_TRUE(q.try_push(i)); // all slots free again
}

TEST(SpscQueue, TwoThreadsConsumeAll)
{
    constexpr std::uint64_t N = 2'000'000;
    auto q = std::make_unique<SpscQueue<std::uint64_t, 1024>>();
    std::thread producer([&] {
        for (std::uint64_t i = 1; i <= N; ++i)
            while (!q->try_push(i)) std::this_thread::yield();
    });
    std::uint64_t expected = 1;
    while (expected <= N)
        q->consume_all([&](std::uint64_t v) {
            EXPECT_EQ(v, expected);
            ++expected;
        });
    producer.join();
    EXPECT_EQ(expected, N + 1);
}

TEST(SpscQueue, TwoThreadsNonTrivialType)
{
    constexpr int N = 200'000;
    SpscQueue<std::string, 64> q;
    std::thread producer([&] {
        for (int i = 0; i < N; ++i)
            while (!q.try_push(std::to_string(i))) std::this_thread::yield();
    });
    for (int i = 0; i < N;)
    {
        if (std::string* s = q.front())
        {
            ASSERT_EQ(*s, std::to_string(i));
            q.pop();
            ++i;
        }
    }
    producer.join();
}
