#include "write_session_vtab.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "../syntax/token_text.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_sql_runner.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers_internal.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail {
namespace {

constexpr std::size_t kMaxVirtualParameters = 32'766U;

[[nodiscard]] Error VtabError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Status CheckInterrupt(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(VtabError(ErrorCode::Interrupted, "interrupted"));
  }
  return {};
}

[[nodiscard]] std::string_view SliceSpan(const SyntaxTree& tree, SourceSpan span) noexcept {
  const std::string_view bytes = tree.source().bytes();
  const std::size_t begin = std::min(span.begin().value(), bytes.size());
  const std::size_t length = std::min(span.length().value(), bytes.size() - begin);
  return std::string_view{bytes.data() + begin, length};
}

[[nodiscard]] Result<std::string> DequoteIdent(const SyntaxTree& tree, SourceSpan span) {
  auto decoded = internal::DequoteSqlToken(SliceSpan(tree, span));
  if (!decoded.has_value()) {
    return std::unexpected(VtabError(ErrorCode::Generic, "invalid identifier in statement"));
  }
  return std::move(*decoded);
}

[[nodiscard]] std::string QuoteIdent(std::string_view name) {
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

[[nodiscard]] bool IsRowIdName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "rowid") || CatalogNamesEqual(name, "_rowid_") ||
         CatalogNamesEqual(name, "oid");
}

[[nodiscard]] VirtualTableConflictAction MapConflictAction(ConflictAction action) noexcept {
  switch (action) {
    case ConflictAction::Rollback:
      return VirtualTableConflictAction::Rollback;
    case ConflictAction::Ignore:
      return VirtualTableConflictAction::Ignore;
    case ConflictAction::Fail:
      return VirtualTableConflictAction::Fail;
    case ConflictAction::Replace:
      return VirtualTableConflictAction::Replace;
    case ConflictAction::Abort:
    case ConflictAction::Default:
      return VirtualTableConflictAction::Abort;
  }
  return VirtualTableConflictAction::Abort;
}

struct CollectedVtabParameters {
  std::vector<std::optional<std::string>> names{};
  std::vector<TriggeredParameterOccurrence> occurrences{};
};

[[nodiscard]] Result<CollectedVtabParameters> CollectParameters(const SyntaxTree& tree) {
  CollectedVtabParameters out;
  std::vector<const Expression*> var_exprs;
  for (const Expression& expr : tree.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      var_exprs.push_back(&expr);
    }
  }
  std::ranges::sort(var_exprs, [](const Expression* a, const Expression* b) {
    return a->span.begin().value() < b->span.begin().value();
  });
  std::size_t next_index = 1U;
  for (const Expression* expr : var_exprs) {
    const std::string_view token = SliceSpan(tree, expr->span);
    std::size_t assigned = 0U;
    if (token == "?") {
      if (next_index > kMaxVirtualParameters) {
        return std::unexpected(VtabError(ErrorCode::Generic, "too many SQL variables"));
      }
      assigned = next_index++;
      if (assigned > out.names.size()) {
        out.names.resize(assigned);
      }
    } else if (!token.empty() && token.front() == '?') {
      std::size_t parsed = 0U;
      const auto [ptr, ec] =
          std::from_chars(token.data() + 1U, token.data() + token.size(), parsed);
      if (ec != std::errc{} || ptr != token.data() + token.size() || parsed == 0U ||
          parsed > kMaxVirtualParameters) {
        return std::unexpected(VtabError(ErrorCode::Generic, "invalid parameter number"));
      }
      assigned = parsed;
      if (assigned > out.names.size()) {
        out.names.resize(assigned);
      }
      if (!out.names[assigned - 1U].has_value()) {
        out.names[assigned - 1U] = std::string{token};
      }
      next_index = std::max(next_index, assigned + 1U);
    } else {
      bool found = false;
      for (std::size_t i = 0U; i < out.names.size(); ++i) {
        if (const auto& existing = out.names[i]; existing.has_value() && *existing == token) {
          assigned = i + 1U;
          found = true;
          break;
        }
      }
      if (!found) {
        if (next_index > kMaxVirtualParameters) {
          return std::unexpected(VtabError(ErrorCode::Generic, "too many SQL variables"));
        }
        assigned = next_index++;
        if (assigned > out.names.size()) {
          out.names.resize(assigned);
        }
        out.names[assigned - 1U] = std::string{token};
      }
    }
    out.occurrences.push_back(TriggeredParameterOccurrence{
        .span = expr->span,
        .index = assigned,
    });
  }
  return out;
}

[[nodiscard]] std::string_view PickUnshadowedRowIdAlias(const VirtualTableSchema& schema) noexcept {
  for (const std::string_view candidate : {"_rowid_", "rowid", "oid"}) {
    const bool shadowed = std::ranges::any_of(
        schema.columns, [&](const auto& col) { return CatalogNamesEqual(col.name, candidate); });
    if (!shadowed) {
      return candidate;
    }
  }
  return "_rowid_";
}

[[nodiscard]] Status EnlistVirtualTable(VirtualTableTransactionState* tx_state,
                                        const std::shared_ptr<VirtualTable>& vtab) try {
  if (tx_state == nullptr || vtab == nullptr) {
    return {};
  }
  for (const auto& existing : tx_state->touched) {
    if (existing.get() == vtab.get()) {
      return {};
    }
  }
  // Reserve before calling Begin() so OOM cannot leave an untracked open transaction.
  tx_state->touched.reserve(tx_state->touched.size() + 1U);
  if (auto st = vtab->Begin(); !st.has_value()) {
    return st;
  }
  // Replay any already-active savepoints onto this freshly enlisted virtual table so a subsequent
  // ROLLBACK TO can revert mutations back to its pre-mutation state.
  for (const int sp_id : tx_state->active_savepoints) {
    if (auto sp = vtab->Savepoint(sp_id); !sp.has_value()) {
      [[maybe_unused]] const Status rb = vtab->Rollback();
      return sp;
    }
  }
  tx_state->touched.push_back(vtab);
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Result<InternalQueryResult> RunInternalSelectFull(
    std::string_view sql, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx, const AuthorizeSelectOptions& auth_opts = {},
    bool check_authorizer = true, bool allow_reverse = false,
    const TriggerBindContext* trigger_bind_ctx = nullptr,
    VmFailureAction* failure_action_out = nullptr) {
  AuthorizeSelectOptions effective_auth_opts = auth_opts;
  if (effective_auth_opts.trigger_or_view == nullptr && ctx.trigger_or_view != nullptr) {
    effective_auth_opts.trigger_or_view = ctx.trigger_or_view;
  }
  const InternalSqlContext sql_ctx{
      .catalog = ctx.catalog,
      .catalog_generation = ctx.catalog_generation,
      .database = ctx.database,
      .temporary_storage = ctx.temporary_storage,
      .interrupted = ctx.interrupted,
      .registrations = ctx.registrations,
      .registrations_owner = ctx.registrations_owner,
      .internal_sql_cache = ctx.internal_sql_cache,
      .extra_databases = ctx.extra_databases,
      .trigger_bind_context = trigger_bind_ctx,
      .limits = ctx.limits,
      .authorizer = ctx.authorizer,
      .auth_options = effective_auth_opts,
      .vm_limits = ctx.vm_limits,
      .check_limits = ctx.limits != nullptr,
      .check_authorizer = check_authorizer,
      .allow_empty_sql = true,
      .reverse_unordered_selects = allow_reverse && ctx.reverse_unordered_selects,
  };
  auto res = RunInternalQuery(sql_ctx, sql, parameters);
  if (!res.has_value()) {
    if (failure_action_out != nullptr) {
      *failure_action_out = res.error().action;
    }
    return std::unexpected(std::move(res.error().error));
  }
  return std::move(*res);
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> RunInternalSelect(
    std::string_view sql, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx, const AuthorizeSelectOptions& auth_opts = {},
    bool check_authorizer = true, bool allow_reverse = false,
    VmFailureAction* failure_action_out = nullptr) {
  auto res = RunInternalSelectFull(sql, parameters, ctx, auth_opts, check_authorizer, allow_reverse,
                                   ctx.trigger_bind_context, failure_action_out);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  return std::move(res->rows);
}

// Lossless integer conversion for explicit virtual-table ROWID values (matches SQLite's
// SQLITE_MISMATCH semantics for non-integral REAL, non-numeric TEXT, and BLOB).
[[nodiscard]] Result<std::optional<std::int64_t>> ExtractRowIdArg(const SqlValue& value,
                                                                  bool allow_null) {
  if (value.type() == SqlValueType::Null) {
    if (!allow_null) {
      return std::unexpected(VtabError(ErrorCode::TypeMismatch, "datatype mismatch"));
    }
    return std::optional<std::int64_t>{};
  }
  if (const auto iv = value.integer_value(); iv.has_value()) {
    return iv;
  }
  if (const auto rv = value.real_value(); rv.has_value()) {
    const double d = *rv;
    constexpr double kMinInt64 = -9223372036854775808.0;
    constexpr double kMaxInt64PlusOne = 9223372036854775808.0;
    if (std::isfinite(d) && d >= kMinInt64 && d < kMaxInt64PlusOne && std::trunc(d) == d) {
      return std::optional<std::int64_t>{static_cast<std::int64_t>(d)};
    }
    return std::unexpected(VtabError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  if (const auto tv = value.text_value(); tv.has_value()) {
    std::string_view sv = tv->bytes();
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\n' || sv.front() == '\r')) {
      sv.remove_prefix(1U);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\n' || sv.back() == '\r')) {
      sv.remove_suffix(1U);
    }
    if (!sv.empty() && sv.front() == '+') {
      sv.remove_prefix(1U);
    }
    std::int64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
      return std::optional<std::int64_t>{parsed};
    }
  }
  return std::unexpected(VtabError(ErrorCode::TypeMismatch, "datatype mismatch"));
}

[[nodiscard]] bool IsPendingDropped(const VirtualTableTransactionState& tx,
                                    const VirtualTable* vtab) noexcept {
  return std::ranges::any_of(tx.pending_dropped, [vtab](const PendingVirtualTableEntry& pending) {
    return pending.entry.instance.get() == vtab;
  });
}

[[nodiscard]] Result<IndexComparisonInfo> BuildBinaryWithoutRowIdCmp(std::size_t pk_col_count,
                                                                     std::size_t total_col_count) {
  std::vector<IndexColumnOrder> orders;
  orders.reserve(pk_col_count);
  for (std::size_t i = 0U; i < pk_col_count; ++i) {
    orders.emplace_back(BinaryCollation(), IndexSortDirection::Ascending,
                        IndexNullPlacement::First);
  }
  return IndexComparisonInfo::CopyOf(
      orders, IndexKeyShape{
                  .key_field_count = pk_col_count,
                  .all_field_count = std::max(total_col_count, pk_col_count + 1U),
              });
}

[[nodiscard]] Status FlushShadowWriteOps(VirtualTable& vtab,
                                         const VirtualTableShadowFlushContext& flush_ctx) {
  const auto ops = vtab.TakeShadowWriteOps();
  if (!vtab.uses_shadow_tables() || ops.empty() || flush_ctx.writer == nullptr ||
      flush_ctx.catalog == nullptr || flush_ctx.database == nullptr) {
    return {};
  }
  auto normalized_fmt = NormalizeSchemaFormat(flush_ctx.schema_format);
  if (!normalized_fmt.has_value()) {
    return std::unexpected(std::move(normalized_fmt.error()));
  }
  const RecordCodecOptions rec_opts{
      .schema_format = static_cast<RecordSchemaFormat>(*normalized_fmt),
  };

  struct CachedShadowTarget {
    std::string_view name{};
    const CatalogTable* table = nullptr;
    const CatalogIndex* pk_idx = nullptr;
    std::optional<IndexComparisonInfo> pk_cmp{};
    std::optional<TableBtreeWriter> table_writer{};
    std::optional<IndexBtreeWriter> index_writer{};
  };
  std::vector<CachedShadowTarget> targets;
  targets.reserve(6U);

  const auto get_target = [&](std::string_view target_name) -> Result<CachedShadowTarget*> {
    for (CachedShadowTarget& entry : targets) {
      if (CatalogNamesEqual(entry.name, target_name)) {
        return &entry;
      }
    }
    const auto shadow_id = flush_ctx.catalog->FindTable(target_name, kMainDatabaseIndex);
    if (!shadow_id.has_value()) {
      return std::unexpected(
          VtabError(ErrorCode::Corruption,
                    "virtual table shadow table is missing: " + std::string{target_name}));
    }
    const CatalogTable& shadow_tbl = flush_ctx.catalog->table(*shadow_id);
    CachedShadowTarget entry{
        .name = shadow_tbl.name,
        .table = &shadow_tbl,
    };
    if (shadow_tbl.without_rowid) {
      const auto pk_id = flush_ctx.catalog->primary_key_index(*shadow_id);
      if (!pk_id.has_value()) {
        return std::unexpected(VtabError(
            ErrorCode::Corruption,
            "WITHOUT ROWID shadow table missing primary key: " + std::string{target_name}));
      }
      entry.pk_idx = &flush_ctx.catalog->index(*pk_id);
      auto pk_cmp = BuildWithoutRowIdPkComparisonInfo(*entry.pk_idx, flush_ctx.registrations);
      if (!pk_cmp.has_value()) {
        return std::unexpected(std::move(pk_cmp.error()));
      }
      entry.pk_cmp = std::move(*pk_cmp);
    }
    targets.push_back(std::move(entry));
    return &targets.back();
  };

  const auto ensure_index_writer = [&](CachedShadowTarget& target) -> Result<IndexBtreeWriter*> {
    if (!target.index_writer.has_value()) {
      if (!target.pk_cmp.has_value()) {
        return std::unexpected(
            VtabError(ErrorCode::Internal, "WITHOUT ROWID shadow target missing comparison info"));
      }
      auto iw = flush_ctx.writer->OpenIndexBtree(PageNumber{target.table->root_page.value},
                                                 *target.pk_cmp);
      if (!iw.has_value()) {
        return std::unexpected(std::move(iw.error()));
      }
      target.index_writer.emplace(std::move(*iw));
    }
    return &*target.index_writer;
  };

  const auto ensure_table_writer = [&](CachedShadowTarget& target) -> Result<TableBtreeWriter*> {
    if (!target.table_writer.has_value()) {
      auto tw = flush_ctx.writer->OpenTableBtree(PageNumber{target.table->root_page.value});
      if (!tw.has_value()) {
        return std::unexpected(std::move(tw.error()));
      }
      target.table_writer.emplace(std::move(*tw));
    }
    return &*target.table_writer;
  };

  std::vector<SqlValue> fields;
  for (const VirtualTableShadowWriteOp& op : ops) {
    auto target_res = get_target(op.target_table);
    if (!target_res.has_value()) {
      return std::unexpected(std::move(target_res.error()));
    }
    CachedShadowTarget& target = **target_res;
    const CatalogTable& shadow_tbl = *target.table;

    if (shadow_tbl.without_rowid) {
      if (target.pk_idx == nullptr || !target.pk_cmp.has_value()) {
        return std::unexpected(
            VtabError(ErrorCode::Internal, "WITHOUT ROWID shadow target metadata is incomplete"));
      }
      const CatalogIndex& pk_idx = *target.pk_idx;
      const IndexComparisonInfo& pk_cmp = *target.pk_cmp;
      if (op.kind == VirtualTableShadowWriteOp::Kind::DeleteAll) {
        auto iw = ensure_index_writer(target);
        if (!iw.has_value()) {
          return std::unexpected(std::move(iw.error()));
        }
        if (auto cleared = (*iw)->Clear(); !cleared.has_value()) {
          return std::unexpected(std::move(cleared.error()));
        }
        target.index_writer.reset();
      } else if (op.kind == VirtualTableShadowWriteOp::Kind::Delete) {
        std::optional<ByteBuffer> victim;
        {
          auto cursor = IndexBtreeCursor::Open(*flush_ctx.database,
                                               PageNumber{shadow_tbl.root_page.value}, pk_cmp);
          if (!cursor.has_value()) {
            return std::unexpected(std::move(cursor.error()));
          }
          auto found = cursor->Seek(op.columns, BtreeSeekMode::Equal);
          if (!found.has_value()) {
            return std::unexpected(std::move(found.error()));
          }
          if (*found) {
            auto payload = cursor->CopyPayload();
            if (!payload.has_value()) {
              return std::unexpected(std::move(payload.error()));
            }
            victim = std::move(*payload);
          }
        }
        if (victim.has_value()) {
          auto iw = ensure_index_writer(target);
          if (!iw.has_value()) {
            return std::unexpected(std::move(iw.error()));
          }
          if (auto del = (*iw)->DeleteEncoded(victim->view()); !del.has_value()) {
            return std::unexpected(std::move(del.error()));
          }
        }
      } else if (op.kind == VirtualTableShadowWriteOp::Kind::DeleteKeyRange) {
        std::vector<ByteBuffer> victims;
        if (!op.columns.empty()) {
          auto cursor = IndexBtreeCursor::Open(*flush_ctx.database,
                                               PageNumber{shadow_tbl.root_page.value}, pk_cmp);
          if (!cursor.has_value()) {
            return std::unexpected(std::move(cursor.error()));
          }
          auto pos = cursor->Seek(op.columns, BtreeSeekMode::GreaterOrEqual);
          if (!pos.has_value()) {
            return std::unexpected(std::move(pos.error()));
          }
          while (*pos) {
            auto cmp_res = cursor->CompareCurrent(op.columns);
            if (!cmp_res.has_value()) {
              return std::unexpected(std::move(cmp_res.error()));
            }
            if (*cmp_res != std::weak_ordering::equivalent) {
              break;
            }
            auto payload = cursor->CopyPayload();
            if (!payload.has_value()) {
              return std::unexpected(std::move(payload.error()));
            }
            victims.push_back(std::move(*payload));
            pos = cursor->Next();
            if (!pos.has_value()) {
              return std::unexpected(std::move(pos.error()));
            }
          }
        }
        if (!victims.empty()) {
          auto iw = ensure_index_writer(target);
          if (!iw.has_value()) {
            return std::unexpected(std::move(iw.error()));
          }
          for (const ByteBuffer& v : victims) {
            if (auto del = (*iw)->DeleteEncoded(v.view()); !del.has_value()) {
              return std::unexpected(std::move(del.error()));
            }
          }
        }
      } else {
        auto encoded = EncodeWithoutRowIdPkRecord(shadow_tbl, pk_idx, op.columns, rec_opts);
        if (!encoded.has_value()) {
          return std::unexpected(std::move(encoded.error()));
        }
        auto iw = ensure_index_writer(target);
        if (!iw.has_value()) {
          return std::unexpected(std::move(iw.error()));
        }
        if (auto ins = (*iw)->InsertOrReplaceEncoded(encoded->view()); !ins.has_value()) {
          return std::unexpected(std::move(ins.error()));
        }
      }
      continue;
    }

    // Rowid shadow table (_data, _content, _docsize).
    if (op.kind == VirtualTableShadowWriteOp::Kind::DeleteAll) {
      auto tw = ensure_table_writer(target);
      if (!tw.has_value()) {
        return std::unexpected(std::move(tw.error()));
      }
      if (auto cleared = (*tw)->Clear(); !cleared.has_value()) {
        return std::unexpected(std::move(cleared.error()));
      }
      target.table_writer.reset();
    } else if (op.kind == VirtualTableShadowWriteOp::Kind::Delete) {
      auto tw = ensure_table_writer(target);
      if (!tw.has_value()) {
        return std::unexpected(std::move(tw.error()));
      }
      if (auto del = (*tw)->Delete(op.rowid); !del.has_value()) {
        return std::unexpected(std::move(del.error()));
      }
    } else if (op.kind == VirtualTableShadowWriteOp::Kind::DeleteKeyRange) {
      std::vector<std::int64_t> rids;
      {
        auto cursor =
            TableBtreeCursor::Open(*flush_ctx.database, PageNumber{shadow_tbl.root_page.value});
        if (!cursor.has_value()) {
          return std::unexpected(std::move(cursor.error()));
        }
        auto pos = cursor->Seek(op.rowid, BtreeSeekMode::GreaterOrEqual);
        if (!pos.has_value()) {
          return std::unexpected(std::move(pos.error()));
        }
        while (*pos) {
          auto rid = cursor->rowid();
          if (!rid.has_value()) {
            return std::unexpected(std::move(rid.error()));
          }
          if (*rid > op.end_rowid) {
            break;
          }
          rids.push_back(*rid);
          pos = cursor->Next();
          if (!pos.has_value()) {
            return std::unexpected(std::move(pos.error()));
          }
        }
      }
      if (!rids.empty()) {
        auto tw = ensure_table_writer(target);
        if (!tw.has_value()) {
          return std::unexpected(std::move(tw.error()));
        }
        for (const std::int64_t rid : rids) {
          if (auto del = (*tw)->Delete(rid); !del.has_value()) {
            return std::unexpected(std::move(del.error()));
          }
        }
      }
    } else {
      fields.clear();
      fields.reserve(1U + op.columns.size());
      fields.emplace_back();  // id INTEGER PRIMARY KEY stored in B-tree rowid
      for (const SqlValue& col : op.columns) {
        fields.push_back(col.Clone());
      }
      auto encoded = EncodeRecord(fields, rec_opts);
      if (!encoded.has_value()) {
        return std::unexpected(std::move(encoded.error()));
      }
      auto tw = ensure_table_writer(target);
      if (!tw.has_value()) {
        return std::unexpected(std::move(tw.error()));
      }
      if (auto ins = (*tw)->Insert(op.rowid, encoded->view(), BtreeInsertMode::Replace);
          !ins.has_value()) {
        return std::unexpected(std::move(ins.error()));
      }
    }
  }
  return {};
}

[[nodiscard]] Status FlushShadowWriteOps(VirtualTable& vtab,
                                         const VirtualTableMutationContext& ctx) {
  return FlushShadowWriteOps(vtab, VirtualTableShadowFlushContext{
                                       .database = ctx.database,
                                       .writer = ctx.writer,
                                       .schema_format = ctx.schema_format,
                                       .catalog = ctx.catalog,
                                       .registrations = ctx.registrations,
                                   });
}

}  // namespace

Result<CreatedVirtualTableResult> ExecuteCreateVirtualTable(
    const BoundCreateVirtualTable& vtab, const CreateVirtualTableContext& ctx) try {
  if (vtab.no_op) {
    return CreatedVirtualTableResult{};
  }
  if (ctx.pager == nullptr || ctx.database == nullptr || ctx.writer == nullptr ||
      ctx.registrations == nullptr) {
    return std::unexpected(
        VtabError(ErrorCode::Internal, "CREATE VIRTUAL TABLE context is incomplete"));
  }

  const auto module = ctx.registrations->FindModule(vtab.module_name);
  if (module == nullptr) {
    return std::unexpected(VtabError(ErrorCode::Generic, "no such module: " + vtab.module_name));
  }
  if (!module->supports_create()) {
    return std::unexpected(
        VtabError(ErrorCode::Generic,
                  "cannot create a virtual table from eponymous-only module " + vtab.module_name));
  }

  std::vector<std::string_view> arg_views;
  arg_views.reserve(vtab.module_arguments.size());
  for (const std::string& arg : vtab.module_arguments) {
    arg_views.emplace_back(arg);
  }
  auto created = module->Create("main", vtab.table_name, arg_views);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  std::shared_ptr<VirtualTable> instance = std::move(*created);

  struct DestroyGuard final {
    std::shared_ptr<VirtualTable> vtab;
    bool armed = true;
    ~DestroyGuard() {
      if (armed && vtab != nullptr) {
        [[maybe_unused]] const Status ignored = vtab->Destroy();
      }
    }
  };
  DestroyGuard guard{.vtab = instance, .armed = true};

  const VirtualTableShadowPersistence shadow = instance->uses_shadow_tables()
                                                   ? instance->shadow_persistence()
                                                   : VirtualTableShadowPersistence{};
  const bool needs_shadow = shadow.uses_shadow_tables && !shadow.tables.empty();
  if (needs_shadow && ctx.catalog != nullptr) {
    for (const VirtualTableShadowTableSpec& tspec : shadow.tables) {
      const std::string_view shadow_name = tspec.name;
      const bool collision = ctx.catalog->FindTable(shadow_name, kMainDatabaseIndex).has_value() ||
                             ctx.catalog->FindView(shadow_name, SchemaScope::Main).has_value() ||
                             ctx.catalog->FindIndex(shadow_name, kMainDatabaseIndex).has_value() ||
                             ctx.catalog->FindVirtualTable(shadow_name).has_value();
      if (collision) {
        return std::unexpected(VtabError(
            ErrorCode::Generic,
            "error creating shadow table " + std::string{shadow_name} + ": table already exists"));
      }
    }
  }

  if (ctx.pager->page_count() == 0U) {
    if (auto init = ctx.writer->InitializeDatabase(); !init.has_value()) {
      return std::unexpected(std::move(init.error()));
    }
  }
  auto normalized_fmt = NormalizeSchemaFormat(ctx.schema_format);
  if (!normalized_fmt.has_value()) {
    return std::unexpected(std::move(normalized_fmt.error()));
  }
  const RecordCodecOptions record_options{
      .schema_format = static_cast<RecordSchemaFormat>(*normalized_fmt),
  };

  const std::size_t extra_schema_rows = needs_shadow ? shadow.tables.size() : 0U;
  std::int64_t schema_rowid = 1;
  {
    auto cursor = TableBtreeCursor::Open(*ctx.database, PageNumber{1U});
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto last = cursor->Last();
    if (!last.has_value()) {
      return std::unexpected(std::move(last.error()));
    }
    if (*last) {
      auto max_rid = cursor->rowid();
      if (!max_rid.has_value()) {
        return std::unexpected(std::move(max_rid.error()));
      }
      const std::int64_t max_allowed =
          (std::numeric_limits<std::int64_t>::max)() - static_cast<std::int64_t>(extra_schema_rows);
      if (*max_rid >= max_allowed) {
        return std::unexpected(VtabError(ErrorCode::Full, "database or disk is full"));
      }
      schema_rowid = *max_rid + 1;
    }
  }

  const std::array<SqlValue, 5U> schema_vals = {
      SqlValue::Text("table"), SqlValue::Text(vtab.table_name),    SqlValue::Text(vtab.table_name),
      SqlValue::Integer(0),    SqlValue::Text(vtab.canonical_sql),
  };
  auto encoded = EncodeRecord(schema_vals, record_options);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  auto schema_writer = ctx.writer->OpenTableBtree(PageNumber{1U});
  if (!schema_writer.has_value()) {
    return std::unexpected(std::move(schema_writer.error()));
  }
  if (auto ins = schema_writer->Insert(schema_rowid, encoded->view(), BtreeInsertMode::InsertOnly);
      !ins.has_value()) {
    return std::unexpected(std::move(ins.error()));
  }

  RootPageId shadow_root_page{};
  std::vector<RootPageId> shadow_root_pages;
  if (needs_shadow) {
    shadow_root_pages.reserve(shadow.tables.size());
    std::int64_t next_schema_rid = schema_rowid + 1;
    for (const VirtualTableShadowTableSpec& tspec : shadow.tables) {
      PageNumber created_root{};
      if (tspec.without_rowid) {
        auto cmp = BuildBinaryWithoutRowIdCmp(tspec.pk_column_count, tspec.column_count);
        if (!cmp.has_value()) {
          return std::unexpected(std::move(cmp.error()));
        }
        auto idx_tree = ctx.writer->CreateIndexBtree(std::move(*cmp));
        if (!idx_tree.has_value()) {
          return std::unexpected(std::move(idx_tree.error()));
        }
        created_root = idx_tree->root_page();
        for (const VirtualTableShadowRow& init_row : tspec.initial_rows) {
          auto row_enc = EncodeRecord(init_row.columns, record_options);
          if (!row_enc.has_value()) {
            return std::unexpected(std::move(row_enc.error()));
          }
          if (auto ins = idx_tree->InsertOrReplaceEncoded(row_enc->view()); !ins.has_value()) {
            return std::unexpected(std::move(ins.error()));
          }
        }
      } else {
        auto tbl_tree = ctx.writer->CreateTableBtree();
        if (!tbl_tree.has_value()) {
          return std::unexpected(std::move(tbl_tree.error()));
        }
        created_root = tbl_tree->root_page();
        for (const VirtualTableShadowRow& init_row : tspec.initial_rows) {
          std::vector<SqlValue> fields;
          fields.reserve(1U + init_row.columns.size());
          fields.emplace_back();  // id INTEGER PRIMARY KEY stored in B-tree rowid
          for (const SqlValue& col : init_row.columns) {
            fields.push_back(col.Clone());
          }
          auto row_enc = EncodeRecord(fields, record_options);
          if (!row_enc.has_value()) {
            return std::unexpected(std::move(row_enc.error()));
          }
          if (auto ins =
                  tbl_tree->Insert(init_row.rowid, row_enc->view(), BtreeInsertMode::Replace);
              !ins.has_value()) {
            return std::unexpected(std::move(ins.error()));
          }
        }
      }
      shadow_root_pages.push_back(RootPageId{created_root.value()});
      if (CatalogNamesEqual(tspec.name, shadow.primary_shadow_table)) {
        shadow_root_page = RootPageId{created_root.value()};
      }

      const std::array<SqlValue, 5U> shadow_schema_vals = {
          SqlValue::Text("table"),
          SqlValue::Text(tspec.name),
          SqlValue::Text(tspec.name),
          SqlValue::Integer(static_cast<std::int64_t>(created_root.value())),
          SqlValue::Text(tspec.create_sql),
      };
      auto shadow_encoded = EncodeRecord(shadow_schema_vals, record_options);
      if (!shadow_encoded.has_value()) {
        return std::unexpected(std::move(shadow_encoded.error()));
      }
      if (auto ins_shadow = schema_writer->Insert(next_schema_rid++, shadow_encoded->view(),
                                                  BtreeInsertMode::InsertOnly);
          !ins_shadow.has_value()) {
        return std::unexpected(std::move(ins_shadow.error()));
      }
    }
  }
  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  const std::uint64_t live_data_version = ctx.pager->data_version();
  if (auto reg_st = ctx.registrations->SetConnectedVirtualTable(
          vtab.table_name, vtab.module_name, vtab.module_arguments, instance, live_data_version,
          shadow_root_page, ctx.mutation_generation, shadow_root_pages);
      !reg_st.has_value()) {
    return std::unexpected(std::move(reg_st.error()));
  }
  guard.armed = false;
  return CreatedVirtualTableResult{
      .instance = std::move(instance),
      .synced_data_version = live_data_version,
      .synced_mutation_generation = ctx.mutation_generation,
      .shadow_root_page = shadow_root_page,
      .shadow_root_pages = std::move(shadow_root_pages),
  };
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<std::unique_ptr<PreparedVirtualTableMutation>> MaybePrepareVirtualTableMutation(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
    const SessionRegistrationSnapshot* registrations, const TriggerBindContext* trigger_bind_ctx) {
  if (catalog == nullptr) {
    return std::unique_ptr<PreparedVirtualTableMutation>{};
  }
  const QualifiedName* target = nullptr;
  PreparedVirtualTableMutation::Kind kind = PreparedVirtualTableMutation::Kind::Insert;
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    target = &ins->table;
    kind = PreparedVirtualTableMutation::Kind::Insert;
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    target = &upd->table;
    kind = PreparedVirtualTableMutation::Kind::Update;
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    target = &del->table;
    kind = PreparedVirtualTableMutation::Kind::Delete;
  } else {
    return std::unique_ptr<PreparedVirtualTableMutation>{};
  }

  if (target->parts.empty() || target->parts.size() > 2U) {
    return std::unique_ptr<PreparedVirtualTableMutation>{};
  }
  if (target->parts.size() == 2U) {
    auto schema_name = DequoteIdent(tree, target->parts[0]);
    if (!schema_name.has_value() || !CatalogNamesEqual(*schema_name, catalog->schema_name())) {
      return std::unique_ptr<PreparedVirtualTableMutation>{};
    }
  }
  auto table_name = DequoteIdent(tree, target->parts.back());
  if (!table_name.has_value()) {
    return std::unexpected(std::move(table_name.error()));
  }
  if (target->parts.size() == 1U &&
      (catalog->FindTable(*table_name, kTempDatabaseIndex).has_value() ||
       catalog->FindView(*table_name, SchemaScope::Temp).has_value())) {
    return std::unique_ptr<PreparedVirtualTableMutation>{};
  }
  const auto vtab_id = catalog->FindVirtualTable(*table_name);
  if (!vtab_id.has_value()) {
    return std::unique_ptr<PreparedVirtualTableMutation>{};
  }
  const CatalogVirtualTable& cvtab = catalog->virtual_table(*vtab_id);
  const VirtualTableRegistry* reg = registrations != nullptr
                                        ? registrations->virtual_table_registry()
                                        : &CoreVirtualTableRegistry();
  const auto inst = reg->FindConnectedTable(cvtab.name);
  if (inst == nullptr) {
    return std::unexpected(VtabError(ErrorCode::Generic, "no such module: " + cvtab.module_name));
  }
  if (!inst->supports_update()) {
    return std::unexpected(
        VtabError(ErrorCode::ReadOnly, "table " + cvtab.name + " may not be modified"));
  }

  // Validate syntax/columns eagerly at Prepare() time (H3).
  const VirtualTableSchema& schema = inst->schema();
  const auto find_col_index = [&](std::string_view name) -> std::optional<std::size_t> {
    for (std::size_t i = 0U; i < schema.columns.size(); ++i) {
      if (CatalogNamesEqual(schema.columns[i].name, name)) {
        return i;
      }
    }
    return std::nullopt;
  };
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    if (!ins->returning.empty() || !ins->upserts.empty()) {
      return std::unexpected(VtabError(ErrorCode::Generic,
                                       "UPSERT and RETURNING are not supported on virtual tables"));
    }
    std::vector<int> seen;
    for (const SourceSpan col_span : ins->columns) {
      auto cname = DequoteIdent(tree, col_span);
      if (!cname.has_value()) {
        return std::unexpected(std::move(cname.error()));
      }
      int mapped = -2;
      if (const auto idx = find_col_index(*cname); idx.has_value()) {
        mapped = static_cast<int>(*idx);
      } else if (!schema.without_rowid && IsRowIdName(*cname)) {
        mapped = -1;
      } else {
        return std::unexpected(VtabError(ErrorCode::Generic,
                                         "table " + cvtab.name + " has no column named " + *cname));
      }
      if (std::ranges::contains(seen, mapped)) {
        return std::unexpected(VtabError(ErrorCode::Generic, "duplicate column name: " + *cname));
      }
      seen.push_back(mapped);
    }
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    if (!del->returning.empty()) {
      return std::unexpected(
          VtabError(ErrorCode::Generic, "RETURNING is not supported on virtual tables"));
    }
    if (schema.without_rowid) {
      return std::unexpected(
          VtabError(ErrorCode::Generic, "DELETE is not supported on WITHOUT ROWID virtual tables"));
    }
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    if (!upd->returning.empty()) {
      return std::unexpected(
          VtabError(ErrorCode::Generic, "RETURNING is not supported on virtual tables"));
    }
    if (schema.without_rowid) {
      return std::unexpected(
          VtabError(ErrorCode::Generic, "UPDATE is not supported on WITHOUT ROWID virtual tables"));
    }
    for (const UpdateAssignment& assign : upd->assignments) {
      for (std::size_t ci = 0U; ci < assign.column_count(); ++ci) {
        auto cname = DequoteIdent(tree, assign.column_span(ci));
        if (!cname.has_value()) {
          return std::unexpected(std::move(cname.error()));
        }
        if (!find_col_index(*cname).has_value() && !IsRowIdName(*cname)) {
          return std::unexpected(VtabError(ErrorCode::Generic, "no such column: " + *cname));
        }
      }
      if (assign.is_column_list() && !assign.tuple_expressions.empty() &&
          assign.tuple_expressions.size() != assign.columns.size()) {
        return std::unexpected(VtabError(
            ErrorCode::Generic, std::to_string(assign.columns.size()) + " columns assigned " +
                                    std::to_string(assign.tuple_expressions.size()) + " values"));
      }
    }
  }

  auto params = CollectParameters(tree);
  if (!params.has_value()) {
    return std::unexpected(std::move(params.error()));
  }
  if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    const std::string_view full_sql = tree.source().bytes();
    std::string with_sql;
    if (upd->with_clause.has_value()) {
      with_sql = trigger_internal::RewriteSpanWithIndexedParams(full_sql, params->occurrences,
                                                                upd->with_clause->span);
      with_sql.push_back(' ');
    }
    std::vector<SourceSpan> scalar_spans;
    std::vector<trigger_internal::SubqueryTupleGroup> subq_groups;
    for (const UpdateAssignment& assign : upd->assignments) {
      if (!assign.is_column_list() ||
          (assign.columns.size() == 1U && assign.tuple_expressions.empty())) {
        scalar_spans.push_back(tree.expression(assign.expression).span);
      } else if (!assign.tuple_expressions.empty()) {
        for (const ExpressionId eid : assign.tuple_expressions) {
          scalar_spans.push_back(tree.expression(eid).span);
        }
      } else {
        const auto subq_span = trigger_internal::UnwrappedSubquerySpan(tree, assign.expression);
        if (!subq_span.has_value()) {
          return std::unexpected(
              VtabError(ErrorCode::Generic,
                        std::to_string(assign.columns.size()) + " columns assigned 1 values"));
        }
        subq_groups.push_back(trigger_internal::SubqueryTupleGroup{
            .target_begin = 0U,
            .target_count = assign.columns.size(),
            .subquery_sql = trigger_internal::FormatSubqueryWithPrefix(
                with_sql, tree, assign.expression, full_sql, params->occurrences),
            .raw_subquery_sql = trigger_internal::RewriteSpanWithIndexedParams(
                full_sql, params->occurrences, *subq_span),
        });
      }
    }
    std::string alias_sql;
    std::string target_qual = cvtab.name;
    if (upd->alias.has_value()) {
      auto decoded = DequoteIdent(tree, *upd->alias);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      target_qual = *decoded;
      alias_sql = " AS " + QuoteIdent(*decoded);
    }
    const trigger_internal::FormattedUpdateFrom join_from =
        trigger_internal::FormatUpdateJoinFromClause(
            full_sql, tree, *upd, "\"main\"." + QuoteIdent(cvtab.name) + alias_sql,
            params->occurrences);
    std::string scalar_probe = with_sql + "SELECT ";
    if (scalar_spans.empty()) {
      scalar_probe.append("1");
    } else {
      for (std::size_t i = 0U; i < scalar_spans.size(); ++i) {
        if (i > 0U) {
          scalar_probe.append(", ");
        }
        scalar_probe.append(trigger_internal::RewriteSpanWithIndexedParams(
            full_sql, params->occurrences, scalar_spans[i]));
      }
    }
    scalar_probe.append(" FROM " + join_from.from_sql);
    if (upd->where.has_value()) {
      scalar_probe.append(" WHERE ");
      scalar_probe.append(trigger_internal::RewriteSpanWithIndexedParams(
          full_sql, params->occurrences, tree.expression(*upd->where).span));
    }
    if (auto sp = ParseOne(Utf8View{scalar_probe}); sp.has_value() && sp->tree.has_value()) {
      auto sb = BindStatement(std::move(*sp->tree), catalog, BindEnvOrCore(registrations),
                              BindOptions{}, trigger_bind_ctx);
      if (!sb.has_value()) {
        return std::unexpected(VtabError(sb.error().base_error_code(), sb.error().detail));
      }
      if (const auto* bsel = std::get_if<BoundSelect>(&*sb); bsel != nullptr) {
        if (auto ok = trigger_internal::ValidateBoundSelectHasNoAggOrWindow(
                *bsel, "UPDATE", /*allow_from_subquery_window=*/!upd->from.empty());
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
    }
    if (!subq_groups.empty()) {
      std::vector<trigger_internal::FromSourceColumnSchema> from_schemas;
      if (!upd->from.empty()) {
        const std::string from_probe = with_sql + "SELECT 1 FROM " + join_from.from_sql;
        auto probed = trigger_internal::ProbeUpdateFromColumnSchema(
            from_probe, join_from.target_is_last, catalog, 0U, registrations, trigger_bind_ctx);
        if (!probed.has_value()) {
          return std::unexpected(std::move(probed.error()));
        }
        from_schemas = std::move(probed->schemas);
      }
      TriggerRowValues dummy_vtab;
      dummy_vtab.has_rowid = !schema.without_rowid;
      dummy_vtab.column_names.reserve(schema.columns.size());
      dummy_vtab.column_affinities.reserve(schema.columns.size());
      dummy_vtab.column_collations.reserve(schema.columns.size());
      dummy_vtab.values.resize(schema.columns.size());
      for (const VirtualTableColumnSpec& col : schema.columns) {
        dummy_vtab.column_names.push_back(col.name);
        dummy_vtab.column_affinities.push_back(TypeAffinity::None);
        dummy_vtab.column_collations.emplace_back("BINARY");
      }
      if (auto ok = trigger_internal::ValidateSubqueryTupleGroupsForRow(
              catalog, dummy_vtab, "main", target_qual, subq_groups, from_schemas, nullptr,
              registrations, trigger_bind_ctx);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
  }
  auto prepared = std::make_unique<PreparedVirtualTableMutation>();
  prepared->kind = kind;
  prepared->table_name = cvtab.name;
  prepared->sql_text = std::string{tree.source().bytes()};
  prepared->required_catalog_version = catalog->version();
  prepared->parameter_names = std::move(params->names);
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    prepared->conflict_action = ins->conflict;
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    prepared->conflict_action = upd->conflict;
  }
  return prepared;
}

namespace {

constexpr int kVtabStatementSavepointId = -1;

class StmtSavepointGuard final {
 public:
  explicit StmtSavepointGuard(VirtualTable& table) noexcept : table_(table) {}

  StmtSavepointGuard(const StmtSavepointGuard&) = delete;
  StmtSavepointGuard& operator=(const StmtSavepointGuard&) = delete;
  StmtSavepointGuard(StmtSavepointGuard&&) = delete;
  StmtSavepointGuard& operator=(StmtSavepointGuard&&) = delete;

  ~StmtSavepointGuard() noexcept {
    if (armed_) {
      try {
        [[maybe_unused]] const Status rb = table_.RollbackTo(kVtabStatementSavepointId);
        [[maybe_unused]] const Status rel = table_.Release(kVtabStatementSavepointId);
      } catch (...) {
        armed_ = false;
      }
    }
  }

  void Release() {
    armed_ = false;
    [[maybe_unused]] const Status rel = table_.Release(kVtabStatementSavepointId);
  }

 private:
  VirtualTable& table_;
  bool armed_ = true;
};

class VirtualTableMutationRunner final {
 public:
  VirtualTableMutationRunner(const PreparedVirtualTableMutation& mutation,
                             std::span<const SqlValue> parameters,
                             const VirtualTableMutationContext& ctx,
                             VirtualTableMutationResult* partial_on_fail,
                             VmFailureAction* failure_action_out, VirtualTable& vtab,
                             StmtSavepointGuard& sp_guard, const SyntaxTree& tree) noexcept
      : mutation_(mutation),
        parameters_(parameters),
        ctx_(ctx),
        partial_on_fail_(partial_on_fail),
        failure_action_out_(failure_action_out),
        vtab_(vtab),
        sp_guard_(sp_guard),
        tree_(tree),
        schema_(vtab.schema()),
        col_count_(schema_.columns.size()) {}

  VirtualTableMutationRunner(const VirtualTableMutationRunner&) = delete;
  VirtualTableMutationRunner& operator=(const VirtualTableMutationRunner&) = delete;
  VirtualTableMutationRunner(VirtualTableMutationRunner&&) = delete;
  VirtualTableMutationRunner& operator=(VirtualTableMutationRunner&&) = delete;

  [[nodiscard]] Result<VirtualTableMutationResult> Run() {
    if (const auto* ins = std::get_if<InsertStatement>(&tree_.statement()); ins != nullptr) {
      return RunInsert(*ins);
    }
    if (const auto* del = std::get_if<DeleteStatement>(&tree_.statement()); del != nullptr) {
      return RunDelete(*del);
    }
    if (const auto* upd = std::get_if<UpdateStatement>(&tree_.statement()); upd != nullptr) {
      return RunUpdate(*upd);
    }
    return std::unexpected(VtabError(ErrorCode::Internal, "unsupported virtual table mutation"));
  }

 private:
  struct AssignTarget {
    int target_idx = -2;
    bool ignored = false;
    bool from_subquery = false;
    std::size_t scalar_slot = 0U;
  };

  struct UpdatePlan {
    std::string with_sql;
    std::vector<AssignTarget> assign_targets;
    std::vector<std::string> scalar_exprs;
    std::vector<trigger_internal::SubqueryTupleGroup> subq_groups;
    bool any_effective = false;
  };

  struct UpdateRowSubqueryInputs {
    std::string_view target_qual;
    ConflictAction effective_conflict = ConflictAction::Default;
    bool need_from_rows = false;
    const trigger_internal::ProbedUpdateFromCapture* probed_from = nullptr;
    std::span<const trigger_internal::IgnoredOuterColumn> ignored_subq_cols;
  };

  [[nodiscard]] std::optional<std::size_t> FindColumnIndex(std::string_view name) const noexcept {
    for (std::size_t i = 0U; i < col_count_; ++i) {
      if (CatalogNamesEqual(schema_.columns[i].name, name)) {
        return i;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] ConflictAction EffectiveConflict(ConflictAction stmt_conflict) const noexcept {
    if (stmt_conflict == ConflictAction::Default && ctx_.conflict_override.has_value()) {
      return *ctx_.conflict_override;
    }
    return stmt_conflict;
  }

  [[nodiscard]] Status FlushAndReleaseSavepoint() {
    if (auto flushed = FlushShadowWriteOps(vtab_, ctx_); !flushed.has_value()) {
      return std::unexpected(std::move(flushed.error()));
    }
    sp_guard_.Release();
    return {};
  }

  [[nodiscard]] Result<VirtualTableMutationResult> HandleUpdateFailure(
      Error err, VirtualTableConflictAction conflict, const VirtualTableMutationResult& out) {
    if (failure_action_out_ != nullptr && err.code() == ErrorCode::Constraint) {
      if (conflict == VirtualTableConflictAction::Rollback) {
        *failure_action_out_ = VmFailureAction::Rollback;
      } else if (conflict == VirtualTableConflictAction::Fail) {
        *failure_action_out_ = VmFailureAction::Fail;
      }
    }
    if (conflict == VirtualTableConflictAction::Fail && err.code() == ErrorCode::Constraint &&
        out.changes > 0U) {
      if (auto committed = FlushAndReleaseSavepoint(); !committed.has_value()) {
        return std::unexpected(std::move(committed.error()));
      }
      if (partial_on_fail_ != nullptr) {
        *partial_on_fail_ = out;
      }
    }
    return std::unexpected(std::move(err));
  }

  [[nodiscard]] Result<std::vector<int>> BuildInsertTargetMap(const InsertStatement& ins) const {
    std::vector<int> target_map;
    if (ins.columns.empty()) {
      for (std::size_t i = 0U; i < col_count_; ++i) {
        if (!schema_.columns[i].hidden) {
          target_map.push_back(static_cast<int>(i));
        }
      }
      return target_map;
    }
    target_map.reserve(ins.columns.size());
    for (const SourceSpan col_span : ins.columns) {
      auto cname = DequoteIdent(tree_, col_span);
      if (!cname.has_value()) {
        return std::unexpected(std::move(cname.error()));
      }
      int mapped = -2;
      if (const auto idx = FindColumnIndex(*cname); idx.has_value()) {
        mapped = static_cast<int>(*idx);
      } else if (!schema_.without_rowid && IsRowIdName(*cname)) {
        mapped = -1;
      } else {
        return std::unexpected(VtabError(ErrorCode::Generic, "table " + mutation_.table_name +
                                                                 " has no column named " + *cname));
      }
      if (std::ranges::contains(target_map, mapped)) {
        return std::unexpected(VtabError(ErrorCode::Generic, "duplicate column name: " + *cname));
      }
      target_map.push_back(mapped);
    }
    return target_map;
  }

  [[nodiscard]] Result<std::vector<std::vector<SqlValue>>> EvaluateInsertSourceRows(
      const InsertStatement& ins) const {
    std::vector<std::vector<SqlValue>> source_rows;
    if (std::holds_alternative<InsertDefaultValuesSource>(ins.source)) {
      source_rows.emplace_back();
      return source_rows;
    }
    const auto build_with_prefix = [&]() {
      std::string sql;
      if (ins.with_clause.has_value()) {
        sql.append(SliceSpan(tree_, ins.with_clause->span));
        sql.push_back(' ');
      }
      return sql;
    };
    if (const auto* vals = std::get_if<InsertValuesSource>(&ins.source); vals != nullptr) {
      std::string query_sql = build_with_prefix();
      query_sql.append(SliceSpan(tree_, vals->span));
      return RunInternalSelect(query_sql, parameters_, ctx_,
                               AuthorizeSelectOptions{.emit_select_action = false}, true,
                               /*allow_reverse=*/true, failure_action_out_);
    }
    if (const auto* sel = std::get_if<InsertSelectSource>(&ins.source); sel != nullptr) {
      std::string query_sql = build_with_prefix();
      query_sql.append(SliceSpan(tree_, tree_.select_query(sel->query).span));
      return RunInternalSelect(query_sql, parameters_, ctx_,
                               AuthorizeSelectOptions{.emit_select_action = true}, true,
                               /*allow_reverse=*/true, failure_action_out_);
    }
    return source_rows;
  }

  [[nodiscard]] Result<VirtualTableMutationResult> RunInsert(const InsertStatement& ins) {
    auto target_map = BuildInsertTargetMap(ins);
    if (!target_map.has_value()) {
      return std::unexpected(std::move(target_map.error()));
    }
    auto source_rows = EvaluateInsertSourceRows(ins);
    if (!source_rows.has_value()) {
      return std::unexpected(std::move(source_rows.error()));
    }

    const bool is_default_values = std::holds_alternative<InsertDefaultValuesSource>(ins.source);
    const VirtualTableConflictAction conflict = MapConflictAction(EffectiveConflict(ins.conflict));
    VirtualTableMutationResult out{};
    for (const auto& src_row : *source_rows) {
      if (auto ok = CheckInterrupt(ctx_.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      if (!is_default_values && src_row.size() != target_map->size()) {
        return std::unexpected(
            VtabError(ErrorCode::Generic, std::to_string(src_row.size()) + " values for " +
                                              std::to_string(target_map->size()) + " columns"));
      }
      VirtualTableUpdateRequest req;
      req.kind = VirtualTableUpdateRequest::Kind::Insert;
      req.on_conflict = conflict;
      req.column_values.resize(col_count_);
      if (!is_default_values) {
        for (std::size_t i = 0U; i < target_map->size(); ++i) {
          if ((*target_map)[i] < 0) {
            auto rid = ExtractRowIdArg(src_row[i], true);
            if (!rid.has_value()) {
              return std::unexpected(std::move(rid.error()));
            }
            req.new_rowid = *rid;
          } else {
            req.column_values[static_cast<std::size_t>((*target_map)[i])] = src_row[i].Clone();
          }
        }
      }
      auto inserted_rowid = vtab_.Update(req);
      if (!inserted_rowid.has_value()) {
        return HandleUpdateFailure(std::move(inserted_rowid.error()), conflict, out);
      }
      ++out.changes;
      out.last_insert_rowid = *inserted_rowid;
    }
    if (auto committed = FlushAndReleaseSavepoint(); !committed.has_value()) {
      return std::unexpected(std::move(committed.error()));
    }
    return out;
  }

  [[nodiscard]] Result<VirtualTableMutationResult> RunDelete(const DeleteStatement& del) {
    std::string select_sql;
    if (del.with_clause.has_value()) {
      select_sql.append(SliceSpan(tree_, del.with_clause->span));
      select_sql.push_back(' ');
    }
    std::string alias_sql;
    std::string qual_dot = "\"main\"." + QuoteIdent(mutation_.table_name) + ".";
    if (const std::optional<SourceSpan> alias = del.alias; alias.has_value()) {
      auto decoded = DequoteIdent(tree_, *alias);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      qual_dot = "\"main\"." + QuoteIdent(*decoded) + ".";
      alias_sql = " AS " + QuoteIdent(*decoded);
    }
    select_sql.append("SELECT ");
    select_sql.append(qual_dot);
    select_sql.append(PickUnshadowedRowIdAlias(schema_));
    select_sql.append(" FROM \"main\".");
    select_sql.append(QuoteIdent(mutation_.table_name));
    select_sql.append(alias_sql);
    if (const std::optional<ExpressionId> where = del.where; where.has_value()) {
      select_sql.append(" WHERE ");
      select_sql.append(SliceSpan(tree_, tree_.expression(*where).span));
    }
    const bool check_del_auth = del.where.has_value() || del.with_clause.has_value();
    auto rows = RunInternalSelect(select_sql, parameters_, ctx_,
                                  AuthorizeSelectOptions{
                                      .emit_select_action = false,
                                      .skip_leading_projection_exprs = 1U,
                                      .skip_table_only_read_check = true,
                                  },
                                  check_del_auth, false, failure_action_out_);
    if (!rows.has_value()) {
      return std::unexpected(std::move(rows.error()));
    }
    VirtualTableMutationResult out{};
    for (const auto& row : *rows) {
      if (auto ok = CheckInterrupt(ctx_.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      if (row.empty()) {
        continue;
      }
      auto rid = ExtractRowIdArg(row[0], false);
      if (!rid.has_value() || !rid->has_value()) {
        return std::unexpected(
            VtabError(ErrorCode::Generic, "DELETE on virtual table requires integer rowid"));
      }
      VirtualTableUpdateRequest req;
      req.kind = VirtualTableUpdateRequest::Kind::Delete;
      req.old_rowid = *rid;
      auto res = vtab_.Update(req);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      ++out.changes;
    }
    if (auto committed = FlushAndReleaseSavepoint(); !committed.has_value()) {
      return std::unexpected(std::move(committed.error()));
    }
    return out;
  }

  [[nodiscard]] Result<std::pair<int, std::string>> ResolveUpdateColumn(SourceSpan col_span) const {
    auto cname = DequoteIdent(tree_, col_span);
    if (!cname.has_value()) {
      return std::unexpected(std::move(cname.error()));
    }
    if (const auto idx = FindColumnIndex(*cname); idx.has_value()) {
      return std::make_pair(static_cast<int>(*idx), schema_.columns[*idx].name);
    }
    if (!schema_.without_rowid && IsRowIdName(*cname)) {
      return std::make_pair(-1, std::string{"rowid"});
    }
    return std::unexpected(VtabError(ErrorCode::Generic, "no such column: " + *cname));
  }

  [[nodiscard]] Result<bool> CheckUpdateColumnAuth(const std::string& canonical_col) const {
    if (ctx_.authorizer != nullptr && ctx_.authorizer->callback != nullptr) {
      constexpr int kAuthUpdate = 23;
      constexpr int kAuthIgnore = 2;
      constexpr int kAuthOk = 0;
      const int rc = ctx_.authorizer->callback(ctx_.authorizer->user_data, kAuthUpdate,
                                               mutation_.table_name.c_str(), canonical_col.c_str(),
                                               "main", ctx_.trigger_or_view);
      if (rc == kAuthIgnore) {
        return false;
      }
      if (rc != kAuthOk) {
        return std::unexpected(VtabError(ErrorCode::Authorization, "not authorized"));
      }
    }
    return true;
  }

  [[nodiscard]] Result<UpdatePlan> BuildUpdatePlan(
      const UpdateStatement& upd, std::string_view full_sql,
      std::span<const TriggeredParameterOccurrence> param_occ) const {
    UpdatePlan plan;
    if (upd.with_clause.has_value()) {
      plan.with_sql = trigger_internal::RewriteSpanWithIndexedParams(full_sql, param_occ,
                                                                     upd.with_clause->span);
      plan.with_sql.push_back(' ');
    }
    const auto append_scalar_assignment = [&](SourceSpan col_span, ExpressionId expr_id) -> Status {
      auto resolved = ResolveUpdateColumn(col_span);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      auto allowed = CheckUpdateColumnAuth(resolved->second);
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      plan.any_effective = true;
      plan.assign_targets.push_back(AssignTarget{
          .target_idx = resolved->first,
          .ignored = false,
          .from_subquery = false,
          .scalar_slot = plan.scalar_exprs.size(),
      });
      plan.scalar_exprs.push_back(trigger_internal::RewriteSpanWithIndexedParams(
          full_sql, param_occ, tree_.expression(expr_id).span));
      return {};
    };
    for (const UpdateAssignment& assign : upd.assignments) {
      if (!assign.is_column_list() ||
          (assign.columns.size() == 1U && assign.tuple_expressions.empty())) {
        if (auto ok = append_scalar_assignment(assign.column, assign.expression); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (!assign.tuple_expressions.empty()) {
        if (assign.tuple_expressions.size() != assign.columns.size()) {
          return std::unexpected(VtabError(
              ErrorCode::Generic, std::to_string(assign.columns.size()) + " columns assigned " +
                                      std::to_string(assign.tuple_expressions.size()) + " values"));
        }
        for (std::size_t ci = 0U; ci < assign.columns.size(); ++ci) {
          if (auto ok = append_scalar_assignment(assign.columns[ci], assign.tuple_expressions[ci]);
              !ok.has_value()) {
            return std::unexpected(std::move(ok.error()));
          }
        }
      } else {
        const auto subq_span = trigger_internal::UnwrappedSubquerySpan(tree_, assign.expression);
        if (!subq_span.has_value()) {
          return std::unexpected(
              VtabError(ErrorCode::Generic,
                        std::to_string(assign.columns.size()) + " columns assigned 1 values"));
        }
        const std::size_t group_begin = plan.assign_targets.size();
        bool group_has_effective = false;
        for (const SourceSpan cspan : assign.columns) {
          auto resolved = ResolveUpdateColumn(cspan);
          if (!resolved.has_value()) {
            return std::unexpected(std::move(resolved.error()));
          }
          auto allowed = CheckUpdateColumnAuth(resolved->second);
          if (!allowed.has_value()) {
            return std::unexpected(std::move(allowed.error()));
          }
          if (*allowed) {
            plan.any_effective = true;
            group_has_effective = true;
          }
          plan.assign_targets.push_back(AssignTarget{
              .target_idx = resolved->first,
              .ignored = !*allowed,
              .from_subquery = true,
          });
        }
        if (group_has_effective) {
          plan.subq_groups.push_back(trigger_internal::SubqueryTupleGroup{
              .target_begin = group_begin,
              .target_count = assign.columns.size(),
              .subquery_sql = trigger_internal::FormatSubqueryWithPrefix(
                  plan.with_sql, tree_, assign.expression, full_sql, param_occ),
              .raw_subquery_sql =
                  trigger_internal::RewriteSpanWithIndexedParams(full_sql, param_occ, *subq_span),
          });
        }
      }
    }
    return plan;
  }

  [[nodiscard]] Status EvaluateUpdateSubqueriesForRow(
      std::span<const SqlValue> row, std::int64_t old_rowid_val,
      const UpdateRowSubqueryInputs& inputs,
      std::span<trigger_internal::SubqueryTupleGroup> subq_groups,
      std::vector<SqlValue>& rhs_all) const {
    TriggerRowValues vtab_row;
    vtab_row.has_rowid = !schema_.without_rowid;
    vtab_row.rowid = old_rowid_val;
    vtab_row.column_names.reserve(col_count_);
    vtab_row.column_affinities.reserve(col_count_);
    vtab_row.column_collations.reserve(col_count_);
    vtab_row.values.reserve(col_count_);
    for (std::size_t c = 0U; c < col_count_; ++c) {
      vtab_row.column_names.push_back(schema_.columns[c].name);
      vtab_row.column_affinities.push_back(TypeAffinity::None);
      vtab_row.column_collations.emplace_back("BINARY");
      vtab_row.values.push_back(row[1U + c].Clone());
    }
    trigger_internal::ApplyIgnoredColumnsMask(vtab_row, "main", mutation_.table_name,
                                              inputs.ignored_subq_cols);
    std::vector<trigger_internal::CapturedFromRow> from_rows =
        inputs.need_from_rows
            ? trigger_internal::BuildFromTriggerRows(inputs.probed_from->schemas, row)
            : std::vector<trigger_internal::CapturedFromRow>{};
    std::vector<TriggerNamedRow> extra_outer;
    extra_outer.reserve(from_rows.size());
    for (trigger_internal::CapturedFromRow& fr : from_rows) {
      trigger_internal::ApplyIgnoredColumnsMask(fr.row, fr.schema_name, fr.base_table_name,
                                                inputs.ignored_subq_cols);
      extra_outer.push_back(TriggerNamedRow{
          .schema_name = fr.schema_name,
          .qualifier = fr.qualifier,
          .row = &fr.row,
      });
    }
    const TriggerBindContext sub_ctx{
        .old_row =
            ctx_.trigger_bind_context != nullptr ? ctx_.trigger_bind_context->old_row : nullptr,
        .new_row =
            ctx_.trigger_bind_context != nullptr ? ctx_.trigger_bind_context->new_row : nullptr,
        .returning_row = &vtab_row,
        .returning_schema_name = "main",
        .returning_table_name = inputs.target_qual,
        .extra_outer_rows = extra_outer,
        .conflict_override = inputs.effective_conflict,
    };
    for (trigger_internal::SubqueryTupleGroup& grp : subq_groups) {
      if (grp.cached_values.has_value()) {
        const std::vector<SqlValue>& cached = *grp.cached_values;
        for (std::size_t k = 0U; k < grp.target_count && k < cached.size(); ++k) {
          rhs_all[grp.target_begin + k] = cached[k].Clone();
        }
        continue;
      }
      auto sub = RunInternalSelectFull(grp.subquery_sql, parameters_, ctx_,
                                       AuthorizeSelectOptions{.emit_select_action = false}, true,
                                       false, &sub_ctx, failure_action_out_);
      if (!sub.has_value()) {
        return std::unexpected(std::move(sub.error()));
      }
      if (sub->column_names.size() != grp.target_count) {
        return std::unexpected(VtabError(ErrorCode::Generic,
                                         std::to_string(grp.target_count) + " columns assigned " +
                                             std::to_string(sub->column_names.size()) + " values"));
      }
      std::vector<SqlValue> grp_vals;
      if (grp.is_uncorrelated) {
        grp_vals.reserve(grp.target_count);
      }
      for (std::size_t k = 0U; k < grp.target_count; ++k) {
        SqlValue v =
            (!sub->rows.empty() && k < sub->rows[0].size()) ? sub->rows[0][k].Clone() : SqlValue{};
        if (grp.is_uncorrelated) {
          grp_vals.push_back(v.Clone());
        }
        rhs_all[grp.target_begin + k] = std::move(v);
      }
      if (grp.is_uncorrelated) {
        grp.cached_values = std::move(grp_vals);
      }
    }
    return {};
  }

  [[nodiscard]] Result<std::vector<VirtualTableUpdateRequest>> BuildUpdateRequests(
      std::span<const std::vector<SqlValue>> rows, UpdatePlan& plan,
      const UpdateRowSubqueryInputs& subq_inputs, VirtualTableConflictAction conflict) const {
    std::vector<VirtualTableUpdateRequest> prepared_requests;
    prepared_requests.reserve(rows.size());
    for (const auto& row : rows) {
      if (auto ok = CheckInterrupt(ctx_.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      if (row.size() < 1U + col_count_ + plan.scalar_exprs.size()) {
        return std::unexpected(
            VtabError(ErrorCode::Internal, "unexpected UPDATE column projection width"));
      }
      auto old_rid = ExtractRowIdArg(row[0], false);
      if (!old_rid.has_value() || !old_rid->has_value()) {
        return std::unexpected(
            VtabError(ErrorCode::Generic, "UPDATE on virtual table requires integer rowid"));
      }
      const std::int64_t old_rowid_val = **old_rid;
      std::vector<SqlValue> rhs_all(plan.assign_targets.size());
      for (std::size_t a = 0U; a < plan.assign_targets.size(); ++a) {
        if (!plan.assign_targets[a].from_subquery && !plan.assign_targets[a].ignored) {
          rhs_all[a] = row[1U + col_count_ + plan.assign_targets[a].scalar_slot].Clone();
        }
      }
      if (!plan.subq_groups.empty()) {
        if (auto ok = EvaluateUpdateSubqueriesForRow(row, old_rowid_val, subq_inputs,
                                                     plan.subq_groups, rhs_all);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
      VirtualTableUpdateRequest req;
      req.kind = VirtualTableUpdateRequest::Kind::Update;
      req.old_rowid = old_rowid_val;
      req.new_rowid = old_rowid_val;
      req.on_conflict = conflict;
      req.column_values.reserve(col_count_);
      for (std::size_t c = 0U; c < col_count_; ++c) {
        req.column_values.push_back(row[1U + c].Clone());
      }
      for (std::size_t a = 0U; a < plan.assign_targets.size(); ++a) {
        if (plan.assign_targets[a].ignored) {
          continue;
        }
        const SqlValue& new_val = rhs_all[a];
        if (plan.assign_targets[a].target_idx < 0) {
          auto new_rid = ExtractRowIdArg(new_val, false);
          if (!new_rid.has_value()) {
            return std::unexpected(std::move(new_rid.error()));
          }
          req.new_rowid = *new_rid;
        } else {
          req.column_values[static_cast<std::size_t>(plan.assign_targets[a].target_idx)] =
              new_val.Clone();
        }
      }
      prepared_requests.push_back(std::move(req));
    }
    return prepared_requests;
  }

  [[nodiscard]] Result<VirtualTableMutationResult> RunUpdate(const UpdateStatement& upd) {
    auto collected_params = CollectParameters(tree_);
    if (!collected_params.has_value()) {
      return std::unexpected(std::move(collected_params.error()));
    }
    const auto& param_occ = collected_params->occurrences;
    const std::string_view full_sql = tree_.source().bytes();
    auto plan_res = BuildUpdatePlan(upd, full_sql, param_occ);
    if (!plan_res.has_value()) {
      return std::unexpected(std::move(plan_res.error()));
    }
    UpdatePlan plan = std::move(*plan_res);
    VirtualTableMutationResult out{};
    if (!plan.any_effective) {
      sp_guard_.Release();
      return out;
    }

    std::string alias_sql;
    std::string target_qual = mutation_.table_name;
    if (const std::optional<SourceSpan> alias = upd.alias; alias.has_value()) {
      auto decoded = DequoteIdent(tree_, *alias);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      target_qual = *decoded;
      alias_sql = " AS " + QuoteIdent(*decoded);
    }
    const std::string qual_dot = "\"main\"." + QuoteIdent(target_qual) + ".";
    const trigger_internal::FormattedUpdateFrom join_from =
        trigger_internal::FormatUpdateJoinFromClause(
            full_sql, tree_, upd, "\"main\"." + QuoteIdent(mutation_.table_name) + alias_sql,
            param_occ);

    const bool need_from_rows = !upd.from.empty() && !plan.subq_groups.empty();
    trigger_internal::ProbedUpdateFromCapture probed_from;
    if (need_from_rows) {
      const std::string from_probe = plan.with_sql + "SELECT 1 FROM " + join_from.from_sql;
      auto probed = trigger_internal::ProbeUpdateFromColumnSchema(
          from_probe, join_from.target_is_last, ctx_.catalog,
          1U + col_count_ + plan.scalar_exprs.size(), ctx_.registrations,
          ctx_.trigger_bind_context);
      if (!probed.has_value()) {
        return std::unexpected(std::move(probed.error()));
      }
      probed_from = std::move(*probed);
    }
    if (!plan.subq_groups.empty()) {
      TriggerRowValues dummy_vtab;
      dummy_vtab.has_rowid = !schema_.without_rowid;
      dummy_vtab.column_names.reserve(col_count_);
      dummy_vtab.column_affinities.reserve(col_count_);
      dummy_vtab.column_collations.reserve(col_count_);
      dummy_vtab.values.resize(col_count_);
      for (const VirtualTableColumnSpec& col : schema_.columns) {
        dummy_vtab.column_names.push_back(col.name);
        dummy_vtab.column_affinities.push_back(TypeAffinity::None);
        dummy_vtab.column_collations.emplace_back("BINARY");
      }
      if (auto ok = trigger_internal::ValidateSubqueryTupleGroupsForRow(
              ctx_.catalog, dummy_vtab, "main", target_qual, plan.subq_groups, probed_from.schemas,
              nullptr, ctx_.registrations, ctx_.trigger_bind_context);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }

    std::string select_sql = plan.with_sql + "SELECT ";
    select_sql.append(qual_dot);
    select_sql.append(PickUnshadowedRowIdAlias(schema_));
    for (std::size_t i = 0U; i < col_count_; ++i) {
      select_sql.append(", ");
      select_sql.append(qual_dot);
      select_sql.append(QuoteIdent(schema_.columns[i].name));
    }
    for (const std::string& expr_sql : plan.scalar_exprs) {
      select_sql.append(", (");
      select_sql.append(expr_sql);
      select_sql.push_back(')');
    }
    if (need_from_rows) {
      if (probed_from.use_wildcard) {
        select_sql.append(", *");
      }
      select_sql.append(probed_from.extra_capture_sql);
    }
    select_sql.append(" FROM ");
    select_sql.append(join_from.from_sql);
    if (const std::optional<ExpressionId> where = upd.where; where.has_value()) {
      select_sql.append(" WHERE ");
      select_sql.append(trigger_internal::RewriteSpanWithIndexedParams(
          full_sql, param_occ, tree_.expression(*where).span));
    }
    auto rows =
        RunInternalSelect(select_sql, parameters_, ctx_,
                          AuthorizeSelectOptions{
                              .emit_select_action = false,
                              .skip_leading_projection_exprs = 1U + col_count_,
                              .skip_projection_exprs_from =
                                  need_from_rows ? (1U + col_count_ + plan.scalar_exprs.size())
                                                 : std::numeric_limits<std::size_t>::max(),
                              .skip_table_only_read_check = true,
                              .skip_last_root_source_table_only_read = join_from.target_is_last,
                          },
                          true, false, failure_action_out_);
    if (!rows.has_value()) {
      return std::unexpected(std::move(rows.error()));
    }
    std::vector<trigger_internal::IgnoredOuterColumn> ignored_subq_cols;
    if (!plan.subq_groups.empty() && !rows->empty()) {
      auto ignored = trigger_internal::CollectIgnoredOuterSubqueryColumns(
          ctx_.authorizer, ctx_.catalog, plan.with_sql, join_from, plan.subq_groups,
          ctx_.trigger_or_view, ctx_.registrations, ctx_.trigger_bind_context);
      if (!ignored.has_value()) {
        return std::unexpected(std::move(ignored.error()));
      }
      ignored_subq_cols = std::move(*ignored);
    }

    const ConflictAction effective_conflict = EffectiveConflict(upd.conflict);
    const VirtualTableConflictAction conflict = MapConflictAction(effective_conflict);
    auto prepared_requests = BuildUpdateRequests(*rows, plan,
                                                 UpdateRowSubqueryInputs{
                                                     .target_qual = target_qual,
                                                     .effective_conflict = effective_conflict,
                                                     .need_from_rows = need_from_rows,
                                                     .probed_from = &probed_from,
                                                     .ignored_subq_cols = ignored_subq_cols,
                                                 },
                                                 conflict);
    if (!prepared_requests.has_value()) {
      return std::unexpected(std::move(prepared_requests.error()));
    }
    for (const VirtualTableUpdateRequest& req : *prepared_requests) {
      if (auto ok = CheckInterrupt(ctx_.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      auto res = vtab_.Update(req);
      if (!res.has_value()) {
        return HandleUpdateFailure(std::move(res.error()), conflict, out);
      }
      ++out.changes;
    }
    if (auto committed = FlushAndReleaseSavepoint(); !committed.has_value()) {
      return std::unexpected(std::move(committed.error()));
    }
    return out;
  }

  const PreparedVirtualTableMutation& mutation_;
  std::span<const SqlValue> parameters_;
  const VirtualTableMutationContext& ctx_;
  VirtualTableMutationResult* partial_on_fail_;
  VmFailureAction* failure_action_out_;
  VirtualTable& vtab_;
  StmtSavepointGuard& sp_guard_;
  const SyntaxTree& tree_;
  const VirtualTableSchema& schema_;
  std::size_t col_count_;
};

}  // namespace

Result<VirtualTableMutationResult> ExecuteVirtualTableMutation(
    const PreparedVirtualTableMutation& mutation, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx, VirtualTableMutationResult* partial_on_fail,
    VmFailureAction* failure_action_out, const SyntaxTree* tree_override) {
  if (failure_action_out != nullptr) {
    *failure_action_out = VmFailureAction::Abort;
  }
  if (ctx.catalog == nullptr || ctx.database == nullptr) {
    return std::unexpected(
        VtabError(ErrorCode::Internal, "virtual table mutation context is incomplete"));
  }
  const VirtualTableRegistry* reg = ctx.registrations != nullptr
                                        ? ctx.registrations->virtual_table_registry()
                                        : &CoreVirtualTableRegistry();
  const auto vtab = reg->FindConnectedTable(mutation.table_name);
  if (vtab == nullptr) {
    return std::unexpected(
        VtabError(ErrorCode::Generic, "virtual table is not connected: " + mutation.table_name));
  }
  if (!vtab->supports_update()) {
    return std::unexpected(
        VtabError(ErrorCode::ReadOnly, "table " + mutation.table_name + " may not be modified"));
  }
  if (auto enlisted = EnlistVirtualTable(ctx.tx_state, vtab); !enlisted.has_value()) {
    return std::unexpected(std::move(enlisted.error()));
  }

  // Establish an internal statement-level savepoint (-1) so any mid-statement failure (constraint
  // error, interrupt, shadow-table flush error, or OOM) atomically reverts both in-memory index
  // mutations and pending shadow_ops_ even inside an explicit BEGIN transaction.
  if (auto sp = vtab->Savepoint(kVtabStatementSavepointId); !sp.has_value()) {
    return std::unexpected(std::move(sp.error()));
  }
  StmtSavepointGuard stmt_sp_guard{*vtab};

  const SyntaxTree* active_tree =
      tree_override != nullptr
          ? tree_override
          : (mutation.parsed_tree.has_value() ? &*mutation.parsed_tree : nullptr);
  std::optional<SyntaxTree> fallback_tree;
  if (active_tree == nullptr) {
    auto parsed = ParseOne(Utf8View{mutation.sql_text});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(
          VtabError(ErrorCode::Internal, "failed to re-parse virtual table mutation"));
    }
    fallback_tree.emplace(std::move(*parsed->tree));
    active_tree = &*fallback_tree;
  }

  VirtualTableMutationRunner runner{
      mutation,           parameters, ctx,           partial_on_fail,
      failure_action_out, *vtab,      stmt_sp_guard, *active_tree,
  };
  return runner.Run();
}

std::expected<std::optional<VirtualTableMutationResult>, TriggeredVirtualTableDmlFailure>
TryExecuteTriggeredVirtualTableDml(const SyntaxTree& tree, std::span<const SqlValue> parameters,
                                   const VirtualTableMutationContext& ctx, bool check_authorizer) {
  if (ctx.tx_state == nullptr || ctx.writer == nullptr || ctx.catalog == nullptr) {
    return std::optional<VirtualTableMutationResult>{};
  }
  auto vtab_mut = MaybePrepareVirtualTableMutation(tree, ctx.catalog, ctx.registrations,
                                                   ctx.trigger_bind_context);
  if (!vtab_mut.has_value()) {
    return std::unexpected(TriggeredVirtualTableDmlFailure{
        .error = std::move(vtab_mut.error()),
        .action = VmFailureAction::Abort,
    });
  }
  if (*vtab_mut == nullptr) {
    return std::optional<VirtualTableMutationResult>{};
  }
  if (check_authorizer && ctx.authorizer != nullptr && ctx.authorizer->callback != nullptr) {
    auto auth = AuthorizeSyntaxDmlStatement(*ctx.authorizer, tree, ctx.catalog, ctx.registrations,
                                            ctx.limits, false, ctx.trigger_or_view);
    if (!auth.has_value()) {
      return std::unexpected(TriggeredVirtualTableDmlFailure{
          .error = std::move(auth.error()),
          .action = VmFailureAction::Abort,
      });
    }
    if (*auth == AuthorizationOutcome::IgnoreStatement) {
      return std::optional<VirtualTableMutationResult>{VirtualTableMutationResult{}};
    }
  }
  VmFailureAction action = VmFailureAction::Abort;
  auto executed = ExecuteVirtualTableMutation(**vtab_mut, parameters, ctx, nullptr, &action, &tree);
  if (!executed.has_value()) {
    return std::unexpected(TriggeredVirtualTableDmlFailure{
        .error = std::move(executed.error()),
        .action = action,
    });
  }
  return std::optional<VirtualTableMutationResult>{*executed};
}

Status SavepointVirtualTableTransaction(VirtualTableTransactionState& tx, int savepoint_id) try {
  tx.active_savepoints.reserve(tx.active_savepoints.size() + 1U);
  std::vector<VirtualTable*> saved;
  saved.reserve(tx.touched.size());
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr && !IsPendingDropped(tx, vtab.get())) {
      if (auto st = vtab->Savepoint(savepoint_id); !st.has_value()) {
        for (VirtualTable* prev : saved) {
          [[maybe_unused]] const Status rb = prev->RollbackTo(savepoint_id);
          [[maybe_unused]] const Status rel = prev->Release(savepoint_id);
        }
        return st;
      }
      saved.push_back(vtab.get());
    }
  }
  tx.active_savepoints.push_back(savepoint_id);
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status ReleaseVirtualTableTransaction(VirtualTableTransactionState& tx, int savepoint_id) {
  if (savepoint_id < 0) {
    std::erase_if(tx.active_savepoints, [&](int id) noexcept { return id == savepoint_id; });
  } else {
    std::erase_if(tx.active_savepoints, [&](int id) noexcept { return id >= savepoint_id; });
  }
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr && !IsPendingDropped(tx, vtab.get())) {
      if (auto st = vtab->Release(savepoint_id); !st.has_value()) {
        return st;
      }
    }
  }
  return {};
}

Status RollbackToVirtualTableTransaction(VirtualTableTransactionState& tx,
                                         VirtualTableSavepointRestore restore,
                                         SessionRegistrationTable& registrations) {
  // Remove rolled-back newly created virtual tables from tx.touched BEFORE destroying them so
  // RollbackTo / Sync / Commit never invoke callbacks on a destroyed VirtualTable instance.
  for (std::size_t i = restore.created_watermark; i < tx.pending_created.size(); ++i) {
    const PendingVirtualTableEntry& pending = tx.pending_created[i];
    const VirtualTable* raw = pending.entry.instance.get();
    std::erase_if(tx.touched, [raw](const std::shared_ptr<VirtualTable>& p) noexcept {
      return p.get() == raw;
    });
    if (pending.entry.instance != nullptr) {
      [[maybe_unused]] const Status destroyed = pending.entry.instance->Destroy();
    }
    [[maybe_unused]] const Status removed =
        registrations.RemoveConnectedVirtualTableIfMatches(pending.entry.table_name, raw);
  }
  if (restore.created_watermark < tx.pending_created.size()) {
    tx.pending_created.resize(restore.created_watermark);
  }
  // Restore any virtual tables dropped after this savepoint (in reverse order) back into
  // SessionRegistrationTable so their enlisted instance remains live and tracked for subsequent
  // ROLLBACK/COMMIT instead of reconnecting an untracked fresh instance from disk.
  for (std::size_t i = tx.pending_dropped.size(); i > restore.dropped_watermark; --i) {
    const PendingVirtualTableEntry& pending = tx.pending_dropped[i - 1U];
    if (pending.entry.instance != nullptr) {
      [[maybe_unused]] const Status restored = registrations.SetConnectedVirtualTable(
          pending.entry.table_name, pending.entry.module_name, pending.entry.module_arguments,
          pending.entry.instance, pending.synced_data_version, pending.shadow_root_page,
          pending.synced_mutation_generation, pending.shadow_root_pages);
    }
  }
  if (restore.dropped_watermark < tx.pending_dropped.size()) {
    tx.pending_dropped.resize(restore.dropped_watermark);
  }
  if (restore.savepoint_id < 0) {
    std::erase_if(tx.active_savepoints,
                  [&](int id) noexcept { return id == restore.savepoint_id; });
  } else {
    std::erase_if(tx.active_savepoints, [&](int id) noexcept { return id > restore.savepoint_id; });
  }
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr) {
      if (auto st = vtab->RollbackTo(restore.savepoint_id); !st.has_value()) {
        return st;
      }
    }
  }
  return {};
}

Status SyncVirtualTableTransaction(const VirtualTableTransactionState& tx,
                                   const VirtualTableShadowFlushContext& flush_ctx) {
  constexpr int kSyncSavepointId = -2;
  std::vector<VirtualTable*> synced_vtabs;
  synced_vtabs.reserve(tx.touched.size());

  const auto rollback_synced = [&]() noexcept {
    for (VirtualTable* vt : synced_vtabs) {
      try {
        [[maybe_unused]] const Status rb = vt->RollbackTo(kSyncSavepointId);
        [[maybe_unused]] const Status rel = vt->Release(kSyncSavepointId);
      } catch (...) {
        continue;
      }
    }
  };

  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr && !IsPendingDropped(tx, vtab.get())) {
      if (auto sp = vtab->Savepoint(kSyncSavepointId); !sp.has_value()) {
        rollback_synced();
        return sp;
      }
      synced_vtabs.push_back(vtab.get());
      if (auto st = vtab->Sync(); !st.has_value()) {
        rollback_synced();
        return st;
      }
      if (auto flushed = FlushShadowWriteOps(*vtab, flush_ctx); !flushed.has_value()) {
        rollback_synced();
        return flushed;
      }
    }
  }
  for (VirtualTable* vt : synced_vtabs) {
    [[maybe_unused]] const Status rel = vt->Release(kSyncSavepointId);
  }
  return {};
}

void CommitVirtualTableTransaction(VirtualTableTransactionState& tx,
                                   SessionRegistrationTable& registrations) noexcept {
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr && !IsPendingDropped(tx, vtab.get())) {
      [[maybe_unused]] const Status ignored = vtab->Commit();
    }
  }
  for (const PendingVirtualTableEntry& pending : tx.pending_dropped) {
    if (pending.entry.instance != nullptr) {
      [[maybe_unused]] const Status destroyed = pending.entry.instance->Destroy();
    }
    // Only evict the connected registration if it still points to the dropped instance (not a
    // newer virtual table recreated with the same name later in the same transaction).
    [[maybe_unused]] const Status removed = registrations.RemoveConnectedVirtualTableIfMatches(
        pending.entry.table_name, pending.entry.instance.get());
  }
  tx.touched.clear();
  tx.pending_created.clear();
  tx.pending_dropped.clear();
  tx.active_savepoints.clear();
}

void RollbackVirtualTableTransaction(VirtualTableTransactionState& tx,
                                     SessionRegistrationTable& registrations) noexcept {
  // Erase newly created virtual tables from tx.touched before destroying them.
  for (const PendingVirtualTableEntry& pending : tx.pending_created) {
    const VirtualTable* raw = pending.entry.instance.get();
    std::erase_if(tx.touched, [raw](const std::shared_ptr<VirtualTable>& p) noexcept {
      return p.get() == raw;
    });
    if (pending.entry.instance != nullptr) {
      [[maybe_unused]] const Status destroyed = pending.entry.instance->Destroy();
    }
    [[maybe_unused]] const Status removed =
        registrations.RemoveConnectedVirtualTableIfMatches(pending.entry.table_name, raw);
  }
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr) {
      [[maybe_unused]] const Status ignored = vtab->Rollback();
    }
  }
  // Restore any dropped virtual tables (in reverse order) back into SessionRegistrationTable so
  // rolled-back drops never leave unregistered stale/ghost instances behind.
  for (std::size_t i = tx.pending_dropped.size(); i > 0U; --i) {
    PendingVirtualTableEntry& pending = tx.pending_dropped[i - 1U];
    if (pending.entry.instance != nullptr) {
      [[maybe_unused]] const Status restored = registrations.SetConnectedVirtualTable(
          std::move(pending.entry.table_name), std::move(pending.entry.module_name),
          std::move(pending.entry.module_arguments), std::move(pending.entry.instance),
          pending.synced_data_version, pending.shadow_root_page, pending.synced_mutation_generation,
          std::move(pending.shadow_root_pages));
    }
  }
  tx.touched.clear();
  tx.pending_created.clear();
  tx.pending_dropped.clear();
  tx.active_savepoints.clear();
}

}  // namespace modern_sqlite::session_detail
