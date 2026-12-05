#pragma once

#include "lob/core.hpp"
#include "lob/market_data.hpp"
#include "lob/order_pool.hpp"
#include "lob/price_levels.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <optional>
#include <type_traits>
#include <utility>

namespace lob {

// the matching engine for one instrument. price-time priority: levels are
// visited best price first, orders within a level in arrival order.
//
// it knows nothing about clients, risk or sequencing (those sit in front of
// it, see gateway.hpp) and does no I/O. single-threaded: run one book per
// symbol per thread.
//
// Levels picks how each side stores its price levels (see price_levels.hpp).
// buy and sell logic is written once as `template <Side S>`; the side is
// turned into a template argument exactly once per call, in dispatch(), and
// nothing below that branches on side at runtime.
template <template <Side> class Levels = MapLevels>
    requires PriceLevels<Levels<Side::Buy>> && PriceLevels<Levels<Side::Sell>>
class BasicOrderBook
{
public:
    explicit BasicOrderBook(const BookConfig& cfg = {})
        : bids_{ cfg }, asks_{ cfg }
    {
        pool_.reserve(cfg.reserve_orders);
    }

    // ---- order entry ------------------------------------------------------

    // matches against the opposite side, streaming every fill to `sink`, then
    // rests, drops or kills the remainder according to type and tif. the
    // only allocation is pool or level growth when a remainder rests.
    template <TradeSink Sink = NullSink>
    SubmitResult submit(const OrderRequest& req, Sink&& sink = {})
    {
        assert_not_in_sink();
        return dispatch(req.side, [&]<Side S>() { return submit_side<S>(req, sink); });
    }

    // removes a resting order. false if the handle is stale.
    bool cancel(OrderHandle h)
    {
        assert_not_in_sink();
        if (!pool_.is_live(h)) return false;
        const Index idx{ h.index };
        dispatch(pool_[idx].side, [&]<Side S>() { remove<S>(idx); });
        return true;
    }

    // takes `by` off a resting order's open quantity without touching its
    // queue position, removing the order if nothing is left. this is both a
    // partial cancel and how a feed's "order executed" message is applied.
    // returns what is left (0 if the order is gone), nullopt for a stale handle.
    std::optional<Quantity> reduce(OrderHandle h, Quantity by)
    {
        assert_not_in_sink();
        if (!pool_.is_live(h)) return std::nullopt;
        const Index idx{ h.index };
        return dispatch(pool_[idx].side, [&]<Side S>() { return reduce_side<S>(idx, by); });
    }

    // changes a resting order's price and/or open quantity.
    //  - same price, smaller quantity: reduced in place, keeps its priority,
    //    same handle comes back.
    //  - anything else: cancel and resubmit as a new GTC limit order, which
    //    may trade and goes to the back of the queue. the old handle is dead.
    template <TradeSink Sink = NullSink>
    SubmitResult modify(OrderHandle h, Price new_price, Quantity new_quantity, Sink&& sink = {})
    {
        assert_not_in_sink();
        if (!pool_.is_live(h)) return { SubmitStatus::RejectedUnknownOrder };
        if (new_quantity == 0) return { SubmitStatus::RejectedZeroQty };

        const Order o = pool_[Index{ h.index }];
        if (new_price == o.price && new_quantity <= o.remaining)
        {
            if (new_quantity < o.remaining) reduce(h, o.remaining - new_quantity);
            return { SubmitStatus::Accepted, 0, h };
        }

        if (!accepts(o.side, new_price)) return { SubmitStatus::RejectedPriceOutOfRange };

        cancel(h);
        return submit({ .side = o.side, .price = new_price, .quantity = new_quantity }, sink);
    }

    // rests an order without matching it. this is for rebuilding a book from
    // an exchange feed, where the exchange already matched and an add is just
    // an add. regular order entry goes through submit().
    std::optional<OrderHandle> add_resting(Side side, Price price, Quantity quantity)
    {
        assert_not_in_sink();
        if (quantity == 0 || !accepts(side, price)) return std::nullopt;
        return dispatch(side, [&]<Side S>() { return rest<S>(price, quantity, quantity); });
    }

    // ---- queries ----------------------------------------------------------

    [[nodiscard]] std::optional<OrderView> find(OrderHandle h) const noexcept
    {
        assert_not_in_sink();
        if (!pool_.is_live(h)) return std::nullopt;
        const Order& o = pool_[Index{ h.index }];
        return OrderView{ o.side, o.price, o.quantity, o.remaining };
    }

    [[nodiscard]] std::optional<LevelView> best_bid() const noexcept { return top<Side::Buy>(); }
    [[nodiscard]] std::optional<LevelView> best_ask() const noexcept { return top<Side::Sell>(); }

    // visits one side's levels best-first. f takes a LevelView and may return
    // bool (false stops the walk) or void.
    template <Side S, typename F>
    void for_each_level(F&& f) const
    {
        assert_not_in_sink();
        levels<S>().for_each([&](const PriceLevel& l) {
            const LevelView v = view(l);
            if constexpr (std::is_same_v<std::invoke_result_t<F&, const LevelView&>, bool>)
                return f(v);
            else
                return f(v), true;
        });
    }

    template <Side S>
    [[nodiscard]] std::size_t level_count() const noexcept
    {
        assert_not_in_sink();
        return levels<S>().size();
    }

    [[nodiscard]] std::size_t order_count() const noexcept
    {
        assert_not_in_sink();
        return pool_.live_count();
    }

    [[nodiscard]] bool accepts(Side side, Price p) const noexcept
    {
        assert_not_in_sink();
        return dispatch(side, [&]<Side S>() { return levels<S>().accepts(p); });
    }

    // walks the whole book and checks its internal consistency: links agree
    // in both directions, level totals and counts match their orders, every
    // order sits on the right side at the right price, levels are strictly
    // ordered, and the live-order count adds up. O(orders); for tests and
    // debugging, not the hot path.
    [[nodiscard]] bool validate() const
    {
        assert_not_in_sink();
        std::size_t seen = 0;
        return validate_side<Side::Buy>(seen) && validate_side<Side::Sell>(seen) &&
               seen == pool_.live_count() && seen == pool_.count_occupied();
    }

private:
    Levels<Side::Buy>  bids_;
    Levels<Side::Sell> asks_;
    OrderPool          pool_;

    // true while a trade sink runs. the book is mid-match then (a level is
    // erased only after its last fill), so a sink must not call back into it,
    // and every public member asserts that in debug builds. the member is
    // there in release builds too, so the layout does not depend on NDEBUG.
    [[maybe_unused]] bool in_sink_{ false };

    void assert_not_in_sink() const noexcept
    {
        assert(!in_sink_ && "a trade sink called back into the book that is running it");
    }

    template <typename Sink>
    void call_sink(Sink& sink, const Trade& t)
    {
#ifndef NDEBUG
        // cleared on the way out even if the sink throws
        struct Scope
        {
            bool& flag;
            explicit Scope(bool& f) noexcept : flag{ f } { flag = true; }
            ~Scope() { flag = false; }
            Scope(const Scope&)            = delete;
            Scope& operator=(const Scope&) = delete;
        } scope{ in_sink_ };
#endif
        sink(t);
    }

    // the one place a runtime Side becomes a compile-time one
    template <typename F>
    static constexpr decltype(auto) dispatch(Side side, F&& f)
    {
        if (side == Side::Buy) return f.template operator()<Side::Buy>();
        return f.template operator()<Side::Sell>();
    }

    template <Side S>
    auto& levels(this auto& self) noexcept
    {
        if constexpr (S == Side::Buy) return self.bids_;
        else                          return self.asks_;
    }

    static constexpr LevelView view(const PriceLevel& l) noexcept
    {
        return { l.price, l.total_quantity, l.order_count };
    }

    template <Side S>
    std::optional<LevelView> top() const noexcept
    {
        assert_not_in_sink();
        const PriceLevel* l = levels<S>().best();
        return l ? std::optional{ view(*l) } : std::nullopt;
    }

    template <Side S, typename Sink>
    SubmitResult submit_side(const OrderRequest& req, Sink& sink)
    {
        if (req.quantity == 0)
            return { SubmitStatus::RejectedZeroQty };

        const bool is_market = req.type == OrderType::Market;
        if (!is_market && !levels<S>().accepts(req.price))
            return { SubmitStatus::RejectedPriceOutOfRange };

        // fill-or-kill: look before touching anything, so a kill leaves the
        // book exactly as it was
        if (req.tif == TimeInForce::FOK && matchable_quantity<S>(req) < req.quantity)
            return { SubmitStatus::Unfilled };

        Quantity remaining = req.quantity;
        match<S>(req, remaining, sink);
        const Quantity filled = req.quantity - remaining;

        if (remaining == 0)
            return { SubmitStatus::Accepted, filled };

        // market and IOC remainders never rest
        if (is_market || req.tif != TimeInForce::GTC)
            return { SubmitStatus::Unfilled, filled };

        return { SubmitStatus::Accepted, filled, rest<S>(req.price, req.quantity, remaining) };
    }

    template <Side S, typename Sink>
    void match(const OrderRequest& req, Quantity& remaining, Sink& sink)
    {
        auto&      book      = levels<OppositeSide<S>>();
        const bool is_market = req.type == OrderType::Market;

        while (remaining > 0)
        {
            PriceLevel* level = book.best();
            if (!level || (!is_market && !crosses<S>(req.price, level->price)))
                return;

            while (remaining > 0 && level->head != NIL)
            {
                const Index       idx     = level->head;
                Order&            resting = pool_[idx];
                const OrderHandle resting_h{ idx.value, resting.generation };

                const Quantity q = std::min(remaining, resting.remaining);
                remaining             -= q;
                resting.remaining     -= q;
                level->total_quantity -= q;

                const Trade t{
                    .buy_order  = S == Side::Buy  ? OrderHandle{} : resting_h,
                    .sell_order = S == Side::Sell ? OrderHandle{} : resting_h,
                    .price      = level->price,
                    .quantity   = q,
                    .aggressor  = S,
                };

                if (resting.remaining == 0)
                {
                    unlink(*level, idx);
                    pool_.free(idx);
                }
                call_sink(sink, t);
            }

            if (level->head == NIL)
                book.erase(*level);
        }
    }

    // how much of req could fill right now, capped at req.quantity
    template <Side S>
    Quantity matchable_quantity(const OrderRequest& req) const
    {
        const bool is_market = req.type == OrderType::Market;
        Volume     avail     = 0;
        levels<OppositeSide<S>>().for_each([&](const PriceLevel& l) {
            if (!is_market && !crosses<S>(req.price, l.price)) return false;
            avail += l.total_quantity;
            return avail < req.quantity;
        });
        return static_cast<Quantity>(std::min<Volume>(avail, req.quantity));
    }

    // takes a pool slot, then finds or creates the level, and either step can
    // allocate. a throw from the level after the slot is taken would leave a
    // live slot that no level links to, so this is noexcept: running out of
    // memory here ends the process instead of leaving a corrupt book. that is
    // the right call for an engine anyway (recover from the journal, don't
    // trade on a damaged book) until it stops allocating after construction.
    template <Side S>
    OrderHandle rest(Price price, Quantity original, Quantity remaining) noexcept
    {
        const OrderHandle h = pool_.alloc(Order{
            .price     = price,
            .quantity  = original,
            .remaining = remaining,
            .side      = S,
        });
        PriceLevel& level = levels<S>().get_or_create(price);
        link_back(level, Index{ h.index });
        level.total_quantity += remaining;
        return h;
    }

    template <Side S>
    void remove(Index idx)
    {
        PriceLevel* level = levels<S>().find(pool_[idx].price);
        assert(level && "live order without a level");
        level->total_quantity -= pool_[idx].remaining;
        unlink(*level, idx);
        pool_.free(idx);
        if (level->head == NIL)
            levels<S>().erase(*level);
    }

    template <Side S>
    Quantity reduce_side(Index idx, Quantity by)
    {
        Order& o = pool_[idx];
        if (by >= o.remaining)
        {
            remove<S>(idx);
            return 0;
        }
        PriceLevel* level = levels<S>().find(o.price);
        assert(level);
        o.remaining           -= by;
        level->total_quantity -= by;
        return o.remaining;
    }

    void link_back(PriceLevel& level, Index idx) noexcept
    {
        Order& o = pool_[idx];
        o.prev   = level.tail;
        o.next   = NIL;
        if (level.tail != NIL) pool_[level.tail].next = idx;
        else                   level.head = idx;
        level.tail = idx;
        ++level.order_count;
    }

    void unlink(PriceLevel& level, Index idx) noexcept
    {
        const Order& o = pool_[idx];
        if (o.prev != NIL) pool_[o.prev].next = o.next;
        else               level.head = o.next;
        if (o.next != NIL) pool_[o.next].prev = o.prev;
        else               level.tail = o.prev;
        --level.order_count;
    }

    template <Side S>
    bool validate_side(std::size_t& seen) const
    {
        bool                 ok = true;
        std::optional<Price> prev_price;
        levels<S>().for_each([&](const PriceLevel& l) {
            if (prev_price && !is_better<S>(*prev_price, l.price)) ok = false;
            prev_price = l.price;

            if (l.head == NIL || l.order_count == 0) ok = false;

            Volume        total = 0;
            std::uint32_t count = 0;
            Index         prev  = NIL;
            for (Index i = l.head; i != NIL; i = pool_[i].next)
            {
                const Order& o = pool_[i];
                if (o.prev != prev || o.side != S || o.price != l.price ||
                    o.remaining == 0 || o.remaining > o.quantity)
                    ok = false;
                total += o.remaining;
                ++count;
                prev = i;
                if (count > pool_.capacity()) { ok = false; break; } // cycle
            }
            if (prev != l.tail || total != l.total_quantity || count != l.order_count)
                ok = false;
            seen += count;
            return ok;
        });
        return ok;
    }
};

using OrderBook       = BasicOrderBook<MapLevels>;
using VectorOrderBook = BasicOrderBook<VectorLevels>;
using TickOrderBook   = BasicOrderBook<TickLevels>;

} // namespace lob
