#pragma once

// shared fixture so every book test runs against both level storages

#include "lob/meta.hpp"
#include "lob/order_book.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace lob::test {

template <typename Book>
Book make_book();

template <>
inline OrderBook make_book<OrderBook>()
{
    return OrderBook{};
}

template <>
inline VectorOrderBook make_book<VectorOrderBook>()
{
    return VectorOrderBook{};
}

template <>
inline TickOrderBook make_book<TickOrderBook>()
{
    return TickOrderBook{ BookConfig{ .min_price = 1, .max_price = 1'000 } };
}

using BookTypes = ::testing::Types<OrderBook, VectorOrderBook, TickOrderBook>;

struct TradeLog
{
    std::vector<Trade> trades;
    void operator()(const Trade& t) { trades.push_back(t); }
};

inline OrderRequest limit(Side side, Price price, Quantity qty, TimeInForce tif = TimeInForce::GTC)
{
    return { .type = OrderType::Limit, .tif = tif, .side = side, .price = price, .quantity = qty };
}

inline OrderRequest market(Side side, Quantity qty, TimeInForce tif = TimeInForce::GTC)
{
    return { .type = OrderType::Market, .tif = tif, .side = side, .quantity = qty };
}

template <Side S, typename Book>
std::vector<LevelView> depth(const Book& book)
{
    std::vector<LevelView> out;
    book.template for_each_level<S>([&](const LevelView& l) { out.push_back(l); });
    return out;
}

} // namespace lob::test

// gtest prints enums as numbers by default; names read better in failures
namespace lob {
inline void PrintTo(SubmitStatus s, std::ostream* os) { *os << meta::enum_name(s); }
inline void PrintTo(Side s, std::ostream* os) { *os << meta::enum_name(s); }
} // namespace lob
