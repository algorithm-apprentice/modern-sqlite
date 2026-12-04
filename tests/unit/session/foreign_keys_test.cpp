#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ =
        std::filesystem::temp_directory_path() / ("modern-sqlite-fk-" + std::string{label} + "-" +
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
      static_cast<void>(prepared->statement->Finalize());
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
    case SqlValueType::kReal: {
      std::string s = std::to_string(value.real_value().value_or(0.0));
      while (s.size() > 3U && s.back() == '0' && s[s.size() - 2U] != '.') {
        s.pop_back();
      }
      return s;
    }
    case SqlValueType::kText:
      return std::string{value.text_value()->bytes()};
    case SqlValueType::kBlob:
      return "<blob:" + std::to_string(value.blob_value()->size()) + ">";
  }
  return "?";
}

[[nodiscard]] std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> rows;
  if (!prepared.statement.has_value()) {
    return rows;
  }
  while (true) {
    auto step = Must(prepared.statement->Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::string line;
    const auto row = prepared.statement->row();
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(row[i]));
    }
    rows.push_back(std::move(line));
  }
  const auto fin = prepared.statement->Finalize();
  if (!fin.has_value()) {
    throw std::runtime_error(fin.error().ToString());
  }
  return rows;
}

TEST(ForeignKeys, PragmaToggleNoOpInTransactionAndPreparedRecompile) {
  TempDatabase db{"pragma"};
  auto session = Must(WriteSession::Open(db.path().string()));

  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA foreign_keys"));
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA defer_foreign_keys"));

  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id))");
  Exec(session, "INSERT INTO p VALUES (1)");

  // Prepare an INSERT while foreign_keys is OFF.
  auto prepared = Must(session.Prepare(Utf8View{"INSERT INTO c VALUES (?1, ?2)"}));
  ASSERT_TRUE(prepared.statement.has_value());
  ASSERT_TRUE(prepared.statement->Bind(1, SqlValue::Integer(10)).has_value());
  ASSERT_TRUE(prepared.statement->Bind(2, SqlValue::Integer(999)).has_value());
  ASSERT_EQ(WriteStep::kDone, Must(prepared.statement->Step()));  // Succeeds when OFF.

  // Toggling foreign_keys inside an active transaction is a no-op.
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA foreign_keys = ON");
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA foreign_keys"));
  Exec(session, "COMMIT");

  // Turn ON outside transaction: previously prepared statement automatically recompiles!
  Exec(session, "PRAGMA foreign_keys = ON");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "PRAGMA foreign_keys"));
  ASSERT_TRUE(prepared.statement->Reset().has_value());
  ASSERT_TRUE(prepared.statement->Bind(1, SqlValue::Integer(11)).has_value());
  ASSERT_TRUE(prepared.statement->Bind(2, SqlValue::Integer(999)).has_value());
  auto bad = prepared.statement->Step();
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, bad.error().code());
  static_cast<void>(prepared.statement->Finalize());

  // Toggling OFF inside transaction is also a no-op.
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA foreign_keys = OFF");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "PRAGMA foreign_keys"));
  Exec(session, "COMMIT");
}

TEST(ForeignKeys, CompositeKeysNullExemptionParentAffinityAndCollation) {
  TempDatabase db{"composite"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "PRAGMA foreign_keys = ON");

  // Composite key with permuted UNIQUE index (y, x) vs REFERENCES p(x, y).
  Exec(session, "CREATE TABLE p(x INT, y TEXT COLLATE NOCASE, UNIQUE(y, x))");
  Exec(session,
       "CREATE TABLE c(id INTEGER PRIMARY KEY, a INT, b TEXT, "
       "FOREIGN KEY(a, b) REFERENCES p(x, y))");
  Exec(session, "INSERT INTO p VALUES (10, 'Hello')");

  // Case-insensitive match via parent's NOCASE collation.
  Exec(session, "INSERT INTO c VALUES (1, 10, 'HELLO')");
  // NULL in either key column exempts row under MATCH SIMPLE.
  Exec(session, "INSERT INTO c VALUES (2, 999, NULL)");
  Exec(session, "INSERT INTO c VALUES (3, NULL, 'missing')");
  Exec(session, "INSERT INTO c VALUES (4, NULL, NULL)");

  auto bad = TryExec(session, "INSERT INTO c VALUES (5, 10, 'world')");
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, bad.error().code());

  // INTEGER PRIMARY KEY parent accepts integer-coercible child values ('42', 42.0), rejects 'abc'.
  Exec(session, "CREATE TABLE ip(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE ic(v TEXT REFERENCES ip)");
  Exec(session, "INSERT INTO ip VALUES (42)");
  Exec(session, "INSERT INTO ic VALUES ('42')");
  Exec(session, "INSERT INTO ic VALUES (42.0)");
  auto bad_text = TryExec(session, "INSERT INTO ic VALUES ('abc')");
  ASSERT_FALSE(bad_text.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, bad_text.error().code());
  auto bad_real = TryExec(session, "INSERT INTO ic VALUES (42.5)");
  ASSERT_FALSE(bad_real.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, bad_real.error().code());

  // BLOB (NONE) parent affinity rejects text '1' against integer 1.
  Exec(session, "CREATE TABLE bp(k BLOB UNIQUE)");
  Exec(session, "CREATE TABLE bc(fk TEXT REFERENCES bp(k))");
  Exec(session, "INSERT INTO bp VALUES (1)");
  auto bad_blob = TryExec(session, "INSERT INTO bc VALUES ('1')");
  ASSERT_FALSE(bad_blob.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, bad_blob.error().code());
}

TEST(ForeignKeys, OnDeleteAndOnUpdateActionsAndChangesAccounting) {
  TempDatabase db{"actions"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "PRAGMA foreign_keys = ON");

  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, label TEXT)");
  Exec(session,
       "CREATE TABLE c_cas(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE CASCADE ON "
       "UPDATE CASCADE)");
  Exec(session,
       "CREATE TABLE c_null(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE SET NULL "
       "ON UPDATE SET NULL)");
  Exec(session,
       "CREATE TABLE c_def(id INTEGER PRIMARY KEY, pid INT DEFAULT 0 REFERENCES p(id) ON DELETE "
       "SET DEFAULT ON UPDATE SET DEFAULT)");
  Exec(session, "INSERT INTO p VALUES (0, 'zero'), (1, 'one'), (2, 'two')");
  Exec(session, "INSERT INTO c_cas VALUES (10, 1), (11, 2)");
  Exec(session, "INSERT INTO c_null VALUES (20, 1), (21, 2)");
  Exec(session, "INSERT INTO c_def VALUES (30, 1), (31, 2)");

  // Updating non-key column on parent must NOT fire ON UPDATE actions.
  Exec(session, "UPDATE p SET label = 'ONE' WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"10|1", "11|2"}),
            QueryRows(session, "SELECT id, pid FROM c_cas ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"20|1", "21|2"}),
            QueryRows(session, "SELECT id, pid FROM c_null ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"30|1", "31|2"}),
            QueryRows(session, "SELECT id, pid FROM c_def ORDER BY id"));

  // Updating parent key fires CASCADE / SET NULL / SET DEFAULT; changes() reflects only parent.
  Exec(session, "UPDATE p SET id = 100 WHERE id = 1");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"10|100", "11|2"}),
            QueryRows(session, "SELECT id, pid FROM c_cas ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"20|NULL", "21|2"}),
            QueryRows(session, "SELECT id, pid FROM c_null ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"30|0", "31|2"}),
            QueryRows(session, "SELECT id, pid FROM c_def ORDER BY id"));

  // Deleting parent fires CASCADE / SET NULL / SET DEFAULT.
  Exec(session, "DELETE FROM p WHERE id = 2");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"10|100"}),
            QueryRows(session, "SELECT id, pid FROM c_cas ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"20|NULL", "21|NULL"}),
            QueryRows(session, "SELECT id, pid FROM c_null ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"30|0", "31|0"}),
            QueryRows(session, "SELECT id, pid FROM c_def ORDER BY id"));

  // SET NULL on a NOT NULL child column rolls back the parent DELETE atomically.
  Exec(session, "CREATE TABLE p2(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE c2(id INTEGER PRIMARY KEY, pid INT NOT NULL REFERENCES p2(id) ON "
       "DELETE SET NULL)");
  Exec(session, "INSERT INTO p2 VALUES (1)");
  Exec(session, "INSERT INTO c2 VALUES (1, 1)");
  auto set_null_fail = TryExec(session, "DELETE FROM p2 WHERE id = 1");
  ASSERT_FALSE(set_null_fail.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, set_null_fail.error().code());
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT id FROM p2"));
  EXPECT_EQ((std::vector<std::string>{"1|1"}), QueryRows(session, "SELECT id, pid FROM c2"));

  // Multi-level CASCADE: gp -> mid -> leaf.
  Exec(session, "CREATE TABLE gp(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE mid(id INTEGER PRIMARY KEY, gpid INT REFERENCES gp(id) ON DELETE "
       "CASCADE)");
  Exec(session,
       "CREATE TABLE leaf(id INTEGER PRIMARY KEY, midid INT REFERENCES mid(id) ON DELETE "
       "CASCADE)");
  Exec(session, "INSERT INTO gp VALUES (1)");
  Exec(session, "INSERT INTO mid VALUES (10, 1)");
  Exec(session, "INSERT INTO leaf VALUES (100, 10)");
  Exec(session, "DELETE FROM gp WHERE id = 1");
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM mid").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM leaf").empty());
}

TEST(ForeignKeys, SelfReferencingCyclesMultiRowUpdatesAndRestrictVsNoAction) {
  TempDatabase db{"selfref"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "PRAGMA foreign_keys = ON");
  // Keep recursive_triggers = OFF to verify self-referencing ON DELETE CASCADE still recurses!
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA recursive_triggers"));

  Exec(session,
       "CREATE TABLE tree(id INTEGER PRIMARY KEY, pid INT REFERENCES tree(id) ON DELETE "
       "CASCADE ON UPDATE CASCADE)");
  // Self-referencing root row is valid.
  Exec(session, "INSERT INTO tree VALUES (1, 1), (2, 1), (3, 2), (4, 3), (10, NULL)");
  Exec(session, "DELETE FROM tree WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"10|NULL"}),
            QueryRows(session, "SELECT id, pid FROM tree ORDER BY id"));

  // Mutually referencing rows updated in ONE statement with immediate NO ACTION FK.
  Exec(session, "CREATE TABLE cyc(id INTEGER PRIMARY KEY, peer INT REFERENCES cyc(id))");
  Exec(session, "INSERT INTO cyc VALUES (1, 1), (2, 1)");
  Exec(session, "UPDATE cyc SET peer = 2 WHERE id = 1");
  // Now (1, 2) and (2, 1): shifting both id and peer by +10 succeeds at statement end!
  Exec(session, "UPDATE cyc SET id = id + 10, peer = peer + 10");
  EXPECT_EQ((std::vector<std::string>{"11|12", "12|11"}),
            QueryRows(session, "SELECT id, peer FROM cyc ORDER BY id"));

  // RESTRICT vs NO ACTION on multi-row parent key shift:
  // Row 1 (id=1 -> 3) temporarily orphans child (pid=1), then row 2 (id=2 -> 1) restores key 1!
  Exec(session, "CREATE TABLE p_noact(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c_noact(pid INT REFERENCES p_noact(id) ON UPDATE NO ACTION)");
  Exec(session, "INSERT INTO p_noact VALUES (1), (2)");
  Exec(session, "INSERT INTO c_noact VALUES (1)");
  Exec(session, "UPDATE p_noact SET id = CASE WHEN id = 1 THEN 3 ELSE 1 END");
  EXPECT_EQ((std::vector<std::string>{"1", "3"}),
            QueryRows(session, "SELECT id FROM p_noact ORDER BY id"));

  // Same statement with ON UPDATE RESTRICT MUST fail immediately when row 1 is updated!
  Exec(session, "CREATE TABLE p_res(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c_res(pid INT REFERENCES p_res(id) ON UPDATE RESTRICT)");
  Exec(session, "INSERT INTO p_res VALUES (1), (2)");
  Exec(session, "INSERT INTO c_res VALUES (1)");
  auto restrict_fail = TryExec(session, "UPDATE p_res SET id = CASE WHEN id = 1 THEN 3 ELSE 1 END");
  ASSERT_FALSE(restrict_fail.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, restrict_fail.error().code());
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT id FROM p_res ORDER BY id"));
}

TEST(ForeignKeys, DeferrableInitiallyDeferredSavepointsAndDeferForeignKeysPragma) {
  TempDatabase db{"deferred"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "PRAGMA foreign_keys = ON");

  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE c_def(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) DEFERRABLE INITIALLY "
       "DEFERRED)");
  Exec(session, "CREATE TABLE c_imm(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id))");

  // In autocommit, even DEFERRABLE INITIALLY DEFERRED fails immediately.
  auto auto_fail = TryExec(session, "INSERT INTO c_def VALUES (1, 100)");
  ASSERT_FALSE(auto_fail.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, auto_fail.error().code());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM c_def").empty());

  // Inside BEGIN ... COMMIT: orphan insert succeeds, COMMIT fails & leaves transaction OPEN,
  // inserting missing parent allows COMMIT to succeed!
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO c_def VALUES (1, 100)");
  auto commit_fail = TryExec(session, "COMMIT");
  ASSERT_FALSE(commit_fail.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, commit_fail.error().code());
  // Transaction is still open! Fix the violation and COMMIT.
  Exec(session, "INSERT INTO p VALUES (100)");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|100"}), QueryRows(session, "SELECT id, pid FROM c_def"));

  // SAVEPOINT / ROLLBACK TO restores deferred counter cleanly.
  Exec(session, "BEGIN");
  Exec(session, "SAVEPOINT s1");
  Exec(session, "INSERT INTO c_def VALUES (2, 200)");
  Exec(session, "ROLLBACK TO s1");
  Exec(session, "RELEASE s1");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|100"}), QueryRows(session, "SELECT id, pid FROM c_def"));

  // Outermost SAVEPOINT RELEASE enforces deferred FK and leaves savepoint open on failure.
  Exec(session, "SAVEPOINT outer_sp");
  Exec(session, "INSERT INTO c_def VALUES (3, 300)");
  auto rel_fail = TryExec(session, "RELEASE outer_sp");
  ASSERT_FALSE(rel_fail.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, rel_fail.error().code());
  Exec(session, "INSERT INTO p VALUES (300)");
  Exec(session, "RELEASE outer_sp");
  EXPECT_EQ((std::vector<std::string>{"1|100", "3|300"}),
            QueryRows(session, "SELECT id, pid FROM c_def ORDER BY id"));

  // PRAGMA defer_foreign_keys = ON defers NOT DEFERRABLE FKs until COMMIT and resets on COMMIT.
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA defer_foreign_keys = ON");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "PRAGMA defer_foreign_keys"));
  Exec(session, "INSERT INTO c_imm VALUES (1, 400)");
  auto def_commit_fail = TryExec(session, "COMMIT");
  ASSERT_FALSE(def_commit_fail.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, def_commit_fail.error().code());
  Exec(session, "INSERT INTO p VALUES (400)");
  Exec(session, "COMMIT");
  // Automatically reset to 0 after COMMIT.
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA defer_foreign_keys"));
  EXPECT_EQ((std::vector<std::string>{"1|400"}), QueryRows(session, "SELECT id, pid FROM c_imm"));
}

TEST(ForeignKeys, TriggersAndOnConflictReplaceAndIgnoreInteractions) {
  TempDatabase db{"triggers_replace"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "PRAGMA foreign_keys = ON");
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA recursive_triggers"));

  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT)");
  Exec(session,
       "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE CASCADE)");
  Exec(session,
       "CREATE TRIGGER p_bd BEFORE DELETE ON p BEGIN INSERT INTO log VALUES('p_bd:' || OLD.id); "
       "END");
  Exec(
      session,
      "CREATE TRIGGER p_ad AFTER DELETE ON p BEGIN INSERT INTO log VALUES('p_ad:' || OLD.id); END");
  Exec(session,
       "CREATE TRIGGER c_bd BEFORE DELETE ON c BEGIN INSERT INTO log VALUES('c_bd:' || OLD.id); "
       "END");
  Exec(
      session,
      "CREATE TRIGGER c_ad AFTER DELETE ON c BEGIN INSERT INTO log VALUES('c_ad:' || OLD.id); END");

  Exec(session, "INSERT INTO p VALUES (1, 'a'), (2, 'b')");
  Exec(session, "INSERT INTO c VALUES (10, 1), (20, 2)");

  // Exact firing order: p_bd -> delete p -> ON DELETE CASCADE (c_bd, delete c, c_ad) -> p_ad.
  Exec(session, "DELETE FROM p WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"p_bd:1", "c_bd:10", "c_ad:10", "p_ad:1"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // INSERT OR REPLACE into parent fires ON DELETE CASCADE even when recursive_triggers = OFF!
  Exec(session, "DELETE FROM log");
  Exec(session, "INSERT OR REPLACE INTO p VALUES (2, 'b2')");
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM c").empty());
  // Child triggers fired via CASCADE, parent DELETE triggers did NOT fire (recursive_triggers=OFF).
  EXPECT_EQ((std::vector<std::string>{"c_bd:20", "c_ad:20"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // INSERT OR REPLACE into parent with NO ACTION succeeds when child still references same key!
  Exec(session, "CREATE TABLE pn(id INTEGER PRIMARY KEY, v TEXT)");
  Exec(session, "CREATE TABLE cn(pid INT REFERENCES pn(id) ON DELETE NO ACTION)");
  Exec(session, "INSERT INTO pn VALUES (1, 'old')");
  Exec(session, "INSERT INTO cn VALUES (1)");
  Exec(session, "INSERT OR REPLACE INTO pn VALUES (1, 'new')");
  EXPECT_EQ((std::vector<std::string>{"1|new"}), QueryRows(session, "SELECT id, v FROM pn"));

  // INSERT OR IGNORE does NOT ignore FK violation, but ignores UNIQUE conflict before FK check.
  auto ig_fk = TryExec(session, "INSERT OR IGNORE INTO cn VALUES (999)");
  ASSERT_FALSE(ig_fk.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, ig_fk.error().code());

  Exec(session, "CREATE TABLE cu(id INTEGER PRIMARY KEY, pid INT REFERENCES pn(id))");
  Exec(session, "INSERT INTO cu VALUES (1, 1)");
  // Duplicate PK=1 is ignored by OR IGNORE before FK check runs -> succeeds with 0 changes!
  Exec(session, "INSERT OR IGNORE INTO cu VALUES (1, 999)");
  EXPECT_EQ(0U, session.changes());
}

TEST(ForeignKeys, CreateValidationMismatchForeignKeyCheckReopenAndDeepCascade) {
  TempDatabase db{"check_and_deep"};
  {
    auto session = Must(WriteSession::Open(db.path().string()));

    // CREATE TABLE validation: unknown child column and mismatched column counts fail immediately.
    auto bad_col = TryExec(session, "CREATE TABLE bad1(a INT, FOREIGN KEY(no_such) REFERENCES p)");
    ASSERT_FALSE(bad_col.has_value());
    auto bad_cnt = TryExec(session, "CREATE TABLE bad2(a INT REFERENCES p(x, y))");
    ASSERT_FALSE(bad_cnt.has_value());
    auto bad_tcnt = TryExec(session, "CREATE TABLE bad3(a INT, FOREIGN KEY(a) REFERENCES p(x, y))");
    ASSERT_FALSE(bad_tcnt.has_value());

    // Forward reference + missing parent + non-unique parent allowed at CREATE TABLE time.
    Exec(session, "CREATE TABLE p_nonuniq(k INT)");
    Exec(session, "CREATE TABLE c_mismatch(fk INT REFERENCES p_nonuniq(k))");
    Exec(session, "CREATE TABLE p1(id INTEGER PRIMARY KEY)");
    Exec(session, "CREATE TABLE c_persist(id INTEGER PRIMARY KEY, a INT REFERENCES p1(id))");
    Exec(session,
         "CREATE TABLE c_multi(id INTEGER PRIMARY KEY, a INT REFERENCES p1(id), "
         "b INT REFERENCES missing_parent(id), note TEXT)");

    // Insert orphan rows while foreign_keys = OFF.
    Exec(session, "INSERT INTO p1 VALUES (1)");
    Exec(session, "INSERT INTO c_multi VALUES (10, 1, NULL, 'ok')");
    Exec(session, "INSERT INTO c_multi VALUES (11, 999, 888, 'both_bad')");
    Exec(session, "INSERT INTO c_multi VALUES (12, 1, 777, 'second_bad')");

    // PRAGMA foreign_key_check(c_multi) works even when foreign_keys = OFF!
    // fkid order matches SQLite: reverse declaration order (b -> fkid 0, a -> fkid 1).
    EXPECT_EQ((std::vector<std::string>{
                  "c_multi|11|missing_parent|0",
                  "c_multi|11|p1|1",
                  "c_multi|12|missing_parent|0",
              }),
              QueryRows(session, "PRAGMA foreign_key_check(c_multi)"));

    // PRAGMA foreign_key_check(c_mismatch) raises foreign key mismatch!
    auto mismatch_chk = TryExec(session, "PRAGMA foreign_key_check(c_mismatch)");
    ASSERT_FALSE(mismatch_chk.has_value());
    EXPECT_NE(std::string_view::npos, mismatch_chk.error().message().find("foreign key mismatch"));

    // Updating an unrelated column on an orphan row while foreign_keys = ON succeeds!
    Exec(session, "PRAGMA foreign_keys = ON");
    Exec(session, "UPDATE c_multi SET note = 'updated_note' WHERE id = 11");
    // Updating the FK column on an orphan row to an invalid value fails!
    auto bad_upd = TryExec(session, "UPDATE c_multi SET a = 999 WHERE id = 11");
    ASSERT_FALSE(bad_upd.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_upd.error().code());

    // DML against non-unique parent fails with foreign key mismatch!
    auto mismatch_dml = TryExec(session, "INSERT INTO c_mismatch VALUES (1)");
    ASSERT_FALSE(mismatch_dml.has_value());
    EXPECT_NE(std::string_view::npos, mismatch_dml.error().message().find("foreign key mismatch"));

    // Deep self-referencing ON DELETE CASCADE (200 levels) succeeds in O(1) C++ stack!
    Exec(session,
         "CREATE TABLE deep_chain(id INTEGER PRIMARY KEY, pid INT REFERENCES deep_chain(id) ON "
         "DELETE CASCADE)");
    Exec(session, "INSERT INTO deep_chain VALUES (1, NULL)");
    for (int i = 2; i <= 200; ++i) {
      Exec(session, "INSERT INTO deep_chain VALUES (" + std::to_string(i) + ", " +
                        std::to_string(i - 1) + ")");
    }
    Exec(session, "DELETE FROM deep_chain WHERE id = 1");
    EXPECT_TRUE(QueryRows(session, "SELECT id FROM deep_chain").empty());
  }

  // Reopen from disk and confirm CatalogForeignKey definitions persist and enforce.
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "PRAGMA foreign_keys = ON");
    auto missing_parent = TryExec(session, "INSERT INTO c_multi VALUES (99, 1, NULL, 'x')");
    ASSERT_FALSE(missing_parent.has_value());
    EXPECT_NE(std::string_view::npos, missing_parent.error().message().find("no such table"));
    auto bad_after_reopen = TryExec(session, "INSERT INTO c_persist VALUES (99, 555)");
    ASSERT_FALSE(bad_after_reopen.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_after_reopen.error().code());
    Exec(session, "INSERT INTO c_persist VALUES (99, 1)");
  }
}

TEST(ForeignKeys, AdversarialReviewRegressions) {
  TempDatabase db{"adv_fk"};
  auto session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "PRAGMA foreign_keys = ON");

  // C1: Fast-path OR ROLLBACK must reset deferred FK counters, explicit_transaction, savepoint
  // stack, and defer_foreign_keys.
  Exec(session, "CREATE TABLE c1_p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c1_c(pid INT REFERENCES c1_p(id) DEFERRABLE INITIALLY DEFERRED)");
  Exec(session, "CREATE TABLE c1_other(id INTEGER PRIMARY KEY)");
  Exec(session, "INSERT INTO c1_other VALUES (1)");
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA defer_foreign_keys = ON");
  Exec(session, "SAVEPOINT c1_sp");
  Exec(session, "INSERT INTO c1_c VALUES (999)");
  auto c1_rb = TryExec(session, "INSERT OR ROLLBACK INTO c1_other VALUES (1)");
  ASSERT_FALSE(c1_rb.has_value());
  EXPECT_EQ((std::vector<std::string>{"0"}), QueryRows(session, "PRAGMA defer_foreign_keys"));
  Exec(session, "INSERT INTO c1_p VALUES (1)");  // Must NOT fail with stale counter!
  Exec(session, "SAVEPOINT c1_s2");
  Exec(session, "INSERT INTO c1_c VALUES (888)");
  auto c1_rel = TryExec(session, "RELEASE c1_s2");  // Must enforce deferred FK on outer RELEASE!
  ASSERT_FALSE(c1_rel.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, c1_rel.error().code());
  Exec(session, "ROLLBACK TO c1_s2");
  Exec(session, "RELEASE c1_s2");

  // C2: INSERT OR FAIL must not commit unresolved immediate/deferred FK violations.
  Exec(session, "CREATE TABLE c2_p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c2_c(id INTEGER PRIMARY KEY, pid INT REFERENCES c2_p(id))");
  Exec(session, "INSERT INTO c2_p VALUES (1)");
  Exec(session, "INSERT INTO c2_c VALUES (2, 1)");
  auto c2_imm = TryExec(session, "INSERT OR FAIL INTO c2_c VALUES (1, 999), (2, 1)");
  ASSERT_FALSE(c2_imm.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, c2_imm.error().code());
  EXPECT_EQ((std::vector<std::string>{"2|1"}), QueryRows(session, "SELECT id, pid FROM c2_c"));

  Exec(session,
       "CREATE TABLE c2_cd(id INTEGER PRIMARY KEY, pid INT REFERENCES c2_p(id) "
       "DEFERRABLE INITIALLY DEFERRED)");
  Exec(session, "INSERT INTO c2_cd VALUES (2, 1)");
  Exec(session, "BEGIN");
  auto c2_def = TryExec(session, "INSERT OR FAIL INTO c2_cd VALUES (1, 999), (2, 1)");
  ASSERT_FALSE(c2_def.has_value());
  auto c2_commit = TryExec(session, "COMMIT");
  ASSERT_FALSE(c2_commit.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, c2_commit.error().code());
  Exec(session, "ROLLBACK");

  // C3: Child tables named "OLD" and "NEW" must match exact parent key without lossy CAST.
  Exec(session, "CREATE TABLE c3_p(k INT UNIQUE)");
  Exec(session,
       "CREATE TABLE \"OLD\"(id INTEGER PRIMARY KEY, fk INT REFERENCES c3_p(k) ON DELETE CASCADE)");
  Exec(session, "INSERT INTO c3_p VALUES ('abc'), (0)");
  Exec(session, "INSERT INTO \"OLD\" VALUES (1, 'abc'), (2, 0)");
  Exec(session, "DELETE FROM c3_p WHERE k = 'abc'");
  EXPECT_EQ((std::vector<std::string>{"2|0"}), QueryRows(session, "SELECT id, fk FROM \"OLD\""));

  Exec(session, "CREATE TABLE c3_pb(k BLOB UNIQUE)");
  Exec(session, "CREATE TABLE \"NEW\"(fk BLOB REFERENCES c3_pb(k) ON DELETE CASCADE)");
  Exec(session, "INSERT INTO c3_pb VALUES (123)");
  Exec(session, "INSERT INTO \"NEW\" VALUES (123)");
  Exec(session, "DELETE FROM c3_pb WHERE k = 123");
  EXPECT_TRUE(QueryRows(session, "SELECT fk FROM \"NEW\"").empty());

  // C4: BEFORE UPDATE trigger modifying a non-targeted FK column must not be overwritten.
  Exec(session, "CREATE TABLE c4_p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c4_c(id INTEGER PRIMARY KEY, pid INT REFERENCES c4_p(id), v INT)");
  Exec(session, "INSERT INTO c4_p VALUES (1), (2)");
  Exec(session, "INSERT INTO c4_c VALUES (1, 1, 0)");
  Exec(session,
       "CREATE TRIGGER c4_bu BEFORE UPDATE OF v ON c4_c BEGIN "
       "UPDATE c4_c SET pid = 2 WHERE id = 1; DELETE FROM c4_p WHERE id = 1; END");
  Exec(session, "UPDATE c4_c SET v = 1 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|2|1"}), QueryRows(session, "SELECT id, pid, v FROM c4_c"));
  EXPECT_TRUE(QueryRows(session, "PRAGMA foreign_key_check(c4_c)").empty());

  // H6: Self-referencing UPDATE on unrelated column succeeds even on pre-existing orphan row.
  Exec(session, "PRAGMA foreign_keys = OFF");
  Exec(session,
       "CREATE TABLE h6_t(id INTEGER PRIMARY KEY, pid INT REFERENCES h6_t(id), note TEXT)");
  Exec(session, "INSERT INTO h6_t VALUES (1, 999, 'a')");
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "UPDATE h6_t SET note = 'b' WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|999|b"}),
            QueryRows(session, "SELECT id, pid, note FROM h6_t"));

  // H7: 0-row DML on broken FK fails; single-row INSERT into parent of broken immediate FK
  // succeeds.
  Exec(session, "CREATE TABLE h7_p(k INT)");
  Exec(session, "CREATE TABLE h7_c(id INTEGER PRIMARY KEY, fk INT REFERENCES h7_p(k))");
  ASSERT_FALSE(TryExec(session, "DELETE FROM h7_c").has_value());
  ASSERT_FALSE(TryExec(session, "UPDATE h7_c SET fk = 1 WHERE 0").has_value());
  ASSERT_FALSE(TryExec(session, "INSERT INTO h7_c SELECT 1, 2 WHERE 0").has_value());
  Exec(session, "INSERT INTO h7_p VALUES (1)");

  // H9: VIEW parent raises foreign key mismatch in PRAGMA foreign_key_check.
  Exec(session, "CREATE VIEW h9_v AS SELECT 1 AS id");
  Exec(session, "CREATE TABLE h9_c(pid INT REFERENCES h9_v(id))");
  auto h9_res = TryExec(session, "PRAGMA foreign_key_check(h9_c)");
  ASSERT_FALSE(h9_res.has_value());
  EXPECT_NE(std::string_view::npos, h9_res.error().message().find("foreign key mismatch"));

  // H10: Implicit PK with index-level COLLATE NOCASE matches case-insensitively.
  Exec(session, "CREATE TABLE h10_p(k TEXT, PRIMARY KEY(k COLLATE NOCASE))");
  Exec(session, "CREATE TABLE h10_c(fk TEXT REFERENCES h10_p)");
  Exec(session, "INSERT INTO h10_p VALUES ('hello')");
  Exec(session, "INSERT INTO h10_c VALUES ('HELLO')");
  EXPECT_TRUE(QueryRows(session, "PRAGMA foreign_key_check(h10_c)").empty());

  // H11: REAL-affinity child column storing whole number 1.0 matches TEXT parent '1.0'.
  Exec(session, "CREATE TABLE h11_p(k TEXT UNIQUE)");
  Exec(session, "CREATE TABLE h11_c(fk REAL REFERENCES h11_p(k))");
  Exec(session, "INSERT INTO h11_p VALUES ('1.0')");
  Exec(session, "INSERT INTO h11_c VALUES (1.0)");
  EXPECT_TRUE(QueryRows(session, "PRAGMA foreign_key_check(h11_c)").empty());

  // M12 & M14: Empty quoted parent/column names in FK reload cleanly, and COLLATE/ASC/DESC in FK
  // column lists are rejected per SQLite 3.54.0.
  Exec(session, "CREATE TABLE m12_c(a INT REFERENCES \"\"(\"\"))");
  Exec(session, "CREATE TABLE m14_p(a INT PRIMARY KEY)");
  ASSERT_FALSE(
      TryExec(
          session,
          "CREATE TABLE m14_c(a INT, FOREIGN KEY(a COLLATE nocase ASC) REFERENCES m14_p(a DESC))")
          .has_value());

  // M13: (deferred + deferred_imm) == 0 check at COMMIT.
  Exec(session, "PRAGMA foreign_keys = OFF");
  Exec(session, "CREATE TABLE m13_p(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE m13_cd(id INTEGER PRIMARY KEY, pid INT REFERENCES m13_p(id) "
       "DEFERRABLE INITIALLY DEFERRED)");
  Exec(session, "CREATE TABLE m13_ci(id INTEGER PRIMARY KEY, pid INT REFERENCES m13_p(id))");
  Exec(session, "INSERT INTO m13_cd VALUES (1, 999)");
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA defer_foreign_keys = ON");
  Exec(session, "INSERT INTO m13_ci VALUES (1, 100)");
  Exec(session, "DELETE FROM m13_cd WHERE id = 1");
  Exec(session, "COMMIT");
}

}  // namespace
}  // namespace modern_sqlite
