// replays an ITCH 5.0 file through FeedBooks and reports throughput and
// per-message apply latency.
//
//   itch_replay <file> [--levels map|vector] [--symbol AAPL] [--dump N]
//               [--until HH:MM:SS] [--no-timing] [--cpu N]
//
// --until stops at the first message stamped at or after that time (ITCH
// timestamps are nanoseconds since midnight, US Eastern), which is how to
// look at a book mid-session; by the close every book is empty.
//
// the file must be uncompressed (gunzip the Nasdaq sample first).
//
// "apply latency" is the time to hand one decoded message to FeedBooks:
// the order-ref hash lookup plus the book operation. decoding and file I/O
// are outside the timed region; they are in the throughput number.

#include "latency.hpp"

#include "lob/itch.hpp"
#include "lob/itch_books.hpp"
#include "lob/itch_format.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

using namespace lob;
using namespace lob::itch;
using namespace lob::bench;

namespace {

struct Options
{
    const char*      path   = nullptr;
    std::string_view levels = "map";
    std::string_view symbol;
    std::uint64_t    dump   = 0;
    bool             timing = true;
    int              cpu    = -1;
    std::uint64_t    until  = ~std::uint64_t{ 0 }; // ns since midnight
};

std::uint64_t parse_time(std::string_view t)
{
    unsigned h = 0, m = 0, s = 0;
    if (std::sscanf(std::string{ t }.c_str(), "%u:%u:%u", &h, &m, &s) < 2)
    {
        std::println(stderr, "--until wants HH:MM[:SS]");
        std::exit(2);
    }
    return ((h * 60ull + m) * 60ull + s) * 1'000'000'000ull;
}

// times each order message as it is applied; everything else is forwarded
template <typename Book>
struct TimedFeed
{
    FeedBooks<Book>& feed;
    bool             timing;
    std::uint64_t    until;
    bool             stopped = false;
    std::uint64_t    last_ns = 0;
    // index by message type letter
    std::array<Histogram*, 128> hist{};

    [[nodiscard]] bool done() const noexcept { return stopped; }

    template <typename M>
        requires HandlesMessage<FeedBooks<Book>, M>
    void operator()(const M& m)
    {
        if (stopped || m.header.timestamp.ns >= until)
        {
            stopped = true;
            return;
        }
        last_ns = m.header.timestamp.ns;
        Histogram* h = hist[static_cast<unsigned char>(M::kType)];
        if (timing && h)
        {
            const auto t0 = start_ticks();
            feed(m);
            h->record(stop_ticks() - t0);
        }
        else
            feed(m);
    }
};

// prints the first N messages of any type, then stops caring
struct Dumper
{
    std::uint64_t left;
    void operator()(const auto& m)
    {
        if (left) { std::println("{}", describe(m)); --left; }
    }
    [[nodiscard]] bool done() const noexcept { return left == 0; }
};

template <typename Handler>
bool done(const Handler& h)
{
    if constexpr (requires { h.done(); }) return h.done();
    else return false;
}

template <typename Handler>
std::uint64_t read_file(const char* path, Handler& h, ParseStats& total)
{
    std::FILE* f = std::fopen(path, "rb");
    if (!f)
    {
        std::println(stderr, "cannot open {}", path);
        std::exit(1);
    }
    std::vector<std::uint8_t> buf(64 << 20);
    std::size_t               have  = 0;
    std::uint64_t             bytes = 0;
    for (;;)
    {
        const std::size_t got = std::fread(buf.data() + have, 1, buf.size() - have, f);
        bytes += got;
        have += got;
        const ParseStats s = parse(std::span{ buf.data(), have }, h);
        total.messages += s.messages;
        total.decoded += s.decoded;
        total.malformed += s.malformed;
        std::memmove(buf.data(), buf.data() + s.consumed, have - s.consumed);
        have -= s.consumed;
        if (got == 0) break;
        if (done(h)) break;
    }
    std::fclose(f);
    if (have && !done(h)) std::println(stderr, "warning: {} trailing bytes are not a complete message", have);
    return bytes;
}

template <typename Book>
int run(const Options& opt)
{
    const double tpn = opt.timing ? calibrate_ticks_per_ns() : 1.0;

    FeedBooks<Book> feed;
    Histogram       h_add, h_exec, h_cancel, h_delete, h_replace;
    TimedFeed<Book> timed{ feed, opt.timing, opt.until };
    timed.hist['A'] = timed.hist['F'] = &h_add;
    timed.hist['E'] = timed.hist['C'] = &h_exec;
    timed.hist['X'] = &h_cancel;
    timed.hist['D'] = &h_delete;
    timed.hist['U'] = &h_replace;

    ParseStats total;
    const auto t0    = std::chrono::steady_clock::now();
    const auto bytes = read_file(opt.path, timed, total);
    const auto secs  = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::println("file        {} ({:.2f} GB)", opt.path, static_cast<double>(bytes) / 1e9);
    std::println("levels      {}", opt.levels);
    std::println("messages    {} read, {} applied to books, {} malformed", total.messages, total.decoded, total.malformed);
    if (timed.stopped)
    {
        const auto s = timed.last_ns / 1'000'000'000;
        std::println("stopped     at {:02}:{:02}:{:02} (--until)", s / 3600, s / 60 % 60, s % 60);
    }
    std::println("wall time   {:.2f} s, {:.1f} M msg/s{}", secs, static_cast<double>(total.messages) / secs / 1e6,
                 opt.timing ? " (with per-message timing on)" : "");

    const FeedStats& st = feed.stats();
    std::println("order flow  adds {}, executions {}, cancels {}, deletes {}, replaces {}", st.adds, st.executions,
                 st.cancels, st.deletes, st.replaces);
    std::println("            unknown refs {}, rejected adds {}, orders resting at end {}", st.unknown_refs,
                 st.rejected, feed.live_orders());

    std::size_t books = 0, invalid = 0, crossed = 0, max_levels = 0;
    feed.for_each_book([&](std::uint16_t, const Book& b) {
        ++books;
        if (!b.validate()) ++invalid;
        const auto bid = b.best_bid(), ask = b.best_ask();
        if (bid && ask && bid->price >= ask->price) ++crossed;
        max_levels = std::max({ max_levels, b.template level_count<Side::Buy>(), b.template level_count<Side::Sell>() });
    });
    std::println("books       {} symbols, {} failed validate(), {} crossed at end, deepest side {} levels\n", books,
                 invalid, crossed, max_levels);

    if (opt.timing)
    {
        std::println("apply latency, ns (timer overhead {:.1f} ns included)", static_cast<double>(timer_overhead_ticks()) / tpn);
        std::println("  {:<8} {:>11} {:>6} {:>6} {:>6} {:>6} {:>7} {:>7} {:>9}", "message", "count", "mean", "p50", "p90",
                     "p99", "p99.9", "p99.99", "max");
        auto row = [&](std::string_view name, Histogram& h) {
            const Summary s = summarize(h, tpn);
            std::println("  {:<8} {:>11} {:>6.0f} {:>6.0f} {:>6.0f} {:>6.0f} {:>7.0f} {:>7.0f} {:>9.0f}", name, s.count,
                         s.mean, s.p50, s.p90, s.p99, s.p999, s.p9999, s.max);
        };
        row("add", h_add);
        row("execute", h_exec);
        row("cancel", h_cancel);
        row("delete", h_delete);
        row("replace", h_replace);
        std::println();
    }

    if (!opt.symbol.empty())
    {
        const int loc = feed.locate_of(opt.symbol);
        const Book* b = loc >= 0 ? feed.find_book(static_cast<std::uint16_t>(loc)) : nullptr;
        if (!b)
            std::println("{}: no book", opt.symbol);
        else
        {
            std::println("{} when the replay stopped (top 5 levels)", opt.symbol);
            auto print_side = [](const char* name, const auto& l) {
                std::println("  {} {:>10}.{:04} x {:>8} ({} orders)", name, l.price / 10'000, l.price % 10'000,
                             l.quantity, l.orders);
            };
            std::vector<LevelView> asks;
            b->template for_each_level<Side::Sell>([&](const LevelView& l) {
                asks.push_back(l);
                return asks.size() < 5;
            });
            for (auto it = asks.rbegin(); it != asks.rend(); ++it) print_side("ask", *it);
            int n = 0;
            b->template for_each_level<Side::Buy>([&](const LevelView& l) {
                print_side("bid", l);
                return ++n < 5;
            });
        }
    }
    return invalid == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    Options opt;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { std::println(stderr, "{} needs a value", a); std::exit(2); }
            return argv[++i];
        };
        if (a == "--levels") opt.levels = next();
        else if (a == "--symbol") opt.symbol = next();
        else if (a == "--dump") opt.dump = std::strtoull(next(), nullptr, 10);
        else if (a == "--no-timing") opt.timing = false;
        else if (a == "--until") opt.until = parse_time(next());
        else if (a == "--cpu") opt.cpu = std::atoi(next());
        else if (!opt.path) opt.path = argv[i];
        else { std::println(stderr, "unexpected argument {}", a); return 2; }
    }
    if (!opt.path)
    {
        std::println(stderr, "usage: {} <itch-file> [--levels map|vector] [--symbol SYM] [--dump N] [--until HH:MM:SS] [--no-timing] [--cpu N]",
                     argv[0]);
        return 2;
    }
    if (opt.cpu >= 0 && !pin_to_cpu(opt.cpu)) std::println(stderr, "warning: could not pin to cpu {}", opt.cpu);

    if (opt.dump)
    {
        Dumper     d{ opt.dump };
        ParseStats total;
        read_file(opt.path, d, total);
        return 0;
    }

    if (opt.levels == "map") return run<OrderBook>(opt);
    if (opt.levels == "vector") return run<VectorOrderBook>(opt);
    std::println(stderr, "--levels must be map or vector (a tick book needs a known price band per symbol)");
    return 2;
}
