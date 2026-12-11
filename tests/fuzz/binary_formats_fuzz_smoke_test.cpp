#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "binary_formats_fuzz.hpp"

namespace {

// Deterministic SplitMix64 generator for reproducible smoke fuzzing without constant-seed warnings.
[[nodiscard]] std::uint64_t NextDeterministicWord(std::uint64_t& state) noexcept {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = state;
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

void RunDeterministicMutations() {
  // 1. Boundary inputs: empty, 1-byte, invalid UTF-8, embedded NUL.
  constexpr std::array<std::uint8_t, 1> single_zero{0x00U};
  constexpr std::array<std::uint8_t, 1> single_one{0x01U};
  constexpr std::array<std::uint8_t, 6> invalid_bytes{0x00U, 0xFFU, 0x80U, 0xC0U, 0x7FU, 0x00U};
  modern_sqlite::fuzz::RunWalFrameFuzzInput({});
  modern_sqlite::fuzz::RunWalFrameFuzzInput(single_zero);
  modern_sqlite::fuzz::RunWalFrameFuzzInput(invalid_bytes);
  modern_sqlite::fuzz::RunJsonbFuzzInput({});
  modern_sqlite::fuzz::RunJsonbFuzzInput(single_zero);
  modern_sqlite::fuzz::RunJsonbFuzzInput(invalid_bytes);
  modern_sqlite::fuzz::RunFts5DeserializeFuzzInput({});
  modern_sqlite::fuzz::RunFts5DeserializeFuzzInput(single_zero);
  modern_sqlite::fuzz::RunFts5DeserializeFuzzInput(single_one);
  modern_sqlite::fuzz::RunFts5DeserializeFuzzInput(invalid_bytes);

  // 2. Targeted JSON/JSON5/JSONB & deep-nesting seeds.
  constexpr std::string_view kJsonSeed = R"({"a":[1,2,{"x":"hello\nworld"}],'b':0x10})";
  modern_sqlite::fuzz::RunJsonbFuzzInput(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(kJsonSeed.data()), kJsonSeed.size()});

  std::string deep_json(400U, '[');
  deep_json.append(400U, ']');
  modern_sqlite::fuzz::RunJsonbFuzzInput(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(deep_json.data()), deep_json.size()});

  // 3. Deterministic sweep across all 3 fuzz targets (WAL/SHM, JSONB, FTS5/deserialize).
  std::uint64_t rng_state = 0x517CC1B727220A95ULL;
  std::vector<std::uint8_t> buf;
  for (std::size_t iter = 0U; iter < 48U; ++iter) {
    const std::size_t len = 2U + static_cast<std::size_t>(NextDeterministicWord(rng_state) % 256U);
    buf.resize(len);
    for (std::uint8_t& b : buf) {
      b = static_cast<std::uint8_t>(NextDeterministicWord(rng_state) & 0xFFU);
    }
    modern_sqlite::fuzz::RunJsonbFuzzInput(buf);
    buf[0] = static_cast<std::uint8_t>(iter & 0x03U);
    buf[1] = static_cast<std::uint8_t>((iter >> 1U) & 0x03U);
    modern_sqlite::fuzz::RunFts5DeserializeFuzzInput(buf);
    if (iter < 24U) {
      modern_sqlite::fuzz::RunWalFrameFuzzInput(buf);
    }
  }
}

}  // namespace

int main() {
  try {
    RunDeterministicMutations();
    return 0;
  } catch (...) {
    return 1;
  }
}
