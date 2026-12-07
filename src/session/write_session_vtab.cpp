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
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_internal.hpp"

namespace modern_sqlite::session_detail {
namespace {

constexpr std::size_t kMaxVirtualParameters = 32'766U;

[[nodiscard]] Error VtabError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Status CheckInterrupt(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(VtabError(ErrorCode::kInterrupted, "interrupted"));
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
    return std::unexpected(VtabError(ErrorCode::kGeneric, "invalid identifier in statement"));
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
    case ConflictAction::kRollback:
      return VirtualTableConflictAction::kRollback;
    case ConflictAction::kIgnore:
      return VirtualTableConflictAction::kIgnore;
    case ConflictAction::kFail:
      return VirtualTableConflictAction::kFail;
    case ConflictAction::kReplace:
      return VirtualTableConflictAction::kReplace;
    case ConflictAction::kAbort:
    case ConflictAction::kDefault:
      return VirtualTableConflictAction::kAbort;
  }
  return VirtualTableConflictAction::kAbort;
}

[[nodiscard]] Result<std::vector<std::optional<std::string>>> CollectParameters(
    const SyntaxTree& tree) {
  std::vector<std::optional<std::string>> names;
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
        return std::unexpected(VtabError(ErrorCode::kGeneric, "too many SQL variables"));
      }
      assigned = next_index++;
      if (assigned > names.size()) {
        names.resize(assigned);
      }
    } else if (!token.empty() && token.front() == '?') {
      std::size_t parsed = 0U;
      const auto [ptr, ec] =
          std::from_chars(token.data() + 1U, token.data() + token.size(), parsed);
      if (ec != std::errc{} || ptr != token.data() + token.size() || parsed == 0U ||
          parsed > kMaxVirtualParameters) {
        return std::unexpected(VtabError(ErrorCode::kGeneric, "invalid parameter number"));
      }
      assigned = parsed;
      if (assigned > names.size()) {
        names.resize(assigned);
      }
      if (!names[assigned - 1U].has_value()) {
        names[assigned - 1U] = std::string{token};
      }
      next_index = std::max(next_index, assigned + 1U);
    } else {
      bool found = false;
      for (std::size_t i = 0U; i < names.size(); ++i) {
        if (const auto& existing = names[i]; existing.has_value() && *existing == token) {
          assigned = i + 1U;
          found = true;
          break;
        }
      }
      if (!found) {
        if (next_index > kMaxVirtualParameters) {
          return std::unexpected(VtabError(ErrorCode::kGeneric, "too many SQL variables"));
        }
        assigned = next_index++;
        if (assigned > names.size()) {
          names.resize(assigned);
        }
        names[assigned - 1U] = std::string{token};
      }
    }
    (void)assigned;
  }
  return names;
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
  tx_state->touched.push_back(vtab);
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> RunInternalSelect(
    std::string_view sql, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx) {
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    return std::unexpected(ParseFailure(parsed.error()));
  }
  if (!parsed->tree.has_value()) {
    return std::vector<std::vector<SqlValue>>{};
  }
  auto bound =
      BindStatement(std::move(*parsed->tree), ctx.catalog, BindEnvOrCore(ctx.registrations));
  if (!bound.has_value()) {
    return std::unexpected(
        VtabError(bound.error().base_error_code(), std::string{bound.error().detail}));
  }
  auto logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    return std::unexpected(
        VtabError(logical.error().base_error_code(), std::string{logical.error().detail}));
  }
  auto physical =
      OptimizeLogicalStatementPlan(std::move(*logical), OptimizerOptionsOrCore(ctx.registrations));
  if (!physical.has_value()) {
    return std::unexpected(
        VtabError(physical.error().base_error_code(), std::string{physical.error().detail}));
  }
  if (!std::holds_alternative<PhysicalPlan>(*physical)) {
    return std::unexpected(VtabError(ErrorCode::kInternal, "expected SELECT physical plan"));
  }
  auto lowered = LowerPlan(std::get<PhysicalPlan>(*physical));
  if (!lowered.has_value()) {
    return std::unexpected(
        VtabError(lowered.error().base_error_code(), std::string{lowered.error().detail}));
  }
  auto vm = Vm::Create(*lowered, VmEnvOrCore(ctx.registrations));
  if (!vm.has_value()) {
    return std::unexpected(std::move(vm.error()));
  }
  for (std::size_t i = 0U; i < parameters.size() && i < lowered->parameter_count(); ++i) {
    if (auto st = vm->Bind(ParameterId{static_cast<std::uint32_t>(i)}, parameters[i]);
        !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
  }
  auto attached =
      ctx.temporary_storage != nullptr
          ? vm->AttachExecutionContext(VmExecutionContext{*ctx.database, ctx.catalog_generation,
                                                          *ctx.temporary_storage, ctx.interrupted})
          : vm->AttachExecutionContext(
                VmExecutionContext{*ctx.database, ctx.catalog_generation, ctx.interrupted});
  if (!attached.has_value()) {
    return std::unexpected(std::move(attached.error()));
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    auto step = vm->Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status detached = vm->DetachExecutionContext();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == VmStep::kDone) {
      break;
    }
    const auto row = vm->row();
    std::vector<SqlValue> copy;
    copy.reserve(row.size());
    for (const SqlValue& cell : row) {
      copy.push_back(cell.Clone());
    }
    rows.push_back(std::move(copy));
  }
  [[maybe_unused]] const Status detached = vm->DetachExecutionContext();
  return rows;
}

// Lossless integer conversion for explicit virtual-table ROWID values (matches SQLite's
// SQLITE_MISMATCH semantics for non-integral REAL, non-numeric TEXT, and BLOB).
[[nodiscard]] Result<std::optional<std::int64_t>> ExtractRowIdArg(const SqlValue& value,
                                                                  bool allow_null) {
  if (value.type() == SqlValueType::kNull) {
    if (!allow_null) {
      return std::unexpected(VtabError(ErrorCode::kTypeMismatch, "datatype mismatch"));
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
    return std::unexpected(VtabError(ErrorCode::kTypeMismatch, "datatype mismatch"));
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
  return std::unexpected(VtabError(ErrorCode::kTypeMismatch, "datatype mismatch"));
}

[[nodiscard]] bool IsPendingDropped(const VirtualTableTransactionState& tx,
                                    const VirtualTable* vtab) noexcept {
  return std::ranges::any_of(tx.pending_dropped,
                             [vtab](const auto& pair) { return pair.second.get() == vtab; });
}

[[nodiscard]] Status FlushShadowWriteOps(VirtualTable& vtab,
                                         const VirtualTableMutationContext& ctx) {
  const VirtualTableShadowPersistence shadow = vtab.shadow_persistence();
  const auto ops = vtab.TakeShadowWriteOps();
  if (!shadow.uses_content_shadow_table || ops.empty() || ctx.writer == nullptr ||
      ctx.catalog == nullptr || ctx.database == nullptr) {
    return {};
  }
  const auto shadow_id = ctx.catalog->FindTable(shadow.content_table_name, kMainDatabaseIndex);
  if (!shadow_id.has_value()) {
    return {};
  }
  const CatalogTable& shadow_tbl = ctx.catalog->table(*shadow_id);
  auto normalized_fmt = NormalizeSchemaFormat(ctx.schema_format);
  if (!normalized_fmt.has_value()) {
    return std::unexpected(std::move(normalized_fmt.error()));
  }
  const RecordCodecOptions rec_opts{
      .schema_format = static_cast<RecordSchemaFormat>(*normalized_fmt),
  };
  for (const VirtualTableShadowWriteOp& op : ops) {
    if (op.kind == VirtualTableShadowWriteOp::Kind::kDeleteAll) {
      std::vector<std::int64_t> all_rids;
      {
        auto cursor = TableBtreeCursor::Open(*ctx.database, PageNumber{shadow_tbl.root_page.value});
        if (!cursor.has_value()) {
          return std::unexpected(std::move(cursor.error()));
        }
        auto pos = cursor->First();
        if (!pos.has_value()) {
          return std::unexpected(std::move(pos.error()));
        }
        while (*pos) {
          auto rid = cursor->rowid();
          if (!rid.has_value()) {
            return std::unexpected(std::move(rid.error()));
          }
          all_rids.push_back(*rid);
          pos = cursor->Next();
          if (!pos.has_value()) {
            return std::unexpected(std::move(pos.error()));
          }
        }
      }
      if (!all_rids.empty()) {
        auto tw = ctx.writer->OpenTableBtree(PageNumber{shadow_tbl.root_page.value});
        if (!tw.has_value()) {
          return std::unexpected(std::move(tw.error()));
        }
        for (const std::int64_t rid : all_rids) {
          if (auto del = tw->Delete(rid); !del.has_value()) {
            return std::unexpected(std::move(del.error()));
          }
        }
      }
    } else if (op.kind == VirtualTableShadowWriteOp::Kind::kDelete) {
      auto tw = ctx.writer->OpenTableBtree(PageNumber{shadow_tbl.root_page.value});
      if (!tw.has_value()) {
        return std::unexpected(std::move(tw.error()));
      }
      if (auto del = tw->Delete(op.rowid); !del.has_value()) {
        return std::unexpected(std::move(del.error()));
      }
    } else {
      std::vector<SqlValue> fields;
      fields.reserve(1U + op.columns.size());
      fields.emplace_back();  // id INTEGER PRIMARY KEY stored in B-tree rowid
      for (const SqlValue& col : op.columns) {
        fields.push_back(col.Clone());
      }
      auto encoded = EncodeRecord(fields, rec_opts);
      if (!encoded.has_value()) {
        return std::unexpected(std::move(encoded.error()));
      }
      auto tw = ctx.writer->OpenTableBtree(PageNumber{shadow_tbl.root_page.value});
      if (!tw.has_value()) {
        return std::unexpected(std::move(tw.error()));
      }
      if (auto ins = tw->Insert(op.rowid, encoded->view(), BtreeInsertMode::kReplace);
          !ins.has_value()) {
        return std::unexpected(std::move(ins.error()));
      }
    }
  }
  return {};
}

}  // namespace

Result<std::shared_ptr<VirtualTable>> ExecuteCreateVirtualTable(
    const BoundCreateVirtualTable& vtab, const CreateVirtualTableContext& ctx) try {
  if (vtab.no_op) {
    return std::shared_ptr<VirtualTable>{};
  }
  if (ctx.pager == nullptr || ctx.database == nullptr || ctx.writer == nullptr ||
      ctx.registrations == nullptr) {
    return std::unexpected(
        VtabError(ErrorCode::kInternal, "CREATE VIRTUAL TABLE context is incomplete"));
  }

  const auto module = ctx.registrations->FindModule(vtab.module_name);
  if (module == nullptr) {
    return std::unexpected(VtabError(ErrorCode::kGeneric, "no such module: " + vtab.module_name));
  }
  if (!module->supports_create()) {
    return std::unexpected(
        VtabError(ErrorCode::kGeneric,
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
      if (*max_rid == (std::numeric_limits<std::int64_t>::max)()) {
        return std::unexpected(VtabError(ErrorCode::kFull, "database or disk is full"));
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
  if (auto ins = schema_writer->Insert(schema_rowid, encoded->view(), BtreeInsertMode::kInsertOnly);
      !ins.has_value()) {
    return std::unexpected(std::move(ins.error()));
  }
  const VirtualTableShadowPersistence shadow = instance->shadow_persistence();
  if (shadow.uses_content_shadow_table && !shadow.content_table_name.empty()) {
    auto shadow_tree = ctx.writer->CreateTableBtree();
    if (!shadow_tree.has_value()) {
      return std::unexpected(std::move(shadow_tree.error()));
    }
    const PageNumber shadow_root = shadow_tree->root_page();
    std::string shadow_sql =
        "CREATE TABLE " + QuoteIdent(shadow.content_table_name) + "(id INTEGER PRIMARY KEY";
    for (std::size_t c = 0U; c < shadow.content_column_count; ++c) {
      shadow_sql.append(", c");
      shadow_sql.append(std::to_string(c));
    }
    shadow_sql.push_back(')');
    const std::array<SqlValue, 5> shadow_schema_vals = {
        SqlValue::Text("table"),
        SqlValue::Text(std::string{shadow.content_table_name}),
        SqlValue::Text(std::string{shadow.content_table_name}),
        SqlValue::Integer(static_cast<std::int64_t>(shadow_root.value())),
        SqlValue::Text(std::move(shadow_sql)),
    };
    auto shadow_encoded = EncodeRecord(shadow_schema_vals, record_options);
    if (!shadow_encoded.has_value()) {
      return std::unexpected(std::move(shadow_encoded.error()));
    }
    if (auto ins_shadow = schema_writer->Insert(schema_rowid + 1, shadow_encoded->view(),
                                                BtreeInsertMode::kInsertOnly);
        !ins_shadow.has_value()) {
      return std::unexpected(std::move(ins_shadow.error()));
    }
  }
  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  if (auto reg_st = ctx.registrations->SetConnectedVirtualTable(vtab.table_name, vtab.module_name,
                                                                vtab.module_arguments, instance);
      !reg_st.has_value()) {
    return std::unexpected(std::move(reg_st.error()));
  }
  guard.armed = false;
  return instance;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<std::unique_ptr<PreparedVirtualTableMutation>> MaybePrepareVirtualTableMutation(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
    const SessionRegistrationSnapshot* registrations) {
  if (catalog == nullptr) {
    return std::unique_ptr<PreparedVirtualTableMutation>{};
  }
  const QualifiedName* target = nullptr;
  PreparedVirtualTableMutation::Kind kind = PreparedVirtualTableMutation::Kind::kInsert;
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    target = &ins->table;
    kind = PreparedVirtualTableMutation::Kind::kInsert;
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    target = &upd->table;
    kind = PreparedVirtualTableMutation::Kind::kUpdate;
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    target = &del->table;
    kind = PreparedVirtualTableMutation::Kind::kDelete;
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
    return std::unexpected(VtabError(ErrorCode::kGeneric, "no such module: " + cvtab.module_name));
  }
  if (!inst->supports_update()) {
    return std::unexpected(
        VtabError(ErrorCode::kReadOnly, "table " + cvtab.name + " may not be modified"));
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
      return std::unexpected(VtabError(ErrorCode::kGeneric,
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
        return std::unexpected(VtabError(ErrorCode::kGeneric,
                                         "table " + cvtab.name + " has no column named " + *cname));
      }
      if (std::ranges::contains(seen, mapped)) {
        return std::unexpected(VtabError(ErrorCode::kGeneric, "duplicate column name: " + *cname));
      }
      seen.push_back(mapped);
    }
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    if (!del->returning.empty()) {
      return std::unexpected(
          VtabError(ErrorCode::kGeneric, "RETURNING is not supported on virtual tables"));
    }
    if (schema.without_rowid) {
      return std::unexpected(VtabError(ErrorCode::kGeneric,
                                       "DELETE is not supported on WITHOUT ROWID virtual tables"));
    }
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    if (!upd->returning.empty()) {
      return std::unexpected(
          VtabError(ErrorCode::kGeneric, "RETURNING is not supported on virtual tables"));
    }
    if (schema.without_rowid) {
      return std::unexpected(VtabError(ErrorCode::kGeneric,
                                       "UPDATE is not supported on WITHOUT ROWID virtual tables"));
    }
    for (const UpdateAssignment& assign : upd->assignments) {
      auto cname = DequoteIdent(tree, assign.column);
      if (!cname.has_value()) {
        return std::unexpected(std::move(cname.error()));
      }
      if (!find_col_index(*cname).has_value() && !IsRowIdName(*cname)) {
        return std::unexpected(VtabError(ErrorCode::kGeneric, "no such column: " + *cname));
      }
    }
  }

  auto params = CollectParameters(tree);
  if (!params.has_value()) {
    return std::unexpected(std::move(params.error()));
  }
  auto prepared = std::make_unique<PreparedVirtualTableMutation>();
  prepared->kind = kind;
  prepared->table_name = cvtab.name;
  prepared->sql_text = std::string{tree.source().bytes()};
  prepared->required_catalog_version = catalog->version();
  prepared->parameter_names = std::move(*params);
  return prepared;
}

Result<VirtualTableMutationResult> ExecuteVirtualTableMutation(
    const PreparedVirtualTableMutation& mutation, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx) {
  if (ctx.catalog == nullptr || ctx.database == nullptr) {
    return std::unexpected(
        VtabError(ErrorCode::kInternal, "virtual table mutation context is incomplete"));
  }
  const VirtualTableRegistry* reg = ctx.registrations != nullptr
                                        ? ctx.registrations->virtual_table_registry()
                                        : &CoreVirtualTableRegistry();
  const auto vtab = reg->FindConnectedTable(mutation.table_name);
  if (vtab == nullptr) {
    return std::unexpected(
        VtabError(ErrorCode::kGeneric, "virtual table is not connected: " + mutation.table_name));
  }
  if (!vtab->supports_update()) {
    return std::unexpected(
        VtabError(ErrorCode::kReadOnly, "table " + mutation.table_name + " may not be modified"));
  }
  if (auto enlisted = EnlistVirtualTable(ctx.tx_state, vtab); !enlisted.has_value()) {
    return std::unexpected(std::move(enlisted.error()));
  }

  auto parsed = ParseOne(Utf8View{mutation.sql_text});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        VtabError(ErrorCode::kInternal, "failed to re-parse virtual table mutation"));
  }
  const SyntaxTree& tree = *parsed->tree;
  const VirtualTableSchema& schema = vtab->schema();
  const std::size_t col_count = schema.columns.size();

  const auto find_col_index = [&](std::string_view name) -> std::optional<std::size_t> {
    for (std::size_t i = 0U; i < col_count; ++i) {
      if (CatalogNamesEqual(schema.columns[i].name, name)) {
        return i;
      }
    }
    return std::nullopt;
  };

  VirtualTableMutationResult out{};

  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    std::vector<int> target_map;
    if (ins->columns.empty()) {
      for (std::size_t i = 0U; i < col_count; ++i) {
        if (!schema.columns[i].hidden) {
          target_map.push_back(static_cast<int>(i));
        }
      }
    } else {
      target_map.reserve(ins->columns.size());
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
          return std::unexpected(
              VtabError(ErrorCode::kGeneric,
                        "table " + mutation.table_name + " has no column named " + *cname));
        }
        if (std::ranges::contains(target_map, mapped)) {
          return std::unexpected(
              VtabError(ErrorCode::kGeneric, "duplicate column name: " + *cname));
        }
        target_map.push_back(mapped);
      }
    }

    const bool is_default_values = std::holds_alternative<InsertDefaultValuesSource>(ins->source);
    std::vector<std::vector<SqlValue>> source_rows;
    if (is_default_values) {
      source_rows.emplace_back();
    } else if (const auto* vals = std::get_if<InsertValuesSource>(&ins->source); vals != nullptr) {
      std::string query_sql;
      if (ins->with_clause.has_value()) {
        query_sql.append(SliceSpan(tree, ins->with_clause->span));
        query_sql.push_back(' ');
      }
      query_sql.append(SliceSpan(tree, vals->span));
      auto evaluated = RunInternalSelect(query_sql, parameters, ctx);
      if (!evaluated.has_value()) {
        return std::unexpected(std::move(evaluated.error()));
      }
      source_rows = std::move(*evaluated);
    } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins->source); sel != nullptr) {
      std::string query_sql;
      if (ins->with_clause.has_value()) {
        query_sql.append(SliceSpan(tree, ins->with_clause->span));
        query_sql.push_back(' ');
      }
      query_sql.append(SliceSpan(tree, tree.select_query(sel->query).span));
      auto evaluated = RunInternalSelect(query_sql, parameters, ctx);
      if (!evaluated.has_value()) {
        return std::unexpected(std::move(evaluated.error()));
      }
      source_rows = std::move(*evaluated);
    }

    const VirtualTableConflictAction conflict = MapConflictAction(ins->conflict);
    for (const auto& src_row : source_rows) {
      if (auto ok = CheckInterrupt(ctx.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      if (!is_default_values && src_row.size() != target_map.size()) {
        return std::unexpected(
            VtabError(ErrorCode::kGeneric, std::to_string(src_row.size()) + " values for " +
                                               std::to_string(target_map.size()) + " columns"));
      }
      VirtualTableUpdateRequest req;
      req.kind = VirtualTableUpdateRequest::Kind::kInsert;
      req.on_conflict = conflict;
      req.column_values.resize(col_count);
      if (!is_default_values) {
        for (std::size_t i = 0U; i < target_map.size(); ++i) {
          if (target_map[i] < 0) {
            auto rid = ExtractRowIdArg(src_row[i], true);
            if (!rid.has_value()) {
              return std::unexpected(std::move(rid.error()));
            }
            req.new_rowid = *rid;
          } else {
            req.column_values[static_cast<std::size_t>(target_map[i])] = src_row[i].Clone();
          }
        }
      }
      auto inserted_rowid = vtab->Update(req);
      if (!inserted_rowid.has_value()) {
        return std::unexpected(std::move(inserted_rowid.error()));
      }
      ++out.changes;
      out.last_insert_rowid = *inserted_rowid;
    }
    if (auto flushed = FlushShadowWriteOps(*vtab, ctx); !flushed.has_value()) {
      return std::unexpected(std::move(flushed.error()));
    }
    return out;
  }

  if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    std::string select_sql;
    if (del->with_clause.has_value()) {
      select_sql.append(SliceSpan(tree, del->with_clause->span));
      select_sql.push_back(' ');
    }
    select_sql.append("SELECT _rowid_ FROM ");
    select_sql.append(QuoteIdent(mutation.table_name));
    if (del->where.has_value()) {
      select_sql.append(" WHERE ");
      select_sql.append(SliceSpan(tree, tree.expression(*del->where).span));
    }
    auto rows = RunInternalSelect(select_sql, parameters, ctx);
    if (!rows.has_value()) {
      return std::unexpected(std::move(rows.error()));
    }
    for (const auto& row : *rows) {
      if (auto ok = CheckInterrupt(ctx.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      if (row.empty()) {
        continue;
      }
      auto rid = ExtractRowIdArg(row[0], false);
      if (!rid.has_value() || !rid->has_value()) {
        return std::unexpected(
            VtabError(ErrorCode::kGeneric, "DELETE on virtual table requires integer rowid"));
      }
      VirtualTableUpdateRequest req;
      req.kind = VirtualTableUpdateRequest::Kind::kDelete;
      req.old_rowid = *rid;
      auto res = vtab->Update(req);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      ++out.changes;
    }
    if (auto flushed = FlushShadowWriteOps(*vtab, ctx); !flushed.has_value()) {
      return std::unexpected(std::move(flushed.error()));
    }
    return out;
  }

  if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    std::vector<int> assign_targets;
    std::vector<std::string> assign_exprs;
    for (const UpdateAssignment& assign : upd->assignments) {
      auto cname = DequoteIdent(tree, assign.column);
      if (!cname.has_value()) {
        return std::unexpected(std::move(cname.error()));
      }
      if (const auto idx = find_col_index(*cname); idx.has_value()) {
        assign_targets.push_back(static_cast<int>(*idx));
      } else if (!schema.without_rowid && IsRowIdName(*cname)) {
        assign_targets.push_back(-1);
      } else {
        return std::unexpected(VtabError(ErrorCode::kGeneric, "no such column: " + *cname));
      }
      assign_exprs.emplace_back(SliceSpan(tree, tree.expression(assign.expression).span));
    }

    std::string select_sql;
    if (upd->with_clause.has_value()) {
      select_sql.append(SliceSpan(tree, upd->with_clause->span));
      select_sql.push_back(' ');
    }
    select_sql.append("SELECT _rowid_");
    for (std::size_t i = 0U; i < col_count; ++i) {
      select_sql.append(", ");
      select_sql.append(QuoteIdent(schema.columns[i].name));
    }
    for (const std::string& expr_sql : assign_exprs) {
      select_sql.append(", (");
      select_sql.append(expr_sql);
      select_sql.push_back(')');
    }
    select_sql.append(" FROM ");
    select_sql.append(QuoteIdent(mutation.table_name));
    if (upd->where.has_value()) {
      select_sql.append(" WHERE ");
      select_sql.append(SliceSpan(tree, tree.expression(*upd->where).span));
    }
    auto rows = RunInternalSelect(select_sql, parameters, ctx);
    if (!rows.has_value()) {
      return std::unexpected(std::move(rows.error()));
    }
    const VirtualTableConflictAction conflict = MapConflictAction(upd->conflict);
    for (const auto& row : *rows) {
      if (auto ok = CheckInterrupt(ctx.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      if (row.size() != 1U + col_count + assign_targets.size()) {
        return std::unexpected(
            VtabError(ErrorCode::kInternal, "unexpected UPDATE column projection width"));
      }
      auto old_rid = ExtractRowIdArg(row[0], false);
      if (!old_rid.has_value() || !old_rid->has_value()) {
        return std::unexpected(
            VtabError(ErrorCode::kGeneric, "UPDATE on virtual table requires integer rowid"));
      }
      VirtualTableUpdateRequest req;
      req.kind = VirtualTableUpdateRequest::Kind::kUpdate;
      req.old_rowid = *old_rid;
      req.new_rowid = *old_rid;
      req.on_conflict = conflict;
      req.column_values.reserve(col_count);
      for (std::size_t c = 0U; c < col_count; ++c) {
        req.column_values.push_back(row[1U + c].Clone());
      }
      for (std::size_t a = 0U; a < assign_targets.size(); ++a) {
        const SqlValue& new_val = row[1U + col_count + a];
        if (assign_targets[a] < 0) {
          auto new_rid = ExtractRowIdArg(new_val, false);
          if (!new_rid.has_value()) {
            return std::unexpected(std::move(new_rid.error()));
          }
          req.new_rowid = *new_rid;
        } else {
          req.column_values[static_cast<std::size_t>(assign_targets[a])] = new_val.Clone();
        }
      }
      auto res = vtab->Update(req);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      ++out.changes;
    }
    if (auto flushed = FlushShadowWriteOps(*vtab, ctx); !flushed.has_value()) {
      return std::unexpected(std::move(flushed.error()));
    }
    return out;
  }

  return std::unexpected(VtabError(ErrorCode::kInternal, "unsupported virtual table mutation"));
}

Status SyncVirtualTableTransaction(const VirtualTableTransactionState& tx) {
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr && !IsPendingDropped(tx, vtab.get())) {
      if (auto st = vtab->Sync(); !st.has_value()) {
        return st;
      }
    }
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
  for (const auto& [name, vtab] : tx.pending_dropped) {
    if (vtab != nullptr) {
      [[maybe_unused]] const Status destroyed = vtab->Destroy();
    }
    [[maybe_unused]] const Status removed = registrations.RemoveConnectedVirtualTable(name);
  }
  tx.touched.clear();
  tx.pending_created.clear();
  tx.pending_dropped.clear();
}

void RollbackVirtualTableTransaction(VirtualTableTransactionState& tx,
                                     SessionRegistrationTable& registrations) noexcept {
  for (const auto& vtab : tx.touched) {
    if (vtab != nullptr) {
      [[maybe_unused]] const Status ignored = vtab->Rollback();
    }
  }
  for (const auto& [name, vtab] : tx.pending_created) {
    if (vtab != nullptr) {
      [[maybe_unused]] const Status destroyed = vtab->Destroy();
    }
    [[maybe_unused]] const Status removed = registrations.RemoveConnectedVirtualTable(name);
  }
  tx.touched.clear();
  tx.pending_created.clear();
  tx.pending_dropped.clear();
}

}  // namespace modern_sqlite::session_detail
