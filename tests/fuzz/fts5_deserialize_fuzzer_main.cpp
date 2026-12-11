#include <cstddef>
#include <cstdint>
#include <span>

#include "binary_formats_fuzz.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  modern_sqlite::fuzz::RunFts5DeserializeFuzzInput(std::span<const std::uint8_t>{data, size});
  return 0;
}
