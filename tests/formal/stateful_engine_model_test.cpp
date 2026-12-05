#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::formal_test {
namespace {

// ============================================================================
// Executable Abstract Machine (Specification Model) for Full Engine State
// Models:
//  - Parent table p(id INTEGER PRIMARY KEY, code INT UNIQUE, val INT CHECK(val >= 0))
//  - Child table c(cid INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE CASCADE, tag TEXT)
//  - Trigger audit table log(seq INTEGER PRIMARY KEY AUTOINCREMENT, evt TEXT)
//  - Explicit BEGIN / COMMIT / ROLLBACK + nested SAVEPOINT / RELEASE / ROLLBACK TO
//  - INSERT / INSERT OR IGNORE / INSERT OR REPLACE / UPSERT ON CONFLICT DO UPDATE
//  - UPDATE / DELETE + FOREIGN KEY ON DELETE CASCADE + AFTER triggers
//  - File persistence across close & reopen in both DELETE journal and WAL modes
// ============================================================================

struct ParentRow {
  std::int64_t id = 0;
  std::optional<std::int64_t> code;
  std::int64_t val = 0;

  bool operator==(const ParentRow&) const noexcept = default;
};

struct ChildRow {
  std::int64_t cid = 0;
  std::optional<std::int64_t> pid;
  std::string tag;

  bool operator==(const ChildRow&) const noexcept = default;
};

struct DbSnapshot {
  std::map<std::int64_t, ParentRow> parents;
  std::map<std::int64_t, ChildRow> children;
  std::vector<std::pair<std::int64_t, std::string>> logs;
  std::int64_t next_log_seq = 1;
};

struct SavepointEntry {
  std::string name;
  DbSnapshot saved;
};

struct EngineSpecModel {
  DbSnapshot current;
  std::optional<DbSnapshot> tx_start;
  std::vector<SavepointEntry> savepoints;
  bool in_explicit_tx = false;

  void PushLog(const std::string& evt) { current.logs.emplace_back(current.next_log_seq++, evt); }

  void Begin() {
    in_explicit_tx = true;
    tx_start = current;
    savepoints.clear();
  }

  void Commit() {
    in_explicit_tx = false;
    tx_start.reset();
    savepoints.clear();
  }

  void Rollback() {
    if (tx_start.has_value()) {
      current = *tx_start;
    }
    in_explicit_tx = false;
    tx_start.reset();
    savepoints.clear();
  }

  void Savepoint(const std::string& name) {
    if (!in_explicit_tx && !tx_start.has_value()) {
      tx_start = current;
    }
    savepoints.push_back(SavepointEntry{.name = name, .saved = current});
  }

  void Release(const std::string& name) {
    for (std::size_t i = savepoints.size(); i > 0U; --i) {
      if (savepoints[i - 1U].name == name) {
        savepoints.resize(i - 1U);
        break;
      }
    }
    if (!in_explicit_tx && savepoints.empty()) {
      tx_start.reset();
    }
  }

  void RollbackTo(const std::string& name) {
    for (std::size_t i = savepoints.size(); i > 0U; --i) {
      if (savepoints[i - 1U].name == name) {
        current = savepoints[i - 1U].saved;
        savepoints.resize(i);
        break;
      }
    }
  }

  [[nodiscard]] std::optional<std::int64_t> FindParentByCode(std::int64_t code) const {
    for (const auto& [id, row] : current.parents) {
      if (row.code.has_value() && *row.code == code) {
        return id;
      }
    }
    return std::nullopt;
  }

  void DeleteParentCascade(std::int64_t id) {
    if (current.parents.erase(id) == 0U) {
      return;
    }
    PushLog("del_p:" + std::to_string(id));
    for (auto it = current.children.begin(); it != current.children.end();) {
      if (it->second.pid.has_value() && *it->second.pid == id) {
        it = current.children.erase(it);
      } else {
        ++it;
      }
    }
  }

  // Returns true if statement succeeds, false if constraint error (statement rolled back).
  bool InsertParent(std::int64_t id, std::optional<std::int64_t> code, std::int64_t val,
                    std::string_view conflict_mode) {
    const DbSnapshot before = current;
    if (val < 0) {
      if (conflict_mode == "IGNORE") {
        return true;
      }
      current = before;
      return false;
    }
    const bool id_conflict = current.parents.contains(id);
    const auto code_conflict_id = code.has_value() ? FindParentByCode(*code) : std::nullopt;
    if (id_conflict || code_conflict_id.has_value()) {
      if (conflict_mode == "IGNORE") {
        return true;
      }
      if (conflict_mode == "ABORT") {
        current = before;
        return false;
      }
      if (conflict_mode == "UPSERT") {
        // ON CONFLICT(id) DO UPDATE SET val = excluded.val + 1
        // Primary key (id) is checked first; DO UPDATE keeps existing code unchanged.
        if (id_conflict) {
          current.parents[id].val = val + 1;
          PushLog("upd_p:" + std::to_string(id));
          return true;
        }
        // Code conflict is NOT handled by ON CONFLICT(id)
        current = before;
        return false;
      }
    }
    current.parents[id] = ParentRow{.id = id, .code = code, .val = val};
    PushLog("ins_p:" + std::to_string(id));
    return true;
  }

  bool InsertChild(std::int64_t cid, std::optional<std::int64_t> pid, const std::string& tag) {
    const DbSnapshot before = current;
    if (current.children.contains(cid)) {
      current = before;
      return false;
    }
    if (pid.has_value() && !current.parents.contains(*pid)) {
      current = before;
      return false;
    }
    current.children[cid] = ChildRow{.cid = cid, .pid = pid, .tag = tag};
    return true;
  }

  struct ParentUpdate {
    std::int64_t id = 0;
    std::int64_t new_val = 0;
  };

  bool UpdateParentVal(ParentUpdate upd) {
    const DbSnapshot before = current;
    const auto it = current.parents.find(upd.id);
    if (it == current.parents.end()) {
      return true;
    }
    if (upd.new_val < 0) {
      current = before;
      return false;
    }
    it->second.val = upd.new_val;
    PushLog("upd_p:" + std::to_string(upd.id));
    return true;
  }
};

struct TempFileGuard {
  std::filesystem::path path;
  ~TempFileGuard() noexcept {
    try {
      std::error_code ec;
      std::filesystem::remove(path, ec);
      std::filesystem::remove(path.string() + "-journal", ec);
      std::filesystem::remove(path.string() + "-wal", ec);
      std::filesystem::remove(path.string() + "-shm", ec);
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }
};

Status TryExec(WriteSession& session, std::string_view sql) {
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
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::kDone) {
      return {};
    }
  }
}

void MustExec(WriteSession& session, std::string_view sql) {
  const Status st = TryExec(session, sql);
  ASSERT_TRUE(st.has_value()) << sql << " -> " << st.error().message();
}

void VerifyMatchesModel(WriteSession& session, const EngineSpecModel& model,
                        std::string_view context) {
  // 1. Check parent table exact state
  {
    auto prep = session.Prepare(Utf8View{"SELECT id, code, val FROM p ORDER BY id;"});
    ASSERT_TRUE(prep.has_value()) << context;
    ASSERT_TRUE(prep->statement.has_value()) << context;
    auto& stmt = prep->statement.value();
    std::map<std::int64_t, ParentRow> actual;
    while (true) {
      auto st = stmt.Step();
      ASSERT_TRUE(st.has_value()) << context << ": " << st.error().message();
      if (*st == WriteStep::kDone) {
        break;
      }
      const auto row = stmt.row();
      ASSERT_EQ(3U, row.size());
      ParentRow pr;
      pr.id = row[0].integer_value().value_or(-1);
      if (row[1].type() != SqlValueType::kNull) {
        pr.code = row[1].integer_value();
      }
      pr.val = row[2].integer_value().value_or(-1);
      actual[pr.id] = pr;
    }
    ASSERT_EQ(model.current.parents, actual) << context;
  }

  // 2. Check child table exact state
  {
    auto prep = session.Prepare(Utf8View{"SELECT cid, pid, tag FROM c ORDER BY cid;"});
    ASSERT_TRUE(prep.has_value()) << context;
    ASSERT_TRUE(prep->statement.has_value()) << context;
    auto& stmt = prep->statement.value();
    std::map<std::int64_t, ChildRow> actual;
    while (true) {
      auto st = stmt.Step();
      ASSERT_TRUE(st.has_value()) << context << ": " << st.error().message();
      if (*st == WriteStep::kDone) {
        break;
      }
      const auto row = stmt.row();
      ASSERT_EQ(3U, row.size());
      ChildRow cr;
      cr.cid = row[0].integer_value().value_or(-1);
      if (row[1].type() != SqlValueType::kNull) {
        cr.pid = row[1].integer_value();
      }
      const auto tv = row[2].text_value();
      ASSERT_TRUE(tv.has_value());
      cr.tag = std::string{tv->bytes()};
      actual[cr.cid] = std::move(cr);
    }
    ASSERT_EQ(model.current.children, actual) << context;
  }

  // 3. Check trigger audit log exact state
  {
    auto prep = session.Prepare(Utf8View{"SELECT seq, evt FROM log ORDER BY seq;"});
    ASSERT_TRUE(prep.has_value()) << context;
    ASSERT_TRUE(prep->statement.has_value()) << context;
    auto& stmt = prep->statement.value();
    std::vector<std::pair<std::int64_t, std::string>> actual;
    while (true) {
      auto st = stmt.Step();
      ASSERT_TRUE(st.has_value()) << context << ": " << st.error().message();
      if (*st == WriteStep::kDone) {
        break;
      }
      const auto row = stmt.row();
      ASSERT_EQ(2U, row.size());
      const auto tv = row[1].text_value();
      ASSERT_TRUE(tv.has_value());
      actual.emplace_back(row[0].integer_value().value_or(-1), std::string{tv->bytes()});
    }
    ASSERT_EQ(model.current.logs, actual) << context;
  }

  // 4. PRAGMA integrity_check == 'ok' and PRAGMA foreign_key_check is empty
  {
    auto prep = session.Prepare(Utf8View{"PRAGMA integrity_check;"});
    ASSERT_TRUE(prep.has_value());
    ASSERT_TRUE(prep->statement.has_value());
    auto& stmt = prep->statement.value();
    auto st = stmt.Step();
    ASSERT_TRUE(st.has_value() && *st == WriteStep::kRow);
    const auto tv = stmt.row()[0].text_value();
    ASSERT_TRUE(tv.has_value());
    ASSERT_EQ("ok", tv->bytes()) << context;
  }
  {
    auto prep = session.Prepare(Utf8View{"PRAGMA foreign_key_check;"});
    ASSERT_TRUE(prep.has_value());
    ASSERT_TRUE(prep->statement.has_value());
    auto st = prep->statement.value().Step();
    ASSERT_TRUE(st.has_value() && *st == WriteStep::kDone) << "FK violation at " << context;
  }
}

void RunStatefulModelSuite(bool use_wal, bool file_backed, std::uint64_t seed) {
  std::optional<TempFileGuard> guard;
  std::string path = ":memory:";
  if (file_backed) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    guard.emplace(TempFileGuard{
        .path = std::filesystem::temp_directory_path() /
                ("modern_sqlite_formal_stateful_" + std::to_string(seed) + "_" +
                 std::to_string(stamp) + ".db"),
    });
    path = guard->path.string();
  }

  const auto open_session = [&]() -> WriteSession {
    auto res = WriteSession::Open(path);
    EXPECT_TRUE(res.has_value());
    WriteSession s = std::move(*res);
    MustExec(s, "PRAGMA foreign_keys = ON;");
    return s;
  };

  WriteSession session = open_session();
  if (file_backed && use_wal) {
    MustExec(session, "PRAGMA journal_mode = WAL;");
  }
  MustExec(session,
           "CREATE TABLE p(id INTEGER PRIMARY KEY, code INT UNIQUE, val INT CHECK(val >= 0));");
  MustExec(session,
           "CREATE TABLE c(cid INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE CASCADE, "
           "tag TEXT);");
  MustExec(session, "CREATE TABLE log(seq INTEGER PRIMARY KEY AUTOINCREMENT, evt TEXT);");
  MustExec(session,
           "CREATE TRIGGER tr_ins_p AFTER INSERT ON p BEGIN "
           "  INSERT INTO log(evt) VALUES('ins_p:' || NEW.id); "
           "END;");
  MustExec(session,
           "CREATE TRIGGER tr_upd_p AFTER UPDATE ON p BEGIN "
           "  INSERT INTO log(evt) VALUES('upd_p:' || NEW.id); "
           "END;");
  MustExec(session,
           "CREATE TRIGGER tr_del_p AFTER DELETE ON p BEGIN "
           "  INSERT INTO log(evt) VALUES('del_p:' || OLD.id); "
           "END;");

  EngineSpecModel model;
  std::mt19937_64 rng{seed};
  const std::array<std::string, 3> sp_names = {"sp1", "sp2", "sp3"};

  for (int step = 0; step < 320; ++step) {
    const int op = static_cast<int>(rng() % 100U);
    if (op < 28) {
      // INSERT into parent (ABORT, IGNORE, or UPSERT)
      const auto id = static_cast<std::int64_t>((rng() % 18U) + 1U);
      const std::optional<std::int64_t> code =
          (rng() % 4U == 0U) ? std::nullopt : std::optional{static_cast<std::int64_t>(rng() % 15U)};
      const auto val = static_cast<std::int64_t>(rng() % 14U) - 2;  // includes negative CHECK fail
      const int mode_pick = static_cast<int>(rng() % 3U);
      const std::string code_sql = code.has_value() ? std::to_string(*code) : "NULL";
      std::string sql;
      std::string_view mode_name;
      if (mode_pick == 0) {
        sql = "INSERT INTO p VALUES(" + std::to_string(id) + "," + code_sql + "," +
              std::to_string(val) + ");";
        mode_name = "ABORT";
      } else if (mode_pick == 1) {
        sql = "INSERT OR IGNORE INTO p VALUES(" + std::to_string(id) + "," + code_sql + "," +
              std::to_string(val) + ");";
        mode_name = "IGNORE";
      } else {
        sql = "INSERT INTO p VALUES(" + std::to_string(id) + "," + code_sql + "," +
              std::to_string(val) + ") ON CONFLICT(id) DO UPDATE SET val = excluded.val + 1;";
        mode_name = "UPSERT";
      }
      const bool expected_ok = model.InsertParent(id, code, val, mode_name);
      const Status actual = TryExec(session, sql);
      ASSERT_EQ(expected_ok, actual.has_value())
          << "step=" << step << " sql=" << sql
          << (actual.has_value() ? "" : (" err=" + std::string{actual.error().message()}));
    } else if (op < 46) {
      // INSERT into child (tests FK enforcement!)
      const auto cid = static_cast<std::int64_t>((rng() % 25U) + 1U);
      const std::optional<std::int64_t> pid =
          (rng() % 5U == 0U) ? std::nullopt
                             : std::optional{static_cast<std::int64_t>((rng() % 20U) + 1U)};
      const std::string tag = "t" + std::to_string(step);
      const std::string pid_sql = pid.has_value() ? std::to_string(*pid) : "NULL";
      std::string sql = "INSERT INTO c VALUES(";
      sql += std::to_string(cid);
      sql += ',';
      sql += pid_sql;
      sql += ",'";
      sql += tag;
      sql += "');";
      const bool expected_ok = model.InsertChild(cid, pid, tag);
      const Status actual = TryExec(session, sql);
      ASSERT_EQ(expected_ok, actual.has_value()) << "step=" << step << " sql=" << sql;
    } else if (op < 58) {
      // UPDATE parent val (tests CHECK + AFTER UPDATE trigger)
      const auto id = static_cast<std::int64_t>((rng() % 18U) + 1U);
      const auto new_val = static_cast<std::int64_t>(rng() % 14U) - 2;
      const std::string sql = "UPDATE p SET val = " + std::to_string(new_val) +
                              " WHERE id = " + std::to_string(id) + ";";
      const bool expected_ok = model.UpdateParentVal({.id = id, .new_val = new_val});
      const Status actual = TryExec(session, sql);
      ASSERT_EQ(expected_ok, actual.has_value()) << "step=" << step << " sql=" << sql;
    } else if (op < 70) {
      // DELETE parent (tests ON DELETE CASCADE + AFTER DELETE trigger)
      const auto id = static_cast<std::int64_t>((rng() % 18U) + 1U);
      const std::string sql = "DELETE FROM p WHERE id = " + std::to_string(id) + ";";
      model.DeleteParentCascade(id);
      MustExec(session, sql);
    } else if (op < 78) {
      // Explicit transaction control
      if (!model.in_explicit_tx && model.savepoints.empty()) {
        model.Begin();
        MustExec(session, "BEGIN;");
      } else if (model.in_explicit_tx) {
        if (rng() % 2U == 0U) {
          model.Commit();
          MustExec(session, "COMMIT;");
        } else {
          model.Rollback();
          MustExec(session, "ROLLBACK;");
        }
      }
    } else if (op < 92) {
      // Nested SAVEPOINT / RELEASE / ROLLBACK TO
      const int sp_op = static_cast<int>(rng() % 3U);
      if (sp_op == 0 && model.savepoints.size() < 4U) {
        const std::string& name = sp_names[rng() % sp_names.size()];
        model.Savepoint(name);
        MustExec(session, "SAVEPOINT " + name + ";");
      } else if (sp_op == 1 && !model.savepoints.empty()) {
        const std::string name = model.savepoints[rng() % model.savepoints.size()].name;
        model.RollbackTo(name);
        MustExec(session, "ROLLBACK TO SAVEPOINT " + name + ";");
      } else if (!model.savepoints.empty()) {
        const std::string name = model.savepoints[rng() % model.savepoints.size()].name;
        model.Release(name);
        MustExec(session, "RELEASE SAVEPOINT " + name + ";");
      }
    } else if (file_backed && !model.in_explicit_tx && model.savepoints.empty()) {
      // Durability proof: close and reopen database from disk (and optional WAL checkpoint)
      if (use_wal && (rng() % 2U == 0U)) {
        MustExec(session, "PRAGMA wal_checkpoint(TRUNCATE);");
      }
      session = open_session();
    }

    if ((step % 16) == 0 || step == 319) {
      VerifyMatchesModel(session, model, "step=" + std::to_string(step));
    }
  }

  // Finalize any open transaction/savepoints and verify durable reopen
  if (model.in_explicit_tx) {
    model.Commit();
    MustExec(session, "COMMIT;");
  } else {
    while (!model.savepoints.empty()) {
      const std::string name = model.savepoints.front().name;
      model.Release(name);
      MustExec(session, "RELEASE SAVEPOINT " + name + ";");
    }
  }
  VerifyMatchesModel(session, model, "final-before-reopen");
  if (file_backed) {
    session = open_session();
    VerifyMatchesModel(session, model, "final-after-reopen");
  }
}

TEST(FormalStatefulModel, MemoryJournalModeRefinement) {
  RunStatefulModelSuite(/*use_wal=*/false, /*file_backed=*/false, 0x1111222233334444ULL);
}

TEST(FormalStatefulModel, FileDeleteJournalModeAndReopenRefinement) {
  RunStatefulModelSuite(/*use_wal=*/false, /*file_backed=*/true, 0x2222333344445555ULL);
}

TEST(FormalStatefulModel, FileWalModeCheckpointAndReopenRefinement) {
  RunStatefulModelSuite(/*use_wal=*/true, /*file_backed=*/true, 0x3333444455556666ULL);
}

}  // namespace
}  // namespace modern_sqlite::formal_test
