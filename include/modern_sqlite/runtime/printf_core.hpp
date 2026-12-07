#ifndef MODERN_SQLITE_RUNTIME_PRINTF_CORE_HPP_
#define MODERN_SQLITE_RUNTIME_PRINTF_CORE_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite {

enum class PrintfIntLength : std::uint8_t {
  Default,
  Long,
  LongLong,
  PtrDiff,
  IntMax,
};

struct PrintfOptions {
  std::size_t max_bytes = 1'000'000'000U;
  bool truncate_at_max = false;
  bool nan_as_zero = false;
};

struct PrintfStringArg {
  std::string_view value{};
  bool is_null = false;
};

class PrintfArgSource {
 public:
  PrintfArgSource() = default;
  virtual ~PrintfArgSource() = default;
  PrintfArgSource(const PrintfArgSource&) = delete;
  PrintfArgSource& operator=(const PrintfArgSource&) = delete;
  PrintfArgSource(PrintfArgSource&&) = delete;
  PrintfArgSource& operator=(PrintfArgSource&&) = delete;

  [[nodiscard]] virtual std::int64_t NextInt64(PrintfIntLength length) noexcept = 0;
  [[nodiscard]] virtual std::uint64_t NextUint64(PrintfIntLength length) noexcept = 0;
  [[nodiscard]] virtual std::uint64_t NextPointer() noexcept = 0;
  [[nodiscard]] virtual double NextDouble() noexcept = 0;
  [[nodiscard]] virtual std::int64_t NextDynamicInt() noexcept = 0;
  [[nodiscard]] virtual Result<PrintfStringArg> NextString(bool free_after_use,
                                                           std::optional<std::size_t> max_scan_len,
                                                           std::string& scratch) = 0;
  [[nodiscard]] virtual Result<std::string_view> NextChar(std::string& scratch) = 0;
};

[[nodiscard]] Result<std::string> FormatSqlitePrintfCore(std::string_view fmt,
                                                         PrintfArgSource& args,
                                                         PrintfOptions options = {});

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_PRINTF_CORE_HPP_
