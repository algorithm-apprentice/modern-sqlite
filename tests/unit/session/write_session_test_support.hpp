#ifndef MODERN_SQLITE_TESTS_UNIT_SESSION_WRITE_SESSION_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_SESSION_WRITE_SESSION_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"

namespace modern_sqlite::write_session_test_support {

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

template <typename T>
[[nodiscard]] T TakeOptional(std::optional<T> value, std::string_view message) {
  if (!value.has_value()) {
    throw std::runtime_error{std::string{message}};
  }
  return *value;
}

void RequireStatus(Status status);
[[nodiscard]] WriteStatement PrepareOne(WriteSession& session, std::string_view sql);
void ExecuteDone(WriteSession& session, std::string_view sql);
[[nodiscard]] std::vector<std::vector<SqlValue>> QueryRows(WriteSession& session,
                                                           std::string_view sql);
[[nodiscard]] std::string_view Text(const SqlValue& value);
[[nodiscard]] std::filesystem::path IndexFixturePath();
[[nodiscard]] std::filesystem::path DefaultFixturePath(
    std::string_view name = "sqlite-3.54.0-default-extraction.db");
class TemporaryDirectory final {
 public:
  TemporaryDirectory() {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-write-session-test-" + std::to_string(suffix));
    std::filesystem::create_directories(path_);
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  ~TemporaryDirectory() noexcept {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] std::filesystem::path DatabasePath() const { return path_ / "test.sqlite"; }

 private:
  std::filesystem::path path_;
};

struct SessionFixture {
  explicit SessionFixture(WriteSessionOptions options = {}) {
    auto owned = std::make_unique<test::WritePagerFixedVfs>(false);
    vfs = owned.get();
    session.emplace(
        TakeValue(WriteSession::Open(std::move(owned), test::kWritePagerDatabasePath, options)));
  }

  [[nodiscard]] WriteSession& Get() {
    if (!session.has_value()) {
      throw std::runtime_error{"write session fixture is uninitialized"};
    }
    return *session;
  }

  test::WritePagerFixedVfs* vfs = nullptr;
  std::optional<WriteSession> session;
};

}  // namespace modern_sqlite::write_session_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_SESSION_WRITE_SESSION_TEST_SUPPORT_HPP
