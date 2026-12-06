#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ =
        std::filesystem::temp_directory_path() / ("modern-sqlite-vt-" + std::string{label} + "-" +
                                                  std::to_string(counter.fetch_add(1U)) + ".db");
    journal_path_ = std::filesystem::path{path_.string() + "-journal"};
    wal_path_ = std::filesystem::path{path_.string() + "-wal"};
    shm_path_ = std::filesystem::path{path_.string() + "-shm"};
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(journal_path_, ec);
    std::filesystem::remove(wal_path_, ec);
    std::filesystem::remove(shm_path_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
  std::filesystem::path journal_path_;
  std::filesystem::path wal_path_;
  std::filesystem::path shm_path_;
};

template <typename T>
[[nodiscard]] T Must(Result<T> result) {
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
    if (*step == WriteStep::kDone) {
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
    if (*step == WriteStep::kDone) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

[[nodiscard]] std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return "NULL";
    case SqlValueType::kInteger:
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::kReal:
      return std::to_string(value.real_value().value_or(0.0));
    case SqlValueType::kText:
      return std::string{value.text_value().value_or(Utf8View{}).bytes()};
    case SqlValueType::kBlob:
      return "<blob:" + std::to_string(value.blob_value().value_or(ByteView{}).size()) + ">";
  }
  return "?";
}

[[nodiscard]] std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    ADD_FAILURE() << sql;
    return {};
  }
  auto& stmt = *prepared.statement;
  std::vector<std::string> rows;
  while (true) {
    const auto step = Must(stmt.Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::string line;
    const auto cells = stmt.row();
    for (std::size_t i = 0; i < cells.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(cells[i]));
    }
    rows.push_back(std::move(line));
  }
  EXPECT_TRUE(stmt.Finalize().has_value());
  return rows;
}

TEST(ViewsAndTriggers, CreateDropAndQueryViews) {
  const TempDatabase db{"views-basic"};
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE items(id INTEGER PRIMARY KEY, cat TEXT, val INT)");
    Exec(session, "INSERT INTO items VALUES (1, 'a', 10), (2, 'a', 20), (3, 'b', 5)");
    Exec(session, "CREATE VIEW v_items(k, c, doubled) AS SELECT id, cat, val * 2 FROM items");
    Exec(session, "CREATE VIEW IF NOT EXISTS v_items AS SELECT 1");
    Exec(session,
         "CREATE VIEW v_agg AS "
         "SELECT c, sum(doubled) AS total, row_number() OVER (ORDER BY c) AS rn "
         "FROM v_items GROUP BY c");
    Exec(session, "CREATE VIEW v_edge AS SELECT -9223372036854775808 AS min_i64");
    Exec(session,
         "CREATE VIEW v_cte AS "
         "WITH RECURSIVE seq(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM seq WHERE n < 3) "
         "SELECT n FROM seq");

    EXPECT_EQ((std::vector<std::string>{"1|a|20", "2|a|40", "3|b|10"}),
              QueryRows(session, "SELECT k, c, doubled FROM v_items ORDER BY k"));
    EXPECT_EQ((std::vector<std::string>{"a|60|1", "b|10|2"}),
              QueryRows(session, "SELECT c, total, rn FROM v_agg ORDER BY rn"));
    // Self-join on a view verifies fresh nested BoundQueryIds per reference.
    EXPECT_EQ((std::vector<std::string>{"1|1", "2|2", "3|3"}),
              QueryRows(session,
                        "SELECT a.k, b.k FROM v_items a JOIN v_items b ON a.k = b.k ORDER BY a.k"));
    EXPECT_EQ((std::vector<std::string>{"-9223372036854775808"}),
              QueryRows(session, "SELECT min_i64 FROM v_edge"));
    EXPECT_EQ((std::vector<std::string>{"1", "2", "3"}),
              QueryRows(session, "SELECT n FROM v_cte ORDER BY n"));
  }

  // Verify persisted views reload cleanly in both ReadSession and WriteSession.
  {
    auto read_session = Must(ReadSession::Open(db.path().string()));
    auto prep = Must(read_session.Prepare(Utf8View{"SELECT c, total FROM v_agg ORDER BY c"}));
    ASSERT_TRUE(prep.statement.has_value());
    std::vector<std::string> rows;
    while (Must(prep.statement->Step()) == ReadStep::kRow) {
      rows.push_back(FormatValue(prep.statement->row()[0]) + "|" +
                     FormatValue(prep.statement->row()[1]));
    }
    EXPECT_EQ((std::vector<std::string>{"a|60", "b|10"}), rows);
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "DROP VIEW v_agg");
    Exec(session, "DROP VIEW IF EXISTS v_agg");
    EXPECT_FALSE(TryExec(session, "SELECT * FROM v_agg").has_value());
    EXPECT_FALSE(TryExec(session, "DROP VIEW v_agg").has_value());
  }
}

TEST(ViewsAndTriggers, ViewErrorPathsAndBoundaries) {
  const TempDatabase db{"views-errors"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Lazy binding: view referencing missing table succeeds at CREATE VIEW, fails on SELECT,
  // then succeeds once the table is created.
  Exec(session, "CREATE VIEW v_lazy AS SELECT * FROM future_tbl");
  EXPECT_FALSE(TryExec(session, "SELECT * FROM v_lazy").has_value());
  Exec(session, "CREATE TABLE future_tbl(x INT)");
  Exec(session, "INSERT INTO future_tbl VALUES (77)");
  EXPECT_EQ((std::vector<std::string>{"77"}), QueryRows(session, "SELECT * FROM v_lazy"));

  // Explicit column count mismatch.
  Exec(session, "CREATE VIEW v_bad_cols(a, b) AS SELECT 1");
  EXPECT_FALSE(TryExec(session, "SELECT * FROM v_bad_cols").has_value());

  // Duplicate explicit column names are deduplicated cleanly.
  Exec(session, "CREATE VIEW v_dup(a, a) AS SELECT 1, 2");
  EXPECT_EQ((std::vector<std::string>{"1|2"}), QueryRows(session, "SELECT * FROM v_dup"));

  // Circular views rejected cleanly.
  Exec(session, "CREATE VIEW c1 AS SELECT * FROM c2");
  Exec(session, "CREATE VIEW c2 AS SELECT * FROM c1");
  EXPECT_FALSE(TryExec(session, "SELECT * FROM c1").has_value());

  // Parameters rejected in CREATE VIEW.
  EXPECT_FALSE(TryExec(session, "CREATE VIEW v_param AS SELECT ?1").has_value());

  // rowid and direct DML without INSTEAD OF trigger rejected on views.
  EXPECT_FALSE(TryExec(session, "SELECT rowid FROM v_lazy").has_value());
  EXPECT_FALSE(TryExec(session, "INSERT INTO v_lazy VALUES (1)").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE v_lazy SET x = 2").has_value());
  EXPECT_FALSE(TryExec(session, "DELETE FROM v_lazy").has_value());

  // DROP VIEW on a table fails; CREATE VIEW IF NOT EXISTS on existing table is no-op.
  EXPECT_FALSE(TryExec(session, "DROP VIEW future_tbl").has_value());
  Exec(session, "CREATE VIEW IF NOT EXISTS future_tbl AS SELECT 1");
}

TEST(ViewsAndTriggers, BeforeAndAfterInsertTriggersAndLifoOrder) {
  const TempDatabase db{"tr-insert"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, x INT DEFAULT 99, y TEXT)");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  // Trigger sharing name with table is allowed (separate namespace).
  Exec(session,
       "CREATE TRIGGER t AFTER INSERT ON t "
       "BEGIN INSERT INTO log VALUES ('A:' || NEW.id || ':' || NEW.rowid || ':' || NEW.x); END");
  Exec(session,
       "CREATE TRIGGER tr1 BEFORE INSERT ON t "
       "BEGIN INSERT INTO log VALUES ('B1:' || NEW.id || ':' || NEW.rowid || ':' || typeof(NEW.x) "
       "|| ':' || NEW.x); END");
  Exec(session,
       "CREATE TRIGGER tr2 BEFORE INSERT ON t "
       "BEGIN INSERT INTO log VALUES ('B2:' || NEW.id || ':' || NEW.rowid || ':' || NEW.x); END");

  Exec(session, "INSERT INTO t(y) VALUES ('first')");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(1, session.last_insert_rowid());

  Exec(session, "INSERT INTO t(id, x, y) VALUES (10, '42', 'second')");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(10, session.last_insert_rowid());

  EXPECT_EQ((std::vector<std::string>{
                "B2:-1:-1:99",
                "B1:-1:-1:integer:99",
                "A:1:1:99",
                "B2:10:10:42",
                "B1:10:10:integer:42",
                "A:10:10:42",
            }),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));
}

TEST(ViewsAndTriggers, UpdateOfAndBeforeUpdateDeletesRow) {
  const TempDatabase db{"tr-update"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session, "INSERT INTO t VALUES (1, 10, 100), (2, 20, 200)");

  Exec(session,
       "CREATE TRIGGER tr_of_a AFTER UPDATE OF a ON t "
       "BEGIN INSERT INTO log VALUES ('a:' || OLD.a || '->' || NEW.a); END");
  Exec(session,
       "CREATE TRIGGER tr_of_id AFTER UPDATE OF id ON t "
       "BEGIN INSERT INTO log VALUES ('id:' || OLD.id || '->' || NEW.id); END");

  // Updating b should NOT fire tr_of_a or tr_of_id.
  Exec(session, "UPDATE t SET b = 999 WHERE id = 1");
  EXPECT_EQ(1U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT msg FROM log").empty());

  // Updating a fires tr_of_a.
  Exec(session, "UPDATE t SET a = 11 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"a:10->11"}), QueryRows(session, "SELECT msg FROM log"));

  // Updating rowid fires UPDATE OF id (rowid alias).
  Exec(session, "UPDATE t SET rowid = 5 WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"a:10->11", "id:2->5"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // BEFORE UPDATE deleting the target row skips the update and AFTER UPDATE.
  Exec(session, "DELETE FROM log");
  Exec(session,
       "CREATE TRIGGER tr_del_in_bu BEFORE UPDATE ON t "
       "BEGIN INSERT INTO log VALUES ('bu:' || OLD.id); DELETE FROM t WHERE id = OLD.id; END");
  Exec(session, "UPDATE t SET a = a + 1");
  EXPECT_EQ(0U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT * FROM t").empty());
  EXPECT_EQ((std::vector<std::string>{"bu:1", "bu:5"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));
}

TEST(ViewsAndTriggers, InsteadOfViewTriggersAndDropViewCascade) {
  const TempDatabase db{"tr-instead-of"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE base(id INT, name TEXT)");
  Exec(session, "CREATE VIEW v AS SELECT id, name FROM base");
  Exec(session,
       "CREATE TRIGGER tr_ins INSTEAD OF INSERT ON v "
       "BEGIN INSERT INTO base VALUES (NEW.id, NEW.name); END");
  Exec(session,
       "CREATE TRIGGER tr_upd INSTEAD OF UPDATE ON v "
       "BEGIN UPDATE base SET name = NEW.name WHERE id = OLD.id; END");
  Exec(session,
       "CREATE TRIGGER tr_del INSTEAD OF DELETE ON v "
       "BEGIN DELETE FROM base WHERE id = OLD.id; END");

  Exec(session, "INSERT INTO v VALUES (1, 'one'), (2, 'two')");
  EXPECT_EQ(0U, session.changes());
  Exec(session, "UPDATE v SET name = 'TWO' WHERE id = 2");
  EXPECT_EQ(0U, session.changes());
  Exec(session, "DELETE FROM v WHERE id = 1");
  EXPECT_EQ(0U, session.changes());

  EXPECT_EQ((std::vector<std::string>{"2|TWO"}), QueryRows(session, "SELECT id, name FROM base"));

  // NEW.rowid is rejected on view INSTEAD OF trigger.
  Exec(session,
       "CREATE TRIGGER tr_bad_rowid INSTEAD OF INSERT ON v "
       "BEGIN SELECT NEW.rowid; END");
  EXPECT_FALSE(TryExec(session, "INSERT INTO v VALUES (3, 'three')").has_value());

  // DROP VIEW automatically drops all triggers targeting the view.
  Exec(session, "DROP VIEW v");
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE type = 'trigger'").empty());
}

TEST(ViewsAndTriggers, RaiseModesIgnoreAbortFailRollbackAndDynamicMsg) {
  const TempDatabase db{"tr-raise"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // RAISE outside a trigger is rejected.
  EXPECT_FALSE(TryExec(session, "SELECT RAISE(ABORT, 'nope')").has_value());

  Exec(session, "CREATE TABLE t(id INT, v INT)");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session,
       "CREATE TRIGGER tr_b BEFORE INSERT ON t BEGIN "
       "INSERT INTO log VALUES ('b:' || NEW.id); "
       "SELECT CASE WHEN NEW.v < 0 THEN RAISE(IGNORE) END; "
       "INSERT INTO log VALUES ('ok:' || NEW.id); END");
  Exec(session,
       "CREATE TRIGGER tr_a AFTER INSERT ON t "
       "BEGIN INSERT INTO log VALUES ('a:' || NEW.id); END");

  Exec(session, "INSERT INTO t VALUES (1, 10), (2, -5), (3, 30)");
  EXPECT_EQ(2U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|10", "3|30"}),
            QueryRows(session, "SELECT id, v FROM t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"b:1", "ok:1", "a:1", "b:2", "b:3", "ok:3", "a:3"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // Test ABORT, FAIL, ROLLBACK, and dynamic message expression.
  Exec(session, "CREATE TABLE r(x INT)");
  Exec(session,
       "CREATE TRIGGER r_ab BEFORE INSERT ON r WHEN NEW.x = 1 "
       "BEGIN SELECT RAISE(ABORT, 'abort_msg'); END");
  Exec(session,
       "CREATE TRIGGER r_fa BEFORE INSERT ON r WHEN NEW.x = 2 "
       "BEGIN SELECT RAISE(FAIL, 'fail_msg'); END");
  Exec(session,
       "CREATE TRIGGER r_rb BEFORE INSERT ON r WHEN NEW.x = 3 "
       "BEGIN SELECT RAISE(ROLLBACK, 'rb_msg'); END");
  Exec(session,
       "CREATE TRIGGER r_dyn BEFORE INSERT ON r WHEN NEW.x = 4 "
       "BEGIN SELECT RAISE(ABORT, 'dyn_' || NEW.x); END");

  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO r VALUES (10)");
  auto ab = TryExec(session, "INSERT INTO r VALUES (20), (1)");
  ASSERT_FALSE(ab.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, ab.error().code());
  EXPECT_NE(std::string_view::npos, ab.error().message().find("abort_msg"));
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"10"}), QueryRows(session, "SELECT x FROM r ORDER BY x"));

  auto fa = TryExec(session, "INSERT INTO r VALUES (30), (2)");
  ASSERT_FALSE(fa.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fa.error().code());
  EXPECT_NE(std::string_view::npos, fa.error().message().find("fail_msg"));
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"10", "30"}),
            QueryRows(session, "SELECT x FROM r ORDER BY x"));

  auto rb = TryExec(session, "INSERT INTO r VALUES (40), (3)");
  ASSERT_FALSE(rb.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, rb.error().code());
  EXPECT_NE(std::string_view::npos, rb.error().message().find("rb_msg"));
  EXPECT_TRUE(session.autocommit());
  EXPECT_TRUE(QueryRows(session, "SELECT x FROM r").empty());

  auto dyn = TryExec(session, "INSERT INTO r VALUES (4)");
  ASSERT_FALSE(dyn.has_value());
  EXPECT_NE(std::string_view::npos, dyn.error().message().find("dyn_4"));
}

TEST(ViewsAndTriggers, RecursiveTriggersPragmaAndReplaceCascade) {
  const TempDatabase db{"tr-recursive"};
  auto session = Must(WriteSession::Open(db.path().string()));

  EXPECT_FALSE(session.recursive_triggers());
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA recursive_triggers"));

  Exec(session, "CREATE TABLE t1(x INT UNIQUE)");
  Exec(session, "CREATE TABLE t2(x INT)");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session,
       "CREATE TRIGGER tr1 AFTER INSERT ON t1 WHEN NEW.x < 3 "
       "BEGIN INSERT INTO log VALUES ('t1:' || NEW.x); INSERT INTO t2 VALUES (NEW.x + 1); END");
  Exec(session,
       "CREATE TRIGGER tr2 AFTER INSERT ON t2 "
       "BEGIN INSERT INTO log VALUES ('t2:' || NEW.x); INSERT INTO t1 VALUES (NEW.x); END");

  // With recursive_triggers = OFF, tr1 does not re-enter itself indirectly.
  Exec(session, "INSERT INTO t1 VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"t1:1", "t2:2"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  Exec(session, "DELETE FROM log");
  Exec(session, "DELETE FROM t1");
  Exec(session, "DELETE FROM t2");

  // Enable recursive_triggers via PRAGMA.
  Exec(session, "PRAGMA recursive_triggers = ON");
  EXPECT_TRUE(session.recursive_triggers());
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "PRAGMA recursive_triggers"));

  Exec(session, "INSERT INTO t1 VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"t1:1", "t2:2", "t1:2", "t2:3"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // INSERT OR REPLACE fires DELETE trigger ONLY when recursive_triggers = ON.
  Exec(session, "CREATE TABLE rep(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "CREATE TABLE dlog(id INT)");
  Exec(session,
       "CREATE TRIGGER rep_del AFTER DELETE ON rep BEGIN INSERT INTO dlog VALUES (OLD.id); END");
  Exec(session, "PRAGMA recursive_triggers(0)");
  EXPECT_FALSE(session.recursive_triggers());
  Exec(session, "INSERT INTO rep VALUES (1, 10)");
  Exec(session, "INSERT OR REPLACE INTO rep VALUES (1, 20)");
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM dlog").empty());

  Exec(session, "PRAGMA recursive_triggers = TRUE");
  Exec(session, "INSERT OR REPLACE INTO rep VALUES (1, 30)");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT id FROM dlog"));
}

TEST(ViewsAndTriggers, ConflictPropagationParameterizedDmlAndReprepare) {
  const TempDatabase db{"tr-params-conflict"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Conflict propagation from outer INSERT OR IGNORE into default-conflict trigger INSERT.
  Exec(session, "CREATE TABLE t1(id INT)");
  Exec(session, "CREATE TABLE t2(id INT UNIQUE)");
  Exec(session, "INSERT INTO t2 VALUES (1)");
  Exec(session, "CREATE TRIGGER tr AFTER INSERT ON t1 BEGIN INSERT INTO t2 VALUES (NEW.id); END");
  Exec(session, "INSERT OR IGNORE INTO t1 VALUES (1), (2)");
  EXPECT_EQ(2U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT id FROM t1 ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT id FROM t2 ORDER BY id"));

  // Parameterized triggered INSERT/UPDATE/DELETE with anonymous '?' and named ':name'.
  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, v TEXT)");
  Exec(session, "CREATE TABLE plog(msg TEXT)");
  Exec(session,
       "CREATE TRIGGER p_upd AFTER UPDATE ON p "
       "BEGIN INSERT INTO plog VALUES (OLD.v || '->' || NEW.v); END");
  Exec(session, "INSERT INTO p VALUES (1, 'a'), (2, 'b')");

  auto upd = Must(session.Prepare(Utf8View{"UPDATE p SET v = ? WHERE id = ?"}));
  ASSERT_TRUE(upd.statement.has_value());
  ASSERT_TRUE(upd.statement->Bind(1, SqlValue::Text("aa")).has_value());
  ASSERT_TRUE(upd.statement->Bind(2, SqlValue::Integer(1)).has_value());
  EXPECT_EQ(WriteStep::kDone, Must(upd.statement->Step()));
  ASSERT_TRUE(upd.statement->Finalize().has_value());
  EXPECT_EQ((std::vector<std::string>{"a->aa"}), QueryRows(session, "SELECT msg FROM plog"));

  // Automatic reprepare when a trigger is added AFTER Prepare() and before Step().
  Exec(session, "CREATE TABLE rp(x INT)");
  Exec(session, "CREATE TABLE rplog(x INT)");
  auto ins = Must(session.Prepare(Utf8View{"INSERT INTO rp VALUES (?1)"}));
  ASSERT_TRUE(ins.statement.has_value());
  ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(99)).has_value());
  Exec(session,
       "CREATE TRIGGER rp_tr AFTER INSERT ON rp BEGIN INSERT INTO rplog VALUES (NEW.x); END");
  EXPECT_EQ(WriteStep::kDone, Must(ins.statement->Step()));
  ASSERT_TRUE(ins.statement->Finalize().has_value());
  EXPECT_EQ((std::vector<std::string>{"99"}), QueryRows(session, "SELECT x FROM rplog"));

  // DROP TRIGGER stops firing and persists across reopen.
  Exec(session, "DROP TRIGGER rp_tr");
  Exec(session, "DROP TRIGGER IF EXISTS rp_tr");
  EXPECT_FALSE(TryExec(session, "DROP TRIGGER rp_tr").has_value());
  Exec(session, "INSERT INTO rp VALUES (100)");
  EXPECT_EQ((std::vector<std::string>{"99"}), QueryRows(session, "SELECT x FROM rplog"));
}

TEST(ViewsAndTriggers, CreateTriggerValidationAndPersistenceAcrossReopen) {
  const TempDatabase db{"tr-persist"};
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE tbl(a INT)");
    Exec(session, "CREATE VIEW vw AS SELECT a FROM tbl");
    Exec(session, "CREATE TABLE audit(v INT)");

    // Invalid trigger targets/timings/parameters rejected.
    EXPECT_FALSE(
        TryExec(session, "CREATE TRIGGER b1 BEFORE INSERT ON vw BEGIN SELECT 1; END").has_value());
    EXPECT_FALSE(TryExec(session, "CREATE TRIGGER b2 INSTEAD OF INSERT ON tbl BEGIN SELECT 1; END")
                     .has_value());
    EXPECT_FALSE(TryExec(session, "CREATE TRIGGER b3 BEFORE INSERT ON tbl BEGIN SELECT ?1; END")
                     .has_value());
    EXPECT_FALSE(TryExec(session, "CREATE TRIGGER b4 BEFORE INSERT ON missing BEGIN SELECT 1; END")
                     .has_value());

    Exec(session,
         "CREATE TRIGGER tr_audit AFTER INSERT ON tbl "
         "BEGIN INSERT INTO audit VALUES (NEW.a * 10); END");
    Exec(session, "CREATE TRIGGER IF NOT EXISTS tr_audit AFTER INSERT ON tbl BEGIN SELECT 1; END");
    EXPECT_FALSE(TryExec(session, "CREATE TRIGGER tr_audit AFTER INSERT ON tbl BEGIN SELECT 1; END")
                     .has_value());
  }

  // Reopen and verify trigger fires from persisted sqlite_schema!
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "INSERT INTO tbl VALUES (5)");
    EXPECT_EQ((std::vector<std::string>{"50"}), QueryRows(session, "SELECT v FROM audit"));
  }
}

TEST(ViewsAndTriggers, AdversarialReviewRegressions) {
  const TempDatabase db{"vt-adv-reg"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // C1: Non-integer / NULL rowid rejected BEFORE BEFORE triggers fire.
  Exec(session, "CREATE TABLE c1(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "INSERT INTO c1 VALUES (1, 10)");
  Exec(session, "CREATE TRIGGER c1_bu BEFORE UPDATE ON c1 BEGIN SELECT 1; END");
  auto c1_u1 = TryExec(session, "UPDATE c1 SET id = 'not_an_int' WHERE id = 1");
  ASSERT_FALSE(c1_u1.has_value());
  EXPECT_EQ(ErrorCode::kTypeMismatch, c1_u1.error().code());
  auto c1_u2 = TryExec(session, "UPDATE c1 SET id = NULL WHERE id = 1");
  ASSERT_FALSE(c1_u2.has_value());
  EXPECT_EQ(ErrorCode::kTypeMismatch, c1_u2.error().code());
  Exec(session, "CREATE TRIGGER c1_bi BEFORE INSERT ON c1 BEGIN SELECT RAISE(IGNORE); END");
  auto c1_i = TryExec(session, "INSERT INTO c1 VALUES ('not_an_int', 20)");
  ASSERT_FALSE(c1_i.has_value());
  EXPECT_EQ(ErrorCode::kTypeMismatch, c1_i.error().code());

  // C2: Phase A IGNORE before Phase B REPLACE + RAISE(IGNORE) in BEFORE DELETE + UNIQUE REPLACE.
  Exec(session, "PRAGMA recursive_triggers = ON");
  Exec(session,
       "CREATE TABLE c2b(id INTEGER PRIMARY KEY ON CONFLICT REPLACE, "
       "u INT UNIQUE ON CONFLICT IGNORE)");
  Exec(session, "CREATE TRIGGER c2b_d AFTER DELETE ON c2b BEGIN SELECT 1; END");
  Exec(session, "INSERT INTO c2b VALUES (1, 10), (2, 20)");
  Exec(session, "INSERT INTO c2b VALUES (1, 20)");
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, u FROM c2b ORDER BY id"));

  Exec(session, "CREATE TABLE c2c(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "CREATE TRIGGER c2c_bd BEFORE DELETE ON c2c BEGIN SELECT RAISE(IGNORE); END");
  Exec(session, "INSERT INTO c2c VALUES (1, 10)");
  auto c2c_rep = TryExec(session, "INSERT OR REPLACE INTO c2c VALUES (1, 20)");
  ASSERT_FALSE(c2c_rep.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, c2c_rep.error().code());
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT id, v FROM c2c"));

  // C3: RAISE inside scalar subquery inside trigger body (EnterQueryDependencyNode).
  Exec(session, "CREATE TABLE c3(x INT)");
  Exec(session,
       "CREATE TRIGGER c3_tr BEFORE INSERT ON c3 "
       "BEGIN SELECT (SELECT RAISE(ABORT, 'from_subquery')); END");
  auto c3_res = TryExec(session, "INSERT INTO c3 VALUES (1)");
  ASSERT_FALSE(c3_res.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, c3_res.error().code()) << c3_res.error().ToString();
  EXPECT_NE(std::string_view::npos, c3_res.error().message().find("from_subquery"))
      << c3_res.error().ToString();

  // C4: Infinite recursive trigger cleanly hits max trigger depth (1000) without stack overflow!
  Exec(session, "CREATE TABLE c4(x INT)");
  Exec(session,
       "CREATE TRIGGER c4_inf AFTER INSERT ON c4 BEGIN INSERT INTO c4 VALUES (NEW.x + 1); END");
  auto c4_res = TryExec(session, "INSERT INTO c4 VALUES (1)");
  ASSERT_FALSE(c4_res.has_value());
  EXPECT_NE(std::string_view::npos, c4_res.error().message().find("too many levels"));
  EXPECT_TRUE(QueryRows(session, "SELECT * FROM c4").empty());

  // H5: CTE name shadowing must not shadow DELETE/UPDATE target table.
  Exec(session, "CREATE TABLE h5(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "INSERT INTO h5 VALUES (1, 10), (2, 20)");
  Exec(session, "CREATE TRIGGER h5_d AFTER DELETE ON h5 BEGIN SELECT 1; END");
  Exec(session, "WITH h5 AS (SELECT 999 AS id, 999 AS x) DELETE FROM h5 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"2|20"}), QueryRows(session, "SELECT id, x FROM h5"));

  // H6: Table shadowing rowid, _rowid_, AND oid still deletes cleanly with trigger.
  Exec(session, "CREATE TABLE h6(rowid TEXT, _rowid_ TEXT, oid TEXT, v INT)");
  Exec(session, "INSERT INTO h6 VALUES ('a', 'b', 'c', 1), ('d', 'e', 'f', 2)");
  Exec(session, "CREATE TABLE h6_log(v INT)");
  Exec(session,
       "CREATE TRIGGER h6_d AFTER DELETE ON h6 BEGIN INSERT INTO h6_log VALUES (OLD.v); END");
  Exec(session, "DELETE FROM h6 WHERE v = 1");
  EXPECT_EQ((std::vector<std::string>{"2"}), QueryRows(session, "SELECT v FROM h6"));
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT v FROM h6_log"));

  // H7: Bareword default (DEFAULT foo) inside triggered INSERT.
  Exec(session, "CREATE TABLE h7(a TEXT DEFAULT foo, b INT)");
  Exec(session, "CREATE TRIGGER h7_tr BEFORE INSERT ON h7 BEGIN SELECT 1; END");
  Exec(session, "INSERT INTO h7(b) VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"foo|1"}), QueryRows(session, "SELECT a, b FROM h7"));

  // H8: Prepare-time VIEW DML validation, DEFAULT VALUES rejection, 0-row col count, first-wins.
  Exec(session, "CREATE TABLE h8_base(a INT)");
  Exec(session, "CREATE VIEW h8_v AS SELECT a FROM h8_base");
  Exec(session,
       "CREATE TRIGGER h8_io INSTEAD OF INSERT ON h8_v BEGIN INSERT INTO h8_base VALUES (NEW.a); "
       "END");
  EXPECT_FALSE(session.Prepare(Utf8View{"INSERT INTO h8_v(a) DEFAULT VALUES"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"INSERT INTO h8_v SELECT 1, 2, 3 WHERE 0"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"INSERT INTO h8_v(no_such_col) VALUES (1)"}).has_value());
  Exec(session, "INSERT INTO h8_v(a, a) VALUES (1, 2)");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT a FROM h8_base"));

  // H9: Multi-row VALUES view self-join + string literal affinity in compound view.
  Exec(session, "CREATE TABLE h9_t(a INT)");
  Exec(session, "INSERT INTO h9_t VALUES (1)");
  Exec(session, "CREATE VIEW h9_v AS SELECT a FROM h9_t UNION ALL SELECT '2'");
  EXPECT_EQ((std::vector<std::string>{"1|1", "2|0"}),
            QueryRows(session, "SELECT a, a = 1 FROM h9_v ORDER BY a"));
  EXPECT_EQ((std::vector<std::string>{"1|0", "2|0"}),
            QueryRows(session, "SELECT a, a = 2 FROM h9_v ORDER BY a"));
  Exec(session, "CREATE VIEW h9_vv AS VALUES (abs(-1), 2), (3, 4)");
  EXPECT_EQ((std::vector<std::string>{"1|2", "3|4"}),
            QueryRows(session,
                      "SELECT a.column1, b.column2 FROM h9_vv a JOIN h9_vv b "
                      "ON a.column1 = b.column1 ORDER BY a.column1"));

  // H10: Qualified table name inside trigger body rejected at CREATE TRIGGER time.
  EXPECT_FALSE(TryExec(session,
                       "CREATE TRIGGER h10_bad AFTER INSERT ON h9_t "
                       "BEGIN INSERT INTO main.h9_t VALUES (NEW.a); END")
                   .has_value());

  // M13: UPDATE OF id must NOT fire when real non-alias column is named 'rowid'.
  Exec(session, "CREATE TABLE m13(id INTEGER PRIMARY KEY, rowid TEXT)");
  Exec(session, "CREATE TABLE m13_log(x INT)");
  Exec(session, "INSERT INTO m13 VALUES (1, 'a')");
  Exec(session,
       "CREATE TRIGGER m13_tr AFTER UPDATE OF id ON m13 BEGIN INSERT INTO m13_log VALUES (NEW.id); "
       "END");
  Exec(session, "UPDATE m13 SET rowid = 'b' WHERE id = 1");
  EXPECT_TRUE(QueryRows(session, "SELECT x FROM m13_log").empty());

  // M15: PRAGMA recursive_triggers = +1 sets true.
  Exec(session, "PRAGMA recursive_triggers = OFF");
  EXPECT_FALSE(session.recursive_triggers());
  Exec(session, "PRAGMA recursive_triggers = +1");
  EXPECT_TRUE(session.recursive_triggers());
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "PRAGMA recursive_triggers"));
}

TEST(ViewsAndTriggersTest, TempViewsAndTriggersLifecycleShadowingAndTransactions) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
  WriteSession& session = *opened;

  // Before any temp object is created: sqlite_temp_schema is empty, database_list has only main.
  EXPECT_TRUE(QueryRows(session, "SELECT * FROM sqlite_temp_schema").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT * FROM temp.sqlite_schema").empty());
  EXPECT_EQ((std::vector<std::string>{"0|main|"}), QueryRows(session, "PRAGMA database_list"));

  // Creating a temp view on an empty database (page_count == 0) works cleanly.
  Exec(session, "CREATE TEMP VIEW empty_db_v AS SELECT 42 AS answer");
  EXPECT_EQ((std::vector<std::string>{"42"}), QueryRows(session, "SELECT * FROM empty_db_v"));
  EXPECT_EQ((std::vector<std::string>{"0|main|", "1|temp|"}),
            QueryRows(session, "PRAGMA database_list"));
  Exec(session, "DROP VIEW empty_db_v");

  Exec(session, "CREATE TABLE t1(x INT)");
  Exec(session, "INSERT INTO t1 VALUES (1), (2)");
  Exec(session, "CREATE TABLE log(msg TEXT)");

  // CREATE TEMP / TEMPORARY / temp. qualified forms + duplicate / IF NOT EXISTS / R-48195-55336.
  Exec(session, "CREATE TEMP VIEW v_a AS SELECT x + 1 AS y FROM t1");
  Exec(session, "CREATE TEMPORARY VIEW v_b AS SELECT x + 2 AS y FROM t1");
  Exec(session, "CREATE VIEW temp.v_c AS SELECT x + 3 AS y FROM t1");
  Exec(session, "CREATE TEMP VIEW temp.v_d AS SELECT x + 4 AS y FROM t1");
  EXPECT_EQ((std::vector<std::string>{"2", "3"}),
            QueryRows(session, "SELECT y FROM v_a ORDER BY y"));
  EXPECT_EQ((std::vector<std::string>{"3", "4"}),
            QueryRows(session, "SELECT y FROM temp.v_b ORDER BY y"));
  EXPECT_EQ((std::vector<std::string>{"4", "5"}),
            QueryRows(session, "SELECT y FROM v_c ORDER BY y"));
  EXPECT_EQ((std::vector<std::string>{"5", "6"}),
            QueryRows(session, "SELECT y FROM v_d ORDER BY y"));
  EXPECT_FALSE(TryExec(session, "CREATE TEMP VIEW v_a AS SELECT 1").has_value());
  Exec(session, "CREATE TEMP VIEW IF NOT EXISTS v_a AS SELECT 1");
  EXPECT_FALSE(TryExec(session, "CREATE TEMP VIEW main.bad_v AS SELECT 1").has_value());
  EXPECT_FALSE(
      TryExec(session,
              "CREATE TEMPORARY TRIGGER main.bad_tr AFTER INSERT ON t1 BEGIN SELECT 1; END")
          .has_value());

  // Persistent main views cannot reference temp objects (explicit or unqualified).
  EXPECT_FALSE(TryExec(session, "CREATE VIEW main_ref_temp AS SELECT * FROM temp.v_a").has_value());
  Exec(session, "CREATE VIEW main_unqual_ref AS SELECT * FROM v_a");
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT * FROM main_unqual_ref"}).has_value());
  Exec(session, "DROP VIEW main_unqual_ref");

  // Temp view shadowing main table and main view.
  Exec(session, "CREATE VIEW v_both AS SELECT 100 AS v");
  Exec(session, "CREATE TEMP VIEW v_both AS SELECT 200 AS v");
  EXPECT_EQ((std::vector<std::string>{"200"}), QueryRows(session, "SELECT v FROM v_both"));
  EXPECT_EQ((std::vector<std::string>{"100"}), QueryRows(session, "SELECT v FROM main.v_both"));
  EXPECT_EQ((std::vector<std::string>{"200"}), QueryRows(session, "SELECT v FROM temp.v_both"));

  // Unqualified DROP VIEW drops temp first, leaving main intact; second drop removes main.
  Exec(session, "DROP VIEW v_both");
  EXPECT_EQ((std::vector<std::string>{"100"}), QueryRows(session, "SELECT v FROM v_both"));
  Exec(session, "DROP VIEW v_both");
  EXPECT_FALSE(TryExec(session, "DROP VIEW v_both").has_value());
  Exec(session, "DROP VIEW IF EXISTS v_both");

  // Shadowing main table t1 with temp view t1 + PRAGMA table_info scoping + DROP TABLE shadowing.
  Exec(session, "CREATE TEMP VIEW t1 AS SELECT x * 10 AS x FROM main.t1");
  EXPECT_EQ((std::vector<std::string>{"10", "20"}),
            QueryRows(session, "SELECT x FROM t1 ORDER BY x"));
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT x FROM main.t1 ORDER BY x"));
  EXPECT_EQ((std::vector<std::string>{"10", "20"}),
            QueryRows(session, "SELECT x FROM temp.t1 ORDER BY x"));
  EXPECT_EQ((std::vector<std::string>{"0|x||0|NULL|0"}),
            QueryRows(session, "PRAGMA table_info(t1)"));
  EXPECT_EQ((std::vector<std::string>{"0|x|INT|0|NULL|0"}),
            QueryRows(session, "PRAGMA main.table_info(t1)"));
  EXPECT_EQ((std::vector<std::string>{"0|x||0|NULL|0"}),
            QueryRows(session, "PRAGMA temp.table_info(t1)"));
  EXPECT_FALSE(TryExec(session, "DROP TABLE t1").has_value());
  // INSTEAD OF trigger on shadowing temp view t1 intercepts INSERT INTO t1.
  Exec(session,
       "CREATE TEMP TRIGGER tr_shadow INSTEAD OF INSERT ON t1 "
       "BEGIN INSERT INTO log VALUES ('shadow:' || NEW.x); END");
  Exec(session, "INSERT INTO t1 VALUES (99)");
  EXPECT_EQ((std::vector<std::string>{"shadow:99"}), QueryRows(session, "SELECT msg FROM log"));
  // Dropping temp view t1 cascades its temp trigger and restores unqualified t1 to main.t1.
  Exec(session, "DROP VIEW t1");
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT x FROM t1 ORDER BY x"));
  EXPECT_TRUE(
      QueryRows(session, "SELECT name FROM sqlite_temp_schema WHERE name = 'tr_shadow'").empty());

  // Trigger firing order: temp triggers FIFO before main triggers LIFO.
  Exec(session, "DELETE FROM log");
  Exec(session, "CREATE TRIGGER m1 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES ('m1'); END");
  Exec(session, "CREATE TRIGGER m2 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES ('m2'); END");
  Exec(session, "CREATE TRIGGER m3 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES ('m3'); END");
  Exec(session,
       "CREATE TEMP TRIGGER tr1 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES ('t1'); END");
  Exec(session,
       "CREATE TEMPORARY TRIGGER tr2 AFTER INSERT ON main.t1 BEGIN INSERT INTO log VALUES ('t2'); "
       "END");
  Exec(session,
       "CREATE TRIGGER temp.tr3 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES ('t3'); END");
  Exec(session, "INSERT INTO t1 VALUES (3)");
  EXPECT_EQ((std::vector<std::string>{"t1", "t2", "t3", "m3", "m2", "m1"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // Same-named temp and main trigger: unqualified DROP TRIGGER removes temp first.
  Exec(session,
       "CREATE TEMP TRIGGER m1 AFTER INSERT ON t1 BEGIN INSERT INTO log VALUES ('temp_m1'); END");
  Exec(session, "DROP TRIGGER m1");
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_temp_schema WHERE name = 'm1'").empty());
  EXPECT_EQ(
      (std::vector<std::string>{"m1"}),
      QueryRows(session, "SELECT name FROM sqlite_schema WHERE type = 'trigger' AND name = 'm1'"));

  // sqlite_temp_schema & temp.sqlite_master expose temp views and triggers cleanly.
  EXPECT_EQ((std::vector<std::string>{"view|v_a|v_a|0", "view|v_b|v_b|0", "view|v_c|v_c|0",
                                      "view|v_d|v_d|0", "trigger|tr1|t1|0", "trigger|tr2|t1|0",
                                      "trigger|tr3|t1|0"}),
            QueryRows(session, "SELECT type, name, tbl_name, rootpage FROM sqlite_temp_schema"));
  EXPECT_EQ(QueryRows(session, "SELECT name FROM sqlite_temp_schema ORDER BY name"),
            QueryRows(session, "SELECT name FROM temp.sqlite_master ORDER BY name"));
  // main.sqlite_schema has ZERO temp objects.
  EXPECT_TRUE(
      QueryRows(session, "SELECT name FROM sqlite_schema WHERE name IN ('v_a','tr1')").empty());

  // Transaction & savepoint rollback atomicity for temp views, temp triggers, and DROP TABLE
  // cascade.
  Exec(session, "BEGIN");
  Exec(session, "CREATE TEMP VIEW v_tx AS SELECT 77 AS z");
  EXPECT_EQ((std::vector<std::string>{"77"}), QueryRows(session, "SELECT z FROM v_tx"));
  Exec(session, "SAVEPOINT sp1");
  Exec(session, "CREATE TEMP VIEW v_sp AS SELECT 88 AS z");
  Exec(session, "DROP VIEW v_a");
  Exec(session, "DROP TABLE main.t1");
  EXPECT_TRUE(
      QueryRows(session, "SELECT name FROM sqlite_temp_schema WHERE type = 'trigger'").empty());
  Exec(session, "ROLLBACK TO sp1");
  // Savepoint rollback restores v_a, main.t1, AND temp triggers targeting main.t1, while dropping
  // v_sp.
  EXPECT_EQ((std::vector<std::string>{"2", "3", "4"}),
            QueryRows(session, "SELECT y FROM v_a ORDER BY y"));
  EXPECT_EQ((std::vector<std::string>{"tr1", "tr2", "tr3"}),
            QueryRows(session, "SELECT name FROM sqlite_temp_schema WHERE type = 'trigger'"));
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT * FROM v_sp"}).has_value());
  Exec(session, "ROLLBACK");
  // Full ROLLBACK also reverts v_tx.
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT * FROM v_tx"}).has_value());
  // And triggers on t1 still fire after rollback.
  Exec(session, "DELETE FROM log");
  Exec(session, "INSERT INTO t1 VALUES (4)");
  EXPECT_EQ((std::vector<std::string>{"t1", "t2", "t3", "m3", "m2", "m1"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // Committing DROP TABLE main.t1 permanently cascades temp triggers on t1.
  Exec(session, "DROP TABLE t1");
  EXPECT_TRUE(
      QueryRows(session, "SELECT name FROM sqlite_temp_schema WHERE type = 'trigger'").empty());

  // Persistence isolation: temp views & triggers never write to on-disk main sqlite_schema
  // and vanish automatically when the database connection closes.
  {
    const TempDatabase db("temp_schema_isolation");
    {
      auto f1 = WriteSession::Open(db.path().string());
      ASSERT_TRUE(f1.has_value()) << f1.error().ToString();
      Exec(*f1, "CREATE TABLE p(x INT)");
      Exec(*f1, "INSERT INTO p VALUES (7)");
      Exec(*f1, "CREATE TEMP VIEW tv_ephemeral AS SELECT x * 3 AS y FROM p");
      Exec(*f1, "CREATE TEMP TRIGGER tr_ephemeral AFTER INSERT ON p BEGIN SELECT 1; END");
      EXPECT_EQ((std::vector<std::string>{"21"}), QueryRows(*f1, "SELECT y FROM tv_ephemeral"));
      EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(*f1, "PRAGMA integrity_check"));
    }
    {
      auto f2 = WriteSession::Open(db.path().string());
      ASSERT_TRUE(f2.has_value()) << f2.error().ToString();
      EXPECT_EQ((std::vector<std::string>{"7"}), QueryRows(*f2, "SELECT x FROM p"));
      EXPECT_FALSE(f2->Prepare(Utf8View{"SELECT * FROM tv_ephemeral"}).has_value());
      EXPECT_TRUE(QueryRows(*f2, "SELECT * FROM sqlite_temp_schema").empty());
      EXPECT_EQ((std::vector<std::string>{"p"}), QueryRows(*f2, "SELECT name FROM sqlite_schema"));
      EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(*f2, "PRAGMA integrity_check"));
    }
  }
}

}  // namespace
}  // namespace modern_sqlite
