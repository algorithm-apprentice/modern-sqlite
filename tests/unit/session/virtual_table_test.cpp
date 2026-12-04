#include "modern_sqlite/runtime/virtual_table.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

template <typename T>
T Must(Result<T> result) {
  EXPECT_TRUE(result.has_value()) << (result.has_value() ? "" : result.error().message());
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value());
  WriteStatement stmt = std::move(*prepared.statement);
  while (true) {
    const auto step = Must(stmt.Step());
    if (step == WriteStep::kDone) {
      break;
    }
  }
  EXPECT_TRUE(stmt.Finalize().has_value());
}

std::vector<std::vector<std::string>> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  EXPECT_TRUE(prepared.statement.has_value());
  WriteStatement stmt = std::move(*prepared.statement);
  std::vector<std::vector<std::string>> rows;
  while (true) {
    const auto step = Must(stmt.Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::vector<std::string> cells;
    for (const SqlValue& cell : stmt.row()) {
      if (cell.type() == SqlValueType::kNull) {
        cells.emplace_back("NULL");
      } else if (const auto tv = cell.text_value(); tv.has_value()) {
        cells.emplace_back(tv->bytes());
      } else if (const auto iv = cell.integer_value(); iv.has_value()) {
        cells.push_back(std::to_string(*iv));
      } else if (const auto rv = cell.real_value(); rv.has_value()) {
        cells.push_back(std::to_string(*rv));
      }
    }
    rows.push_back(std::move(cells));
  }
  EXPECT_TRUE(stmt.Finalize().has_value());
  return rows;
}

std::vector<std::string> QueryCol0(WriteSession& session, std::string_view sql) {
  std::vector<std::string> out;
  for (auto& row : QueryRows(session, sql)) {
    out.push_back(row.empty() ? std::string{} : std::move(row[0]));
  }
  return out;
}

// ============================================================================
// Writable Transactional In-Memory Virtual Table for Testing
// ============================================================================

struct MemKvRow {
  std::string key{};
  std::int64_t val = 0;
};

struct MemKvState {
  std::map<std::int64_t, MemKvRow> rows{};
  std::optional<std::map<std::int64_t, MemKvRow>> tx_backup{};
  std::int64_t next_rowid = 1;
  std::atomic<int> best_index_calls{0};
  std::atomic<int> filter_eq_calls{0};
  std::atomic<int> sync_calls{0};
  std::atomic<int> commit_calls{0};
  std::atomic<int> rollback_calls{0};
  std::atomic<int> destroy_calls{0};
  std::atomic<int> connect_calls{0};
};

class MemKvCursor final : public VirtualTableCursor {
 public:
  explicit MemKvCursor(std::shared_ptr<MemKvState> state) : state_(std::move(state)) {}

  [[nodiscard]] Status Filter(int idx_num, std::string_view,
                              std::span<const SqlValue> args) override {
    snapshot_.clear();
    pos_ = 0U;
    std::optional<std::string> key_filter;
    if (idx_num == 1 && !args.empty()) {
      ++state_->filter_eq_calls;
      if (const auto tv = args[0].text_value(); tv.has_value()) {
        key_filter = std::string{tv->bytes()};
      } else {
        return {};
      }
    }
    for (const auto& [rid, row] : state_->rows) {
      if (key_filter.has_value() && row.key != *key_filter) {
        continue;
      }
      snapshot_.emplace_back(rid, row);
    }
    return {};
  }

  [[nodiscard]] Status Next() override {
    if (pos_ < snapshot_.size()) {
      ++pos_;
    }
    return {};
  }

  [[nodiscard]] bool Eof() const noexcept override { return pos_ >= snapshot_.size(); }

  [[nodiscard]] Result<SqlValue> Column(std::size_t col) override {
    const MemKvRow& row = snapshot_[pos_].second;
    if (col == 0U) {
      return SqlValue::Text(row.key);
    }
    if (col == 1U) {
      return SqlValue::Integer(row.val);
    }
    return SqlValue{};
  }

  [[nodiscard]] Result<std::int64_t> Rowid() override { return snapshot_[pos_].first; }

 private:
  std::shared_ptr<MemKvState> state_;
  std::vector<std::pair<std::int64_t, MemKvRow>> snapshot_{};
  std::size_t pos_ = 0U;
};

class MemKvTable final : public VirtualTable {
 public:
  explicit MemKvTable(std::shared_ptr<MemKvState> state) : state_(std::move(state)) {
    auto parsed = ParseVirtualTableSchemaSql("CREATE TABLE x(k TEXT, v INT)");
    EXPECT_TRUE(parsed.has_value());
    schema_ = std::move(*parsed);
  }

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override {
    ++state_->best_index_calls;
    info.constraint_usage.assign(info.constraints.size(), VirtualTableConstraintUsage{});
    for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
      if (info.constraints[i].usable && info.constraints[i].column == 0 &&
          info.constraints[i].op == VirtualTableConstraintOp::kEq) {
        info.idx_num = 1;
        info.constraint_usage[i].argv_index = 1;
        info.estimated_cost = 10.0;
        info.estimated_rows = 1;
        return {};
      }
    }
    info.idx_num = 0;
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override {
    return std::make_unique<MemKvCursor>(state_);
  }

  [[nodiscard]] bool supports_update() const noexcept override { return true; }

  [[nodiscard]] Result<std::int64_t> Update(const VirtualTableUpdateRequest& req) override {
    if (req.kind == VirtualTableUpdateRequest::Kind::kDelete) {
      state_->rows.erase(req.old_rowid.value_or(0));
      return std::int64_t{0};
    }
    MemKvRow row;
    if (!req.column_values.empty()) {
      if (const auto tv = req.column_values[0].text_value(); tv.has_value()) {
        row.key = std::string{tv->bytes()};
      }
    }
    if (req.column_values.size() >= 2U) {
      if (const auto iv = req.column_values[1].integer_value(); iv.has_value()) {
        row.val = *iv;
      }
    }
    if (req.kind == VirtualTableUpdateRequest::Kind::kInsert) {
      const std::int64_t rid = req.new_rowid.value_or(state_->next_rowid++);
      if (rid >= state_->next_rowid) {
        state_->next_rowid = rid + 1;
      }
      state_->rows[rid] = std::move(row);
      return rid;
    }
    const std::int64_t old_rid = req.old_rowid.value_or(0);
    const std::int64_t new_rid = req.new_rowid.value_or(old_rid);
    if (old_rid != new_rid) {
      state_->rows.erase(old_rid);
    }
    state_->rows[new_rid] = std::move(row);
    return new_rid;
  }

  [[nodiscard]] Status Begin() override {
    state_->tx_backup = state_->rows;
    return {};
  }
  [[nodiscard]] Status Sync() override {
    ++state_->sync_calls;
    return {};
  }
  [[nodiscard]] Status Commit() override {
    ++state_->commit_calls;
    state_->tx_backup.reset();
    return {};
  }
  [[nodiscard]] Status Rollback() override {
    ++state_->rollback_calls;
    if (state_->tx_backup.has_value()) {
      state_->rows = std::move(*state_->tx_backup);
      state_->tx_backup.reset();
    }
    return {};
  }
  [[nodiscard]] Status Destroy() override {
    ++state_->destroy_calls;
    state_->rows.clear();
    return {};
  }

 private:
  std::shared_ptr<MemKvState> state_;
  VirtualTableSchema schema_{};
};

class MemKvModule final : public VirtualTableModule {
 public:
  explicit MemKvModule(std::shared_ptr<MemKvState> state) : state_(std::move(state)) {}

  [[nodiscard]] std::string_view name() const noexcept override { return "memkv"; }
  [[nodiscard]] bool supports_create() const noexcept override { return true; }
  [[nodiscard]] bool is_eponymous() const noexcept override { return false; }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Create(
      std::string_view, std::string_view, std::span<const std::string_view>) override {
    return std::make_shared<MemKvTable>(state_);
  }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Connect(
      std::string_view, std::string_view, std::span<const std::string_view>) override {
    ++state_->connect_calls;
    return std::make_shared<MemKvTable>(state_);
  }

 private:
  std::shared_ptr<MemKvState> state_;
};

TEST(VirtualTables, GenerateSeriesCorePushdownOrderAndCorrelatedJoin) {
  auto db = Must(WriteSession::Open(":memory:"));

  // Basic ascending, step, descending, empty, step=0, NULL arg.
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 5)"),
            (std::vector<std::string>{"1", "2", "3", "4", "5"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 10, 2)"),
            (std::vector<std::string>{"1", "3", "5", "7", "9"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(10, 1, -3)"),
            (std::vector<std::string>{"10", "7", "4", "1"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(5, 1)"), std::vector<std::string>{});
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 4, 0)"),
            (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, NULL)"),
            std::vector<std::string>{});

  // Hidden columns omitted from SELECT *, selectable explicitly.
  EXPECT_EQ(QueryRows(db, "SELECT * FROM generate_series(2, 4)"),
            (std::vector<std::vector<std::string>>{{"2"}, {"3"}, {"4"}}));
  EXPECT_EQ(QueryRows(db, "SELECT value, start, stop, step FROM generate_series(2, 6, 2)"),
            (std::vector<std::vector<std::string>>{
                {"2", "2", "6", "2"}, {"4", "2", "6", "2"}, {"6", "2", "6", "2"}}));

  // Eponymous predicate syntax & range pushdown & ORDER BY consumption.
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series WHERE start = 3 AND stop = 6"),
            (std::vector<std::string>{"3", "4", "5", "6"}));
  EXPECT_EQ(
      QueryCol0(db, "SELECT value FROM generate_series(1, 20) WHERE value >= 7 AND value < 10"),
      (std::vector<std::string>{"7", "8", "9"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 5) ORDER BY value DESC"),
            (std::vector<std::string>{"5", "4", "3", "2", "1"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(10, 1, -3) ORDER BY value ASC"),
            (std::vector<std::string>{"1", "4", "7", "10"}));

  // Global aggregates over virtual table.
  EXPECT_EQ(QueryRows(db,
                      "SELECT SUM(value), COUNT(*), MIN(value), MAX(value) "
                      "FROM generate_series(1, 10)"),
            (std::vector<std::vector<std::string>>{{"55", "10", "1", "10"}}));

  // Correlated TVF join + LEFT JOIN with empty right TVF.
  Exec(db, "CREATE TABLE ranges(name TEXT, lo INT, hi INT)");
  Exec(db, "INSERT INTO ranges VALUES ('a', 1, 3), ('b', 10, 11), ('empty', 5, 1)");
  EXPECT_EQ(QueryRows(db,
                      "SELECT r.name, s.value FROM ranges r JOIN generate_series(r.lo, r.hi) AS s "
                      "ORDER BY r.name, s.value"),
            (std::vector<std::vector<std::string>>{
                {"a", "1"}, {"a", "2"}, {"a", "3"}, {"b", "10"}, {"b", "11"}}));
  EXPECT_EQ(QueryRows(db,
                      "SELECT r.name, s.value FROM ranges r "
                      "LEFT JOIN generate_series(r.lo, r.hi) AS s "
                      "WHERE r.name = 'empty'"),
            (std::vector<std::vector<std::string>>{{"empty", "NULL"}}));

  // PRAGMA table_info / table_xinfo on eponymous virtual table.
  EXPECT_EQ(QueryRows(db, "PRAGMA table_info(generate_series)").size(), 1U);
  EXPECT_EQ(QueryRows(db, "PRAGMA table_xinfo(generate_series)").size(), 4U);

  // Malformed / error paths.
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT * FROM generate_series(1, 2, 3, 4)"}).has_value());
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT * FROM ranges(1)"}).has_value());
  {
    auto p = Must(db.Prepare(Utf8View{"CREATE VIRTUAL TABLE g USING generate_series"}));
    ASSERT_TRUE(p.statement.has_value());
    EXPECT_FALSE(p.statement->Step().has_value());
  }
}

TEST(VirtualTables, CustomWritableVirtualTableLifecycleTransactionsAndDrop) {
  auto db = Must(WriteSession::Open(":memory:"));
  auto state = std::make_shared<MemKvState>();
  ASSERT_TRUE(db.RegisterVirtualTableModule(std::make_shared<MemKvModule>(state)).has_value());

  Exec(db, "CREATE VIRTUAL TABLE kv USING memkv(opt1, opt2)");
  Exec(db, "CREATE VIRTUAL TABLE IF NOT EXISTS kv USING memkv(opt1)");
  EXPECT_FALSE(db.Prepare(Utf8View{"CREATE VIRTUAL TABLE kv USING memkv"}).has_value());

  // Schema & PRAGMA inspection.
  EXPECT_EQ(QueryRows(db, "SELECT type, name, rootpage FROM sqlite_schema WHERE name = 'kv'"),
            (std::vector<std::vector<std::string>>{{"table", "kv", "0"}}));
  EXPECT_EQ(QueryRows(db, "PRAGMA table_info(kv)").size(), 2U);
  {
    const auto tbl_list = QueryRows(db, "PRAGMA table_list(kv)");
    ASSERT_EQ(tbl_list.size(), 1U);
    EXPECT_EQ(tbl_list[0][1], "kv");
    EXPECT_EQ(tbl_list[0][2], "virtual");
    EXPECT_EQ(tbl_list[0][3], "2");
  }

  // INSERT (multi-row & parameterized), BestIndex pushdown, UPDATE, DELETE.
  Exec(db, "INSERT INTO kv VALUES ('alpha', 10), ('beta', 20), ('gamma', 30)");
  EXPECT_EQ(db.changes(), 3U);
  EXPECT_EQ(db.last_insert_rowid(), 3);

  {
    auto p = Must(db.Prepare(Utf8View{"INSERT INTO kv(k, v) VALUES (?1, ?2)"}));
    ASSERT_TRUE(p.statement.has_value());
    ASSERT_TRUE(p.statement->Bind(1U, SqlValue::Text("delta")).has_value());
    ASSERT_TRUE(p.statement->Bind(2U, SqlValue::Integer(40)).has_value());
    EXPECT_EQ(Must(p.statement->Step()), WriteStep::kDone);
  }

  const int eq_before = state->filter_eq_calls.load();
  EXPECT_EQ(QueryRows(db, "SELECT rowid, k, v FROM kv WHERE k = 'beta'"),
            (std::vector<std::vector<std::string>>{{"2", "beta", "20"}}));
  EXPECT_GT(state->best_index_calls.load(), 0);
  EXPECT_GT(state->filter_eq_calls.load(), eq_before);

  Exec(db, "UPDATE kv SET v = v + 5 WHERE k = 'beta'");
  EXPECT_EQ(db.changes(), 1U);
  EXPECT_EQ(QueryCol0(db, "SELECT v FROM kv WHERE k = 'beta'"), (std::vector<std::string>{"25"}));

  Exec(db, "DELETE FROM kv WHERE v >= 30");
  EXPECT_EQ(db.changes(), 2U);
  EXPECT_EQ(QueryRows(db, "SELECT k, v FROM kv ORDER BY k"),
            (std::vector<std::vector<std::string>>{{"alpha", "10"}, {"beta", "25"}}));

  // Explicit transaction ROLLBACK restores virtual table state.
  Exec(db, "BEGIN");
  Exec(db, "INSERT INTO kv VALUES ('temp', 99)");
  EXPECT_EQ(QueryCol0(db, "SELECT k FROM kv WHERE k = 'temp'"), (std::vector<std::string>{"temp"}));
  Exec(db, "ROLLBACK");
  EXPECT_GT(state->rollback_calls.load(), 0);
  EXPECT_TRUE(QueryCol0(db, "SELECT k FROM kv WHERE k = 'temp'").empty());

  // Explicit transaction COMMIT calls Sync & Commit.
  const int syncs_before = state->sync_calls.load();
  const int commits_before = state->commit_calls.load();
  Exec(db, "BEGIN");
  Exec(db, "INSERT INTO kv VALUES ('committed', 77)");
  Exec(db, "COMMIT");
  EXPECT_GT(state->sync_calls.load(), syncs_before);
  EXPECT_GT(state->commit_calls.load(), commits_before);
  EXPECT_EQ(QueryCol0(db, "SELECT v FROM kv WHERE k = 'committed'"),
            (std::vector<std::string>{"77"}));

  // DROP TABLE invokes Destroy and removes sqlite_schema entry.
  Exec(db, "DROP TABLE kv");
  EXPECT_EQ(state->destroy_calls.load(), 1);
  EXPECT_TRUE(QueryRows(db, "SELECT name FROM sqlite_schema WHERE name = 'kv'").empty());
  Exec(db, "DROP TABLE IF EXISTS kv");
}

TEST(VirtualTables, PersistentVirtualTableReopenAndLazyConnect) {
  const auto tmp = std::filesystem::temp_directory_path() / "modern_sqlite_vtab_reopen.db";
  std::error_code ec;
  std::filesystem::remove(tmp, ec);

  auto state = std::make_shared<MemKvState>();
  {
    auto db = Must(WriteSession::Open(tmp.string()));
    ASSERT_TRUE(db.RegisterVirtualTableModule(std::make_shared<MemKvModule>(state)).has_value());
    Exec(db, "CREATE TABLE regular(x INT)");
    Exec(db, "INSERT INTO regular VALUES (42)");
    Exec(db, "CREATE VIRTUAL TABLE vt USING memkv(a, b)");
  }

  // Reopen WITHOUT registering memkv: regular tables work, vt reports missing module.
  {
    auto db = Must(WriteSession::Open(tmp.string()));
    EXPECT_EQ(QueryCol0(db, "SELECT x FROM regular"), (std::vector<std::string>{"42"}));
    EXPECT_FALSE(db.Prepare(Utf8View{"SELECT * FROM vt"}).has_value());

    // Register module -> lazy Connect enables queries and writes immediately.
    ASSERT_TRUE(db.RegisterVirtualTableModule(std::make_shared<MemKvModule>(state)).has_value());
    Exec(db, "INSERT INTO vt VALUES ('reopened', 123)");
    EXPECT_GT(state->connect_calls.load(), 0);
    EXPECT_EQ(QueryCol0(db, "SELECT v FROM vt WHERE k = 'reopened'"),
              (std::vector<std::string>{"123"}));
  }

  std::filesystem::remove(tmp, ec);
}

TEST(VirtualTables, ParseVirtualTableSchemaSqlEdgeCases) {
  auto s = Must(ParseVirtualTableSchemaSql(
      "CREATE TABLE x(\"col one\" VARCHAR(20), [b] INT HIDDEN, `c` TEXT, PRIMARY KEY(\"col one\")) "
      "WITHOUT ROWID"));
  EXPECT_TRUE(s.without_rowid);
  ASSERT_EQ(s.columns.size(), 3U);
  EXPECT_EQ(s.columns[0].name, "col one");
  EXPECT_EQ(s.columns[0].declared_type, std::optional<std::string>{"VARCHAR(20)"});
  EXPECT_FALSE(s.columns[0].hidden);
  EXPECT_EQ(s.columns[1].name, "b");
  EXPECT_TRUE(s.columns[1].hidden);
  EXPECT_EQ(s.columns[2].name, "c");

  EXPECT_FALSE(ParseVirtualTableSchemaSql("SELECT 1").has_value());
  EXPECT_FALSE(ParseVirtualTableSchemaSql("CREATE TABLE x()").has_value());
  EXPECT_FALSE(ParseVirtualTableSchemaSql("CREATE TABLE x(a INT").has_value());
  EXPECT_FALSE(ParseVirtualTableSchemaSql("CREATE TABLE x(a INT, )").has_value());
  EXPECT_FALSE(ParseVirtualTableSchemaSql("CREATE TABLE (a INT)").has_value());
  EXPECT_FALSE(ParseVirtualTableSchemaSql("CREATE TABLE x(a INT, a TEXT)").has_value());
  EXPECT_FALSE(ParseVirtualTableSchemaSql("CREATE TABLE x(a INT) GARBAGE").has_value());

  auto coll = Must(ParseVirtualTableSchemaSql("CREATE TABLE x(a TEXT COLLATE hidden, b INT)"));
  ASSERT_EQ(coll.columns.size(), 2U);
  EXPECT_FALSE(coll.columns[0].hidden);
  EXPECT_EQ(coll.columns[0].collation_name, "hidden");
}

TEST(VirtualTables, AdversarialReviewRegressions) {
  auto db = Must(WriteSession::Open(":memory:"));

  // C7: Exact REAL & TEXT range bounds and INT64_MIN step with ORDER BY ASC.
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 5) WHERE value < 2.5"),
            (std::vector<std::string>{"1", "2"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(-5, 0) WHERE value > -2.5"),
            (std::vector<std::string>{"-2", "-1", "0"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 5) WHERE value < 'abc'"),
            (std::vector<std::string>{"1", "2", "3", "4", "5"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series(1, 5) WHERE value > 'abc'"),
            std::vector<std::string>{});
  EXPECT_EQ(QueryCol0(db,
                      "SELECT value FROM generate_series(0, -9223372036854775808, "
                      "-9223372036854775808) ORDER BY value ASC"),
            (std::vector<std::string>{"-9223372036854775808", "0"}));

  // C8.1: BestIndex omit=true honored for step=0 and string-coerced hidden args.
  EXPECT_EQ(QueryCol0(db,
                      "SELECT value FROM generate_series WHERE start = 1 AND stop = 4 "
                      "AND step = 0"),
            (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryCol0(db, "SELECT value FROM generate_series WHERE start = '2' AND stop = '4'"),
            (std::vector<std::string>{"2", "3", "4"}));

  // C9: NATURAL JOIN skips HIDDEN columns.
  EXPECT_EQ(QueryCol0(db,
                      "SELECT value FROM generate_series(1, 3) a "
                      "NATURAL JOIN generate_series(2, 4) b ORDER BY value"),
            (std::vector<std::string>{"2", "3"}));

  // C8.2 + H1 + H4: LEFT JOIN ON pushdown, subquery in TVF arg, covering index + correlated TVF,
  // window function over correlated TVF, and reverse-order WHERE join steering via BestIndex!
  Exec(db, "CREATE TABLE ranges(name TEXT, lo INT, hi INT)");
  Exec(db, "CREATE INDEX idx_ranges_name ON ranges(name)");
  Exec(db, "INSERT INTO ranges VALUES ('a', 1, 3), ('empty', 5, 1)");
  EXPECT_EQ(QueryRows(db,
                      "SELECT r.name, s.value FROM ranges r "
                      "LEFT JOIN generate_series AS s ON s.start = r.lo AND s.stop = r.hi "
                      "WHERE r.name = 'a' ORDER BY s.value"),
            (std::vector<std::vector<std::string>>{{"a", "1"}, {"a", "2"}, {"a", "3"}}));
  EXPECT_EQ(QueryCol0(db,
                      "SELECT value FROM generate_series(1, (SELECT MAX(hi) FROM ranges "
                      "WHERE name = 'a'))"),
            (std::vector<std::string>{"1", "2", "3"}));
  EXPECT_EQ(
      QueryRows(db,
                "SELECT r.name, s.value, ROW_NUMBER() OVER (ORDER BY s.value) "
                "FROM ranges r JOIN generate_series(r.lo, r.hi) AS s "
                "WHERE r.name = 'a'"),
      (std::vector<std::vector<std::string>>{{"a", "1", "1"}, {"a", "2", "2"}, {"a", "3", "3"}}));
  EXPECT_EQ(QueryRows(db,
                      "SELECT r.name, s.value FROM generate_series AS s, ranges AS r "
                      "WHERE s.start = r.lo AND s.stop = r.hi ORDER BY s.value"),
            (std::vector<std::vector<std::string>>{{"a", "1"}, {"a", "2"}, {"a", "3"}}));

  // M3: CTE cannot be invoked as a table-valued function.
  EXPECT_FALSE(db.Prepare(Utf8View{"WITH c(x) AS (SELECT 1) SELECT * FROM c()"}).has_value());

  // H3 + C5: Duplicate column rejected at Prepare, non-integer rowid rejected, DROP TABLE in
  // rolled-back transaction preserves virtual table, SAVEPOINT RELEASE commits virtual table!
  auto state = std::make_shared<MemKvState>();
  ASSERT_TRUE(db.RegisterVirtualTableModule(std::make_shared<MemKvModule>(state)).has_value());
  Exec(db, "CREATE VIRTUAL TABLE kv USING memkv");
  EXPECT_FALSE(db.Prepare(Utf8View{"INSERT INTO kv(k, k) VALUES ('a', 'b')"}).has_value());
  {
    auto p = Must(db.Prepare(Utf8View{"INSERT INTO kv(rowid, k, v) VALUES ('abc', 'x', 1)"}));
    ASSERT_TRUE(p.statement.has_value());
    EXPECT_FALSE(p.statement->Step().has_value());
  }
  Exec(db, "SAVEPOINT sp1");
  Exec(db, "INSERT INTO kv VALUES ('from_sp', 55)");
  Exec(db, "RELEASE sp1");
  EXPECT_GT(state->commit_calls.load(), 0);

  Exec(db, "BEGIN");
  Exec(db, "DROP TABLE kv");
  Exec(db, "ROLLBACK");
  EXPECT_EQ(state->destroy_calls.load(), 0);
  EXPECT_EQ(QueryCol0(db, "SELECT v FROM kv WHERE k = 'from_sp'"),
            (std::vector<std::string>{"55"}));

  Exec(db, "BEGIN");
  Exec(db, "CREATE VIRTUAL TABLE kv2 USING memkv");
  Exec(db, "ROLLBACK");
  EXPECT_EQ(state->destroy_calls.load(), 1);
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT * FROM kv2"}).has_value());
}

}  // namespace
}  // namespace modern_sqlite
