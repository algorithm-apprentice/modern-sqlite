#ifndef MODERN_SQLITE_SRC_BINDER_BINDER_TYPES_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BINDER_BINDER_TYPES_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <forward_list>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "../catalog/default_expression.hpp"
#include "../runtime/sql_value_access.hpp"
#include "../runtime/sqlite_float.hpp"
#include "../syntax/literal_expression.hpp"
#include "../syntax/token_text.hpp"
#include "constant_expression.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/base/small_vector.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace binder_detail {

inline constexpr std::size_t kNoValuesTypeInfoWork = std::numeric_limits<std::size_t>::max();

struct ValuesTypeInfoRange {
  std::size_t first = kNoValuesTypeInfoWork;
  std::size_t last = kNoValuesTypeInfoWork;
};

enum class ValuesTypeInfoClause : std::uint8_t {
  Result,
  Where,
  On,
  Group,
  Having,
  Order,
  Limit,
  Count,
};

struct ValuesTypeInfoWork {
  std::size_t construction = 0;
  std::size_t chunk = 0;
  std::size_t next = kNoValuesTypeInfoWork;
};

struct ValuesTypeInfoScope {
  std::array<ValuesTypeInfoRange, static_cast<std::size_t>(ValuesTypeInfoClause::Count)> clauses{};
  ValuesTypeInfoRange completed_cores{};
  ValuesTypeInfoClause clause = ValuesTypeInfoClause::Result;
};

struct ResultDefinition {
  std::optional<ExpressionId> syntax{};
  std::vector<ExpressionId> additional_syntax{};
  bool has_subqueries = false;
  bool value_checked = false;
  bool has_native_name = false;
  ValuesTypeInfoRange values_type_info{};
};

struct BindFailure {};
static_assert(sizeof(BindFailure) == 1U);
static_assert(std::is_trivially_copyable_v<BindFailure>);
static_assert(std::is_trivially_destructible_v<BindFailure>);

struct BindErrorSlot {
  std::optional<BindError> error{};
};

struct OwnedBindErrorSlot {
  mutable BindErrorSlot owned_error_slot_{};
};

template <typename T>
using BindExpected = std::expected<T, BindFailure>;

struct ExpressionProperties {
  TypeAffinity affinity = TypeAffinity::None;
  bool has_subquery_flag : 1 = false;
  bool has_function_flag : 1 = false;
  std::optional<BoundOnOrigin> on_origin{};
  std::optional<BoundCollationId> collation;
  bool explicit_collation = false;
  BoundTruthHint truth_hint = BoundTruthHint::None;
  bool contains_aggregate = false;
  bool references_aggregate = false;
  bool contains_window = false;
};

enum class ExpressionFlagSource : std::uint8_t {
  Syntax,
  ExplicitProperties,
};

struct ConstructionProperties {
  bool has_subquery_flag = false;
  bool has_function_flag = false;
  std::optional<BoundOnOrigin> on_origin{};
};

struct ParameterOccurrence {
  ExpressionId expression;
  SourceSpan span;
};

enum class AggregatePermission : std::uint8_t {
  Prohibited,
  Allowed,
  Grouping,
  OuterOnly,
  DiscardedLocalOrder,
};

enum class BindingPurpose : std::uint8_t {
  Executable,
  ComparisonNames,
  OrdinaryNames,
};

enum class WindowPermission : std::uint8_t {
  Prohibited,
  Allowed,
};

struct BindScope {
  bool source_columns = true;
  bool result_aliases = false;
  bool outer_names = true;
  AggregatePermission aggregates = AggregatePermission::Prohibited;
  WindowPermission windows = WindowPermission::Prohibited;
  bool requires_value = true;
  bool requires_scalar_width = true;
  std::optional<BoundOnOrigin> on_origin{};
  BindingPurpose purpose = BindingPurpose::Executable;
};

struct ComparisonNameState {
  bool failed = false;
  bool encountered_query = false;
  bool encountered_exists = false;
  bool encountered_aggregate = false;
};

struct OrdinaryNameState {
  std::optional<BindError> error;
  bool aborted = false;
};

struct RestoreOrdinaryNames {
  OrdinaryNameState*& current;
  OrdinaryNameState* previous;
  ~RestoreOrdinaryNames() { current = previous; }
};

struct AliasAggregatePermissions {
  AggregatePermission definition = AggregatePermission::Prohibited;
  AggregatePermission consumer = AggregatePermission::Prohibited;
};

struct CteRef {
  std::uint32_t scope_id = 0;
  std::uint32_t entry_index = 0;

  constexpr bool operator==(const CteRef&) const noexcept = default;
};

struct ActiveCteEntry {
  std::string name;
  std::vector<std::string> explicit_columns;
  SelectQueryId query;
  SourceSpan span;
  std::size_t scope_id = 0;
  std::size_t recursive_arm_count = 0;
  bool has_multi_recursive_ref_arm = false;
  CteMaterialization materialization = CteMaterialization::Default;
  std::uint32_t cte_group_id = 0U;
};

struct ActiveCteScope {
  std::optional<std::size_t> parent{};
  compiler_detail::SmallVector<ActiveCteEntry, 2U> entries{};
};

struct RecursiveWorkingTableState {
  CteRef cte{};
  std::vector<std::string> column_names{};
  std::vector<TypeAffinity> column_affinities{};
  std::vector<std::optional<std::string_view>> column_declared_types{};
  std::vector<std::string> column_collations{};
  bool direct_from_allowed = false;
  std::size_t bound_reference_count = 0;
};

struct PreparedQueryCteState {
  std::optional<std::size_t> previous_cte_scope{};
  std::optional<std::size_t> previous_recursive_table{};
  std::optional<CteRef> cte{};
  bool pushed_expanding = false;
  std::size_t recursive_arms_remaining = 0;
  bool recursive_table_pushed = false;
};

struct CteBinderState {
  compiler_detail::SmallVector<ActiveCteScope, 1U> scopes;
  compiler_detail::SmallVector<SelectQueryId, 4U> expanding;
  compiler_detail::SmallVector<PreparedQueryCteState, 2U> prep_stack;
  std::vector<RecursiveWorkingTableState> recursive_tables;
};

enum class ParenthesizedColumnVisibility : std::uint8_t {
  Both = 0,
  UnqualifiedOnly = 1,
  QualifiedOnly = 2,
};

struct SourceStateParenthesizedColumns {
  std::vector<std::string> qualifiers{};
  std::vector<std::string> schemas{};
  std::vector<ParenthesizedColumnVisibility> visibility{};
};

struct TableSourceColdMetadata {
  std::optional<VirtualTableId> virtual_table{};
  bool virtual_eponymous = false;
  bool virtual_without_rowid = false;
  std::string virtual_module_name{};
  std::vector<VirtualTableColumnSpec> virtual_columns{};
  OptionalBox<SourceStateParenthesizedColumns> paren_columns{};
};

struct TableSourceDefinition {
  BoundSourceKind kind;
  CompactOptionalCatalogId<TableId> table{};
  CompactOptionalCatalogId<SelectQueryId> subquery{};
  std::optional<CteRef> cte{};
  CompactOptionalCatalogId<ViewId> view{};
  BoundSubqueryRewritePolicy subquery_rewrite_policy = BoundSubqueryRewritePolicy::Default;
  std::uint32_t cte_group_id = 0U;
  std::optional<std::uint16_t> schema_table_db_index{};
  std::string_view name;
  OptionalStringView alias{};
  std::vector<std::string> subquery_columns{};
  OptionalBox<TableSourceColdMetadata> cold{};

  [[nodiscard]] std::optional<VirtualTableId> virtual_table() const noexcept {
    return cold.has_value() ? cold->virtual_table : std::nullopt;
  }
  [[nodiscard]] bool virtual_eponymous() const noexcept {
    return cold.has_value() && cold->virtual_eponymous;
  }
  [[nodiscard]] bool virtual_without_rowid() const noexcept {
    return cold.has_value() && cold->virtual_without_rowid;
  }
  [[nodiscard]] std::string_view virtual_module_name() const noexcept {
    return cold.has_value() ? std::string_view{cold->virtual_module_name} : std::string_view{};
  }
  [[nodiscard]] std::span<const VirtualTableColumnSpec> virtual_columns() const noexcept {
    return cold.has_value() ? std::span<const VirtualTableColumnSpec>{cold->virtual_columns}
                            : std::span<const VirtualTableColumnSpec>{};
  }
  [[nodiscard]] std::span<const std::string> subquery_column_qualifiers() const noexcept {
    return (cold.has_value() && cold->paren_columns.has_value())
               ? std::span<const std::string>{cold->paren_columns->qualifiers}
               : std::span<const std::string>{};
  }
  [[nodiscard]] std::span<const std::string> subquery_column_schemas() const noexcept {
    return (cold.has_value() && cold->paren_columns.has_value())
               ? std::span<const std::string>{cold->paren_columns->schemas}
               : std::span<const std::string>{};
  }
  [[nodiscard]] std::span<const ParenthesizedColumnVisibility> subquery_column_visibility()
      const noexcept {
    return (cold.has_value() && cold->paren_columns.has_value())
               ? std::span<const ParenthesizedColumnVisibility>{cold->paren_columns->visibility}
               : std::span<const ParenthesizedColumnVisibility>{};
  }
};

struct SourceState {
  BoundSourceId id{0};
  std::string_view name;
  std::optional<std::string_view> alias;
  std::string_view effective_qualifier{};
  std::optional<TableId> table;
  std::optional<ViewId> view{};
  bool schema_table = false;
  bool subquery = false;
  bool virtual_table = false;
  bool virtual_without_rowid = false;
  bool upsert_excluded = false;
  std::size_t source_column_begin = 0;
  std::size_t source_column_count = 0;
  OptionalBox<SourceStateParenthesizedColumns> paren_columns{};

  [[nodiscard]] std::span<const std::string> column_qualifiers() const noexcept {
    return paren_columns.has_value() ? std::span<const std::string>{paren_columns->qualifiers}
                                     : std::span<const std::string>{};
  }
  [[nodiscard]] std::span<const std::string> column_schemas() const noexcept {
    return paren_columns.has_value() ? std::span<const std::string>{paren_columns->schemas}
                                     : std::span<const std::string>{};
  }
  [[nodiscard]] std::span<const ParenthesizedColumnVisibility> column_visibility() const noexcept {
    return paren_columns.has_value()
               ? std::span<const ParenthesizedColumnVisibility>{paren_columns->visibility}
               : std::span<const ParenthesizedColumnVisibility>{};
  }
};

using SourceStateList = std::vector<SourceState>;
using ResultDefinitionList = std::vector<ResultDefinition>;

struct SourceBindingScope {
  SourceStateList states;
  std::vector<BoundTableSource> table_sources;
  std::size_t column_begin = 0;
  std::size_t column_count = 0;
  std::size_t condition_height = 0;
  bool has_paren_columns = false;
  bool has_merged_columns = false;
  bool has_duplicate_qualifiers = false;
  bool has_special_sources = false;

  [[nodiscard]] bool IsSimpleUniqueQualifiers() const noexcept {
    return !has_paren_columns && !has_merged_columns && !has_duplicate_qualifiers &&
           !has_special_sources;
  }

  void ResetFlags() noexcept {
    has_paren_columns = false;
    has_merged_columns = false;
    has_duplicate_qualifiers = false;
    has_special_sources = false;
  }
};

struct NonCatalogColumnMeta {
  BoundSourceColumnId column{0};
  OptionalStringView declared_type{};
  OptionalStringView origin_database{};
  OptionalStringView origin_table{};
  OptionalStringView origin_column{};
};

struct ResolvedSourceColumnMetadata {
  OptionalStringView declared_type{};
  OptionalStringView origin_database{};
  OptionalStringView origin_table{};
  OptionalStringView origin_column{};
};

struct SourceQualification {
  std::optional<std::string_view> schema{};
  std::string_view name;
  bool subquery_only = false;
};

enum class AggregateOccurrencePhase : std::uint8_t {
  Result,
  OrderBy,
  Having,
};

struct NameScopeView {
  BoundQueryId query{0};
  std::span<const SourceState> sources;
  std::span<const BoundTableSource> table_sources;
  std::span<const BoundResultColumn> result_columns;
  std::span<ResultDefinition> result_definitions;
  const NameScopeView* outer = nullptr;
  BindScope scope{};
  std::size_t aggregate_core = 0;
  AggregateOccurrencePhase aggregate_phase = AggregateOccurrencePhase::Result;
  AggregatePermission aggregate_permission = AggregatePermission::Prohibited;
  bool aggregate_was_established = false;
  bool simple_unique_qualifiers = false;
};

struct CoreBindingMetadata {
  SourceStateList source_states{};
  std::size_t source_column_begin = 0;
  std::size_t source_column_count = 0;
  ResultDefinitionList result_definitions{};
  bool simple_unique_qualifiers = false;
};

struct CompoundOrderMatch {
  std::optional<std::size_t> result_column{};
  std::optional<std::string> requested_name{};
  bool classified = false;
};

struct AggregateLeafAnalysisView {
  std::span<const BoundTableSource> table_sources;
  std::span<const BoundResultColumn> result_columns;
  std::optional<BoundExpressionId> where;
  std::span<const BoundOrderingTerm> order_by;
  bool order_by_uses_result_columns = false;
};

struct PendingAggregateInvocation {
  ExpressionId syntax;
  BoundExpressionId expression;
  BoundAggregateInvocation invocation;
  BoundQueryId owner_query{0};
  std::size_t owner_core = 0;
  BoundQueryId site_query{0};
  AggregateOccurrencePhase phase = AggregateOccurrencePhase::Result;
  bool finalized = false;
};

struct DeferredAggregateReplay {
  ExpressionId syntax;
  NameScopeView definition_scope;
  BindScope scope;
  BoundQueryId owner_query{0};
  std::size_t owner_core = 0;
  AggregateOccurrencePhase owner_phase = AggregateOccurrencePhase::Result;
  AggregatePermission owner_permission = AggregatePermission::Prohibited;
  bool owner_was_established = false;
  BoundQueryId consumer_query{0};
};

struct DiscardedOrderBinding {
  BoundQueryId query{0};
  std::size_t query_prefix = 0;
  bool rolls_back = false;
};

struct ResolvedNamedWindow {
  std::string name{};
  std::vector<ExpressionId> partition_by{};
  std::vector<OrderingTerm> order_by{};
  std::optional<WindowFrameSpec> frame{};
  bool has_explicit_frame = false;
};

struct PendingWindowPartitionTerm {
  BoundExpressionId expression;
  BoundCollationId collation;
};

struct PendingWindowOrderTerm {
  BoundExpressionId expression;
  BoundCollationId collation;
  SortOrder order = SortOrder::Ascending;
  BoundNullPlacement null_placement = BoundNullPlacement::First;
};

struct PendingWindowInvocation {
  SourceSpan span{};
  BoundWindowFunctionKind kind = BoundWindowFunctionKind::Aggregate;
  std::optional<BoundAggregateFunctionId> aggregate_function{};
  BoundCollationId aggregate_collation{0};
  std::vector<PendingWindowPartitionTerm> partition_by{};
  std::vector<PendingWindowOrderTerm> order_by{};
  std::vector<BoundExpressionId> arguments{};
  std::optional<BoundExpressionId> filter{};
  WindowFrameUnits frame_units = WindowFrameUnits::Range;
  WindowFrameBoundKind start_kind = WindowFrameBoundKind::UnboundedPreceding;
  std::optional<BoundExpressionId> start_offset{};
  WindowFrameBoundKind end_kind = WindowFrameBoundKind::CurrentRow;
  std::optional<BoundExpressionId> end_offset{};
  WindowFrameExclude exclude = WindowFrameExclude::NoOthers;
};

struct QueryBindingScope {
  BoundQueryId query{0};
  std::size_t core = 0;
  NameScopeView names;
  SourceBindingScope source_scope;
  std::vector<BoundResultColumn> result_columns;
  ResultDefinitionList result_definitions;
  std::optional<BoundExpressionId> where;
  AggregateOccurrencePhase aggregate_phase = AggregateOccurrencePhase::Result;
  bool is_aggregate = false;
  std::vector<BoundGroupingTerm> group_by;
  std::optional<BoundExpressionId> having;
  std::vector<ResolvedNamedWindow> named_windows;
  std::vector<PendingWindowInvocation> windows;
  bool has_set_compound = false;
  bool discarded_order_saw_aggregate = false;
  const NameScopeView* outer = nullptr;
  bool binding_only = false;
  bool has_subquery_flag = false;
  bool has_function_flag = false;
  std::optional<BoundOnOrigin> on_origin{};
};

struct BindingArenaCheckpoint {
  std::size_t expressions;
  std::size_t pending_aggregates;
  std::size_t deferred_aggregates;
  std::size_t collations;
  std::size_t functions;
  std::size_t aggregate_functions;
  std::size_t queries;
  std::size_t cores;
  std::size_t source_columns;
  std::size_t aggregate_invocations;
  std::size_t registered_collations;
  std::span<const std::string> core_registered_collations{};
  std::uint32_t next_source;
  std::size_t captures;
  std::size_t active_windows;
};

struct DecodedNamePart {
  std::string_view borrowed;
  std::optional<std::string> owned;

  [[nodiscard]] std::string_view value() const noexcept {
    return owned.has_value() ? std::string_view{*owned} : borrowed;
  }
};

struct DecodedNameParts {
  std::array<DecodedNamePart, 3> parts;
  std::size_t count = 0;

  [[nodiscard]] bool empty() const noexcept { return count == 0; }
  [[nodiscard]] std::size_t size() const noexcept { return count; }
  [[nodiscard]] std::string_view operator[](std::size_t index) const noexcept {
    return parts[index].value();
  }
  [[nodiscard]] std::string_view front() const noexcept { return parts[0].value(); }
  [[nodiscard]] std::string_view back() const noexcept { return parts[count - 1U].value(); }
};

struct SchemaColumnDefinition {
  std::string_view name;
  std::string_view declared_type;
  TypeAffinity affinity;
};

struct PreparedColumnPosition {
  std::size_t source;
  std::size_t column;
};

struct PreparedUsingColumn {
  PreparedColumnPosition left;
  std::size_t right;
  SourceSpan span;
  std::vector<PreparedColumnPosition> additional_left{};
};

struct PreparedTableSource {
  TableSourceDefinition definition;
  std::size_t source_column_count;
  std::vector<PreparedUsingColumn> using_columns{};
};

struct PreparedWildcard {
  std::size_t result;
  std::optional<DecodedNameParts> qualifier{};
};

struct PreparedParenthesizedColumn {
  std::size_t owner = 0;
  std::size_t column = 0;
  ParenthesizedColumnVisibility visibility = ParenthesizedColumnVisibility::Both;
  std::string name{};
  std::string qualifier{};
  std::string schema{};
};

struct PreparedSelectCore {
  compiler_detail::SmallVector<PreparedTableSource, 3U> sources{};
  std::vector<PreparedWildcard> wildcards{};
  std::vector<PreparedParenthesizedColumn> parenthesized_columns{};
  bool is_parenthesized_join = false;
  std::size_t column_count = 0;
  std::size_t condition_height = 0;
};

struct PreparedQuerySources {
  PreparedSelectCore first;
  std::vector<PreparedSelectCore> compounds{};
  std::optional<std::size_t> with_cte_scope{};
  std::optional<std::size_t> with_cte_parent{};
  bool expanded = false;

  [[nodiscard]] PreparedSelectCore& core(std::size_t index) noexcept {
    return index == 0U ? first : compounds[index - 1U];
  }
};

inline constexpr std::array<SchemaColumnDefinition, 5> kSchemaColumns = {{
    {.name = "type", .declared_type = "TEXT", .affinity = TypeAffinity::Text},
    {.name = "name", .declared_type = "TEXT", .affinity = TypeAffinity::Text},
    {.name = "tbl_name", .declared_type = "TEXT", .affinity = TypeAffinity::Text},
    {.name = "rootpage", .declared_type = "INT", .affinity = TypeAffinity::Integer},
    {.name = "sql", .declared_type = "TEXT", .affinity = TypeAffinity::Text},
}};

enum class SpecialScalarKind : std::uint8_t {
  None,
  Coalesce,
  Conditional,
  Likelihood,
};

enum class InSyntaxForm : std::uint8_t {
  List,
  EmptyDiscarded,
  EmptyPreserved,
  SingletonEquality,
};

enum class ParserConstant : std::uint8_t {
  None,
  FalseInteger,
  TrueInteger,
  FalseBoolean,
  TrueBoolean,
};

enum class ParserConstantMode : std::uint8_t {
  Normal,
  NoIs,
};

enum class ExpressionPreparationPhase : std::uint8_t {
  Ordinary,
  IncomingValues,
};

struct SyntaxNormalization {
  std::uint16_t construction_height = 0;
  InSyntaxForm membership = InSyntaxForm::List;
  ParserConstant constant = ParserConstant::None;
  bool unary_positive = false;
  bool has_local_function = false;
  bool has_subquery = false;
  std::optional<SourceSpan> explicit_collation{};
  std::optional<BoundExpressionId> construction_binding{};
};

struct ParameterAssignmentState {
  std::optional<std::unordered_map<std::string, std::size_t>> named_slots;
  std::size_t maximum_slot = 0;
};

struct NativeValuesConstruction {
  const ValuesCore* syntax = nullptr;
  std::size_t current_row = 0;
  std::optional<BoundValuesProducerId> producer{};
  std::vector<BoundValuesChunk> chunks{};
  bool in_cte_body = false;
};

struct NativeConstructionEvent {
  std::size_t source_end = 0;
  std::optional<ExpressionId> expression{};
  std::size_t values = 0;
  std::size_t row = 0;
};

static_assert(kMaximumExpressionConstructionDepth <= std::numeric_limits<std::uint16_t>::max());

[[nodiscard]] inline BindError MakeBindError(BindErrorCode code, SourceSpan span,
                                             std::string detail) {
  return BindError{.code = code, .span = span, .detail = std::move(detail)};
}

[[nodiscard]] inline BindError MakeValueBindError(BindErrorCode code, SourceSpan span,
                                                  std::string detail) {
  BindError error = MakeBindError(code, span, std::move(detail));
  error.value_requirement = true;
  return error;
}

[[nodiscard]] BindFailure RecordBindFailure(BindErrorSlot& slot, BindError error) noexcept;

[[nodiscard]] BindFailure RecordBinderError(BindErrorSlot& slot, BindErrorCode code,
                                            SourceSpan span, std::string_view detail);

[[nodiscard]] BindFailure RecordBinderErrorOwned(BindErrorSlot& slot, BindErrorCode code,
                                                 SourceSpan span, std::string detail);

[[nodiscard]] BindFailure RecordValueBinderError(BindErrorSlot& slot, BindErrorCode code,
                                                 SourceSpan span, std::string_view detail);

[[nodiscard]] BindFailure RecordValueBinderErrorOwned(BindErrorSlot& slot, BindErrorCode code,
                                                      SourceSpan span, std::string detail);

[[nodiscard]] BindError TakeRecordedBindFailure(BindErrorSlot& slot) noexcept;

[[nodiscard]] BindErrorCode CurrentBindErrorCode(const BindErrorSlot& slot) noexcept;

[[nodiscard]] bool CurrentBindErrorRequiresValue(const BindErrorSlot& slot) noexcept;

void MarkCurrentBindErrorValueRequirement(BindErrorSlot& slot) noexcept;

[[nodiscard]] inline bool NamesEqual(std::string_view left, std::string_view right) noexcept {
  return CatalogNamesEqual(left, right);
}

[[nodiscard]] inline bool IsRowIdName(std::string_view name) noexcept {
  return NamesEqual(name, "rowid") || NamesEqual(name, "_rowid_") || NamesEqual(name, "oid");
}

[[nodiscard]] inline bool IsSchemaTableName(std::string_view name) noexcept {
  return NamesEqual(name, "sqlite_schema") || NamesEqual(name, "sqlite_master");
}

[[nodiscard]] inline bool IsTempSchemaName(std::string_view name) noexcept {
  return NamesEqual(name, "temp");
}

[[nodiscard]] inline bool IsTempSchemaTableName(std::string_view name) noexcept {
  return NamesEqual(name, "sqlite_temp_schema") || NamesEqual(name, "sqlite_temp_master");
}

[[nodiscard]] inline bool IsHexadecimalLiteral(std::string_view token) noexcept {
  return token.size() > 2U && token[0] == '0' && (token[1] == 'x' || token[1] == 'X');
}

[[nodiscard]] inline bool IsValueLiteralKind(LiteralKind kind) noexcept {
  return kind == LiteralKind::Integer || kind == LiteralKind::Real || kind == LiteralKind::String ||
         kind == LiteralKind::Blob;
}

[[nodiscard]] inline auto NumericTokenCharacters(std::string_view token) noexcept {
  return token | std::views::filter([](char byte) { return byte != '_'; });
}

[[nodiscard]] inline std::string_view SourceSpanText(const SyntaxTree& tree,
                                                     SourceSpan span) noexcept {
  const auto sliced = Slice(tree.source(), span);
  return sliced.has_value() ? sliced->bytes() : std::string_view{};
}

[[nodiscard]] bool IsQuotedToken(std::string_view token) noexcept;

[[nodiscard]] bool IsExactlyTokenKind(std::string_view token, TokenKind expected) noexcept;

[[nodiscard]] bool IsBareDefaultNameToken(std::string_view token) noexcept;

[[nodiscard]] bool NumericUnderscoresAreValid(std::string_view token) noexcept;

[[nodiscard]] bool LiteralTokenMatchesKind(LiteralKind kind, std::string_view token) noexcept;

[[nodiscard]] SpecialScalarKind SelectSpecialScalar(std::string_view name) noexcept;

[[nodiscard]] bool SpecialScalarAcceptsArgumentCount(SpecialScalarKind kind, std::string_view name,
                                                     std::size_t count) noexcept;

[[nodiscard]] std::optional<std::uint8_t> HexDigit(char byte) noexcept;

[[nodiscard]] std::optional<std::int32_t> NonnegativeIntegerLiteralValue(
    std::string_view token) noexcept;

[[nodiscard]] BoundTruthHint IntegerLiteralTruthHintSlow(std::string_view token) noexcept;

[[nodiscard]] inline BoundTruthHint IntegerLiteralTruthHint(std::string_view token) noexcept {
  const std::size_t n = token.size();
  if (n >= 1U && n <= 9U) [[likely]] {
    bool nonzero = false;
    bool all_digits = true;
    for (const char ch : token) {
      if (ch < '0' || ch > '9') [[unlikely]] {
        all_digits = false;
        break;
      }
      if (ch != '0') {
        nonzero = true;
      }
    }
    if (all_digits) [[likely]] {
      return nonzero ? BoundTruthHint::AlwaysTrue : BoundTruthHint::AlwaysFalse;
    }
  }
  return IntegerLiteralTruthHintSlow(token);
}

[[nodiscard]] bool IsComparisonOperation(BinaryOperator operation) noexcept;

[[nodiscard]] std::string StripNumericUnderscores(std::string_view token);

[[nodiscard]] bool IsSignedMinimumMagnitude(std::string_view token);

[[nodiscard]] BindExpected<SqlValue> ParseIntegerLiteral(BindErrorSlot& error_slot,
                                                         std::string_view token, SourceSpan span,
                                                         bool negative);

[[nodiscard]] BindExpected<ByteBuffer> ParseBlobLiteral(BindErrorSlot& error_slot,
                                                        std::string_view token, SourceSpan span);

[[nodiscard]] BindExpected<SqlValue> MaterializeLiteralValue(BindErrorSlot& error_slot,
                                                             LiteralKind kind,
                                                             std::string_view token,
                                                             SourceSpan span,
                                                             bool negative = false);

[[nodiscard]] TypeAffinity SelectComparisonAffinity(TypeAffinity left, TypeAffinity right) noexcept;

[[nodiscard]] BoundUnaryOperation ToBoundUnary(UnaryOperator operation) noexcept;

[[nodiscard]] BoundBinaryOperation ToBoundBinary(BinaryOperator operation) noexcept;

[[nodiscard]] SqlComparison ToSqlComparison(BinaryOperator operation) noexcept;

[[nodiscard]] BindExpected<std::string> DequoteSourceToken(BindErrorSlot& error_slot,
                                                           const SyntaxTree& tree, SourceSpan span);

[[nodiscard]] BindExpected<DecodedNameParts> DecodeQualifiedName(BindErrorSlot& error_slot,
                                                                 const SyntaxTree& tree,
                                                                 const QualifiedName& name);

class BindErrorContext {
 protected:
  explicit BindErrorContext(BindErrorSlot& slot) noexcept : error_slot_(&slot) {}
  ~BindErrorContext() = default;

  [[nodiscard]] BindErrorSlot& error_slot() const noexcept { return *error_slot_; }

  [[nodiscard]] BindFailure RecordFailure(BindError error) const noexcept {
    return RecordBindFailure(*error_slot_, std::move(error));
  }

  [[nodiscard]] BindFailure BinderError(BindErrorCode code, SourceSpan span,
                                        const char* detail) const {
    return RecordBinderError(*error_slot_, code, span, std::string_view{detail});
  }

  [[nodiscard]] BindFailure BinderError(BindErrorCode code, SourceSpan span,
                                        std::string_view detail) const {
    return RecordBinderError(*error_slot_, code, span, detail);
  }

  [[nodiscard]] BindFailure BinderError(BindErrorCode code, SourceSpan span,
                                        std::string detail) const {
    return RecordBinderErrorOwned(*error_slot_, code, span, std::move(detail));
  }

  [[nodiscard]] BindFailure ValueBinderError(BindErrorCode code, SourceSpan span,
                                             const char* detail) const {
    return RecordValueBinderError(*error_slot_, code, span, std::string_view{detail});
  }

  [[nodiscard]] BindFailure ValueBinderError(BindErrorCode code, SourceSpan span,
                                             std::string_view detail) const {
    return RecordValueBinderError(*error_slot_, code, span, detail);
  }

  [[nodiscard]] BindFailure ValueBinderError(BindErrorCode code, SourceSpan span,
                                             std::string detail) const {
    return RecordValueBinderErrorOwned(*error_slot_, code, span, std::move(detail));
  }

  [[nodiscard]] BindError TakeFailure() const noexcept {
    return TakeRecordedBindFailure(*error_slot_);
  }

  [[nodiscard]] BindErrorCode CurrentErrorCode() const noexcept {
    return CurrentBindErrorCode(*error_slot_);
  }

  [[nodiscard]] bool CurrentErrorRequiresValue() const noexcept {
    return CurrentBindErrorRequiresValue(*error_slot_);
  }

  void MarkCurrentErrorValueRequirement() const noexcept {
    MarkCurrentBindErrorValueRequirement(*error_slot_);
  }

  [[nodiscard]] BindExpected<SqlValue> ParseIntegerLiteral(std::string_view token, SourceSpan span,
                                                           bool negative) const {
    return binder_detail::ParseIntegerLiteral(*error_slot_, token, span, negative);
  }

  [[nodiscard]] BindExpected<ByteBuffer> ParseBlobLiteral(std::string_view token,
                                                          SourceSpan span) const {
    return binder_detail::ParseBlobLiteral(*error_slot_, token, span);
  }

  [[nodiscard]] BindExpected<SqlValue> MaterializeLiteralValue(LiteralKind kind,
                                                               std::string_view token,
                                                               SourceSpan span,
                                                               bool negative = false) const {
    return binder_detail::MaterializeLiteralValue(*error_slot_, kind, token, span, negative);
  }

  [[nodiscard]] BindExpected<std::string> DequoteSourceToken(const SyntaxTree& tree,
                                                             SourceSpan span) const {
    return binder_detail::DequoteSourceToken(*error_slot_, tree, span);
  }

  [[nodiscard]] BindExpected<DecodedNameParts> DecodeQualifiedName(
      const SyntaxTree& tree, const QualifiedName& name) const {
    return binder_detail::DecodeQualifiedName(*error_slot_, tree, name);
  }

 private:
  BindErrorSlot* error_slot_ = nullptr;
};

[[nodiscard]] const Expression& UnparenthesizedExpression(const SyntaxTree& tree,
                                                          ExpressionId id) noexcept;

[[nodiscard]] const BoundAggregateInvocation* FindAggregateInvocation(
    std::span<const PendingAggregateInvocation> pending,
    std::span<const BoundAggregateInvocation> finalized, BoundExpressionId expression,
    const BoundAggregateCallExpression& call) noexcept;

struct NativeExpressionComparisonView {
  const SyntaxTree& syntax;
  std::span<const BoundExpression> expressions;
  std::span<const CompactOptionalCatalogId<ExpressionId>> origins;
  std::span<const BoundSourceColumn> source_columns;
  std::span<const BoundAggregateInvocation> aggregate_invocations;
  std::span<const PendingAggregateInvocation> pending_aggregates;
};

class NativeExpressionComparison final : protected BindErrorContext {
 public:
  NativeExpressionComparison(BindErrorSlot& error_slot,
                             NativeExpressionComparisonView view) noexcept
      : BindErrorContext(error_slot), view_(view) {}

  [[nodiscard]] BindExpected<bool> AggregateInvocationsEquivalent(
      const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const;

  [[nodiscard]] BindExpected<bool> NativeExpressionMatchesInteger(BoundExpressionId id,
                                                                  std::int32_t value) const;

  [[nodiscard]] BindExpected<bool> NativeExpressionsEquivalent(
      BoundExpressionId left_id, BoundExpressionId right_id,
      bool allow_root_collation = false) const;

 private:
  [[nodiscard]] BindExpected<bool> NativeFunctionNamesEquivalent(const QualifiedName& left,
                                                                 const QualifiedName& right) const;

  [[nodiscard]] const BoundAggregateInvocation* AggregateInvocationForExpression(
      BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept;

  template <typename Id>
  struct EquivalenceChild {
    Id left;
    Id right;
    bool pending_parent = false;
  };

  struct NativeLiteralIdentity {
    LiteralKind kind = LiteralKind::Null;
    std::optional<std::int32_t> integer{};
    std::string_view token{};
    SourceSpan span{};
    bool decoded_text = false;
    bool negative = false;
  };

  [[nodiscard]] BindExpected<std::optional<ExpressionId>> ExpressionOrigin(
      BoundExpressionId id) const;

  [[nodiscard]] static NativeLiteralIdentity NativeLiteralToken(LiteralKind kind,
                                                                std::string_view token,
                                                                SourceSpan span);

  [[nodiscard]] BindExpected<std::optional<NativeLiteralIdentity>> NativeLiteralIdentityOf(
      BoundExpressionId id) const;

  [[nodiscard]] BindExpected<bool> NativeLiteralsEquivalent(
      const NativeLiteralIdentity& left, const NativeLiteralIdentity& right) const;

  [[nodiscard]] BindExpected<bool> IsCaseExpressionOrigin(BoundExpressionId id) const;

  [[nodiscard]] BindExpected<const FunctionCallExpression*> NativeFunctionSyntax(
      BoundExpressionId id) const;

  [[nodiscard]] BindExpected<bool> NativeFunctionIdentityEquivalent(
      const std::array<BoundExpressionId, 2>& expressions, std::string_view synthesized = {}) const;

  struct BoundEquivalenceFrame {
    BoundExpressionId left{0};
    BoundExpressionId right{0};
    const BoundAggregateInvocation* left_invocation = nullptr;
    const BoundAggregateInvocation* right_invocation = nullptr;
    std::size_t next_child = 0;
  };

  using BoundEquivalenceStep = std::variant<bool, EquivalenceChild<BoundExpressionId>>;

  [[nodiscard]] static BindExpected<BoundEquivalenceStep> CompleteEquivalence(
      BindExpected<bool> equivalent);

  [[nodiscard]] BindExpected<bool> NativeSignedLiteralEquivalent(
      const NativeLiteralIdentity& literal, const BoundExpression& expression) const;

  [[nodiscard]] BindExpected<bool> CompareBoundExpressions(BoundEquivalenceFrame current) const;

  [[nodiscard]] BoundEquivalenceStep CompareBoundArguments(
      BoundEquivalenceFrame& frame, std::span<const BoundExpressionId> left,
      std::span<const BoundExpressionId> right) const;

  [[nodiscard]] BoundEquivalenceStep CompareAggregateNode(BoundEquivalenceFrame& frame) const;

  [[nodiscard]] BindExpected<BoundEquivalenceStep> CompareBoundNode(
      BoundEquivalenceFrame& frame) const;

  NativeExpressionComparisonView view_;
};

}  // namespace binder_detail

struct BoundSelect::Impl final {
  explicit Impl(SyntaxTree tree) noexcept : syntax(std::move(tree)) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl() = default;

  void ResetForPool(SyntaxTree::RecycledStorage* syntax_storage = nullptr) noexcept {
    if (pooled_reset_) {
      if (syntax.has_value() && syntax_storage != nullptr) {
        std::move(*syntax).ReleaseStorageForReuse(*syntax_storage);
      }
      syntax.reset();
      return;
    }
    const auto trim_vec = [](auto& vec, std::size_t max_cap) noexcept {
      const std::size_t cap = vec.capacity();
      if (cap == 0U) [[likely]] {
        return;
      }
      vec.clear();
      if (cap > max_cap) [[unlikely]] {
        std::remove_reference_t<decltype(vec)>{}.swap(vec);
      }
    };
    const auto push_slot = [](auto& slots, std::size_t& count, auto& src,
                              std::size_t max_cap) noexcept -> bool {
      if (count < slots.size() && src.capacity() > 0U && src.capacity() <= max_cap) {
        src.clear();
        slots[count++] = std::move(src);
        return true;
      }
      return false;
    };
    if (syntax.has_value() && syntax_storage != nullptr) {
      std::move(*syntax).ReleaseStorageForReuse(*syntax_storage);
    }
    syntax.reset();
    catalog.reset();
    registration_generation = 0U;
    inline_source_strings_used_ = 0U;
    if (!owned_source_strings.empty()) {
      owned_source_strings.clear();
    }
    source_columns.clear_and_trim(64U);
    collations.clear_and_trim(16U);
    trim_vec(functions, 32U);
    trim_vec(parameters, 32U);
    expressions.clear_and_trim(128U);
    expression_origins.clear_and_trim(128U);
    trim_vec(native_values_generation_roots, 16U);
    trim_vec(registered_collations, 16U);
    core_registered_collations = {};
    aggregate_functions.clear_and_trim(16U);
    for (BoundAggregateInvocation& inv : aggregate_invocations) {
      push_slot(recycled_expr_id_vecs, recycled_expr_id_vecs_count, inv.arguments, 16U);
    }
    aggregate_invocations.clear_and_trim(32U);
    for (BoundQueryCore& core : query_cores) {
      if (auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
        push_slot(recycled_result_columns, recycled_result_columns_count, sel->result_columns, 32U);
        push_slot(recycled_table_sources, recycled_table_sources_count, sel->table_sources, 16U);
        if (sel->aggregate.has_value()) {
          if (recycled_group_by.capacity() == 0U && sel->aggregate->group_by.capacity() > 0U &&
              sel->aggregate->group_by.capacity() <= 16U) {
            sel->aggregate->group_by.clear();
            recycled_group_by = std::move(sel->aggregate->group_by);
          }
          if (recycled_agg_invocations.capacity() == 0U &&
              sel->aggregate->invocations.capacity() > 0U &&
              sel->aggregate->invocations.capacity() <= 16U) {
            sel->aggregate->invocations.clear();
            recycled_agg_invocations = std::move(sel->aggregate->invocations);
          }
          push_slot(recycled_expr_id_vecs, recycled_expr_id_vecs_count,
                    sel->aggregate->source_leaves, 16U);
          push_slot(recycled_expr_id_vecs, recycled_expr_id_vecs_count,
                    sel->aggregate->representative_leaves, 16U);
        }
      }
    }
    query_cores.clear_and_trim(16U);
    root_query.id = BoundQueryId{0};
    root_query.parent.reset();
    root_query.destination = BoundQueryDestination::Client;
    trim_vec(root_query.captures, 16U);
    root_query.core_begin = 0U;
    root_query.core_count = 0U;
    trim_vec(root_query.compound_operators, 8U);
    trim_vec(root_query.compound_collations, 8U);
    trim_vec(root_query.output_columns, 32U);
    trim_vec(root_query.order_by, 16U);
    root_query.limit.reset();
    root_query.recursive.reset();
    root_query.window.reset();
    root_query.references_outer_trigger_row = false;
    root_query.elided = false;
    root_query.decorrelation_helper = false;
    root_query.decorrelated.reset();
    for (BoundQuery& nested : nested_queries) {
      push_slot(recycled_result_columns, recycled_result_columns_count, nested.output_columns, 32U);
    }
    nested_queries.clear_and_trim(8U);
    if (!push_slot(recycled_result_columns, recycled_result_columns_count, result_columns, 32U)) {
      trim_vec(result_columns, 32U);
    }
    if (!push_slot(recycled_result_definitions, recycled_result_definitions_count,
                   result_definitions, 32U)) {
      trim_vec(result_definitions, 32U);
    }
    trim_vec(recycled_query_source_preparations, 4U);
    trim_vec(non_catalog_column_meta, 32U);
    trim_vec(recycled_pending_aggregates, 16U);
    if (recycled_cte_state.has_value()) {
      recycled_cte_state->scopes.clear_and_trim(4U);
      recycled_cte_state->expanding.clear_and_trim(8U);
      recycled_cte_state->prep_stack.clear_and_trim(8U);
      trim_vec(recycled_cte_state->recursive_tables, 4U);
    }
    where.reset();
    max_scalar_arg_count = 0U;
    max_aggregate_arg_count = 0U;
    hot_spans = {};
    pooled_reset_ = true;
  }

  void Reinitialize(SyntaxTree tree) noexcept {
    if (!pooled_reset_) {
      ResetForPool();
    }
    pooled_reset_ = false;
    syntax.emplace(std::move(tree));
  }

  [[nodiscard]] std::vector<BoundTableSource> TakeRecycledTableSources() noexcept {
    if (recycled_table_sources_count == 0U) {
      return {};
    }
    std::vector<BoundTableSource> out =
        std::move(recycled_table_sources[--recycled_table_sources_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] binder_detail::SourceStateList TakeRecycledSourceStates() noexcept {
    if (recycled_source_states_count == 0U) {
      return {};
    }
    binder_detail::SourceStateList out =
        std::move(recycled_source_states[--recycled_source_states_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<BoundResultColumn> TakeRecycledResultColumns() noexcept {
    if (recycled_result_columns_count == 0U) {
      return {};
    }
    std::vector<BoundResultColumn> out =
        std::move(recycled_result_columns[--recycled_result_columns_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] binder_detail::ResultDefinitionList TakeRecycledResultDefinitions() noexcept {
    if (recycled_result_definitions_count == 0U) {
      return {};
    }
    binder_detail::ResultDefinitionList out =
        std::move(recycled_result_definitions[--recycled_result_definitions_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<BoundGroupingTerm> TakeRecycledGroupBy() noexcept {
    std::vector<BoundGroupingTerm> out = std::move(recycled_group_by);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<BoundAggregateInvocationId> TakeRecycledAggInvocations() noexcept {
    std::vector<BoundAggregateInvocationId> out = std::move(recycled_agg_invocations);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<BoundExpressionId> TakeRecycledExprIds() noexcept {
    if (recycled_expr_id_vecs_count == 0U) {
      return {};
    }
    std::vector<BoundExpressionId> out =
        std::move(recycled_expr_id_vecs[--recycled_expr_id_vecs_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<std::string> TakeRecycledSubqueryColumns() noexcept {
    if (recycled_subquery_columns_count == 0U) {
      return {};
    }
    std::vector<std::string> out =
        std::move(recycled_subquery_columns[--recycled_subquery_columns_count]);
    out.clear();
    return out;
  }

  std::optional<SyntaxTree> syntax;
  CatalogSnapshotPtr catalog;
  std::uint64_t registration_generation = 0;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<char, 512> inline_source_strings_;
  std::size_t inline_source_strings_used_ = 0U;
  std::forward_list<std::string> owned_source_strings;
  compiler_detail::SmallVector<BoundSourceColumn, 24U> source_columns;
  compiler_detail::SmallVector<BoundCollation, 2U> collations;
  std::vector<BoundScalarFunction> functions;
  std::vector<BoundParameter> parameters;
  compiler_detail::SmallVector<BoundExpression, 20U> expressions;
  compiler_detail::SmallVector<CompactOptionalCatalogId<ExpressionId>, 32U> expression_origins;
  std::vector<BoundValuesGenerationRoot> native_values_generation_roots;
  std::vector<std::string> registered_collations;
  std::span<const std::string> core_registered_collations{};
  compiler_detail::SmallVector<BoundAggregateFunction, 2U> aggregate_functions;
  compiler_detail::SmallVector<BoundAggregateInvocation, 4U> aggregate_invocations;
  compiler_detail::SmallVector<BoundQueryCore, 2U> query_cores;
  BoundQuery root_query;
  compiler_detail::SmallVector<BoundQuery, 1U> nested_queries;
  std::vector<BoundResultColumn> result_columns;
  std::array<std::vector<BoundTableSource>, 2U> recycled_table_sources{};
  std::size_t recycled_table_sources_count = 0U;
  std::array<binder_detail::SourceStateList, 2U> recycled_source_states{};
  std::size_t recycled_source_states_count = 0U;
  std::array<std::vector<BoundResultColumn>, 3U> recycled_result_columns{};
  std::size_t recycled_result_columns_count = 0U;
  std::array<binder_detail::ResultDefinitionList, 2U> recycled_result_definitions{};
  std::size_t recycled_result_definitions_count = 0U;
  std::vector<BoundGroupingTerm> recycled_group_by;
  std::vector<BoundAggregateInvocationId> recycled_agg_invocations;
  std::array<std::vector<BoundExpressionId>, 4U> recycled_expr_id_vecs{};
  std::size_t recycled_expr_id_vecs_count = 0U;
  std::array<std::vector<std::string>, 2U> recycled_subquery_columns{};
  std::size_t recycled_subquery_columns_count = 0U;
  std::vector<binder_detail::PreparedQuerySources> recycled_query_source_preparations;
  std::vector<binder_detail::NonCatalogColumnMeta> non_catalog_column_meta;
  std::vector<binder_detail::PendingAggregateInvocation> recycled_pending_aggregates;
  OptionalBox<binder_detail::CteBinderState> recycled_cte_state{};
  binder_detail::ResultDefinitionList result_definitions;
  std::optional<BoundExpressionId> where;
  std::size_t max_scalar_arg_count = 0U;
  std::size_t max_aggregate_arg_count = 0U;
  bool pooled_reset_ = false;
  BoundSelect::HotSpans hot_spans{};

  void RefreshHotSpans() noexcept {
    hot_spans = BoundSelect::HotSpans{
        .catalog = catalog.get(),
        .query_cores = std::span<const BoundQueryCore>{query_cores},
        .source_columns = std::span<const BoundSourceColumn>{source_columns},
        .expressions = std::span<const BoundExpression>{expressions},
        .collations = std::span<const BoundCollation>{collations},
        .aggregate_functions = std::span<const BoundAggregateFunction>{aggregate_functions},
        .aggregate_invocations = std::span<const BoundAggregateInvocation>{aggregate_invocations},
        .has_all_core_collations = !core_registered_collations.empty(),
    };
  }

  [[nodiscard]] std::expected<void, BindError> ValidateNativeComparisonOperands(
      BoundExpressionId left_id, BoundExpressionId right_id) const {
    if (left_id.value() >= expressions.size() || right_id.value() >= expressions.size()) {
      return std::unexpected(
          binder_detail::MakeBindError(BindErrorCode::InvalidInput, {},
                                       "native comparison requires a valid owner and expressions"));
    }
    if (expression_origins.size() != expressions.size()) {
      return std::unexpected(binder_detail::MakeBindError(
          BindErrorCode::InternalInvariant, {}, "bound expression origin arena is inconsistent"));
    }
    return {};
  }

  [[nodiscard]] binder_detail::NativeExpressionComparison NativeComparison(
      binder_detail::BindErrorSlot& error_slot,
      std::span<const binder_detail::PendingAggregateInvocation> pending = {}) const noexcept {
    assert(syntax.has_value());
    return binder_detail::NativeExpressionComparison{
        error_slot, binder_detail::NativeExpressionComparisonView{
                        .syntax = *syntax,
                        .expressions = expressions,
                        .origins = expression_origins,
                        .source_columns = source_columns,
                        .aggregate_invocations = aggregate_invocations,
                        .pending_aggregates = pending,
                    }};
  }
};

struct BoundInsert::Impl final {
  std::optional<BoundSelect> query_owner;
  BoundMutationTarget target;
  ConflictAction conflict = ConflictAction::Default;
  std::vector<BoundInsertValue> values;
  std::optional<BoundQueryId> source_query;
  std::vector<BoundInsertTargetField> target_fields;
  bool default_values = false;
  bool explicit_columns = false;
  std::vector<BoundUpsertClause> upserts;
  std::optional<BoundSourceId> target_source_id;
  std::size_t target_source_column_begin = 0;
  std::optional<BoundSourceId> excluded_source_id;
  std::size_t excluded_source_column_begin = 0;
};

struct BoundUpdate::Impl final {
  std::optional<BoundSelect> query_owner;
  BoundMutationTarget target;
  ConflictAction conflict = ConflictAction::Default;
  std::vector<BoundUpdateAssignment> assignments;
  std::optional<BoundExpressionId> where;
  bool changes_rowid = false;
};

struct BoundDelete::Impl final {
  std::optional<BoundSelect> query_owner;
  BoundMutationTarget target;
  std::optional<BoundExpressionId> where;
};

struct BoundCreateTable::Impl final {
  std::string source;
  CatalogSnapshotPtr catalog;
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  std::string table_name;
  bool if_not_exists = false;
  bool no_op = false;
  std::string canonical_sql;
  std::vector<BoundCreateColumn> columns;
  std::optional<ColumnId> rowid_alias;
  std::vector<BoundCreateAutoIndex> auto_indexes;
  bool autoincrement = false;
  bool creates_sqlite_sequence = false;
  bool without_rowid = false;
};

struct BoundCreateIndex::Impl final {
  std::string source;
  CatalogSnapshotPtr catalog;
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  TableId table{};
  RootPageId table_root_page{};
  std::string index_name;
  std::string table_name;
  bool unique = false;
  bool unique_not_null = false;
  bool if_not_exists = false;
  bool no_op = false;
  bool without_rowid = false;
  std::string canonical_sql;
  std::vector<BoundCreateIndexTerm> terms;
  std::vector<BoundCreateIndexTerm> suffix_terms;
  std::optional<BoundSelect> query_owner;
  std::optional<BoundMutationTarget> virtual_target;
  std::optional<BoundExpressionId> partial_predicate;
};

struct BoundAnalyze::Impl final {
  std::string source;
  CatalogSnapshotPtr catalog;
  BoundAnalyzeScope scope = BoundAnalyzeScope::Database;
  std::string scope_name;
  std::optional<RootPageId> stat1_root_page;
  std::vector<BoundAnalyzeIndex> indexes;
  std::vector<BoundAnalyzeTable> tables;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_BINDER_BINDER_TYPES_INTERNAL_HPP_
