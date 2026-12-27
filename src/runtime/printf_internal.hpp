#ifndef MODERN_SQLITE_SRC_RUNTIME_PRINTF_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_PRINTF_INTERNAL_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::printf_fn {

[[nodiscard]] inline std::size_t Utf8LeadByteLength(std::string_view s,
                                                    std::size_t pos = 0U) noexcept {
  if (pos >= s.size()) {
    return 0U;
  }
  const auto lead = static_cast<std::uint8_t>(static_cast<unsigned char>(s[pos]));
  std::size_t step = 1U;
  if ((lead & 0x80U) == 0U) {
    step = 1U;
  } else if ((lead & 0xE0U) == 0xC0U) {
    step = 2U;
  } else if ((lead & 0xF0U) == 0xE0U) {
    step = 3U;
  } else if ((lead & 0xF8U) == 0xF0U) {
    step = 4U;
  }
  return std::min(step, s.size() - pos);
}

[[nodiscard]] Result<SqlValue> PrintfFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);

}  // namespace modern_sqlite::printf_fn

#endif  // MODERN_SQLITE_SRC_RUNTIME_PRINTF_INTERNAL_HPP_
