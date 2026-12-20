#include "tests/compatibility/write_session_sqlite_compatibility_support.hpp"

namespace modern_sqlite::write_compat_support {

void RequireStatus(modern_sqlite::Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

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

}  // namespace modern_sqlite::write_compat_support
