#include <algorithm>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "iguana/json_dom.hpp"
#include "iguana/json_reader.hpp"

#ifdef IGUANA_DOM_BENCHMARK_REFERENCES
#include <simdjson.h>
#include <yyjson.h>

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
  result_size = parse();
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

void compare(const std::string& filename) {
  constexpr std::streamoff max_input_bytes = 32 * 1024 * 1024;
  std::ifstream file(filename, std::ios::binary | std::ios::ate);
  if (!file) {
    throw std::runtime_error("cannot open " + filename);
  }
  const std::streamoff size = file.tellg();
  if (size < 0) {
    throw std::runtime_error("cannot determine input size for " + filename);
  }
  if (size == 0) {
    throw std::runtime_error("empty input " + filename);
  }
  if (size > max_input_bytes) {
    throw std::runtime_error("input exceeds the 32 MiB limit: " + filename);
  }
  std::string input(static_cast<size_t>(size), '\0');
  if (!file.seekg(0).read(input.data(), size)) {
    throw std::runtime_error("cannot read " + filename);
  }

  std::cout << filename << " (" << input.size() << " bytes)\n"
            << "Timings include per-parse allocation and cleanup.\n";
  measure("iguana json (fresh)", input.size(), [&] {
    return iguana::json::parse(input).size();
  });
  {
    iguana::json_parser parser;
    measure("iguana json (reused)", input.size(), [&] {
      return parser.parse(input).size();
    });
  }
  measure("iguana jvalue (fresh)", input.size(), [&] {
    iguana::jvalue value;
    iguana::parse(value, input);
    if (auto array = std::get_if<iguana::jarray>(&value.base())) {
      return array->size();
    }
    if (auto object = std::get_if<iguana::jobject>(&value.base())) {
      return object->size();
    }
    return size_t{1};
  });

#ifdef IGUANA_DOM_BENCHMARK_REFERENCES
  measure("nlohmann/json (fresh)", input.size(), [&] {
    return nlohmann::json::parse(input).size();
  });
  auto simd_size = [](simdjson::dom::element value) {
    if (value.is_array()) {
      return value.get_array().value().size();
    }
    if (value.is_object()) {
      return value.get_object().value().size();
    }
    return size_t{1};
  };
  {
    simdjson::padded_string padded(input);
    measure("simdjson (fresh)", input.size(), [&] {
      simdjson::dom::parser parser;
      return simd_size(parser.parse(padded).value());
    });
    simdjson::dom::parser parser;
    measure("simdjson (reused)", input.size(), [&] {
      return simd_size(parser.parse(padded).value());
    });
  }
  auto parse_yyjson = [&](yyjson_alc* allocator) {
    auto* document =
        yyjson_read_opts(input.data(), input.size(), 0, allocator, nullptr);
    if (!document) {
      throw std::runtime_error("yyjson parse error");
    }
    auto* root = yyjson_doc_get_root(document);
    auto size = yyjson_is_arr(root)   ? yyjson_arr_size(root)
                : yyjson_is_obj(root) ? yyjson_obj_size(root)
                                      : size_t{1};
    yyjson_doc_free(document);
    return size;
  };
  measure("yyjson (default)", input.size(), [&] {
    return parse_yyjson(nullptr);
  });
  constexpr size_t max_pool_bytes = 512 * 1024 * 1024;
  const auto pool_size = yyjson_read_max_memory_usage(input.size(), 0);
  if (pool_size == 0) {
    throw std::runtime_error("cannot determine yyjson pool size for " +
                             filename);
  }
  if (pool_size > max_pool_bytes) {
    throw std::runtime_error("yyjson pool exceeds the 512 MiB limit: " +
                             filename);
  }
  std::unique_ptr<char[]> pool_buffer(new char[pool_size]);
  yyjson_alc pool;
  if (!yyjson_alc_pool_init(&pool, pool_buffer.get(), pool_size)) {
    throw std::runtime_error("cannot initialize yyjson memory pool");
  }
  measure("yyjson (pool)", input.size(), [&] {
    return parse_yyjson(&pool);
  });
#endif
  std::cout << '\n';
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "Usage: json_dom_benchmark FILE [FILE ...]\n";
    return 1;
  }
  try {
    for (int i = 1; i < argc; ++i) {
      compare(argv[i]);
    }
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
