#ifndef MODERN_SQLITE_TESTS_UNIT_SESSION_CORE_EXPRESSIONS_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_SESSION_CORE_EXPRESSIONS_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::core_expressions_test_support {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-core-expr-" + std::string{label} + "-" +
             std::to_string(counter.fetch_add(1U)) + ".db");
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(path_.string() + "-journal", ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

template <typename T>
[[nodiscard]] T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql);
[[nodiscard]] std::vector<std::vector<SqlValue>> Query(WriteSession& session, std::string_view sql);

}  // namespace modern_sqlite::core_expressions_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_SESSION_CORE_EXPRESSIONS_TEST_SUPPORT_HPP
