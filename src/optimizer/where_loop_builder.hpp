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

class WhereLoopBuilder final {
 public:
  WhereLoopBuilder(const BoundQueryView& bound, std::size_t core_index,
                   std::span<ReadPredicateTerm> terms, OptimizerOptions options,
                   LogEst outer_loops = 0, std::optional<CoreOrderRequest> order = std::nullopt);

  [[nodiscard]] std::expected<WhereLoopPlan, OptimizerError> Run();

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

  void SetCovering(IndexCandidatePlan& candidate, const SourceInfo& source,
                   const RequiredSourceValues* precomputed_required = nullptr) const;

  [[nodiscard]] bool TryShortcut();

  void AdjustOutput(ReadAccessCandidate& loop, LogEst table_rows) const;

  [[nodiscard]] LogEst PrefixEstimate(const CatalogIndex& index, const SourceInfo& source,
                                      std::size_t prefix) const;

  [[nodiscard]] LogEst RangeEstimate(LogEst input, const std::optional<PhysicalRangeBound>& lower,
                                     const std::optional<PhysicalRangeBound>& upper) const;

  [[nodiscard]] BoundExpressionId OrderExpression(const BoundOrderingTerm& term) const;

  [[nodiscard]] bool OrderTermFixed(const BoundOrderingTerm& order, const ReadAccessCandidate& loop,
                                    SourceMask ready);

  [[nodiscard]] bool IsOneRowLoop(const ReadAccessCandidate& loop) const;

  [[nodiscard]] WherePathOrder PathSatisfiesOrder(std::span<const std::size_t> prefix,
                                                  std::size_t last, PathOrderScope scope);

  [[nodiscard]] std::optional<LogEst> FixedLimitEstimate() const;

  [[nodiscard]] LogEst SortingCost(std::span<const BoundOrderingTerm> unsorted_order,
                                   LogEst rows) const;

  void ProtectSelectedSearches();

  bool AddIndexTerms(ReadAccessCandidate& loop, const SourceInfo& source, LogEst input);

  bool AddRowIdTerms(std::size_t position, const SourceInfo& source, SourceMask prerequisites);

  bool AddRowIdRange(std::size_t position, const SourceInfo& source, SourceMask prerequisites,
                     const Match& first, const std::optional<Match>& second);

  [[nodiscard]] bool GoodAutomaticColumn(const SourceInfo& source, ColumnId column) const;

  template <typename Visitor>
  bool VisitAutomaticDrivers(std::size_t position, const SourceInfo& source, SourceMask ready,
                             Visitor&& visitor) const;

  bool AddAutomatic(std::size_t position, const SourceInfo& source, SourceMask prerequisites);

  bool AddSource(std::size_t position, SourceMask prerequisites);

  [[nodiscard]] std::expected<VirtualTableCandidatePlan, OptimizerError> ProbeVirtualTable(
      SourceMask ready, bool allow_order_by, std::size_t source_position);

  [[nodiscard]] std::expected<void, OptimizerError> CompleteVirtualTable(ReadAccessCandidate& loop,
                                                                         SourceMask ready);

  [[nodiscard]] std::expected<void, OptimizerError> CompleteAutomatic(ReadAccessCandidate& loop,
                                                                      SourceMask ready);

  const BoundQueryView& bound_;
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
  WhereLoopPlan plan_{};
  std::optional<OptimizerError> error_{};
  bool has_comparison_terms_ = false;
  bool has_both_col_comparisons_ = false;
  bool has_between_terms_ = false;
  bool has_like_prefix_terms_ = false;
  bool has_in_list_terms_ = false;
  bool has_base_required_ = false;
  compiler_detail::SmallBuffer<SourceInfo, 8U> source_infos_{};
  compiler_detail::SmallVector<RequiredSourceValues, 8U> base_required_{};
  compiler_detail::SmallBuffer<std::uint32_t, 4U> order_expr_ids_{};
  compiler_detail::SmallBuffer<std::optional<LoopColumnReference>, 4U> order_columns_{};
};

}  // namespace modern_sqlite::optimizer_detail

#endif  // MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_BUILDER_HPP_
