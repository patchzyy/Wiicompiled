#pragma once
// {fmt} replacement for the Wii U build of Aurora; see ../README.md.
//
// Aurora uses the subset of {fmt} that C++20/23 standardised (format, format_string,
// formatter specialisations, println), so `fmt` simply names `std`. The one {fmt}
// extension it relies on, a free `format_as(T)` found by ADL, is provided below as a
// std::formatter partial specialisation.

#include <format>
#include <print>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace fmt = std;

#ifndef FMT_STRING
#define FMT_STRING(s) s
#endif

namespace mkw_fmt_detail {
template <class T>
concept HasFormatAs = !std::is_arithmetic_v<T> && requires(const T& value) { format_as(value); };
} // namespace mkw_fmt_detail

template <class T, class Char>
  requires mkw_fmt_detail::HasFormatAs<T>
struct std::formatter<T, Char>
    : std::formatter<std::decay_t<decltype(format_as(std::declval<const T&>()))>, Char> {
  using Base = std::formatter<std::decay_t<decltype(format_as(std::declval<const T&>()))>, Char>;
  template <class FormatContext>
  auto format(const T& value, FormatContext& ctx) const {
    return Base::format(format_as(value), ctx);
  }
};
