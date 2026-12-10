#include "write_session_optimize.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"

namespace modern_sqlite::session_detail {
namespace {

constexpr std::uint64_t kOptimizeDebugMask = 0x0001ULL;
constexpr std::uint64_t kOptimizeAnalyzeMask = 0x0002ULL;
constexpr std::uint64_t kOptimizeCheckAllMask = 0x10000ULL;
constexpr std::uint64_t kOptimizeDefaultMask = 0xFFFEULL;

[[nodiscard]] std::uint64_t DecodeOptimizeMask(const BoundPragma& pragma) noexcept {
  if (!pragma.has_argument) {
    return kOptimizeDefaultMask;
  }
  if (!pragma.int_value.has_value()) {
    return kOptimizeDefaultMask;
  }
  return static_cast<std::uint64_t>(*pragma.int_value);
}

[[nodiscard]] bool StartsWithSqlitePrefix(std::string_view name) noexcept {
  if (name.size() < 7U) {
    return false;
  }
  name.remove_suffix(name.size() - 7U);
  return CatalogNamesEqual(name, "sqlite_");
}

[[nodiscard]] std::string QuoteSqlIdent(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 2U);
  out.push_back('"');
  for (const char ch : name) {
    if (ch == '"') {
      out.push_back('"');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] std::optional<std::uint64_t> ParseLeadingUint(std::string_view text) noexcept {
  std::size_t pos = 0U;
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
    ++pos;
  }
  if (pos >= text.size()) {
    return std::nullopt;
  }
  std::uint64_t value = 0U;
  const auto [ptr, ec] = std::from_chars(text.data() + pos, text.data() + text.size(), value, 10);
  if (ec != std::errc{} || ptr == text.data() + pos) {
    return std::nullopt;
  }
  return value;
}

struct Stat1RowCount {
  std::string table_name;
  std::uint64_t rows = 0U;
};

[[nodiscard]] Result<std::vector<Stat1RowCount>> LoadStat1RowCounts(
    const CatalogSnapshot& catalog, BtreeDatabase& database, std::uint32_t schema_format) try {
  std::vector<Stat1RowCount> counts;
  const auto stat1_id = catalog.FindTable("sqlite_stat1", kMainDatabaseIndex);
  if (!stat1_id.has_value()) {
    return counts;
  }
  const CatalogTable& stat1 = catalog.table(*stat1_id);
  if (stat1.without_rowid || stat1.root_page.value < 2U) {
    return counts;
  }
  auto norm_fmt = NormalizeSchemaFormat(schema_format);
  if (!norm_fmt.has_value()) {
    return std::unexpected(std::move(norm_fmt.error()));
  }
  const RecordCodecOptions rec_opts{
      .schema_format = static_cast<RecordSchemaFormat>(*norm_fmt),
  };
  auto cursor = TableBtreeCursor::Open(database, PageNumber{stat1.root_page.value});
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto pos = cursor->First();
  if (!pos.has_value()) {
    return std::unexpected(std::move(pos.error()));
  }
  while (*pos) {
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto decoded = DecodeRecord(payload->view(), rec_opts);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    if (decoded->size() >= 3U) {
      const auto tbl = (*decoded)[0].text_value();
      const auto stat = (*decoded)[2].text_value();
      if (tbl.has_value() && stat.has_value()) {
        if (const auto row_est = ParseLeadingUint(stat->bytes()); row_est.has_value()) {
          bool updated = false;
          for (Stat1RowCount& entry : counts) {
            if (CatalogNamesEqual(entry.table_name, tbl->bytes())) {
              if (*row_est > entry.rows) {
                entry.rows = *row_est;
              }
              updated = true;
              break;
            }
          }
          if (!updated) {
            counts.push_back(Stat1RowCount{
                .table_name = std::string{tbl->bytes()},
                .rows = *row_est,
            });
          }
        }
      }
    }
    pos = cursor->Next();
    if (!pos.has_value()) {
      return std::unexpected(std::move(pos.error()));
    }
  }
  return counts;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Result<std::uint64_t> CountBtreeRowsFast(Pager& pager, PageNumber root_page,
                                                       BtreePageGeometry geometry) try {
  if (root_page.value() < 2U || root_page.value() > pager.page_count()) {
    return std::uint64_t{0U};
  }
  std::vector<PageNumber> stack;
  stack.push_back(root_page);
  std::uint64_t total_rows = 0U;
  std::uint32_t visited = 0U;
  const std::uint32_t max_pages = pager.page_count();

  while (!stack.empty()) {
    if (++visited > max_pages) {
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "B-tree cycle detected during PRAGMA optimize"));
    }
    const PageNumber pg = stack.back();
    stack.pop_back();
    auto pin = pager.ReadPage(pg);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto view = BtreePageView::Parse(pin->frame().bytes(), pg, geometry);
    if (!view.has_value()) {
      return std::unexpected(std::move(view.error()));
    }
    if (view->type() != BtreePageType::InteriorTable) {
      total_rows += view->cell_count();
    }
    if (!view->is_leaf()) {
      if (const auto right = view->rightmost_child(); right.has_value()) {
        stack.push_back(*right);
      }
      for (std::size_t i = 0U; i < view->cell_count(); ++i) {
        auto cell = view->cell(i);
        if (!cell.has_value()) {
          return std::unexpected(std::move(cell.error()));
        }
        if (cell->left_child().has_value()) {
          stack.push_back(*cell->left_child());
        }
      }
    }
  }
  return total_rows;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

}  // namespace

bool IsPragmaOptimizeDebugOnly(const BoundPragma& pragma) noexcept {
  return (DecodeOptimizeMask(pragma) & kOptimizeDebugMask) != 0U;
}

Result<std::vector<OptimizeTarget>> CollectOptimizeTargets(const BoundPragma& pragma,
                                                           const OptimizeContext& ctx) try {
  std::vector<OptimizeTarget> targets;
  const std::uint64_t mask = DecodeOptimizeMask(pragma);
  if ((mask & kOptimizeAnalyzeMask) == 0U) {
    return targets;
  }
  if (pragma.schema_qualified) {
    if (pragma.attached_schema_name.has_value() ||
        (pragma.schema_scope.has_value() && *pragma.schema_scope != SchemaScope::Main)) {
      return targets;
    }
  }
  if (ctx.pager == nullptr || ctx.database == nullptr || ctx.coordinator == nullptr ||
      ctx.catalog == nullptr) {
    return targets;
  }

  const bool check_all = (mask & kOptimizeCheckAllMask) != 0U;
  const auto was_touched = [&](std::string_view name) noexcept {
    for (const std::string& t : ctx.touched_tables) {
      if (CatalogNamesEqual(t, name)) {
        return true;
      }
    }
    return false;
  };

  struct ReadGuard final {
    std::optional<TransactionStatement> stmt{};
    bool armed = false;
    ~ReadGuard() noexcept {
      if (armed && stmt.has_value() && stmt->valid()) {
        try {
          [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::OutOfMemory);
        } catch (...) {
          armed = false;
        }
      }
    }
    ReadGuard() = default;
    ReadGuard(const ReadGuard&) = delete;
    ReadGuard& operator=(const ReadGuard&) = delete;
  };
  ReadGuard read_guard;
  const bool need_read_stmt = !ctx.coordinator->statement_active();
  if (need_read_stmt) {
    auto stmt = ctx.coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Read,
        .read_only = true,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    read_guard.stmt.emplace(std::move(*stmt));
    read_guard.armed = true;
  }
  const auto finish_read =
      [&](Result<std::vector<OptimizeTarget>> res) -> Result<std::vector<OptimizeTarget>> {
    read_guard.armed = false;
    if (read_guard.stmt.has_value() && read_guard.stmt->valid()) {
      if (res.has_value()) {
        if (auto done = read_guard.stmt->Succeed(); !done.has_value()) {
          return std::unexpected(std::move(done.error()));
        }
      } else {
        [[maybe_unused]] const Status rb = read_guard.stmt->Rollback(res.error().code());
      }
    }
    return res;
  };

  if (ctx.pager->page_count() == 0U || ctx.pager->header() == nullptr) {
    return finish_read(std::move(targets));
  }
  const DatabaseHeader& hdr = *ctx.pager->header();
  auto geometry = BtreePageGeometry::Create(hdr.page_size(), hdr.usable_size());
  if (!geometry.has_value()) {
    return finish_read(std::unexpected(std::move(geometry.error())));
  }
  auto stat1_counts = LoadStat1RowCounts(*ctx.catalog, *ctx.database, hdr.schema_format());
  if (!stat1_counts.has_value()) {
    return finish_read(std::unexpected(std::move(stat1_counts.error())));
  }

  const auto lookup_stat_rows =
      [&](std::string_view name) noexcept -> std::optional<std::uint64_t> {
    for (const Stat1RowCount& entry : *stat1_counts) {
      if (CatalogNamesEqual(entry.table_name, name)) {
        return entry.rows;
      }
    }
    return std::nullopt;
  };

  for (std::size_t idx = 0U; idx < ctx.catalog->tables().size(); ++idx) {
    const TableId tid{idx};
    const CatalogTable& table = ctx.catalog->table(tid);
    if (table.database_index != kMainDatabaseIndex || StartsWithSqlitePrefix(table.name)) {
      continue;
    }
    PageNumber root_page{};
    if (table.without_rowid) {
      const auto pk_id = ctx.catalog->primary_key_index(tid);
      if (!pk_id.has_value()) {
        continue;
      }
      root_page = PageNumber{ctx.catalog->index(*pk_id).root_page.value};
    } else {
      root_page = PageNumber{table.root_page.value};
    }
    if (root_page.value() < 2U) {
      continue;
    }

    bool has_index = table.without_rowid;
    if (!has_index) {
      for (const CatalogIndex& index : ctx.catalog->indexes()) {
        if (index.table == tid) {
          has_index = true;
          break;
        }
      }
    }

    const std::optional<std::uint64_t> stat_rows = lookup_stat_rows(table.name);
    if (!check_all) {
      if (!stat_rows.has_value() && !has_index) {
        continue;
      }
      if (stat_rows.has_value() && !was_touched(table.name)) {
        continue;
      }
    }

    auto live_rows = CountBtreeRowsFast(*ctx.pager, root_page, *geometry);
    if (!live_rows.has_value()) {
      return finish_read(std::unexpected(std::move(live_rows.error())));
    }
    if (*live_rows == 0U && (!stat_rows.has_value() || *stat_rows == 0U)) {
      continue;
    }

    bool needs_analyze = false;
    if (!stat_rows.has_value() || *stat_rows == 0U || *live_rows == 0U) {
      needs_analyze = true;
    } else {
      const std::uint64_t recorded = *stat_rows;
      const std::uint64_t live = *live_rows;
      const bool grew_10x =
          recorded <= (std::numeric_limits<std::uint64_t>::max)() / 10U && live >= recorded * 10U;
      const bool shrank_10x =
          live <= (std::numeric_limits<std::uint64_t>::max)() / 10U && recorded >= live * 10U;
      needs_analyze = grew_10x || shrank_10x;
    }
    if (needs_analyze) {
      targets.push_back(OptimizeTarget{
          .schema_name = "main",
          .table_name = table.name,
          .sql = "ANALYZE \"main\"." + QuoteSqlIdent(table.name),
      });
    }
  }

  return finish_read(std::move(targets));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

std::vector<std::vector<SqlValue>> FormatOptimizeDebugRows(
    std::span<const OptimizeTarget> targets) {
  std::vector<std::vector<SqlValue>> rows;
  rows.reserve(targets.size());
  for (const OptimizeTarget& t : targets) {
    std::vector<SqlValue> row;
    row.push_back(SqlValue::Text(t.sql));
    rows.push_back(std::move(row));
  }
  return rows;
}

Status RunOptimizeAnalyzeTargets(WriteSession& session, std::span<const OptimizeTarget> targets) {
  for (const OptimizeTarget& t : targets) {
    auto prep = session.Prepare(Utf8View{t.sql});
    if (!prep.has_value()) {
      return std::unexpected(std::move(prep.error()));
    }
    if (prep->statement.has_value()) {
      WriteStatement& stmt = *prep->statement;
      while (true) {
        auto st = stmt.Step();
        if (!st.has_value()) {
          [[maybe_unused]] const Status fin = stmt.Finalize();
          return std::unexpected(std::move(st.error()));
        }
        if (*st == WriteStep::Done) {
          break;
        }
      }
      if (auto fin = stmt.Finalize(); !fin.has_value()) {
        return fin;
      }
    }
  }
  return {};
}

}  // namespace modern_sqlite::session_detail
