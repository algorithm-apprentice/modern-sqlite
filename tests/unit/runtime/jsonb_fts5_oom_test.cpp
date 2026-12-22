#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
#include "src/runtime/fts5_vtab.hpp"
#include "tests/support/aligned_allocation.hpp"

// NOLINTBEGIN(modernize-use-std-print)
namespace {

bool g_counting = false;
std::size_t g_alloc_index = 0U;
std::optional<std::size_t> g_fail_at;
bool g_oom_triggered = false;

void BeforeAllocation() {
  if (!g_counting) {
    return;
  }
  const std::size_t current = g_alloc_index++;
  if (g_fail_at.has_value() && current == *g_fail_at) {
    g_oom_triggered = true;
    throw std::bad_alloc{};
  }
}

[[nodiscard]] void* Allocate(std::size_t size) {
  BeforeAllocation();
  if (void* ptr = std::malloc(size == 0U ? 1U : size); ptr != nullptr) {
    return ptr;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* AllocateAligned(std::size_t size, std::size_t alignment) {
  BeforeAllocation();
  void* ptr = nullptr;
  if (modern_sqlite::test_support::AllocateAligned(&ptr, alignment,
                                                   size == 0U ? alignment : size) == 0) {
    return ptr;
  }
  throw std::bad_alloc{};
}

struct ScopedOomBudget final {
  explicit ScopedOomBudget(std::size_t fail_index) noexcept {
    g_alloc_index = 0U;
    g_fail_at = fail_index;
    g_oom_triggered = false;
    g_counting = true;
  }
  ~ScopedOomBudget() noexcept {
    g_counting = false;
    g_fail_at.reset();
  }
  ScopedOomBudget(const ScopedOomBudget&) = delete;
  ScopedOomBudget& operator=(const ScopedOomBudget&) = delete;
};

struct SweepCase {
  std::string_view label{};
  std::string_view sql{};
  std::size_t max_points = 0U;
  std::string_view fts5_integrity_table{};
};

[[nodiscard]] modern_sqlite::Status ExecuteScript(modern_sqlite::WriteSession& session,
                                                  std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prep = session.Prepare(modern_sqlite::Utf8View{sql.substr(offset)});
    if (!prep.has_value()) {
      return std::unexpected(std::move(prep.error()));
    }
    if (auto& maybe_stmt = prep->statement; maybe_stmt.has_value()) {
      modern_sqlite::WriteStatement& stmt = *maybe_stmt;
      for (std::size_t i = 0U; i < 256U; ++i) {
        auto step = stmt.Step();
        if (!step.has_value()) {
          [[maybe_unused]] const auto fin = stmt.Finalize();
          return std::unexpected(std::move(step.error()));
        }
        if (*step == modern_sqlite::WriteStep::Done) {
          break;
        }
      }
      if (auto fin = stmt.Finalize(); !fin.has_value()) {
        return std::unexpected(std::move(fin.error()));
      }
    }
    if (prep->next_offset.value() == 0U) {
      break;
    }
    offset += prep->next_offset.value();
  }
  return {};
}

[[nodiscard]] bool ExecNoOom(modern_sqlite::WriteSession& session, std::string_view sql) {
  g_counting = false;
  const auto st = ExecuteScript(session, sql);
  if (!st.has_value()) {
    std::fprintf(stderr, "setup SQL failed (%s): %s\n", std::string{sql}.c_str(),
                 st.error().ToString().c_str());
    return false;
  }
  return true;
}

[[nodiscard]] bool CheckIntegrity(modern_sqlite::WriteSession& session, std::string_view label,
                                  std::string_view fts5_integrity_table = {}) {
  g_counting = false;
  if (!session.autocommit()) {
    const auto rb = ExecuteScript(session, "ROLLBACK;");
    if (!rb.has_value() && !session.autocommit()) {
      std::fprintf(stderr, "[%s] failed to rollback after OOM: %s\n", std::string{label}.c_str(),
                   rb.error().ToString().c_str());
      return false;
    }
  }
  auto prep = session.Prepare(modern_sqlite::Utf8View{"PRAGMA integrity_check;"});
  if (!prep.has_value() || !prep->statement.has_value()) {
    std::fprintf(stderr, "[%s] integrity_check prepare failed\n", std::string{label}.c_str());
    return false;
  }
  modern_sqlite::WriteStatement& stmt = *prep->statement;
  const auto step = stmt.Step();
  if (!step.has_value() || *step != modern_sqlite::WriteStep::Row) {
    std::fprintf(stderr, "[%s] integrity_check step failed\n", std::string{label}.c_str());
    [[maybe_unused]] const auto fin = stmt.Finalize();
    return false;
  }
  const auto text = stmt.row()[0].text_value();
  const bool ok = text.has_value() && text->bytes() == "ok";
  if (!ok) {
    std::fprintf(stderr, "[%s] integrity_check returned non-ok\n", std::string{label}.c_str());
  }
  [[maybe_unused]] const auto fin = stmt.Finalize();
  if (!ok) {
    return false;
  }
  if (!fts5_integrity_table.empty()) {
    const std::string tbl{fts5_integrity_table};
    const auto fts_ok = ExecuteScript(
        session, "INSERT INTO " + tbl + "(" + tbl + ", rank) VALUES('integrity-check', 1);");
    if (!fts_ok.has_value()) {
      std::fprintf(stderr, "[%s] fts5 integrity-check failed after OOM: %s\n",
                   std::string{label}.c_str(), fts_ok.error().ToString().c_str());
      return false;
    }
  }
  return true;
}

// Sweeps OOM directly during Step() + Finalize() of a pre-prepared statement so every execution-
// time allocation inside JSONB / FTS5 is systematically fault-injected (not just Prepare()).
template <typename SetupFn>
[[nodiscard]] bool SweepStepOom(const SweepCase& spec, SetupFn&& setup) {
  std::size_t injected = 0U;
  for (std::size_t fail_at = 0U; fail_at < spec.max_points; ++fail_at) {
    g_counting = false;
    auto opened = modern_sqlite::WriteSession::Open(":memory:");
    if (!opened.has_value()) {
      std::fprintf(stderr, "[%s] failed to open in-memory session\n",
                   std::string{spec.label}.c_str());
      return false;
    }
    modern_sqlite::WriteSession& session = *opened;
    if (!setup(session)) {
      return false;
    }
    auto prep = session.Prepare(modern_sqlite::Utf8View{spec.sql});
    if (!prep.has_value() || !prep->statement.has_value()) {
      std::fprintf(stderr, "[%s] prepare failed: %s\n", std::string{spec.label}.c_str(),
                   prep.has_value() ? "empty statement" : prep.error().ToString().c_str());
      return false;
    }
    modern_sqlite::WriteStatement& stmt = *prep->statement;
    try {
      const ScopedOomBudget budget{fail_at};
      for (std::size_t i = 0U; i < 64U; ++i) {
        const auto step = stmt.Step();
        if (!step.has_value() || *step == modern_sqlite::WriteStep::Done) {
          break;
        }
      }
      [[maybe_unused]] const auto fin = stmt.Finalize();
    } catch (const std::bad_alloc&) {
      g_counting = false;
      std::fprintf(stderr, "[%s] UNCAUGHT std::bad_alloc during Step at allocation #%zu!\n",
                   std::string{spec.label}.c_str(), fail_at);
      return false;
    } catch (...) {
      g_counting = false;
      std::fprintf(stderr, "[%s] UNCAUGHT unknown exception during Step at allocation #%zu!\n",
                   std::string{spec.label}.c_str(), fail_at);
      return false;
    }
    const bool triggered = g_oom_triggered;
    if (!CheckIntegrity(session, spec.label, spec.fts5_integrity_table)) {
      return false;
    }
    if (!triggered) {
      break;
    }
    ++injected;
  }
  if (injected == 0U) {
    std::fprintf(stderr, "[%s] Step OOM sweep never triggered an allocation failure\n",
                 std::string{spec.label}.c_str());
    return false;
  }
  return true;
}

[[nodiscard]] bool TestJsonbCodecAndMutationOom() {
  const auto setup = [](modern_sqlite::WriteSession& db) {
    return ExecNoOom(
        db,
        "CREATE TABLE docs(id INTEGER PRIMARY KEY, j TEXT, b BLOB);"
        "INSERT INTO docs VALUES "
        "(1, '{\"user\":{\"name\":\"alice\",\"tags\":[\"db\",\"sql\",\"fts5\"],\"n\":42}}', "
        "     "
        "jsonb('{\"user\":{\"name\":\"alice\",\"tags\":[\"db\",\"sql\",\"fts5\"],\"n\":42}}')),"
        "(2, '[1,2,3,{\"k\":\"v\\\\\\\"\\\\n\"},true,false,null]', "
        "     jsonb('[1,2,3,{\"k\":\"v\\\\\\\"\\\\n\"},true,false,null]')),"
        "(3, 'not-json', X'7F7F7F00FF');");
  };

  if (!SweepStepOom(SweepCase{.label = "jsonb_encode_decode_step",
                              .sql = "SELECT id, json(b), jsonb(j), json_valid(b, 8), "
                                     "json_extract(b, '$.user.tags[1]'), "
                                     "json(jsonb_set(b, '$.user.score', 99.5)), "
                                     "json(jsonb_patch(b, '{\"extra\":[1,2,3]}')), "
                                     "json(jsonb_remove(b, '$.user.n')) FROM docs ORDER BY id;",
                              .max_points = 96U},
                    setup)) {
    return false;
  }

  if (!SweepStepOom(SweepCase{.label = "jsonb_group_aggregates_step",
                              .sql = "SELECT json(jsonb_group_array(b)), "
                                     "json(jsonb_group_object(id, b)) FROM docs WHERE id <= 2;",
                              .max_points = 80U},
                    setup)) {
    return false;
  }

  return SweepStepOom(SweepCase{.label = "jsonb_tvf_tree_step",
                                .sql = "SELECT d.id, t.fullkey, t.type, t.atom "
                                       "FROM docs d, json_tree(d.b) t WHERE d.id <= 2;",
                                .max_points = 80U},
                      setup);
}

[[nodiscard]] bool TestFts5BinaryLsmOom() {
  const auto setup = [](modern_sqlite::WriteSession& db) {
    return ExecNoOom(
        db,
        "CREATE VIRTUAL TABLE articles USING fts5(title, body, prefix='2 3');"
        "INSERT INTO articles(rowid, title, body) VALUES "
        "(1, 'Modern SQLite Engine', 'ACID B-tree WAL MVCC concurrency and full text search'),"
        "(2, 'JSONB Binary Codec', 'Zero-DOM streaming RFC-8259 parser and JSONB storage'),"
        "(3, 'Crash Recovery', 'Atomic rollback journal and WAL frame checksums');");
  };

  if (!SweepStepOom(SweepCase{.label = "fts5_insert_lsm_step",
                              .sql = "INSERT INTO articles(rowid, title, body) VALUES "
                                     "(4, 'Inverted Index', 'Multi-level LSM segment merging'),"
                                     "(5, 'Query Planner', 'Cost-based join ordering');",
                              .max_points = 96U,
                              .fts5_integrity_table = "articles"},
                    setup)) {
    return false;
  }

  if (!SweepStepOom(SweepCase{.label = "fts5_match_bm25_snippet_step",
                              .sql = "SELECT rowid, bm25(articles), "
                                     "highlight(articles, 1, '[', ']'), "
                                     "snippet(articles, 1, '<', '>', '...', 8) "
                                     "FROM articles WHERE articles MATCH 'WAL OR JSONB OR search*' "
                                     "ORDER BY rank;",
                              .max_points = 96U,
                              .fts5_integrity_table = "articles"},
                    setup)) {
    return false;
  }

  if (!SweepStepOom(SweepCase{.label = "fts5_delete_step",
                              .sql = "DELETE FROM articles WHERE rowid = 2;",
                              .max_points = 80U,
                              .fts5_integrity_table = "articles"},
                    setup)) {
    return false;
  }

  if (!SweepStepOom(
          SweepCase{.label = "fts5_update_replace_in_tx_step",
                    .sql = "UPDATE OR REPLACE articles SET rowid = 3, title = 'Replaced Engine', "
                           "body = 'WAL undo log atomic savepoint rollback' WHERE rowid = 1;",
                    .max_points = 96U,
                    .fts5_integrity_table = "articles"},
          [&](modern_sqlite::WriteSession& db) {
            return setup(db) && ExecNoOom(db, "BEGIN; SAVEPOINT sp_oom;");
          })) {
    return false;
  }

  if (!SweepStepOom(
          SweepCase{.label = "fts5_automerge_sync_step",
                    .sql = "INSERT INTO articles(rowid, title, body) VALUES "
                           "(4, 'Automerge Trigger', 'LSM level merge undo verification');",
                    .max_points = 96U,
                    .fts5_integrity_table = "articles"},
          [&](modern_sqlite::WriteSession& db) {
            return setup(db) &&
                   ExecNoOom(db, "INSERT INTO articles(articles, rank) VALUES('automerge', 2);");
          })) {
    return false;
  }

  if (!SweepStepOom(SweepCase{.label = "fts5_optimize_step",
                              .sql = "INSERT INTO articles(articles) VALUES('optimize');",
                              .max_points = 96U,
                              .fts5_integrity_table = "articles"},
                    setup)) {
    return false;
  }

  if (!SweepStepOom(
          SweepCase{.label = "fts5_create_table_step",
                    .sql = "CREATE VIRTUAL TABLE ft USING fts5(a, b, tokenize='porter unicode61');",
                    .max_points = 80U},
          [](modern_sqlite::WriteSession&) { return true; })) {
    return false;
  }
  return true;
}

[[nodiscard]] modern_sqlite::VirtualTableUpdateRequest MakeFts5InsertReq(
    std::int64_t rowid, std::string_view title, std::string_view body,
    modern_sqlite::VirtualTableConflictAction action =
        modern_sqlite::VirtualTableConflictAction::Abort) {
  modern_sqlite::VirtualTableUpdateRequest req{};
  req.kind = modern_sqlite::VirtualTableUpdateRequest::Kind::Insert;
  req.new_rowid = rowid;
  req.on_conflict = action;
  req.column_values.push_back(modern_sqlite::SqlValue::Text(std::string{title}));
  req.column_values.push_back(modern_sqlite::SqlValue::Text(std::string{body}));
  req.column_values.emplace_back();
  req.column_values.emplace_back();
  return req;
}

[[nodiscard]] modern_sqlite::VirtualTableUpdateRequest MakeFts5CommandReq(
    std::string_view cmd, modern_sqlite::SqlValue rank_arg = {}) {
  modern_sqlite::VirtualTableUpdateRequest req{};
  req.kind = modern_sqlite::VirtualTableUpdateRequest::Kind::Insert;
  req.column_values.emplace_back();
  req.column_values.emplace_back();
  req.column_values.push_back(modern_sqlite::SqlValue::Text(std::string{cmd}));
  req.column_values.push_back(std::move(rank_arg));
  return req;
}

[[nodiscard]] bool VerifyDirectFts5Integrity(modern_sqlite::VirtualTable& tbl,
                                             std::string_view label, std::size_t fail_at) {
  g_counting = false;
  const auto st =
      tbl.Update(MakeFts5CommandReq("integrity-check", modern_sqlite::SqlValue::Integer(1)));
  if (!st.has_value()) {
    std::fprintf(stderr, "[%s] direct integrity-check failed at alloc #%zu: %s\n",
                 std::string{label}.c_str(), fail_at, st.error().ToString().c_str());
    return false;
  }
  const auto cm = tbl.Commit();
  return cm.has_value();
}

// Directly sweeps 100% of execution-time allocations inside Fts5Table undo-log mutations and
// verifies zero-allocation Rollback()/RollbackTo() under ScopedOomBudget{0}.
[[nodiscard]] bool TestFts5UndoLogDirectOom() {
  const auto mod = modern_sqlite::fts5_detail::CreateFts5Module();

  const auto make_seeded_table = [&](bool contentless = false,
                                     bool external =
                                         false) -> std::shared_ptr<modern_sqlite::VirtualTable> {
    g_counting = false;
    std::vector<std::string_view> args = {"title", "body", "prefix='2'"};
    if (contentless) {
      args.push_back("content=''");
    } else if (external) {
      args.push_back("content='ext_src'");
    }
    auto created = mod->Create("main", "t", args);
    if (!created.has_value()) {
      return nullptr;
    }
    auto& tbl = **created;
    if (external) {
      const std::array<std::pair<std::string_view, std::string_view>, 3> seed_docs = {{
          {"alpha one", "alpha shared wal search"},
          {"alpha two", "alpha shared btree page"},
          {"alpha three", "alpha delta pending"},
      }};
      std::vector<modern_sqlite::VirtualTableShadowRow> ext_rows;
      for (std::size_t i = 0U; i < seed_docs.size(); ++i) {
        modern_sqlite::VirtualTableShadowRow row{};
        row.rowid = static_cast<std::int64_t>(i + 1U);
        row.columns.push_back(modern_sqlite::SqlValue::Text(std::string{seed_docs[i].first}));
        row.columns.push_back(modern_sqlite::SqlValue::Text(std::string{seed_docs[i].second}));
        ext_rows.push_back(std::move(row));
      }
      if (!tbl.RefreshExternalContent(true, ext_rows).has_value()) {
        return nullptr;
      }
    }
    if (!tbl.Begin().has_value() ||
        !tbl.Update(MakeFts5InsertReq(1, "alpha one", "alpha shared wal search")).has_value() ||
        !tbl.Update(MakeFts5InsertReq(2, "alpha two", "alpha shared btree page")).has_value() ||
        !tbl.Sync().has_value() || !tbl.Commit().has_value()) {
      return nullptr;
    }
    if (!tbl.Begin().has_value() ||
        !tbl.Update(MakeFts5InsertReq(3, "alpha three", "alpha delta pending")).has_value() ||
        !tbl.Sync().has_value() || !tbl.Commit().has_value()) {
      return nullptr;
    }
    return *created;
  };

  // Part A: Zero-allocation rollback proof (ScopedOomBudget{0}) across DELETE + optimize /
  // rebuild / delete-all / automerge Sync / config / RefreshExternalContent.
  {
    const auto assert_zero_alloc_rb = [&](std::string_view label, modern_sqlite::VirtualTable& tbl,
                                          std::optional<int> sp_id) -> bool {
      {
        const ScopedOomBudget zero_alloc{0U};
        const auto st = sp_id.has_value() ? tbl.RollbackTo(*sp_id) : tbl.Rollback();
        if (!st.has_value()) {
          g_counting = false;
          std::fprintf(stderr, "[%s] zero-alloc rollback returned error: %s\n",
                       std::string{label}.c_str(), st.error().ToString().c_str());
          return false;
        }
        if (g_oom_triggered) {
          g_counting = false;
          std::fprintf(stderr, "[%s] rollback attempted heap allocation!\n",
                       std::string{label}.c_str());
          return false;
        }
      }
      if (sp_id.has_value()) {
        const ScopedOomBudget zero_alloc{0U};
        const auto rb = tbl.Rollback();
        if (!rb.has_value() || g_oom_triggered) {
          g_counting = false;
          std::fprintf(stderr, "[%s] outer zero-alloc Rollback() allocated or failed!\n",
                       std::string{label}.c_str());
          return false;
        }
      }
      return VerifyDirectFts5Integrity(tbl, label, 0U);
    };

    // 1. DELETE (shrinks shared term 'alpha' vector) + optimize + zero-alloc Rollback
    auto t1 = make_seeded_table();
    if (t1 == nullptr || !t1->Begin().has_value() || !t1->Savepoint(1).has_value()) {
      return false;
    }
    modern_sqlite::VirtualTableUpdateRequest del1{};
    del1.kind = modern_sqlite::VirtualTableUpdateRequest::Kind::Delete;
    del1.old_rowid = 1;
    if (!t1->Update(del1).has_value() ||
        !t1->Update(MakeFts5InsertReq(4, "alpha four", "alpha pending")).has_value() ||
        !t1->Update(MakeFts5CommandReq("optimize")).has_value()) {
      return false;
    }
    if (!assert_zero_alloc_rb("zero_alloc_delete_optimize", *t1, 1)) {
      return false;
    }

    // 2. DELETE + rebuild + zero-alloc RollbackTo
    auto t2 = make_seeded_table();
    if (t2 == nullptr || !t2->Begin().has_value() || !t2->Savepoint(1).has_value() ||
        !t2->Update(del1).has_value() || !t2->Update(MakeFts5CommandReq("rebuild")).has_value()) {
      return false;
    }
    if (!assert_zero_alloc_rb("zero_alloc_delete_rebuild", *t2, 1)) {
      return false;
    }

    // 3. Contentless delete + delete-all + zero-alloc RollbackTo
    auto t3 = make_seeded_table(/*contentless=*/true);
    if (t3 == nullptr || !t3->Begin().has_value() || !t3->Savepoint(1).has_value()) {
      return false;
    }
    modern_sqlite::VirtualTableUpdateRequest cl_del{};
    cl_del.kind = modern_sqlite::VirtualTableUpdateRequest::Kind::Insert;
    cl_del.new_rowid = 1;
    cl_del.column_values.push_back(modern_sqlite::SqlValue::Text("alpha one"));
    cl_del.column_values.push_back(modern_sqlite::SqlValue::Text("alpha shared wal search"));
    cl_del.column_values.push_back(modern_sqlite::SqlValue::Text("delete"));
    cl_del.column_values.emplace_back();
    if (!t3->Update(cl_del).has_value() ||
        !t3->Update(MakeFts5CommandReq("delete-all")).has_value()) {
      return false;
    }
    if (!assert_zero_alloc_rb("zero_alloc_contentless_delete_all", *t3, 1)) {
      return false;
    }

    // 4. Automerge Sync (-2) + zero-alloc RollbackTo(-2) + outer zero-alloc Rollback
    auto t4 = make_seeded_table();
    if (t4 == nullptr || !t4->Begin().has_value() ||
        !t4->Update(MakeFts5CommandReq("automerge", modern_sqlite::SqlValue::Integer(2)))
             .has_value() ||
        !t4->Update(del1).has_value() ||
        !t4->Update(MakeFts5InsertReq(4, "alpha four", "automerge trigger")).has_value() ||
        !t4->Savepoint(-2).has_value() || !t4->Sync().has_value()) {
      return false;
    }
    if (!assert_zero_alloc_rb("zero_alloc_sync_automerge", *t4, -2)) {
      return false;
    }

    // 5. External content RefreshExternalContent in-tx + zero-alloc Rollback
    auto t5 = make_seeded_table(/*contentless=*/false, /*external=*/true);
    if (t5 == nullptr || !t5->Begin().has_value()) {
      return false;
    }
    std::vector<modern_sqlite::VirtualTableShadowRow> changed;
    if (!t5->RefreshExternalContent(true, changed).has_value()) {
      return false;
    }
    if (!assert_zero_alloc_rb("zero_alloc_external_refresh", *t5, std::nullopt)) {
      return false;
    }
  }

  // Part B: Complete per-allocation OOM sweep directly on Fts5Table operations (no truncation).
  // Request objects are built before ScopedOomBudget so only Fts5Table methods are faulted.
  const auto sweep_direct = [&](std::string_view label, bool contentless, bool external,
                                auto&& prep_fn, auto&& action_fn) -> bool {
    std::size_t injected = 0U;
    for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
      auto tbl = make_seeded_table(contentless, external);
      if (tbl == nullptr) {
        return false;
      }
      if (!tbl->Begin().has_value() || !tbl->Savepoint(1).has_value()) {
        return false;
      }
      // Establish a long heap-allocated rank config before the sweep to catch P0 #3.
      if (!tbl->Update(MakeFts5CommandReq("rank", modern_sqlite::SqlValue::Text(
                                                      "bm25(1.0, 2.0, 3.0, 4.0, 5.0, 6.0)")))
               .has_value() ||
          !tbl->Update(MakeFts5CommandReq("automerge", modern_sqlite::SqlValue::Integer(2)))
               .has_value() ||
          !tbl->Savepoint(2).has_value()) {
        return false;
      }
      auto prepared_input = prep_fn();
      bool triggered = false;
      try {
        const ScopedOomBudget budget{fail_at};
        [[maybe_unused]] const bool ok = action_fn(*tbl, prepared_input);
        triggered = g_oom_triggered;
      } catch (const std::bad_alloc&) {
        g_counting = false;
        std::fprintf(stderr, "[%s] UNCAUGHT std::bad_alloc at #%zu!\n", std::string{label}.c_str(),
                     fail_at);
        return false;
      }
      // Rollback under zero-alloc budget MUST succeed with zero allocations even after mid-op OOM!
      {
        const ScopedOomBudget zero_alloc{0U};
        const auto rb2 = tbl->RollbackTo(2);
        const auto rb = tbl->Rollback();
        if (!rb2.has_value() || !rb.has_value() || g_oom_triggered) {
          g_counting = false;
          std::fprintf(stderr, "[%s] post-OOM rollback failed or allocated at #%zu!\n",
                       std::string{label}.c_str(), fail_at);
          return false;
        }
      }
      if (!VerifyDirectFts5Integrity(*tbl, label, fail_at)) {
        return false;
      }
      if (!triggered) {
        break;
      }
      ++injected;
    }
    if (injected == 0U) {
      std::fprintf(stderr, "[%s] direct OOM sweep never triggered!\n", std::string{label}.c_str());
      return false;
    }
    return true;
  };

  if (!sweep_direct(
          "direct_update_replace", false, false,
          []() {
            modern_sqlite::VirtualTableUpdateRequest req{};
            req.kind = modern_sqlite::VirtualTableUpdateRequest::Kind::Update;
            req.old_rowid = 1;
            req.new_rowid = 2;
            req.on_conflict = modern_sqlite::VirtualTableConflictAction::Replace;
            req.column_values.push_back(modern_sqlite::SqlValue::Text("alpha replaced"));
            req.column_values.push_back(modern_sqlite::SqlValue::Text("wal undo btree"));
            req.column_values.emplace_back();
            req.column_values.emplace_back();
            return req;
          },
          [](modern_sqlite::VirtualTable& tbl,
             const modern_sqlite::VirtualTableUpdateRequest& req) {
            return tbl.Update(req).has_value();
          })) {
    return false;
  }
  if (!sweep_direct(
          "direct_sync_automerge", false, false,
          []() { return MakeFts5InsertReq(4, "alpha four", "new segment merge"); },
          [](modern_sqlite::VirtualTable& tbl,
             const modern_sqlite::VirtualTableUpdateRequest& req) {
            return tbl.Update(req).has_value() && tbl.Sync().has_value();
          })) {
    return false;
  }
  if (!sweep_direct(
          "direct_optimize_with_pending", false, false,
          []() {
            return std::pair{MakeFts5InsertReq(4, "alpha four", "pending opt"),
                             MakeFts5CommandReq("optimize")};
          },
          [](modern_sqlite::VirtualTable& tbl, const auto& reqs) {
            return tbl.Update(reqs.first).has_value() && tbl.Update(reqs.second).has_value();
          })) {
    return false;
  }
  if (!sweep_direct(
          "direct_rebuild", false, false, []() { return MakeFts5CommandReq("rebuild"); },
          [](modern_sqlite::VirtualTable& tbl,
             const modern_sqlite::VirtualTableUpdateRequest& req) {
            return tbl.Update(req).has_value();
          })) {
    return false;
  }
  if (!sweep_direct(
          "direct_delete_all", true, false, []() { return MakeFts5CommandReq("delete-all"); },
          [](modern_sqlite::VirtualTable& tbl,
             const modern_sqlite::VirtualTableUpdateRequest& req) {
            return tbl.Update(req).has_value();
          })) {
    return false;
  }
  if (!sweep_direct(
          "direct_config_rank", false, false,
          []() {
            return MakeFts5CommandReq(
                "rank", modern_sqlite::SqlValue::Text("bm25(10.0, 20.0, 30.0, 40.0, 50.0, 60.0)"));
          },
          [](modern_sqlite::VirtualTable& tbl,
             const modern_sqlite::VirtualTableUpdateRequest& req) {
            return tbl.Update(req).has_value();
          })) {
    return false;
  }
  if (!sweep_direct(
          "direct_refresh_external", false, true,
          []() {
            std::vector<modern_sqlite::VirtualTableShadowRow> rows;
            modern_sqlite::VirtualTableShadowRow row{};
            row.rowid = 10;
            row.columns.push_back(modern_sqlite::SqlValue::Text("fresh external title"));
            row.columns.push_back(modern_sqlite::SqlValue::Text("fresh external body"));
            rows.push_back(std::move(row));
            return rows;
          },
          [](modern_sqlite::VirtualTable& tbl,
             const std::vector<modern_sqlite::VirtualTableShadowRow>& rows) {
            return tbl.RefreshExternalContent(true, rows).has_value();
          })) {
    return false;
  }
  return true;
}

}  // namespace
// NOLINTEND(modernize-use-std-print)

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return Allocate(size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return Allocate(size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  try {
    return AllocateAligned(size, static_cast<std::size_t>(alignment));
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  try {
    return AllocateAligned(size, static_cast<std::size_t>(alignment));
  } catch (...) {
    return nullptr;
  }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}

int main() {
  try {
    if (!TestJsonbCodecAndMutationOom()) {
      return 1;
    }
    if (!TestFts5BinaryLsmOom()) {
      return 1;
    }
    if (!TestFts5UndoLogDirectOom()) {
      return 1;
    }
    return 0;
  } catch (...) {
    return 1;
  }
}
