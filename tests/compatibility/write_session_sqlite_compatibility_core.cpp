#include "tests/compatibility/write_session_sqlite_compatibility_support.hpp"

namespace modern_sqlite::write_compat_support {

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

}  // namespace modern_sqlite::write_compat_support
