#include "modern_sqlite/runtime/virtual_table.hpp"
#include "where_loop_builder.hpp"

namespace modern_sqlite::optimizer_detail {

namespace {

[[nodiscard]] bool IsBuiltinHashJoinCollation(std::string_view name) noexcept {
  return EqualAsciiCaseInsensitive(name, "BINARY") || EqualAsciiCaseInsensitive(name, "NOCASE") ||
         EqualAsciiCaseInsensitive(name, "RTRIM");
}

[[nodiscard]] constexpr bool IsNumericAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::Numeric || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Real;
}

[[nodiscard]] BoundExpressionId UnwrapTransparentExpression(const BoundQueryView& bound,
                                                            BoundExpressionId expr) noexcept {
  for (std::size_t depth = 0; depth < 16U && expr.value() < bound.expressions().size(); ++depth) {
    const auto& payload = bound.expression(expr).payload;
    if (const auto* collate = std::get_if<BoundCollateExpression>(&payload); collate != nullptr) {
      expr = collate->operand;
      continue;
    }
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      expr = alias->target;
      continue;
    }
    break;
  }
  return expr;
}

[[nodiscard]] bool IsProvablyNonNumericExpression(const BoundQueryView& bound,
                                                  BoundExpressionId expr) noexcept {
  expr = UnwrapTransparentExpression(bound, expr);
  if (expr.value() >= bound.expressions().size()) {
    return false;
  }
  const auto& payload = bound.expression(expr).payload;
  if (const auto* lit = std::get_if<BoundLiteralExpression>(&payload); lit != nullptr) {
    const SqlValueType type = lit->value.type();
    return type == SqlValueType::Text || type == SqlValueType::Blob || type == SqlValueType::Null;
  }
  if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
    return cast->target == CastTarget::Text || cast->target == CastTarget::Blob;
  }
  if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
    if (col->column.value() < bound.source_columns().size()) {
      const BoundSourceColumn& sc = bound.source_columns()[col->column.value()];
      return sc.catalog_column.has_value() && sc.affinity == TypeAffinity::Text;
    }
  }
  return false;
}

[[nodiscard]] const BoundSelectCore* SingleSimpleSubqueryCore(const BoundQueryView& bound,
                                                              BoundQueryId subquery_id) noexcept {
  if (subquery_id.value() >= bound.owner().query_count()) {
    return nullptr;
  }
  const BoundQuery& q = bound.owner().query(subquery_id);
  if (q.recursive != nullptr || q.window != nullptr || q.core_count != 1U ||
      !q.compound_operators.empty() || q.core_begin >= bound.owner().query_cores().size()) {
    return nullptr;
  }
  return std::get_if<BoundSelectCore>(&bound.owner().query_cores()[q.core_begin]);
}

[[nodiscard]] bool IsProvablyStoredNumericSubqueryColumn(const BoundQueryView& bound,
                                                         BoundQueryId subquery_id,
                                                         ColumnId col) noexcept {
  const BoundSelectCore* core = SingleSimpleSubqueryCore(bound, subquery_id);
  if (core == nullptr || col.value >= core->result_columns.size()) {
    return false;
  }
  const BoundExpressionId expr =
      UnwrapTransparentExpression(bound, core->result_columns[col.value].expression);
  if (expr.value() >= bound.expressions().size()) {
    return false;
  }
  const auto& payload = bound.expression(expr).payload;
  if (std::holds_alternative<BoundRowIdExpression>(payload)) {
    return true;
  }
  if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
    return cast->target == CastTarget::Integer || cast->target == CastTarget::Real ||
           cast->target == CastTarget::Numeric;
  }
  if (const auto* bound_col = std::get_if<BoundColumnExpression>(&payload); bound_col != nullptr) {
    if (bound_col->column.value() < bound.source_columns().size()) {
      const BoundSourceColumn& sc = bound.source_columns()[bound_col->column.value()];
      return sc.catalog_column.has_value() && IsNumericAffinity(sc.affinity);
    }
  }
  return false;
}

[[nodiscard]] bool IsProvablyNonNumericSubqueryColumn(const BoundQueryView& bound,
                                                      BoundQueryId subquery_id,
                                                      ColumnId col) noexcept {
  const BoundSelectCore* core = SingleSimpleSubqueryCore(bound, subquery_id);
  if (core == nullptr || col.value >= core->result_columns.size()) {
    return false;
  }
  return IsProvablyNonNumericExpression(bound, core->result_columns[col.value].expression);
}

struct AutomaticSubqueryAffinities {
  TypeAffinity build_key = TypeAffinity::None;
  TypeAffinity probe = TypeAffinity::None;
};

[[nodiscard]] std::optional<AutomaticSubqueryAffinities> ResolveAutomaticSubqueryAffinities(
    const BoundQueryView& bound, const BoundTableSource& decl, ColumnId col,
    const BoundComparisonExpression& comparison, BoundExpressionId probe_key) noexcept {
  if (comparison.affinity == TypeAffinity::None || comparison.affinity == TypeAffinity::Blob) {
    return AutomaticSubqueryAffinities{
        .build_key = TypeAffinity::None,
        .probe = TypeAffinity::None,
    };
  }
  if (IsNumericAffinity(comparison.affinity)) {
    const TypeAffinity build = decl.subquery.has_value() && IsProvablyStoredNumericSubqueryColumn(
                                                                bound, *decl.subquery, col)
                                   ? TypeAffinity::None
                                   : TypeAffinity::Numeric;
    return AutomaticSubqueryAffinities{
        .build_key = build,
        .probe = TypeAffinity::Numeric,
    };
  }
  if (comparison.affinity == TypeAffinity::Text) {
    if (IsProvablyNonNumericExpression(bound, probe_key)) {
      return AutomaticSubqueryAffinities{
          .build_key = TypeAffinity::Text,
          .probe = TypeAffinity::None,
      };
    }
    if (decl.subquery.has_value() &&
        IsProvablyNonNumericSubqueryColumn(bound, *decl.subquery, col)) {
      return AutomaticSubqueryAffinities{
          .build_key = TypeAffinity::None,
          .probe = TypeAffinity::Text,
      };
    }
    return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

template <typename Visitor>
bool WhereLoopBuilder::VisitIndexes(TableId table, Visitor&& visitor) {
  const auto indexes = catalog_->table_indexes(table);
  const std::size_t n = indexes.size();
  if (n <= 1U) {
    return n == 0U || visitor(indexes.front());
  }
  bool saw_replace = false;
  for (std::size_t i = n; i > 0U;) {
    const IndexId id = indexes[--i];
    if (catalog_->index(id).conflict_action == ConflictAction::Replace) [[unlikely]] {
      saw_replace = true;
      continue;
    }
    if (!visitor(id)) {
      return false;
    }
  }
  if (saw_replace) [[unlikely]] {
    for (std::size_t i = n; i > 0U;) {
      const IndexId id = indexes[--i];
      if (catalog_->index(id).conflict_action == ConflictAction::Replace && !visitor(id)) {
        return false;
      }
    }
  }
  return true;
}

template <typename Visitor>
bool WhereLoopBuilder::VisitComparisons(Visitor&& visitor) const {
  if (!has_comparison_terms_) {
    return true;
  }
  for (std::size_t index = 0; index < terms_.size(); ++index) {
    const auto& term = terms_[index];
    if (term.comparison != nullptr && (term.left_is_column || term.right_is_column) &&
        !visitor(index, !term.left_is_column)) {
      return false;
    }
  }
  if (!has_both_col_comparisons_) {
    return true;
  }
  for (std::size_t index = terms_.size(); index > 0U;) {
    const auto& term = terms_[--index];
    if (term.left_is_column && term.right_is_column && !visitor(index, true)) {
      return false;
    }
  }
  return true;
}

std::optional<WhereLoopBuilder::Match> WhereLoopBuilder::ComparisonMatch(std::size_t index,
                                                                         bool commuted) const {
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
bool WhereLoopBuilder::ScanConstraints(LoopColumnReference target,
                                       const CatalogIndexTerm* index_term, Visitor&& visitor,
                                       SourceMask available) {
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
  const auto joins = joins_;
  const CatalogTable* target_table = nullptr;
  TypeAffinity target_index_affinity = TypeAffinity::Integer;
  const ColumnId* target_index_column = nullptr;
  if (index_term != nullptr) {
    target_table =
        &catalog_->table(AssumePresent(core_.table_sources[target.source_position].table));
    target_index_column = std::get_if<ColumnId>(&index_term->target);
    if (target_index_column != nullptr) {
      target_index_affinity = target_table->columns[target_index_column->value].affinity;
    }
  }
  const SourceMask target_bit = SourceBit(target.source_position);
  const bool target_outer = SourceJoinPreservesLeft(joins[target.source_position]) ||
                            SourceJoinPreservesRight(joins[target.source_position]);
  const bool target_needs_owner =
      target_outer ||
      (any_join_preserves_right_ && SourceIsLeftOfRightJoin(joins, target.source_position));
  const BoundSourceId target_source_id = core_.table_sources[target.source_position].id;
  const auto term_compatible = [&](const ReadPredicateTerm& term) noexcept -> bool {
    return !target_needs_owner ||
           (term.constraint_owner == target_source_id && (!target_outer || term.outer_on));
  };
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<LoopColumnReference, kMaximumEquivalentColumns> equivalent;
  equivalent[0] = target;
  std::size_t equivalent_count = 1U;
  const bool may_expand_equiv = has_both_col_comparisons_;
  for (std::size_t current = 0; current < equivalent_count; ++current) {
    const LoopColumnReference current_ref = equivalent[current];
    const std::size_t current_source = current_ref.source_position;
    const SourceMask current_bit = SourceBit(current_source);
    const SourceMask forbidden = ~available | current_bit | target_bit;
    const auto check_comparison = [&](std::size_t term_index, bool commuted,
                                      bool col_prematched) -> bool {
      const auto& term = terms_[term_index];
      if (!col_prematched) {
        const auto column = commuted ? term.right_column : term.left_column;
        if (column != current_ref) {
          return true;
        }
      }
      if (current != 0U && term.outer_on) {
        return true;
      }
      if (may_expand_equiv && term.equivalence && equivalent_count < equivalent.size()) {
        const auto other = commuted ? term.left_column : term.right_column;
        if (other.has_value()) {
          bool found = false;
          for (std::size_t i = 0U; i < equivalent_count; ++i) {
            if (equivalent[i] == *other) {
              found = true;
              break;
            }
          }
          if (!found) {
            equivalent[equivalent_count++] = *other;
          }
        }
      }
      const SourceMask prerequisites =
          (commuted ? term.left_prerequisites : term.right_prerequisites) | term.key_floor;
      if ((prerequisites & forbidden) != 0U || !term_compatible(term)) {
        return true;
      }
      const auto& comparison = *term.comparison;
      const auto operation =
          commuted ? ReverseComparison(comparison.comparison) : comparison.comparison;
      IndexConstraintKind kind = IndexConstraintKind::Equality;
      bool reject_null = true;
      bool inclusive = false;
      switch (operation) {
        case SqlComparison::Equal:
          break;
        case SqlComparison::Is:
          reject_null = false;
          break;
        case SqlComparison::Greater:
        case SqlComparison::GreaterEqual:
          kind = IndexConstraintKind::Lower;
          inclusive = operation == SqlComparison::GreaterEqual;
          break;
        case SqlComparison::Less:
        case SqlComparison::LessEqual:
          kind = IndexConstraintKind::Upper;
          inclusive = operation == SqlComparison::LessEqual;
          break;
        case SqlComparison::NotEqual:
        case SqlComparison::IsNot:
          return true;
      }
      const BoundExpressionId key = commuted ? comparison.left : comparison.right;
      const bool null_test = !reject_null && IsNullLiteral(bound_, key);
      if (index_term != nullptr && !null_test) {
        if (!IndexAffinityMatches(comparison.affinity, target_index_affinity) ||
            !CatalogNamesEqual(collations_[comparison.collation.value()].name,
                               index_term->collation_name)) {
          return true;
        }
      }
      const Match match{
          .constraint =
              IndexConstraintMatch{
                  .kind = kind,
                  .key = key,
                  .predicate = term.predicate,
                  .conjunct_position = term.conjunct_position,
                  .inclusive = inclusive,
                  .reject_null = reject_null,
              },
          .term = term_index,
          .prerequisites = prerequisites,
          .transitive = current != 0U,
      };
      return visitor(match);
    };
    bool proceed = true;
    if (comparisons_cached_) {
      const auto cur_src_u8 = static_cast<std::uint8_t>(current_source);
      const std::uint32_t cur_col_key = ColumnKeyOf(current_ref);
      for (const ComparisonEntry& entry : comparison_entries_) {
        if (entry.source_position != cur_src_u8 || entry.column_key != cur_col_key) {
          continue;
        }
        if (!check_comparison(entry.term_index, entry.commuted, true)) {
          proceed = false;
          break;
        }
      }
    } else if (has_comparison_terms_) {
      proceed = VisitComparisons([&](std::size_t term_index, bool commuted) {
        return check_comparison(term_index, commuted, false);
      });
    }
    if (!proceed) {
      return false;
    }
    if (has_between_terms_) {
      for (std::size_t term_index = 0; term_index < terms_.size(); ++term_index) {
        const auto& term = terms_[term_index];
        if (term.between == nullptr || !term.left_is_column || term.left_column != current_ref ||
            (current != 0U && term.outer_on)) {
          continue;
        }
        const SourceMask prerequisites =
            term.left_prerequisites | term.right_prerequisites | term.key_floor;
        if ((prerequisites & forbidden) != 0U || !term_compatible(term)) {
          continue;
        }
        const BoundBetweenExpression& between = *term.between;
        if (index_term != nullptr) {
          if (!IndexAffinityMatches(between.low_affinity, target_index_affinity) ||
              !IndexAffinityMatches(between.high_affinity, target_index_affinity) ||
              !CatalogNamesEqual(collations_[between.low_collation.value()].name,
                                 index_term->collation_name) ||
              !CatalogNamesEqual(collations_[between.high_collation.value()].name,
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
    }
    if (has_like_prefix_terms_ && index_term != nullptr) {
      if (target_index_column != nullptr && target_index_affinity == TypeAffinity::Text) {
        for (std::size_t term_index = 0; term_index < terms_.size(); ++term_index) {
          const auto& term = terms_[term_index];
          if (!term.like_prefix.has_value() || term.like_prefix->column != current_ref ||
              (current != 0U && term.outer_on)) {
            continue;
          }
          const SourceMask prerequisites = term.key_floor;
          if ((prerequisites & forbidden) != 0U || !term_compatible(term)) {
            continue;
          }
          const LikePrefixConstraint& lp = *term.like_prefix;
          const std::string_view required_collation = lp.nocase ? "NOCASE" : "BINARY";
          if (!CatalogNamesEqual(index_term->collation_name, required_collation)) {
            continue;
          }
          if (!target_table->strict && index_term->order != SortOrder::Ascending) {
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
    if (has_in_list_terms_) {
      for (std::size_t term_index = 0; !target_needs_owner && term_index < terms_.size();
           ++term_index) {
        const auto& term = terms_[term_index];
        if (!term.in_list.has_value() || term.in_list->column != current_ref ||
            (current != 0U && term.outer_on)) {
          continue;
        }
        const InListConstraint& in = *term.in_list;
        const SourceMask prerequisites = in.rhs_prerequisites | term.key_floor;
        if ((prerequisites & forbidden) != 0U || !term_compatible(term)) {
          continue;
        }
        const std::string_view coll_name =
            in.collation.value() < collations_.size()
                ? std::string_view{collations_[in.collation.value()].name}
                : std::string_view{"BINARY"};
        if (index_term != nullptr) {
          if (!IndexAffinityMatches(in.affinity, target_index_affinity) ||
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
  }
  return true;
}

PhysicalIndexEquality WhereLoopBuilder::Equality(const CatalogIndexTerm& column,
                                                 const SourceInfo& source,
                                                 const Match& match) const {
  const auto* id = std::get_if<ColumnId>(&column.target);
  TypeAffinity affinity = TypeAffinity::None;
  if (source.table.has_value()) {
    const CatalogTable& table = catalog_->table(*source.table);
    affinity = IndexTermAffinity(*catalog_, table, column);
  } else if (id != nullptr) {
    const auto pos = SourcePosition(core_.table_sources, source.id);
    if (pos.has_value()) {
      const BoundTableSource& decl = core_.table_sources[*pos];
      if (id->value < decl.source_column_count) {
        affinity = bound_.source_columns()[decl.source_column_begin + id->value].affinity;
      }
    }
  }
  return PhysicalIndexEquality{
      .column = id != nullptr ? *id : ColumnId{},
      .conjunct_position = match.constraint.conjunct_position,
      .collation_name = column.collation_name,
      .key = match.constraint.key,
      .predicate = match.constraint.predicate,
      .origin = terms_[match.term].origin,
      .affinity = affinity,
      .order = column.order,
      .probe_affinity = IndexProbeAffinity(bound_, match.constraint.key, affinity),
      .is_expression = id == nullptr,
      .reject_null = match.constraint.reject_null,
  };
}

PhysicalRangeBound WhereLoopBuilder::RangeBound(const Match& match, TypeAffinity affinity) const {
  return PhysicalRangeBound{
      .key = match.constraint.key,
      .predicate = match.constraint.predicate,
      .conjunct_position = match.constraint.conjunct_position,
      .origin = terms_[match.term].origin,
      .inclusive = match.constraint.inclusive,
      .probe_affinity = IndexProbeAffinity(bound_, match.constraint.key, affinity),
  };
}

IndexCandidatePlan WhereLoopBuilder::IndexTemplate(std::size_t position, IndexId id) const {
  const auto& declaration = core_.table_sources[position];
  const auto& table = catalog_->table(AssumePresent(declaration.table));
  const auto& index = catalog_->index(id);
  IndexCandidatePlan plan{
      .node =
          IndexCandidateNode{
              .core_index = core_index_,
              .source = declaration.id,
              .table = AssumePresent(declaration.table),
              .table_root_page = table.root_page,
              .index = id,
              .index_root_page = index.root_page,
          },
      .selected_terms = SmallBitset{terms_.size()},
  };
  if (index.partial_predicate.has_value()) {
    CollectTermsImpliedByPartialIndex(bound_, core_, position, joins_, terms_, index,
                                      plan.selected_terms);
  }
  return plan;
}

void WhereLoopBuilder::SetCovering(IndexCandidatePlan& candidate, const SourceInfo& source,
                                   std::size_t position,
                                   const RequiredSourceValues* precomputed_required) const {
  const CatalogIndex& index = catalog_->index(candidate.node.index);
  if (index.can_use_fast_cover_mask && precomputed_required != nullptr &&
      candidate.selected_terms.NoneSet()) {
    candidate.node.covering =
        (precomputed_required->columns.inline_bits() & ~index.covered_column_mask_64) == 0U &&
        (!precomputed_required->rowid || index.covers_rowid);
    candidate.node.covering_expressions.reset();
    return;
  }
  const auto joins = joins_;
  const bool allow_expr_sub =
      !(SourceJoinPreservesLeft(joins[position]) || SourceJoinPreservesRight(joins[position]) ||
        (any_join_preserves_right_ && SourceIsLeftOfRightJoin(joins, position)));
  std::vector<PhysicalCoveringIndexExpression> exprs;
  candidate.node.covering = IsCoveringIndex(
      bound_, source.id, catalog_->table(AssumePresent(source.table)), index, terms_,
      candidate.selected_terms, &core_, &exprs, allow_expr_sub, precomputed_required);
  if (!exprs.empty()) {
    candidate.node.covering_expressions = std::move(exprs);
  } else {
    candidate.node.covering_expressions.reset();
  }
}

bool WhereLoopBuilder::TryShortcut(const SourceInfo* precomputed_source) {
  const auto& declaration = core_.table_sources[0];
  const SourceInfo source =
      precomputed_source != nullptr ? *precomputed_source : ResolveTableSource(bound_, declaration);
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
          WhereLoopHeader hdr{};
          hdr.SetPublished(AccessPathCandidate{.kind = PhysicalAccessKind::RowIdLookup,
                                               .cost = RowIdCost(source.estimated_rows, true)});
          hdr.set_flag(WhereLoopHeader::kFlagShortcut, true);
          hdr.set_flag(WhereLoopHeader::kFlagTransitive, match.transitive);
          hdr.payload_index = loops_.EmplacePayload<RowIdCandidatePlan>(RowIdCandidatePlan{
              .key = match.constraint.key,
              .selected_term = match.term,
              .constraint =
                  PhysicalAccessPredicate{
                      .predicate = terms_[match.term].predicate,
                      .conjunct_position = terms_[match.term].conjunct_position,
                      .origin = terms_[match.term].origin,
                  },
          });
          loops_.headers.push_back(hdr);
          return false;
        },
        0);
  }
  if (!loops_.empty() || !source.table.has_value() || first_decl.not_indexed) {
    return !loops_.empty();
  }
  VisitIndexes(*source.table, [&](IndexId id) {
    if (first_decl.indexed_by.has_value() && *first_decl.indexed_by != id) {
      return true;
    }
    const auto& index = catalog_->index(id);
    const auto& table = catalog_->table(*source.table);
    if (!index.unique || index.key_term_count > kShortcutIndexTermLimit ||
        !IsSupportedIndexShape(bound_, table, index) ||
        (index.partial_predicate.has_value() &&
         !PartialIndexImpliedByTerms(bound_, core_, 0U, plan_.JoinKinds(core_.table_sources.size()),
                                     terms_, index))) {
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
            candidate.selected_terms.Set(match.term);
            transitive = transitive || match.transitive;
            found = true;
            return false;
          },
          0);
      if (!found) {
        return true;
      }
    }
    SetCovering(candidate, source, 0U);
    WhereLoopHeader hdr{};
    hdr.SetPublished(PublishIndexCandidate(bound_, source, candidate, true));
    hdr.set_flag(WhereLoopHeader::kFlagShortcut, true);
    hdr.set_flag(WhereLoopHeader::kFlagTransitive, transitive);
    hdr.payload_index = loops_.EmplacePayload<IndexCandidatePlan>(std::move(candidate));
    loops_.headers.push_back(hdr);
    return false;
  });
  return !loops_.empty();
}

void WhereLoopBuilder::AdjustOutput(WhereLoopHeader& header, const SmallBitset* selected_terms,
                                    std::optional<std::size_t> single_term,
                                    LogEst table_rows) const {
  if (core_.table_sources.size() <= 1U && !adjust_output_) {
    return;
  }
  LogEst reduction = 0;
  const SourceMask self = SourceBit(header.source_position);
  const SourceMask allowed = header.prerequisites | self;
  for (std::size_t term = 0; term < terms_.size(); ++term) {
    const auto& predicate = terms_[term];
    if ((predicate.prerequisites & ~allowed) != 0U || (predicate.prerequisites & self) == 0U ||
        (single_term.has_value() && *single_term == term) ||
        (selected_terms != nullptr && term < selected_terms->size() &&
         selected_terms->Test(term))) {
      continue;
    }
    auto& output = header.cost.output_log_est;
    if (predicate.truth_probability <= 0) {
      output += predicate.truth_probability;
    } else {
      --output;
      if (predicate.comparison != nullptr) {
        const SqlComparison op = predicate.comparison->comparison;
        if (op == SqlComparison::Equal || op == SqlComparison::Is) {
          reduction = std::max<LogEst>(
              reduction, IsSmallIntegerKey(bound_, predicate.comparison->right) ? 10 : 20);
        } else if (op == SqlComparison::Less || op == SqlComparison::LessEqual ||
                   op == SqlComparison::Greater || op == SqlComparison::GreaterEqual) {
          reduction = std::max<LogEst>(reduction, kRangeReduction / 2);
        }
      } else if (predicate.like_prefix.has_value() || predicate.between != nullptr) {
        reduction = std::max<LogEst>(reduction, kRangeReduction);
      } else {
        const auto& pred_payload =
            bound_.expression(TransparentPredicateId(bound_, predicate.predicate)).payload;
        if (const auto* in = std::get_if<BoundInExpression>(&pred_payload);
            in != nullptr && !in->negated && !in->query.has_value() && !in->values.empty()) {
          const LogEst in_red = std::max<LogEst>(0, 20 - ToLogEst(in->values.size()));
          reduction = std::max<LogEst>(reduction, in_red);
        }
      }
    }
  }
  header.cost.output_log_est = std::min(header.cost.output_log_est, table_rows - reduction);
}

LogEst WhereLoopBuilder::PrefixEstimate(const CatalogIndex& index, const SourceInfo& source,
                                        std::size_t prefix) const {
  if (prefix == 0U) {
    return ToLogEst(IndexCardinality(index, source.estimated_rows));
  }
  if (index.statistics.has_stat1 && prefix < index.statistics.rows_per_prefix.size()) {
    return ToLogEst(index.statistics.rows_per_prefix[prefix]);
  }
  return index.unique && prefix == index.key_term_count ? 0 : DefaultPrefixLogEst(prefix);
}

LogEst WhereLoopBuilder::RangeEstimate(LogEst input, const std::optional<PhysicalRangeBound>& lower,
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

bool WhereLoopBuilder::OrderTermFixed(const BoundOrderingTerm& order, const WhereLoopHeader& loop,
                                      const ReadAccessPayload* payload, SourceMask ready) {
  const BoundExpressionId expression = OrderExpression(order);
  const auto column = LoopColumnOf(bound_, core_, expression);
  if (!column.has_value()) {
    const auto* index_plan =
        payload != nullptr ? std::get_if<IndexCandidatePlan>(payload) : nullptr;
    if (index_plan == nullptr) {
      return false;
    }
    const CatalogIndex& index = catalog_->index(index_plan->node.index);
    const BoundTableSource& decl = core_.table_sources[loop.source_position];
    const std::string_view order_coll = collations_[order.collation.value()].name;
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
            (!CatalogNamesEqual(collations_[comparison.collation.value()].name,
                                collations_[order.collation.value()].name) ||
             (operand != TypeAffinity::None && operand != indexed))) {
          return true;
        }
        fixed = true;
        return false;
      },
      ready);
  return fixed;
}

void WhereLoopBuilder::PrecomputeOrderTermFixedPrereqs(std::size_t term_idx) {
  auto& oa = AssumePresent(order_analysis_);
  const auto& col = oa.columns[term_idx];
  if (!col.has_value()) {
    return;
  }
  const SourceMask all_sources = AllSources(core_.table_sources.size());
  const BoundOrderingTerm& order_term = order_terms_[term_idx];
  const BoundExpressionId expr_id{oa.expr_ids[term_idx]};
  const TypeAffinity indexed = bound_.expression(expr_id).properties.affinity;
  const std::string_view order_coll = collations_[order_term.collation.value()].name;
  auto& prereqs = oa.fixed[term_idx].prereqs;
  static_cast<void>(ScanConstraints(
      *col, nullptr,
      [&](const Match& match) {
        if (match.constraint.kind != IndexConstraintKind::Equality) {
          return true;
        }
        const auto& comparison = std::get<BoundComparisonExpression>(
            bound_.expression(TransparentPredicateId(bound_, terms_[match.term].predicate))
                .payload);
        const TypeAffinity operand = bound_.expression(match.constraint.key).properties.affinity;
        const bool null_test =
            !match.constraint.reject_null && IsNullLiteral(bound_, match.constraint.key);
        if (col->column.has_value() && !null_test &&
            (!CatalogNamesEqual(collations_[comparison.collation.value()].name, order_coll) ||
             (operand != TypeAffinity::None && operand != indexed))) {
          return true;
        }
        if (!std::ranges::contains(prereqs, match.prerequisites)) {
          prereqs.push_back(match.prerequisites);
        }
        return true;
      },
      all_sources & ~SourceBit(col->source_position)));
}

bool WhereLoopBuilder::AddIndexTerms(WhereLoopHeader& header, IndexCandidatePlan& candidate,
                                     const CatalogIndex& index, const IndexCostContext& cost_ctx,
                                     const SourceInfo& source, LogEst input) {
  const std::size_t column = candidate.node.equalities.size();
  if (column >= index.key_term_count ||
      (candidate.node.range.has_value() && candidate.node.range->upper.has_value())) {
    return true;
  }
  const CatalogIndexTerm& index_term = index.terms[column];
  const LoopColumnReference target_col = IndexColumn(header.source_position, index_term);
  if (!std::holds_alternative<SchemaExpression>(index_term.target) &&
      !ColumnMayBeConstrained(target_col)) {
    return true;
  }
  return ScanConstraints(
      target_col, &index_term,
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
            catalog_->table(*source.table)
                .columns[column_ptr->value]
                .effective_not_null_conflict.has_value()) {
          return true;
        }
        const SourceMask previous_prerequisites = header.prerequisites;
        const bool previous_transitive = header.transitive();
        const bool previously_selected = candidate.selected_terms.Test(match.term);
        const bool previous_like_blob_fallback = candidate.node.like_blob_fallback;
        header.prerequisites |= match.prerequisites;
        if (!like_prefix && (!in_list || !match.transitive)) {
          candidate.selected_terms.Set(match.term);
        }
        LogEst output = input;
        if (equality || in_list) {
          PhysicalIndexEquality eq = Equality(index.terms[column], source, match);
          if (in_list) {
            eq.in_source = *match.constraint.in_source;
            eq.reject_null = true;
            eq.probe_affinity = match.constraint.in_source->affinity;
          }
          candidate.node.equalities.push_back(std::move(eq));
          header.set_flag(WhereLoopHeader::kFlagTransitive,
                          previous_transitive || match.transitive);
          const LogEst truth = terms_[match.term].truth_probability;
          output += truth <= 0 ? truth
                               : PrefixEstimate(index, source, column + 1U) -
                                     PrefixEstimate(index, source, column);
          if (in_list) {
            output = std::min(
                input, output + EstimateInKeyCountLogEst(bound_, *match.constraint.in_source));
          } else if (!match.constraint.reject_null && IsNullLiteral(bound_, match.constraint.key) &&
                     truth > 0) {
            output += kLogEstScale;
          }
        } else {
          if (!candidate.node.range.has_value()) {
            candidate.node.range = PhysicalIndexRange{
                .column = column_ptr != nullptr ? *column_ptr : ColumnId{},
                .is_expression = is_expr_term,
                .affinity = IndexTermAffinity(*catalog_, catalog_->table(*source.table),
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
                .synthetic_text_key = std::string{match.constraint.lower_text},
            };
            candidate.node.range->upper = PhysicalRangeBound{
                .key = BoundExpressionId{0},
                .predicate = match.constraint.predicate,
                .conjunct_position = match.constraint.conjunct_position,
                .origin = terms_[match.term].origin,
                .inclusive = false,
                .probe_affinity = TypeAffinity::Text,
                .synthetic_text_key = std::string{match.constraint.upper_text},
            };
            candidate.node.like_blob_fallback = !catalog_->table(*source.table).strict;
          } else {
            (match.constraint.kind == IndexConstraintKind::Lower ? candidate.node.range->lower
                                                                 : candidate.node.range->upper) =
                RangeBound(match, candidate.node.range->affinity);
          }
          output = RangeEstimate(input, candidate.node.range->lower, candidate.node.range->upper);
        }
        header.SetPublished(
            PublishIndexCandidateWithContext(bound_, index, cost_ctx, candidate, false, output));
        AdjustOutput(header, &candidate.selected_terms, std::nullopt,
                     ToLogEst(source.estimated_rows));
        bool proceed = InsertWhereLoopIndexCopy(plan_, loops_, header, candidate, budget_);
        if (proceed &&
            (!candidate.node.range.has_value() || !candidate.node.range->upper.has_value())) {
          proceed = AddIndexTerms(header, candidate, index, cost_ctx, source,
                                  (equality || in_list) ? output : input);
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
        candidate.selected_terms.Set(match.term, previously_selected);
        header.prerequisites = previous_prerequisites;
        header.set_flag(WhereLoopHeader::kFlagTransitive, previous_transitive);
        return proceed;
      },
      AllSources(core_.table_sources.size()) & ~SourceBit(header.source_position));
}

bool WhereLoopBuilder::AddRowIdTerms(std::size_t position, const SourceInfo& source,
                                     SourceMask prerequisites) {
  const SourceMask available = AllSources(core_.table_sources.size()) & ~SourceBit(position);
  return ScanConstraints(
      LoopColumnReference{.source_position = static_cast<std::uint32_t>(position)}, nullptr,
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
          WhereLoopHeader hdr{};
          hdr.SetPublished(AccessPathCandidate{
              .kind = PhysicalAccessKind::RowIdLookup,
              .cost =
                  AccessPathCost{
                      .setup_log_est = n_keys + kLogEstScale,
                      .run_log_est = single.run_log_est + n_keys,
                      .output_log_est = std::min(ToLogEst(source.estimated_rows), n_keys),
                  },
          });
          hdr.source_position = static_cast<std::uint8_t>(position);
          hdr.prerequisites = prerequisites | match.prerequisites;
          hdr.sort_index = order_candidates_ ? 1U : 0U;
          hdr.set_flag(WhereLoopHeader::kFlagTransitive, match.transitive);
          AdjustOutput(hdr, nullptr, match.term, ToLogEst(source.estimated_rows));
          return InsertWhereLoopEmplace<RowIdCandidatePlan>(
              plan_, loops_, hdr, budget_,
              RowIdCandidatePlan{
                  .key = BoundExpressionId{0},
                  .selected_term = match.term,
                  .constraint =
                      PhysicalAccessPredicate{
                          .predicate = terms_[match.term].predicate,
                          .conjunct_position = terms_[match.term].conjunct_position,
                          .origin = terms_[match.term].origin,
                      },
                  .in_source = *match.constraint.in_source,
              });
        }
        if (match.constraint.kind != IndexConstraintKind::Equality) {
          if (!AddRowIdRange(position, source, prerequisites, match, std::nullopt)) {
            return false;
          }
          if (match.constraint.kind != IndexConstraintKind::Lower) {
            return true;
          }
          return ScanConstraints(
              LoopColumnReference{.source_position = static_cast<std::uint32_t>(position)}, nullptr,
              [&](const Match& upper) {
                return upper.constraint.kind != IndexConstraintKind::Upper ||
                       AddRowIdRange(position, source, prerequisites, match, upper);
              },
              available);
        }
        if (!match.constraint.reject_null && IsNullLiteral(bound_, match.constraint.key)) {
          return true;
        }
        WhereLoopHeader hdr{};
        hdr.SetPublished(AccessPathCandidate{.kind = PhysicalAccessKind::RowIdLookup,
                                             .cost = RowIdCost(source.estimated_rows)});
        hdr.source_position = static_cast<std::uint8_t>(position);
        hdr.prerequisites = prerequisites | match.prerequisites;
        hdr.sort_index = order_candidates_ ? 1U : 0U;
        hdr.set_flag(WhereLoopHeader::kFlagTransitive, match.transitive);
        AdjustOutput(hdr, nullptr, match.term, ToLogEst(source.estimated_rows));
        return InsertWhereLoopEmplace<RowIdCandidatePlan>(
            plan_, loops_, hdr, budget_,
            RowIdCandidatePlan{
                .key = match.constraint.key,
                .selected_term = match.term,
                .constraint =
                    PhysicalAccessPredicate{
                        .predicate = terms_[match.term].predicate,
                        .conjunct_position = terms_[match.term].conjunct_position,
                        .origin = terms_[match.term].origin,
                    },
            });
      },
      available);
}

bool WhereLoopBuilder::AddRowIdRange(std::size_t position, const SourceInfo& source,
                                     SourceMask prerequisites, const Match& first,
                                     const std::optional<Match>& second) {
  RowIdRangeCandidatePlan range{
      .node =
          PhysicalRowIdRangeNode{
              .core_index = core_index_,
              .source = source.id,
              .source_kind = source.source_kind,
              .table = source.table,
              .root_page = source.root_page,
          },
      .selected_terms = SmallBitset{terms_.size()},
  };
  const auto add = [&](const Match& match) {
    (match.constraint.kind == IndexConstraintKind::Lower ? range.node.lower : range.node.upper) =
        RangeBound(match);
    range.selected_terms.Set(match.term);
  };
  add(first);
  if (second.has_value()) {
    add(*second);
  }
  const LogEst input = ToLogEst(source.estimated_rows);
  const LogEst output = RangeEstimate(input, range.node.lower, range.node.upper);
  WhereLoopHeader hdr{};
  hdr.SetPublished(AccessPathCandidate{
      .kind = PhysicalAccessKind::RowIdRange,
      .cost =
          AccessPathCost{
              .run_log_est = AddLogEst(LogEstLogarithm(input), output + kTableScanCostBias),
              .output_log_est = output,
          },
      .range_bound_count = second.has_value() ? 2U : 1U,
  });
  hdr.source_position = static_cast<std::uint8_t>(position);
  hdr.prerequisites = prerequisites | first.prerequisites |
                      (second.has_value() ? second->prerequisites : SourceMask{0});
  hdr.sort_index = order_candidates_ ? 1U : 0U;
  AdjustOutput(hdr, &range.selected_terms, std::nullopt, input);
  return InsertWhereLoopEmplace<RowIdRangeCandidatePlan>(plan_, loops_, hdr, budget_,
                                                         std::move(range));
}

bool WhereLoopBuilder::GoodAutomaticColumn(const SourceInfo& source, ColumnId column) const {
  for (const IndexId id : catalog_->table_indexes(AssumePresent(source.table))) {
    const auto& index = catalog_->index(id);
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
bool WhereLoopBuilder::VisitAutomaticDrivers(std::size_t position, const SourceInfo& source,
                                             SourceMask ready, Visitor&& visitor) const {
  const BoundTableSource& decl = core_.table_sources[position];
  const CatalogTable* const table =
      source.table.has_value() ? &catalog_->table(*source.table) : nullptr;
  return VisitComparisons([&](std::size_t term_index, bool commuted) {
    const auto& term = terms_[term_index];
    const auto column = commuted ? term.right_column : term.left_column;
    if (!column.has_value() || column->source_position != position || !column->column.has_value() ||
        (table != nullptr && table->rowid_alias == column->column) ||
        !ConstraintCompatibleWithSource(core_, position,
                                        plan_.JoinKinds(core_.table_sources.size()), term)) {
      return true;
    }
    auto match = ComparisonMatch(term_index, commuted);
    if (!match.has_value() || match->constraint.kind != IndexConstraintKind::Equality ||
        (match->prerequisites & ~ready) != 0U ||
        (!match->constraint.reject_null && IsNullLiteral(bound_, match->constraint.key))) {
      return true;
    }
    if (table != nullptr) {
      if (!IndexAffinityMatches(term.comparison->affinity,
                                table->columns[(*column->column).value].affinity) ||
          !GoodAutomaticColumn(source, *column->column)) {
        return true;
      }
    } else {
      const std::string_view coll_name = collations_[term.comparison->collation.value()].name;
      if (!IsBuiltinHashJoinCollation(coll_name) ||
          !ResolveAutomaticSubqueryAffinities(bound_, decl, *column->column, *term.comparison,
                                              match->constraint.key)
               .has_value()) {
        return true;
      }
    }
    return visitor(*column->column, *match);
  });
}

bool WhereLoopBuilder::AddAutomatic(std::size_t position, const SourceInfo& source,
                                    SourceMask prerequisites) {
  const BoundTableSource& decl = core_.table_sources[position];
  const bool eligible_catalog = source.table.has_value() && source.rowid_eligible;
  const bool eligible_subquery =
      source.source_kind == BoundSourceKind::Subquery && source.subquery.has_value();
  if (!options_.allow_file_backed_automatic_indexes || core_.table_sources.size() < 2U ||
      (!eligible_catalog && !eligible_subquery) || decl.not_indexed ||
      decl.indexed_by.has_value() || any_join_preserves_right_) {
    return true;
  }
  if (!VisitAutomaticDrivers(
          position, source, AllSources(core_.table_sources.size()) & ~SourceBit(position),
          [&](ColumnId column, const Match& match) {
            const auto& comparison = *terms_[match.term].comparison;
            const CatalogIndexTerm key{
                .target = column,
                .collation_name = collations_[comparison.collation.value()].name,
            };
            PhysicalIndexEquality equality = Equality(key, source, match);
            equality.collation_name = collations_[comparison.collation.value()].name;
            if (eligible_subquery) {
              const auto aff = ResolveAutomaticSubqueryAffinities(bound_, decl, column, comparison,
                                                                  match.constraint.key);
              if (!aff.has_value()) {
                return true;
              }
              equality.build_key_affinity = aff->build_key;
              equality.probe_affinity = aff->probe;
            }
            AutomaticCandidatePlan automatic{
                .core_index = core_index_,
                .source = source.id,
                .source_kind = source.source_kind,
                .table = source.table,
                .table_root_page = source.root_page,
                .subquery = source.subquery,
                .initial_equality = std::move(equality),
                .selected_terms = SmallBitset{terms_.size()},
            };
            automatic.selected_terms.Set(match.term);
            const LogEst rows = ToLogEst(source.estimated_rows);
            const LogEst setup_cost =
                eligible_subquery
                    ? std::max<LogEst>(0, rows + 5)
                    : std::max<LogEst>(0, LogEstLogarithm(rows) + rows + kAutomaticIndexSetupBias);
            const LogEst run_cost = eligible_subquery
                                        ? kAutomaticIndexOutput
                                        : AddLogEst(LogEstLogarithm(rows), kAutomaticIndexOutput);
            WhereLoopHeader hdr{};
            hdr.SetPublished(AccessPathCandidate{
                .kind = PhysicalAccessKind::AutomaticIndex,
                .cost =
                    AccessPathCost{
                        .setup_log_est = setup_cost,
                        .run_log_est = run_cost,
                        .output_log_est = kAutomaticIndexOutput,
                    },
                .covering = true,
                .equality_term_count = 1,
            });
            hdr.source_position = static_cast<std::uint8_t>(position);
            hdr.prerequisites = prerequisites | match.prerequisites;
            return InsertWhereLoopEmplace<AutomaticCandidatePlan>(plan_, loops_, hdr, budget_,
                                                                  std::move(automatic));
          })) {
    return false;
  }
  if (!eligible_catalog || (!has_range_comparison_terms_ && !has_between_terms_)) {
    return true;
  }
  // Consider an automatic ordered covering index for two-sided range join predicates
  // (e.g. `e.ts >= w.s AND e.ts < w.e` or `e.ts BETWEEN w.s AND w.e`) whose bounds
  // depend on an outer source.
  const CatalogTable& table = catalog_->table(*source.table);
  const SourceMask other_sources = AllSources(core_.table_sources.size()) & ~SourceBit(position);
  const auto joins = joins_;
  const LogEst rows = ToLogEst(source.estimated_rows);
  const LogEst setup_cost =
      std::max<LogEst>(0, LogEstLogarithm(rows) + rows + kAutomaticIndexSetupBias);
  struct RangeLoopCandidateSpec {
    ColumnId column{0};
    std::string_view collation_name{};
    TypeAffinity affinity = TypeAffinity::None;
    PhysicalRangeBound lower_bound{};
    PhysicalRangeBound upper_bound{};
    std::size_t lower_term = 0;
    std::size_t upper_term = 0;
    SourceMask bound_prereqs = 0;
  };
  const auto add_range_loop = [&](const RangeLoopCandidateSpec& spec) -> bool {
    if ((spec.bound_prereqs & other_sources) == 0U || (spec.bound_prereqs & ~other_sources) != 0U) {
      return true;
    }
    const LogEst range_output = RangeEstimate(rows, spec.lower_bound, spec.upper_bound);
    const LogEst run_cost = AddLogEst(LogEstLogarithm(rows), range_output);
    AutomaticCandidatePlan automatic{
        .core_index = core_index_,
        .source = source.id,
        .source_kind = source.source_kind,
        .table = source.table,
        .table_root_page = source.root_page,
        .subquery = source.subquery,
        .range =
            PhysicalAutomaticRange{
                .column = spec.column,
                .collation_name = std::string{spec.collation_name},
                .affinity = spec.affinity,
                .lower_bound = spec.lower_bound,
                .upper_bound = spec.upper_bound,
            },
        .selected_terms = SmallBitset{terms_.size()},
    };
    automatic.selected_terms.Set(spec.lower_term);
    automatic.selected_terms.Set(spec.upper_term);
    WhereLoopHeader hdr{};
    hdr.SetPublished(AccessPathCandidate{
        .kind = PhysicalAccessKind::AutomaticIndex,
        .cost =
            AccessPathCost{
                .setup_log_est = setup_cost,
                .run_log_est = run_cost,
                .output_log_est = range_output,
            },
        .covering = true,
        .equality_term_count = 0,
        .range_bound_count = 2,
    });
    hdr.source_position = static_cast<std::uint8_t>(position);
    hdr.prerequisites = prerequisites | spec.bound_prereqs;
    return InsertWhereLoopEmplace<AutomaticCandidatePlan>(plan_, loops_, hdr, budget_,
                                                          std::move(automatic));
  };

  if (has_range_comparison_terms_) {
    struct RangeMatchEntry {
      ColumnId column{0};
      std::string_view collation_name{};
      TypeAffinity affinity = TypeAffinity::None;
      Match match{};
    };
    std::vector<RangeMatchEntry> lowers;
    std::vector<RangeMatchEntry> uppers;
    VisitComparisons([&](std::size_t term_index, bool commuted) {
      const auto& term = terms_[term_index];
      const auto column = commuted ? term.right_column : term.left_column;
      if (!column.has_value() || column->source_position != position ||
          !column->column.has_value() || table.rowid_alias == column->column ||
          !ConstraintCompatibleWithSource(core_, position, joins, term)) {
        return true;
      }
      auto match = ComparisonMatch(term_index, commuted);
      if (!match.has_value() ||
          (match->constraint.kind != IndexConstraintKind::Lower &&
           match->constraint.kind != IndexConstraintKind::Upper) ||
          (match->prerequisites & ~other_sources) != 0U) {
        return true;
      }
      const TypeAffinity col_aff = table.columns[(*column->column).value].affinity;
      if (!IndexAffinityMatches(term.comparison->affinity, col_aff) ||
          !GoodAutomaticColumn(source, *column->column)) {
        return true;
      }
      const RangeMatchEntry entry{
          .column = *column->column,
          .collation_name = collations_[term.comparison->collation.value()].name,
          .affinity = col_aff,
          .match = *match,
      };
      if (match->constraint.kind == IndexConstraintKind::Lower) {
        lowers.push_back(entry);
      } else {
        uppers.push_back(entry);
      }
      return true;
    });
    for (const RangeMatchEntry& lo : lowers) {
      for (const RangeMatchEntry& hi : uppers) {
        if (lo.column != hi.column || !CatalogNamesEqual(lo.collation_name, hi.collation_name)) {
          continue;
        }
        if (!add_range_loop(RangeLoopCandidateSpec{
                .column = lo.column,
                .collation_name = lo.collation_name,
                .affinity = lo.affinity,
                .lower_bound = RangeBound(lo.match, lo.affinity),
                .upper_bound = RangeBound(hi.match, hi.affinity),
                .lower_term = lo.match.term,
                .upper_term = hi.match.term,
                .bound_prereqs = lo.match.prerequisites | hi.match.prerequisites,
            })) {
          return false;
        }
      }
    }
  }
  if (!has_between_terms_) {
    return true;
  }
  for (std::size_t term_index = 0; term_index < terms_.size(); ++term_index) {
    const auto& term = terms_[term_index];
    if (term.between == nullptr || term.between->negated || !term.left_column.has_value() ||
        term.left_column->source_position != position || !term.left_column->column.has_value() ||
        table.rowid_alias == term.left_column->column ||
        !ConstraintCompatibleWithSource(core_, position, joins, term)) {
      continue;
    }
    const ColumnId col = *term.left_column->column;
    const TypeAffinity col_aff = table.columns[col.value].affinity;
    const BoundBetweenExpression& between = *term.between;
    const std::string_view lo_coll = collations_[between.low_collation.value()].name;
    const std::string_view hi_coll = collations_[between.high_collation.value()].name;
    if (!IndexAffinityMatches(between.low_affinity, col_aff) ||
        !IndexAffinityMatches(between.high_affinity, col_aff) ||
        !CatalogNamesEqual(lo_coll, hi_coll) || !GoodAutomaticColumn(source, col)) {
      continue;
    }
    const SourceMask between_prereqs =
        term.left_prerequisites | term.right_prerequisites | term.key_floor;
    if (!add_range_loop(RangeLoopCandidateSpec{
            .column = col,
            .collation_name = lo_coll,
            .affinity = col_aff,
            .lower_bound =
                PhysicalRangeBound{
                    .key = between.low,
                    .predicate = term.predicate,
                    .conjunct_position = term.conjunct_position,
                    .origin = term.origin,
                    .inclusive = true,
                    .probe_affinity = IndexProbeAffinity(bound_, between.low, col_aff),
                },
            .upper_bound =
                PhysicalRangeBound{
                    .key = between.high,
                    .predicate = term.predicate,
                    .conjunct_position = term.conjunct_position,
                    .origin = term.origin,
                    .inclusive = true,
                    .probe_affinity = IndexProbeAffinity(bound_, between.high, col_aff),
                },
            .lower_term = term_index,
            .upper_term = term_index,
            .bound_prereqs = between_prereqs,
        })) {
      return false;
    }
  }
  return true;
}

bool WhereLoopBuilder::AddSource(std::size_t position, SourceMask prerequisites) {
  const auto& declaration = core_.table_sources[position];
  const SourceInfo& source = source_infos_[position];
  if (!AddAutomatic(position, source, prerequisites)) {
    return false;
  }
  SourceMask scan_prereqs = prerequisites;
  if (declaration.kind == BoundSourceKind::VirtualTable) {
    const auto joins = plan_.JoinKinds(core_.table_sources.size());
    if (SourceJoinPreservesRight(joins[position]) && declaration.virtual_without_rowid()) {
      static_cast<void>(
          RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
                                 "RIGHT JOIN is not supported on WITHOUT ROWID virtual tables"));
      return false;
    }
    auto visitor = [&](BoundSourceId dep) {
      if (const auto dep_pos = SourcePosition(core_.table_sources, dep);
          dep_pos.has_value() && *dep_pos != position) {
        scan_prereqs |= SourceBit(*dep_pos);
      }
    };
    for (const BoundVirtualArgument& arg : declaration.virtual_arguments()) {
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
        if (CurrentOptimizerErrorCode(error_slot_) == OptimizerErrorCode::InvalidInput) {
          last_vtab_err = TakeRecordedOptimizerFailure(error_slot_);
          continue;
        }
        return false;
      }
      const auto est_rows = probed->plan->estimated_rows > 0
                                ? static_cast<std::uint64_t>(probed->plan->estimated_rows)
                                : 1ULL;
      const LogEst run_cost = probed->plan->estimated_cost > 0.0
                                  ? ToLogEst(static_cast<std::uint64_t>(
                                        std::min<double>(probed->plan->estimated_cost, 1e15)))
                                  : LogEst{0};
      WhereLoopHeader hdr{};
      hdr.SetPublished(AccessPathCandidate{
          .kind = PhysicalAccessKind::TableScan,
          .cost = AccessPathCost{.setup_log_est = 0,
                                 .run_log_est = run_cost,
                                 .output_log_est = ToLogEst(est_rows)},
      });
      hdr.source_position = static_cast<std::uint8_t>(position);
      hdr.prerequisites = cand_prereqs;
      hdr.sort_index = order_candidates_ ? 1U : 0U;
      if (!InsertWhereLoopEmplace<VirtualTableCandidatePlan>(plan_, loops_, hdr, budget_,
                                                             std::move(*probed))) {
        return false;
      }
      inserted_any = true;
    }
    if (!inserted_any) {
      if (last_vtab_err.has_value()) {
        static_cast<void>(RecordOptimizerError(error_slot_, std::move(*last_vtab_err)));
      } else {
        static_cast<void>(RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
                                                 "virtual table BestIndex found no usable plan"));
      }
      return false;
    }
    return true;
  }
  const BoundTableSource& decl = core_.table_sources[position];
  if (decl.indexed_by.has_value()) {
    if (!source.table.has_value()) {
      const auto& index = catalog_->index(*decl.indexed_by);
      static_cast<void>(RecordOptimizerFailureOwned(error_slot_, OptimizerErrorCode::InvalidInput,
                                                    "cannot use index: " + index.name));
      return false;
    }
    const auto& table = catalog_->table(*source.table);
    const IndexId id = *decl.indexed_by;
    const auto& index = catalog_->index(id);
    if (!IsSupportedIndexShape(bound_, table, index) ||
        (index.partial_predicate.has_value() &&
         !PartialIndexImpliedByTerms(bound_, core_, position,
                                     plan_.JoinKinds(core_.table_sources.size()), terms_, index))) {
      static_cast<void>(RecordOptimizerFailureOwned(error_slot_, OptimizerErrorCode::InvalidInput,
                                                    "cannot use index: " + index.name));
      return false;
    }
    IndexCandidatePlan candidate = IndexTemplate(position, id);
    candidate.node.equalities.reserve(index.key_term_count);
    SetCovering(candidate, source, position);
    const IndexCostContext cost_ctx = MakeIndexCostContext(*catalog_, index, source);
    WhereLoopHeader hdr{};
    hdr.SetPublished(PublishIndexCandidateWithContext(bound_, index, cost_ctx, candidate));
    hdr.source_position = static_cast<std::uint8_t>(position);
    hdr.prerequisites = prerequisites;
    hdr.sort_index = order_candidates_ && !index.statistics.unordered
                         ? static_cast<std::uint32_t>(id.value + 2U)
                         : 0U;
    AdjustOutput(hdr, &candidate.selected_terms, std::nullopt, ToLogEst(source.estimated_rows));
    if (!InsertWhereLoopIndexCopy(plan_, loops_, hdr, candidate, budget_)) {
      return false;
    }
    return AddIndexTerms(hdr, candidate, index, cost_ctx, source,
                         PrefixEstimate(index, source, 0U));
  }
  WhereLoopHeader scan{};
  scan.SetPublished(AccessPathCandidate{.kind = PhysicalAccessKind::TableScan,
                                        .cost = ScanCost(source.estimated_rows)});
  scan.source_position = static_cast<std::uint8_t>(position);
  scan.prerequisites = scan_prereqs;
  scan.sort_index = order_candidates_ ? 1U : 0U;
  AdjustOutput(scan, nullptr, std::nullopt, ToLogEst(source.estimated_rows));
  if (!InsertWhereLoopHeaderOnly(plan_, loops_, scan, budget_)) {
    return false;
  }
  if (source.rowid_eligible && (source_constrained_rowid_mask_ & SourceBit(position)) != 0U) {
    if (!AddRowIdTerms(position, source, prerequisites)) {
      return false;
    }
  }
  if (!source.table.has_value() || decl.not_indexed) {
    return true;
  }
  const auto& table = catalog_->table(AssumePresent(source.table));
  const RequiredSourceValues* const precomputed_required =
      has_base_required_ ? &base_required_[position] : nullptr;
  const std::uint64_t constrained_mask = position < source_constrained_cols_.size()
                                             ? source_constrained_cols_[position]
                                             : kColumnMaskWildcard;
  const bool rowid_constrained = (source_constrained_rowid_mask_ & SourceBit(position)) != 0U;
  const std::uint64_t order_mask = (order_candidates_ && position < source_order_cols_.size())
                                       ? source_order_cols_[position]
                                       : 0ULL;
  return VisitIndexes(*source.table, [&](IndexId id) {
    const auto& index = catalog_->index(id);
    if (!IsSupportedIndexShape(bound_, table, index) ||
        (index.partial_predicate.has_value() &&
         !PartialIndexImpliedByTerms(bound_, core_, position,
                                     plan_.JoinKinds(core_.table_sources.size()), terms_, index))) {
      return true;
    }
    bool lead_constrained = true;
    bool lead_can_order = order_candidates_;
    if (index.key_term_count > 0U) {
      if (const auto* lead_col = std::get_if<ColumnId>(&index.terms[0].target);
          lead_col != nullptr) {
        if (table.rowid_alias.has_value() && *lead_col == *table.rowid_alias) {
          lead_constrained = rowid_constrained;
        } else if (lead_col->value < 63U) {
          const std::uint64_t bit = std::uint64_t{1} << lead_col->value;
          lead_constrained = (constrained_mask & (bit | kColumnMaskWildcard)) != 0U;
          if (order_candidates_) {
            lead_can_order = (order_mask & (bit | kColumnMaskWildcard)) != 0U;
          }
        }
      }
    } else {
      lead_constrained = false;
    }
    const bool is_wr_pk = table.without_rowid && index.origin == IndexOrigin::PrimaryKey;
    if (!lead_constrained && !lead_can_order && !options_.publish_access_candidates &&
        !index.partial_predicate.has_value() && precomputed_required != nullptr &&
        table.columns.size() <= 64U) {
      if (index.can_use_fast_cover_mask) {
        if ((precomputed_required->columns.inline_bits() & ~index.covered_column_mask_64) != 0U ||
            (precomputed_required->rowid && !index.covers_rowid)) {
          return true;
        }
      } else {
        bool has_expr_term = false;
        SmallBitset covered_cols{table.columns.size()};
        bool covered_rowid = false;
        for (const CatalogIndexTerm& t : index.terms) {
          if (const auto* c = std::get_if<ColumnId>(&t.target); c != nullptr) {
            if (c->value < covered_cols.size()) {
              covered_cols.Set(c->value);
            }
          } else if (std::holds_alternative<RowIdIndexTerm>(t.target)) {
            covered_rowid = true;
          } else {
            has_expr_term = true;
            break;
          }
        }
        if (!has_expr_term) {
          if (table.rowid_alias.has_value() && covered_rowid) {
            covered_cols.Set(table.rowid_alias->value);
          }
          const bool covers = precomputed_required->columns.SubsetOf(covered_cols) &&
                              (!precomputed_required->rowid || covered_rowid);
          if (!covers) {
            return true;
          }
        }
      }
    }
    IndexCandidatePlan candidate = IndexTemplate(position, id);
    SetCovering(candidate, source, position, precomputed_required);
    const IndexCostContext cost_ctx = MakeIndexCostContext(*catalog_, index, source);
    WhereLoopHeader hdr{};
    hdr.source_position = static_cast<std::uint8_t>(position);
    hdr.prerequisites = prerequisites;
    hdr.sort_index = order_candidates_ && !index.statistics.unordered
                         ? static_cast<std::uint32_t>(id.value + 2U)
                         : 0U;
    const bool allow_unconstrained_order =
        options_.publish_access_candidates ? order_candidates_ : lead_can_order;
    if (!index.statistics.unordered &&
        (allow_unconstrained_order || index.partial_predicate.has_value() ||
         (!is_wr_pk && candidate.node.covering &&
          ToLogEst(index.statistics.average_row_size.value_or(
              index.derived_row_size != 0U ? index.derived_row_size
                                           : DerivedIndexRowSize(*catalog_, index))) <
              ToLogEst(source.estimated_row_size)))) {
      hdr.SetPublished(PublishIndexCandidateWithContext(bound_, index, cost_ctx, candidate));
      AdjustOutput(hdr, &candidate.selected_terms, std::nullopt, ToLogEst(source.estimated_rows));
      const bool inserted = lead_constrained
                                ? InsertWhereLoopIndexCopy(plan_, loops_, hdr, candidate, budget_)
                                : InsertWhereLoopEmplace<IndexCandidatePlan>(
                                      plan_, loops_, hdr, budget_, std::move(candidate));
      if (!inserted) {
        return false;
      }
    }
    if (!lead_constrained) {
      return true;
    }
    return AddIndexTerms(hdr, candidate, index, cost_ctx, source,
                         PrefixEstimate(index, source, 0U));
  });
}

OptimizerExpected<VirtualTableCandidatePlan> WhereLoopBuilder::ProbeVirtualTable(
    SourceMask ready, bool allow_order_by, std::size_t source_position) {
  const BoundTableSource& decl = core_.table_sources[source_position];
  const auto joins = plan_.JoinKinds(core_.table_sources.size());
  const VirtualTableRegistry* reg =
      options_.virtual_tables != nullptr ? options_.virtual_tables : &CoreVirtualTableRegistry();
  const std::shared_ptr<VirtualTable> vtab =
      decl.virtual_eponymous() ? reg->FindEponymousTable(decl.virtual_module_name())
                               : reg->FindConnectedTable(decl.virtual_table_name());
  if (vtab == nullptr) {
    return std::unexpected(
        RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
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

  for (const BoundVirtualArgument& arg : decl.virtual_arguments()) {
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
      const std::string coll_name = cmp->collation.value() < collations_.size()
                                        ? std::string{collations_[cmp->collation.value()].name}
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
          oterm.collation.value() < collations_.size() &&
          CatalogNamesEqual(collations_[oterm.collation.value()].name, "BINARY");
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
      order_request_.syntax_limit != nullptr && !order_request_.syntax_limit->offset.has_value() &&
      core_.table_sources.size() == 1U && !core_.aggregate.has_value() &&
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
    return std::unexpected(RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
                                                  st.error().message()));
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
          return std::unexpected(RecordOptimizerFailure(
              error_slot_, OptimizerErrorCode::InvalidInput, st.error().message()));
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
          RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
                                 "virtual table BestIndex returned out-of-range argvIndex"));
    }
    if (argv_idx > max_argv) {
      max_argv = argv_idx;
    }
  }
  std::vector<BoundExpressionId> filter_args(static_cast<std::size_t>(max_argv),
                                             BoundExpressionId{0});
  std::vector<bool> assigned(static_cast<std::size_t>(max_argv), false);
  SmallBitset selected_terms{terms_.size()};
  for (std::size_t i = 0U; i < info.constraint_usage.size() && i < bindings.size(); ++i) {
    const auto& usage = info.constraint_usage[i];
    if (usage.argv_index > 0) {
      const auto& bound_expr = bindings[i].expr;
      if (!info.constraints[i].usable || !bound_expr.has_value()) {
        return std::unexpected(
            RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
                                   "virtual table BestIndex selected an unusable constraint"));
      }
      const auto slot = static_cast<std::size_t>(usage.argv_index - 1);
      if (assigned[slot]) {
        return std::unexpected(
            RecordOptimizerFailure(error_slot_, OptimizerErrorCode::InvalidInput,
                                   "virtual table BestIndex assigned duplicate argvIndex slots"));
      }
      filter_args[slot] = *bound_expr;
      assigned[slot] = true;
    }
    if (usage.omit && info.constraints[i].usable) {
      if (const std::optional<std::size_t> term_index = bindings[i].term_index;
          term_index.has_value()) {
        selected_terms.Set(*term_index);
      }
    }
  }
  for (const bool ok : assigned) {
    if (!ok) {
      return std::unexpected(RecordOptimizerFailure(
          error_slot_, OptimizerErrorCode::InvalidInput,
          "virtual table BestIndex produced non-contiguous argvIndex slots"));
    }
  }

  const bool consumed_order = !info.order_by.empty() && info.order_by_consumed;
  return VirtualTableCandidatePlan{
      .plan =
          PhysicalVirtualTablePlan{
              .table_name = std::string{decl.virtual_table_name()},
              .module_name = std::string{decl.virtual_module_name()},
              .eponymous = decl.virtual_eponymous(),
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

OptimizerExpected<void> WhereLoopBuilder::CompleteVirtualTable(WhereLoopId loop, SourceMask ready) {
  WhereLoopHeader& hdr = loops_.headers[loop.value];
  auto probed = ProbeVirtualTable(ready, core_.table_sources.size() == 1U, hdr.source_position);
  if (!probed.has_value()) {
    return std::unexpected(probed.error());
  }
  WhereLoopColdPayload cold{
      .payload = std::move(*probed),
      .virtual_table = {},
  };
  cold.virtual_table = std::get<VirtualTableCandidatePlan>(cold.payload).plan;
  if (hdr.has_payload()) {
    loops_.payloads[hdr.payload_index] = std::move(cold);
  } else {
    hdr.payload_index = loops_.StorePayload(std::move(cold));
  }
  return {};
}

OptimizerExpected<void> WhereLoopBuilder::CompleteAutomatic(WhereLoopId loop, SourceMask ready) {
  WhereLoopHeader& hdr = loops_.headers[loop.value];
  assert(hdr.has_payload());
  auto& automatic = std::get<AutomaticCandidatePlan>(loops_.payloads[hdr.payload_index].payload);
  if (!automatic.completed.has_value()) {
    automatic.completed.emplace(PhysicalAutomaticIndexNode{
        .core_index = automatic.core_index,
        .range = std::move(automatic.range),
        .source = automatic.source,
        .table_root_page = automatic.table_root_page,
        .table = automatic.table,
        .subquery = automatic.subquery,
        .source_kind = automatic.source_kind,
    });
    if (automatic.initial_equality.has_value()) {
      automatic.completed->equalities.push_back(std::move(*automatic.initial_equality));
      automatic.initial_equality.reset();
    }
  }
  PhysicalAutomaticIndexNode& auto_node = *automatic.completed;
  const auto& source = core_.table_sources[hdr.source_position];
  const bool is_subquery = source.kind == BoundSourceKind::Subquery;
  const CatalogTable* const table =
      !is_subquery ? &catalog_->table(AssumePresent(source.table)) : nullptr;
  const SourceInfo information = ResolveTableSource(bound_, source);
  for (const auto& term : terms_) {
    if (CanFilterAutomaticIndex(bound_, core_, plan_.JoinKinds(core_.table_sources.size()),
                                hdr.source_position, term)) {
      auto_node.construction_predicates.push_back(term.predicate);
    }
  }
  if (!auto_node.range.has_value()) {
    auto_node.equalities.clear();
    automatic.selected_terms.ClearAll();
    SourceMask indexed_columns = 0;
    VisitAutomaticDrivers(
        hdr.source_position, information, ready, [&](ColumnId column, const Match& match) {
          const SourceMask bit = SourceBit(std::min(column.value, kTopColumn));
          if ((indexed_columns & bit) != 0U) {
            return true;
          }
          const auto& comparison = *terms_[match.term].comparison;
          const CatalogIndexTerm key{
              .target = column,
              .collation_name = collations_[comparison.collation.value()].name,
          };
          PhysicalIndexEquality equality = Equality(key, information, match);
          equality.collation_name = collations_[comparison.collation.value()].name;
          if (is_subquery) {
            const auto aff = ResolveAutomaticSubqueryAffinities(bound_, source, column, comparison,
                                                                match.constraint.key);
            if (!aff.has_value()) {
              return true;
            }
            equality.build_key_affinity = aff->build_key;
            equality.probe_affinity = aff->probe;
          }
          auto_node.equalities.push_back(equality);
          automatic.selected_terms.Set(match.term);
          indexed_columns |= bit;
          return true;
        });
    if (auto_node.equalities.empty()) {
      return std::unexpected(
          RecordInvariantFailure(error_slot_, "selected automatic loop has no available key"));
    }
  }
  if (table == nullptr) {
    auto required = DiscoverRequiredSubqueryValues(bound_, source, terms_, {}, &core_);
    for (const auto& equality : auto_node.equalities) {
      if (!equality.is_expression && equality.build_key_affinity == TypeAffinity::None &&
          equality.column.value < required.columns.size()) {
        required.columns.Set(equality.column.value, false);
      }
    }
    for (std::size_t column = 0; column < required.columns.size(); ++column) {
      if (required.columns.Test(column)) {
        auto_node.covering_columns.push_back(ColumnId{column});
      }
    }
    if (auto_node.equalities.size() + auto_node.covering_columns.size() >
        kMaximumRecordFieldCount) {
      return std::unexpected(RecordOptimizerFailure(error_slot_,
                                                    OptimizerErrorCode::UnsupportedFeature,
                                                    "automatic index exceeds record field limit"));
    }
  } else {
    auto required = DiscoverRequiredSourceValues(bound_, source.id, *table, terms_, {}, &core_);
    for (const auto& equality : auto_node.equalities) {
      if (!equality.is_expression && equality.column.value < kTopColumn) {
        required.columns.Set(equality.column.value, false);
      }
    }
    if (auto_node.range.has_value() && auto_node.range->column.value < kTopColumn) {
      required.columns.Set(auto_node.range->column.value, false);
    }
    bool wide_columns = false;
    for (std::size_t column = kTopColumn; column < required.columns.size(); ++column) {
      if (required.columns.Test(column)) {
        wide_columns = true;
        break;
      }
    }
    for (std::size_t column = 0; column < required.columns.size(); ++column) {
      if ((required.columns.Test(column) || (wide_columns && column >= kTopColumn)) &&
          table->rowid_alias != ColumnId{column}) {
        auto_node.covering_columns.push_back(ColumnId{column});
      }
    }
    const std::size_t key_cols = auto_node.range.has_value() ? 1U : auto_node.equalities.size();
    if (key_cols + auto_node.covering_columns.size() + 1U > kMaximumRecordFieldCount) {
      return std::unexpected(RecordOptimizerFailure(error_slot_,
                                                    OptimizerErrorCode::UnsupportedFeature,
                                                    "automatic index exceeds record field limit"));
    }
  }
  hdr.equality_term_count = static_cast<std::uint16_t>(auto_node.equalities.size());
  hdr.range_bound_count = auto_node.range.has_value() ? 2U : 0U;
  return {};
}

}  // namespace modern_sqlite::optimizer_detail
