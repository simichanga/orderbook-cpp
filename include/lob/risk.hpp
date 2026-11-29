#pragma once

#include "lob/core.hpp"

#include <concepts>
#include <limits>

namespace lob {

// pre-trade risk check, run at the gateway before a request reaches the
// engine. it is a compile-time policy like TradeSink, so a real check is
// inlined into the gateway instead of costing an indirect call per order.
template <typename F>
concept RiskCheck = std::predicate<F&, const OrderRequest&>;

// approves everything
struct NoRiskCheck
{
    [[nodiscard]] static bool operator()(const OrderRequest&) noexcept { return true; }
};

// stateless per-order limits: a maximum order size and a price collar for
// limit orders. this is the "fat finger" layer; anything that needs state
// (position, open-order count, notional per client) would be a separate
// policy that also observes fills.
struct OrderLimits
{
    Quantity max_quantity{ std::numeric_limits<Quantity>::max() };
    Price    min_price{ std::numeric_limits<Price>::min() };
    Price    max_price{ std::numeric_limits<Price>::max() };

    [[nodiscard]] bool operator()(const OrderRequest& r) const noexcept
    {
        if (r.quantity > max_quantity) return false;
        if (r.type == OrderType::Limit && (r.price < min_price || r.price > max_price))
            return false;
        return true;
    }
};

} // namespace lob
