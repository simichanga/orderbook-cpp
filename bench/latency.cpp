// per-operation latency of the book under a synthetic but book-shaped
// workload, for each level storage.
//
// workload (fixed seed, identical for every storage):
//   - the book starts with 50 levels a side, 20 orders a level, around 10000
//   - 60% passive adds, priced 1 + Exp(mean 6) ticks behind the touch on
//     their own side, so most land at or near the top of the book
//   - 30% cancels of a random live order
//   - 10% marketable IOC orders priced 0-2 ticks through the touch; these
//     are the "match" rows and usually take 1-3 resting orders
//   - adds turn into cancels once 20k orders rest, which keeps the book at
//     a steady size
//
// each op is timed on its own (rdtsc, see support/latency.hpp). the inputs
// for an op (which handle, which price) are worked out before the timer
// starts so the RNG and bookkeeping are not measured. a second pass over the
// same op stream with the timers compiled out gives throughput; it still
// does the harness bookkeeping, so it understates the engine a little.

#include "latency.hpp"

#include "lob/meta.hpp"
#include "lob/order_book.hpp"

#include <cstdint>
#include <cstdlib>
#include <print>
#include <random>
#include <string_view>
#include <unordered_set>
#include <vector>

using namespace lob;
using namespace lob::bench;

namespace {

constexpr Price       kMid          = 10'000;
constexpr int         kPrefillLevels = 50;
constexpr int         kPrefillPerLevel = 20;
constexpr std::size_t kTargetOrders = 20'000;

enum class Kind : std::uint8_t { Add, Cancel, Match };

struct Op
{
    Kind     kind;
    Side     side;
    int      offset;   // ticks from the touch
    Quantity qty;
    double   pick;     // [0,1): which live order to cancel
};

std::vector<Op> make_ops(std::size_t n, std::uint64_t seed)
{
    std::mt19937_64                         rng{ seed };
    std::uniform_real_distribution<double>  u{ 0.0, 1.0 };
    std::exponential_distribution<double>   depth{ 1.0 / 6 };
    std::uniform_int_distribution<Quantity> qty{ 1, 100 };
    std::uniform_int_distribution<int>      through{ 0, 2 };

    std::vector<Op> ops;
    ops.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        const double r    = u(rng);
        const Side   side = u(rng) < 0.5 ? Side::Buy : Side::Sell;
        if (r < 0.60)
            ops.push_back({ Kind::Add, side, 1 + std::min(100, static_cast<int>(depth(rng))), qty(rng), 0 });
        else if (r < 0.90)
            ops.push_back({ Kind::Cancel, side, 0, 0, u(rng) });
        else
            ops.push_back({ Kind::Match, side, through(rng), qty(rng) * 2, 0 });
    }
    return ops;
}

// remembers which resting orders a match touched, so the harness can tell
// afterwards (untimed) which of its handles died, without ever calling
// find() on an order right before timing its cancel (that would warm the
// order's cache line and flatter the cancel number)
struct Fills
{
    std::uint64_t            fills = 0;
    std::vector<OrderHandle> hit;
    Fills() { hit.reserve(4096); }
    void operator()(const Trade& t)
    {
        ++fills;
        hit.push_back(t.aggressor == Side::Buy ? t.sell_order : t.buy_order);
    }
};

template <typename Book>
Book make_book()
{
    BookConfig cfg{ .min_price = kMid - 5'000, .max_price = kMid + 5'000,
                    .reserve_orders = 64 * 1024, .reserve_levels = 1024 };
    return Book{ cfg };
}

// runs the op stream; Timed = record every op into the histograms
template <typename Book, bool Timed>
struct Runner
{
    Book                     book = make_book<Book>();
    std::vector<OrderHandle>          live;
    std::unordered_set<std::uint64_t> dead; // filled away, still in `live`
    Fills                             sink;
    Histogram                h_add, h_cancel, h_match;

    void prefill()
    {
        for (int l = 1; l <= kPrefillLevels; ++l)
            for (int k = 0; k < kPrefillPerLevel; ++k)
            {
                live.push_back(*book.submit({ .side = Side::Buy, .price = kMid - l, .quantity = 50 }).resting_handle);
                live.push_back(*book.submit({ .side = Side::Sell, .price = kMid + l, .quantity = 50 }).resting_handle);
            }
    }

    Price touch(Side side) const
    {
        const auto l = side == Side::Buy ? book.best_bid() : book.best_ask();
        return l ? l->price : (side == Side::Buy ? kMid - 1 : kMid + 1);
    }

    void cancel_one(double pick, bool record)
    {
        while (!live.empty())
        {
            const std::size_t i = static_cast<std::size_t>(pick * static_cast<double>(live.size()));
            const OrderHandle h = live[i];
            live[i] = live.back();
            live.pop_back();
            if (dead.erase(h.bits())) continue;

            const auto t0 = record ? start_ticks() : 0;
            book.cancel(h);
            if (record) h_cancel.record(stop_ticks() - t0);
            return;
        }
    }

    void after_match()
    {
        for (OrderHandle h : sink.hit)
            if (!book.find(h)) dead.insert(h.bits());
        sink.hit.clear();
    }

    void run(const std::vector<Op>& ops, std::size_t warmup)
    {
        for (std::size_t i = 0; i < ops.size(); ++i)
        {
            const Op&  op     = ops[i];
            const bool record = Timed && i >= warmup;
            Kind       kind   = op.kind;
            if (kind == Kind::Add && book.order_count() >= kTargetOrders) kind = Kind::Cancel;

            switch (kind)
            {
                case Kind::Add:
                {
                    // passive: behind our own touch, never through the other side
                    const Price best_own = touch(op.side);
                    const Price price    = op.side == Side::Buy ? best_own - op.offset + 1 : best_own + op.offset - 1;
                    const Price other    = touch(op.side == Side::Buy ? Side::Sell : Side::Buy);
                    const Price safe     = op.side == Side::Buy ? std::min(price, other - 1) : std::max(price, other + 1);
                    const OrderRequest req{ .side = op.side, .price = safe, .quantity = op.qty };

                    const auto t0 = record ? start_ticks() : 0;
                    const auto r  = book.submit(req, sink);
                    if (record) h_add.record(stop_ticks() - t0);
                    if (r.resting_handle) live.push_back(*r.resting_handle);
                    break;
                }
                case Kind::Cancel:
                    cancel_one(op.pick, record);
                    break;
                case Kind::Match:
                {
                    const Side  other = op.side == Side::Buy ? Side::Sell : Side::Buy;
                    const Price p     = op.side == Side::Buy ? touch(other) + op.offset : touch(other) - op.offset;
                    const OrderRequest req{ .tif = TimeInForce::IOC, .side = op.side, .price = p, .quantity = op.qty };

                    const auto t0 = record ? start_ticks() : 0;
                    book.submit(req, sink);
                    if (record) h_match.record(stop_ticks() - t0);
                    after_match();
                    break;
                }
            }
        }
    }
};

void print_row(std::string_view what, Summary s)
{
    std::println("  {:<8} {:>9} {:>7.0f} {:>7.0f} {:>7.0f} {:>7.0f} {:>8.0f} {:>9.0f} {:>9.0f}", what, s.count, s.mean,
                 s.p50, s.p90, s.p99, s.p999, s.p9999, s.max);
}

template <typename Book>
void bench_one(std::string_view name, const std::vector<Op>& ops, std::size_t warmup, double tpn)
{
    // timed pass
    Runner<Book, true> timed;
    timed.prefill();
    timed.run(ops, warmup);

    // throughput pass over the same stream, no per-op timer
    Runner<Book, false> fast;
    fast.prefill();
    const auto t0 = now_ticks();
    fast.run(ops, ops.size());
    const double secs = static_cast<double>(now_ticks() - t0) / tpn / 1e9;

    std::println("{} (end state: {} orders, {} bid levels, {} ask levels, valid={})", name, timed.book.order_count(),
                 timed.book.template level_count<Side::Buy>(), timed.book.template level_count<Side::Sell>(),
                 timed.book.validate());
    std::println("  {:<8} {:>9} {:>7} {:>7} {:>7} {:>7} {:>8} {:>9} {:>9}", "op", "count", "mean", "p50", "p90", "p99",
                 "p99.9", "p99.99", "max");
    print_row("add", summarize(timed.h_add, tpn));
    print_row("cancel", summarize(timed.h_cancel, tpn));
    print_row("match", summarize(timed.h_match, tpn));
    std::println("  throughput, untimed: {:.1f} M ops/s ({} ops in {:.3f} s, {} fills)\n",
                 static_cast<double>(ops.size()) / secs / 1e6, ops.size(), secs, fast.sink.fills);
}

} // namespace

int main(int argc, char** argv)
{
    const std::size_t n      = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
    const std::size_t warmup = n / 10;
    const int         cpu    = argc > 2 ? std::atoi(argv[2]) : -1;

    if (cpu >= 0 && !pin_to_cpu(cpu)) std::println("warning: could not pin to cpu {}", cpu);

    const double tpn = calibrate_ticks_per_ns();
    std::println("ops: {} (+{} warmup), tsc: {:.3f} ticks/ns, timer overhead: {:.1f} ns (included below)",
                 n - warmup, warmup, tpn, static_cast<double>(timer_overhead_ticks()) / tpn);
    std::println("latencies in ns\n");

    const auto ops = make_ops(n, 0xC0FFEE);
    bench_one<OrderBook>("MapLevels (std::map)", ops, warmup, tpn);
    bench_one<VectorOrderBook>("VectorLevels (sorted vector, best at back)", ops, warmup, tpn);
    bench_one<TickOrderBook>("TickLevels (flat array + bitmap)", ops, warmup, tpn);
}
