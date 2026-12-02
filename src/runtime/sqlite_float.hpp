#ifndef MODERN_SQLITE_RUNTIME_SQLITE_FLOAT_HPP_
#define MODERN_SQLITE_RUNTIME_SQLITE_FLOAT_HPP_

#include <string>
#include <string_view>

namespace modern_sqlite::internal {

struct SqliteRoundArgs {
  double value = 0.0;
  int digits = 0;
};

[[nodiscard]] std::string FormatSqliteReal(double value);
[[nodiscard]] double ParseSqliteReal(std::string_view token) noexcept;
[[nodiscard]] double RoundSqliteReal(SqliteRoundArgs args) noexcept;

}  // namespace modern_sqlite::internal

#endif  // MODERN_SQLITE_RUNTIME_SQLITE_FLOAT_HPP_
