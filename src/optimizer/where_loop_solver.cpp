#include "modern_sqlite/runtime/virtual_table.hpp"
#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {

namespace {

struct WherePathOrder {
  std::optional<std::uint8_t> prefix{std::uint8_t{0}};
  SourceMask reverse_mask = 0;
  SourceMask null_order_mask = 0;
};

enum class PathOrderScope : std::uint8_t {
  FullPath,
  InnermostLoop,
};

template <typename OrderEvaluator, typename SortCost>
[[nodiscard]] std::expected<void, OptimizerError> SolveWherePath(
    WhereLoopPlan& plan, const BoundQueryView& bound, const BoundSelectCore& core,
    LogEst outer_loops, std::span<const BoundOrderingTerm> requested_order, std::size_t width,
    OrderEvaluator& evaluate_order, SortCost& sort_cost) {
  struct Path {
    SourceMask visited = 0;
    LogEst rows = 0;
    LogEst cost = 0;
    LogEst unsorted = 0;
    WherePathOrder order{};
    std::span<std::size_t> loops{};
  };
  constexpr std::size_t kMaximumPaths = 18;
  const std::size_t count = core.table_sources.size();
  const std::size_t order_terms = requested_order.size();
  std::array<Path, 2U * kMaximumPaths> headers{};
  std::array<LogEst, kMaximumOrderedTerms> sorting_costs{};
  std::array<std::size_t, 2> single_source;
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  std::unique_ptr<std::size_t[]> storage;
  std::span<std::size_t> sequences{single_source};
  if (count != 1U) {
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    storage = std::make_unique_for_overwrite<std::size_t[]>(2U * width * count);
    sequences = std::span{storage.get(), 2U * width * count};
  }
  for (std::size_t index = 0; index < 2U * width; ++index) {
    headers[index].loops = sequences.subspan(index * count, count);
  }
  std::span<Path> from{headers.data() + width, width};
  std::span<Path> to{headers.data(), width};
  from[0].rows = std::min(outer_loops, kMaximumOuterLoopEstimate);
  if (order_terms != 0U) {
    from[0].order.prefix.reset();
  }
  std::size_t from_count = 1;
  std::size_t worst = 0;
  LogEst maximum_cost = 0;
  LogEst maximum_unsorted = 0;
  for (std::size_t level = 0; level < count; ++level) {
    std::size_t to_count = 0;
    for (const Path& prefix : from.first(from_count)) {
      for (std::size_t choice = 0; choice < plan.loops.size(); ++choice) {
        const ReadAccessCandidate& loop = plan.loops[choice];
        const SourceMask self = SourceBit(loop.source_position);
        if ((loop.prerequisites & ~prefix.visited) != 0U || (self & prefix.visited) != 0U ||
            (loop.published.kind == PhysicalAccessKind::AutomaticIndex && prefix.rows < 3)) {
          continue;
        }
        const auto& loop_cost = loop.published.cost;
        LogEst unsorted = loop_cost.run_log_est + prefix.rows;
        if (loop_cost.setup_log_est != 0) {
          unsorted = AddLogEst(loop_cost.setup_log_est, unsorted);
        }
        unsorted = AddLogEst(unsorted, prefix.unsorted);
        WherePathOrder order = prefix.order;
        if (!order.prefix.has_value()) {
          order = evaluate_order(prefix.loops.first(level), choice);
        }
        LogEst cost = unsorted;
        if (order.prefix.has_value() && *order.prefix < order_terms) {
          const std::size_t sorted_prefix = *order.prefix;
          if (sorting_costs[sorted_prefix] == 0) {
            sorting_costs[sorted_prefix] = sort_cost(sorted_prefix);
          }
          cost = AddLogEst(unsorted, sorting_costs[sorted_prefix]) + 3;
        } else {
          unsorted -= 2;
        }
        const LogEst rows = prefix.rows + loop_cost.output_log_est;
        const SourceMask visited = prefix.visited | self;
        std::size_t target = 0;
        while (target < to_count &&
               (to[target].visited != visited ||
                (to[target].order.prefix.has_value() != order.prefix.has_value() &&
                 level + 1U != count))) {
          ++target;
        }
        if (target == to_count) {
          if (to_count >= width &&
              (cost > maximum_cost || (cost == maximum_cost && unsorted >= maximum_unsorted))) {
            continue;
          }
          target = to_count < width ? to_count++ : worst;
        } else {
          const Path& previous = to[target];
          if (previous.cost < cost || (previous.cost == cost && previous.rows < rows) ||
              (previous.cost == cost && previous.rows == rows && previous.unsorted < unsorted) ||
              (previous.cost == cost && previous.rows == rows && previous.unsorted == unsorted &&
               LoopIsNoBetter(bound, loop, plan.loops[previous.loops[level]]))) {
            continue;
          }
        }
        Path& next = to[target];
        next.visited = visited;
        next.rows = rows;
        next.cost = cost;
        next.unsorted = unsorted;
        next.order = order;
        std::copy_n(prefix.loops.begin(), level, next.loops.begin());
        next.loops[level] = choice;
        if (to_count >= width) {
          worst = 0;
          maximum_cost = to[0].cost;
          maximum_unsorted = to[0].unsorted;
          for (std::size_t index = 1; index < width; ++index) {
            if (to[index].cost > maximum_cost ||
                (to[index].cost == maximum_cost && to[index].unsorted > maximum_unsorted)) {
              worst = index;
              maximum_cost = to[index].cost;
              maximum_unsorted = to[index].unsorted;
            }
          }
        }
      }
    }
    std::swap(from, to);
    from_count = to_count;
  }
  if (from_count != 1U) {
    return std::unexpected(InvariantFailure("optimizer found no query solution"));
  }
  plan.level_count = count;
  plan.output_log_est = from[0].rows;
  plan.ordered_prefix = from[0].order.prefix.value_or(0);
  plan.reverse_mask = from[0].order.reverse_mask;
  plan.null_order_mask = from[0].order.null_order_mask;
  std::copy_n(from[0].loops.begin(), count, plan.selected.begin());
  return {};
}

class WhereLoopBuilder final {
 public:
  WhereLoopBuilder(const BoundQueryView& bound, std::size_t core_index,
                   std::span<ReadPredicateTerm> terms, OptimizerOptions options,
                   LogEst outer_loops = 0, std::optional<CoreOrderRequest> order = std::nullopt)
      : bound_(bound),
        core_(std::get<BoundSelectCore>(bound.query_cores()[core_index])),
        core_index_(core_index),
        terms_(terms),
        options_(options),
        outer_loops_(outer_loops),
        order_request_(order.value_or(CoreOrderRequest{
            .terms = bound.order_by(),
            .syntax_limit = bound.limit(),
            .block_producer = bound.query_cores().size() == 1U &&
                              core_.quantifier != SelectQuantifier::Distinct &&
                              !core_.aggregate.has_value(),
        })),
        order_terms_(!core_.aggregate.has_value() &&
                             order_request_.terms.size() <= kMaximumOrderedTerms
                         ? order_request_.terms
                         : std::span<const BoundOrderingTerm>{}),
        order_candidates_(
            HasMinMaxOrder(bound, core_) ||
            (!order_request_.terms.empty() && order_request_.terms.size() <= kMaximumOrderedTerms)),
        adjust_output_(order_candidates_) {}

  [[nodiscard]] std::expected<WhereLoopPlan, OptimizerError> Run() {
    if (core_.table_sources.empty() || core_.table_sources.size() > kMaximumSelectSources) {
      return std::unexpected(InvariantFailure("loop builder has an invalid source count"));
    }
    if (auto reduced = ReduceNativeJoins(
            bound_, core_, std::span{plan_.effective_joins}.first(core_.table_sources.size()));
        !reduced.has_value()) {
      return std::unexpected(std::move(reduced.error()));
    }
    const auto joins = plan_.JoinKinds(core_.table_sources.size());
    if (auto prepared = PrepareLoopTerms(bound_, core_, joins, terms_); !prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    const bool shortcut = core_.table_sources.size() == 1U && TryShortcut();
    if (error_.has_value()) {
      return std::unexpected(std::move(*error_));
    }
    if (shortcut) {
      plan_.level_count = 1U;
      plan_.selected[0] = 0U;
      plan_.output_log_est = kShortcutOutput;
      plan_.ordered_prefix = static_cast<std::uint8_t>(order_terms_.size());
      return std::move(plan_);
    }
    SourceMask prerequisites = 0;
    SourceMask prior = 0;
    bool first_past_right = false;
    bool right_or_cross = false;
    for (std::size_t position = 0; position < core_.table_sources.size(); ++position) {
      budget_ += kPlannerSearchLimitIncrement;
      const auto join = joins[position];
      const bool left_of_right = SourceIsLeftOfRightJoin(joins, position);
      if (first_past_right || left_of_right || IsJoinBarrier(join)) {
        right_or_cross = right_or_cross || left_of_right || join == SourceJoinKind::Cross;
        prerequisites |= prior;
        first_past_right = SourceJoinPreservesRight(join);
      } else if (!right_or_cross) {
        prerequisites = 0;
      }
      static_cast<void>(AddSource(position, prerequisites));
      if (error_.has_value()) {
        return std::unexpected(std::move(*error_));
      }
      prior |= SourceBit(position);
    }
    const std::size_t width = ComputePathWidth(plan_, core_);
    auto evaluate_order = [&](std::span<const std::size_t> prefix, std::size_t last) {
      return PathSatisfiesOrder(prefix, last, PathOrderScope::FullPath);
    };
    LogEst row_estimate = 0;
    auto sorting_cost = [&](std::size_t prefix) {
      return SortingCost(order_terms_.subspan(order_request_.block_producer ? prefix : 0U),
                         row_estimate);
    };
    if (auto solved = SolveWherePath(plan_, bound_, core_, outer_loops_, {}, width, evaluate_order,
                                     sorting_cost);
        !solved.has_value()) {
      return std::unexpected(std::move(solved.error()));
    }
    if (!order_terms_.empty()) {
      ProtectSelectedSearches();
      row_estimate = plan_.output_log_est < 0 ? 1 : plan_.output_log_est + 1;
      if (auto solved = SolveWherePath(plan_, bound_, core_, outer_loops_, order_terms_, width,
                                       evaluate_order, sorting_cost);
          !solved.has_value()) {
        return std::unexpected(std::move(solved.error()));
      }
      if (plan_.ordered_prefix == 0U && plan_.level_count != 0U) {
        const std::size_t last = plan_.selected[plan_.level_count - 1U];
        if (!IsOneRowLoop(plan_.loops[last])) {
          const auto inner_order = PathSatisfiesOrder(
              std::span<const std::size_t>{plan_.selected}.first(plan_.level_count - 1U), last,
              PathOrderScope::InnermostLoop);
          if (inner_order.prefix.has_value() && *inner_order.prefix == order_terms_.size()) {
            plan_.ordered_inner_loop = true;
            plan_.reverse_mask = inner_order.reverse_mask;
            plan_.null_order_mask = inner_order.null_order_mask;
          }
        }
      }
      if (std::ranges::any_of(joins, SourceJoinPreservesRight)) {
        plan_.ordered_prefix = 0;
      }
    }
    const bool reverse_unordered =
        options_.reverse_unordered_selects && order_request_.terms.empty() &&
        bound_.order_by().empty() && core_.quantifier != SelectQuantifier::Distinct &&
        (!core_.aggregate.has_value() || core_.aggregate->group_by.empty());
    SourceMask ready = 0;
    for (std::size_t level = 0; level < plan_.level_count; ++level) {
      auto& loop = plan_.loops[plan_.selected[level]];
      const BoundSourceKind source_kind = core_.table_sources[loop.source_position].kind;
      auto* index = std::get_if<IndexCandidatePlan>(&loop.payload);
      const bool reverse_loop = (plan_.reverse_mask & SourceBit(level)) != 0U ||
                                (reverse_unordered &&
                                 (source_kind == BoundSourceKind::CatalogTable ||
                                  source_kind == BoundSourceKind::SchemaTable) &&
                                 (index == nullptr || !index->node.like_blob_fallback));
      loop.direction =
          reverse_loop ? PhysicalScanDirection::Reverse : PhysicalScanDirection::Forward;
      if (index != nullptr) {
        index->node.two_pass_null_order =
            (plan_.null_order_mask & SourceBit(level)) != 0U && !index->node.range.has_value() &&
            !index->node.like_blob_fallback && !IndexHasInSource(index->node);
      }
      if (loop.published.kind == PhysicalAccessKind::AutomaticIndex) {
        if (auto finalized = CompleteAutomatic(loop, ready); !finalized.has_value()) {
          return std::unexpected(std::move(finalized.error()));
        }
      }
      if (core_.table_sources[loop.source_position].kind == BoundSourceKind::VirtualTable) {
        if (auto finalized = CompleteVirtualTable(loop, ready); !finalized.has_value()) {
          return std::unexpected(std::move(finalized.error()));
        }
        if (core_.table_sources.size() == 1U && loop.virtual_table.has_value() &&
            loop.virtual_table->order_by_consumed && !order_terms_.empty()) {
          plan_.ordered_prefix = static_cast<std::uint8_t>(
              std::min<std::size_t>(order_terms_.size(), std::numeric_limits<std::uint8_t>::max()));
        }
      }
      ready |= SourceBit(loop.source_position);
    }
    if (RequestsInputDistinct(bound_, core_, order_request_.terms.size())) {
      plan_.output_log_est -= kDistinctOutputReduction;
    }
    return std::move(plan_);
  }

 private:
  using Match = LoopConstraintMatch;

  template <typename Visitor>
  bool VisitIndexes(TableId table, Visitor&& visitor) {
    const auto indexes = bound_.catalog()->table_indexes(table);
    for (const bool replacements : {false, true}) {
      for (const IndexId id : std::views::reverse(indexes)) {
        const auto& index = bound_.catalog()->index(id);
        if ((index.conflict_action == ConflictAction::Replace) == replacements && !visitor(id)) {
          return false;
        }
      }
    }
    return true;
  }

  [[nodiscard]] LoopColumnReference IndexColumn(std::size_t position,
                                                const CatalogIndexTerm& term) const {
    const auto* column = std::get_if<ColumnId>(&term.target);
    const auto& source = core_.table_sources[position];
    const auto& table = bound_.catalog()->table(AssumePresent(source.table));
    return LoopColumnReference{
        .source_position = position,
        .column = column == nullptr || table.rowid_alias == *column ? std::nullopt
                                                                    : std::optional{*column},
    };
  }

  template <typename Visitor>
  bool VisitComparisons(Visitor&& visitor) const {
    for (std::size_t index = 0; index < terms_.size(); ++index) {
      const auto& term = terms_[index];
      if (term.comparison != nullptr && (term.left_is_column || term.right_is_column) &&
          !visitor(index, !term.left_is_column)) {
        return false;
      }
    }
    for (std::size_t index = terms_.size(); index > 0U;) {
      const auto& term = terms_[--index];
      if (term.left_is_column && term.right_is_column && !visitor(index, true)) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] std::optional<Match> ComparisonMatch(std::size_t index, bool commuted) const {
    const auto& term = terms_[index];
    const auto& comparison = *term.comparison;
    Match match{
        .constraint =
            IndexConstraintMatch{
                .key = commuted ? comparison.left : comparison.right,
                .predicate = term.predicate,
                .conjunct_position = term.conjunct_position,
            },
        .term = index,
        .prerequisites =
            (commuted ? term.left_prerequisites : term.right_prerequisites) | term.key_floor,
    };
    const auto operation =
        commuted ? ReverseComparison(comparison.comparison) : comparison.comparison;
    switch (operation) {
      case SqlComparison::Equal:
        break;
      case SqlComparison::Is:
        match.constraint.reject_null = false;
        break;
      case SqlComparison::Greater:
      case SqlComparison::GreaterEqual:
        match.constraint.kind = IndexConstraintKind::Lower;
        match.constraint.inclusive = operation == SqlComparison::GreaterEqual;
        break;
      case SqlComparison::Less:
      case SqlComparison::LessEqual:
        match.constraint.kind = IndexConstraintKind::Upper;
        match.constraint.inclusive = operation == SqlComparison::LessEqual;
        break;
      case SqlComparison::NotEqual:
      case SqlComparison::IsNot:
        return std::nullopt;
    }
    return match;
  }

  template <typename Visitor>
  bool ScanConstraints(LoopColumnReference target, const CatalogIndexTerm* index_term,
                       Visitor&& visitor, SourceMask available) {
    if (index_term != nullptr && std::holds_alternative<SchemaExpression>(index_term->target)) {
      const auto matches =
          CollectExpressionIndexMatches(bound_, core_, plan_.JoinKinds(core_.table_sources.size()),
                                        terms_, target.source_position, *index_term, available);
      for (const Match& match : matches) {
        if (!visitor(match)) {
          return false;
        }
      }
      return true;
    }
    std::array<LoopColumnReference, kMaximumEquivalentColumns> equivalent{};
    equivalent[0] = target;
    std::size_t equivalent_count = 1U;
    for (std::size_t current = 0; current < equivalent_count; ++current) {
      const bool proceed = VisitComparisons([&](std::size_t term_index, bool commuted) {
        const auto& term = terms_[term_index];
        const auto column = commuted ? term.right_column : term.left_column;
        if (column != equivalent[current] || (current != 0U && term.outer_on)) {
          return true;
        }
        const auto other = commuted ? term.left_column : term.right_column;
        if (other.has_value() && equivalent_count < equivalent.size() && term.equivalence &&
            std::ranges::find(std::span{equivalent}.first(equivalent_count), *other) ==
                std::span{equivalent}.first(equivalent_count).end()) {
          equivalent[equivalent_count++] = *other;
        }
        auto match = ComparisonMatch(term_index, commuted);
        if (!match.has_value() || (match->prerequisites & ~available) != 0U ||
            (match->prerequisites & SourceBit(equivalent[current].source_position)) != 0U ||
            (match->prerequisites & SourceBit(target.source_position)) != 0U ||
            !ConstraintCompatibleWithSource(core_, target.source_position,
                                            plan_.JoinKinds(core_.table_sources.size()), term)) {
          return true;
        }
        const auto& comparison = *term.comparison;
        const bool null_test =
            !match->constraint.reject_null && IsNullLiteral(bound_, match->constraint.key);
        if (index_term != nullptr && !null_test) {
          const auto& table =
              bound_.catalog()->table(*core_.table_sources[target.source_position].table);
          const auto* index_column = std::get_if<ColumnId>(&index_term->target);
          const TypeAffinity affinity = index_column != nullptr
                                            ? table.columns[index_column->value].affinity
                                            : TypeAffinity::Integer;
          if (!IndexAffinityMatches(comparison.affinity, affinity) ||
              !CatalogNamesEqual(bound_.collations()[comparison.collation.value()].name,
                                 index_term->collation_name)) {
            return true;
          }
        }
        match->transitive = current != 0U;
        return visitor(*match);
      });
      if (!proceed) {
        return false;
      }
      for (std::size_t term_index = 0; term_index < terms_.size(); ++term_index) {
        const auto& term = terms_[term_index];
        if (term.between == nullptr || !term.left_is_column ||
            term.left_column != equivalent[current] || (current != 0U && term.outer_on)) {
          continue;
        }
        const SourceMask prerequisites =
            term.left_prerequisites | term.right_prerequisites | term.key_floor;
        if ((prerequisites & ~available) != 0U ||
            (prerequisites & SourceBit(equivalent[current].source_position)) != 0U ||
            (prerequisites & SourceBit(target.source_position)) != 0U ||
            !ConstraintCompatibleWithSource(core_, target.source_position,
                                            plan_.JoinKinds(core_.table_sources.size()), term)) {
          continue;
        }
        const BoundBetweenExpression& between = *term.between;
        if (index_term != nullptr) {
          const auto& table =
              bound_.catalog()->table(*core_.table_sources[target.source_position].table);
          const auto* index_column = std::get_if<ColumnId>(&index_term->target);
          const TypeAffinity affinity = index_column != nullptr
                                            ? table.columns[index_column->value].affinity
                                            : TypeAffinity::Integer;
          if (!IndexAffinityMatches(between.low_affinity, affinity) ||
              !IndexAffinityMatches(between.high_affinity, affinity) ||
              !CatalogNamesEqual(bound_.collations()[between.low_collation.value()].name,
                                 index_term->collation_name) ||
              !CatalogNamesEqual(bound_.collations()[between.high_collation.value()].name,
                                 index_term->collation_name)) {
            continue;
          }
        }
        const Match match{
            .constraint =
                IndexConstraintMatch{
                    .kind = IndexConstraintKind::Between,
                    .key = between.low,
                    .upper_key = between.high,
                    .predicate = term.predicate,
                    .conjunct_position = term.conjunct_position,
                    .inclusive = true,
                },
            .term = term_index,
            .prerequisites = prerequisites,
            .transitive = current != 0U,
        };
        if (!visitor(match)) {
          return false;
        }
      }
      if (index_term != nullptr) {
        const auto& table =
            bound_.catalog()->table(*core_.table_sources[target.source_position].table);
        const auto* index_column = std::get_if<ColumnId>(&index_term->target);
        if (index_column != nullptr &&
            table.columns[index_column->value].affinity == TypeAffinity::Text) {
          for (std::size_t term_index = 0; term_index < terms_.size(); ++term_index) {
            const auto& term = terms_[term_index];
            if (!term.like_prefix.has_value() || term.like_prefix->column != equivalent[current] ||
                (current != 0U && term.outer_on)) {
              continue;
            }
            const SourceMask prerequisites = term.key_floor;
            if ((prerequisites & ~available) != 0U ||
                (prerequisites & SourceBit(equivalent[current].source_position)) != 0U ||
                (prerequisites & SourceBit(target.source_position)) != 0U ||
                !ConstraintCompatibleWithSource(core_, target.source_position,
                                                plan_.JoinKinds(core_.table_sources.size()),
                                                term)) {
              continue;
            }
            const LikePrefixConstraint& lp = *term.like_prefix;
            const std::string_view required_collation = lp.nocase ? "NOCASE" : "BINARY";
            if (!CatalogNamesEqual(index_term->collation_name, required_collation)) {
              continue;
            }
            if (!table.strict && index_term->order != SortOrder::Ascending) {
              continue;
            }
            const Match match{
                .constraint =
                    IndexConstraintMatch{
                        .kind = IndexConstraintKind::LikePrefix,
                        .predicate = term.predicate,
                        .conjunct_position = term.conjunct_position,
                        .inclusive = true,
                        .lower_text = lp.lower_prefix,
                        .upper_text = lp.upper_prefix,
                    },
                .term = term_index,
                .prerequisites = prerequisites,
                .transitive = current != 0U,
            };
            if (!visitor(match)) {
              return false;
            }
          }
        }
      }
      const auto joins = plan_.JoinKinds(core_.table_sources.size());
      const bool outer_in_barrier = SourceJoinPreservesLeft(joins[target.source_position]) ||
                                    SourceJoinPreservesRight(joins[target.source_position]) ||
                                    SourceIsLeftOfRightJoin(joins, target.source_position);
      for (std::size_t term_index = 0; !outer_in_barrier && term_index < terms_.size();
           ++term_index) {
        const auto& term = terms_[term_index];
        if (!term.in_list.has_value() || term.in_list->column != equivalent[current] ||
            (current != 0U && term.outer_on)) {
          continue;
        }
        const InListConstraint& in = *term.in_list;
        const SourceMask prerequisites = in.rhs_prerequisites | term.key_floor;
        if ((prerequisites & ~available) != 0U ||
            (prerequisites & SourceBit(equivalent[current].source_position)) != 0U ||
            (prerequisites & SourceBit(target.source_position)) != 0U ||
            !ConstraintCompatibleWithSource(core_, target.source_position, joins, term)) {
          continue;
        }
        const std::string_view coll_name =
            in.collation.value() < bound_.collations().size()
                ? std::string_view{bound_.collations()[in.collation.value()].name}
                : std::string_view{"BINARY"};
        if (index_term != nullptr) {
          const auto& table =
              bound_.catalog()->table(*core_.table_sources[target.source_position].table);
          const auto* index_column = std::get_if<ColumnId>(&index_term->target);
          const TypeAffinity affinity = index_column != nullptr
                                            ? table.columns[index_column->value].affinity
                                            : TypeAffinity::Integer;
          if (!IndexAffinityMatches(in.affinity, affinity) ||
              !CatalogNamesEqual(coll_name, index_term->collation_name)) {
            continue;
          }
        } else if (!IndexAffinityMatches(in.affinity, TypeAffinity::Integer)) {
          continue;
        }
        const Match match{
            .constraint =
                IndexConstraintMatch{
                    .kind = IndexConstraintKind::InList,
                    .predicate = term.predicate,
                    .conjunct_position = term.conjunct_position,
                    .reject_null = true,
                    .in_source =
                        PhysicalInKeySource{
                            .values = in.values,
                            .subquery = in.subquery,
                            .affinity = in.affinity,
                            .collation_name = coll_name,
                        },
                },
            .term = term_index,
            .prerequisites = prerequisites,
            .transitive = current != 0U,
        };
        if (!visitor(match)) {
          return false;
        }
      }
    }
    return true;
  }

  [[nodiscard]] PhysicalIndexEquality Equality(const CatalogIndexTerm& column,
                                               const SourceInfo& source, const Match& match) const {
    const auto* id = std::get_if<ColumnId>(&column.target);
    const CatalogTable& table = bound_.catalog()->table(AssumePresent(source.table));
    const TypeAffinity affinity = IndexTermAffinity(*bound_.catalog(), table, column);
    return PhysicalIndexEquality{
        .column = id != nullptr ? *id : ColumnId{},
        .is_expression = id == nullptr,
        .key = match.constraint.key,
        .predicate = match.constraint.predicate,
        .conjunct_position = match.constraint.conjunct_position,
        .origin = terms_[match.term].origin,
        .affinity = affinity,
        .collation_name = column.collation_name,
        .order = column.order,
        .reject_null = match.constraint.reject_null,
        .probe_affinity = IndexProbeAffinity(bound_, match.constraint.key, affinity),
    };
  }

  [[nodiscard]] PhysicalRangeBound RangeBound(const Match& match,
                                              TypeAffinity affinity = TypeAffinity::Numeric) const {
    return PhysicalRangeBound{
        .key = match.constraint.key,
        .predicate = match.constraint.predicate,
        .conjunct_position = match.constraint.conjunct_position,
        .origin = terms_[match.term].origin,
        .inclusive = match.constraint.inclusive,
        .probe_affinity = IndexProbeAffinity(bound_, match.constraint.key, affinity),
    };
  }

  [[nodiscard]] IndexCandidatePlan IndexTemplate(std::size_t position, IndexId id) const {
    const auto& declaration = core_.table_sources[position];
    const auto& table = bound_.catalog()->table(AssumePresent(declaration.table));
    const auto& index = bound_.catalog()->index(id);
    return IndexCandidatePlan{
        .node =
            PhysicalIndexScanNode{
                .core_index = core_index_,
                .source = declaration.id,
                .table = AssumePresent(declaration.table),
                .table_root_page = table.root_page,
                .index = id,
                .index_root_page = index.root_page,
            },
        .selected_terms = std::vector<bool>(terms_.size(), false),
    };
  }

  void SetCovering(IndexCandidatePlan& candidate, const SourceInfo& source) const {
    const auto joins = plan_.JoinKinds(core_.table_sources.size());
    const auto pos = SourcePosition(core_.table_sources, source.id);
    const bool allow_expr_sub = !pos.has_value() || !(SourceJoinPreservesLeft(joins[*pos]) ||
                                                      SourceJoinPreservesRight(joins[*pos]) ||
                                                      SourceIsLeftOfRightJoin(joins, *pos));
    candidate.node.covering = IsCoveringIndex(
        bound_, source.id, bound_.catalog()->table(AssumePresent(source.table)),
        bound_.catalog()->index(candidate.node.index), terms_, candidate.selected_terms, &core_,
        &candidate.node.covering_expressions, allow_expr_sub);
  }

  [[nodiscard]] bool TryShortcut() {
    const auto& declaration = core_.table_sources[0];
    const SourceInfo source = ResolveTableSource(bound_, declaration);
    if (!source.rowid_eligible && !source.table.has_value()) {
      return false;
    }
    const BoundTableSource& first_decl = core_.table_sources.front();
    if (source.rowid_eligible && !first_decl.indexed_by.has_value()) {
      ScanConstraints(
          LoopColumnReference{}, nullptr,
          [&](const Match& match) {
            if (match.constraint.kind != IndexConstraintKind::Equality ||
                (!match.constraint.reject_null && IsNullLiteral(bound_, match.constraint.key))) {
              return true;
            }
            plan_.loops.push_back(ReadAccessCandidate{
                .published = AccessPathCandidate{.kind = PhysicalAccessKind::RowIdLookup,
                                                 .cost = RowIdCost(source.estimated_rows, true)},
                .payload = RowIdCandidatePlan{.key = match.constraint.key,
                                              .selected_term = match.term,
                                              .constraint = terms_[match.term]},
                .single_row_shortcut = true,
                .transitive = match.transitive,
            });
            return false;
          },
          0);
    }
    if (!plan_.loops.empty() || !source.table.has_value() || first_decl.not_indexed) {
      return !plan_.loops.empty();
    }
    VisitIndexes(*source.table, [&](IndexId id) {
      if (first_decl.indexed_by.has_value() && *first_decl.indexed_by != id) {
        return true;
      }
      const auto& index = bound_.catalog()->index(id);
      const auto& table = bound_.catalog()->table(*source.table);
      if (!index.unique || index.key_term_count > kShortcutIndexTermLimit ||
          !IsSupportedIndexShape(bound_, table, index) ||
          (index.partial_predicate.has_value() &&
           !PartialIndexImpliedByTerms(
               bound_, core_, 0U, plan_.JoinKinds(core_.table_sources.size()), terms_, index))) {
        return true;
      }
      IndexCandidatePlan candidate = IndexTemplate(0U, id);
      bool transitive = false;
      for (std::size_t column = 0; column < index.key_term_count; ++column) {
        bool found = false;
        ScanConstraints(
            IndexColumn(0U, index.terms[column]), &index.terms[column],
            [&](const Match& match) {
              if (match.constraint.kind != IndexConstraintKind::Equality ||
                  (!match.constraint.reject_null &&
                   (!index.unique_not_null || IsNullLiteral(bound_, match.constraint.key)))) {
                return true;
              }
              candidate.node.equalities.push_back(Equality(index.terms[column], source, match));
              candidate.selected_terms[match.term] = true;
              transitive = transitive || match.transitive;
              found = true;
              return false;
            },
            0);
        if (!found) {
          return true;
        }
      }
      SetCovering(candidate, source);
      plan_.loops.push_back(ReadAccessCandidate{
          .published = PublishIndexCandidate(bound_, source, candidate, true),
          .payload = std::move(candidate),
          .single_row_shortcut = true,
          .transitive = transitive,
      });
      return false;
    });
    return !plan_.loops.empty();
  }

  void AdjustOutput(ReadAccessCandidate& loop, LogEst table_rows) const {
    if (core_.table_sources.size() <= 1U && !adjust_output_) {
      return;
    }
    LogEst reduction = 0;
    const SourceMask self = SourceBit(loop.source_position);
    const SourceMask allowed = loop.prerequisites | self;
    for (std::size_t term = 0; term < terms_.size(); ++term) {
      const auto& predicate = terms_[term];
      if ((predicate.prerequisites & ~allowed) != 0U || (predicate.prerequisites & self) == 0U ||
          LoopUsesTerm(loop, term)) {
        continue;
      }
      auto& output = loop.published.cost.output_log_est;
      if (predicate.truth_probability <= 0) {
        output += predicate.truth_probability;
      } else {
        --output;
        const auto& pred_payload =
            bound_.expression(TransparentPredicateId(bound_, predicate.predicate)).payload;
        if (const auto* comparison = std::get_if<BoundComparisonExpression>(&pred_payload);
            comparison != nullptr) {
          if (comparison->comparison == SqlComparison::Equal ||
              comparison->comparison == SqlComparison::Is) {
            reduction =
                std::max<LogEst>(reduction, IsSmallIntegerKey(bound_, comparison->right) ? 10 : 20);
          } else if (comparison->comparison == SqlComparison::Less ||
                     comparison->comparison == SqlComparison::LessEqual ||
                     comparison->comparison == SqlComparison::Greater ||
                     comparison->comparison == SqlComparison::GreaterEqual) {
            reduction = std::max<LogEst>(reduction, kRangeReduction / 2);
          }
        } else if (predicate.like_prefix.has_value() ||
                   (std::holds_alternative<BoundBetweenExpression>(pred_payload) &&
                    !std::get<BoundBetweenExpression>(pred_payload).negated)) {
          reduction = std::max<LogEst>(reduction, kRangeReduction);
        } else if (const auto* in = std::get_if<BoundInExpression>(&pred_payload);
                   in != nullptr && !in->negated && !in->query.has_value() && !in->values.empty()) {
          const LogEst in_red = std::max<LogEst>(0, 20 - ToLogEst(in->values.size()));
          reduction = std::max<LogEst>(reduction, in_red);
        }
      }
    }
    loop.published.cost.output_log_est =
        std::min(loop.published.cost.output_log_est, table_rows - reduction);
  }

  [[nodiscard]] LogEst PrefixEstimate(const CatalogIndex& index, const SourceInfo& source,
                                      std::size_t prefix) const {
    if (prefix == 0U) {
      return ToLogEst(IndexCardinality(index, source.estimated_rows));
    }
    if (index.statistics.has_stat1 && prefix < index.statistics.rows_per_prefix.size()) {
      return ToLogEst(index.statistics.rows_per_prefix[prefix]);
    }
    return index.unique && prefix == index.key_term_count ? 0 : DefaultPrefixLogEst(prefix);
  }

  [[nodiscard]] LogEst RangeEstimate(LogEst input, const std::optional<PhysicalRangeBound>& lower,
                                     const std::optional<PhysicalRangeBound>& upper) const {
    LogEst estimate = input;
    const auto probability = [&](const PhysicalRangeBound& bound) {
      return PredicateTruthProbability(bound_, bound.predicate);
    };
    if (lower.has_value() && upper.has_value() && lower->predicate == upper->predicate) {
      const LogEst truth = probability(*lower);
      estimate += truth <= 0 ? truth : -3 * kRangeReduction;
    } else {
      if (lower.has_value()) {
        const LogEst truth = probability(*lower);
        estimate += truth <= 0 ? truth : -kRangeReduction;
      }
      if (upper.has_value()) {
        const LogEst truth = probability(*upper);
        estimate += truth <= 0 ? truth : -kRangeReduction;
      }
      if (lower.has_value() && upper.has_value() && probability(*lower) > 0 &&
          probability(*upper) > 0) {
        estimate -= kRangeReduction;
      }
    }
    return std::min(
        input - static_cast<LogEst>(lower.has_value()) - static_cast<LogEst>(upper.has_value()),
        std::max(estimate, kMinimumRangeOutput));
  }

  [[nodiscard]] BoundExpressionId OrderExpression(const BoundOrderingTerm& term) const {
    return term.result_column.has_value() && *term.result_column < core_.result_columns.size()
               ? core_.result_columns[*term.result_column].expression
               : term.expression;
  }

  [[nodiscard]] bool OrderTermFixed(const BoundOrderingTerm& order, const ReadAccessCandidate& loop,
                                    SourceMask ready) {
    const BoundExpressionId expression = OrderExpression(order);
    const auto column = LoopColumnOf(bound_, core_, expression);
    if (!column.has_value()) {
      const auto* index_plan = std::get_if<IndexCandidatePlan>(&loop.payload);
      if (index_plan == nullptr) {
        return false;
      }
      const CatalogIndex& index = bound_.catalog()->index(index_plan->node.index);
      const BoundTableSource& decl = core_.table_sources[loop.source_position];
      const std::string_view order_coll = bound_.collations()[order.collation.value()].name;
      for (std::size_t i = 0U; i < index_plan->node.equalities.size() && i < index.terms.size();
           ++i) {
        const PhysicalIndexEquality& eq = index_plan->node.equalities[i];
        if (!eq.is_expression || eq.in_source.has_value()) {
          continue;
        }
        const auto* schema_expr = std::get_if<SchemaExpression>(&index.terms[i].target);
        if (schema_expr == nullptr || !BoundExpressionMatchesIndexExpression(
                                          bound_, decl.id, index.table, *schema_expr, expression)) {
          continue;
        }
        const bool null_test = !eq.reject_null && IsNullLiteral(bound_, eq.key);
        const TypeAffinity operand = bound_.expression(eq.key).properties.affinity;
        const TypeAffinity indexed = bound_.expression(expression).properties.affinity;
        if (!null_test && (!CatalogNamesEqual(eq.collation_name, order_coll) ||
                           (operand != TypeAffinity::None && operand != indexed))) {
          continue;
        }
        return true;
      }
      return false;
    }
    if (column->source_position != loop.source_position) {
      return false;
    }
    bool fixed = false;
    ScanConstraints(
        *column, nullptr,
        [&](const Match& match) {
          if (match.constraint.kind != IndexConstraintKind::Equality) {
            return true;
          }
          const auto& comparison = std::get<BoundComparisonExpression>(
              bound_.expression(TransparentPredicateId(bound_, terms_[match.term].predicate))
                  .payload);
          const TypeAffinity operand = bound_.expression(match.constraint.key).properties.affinity;
          const TypeAffinity indexed = bound_.expression(expression).properties.affinity;
          const bool null_test =
              !match.constraint.reject_null && IsNullLiteral(bound_, match.constraint.key);
          if (column->column.has_value() && !null_test &&
              (!CatalogNamesEqual(bound_.collations()[comparison.collation.value()].name,
                                  bound_.collations()[order.collation.value()].name) ||
               (operand != TypeAffinity::None && operand != indexed))) {
            return true;
          }
          fixed = true;
          return false;
        },
        ready);
    return fixed;
  }

  [[nodiscard]] bool IsOneRowLoop(const ReadAccessCandidate& loop) const {
    if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&loop.payload); rowid != nullptr) {
      return !rowid->in_source.has_value();
    }
    const auto* index = std::get_if<IndexCandidatePlan>(&loop.payload);
    return index != nullptr && IsOneRowIndexLookup(bound_, index->node);
  }

  [[nodiscard]] WherePathOrder PathSatisfiesOrder(std::span<const std::size_t> prefix,
                                                  std::size_t last, PathOrderScope scope) {
    WherePathOrder result{.prefix = std::nullopt};
    SourceMask satisfied = 0;
    const SourceMask complete = (SourceMask{1} << order_terms_.size()) - 1U;
    SourceMask distinct_sources = 0;
    SourceMask ready = 0;
    bool order_distinct = true;
    for (std::size_t depth = 0; order_distinct && satisfied != complete && depth <= prefix.size();
         ++depth) {
      const auto& loop = plan_.loops[depth == prefix.size() ? last : prefix[depth]];
      if (scope == PathOrderScope::InnermostLoop && depth < prefix.size()) {
        ready |= SourceBit(loop.source_position);
        continue;
      }
      for (std::size_t term = 0; term < order_terms_.size(); ++term) {
        const SourceMask bit = SourceMask{1} << term;
        if ((satisfied & bit) == 0U && OrderTermFixed(order_terms_[term], loop, ready)) {
          satisfied |= bit;
        }
      }
      const auto* index_plan = std::get_if<IndexCandidatePlan>(&loop.payload);
      if (!IsOneRowLoop(loop)) {
        const SourceInfo source =
            ResolveTableSource(bound_, core_.table_sources[loop.source_position]);
        const CatalogIndex* index =
            index_plan != nullptr ? &bound_.catalog()->index(index_plan->node.index) : nullptr;
        if (loop.published.kind == PhysicalAccessKind::AutomaticIndex ||
            (index == nullptr && !source.rowid_eligible) ||
            (index != nullptr && index->statistics.unordered)) {
          result.prefix = std::uint8_t{0};
          return result;
        }
        const std::size_t columns = index != nullptr ? index->terms.size() : 1U;
        const std::size_t equalities =
            index_plan != nullptr ? index_plan->node.equalities.size() : 0U;
        if (index != nullptr) {
          order_distinct = index->unique;
        }
        std::optional<bool> reverse;
        bool matched_rowid = false;
        for (std::size_t position = 0; position < columns; ++position) {
          if (position < equalities &&
              !index_plan->node.equalities[position].in_source.has_value()) {
            if (!index_plan->node.equalities[position].reject_null) {
              order_distinct = false;
            }
            continue;
          }
          const bool is_expr_term = index != nullptr && std::holds_alternative<SchemaExpression>(
                                                            index->terms[position].target);
          const LoopColumnReference available =
              index != nullptr ? IndexColumn(loop.source_position, index->terms[position])
                               : LoopColumnReference{.source_position = loop.source_position};
          const CatalogColumn* column =
              !is_expr_term && available.column.has_value()
                  ? &bound_.catalog()->table(*source.table).columns[available.column->value]
                  : nullptr;
          if (is_expr_term ||
              (column != nullptr && !column->effective_not_null_conflict.has_value())) {
            order_distinct = false;
          }
          std::size_t requested = 0;
          while (requested < order_terms_.size() &&
                 (satisfied & (SourceMask{1} << requested)) != 0U) {
            ++requested;
          }
          bool match = requested < order_terms_.size();
          if (match) {
            const auto& order = order_terms_[requested];
            if (is_expr_term) {
              const auto& schema_expr = std::get<SchemaExpression>(index->terms[position].target);
              match = BoundExpressionMatchesIndexExpression(bound_, source.id, *source.table,
                                                            schema_expr, OrderExpression(order)) &&
                      CatalogNamesEqual(bound_.collations()[order.collation.value()].name,
                                        index->terms[position].collation_name);
            } else {
              const auto needed = LoopColumnOf(bound_, core_, OrderExpression(order));
              match = needed.has_value() && *needed == available;
              if (match && column != nullptr) {
                match = CatalogNamesEqual(bound_.collations()[order.collation.value()].name,
                                          index->terms[position].collation_name);
              }
            }
            if (match) {
              const bool backwards =
                  (index != nullptr && index->terms[position].order == SortOrder::Descending) !=
                  (order.order == SortOrder::Descending);
              if (backwards && index_plan != nullptr && index_plan->node.like_blob_fallback) {
                match = false;
              } else if (reverse.has_value()) {
                match = *reverse == backwards;
              } else {
                reverse = backwards;
                if (backwards) {
                  result.reverse_mask |= SourceBit(depth);
                }
              }
            }
            if (match && index != nullptr) {
              const auto natural = order.order == SortOrder::Descending ? BoundNullPlacement::Last
                                                                        : BoundNullPlacement::First;
              if (order.null_placement != natural) {
                match = position == equalities && !index_plan->node.like_blob_fallback &&
                        !IndexHasInSource(index_plan->node);
                if (match) {
                  result.null_order_mask |= SourceBit(depth);
                }
              }
            }
          }
          if (!match) {
            if (position == 0U || (index != nullptr && position < index->key_term_count)) {
              order_distinct = false;
            }
            break;
          }
          matched_rowid = matched_rowid || (!is_expr_term && !available.column.has_value());
          satisfied |= SourceMask{1} << requested;
        }
        order_distinct = order_distinct || matched_rowid;
      }
      if (order_distinct) {
        distinct_sources |= SourceBit(loop.source_position);
        for (std::size_t term = 0; term < order_terms_.size(); ++term) {
          const SourceMask bit = SourceMask{1} << term;
          if ((satisfied & bit) != 0U) {
            continue;
          }
          const auto expression = OrderExpression(order_terms_[term]);
          const auto dependencies = ExpressionSourceMask(bound_, core_.table_sources, expression);
          if (dependencies.has_value() && (*dependencies & ~distinct_sources) == 0U &&
              (*dependencies != 0U || IsOrderingConstant(bound_, expression))) {
            satisfied |= bit;
          }
        }
      }
      ready |= SourceBit(loop.source_position);
    }
    if (satisfied == complete) {
      result.prefix = static_cast<std::uint8_t>(order_terms_.size());
    } else if (!order_distinct) {
      std::uint8_t count = 0;
      while (count < order_terms_.size() && (satisfied & (SourceMask{1} << count)) != 0U) {
        ++count;
      }
      result.prefix = count;
    }
    return result;
  }

  [[nodiscard]] std::optional<LogEst> FixedLimitEstimate() const {
    const BoundLimit* limit = order_request_.syntax_limit;
    if (limit == nullptr) {
      return std::nullopt;
    }
    const auto count = BoundExpressionIntegerLiteralValue(bound_.expressions(), limit->limit);
    if (!count.has_value() || *count <= 0) {
      return std::nullopt;
    }
    const LogEst estimate = ToLogEst(static_cast<std::uint64_t>(*count));
    return estimate < kDefaultSelectRows ? std::optional{estimate} : std::nullopt;
  }

  [[nodiscard]] LogEst SortingCost(std::span<const BoundOrderingTerm> unsorted_order,
                                   LogEst rows) const {
    constexpr std::size_t kColumnWidthPadding = 59;
    constexpr std::size_t kColumnsPerWidthUnit = 30;
    LogEst cost =
        rows + ToLogEst((core_.result_columns.size() + kColumnWidthPadding) / kColumnsPerWidthUnit);
    const std::size_t prefix = order_terms_.size() - unsorted_order.size();
    if (prefix != 0U) {
      constexpr std::size_t kPercent = 100;
      cost += ToLogEst((order_terms_.size() - prefix) * kPercent / order_terms_.size()) -
              kPartialSortPercentScale;
    }
    if (const auto limit = FixedLimitEstimate(); limit.has_value()) {
      cost += kLogEstScale;
      if (prefix != 0U) {
        constexpr LogEst kPartialLimitSortBias = 6;
        cost += kPartialLimitSortBias;
      }
      rows = std::min(rows, *limit);
    } else if (RequestsInputDistinct(bound_, core_, order_request_.terms.size()) &&
               rows > kLogEstScale) {
      rows -= kLogEstScale;
    }
    return cost + LogEstLogarithm(rows);
  }

  void ProtectSelectedSearches() {
    for (std::size_t level = 0; level < plan_.level_count; ++level) {
      const auto& selected = plan_.loops[plan_.selected[level]];
      if (selected.published.kind != PhysicalAccessKind::RowIdLookup &&
          !(selected.published.kind == PhysicalAccessKind::IndexScan &&
            selected.published.equality_term_count != 0U)) {
        break;
      }
      for (auto& loop : plan_.loops) {
        if (loop.source_position == selected.source_position &&
            loop.published.kind != PhysicalAccessKind::AutomaticIndex &&
            LoopTermCount(loop) == 0U) {
          loop.prerequisites = std::numeric_limits<SourceMask>::max();
        }
      }
    }
  }

  bool AddIndexTerms(ReadAccessCandidate& loop, const SourceInfo& source, LogEst input) {
    auto& candidate = std::get<IndexCandidatePlan>(loop.payload);
    const auto& index = bound_.catalog()->index(candidate.node.index);
    const std::size_t column = candidate.node.equalities.size();
    if (column >= index.key_term_count ||
        (candidate.node.range.has_value() && candidate.node.range->upper.has_value())) {
      return true;
    }
    return ScanConstraints(
        IndexColumn(loop.source_position, index.terms[column]), &index.terms[column],
        [&](const Match& match) {
          const bool equality = match.constraint.kind == IndexConstraintKind::Equality;
          const bool in_list = match.constraint.kind == IndexConstraintKind::InList;
          const bool between = match.constraint.kind == IndexConstraintKind::Between;
          const bool like_prefix = match.constraint.kind == IndexConstraintKind::LikePrefix;
          if ((candidate.node.range.has_value() &&
               (equality || in_list || like_prefix ||
                match.constraint.kind != IndexConstraintKind::Upper)) ||
              ((!equality && !in_list) && index.statistics.unordered) ||
              (in_list &&
               (IndexHasInSource(candidate.node) || !match.constraint.in_source.has_value())) ||
              (like_prefix && IndexHasInSource(candidate.node))) {
            return true;
          }
          const auto* column_ptr = std::get_if<ColumnId>(&index.terms[column].target);
          const bool is_expr_term = column_ptr == nullptr;
          if (!is_expr_term && equality && !match.constraint.reject_null &&
              IsNullLiteral(bound_, match.constraint.key) &&
              bound_.catalog()
                  ->table(*source.table)
                  .columns[column_ptr->value]
                  .effective_not_null_conflict.has_value()) {
            return true;
          }
          const SourceMask previous_prerequisites = loop.prerequisites;
          const bool previous_transitive = loop.transitive;
          const bool previously_selected = candidate.selected_terms[match.term];
          const bool previous_like_blob_fallback = candidate.node.like_blob_fallback;
          loop.prerequisites |= match.prerequisites;
          if (!like_prefix && (!in_list || !match.transitive)) {
            candidate.selected_terms[match.term] = true;
          }
          LogEst output = input;
          if (equality || in_list) {
            PhysicalIndexEquality eq = Equality(index.terms[column], source, match);
            if (in_list) {
              eq.in_source = match.constraint.in_source;
              eq.reject_null = true;
              eq.probe_affinity = match.constraint.in_source->affinity;
            }
            candidate.node.equalities.push_back(std::move(eq));
            loop.transitive = loop.transitive || match.transitive;
            const LogEst truth = terms_[match.term].truth_probability;
            output += truth <= 0 ? truth
                                 : PrefixEstimate(index, source, column + 1U) -
                                       PrefixEstimate(index, source, column);
            if (in_list) {
              output = std::min(
                  input, output + EstimateInKeyCountLogEst(bound_, *match.constraint.in_source));
            } else if (!match.constraint.reject_null &&
                       IsNullLiteral(bound_, match.constraint.key) && truth > 0) {
              output += kLogEstScale;
            }
          } else {
            if (!candidate.node.range.has_value()) {
              candidate.node.range = PhysicalIndexRange{
                  .column = column_ptr != nullptr ? *column_ptr : ColumnId{},
                  .is_expression = is_expr_term,
                  .affinity =
                      IndexTermAffinity(*bound_.catalog(), bound_.catalog()->table(*source.table),
                                        index.terms[column]),
                  .collation_name = index.terms[column].collation_name,
                  .order = index.terms[column].order,
              };
            }
            if (between) {
              Match lower_match = match;
              lower_match.constraint.kind = IndexConstraintKind::Lower;
              Match upper_match = match;
              upper_match.constraint.kind = IndexConstraintKind::Upper;
              upper_match.constraint.key = match.constraint.upper_key;
              candidate.node.range->lower = RangeBound(lower_match, candidate.node.range->affinity);
              candidate.node.range->upper = RangeBound(upper_match, candidate.node.range->affinity);
            } else if (like_prefix) {
              candidate.node.range->lower = PhysicalRangeBound{
                  .key = BoundExpressionId{0},
                  .predicate = match.constraint.predicate,
                  .conjunct_position = match.constraint.conjunct_position,
                  .origin = terms_[match.term].origin,
                  .inclusive = true,
                  .probe_affinity = TypeAffinity::Text,
                  .synthetic_text_key = match.constraint.lower_text,
              };
              candidate.node.range->upper = PhysicalRangeBound{
                  .key = BoundExpressionId{0},
                  .predicate = match.constraint.predicate,
                  .conjunct_position = match.constraint.conjunct_position,
                  .origin = terms_[match.term].origin,
                  .inclusive = false,
                  .probe_affinity = TypeAffinity::Text,
                  .synthetic_text_key = match.constraint.upper_text,
              };
              candidate.node.like_blob_fallback = !bound_.catalog()->table(*source.table).strict;
            } else {
              (match.constraint.kind == IndexConstraintKind::Lower ? candidate.node.range->lower
                                                                   : candidate.node.range->upper) =
                  RangeBound(match, candidate.node.range->affinity);
            }
            output = RangeEstimate(input, candidate.node.range->lower, candidate.node.range->upper);
          }
          loop.published = PublishIndexCandidate(bound_, source, candidate, false, output);
          AdjustOutput(loop, ToLogEst(source.estimated_rows));
          bool proceed = InsertWhereLoop(plan_, loop, budget_);
          if (proceed &&
              (!candidate.node.range.has_value() || !candidate.node.range->upper.has_value())) {
            proceed = AddIndexTerms(loop, source, (equality || in_list) ? output : input);
          }
          if (equality || in_list) {
            candidate.node.equalities.pop_back();
          } else if (!between && !like_prefix &&
                     match.constraint.kind == IndexConstraintKind::Upper &&
                     candidate.node.range->lower.has_value()) {
            candidate.node.range->upper.reset();
          } else {
            candidate.node.range.reset();
          }
          candidate.node.like_blob_fallback = previous_like_blob_fallback;
          candidate.selected_terms[match.term] = previously_selected;
          loop.prerequisites = previous_prerequisites;
          loop.transitive = previous_transitive;
          return proceed;
        },
        AllSources(core_.table_sources.size()) & ~SourceBit(loop.source_position));
  }

  bool AddRowIdTerms(std::size_t position, const SourceInfo& source, SourceMask prerequisites) {
    const SourceMask available = AllSources(core_.table_sources.size()) & ~SourceBit(position);
    return ScanConstraints(
        LoopColumnReference{.source_position = position}, nullptr,
        [&](const Match& match) {
          if (match.constraint.kind == IndexConstraintKind::Between) {
            Match lower_match = match;
            lower_match.constraint.kind = IndexConstraintKind::Lower;
            Match upper_match = match;
            upper_match.constraint.kind = IndexConstraintKind::Upper;
            upper_match.constraint.key = match.constraint.upper_key;
            return AddRowIdRange(position, source, prerequisites, lower_match, upper_match);
          }
          if (match.constraint.kind == IndexConstraintKind::InList) {
            if (!match.constraint.in_source.has_value()) {
              return true;
            }
            const LogEst n_keys = EstimateInKeyCountLogEst(bound_, *match.constraint.in_source);
            const AccessPathCost single = RowIdCost(source.estimated_rows);
            ReadAccessCandidate loop{
                .published =
                    AccessPathCandidate{
                        .kind = PhysicalAccessKind::RowIdLookup,
                        .cost =
                            AccessPathCost{
                                .setup_log_est = n_keys + kLogEstScale,
                                .run_log_est = single.run_log_est + n_keys,
                                .output_log_est = std::min(ToLogEst(source.estimated_rows), n_keys),
                            },
                    },
                .payload =
                    RowIdCandidatePlan{
                        .key = BoundExpressionId{0},
                        .selected_term = match.term,
                        .constraint = terms_[match.term],
                        .in_source = match.constraint.in_source,
                    },
                .source_position = position,
                .prerequisites = prerequisites | match.prerequisites,
                .sort_index = order_candidates_ ? 1U : 0U,
                .transitive = match.transitive,
            };
            AdjustOutput(loop, ToLogEst(source.estimated_rows));
            return InsertWhereLoop(plan_, loop, budget_);
          }
          if (match.constraint.kind != IndexConstraintKind::Equality) {
            if (!AddRowIdRange(position, source, prerequisites, match, std::nullopt)) {
              return false;
            }
            if (match.constraint.kind != IndexConstraintKind::Lower) {
              return true;
            }
            return ScanConstraints(
                LoopColumnReference{.source_position = position}, nullptr,
                [&](const Match& upper) {
                  return upper.constraint.kind != IndexConstraintKind::Upper ||
                         AddRowIdRange(position, source, prerequisites, match, upper);
                },
                available);
          }
          if (!match.constraint.reject_null && IsNullLiteral(bound_, match.constraint.key)) {
            return true;
          }
          ReadAccessCandidate loop{
              .published = AccessPathCandidate{.kind = PhysicalAccessKind::RowIdLookup,
                                               .cost = RowIdCost(source.estimated_rows)},
              .payload = RowIdCandidatePlan{.key = match.constraint.key,
                                            .selected_term = match.term,
                                            .constraint = terms_[match.term]},
              .source_position = position,
              .prerequisites = prerequisites | match.prerequisites,
              .sort_index = order_candidates_ ? 1U : 0U,
              .transitive = match.transitive,
          };
          AdjustOutput(loop, ToLogEst(source.estimated_rows));
          return InsertWhereLoop(plan_, loop, budget_);
        },
        available);
  }

  bool AddRowIdRange(std::size_t position, const SourceInfo& source, SourceMask prerequisites,
                     const Match& first, const std::optional<Match>& second) {
    RowIdRangeCandidatePlan range{
        .node =
            PhysicalRowIdRangeNode{
                .core_index = core_index_,
                .source = source.id,
                .source_kind = source.source_kind,
                .table = source.table,
                .root_page = source.root_page,
            },
        .selected_terms = std::vector<bool>(terms_.size(), false),
    };
    const auto add = [&](const Match& match) {
      (match.constraint.kind == IndexConstraintKind::Lower ? range.node.lower : range.node.upper) =
          RangeBound(match);
      range.selected_terms[match.term] = true;
    };
    add(first);
    if (second.has_value()) {
      add(*second);
    }
    const LogEst input = ToLogEst(source.estimated_rows);
    const LogEst output = RangeEstimate(input, range.node.lower, range.node.upper);
    ReadAccessCandidate loop{
        .published =
            AccessPathCandidate{
                .kind = PhysicalAccessKind::RowIdRange,
                .cost =
                    AccessPathCost{
                        .run_log_est =
                            AddLogEst(LogEstLogarithm(input), output + kTableScanCostBias),
                        .output_log_est = output,
                    },
                .range_bound_count = second.has_value() ? 2U : 1U,
            },
        .payload = std::move(range),
        .source_position = position,
        .prerequisites = prerequisites | first.prerequisites |
                         (second.has_value() ? second->prerequisites : SourceMask{0}),
        .sort_index = order_candidates_ ? 1U : 0U,
    };
    AdjustOutput(loop, input);
    return InsertWhereLoop(plan_, loop, budget_);
  }

  [[nodiscard]] bool GoodAutomaticColumn(const SourceInfo& source, ColumnId column) const {
    for (const IndexId id : bound_.catalog()->table_indexes(AssumePresent(source.table))) {
      const auto& index = bound_.catalog()->index(id);
      if (index.partial_predicate.has_value()) {
        continue;
      }
      for (std::size_t position = 0; position < index.key_term_count; ++position) {
        if (std::get_if<ColumnId>(&index.terms[position].target) != nullptr &&
            std::get<ColumnId>(index.terms[position].target) == column) {
          if (position == 0U ||
              (index.statistics.has_stat1 && PrefixEstimate(index, source, position + 1U) > 20)) {
            return false;
          }
          break;
        }
      }
    }
    return true;
  }

  template <typename Visitor>
  bool VisitAutomaticDrivers(std::size_t position, const SourceInfo& source, SourceMask ready,
                             Visitor&& visitor) const {
    const auto& table = bound_.catalog()->table(AssumePresent(source.table));
    return VisitComparisons([&](std::size_t term_index, bool commuted) {
      const auto& term = terms_[term_index];
      const auto column = commuted ? term.right_column : term.left_column;
      if (!column.has_value() || column->source_position != position ||
          !column->column.has_value() || table.rowid_alias == column->column ||
          !ConstraintCompatibleWithSource(core_, position,
                                          plan_.JoinKinds(core_.table_sources.size()), term)) {
        return true;
      }
      auto match = ComparisonMatch(term_index, commuted);
      if (!match.has_value() || match->constraint.kind != IndexConstraintKind::Equality ||
          (match->prerequisites & ~ready) != 0U ||
          (!match->constraint.reject_null && IsNullLiteral(bound_, match->constraint.key)) ||
          !IndexAffinityMatches(term.comparison->affinity,
                                table.columns[column->column->value].affinity) ||
          !GoodAutomaticColumn(source, *column->column)) {
        return true;
      }
      return visitor(*column->column, *match);
    });
  }

  bool AddAutomatic(std::size_t position, const SourceInfo& source, SourceMask prerequisites) {
    const BoundTableSource& decl = core_.table_sources[position];
    if (!options_.allow_file_backed_automatic_indexes || core_.table_sources.size() < 2U ||
        !source.table.has_value() || !source.rowid_eligible || decl.not_indexed ||
        decl.indexed_by.has_value() ||
        std::ranges::any_of(plan_.JoinKinds(core_.table_sources.size()),
                            SourceJoinPreservesRight)) {
      return true;
    }
    return VisitAutomaticDrivers(
        position, source, AllSources(core_.table_sources.size()) & ~SourceBit(position),
        [&](ColumnId column, const Match& match) {
          const auto& comparison = *terms_[match.term].comparison;
          const CatalogIndexTerm key{
              .target = column,
              .collation_name = bound_.collations()[comparison.collation.value()].name,
          };
          PhysicalIndexEquality equality = Equality(key, source, match);
          equality.collation_name = bound_.collations()[comparison.collation.value()].name;
          AutomaticCandidatePlan automatic{
              .node =
                  PhysicalAutomaticIndexNode{
                      .core_index = core_index_,
                      .source = source.id,
                      .table = *source.table,
                      .table_root_page = source.root_page,
                      .equalities = {equality},
                  },
              .selected_terms = std::vector<bool>(terms_.size(), false),
          };
          automatic.selected_terms[match.term] = true;
          const LogEst rows = ToLogEst(source.estimated_rows);
          ReadAccessCandidate loop{
              .published =
                  AccessPathCandidate{
                      .kind = PhysicalAccessKind::AutomaticIndex,
                      .cost =
                          AccessPathCost{
                              .setup_log_est = std::max<LogEst>(
                                  0, LogEstLogarithm(rows) + rows + kAutomaticIndexSetupBias),
                              .run_log_est =
                                  AddLogEst(LogEstLogarithm(rows), kAutomaticIndexOutput),
                              .output_log_est = kAutomaticIndexOutput,
                          },
                      .covering = true,
                      .equality_term_count = 1,
                  },
              .payload = std::move(automatic),
              .source_position = position,
              .prerequisites = prerequisites | match.prerequisites,
          };
          return InsertWhereLoop(plan_, loop, budget_);
        });
  }

  bool AddSource(std::size_t position, SourceMask prerequisites) {
    const auto& declaration = core_.table_sources[position];
    const SourceInfo source = ResolveTableSource(bound_, declaration);
    if (!AddAutomatic(position, source, prerequisites)) {
      return false;
    }
    SourceMask scan_prereqs = prerequisites;
    if (declaration.kind == BoundSourceKind::VirtualTable) {
      const auto joins = plan_.JoinKinds(core_.table_sources.size());
      if (SourceJoinPreservesRight(joins[position]) && declaration.virtual_without_rowid) {
        error_ = OptimizerFailure(OptimizerErrorCode::InvalidInput,
                                  "RIGHT JOIN is not supported on WITHOUT ROWID virtual tables");
        return false;
      }
      auto visitor = [&](BoundSourceId dep) {
        if (const auto dep_pos = SourcePosition(core_.table_sources, dep);
            dep_pos.has_value() && *dep_pos != position) {
          scan_prereqs |= SourceBit(*dep_pos);
        }
      };
      for (const BoundVirtualArgument& arg : declaration.virtual_arguments) {
        static_cast<void>(VisitExpressionSources(bound_, arg.expression, visitor));
      }

      // Collect prerequisite masks from WHERE/ON constraints that reference other sources so
      // BestIndex costs & SQLITE_CONSTRAINT can steer join order (H4).
      std::vector<SourceMask> candidate_masks;
      candidate_masks.push_back(scan_prereqs);
      const bool outer_right =
          SourceJoinPreservesLeft(joins[position]) || SourceJoinPreservesRight(joins[position]);
      SourceMask combined_mask = scan_prereqs;
      for (const ReadPredicateTerm& term : terms_) {
        if (outer_right ? (!term.on_source.has_value() || *term.on_source != declaration.id)
                        : term.outer_on) {
          continue;
        }
        const SourceMask other_deps = term.prerequisites & ~SourceBit(position);
        if (other_deps != 0U && (term.prerequisites & SourceBit(position)) != 0U) {
          const SourceMask with_term = scan_prereqs | other_deps;
          combined_mask |= other_deps;
          if (!std::ranges::contains(candidate_masks, with_term)) {
            candidate_masks.push_back(with_term);
          }
        }
      }
      if (!std::ranges::contains(candidate_masks, combined_mask)) {
        candidate_masks.push_back(combined_mask);
      }

      bool inserted_any = false;
      std::optional<OptimizerError> last_vtab_err;
      for (const SourceMask cand_prereqs : candidate_masks) {
        auto probed = ProbeVirtualTable(cand_prereqs, core_.table_sources.size() == 1U, position);
        if (!probed.has_value()) {
          if (probed.error().code == OptimizerErrorCode::InvalidInput) {
            last_vtab_err = probed.error();
            continue;
          }
          error_ = std::move(probed.error());
          return false;
        }
        const auto est_rows = probed->plan.estimated_rows > 0
                                  ? static_cast<std::uint64_t>(probed->plan.estimated_rows)
                                  : 1ULL;
        const LogEst run_cost = probed->plan.estimated_cost > 0.0
                                    ? ToLogEst(static_cast<std::uint64_t>(
                                          std::min<double>(probed->plan.estimated_cost, 1e15)))
                                    : LogEst{0};
        ReadAccessCandidate vcand{
            .published =
                AccessPathCandidate{.kind = PhysicalAccessKind::TableScan,
                                    .cost = AccessPathCost{.setup_log_est = 0,
                                                           .run_log_est = run_cost,
                                                           .output_log_est = ToLogEst(est_rows)}},
            .payload = std::move(*probed),
            .source_position = position,
            .prerequisites = cand_prereqs,
            .sort_index = order_candidates_ ? 1U : 0U,
        };
        if (!InsertWhereLoop(plan_, vcand, budget_)) {
          return false;
        }
        inserted_any = true;
      }
      if (!inserted_any) {
        error_ = last_vtab_err.value_or(OptimizerFailure(
            OptimizerErrorCode::InvalidInput, "virtual table BestIndex found no usable plan"));
        return false;
      }
      return true;
    }
    const BoundTableSource& decl = core_.table_sources[position];
    if (decl.indexed_by.has_value()) {
      if (!source.table.has_value()) {
        const auto& index = bound_.catalog()->index(*decl.indexed_by);
        error_ =
            OptimizerFailure(OptimizerErrorCode::InvalidInput, "cannot use index: " + index.name);
        return false;
      }
      const auto& table = bound_.catalog()->table(*source.table);
      const IndexId id = *decl.indexed_by;
      const auto& index = bound_.catalog()->index(id);
      if (!IsSupportedIndexShape(bound_, table, index) ||
          (index.partial_predicate.has_value() &&
           !PartialIndexImpliedByTerms(bound_, core_, position,
                                       plan_.JoinKinds(core_.table_sources.size()), terms_,
                                       index))) {
        error_ =
            OptimizerFailure(OptimizerErrorCode::InvalidInput, "cannot use index: " + index.name);
        return false;
      }
      ReadAccessCandidate loop{
          .payload = IndexTemplate(position, id),
          .source_position = position,
          .prerequisites = prerequisites,
          .sort_index = order_candidates_ && !index.statistics.unordered ? id.value + 2U : 0U,
      };
      auto& candidate = std::get<IndexCandidatePlan>(loop.payload);
      candidate.node.equalities.reserve(index.key_term_count);
      SetCovering(candidate, source);
      loop.published = PublishIndexCandidate(bound_, source, candidate);
      AdjustOutput(loop, ToLogEst(source.estimated_rows));
      if (!InsertWhereLoop(plan_, loop, budget_)) {
        return false;
      }
      return AddIndexTerms(loop, source, PrefixEstimate(index, source, 0U));
    }
    ReadAccessCandidate scan{
        .published = AccessPathCandidate{.kind = PhysicalAccessKind::TableScan,
                                         .cost = ScanCost(source.estimated_rows)},
        .source_position = position,
        .prerequisites = scan_prereqs,
        .sort_index = order_candidates_ ? 1U : 0U,
    };
    AdjustOutput(scan, ToLogEst(source.estimated_rows));
    if (!InsertWhereLoop(plan_, scan, budget_)) {
      return false;
    }
    if (source.rowid_eligible) {
      if (!AddRowIdTerms(position, source, prerequisites)) {
        return false;
      }
    }
    if (!source.table.has_value() || decl.not_indexed) {
      return true;
    }
    const auto& table = bound_.catalog()->table(AssumePresent(source.table));
    return VisitIndexes(*source.table, [&](IndexId id) {
      const auto& index = bound_.catalog()->index(id);
      if (!IsSupportedIndexShape(bound_, table, index) ||
          (index.partial_predicate.has_value() &&
           !PartialIndexImpliedByTerms(bound_, core_, position,
                                       plan_.JoinKinds(core_.table_sources.size()), terms_,
                                       index))) {
        return true;
      }
      ReadAccessCandidate loop{
          .payload = IndexTemplate(position, id),
          .source_position = position,
          .prerequisites = prerequisites,
          .sort_index = order_candidates_ && !index.statistics.unordered ? id.value + 2U : 0U,
      };
      auto& candidate = std::get<IndexCandidatePlan>(loop.payload);
      candidate.node.equalities.reserve(index.key_term_count);
      SetCovering(candidate, source);
      const bool is_wr_pk = table.without_rowid && index.origin == IndexOrigin::PrimaryKey;
      const LogEst index_width = ToLogEst(index.statistics.average_row_size.value_or(
          DerivedIndexRowSize(*bound_.catalog(), index)));
      if (!index.statistics.unordered &&
          (order_candidates_ || index.partial_predicate.has_value() ||
           (!is_wr_pk && candidate.node.covering &&
            index_width < ToLogEst(source.estimated_row_size)))) {
        loop.published = PublishIndexCandidate(bound_, source, candidate);
        AdjustOutput(loop, ToLogEst(source.estimated_rows));
        if (!InsertWhereLoop(plan_, loop, budget_)) {
          return false;
        }
      }
      return AddIndexTerms(loop, source, PrefixEstimate(index, source, 0U));
    });
  }

  [[nodiscard]] std::expected<VirtualTableCandidatePlan, OptimizerError> ProbeVirtualTable(
      SourceMask ready, bool allow_order_by, std::size_t source_position) {
    const BoundTableSource& decl = core_.table_sources[source_position];
    const auto joins = plan_.JoinKinds(core_.table_sources.size());
    const VirtualTableRegistry* reg =
        options_.virtual_tables != nullptr ? options_.virtual_tables : &CoreVirtualTableRegistry();
    const std::shared_ptr<VirtualTable> vtab =
        decl.virtual_eponymous ? reg->FindEponymousTable(decl.virtual_module_name)
                               : reg->FindConnectedTable(decl.virtual_table_name);
    if (vtab == nullptr) {
      return std::unexpected(
          OptimizerFailure(OptimizerErrorCode::InvalidInput,
                           "virtual table instance is unavailable during planning"));
    }

    VirtualTableIndexInfo info;
    struct ConstraintBinding {
      std::optional<BoundExpressionId> expr{};
      std::optional<std::size_t> term_index{};
    };
    std::vector<ConstraintBinding> bindings;

    const auto expr_usable = [&](BoundExpressionId expr) -> bool {
      bool ok = true;
      auto visitor = [&](BoundSourceId dep) {
        if (dep == decl.id) {
          ok = false;
          return;
        }
        if (const auto dep_pos = SourcePosition(core_.table_sources, dep); dep_pos.has_value()) {
          if ((ready & SourceBit(*dep_pos)) == 0U) {
            ok = false;
          }
        }
      };
      const bool walked = VisitExpressionSources(bound_, expr, visitor);
      return walked && ok;
    };

    const auto extract_vtab_col = [&](BoundExpressionId expr) -> std::optional<int> {
      const BoundExpressionId inner = TransparentPredicateId(bound_, expr);
      const auto& payload = bound_.expression(inner).payload;
      if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
        const auto& sc = bound_.source_columns()[col->column.value()];
        if (sc.source == decl.id) {
          return static_cast<int>(col->column.value() - decl.source_column_begin);
        }
      }
      if (const auto* rid = std::get_if<BoundRowIdExpression>(&payload);
          rid != nullptr && rid->source == decl.id) {
        return -1;
      }
      return std::nullopt;
    };

    for (const BoundVirtualArgument& arg : decl.virtual_arguments) {
      info.constraints.push_back(VirtualTableConstraint{
          .column = static_cast<int>(arg.column_index),
          .op = VirtualTableConstraintOp::Eq,
          .usable = expr_usable(arg.expression),
          .collation_name = "BINARY",
      });
      bindings.push_back(ConstraintBinding{.expr = arg.expression, .term_index = std::nullopt});
    }

    const auto map_comp = [](SqlComparison cmp) -> std::optional<VirtualTableConstraintOp> {
      switch (cmp) {
        case SqlComparison::Equal:
          return VirtualTableConstraintOp::Eq;
        case SqlComparison::NotEqual:
          return VirtualTableConstraintOp::Ne;
        case SqlComparison::Less:
          return VirtualTableConstraintOp::Lt;
        case SqlComparison::LessEqual:
          return VirtualTableConstraintOp::Le;
        case SqlComparison::Greater:
          return VirtualTableConstraintOp::Gt;
        case SqlComparison::GreaterEqual:
          return VirtualTableConstraintOp::Ge;
        case SqlComparison::Is:
          return VirtualTableConstraintOp::Is;
        case SqlComparison::IsNot:
          return VirtualTableConstraintOp::IsNot;
      }
      return std::nullopt;
    };

    const bool outer_right = SourceJoinPreservesLeft(joins[source_position]) ||
                             SourceJoinPreservesRight(joins[source_position]);

    for (std::size_t ti = 0U; ti < terms_.size(); ++ti) {
      const ReadPredicateTerm& term = terms_[ti];
      if (outer_right) {
        if (!term.on_source.has_value() || *term.on_source != decl.id) {
          continue;
        }
      } else if (term.outer_on) {
        continue;
      }
      const BoundExpressionId pred = TransparentPredicateId(bound_, term.predicate);
      const auto& payload = bound_.expression(pred).payload;
      if (const auto* cmp = std::get_if<BoundComparisonExpression>(&payload); cmp != nullptr) {
        const std::string coll_name =
            cmp->collation.value() < bound_.collations().size()
                ? std::string{bound_.collations()[cmp->collation.value()].name}
                : std::string{"BINARY"};
        const auto left_col = extract_vtab_col(cmp->left);
        const auto right_col = extract_vtab_col(cmp->right);
        if (left_col.has_value() && !right_col.has_value()) {
          std::optional<VirtualTableConstraintOp> op = map_comp(cmp->comparison);
          if (cmp->comparison == SqlComparison::Is && IsNullLiteral(bound_, cmp->right)) {
            op = VirtualTableConstraintOp::IsNull;
          } else if (cmp->comparison == SqlComparison::IsNot && IsNullLiteral(bound_, cmp->right)) {
            op = VirtualTableConstraintOp::IsNotNull;
          }
          if (op.has_value()) {
            info.constraints.push_back(VirtualTableConstraint{
                .column = *left_col,
                .op = *op,
                .usable = expr_usable(cmp->right),
                .collation_name = coll_name,
            });
            bindings.push_back(ConstraintBinding{.expr = cmp->right, .term_index = ti});
          }
        } else if (right_col.has_value() && !left_col.has_value()) {
          std::optional<VirtualTableConstraintOp> op = map_comp(ReverseComparison(cmp->comparison));
          if (cmp->comparison == SqlComparison::Is && IsNullLiteral(bound_, cmp->left)) {
            op = VirtualTableConstraintOp::IsNull;
          } else if (cmp->comparison == SqlComparison::IsNot && IsNullLiteral(bound_, cmp->left)) {
            op = VirtualTableConstraintOp::IsNotNull;
          }
          if (op.has_value()) {
            info.constraints.push_back(VirtualTableConstraint{
                .column = *right_col,
                .op = *op,
                .usable = expr_usable(cmp->left),
                .collation_name = coll_name,
            });
            bindings.push_back(ConstraintBinding{.expr = cmp->left, .term_index = ti});
          }
        }
      } else if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload);
                 call != nullptr && call->arguments.size() == 2U &&
                 call->function.value() < bound_.functions().size() &&
                 CatalogNamesEqual(bound_.functions()[call->function.value()].name, "match")) {
        // MATCH binds as match(pattern, column_expr).
        const auto target_col = extract_vtab_col(call->arguments[1]);
        if (target_col.has_value() && *target_col >= 0) {
          info.constraints.push_back(VirtualTableConstraint{
              .column = *target_col,
              .op = VirtualTableConstraintOp::Match,
              .usable = expr_usable(call->arguments[0]),
              .collation_name = "BINARY",
          });
          bindings.push_back(ConstraintBinding{.expr = call->arguments[0], .term_index = ti});
        }
      }
    }

    if (allow_order_by && core_.table_sources.size() == 1U && !order_terms_.empty()) {
      std::vector<VirtualTableOrderBy> vorder;
      vorder.reserve(order_terms_.size());
      bool eligible = true;
      for (const BoundOrderingTerm& oterm : order_terms_) {
        const auto col = extract_vtab_col(oterm.expression);
        const bool default_nulls = (oterm.order == SortOrder::Descending &&
                                    oterm.null_placement == BoundNullPlacement::Last) ||
                                   (oterm.order != SortOrder::Descending &&
                                    oterm.null_placement == BoundNullPlacement::First);
        const bool binary_coll =
            oterm.collation.value() < bound_.collations().size() &&
            CatalogNamesEqual(bound_.collations()[oterm.collation.value()].name, "BINARY");
        if (!col.has_value() || *col < 0 || !default_nulls || !binary_coll) {
          eligible = false;
          break;
        }
        vorder.push_back(VirtualTableOrderBy{
            .column = *col,
            .desc = oterm.order == SortOrder::Descending,
        });
      }
      if (eligible) {
        info.order_by = std::move(vorder);
      }
    }

    const bool allow_limit_pushdown =
        bound_.query_cores().size() == 1U && order_request_.block_producer &&
        order_request_.syntax_limit != nullptr &&
        !order_request_.syntax_limit->offset.has_value() && core_.table_sources.size() == 1U &&
        !core_.aggregate.has_value() &&
        (order_request_.terms.empty() || (allow_order_by && !info.order_by.empty()));
    const std::size_t pre_limit_constraint_count = info.constraints.size();
    if (allow_limit_pushdown) {
      info.constraints.push_back(VirtualTableConstraint{
          .column = -1,
          .op = VirtualTableConstraintOp::Limit,
          .usable = expr_usable(order_request_.syntax_limit->limit),
          .collation_name = "BINARY",
      });
      bindings.push_back(ConstraintBinding{
          .expr = order_request_.syntax_limit->limit,
          .term_index = std::nullopt,
      });
    }

    info.constraint_usage.resize(info.constraints.size());
    if (auto st = vtab->BestIndex(info); !st.has_value()) {
      return std::unexpected(
          OptimizerFailure(OptimizerErrorCode::InvalidInput, st.error().message()));
    }
    // If a residual WHERE term was not omitted, never allow LIMIT/OFFSET pushdown to truncate
    // unfiltered output prematurely (retry BestIndex once without LIMIT/OFFSET). Note: per SQLite
    // vtab rules, a virtual table (e.g. sqlite-vec's vec0) may consume LIMIT while leaving
    // orderByConsumed == 0 because it already honors aOrderBy internally.
    if (allow_limit_pushdown) {
      bool used_limit = false;
      for (std::size_t i = pre_limit_constraint_count; i < info.constraint_usage.size(); ++i) {
        if (info.constraint_usage[i].argv_index > 0) {
          used_limit = true;
          break;
        }
      }
      if (used_limit && !terms_.empty()) {
        bool has_unomitted_term = false;
        std::vector<bool> omitted_terms(terms_.size(), false);
        for (std::size_t i = 0U; i < pre_limit_constraint_count && i < info.constraint_usage.size();
             ++i) {
          if (info.constraint_usage[i].omit && info.constraints[i].usable &&
              bindings[i].term_index.has_value()) {
            omitted_terms[*bindings[i].term_index] = true;
          }
        }
        for (std::size_t ti = 0U; ti < terms_.size(); ++ti) {
          if (!omitted_terms[ti]) {
            has_unomitted_term = true;
            break;
          }
        }
        if (has_unomitted_term) {
          info.constraints.resize(pre_limit_constraint_count);
          bindings.resize(pre_limit_constraint_count);
          info.constraint_usage.assign(pre_limit_constraint_count, VirtualTableConstraintUsage{});
          info.idx_num = 0;
          info.idx_str.clear();
          info.order_by_consumed = false;
          info.estimated_cost = 1'000'000.0;
          info.estimated_rows = 1'000'000;
          info.idx_flags = 0U;
          if (auto st = vtab->BestIndex(info); !st.has_value()) {
            return std::unexpected(
                OptimizerFailure(OptimizerErrorCode::InvalidInput, st.error().message()));
          }
        }
      }
    }

    int max_argv = 0;
    const auto max_allowed = static_cast<int>(bindings.size());
    for (std::size_t i = 0U; i < info.constraint_usage.size() && i < bindings.size(); ++i) {
      const int argv_idx = info.constraint_usage[i].argv_index;
      if (argv_idx < 0 || argv_idx > max_allowed) {
        return std::unexpected(
            OptimizerFailure(OptimizerErrorCode::InvalidInput,
                             "virtual table BestIndex returned out-of-range argvIndex"));
      }
      if (argv_idx > max_argv) {
        max_argv = argv_idx;
      }
    }
    std::vector<BoundExpressionId> filter_args(static_cast<std::size_t>(max_argv),
                                               BoundExpressionId{0});
    std::vector<bool> assigned(static_cast<std::size_t>(max_argv), false);
    std::vector<bool> selected_terms(terms_.size(), false);
    for (std::size_t i = 0U; i < info.constraint_usage.size() && i < bindings.size(); ++i) {
      const auto& usage = info.constraint_usage[i];
      if (usage.argv_index > 0) {
        const auto& bound_expr = bindings[i].expr;
        if (!info.constraints[i].usable || !bound_expr.has_value()) {
          return std::unexpected(
              OptimizerFailure(OptimizerErrorCode::InvalidInput,
                               "virtual table BestIndex selected an unusable constraint"));
        }
        const auto slot = static_cast<std::size_t>(usage.argv_index - 1);
        if (assigned[slot]) {
          return std::unexpected(
              OptimizerFailure(OptimizerErrorCode::InvalidInput,
                               "virtual table BestIndex assigned duplicate argvIndex slots"));
        }
        filter_args[slot] = *bound_expr;
        assigned[slot] = true;
      }
      if (usage.omit && info.constraints[i].usable) {
        if (const std::optional<std::size_t> term_index = bindings[i].term_index;
            term_index.has_value()) {
          selected_terms[*term_index] = true;
        }
      }
    }
    for (const bool ok : assigned) {
      if (!ok) {
        return std::unexpected(
            OptimizerFailure(OptimizerErrorCode::InvalidInput,
                             "virtual table BestIndex produced non-contiguous argvIndex slots"));
      }
    }

    const bool consumed_order = !info.order_by.empty() && info.order_by_consumed;
    return VirtualTableCandidatePlan{
        .plan =
            PhysicalVirtualTablePlan{
                .table_name = std::string{decl.virtual_table_name},
                .module_name = std::string{decl.virtual_module_name},
                .eponymous = decl.virtual_eponymous,
                .idx_num = info.idx_num,
                .idx_str = std::move(info.idx_str),
                .filter_arguments = std::move(filter_args),
                .order_by_consumed = consumed_order,
                .estimated_cost = info.estimated_cost,
                .estimated_rows = info.estimated_rows,
            },
        .selected_terms = std::move(selected_terms),
    };
  }

  [[nodiscard]] std::expected<void, OptimizerError> CompleteVirtualTable(ReadAccessCandidate& loop,
                                                                         SourceMask ready) {
    auto probed = ProbeVirtualTable(ready, core_.table_sources.size() == 1U, loop.source_position);
    if (!probed.has_value()) {
      return std::unexpected(std::move(probed.error()));
    }
    loop.virtual_table = probed->plan;
    loop.payload = std::move(*probed);
    return {};
  }

  [[nodiscard]] std::expected<void, OptimizerError> CompleteAutomatic(ReadAccessCandidate& loop,
                                                                      SourceMask ready) {
    auto& automatic = std::get<AutomaticCandidatePlan>(loop.payload);
    const auto& source = core_.table_sources[loop.source_position];
    const auto& table = bound_.catalog()->table(AssumePresent(source.table));
    const SourceInfo information = ResolveTableSource(bound_, source);
    automatic.node.equalities.clear();
    std::ranges::fill(automatic.selected_terms, false);
    for (const auto& term : terms_) {
      if (CanFilterAutomaticIndex(bound_, core_, plan_.JoinKinds(core_.table_sources.size()),
                                  loop.source_position, term)) {
        automatic.node.construction_predicates.push_back(term.predicate);
      }
    }
    SourceMask indexed_columns = 0;
    VisitAutomaticDrivers(
        loop.source_position, information, ready, [&](ColumnId column, const Match& match) {
          const SourceMask bit = SourceBit(std::min(column.value, kTopColumn));
          if ((indexed_columns & bit) != 0U) {
            return true;
          }
          const auto& comparison = *terms_[match.term].comparison;
          const CatalogIndexTerm key{
              .target = column,
              .collation_name = bound_.collations()[comparison.collation.value()].name,
          };
          PhysicalIndexEquality equality = Equality(key, information, match);
          equality.collation_name = bound_.collations()[comparison.collation.value()].name;
          automatic.node.equalities.push_back(equality);
          automatic.selected_terms[match.term] = true;
          indexed_columns |= bit;
          return true;
        });
    if (automatic.node.equalities.empty()) {
      return std::unexpected(InvariantFailure("selected automatic loop has no available key"));
    }
    auto required = DiscoverRequiredSourceValues(bound_, source.id, table, terms_, {}, &core_);
    for (const auto& equality : automatic.node.equalities) {
      if (!equality.is_expression && equality.column.value < kTopColumn) {
        required.columns[equality.column.value] = false;
      }
    }
    const bool wide_columns = std::ranges::any_of(required.columns | std::views::drop(kTopColumn),
                                                  [](bool used) { return used; });
    for (std::size_t column = 0; column < required.columns.size(); ++column) {
      if ((required.columns[column] || (wide_columns && column >= kTopColumn)) &&
          table.rowid_alias != ColumnId{column}) {
        automatic.node.covering_columns.push_back(ColumnId{column});
      }
    }
    if (automatic.node.equalities.size() + automatic.node.covering_columns.size() + 1U >
        kMaximumRecordFieldCount) {
      return std::unexpected(OptimizerFailure(OptimizerErrorCode::UnsupportedFeature,
                                              "automatic index exceeds record field limit"));
    }
    loop.published.equality_term_count =
        static_cast<std::uint32_t>(automatic.node.equalities.size());
    return {};
  }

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
};

[[nodiscard]] std::optional<std::size_t> JoinedSourceLevel(const JoinedCoreAccessAnalysis& analysis,
                                                           std::size_t source_position) noexcept {
  for (std::size_t level = 0; level < analysis.plan.level_count; ++level) {
    if (analysis.plan.loops[analysis.plan.selected[level]].source_position == source_position) {
      return level;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::expected<void, OptimizerError> AssignJoinedTermPhases(
    JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  const auto& plan = analysis.plan;
  const auto joins = plan.JoinKinds(core.table_sources.size());
  const bool has_right = std::ranges::any_of(joins, SourceJoinPreservesRight);
  for (ReadPredicateTerm& term : analysis.terms) {
    std::size_t floor = 0;
    std::optional<std::size_t> owner;
    if (term.constraint_owner.has_value()) {
      owner = SourcePosition(core.table_sources, *term.constraint_owner);
      if (!owner.has_value()) {
        return std::unexpected(InvariantFailure("joined term has no native ON owner"));
      }
    }
    for (std::size_t position = 0; position < core.table_sources.size(); ++position) {
      if (SourceJoinPreservesRight(joins[position]) && (!owner.has_value() || position <= *owner)) {
        const auto level = JoinedSourceLevel(analysis, position);
        if (!level.has_value()) {
          return std::unexpected(InvariantFailure("RIGHT source is absent from selected levels"));
        }
        floor = std::max(floor, *level);
      }
    }
    SourceMask ready = 0;
    std::optional<std::size_t> evaluation;
    for (std::size_t level = 0; level < plan.level_count; ++level) {
      ready |= SourceBit(plan.loops[plan.selected[level]].source_position);
      if (level >= floor && (term.prerequisites & ~ready) == 0U) {
        evaluation = level;
        break;
      }
    }
    if (!evaluation.has_value()) {
      return std::unexpected(
          InvariantFailure("joined predicate has no available evaluation level"));
    }
    if (owner.has_value()) {
      const auto owner_level = JoinedSourceLevel(analysis, *owner);
      if (!owner_level.has_value()) {
        return std::unexpected(InvariantFailure("ON owner is absent from selected levels"));
      }
      if (term.outer_on ||
          (SourceIsLeftOfRightJoin(joins, *owner) && *evaluation <= *owner_level)) {
        evaluation = owner_level;
      }
    }
    const bool preopen = term.on_source.has_value() && term.prerequisites == 0U &&
                         IsStatementGuard(bound, term.predicate) &&
                         (!owner.has_value() || !has_right);
    if (!preopen) {
      term.evaluation_source =
          core.table_sources[plan.loops[plan.selected[*evaluation]].source_position].id;
    }
    if (preopen) {
      continue;
    }
    ready = 0;
    for (std::size_t level = 0; level <= *evaluation; ++level) {
      const auto& loop = plan.loops[plan.selected[level]];
      ready |= SourceBit(loop.source_position);
      if ((term.prerequisites & ~ready) == 0U &&
          (!SourceJoinPreservesLeft(joins[loop.source_position]) || term.outer_on) &&
          (!loop.transitive || !term.equivalence)) {
        const auto term_index = static_cast<std::size_t>(&term - analysis.terms.data());
        term.consumed_by_access = term.consumed_by_access || LoopUsesTerm(loop, term_index);
      }
    }
  }
  return {};
}

}  // namespace

std::expected<NonjoinedCoreAccessAnalysis, OptimizerError> AnalyzeNonjoinedCoreAccess(
    const BoundQueryView& bound_select, std::size_t core_index, OptimizerOptions options,
    LogEst outer_loops, std::optional<CoreOrderRequest> order) {
  const auto& core = std::get<BoundSelectCore>(bound_select.query_cores()[core_index]);
  NonjoinedCoreAccessAnalysis analysis{
      .core_index = core_index,
      .source = ResolveCoreSource(bound_select, core_index),
  };
  analysis.predicates = AnalyzeReadPredicate(bound_select, analysis.source, core.where);
  if (analysis.source.single_row) {
    analysis.access_candidates.push_back(ReadAccessCandidate{
        .published =
            AccessPathCandidate{
                .kind = PhysicalAccessKind::SingleRow,
                .cost = AccessPathCost{},
            },
    });
    analysis.output_log_est =
        RequestsInputDistinct(
            bound_select, core,
            order.has_value() ? order->terms.size() : bound_select.order_by().size())
            ? -kDistinctOutputReduction
            : 0;
    return analysis;
  }

  auto planned = WhereLoopBuilder{bound_select, core_index,  analysis.predicates.terms,
                                  options,      outer_loops, order}
                     .Run();
  if (!planned.has_value()) {
    return std::unexpected(std::move(planned.error()));
  }
  analysis.selected_access = planned->selected[0];
  analysis.direction = planned->loops[analysis.selected_access].direction;
  analysis.ordered_prefix = planned->ordered_prefix;
  analysis.output_log_est = planned->output_log_est;
  analysis.search_limited = planned->search_limited;
  analysis.access_candidates = std::move(planned->loops);

  analysis.selected_terms.assign(analysis.predicates.terms.size(), false);
  const ReadAccessCandidate& selected = analysis.access_candidates[analysis.selected_access];
  VisitLoopTerms(selected, [&](std::size_t term) {
    analysis.selected_terms[term] =
        !selected.transitive || !analysis.predicates.terms[term].equivalence;
  });
  analysis.residuals.reserve(
      static_cast<std::size_t>(std::ranges::count(analysis.selected_terms, false)));
  for (std::size_t term = 0; term < analysis.predicates.terms.size(); ++term) {
    if (!analysis.selected_terms[term]) {
      analysis.residuals.push_back(analysis.predicates.terms[term].predicate);
    }
  }
  return analysis;
}

PhysicalCoreAccessPlan PublishCoreAccessPlan(const NonjoinedCoreAccessAnalysis& analysis) {
  PhysicalCoreAccessPlan published{
      .core_index = analysis.core_index,
      .candidates = {},
      .selected_candidate = analysis.selected_access,
      .search_limited = analysis.search_limited,
  };
  published.candidates.reserve(analysis.access_candidates.size());
  for (const ReadAccessCandidate& candidate : analysis.access_candidates) {
    published.candidates.push_back(candidate.published);
  }
  return published;
}

PhysicalNodePayload BuildNonjoinedAccessLeaf(const NonjoinedCoreAccessAnalysis& analysis) {
  if (analysis.source.single_row) {
    return PhysicalSingleRowNode{.core_index = analysis.core_index};
  }
  const ReadAccessCandidate& selected = analysis.access_candidates[analysis.selected_access];
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&selected.payload); rowid != nullptr) {
    return PhysicalRowIdLookupNode{
        .core_index = analysis.core_index,
        .source = analysis.source.id,
        .source_kind = analysis.source.source_kind,
        .table = analysis.source.table,
        .root_page = analysis.source.root_page,
        .key = rowid->key,
        .constraint =
            PhysicalAccessPredicate{
                .predicate = rowid->constraint.predicate,
                .conjunct_position = rowid->constraint.conjunct_position,
                .origin = rowid->constraint.origin,
            },
        .in_source = rowid->in_source,
        .direction = analysis.direction,
    };
  }
  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload);
      range != nullptr) {
    PhysicalRowIdRangeNode node = range->node;
    node.core_index = analysis.core_index;
    node.direction = analysis.direction;
    return node;
  }
  if (const auto* index = std::get_if<IndexCandidatePlan>(&selected.payload); index != nullptr) {
    PhysicalIndexScanNode node = index->node;
    node.core_index = analysis.core_index;
    node.direction = analysis.direction;
    return node;
  }
  return PhysicalTableScanNode{
      .core_index = analysis.core_index,
      .source = analysis.source.id,
      .source_kind = analysis.source.source_kind,
      .table = analysis.source.table,
      .subquery = analysis.source.subquery,
      .root_page = analysis.source.root_page,
      .direction = analysis.direction,
      .virtual_table = selected.virtual_table,
  };
}

std::expected<JoinedCoreAccessAnalysis, OptimizerError> AnalyzeJoinedCoreAccess(
    const BoundQueryView& bound, std::size_t core_index, OptimizerOptions options,
    LogEst outer_loops, std::optional<CoreOrderRequest> order) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[core_index]);
  JoinedCoreAccessAnalysis analysis{
      .core_index = core_index,
      .terms = CollectLoopTerms(bound, core),
  };
  auto planned =
      WhereLoopBuilder{bound, core_index, analysis.terms, options, outer_loops, order}.Run();
  if (!planned.has_value()) {
    return std::unexpected(std::move(planned.error()));
  }
  analysis.plan = std::move(*planned);
  if (auto assigned = AssignJoinedTermPhases(analysis, bound); !assigned.has_value()) {
    return std::unexpected(std::move(assigned.error()));
  }
  return analysis;
}

PhysicalCoreAccessPlan PublishJoinedCoreAccessPlan(const JoinedCoreAccessAnalysis& analysis,
                                                   const BoundQueryView& bound) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  PhysicalCoreAccessPlan published{
      .core_index = analysis.core_index,
      .candidates = {},
      .search_limited = analysis.plan.search_limited,
      .ordered_inner_loop = analysis.plan.ordered_inner_loop,
  };
  for (std::size_t position = 0; position < core.table_sources.size(); ++position) {
    const auto join = analysis.plan.effective_joins[position];
    if (SourceJoinPreservesLeft(join) || SourceJoinPreservesRight(join)) {
      published.outer_on_owners |= SourceBit(position);
    }
  }
  published.source_order.reserve(analysis.plan.level_count);
  for (std::size_t level = 0; level < analysis.plan.level_count; ++level) {
    published.source_order.push_back(
        core.table_sources[analysis.plan.loops[analysis.plan.selected[level]].source_position].id);
  }
  return published;
}

std::expected<PhysicalNodePayload, OptimizerError> BuildJoinedAccessLeaf(
    const JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    BoundSourceId source_id) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  const auto position = SourcePosition(core.table_sources, source_id);
  const auto level = position.has_value() ? JoinedSourceLevel(analysis, *position) : std::nullopt;
  if (!level.has_value()) {
    return std::unexpected(InvariantFailure("joined leaf has no selected access"));
  }
  const auto& selected = analysis.plan.loops[analysis.plan.selected[*level]];
  const SourceInfo source = ResolveTableSource(bound, core.table_sources[*position]);
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&selected.payload); rowid != nullptr) {
    return PhysicalRowIdLookupNode{
        .core_index = analysis.core_index,
        .source = source_id,
        .source_kind = source.source_kind,
        .table = source.table,
        .root_page = source.root_page,
        .key = rowid->key,
        .constraint =
            PhysicalAccessPredicate{.predicate = rowid->constraint.predicate,
                                    .conjunct_position = rowid->constraint.conjunct_position,
                                    .origin = rowid->constraint.origin},
        .in_source = rowid->in_source,
        .direction = selected.direction,
    };
  }
  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload);
      range != nullptr) {
    PhysicalRowIdRangeNode node = range->node;
    node.direction = selected.direction;
    return node;
  }
  if (const auto* index = std::get_if<IndexCandidatePlan>(&selected.payload); index != nullptr) {
    PhysicalIndexScanNode node = index->node;
    node.direction = selected.direction;
    return node;
  }
  if (const auto* automatic = std::get_if<AutomaticCandidatePlan>(&selected.payload);
      automatic != nullptr) {
    PhysicalAutomaticIndexNode node = automatic->node;
    node.direction = selected.direction;
    return node;
  }
  if (selected.published.kind != PhysicalAccessKind::TableScan) {
    return std::unexpected(InvariantFailure("joined selected access has an unsupported payload"));
  }
  return PhysicalTableScanNode{
      .core_index = analysis.core_index,
      .source = source_id,
      .source_kind = source.source_kind,
      .table = source.table,
      .subquery = source.subquery,
      .root_page = source.root_page,
      .direction = selected.direction,
      .virtual_table = selected.virtual_table,
  };
}

std::vector<PhysicalJoinPredicatePlacement> PublishJoinedPredicates(
    const JoinedCoreAccessAnalysis& analysis, BoundSourceId owner) {
  std::vector<PhysicalJoinPredicatePlacement> predicates;
  for (const ReadPredicateTerm& term : analysis.terms) {
    if (term.on_source == owner) {
      predicates.push_back(PhysicalJoinPredicatePlacement{
          .predicate = term.predicate,
          .conjunct_position = term.conjunct_position,
          .source = term.evaluation_source,
          .consumed_by_access = term.consumed_by_access,
          .outer_on = term.outer_on,
      });
    }
  }
  return predicates;
}

std::expected<PhysicalFilterNode, OptimizerError> PublishJoinedFilter(
    const JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound, PhysicalNodeId input) {
  PhysicalFilterNode filter{.input = input};
  for (const ReadPredicateTerm& term : analysis.terms) {
    if (term.origin != PhysicalPredicateOrigin::Where) {
      continue;
    }
    if (IsStatementGuard(bound, term.predicate)) {
      filter.guards.push_back(term.predicate);
    } else if (!term.consumed_by_access) {
      if (!term.evaluation_source.has_value()) {
        return std::unexpected(InvariantFailure("joined WHERE term has no evaluation source"));
      }
      filter.predicates.push_back(term.predicate);
      filter.predicate_sources.push_back(*term.evaluation_source);
    }
  }
  return filter;
}

bool MatchesJoinedAccess(const PhysicalNode& actual, const PhysicalNodePayload& expected) {
  return std::visit(
      [&](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, PhysicalTableScanNode> ||
                      std::is_same_v<Node, PhysicalRowIdLookupNode> ||
                      std::is_same_v<Node, PhysicalRowIdRangeNode> ||
                      std::is_same_v<Node, PhysicalIndexScanNode> ||
                      std::is_same_v<Node, PhysicalAutomaticIndexNode>) {
          const auto* value = std::get_if<Node>(&actual.payload);
          return value != nullptr && *value == node;
        } else {
          return false;
        }
      },
      expected);
}

bool MatchesNonjoinedAccess(const PhysicalNode& actual, const PhysicalNodePayload& expected) {
  return std::visit(
      [&](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, PhysicalEmptyNode> ||
                      std::is_same_v<Node, PhysicalSingleRowNode> ||
                      std::is_same_v<Node, PhysicalTableScanNode> ||
                      std::is_same_v<Node, PhysicalRowIdLookupNode> ||
                      std::is_same_v<Node, PhysicalRowIdRangeNode> ||
                      std::is_same_v<Node, PhysicalIndexScanNode>) {
          const auto* value = std::get_if<Node>(&actual.payload);
          return value != nullptr && *value == node;
        } else {
          return false;
        }
      },
      expected);
}

bool MatchesIndexScan(
    const PhysicalIndexScanNode& actual, const PhysicalIndexScanNode& expected,
    std::size_t core_index, PhysicalScanDirection direction,
    std::span<const PhysicalIndexEquality> equalities,
    std::span<const PhysicalCoveringIndexExpression> covering_expressions) noexcept {
  return actual.core_index == core_index && actual.source == expected.source &&
         actual.table == expected.table && actual.table_root_page == expected.table_root_page &&
         actual.index == expected.index && actual.index_root_page == expected.index_root_page &&
         std::ranges::equal(actual.equalities, equalities) && actual.range == expected.range &&
         actual.covering == expected.covering &&
         std::ranges::equal(actual.covering_expressions, covering_expressions) &&
         actual.direction == direction &&
         actual.two_pass_null_order == expected.two_pass_null_order &&
         actual.like_blob_fallback == expected.like_blob_fallback;
}

}  // namespace modern_sqlite::optimizer_detail
