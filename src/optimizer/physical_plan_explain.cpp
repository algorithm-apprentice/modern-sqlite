#include "physical_plan_internal.hpp"

namespace modern_sqlite {

std::string_view PhysicalAccessKindName(PhysicalAccessKind kind) noexcept {
  switch (kind) {
    case PhysicalAccessKind::SingleRow:
      return "single_row";
    case PhysicalAccessKind::Empty:
      return "empty";
    case PhysicalAccessKind::TableScan:
      return "table_scan";
    case PhysicalAccessKind::RowIdLookup:
      return "rowid_lookup";
    case PhysicalAccessKind::RowIdRange:
      return "rowid_range";
    case PhysicalAccessKind::IndexScan:
      return "index_scan";
    case PhysicalAccessKind::AutomaticIndex:
      return "automatic_index";
  }
  return "unknown";
}

std::string_view MutationAccessKindName(MutationAccessKind kind) noexcept {
  switch (kind) {
    case MutationAccessKind::Empty:
      return "empty";
    case MutationAccessKind::TableScan:
      return "table_scan";
    case MutationAccessKind::RowIdLookup:
      return "rowid_lookup";
    case MutationAccessKind::RowIdRange:
      return "rowid_range";
  }
  return "unknown";
}

std::string_view MutationAtomicityName(MutationAtomicity atomicity) noexcept {
  switch (atomicity) {
    case MutationAtomicity::TransactionScope:
      return "transaction";
    case MutationAtomicity::StatementScope:
      return "statement";
  }
  return "unknown";
}

std::string_view PhysicalNodeKindName(PhysicalNodeKind kind) noexcept {
  switch (kind) {
    case PhysicalNodeKind::SingleRow:
      return "single_row";
    case PhysicalNodeKind::Empty:
      return "empty";
    case PhysicalNodeKind::TableScan:
      return "table_scan";
    case PhysicalNodeKind::RowIdLookup:
      return "rowid_lookup";
    case PhysicalNodeKind::RowIdRange:
      return "rowid_range";
    case PhysicalNodeKind::IndexScan:
      return "index_scan";
    case PhysicalNodeKind::Guard:
      return "guard";
    case PhysicalNodeKind::Filter:
      return "filter";
    case PhysicalNodeKind::Limit:
      return "limit";
    case PhysicalNodeKind::Projection:
      return "projection";
    case PhysicalNodeKind::Sort:
      return "sort";
    case PhysicalNodeKind::Output:
      return "output";
    case PhysicalNodeKind::Values:
      return "values";
    case PhysicalNodeKind::Distinct:
      return "distinct";
    case PhysicalNodeKind::Compound:
      return "compound";
    case PhysicalNodeKind::AdvancedOrder:
      return "advanced_order";
    case PhysicalNodeKind::Aggregate:
      return "aggregate";
    case PhysicalNodeKind::Having:
      return "having";
    case PhysicalNodeKind::NestedLoopJoin:
      return "nested_loop_join";
    case PhysicalNodeKind::AutomaticIndex:
      return "automatic_index";
    case PhysicalNodeKind::Recursive:
      return "recursive";
    case PhysicalNodeKind::Window:
      return "window";
  }
  return "unknown";
}

std::string_view OptimizerErrorCodeName(OptimizerErrorCode code) noexcept {
  switch (code) {
    case OptimizerErrorCode::InvalidInput:
      return "invalid_input";
    case OptimizerErrorCode::UnsupportedFeature:
      return "unsupported_feature";
    case OptimizerErrorCode::InternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

namespace {

[[nodiscard]] std::string_view SourceName(const PhysicalQueryView& plan,
                                          BoundSourceKind source_kind,
                                          std::optional<TableId> table) {
  if (source_kind == BoundSourceKind::SchemaTable) {
    return "sqlite_schema";
  }
  if (source_kind == BoundSourceKind::Subquery) {
    return "SUBQUERY";
  }
  if (source_kind == BoundSourceKind::RecursiveWorkingTable) {
    return "RECURSIVE";
  }
  if (source_kind == BoundSourceKind::VirtualTable) {
    return "VIRTUAL";
  }
  return plan.logical_plan().bound_select().catalog()->table(table.value_or(TableId{})).name;
}

void AppendExplainIdentifier(std::string_view name, std::string* output) {
  constexpr std::string_view kHex{"0123456789ABCDEF"};
  output->push_back('"');
  for (const char value : name) {
    const auto byte = static_cast<unsigned char>(value);
    if (byte == static_cast<unsigned char>('"') || byte == static_cast<unsigned char>('\\')) {
      output->push_back('\\');
      output->push_back(static_cast<char>(byte));
    } else if (byte >= 0x20U && byte <= 0x7EU) {
      output->push_back(static_cast<char>(byte));
    } else {
      output->append("\\x");
      output->push_back(kHex[byte >> 4U]);
      output->push_back(kHex[byte & 0x0FU]);
    }
  }
  output->push_back('"');
}

[[nodiscard]] std::string FormatRowIdLookupExplain(const PhysicalQueryView& plan,
                                                   const PhysicalRowIdLookupNode& lookup) {
  std::string line = "SEARCH ";
  AppendExplainIdentifier(SourceName(plan, lookup.source_kind, lookup.table), &line);
  line.append(" USING INTEGER PRIMARY KEY (rowid=?)");
  if (lookup.direction == PhysicalScanDirection::Reverse) {
    line.append(" REVERSE");
  }
  return line;
}

[[nodiscard]] std::string FormatRowIdRangeExplain(const PhysicalQueryView& plan,
                                                  const PhysicalRowIdRangeNode& range) {
  std::string line = "SEARCH ";
  AppendExplainIdentifier(SourceName(plan, range.source_kind, range.table), &line);
  line.append(" USING INTEGER PRIMARY KEY (");
  if (range.lower.has_value()) {
    line.append(range.lower->inclusive ? "rowid>=?" : "rowid>?");
  }
  if (range.lower.has_value() && range.upper.has_value()) {
    line.append(" AND ");
  }
  if (range.upper.has_value()) {
    line.append(range.upper->inclusive ? "rowid<=?" : "rowid<?");
  }
  line.push_back(')');
  if (range.direction == PhysicalScanDirection::Reverse) {
    line.append(" REVERSE");
  }
  return line;
}

[[nodiscard]] std::string ExplainPhysicalQueryNodes(const PhysicalQueryView& plan) {
  const std::span<const PhysicalNode> nodes = plan.nodes();
  if (nodes.empty()) {
    return {};
  }
  if (const auto* recursive = std::get_if<PhysicalRecursiveNode>(&nodes.front().payload);
      recursive != nullptr) {
    std::string out = "RECURSIVE BASE " + std::to_string(recursive->base_query.value()) + " STEP ";
    for (std::size_t i = 0U; i < recursive->step_queries.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out.append(std::to_string(recursive->step_queries[i].value()));
    }
    return out;
  }
  if (const auto* window = std::get_if<PhysicalWindowNode>(&nodes.front().payload);
      window != nullptr) {
    return "WINDOW INPUT " + std::to_string(window->input_query.value());
  }
  if (optimizer_detail::IsAdvancedLogicalPlan(plan.logical_plan())) {
    std::string explain;
    const auto append_line = [&explain](std::string_view line) {
      if (!explain.empty()) {
        explain.push_back('\n');
      }
      explain.append(line);
    };
    for (const PhysicalNode& node : nodes) {
      if (const auto* values = std::get_if<PhysicalValuesNode>(&node.payload); values != nullptr) {
        append_line("VALUES CORE " + std::to_string(values->core_index));
      } else if (const auto* single = std::get_if<PhysicalSingleRowNode>(&node.payload);
                 single != nullptr) {
        append_line("CORE " + std::to_string(single->core_index) + " SCAN CONSTANT ROW");
      } else if (const auto* scan = std::get_if<PhysicalTableScanNode>(&node.payload);
                 scan != nullptr) {
        std::string line = "CORE " + std::to_string(scan->core_index) + " SCAN ";
        AppendExplainIdentifier(SourceName(plan, scan->source_kind, scan->table), &line);
        const auto query_cores = plan.logical_plan().bound_select().query_cores();
        const auto& core = std::get<BoundSelectCore>(query_cores[scan->core_index]);
        if (core.table_sources.size() > 1U) {
          line.append(" SOURCE ").append(std::to_string(scan->source.value()));
        }
        if (scan->direction == PhysicalScanDirection::Reverse) {
          line.append(" REVERSE");
        }
        append_line(line);
      } else if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
                 join != nullptr) {
        append_line("CORE " + std::to_string(join->core_index) + " NESTED LOOP " +
                    (join->join == SourceJoinKind::Comma   ? "COMMA"
                     : join->join == SourceJoinKind::Cross ? "CROSS JOIN"
                     : join->join == SourceJoinKind::Left  ? "LEFT JOIN"
                     : join->join == SourceJoinKind::Right ? "RIGHT JOIN"
                     : join->join == SourceJoinKind::Full  ? "FULL JOIN"
                                                           : "INNER JOIN"));
      } else if (std::holds_alternative<PhysicalEmptyNode>(node.payload)) {
        append_line("EMPTY INPUT");
      } else if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
                 lookup != nullptr) {
        append_line(FormatRowIdLookupExplain(plan, *lookup));
      } else if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&node.payload);
                 range != nullptr) {
        append_line(FormatRowIdRangeExplain(plan, *range));
      } else if (const auto* index_scan = std::get_if<PhysicalIndexScanNode>(&node.payload);
                 index_scan != nullptr) {
        const CatalogSnapshot& catalog = *plan.logical_plan().bound_select().catalog();
        const CatalogTable& table = catalog.table(index_scan->table);
        const CatalogIndex& index = catalog.index(index_scan->index);
        std::string line =
            index_scan->equalities.empty() && !index_scan->range.has_value() ? "SCAN " : "SEARCH ";
        AppendExplainIdentifier(table.name, &line);
        line.append(index_scan->covering ? " USING COVERING INDEX " : " USING INDEX ");
        AppendExplainIdentifier(index.name, &line);
        if (index_scan->direction == PhysicalScanDirection::Reverse) {
          line.append(" REVERSE");
        }
        if (index_scan->two_pass_null_order) {
          line.append(optimizer_detail::kTwoPassNullOrderExplanation);
        }
        append_line(line);
      } else if (const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&node.payload);
                 automatic != nullptr) {
        std::string line = "CORE " + std::to_string(automatic->core_index) + " SEARCH ";
        AppendExplainIdentifier(SourceName(plan, automatic->source_kind, automatic->table), &line);
        line.append(" SOURCE ").append(std::to_string(automatic->source.value()));
        line.append(automatic->construction_predicates.empty()
                        ? " USING AUTOMATIC COVERING INDEX"
                        : " USING AUTOMATIC PARTIAL COVERING INDEX");
        append_line(line);
      } else if (const auto* aggregate = std::get_if<PhysicalAggregateNode>(&node.payload);
                 aggregate != nullptr) {
        std::string line = "AGGREGATE CORE " + std::to_string(aggregate->core_index) + " ";
        switch (aggregate->strategy) {
          case PhysicalAggregateStrategy::Global:
            line.append("GLOBAL");
            break;
          case PhysicalAggregateStrategy::IndexedMinMax:
            line.append("INDEXED MIN/MAX");
            break;
          case PhysicalAggregateStrategy::OrderedGroup:
            line.append("GROUPS USING INPUT ORDER");
            break;
          case PhysicalAggregateStrategy::SortedGroup:
            line.append("GROUPS USING TEMP SORTER");
            break;
        }
        append_line(line);
      } else if (const auto* having = std::get_if<PhysicalHavingNode>(&node.payload);
                 having != nullptr) {
        append_line("HAVING CORE " + std::to_string(having->core_index));
      } else if (const auto* sort = std::get_if<PhysicalSortNode>(&node.payload); sort != nullptr) {
        if (sort->input_order_satisfied()) {
          append_line("ORDER USING INPUT ORDER");
        } else if (sort->ordered_prefix != 0U) {
          append_line("ORDER USING INPUT PREFIX " + std::to_string(sort->ordered_prefix));
        } else {
          append_line("ORDER USING SORTER");
        }
      } else if (const auto* distinct = std::get_if<PhysicalDistinctNode>(&node.payload);
                 distinct != nullptr) {
        append_line("DISTINCT CORE " + std::to_string(distinct->core_index) +
                    (distinct->strategy == PhysicalDistinctStrategy::OrderedStream
                         ? " USING INPUT ORDER"
                         : " USING EPHEMERAL RELATION"));
      } else if (const auto* compound = std::get_if<PhysicalCompoundNode>(&node.payload);
                 compound != nullptr) {
        std::string strategy;
        switch (compound->strategy) {
          case PhysicalCompoundStrategy::Concatenate:
            strategy = "CONCATENATE";
            break;
          case PhysicalCompoundStrategy::UnionLimitOne:
            strategy = "UNION LIMIT ONE";
            break;
          case PhysicalCompoundStrategy::OrderedMerge:
            strategy = "ORDERED MERGE";
            break;
          case PhysicalCompoundStrategy::EphemeralSet:
            strategy = "EPHEMERAL SET";
            break;
        }
        append_line("COMPOUND USING " + strategy);
      } else if (const auto* order = std::get_if<PhysicalAdvancedOrderNode>(&node.payload);
                 order != nullptr) {
        if (order->input_order_satisfied()) {
          append_line("ORDER USING INPUT ORDER");
        } else if (order->ordered_prefix != 0U) {
          append_line("ORDER USING INPUT PREFIX " + std::to_string(order->ordered_prefix));
        } else {
          append_line(order->set_then_order ? "ORDER SET RESULT" : "ORDER ARM STREAMS");
        }
      }
    }
    return explain;
  }
  const PhysicalNode& access = nodes[0];
  std::string explain;
  if (std::holds_alternative<PhysicalSingleRowNode>(access.payload)) {
    explain = "SCAN CONSTANT ROW";
  } else if (std::holds_alternative<PhysicalEmptyNode>(access.payload)) {
    explain = "EMPTY RESULT";
  } else if (const auto* scan = std::get_if<PhysicalTableScanNode>(&access.payload);
             scan != nullptr) {
    explain = "SCAN ";
    AppendExplainIdentifier(SourceName(plan, scan->source_kind, scan->table), &explain);
  } else if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&access.payload);
             range != nullptr) {
    explain = FormatRowIdRangeExplain(plan, *range);
  } else if (const auto* index_scan = std::get_if<PhysicalIndexScanNode>(&access.payload);
             index_scan != nullptr) {
    const BoundQueryView bound_select = plan.logical_plan().bound_select();
    const CatalogSnapshot& catalog = *bound_select.catalog();
    const CatalogTable& table = catalog.table(index_scan->table);
    const CatalogIndex& index = catalog.index(index_scan->index);
    const bool constrained = !index_scan->equalities.empty() || index_scan->range.has_value();
    explain = constrained ? "SEARCH " : "SCAN ";
    AppendExplainIdentifier(table.name, &explain);
    explain.append(index_scan->covering ? " USING COVERING INDEX " : " USING INDEX ");
    AppendExplainIdentifier(index.name, &explain);
    if (constrained) {
      explain.append(" (");
      bool first = true;
      const auto append_constraint = [&](ColumnId column, bool is_expression,
                                         std::string_view operation) {
        if (!first) {
          explain.append(" AND ");
        }
        first = false;
        if (is_expression) {
          explain.append("<expr>");
        } else {
          AppendExplainIdentifier(table.columns[column.value].name, &explain);
        }
        explain.append(operation);
      };
      for (const PhysicalIndexEquality& equality : index_scan->equalities) {
        append_constraint(equality.column, equality.is_expression,
                          equality.reject_null ? "=?" : " IS ?");
      }
      if (index_scan->range.has_value() && index_scan->range->lower.has_value()) {
        append_constraint(index_scan->range->column, index_scan->range->is_expression,
                          index_scan->range->lower->inclusive ? ">=?" : ">?");
      }
      if (index_scan->range.has_value() && index_scan->range->upper.has_value()) {
        append_constraint(index_scan->range->column, index_scan->range->is_expression,
                          index_scan->range->upper->inclusive ? "<=?" : "<?");
      }
      explain.push_back(')');
    }
    if (index_scan->two_pass_null_order) {
      explain.append(optimizer_detail::kTwoPassNullOrderExplanation);
    }
  } else {
    explain = FormatRowIdLookupExplain(plan, std::get<PhysicalRowIdLookupNode>(access.payload));
  }

  const BoundQueryView bound_select = plan.logical_plan().bound_select();
  for (const PhysicalNode& node : nodes) {
    const auto* sort = std::get_if<PhysicalSortNode>(&node.payload);
    if (sort == nullptr) {
      continue;
    }
    explain.append("\nSORT ");
    explain.append(std::to_string(sort->terms.size()));
    explain.append(sort->terms.size() == 1U ? " TERM (" : " TERMS (");
    for (std::size_t index = 0; index < sort->terms.size(); ++index) {
      if (index != 0U) {
        explain.append(", ");
      }
      const BoundOrderingTerm& term = sort->terms[index];
      explain.append("COLLATE ");
      AppendExplainIdentifier(bound_select.collations()[term.collation.value()].name, &explain);
      explain.append(term.order == SortOrder::Descending ? " DESC " : " ASC ");
      explain.append(term.null_placement == BoundNullPlacement::Last ? "NULLS LAST"
                                                                     : "NULLS FIRST");
    }
    if (sort->input_order_satisfied()) {
      explain.append(") USING INPUT ORDER");
    } else if (sort->ordered_prefix != 0U) {
      explain.append(") USING INPUT PREFIX ").append(std::to_string(sort->ordered_prefix));
    } else {
      explain.append(") USING SORTER");
    }
    break;
  }
  return explain;
}

[[nodiscard]] std::string ExplainPhysicalQuery(const PhysicalQueryView& plan) {
  if (!plan.valid()) {
    return {};
  }
  std::string explain = ExplainPhysicalQueryNodes(plan);
  const auto cores = plan.logical_plan().bound_select().query_cores();
  for (const PhysicalCoreAccessPlan& access : plan.core_access_plans()) {
    if (access.search_limited) {
      explain.append("\nCORE ").append(std::to_string(access.core_index)).append(" SEARCH LIMITED");
    }
    if (access.ordered_inner_loop) {
      explain.append("\nCORE ")
          .append(std::to_string(access.core_index))
          .append(" ORDERED INNER LOOP");
    }
    if (access.source_order.empty()) {
      continue;
    }
    const auto& core = std::get<BoundSelectCore>(cores[access.core_index]);
    const bool declared_order = std::ranges::equal(
        access.source_order,
        core.table_sources |
            std::views::transform([](const BoundTableSource& source) { return source.id; }));
    if (!declared_order) {
      explain.append("\nCORE ").append(std::to_string(access.core_index)).append(" LOOP ORDER");
      for (const BoundSourceId source : access.source_order) {
        explain.push_back(' ');
        explain.append(std::to_string(source.value()));
      }
    }
  }
  return explain;
}

}  // namespace

std::string ExplainPhysicalPlan(const PhysicalPlan& plan) {
  if (!plan.valid()) {
    return {};
  }
  std::string explain = ExplainPhysicalQuery(PhysicalQueryView{plan});
  const BoundSelect& bound = plan.logical_plan().bound_select();
  for (std::size_t index = 1; index < bound.query_count(); ++index) {
    const BoundQueryId id{static_cast<std::uint32_t>(index)};
    const BoundQuery& q = bound.query(id);
    if (q.elided || q.decorrelation_helper) {
      continue;
    }
    const bool decorr = q.decorrelated.has_value() && plan.query_plan(id).use_decorrelated;
    const BoundQueryDestination dest = q.destination;
    explain.append(decorr
                       ? (dest == BoundQueryDestination::Exists ? "\nDECORRELATED EXISTS SUBQUERY "
                                                                : "\nDECORRELATED SCALAR SUBQUERY ")
                       : (dest == BoundQueryDestination::Exists         ? "\nEXISTS SUBQUERY "
                          : dest == BoundQueryDestination::Membership   ? "\nIN SUBQUERY "
                          : dest == BoundQueryDestination::Materialized ? "\nMATERIALIZE "
                                                                        : "\nSCALAR SUBQUERY "));
    explain.append(std::to_string(index)).push_back('\n');
    const BoundQueryId shown_id = decorr ? q.decorrelated->build_query : id;
    explain.append(ExplainPhysicalQuery(PhysicalQueryView{plan, shown_id}));
  }
  return explain;
}

[[nodiscard]] bool IsSimpleSqlIdent(std::string_view text) noexcept {
  if (text.empty()) {
    return false;
  }
  for (const char ch : text) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::string FormatQueryPlanDetailLine(std::string_view line) {
  std::string out;
  out.reserve(line.size());
  std::size_t i = 0U;
  while (i < line.size()) {
    if (line[i] == '"') {
      const std::size_t close = line.find('"', i + 1U);
      if (close != std::string_view::npos) {
        const std::string_view inner = line.substr(i + 1U, close - i - 1U);
        if (IsSimpleSqlIdent(inner)) {
          out.append(inner);
          i = close + 1U;
          continue;
        }
      }
    }
    out.push_back(line[i]);
    ++i;
  }
  return out;
}

std::vector<ExplainQueryPlanRow> ExplainQueryPlanRows(const PhysicalPlan& plan) {
  if (!plan.valid()) {
    return {};
  }
  std::vector<ExplainQueryPlanRow> rows;
  std::int64_t next_id = 1;
  const auto emit_lines = [&](std::string_view text, std::int64_t parent_id) {
    std::size_t pos = 0U;
    while (pos <= text.size()) {
      const std::size_t nl = text.find('\n', pos);
      const std::string_view line =
          nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
      if (!line.empty()) {
        rows.push_back(ExplainQueryPlanRow{
            .id = next_id++,
            .parent = parent_id,
            .notused = 0,
            .detail = FormatQueryPlanDetailLine(line),
        });
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1U;
    }
  };

  emit_lines(ExplainPhysicalQueryNodes(PhysicalQueryView{plan}), 0);
  const BoundSelect& bound = plan.logical_plan().bound_select();
  for (std::size_t index = 1U; index < bound.query_count(); ++index) {
    const BoundQueryId qid{static_cast<std::uint32_t>(index)};
    const BoundQuery& q = bound.query(qid);
    if (q.elided || q.decorrelation_helper) {
      continue;
    }
    const bool decorr = q.decorrelated.has_value() && plan.query_plan(qid).use_decorrelated;
    const BoundQueryDestination dest = q.destination;
    std::string header =
        decorr ? (dest == BoundQueryDestination::Exists ? "DECORRELATED EXISTS SUBQUERY "
                                                        : "DECORRELATED SCALAR SUBQUERY ")
               : (dest == BoundQueryDestination::Exists         ? "EXISTS SUBQUERY "
                  : dest == BoundQueryDestination::Membership   ? "IN SUBQUERY "
                  : dest == BoundQueryDestination::Materialized ? "MATERIALIZE "
                                                                : "SCALAR SUBQUERY ");
    header.append(std::to_string(index));
    const std::int64_t sub_parent = next_id++;
    rows.push_back(ExplainQueryPlanRow{
        .id = sub_parent,
        .parent = 0,
        .notused = 0,
        .detail = std::move(header),
    });
    const BoundQueryId shown_id = decorr ? q.decorrelated->build_query : qid;
    emit_lines(ExplainPhysicalQueryNodes(PhysicalQueryView{plan, shown_id}), sub_parent);
  }
  return rows;
}

std::vector<ExplainQueryPlanRow> ExplainMutationQueryPlanRows(
    const PhysicalMutationPlan& mutation) {
  std::vector<ExplainQueryPlanRow> rows;
  if (!mutation.valid()) {
    return rows;
  }
  std::int64_t next_id = 1;
  const auto emit_lines = [&](std::string_view text, std::int64_t parent_id) {
    std::size_t pos = 0U;
    while (pos <= text.size()) {
      const std::size_t nl = text.find('\n', pos);
      const std::string_view line =
          nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
      if (!line.empty()) {
        rows.push_back(ExplainQueryPlanRow{
            .id = next_id++,
            .parent = parent_id,
            .notused = 0,
            .detail = FormatQueryPlanDetailLine(line),
        });
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1U;
    }
  };
  const BoundStatement& bound_stmt = mutation.logical_plan().bound_statement();
  const auto emit_access = [&](std::string_view table_name, const PhysicalMutationAccess& access) {
    if (access.kind == MutationAccessKind::Empty) {
      return;
    }
    std::string detail;
    if (access.kind == MutationAccessKind::RowIdLookup) {
      detail = "SEARCH ";
      if (IsSimpleSqlIdent(table_name)) {
        detail.append(table_name);
      } else {
        AppendExplainIdentifier(table_name, &detail);
      }
      detail.append(" USING INTEGER PRIMARY KEY (rowid=?)");
    } else if (access.kind == MutationAccessKind::RowIdRange) {
      detail = "SEARCH ";
      if (IsSimpleSqlIdent(table_name)) {
        detail.append(table_name);
      } else {
        AppendExplainIdentifier(table_name, &detail);
      }
      detail.append(" USING INTEGER PRIMARY KEY (");
      if (access.lower_bound.has_value()) {
        detail.append(access.lower_bound->inclusive ? "rowid>=?" : "rowid>?");
      }
      if (access.lower_bound.has_value() && access.upper_bound.has_value()) {
        detail.append(" AND ");
      }
      if (access.upper_bound.has_value()) {
        detail.append(access.upper_bound->inclusive ? "rowid<=?" : "rowid<?");
      }
      detail.push_back(')');
    } else {
      detail = "SCAN ";
      if (IsSimpleSqlIdent(table_name)) {
        detail.append(table_name);
      } else {
        AppendExplainIdentifier(table_name, &detail);
      }
    }
    rows.push_back(ExplainQueryPlanRow{
        .id = next_id++,
        .parent = 0,
        .notused = 0,
        .detail = std::move(detail),
    });
  };
  std::optional<BoundQueryId> insert_source_qid;
  if (const auto* upd = std::get_if<PhysicalUpdateMutation>(&mutation.payload()); upd != nullptr) {
    if (const auto* bound_upd = std::get_if<BoundUpdate>(&bound_stmt); bound_upd != nullptr) {
      emit_access(bound_upd->target().table_name, upd->access);
    }
  } else if (const auto* del = std::get_if<PhysicalDeleteMutation>(&mutation.payload());
             del != nullptr) {
    if (const auto* bound_del = std::get_if<BoundDelete>(&bound_stmt); bound_del != nullptr) {
      emit_access(bound_del->target().table_name, del->access);
    }
  } else if (std::holds_alternative<PhysicalInsertMutation>(mutation.payload())) {
    if (const auto* bound_ins = std::get_if<BoundInsert>(&bound_stmt); bound_ins != nullptr) {
      insert_source_qid = bound_ins->source_query();
    }
  }

  if (const BoundSelect* owner = mutation.logical_plan().query_owner();
      owner != nullptr && owner->query_count() > 1U) {
    for (std::size_t idx = 1U; idx < owner->query_count(); ++idx) {
      const BoundQueryId qid{static_cast<std::uint32_t>(idx)};
      if (owner->query(qid).elided) {
        continue;
      }
      const PhysicalQueryView view{
          LogicalQueryView{*owner, mutation.logical_plan().query_plan(qid)},
          mutation.query_plan(qid), mutation.options()};
      if (!view.valid() || view.nodes().empty()) {
        continue;
      }
      if (insert_source_qid.has_value() && *insert_source_qid == qid) {
        emit_lines(ExplainPhysicalQueryNodes(view), 0);
      } else {
        const BoundQueryDestination dest = owner->query(qid).destination;
        std::string header = dest == BoundQueryDestination::Exists         ? "EXISTS SUBQUERY "
                             : dest == BoundQueryDestination::Membership   ? "IN SUBQUERY "
                             : dest == BoundQueryDestination::Materialized ? "MATERIALIZE "
                                                                           : "SCALAR SUBQUERY ";
        header.append(std::to_string(idx));
        const std::int64_t sub_parent = next_id++;
        rows.push_back(ExplainQueryPlanRow{
            .id = sub_parent,
            .parent = 0,
            .notused = 0,
            .detail = std::move(header),
        });
        emit_lines(ExplainPhysicalQueryNodes(view), sub_parent);
      }
    }
  }
  return rows;
}

}  // namespace modern_sqlite
