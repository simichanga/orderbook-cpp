#include <print>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>
#include <optional>
#include <algorithm>
#include <utility>
#include <type_traits>
#include <functional>
#include <concepts>

template <typename Tag, typename Rep>
struct StrongId
{
    Rep value{};

    friend constexpr bool operator==(StrongId, StrongId) = default;
    friend constexpr auto operator<=>(StrongId, StrongId) = default;
};

struct OrderIdTag {};
struct IndexTag {};

using OrderId = StrongId<OrderIdTag, std::uint64_t>;
using Index   = StrongId<IndexTag,   std::uint32_t>;

using Price    = std::int64_t;
using Quantity = std::uint32_t;
using Generation = std::uint32_t;

// hash so OrderId can key an unordered_map
template <typename Tag, typename Rep>
struct std::hash<StrongId<Tag, Rep>>
{
    std::size_t operator()(StrongId<Tag, Rep> id) const noexcept
    {
        return std::hash<Rep>{}(id.value);
    }
};

inline constexpr Index NIL{ static_cast<std::uint32_t>(-1) };

enum class Side { Buy, Sell };

enum class OrderType { Limit, Market };

template <Side S>
inline constexpr Side OppositeSide = (S == Side::Buy) ? Side::Sell : Side::Buy;

// opaque handle the engine hands back from submit(). it locates a pool slot AND carries the generation that slot had when the order was created, so a stale handle (order since filled or cancelled, slot reused) is detected by a single integer compare; no hash lookup, no map; packs into 64 bits.
struct OrderHandle
{
    std::uint32_t index { static_cast<std::uint32_t>(-1) };
    Generation generation{};

    friend constexpr bool operator == (OrderHandle, OrderHandle) = default;

    [[nodiscard]] constexpr std::uint64_t bits() const noexcept
    {
        return (static_cast<std::uint64_t>(generation) << 32) | index;
    }

    [[nodiscard]] static constexpr OrderHandle from_bits(std::uint64_t b) noexcept
    {
        return {
            static_cast<std::uint32_t>(b & 0xFFFF'FFFFu),
            static_cast<std::uint32_t>(b >> 32)
        };
    }
};

enum class TimeInForce { GTC, IOC, FOK };

// what a caller is allowed to describe; no id, the engine issues the handle
struct OrderRequest
{
    OrderType type{ OrderType::Limit }; // defaults keep existing call sites working
    TimeInForce tif{ TimeInForce::GTC };
    Side     side{};
    Price    price{};
    Quantity quantity{};
};

// what lives in the pool
// generation is owned by the pool slot, not the order
// links are internal, only list helpers touch them
struct Order
{
    OrderType type{ OrderType::Limit };
    Side     side{};
    Price    price{};
    Quantity quantity{};
    Quantity remaining_quantity{};
    Generation generation{};

    Index prev{NIL};
    Index next{NIL};
};

struct PriceLevel
{
    Index    head{NIL};
    Index    tail{NIL};
    Quantity total_quantity{};
};

using BidBook = std::map<Price, PriceLevel, std::greater<>>;
using AskBook = std::map<Price, PriceLevel>;

// a trade references the two sides by handle
struct Trade
{
    OrderHandle  buy_order{};
    OrderHandle  sell_order{};
    Price    price{};
    Quantity quantity{};
};

// outcome of a submit: distinguishes "rejected" from "accepted, matched nothing"
enum class SubmitStatus {
  Accepted,
  RejectedZeroQty,
  Unfilled, // marker order with remainder after book exhaust (nothing rests)
};

struct SubmitResult {
    SubmitStatus status{};
    Quantity filled_quantity{};
    // present if a remainder rests on the book
    // a fully filled order has no live slot and therefore no cancellable handle
    std::optional<OrderHandle> resting_handle{};

    [[nodiscard]] constexpr bool accepted() const noexcept
    {
        return status == SubmitStatus::Accepted;
    }

    explicit constexpr operator bool() const noexcept { return accepted(); }
};

// a trade sink is anything callable with a Trade. this is the hot-path extension point: it is invoked once per fill, inline, no allocation
template <typename F>
concept TradeSink = std::invocable<F&, const Trade&>;

// a sink that ignores every trade; used by callers that only want the result
struct NullSink
{
  void operator () (const Trade&) const noexcept {}
};

template <typename T>
concept PoolStorable =
    std::is_trivially_copyable_v<T> &&
    std::is_trivially_destructible_v<T>;

// contiguous slab with a free list and per slot generations
// handles are { index, generation }
// a handle is live if the slot still carries its generation
// slot reuse bumps the generation, invalidating stale handles
// single writer by design, no atomics; each shard's pool is owned by one thread so generation bumps never race
class OrderPool
{
    static_assert(PoolStorable<Order>,
                  "Order must stay trivially copyable/ destructible for the slab");
public:
    // allocate a slot for `order`, stamping it with the slot's current generation
    // returns the handle the caller should hold
    OrderHandle alloc(Order order)
    {
        Index idx;
        if (free_head_ != NIL)
        {
            idx = free_head_;
            free_head_ = slab_[idx.value].next;
            const Generation g = slab_[idx.value].generation; // survives free()
            slab_[idx.value] = order;
            slab_[idx.value].generation = g;
        }
        else
        {
            idx = Index{ static_cast<std::uint32_t>(slab_.size()) };
            order.generation = 0;
            slab_.push_back(order);
        }
        return { idx.value, slab_[idx.value].generation };
    }

    void free(Index idx) {
        // bump generation so any lingering handle to this slot is now stale
        ++slab_[idx.value].generation;
        // poison the freed node in debug builds
#ifndef NDEBUG
        slab_[idx.value].prev = NIL;
#endif
        slab_[idx.value].next = free_head_;
        free_head_ = idx;
    }

    // true if the handle still refers to the order it was issued for
    [[nodiscard]] bool is_live(OrderHandle h) const
    {
        return h.index < slab_.size() && slab_[h.index].generation == h.generation;
    }

    Order &operator[](Index i) { return slab_[i.value]; }
    const Order &operator[](Index i) const { return slab_[i.value]; }

private:
    std::vector<Order> slab_;
    Index              free_head_{NIL};
};

class OrderBook
{
public:
    // hot-path: match against the book, streaming each fill to `sink`
    // no allocation occurs here beyond whatever the sink itself chooses to do
    template <TradeSink Sink>
    SubmitResult submit(OrderRequest request, Sink&& sink)
    {
        if (request.quantity == 0)
            return { SubmitStatus::RejectedZeroQty, 0, std::nullopt };

        if (request.tif == TimeInForce::FOK)
        {
            Quantity avail = request.side == Side::Buy
                ? matchable_quantity<Side::Buy>(request.type, request.price, request.quantity)
                : matchable_quantity<Side::Sell>(request.type, request.price, request.quantity);
            if (avail < request.quantity)
                return { SubmitStatus::Unfilled, 0, std::nullopt };
        }

        Order incoming{
            .type               = request.type,
            .side               = request.side,
            .price              = request.price,
            .quantity           = request.quantity,
            .remaining_quantity = request.quantity,
        };

        const Quantity original = incoming.remaining_quantity;

        std::optional<OrderHandle> handle =
            request.side == Side::Buy
                ? match<Side::Buy>(incoming, sink)
                : match<Side::Sell>(incoming, sink);

        if (request.tif == TimeInForce::IOC && handle)
        {
            cancel(*handle);
            handle.reset();
        }

        const Quantity filled = original - incoming.remaining_quantity;

        // market order with leftover; nothing rested, tell the caller it's unfilled
        const bool market_remainder = request.type == OrderType::Market && incoming.remaining_quantity > 0;

        return { market_remainder ? SubmitStatus::Unfilled : SubmitStatus::Accepted, filled, handle };
    }

    // convenience overload; no sink, just the result; fills are discarde
    SubmitResult submit(OrderRequest request)
    {
        return submit(request, NullSink{});
    }

    // cancel by handle
    // a stale handle (already filled/ cancelled) is rejected by the generation check
    // a single integer compare, no lookup
    bool cancel(OrderHandle h)
    {
        if (!pool_.is_live(h))
            return false;

        Index idx    = Index{ h.index };
        Order& order = pool_[idx];

        return order.side == Side::Buy
            ? remove<Side::Buy>(order.price, idx)
            : remove<Side::Sell>(order.price, idx);
    }

    void print() const
    {
        std::println("========== ORDER BOOK ==========");
        std::println("ASKS");
        for (const auto& [price, level] : asks_)
            std::println("{:>8} | {}", price, level.total_quantity);

        std::println("-------------------------------");
        std::println("BIDS");
        for (const auto& [price, level] : bids_)
            std::println("{:>8} | {}", price, level.total_quantity);
        std::println();
    }

private:
    BidBook   bids_;
    AskBook   asks_;
    OrderPool pool_;

    template <Side S, typename Self>
    auto&& book(this Self&& self)
    {
        if constexpr (S == Side::Buy)
            return std::forward<Self>(self).bids_;
        else
            return std::forward<Self>(self).asks_;
    }

    template <Side S>
    std::optional<Price> best_price() const
    {
        const auto& b = book<S>();
        if (b.empty())
            return std::nullopt;
        return b.begin()->first;
    }

    template <Side S>
    bool can_match(OrderType type, Price incoming_price) const
    {
        auto resting = best_price<OppositeSide<S>>();
        if (!resting) return false; // empty book; nothing to match
        if (type == OrderType::Market) return true; // market crosses any resting price
        if constexpr (S == Side::Buy)
            return incoming_price >= *resting;
        else
            return incoming_price <= *resting;
    }

    // returns the resting handle if a remainder was inserted, else nullopt
    template <Side S, TradeSink Sink>
    std::optional<OrderHandle> match(Order& incoming, Sink&& sink)
    {
        auto& opposite = book<OppositeSide<S>>();

        while (incoming.remaining_quantity > 0 && can_match<S>(incoming.type, incoming.price))
        {
            auto   level_it = opposite.begin();
            auto&  level    = level_it->second;
            Index  rest_idx = level.head;
            Order& resting  = pool_[rest_idx];

            OrderHandle resting_h{ rest_idx.value, resting.generation };

            Trade t = execute_trade<S>(incoming, resting, resting_h);
            const bool resting_exhausted = resting.remaining_quantity == 0;
            level.total_quantity -= t.quantity;
            sink(t); // stream the fill

            if (resting_exhausted)
            {
                unlink(level, rest_idx);
                pool_.free(rest_idx);
            }
            if (level.head == NIL)
                opposite.erase(level_it);
        }

        // a market order never rests; any remainder is simply dropped
        if (incoming.type == OrderType::Market)
            return std::nullopt;

        return insert<S>(incoming);
    }

    template <Side S>
    static Trade execute_trade(Order& incoming, Order& resting, OrderHandle resting_h)
    {
        Quantity traded = std::min(incoming.remaining_quantity,
                                   resting.remaining_quantity);
        incoming.remaining_quantity -= traded;
        resting.remaining_quantity  -= traded;

        // the aggressor's handle isn't issued until/ unless it rests, so for the
        // trade report we use a sentinel handle for the aggressor side
        // the resting side's handle is real
        // if I later need a stable aggressor id in reports, I hope I won't forget to
        // issue it at ingress and thread it through there
        OrderHandle incoming_h{}; // sentinel: aggressor not resting (yet)

        return Trade{
            .buy_order  = (S == Side::Buy) ? incoming_h : resting_h,
            .sell_order = (S == Side::Sell) ? incoming_h : resting_h,
            .price      = resting.price,
            .quantity   = traded
        };
    }

    template <Side S>
    Quantity matchable_quantity(OrderType type, Price price, Quantity want) const
    {
        auto& opposite = book<OppositeSide<S>>();
        Quantity avail = 0;
        for (const auto& [lvl_price, level] : opposite)
        {
            bool crosses = (type == OrderType::Market) ||
                (S == Side::Buy ? price >= lvl_price : price <= lvl_price);
            if (!crosses) break;
            avail += level.total_quantity;
            if (avail >= want) return want;
        }
        return avail;
    }

    template <Side S>
    std::optional<OrderHandle> insert(const Order& order)
    {
        if (order.remaining_quantity == 0)
            return std::nullopt;

        OrderHandle h = pool_.alloc(order);
        Index idx = Index{ h.index };

        auto& level = book<S>()[order.price];
        link_back(level, idx);
        level.total_quantity += order.remaining_quantity;
        return h;
    }

    template <Side S>
    bool remove(Price price, Index idx)
    {
        auto& b  = book<S>();
        auto  it = b.find(price);
        if (it == b.end())
            return false;

        auto& level = it->second;
        level.total_quantity -= pool_[idx].remaining_quantity;
        unlink(level, idx);
        pool_.free(idx);

        if (level.head == NIL)
            b.erase(it);

        return true;
    }

    void link_back(PriceLevel& level, Index idx)
    {
        Order& order = pool_[idx];
        order.prev = level.tail;
        order.next = NIL;

        if (level.tail != NIL)
            pool_[level.tail].next = idx;
        else
            level.head = idx;

        level.tail = idx;
    }

    void unlink(PriceLevel& level, Index idx)
    {
        Order& order = pool_[idx];

        if (order.prev != NIL) pool_[order.prev].next = order.next;
        else                   level.head = order.next;

        if (order.next != NIL) pool_[order.next].prev = order.prev;
        else                   level.tail = order.prev;
    }


};

int main()
{
    OrderBook book{};

    auto h1 = book.submit({ .side = Side::Buy,  .price = 99,  .quantity = 10 });
    book.submit({ .side = Side::Buy,  .price = 99,  .quantity = 5  });
    book.submit({ .side = Side::Buy,  .price = 98,  .quantity = 8  });

    auto h4 = book.submit({ .side = Side::Sell, .price = 101, .quantity = 12 });
    book.submit({ .side = Side::Sell, .price = 102, .quantity = 3  });
    book.submit({ .side = Side::Sell, .price = 101, .quantity = 6  });

    book.print();

    std::println("--- submit crossing sell @ 99 x 12 ---");
    auto result = book.submit(
        { .side = Side::Sell, .price = 99, .quantity = 12 },
        [&](const Trade& t)
        {
            std::println("  fill: buy[{}] / sell[{}] @ {} x {}",
                         t.buy_order.bits(), t.sell_order.bits(),
                         t.price, t.quantity);
        });
    std::println("  filled={} resting={}",
                 result.filled_quantity, result.resting_handle.has_value());
    std::println();

    // h1 was fully consumed -> its handle is now stale; cancel must fail
    std::println("cancel h1 (should be stale) -> {}",
                 book.cancel(*h1.resting_handle));

    book.print();

    // h4 still rests -> cancel succeeds exactly once
    std::println("cancel h4 -> {}", book.cancel(*h4.resting_handle));
    std::println("cancel h4 again -> {}", book.cancel(*h4.resting_handle));
    book.print();

    // market buy sweeps best asks (101 x18 then would need 102): fills 18 @ 101, 2 @ 102.
    std::println("--- market buy x 20 ---");
    auto mkt = book.submit(
        { .type = OrderType::Market, .side = Side::Buy, .quantity = 20 },
        [&](const Trade& t) {
            std::println("  fill @ {} x {}", t.price, t.quantity);
        });
    std::println("  status={} filled={}",
                 static_cast<int>(mkt.status), mkt.filled_quantity);

    // market order that can't fully fill: remainder dropped, status Unfilled.
    std::println("--- market sell x 999 (drains bids) ---");
    auto big = book.submit(
        { .type = OrderType::Market, .side = Side::Sell, .quantity = 999 },
        [&](const Trade&) {});
    std::println("  status={} filled={} (remainder dropped)",
                 static_cast<int>(big.status), big.filled_quantity);
}
