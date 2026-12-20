#include "tests/compatibility/write_session_sqlite_compatibility_support.hpp"

namespace modern_sqlite::write_compat_support {

void VerifyWindowFunctionsDifferential(const std::filesystem::path& path) {
  {
    const Database sqlite{path, kCreateFlags};
    ExecuteSqlite(sqlite.get(), "CREATE TABLE w(id INTEGER PRIMARY KEY, grp TEXT, k, v, tag TEXT)");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(1, 'a', NULL, 10, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(2, 'a', NULL, 20, 'q')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(3, 'a', 1, 30, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(4, 'a', 2, NULL, 'q')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(5, 'a', 2, 50, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(6, 'a', 5, 60, 'r')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(7, 'a', 'text', 70, 'p')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(8, 'b', 10, 100, 'x')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(9, 'b', 10, 200, 'y')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(10, 'b', 15, 300, 'x')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(11, NULL, 1, 5, 'z')");
    ExecuteSqlite(sqlite.get(), "INSERT INTO w VALUES(12, NULL, 2, 15, 'z')");
    ExecuteSqlite(sqlite.get(), "CREATE TABLE empty_w(id INTEGER PRIMARY KEY, x INT)");
  }

  const Database sqlite{path, kReadOnlyFlags};
  modern_sqlite::WriteSession modern = TakeValue(modern_sqlite::WriteSession::Open(path.string()));

  const auto run_sqlite = [&](std::string_view sql) -> std::optional<std::vector<std::string>> {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()), &stmt,
                           nullptr) != SQLITE_OK) {
      return std::nullopt;
    }
    std::vector<std::string> rows;
    while (true) {
      const int rc = sqlite3_step(stmt);
      if (rc == SQLITE_ROW) {
        const int cols = sqlite3_column_count(stmt);
        std::string line;
        for (int c = 0; c < cols; ++c) {
          if (c > 0) {
            line.push_back('|');
          }
          line.append(FormatSqliteCell(stmt, c));
        }
        rows.push_back(std::move(line));
      } else if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return rows;
      } else {
        sqlite3_finalize(stmt);
        return std::nullopt;
      }
    }
  };

  const auto run_modern = [&](std::string_view sql) -> std::optional<std::vector<std::string>> {
    auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
    if (!prepared.has_value() || !prepared->statement.has_value()) {
      return std::nullopt;
    }
    std::vector<std::string> rows;
    while (true) {
      auto step = prepared->statement->Step();
      if (!step.has_value()) {
        const auto ignored_fin = prepared->statement->Finalize();
        static_cast<void>(ignored_fin);
        return std::nullopt;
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
      rows.push_back(std::move(line));
    }
    if (!prepared->statement->Finalize().has_value()) {
      return std::nullopt;
    }
    return rows;
  };

  const std::array<std::string_view, 86> queries{
      // Ranking & distribution functions
      "SELECT id, ROW_NUMBER() OVER w, RANK() OVER w, DENSE_RANK() OVER w, "
      "ROUND(PERCENT_RANK() OVER w, 6), ROUND(CUME_DIST() OVER w, 6), NTILE(3) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY k, id) ORDER BY id",
      "SELECT id, RANK() OVER (PARTITION BY grp ORDER BY k), "
      "DENSE_RANK() OVER (PARTITION BY grp ORDER BY k), "
      "ROUND(PERCENT_RANK() OVER (PARTITION BY grp ORDER BY k), 6), "
      "ROUND(CUME_DIST() OVER (PARTITION BY grp ORDER BY k), 6) FROM w ORDER BY id",
      "SELECT id, NTILE(1) OVER (ORDER BY id), NTILE(5) OVER (ORDER BY id), "
      "NTILE(20) OVER (ORDER BY id), NTILE(2.9) OVER (ORDER BY id) FROM w ORDER BY id",
      // LAG / LEAD / FIRST_VALUE / LAST_VALUE / NTH_VALUE
      "SELECT id, LAG(v) OVER w, LAG(v, 2, -1) OVER w, LAG(v, 0, -1) OVER w, "
      "LAG(v, -1, -1) OVER w, LAG(v, 1.5, -1) OVER w, LAG(v, 1.0, -1) OVER w, "
      "LAG(v, 'nope', -1) OVER w, LAG(v, NULL, -1) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY id) ORDER BY id",
      "SELECT id, LEAD(v) OVER w, LEAD(v, 2, -1) OVER w, LEAD(v, -1, -1) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY id) ORDER BY id",
      "SELECT id, FIRST_VALUE(v) OVER w, LAST_VALUE(v) OVER w, NTH_VALUE(v, 2) OVER w, "
      "NTH_VALUE(v, 1.0) OVER w FROM w "
      "WINDOW w AS (PARTITION BY grp ORDER BY id ROWS BETWEEN 1 PRECEDING AND 2 FOLLOWING) "
      "ORDER BY id",
      "SELECT id, FIRST_VALUE(v) OVER w, LAST_VALUE(v) OVER w, NTH_VALUE(v, 2) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
      "UNBOUNDED FOLLOWING EXCLUDE CURRENT ROW) ORDER BY id",
      "SELECT id, NTH_VALUE(v, 1) OVER w FROM w "
      "WINDOW w AS (PARTITION BY grp ORDER BY k GROUPS BETWEEN CURRENT ROW AND CURRENT ROW EXCLUDE "
      "GROUP) "
      "ORDER BY id",
      // All aggregate window functions + FILTER
      "SELECT id, COUNT(*) OVER w, COUNT(v) OVER w, SUM(v) OVER w, TOTAL(v) OVER w, "
      "AVG(v) OVER w, MIN(v) OVER w, MAX(v) OVER w, GROUP_CONCAT(tag) OVER w, "
      "STRING_AGG(tag, ':') OVER w FROM w WINDOW w AS (PARTITION BY grp ORDER BY id) ORDER BY id",
      "SELECT id, SUM(v) FILTER (WHERE tag = 'p') OVER w, "
      "COUNT(*) FILTER (WHERE v IS NOT NULL) OVER w, "
      "GROUP_CONCAT(tag, '-') FILTER (WHERE v >= 20) OVER w "
      "FROM w WINDOW w AS (PARTITION BY grp ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING) "
      "ORDER BY id",
      // ROWS / GROUPS / RANGE bounds & single-bound shorthand
      "SELECT id, SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS UNBOUNDED PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS 2 PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS CURRENT ROW) FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS BETWEEN 2 PRECEDING AND 1 "
      "PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS BETWEEN 1 FOLLOWING AND 3 FOLLOWING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k ROWS BETWEEN 2 FOLLOWING AND UNBOUNDED FOLLOWING) "
      "FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (PARTITION BY grp ORDER BY k GROUPS BETWEEN 1 PRECEDING AND 1 "
      "FOLLOWING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k GROUPS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
      "SUM(v) OVER (PARTITION BY grp ORDER BY k GROUPS BETWEEN 1 FOLLOWING AND 2 FOLLOWING) "
      "FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (ORDER BY k ASC NULLS FIRST RANGE BETWEEN 3 PRECEDING AND 3 "
      "FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS LAST RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k ASC NULLS LAST RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 3 PRECEDING AND 3 FOLLOWING) "
      "FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (ORDER BY k ASC RANGE BETWEEN 1 FOLLOWING AND 5 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC RANGE BETWEEN 1 FOLLOWING AND 5 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k ASC RANGE BETWEEN 5 PRECEDING AND 1 PRECEDING), "
      "SUM(v) OVER (ORDER BY k DESC RANGE BETWEEN 5 PRECEDING AND 1 PRECEDING), "
      "SUM(v) OVER (ORDER BY k ASC RANGE BETWEEN 1.5 PRECEDING AND 1.5 FOLLOWING) "
      "FROM w ORDER BY id",
      // All 4 EXCLUDE modes with ROWS / GROUPS / RANGE
      "SELECT id, "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE NO "
      "OTHERS), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE CURRENT "
      "ROW), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE GROUP), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE TIES) "
      "FROM w ORDER BY id",
      // Default frame without ORDER BY vs with ORDER BY, and OVER (ORDER BY 1) constant
      "SELECT id, SUM(v) OVER (PARTITION BY grp), SUM(v) OVER (), "
      "COUNT(*) OVER (ORDER BY 1), RANK() OVER (ORDER BY 1) FROM w ORDER BY id",
      // Multiple distinct OVER specs + expressions + CASE + COALESCE
      "SELECT id, "
      "COALESCE(SUM(v) OVER (PARTITION BY grp ORDER BY id), 0) - "
      "COALESCE(SUM(v) OVER (PARTITION BY tag ORDER BY id DESC), 0), "
      "CASE WHEN ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v DESC NULLS LAST, id) = 1 "
      "THEN 'top' ELSE 'rest' END FROM w ORDER BY id",
      // Named WINDOW chaining & shadowing
      "SELECT id, SUM(v) OVER w2, SUM(v) OVER (w2 ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) "
      "FROM w WINDOW w1 AS (PARTITION BY grp), w2 AS (w1 ORDER BY id) ORDER BY id",
      "SELECT id, SUM(v) OVER w FROM w WINDOW w AS (ORDER BY id ASC), w AS (ORDER BY id DESC) "
      "ORDER BY id",
      // GROUP BY + HAVING + aggregates inside windows
      "SELECT grp, COUNT(*), SUM(v), SUM(SUM(v)) OVER (ORDER BY grp NULLS FIRST), "
      "RANK() OVER (ORDER BY SUM(v) DESC NULLS LAST) FROM w GROUP BY grp HAVING COUNT(*) >= 2 "
      "ORDER BY grp NULLS FIRST",
      // DISTINCT + LIMIT + OFFSET + ORDER BY window
      "SELECT DISTINCT SUM(v) OVER (PARTITION BY grp) AS s FROM w ORDER BY s NULLS FIRST",
      "SELECT id FROM w ORDER BY ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC), id LIMIT 5 "
      "OFFSET 2",
      // Compounds, derived tables, CTEs, correlated subqueries, empty & no-FROM
      "SELECT 'L', id, ROW_NUMBER() OVER (ORDER BY id) FROM w WHERE grp = 'b' "
      "UNION ALL "
      "SELECT 'R', id, ROW_NUMBER() OVER (ORDER BY id DESC) FROM w WHERE grp IS NULL "
      "ORDER BY 1, 3",
      "WITH ranked AS (SELECT id, grp, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC) AS rn "
      "FROM w) "
      "SELECT grp, id FROM ranked WHERE rn = 1 ORDER BY grp NULLS FIRST",
      "SELECT w.id, (SELECT COUNT(*) FROM w w2 WHERE w2.grp IS w.grp), ROW_NUMBER() OVER (ORDER BY "
      "w.id) "
      "FROM w WHERE w.id <= 5 ORDER BY w.id",
      "SELECT w.id, (SELECT SUM(w2.v) OVER (ORDER BY w2.id) FROM w w2 WHERE w2.grp IS w.grp ORDER "
      "BY w2.id DESC LIMIT 1) "
      "FROM w WHERE w.id IN (1, 8, 11) ORDER BY w.id",
      "SELECT ROW_NUMBER() OVER (), SUM(10) OVER (), COUNT(*) OVER ()",
      "SELECT x, ROW_NUMBER() OVER () FROM empty_w",
      "SELECT COUNT(*), SUM(x), ROW_NUMBER() OVER () FROM empty_w",
      "SELECT SUM(x) OVER (ORDER BY x ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) FROM empty_w",
      "SELECT NTH_VALUE(x, 0) OVER (ORDER BY x) FROM empty_w",
      "SELECT id, NTH_VALUE(v, 0) OVER (ORDER BY id ROWS BETWEEN 50 PRECEDING AND 50 PRECEDING "
      "EXCLUDE CURRENT ROW) FROM w WHERE id <= 2 ORDER BY id",
      // Collations
      "SELECT id, COUNT(*) OVER (PARTITION BY tag COLLATE NOCASE), "
      "MIN(tag COLLATE NOCASE) OVER (PARTITION BY grp) FROM w ORDER BY id",
      // Extreme RANGE inverted bounds, huge offsets, 2-level nested windows, JOIN, IN(subquery),
      // and correlated multi-aggregate subquery alongside window
      "SELECT id, SUM(v) OVER (ORDER BY k ROWS BETWEEN 5 FOLLOWING AND 1 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k GROUPS BETWEEN 5 FOLLOWING AND 1 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN 5 FOLLOWING AND 1 FOLLOWING), "
      "SUM(v) OVER (ORDER BY k ROWS BETWEEN 1 PRECEDING AND 5 PRECEDING), "
      "SUM(v) OVER (ORDER BY k RANGE BETWEEN 1 PRECEDING AND 5 PRECEDING) FROM w ORDER BY id",
      "SELECT id, SUM(v) OVER (ORDER BY id ROWS BETWEEN 9223372036854775807 PRECEDING AND "
      "9223372036854775807 FOLLOWING), "
      "SUM(v) OVER (ORDER BY id RANGE BETWEEN 9223372036854775800 PRECEDING AND "
      "9223372036854775800 FOLLOWING) FROM w ORDER BY id",
      "SELECT id, rn, SUM(rn) OVER (ORDER BY id) "
      "FROM (SELECT id, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC) AS rn FROM w) ORDER "
      "BY id",
      "SELECT a.id, b.id, SUM(b.v) OVER (PARTITION BY a.grp ORDER BY a.id, b.id) "
      "FROM w a LEFT JOIN w b ON a.id = b.id AND b.tag = 'p' WHERE a.id <= 6 ORDER BY a.id, b.id",
      "SELECT id, ROW_NUMBER() OVER (ORDER BY id) IN (SELECT id FROM w WHERE tag = 'p') FROM w "
      "WHERE id <= 6 ORDER BY id",
      "SELECT grp, MIN(v), MAX(v), (SELECT COUNT(*) FROM w w2 WHERE w2.grp IS w.grp), "
      "ROW_NUMBER() OVER (ORDER BY grp NULLS FIRST) FROM w GROUP BY grp ORDER BY grp NULLS FIRST",
      "SELECT id, SUM(v) OVER (ORDER BY id) FROM w LIMIT 0",
      "SELECT EXISTS (SELECT ROW_NUMBER() OVER () FROM w), EXISTS (SELECT ROW_NUMBER() OVER () "
      "FROM empty_w)",
      // Adversarial review P0 regression cases verified against pinned SQLite 3.54.0:
      "SELECT EXISTS (SELECT w.id, ROW_NUMBER() OVER (ORDER BY w.id) FROM w UNION SELECT w.id, 1 "
      "FROM w)",
      "SELECT EXISTS (SELECT id, SUM(v) OVER win FROM w WINDOW win AS (ORDER BY k) INTERSECT "
      "SELECT id, v FROM w)",
      "SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN ABS(1) PRECEDING AND CURRENT ROW) FROM w",
      "SELECT SUM(x) OVER (ORDER BY x ROWS BETWEEN no_such_fn() PRECEDING AND CURRENT ROW) FROM "
      "empty_w",
      "SELECT SUM(x) OVER (ORDER BY x ROWS BETWEEN (SELECT nope FROM missing_tbl) PRECEDING AND "
      "CURRENT ROW) FROM empty_w",
      "SELECT id, MIN(tag COLLATE NOCASE) OVER (ORDER BY id) = 'P', "
      "FIRST_VALUE(tag COLLATE NOCASE) OVER (ORDER BY id) = 'P', "
      "LAG(tag, 0, 'p' COLLATE NOCASE) OVER (ORDER BY id) = 'P' FROM w WHERE id <= 4 ORDER BY id",
      "WITH t_inf(id, k, v) AS (VALUES(1, -1e999, 1), (2, 10, 10), (3, 1e999, 100), (4, NULL, "
      "1000)) "
      "SELECT id, SUM(v) OVER (ORDER BY k ASC NULLS LAST RANGE BETWEEN 1e999 PRECEDING AND 1e999 "
      "FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 1e999 FOLLOWING AND 1e999 "
      "FOLLOWING), "
      "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 1e999 PRECEDING AND 1e999 "
      "FOLLOWING) "
      "FROM t_inf ORDER BY id",
      "SELECT EXISTS (SELECT 1 FROM w ORDER BY NTILE(0) OVER ())",
      "SELECT 1 ORDER BY ROW_NUMBER() OVER (), COUNT(*)",
      "SELECT 1 ORDER BY SUM(COUNT(*)) OVER ()",
      "SELECT SUM(x) OVER (ROWS partition PRECEDING) FROM empty_w",
      "SELECT SUM(x) OVER (ROWS rows PRECEDING) FROM empty_w",
      "SELECT SUM(x) OVER (ROWS range PRECEDING) FROM empty_w",
      "SELECT id AS alias_id, ROW_NUMBER() OVER (ORDER BY id) FROM w WHERE alias_id <= 3 ORDER BY "
      "id",
      "SELECT w.id, (SELECT COUNT(*) FROM w w2 WHERE w2.grp IS w.grp UNION ALL SELECT 1) "
      "+ ROW_NUMBER() OVER (ORDER BY w.id) AS combo FROM w WHERE w.id <= 4 ORDER BY combo + 1, "
      "w.id",
      "SELECT id, ROW_NUMBER() OVER win, RANK() OVER win, SUM(v) OVER win, AVG(v) OVER win "
      "FROM w WINDOW win AS (PARTITION BY grp ORDER BY k) ORDER BY id",
      // Invalid queries (binary accept/reject parity!)
      "SELECT ABS(id) OVER () FROM w",
      "SELECT MIN(id, v) OVER () FROM w",
      "SELECT ROW_NUMBER() FROM w",
      "SELECT RANK() FROM w",
      "SELECT DENSE_RANK() FROM w",
      "SELECT PERCENT_RANK() FROM w",
      "SELECT CUME_DIST() FROM w",
      "SELECT NTILE(2) FROM w",
      "SELECT FIRST_VALUE(v) FROM w",
      "SELECT LAST_VALUE(v) FROM w",
      "SELECT NTH_VALUE(v, 1) FROM w",
      "SELECT LAG(v) FROM w",
      "SELECT LEAD(v) FROM w",
      "SELECT id FROM w WHERE ROW_NUMBER() OVER () = 1",
      "SELECT id FROM w GROUP BY ROW_NUMBER() OVER ()",
      "SELECT ROW_NUMBER() OVER () AS rn FROM w GROUP BY 1",
      "SELECT ROW_NUMBER() OVER () AS rn FROM w GROUP BY rn",
      "SELECT grp, ROW_NUMBER() OVER () AS rn FROM w GROUP BY grp HAVING rn = 1",
      "SELECT SUM(ROW_NUMBER() OVER ()) FROM w",
      "SELECT SUM(ROW_NUMBER() OVER ()) OVER () FROM w",
      "SELECT COUNT(DISTINCT v) OVER () FROM w",
      "SELECT GROUP_CONCAT(tag ORDER BY tag) OVER () FROM w",
      "SELECT ROW_NUMBER() FILTER (WHERE id > 0) OVER () FROM w",
      "SELECT SUM(v) OVER (RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM w",
      "SELECT SUM(v) OVER (ORDER BY grp, id RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM w",
      "SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN CURRENT ROW AND 1 PRECEDING) FROM w",
      "SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) FROM w",
      "SELECT NTILE(0) OVER (ORDER BY id) FROM w",
  };

  for (const std::string_view sql : queries) {
    const auto expected = run_sqlite(sql);
    const auto actual = run_modern(sql);
    if (expected.has_value() != actual.has_value()) {
      throw std::runtime_error{
          "window differential accept/reject mismatch on: " + std::string{sql} +
          " (sqlite=" + (expected.has_value() ? "ok" : "err") +
          ", modern=" + (actual.has_value() ? "ok" : "err") + ")"};
    }
    if (expected.has_value() && *expected != *actual) {
      std::string msg = "window differential result mismatch on: " + std::string{sql} + "\n";
      msg += "  sqlite rows=" + std::to_string(expected->size()) +
             " modern rows=" + std::to_string(actual->size()) + "\n";
      for (std::size_t i = 0; i < std::min(expected->size(), actual->size()); ++i) {
        if ((*expected)[i] != (*actual)[i]) {
          msg += "  row " + std::to_string(i) + ":\n    sqlite: " + (*expected)[i] +
                 "\n    modern: " + (*actual)[i] + "\n";
          break;
        }
      }
      throw std::runtime_error{msg};
    }
  }
}

void VerifyConstraintsAndInsertSelectDifferential(
    const std::filesystem::path& modern_path, const std::filesystem::path& sqlite_path,
    const std::filesystem::path& sqlite_created_path) {
  struct StepOutcome {
    bool ok = false;
    std::vector<std::string> rows{};
    std::uint64_t changes = 0;
    std::int64_t last_insert_rowid = 0;
    bool autocommit = true;
  };

  {
    const Database sqlite{sqlite_path, kCreateFlags};
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                        &stmt, nullptr);
      if (rc != SQLITE_OK || stmt == nullptr) {
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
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
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        out.changes = modern.changes();
        out.last_insert_rowid = modern.last_insert_rowid();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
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
      out.last_insert_rowid = modern.last_insert_rowid();
      out.autocommit = modern.autocommit();
      return out;
    };

    const auto statements = std::to_array<std::string_view>({
        // 1. Autoindexes: non-rowid PK, composite UNIQUE, COLLATE NOCASE, named constraints, CHECK,
        //    non-literal defaults
        "CREATE TABLE items("
        "  id INTEGER PRIMARY KEY,"
        "  code TEXT COLLATE NOCASE CONSTRAINT uq_code UNIQUE,"
        "  tag TEXT NOT NULL ON CONFLICT REPLACE DEFAULT ('def_' || lower('OK')),"
        "  qty INT DEFAULT (2 * 5) CHECK(qty >= 0),"
        "  CHECK(code IS NULL OR length(code) >= 2)"
        ")",
        "CREATE TABLE pairs("
        "  k1 TEXT,"
        "  k2 INT,"
        "  v TEXT,"
        "  CONSTRAINT pk_pairs PRIMARY KEY(k1, k2)"
        ")",
        "CREATE TABLE auto_t("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  label TEXT UNIQUE ON CONFLICT IGNORE,"
        "  val INT CHECK(val <> 0)"
        ")",
        // Inspect sqlite_schema structure (autoindexes + sqlite_sequence)
        "SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY rowid",
        // 2. Multi-row INSERT VALUES + expression defaults
        "INSERT INTO items(id, code) VALUES (1, 'aa'), (2, 'bb'), (3, 'cc')",
        "SELECT id, code, tag, qty FROM items ORDER BY id",
        // Self-reading INSERT INTO ... SELECT
        "INSERT INTO items(code, tag, qty) "
        "SELECT code || '2', tag, qty + id FROM items ORDER BY id",
        "SELECT id, code, tag, qty FROM items ORDER BY id",
        // WITH RECURSIVE + INSERT SELECT
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 4) "
        "INSERT INTO pairs(k1, k2, v) SELECT 'k', n, 'v' || n FROM r",
        "SELECT k1, k2, v FROM pairs ORDER BY k1, k2",
        // Duplicate composite PK fails
        "INSERT INTO pairs VALUES ('k', 2, 'dup')",
        // NULLs allowed multiple times in non-rowid composite PK
        "INSERT INTO pairs VALUES (NULL, 1, 'n1'), (NULL, 1, 'n2')",
        "SELECT k1, k2, v FROM pairs ORDER BY rowid",
        // COLLATE NOCASE unique violation
        "INSERT INTO items(id, code) VALUES (99, 'AA')",
        // CHECK violation (qty < 0)
        "INSERT INTO items(id, code, qty) VALUES (99, 'zz', -1)",
        // CHECK violation (length(code) < 2)
        "INSERT INTO items(id, code) VALUES (99, 'x')",
        // CHECK passes on NULL
        "INSERT INTO items(id, code, qty) VALUES (10, NULL, NULL), (11, NULL, NULL)",
        "SELECT id, code, tag, qty FROM items ORDER BY id",
        // 3. NOT NULL ON CONFLICT REPLACE (expression default on INSERT and UPDATE)
        "INSERT INTO items(id, code, tag, qty) VALUES (12, 'dd', NULL, 5)",
        "UPDATE items SET tag = NULL WHERE id = 1",
        "SELECT id, code, tag, qty FROM items WHERE id IN (1, 12) ORDER BY id",
        // 4. ON CONFLICT ABORT inside explicit transaction
        "BEGIN",
        "INSERT INTO items(id, code) VALUES (20, 'ee')",
        "INSERT INTO items(id, code) VALUES (21, 'ff'), (22, 'AA')",
        "SELECT id, code FROM items WHERE id >= 20 ORDER BY id",
        "COMMIT",
        // 5. ON CONFLICT ROLLBACK inside explicit transaction
        "BEGIN",
        "INSERT INTO items(id, code) VALUES (30, 'gg')",
        "INSERT OR ROLLBACK INTO items(id, code) VALUES (31, 'hh'), (32, 'bb')",
        "SELECT id, code FROM items WHERE id >= 20 ORDER BY id",
        // 6. ON CONFLICT FAIL in autocommit (prior row persists!)
        "INSERT OR FAIL INTO items(id, code) VALUES (40, 'ii'), (41, 'cc'), (42, 'jj')",
        "SELECT id, code FROM items WHERE id >= 40 ORDER BY id",
        // 7. ON CONFLICT FAIL inside explicit transaction
        "BEGIN",
        "INSERT OR FAIL INTO items(id, code) VALUES (43, 'kk'), (44, 'ii')",
        "SELECT id, code FROM items WHERE id >= 40 ORDER BY id",
        "COMMIT",
        // 8. ON CONFLICT IGNORE
        "INSERT OR IGNORE INTO items(id, code, qty) "
        "VALUES (1, 'ok1', 1), (50, 'aa', 1), (51, 'mm', -5), (52, 'nn', 7)",
        "SELECT id, code, qty FROM items WHERE id >= 50 ORDER BY id",
        // 9. REPLACE INTO conflicting with BOTH rowid AND unique index (2 existing rows!)
        "REPLACE INTO items(id, code, tag, qty) VALUES (2, 'cc', NULL, 99)",
        "SELECT id, code, tag, qty FROM items WHERE id IN (1, 2, 3, 4) ORDER BY id",
        // REPLACE INTO violating CHECK must ABORT (and NOT delete row 1!)
        "REPLACE INTO items(id, code, qty) VALUES (1, 'aa', -99)",
        "SELECT id, code, qty FROM items WHERE id = 1",
        // 10. Phase A (IGNORE) before Phase B (REPLACE)
        "CREATE TABLE phase_t("
        "  id INTEGER PRIMARY KEY,"
        "  a INT UNIQUE ON CONFLICT REPLACE,"
        "  b INT UNIQUE ON CONFLICT IGNORE"
        ")",
        "INSERT INTO phase_t VALUES (1, 10, 100), (2, 20, 200)",
        "INSERT INTO phase_t VALUES (3, 10, 200)",
        "SELECT id, a, b FROM phase_t ORDER BY id",
        // Statement-level override: INSERT OR REPLACE overrides b's IGNORE
        "INSERT OR REPLACE INTO phase_t VALUES (3, 10, 200)",
        "SELECT id, a, b FROM phase_t ORDER BY id",
        // 11. UPDATE OR REPLACE / UPDATE OR IGNORE / UPDATE OR FAIL / UPDATE OR ROLLBACK
        "CREATE TABLE u_t(id INTEGER PRIMARY KEY, x INT UNIQUE, y INT CHECK(y > 0))",
        "INSERT INTO u_t VALUES (1, 10, 1), (2, 20, 2), (3, 30, 3)",
        "UPDATE OR IGNORE u_t SET y = CASE WHEN id = 2 THEN 0 ELSE y + 10 END",
        "SELECT id, x, y FROM u_t ORDER BY id",
        "UPDATE OR REPLACE u_t SET x = x + 10",
        "SELECT id, x, y FROM u_t ORDER BY id",
        "BEGIN",
        "UPDATE OR ROLLBACK u_t SET y = -1 WHERE id = 1",
        "SELECT id, x, y FROM u_t ORDER BY id",
        "UPDATE OR FAIL u_t SET y = CASE WHEN id = 3 THEN -1 ELSE y + 1 END",
        "SELECT id, x, y FROM u_t ORDER BY id",
        // 12. AUTOINCREMENT + sqlite_sequence + INT64_MAX FULL
        "INSERT INTO auto_t(label, val) VALUES ('x', 1), ('y', 2), ('x', 3), ('z', 4)",
        "SELECT id, label, val FROM auto_t ORDER BY id",
        "SELECT name, seq FROM sqlite_sequence ORDER BY name",
        "DELETE FROM auto_t WHERE id = 3",
        "INSERT INTO auto_t(label, val) VALUES ('w', 5)",
        "SELECT id, label, val FROM auto_t ORDER BY id",
        "INSERT INTO auto_t(id, label, val) VALUES (100, 'h', 6)",
        "INSERT INTO auto_t(label, val) VALUES ('h2', 7)",
        "SELECT name, seq FROM sqlite_sequence ORDER BY name",
        "INSERT INTO auto_t(id, label, val) VALUES (9223372036854775807, 'max', 8)",
        "INSERT INTO auto_t(label, val) VALUES ('overflow', 9)",
        "SELECT id, label FROM auto_t WHERE id >= 100 ORDER BY id",
        // 13. Deduplicated autoindex + composite UNIQUE with DESC
        "CREATE TABLE dedup_t(a TEXT UNIQUE, b INT, UNIQUE(a), UNIQUE(a, b DESC))",
        "INSERT INTO dedup_t VALUES ('p', 1), ('p', 2), ('q', 1)",
        "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE tbl_name='dedup_t' ORDER BY "
        "rowid",
        // 14. Adversarial review P0 regressions verified against pinned SQLite 3.54.0 +
        // integrity_check
        "CREATE TABLE adv_c1(id INTEGER PRIMARY KEY, a INT UNIQUE, b INT UNIQUE)",
        "INSERT INTO adv_c1 VALUES (1, 10, 100), (2, 20, 200)",
        "UPDATE OR REPLACE adv_c1 SET a = 20 WHERE id = 1",
        "INSERT INTO adv_c1 VALUES (3, 30, 200)",
        "SELECT id, a, b FROM adv_c1 ORDER BY id",
        "CREATE TABLE adv_c2(a INT CHECK(a > -10 AND a < 10.5), b INT DEFAULT (1 + -5))",
        "INSERT INTO adv_c2(a) VALUES (1)",
        "INSERT INTO adv_c2(a) VALUES (-10)",
        "SELECT a, b FROM adv_c2",
        "CREATE TABLE adv_h1(id INTEGER PRIMARY KEY, a INT NOT NULL, b INT UNIQUE ON CONFLICT "
        "IGNORE)",
        "INSERT INTO adv_h1 VALUES (1, 10, 100)",
        "INSERT INTO adv_h1 VALUES (2, NULL, 100)",
        "CREATE TABLE adv_h2(id INTEGER PRIMARY KEY AUTOINCREMENT, x INT NOT NULL)",
        "INSERT OR IGNORE INTO adv_h2(id, x) VALUES (100, NULL), (NULL, 2)",
        "SELECT id, x FROM adv_h2 ORDER BY id",
        "CREATE TABLE adv_h6(a TEXT COLLATE NOCASE, CHECK(CAST(a AS TEXT) = 'ABC'))",
        "INSERT INTO adv_h6 VALUES ('abc')",
    });

    for (std::size_t idx = 0; idx < statements.size(); ++idx) {
      const std::string_view sql = statements[idx];
      const StepOutcome expected = run_sqlite(sql);
      const StepOutcome actual = run_modern(sql);
      if (expected.ok != actual.ok) {
        throw std::runtime_error{"constraints differential ok mismatch at #" + std::to_string(idx) +
                                 " (" + std::string{sql} +
                                 "): sqlite=" + (expected.ok ? "ok" : "err") +
                                 " modern=" + (actual.ok ? "ok" : "err")};
      }
      if (expected.autocommit != actual.autocommit) {
        throw std::runtime_error{"constraints differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} + ")"};
      }
      if (expected.ok && expected.rows != actual.rows) {
        throw std::runtime_error{"constraints differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} + ")"};
      }
      const bool is_dml = sql.starts_with("INSERT") || sql.starts_with("REPLACE") ||
                          sql.starts_with("UPDATE") || sql.starts_with("DELETE") ||
                          sql.starts_with("WITH");
      if (is_dml && expected.ok && expected.changes != actual.changes) {
        throw std::runtime_error{"constraints differential changes mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.changes) +
                                 " modern=" + std::to_string(actual.changes)};
      }
      if (is_dml && !expected.ok && sql.find("OR FAIL") != std::string_view::npos &&
          expected.changes != actual.changes) {
        throw std::runtime_error{"constraints differential OR FAIL changes mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.changes) +
                                 " modern=" + std::to_string(actual.changes)};
      }
      if ((sql.starts_with("INSERT") || sql.starts_with("REPLACE")) && expected.ok &&
          expected.changes > 0U && expected.last_insert_rowid != actual.last_insert_rowid) {
        throw std::runtime_error{"constraints differential last_insert_rowid mismatch at #" +
                                 std::to_string(idx) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.last_insert_rowid) +
                                 " modern=" + std::to_string(actual.last_insert_rowid)};
      }
    }
  }

  {
    const Database modern_in_sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(modern_in_sqlite.get());
    const Database ref_sqlite{sqlite_path, kReadOnlyFlags};
    VerifyIntegrity(ref_sqlite.get());
    for (const std::string_view check_sql : {
             "SELECT group_concat(type||':'||name||':'||tbl_name||':'||coalesce(sql,'<NULL>'),';') "
             "FROM sqlite_schema",
             "SELECT group_concat(name||':'||seq,',') FROM sqlite_sequence",
             "SELECT "
             "group_concat(id||':'||coalesce(code,'N')||':'||tag||':'||coalesce(qty,'N'),',') "
             "FROM (SELECT id, code, tag, qty FROM items ORDER BY id)",
             "SELECT group_concat(id||':'||label||':'||val,',') "
             "FROM (SELECT id, label, val FROM auto_t ORDER BY id)",
         }) {
      const std::string expected = QueryText(ref_sqlite.get(), check_sql);
      const std::string actual = QueryText(modern_in_sqlite.get(), check_sql);
      if (expected != actual) {
        throw std::runtime_error{"constraints forward interop mismatch on " +
                                 std::string{check_sql} + ": sqlite=[" + expected + "] modern=[" +
                                 actual + "]"};
      }
    }
  }

  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rev("
                  "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "  k TEXT COLLATE NOCASE UNIQUE,"
                  "  v INT NOT NULL ON CONFLICT REPLACE DEFAULT (3 + 4) CHECK(v > 0)"
                  ");"
                  "INSERT INTO rev(k, v) VALUES ('alpha', 10), ('beta', 20);");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "INSERT OR REPLACE INTO rev(k, v) VALUES ('ALPHA', NULL), ('gamma', 30)");
    ExecuteModern(modern,
                  "UPDATE OR IGNORE rev SET v = CASE WHEN k = 'beta' THEN -1 ELSE v + 1 END");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    const std::string rows = QueryText(
        sqlite.get(),
        "SELECT group_concat(id||':'||k||':'||v,',') FROM (SELECT id, k, v FROM rev ORDER BY id)");
    if (rows != "2:beta:20,3:ALPHA:8,4:gamma:31") {
      throw std::runtime_error{"constraints reverse interop rows mismatch: got [" + rows + "]"};
    }
    const std::string seq =
        QueryText(sqlite.get(), "SELECT name||':'||seq FROM sqlite_sequence WHERE name='rev'");
    if (seq != "rev:4") {
      throw std::runtime_error{"constraints reverse interop sqlite_sequence mismatch: got [" + seq +
                               "]"};
    }
  }
}

void VerifyViewsAndTriggersDifferential(const std::filesystem::path& modern_path,
                                        const std::filesystem::path& sqlite_path,
                                        const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string_view> script{
      // 1. Views: lazy creation, explicit column names, nested views, self-join, CTEs, windows.
      "CREATE VIEW v_lazy AS SELECT x * 10 AS scaled FROM lazy_src",
      "SELECT * FROM v_lazy",
      "CREATE TABLE lazy_src(x INT)",
      "INSERT INTO lazy_src VALUES (2), (5)",
      "SELECT scaled FROM v_lazy ORDER BY scaled",
      "CREATE VIEW v_cols(a, b) AS SELECT x, x + 1 FROM lazy_src",
      "CREATE VIEW IF NOT EXISTS v_cols AS SELECT 999",
      "SELECT a, b FROM v_cols ORDER BY a",
      "SELECT l.a, r.b FROM v_cols l JOIN v_cols r ON l.a = r.a ORDER BY l.a",
      "CREATE VIEW v_win AS "
      "SELECT a, sum(b) OVER (ORDER BY a) AS run_sum FROM v_cols",
      "SELECT a, run_sum FROM v_win ORDER BY a",
      "CREATE VIEW v_bad(p, q) AS SELECT 1",
      "SELECT * FROM v_bad",
      "CREATE VIEW v_circ1 AS SELECT * FROM v_circ2",
      "CREATE VIEW v_circ2 AS SELECT * FROM v_circ1",
      "SELECT * FROM v_circ1",
      "CREATE VIEW v_param AS SELECT ?1",
      "SELECT rowid FROM v_cols",
      "INSERT INTO v_cols VALUES (1, 2)",
      "DROP VIEW lazy_src",
      "DROP VIEW v_bad",
      "DROP VIEW IF EXISTS v_bad",
      "DROP VIEW v_circ1",
      "DROP VIEW v_circ2",

      // 2. BEFORE / AFTER INSERT triggers, LIFO firing order, defaults, affinity, changes/lid.
      "CREATE TABLE items(id INTEGER PRIMARY KEY, x INT DEFAULT 99, name TEXT)",
      "CREATE TABLE ilog(msg TEXT)",
      "CREATE TRIGGER items AFTER INSERT ON items "
      "BEGIN INSERT INTO ilog VALUES ('A:'||NEW.id||':'||NEW.rowid||':'||NEW.x); END",
      "CREATE TRIGGER tr1 BEFORE INSERT ON items "
      "BEGIN INSERT INTO ilog VALUES "
      "('B1:'||NEW.id||':'||NEW.rowid||':'||typeof(NEW.x)||':'||NEW.x); END",
      "CREATE TRIGGER tr2 BEFORE INSERT ON items "
      "BEGIN INSERT INTO ilog VALUES ('B2:'||NEW.id||':'||NEW.rowid||':'||NEW.x); END",
      "INSERT INTO items(name) VALUES ('a')",
      "INSERT INTO items(id, x, name) VALUES (10, '42', 'b')",
      "SELECT msg FROM ilog ORDER BY rowid",

      // 3. UPDATE OF filtering, BEFORE UPDATE deleting target row, DELETE triggers.
      "CREATE TABLE u(id INTEGER PRIMARY KEY, a INT, b INT)",
      "CREATE TABLE ulog(msg TEXT)",
      "INSERT INTO u VALUES (1, 10, 100), (2, 20, 200)",
      "CREATE TRIGGER u_a AFTER UPDATE OF a ON u "
      "BEGIN INSERT INTO ulog VALUES ('ua:'||OLD.a||'->'||NEW.a); END",
      "CREATE TRIGGER u_del AFTER DELETE ON u "
      "BEGIN INSERT INTO ulog VALUES ('ud:'||OLD.id); END",
      "UPDATE u SET b = 101 WHERE id = 1",
      "UPDATE u SET a = 11 WHERE id = 1",
      "SELECT msg FROM ulog ORDER BY rowid",
      "CREATE TRIGGER u_bu BEFORE UPDATE ON u WHEN OLD.id = 2 "
      "BEGIN INSERT INTO ulog VALUES ('bu:'||OLD.id); DELETE FROM u WHERE id = OLD.id; END",
      "UPDATE u SET a = a + 1",
      "SELECT id, a, b FROM u ORDER BY id",
      "SELECT msg FROM ulog ORDER BY rowid",

      // 4. INSTEAD OF triggers on views + DROP VIEW auto-drops triggers.
      "CREATE TABLE base(id INT, label TEXT)",
      "CREATE VIEW v_base AS SELECT id, label FROM base",
      "CREATE TRIGGER tv_i INSTEAD OF INSERT ON v_base "
      "BEGIN INSERT INTO base VALUES (NEW.id, NEW.label); END",
      "CREATE TRIGGER tv_u INSTEAD OF UPDATE ON v_base "
      "BEGIN UPDATE base SET label = NEW.label WHERE id = OLD.id; END",
      "CREATE TRIGGER tv_d INSTEAD OF DELETE ON v_base "
      "BEGIN DELETE FROM base WHERE id = OLD.id; END",
      "INSERT INTO v_base VALUES (1, 'one'), (2, 'two')",
      "UPDATE v_base SET label = 'TWO' WHERE id = 2",
      "DELETE FROM v_base WHERE id = 1",
      "SELECT id, label FROM base ORDER BY id",
      "DROP VIEW v_base",
      "SELECT count(*) FROM sqlite_schema WHERE type='trigger' AND tbl_name='v_base'",

      // 5. RAISE(IGNORE), RAISE(ABORT), RAISE(FAIL), RAISE(ROLLBACK), dynamic message.
      "SELECT RAISE(ABORT, 'bad')",
      "CREATE TABLE rt(id INT, v INT)",
      "CREATE TABLE rlog(msg TEXT)",
      "CREATE TRIGGER rt_b BEFORE INSERT ON rt BEGIN "
      "INSERT INTO rlog VALUES ('b:'||NEW.id); "
      "SELECT CASE WHEN NEW.v < 0 THEN RAISE(IGNORE) END; "
      "INSERT INTO rlog VALUES ('ok:'||NEW.id); END",
      "CREATE TRIGGER rt_a AFTER INSERT ON rt "
      "BEGIN INSERT INTO rlog VALUES ('a:'||NEW.id); END",
      "INSERT INTO rt VALUES (1, 10), (2, -5), (3, 30)",
      "SELECT id, v FROM rt ORDER BY id",
      "SELECT msg FROM rlog ORDER BY rowid",

      "CREATE TABLE rm(x INT)",
      "CREATE TRIGGER rm_ab BEFORE INSERT ON rm WHEN NEW.x = 1 "
      "BEGIN SELECT RAISE(ABORT, 'abort_msg'); END",
      "CREATE TRIGGER rm_fa BEFORE INSERT ON rm WHEN NEW.x = 2 "
      "BEGIN SELECT RAISE(FAIL, 'fail_msg'); END",
      "CREATE TRIGGER rm_rb BEFORE INSERT ON rm WHEN NEW.x = 3 "
      "BEGIN SELECT RAISE(ROLLBACK, 'rb_msg'); END",
      "BEGIN",
      "INSERT INTO rm VALUES (10)",
      "INSERT INTO rm VALUES (20), (1)",
      "SELECT x FROM rm ORDER BY x",
      "INSERT INTO rm VALUES (30), (2)",
      "SELECT x FROM rm ORDER BY x",
      "INSERT INTO rm VALUES (40), (3)",
      "SELECT x FROM rm ORDER BY x",

      // 6. Recursive triggers (OFF vs ON) + REPLACE DELETE trigger + conflict propagation.
      "PRAGMA recursive_triggers",
      "CREATE TABLE rec1(x INT UNIQUE)",
      "CREATE TABLE rec2(x INT)",
      "CREATE TABLE reclog(msg TEXT)",
      "CREATE TRIGGER rec_tr1 AFTER INSERT ON rec1 WHEN NEW.x < 3 "
      "BEGIN INSERT INTO reclog VALUES ('r1:'||NEW.x); INSERT INTO rec2 VALUES (NEW.x + 1); END",
      "CREATE TRIGGER rec_tr2 AFTER INSERT ON rec2 "
      "BEGIN INSERT INTO reclog VALUES ('r2:'||NEW.x); INSERT INTO rec1 VALUES (NEW.x); END",
      "INSERT INTO rec1 VALUES (1)",
      "SELECT msg FROM reclog ORDER BY rowid",
      "DELETE FROM reclog",
      "DELETE FROM rec1",
      "DELETE FROM rec2",
      "PRAGMA recursive_triggers = ON",
      "PRAGMA recursive_triggers",
      "INSERT INTO rec1 VALUES (1)",
      "SELECT msg FROM reclog ORDER BY rowid",

      "CREATE TABLE rep(id INTEGER PRIMARY KEY, v INT)",
      "CREATE TABLE replog(id INT)",
      "CREATE TRIGGER rep_del AFTER DELETE ON rep BEGIN INSERT INTO replog VALUES (OLD.id); END",
      "PRAGMA recursive_triggers = OFF",
      "INSERT INTO rep VALUES (1, 10)",
      "INSERT OR REPLACE INTO rep VALUES (1, 20)",
      "SELECT count(*) FROM replog",
      "PRAGMA recursive_triggers = ON",
      "INSERT OR REPLACE INTO rep VALUES (1, 30)",
      "SELECT id FROM replog",

      "CREATE TABLE c1(id INT)",
      "CREATE TABLE c2(id INT UNIQUE)",
      "INSERT INTO c2 VALUES (1)",
      "CREATE TRIGGER c_tr AFTER INSERT ON c1 BEGIN INSERT INTO c2 VALUES (NEW.id); END",
      "INSERT OR IGNORE INTO c1 VALUES (1), (2)",
      "SELECT id FROM c1 ORDER BY id",
      "SELECT id FROM c2 ORDER BY id",
      "DROP TRIGGER c_tr",
      "DROP TRIGGER IF EXISTS c_tr",
      "DROP TRIGGER c_tr",

      // 7. Adversarial review P0 regressions verified against pinned SQLite 3.54.0.
      "CREATE TABLE adv_t(id INTEGER PRIMARY KEY, a INT, b INT)",
      "INSERT INTO adv_t VALUES (1, 5, 0)",
      "CREATE TRIGGER adv_bu BEFORE UPDATE ON adv_t BEGIN SELECT 1; END",
      "UPDATE adv_t SET id = 'not_an_int' WHERE id = 1",
      "UPDATE adv_t SET id = NULL WHERE id = 1",
      "CREATE TABLE adv_rep(id INTEGER PRIMARY KEY ON CONFLICT REPLACE, u INT UNIQUE ON CONFLICT "
      "IGNORE)",
      "CREATE TRIGGER adv_rep_d AFTER DELETE ON adv_rep BEGIN SELECT 1; END",
      "INSERT INTO adv_rep VALUES (1, 10), (2, 20)",
      "INSERT INTO adv_rep VALUES (1, 20)",
      "SELECT id, u FROM adv_rep ORDER BY id",
      "CREATE TABLE adv_bd(id INTEGER PRIMARY KEY, v INT)",
      "CREATE TRIGGER adv_bd_tr BEFORE DELETE ON adv_bd BEGIN SELECT RAISE(IGNORE); END",
      "INSERT INTO adv_bd VALUES (1, 10)",
      "INSERT OR REPLACE INTO adv_bd VALUES (1, 20)",
      "SELECT id, v FROM adv_bd ORDER BY id",
      "CREATE TABLE adv_sub(x INT)",
      "CREATE TRIGGER adv_sub_tr BEFORE INSERT ON adv_sub BEGIN SELECT (SELECT RAISE(ABORT, "
      "'sub_err')); END",
      "INSERT INTO adv_sub VALUES (1)",
      "CREATE TABLE adv_cte(id INTEGER PRIMARY KEY, x INT)",
      "INSERT INTO adv_cte VALUES (1, 10), (2, 20)",
      "CREATE TRIGGER adv_cte_d AFTER DELETE ON adv_cte BEGIN SELECT 1; END",
      "WITH adv_cte AS (SELECT 999 AS id, 999 AS x) DELETE FROM adv_cte WHERE id = 1",
      "SELECT id, x FROM adv_cte ORDER BY id",
      "CREATE TABLE adv_def(a TEXT DEFAULT foo, b INT)",
      "CREATE TRIGGER adv_def_tr BEFORE INSERT ON adv_def BEGIN SELECT 1; END",
      "INSERT INTO adv_def(b) VALUES (7)",
      "SELECT a, b FROM adv_def",
      "CREATE TABLE adv_aff(a INT)",
      "INSERT INTO adv_aff VALUES (1)",
      "CREATE VIEW adv_aff_v AS SELECT a FROM adv_aff UNION ALL SELECT '2'",
      "SELECT a, a = 2 FROM adv_aff_v ORDER BY a",
      "PRAGMA recursive_triggers = +1",
      "PRAGMA recursive_triggers",
  };

  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(modern_path.string()));
    const Database sqlite{sqlite_path, kCreateFlags};

    struct StepOutcome {
      bool ok = false;
      std::vector<std::string> rows{};
      std::uint64_t changes = 0;
      std::int64_t last_insert_rowid = 0;
      bool autocommit = true;
    };

    const auto run_sqlite = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      sqlite3_stmt* stmt = nullptr;
      const int prep_rc = sqlite3_prepare_v2(sqlite.get(), sql.data(), static_cast<int>(sql.size()),
                                             &stmt, nullptr);
      if (prep_rc != SQLITE_OK || stmt == nullptr) {
        if (stmt != nullptr) {
          sqlite3_finalize(stmt);
        }
        out.ok = false;
        out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
        out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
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
      const int fin_rc = sqlite3_finalize(stmt);
      out.ok = (step_rc == SQLITE_DONE && fin_rc == SQLITE_OK);
      out.changes = static_cast<std::uint64_t>(sqlite3_changes64(sqlite.get()));
      out.last_insert_rowid = sqlite3_last_insert_rowid(sqlite.get());
      out.autocommit = sqlite3_get_autocommit(sqlite.get()) != 0;
      return out;
    };

    const auto run_modern = [&](std::string_view sql) -> StepOutcome {
      StepOutcome out;
      auto prepared = modern.Prepare(modern_sqlite::Utf8View{sql});
      if (!prepared.has_value() || !prepared->statement.has_value()) {
        out.ok = false;
        out.changes = modern.changes();
        out.last_insert_rowid = modern.last_insert_rowid();
        out.autocommit = modern.autocommit();
        return out;
      }
      bool ok = true;
      while (true) {
        auto step = prepared->statement->Step();
        if (!step.has_value()) {
          ok = false;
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
      out.last_insert_rowid = modern.last_insert_rowid();
      out.autocommit = modern.autocommit();
      return out;
    };

    for (std::size_t index = 0; index < script.size(); ++index) {
      const std::string_view sql = script[index];
      const StepOutcome expected = run_sqlite(sql);
      const StepOutcome actual = run_modern(sql);
      if (expected.ok != actual.ok) {
        throw std::runtime_error{"views-and-triggers differential ok mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} +
                                 "): sqlite=" + (expected.ok ? "ok" : "err") +
                                 " modern=" + (actual.ok ? "ok" : "err")};
      }
      if (expected.autocommit != actual.autocommit) {
        throw std::runtime_error{"views-and-triggers differential autocommit mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} + ")"};
      }
      if (expected.ok && expected.rows != actual.rows) {
        throw std::runtime_error{"views-and-triggers differential rows mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} + ")"};
      }
      const bool is_dml = sql.starts_with("INSERT") || sql.starts_with("REPLACE") ||
                          sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (is_dml && expected.ok && expected.changes != actual.changes) {
        throw std::runtime_error{"views-and-triggers differential changes mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.changes) +
                                 " modern=" + std::to_string(actual.changes)};
      }
      if (sql.starts_with("INSERT") && expected.ok && expected.changes > 0U &&
          expected.last_insert_rowid != actual.last_insert_rowid) {
        throw std::runtime_error{"views-and-triggers differential last_insert_rowid mismatch at #" +
                                 std::to_string(index) + " (" + std::string{sql} +
                                 "): sqlite=" + std::to_string(expected.last_insert_rowid) +
                                 " modern=" + std::to_string(actual.last_insert_rowid)};
      }
    }
  }

  // Forward interoperability: pinned SQLite validates Modern's DB with PRAGMA integrity_check.
  {
    const Database sqlite{modern_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(a||':'||run_sum,',') FROM (SELECT a, run_sum FROM v_win "
                  "ORDER BY a)") != "2:3,5:9") {
      throw std::runtime_error{"views forward interop mismatch when read by SQLite"};
    }
  }

  // Reverse interoperability: SQLite creates views + triggers, Modern mutates & queries them,
  // then SQLite verifies PRAGMA integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rev(id INTEGER PRIMARY KEY, v INT);"
                  "CREATE TABLE rev_log(msg TEXT);"
                  "CREATE VIEW rev_v(k, val) AS SELECT id, v * 2 FROM rev;"
                  "CREATE TRIGGER rev_tr AFTER INSERT ON rev "
                  "BEGIN INSERT INTO rev_log VALUES ('ins:'||NEW.id||':'||NEW.v); END;"
                  "CREATE TRIGGER rev_io INSTEAD OF INSERT ON rev_v "
                  "BEGIN INSERT INTO rev(id, v) VALUES (NEW.k, NEW.val); END;"
                  "INSERT INTO rev VALUES (1, 10);");
    VerifyIntegrity(sqlite.get());
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "INSERT INTO rev_v VALUES (2, 25)");
    ExecuteModern(modern, "INSERT INTO rev(id, v) VALUES (3, 30)");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(
            sqlite.get(),
            "SELECT group_concat(k||':'||val,',') FROM (SELECT k, val FROM rev_v ORDER BY k)") !=
        "1:20,2:50,3:60") {
      throw std::runtime_error{"views-and-triggers reverse interop view rows mismatch"};
    }
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(msg,',') FROM (SELECT msg FROM rev_log ORDER BY rowid)") !=
        "ins:1:10,ins:2:25,ins:3:30") {
      throw std::runtime_error{"views-and-triggers reverse interop trigger log mismatch"};
    }
  }
}

void VerifyForeignKeysDifferential(const std::filesystem::path& modern_path,
                                   const std::filesystem::path& sqlite_path,
                                   const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements{
      // 1. Default PRAGMA values & OFF behavior + no-op toggle inside transaction.
      "PRAGMA foreign_keys",
      "PRAGMA defer_foreign_keys",
      "CREATE TABLE p(id INTEGER PRIMARY KEY, label TEXT)",
      "CREATE TABLE c_cas(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE CASCADE ON "
      "UPDATE CASCADE)",
      "CREATE TABLE c_null(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE SET NULL "
      "ON UPDATE SET NULL)",
      "CREATE TABLE c_def(id INTEGER PRIMARY KEY, pid INT DEFAULT 0 REFERENCES p(id) ON DELETE "
      "SET DEFAULT ON UPDATE SET DEFAULT)",
      "INSERT INTO p VALUES (0, 'zero'), (1, 'one'), (2, 'two')",
      "INSERT INTO c_cas VALUES (10, 999)",
      "DELETE FROM c_cas WHERE id = 10",
      "BEGIN",
      "PRAGMA foreign_keys = ON",
      "PRAGMA foreign_keys",
      "COMMIT",
      "PRAGMA foreign_keys = ON",
      "PRAGMA foreign_keys",
      // 2. Basic enforcement, actions, changes() parity.
      "INSERT INTO c_cas VALUES (10, 999)",
      "INSERT INTO c_cas VALUES (10, 1), (11, 2)",
      "INSERT INTO c_null VALUES (20, 1), (21, 2)",
      "INSERT INTO c_def VALUES (30, 1), (31, 2)",
      "UPDATE p SET label = 'ONE' WHERE id = 1",
      "UPDATE p SET id = 100 WHERE id = 1",
      "SELECT id, pid FROM c_cas ORDER BY id",
      "SELECT id, pid FROM c_null ORDER BY id",
      "SELECT id, pid FROM c_def ORDER BY id",
      "DELETE FROM p WHERE id = 2",
      "SELECT id, pid FROM c_cas ORDER BY id",
      "SELECT id, pid FROM c_null ORDER BY id",
      "SELECT id, pid FROM c_def ORDER BY id",
      // 3. Composite keys, permuted UNIQUE index, parent collation & affinity, NULL exemption.
      "CREATE TABLE cp(x INT, y TEXT COLLATE NOCASE, UNIQUE(y, x))",
      "CREATE TABLE cc(id INTEGER PRIMARY KEY, a INT, b TEXT, FOREIGN KEY(a, b) REFERENCES cp(x, "
      "y))",
      "INSERT INTO cp VALUES (7, 'Alpha')",
      "INSERT INTO cc VALUES (1, 7, 'ALPHA'), (2, 999, NULL), (3, NULL, 'missing')",
      "INSERT INTO cc VALUES (4, 7, 'Beta')",
      "SELECT id, a, b FROM cc ORDER BY id",
      // 4. Self-referencing CASCADE & mutual cycle multi-row UPDATE & RESTRICT vs NO ACTION.
      "CREATE TABLE tree(id INTEGER PRIMARY KEY, pid INT REFERENCES tree(id) ON DELETE CASCADE)",
      "INSERT INTO tree VALUES (1, 1), (2, 1), (3, 2), (4, 3), (9, NULL)",
      "DELETE FROM tree WHERE id = 1",
      "SELECT id, pid FROM tree ORDER BY id",
      "CREATE TABLE cyc(id INTEGER PRIMARY KEY, peer INT REFERENCES cyc(id))",
      "INSERT INTO cyc VALUES (1, 1), (2, 1)",
      "UPDATE cyc SET peer = 2 WHERE id = 1",
      "UPDATE cyc SET id = id + 10, peer = peer + 10",
      "SELECT id, peer FROM cyc ORDER BY id",
      "CREATE TABLE p_noact(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_noact(pid INT REFERENCES p_noact(id) ON UPDATE NO ACTION)",
      "INSERT INTO p_noact VALUES (1), (2)",
      "INSERT INTO c_noact VALUES (1)",
      "UPDATE p_noact SET id = CASE WHEN id = 1 THEN 3 ELSE 1 END",
      "SELECT id FROM p_noact ORDER BY id",
      "CREATE TABLE p_res(id INTEGER PRIMARY KEY)",
      "CREATE TABLE c_res(pid INT REFERENCES p_res(id) ON UPDATE RESTRICT)",
      "INSERT INTO p_res VALUES (1), (2)",
      "INSERT INTO c_res VALUES (1)",
      "UPDATE p_res SET id = CASE WHEN id = 1 THEN 3 ELSE 1 END",
      "SELECT id FROM p_res ORDER BY id",
      // 5. DEFERRABLE INITIALLY DEFERRED, SAVEPOINT, PRAGMA defer_foreign_keys.
      "CREATE TABLE pd(id INTEGER PRIMARY KEY)",
      "CREATE TABLE cd(id INTEGER PRIMARY KEY, pid INT REFERENCES pd(id) DEFERRABLE INITIALLY "
      "DEFERRED)",
      "CREATE TABLE ci(id INTEGER PRIMARY KEY, pid INT REFERENCES pd(id))",
      "INSERT INTO cd VALUES (1, 50)",
      "BEGIN",
      "INSERT INTO cd VALUES (1, 50)",
      "COMMIT",
      "INSERT INTO pd VALUES (50)",
      "COMMIT",
      "SELECT id, pid FROM cd ORDER BY id",
      "BEGIN",
      "SAVEPOINT sp1",
      "INSERT INTO cd VALUES (2, 60)",
      "ROLLBACK TO sp1",
      "RELEASE sp1",
      "COMMIT",
      "BEGIN",
      "PRAGMA defer_foreign_keys = ON",
      "PRAGMA defer_foreign_keys",
      "INSERT INTO ci VALUES (1, 70)",
      "COMMIT",
      "INSERT INTO pd VALUES (70)",
      "COMMIT",
      "PRAGMA defer_foreign_keys",
      "SELECT id, pid FROM ci ORDER BY id",
      // 6. Triggers + OR REPLACE + OR IGNORE interactions.
      "CREATE TABLE tlog(msg TEXT)",
      "CREATE TABLE tp(id INTEGER PRIMARY KEY, v TEXT)",
      "CREATE TABLE tc(id INTEGER PRIMARY KEY, pid INT REFERENCES tp(id) ON DELETE CASCADE)",
      "CREATE TRIGGER tp_bd BEFORE DELETE ON tp BEGIN INSERT INTO tlog VALUES('tp_bd:'||OLD.id); "
      "END",
      "CREATE TRIGGER tp_ad AFTER DELETE ON tp BEGIN INSERT INTO tlog VALUES('tp_ad:'||OLD.id); "
      "END",
      "CREATE TRIGGER tc_bd BEFORE DELETE ON tc BEGIN INSERT INTO tlog VALUES('tc_bd:'||OLD.id); "
      "END",
      "CREATE TRIGGER tc_ad AFTER DELETE ON tc BEGIN INSERT INTO tlog VALUES('tc_ad:'||OLD.id); "
      "END",
      "INSERT INTO tp VALUES (1, 'a'), (2, 'b')",
      "INSERT INTO tc VALUES (10, 1), (20, 2)",
      "DELETE FROM tp WHERE id = 1",
      "INSERT OR REPLACE INTO tp VALUES (2, 'b2')",
      "SELECT msg FROM tlog ORDER BY rowid",
      "SELECT id FROM tc ORDER BY id",
      "INSERT OR IGNORE INTO tc VALUES (30, 999)",
      // 7. PRAGMA foreign_key_check & error paths.
      "PRAGMA foreign_keys = OFF",
      "CREATE TABLE chk_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE chk_c(id INTEGER PRIMARY KEY, a INT REFERENCES chk_p(id), b INT REFERENCES "
      "no_such_p(id))",
      "INSERT INTO chk_p VALUES (1)",
      "INSERT INTO chk_c VALUES (1, 1, NULL), (2, 999, 888), (3, 1, 777)",
      "PRAGMA foreign_key_check(chk_c)",
      "PRAGMA foreign_key_check",
      "CREATE TABLE bad_fk(a INT, FOREIGN KEY(unknown_col) REFERENCES chk_p)",
      "CREATE TABLE bad_cnt(a INT REFERENCES chk_p(x, y))",
      // 8. Adversarial review regressions verified against pinned SQLite 3.54.0.
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE adv_p(id INTEGER PRIMARY KEY)",
      "CREATE TABLE adv_c(id INTEGER PRIMARY KEY, pid INT REFERENCES adv_p(id))",
      "INSERT INTO adv_p VALUES (1)",
      "INSERT INTO adv_c VALUES (2, 1)",
      "INSERT OR FAIL INTO adv_c VALUES (1, 999), (2, 1)",
      "SELECT id, pid FROM adv_c ORDER BY id",
      "CREATE TABLE adv_pk(k TEXT, PRIMARY KEY(k COLLATE NOCASE))",
      "CREATE TABLE adv_pkc(fk TEXT REFERENCES adv_pk)",
      "INSERT INTO adv_pk VALUES ('Hello')",
      "INSERT INTO adv_pkc VALUES ('HELLO')",
      "PRAGMA foreign_key_check(adv_pkc)",
      "CREATE TABLE adv_rp(k TEXT UNIQUE)",
      "CREATE TABLE adv_rc(fk REAL REFERENCES adv_rp(k))",
      "INSERT INTO adv_rp VALUES ('1.0')",
      "INSERT INTO adv_rc VALUES (1.0)",
      "PRAGMA foreign_key_check(adv_rc)",
      "CREATE TABLE adv_np(k INT)",
      "CREATE TABLE adv_nc(id INTEGER PRIMARY KEY, fk INT REFERENCES adv_np(k))",
      "DELETE FROM adv_nc",
      "INSERT INTO adv_np VALUES (1)",
      "CREATE VIEW adv_v AS SELECT 1 AS id",
      "CREATE TABLE adv_vc(pid INT REFERENCES adv_v(id))",
      "PRAGMA foreign_key_check(adv_vc)",
      "CREATE TABLE adv_e(a INT, FOREIGN KEY(a COLLATE nocase ASC) REFERENCES adv_p(id DESC))",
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
            "foreign-keys differential ok mismatch at #" + std::to_string(idx) + " (" + sql +
            "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"foreign-keys differential autocommit mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      if (modern_outcome.ok && modern_outcome.rows != sqlite_outcome.rows) {
        throw std::runtime_error{"foreign-keys differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + ")"};
      }
      const bool is_dml =
          sql.starts_with("INSERT") || sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (modern_outcome.ok && is_dml && modern_outcome.changes != sqlite_outcome.changes) {
        throw std::runtime_error{"foreign-keys differential changes mismatch at #" +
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

  // Reverse interoperability: pinned SQLite creates tables with FKs, Modern opens & enforces them,
  // and pinned SQLite verifies integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "PRAGMA foreign_keys = ON;"
                  "CREATE TABLE rp(id INTEGER PRIMARY KEY);"
                  "CREATE TABLE rc(id INTEGER PRIMARY KEY, pid INT REFERENCES rp(id) ON DELETE "
                  "CASCADE);"
                  "INSERT INTO rp VALUES (1), (2);"
                  "INSERT INTO rc VALUES (10, 1), (20, 2);");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    ExecuteModern(modern, "PRAGMA foreign_keys = ON");
    ExecuteModern(modern, "DELETE FROM rp WHERE id = 1");
    ExecuteModern(modern, "INSERT INTO rc VALUES (21, 2)");
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||pid,',') FROM (SELECT id, pid FROM "
                  "rc ORDER BY id)") != "20:2,21:2") {
      throw std::runtime_error{"foreign-keys reverse interop rows mismatch"};
    }
  }
}

void VerifyUpsertReturningStrictDifferential(const std::filesystem::path& modern_path,
                                             const std::filesystem::path& sqlite_path,
                                             const std::filesystem::path& sqlite_created_path) {
  const std::vector<std::string> statements{
      // 1. STRICT table creation & runtime type enforcement.
      "CREATE TABLE bad_no_type(a) STRICT",
      "CREATE TABLE bad_type(a VARCHAR(10)) STRICT",
      "CREATE TABLE st(id INTEGER PRIMARY KEY, i INT, r REAL, t TEXT, b BLOB, a ANY) STRICT",
      "INSERT INTO st VALUES (1, '42', 3, 99, X'ABCD', '123')",
      "INSERT INTO st VALUES (2, 42.0, '2.5', 1.5, NULL, 456)",
      "SELECT id, typeof(i), i, typeof(r), r, typeof(t), t, typeof(b), typeof(a), a FROM st "
      "ORDER BY id",
      "INSERT INTO st(id, i) VALUES (3, 'not_int')",
      "INSERT OR IGNORE INTO st(id, i) VALUES (3, 'not_int')",
      "INSERT INTO st(id, r) VALUES (3, 'not_real')",
      "INSERT INTO st(id, t) VALUES (3, X'0102')",
      "INSERT INTO st(id, b) VALUES (3, 'not_blob')",
      "UPDATE st SET i = 'bad' WHERE id = 1",
      "CREATE TABLE spk(k INT PRIMARY KEY, v TEXT) STRICT",
      "INSERT INTO spk VALUES (NULL, 'x')",
      "INSERT INTO spk VALUES (1, 'ok')",
      // 2. UPSERT: DO NOTHING, DO UPDATE with excluded.*, AS alias, WHERE, chained clauses.
      "CREATE TABLE kv(k TEXT PRIMARY KEY, v INT, hits INT DEFAULT 1)",
      "INSERT INTO kv VALUES ('a', 10, 1), ('b', 20, 1)",
      "INSERT INTO kv VALUES ('a', 99, 1), ('c', 30, 1) ON CONFLICT DO NOTHING",
      "SELECT k, v, hits FROM kv ORDER BY k",
      "INSERT INTO kv AS cur VALUES ('a', 5, 1), ('b', 100, 1), ('d', 40, 1) "
      "ON CONFLICT(k) DO UPDATE SET v = cur.v + excluded.v, hits = cur.hits + 1 "
      "WHERE excluded.v > cur.v",
      "SELECT k, v, hits FROM kv ORDER BY k",
      "CREATE TABLE items(id INTEGER PRIMARY KEY, code TEXT UNIQUE, qty INT)",
      "INSERT INTO items VALUES (1, 'X', 10), (2, 'Y', 20)",
      "INSERT INTO items VALUES (1, 'Z', 5), (3, 'Y', 99), (4, 'W', 40) "
      "ON CONFLICT(id) DO UPDATE SET qty = items.qty + excluded.qty "
      "ON CONFLICT(code) DO NOTHING",
      "SELECT id, code, qty FROM items ORDER BY id",
      "CREATE TABLE comp(id INTEGER PRIMARY KEY, a INT, b TEXT COLLATE NOCASE, cnt INT, "
      "UNIQUE(a, b))",
      "INSERT INTO comp VALUES (1, 10, 'Hello', 1)",
      "INSERT INTO comp VALUES (2, 10, 'HELLO', 5), (3, 20, 'World', 1) "
      "ON CONFLICT(b COLLATE nocase, a) DO UPDATE SET cnt = comp.cnt + excluded.cnt",
      "SELECT id, a, b, cnt FROM comp ORDER BY id",
      "CREATE TABLE plain(a INT, b INT)",
      "INSERT INTO plain VALUES (1, 2) ON CONFLICT(a) DO NOTHING",
      // 3. STRICT + UPSERT interaction: datatype error must NOT trigger ON CONFLICT DO NOTHING!
      "INSERT INTO spk VALUES (1, X'01') ON CONFLICT(k) DO NOTHING",
      // 4. RETURNING on INSERT, UPDATE, DELETE, UPSERT, views, and error boundaries.
      "CREATE TABLE rt(id INTEGER PRIMARY KEY, name TEXT, score INT DEFAULT 10)",
      "INSERT INTO rt(name) VALUES ('a'), ('b') RETURNING id, name AS label, score * 2",
      "UPDATE rt SET score = score + 5 RETURNING *",
      "INSERT INTO rt VALUES (1, 'ig', 100), (2, 'skip', 5), (3, 'c', 30) "
      "ON CONFLICT(id) DO UPDATE SET score = excluded.score WHERE excluded.score > rt.score "
      "RETURNING id, name, score",
      "DELETE FROM rt WHERE id <= 2 RETURNING id, name, (SELECT COUNT(*) FROM rt)",
      "CREATE VIEW rtv AS SELECT id, name FROM rt",
      "CREATE TRIGGER rtv_ins INSTEAD OF INSERT ON rtv BEGIN "
      "INSERT INTO rt(id, name, score) VALUES (NEW.id, NEW.name, 77); END",
      "INSERT INTO rtv VALUES (20, 'vrow') RETURNING id, name",
      "SELECT id, name, score FROM rt ORDER BY id",
      "INSERT INTO rt VALUES (30, 'x', 1) RETURNING rt.*",
      "INSERT INTO rt VALUES (30, 'x', 1) RETURNING COUNT(*)",
      "INSERT INTO rt VALUES (30, 'x', 1) RETURNING sum(score) OVER ()",
      "CREATE TRIGGER bad_ret AFTER INSERT ON rt BEGIN INSERT INTO rt VALUES (99, 'z', 1) "
      "RETURNING id; END",
      // 5. Adversarial review differential parity suite (C1-C7, H1-H5, M2).
      "CREATE TABLE adv_s(id INTEGER PRIMARY KEY, x INT, CHECK(x > -999999)) STRICT",
      "INSERT INTO adv_s VALUES (1, 10), (2, 20)",
      "BEGIN",
      "UPDATE adv_s SET x = CASE WHEN id = 1 THEN 100 ELSE 'bad' END",
      "SELECT id, x FROM adv_s ORDER BY id",
      "COMMIT",
      "CREATE TABLE adv_sn(a INT NOT NULL, b INT) STRICT",
      "INSERT OR IGNORE INTO adv_sn VALUES (NULL, 'bad')",
      "CREATE TABLE adv_ord(id INTEGER PRIMARY KEY, code TEXT UNIQUE, val INT)",
      "INSERT INTO adv_ord VALUES (1, 'A', 10), (2, 'B', 20)",
      "INSERT INTO adv_ord VALUES (1, 'B', 99) "
      "ON CONFLICT(code) DO UPDATE SET val = 200 ON CONFLICT(id) DO UPDATE SET val = 100",
      "SELECT id, code, val FROM adv_ord ORDER BY id",
      "INSERT INTO adv_ord VALUES (1, 'B', 99) ON CONFLICT(code) DO UPDATE SET val = 300",
      "SELECT id, code, val FROM adv_ord ORDER BY id",
      "CREATE TABLE adv_excl(id INTEGER PRIMARY KEY, v TEXT)",
      "INSERT INTO adv_excl VALUES (1, 'old')",
      "INSERT INTO adv_excl VALUES ('1', 'x') ON CONFLICT(id) DO UPDATE SET v = "
      "typeof(excluded.id)",
      "SELECT id, v FROM adv_excl",
      "CREATE TABLE adv_rid(id INTEGER PRIMARY KEY, code TEXT UNIQUE, v INT)",
      "INSERT INTO adv_rid VALUES (1, 'A', 10)",
      "INSERT INTO adv_rid(code, v) VALUES ('A', 20) ON CONFLICT(code) DO UPDATE SET v = "
      "excluded.id",
      "SELECT id, code, v FROM adv_rid",
      "CREATE TABLE adv_chk(a INT UNIQUE, CHECK(rowid > 0))",
      "INSERT INTO adv_chk VALUES (10)",
      "INSERT INTO adv_chk VALUES (10) ON CONFLICT(a) DO NOTHING",
      "CREATE TABLE adv_nnr(id INTEGER PRIMARY KEY, x INT NOT NULL ON CONFLICT REPLACE DEFAULT 42)",
      "INSERT INTO adv_nnr VALUES (1, 10)",
      "INSERT INTO adv_nnr VALUES (1, NULL) ON CONFLICT(id) DO UPDATE SET x = excluded.x",
      "SELECT id, x FROM adv_nnr",
      "CREATE TABLE adv_orr(id INTEGER PRIMARY KEY, x INT NOT NULL DEFAULT 5)",
      "INSERT INTO adv_orr VALUES (1, 10)",
      "INSERT OR REPLACE INTO adv_orr VALUES (1, NULL) ON CONFLICT(id) DO NOTHING",
      "SELECT id, x FROM adv_orr",
      "CREATE TABLE adv_ret(id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE, n INT)",
      "INSERT INTO adv_ret VALUES (1, 'Alice', 10)",
      "DELETE FROM adv_ret WHERE id = 1 RETURNING rowid, name = 'alice', n = '10', (SELECT "
      "COUNT(*) FROM adv_ret)",
      "CREATE TABLE adv_mm(id INTEGER PRIMARY KEY, a INT, b INT)",
      "INSERT INTO adv_mm VALUES (1, 3, 7) RETURNING min(a, b), max(a, b)",
      "INSERT INTO adv_mm VALUES (2, 1, 2) RETURNING count(*) IS NOT NULL",
      "DELETE FROM adv_mm WHERE id = 1 RETURNING (SELECT id FROM adv_mm WHERE id = 1) IS NULL",
      "CREATE TABLE adv_sb(id INTEGER PRIMARY KEY, x INT) STRICT",
      "CREATE TRIGGER adv_sb_bi BEFORE INSERT ON adv_sb BEGIN SELECT RAISE(IGNORE); END",
      "INSERT INTO adv_sb VALUES (1, 'bad')",
      "CREATE TABLE adv_dv(a INT PRIMARY KEY DEFAULT 1)",
      "INSERT INTO adv_dv DEFAULT VALUES ON CONFLICT DO NOTHING",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id) DO UPDATE SET val = sum(val)",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id) DO UPDATE SET val = count(*) OVER ()",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id) WHERE nonexistent = 1 DO NOTHING",
      "INSERT INTO adv_ord VALUES (9, 'X', 1) ON CONFLICT(id) DO UPDATE SET val = 1 WHERE "
      "nonexistent = 1",
      "INSERT INTO adv_ord VALUES (1, 'X', 1) ON CONFLICT(id COLLATE nocase) DO NOTHING",
      "CREATE TABLE adv_qp(a INT, b INT)",
      "CREATE UNIQUE INDEX adv_qp_u ON adv_qp(\"a\")",
      "INSERT INTO adv_qp VALUES (1, 2)",
      "INSERT INTO adv_qp VALUES (1, 3) ON CONFLICT(a) WHERE b > 0 DO NOTHING",
      "SELECT a, b FROM adv_qp",
      "PRAGMA foreign_keys = ON",
      "CREATE TABLE adv_fkp(id INTEGER PRIMARY KEY)",
      "CREATE TABLE adv_fkc(id INTEGER PRIMARY KEY, pid INT REFERENCES adv_fkp(id) ON DELETE "
      "CASCADE)",
      "INSERT INTO adv_fkp VALUES (1)",
      "INSERT INTO adv_fkc VALUES (10, 1)",
      "DELETE FROM adv_fkp WHERE id = 1 RETURNING id, (SELECT COUNT(*) FROM adv_fkc)",
      "CREATE TABLE adv_bd(id INTEGER PRIMARY KEY, x INT)",
      "INSERT INTO adv_bd VALUES (1, 10)",
      "CREATE TRIGGER adv_bd_tr BEFORE DELETE ON adv_bd BEGIN UPDATE adv_bd SET x = 99 WHERE id = "
      "OLD.id; END",
      "DELETE FROM adv_bd WHERE id = 1 RETURNING id, x",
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
            "upsert-returning-strict differential ok mismatch at #" + std::to_string(idx) + " (" +
            sql + "): modern=" + (modern_outcome.ok ? "ok" : ("err:" + modern_outcome.error)) +
            " sqlite=" + (sqlite_outcome.ok ? "ok" : ("err:" + sqlite_outcome.error))};
      }
      if (modern_outcome.autocommit != sqlite_outcome.autocommit) {
        throw std::runtime_error{"upsert-returning-strict differential autocommit mismatch at #" +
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
        throw std::runtime_error{"upsert-returning-strict differential rows mismatch at #" +
                                 std::to_string(idx) + " (" + sql + "): modern=" + mrows +
                                 " sqlite=" + srows};
      }
      const bool is_dml =
          sql.starts_with("INSERT") || sql.starts_with("UPDATE") || sql.starts_with("DELETE");
      if (modern_outcome.ok && is_dml && modern_outcome.changes != sqlite_outcome.changes) {
        throw std::runtime_error{"upsert-returning-strict differential changes mismatch at #" +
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

  // Reverse interoperability: SQLite creates STRICT table, Modern runs UPSERT + RETURNING,
  // SQLite verifies integrity_check and final state.
  {
    const Database sqlite{sqlite_created_path, kCreateFlags};
    ExecuteSqlite(sqlite.get(),
                  "CREATE TABLE rst(id INTEGER PRIMARY KEY, val INT) STRICT;"
                  "INSERT INTO rst VALUES (1, 10);");
  }
  {
    modern_sqlite::WriteSession modern =
        TakeValue(modern_sqlite::WriteSession::Open(sqlite_created_path.string()));
    auto prep = TakeValue(modern.Prepare(modern_sqlite::Utf8View{
        "INSERT INTO rst VALUES (1, 5), (2, 20) "
        "ON CONFLICT(id) DO UPDATE SET val = rst.val + excluded.val RETURNING *"}));
    std::vector<std::string> returned;
    while (true) {
      const auto step = TakeValue(prep.statement->Step());
      if (step == modern_sqlite::WriteStep::Done) {
        break;
      }
      const auto r = prep.statement->row();
      returned.push_back(FormatModernCell(r[0]) + "|" + FormatModernCell(r[1]));
    }
    if (const auto fin = prep.statement->Finalize(); !fin.has_value()) {
      throw std::runtime_error{fin.error().ToString()};
    }
    if (returned != (std::vector<std::string>{"I:1|I:15", "I:2|I:20"})) {
      throw std::runtime_error{"upsert-returning-strict reverse interop returning mismatch"};
    }
  }
  {
    const Database sqlite{sqlite_created_path, kReadOnlyFlags};
    VerifyIntegrity(sqlite.get());
    if (QueryText(sqlite.get(),
                  "SELECT group_concat(id||':'||val,',') FROM (SELECT id, val FROM "
                  "rst ORDER BY id)") != "1:15,2:20") {
      throw std::runtime_error{"upsert-returning-strict reverse interop rows mismatch"};
    }
  }
}

}  // namespace modern_sqlite::write_compat_support
