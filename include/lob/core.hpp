#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace lob {

// prices are integer ticks. the engine never sees floating point; converting
// to and from a decimal price is the caller's job (ITCH, for example, sends
// prices as fixed point with 4 implied decimals).
using Price         = std::int64_t;
using Quantity      = std::uint32_t;
using Volume        = std::uint64_t; // sums of quantities; a level total can exceed 2^32
using Generation    = std::uint32_t;
using SequenceId    = std::uint64_t; // assigned at the gateway, see sequencer.hpp
using ClientOrderId = std::uint64_t; // opaque to the engine, only the gateway cares

template <typename Tag, typename Rep>
struct StrongId
{
    Rep value{};

    friend constexpr bool operator==(StrongId, StrongId) = default;
    friend constexpr auto operator<=>(StrongId, StrongId) = default;
};

struct IndexTag {};
using Index = StrongId<IndexTag, std::uint32_t>;

inline constexpr Index NIL{ static_cast<std::uint32_t>(-1) };

enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };

template <Side S>
inline constexpr Side OppositeSide = (S == Side::Buy) ? Side::Sell : Side::Buy;

// true if `a` has better priority than `b` on side S (higher bid, lower ask)
template <Side S>
[[nodiscard]] constexpr bool is_better(Price a, Price b) noexcept
{
    if constexpr (S == Side::Buy) return a > b;
    else                          return a < b;
}

// true if an incoming order on side S with limit `limit` can trade at `resting`
template <Side S>
[[nodiscard]] constexpr bool crosses(Price limit, Price resting) noexcept
{
    if constexpr (S == Side::Buy) return limit >= resting;
    else                          return limit <= resting;
}

// what the engine hands back for a resting order. it names a pool slot and
// the generation that slot had when the order went in, so a stale handle
// (order since filled or cancelled, slot reused) fails a single integer
// compare. no map, no hashing. packs into 64 bits for the wire.
struct OrderHandle
{
    std::uint32_t index{ static_cast<std::uint32_t>(-1) };
    Generation    generation{};

    friend constexpr bool operator==(OrderHandle, OrderHandle) = default;

    [[nodiscard]] constexpr std::uint64_t bits() const noexcept
    {
        return (static_cast<std::uint64_t>(generation) << 32) | index;
    }

    [[nodiscard]] static constexpr OrderHandle from_bits(std::uint64_t b) noexcept
    {
        return { static_cast<std::uint32_t>(b & 0xFFFF'FFFFu),
                 static_cast<std::uint32_t>(b >> 32) };
    }
};

// what a caller is allowed to describe. there is no id: the engine issues a
// handle if (and only if) the order ends up resting.
struct OrderRequest
{
    OrderType     type{ OrderType::Limit };
    TimeInForce   tif{ TimeInForce::GTC };
    Side          side{};
    Price         price{};    // ignored for market orders
    Quantity      quantity{};
    ClientOrderId client_order_id{};
};

// a resting order, as it lives in the pool. generation belongs to the slot,
// prev/next are the intrusive links of the price level's FIFO.
struct Order
{
    Price      price{};
    Quantity   quantity{};  // original size
    Quantity   remaining{}; // still open
    Generation generation{};
    Index      prev{ NIL };
    Index      next{ NIL };
    Side       side{};
};

struct PriceLevel
{
    Price         price{};
    Index         head{ NIL };
    Index         tail{ NIL };
    Volume        total_quantity{};
    std::uint32_t order_count{};
};

// read-only view of a level for callers (depth snapshots, printing)
struct LevelView
{
    Price         price{};
    Volume        quantity{};
    std::uint32_t orders{};
};

// read-only view of a resting order
struct OrderView
{
    Side     side{};
    Price    price{};
    Quantity quantity{};
    Quantity remaining{};
};

// one fill. the resting side carries its real handle; the aggressor gets a
// default (invalid) handle because handles only exist for resting orders.
struct Trade
{
    OrderHandle buy_order{};
    OrderHandle sell_order{};
    Price       price{};
    Quantity    quantity{};
    Side        aggressor{};
};

// names for any of these enums come from meta::enum_name (see meta.hpp)
enum class SubmitStatus : std::uint8_t {
    Accepted,                // fully filled, or the remainder is resting
    Unfilled,                // some quantity was dropped: market/IOC remainder, or FOK kill
    RejectedZeroQty,
    RejectedPriceOutOfRange, // outside the band a fixed-range book was built for
    RejectedUnknownOrder,    // modify on a stale or never-issued handle
    RejectedByRisk,          // pre-trade check said no, see risk.hpp
};

struct SubmitResult
{
    SubmitStatus status{};
    Quantity     filled_quantity{};
    // set only if a remainder rests. a fully filled order never had a slot,
    // so there is nothing to cancel.
    std::optional<OrderHandle> resting_handle{};

    [[nodiscard]] constexpr bool accepted() const noexcept
    {
        return status == SubmitStatus::Accepted;
    }

    explicit constexpr operator bool() const noexcept { return accepted(); }
};

} // namespace lob
