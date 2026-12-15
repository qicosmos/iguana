#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "charconv.h"
#include "utf.hpp"

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#endif
// AVX2 helpers use target("avx2") and are only called after
// __builtin_cpu_supports("avx2"), so no compile-time -mavx2 check is needed.
#if defined(__GNUC__) && defined(__x86_64__)
#include <immintrin.h>
#define IGUANA_DETAIL_AVX2 1
#else
#define IGUANA_DETAIL_AVX2 0
#endif

#if defined(__GNUC__) || defined(__clang__)
#define IGUANA_ST_LIKELY(x) __builtin_expect(!!(x), 1)
#define IGUANA_ST_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define IGUANA_ST_LIKELY(x) (x)
#define IGUANA_ST_UNLIKELY(x) (x)
#endif

namespace iguana {

enum class json_errc {
  unexpected_end = 1,
  unexpected_token,
  expected_key,
  expected_colon,
  expected_separator,
  invalid_number,
  invalid_string,
  invalid_escape,
  invalid_utf8,
  duplicate_key,
  trailing_input,
  nesting_limit,
  capacity
};

namespace detail {

class json_error_category : public std::error_category {
 public:
  const char* name() const noexcept override { return "iguana::json"; }
  std::string message(int n) const override {
    switch (static_cast<json_errc>(n)) {
      case json_errc::unexpected_end:
        return "unexpected end of JSON";
      case json_errc::unexpected_token:
        return "unexpected JSON token";
      case json_errc::expected_key:
        return "expected an object key";
      case json_errc::expected_colon:
        return "expected ':' after object key";
      case json_errc::expected_separator:
        return "expected a comma or closing delimiter";
      case json_errc::invalid_number:
        return "invalid JSON number";
      case json_errc::invalid_string:
        return "invalid JSON string";
      case json_errc::invalid_escape:
        return "invalid JSON escape";
      case json_errc::invalid_utf8:
        return "invalid UTF-8";
      case json_errc::duplicate_key:
        return "duplicate object key";
      case json_errc::trailing_input:
        return "trailing input after JSON value";
      case json_errc::nesting_limit:
        return "JSON nesting exceeds 512 containers";
      case json_errc::capacity:
        return "JSON exceeds the DOM capacity";
    }
    return "unknown JSON error";
  }
};

}  // namespace detail

inline std::error_code make_error_code(json_errc error) noexcept {
  static const detail::json_error_category category;
  return {static_cast<int>(error), category};
}

class json_parse_error : public std::runtime_error {
 public:
  json_parse_error(json_errc reason, size_t offset)
      : std::runtime_error(make_error_code(reason).message() + " at byte " +
                           std::to_string(offset)),
        reason_(reason),
        offset_(offset) {}

  std::error_code code() const noexcept { return make_error_code(reason_); }
  size_t offset() const noexcept { return offset_; }

 private:
  json_errc reason_;
  size_t offset_;
};

namespace detail {

enum class json_kind : uint8_t {
  null,
  boolean,
  integer,
  unsigned_integer,
  real,
  string,
  array,
  object
};

using json_index = uint32_t;
inline constexpr json_index no_json_index =
    std::numeric_limits<json_index>::max();
inline constexpr unsigned json_max_depth = 512;

inline void check_json_container_depth(size_t depth) {
  if (depth >= json_max_depth) {
    throw std::length_error("JSON nesting exceeds 512 containers");
  }
}

inline json_index dom_index(size_t n) {
  if (n >= no_json_index) {
    throw std::length_error("JSON exceeds the DOM capacity");
  }
  return static_cast<json_index>(n);
}

struct json_node {
  uint64_t data = 0;
  json_index size = 0;
  json_kind kind = json_kind::null;

  static json_node integer(int64_t value) noexcept {
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return {bits, 0, json_kind::integer};
  }

  static json_node real(double value) noexcept {
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return {bits, 0, json_kind::real};
  }

  int64_t as_integer() const noexcept {
    int64_t result;
    std::memcpy(&result, &data, sizeof(result));
    return result;
  }

  double as_real() const noexcept {
    double result;
    std::memcpy(&result, &data, sizeof(result));
    return result;
  }

  json_index offset() const noexcept { return static_cast<json_index>(data); }
  json_index capacity() const noexcept {
    return static_cast<json_index>(data >> 32);
  }
  bool dense_array() const noexcept {
    return kind == json_kind::array && capacity() == no_json_index;
  }

  void set_children(json_index offset, json_index capacity) noexcept {
    data = (static_cast<uint64_t>(capacity) << 32) | offset;
  }
};

struct json_child {
  json_index key = no_json_index;
  json_index value = no_json_index;
};

// High bit of a string node's data marks content proven escape-free and valid
// UTF-8 by the parser (string offsets are bounded by the DOM capacity).
// offset() keeps the low 32 bits and size is stored separately, so the bit
// does not leak into accessors.
inline constexpr uint64_t json_node_plain_bits = uint64_t{1} << 63;

struct json_write_hint_state_t {
  const char* data = nullptr;
  size_t size = 0;
  bool plain = false;
  IGUANA_INLINE void set(std::string_view view, bool is_plain) noexcept {
    data = view.data();
    size = view.size();
    plain = is_plain;
  }
  IGUANA_INLINE void clear() noexcept {
    data = nullptr;
    size = 0;
    plain = false;
  }
};
inline thread_local json_write_hint_state_t json_write_hint_state;

struct json_storage {
  static constexpr json_index linear_object_limit = 48;

  std::vector<json_node> nodes;
  std::vector<json_child> children;
  std::string strings;

  IGUANA_INLINE json_index add(json_node node = {}) {
    auto index = dom_index(nodes.size());
    nodes.push_back(node);
    return index;
  }

  json_node string_node(std::string_view str) {
    json_write_hint_state.clear();
    // Keep 16 trailing zero bytes so the writer can load full 16-byte blocks
    // from any string start; reuse that padding for the new string.
    if (strings.size() < 16) {
      strings.append(16 - strings.size(), static_cast<char>(0));
    }
    const auto offset = dom_index(strings.size() - 16);
    const auto size = dom_index(str.size());
    dom_index(strings.size() + size);
    std::string copy;
    const auto* data = str.data();
    const auto* strings_data = strings.data();
    std::less<const char*> less;
    if (!str.empty() && !less(data, strings_data) &&
        less(data, strings_data + strings.size())) {
      copy.assign(str);
      data = copy.data();
    }
    strings.resize(strings.size() + size);
    if (size != 0) {
      std::memcpy(strings.data() + offset, data, size);
    }
    return {offset, size, json_kind::string};
  }

  IGUANA_INLINE std::string_view string(json_node node) const noexcept {
    return {strings.data() + node.offset(), node.size};
  }

  IGUANA_INLINE std::string_view string_with_hint(
      json_node node) const noexcept {
    const auto view = string(node);
    json_write_hint_state.set(view, (node.data & json_node_plain_bits) != 0);
    return view;
  }

  IGUANA_INLINE std::string_view key_with_hint(
      json_child child) const noexcept {
    return string_with_hint(nodes[child.key]);
  }

  IGUANA_INLINE std::string_view key(json_child child) const noexcept {
    return string(nodes[child.key]);
  }

  json_child child(json_node node, json_index i) const noexcept {
    if (node.dense_array()) {
      return {no_json_index, node.offset() + i};
    }
    return children[node.offset() + i];
  }

  auto lower_bound(json_node node, std::string_view member) const {
    auto first = children.begin() + node.offset();
    return std::lower_bound(first, first + node.size, member,
                            [&](json_child child, std::string_view name) {
                              return key(child) < name;
                            });
  }

  json_index find_position(json_node node, std::string_view member) const {
    if (node.size == 0) {
      return no_json_index;
    }
    auto first = children.begin() + node.offset();
    auto last = first + node.size;
    if (node.size <= linear_object_limit) {
      auto found = std::find_if(first, last, [&](json_child child) {
        return key(child) == member;
      });
      return found == last ? no_json_index
                           : static_cast<json_index>(found - first);
    }
    auto found = lower_bound(node, member);
    return found != last && key(*found) == member
               ? static_cast<json_index>(found - first)
               : no_json_index;
  }

  json_index find(json_index index, std::string_view member) const {
    const auto node = nodes[index];
    if (node.kind == json_kind::object) {
      auto position = find_position(node, member);
      if (position != no_json_index) {
        return child(node, position).value;
      }
    }
    return no_json_index;
  }

  template <typename Iterator>
  void sort_members(Iterator first, Iterator last) const {
    std::sort(first, last, [&](json_child a, json_child b) {
      return key(a) < key(b);
    });
  }

  void allocate_children(json_node& node, json_index capacity) {
    const auto offset = dom_index(children.size());
    children.resize(dom_index(size_t(offset) + capacity));
    for (json_index i = 0; i < node.size; ++i) {
      children[offset + i] = child(node, i);
    }
    node.set_children(offset, capacity);
  }

  json_child& insert_child(json_index index, json_index position) {
    auto& node = nodes[index];
    if (node.dense_array() || node.size == node.capacity()) {
      allocate_children(node,
                        dom_index(std::max<size_t>(4, size_t(node.size) * 2)));
    }
    auto begin = children.begin() + node.offset();
    std::move_backward(begin + position, begin + node.size,
                       begin + node.size + 1);
    ++node.size;
    return begin[position];
  }

  json_index insert(json_index index, std::string_view member) {
    const auto node = nodes[index];
    auto position = node.size;
    if (node.size <= linear_object_limit) {
      auto existing = find_position(node, member);
      if (existing != no_json_index) {
        return child(node, existing).value;
      }
    }
    else {
      auto first = children.cbegin() + node.offset();
      auto found = lower_bound(node, member);
      if (found != first + node.size && key(*found) == member) {
        return found->value;
      }
      position = static_cast<json_index>(found - first);
    }
    auto k = add(string_node(member));
    auto v = add();
    insert_child(index, position) = {k, v};
    if (node.size == linear_object_limit) {
      auto first = children.begin() + nodes[index].offset();
      sort_members(first, first + nodes[index].size);
    }
    return v;
  }

  void erase_child(json_index index, json_index position) {
    auto& node = nodes[index];
    if (position + 1 != node.size) {
      if (node.dense_array()) {
        allocate_children(node, node.size);
      }
      auto first = children.begin() + node.offset() + position;
      std::move(first + 1, children.begin() + node.offset() + node.size, first);
    }
    --node.size;
  }

  // Copy a subtree, including when source and destination share this arena.
  json_node clone(const json_storage& source, json_index index,
                  unsigned depth = 0) {
    auto node = source.nodes[index];
    if (node.kind == json_kind::string) {
      return this == &source ? node : string_node(source.string(node));
    }
    if (node.kind != json_kind::array && node.kind != json_kind::object) {
      return node;
    }
    check_json_container_depth(depth);
    const auto original = node;
    if (node.dense_array()) {
      // Keep the direct children contiguous as recursion appends descendants.
      const auto offset = dom_index(nodes.size());
      nodes.resize(dom_index(size_t(offset) + node.size));
      node.set_children(offset, no_json_index);
      for (json_index i = 0; i < node.size; ++i) {
        auto child = clone(source, original.offset() + i, depth + 1);
        nodes[offset + i] = child;
      }
      return node;
    }
    const auto offset = dom_index(children.size());
    children.resize(dom_index(size_t(offset) + node.size));
    node.set_children(offset, node.size);
    for (json_index i = 0; i < node.size; ++i) {
      auto child = source.child(original, i);
      if (child.key != no_json_index) {
        child.key = add(clone(source, child.key, depth + 1));
      }
      child.value = add(clone(source, child.value, depth + 1));
      children[offset + i] = child;
    }
    return node;
  }
};

inline bool json_digit(char c) noexcept {
  return static_cast<unsigned>(c - '0') < 10;
}

// Fixed-width loads in this group may read up to 16 bytes from the given
// position. The parser's input copy is zero-padded by 16 bytes, so reads near
// the input end stay within the buffer.
IGUANA_INLINE bool json_four_digits(const char* chars) noexcept {
  uint32_t value;
  std::memcpy(&value, chars, sizeof(value));
  return !(((value + 0x46464646u) | (value - 0x30303030u)) & 0x80808080u);
}

IGUANA_INLINE uint32_t json_parse_four_digits(const char* chars) noexcept {
  uint32_t value;
  std::memcpy(&value, chars, sizeof(value));
  value &= 0x0F0F0F0Fu;
  value = value * 10u + (value >> 8);
  return (value & 0xFFu) * 100u + ((value >> 16) & 0xFFu);
}

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
// Number of leading ASCII digits, capped at 16.
// Requires at least 16 readable bytes at p.
IGUANA_INLINE unsigned json_digit_run16(const char* p) noexcept {
  const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
  const auto ge_zero = _mm_cmpgt_epi8(bytes, _mm_set1_epi8('0' - 1));
  const auto le_nine = _mm_cmplt_epi8(bytes, _mm_set1_epi8('9' + 1));
  const auto mask =
      static_cast<unsigned>(_mm_movemask_epi8(_mm_and_si128(ge_zero, le_nine)));
  if (mask == 0xffffu) {
    return 16;
  }
  return static_cast<unsigned>(countr_zero((~mask) & 0xffffu));
}

// Parses n (1..8) digits as an unsigned integer.
// Requires 8 readable bytes at p even when n < 8.
IGUANA_INLINE uint64_t json_parse_digits_le8(const char* p,
                                             unsigned n) noexcept {
  uint64_t word;
  std::memcpy(&word, p, sizeof(word));
  const unsigned shift = (8u - n) * 8u;
  const uint64_t lower_mask = (uint64_t{1} << shift) - 1u;
  word = (word << shift) | (0x3030303030303030ULL & lower_mask);
  return fast_float::parse_eight_digits_unrolled(word);
}

// Parses n (1..16) digits as an unsigned integer.
// Requires 16 readable bytes at p.
IGUANA_INLINE uint64_t json_parse_digits_le16(const char* p,
                                              unsigned n) noexcept {
  if (n <= 8) {
    return json_parse_digits_le8(p, n);
  }
  uint64_t word;
  std::memcpy(&word, p, sizeof(word));
  const uint64_t high = fast_float::parse_eight_digits_unrolled(word);
  const uint64_t low = json_parse_digits_le8(p + 8, n - 8);
  return high * to_chars_decimal.pow10[n - 8] + low;
}
#endif

IGUANA_INLINE bool json_space(char c) noexcept {
  const auto byte = static_cast<unsigned char>(c);
  if (byte > ' ') {
    return false;
  }
  return byte == ' ' || byte == '\n' || byte == '\r' || byte == '\t';
}

IGUANA_NOINLINE const char* json_skip_space_slow(const char* first,
                                                 const char* last) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  for (; last - first >= 16; first += 16) {
    auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(first));
    auto space = _mm_or_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(' ')),
                              _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\n')));
    auto tab_or_cr = _mm_cmpeq_epi8(_mm_or_si128(bytes, _mm_set1_epi8(4)),
                                    _mm_set1_epi8('\r'));
    auto mask = static_cast<unsigned>(
                    _mm_movemask_epi8(_mm_or_si128(space, tab_or_cr))) ^
                0xffffu;
    if (mask) {
      return first + countr_zero(mask);
    }
  }
#endif
  while (first < last && json_space(*first)) {
    ++first;
  }
  return first;
}

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
IGUANA_INLINE unsigned json_special_mask(__m128i bytes) noexcept {
  const auto stop =
      _mm_or_si128(_mm_cmplt_epi8(bytes, _mm_set1_epi8(0x20)),
                   _mm_or_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8('"')),
                                _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\\'))));
  return static_cast<unsigned>(_mm_movemask_epi8(stop));
}
#endif

IGUANA_INLINE bool json_special_word64(uint64_t word) noexcept {
  constexpr uint64_t high_bits = 0x8080808080808080ULL;
  const auto quote = word ^ 0x2222222222222222ULL;
  const auto slash = word ^ 0x5c5c5c5c5c5c5c5cULL;
  return ((word & high_bits) |
          ((quote - 0x0101010101010101ULL) & ~quote & high_bits) |
          ((slash - 0x0101010101010101ULL) & ~slash & high_bits) |
          ((word - 0x2020202020202020ULL) & ~word & high_bits)) != 0;
}

IGUANA_INLINE bool json_special_word32(uint32_t word) noexcept {
  constexpr uint32_t high_bits = 0x80808080u;
  const auto quote = word ^ 0x22222222u;
  const auto slash = word ^ 0x5c5c5c5cu;
  return ((word & high_bits) | ((quote - 0x01010101u) & ~quote & high_bits) |
          ((slash - 0x01010101u) & ~slash & high_bits) |
          ((word - 0x20202020u) & ~word & high_bits)) != 0;
}

// Returns the next quote, escape, control character or non-ASCII byte.
IGUANA_INLINE const char* json_ascii_end(const char* first,
                                         const char* last) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  for (; last - first >= 16; first += 16) {
    const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(first));
    if (auto mask = json_special_mask(bytes)) {
      return first + countr_zero(mask);
    }
  }
#endif
  while (last - first >= 8) {
    uint64_t word;
    std::memcpy(&word, first, sizeof(word));
    if (json_special_word64(word)) {
      break;
    }
    first += 8;
  }
  while (last - first >= 4) {
    uint32_t word;
    std::memcpy(&word, first, sizeof(word));
    if (json_special_word32(word)) {
      break;
    }
    first += 4;
  }
  while (first != last && static_cast<unsigned char>(*first) - 0x20u < 0x60u &&
         *first != '"' && *first != '\\') {
    ++first;
  }
  return first;
}

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
// The buffer must have at least 16 readable bytes starting at first.
IGUANA_INLINE const char* json_ascii_end_padded(const char* first) noexcept {
  for (;; first += 16) {
    const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(first));
    if (auto mask = json_special_mask(bytes)) {
      return first + countr_zero(mask);
    }
  }
}
#endif

IGUANA_INLINE const char* json_ascii_end_fast(const char* first,
                                              const char* last) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  (void)last;
  return json_ascii_end_padded(first);
#else
  return json_ascii_end(first, last);
#endif
}

IGUANA_INLINE const char* json_utf8_end(const char* first,
                                        const char* last) noexcept {
  const auto lead = static_cast<unsigned char>(*first);
  if (lead >= 0xE0 && lead < 0xF0 && last - first >= 3) {
    uint16_t continuation;
    std::memcpy(&continuation, first + 1, sizeof(continuation));
    if ((continuation & 0xC0C0) == 0x8080) {
      const auto second = static_cast<unsigned char>(first[1]);
      if ((lead != 0xE0 || second >= 0xA0) && (lead != 0xED || second < 0xA0)) {
        return first + 3;
      }
    }
    return nullptr;
  }
  if (lead >= 0xC2 && lead < 0xE0 && last - first >= 2) {
    return (static_cast<unsigned char>(first[1]) & 0xC0) == 0x80 ? first + 2
                                                                 : nullptr;
  }
  if (lead >= 0xF0 && lead <= 0xF4 && last - first >= 4) {
    const auto second = static_cast<unsigned char>(first[1]);
    uint16_t continuation;
    std::memcpy(&continuation, first + 2, sizeof(continuation));
    if ((continuation & 0xC0C0) == 0x8080 && (second & 0xC0) == 0x80 &&
        (lead != 0xF0 || second >= 0x90) && (lead != 0xF4 || second < 0x90)) {
      return first + 4;
    }
  }
  return nullptr;
}

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
IGUANA_INLINE unsigned json_escape_mask(__m128i bytes) noexcept {
  const auto zero = _mm_setzero_si128();
  const auto control =
      _mm_cmpeq_epi8(_mm_subs_epu8(bytes, _mm_set1_epi8(0x1f)), zero);
  const auto quote = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('"'));
  const auto slash = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\\'));
  return static_cast<unsigned>(
      _mm_movemask_epi8(_mm_or_si128(control, _mm_or_si128(quote, slash))));
}
#endif

// 0: plain ASCII, 1: contains characters that need escaping, 2: contains only
// valid-looking UTF-8 multi-byte sequences (still to be validated).
IGUANA_INLINE int json_string_kind(const char* first, size_t size) noexcept {
  if (size == 0) {
    return 0;
  }
  const auto* last = first + size;
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  if (size >= 16) {
    const auto* p = first;
    bool high = false;
    for (; last - p >= 16; p += 16) {
      const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
      if (json_escape_mask(bytes)) {
        return 1;
      }
      high = high || _mm_movemask_epi8(bytes) != 0;
    }
    if (p != last) {
      const auto bytes =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(last - 16));
      if (json_escape_mask(bytes)) {
        return 1;
      }
      high = high || _mm_movemask_epi8(bytes) != 0;
    }
    return high ? 2 : 0;
  }
  const auto address = reinterpret_cast<std::uintptr_t>(first);
  if ((address & 4095u) <= 4096u - 16u) {
    const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(first));
    const auto valid_bits = (1u << size) - 1u;
    if (json_escape_mask(bytes) & valid_bits) {
      return 1;
    }
    return (_mm_movemask_epi8(bytes) & valid_bits) ? 2 : 0;
  }
#endif
  int kind = 0;
  for (size_t i = 0; i < size; ++i) {
    const auto byte = static_cast<unsigned char>(first[i]);
    if (byte < 0x20 || byte == '"' || byte == '\\') {
      return 1;
    }
    if (byte >= 0x80) {
      kind = 2;
    }
  }
  return kind;
}

IGUANA_INLINE void json_copy_bytes(char* dest, const char* source,
                                   size_t size) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  if (size >= 16) {
    const auto* source_end = source + size;
    auto* dest_end = dest + size;
    for (; size >= 16; size -= 16, dest += 16, source += 16) {
      _mm_storeu_si128(
          reinterpret_cast<__m128i*>(dest),
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(source)));
    }
    if (size != 0) {
      _mm_storeu_si128(
          reinterpret_cast<__m128i*>(dest_end - 16),
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(source_end - 16)));
    }
    return;
  }
#endif
  if (size >= 8) {
    for (size_t i = 0; i + 8 <= size; i += 8) {
      uint64_t word;
      std::memcpy(&word, source + i, sizeof(word));
      std::memcpy(dest + i, &word, sizeof(word));
    }
    uint64_t word;
    std::memcpy(&word, source + size - 8, sizeof(word));
    std::memcpy(dest + size - 8, &word, sizeof(word));
    return;
  }
  if (size >= 4) {
    uint32_t head, tail;
    std::memcpy(&head, source, sizeof(head));
    std::memcpy(&tail, source + size - 4, sizeof(tail));
    std::memcpy(dest, &head, sizeof(head));
    std::memcpy(dest + size - 4, &tail, sizeof(tail));
    return;
  }
  for (size_t i = 0; i < size; ++i) {
    dest[i] = source[i];
  }
}

#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
// The block starts on a code point boundary. Return the length of the
// complete prefix, or zero to let the scalar path check special lead bytes
// and report errors at their original offset.
IGUANA_INLINE unsigned json_utf8_prefix(__m128i bytes) noexcept {
  const auto non_ascii = static_cast<unsigned>(_mm_movemask_epi8(bytes));
  if (!non_ascii) {
    return 16;
  }
  const auto continuation = static_cast<unsigned>(
      _mm_movemask_epi8(_mm_cmplt_epi8(bytes, _mm_set1_epi8(-64))));
  const auto leads = non_ascii ^ continuation;
  const auto long_leads =
      non_ascii & static_cast<unsigned>(_mm_movemask_epi8(
                      _mm_cmpgt_epi8(bytes, _mm_set1_epi8(-33))));
  const auto four_byte =
      non_ascii & static_cast<unsigned>(_mm_movemask_epi8(
                      _mm_cmpgt_epi8(bytes, _mm_set1_epi8(-17))));
  // Each lead requires one continuation, and the longer forms require more.
  const auto expected = (leads << 1) | (long_leads << 2) | (four_byte << 3);
  if (continuation != (expected & 0xffffu)) {
    return 0;
  }
  const auto invalid = _mm_or_si128(_mm_cmplt_epi8(bytes, _mm_set1_epi8(-62)),
                                    _mm_cmpgt_epi8(bytes, _mm_set1_epi8(-12)));
  if (leads & static_cast<unsigned>(_mm_movemask_epi8(invalid))) {
    return 0;
  }
  // E0, ED, F0 and F4 restrict the following byte. The next byte for the
  // last position is outside the chunk, so ignore that bit.
  const auto next = _mm_srli_si128(bytes, 1);
  const auto next_ge_a0 = _mm_cmpgt_epi8(next, _mm_set1_epi8(-97));
  const auto next_ge_90 = _mm_cmpgt_epi8(next, _mm_set1_epi8(-113));
  const auto e0 = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(-32));
  const auto ed = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(-19));
  const auto f0 = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(-16));
  const auto f4 = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(-12));
  const auto bad = _mm_or_si128(_mm_or_si128(_mm_andnot_si128(next_ge_a0, e0),
                                             _mm_and_si128(ed, next_ge_a0)),
                                _mm_or_si128(_mm_andnot_si128(next_ge_90, f0),
                                             _mm_and_si128(f4, next_ge_90)));
  if (static_cast<unsigned>(_mm_movemask_epi8(bad)) & 0x7fffu) {
    return 0;
  }
  const auto incomplete =
      (leads & 0x8000u) | (long_leads & 0x4000u) | (four_byte & 0x2000u);
  return incomplete ? countr_zero(incomplete) : 16;
}
#endif
#if IGUANA_DETAIL_AVX2
__attribute__((target("avx2"), always_inline)) inline unsigned
json_utf8_prefix_avx2(__m256i bytes) noexcept {
  const auto non_ascii = static_cast<unsigned>(_mm256_movemask_epi8(bytes));
  if (!non_ascii) {
    return 32;
  }
  const auto cont_v = _mm256_cmpgt_epi8(_mm256_set1_epi8(-64), bytes);
  const unsigned continuation =
      static_cast<unsigned>(_mm256_movemask_epi8(cont_v));
  const unsigned leads = non_ascii ^ continuation;
  const unsigned long_leads =
      non_ascii & static_cast<unsigned>(_mm256_movemask_epi8(
                      _mm256_cmpgt_epi8(bytes, _mm256_set1_epi8(-33))));
  const unsigned four_byte =
      non_ascii & static_cast<unsigned>(_mm256_movemask_epi8(
                      _mm256_cmpgt_epi8(bytes, _mm256_set1_epi8(-17))));
  const auto expected = (static_cast<std::uint64_t>(leads) << 1) |
                        (static_cast<std::uint64_t>(long_leads) << 2) |
                        (static_cast<std::uint64_t>(four_byte) << 3);
  if (continuation != static_cast<unsigned>(expected)) {
    return 0;
  }
  const auto invalid =
      _mm256_or_si256(_mm256_cmpgt_epi8(_mm256_set1_epi8(-62), bytes),
                      _mm256_cmpgt_epi8(bytes, _mm256_set1_epi8(-12)));
  if (leads & static_cast<unsigned>(_mm256_movemask_epi8(invalid))) {
    return 0;
  }
  const auto dup_hi = _mm256_permute2x128_si256(bytes, bytes, 0x33);
  const auto next = _mm256_alignr_epi8(dup_hi, bytes, 1);
  const auto next_ge_a0 = _mm256_cmpgt_epi8(next, _mm256_set1_epi8(-97));
  const auto next_ge_90 = _mm256_cmpgt_epi8(next, _mm256_set1_epi8(-113));
  const auto e0 = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(-32));
  const auto ed = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(-19));
  const auto f0 = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(-16));
  const auto f4 = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(-12));
  const auto bad =
      _mm256_or_si256(_mm256_or_si256(_mm256_andnot_si256(next_ge_a0, e0),
                                      _mm256_and_si256(ed, next_ge_a0)),
                      _mm256_or_si256(_mm256_andnot_si256(next_ge_90, f0),
                                      _mm256_and_si256(f4, next_ge_90)));
  if (static_cast<unsigned>(_mm256_movemask_epi8(bad)) & 0x7fffffffu) {
    return 0;
  }
  const unsigned incomplete = (leads & 0x80000000u) |
                              (long_leads & 0x40000000u) |
                              (four_byte & 0x20000000u);
  return incomplete ? static_cast<unsigned>(countr_zero(
                          static_cast<unsigned long long>(incomplete)))
                    : 32;
}

// Scans JSON string content in 32-byte blocks. Returns the first quote,
// backslash, control byte or the position where fewer than 32 bytes remain.
__attribute__((target("avx2"))) inline const char* json_scan_string_body_avx2(
    const char* p, const char* last, const char*& error) noexcept {
  while (last - p >= 32) {
    const auto bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    const auto count = json_utf8_prefix_avx2(bytes);
    if (count != 0) {
      const auto control = _mm256_cmpeq_epi8(
          _mm256_max_epu8(bytes, _mm256_set1_epi8(31)), _mm256_set1_epi8(31));
      const auto delimiter =
          _mm256_or_si256(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('"')),
                          _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('\\')));
      const auto stop = static_cast<unsigned>(
          _mm256_movemask_epi8(_mm256_or_si256(control, delimiter)));
      const auto valid_bits = count == 32 ? 0xffffffffu : ((1u << count) - 1u);
      const auto hits = stop & valid_bits;
      if (hits) {
        return p + countr_zero(hits);
      }
      p += count;
      continue;
    }
    const auto byte = static_cast<unsigned char>(*p);
    if (byte == '"' || byte == '\\' || byte < 0x20) {
      return p;
    }
    if (byte < 0x80) {
      ++p;
      continue;
    }
    const auto next = json_utf8_end(p, last);
    if (!next) {
      error = p;
      return nullptr;
    }
    p = next;
  }
  return p;
}

struct json_utf8_lookup_tables {
  alignas(16) uint8_t b1h[16];
  alignas(16) uint8_t b1l[16];
  alignas(16) uint8_t b2h[16];
  constexpr json_utf8_lookup_tables()
      : b1h{2, 2, 2, 2, 2, 2, 2, 2, 128, 128, 128, 128, 33, 1, 21, 73},
        b1l{231, 163, 131, 131, 139, 203, 203, 203,
            203, 203, 203, 203, 203, 219, 203, 203},
        b2h{1, 1, 1, 1, 1, 1, 1, 1, 230, 174, 186, 186, 1, 1, 1, 1} {}
};
inline constexpr json_utf8_lookup_tables json_utf8_lookup_tables_{};

__attribute__((target("avx2"), always_inline)) inline void
json_utf8_lookup_block_avx2(__m256i input, __m128i& carry, __m256i& error,
                            __m256i t1h, __m256i t1l, __m256i t2h) noexcept {
  const auto mask0f = _mm256_set1_epi8(0x0f);
  const auto c60 = _mm256_set1_epi8(0x60);
  const auto c70 = _mm256_set1_epi8(0x70);
  const auto c80 = _mm256_set1_epi8(0x80);
  const auto lo = _mm256_castsi256_si128(input);
  const auto prev_lane =
      _mm256_inserti128_si256(_mm256_castsi128_si256(carry), lo, 1);
  const auto prev1 = _mm256_alignr_epi8(input, prev_lane, 15);
  const auto prev2 = _mm256_alignr_epi8(input, prev_lane, 14);
  const auto prev3 = _mm256_alignr_epi8(input, prev_lane, 13);
  const auto p1hi = _mm256_and_si256(_mm256_srli_epi16(prev1, 4), mask0f);
  const auto p1lo = _mm256_and_si256(prev1, mask0f);
  const auto uhi = _mm256_and_si256(_mm256_srli_epi16(input, 4), mask0f);
  const auto sc =
      _mm256_and_si256(_mm256_and_si256(_mm256_shuffle_epi8(t1h, p1hi),
                                        _mm256_shuffle_epi8(t1l, p1lo)),
                       _mm256_shuffle_epi8(t2h, uhi));
  const auto m23 = _mm256_or_si256(_mm256_subs_epu8(prev2, c60),
                                   _mm256_subs_epu8(prev3, c70));
  error =
      _mm256_or_si256(error, _mm256_xor_si256(_mm256_and_si256(m23, c80), sc));
  carry = _mm256_extracti128_si256(input, 1);
}

__attribute__((target("avx2"))) bool json_utf8_valid_avx2(
    const char* first, const char* last) noexcept {
  const auto t1h = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b1h)));
  const auto t1l = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b1l)));
  const auto t2h = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b2h)));
  const auto zero = _mm256_setzero_si256();
  __m256i error = zero;
  __m128i carry = _mm_setzero_si128();
  const auto size = static_cast<size_t>(last - first);
  const auto* p = first;
  size_t remaining = size;
  while (remaining >= 32) {
    const auto input = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    json_utf8_lookup_block_avx2(input, carry, error, t1h, t1l, t2h);
    p += 32;
    remaining -= 32;
  }
  if (remaining != 0) {
    alignas(32) char tail[32] = {};
    std::memcpy(tail, p, remaining);
    const auto input =
        _mm256_load_si256(reinterpret_cast<const __m256i*>(tail));
    json_utf8_lookup_block_avx2(input, carry, error, t1h, t1l, t2h);
  }
  else if (size != 0) {
    json_utf8_lookup_block_avx2(zero, carry, error, t1h, t1l, t2h);
  }
  const auto eq = _mm256_cmpeq_epi8(error, zero);
  return static_cast<unsigned>(_mm256_movemask_epi8(eq)) == 0xffffffffu;
}

__attribute__((target("avx2"))) bool json_utf8_copy_valid_avx2(
    char* dest, const char* first, const char* last) noexcept {
  const auto t1h = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b1h)));
  const auto t1l = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b1l)));
  const auto t2h = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b2h)));
  const auto zero = _mm256_setzero_si256();
  __m256i error = zero;
  __m128i carry = _mm_setzero_si128();
  const auto size = static_cast<size_t>(last - first);
  const auto* p = first;
  auto* out = dest;
  size_t remaining = size;
  while (remaining >= 32) {
    const auto input = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out), input);
    json_utf8_lookup_block_avx2(input, carry, error, t1h, t1l, t2h);
    p += 32;
    out += 32;
    remaining -= 32;
  }
  if (remaining != 0) {
    alignas(32) char tail[32] = {};
    std::memcpy(tail, p, remaining);
    for (size_t i = 0; i < remaining; ++i) {
      out[i] = p[i];
    }
    const auto input =
        _mm256_load_si256(reinterpret_cast<const __m256i*>(tail));
    json_utf8_lookup_block_avx2(input, carry, error, t1h, t1l, t2h);
  }
  else if (size != 0) {
    json_utf8_lookup_block_avx2(zero, carry, error, t1h, t1l, t2h);
  }
  const auto eq = _mm256_cmpeq_epi8(error, zero);
  return static_cast<unsigned>(_mm256_movemask_epi8(eq)) == 0xffffffffu;
}

alignas(32) inline constexpr uint8_t json_utf8_byte_indices[32] = {
    0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};

// Finds the closing quote of a non-escaped string and validates its UTF-8.
// Returns 0 when a valid quote was found, or 1 when the slow path is needed.
__attribute__((target("avx2"))) inline int json_find_string_end_avx2(
    const char* start, const char* last, const char*& stop) noexcept {
  const auto t1h = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b1h)));
  const auto t1l = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b1l)));
  const auto t2h = _mm256_broadcastsi128_si256(_mm_load_si128(
      reinterpret_cast<const __m128i*>(json_utf8_lookup_tables_.b2h)));
  const auto zero = _mm256_setzero_si256();
  const auto c1f = _mm256_set1_epi8(0x1f);
  const auto quote = _mm256_set1_epi8('"');
  const auto slash = _mm256_set1_epi8('\\');
  const auto indices = _mm256_load_si256(
      reinterpret_cast<const __m256i*>(json_utf8_byte_indices));
  __m256i error = zero;
  __m128i carry = _mm_setzero_si128();
  const auto* p = start;
  while (last - p >= 32) {
    const auto input = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    const auto stop_mask =
        _mm256_or_si256(_mm256_cmpeq_epi8(_mm256_subs_epu8(input, c1f), zero),
                        _mm256_or_si256(_mm256_cmpeq_epi8(input, quote),
                                        _mm256_cmpeq_epi8(input, slash)));
    const auto bits = static_cast<unsigned>(_mm256_movemask_epi8(stop_mask));
    if (bits == 0) {
      json_utf8_lookup_block_avx2(input, carry, error, t1h, t1l, t2h);
      p += 32;
      continue;
    }
    const auto pos = static_cast<unsigned>(countr_zero(bits));
    if (p[pos] != '"') {
      return 1;
    }
    const auto keep =
        _mm256_cmpgt_epi8(_mm256_set1_epi8(static_cast<char>(pos)), indices);
    json_utf8_lookup_block_avx2(_mm256_and_si256(input, keep), carry, error,
                                t1h, t1l, t2h);
    const auto eq = _mm256_cmpeq_epi8(error, zero);
    if (static_cast<unsigned>(_mm256_movemask_epi8(eq)) != 0xffffffffu) {
      return 1;
    }
    stop = p + pos;
    return 0;
  }
  const auto remaining = static_cast<size_t>(last - p);
  if (remaining == 0) {
    return 1;
  }
  alignas(32) char tail[32] = {};
  std::memcpy(tail, p, remaining);
  const auto input = _mm256_load_si256(reinterpret_cast<const __m256i*>(tail));
  const auto stop_mask =
      _mm256_or_si256(_mm256_cmpeq_epi8(_mm256_subs_epu8(input, c1f), zero),
                      _mm256_or_si256(_mm256_cmpeq_epi8(input, quote),
                                      _mm256_cmpeq_epi8(input, slash)));
  const auto valid_bits = (1u << remaining) - 1u;
  const auto bits =
      static_cast<unsigned>(_mm256_movemask_epi8(stop_mask)) & valid_bits;
  if (bits == 0) {
    return 1;
  }
  const auto pos = static_cast<unsigned>(countr_zero(bits));
  if (p[pos] != '"') {
    return 1;
  }
  const auto keep =
      _mm256_cmpgt_epi8(_mm256_set1_epi8(static_cast<char>(pos)), indices);
  json_utf8_lookup_block_avx2(_mm256_and_si256(input, keep), carry, error, t1h,
                              t1l, t2h);
  const auto eq = _mm256_cmpeq_epi8(error, zero);
  if (static_cast<unsigned>(_mm256_movemask_epi8(eq)) != 0xffffffffu) {
    return 1;
  }
  stop = p + pos;
  return 0;
}
#endif

template <typename Word>
IGUANA_INLINE bool json_equal_key_words(std::string_view a,
                                        std::string_view b) noexcept {
  Word a_first, b_first, a_last, b_last;
  const auto tail = a.size() - sizeof(Word);
  std::memcpy(&a_first, a.data(), sizeof(Word));
  std::memcpy(&b_first, b.data(), sizeof(Word));
  std::memcpy(&a_last, a.data() + tail, sizeof(Word));
  std::memcpy(&b_last, b.data() + tail, sizeof(Word));
  return ((a_first ^ b_first) | (a_last ^ b_last)) == 0;
}

IGUANA_INLINE bool json_equal_keys(std::string_view a,
                                   std::string_view b) noexcept {
  const auto size = a.size();
  if (size != b.size()) {
    return false;
  }
  if (size == 0 || a.data() == b.data()) {
    return true;
  }
  if (size <= 16) {
    if (size >= 8) {
      return json_equal_key_words<uint64_t>(a, b);
    }
    if (size >= 4) {
      return json_equal_key_words<uint32_t>(a, b);
    }
    return a.front() == b.front() && a.back() == b.back() &&
           a[size / 2] == b[size / 2];
  }
  return std::memcmp(a.data(), b.data(), size) == 0;
}

inline constexpr auto json_hex_digits = [] {
  std::array<uint8_t, 256> digits{};
  for (auto& digit : digits) {
    digit = 0xff;
  }
  for (unsigned i = 0; i < 10; ++i) {
    digits['0' + i] = static_cast<uint8_t>(i);
  }
  for (unsigned i = 0; i < 6; ++i) {
    digits['a' + i] = digits['A' + i] = static_cast<uint8_t>(i + 10);
  }
  return digits;
}();

class json_parser {
 public:
  explicit json_parser(json_storage& storage) : storage_(storage) {}

  json_parser(json_storage& storage, std::string_view input)
      : json_parser(storage) {
    initial_input_ = input;
    has_initial_input_ = true;
  }

  json_index parse(std::string_view input) {
    json_write_hint_state.clear();
    storage_.nodes.clear();
    storage_.children.clear();
    pending_.clear();
    constexpr size_t max_input = (no_json_index - 64) / 2;
    if (input.size() > max_input) {
      begin_ = p_ = end_ = "";
      throw json_parse_error(json_errc::capacity, 0);
    }
    std::string copy;
    const char* data = input.data();
    if (!input.empty()) {
      const char* strings_data = storage_.strings.data();
      std::less<const char*> less;
      if (!less(data, strings_data) &&
          less(data, strings_data + storage_.strings.size())) {
        copy.assign(input);
        data = copy.data();
      }
    }
    storage_.strings.clear();
    const size_t input_size = input.size();
    const size_t needed = input_size * 2 + 64;
    if (storage_.strings.capacity() < needed) {
      storage_.strings.reserve(needed);
    }
    storage_.strings.resize(needed);
    if (input_size != 0) {
      std::memcpy(storage_.strings.data(), data, input_size);
    }
    // Zero padding lets string and number scans read a full 16-byte block
    // at or past the input end.
    begin_ = storage_.strings.data();
    p_ = begin_;
    end_ = begin_ + input_size;
    strings_pos_ = input_size + 16;
    return parse_owned();
  }

  json_index parse() {
    if (has_initial_input_) {
      has_initial_input_ = false;
      return parse(initial_input_);
    }
    return parse(std::string_view{});
  }

 private:
  json_index parse_owned() {
    if (end_ - p_ >= 3 && std::memcmp(p_, "\xef\xbb\xbf", 3) == 0) {
      p_ += 3;
    }
    reserve_storage(static_cast<size_t>(end_ - p_));
    skip_ws();
    auto root = parse_value(0);
    skip_ws();
    if (p_ != end_) {
      fail(json_errc::trailing_input);
    }
    std::memset(storage_.strings.data() + strings_pos_, 0, 16);
    storage_.strings.resize(strings_pos_ + 16);
    return root;
  }

  IGUANA_INLINE json_index add_node(json_node node) {
    const auto index = static_cast<json_index>(storage_.nodes.size());
    storage_.nodes.push_back(node);
    return index;
  }

  void reserve_storage(size_t size) {
    if (size <= reserved_input_size_) {
      return;
    }
    auto node_capacity = size / 9 + 1;
    auto child_capacity = size / 16;
    if (size >= 128 * 1024) {
      // A small prefix distinguishes text-heavy input from dense values.
      // These are capacity estimates. The arenas can grow during parsing.
      constexpr size_t sample_size = 2048;
      const auto sample_end = p_ + sample_size;
      size_t values = 1;
      size_t keys = 0;
      size_t string_bytes = 0;
      auto cursor = p_;
      while (cursor != sample_end) {
        switch (*cursor++) {
          case '[':
          case '{':
          case ',':
            ++values;
            break;
          case ':':
            ++keys;
            break;
          case '"': {
            const auto first = cursor;
            while (cursor != sample_end) {
              const auto c = *cursor++;
              if (c == '"') {
                break;
              }
              if (c == '\\' && cursor != sample_end) {
                ++cursor;
              }
            }
            string_bytes += cursor - first;
            break;
          }
        }
      }
      const auto scale = static_cast<uint64_t>(size);
      // A short numeric prefix can underestimate the density of later arrays.
      if (string_bytes >= sample_size / 16) {
        node_capacity = static_cast<size_t>(
            std::clamp<uint64_t>((values + keys) * scale / sample_size + 1,
                                 size / 24 + 1, node_capacity));
        child_capacity = static_cast<size_t>(
            std::min<uint64_t>(values * scale / sample_size, child_capacity));
      }
    }
    storage_.nodes.reserve(node_capacity);
    storage_.children.reserve(child_capacity);
    reserved_input_size_ = size;
  }

  [[noreturn]] void fail(json_errc reason) const {
    throw json_parse_error(reason, static_cast<size_t>(p_ - begin_));
  }

  IGUANA_INLINE void skip_ws() noexcept {
    if (IGUANA_ST_UNLIKELY(json_space(*p_))) {
      p_ = json_skip_space_slow(p_, end_);
    }
  }

  IGUANA_INLINE bool consume(char c) noexcept {
    if (IGUANA_ST_UNLIKELY(*p_ != c)) {
      return false;
    }
    ++p_;
    return true;
  }

  template <size_t N>
  IGUANA_INLINE json_index literal(const char (&word)[N], json_node node) {
    constexpr auto size = N - 1;
    if (static_cast<size_t>(end_ - p_) < size) {
      fail(json_errc::unexpected_end);
    }
    if (std::memcmp(p_, word, size) != 0) {
      fail(json_errc::unexpected_token);
    }
    p_ += size;
    return add_node(node);
  }

  IGUANA_INLINE json_index parse_value(unsigned depth) {
    if (IGUANA_ST_UNLIKELY(p_ == end_)) {
      fail(json_errc::unexpected_end);
    }
    switch (*p_) {
      case 'n':
        return literal("null", {});
      case 't':
        return literal("true", {1, 0, json_kind::boolean});
      case 'f':
        return literal("false", {0, 0, json_kind::boolean});
      case '"':
        return add_node(parse_string());
      case '[':
        return parse_array(depth);
      case '{':
        return parse_object(depth);
      default:
        if (*p_ == '-' || json_digit(*p_)) {
          return add_node(parse_number());
        }
        fail(json_errc::unexpected_token);
    }
  }

  IGUANA_INLINE json_index open_scope(unsigned depth, json_kind kind) {
    if (depth == json_max_depth) {
      fail(json_errc::nesting_limit);
    }
    ++p_;
    skip_ws();
    return add_node({0, 0, kind});
  }

  json_index parse_array(unsigned depth) {
    auto index = open_scope(depth, json_kind::array);
    if (consume(']')) {
      return index;
    }
    const auto start = pending_.size();
    const auto first_child = static_cast<json_index>(storage_.nodes.size());
    json_index count = 0;
    bool dense = true;
    for (;;) {
      skip_ws();
      auto value = parse_value(depth + 1);
      if (dense && storage_.nodes.size() != size_t(first_child) + count + 1) {
        for (json_index i = 0; i < count; ++i) {
          pending_.push_back({no_json_index, first_child + i});
        }
        dense = false;
      }
      if (!dense) {
        pending_.push_back({no_json_index, value});
      }
      ++count;
      auto separator = *p_;
      if (IGUANA_ST_UNLIKELY(json_space(separator))) {
        p_ = json_skip_space_slow(p_, end_);
        separator = *p_;
      }
      if (separator == ',') {
        ++p_;
        continue;
      }
      if (IGUANA_ST_UNLIKELY(separator != ']')) {
        fail(json_errc::expected_separator);
      }
      ++p_;
      break;
    }
    if (dense) {
      auto& node = storage_.nodes[index];
      node.size = count;
      node.set_children(first_child, no_json_index);
    }
    else {
      finish_scope(index, start);
    }
    return index;
  }

  json_index parse_object(unsigned depth) {
    auto index = open_scope(depth, json_kind::object);
    if (consume('}')) {
      return index;
    }
    const auto start = pending_.size();
    json_index previous = no_json_index;
    for (;;) {
      if (IGUANA_ST_UNLIKELY(*p_ != '"')) {
        fail(json_errc::expected_key);
      }
      auto key = parse_key(previous);
      previous = key;
      if (IGUANA_ST_UNLIKELY(*p_ != ':')) {
        skip_ws();
        if (*p_ != ':') {
          fail(json_errc::expected_colon);
        }
      }
      ++p_;
      skip_ws();
      auto value = parse_value(depth + 1);
      pending_.push_back({key, value});
      auto separator = *p_;
      if (IGUANA_ST_UNLIKELY(json_space(separator))) {
        p_ = json_skip_space_slow(p_, end_);
        separator = *p_;
      }
      if (separator == ',') {
        ++p_;
        skip_ws();
        continue;
      }
      if (IGUANA_ST_UNLIKELY(separator != '}')) {
        fail(json_errc::expected_separator);
      }
      ++p_;
      break;
    }
    auto first = pending_.begin() + start;
    const auto members = pending_.size() - start;
    if (members > json_storage::linear_object_limit) {
      storage_.sort_members(first, pending_.end());
      auto same_key = [&](json_child a, json_child b) {
        return storage_.key(a) == storage_.key(b);
      };
      if (std::adjacent_find(first, pending_.end(), same_key) !=
          pending_.end()) {
        fail(json_errc::duplicate_key);
      }
    }
    else if (members > 16) {
      validate_medium_object(first, pending_.end());
    }
    else if (members == 2) {
      if (json_equal_keys(storage_.key(first[0]), storage_.key(first[1]))) {
        fail(json_errc::duplicate_key);
      }
    }
    else if (members > 2) {
      uint64_t seen = 0;
      for (auto it = first; it != pending_.end(); ++it) {
        auto key = storage_.key(*it);
        // A duplicate must share its bit. Resolve collisions with full keys.
        auto bit = uint64_t{1} << (key_hash(key) & 63);
        if ((seen & bit) && std::any_of(first, it, [&](json_child child) {
              return storage_.key(child) == key;
            })) {
          fail(json_errc::duplicate_key);
        }
        seen |= bit;
      }
    }
    finish_scope(index, start);
    return index;
  }

  static size_t key_hash(std::string_view key) noexcept {
    auto hash = key.size() * 11;
    if (!key.empty()) {
      hash += static_cast<unsigned char>(key.front()) * 17 +
              static_cast<unsigned char>(key.back()) * 13;
    }
    return hash;
  }

  template <typename Iterator>
  void validate_medium_object(Iterator first, Iterator last) {
    std::array<uint8_t, 128> positions{};
    for (auto it = first; it != last; ++it) {
      auto key = storage_.key(*it);
      auto slot = key_hash(key) & (positions.size() - 1);
      while (auto position = positions[slot]) {
        if (storage_.key(first[position - 1]) == key) {
          fail(json_errc::duplicate_key);
        }
        slot = (slot + 1) & (positions.size() - 1);
      }
      positions[slot] = static_cast<uint8_t>((it - first) + 1);
    }
  }

  void finish_scope(json_index index, size_t start) {
    auto& node = storage_.nodes[index];
    node.size = dom_index(pending_.size() - start);
    const auto offset = dom_index(storage_.children.size());
    dom_index(size_t(offset) + node.size);
    node.set_children(offset, node.size);
    storage_.children.insert(storage_.children.end(), pending_.begin() + start,
                             pending_.end());
    pending_.resize(start);
  }

  static constexpr int invalid_exponent = std::numeric_limits<int>::min();

  int try_parse_exponent() {
    const char* p = p_ + 1;
    bool negative = false;
    if (*p == '+' || *p == '-') {
      negative = *p == '-';
      ++p;
    }
    if (!json_digit(*p)) {
      return invalid_exponent;
    }
    int value = 0;
    int digits = 0;
    while (json_digit(*p)) {
      if (++digits > 3) {
        return invalid_exponent;
      }
      value = value * 10 + (*p++ - '0');
    }
    p_ = p;
    return negative ? -value : value;
  }

  IGUANA_NOINLINE static json_node try_make_real_slow(uint64_t significand,
                                                      int exponent,
                                                      bool negative) {
    using format = fast_float::binary_format<double>;
    auto mantissa = fast_float::compute_float<format>(exponent, significand);
    if (mantissa.power2 <= 0) {
      return {};
    }
    double value;
    fast_float::to_float(negative, mantissa, value);
    if (!std::isfinite(value)) {
      return {};
    }
    return json_node::real(value);
  }

  static json_node try_make_real(uint64_t significand, int exponent,
                                 bool negative) {
    using format = fast_float::binary_format<double>;
    if (IGUANA_ST_LIKELY(exponent >= format::min_exponent_fast_path() &&
                         exponent <= format::max_exponent_fast_path() &&
                         significand <= format::max_mantissa_fast_path())) {
      double value = static_cast<double>(significand);
      if (exponent < 0) {
        value = value / format::exact_power_of_ten(-exponent);
      }
      else {
        value = value * format::exact_power_of_ten(exponent);
      }
      return json_node::real(negative ? -value : value);
    }
    return try_make_real_slow(significand, exponent, negative);
  }

  struct json_u64_parse {
    uint64_t value;
    bool ok;
  };

  IGUANA_NOINLINE static json_u64_parse json_parse_u64_exact(const char* first,
                                                             const char* last) {
    uint64_t value = 0;
    auto result = std::from_chars(first, last, value);
    if (result.ec != std::errc{}) {
      return {0, false};
    }
    return {value, true};
  }

  json_node parse_number() {
    const auto start = p_;
    const bool negative = consume('-');
    if (!json_digit(*p_)) {
      fail(json_errc::invalid_number);
    }
    const auto digits = p_;
    uint64_t value = 0;
    if (*p_ == '0') {
      ++p_;
      if (json_digit(*p_)) {
        fail(json_errc::invalid_number);
      }
    }
    else {
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
      const auto run = json_digit_run16(p_);
      if (run < 16) {
        value = json_parse_digits_le16(p_, run);
        p_ += run;
      }
      else {
        value = json_parse_digits_le16(p_, 16);
        p_ += 16;
        while (json_digit(*p_)) {
          value = value * 10 + static_cast<unsigned>(*p_++ - '0');
        }
      }
#else
      while (fast_float::is_made_of_eight_digits_fast(p_)) {
        value = value * 100000000 + fast_float::parse_eight_digits_unrolled(p_);
        p_ += 8;
      }
      if (json_four_digits(p_)) {
        value = value * 10000 + json_parse_four_digits(p_);
        p_ += 4;
      }
      while (json_digit(*p_)) {
        value = value * 10 + static_cast<unsigned>(*p_++ - '0');
      }
#endif
    }
    auto digits_count = p_ - digits;
    if (*p_ == '.') {
      return parse_fraction(start, value, digits_count, negative);
    }
    if (*p_ == 'e' || *p_ == 'E') {
      if (digits_count <= 19) {
        const int exponent = try_parse_exponent();
        if (exponent != invalid_exponent) {
          const auto node = try_make_real(value, exponent, negative);
          if (node.kind == json_kind::real) {
            return node;
          }
        }
      }
      return parse_real(start);
    }
    if (digits_count <= 20) {
      if (digits_count == 20) {
        const auto result = json_parse_u64_exact(digits, p_);
        if (!result.ok) {
          return parse_real(start);
        }
        value = result.value;
      }
      if (negative) {
        constexpr auto min_magnitude = uint64_t{1} << 63;
        if (value == min_magnitude) {
          return json_node::integer(std::numeric_limits<int64_t>::min());
        }
        if (value < min_magnitude) {
          return json_node::integer(-static_cast<int64_t>(value));
        }
      }
      else if (value <=
               static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return json_node::integer(static_cast<int64_t>(value));
      }
      else {
        return {value, 0, json_kind::unsigned_integer};
      }
    }
    return parse_real(start);
  }

  json_node parse_fraction(const char* first, uint64_t significand,
                           std::ptrdiff_t integer_digits, bool negative) {
    const auto fraction = ++p_;
    if (!json_digit(*p_)) {
      fail(json_errc::invalid_number);
    }
    uint64_t fraction_value = 0;
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    {
      const auto run = json_digit_run16(p_);
      if (run < 16) {
        fraction_value = json_parse_digits_le16(p_, run);
        p_ += run;
      }
      else {
        fraction_value = json_parse_digits_le16(p_, 16);
        p_ += 16;
        while (json_digit(*p_)) {
          fraction_value =
              fraction_value * 10 + static_cast<unsigned>(*p_++ - '0');
        }
      }
    }
#else
    while (fast_float::is_made_of_eight_digits_fast(p_)) {
      fraction_value = fraction_value * 100000000 +
                       fast_float::parse_eight_digits_unrolled(p_);
      p_ += 8;
    }
    if (json_four_digits(p_)) {
      fraction_value = fraction_value * 10000 + json_parse_four_digits(p_);
      p_ += 4;
    }
    while (json_digit(*p_)) {
      fraction_value = fraction_value * 10 + static_cast<unsigned>(*p_++ - '0');
    }
#endif
    const auto digits = p_ - fraction;
    if (integer_digits + digits <= 19) {
      const auto combined =
          significand * to_chars_decimal.pow10[digits] + fraction_value;
      if (*p_ == 'e' || *p_ == 'E') {
        const int exponent = try_parse_exponent();
        if (exponent != invalid_exponent) {
          const auto node = try_make_real(
              combined, static_cast<int>(exponent - digits), negative);
          if (node.kind == json_kind::real) {
            return node;
          }
        }
        return parse_real(first);
      }
      using format = fast_float::binary_format<double>;
      double value;
      if (combined <= format::max_mantissa_fast_path()) {
        value =
            static_cast<double>(combined) / format::exact_power_of_ten(digits);
        return json_node::real(negative ? -value : value);
      }
      auto mantissa = fast_float::compute_float<format>(-digits, combined);
      if (mantissa.power2 >= 0) {
        fast_float::to_float(negative, mantissa, value);
        return json_node::real(value);
      }
    }
    return parse_real(first);
  }

  IGUANA_NOINLINE json_node parse_real(const char* first) {
    double value{};
    auto result = fast_float::from_chars(first, end_, value);
    if (result.ec != std::errc{} || !std::isfinite(value)) {
      fail(json_errc::invalid_number);
    }
    p_ = result.ptr;
    return json_node::real(value);
  }

  unsigned hex4() {
    if (end_ - p_ < 4) {
      fail(json_errc::invalid_escape);
    }
    const auto a = json_hex_digits[static_cast<unsigned char>(p_[0])];
    const auto b = json_hex_digits[static_cast<unsigned char>(p_[1])];
    const auto c = json_hex_digits[static_cast<unsigned char>(p_[2])];
    const auto d = json_hex_digits[static_cast<unsigned char>(p_[3])];
    if ((a | b | c | d) > 15) {
      while (json_hex_digits[static_cast<unsigned char>(*p_)] <= 15) {
        ++p_;
      }
      fail(json_errc::invalid_escape);
    }
    p_ += 4;
    return (a << 12) | (b << 8) | (c << 4) | d;
  }

  struct escape_output {
    char* end;
    void push_back(char c) noexcept { *end++ = c; }
  };

  void escape(escape_output& out, bool& needs_escape) {
    ++p_;
    if (p_ == end_) {
      fail(json_errc::unexpected_end);
    }
    const auto c = *p_++;
    switch (c) {
      case '"':
      case '\\':
        needs_escape = true;
        out.push_back(c);
        return;
      case '/':
        out.push_back(c);
        return;
      case 'b':
        needs_escape = true;
        out.push_back('\b');
        return;
      case 'f':
        needs_escape = true;
        out.push_back('\f');
        return;
      case 'n':
        needs_escape = true;
        out.push_back('\n');
        return;
      case 'r':
        needs_escape = true;
        out.push_back('\r');
        return;
      case 't':
        needs_escape = true;
        out.push_back('\t');
        return;
      case 'u': {
        auto code = hex4();
        if (code >= 0xD800 && code <= 0xDBFF) {
          if (!consume('\\') || !consume('u')) {
            fail(json_errc::invalid_escape);
          }
          auto low = hex4();
          if (low < 0xDC00 || low > 0xDFFF) {
            fail(json_errc::invalid_escape);
          }
          code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
        }
        else if (code >= 0xDC00 && code <= 0xDFFF) {
          fail(json_errc::invalid_escape);
        }
        if (code < 0x20 || code == '"' || code == '\\') {
          needs_escape = true;
        }
        encode_utf8(out, code);
        return;
      }
      default:
        fail(json_errc::invalid_escape);
    }
  }

  void append_escapes(char*& out, bool& needs_escape) {
    do {
      bool decoded_fast = false;
      if (end_ - p_ >= 6 && p_[1] == 'u') {
        const auto a = json_hex_digits[static_cast<unsigned char>(p_[2])];
        const auto b = json_hex_digits[static_cast<unsigned char>(p_[3])];
        const auto c = json_hex_digits[static_cast<unsigned char>(p_[4])];
        const auto d = json_hex_digits[static_cast<unsigned char>(p_[5])];
        if ((a | b | c | d) <= 15) {
          const auto expected = p_;
          auto code = (static_cast<unsigned>(a) << 12) |
                      (static_cast<unsigned>(b) << 8) |
                      (static_cast<unsigned>(c) << 4) | d;
          p_ = expected + 6;
          decoded_fast = true;
          if (code >= 0xD800 && code <= 0xDBFF) {
            bool paired = false;
            if (end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
              const auto e = json_hex_digits[static_cast<unsigned char>(p_[2])];
              const auto f = json_hex_digits[static_cast<unsigned char>(p_[3])];
              const auto g = json_hex_digits[static_cast<unsigned char>(p_[4])];
              const auto h = json_hex_digits[static_cast<unsigned char>(p_[5])];
              if ((e | f | g | h) <= 15) {
                const auto low = (static_cast<unsigned>(e) << 12) |
                                 (static_cast<unsigned>(f) << 8) |
                                 (static_cast<unsigned>(g) << 4) | h;
                if (low >= 0xDC00 && low <= 0xDFFF) {
                  p_ += 6;
                  code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                  out[0] = static_cast<char>(0xF0 | (code >> 18));
                  out[1] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                  out[2] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                  out[3] = static_cast<char>(0x80 | (code & 0x3F));
                  out += 4;
                  paired = true;
                }
              }
            }
            if (!paired) {
              p_ = expected;
              decoded_fast = false;
            }
          }
          else if (code >= 0xDC00 && code <= 0xDFFF) {
            p_ = expected;
            decoded_fast = false;
          }
          else if (code < 0x80) {
            *out++ = static_cast<char>(code);
            if (code < 0x20 || code == '"' || code == '\\') {
              needs_escape = true;
            }
          }
          else if (code < 0x800) {
            out[0] = static_cast<char>(0xC0 | (code >> 6));
            out[1] = static_cast<char>(0x80 | (code & 0x3F));
            out += 2;
          }
          else if (decoded_fast) {
            out[0] = static_cast<char>(0xE0 | (code >> 12));
            out[1] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out[2] = static_cast<char>(0x80 | (code & 0x3F));
            out += 3;
          }
        }
      }
      if (!decoded_fast) {
        escape_output slow{out};
        escape(slow, needs_escape);
        out = slow.end;
      }
    } while (p_ != end_ && *p_ == '\\');
  }

  IGUANA_INLINE json_node parse_string() {
    const auto first = ++p_;
    p_ = json_ascii_end_fast(p_, end_);
    if (IGUANA_ST_LIKELY(*p_ == '"')) {
      return copy_string(first);
    }
    return parse_string_slow(first);
  }

  IGUANA_INLINE json_node copy_string(const char* first) {
    const auto offset =
        static_cast<uint64_t>(static_cast<json_index>(first - begin_));
    const auto size = static_cast<json_index>(p_++ - first);
    return {offset | json_node_plain_bits, size, json_kind::string};
  }

  IGUANA_INLINE json_index parse_key(json_index previous) {
    (void)previous;
    const auto first = ++p_;
    p_ = json_ascii_end_fast(p_, end_);
    if (IGUANA_ST_UNLIKELY(*p_ != '"')) {
      return add_node(parse_string_slow(first));
    }
    return add_node(copy_string(first));
  }

  // Advances p_ through string content until a quote, backslash, control
  // character or end, validating multi-byte UTF-8 along the way.
  IGUANA_INLINE const char* json_string_body_end(const char* p,
                                                 const char* last) {
#if IGUANA_DETAIL_AVX2
    if (__builtin_cpu_supports("avx2")) {
      const char* error = nullptr;
      p = json_scan_string_body_avx2(p, last, error);
      if (!p) {
        p_ = error;
        fail(json_errc::invalid_utf8);
      }
    }
#endif
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    while (last - p >= 16) {
      const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
      const auto count = json_utf8_prefix(bytes);
      if (count != 0) {
        const auto control = _mm_cmpeq_epi8(
            _mm_max_epu8(bytes, _mm_set1_epi8(31)), _mm_set1_epi8(31));
        const auto delimiter =
            _mm_or_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8('"')),
                         _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\\')));
        const auto stop = static_cast<unsigned>(
            _mm_movemask_epi8(_mm_or_si128(control, delimiter)));
        const auto valid_bits = count == 16 ? 0xffffu : ((1u << count) - 1u);
        const auto hits = stop & valid_bits;
        if (hits) {
          return p + countr_zero(hits);
        }
        p += count;
        continue;
      }
      const auto byte = static_cast<unsigned char>(*p);
      if (byte == '"' || byte == '\\' || byte < 0x20) {
        return p;
      }
      if (byte < 0x80) {
        ++p;
        continue;
      }
      const auto next = json_utf8_end(p, last);
      if (!next) {
        p_ = p;
        fail(json_errc::invalid_utf8);
      }
      p = next;
    }
#endif
    while (p != last) {
      const auto byte = static_cast<unsigned char>(*p);
      if (byte == '"' || byte == '\\' || byte < 0x20) {
        return p;
      }
      if (byte < 0x80) {
        ++p;
        continue;
      }
      const auto next = json_utf8_end(p, last);
      if (!next) {
        p_ = p;
        fail(json_errc::invalid_utf8);
      }
      p = next;
    }
    return p;
  }

  json_node parse_string_slow(const char* first) {
    bool needs_escape = false;
#if IGUANA_DETAIL_AVX2
    if (static_cast<unsigned char>(*p_) >= 0x80 &&
        __builtin_cpu_supports("avx2")) {
      const char* stop = nullptr;
      if (json_find_string_end_avx2(p_, end_, stop) == 0) {
        p_ = stop + 1;
        const auto size = static_cast<json_index>(stop - first);
        return {static_cast<uint64_t>(static_cast<json_index>(first - begin_)) |
                    json_node_plain_bits,
                size, json_kind::string};
      }
    }
#endif
    json_index offset = 0;
    bool escaped = false;
    char* out = nullptr;
    char* base = nullptr;
    const char* segment = first;
    for (;;) {
      if (p_ == end_) {
        fail(json_errc::unexpected_end);
      }
      const auto c = *p_;
      if (c == '"') {
        if (!escaped) {
          const auto size = static_cast<json_index>(p_ - first);
          ++p_;
          return {
              static_cast<uint64_t>(static_cast<json_index>(first - begin_)) |
                  json_node_plain_bits,
              size, json_kind::string};
        }
        const auto length = static_cast<size_t>(p_ - segment);
        json_copy_bytes(out, segment, length);
        out += length;
        ++p_;
        const auto size = static_cast<json_index>(out - base);
        strings_pos_ = static_cast<size_t>(out - storage_.strings.data());
        return {static_cast<uint64_t>(offset) |
                    (needs_escape ? 0 : json_node_plain_bits),
                size, json_kind::string};
      }
      if (c == '\\') {
        if (!escaped) {
          escaped = true;
          offset = static_cast<json_index>(strings_pos_);
          base = out = storage_.strings.data() + offset;
        }
        const auto length = static_cast<size_t>(p_ - segment);
        json_copy_bytes(out, segment, length);
        out += length;
        append_escapes(out, needs_escape);
        segment = p_;
        continue;
      }
      if (static_cast<unsigned char>(c) < 0x20) {
        fail(json_errc::invalid_string);
      }
      if (static_cast<unsigned char>(c) >= 0x80) {
        p_ = json_string_body_end(p_, end_);
      }
      else {
        p_ = json_ascii_end_fast(p_, end_);
      }
    }
  }

  json_storage& storage_;
  const char* begin_ = "";
  const char* p_ = begin_;
  const char* end_ = begin_;
  size_t strings_pos_ = 0;
  std::vector<json_child> pending_;
  size_t reserved_input_size_ = 0;
  std::string_view initial_input_;
  bool has_initial_input_ = false;
};

}  // namespace detail
}  // namespace iguana
