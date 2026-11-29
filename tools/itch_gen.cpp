// writes a synthetic ITCH 5.0 file: a stock directory, then a random but
// internally consistent stream of adds, executions, cancels, deletes and
// replaces across a number of symbols. every message references an order
// that is live at that point, so a replay should end with zero unknown refs.
//
// the mix roughly follows a real Nasdaq day (adds and deletes dominate,
// executions are a few percent). it is for testing the replay path and for
// benchmarking without the multi-GB sample file; it is not a market model.
//
//   itch_gen <out-file> [messages=10000000] [symbols=100] [seed=1]

#include "lob/itch.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <print>
#include <random>
#include <string>
#include <vector>

using namespace lob;
using namespace lob::itch;

namespace {

struct LiveOrder
{
    std::uint64_t ref;
    std::uint16_t locate;
    char          side;
    std::uint32_t shares;
};

struct Symbol
{
    std::string   name;
    std::uint32_t mid; // Price4 raw
};

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::println(stderr, "usage: {} <out-file> [messages] [symbols] [seed]", argv[0]);
        return 2;
    }
    const std::uint64_t n_msgs = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 10'000'000;
    const int           n_syms = argc > 3 ? std::atoi(argv[3]) : 100;
    const std::uint64_t seed   = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 1;

    std::FILE* out = std::fopen(argv[1], "wb");
    if (!out)
    {
        std::println(stderr, "cannot open {}", argv[1]);
        return 1;
    }

    std::mt19937_64                        rng{ seed };
    std::uniform_real_distribution<double> u{ 0.0, 1.0 };
    std::geometric_distribution<int>       depth{ 0.3 };
    std::uniform_int_distribution<int>     lots{ 1, 10 };

    std::vector<Symbol> syms;
    for (int i = 0; i < n_syms; ++i)
        syms.push_back({ "S" + std::to_string(i), static_cast<std::uint32_t>(10'0000 + 5'0000 * (i % 40)) });

    std::vector<std::uint8_t> buf;
    buf.reserve(1 << 22);
    std::uint64_t ts = 9ull * 3600 * 1'000'000'000; // 09:00
    auto hdr = [&](std::uint16_t locate) {
        ts += 1 + static_cast<std::uint64_t>(u(rng) * 2000);
        return Header{ .stock_locate = locate, .tracking_number = 0, .timestamp = { ts } };
    };
    auto flush = [&] {
        std::fwrite(buf.data(), 1, buf.size(), out);
        buf.clear();
    };

    append_framed(buf, SystemEvent{ .header = hdr(0), .event_code = 'O' });
    for (std::size_t i = 0; i < syms.size(); ++i)
        append_framed(buf, StockDirectory{ .header = hdr(static_cast<std::uint16_t>(i + 1)),
                                           .stock = make_stock(syms[i].name), .market_category = 'Q',
                                           .round_lot_size = 100 });

    std::vector<LiveOrder> live;
    std::uint64_t          next_ref = 1;
    std::uint64_t          match    = 1;
    std::uint64_t          written  = 0;

    while (written < n_msgs)
    {
        const double r = u(rng);
        // keep a few hundred thousand orders resting: add more when thin
        const bool add = live.size() < 1000 || (r < 0.47 && live.size() < 400'000);

        if (add)
        {
            const auto    s    = static_cast<std::size_t>(u(rng) * static_cast<double>(syms.size()));
            Symbol&       sym  = syms[s];
            const char    side = u(rng) < 0.5 ? 'B' : 'S';
            // random walk the mid a little, then quote behind it
            sym.mid += static_cast<std::uint32_t>(u(rng) < 0.5 ? 100 : 0);
            sym.mid -= static_cast<std::uint32_t>(u(rng) < 0.5 ? 100 : 0);
            const std::uint32_t off   = 100u * static_cast<std::uint32_t>(1 + depth(rng));
            const std::uint32_t price = side == 'B' ? sym.mid - off : sym.mid + off;
            const std::uint32_t qty   = 100u * static_cast<std::uint32_t>(lots(rng));
            const auto          loc   = static_cast<std::uint16_t>(s + 1);

            if (u(rng) < 0.1)
                append_framed(buf, AddOrderMpid{ .header = hdr(loc), .order_reference_number = next_ref,
                                                 .buy_sell_indicator = side, .shares = qty,
                                                 .stock = make_stock(sym.name), .price = { price },
                                                 .attribution = { 'T', 'E', 'S', 'T' } });
            else
                append_framed(buf, AddOrder{ .header = hdr(loc), .order_reference_number = next_ref,
                                             .buy_sell_indicator = side, .shares = qty,
                                             .stock = make_stock(sym.name), .price = { price } });
            live.push_back({ next_ref++, loc, side, qty });
        }
        else
        {
            const auto i = static_cast<std::size_t>(u(rng) * static_cast<double>(live.size()));
            LiveOrder& o = live[i];
            auto       remove = [&] {
                live[i] = live.back();
                live.pop_back();
            };
            const double k = u(rng);
            if (k < 0.70)
            {
                append_framed(buf, OrderDelete{ .header = hdr(o.locate), .order_reference_number = o.ref });
                remove();
            }
            else if (k < 0.82)
            {
                const std::uint32_t q = std::min(o.shares, 100u * static_cast<std::uint32_t>(lots(rng)));
                append_framed(buf, OrderExecuted{ .header = hdr(o.locate), .order_reference_number = o.ref,
                                                  .executed_shares = q, .match_number = match++ });
                o.shares -= q;
                if (o.shares == 0) remove();
            }
            else if (k < 0.85)
            {
                const std::uint32_t q = o.shares > 100 ? 100 : o.shares;
                append_framed(buf, OrderCancel{ .header = hdr(o.locate), .order_reference_number = o.ref,
                                                .cancelled_shares = q });
                o.shares -= q;
                if (o.shares == 0) remove();
            }
            else
            {
                const Symbol&       sym   = syms[o.locate - 1u];
                const std::uint32_t off   = 100u * static_cast<std::uint32_t>(1 + depth(rng));
                const std::uint32_t price = o.side == 'B' ? sym.mid - off : sym.mid + off;
                const std::uint32_t qty   = 100u * static_cast<std::uint32_t>(lots(rng));
                append_framed(buf, OrderReplace{ .header = hdr(o.locate), .original_order_reference_number = o.ref,
                                                 .new_order_reference_number = next_ref, .shares = qty,
                                                 .price = { price } });
                o.ref    = next_ref++;
                o.shares = qty;
            }
        }
        ++written;
        if (buf.size() > (1 << 22) - 64) flush();
    }
    flush();
    std::fclose(out);
    std::println("wrote {} order messages for {} symbols to {} ({} still resting)", written, n_syms, argv[1], live.size());
}
