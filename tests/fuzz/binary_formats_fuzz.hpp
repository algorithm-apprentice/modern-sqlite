#ifndef MODERN_SQLITE_TESTS_FUZZ_BINARY_FORMATS_FUZZ_HPP_
#define MODERN_SQLITE_TESTS_FUZZ_BINARY_FORMATS_FUZZ_HPP_

#include <cstdint>
#include <span>

namespace modern_sqlite::fuzz {

void RunWalFrameFuzzInput(std::span<const std::uint8_t> input);
void RunJsonbFuzzInput(std::span<const std::uint8_t> input);
void RunFts5DeserializeFuzzInput(std::span<const std::uint8_t> input);

}  // namespace modern_sqlite::fuzz

#endif  // MODERN_SQLITE_TESTS_FUZZ_BINARY_FORMATS_FUZZ_HPP_
