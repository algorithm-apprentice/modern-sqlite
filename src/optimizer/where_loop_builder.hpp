#ifndef MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_BUILDER_HPP_
#define MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_BUILDER_HPP_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {

struct WherePathOrder {
  std::optional<std::uint8_t> prefix{std::uint8_t{0}};
  SourceMask reverse_mask = 0;
  SourceMask null_order_mask = 0;
};

enum class PathOrderScope : std::uint8_t {
  FullPath,
  InnermostLoop,
};

struct WhereOrderTermFixedInfo {
  compiler_detail::SmallVector<SourceMask, 2U> prereqs{};
};

struct WhereOrderAnalysis {
  compiler_detail::SmallBuffer<std::uint32_t, 4U> expr_ids{};
  compiler_detail::SmallBuffer<std::optional<LoopColumnReference>, 4U> columns{};
  compiler_detail::SmallVector<WhereOrderTermFixedInfo, 4U> fixed{};
  compiler_detail::SmallBuffer<std::optional<SourceMask>, 4U> dep_masks{};
};

class WhereLoopBuilder final {
 public:
  WhereLoopBuilder(OptimizerErrorSlot& error_slot, WhereLoopState& plan, WhereLoopTable& loops,
                   const BoundQueryView& bound, std::size_t core_index,
                   std::span<ReadPredicateTerm> terms, OptimizerOptions options,
                   LogEst outer_loops = 0, std::optional<CoreOrderRequest> order = std::nullopt,
                   WhereLoopTable* recycled_loops = nullptr);

  [[nodiscard]] OptimizerExpected<void> Run();

 private:
  using Match = LoopConstraintMatch;

  template <typename Visitor>
  bool VisitIndexes(TableId table, Visitor&& visitor);

  [[nodiscard]] LoopColumnReference IndexColumn(std::size_t position,
                                                const CatalogIndexTerm& term) const;

  template <typename Visitor>
  bool VisitComparisons(Visitor&& visitor) const;

  [[nodiscard]] std::optional<Match> ComparisonMatch(std::size_t index, bool commuted) const;

  template <typename Visitor>
  bool ScanConstraints(LoopColumnReference target, const CatalogIndexTerm* index_term,
                       Visitor&& visitor, SourceMask available);

  [[nodiscard]] PhysicalIndexEquality Equality(const CatalogIndexTerm& column,
                                               const SourceInfo& source, const Match& match) const;

  [[nodiscard]] PhysicalRangeBound RangeBound(const Match& match,
                                              TypeAffinity affinity = TypeAffinity::Numeric) const;

  [[nodiscard]] IndexCandidatePlan IndexTemplate(std::size_t position, IndexId id) const;

  void SetCovering(IndexCandidatePlan& candidate, const SourceInfo& source, std::size_t position,
                   const RequiredSourceValues* precomputed_required = nullptr) const;

  static constexpr std::uint64_t kColumnMaskWildcard = std::uint64_t{1} << 63U;
  static constexpr std::uint32_t kRowIdColumnKey = std::numeric_limits<std::uint32_t>::max();

  [[nodiscard]] static std::uint32_t ColumnKeyOf(const LoopColumnReference& col) noexcept {
    return col.column.has_value() ? static_cast<std::uint32_t>((*col.column).value)
                                  : kRowIdColumnKey;
  }

  [[nodiscard]] bool ColumnMayBeConstrained(const LoopColumnReference& col) const noexcept {
    if (col.source_position >= source_constrained_cols_.size()) {
      return true;
    }
    if (!col.column.has_value()) {
      return (source_constrained_rowid_mask_ & SourceBit(col.source_position)) != 0U;
    }
    const std::size_t col_val = (*col.column).value;
    if (col_val >= 63U) {
      return (source_constrained_cols_[col.source_position] & kColumnMaskWildcard) != 0U;
    }
    return (source_constrained_cols_[col.source_position] &
            ((std::uint64_t{1} << col_val) | kColumnMaskWildcard)) != 0U;
  }

  [[nodiscard]] bool TryShortcut(const SourceInfo* precomputed_source = nullptr);

  void AdjustOutput(WhereLoopHeader& header, const SmallBitset* selected_terms,
                    std::optional<std::size_t> single_term, LogEst table_rows) const;

  [[nodiscard]] LogEst PrefixEstimate(const CatalogIndex& index, const SourceInfo& source,
                                      std::size_t prefix) const;

  [[nodiscard]] LogEst RangeEstimate(LogEst input, const std::optional<PhysicalRangeBound>& lower,
                                     const std::optional<PhysicalRangeBound>& upper) const;

  [[nodiscard]] BoundExpressionId OrderExpression(const BoundOrderingTerm& term) const;

  [[nodiscard]] bool OrderTermFixed(const BoundOrderingTerm& order, const WhereLoopHeader& loop,
                                    const ReadAccessPayload* payload, SourceMask ready);

  void PrecomputeOrderTermFixedPrereqs(std::size_t term_idx);

  [[nodiscard]] bool IsOneRowLoop(const WhereLoopHeader& loop,
                                  const ReadAccessPayload* payload) const;

  [[nodiscard]] WherePathOrder PathSatisfiesOrder(std::span<const std::uint16_t> prefix,
                                                  std::size_t last, PathOrderScope scope);

  [[nodiscard]] std::optional<LogEst> FixedLimitEstimate() const;

  [[nodiscard]] LogEst SortingCost(std::span<const BoundOrderingTerm> unsorted_order,
                                   LogEst rows) const;

  void ProtectSelectedSearches();

  bool AddIndexTerms(WhereLoopHeader& header, IndexCandidatePlan& candidate,
                     const CatalogIndex& index, const IndexCostContext& cost_ctx,
                     const SourceInfo& source, LogEst input);

  bool AddRowIdTerms(std::size_t position, const SourceInfo& source, SourceMask prerequisites);

  bool AddRowIdRange(std::size_t position, const SourceInfo& source, SourceMask prerequisites,
                     const Match& first, const std::optional<Match>& second);

  [[nodiscard]] bool GoodAutomaticColumn(const SourceInfo& source, ColumnId column) const;

  template <typename Visitor>
  bool VisitAutomaticDrivers(std::size_t position, const SourceInfo& source, SourceMask ready,
                             Visitor&& visitor) const;

  bool AddAutomatic(std::size_t position, const SourceInfo& source, SourceMask prerequisites);

  bool AddSource(std::size_t position, SourceMask prerequisites);

  [[nodiscard]] OptimizerExpected<VirtualTableCandidatePlan> ProbeVirtualTable(
      SourceMask ready, bool allow_order_by, std::size_t source_position);

  [[nodiscard]] OptimizerExpected<void> CompleteVirtualTable(WhereLoopId loop, SourceMask ready);

  [[nodiscard]] OptimizerExpected<void> CompleteAutomatic(WhereLoopId loop, SourceMask ready);

  struct ComparisonEntry {
    std::uint32_t column_key = kRowIdColumnKey;
    std::uint16_t term_index = 0U;
    std::uint8_t source_position = 0U;
    bool commuted = false;
  };

  const BoundQueryView& bound_;
  const CatalogSnapshot* catalog_;
  std::span<const BoundCollation> collations_;
  const BoundSelectCore& core_;
  std::size_t core_index_;
  std::span<ReadPredicateTerm> terms_;
  OptimizerOptions options_;
  LogEst outer_loops_;
  CoreOrderRequest order_request_;
  std::span<const BoundOrderingTerm> order_terms_;
  bool order_candidates_;
  bool adjust_output_;
  std::size_t budget_ = kPlannerSearchLimit;
  WhereLoopState& plan_;
  WhereLoopTable& loops_;
  OptimizerErrorSlot& error_slot_;
  bool has_comparison_terms_ = false;
  bool comparisons_cached_ = false;
  bool has_range_comparison_terms_ = false;
  bool has_both_col_comparisons_ = false;
  bool has_between_terms_ = false;
  bool has_like_prefix_terms_ = false;
  bool has_in_list_terms_ = false;
  bool has_base_required_ = false;
  bool any_join_preserves_right_ = false;
  std::span<const SourceJoinKind> joins_{};
  SourceMask order_const_mask_ = 0U;
  SourceMask source_constrained_rowid_mask_ = 0U;
  compiler_detail::SmallVector<ComparisonEntry, 16U> comparison_entries_{};
  compiler_detail::SmallBuffer<SourceInfo, 4U> source_infos_{};
  compiler_detail::SmallVector<RequiredSourceValues, 4U> base_required_{};
  std::optional<WhereOrderAnalysis> order_analysis_{};
  compiler_detail::SmallBuffer<std::uint64_t, 4U> source_constrained_cols_{};
  compiler_detail::SmallBuffer<std::uint64_t, 4U> source_order_cols_{};
};

}  // namespace modern_sqlite::optimizer_detail

#endif  // MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_BUILDER_HPP_
