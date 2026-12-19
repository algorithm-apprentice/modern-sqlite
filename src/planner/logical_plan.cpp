#include "modern_sqlite/planner/logical_plan.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/compiler_continuation.hpp"

namespace modern_sqlite {
namespace {

struct LogicalPlanFailure {};
static_assert(sizeof(LogicalPlanFailure) == 1U);
static_assert(std::is_trivially_copyable_v<LogicalPlanFailure>);
static_assert(std::is_trivially_destructible_v<LogicalPlanFailure>);

struct LogicalPlanErrorSlot {
  std::optional<LogicalPlanError> error{};
};

template <typename T>
using LogicalExpected = std::expected<T, LogicalPlanFailure>;

[[nodiscard]] LogicalPlanError PlanError(LogicalPlanErrorCode code, std::string_view detail) {
  return LogicalPlanError{.code = code, .detail = std::string{detail}};
}

[[nodiscard]] LogicalPlanError InvariantError(std::string_view detail) {
  return PlanError(LogicalPlanErrorCode::InternalInvariant, detail);
}

[[nodiscard]] LogicalPlanFailure RecordLogicalFailure(LogicalPlanErrorSlot& slot,
                                                      LogicalPlanError error) noexcept {
  slot.error = std::move(error);
  return LogicalPlanFailure{};
}

[[nodiscard]] LogicalPlanFailure RecordLogicalInvariant(LogicalPlanErrorSlot& slot,
                                                        std::string_view detail) {
  slot.error = InvariantError(detail);
  return LogicalPlanFailure{};
}

[[nodiscard]] LogicalPlanError TakeRecordedLogicalFailure(LogicalPlanErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  if (slot.error.has_value()) {
    LogicalPlanError out = std::move(*slot.error);
    slot.error.reset();
    return out;
  }
  return LogicalPlanError{.code = LogicalPlanErrorCode::InternalInvariant};
}

[[nodiscard]] bool IsValidExpressionId(const BoundQueryView& bound_select,
                                       BoundExpressionId id) noexcept {
  return id.value() < bound_select.expressions().size();
}

[[nodiscard]] bool IsValidCollationId(const BoundQueryView& bound_select,
                                      BoundCollationId id) noexcept {
  return id.value() < bound_select.collations().size();
}

[[nodiscard]] bool OrderingTermsEqual(const BoundOrderingTerm& left,
                                      const BoundOrderingTerm& right) noexcept {
  return left.expression == right.expression && left.collation == right.collation &&
         left.order == right.order && left.null_placement == right.null_placement &&
         left.result_column == right.result_column &&
         left.explicit_collation == right.explicit_collation;
}

[[nodiscard]] bool IsValidSource(const BoundTableSource& source) noexcept {
  switch (source.kind) {
    case BoundSourceKind::CatalogTable:
      return source.table.has_value() && !source.subquery.has_value();
    case BoundSourceKind::SchemaTable:
    case BoundSourceKind::RecursiveWorkingTable:
    case BoundSourceKind::VirtualTable:
      return !source.table.has_value() && !source.subquery.has_value();
    case BoundSourceKind::Subquery:
      return !source.table.has_value() && source.subquery.has_value();
  }
  return false;
}

[[nodiscard]] bool EqualsAsciiCaseInsensitive(std::string_view left,
                                              std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}

[[nodiscard]] LogicalExpected<std::vector<BoundCollationId>> DistinctCollations(
    LogicalPlanErrorSlot& error_slot, const BoundQueryView& bound_select,
    const BoundSelectCore& core) {
  std::optional<BoundCollationId> binary;
  for (std::size_t index = 0; index < bound_select.collations().size(); ++index) {
    if (EqualsAsciiCaseInsensitive(bound_select.collations()[index].name, "BINARY")) {
      binary = BoundCollationId{static_cast<std::uint32_t>(index)};
      break;
    }
  }
  std::vector<BoundCollationId> collations;
  collations.reserve(core.result_columns.size());
  for (const BoundResultColumn& result : core.result_columns) {
    const BoundExpressionProperties& properties =
        bound_select.expression(result.expression).properties;
    if (properties.collation.has_value()) {
      collations.push_back(*properties.collation);
    } else if (binary.has_value()) {
      collations.push_back(*binary);
    } else {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "DISTINCT result has no BINARY collation")};
    }
  }
  return collations;
}

struct OrderLayout {
  std::vector<BoundOrderingTerm> terms;
  std::vector<BoundExpressionId> payload_expressions;
  std::vector<SortOutputField> output_fields;
};

struct AdvancedOrderLayout {
  std::vector<BoundOrderingTerm> terms{};
  std::vector<LogicalCoreOrderLayout> core_layouts{};
  bool set_then_order = false;
};

[[nodiscard]] bool RequiresFullRowsBeforeOrder(const BoundQueryView& bound_select) {
  for (const BoundQueryCore& core : bound_select.query_cores()) {
    if (const auto* select = std::get_if<BoundSelectCore>(&core);
        select != nullptr && select->quantifier == SelectQuantifier::Distinct) {
      return true;
    }
  }
  return std::ranges::any_of(bound_select.compound_operators(), [](CompoundOperator operation) {
    return operation != CompoundOperator::UnionAll;
  });
}

[[nodiscard]] OrderEvaluationSchedule ExpectedOrderSchedule(const BoundQueryView& bound_select) {
  return bound_select.limit() != nullptr && !RequiresFullRowsBeforeOrder(bound_select)
             ? OrderEvaluationSchedule::KeysThenAdmissionThenPayload
             : OrderEvaluationSchedule::PayloadThenKeys;
}

struct LogicalPlanPool {
  std::array<std::vector<BoundExpressionId>, 2U> projections{};
  std::size_t projections_count = 0U;
  std::vector<BoundOrderingTerm> order_terms{};
  std::vector<LogicalCoreOrderLayout> core_layouts{};
  std::vector<LogicalOrderValue> key_values{};
  std::vector<LogicalOrderValue> payload_values{};
  std::vector<SortOutputField> output_fields{};

  void HarvestNodes(std::vector<LogicalNode>& nodes) noexcept {
    for (LogicalNode& node : nodes) {
      if (auto* proj = std::get_if<LogicalProjectionNode>(&node.payload); proj != nullptr) {
        if (projections_count < projections.size() && proj->expressions.capacity() > 0U &&
            proj->expressions.capacity() <= 32U) {
          proj->expressions.clear();
          projections[projections_count++] = std::move(proj->expressions);
        }
      } else if (auto* ord = std::get_if<LogicalOrderNode>(&node.payload); ord != nullptr) {
        if (order_terms.capacity() == 0U && ord->terms.capacity() > 0U &&
            ord->terms.capacity() <= 16U) {
          ord->terms.clear();
          order_terms = std::move(ord->terms);
        }
        if (output_fields.capacity() == 0U && ord->output_fields.capacity() > 0U &&
            ord->output_fields.capacity() <= 32U) {
          ord->output_fields.clear();
          output_fields = std::move(ord->output_fields);
        }
      } else if (auto* adv = std::get_if<LogicalAdvancedOrderNode>(&node.payload); adv != nullptr) {
        if (order_terms.capacity() == 0U && adv->terms.capacity() > 0U &&
            adv->terms.capacity() <= 16U) {
          adv->terms.clear();
          order_terms = std::move(adv->terms);
        }
        if (!adv->core_layouts.empty()) {
          LogicalCoreOrderLayout& first = adv->core_layouts.front();
          if (key_values.capacity() == 0U && first.key_values.capacity() > 0U &&
              first.key_values.capacity() <= 16U) {
            first.key_values.clear();
            key_values = std::move(first.key_values);
          }
          if (payload_values.capacity() == 0U && first.payload_values.capacity() > 0U &&
              first.payload_values.capacity() <= 32U) {
            first.payload_values.clear();
            payload_values = std::move(first.payload_values);
          }
          if (output_fields.capacity() == 0U && first.output_fields.capacity() > 0U &&
              first.output_fields.capacity() <= 32U) {
            first.output_fields.clear();
            output_fields = std::move(first.output_fields);
          }
        }
        if (core_layouts.capacity() == 0U && adv->core_layouts.capacity() > 0U &&
            adv->core_layouts.capacity() <= 4U) {
          adv->core_layouts.clear();
          core_layouts = std::move(adv->core_layouts);
        }
      }
    }
  }

  [[nodiscard]] std::vector<BoundExpressionId> TakeProjections() noexcept {
    if (projections_count == 0U) {
      return {};
    }
    std::vector<BoundExpressionId> out = std::move(projections[--projections_count]);
    out.clear();
    return out;
  }
};

[[nodiscard]] LogicalExpected<OrderLayout> BuildOrderLayout(LogicalPlanErrorSlot& error_slot,
                                                            const BoundQueryView& bound_select,
                                                            LogicalPlanPool* pool = nullptr) {
  const std::span<const BoundOrderingTerm> terms = bound_select.order_by();
  const std::span<const BoundResultColumn> results = bound_select.result_columns();
  if (terms.size() > std::numeric_limits<std::uint32_t>::max() ||
      results.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "ORDER BY layout exceeds plan field identities")};
  }

  OrderLayout layout;
  if (pool != nullptr && pool->order_terms.capacity() != 0U) {
    layout.terms = std::move(pool->order_terms);
    layout.terms.clear();
  }
  layout.terms.assign(terms.begin(), terms.end());
  layout.payload_expressions.reserve(results.size());
  auto fields = planner_detail::BuildSortOutputFields(terms, 0U, results);
  if (!fields.has_value()) {
    return std::unexpected(RecordLogicalFailure(error_slot, std::move(fields.error())));
  }
  layout.output_fields = std::move(*fields);

  for (std::size_t result_index = 0; result_index < results.size(); ++result_index) {
    if (layout.output_fields[result_index].kind == SortOutputFieldKind::Key) {
      continue;
    }
    layout.payload_expressions.push_back(results[result_index].expression);
  }
  return layout;
}

[[nodiscard]] LogicalExpected<AdvancedOrderLayout> BuildAdvancedOrderLayout(
    LogicalPlanErrorSlot& error_slot, const BoundQueryView& bound_select,
    LogicalPlanPool* pool = nullptr) {
  const std::span<const BoundOrderingTerm> terms = bound_select.order_by();
  const std::span<const BoundQueryCore> cores = bound_select.query_cores();
  if (terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "advanced ORDER BY exceeds key identities")};
  }

  AdvancedOrderLayout layout{
      .set_then_order = BoundQueryHasCompoundOrderWrapper(bound_select.query()),
  };
  if (pool != nullptr && pool->order_terms.capacity() != 0U) {
    layout.terms = std::move(pool->order_terms);
    layout.terms.clear();
  }
  layout.terms.assign(terms.begin(), terms.end());

  compiler_detail::SmallBuffer<std::uint8_t, 8U> complete_rows;
  complete_rows.assign(cores.size(), 0U);
  for (std::size_t core_index = 0; core_index < cores.size(); ++core_index) {
    if (std::holds_alternative<BoundValuesCore>(cores[core_index])) {
      complete_rows[core_index] = 1U;
    } else {
      complete_rows[core_index] =
          std::get<BoundSelectCore>(cores[core_index]).quantifier == SelectQuantifier::Distinct
              ? 1U
              : 0U;
    }
  }
  for (std::size_t operation = 0; operation < bound_select.compound_operators().size();
       ++operation) {
    if (bound_select.compound_operators()[operation] != CompoundOperator::UnionAll) {
      std::fill_n(complete_rows.begin(), operation + 2U, std::uint8_t{1U});
    }
  }
  if (layout.set_then_order) {
    std::ranges::fill(complete_rows.span(), std::uint8_t{1U});
  }

  if (pool != nullptr && pool->core_layouts.capacity() != 0U) {
    layout.core_layouts = std::move(pool->core_layouts);
    layout.core_layouts.clear();
  }
  layout.core_layouts.reserve(cores.size());
  for (std::size_t core_index = 0; core_index < cores.size(); ++core_index) {
    const bool is_complete = complete_rows[core_index] != 0U;
    const auto results = BoundCoreResultColumns(cores[core_index]);
    const OrderEvaluationSchedule schedule =
        bound_select.limit() != nullptr && !is_complete
            ? OrderEvaluationSchedule::KeysThenAdmissionThenPayload
            : OrderEvaluationSchedule::PayloadThenKeys;
    if (pool != nullptr && core_index == 0U &&
        results.size() <= std::numeric_limits<std::uint32_t>::max() &&
        terms.size() <= std::numeric_limits<std::uint32_t>::max()) {
      std::vector<SortOutputField> fields = std::move(pool->output_fields);
      fields.assign(results.size(), SortOutputField{});
      for (std::size_t term = 0U; term < terms.size(); ++term) {
        const auto result_column = terms[term].result_column;
        if (!result_column.has_value()) {
          continue;
        }
        if (*result_column >= results.size()) {
          return std::unexpected(RecordLogicalInvariant(
              error_slot, "ORDER BY term references an invalid result column"));
        }
        fields[*result_column] = SortOutputField{
            .kind = SortOutputFieldKind::Key,
            .field_index = static_cast<std::uint32_t>(term),
        };
      }
      std::uint32_t payload_idx = 0U;
      for (SortOutputField& field : fields) {
        if (field.kind == SortOutputFieldKind::Payload) {
          field.field_index = payload_idx++;
        }
      }
      LogicalCoreOrderLayout core_layout{
          .core_index = core_index,
          .key_values = std::move(pool->key_values),
          .payload_values = std::move(pool->payload_values),
          .output_fields = std::move(fields),
          .schedule = schedule,
      };
      core_layout.key_values.clear();
      core_layout.payload_values.clear();
      const auto value_for_column = [&](std::size_t column) {
        return is_complete ? LogicalOrderValue{.kind = LogicalOrderValueKind::InputField,
                                               .expression = std::nullopt,
                                               .field_index = static_cast<std::uint32_t>(column)}
                           : LogicalOrderValue{.kind = LogicalOrderValueKind::Expression,
                                               .expression = results[column].expression};
      };
      core_layout.key_values.reserve(terms.size());
      for (const BoundOrderingTerm& term : terms) {
        if (term.result_column.has_value()) {
          if (*term.result_column >= results.size()) {
            return std::unexpected(
                RecordLogicalInvariant(error_slot, "core ORDER BY references an invalid field"));
          }
          core_layout.key_values.push_back(value_for_column(*term.result_column));
        } else {
          core_layout.key_values.push_back(LogicalOrderValue{
              .kind = LogicalOrderValueKind::Expression,
              .expression = term.expression,
          });
        }
      }
      core_layout.payload_values.reserve(results.size());
      for (std::size_t column = 0U; column < results.size(); ++column) {
        if (core_layout.output_fields[column].kind != SortOutputFieldKind::Key) {
          core_layout.payload_values.push_back(value_for_column(column));
        }
      }
      layout.core_layouts.push_back(std::move(core_layout));
      continue;
    }
    auto core_layout =
        planner_detail::BuildCoreOrderLayout(core_index, results, terms, schedule, is_complete);
    if (!core_layout.has_value()) {
      return std::unexpected(RecordLogicalFailure(error_slot, std::move(core_layout.error())));
    }
    layout.core_layouts.push_back(std::move(*core_layout));
  }
  return layout;
}

[[nodiscard]] LogicalExpected<void> ValidateLogicalOrder(LogicalPlanErrorSlot& error_slot,
                                                         const BoundQueryView& bound_select,
                                                         const LogicalOrderNode& order,
                                                         LogicalNodeId input) {
  const std::span<const BoundOrderingTerm> bound_terms = bound_select.order_by();
  const std::span<const BoundResultColumn> results = bound_select.result_columns();
  const OrderEvaluationSchedule expected_schedule = ExpectedOrderSchedule(bound_select);
  if (order.input != input || order.terms.size() != bound_terms.size() ||
      order.output_fields.size() != results.size() || order.schedule != expected_schedule) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "logical order shape does not match bound ordering")};
  }
  for (std::size_t term_index = 0; term_index < bound_terms.size(); ++term_index) {
    const BoundOrderingTerm& term = order.terms[term_index];
    if (!OrderingTermsEqual(term, bound_terms[term_index]) ||
        !IsValidExpressionId(bound_select, term.expression) ||
        !IsValidCollationId(bound_select, term.collation) ||
        (term.result_column.has_value() && *term.result_column >= results.size())) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical order term does not match bound ordering")};
    }
  }

  std::size_t payload_index = 0;
  for (std::size_t result_index = 0; result_index < results.size(); ++result_index) {
    std::optional<std::size_t> key_index;
    for (std::size_t term_index = 0; term_index < bound_terms.size(); ++term_index) {
      if (bound_terms[term_index].result_column == result_index) {
        key_index = term_index;
      }
    }
    const SortOutputField& field = order.output_fields[result_index];
    if (key_index.has_value()) {
      if (field.kind != SortOutputFieldKind::Key || field.field_index != *key_index) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "logical order key output mapping is invalid")};
      }
      continue;
    }
    if (field.kind != SortOutputFieldKind::Payload || field.field_index != payload_index ||
        payload_index >= order.payload_expressions.size() ||
        order.payload_expressions[payload_index] != results[result_index].expression ||
        !IsValidExpressionId(bound_select, order.payload_expressions[payload_index])) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical order payload output mapping is invalid")};
    }
    ++payload_index;
  }
  if (payload_index != order.payload_expressions.size()) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "logical order retained unexpected payload fields")};
  }
  return {};
}

[[nodiscard]] bool IsAdvancedQuery(const BoundQueryView& bound_select) {
  if (bound_select.query_cores().size() != 1U) {
    return true;
  }
  const auto* core = std::get_if<BoundSelectCore>(&bound_select.query_cores().front());
  return core == nullptr || core->quantifier == SelectQuantifier::Distinct ||
         core->table_sources.size() > 1U;
}

[[nodiscard]] LogicalExpected<void> ValidateAdvancedLogicalPlan(LogicalPlanErrorSlot& error_slot,
                                                                const BoundQueryView& bound_select,
                                                                std::span<const LogicalNode> nodes,
                                                                LogicalNodeId root) {
  if (nodes.empty() || root.value() >= nodes.size()) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "advanced logical plan root is invalid")};
  }
  std::size_t index = 0;
  std::vector<LogicalNodeId> core_roots;
  core_roots.reserve(bound_select.query_cores().size());

  for (std::size_t core_index = 0; core_index < bound_select.query_cores().size(); ++core_index) {
    const BoundQueryCore& core = bound_select.query_cores()[core_index];
    if (std::holds_alternative<BoundValuesCore>(core)) {
      if (index >= nodes.size()) {
        return std::unexpected{RecordLogicalInvariant(error_slot, "VALUES core node is missing")};
      }
      const auto* values = std::get_if<LogicalValuesNode>(&nodes[index].payload);
      if (values == nullptr || values->core_index != core_index) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "logical VALUES node does not match bound core")};
      }
      core_roots.emplace_back(static_cast<std::uint32_t>(index++));
      continue;
    }

    const auto& select = std::get<BoundSelectCore>(core);
    if (index >= nodes.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "SELECT core source node is missing")};
    }
    LogicalNodeId input{static_cast<std::uint32_t>(index)};
    if (!select.table_sources.empty()) {
      for (std::size_t source_index = 0; source_index < select.table_sources.size();
           ++source_index) {
        const BoundTableSource& source = select.table_sources[source_index];
        if (index >= nodes.size()) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "advanced logical source is missing")};
        }
        const auto* scan = std::get_if<LogicalScanNode>(&nodes[index].payload);
        if (scan == nullptr || scan->core_index != core_index || scan->source != source.id ||
            scan->source_kind != source.kind || scan->table != source.table ||
            scan->subquery != source.subquery || !IsValidSource(source)) {
          return std::unexpected{RecordLogicalInvariant(
              error_slot, "advanced logical scan does not match bound core")};
        }
        const LogicalNodeId right{static_cast<std::uint32_t>(index++)};
        if (source_index == 0U) {
          input = right;
        } else {
          if (index >= nodes.size()) {
            return std::unexpected{
                RecordLogicalInvariant(error_slot, "advanced logical join is missing")};
          }
          const auto* join = std::get_if<LogicalJoinNode>(&nodes[index].payload);
          if (join == nullptr || join->core_index != core_index || join->left != input ||
              join->right != right || join->join != source.join || join->on != source.on) {
            return std::unexpected{
                RecordLogicalInvariant(error_slot, "logical join does not match bound sources")};
          }
          input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
        }
      }
    } else {
      const auto* single = std::get_if<LogicalSingleRowNode>(&nodes[index].payload);
      if (single == nullptr || single->core_index != core_index) {
        return std::unexpected{RecordLogicalInvariant(
            error_slot, "advanced source-free core has no single-row input")};
      }
      ++index;
    }

    if (select.where.has_value()) {
      if (index >= nodes.size()) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "advanced logical filter is missing")};
      }
      const auto* filter = std::get_if<LogicalFilterNode>(&nodes[index].payload);
      if (filter == nullptr || filter->input != input || filter->predicate != *select.where ||
          !IsValidExpressionId(bound_select, filter->predicate)) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "advanced logical filter is invalid")};
      }
      input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
    }

    if (select.aggregate.has_value()) {
      if (index >= nodes.size()) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "advanced logical aggregate node is missing")};
      }
      const auto* aggregate = std::get_if<LogicalAggregateNode>(&nodes[index].payload);
      if (aggregate == nullptr || aggregate->input != input ||
          aggregate->core_index != core_index) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "advanced logical aggregate node is invalid")};
      }
      input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
      if (select.aggregate->having.has_value()) {
        if (index >= nodes.size()) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "advanced logical HAVING node is missing")};
        }
        const auto* having = std::get_if<LogicalHavingNode>(&nodes[index].payload);
        if (having == nullptr || having->input != input || having->core_index != core_index ||
            having->predicate != *select.aggregate->having ||
            !IsValidExpressionId(bound_select, having->predicate)) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "advanced logical HAVING node is invalid")};
        }
        input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
      }
    }

    if (index >= nodes.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical projection is missing")};
    }
    const auto* projection = std::get_if<LogicalProjectionNode>(&nodes[index].payload);
    if (projection == nullptr || projection->input != input ||
        projection->core_index != core_index ||
        projection->expressions.size() != select.result_columns.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical projection is invalid")};
    }
    for (std::size_t column = 0; column < select.result_columns.size(); ++column) {
      if (projection->expressions[column] != select.result_columns[column].expression ||
          !IsValidExpressionId(bound_select, projection->expressions[column])) {
        return std::unexpected{RecordLogicalInvariant(
            error_slot, "advanced logical projection expression is invalid")};
      }
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index++)};

    if (select.quantifier == SelectQuantifier::Distinct) {
      if (index >= nodes.size()) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "logical DISTINCT node is missing")};
      }
      const auto* distinct = std::get_if<LogicalDistinctNode>(&nodes[index].payload);
      LogicalExpected<std::vector<BoundCollationId>> collations =
          DistinctCollations(error_slot, bound_select, select);
      if (!collations.has_value()) {
        return std::unexpected{collations.error()};
      }
      if (distinct == nullptr || distinct->input != input || distinct->core_index != core_index ||
          distinct->collations != *collations ||
          !std::ranges::all_of(distinct->collations, [&bound_select](BoundCollationId id) {
            return IsValidCollationId(bound_select, id);
          })) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "logical DISTINCT node is invalid")};
      }
      input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
    }
    core_roots.push_back(input);
  }

  LogicalNodeId input = core_roots.front();
  for (std::size_t compound = 0; compound < bound_select.compound_operators().size(); ++compound) {
    if (index >= nodes.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical compound node is missing")};
    }
    const auto* node = std::get_if<LogicalCompoundNode>(&nodes[index].payload);
    if (node == nullptr || node->left != input || node->right != core_roots[compound + 1U] ||
        node->operation != bound_select.compound_operators()[compound] ||
        node->collations.size() != bound_select.compound_collations().size() ||
        !std::ranges::equal(node->collations, bound_select.compound_collations()) ||
        !std::ranges::all_of(node->collations, [&bound_select](BoundCollationId id) {
          return IsValidCollationId(bound_select, id);
        })) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical compound node is invalid")};
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
  }

  if (!bound_select.order_by().empty()) {
    if (index >= nodes.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical order node is missing")};
    }
    const auto* order = std::get_if<LogicalAdvancedOrderNode>(&nodes[index].payload);
    if (order == nullptr) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical order node is invalid")};
    }
    LogicalExpected<AdvancedOrderLayout> expected =
        BuildAdvancedOrderLayout(error_slot, bound_select);
    if (!expected.has_value()) {
      return std::unexpected{expected.error()};
    }
    if (order->input != input || order->terms.size() != expected->terms.size() ||
        order->core_layouts != expected->core_layouts ||
        order->set_then_order != expected->set_then_order) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical order layout is invalid")};
    }
    for (std::size_t term = 0; term < order->terms.size(); ++term) {
      if (!OrderingTermsEqual(order->terms[term], expected->terms[term]) ||
          !IsValidExpressionId(bound_select, order->terms[term].expression) ||
          !IsValidCollationId(bound_select, order->terms[term].collation)) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "advanced logical order term is invalid")};
      }
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
  }

  if (const BoundLimit* limit = bound_select.limit(); limit != nullptr) {
    if (index >= nodes.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical limit node is missing")};
    }
    const auto* node = std::get_if<LogicalLimitNode>(&nodes[index].payload);
    if (node == nullptr || node->input != input || node->limit != limit->limit ||
        node->offset != limit->offset || !IsValidExpressionId(bound_select, node->limit) ||
        (node->offset.has_value() && !IsValidExpressionId(bound_select, *node->offset))) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical limit node is invalid")};
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
  }

  if (!bound_select.order_by().empty()) {
    if (index >= nodes.size()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical output node is missing")};
    }
    const auto* output = std::get_if<LogicalOutputNode>(&nodes[index].payload);
    if (output == nullptr || output->input != input) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical output node is invalid")};
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
  }

  if (index != nodes.size() || root != input) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "advanced logical plan retained unexpected nodes")};
  }
  return {};
}

[[nodiscard, maybe_unused]] LogicalExpected<void> ValidateLogicalPlan(
    LogicalPlanErrorSlot& error_slot, const BoundQueryView& bound_select,
    std::span<const LogicalNode> nodes, LogicalNodeId root) {
  if (!bound_select.valid()) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "logical plan retained an invalid bound select")};
  }
  if (IsAdvancedQuery(bound_select)) {
    return ValidateAdvancedLogicalPlan(error_slot, bound_select, nodes, root);
  }

  const bool ordered = !bound_select.order_by().empty();
  const auto& core = std::get<BoundSelectCore>(bound_select.query_cores().front());
  const BoundAggregateProgram* aggregate = core.aggregate.has_value() ? &*core.aggregate : nullptr;
  const std::size_t expected_node_count =
      2U + static_cast<std::size_t>(bound_select.where_expression().has_value()) +
      static_cast<std::size_t>(bound_select.limit() != nullptr) +
      static_cast<std::size_t>(ordered) + static_cast<std::size_t>(aggregate != nullptr) +
      static_cast<std::size_t>(aggregate != nullptr && aggregate->having.has_value());
  if (nodes.size() != expected_node_count) {
    return std::unexpected{RecordLogicalInvariant(
        error_slot, "logical plan node count does not match bound statement")};
  }
  if (nodes.empty() || root.value() != nodes.size() - 1U) {
    return std::unexpected{
        RecordLogicalInvariant(error_slot, "logical plan root is not the final node")};
  }

  const auto sources = bound_select.table_sources();
  const BoundTableSource* source = sources.empty() ? nullptr : &sources.front();
  if (source == nullptr) {
    const auto* single = std::get_if<LogicalSingleRowNode>(&nodes[0].payload);
    if (single == nullptr || single->core_index != 0U) {
      return std::unexpected{RecordLogicalInvariant(
          error_slot, "source-free SELECT does not begin with single-row input")};
    }
  } else {
    if (!IsValidSource(*source)) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "bound table source violates source-kind invariants")};
    }
    const auto* scan = std::get_if<LogicalScanNode>(&nodes[0].payload);
    if (scan == nullptr || scan->core_index != 0U || scan->source != source->id ||
        scan->source_kind != source->kind || scan->table != source->table ||
        scan->subquery != source->subquery) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical scan does not match the bound table source")};
    }
  }

  std::size_t index = 1;
  LogicalNodeId input{0};
  if (const std::optional<BoundExpressionId> predicate = bound_select.where_expression();
      predicate.has_value()) {
    const auto* filter = std::get_if<LogicalFilterNode>(&nodes[index].payload);
    if (filter == nullptr || filter->input != input || filter->predicate != *predicate ||
        !IsValidExpressionId(bound_select, filter->predicate)) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical filter does not match the bound predicate")};
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index)};
    ++index;
  }

  if (aggregate != nullptr) {
    const auto* node = std::get_if<LogicalAggregateNode>(&nodes[index].payload);
    if (node == nullptr || node->input != input || node->core_index != 0U) {
      return std::unexpected{RecordLogicalInvariant(
          error_slot, "logical aggregate node does not match the bound aggregate program")};
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
    if (aggregate->having.has_value()) {
      const auto* having = std::get_if<LogicalHavingNode>(&nodes[index].payload);
      if (having == nullptr || having->input != input || having->core_index != 0U ||
          having->predicate != *aggregate->having ||
          !IsValidExpressionId(bound_select, having->predicate)) {
        return std::unexpected{RecordLogicalInvariant(
            error_slot, "logical HAVING node does not match the bound predicate")};
      }
      input = LogicalNodeId{static_cast<std::uint32_t>(index++)};
    }
  }

  if (ordered) {
    const auto* order = std::get_if<LogicalOrderNode>(&nodes[index].payload);
    if (order == nullptr) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "ordered SELECT has no logical order node")};
    }
    if (LogicalExpected<void> validated =
            ValidateLogicalOrder(error_slot, bound_select, *order, input);
        !validated.has_value()) {
      return validated;
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index)};
    ++index;
  }

  if (const BoundLimit* bound_limit = bound_select.limit(); bound_limit != nullptr) {
    const auto* limit = std::get_if<LogicalLimitNode>(&nodes[index].payload);
    if (limit == nullptr || limit->input != input || limit->limit != bound_limit->limit ||
        limit->offset != bound_limit->offset || !IsValidExpressionId(bound_select, limit->limit) ||
        (limit->offset.has_value() && !IsValidExpressionId(bound_select, *limit->offset))) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical limit does not match the bound limit")};
    }
    input = LogicalNodeId{static_cast<std::uint32_t>(index)};
    ++index;
  }

  if (ordered) {
    const auto* output = std::get_if<LogicalOutputNode>(&nodes[index].payload);
    if (output == nullptr || output->input != input) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "logical output does not match ordered SELECT input")};
    }
    return {};
  }

  const auto* projection = std::get_if<LogicalProjectionNode>(&nodes[index].payload);
  const std::span<const BoundResultColumn> result_columns = bound_select.result_columns();
  if (projection == nullptr || projection->input != input || projection->core_index != 0U ||
      projection->expressions.size() != result_columns.size()) {
    return std::unexpected{RecordLogicalInvariant(
        error_slot, "logical projection shape does not match bound results")};
  }
  for (std::size_t result_index = 0; result_index < result_columns.size(); ++result_index) {
    if (projection->expressions[result_index] != result_columns[result_index].expression ||
        !IsValidExpressionId(bound_select, projection->expressions[result_index])) {
      return std::unexpected{RecordLogicalInvariant(
          error_slot, "logical projection expressions do not match bound results")};
    }
  }
  return {};
}

}  // namespace

struct LogicalPlan::Impl {
  explicit Impl(BoundSelect input) noexcept : bound_select(std::move(input)) {}

  void ResetForPool() noexcept {
    if (pooled_reset_) {
      return;
    }
    bound_select.reset();
    if (!root_query.nodes.empty()) {
      pool.HarvestNodes(root_query.nodes);
      root_query.nodes.clear();
    }
    if (root_query.nodes.capacity() > 64U) {
      std::vector<LogicalNode>{}.swap(root_query.nodes);
    }
    root_query.query = BoundQueryId{0};
    root_query.root = LogicalNodeId{0};
    if (!nested_queries.empty()) {
      for (LogicalQueryPlan& nested : nested_queries) {
        if (!nested.nodes.empty()) {
          pool.HarvestNodes(nested.nodes);
        }
      }
      nested_queries.clear();
    }
    if (nested_queries.capacity() > 8U) {
      std::vector<LogicalQueryPlan>{}.swap(nested_queries);
    }
    pooled_reset_ = true;
  }

  void Reinitialize(BoundSelect input) noexcept {
    if (!pooled_reset_) {
      ResetForPool();
    }
    pooled_reset_ = false;
    bound_select.emplace(std::move(input));
  }

  std::optional<BoundSelect> bound_select;
  LogicalQueryPlan root_query;
  std::vector<LogicalQueryPlan> nested_queries;
  LogicalPlanPool pool;
  bool pooled_reset_ = false;
};

struct LogicalMutationPlan::Impl {
  Impl(BoundStatement statement, LogicalMutationPayload mutation) noexcept
      : bound_statement(std::move(statement)), payload(mutation) {}

  BoundStatement bound_statement;
  LogicalMutationPayload payload;
  std::vector<LogicalQueryPlan> nested_queries;
};

namespace planner_detail {

std::expected<LogicalCoreOrderLayout, LogicalPlanError> BuildCoreOrderLayout(
    std::size_t core_index, std::span<const BoundResultColumn> results,
    std::span<const BoundOrderingTerm> terms, OrderEvaluationSchedule schedule,
    bool complete_rows) {
  if (results.size() > std::numeric_limits<std::uint32_t>::max() ||
      terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InvariantError("core ORDER BY exceeds field identities"));
  }
  auto fields = BuildSortOutputFields(terms, 0U, results);
  if (!fields.has_value()) {
    return std::unexpected(std::move(fields.error()));
  }
  LogicalCoreOrderLayout layout{
      .core_index = core_index, .output_fields = std::move(*fields), .schedule = schedule};
  const auto value_for_column = [&](std::size_t column) {
    return complete_rows ? LogicalOrderValue{.kind = LogicalOrderValueKind::InputField,
                                             .expression = std::nullopt,
                                             .field_index = static_cast<std::uint32_t>(column)}
                         : LogicalOrderValue{.kind = LogicalOrderValueKind::Expression,
                                             .expression = results[column].expression};
  };
  layout.key_values.reserve(terms.size());
  for (const BoundOrderingTerm& term : terms) {
    if (term.result_column.has_value()) {
      if (*term.result_column >= results.size()) {
        return std::unexpected(InvariantError("core ORDER BY references an invalid field"));
      }
      layout.key_values.push_back(value_for_column(*term.result_column));
    } else {
      if (core_index != 0U) {
        return std::unexpected(
            InvariantError("hidden ORDER BY expression escaped the first query core"));
      }
      layout.key_values.push_back(LogicalOrderValue{.kind = LogicalOrderValueKind::Expression,
                                                    .expression = term.expression});
    }
  }
  layout.payload_values.reserve(results.size());
  for (std::size_t column = 0; column < results.size(); ++column) {
    if (layout.output_fields[column].kind != SortOutputFieldKind::Key) {
      layout.payload_values.push_back(value_for_column(column));
    }
  }
  return layout;
}

std::expected<std::vector<SortOutputField>, LogicalPlanError> BuildSortOutputFields(
    std::span<const BoundOrderingTerm> terms, std::size_t ordered_prefix,
    std::span<const BoundResultColumn> results) {
  if (ordered_prefix > terms.size() || terms.size() > std::numeric_limits<std::uint32_t>::max() ||
      results.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InvariantError("ORDER BY layout exceeds plan field identities"));
  }
  std::vector<SortOutputField> fields(results.size());
  for (std::size_t term = ordered_prefix; term < terms.size(); ++term) {
    const auto result_column = terms[term].result_column;
    if (!result_column.has_value()) {
      continue;
    }
    const std::size_t column = *result_column;
    if (column >= results.size()) {
      return std::unexpected(InvariantError("ORDER BY term references an invalid result column"));
    }
    fields[column] = SortOutputField{
        .kind = SortOutputFieldKind::Key,
        .field_index = static_cast<std::uint32_t>(term - ordered_prefix),
    };
  }
  std::uint32_t payload = 0;
  for (SortOutputField& field : fields) {
    if (field.kind == SortOutputFieldKind::Payload) {
      field.field_index = payload++;
    }
  }
  return fields;
}

class LogicalPlanBuilder final {
  friend class LogicalStatementPlanBuilder;

 public:
  [[nodiscard]] static BuildLogicalPlanResult Build(
      BoundSelect bound_select, std::unique_ptr<LogicalPlan::Impl>* recycled_storage = nullptr) {
    if (!bound_select.valid()) {
      return std::unexpected{
          PlanError(LogicalPlanErrorCode::InvalidInput, "bound select is invalid")};
    }
    if (auto rewritten = bound_select.RewriteSubqueries(); !rewritten.has_value()) {
      return std::unexpected{
          PlanError(LogicalPlanErrorCode::InternalInvariant, rewritten.error().detail)};
    }
    std::unique_ptr<LogicalPlan::Impl> impl;
    if (recycled_storage != nullptr && *recycled_storage != nullptr) {
      impl = std::move(*recycled_storage);
      impl->Reinitialize(std::move(bound_select));
    } else {
      impl = std::make_unique<LogicalPlan::Impl>(std::move(bound_select));
    }
    if (!impl->bound_select.has_value()) {
      return std::unexpected{InvariantError("logical plan has no bound select")};
    }
    const BoundSelect& bound = *impl->bound_select;
    const std::size_t count = bound.query_count();
    if (count > 1U) {
      impl->nested_queries.resize(count - 1U);
    }
    LogicalPlanErrorSlot error_slot{};
    for (std::size_t index = 0; index < count; ++index) {
      const BoundQueryId id{static_cast<std::uint32_t>(index)};
      LogicalQueryPlan& query = index == 0U ? impl->root_query : impl->nested_queries[index - 1U];
      query.query = id;
      if (index > 0U && bound.query(id).elided) {
        continue;
      }
      if (const auto built = BuildQuery(error_slot, BoundQueryView{bound, id}, &query,
                                        index == 0U ? &impl->pool : nullptr);
          !built.has_value()) {
        if (recycled_storage != nullptr) {
          impl->ResetForPool();
          *recycled_storage = std::move(impl);
        }
        return std::unexpected(TakeRecordedLogicalFailure(error_slot));
      }
    }
    return LogicalPlan{std::move(impl)};
  }

 private:
  template <typename T>
  [[nodiscard]] static LogicalNodeId EmplaceNode(std::vector<LogicalNode>& nodes, T&& payload) {
    nodes.emplace_back().payload.emplace<std::remove_cvref_t<T>>(std::forward<T>(payload));
    return LogicalNodeId{static_cast<std::uint32_t>(nodes.size() - 1U)};
  }

  [[nodiscard]] static LogicalExpected<void> BuildQuery(LogicalPlanErrorSlot& error_slot,
                                                        const BoundQueryView& bound_select,
                                                        LogicalQueryPlan* impl,
                                                        LogicalPlanPool* pool = nullptr) {
    if (const auto& recursive = bound_select.query().recursive; recursive != nullptr) {
      const std::size_t col_count = bound_select.query().output_columns.size();
      const std::size_t query_count = bound_select.owner().query_count();
      if (col_count == 0U || recursive->base_query.value() == 0U ||
          recursive->base_query.value() >= query_count || recursive->step_queries.empty()) {
        return std::unexpected{
            RecordLogicalInvariant(error_slot, "recursive query child references are invalid")};
      }
      for (std::size_t i = 0U; i < recursive->step_queries.size(); ++i) {
        const BoundQueryId step_q = recursive->step_queries[i];
        if (step_q.value() == 0U || step_q.value() >= query_count ||
            step_q == recursive->base_query) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "recursive query child references are invalid")};
        }
        for (std::size_t j = i + 1U; j < recursive->step_queries.size(); ++j) {
          if (step_q == recursive->step_queries[j]) {
            return std::unexpected{
                RecordLogicalInvariant(error_slot, "recursive query step references duplicate")};
          }
        }
      }
      if (recursive->union_distinct && recursive->union_collations.size() != col_count) {
        return std::unexpected{RecordLogicalInvariant(
            error_slot, "recursive query union collations do not match output column count")};
      }
      for (const BoundCollationId collation : recursive->union_collations) {
        if (!IsValidCollationId(bound_select, collation)) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "recursive query union collation ID is invalid")};
        }
      }
      for (const BoundRecursiveOrderTerm& term : recursive->order_by) {
        if (term.column_index >= col_count || !IsValidCollationId(bound_select, term.collation)) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "recursive query ORDER BY term is invalid")};
        }
      }
      if (recursive->limit.has_value()) {
        if (!IsValidExpressionId(bound_select, recursive->limit->limit) ||
            (recursive->limit->offset.has_value() &&
             !IsValidExpressionId(bound_select, *recursive->limit->offset))) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "recursive query LIMIT expression ID is invalid")};
        }
      }
      impl->nodes.reserve(2U);
      static_cast<void>(EmplaceNode(impl->nodes, LogicalRecursiveNode{
                                                     .base_query = recursive->base_query,
                                                     .step_queries = recursive->step_queries,
                                                 }));
      impl->root = EmplaceNode(impl->nodes, LogicalOutputNode{.input = LogicalNodeId{0}});
      return {};
    }
    if (const auto& window = bound_select.query().window; window != nullptr) {
      const std::size_t col_count = bound_select.query().output_columns.size();
      const std::size_t query_count = bound_select.owner().query_count();
      if (col_count == 0U || window->input_query.value() == 0U ||
          window->input_query.value() >= query_count ||
          window->input_query == bound_select.query().id || window->input_column_count == 0U ||
          window->passthrough_count > window->input_column_count || window->invocations.empty() ||
          window->passthrough_count + window->invocations.size() != col_count) {
        return std::unexpected{RecordLogicalInvariant(
            error_slot, "window query child references or shape is invalid")};
      }
      for (const BoundWindowInvocation& inv : window->invocations) {
        if (inv.kind == BoundWindowFunctionKind::Aggregate &&
            (!inv.aggregate_function.has_value() ||
             inv.aggregate_function->value() >= bound_select.aggregate_functions().size())) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "window aggregate function ID is invalid")};
        }
        if (!IsValidCollationId(bound_select, inv.aggregate_collation)) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "window aggregate collation ID is invalid")};
        }
        for (const BoundWindowColumnKey& key : inv.partition_by) {
          if (key.field_index >= window->input_column_count ||
              !IsValidCollationId(bound_select, key.collation)) {
            return std::unexpected{
                RecordLogicalInvariant(error_slot, "window PARTITION BY key is invalid")};
          }
        }
        for (const BoundWindowColumnKey& key : inv.order_by) {
          if (key.field_index >= window->input_column_count ||
              !IsValidCollationId(bound_select, key.collation)) {
            return std::unexpected{
                RecordLogicalInvariant(error_slot, "window ORDER BY key is invalid")};
          }
        }
        for (const std::uint32_t field : inv.argument_fields) {
          if (field >= window->input_column_count) {
            return std::unexpected{
                RecordLogicalInvariant(error_slot, "window argument field is invalid")};
          }
        }
        if (const auto filter = inv.filter_field;
            filter.has_value() && *filter >= window->input_column_count) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "window FILTER field is invalid")};
        }
        if (const auto start_offset = inv.start_offset;
            start_offset.has_value() && !IsValidExpressionId(bound_select, *start_offset)) {
          return std::unexpected{RecordLogicalInvariant(
              error_slot, "window frame start offset expression is invalid")};
        }
        if (const auto end_offset = inv.end_offset;
            end_offset.has_value() && !IsValidExpressionId(bound_select, *end_offset)) {
          return std::unexpected{
              RecordLogicalInvariant(error_slot, "window frame end offset expression is invalid")};
        }
      }
      impl->nodes.reserve(2U);
      static_cast<void>(EmplaceNode(impl->nodes, LogicalWindowNode{
                                                     .input_query = window->input_query,
                                                 }));
      impl->root = EmplaceNode(impl->nodes, LogicalOutputNode{.input = LogicalNodeId{0}});
      return {};
    }
    if (IsAdvancedQuery(bound_select)) {
      return BuildAdvanced(error_slot, bound_select, impl, pool);
    }
    const auto& simple_core = std::get<BoundSelectCore>(bound_select.query_cores().front());
    const BoundAggregateProgram* aggregate =
        simple_core.aggregate.has_value() ? &*simple_core.aggregate : nullptr;
    const bool ordered = !bound_select.order_by().empty();
    const std::size_t node_count =
        2U + static_cast<std::size_t>(bound_select.where_expression().has_value()) +
        static_cast<std::size_t>(bound_select.limit() != nullptr) +
        static_cast<std::size_t>(ordered) + static_cast<std::size_t>(aggregate != nullptr) +
        static_cast<std::size_t>(aggregate != nullptr && aggregate->having.has_value());
    impl->nodes.reserve(node_count);

    const auto sources = bound_select.table_sources();
    const BoundTableSource* source = sources.empty() ? nullptr : &sources.front();
    LogicalNodeId input{0};
    if (source == nullptr) {
      input = EmplaceNode(impl->nodes, LogicalSingleRowNode{});
    } else {
      input = EmplaceNode(impl->nodes, LogicalScanNode{
                                           .source = source->id,
                                           .source_kind = source->kind,
                                           .table = source->table,
                                           .subquery = source->subquery,
                                       });
    }

    if (const std::optional<BoundExpressionId> predicate = bound_select.where_expression();
        predicate.has_value()) {
      input = EmplaceNode(impl->nodes, LogicalFilterNode{
                                           .input = input,
                                           .predicate = *predicate,
                                       });
    }

    if (aggregate != nullptr) {
      input = EmplaceNode(impl->nodes, LogicalAggregateNode{
                                           .input = input,
                                           .core_index = 0,
                                       });
      if (aggregate->having.has_value()) {
        input = EmplaceNode(impl->nodes, LogicalHavingNode{
                                             .input = input,
                                             .core_index = 0,
                                             .predicate = *aggregate->having,
                                         });
      }
    }

    if (ordered) {
      LogicalExpected<OrderLayout> layout = BuildOrderLayout(error_slot, bound_select, pool);
      if (!layout.has_value()) {
        return std::unexpected{layout.error()};
      }
      input = EmplaceNode(
          impl->nodes, LogicalOrderNode{
                           .input = input,
                           .terms = std::move(layout->terms),
                           .payload_expressions = std::move(layout->payload_expressions),
                           .output_fields = std::move(layout->output_fields),
                           .schedule = bound_select.limit() == nullptr
                                           ? OrderEvaluationSchedule::PayloadThenKeys
                                           : OrderEvaluationSchedule::KeysThenAdmissionThenPayload,
                       });
    }

    if (const BoundLimit* limit = bound_select.limit(); limit != nullptr) {
      input = EmplaceNode(impl->nodes, LogicalLimitNode{
                                           .input = input,
                                           .limit = limit->limit,
                                           .offset = limit->offset,
                                       });
    }

    if (ordered) {
      input = EmplaceNode(impl->nodes, LogicalOutputNode{
                                           .input = input,
                                       });
    } else {
      std::vector<BoundExpressionId> projections =
          pool != nullptr ? pool->TakeProjections() : std::vector<BoundExpressionId>{};
      projections.reserve(bound_select.result_columns().size());
      for (const BoundResultColumn& result : bound_select.result_columns()) {
        projections.push_back(result.expression);
      }
      input = EmplaceNode(impl->nodes, LogicalProjectionNode{
                                           .input = input,
                                           .expressions = std::move(projections),
                                       });
    }
    impl->root = input;

#ifndef NDEBUG
    if (LogicalExpected<void> validated =
            ValidateLogicalPlan(error_slot, bound_select, impl->nodes, impl->root);
        !validated.has_value()) {
      return std::unexpected{validated.error()};
    }
#endif
    return {};
  }

  [[nodiscard]] static LogicalExpected<void> BuildAdvanced(LogicalPlanErrorSlot& error_slot,
                                                           const BoundQueryView& bound_select,
                                                           LogicalQueryPlan* impl,
                                                           LogicalPlanPool* pool = nullptr) {
    std::size_t estimated_nodes =
        bound_select.query_cores().size() * 6U + bound_select.compound_operators().size() + 3U;
    for (const BoundQueryCore& core : bound_select.query_cores()) {
      if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
        estimated_nodes += select->table_sources.size() * 2U;
      }
    }
    if (estimated_nodes > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected{
          RecordLogicalInvariant(error_slot, "advanced logical plan exceeds node identities")};
    }
    impl->nodes.reserve(estimated_nodes);

    const auto append = [&impl]<typename T>(T&& payload) {
      return EmplaceNode(impl->nodes, std::forward<T>(payload));
    };

    compiler_detail::SmallBuffer<LogicalNodeId, 8U> core_roots;
    core_roots.reserve(bound_select.query_cores().size());
    for (std::size_t core_index = 0; core_index < bound_select.query_cores().size(); ++core_index) {
      const BoundQueryCore& core = bound_select.query_cores()[core_index];
      if (std::holds_alternative<BoundValuesCore>(core)) {
        core_roots.push_back(append(LogicalValuesNode{.core_index = core_index}));
        continue;
      }

      const auto& select = std::get<BoundSelectCore>(core);
      LogicalNodeId input{0};
      if (!select.table_sources.empty()) {
        for (const BoundTableSource& source : select.table_sources) {
          const auto scan = append(LogicalScanNode{
              .core_index = core_index,
              .source = source.id,
              .source_kind = source.kind,
              .table = source.table,
              .subquery = source.subquery,
          });
          if (source.join == SourceJoinKind::First) {
            input = scan;
          } else {
            input = append(LogicalJoinNode{
                .left = input,
                .right = scan,
                .core_index = core_index,
                .join = source.join,
                .on = source.on,
            });
          }
        }
      } else {
        input = append(LogicalSingleRowNode{.core_index = core_index});
      }

      if (select.where.has_value()) {
        input = append(LogicalFilterNode{
            .input = input,
            .predicate = *select.where,
        });
      }

      if (select.aggregate.has_value()) {
        input = append(LogicalAggregateNode{
            .input = input,
            .core_index = core_index,
        });
        if (select.aggregate->having.has_value()) {
          input = append(LogicalHavingNode{
              .input = input,
              .core_index = core_index,
              .predicate = *select.aggregate->having,
          });
        }
      }

      std::vector<BoundExpressionId> projections =
          pool != nullptr ? pool->TakeProjections() : std::vector<BoundExpressionId>{};
      projections.reserve(select.result_columns.size());
      for (const BoundResultColumn& result : select.result_columns) {
        projections.push_back(result.expression);
      }
      input = append(LogicalProjectionNode{
          .input = input,
          .core_index = core_index,
          .expressions = std::move(projections),
      });

      if (select.quantifier == SelectQuantifier::Distinct) {
        LogicalExpected<std::vector<BoundCollationId>> collations =
            DistinctCollations(error_slot, bound_select, select);
        if (!collations.has_value()) {
          return std::unexpected{collations.error()};
        }
        input = append(LogicalDistinctNode{
            .input = input,
            .core_index = core_index,
            .collations = std::move(*collations),
        });
      }
      core_roots.push_back(input);
    }

    LogicalNodeId input = core_roots[0];
    for (std::size_t index = 0; index < bound_select.compound_operators().size(); ++index) {
      std::vector<BoundCollationId> collations{
          bound_select.compound_collations().begin(),
          bound_select.compound_collations().end(),
      };
      input = append(LogicalCompoundNode{
          .left = input,
          .right = core_roots[index + 1U],
          .operation = bound_select.compound_operators()[index],
          .collations = std::move(collations),
      });
    }

    if (!bound_select.order_by().empty()) {
      LogicalExpected<AdvancedOrderLayout> layout =
          BuildAdvancedOrderLayout(error_slot, bound_select, pool);
      if (!layout.has_value()) {
        return std::unexpected{layout.error()};
      }
      input = append(LogicalAdvancedOrderNode{
          .input = input,
          .terms = std::move(layout->terms),
          .core_layouts = std::move(layout->core_layouts),
          .set_then_order = layout->set_then_order,
      });
    }

    if (const BoundLimit* limit = bound_select.limit(); limit != nullptr) {
      input = append(LogicalLimitNode{
          .input = input,
          .limit = limit->limit,
          .offset = limit->offset,
      });
    }

    if (!bound_select.order_by().empty()) {
      input = append(LogicalOutputNode{.input = input});
    }
    impl->root = input;

#ifndef NDEBUG
    LogicalExpected<void> validated =
        ValidateLogicalPlan(error_slot, bound_select, impl->nodes, impl->root);
    if (!validated.has_value()) {
      return std::unexpected{validated.error()};
    }
#endif
    return {};
  }
};

class LogicalStatementPlanBuilder final {
 public:
  [[nodiscard]] static BuildLogicalStatementPlanResult Build(BoundStatement bound_statement) {
    if (!BoundStatementIsValid(bound_statement)) {
      return std::unexpected{
          PlanError(LogicalPlanErrorCode::InvalidInput, "bound statement is invalid")};
    }
    if (std::holds_alternative<BoundSelect>(bound_statement)) {
      BuildLogicalPlanResult select =
          BuildLogicalPlan(std::get<BoundSelect>(std::move(bound_statement)));
      if (!select.has_value()) {
        return std::unexpected{std::move(select.error())};
      }
      return LogicalStatementPlan{std::in_place_type<LogicalPlan>, std::move(*select)};
    }
    if (const auto* update = std::get_if<BoundUpdate>(&bound_statement); update != nullptr) {
      if (update->target().without_rowid) {
        return std::unexpected(LogicalPlanError{
            .code = LogicalPlanErrorCode::UnsupportedFeature,
            .detail = "WITHOUT ROWID UPDATE requires session execution",
        });
      }
      const LogicalUpdateMutation mutation{
          .predicate = update->where_expression(),
          .changes_rowid = update->changes_rowid(),
      };
      return Mutation(std::move(bound_statement), mutation);
    }
    if (const auto* delete_statement = std::get_if<BoundDelete>(&bound_statement);
        delete_statement != nullptr) {
      if (delete_statement->target().without_rowid) {
        return std::unexpected(LogicalPlanError{
            .code = LogicalPlanErrorCode::UnsupportedFeature,
            .detail = "WITHOUT ROWID DELETE requires session execution",
        });
      }
      const LogicalDeleteMutation mutation{
          .predicate = delete_statement->where_expression(),
      };
      return Mutation(std::move(bound_statement), mutation);
    }
    if (const auto* create = std::get_if<BoundCreateTable>(&bound_statement); create != nullptr) {
      const LogicalCreateTableMutation mutation{
          .no_op = create->no_op(),
      };
      return Mutation(std::move(bound_statement), mutation);
    }
    if (std::holds_alternative<BoundCreateTableAsSelect>(bound_statement)) {
      auto ctas = std::get<BoundCreateTableAsSelect>(std::move(bound_statement));
      std::optional<LogicalPlan> query_plan;
      if (ctas.query.has_value()) {
        BuildLogicalPlanResult built = BuildLogicalPlan(std::move(*ctas.query));
        if (!built.has_value()) {
          return std::unexpected{std::move(built.error())};
        }
        query_plan.emplace(std::move(*built));
      }
      return LogicalStatementPlan{
          std::in_place_type<LogicalCreateTableAsSelectPlan>,
          LogicalCreateTableAsSelectPlan{
              .catalog = std::move(ctas.catalog),
              .required_catalog_version = ctas.required_catalog_version,
              .database_index = ctas.database_index,
              .schema_name = std::move(ctas.schema_name),
              .table_name = std::move(ctas.table_name),
              .canonical_sql = std::move(ctas.canonical_sql),
              .columns = std::move(ctas.columns),
              .parameter_names = std::move(ctas.parameter_names),
              .query_plan = std::move(query_plan),
              .no_op = ctas.no_op,
          },
      };
    }
    if (std::holds_alternative<BoundCreateVirtualTable>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundCreateVirtualTable>,
          std::get<BoundCreateVirtualTable>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundDropObject>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundDropObject>,
          std::get<BoundDropObject>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundReindex>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundReindex>,
          std::get<BoundReindex>(std::move(bound_statement)),
      };
    }
    if (const auto* create = std::get_if<BoundCreateIndex>(&bound_statement); create != nullptr) {
      const LogicalCreateIndexMutation mutation{
          .no_op = create->no_op(),
      };
      return Mutation(std::move(bound_statement), mutation);
    }
    if (const auto* ddl = std::get_if<BoundSchemaDdl>(&bound_statement); ddl != nullptr) {
      const LogicalSchemaDdlMutation mutation{
          .no_op = ddl->no_op,
      };
      return Mutation(std::move(bound_statement), mutation);
    }
    if (std::holds_alternative<BoundPragma>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundPragma>,
          std::get<BoundPragma>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundAlterTable>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundAlterTable>,
          std::get<BoundAlterTable>(std::move(bound_statement)),
      };
    }
    if (const auto* analyze = std::get_if<BoundAnalyze>(&bound_statement); analyze != nullptr) {
      const LogicalAnalyzeMutation mutation{
          .creates_stat1 = !analyze->stat1_root_page().has_value(),
      };
      return Mutation(std::move(bound_statement), mutation);
    }
    if (const auto* insert = std::get_if<BoundInsert>(&bound_statement); insert != nullptr) {
      if (insert->target().without_rowid) {
        return std::unexpected(LogicalPlanError{
            .code = LogicalPlanErrorCode::UnsupportedFeature,
            .detail = "WITHOUT ROWID INSERT requires session execution",
        });
      }
      return Mutation(std::move(bound_statement), LogicalInsertMutation{});
    }
    if (std::holds_alternative<BoundBeginTransaction>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundBeginTransaction>,
          std::get<BoundBeginTransaction>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundCommitTransaction>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundCommitTransaction>,
          std::get<BoundCommitTransaction>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundRollbackTransaction>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundRollbackTransaction>,
          std::get<BoundRollbackTransaction>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundSavepoint>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundSavepoint>,
          std::get<BoundSavepoint>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundReleaseSavepoint>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundReleaseSavepoint>,
          std::get<BoundReleaseSavepoint>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundRollbackToSavepoint>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundRollbackToSavepoint>,
          std::get<BoundRollbackToSavepoint>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundAttachDatabase>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundAttachDatabase>,
          std::get<BoundAttachDatabase>(std::move(bound_statement)),
      };
    }
    if (std::holds_alternative<BoundDetachDatabase>(bound_statement)) {
      return LogicalStatementPlan{
          std::in_place_type<BoundDetachDatabase>,
          std::get<BoundDetachDatabase>(std::move(bound_statement)),
      };
    }
    return LogicalStatementPlan{
        std::in_place_type<BoundVacuum>,
        std::get<BoundVacuum>(std::move(bound_statement)),
    };
  }

 private:
  [[nodiscard]] static bool BoundStatementIsValid(const BoundStatement& statement) noexcept {
    static_assert(std::variant_size_v<BoundStatement> == 23U);
    if (statement.valueless_by_exception()) {
      return false;
    }
    switch (statement.index()) {
      case 0U: {
        const auto* v = std::get_if<BoundSelect>(&statement);
        return v != nullptr && v->valid();
      }
      case 1U: {
        const auto* v = std::get_if<BoundInsert>(&statement);
        return v != nullptr && v->valid();
      }
      case 2U: {
        const auto* v = std::get_if<BoundUpdate>(&statement);
        return v != nullptr && v->valid();
      }
      case 3U: {
        const auto* v = std::get_if<BoundDelete>(&statement);
        return v != nullptr && v->valid();
      }
      case 4U: {
        const auto* v = std::get_if<BoundCreateTable>(&statement);
        return v != nullptr && v->valid();
      }
      case 5U: {
        const auto* v = std::get_if<BoundCreateTableAsSelect>(&statement);
        return v != nullptr && v->valid();
      }
      case 6U: {
        const auto* v = std::get_if<BoundCreateIndex>(&statement);
        return v != nullptr && v->valid();
      }
      case 7U: {
        const auto* v = std::get_if<BoundCreateVirtualTable>(&statement);
        return v != nullptr && v->valid();
      }
      case 9U: {
        const auto* v = std::get_if<BoundDropObject>(&statement);
        return v != nullptr && v->valid();
      }
      case 10U: {
        const auto* v = std::get_if<BoundReindex>(&statement);
        return v != nullptr && v->valid();
      }
      case 13U: {
        const auto* v = std::get_if<BoundAnalyze>(&statement);
        return v != nullptr && v->valid();
      }
      default:
        return true;
    }
  }

  template <typename Payload>
  [[nodiscard]] static BuildLogicalStatementPlanResult Mutation(BoundStatement statement,
                                                                Payload payload) {
    auto impl = std::make_unique<LogicalMutationPlan::Impl>(
        std::move(statement), LogicalMutationPayload{std::move(payload)});
    if (const BoundSelect* owner = BoundStatementQueryOwner(impl->bound_statement);
        owner != nullptr && owner->query_count() > 1U) {
      LogicalPlanErrorSlot error_slot{};
      impl->nested_queries.resize(owner->query_count() - 1U);
      for (std::size_t index = 0; index < impl->nested_queries.size(); ++index) {
        LogicalQueryPlan& query = impl->nested_queries[index];
        query.query = BoundQueryId{static_cast<std::uint32_t>(index + 1U)};
        if (owner->query(query.query).elided) {
          continue;
        }
        if (const auto built = LogicalPlanBuilder::BuildQuery(
                error_slot, BoundQueryView{*owner, query.query}, &query);
            !built.has_value()) {
          return std::unexpected(TakeRecordedLogicalFailure(error_slot));
        }
      }
    }
    return LogicalStatementPlan{
        std::in_place_type<LogicalMutationPlan>,
        LogicalMutationPlan{std::move(impl)},
    };
  }
};

}  // namespace planner_detail

LogicalNodeKind LogicalNodeKindOf(const LogicalNode& node) noexcept {
  return static_cast<LogicalNodeKind>(node.payload.index());
}

LogicalMutationKind LogicalMutationKindOf(const LogicalMutationPayload& payload) noexcept {
  return static_cast<LogicalMutationKind>(payload.index());
}

std::string_view LogicalMutationKindName(LogicalMutationKind kind) noexcept {
  switch (kind) {
    case LogicalMutationKind::Insert:
      return "insert";
    case LogicalMutationKind::Update:
      return "update";
    case LogicalMutationKind::Delete:
      return "delete";
    case LogicalMutationKind::CreateTable:
      return "create_table";
    case LogicalMutationKind::CreateIndex:
      return "create_index";
    case LogicalMutationKind::SchemaDdl:
      return "schema_ddl";
    case LogicalMutationKind::Analyze:
      return "analyze";
  }
  return "unknown";
}

std::string_view LogicalNodeKindName(LogicalNodeKind kind) noexcept {
  switch (kind) {
    case LogicalNodeKind::SingleRow:
      return "single_row";
    case LogicalNodeKind::Scan:
      return "scan";
    case LogicalNodeKind::Filter:
      return "filter";
    case LogicalNodeKind::Limit:
      return "limit";
    case LogicalNodeKind::Projection:
      return "projection";
    case LogicalNodeKind::Order:
      return "order";
    case LogicalNodeKind::Output:
      return "output";
    case LogicalNodeKind::Values:
      return "values";
    case LogicalNodeKind::Distinct:
      return "distinct";
    case LogicalNodeKind::Compound:
      return "compound";
    case LogicalNodeKind::AdvancedOrder:
      return "advanced_order";
    case LogicalNodeKind::Aggregate:
      return "aggregate";
    case LogicalNodeKind::Having:
      return "having";
    case LogicalNodeKind::Join:
      return "join";
    case LogicalNodeKind::Recursive:
      return "recursive";
    case LogicalNodeKind::Window:
      return "window";
  }
  return "unknown";
}

std::string_view LogicalPlanErrorCodeName(LogicalPlanErrorCode code) noexcept {
  switch (code) {
    case LogicalPlanErrorCode::InvalidInput:
      return "invalid_input";
    case LogicalPlanErrorCode::UnsupportedFeature:
      return "unsupported_feature";
    case LogicalPlanErrorCode::InternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

ErrorCode LogicalPlanError::base_error_code() const noexcept {
  switch (code) {
    case LogicalPlanErrorCode::InvalidInput:
      return ErrorCode::Misuse;
    case LogicalPlanErrorCode::UnsupportedFeature:
      return ErrorCode::Generic;
    case LogicalPlanErrorCode::InternalInvariant:
      return ErrorCode::Internal;
  }
  return ErrorCode::Internal;
}

LogicalPlan::RecycledStorage::RecycledStorage() noexcept = default;

LogicalPlan::RecycledStorage::RecycledStorage(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

LogicalPlan::RecycledStorage::RecycledStorage(RecycledStorage&&) noexcept = default;

LogicalPlan::RecycledStorage& LogicalPlan::RecycledStorage::operator=(RecycledStorage&&) noexcept =
    default;

LogicalPlan::RecycledStorage::~RecycledStorage() = default;

void LogicalPlan::RecycledStorage::Reset() noexcept { impl_.reset(); }

LogicalPlan::LogicalPlan(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

LogicalPlan::LogicalPlan(LogicalPlan&&) noexcept = default;

LogicalPlan& LogicalPlan::operator=(LogicalPlan&&) noexcept = default;

LogicalPlan::~LogicalPlan() = default;

void LogicalPlan::ReleaseForReuse(RecycledStorage& logical_storage,
                                  BoundSelect::RecycledStorage& bound_storage,
                                  SyntaxTree::RecycledStorage* syntax_storage) && noexcept {
  if (impl_ == nullptr) {
    return;
  }
  if (impl_->bound_select.has_value()) {
    bound_storage = std::move(*impl_->bound_select).ReleaseStorageForReuse(syntax_storage);
  }
  impl_->ResetForPool();
  logical_storage.impl_ = std::move(impl_);
}

bool LogicalPlan::valid() const noexcept {
  return impl_ != nullptr && impl_->bound_select.has_value();
}

const BoundSelect& LogicalPlan::bound_select() const noexcept {
  assert(impl_ != nullptr && impl_->bound_select.has_value());
  return *impl_->bound_select;  // NOLINT(bugprone-unchecked-optional-access)
}

std::span<const LogicalNode> LogicalPlan::nodes() const noexcept {
  return impl_ != nullptr ? std::span<const LogicalNode>{impl_->root_query.nodes}
                          : std::span<const LogicalNode>{};
}

const LogicalNode& LogicalPlan::node(LogicalNodeId id) const noexcept {
  return impl_->root_query.nodes[id.value()];
}

LogicalNodeId LogicalPlan::root() const noexcept { return impl_->root_query.root; }

const LogicalQueryPlan& LogicalPlan::query_plan(BoundQueryId id) const noexcept {
  if (impl_ == nullptr || !impl_->bound_select.has_value() ||
      id.value() >= impl_->bound_select->query_count()) {
    std::terminate();
  }
  return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
}

BuildLogicalPlanResult BuildLogicalPlan(BoundSelect bound_select) {
  return planner_detail::LogicalPlanBuilder::Build(std::move(bound_select));
}

BuildLogicalPlanResult BuildLogicalPlanReusing(LogicalPlan::RecycledStorage& storage,
                                               BoundSelect bound_select) {
  return planner_detail::LogicalPlanBuilder::Build(std::move(bound_select), &storage.impl_);
}

LogicalMutationPlan::LogicalMutationPlan(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

LogicalMutationPlan::LogicalMutationPlan(LogicalMutationPlan&&) noexcept = default;

LogicalMutationPlan& LogicalMutationPlan::operator=(LogicalMutationPlan&&) noexcept = default;

LogicalMutationPlan::~LogicalMutationPlan() = default;

bool LogicalMutationPlan::valid() const noexcept { return impl_ != nullptr; }

const BoundStatement& LogicalMutationPlan::bound_statement() const noexcept {
  return impl_->bound_statement;
}

const BoundSelect* LogicalMutationPlan::query_owner() const noexcept {
  return impl_ != nullptr ? BoundStatementQueryOwner(impl_->bound_statement) : nullptr;
}

const LogicalQueryPlan& LogicalMutationPlan::query_plan(BoundQueryId id) const noexcept {
  if (impl_ == nullptr || id.value() == 0U || id.value() > impl_->nested_queries.size()) {
    std::terminate();
  }
  return impl_->nested_queries[id.value() - 1U];
}

const LogicalMutationPayload& LogicalMutationPlan::payload() const noexcept {
  return impl_->payload;
}

BuildLogicalStatementPlanResult BuildLogicalStatementPlan(BoundStatement bound_statement) {
  return planner_detail::LogicalStatementPlanBuilder::Build(std::move(bound_statement));
}

}  // namespace modern_sqlite
