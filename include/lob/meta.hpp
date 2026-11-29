#pragma once

// small compile-time introspection helpers.
//
// enum_name / type_name / field_name use C++26 static reflection (P2996)
// where the compiler has it (GCC 16 with -freflection). clang does not ship
// P2996 yet, so there they fall back to parsing __PRETTY_FUNCTION__ at
// compile time, which covers enum and type names; field names are only
// available with reflection.
//
// for_each_field uses C++26 structured binding packs (P1061), which both
// GCC 16 and clang 22 support, so aggregate walking needs no reflection.

#include <array>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__cpp_impl_reflection) && __has_include(<meta>)
#include <meta>
#define LOB_HAS_REFLECTION 1
#else
#define LOB_HAS_REFLECTION 0
#endif

namespace lob::meta {

// ---- aggregates ------------------------------------------------------------

// calls f on each direct member of an aggregate, in declaration order
template <typename T, typename F>
    requires std::is_aggregate_v<std::remove_cvref_t<T>>
constexpr void for_each_field(T&& t, F&& f)
{
    auto&& [... fields] = std::forward<T>(t);
    (f(fields), ...);
}

template <typename T>
    requires std::is_aggregate_v<T>
consteval std::size_t field_count()
{
    T t{};
    [[maybe_unused]] auto& [... fields] = t;
    return sizeof...(fields);
}

// ---- names -----------------------------------------------------------------

#if LOB_HAS_REFLECTION

template <typename E>
    requires std::is_enum_v<E>
constexpr std::string_view enum_name(E value) noexcept
{
    template for (constexpr auto e : std::define_static_array(std::meta::enumerators_of(^^E)))
        if (value == [:e:])
            return std::meta::identifier_of(e);
    return {};
}

template <typename T>
consteval std::string_view type_name()
{
    return std::meta::identifier_of(^^T);
}

template <typename T, std::size_t I>
consteval std::string_view field_name()
{
    constexpr auto members = std::define_static_array(
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()));
    return std::meta::identifier_of(members[I]);
}

#else

namespace detail {

// "...[V = lob::Side::Buy]" (clang) / "...[with auto V = lob::Side::Buy; ...]" (gcc)
// -> "Buy". values with no enumerator print as "(lob::Side)7" and give "".
template <auto V>
consteval std::string_view enumerator_name()
{
    std::string_view s     = __PRETTY_FUNCTION__;
    const auto       start = s.find("V = ") + 4;
    s                      = s.substr(start, s.find_first_of(";]", start) - start);
    if (s.empty() || s.front() == '(') return {};
    return s.substr(s.rfind(':') + 1);
}

template <typename T>
consteval std::string_view qualified_type_name()
{
    std::string_view s     = __PRETTY_FUNCTION__;
    const auto       start = s.find("T = ") + 4;
    return s.substr(start, s.find_first_of(";]", start) - start);
}

template <typename E, std::size_t... I>
consteval auto enumerator_table(std::index_sequence<I...>)
{
    return std::array{ enumerator_name<static_cast<E>(I)>()... };
}

} // namespace detail

// covers enumerators with values 0..63, which is all this project uses
template <typename E>
    requires std::is_enum_v<E>
constexpr std::string_view enum_name(E value) noexcept
{
    constexpr auto table = detail::enumerator_table<E>(std::make_index_sequence<64>{});
    const auto     i     = static_cast<std::size_t>(std::to_underlying(value));
    return i < table.size() ? table[i] : std::string_view{};
}

template <typename T>
consteval std::string_view type_name()
{
    constexpr std::string_view q = detail::qualified_type_name<T>();
    return q.substr(q.rfind(':') == std::string_view::npos ? 0 : q.rfind(':') + 1);
}

template <typename T, std::size_t I>
consteval std::string_view field_name()
{
    return {};
}

#endif

} // namespace lob::meta
