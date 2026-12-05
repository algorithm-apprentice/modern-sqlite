#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "modern_sqlite/platform/memory_vfs.hpp"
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

std::vector<std::string> QueryFirstColumn(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  EXPECT_TRUE(prepared.statement.has_value());
  WriteStatement stmt = std::move(*prepared.statement);
  std::vector<std::string> out;
  while (true) {
    const auto step = Must(stmt.Step());
    if (step == WriteStep::kDone) {
      break;
    }
    const auto row = stmt.row();
    if (row.empty() || row[0].type() == SqlValueType::kNull) {
      out.emplace_back("NULL");
    } else if (const auto tv = row[0].text_value(); tv.has_value()) {
      out.emplace_back(tv->bytes());
    } else if (const auto iv = row[0].integer_value(); iv.has_value()) {
      out.push_back(std::to_string(*iv));
    } else if (const auto rv = row[0].real_value(); rv.has_value()) {
      out.push_back(std::to_string(*rv));
    }
  }
  EXPECT_TRUE(stmt.Finalize().has_value());
  return out;
}

class LengthCollation final : public Collation {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return "BYLEN"; }
  [[nodiscard]] std::weak_ordering Compare(Utf8View left, Utf8View right) const noexcept override {
    if (left.size_bytes() != right.size_bytes()) {
      return left.size_bytes() < right.size_bytes() ? std::weak_ordering::less
                                                    : std::weak_ordering::greater;
    }
    const int cmp = left.bytes().compare(right.bytes());
    return cmp < 0 ? std::weak_ordering::less
                   : (cmp > 0 ? std::weak_ordering::greater : std::weak_ordering::equivalent);
  }
};

TEST(InMemoryAndExtensions, MemoryVfsAndSessionIsolation) {
  auto db1 = Must(WriteSession::Open(":memory:"));
  auto db2 = Must(WriteSession::Open(":memory:"));
  EXPECT_TRUE(db1.in_memory());
  EXPECT_FALSE(db1.read_only());
  EXPECT_EQ(db1.path(), "");

  Exec(db1, "CREATE TABLE t(id INTEGER PRIMARY KEY, val TEXT)");
  Exec(db1, "INSERT INTO t VALUES (1, 'hello'), (2, 'world')");
  EXPECT_EQ(db1.changes(), 2U);
  EXPECT_EQ(db1.total_changes(), 2U);

  // db2 is completely isolated from db1.
  EXPECT_FALSE(db2.Prepare(Utf8View{"SELECT * FROM t"}).has_value());

  // Full rollback and savepoint support in memory.
  Exec(db1, "BEGIN");
  Exec(db1, "DELETE FROM t WHERE id = 1");
  Exec(db1, "ROLLBACK");
  EXPECT_EQ(QueryFirstColumn(db1, "SELECT val FROM t ORDER BY id"),
            (std::vector<std::string>{"hello", "world"}));

  // WAL mode switch on :memory: stays in memory mode cleanly.
  EXPECT_FALSE(Must(db1.SetWalMode(true)));
  EXPECT_EQ(QueryFirstColumn(db1, "PRAGMA journal_mode"), (std::vector<std::string>{"memory"}));
}

TEST(InMemoryAndExtensions, NativeCustomScalarAggregateAndCollation) {
  auto db = Must(WriteSession::Open(":memory:"));

  ASSERT_TRUE(db.RegisterScalarFunction(
                    "triple", FunctionArity::Exact(1U), FunctionDeterminism::kDeterministic,
                    [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                       void*) -> Result<SqlValue> {
                      if (const auto iv = args[0].integer_value(); iv.has_value()) {
                        return SqlValue::Integer(*iv * 3);
                      }
                      return SqlValue{};
                    })
                  .has_value());

  ASSERT_TRUE(db.RegisterCollation(std::make_shared<LengthCollation>()).has_value());

  Exec(db, "CREATE TABLE items(name TEXT COLLATE BYLEN, n INT)");
  Exec(db, "INSERT INTO items VALUES ('pear', 2), ('fig', 3), ('watermelon', 4)");

  EXPECT_EQ(QueryFirstColumn(db, "SELECT name FROM items ORDER BY name"),
            (std::vector<std::string>{"fig", "pear", "watermelon"}));
  EXPECT_EQ(QueryFirstColumn(db, "SELECT triple(n) FROM items ORDER BY name"),
            (std::vector<std::string>{"9", "6", "12"}));
}

TEST(InMemoryAndExtensions, MemoryVfsSemanticsAndWildcardBuiltInTombstone) {
  MemoryVfs vfs;
  const std::string_view p = "mem_test_file";
  EXPECT_FALSE(vfs.Open(p, FileOpenOptions{.access = FileAccessMode::kReadWrite, .create = false})
                   .has_value());

  {
    auto opened =
        Must(vfs.Open(p, FileOpenOptions{.access = FileAccessMode::kReadWrite, .create = true}));
    EXPECT_FALSE(vfs.Open(p, FileOpenOptions{.access = FileAccessMode::kReadWrite,
                                             .create = true,
                                             .exclusive_create = true})
                     .has_value());
    (void)opened;
  }

  {
    auto ro =
        Must(vfs.Open(p, FileOpenOptions{.access = FileAccessMode::kReadOnly, .create = false}));
    EXPECT_TRUE(ro.file->Lock(DatabaseLock::kShared).has_value());
    EXPECT_FALSE(ro.file->Lock(DatabaseLock::kReserved).has_value());
  }
  EXPECT_TRUE(vfs.Delete(p, DirectorySync::kNo).has_value());
  EXPECT_FALSE(Must(vfs.Access(p, FileAccessQuery::kExists)));

  // Wildcard RemoveFunction(std::nullopt) hides built-in `abs`, and re-registering overrides it.
  auto db = Must(WriteSession::Open(":memory:"));
  EXPECT_EQ(QueryFirstColumn(db, "SELECT abs(-5)"), (std::vector<std::string>{"5"}));
  ASSERT_TRUE(db.RemoveFunction("abs", std::nullopt).has_value());
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT abs(-5)"}).has_value());
  ASSERT_TRUE(db.RegisterScalarFunction(
                    "abs", FunctionArity::Exact(1U), FunctionDeterminism::kDeterministic,
                    [](const ScalarFunctionContext&, std::span<const SqlValue>,
                       void*) -> Result<SqlValue> { return SqlValue::Integer(999); })
                  .has_value());
  EXPECT_EQ(QueryFirstColumn(db, "SELECT abs(-5)"), (std::vector<std::string>{"999"}));

  // Varargs RemoveFunction(AtLeast(0)) removes varargs scalar min(...) without removing 1-arg
  // aggregate min(x).
  EXPECT_EQ(QueryFirstColumn(db, "SELECT min(3, 1, 2)"), (std::vector<std::string>{"1"}));
  ASSERT_TRUE(db.RemoveFunction("min", FunctionArity::AtLeast(0U)).has_value());
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT min(3, 1, 2)"}).has_value());
  Exec(db, "CREATE TABLE nums(x INT)");
  Exec(db, "INSERT INTO nums VALUES (4), (2), (9)");
  EXPECT_EQ(QueryFirstColumn(db, "SELECT min(x) FROM nums"), (std::vector<std::string>{"2"}));
}

TEST(InMemoryAndExtensions, ReindexRebuildsIndexesAndRollsBackUniqueViolations) {
  struct ToggleCollation final : Collation {
    std::atomic<bool> collapse_all{false};
    std::atomic<bool> reverse_order{false};

    [[nodiscard]] std::string_view name() const noexcept override { return "TOGGLE"; }
    [[nodiscard]] std::weak_ordering Compare(Utf8View left,
                                             Utf8View right) const noexcept override {
      if (collapse_all.load(std::memory_order_relaxed)) {
        return std::weak_ordering::equivalent;
      }
      const std::string_view a = left.bytes();
      const std::string_view b = right.bytes();
      if (reverse_order.load(std::memory_order_relaxed)) {
        return b <=> a;
      }
      return a <=> b;
    }
  };

  auto db = Must(WriteSession::Open(":memory:"));
  auto coll = std::make_shared<ToggleCollation>();
  ASSERT_TRUE(db.RegisterCollation(coll).has_value());

  Exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, k TEXT COLLATE TOGGLE)");
  Exec(db, "CREATE UNIQUE INDEX idx_t_k ON t(k)");
  Exec(db, "INSERT INTO t VALUES (1, 'alpha'), (2, 'beta'), (3, 'gamma')");

  EXPECT_EQ(QueryFirstColumn(db, "SELECT k FROM t INDEXED BY idx_t_k ORDER BY k"),
            (std::vector<std::string>{"alpha", "beta", "gamma"}));

  // Reverse the collation order and REINDEX by collation name: index scan reflects the new order.
  coll->reverse_order.store(true, std::memory_order_relaxed);
  Exec(db, "REINDEX TOGGLE");
  EXPECT_EQ(QueryFirstColumn(db, "SELECT k FROM t INDEXED BY idx_t_k ORDER BY k"),
            (std::vector<std::string>{"gamma", "beta", "alpha"}));
  EXPECT_EQ(QueryFirstColumn(db, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));

  // Collapsing all keys triggers UNIQUE failure on REINDEX and atomically rolls back cleanly.
  coll->collapse_all.store(true, std::memory_order_relaxed);
  {
    auto prepared = Must(db.Prepare(Utf8View{"REINDEX idx_t_k"}));
    ASSERT_TRUE(prepared.statement.has_value());
    auto res = prepared.statement->Step();
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, res.error().code());
  }
  coll->collapse_all.store(false, std::memory_order_relaxed);
  EXPECT_EQ(QueryFirstColumn(db, "SELECT k FROM t INDEXED BY idx_t_k ORDER BY k"),
            (std::vector<std::string>{"gamma", "beta", "alpha"}));
  EXPECT_EQ(QueryFirstColumn(db, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
}

}  // namespace
}  // namespace modern_sqlite
