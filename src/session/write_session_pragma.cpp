#include "write_session_pragma.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "session_internal.hpp"
#include "session_registrations.hpp"
#include "write_session_triggers.hpp"
#include "write_session_triggers_internal.hpp"

namespace modern_sqlite::session_detail {
namespace {

using trigger_internal::QualifiedTargetSql;
using trigger_internal::QuoteIdent;
using trigger_internal::RunReadOnlyQuery;
using trigger_internal::SliceSpan;

[[nodiscard]] Error PragmaError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] bool IsFatalRuntimeError(ErrorCode code) noexcept {
  return code == ErrorCode::Interrupted || code == ErrorCode::OutOfMemory || code == ErrorCode::Io;
}

[[nodiscard]] Status CheckInterrupted(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(PragmaError(ErrorCode::Interrupted, "PRAGMA execution was interrupted"));
  }
  return {};
}

[[nodiscard]] bool IsSchemaTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_schema") || CatalogNamesEqual(name, "sqlite_master");
}

[[nodiscard]] ResultColumnMetadata MakePragmaColumn(std::string name) {
  return ResultColumnMetadata{
      .name = std::move(name),
      .declared_type = std::nullopt,
      .affinity = TypeAffinity::None,
  };
}

[[nodiscard]] std::string_view ForeignKeyActionText(ForeignKeyAction action) noexcept {
  switch (action) {
    case ForeignKeyAction::NoAction:
      return "NO ACTION";
    case ForeignKeyAction::Restrict:
      return "RESTRICT";
    case ForeignKeyAction::SetNull:
      return "SET NULL";
    case ForeignKeyAction::SetDefault:
      return "SET DEFAULT";
    case ForeignKeyAction::Cascade:
      return "CASCADE";
  }
  return "NO ACTION";
}

[[nodiscard]] std::string TrimAsciiWhitespace(std::string_view text) {
  return std::string{TrimAsciiSpace(text)};
}

[[nodiscard]] std::string FormatDefaultExpression(const CatalogSnapshot& catalog,
                                                  const SchemaExpression& expr_ref) {
  const SyntaxTree& tree = catalog.definition(expr_ref.definition);
  ExpressionId target_id = expr_ref.expression;
  const Expression& expr = tree.expression(target_id);
  if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
    target_id = paren->inner;
  }
  return TrimAsciiWhitespace(SliceSpan(tree, tree.expression(target_id).span));
}

[[nodiscard]] std::string ViewColumnTypeText(const BoundResultColumn& col) {
  if (col.declared_type.has_value()) {
    return *col.declared_type;
  }
  switch (col.affinity) {
    case TypeAffinity::Integer:
      return "INT";
    case TypeAffinity::Real:
      return "REAL";
    case TypeAffinity::Text:
      return "TEXT";
    case TypeAffinity::Numeric:
      return "NUM";
    case TypeAffinity::Blob:
      return "BLOB";
    case TypeAffinity::None:
      return {};
  }
  return {};
}

[[nodiscard]] Result<std::vector<BoundResultColumn>> BindViewColumns(
    const CatalogSnapshotPtr& catalog, const CatalogView& view,
    const SessionRegistrationSnapshot* registrations) {
  const std::string sql = "SELECT * FROM " + trigger_internal::QualifiedViewSql(*catalog, view);
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        PragmaError(ErrorCode::Internal, "unable to parse view introspection query"));
  }
  auto bound = BindSelectStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
  if (!bound.has_value()) {
    return std::unexpected(
        PragmaError(bound.error().base_error_code(), std::string{bound.error().detail}));
  }
  const auto cols = bound->result_columns();
  return std::vector<BoundResultColumn>{cols.begin(), cols.end()};
}

[[nodiscard]] Result<RecordCodecOptions> RecordOptionsForSchemaFormat(std::uint32_t schema_format) {
  auto normalized = NormalizeSchemaFormat(schema_format);
  if (!normalized.has_value()) {
    return std::unexpected(std::move(normalized.error()));
  }
  RecordCodecOptions options;
  options.schema_format = static_cast<RecordSchemaFormat>(*normalized);
  return options;
}

[[nodiscard]] Result<IndexComparisonInfo> BuildIndexComparisonInfo(
    const CatalogIndex& idx, bool full_key, std::span<const Collation* const> collations) {
  const std::size_t count = full_key ? idx.terms.size() : idx.key_term_count;
  std::vector<IndexColumnOrder> orders;
  orders.reserve(count);
  for (std::size_t t = 0U; t < count; ++t) {
    const Collation& coll = ResolveSessionCollation(collations, idx.terms[t].collation_name);
    const bool desc = idx.terms[t].order == SortOrder::Descending;
    orders.emplace_back(coll, desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
                        desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
  }
  return IndexComparisonInfo::CopyOf(orders,
                                     IndexKeyShape{
                                         .key_field_count = count,
                                         .all_field_count = std::max(idx.terms.size(), count),
                                     });
}

// Validates raw on-disk SqlValueType against a STRICT column's declared datatype WITHOUT applying
// type affinity coercion (matching SQLite PRAGMA integrity_check OP_IsType).
[[nodiscard]] bool RawValueMatchesStrictType(
    const SqlValue& value, const std::optional<std::string>& declared_type) noexcept {
  if (value.type() == SqlValueType::Null || !declared_type.has_value() ||
      CatalogNamesEqual(*declared_type, "ANY")) {
    return true;
  }
  if (CatalogNamesEqual(*declared_type, "INT") || CatalogNamesEqual(*declared_type, "INTEGER")) {
    return value.type() == SqlValueType::Integer;
  }
  if (CatalogNamesEqual(*declared_type, "REAL")) {
    return value.type() == SqlValueType::Real || value.type() == SqlValueType::Integer;
  }
  if (CatalogNamesEqual(*declared_type, "TEXT")) {
    return value.type() == SqlValueType::Text;
  }
  if (CatalogNamesEqual(*declared_type, "BLOB")) {
    return value.type() == SqlValueType::Blob;
  }
  return true;
}

// ============================================================================
// Live Integrity / Quick Check Engine
// ============================================================================

class LiveIntegrityRunner final {
 public:
  struct Config {
    Pager* pager = nullptr;
    BtreeDatabase* database = nullptr;
    CatalogSnapshotPtr catalog{};
    std::uint64_t catalog_generation = 0U;
    TemporaryStorageFactory* temporary_storage = nullptr;
    const std::atomic<bool>* interrupted = nullptr;
    BtreePageGeometry geometry;
    RecordCodecOptions record_options{};
    std::uint32_t page_count = 0U;
    bool auto_vacuum = false;
    std::size_t max_errors = 100U;
    bool full_check = true;
    const SessionRegistrationSnapshot* registrations = nullptr;
    std::uint16_t database_index = kMainDatabaseIndex;
    BtreeDatabase* main_database = nullptr;
  };

  explicit LiveIntegrityRunner(Config cfg)
      : pager_(*cfg.pager),
        database_(*cfg.database),
        main_database_(cfg.main_database != nullptr ? *cfg.main_database : *cfg.database),
        catalog_(std::move(cfg.catalog)),
        catalog_generation_(cfg.catalog_generation),
        temporary_storage_(cfg.temporary_storage),
        interrupted_(cfg.interrupted),
        geometry_(cfg.geometry),
        record_options_(cfg.record_options),
        page_count_(cfg.page_count),
        auto_vacuum_(cfg.auto_vacuum),
        max_errors_(cfg.max_errors == 0U ? 1U : cfg.max_errors),
        full_check_(cfg.full_check),
        registrations_(cfg.registrations),
        database_index_(cfg.database_index),
        collations_(CollationsOrEmpty(cfg.registrations)),
        claimed_(static_cast<std::size_t>(cfg.page_count) + 1U, 0U) {}

  [[nodiscard]] Result<std::vector<std::string>> Run(const DatabaseHeader& header,
                                                     const std::optional<std::string>& target) {
    if (geometry_.locking_page().value() >= 1U && geometry_.locking_page().value() <= page_count_) {
      claimed_[geometry_.locking_page().value()] = 1U;
    }
    if (auto_vacuum_) {
      for (std::uint32_t p = 2U; p <= page_count_; ++p) {
        auto is_pm = IsPointerMapPage(PageNumber{p}, geometry_);
        if (is_pm.has_value() && *is_pm) {
          claimed_[p] = 1U;
        }
      }
    }

    if (target.has_value()) {
      if (IsSchemaTableName(*target)) {
        if (auto st = CheckFreelist(header); !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
        if (!ReachedLimit()) {
          if (auto st = CheckBtreeRoot(PageNumber{1U}, true, "sqlite_schema", nullptr, nullptr, 0U,
                                       false);
              !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
        }
      } else if (catalog_->FindView(*target).has_value()) {
        // SQLite accepts views in PRAGMA integrity_check(view) and returns "ok".
      } else {
        const auto tid = catalog_->FindTable(*target, database_index_);
        if (!tid.has_value()) {
          return std::unexpected(PragmaError(ErrorCode::Generic, "no such table: " + *target));
        }
        if (auto st = CheckTableAndIndexes(*tid); !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
    } else {
      if (auto st = CheckFreelist(header); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      if (!ReachedLimit()) {
        if (auto st =
                CheckBtreeRoot(PageNumber{1U}, true, "sqlite_schema", nullptr, nullptr, 0U, false);
            !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
      for (std::size_t idx = 0U; idx < catalog_->tables().size() && !ReachedLimit(); ++idx) {
        if (catalog_->tables()[idx].database_index != database_index_) {
          continue;
        }
        if (auto st = CheckTableAndIndexes(TableId{idx}); !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
      if (!ReachedLimit()) {
        for (std::uint32_t p = 1U; p <= page_count_ && !ReachedLimit(); ++p) {
          if (claimed_[p] == 0U) {
            AddIssue("Page " + std::to_string(p) + ": never used");
          }
        }
      }
    }

    if (issues_.empty()) {
      issues_.emplace_back("ok");
    }
    return std::move(issues_);
  }

 private:
  [[nodiscard]] bool ReachedLimit() const noexcept { return issues_.size() >= max_errors_; }

  void AddIssue(std::string message) {
    if (issues_.size() < max_errors_) {
      issues_.push_back(std::move(message));
    }
  }

  [[nodiscard]] bool ClaimPage(PageNumber page, std::string_view context) {
    if (page.value() == 0U || page.value() > page_count_ || page == geometry_.locking_page()) {
      AddIssue("Page " + std::to_string(page.value()) + ": out of range in " +
               std::string{context});
      return false;
    }
    if (claimed_[page.value()] != 0U) {
      AddIssue("Page " + std::to_string(page.value()) + ": referenced multiple times (" +
               std::string{context} + ")");
      return false;
    }
    claimed_[page.value()] = 1U;
    return true;
  }

  [[nodiscard]] Status CheckFreelist(const DatabaseHeader& header) {
    const std::uint32_t expected_free = header.freelist_page_count();
    PageNumber trunk = header.first_freelist_trunk();
    std::uint32_t observed = 0U;
    while (trunk.value() != 0U && !ReachedLimit()) {
      if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
        return ok;
      }
      if (!ClaimPage(trunk, "freelist trunk")) {
        return {};
      }
      ++observed;
      auto pin = pager_.ReadPage(trunk);
      if (!pin.has_value()) {
        if (IsFatalRuntimeError(pin.error().code())) {
          return std::unexpected(std::move(pin.error()));
        }
        AddIssue("Freelist trunk page " + std::to_string(trunk.value()) + ": read error");
        return {};
      }
      auto view = FreelistTrunkView::Parse(pin->frame().bytes(), geometry_);
      if (!view.has_value()) {
        AddIssue("Freelist trunk page " + std::to_string(trunk.value()) + ": malformed");
        return {};
      }
      for (std::size_t i = 0U; i < view->leaf_count() && !ReachedLimit(); ++i) {
        auto leaf = view->leaf_page(i);
        if (!leaf.has_value()) {
          AddIssue("Freelist leaf entry invalid on trunk " + std::to_string(trunk.value()));
          return {};
        }
        if (ClaimPage(*leaf, "freelist leaf")) {
          ++observed;
        }
      }
      trunk = view->next_trunk().value_or(PageNumber{});
    }
    if (!ReachedLimit() && observed != expected_free) {
      AddIssue("Freelist count mismatch: header=" + std::to_string(expected_free) +
               " observed=" + std::to_string(observed));
    }
    return {};
  }

  // Validates the overflow chain and optionally appends its bytes into `assembled`.
  [[nodiscard]] Status WalkOverflowChain(PageNumber first_overflow, std::size_t overflow_bytes,
                                         std::string_view context,
                                         std::vector<std::byte>* assembled) {
    if (overflow_bytes == 0U) {
      return {};
    }
    const std::size_t capacity = geometry_.overflow_payload_capacity().value();
    std::size_t remaining = overflow_bytes;
    PageNumber current = first_overflow;
    while (remaining > 0U && !ReachedLimit()) {
      if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
        return ok;
      }
      if (!ClaimPage(current, context)) {
        return {};
      }
      auto pin = pager_.ReadPage(current);
      if (!pin.has_value()) {
        if (IsFatalRuntimeError(pin.error().code())) {
          return std::unexpected(std::move(pin.error()));
        }
        AddIssue("Overflow page " + std::to_string(current.value()) + ": read error");
        return {};
      }
      const ByteView bytes = pin->frame().bytes();
      if (bytes.size() < 4U) {
        AddIssue("Overflow page " + std::to_string(current.value()) + ": too short");
        return {};
      }
      const PageNumber next{LoadBigEndian<std::uint32_t>(bytes.first<4U>())};
      const std::size_t chunk = std::min({remaining, capacity, bytes.size() - 4U});
      if (assembled != nullptr && chunk > 0U) {
        const ByteView data = bytes.subspan(4U, chunk);
        assembled->insert(assembled->end(), data.begin(), data.end());
      }
      if (remaining <= capacity) {
        if (next.value() != 0U) {
          AddIssue("Overflow page " + std::to_string(current.value()) + ": trailing link");
        }
        remaining = 0U;
      } else {
        remaining -= capacity;
        current = next;
      }
    }
    return {};
  }

  struct BtreeWalkState {
    std::optional<std::int64_t> prev_rowid{};
    std::optional<std::vector<SqlValue>> prev_index_key{};
    std::optional<std::size_t> leaf_depth{};
    std::uint64_t entry_count = 0U;
  };

  struct BtreePageBounds {
    std::optional<std::int64_t> min_rowid{};
    std::optional<std::int64_t> max_rowid{};
  };

  [[nodiscard]] Status CheckBtreePage(PageNumber page_num, bool expect_table, std::size_t depth,
                                      std::string_view context, const IndexComparisonInfo* full_cmp,
                                      const IndexComparisonInfo* unique_prefix_cmp,
                                      std::size_t unique_key_count, bool enforce_unique,
                                      const BtreePageBounds& bounds, BtreeWalkState& state) {
    if (ReachedLimit()) {
      return {};
    }
    if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
      return ok;
    }
    if (depth >= 64U) {
      AddIssue("B-tree depth exceeds limit in " + std::string{context});
      return {};
    }
    if (!ClaimPage(page_num, context)) {
      return {};
    }
    auto pin = pager_.ReadPage(page_num);
    if (!pin.has_value()) {
      if (IsFatalRuntimeError(pin.error().code())) {
        return std::unexpected(std::move(pin.error()));
      }
      AddIssue("Page " + std::to_string(page_num.value()) + ": unable to read (" +
               std::string{context} + ")");
      return {};
    }
    auto page = BtreePageView::Parse(pin->frame().bytes(), page_num, geometry_);
    if (!page.has_value()) {
      AddIssue("Page " + std::to_string(page_num.value()) + ": " +
               std::string{page.error().message()});
      return {};
    }
    if (page->is_table() != expect_table) {
      AddIssue("Page " + std::to_string(page_num.value()) + ": unexpected B-tree page type in " +
               std::string{context});
      return {};
    }
    if (auto fs = page->AnalyzeFreeSpace(); !fs.has_value()) {
      AddIssue("Page " + std::to_string(page_num.value()) + ": corrupt free space (" +
               std::string{fs.error().message()} + ")");
    }
    if (page->is_leaf()) {
      if (state.leaf_depth.has_value() && *state.leaf_depth != depth) {
        AddIssue("Page " + std::to_string(page_num.value()) +
                 ": non-uniform B-tree leaf depth in " + std::string{context});
      } else {
        state.leaf_depth = depth;
      }
    }

    const std::size_t cell_count = page->cell_count();
    std::optional<std::int64_t> prev_sep;
    for (std::size_t i = 0U; i < cell_count && !ReachedLimit(); ++i) {
      auto cell = page->cell(i);
      if (!cell.has_value()) {
        AddIssue("Page " + std::to_string(page_num.value()) + " cell " + std::to_string(i) + ": " +
                 std::string{cell.error().message()});
        continue;
      }
      const std::optional<std::int64_t> cell_rowid = cell->rowid();
      if (!page->is_leaf()) {
        const std::optional<PageNumber> left_child = cell->left_child();
        if (!left_child.has_value()) {
          AddIssue("Interior page " + std::to_string(page_num.value()) + " cell " +
                   std::to_string(i) + ": missing left child");
        } else {
          BtreePageBounds child_bounds = bounds;
          if (expect_table && cell_rowid.has_value()) {
            if (prev_sep.has_value() && *cell_rowid <= *prev_sep) {
              AddIssue("Interior page " + std::to_string(page_num.value()) +
                       ": separator rowids out of order in " + std::string{context});
            }
            if (prev_sep.has_value()) {
              child_bounds.min_rowid = prev_sep;
            }
            child_bounds.max_rowid = cell_rowid;
          }
          if (auto st = CheckBtreePage(*left_child, expect_table, depth + 1U, context, full_cmp,
                                       unique_prefix_cmp, unique_key_count, enforce_unique,
                                       child_bounds, state);
              !st.has_value()) {
            return st;
          }
        }
        if (expect_table && cell_rowid.has_value()) {
          prev_sep = cell_rowid;
        }
      }
      const std::optional<PageNumber> first_ovf = cell->first_overflow_page();
      std::vector<std::byte> full_payload_buf;
      const bool need_full_index_bytes = !expect_table && full_cmp != nullptr;
      if (need_full_index_bytes && first_ovf.has_value()) {
        full_payload_buf.reserve(cell->payload_size().value());
        const ByteView local = cell->local_payload();
        full_payload_buf.insert(full_payload_buf.end(), local.begin(), local.end());
      }
      if (first_ovf.has_value()) {
        const std::size_t ovf_bytes =
            cell->payload_size().value() > cell->local_payload().size()
                ? cell->payload_size().value() - cell->local_payload().size()
                : 0U;
        if (auto st = WalkOverflowChain(*first_ovf, ovf_bytes, context,
                                        need_full_index_bytes ? &full_payload_buf : nullptr);
            !st.has_value()) {
          return st;
        }
      }
      if (expect_table && page->is_leaf()) {
        ++state.entry_count;
        if (cell_rowid.has_value()) {
          if (state.prev_rowid.has_value() && *cell_rowid <= *state.prev_rowid) {
            AddIssue("Page " + std::to_string(page_num.value()) +
                     ": table rowids out of order in " + std::string{context});
          }
          if (bounds.min_rowid.has_value() && *cell_rowid <= *bounds.min_rowid) {
            AddIssue("Page " + std::to_string(page_num.value()) +
                     ": table rowid below parent separator in " + std::string{context});
          }
          if (bounds.max_rowid.has_value() && *cell_rowid > *bounds.max_rowid) {
            AddIssue("Page " + std::to_string(page_num.value()) +
                     ": table rowid exceeds parent separator in " + std::string{context});
          }
          state.prev_rowid = cell_rowid;
        }
      } else if (!expect_table) {
        ++state.entry_count;
        if (full_cmp != nullptr) {
          const ByteView record_bytes =
              first_ovf.has_value() ? ByteView{full_payload_buf.data(), full_payload_buf.size()}
                                    : cell->local_payload();
          auto cur_view = RecordView::Parse(record_bytes, record_options_);
          auto decoded = DecodeRecord(record_bytes, record_options_);
          if (!cur_view.has_value() || !decoded.has_value()) {
            AddIssue("Page " + std::to_string(page_num.value()) + ": malformed index record in " +
                     std::string{context});
          } else {
            if (state.prev_index_key.has_value()) {
              const std::size_t cmp_len =
                  std::min(state.prev_index_key->size(), full_cmp->columns().size());
              auto cmp = CompareIndexRecord(
                  *cur_view, std::span<const SqlValue>{state.prev_index_key->data(), cmp_len},
                  full_cmp->columns());
              if (!cmp.has_value()) {
                AddIssue("Page " + std::to_string(page_num.value()) +
                         ": unable to compare index keys in " + std::string{context});
              } else if (cmp->ordering == std::weak_ordering::less ||
                         cmp->ordering == std::weak_ordering::equivalent) {
                AddIssue("Page " + std::to_string(page_num.value()) +
                         ": index keys out of order in " + std::string{context});
              }
              // Check UNIQUE key prefix when all key columns are non-NULL.
              if (enforce_unique && unique_prefix_cmp != nullptr && unique_key_count > 0U &&
                  decoded->size() >= unique_key_count &&
                  state.prev_index_key->size() >= unique_key_count) {
                bool any_null = false;
                for (std::size_t k = 0U; k < unique_key_count; ++k) {
                  if ((*decoded)[k].type() == SqlValueType::Null ||
                      (*state.prev_index_key)[k].type() == SqlValueType::Null) {
                    any_null = true;
                    break;
                  }
                }
                if (!any_null) {
                  auto ucmp = CompareIndexRecord(
                      *cur_view,
                      std::span<const SqlValue>{state.prev_index_key->data(), unique_key_count},
                      unique_prefix_cmp->columns());
                  if (ucmp.has_value() && ucmp->ordering == std::weak_ordering::equivalent) {
                    AddIssue("UNIQUE constraint failed in index " + std::string{context});
                  }
                }
              }
            }
            state.prev_index_key = std::move(*decoded);
          }
        }
      }
    }
    if (!page->is_leaf() && !ReachedLimit()) {
      const std::optional<PageNumber> rightmost = page->rightmost_child();
      if (!rightmost.has_value()) {
        AddIssue("Interior page " + std::to_string(page_num.value()) + ": missing rightmost child");
      } else {
        BtreePageBounds right_bounds = bounds;
        if (expect_table && prev_sep.has_value()) {
          right_bounds.min_rowid = prev_sep;
        }
        if (auto st = CheckBtreePage(*rightmost, expect_table, depth + 1U, context, full_cmp,
                                     unique_prefix_cmp, unique_key_count, enforce_unique,
                                     right_bounds, state);
            !st.has_value()) {
          return st;
        }
      }
    }
    return {};
  }

  [[nodiscard]] Result<std::uint64_t> CheckBtreeRoot(PageNumber root_page, bool expect_table,
                                                     std::string_view context,
                                                     const IndexComparisonInfo* full_cmp,
                                                     const IndexComparisonInfo* unique_prefix_cmp,
                                                     std::size_t unique_key_count,
                                                     bool enforce_unique) {
    BtreeWalkState state{};
    const BtreePageBounds bounds{};
    if (auto st = CheckBtreePage(root_page, expect_table, 0U, context, full_cmp, unique_prefix_cmp,
                                 unique_key_count, enforce_unique, bounds, state);
        !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
    return state.entry_count;
  }

  [[nodiscard]] Status CheckTableRowConstraints(TableId tid, const CatalogTable& tbl) {
    if (tbl.root_page.value < 2U) {
      return {};
    }
    if (!tbl.without_rowid) {
      auto cursor = TableBtreeCursor::Open(database_, PageNumber{tbl.root_page.value});
      if (!cursor.has_value()) {
        if (IsFatalRuntimeError(cursor.error().code())) {
          return std::unexpected(std::move(cursor.error()));
        }
        AddIssue("Table " + tbl.name + ": unable to scan records");
        return {};
      }
      auto pos = cursor->First();
      if (!pos.has_value()) {
        if (IsFatalRuntimeError(pos.error().code())) {
          return std::unexpected(std::move(pos.error()));
        }
        AddIssue("Table " + tbl.name + ": unable to read first record");
        return {};
      }
      while (*pos && !ReachedLimit()) {
        if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
          return ok;
        }
        auto rid = cursor->rowid();
        auto payload = cursor->CopyPayload();
        if (!rid.has_value() || !payload.has_value()) {
          if (!rid.has_value() && IsFatalRuntimeError(rid.error().code())) {
            return std::unexpected(std::move(rid.error()));
          }
          if (!payload.has_value() && IsFatalRuntimeError(payload.error().code())) {
            return std::unexpected(std::move(payload.error()));
          }
          AddIssue("Table " + tbl.name + ": corrupt row payload");
          break;
        }
        auto decoded = DecodeRecord(payload->view(), record_options_);
        if (!decoded.has_value()) {
          AddIssue("Table " + tbl.name + " rowid " + std::to_string(*rid) + ": malformed record");
        } else {
          for (std::size_t c = 0U; c < tbl.columns.size() && !ReachedLimit(); ++c) {
            const CatalogColumn& col = tbl.columns[c];
            if (col.is_virtual()) {
              continue;
            }
            SqlValue raw_val;
            if (tbl.rowid_alias.has_value() && tbl.rowid_alias->value == c) {
              raw_val = SqlValue::Integer(*rid);
            } else if (col.storage_index.has_value() && *col.storage_index < decoded->size()) {
              raw_val = std::move((*decoded)[*col.storage_index]);
            } else if (col.missing_record_value != nullptr) {
              raw_val = col.missing_record_value->Clone();
            }
            if (col.effective_not_null_conflict.has_value() &&
                raw_val.type() == SqlValueType::Null) {
              AddIssue("NOT NULL constraint failed: " + tbl.name + "." + col.name);
            }
            if (tbl.strict && !RawValueMatchesStrictType(raw_val, col.declared_type)) {
              AddIssue("STRICT type violation in table " + tbl.name + "." + col.name + " rowid " +
                       std::to_string(*rid));
            }
          }
        }
        pos = cursor->Next();
        if (!pos.has_value()) {
          if (IsFatalRuntimeError(pos.error().code())) {
            return std::unexpected(std::move(pos.error()));
          }
          AddIssue("Table " + tbl.name + ": corrupt B-tree traversal");
          break;
        }
      }
    } else if (const auto pk_id = catalog_->primary_key_index(tid); pk_id.has_value()) {
      // Scan WITHOUT ROWID primary key B-tree and validate NOT NULL + raw STRICT types.
      const CatalogIndex& pk_idx = catalog_->index(*pk_id);
      auto cmp = BuildIndexComparisonInfo(pk_idx, false, collations_);
      if (cmp.has_value()) {
        auto cursor =
            IndexBtreeCursor::Open(database_, PageNumber{tbl.root_page.value}, std::move(*cmp));
        if (!cursor.has_value()) {
          if (IsFatalRuntimeError(cursor.error().code())) {
            return std::unexpected(std::move(cursor.error()));
          }
          AddIssue("Table " + tbl.name + ": unable to scan WITHOUT ROWID records");
          return {};
        }
        auto pos = cursor->First();
        if (!pos.has_value()) {
          if (IsFatalRuntimeError(pos.error().code())) {
            return std::unexpected(std::move(pos.error()));
          }
          AddIssue("Table " + tbl.name + ": unable to read first WITHOUT ROWID record");
          return {};
        }
        while (*pos && !ReachedLimit()) {
          if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
            return ok;
          }
          auto payload = cursor->CopyPayload();
          if (!payload.has_value()) {
            if (IsFatalRuntimeError(payload.error().code())) {
              return std::unexpected(std::move(payload.error()));
            }
            AddIssue("Table " + tbl.name + ": corrupt WITHOUT ROWID payload");
            break;
          }
          auto decoded = DecodeRecord(payload->view(), record_options_);
          if (!decoded.has_value()) {
            AddIssue("Table " + tbl.name + ": malformed WITHOUT ROWID record");
          } else {
            for (std::size_t t = 0U; t < pk_idx.terms.size() && !ReachedLimit(); ++t) {
              const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
              if (col_id == nullptr || col_id->value >= tbl.columns.size()) {
                continue;
              }
              const CatalogColumn& col = tbl.columns[col_id->value];
              if (col.is_virtual()) {
                continue;
              }
              SqlValue raw_val;
              if (t < decoded->size()) {
                raw_val = std::move((*decoded)[t]);
              } else if (col.missing_record_value != nullptr) {
                raw_val = col.missing_record_value->Clone();
              }
              if (col.effective_not_null_conflict.has_value() &&
                  raw_val.type() == SqlValueType::Null) {
                AddIssue("NOT NULL constraint failed: " + tbl.name + "." + col.name);
              }
              if (tbl.strict && !RawValueMatchesStrictType(raw_val, col.declared_type)) {
                AddIssue("STRICT type violation in table " + tbl.name + "." + col.name);
              }
            }
          }
          pos = cursor->Next();
          if (!pos.has_value()) {
            if (IsFatalRuntimeError(pos.error().code())) {
              return std::unexpected(std::move(pos.error()));
            }
            AddIssue("Table " + tbl.name + ": corrupt WITHOUT ROWID B-tree traversal");
            break;
          }
        }
      }
    }

    const auto table_ref_sql = [&]() -> std::string {
      return tbl.database_index == kMainDatabaseIndex
                 ? QualifiedTargetSql(*catalog_, tbl.name)
                 : QuoteIdent(tbl.schema_name) + "." + QuoteIdent(tbl.name);
    };
    const VmAttachedDatabase extra_db_entry{
        .database_index = database_index_,
        .database = &database_,
        .pager = &pager_,
        .writer = nullptr,
    };
    const std::span<const VmAttachedDatabase> extra_dbs =
        database_index_ != kMainDatabaseIndex
            ? std::span<const VmAttachedDatabase>{&extra_db_entry, 1U}
            : std::span<const VmAttachedDatabase>{};

    // Cursor pins are now released before executing SQL queries for VIRTUAL columns & CHECK.
    if (tbl.has_virtual_columns) {
      for (const CatalogColumn& col : tbl.columns) {
        if (!col.is_virtual() || ReachedLimit()) {
          continue;
        }
        if (col.effective_not_null_conflict.has_value()) {
          const std::string sql = "SELECT 1 FROM " + table_ref_sql() + " WHERE " +
                                  QuoteIdent(col.name) + " IS NULL LIMIT 1";
          auto res =
              RunReadOnlyQuery(catalog_, catalog_generation_, main_database_, temporary_storage_,
                               interrupted_, sql, {}, registrations_, extra_dbs);
          if (!res.has_value()) {
            if (IsFatalRuntimeError(res.error().code())) {
              return std::unexpected(std::move(res.error()));
            }
            AddIssue("VIRTUAL column evaluation failed: " + tbl.name + "." + col.name);
          } else if (!res->rows.empty()) {
            AddIssue("NOT NULL constraint failed: " + tbl.name + "." + col.name);
          }
        }
        if (tbl.strict && col.declared_type.has_value() &&
            !CatalogNamesEqual(*col.declared_type, "ANY") && !ReachedLimit()) {
          const std::string sql =
              "SELECT count(" + QuoteIdent(col.name) + ") FROM " + table_ref_sql();
          auto res =
              RunReadOnlyQuery(catalog_, catalog_generation_, main_database_, temporary_storage_,
                               interrupted_, sql, {}, registrations_, extra_dbs);
          if (!res.has_value()) {
            if (IsFatalRuntimeError(res.error().code())) {
              return std::unexpected(std::move(res.error()));
            }
            AddIssue("STRICT type violation on VIRTUAL column " + tbl.name + "." + col.name);
          }
        }
      }
    }

    for (const SchemaExpression& ck : tbl.check_constraints) {
      if (ReachedLimit()) {
        break;
      }
      const SyntaxTree& def_tree = catalog_->definition(ck.definition);
      const std::string_view expr_sql =
          SliceSpan(def_tree, def_tree.expression(ck.expression).span);
      const std::string sql =
          "SELECT 1 FROM " + table_ref_sql() + " WHERE NOT (" + std::string{expr_sql} + ") LIMIT 1";
      auto res = RunReadOnlyQuery(catalog_, catalog_generation_, main_database_, temporary_storage_,
                                  interrupted_, sql, {}, registrations_, extra_dbs);
      if (!res.has_value()) {
        if (IsFatalRuntimeError(res.error().code())) {
          return std::unexpected(std::move(res.error()));
        }
        AddIssue("CHECK constraint evaluation failed in " + tbl.name);
      } else if (!res->rows.empty()) {
        AddIssue("CHECK constraint failed in " + tbl.name);
      }
    }
    return {};
  }

  [[nodiscard]] Status CheckSecondaryIndexMembership(TableId tid, const CatalogTable& tbl,
                                                     const CatalogIndex& idx,
                                                     IndexComparisonInfo full_cmp) {
    const bool needs_sql_check =
        idx.partial_predicate.has_value() ||
        std::ranges::any_of(idx.terms, [&](const CatalogIndexTerm& term) {
          if (std::holds_alternative<SchemaExpression>(term.target)) {
            return true;
          }
          const auto* col_id = std::get_if<ColumnId>(&term.target);
          return col_id != nullptr &&
                 (col_id->value >= tbl.columns.size() || tbl.columns[col_id->value].is_virtual());
        });
    if (needs_sql_check) {
      std::optional<std::string> rowid_ref;
      if (!tbl.without_rowid) {
        rowid_ref = trigger_internal::RowIdReferenceForTable(tbl);
        if (!rowid_ref.has_value()) {
          return {};
        }
      }
      auto idx_cursor =
          IndexBtreeCursor::Open(database_, PageNumber{idx.root_page.value}, std::move(full_cmp));
      if (!idx_cursor.has_value()) {
        if (IsFatalRuntimeError(idx_cursor.error().code())) {
          return std::unexpected(std::move(idx_cursor.error()));
        }
        AddIssue("Index " + idx.name + ": unable to open cursor for cross-check");
        return {};
      }
      std::string sql = "SELECT ";
      for (std::size_t t = 0U; t < idx.terms.size(); ++t) {
        if (t > 0U) {
          sql.append(", ");
        }
        const CatalogIndexTerm& term = idx.terms[t];
        if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
          sql.append(QuoteIdent(tbl.columns[col_id->value].name));
        } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
          if (!rowid_ref.has_value()) {
            return {};
          }
          sql.append(*rowid_ref);
        } else {
          const auto& expr = std::get<SchemaExpression>(term.target);
          const SyntaxTree& def_tree = catalog_->definition(expr.definition);
          sql.push_back('(');
          sql.append(SliceSpan(def_tree, def_tree.expression(expr.expression).span));
          sql.push_back(')');
        }
      }
      const std::string tbl_sql = tbl.database_index == kMainDatabaseIndex
                                      ? QualifiedTargetSql(*catalog_, tbl.name)
                                      : QuoteIdent(tbl.schema_name) + "." + QuoteIdent(tbl.name);
      sql.append(" FROM " + tbl_sql + " NOT INDEXED");
      if (idx.partial_predicate.has_value()) {
        const SyntaxTree& pred_tree = catalog_->definition(idx.partial_predicate->definition);
        const std::string_view where_sql =
            SliceSpan(pred_tree, pred_tree.expression(idx.partial_predicate->expression).span);
        sql.append(" WHERE (" + std::string{where_sql} + ")");
      }
      const VmAttachedDatabase extra_db_entry{
          .database_index = database_index_,
          .database = &database_,
          .pager = &pager_,
          .writer = nullptr,
      };
      const std::span<const VmAttachedDatabase> extra_dbs =
          database_index_ != kMainDatabaseIndex
              ? std::span<const VmAttachedDatabase>{&extra_db_entry, 1U}
              : std::span<const VmAttachedDatabase>{};
      auto rows =
          RunReadOnlyQuery(catalog_, catalog_generation_, main_database_, temporary_storage_,
                           interrupted_, sql, {}, registrations_, extra_dbs);
      if (!rows.has_value()) {
        if (IsFatalRuntimeError(rows.error().code())) {
          return std::unexpected(std::move(rows.error()));
        }
        AddIssue("index membership check failed for index " + idx.name);
        return {};
      }
      for (const std::vector<SqlValue>& key_vals : rows->rows) {
        if (ReachedLimit()) {
          break;
        }
        auto found = idx_cursor->Seek(key_vals, BtreeSeekMode::GreaterOrEqual);
        if (!found.has_value()) {
          if (IsFatalRuntimeError(found.error().code())) {
            return std::unexpected(std::move(found.error()));
          }
          AddIssue("Index " + idx.name + ": seek failed during cross-check");
          return {};
        }
        bool matched = false;
        if (*found) {
          auto cmp = idx_cursor->CompareCurrent(key_vals);
          if (!cmp.has_value()) {
            if (IsFatalRuntimeError(cmp.error().code())) {
              return std::unexpected(std::move(cmp.error()));
            }
            AddIssue("Index " + idx.name + ": key comparison failed during cross-check");
            return {};
          }
          matched = (*cmp == std::weak_ordering::equivalent);
        }
        if (!matched) {
          AddIssue("row missing from index " + idx.name);
        }
      }
      return {};
    }
    auto idx_cursor =
        IndexBtreeCursor::Open(database_, PageNumber{idx.root_page.value}, std::move(full_cmp));
    if (!idx_cursor.has_value()) {
      if (IsFatalRuntimeError(idx_cursor.error().code())) {
        return std::unexpected(std::move(idx_cursor.error()));
      }
      AddIssue("Index " + idx.name + ": unable to open cursor for cross-check");
      return {};
    }

    const auto verify_key = [&](const std::vector<SqlValue>& key_vals,
                                const std::string& row_desc) -> Status {
      auto found = idx_cursor->Seek(key_vals, BtreeSeekMode::GreaterOrEqual);
      if (!found.has_value()) {
        if (IsFatalRuntimeError(found.error().code())) {
          return std::unexpected(std::move(found.error()));
        }
        AddIssue("Index " + idx.name + ": seek failed during cross-check");
        return {};
      }
      bool matched = false;
      if (*found) {
        auto cmp = idx_cursor->CompareCurrent(key_vals);
        if (!cmp.has_value()) {
          if (IsFatalRuntimeError(cmp.error().code())) {
            return std::unexpected(std::move(cmp.error()));
          }
          AddIssue("Index " + idx.name + ": key comparison failed during cross-check");
          return {};
        }
        matched = (*cmp == std::weak_ordering::equivalent);
      }
      if (!matched) {
        AddIssue(row_desc + " missing from index " + idx.name);
      }
      return {};
    };

    std::vector<SqlValue> key_vals;
    key_vals.reserve(idx.terms.size());

    if (!tbl.without_rowid) {
      auto tbl_cursor = TableBtreeCursor::Open(database_, PageNumber{tbl.root_page.value});
      if (!tbl_cursor.has_value()) {
        if (IsFatalRuntimeError(tbl_cursor.error().code())) {
          return std::unexpected(std::move(tbl_cursor.error()));
        }
        return {};
      }
      auto pos = tbl_cursor->First();
      if (!pos.has_value()) {
        if (IsFatalRuntimeError(pos.error().code())) {
          return std::unexpected(std::move(pos.error()));
        }
        return {};
      }
      while (*pos && !ReachedLimit()) {
        if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
          return ok;
        }
        auto rid = tbl_cursor->rowid();
        auto payload = tbl_cursor->CopyPayload();
        if (!rid.has_value() || !payload.has_value()) {
          if (!rid.has_value() && IsFatalRuntimeError(rid.error().code())) {
            return std::unexpected(std::move(rid.error()));
          }
          if (!payload.has_value() && IsFatalRuntimeError(payload.error().code())) {
            return std::unexpected(std::move(payload.error()));
          }
          break;
        }
        auto decoded = DecodeRecord(payload->view(), record_options_);
        if (decoded.has_value()) {
          key_vals.clear();
          for (const CatalogIndexTerm& term : idx.terms) {
            if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
              key_vals.push_back(SqlValue::Integer(*rid));
            } else if (const auto* col_id = std::get_if<ColumnId>(&term.target);
                       col_id != nullptr) {
              if (tbl.rowid_alias.has_value() && tbl.rowid_alias->value == col_id->value) {
                key_vals.push_back(SqlValue::Integer(*rid));
              } else {
                const CatalogColumn& col = tbl.columns[col_id->value];
                if (col.storage_index.has_value() && *col.storage_index < decoded->size()) {
                  key_vals.push_back((*decoded)[*col.storage_index].Clone());
                } else if (col.missing_record_value != nullptr) {
                  key_vals.push_back(col.missing_record_value->Clone());
                } else {
                  key_vals.emplace_back();
                }
              }
            }
          }
          if (auto st = verify_key(key_vals, "row " + std::to_string(*rid)); !st.has_value()) {
            return st;
          }
        }
        pos = tbl_cursor->Next();
        if (!pos.has_value()) {
          if (IsFatalRuntimeError(pos.error().code())) {
            return std::unexpected(std::move(pos.error()));
          }
          break;
        }
      }
      return {};
    }

    const auto pk_id = catalog_->primary_key_index(tid);
    if (!pk_id.has_value()) {
      return {};
    }
    const CatalogIndex& pk_idx = catalog_->index(*pk_id);
    auto pk_cmp = BuildIndexComparisonInfo(pk_idx, false, collations_);
    if (!pk_cmp.has_value()) {
      return {};
    }
    constexpr std::size_t kMissingField = (std::numeric_limits<std::size_t>::max)();
    std::vector<std::size_t> col_to_field(tbl.columns.size(), kMissingField);
    for (std::size_t t = 0U; t < pk_idx.terms.size(); ++t) {
      if (const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
          col_id != nullptr && col_id->value < col_to_field.size()) {
        col_to_field[col_id->value] = t;
      }
    }
    auto tbl_cursor =
        IndexBtreeCursor::Open(database_, PageNumber{tbl.root_page.value}, std::move(*pk_cmp));
    if (!tbl_cursor.has_value()) {
      if (IsFatalRuntimeError(tbl_cursor.error().code())) {
        return std::unexpected(std::move(tbl_cursor.error()));
      }
      return {};
    }
    auto pos = tbl_cursor->First();
    if (!pos.has_value()) {
      if (IsFatalRuntimeError(pos.error().code())) {
        return std::unexpected(std::move(pos.error()));
      }
      return {};
    }
    while (*pos && !ReachedLimit()) {
      if (auto ok = CheckInterrupted(interrupted_); !ok.has_value()) {
        return ok;
      }
      auto payload = tbl_cursor->CopyPayload();
      if (!payload.has_value()) {
        if (IsFatalRuntimeError(payload.error().code())) {
          return std::unexpected(std::move(payload.error()));
        }
        break;
      }
      auto decoded = DecodeRecord(payload->view(), record_options_);
      if (decoded.has_value()) {
        key_vals.clear();
        for (const CatalogIndexTerm& term : idx.terms) {
          if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
            const std::size_t field = col_to_field[col_id->value];
            const CatalogColumn& col = tbl.columns[col_id->value];
            if (field != kMissingField && field < decoded->size()) {
              key_vals.push_back((*decoded)[field].Clone());
            } else if (col.missing_record_value != nullptr) {
              key_vals.push_back(col.missing_record_value->Clone());
            } else {
              key_vals.emplace_back();
            }
          }
        }
        if (auto st = verify_key(key_vals, "row"); !st.has_value()) {
          return st;
        }
      }
      pos = tbl_cursor->Next();
      if (!pos.has_value()) {
        if (IsFatalRuntimeError(pos.error().code())) {
          return std::unexpected(std::move(pos.error()));
        }
        break;
      }
    }
    return {};
  }

  [[nodiscard]] Status CheckTableAndIndexes(TableId tid) {
    const CatalogTable& tbl = catalog_->table(tid);
    if (tbl.root_page.value < 2U) {
      return {};
    }
    std::uint64_t table_rows = 0U;
    if (tbl.without_rowid) {
      const auto pk_id = catalog_->primary_key_index(tid);
      std::optional<IndexComparisonInfo> pk_cmp;
      std::size_t pk_keys = 0U;
      if (pk_id.has_value()) {
        const CatalogIndex& pk_idx = catalog_->index(*pk_id);
        pk_keys = pk_idx.key_term_count;
        if (auto built = BuildIndexComparisonInfo(pk_idx, false, collations_); built.has_value()) {
          pk_cmp = std::move(*built);
        }
      }
      auto cnt = CheckBtreeRoot(PageNumber{tbl.root_page.value}, false, tbl.name,
                                pk_cmp.has_value() ? &*pk_cmp : nullptr,
                                pk_cmp.has_value() ? &*pk_cmp : nullptr, pk_keys, true);
      if (!cnt.has_value()) {
        return std::unexpected(std::move(cnt.error()));
      }
      table_rows = *cnt;
    } else {
      auto cnt = CheckBtreeRoot(PageNumber{tbl.root_page.value}, true, tbl.name, nullptr, nullptr,
                                0U, false);
      if (!cnt.has_value()) {
        return std::unexpected(std::move(cnt.error()));
      }
      table_rows = *cnt;
    }
    if (!ReachedLimit()) {
      if (auto st = CheckTableRowConstraints(tid, tbl); !st.has_value()) {
        return st;
      }
    }
    for (const IndexId idx_id : catalog_->table_indexes(tid)) {
      if (ReachedLimit()) {
        break;
      }
      const CatalogIndex& idx = catalog_->index(idx_id);
      if (idx.root_page.value < 2U || (tbl.without_rowid && idx.root_page == tbl.root_page)) {
        continue;
      }
      std::optional<IndexComparisonInfo> full_cmp;
      std::optional<IndexComparisonInfo> prefix_cmp;
      if (auto built = BuildIndexComparisonInfo(idx, true, collations_); built.has_value()) {
        full_cmp = std::move(*built);
      }
      if (idx.unique) {
        if (auto built = BuildIndexComparisonInfo(idx, false, collations_); built.has_value()) {
          prefix_cmp = std::move(*built);
        }
      }
      auto idx_cnt = CheckBtreeRoot(PageNumber{idx.root_page.value}, false, idx.name,
                                    full_cmp.has_value() ? &*full_cmp : nullptr,
                                    prefix_cmp.has_value() ? &*prefix_cmp : nullptr,
                                    idx.key_term_count, idx.unique);
      if (!idx_cnt.has_value()) {
        return std::unexpected(std::move(idx_cnt.error()));
      }
      if (full_check_ && !ReachedLimit()) {
        std::uint64_t expected_entries = table_rows;
        if (idx.partial_predicate.has_value()) {
          const SyntaxTree& def_tree = catalog_->definition(idx.partial_predicate->definition);
          const std::string_view where_sql =
              SliceSpan(def_tree, def_tree.expression(idx.partial_predicate->expression).span);
          const std::string tbl_sql =
              tbl.database_index == kMainDatabaseIndex
                  ? QualifiedTargetSql(*catalog_, tbl.name)
                  : QuoteIdent(tbl.schema_name) + "." + QuoteIdent(tbl.name);
          const VmAttachedDatabase extra_db_entry{
              .database_index = database_index_,
              .database = &database_,
              .pager = &pager_,
              .writer = nullptr,
          };
          const std::span<const VmAttachedDatabase> extra_dbs =
              database_index_ != kMainDatabaseIndex
                  ? std::span<const VmAttachedDatabase>{&extra_db_entry, 1U}
                  : std::span<const VmAttachedDatabase>{};
          const std::string cnt_sql = "SELECT count(*) FROM " + tbl_sql + " NOT INDEXED WHERE (" +
                                      std::string{where_sql} + ")";
          auto res =
              RunReadOnlyQuery(catalog_, catalog_generation_, main_database_, temporary_storage_,
                               interrupted_, cnt_sql, {}, registrations_, extra_dbs);
          if (!res.has_value()) {
            if (IsFatalRuntimeError(res.error().code())) {
              return std::unexpected(std::move(res.error()));
            }
            AddIssue("partial index predicate evaluation failed for index " + idx.name);
            continue;
          }
          if (!res->rows.empty() && !res->rows[0].empty()) {
            if (const auto iv = res->rows[0][0].integer_value(); iv.has_value() && *iv >= 0) {
              expected_entries = static_cast<std::uint64_t>(*iv);
            }
          }
        }
        if (*idx_cnt != expected_entries) {
          AddIssue("wrong # of entries in index " + idx.name);
        }
        if (!ReachedLimit() && full_cmp.has_value()) {
          if (auto st = CheckSecondaryIndexMembership(tid, tbl, idx, std::move(*full_cmp));
              !st.has_value()) {
            return st;
          }
        }
      }
    }
    return {};
  }

  Pager& pager_;
  BtreeDatabase& database_;
  BtreeDatabase& main_database_;
  CatalogSnapshotPtr catalog_;
  std::uint64_t catalog_generation_ = 0U;
  TemporaryStorageFactory* temporary_storage_ = nullptr;
  const std::atomic<bool>* interrupted_ = nullptr;
  BtreePageGeometry geometry_;
  RecordCodecOptions record_options_{};
  std::uint32_t page_count_ = 0U;
  bool auto_vacuum_ = false;
  std::size_t max_errors_ = 100U;
  bool full_check_ = true;
  const SessionRegistrationSnapshot* registrations_ = nullptr;
  std::uint16_t database_index_ = kMainDatabaseIndex;
  std::span<const Collation* const> collations_{};
  std::vector<std::uint8_t> claimed_{};
  std::vector<std::string> issues_{};
};

[[nodiscard]] Result<std::vector<std::string>> RunLiveIntegrityCheck(
    Pager& pager, BtreeDatabase& database, CatalogSnapshotPtr catalog,
    std::uint64_t catalog_generation, TemporaryStorageFactory* temporary_storage,
    const std::atomic<bool>* interrupted, std::size_t max_errors, bool full_check,
    const std::optional<std::string>& target, const SessionRegistrationSnapshot* registrations,
    std::uint16_t database_index = kMainDatabaseIndex, BtreeDatabase* main_database = nullptr) {
  if (pager.page_count() == 0U) {
    if (target.has_value() && !IsSchemaTableName(*target)) {
      return std::unexpected(PragmaError(ErrorCode::Generic, "no such table: " + *target));
    }
    return std::vector<std::string>{"ok"};
  }
  const DatabaseHeader* const header = pager.header();
  if (header == nullptr) {
    return std::vector<std::string>{"database header is missing"};
  }
  auto geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
  if (!geometry.has_value()) {
    return std::vector<std::string>{std::string{geometry.error().message()}};
  }
  auto rec_opts = RecordOptionsForSchemaFormat(header->schema_format());
  if (!rec_opts.has_value()) {
    return std::vector<std::string>{std::string{rec_opts.error().message()}};
  }
  LiveIntegrityRunner runner(LiveIntegrityRunner::Config{
      .pager = &pager,
      .database = &database,
      .catalog = std::move(catalog),
      .catalog_generation = catalog_generation,
      .temporary_storage = temporary_storage,
      .interrupted = interrupted,
      .geometry = *geometry,
      .record_options = *rec_opts,
      .page_count = pager.page_count(),
      .auto_vacuum = header->largest_root_page().value() != 0U,
      .max_errors = max_errors,
      .full_check = full_check,
      .registrations = registrations,
      .database_index = database_index,
      .main_database = main_database,
  });
  return runner.Run(*header, target);
}

// ============================================================================
// Introspection Builders
// ============================================================================

[[nodiscard]] std::optional<std::uint16_t> ResolvePragmaDatabaseIndex(
    const CatalogSnapshot& catalog, std::optional<SchemaScope> schema_scope,
    const std::optional<std::string>& attached_schema_name) noexcept {
  if (attached_schema_name.has_value()) {
    return catalog.FindSchemaDatabaseIndex(*attached_schema_name);
  }
  if (schema_scope.has_value()) {
    return *schema_scope == SchemaScope::Temp ? kTempDatabaseIndex : kMainDatabaseIndex;
  }
  return std::nullopt;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> BuildTableInfoRows(
    const CatalogSnapshotPtr& catalog, std::string_view target_name, bool xinfo,
    const SessionRegistrationSnapshot* registrations,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto emit_view_rows = [&](ViewId vid) -> Result<std::vector<std::vector<SqlValue>>> {
    std::vector<std::vector<SqlValue>> out;
    const CatalogView& view = catalog->view(vid);
    auto bound_cols = BindViewColumns(catalog, view, registrations);
    if (!bound_cols.has_value()) {
      return std::unexpected(std::move(bound_cols.error()));
    }
    for (std::size_t i = 0U; i < bound_cols->size(); ++i) {
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));
      row.push_back(SqlValue::Text((*bound_cols)[i].name));
      row.push_back(SqlValue::Text(ViewColumnTypeText((*bound_cols)[i])));
      row.push_back(SqlValue::Integer(0));
      row.emplace_back();
      row.push_back(SqlValue::Integer(0));
      if (xinfo) {
        row.push_back(SqlValue::Integer(0));
      }
      out.push_back(std::move(row));
    }
    return out;
  };
  const auto emit_schema_table_rows = [&]() -> std::vector<std::vector<SqlValue>> {
    std::vector<std::vector<SqlValue>> out;
    struct SchemaColDef {
      std::string_view name;
      std::string_view type;
    };
    constexpr std::array<SchemaColDef, 5U> kCols = {{
        {.name = "type", .type = "TEXT"},
        {.name = "name", .type = "TEXT"},
        {.name = "tbl_name", .type = "TEXT"},
        {.name = "rootpage", .type = "INT"},
        {.name = "sql", .type = "TEXT"},
    }};
    for (std::size_t i = 0U; i < kCols.size(); ++i) {
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));
      row.push_back(SqlValue::Text(std::string{kCols[i].name}));
      row.push_back(SqlValue::Text(std::string{kCols[i].type}));
      row.push_back(SqlValue::Integer(0));
      row.emplace_back();
      row.push_back(SqlValue::Integer(0));
      if (xinfo) {
        row.push_back(SqlValue::Integer(0));
      }
      out.push_back(std::move(row));
    }
    return out;
  };
  const auto emit_table_rows = [&](TableId tid) -> std::vector<std::vector<SqlValue>> {
    std::vector<std::vector<SqlValue>> out;
    const CatalogTable& tbl = catalog->table(tid);
    std::vector<std::int64_t> pk_positions(tbl.columns.size(), 0);
    if (tbl.rowid_alias.has_value() && tbl.rowid_alias->value < pk_positions.size()) {
      pk_positions[tbl.rowid_alias->value] = 1;
    } else if (const auto pk_idx_id = catalog->primary_key_index(tid); pk_idx_id.has_value()) {
      const CatalogIndex& pk_idx = catalog->index(*pk_idx_id);
      for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
        if (const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
            col_id != nullptr && col_id->value < pk_positions.size() &&
            pk_positions[col_id->value] == 0) {
          pk_positions[col_id->value] = static_cast<std::int64_t>(t) + 1;
        }
      }
    }
    std::int64_t cid = 0;
    for (std::size_t i = 0U; i < tbl.columns.size(); ++i) {
      const CatalogColumn& col = tbl.columns[i];
      if (!xinfo && col.is_generated()) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(cid++));
      row.push_back(SqlValue::Text(col.name));
      row.push_back(SqlValue::Text(col.declared_type.value_or("")));
      row.push_back(SqlValue::Integer(col.effective_not_null_conflict.has_value() ? 1 : 0));
      if (col.default_expression.has_value()) {
        row.push_back(SqlValue::Text(FormatDefaultExpression(*catalog, *col.default_expression)));
      } else {
        row.emplace_back();
      }
      row.push_back(SqlValue::Integer(pk_positions[i]));
      if (xinfo) {
        const std::int64_t hidden = col.is_virtual() ? 2 : col.is_stored() ? 3 : 0;
        row.push_back(SqlValue::Integer(hidden));
      }
      out.push_back(std::move(row));
    }
    return out;
  };
  if (attached_schema_name.has_value()) {
    const auto db_idx = catalog->FindSchemaDatabaseIndex(*attached_schema_name);
    if (!db_idx.has_value()) {
      return rows;
    }
    if (IsSchemaTableName(target_name)) {
      return emit_schema_table_rows();
    }
    if (const auto tid = catalog->FindTable(target_name, *db_idx); tid.has_value()) {
      return emit_table_rows(*tid);
    }
    return rows;
  }
  if (schema_scope == SchemaScope::Temp) {
    if (IsSchemaTableName(target_name) || CatalogNamesEqual(target_name, "sqlite_temp_schema") ||
        CatalogNamesEqual(target_name, "sqlite_temp_master")) {
      return emit_schema_table_rows();
    }
    if (const auto tid = catalog->FindTable(target_name, kTempDatabaseIndex); tid.has_value()) {
      return emit_table_rows(*tid);
    }
    if (const auto vid = catalog->FindView(target_name, SchemaScope::Temp); vid.has_value()) {
      return emit_view_rows(*vid);
    }
    return rows;
  }
  if (!schema_scope.has_value()) {
    if (CatalogNamesEqual(target_name, "sqlite_temp_schema") ||
        CatalogNamesEqual(target_name, "sqlite_temp_master")) {
      return emit_schema_table_rows();
    }
    if (const auto tid = catalog->FindTable(target_name, kTempDatabaseIndex); tid.has_value()) {
      return emit_table_rows(*tid);
    }
    if (const auto vid = catalog->FindView(target_name, SchemaScope::Temp); vid.has_value()) {
      return emit_view_rows(*vid);
    }
  }
  if (IsSchemaTableName(target_name)) {
    return emit_schema_table_rows();
  }

  const std::optional<TableId> tid = schema_scope == SchemaScope::Main
                                         ? catalog->FindTable(target_name, kMainDatabaseIndex)
                                         : catalog->FindTable(target_name);
  if (tid.has_value()) {
    return emit_table_rows(*tid);
  }

  if (const auto vid = catalog->FindView(target_name, SchemaScope::Main); vid.has_value()) {
    return emit_view_rows(*vid);
  }

  const VirtualTableRegistry* vreg = registrations != nullptr
                                         ? registrations->virtual_table_registry()
                                         : &CoreVirtualTableRegistry();
  std::shared_ptr<VirtualTable> vtab_inst;
  if (const auto vtid = catalog->FindVirtualTable(target_name); vtid.has_value()) {
    vtab_inst = vreg->FindConnectedTable(catalog->virtual_table(*vtid).name);
  } else {
    vtab_inst = vreg->FindEponymousTable(target_name);
  }
  if (vtab_inst != nullptr) {
    const auto& vcols = vtab_inst->schema().columns;
    std::int64_t cid = 0;
    for (const VirtualTableColumnSpec& col : vcols) {
      if (col.hidden && !xinfo) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(cid++));
      row.push_back(SqlValue::Text(col.name));
      row.push_back(SqlValue::Text(col.declared_type.value_or(std::string{})));
      row.push_back(SqlValue::Integer(0));
      row.emplace_back();
      row.push_back(SqlValue::Integer(0));
      if (xinfo) {
        row.push_back(SqlValue::Integer(col.hidden ? 1 : 0));
      }
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildIndexListRows(
    const CatalogSnapshot& catalog, std::string_view target_name,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto db_idx = ResolvePragmaDatabaseIndex(catalog, schema_scope, attached_schema_name);
  if (attached_schema_name.has_value() && !db_idx.has_value()) {
    return rows;
  }
  const auto tid =
      db_idx.has_value() ? catalog.FindTable(target_name, *db_idx) : catalog.FindTable(target_name);
  if (!tid.has_value()) {
    return rows;
  }
  const auto idx_ids = catalog.table_indexes(*tid);
  // SQLite lists indexes in reverse creation order (LIFO linked list).
  std::int64_t seq = 0;
  for (std::size_t i = idx_ids.size(); i > 0U; --i) {
    const CatalogIndex& idx = catalog.index(idx_ids[i - 1U]);
    const char* origin = "c";
    if (idx.origin == IndexOrigin::UniqueConstraint) {
      origin = "u";
    } else if (idx.origin == IndexOrigin::PrimaryKey) {
      origin = "pk";
    }
    std::vector<SqlValue> row;
    row.reserve(5U);
    row.push_back(SqlValue::Integer(seq++));
    row.push_back(SqlValue::Text(idx.name));
    row.push_back(SqlValue::Integer(idx.unique ? 1 : 0));
    row.push_back(SqlValue::Text(origin));
    row.push_back(SqlValue::Integer(idx.partial_predicate.has_value() ? 1 : 0));
    rows.push_back(std::move(row));
  }
  return rows;
}

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildIndexInfoRows(
    const CatalogSnapshot& catalog, std::string_view index_name, bool xinfo,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto db_idx = ResolvePragmaDatabaseIndex(catalog, schema_scope, attached_schema_name);
  if (attached_schema_name.has_value() && !db_idx.has_value()) {
    return rows;
  }
  std::optional<IndexId> iid =
      db_idx.has_value() ? catalog.FindIndex(index_name, *db_idx) : catalog.FindIndex(index_name);
  if (!iid.has_value()) {
    // SQLite falls back to the primary key index when target names a WITHOUT ROWID table.
    const auto tid =
        db_idx.has_value() ? catalog.FindTable(index_name, *db_idx) : catalog.FindTable(index_name);
    if (tid.has_value() && catalog.table(*tid).without_rowid) {
      iid = catalog.primary_key_index(*tid);
    }
  }
  if (!iid.has_value()) {
    return rows;
  }
  const CatalogIndex& idx = catalog.index(*iid);
  const CatalogTable& tbl = catalog.table(idx.table);
  const std::size_t count = xinfo ? idx.terms.size() : idx.key_term_count;
  for (std::size_t t = 0U; t < count; ++t) {
    const CatalogIndexTerm& term = idx.terms[t];
    std::int64_t cid = -1;
    std::optional<std::string> col_name;
    if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
      cid = static_cast<std::int64_t>(col_id->value);
      if (col_id->value < tbl.columns.size()) {
        col_name = tbl.columns[col_id->value].name;
      }
    } else if (std::holds_alternative<SchemaExpression>(term.target)) {
      cid = -2;
    } else {
      cid = -1;
    }
    std::vector<SqlValue> row;
    row.reserve(xinfo ? 6U : 3U);
    row.push_back(SqlValue::Integer(static_cast<std::int64_t>(t)));
    row.push_back(SqlValue::Integer(cid));
    if (col_name.has_value()) {
      row.push_back(SqlValue::Text(*col_name));
    } else {
      row.emplace_back();
    }
    if (xinfo) {
      row.push_back(SqlValue::Integer(term.order == SortOrder::Descending ? 1 : 0));
      row.push_back(SqlValue::Text(term.collation_name));
      row.push_back(SqlValue::Integer(t < idx.key_term_count ? 1 : 0));
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildForeignKeyListRows(
    const CatalogSnapshot& catalog, std::string_view target_name,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto db_idx = ResolvePragmaDatabaseIndex(catalog, schema_scope, attached_schema_name);
  if (attached_schema_name.has_value() && !db_idx.has_value()) {
    return rows;
  }
  const auto tid =
      db_idx.has_value() ? catalog.FindTable(target_name, *db_idx) : catalog.FindTable(target_name);
  if (!tid.has_value()) {
    return rows;
  }
  const CatalogTable& tbl = catalog.table(*tid);
  // SQLite lists foreign keys in reverse declaration order (LIFO linked list).
  std::int64_t fk_id = 0;
  for (std::size_t i = tbl.foreign_keys.size(); i > 0U; --i) {
    const CatalogForeignKey& fk = tbl.foreign_keys[i - 1U];
    for (std::size_t seq = 0U; seq < fk.child_columns.size(); ++seq) {
      std::vector<SqlValue> row;
      row.reserve(8U);
      row.push_back(SqlValue::Integer(fk_id));
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(seq)));
      row.push_back(SqlValue::Text(fk.parent_table));
      const std::size_t cidx = fk.child_columns[seq].value;
      row.push_back(SqlValue::Text(cidx < tbl.columns.size() ? tbl.columns[cidx].name : ""));
      if (seq < fk.parent_columns.size()) {
        row.push_back(SqlValue::Text(fk.parent_columns[seq]));
      } else {
        row.emplace_back();
      }
      row.push_back(SqlValue::Text(std::string{ForeignKeyActionText(fk.on_update)}));
      row.push_back(SqlValue::Text(std::string{ForeignKeyActionText(fk.on_delete)}));
      row.push_back(SqlValue::Text("NONE"));
      rows.push_back(std::move(row));
    }
    ++fk_id;
  }
  return rows;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> BuildTableListRows(
    const CatalogSnapshotPtr& catalog, const std::optional<std::string>& filter,
    const SessionRegistrationSnapshot* registrations, bool temp_schema_active,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto matches = [&](std::string_view name) {
    return !filter.has_value() || CatalogNamesEqual(name, *filter);
  };
  const bool filter_attached = attached_schema_name.has_value();
  const bool include_main =
      !filter_attached && (!schema_scope.has_value() || *schema_scope == SchemaScope::Main);
  const bool include_temp =
      !filter_attached &&
      ((!schema_scope.has_value() && (temp_schema_active || catalog->has_temp_objects())) ||
       schema_scope == SchemaScope::Temp);
  if (include_main) {
    for (const CatalogTable& tbl : catalog->tables()) {
      if (tbl.database_index != kMainDatabaseIndex || !matches(tbl.name)) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(tbl.name));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(tbl.columns.size())));
      row.push_back(SqlValue::Integer(tbl.without_rowid ? 1 : 0));
      row.push_back(SqlValue::Integer(tbl.strict ? 1 : 0));
      rows.push_back(std::move(row));
    }
    for (const CatalogView& view : catalog->views()) {
      if (view.scope != SchemaScope::Main || !matches(view.name)) {
        continue;
      }
      std::int64_t ncol = 0;
      if (auto cols = BindViewColumns(catalog, view, registrations); cols.has_value()) {
        ncol = static_cast<std::int64_t>(cols->size());
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(view.name));
      row.push_back(SqlValue::Text("view"));
      row.push_back(SqlValue::Integer(ncol));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
    const VirtualTableRegistry* vreg = registrations != nullptr
                                           ? registrations->virtual_table_registry()
                                           : &CoreVirtualTableRegistry();
    for (const CatalogVirtualTable& cvtab : catalog->virtual_tables()) {
      if (!matches(cvtab.name)) {
        continue;
      }
      std::int64_t ncol = 0;
      std::int64_t wr = 0;
      if (const auto inst = vreg->FindConnectedTable(cvtab.name); inst != nullptr) {
        for (const VirtualTableColumnSpec& col : inst->schema().columns) {
          if (!col.hidden) {
            ++ncol;
          }
        }
        wr = inst->schema().without_rowid ? 1 : 0;
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(cvtab.name));
      row.push_back(SqlValue::Text("virtual"));
      row.push_back(SqlValue::Integer(ncol));
      row.push_back(SqlValue::Integer(wr));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
    if (matches("sqlite_schema") ||
        (filter.has_value() && CatalogNamesEqual(*filter, "sqlite_master"))) {
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text("sqlite_schema"));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(5));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
  }
  if (include_temp) {
    for (const CatalogTable& tbl : catalog->tables()) {
      if (tbl.database_index != kTempDatabaseIndex || !matches(tbl.name)) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("temp"));
      row.push_back(SqlValue::Text(tbl.name));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(tbl.columns.size())));
      row.push_back(SqlValue::Integer(tbl.without_rowid ? 1 : 0));
      row.push_back(SqlValue::Integer(tbl.strict ? 1 : 0));
      rows.push_back(std::move(row));
    }
    for (const CatalogView& view : catalog->views()) {
      if (view.scope != SchemaScope::Temp || !matches(view.name)) {
        continue;
      }
      std::int64_t ncol = 0;
      if (auto cols = BindViewColumns(catalog, view, registrations); cols.has_value()) {
        ncol = static_cast<std::int64_t>(cols->size());
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("temp"));
      row.push_back(SqlValue::Text(view.name));
      row.push_back(SqlValue::Text("view"));
      row.push_back(SqlValue::Integer(ncol));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
    if (matches("sqlite_temp_schema") ||
        (filter.has_value() &&
         (CatalogNamesEqual(*filter, "sqlite_temp_master") ||
          (schema_scope == SchemaScope::Temp && (CatalogNamesEqual(*filter, "sqlite_schema") ||
                                                 CatalogNamesEqual(*filter, "sqlite_master")))))) {
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("temp"));
      row.push_back(SqlValue::Text("sqlite_temp_schema"));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(5));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
  }
  if (!schema_scope.has_value()) {
    for (const CatalogAttachedSchema& attached : catalog->attached_schemas()) {
      if (filter_attached && !CatalogNamesEqual(attached.schema_name, *attached_schema_name)) {
        continue;
      }
      for (const CatalogTable& tbl : catalog->tables()) {
        if (tbl.database_index != attached.database_index || !matches(tbl.name)) {
          continue;
        }
        std::vector<SqlValue> row;
        row.reserve(6U);
        row.push_back(SqlValue::Text(attached.schema_name));
        row.push_back(SqlValue::Text(tbl.name));
        row.push_back(SqlValue::Text("table"));
        row.push_back(SqlValue::Integer(static_cast<std::int64_t>(tbl.columns.size())));
        row.push_back(SqlValue::Integer(tbl.without_rowid ? 1 : 0));
        row.push_back(SqlValue::Integer(tbl.strict ? 1 : 0));
        rows.push_back(std::move(row));
      }
      if (matches("sqlite_schema") ||
          (filter.has_value() && CatalogNamesEqual(*filter, "sqlite_master"))) {
        std::vector<SqlValue> row;
        row.reserve(6U);
        row.push_back(SqlValue::Text(attached.schema_name));
        row.push_back(SqlValue::Text("sqlite_schema"));
        row.push_back(SqlValue::Text("table"));
        row.push_back(SqlValue::Integer(5));
        row.push_back(SqlValue::Integer(0));
        row.push_back(SqlValue::Integer(0));
        rows.push_back(std::move(row));
      }
    }
  }
  return rows;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> SingleScalarRow(SqlValue value) {
  std::vector<std::vector<SqlValue>> rows;
  std::vector<SqlValue> row;
  row.push_back(std::move(value));
  rows.push_back(std::move(row));
  return rows;
}

// Matches SQLite getSafetyLevel + `(iLevel + 1) & 0x07` (with 0 clamped to 1 -> level 0).
[[nodiscard]] std::uint8_t ParseSynchronousLevel(const std::optional<std::string>& text,
                                                 const std::optional<std::int64_t>& int_val) {
  if (text.has_value() && !text->empty()) {
    const auto first = static_cast<unsigned char>(text->front());
    if (first >= '0' && first <= '9' && int_val.has_value()) {
      auto safety = static_cast<std::uint8_t>((static_cast<std::uint64_t>(*int_val) + 1U) & 0x07U);
      if (safety == 0U) {
        safety = 1U;
      }
      return static_cast<std::uint8_t>(safety - 1U);
    }
    const std::string_view sv = *text;
    if (CatalogNamesEqual(sv, "off") || CatalogNamesEqual(sv, "no") ||
        CatalogNamesEqual(sv, "false")) {
      return 0U;
    }
    if (CatalogNamesEqual(sv, "full")) {
      return 2U;
    }
    if (CatalogNamesEqual(sv, "extra")) {
      return 3U;
    }
    // ON, YES, TRUE, NORMAL, negative numbers, and unrecognized strings default to NORMAL (1).
    return 1U;
  }
  return 1U;
}

}  // namespace

std::vector<ResultColumnMetadata> PragmaResultColumns(const BoundPragma& pragma) {
  std::vector<ResultColumnMetadata> cols;
  const auto add = [&](std::initializer_list<const char*> names) {
    cols.reserve(names.size());
    for (const char* name : names) {
      cols.push_back(MakePragmaColumn(name));
    }
  };
  switch (pragma.kind) {
    case BoundPragmaKind::NoOp:
      return cols;
    case BoundPragmaKind::RecursiveTriggers:
    case BoundPragmaKind::ForeignKeys:
    case BoundPragmaKind::DeferForeignKeys:
    case BoundPragmaKind::ReverseUnorderedSelects:
      if (!pragma.has_argument) {
        add({pragma.kind == BoundPragmaKind::RecursiveTriggers  ? "recursive_triggers"
             : pragma.kind == BoundPragmaKind::ForeignKeys      ? "foreign_keys"
             : pragma.kind == BoundPragmaKind::DeferForeignKeys ? "defer_foreign_keys"
                                                                : "reverse_unordered_selects"});
      }
      return cols;
    case BoundPragmaKind::ForeignKeyCheck:
      add({"table", "rowid", "parent", "fkid"});
      return cols;
    case BoundPragmaKind::ForeignKeyList:
      add({"id", "seq", "table", "from", "to", "on_update", "on_delete", "match"});
      return cols;
    case BoundPragmaKind::TableInfo:
      add({"cid", "name", "type", "notnull", "dflt_value", "pk"});
      return cols;
    case BoundPragmaKind::TableXInfo:
      add({"cid", "name", "type", "notnull", "dflt_value", "pk", "hidden"});
      return cols;
    case BoundPragmaKind::IndexList:
      add({"seq", "name", "unique", "origin", "partial"});
      return cols;
    case BoundPragmaKind::IndexInfo:
      add({"seqno", "cid", "name"});
      return cols;
    case BoundPragmaKind::IndexXInfo:
      add({"seqno", "cid", "name", "desc", "coll", "key"});
      return cols;
    case BoundPragmaKind::TableList:
      add({"schema", "name", "type", "ncol", "wr", "strict"});
      return cols;
    case BoundPragmaKind::DatabaseList:
      add({"seq", "name", "file"});
      return cols;
    case BoundPragmaKind::IntegrityCheck:
      add({"integrity_check"});
      return cols;
    case BoundPragmaKind::QuickCheck:
      add({"quick_check"});
      return cols;
    case BoundPragmaKind::JournalMode:
      add({"journal_mode"});
      return cols;
    case BoundPragmaKind::WalCheckpoint:
      add({"busy", "log", "checkpointed"});
      return cols;
    case BoundPragmaKind::WalAutoCheckpoint:
      add({"wal_autocheckpoint"});
      return cols;
    case BoundPragmaKind::Synchronous:
      if (!pragma.has_argument) {
        add({"synchronous"});
      }
      return cols;
    case BoundPragmaKind::PageSize:
      if (!pragma.has_argument) {
        add({"page_size"});
      }
      return cols;
    case BoundPragmaKind::CacheSize:
      if (!pragma.has_argument) {
        add({"cache_size"});
      }
      return cols;
    case BoundPragmaKind::PageCount:
      add({"page_count"});
      return cols;
    case BoundPragmaKind::FreelistCount:
      add({"freelist_count"});
      return cols;
    case BoundPragmaKind::UserVersion:
      if (!pragma.has_argument) {
        add({"user_version"});
      }
      return cols;
    case BoundPragmaKind::SchemaVersion:
      if (!pragma.has_argument) {
        add({"schema_version"});
      }
      return cols;
    case BoundPragmaKind::ApplicationId:
      if (!pragma.has_argument) {
        add({"application_id"});
      }
      return cols;
    case BoundPragmaKind::Encoding:
      if (!pragma.has_argument) {
        add({"encoding"});
      }
      return cols;
    case BoundPragmaKind::BusyTimeout:
      add({"timeout"});
      return cols;
  }
  return cols;
}

Result<std::vector<std::vector<SqlValue>>> ExecutePragma(const BoundPragma& pragma,
                                                         const PragmaExecutionContext& ctx) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return std::unexpected(std::move(ok.error()));
  }

  // Helper to run a read-snapshot callback with refreshed catalog.
  std::span<const VmAttachedDatabase> active_extra_reads{};
  const auto with_read_snapshot = [&](auto&& fn) -> Result<std::vector<std::vector<SqlValue>>> {
    auto read_stmt = ctx.coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!read_stmt.has_value()) {
      return std::unexpected(std::move(read_stmt.error()));
    }
    ExtraStatementGroup extra_reads;
    if (ctx.attached_dbs != nullptr && !ctx.attached_dbs->empty()) {
      if (auto ex = ctx.attached_dbs->BeginExtraStatements(
              std::nullopt, false, StatementRollbackMode::StatementScope, extra_reads);
          !ex.has_value()) {
        auto rolled = read_stmt->Rollback(ex.error().code());
        return std::unexpected(!rolled.has_value()
                                   ? CombineErrors(ex.error(), rolled.error(), "PRAGMA rollback")
                                   : std::move(ex.error()));
      }
    }
    std::vector<AttachedCatalogDatabase> attached_sources;
    BtreeDatabase* temp_db_ptr = nullptr;
    if (ctx.attached_dbs != nullptr && !ctx.attached_dbs->empty()) {
      if (ctx.attached_dbs->NeedsCatalogReload()) {
        *ctx.catalog_initialized = false;
      }
      temp_db_ptr = ctx.attached_dbs->temp_database();
      ctx.attached_dbs->FillCatalogSources(attached_sources);
    }
    auto refreshed = RefreshCatalogSnapshot(*ctx.database, *ctx.catalog, *ctx.catalog_initialized,
                                            *ctx.catalog_generation, ctx.temp_schema_entries,
                                            temp_db_ptr, attached_sources);
    if (!refreshed.has_value()) {
      [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(refreshed.error().code());
      auto rolled = read_stmt->Rollback(refreshed.error().code());
      return std::unexpected(!rolled.has_value() ? CombineErrors(refreshed.error(), rolled.error(),
                                                                 "PRAGMA catalog refresh rollback")
                                                 : std::move(refreshed.error()));
    }
    if (ctx.attached_dbs != nullptr) {
      ctx.attached_dbs->RecordLoadedCatalogCookies();
    }
    active_extra_reads = extra_reads.vm_views;
    auto result = fn();
    active_extra_reads = {};
    if (!result.has_value()) {
      [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(result.error().code());
      auto rolled = read_stmt->Rollback(result.error().code());
      return std::unexpected(!rolled.has_value()
                                 ? CombineErrors(result.error(), rolled.error(), "PRAGMA rollback")
                                 : std::move(result.error()));
    }
    if (auto ex_closed = extra_reads.Succeed(); !ex_closed.has_value()) {
      [[maybe_unused]] const Status rb = read_stmt->Rollback(ex_closed.error().code());
      return std::unexpected(std::move(ex_closed.error()));
    }
    if (auto closed = read_stmt->Succeed(); !closed.has_value()) {
      return std::unexpected(std::move(closed.error()));
    }
    return result;
  };

  switch (pragma.kind) {
    case BoundPragmaKind::NoOp:
      return std::vector<std::vector<SqlValue>>{};

    case BoundPragmaKind::RecursiveTriggers:
      if (pragma.bool_value.has_value()) {
        *ctx.recursive_triggers = *pragma.bool_value;
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.recursive_triggers ? 1 : 0));

    case BoundPragmaKind::ForeignKeys:
      if (pragma.bool_value.has_value()) {
        // SQLite rule: toggling PRAGMA foreign_keys inside an active transaction is a no-op.
        if (ctx.coordinator->autocommit() && *ctx.foreign_keys != *pragma.bool_value) {
          *ctx.foreign_keys = *pragma.bool_value;
          ++(*ctx.fk_config_generation);
        }
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.foreign_keys ? 1 : 0));

    case BoundPragmaKind::DeferForeignKeys:
      if (pragma.bool_value.has_value()) {
        *ctx.defer_foreign_keys = *pragma.bool_value;
        if (!(*pragma.bool_value)) {
          *ctx.deferred_fk_violations = 0;
          *ctx.deferred_imm_fk_violations = 0;
        }
        ++(*ctx.fk_config_generation);
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.defer_foreign_keys ? 1 : 0));

    case BoundPragmaKind::ReverseUnorderedSelects:
      if (pragma.bool_value.has_value()) {
        if (*ctx.reverse_unordered_selects != *pragma.bool_value) {
          *ctx.reverse_unordered_selects = *pragma.bool_value;
          ++(*ctx.fk_config_generation);
        }
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.reverse_unordered_selects ? 1 : 0));

    case BoundPragmaKind::ForeignKeyCheck:
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        auto checked = ExecuteForeignKeyCheck(
            *ctx.catalog, *ctx.catalog_generation, *ctx.database, ctx.temporary_storage,
            ctx.interrupted, pragma.target_name, ctx.registrations, active_extra_reads);
        if (!checked.has_value()) {
          return std::unexpected(std::move(checked.error()));
        }
        std::vector<std::vector<SqlValue>> rows;
        rows.reserve(checked->size());
        for (const auto& v : *checked) {
          std::vector<SqlValue> row;
          row.reserve(4U);
          row.push_back(SqlValue::Text(v.table));
          if (v.rowid.has_value()) {
            row.push_back(SqlValue::Integer(*v.rowid));
          } else {
            row.emplace_back();
          }
          row.push_back(SqlValue::Text(v.parent));
          row.push_back(SqlValue::Integer(v.fkid));
          rows.push_back(std::move(row));
        }
        return rows;
      });

    case BoundPragmaKind::TableInfo:
    case BoundPragmaKind::TableXInfo:
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildTableInfoRows(*ctx.catalog, *pragma.target_name,
                                  pragma.kind == BoundPragmaKind::TableXInfo, ctx.registrations,
                                  pragma.schema_scope, pragma.attached_schema_name);
      });

    case BoundPragmaKind::IndexList:
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildIndexListRows(**ctx.catalog, *pragma.target_name, pragma.schema_scope,
                                  pragma.attached_schema_name);
      });

    case BoundPragmaKind::IndexInfo:
    case BoundPragmaKind::IndexXInfo:
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildIndexInfoRows(**ctx.catalog, *pragma.target_name,
                                  pragma.kind == BoundPragmaKind::IndexXInfo, pragma.schema_scope,
                                  pragma.attached_schema_name);
      });

    case BoundPragmaKind::ForeignKeyList:
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildForeignKeyListRows(**ctx.catalog, *pragma.target_name, pragma.schema_scope,
                                       pragma.attached_schema_name);
      });

    case BoundPragmaKind::TableList:
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildTableListRows(*ctx.catalog, pragma.target_name, ctx.registrations,
                                  ctx.temp_schema_active || (ctx.attached_dbs != nullptr &&
                                                             ctx.attached_dbs->has_temp_database()),
                                  pragma.schema_scope, pragma.attached_schema_name);
      });

    case BoundPragmaKind::DatabaseList: {
      std::vector<std::vector<SqlValue>> rows;
      std::vector<SqlValue> row;
      row.reserve(3U);
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(std::string{ctx.display_path}));
      rows.push_back(std::move(row));
      if (ctx.attached_dbs != nullptr) {
        ctx.attached_dbs->FillDatabaseListRows(
            rows, ctx.temp_schema_active || !ctx.temp_schema_entries.empty());
      } else if (ctx.temp_schema_active || !ctx.temp_schema_entries.empty()) {
        std::vector<SqlValue> temp_row;
        temp_row.reserve(3U);
        temp_row.push_back(SqlValue::Integer(1));
        temp_row.push_back(SqlValue::Text("temp"));
        temp_row.push_back(SqlValue::Text(""));
        rows.push_back(std::move(temp_row));
      }
      return rows;
    }

    case BoundPragmaKind::IntegrityCheck:
    case BoundPragmaKind::QuickCheck:
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        // SQLite treats PRAGMA integrity_check(0) or negative values as default 100.
        const std::int64_t raw_max = pragma.int_value.value_or(100);
        const std::size_t max_errors =
            raw_max <= 0 ? 100U : static_cast<std::size_t>(std::min<std::int64_t>(raw_max, 10000));
        Pager* check_pager = ctx.pager;
        BtreeDatabase* check_db = ctx.database;
        std::uint16_t check_db_index = kMainDatabaseIndex;
        if (const auto db_idx = ResolvePragmaDatabaseIndex(**ctx.catalog, pragma.schema_scope,
                                                           pragma.attached_schema_name);
            db_idx.has_value() && *db_idx != kMainDatabaseIndex) {
          const AttachedDatabaseSlot* slot =
              ctx.attached_dbs != nullptr ? ctx.attached_dbs->FindSlot(*db_idx) : nullptr;
          if (slot == nullptr) {
            return SingleScalarRow(SqlValue::Text("ok"));
          }
          check_pager = slot->pager;
          check_db = slot->database;
          check_db_index = *db_idx;
        }
        auto messages = RunLiveIntegrityCheck(
            *check_pager, *check_db, *ctx.catalog, *ctx.catalog_generation, ctx.temporary_storage,
            ctx.interrupted, max_errors, pragma.kind == BoundPragmaKind::IntegrityCheck,
            pragma.target_name, ctx.registrations, check_db_index, ctx.database);
        if (!messages.has_value()) {
          return std::unexpected(std::move(messages.error()));
        }
        std::vector<std::vector<SqlValue>> rows;
        rows.reserve(messages->size());
        for (std::string& msg : *messages) {
          std::vector<SqlValue> row;
          row.push_back(SqlValue::Text(std::move(msg)));
          rows.push_back(std::move(row));
        }
        return rows;
      });

    case BoundPragmaKind::JournalMode: {
      if (ctx.in_memory) {
        return SingleScalarRow(SqlValue::Text("memory"));
      }
      const auto mode_name = [](JournalMode mode) -> std::string {
        return mode == JournalMode::Wal ? "wal" : "delete";
      };
      if (!pragma.has_argument || !pragma.text_value.has_value()) {
        return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
          return SingleScalarRow(SqlValue::Text(mode_name(ctx.coordinator->journal_mode())));
        });
      }
      const std::string_view req = *pragma.text_value;
      std::optional<JournalMode> requested;
      if (CatalogNamesEqual(req, "wal")) {
        requested = JournalMode::Wal;
      } else if (CatalogNamesEqual(req, "delete")) {
        requested = JournalMode::Delete;
      }
      // Once the pager has dirtied pages (>= kWriterCacheModified), SQLite silently returns the
      // unchanged current mode. In kWriterLocked (BEGIN IMMEDIATE) or deferred BEGIN, switching
      // into/out of WAL errors cleanly.
      const PagerState pstate = ctx.pager->state();
      if (!requested.has_value() || pstate == PagerState::WriterCacheModified ||
          pstate == PagerState::WriterDatabaseModified || pstate == PagerState::WriterFinished) {
        return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
          return SingleScalarRow(SqlValue::Text(mode_name(ctx.coordinator->journal_mode())));
        });
      }
      if (!ctx.coordinator->autocommit()) {
        // Probe live mode under the existing transaction before checking whether it differs.
        auto probe = with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
          return SingleScalarRow(SqlValue::Text(mode_name(ctx.coordinator->journal_mode())));
        });
        if (!probe.has_value()) {
          return std::unexpected(std::move(probe.error()));
        }
        if (ctx.coordinator->journal_mode() == *requested) {
          return probe;
        }
        return std::unexpected(PragmaError(
            ErrorCode::Generic, std::string{"cannot change "} +
                                    (*requested == JournalMode::Wal ? "into" : "out of") +
                                    " wal mode from within a transaction"));
      }
      auto switched = ctx.coordinator->SetJournalMode(*requested);
      if (!switched.has_value()) {
        return std::unexpected(std::move(switched.error()));
      }
      return SingleScalarRow(SqlValue::Text(mode_name(*switched)));
    }

    case BoundPragmaKind::WalCheckpoint: {
      if (ctx.pager->state() != PagerState::Open) {
        return std::unexpected(PragmaError(ErrorCode::Locked, "database table is locked"));
      }
      if (ctx.in_memory) {
        std::vector<std::vector<SqlValue>> rows;
        std::vector<SqlValue> row;
        row.reserve(3U);
        row.push_back(SqlValue::Integer(0));
        row.push_back(SqlValue::Integer(-1));
        row.push_back(SqlValue::Integer(-1));
        rows.push_back(std::move(row));
        return rows;
      }
      WalCheckpointMode mode = WalCheckpointMode::Passive;
      if (pragma.text_value.has_value()) {
        if (CatalogNamesEqual(*pragma.text_value, "full")) {
          mode = WalCheckpointMode::Full;
        } else if (CatalogNamesEqual(*pragma.text_value, "restart")) {
          mode = WalCheckpointMode::Restart;
        } else if (CatalogNamesEqual(*pragma.text_value, "truncate")) {
          mode = WalCheckpointMode::Truncate;
        } else if (CatalogNamesEqual(*pragma.text_value, "noop")) {
          mode = WalCheckpointMode::NoOp;
        }
      }
      auto ckpt = ctx.coordinator->CheckpointWal(mode);
      if (!ckpt.has_value()) {
        return std::unexpected(std::move(ckpt.error()));
      }
      std::vector<std::vector<SqlValue>> rows;
      std::vector<SqlValue> row;
      row.reserve(3U);
      if (ctx.coordinator->journal_mode() != JournalMode::Wal) {
        row.push_back(SqlValue::Integer(0));
        row.push_back(SqlValue::Integer(-1));
        row.push_back(SqlValue::Integer(-1));
      } else {
        row.push_back(SqlValue::Integer(ckpt->busy ? 1 : 0));
        row.push_back(SqlValue::Integer(static_cast<std::int64_t>(ckpt->log_frames)));
        row.push_back(SqlValue::Integer(static_cast<std::int64_t>(ckpt->checkpointed_frames)));
      }
      rows.push_back(std::move(row));
      return rows;
    }

    case BoundPragmaKind::WalAutoCheckpoint: {
      if (pragma.has_argument) {
        const std::int64_t raw = pragma.int_value.value_or(0);
        const std::uint32_t threshold =
            raw <= 0
                ? 0U
                : static_cast<std::uint32_t>(std::min<std::int64_t>(
                      raw, static_cast<std::int64_t>((std::numeric_limits<std::uint32_t>::max)())));
        ctx.coordinator->SetWalAutoCheckpoint(threshold);
      }
      return SingleScalarRow(
          SqlValue::Integer(static_cast<std::int64_t>(ctx.coordinator->wal_auto_checkpoint())));
    }

    case BoundPragmaKind::Synchronous: {
      if (!pragma.has_argument) {
        return SingleScalarRow(
            SqlValue::Integer(static_cast<std::int64_t>(ctx.coordinator->synchronous_level())));
      }
      if (!ctx.coordinator->autocommit()) {
        return std::unexpected(PragmaError(ErrorCode::Generic,
                                           "Safety level may not be changed inside a transaction"));
      }
      ctx.coordinator->SetSynchronousLevel(
          ParseSynchronousLevel(pragma.text_value, pragma.int_value));
      return std::vector<std::vector<SqlValue>>{};
    }

    case BoundPragmaKind::PageSize: {
      if (!pragma.has_argument) {
        return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
          return SingleScalarRow(
              SqlValue::Integer(static_cast<std::int64_t>(ctx.pager->page_size().value())));
        });
      }
      if (pragma.int_value.has_value() && *pragma.int_value >= 512 && *pragma.int_value <= 65536) {
        const auto sz = static_cast<std::size_t>(*pragma.int_value);
        if (std::has_single_bit(sz)) {
          if (auto st = ctx.coordinator->SetEmptyDatabasePageSize(ByteCount{sz}); !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
        }
      }
      return std::vector<std::vector<SqlValue>>{};
    }

    case BoundPragmaKind::CacheSize: {
      if (!pragma.has_argument) {
        return SingleScalarRow(SqlValue::Integer(*ctx.configured_cache_size));
      }
      const std::int64_t requested = pragma.int_value.value_or(0);
      *ctx.configured_cache_size = requested;
      const std::size_t page_bytes = std::max<std::size_t>(512U, ctx.pager->page_size().value());
      std::size_t pages = 1U;
      if (requested < 0) {
        const std::uint64_t kib = static_cast<std::uint64_t>(-(requested + 1)) + 1U;
        const std::uint64_t bytes =
            kib > ((std::numeric_limits<std::uint64_t>::max)() / 1024U) ? 0U : kib * 1024U;
        pages = bytes == 0U
                    ? 1U
                    : static_cast<std::size_t>(std::max<std::uint64_t>(1U, bytes / page_bytes));
      } else if (requested > 0) {
        pages = static_cast<std::size_t>(std::min<std::int64_t>(
            requested, static_cast<std::int64_t>((std::numeric_limits<std::uint32_t>::max)())));
      }
      ctx.coordinator->SetCacheCapacityPages(pages);
      return std::vector<std::vector<SqlValue>>{};
    }

    case BoundPragmaKind::PageCount:
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return SingleScalarRow(
            SqlValue::Integer(static_cast<std::int64_t>(ctx.pager->page_count())));
      });

    case BoundPragmaKind::FreelistCount:
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        const std::uint32_t count =
            ctx.pager->header() != nullptr ? ctx.pager->header()->freelist_page_count() : 0U;
        return SingleScalarRow(SqlValue::Integer(static_cast<std::int64_t>(count)));
      });

    case BoundPragmaKind::UserVersion:
    case BoundPragmaKind::SchemaVersion:
    case BoundPragmaKind::ApplicationId:
      // Header write mutations are handled in WriteStatement::Impl::StepPragmaHeaderWrite so
      // active_statement retention and CompletePendingSuccess() work uniformly.
      return with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        std::uint32_t raw = 0U;
        if (ctx.pager->header() != nullptr) {
          if (pragma.kind == BoundPragmaKind::UserVersion) {
            raw = ctx.pager->header()->user_version();
          } else if (pragma.kind == BoundPragmaKind::SchemaVersion) {
            raw = ctx.pager->header()->schema_cookie();
          } else {
            raw = ctx.pager->header()->application_id();
          }
        }
        return SingleScalarRow(
            SqlValue::Integer(static_cast<std::int64_t>(static_cast<std::int32_t>(raw))));
      });

    case BoundPragmaKind::Encoding: {
      if (!pragma.has_argument) {
        return SingleScalarRow(SqlValue::Text("UTF-8"));
      }
      // On an uninitialized database, reject unsupported or invalid encodings (matching SQLite).
      bool db_empty = false;
      auto probed = with_read_snapshot([&]() -> Result<std::vector<std::vector<SqlValue>>> {
        db_empty = (ctx.pager->page_count() == 0U);
        return std::vector<std::vector<SqlValue>>{};
      });
      if (!probed.has_value()) {
        return std::unexpected(std::move(probed.error()));
      }
      if (pragma.text_value.has_value()) {
        const std::string_view enc = *pragma.text_value;
        const bool is_utf8 = CatalogNamesEqual(enc, "UTF-8") || CatalogNamesEqual(enc, "UTF8");
        const bool is_utf16 =
            CatalogNamesEqual(enc, "UTF-16") || CatalogNamesEqual(enc, "UTF16") ||
            CatalogNamesEqual(enc, "UTF-16le") || CatalogNamesEqual(enc, "UTF-16be") ||
            CatalogNamesEqual(enc, "UTF16le") || CatalogNamesEqual(enc, "UTF16be");
        if (!is_utf8 && !is_utf16) {
          return std::unexpected(
              PragmaError(ErrorCode::Generic, "unsupported encoding: " + *pragma.text_value));
        }
        if (db_empty && is_utf16) {
          return std::unexpected(
              PragmaError(ErrorCode::Protocol, "UTF-16 encoding is not supported"));
        }
      }
      return std::vector<std::vector<SqlValue>>{};
    }

    case BoundPragmaKind::BusyTimeout: {
      if (pragma.has_argument) {
        const std::int64_t ms = std::max<std::int64_t>(0, pragma.int_value.value_or(0));
        *ctx.busy_timeout_ms = ms;
        if (ctx.custom_busy_handler != nullptr) {
          *ctx.custom_busy_handler = {};
        }
        ctx.coordinator->SetBusyTimeout(std::chrono::milliseconds{ms});
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.busy_timeout_ms));
    }
  }
  return std::vector<std::vector<SqlValue>>{};
}

}  // namespace modern_sqlite::session_detail
