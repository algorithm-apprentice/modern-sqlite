#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDir final {
 public:
  explicit TempDir(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern-sqlite-wr-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
            std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(dir_);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] std::filesystem::path DbPath(std::string_view name = "test.db") const {
    return dir_ / name;
  }

 private:
  std::filesystem::path dir_;
};

template <typename T>
T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value()) << sql;
  while (true) {
    auto step = prepared.statement->Step();
    ASSERT_TRUE(step.has_value()) << sql << " -> " << step.error().ToString();
    if (*step == WriteStep::Done) {
      break;
    }
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

[[nodiscard]] Result<void> TryExec(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return {};
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status fin = prepared->statement->Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

[[nodiscard]] std::string FormatValue(const SqlValue& v) {
  switch (v.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      return std::to_string(v.integer_value().value_or(0));
    case SqlValueType::Real: {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "%.6g", v.real_value().value_or(0.0));
      return std::string{buf};
    }
    case SqlValueType::Text:
      return std::string{v.text_value().value_or(Utf8View{}).bytes()};
    case SqlValueType::Blob: {
      const auto bytes = v.blob_value().value_or(ByteView{});
      return "BLOB(" + std::to_string(bytes.size()) + ")";
    }
  }
  return "?";
}

[[nodiscard]] std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  EXPECT_TRUE(prepared.statement.has_value()) << sql;
  std::vector<std::string> rows;
  while (true) {
    auto step = prepared.statement->Step();
    if (!step.has_value()) {
      throw std::runtime_error(std::string{sql} + " -> " + step.error().ToString());
    }
    if (*step == WriteStep::Done) {
      break;
    }
    std::string line;
    const auto vals = prepared.statement->row();
    for (std::size_t i = 0; i < vals.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(vals[i]));
    }
    rows.push_back(std::move(line));
  }
  EXPECT_TRUE(prepared.statement->Finalize().has_value());
  return rows;
}

void ExpectIntegrityOk(WriteSession& session) {
  const auto res = QueryRows(session, "PRAGMA integrity_check");
  ASSERT_EQ(1U, res.size());
  EXPECT_EQ("ok", res[0]);
}

TEST(WithoutRowIdWriteTest, CreateTableSchemaAndNegativeValidation) {
  auto session = Must(WriteSession::Open(":memory:"));

  // Negative DDL rules matching SQLite 3.54.
  auto missing_pk = TryExec(session, "CREATE TABLE no_pk(a INT, b TEXT) WITHOUT ROWID");
  EXPECT_FALSE(missing_pk.has_value());

  auto autoinc =
      TryExec(session, "CREATE TABLE bad_ai(id INTEGER PRIMARY KEY AUTOINCREMENT) WITHOUT ROWID");
  EXPECT_FALSE(autoinc.has_value());

  auto gen_pk =
      TryExec(session,
              "CREATE TABLE bad_gen_pk(a INT, g INT GENERATED ALWAYS AS (a+1) STORED PRIMARY KEY) "
              "WITHOUT ROWID");
  EXPECT_FALSE(gen_pk.has_value());

  auto check_rowid =
      TryExec(session, "CREATE TABLE bad_chk(k INT PRIMARY KEY, CHECK(rowid > 0)) WITHOUT ROWID");
  EXPECT_FALSE(check_rowid.has_value());

  auto gen_rowid = TryExec(
      session,
      "CREATE TABLE bad_gen(k INT PRIMARY KEY, g INT GENERATED ALWAYS AS (rowid + 1) VIRTUAL) "
      "WITHOUT ROWID");
  EXPECT_FALSE(gen_rowid.has_value());

  // Valid shapes: PK only, PK + UNIQUE (both orders), duplicate PK col, PK+UNIQUE dedup.
  Exec(session, "CREATE TABLE t1(k INT PRIMARY KEY, v TEXT) WITHOUT ROWID");
  Exec(session, "CREATE TABLE t2(k INT PRIMARY KEY, u TEXT UNIQUE, v TEXT) WITHOUT ROWID");
  Exec(session,
       "CREATE TABLE t3(a INT, b TEXT, u INT, UNIQUE(u), PRIMARY KEY(a, b)) WITHOUT ROWID");
  Exec(session, "CREATE TABLE t4(k INT PRIMARY KEY UNIQUE, v TEXT) WITHOUT ROWID");
  Exec(session, "CREATE TABLE t5(a INT, b INT, PRIMARY KEY(a, a)) WITHOUT ROWID");
  Exec(session, "CREATE TABLE t6(k INT PRIMARY KEY, v TEXT) STRICT, WITHOUT ROWID");
  Exec(session, "CREATE TABLE t7(k INT PRIMARY KEY, v TEXT) WITHOUT ROWID, STRICT");

  // Verify sqlite_schema autoindex numbering matches SQLite 3.54 exactly:
  // t1/t4/t5 have NO autoindex rows in sqlite_schema; t2 has _2; t3 has _1.
  const auto autoindexes = QueryRows(
      session,
      "SELECT tbl_name, name FROM sqlite_schema WHERE type='index' ORDER BY tbl_name, name");
  const std::vector<std::string> expected{"t2|sqlite_autoindex_t2_2", "t3|sqlite_autoindex_t3_1"};
  EXPECT_EQ(expected, autoindexes);

  // Reject implicit rowid references on WITHOUT ROWID tables, unless real column named rowid.
  EXPECT_FALSE(TryExec(session, "INSERT INTO t1(rowid, k, v) VALUES (1, 1, 'a')").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t1 SET rowid = 2").has_value());
  EXPECT_FALSE(TryExec(session, "SELECT rowid FROM t1").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_p ON t1(v) WHERE rowid > 0").has_value());

  // Real user column named 'rowid' IS allowed on WITHOUT ROWID tables.
  Exec(session, "CREATE TABLE real_rid(rowid TEXT PRIMARY KEY, v INT) WITHOUT ROWID");
  Exec(session, "INSERT INTO real_rid(rowid, v) VALUES ('abc', 10)");
  EXPECT_EQ((std::vector<std::string>{"abc|10"}),
            QueryRows(session, "SELECT rowid, v FROM real_rid"));

  ExpectIntegrityOk(session);
}

TEST(WithoutRowIdWriteTest, BasicCrudCompositePkDescCollationAndPersistence) {
  const TempDir tmp{"crud"};
  const std::string db_path = tmp.DbPath().string();

  {
    auto session = Must(WriteSession::Open(db_path));
    Exec(session,
         "CREATE TABLE kv(k1 INT, k2 TEXT COLLATE NOCASE, val REAL, note TEXT DEFAULT 'ok', "
         "PRIMARY KEY(k1 DESC, k2)) WITHOUT ROWID");
    Exec(session, "CREATE INDEX idx_val ON kv(val)");
    Exec(session, "CREATE UNIQUE INDEX idx_note_pos ON kv(note) WHERE val > 0");
    Exec(session, "CREATE INDEX idx_pk_only ON kv(k1, k2 COLLATE NOCASE)");

    Exec(session,
         "INSERT INTO kv(k1, k2, val, note) VALUES "
         "(1, 'beta', 2.0, 'n1'), (3, 'Alpha', 1.5, 'n2'), (2, 'gamma', -5.0, 'dup'), "
         "(2, 'delta', -1.0, 'dup')");
    EXPECT_EQ(4U, session.changes());

    // Natural scan order respects PRIMARY KEY(k1 DESC, k2 ASC COLLATE NOCASE).
    EXPECT_EQ((std::vector<std::string>{"3|Alpha|1.5|n2", "2|delta|-1|dup", "2|gamma|-5|dup",
                                        "1|beta|2|n1"}),
              QueryRows(session, "SELECT k1, k2, val, note FROM kv"));

    // Secondary index scan & partial unique index enforcement.
    EXPECT_EQ((std::vector<std::string>{"2|gamma", "2|delta", "3|Alpha", "1|beta"}),
              QueryRows(session, "SELECT k1, k2 FROM kv INDEXED BY idx_val ORDER BY val"));
    EXPECT_FALSE(TryExec(session, "INSERT INTO kv VALUES (4, 'z', 9.0, 'n1')").has_value());
    // Partial index excludes val <= 0, so 'n1' with val = 0 succeeds!
    Exec(session, "INSERT INTO kv VALUES (4, 'z', 0.0, 'n1')");

    // NOCASE PK conflict vs case-only PK update on same row.
    EXPECT_FALSE(TryExec(session, "INSERT INTO kv VALUES (3, 'ALPHA', 7.0, 'x')").has_value());
    Exec(session, "UPDATE kv SET k2 = 'ALPHA', val = 10.0 WHERE k1 = 3 AND k2 = 'alpha'");
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ((std::vector<std::string>{"3|ALPHA|10|n2"}),
              QueryRows(session, "SELECT k1, k2, val, note FROM kv WHERE k1 = 3"));

    // PK move update + partial index membership transitions.
    Exec(session, "UPDATE kv SET k1 = 5, val = -2.0 WHERE k1 = 1 AND k2 = 'beta'");
    EXPECT_EQ(1U, session.changes());
    // Now 'n1' is no longer in idx_note_pos, so inserting another positive 'n1' succeeds.
    Exec(session, "INSERT INTO kv VALUES (6, 'new', 3.0, 'n1')");

    // Delete via secondary index hint.
    Exec(session, "DELETE FROM kv INDEXED BY idx_val WHERE val < 0");
    EXPECT_EQ(3U, session.changes());
    EXPECT_EQ((std::vector<std::string>{"6|new|3|n1", "4|z|0|n1", "3|ALPHA|10|n2"}),
              QueryRows(session, "SELECT k1, k2, val, note FROM kv"));

    // Backfill CREATE [UNIQUE] INDEX on non-empty WITHOUT ROWID table.
    Exec(session, "CREATE INDEX idx_backfill_k2 ON kv(k2 DESC)");
    EXPECT_EQ((std::vector<std::string>{"4|z", "6|new", "3|ALPHA"}),
              QueryRows(session, "SELECT k1, k2 FROM kv INDEXED BY idx_backfill_k2"));
    EXPECT_FALSE(TryExec(session, "CREATE UNIQUE INDEX idx_bad_uniq ON kv(note)").has_value());
    Exec(session, "CREATE UNIQUE INDEX idx_good_partial ON kv(note) WHERE k1 != 4");

    ExpectIntegrityOk(session);
  }

  // Reopen from disk and verify full catalog + data + secondary indexes + ANALYZE + REINDEX.
  {
    auto session = Must(WriteSession::Open(db_path));
    EXPECT_EQ((std::vector<std::string>{"6|new|3|n1", "4|z|0|n1", "3|ALPHA|10|n2"}),
              QueryRows(session, "SELECT k1, k2, val, note FROM kv"));
    Exec(session, "REINDEX kv");
    Exec(session, "ANALYZE kv");
    ExpectIntegrityOk(session);
  }
}

TEST(WithoutRowIdWriteTest, ConflictModesStrictNotNullCheckGeneratedColumnsAndHooks) {
  auto session = Must(WriteSession::Open(":memory:"));

  // Track update_hook and last_insert_rowid() parity.
  int hook_calls = 0;
  session.SetUpdateHook(
      [](void* ud, int, const char*, const char*, std::int64_t) { ++(*static_cast<int*>(ud)); },
      &hook_calls);

  Exec(session, "CREATE TABLE rowid_tbl(id INTEGER PRIMARY KEY, x TEXT)");
  Exec(session, "INSERT INTO rowid_tbl VALUES (42, 'hi')");
  EXPECT_EQ(42, session.last_insert_rowid());
  EXPECT_EQ(1, hook_calls);

  Exec(session,
       "CREATE TABLE t("
       "  k INT PRIMARY KEY,"
       "  u TEXT UNIQUE ON CONFLICT REPLACE,"
       "  v INT NOT NULL DEFAULT 10 CHECK(v > 0),"
       "  s INT GENERATED ALWAYS AS (k * 2) STORED,"
       "  virt INT GENERATED ALWAYS AS (v + 1) VIRTUAL"
       ") STRICT, WITHOUT ROWID");
  Exec(session, "CREATE INDEX idx_virt ON t(virt) WHERE virt > 5");

  Exec(session, "INSERT INTO t(k, u, v) VALUES (1, 'a', 5), (2, 'b', 8)");
  // WITHOUT ROWID insert must NOT change last_insert_rowid() and must NOT invoke update_hook.
  EXPECT_EQ(42, session.last_insert_rowid());
  EXPECT_EQ(1, hook_calls);
  EXPECT_EQ((std::vector<std::string>{"1|a|5|2|6", "2|b|8|4|9"}),
            QueryRows(session, "SELECT k, u, v, s, virt FROM t"));

  // Implicit NOT NULL on PK & STRICT NOT ignored by OR IGNORE.
  EXPECT_FALSE(TryExec(session, "INSERT INTO t(k, u, v) VALUES (NULL, 'c', 5)").has_value());
  EXPECT_FALSE(
      TryExec(session, "INSERT OR IGNORE INTO t(k, u, v) VALUES ('bad', 'c', 5)").has_value());
  Exec(session, "INSERT OR IGNORE INTO t(k, u, v) VALUES (NULL, 'c', 5)");
  EXPECT_EQ(0U, session.changes());

  // CHECK violation obeys OR IGNORE, fails on ABORT.
  EXPECT_FALSE(TryExec(session, "INSERT INTO t(k, u, v) VALUES (3, 'c', -1)").has_value());
  Exec(session, "INSERT OR IGNORE INTO t(k, u, v) VALUES (3, 'c', -1)");
  EXPECT_EQ(0U, session.changes());

  // Phase A (PK ABORT) checked BEFORE Phase B (u UNIQUE ON CONFLICT REPLACE):
  // Inserting (1, 'b', 9) conflicts on PK=1 (ABORT) and u='b' (REPLACE); row 2 MUST survive!
  EXPECT_FALSE(TryExec(session, "INSERT INTO t(k, u, v) VALUES (1, 'b', 9)").has_value());
  EXPECT_EQ((std::vector<std::string>{"1|a|5|2|6", "2|b|8|4|9"}),
            QueryRows(session, "SELECT k, u, v, s, virt FROM t"));

  // Phase B REPLACE on u='b' with fresh PK=3 replaces row 2.
  Exec(session, "INSERT INTO t(k, u, v) VALUES (3, 'b', 12)");
  EXPECT_EQ((std::vector<std::string>{"1|a|5|2|6", "3|b|12|6|13"}),
            QueryRows(session, "SELECT k, u, v, s, virt FROM t"));

  // Statement-level OR REPLACE replaces BOTH PK and u conflicts.
  Exec(session, "INSERT OR REPLACE INTO t(k, u, v) VALUES (1, 'b', 20)");
  EXPECT_EQ((std::vector<std::string>{"1|b|20|2|21"}),
            QueryRows(session, "SELECT k, u, v, s, virt FROM t"));

  // OR FAIL preserves prior rows in a multi-row INSERT.
  auto fail_res = TryExec(
      session, "INSERT OR FAIL INTO t(k, u, v) VALUES (10, 'x', 7), (1, 'y', 8), (11, 'z', 9)");
  ASSERT_FALSE(fail_res.has_value());
  EXPECT_EQ(ErrorCode::Constraint, fail_res.error().code());
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|b|20|2|21", "10|x|7|20|8"}),
            QueryRows(session, "SELECT k, u, v, s, virt FROM t"));

  // OR ROLLBACK rolls back the entire explicit transaction.
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO t(k, u, v) VALUES (20, 'm', 3)");
  auto rb_res = TryExec(session, "INSERT OR ROLLBACK INTO t(k, u, v) VALUES (1, 'n', 4)");
  ASSERT_FALSE(rb_res.has_value());
  EXPECT_EQ(ErrorCode::Constraint, rb_res.error().code());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ((std::vector<std::string>{"1|b|20|2|21", "10|x|7|20|8"}),
            QueryRows(session, "SELECT k, u, v, s, virt FROM t"));

  // NOT NULL ON CONFLICT REPLACE with DEFAULT on WITHOUT ROWID PK.
  Exec(session,
       "CREATE TABLE tdef(k INT PRIMARY KEY NOT NULL ON CONFLICT REPLACE DEFAULT 7, v TEXT) "
       "WITHOUT ROWID");
  Exec(session, "INSERT INTO tdef VALUES (NULL, 'def')");
  EXPECT_EQ((std::vector<std::string>{"7|def"}), QueryRows(session, "SELECT k, v FROM tdef"));
  Exec(session, "INSERT OR REPLACE INTO tdef DEFAULT VALUES");
  EXPECT_EQ((std::vector<std::string>{"7|NULL"}), QueryRows(session, "SELECT k, v FROM tdef"));

  ExpectIntegrityOk(session);
}

TEST(WithoutRowIdWriteTest, UpsertReturningTriggersAndForeignKeys) {
  auto session = Must(WriteSession::Open(":memory:"));
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "PRAGMA recursive_triggers = ON");

  Exec(session, "CREATE TABLE audit(msg TEXT)");
  Exec(session,
       "CREATE TABLE parent(pk1 TEXT, pk2 INT, label TEXT, PRIMARY KEY(pk1, pk2)) WITHOUT ROWID");
  Exec(session,
       "CREATE TABLE child("
       "  cid TEXT PRIMARY KEY,"
       "  p1 TEXT,"
       "  p2 INT,"
       "  val INT,"
       "  FOREIGN KEY(p1, p2) REFERENCES parent(pk1, pk2) ON UPDATE CASCADE ON DELETE CASCADE"
       ") WITHOUT ROWID");
  Exec(session,
       "CREATE TABLE self_ref("
       "  id TEXT PRIMARY KEY,"
       "  parent_id TEXT REFERENCES self_ref(id) DEFERRABLE INITIALLY DEFERRED"
       ") WITHOUT ROWID");

  Exec(session,
       "CREATE TRIGGER tr_p_ins AFTER INSERT ON parent "
       "BEGIN INSERT INTO audit VALUES('ins:' || NEW.pk1 || ':' || NEW.pk2); END");
  Exec(session,
       "CREATE TRIGGER tr_p_upd AFTER UPDATE ON parent "
       "BEGIN INSERT INTO audit VALUES('upd:' || OLD.label || '->' || NEW.label); END");
  Exec(session,
       "CREATE TRIGGER tr_p_del BEFORE DELETE ON parent "
       "BEGIN INSERT INTO audit VALUES('del:' || OLD.pk1 || ':' || OLD.pk2); END");

  // INSERT + RETURNING + AFTER INSERT trigger.
  EXPECT_EQ((std::vector<std::string>{"a|1|one", "b|2|two"}),
            QueryRows(session,
                      "INSERT INTO parent VALUES ('a', 1, 'one'), ('b', 2, 'two') "
                      "RETURNING pk1, pk2, label"));

  // UPSERT ON CONFLICT (pk1, pk2) DO UPDATE with alias, excluded.*, WHERE, and RETURNING.
  EXPECT_EQ((std::vector<std::string>{"a|1|ONE"}),
            QueryRows(session,
                      "INSERT INTO parent AS p VALUES ('a', 1, 'ONE'), ('b', 2, 'skip') "
                      "ON CONFLICT(pk1, pk2) DO UPDATE SET label = excluded.label "
                      "WHERE excluded.label != 'skip' RETURNING pk1, pk2, label"));

  // UPSERT DO NOTHING.
  Exec(session, "INSERT INTO parent VALUES ('a', 1, 'ignored') ON CONFLICT DO NOTHING");
  EXPECT_EQ(0U, session.changes());

  // Child insert respecting composite FK into WITHOUT ROWID parent.
  Exec(session, "INSERT INTO child VALUES ('c1', 'a', 1, 100), ('c2', 'b', 2, 200)");
  EXPECT_FALSE(TryExec(session, "INSERT INTO child VALUES ('c3', 'nope', 9, 0)").has_value());

  // ON UPDATE CASCADE from WITHOUT ROWID parent to WITHOUT ROWID child.
  Exec(session, "UPDATE parent SET pk1 = 'aa', label = 'renamed' WHERE pk1 = 'a' AND pk2 = 1");
  EXPECT_EQ((std::vector<std::string>{"c1|aa|1|100", "c2|b|2|200"}),
            QueryRows(session, "SELECT cid, p1, p2, val FROM child"));

  // ON DELETE CASCADE from WITHOUT ROWID parent to WITHOUT ROWID child + RETURNING.
  EXPECT_EQ((std::vector<std::string>{"b|2"}),
            QueryRows(session, "DELETE FROM parent WHERE pk1 = 'b' RETURNING pk1, pk2"));
  EXPECT_EQ((std::vector<std::string>{"c1|aa|1|100"}),
            QueryRows(session, "SELECT cid, p1, p2, val FROM child"));

  // Self-referencing deferred FK on WITHOUT ROWID table.
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO self_ref VALUES ('n1', 'n2')");
  Exec(session, "INSERT INTO self_ref VALUES ('n2', 'n1')");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "PRAGMA foreign_key_check"));

  // DROP TABLE on non-empty WITHOUT ROWID parent with active FK child cascades & succeeds!
  Exec(session, "DROP TABLE parent");
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "SELECT * FROM child"));

  // Verify triggers fired in exact order.
  EXPECT_EQ((std::vector<std::string>{"ins:a:1", "ins:b:2", "upd:one->ONE", "upd:ONE->renamed",
                                      "del:b:2"}),
            QueryRows(session, "SELECT msg FROM audit"));

  ExpectIntegrityOk(session);
}

TEST(WithoutRowIdWriteTest, TempAttachVacuumAlterInterleavedAndLargeSplits) {
  const TempDir tmp{"multi"};
  const std::string main_path = tmp.DbPath("main.db").string();
  const std::string aux_path = tmp.DbPath("aux.db").string();
  const std::string vac_path = tmp.DbPath("vac.db").string();

  auto session = Must(WriteSession::Open(main_path));
  Exec(session, "PRAGMA journal_mode = WAL");
  Exec(session, "ATTACH DATABASE '" + aux_path + "' AS aux");

  // Main, TEMP, and ATTACHed WITHOUT ROWID tables.
  Exec(session,
       "CREATE TABLE wr_main(k TEXT PRIMARY KEY, n INT, pad TEXT, "
       "g INT GENERATED ALWAYS AS (n * 10) VIRTUAL) WITHOUT ROWID");
  Exec(session, "CREATE INDEX idx_main_n ON wr_main(n) WHERE n >= 50");
  Exec(session, "CREATE TEMP TABLE wr_temp(k INT PRIMARY KEY, v TEXT) WITHOUT ROWID");
  Exec(session, "CREATE TABLE aux.wr_aux(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID");

  // Insert 250 rows with substantial payloads to force multi-level B-tree splits & overflow.
  Exec(session, "BEGIN");
  for (int i = 0; i < 250; ++i) {
    const std::string pad(120U, static_cast<char>('a' + (i % 26)));
    Exec(session, "INSERT INTO wr_main(k, n, pad) VALUES ('k" + std::to_string(1000 + i) + "', " +
                      std::to_string(i) + ", '" + pad + "')");
  }
  Exec(session, "SAVEPOINT sp1");
  Exec(session, "DELETE FROM wr_main WHERE n < 50");
  EXPECT_EQ((std::vector<std::string>{"200"}), QueryRows(session, "SELECT count(*) FROM wr_main"));
  Exec(session, "ROLLBACK TO sp1");
  Exec(session, "RELEASE sp1");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"250"}), QueryRows(session, "SELECT count(*) FROM wr_main"));

  // TEMP and ATTACHed DML + cross-DB INSERT SELECT.
  Exec(session, "INSERT INTO wr_temp VALUES (1, 't1'), (2, 't2')");
  Exec(session, "UPDATE wr_temp SET v = 't1_upd' WHERE k = 1");
  Exec(session, "INSERT INTO aux.wr_aux SELECT k, n FROM wr_main WHERE n < 5");
  Exec(session, "DELETE FROM aux.wr_aux WHERE v = 2");
  EXPECT_EQ((std::vector<std::string>{"1|t1_upd", "2|t2"}),
            QueryRows(session, "SELECT k, v FROM wr_temp"));
  EXPECT_EQ((std::vector<std::string>{"k1000|0", "k1001|1", "k1003|3", "k1004|4"}),
            QueryRows(session, "SELECT k, v FROM aux.wr_aux"));

  // Single-connection interleaved active SELECT while mutating WITHOUT ROWID table.
  {
    auto reader =
        Must(session.Prepare(Utf8View{"SELECT k, n FROM wr_main WHERE n < 10 ORDER BY k"}));
    ASSERT_TRUE(reader.statement.has_value());
    ASSERT_EQ(WriteStep::Row, Must(reader.statement->Step()));
    Exec(session, "UPDATE wr_main SET n = n + 1000 WHERE k = 'k1005'");
    int seen = 1;
    while (Must(reader.statement->Step()) == WriteStep::Row) {
      ++seen;
    }
    EXPECT_GE(seen, 1);
    ASSERT_TRUE(reader.statement->Finalize().has_value());
  }

  // ALTER TABLE ADD/DROP/RENAME COLUMN on Modern-created WITHOUT ROWID table.
  Exec(session, "ALTER TABLE wr_main ADD COLUMN tag TEXT DEFAULT 'v1'");
  Exec(session, "UPDATE wr_main SET tag = 'v2' WHERE k = 'k1000'");
  EXPECT_EQ((std::vector<std::string>{"k1000|v2", "k1001|v1"}),
            QueryRows(session, "SELECT k, tag FROM wr_main WHERE k IN ('k1000', 'k1001')"));
  Exec(session, "ALTER TABLE wr_main DROP COLUMN pad");

  // VACUUM and VACUUM INTO on database with WITHOUT ROWID table + partial index + virtual column.
  Exec(session, "DELETE FROM wr_main WHERE n >= 20 AND n < 200");
  Exec(session, "VACUUM");
  ExpectIntegrityOk(session);
  Exec(session, "VACUUM INTO '" + vac_path + "'");

  auto vac_session = Must(WriteSession::Open(vac_path));
  ExpectIntegrityOk(vac_session);
  EXPECT_EQ(QueryRows(session, "SELECT count(*), sum(g) FROM wr_main"),
            QueryRows(vac_session, "SELECT count(*), sum(g) FROM wr_main"));
  EXPECT_EQ(
      QueryRows(session, "SELECT count(*) FROM wr_main INDEXED BY idx_main_n WHERE n >= 50"),
      QueryRows(vac_session, "SELECT count(*) FROM wr_main INDEXED BY idx_main_n WHERE n >= 50"));
}

TEST(WithoutRowIdWriteTest, RegressionAuditEdgeCasesAllNineContracts) {
  auto session = Must(WriteSession::Open(":memory:"));

  // P0-1: INTEGER PRIMARY KEY + UNIQUE autoindex ordinal parity (column & table constraints).
  Exec(session, "CREATE TABLE ipk_u(id INTEGER PRIMARY KEY, u TEXT UNIQUE) WITHOUT ROWID");
  Exec(session, "INSERT INTO ipk_u VALUES (1, 'a'), (2, 'b')");
  EXPECT_EQ((std::vector<std::string>{"1|a", "2|b"}),
            QueryRows(session, "SELECT id, u FROM ipk_u"));
  EXPECT_EQ((std::vector<std::string>{"ipk_u|sqlite_autoindex_ipk_u_1"}),
            QueryRows(session,
                      "SELECT tbl_name, name FROM sqlite_schema "
                      "WHERE type='index' AND tbl_name='ipk_u'"));
  Exec(session, "CREATE TABLE ipk_tbl(id INTEGER, u TEXT UNIQUE, PRIMARY KEY(id)) WITHOUT ROWID");
  Exec(session, "INSERT INTO ipk_tbl VALUES (10, 'x')");
  EXPECT_EQ((std::vector<std::string>{"10|x"}), QueryRows(session, "SELECT id, u FROM ipk_tbl"));
  Exec(session,
       "CREATE TABLE ipk_dup_u(id INTEGER PRIMARY KEY, u TEXT UNIQUE, UNIQUE(id)) WITHOUT ROWID");
  Exec(session, "INSERT INTO ipk_dup_u VALUES (5, 'q')");
  EXPECT_EQ((std::vector<std::string>{"5|q"}), QueryRows(session, "SELECT id, u FROM ipk_dup_u"));

  // P0-2: OR ROLLBACK on TEMP WITHOUT ROWID table rolls back explicit tx cleanly.
  Exec(session, "CREATE TEMP TABLE wr_rb(k INT PRIMARY KEY, v TEXT) WITHOUT ROWID");
  Exec(session, "INSERT INTO wr_rb VALUES (1, 'init')");
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO wr_rb VALUES (2, 'in_tx')");
  auto rb = TryExec(session, "INSERT OR ROLLBACK INTO wr_rb VALUES (1, 'dup')");
  ASSERT_FALSE(rb.has_value());
  EXPECT_EQ(ErrorCode::Constraint, rb.error().code());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ((std::vector<std::string>{"1|init"}), QueryRows(session, "SELECT k, v FROM wr_rb"));
  // Must be able to start a fresh transaction cleanly without temp coordinator desync.
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO wr_rb VALUES (3, 'after_rb')");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|init", "3|after_rb"}),
            QueryRows(session, "SELECT k, v FROM wr_rb"));

  // P0-3: Cross-DB TEMP triggers + ATTACHed tables MUST NOT fire main triggers.
  Exec(session, "CREATE TABLE main_log(msg TEXT)");
  Exec(session, "CREATE TEMP TABLE wr_tr(k INT PRIMARY KEY, v TEXT) WITHOUT ROWID");
  Exec(session,
       "CREATE TEMP TRIGGER tr_temp_to_main AFTER INSERT ON wr_tr "
       "BEGIN INSERT INTO main_log VALUES('from_temp:' || NEW.v); END");
  Exec(session, "INSERT INTO wr_tr VALUES (1, 'hello')");
  EXPECT_EQ((std::vector<std::string>{"from_temp:hello"}),
            QueryRows(session, "SELECT msg FROM main_log"));

  Exec(session, "CREATE TABLE same_name(k INT PRIMARY KEY) WITHOUT ROWID");
  Exec(session,
       "CREATE TRIGGER tr_main_only AFTER INSERT ON same_name "
       "BEGIN INSERT INTO main_log VALUES('main_trig:' || NEW.k); END");
  Exec(session, "ATTACH ':memory:' AS aux_iso");
  Exec(session, "CREATE TABLE aux_iso.same_name(k INT PRIMARY KEY) WITHOUT ROWID");
  Exec(session, "INSERT INTO aux_iso.same_name VALUES (99)");
  // Main trigger must NOT have fired for aux_iso.same_name!
  EXPECT_EQ((std::vector<std::string>{"from_temp:hello"}),
            QueryRows(session, "SELECT msg FROM main_log"));

  // P0-4: RETURNING on TEMP WITHOUT ROWID table releases statement savepoint cleanly.
  EXPECT_EQ((std::vector<std::string>{"2|ret_ok"}),
            QueryRows(session, "INSERT INTO wr_tr VALUES (2, 'ret_ok') RETURNING k, v"));

  // P0-5: Phase A (IGNORE / ROLLBACK) strictly beats Phase B (REPLACE) in catalog order.
  Exec(session,
       "CREATE TABLE p_ign(k INT PRIMARY KEY ON CONFLICT REPLACE, "
       "u TEXT UNIQUE ON CONFLICT IGNORE) WITHOUT ROWID");
  Exec(session, "INSERT INTO p_ign VALUES (1, 'a'), (2, 'b')");
  Exec(session, "INSERT INTO p_ign VALUES (1, 'b')");
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|a", "2|b"}), QueryRows(session, "SELECT k, u FROM p_ign"));

  Exec(session,
       "CREATE TABLE p_rb(k INT PRIMARY KEY ON CONFLICT REPLACE, "
       "u TEXT UNIQUE ON CONFLICT ROLLBACK) WITHOUT ROWID");
  Exec(session, "INSERT INTO p_rb VALUES (1, 'a'), (2, 'b')");
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO p_rb VALUES (99, 'z')");
  auto p_rb_res = TryExec(session, "INSERT INTO p_rb VALUES (1, 'b')");
  ASSERT_FALSE(p_rb_res.has_value());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ((std::vector<std::string>{"1|a", "2|b"}), QueryRows(session, "SELECT k, u FROM p_rb"));

  // P0-6: CHECK(v) uses SQL truthiness (non-numeric TEXT and BLOB fail; NULL and '1abc' pass).
  Exec(session, "CREATE TABLE chk_wr(k INT PRIMARY KEY, v, CHECK(v)) WITHOUT ROWID");
  EXPECT_FALSE(TryExec(session, "INSERT INTO chk_wr VALUES (1, 'abc')").has_value());
  EXPECT_FALSE(TryExec(session, "INSERT INTO chk_wr VALUES (2, '')").has_value());
  EXPECT_FALSE(TryExec(session, "INSERT INTO chk_wr VALUES (3, X'01')").has_value());
  Exec(session, "INSERT INTO chk_wr VALUES (4, NULL), (5, '1abc'), (6, 1)");
  EXPECT_EQ((std::vector<std::string>{"4|NULL", "5|1abc", "6|1"}),
            QueryRows(session, "SELECT k, v FROM chk_wr"));

  // P0-7: FKs, DROP TABLE with FKs, PRAGMA foreign_key_check, and REINDEX on TEMP WITHOUT ROWID.
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TEMP TABLE tp(k INT PRIMARY KEY) WITHOUT ROWID");
  Exec(session,
       "CREATE TEMP TABLE tc(cid INT PRIMARY KEY, pid INT REFERENCES tp(k) ON DELETE CASCADE) "
       "WITHOUT ROWID");
  Exec(session, "CREATE INDEX temp.idx_tc_pid ON tc(pid)");
  Exec(session, "INSERT INTO tp VALUES (1), (2)");
  Exec(session, "INSERT INTO tc VALUES (10, 1), (20, 2)");
  EXPECT_FALSE(TryExec(session, "INSERT INTO tc VALUES (30, 999)").has_value());
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "PRAGMA foreign_key_check"));
  Exec(session, "REINDEX");
  Exec(session, "DROP TABLE tp");
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "SELECT * FROM tc"));

  // P0-8: Non-covering INDEXED BY on WITHOUT ROWID (SELECT, UPDATE, DELETE, aggregate).
  Exec(session, "CREATE TABLE nc(k INT PRIMARY KEY, a INT, b TEXT) WITHOUT ROWID");
  Exec(session, "CREATE INDEX idx_nc_a ON nc(a)");
  Exec(session, "INSERT INTO nc VALUES (1, 10, 'hello'), (2, 10, 'world'), (3, 20, 'other')");
  EXPECT_EQ((std::vector<std::string>{"1|10|hello", "2|10|world"}),
            QueryRows(session, "SELECT k, a, b FROM nc INDEXED BY idx_nc_a WHERE a = 10"));
  EXPECT_EQ(
      (std::vector<std::string>{"2|10"}),
      QueryRows(session, "SELECT count(*), min(a) FROM nc INDEXED BY idx_nc_a WHERE b != 'other'"));
  Exec(session, "UPDATE nc INDEXED BY idx_nc_a SET b = 'updated' WHERE a = 10 AND b = 'hello'");
  EXPECT_EQ((std::vector<std::string>{"1|10|updated", "2|10|world"}),
            QueryRows(session, "SELECT k, a, b FROM nc INDEXED BY idx_nc_a WHERE a = 10"));
  Exec(session, "DELETE FROM nc INDEXED BY idx_nc_a WHERE a = 10 AND b = 'world'");
  EXPECT_EQ((std::vector<std::string>{"1|10|updated", "3|20|other"}),
            QueryRows(session, "SELECT k, a, b FROM nc"));

  // P0-9: Repeated PK column with different collations on WITHOUT ROWID.
  Exec(session,
       "CREATE TABLE dup_coll(a TEXT, b INT, "
       "PRIMARY KEY(a COLLATE BINARY, a COLLATE NOCASE)) WITHOUT ROWID");
  Exec(session, "INSERT INTO dup_coll VALUES ('Abc', 1), ('abc', 2)");
  Exec(session, "CREATE INDEX idx_dup_b ON dup_coll(b)");
  EXPECT_EQ((std::vector<std::string>{"Abc|1", "abc|2"}),
            QueryRows(session, "SELECT a, b FROM dup_coll ORDER BY b"));

  // Round 2 P0-R2-1: STRICT violations always ABORT regardless of OR ROLLBACK / OR FAIL.
  Exec(session, "CREATE TABLE s_wr(k INT PRIMARY KEY, v INT) STRICT, WITHOUT ROWID");
  Exec(session, "INSERT INTO s_wr VALUES (1, 10)");
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO s_wr VALUES (2, 20)");
  EXPECT_FALSE(TryExec(session, "INSERT OR ROLLBACK INTO s_wr VALUES (3, 'bad')").has_value());
  EXPECT_FALSE(session.autocommit());
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT k, v FROM s_wr"));
  Exec(session, "ROLLBACK");
  EXPECT_FALSE(TryExec(session, "INSERT OR FAIL INTO s_wr VALUES (4, 40), (5, 'bad')").has_value());
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT k, v FROM s_wr"));

  // Round 2 P0-R2-2: Composite-PK WITHOUT ROWID non-covering index scan in streaming cores
  // (DISTINCT, GROUP BY, UNION ALL).
  Exec(session,
       "CREATE TABLE wr_comp(k1 INT, k2 TEXT, a INT, b TEXT, PRIMARY KEY(k1, k2)) WITHOUT ROWID");
  Exec(session, "CREATE INDEX idx_wr_comp_a ON wr_comp(a)");
  Exec(session,
       "INSERT INTO wr_comp VALUES (1, 'x', 10, 'hello'), (2, 'y', 10, 'hello'), "
       "(3, 'z', 10, 'world'), (4, 'w', 20, 'skip')");
  EXPECT_EQ((std::vector<std::string>{"hello", "world"}),
            QueryRows(session,
                      "SELECT DISTINCT b FROM wr_comp INDEXED BY idx_wr_comp_a WHERE a = 10 "
                      "ORDER BY b"));
  EXPECT_EQ((std::vector<std::string>{"hello|2", "world|1"}),
            QueryRows(session,
                      "SELECT b, count(*) FROM wr_comp INDEXED BY idx_wr_comp_a WHERE a = 10 "
                      "GROUP BY b ORDER BY b"));
  EXPECT_EQ((std::vector<std::string>{"1|x|hello", "2|y|hello", "3|z|world"}),
            QueryRows(session,
                      "SELECT k1, k2, b FROM wr_comp INDEXED BY idx_wr_comp_a WHERE a = 10 "
                      "UNION SELECT k1, k2, b FROM wr_comp INDEXED BY idx_wr_comp_a WHERE a = 10 "
                      "ORDER BY k1"));

  // Round 2 P0-R2-3: Non-covering WITHOUT ROWID RIGHT JOIN / FULL OUTER JOIN when PK columns
  // are not at the start of the table column list.
  Exec(session, "CREATE TABLE rj_a(x INT)");
  Exec(session,
       "CREATE TABLE rj_wr(extra TEXT, v INT, k1 INT, k2 INT, PRIMARY KEY(k1, k2)) WITHOUT ROWID");
  Exec(session, "CREATE INDEX idx_rj_v ON rj_wr(v)");
  Exec(session, "INSERT INTO rj_a VALUES (10), (30)");
  Exec(session, "INSERT INTO rj_wr VALUES ('e1', 10, 1, 2), ('e2', 20, 3, 4)");
  EXPECT_EQ((std::vector<std::string>{"10|10|e1", "NULL|20|e2"}),
            QueryRows(session,
                      "SELECT rj_a.x, rj_wr.v, rj_wr.extra "
                      "FROM rj_a RIGHT JOIN rj_wr INDEXED BY idx_rj_v ON rj_a.x = rj_wr.v "
                      "ORDER BY rj_wr.v"));
  EXPECT_EQ((std::vector<std::string>{"10|10|e1", "30|NULL|NULL", "NULL|20|e2"}),
            QueryRows(session,
                      "SELECT rj_a.x, rj_wr.v, rj_wr.extra "
                      "FROM rj_a FULL OUTER JOIN rj_wr INDEXED BY idx_rj_v ON rj_a.x = rj_wr.v "
                      "ORDER BY COALESCE(rj_a.x, 999), COALESCE(rj_wr.v, 999)"));

  ExpectIntegrityOk(session);
}

TEST(WithoutRowIdWriteTest, UniqueIndexExactEqualSeekAndPeekSoundness) {
  TempDir temp{"unique_exact_seek"};
  auto session = Must(WriteSession::Open(temp.DbPath().string()));

  // 1) Multi-page composite INT WITHOUT ROWID PK (both short and >140B 2-byte-varint payloads)
  //    plus overflow payload (>5000B) to exercise both fast inline seek/peek and overflow fallback.
  Exec(session,
       "CREATE TABLE wr_i2(k1 INT NOT NULL, k2 INT NOT NULL, val TEXT NOT NULL, "
       "PRIMARY KEY(k1, k2)) WITHOUT ROWID");
  Exec(session, "BEGIN");
  for (int i = 1; i <= 320; ++i) {
    const int k1 = (i - 1) / 20;
    const int k2 = (i - 1) % 20;
    std::string val = (i % 40 == 0) ? std::string(160U, 'L') : ("v-" + std::to_string(i));
    if (i == 160) {
      val = std::string(5200U, 'O');
    }
    Exec(session, "INSERT INTO wr_i2 VALUES (" + std::to_string(k1) + ", " + std::to_string(k2) +
                      ", '" + val + "')");
  }
  Exec(session, "COMMIT");
  {
    auto prepared =
        Must(session.Prepare(Utf8View{"SELECT val FROM wr_i2 WHERE k1 = ? AND k2 = ?"}));
    ASSERT_TRUE(prepared.statement.has_value());
    WriteStatement& st = *prepared.statement;
    for (const int probe : {1, 20, 40, 159, 160, 161, 240, 320}) {
      const int k1 = (probe - 1) / 20;
      const int k2 = (probe - 1) % 20;
      ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(k1)).has_value());
      ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(k2)).has_value());
      ASSERT_EQ(WriteStep::Row, Must(st.Step()));
      const auto got_text = st.row()[0U].text_value();
      ASSERT_TRUE(got_text.has_value());
      const std::string_view got = got_text->bytes();
      if (probe == 160) {
        EXPECT_EQ(5200U, got.size());
      } else if (probe % 40 == 0) {
        EXPECT_EQ(160U, got.size());
      } else {
        EXPECT_EQ("v-" + std::to_string(probe), got);
      }
      EXPECT_EQ(WriteStep::Done, Must(st.Step()));
      ASSERT_TRUE(st.Reset().has_value());
    }
    // Misses: before first, between existing keys, after last, and NULL bound parameter.
    for (const auto [mk1, mk2] : std::vector<std::pair<int, int>>{{-1, 0}, {5, 99}, {99, 0}}) {
      ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(mk1)).has_value());
      ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(mk2)).has_value());
      EXPECT_EQ(WriteStep::Done, Must(st.Step()));
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Bind(1U, SqlValue{}).has_value());
    ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(0)).has_value());
    EXPECT_EQ(WriteStep::Done, Must(st.Step()));
    ASSERT_TRUE(st.Finalize().has_value());
  }

  // 2) Multi-page 4-column (TEXT, INT, TEXT, REAL) WITHOUT ROWID table exercising
  //    TrySearchIndexTextBinaryFast (hdr == 5U) and TryPeekIndexEqualLocalFast across resets.
  Exec(session,
       "CREATE TABLE kv_t(ns TEXT NOT NULL, k INT NOT NULL, val TEXT NOT NULL, "
       "score REAL NOT NULL, PRIMARY KEY(ns, k)) WITHOUT ROWID");
  const std::vector<std::string> namespaces = {"alpha", "beta", "gamma", "delta"};
  Exec(session, "BEGIN");
  for (int i = 1; i <= 400; ++i) {
    Exec(session, "INSERT INTO kv_t VALUES ('" + namespaces[static_cast<std::size_t>(i % 4)] +
                      "', " + std::to_string(i) + ", 'payload-" + std::to_string(i) + "', " +
                      std::to_string(i) + ".5)");
  }
  Exec(session, "COMMIT");
  {
    auto prepared =
        Must(session.Prepare(Utf8View{"SELECT val, score FROM kv_t WHERE ns = ? AND k = ?"}));
    ASSERT_TRUE(prepared.statement.has_value());
    WriteStatement& st = *prepared.statement;
    for (int i = 1; i <= 400; i += 13) {
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text(Utf8View{namespaces[static_cast<std::size_t>(i % 4)]}))
                      .has_value());
      ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(i)).has_value());
      ASSERT_EQ(WriteStep::Row, Must(st.Step()));
      const auto val_text = st.row()[0U].text_value();
      const auto score_real = st.row()[1U].real_value();
      ASSERT_TRUE(val_text.has_value());
      ASSERT_TRUE(score_real.has_value());
      EXPECT_EQ("payload-" + std::to_string(i), val_text->bytes());
      EXPECT_DOUBLE_EQ(static_cast<double>(i) + 0.5, *score_real);
      EXPECT_EQ(WriteStep::Done, Must(st.Step()));
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Bind(1U, SqlValue::Text(Utf8View{"alpha"})).has_value());
    ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(1)).has_value());  // 1 % 4 == 1 ('beta'), not 'alpha'
    EXPECT_EQ(WriteStep::Done, Must(st.Step()));
    ASSERT_TRUE(st.Finalize().has_value());
  }

  // 3) DESC keys + COLLATE NOCASE + REAL/INTEGER cross-type equality.
  Exec(session,
       "CREATE TABLE wr_desc(k1 INT NOT NULL, k2 INT NOT NULL, v TEXT, "
       "PRIMARY KEY(k1 DESC, k2 ASC)) WITHOUT ROWID");
  Exec(session, "INSERT INTO wr_desc VALUES (1, 10, 'a'), (2, 20, 'b'), (3, 30, 'c')");
  EXPECT_EQ((std::vector<std::string>{"b"}),
            QueryRows(session, "SELECT v FROM wr_desc WHERE k1 = 2 AND k2 = 20"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT v FROM wr_desc WHERE k1 = 2 AND k2 = 99"));

  Exec(session,
       "CREATE TABLE u_mixed(id INTEGER PRIMARY KEY, nc TEXT COLLATE NOCASE UNIQUE, "
       "r REAL UNIQUE, nn INT NOT NULL UNIQUE, pad TEXT)");
  Exec(session,
       "INSERT INTO u_mixed VALUES "
       "(1, 'Hello', 1.0, 10, 'p1'), (2, 'World', 2.5, 20, 'p2'), "
       "(3, NULL, NULL, 30, 'p3'), (4, NULL, NULL, 40, 'p4')");
  EXPECT_EQ((std::vector<std::string>{"1|p1"}),
            QueryRows(session, "SELECT id, pad FROM u_mixed WHERE nc = 'HELLO'"));
  EXPECT_EQ((std::vector<std::string>{"1|p1"}),
            QueryRows(session, "SELECT id, pad FROM u_mixed WHERE r = 1"));
  EXPECT_EQ((std::vector<std::string>{"1|p1"}),
            QueryRows(session, "SELECT id, pad FROM u_mixed WHERE r = 1.0"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT id, pad FROM u_mixed WHERE r = 1.5"));

  // 4) Nullable UNIQUE with IS NULL / IS ? MUST return all NULL rows; UNIQUE NOT NULL returns 0.
  EXPECT_EQ((std::vector<std::string>{"3", "4"}),
            QueryRows(session, "SELECT id FROM u_mixed WHERE nc IS NULL ORDER BY id"));
  {
    auto prep_null =
        Must(session.Prepare(Utf8View{"SELECT id FROM u_mixed WHERE nc IS ? ORDER BY id"}));
    ASSERT_TRUE(prep_null.statement.has_value());
    WriteStatement& st = *prep_null.statement;
    ASSERT_TRUE(st.Bind(1U, SqlValue{}).has_value());
    std::vector<std::int64_t> ids;
    while (Must(st.Step()) == WriteStep::Row) {
      const auto id_val = st.row()[0U].integer_value();
      ASSERT_TRUE(id_val.has_value());
      ids.push_back(*id_val);
    }
    EXPECT_EQ((std::vector<std::int64_t>{3, 4}), ids);
    ASSERT_TRUE(st.Reset().has_value());
    ASSERT_TRUE(st.Bind(1U, SqlValue::Text(Utf8View{"world"})).has_value());
    ASSERT_EQ(WriteStep::Row, Must(st.Step()));
    EXPECT_EQ(2, st.row()[0U].integer_value());
    EXPECT_EQ(WriteStep::Done, Must(st.Step()));
    ASSERT_TRUE(st.Finalize().has_value());
  }
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT id FROM u_mixed WHERE nn IS NULL"));
  EXPECT_EQ((std::vector<std::string>{"2|p2"}),
            QueryRows(session, "SELECT id, pad FROM u_mixed WHERE nn IS 20"));

  // 5) LIMIT / OFFSET / residual filter / UNION ALL LIMIT on covering & noncovering unique seeks.
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT val FROM kv_t WHERE ns = 'beta' AND k = 1 LIMIT 0"));
  EXPECT_EQ((std::vector<std::string>{"payload-1"}),
            QueryRows(session, "SELECT val FROM kv_t WHERE ns = 'beta' AND k = 1 LIMIT 1"));
  EXPECT_EQ(
      (std::vector<std::string>{}),
      QueryRows(session, "SELECT val FROM kv_t WHERE ns = 'beta' AND k = 1 LIMIT 1 OFFSET 1"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT pad FROM u_mixed WHERE nn = 10 AND pad = 'nope'"));
  EXPECT_EQ((std::vector<std::string>{"1|p1"}),
            QueryRows(session,
                      "SELECT id, pad FROM u_mixed WHERE nn = 10 "
                      "UNION ALL SELECT id, pad FROM u_mixed WHERE nn = 20 LIMIT 1"));

  // 6) Non-covering UNIQUE secondary index on a WITHOUT ROWID table + JOINs (INNER, LEFT, RIGHT).
  Exec(session,
       "CREATE TABLE wr_sec(k1 INT NOT NULL, k2 INT NOT NULL, code TEXT NOT NULL UNIQUE, "
       "extra TEXT NOT NULL, PRIMARY KEY(k1, k2)) WITHOUT ROWID");
  Exec(session,
       "INSERT INTO wr_sec VALUES (1, 10, 'c1', 'e1'), (2, 20, 'c2', 'e2'), (3, 30, 'c3', 'e3')");
  EXPECT_EQ((std::vector<std::string>{"2|20|e2"}),
            QueryRows(session, "SELECT k1, k2, extra FROM wr_sec WHERE code = 'c2'"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT k1, k2, extra FROM wr_sec WHERE code = 'missing'"));

  Exec(session, "CREATE TABLE drv(id INTEGER PRIMARY KEY, ns TEXT, k INT, code TEXT, want TEXT)");
  Exec(session,
       "INSERT INTO drv VALUES "
       "(1, 'beta', 1, 'c1', 'e1'), "
       "(2, 'alpha', 999, 'missing', 'none'), "
       "(3, 'gamma', 2, 'c2', 'mismatch')");
  const auto check_join = [&](std::string_view sql, std::string_view ref_sql) {
    EXPECT_EQ(QueryRows(session, ref_sql), QueryRows(session, sql)) << sql;
  };
  check_join(
      "SELECT drv.id, kv_t.val FROM drv JOIN kv_t ON kv_t.ns = drv.ns AND kv_t.k = drv.k "
      "ORDER BY drv.id",
      "SELECT drv.id, kv_t.val FROM drv NOT INDEXED JOIN kv_t NOT INDEXED "
      "ON kv_t.ns = drv.ns AND kv_t.k = drv.k ORDER BY drv.id");
  check_join(
      "SELECT drv.id, kv_t.val FROM drv LEFT JOIN kv_t "
      "ON kv_t.ns = drv.ns AND kv_t.k = drv.k AND kv_t.score > 2.0 ORDER BY drv.id",
      "SELECT drv.id, kv_t.val FROM drv NOT INDEXED LEFT JOIN kv_t NOT INDEXED "
      "ON kv_t.ns = drv.ns AND kv_t.k = drv.k AND kv_t.score > 2.0 ORDER BY drv.id");
  check_join(
      "SELECT drv.id, wr_sec.extra FROM drv LEFT JOIN wr_sec "
      "ON wr_sec.code = drv.code AND wr_sec.extra = drv.want ORDER BY drv.id",
      "SELECT drv.id, wr_sec.extra FROM drv NOT INDEXED LEFT JOIN wr_sec NOT INDEXED "
      "ON wr_sec.code = drv.code AND wr_sec.extra = drv.want ORDER BY drv.id");
  check_join(
      "SELECT drv.id, wr_sec.code FROM drv RIGHT JOIN wr_sec ON wr_sec.code = drv.code "
      "ORDER BY wr_sec.code",
      "SELECT drv.id, wr_sec.code FROM drv NOT INDEXED RIGHT JOIN wr_sec NOT INDEXED "
      "ON wr_sec.code = drv.code ORDER BY wr_sec.code");

  ExpectIntegrityOk(session);
}

}  // namespace
}  // namespace modern_sqlite
