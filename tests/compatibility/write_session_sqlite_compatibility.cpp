#include "tests/compatibility/write_session_sqlite_compatibility_support.hpp"

namespace {

using namespace modern_sqlite::write_compat_support;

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
