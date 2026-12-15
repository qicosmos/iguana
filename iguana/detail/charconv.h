#pragma once
#include <charconv>

#include "dragonbox_to_chars.h"
#include "fast_float.h"
#include "iguana/define.h"
#include "itoa.hpp"

namespace iguana {
template <typename T>
struct is_char_type
    : std::disjunction<std::is_same<T, char>, std::is_same<T, wchar_t>,
                       std::is_same<T, char16_t>, std::is_same<T, char32_t>> {};

inline void *to_chars_float(...) {
  throw std::runtime_error("not allowed to invoke");
  return {};
}

template <typename T, typename Ret = decltype(to_chars_float(
                          std::declval<T>(), std::declval<char *>()))>
using return_of_tochars = std::conditional_t<std::is_same_v<Ret, char *>,
                                             std::true_type, std::false_type>;
// here std::true_type is used as a type , any other type is also ok.
using has_to_chars_float = iguana::return_of_tochars<std::true_type>;

namespace detail {

// check_number==true: check if the string [first, last) is a legal number
template <bool check_number = true, typename U>
std::pair<const char *, std::errc> from_chars(const char *first,
                                              const char *last, U &value) {
  using T = std::decay_t<U>;
  if constexpr (std::is_floating_point_v<T>) {
    auto [p, ec] = fast_float::from_chars(first, last, value);
    if constexpr (check_number) {
      if (p != last || ec != std::errc{})
        IGUANA_UNLIKELY { throw std::runtime_error("Failed to parse number"); }
    }
    return {p, ec};
  }
  else {
    auto [p, ec] = std::from_chars(first, last, value);
    if constexpr (check_number) {
      if (p != last || ec != std::errc{})
        IGUANA_UNLIKELY { throw std::runtime_error("Failed to parse number"); }
    }
    return {p, ec};
  }
}

struct to_chars_decimal_table {
  uint8_t base[65];
  uint64_t pow10[20];
  constexpr to_chars_decimal_table() : base{}, pow10{} {
    uint64_t value = 1;
    for (int i = 0; i < 20; ++i) {
      pow10[i] = value;
      if (i != 19) {
        value *= 10;
      }
    }
    for (int bits = 1; bits <= 64; ++bits) {
      const uint64_t minimum =
          bits == 64 ? (uint64_t(1) << 63) : (uint64_t(1) << (bits - 1));
      uint8_t digits = 1;
      while (digits < 20 && minimum >= pow10[digits]) {
        ++digits;
      }
      base[bits] = digits;
    }
  }
};
inline constexpr to_chars_decimal_table to_chars_decimal{};

IGUANA_INLINE unsigned to_chars_bit_length(uint64_t value) noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
  unsigned long index = 0;
  _BitScanReverse64(&index, value);
  return static_cast<unsigned>(index) + 1u;
#elif defined(__GNUC__) || defined(__clang__)
  return 64u - static_cast<unsigned>(__builtin_clzll(value));
#else
  unsigned bits = 0;
  while (value != 0) {
    value >>= 1;
    ++bits;
  }
  return bits;
#endif
}

IGUANA_INLINE void to_chars_two_digits(char *out, unsigned value) noexcept {
  uint16_t pair;
  std::memcpy(&pair, dec_::digits.data() + value * 2, sizeof(pair));
  std::memcpy(out, &pair, sizeof(pair));
}

IGUANA_INLINE void to_chars_four_digits(char *out, unsigned value) noexcept {
  to_chars_two_digits(out, value / 100u);
  to_chars_two_digits(out + 2, value % 100u);
}

IGUANA_INLINE void to_chars_eight_digits(char *out, unsigned value) noexcept {
  to_chars_four_digits(out, value / 10000u);
  to_chars_four_digits(out + 4, value % 10000u);
}

IGUANA_INLINE char *to_chars_head_digits(char *p, unsigned value) noexcept {
  if (value >= 1000u) {
    p -= 4;
    to_chars_four_digits(p, value);
  }
  else if (value >= 100u) {
    p -= 3;
    p[0] = static_cast<char>('0' + value / 100u);
    to_chars_two_digits(p + 1, value % 100u);
  }
  else if (value >= 10u) {
    p -= 2;
    to_chars_two_digits(p, value);
  }
  else {
    --p;
    *p = static_cast<char>('0' + value);
  }
  return p;
}

inline char *to_chars_unsigned(char *buffer, uint64_t value) noexcept {
  if (value == 0) {
    buffer[0] = '0';
    return buffer + 1;
  }
  const unsigned bits = to_chars_bit_length(value);
  const unsigned base = to_chars_decimal.base[bits];
  const unsigned length =
      base + (value >= to_chars_decimal.pow10[base] ? 1u : 0u);
  char *const end = buffer + length;
  char *p = end;
  while (value >= 100000000ULL) {
    const unsigned chunk = static_cast<unsigned>(value % 100000000ULL);
    value /= 100000000ULL;
    p -= 8;
    to_chars_eight_digits(p, chunk);
  }
  const unsigned rest = static_cast<unsigned>(value);
  if (rest >= 10000u) {
    const unsigned hi = rest / 10000u;
    const unsigned lo = rest % 10000u;
    p -= 4;
    to_chars_four_digits(p, lo);
    p = to_chars_head_digits(p, hi);
  }
  else {
    p = to_chars_head_digits(p, rest);
  }
  return end;
}

IGUANA_INLINE char *to_chars_short_double(char *buffer, double value) noexcept {
  const auto magnitude = value < 0 ? -value : value;
  if (!(magnitude > 0.0) || magnitude >= 1e13) {
    return nullptr;
  }
  const auto scaled = static_cast<int64_t>(magnitude * 100.0 + 0.5);
  if (static_cast<double>(scaled) / 100.0 == magnitude) {
    auto *out = buffer;
    if (value < 0) {
      *out++ = '-';
    }
    const auto whole = static_cast<uint64_t>(scaled) / 100;
    const auto fraction = static_cast<unsigned>(scaled % 100);
    out = to_chars_unsigned(out, whole);
    *out++ = '.';
    *out++ = dec_::digits[fraction * 2];
    *out++ = dec_::digits[fraction * 2 + 1];
    return out;
  }
  if (magnitude < 1e9) {
    const auto scaled = static_cast<int64_t>(magnitude * 1000000.0 + 0.5);
    if (static_cast<double>(scaled) / 1000000.0 == magnitude) {
      auto *out = buffer;
      if (value < 0) {
        *out++ = '-';
      }
      const auto whole = static_cast<uint64_t>(scaled) / 1000000;
      auto fraction = static_cast<unsigned>(scaled % 1000000);
      out = to_chars_unsigned(out, whole);
      *out++ = '.';
      const auto high = fraction / 10000;
      fraction -= high * 10000;
      const auto middle = fraction / 100;
      const auto low = fraction - middle * 100;
      *out++ = dec_::digits[high * 2];
      *out++ = dec_::digits[high * 2 + 1];
      *out++ = dec_::digits[middle * 2];
      *out++ = dec_::digits[middle * 2 + 1];
      *out++ = dec_::digits[low * 2];
      *out++ = dec_::digits[low * 2 + 1];
      return out;
    }
  }
  return nullptr;
}

IGUANA_NOINLINE inline char *to_chars_dragonbox(char *buffer,
                                                double value) noexcept {
  return jkj::dragonbox::to_chars(value, buffer);
}

template <typename U>
IGUANA_INLINE char *to_chars_floating(char *buffer, U value) noexcept {
  if constexpr (has_to_chars_float::value) {
    return static_cast<char *>(to_chars_float(value, buffer));
  }
  else if constexpr (std::is_same_v<U, double>) {
    if (auto *short_value = to_chars_short_double(buffer, value)) {
      return short_value;
    }
    return to_chars_dragonbox(buffer, value);
  }
  else {
    return jkj::dragonbox::to_chars(value, buffer);
  }
}

// not support uint8 for now
template <typename T>
IGUANA_INLINE char *to_chars(char *buffer, T value) noexcept {
  using U = std::decay_t<T>;
  if constexpr (std::is_floating_point_v<U>) {
    return to_chars_floating<U>(buffer, value);
  }
  else if constexpr (std::is_signed_v<U> && (sizeof(U) >= 8)) {
    if (value < 0) {
      *buffer = '-';
      return to_chars_unsigned(buffer + 1,
                               static_cast<uint64_t>(-(value + 1)) + 1);
    }
    return to_chars_unsigned(buffer, static_cast<uint64_t>(value));
  }
  else if constexpr (std::is_unsigned_v<U> && (sizeof(U) >= 8)) {
    return to_chars_unsigned(buffer, value);
  }
  else if constexpr (std::is_integral_v<U> && (sizeof(U) > 1)) {
    return itoa_fwd(value, buffer);  // only support more than 2 bytes intergal
  }
  else if constexpr (!is_char_type<U>::value) {
    return itoa_fwd(static_cast<int>(value),
                    buffer);  // only support more than 2 bytes intergal
  }
  else {
    static_assert(!sizeof(U), "only support arithmetic type except char type");
  }
}

}  // namespace detail
}  // namespace iguana
