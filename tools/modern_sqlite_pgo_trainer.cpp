#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>

#include "sqlite3.h"

namespace {

struct SqliteDbDeleter {
  void operator()(sqlite3* db) const noexcept {
    if (db != nullptr) {
      static_cast<void>(sqlite3_close(db));
    }
  }
};

struct SqliteStmtDeleter {
  void operator()(sqlite3_stmt* stmt) const noexcept {
    if (stmt != nullptr) {
      static_cast<void>(sqlite3_finalize(stmt));
    }
  }
};

using DbHandle = std::unique_ptr<sqlite3, SqliteDbDeleter>;
using StmtHandle = std::unique_ptr<sqlite3_stmt, SqliteStmtDeleter>;

struct TrainerOptions {
  std::string database_path;
  int scale = 100;
  bool keep_database = false;
  bool show_help = false;
};

struct WorkloadConfig {
  int row_count = 0;
  int oltp_iterations = 0;
  int analytical_repeats = 0;
  int dml_rows = 0;
  bool in_memory = false;
};

struct WorkloadStats {
  std::uint64_t statements = 0;
  std::uint64_t rows = 0;
};

struct DatabaseFiles {
  std::filesystem::path main_path;
  std::filesystem::path wal_path;
  std::filesystem::path shm_path;
};

DatabaseFiles MakeDatabaseFiles(const std::filesystem::path& base_path) {
  DatabaseFiles files;
  files.main_path = base_path;
  files.wal_path = base_path;
  files.wal_path += "-wal";
  files.shm_path = base_path;
  files.shm_path += "-shm";
  return files;
}

void RemoveDatabaseFiles(const DatabaseFiles& files) noexcept {
  std::error_code ec;
  if (!files.main_path.empty()) {
    static_cast<void>(std::filesystem::remove(files.main_path, ec));
  }
  if (!files.wal_path.empty()) {
    static_cast<void>(std::filesystem::remove(files.wal_path, ec));
  }
  if (!files.shm_path.empty()) {
    static_cast<void>(std::filesystem::remove(files.shm_path, ec));
  }
}

struct CleanupGuard {
  DatabaseFiles files;
  bool active = false;

  ~CleanupGuard() noexcept {
    if (active) {
      RemoveDatabaseFiles(files);
    }
  }
};

void PrintUsage() {
  std::cout << "Usage: modern_sqlite_pgo_trainer [--db <path|:memory:>] [--scale <1..1000>] "
               "[--quick] [--keep-db] [--help]\n";
}

std::optional<int> ParsePositiveInt(std::string_view text) {
  int value = 0;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end || value < 1 || value > 1000) {
    return std::nullopt;
  }
  return value;
}

std::optional<TrainerOptions> ParseArguments(std::span<char* const> args) {
  TrainerOptions options;
  for (std::size_t index = 1; index < args.size(); ++index) {
    const std::string_view arg{args[index]};
    if (arg == "--help" || arg == "-h") {
      options.show_help = true;
      return options;
    }
    if (arg == "--quick") {
      options.scale = 3;
      continue;
    }
    if (arg == "--keep-db") {
      options.keep_database = true;
      continue;
    }
    if (arg == "--db") {
      if (index + 1 >= args.size()) {
        std::cerr << "error: --db requires a path argument\n";
        return std::nullopt;
      }
      const std::string_view db_arg{args[++index]};
      if (db_arg.empty()) {
        std::cerr << "error: --db path must not be empty\n";
        return std::nullopt;
      }
      options.database_path.assign(db_arg);
      continue;
    }
    if (arg == "--scale") {
      if (index + 1 >= args.size()) {
        std::cerr << "error: --scale requires an integer in [1, 1000]\n";
        return std::nullopt;
      }
      const auto parsed = ParsePositiveInt(args[++index]);
      if (!parsed.has_value()) {
        std::cerr << "error: --scale must be an integer in [1, 1000]\n";
        return std::nullopt;
      }
      options.scale = *parsed;
      continue;
    }
    std::cerr << "error: unknown argument '" << arg << "'\n";
    return std::nullopt;
  }
  return options;
}

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  std::string out;
  out.reserve(u8.size());
  for (const char8_t ch : u8) {
    out.push_back(static_cast<char>(ch));
  }
  return out;
}

std::filesystem::path MakeDefaultTempPath() {
  std::error_code ec;
  std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
  if (ec || dir.empty()) {
    dir = std::filesystem::current_path(ec);
  }
  const auto ticks =
      static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  std::random_device rd;
  const std::uint64_t nonce =
      (static_cast<std::uint64_t>(rd()) << 32U) ^ static_cast<std::uint64_t>(rd());
  return dir /
         ("modern_sqlite_pgo_train_" + std::to_string(ticks) + "_" + std::to_string(nonce) + ".db");
}

StmtHandle PrepareStatement(sqlite3* db, std::string_view sql) {
  if (sql.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    std::cerr << "error: SQL statement exceeds int length limit\n";
    return nullptr;
  }
  sqlite3_stmt* raw_stmt = nullptr;
  const int rc =
      sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &raw_stmt, nullptr);
  if (rc != SQLITE_OK || raw_stmt == nullptr) {
    std::cerr << "error: prepare failed (" << rc << "): " << sqlite3_errmsg(db) << "\nSQL: " << sql
              << '\n';
    return nullptr;
  }
  return StmtHandle{raw_stmt};
}

bool StepToCompletion(sqlite3* db, sqlite3_stmt* stmt, WorkloadStats& stats) {
  ++stats.statements;
  const int col_count = sqlite3_column_count(stmt);
  for (;;) {
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
      ++stats.rows;
      for (int col = 0; col < col_count; ++col) {
        const int type = sqlite3_column_type(stmt, col);
        if (type == SQLITE_INTEGER) {
          static_cast<void>(sqlite3_column_int64(stmt, col));
        } else if (type == SQLITE_FLOAT) {
          static_cast<void>(sqlite3_column_double(stmt, col));
        } else if (type == SQLITE_TEXT) {
          static_cast<void>(sqlite3_column_text(stmt, col));
        }
      }
      continue;
    }
    if (rc == SQLITE_DONE) {
      return true;
    }
    std::cerr << "error: step failed (" << rc << "): " << sqlite3_errmsg(db) << '\n';
    return false;
  }
}

bool ResetStatement(sqlite3* db, sqlite3_stmt* stmt) {
  const int rc = sqlite3_reset(stmt);
  if (rc != SQLITE_OK) {
    std::cerr << "error: sqlite3_reset failed (" << rc << "): " << sqlite3_errmsg(db) << '\n';
    return false;
  }
  return true;
}

bool BindInt64(sqlite3* db, sqlite3_stmt* stmt, int param_index, std::int64_t value) {
  const int rc = sqlite3_bind_int64(stmt, param_index, value);
  if (rc != SQLITE_OK) {
    std::cerr << "error: sqlite3_bind_int64 failed (" << rc << "): " << sqlite3_errmsg(db) << '\n';
    return false;
  }
  return true;
}

bool BindStaticText(sqlite3* db, sqlite3_stmt* stmt, int param_index, std::string_view value) {
  if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    std::cerr << "error: text bind exceeds int length limit\n";
    return false;
  }
  const int rc = sqlite3_bind_text(stmt, param_index, value.data(), static_cast<int>(value.size()),
                                   SQLITE_STATIC);
  if (rc != SQLITE_OK) {
    std::cerr << "error: sqlite3_bind_text failed (" << rc << "): " << sqlite3_errmsg(db) << '\n';
    return false;
  }
  return true;
}

bool ExecuteAdHoc(sqlite3* db, std::string_view sql, WorkloadStats& stats) {
  const StmtHandle stmt = PrepareStatement(db, sql);
  if (!stmt) {
    return false;
  }
  return StepToCompletion(db, stmt.get(), stats);
}

bool PopulateSchemaAndData(sqlite3* db, const WorkloadConfig& config, WorkloadStats& stats) {
  if (!config.in_memory) {
    if (!ExecuteAdHoc(db, "PRAGMA journal_mode=WAL", stats) ||
        !ExecuteAdHoc(db, "PRAGMA synchronous=NORMAL", stats)) {
      return false;
    }
  }
  if (!ExecuteAdHoc(db, "PRAGMA cache_size=-4000", stats)) {
    return false;
  }

  constexpr std::array<std::string_view, 13> kSchemaStatements = {{
      std::string_view{"CREATE TABLE accounts ("
                       "  aid INTEGER PRIMARY KEY,"
                       "  name TEXT NOT NULL,"
                       "  balance INTEGER NOT NULL,"
                       "  region INTEGER NOT NULL,"
                       "  attrs TEXT NOT NULL"
                       ")"},
      std::string_view{"CREATE TABLE items ("
                       "  iid INTEGER PRIMARY KEY,"
                       "  title TEXT NOT NULL,"
                       "  unit_cost INTEGER NOT NULL,"
                       "  category INTEGER NOT NULL"
                       ")"},
      std::string_view{"CREATE TABLE ledger ("
                       "  lid INTEGER PRIMARY KEY,"
                       "  aid INTEGER NOT NULL,"
                       "  iid INTEGER NOT NULL,"
                       "  qty INTEGER NOT NULL,"
                       "  ts INTEGER NOT NULL"
                       ")"},
      std::string_view{"CREATE TABLE hierarchy ("
                       "  nid INTEGER PRIMARY KEY,"
                       "  parent_id INTEGER NOT NULL,"
                       "  weight INTEGER NOT NULL"
                       ")"},
      std::string_view{"CREATE TABLE kv_store ("
                       "  k TEXT PRIMARY KEY,"
                       "  grp INTEGER NOT NULL,"
                       "  val INTEGER NOT NULL,"
                       "  note TEXT NOT NULL"
                       ") WITHOUT ROWID"},
      std::string_view{"CREATE TABLE jsonb_docs ("
                       "  id INTEGER PRIMARY KEY,"
                       "  doc BLOB NOT NULL"
                       ")"},
      "CREATE VIRTUAL TABLE docs_fts USING fts5(title, body)",
      "CREATE INDEX idx_ledger_aid_ts ON ledger(aid, ts)",
      "CREATE INDEX idx_accounts_region ON accounts(region)",
      "CREATE INDEX idx_accounts_lower_name ON accounts(lower(name))",
      "CREATE INDEX idx_accounts_high_bal ON accounts(region, balance) WHERE balance >= 500",
      "CREATE INDEX idx_hierarchy_parent ON hierarchy(parent_id)",
      "CREATE INDEX idx_kv_grp_val ON kv_store(grp, val)",
  }};

  for (const std::string_view sql : kSchemaStatements) {
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }
  }

  std::string acct_name;
  std::string attrs;
  std::string item_title;
  std::string kv_key;
  std::string jsonb_src;
  attrs.reserve(40);
  jsonb_src.reserve(96);

  const StmtHandle ins_account =
      PrepareStatement(db, "INSERT INTO accounts VALUES(?1, ?2, ?3, ?4, ?5)");
  const StmtHandle ins_item = PrepareStatement(db, "INSERT INTO items VALUES(?1, ?2, ?3, ?4)");
  const StmtHandle ins_ledger =
      PrepareStatement(db, "INSERT INTO ledger VALUES(?1, ?2, ?3, ?4, ?5)");
  const StmtHandle ins_hierarchy = PrepareStatement(db, "INSERT INTO hierarchy VALUES(?1, ?2, ?3)");
  const StmtHandle ins_kv = PrepareStatement(db, "INSERT INTO kv_store VALUES(?1, ?2, ?3, ?4)");
  const StmtHandle ins_jsonb = PrepareStatement(db, "INSERT INTO jsonb_docs VALUES(?1, jsonb(?2))");
  if (!ins_account || !ins_item || !ins_ledger || !ins_hierarchy || !ins_kv || !ins_jsonb) {
    return false;
  }

  if (!ExecuteAdHoc(db, "BEGIN", stats)) {
    return false;
  }
  for (int i = 1; i <= config.row_count; ++i) {
    acct_name.assign((i % 2 == 0) ? "Acct_" : "acct_");
    acct_name += std::to_string(i);
    attrs.assign(R"({"tier":)");
    attrs += std::to_string(i % 5);
    attrs += R"(,"tag":"v)";
    attrs += std::to_string(i % 10);
    attrs += R"("})";
    if (!ResetStatement(db, ins_account.get()) || !BindInt64(db, ins_account.get(), 1, i) ||
        !BindStaticText(db, ins_account.get(), 2, acct_name) ||
        !BindInt64(db, ins_account.get(), 3, (i * 37) % 1000) ||
        !BindInt64(db, ins_account.get(), 4, i % 25) ||
        !BindStaticText(db, ins_account.get(), 5, attrs) ||
        !StepToCompletion(db, ins_account.get(), stats)) {
      return false;
    }

    item_title.assign("item_");
    item_title += std::to_string(i);
    if (!ResetStatement(db, ins_item.get()) || !BindInt64(db, ins_item.get(), 1, i) ||
        !BindStaticText(db, ins_item.get(), 2, item_title) ||
        !BindInt64(db, ins_item.get(), 3, 10 + ((i * 13) % 500)) ||
        !BindInt64(db, ins_item.get(), 4, i % 15) || !StepToCompletion(db, ins_item.get(), stats)) {
      return false;
    }

    if (!ResetStatement(db, ins_hierarchy.get()) || !BindInt64(db, ins_hierarchy.get(), 1, i) ||
        !BindInt64(db, ins_hierarchy.get(), 2, i == 1 ? 0 : (i / 3)) ||
        !BindInt64(db, ins_hierarchy.get(), 3, i % 100) ||
        !StepToCompletion(db, ins_hierarchy.get(), stats)) {
      return false;
    }

    kv_key.assign("key_");
    kv_key += std::to_string(i);
    if (!ResetStatement(db, ins_kv.get()) || !BindStaticText(db, ins_kv.get(), 1, kv_key) ||
        !BindInt64(db, ins_kv.get(), 2, i % 20) ||
        !BindInt64(db, ins_kv.get(), 3, (i * 17) % 500) ||
        !BindStaticText(db, ins_kv.get(), 4, item_title) ||
        !StepToCompletion(db, ins_kv.get(), stats)) {
      return false;
    }

    jsonb_src.assign(R"({"tier":)");
    jsonb_src += std::to_string(i % 5);
    jsonb_src += R"(,"tag":"v)";
    jsonb_src += std::to_string(i % 10);
    jsonb_src += R"(","nested":{"score":)";
    jsonb_src += std::to_string((i * 29) % 1000);
    jsonb_src += R"(},"items":[1,2,)";
    jsonb_src += std::to_string(i % 7);
    jsonb_src += "]}";
    if (!ResetStatement(db, ins_jsonb.get()) || !BindInt64(db, ins_jsonb.get(), 1, i) ||
        !BindStaticText(db, ins_jsonb.get(), 2, jsonb_src) ||
        !StepToCompletion(db, ins_jsonb.get(), stats)) {
      return false;
    }

    for (int k = 0; k < 3; ++k) {
      const int lid = ((i - 1) * 3) + k + 1;
      const int iid = ((i + (k * 7)) % config.row_count) + 1;
      if (!ResetStatement(db, ins_ledger.get()) || !BindInt64(db, ins_ledger.get(), 1, lid) ||
          !BindInt64(db, ins_ledger.get(), 2, i) || !BindInt64(db, ins_ledger.get(), 3, iid) ||
          !BindInt64(db, ins_ledger.get(), 4, k + 1) ||
          !BindInt64(db, ins_ledger.get(), 5, 10000 + lid) ||
          !StepToCompletion(db, ins_ledger.get(), stats)) {
        return false;
      }
    }
  }
  static_cast<void>(sqlite3_clear_bindings(ins_account.get()));
  static_cast<void>(sqlite3_clear_bindings(ins_item.get()));
  static_cast<void>(sqlite3_clear_bindings(ins_kv.get()));
  static_cast<void>(sqlite3_clear_bindings(ins_jsonb.get()));

  // Populate FTS5 in one bulk INSERT ... SELECT so PGO counts stay balanced across subsystems.
  const int fts_rows = std::min(config.row_count, 500);
  const std::string fts_bulk_sql =
      "INSERT INTO docs_fts(title, body) "
      "SELECT title, CASE (iid % 8) "
      "WHEN 0 THEN 'storage engine btree page cache wal journal query planner optimizer' "
      "WHEN 1 THEN 'query planner optimizer index seek covering scan virtual machine bytecode' "
      "WHEN 2 THEN 'virtual machine bytecode register fast dispatch performance benchmark' "
      "WHEN 3 THEN 'performance benchmark sorting radix merge spill fulltext search bm25' "
      "WHEN 4 THEN 'fulltext search tokenizer bm25 rank highlight snippet transaction mvcc' "
      "WHEN 5 THEN 'transaction concurrency snapshot mvcc checkpoint json binary codec' "
      "WHEN 6 THEN 'json binary codec extract nested array object relational join hash group' "
      "ELSE 'relational join aggregate hash group window frame storage engine btree' END "
      "FROM items WHERE iid <= " +
      std::to_string(fts_rows);
  if (!ExecuteAdHoc(db, fts_bulk_sql, stats)) {
    return false;
  }

  return ExecuteAdHoc(db, "COMMIT", stats) && ExecuteAdHoc(db, "ANALYZE", stats);
}

bool RunOltpAndPrepareWorkload(sqlite3* db, const WorkloadConfig& config, WorkloadStats& stats) {
  // 1. Ad-hoc SQL compilation & execution (exercises full parser/binder/optimizer/
  //    lowering/bytecode/VM pipeline across PK lookup, index range, joins, CTEs).
  for (int i = 1; i <= config.oltp_iterations; ++i) {
    const int aid = (i % config.row_count) + 1;
    const std::string aid_str = std::to_string(aid);

    if (!ExecuteAdHoc(db, "SELECT name, balance FROM accounts WHERE aid = " + aid_str, stats)) {
      return false;
    }
    if (!ExecuteAdHoc(
            db,
            "SELECT lid, qty, ts FROM ledger WHERE aid = " + aid_str + " ORDER BY ts DESC LIMIT 10",
            stats)) {
      return false;
    }
    if (!ExecuteAdHoc(db,
                      "SELECT l.lid, a.name, i.title, l.qty * i.unit_cost "
                      "FROM ledger l "
                      "JOIN accounts a ON a.aid = l.aid "
                      "JOIN items i ON i.iid = l.iid "
                      "WHERE l.aid = " +
                          aid_str + " ORDER BY l.ts DESC LIMIT 5",
                      stats)) {
      return false;
    }
    if (!ExecuteAdHoc(db,
                      "WITH sub AS (SELECT aid, qty FROM ledger WHERE aid = " + aid_str +
                          ") "
                          "SELECT aid, SUM(qty), COUNT(*) FROM sub "
                          "GROUP BY aid HAVING COUNT(*) > 0",
                      stats)) {
      return false;
    }
    if (!ExecuteAdHoc(db,
                      "SELECT a.region, COUNT(*), SUM(l.qty) "
                      "FROM accounts a JOIN ledger l ON l.aid = a.aid "
                      "WHERE a.aid >= " +
                          aid_str + " AND a.aid <= " + std::to_string(aid + 5) +
                          " AND l.ts > 10000 GROUP BY a.region ORDER BY a.region",
                      stats)) {
      return false;
    }
  }

  // 2. Bound prepared-statement reuse (exercises VM dispatch, B-tree seek, bind,
  //    expression indexes, partial indexes, and WITHOUT ROWID lookups).
  std::string lower_acct;
  std::string kv_key;
  const StmtHandle pk_lookup =
      PrepareStatement(db, "SELECT name, balance, region FROM accounts WHERE aid = ?1");
  const StmtHandle join_lookup =
      PrepareStatement(db,
                       "SELECT l.lid, a.name, i.title, l.qty * i.unit_cost "
                       "FROM ledger l "
                       "JOIN accounts a ON a.aid = l.aid "
                       "JOIN items i ON i.iid = l.iid "
                       "WHERE l.aid = ?1 ORDER BY l.ts DESC LIMIT 5");
  const StmtHandle expr_idx_lookup =
      PrepareStatement(db, "SELECT aid, balance FROM accounts WHERE lower(name) = ?1");
  const StmtHandle partial_idx_agg = PrepareStatement(
      db, "SELECT COUNT(*), SUM(balance) FROM accounts WHERE balance >= 500 AND region = ?1");
  const StmtHandle wr_pk_lookup =
      PrepareStatement(db, "SELECT val, note FROM kv_store WHERE k = ?1");
  const StmtHandle wr_range_lookup = PrepareStatement(
      db, "SELECT k, val FROM kv_store WHERE grp = ?1 AND val >= ?2 ORDER BY val LIMIT 10");
  if (!pk_lookup || !join_lookup || !expr_idx_lookup || !partial_idx_agg || !wr_pk_lookup ||
      !wr_range_lookup) {
    return false;
  }

  for (int i = 1; i <= config.oltp_iterations * 2; ++i) {
    const int aid = (i % config.row_count) + 1;
    lower_acct.assign("acct_");
    lower_acct += std::to_string(aid);
    kv_key.assign("key_");
    kv_key += std::to_string(aid);
    if (!ResetStatement(db, pk_lookup.get()) || !BindInt64(db, pk_lookup.get(), 1, aid) ||
        !StepToCompletion(db, pk_lookup.get(), stats) || !ResetStatement(db, join_lookup.get()) ||
        !BindInt64(db, join_lookup.get(), 1, aid) ||
        !StepToCompletion(db, join_lookup.get(), stats) ||
        !ResetStatement(db, expr_idx_lookup.get()) ||
        !BindStaticText(db, expr_idx_lookup.get(), 1, lower_acct) ||
        !StepToCompletion(db, expr_idx_lookup.get(), stats) ||
        !ResetStatement(db, partial_idx_agg.get()) ||
        !BindInt64(db, partial_idx_agg.get(), 1, aid % 25) ||
        !StepToCompletion(db, partial_idx_agg.get(), stats) ||
        !ResetStatement(db, wr_pk_lookup.get()) ||
        !BindStaticText(db, wr_pk_lookup.get(), 1, kv_key) ||
        !StepToCompletion(db, wr_pk_lookup.get(), stats) ||
        !ResetStatement(db, wr_range_lookup.get()) ||
        !BindInt64(db, wr_range_lookup.get(), 1, aid % 20) ||
        !BindInt64(db, wr_range_lookup.get(), 2, (aid * 7) % 400) ||
        !StepToCompletion(db, wr_range_lookup.get(), stats)) {
      return false;
    }
  }
  static_cast<void>(sqlite3_clear_bindings(expr_idx_lookup.get()));
  static_cast<void>(sqlite3_clear_bindings(wr_pk_lookup.get()));
  return true;
}

bool RunAnalyticalWorkload(sqlite3* db, const WorkloadConfig& config, WorkloadStats& stats) {
  constexpr std::array<std::string_view, 22> kAnalyticalQueries = {{
      // Sorting, Top-N, collated NOCASE / TEXT BINARY ordering, DISTINCT, set operations.
      "SELECT aid, balance, name FROM accounts ORDER BY balance DESC, name ASC",
      "SELECT aid, name, balance FROM accounts ORDER BY name COLLATE NOCASE ASC, balance DESC",
      "SELECT aid, name, balance FROM accounts ORDER BY name COLLATE NOCASE DESC LIMIT 50",
      "SELECT aid, name, balance FROM accounts ORDER BY name ASC, aid ASC",
      "SELECT aid, balance FROM accounts ORDER BY balance DESC LIMIT 50",
      "SELECT name, COUNT(*), SUM(balance) FROM accounts GROUP BY name",
      "SELECT name COLLATE NOCASE, COUNT(*) FROM accounts GROUP BY name COLLATE NOCASE",
      "SELECT DISTINCT region, balance % 50 FROM accounts",
      "SELECT DISTINCT name COLLATE NOCASE FROM accounts",
      "SELECT balance % 500 FROM accounts EXCEPT SELECT unit_cost % 500 FROM items",
      std::string_view{"SELECT aid FROM accounts WHERE region = 1 "
                       "UNION ALL "
                       "SELECT aid FROM accounts WHERE region = 2"},
      // Window functions (ranking, partition sort, sliding frames).
      std::string_view{
          "SELECT aid, region, ROW_NUMBER() OVER (PARTITION BY region ORDER BY balance DESC) "
          "FROM accounts"},
      std::string_view{"SELECT aid, region, SUM(balance) OVER ("
                       "  PARTITION BY region ORDER BY aid ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING"
                       ") FROM accounts"},
      std::string_view{"SELECT aid, RANK() OVER (PARTITION BY region ORDER BY balance DESC), "
                       "SUM(balance) OVER (ORDER BY aid) FROM accounts"},
      // Scalar expressions, CASE, LIKE, JSON1, aggregates.
      std::string_view{
          "SELECT CASE WHEN balance > 500 THEN balance * 2 ELSE COALESCE(balance, 0) + 10 END "
          "FROM accounts WHERE name LIKE 'acct_1%'"},
      std::string_view{"SELECT COUNT(*), MIN(balance), MAX(balance), AVG(balance) "
                       "FROM accounts WHERE name LIKE '%5%'"},
      std::string_view{"SELECT json_extract(attrs, '$.tier'), COUNT(*) "
                       "FROM accounts GROUP BY json_extract(attrs, '$.tier')"},
      // Subqueries, LEFT JOIN, hash join, recursive CTE.
      std::string_view{"SELECT a.aid, (SELECT SUM(l.qty) FROM ledger l WHERE l.aid = a.aid) "
                       "FROM accounts a WHERE a.aid <= 200"},
      std::string_view{"SELECT a.aid FROM accounts a "
                       "WHERE a.aid IN (SELECT l.aid FROM ledger l WHERE l.qty >= 2)"},
      std::string_view{"SELECT a.aid, l.lid FROM accounts a "
                       "LEFT JOIN ledger l ON l.aid = a.aid WHERE a.aid <= 300"},
      std::string_view{"SELECT a.region, i.category, COUNT(*) "
                       "FROM accounts a JOIN items i ON a.region = i.category "
                       "WHERE a.aid <= 250 AND i.iid <= 250 GROUP BY a.region, i.category"},
      std::string_view{"WITH RECURSIVE tree(nid, depth) AS ("
                       "  SELECT nid, 0 FROM hierarchy WHERE nid = 1 "
                       "  UNION ALL "
                       "  SELECT h.nid, tree.depth + 1 FROM hierarchy h "
                       "  JOIN tree ON h.parent_id = tree.nid WHERE tree.depth < 6"
                       ") SELECT COUNT(*), MAX(depth) FROM tree"},
  }};

  for (int round = 0; round < config.analytical_repeats; ++round) {
    for (const std::string_view sql : kAnalyticalQueries) {
      if (!ExecuteAdHoc(db, sql, stats)) {
        return false;
      }
    }
  }
  return true;
}

bool RunExtendedSubsystemsWorkload(sqlite3* db, const WorkloadConfig& config,
                                   WorkloadStats& stats) {
  // 1. Binary JSONB extraction, nesting, array length, type, and mutation.
  const StmtHandle jsonb_lookup = PrepareStatement(
      db,
      "SELECT jsonb_extract(doc, '$.tier'), jsonb_extract(doc, '$.nested.score'), "
      "json_type(doc, '$.tag'), json_array_length(doc, '$.items'), doc ->> '$.tag' "
      "FROM jsonb_docs WHERE id = ?1");
  if (!jsonb_lookup) {
    return false;
  }
  for (int i = 1; i <= config.oltp_iterations * 2; ++i) {
    const int id = (i % config.row_count) + 1;
    if (!ResetStatement(db, jsonb_lookup.get()) || !BindInt64(db, jsonb_lookup.get(), 1, id) ||
        !StepToCompletion(db, jsonb_lookup.get(), stats)) {
      return false;
    }
  }
  constexpr std::array<std::string_view, 2> kJsonbQueries = {{
      "SELECT jsonb_extract(doc, '$.tier'), COUNT(*), SUM(jsonb_extract(doc, '$.nested.score')) "
      "FROM jsonb_docs GROUP BY jsonb_extract(doc, '$.tier')",
      "SELECT jsonb_extract(jsonb_set(doc, '$.tier', 9), '$.tier') "
      "FROM jsonb_docs WHERE id <= 200",
  }};
  for (int round = 0; round < config.analytical_repeats; ++round) {
    for (const std::string_view sql : kJsonbQueries) {
      if (!ExecuteAdHoc(db, sql, stats)) {
        return false;
      }
    }
  }

  // 2. FTS5 full-text MATCH, bm25(), rank ordering, phrases, prefix, highlight, snippet.
  const StmtHandle fts_bm25 =
      PrepareStatement(db,
                       "SELECT rowid, bm25(docs_fts) FROM docs_fts WHERE docs_fts MATCH ?1 "
                       "ORDER BY bm25(docs_fts) LIMIT 20");
  const StmtHandle fts_rank = PrepareStatement(
      db,
      "SELECT title, bm25(docs_fts) FROM docs_fts WHERE docs_fts MATCH ?1 ORDER BY rank LIMIT 10");
  const StmtHandle fts_hl = PrepareStatement(
      db,
      "SELECT highlight(docs_fts, 1, '[', ']'), snippet(docs_fts, 1, '<', '>', '...', 6) "
      "FROM docs_fts WHERE docs_fts MATCH ?1 LIMIT 5");
  if (!fts_bm25 || !fts_rank || !fts_hl) {
    return false;
  }
  constexpr std::array<std::string_view, 7> kFtsQueries = {{
      "storage",
      "storage engine",
      "btree OR page",
      "\"query planner\"",
      "perf*",
      "bm25 rank",
      "json binary extract",
  }};
  const int fts_loops = config.oltp_iterations;
  for (int i = 0; i < fts_loops; ++i) {
    const std::string_view query = kFtsQueries[static_cast<std::size_t>(i) % kFtsQueries.size()];
    if (!ResetStatement(db, fts_bm25.get()) || !BindStaticText(db, fts_bm25.get(), 1, query) ||
        !StepToCompletion(db, fts_bm25.get(), stats)) {
      return false;
    }
    if ((i % 2) == 0 &&
        (!ResetStatement(db, fts_rank.get()) || !BindStaticText(db, fts_rank.get(), 1, query) ||
         !StepToCompletion(db, fts_rank.get(), stats))) {
      return false;
    }
    if ((i % 4) == 0 &&
        (!ResetStatement(db, fts_hl.get()) || !BindStaticText(db, fts_hl.get(), 1, query) ||
         !StepToCompletion(db, fts_hl.get(), stats))) {
      return false;
    }
  }
  static_cast<void>(sqlite3_clear_bindings(fts_bm25.get()));
  static_cast<void>(sqlite3_clear_bindings(fts_rank.get()));
  static_cast<void>(sqlite3_clear_bindings(fts_hl.get()));
  return true;
}

bool RunDmlWorkload(sqlite3* db, const WorkloadConfig& config, WorkloadStats& stats) {
  const int base_id = config.row_count + 1000;
  if (!ExecuteAdHoc(db, "BEGIN", stats)) {
    return false;
  }
  std::string sql;
  sql.reserve(160);
  for (int offset = 1; offset <= config.dml_rows; ++offset) {
    const std::string id_str = std::to_string(base_id + offset);

    sql.assign("INSERT INTO accounts VALUES(");
    sql += id_str;
    sql += ", 'tmp_";
    sql += id_str;
    sql += R"(', 100, 1, '{"tier":0}'))";
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }

    sql.assign("UPDATE accounts SET balance = balance + 5, region = 2 WHERE aid = ");
    sql += id_str;
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }

    sql.assign("INSERT INTO accounts VALUES(");
    sql += id_str;
    sql += ", 'up_";
    sql += id_str;
    sql += R"(', 200, 3, '{"tier":1}') ON CONFLICT(aid) DO UPDATE SET balance = excluded.balance)";
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }

    sql.assign("DELETE FROM accounts WHERE aid = ");
    sql += id_str;
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }

    sql.assign("INSERT INTO kv_store VALUES('tmp_");
    sql += id_str;
    sql += "', 1, 100, 'n')";
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }

    sql.assign("INSERT INTO kv_store VALUES('tmp_");
    sql += id_str;
    sql += "', 1, 100, 'n') ON CONFLICT(k) DO UPDATE SET val = excluded.val + 1";
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }

    sql.assign("DELETE FROM kv_store WHERE k = 'tmp_");
    sql += id_str;
    sql += '\'';
    if (!ExecuteAdHoc(db, sql, stats)) {
      return false;
    }
  }
  if (!ExecuteAdHoc(db, "COMMIT", stats)) {
    return false;
  }
  if (!config.in_memory) {
    if (!ExecuteAdHoc(db, "PRAGMA wal_checkpoint(PASSIVE)", stats)) {
      return false;
    }
  }
  return true;
}

int RunTrainer(std::span<char* const> args) {
  const auto parsed = ParseArguments(args);
  if (!parsed.has_value()) {
    PrintUsage();
    return 2;
  }
  if (parsed->show_help) {
    PrintUsage();
    return 0;
  }

  const bool in_memory = parsed->database_path == ":memory:";
  std::filesystem::path db_fs_path;
  std::string db_utf8_path;
  CleanupGuard cleanup;

  if (in_memory) {
    db_utf8_path = ":memory:";
  } else {
    db_fs_path = parsed->database_path.empty() ? MakeDefaultTempPath()
                                               : std::filesystem::path{parsed->database_path};
    cleanup.files = MakeDatabaseFiles(db_fs_path);
    cleanup.active = !parsed->keep_database;
    RemoveDatabaseFiles(cleanup.files);
    db_utf8_path = PathToUtf8(db_fs_path);
  }

  constexpr int kOpenFlags = static_cast<int>(static_cast<unsigned>(SQLITE_OPEN_READWRITE) |
                                              static_cast<unsigned>(SQLITE_OPEN_CREATE));
  sqlite3* raw_db = nullptr;
  const int open_rc = sqlite3_open_v2(db_utf8_path.c_str(), &raw_db, kOpenFlags, nullptr);
  const DbHandle db{raw_db};
  if (open_rc != SQLITE_OK || !db) {
    std::cerr << "error: sqlite3_open_v2('" << db_utf8_path << "') failed (" << open_rc << ")\n";
    return 1;
  }

  const WorkloadConfig config{
      .row_count = parsed->scale * 15,
      .oltp_iterations = parsed->scale * 4,
      .analytical_repeats = (parsed->scale >= 50) ? 4 : 1,
      .dml_rows = parsed->scale * 3,
      .in_memory = in_memory,
  };

  WorkloadStats stats;
  if (!PopulateSchemaAndData(db.get(), config, stats) ||
      !RunOltpAndPrepareWorkload(db.get(), config, stats) ||
      !RunAnalyticalWorkload(db.get(), config, stats) ||
      !RunExtendedSubsystemsWorkload(db.get(), config, stats) ||
      !RunDmlWorkload(db.get(), config, stats)) {
    return 1;
  }

  std::cout << "PGO training complete: scale=" << parsed->scale
            << " statements=" << stats.statements << " rows=" << stats.rows << '\n';
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::size_t arg_count = argc > 0 ? static_cast<std::size_t>(argc) : std::size_t{0};
    return RunTrainer(std::span<char* const>{argv, arg_count});
  } catch (const std::exception& ex) {
    std::fputs("error: unhandled exception: ", stderr);
    std::fputs(ex.what(), stderr);
    std::fputc('\n', stderr);
    return 1;
  } catch (...) {
    std::fputs("error: unhandled non-standard exception\n", stderr);
    return 1;
  }
}
