#pragma once

// Nasdaq TotalView-ITCH 5.0 decoder.
//
// every message is a plain aggregate whose members are declared in wire
// order with wire-sized types. one generic reader walks the members (C++26
// structured binding packs, see meta::for_each_field) and decodes each
// big-endian field, so adding a message type means declaring a struct and
// nothing else. wire sizes are computed from the structs and checked against
// the lengths in the spec at compile time.
//
// framing: the files Nasdaq publishes (e.g. 01302019.NASDAQ_ITCH50) are a
// sequence of [2-byte big-endian length][message], which is what parse()
// takes. message types the handler does not ask for are skipped by length
// without being decoded.

#include "lob/core.hpp"
#include "lob/meta.hpp"

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace lob::itch {

// 6-byte nanoseconds-since-midnight timestamp
struct Timestamp
{
    std::uint64_t ns{};
};

template <std::size_t N>
using Alpha = std::array<char, N>; // space-padded ASCII

using Stock = Alpha<8>;

// ITCH prices are 4-decimal fixed point (Price(4)), i.e. raw 1 = $0.0001.
// the book uses the raw value as its tick directly. a distinct type so a
// price can't be passed where a share count is expected.
struct Price4
{
    std::uint32_t raw{};

    [[nodiscard]] constexpr lob::Price ticks() const noexcept { return lob::Price{ raw }; }
};

struct Header
{
    char          message_type;
    std::uint16_t stock_locate;
    std::uint16_t tracking_number;
    Timestamp     timestamp;
};

struct SystemEvent
{
    static constexpr char kType = 'S';
    static constexpr std::size_t kLength = 12;
    Header header;
    char   event_code;
};

struct StockDirectory
{
    static constexpr char kType = 'R';
    static constexpr std::size_t kLength = 39;
    Header        header;
    Stock         stock;
    char          market_category;
    char          financial_status_indicator;
    std::uint32_t round_lot_size;
    char          round_lots_only;
    char          issue_classification;
    Alpha<2>      issue_sub_type;
    char          authenticity;
    char          short_sale_threshold_indicator;
    char          ipo_flag;
    char          luld_reference_price_tier;
    char          etp_flag;
    std::uint32_t etp_leverage_factor;
    char          inverse_indicator;
};

struct AddOrder
{
    static constexpr char kType = 'A';
    static constexpr std::size_t kLength = 36;
    Header        header;
    std::uint64_t order_reference_number;
    char          buy_sell_indicator;
    std::uint32_t shares;
    Stock         stock;
    Price4        price;
};

struct AddOrderMpid
{
    static constexpr char kType = 'F';
    static constexpr std::size_t kLength = 40;
    Header        header;
    std::uint64_t order_reference_number;
    char          buy_sell_indicator;
    std::uint32_t shares;
    Stock         stock;
    Price4        price;
    Alpha<4>      attribution;
};

struct OrderExecuted
{
    static constexpr char kType = 'E';
    static constexpr std::size_t kLength = 31;
    Header        header;
    std::uint64_t order_reference_number;
    std::uint32_t executed_shares;
    std::uint64_t match_number;
};

struct OrderExecutedWithPrice
{
    static constexpr char kType = 'C';
    static constexpr std::size_t kLength = 36;
    Header        header;
    std::uint64_t order_reference_number;
    std::uint32_t executed_shares;
    std::uint64_t match_number;
    char          printable;
    Price4        execution_price;
};

struct OrderCancel
{
    static constexpr char kType = 'X';
    static constexpr std::size_t kLength = 23;
    Header        header;
    std::uint64_t order_reference_number;
    std::uint32_t cancelled_shares;
};

struct OrderDelete
{
    static constexpr char kType = 'D';
    static constexpr std::size_t kLength = 19;
    Header        header;
    std::uint64_t order_reference_number;
};

struct OrderReplace
{
    static constexpr char kType = 'U';
    static constexpr std::size_t kLength = 35;
    Header        header;
    std::uint64_t original_order_reference_number;
    std::uint64_t new_order_reference_number;
    std::uint32_t shares;
    Price4        price;
};

// non-cross trade against a hidden order. does not touch the visible book.
struct TradeMessage
{
    static constexpr char kType = 'P';
    static constexpr std::size_t kLength = 44;
    Header        header;
    std::uint64_t order_reference_number;
    char          buy_sell_indicator;
    std::uint32_t shares;
    Stock         stock;
    Price4        price;
    std::uint64_t match_number;
};

// ---- generic decoding ------------------------------------------------------

namespace detail {

template <typename T>
struct is_alpha : std::false_type {};
template <std::size_t N>
struct is_alpha<Alpha<N>> : std::true_type {};

template <typename T>
concept WireScalar = std::same_as<T, char> || std::same_as<T, std::uint8_t> ||
                     std::same_as<T, std::uint16_t> || std::same_as<T, std::uint32_t> ||
                     std::same_as<T, std::uint64_t>;

} // namespace detail

template <typename T>
consteval std::size_t wire_size()
{
    if constexpr (detail::WireScalar<T>)
        return sizeof(T);
    else if constexpr (std::same_as<T, Timestamp>)
        return 6;
    else if constexpr (std::same_as<T, Price4>)
        return 4;
    else if constexpr (detail::is_alpha<T>::value)
        return std::tuple_size_v<T>;
    else
    {
        T t{};
        [[maybe_unused]] auto& [... fields] = t;
        return (0 + ... + wire_size<std::remove_cvref_t<decltype(fields)>>());
    }
}

// reads one field at p and advances p past it
template <typename T>
constexpr void read_field(const std::uint8_t*& p, T& out) noexcept
{
    if constexpr (detail::WireScalar<T>)
    {
        if constexpr (sizeof(T) == 1)
            out = static_cast<T>(*p);
        else
        {
            T v;
            std::memcpy(&v, p, sizeof v);
            if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
            out = v;
        }
        p += sizeof(T);
    }
    else if constexpr (std::same_as<T, Timestamp>)
    {
        std::uint64_t v = 0;
        for (int i = 0; i < 6; ++i) v = (v << 8) | p[i];
        out.ns = v;
        p += 6;
    }
    else if constexpr (std::same_as<T, Price4>)
    {
        read_field(p, out.raw);
    }
    else if constexpr (detail::is_alpha<T>::value)
    {
        std::memcpy(out.data(), p, out.size());
        p += out.size();
    }
    else
    {
        meta::for_each_field(out, [&](auto& field) { read_field(p, field); });
    }
}

// decodes a message whose first byte is at p. the caller checks the length.
template <typename M>
constexpr M decode(const std::uint8_t* p) noexcept
{
    M m{};
    read_field(p, m);
    return m;
}

// the inverse of read_field, used by the tests and the synthetic feed
// generator
template <typename T>
constexpr void write_field(std::uint8_t*& p, const T& v) noexcept
{
    if constexpr (detail::WireScalar<T>)
    {
        auto x = v;
        if constexpr (sizeof(T) > 1 && std::endian::native == std::endian::little) x = std::byteswap(x);
        std::memcpy(p, &x, sizeof x);
        p += sizeof(T);
    }
    else if constexpr (std::same_as<T, Timestamp>)
    {
        for (int i = 5; i >= 0; --i) *p++ = static_cast<std::uint8_t>(v.ns >> (8 * i));
    }
    else if constexpr (std::same_as<T, Price4>)
    {
        write_field(p, v.raw);
    }
    else if constexpr (detail::is_alpha<T>::value)
    {
        std::memcpy(p, v.data(), v.size());
        p += v.size();
    }
    else
    {
        meta::for_each_field(v, [&](const auto& field) { write_field(p, field); });
    }
}

// every message type this decoder knows. order does not matter.
template <typename... Ms>
struct MessageList {};

using Messages = MessageList<SystemEvent, StockDirectory, AddOrder, AddOrderMpid, OrderExecuted,
                             OrderExecutedWithPrice, OrderCancel, OrderDelete, OrderReplace, TradeMessage>;

template <typename M>
concept Message = requires {
    { M::kType } -> std::convertible_to<char>;
    { M::kLength } -> std::convertible_to<std::size_t>;
} && std::same_as<decltype(M::header), Header>;

// the struct layouts must add up to the lengths in the spec
template <typename... Ms>
consteval bool lengths_match(MessageList<Ms...>)
{
    return ((Message<Ms> && wire_size<Ms>() == Ms::kLength) && ...);
}
static_assert(wire_size<Header>() == 11);
static_assert(lengths_match(Messages{}), "an ITCH struct does not match its spec length");

// a handler is any object with operator() overloads for the messages it
// wants; the rest are skipped without decoding
template <typename H, typename M>
concept HandlesMessage = requires(H& h, const M& m) { h(m); };

struct ParseStats
{
    std::size_t consumed{};  // bytes; anything after this is a partial message
    std::size_t messages{};  // framed messages seen
    std::size_t decoded{};   // messages handed to the handler
    std::size_t malformed{}; // known type, but shorter than its spec length
};

namespace detail {

template <typename H, typename... Ms>
inline void dispatch(const std::uint8_t* msg, std::size_t len, H& handler, ParseStats& stats,
                     MessageList<Ms...>)
{
    const char type = static_cast<char>(msg[0]);
    (void)((type == Ms::kType &&
            ([&] {
                if constexpr (HandlesMessage<H, Ms>)
                {
                    if (len < Ms::kLength) ++stats.malformed;
                    else
                    {
                        handler(decode<Ms>(msg));
                        ++stats.decoded;
                    }
                }
            }(), true)) || ...);
}

} // namespace detail

// parses as many complete framed messages from buf as there are. call again
// with the unconsumed tail prepended to the next chunk when streaming.
template <typename Handler>
ParseStats parse(std::span<const std::uint8_t> buf, Handler& handler)
{
    ParseStats         stats;
    const std::uint8_t* p   = buf.data();
    const std::uint8_t* end = p + buf.size();

    while (end - p >= 2)
    {
        const std::size_t len = (std::size_t{ p[0] } << 8) | p[1];
        if (static_cast<std::size_t>(end - p) < 2 + len) break;
        if (len > 0)
            detail::dispatch(p + 2, len, handler, stats, Messages{});
        ++stats.messages;
        p += 2 + len;
    }
    stats.consumed = static_cast<std::size_t>(p - buf.data());
    return stats;
}

// appends m to out with its 2-byte length prefix. sets the type byte.
template <Message M>
void append_framed(std::vector<std::uint8_t>& out, M m)
{
    m.header.message_type = M::kType;
    const std::size_t at  = out.size();
    out.resize(at + 2 + M::kLength);
    out[at]               = static_cast<std::uint8_t>(M::kLength >> 8);
    out[at + 1]           = static_cast<std::uint8_t>(M::kLength & 0xFF);
    std::uint8_t* p       = out.data() + at + 2;
    write_field(p, m);
}

// ---- helpers ---------------------------------------------------------------

[[nodiscard]] constexpr Side side_of(char buy_sell_indicator) noexcept
{
    return buy_sell_indicator == 'B' ? Side::Buy : Side::Sell;
}

// "AAPL    " -> "AAPL"
[[nodiscard]] constexpr std::string_view trim(const Stock& s) noexcept
{
    std::string_view v{ s.data(), s.size() };
    return v.substr(0, v.find_last_not_of(' ') + 1);
}

// "AAPL" -> "AAPL    "
[[nodiscard]] constexpr Stock make_stock(std::string_view sym) noexcept
{
    Stock s;
    s.fill(' ');
    for (std::size_t i = 0; i < sym.size() && i < s.size(); ++i) s[i] = sym[i];
    return s;
}

} // namespace lob::itch
