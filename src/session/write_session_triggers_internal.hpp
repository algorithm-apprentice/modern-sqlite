#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers.hpp"

namespace modern_sqlite::session_detail::trigger_internal {

inline constexpr std::size_t kMaxTriggerDepth = 1000U;

[[nodiscard]] Error TriggerError(ErrorCode code, std::string message);
[[nodiscard]] std::string QuoteIdent(std::string_view name);
[[nodiscard]] std::string QualifiedTargetSql(const CatalogSnapshot& catalog, std::string_view name);
[[nodiscard]] std::string QualifiedTableSql(const CatalogSnapshot& catalog,
                                            const CatalogTable& table);
[[nodiscard]] inline std::string QualifiedViewSql(const CatalogSnapshot& catalog,
                                                  const CatalogView& view) {
  return QuoteIdent(view.scope == SchemaScope::Temp ? std::string_view{"temp"}
                                                    : catalog.schema_name()) +
         "." + QuoteIdent(view.name);
}
[[nodiscard]] std::string_view SliceSpan(const SyntaxTree& tree, SourceSpan span) noexcept;
[[nodiscard]] Result<std::string> DequoteIdent(const SyntaxTree& tree, SourceSpan span);
[[nodiscard]] bool IsRowIdAliasName(std::string_view name) noexcept;
[[nodiscard]] std::string_view ConflictPrefix(ConflictAction action) noexcept;
[[nodiscard]] std::optional<std::string> RowIdReferenceForTable(const CatalogTable& table);
[[nodiscard]] bool TableHasReplaceConstraint(const CatalogSnapshot& catalog, TableId table_id,
                                             const CatalogTable& table) noexcept;
[[nodiscard]] bool TableHasVirtualColumnIndex(const CatalogSnapshot& catalog, TableId table_id,
                                              const CatalogTable& table) noexcept;
[[nodiscard]] bool TableHasAnyTriggerFor(const CatalogSnapshot& catalog,
                                         std::string_view target_name, TriggerEvent event,
                                         bool check_instead_of,
                                         std::span<const std::string> updated_columns = {},
                                         SchemaScope target_scope = SchemaScope::Main);
[[nodiscard]] bool TableHasForeignKeyInvolvement(const CatalogSnapshot& catalog,
                                                 const CatalogTable& table) noexcept;
[[nodiscard]] bool TableHasMatchingTriggers(const CatalogSnapshot& catalog,
                                            std::string_view target_name, TriggerTiming timing,
                                            TriggerEvent event,
                                            std::span<const std::string> updated_columns = {},
                                            SchemaScope target_scope = SchemaScope::Main) noexcept;

[[nodiscard]] std::vector<TriggerId> CollectMatchingTriggersLifo(
    const CatalogSnapshot& catalog, std::string_view target_name, TriggerTiming timing,
    TriggerEvent event, std::span<const std::string> updated_columns = {},
    SchemaScope target_scope = SchemaScope::Main);

struct ResolvedDmlTarget {
  std::optional<SchemaScope> schema{};
  std::optional<std::uint16_t> database_index{};
  std::string name{};
};
struct RowKey {
  std::int64_t rowid = 0;
  std::vector<SqlValue> pk_values{};
  bool is_without_rowid = false;
};
[[nodiscard]] RowKey CloneRowKey(const RowKey& src);
[[nodiscard]] inline RowKey MakeRowIdKey(std::int64_t rowid) {
  return RowKey{.rowid = rowid, .is_without_rowid = false};
}
[[nodiscard]] inline RowKey MakePkRowKey(std::vector<SqlValue> pk_values) {
  return RowKey{.rowid = -1, .pk_values = std::move(pk_values), .is_without_rowid = true};
}
[[nodiscard]] std::string RewriteSpanWithIndexedParams(
    std::string_view full_sql, std::span<const TriggeredParameterOccurrence> occurrences,
    SourceSpan slice);
[[nodiscard]] std::optional<std::int64_t> LosslessRowIdValue(const SqlValue& value);
[[nodiscard]] std::vector<SqlValue> CloneValues(std::span<const SqlValue> values);
[[nodiscard]] TriggerRowValues CloneTriggerRow(const TriggerRowValues& src);
[[nodiscard]] Status CheckStrictRowTypes(const CatalogTable& table, std::vector<SqlValue>& vals,
                                         bool skip_generated = false);
void AppendDirtyGeneratedColumns(const CatalogSnapshot& catalog, const CatalogTable& table,
                                 std::vector<std::string>& updated_cols);

enum class UpsertTargetKind : std::uint8_t {
  CatchAll,
  RowId,
  Index,
};

struct TableUpdateTarget {
  std::optional<std::size_t> column{};
  bool is_rowid = false;
  bool ignored = false;
  bool auth_checked = false;
  bool from_subquery_tuple = false;
  std::size_t eval_slot = 0;
  SourceSpan expr_span{};
};

struct SubqueryTupleGroup {
  std::size_t target_begin = 0;
  std::size_t target_count = 0;
  std::string subquery_sql{};
  std::string raw_subquery_sql{};
  bool is_uncorrelated = false;
  std::optional<std::vector<SqlValue>> cached_values{};
};

struct PreparedUpsertClause {
  UpsertTargetKind target_kind = UpsertTargetKind::CatchAll;
  std::optional<IndexId> target_index{};
  bool is_do_update = false;
  std::vector<std::string> updated_cols{};
  std::vector<TableUpdateTarget> targets{};
  std::vector<SubqueryTupleGroup> subquery_tuples{};
  std::string eval_prefix{};
  std::string update_where_sql{};
};

struct PreparedReturning {
  std::string with_sql{};
  std::string select_list_sql{};
  std::string expanded_select_list_sql{};  // '*' expanded to table columns (for subquery fallback)
  bool has_subquery = false;
  std::vector<SqlValue> bound_parameters{};
};

struct UpsertConflictHit {
  RowKey conflict_key{};
  bool is_rowid_conflict = false;
  std::optional<IndexId> index_id{};
};

[[nodiscard]] Result<std::vector<ResultColumnMetadata>> ValidateUpsertAndReturningAtPrepare(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, std::optional<TableId> table_id,
    std::optional<ViewId> view_id, std::span<const TriggeredParameterOccurrence> param_occurrences,
    bool* schema_check, const SessionRegistrationSnapshot* registrations = nullptr);

[[nodiscard]] bool UpdateHasMultiColumnSubquery(const SyntaxTree& tree,
                                                const UpdateStatement& upd) noexcept;

[[nodiscard]] std::optional<SourceSpan> UnwrappedSubquerySpan(const SyntaxTree& tree,
                                                              ExpressionId expr_id) noexcept;

[[nodiscard]] std::string FormatIndexHintSql(const SyntaxTree& tree, const IndexHint& hint);

struct FormattedUpdateFrom {
  std::string from_sql{};
  bool target_is_last = false;
};

[[nodiscard]] FormattedUpdateFrom FormatUpdateJoinFromClause(
    std::string_view full_sql, const SyntaxTree& tree, const UpdateStatement& upd,
    std::string_view target_from_sql,
    std::span<const TriggeredParameterOccurrence> param_occurrences);

[[nodiscard]] std::string FormatSubqueryWithPrefix(
    std::string_view with_prefix_sql, const SyntaxTree& tree, ExpressionId expr_id,
    std::string_view full_sql, std::span<const TriggeredParameterOccurrence> param_occurrences);

struct ExpandedUpdateAssignments {
  std::vector<TableUpdateTarget> targets{};
  std::vector<SubqueryTupleGroup> subquery_tuples{};
  std::vector<std::string> updated_cols{};
  std::size_t scalar_eval_count = 0;
};

[[nodiscard]] Result<ExpandedUpdateAssignments> ExpandTableUpdateAssignments(
    std::string_view full_sql, const SyntaxTree& tree, const CatalogSnapshot& catalog,
    TableId table_id, std::span<const UpdateAssignment> assignments,
    std::string_view with_prefix_sql,
    std::span<const TriggeredParameterOccurrence> param_occurrences);

[[nodiscard]] Status ValidateComplexUpdateAtPrepare(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, TableId table_id,
    std::span<const TriggeredParameterOccurrence> param_occurrences, bool* schema_check,
    const SessionRegistrationSnapshot* registrations = nullptr);

[[nodiscard]] Status ValidateViewDmlAtPrepare(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, ViewId view_id,
    std::span<const TriggeredParameterOccurrence> param_occurrences, bool* schema_check,
    const SessionRegistrationSnapshot* registrations = nullptr);

struct FromSourceColumnSchema {
  std::string schema_name{};
  std::string qualifier{};
  std::string base_table_name{};
  bool has_rowid = false;
  bool duplicate_columns_ambiguous = false;
  std::optional<std::size_t> rowid_alias{};
  std::optional<std::size_t> rowid_result_index{};
  std::vector<std::string> column_names{};
  std::vector<TypeAffinity> column_affinities{};
  std::vector<std::string> column_collations{};
  std::vector<bool> merged_using_hidden{};
  std::vector<std::optional<std::size_t>> value_result_indices{};
  std::vector<std::optional<std::size_t>> unqualified_result_indices{};
};

struct IgnoredOuterColumn {
  std::string schema_name{};
  std::string table_name{};
  std::string column_name{};
};

[[nodiscard]] Status ValidateBoundSelectHasNoAggOrWindow(const BoundSelect& bound_select,
                                                         std::string_view context_label,
                                                         bool allow_from_subquery_window = false);

struct ProbedUpdateFromCapture {
  std::vector<FromSourceColumnSchema> schemas{};
  bool use_wildcard = true;
  std::string extra_capture_sql{};
};

struct CapturedFromRow {
  std::string schema_name{};
  std::string qualifier{};
  std::string base_table_name{};
  TriggerRowValues row{};
};

[[nodiscard]] Result<ProbedUpdateFromCapture> ProbeUpdateFromColumnSchema(
    std::string_view find_sql, bool target_is_last, const CatalogSnapshotPtr& catalog,
    std::size_t star_result_offset, const SessionRegistrationSnapshot* registrations = nullptr,
    const TriggerBindContext* outer_ctx = nullptr);

[[nodiscard]] std::vector<CapturedFromRow> BuildFromTriggerRows(
    std::span<const FromSourceColumnSchema> schemas, std::span<const SqlValue> result_row);

[[nodiscard]] Status ValidateSubqueryTupleGroupsForRow(
    const CatalogSnapshotPtr& catalog, const TriggerRowValues& dummy_target,
    std::string_view target_schema, std::string_view target_qualifier,
    std::span<SubqueryTupleGroup> groups, std::span<const FromSourceColumnSchema> from_schemas,
    bool* schema_check, const SessionRegistrationSnapshot* registrations = nullptr,
    const TriggerBindContext* outer_ctx = nullptr);

[[nodiscard]] Status ValidateSubqueryTupleGroups(
    const CatalogSnapshotPtr& catalog, const CatalogTable& table, std::string_view target_qualifier,
    std::span<SubqueryTupleGroup> groups, std::span<const FromSourceColumnSchema> from_schemas,
    bool* schema_check, const SessionRegistrationSnapshot* registrations = nullptr,
    const TriggerBindContext* outer_ctx = nullptr);

[[nodiscard]] Result<std::vector<IgnoredOuterColumn>> CollectIgnoredOuterSubqueryColumns(
    const SessionAuthorizerState* authorizer, const CatalogSnapshotPtr& catalog,
    std::string_view with_sql, const FormattedUpdateFrom& join_from,
    std::span<const SubqueryTupleGroup> groups, const char* trigger_or_view,
    const SessionRegistrationSnapshot* registrations = nullptr,
    const TriggerBindContext* outer_ctx = nullptr);

void ApplyIgnoredColumnsMask(TriggerRowValues& row, std::string_view schema_name,
                             std::string_view table_name,
                             std::span<const IgnoredOuterColumn> ignored_cols);

[[nodiscard]] Result<PreparedReturning> BuildPreparedReturning(
    std::string_view full_sql, const SyntaxTree& tree, const std::optional<WithClause>& with_clause,
    std::span<const ResultColumn> returning, std::span<const std::string> target_columns,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters);

[[nodiscard]] Result<std::vector<PreparedUpsertClause>> BuildPreparedUpsertClauses(
    std::string_view full_sql, const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
    TableId table_id, const InsertStatement& ins,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    const TriggerBindContext* outer_trigger_ctx = nullptr);

struct SubQueryResult {
  std::vector<std::vector<SqlValue>> rows{};
  std::vector<std::string> column_names{};
};

[[nodiscard]] Result<SubQueryResult> RunReadOnlyQuery(
    const CatalogSnapshotPtr& catalog, std::uint64_t catalog_generation, BtreeDatabase& database,
    const TemporaryStorageFactory* temporary_storage, const std::atomic<bool>* interrupted,
    std::string_view sql, std::span<const SqlValue> params,
    const SessionRegistrationSnapshot* registrations = nullptr,
    std::span<const VmAttachedDatabase> extra_databases = {});

struct SubDmlResult {
  std::uint64_t changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
};

struct MaterializedInsertSource {
  std::vector<std::vector<SqlValue>> rows{};
  std::size_t column_count = 0;
};

enum class TriggerOutcome : std::uint8_t {
  Continue,
  IgnoreRow,
};

// Explicit heap-allocated continuation frames eliminate C++ recursion even at depth 1,000.
struct FireTriggersFrame {
  std::vector<TriggerId> matched{};
  std::size_t trig_index = 0;
  std::size_t stmt_index = 0;
  bool trig_active = false;
  std::optional<TriggerRowValues> old_row{};
  std::optional<TriggerRowValues> new_row{};
  ConflictAction outer_conflict = ConflictAction::Default;
};

struct DeleteRowIdFrame {
  enum class Phase : std::uint8_t { Start, AfterBefore, AfterFkActions, AfterAfter };
  TableId table_id{};
  RowKey key{};
  ConflictAction outer_conflict = ConflictAction::Default;
  bool is_top_level = false;
  bool fire_delete_triggers = true;
  bool suppress_update_hook = false;
  std::optional<PreparedReturning> returning{};
  Phase phase = Phase::Start;
  std::optional<TriggerRowValues> old_row{};
};

struct TableInsertTargetSlot {
  std::optional<std::size_t> column{};
  bool is_rowid = false;
  bool effective = true;
};

struct TableInsertFrame {
  enum class Phase : std::uint8_t {
    NextRow,
    AfterBefore,
    ReplacingConflicts,
    AfterAfter,
  };
  TableId table_id{};
  ConflictAction effective_conflict = ConflictAction::Default;
  bool is_top_level = false;
  bool single_row_top_level = false;
  std::optional<std::string> table_alias{};
  std::string with_sql{};
  std::vector<PreparedUpsertClause> upserts{};
  std::optional<PreparedReturning> returning{};
  std::vector<SqlValue> bound_parameters{};
  std::optional<TriggerRowValues> outer_old_row{};
  std::optional<TriggerRowValues> outer_new_row{};
  ConflictAction outer_conflict_override = ConflictAction::Default;
  bool has_outer_trigger_ctx = false;
  std::optional<std::string> trigger_or_view{};
  std::vector<TableInsertTargetSlot> slots{};
  std::vector<std::vector<SqlValue>> source_rows{};
  std::size_t row_index = 0;
  Phase phase = Phase::NextRow;
  // Per-row state:
  std::vector<SqlValue> new_vals{};
  std::optional<SqlValue> explicit_rowid_val{};
  std::optional<std::int64_t> explicit_rowid_int{};
  std::vector<RowKey> conflict_keys{};
  std::size_t conflict_index = 0;
};

struct TableUpdateFrame {
  enum class Phase : std::uint8_t {
    NextRow,
    AfterBefore,
    ReplacingConflicts,
    AfterFkActions,
    AfterAfter,
  };
  TableId table_id{};
  ConflictAction effective_conflict = ConflictAction::Default;
  bool is_top_level = false;
  std::vector<std::string> updated_cols{};
  std::vector<TableUpdateTarget> targets{};
  std::vector<SubqueryTupleGroup> subquery_tuples{};
  std::vector<RowKey> matched_keys{};
  bool has_precomputed_rhs = false;
  std::vector<std::vector<SqlValue>> precomputed_rhs_rows{};
  std::string eval_prefix{};  // "WITH ... SELECT <exprs> FROM <tbl> [AS a] WHERE [<rid> = | ]"
  std::string alias_name{};
  std::vector<IgnoredOuterColumn> ignored_outer_cols{};
  std::vector<SqlValue> bound_parameters{};
  std::optional<PreparedReturning> returning{};
  std::optional<TriggerRowValues> outer_old_row{};
  std::optional<TriggerRowValues> outer_new_row{};
  std::optional<TriggerRowValues> outer_excluded_row{};
  ConflictAction outer_conflict_override = ConflictAction::Default;
  bool has_outer_trigger_ctx = false;
  std::optional<std::string> trigger_or_view{};
  std::size_t row_index = 0;
  Phase phase = Phase::NextRow;
  bool ran_before_triggers = false;
  bool deleted_conflicts = false;
  // Per-row state:
  RowKey old_key{};
  RowKey new_key{};
  std::vector<SqlValue> cached_old_vals{};
  std::optional<TriggerRowValues> old_row{};
  std::optional<TriggerRowValues> after_new_row{};
  std::vector<SqlValue> new_vals{};
  std::optional<SqlValue> explicit_new_rowid_val{};
  std::vector<RowKey> conflict_keys{};
  std::size_t conflict_index = 0;
};

struct TableDeleteFrame {
  TableId table_id{};
  bool is_top_level = false;
  std::optional<PreparedReturning> returning{};
  std::vector<RowKey> matched_keys{};
  std::size_t row_index = 0;
};

struct ViewDmlFrame {
  std::string view_name{};
  SchemaScope view_scope = SchemaScope::Main;
  TriggerEvent event = TriggerEvent::Insert;
  ConflictAction effective_conflict = ConflictAction::Default;
  std::vector<std::string> updated_cols{};
  std::vector<std::string> view_columns{};
  std::optional<PreparedReturning> returning{};
  std::vector<std::optional<TriggerRowValues>> old_rows{};
  std::vector<std::optional<TriggerRowValues>> new_rows{};
  std::size_t row_index = 0;
  bool waiting_after_instead_of = false;
};

struct FkActionsFrame {
  TableId parent_table_id{};
  TriggerEvent event = TriggerEvent::Delete;
  std::optional<TriggerRowValues> old_row{};
  std::optional<TriggerRowValues> new_row{};
  std::vector<std::string> updated_cols{};
  std::size_t child_table_index = 0;
  std::size_t fk_index = 0;
  bool depth_entered = false;
};

using ExecFrame = std::variant<FireTriggersFrame, DeleteRowIdFrame, TableInsertFrame,
                               TableUpdateFrame, TableDeleteFrame, ViewDmlFrame, FkActionsFrame>;

class TriggerExecutor final {
 public:
  explicit TriggerExecutor(const TriggeredExecutionContext& context) noexcept : ctx_(context) {}

  [[nodiscard]] std::expected<TriggeredExecutionOutcome, TriggeredExecutionFailure> RunTopLevel(
      const TriggeredMutation& mutation, std::span<const SqlValue> bound_parameters);

 private:
  [[nodiscard]] TriggeredExecutionFailure MakeFailure(
      Error err, VmFailureAction action = VmFailureAction::Abort,
      std::optional<std::uint64_t> override_changes = std::nullopt,
      std::optional<std::int64_t> override_lid = std::nullopt) const;

  [[nodiscard]] TriggerRowValues MakeTableTriggerRow(const CatalogTable& table,
                                                     std::vector<SqlValue> values,
                                                     std::int64_t rowid) const;

  [[nodiscard]] TriggerRowValues MakeViewTriggerRow(std::span<const std::string> col_names,
                                                    std::vector<SqlValue> values) const;

  [[nodiscard]] std::expected<SubQueryResult, TriggeredExecutionFailure> ExecuteSubSelect(
      std::string_view sql, std::span<const SqlValue> params,
      const TriggerBindContext* trigger_bind_ctx, bool check_authorizer = false,
      const AuthorizeSelectOptions& auth_opts = {}, bool allow_reverse = true,
      std::size_t synthetic_parameter_count = 0U);

  [[nodiscard]] std::expected<SubDmlResult, TriggeredExecutionFailure> ExecuteFastPathDml(
      SyntaxTree tree, std::span<const SqlValue> params,
      const TriggerBindContext* trigger_bind_ctx = nullptr, bool is_top_level = false,
      bool check_authorizer = true, const char* trigger_or_view = nullptr);

  [[nodiscard]] std::expected<SubDmlResult, TriggeredExecutionFailure> ExecuteFastPathSql(
      std::string_view sql, std::span<const SqlValue> params,
      const TriggerBindContext* trigger_bind_ctx = nullptr, bool is_top_level = false,
      bool check_authorizer = true, const char* trigger_or_view = nullptr);

  [[nodiscard]] std::expected<std::vector<SqlValue>, TriggeredExecutionFailure> DecodeTablePayload(
      const CatalogTable& table, std::int64_t rowid, ByteView payload);

  [[nodiscard]] BtreeDatabase* DatabaseFor(std::uint16_t database_index) const noexcept;
  [[nodiscard]] TransactionWriter* WriterFor(std::uint16_t database_index) const noexcept;
  [[nodiscard]] RecordCodecOptions RecordOptionsFor(std::uint16_t database_index) const noexcept;

  [[nodiscard]] std::expected<std::optional<std::vector<SqlValue>>, TriggeredExecutionFailure>
  ReadTableRowByRowId(const CatalogTable& table, std::int64_t rowid);

  [[nodiscard]] std::expected<std::optional<std::vector<SqlValue>>, TriggeredExecutionFailure>
  ReadTableRowByKey(TableId table_id, const CatalogTable& table, const RowKey& key);

  [[nodiscard]] std::expected<std::uint64_t, TriggeredExecutionFailure> DeleteRowByRowIdDirect(
      TableId table_id, const CatalogTable& table, std::int64_t rowid,
      bool suppress_update_hook = false);

  [[nodiscard]] std::expected<std::uint64_t, TriggeredExecutionFailure> DeleteRowByKeyDirect(
      TableId table_id, const CatalogTable& table, const RowKey& key,
      bool suppress_update_hook = false);

  [[nodiscard]] std::expected<std::uint64_t, TriggeredExecutionFailure> InsertWithoutRowIdRow(
      TableId table_id, const CatalogTable& table, ConflictAction effective_conflict,
      std::vector<SqlValue>& vals, bool is_top_level);

  [[nodiscard]] std::expected<std::uint64_t, TriggeredExecutionFailure> UpdateWithoutRowIdRow(
      TableId table_id, const CatalogTable& table, ConflictAction effective_conflict,
      const RowKey& old_key, const std::vector<SqlValue>& old_vals, std::vector<SqlValue>& new_vals,
      RowKey& out_new_key, bool is_top_level);

  [[nodiscard]] std::expected<SqlValue, TriggeredExecutionFailure> EvaluateColumnDefault(
      const CatalogColumn& col);

  [[nodiscard]] std::expected<SqlValue, TriggeredExecutionFailure> EvaluateSchemaExprOnCandidate(
      const CatalogTable& table, const SchemaExpression& expr_ref,
      std::span<const SqlValue> candidate_values, std::int64_t candidate_rowid);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> ComputeGeneratedColumnsForRow(
      const CatalogTable& table, std::vector<SqlValue>& vals, std::int64_t rowid);

  [[nodiscard]] std::expected<std::vector<RowKey>, TriggeredExecutionFailure>
  ComputeReplaceConflictKeys(TableId table_id, const CatalogTable& table,
                             ConflictAction effective_conflict,
                             std::span<const SqlValue> raw_candidate_values,
                             std::optional<std::int64_t> candidate_rowid,
                             const RowKey* excluded_key);

  [[nodiscard]] std::expected<MaterializedInsertSource, TriggeredExecutionFailure>
  MaterializeInsertSourceRows(std::string_view full_sql, const SyntaxTree& tree,
                              const InsertStatement& ins,
                              std::span<const TriggeredParameterOccurrence> param_occurrences,
                              std::span<const SqlValue> bound_parameters,
                              const TriggerBindContext* trigger_bind_ctx);

  [[nodiscard]] std::expected<std::vector<std::string>, TriggeredExecutionFailure> ProbeViewColumns(
      const CatalogView& view);

  [[nodiscard]] std::expected<ResolvedDmlTarget, TriggeredExecutionFailure> ResolveTargetName(
      const SyntaxTree& tree, const QualifiedName& qname, bool inside_trigger) const;

  struct DmlFrameSource {
    std::string_view full_sql{};
    std::string_view stmt_sql{};
    const SyntaxTree* tree = nullptr;
    const TriggerBodyStatement* body_stmt_override = nullptr;
  };

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PushDmlFrame(
      const DmlFrameSource& source, std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
      bool is_top_level, const char* trigger_or_view = nullptr,
      bool allow_qualified_target = false);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PrepareTableInsertFrame(
      std::string_view full_sql, const SyntaxTree& tree, const InsertStatement& ins,
      TableId table_id, ConflictAction effective_conflict,
      std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
      bool is_top_level, const char* trigger_or_view = nullptr);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PrepareTableUpdateFrame(
      std::string_view full_sql, const SyntaxTree& tree, const UpdateStatement& upd,
      TableId table_id, ConflictAction effective_conflict,
      std::span<const std::string> updated_cols,
      std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
      bool is_top_level, const char* trigger_or_view = nullptr);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PrepareTableDeleteFrame(
      std::string_view full_sql, const SyntaxTree& tree, const DeleteStatement& del,
      TableId table_id, std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
      bool is_top_level);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PrepareViewInsertFrame(
      std::string_view full_sql, const SyntaxTree& tree, const InsertStatement& ins, ViewId view_id,
      ConflictAction effective_conflict,
      std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PrepareViewUpdateFrame(
      std::string_view full_sql, const SyntaxTree& tree, const UpdateStatement& upd, ViewId view_id,
      ConflictAction effective_conflict, std::span<const std::string> updated_cols,
      std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> PrepareViewDeleteFrame(
      std::string_view full_sql, const SyntaxTree& tree, const DeleteStatement& del, ViewId view_id,
      std::span<const TriggeredParameterOccurrence> param_occurrences,
      std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx);

  void PushFireTriggers(std::string_view target_name, TriggerTiming timing, TriggerEvent event,
                        std::optional<TriggerRowValues> old_row,
                        std::optional<TriggerRowValues> new_row, ConflictAction outer_conflict,
                        std::span<const std::string> updated_columns = {},
                        SchemaScope target_scope = SchemaScope::Main);

  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> RunFrameLoop();
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepFireTriggers(
      FireTriggersFrame& f);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepDeleteRowId(DeleteRowIdFrame& f);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepTableInsert(TableInsertFrame& f);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepTableUpdate(TableUpdateFrame& f);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepTableDelete(TableDeleteFrame& f);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepViewDml(ViewDmlFrame& f);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> StepFkActions(FkActionsFrame& f);

  [[nodiscard]] bool IsFkCounterZero(bool is_deferred) const noexcept;
  void AdjustFkCounter(bool is_deferred, std::int64_t delta) noexcept;
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> ValidateForeignKeysForDml(
      TableId table_id, TriggerEvent event, std::span<const std::string> updated_cols,
      bool is_single_row_top_level_insert);
  [[nodiscard]] std::expected<void, TriggeredExecutionFailure> CheckForeignKeysForRow(
      TableId table_id, const CatalogTable& table, const std::vector<SqlValue>* old_vals,
      const RowKey* old_key, const std::vector<SqlValue>* new_vals, const RowKey* new_key,
      std::span<const std::string> updated_cols, bool skip_immediate_parent_check = false);
  void PushFkActions(TableId parent_table_id, TriggerEvent event, TriggerRowValues old_row,
                     std::optional<TriggerRowValues> new_row,
                     std::span<const std::string> updated_cols);

  [[nodiscard]] std::expected<std::optional<UpsertConflictHit>, TriggeredExecutionFailure>
  FindFirstUpsertConflict(TableId table_id, const CatalogTable& table,
                          ConflictAction effective_conflict,
                          std::span<const PreparedUpsertClause> upserts,
                          std::vector<SqlValue>& candidate_values,
                          std::optional<std::int64_t>& candidate_rowid);
  [[nodiscard]] std::expected<std::vector<SqlValue>, TriggeredExecutionFailure>
  EvaluateReturningForTableRow(const CatalogTable& table, const PreparedReturning& returning,
                               std::int64_t rowid, std::span<const SqlValue> row_vals);
  [[nodiscard]] std::expected<std::vector<SqlValue>, TriggeredExecutionFailure>
  EvaluateReturningForViewRow(std::string_view view_name, std::span<const std::string> view_cols,
                              const PreparedReturning& returning,
                              std::span<const SqlValue> row_vals);
  [[nodiscard]] TriggerRowValues MakeExcludedTriggerRow(const CatalogTable& table,
                                                        std::span<const SqlValue> values,
                                                        std::int64_t rowid) const;

  const TriggeredExecutionContext& ctx_;
  std::vector<std::unique_ptr<ExecFrame>> frames_{};
  std::vector<TriggerId> active_triggers_{};
  std::size_t depth_ = 0;
  TriggerOutcome last_outcome_ = TriggerOutcome::Continue;
  bool pending_ignore_in_body_ = false;
  bool suppress_direct_update_hook_ = false;
  std::uint64_t top_level_changes_ = 0;
  std::optional<std::int64_t> top_level_last_insert_rowid_{};
  std::int64_t immediate_fk_violations_ = 0;
  std::int64_t delta_deferred_fk_ = 0;
  std::int64_t delta_deferred_imm_fk_ = 0;
  std::vector<std::vector<SqlValue>> returning_rows_{};
  bool executed_nested_dml_ = false;
};

[[nodiscard]] inline std::optional<SchemaScope> TableTriggerScope(
    const CatalogTable& table) noexcept {
  if (table.database_index == kMainDatabaseIndex) {
    return SchemaScope::Main;
  }
  if (table.database_index == kTempDatabaseIndex) {
    return SchemaScope::Temp;
  }
  return std::nullopt;
}

}  // namespace modern_sqlite::session_detail::trigger_internal

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_INTERNAL_HPP_
