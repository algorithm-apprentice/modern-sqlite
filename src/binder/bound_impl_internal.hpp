#ifndef MODERN_SQLITE_SRC_BINDER_BOUND_IMPL_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BINDER_BOUND_IMPL_INTERNAL_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "binder_helpers_internal.hpp"
#include "binder_types_internal.hpp"

namespace modern_sqlite {

struct BoundSelect::Impl final {
  explicit Impl(SyntaxTree tree) noexcept : syntax(std::move(tree)) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl() = default;

  void ResetForPool(SyntaxTree::RecycledStorage* syntax_storage = nullptr) noexcept;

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

#endif  // MODERN_SQLITE_SRC_BINDER_BOUND_IMPL_INTERNAL_HPP_
