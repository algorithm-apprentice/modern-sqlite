#ifndef MODERN_SQLITE_TESTS_COMPATIBILITY_WRITE_SESSION_SQLITE_COMPATIBILITY_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_COMPATIBILITY_WRITE_SESSION_SQLITE_COMPATIBILITY_SUPPORT_HPP

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include "tests/support/windows_process.hpp"
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
#include "tests/compatibility/write_session_crash_harness.hpp"
#include "tests/support/test_progress.hpp"

namespace modern_sqlite::write_compat_support {

inline constexpr int kReadOnlyFlags = SQLITE_OPEN_READONLY + SQLITE_OPEN_NOMUTEX;
inline constexpr int kCreateFlags =
    SQLITE_OPEN_READWRITE + SQLITE_OPEN_CREATE + SQLITE_OPEN_NOMUTEX;

template <typename T>
[[nodiscard]] T TakeValue(modern_sqlite::Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void RequireStatus(modern_sqlite::Status status);
template <typename T>
[[nodiscard]] T TakeOptional(std::optional<T> value, std::string_view message) {
  if (!value.has_value()) {
    throw std::runtime_error{std::string{message}};
  }
  return std::move(value).value();
}

class TemporaryDirectory final {
 public:
  TemporaryDirectory() {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-write-session-compatibility-" + std::to_string(suffix));
    std::filesystem::create_directories(path_);
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  ~TemporaryDirectory() noexcept {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] std::filesystem::path DatabasePath(std::string_view name) const {
    return path_ / (std::string{name} + ".sqlite");
  }

  [[nodiscard]] const std::filesystem::path& RootPath() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

class Database final {
 public:
  Database(const std::filesystem::path& path, int flags) {
    const int result = sqlite3_open_v2(path.string().c_str(), &database_, flags, nullptr);
    if (result != SQLITE_OK) {
      const std::string message =
          database_ == nullptr ? "sqlite3_open_v2 failed" : sqlite3_errmsg(database_);
      if (database_ != nullptr) {
        static_cast<void>(sqlite3_close(database_));
      }
      throw std::runtime_error(message);
    }
  }

  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  ~Database() noexcept {
    if (database_ != nullptr) {
      static_cast<void>(sqlite3_close(database_));
    }
  }

  [[nodiscard]] sqlite3* get() const noexcept { return database_; }

 private:
  sqlite3* database_ = nullptr;
};

class Statement final {
 public:
  Statement(sqlite3* database, std::string_view sql) {
    const std::string owned{sql};
    if (sqlite3_prepare_v2(database, owned.c_str(), -1, &statement_, nullptr) != SQLITE_OK) {
      throw std::runtime_error(sqlite3_errmsg(database));
    }
  }

  explicit Statement(sqlite3_stmt* statement) noexcept : statement_(statement) {}

  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  ~Statement() noexcept { static_cast<void>(Finalize()); }

  [[nodiscard]] sqlite3_stmt* get() const noexcept { return statement_; }

  [[nodiscard]] int Finalize() noexcept {
    if (statement_ == nullptr) {
      return SQLITE_OK;
    }
    return sqlite3_finalize(std::exchange(statement_, nullptr));
  }

 private:
  sqlite3_stmt* statement_ = nullptr;
};

void ExecuteSqlite(sqlite3* database, std::string_view sql);
[[nodiscard]] std::int64_t QueryInteger(sqlite3* database, std::string_view sql);
[[nodiscard]] std::string QueryText(sqlite3* database, std::string_view sql);
[[nodiscard]] std::uint64_t QueryRealBits(sqlite3* database, std::string_view sql);
[[nodiscard]] modern_sqlite::WriteStatement Prepare(modern_sqlite::WriteSession& session,
                                                    std::string_view sql);
void ExecuteModern(modern_sqlite::WriteSession& session, std::string_view sql);
void VerifyIntegrity(sqlite3* database);
void WriteImage(const std::filesystem::path& path, modern_sqlite::ByteView image);
struct CrashExpectedState {
  std::string_view rows;
  bool temp_visible;
};

[[nodiscard]] CrashExpectedState ExpectedCrashState(std::string_view scenario, bool terminal);
struct CrashVerifierContext {
  const TemporaryDirectory* directory;
  std::size_t sequence = 0;
};

void VerifyCrashImageWithSqlite(void* raw_context, std::string_view scenario, std::size_t cut,
                                bool writes_are_durable, bool terminal,
                                modern_sqlite::ByteView image);
using TraceStorage =
    std::variant<std::monostate, std::int64_t, double, std::string, std::vector<unsigned char>>;

struct TraceValue {
  TraceStorage storage;

  bool operator==(const TraceValue&) const = default;
};

using TraceRow = std::vector<TraceValue>;

struct TraceOutcome {
  int primary_code = SQLITE_OK;
  std::optional<int> finalize_primary_code{};
  std::size_t column_count = 0;
  std::vector<TraceRow> rows;
  std::uint64_t changes = 0;
  std::int64_t last_insert_rowid = 0;
  bool autocommit = true;

  bool operator==(const TraceOutcome&) const = default;
};

struct TraceCase {
  std::string_view sql;
  std::optional<std::uint32_t> schema_cookie{};
};

[[nodiscard]] constexpr int PrimaryCode(int sqlite_code) noexcept {
  return static_cast<int>(static_cast<unsigned int>(sqlite_code) & 0xffU);
}

[[nodiscard]] TraceValue CopyModernValue(const modern_sqlite::SqlValue& value);
[[nodiscard]] TraceValue CopySqliteValue(sqlite3_stmt* statement, int column);
void CaptureModernState(const modern_sqlite::WriteSession& session, TraceOutcome& outcome);
void CaptureSqliteState(sqlite3* database, TraceOutcome& outcome);
[[nodiscard]] TraceOutcome RunModernStatement(modern_sqlite::WriteSession& session,
                                              std::string_view sql);
[[nodiscard]] TraceOutcome RunSqliteStatement(sqlite3* database, std::string_view sql);
[[nodiscard]] std::string DescribeValue(const TraceValue& value);
[[nodiscard]] std::string DescribeOutcome(const TraceOutcome& outcome);
void CompareOutcomes(std::size_t index, std::string_view sql, const TraceOutcome& modern,
                     const TraceOutcome& sqlite);
[[nodiscard]] std::uint32_t ReadSchemaCookie(const std::filesystem::path& path);
void VerifyDifferentialTrace(const std::filesystem::path& modern_path,
                             const std::filesystem::path& sqlite_path);
[[nodiscard]] std::string FormatSqliteCell(sqlite3_stmt* stmt, int col);
[[nodiscard]] std::string FormatModernCell(const modern_sqlite::SqlValue& val);

// Core / WAL / concurrency compatibility scenarios (write_session_sqlite_compatibility_core.cpp)
void VerifyModernCreated(const std::filesystem::path& path);
void VerifySqliteCreated(const std::filesystem::path& path);
void VerifyModernEmbeddedValue(const std::filesystem::path& path);
void VerifyOnePageSize(const TemporaryDirectory& directory, int page_size);
void VerifyAlternatingOwnership(const std::filesystem::path& path);
void VerifyUnsupportedMutationBoundaries(const std::filesystem::path& path);
void VerifyAnalyzeStoredIndexes(const std::filesystem::path& path);
void VerifyRealAffinityRounding(const std::filesystem::path& path);
[[nodiscard]] int RunLockWorker(std::string_view role, const std::filesystem::path& db_path,
                                const std::filesystem::path& ready_file,
                                const std::filesystem::path& release_file);
void VerifyConcurrentLocking(const std::filesystem::path& path, const TemporaryDirectory& directory,
                             std::string_view executable);
void VerifyWalInterop(const std::filesystem::path& sqlite_wal_path,
                      const std::filesystem::path& modern_wal_path,
                      const TemporaryDirectory& directory, std::string_view executable);

// DML / views / triggers / FK / window differential scenarios
// (write_session_sqlite_compatibility_dml.cpp)
void VerifyWindowFunctionsDifferential(const std::filesystem::path& path);
void VerifyConstraintsAndInsertSelectDifferential(const std::filesystem::path& modern_path,
                                                  const std::filesystem::path& sqlite_path,
                                                  const std::filesystem::path& sqlite_created_path);
void VerifyViewsAndTriggersDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path);
void VerifyForeignKeysDifferential(const std::filesystem::path& modern_path,
                                   const std::filesystem::path& sqlite_path,
                                   const std::filesystem::path& sqlite_created_path);
void VerifyUpsertReturningStrictDifferential(const std::filesystem::path& modern_path,
                                             const std::filesystem::path& sqlite_path,
                                             const std::filesystem::path& sqlite_created_path);

// DDL / generated columns / ALTER / DROP / CTAS differential scenarios
// (write_session_sqlite_compatibility_ddl.cpp)
void VerifyGeneratedColumnsDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path);
void VerifyAlterTableDifferential(const std::filesystem::path& modern_path,
                                  const std::filesystem::path& sqlite_path,
                                  const std::filesystem::path& sqlite_created_path);
void VerifyDropTableAndCtasDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path);

}  // namespace modern_sqlite::write_compat_support

#endif  // MODERN_SQLITE_TESTS_COMPATIBILITY_WRITE_SESSION_SQLITE_COMPATIBILITY_SUPPORT_HPP
