#include "tests/compatibility/write_session_sqlite_compatibility_support.hpp"

namespace modern_sqlite::write_compat_support {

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

}  // namespace modern_sqlite::write_compat_support
