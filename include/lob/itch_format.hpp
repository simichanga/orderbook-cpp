#pragma once

// human-readable dump of any ITCH message, e.g.
//
//   AddOrder{header={message_type='A', stock_locate=13, ...},
//            order_reference_number=4, buy_sell_indicator='B', shares=100,
//            stock="AAPL", price=166.1500}
//
// the walk over members is generic (structured binding packs); the member
// names come from C++26 reflection. on a compiler without reflection the
// same output is produced minus the "name=" parts.

#include "lob/itch.hpp"
#include "lob/meta.hpp"

#include <cstddef>
#include <format>
#include <iterator>
#include <string>
#include <utility>

namespace lob::itch {

namespace detail {

template <typename T>
void append_value(std::string& out, const T& v);

template <typename T>
void append_struct(std::string& out, const T& v)
{
    const auto& [... fields] = v;
    out += '{';
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        ((out += (I == 0 ? "" : ", "),
          out += meta::field_name<T, I>(),
          out += (meta::field_name<T, I>().empty() ? "" : "="),
          append_value(out, fields...[I])),
         ...);
    }(std::make_index_sequence<sizeof...(fields)>{});
    out += '}';
}

template <typename T>
void append_value(std::string& out, const T& v)
{
    if constexpr (std::same_as<T, char>)
        std::format_to(std::back_inserter(out), "'{}'", v);
    else if constexpr (WireScalar<T>)
        std::format_to(std::back_inserter(out), "{}", v);
    else if constexpr (std::same_as<T, Price4>)
        std::format_to(std::back_inserter(out), "{}.{:04}", v.raw / 10'000, v.raw % 10'000);
    else if constexpr (std::same_as<T, Timestamp>)
    {
        const auto s = v.ns / 1'000'000'000;
        std::format_to(std::back_inserter(out), "{:02}:{:02}:{:02}.{:09}", s / 3600, s / 60 % 60, s % 60,
                       v.ns % 1'000'000'000);
    }
    else if constexpr (is_alpha<T>::value)
    {
        std::string_view sv{ v.data(), v.size() };
        std::format_to(std::back_inserter(out), "\"{}\"", sv.substr(0, sv.find_last_not_of(' ') + 1));
    }
    else
        append_struct(out, v);
}

} // namespace detail

template <Message M>
[[nodiscard]] std::string describe(const M& m)
{
    std::string out{ meta::type_name<M>() };
    detail::append_struct(out, m);
    return out;
}

} // namespace lob::itch
