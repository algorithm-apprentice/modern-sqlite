#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_triggers_internal.hpp"

namespace modern_sqlite::session_detail::trigger_internal {

Status ValidateBoundSelectHasNoAggOrWindow(const BoundSelect& bound_select,
                                           std::string_view context_label,
                                           bool allow_from_subquery_window) {
  const BoundQuery& root = bound_select.root_query();
  if (root.window != nullptr) {
    return std::unexpected(Error::Create(
        ErrorCode::Generic, "misuse of window function in " + std::string{context_label}));
  }
  if (root.core_count > 0U && root.core_begin < bound_select.query_cores().size()) {
    const auto* core = std::get_if<BoundSelectCore>(&bound_select.query_cores()[root.core_begin]);
    if (core != nullptr) {
      if (core->aggregate.has_value()) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic, "misuse of aggregate in " + std::string{context_label}));
      }
      if (!allow_from_subquery_window) {
        for (const BoundTableSource& src : core->table_sources) {
          if (src.subquery.has_value() && bound_select.query(*src.subquery).window != nullptr) {
            return std::unexpected(Error::Create(
                ErrorCode::Generic, "misuse of window function in " + std::string{context_label}));
          }
        }
      }
    }
  }
  return {};
}

Result<ExpandedUpdateAssignments> ExpandTableUpdateAssignments(
    std::string_view full_sql, const SyntaxTree& tree, const CatalogSnapshot& catalog,
    TableId table_id, std::span<const UpdateAssignment> assignments,
    std::string_view with_prefix_sql,
    std::span<const TriggeredParameterOccurrence> param_occurrences) {
  const CatalogTable& table = catalog.table(table_id);
  ExpandedUpdateAssignments out;
  const auto push_target = [&](SourceSpan col_span, bool from_subquery, std::size_t eval_slot,
                               SourceSpan expr_span) -> Status {
    auto col_name = DequoteIdent(tree, col_span);
    if (!col_name.has_value()) {
      return std::unexpected(std::move(col_name.error()));
    }
    if (const auto found = catalog.FindColumn(table_id, *col_name); found.has_value()) {
      if (table.columns[found->value].is_generated()) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic,
            "cannot UPDATE generated column \"" + table.columns[found->value].name + "\""));
      }
      out.updated_cols.push_back(table.columns[found->value].name);
      out.targets.push_back(TableUpdateTarget{
          .column = found->value,
          .is_rowid = table.rowid_alias.has_value() && *table.rowid_alias == *found,
          .from_subquery_tuple = from_subquery,
          .eval_slot = eval_slot,
          .expr_span = expr_span,
      });
      return {};
    }
    if (!table.without_rowid && IsRowIdAliasName(*col_name)) {
      out.updated_cols.push_back(*col_name);
      if (table.rowid_alias.has_value()) {
        out.updated_cols.push_back(table.columns[table.rowid_alias->value].name);
      }
      out.targets.push_back(TableUpdateTarget{
          .column = table.rowid_alias.has_value()
                        ? std::optional<std::size_t>{table.rowid_alias->value}
                        : std::nullopt,
          .is_rowid = true,
          .from_subquery_tuple = from_subquery,
          .eval_slot = eval_slot,
          .expr_span = expr_span,
      });
      return {};
    }
    return std::unexpected(Error::Create(ErrorCode::Generic, "no such column: " + *col_name));
  };

  for (const UpdateAssignment& assign : assignments) {
    if (!assign.is_column_list()) {
      const std::size_t slot = out.scalar_eval_count++;
      if (auto ok =
              push_target(assign.column, false, slot, tree.expression(assign.expression).span);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      continue;
    }
    if (!assign.tuple_expressions.empty()) {
      if (assign.tuple_expressions.size() != assign.columns.size()) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic, std::to_string(assign.columns.size()) + " columns assigned " +
                                    std::to_string(assign.tuple_expressions.size()) + " values"));
      }
      for (std::size_t ci = 0U; ci < assign.columns.size(); ++ci) {
        const std::size_t slot = out.scalar_eval_count++;
        if (auto ok = push_target(assign.columns[ci], false, slot,
                                  tree.expression(assign.tuple_expressions[ci]).span);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
      continue;
    }
    if (assign.columns.size() == 1U) {
      const std::size_t slot = out.scalar_eval_count++;
      if (auto ok = push_target(assign.columns.front(), false, slot,
                                tree.expression(assign.expression).span);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      continue;
    }
    const std::optional<SourceSpan> subq_span = UnwrappedSubquerySpan(tree, assign.expression);
    if (!subq_span.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        std::to_string(assign.columns.size()) + " columns assigned 1 values"));
    }
    const std::size_t group_begin = out.targets.size();
    for (const SourceSpan col_span : assign.columns) {
      if (auto ok = push_target(col_span, true, 0U, *subq_span); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
    out.subquery_tuples.push_back(SubqueryTupleGroup{
        .target_begin = group_begin,
        .target_count = assign.columns.size(),
        .subquery_sql = FormatSubqueryWithPrefix(with_prefix_sql, tree, assign.expression, full_sql,
                                                 param_occurrences),
        .raw_subquery_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, *subq_span),
    });
  }
  return out;
}

Result<ProbedUpdateFromCapture> ProbeUpdateFromColumnSchema(
    std::string_view find_sql, bool target_is_last, const CatalogSnapshotPtr& catalog,
    std::size_t star_result_offset, const SessionRegistrationSnapshot* registrations,
    const TriggerBindContext* outer_ctx) {
  auto parsed = ParseOne(Utf8View{find_sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "unable to parse UPDATE FROM probe"));
  }
  const SyntaxTree ast_copy_owner = [&]() {
    auto p2 = ParseOne(Utf8View{find_sql});
    return std::move(*p2->tree);
  }();
  auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations),
                             BindOptions{}, outer_ctx);
  if (!bound.has_value()) {
    return std::unexpected(Error::Create(bound.error().base_error_code(), bound.error().detail));
  }
  const auto& parsed_sel = std::get<SelectStatement>(ast_copy_owner.statement());
  const auto& parsed_core = std::get<SelectCore>(parsed_sel.first);
  const auto& bsel = std::get<BoundSelect>(*bound);
  const auto all_cols = bsel.source_columns();
  const auto& root_core =
      std::get<BoundSelectCore>(bsel.query_cores()[bsel.root_query().core_begin]);
  const auto root_sources = root_core.table_sources;

  const auto extract_qual = [&](const TableSource& src) -> std::string {
    if (src.alias.has_value()) {
      if (auto d = DequoteIdent(ast_copy_owner, *src.alias); d.has_value()) {
        return std::move(*d);
      }
    }
    if (!src.name.parts.empty()) {
      if (auto d = DequoteIdent(ast_copy_owner, src.name.parts.back()); d.has_value()) {
        return std::move(*d);
      }
    }
    return {};
  };
  const auto count_star_cols = [&](const BoundTableSource& src) -> std::size_t {
    std::size_t n = 0U;
    for (std::size_t ci = 0U; ci < src.source_column_count; ++ci) {
      const BoundSourceColumn& sc = all_cols[src.source_column_begin + ci];
      if (!sc.hidden && !sc.merged_into.has_value()) {
        ++n;
      }
    }
    return n;
  };
  const auto is_outer_cte = [&](std::string_view name) -> bool {
    if (!parsed_sel.with_clause.has_value()) {
      return false;
    }
    for (const CommonTableExpression& cte : parsed_sel.with_clause->expressions) {
      if (auto d = DequoteIdent(ast_copy_owner, cte.name);
          d.has_value() && CatalogNamesEqual(*d, name)) {
        return true;
      }
    }
    return false;
  };
  const auto schema_of_bound_source = [&](const TableSource& ast_src,
                                          const BoundTableSource& src) -> std::string {
    if (const auto tbl_id = src.table;
        src.kind == BoundSourceKind::CatalogTable && tbl_id.has_value()) {
      const auto db_idx = catalog->table(*tbl_id).database_index;
      if (const auto sname = catalog->SchemaNameForDatabase(db_idx); sname.has_value()) {
        return std::string{*sname};
      }
      return "main";
    }
    if (src.kind == BoundSourceKind::VirtualTable) {
      return "main";
    }
    if (src.kind == BoundSourceKind::Subquery && !ast_src.is_parenthesized_join &&
        !ast_src.name.parts.empty()) {
      if (ast_src.name.parts.size() == 2U) {
        if (auto s = DequoteIdent(ast_copy_owner, ast_src.name.parts.front()); s.has_value()) {
          if (CatalogNamesEqual(*s, "temp")) {
            return "temp";
          }
          if (CatalogNamesEqual(*s, catalog->schema_name())) {
            return std::string{catalog->schema_name()};
          }
          return *s;
        }
      } else if (auto n = DequoteIdent(ast_copy_owner, ast_src.name.parts.back());
                 n.has_value() && !is_outer_cte(*n)) {
        if (catalog->FindView(*n, SchemaScope::Temp).has_value()) {
          return "temp";
        }
        if (catalog->FindView(*n, SchemaScope::Main).has_value()) {
          return "main";
        }
      }
    }
    return {};
  };

  struct FlatSourceInfo {
    std::string qualifier{};
    std::string schema_name{};
    bool has_rowid = false;
    bool duplicate_columns_ambiguous = false;
    std::vector<bool> outer_merged_cols{};
    std::vector<bool> outer_joined_cols{};
    const BoundTableSource* bound_src = nullptr;
  };
  std::vector<FlatSourceInfo> flat_sources;
  bool any_aliased_paren_dup_col = false;
  const auto flatten_source =
      [&](auto&& self, const TableSource& ast_src, const BoundTableSource& bound_src,
          bool inside_paren_join, const std::vector<bool>* parent_merged_flags,
          const std::vector<bool>* parent_joined_flags, std::size_t* parent_vis_cursor) -> void {
    if (ast_src.is_parenthesized_join && (!ast_src.alias.has_value() || inside_paren_join) &&
        ast_src.subquery.has_value() && bound_src.subquery.has_value()) {
      const auto* inner_ast_core =
          std::get_if<SelectCore>(&ast_copy_owner.select_query(*ast_src.subquery).first);
      const BoundQuery& inner_bq = bsel.query(*bound_src.subquery);
      const auto* inner_bound_core =
          std::get_if<BoundSelectCore>(&bsel.query_cores()[inner_bq.core_begin]);
      if (inner_ast_core != nullptr && inner_bound_core != nullptr &&
          inner_ast_core->from.size() == inner_bound_core->table_sources.size()) {
        std::vector<bool> local_merged_flags;
        std::vector<bool> local_joined_flags;
        for (std::size_t ci = 0U; ci < bound_src.source_column_count; ++ci) {
          const BoundSourceColumn& sc = all_cols[bound_src.source_column_begin + ci];
          if (sc.hidden) {
            continue;
          }
          bool merged = sc.merged_into.has_value();
          bool joined = sc.joined_value.has_value();
          if (!merged && parent_merged_flags != nullptr && parent_vis_cursor != nullptr) {
            if (*parent_vis_cursor < parent_merged_flags->size()) {
              merged = (*parent_merged_flags)[*parent_vis_cursor];
            }
            if (parent_joined_flags != nullptr &&
                *parent_vis_cursor < parent_joined_flags->size()) {
              joined = joined || (*parent_joined_flags)[*parent_vis_cursor];
            }
            ++(*parent_vis_cursor);
          }
          local_merged_flags.push_back(merged);
          local_joined_flags.push_back(!merged && joined);
        }
        std::size_t local_cursor = 0U;
        for (std::size_t j = 0U; j < inner_ast_core->from.size(); ++j) {
          self(self, inner_ast_core->from[j], inner_bound_core->table_sources[j], true,
               &local_merged_flags, &local_joined_flags, &local_cursor);
        }
        return;
      }
    }
    if (ast_src.is_parenthesized_join && ast_src.alias.has_value()) {
      for (std::size_t i = 0U; i < bound_src.source_column_count && !any_aliased_paren_dup_col;
           ++i) {
        const BoundSourceColumn& a = all_cols[bound_src.source_column_begin + i];
        if (a.hidden || a.merged_into.has_value()) {
          continue;
        }
        for (std::size_t j = i + 1U; j < bound_src.source_column_count; ++j) {
          const BoundSourceColumn& b = all_cols[bound_src.source_column_begin + j];
          if (!b.hidden && !b.merged_into.has_value() && CatalogNamesEqual(a.name, b.name)) {
            any_aliased_paren_dup_col = true;
            break;
          }
        }
      }
    }
    std::vector<bool> outer_merged_cols;
    std::vector<bool> outer_joined_cols;
    if (parent_merged_flags != nullptr && parent_vis_cursor != nullptr) {
      outer_merged_cols.resize(bound_src.source_column_count, false);
      outer_joined_cols.resize(bound_src.source_column_count, false);
      for (std::size_t ci = 0U; ci < bound_src.source_column_count; ++ci) {
        const BoundSourceColumn& sc = all_cols[bound_src.source_column_begin + ci];
        if (sc.hidden || sc.merged_into.has_value()) {
          continue;
        }
        if (*parent_vis_cursor < parent_merged_flags->size()) {
          outer_merged_cols[ci] = (*parent_merged_flags)[*parent_vis_cursor];
        }
        if (parent_joined_flags != nullptr && *parent_vis_cursor < parent_joined_flags->size()) {
          outer_joined_cols[ci] = (*parent_joined_flags)[*parent_vis_cursor];
        }
        ++(*parent_vis_cursor);
      }
    }
    bool has_rid = false;
    if (!inside_paren_join) {
      if (const auto tbl_id = bound_src.table;
          bound_src.kind == BoundSourceKind::CatalogTable && tbl_id.has_value()) {
        has_rid = !catalog->table(*tbl_id).without_rowid;
      } else if (bound_src.kind == BoundSourceKind::VirtualTable) {
        has_rid = !bound_src.virtual_without_rowid();
      }
    }
    flat_sources.push_back(FlatSourceInfo{
        .qualifier = extract_qual(ast_src),
        .schema_name = schema_of_bound_source(ast_src, bound_src),
        .has_rowid = has_rid,
        .duplicate_columns_ambiguous = ast_src.is_parenthesized_join,
        .outer_merged_cols = std::move(outer_merged_cols),
        .outer_joined_cols = std::move(outer_joined_cols),
        .bound_src = &bound_src,
    });
  };
  for (std::size_t i = 0U; i < root_sources.size() && i < parsed_core.from.size(); ++i) {
    flatten_source(flatten_source, parsed_core.from[i], root_sources[i], false, nullptr, nullptr,
                   nullptr);
  }

  const auto qual_prefix_for = [&](std::size_t flat_idx,
                                   bool rowid_only) -> std::optional<std::string> {
    const std::string_view qual = flat_sources[flat_idx].qualifier;
    const std::string_view schema_name = flat_sources[flat_idx].schema_name;
    if (qual.empty()) {
      return std::nullopt;
    }
    std::size_t q_hits = 0U;
    std::size_t sq_hits = 0U;
    for (const FlatSourceInfo& fs : flat_sources) {
      if (rowid_only && !fs.has_rowid) {
        continue;
      }
      if (CatalogNamesEqual(fs.qualifier, qual)) {
        ++q_hits;
        if (!schema_name.empty() && CatalogNamesEqual(fs.schema_name, schema_name)) {
          ++sq_hits;
        }
      }
    }
    if (q_hits == 1U) {
      return QuoteSqlIdentifier(qual) + ".";
    }
    if (!schema_name.empty() && sq_hits == 1U) {
      return QuoteSqlIdentifier(schema_name) + "." + QuoteSqlIdentifier(qual) + ".";
    }
    return std::nullopt;
  };
  const auto column_unique_for_qual = [&](std::size_t owner_flat_idx,
                                          std::string_view col_name) -> bool {
    const std::string_view qual = flat_sources[owner_flat_idx].qualifier;
    if (qual.empty()) {
      return false;
    }
    for (std::size_t i = 0U; i < flat_sources.size(); ++i) {
      if (i == owner_flat_idx || !CatalogNamesEqual(flat_sources[i].qualifier, qual)) {
        continue;
      }
      const BoundTableSource& src = *flat_sources[i].bound_src;
      for (std::size_t ci = 0U; ci < src.source_column_count; ++ci) {
        if (CatalogNamesEqual(all_cols[src.source_column_begin + ci].name, col_name)) {
          return false;
        }
      }
    }
    return true;
  };
  const auto column_globally_unique = [&](std::string_view col_name) -> bool {
    std::size_t hits = 0U;
    for (const FlatSourceInfo& fs : flat_sources) {
      const BoundTableSource& src = *fs.bound_src;
      for (std::size_t ci = 0U; ci < src.source_column_count; ++ci) {
        const BoundSourceColumn& sc = all_cols[src.source_column_begin + ci];
        const bool outer_merged = ci < fs.outer_merged_cols.size() && fs.outer_merged_cols[ci];
        if (sc.hidden || sc.merged_into.has_value() || outer_merged) {
          continue;
        }
        if (CatalogNamesEqual(sc.name, col_name)) {
          ++hits;
          if (!fs.duplicate_columns_ambiguous) {
            break;
          }
        }
      }
    }
    return hits == 1U;
  };

  ProbedUpdateFromCapture out;
  std::size_t total_star_cols = 0U;
  for (const BoundTableSource& src : root_sources) {
    total_star_cols += count_star_cols(src);
  }
  bool any_dup_qual = false;
  for (std::size_t i = 0U; i < flat_sources.size() && !any_dup_qual; ++i) {
    if (flat_sources[i].qualifier.empty()) {
      continue;
    }
    for (std::size_t j = i + 1U; j < flat_sources.size(); ++j) {
      if (CatalogNamesEqual(flat_sources[i].qualifier, flat_sources[j].qualifier)) {
        any_dup_qual = true;
        break;
      }
    }
  }
  out.use_wildcard = !any_dup_qual && !any_aliased_paren_dup_col;
  std::size_t extra_cursor =
      out.use_wildcard ? (star_result_offset + total_star_cols) : star_result_offset;
  std::size_t star_cursor = star_result_offset;
  std::size_t from_begin = 0U;
  std::size_t from_end = root_sources.size();
  std::size_t flat_cursor = 0U;
  if (root_sources.size() >= 2U) {
    if (target_is_last) {
      from_end = root_sources.size() - 1U;
    } else {
      star_cursor += count_star_cols(root_sources[0]);
      from_begin = 1U;
      flat_cursor = 1U;
    }
  } else {
    return out;
  }

  const auto collect_pair = [&](auto&& self, const TableSource& ast_src,
                                const BoundTableSource& bound_src, bool inside_paren_join) -> void {
    if (ast_src.is_parenthesized_join && (!ast_src.alias.has_value() || inside_paren_join) &&
        ast_src.subquery.has_value() && bound_src.subquery.has_value()) {
      const auto* inner_ast_core =
          std::get_if<SelectCore>(&ast_copy_owner.select_query(*ast_src.subquery).first);
      const BoundQuery& inner_bq = bsel.query(*bound_src.subquery);
      const auto* inner_bound_core =
          std::get_if<BoundSelectCore>(&bsel.query_cores()[inner_bq.core_begin]);
      if (inner_ast_core != nullptr && inner_bound_core != nullptr &&
          inner_ast_core->from.size() == inner_bound_core->table_sources.size()) {
        for (std::size_t j = 0U; j < inner_ast_core->from.size(); ++j) {
          self(self, inner_ast_core->from[j], inner_bound_core->table_sources[j], true);
        }
        return;
      }
    }
    const std::size_t cur_flat_idx = flat_cursor++;
    FromSourceColumnSchema schema;
    schema.qualifier = flat_sources[cur_flat_idx].qualifier;
    schema.schema_name = flat_sources[cur_flat_idx].schema_name;
    schema.duplicate_columns_ambiguous = ast_src.is_parenthesized_join;
    if (const auto tbl_id = bound_src.table;
        bound_src.kind == BoundSourceKind::CatalogTable && tbl_id.has_value()) {
      schema.base_table_name = catalog->table(*tbl_id).name;
    } else if (bound_src.kind == BoundSourceKind::VirtualTable) {
      schema.base_table_name = std::string{bound_src.virtual_table_name()};
    } else {
      schema.base_table_name = schema.qualifier;
    }
    const std::optional<std::string> col_prefix = qual_prefix_for(cur_flat_idx, false);
    const auto& outer_merged_cols = flat_sources[cur_flat_idx].outer_merged_cols;
    const auto& outer_joined_cols = flat_sources[cur_flat_idx].outer_joined_cols;
    for (std::size_t ci = 0U; ci < bound_src.source_column_count; ++ci) {
      const BoundSourceColumn& sc = all_cols[bound_src.source_column_begin + ci];
      if (sc.hidden) {
        continue;
      }
      const bool merged_away =
          sc.merged_into.has_value() || (ci < outer_merged_cols.size() && outer_merged_cols[ci]);
      const bool has_joined_value =
          sc.joined_value.has_value() || (ci < outer_joined_cols.size() && outer_joined_cols[ci]);
      if (!out.use_wildcard) {
        schema.column_names.emplace_back(sc.name);
        schema.column_affinities.push_back(sc.affinity);
        schema.column_collations.emplace_back(sc.collation_name.empty() ? std::string_view{"BINARY"}
                                                                        : sc.collation_name);
        schema.merged_using_hidden.push_back(merged_away);
        if (col_prefix.has_value()) {
          out.extra_capture_sql.append(", " + *col_prefix + QuoteSqlIdentifier(sc.name));
        } else if (!schema.qualifier.empty() && column_unique_for_qual(cur_flat_idx, sc.name)) {
          out.extra_capture_sql.append(", " + QuoteSqlIdentifier(schema.qualifier) + "." +
                                       QuoteSqlIdentifier(sc.name));
        } else if (schema.qualifier.empty() && column_globally_unique(sc.name)) {
          out.extra_capture_sql.append(", " + QuoteSqlIdentifier(sc.name));
        } else {
          out.extra_capture_sql.append(", NULL");
        }
        const std::size_t val_idx = extra_cursor++;
        schema.value_result_indices.emplace_back(val_idx);
        if (merged_away) {
          schema.unqualified_result_indices.emplace_back(std::nullopt);
        } else if (has_joined_value && !schema.qualifier.empty() &&
                   column_globally_unique(sc.name)) {
          out.extra_capture_sql.append(", " + QuoteSqlIdentifier(sc.name));
          schema.unqualified_result_indices.emplace_back(extra_cursor++);
        } else {
          schema.unqualified_result_indices.emplace_back(val_idx);
        }
        continue;
      }
      if (merged_away) {
        if (!col_prefix.has_value()) {
          continue;
        }
        schema.column_names.emplace_back(sc.name);
        schema.column_affinities.push_back(sc.affinity);
        schema.column_collations.emplace_back(sc.collation_name.empty() ? std::string_view{"BINARY"}
                                                                        : sc.collation_name);
        schema.merged_using_hidden.push_back(true);
        out.extra_capture_sql.append(", " + *col_prefix + QuoteSqlIdentifier(sc.name));
        schema.value_result_indices.emplace_back(extra_cursor++);
        schema.unqualified_result_indices.emplace_back(std::nullopt);
        continue;
      }
      const std::size_t star_idx = star_cursor++;
      schema.column_names.emplace_back(sc.name);
      schema.column_affinities.push_back(sc.affinity);
      schema.column_collations.emplace_back(sc.collation_name.empty() ? std::string_view{"BINARY"}
                                                                      : sc.collation_name);
      schema.merged_using_hidden.push_back(false);
      if (has_joined_value && col_prefix.has_value()) {
        out.extra_capture_sql.append(", " + *col_prefix + QuoteSqlIdentifier(sc.name));
        schema.value_result_indices.emplace_back(extra_cursor++);
        schema.unqualified_result_indices.emplace_back(star_idx);
      } else {
        schema.value_result_indices.emplace_back(star_idx);
        schema.unqualified_result_indices.emplace_back(star_idx);
      }
    }
    if (!inside_paren_join && bound_src.kind == BoundSourceKind::CatalogTable) {
      if (const auto tbl_id = bound_src.table; tbl_id.has_value()) {
        const CatalogTable& ftbl = catalog->table(*tbl_id);
        if (!ftbl.without_rowid) {
          schema.has_rowid = true;
          if (ftbl.rowid_alias.has_value()) {
            const std::string& rid_col = ftbl.columns[ftbl.rowid_alias->value].name;
            for (std::size_t k = 0U; k < schema.column_names.size(); ++k) {
              if (CatalogNamesEqual(schema.column_names[k], rid_col)) {
                schema.rowid_alias = k;
                break;
              }
            }
          }
          if (!schema.rowid_alias.has_value()) {
            if (const auto rref = RowIdReferenceForTable(ftbl); rref.has_value()) {
              if (const auto rprefix = qual_prefix_for(cur_flat_idx, true); rprefix.has_value()) {
                out.extra_capture_sql.append(", " + *rprefix + *rref);
                schema.rowid_result_index = extra_cursor++;
              }
            }
          }
        }
      }
    } else if (!inside_paren_join && bound_src.kind == BoundSourceKind::VirtualTable &&
               !bound_src.virtual_without_rowid()) {
      schema.has_rowid = true;
      std::string_view rref;
      for (const std::string_view candidate : {"_rowid_", "rowid", "oid"}) {
        const bool shadowed = std::ranges::any_of(schema.column_names, [&](const std::string& col) {
          return CatalogNamesEqual(col, candidate);
        });
        if (!shadowed) {
          rref = candidate;
          break;
        }
      }
      if (!rref.empty()) {
        if (const auto rprefix = qual_prefix_for(cur_flat_idx, true); rprefix.has_value()) {
          out.extra_capture_sql.append(", " + *rprefix + std::string{rref});
          schema.rowid_result_index = extra_cursor++;
        }
      }
    }
    out.schemas.push_back(std::move(schema));
  };

  for (std::size_t i = from_begin; i < from_end && i < parsed_core.from.size(); ++i) {
    collect_pair(collect_pair, parsed_core.from[i], root_sources[i], false);
  }
  return out;
}

std::vector<CapturedFromRow> BuildFromTriggerRows(std::span<const FromSourceColumnSchema> schemas,
                                                  std::span<const SqlValue> result_row) {
  std::vector<CapturedFromRow> out;
  out.reserve(schemas.size());
  for (const FromSourceColumnSchema& fs : schemas) {
    TriggerRowValues tr;
    tr.has_rowid = fs.has_rowid;
    tr.duplicate_columns_ambiguous = fs.duplicate_columns_ambiguous;
    tr.rowid_alias = fs.rowid_alias;
    tr.column_names = fs.column_names;
    tr.column_affinities = fs.column_affinities;
    tr.column_collations = fs.column_collations;
    tr.merged_using_hidden = fs.merged_using_hidden;
    const std::size_t ncols = fs.column_names.size();
    tr.values.reserve(ncols);
    tr.unqualified_values.reserve(ncols);
    bool any_unqual_diff = false;
    for (std::size_t c = 0U; c < ncols; ++c) {
      const std::optional<std::size_t> val_idx =
          c < fs.value_result_indices.size() ? fs.value_result_indices[c] : std::nullopt;
      if (val_idx.has_value() && *val_idx < result_row.size()) {
        tr.values.push_back(result_row[*val_idx].Clone());
      } else {
        tr.values.emplace_back();
      }
      const std::optional<std::size_t> unqual_idx = c < fs.unqualified_result_indices.size()
                                                        ? fs.unqualified_result_indices[c]
                                                        : std::nullopt;
      if (unqual_idx.has_value() && unqual_idx != val_idx && *unqual_idx < result_row.size()) {
        tr.unqualified_values.emplace_back(result_row[*unqual_idx].Clone());
        any_unqual_diff = true;
      } else {
        tr.unqualified_values.emplace_back(std::nullopt);
      }
    }
    if (!any_unqual_diff) {
      tr.unqualified_values.clear();
    }
    if (fs.has_rowid) {
      if (const auto ra = fs.rowid_alias; ra.has_value() && *ra < tr.values.size()) {
        tr.rowid = tr.values[*ra].integer_value().value_or(-1);
      } else if (const auto ri = fs.rowid_result_index; ri.has_value() && *ri < result_row.size()) {
        tr.rowid = result_row[*ri].integer_value().value_or(-1);
      }
    }
    out.push_back(CapturedFromRow{
        .schema_name = fs.schema_name,
        .qualifier = fs.qualifier,
        .base_table_name = fs.base_table_name,
        .row = std::move(tr),
    });
  }
  return out;
}

Status ValidateSubqueryTupleGroupsForRow(
    const CatalogSnapshotPtr& catalog, const TriggerRowValues& dummy_target,
    std::string_view target_schema, std::string_view target_qualifier,
    std::span<SubqueryTupleGroup> groups, std::span<const FromSourceColumnSchema> from_schemas,
    bool* schema_check, const SessionRegistrationSnapshot* registrations,
    const TriggerBindContext* outer_ctx) {
  if (groups.empty()) {
    return {};
  }
  std::vector<TriggerRowValues> dummy_from_rows;
  std::vector<TriggerNamedRow> extra_outer;
  dummy_from_rows.reserve(from_schemas.size());
  extra_outer.reserve(from_schemas.size());
  for (const FromSourceColumnSchema& fs : from_schemas) {
    TriggerRowValues row;
    row.has_rowid = fs.has_rowid;
    row.duplicate_columns_ambiguous = fs.duplicate_columns_ambiguous;
    row.rowid_alias = fs.rowid_alias;
    row.column_names = fs.column_names;
    row.column_affinities = fs.column_affinities;
    row.column_collations = fs.column_collations;
    row.merged_using_hidden = fs.merged_using_hidden;
    row.values.resize(fs.column_names.size());
    dummy_from_rows.push_back(std::move(row));
  }
  for (std::size_t i = 0U; i < from_schemas.size(); ++i) {
    extra_outer.push_back(TriggerNamedRow{
        .schema_name = from_schemas[i].schema_name,
        .qualifier = from_schemas[i].qualifier,
        .row = &dummy_from_rows[i],
    });
  }
  const TriggerBindContext sub_ctx{
      .old_row = outer_ctx != nullptr ? outer_ctx->old_row : nullptr,
      .new_row = outer_ctx != nullptr ? outer_ctx->new_row : nullptr,
      .excluded_row = outer_ctx != nullptr ? outer_ctx->excluded_row : nullptr,
      .returning_row = &dummy_target,
      .returning_schema_name = target_schema,
      .returning_table_name = target_qualifier,
      .extra_outer_rows = extra_outer,
      .conflict_override = ConflictAction::Abort,
  };
  for (SubqueryTupleGroup& grp : groups) {
    auto parsed = ParseOne(Utf8View{grp.subquery_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "invalid multi-column subquery in UPDATE SET"));
    }
    auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations),
                               BindOptions{}, &sub_ctx);
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(Error::Create(bound.error().base_error_code(), bound.error().detail));
    }
    const auto* sel = std::get_if<BoundSelect>(&*bound);
    if (sel == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "invalid multi-column subquery in UPDATE SET"));
    }
    const std::size_t actual_cols = sel->result_columns().size();
    if (actual_cols != grp.target_count) {
      return std::unexpected(Error::Create(ErrorCode::Generic,
                                           std::to_string(grp.target_count) + " columns assigned " +
                                               std::to_string(actual_cols) + " values"));
    }
    grp.is_uncorrelated = from_schemas.empty() &&
                          std::ranges::none_of(sel->expressions(), [](const BoundExpression& expr) {
                            return expr.properties.outer_trigger_row_ref;
                          });
  }
  return {};
}

Status ValidateSubqueryTupleGroups(const CatalogSnapshotPtr& catalog, const CatalogTable& table,
                                   std::string_view target_qualifier,
                                   std::span<SubqueryTupleGroup> groups,
                                   std::span<const FromSourceColumnSchema> from_schemas,
                                   bool* schema_check,
                                   const SessionRegistrationSnapshot* registrations,
                                   const TriggerBindContext* outer_ctx) {
  if (groups.empty()) {
    return {};
  }
  TriggerRowValues dummy_target;
  dummy_target.has_rowid = !table.without_rowid;
  dummy_target.rowid_alias = table.rowid_alias.has_value()
                                 ? std::optional<std::size_t>{table.rowid_alias->value}
                                 : std::nullopt;
  dummy_target.column_names.reserve(table.columns.size());
  dummy_target.column_affinities.reserve(table.columns.size());
  dummy_target.column_collations.reserve(table.columns.size());
  dummy_target.values.resize(table.columns.size());
  for (const CatalogColumn& col : table.columns) {
    dummy_target.column_names.push_back(col.name);
    dummy_target.column_affinities.push_back(col.affinity);
    dummy_target.column_collations.push_back(col.collation_name);
  }
  const auto db_sname = catalog->SchemaNameForDatabase(table.database_index);
  const std::string_view target_schema =
      db_sname.has_value() ? *db_sname : std::string_view{"main"};
  return ValidateSubqueryTupleGroupsForRow(catalog, dummy_target, target_schema, target_qualifier,
                                           groups, from_schemas, schema_check, registrations,
                                           outer_ctx);
}

Result<std::vector<IgnoredOuterColumn>> CollectIgnoredOuterSubqueryColumns(
    const SessionAuthorizerState* authorizer, const CatalogSnapshotPtr& catalog,
    std::string_view with_sql, const FormattedUpdateFrom& join_from,
    std::span<const SubqueryTupleGroup> groups, const char* trigger_or_view,
    const SessionRegistrationSnapshot* registrations, const TriggerBindContext* outer_ctx) {
  std::vector<IgnoredOuterColumn> ignored;
  if (authorizer == nullptr || authorizer->callback == nullptr || groups.empty()) {
    return ignored;
  }
  std::string probe_sql{with_sql};
  probe_sql.append("SELECT ");
  for (std::size_t i = 0U; i < groups.size(); ++i) {
    if (i > 0U) {
      probe_sql.append(", ");
    }
    probe_sql.append("(EXISTS (");
    probe_sql.append(groups[i].raw_subquery_sql.empty() ? groups[i].subquery_sql
                                                        : groups[i].raw_subquery_sql);
    probe_sql.append("))");
  }
  probe_sql.append(" FROM ");
  probe_sql.append(join_from.from_sql);
  auto parsed = ParseOne(Utf8View{probe_sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return ignored;
  }
  auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations),
                             BindOptions{}, outer_ctx);
  if (!bound.has_value()) {
    return ignored;
  }
  const auto* bsel = std::get_if<BoundSelect>(&*bound);
  if (bsel == nullptr) {
    return ignored;
  }
  std::size_t max_src_id = 0U;
  for (const BoundQueryCore& qc : bsel->query_cores()) {
    if (const auto* sc = std::get_if<BoundSelectCore>(&qc); sc != nullptr) {
      for (const BoundTableSource& src : sc->table_sources) {
        max_src_id = std::max(max_src_id, static_cast<std::size_t>(src.id.value()) + 1U);
      }
    }
  }
  std::vector<const BoundTableSource*> source_by_id(max_src_id, nullptr);
  for (const BoundQueryCore& qc : bsel->query_cores()) {
    if (const auto* sc = std::get_if<BoundSelectCore>(&qc); sc != nullptr) {
      for (const BoundTableSource& src : sc->table_sources) {
        source_by_id[src.id.value()] = &src;
      }
    }
  }
  struct TrackedExpr {
    std::size_t expr_idx = 0;
    std::string schema_name{};
    std::string table_name{};
    std::string col_name{};
  };
  std::vector<TrackedExpr> tracked;
  const auto cols = bsel->source_columns();
  const auto exprs = bsel->expressions();
  for (std::size_t ei = 0U; ei < exprs.size(); ++ei) {
    if (const auto* ce = std::get_if<BoundColumnExpression>(&exprs[ei].payload); ce != nullptr) {
      const std::size_t ci = ce->column.value();
      if (ci >= cols.size()) {
        continue;
      }
      if (const auto tbl_id = cols[ci].catalog_table; tbl_id.has_value()) {
        const CatalogTable& tbl = catalog->table(*tbl_id);
        const auto sname = catalog->SchemaNameForDatabase(tbl.database_index);
        tracked.push_back(TrackedExpr{
            .expr_idx = ei,
            .schema_name = sname.has_value() ? std::string{*sname} : std::string{"main"},
            .table_name = tbl.name,
            .col_name = std::string{cols[ci].name},
        });
      } else if (const std::size_t sid = cols[ci].source.value();
                 sid < source_by_id.size() && source_by_id[sid] != nullptr &&
                 source_by_id[sid]->kind == BoundSourceKind::VirtualTable &&
                 !source_by_id[sid]->virtual_table_name().empty()) {
        tracked.push_back(TrackedExpr{
            .expr_idx = ei,
            .schema_name = "main",
            .table_name = std::string{source_by_id[sid]->virtual_table_name()},
            .col_name = std::string{cols[ci].name},
        });
      }
    }
  }
  auto auth =
      AuthorizeBoundStatement(*authorizer, *bound, *catalog,
                              AuthorizeSelectOptions{
                                  .emit_select_action = false,
                                  .skip_table_only_read_check = true,
                                  .skip_last_root_source_table_only_read = join_from.target_is_last,
                                  .trigger_or_view = trigger_or_view,
                              });
  if (!auth.has_value()) {
    return std::unexpected(std::move(auth.error()));
  }
  const auto after_exprs = std::get<BoundSelect>(*bound).expressions();
  for (const TrackedExpr& tr : tracked) {
    if (tr.expr_idx < after_exprs.size() &&
        std::holds_alternative<BoundLiteralExpression>(after_exprs[tr.expr_idx].payload)) {
      ignored.push_back(IgnoredOuterColumn{
          .schema_name = tr.schema_name,
          .table_name = tr.table_name,
          .column_name = tr.col_name,
      });
    }
  }
  return ignored;
}

void ApplyIgnoredColumnsMask(TriggerRowValues& row, std::string_view schema_name,
                             std::string_view table_name,
                             std::span<const IgnoredOuterColumn> ignored_cols) {
  if (ignored_cols.empty() || table_name.empty()) {
    return;
  }
  for (const IgnoredOuterColumn& entry : ignored_cols) {
    if (!CatalogNamesEqual(entry.table_name, table_name)) {
      continue;
    }
    if (!schema_name.empty() && !entry.schema_name.empty() &&
        !CatalogNamesEqual(entry.schema_name, schema_name)) {
      continue;
    }
    for (std::size_t i = 0U; i < row.column_names.size(); ++i) {
      if (CatalogNamesEqual(row.column_names[i], entry.column_name)) {
        if (i < row.values.size()) {
          row.values[i] = SqlValue{};
        }
        if (i < row.unqualified_values.size() && row.unqualified_values[i].has_value()) {
          row.unqualified_values[i] = SqlValue{};
        }
      }
    }
  }
}

Status ValidateComplexUpdateAtPrepare(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, TableId table_id,
    std::span<const TriggeredParameterOccurrence> param_occurrences, bool* schema_check,
    const SessionRegistrationSnapshot* registrations) {
  const auto& upd = std::get<UpdateStatement>(tree.statement());
  const CatalogTable& table = catalog->table(table_id);
  const std::string_view full_sql = tree.source().bytes();
  std::string with_sql;
  if (upd.with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, upd.with_clause->span);
    with_sql.push_back(' ');
  }
  auto expanded = ExpandTableUpdateAssignments(full_sql, tree, *catalog, table_id, upd.assignments,
                                               with_sql, param_occurrences);
  if (!expanded.has_value()) {
    return std::unexpected(std::move(expanded.error()));
  }
  std::string alias_sql;
  std::string target_qual = table.name;
  if (upd.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *upd.alias);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    target_qual = *decoded;
    alias_sql = " AS " + QuoteSqlIdentifier(*decoded);
  }
  const std::string target_from =
      QualifiedTableSql(*catalog, table) + alias_sql + FormatIndexHintSql(tree, upd.index_hint);
  const FormattedUpdateFrom join_from =
      FormatUpdateJoinFromClause(full_sql, tree, upd, target_from, param_occurrences);
  std::string probe_sql = with_sql + "SELECT ";
  if (expanded->scalar_eval_count == 0U) {
    probe_sql.append("1");
  } else {
    bool first = true;
    for (const TableUpdateTarget& t : expanded->targets) {
      if (t.from_subquery_tuple) {
        continue;
      }
      if (!first) {
        probe_sql.append(", ");
      }
      first = false;
      probe_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, t.expr_span));
    }
  }
  probe_sql.append(" FROM " + join_from.from_sql);
  if (upd.where.has_value()) {
    probe_sql.append(" WHERE ");
    probe_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                  tree.expression(*upd.where).span));
  }
  auto parsed = ParseOne(Utf8View{probe_sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "invalid UPDATE statement"));
  }
  auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations),
                             BindOptions{}, nullptr);
  if (!bound.has_value()) {
    if (schema_check != nullptr) {
      *schema_check = bound.error().requires_schema_check;
    }
    return std::unexpected(Error::Create(bound.error().base_error_code(), bound.error().detail));
  }
  if (auto ok =
          ValidateBoundSelectHasNoAggOrWindow(std::get<BoundSelect>(*bound), "UPDATE",
                                              /*allow_from_subquery_window=*/!upd.from.empty());
      !ok.has_value()) {
    return ok;
  }
  if (!expanded->subquery_tuples.empty()) {
    std::vector<FromSourceColumnSchema> from_schemas;
    if (!upd.from.empty()) {
      const std::string from_probe = with_sql + "SELECT 1 FROM " + join_from.from_sql;
      auto probed = ProbeUpdateFromColumnSchema(from_probe, join_from.target_is_last, catalog, 0U,
                                                registrations, nullptr);
      if (!probed.has_value()) {
        return std::unexpected(std::move(probed.error()));
      }
      from_schemas = std::move(probed->schemas);
    }
    if (auto ok =
            ValidateSubqueryTupleGroups(catalog, table, target_qual, expanded->subquery_tuples,
                                        from_schemas, schema_check, registrations, nullptr);
        !ok.has_value()) {
      return ok;
    }
  }
  return {};
}

Status ValidateViewDmlAtPrepare(const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
                                ViewId view_id,
                                std::span<const TriggeredParameterOccurrence> param_occurrences,
                                bool* schema_check,
                                const SessionRegistrationSnapshot* registrations) {
  const CatalogView& view = catalog->view(view_id);
  const std::string probe_sql = "SELECT * FROM " + QualifiedViewSql(*catalog, view) + " WHERE 0";
  auto probe_parsed = ParseOne(Utf8View{probe_sql});
  if (!probe_parsed.has_value() || !probe_parsed->tree.has_value()) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "unable to parse view probe"));
  }
  auto probe_bound =
      BindStatement(std::move(*probe_parsed->tree), catalog, BindEnvOrCore(registrations));
  if (!probe_bound.has_value()) {
    if (schema_check != nullptr) {
      *schema_check = probe_bound.error().requires_schema_check;
    }
    return std::unexpected(
        Error::Create(probe_bound.error().base_error_code(), probe_bound.error().detail));
  }
  const auto& bound_select = std::get<BoundSelect>(*probe_bound);
  std::vector<std::string> view_cols;
  view_cols.reserve(bound_select.result_columns().size());
  for (const BoundResultColumn& col : bound_select.result_columns()) {
    view_cols.emplace_back(col.name);
  }
  const auto has_view_col = [&](std::string_view name) {
    return std::ranges::any_of(view_cols,
                               [name](const std::string& c) { return CatalogNamesEqual(c, name); });
  };
  const std::string_view full_sql = tree.source().bytes();
  const auto bind_check_select = [&](std::string_view check_sql,
                                     std::optional<std::string_view> forbid_agg_label =
                                         std::nullopt,
                                     bool allow_from_subq_win = false) -> Result<std::size_t> {
    auto parsed = ParseOne(Utf8View{check_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "invalid view DML expression"));
    }
    auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(Error::Create(bound.error().base_error_code(), bound.error().detail));
    }
    const auto& bsel = std::get<BoundSelect>(*bound);
    if (forbid_agg_label.has_value()) {
      if (auto ok =
              ValidateBoundSelectHasNoAggOrWindow(bsel, *forbid_agg_label, allow_from_subq_win);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
    return bsel.result_columns().size();
  };

  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    if (std::holds_alternative<InsertDefaultValuesSource>(ins->source)) {
      if (!ins->columns.empty()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic,
                          "0 values for " + std::to_string(ins->columns.size()) + " columns"));
      }
      return {};
    }
    for (const SourceSpan col_span : ins->columns) {
      auto col_name = DequoteIdent(tree, col_span);
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      if (!has_view_col(*col_name)) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic, "table " + view.name + " has no column named " + *col_name));
      }
    }
    const std::size_t target_count = ins->columns.empty() ? view_cols.size() : ins->columns.size();
    std::string check_sql;
    if (ins->with_clause.has_value()) {
      check_sql.append(
          RewriteSpanWithIndexedParams(full_sql, param_occurrences, ins->with_clause->span));
      check_sql.push_back(' ');
    }
    if (const auto* vals = std::get_if<InsertValuesSource>(&ins->source); vals != nullptr) {
      check_sql.append("SELECT ");
      for (std::size_t i = 0; i < vals->values.size(); ++i) {
        if (i > 0U) {
          check_sql.append(", ");
        }
        check_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                      tree.expression(vals->values[i]).span));
      }
    } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins->source); sel != nullptr) {
      check_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, sel->span));
    }
    auto src_cols = bind_check_select(check_sql);
    if (!src_cols.has_value()) {
      return std::unexpected(std::move(src_cols.error()));
    }
    if (*src_cols != target_count) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic,
          std::to_string(*src_cols) + " values for " + std::to_string(target_count) + " columns"));
    }
    return {};
  }
  if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    std::string with_sql;
    if (upd->with_clause.has_value()) {
      with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, upd->with_clause->span);
      with_sql.push_back(' ');
    }
    std::string alias_sql;
    std::string target_qual = view.name;
    if (upd->alias.has_value()) {
      auto decoded = DequoteIdent(tree, *upd->alias);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      target_qual = *decoded;
      alias_sql = " AS " + QuoteSqlIdentifier(*decoded);
    }
    std::vector<SourceSpan> scalar_spans;
    std::vector<SubqueryTupleGroup> subq_groups;
    for (const UpdateAssignment& a : upd->assignments) {
      for (std::size_t ci = 0U; ci < a.column_count(); ++ci) {
        auto col_name = DequoteIdent(tree, a.column_span(ci));
        if (!col_name.has_value()) {
          return std::unexpected(std::move(col_name.error()));
        }
        if (!has_view_col(*col_name)) {
          return std::unexpected(Error::Create(ErrorCode::Generic, "no such column: " + *col_name));
        }
      }
      if (!a.is_column_list() || (a.columns.size() == 1U && a.tuple_expressions.empty())) {
        scalar_spans.push_back(tree.expression(a.expression).span);
      } else if (!a.tuple_expressions.empty()) {
        if (a.tuple_expressions.size() != a.columns.size()) {
          return std::unexpected(Error::Create(
              ErrorCode::Generic, std::to_string(a.columns.size()) + " columns assigned " +
                                      std::to_string(a.tuple_expressions.size()) + " values"));
        }
        for (const ExpressionId eid : a.tuple_expressions) {
          scalar_spans.push_back(tree.expression(eid).span);
        }
      } else {
        const auto subq_span = UnwrappedSubquerySpan(tree, a.expression);
        if (!subq_span.has_value()) {
          return std::unexpected(Error::Create(
              ErrorCode::Generic, std::to_string(a.columns.size()) + " columns assigned 1 values"));
        }
        subq_groups.push_back(SubqueryTupleGroup{
            .target_begin = 0U,
            .target_count = a.columns.size(),
            .subquery_sql =
                FormatSubqueryWithPrefix(with_sql, tree, a.expression, full_sql, param_occurrences),
            .raw_subquery_sql =
                RewriteSpanWithIndexedParams(full_sql, param_occurrences, *subq_span),
        });
      }
    }
    const std::string view_from = QualifiedViewSql(*catalog, view) + alias_sql;
    const FormattedUpdateFrom join_from =
        FormatUpdateJoinFromClause(full_sql, tree, *upd, view_from, param_occurrences);
    std::string check_sql = with_sql + "SELECT ";
    if (scalar_spans.empty()) {
      check_sql.append("1");
    } else {
      for (std::size_t i = 0U; i < scalar_spans.size(); ++i) {
        if (i > 0U) {
          check_sql.append(", ");
        }
        check_sql.append(
            RewriteSpanWithIndexedParams(full_sql, param_occurrences, scalar_spans[i]));
      }
    }
    check_sql.append(" FROM " + join_from.from_sql);
    if (upd->where.has_value()) {
      check_sql.append(" WHERE ");
      check_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                    tree.expression(*upd->where).span));
    }
    auto ok = bind_check_select(check_sql, std::string_view{"UPDATE"}, !upd->from.empty());
    if (!ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    if (!subq_groups.empty()) {
      std::vector<FromSourceColumnSchema> from_schemas;
      if (!upd->from.empty()) {
        const std::string from_probe = with_sql + "SELECT 1 FROM " + join_from.from_sql;
        auto probed = ProbeUpdateFromColumnSchema(from_probe, join_from.target_is_last, catalog, 0U,
                                                  registrations, nullptr);
        if (!probed.has_value()) {
          return std::unexpected(std::move(probed.error()));
        }
        from_schemas = std::move(probed->schemas);
      }
      TriggerRowValues dummy_view;
      dummy_view.has_rowid = false;
      dummy_view.column_names = view_cols;
      dummy_view.column_affinities.assign(view_cols.size(), TypeAffinity::None);
      dummy_view.column_collations.assign(view_cols.size(), "BINARY");
      dummy_view.values.resize(view_cols.size());
      const std::string_view view_schema =
          view.scope == SchemaScope::Temp ? std::string_view{"temp"} : std::string_view{"main"};
      if (auto v_ok = ValidateSubqueryTupleGroupsForRow(catalog, dummy_view, view_schema,
                                                        target_qual, subq_groups, from_schemas,
                                                        schema_check, registrations, nullptr);
          !v_ok.has_value()) {
        return v_ok;
      }
    }
    return {};
  }
  if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    if (del->where.has_value()) {
      std::string check_sql;
      if (del->with_clause.has_value()) {
        check_sql.append(
            RewriteSpanWithIndexedParams(full_sql, param_occurrences, del->with_clause->span));
        check_sql.push_back(' ');
      }
      std::string alias_sql;
      if (del->alias.has_value()) {
        auto decoded = DequoteIdent(tree, *del->alias);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        alias_sql = " AS " + QuoteSqlIdentifier(*decoded);
      }
      check_sql.append("SELECT 1 FROM " + QualifiedViewSql(*catalog, view) + alias_sql + " WHERE ");
      check_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                    tree.expression(*del->where).span));
      auto ok = bind_check_select(check_sql);
      if (!ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
    return {};
  }
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PrepareViewUpdateFrame(
    std::string_view full_sql, const SyntaxTree& tree, const UpdateStatement& upd, ViewId view_id,
    ConflictAction effective_conflict, std::span<const std::string> updated_cols,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx) {
  const CatalogView& view = ctx_.catalog->view(view_id);
  auto view_cols = ProbeViewColumns(view);
  if (!view_cols.has_value()) {
    return std::unexpected(std::move(view_cols.error()));
  }
  std::string with_sql;
  if (upd.with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, upd.with_clause->span);
    with_sql.push_back(' ');
  }
  std::string alias_sql;
  std::string target_qual = view.name;
  if (upd.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *upd.alias);
    if (!decoded.has_value()) {
      return std::unexpected(MakeFailure(std::move(decoded.error())));
    }
    target_qual = *decoded;
    alias_sql = " AS " + QuoteSqlIdentifier(*decoded);
  }
  const std::string_view view_schema =
      view.scope == SchemaScope::Temp ? std::string_view{"temp"} : std::string_view{"main"};
  const std::string qual_dot =
      QuoteSqlIdentifier(view_schema) + "." + QuoteSqlIdentifier(target_qual) + ".";

  struct ViewAssignSlot {
    std::size_t col_idx = 0;
    bool from_subquery = false;
    std::size_t eval_slot = 0;
  };
  std::vector<ViewAssignSlot> assign_slots;
  std::vector<SourceSpan> scalar_expr_spans;
  std::vector<SubqueryTupleGroup> subq_groups;
  for (const UpdateAssignment& a : upd.assignments) {
    const auto resolve_vcol = [&](SourceSpan span) -> Result<std::size_t> {
      auto name = DequoteIdent(tree, span);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      for (std::size_t i = 0U; i < view_cols->size(); ++i) {
        if (CatalogNamesEqual((*view_cols)[i], *name)) {
          return i;
        }
      }
      return std::unexpected(Error::Create(ErrorCode::Generic, "no such column: " + *name));
    };
    if (!a.is_column_list() || (a.columns.size() == 1U && a.tuple_expressions.empty())) {
      auto slot = resolve_vcol(a.column);
      if (!slot.has_value()) {
        return std::unexpected(MakeFailure(std::move(slot.error())));
      }
      assign_slots.push_back(ViewAssignSlot{
          .col_idx = *slot,
          .from_subquery = false,
          .eval_slot = scalar_expr_spans.size(),
      });
      scalar_expr_spans.push_back(tree.expression(a.expression).span);
    } else if (!a.tuple_expressions.empty()) {
      if (a.tuple_expressions.size() != a.columns.size()) {
        return std::unexpected(MakeFailure(Error::Create(
            ErrorCode::Generic, std::to_string(a.columns.size()) + " columns assigned " +
                                    std::to_string(a.tuple_expressions.size()) + " values")));
      }
      for (std::size_t ci = 0U; ci < a.columns.size(); ++ci) {
        auto slot = resolve_vcol(a.columns[ci]);
        if (!slot.has_value()) {
          return std::unexpected(MakeFailure(std::move(slot.error())));
        }
        assign_slots.push_back(ViewAssignSlot{
            .col_idx = *slot,
            .from_subquery = false,
            .eval_slot = scalar_expr_spans.size(),
        });
        scalar_expr_spans.push_back(tree.expression(a.tuple_expressions[ci]).span);
      }
    } else {
      const auto subq_span = UnwrappedSubquerySpan(tree, a.expression);
      if (!subq_span.has_value()) {
        return std::unexpected(MakeFailure(Error::Create(
            ErrorCode::Generic, std::to_string(a.columns.size()) + " columns assigned 1 values")));
      }
      const std::size_t begin = assign_slots.size();
      for (const SourceSpan cspan : a.columns) {
        auto slot = resolve_vcol(cspan);
        if (!slot.has_value()) {
          return std::unexpected(MakeFailure(std::move(slot.error())));
        }
        assign_slots.push_back(ViewAssignSlot{.col_idx = *slot, .from_subquery = true});
      }
      subq_groups.push_back(SubqueryTupleGroup{
          .target_begin = begin,
          .target_count = a.columns.size(),
          .subquery_sql =
              FormatSubqueryWithPrefix(with_sql, tree, a.expression, full_sql, param_occurrences),
          .raw_subquery_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, *subq_span),
      });
    }
  }

  const std::string view_from = QualifiedViewSql(*ctx_.catalog, view) + alias_sql;
  const FormattedUpdateFrom join_from =
      FormatUpdateJoinFromClause(full_sql, tree, upd, view_from, param_occurrences);
  const std::size_t ncols = view_cols->size();
  const bool need_from_rows = !upd.from.empty() && !subq_groups.empty();
  ProbedUpdateFromCapture probed_from;
  if (need_from_rows) {
    const std::string from_probe = with_sql + "SELECT 1 FROM " + join_from.from_sql;
    auto probed = ProbeUpdateFromColumnSchema(from_probe, join_from.target_is_last, ctx_.catalog,
                                              ncols + scalar_expr_spans.size(), ctx_.registrations,
                                              trigger_bind_ctx);
    if (!probed.has_value()) {
      return std::unexpected(MakeFailure(std::move(probed.error())));
    }
    probed_from = std::move(*probed);
  }
  if (!subq_groups.empty()) {
    TriggerRowValues dummy_view;
    dummy_view.has_rowid = false;
    dummy_view.column_names = *view_cols;
    dummy_view.column_affinities.assign(ncols, TypeAffinity::None);
    dummy_view.column_collations.assign(ncols, "BINARY");
    dummy_view.values.resize(ncols);
    if (auto ok = ValidateSubqueryTupleGroupsForRow(ctx_.catalog, dummy_view, view_schema,
                                                    target_qual, subq_groups, probed_from.schemas,
                                                    nullptr, ctx_.registrations, trigger_bind_ctx);
        !ok.has_value()) {
      return std::unexpected(MakeFailure(std::move(ok.error())));
    }
  }

  if (trigger_bind_ctx != nullptr) {
    std::string agg_check_sql = with_sql + "SELECT ";
    if (scalar_expr_spans.empty()) {
      agg_check_sql.append("1");
    } else {
      for (std::size_t i = 0U; i < scalar_expr_spans.size(); ++i) {
        if (i > 0U) {
          agg_check_sql.append(", ");
        }
        agg_check_sql.append(
            RewriteSpanWithIndexedParams(full_sql, param_occurrences, scalar_expr_spans[i]));
      }
    }
    agg_check_sql.append(" FROM " + join_from.from_sql);
    if (upd.where.has_value()) {
      agg_check_sql.append(" WHERE ");
      agg_check_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                        tree.expression(*upd.where).span));
    }
    auto agg_parsed = ParseOne(Utf8View{agg_check_sql});
    if (!agg_parsed.has_value() || !agg_parsed->tree.has_value()) {
      return std::unexpected(MakeFailure(Error::Create(ErrorCode::Generic, "invalid view UPDATE")));
    }
    auto agg_bound =
        BindStatement(std::move(*agg_parsed->tree), ctx_.catalog, BindEnvOrCore(ctx_.registrations),
                      BindOptions{}, trigger_bind_ctx);
    if (!agg_bound.has_value()) {
      return std::unexpected(MakeFailure(
          Error::Create(agg_bound.error().base_error_code(), agg_bound.error().detail)));
    }
    if (auto ok = ValidateBoundSelectHasNoAggOrWindow(std::get<BoundSelect>(*agg_bound), "UPDATE",
                                                      !upd.from.empty());
        !ok.has_value()) {
      return std::unexpected(MakeFailure(std::move(ok.error())));
    }
  }

  std::string sql = with_sql + "SELECT ";
  for (std::size_t i = 0; i < ncols; ++i) {
    if (i > 0U) {
      sql.append(", ");
    }
    sql.append(qual_dot + QuoteSqlIdentifier((*view_cols)[i]));
  }
  for (const SourceSpan expr_span : scalar_expr_spans) {
    sql.append(", ");
    sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, expr_span));
  }
  if (need_from_rows) {
    if (probed_from.use_wildcard) {
      sql.append(", *");
    }
    sql.append(probed_from.extra_capture_sql);
  }
  sql.append(" FROM " + join_from.from_sql);
  if (upd.where.has_value()) {
    sql.append(" WHERE ");
    sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                            tree.expression(*upd.where).span));
  }
  auto rows = ExecuteSubSelect(
      sql, bound_parameters, trigger_bind_ctx, true,
      AuthorizeSelectOptions{
          .emit_select_action = false,
          .skip_leading_projection_exprs = ncols,
          .skip_projection_exprs_from = need_from_rows ? (ncols + scalar_expr_spans.size())
                                                       : std::numeric_limits<std::size_t>::max(),
          .skip_table_only_read_check = true,
          .skip_last_root_source_table_only_read = join_from.target_is_last,
      });
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  std::vector<IgnoredOuterColumn> ignored_subq_cols;
  if (!subq_groups.empty() && !rows->rows.empty()) {
    auto ignored = CollectIgnoredOuterSubqueryColumns(ctx_.authorizer, ctx_.catalog, with_sql,
                                                      join_from, subq_groups, nullptr,
                                                      ctx_.registrations, trigger_bind_ctx);
    if (!ignored.has_value()) {
      return std::unexpected(MakeFailure(std::move(ignored.error())));
    }
    ignored_subq_cols = std::move(*ignored);
  }
  std::optional<PreparedReturning> prepared_ret;
  if (trigger_bind_ctx == nullptr && !upd.returning.empty()) {
    auto ret = BuildPreparedReturning(full_sql, tree, upd.with_clause, upd.returning, *view_cols,
                                      param_occurrences, bound_parameters);
    if (!ret.has_value()) {
      return std::unexpected(MakeFailure(std::move(ret.error())));
    }
    prepared_ret = std::move(*ret);
  }
  ViewDmlFrame frame{
      .view_name = view.name,
      .view_scope = view.scope,
      .event = TriggerEvent::Update,
      .effective_conflict = effective_conflict,
      .updated_cols = std::vector<std::string>{updated_cols.begin(), updated_cols.end()},
      .view_columns = *view_cols,
      .returning = std::move(prepared_ret),
  };
  frame.old_rows.reserve(rows->rows.size());
  frame.new_rows.reserve(rows->rows.size());
  for (const auto& r : rows->rows) {
    std::vector<SqlValue> old_vals;
    std::vector<SqlValue> new_vals;
    old_vals.reserve(ncols);
    new_vals.reserve(ncols);
    for (std::size_t i = 0; i < ncols; ++i) {
      old_vals.push_back(r[i].Clone());
      new_vals.push_back(r[i].Clone());
    }
    std::vector<SqlValue> rhs_all(assign_slots.size());
    for (std::size_t a = 0U; a < assign_slots.size(); ++a) {
      if (!assign_slots[a].from_subquery) {
        rhs_all[a] = r[ncols + assign_slots[a].eval_slot].Clone();
      }
    }
    if (!subq_groups.empty()) {
      const TriggerRowValues view_row = MakeViewTriggerRow(*view_cols, CloneValues(old_vals));
      std::vector<CapturedFromRow> from_rows = need_from_rows
                                                   ? BuildFromTriggerRows(probed_from.schemas, r)
                                                   : std::vector<CapturedFromRow>{};
      std::vector<TriggerNamedRow> extra_outer;
      extra_outer.reserve(from_rows.size());
      for (CapturedFromRow& fr : from_rows) {
        ApplyIgnoredColumnsMask(fr.row, fr.schema_name, fr.base_table_name, ignored_subq_cols);
        extra_outer.push_back(TriggerNamedRow{
            .schema_name = fr.schema_name,
            .qualifier = fr.qualifier,
            .row = &fr.row,
        });
      }
      const TriggerBindContext sub_ctx{
          .old_row = trigger_bind_ctx != nullptr ? trigger_bind_ctx->old_row : nullptr,
          .new_row = trigger_bind_ctx != nullptr ? trigger_bind_ctx->new_row : nullptr,
          .excluded_row = trigger_bind_ctx != nullptr ? trigger_bind_ctx->excluded_row : nullptr,
          .returning_row = &view_row,
          .returning_schema_name = view_schema,
          .returning_table_name = target_qual,
          .extra_outer_rows = extra_outer,
          .conflict_override = ConflictAction::Abort,
      };
      for (const SubqueryTupleGroup& grp : subq_groups) {
        auto sub = ExecuteSubSelect(grp.subquery_sql, bound_parameters, &sub_ctx, true,
                                    AuthorizeSelectOptions{.emit_select_action = false});
        if (!sub.has_value()) {
          return std::unexpected(std::move(sub.error()));
        }
        if (sub->column_names.size() != grp.target_count) {
          return std::unexpected(MakeFailure(Error::Create(
              ErrorCode::Generic, std::to_string(grp.target_count) + " columns assigned " +
                                      std::to_string(sub->column_names.size()) + " values")));
        }
        for (std::size_t k = 0U; k < grp.target_count; ++k) {
          if (!sub->rows.empty() && k < sub->rows[0].size()) {
            rhs_all[grp.target_begin + k] = sub->rows[0][k].Clone();
          } else {
            rhs_all[grp.target_begin + k] = SqlValue{};
          }
        }
      }
    }
    for (std::size_t a = 0U; a < assign_slots.size(); ++a) {
      new_vals[assign_slots[a].col_idx] = std::move(rhs_all[a]);
    }
    frame.old_rows.emplace_back(MakeViewTriggerRow(*view_cols, std::move(old_vals)));
    frame.new_rows.emplace_back(MakeViewTriggerRow(*view_cols, std::move(new_vals)));
  }
  frames_.push_back(std::make_unique<ExecFrame>(std::move(frame)));
  return {};
}

}  // namespace modern_sqlite::session_detail::trigger_internal
