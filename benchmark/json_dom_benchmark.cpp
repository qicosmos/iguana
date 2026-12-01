#include <algorithm>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "iguana/json_dom.hpp"
#include "iguana/json_reader.hpp"

#ifdef IGUANA_DOM_BENCHMARK_NLOHMANN
#include <nlohmann/json.hpp>
#endif

namespace {
volatile size_t result_size;

template <typename Parse>
void measure(const char* name, size_t bytes, Parse parse) {
  using clock = std::chrono::steady_clock;
  if (bytes == 0) {
    throw std::invalid_argument("cannot benchmark empty input");
  }
  const auto iterations = std::clamp<size_t>(16 * 1024 * 1024 / bytes, 8, 5000);
  std::vector<double> timings;
  for (int round = 0; round < 5; ++round) {
    size_t total = 0;
    auto start = clock::now();
    for (size_t i = 0; i < iterations; ++i) {
      total += parse();
    }
    auto elapsed = std::chrono::duration<double>(clock::now() - start);
    result_size = total;
    timings.push_back(bytes * iterations / (elapsed.count() * 1e6));
  }
  std::sort(timings.begin(), timings.end());
  std::cout << std::left << std::setw(24) << name << " " << std::right
            << std::fixed << std::setprecision(1) << std::setw(8) << timings[2]
            << " MB/s\n";
}

template <typename Document>
size_t root_size(const Document& document) {
  return document.size();
}

size_t root_size(const iguana::jvalue& document) {
  if (auto array = std::get_if<iguana::jarray>(&document.base())) {
    return array->size();
  }
  if (auto object = std::get_if<iguana::jobject>(&document.base())) {
    return object->size();
  }
  return 1;
}

// When combining child results, any other difference takes precedence.
enum class comparison { equal, rounded_integer, different };

comparison compare_legacy(iguana::json_view expected,
                          const iguana::jvalue& actual) {
  return std::visit(
      [&](const auto& value) -> comparison {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, iguana::jarray>) {
          if (!expected.is_array() || expected.size() != value.size()) {
            return comparison::different;
          }
          auto result = comparison::equal;
          for (size_t i = 0; i < value.size(); ++i) {
            result = std::max(result, compare_legacy(expected[i], value[i]));
          }
          return result;
        }
        else if constexpr (std::is_same_v<T, iguana::jobject>) {
          if (!expected.is_object() || expected.size() != value.size()) {
            return comparison::different;
          }
          auto result = comparison::equal;
          for (const auto& [key, entry] : value) {
            auto member = expected.find(key);
            if (!member) {
              return comparison::different;
            }
            result = std::max(result, compare_legacy(*member, entry));
          }
          return result;
        }
        else if constexpr (!std::is_same_v<T, std::monostate>) {
          if (expected == value) {
            return comparison::equal;
          }
          if constexpr (std::is_same_v<T, double>) {
            if (expected.is_integer() && expected.get<double>() == value) {
              return comparison::rounded_integer;
            }
          }
        }
        return comparison::different;
      },
      actual.base());
}

bool compare(const std::string& filename) {
  constexpr std::streamoff max_input_bytes = 32 * 1024 * 1024;
  std::ifstream file(filename, std::ios::binary | std::ios::ate);
  if (!file) {
    throw std::runtime_error("cannot open input file");
  }
  const std::streamoff size = file.tellg();
  if (size < 0) {
    throw std::runtime_error("cannot determine input size");
  }
  if (size == 0) {
    throw std::runtime_error("empty input");
  }
  if (size > max_input_bytes) {
    throw std::runtime_error("input exceeds the 32 MiB limit");
  }
  std::string input(static_cast<size_t>(size), '\0');
  if (!file.seekg(0).read(input.data(), size)) {
    throw std::runtime_error("cannot read input file");
  }

  const auto parse_owned = [&] {
    return iguana::json::parse(input);
  };
  const auto reference = parse_owned();
  std::cout << filename << " (" << input.size() << " bytes)\n"
            << "Timings include per-parse allocation and cleanup.\n";
  bool passed = true;
  auto run = [&](const char* name, auto parse, auto compare_reference) {
    try {
      const auto result = compare_reference(parse());
      if (result == comparison::different) {
        throw std::runtime_error("parsed JSON differs from the owning DOM");
      }
      if (result == comparison::rounded_integer) {
        std::cout << std::left << std::setw(24) << name
                  << " skipped (integer precision exceeds double)\n";
        return;
      }
      measure(name, input.size(), [&] {
        return root_size(parse());
      });
    } catch (const std::exception& error) {
      std::cerr << filename << " (" << name << "): " << error.what() << '\n';
      passed = false;
    }
  };
  const auto compare_dom = [&](const auto& value) {
    return reference == value ? comparison::equal : comparison::different;
  };
  run("iguana json (fresh)", parse_owned, compare_dom);
  {
    iguana::json_parser parser;
    run(
        "iguana json (reused)",
        [&] {
          return parser.parse(input);
        },
        compare_dom);
  }
  run(
      "iguana jvalue (double)",
      [&] {
        iguana::jvalue value;
        iguana::parse(value, input, /*parse_as_double=*/true);
        return value;
      },
      [&](const auto& value) {
        return compare_legacy(reference, value);
      });

#ifdef IGUANA_DOM_BENCHMARK_NLOHMANN
  run(
      "nlohmann/json (fresh)",
      [&] {
        return nlohmann::json::parse(input);
      },
      [&](const auto& value) {
        return compare_dom(iguana::json::parse(value.dump()));
      });
#endif
  std::cout << '\n';
  return passed;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "Usage: json_dom_benchmark FILE [FILE ...]\n";
    return 1;
  }
  bool passed = true;
  for (int i = 1; i < argc; ++i) {
    try {
      passed &= compare(argv[i]);
    } catch (const std::exception& error) {
      std::cerr << argv[i] << ": " << error.what() << '\n';
      passed = false;
    }
  }
  return passed ? 0 : 1;
}
