// throughput microbenchmarks (Google Benchmark), one per access pattern
// where the three level storages are expected to differ.

#include "lob/order_book.hpp"

#include <benchmark/benchmark.h>

#include <cstdint>
#include <random>
#include <vector>

using namespace lob;

namespace {

constexpr Price kMid = 100'000;

template <typename Book>
Book make_book()
{
    return Book{ BookConfig{ .min_price = kMid - 50'000, .max_price = kMid + 50'000,
                             .reserve_orders = 1 << 20, .reserve_levels = 1 << 16 } };
}

std::vector<Price> offsets(std::size_t n, int spread, std::uint64_t seed)
{
    std::mt19937_64                    rng{ seed };
    std::uniform_int_distribution<int> d{ 1, spread };
    std::vector<Price>                 out(n);
    for (auto& p : out) p = d(rng);
    return out;
}

// add a passive order then cancel the oldest, so the book stays at a fixed
// size. range(0) = how many distinct price levels the adds are spread over.
template <typename Book>
void BM_AddCancel(benchmark::State& state)
{
    const int  spread = static_cast<int>(state.range(0));
    Book       book   = make_book<Book>();
    const auto offs   = offsets(1 << 16, spread, 1);

    std::vector<OrderHandle> fifo(1 << 12);
    std::size_t              i = 0;
    for (auto& h : fifo) h = *book.submit({ .side = Side::Buy, .price = kMid - offs[i++ & 0xFFFF], .quantity = 10 }).resting_handle;

    std::size_t head = 0;
    for (auto _ : state)
    {
        book.cancel(fifo[head]);
        fifo[head] = *book.submit({ .side = Side::Buy, .price = kMid - offs[i++ & 0xFFFF], .quantity = 10 }).resting_handle;
        head = (head + 1) & (fifo.size() - 1);
    }
    state.SetItemsProcessed(state.iterations() * 2);
}

// an aggressive order that takes exactly one resting order, which is then
// put back so the book is unchanged. range(0) = resting orders at the touch.
template <typename Book>
void BM_MatchOne(benchmark::State& state)
{
    Book book = make_book<Book>();
    for (int lvl = 0; lvl < 50; ++lvl)
        for (int k = 0; k < state.range(0); ++k)
            book.submit({ .side = Side::Sell, .price = kMid + lvl, .quantity = 100 });

    std::uint64_t fills = 0;
    auto          sink  = [&](const Trade&) { ++fills; };
    for (auto _ : state)
    {
        book.submit({ .tif = TimeInForce::IOC, .side = Side::Buy, .price = kMid, .quantity = 100 }, sink);
        book.submit({ .side = Side::Sell, .price = kMid, .quantity = 100 });
    }
    benchmark::DoNotOptimize(fills);
    state.SetItemsProcessed(state.iterations() * 2);
}

// sweep through range(0) levels with one market order, then rebuild them
template <typename Book>
void BM_Sweep(benchmark::State& state)
{
    const int levels = static_cast<int>(state.range(0));
    Book      book   = make_book<Book>();
    auto      refill = [&] {
        for (int lvl = 0; lvl < levels; ++lvl) book.submit({ .side = Side::Sell, .price = kMid + lvl, .quantity = 10 });
    };
    refill();
    for (auto _ : state)
    {
        auto r = book.submit({ .type = OrderType::Market, .side = Side::Buy, .quantity = static_cast<Quantity>(10 * levels) });
        benchmark::DoNotOptimize(r);
        refill();
    }
    state.SetItemsProcessed(state.iterations() * levels);
}

// inserts at a random depth into a book that already has range(0) levels:
// the case where std::map's O(log n) and the vector's O(n) shift compete
template <typename Book>
void BM_DeepInsertCancel(benchmark::State& state)
{
    const int levels = static_cast<int>(state.range(0));
    Book      book   = make_book<Book>();
    for (int l = 1; l <= levels; ++l) book.submit({ .side = Side::Buy, .price = kMid - 2 * l, .quantity = 1 });

    const auto offs = offsets(1 << 16, levels, 2);
    std::size_t i   = 0;
    for (auto _ : state)
    {
        // odd prices are always empty, so this creates and removes a level
        const auto h = *book.submit({ .side = Side::Buy, .price = kMid - 2 * offs[i++ & 0xFFFF] + 1, .quantity = 1 }).resting_handle;
        book.cancel(h);
    }
    state.SetItemsProcessed(state.iterations() * 2);
}

} // namespace

#define LOB_BENCH_ALL(fn, ...)                                                   \
    BENCHMARK_TEMPLATE(fn, OrderBook)->Name(#fn "/map")__VA_ARGS__;              \
    BENCHMARK_TEMPLATE(fn, VectorOrderBook)->Name(#fn "/vector")__VA_ARGS__;     \
    BENCHMARK_TEMPLATE(fn, TickOrderBook)->Name(#fn "/tick")__VA_ARGS__

LOB_BENCH_ALL(BM_AddCancel, ->Arg(8)->Arg(64)->Arg(1024));
LOB_BENCH_ALL(BM_MatchOne, ->Arg(1)->Arg(100));
LOB_BENCH_ALL(BM_Sweep, ->Arg(1)->Arg(10)->Arg(50));
LOB_BENCH_ALL(BM_DeepInsertCancel, ->Arg(16)->Arg(256)->Arg(4096));

BENCHMARK_MAIN();
