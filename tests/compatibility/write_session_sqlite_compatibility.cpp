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

namespace {

constexpr int kReadOnlyFlags = SQLITE_OPEN_READONLY + SQLITE_OPEN_NOMUTEX;
constexpr int kCreateFlags = SQLITE_OPEN_READWRITE + SQLITE_OPEN_CREATE + SQLITE_OPEN_NOMUTEX;

template <typename T>
[[nodiscard]] T TakeValue(modern_sqlite::Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void RequireStatus(modern_sqlite::Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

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

void ExecuteSqlite(sqlite3* database, std::string_view sql) {
  const std::string owned{sql};
  char* error = nullptr;
  if (sqlite3_exec(database, owned.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
    const std::string message = error == nullptr ? sqlite3_errmsg(database) : std::string{error};
    sqlite3_free(error);
    throw std::runtime_error(message);
  }
}

[[nodiscard]] std::int64_t QueryInteger(sqlite3* database, std::string_view sql) {
  const Statement statement{database, sql};
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(database));
  }
  return sqlite3_column_int64(statement.get(), 0);
}

[[nodiscard]] std::string QueryText(sqlite3* database, std::string_view sql) {
  const Statement statement{database, sql};
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(database));
  }
  const unsigned char* text = sqlite3_column_text(statement.get(), 0);
  return text == nullptr ? std::string{} : reinterpret_cast<const char*>(text);
}

[[nodiscard]] std::uint64_t QueryRealBits(sqlite3* database, std::string_view sql) {
  const Statement statement{database, sql};
  if (sqlite3_step(statement.get()) != SQLITE_ROW ||
      sqlite3_column_type(statement.get(), 0) != SQLITE_FLOAT) {
    throw std::runtime_error{"SQLite query did not return one REAL value"};
  }
  return std::bit_cast<std::uint64_t>(sqlite3_column_double(statement.get(), 0));
}

[[nodiscard]] modern_sqlite::WriteStatement Prepare(modern_sqlite::WriteSession& session,
                                                    std::string_view sql) {
  auto prepared = session.Prepare(modern_sqlite::Utf8View{sql});
  if (!prepared.has_value() || !prepared->statement.has_value()) {
    throw std::runtime_error{"Modern write-session prepare failed"};
  }
  return std::move(*prepared->statement);
}

void ExecuteModern(modern_sqlite::WriteSession& session, std::string_view sql) {
  modern_sqlite::WriteStatement statement = Prepare(session, sql);
  if (TakeValue(statement.Step()) != modern_sqlite::WriteStep::Done) {
    throw std::runtime_error{"Modern write statement produced a row"};
  }
}

void VerifyIntegrity(sqlite3* database) {
  if (QueryText(database, "PRAGMA integrity_check") != "ok") {
    throw std::runtime_error{"SQLite integrity_check failed"};
  }
}

void WriteImage(const std::filesystem::path& path, modern_sqlite::ByteView image) {
  std::error_code error;
  static_cast<void>(std::filesystem::remove(path, error));
  static_cast<void>(std::filesystem::remove(path.string() + "-journal", error));
  std::ofstream output{path, std::ios::binary | std::ios::trunc};
  output.write(reinterpret_cast<const char*>(image.data()),
               static_cast<std::streamsize>(image.size()));
  if (!output) {
    throw std::runtime_error{"could not write recovered write-session image"};
  }
}

struct CrashExpectedState {
  std::string_view rows;
  bool temp_visible;
};

[[nodiscard]] CrashExpectedState ExpectedCrashState(std::string_view scenario, bool terminal) {
  constexpr CrashExpectedState kInitial{
      .rows = "1:one,2:two,3:three",
      .temp_visible = false,
  };
  if (!terminal || scenario == "create-full-rollback" || scenario == "create-rollback-to" ||
      scenario == "full-dml-rollback") {
    return kInitial;
  }
  if (scenario == "implicit-insert") {
    return CrashExpectedState{.rows = "1:one,2:two,3:three,4:four", .temp_visible = false};
  }
  if (scenario == "implicit-create") {
    return CrashExpectedState{.rows = kInitial.rows, .temp_visible = true};
  }
  if (scenario == "implicit-create-index") {
    return kInitial;
  }
  if (scenario == "implicit-analyze") {
    return kInitial;
  }
  if (scenario == "analyze-existing-stat1") {
    return CrashExpectedState{.rows = "1:same,2:same,3:same", .temp_visible = false};
  }
  if (scenario == "indexed-dml-commit") {
    return CrashExpectedState{.rows = "2:twox,3:three,4:four", .temp_visible = false};
  }
  if (scenario == "exact-rowid-move") {
    return CrashExpectedState{.rows = "2:two,3:three,10:moved", .temp_visible = false};
  }
  if (scenario == "scan-rowid-move") {
    return CrashExpectedState{.rows = "1:one,12:twox,13:threex", .temp_visible = false};
  }
  if (scenario == "scan-delete") {
    return CrashExpectedState{.rows = "1:one", .temp_visible = false};
  }
  if (scenario == "explicit-commit") {
    return CrashExpectedState{.rows = "1:updated,3:three,4:four", .temp_visible = false};
  }
  if (scenario == "constraint-then-commit") {
    return CrashExpectedState{
        .rows = "1:one,2:two,3:three,4:kept",
        .temp_visible = false,
    };
  }
  if (scenario == "named-rollback-then-commit") {
    return CrashExpectedState{.rows = "1:outer,2:two,3:three", .temp_visible = false};
  }
  if (scenario == "transaction-savepoint-release") {
    return CrashExpectedState{
        .rows = "1:one,2:two,3:three,4:savepoint",
        .temp_visible = false,
    };
  }
  throw std::runtime_error{"unknown write-session crash scenario"};
}

struct CrashVerifierContext {
  const TemporaryDirectory* directory;
  std::size_t sequence = 0;
};

void VerifyCrashImageWithSqlite(void* raw_context, std::string_view scenario, std::size_t cut,
                                bool writes_are_durable, bool terminal,
                                modern_sqlite::ByteView image) {
  if (raw_context == nullptr) {
    throw std::runtime_error{"write-session crash verifier context is missing"};
  }
  auto& context = *static_cast<CrashVerifierContext*>(raw_context);
  const std::filesystem::path path =
      context.directory->DatabasePath("crash-" + std::to_string(context.sequence++));
  WriteImage(path, image);
  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  const CrashExpectedState expected = ExpectedCrashState(scenario, terminal);
  const std::string rows = QueryText(
      sqlite.get(),
      "SELECT group_concat(id||':'||Name,',') FROM (SELECT id,Name FROM Items ORDER BY id)");
  const bool temp_visible =
      QueryInteger(sqlite.get(), "SELECT count(*) FROM sqlite_schema WHERE name='Temp'") == 1;
  const bool index_expected =
      scenario == "analyze-existing-stat1" ||
      (terminal && (scenario == "implicit-create-index" || scenario == "indexed-dml-commit"));
  const bool index_visible = QueryInteger(sqlite.get(),
                                          "SELECT count(*) FROM sqlite_schema "
                                          "WHERE type='index' AND name='items_name'") == 1;
  std::string indexed_rows;
  if (index_visible) {
    indexed_rows = QueryText(sqlite.get(),
                             "SELECT group_concat(id||':'||Name,',') FROM "
                             "(SELECT id,Name FROM Items INDEXED BY items_name ORDER BY id)");
  }
  const std::string_view expected_indexed_rows = expected.rows;

  const bool stat1_expected =
      scenario == "analyze-existing-stat1" || (terminal && scenario == "implicit-analyze");
  const bool stat1_visible = QueryInteger(sqlite.get(),
                                          "SELECT count(*) FROM sqlite_schema "
                                          "WHERE type='table' AND name='sqlite_stat1'") == 1;
  std::string stat1_rows;
  if (stat1_visible) {
    stat1_rows = QueryText(sqlite.get(),
                           "SELECT group_concat(tbl||':'||coalesce(idx,'NULL')||':'||stat,',') "
                           "FROM (SELECT tbl,idx,stat FROM sqlite_stat1 ORDER BY tbl,idx)");
  }

  const std::string_view expected_stat1_rows =
      scenario == "analyze-existing-stat1"
          ? (terminal ? "Items:items_name:3 3" : "Items:items_name:3 1")
          : "Items:NULL:3";
  if (rows != expected.rows || temp_visible != expected.temp_visible ||
      index_visible != index_expected ||
      (index_expected && indexed_rows != expected_indexed_rows) ||
      stat1_visible != stat1_expected || (stat1_expected && stat1_rows != expected_stat1_rows)) {
    throw std::runtime_error{std::string{scenario} + " cut=" + std::to_string(cut) +
                             " durability=" + (writes_are_durable ? "durable" : "volatile") +
                             " disagrees in pinned SQLite"};
  }
}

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

[[nodiscard]] TraceValue CopyModernValue(const modern_sqlite::SqlValue& value) {
  switch (value.type()) {
    case modern_sqlite::SqlValueType::Null:
      return TraceValue{};
    case modern_sqlite::SqlValueType::Integer:
      return TraceValue{.storage =
                            TakeOptional(value.integer_value(), "Modern INTEGER has no payload")};
    case modern_sqlite::SqlValueType::Real:
      return TraceValue{.storage = TakeOptional(value.real_value(), "Modern REAL has no payload")};
    case modern_sqlite::SqlValueType::Text:
      return TraceValue{
          .storage =
              std::string{TakeOptional(value.text_value(), "Modern TEXT has no payload").bytes()}};
    case modern_sqlite::SqlValueType::Blob: {
      const modern_sqlite::ByteView bytes =
          TakeOptional(value.blob_value(), "Modern BLOB has no payload");
      std::vector<unsigned char> copy;
      copy.reserve(bytes.size());
      for (const std::byte byte : bytes) {
        copy.push_back(std::to_integer<unsigned char>(byte));
      }
      return TraceValue{.storage = std::move(copy)};
    }
  }
  throw std::runtime_error{"Modern returned an unknown SQL storage class"};
}

[[nodiscard]] TraceValue CopySqliteValue(sqlite3_stmt* statement, int column) {
  switch (sqlite3_column_type(statement, column)) {
    case SQLITE_NULL:
      return TraceValue{};
    case SQLITE_INTEGER:
      return TraceValue{.storage = sqlite3_column_int64(statement, column)};
    case SQLITE_FLOAT:
      return TraceValue{.storage = sqlite3_column_double(statement, column)};
    case SQLITE_TEXT: {
      const int size = sqlite3_column_bytes(statement, column);
      const unsigned char* data = sqlite3_column_text(statement, column);
      if (size == 0) {
        return TraceValue{.storage = std::string{}};
      }
      return TraceValue{
          .storage =
              std::string{reinterpret_cast<const char*>(data), static_cast<std::size_t>(size)},
      };
    }
    case SQLITE_BLOB: {
      const int size = sqlite3_column_bytes(statement, column);
      const auto* data = static_cast<const unsigned char*>(sqlite3_column_blob(statement, column));
      if (size == 0) {
        return TraceValue{.storage = std::vector<unsigned char>{}};
      }
      return TraceValue{
          .storage = std::vector<unsigned char>{data, data + static_cast<std::size_t>(size)},
      };
    }
    default:
      throw std::runtime_error{"SQLite returned an unknown SQL storage class"};
  }
}

void CaptureModernState(const modern_sqlite::WriteSession& session, TraceOutcome& outcome) {
  outcome.changes = session.changes();
  outcome.last_insert_rowid = session.last_insert_rowid();
  outcome.autocommit = session.autocommit();
}

void CaptureSqliteState(sqlite3* database, TraceOutcome& outcome) {
  const sqlite3_int64 changes = sqlite3_changes64(database);
  if (changes < 0) {
    throw std::runtime_error{"SQLite returned a negative change count"};
  }
  outcome.changes = static_cast<std::uint64_t>(changes);
  outcome.last_insert_rowid = sqlite3_last_insert_rowid(database);
  outcome.autocommit = sqlite3_get_autocommit(database) != 0;
}

[[nodiscard]] TraceOutcome RunModernStatement(modern_sqlite::WriteSession& session,
                                              std::string_view sql) {
  TraceOutcome outcome;
  auto prepared = session.Prepare(modern_sqlite::Utf8View{sql});
  if (!prepared.has_value()) {
    outcome.primary_code = prepared.error().primary_sqlite_code();
    CaptureModernState(session, outcome);
    return outcome;
  }
  if (!prepared->statement.has_value() || prepared->next_offset.value() != sql.size()) {
    throw std::runtime_error{"Modern did not prepare exactly one trace statement"};
  }

  modern_sqlite::WriteStatement statement = std::move(*prepared->statement);
  outcome.column_count = statement.result_columns().size();
  while (true) {
    const auto stepped = statement.Step();
    if (!stepped.has_value()) {
      outcome.primary_code = stepped.error().primary_sqlite_code();
      break;
    }
    if (*stepped == modern_sqlite::WriteStep::Done) {
      break;
    }
    TraceRow row;
    row.reserve(statement.row().size());
    for (const modern_sqlite::SqlValue& value : statement.row()) {
      row.push_back(CopyModernValue(value));
    }
    outcome.rows.push_back(std::move(row));
  }

  const modern_sqlite::Status finalized = statement.Finalize();
  outcome.finalize_primary_code =
      finalized.has_value() ? SQLITE_OK : finalized.error().primary_sqlite_code();
  CaptureModernState(session, outcome);
  return outcome;
}

[[nodiscard]] TraceOutcome RunSqliteStatement(sqlite3* database, std::string_view sql) {
  TraceOutcome outcome;
  const std::string owned{sql};
  sqlite3_stmt* raw_statement = nullptr;
  const char* tail = nullptr;
  const int prepared = sqlite3_prepare_v2(database, owned.c_str(), static_cast<int>(owned.size()),
                                          &raw_statement, &tail);
  Statement statement{raw_statement};
  if (prepared != SQLITE_OK) {
    outcome.primary_code = PrimaryCode(prepared);
    if (raw_statement != nullptr) {
      outcome.finalize_primary_code = PrimaryCode(statement.Finalize());
    }
    CaptureSqliteState(database, outcome);
    return outcome;
  }
  if (tail != owned.c_str() + owned.size()) {
    throw std::runtime_error{"SQLite did not prepare exactly one trace statement"};
  }

  outcome.column_count = static_cast<std::size_t>(sqlite3_column_count(statement.get()));
  while (true) {
    const int stepped = sqlite3_step(statement.get());
    if (stepped == SQLITE_DONE) {
      break;
    }
    if (stepped != SQLITE_ROW) {
      outcome.primary_code = PrimaryCode(stepped);
      break;
    }
    TraceRow row;
    row.reserve(outcome.column_count);
    for (std::size_t column = 0; column < outcome.column_count; ++column) {
      row.push_back(CopySqliteValue(statement.get(), static_cast<int>(column)));
    }
    outcome.rows.push_back(std::move(row));
  }

  outcome.finalize_primary_code = PrimaryCode(statement.Finalize());
  CaptureSqliteState(database, outcome);
  return outcome;
}

[[nodiscard]] std::string DescribeValue(const TraceValue& value) {
  switch (value.storage.index()) {
    case 0:
      return "null";
    case 1:
      return "integer(" + std::to_string(std::get<std::int64_t>(value.storage)) + ")";
    case 2: {
      std::ostringstream output;
      output << "real(" << std::setprecision(17) << std::get<double>(value.storage) << ")";
      return output.str();
    }
    case 3:
      return "text(" + std::get<std::string>(value.storage) + ")";
    case 4: {
      std::ostringstream output;
      output << "blob(";
      for (const unsigned char byte : std::get<std::vector<unsigned char>>(value.storage)) {
        output << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned int>(byte);
      }
      output << ")";
      return output.str();
    }
    default:
      return "unknown";
  }
}

[[nodiscard]] std::string DescribeOutcome(const TraceOutcome& outcome) {
  std::ostringstream output;
  output << "primary=" << outcome.primary_code << ", finalize=";
  if (outcome.finalize_primary_code.has_value()) {
    output << *outcome.finalize_primary_code;
  } else {
    output << "none";
  }
  output << ", columns=" << outcome.column_count << ", changes=" << outcome.changes
         << ", last_insert_rowid=" << outcome.last_insert_rowid
         << ", autocommit=" << outcome.autocommit << ", rows=[";
  for (std::size_t row = 0; row < outcome.rows.size(); ++row) {
    if (row != 0) {
      output << ",";
    }
    output << "[";
    for (std::size_t column = 0; column < outcome.rows[row].size(); ++column) {
      if (column != 0) {
        output << ",";
      }
      output << DescribeValue(outcome.rows[row][column]);
    }
    output << "]";
  }
  output << "]";
  return output.str();
}

void CompareOutcomes(std::size_t index, std::string_view sql, const TraceOutcome& modern,
                     const TraceOutcome& sqlite) {
  if (modern == sqlite) {
    return;
  }
  throw std::runtime_error{"differential trace mismatch at statement " + std::to_string(index + 1) +
                           ": " + std::string{sql} + "\nModern: " + DescribeOutcome(modern) +
                           "\nSQLite: " + DescribeOutcome(sqlite)};
}

[[nodiscard]] std::uint32_t ReadSchemaCookie(const std::filesystem::path& path) {
  std::ifstream input{path, std::ios::binary};
  if (!input) {
    throw std::runtime_error{"failed to open database header"};
  }
  input.seekg(40);
  std::array<unsigned char, 4> bytes{};
  input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  if (input.gcount() != static_cast<std::streamsize>(bytes.size())) {
    throw std::runtime_error{"failed to read database schema cookie"};
  }
  return (static_cast<std::uint32_t>(bytes[0]) << 24U) |
         (static_cast<std::uint32_t>(bytes[1]) << 16U) |
         (static_cast<std::uint32_t>(bytes[2]) << 8U) | static_cast<std::uint32_t>(bytes[3]);
}

void VerifyDifferentialTrace(const std::filesystem::path& modern_path,
                             const std::filesystem::path& sqlite_path) {
  const std::vector<TraceCase> trace{
      {
          .sql = "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT NOT NULL DEFAULT 'seed', "
                 "Score REAL, Payload BLOB)",
          .schema_cookie = 1,
      },
      {
          .sql = "SELECT type,name,tbl_name,rootpage,sql FROM sqlite_schema WHERE name='Items'",
          .schema_cookie = 1,
      },
      {
          .sql = "CREATE TABLE IF NOT EXISTS Items(ignored TEXT)",
          .schema_cookie = 1,
      },
      {.sql = "INSERT INTO Items DEFAULT VALUES"},
      {.sql = "INSERT INTO Items VALUES(5,'five',5,x'00FF')"},
      {
          .sql = "CREATE UNIQUE INDEX items_name_score "
                 "ON Items(Name COLLATE NOCASE DESC,Score)",
          .schema_cookie = 2,
      },
      {
          .sql = "SELECT type,name,tbl_name,rootpage,sql "
                 "FROM sqlite_schema WHERE name='items_name_score'",
          .schema_cookie = 2,
      },
      {.sql = "ANALYZE items_name_score", .schema_cookie = 3},
      {
          .sql = "SELECT tbl,idx,stat FROM sqlite_stat1 WHERE idx='items_name_score'",
          .schema_cookie = 3,
      },
      {.sql = "ANALYZE main.items_name_score", .schema_cookie = 3},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "INSERT INTO Items VALUES(5,'duplicate',9,x'01')"},
      {.sql = "INSERT INTO Items VALUES(6,'FIVE',5,x'02')"},
      {.sql = "INSERT INTO Items(id,Name) VALUES(6,NULL)"},
      {.sql = "INSERT INTO Items(rowid,Name) VALUES('not-rowid','bad')"},
      {.sql = "INSERT INTO Items(id,Name) VALUES(7.5,'fractional')"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "UPDATE Items SET Name='exact',Score=2 WHERE id=1"},
      {.sql = "UPDATE Items SET id=id+10,Name=Name||'x' WHERE Score>=2"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "UPDATE Items SET id=12.5 WHERE id=11"},
      {.sql = "UPDATE Items SET id=15 WHERE id=11"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "DELETE FROM Items WHERE id=11"},
      {.sql = "DELETE FROM Items WHERE Score>=5"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "BEGIN"},
      {.sql = "INSERT INTO Items VALUES(20,'kept',20,x'20')"},
      {.sql = "INSERT INTO Items VALUES(20,'duplicate',21,x'21')"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "COMMIT"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "BEGIN IMMEDIATE"},
      {.sql = "UPDATE Items SET Name='rolled back' WHERE id=20"},
      {.sql = "INSERT INTO Items VALUES(21,'temporary',NULL,NULL)"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "ROLLBACK"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "BEGIN EXCLUSIVE"},
      {.sql = "INSERT INTO Items VALUES(22,'exclusive',22,NULL)"},
      {.sql = "COMMIT"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "DELETE FROM Items WHERE id=22"},
      {.sql = "SAVEPOINT outer"},
      {.sql = "INSERT INTO Items VALUES(30,'savepoint',30,NULL)"},
      {.sql = "SAVEPOINT inner"},
      {.sql = "UPDATE Items SET Name='inner' WHERE id=30"},
      {.sql = "SELECT id,Name FROM Items"},
      {.sql = "ROLLBACK TO inner"},
      {.sql = "SELECT id,Name FROM Items"},
      {.sql = "RELEASE inner"},
      {.sql = "ROLLBACK TO outer"},
      {.sql = "SELECT id,Name FROM Items"},
      {.sql = "RELEASE outer"},
      {.sql = "SELECT id,Name,Score,Payload FROM Items"},
      {.sql = "BEGIN"},
      {.sql = "CREATE TABLE Temp(id INTEGER PRIMARY KEY)"},
      {.sql = "SELECT type,name,tbl_name,rootpage,sql FROM sqlite_schema WHERE name='Temp'"},
      {.sql = "INSERT INTO Temp DEFAULT VALUES"},
      {.sql = "SELECT id FROM Temp"},
      {.sql = "ROLLBACK", .schema_cookie = 3},
      {
          .sql = "SELECT type,name,tbl_name,rootpage,sql FROM sqlite_schema WHERE name='Temp'",
          .schema_cookie = 3,
      },
      {.sql = "SELECT id,Name,Score,Payload FROM Items", .schema_cookie = 3},
      {
          .sql = "SELECT type,name,tbl_name,rootpage,sql FROM sqlite_schema WHERE name='Items'",
          .schema_cookie = 3,
      },
      {
          .sql = "CREATE TABLE QueryItems(id INTEGER PRIMARY KEY,v INTEGER)",
          .schema_cookie = 4,
      },
      {.sql = "INSERT INTO QueryItems VALUES(1,10)"},
      {.sql = "INSERT INTO QueryItems VALUES(2,20)"},
      {.sql = "INSERT INTO QueryItems VALUES(3,30)"},
      {.sql = "INSERT INTO QueryItems VALUES(4,(SELECT max(v) FROM QueryItems))"},
      {.sql = "UPDATE QueryItems SET v=(SELECT max(v) FROM QueryItems)+id"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "UPDATE QueryItems SET v=v+100 WHERE (SELECT count(*) FROM QueryItems)=4"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "UPDATE QueryItems SET v=(SELECT (SELECT q.v) FROM QueryItems q ORDER BY q.id DESC)"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "UPDATE QueryItems SET v=(SELECT 2 UNION SELECT 9 ORDER BY 1 DESC LIMIT 1)"},
      {.sql = "INSERT INTO QueryItems VALUES(5,(VALUES(7),(8)))"},
      {.sql = "INSERT INTO QueryItems VALUES(6,(SELECT v FROM QueryItems WHERE 0))"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "BEGIN"},
      {.sql = "INSERT INTO QueryItems VALUES(9,90)"},
      {.sql = "UPDATE QueryItems SET v=iif(id=3,(SELECT abs(-9223372036854775808)),v+1)"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "COMMIT"},
      {.sql = "DELETE FROM QueryItems WHERE id<=(SELECT max(id)-2 FROM QueryItems)"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "DELETE FROM QueryItems WHERE id=9 AND EXISTS("
              "SELECT abs(-9223372036854775808) FROM QueryItems)"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "INSERT INTO QueryItems VALUES(1,10)"},
      {.sql = "UPDATE QueryItems SET v=(SELECT abs(-9223372036854775808)),v=7"},
      {.sql = "UPDATE QueryItems SET v=(SELECT 1,2),v=7"},
      {.sql = "UPDATE QueryItems SET v=(SELECT 1 FROM QueryItems "
              "ORDER BY v COLLATE missing),v=7"},
      {.sql = "UPDATE QueryItems SET v=(SELECT missing_rhs FROM QueryItems),v=7"},
      {.sql = "UPDATE QueryItems SET v=(SELECT abs()),v=7"},
      {.sql = "UPDATE QueryItems SET v=(SELECT 1,2) WHERE 0"},
      {.sql = "UPDATE QueryItems SET v=('a' COLLATE missing)='A' WHERE 0"},
      {.sql = "UPDATE QueryItems SET missing_target=(SELECT missing_rhs),v=7"},
      {.sql = "UPDATE QueryItems SET v=(SELECT 1 LIMIT 'x'),"
              "id=(SELECT abs(-9223372036854775808))"},
      {.sql = "UPDATE QueryItems SET v=(SELECT abs(-9223372036854775808)),id=(SELECT 'x')"},
      {.sql = "SELECT id,v FROM QueryItems ORDER BY id"},
      {.sql = "CREATE TABLE ValuesItems(TRUE INTEGER,v INTEGER)", .schema_cookie = 5},
      {.sql = "INSERT INTO ValuesItems VALUES(0,7)"},
      {.sql = "SELECT (VALUES(TRUE)),(VALUES(TRUE),(2)) FROM ValuesItems"},
      {.sql = "UPDATE ValuesItems SET v=(VALUES(TRUE),(2))"},
      {.sql = "SELECT v FROM ValuesItems"},
      {.sql = "UPDATE ValuesItems SET "
              "v=(VALUES(min('a' COLLATE missing,'b')),(2)),v=9"},
      {.sql = "SELECT v FROM ValuesItems"},
      {.sql = "SELECT (VALUES(min('a' COLLATE missing,'b')),(2)) IN ()"},
      {.sql = "SELECT (VALUES(1),(abs())) IN ()"},
      {.sql = "SELECT (VALUES(1),(missing,2)) IN ()"},
      {.sql = "SELECT (VALUES(abs(-9223372036854775808)) "
              "UNION ALL SELECT 2 LIMIT 1 OFFSET 1)"},
      {.sql = "SELECT EXISTS(VALUES(abs(-9223372036854775808)))"},
      {.sql = "SELECT EXISTS(VALUES(abs(-9223372036854775808)),(2 IS 2))"},
      {.sql = "SELECT EXISTS(VALUES(abs(-9223372036854775808)),(2))"},
      {.sql = "SELECT EXISTS(VALUES(1),(2),(abs(-9223372036854775808)))"},
      {.sql = "INSERT INTO ValuesItems VALUES(1,8)"},
      {.sql = "UPDATE ValuesItems SET "
              "v=iif(TRUE=0,v+1,EXISTS(VALUES(abs(-9223372036854775808)),(2)))"},
      {.sql = "SELECT TRUE,v FROM ValuesItems ORDER BY rowid"},
      {.sql = "SELECT (VALUES(1),(ifnull(1))) IN ()"},
      {.sql = "SELECT (VALUES(1),(coalesce(1))) IN ()"},
      {.sql = "SELECT (VALUES(1),(iif(1))) IN ()"},
      {.sql = "SELECT (VALUES(1),(likely(1,2))) IN ()"},
      {.sql = "VALUES(1),(likelihood(1,2))"},
      {.sql = "VALUES(1),(likelihood(1,min('a' COLLATE missing,'b')))"},
      {.sql = "VALUES(1),(abs(1 ORDER BY 1))"},
      {.sql = "VALUES(likelihood(1,2)),(2)"},
      {.sql = "VALUES(abs(1 ORDER BY 1)),(2)"},
      {.sql = "VALUES(0),(likelihood('a','ignored' COLLATE NOCASE)='A')"},
      {.sql = "VALUES(0),(likelihood('a','ignored' COLLATE missing)='A')"},
      {.sql = "VALUES(0),(likelihood(1,0x10000000000000000))"},
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};
    for (std::size_t index = 0; index < trace.size(); ++index) {
      const TraceOutcome modern_outcome = RunModernStatement(modern, trace[index].sql);
      const TraceOutcome sqlite_outcome = RunSqliteStatement(sqlite.get(), trace[index].sql);
      CompareOutcomes(index, trace[index].sql, modern_outcome, sqlite_outcome);
      if (trace[index].schema_cookie.has_value()) {
        const std::uint32_t expected_cookie =
            TakeOptional(trace[index].schema_cookie, "trace schema cookie is missing");
        const std::uint32_t modern_cookie = ReadSchemaCookie(modern_path);
        const std::uint32_t sqlite_cookie = ReadSchemaCookie(sqlite_path);
        if (modern_cookie != expected_cookie || sqlite_cookie != expected_cookie) {
          throw std::runtime_error{"schema cookie mismatch after statement " +
                                   std::to_string(index + 1)};
        }
      }
    }
  }

  const Database modern_sqlite{modern_path, kReadOnlyFlags};
  const Database reference_sqlite{sqlite_path, kReadOnlyFlags};
  VerifyIntegrity(modern_sqlite.get());
  VerifyIntegrity(reference_sqlite.get());
}

void VerifyModernCreated(const std::filesystem::path& path) {
  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session,
                  "CREATE TABLE Items("
                  "id INTEGER PRIMARY KEY, "
                  "Name TEXT NOT NULL DEFAULT 'seed', "
                  "Score REAL"
                  ")");
    ExecuteModern(session, "INSERT INTO Items DEFAULT VALUES");
    ExecuteModern(session, "INSERT INTO Items VALUES(5,'five',5)");
    ExecuteModern(session, "CREATE UNIQUE INDEX items_name ON Items(Name DESC)");
    ExecuteModern(session, "UPDATE Items SET id=id+10,Name=Name||'x' WHERE Score>=5");
    ExecuteModern(session, "DELETE FROM Items WHERE id=1");
    ExecuteModern(session, "BEGIN");
    ExecuteModern(session, "INSERT INTO Items VALUES(20,'rollback',20)");
    ExecuteModern(session, "ROLLBACK");
    ExecuteModern(session, "ANALYZE items_name");
    if (session.changes() != 1U || session.last_insert_rowid() != 20 || !session.autocommit()) {
      throw std::runtime_error{"Modern connection state disagrees after rollback"};
    }
  }

  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryInteger(sqlite.get(), "SELECT count(*) FROM Items") != 1 ||
      QueryInteger(sqlite.get(), "SELECT id FROM Items") != 15 ||
      QueryText(sqlite.get(), "SELECT Name FROM Items") != "fivex" ||
      QueryText(sqlite.get(), "SELECT Name FROM Items INDEXED BY items_name") != "fivex" ||
      QueryText(sqlite.get(), "SELECT sql FROM sqlite_schema WHERE name='Items'") !=
          "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT NOT NULL DEFAULT 'seed', Score "
          "REAL)" ||
      QueryText(sqlite.get(), "SELECT sql FROM sqlite_schema WHERE name='items_name'") !=
          "CREATE UNIQUE INDEX items_name ON Items(Name DESC)" ||
      QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='items_name'") != "1 1") {
    throw std::runtime_error{"SQLite disagrees with Modern-created database"};
  }
}

void VerifySqliteCreated(const std::filesystem::path& path) {
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE Items("
                  "id INTEGER PRIMARY KEY, "
                  "Name TEXT NOT NULL DEFAULT 'seed', "
                  "Score REAL"
                  ");"
                  "INSERT INTO Items VALUES(1,'alpha',1);"
                  "INSERT INTO Items VALUES(2,'beta',2);"
                  "INSERT INTO Items VALUES(3,'gamma',3);");
  }

  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "UPDATE Items SET id=id+10 WHERE Score>=2");
    ExecuteModern(session, "DELETE FROM Items WHERE id=1");
    ExecuteModern(session, "INSERT INTO Items DEFAULT VALUES");
    if (session.last_insert_rowid() != 14 || session.changes() != 1U) {
      throw std::runtime_error{"Modern connection state disagrees for SQLite-created database"};
    }
    ExecuteModern(session, "SAVEPOINT s");
    ExecuteModern(session, "INSERT INTO Items VALUES(20,'rollback',20)");
    ExecuteModern(session, "ROLLBACK TO s");
    ExecuteModern(session, "RELEASE s");
  }

  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryInteger(sqlite.get(), "SELECT count(*) FROM Items") != 3 ||
      QueryText(sqlite.get(),
                "SELECT group_concat(id,',') FROM (SELECT id FROM Items ORDER BY id)") !=
          "12,13,14" ||
      QueryText(sqlite.get(), "SELECT Name FROM Items WHERE id=12") != "beta" ||
      QueryText(sqlite.get(), "SELECT Name FROM Items WHERE id=14") != "seed") {
    throw std::runtime_error{"SQLite disagrees after Modern mutated SQLite-created database"};
  }
}

void InsertBoundValues(modern_sqlite::WriteSession& session) {
  modern_sqlite::WriteStatement statement =
      Prepare(session, "INSERT INTO Items(id,Name,Score,Payload) VALUES(?1,?2,?3,?4)");
  const std::array<std::byte, 2> payload{std::byte{0x00}, std::byte{0xff}};
  RequireStatus(statement.Bind(1, modern_sqlite::SqlValue::Integer(30)));
  RequireStatus(statement.Bind(2, modern_sqlite::SqlValue::Text(std::string{"nul\0text", 8})));
  RequireStatus(statement.Bind(3, modern_sqlite::SqlValue::Integer(7)));
  RequireStatus(
      statement.Bind(4, modern_sqlite::SqlValue::Blob(modern_sqlite::ByteBuffer::CopyOf(payload))));
  if (TakeValue(statement.Step()) != modern_sqlite::WriteStep::Done) {
    throw std::runtime_error{"bound compatibility INSERT produced a row"};
  }
  RequireStatus(statement.Finalize());
}

void InsertNamedRow(modern_sqlite::WriteSession& session, std::int64_t rowid, std::string name) {
  modern_sqlite::WriteStatement statement =
      Prepare(session, "INSERT INTO Items(id,Name) VALUES(?1,?2)");
  RequireStatus(statement.Bind(1, modern_sqlite::SqlValue::Integer(rowid)));
  RequireStatus(statement.Bind(2, modern_sqlite::SqlValue::Text(std::move(name))));
  if (TakeValue(statement.Step()) != modern_sqlite::WriteStep::Done) {
    throw std::runtime_error{"boundary compatibility INSERT produced a row"};
  }
  RequireStatus(statement.Finalize());
}

void VerifyModernEmbeddedValue(const std::filesystem::path& path) {
  modern_sqlite::WriteSession session = TakeValue(modern_sqlite::WriteSession::Open(path.string()));
  modern_sqlite::WriteStatement statement = Prepare(session,
                                                    "SELECT Name,Score,Payload FROM Items "
                                                    "WHERE id=30");
  if (TakeValue(statement.Step()) != modern_sqlite::WriteStep::Row ||
      statement.row().size() != 3U) {
    throw std::runtime_error{"Modern did not return the embedded compatibility row"};
  }
  const std::array<std::byte, 2> expected_payload{std::byte{0x00}, std::byte{0xff}};
  const modern_sqlite::ByteView actual_payload =
      TakeOptional(statement.row()[2].blob_value(), "embedded payload is missing");
  if (TakeOptional(statement.row()[0].text_value(), "embedded name is missing").bytes() !=
          std::string_view{"nul\0text", 8} ||
      TakeOptional(statement.row()[1].real_value(), "embedded score is missing") != 7.0 ||
      !std::ranges::equal(actual_payload, expected_payload) ||
      TakeValue(statement.Step()) != modern_sqlite::WriteStep::Done) {
    throw std::runtime_error{"Modern disagrees after the page-size handoff"};
  }
  RequireStatus(statement.Finalize());
}

void VerifyOnePageSize(const TemporaryDirectory& directory, int page_size) {
  const std::filesystem::path path =
      directory.DatabasePath("page-size-" + std::to_string(page_size));
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(), "PRAGMA page_size=" + std::to_string(page_size));
    ExecuteSqlite(sqlite.get(), "PRAGMA journal_mode=DELETE");
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE Items("
                  "id INTEGER PRIMARY KEY,"
                  "Name TEXT NOT NULL DEFAULT 'seed',"
                  "Score REAL,"
                  "Payload BLOB"
                  ")");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(-1,'negative',-1,x'00')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(0,'zero',0,NULL)");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(2,'overflow',2,zeroblob(70000))");
    if (QueryInteger(sqlite.get(), "PRAGMA page_size") != page_size) {
      throw std::runtime_error{"SQLite did not create the requested page size"};
    }
  }

  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "CREATE INDEX items_name ON Items(Name DESC)");
    ExecuteModern(session, "INSERT INTO Items DEFAULT VALUES");
    ExecuteModern(session, "UPDATE Items SET id=id+10,Name=Name||'x' WHERE id>=0");
    ExecuteModern(session, "DELETE FROM Items WHERE id=10");
    ExecuteModern(session, "BEGIN");
    ExecuteModern(session, "INSERT INTO Items VALUES(20,'rollback',20,NULL)");
    ExecuteModern(session, "ROLLBACK");
    ExecuteModern(session, "SAVEPOINT s");
    ExecuteModern(session, "INSERT INTO Items VALUES(21,'savepoint',21,NULL)");
    ExecuteModern(session, "ROLLBACK TO s");
    ExecuteModern(session, "RELEASE s");
    InsertNamedRow(session, std::numeric_limits<std::int64_t>::min(), "minimum");
    InsertNamedRow(session, std::numeric_limits<std::int64_t>::max(), "maximum");
    InsertBoundValues(session);
    ExecuteModern(session, "ANALYZE items_name");
    if (session.changes() != 1U || session.last_insert_rowid() != 30 || !session.autocommit()) {
      throw std::runtime_error{"Modern connection state differs in the page-size matrix"};
    }
  }

  {
    const Database sqlite{path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryInteger(sqlite.get(), "PRAGMA page_size") != page_size ||
        QueryText(sqlite.get(),
                  "SELECT group_concat(id,',') FROM (SELECT id FROM Items ORDER BY id)") !=
            "-9223372036854775808,-1,12,13,30,9223372036854775807" ||
        QueryInteger(sqlite.get(), "SELECT length(Payload) FROM Items WHERE id=12") != 70000 ||
        QueryText(sqlite.get(), "SELECT hex(Name) FROM Items WHERE id=30") != "6E756C0074657874" ||
        QueryText(sqlite.get(), "SELECT typeof(Score) FROM Items WHERE id=30") != "real" ||
        QueryText(sqlite.get(), "SELECT hex(Payload) FROM Items WHERE id=30") != "00FF" ||
        QueryText(sqlite.get(), "SELECT typeof(Payload) FROM Items WHERE id=13") != "null" ||
        QueryText(sqlite.get(), "SELECT Name FROM Items WHERE id=-9223372036854775808") !=
            "minimum" ||
        QueryText(sqlite.get(), "SELECT Name FROM Items WHERE id=9223372036854775807") !=
            "maximum" ||
        QueryInteger(sqlite.get(), "SELECT count(*) FROM Items WHERE id IN(20,21)") != 0 ||
        QueryInteger(sqlite.get(), "SELECT count(*) FROM Items INDEXED BY items_name") != 6 ||
        QueryText(sqlite.get(), "SELECT sql FROM sqlite_schema WHERE name='items_name'") !=
            "CREATE INDEX items_name ON Items(Name DESC)" ||
        QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='items_name'") != "6 1") {
      throw std::runtime_error{"SQLite disagrees in the public page-size matrix"};
    }
  }
  VerifyModernEmbeddedValue(path);
}

void VerifyAlternatingOwnership(const std::filesystem::path& path) {
  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session,
                  "CREATE TABLE Items("
                  "id INTEGER PRIMARY KEY,"
                  "Name TEXT NOT NULL,"
                  "Score REAL,"
                  "Payload BLOB"
                  ")");
    ExecuteModern(session, "INSERT INTO Items VALUES(1,'one',1,x'01')");
    ExecuteModern(session, "INSERT INTO Items VALUES(2,'two',2,x'02')");
    ExecuteModern(session, "CREATE UNIQUE INDEX items_name ON Items(Name DESC)");
  }
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(3,'three',3,x'03')");
    ExecuteSqlite(sqlite.get(), "UPDATE Items SET Name='sqlite' WHERE id=1");
    ExecuteSqlite(sqlite.get(), "DELETE FROM Items WHERE id=2");
    ExecuteSqlite(sqlite.get(), "BEGIN");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(4,'rollback',4,x'04')");
    ExecuteSqlite(sqlite.get(), "ROLLBACK");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "UPDATE Items SET id=13,Name=Name||'x' WHERE id=3");
    ExecuteModern(session, "SAVEPOINT s");
    ExecuteModern(session, "INSERT INTO Items VALUES(5,'rollback',5,x'05')");
    ExecuteModern(session, "ROLLBACK TO s");
    ExecuteModern(session, "RELEASE s");
    InsertBoundValues(session);
    ExecuteModern(session, "ANALYZE main");
  }
  {
    const Database sqlite{path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id,',') FROM (SELECT id FROM Items ORDER BY id)") !=
            "1,13,30" ||
        QueryText(sqlite.get(), "SELECT Name FROM Items WHERE id=1") != "sqlite" ||
        QueryText(sqlite.get(), "SELECT Name FROM Items WHERE id=13") != "threex" ||
        QueryText(sqlite.get(), "SELECT hex(Payload) FROM Items WHERE id=13") != "03" ||
        QueryText(sqlite.get(),
                  "SELECT group_concat(id,',') "
                  "FROM (SELECT id FROM Items INDEXED BY items_name ORDER BY Name DESC)") !=
            "13,1,30" ||
        QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='items_name'") != "3 1") {
      throw std::runtime_error{"alternating engine ownership produced the wrong final state"};
    }
  }
  VerifyModernEmbeddedValue(path);
}

void VerifyUnsupportedMutationBoundaries(const std::filesystem::path& path) {
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE Indexed(id INTEGER PRIMARY KEY,value TEXT UNIQUE);"
                  "INSERT INTO Indexed VALUES(1,'one');"
                  "CREATE TABLE Wr(key TEXT PRIMARY KEY,value TEXT) WITHOUT ROWID;"
                  "INSERT INTO Wr VALUES('key','value');");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "INSERT INTO Indexed VALUES(2,'two')");
    ExecuteModern(session, "UPDATE Indexed SET id=3,value='changed' WHERE id=1");
    ExecuteModern(session, "DELETE FROM Indexed WHERE id=2");
    const auto bad_rowid =
        session.Prepare(modern_sqlite::Utf8View{"UPDATE Wr SET rowid=1 WHERE key='key'"});
    if (bad_rowid.has_value() || bad_rowid.error().code() != modern_sqlite::ErrorCode::Generic) {
      throw std::runtime_error{"Modern accepted an invalid rowid mutation on WITHOUT ROWID"};
    }
    const auto bad_schema =
        session.Prepare(modern_sqlite::Utf8View{"DELETE FROM sqlite_schema WHERE name='Wr'"});
    if (bad_schema.has_value() || bad_schema.error().code() != modern_sqlite::ErrorCode::Generic) {
      throw std::runtime_error{"Modern accepted an unsupported sqlite_schema mutation"};
    }
  }
  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryText(sqlite.get(),
                "SELECT group_concat(id||':'||value,',') "
                "FROM (SELECT id,value FROM Indexed INDEXED BY sqlite_autoindex_Indexed_1 "
                "ORDER BY value)") != "3:changed" ||
      QueryText(sqlite.get(), "SELECT value FROM Wr WHERE key='key'") != "value") {
    throw std::runtime_error{"indexed DML or unsupported mutation produced the wrong contents"};
  }
}

void VerifyAnalyzeStoredIndexes(const std::filesystem::path& path) {
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE Items(a INTEGER,b INTEGER);"
                  "INSERT INTO Items VALUES(1,1),(1,2),(2,1),(NULL,1),(NULL,2);"
                  "CREATE INDEX items_expr ON Items((a+1),b DESC);"
                  "CREATE INDEX items_partial ON Items(a DESC) WHERE b=1;"
                  "CREATE INDEX items_empty_partial ON Items(a) WHERE b=99;"
                  "CREATE TABLE Wr(a TEXT,b INT,PRIMARY KEY(a,b)) WITHOUT ROWID;"
                  "INSERT INTO Wr VALUES('a',1),('a',2),('b',1);"
                  "CREATE INDEX wr_b ON Wr(b DESC);");
  }
  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "ANALYZE items_expr");
    ExecuteModern(session, "ANALYZE items_partial");
    ExecuteModern(session, "ANALYZE items_empty_partial");
    ExecuteModern(session, "ANALYZE Wr");
  }
  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='items_expr'") != "5 2 1" ||
      QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='items_partial'") != "3 1" ||
      QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='items_empty_partial'") !=
          "0 0" ||
      QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE tbl='Wr' AND idx='Wr'") !=
          "3 2 1" ||
      QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='wr_b'") != "3 2") {
    throw std::runtime_error{"Modern ANALYZE disagrees for stored expression/partial indexes"};
  }
}

void VerifyRealAffinityRounding(const std::filesystem::path& path) {
  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY,Score REAL,Note TEXT)");
    ExecuteModern(session, "INSERT INTO Items VALUES(1,42,'compact')");
    ExecuteModern(session, "INSERT INTO Items VALUES(2,9007199254740993,'wide')");
    ExecuteModern(session, "INSERT INTO Items VALUES(3,-0.0,'zero-before')");
    ExecuteModern(session, "INSERT INTO Items VALUES(4,-9223372036854775808.0,'endpoint')");
    ExecuteModern(session, "CREATE INDEX items_score ON Items(Score)");
    ExecuteModern(session, "INSERT INTO Items VALUES(5,43,'compact-after')");
    ExecuteModern(session, "INSERT INTO Items VALUES(6,-0.0,'zero-after')");
    ExecuteModern(session, "UPDATE Items SET Note='renamed' WHERE id=1");
    ExecuteModern(session, "UPDATE Items SET Score=44 WHERE id=2");
    ExecuteModern(session, "DELETE FROM Items WHERE id=1");
  }

  {
    const Database sqlite{path, kCreateFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||typeof(Score)||':'||quote(Score),',') "
                  "FROM (SELECT id,Score FROM Items ORDER BY id)") !=
            "2:real:44.0,3:real:0.0,4:real:-9.2233720368547758e+18,"
            "5:real:43.0,6:real:0.0" ||
        QueryInteger(sqlite.get(),
                     "SELECT count(*) FROM Items INDEXED BY items_score WHERE Score IN(0,43,44)") !=
            4 ||
        QueryInteger(sqlite.get(),
                     "SELECT count(*) FROM Items NOT INDEXED WHERE Score IN(0,43,44)") != 4 ||
        QueryRealBits(sqlite.get(), "SELECT Score FROM Items WHERE id=3") != 0U ||
        QueryRealBits(sqlite.get(), "SELECT Score FROM Items INDEXED BY items_score WHERE id=6") !=
            0U) {
      throw std::runtime_error{"Modern REAL serial forms disagree with pinned SQLite"};
    }
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE Native(id INTEGER PRIMARY KEY,Score REAL,Note TEXT);"
                  "INSERT INTO Native VALUES(1,42,'compact');"
                  "INSERT INTO Native VALUES(2,9007199254740993,'wide');"
                  "CREATE INDEX native_score ON Native(Score);"
                  "INSERT INTO Native VALUES(3,43,'post-index');"
                  "INSERT INTO Native VALUES(4,-0.0,'negative-zero');"
                  "CREATE TABLE DefaultCompact(id INTEGER PRIMARY KEY);"
                  "INSERT INTO DefaultCompact VALUES(1);"
                  "ALTER TABLE DefaultCompact ADD COLUMN Score REAL DEFAULT 42;"
                  "CREATE TABLE DefaultZero(id INTEGER PRIMARY KEY);"
                  "INSERT INTO DefaultZero VALUES(1);"
                  "ALTER TABLE DefaultZero ADD COLUMN Score REAL DEFAULT -0.0;"
                  "CREATE TABLE DefaultWide(id INTEGER PRIMARY KEY);"
                  "INSERT INTO DefaultWide VALUES(1);"
                  "ALTER TABLE DefaultWide ADD COLUMN Score REAL DEFAULT 9007199254740993;");
    VerifyIntegrity(sqlite.get());
  }

  {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(session, "CREATE INDEX default_compact_score ON DefaultCompact(Score)");
    ExecuteModern(session, "CREATE INDEX default_zero_score ON DefaultZero(Score)");
    ExecuteModern(session, "CREATE INDEX default_wide_score ON DefaultWide(Score)");
    ExecuteModern(session, "UPDATE Native SET Note='renamed' WHERE id=1");
    ExecuteModern(session, "UPDATE Native SET Score=44 WHERE id=2");
    ExecuteModern(session, "DELETE FROM Native WHERE id=1");
  }

  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryText(sqlite.get(),
                "SELECT group_concat(id||':'||typeof(Score)||':'||quote(Score),',') "
                "FROM (SELECT id,Score FROM Native INDEXED BY native_score ORDER BY id)") !=
          "2:real:44.0,3:real:43.0,4:real:0.0" ||
      QueryInteger(sqlite.get(),
                   "SELECT count(*) FROM Native INDEXED BY native_score "
                   "WHERE Score IN(0,43,44)") != 3 ||
      QueryInteger(sqlite.get(),
                   "SELECT count(*) FROM Native NOT INDEXED WHERE Score IN(0,43,44)") != 3 ||
      QueryRealBits(sqlite.get(), "SELECT Score FROM Native INDEXED BY native_score WHERE id=4") !=
          0U ||
      QueryText(sqlite.get(),
                "SELECT typeof(Score)||':'||quote(Score) "
                "FROM DefaultCompact INDEXED BY default_compact_score") != "real:42.0" ||
      QueryRealBits(sqlite.get(), "SELECT Score FROM DefaultZero INDEXED BY default_zero_score") !=
          0U ||
      QueryText(sqlite.get(),
                "SELECT typeof(Score)||':'||quote(Score) "
                "FROM DefaultWide INDEXED BY default_wide_score") != "real:9007199254740992.0") {
    throw std::runtime_error{"Modern mutation disagrees with SQLite REAL serial history"};
  }
}

void TouchSignalFile(const std::filesystem::path& path) {
  std::ofstream stream{path, std::ios::binary | std::ios::trunc};
  if (!stream) {
    throw std::runtime_error{"failed to create signal file: " + path.string()};
  }
  stream << "1\n";
  stream.flush();
}

void WaitForSignalFile(const std::filesystem::path& path, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!std::filesystem::exists(path)) {
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error{"timed out waiting for signal file: " + path.string()};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
}

class ChildLockWorker final {
 public:
  ChildLockWorker(std::string_view executable, std::string_view role,
                  const std::filesystem::path& db_path, const std::filesystem::path& ready_file,
                  const std::filesystem::path& release_file) {
#if defined(_WIN32)
    static_cast<void>(executable);
    const std::wstring w_role = std::filesystem::path{role}.native();
    const std::wstring w_db = db_path.native();
    const std::wstring w_ready = ready_file.native();
    const std::wstring w_release = release_file.native();
    process_.emplace(modern_sqlite::test_support::WindowsProcessExecutable(),
                     std::initializer_list<std::wstring_view>{L"--lock-worker", w_role, w_db,
                                                              w_ready, w_release});
#else
    std::vector<std::string> args{
        std::string{executable}, "--lock-worker",     std::string{role},
        db_path.string(),        ready_file.string(), release_file.string(),
    };
    std::vector<char*> argv;
    argv.reserve(args.size() + 1U);
    for (std::string& arg : args) {
      argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    const pid_t child = ::fork();
    if (child < 0) {
      throw std::runtime_error{"fork failed while launching lock worker"};
    }
    if (child == 0) {
      ::execvp(argv[0], argv.data());
      ::_exit(127);
    }
    pid_ = child;
#endif
  }

  ChildLockWorker(const ChildLockWorker&) = delete;
  ChildLockWorker& operator=(const ChildLockWorker&) = delete;

  ~ChildLockWorker() noexcept {
#if !defined(_WIN32)
    if (pid_ > 0) {
      static_cast<void>(::kill(pid_, SIGKILL));
      int status = 0;
      while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
      }
      pid_ = -1;
    }
#endif
  }

  [[nodiscard]] int WaitForExit() {
#if defined(_WIN32)
    return static_cast<int>(process_->WaitForExit(15000));
#else
    if (pid_ <= 0) {
      throw std::runtime_error{"lock worker already waited"};
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{15000};
    int status = 0;
    while (true) {
      const pid_t waited = ::waitpid(pid_, &status, WNOHANG);
      if (waited == pid_) {
        pid_ = -1;
        break;
      }
      if (waited < 0) {
        if (errno == EINTR) {
          continue;
        }
        throw std::runtime_error{"waitpid failed for lock worker"};
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        static_cast<void>(::kill(pid_, SIGKILL));
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
        pid_ = -1;
        throw std::runtime_error{"lock worker timed out after 15000 ms"};
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    if (!WIFEXITED(status)) {
      throw std::runtime_error{"lock worker terminated abnormally"};
    }
    return WEXITSTATUS(status);
#endif
  }

 private:
#if defined(_WIN32)
  std::optional<modern_sqlite::test_support::OwnedWindowsProcess> process_;
#else
  pid_t pid_ = -1;
#endif
};

[[nodiscard]] modern_sqlite::Result<modern_sqlite::WriteStep> TryExecuteModern(
    modern_sqlite::WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(modern_sqlite::Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return modern_sqlite::WriteStep::Done;
  }
  modern_sqlite::Result<modern_sqlite::WriteStep> step = modern_sqlite::WriteStep::Done;
  while (true) {
    step = prepared->statement->Step();
    if (!step.has_value() || *step == modern_sqlite::WriteStep::Done) {
      break;
    }
  }
  static_cast<void>(prepared->statement->Finalize());
  return step;
}

[[nodiscard]] int RunLockWorker(std::string_view role, const std::filesystem::path& db_path,
                                const std::filesystem::path& ready_file,
                                const std::filesystem::path& release_file) {
  if (role == "sqlite-hold-immediate") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 5000));
    ExecuteSqlite(sqlite.get(), "BEGIN IMMEDIATE");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(10, 'from-sqlite')");
    TouchSignalFile(ready_file);
    WaitForSignalFile(release_file, std::chrono::milliseconds{10000});
    ExecuteSqlite(sqlite.get(), "COMMIT");
    return 0;
  }
  if (role == "sqlite-hold-shared") {
    const Database sqlite{db_path, kReadOnlyFlags};
    sqlite3_stmt* raw_statement = nullptr;
    if (sqlite3_prepare_v2(sqlite.get(), "SELECT id FROM Items ORDER BY id", -1, &raw_statement,
                           nullptr) != SQLITE_OK) {
      throw std::runtime_error{"sqlite-hold-shared failed to prepare SELECT"};
    }
    const auto finalize = [](sqlite3_stmt* s) noexcept { static_cast<void>(sqlite3_finalize(s)); };
    const std::unique_ptr<sqlite3_stmt, decltype(finalize)> statement{raw_statement, finalize};
    if (sqlite3_step(statement.get()) != SQLITE_ROW) {
      throw std::runtime_error{"sqlite-hold-shared expected a row"};
    }
    TouchSignalFile(ready_file);
    WaitForSignalFile(release_file, std::chrono::milliseconds{10000});
    while (sqlite3_step(statement.get()) == SQLITE_ROW) {
    }
    return 0;
  }
  if (role == "sqlite-probe-read-busy") {
    const Database sqlite{db_path, kReadOnlyFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 0));
    sqlite3_stmt* raw_statement = nullptr;
    const int prep_rc =
        sqlite3_prepare_v2(sqlite.get(), "SELECT count(*) FROM Items", -1, &raw_statement, nullptr);
    const auto finalize = [](sqlite3_stmt* s) noexcept { static_cast<void>(sqlite3_finalize(s)); };
    const std::unique_ptr<sqlite3_stmt, decltype(finalize)> statement{raw_statement, finalize};
    if (prep_rc == SQLITE_BUSY) {
      return 0;
    }
    if (prep_rc != SQLITE_OK) {
      throw std::runtime_error{"sqlite-probe-read-busy unexpected prepare rc=" +
                               std::to_string(prep_rc)};
    }
    const int step_rc = sqlite3_step(statement.get());
    if (step_rc != SQLITE_BUSY) {
      throw std::runtime_error{"sqlite-probe-read-busy expected SQLITE_BUSY, got " +
                               std::to_string(step_rc)};
    }
    return 0;
  }
  if (role == "sqlite-hold-exclusive") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 5000));
    ExecuteSqlite(sqlite.get(), "BEGIN EXCLUSIVE");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(20, 'exclusive-sqlite')");
    TouchSignalFile(ready_file);
    WaitForSignalFile(release_file, std::chrono::milliseconds{10000});
    ExecuteSqlite(sqlite.get(), "COMMIT");
    return 0;
  }
  if (role == "modern-writer-batch") {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(db_path.string()));
    session.SetBusyTimeout(std::chrono::milliseconds{10000});
    for (int i = 0; i < 15; ++i) {
      ExecuteModern(session,
                    "INSERT INTO Items VALUES(" + std::to_string(100 + i) + ", 'modern-batch')");
    }
    return 0;
  }
  if (role == "sqlite-writer-batch") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 10000));
    for (int i = 0; i < 15; ++i) {
      ExecuteSqlite(sqlite.get(),
                    "INSERT INTO Items VALUES(" + std::to_string(200 + i) + ", 'sqlite-batch')");
    }
    return 0;
  }
  if (role == "sqlite-wal-seed-hold") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 10000));
    ExecuteSqlite(sqlite.get(), "PRAGMA journal_mode=WAL");
    ExecuteSqlite(sqlite.get(), "PRAGMA wal_autocheckpoint=0");
    ExecuteSqlite(sqlite.get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY, label TEXT)");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(1, 'sqlite-wal-1')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(2, 'sqlite-wal-2')");
    TouchSignalFile(ready_file);
    WaitForSignalFile(release_file, std::chrono::milliseconds{10000});
    // Verify SQLite sees Modern's newly appended WAL frames cleanly!
    VerifyIntegrity(sqlite.get());
    if (QueryInteger(sqlite.get(), "SELECT count(*) FROM Items") != 4) {
      throw std::runtime_error{"SQLite did not observe Modern WAL commits"};
    }
    if (QueryText(sqlite.get(), "SELECT label FROM Items WHERE id=4") != "modern-wal-4") {
      throw std::runtime_error{"SQLite read wrong Modern WAL row payload"};
    }
    return 0;
  }
  if (role == "sqlite-wal-read-and-append") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 10000));
    ExecuteSqlite(sqlite.get(), "PRAGMA wal_autocheckpoint=0");
    VerifyIntegrity(sqlite.get());
    if (QueryInteger(sqlite.get(), "SELECT count(*) FROM Items") != 2) {
      throw std::runtime_error{"SQLite did not read Modern uncheckpointed WAL rows"};
    }
    if (QueryText(sqlite.get(), "SELECT label FROM Items WHERE id=2") != "modern-only-2") {
      throw std::runtime_error{"SQLite read wrong Modern uncheckpointed WAL payload"};
    }
    ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(3, 'sqlite-on-modern-wal')");
    TouchSignalFile(ready_file);
    WaitForSignalFile(release_file, std::chrono::milliseconds{10000});
    return 0;
  }
  if (role == "sqlite-wal-hold-snapshot") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 10000));
    ExecuteSqlite(sqlite.get(), "BEGIN");
    const std::int64_t initial_count = QueryInteger(sqlite.get(), "SELECT count(*) FROM Items");
    if (initial_count != 3) {
      throw std::runtime_error{"sqlite-wal-hold-snapshot expected 3 initial rows"};
    }
    TouchSignalFile(ready_file);
    WaitForSignalFile(release_file, std::chrono::milliseconds{10000});
    const std::int64_t snapshot_count = QueryInteger(sqlite.get(), "SELECT count(*) FROM Items");
    if (snapshot_count != initial_count) {
      throw std::runtime_error{"SQLite MVCC snapshot was violated by Modern WAL writes"};
    }
    ExecuteSqlite(sqlite.get(), "COMMIT");
    return 0;
  }
  if (role == "modern-wal-writer-batch") {
    modern_sqlite::WriteSession session =
        TakeValue(modern_sqlite::WriteSession::Open(db_path.string()));
    session.SetBusyTimeout(std::chrono::milliseconds{10000});
    for (int i = 0; i < 20; ++i) {
      ExecuteModern(
          session, "INSERT INTO Items VALUES(" + std::to_string(1000 + i) + ", 'modern-wal-race')");
    }
    return 0;
  }
  if (role == "sqlite-wal-writer-batch") {
    const Database sqlite{db_path, kCreateFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 10000));
    for (int i = 0; i < 20; ++i) {
      ExecuteSqlite(sqlite.get(), "INSERT INTO Items VALUES(" + std::to_string(2000 + i) +
                                      ", 'sqlite-wal-race')");
    }
    return 0;
  }
  if (role == "sqlite-wal-reader-loop") {
    const Database sqlite{db_path, kReadOnlyFlags};
    static_cast<void>(sqlite3_busy_timeout(sqlite.get(), 10000));
    std::int64_t prev = QueryInteger(sqlite.get(), "SELECT count(*) FROM Items");
    TouchSignalFile(ready_file);
    while (!std::filesystem::exists(release_file)) {
      const std::int64_t cur = QueryInteger(sqlite.get(), "SELECT count(*) FROM Items");
      if (cur < prev) {
        throw std::runtime_error{"SQLite concurrent WAL reader observed non-monotonic count"};
      }
      prev = cur;
      std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    return 0;
  }
  throw std::runtime_error{"unknown lock worker role: " + std::string{role}};
}

void VerifyConcurrentLocking(const std::filesystem::path& path, const TemporaryDirectory& directory,
                             std::string_view executable) {
  {
    modern_sqlite::WriteSession setup = TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(setup, "CREATE TABLE Items(id INTEGER PRIMARY KEY, label TEXT)");
    ExecuteModern(setup, "INSERT INTO Items VALUES(1, 'seed')");
  }

  // 1. Cross-process SQLite RESERVED lock: Modern sees kBusy on write, succeeds on concurrent read,
  // and cleanly retries fresh write once SQLite commits (no deadlock).
  {
    const auto ready = directory.RootPath() / "r1.ready";
    const auto release = directory.RootPath() / "r1.release";
    ChildLockWorker worker{executable, "sqlite-hold-immediate", path, ready, release};
    WaitForSignalFile(ready, std::chrono::milliseconds{5000});

    modern_sqlite::WriteSession writer =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    const auto blocked = TryExecuteModern(writer, "BEGIN IMMEDIATE");
    if (blocked.has_value() || blocked.error().code() != modern_sqlite::ErrorCode::Busy ||
        writer.database_lock() != modern_sqlite::DatabaseLock::None) {
      throw std::runtime_error{
          "Modern BEGIN IMMEDIATE must fail with kBusy against SQLite RESERVED"};
    }

    modern_sqlite::ReadSession reader = TakeValue(modern_sqlite::ReadSession::Open(path.string()));
    auto select = TakeValue(reader.Prepare(modern_sqlite::Utf8View{"SELECT count(*) FROM Items"}));
    if (!select.statement.has_value() ||
        TakeValue(select.statement->Step()) != modern_sqlite::ReadStep::Row ||
        select.statement->row()[0].integer_value() != 1) {
      throw std::runtime_error{"Modern ReadSession must read concurrently against SQLite RESERVED"};
    }
    if (TakeValue(select.statement->Step()) != modern_sqlite::ReadStep::Done) {
      throw std::runtime_error{"unexpected extra row during SQLite RESERVED read"};
    }
    RequireStatus(select.statement->Finalize());

    bool released = false;
    writer.SetBusyHandler([&](std::uint32_t prior_invocations) {
      if (!released) {
        TouchSignalFile(release);
        released = true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
      return prior_invocations < 500U;
    });
    ExecuteModern(writer, "INSERT INTO Items VALUES(2, 'modern-after-sqlite')");
    if (worker.WaitForExit() != 0) {
      throw std::runtime_error{"sqlite-hold-immediate worker failed"};
    }
  }

  // 2. Cross-process SQLite SHARED lock: Modern COMMIT transitions to PENDING + kBusy, which
  // blocks a new SQLite reader process (proving cross-engine PENDING byte-range compatibility),
  // then succeeds on retry once the SQLite reader drains.
  {
    const auto ready = directory.RootPath() / "r2.ready";
    const auto release = directory.RootPath() / "r2.release";
    ChildLockWorker reader_worker{executable, "sqlite-hold-shared", path, ready, release};
    WaitForSignalFile(ready, std::chrono::milliseconds{5000});

    modern_sqlite::WriteSession writer =
        TakeValue(modern_sqlite::WriteSession::Open(path.string()));
    ExecuteModern(writer, "BEGIN IMMEDIATE");
    ExecuteModern(writer, "INSERT INTO Items VALUES(11, 'modern-pending')");
    const auto busy_commit = TryExecuteModern(writer, "COMMIT");
    if (busy_commit.has_value() || busy_commit.error().code() != modern_sqlite::ErrorCode::Busy ||
        writer.database_lock() != modern_sqlite::DatabaseLock::Pending || writer.autocommit()) {
      throw std::runtime_error{"Modern COMMIT must hold PENDING and stay open on SQLite SHARED"};
    }

    const auto probe_ready = directory.RootPath() / "r2p.ready";
    const auto probe_release = directory.RootPath() / "r2p.release";
    ChildLockWorker probe{executable, "sqlite-probe-read-busy", path, probe_ready, probe_release};
    if (probe.WaitForExit() != 0) {
      throw std::runtime_error{"SQLite reader was NOT blocked by Modern PENDING lock"};
    }

    TouchSignalFile(release);
    if (reader_worker.WaitForExit() != 0) {
      throw std::runtime_error{"sqlite-hold-shared worker failed"};
    }
    ExecuteModern(writer, "COMMIT");
    if (!writer.autocommit() || writer.database_lock() != modern_sqlite::DatabaseLock::None) {
      throw std::runtime_error{"Modern retry COMMIT did not release locks cleanly"};
    }
  }

  // 3. Cross-process SQLite EXCLUSIVE lock: Modern ReadSession sees kBusy until SQLite commits.
  {
    const auto ready = directory.RootPath() / "r3.ready";
    const auto release = directory.RootPath() / "r3.release";
    ChildLockWorker worker{executable, "sqlite-hold-exclusive", path, ready, release};
    WaitForSignalFile(ready, std::chrono::milliseconds{5000});

    modern_sqlite::ReadSession reader = TakeValue(modern_sqlite::ReadSession::Open(path.string()));
    const auto blocked = reader.Prepare(modern_sqlite::Utf8View{"SELECT count(*) FROM Items"});
    if (blocked.has_value() || blocked.error().code() != modern_sqlite::ErrorCode::Busy) {
      throw std::runtime_error{"Modern ReadSession must see kBusy against SQLite EXCLUSIVE"};
    }
    TouchSignalFile(release);
    if (worker.WaitForExit() != 0) {
      throw std::runtime_error{"sqlite-hold-exclusive worker failed"};
    }
  }

  // 4. Simultaneous cross-process Modern + SQLite writers racing with busy timeouts.
  {
    const auto unused1 = directory.RootPath() / "r4a";
    const auto unused2 = directory.RootPath() / "r4b";
    ChildLockWorker modern_worker{executable, "modern-writer-batch", path, unused1, unused2};
    ChildLockWorker sqlite_worker{executable, "sqlite-writer-batch", path, unused1, unused2};
    if (modern_worker.WaitForExit() != 0 || sqlite_worker.WaitForExit() != 0) {
      throw std::runtime_error{"concurrent cross-process writer batch failed"};
    }
  }

  const Database sqlite{path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryInteger(sqlite.get(), "SELECT count(*) FROM Items") != 35) {
    throw std::runtime_error{"unexpected total row count after cross-process concurrent locking"};
  }
}

void VerifyWalInterop(const std::filesystem::path& sqlite_wal_path,
                      const std::filesystem::path& modern_wal_path,
                      const TemporaryDirectory& directory, std::string_view executable) {
  // 1. SQLite 3.54.0 creates WAL DB with uncheckpointed rows -> Modern reads & appends into
  // the live SQLite -wal/-shm -> SQLite verifies integrity and reads Modern's commits.
  {
    const auto ready = directory.RootPath() / "w1.ready";
    const auto release = directory.RootPath() / "w1.release";
    ChildLockWorker sqlite_worker{executable, "sqlite-wal-seed-hold", sqlite_wal_path, ready,
                                  release};
    WaitForSignalFile(ready, std::chrono::milliseconds{10000});

    modern_sqlite::ReadSession reader =
        TakeValue(modern_sqlite::ReadSession::Open(sqlite_wal_path.string()));
    auto select = TakeValue(reader.Prepare(modern_sqlite::Utf8View{"SELECT count(*) FROM Items"}));
    if (!select.statement.has_value() ||
        TakeValue(select.statement->Step()) != modern_sqlite::ReadStep::Row ||
        select.statement->row()[0].integer_value() != 2 || !reader.wal_mode()) {
      throw std::runtime_error{"Modern ReadSession failed to read live SQLite WAL snapshot"};
    }
    RequireStatus(select.statement->Finalize());

    modern_sqlite::WriteSession writer =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_wal_path.string()));
    writer.SetWalAutoCheckpoint(0U);
    ExecuteModern(writer, "INSERT INTO Items VALUES(3, 'modern-wal-3')");
    ExecuteModern(writer, "INSERT INTO Items VALUES(4, 'modern-wal-4')");
    if (!writer.wal_mode()) {
      throw std::runtime_error{"Modern WriteSession did not detect SQLite WAL mode"};
    }

    TouchSignalFile(release);
    if (sqlite_worker.WaitForExit() != 0) {
      throw std::runtime_error{"sqlite-wal-seed-hold worker failed"};
    }
  }

  // 2. Modern creates WAL DB with uncheckpointed rows -> SQLite reads & appends -> live
  // cross-engine MVCC read-mark clamping -> TRUNCATE checkpoint -> 3-process WAL stress race.
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_wal_path.string()));
    if (!TakeValue(modern.SetWalMode(true))) {
      throw std::runtime_error{"Modern SetWalMode(true) failed"};
    }
    modern.SetWalAutoCheckpoint(0U);
    ExecuteModern(modern, "CREATE TABLE Items(id INTEGER PRIMARY KEY, label TEXT)");
    ExecuteModern(modern, "INSERT INTO Items VALUES(1, 'modern-only-1')");
    ExecuteModern(modern, "INSERT INTO Items VALUES(2, 'modern-only-2')");

    // Live SQLite child reads Modern's uncheckpointed -wal/-shm and appends row 3!
    {
      const auto ready = directory.RootPath() / "w2.ready";
      const auto release = directory.RootPath() / "w2.release";
      ChildLockWorker worker{executable, "sqlite-wal-read-and-append", modern_wal_path, ready,
                             release};
      WaitForSignalFile(ready, std::chrono::milliseconds{10000});

      auto select =
          TakeValue(modern.Prepare(modern_sqlite::Utf8View{"SELECT count(*) FROM Items"}));
      if (!select.statement.has_value() ||
          TakeValue(select.statement->Step()) != modern_sqlite::WriteStep::Row ||
          select.statement->row()[0].integer_value() != 3) {
        throw std::runtime_error{"Modern did not observe SQLite WAL commit on Modern WAL"};
      }
      RequireStatus(select.statement->Finalize());

      TouchSignalFile(release);
      if (worker.WaitForExit() != 0) {
        throw std::runtime_error{"sqlite-wal-read-and-append worker failed"};
      }
    }

    // Live cross-engine MVCC: SQLite child holds a read snapshot at 3 rows while Modern commits
    // 3 more rows AND verifies PASSIVE checkpoint clamps at SQLite's -shm read mark!
    {
      const auto ready = directory.RootPath() / "w3.ready";
      const auto release = directory.RootPath() / "w3.release";
      ChildLockWorker snapshot_worker{executable, "sqlite-wal-hold-snapshot", modern_wal_path,
                                      ready, release};
      WaitForSignalFile(ready, std::chrono::milliseconds{10000});

      ExecuteModern(modern, "INSERT INTO Items VALUES(4, 'after-sqlite-snap-4')");
      ExecuteModern(modern, "INSERT INTO Items VALUES(5, 'after-sqlite-snap-5')");
      ExecuteModern(modern, "INSERT INTO Items VALUES(6, 'after-sqlite-snap-6')");

      const auto passive =
          TakeValue(modern.CheckpointWal(modern_sqlite::WriteSession::CheckpointMode::Passive));
      if (!passive.busy || passive.checkpointed_frames >= passive.log_frames) {
        throw std::runtime_error{
            "Modern PASSIVE checkpoint did not respect SQLite live -shm read mark"};
      }

      TouchSignalFile(release);
      if (snapshot_worker.WaitForExit() != 0) {
        throw std::runtime_error{"sqlite-wal-hold-snapshot worker failed"};
      }

      const auto trunc =
          TakeValue(modern.CheckpointWal(modern_sqlite::WriteSession::CheckpointMode::Truncate));
      if (trunc.busy || trunc.log_frames != 0U ||
          std::filesystem::file_size(modern_wal_path.string() + "-wal") != 0U) {
        throw std::runtime_error{"Modern TRUNCATE checkpoint did not truncate WAL to 0 bytes"};
      }
    }
  }

  // 3. Simultaneous 3-process WAL race: Modern writer + SQLite writer + SQLite concurrent reader.
  {
    const auto reader_ready = directory.RootPath() / "w4.ready";
    const auto unused = directory.RootPath() / "w4.unused";
    const auto stop_reader = directory.RootPath() / "w4.stop";
    ChildLockWorker reader_worker{executable, "sqlite-wal-reader-loop", modern_wal_path,
                                  reader_ready, stop_reader};
    WaitForSignalFile(reader_ready, std::chrono::milliseconds{10000});
    ChildLockWorker modern_writer{executable, "modern-wal-writer-batch", modern_wal_path, unused,
                                  stop_reader};
    ChildLockWorker sqlite_writer{executable, "sqlite-wal-writer-batch", modern_wal_path, unused,
                                  stop_reader};
    const int rc_m = modern_writer.WaitForExit();
    const int rc_s = sqlite_writer.WaitForExit();
    TouchSignalFile(stop_reader);
    const int rc_r = reader_worker.WaitForExit();
    if (rc_m != 0 || rc_s != 0 || rc_r != 0) {
      throw std::runtime_error{"3-process cross-engine WAL stress race failed"};
    }
  }

  const Database sqlite{modern_wal_path, kReadOnlyFlags};
  VerifyIntegrity(sqlite.get());
  if (QueryInteger(sqlite.get(), "SELECT count(*) FROM Items") != 46) {
    throw std::runtime_error{"unexpected row count after cross-process WAL interop"};
  }
}

[[nodiscard]] std::string FormatSqliteCell(sqlite3_stmt* stmt, int col) {
  switch (sqlite3_column_type(stmt, col)) {
    case SQLITE_NULL:
      return "NULL";
    case SQLITE_INTEGER:
      return "I:" + std::to_string(sqlite3_column_int64(stmt, col));
    case SQLITE_FLOAT: {
      std::array<char, 64> buf{};
      static_cast<void>(
          std::snprintf(buf.data(), buf.size(), "R:%.12g", sqlite3_column_double(stmt, col)));
      return std::string{buf.data()};
    }
    case SQLITE_TEXT: {
      const auto* ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
      const int len = sqlite3_column_bytes(stmt, col);
      return "T:" + std::string{ptr != nullptr ? ptr : "", static_cast<std::size_t>(len)};
    }
    case SQLITE_BLOB: {
      const int len = sqlite3_column_bytes(stmt, col);
      return "B:" + std::to_string(len);
    }
    default:
      return "?";
  }
}

[[nodiscard]] std::string FormatModernCell(const modern_sqlite::SqlValue& val) {
  switch (val.type()) {
    case modern_sqlite::SqlValueType::Null:
      return "NULL";
    case modern_sqlite::SqlValueType::Integer:
      return "I:" + std::to_string(val.integer_value().value_or(0));
    case modern_sqlite::SqlValueType::Real: {
      std::array<char, 64> buf{};
      static_cast<void>(
          std::snprintf(buf.data(), buf.size(), "R:%.12g", val.real_value().value_or(0.0)));
      return std::string{buf.data()};
    }
    case modern_sqlite::SqlValueType::Text: {
      const auto text = val.text_value();
      return "T:" + std::string{text.has_value() ? text->bytes() : std::string_view{}};
    }
    case modern_sqlite::SqlValueType::Blob: {
      const auto blob = val.blob_value();
      return "B:" + std::to_string(blob.has_value() ? blob->size_bytes() : std::size_t{0});
    }
  }
  return "?";
}

void VerifyWindowFunctionsDifferential(const std::filesystem::path& path) {
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(), "CREATE TABLE w(id INTEGER PRIMARY KEY, grp TEXT, k, v, tag TEXT)");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(1, 'a', NULL, 10, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(2, 'a', NULL, 20, 'q')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(3, 'a', 1, 30, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(4, 'a', 2, NULL, 'q')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(5, 'a', 2, 50, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(6, 'a', 5, 60, 'r')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(7, 'a', 'text', 70, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(8, 'b', 10, 100, 'x')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(9, 'b', 10, 200, 'y')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(10, 'b', 15, 300, 'x')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(11, NULL, 1, 5, 'z')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(12, NULL, 2, 15, 'z')");
    ExecuteSqlite(sqlite.get(), "CREATE TABLE empty_w(id INTEGER PRIMARY KEY, x INT)");
  }

  const Database sqlite{path, kReadOnlyFlags};
  modern_sqlite::WriteSession modern = TakeValue(modern_sqlite::WriteSession::Open(path.string()));

  const auto run_sqlite = [&](std::string_view sql) -> std::optional<std::vector<std::string>> {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()), &stmt,
                           nullptr) != SQLITE_OK) {
      return std::nullopt;
    }
    std::vector<std::string> rows;
    while (true) {
      const int rc = sqlite3_step(stmt);
      if (rc == SQLITE_ROW) {
        const int cols = sqlite3_column_count(stmt);
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        rows.push_back(std::move(line));
      } else if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return rows;
      } else {
        sqlite3_finalize(stmt);
        return std::nullopt;
      }
    }
  };

  const auto run_modern = [&](std::string_view sql) -> std::optional<std::vector<std::string>> {
    auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
    if (!prepared.has_value() || !prepared->statement.has_value()) {
      return std::nullopt;
    }
    std::vector<std::string> rows;
    while (true) {
      auto step = prepared->statement->Step();
      if (!step.has_value()) {
        const auto ignored_fin = prepared->statement->Finalize();
        static_cast<void>(ignored_fin);
        return std::nullopt;
      }
      if (*step != modern_sqlite::WriteStep::Row) {
        break;
      }
      std::string line;
      const auto row = prepared->statement->row();
      for (std::size_t c = 0; c < row.size(); ++c) {
        if (c > 0U) {
          line.push_back('|');
        }
        line.append(FormatModernCell(row[c]));
      }
      rows.push_back(std::move(line));
    }
    if (!prepared->statement->Finalize().has_value()) {
      return std::nullopt;
    }
    return rows;
  };

  const std::array<std::string_view, 86> queries{
      // Ranking & distribution functions
      "SELECT id, ROW_NUMBER() OVER w, RANK() OVER w, DENSE_RANK() OVER w, "
      "ROUND(PERCENT_RANK() OVER w, 6), ROUND(CUME_DIST() OVER w, 6), NTILE(3) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY k, id) ORDER BY id",
      "SELECT id, RANK() OVER (PARTITION BY grp ORDER BY k), "
      "DENSE_RANK() OVER (PARTITION BY grp ORDER BY k), "
      "ROUND(PERCENT_RANK() OVER (PARTITION BY grp ORDER BY k), 6), "
      "ROUND(CUME_DIST() OVER (PARTITION BY grp ORDER BY k), 6) FROM w ORDER BY id",
      "SELECT id, NTILE(1) OVER (ORDER BY id), NTILE(5) OVER (ORDER BY id), "
      "NTILE(20) OVER (ORDER BY id), NTILE(2.9) OVER (ORDER BY id) FROM w ORDER BY id",
      // LAG / LEAD / FIRST_VALUE / LAST_VALUE / NTH_VALUE
      "SELECT id, LAG(v) OVER w, LAG(v, 2, -1) OVER w, LAG(v, 0, -1) OVER w, "
      "LAG(v, -1, -1) OVER w, LAG(v, 1.5, -1) OVER w, LAG(v, 1.0, -1) OVER w, "
      "LAG(v, 'nope', -1) OVER w, LAG(v, NULL, -1) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY id) ORDER BY id",
      "SELECT id, LEAD(v) OVER w, LEAD(v, 2, -1) OVER w, LEAD(v, -1, -1) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY id) ORDER BY id",
      "SELECT id, FIRST_VALUE(v) OVER w, LAST_VALUE(v) OVER w, NTH_VALUE(v, 2) OVER w, "
      "NTH_VALUE(v, 1.0) OVER w FROM w "
      "WINDOW w AS (PARTITION BY grp ORDER BY id ROWS BETWEEN 1 PRECEDING AND 2 FOLLOWING) "
      "ORDER BY id",
      "SELECT id, FIRST_VALUE(v) OVER w, LAST_VALUE(v) OVER w, NTH_VALUE(v, 2) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
      "UNBOUNDED FOLLOWING EXCLUDE CURRENT ROW) ORDER BY id",
      "SELECT id, NTH_VALUE(v, 1) OVER w FROM w "
      "WINDOW w AS (PARTITION BY grp ORDER BY k GROUPS BETWEEN CURRENT ROW AND CURRENT ROW EXCLUDE "
      "GROUP) "
      "ORDER BY id",
      // All aggregate window functions + FILTER
      "SELECT id, COUNT(*) OVER w, COUNT(v) OVER w, SUM(v) OVER w, TOTAL(v) OVER w, "
      "AVG(v) OVER w, MIN(v) OVER w, MAX(v) OVER w, GROUP_CONCAT(tag) OVER w, "
      "STRING_AGG(tag, ':') OVER w FROM w WINDOW w AS (PARTITION BY grp ORDER BY id) ORDER BY id",
      "SELECT id, SUM(v) FILTER (WHERE tag = 'p') OVER w, "
      "COUNT(*) FILTER (WHERE v IS NOT NULL) OVER w, "
      "GROUP_CONCAT(tag, '-') FILTER (WHERE v >= 20) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING) "
      "ORDER BY id",
      // ROWS / GROUPS / RANGE bounds & single-bound shorthand
      "SELECT id, SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS UNBOUNDED PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS 2 PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS CURRENT ROW) FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS BETWEEN 2 PRECEDING AND 1 "
      "PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS BETWEEN 1 FOLLOWING AND 3 FOLLOWING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS BETWEEN 2 FOLLOWING AND UNBOUNDED FOLLOWING) "
      "FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (PARTITION BY grp ORDER BY k GROUPS BETWEEN 1 PRECEDING AND 1 "
      "FOLLOWING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k GROUPS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k GROUPS BETWEEN 1 FOLLOWING AND 2 FOLLOWING) "
      "FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (ORDER BY k ASC NULLS FIRST RANGE BETWEEN 3 PRECEDING AND 3 "
      "FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS LAST RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k ASC NULLS LAST RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING) "
      "FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (ORDER BY k ASC RANGE BETWEEN 1 FOLLOWING AND 5 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC RANGE BETWEEN 1 FOLLOWING AND 5 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k ASC RANGE BETWEEN 5 PRECEDING AND 1 PRECEDING), "
      "SUM(v) OVER (ORDER BY k DESC RANGE BETWEEN 5 PRECEDING AND 1 PRECEDING), "
      "SUM(v) OVER (ORDER BY k ASC RANGE BETWEEN 1.5 PRECEDING AND 1.5 FOLLOWING) "
      "FROM w ORDER BY id",
      // All 4 EXCLUDE modes with ROWS / GROUPS / RANGE
      "SELECT id, "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE NO "
      "OTHERS), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE CURRENT "
      "ROW), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE GROUP), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE TIES) "
      "FROM w ORDER BY id",
      // Default frame without ORDER BY vs with ORDER BY, and OVER (ORDER BY 1) constant
      "SELECT id, SUM(v) OVER (PARTITION BY grp), SUM(v) OVER (), "
      "COUNT(*) OVER (ORDER BY 1), RANK() OVER (ORDER BY 1) FROM w ORDER BY id",
      // Multiple distinct OVER specs + expressions + CASE + COALESCE
      "SELECT id, "
      "COALESCE(SUM(v) OVER (PARTITION BY grp ORDER BY id), 0) - "
      "COALESCE(SUM(v) OVER (PARTITION BY tag ORDER BY id DESC), 0), "
      "CASE WHEN ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v DESC NULLS LAST, id) = 1 "
      "THEN 'top' ELSE 'rest' END FROM w ORDER BY id",
      // Named WINDOW chaining & shadowing
      "SELECT id, SUM(v) OVER w2, SUM(v) OVER (w2 ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) "
      "FROM w WINDOW w1 AS (PARTITION BY grp), w2 AS (w1 ORDER BY id) ORDER BY id",
      "SELECT id, SUM(v) OVER w FROM w WINDOW w AS (ORDER BY id ASC), w AS (ORDER BY id DESC) "
      "ORDER BY id",
      // GROUP BY + HAVING + aggregates inside windows
      "SELECT grp, COUNT(*), SUM(v), SUM(SUM(v)) OVER (ORDER BY grp NULLS FIRST), "
      "RANK() OVER (ORDER BY SUM(v) DESC NULLS LAST) FROM w GROUP BY grp HAVING COUNT(*) >= 2 "
      "ORDER BY grp NULLS FIRST",
      // DISTINCT + LIMIT + OFFSET + ORDER BY window
      "SELECT DISTINCT SUM(v) OVER (PARTITION BY grp) AS s FROM w ORDER BY s NULLS FIRST",
      "SELECT id FROM w ORDER BY ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC), id LIMIT 5 "
      "OFFSET 2",
      // Compounds, derived tables, CTEs, correlated subqueries, empty & no-FROM
      "SELECT 'L', id, ROW_NUMBER() OVER (ORDER BY id) FROM w WHERE grp = 'b' "
      "UNION ALL "
      "SELECT 'R', id, ROW_NUMBER() OVER (ORDER BY id DESC) FROM w WHERE grp IS NULL "
      "ORDER BY 1, 3",
      "WITH ranked AS (SELECT id, grp, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC) AS rn "
      "FROM w) "
      "SELECT grp, id FROM ranked WHERE rn = 1 ORDER BY grp NULLS FIRST",
      "SELECT w.id, (SELECT COUNT(*) FROM w w2 WHERE w2.grp IS w.grp), ROW_NUMBER() OVER (ORDER BY "
      "w.id) "
      "FROM w WHERE w.id <= 5 ORDER BY w.id",
      "SELECT w.id, (SELECT SUM(w2.v) OVER (ORDER BY w2.id) FROM w w2 WHERE w2.grp IS w.grp ORDER "
      "BY w2.id DESC LIMIT 1) "
      "FROM w WHERE w.id IN (1, 8, 11) ORDER BY w.id",
      "SELECT ROW_NUMBER() OVER (), SUM(10) OVER (), COUNT(*) OVER ()",
      "SELECT x, ROW_NUMBER() OVER () FROM empty_w",
      "SELECT COUNT(*), SUM(x), ROW_NUMBER() OVER () FROM empty_w",
      "SELECT SUM(x) OVER (ORDER BY x ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) FROM empty_w",
      "SELECT NTH_VALUE(x, 0) OVER (ORDER BY x) FROM empty_w",
      "SELECT id, NTH_VALUE(v, 0) OVER (ORDER BY id ROWS BETWEEN 50 PRECEDING AND 50 PRECEDING "
      "EXCLUDE CURRENT ROW) FROM w WHERE id <= 2 ORDER BY id",
      // Collations
      "SELECT id, COUNT(*) OVER (PARTITION BY tag COLLATE NOCASE), "
      "MIN(tag COLLATE NOCASE) OVER (PARTITION BY grp) FROM w ORDER BY id",
      // Extreme RANGE inverted bounds, huge offsets, 2-level nested windows, JOIN, IN(subquery),
      // and correlated multi-aggregate subquery alongside window
      "SELECT id, SUM(v) OVER (ORDER BY k ROWS BETWEEN 5 FOLLOWING AND 1 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k GROUPS BETWEEN 5 FOLLOWING AND 1 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN 5 FOLLOWING AND 1 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k ROWS BETWEEN 1 PRECEDING AND 5 PRECEDING), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN 1 PRECEDING AND 5 PRECEDING) FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (ORDER BY id ROWS BETWEEN 9223372036854775807 PRECEDING AND "
      "9223372036854775807 FOLLOWING), "
      "SUM(v) OVER (ORDER BY id RANGE BETWEEN 9223372036854775800 PRECEDING AND "
      "9223372036854775800 FOLLOWING) FROM w ORDER BY id",
      "SELECT id, rn, SUM(rn) OVER (ORDER BY id) "
      "FROM (SELECT id, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC) AS rn FROM w) ORDER "
      "BY id",
      "SELECT a.id, b.id, SUM(b.v) OVER (PARTITION BY a.grp ORDER BY a.id, b.id) "
      "FROM w a LEFT JOIN w b ON a.id = b.id AND b.tag = 'p' WHERE a.id <= 6 ORDER BY a.id, b.id",
      "SELECT id, ROW_NUMBER() OVER (ORDER BY id) IN (SELECT id FROM w WHERE tag = 'p') FROM w "
      "WHERE id <= 6 ORDER BY id",
      "SELECT grp, MIN(v), MAX(v), (SELECT COUNT(*) FROM w w2 WHERE w2.grp IS w.grp), "
      "ROW_NUMBER() OVER (ORDER BY grp NULLS FIRST) FROM w GROUP BY grp ORDER BY grp NULLS FIRST",
      "SELECT id, SUM(v) OVER (ORDER BY id) FROM w LIMIT 0",
      "SELECT EXISTS (SELECT ROW_NUMBER() OVER () FROM w), EXISTS (SELECT ROW_NUMBER() OVER () "
      "FROM empty_w)",
      // Adversarial review P0 regression cases verified against pinned SQLite 3.54.0:
      "SELECT EXISTS (SELECT w.id, ROW_NUMBER() OVER (ORDER BY w.id) FROM w UNION SELECT w.id, 1 "
      "FROM w)",
      "SELECT EXISTS (SELECT id, SUM(v) OVER win FROM w WINDOW win AS (ORDER BY k) INTERSECT "
      "SELECT id, v FROM w)",
      "SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN ABS(1) PRECEDING AND CURRENT ROW) FROM w",
      "SELECT SUM(x) OVER (ORDER BY x ROWS BETWEEN no_such_fn() PRECEDING AND CURRENT ROW) FROM "
      "empty_w",
      "SELECT SUM(x) OVER (ORDER BY x ROWS BETWEEN (SELECT nope FROM missing_tbl) PRECEDING AND "
      "CURRENT ROW) FROM empty_w",
      "SELECT id, MIN(tag COLLATE NOCASE) OVER (ORDER BY id) = 'P', "
      "FIRST_VALUE(tag COLLATE NOCASE) OVER (ORDER BY id) = 'P', "
      "LAG(tag, 0, 'p' COLLATE NOCASE) OVER (ORDER BY id) = 'P' FROM w WHERE id <= 4 ORDER BY id",
      "WITH t_inf(id, k, v) AS (VALUES(1, -1e999, 1), (2, 10, 10), (3, 1e999, 100), (4, NULL, "
      "1000)) "
      "SELECT id, SUM(v) OVER (ORDER BY k ASC NULLS LAST RANGE BETWEEN 1e999 PRECEDING AND 1e999 "
      "FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 1e999 FOLLOWING AND 1e999 "
      "FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 1e999 PRECEDING AND 1e999 "
      "FOLLOWING) "
      "FROM t_inf ORDER BY id",
      "SELECT EXISTS (SELECT 1 FROM w ORDER BY NTILE(0) OVER ())",
      "SELECT 1 ORDER BY ROW_NUMBER() OVER (), COUNT(*)",
      "SELECT 1 ORDER BY SUM(COUNT(*)) OVER ()",
      "SELECT SUM(x) OVER (ROWS partition PRECEDING) FROM empty_w",
      "SELECT SUM(x) OVER (ROWS rows PRECEDING) FROM empty_w",
      "SELECT SUM(x) OVER (ROWS range PRECEDING) FROM empty_w",
      "SELECT id AS alias_id, ROW_NUMBER() OVER (ORDER BY id) FROM w WHERE alias_id <= 3 ORDER BY "
      "id",
      "SELECT w.id, (SELECT COUNT(*) FROM w w2 WHERE w2.grp IS w.grp UNION ALL SELECT 1) "
      "+ ROW_NUMBER() OVER (ORDER BY w.id) AS combo FROM w WHERE w.id <= 4 ORDER BY combo + 1, "
      "w.id",
      "SELECT id, ROW_NUMBER() OVER win, RANK() OVER win, SUM(v) OVER win, AVG(v) OVER win "
      "FROM w WINDOW win AS (PARTITION BY grp ORDER BY k) ORDER BY id",
      // Invalid queries (binary accept/reject parity!)
      "SELECT ABS(id) OVER () FROM w",
      "SELECT MIN(id, v) OVER () FROM w",
      "SELECT ROW_NUMBER() FROM w",
      "SELECT RANK() FROM w",
      "SELECT DENSE_RANK() FROM w",
      "SELECT PERCENT_RANK() FROM w",
      "SELECT CUME_DIST() FROM w",
      "SELECT NTILE(2) FROM w",
      "SELECT FIRST_VALUE(v) FROM w",
      "SELECT LAST_VALUE(v) FROM w",
      "SELECT NTH_VALUE(v, 1) FROM w",
      "SELECT LAG(v) FROM w",
      "SELECT LEAD(v) FROM w",
      "SELECT id FROM w WHERE ROW_NUMBER() OVER () = 1",
      "SELECT id FROM w GROUP BY ROW_NUMBER() OVER ()",
      "SELECT ROW_NUMBER() OVER () AS rn FROM w GROUP BY 1",
      "SELECT ROW_NUMBER() OVER () AS rn FROM w GROUP BY rn",
      "SELECT grp, ROW_NUMBER() OVER () AS rn FROM w GROUP BY grp HAVING rn = 1",
      "SELECT SUM(ROW_NUMBER() OVER ()) FROM w",
      "SELECT SUM(ROW_NUMBER() OVER ()) OVER () FROM w",
      "SELECT COUNT(DISTINCT v) OVER () FROM w",
      "SELECT GROUP_CONCAT(tag ORDER BY tag) OVER () FROM w",
      "SELECT ROW_NUMBER() FILTER (WHERE id > 0) OVER () FROM w",
      "SELECT SUM(v) OVER (RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM w",
      "SELECT SUM(v) OVER (ORDER BY grp, id RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM w",
      "SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN CURRENT ROW AND 1 PRECEDING) FROM w",
      "SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) FROM w",
      "SELECT NTILE(0) OVER (ORDER BY id) FROM w",
  };

  for (const std::string_view sql : queries) {
    const auto expected = run_sqlite(sql);
    const auto actual = run_modern(sql);
    if (expected.has_value() != actual.has_value()) {
      throw std::runtime_error{
          "window differential accept/reject mismatch on: " + std::string{sql} +
          " (sqlite=" + (expected.has_value() ? "ok" : "err") +
          ", modern=" + (actual.has_value() ? "ok" : "err") + ")"};
    }
    if (expected.has_value() && *expected != *actual) {
      std::string msg = "window differential result mismatch on: " + std::string{sql} + "\n";
      msg += "  sqlite rows=" + std::to_string(expected->size()) +
             " modern rows=" + std::to_string(actual->size()) + "\n";
      for (std::size_t i = 0; i < std::min(expected->size(), actual->size()); ++i) {
        if ((*expected)[i] != (*actual)[i]) {
          msg += "  row " + std::to_string(i) + ":\n    sqlite: " + (*expected)[i] +
                 "\n    modern: " + (*actual)[i] + "\n";
          break;
        }
      }
      throw std::runtime_error{msg};
    }
  }
}

void VerifyConstraintsAndInsertSelectDifferential(
    const std::filesystem::path& modern_path, const std::filesystem::path& sqlite_path,
    const std::filesystem::path& sqlite_created_path) {
  struct StepOutcome {
    bool ok = false;
    std::vector<std::string> rows{};
    std::uint64_t changes = 0;
    std::int64_t last_insert_rowid = 0;
    bool autocommit = true;
  };

  {
    const Database sqlite{sqlite_path, kCreateFlags};
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                        &stmt, nullptr);
      if (rc != SQLITE_OK || stmt == nullptr) {
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int cols = sqlite3_column_count(stmt);
      int step_rc = SQLITE_ROW;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        out.rows.push_back(std::move(line));
      }
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        out.changes = modern.changes();
        out.last_insert_rowid = modern.last_insert_rowid();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          break;
        }
        if (*step != modern_sqlite::WriteStep::Row) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          line.append(FormatModernCell(row[c]));
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.changes = modern.changes();
      out.last_insert_rowid = modern.last_insert_rowid();
      out.autocommit = modern.autocommit();
      return out;
    };

    const auto statements = std::to_array<std::string_view>({
        // 1. Autoindexes: non-rowid PK, composite UNIQUE, COLLATE NOCASE, named constraints, CHECK,
        //    non-literal defaults
        "CREATE TABLE items("
        "  id INTEGER PRIMARY KEY,"
        "  code TEXT COLLATE NOCASE CONSTRAINT uq_code UNIQUE,"
        "  tag TEXT NOT NULL ON CONFLICT REPLACE DEFAULT ('def_' || lower('OK')),"
        "  qty INT DEFAULT (2 * 5) CHECK(qty >= 0),"
        "  CHECK(code IS NULL OR length(code) >= 2)"
        ")",
        "CREATE TABLE pairs("
        "  k1 TEXT,"
        "  k2 INT,"
        "  v TEXT,"
        "  CONSTRAINT pk_pairs PRIMARY KEY(k1, k2)"
        ")",
        "CREATE TABLE auto_t("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  label TEXT UNIQUE ON CONFLICT IGNORE,"
        "  val INT CHECK(val <> 0)"
        ")",
        // Inspect sqlite_schema structure (autoindexes + sqlite_sequence)
        "SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY rowid",
        // 2. Multi-row INSERT VALUES + expression defaults
        "INSERT INTO items(id, code) VALUES (1, 'aa'), (2, 'bb'), (3, 'cc')",
        "SELECT id, code, tag, qty FROM items ORDER BY id",
        // Self-reading INSERT INTO ... SELECT
        "INSERT INTO items(code, tag, qty) "
        "SELECT code || '2', tag, qty + id FROM items ORDER BY id",
        "SELECT id, code, tag, qty FROM items ORDER BY id",
        // WITH RECURSIVE + INSERT SELECT
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 4) "
        "INSERT INTO pairs(k1, k2, v) SELECT 'k', n, 'v' || n FROM r",
        "SELECT k1, k2, v FROM pairs ORDER BY k1, k2",
        // Duplicate composite PK fails
        "INSERT INTO pairs VALUES ('k', 2, 'dup')",
        // NULLs allowed multiple times in non-rowid composite PK
        "INSERT INTO pairs VALUES (NULL, 1, 'n1'), (NULL, 1, 'n2')",
        "SELECT k1, k2, v FROM pairs ORDER BY rowid",
        // COLLATE NOCASE unique violation
        "INSERT INTO items(id, code) VALUES (99, 'AA')",
        // CHECK violation (qty < 0)
        "INSERT INTO items(id, code, qty) VALUES (99, 'zz', -1)",
        // CHECK violation (length(code) < 2)
        "INSERT INTO items(id, code) VALUES (99, 'x')",
        // CHECK passes on NULL
        "INSERT INTO items(id, code, qty) VALUES (10, NULL, NULL), (11, NULL, NULL)",
        "SELECT id, code, tag, qty FROM items ORDER BY id",
        // 3. NOT NULL ON CONFLICT REPLACE (expression default on INSERT and UPDATE)
        "INSERT INTO items(id, code, tag, qty) VALUES (12, 'dd', NULL, 5)",
        "UPDATE items SET tag = NULL WHERE id = 1",
        "SELECT id, code, tag, qty FROM items WHERE id IN (1, 12) ORDER BY id",
        // 4. ON CONFLICT ABORT inside explicit transaction
        "BEGIN",
        "INSERT INTO items(id, code) VALUES (20, 'ee')",
        "INSERT INTO items(id, code) VALUES (21, 'ff'), (22, 'AA')",
        "SELECT id, code FROM items WHERE id >= 20 ORDER BY id",
        "COMMIT",
        // 5. ON CONFLICT ROLLBACK inside explicit transaction
        "BEGIN",
        "INSERT INTO items(id, code) VALUES (30, 'gg')",
        "INSERT OR ROLLBACK INTO items(id, code) VALUES (31, 'hh'), (32, 'bb')",
        "SELECT id, code FROM items WHERE id >= 20 ORDER BY id",
        // 6. ON CONFLICT FAIL in autocommit (prior row persists!)
        "INSERT OR FAIL INTO items(id, code) VALUES (40, 'ii'), (41, 'cc'), (42, 'jj')",
        "SELECT id, code FROM items WHERE id >= 40 ORDER BY id",
        // 7. ON CONFLICT FAIL inside explicit transaction
        "BEGIN",
        "INSERT OR FAIL INTO items(id, code) VALUES (43, 'kk'), (44, 'ii')",
        "SELECT id, code FROM items WHERE id >= 40 ORDER BY id",
        "COMMIT",
        // 8. ON CONFLICT IGNORE
        "INSERT OR IGNORE INTO items(id, code, qty) "
        "VALUES (1, 'ok1', 1), (50, 'aa', 1), (51, 'mm', -5), (52, 'nn', 7)",
        "SELECT id, code, qty FROM items WHERE id >= 50 ORDER BY id",
        // 9. REPLACE INTO conflicting with BOTH rowid AND unique index (2 existing rows!)
        "REPLACE INTO items(id, code, tag, qty) VALUES (2, 'cc', NULL, 99)",
        "SELECT id, code, tag, qty FROM items WHERE id IN (1, 2, 3, 4) ORDER BY id",
        // REPLACE INTO violating CHECK must ABORT (and NOT delete row 1!)
        "REPLACE INTO items(id, code, qty) VALUES (1, 'aa', -99)",
        "SELECT id, code, qty FROM items WHERE id = 1",
        // 10. Phase A (IGNORE) before Phase B (REPLACE)
        "CREATE TABLE phase_t("
        "  id INTEGER PRIMARY KEY,"
        "  a INT UNIQUE ON CONFLICT REPLACE,"
        "  b INT UNIQUE ON CONFLICT IGNORE"
        ")",
        "INSERT INTO phase_t VALUES (1, 10, 100), (2, 20, 200)",
        "INSERT INTO phase_t VALUES (3, 10, 200)",
        "SELECT id, a, b FROM phase_t ORDER BY id",
        // Statement-level override: INSERT OR REPLACE overrides b's IGNORE
        "INSERT OR REPLACE INTO phase_t VALUES (3, 10, 200)",
        "SELECT id, a, b FROM phase_t ORDER BY id",
        // 11. UPDATE OR REPLACE / UPDATE OR IGNORE / UPDATE OR FAIL / UPDATE OR ROLLBACK
        "CREATE TABLE u_t(id INTEGER PRIMARY KEY, x INT UNIQUE, y INT CHECK(y > 0))",
        "INSERT INTO u_t VALUES (1, 10, 1), (2, 20, 2), (3, 30, 3)",
        "UPDATE OR IGNORE u_t SET y = CASE WHEN id = 2 THEN 0 ELSE y + 10 END",
        "SELECT id, x, y FROM u_t ORDER BY id",
        "UPDATE OR REPLACE u_t SET x = x + 10",
        "SELECT id, x, y FROM u_t ORDER BY id",
        "BEGIN",
        "UPDATE OR ROLLBACK u_t SET y = -1 WHERE id = 1",
        "SELECT id, x, y FROM u_t ORDER BY id",
        "UPDATE OR FAIL u_t SET y = CASE WHEN id = 3 THEN -1 ELSE y + 1 END",
        "SELECT id, x, y FROM u_t ORDER BY id",
        // 12. AUTOINCREMENT + sqlite_sequence + INT64_MAX FULL
        "INSERT INTO auto_t(label, val) VALUES ('x', 1), ('y', 2), ('x', 3), ('z', 4)",
        "SELECT id, label, val FROM auto_t ORDER BY id",
        "SELECT name, seq FROM sqlite_sequence ORDER BY name",
        "DELETE FROM auto_t WHERE id = 3",
        "INSERT INTO auto_t(label, val) VALUES ('w', 5)",
        "SELECT id, label, val FROM auto_t ORDER BY id",
        "INSERT INTO auto_t(id, label, val) VALUES (100, 'h', 6)",
        "INSERT INTO auto_t(label, val) VALUES ('h2', 7)",
        "SELECT name, seq FROM sqlite_sequence ORDER BY name",
        "INSERT INTO auto_t(id, label, val) VALUES (9223372036854775807, 'max', 8)",
        "INSERT INTO auto_t(label, val) VALUES ('overflow', 9)",
        "SELECT id, label FROM auto_t WHERE id >= 100 ORDER BY id",
        // 13. Deduplicated autoindex + composite UNIQUE with DESC
        "CREATE TABLE dedup_t(a TEXT UNIQUE, b INT, UNIQUE(a), UNIQUE(a, b DESC))",
        "INSERT INTO dedup_t VALUES ('p', 1), ('p', 2), ('q', 1)",
        "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE tbl_name='dedup_t' ORDER BY "
        "rowid",
        // 14. Adversarial review P0 regressions verified against pinned SQLite 3.54.0 +
        // integrity_check
        "CREATE TABLE adv_c1(id INTEGER PRIMARY KEY, a INT UNIQUE, b INT UNIQUE)",
        "INSERT INTO adv_c1 VALUES (1, 10, 100), (2, 20, 200)",
        "UPDATE OR REPLACE adv_c1 SET a = 20 WHERE id = 1",
        "INSERT INTO adv_c1 VALUES (3, 30, 200)",
        "SELECT id, a, b FROM adv_c1 ORDER BY id",
        "CREATE TABLE adv_c2(a INT CHECK(a > -10 AND a < 10.5), b INT DEFAULT (1 + -5))",
        "INSERT INTO adv_c2(a) VALUES (1)",
        "INSERT INTO adv_c2(a) VALUES (-10)",
        "SELECT a, b FROM adv_c2",
        "CREATE TABLE adv_h1(id INTEGER PRIMARY KEY, a INT NOT NULL, b INT UNIQUE ON CONFLICT "
        "IGNORE)",
        "INSERT INTO adv_h1 VALUES (1, 10, 100)",
        "INSERT INTO adv_h1 VALUES (2, NULL, 100)",
        "CREATE TABLE adv_h2(id INTEGER PRIMARY KEY AUTOINCREMENT, x INT NOT NULL)",
        "INSERT OR IGNORE INTO adv_h2(id, x) VALUES (100, NULL), (NULL, 2)",
        "SELECT id, x FROM adv_h2 ORDER BY id",
        "CREATE TABLE adv_h6(a TEXT COLLATE NOCASE, CHECK(CAST(a AS TEXT) = 'ABC'))",
        "INSERT INTO adv_h6 VALUES ('abc')",
    });

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string_view sql = statements[idx];
      const StepOutcome expected = run_sqlite(sql);
      const StepOutcome actual = run_modern(sql);
      if (expected.ok != actual.ok) {
        throw std::runtime_error{"constraints differential ok mismatch at #" + std::to_string(idx) +
                                 " (" + std::string{sql} +
                                 "): sqlite=" + (expected.ok ? "ok" : "err") +
                                 " modern=" + (actual.ok ? "ok" : "err")};
      }
      if (expected.autocommit != actual.autocommit) {
        throw std::runtime_error{"constraints differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} + ")"};
      }
      if (expected.ok && expected.rows != actual.rows) {
        throw std::runtime_error{"constraints differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} + ")"};
      }
      const bool is_dml = sql.starts_with("INSERT") || sql.starts_with("REPLACE") ||
                          sql.starts_with("UPDATE") || sql.starts_with("DELETE") ||
                          sql.starts_with("WITH");
      if (is_dml && expected.ok && expected.changes != actual.changes) {
        throw std::runtime_error{"constraints differential changes mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.changes) +
                                 " modern=" + std::to_string(actual.changes)};
      }
      if (is_dml && !expected.ok && sql.find("OR FAIL") != std::string_view::npos &&
          expected.changes != actual.changes) {
        throw std::runtime_error{"constraints differential OR FAIL changes mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.changes) +
                                 " modern=" + std::to_string(actual.changes)};
      }
      if ((sql.starts_with("INSERT") || sql.starts_with("REPLACE")) && expected.ok &&
          expected.changes > 0U && expected.last_insert_rowid != actual.last_insert_rowid) {
        throw std::runtime_error{"constraints differential last_insert_rowid mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.last_insert_rowid) +
                                 " modern=" + std::to_string(actual.last_insert_rowid)};
      }
    }
  }

  {
    const Database modern_in_sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(modern_in_sqlite.get());
    const Database ref_sqlite{sqlite_path, kReadOnlyFlags};
    VerifyIntegrity(ref_sqlite.get());
    for (const std::string_view check_sql : {
             "SELECT group_concat(type||':'||name||':'||tbl_name||':'||coalesce(sql,'<NULL>'),';') "
             "FROM sqlite_schema",
             "SELECT group_concat(name||':'||seq,',') FROM sqlite_sequence",
             "SELECT "
             "group_concat(id||':'||coalesce(code,'N')||':'||tag||':'||coalesce(qty,'N'),',') "
             "FROM (SELECT id, code, tag, qty FROM items ORDER BY id)",
             "SELECT group_concat(id||':'||label||':'||val,',') "
             "FROM (SELECT id, label, val FROM auto_t ORDER BY id)",
         }) {
      const std::string expected = QueryText(ref_sqlite.get(), check_sql);
      const std::string actual = QueryText(modern_in_sqlite.get(), check_sql);
      if (expected != actual) {
        throw std::runtime_error{"constraints forward interop mismatch on " +
                                 std::string{check_sql} + ": sqlite=[" + expected + "] modern=[" +
                                 actual + "]"};
      }
    }
  }

  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rev("
                  "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "  k TEXT COLLATE NOCASE UNIQUE,"
                  "  v INT NOT NULL ON CONFLICT REPLACE DEFAULT (3 + 4) CHECK(v > 0)"
                  ");"
                  "INSERT INTO rev(k, v) VALUES ('alpha', 10), ('beta', 20);");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "INSERT OR REPLACE INTO rev(k, v) VALUES ('ALPHA', NULL), ('gamma', 30)");
    ExecuteModern(modern,
                  "UPDATE OR IGNORE rev SET v = CASE WHEN k = 'beta' THEN -1 ELSE v + 1 END");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    const std::string rows = QueryText(
        sqlite.get(),
        "SELECT group_concat(id||':'||k||':'||v,',') FROM (SELECT id, k, v FROM rev ORDER BY id)");
    if (rows != "2:beta:20,3:ALPHA:8,4:gamma:31") {
      throw std::runtime_error{"constraints reverse interop rows mismatch: got [" + rows + "]"};
    }
    const std::string seq =
        QueryText(sqlite.get(), "SELECT name||':'||seq FROM sqlite_sequence WHERE name='rev'");
    if (seq != "rev:4") {
      throw std::runtime_error{"constraints reverse interop sqlite_sequence mismatch: got [" + seq +
                               "]"};
    }
  }
}

void VerifyViewsAndTriggersDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string_view> script{
      // 1. Views: lazy creation, explicit column names, nested views, self-join, CTEs, windows.
      "CREATE VIEW v_lazy AS SELECT x * 10 AS scaled FROM lazy_src",
      "SELECT * FROM v_lazy",
      "CREATE TABLE lazy_src(x INT)",
      "INSERT INTO lazy_src VALUES (2), (5)",
      "SELECT scaled FROM v_lazy ORDER BY scaled",
      "CREATE VIEW v_cols(a, b) AS SELECT x, x + 1 FROM lazy_src",
      "CREATE VIEW IF NOT EXISTS v_cols AS SELECT 999",
      "SELECT a, b FROM v_cols ORDER BY a",
      "SELECT l.a, r.b FROM v_cols l JOIN v_cols r ON l.a = r.a ORDER BY l.a",
      "CREATE VIEW v_win AS "
      "SELECT a, sum(b) OVER (ORDER BY a) AS run_sum FROM v_cols",
      "SELECT a, run_sum FROM v_win ORDER BY a",
      "CREATE VIEW v_bad(p, q) AS SELECT 1",
      "SELECT * FROM v_bad",
      "CREATE VIEW v_circ1 AS SELECT * FROM v_circ2",
      "CREATE VIEW v_circ2 AS SELECT * FROM v_circ1",
      "SELECT * FROM v_circ1",
      "CREATE VIEW v_param AS SELECT ?1",
      "SELECT rowid FROM v_cols",
      "INSERT INTO v_cols VALUES (1, 2)",
      "DROP VIEW lazy_src",
      "DROP VIEW v_bad",
      "DROP VIEW IF EXISTS v_bad",
      "DROP VIEW v_circ1",
      "DROP VIEW v_circ2",

      // 2. BEFORE / AFTER INSERT triggers, LIFO firing order, defaults, affinity, changes/lid.
      "CREATE TABLE items(id INTEGER PRIMARY KEY, x INT DEFAULT 99, name TEXT)",
      "CREATE TABLE ilog(msg TEXT)",
      "CREATE TRIGGER items AFTER INSERT ON items "
      "BEGIN INSERT INTO ilog VALUES ('A:'||NEW.id||':'||NEW.rowid||':'||NEW.x); END",
      "CREATE TRIGGER tr1 BEFORE INSERT ON items "
      "BEGIN INSERT INTO ilog VALUES "
      "('B1:'||NEW.id||':'||NEW.rowid||':'||typeof(NEW.x)||':'||NEW.x); END",
      "CREATE TRIGGER tr2 BEFORE INSERT ON items "
      "BEGIN INSERT INTO ilog VALUES ('B2:'||NEW.id||':'||NEW.rowid||':'||NEW.x); END",
      "INSERT INTO items(name) VALUES ('a')",
      "INSERT INTO items(id, x, name) VALUES (10, '42', 'b')",
      "SELECT msg FROM ilog ORDER BY rowid",

      // 3. UPDATE OF filtering, BEFORE UPDATE deleting target row, DELETE triggers.
      "CREATE TABLE u(id INTEGER PRIMARY KEY, a INT, b INT)",
      "CREATE TABLE ulog(msg TEXT)",
      "INSERT INTO u VALUES (1, 10, 100), (2, 20, 200)",
      "CREATE TRIGGER u_a AFTER UPDATE OF a ON u "
      "BEGIN INSERT INTO ulog VALUES ('ua:'||OLD.a||'->'||NEW.a); END",
      "CREATE TRIGGER u_del AFTER DELETE ON u "
      "BEGIN INSERT INTO ulog VALUES ('ud:'||OLD.id); END",
      "UPDATE u SET b = 101 WHERE id = 1",
      "UPDATE u SET a = 11 WHERE id = 1",
      "SELECT msg FROM ulog ORDER BY rowid",
      "CREATE TRIGGER u_bu BEFORE UPDATE ON u WHEN OLD.id = 2 "
      "BEGIN INSERT INTO ulog VALUES ('bu:'||OLD.id); DELETE FROM u WHERE id = OLD.id; END",
      "UPDATE u SET a = a + 1",
      "SELECT id, a, b FROM u ORDER BY id",
      "SELECT msg FROM ulog ORDER BY rowid",

      // 4. INSTEAD OF triggers on views + DROP VIEW auto-drops triggers.
      "CREATE TABLE base(id INT, label TEXT)",
      "CREATE VIEW v_base AS SELECT id, label FROM base",
      "CREATE TRIGGER tv_i INSTEAD OF INSERT ON v_base "
      "BEGIN INSERT INTO base VALUES (NEW.id, NEW.label); END",
      "CREATE TRIGGER tv_u INSTEAD OF UPDATE ON v_base "
      "BEGIN UPDATE base SET label = NEW.label WHERE id = OLD.id; END",
      "CREATE TRIGGER tv_d INSTEAD OF DELETE ON v_base "
      "BEGIN DELETE FROM base WHERE id = OLD.id; END",
      "INSERT INTO v_base VALUES (1, 'one'), (2, 'two')",
      "UPDATE v_base SET label = 'TWO' WHERE id = 2",
      "DELETE FROM v_base WHERE id = 1",
      "SELECT id, label FROM base ORDER BY id",
      "DROP VIEW v_base",
      "SELECT count(*) FROM sqlite_schema WHERE type='trigger' AND tbl_name='v_base'",

      // 5. RAISE(IGNORE), RAISE(ABORT), RAISE(FAIL), RAISE(ROLLBACK), dynamic message.
      "SELECT RAISE(ABORT, 'bad')",
      "CREATE TABLE rt(id INT, v INT)",
      "CREATE TABLE rlog(msg TEXT)",
      "CREATE TRIGGER rt_b BEFORE INSERT ON rt BEGIN "
      "INSERT INTO rlog VALUES ('b:'||NEW.id); "
      "SELECT CASE WHEN NEW.v < 0 THEN RAISE(IGNORE) END; "
      "INSERT INTO rlog VALUES ('ok:'||NEW.id); END",
      "CREATE TRIGGER rt_a AFTER INSERT ON rt "
      "BEGIN INSERT INTO rlog VALUES ('a:'||NEW.id); END",
      "INSERT INTO rt VALUES (1, 10), (2, -5), (3, 30)",
      "SELECT id, v FROM rt ORDER BY id",
      "SELECT msg FROM rlog ORDER BY rowid",

      "CREATE TABLE rm(x INT)",
      "CREATE TRIGGER rm_ab BEFORE INSERT ON rm WHEN NEW.x = 1 "
      "BEGIN SELECT RAISE(ABORT, 'abort_msg'); END",
      "CREATE TRIGGER rm_fa BEFORE INSERT ON rm WHEN NEW.x = 2 "
      "BEGIN SELECT RAISE(FAIL, 'fail_msg'); END",
      "CREATE TRIGGER rm_rb BEFORE INSERT ON rm WHEN NEW.x = 3 "
      "BEGIN SELECT RAISE(ROLLBACK, 'rb_msg'); END",
      "BEGIN",
      "INSERT INTO rm VALUES (10)",
      "INSERT INTO rm VALUES (20), (1)",
      "SELECT x FROM rm ORDER BY x",
      "INSERT INTO rm VALUES (30), (2)",
      "SELECT x FROM rm ORDER BY x",
      "INSERT INTO rm VALUES (40), (3)",
      "SELECT x FROM rm ORDER BY x",

      // 6. Recursive triggers (OFF vs ON) + REPLACE DELETE trigger + conflict propagation.
      "PRAGMA recursive_triggers",
      "CREATE TABLE rec1(x INT UNIQUE)",
      "CREATE TABLE rec2(x INT)",
      "CREATE TABLE reclog(msg TEXT)",
      "CREATE TRIGGER rec_tr1 AFTER INSERT ON rec1 WHEN NEW.x < 3 "
      "BEGIN INSERT INTO reclog VALUES ('r1:'||NEW.x); INSERT INTO rec2 VALUES (NEW.x + 1); END",
      "CREATE TRIGGER rec_tr2 AFTER INSERT ON rec2 "
      "BEGIN INSERT INTO reclog VALUES ('r2:'||NEW.x); INSERT INTO rec1 VALUES (NEW.x); END",
      "INSERT INTO rec1 VALUES (1)",
      "SELECT msg FROM reclog ORDER BY rowid",
      "DELETE FROM reclog",
      "DELETE FROM rec1",
      "DELETE FROM rec2",
      "PRAGMA recursive_triggers = ON",
      "PRAGMA recursive_triggers",
      "INSERT INTO rec1 VALUES (1)",
      "SELECT msg FROM reclog ORDER BY rowid",

      "CREATE TABLE rep(id INTEGER PRIMARY KEY, v INT)",
      "CREATE TABLE replog(id INT)",
      "CREATE TRIGGER rep_del AFTER DELETE ON rep BEGIN INSERT INTO replog VALUES (OLD.id); END",
      "PRAGMA recursive_triggers = OFF",
      "INSERT INTO rep VALUES (1, 10)",
      "INSERT OR REPLACE INTO rep VALUES (1, 20)",
      "SELECT count(*) FROM replog",
      "PRAGMA recursive_triggers = ON",
      "INSERT OR REPLACE INTO rep VALUES (1, 30)",
      "SELECT id FROM replog",

      "CREATE TABLE c1(id INT)",
      "CREATE TABLE c2(id INT UNIQUE)",
      "INSERT INTO c2 VALUES (1)",
      "CREATE TRIGGER c_tr AFTER INSERT ON c1 BEGIN INSERT INTO c2 VALUES (NEW.id); END",
      "INSERT OR IGNORE INTO c1 VALUES (1), (2)",
      "SELECT id FROM c1 ORDER BY id",
      "SELECT id FROM c2 ORDER BY id",
      "DROP TRIGGER c_tr",
      "DROP TRIGGER IF EXISTS c_tr",
      "DROP TRIGGER c_tr",

      // 7. Adversarial review P0 regressions verified against pinned SQLite 3.54.0.
      "CREATE TABLE adv_t(id INTEGER PRIMARY KEY, a INT, b INT)",
      "INSERT INTO adv_t VALUES (1, 5, 0)",
      "CREATE TRIGGER adv_bu BEFORE UPDATE ON adv_t BEGIN SELECT 1; END",
      "UPDATE adv_t SET id = 'not_an_int' WHERE id = 1",
      "UPDATE adv_t SET id = NULL WHERE id = 1",
      "CREATE TABLE adv_rep(id INTEGER PRIMARY KEY ON CONFLICT REPLACE, u INT UNIQUE ON CONFLICT "
      "IGNORE)",
      "CREATE TRIGGER adv_rep_d AFTER DELETE ON adv_rep BEGIN SELECT 1; END",
      "INSERT INTO adv_rep VALUES (1, 10), (2, 20)",
      "INSERT INTO adv_rep VALUES (1, 20)",
      "SELECT id, u FROM adv_rep ORDER BY id",
      "CREATE TABLE adv_bd(id INTEGER PRIMARY KEY, v INT)",
      "CREATE TRIGGER adv_bd_tr BEFORE DELETE ON adv_bd BEGIN SELECT RAISE(IGNORE); END",
      "INSERT INTO adv_bd VALUES (1, 10)",
      "INSERT OR REPLACE INTO adv_bd VALUES (1, 20)",
      "SELECT id, v FROM adv_bd ORDER BY id",
      "CREATE TABLE adv_sub(x INT)",
      "CREATE TRIGGER adv_sub_tr BEFORE INSERT ON adv_sub BEGIN SELECT (SELECT RAISE(ABORT, "
      "'sub_err')); END",
      "INSERT INTO adv_sub VALUES (1)",
      "CREATE TABLE adv_cte(id INTEGER PRIMARY KEY, x INT)",
      "INSERT INTO adv_cte VALUES (1, 10), (2, 20)",
      "CREATE TRIGGER adv_cte_d AFTER DELETE ON adv_cte BEGIN SELECT 1; END",
      "WITH adv_cte AS (SELECT 999 AS id, 999 AS x) DELETE FROM adv_cte WHERE id = 1",
      "SELECT id, x FROM adv_cte ORDER BY id",
      "CREATE TABLE adv_def(a TEXT DEFAULT foo, b INT)",
      "CREATE TRIGGER adv_def_tr BEFORE INSERT ON adv_def BEGIN SELECT 1; END",
      "INSERT INTO adv_def(b) VALUES (7)",
      "SELECT a, b FROM adv_def",
      "CREATE TABLE adv_aff(a INT)",
      "INSERT INTO adv_aff VALUES (1)",
      "CREATE VIEW adv_aff_v AS SELECT a FROM adv_aff UNION ALL SELECT '2'",
      "SELECT a, a = 2 FROM adv_aff_v ORDER BY a",
      "PRAGMA recursive_triggers = +1",
      "PRAGMA recursive_triggers",
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};

    struct StepOutcome {
      bool ok = false;
      std::vector<std::string> rows{};
      std::uint64_t changes = 0;
      std::int64_t last_insert_rowid = 0;
      bool autocommit = true;
    };

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep_rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                             &stmt, nullptr);
      if (prep_rc != SQLITE_OK || stmt == nullptr) {
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int cols = sqlite3_column_count(stmt);
      int step_rc = SQLITE_ROW;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        out.rows.push_back(std::move(line));
      }
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        out.changes = modern.changes();
        out.last_insert_rowid = modern.last_insert_rowid();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          break;
        }
        if (*step != modern_sqlite::WriteStep::Row) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          line.append(FormatModernCell(row[c]));
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.changes = modern.changes();
      out.last_insert_rowid = modern.last_insert_rowid();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t index = 0; index < script.size(); ++index) {
      const std::string_view sql = script[index];
      const StepOutcome expected = run_sqlite(sql);
      const StepOutcome actual = run_modern(sql);
      if (expected.ok != actual.ok) {
        throw std::runtime_error{"views-and-triggers differential ok mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} +
                                 "): sqlite=" + (expected.ok ? "ok" : "err") +
                                 " modern=" + (actual.ok ? "ok" : "err")};
      }
      if (expected.autocommit != actual.autocommit) {
        throw std::runtime_error{"views-and-triggers differential autocommit mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} + ")"};
      }
      if (expected.ok && expected.rows != actual.rows) {
        throw std::runtime_error{"views-and-triggers differential rows mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} + ")"};
      }
      const bool is_dml = sql.starts_with("INSERT") || sql.starts_with("REPLACE") ||
                          sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (is_dml && expected.ok && expected.changes != actual.changes) {
        throw std::runtime_error{"views-and-triggers differential changes mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.changes) +
                                 " modern=" + std::to_string(actual.changes)};
      }
      if (sql.starts_with("INSERT") && expected.ok && expected.changes > 0U &&
          expected.last_insert_rowid != actual.last_insert_rowid) {
        throw std::runtime_error{"views-and-triggers differential last_insert_rowid mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.last_insert_rowid) +
                                 " modern=" + std::to_string(actual.last_insert_rowid)};
      }
    }
  }

  // Forward interoperability: pinned SQLite validates Modern's DB with PRAGMA integrity_check.
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(a||':'||run_sum,',') FROM (SELECT a, run_sum FROM v_win "
                  "ORDER BY a)") != "2:3,5:9") {
      throw std::runtime_error{"views forward interop mismatch when read by SQLite"};
    }
  }

  // Reverse interoperability: SQLite creates views + triggers, Modern mutates & queries them,
  // then SQLite verifies PRAGMA integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rev(id INTEGER PRIMARY KEY, v INT);"
                  "CREATE TABLE rev_log(msg TEXT);"
                  "CREATE VIEW rev_v(k, val) AS SELECT id, v * 2 FROM rev;"
                  "CREATE TRIGGER rev_tr AFTER INSERT ON rev "
                  "BEGIN INSERT INTO rev_log VALUES ('ins:'||NEW.id||':'||NEW.v); END;"
                  "CREATE TRIGGER rev_io INSTEAD OF INSERT ON rev_v "
                  "BEGIN INSERT INTO rev(id, v) VALUES (NEW.k, NEW.val); END;"
                  "INSERT INTO rev VALUES (1, 10);");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "INSERT INTO rev_v VALUES (2, 25)");
    ExecuteModern(modern, "INSERT INTO rev(id, v) VALUES (3, 30)");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(
            sqlite.get(),
            "SELECT group_concat(k||':'||val,',') FROM (SELECT k, val FROM rev_v ORDER BY k)") !=
        "1:20,2:50,3:60") {
      throw std::runtime_error{"views-and-triggers reverse interop view rows mismatch"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(msg,',') FROM (SELECT msg FROM rev_log ORDER BY rowid)") !=
        "ins:1:10,ins:2:25,ins:3:30") {
      throw std::runtime_error{"views-and-triggers reverse interop trigger log mismatch"};
    }
  }
}

void VerifyForeignKeysDifferential(const std::filesystem::path& modern_path,
                                   const std::filesystem::path& sqlite_path,
                                   const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements{
      // 1. Default PRAGMA values & OFF behavior + no-op toggle inside transaction.
      "PRAGMA foreign_keys",
      "PRAGMA defer_foreign_keys",
      "CREATE TABLE p(id INTEGER PRIMARY KEY, label TEXT)",
      "CREATE TABLE c_cas(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE CASCADE ON "
      "UPDATE CASCADE)",
      "CREATE TABLE c_null(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE SET NULL "
      "ON UPDATE SET NULL)",
      "CREATE TABLE c_def(id INTEGER PRIMARY KEY, pid INT DEFAULT 0 REFERENCES p(id) ON DELETE "
      "SET DEFAULT ON UPDATE SET DEFAULT)",
      "INSERT INTO p VALUES (0, 'zero'), (1, 'one'), (2, 'two')",
      "INSERT INTO c_cas VALUES (10, 999)",
      "DELETE FROM c_cas WHERE id = 10",
      "BEGIN",
      "PRAGMA foreign_keys = ON",
      "PRAGMA foreign_keys",
      "COMMIT",
      "PRAGMA foreign_keys = ON",
      "PRAGMA foreign_keys",
      // 2. Basic enforcement, actions, changes() parity.
      "INSERT INTO c_cas VALUES (10, 999)",
      "INSERT INTO c_cas VALUES (10, 1), (11, 2)",
      "INSERT INTO c_null VALUES (20, 1), (21, 2)",
      "INSERT INTO c_def VALUES (30, 1), (31, 2)",
      "UPDATE p SET label = 'ONE' WHERE id = 1",
      "UPDATE p SET id = 100 WHERE id = 1",
      "SELECT id, pid FROM c_cas ORDER BY id",
      "SELECT id, pid FROM c_null ORDER BY id",
      "SELECT id, pid FROM c_def ORDER BY id",
      "DELETE FROM p WHERE id = 2",
      "SELECT id, pid FROM c_cas ORDER BY id",
      "SELECT id, pid FROM c_null ORDER BY id",
      "SELECT id, pid FROM c_def ORDER BY id",
      // 3. Composite keys, permuted UNIQUE index, parent collation & affinity, NULL exemption.
      "CREATE TABLE cp(x INT, y TEXT COLLATE NOCASE, UNIQUE(y, x))",
      "CREATE TABLE cc(id INTEGER PRIMARY KEY, a INT, b TEXT, FOREIGN KEY(a, b) REFERENCES cp(x, "
      "y))",
      "INSERT INTO cp VALUES (7, 'Alpha')",
      "INSERT INTO cc VALUES (1, 7, 'ALPHA'), (2, 999, NULL), (3, NULL, 'missing')",
      "INSERT INTO cc VALUES (4, 7, 'Beta')",
      "SELECT id, a, b FROM cc ORDER BY id",
      // 4. Self-referencing CASCADE & mutual cycle multi-row UPDATE & RESTRICT vs NO ACTION.
      "CREATE TABLE tree(id INTEGER PRIMARY KEY, pid INT REFERENCES tree(id) ON DELETE CASCADE)",
      "INSERT INTO tree VALUES (1, 1), (2, 1), (3, 2), (4, 3), (9, NULL)",
      "DELETE FROM tree WHERE id = 1",
      "SELECT id, pid FROM tree ORDER BY id",
      "CREATE TABLE cyc(id INTEGER PRIMARY KEY, peer INT REFERENCES cyc(id))",
      "INSERT INTO cyc VALUES (1, 1), (2, 1)",
      "UPDATE cyc SET peer = 2 WHERE id = 1",
      "UPDATE cyc SET id = id + 10, peer = peer + 10",
      "SELECT id, peer FROM cyc ORDER BY id",
      "CREATE TABLE p_noact(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_noact(pid INT REFERENCES p_noact(id) ON UPDATE NO ACTION)",
      "INSERT INTO p_noact VALUES (1), (2)",
      "INSERT INTO c_noact VALUES (1)",
      "UPDATE p_noact SET id = CASE WHEN id = 1 THEN 3 ELSE 1 END",
      "SELECT id FROM p_noact ORDER BY id",
      "CREATE TABLE p_res(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_res(pid INT REFERENCES p_res(id) ON UPDATE RESTRICT)",
      "INSERT INTO p_res VALUES (1), (2)",
      "INSERT INTO c_res VALUES (1)",
      "UPDATE p_res SET id = CASE WHEN id = 1 THEN 3 ELSE 1 END",
      "SELECT id FROM p_res ORDER BY id",
      // 5. DEFERRABLE INITIALLY DEFERRED, SAVEPOINT, PRAGMA defer_foreign_keys.
      "CREATE TABLE pd(id INTEGER PRIMARY KEY)",
      "CREATE TABLE cd(id INTEGER PRIMARY KEY, pid INT REFERENCES pd(id) DEFERRABLE INITIALLY "
      "DEFERRED)",
      "CREATE TABLE ci(id INTEGER PRIMARY KEY, pid INT REFERENCES pd(id))",
      "INSERT INTO cd VALUES (1, 50)",
      "BEGIN",
      "INSERT INTO cd VALUES (1, 50)",
      "COMMIT",
      "INSERT INTO pd VALUES (50)",
      "COMMIT",
      "SELECT id, pid FROM cd ORDER BY id",
      "BEGIN",
      "SAVEPOINT sp1",
      "INSERT INTO cd VALUES (2, 60)",
      "ROLLBACK TO sp1",
      "RELEASE sp1",
      "COMMIT",
      "BEGIN",
      "PRAGMA defer_foreign_keys = ON",
      "PRAGMA defer_foreign_keys",
      "INSERT INTO ci VALUES (1, 70)",
      "COMMIT",
      "INSERT INTO pd VALUES (70)",
      "COMMIT",
      "PRAGMA defer_foreign_keys",
      "SELECT id, pid FROM ci ORDER BY id",
      // 6. Triggers + OR REPLACE + OR IGNORE interactions.
      "CREATE TABLE tlog(msg TEXT)",
      "CREATE TABLE tp(id INTEGER PRIMARY KEY, v TEXT)",
      "CREATE TABLE tc(id INTEGER PRIMARY KEY, pid INT REFERENCES tp(id) ON DELETE CASCADE)",
      "CREATE TRIGGER tp_bd BEFORE DELETE ON tp BEGIN INSERT INTO tlog VALUES('tp_bd:'||OLD.id); "
      "END",
      "CREATE TRIGGER tp_ad AFTER DELETE ON tp BEGIN INSERT INTO tlog VALUES('tp_ad:'||OLD.id); "
      "END",
      "CREATE TRIGGER tc_bd BEFORE DELETE ON tc BEGIN INSERT INTO tlog VALUES('tc_bd:'||OLD.id); "
      "END",
      "CREATE TRIGGER tc_ad AFTER DELETE ON tc BEGIN INSERT INTO tlog VALUES('tc_ad:'||OLD.id); "
      "END",
      "INSERT INTO tp VALUES (1, 'a'), (2, 'b')",
      "INSERT INTO tc VALUES (10, 1), (20, 2)",
      "DELETE FROM tp WHERE id = 1",
      "INSERT OR REPLACE INTO tp VALUES (2, 'b2')",
      "SELECT msg FROM tlog ORDER BY rowid",
      "SELECT id FROM tc ORDER BY id",
      "INSERT OR IGNORE INTO tc VALUES (30, 999)",
      // 7. PRAGMA foreign_key_check & error paths.
      "PRAGMA foreign_keys = OFF",
      "CREATE TABLE chk_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE chk_c(id INTEGER PRIMARY KEY, a INT REFERENCES chk_p(id), b INT REFERENCES "
      "no_such_p(id))",
      "INSERT INTO chk_p VALUES (1)",
      "INSERT INTO chk_c VALUES (1, 1, NULL), (2, 999, 888), (3, 1, 777)",
      "PRAGMA foreign_key_check(chk_c)",
      "PRAGMA foreign_key_check",
      "CREATE TABLE bad_fk(a INT, FOREIGN KEY(unknown_col) REFERENCES chk_p)",
      "CREATE TABLE bad_cnt(a INT REFERENCES chk_p(x, y))",
      // 8. Adversarial review regressions verified against pinned SQLite 3.54.0.
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE adv_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE adv_c(id INTEGER PRIMARY KEY, pid INT REFERENCES adv_p(id))",
      "INSERT INTO adv_p VALUES (1)",
      "INSERT INTO adv_c VALUES (2, 1)",
      "INSERT OR FAIL INTO adv_c VALUES (1, 999), (2, 1)",
      "SELECT id, pid FROM adv_c ORDER BY id",
      "CREATE TABLE adv_pk(k TEXT, PRIMARY KEY(k COLLATE NOCASE))",
      "CREATE TABLE adv_pkc(fk TEXT REFERENCES adv_pk)",
      "INSERT INTO adv_pk VALUES ('Hello')",
      "INSERT INTO adv_pkc VALUES ('HELLO')",
      "PRAGMA foreign_key_check(adv_pkc)",
      "CREATE TABLE adv_rp(k TEXT UNIQUE)",
      "CREATE TABLE adv_rc(fk REAL REFERENCES adv_rp(k))",
      "INSERT INTO adv_rp VALUES ('1.0')",
      "INSERT INTO adv_rc VALUES (1.0)",
      "PRAGMA foreign_key_check(adv_rc)",
      "CREATE TABLE adv_np(k INT)",
      "CREATE TABLE adv_nc(id INTEGER PRIMARY KEY, fk INT REFERENCES adv_np(k))",
      "DELETE FROM adv_nc",
      "INSERT INTO adv_np VALUES (1)",
      "CREATE VIEW adv_v AS SELECT 1 AS id",
      "CREATE TABLE adv_vc(pid INT REFERENCES adv_v(id))",
      "PRAGMA foreign_key_check(adv_vc)",
      "CREATE TABLE adv_e(a INT, FOREIGN KEY(a COLLATE nocase ASC) REFERENCES adv_p(id DESC))",
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};

    struct StepOutcome {
      bool ok = false;
      std::string error{};
      std::vector<std::string> rows{};
      std::uint64_t changes = 0;
      bool autocommit = true;
    };

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep_rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                             &stmt, nullptr);
      if (prep_rc != SQLITE_OK || stmt == nullptr) {
        out.error = sqlite3_errmsg(sqlite.get());
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int cols = sqlite3_column_count(stmt);
      int step_rc = SQLITE_ROW;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        out.rows.push_back(std::move(line));
      }
      if (step_rc != SQLITE_DONE) {
        out.error = sqlite3_errmsg(sqlite.get());
      }
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        if (!prepared.has_value()) {
          out.error = prepared.error().ToString();
        }
        out.changes = modern.changes();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          out.error = step.error().ToString();
          break;
        }
        if (*step != modern_sqlite::WriteStep::Row) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          line.append(FormatModernCell(row[c]));
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.changes = modern.changes();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string& sql = statements[idx];
      const auto modern_outcome = run_modern(sql);
      const auto sqlite_outcome = run_sqlite(sql);
      if (modern_outcome.ok != sqlite_outcome.ok) {
        throw std::runtime_error{
            "foreign-keys differential ok mismatch at #" + std::to_string(idx) + " (" + sql +
            "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"foreign-keys differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        throw std::runtime_error{"foreign-keys differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      const bool is_dml =
          sql.starts_with("INSERT") || sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (modern_outcome.ok && is_dml && modern_outcome.changes != sqlite_outcome.changes) {
        throw std::runtime_error{"foreign-keys differential changes mismatch at #" +
                                 std::to_string(idx) + " (" + sql +
                                 "): modern=" + std::to_string(modern_outcome.changes) +
                                 " sqlite=" + std::to_string(sqlite_outcome.changes)};
      }
    }
  }

  // Forward interoperability: pinned SQLite opens Modern-created DB and passes integrity_check.
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
  }

  // Reverse interoperability: pinned SQLite creates tables with FKs, Modern opens & enforces them,
  // and pinned SQLite verifies integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "PRAGMA foreign_keys = ON;"
                  "CREATE TABLE rp(id INTEGER PRIMARY KEY);"
                  "CREATE TABLE rc(id INTEGER PRIMARY KEY, pid INT REFERENCES rp(id) ON DELETE "
                  "CASCADE);"
                  "INSERT INTO rp VALUES (1), (2);"
                  "INSERT INTO rc VALUES (10, 1), (20, 2);");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "PRAGMA foreign_keys = ON");
    ExecuteModern(modern, "DELETE FROM rp WHERE id = 1");
    ExecuteModern(modern, "INSERT INTO rc VALUES (21, 2)");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||pid,',') FROM (SELECT id, pid FROM "
                  "rc ORDER BY id)") != "20:2,21:2") {
      throw std::runtime_error{"foreign-keys reverse interop rows mismatch"};
    }
  }
}

void VerifyUpsertReturningStrictDifferential(const std::filesystem::path& modern_path,
                                             const std::filesystem::path& sqlite_path,
                                             const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements{
      // 1. STRICT table creation & runtime type enforcement.
      "CREATE TABLE bad_no_type(a) STRICT",
      "CREATE TABLE bad_type(a VARCHAR(10)) STRICT",
      "CREATE TABLE st(id INTEGER PRIMARY KEY, i INT, r REAL, t TEXT, b BLOB, a ANY) STRICT",
      "INSERT INTO st VALUES (1, '42', 3, 99, X'ABCD', '123')",
      "INSERT INTO st VALUES (2, 42.0, '2.5', 1.5, NULL, 456)",
      "SELECT id, typeof(i), i, typeof(r), r, typeof(t), t, typeof(b), typeof(a), a FROM st "
      "ORDER BY id",
      "INSERT INTO st(id, i) VALUES (3, 'not_int')",
      "INSERT OR IGNORE INTO st(id, i) VALUES (3, 'not_int')",
      "INSERT INTO st(id, r) VALUES (3, 'not_real')",
      "INSERT INTO st(id, t) VALUES (3, X'0102')",
      "INSERT INTO st(id, b) VALUES (3, 'not_blob')",
      "UPDATE st SET i = 'bad' WHERE id = 1",
      "CREATE TABLE spk(k INT PRIMARY KEY, v TEXT) STRICT",
      "INSERT INTO spk VALUES (NULL, 'x')",
      "INSERT INTO spk VALUES (1, 'ok')",
      // 2. UPSERT: DO NOTHING, DO UPDATE with excluded.*, AS alias, WHERE, chained clauses.
      "CREATE TABLE kv(k TEXT PRIMARY KEY, v INT, hits INT DEFAULT 1)",
      "INSERT INTO kv VALUES ('a', 10, 1), ('b', 20, 1)",
      "INSERT INTO kv VALUES ('a', 99, 1), ('c', 30, 1) ON CONFLICT DO NOTHING",
      "SELECT k, v, hits FROM kv ORDER BY k",
      "INSERT INTO kv AS cur VALUES ('a', 5, 1), ('b', 100, 1), ('d', 40, 1) "
      "ON CONFLICT(k) DO UPDATE SET v = cur.v + excluded.v, hits = cur.hits + 1 "
      "WHERE excluded.v > cur.v",
      "SELECT k, v, hits FROM kv ORDER BY k",
      "CREATE TABLE items(id INTEGER PRIMARY KEY, code TEXT UNIQUE, qty INT)",
      "INSERT INTO items VALUES (1, 'X', 10), (2, 'Y', 20)",
      "INSERT INTO items VALUES (1, 'Z', 5), (3, 'Y', 99), (4, 'W', 40) "
      "ON CONFLICT(id) DO UPDATE SET qty = items.qty + excluded.qty "
      "ON CONFLICT(code) DO NOTHING",
      "SELECT id, code, qty FROM items ORDER BY id",
      "CREATE TABLE comp(id INTEGER PRIMARY KEY, a INT, b TEXT COLLATE NOCASE, cnt INT, "
      "UNIQUE(a, b))",
      "INSERT INTO comp VALUES (1, 10, 'Hello', 1)",
      "INSERT INTO comp VALUES (2, 10, 'HELLO', 5), (3, 20, 'World', 1) "
      "ON CONFLICT(b COLLATE nocase, a) DO UPDATE SET cnt = comp.cnt + excluded.cnt",
      "SELECT id, a, b, cnt FROM comp ORDER BY id",
      "CREATE TABLE plain(a INT, b INT)",
      "INSERT INTO plain VALUES (1, 2) ON CONFLICT(a) DO NOTHING",
      // 3. STRICT + UPSERT interaction: datatype error must NOT trigger ON CONFLICT DO NOTHING!
      "INSERT INTO spk VALUES (1, X'01') ON CONFLICT(k) DO NOTHING",
      // 4. RETURNING on INSERT, UPDATE, DELETE, UPSERT, views, and error boundaries.
      "CREATE TABLE rt(id INTEGER PRIMARY KEY, name TEXT, score INT DEFAULT 10)",
      "INSERT INTO rt(name) VALUES ('a'), ('b') RETURNING id, name AS label, score * 2",
      "UPDATE rt SET score = score + 5 RETURNING *",
      "INSERT INTO rt VALUES (1, 'ig', 100), (2, 'skip', 5), (3, 'c', 30) "
      "ON CONFLICT(id) DO UPDATE SET score = excluded.score WHERE excluded.score > rt.score "
      "RETURNING id, name, score",
      "DELETE FROM rt WHERE id <= 2 RETURNING id, name, (SELECT COUNT(*) FROM rt)",
      "CREATE VIEW rtv AS SELECT id, name FROM rt",
      "CREATE TRIGGER rtv_ins INSTEAD OF INSERT ON rtv BEGIN "
      "INSERT INTO rt(id, name, score) VALUES (NEW.id, NEW.name, 77); END",
      "INSERT INTO rtv VALUES (20, 'vrow') RETURNING id, name",
      "SELECT id, name, score FROM rt ORDER BY id",
      "INSERT INTO rt VALUES (30, 'x', 1) RETURNING rt.*",
      "INSERT INTO rt VALUES (30, 'x', 1) RETURNING COUNT(*)",
      "INSERT INTO rt VALUES (30, 'x', 1) RETURNING sum(score) OVER ()",
      "CREATE TRIGGER bad_ret AFTER INSERT ON rt BEGIN INSERT INTO rt VALUES (99, 'z', 1) "
      "RETURNING id; END",
      // 5. Adversarial review differential parity suite (C1-C7, H1-H5, M2).
      "CREATE TABLE adv_s(id INTEGER PRIMARY KEY, x INT, CHECK(x > -999999)) STRICT",
      "INSERT INTO adv_s VALUES (1, 10), (2, 20)",
      "BEGIN",
      "UPDATE adv_s SET x = CASE WHEN id = 1 THEN 100 ELSE 'bad' END",
      "SELECT id, x FROM adv_s ORDER BY id",
      "COMMIT",
      "CREATE TABLE adv_sn(a INT NOT NULL, b INT) STRICT",
      "INSERT OR IGNORE INTO adv_sn VALUES (NULL, 'bad')",
      "CREATE TABLE adv_ord(id INTEGER PRIMARY KEY, code TEXT UNIQUE, val INT)",
      "INSERT INTO adv_ord VALUES (1, 'A', 10), (2, 'B', 20)",
      "INSERT INTO adv_ord VALUES (1, 'B', 99) "
      "ON CONFLICT(code) DO UPDATE SET val = 200 ON CONFLICT(id) DO UPDATE SET val = 100",
      "SELECT id, code, val FROM adv_ord ORDER BY id",
      "INSERT INTO adv_ord VALUES (1, 'B', 99) ON CONFLICT(code) DO UPDATE SET val = 300",
      "SELECT id, code, val FROM adv_ord ORDER BY id",
      "CREATE TABLE adv_excl(id INTEGER PRIMARY KEY, v TEXT)",
      "INSERT INTO adv_excl VALUES (1, 'old')",
      "INSERT INTO adv_excl VALUES ('1', 'x') ON CONFLICT(id) DO UPDATE SET v = "
      "typeof(excluded.id)",
      "SELECT id, v FROM adv_excl",
      "CREATE TABLE adv_rid(id INTEGER PRIMARY KEY, code TEXT UNIQUE, v INT)",
      "INSERT INTO adv_rid VALUES (1, 'A', 10)",
      "INSERT INTO adv_rid(code, v) VALUES ('A', 20) ON CONFLICT(code) DO UPDATE SET v = "
      "excluded.id",
      "SELECT id, code, v FROM adv_rid",
      "CREATE TABLE adv_chk(a INT UNIQUE, CHECK(rowid > 0))",
      "INSERT INTO adv_chk VALUES (10)",
      "INSERT INTO adv_chk VALUES (10) ON CONFLICT(a) DO NOTHING",
      "CREATE TABLE adv_nnr(id INTEGER PRIMARY KEY, x INT NOT NULL ON CONFLICT REPLACE DEFAULT 42)",
      "INSERT INTO adv_nnr VALUES (1, 10)",
      "INSERT INTO adv_nnr VALUES (1, NULL) ON CONFLICT(id) DO UPDATE SET x = excluded.x",
      "SELECT id, x FROM adv_nnr",
      "CREATE TABLE adv_orr(id INTEGER PRIMARY KEY, x INT NOT NULL DEFAULT 5)",
      "INSERT INTO adv_orr VALUES (1, 10)",
      "INSERT OR REPLACE INTO adv_orr VALUES (1, NULL) ON CONFLICT(id) DO NOTHING",
      "SELECT id, x FROM adv_orr",
      "CREATE TABLE adv_ret(id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE, n INT)",
      "INSERT INTO adv_ret VALUES (1, 'Alice', 10)",
      "DELETE FROM adv_ret WHERE id = 1 RETURNING rowid, name = 'alice', n = '10', (SELECT "
      "COUNT(*) FROM adv_ret)",
      "CREATE TABLE adv_mm(id INTEGER PRIMARY KEY, a INT, b INT)",
      "INSERT INTO adv_mm VALUES (1, 3, 7) RETURNING min(a, b), max(a, b)",
      "INSERT INTO adv_mm VALUES (2, 1, 2) RETURNING count(*) IS NOT NULL",
      "DELETE FROM adv_mm WHERE id = 1 RETURNING (SELECT id FROM adv_mm WHERE id = 1) IS NULL",
      "CREATE TABLE adv_sb(id INTEGER PRIMARY KEY, x INT) STRICT",
      "CREATE TRIGGER adv_sb_bi BEFORE INSERT ON adv_sb BEGIN SELECT RAISE(IGNORE); END",
      "INSERT INTO adv_sb VALUES (1, 'bad')",
      "CREATE TABLE adv_dv(a INT PRIMARY KEY DEFAULT 1)",
      "INSERT INTO adv_dv DEFAULT VALUES ON CONFLICT DO NOTHING",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id) DO UPDATE SET val = sum(val)",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id) DO UPDATE SET val = count(*) OVER ()",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id) WHERE nonexistent = 1 DO NOTHING",
      "INSERT INTO adv_ord VALUES (9, 'X', 1) ON CONFLICT(id) DO UPDATE SET val = 1 WHERE "
      "nonexistent = 1",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id COLLATE nocase) DO NOTHING",
      "CREATE TABLE adv_qp(a INT, b INT)",
      "CREATE UNIQUE INDEX adv_qp_u ON adv_qp(\"a\")",
      "INSERT INTO adv_qp VALUES (1, 2)",
      "INSERT INTO adv_qp VALUES (1, 3) ON CONFLICT(a) WHERE b > 0 DO NOTHING",
      "SELECT a, b FROM adv_qp",
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE adv_fkp(id INTEGER PRIMARY KEY)",
      "CREATE TABLE adv_fkc(id INTEGER PRIMARY KEY, pid INT REFERENCES adv_fkp(id) ON DELETE "
      "CASCADE)",
      "INSERT INTO adv_fkp VALUES (1)",
      "INSERT INTO adv_fkc VALUES (10, 1)",
      "DELETE FROM adv_fkp WHERE id = 1 RETURNING id, (SELECT COUNT(*) FROM adv_fkc)",
      "CREATE TABLE adv_bd(id INTEGER PRIMARY KEY, x INT)",
      "INSERT INTO adv_bd VALUES (1, 10)",
      "CREATE TRIGGER adv_bd_tr BEFORE DELETE ON adv_bd BEGIN UPDATE adv_bd SET x = 99 WHERE id = "
      "OLD.id; END",
      "DELETE FROM adv_bd WHERE id = 1 RETURNING id, x",
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};

    struct StepOutcome {
      bool ok = false;
      std::string error{};
      std::vector<std::string> rows{};
      std::uint64_t changes = 0;
      bool autocommit = true;
    };

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep_rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                             &stmt, nullptr);
      if (prep_rc != SQLITE_OK || stmt == nullptr) {
        out.error = sqlite3_errmsg(sqlite.get());
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int cols = sqlite3_column_count(stmt);
      int step_rc = SQLITE_ROW;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        out.rows.push_back(std::move(line));
      }
      if (step_rc != SQLITE_DONE) {
        out.error = sqlite3_errmsg(sqlite.get());
      }
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        if (!prepared.has_value()) {
          out.error = prepared.error().ToString();
        }
        out.changes = modern.changes();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          out.error = step.error().ToString();
          break;
        }
        if (*step != modern_sqlite::WriteStep::Row) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          line.append(FormatModernCell(row[c]));
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.changes = modern.changes();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string& sql = statements[idx];
      const auto modern_outcome = run_modern(sql);
      const auto sqlite_outcome = run_sqlite(sql);
      if (modern_outcome.ok != sqlite_outcome.ok) {
        throw std::runtime_error{
            "upsert-returning-strict differential ok mismatch at #" + std::to_string(idx) + " (" +
            sql + "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"upsert-returning-strict differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        std::string mrows;
        for (const auto& r : modern_outcome.rows) {
          mrows += "[" + r + "]";
        }
        std::string srows;
        for (const auto& r : sqlite_outcome.rows) {
          srows += "[" + r + "]";
        }
        throw std::runtime_error{"upsert-returning-strict differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=" + mrows +
                                 " sqlite=" + srows};
      }
      const bool is_dml =
          sql.starts_with("INSERT") || sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (modern_outcome.ok && is_dml && modern_outcome.changes != sqlite_outcome.changes) {
        throw std::runtime_error{"upsert-returning-strict differential changes mismatch at #" +
                                 std::to_string(idx) + " (" + sql +
                                 "): modern=" + std::to_string(modern_outcome.changes) +
                                 " sqlite=" + std::to_string(sqlite_outcome.changes)};
      }
    }
  }

  // Forward interoperability: pinned SQLite opens Modern-created DB and passes integrity_check.
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
  }

  // Reverse interoperability: SQLite creates STRICT table, Modern runs UPSERT + RETURNING,
  // SQLite verifies integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rst(id INTEGER PRIMARY KEY, val INT) STRICT;"
                  "INSERT INTO rst VALUES (1, 10);");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    auto prep = TakeValue(modern.Prepare(modern_sqlite::Utf8View{
        "INSERT INTO rst VALUES (1, 5), (2, 20) "
        "ON CONFLICT(id) DO UPDATE SET val = rst.val + excluded.val RETURNING *"}));
    std::vector<std::string> returned;
    while (true) {
      const auto step = TakeValue(prep.statement->Step());
      if (step == modern_sqlite::WriteStep::Done) {
        break;
      }
      const auto r = prep.statement->row();
      returned.push_back(FormatModernCell(r[0]) + "|" + FormatModernCell(r[1]));
    }
    if (const auto fin = prep.statement->Finalize(); !fin.has_value()) {
      throw std::runtime_error{fin.error().ToString()};
    }
    if (returned != (std::vector<std::string>{"I:1|I:15", "I:2|I:20"})) {
      throw std::runtime_error{"upsert-returning-strict reverse interop returning mismatch"};
    }
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||val,',') FROM (SELECT id, val FROM "
                  "rst ORDER BY id)") != "1:15,2:20") {
      throw std::runtime_error{"upsert-returning-strict reverse interop rows mismatch"};
    }
  }
}

void VerifyGeneratedColumnsDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements{
      // 1. CREATE TABLE validation boundaries.
      "CREATE TABLE gbad1(g INT GENERATED ALWAYS AS (1))",
      "CREATE TABLE gbad2(a INT, g INT AS (a+1) PRIMARY KEY)",
      "CREATE TABLE gbad3(a INT, g INT AS (a+1), PRIMARY KEY(a, g))",
      "CREATE TABLE gbad4(a INT, g INT DEFAULT 5 AS (a+1))",
      "CREATE TABLE gbad5(a INT, g INT AS (a+1) DEFAULT 5)",
      "CREATE TABLE gbad6(a INT, g INT AS (random()))",
      "CREATE TABLE gbad7(a INT, g TEXT AS (CURRENT_TIMESTAMP))",
      "CREATE TABLE gbad8(a INT, g INT AS (rowid + 1))",
      "CREATE TABLE gbad9(a INT, g INT AS (gbad9.a + 1))",
      "CREATE TABLE gbad10(a INT, g INT AS ((SELECT 1)))",
      "CREATE TABLE gbad11(a INT, g INT AS (a+1) INVALID_STORAGE)",
      // 2. Interleaved ordinary, VIRTUAL, STORED columns + forward references + DEFAULT VALUES.
      "CREATE TABLE gt("
      "  id INTEGER PRIMARY KEY,"
      "  v_fwd INT GENERATED ALWAYS AS (s_sum + 10),"
      "  a INT DEFAULT 2,"
      "  v_dbl INT AS (a * 2) VIRTUAL,"
      "  b TEXT COLLATE NOCASE,"
      "  s_sum INT GENERATED ALWAYS AS (a + v_dbl) STORED,"
      "  v_lbl TEXT AS (b || ':' || s_sum) VIRTUAL"
      ")",
      "INSERT INTO gt VALUES (1, 5, 'Hi'), (2, 10, 'Ok')",
      "INSERT INTO gt(a, b) VALUES (3, 'Auto')",
      "INSERT INTO gt DEFAULT VALUES",
      "INSERT INTO gt(id, a, v_dbl) VALUES (9, 1, 2)",
      "INSERT INTO gt(id, a, s_sum) VALUES (9, 1, 2)",
      "UPDATE gt SET v_dbl = 99 WHERE id = 1",
      "UPDATE gt SET s_sum = 99 WHERE id = 1",
      "SELECT * FROM gt ORDER BY id",
      "UPDATE gt SET a = v_dbl + 1, b = 'Upd' WHERE v_fwd = 25",
      "SELECT id, v_fwd, a, v_dbl, b, s_sum, v_lbl FROM gt ORDER BY id",
      // 3. LEFT JOIN null-row semantics (COALESCE in virtual column must become NULL on miss).
      "CREATE TABLE gl(id INTEGER PRIMARY KEY)",
      "CREATE TABLE gr(id INTEGER PRIMARY KEY, x INT, "
      "  v INT AS (COALESCE(x, 42)) VIRTUAL, s INT AS (COALESCE(x, 77)) STORED)",
      "INSERT INTO gl VALUES (1), (2)",
      "INSERT INTO gr(id, x) VALUES (1, NULL)",
      "SELECT gl.id, gr.v, gr.s FROM gl LEFT JOIN gr ON gl.id = gr.id ORDER BY gl.id",
      // 4. Two-pass NOT NULL ON CONFLICT REPLACE, CHECK, UNIQUE, CREATE INDEX on VIRTUAL & STORED.
      "CREATE TABLE gci("
      "  id INTEGER PRIMARY KEY,"
      "  a INT NOT NULL ON CONFLICT REPLACE DEFAULT 5,"
      "  g_virt INT AS (a * 10) VIRTUAL NOT NULL CHECK (g_virt >= 0),"
      "  g_stor TEXT AS ('k' || a) STORED UNIQUE"
      ")",
      "INSERT INTO gci(id, a) VALUES (1, NULL), (2, 7)",
      "SELECT * FROM gci ORDER BY id",
      "INSERT INTO gci(id, a) VALUES (3, -1)",
      "INSERT INTO gci(id, a) VALUES (3, 5)",
      "CREATE UNIQUE INDEX idx_gci_virt ON gci(g_virt)",
      "CREATE INDEX idx_gci_stor ON gci(g_stor)",
      "SELECT id, g_virt FROM gci WHERE g_virt = 70",
      "SELECT id, g_stor FROM gci WHERE g_stor = 'k5'",
      "UPDATE gci SET a = 8 WHERE id = 2",
      "SELECT * FROM gci ORDER BY id",
      "DELETE FROM gci WHERE id = 1",
      "SELECT * FROM gci ORDER BY id",
      // 5. STRICT tables with generated columns.
      "CREATE TABLE gst("
      "  id INTEGER PRIMARY KEY,"
      "  a TEXT,"
      "  v_int INT AS (a) VIRTUAL,"
      "  s_real REAL AS (length(a)) STORED"
      ") STRICT",
      "INSERT INTO gst(id, a) VALUES (1, '123')",
      "SELECT id, a, v_int, typeof(v_int), s_real, typeof(s_real) FROM gst",
      "INSERT INTO gst(id, a) VALUES (2, 'not_int')",
      // 6. Triggers (BEFORE/AFTER/UPDATE OF), FKs, UPSERT, RETURNING.
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE glog(msg TEXT)",
      "CREATE TABLE gu("
      "  id INTEGER PRIMARY KEY,"
      "  a INT,"
      "  v INT AS (a * 2) VIRTUAL,"
      "  s INT AS (a + 1) STORED UNIQUE"
      ")",
      "CREATE TRIGGER gu_ai AFTER INSERT ON gu BEGIN "
      "INSERT INTO glog VALUES ('i:' || NEW.id || ':' || NEW.v || ':' || NEW.s); END",
      "CREATE TRIGGER gu_au_gen AFTER UPDATE OF v ON gu BEGIN "
      "INSERT INTO glog VALUES ('gen_should_not_fire'); END",
      "CREATE TRIGGER gu_au_base AFTER UPDATE OF a ON gu BEGIN "
      "INSERT INTO glog VALUES ('u:' || OLD.v || '->' || NEW.v || ',' || NEW.s); END",
      "INSERT INTO gu(id, a) VALUES (1, 5), (2, 10) RETURNING *",
      "INSERT INTO gu(id, a) VALUES (99, 5) "
      "ON CONFLICT(s) DO UPDATE SET a = excluded.v + gu.v RETURNING id, a, v, s",
      "INSERT INTO gu(id, a) VALUES (1, 9) ON CONFLICT(id) DO UPDATE SET v = 5",
      "SELECT msg FROM glog",
      "CREATE TABLE gchild(id INTEGER PRIMARY KEY, ref_s INT REFERENCES gu(s) ON UPDATE CASCADE)",
      "INSERT INTO gchild VALUES (1, 21)",
      "INSERT INTO gchild VALUES (2, 999)",
      "UPDATE gu SET a = 30 WHERE id = 1",
      "SELECT id, ref_s FROM gchild",
      // 7. Cycle detection at CREATE TABLE time.
      "CREATE TABLE gcyc1(a INT, b INT AS (b + 1))",
      "CREATE TABLE gcyc2(a INT, b INT AS (c + 1), c INT AS (b + 1))",
      // 8. Adversarial review parity suite (#1-#8, correlated subquery, window functions).
      "CREATE TABLE adv_r1(id INTEGER PRIMARY KEY, v INT AS (a * 2) VIRTUAL, a INT UNIQUE)",
      "INSERT INTO adv_r1(id, a) VALUES (1, 10)",
      "INSERT OR REPLACE INTO adv_r1(id, a) VALUES (2, 10)",
      "SELECT * FROM adv_r1",
      "CREATE TABLE adv_r2(id INTEGER PRIMARY KEY, a INT, v INT AS (a * 2) VIRTUAL UNIQUE)",
      "INSERT INTO adv_r2(id, a) VALUES (1, 5), (2, 7)",
      "INSERT OR REPLACE INTO adv_r2(id, a) VALUES (3, 5)",
      "UPDATE OR REPLACE adv_r2 SET a = 7 WHERE id = 3",
      "SELECT * FROM adv_r2 ORDER BY id",
      "CREATE TABLE adv_rv(a REAL, v TEXT AS (a || '') VIRTUAL)",
      "INSERT INTO adv_rv(a) VALUES (5), (6)",
      "CREATE INDEX idx_adv_rv ON adv_rv(v)",
      "SELECT a, v FROM adv_rv ORDER BY a",
      "UPDATE adv_rv SET a = 8 WHERE a = 5",
      "DELETE FROM adv_rv WHERE a = 6",
      "SELECT a, v FROM adv_rv",
      "PRAGMA foreign_keys = OFF",
      "CREATE TABLE adv_fkp(id INTEGER PRIMARY KEY)",
      "CREATE TABLE adv_fkc(v INT AS (a * 2) VIRTUAL, a INT, pid INT REFERENCES adv_fkp(id))",
      "INSERT INTO adv_fkc(a, pid) VALUES (5, 999)",
      "PRAGMA foreign_key_check(adv_fkc)",
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE adv_j1(a INT, v INT AS (a * 2) VIRTUAL)",
      "CREATE TABLE adv_j2(b INT, v INT AS (b * 2) VIRTUAL)",
      "INSERT INTO adv_j1 VALUES (1), (2)",
      "INSERT INTO adv_j2 VALUES (2), (3)",
      "SELECT * FROM adv_j1 FULL OUTER JOIN adv_j2 USING (v) ORDER BY v",
      "SELECT * FROM adv_j1 RIGHT JOIN adv_j2 USING (v) ORDER BY v",
      "CREATE TABLE adv_emp(a INT, v1 INT AS (42) VIRTUAL, v2 INT AS (COALESCE(a, 99)) VIRTUAL)",
      "SELECT v1, v2, COUNT(*) FROM adv_emp",
      "CREATE TABLE adv_est(a INT, v INT AS ('not_an_int') VIRTUAL) STRICT",
      "SELECT * FROM adv_est WHERE v = 1",
      "CREATE TABLE adv_bl(a INT, g1 INT AS (true) VIRTUAL, g2 INT AS (a IS TRUE) STORED, "
      "g3 INT AS (a = false) VIRTUAL)",
      "INSERT INTO adv_bl(a) VALUES (0), (1)",
      "SELECT a, g1, g2, g3 FROM adv_bl ORDER BY a",
      "CREATE TABLE adv_bi(id INTEGER PRIMARY KEY, g INT AS (id * 10) STORED)",
      "CREATE TABLE adv_bilog(x INT, y INT)",
      "CREATE TRIGGER adv_bi_tr BEFORE INSERT ON adv_bi BEGIN "
      "INSERT INTO adv_bilog VALUES (NEW.id, NEW.g); END",
      "INSERT INTO adv_bi DEFAULT VALUES",
      "SELECT x, y FROM adv_bilog",
      "SELECT id, g FROM adv_bi",
      "CREATE TABLE adv_st1(id INTEGER PRIMARY KEY, "
      "  g TEXT AS (CASE WHEN id IS NULL THEN 123 ELSE 'id=' || id END) STORED) STRICT",
      "INSERT INTO adv_st1 DEFAULT VALUES RETURNING id, g",
      "CREATE TABLE adv_st2(a TEXT NOT NULL ON CONFLICT REPLACE DEFAULT '123', "
      "  v INT AS (COALESCE(a, 'bad')) VIRTUAL) STRICT",
      "INSERT INTO adv_st2(a) VALUES (NULL) RETURNING a, v",
      "CREATE TABLE adv_st3(a TEXT NOT NULL ON CONFLICT REPLACE DEFAULT '123', "
      "  v INT AS (a) VIRTUAL) STRICT",
      "INSERT INTO adv_st3(a) VALUES (NULL) RETURNING a, v",
      "CREATE TABLE adv_dqs(a INT, g TEXT AS (a || \"suffix\"))",
      "INSERT INTO adv_dqs(a) VALUES (7)",
      "SELECT a, g FROM adv_dqs",
      "CREATE TABLE adv_wv(id INTEGER PRIMARY KEY, a INT, v INT AS (a * 3) VIRTUAL)",
      "INSERT INTO adv_wv(id, a) VALUES (1, 2), (2, 5), (3, 4)",
      "SELECT id, v, SUM(v) OVER (ORDER BY id) FROM adv_wv ORDER BY id",
      "SELECT id, v, (SELECT adv_wv.v) FROM adv_wv ORDER BY id",
      "ANALYZE",
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};

    struct StepOutcome {
      bool ok = false;
      std::string error{};
      std::vector<std::string> rows{};
      std::uint64_t changes = 0;
      bool autocommit = true;
    };

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep_rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                             &stmt, nullptr);
      if (prep_rc != SQLITE_OK || stmt == nullptr) {
        out.error = sqlite3_errmsg(sqlite.get());
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int cols = sqlite3_column_count(stmt);
      int step_rc = SQLITE_ROW;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        out.rows.push_back(std::move(line));
      }
      if (step_rc != SQLITE_DONE) {
        out.error = sqlite3_errmsg(sqlite.get());
      }
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        if (!prepared.has_value()) {
          out.error = prepared.error().ToString();
        }
        out.changes = modern.changes();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          out.error = step.error().ToString();
          break;
        }
        if (*step != modern_sqlite::WriteStep::Row) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          line.append(FormatModernCell(row[c]));
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.changes = modern.changes();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string& sql = statements[idx];
      const auto modern_outcome = run_modern(sql);
      const auto sqlite_outcome = run_sqlite(sql);
      if (modern_outcome.ok != sqlite_outcome.ok) {
        throw std::runtime_error{
            "generated-columns differential ok mismatch at #" + std::to_string(idx) + " (" + sql +
            "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"generated-columns differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        std::string mrows;
        for (const auto& r : modern_outcome.rows) {
          mrows += "[" + r + "]";
        }
        std::string srows;
        for (const auto& r : sqlite_outcome.rows) {
          srows += "[" + r + "]";
        }
        throw std::runtime_error{"generated-columns differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=" + mrows +
                                 " sqlite=" + srows};
      }
      const bool is_dml =
          sql.starts_with("INSERT") || sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (modern_outcome.ok && is_dml && modern_outcome.changes != sqlite_outcome.changes) {
        throw std::runtime_error{"generated-columns differential changes mismatch at #" +
                                 std::to_string(idx) + " (" + sql +
                                 "): modern=" + std::to_string(modern_outcome.changes) +
                                 " sqlite=" + std::to_string(sqlite_outcome.changes)};
      }
    }
  }

  // Forward interoperability: pinned SQLite opens Modern-created DB and passes integrity_check.
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
  }

  // Reverse interoperability: SQLite creates tables with VIRTUAL/STORED columns (including
  // WITHOUT ROWID read), Modern reads & mutates, SQLite verifies integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rg(id INTEGER PRIMARY KEY, v INT AS (a*2) VIRTUAL, a INT, "
                  "  s INT AS (a+10) STORED);"
                  "CREATE INDEX rg_v ON rg(v);"
                  "CREATE INDEX rg_s ON rg(s);"
                  "INSERT INTO rg(id, a) VALUES (1, 3), (2, 4);"
                  "CREATE TABLE rreal(a REAL, v TEXT AS (a || '') VIRTUAL);"
                  "CREATE INDEX rreal_v ON rreal(v);"
                  "INSERT INTO rreal(a) VALUES (5), (6);"
                  "CREATE TABLE rshort(id INTEGER PRIMARY KEY, v INT AS (a * 2) VIRTUAL, a INT);"
                  "INSERT INTO rshort(id, a) VALUES (1, 10);"
                  "ALTER TABLE rshort ADD COLUMN b TEXT DEFAULT 'def';"
                  "CREATE TABLE wr(k TEXT PRIMARY KEY, v INT AS (length(k)) VIRTUAL, "
                  "  s TEXT AS (upper(k)) STORED) WITHOUT ROWID;"
                  "INSERT INTO wr(k) VALUES ('abc'), ('defg');");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    auto read_wr =
        TakeValue(modern.Prepare(modern_sqlite::Utf8View{"SELECT k, v, s FROM wr ORDER BY k"}));
    std::vector<std::string> wr_rows;
    while (true) {
      const auto step = TakeValue(read_wr.statement->Step());
      if (step == modern_sqlite::WriteStep::Done) {
        break;
      }
      const auto r = read_wr.statement->row();
      wr_rows.push_back(FormatModernCell(r[0]) + "|" + FormatModernCell(r[1]) + "|" +
                        FormatModernCell(r[2]));
    }
    if (const auto fin = read_wr.statement->Finalize(); !fin.has_value()) {
      throw std::runtime_error{fin.error().ToString()};
    }
    if (wr_rows != (std::vector<std::string>{"T:abc|I:3|T:ABC", "T:defg|I:4|T:DEFG"})) {
      throw std::runtime_error{"generated-columns WITHOUT ROWID reverse read mismatch"};
    }
    // Verify shorter record (ALTER TABLE ADD COLUMN) with interspersed VIRTUAL column.
    auto read_short =
        TakeValue(modern.Prepare(modern_sqlite::Utf8View{"SELECT id, v, a, b FROM rshort"}));
    std::vector<std::string> short_rows;
    while (true) {
      const auto step = TakeValue(read_short.statement->Step());
      if (step == modern_sqlite::WriteStep::Done) {
        break;
      }
      const auto r = read_short.statement->row();
      short_rows.push_back(FormatModernCell(r[0]) + "|" + FormatModernCell(r[1]) + "|" +
                           FormatModernCell(r[2]) + "|" + FormatModernCell(r[3]));
    }
    if (const auto fin = read_short.statement->Finalize(); !fin.has_value()) {
      throw std::runtime_error{fin.error().ToString()};
    }
    if (short_rows != (std::vector<std::string>{"I:1|I:20|I:10|T:def"})) {
      throw std::runtime_error{"generated-columns shorter record reverse read mismatch"};
    }
    ExecuteModern(modern, "INSERT INTO rg(id, a) VALUES (3, 5)");
    ExecuteModern(modern, "UPDATE rg SET a = 9 WHERE id = 1");
    ExecuteModern(modern, "DELETE FROM rg WHERE id = 2");
    // Reverse REAL + indexed VIRTUAL column: CREATE INDEX backfill + DELETE + UPDATE.
    ExecuteModern(modern, "CREATE INDEX rreal_v2 ON rreal(v)");
    ExecuteModern(modern, "DELETE FROM rreal WHERE a = 5");
    ExecuteModern(modern, "UPDATE rreal SET a = 9 WHERE a = 6");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||v||':'||a||':'||s,',') FROM "
                  "(SELECT id, v, a, s FROM rg ORDER BY id)") != "1:18:9:19,3:10:5:15") {
      throw std::runtime_error{"generated-columns reverse interop rows mismatch"};
    }
  }
}

void VerifyAlterTableDifferential(const std::filesystem::path& modern_path,
                                  const std::filesystem::path& sqlite_path,
                                  const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements{
      // 1. RENAME TABLE with indexes, autoindex, AUTOINCREMENT, FKs, views, CTEs, triggers.
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE p(id INTEGER PRIMARY KEY AUTOINCREMENT, code TEXT UNIQUE, val INT)",
      "CREATE INDEX idx_p_val ON p(val)",
      "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON UPDATE CASCADE)",
      "CREATE TABLE alog(msg TEXT)",
      "CREATE VIEW vp AS SELECT p.id, p.code, val FROM p WHERE p.val > 0",
      "CREATE VIEW vcte AS WITH p AS (SELECT 77 AS id) SELECT id FROM p",
      "CREATE TRIGGER tp_ai AFTER INSERT ON p BEGIN INSERT INTO alog VALUES ('i:' || NEW.code); "
      "END",
      "CREATE TRIGGER tc_ai AFTER INSERT ON c BEGIN UPDATE p SET val = val + 1 WHERE p.id = "
      "NEW.pid; END",
      "INSERT INTO p(code, val) VALUES ('a', 10), ('b', 20)",
      "INSERT INTO c VALUES (1, 1)",
      "ANALYZE",
      "ALTER TABLE p RENAME TO items",
      "SELECT * FROM p",
      "SELECT id, code, val FROM items ORDER BY id",
      "SELECT id, code, val FROM vp ORDER BY id",
      "SELECT id FROM vcte",
      "INSERT INTO items(code, val) VALUES ('c', 30)",
      "INSERT INTO c VALUES (2, 3)",
      "INSERT INTO c VALUES (3, 999)",
      "SELECT id, code, val FROM items ORDER BY id",
      "SELECT msg FROM alog",
      "ALTER TABLE items RENAME TO \"select\"",
      "SELECT id, code, val FROM \"select\" ORDER BY id",
      "SELECT id, code, val FROM vp ORDER BY id",
      // Rename rejections.
      "ALTER TABLE nope RENAME TO x",
      "ALTER TABLE vp RENAME TO vp2",
      "ALTER TABLE sqlite_sequence RENAME TO s2",
      "ALTER TABLE \"select\" RENAME TO sqlite_bad",
      "ALTER TABLE \"select\" RENAME TO c",
      "ALTER TABLE \"select\" RENAME TO idx_p_val",
      "ALTER TABLE \"select\" RENAME TO \"SELECT\"",
      // 2. ADD COLUMN with constraints, virtual generated, empty vs non-empty, STRICT.
      "CREATE TABLE at1(a INT, b TEXT, PRIMARY KEY(a), CHECK(a > 0))",
      "INSERT INTO at1 VALUES (1, 'one'), (2, 'two')",
      "ALTER TABLE at1 ADD COLUMN c INT DEFAULT 42",
      "ALTER TABLE at1 ADD d TEXT DEFAULT 'hi'",
      "ALTER TABLE at1 ADD COLUMN v INT AS (a * 10 + c) VIRTUAL",
      "SELECT a, b, c, d, v FROM at1 ORDER BY a",
      "ALTER TABLE at1 ADD COLUMN nn INT NOT NULL",
      "ALTER TABLE at1 ADD COLUMN nn2 INT NOT NULL DEFAULT NULL",
      "ALTER TABLE at1 ADD COLUMN st INT AS (a + 1) STORED",
      "ALTER TABLE at1 ADD COLUMN ts TEXT DEFAULT CURRENT_TIMESTAMP",
      "ALTER TABLE at1 ADD COLUMN bad_ck INT DEFAULT -1 CHECK(bad_ck > 0)",
      "ALTER TABLE at1 ADD COLUMN bad_v INT AS (NULL) VIRTUAL NOT NULL",
      "CREATE TABLE at_empty(a INT)",
      "ALTER TABLE at_empty ADD COLUMN nn INT NOT NULL",
      "ALTER TABLE at_empty ADD COLUMN st INT AS (a + nn) STORED",
      "INSERT INTO at_empty(a, nn) VALUES (5, 7)",
      "SELECT a, nn, st FROM at_empty",
      "CREATE TABLE at_strict(id INT PRIMARY KEY) STRICT",
      "ALTER TABLE at_strict ADD COLUMN untyped",
      "ALTER TABLE at_strict ADD COLUMN bad VARCHAR",
      "ALTER TABLE at_strict ADD COLUMN ok_col INT DEFAULT 10",
      "INSERT INTO at_strict(id) VALUES (1)",
      "ALTER TABLE at_strict ADD COLUMN bad_def INT DEFAULT 'nope'",
      "ALTER TABLE at_strict ADD COLUMN bad_v INT AS ('nope') VIRTUAL",
      "ALTER TABLE at_strict ADD COLUMN good_v INT AS (id + ok_col) VIRTUAL",
      "SELECT id, ok_col, good_v FROM at_strict",
      "ALTER TABLE at_empty ADD COLUMN pk INT PRIMARY KEY",
      "ALTER TABLE at_empty ADD COLUMN uq INT UNIQUE",
      "ALTER TABLE at_empty ADD COLUMN rowid INT",
      // 3. RENAME COLUMN across CHECK, generated, index, FK, view, trigger.
      "CREATE TABLE rc(id INTEGER PRIMARY KEY, x INT CHECK(x >= 0), vx INT AS (x * 2) VIRTUAL, "
      "  sx INT AS (x + 1) STORED, UNIQUE(x))",
      "CREATE INDEX idx_rc_x ON rc(x)",
      "CREATE TABLE rc_child(id INTEGER PRIMARY KEY, rx INT REFERENCES rc(x))",
      "CREATE TABLE rc_log(msg TEXT)",
      "CREATE VIEW v_rc AS SELECT id, x, rc.x + 1 AS p1, vx, sx FROM rc",
      "CREATE TRIGGER tr_rc AFTER UPDATE OF x ON rc WHEN NEW.x > OLD.x BEGIN "
      "INSERT INTO rc_log VALUES (OLD.x || '->' || NEW.x); END",
      "INSERT INTO rc(id, x) VALUES (1, 5)",
      "INSERT INTO rc_child VALUES (1, 5)",
      "ALTER TABLE rc RENAME COLUMN x TO y",
      "SELECT id, y, p1, vx, sx FROM v_rc",
      "SELECT id, y, vx, sx FROM rc",
      "UPDATE rc SET y = 8 WHERE id = 1",
      "DELETE FROM rc_child",
      "UPDATE rc SET y = 9 WHERE id = 1",
      "SELECT msg FROM rc_log",
      "ALTER TABLE rc RENAME y TO Y",
      "SELECT Y FROM rc",
      "CREATE TABLE ru1(k INT, a INT)",
      "CREATE TABLE ru2(k INT, b INT)",
      "CREATE VIEW vru AS SELECT * FROM ru1 JOIN ru2 USING (k)",
      "ALTER TABLE ru1 RENAME COLUMN k TO k2",
      "ALTER TABLE rc RENAME COLUMN missing TO z",
      "ALTER TABLE rc RENAME COLUMN Y TO rowid",
      // 4. DROP COLUMN (virtual, ordinary, stored, last col before CHECK, rejections).
      "CREATE TABLE dc(id INTEGER PRIMARY KEY, a INT, v INT AS (a * 2) VIRTUAL, "
      "  b TEXT CHECK(length(b) > 0), s INT AS (a + 5) STORED, c INT, CHECK(a >= 0))",
      "INSERT INTO dc(id, a, b, c) VALUES (1, 10, 'x', 100), (2, 20, 'yy', 200)",
      "ALTER TABLE dc ADD COLUMN d TEXT DEFAULT 'def'",
      "INSERT INTO dc(id, a, b, c, d) VALUES (3, 30, 'zzz', 300, 'custom')",
      "ALTER TABLE dc DROP COLUMN v",
      "ALTER TABLE dc DROP b",
      "ALTER TABLE dc DROP COLUMN s",
      "ALTER TABLE dc DROP COLUMN d",
      "SELECT id, a, c FROM dc ORDER BY id",
      "INSERT INTO dc(id, a, c) VALUES (4, -1, 0)",
      "ALTER TABLE dc DROP COLUMN id",
      "ALTER TABLE dc DROP COLUMN a",
      "CREATE TABLE dc_one(only_c INT)",
      "ALTER TABLE dc_one DROP COLUMN only_c",
      "CREATE TABLE dc_fk_tbl(id INT, pid INT, FOREIGN KEY(pid) REFERENCES \"select\"(id))",
      "ALTER TABLE dc_fk_tbl DROP COLUMN pid",
      "CREATE TABLE dc_fk_col(id INT, pid INT REFERENCES \"select\"(id))",
      "ALTER TABLE dc_fk_col DROP COLUMN pid",
      "INSERT INTO dc_fk_col VALUES (1)",
      "SELECT id FROM dc_fk_col",
      // 5. Adversarial review parity suite (#1-#15).
      "CREATE TABLE adv_s1(a INT)",
      "INSERT INTO adv_s1 VALUES (1), (2)",
      "ALTER TABLE adv_s1 ADD COLUMN b INT DEFAULT 42",
      "ALTER TABLE adv_s1 DROP COLUMN a",
      "SELECT b FROM adv_s1",
      "CREATE TABLE adv_up_a(k INT PRIMARY KEY, v INT)",
      "CREATE TABLE adv_up_b(x INT)",
      "CREATE TRIGGER adv_tr_up AFTER INSERT ON adv_up_b BEGIN "
      "INSERT INTO adv_up_a VALUES (NEW.x, 1) ON CONFLICT(k) DO UPDATE SET v = excluded.v + 1; END",
      "ALTER TABLE adv_up_b RENAME TO adv_up_b2",
      "INSERT INTO adv_up_b2 VALUES (10)",
      "SELECT k, v FROM adv_up_a",
      "CREATE TABLE\"adv_qt\"(\"a\"INT)",
      "INSERT INTO adv_qt VALUES (7)",
      "CREATE VIEW adv_qv AS SELECT\"a\"FROM\"adv_qt\"WHERE\"a\"=7",
      "CREATE VIEW adv_qv2 AS SELECT a\"al\" FROM adv_qt\"tal\"",
      "ALTER TABLE adv_qt RENAME COLUMN a TO \"b\"",
      "ALTER TABLE adv_qt RENAME TO \"adv_qt2\"",
      "SELECT b FROM adv_qt2",
      "SELECT b FROM adv_qv",
      "SELECT al FROM adv_qv2",
      "CREATE TABLE adv_dqs(a INT, b INT)",
      "INSERT INTO adv_dqs VALUES (1, 2)",
      "CREATE VIEW adv_dqs_v AS SELECT a, \"hello\" AS msg FROM adv_dqs",
      "ALTER TABLE adv_dqs RENAME TO adv_dqs2",
      "ALTER TABLE adv_dqs2 RENAME COLUMN a TO a2",
      "ALTER TABLE adv_dqs2 DROP COLUMN b",
      "SELECT a2, msg FROM adv_dqs_v",
      "CREATE TABLE adv_st_dqs(id INT, a INT, s INT AS (\"a\" + 1) STORED)",
      "ALTER TABLE adv_st_dqs DROP COLUMN a",
      "CREATE TABLE adv_ob(a INT, x INT)",
      "INSERT INTO adv_ob VALUES (1, 20), (2, 10)",
      "CREATE VIEW adv_ob_v AS SELECT x AS a FROM adv_ob ORDER BY a",
      "ALTER TABLE adv_ob RENAME COLUMN a TO b",
      "SELECT a FROM adv_ob_v",
      "CREATE TABLE adv_cmp_o(y INT)",
      "INSERT INTO adv_cmp_o VALUES (5)",
      "CREATE VIEW adv_cmp_v AS SELECT b FROM adv_ob UNION SELECT y FROM adv_cmp_o ORDER BY b",
      "ALTER TABLE adv_ob RENAME COLUMN b TO c",
      "SELECT c FROM adv_cmp_v",
      "CREATE TABLE adv_cor_t(a INT, x INT)",
      "CREATE TABLE adv_cor_o(y INT)",
      "INSERT INTO adv_cor_t VALUES (99, 1)",
      "INSERT INTO adv_cor_o VALUES (7)",
      "CREATE VIEW adv_cor_v AS SELECT adv_cor_t.x, "
      "(SELECT a FROM (SELECT y AS a FROM adv_cor_o)) AS sub FROM adv_cor_t",
      "ALTER TABLE adv_cor_t RENAME COLUMN a TO a_new",
      "SELECT x, sub FROM adv_cor_v",
      "CREATE TABLE adv_cte_t(a INT)",
      "CREATE VIEW adv_cte_v AS WITH adv_cte_t(n) AS "
      "(SELECT 1 UNION ALL SELECT n+1 FROM adv_cte_t WHERE n<3) SELECT n FROM adv_cte_t",
      "ALTER TABLE adv_cte_t RENAME TO adv_cte_t2",
      "SELECT n FROM adv_cte_v ORDER BY n",
      "CREATE TABLE adv_sj(a INT, v INT)",
      "CREATE VIEW adv_sj_v AS SELECT * FROM adv_sj t1 JOIN adv_sj t2 USING (a)",
      "ALTER TABLE adv_sj RENAME COLUMN a TO a2",
      "DROP VIEW adv_sj_v",
      "CREATE TABLE adv_nj_l(a INT, lv INT)",
      "CREATE TABLE adv_nj_r(a INT, rv INT)",
      "INSERT INTO adv_nj_l VALUES (1, 10)",
      "INSERT INTO adv_nj_r VALUES (2, 20)",
      "CREATE VIEW adv_nj_v AS SELECT a FROM adv_nj_l NATURAL JOIN adv_nj_r",
      "ALTER TABLE adv_nj_l RENAME COLUMN a TO a_l",
      "SELECT a_l FROM adv_nj_v",
      "CREATE TABLE adv_sa(a INT)",
      "INSERT INTO adv_sa VALUES (1), (2)",
      "CREATE VIEW adv_sa_v AS SELECT adv_sa.a, (SELECT MAX(adv_sa.a) FROM adv_sa AS adv_sa) AS m "
      "FROM adv_sa",
      "ALTER TABLE adv_sa RENAME TO adv_sa2",
      "SELECT a, m FROM adv_sa_v ORDER BY a",
      "CREATE TABLE adv_mx_t(a INT)",
      "CREATE TABLE adv_mx_o(b INT)",
      "INSERT INTO adv_mx_t VALUES (3)",
      "INSERT INTO adv_mx_o VALUES (4)",
      "CREATE VIEW adv_mx_v AS SELECT adv_mx_t.a, adv_mx_t.b FROM adv_mx_t JOIN adv_mx_o AS "
      "adv_mx_t",
      "ALTER TABLE adv_mx_t RENAME TO adv_mx_t2",
      "SELECT a, b FROM adv_mx_v",
      "CREATE TABLE adv_iv_t(a INT, b INT)",
      "CREATE VIEW adv_iv_v AS SELECT a, b FROM adv_iv_t",
      "CREATE TRIGGER adv_tr_iv INSTEAD OF UPDATE OF a ON adv_iv_v BEGIN SELECT 1; END",
      "ALTER TABLE adv_iv_t DROP COLUMN a",
      "ALTER TABLE adv_iv_t RENAME COLUMN a TO a2",
      "CREATE TABLE adv_iv2_t(a INT, b INT)",
      "CREATE VIEW adv_iv2_v AS SELECT a, b FROM adv_iv2_t",
      "CREATE TRIGGER adv_tr_iv2 INSTEAD OF UPDATE OF a ON adv_iv2_v BEGIN SELECT NEW.a; END",
      "ALTER TABLE adv_iv2_t RENAME COLUMN a TO a2",
      "SELECT tbl FROM sqlite_stat1 ORDER BY tbl",
      "CREATE TABLE adv_cast(a INT)",
      "INSERT INTO adv_cast VALUES (1)",
      "ALTER TABLE adv_cast ADD COLUMN b TEXT DEFAULT (CAST(5 AS TEXT))",
      "SELECT a, b, typeof(b) FROM adv_cast",
      "CREATE TABLE adv_sq(a INT, b INT, UNIQUE('a'))",
      "INSERT INTO adv_sq VALUES (1, 2)",
      "ALTER TABLE adv_sq RENAME COLUMN a TO a2",
      "SELECT a2, b FROM adv_sq",
      "ALTER TABLE adv_sq RENAME column TO b3",
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};
    struct StepOutcome {
      bool ok = false;
      std::vector<std::string> rows{};
      std::uint64_t changes = 0;
      bool autocommit = true;
      std::string error{};
    };
    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep_rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                             &stmt, nullptr);
      if (prep_rc != SQLITE_OK || stmt == nullptr) {
        out.error = sqlite3_errmsg(sqlite.get());
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int cols = sqlite3_column_count(stmt);
      int step_rc = SQLITE_ROW;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        out.rows.push_back(std::move(line));
      }
      if (step_rc != SQLITE_DONE) {
        out.error = sqlite3_errmsg(sqlite.get());
      }
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };
    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        if (!prepared.has_value()) {
          out.error = prepared.error().ToString();
        }
        out.changes = modern.changes();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          out.error = step.error().ToString();
          break;
        }
        if (*step != modern_sqlite::WriteStep::Row) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          line.append(FormatModernCell(row[c]));
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.changes = modern.changes();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string& sql = statements[idx];
      const StepOutcome modern_outcome = run_modern(sql);
      const StepOutcome sqlite_outcome = run_sqlite(sql);
      if (modern_outcome.ok != sqlite_outcome.ok) {
        throw std::runtime_error{
            "alter-table differential ok mismatch at #" + std::to_string(idx) + " (" + sql +
            "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"alter-table differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        std::string mrows;
        for (const auto& r : modern_outcome.rows) {
          mrows += "[" + r + "]";
        }
        std::string srows;
        for (const auto& r : sqlite_outcome.rows) {
          srows += "[" + r + "]";
        }
        throw std::runtime_error{"alter-table differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=" + mrows +
                                 " sqlite=" + srows};
      }
    }
  }
  // Forward interop: pinned SQLite 3.54.0 verifies integrity and reads altered DB.
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||a||':'||c,',') FROM "
                  "(SELECT id, a, c FROM dc ORDER BY id)") != "1:10:100,2:20:200,3:30:300") {
      throw std::runtime_error{"alter-table forward interop dc mismatch"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||code||':'||val,',') FROM "
                  "(SELECT id, code, val FROM vp ORDER BY id)") != "1:a:11,2:b:20,3:c:31") {
      throw std::runtime_error{"alter-table forward interop vp mismatch"};
    }
  }
  // Reverse interop: SQLite creates rowid + WITHOUT ROWID tables, modern runs ALTER TABLE on both,
  // then SQLite verifies PRAGMA integrity_check and exact data.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rt(id INTEGER PRIMARY KEY, a INT, b TEXT, c INT);"
                  "CREATE INDEX idx_rt_partial ON rt(c) WHERE c > 0;"
                  "CREATE INDEX idx_rt_expr ON rt(c + 10);"
                  "CREATE INDEX idx_rt_sq ON rt('c');"
                  "INSERT INTO rt VALUES (1, 10, 'x', 100), (2, 20, 'y', 200);"
                  "CREATE TABLE wr(k TEXT PRIMARY KEY, m INT, n TEXT, v INT AS (m * 2) VIRTUAL) "
                  "WITHOUT ROWID;"
                  "INSERT INTO wr(k, m, n) VALUES ('a', 3, 'three'), ('b', 5, 'five');");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "ALTER TABLE rt ADD COLUMN d TEXT DEFAULT 'added'");
    ExecuteModern(modern, "ALTER TABLE rt DROP COLUMN b");
    ExecuteModern(modern, "ALTER TABLE rt RENAME COLUMN c TO c_new");
    ExecuteModern(modern, "ALTER TABLE rt RENAME TO rt_renamed");
    ExecuteModern(modern, "ALTER TABLE wr ADD COLUMN extra TEXT DEFAULT 'wr_def'");
    ExecuteModern(modern, "ALTER TABLE wr DROP COLUMN n");
    ExecuteModern(modern, "ALTER TABLE wr RENAME COLUMN m TO m_new");
    ExecuteModern(modern, "ALTER TABLE wr RENAME TO wr_renamed");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||a||':'||c_new||':'||d,',') FROM "
                  "(SELECT id, a, c_new, d FROM rt_renamed ORDER BY id)") !=
        "1:10:100:added,2:20:200:added") {
      throw std::runtime_error{"alter-table reverse interop rt_renamed mismatch"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(k||':'||m_new||':'||v||':'||extra,',') FROM "
                  "(SELECT k, m_new, v, extra FROM wr_renamed ORDER BY k)") !=
        "a:3:6:wr_def,b:5:10:wr_def") {
      throw std::runtime_error{"alter-table reverse interop wr_renamed mismatch"};
    }
  }
  // Legacy format-1 interop (H7/H8): SQLite creates a schema_format=1 DB, modern runs RENAME TO
  // (preserving format 1 without emitting serial types 8/9), then ADD COLUMN (upgrading to >= 3),
  // then DROP COLUMN, and SQLite verifies PRAGMA integrity_check.
  const std::filesystem::path legacy_path =
      sqlite_created_path.parent_path() / "alter-legacy-fmt1.db";
  {
    const Database sqlite{legacy_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "PRAGMA legacy_file_format = ON;"
                  "CREATE TABLE lf(a INT, b INT);"
                  "INSERT INTO lf VALUES (0, 1), (1, 0);"
                  "CREATE VIEW lfv AS SELECT a FROM lf;");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(legacy_path.string()));
    ExecuteModern(modern, "ALTER TABLE lf RENAME TO lf2");
    ExecuteModern(modern, "ALTER TABLE lf2 DROP COLUMN b");
  }
  {
    const Database sqlite{legacy_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(legacy_path.string()));
    ExecuteModern(modern, "ALTER TABLE lf2 ADD COLUMN c INT DEFAULT 9");
  }
  {
    const Database sqlite{legacy_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(a||':'||c,',') FROM (SELECT a, c FROM lf2 ORDER BY a)") !=
        "0:9,1:9") {
      throw std::runtime_error{"alter-table legacy format-1 interop mismatch"};
    }
  }
}

void VerifyDropTableAndCtasDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements = {
      // 1. Setup tables, indexes, views, triggers, AUTOINCREMENT, ANALYZE.
      "CREATE TABLE t1(id INTEGER PRIMARY KEY AUTOINCREMENT, a INT UNIQUE, b TEXT, c REAL)",
      "CREATE INDEX idx_t1_b ON t1(b)",
      "CREATE INDEX idx_t1_c ON t1(c DESC, a)",
      "CREATE VIEW v1 AS SELECT id, b FROM t1",
      "CREATE TABLE log(msg TEXT)",
      "CREATE TRIGGER tr_t1 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES('ins:'||NEW.id); END",
      "INSERT INTO t1(a, b, c) VALUES (10, 'alpha', 1.5), (20, 'beta', 2.5)",
      "CREATE TABLE t2(id INTEGER PRIMARY KEY, x INT)",
      "INSERT INTO t2 VALUES (1, 100), (2, 200)",
      "INSERT INTO sqlite_sequence VALUES ('t2', 55)",
      "ANALYZE",
      // 2. DROP TABLE / DROP INDEX error boundaries.
      "DROP TABLE no_such_tbl",
      "DROP TABLE IF EXISTS no_such_tbl",
      "DROP INDEX no_such_idx",
      "DROP INDEX IF EXISTS no_such_idx",
      "DROP TABLE v1",
      "DROP TABLE IF EXISTS v1",
      "DROP TABLE sqlite_sequence",
      "DROP TABLE sqlite_schema",
      "DROP TABLE IF EXISTS sqlite_schema",
      "DROP TABLE IF EXISTS sqlite_master",
      "DROP INDEX sqlite_autoindex_t1_1",
      "DROP INDEX IF EXISTS sqlite_autoindex_t1_1",
      // 3. DROP INDEX + sqlite_stat1 cleanup + rollback.
      "BEGIN",
      "DROP INDEX idx_t1_b",
      "SELECT name FROM sqlite_schema WHERE name='idx_t1_b'",
      "ROLLBACK",
      "SELECT name FROM sqlite_schema WHERE name='idx_t1_b'",
      "DROP INDEX idx_t1_b",
      "SELECT name FROM sqlite_schema WHERE type='index' AND tbl_name='t1' ORDER BY name",
      "SELECT tbl, idx FROM sqlite_stat1 WHERE tbl='t1' ORDER BY idx",
      // 4. DROP TABLE + savepoint rollback + dependent triggers/indexes/sequence/stat1 cleanup.
      "BEGIN",
      "SAVEPOINT sp_drop",
      "DROP TABLE t1",
      "SELECT * FROM t1",
      "ROLLBACK TO sp_drop",
      "RELEASE sp_drop",
      "COMMIT",
      "SELECT id, b FROM t1 ORDER BY id",
      "DROP TABLE t1",
      "SELECT type, name FROM sqlite_schema WHERE tbl_name='t1' ORDER BY name",
      "SELECT tbl, idx FROM sqlite_stat1 WHERE tbl='t1' ORDER BY idx",
      "SELECT name, seq FROM sqlite_sequence ORDER BY name",
      // Non-AUTOINCREMENT table leaves manual sqlite_sequence entry intact.
      "DROP TABLE t2",
      "SELECT name, seq FROM sqlite_sequence ORDER BY name",
      // Dropping sqlite_stat1 itself is allowed.
      "DROP TABLE sqlite_stat1",
      "SELECT name FROM sqlite_schema WHERE name='sqlite_stat1'",
      // 5. Foreign keys with DROP TABLE.
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE p_res(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_res(id INT, pid INT REFERENCES p_res(id) ON DELETE RESTRICT)",
      "INSERT INTO p_res VALUES (1), (2)",
      "INSERT INTO c_res VALUES (10, 1)",
      "DROP TABLE p_res",
      "SELECT id FROM p_res ORDER BY id",
      "CREATE TABLE p_cas(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_cas(id INTEGER PRIMARY KEY, pid INT REFERENCES p_cas(id) ON DELETE CASCADE)",
      "CREATE TRIGGER p_cas_del BEFORE DELETE ON p_cas BEGIN INSERT INTO log "
      "VALUES('p_cas:'||OLD.id); END",
      "CREATE TRIGGER c_cas_del AFTER DELETE ON c_cas BEGIN INSERT INTO log "
      "VALUES('c_cas:'||OLD.id); END",
      "INSERT INTO p_cas VALUES (1), (2)",
      "INSERT INTO c_cas VALUES (11, 1), (22, 2)",
      "DROP TABLE p_cas",
      "SELECT msg FROM log ORDER BY rowid",
      "SELECT * FROM c_cas",
      "CREATE TABLE p_sn(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_sn(id INT, pid INT DEFAULT 99 REFERENCES p_sn(id) ON DELETE SET NULL)",
      "INSERT INTO p_sn VALUES (5)",
      "INSERT INTO c_sn VALUES (1, 5)",
      "DROP TABLE p_sn",
      "SELECT id, pid FROM c_sn",
      "CREATE TABLE p_sd(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_sd(id INT, pid INT DEFAULT 0 REFERENCES p_sd(id) ON DELETE SET DEFAULT)",
      "INSERT INTO p_sd VALUES (0), (5)",
      "INSERT INTO c_sd VALUES (1, 5)",
      "DROP TABLE p_sd",
      "BEGIN",
      "PRAGMA defer_foreign_keys = ON",
      "DROP TABLE p_res",
      "COMMIT",
      "ROLLBACK",
      "SELECT id FROM p_res ORDER BY id",
      "CREATE TABLE def_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE def_c(pid INT REFERENCES def_p(id) DEFERRABLE INITIALLY DEFERRED)",
      "BEGIN",
      "INSERT INTO def_c VALUES (999)",
      "DROP TABLE def_c",
      "COMMIT",
      // C4: Drop parent then drop child inside transaction clears deferred violations.
      "CREATE TABLE c4_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c4_c(pid INT REFERENCES c4_p(id) DEFERRABLE INITIALLY DEFERRED)",
      "INSERT INTO c4_p VALUES (1)",
      "INSERT INTO c4_c VALUES (1)",
      "BEGIN",
      "DROP TABLE c4_p",
      "DROP TABLE c4_c",
      "COMMIT",
      // M1: Drop table with deferred child FK when no pending deferred violations sets changes=0.
      "CREATE TABLE m1_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE m1_c(pid INT REFERENCES m1_p(id) DEFERRABLE INITIALLY DEFERRED)",
      "INSERT INTO m1_p VALUES (1), (2), (3)",
      "DROP TABLE m1_c",
      // H6: First FK cascades, second FK is broken -> must still succeed!
      "CREATE TABLE h6_p(id INTEGER PRIMARY KEY, nonuniq INT)",
      "CREATE TABLE h6_c1(pid INT REFERENCES h6_p(id) ON DELETE CASCADE)",
      "CREATE TABLE h6_c2(pid INT REFERENCES h6_p(nonuniq))",
      "INSERT INTO h6_p VALUES (1, 10)",
      "INSERT INTO h6_c1 VALUES (1)",
      "DROP TABLE h6_p",
      "SELECT * FROM h6_c1",
      "CREATE TABLE def_p2(id INTEGER PRIMARY KEY)",
      "CREATE TABLE def_c2(pid INT REFERENCES def_p2(id) DEFERRABLE INITIALLY DEFERRED)",
      "INSERT INTO def_p2 VALUES (1)",
      "INSERT INTO def_c2 VALUES (1)",
      "DROP TABLE def_p2",
      "SELECT id FROM def_p2",
      "CREATE TABLE bad_p(id INT)",
      "CREATE TABLE bad_c(pid INT REFERENCES bad_p(id))",
      "INSERT INTO bad_p VALUES (1)",
      "DROP TABLE bad_p",
      "PRAGMA foreign_keys = OFF",
      // 6. CREATE TABLE AS SELECT: naming, affinities, compounds, CAST, VALUES, CTEs, subqueries,
      // views, generated columns, IF NOT EXISTS, errors, and atomicity.
      "CREATE TABLE src(a INT, b VARCHAR(20), c REAL, d NUMERIC, e BLOB, f, "
      "g INTEGER PRIMARY KEY, vg INT GENERATED ALWAYS AS (a * 3) VIRTUAL)",
      "INSERT INTO src(a, b, c, d, e, f, g) VALUES (1, 'hi', 2.5, '3', X'AA', 'raw', 7)",
      "INSERT INTO src(a, b, c, d, e, f, g) VALUES (2, 'yo', 4.25, '42', X'BB', 'txt', 9)",
      "CREATE TABLE c_lit AS SELECT 1, 'abc', 3.5, X'0102', NULL, true, false",
      "CREATE TABLE c_src AS SELECT a, b, c, d, e, f, g, rowid, vg FROM src ORDER BY g",
      "CREATE TABLE c_dup AS SELECT a, a, a FROM src ORDER BY g",
      "CREATE TABLE c_true AS SELECT 1 AS true, 2 AS false",
      "CREATE TABLE c_cast AS SELECT CAST('42' AS INT) AS x, CAST(123 AS TEXT) AS y, "
      "CAST('3.5' AS REAL) AS z, CAST('99' AS NUMERIC) AS w",
      "CREATE TABLE c_cmp_mix AS SELECT a FROM src UNION ALL SELECT b FROM src",
      "CREATE TABLE c_cmp_cast_txt AS SELECT CAST('42' AS INT) AS x UNION ALL SELECT '50'",
      "CREATE TABLE c_cmp_cast_num AS SELECT CAST('42' AS INT) AS x UNION ALL SELECT 50",
      "CREATE TABLE c_vals AS VALUES (1, 'x'), (2, 'y')",
      "CREATE TABLE c_cte AS WITH r(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM r WHERE n < 4) "
      "SELECT n, n * 10 AS ten FROM r",
      "CREATE TABLE c_sub AS SELECT (SELECT max(a) FROM src) AS ma, (SELECT min(b) FROM src) AS mb",
      "CREATE TABLE c_sub_col AS SELECT (SELECT a FROM src) AS sa, (SELECT b FROM src) AS sb, "
      "EXISTS(SELECT a FROM src) AS ex",
      "CREATE TABLE c_val_aff1 AS VALUES (CAST('42' AS INT)), ('abc')",
      "CREATE TABLE c_val_aff2 AS VALUES (CAST('42' AS INT)), (50)",
      "CREATE TABLE c_val_aff3 AS VALUES (NULL), (CAST('42' AS INT))",
      "CREATE TABLE c_val_aff4 AS VALUES (NULL), ((SELECT a FROM src))",
      "CREATE TABLE c_flex AS SELECT CAST('42' AS INT) AS x UNION ALL SELECT 50.0",
      "CREATE TABLE c_like AS SELECT a FROM src UNION ALL SELECT likely(1)",
      "CREATE TABLE c_empty_alias AS SELECT 1 AS \"\"",
      "CREATE TABLE c_paren AS SELECT (a COLLATE NOCASE), (src.vg), "
      "a COLLATE NOCASE AS \"a COLLATE NOCASE\" FROM src",
      "CREATE TABLE c_expr AS SELECT a + 1, b || '!', a COLLATE NOCASE FROM src ORDER BY g",
      "CREATE TABLE c_empty AS SELECT a, b FROM src WHERE 0",
      "CREATE TABLE c_win AS SELECT a, sum(a) OVER (ORDER BY a) AS run_sum FROM src",
      "CREATE TABLE c_schema AS SELECT type, name FROM sqlite_schema ORDER BY rowid",
      "CREATE TABLE IF NOT EXISTS c_lit AS SELECT * FROM nonexistent_table",
      "CREATE INDEX idx_c_src ON c_src(b)",
      "CREATE TABLE IF NOT EXISTS idx_c_src AS SELECT 1",
      "CREATE TABLE IF NOT EXISTS v1 AS SELECT 1",
      "CREATE TABLE v1 AS SELECT 1",
      "CREATE TABLE c_src AS SELECT 1",
      "CREATE TABLE sqlite_bad AS SELECT 1",
      // Compare exact synthesized CREATE TABLE SQL and stored data/types!
      "SELECT name, sql FROM sqlite_schema WHERE name LIKE 'c_%' ORDER BY name",
      "SELECT a, b, c, d, typeof(d), g, \"g:1\", vg FROM c_src ORDER BY g",
      "SELECT * FROM c_dup ORDER BY a",
      "SELECT typeof(x), x, typeof(y), y, typeof(z), z, typeof(w), w FROM c_cast",
      "SELECT typeof(x), x FROM c_cmp_cast_num ORDER BY x",
      "SELECT typeof(x), x FROM c_flex ORDER BY rowid",
      "SELECT * FROM c_vals ORDER BY column1",
      "SELECT * FROM c_cte ORDER BY n",
      "SELECT * FROM c_sub",
      "SELECT * FROM c_expr ORDER BY a",
      "SELECT * FROM c_empty",
      "SELECT * FROM c_win ORDER BY a",
      "SELECT * FROM c_schema",
      // CTAS does not mutate changes() or last_insert_rowid().
      "INSERT INTO p_res VALUES (50)",
      "CREATE TABLE c_keep_meta AS SELECT 1 AS k UNION ALL SELECT 2",
      "SELECT count(*) FROM c_keep_meta",
      // Mid-query error atomically rolls back CTAS.
      "CREATE TABLE bad_ovf(n INT)",
      "INSERT INTO bad_ovf VALUES (1), (-9223372036854775808)",
      "CREATE TABLE c_abort AS SELECT abs(n) AS a FROM bad_ovf",
      "SELECT name FROM sqlite_schema WHERE name='c_abort'",
      // Rollback CTAS inside transaction.
      "BEGIN",
      "CREATE TABLE c_rb AS SELECT a FROM src",
      "SELECT count(*) FROM c_rb",
      "ROLLBACK",
      "SELECT name FROM sqlite_schema WHERE name='c_rb'",
  };

  {
    const Database sqlite{sqlite_path, kCreateFlags};
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));

    struct StepOutcome {
      bool ok = false;
      bool autocommit = true;
      std::uint64_t changes = 0;
      std::int64_t last_insert_rowid = 0;
      std::vector<std::string> rows{};
      std::string error{};
    };

    const auto run_sqlite = [&](const std::string& sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep = sqlite3_prepare_v2(sqlite.get(), sql.c_str(), static_cast<int>(sql.size()),
                                          &stmt, nullptr);
      if (prep != SQLITE_OK) {
        out.ok = false;
        out.error = sqlite3_errmsg(sqlite.get());
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      int rc = SQLITE_OK;
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        const int cols = sqlite3_column_count(stmt);
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          const int t = sqlite3_column_type(stmt, c);
          if (t == SQLITE_NULL) {
            line.append("NULL");
          } else if (t == SQLITE_INTEGER) {
            line.append("I:" + std::to_string(sqlite3_column_int64(stmt, c)));
          } else if (t == SQLITE_FLOAT) {
            line.append("R:" + std::to_string(sqlite3_column_double(stmt, c)));
          } else if (t == SQLITE_TEXT) {
            const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            const int len = sqlite3_column_bytes(stmt, c);
            line.append("T:");
            line.append(txt != nullptr ? std::string_view{txt, static_cast<std::size_t>(len)}
                                       : std::string_view{});
          } else if (t == SQLITE_BLOB) {
            line.append("B:" + std::to_string(sqlite3_column_bytes(stmt, c)));
          }
        }
        out.rows.push_back(std::move(line));
      }
      if (rc == SQLITE_DONE) {
        out.ok = true;
      } else {
        out.ok = false;
        out.error = sqlite3_errmsg(sqlite.get());
      }
      sqlite3_finalize(stmt);
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      out.changes = static_cast<std::uint64_t>(sqlite3_changes(sqlite.get()));
      out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
      return out;
    };

    const auto run_modern = [&](const std::string& sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value()) {
        out.ok = false;
        out.error = prepared.error().ToString();
        out.autocommit = modern.autocommit();
        return out;
      }
      if (!prepared->statement.has_value()) {
        out.ok = true;
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          out.error = step.error().ToString();
          break;
        }
        if (*step == modern_sqlite::WriteStep::Done) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          switch (row[c].type()) {
            case modern_sqlite::SqlValueType::Null:
              line.append("NULL");
              break;
            case modern_sqlite::SqlValueType::Integer:
              line.append("I:" + std::to_string(*row[c].integer_value()));
              break;
            case modern_sqlite::SqlValueType::Real:
              line.append("R:" + std::to_string(*row[c].real_value()));
              break;
            case modern_sqlite::SqlValueType::Text:
              line.append("T:");
              line.append(row[c].text_value()->bytes());
              break;
            case modern_sqlite::SqlValueType::Blob:
              line.append("B:" + std::to_string(row[c].blob_value()->size()));
              break;
          }
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.autocommit = modern.autocommit();
      out.changes = modern.changes();
      out.last_insert_rowid = modern.last_insert_rowid();
      return out;
    };

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string& sql = statements[idx];
      const StepOutcome modern_outcome = run_modern(sql);
      const StepOutcome sqlite_outcome = run_sqlite(sql);
      if (modern_outcome.ok != sqlite_outcome.ok) {
        throw std::runtime_error{
            "drop-table-ctas differential ok mismatch at #" + std::to_string(idx) + " (" + sql +
            "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"drop-table-ctas differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        std::string mrows;
        for (const auto& r : modern_outcome.rows) {
          mrows += "[" + r + "]";
        }
        std::string srows;
        for (const auto& r : sqlite_outcome.rows) {
          srows += "[" + r + "]";
        }
        throw std::runtime_error{"drop-table-ctas differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=" + mrows +
                                 " sqlite=" + srows};
      }
      if (modern_outcome.ok &&
          (modern_outcome.changes != sqlite_outcome.changes ||
           modern_outcome.last_insert_rowid != sqlite_outcome.last_insert_rowid)) {
        throw std::runtime_error{"drop-table-ctas differential changes/lid mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=(" +
                                 std::to_string(modern_outcome.changes) + "," +
                                 std::to_string(modern_outcome.last_insert_rowid) + ") sqlite=(" +
                                 std::to_string(sqlite_outcome.changes) + "," +
                                 std::to_string(sqlite_outcome.last_insert_rowid) + ")"};
      }
    }
  }

  // Forward interop: Modern creates big table with overflow blobs + indexes, drops index & table
  // to populate freelist, then creates CTAS table reusing freelist; pinned SQLite verifies
  // PRAGMA integrity_check and freelist_count!
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(), "SELECT count(*) FROM c_cte") != "4") {
      throw std::runtime_error{"drop-table-ctas forward interop c_cte mismatch"};
    }
  }
  const std::filesystem::path freelist_path =
      modern_path.parent_path() / "drop-freelist-forward.db";
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(freelist_path.string()));
    ExecuteModern(modern, "CREATE TABLE big(id INTEGER PRIMARY KEY, body TEXT, k INT UNIQUE)");
    ExecuteModern(modern, "CREATE INDEX idx_big ON big(body)");
    ExecuteModern(modern, "BEGIN");
    const std::string body(6000U, 'Z');
    for (int i = 1; i <= 25; ++i) {
      ExecuteModern(modern, "INSERT INTO big VALUES (" + std::to_string(i) + ", '" + body + "', " +
                                std::to_string(i) + ")");
    }
    ExecuteModern(modern, "COMMIT");
    ExecuteModern(modern, "DROP INDEX idx_big");
    ExecuteModern(modern, "CREATE TABLE summary AS SELECT count(*) AS cnt, sum(k) AS tot FROM big");
    ExecuteModern(modern, "DROP TABLE big");
  }
  {
    const Database sqlite{freelist_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(), "SELECT cnt||':'||tot FROM summary") != "25:325") {
      throw std::runtime_error{"drop-table-ctas forward freelist summary mismatch"};
    }
    const std::int64_t freelist = std::stoll(QueryText(sqlite.get(), "PRAGMA freelist_count"));
    if (freelist < 25) {
      throw std::runtime_error{"drop-table-ctas expected reclaimed freelist pages >= 25, got " +
                               std::to_string(freelist)};
    }
  }

  // Reverse interop: SQLite creates rowid + WITHOUT ROWID tables with overflow blobs, partial &
  // expression indexes, triggers, ANALYZE; Modern drops them and runs CTAS; SQLite verifies
  // PRAGMA integrity_check and freelist reclamation!
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rt(id INTEGER PRIMARY KEY, payload TEXT, v INT);"
                  "CREATE INDEX idx_rt_v ON rt(v) WHERE v > 0;"
                  "CREATE TRIGGER tr_rt AFTER INSERT ON rt BEGIN SELECT 1; END;"
                  "INSERT INTO rt VALUES (1, zeroblob(5000), 10), (2, zeroblob(5000), 20);"
                  "CREATE TABLE wr(k TEXT PRIMARY KEY, val INT, extra TEXT) WITHOUT ROWID;"
                  "CREATE INDEX idx_wr_val ON wr(val);"
                  "INSERT INTO wr VALUES ('a', 1, hex(zeroblob(3000))), "
                  "('b', 2, hex(zeroblob(3000)));"
                  "ANALYZE;");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "CREATE TABLE wr_copy AS SELECT k, val FROM wr ORDER BY k");
    ExecuteModern(modern, "DROP INDEX idx_wr_val");
    ExecuteModern(modern, "DROP TABLE wr");
    ExecuteModern(modern, "DROP INDEX idx_rt_v");
    ExecuteModern(modern, "DROP TABLE rt");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(
            sqlite.get(),
            "SELECT group_concat(k||':'||val,',') FROM (SELECT k, val FROM wr_copy ORDER BY k)") !=
        "a:1,b:2") {
      throw std::runtime_error{"drop-table-ctas reverse interop wr_copy mismatch"};
    }
    const std::int64_t freelist = std::stoll(QueryText(sqlite.get(), "PRAGMA freelist_count"));
    if (freelist < 5) {
      throw std::runtime_error{"drop-table-ctas reverse interop expected reclaimed pages, got " +
                               std::to_string(freelist)};
    }
  }
}

void VerifyCorePragmasDifferential(const std::filesystem::path& modern_path,
                                   const std::filesystem::path& sqlite_path,
                                   const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements = {
      // 1. Defaults & pre-init page_size.
      "PRAGMA page_size",
      "PRAGMA page_size = 1024",
      "PRAGMA page_size",
      "PRAGMA page_size = 1000",
      "PRAGMA page_size",
      "PRAGMA cache_size",
      "PRAGMA synchronous",
      "PRAGMA journal_mode",
      "PRAGMA encoding",
      "PRAGMA user_version",
      "PRAGMA schema_version",
      "PRAGMA application_id",
      "PRAGMA page_count",
      "PRAGMA freelist_count",
      "PRAGMA busy_timeout",
      "PRAGMA wal_autocheckpoint",
      "PRAGMA integrity_check",
      "PRAGMA quick_check",
      "PRAGMA unknown_pragma_xyz",
      "PRAGMA unknown_pragma_xyz = 1",
      "PRAGMA bogus.page_size",
      "PRAGMA encoding = 'garbage'",
      "PRAGMA encoding = 'UTF-8'",
      "PRAGMA foreign_keys = +1",
      "PRAGMA foreign_keys",
      "PRAGMA foreign_keys = -1",
      "PRAGMA foreign_keys",
      "PRAGMA foreign_keys = 0x1",
      "PRAGMA foreign_keys",
      "PRAGMA foreign_keys = OFF",
      // 2. Schema introspection PRAGMAs.
      "CREATE TABLE t(a INT DEFAULT 5, b TEXT NOT NULL DEFAULT 'hi', c INT DEFAULT (1+2), "
      "v INT GENERATED ALWAYS AS (a * 2) VIRTUAL, s INT GENERATED ALWAYS AS (a + 1) STORED, "
      "d INT DEFAULT NULL, e, PRIMARY KEY(b, a))",
      "CREATE INDEX i1 ON t(a)",
      "CREATE UNIQUE INDEX i2 ON t(b COLLATE NOCASE DESC, a)",
      "CREATE VIEW v1 AS SELECT a, b FROM t",
      "CREATE TABLE p(id INTEGER PRIMARY KEY, u INT UNIQUE)",
      "CREATE TABLE ch(x INT, y INT, "
      "FOREIGN KEY(x) REFERENCES p ON DELETE CASCADE, "
      "FOREIGN KEY(y) REFERENCES p(u) ON UPDATE RESTRICT)",
      "CREATE TABLE st(id INT PRIMARY KEY, z TEXT NOT NULL) STRICT",
      "CREATE TABLE dup(a INT, b INT, PRIMARY KEY(a, b, a))",
      "CREATE VIEW v_types AS SELECT a, e, 1 + 1 AS s, CAST(1 AS BLOB) AS bl FROM t",
      "PRAGMA table_info(t)",
      "PRAGMA table_xinfo(t)",
      "PRAGMA table_info(st)",
      "PRAGMA table_info(dup)",
      "PRAGMA table_info(v1)",
      "PRAGMA table_info(v_types)",
      "PRAGMA integrity_check(v1)",
      "PRAGMA integrity_check(0)",
      "PRAGMA table_info(sqlite_schema)",
      "PRAGMA table_info(no_such_tbl)",
      "PRAGMA index_list(t)",
      "PRAGMA index_info(i2)",
      "PRAGMA index_xinfo(i2)",
      "PRAGMA index_info(no_such_idx)",
      "PRAGMA foreign_key_list(ch)",
      "PRAGMA foreign_key_list(t)",
      "PRAGMA table_list(t)",
      "PRAGMA table_list(st)",
      "PRAGMA table_list(v1)",
      // 3. Storage & header mutations, transaction rollback, and error boundaries.
      "PRAGMA page_size = 8192",
      "PRAGMA page_size",
      "PRAGMA user_version = -5",
      "PRAGMA user_version",
      "PRAGMA application_id = 0x47504b47",
      "PRAGMA application_id",
      "PRAGMA application_id = 123456",
      "PRAGMA application_id",
      "PRAGMA user_version = 3000000000",
      "PRAGMA user_version",
      "PRAGMA user_version = -5",
      "PRAGMA user_version",
      "PRAGMA defer_foreign_keys = ON",
      "PRAGMA user_version = -5",
      "PRAGMA defer_foreign_keys",
      "PRAGMA cache_size = -4000",
      "PRAGMA cache_size",
      "PRAGMA synchronous = ON",
      "PRAGMA synchronous",
      "PRAGMA synchronous = FALSE",
      "PRAGMA synchronous",
      "PRAGMA synchronous = garbage",
      "PRAGMA synchronous",
      "PRAGMA synchronous = 4",
      "PRAGMA synchronous",
      "PRAGMA synchronous = NORMAL",
      "PRAGMA synchronous",
      "PRAGMA synchronous = FULL",
      "PRAGMA synchronous",
      "PRAGMA busy_timeout = 250",
      "PRAGMA busy_timeout = -10",
      "PRAGMA busy_timeout",
      "PRAGMA wal_autocheckpoint = 500",
      "PRAGMA wal_autocheckpoint",
      "PRAGMA wal_checkpoint(NOOP)",
      "PRAGMA wal_checkpoint(PASSIVE)",
      "BEGIN IMMEDIATE",
      "PRAGMA journal_mode = WAL",
      "ROLLBACK",
      "BEGIN",
      "PRAGMA wal_checkpoint",
      "PRAGMA journal_mode = WAL",
      "PRAGMA user_version = 99",
      "PRAGMA user_version",
      "PRAGMA wal_checkpoint",
      "PRAGMA synchronous = NORMAL",
      "PRAGMA journal_mode = WAL",
      "ROLLBACK",
      "PRAGMA user_version",
      // 4. Integrity checks & freelist tracking.
      "INSERT INTO p VALUES (1, 10), (2, 20)",
      "INSERT INTO st VALUES (1, 'one'), (2, 'two')",
      "PRAGMA integrity_check",
      "PRAGMA quick_check",
      "PRAGMA integrity_check(st)",
      "PRAGMA quick_check(st)",
      "PRAGMA integrity_check(10)",
      "PRAGMA integrity_check(no_such_tbl)",
      "PRAGMA freelist_count",
      "DROP TABLE ch",
      "PRAGMA freelist_count",
      "PRAGMA integrity_check",
      // 5. WAL mode switch & checkpoint via PRAGMA.
      "PRAGMA journal_mode = WAL",
      "PRAGMA journal_mode",
      "INSERT INTO st VALUES (3, 'three')",
      "PRAGMA integrity_check",
      "PRAGMA journal_mode = DELETE",
      "PRAGMA journal_mode",
      "PRAGMA schema_version = 99",
      "PRAGMA schema_version",
  };

  {
    const Database sqlite{sqlite_path, kCreateFlags};
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));

    struct StepOutcome {
      bool ok = false;
      bool autocommit = true;
      std::vector<std::string> cols{};
      std::vector<std::string> rows{};
      std::string error{};
    };

    const auto run_sqlite = [&](const std::string& sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep = sqlite3_prepare_v2(sqlite.get(), sql.c_str(), static_cast<int>(sql.size()),
                                          &stmt, nullptr);
      if (prep != SQLITE_OK) {
        out.ok = false;
        out.error = sqlite3_errmsg(sqlite.get());
        out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
        return out;
      }
      const int ncols = sqlite3_column_count(stmt);
      for (int c = 0; c < ncols; ++c) {
        const char* cname = sqlite3_column_name(stmt, c);
        out.cols.emplace_back(cname != nullptr ? cname : "");
      }
      int rc = SQLITE_OK;
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string line;
        for (int c = 0; c < ncols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          const int t = sqlite3_column_type(stmt, c);
          if (t == SQLITE_NULL) {
            line.append("NULL");
          } else if (t == SQLITE_INTEGER) {
            line.append("I:" + std::to_string(sqlite3_column_int64(stmt, c)));
          } else if (t == SQLITE_FLOAT) {
            line.append("R:" + std::to_string(sqlite3_column_double(stmt, c)));
          } else if (t == SQLITE_TEXT) {
            const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            const int len = sqlite3_column_bytes(stmt, c);
            line.append("T:");
            line.append(txt != nullptr ? std::string_view{txt, static_cast<std::size_t>(len)}
                                       : std::string_view{});
          } else if (t == SQLITE_BLOB) {
            line.append("B:" + std::to_string(sqlite3_column_bytes(stmt, c)));
          }
        }
        out.rows.push_back(std::move(line));
      }
      if (rc == SQLITE_DONE) {
        out.ok = true;
      } else {
        out.ok = false;
        out.error = sqlite3_errmsg(sqlite.get());
      }
      sqlite3_finalize(stmt);
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](const std::string& sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value()) {
        out.ok = false;
        out.error = prepared.error().ToString();
        out.autocommit = modern.autocommit();
        return out;
      }
      if (!prepared->statement.has_value()) {
        out.ok = true;
        out.autocommit = modern.autocommit();
        return out;
      }
      for (const auto& meta : prepared->statement->result_columns()) {
        out.cols.push_back(meta.name);
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
          out.error = step.error().ToString();
          break;
        }
        if (*step == modern_sqlite::WriteStep::Done) {
          break;
        }
        std::string line;
        const auto row = prepared->statement->row();
        for (std::size_t c = 0; c < row.size(); ++c) {
          if (c > 0U) {
            line.push_back('|');
          }
          switch (row[c].type()) {
            case modern_sqlite::SqlValueType::Null:
              line.append("NULL");
              break;
            case modern_sqlite::SqlValueType::Integer:
              line.append("I:" + std::to_string(*row[c].integer_value()));
              break;
            case modern_sqlite::SqlValueType::Real:
              line.append("R:" + std::to_string(*row[c].real_value()));
              break;
            case modern_sqlite::SqlValueType::Text:
              line.append("T:");
              line.append(row[c].text_value()->bytes());
              break;
            case modern_sqlite::SqlValueType::Blob:
              line.append("B:" + std::to_string(row[c].blob_value()->size()));
              break;
          }
        }
        out.rows.push_back(std::move(line));
      }
      const auto fin = prepared->statement->Finalize();
      out.ok = ok && fin.has_value();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string& sql = statements[idx];
      const StepOutcome modern_outcome = run_modern(sql);
      const StepOutcome sqlite_outcome = run_sqlite(sql);
      if (modern_outcome.ok != sqlite_outcome.ok) {
        throw std::runtime_error{
            "core-pragmas differential ok mismatch at #" + std::to_string(idx) + " (" + sql +
            "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"core-pragmas differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.cols != sqlite_outcome.cols) {
        throw std::runtime_error{"core-pragmas differential column names mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        std::string mrows;
        for (const auto& r : modern_outcome.rows) {
          mrows += "[" + r + "]";
        }
        std::string srows;
        for (const auto& r : sqlite_outcome.rows) {
          srows += "[" + r + "]";
        }
        throw std::runtime_error{"core-pragmas differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=" + mrows +
                                 " sqlite=" + srows};
      }
    }
  }

  // Forward interop: pinned SQLite verifies Modern's 1024-byte DB headers and integrity!
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryInteger(sqlite.get(), "PRAGMA page_size") != 1024 ||
        QueryInteger(sqlite.get(), "PRAGMA user_version") != -5 ||
        QueryInteger(sqlite.get(), "PRAGMA application_id") != 123456 ||
        QueryInteger(sqlite.get(), "PRAGMA schema_version") != 99) {
      throw std::runtime_error{"core-pragmas forward interop header values mismatch"};
    }
  }

  // Reverse interop: SQLite creates WITHOUT ROWID + expression/partial indexes + header values;
  // Modern introspects and verifies PRAGMA integrity_check / quick_check.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "PRAGMA page_size = 2048;"
                  "PRAGMA user_version = -9;"
                  "PRAGMA application_id = 999;"
                  "CREATE TABLE wr(k TEXT, m INT, v TEXT, PRIMARY KEY(m DESC, k)) WITHOUT ROWID;"
                  "CREATE INDEX idx_wr_v ON wr(v) WHERE v IS NOT NULL;"
                  "CREATE INDEX idx_wr_expr ON wr(m + 1, k);"
                  "INSERT INTO wr VALUES ('a', 1, 'one'), ('b', 2, NULL);");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    const auto query_one = [&](std::string_view sql) -> std::string {
      auto prep = TakeValue(modern.Prepare(modern_sqlite::Utf8View{sql}));
      std::string result;
      while (true) {
        const auto step = TakeValue(prep.statement->Step());
        if (step == modern_sqlite::WriteStep::Done) {
          break;
        }
        if (!result.empty()) {
          result.push_back(';');
        }
        const auto row = prep.statement->row();
        for (std::size_t i = 0; i < row.size(); ++i) {
          if (i > 0U) {
            result.push_back('|');
          }
          if (row[i].type() == modern_sqlite::SqlValueType::Integer) {
            result.append(std::to_string(*row[i].integer_value()));
          } else if (row[i].type() == modern_sqlite::SqlValueType::Text) {
            result.append(row[i].text_value()->bytes());
          } else {
            result.append("NULL");
          }
        }
      }
      if (const auto fin = prep.statement->Finalize(); !fin.has_value()) {
        throw std::runtime_error{fin.error().ToString()};
      }
      return result;
    };
    if (query_one("PRAGMA page_size") != "2048" || query_one("PRAGMA user_version") != "-9" ||
        query_one("PRAGMA application_id") != "999" ||
        query_one("PRAGMA integrity_check") != "ok" || query_one("PRAGMA quick_check") != "ok") {
      throw std::runtime_error{"core-pragmas reverse interop header/integrity mismatch"};
    }
    if (query_one("PRAGMA table_info(wr)") !=
        "0|k|TEXT|1|NULL|2;1|m|INT|1|NULL|1;2|v|TEXT|0|NULL|0") {
      throw std::runtime_error{"core-pragmas reverse interop table_info(wr) mismatch: " +
                               query_one("PRAGMA table_info(wr)")};
    }
    if (query_one("PRAGMA index_info(idx_wr_expr)") != "0|-2|NULL;1|0|k") {
      throw std::runtime_error{"core-pragmas reverse interop index_info(idx_wr_expr) mismatch: " +
                               query_one("PRAGMA index_info(idx_wr_expr)")};
    }
    if (query_one("PRAGMA index_info(wr)") != "0|1|m;1|0|k") {
      throw std::runtime_error{"core-pragmas reverse interop index_info(wr) mismatch: " +
                               query_one("PRAGMA index_info(wr)")};
    }
    if (query_one("PRAGMA index_xinfo(wr)") !=
        "0|1|m|1|BINARY|1;1|0|k|0|BINARY|1;2|2|v|0|BINARY|0") {
      throw std::runtime_error{"core-pragmas reverse interop index_xinfo(wr) mismatch: " +
                               query_one("PRAGMA index_xinfo(wr)")};
    }
    if (query_one("PRAGMA index_list(wr)") !=
        "0|idx_wr_expr|0|c|0;1|idx_wr_v|0|c|1;2|sqlite_autoindex_wr_1|1|pk|0") {
      throw std::runtime_error{"core-pragmas reverse interop index_list(wr) mismatch: " +
                               query_one("PRAGMA index_list(wr)")};
    }
  }
}

void VerifyPartialIndexesInterop(const std::filesystem::path& modern_path,
                                 const std::filesystem::path& sqlite_path) {
  // Phase 1: Modern creates partial indexes, executes full DML + ANALYZE + REINDEX + ALTER TABLE;
  // pinned SQLite 3.54.0 verifies PRAGMA integrity_check, PRAGMA index_list, stat1, and INDEXED BY.
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    ExecuteModern(modern,
                  "CREATE TABLE items(id INTEGER PRIMARY KEY, code TEXT, active INT, val INT)");
    ExecuteModern(modern,
                  "INSERT INTO items VALUES "
                  "(1, 'dup', 0, 10), (2, 'dup', NULL, 20), (3, 'dup', 1, 30), "
                  "(4, 'ok', 1, 40), (5, 'low', 1, 5)");
    ExecuteModern(modern, "CREATE UNIQUE INDEX idx_active_code ON items(code) WHERE active = 1");
    ExecuteModern(modern, "CREATE INDEX idx_val_hi ON items(val) WHERE val > 15");
    ExecuteModern(modern, "INSERT INTO items VALUES (6, 'dup', 0, 60)");
    ExecuteModern(modern, "UPDATE items SET active = 0 WHERE id = 3");
    ExecuteModern(modern, "UPDATE items SET active = 1 WHERE id = 1");
    ExecuteModern(modern, "INSERT OR REPLACE INTO items VALUES (7, 'dup', 1, 70)");
    ExecuteModern(modern, "DELETE FROM items WHERE id = 2");
    ExecuteModern(modern, "ANALYZE");
    ExecuteModern(modern, "REINDEX");
    ExecuteModern(modern, "ALTER TABLE items RENAME COLUMN active TO is_active");
  }
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||code||':'||val, ',') "
                  "FROM (SELECT id, code, val FROM items INDEXED BY idx_active_code "
                  "WHERE is_active = 1 ORDER BY code, id)") != "7:dup:70,5:low:5,4:ok:40") {
      throw std::runtime_error{"SQLite read mismatch on Modern-created partial unique index"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||val, ',') "
                  "FROM (SELECT id, val FROM items INDEXED BY idx_val_hi "
                  "WHERE val > 15 ORDER BY val, id)") != "3:30,4:40,6:60,7:70") {
      throw std::runtime_error{"SQLite read mismatch on Modern-created partial range index"};
    }
    if (QueryText(sqlite.get(), "SELECT stat FROM sqlite_stat1 WHERE idx='idx_active_code'") !=
        "3 1") {
      throw std::runtime_error{"SQLite stat1 mismatch on Modern-created partial index"};
    }
  }

  // Phase 2: Pinned SQLite creates partial indexes (including table-qualified, rowid, TRUE,
  // IS NOT NULL); Modern runs integrity_check + DML + queries; SQLite re-verifies integrity_check.
  {
    const Database sqlite{sqlite_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rev(id INTEGER PRIMARY KEY, a INT, b TEXT, flag INT);"
                  "CREATE UNIQUE INDEX idx_rev_a ON rev(a) WHERE rev.flag = TRUE;"
                  "CREATE INDEX idx_rev_b ON rev(b) WHERE b IS NOT NULL AND rowid > 1;"
                  "INSERT INTO rev VALUES (1, 10, 'one', 1), (2, 10, 'two', 0), "
                  "(3, 20, NULL, 1), (4, 30, 'four', 1);"
                  "ANALYZE;");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_path.string()));
    auto check_ok = TakeValue(modern.Prepare(modern_sqlite::Utf8View{"PRAGMA integrity_check"}));
    if (TakeValue(check_ok.statement->Step()) != modern_sqlite::WriteStep::Row ||
        check_ok.statement->row()[0].text_value()->bytes() != "ok") {
      throw std::runtime_error{"Modern integrity_check failed on SQLite-created partial indexes"};
    }
    static_cast<void>(check_ok.statement->Finalize());
    ExecuteModern(modern, "INSERT INTO rev VALUES (5, 10, 'five', 0)");
    ExecuteModern(modern, "UPDATE rev SET flag = 0 WHERE id = 1");
    ExecuteModern(modern, "UPDATE rev SET flag = 1 WHERE id = 2");
    ExecuteModern(modern, "INSERT OR REPLACE INTO rev VALUES (6, 20, 'six', 1)");
    ExecuteModern(modern, "DELETE FROM rev WHERE id = 4");
  }
  {
    const Database sqlite{sqlite_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||a, ',') "
                  "FROM (SELECT id, a FROM rev INDEXED BY idx_rev_a "
                  "WHERE rev.flag = TRUE ORDER BY a, id)") != "2:10,6:20") {
      throw std::runtime_error{"SQLite read mismatch after Modern DML on SQLite partial index"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||b, ',') "
                  "FROM (SELECT id, b FROM rev INDEXED BY idx_rev_b "
                  "WHERE b IS NOT NULL AND rowid > 1 ORDER BY b, id)") != "5:five,6:six,2:two") {
      throw std::runtime_error{"SQLite read mismatch on rowid/IS NOT NULL partial index"};
    }
  }
}

void VerifyWithoutRowIdWritesInterop(const std::filesystem::path& modern_path,
                                     const std::filesystem::path& sqlite_path) {
  // Phase 1: Modern SQLite creates WITHOUT ROWID tables (composite DESC/NOCASE PK, UNIQUE
  // autoindex, explicit secondary + partial indexes, generated columns, FK cascade), mutates via
  // INSERT/UPDATE/DELETE/UPSERT/VACUUM, and pinned SQLite verifies integrity_check and queries.
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    ExecuteModern(modern, "PRAGMA foreign_keys = ON");
    ExecuteModern(modern,
                  "CREATE TABLE wr("
                  "  k1 INT,"
                  "  k2 TEXT COLLATE NOCASE,"
                  "  u TEXT UNIQUE,"
                  "  v REAL,"
                  "  s INT GENERATED ALWAYS AS (k1 * 10) STORED,"
                  "  PRIMARY KEY(k1 DESC, k2)"
                  ") WITHOUT ROWID");
    ExecuteModern(modern, "CREATE INDEX idx_wr_v ON wr(v)");
    ExecuteModern(modern, "CREATE UNIQUE INDEX idx_wr_u_pos ON wr(u) WHERE v > 0");
    ExecuteModern(modern,
                  "CREATE TABLE wr_child("
                  "  cid TEXT PRIMARY KEY,"
                  "  p1 INT,"
                  "  p2 TEXT COLLATE NOCASE,"
                  "  FOREIGN KEY(p1, p2) REFERENCES wr(k1, k2) ON UPDATE CASCADE ON DELETE CASCADE"
                  ") WITHOUT ROWID");
    ExecuteModern(modern,
                  "INSERT INTO wr(k1, k2, u, v) VALUES "
                  "(1, 'beta', 'u1', 2.0), (3, 'Alpha', 'u2', 5.0), (2, 'gamma', 'u3', -1.0)");
    ExecuteModern(modern, "INSERT INTO wr_child VALUES ('c1', 1, 'beta'), ('c2', 3, 'ALPHA')");
    ExecuteModern(modern,
                  "INSERT INTO wr(k1, k2, u, v) VALUES (3, 'alpha', 'u2', 9.0) "
                  "ON CONFLICT(k1, k2) DO UPDATE SET v = excluded.v");
    ExecuteModern(modern, "UPDATE wr SET k1 = 4, k2 = 'BETA' WHERE k1 = 1 AND k2 = 'beta'");
    ExecuteModern(modern, "DELETE FROM wr WHERE k1 = 2");
    ExecuteModern(modern, "ANALYZE");
    ExecuteModern(modern, "VACUUM");
  }
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(k1||':'||k2||':'||u||':'||CAST(v AS INT)||':'||s, ',') "
                  "FROM (SELECT k1, k2, u, v, s FROM wr ORDER BY k1 DESC, k2)") !=
        "4:BETA:u1:2:40,3:Alpha:u2:9:30") {
      throw std::runtime_error{"SQLite read mismatch on Modern-created WITHOUT ROWID table"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(k1||':'||k2, ',') "
                  "FROM (SELECT k1, k2 FROM wr INDEXED BY idx_wr_v ORDER BY v)") !=
        "4:BETA,3:Alpha") {
      throw std::runtime_error{"SQLite secondary index mismatch on Modern WITHOUT ROWID table"};
    }
    if (QueryText(sqlite.get(), "SELECT group_concat(cid||':'||p1||':'||p2, ',') FROM wr_child") !=
        "c1:4:BETA,c2:3:ALPHA") {
      throw std::runtime_error{"SQLite FK cascade mismatch on Modern WITHOUT ROWID tables"};
    }
  }

  // Phase 2: Pinned SQLite creates WITHOUT ROWID table + secondary/partial indexes; Modern mutates
  // (INSERT, OR REPLACE, PK UPDATE, DELETE, CREATE INDEX backfill); SQLite verifies
  // integrity_check.
  {
    const Database sqlite{sqlite_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rev(a INT, b TEXT, c INT, PRIMARY KEY(a DESC, b)) WITHOUT ROWID;"
                  "CREATE INDEX idx_rev_c ON rev(c);"
                  "CREATE UNIQUE INDEX idx_rev_b_pos ON rev(b) WHERE c > 0;"
                  "INSERT INTO rev VALUES (1, 'x', 10), (2, 'y', 20), (3, 'x', -5);");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_path.string()));
    ExecuteModern(modern, "INSERT INTO rev VALUES (4, 'z', 30)");
    ExecuteModern(modern, "INSERT OR REPLACE INTO rev VALUES (5, 'x', 15)");
    ExecuteModern(modern, "UPDATE rev SET a = 6, c = 25 WHERE a = 2 AND b = 'y'");
    ExecuteModern(modern, "DELETE FROM rev WHERE a = 3");
    ExecuteModern(modern, "CREATE INDEX idx_rev_a_only ON rev(a)");
  }
  {
    const Database sqlite{sqlite_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(a||':'||b||':'||c, ',') "
                  "FROM (SELECT a, b, c FROM rev ORDER BY a DESC, b)") != "6:y:25,5:x:15,4:z:30") {
      throw std::runtime_error{"SQLite read mismatch after Modern DML on SQLite WITHOUT ROWID"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(a||':'||b, ',') "
                  "FROM (SELECT a, b FROM rev INDEXED BY idx_rev_a_only)") != "4:z,5:x,6:y") {
      throw std::runtime_error{
          "SQLite read mismatch on Modern-created index over SQLite WITHOUT ROWID"};
    }
  }
}

constexpr std::array<std::string_view, 16> kCrashCaseIds{
    "analyze-existing-stat1",
    "implicit-insert",
    "implicit-create",
    "implicit-create-index",
    "implicit-analyze",
    "indexed-dml-commit",
    "exact-rowid-move",
    "scan-rowid-move",
    "scan-delete",
    "explicit-commit",
    "constraint-then-commit",
    "named-rollback-then-commit",
    "transaction-savepoint-release",
    "create-full-rollback",
    "create-rollback-to",
    "full-dml-rollback",
};

constexpr std::array<int, 8> kPageSizes{
    512, 1024, 2048, 4096, 8192, 16384, 32768, 65536,
};

constexpr std::array<std::string_view, 20> kNonPageCaseIds{
    "alter-table",
    "analyze-stored-indexes",
    "concurrent-locking",
    "constraints-and-insert-select",
    "core-pragmas",
    "differential-trace",
    "drop-table-ctas",
    "foreign-keys",
    "generated-columns",
    "modern-created",
    "partial-indexes",
    "real-affinity-rounding",
    "sqlite-created",
    "alternating-ownership",
    "unsupported-boundaries",
    "upsert-returning-strict",
    "views-and-triggers",
    "wal-interop",
    "window-functions",
    "without-rowid-writes",
};

constexpr std::array<std::string_view, 44> kAllCaseIds{
    "alter-table",
    "alternating-ownership",
    "analyze-existing-stat1",
    "analyze-stored-indexes",
    "concurrent-locking",
    "constraint-then-commit",
    "constraints-and-insert-select",
    "core-pragmas",
    "create-full-rollback",
    "create-rollback-to",
    "differential-trace",
    "drop-table-ctas",
    "exact-rowid-move",
    "explicit-commit",
    "foreign-keys",
    "full-dml-rollback",
    "generated-columns",
    "implicit-analyze",
    "implicit-create",
    "implicit-create-index",
    "implicit-insert",
    "indexed-dml-commit",
    "modern-created",
    "named-rollback-then-commit",
    "page-size-1024",
    "page-size-16384",
    "page-size-2048",
    "page-size-32768",
    "page-size-4096",
    "page-size-512",
    "page-size-65536",
    "page-size-8192",
    "partial-indexes",
    "real-affinity-rounding",
    "scan-delete",
    "scan-rowid-move",
    "sqlite-created",
    "transaction-savepoint-release",
    "unsupported-boundaries",
    "upsert-returning-strict",
    "views-and-triggers",
    "wal-interop",
    "window-functions",
    "without-rowid-writes",
};

struct CommandLineOptions {
  std::optional<std::string_view> case_id{};
  std::optional<std::size_t> cut{};
  std::optional<bool> writes_are_durable{};
};

[[nodiscard]] std::string ShellQuote(std::string_view value) {
  std::string quoted{"'"};
  for (const char character : value) {
    if (character == '\'') {
      quoted.append("'\\''");
    } else {
      quoted.push_back(character);
    }
  }
  quoted.push_back('\'');
  return quoted;
}

[[nodiscard]] bool IsCrashCase(std::string_view case_id) {
  return std::ranges::find(kCrashCaseIds, case_id) != kCrashCaseIds.end();
}

[[nodiscard]] std::optional<int> PageSizeCase(std::string_view case_id) {
  for (const int page_size : kPageSizes) {
    if (case_id == "page-size-" + std::to_string(page_size)) {
      return page_size;
    }
  }
  return std::nullopt;
}

[[nodiscard]] bool IsNonCrashCase(std::string_view case_id) {
  return std::ranges::find(kNonPageCaseIds, case_id) != kNonPageCaseIds.end() ||
         PageSizeCase(case_id).has_value();
}

[[nodiscard]] CommandLineOptions ParseCommandLine(int argument_count, char* const* arguments) {
  CommandLineOptions options;
  for (int index = 1; index < argument_count; ++index) {
    const std::string_view argument = arguments[index];
    const auto next_value = [&]() -> std::string_view {
      if (index + 1 >= argument_count) {
        throw std::runtime_error{std::string{argument} + " requires a value"};
      }
      return arguments[++index];
    };
    if (argument == "--case") {
      if (options.case_id.has_value()) {
        throw std::runtime_error{"--case may be specified only once"};
      }
      options.case_id = next_value();
    } else if (argument == "--cut") {
      if (options.cut.has_value()) {
        throw std::runtime_error{"--cut may be specified only once"};
      }
      const std::string_view value = next_value();
      std::size_t cut = 0;
      const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), cut);
      if (error != std::errc{} || end != value.data() + value.size() || cut == 0U) {
        throw std::runtime_error{"--cut requires a positive decimal integer"};
      }
      options.cut = cut;
    } else if (argument == "--durability") {
      if (options.writes_are_durable.has_value()) {
        throw std::runtime_error{"--durability may be specified only once"};
      }
      const std::string_view value = next_value();
      if (value == "volatile") {
        options.writes_are_durable = false;
      } else if (value == "durable") {
        options.writes_are_durable = true;
      } else {
        throw std::runtime_error{"--durability requires volatile or durable"};
      }
    } else {
      throw std::runtime_error{"unknown argument: " + std::string{argument}};
    }
  }

  if (!options.case_id.has_value()) {
    if (options.cut.has_value() || options.writes_are_durable.has_value()) {
      throw std::runtime_error{"--cut and --durability require --case"};
    }
    return options;
  }
  if (!IsCrashCase(options.case_id.value()) && !IsNonCrashCase(options.case_id.value())) {
    throw std::runtime_error{"unknown compatibility case: " + std::string{options.case_id.value()}};
  }
  if (!IsCrashCase(options.case_id.value()) &&
      (options.cut.has_value() || options.writes_are_durable.has_value())) {
    throw std::runtime_error{"--cut and --durability apply only to crash cases"};
  }
  return options;
}

void RunCrashCases(const TemporaryDirectory& directory, const CommandLineOptions& options,
                   std::string_view executable) {
  CrashVerifierContext crash_context{.directory = &directory};
  const modern_sqlite::test::WriteSessionCrashVerification crash_verification{
      .context = &crash_context,
      .verify = VerifyCrashImageWithSqlite,
      .scenario_filter = options.case_id.value_or(std::string_view{}),
      .cut_filter = options.cut,
      .durability_filter = options.writes_are_durable,
      .executable = executable,
  };
  modern_sqlite::test::RunWriteSessionCrashHarness(crash_verification);
  modern_sqlite::test::RunWriteSessionTransactionCrashHarness(crash_verification);
}

void RunNonCrashCase(std::string_view case_id, const TemporaryDirectory& directory,
                     std::string_view executable) {
  if (case_id == "differential-trace") {
    VerifyDifferentialTrace(directory.DatabasePath("modern-trace"),
                            directory.DatabasePath("sqlite-trace"));
  } else if (case_id == "modern-created") {
    VerifyModernCreated(directory.DatabasePath("modern-created"));
  } else if (case_id == "sqlite-created") {
    VerifySqliteCreated(directory.DatabasePath("sqlite-created"));
  } else if (case_id == "alternating-ownership") {
    VerifyAlternatingOwnership(directory.DatabasePath("alternating-ownership"));
  } else if (case_id == "concurrent-locking") {
    VerifyConcurrentLocking(directory.DatabasePath("concurrent-locking"), directory, executable);
  } else if (case_id == "wal-interop") {
    VerifyWalInterop(directory.DatabasePath("sqlite-wal"), directory.DatabasePath("modern-wal"),
                     directory, executable);
  } else if (case_id == "window-functions") {
    VerifyWindowFunctionsDifferential(directory.DatabasePath("window-functions"));
  } else if (case_id == "constraints-and-insert-select") {
    VerifyConstraintsAndInsertSelectDifferential(directory.DatabasePath("constraints-modern"),
                                                 directory.DatabasePath("constraints-sqlite"),
                                                 directory.DatabasePath("constraints-reverse"));
  } else if (case_id == "views-and-triggers") {
    VerifyViewsAndTriggersDifferential(directory.DatabasePath("vt-modern"),
                                       directory.DatabasePath("vt-sqlite"),
                                       directory.DatabasePath("vt-reverse"));
  } else if (case_id == "foreign-keys") {
    VerifyForeignKeysDifferential(directory.DatabasePath("fk-modern"),
                                  directory.DatabasePath("fk-sqlite"),
                                  directory.DatabasePath("fk-reverse"));
  } else if (case_id == "upsert-returning-strict") {
    VerifyUpsertReturningStrictDifferential(directory.DatabasePath("urs-modern"),
                                            directory.DatabasePath("urs-sqlite"),
                                            directory.DatabasePath("urs-reverse"));
  } else if (case_id == "alter-table") {
    VerifyAlterTableDifferential(directory.DatabasePath("alter-modern"),
                                 directory.DatabasePath("alter-sqlite"),
                                 directory.DatabasePath("alter-reverse"));
  } else if (case_id == "drop-table-ctas") {
    VerifyDropTableAndCtasDifferential(directory.DatabasePath("drop-ctas-modern"),
                                       directory.DatabasePath("drop-ctas-sqlite"),
                                       directory.DatabasePath("drop-ctas-reverse"));
  } else if (case_id == "core-pragmas") {
    VerifyCorePragmasDifferential(directory.DatabasePath("pragmas-modern"),
                                  directory.DatabasePath("pragmas-sqlite"),
                                  directory.DatabasePath("pragmas-reverse"));
  } else if (case_id == "generated-columns") {
    VerifyGeneratedColumnsDifferential(directory.DatabasePath("gencol-modern"),
                                       directory.DatabasePath("gencol-sqlite"),
                                       directory.DatabasePath("gencol-reverse"));
  } else if (case_id == "unsupported-boundaries") {
    VerifyUnsupportedMutationBoundaries(directory.DatabasePath("unsupported-boundaries"));
  } else if (case_id == "analyze-stored-indexes") {
    VerifyAnalyzeStoredIndexes(directory.DatabasePath("analyze-stored-indexes"));
  } else if (case_id == "partial-indexes") {
    VerifyPartialIndexesInterop(directory.DatabasePath("partial-modern"),
                                directory.DatabasePath("partial-sqlite"));
  } else if (case_id == "without-rowid-writes") {
    VerifyWithoutRowIdWritesInterop(directory.DatabasePath("wr-modern"),
                                    directory.DatabasePath("wr-sqlite"));
  } else if (case_id == "real-affinity-rounding") {
    VerifyRealAffinityRounding(directory.DatabasePath("real-affinity-rounding"));
  } else {
    VerifyOnePageSize(
        directory, TakeOptional(PageSizeCase(case_id), "page-size compatibility case is invalid"));
  }
}

void RunNamedNonCrashCase(std::string_view case_id, const TemporaryDirectory& directory,
                          std::string_view executable) {
  try {
    RunNonCrashCase(case_id, directory, executable);
  } catch (const std::exception& error) {
    throw std::runtime_error{"case " + std::string{case_id} + ": " + error.what() +
                             "\nreproduce: " + ShellQuote(executable) + " --case " +
                             std::string{case_id}};
  }
}

void RunNamedCase(const CommandLineOptions& options, const TemporaryDirectory& directory,
                  std::string_view executable, modern_sqlite::test_support::TestProgress& progress,
                  std::size_t index) {
  const std::string_view case_id = TakeOptional(options.case_id, "compatibility case is missing");
  progress.Report("begin", index, case_id);
  if (IsCrashCase(case_id)) {
    RunCrashCases(directory, options, executable);
  } else {
    RunNamedNonCrashCase(case_id, directory, executable);
  }
  progress.Report("end", index, case_id);
}

void RunAllCases(const TemporaryDirectory& directory, std::string_view executable,
                 modern_sqlite::test_support::TestProgress& progress) {
  if (!std::ranges::is_sorted(kAllCaseIds) ||
      std::ranges::adjacent_find(kAllCaseIds) != kAllCaseIds.end()) {
    throw std::runtime_error{"compatibility case registry is not unique lexical order"};
  }
  std::size_t index = 0;
  for (const std::string_view case_id : kAllCaseIds) {
    CommandLineOptions selected;
    selected.case_id = case_id;
    RunNamedCase(selected, directory, executable, progress, index++);
  }
  progress.Report("complete", index, "all original compatibility assertions passed");
}

}  // namespace

int main(int argument_count, char* const* arguments) try {
  if (argument_count == 6 && std::string_view{arguments[1]} == "--lock-worker") {
    return RunLockWorker(arguments[2], std::filesystem::path{arguments[3]},
                         std::filesystem::path{arguments[4]}, std::filesystem::path{arguments[5]});
  }
  const CommandLineOptions options = ParseCommandLine(argument_count, arguments);
  modern_sqlite::test_support::TestProgress progress{"write-session-progress"};
  const TemporaryDirectory directory;
  std::cerr << "write-session-root path=" << directory.RootPath().string() << '\n';
  if (!std::cerr.good()) {
    throw std::runtime_error{"could not publish write compatibility fixture path"};
  }
  const std::string_view executable = arguments[0];
  if (!options.case_id.has_value()) {
    RunAllCases(directory, executable, progress);
  } else {
    RunNamedCase(options, directory, executable, progress, 0);
    progress.Report("complete", 1, "all original selected-case assertions passed");
  }
  return 0;
} catch (const std::exception& error) {
  static_cast<void>(std::fprintf(stderr, "%s\n", error.what()));
  return 1;
}
