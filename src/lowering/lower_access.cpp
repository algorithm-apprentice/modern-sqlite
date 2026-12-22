#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<void> PlanLowerer::EmitEmpty() {
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (auto limit = EmitLimitInitialization(*completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(*completion); !guards.has_value()) {
    return guards;
  }
  if (auto bound = BindLabel(*completion); !bound.has_value()) {
    return bound;
  }
  return EmitReadCompletion();
}

LoweringResult<void> PlanLowerer::EmitSingleRow() {
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (auto limit = EmitLimitInitialization(*completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(*completion); !guards.has_value()) {
    return guards;
  }
  if (auto filters = EmitFilters(*completion); !filters.has_value()) {
    return filters;
  }
  if (auto offset = EmitOffset(*completion); !offset.has_value()) {
    return offset;
  }
  if (auto projection = EmitProjection(*completion); !projection.has_value()) {
    return projection;
  }
  if (auto bound = BindLabel(*completion); !bound.has_value()) {
    return bound;
  }
  return EmitReadCompletion();
}

LoweringResult<void> PlanLowerer::EmitIndexKeyExpression(
    BoundExpressionId expression, bool reject_null, std::optional<Label> null_target,
    std::optional<CursorId> positioned_cursor) {
  auto emitted = EmitExpressionAtHome(expression);
  if (!emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  const RegisterId home = *emitted;
  if (reject_null) {
    if (!null_target.has_value()) {
      return std::unexpected(InternalFailure("NULL-rejecting index key has no completion label"));
    }
    if (positioned_cursor.has_value()) {
      auto accepted = CreateLabel();
      if (!accepted.has_value()) {
        return std::unexpected(accepted.error());
      }
      if (auto jumped = EmitJumpIf(home, JumpCondition::IfNotNull, *accepted);
          !jumped.has_value()) {
        return jumped;
      }
      // The rejection edge joins seek misses, which have no positioned row.
      if (auto cleared = Append(NullRowInstruction{.cursor = *positioned_cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
      if (auto jumped = EmitJump(*null_target); !jumped.has_value()) {
        return jumped;
      }
      return BindLabel(*accepted);
    }
    return EmitJumpIf(home, JumpCondition::IfNull, *null_target);
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitPopulateInKeyRelation(RelationId relation,
                                                            RegisterId key_register,
                                                            const PhysicalInKeySource& in_source,
                                                            bool is_rowid, bool already_open) {
  if (already_open) {
    if (auto reset = Append(ResetRelationInstruction{.relation = relation}); !reset.has_value()) {
      return reset;
    }
  } else {
    if (auto opened = Append(OpenRelationInstruction{.relation = relation}); !opened.has_value()) {
      return opened;
    }
  }
  const TypeAffinity effective_affinity =
      is_rowid
          ? TypeAffinity::Integer
          : (in_source.affinity == TypeAffinity::Real ? TypeAffinity::Numeric : in_source.affinity);
  if (in_source.subquery.has_value()) {
    const BoundQueryId query_id = *in_source.subquery;
    if (query_id.value() == 0U || query_id.value() > statement_.query_frames.size()) {
      return std::unexpected(InternalFailure("IN-list subquery has invalid query ownership"));
    }
    return statement_.query_frames[query_id.value() - 1U]->EmitMembershipQuery(*this, relation,
                                                                               effective_affinity);
  }
  for (const BoundExpressionId val_expr : in_source.values) {
    auto skip = CreateLabel();
    if (!skip.has_value()) {
      return std::unexpected(skip.error());
    }
    if (auto emitted = EmitExpression(val_expr, key_register); !emitted.has_value()) {
      return emitted;
    }
    if (auto skipped = EmitJumpIf(key_register, JumpCondition::IfNull, *skip);
        !skipped.has_value()) {
      return skipped;
    }
    if (effective_affinity != TypeAffinity::None && effective_affinity != TypeAffinity::Blob) {
      if (auto coerced = Append(ApplyAffinityInstruction{
              .input = key_register,
              .affinity = effective_affinity,
              .output = key_register,
          });
          !coerced.has_value()) {
        return coerced;
      }
    }
    auto inserted = ConvertProgramResult(
        AssumeValue(builder_).EmitInsertRelation(relation, key_register, 1,
                                                 RelationInsertMode::KeepExisting, *skip),
        "unable to insert IN-list key into relation");
    if (!inserted.has_value()) {
      return std::unexpected(inserted.error());
    }
    if (auto bound = BindLabel(*skip); !bound.has_value()) {
      return bound;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitIndexEqualityExpressions(
    std::span<const PhysicalIndexEquality> equalities, std::optional<Label> null_target) {
  for (const auto& equality : equalities) {
    if (equality.in_source.has_value()) {
      continue;
    }
    if (auto emitted = EmitIndexKeyExpression(equality.key, equality.reject_null, null_target);
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitIndexKeyExpressions(
    const PhysicalIndexScanNode& index, const IndexTraversal& traversal, IndexKeyPhase phase,
    std::optional<Label> null_target, std::optional<CursorId> positioned_cursor) {
  if (phase == IndexKeyPhase::start) {
    if (auto equalities = EmitIndexEqualityExpressions(index.equalities, null_target);
        !equalities.has_value()) {
      return equalities;
    }
  }
  const auto& bound = phase == IndexKeyPhase::start ? traversal.start : traversal.end;
  if (bound.expression != nullptr && bound.expression->synthetic_text_key.has_value()) {
    return {};
  }
  if (phase == IndexKeyPhase::end && bound.expression != nullptr &&
      !positioned_cursor.has_value()) {
    return std::unexpected(InternalFailure("range-end key has no positioned cursor"));
  }
  return bound.expression != nullptr
             ? EmitIndexKeyExpression(bound.expression->key, true, null_target, positioned_cursor)
             : LoweringResult<void>{};
}

LoweringResult<std::uint32_t> PlanLowerer::EmitIndexKeyBlock(const PhysicalIndexScanNode& index,
                                                             IndexTraversalBound range_bound,
                                                             IndexKeyPhase phase) {
  if (!read_registers_->index_key_first.has_value()) {
    return std::unexpected(InternalFailure("covering index key register block is invalid"));
  }
  return EmitIndexKeyBlock(index, range_bound, *read_registers_->index_key_first,
                           read_registers_->index_key_capacity, phase,
                           read_registers_->in_key_register);
}

LoweringResult<std::uint32_t> PlanLowerer::EmitIndexKeyBlock(
    const PhysicalIndexScanNode& index, IndexTraversalBound range_bound, RegisterId first,
    std::uint32_t capacity, IndexKeyPhase phase, std::optional<RegisterId> in_key_register) {
  return EmitIndexKeyBlock(index.equalities, index.range.has_value() ? &*index.range : nullptr,
                           range_bound, first, capacity, phase, in_key_register);
}

LoweringResult<std::uint32_t> PlanLowerer::EmitIndexKeyBlock(
    std::span<const PhysicalIndexEquality> equalities, const PhysicalIndexRange* range,
    IndexTraversalBound range_bound, RegisterId first, std::uint32_t capacity, IndexKeyPhase phase,
    std::optional<RegisterId> in_key_register) {
  if ((range_bound.expression != nullptr && range_bound.implicit_null) ||
      (range_bound.expression != nullptr && range == nullptr)) {
    return std::unexpected(InternalFailure("covering index range boundary is invalid"));
  }
  const std::size_t count =
      equalities.size() + static_cast<std::size_t>(range_bound.has_range_term());
  if (count == 0U || count > capacity) {
    return std::unexpected(InternalFailure("covering index key register block is invalid"));
  }
  std::size_t offset = phase == IndexKeyPhase::start ? 0U : equalities.size();
  const auto copy_term = [&](BoundExpressionId expression,
                             TypeAffinity affinity) -> LoweringResult<void> {
    const RegisterId destination{first.value() + static_cast<std::uint32_t>(offset++)};
    auto home = Home(expression);
    if (!home.has_value()) {
      return std::unexpected(home.error());
    }
    if (auto copied = Append(CopyInstruction{
            .input = *home,
            .output = destination,
        });
        !copied.has_value()) {
      return copied;
    }
    const TypeAffinity key_affinity =
        affinity == TypeAffinity::Real ? TypeAffinity::Numeric : affinity;
    return Append(ApplyAffinityInstruction{
        .input = destination,
        .affinity = key_affinity,
        .output = destination,
    });
  };
  if (phase == IndexKeyPhase::start) {
    for (const PhysicalIndexEquality& equality : equalities) {
      if (equality.in_source.has_value()) {
        if (!in_key_register.has_value()) {
          return std::unexpected(InternalFailure("IN-list index equality has no key register"));
        }
        const RegisterId destination{first.value() + static_cast<std::uint32_t>(offset++)};
        if (auto copied = Append(CopyInstruction{
                .input = *in_key_register,
                .output = destination,
            });
            !copied.has_value()) {
          return std::unexpected(copied.error());
        }
        continue;
      }
      if (auto copied = copy_term(equality.key, equality.probe_affinity); !copied.has_value()) {
        return std::unexpected(copied.error());
      }
    }
  }
  if (range_bound.expression != nullptr) {
    if (range_bound.expression->synthetic_text_key.has_value()) {
      auto constant =
          AddConstant(SqlValue::Text(Utf8View{*range_bound.expression->synthetic_text_key}));
      if (!constant.has_value()) {
        return std::unexpected(constant.error());
      }
      const RegisterId destination{first.value() + static_cast<std::uint32_t>(offset++)};
      if (auto loaded =
              Append(LoadConstantInstruction{.constant = *constant, .output = destination});
          !loaded.has_value()) {
        return std::unexpected(loaded.error());
      }
    } else if (auto copied =
                   copy_term(range_bound.expression->key, range_bound.expression->probe_affinity);
               !copied.has_value()) {
      return std::unexpected(copied.error());
    }
  } else if (range_bound.implicit_null) {
    auto null = EnsureNullConstant();
    if (!null.has_value()) {
      return std::unexpected(null.error());
    }
    const RegisterId destination{first.value() + static_cast<std::uint32_t>(offset)};
    if (auto loaded = Append(LoadConstantInstruction{.constant = *null, .output = destination});
        !loaded.has_value()) {
      return std::unexpected(loaded.error());
    }
  }
  return static_cast<std::uint32_t>(count);
}

LoweringResult<IndexNullScan> PlanLowerer::CreateIndexNullScan(const IndexTraversal& traversal,
                                                               std::optional<RegisterId> pass,
                                                               bool like_blob_fallback) {
  if (!pass.has_value()) {
    return std::unexpected(InternalFailure("two-pass index scan has no pass register"));
  }
  auto second = CreateLabel();
  auto exhausted = CreateLabel();
  auto zero = EnsureZeroConstant();
  if (!second.has_value()) {
    return std::unexpected(second.error());
  }
  if (!exhausted.has_value()) {
    return std::unexpected(exhausted.error());
  }
  if (!zero.has_value()) {
    return std::unexpected(zero.error());
  }
  if (auto initialized = Append(LoadConstantInstruction{.constant = *zero, .output = *pass});
      !initialized.has_value()) {
    return std::unexpected(initialized.error());
  }
  return IndexNullScan{
      .pass = *pass,
      .second_pass = *second,
      .exhausted = *exhausted,
      .nulls_first = traversal.nulls_first,
      .like_blob_fallback = like_blob_fallback,
  };
}

LoweringResult<void> PlanLowerer::EmitIndexNullScanStart(const PhysicalIndexScanNode& index,
                                                         const IndexNullScan& scan, CursorId cursor,
                                                         RegisterId first, std::uint32_t count) {
  if (count == 0U) {
    return std::unexpected(InternalFailure("two-pass index scan has no key"));
  }
  auto positioned = CreateLabel();
  auto one = EnsureOneConstant();
  auto zero = EnsureZeroConstant();
  if (!positioned.has_value()) {
    return std::unexpected(positioned.error());
  }
  if (!one.has_value()) {
    return std::unexpected(one.error());
  }
  if (!zero.has_value()) {
    return std::unexpected(zero.error());
  }
  if (auto initialized = Append(LoadConstantInstruction{.constant = *one, .output = scan.pass});
      !initialized.has_value()) {
    return initialized;
  }
  if (scan.like_blob_fallback) {
    if (!index.range.has_value() || !index.range->upper.has_value() ||
        !index.range->upper->synthetic_text_key.has_value()) {
      return std::unexpected(InternalFailure("LIKE/GLOB blob fallback missing synthetic upper"));
    }
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekIndex(cursor, first, count, scan.exhausted,
                                            IndexSeekMode::GreaterOrEqual),
        "unable to position LIKE/GLOB prefix scan");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
    auto upper_const =
        AddConstant(SqlValue::Text(Utf8View{*index.range->upper->synthetic_text_key}));
    if (!upper_const.has_value()) {
      return std::unexpected(upper_const.error());
    }
    const RegisterId range_reg{first.value() + count - 1U};
    if (auto loaded =
            Append(LoadConstantInstruction{.constant = *upper_const, .output = range_reg});
        !loaded.has_value()) {
      return loaded;
    }
    if (auto jumped = EmitJump(*positioned); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(scan.second_pass); !bound.has_value()) {
      return bound;
    }
    if (auto selected = Append(LoadConstantInstruction{.constant = *zero, .output = scan.pass});
        !selected.has_value()) {
      return selected;
    }
    auto empty_blob = AddConstant(SqlValue::Blob(ByteBuffer{}));
    if (!empty_blob.has_value()) {
      return std::unexpected(empty_blob.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{.constant = *empty_blob, .output = range_reg});
        !loaded.has_value()) {
      return loaded;
    }
    auto blob_sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekIndex(cursor, first, count, scan.exhausted,
                                            IndexSeekMode::GreaterOrEqual),
        "unable to position LIKE/GLOB blob fallback scan");
    if (!blob_sought.has_value()) {
      return std::unexpected(blob_sought.error());
    }
    return BindLabel(*positioned);
  }
  auto sought = ConvertProgramResult(
      AssumeValue(builder_).EmitSeekIndex(
          cursor, first, count, scan.exhausted,
          lowering_internal::ResolveIndexSeekMode(index.direction, scan.nulls_first)),
      "unable to position the first NULL-order partition");
  if (!sought.has_value()) {
    return std::unexpected(sought.error());
  }
  if (auto jumped = EmitJump(*positioned); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(scan.second_pass); !bound.has_value()) {
    return bound;
  }
  if (auto selected = Append(LoadConstantInstruction{.constant = *zero, .output = scan.pass});
      !selected.has_value()) {
    return selected;
  }
  const ProgramResult<InstructionAddress> second =
      count > 1U ? AssumeValue(builder_).EmitSeekIndex(
                       cursor, first, count - 1U, scan.exhausted,
                       lowering_internal::ResolveIndexSeekMode(index.direction, true))
                 : (index.direction == PhysicalScanDirection::Reverse
                        ? AssumeValue(builder_).EmitLast(cursor, scan.exhausted)
                        : AssumeValue(builder_).EmitRewind(cursor, scan.exhausted));
  auto restarted =
      ConvertProgramResult(second, "unable to position the second NULL-order partition");
  if (!restarted.has_value()) {
    return std::unexpected(restarted.error());
  }
  return BindLabel(*positioned);
}

LoweringResult<void> PlanLowerer::EmitIndexNullScanEndCheck(const PhysicalIndexScanNode& index,
                                                            const IndexNullScan& scan,
                                                            CursorId cursor, RegisterId first,
                                                            std::uint32_t count) {
  if (count == 0U) {
    return std::unexpected(InternalFailure("two-pass index scan has no end key"));
  }
  auto second = CreateLabel();
  auto accepted = CreateLabel();
  if (!second.has_value()) {
    return std::unexpected(second.error());
  }
  if (!accepted.has_value()) {
    return std::unexpected(accepted.error());
  }
  if (scan.like_blob_fallback) {
    if (auto selected = EmitJumpIf(scan.pass, JumpCondition::IfFalse, *second);
        !selected.has_value()) {
      return selected;
    }
    auto checked1 = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckIndexRange(cursor, first, count, scan.exhausted,
                                                  IndexRangeEndMode::Exclusive),
        "unable to check LIKE/GLOB upper bound");
    if (!checked1.has_value()) {
      return std::unexpected(checked1.error());
    }
    if (auto jumped = EmitJump(*accepted); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*second); !bound.has_value()) {
      return bound;
    }
    if (count > 1U) {
      auto checked2 = ConvertProgramResult(
          AssumeValue(builder_).EmitCheckIndexRange(cursor, first, count - 1U, scan.exhausted,
                                                    IndexRangeEndMode::Inclusive),
          "unable to check LIKE/GLOB blob fallback prefix");
      if (!checked2.has_value()) {
        return std::unexpected(checked2.error());
      }
    }
    return BindLabel(*accepted);
  }
  const auto check = [&](std::uint32_t fields, bool inclusive) -> LoweringResult<void> {
    if (fields == 0U) {
      return {};
    }
    auto checked = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckIndexRange(
            cursor, first, fields, scan.exhausted,
            lowering_internal::ResolveIndexRangeEndMode(index.direction, inclusive)),
        "unable to check a NULL-order partition boundary");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
    return {};
  };
  if (auto selected = EmitJumpIf(scan.pass, JumpCondition::IfFalse, *second);
      !selected.has_value()) {
    return selected;
  }
  if (auto checked = check(scan.nulls_first ? count : count - 1U, true); !checked.has_value()) {
    return checked;
  }
  if (auto jumped = EmitJump(*accepted); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*second); !bound.has_value()) {
    return bound;
  }
  if (auto checked = check(count, !scan.nulls_first); !checked.has_value()) {
    return checked;
  }
  return BindLabel(*accepted);
}

LoweringResult<void> PlanLowerer::EmitIndexNullScanCompletion(const IndexNullScan& scan,
                                                              CursorId cursor,
                                                              std::optional<CursorId> table_cursor,
                                                              Label completion) {
  if (auto bound = BindLabel(scan.exhausted); !bound.has_value()) {
    return bound;
  }
  if (table_cursor.has_value()) {
    if (auto cleared = Append(NullRowInstruction{.cursor = *table_cursor, .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
  }
  if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
      !cleared.has_value()) {
    return cleared;
  }
  if (auto finished = EmitJumpIf(scan.pass, JumpCondition::IfFalse, completion);
      !finished.has_value()) {
    return finished;
  }
  return EmitJump(scan.second_pass);
}

LoweringResult<void> PlanLowerer::EmitCoveringIndexScan(const PhysicalIndexScanNode& index) {
  if (!read_registers_->cursor.has_value()) {
    return std::unexpected(InternalFailure("covering index scan has no cursor"));
  }
  auto resolved_traversal = ResolveIndexTraversal(index, *bound_select_->catalog());
  if (!resolved_traversal.has_value()) {
    return std::unexpected(resolved_traversal.error());
  }
  const IndexTraversal& traversal = *resolved_traversal;
  const bool unique_exact =
      lowering_internal::IsUniqueExactIndexLookup(*bound_select_->catalog(), index);
  const bool reverse = index.direction == PhysicalScanDirection::Reverse;
  const bool has_start_key = traversal.has_start_key;
  const bool has_end_key = !unique_exact && traversal.has_end_key;
  const PhysicalInKeySource* in_source = nullptr;
  for (const PhysicalIndexEquality& equality : index.equalities) {
    if (equality.in_source.has_value()) {
      in_source = &*equality.in_source;
      break;
    }
  }
  const bool rejects_null =
      std::ranges::any_of(index.equalities,
                          [](const PhysicalIndexEquality& equality) {
                            return !equality.in_source.has_value() && equality.reject_null;
                          }) ||
      (traversal.start.expression != nullptr &&
       !traversal.start.expression->synthetic_text_key.has_value());

  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion() || rejects_null) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  const bool limit_already_initialized = read_registers_->limit_initialized;
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  std::optional<IndexNullScan> null_scan;
  if (index.two_pass_null_order || index.like_blob_fallback) {
    auto created =
        CreateIndexNullScan(traversal, read_registers_->index_null_pass, index.like_blob_fallback);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    null_scan = *created;
  }
  if (!index.equalities.empty() || index.range.has_value()) {
    if (auto keys =
            EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::start, closed_completion);
        !keys.has_value()) {
      return keys;
    }
  }

  struct CoveringInScan {
    RelationId relation;
    RegisterId key_reg;
    Label empty_completion;
    Label loop;
    Label advance_positioned;
    Label advance_unpositioned;
  };
  std::optional<CoveringInScan> in_scan;
  if (in_source != nullptr) {
    if (!read_registers_->in_relation.has_value() ||
        !read_registers_->in_key_register.has_value()) {
      return std::unexpected(InternalFailure("covering index IN scan resources are incomplete"));
    }
    auto empty_lbl = CreateLabel();
    auto loop_lbl = CreateLabel();
    auto adv_pos = CreateLabel();
    auto adv_unpos = CreateLabel();
    if (!empty_lbl.has_value() || !loop_lbl.has_value() || !adv_pos.has_value() ||
        !adv_unpos.has_value()) {
      return std::unexpected(InternalFailure("unable to create covering index IN labels"));
    }
    in_scan = CoveringInScan{
        .relation = *read_registers_->in_relation,
        .key_reg = *read_registers_->in_key_register,
        .empty_completion = *empty_lbl,
        .loop = *loop_lbl,
        .advance_positioned = *adv_pos,
        .advance_unpositioned = *adv_unpos,
    };
    if (auto populated = EmitPopulateInKeyRelation(in_scan->relation, in_scan->key_reg, *in_source,
                                                   false, false);
        !populated.has_value()) {
      return populated;
    }
    auto rewound_in = ConvertProgramResult(
        AssumeValue(builder_).EmitRewindRelation(in_scan->relation, in_scan->empty_completion),
        "unable to rewind covering index IN relation");
    if (!rewound_in.has_value()) {
      return std::unexpected(rewound_in.error());
    }
  }

  std::uint32_t start_key_count = 0;
  if (!in_scan.has_value() && has_start_key) {
    auto key = EmitIndexKeyBlock(index, traversal.start);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    start_key_count = *key;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }

  if (in_scan.has_value()) {
    if (auto bound = BindLabel(in_scan->loop); !bound.has_value()) {
      return bound;
    }
    if (auto read_key = Append(ReadRelationFieldInstruction{
            .relation = in_scan->relation,
            .field = 0,
            .output = in_scan->key_reg,
        });
        !read_key.has_value()) {
      return read_key;
    }
    if (auto skipped =
            EmitJumpIf(in_scan->key_reg, JumpCondition::IfNull, in_scan->advance_unpositioned);
        !skipped.has_value()) {
      return skipped;
    }
    if (has_start_key) {
      auto key = EmitIndexKeyBlock(index, traversal.start);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      start_key_count = *key;
    }
  }

  auto unpositioned_completion = CreateLabel();
  if (!unpositioned_completion.has_value()) {
    return std::unexpected(unpositioned_completion.error());
  }
  if (unique_exact) {
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekIndex(
            AssumeValue(read_registers_->cursor), AssumeValue(read_registers_->index_key_first),
            start_key_count, *unpositioned_completion, IndexSeekMode::Equal),
        "unable to emit unique covering index seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
    auto done_label = CreateLabel();
    if (!done_label.has_value()) {
      return std::unexpected(done_label.error());
    }
    if (auto filters = EmitFilters(*done_label); !filters.has_value()) {
      return filters;
    }
    if (auto offset = EmitOffset(*done_label); !offset.has_value()) {
      return offset;
    }
    if (auto projection = EmitProjection(*done_label); !projection.has_value()) {
      return projection;
    }
    if (AppliesLimitToSourceRows()) {
      if (auto countdown =
              EmitLimitCountdown({.continue_target = *done_label, .exhausted_target = *done_label});
          !countdown.has_value()) {
        return countdown;
      }
    }
    std::array<ReadExitSite, 3U> exits{};
    std::size_t exit_count = 0U;
    exits[exit_count++] = ReadExitSite{
        .label = *done_label,
        .cursor = read_registers_->cursor,
    };
    exits[exit_count++] = ReadExitSite{
        .label = *unpositioned_completion,
        .cursor = read_registers_->cursor,
    };
    if (closed_completion.has_value()) {
      exits[exit_count++] = ReadExitSite{
          .label = closed_completion,
          .is_prelimit_closed = true,
      };
    }
    return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                             limit_already_initialized);
  }
  auto row_loop = CreateLabel();
  auto advance = CreateLabel();
  if (!row_loop.has_value()) {
    return std::unexpected(row_loop.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  const Label seek_miss_target =
      in_scan.has_value() ? in_scan->advance_unpositioned : *unpositioned_completion;
  if (null_scan.has_value()) {
    if (auto started =
            EmitIndexNullScanStart(index, *null_scan, AssumeValue(read_registers_->cursor),
                                   AssumeValue(read_registers_->index_key_first), start_key_count);
        !started.has_value()) {
      return started;
    }
  } else if (has_start_key) {
    auto sought = ConvertProgramResult(
        EmitIndexTraversalSeek(
            AssumeValue(builder_), index, traversal, AssumeValue(read_registers_->cursor),
            AssumeValue(read_registers_->index_key_first), start_key_count, seek_miss_target),
        "unable to emit covering index seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        reverse
            ? AssumeValue(builder_).EmitLast(AssumeValue(read_registers_->cursor), seek_miss_target)
            : AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor),
                                               seek_miss_target);
    auto rewound = ConvertProgramResult(positioned, "unable to emit covering index positioning");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }

  std::uint32_t end_key_count = 0;
  if (index.like_blob_fallback) {
    end_key_count = start_key_count;
  } else if (has_end_key) {
    if (auto keys = EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::end, seek_miss_target,
                                            read_registers_->cursor);
        !keys.has_value()) {
      return keys;
    }
    auto key = EmitIndexKeyBlock(index, traversal.end, IndexKeyPhase::end);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    end_key_count = *key;
  }

  std::optional<Label> positioned_completion;
  if (AppliesLimitToSourceRows()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    positioned_completion = *label;
  }
  if (auto bound = BindLabel(*row_loop); !bound.has_value()) {
    return bound;
  }
  if (null_scan.has_value()) {
    if (auto checked =
            EmitIndexNullScanEndCheck(index, *null_scan, AssumeValue(read_registers_->cursor),
                                      AssumeValue(read_registers_->index_key_first), end_key_count);
        !checked.has_value()) {
      return checked;
    }
  } else if (has_end_key) {
    const Label end_target =
        in_scan.has_value() ? in_scan->advance_positioned : *unpositioned_completion;
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(
            AssumeValue(builder_), index, traversal, AssumeValue(read_registers_->cursor),
            AssumeValue(read_registers_->index_key_first), end_key_count, end_target),
        "unable to emit covering index end check");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
  }
  if (auto filters = EmitFilters(*advance); !filters.has_value()) {
    return filters;
  }
  if (auto offset = EmitOffset(*advance); !offset.has_value()) {
    return offset;
  }
  if (auto projection = EmitProjection(*advance); !projection.has_value()) {
    return projection;
  }

  if (AppliesLimitToSourceRows()) {
    if (!positioned_completion.has_value()) {
      return std::unexpected(InternalFailure("covering index LIMIT has no completion label"));
    }
    if (auto countdown = EmitLimitCountdown(
            {.continue_target = *advance, .exhausted_target = *positioned_completion});
        !countdown.has_value()) {
      return countdown;
    }
  }

  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  const ProgramResult<InstructionAddress> advanced =
      reverse ? AssumeValue(builder_).EmitPrevious(AssumeValue(read_registers_->cursor), *row_loop)
              : AssumeValue(builder_).EmitNext(AssumeValue(read_registers_->cursor), *row_loop);
  auto next = ConvertProgramResult(advanced, "unable to emit covering index advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  if (in_scan.has_value()) {
    if (auto jumped = EmitJump(in_scan->advance_unpositioned); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(in_scan->advance_positioned); !bound.has_value()) {
      return bound;
    }
    if (auto cleared = Append(
            NullRowInstruction{.cursor = AssumeValue(read_registers_->cursor), .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
    if (auto bound = BindLabel(in_scan->advance_unpositioned); !bound.has_value()) {
      return bound;
    }
    auto next_in = ConvertProgramResult(
        AssumeValue(builder_).EmitNextRelation(in_scan->relation, in_scan->loop),
        "unable to advance covering index IN relation");
    if (!next_in.has_value()) {
      return std::unexpected(next_in.error());
    }
  }
  if (null_scan.has_value()) {
    if (auto completed =
            EmitIndexNullScanCompletion(*null_scan, AssumeValue(read_registers_->cursor),
                                        std::nullopt, *unpositioned_completion);
        !completed.has_value()) {
      return completed;
    }
  }
  std::array<ReadExitSite, 4U> exits{};
  std::size_t exit_count = 0U;
  exits[exit_count++] = ReadExitSite{
      .label = *unpositioned_completion,
      .cursor = read_registers_->cursor,
      .close_relation = in_scan.has_value() ? std::optional{in_scan->relation} : std::nullopt,
  };
  if (positioned_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = positioned_completion,
        .cursor = read_registers_->cursor,
        .close_relation = in_scan.has_value() ? std::optional{in_scan->relation} : std::nullopt,
    };
  }
  if (in_scan.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = in_scan->empty_completion,
        .close_relation = in_scan->relation,
    };
  }
  if (closed_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = closed_completion,
        .is_prelimit_closed = true,
    };
  }
  return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                           limit_already_initialized);
}

LoweringResult<void> PlanLowerer::EmitNoncoveringIndexScan(const PhysicalIndexScanNode& index) {
  if (index.covering || !read_registers_->cursor.has_value() ||
      !read_registers_->index_cursor.has_value() ||
      !read_registers_->index_rowid_register.has_value()) {
    return std::unexpected(InternalFailure("noncovering index scan resources are incomplete"));
  }
  const CursorId index_cursor = AssumeValue(read_registers_->index_cursor);
  const CursorId table_cursor = AssumeValue(read_registers_->cursor);
  auto resolved_traversal = ResolveIndexTraversal(index, *bound_select_->catalog());
  if (!resolved_traversal.has_value()) {
    return std::unexpected(resolved_traversal.error());
  }
  const IndexTraversal& traversal = *resolved_traversal;
  const bool unique_exact =
      lowering_internal::IsUniqueExactIndexLookup(*bound_select_->catalog(), index);
  const bool reverse = index.direction == PhysicalScanDirection::Reverse;
  const bool has_start_key = traversal.has_start_key;
  const bool has_end_key = !unique_exact && traversal.has_end_key;
  const PhysicalInKeySource* in_source = nullptr;
  for (const PhysicalIndexEquality& equality : index.equalities) {
    if (equality.in_source.has_value()) {
      in_source = &*equality.in_source;
      break;
    }
  }
  const bool rejects_null =
      std::ranges::any_of(index.equalities,
                          [](const PhysicalIndexEquality& equality) {
                            return !equality.in_source.has_value() && equality.reject_null;
                          }) ||
      (traversal.start.expression != nullptr &&
       !traversal.start.expression->synthetic_text_key.has_value());

  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion() || rejects_null) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  const bool limit_already_initialized = read_registers_->limit_initialized;
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  std::optional<IndexNullScan> null_scan;
  if (index.two_pass_null_order || index.like_blob_fallback) {
    auto created =
        CreateIndexNullScan(traversal, read_registers_->index_null_pass, index.like_blob_fallback);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    null_scan = *created;
  }
  if (auto keys =
          EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::start, closed_completion);
      !keys.has_value()) {
    return keys;
  }

  struct NoncoveringInScan {
    RelationId relation;
    RegisterId key_reg;
    Label empty_completion;
    Label loop;
    Label advance_positioned;
    Label advance_unpositioned;
  };
  std::optional<NoncoveringInScan> in_scan;
  if (in_source != nullptr) {
    if (!read_registers_->in_relation.has_value() ||
        !read_registers_->in_key_register.has_value()) {
      return std::unexpected(InternalFailure("noncovering index IN scan resources are incomplete"));
    }
    auto empty_lbl = CreateLabel();
    auto loop_lbl = CreateLabel();
    auto adv_pos = CreateLabel();
    auto adv_unpos = CreateLabel();
    if (!empty_lbl.has_value() || !loop_lbl.has_value() || !adv_pos.has_value() ||
        !adv_unpos.has_value()) {
      return std::unexpected(InternalFailure("unable to create noncovering index IN labels"));
    }
    in_scan = NoncoveringInScan{
        .relation = *read_registers_->in_relation,
        .key_reg = *read_registers_->in_key_register,
        .empty_completion = *empty_lbl,
        .loop = *loop_lbl,
        .advance_positioned = *adv_pos,
        .advance_unpositioned = *adv_unpos,
    };
    if (auto populated = EmitPopulateInKeyRelation(in_scan->relation, in_scan->key_reg, *in_source,
                                                   false, false);
        !populated.has_value()) {
      return populated;
    }
    auto rewound_in = ConvertProgramResult(
        AssumeValue(builder_).EmitRewindRelation(in_scan->relation, in_scan->empty_completion),
        "unable to rewind noncovering index IN relation");
    if (!rewound_in.has_value()) {
      return std::unexpected(rewound_in.error());
    }
  }

  std::uint32_t start_key_count = 0;
  if (!in_scan.has_value() && has_start_key) {
    auto key = EmitIndexKeyBlock(index, traversal.start);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    start_key_count = *key;
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = index_cursor});
      !opened.has_value()) {
    return opened;
  }
  const bool eager_table_open = null_scan.has_value() || in_scan.has_value();
  if (eager_table_open) {
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = table_cursor});
        !opened.has_value()) {
      return opened;
    }
  }

  if (in_scan.has_value()) {
    if (auto bound = BindLabel(in_scan->loop); !bound.has_value()) {
      return bound;
    }
    if (auto read_key = Append(ReadRelationFieldInstruction{
            .relation = in_scan->relation,
            .field = 0,
            .output = in_scan->key_reg,
        });
        !read_key.has_value()) {
      return read_key;
    }
    if (auto skipped =
            EmitJumpIf(in_scan->key_reg, JumpCondition::IfNull, in_scan->advance_unpositioned);
        !skipped.has_value()) {
      return skipped;
    }
    if (has_start_key) {
      auto key = EmitIndexKeyBlock(index, traversal.start);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      start_key_count = *key;
    }
  }

  if (unique_exact) {
    auto index_missing = CreateLabel();
    if (!index_missing.has_value()) {
      return std::unexpected(index_missing.error());
    }
    auto sought =
        ConvertProgramResult(AssumeValue(builder_).EmitSeekIndex(
                                 index_cursor, AssumeValue(read_registers_->index_key_first),
                                 start_key_count, *index_missing, IndexSeekMode::Equal),
                             "unable to emit unique noncovering index seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
    auto done_label = CreateLabel();
    if (!done_label.has_value()) {
      return std::unexpected(done_label.error());
    }
    if (auto table_sought = EmitIndexTableLookup(AssumeValue(builder_), index_cursor, table_cursor,
                                                 AssumeValue(read_registers_->index_rowid_register),
                                                 true, read_registers_->index_lookup_pk_count);
        !table_sought.has_value()) {
      return table_sought;
    }
    if (auto filters = EmitFilters(*done_label); !filters.has_value()) {
      return filters;
    }
    if (auto offset = EmitOffset(*done_label); !offset.has_value()) {
      return offset;
    }
    if (auto projection = EmitProjection(*done_label); !projection.has_value()) {
      return projection;
    }
    if (AppliesLimitToSourceRows()) {
      if (auto countdown =
              EmitLimitCountdown({.continue_target = *done_label, .exhausted_target = *done_label});
          !countdown.has_value()) {
        return countdown;
      }
    }
    std::array<ReadExitSite, 3U> exits{};
    std::size_t exit_count = 0U;
    exits[exit_count++] = ReadExitSite{
        .label = *done_label,
        .cursor = read_registers_->cursor,
        .index_cursor = read_registers_->index_cursor,
    };
    exits[exit_count++] = ReadExitSite{
        .label = *index_missing,
        .index_cursor = read_registers_->index_cursor,
    };
    if (closed_completion.has_value()) {
      exits[exit_count++] = ReadExitSite{
          .label = closed_completion,
          .is_prelimit_closed = true,
      };
    }
    return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                             limit_already_initialized);
  }

  auto index_exhausted = CreateLabel();
  if (!index_exhausted.has_value()) {
    return std::unexpected(index_exhausted.error());
  }
  auto index_missing = eager_table_open ? index_exhausted : CreateLabel();
  if (!index_missing.has_value()) {
    return std::unexpected(index_missing.error());
  }
  const Label seek_miss_target =
      in_scan.has_value() ? in_scan->advance_unpositioned : *index_missing;
  if (null_scan.has_value()) {
    if (auto started =
            EmitIndexNullScanStart(index, *null_scan, index_cursor,
                                   AssumeValue(read_registers_->index_key_first), start_key_count);
        !started.has_value()) {
      return started;
    }
  } else if (has_start_key) {
    auto sought = ConvertProgramResult(
        EmitIndexTraversalSeek(AssumeValue(builder_), index, traversal, index_cursor,
                               AssumeValue(read_registers_->index_key_first), start_key_count,
                               seek_miss_target),
        "unable to emit noncovering index seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        reverse ? AssumeValue(builder_).EmitLast(index_cursor, seek_miss_target)
                : AssumeValue(builder_).EmitRewind(index_cursor, seek_miss_target);
    auto rewound = ConvertProgramResult(positioned, "unable to emit noncovering index positioning");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }

  std::uint32_t end_key_count = 0;
  if (index.like_blob_fallback) {
    end_key_count = start_key_count;
  } else if (has_end_key) {
    if (auto keys = EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::end, seek_miss_target,
                                            index_cursor);
        !keys.has_value()) {
      return keys;
    }
    auto key = EmitIndexKeyBlock(index, traversal.end, IndexKeyPhase::end);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    end_key_count = *key;
  }

  std::optional<Label> first_end;
  std::optional<Label> positioned_completion;
  if (has_end_key && !eager_table_open) {
    auto first = CreateLabel();
    if (!first.has_value()) {
      return std::unexpected(first.error());
    }
    first_end = *first;
  }
  if (AppliesLimitToSourceRows()) {
    auto positioned = CreateLabel();
    if (!positioned.has_value()) {
      return std::unexpected(positioned.error());
    }
    positioned_completion = *positioned;
  }

  auto subsequent_candidate = CreateLabel();
  auto process_candidate = CreateLabel();
  auto advance = CreateLabel();
  if (!subsequent_candidate.has_value()) {
    return std::unexpected(subsequent_candidate.error());
  }
  if (!process_candidate.has_value()) {
    return std::unexpected(process_candidate.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }

  if (eager_table_open) {
    if (auto jumped = EmitJump(*subsequent_candidate); !jumped.has_value()) {
      return jumped;
    }
  } else {
    if (has_end_key) {
      auto checked = ConvertProgramResult(
          EmitIndexTraversalEndCheck(AssumeValue(builder_), index, traversal, index_cursor,
                                     AssumeValue(read_registers_->index_key_first), end_key_count,
                                     AssumeValue(first_end)),
          "unable to emit first noncovering index end check");
      if (!checked.has_value()) {
        return std::unexpected(checked.error());
      }
    }
    if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), index_cursor, table_cursor,
                                           AssumeValue(read_registers_->index_rowid_register), true,
                                           read_registers_->index_lookup_pk_count);
        !sought.has_value()) {
      return sought;
    }
    if (auto jumped = EmitJump(*process_candidate); !jumped.has_value()) {
      return jumped;
    }
  }

  if (auto bound = BindLabel(*subsequent_candidate); !bound.has_value()) {
    return bound;
  }
  if (null_scan.has_value()) {
    if (auto checked =
            EmitIndexNullScanEndCheck(index, *null_scan, index_cursor,
                                      AssumeValue(read_registers_->index_key_first), end_key_count);
        !checked.has_value()) {
      return checked;
    }
  } else if (has_end_key) {
    const Label end_target = in_scan.has_value() ? in_scan->advance_positioned : *index_exhausted;
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(AssumeValue(builder_), index, traversal, index_cursor,
                                   AssumeValue(read_registers_->index_key_first), end_key_count,
                                   end_target),
        "unable to emit noncovering index end check");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
  }
  if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), index_cursor, table_cursor,
                                         AssumeValue(read_registers_->index_rowid_register), false,
                                         read_registers_->index_lookup_pk_count);
      !sought.has_value()) {
    return sought;
  }

  if (auto bound = BindLabel(*process_candidate); !bound.has_value()) {
    return bound;
  }
  if (auto filters = EmitFilters(*advance); !filters.has_value()) {
    return filters;
  }
  if (auto offset = EmitOffset(*advance); !offset.has_value()) {
    return offset;
  }
  if (auto projection = EmitProjection(*advance); !projection.has_value()) {
    return projection;
  }
  if (AppliesLimitToSourceRows()) {
    if (!positioned_completion.has_value()) {
      return std::unexpected(InternalFailure("noncovering index LIMIT has no completion label"));
    }
    if (auto countdown = EmitLimitCountdown(
            {.continue_target = *advance, .exhausted_target = *positioned_completion});
        !countdown.has_value()) {
      return countdown;
    }
  }

  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  if (eager_table_open) {
    if (auto cleared = Append(NullRowInstruction{.cursor = table_cursor, .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
  }
  const ProgramResult<InstructionAddress> advanced =
      reverse ? AssumeValue(builder_).EmitPrevious(index_cursor, *subsequent_candidate)
              : AssumeValue(builder_).EmitNext(index_cursor, *subsequent_candidate);
  auto next = ConvertProgramResult(advanced, "unable to emit noncovering index advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  if (in_scan.has_value()) {
    if (auto jumped = EmitJump(in_scan->advance_unpositioned); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(in_scan->advance_positioned); !bound.has_value()) {
      return bound;
    }
    if (auto cleared = Append(NullRowInstruction{.cursor = index_cursor, .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
    if (auto bound = BindLabel(in_scan->advance_unpositioned); !bound.has_value()) {
      return bound;
    }
    auto next_in = ConvertProgramResult(
        AssumeValue(builder_).EmitNextRelation(in_scan->relation, in_scan->loop),
        "unable to advance noncovering index IN relation");
    if (!next_in.has_value()) {
      return std::unexpected(next_in.error());
    }
  }
  if (null_scan.has_value()) {
    if (auto completed =
            EmitIndexNullScanCompletion(*null_scan, index_cursor, table_cursor, *index_exhausted);
        !completed.has_value()) {
      return completed;
    }
  }
  std::array<ReadExitSite, 6U> exits{};
  std::size_t exit_count = 0U;
  exits[exit_count++] = ReadExitSite{
      .label = *index_exhausted,
      .cursor = read_registers_->cursor,
      .index_cursor = read_registers_->index_cursor,
      .close_relation = in_scan.has_value() ? std::optional{in_scan->relation} : std::nullopt,
  };
  if (first_end.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = first_end,
        .index_cursor = read_registers_->index_cursor,
    };
  }
  if (positioned_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = positioned_completion,
        .cursor = read_registers_->cursor,
        .index_cursor = read_registers_->index_cursor,
        .close_relation = in_scan.has_value() ? std::optional{in_scan->relation} : std::nullopt,
    };
  }
  if (!eager_table_open) {
    exits[exit_count++] = ReadExitSite{
        .label = *index_missing,
        .index_cursor = read_registers_->index_cursor,
    };
  }
  if (in_scan.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = in_scan->empty_completion,
        .close_relation = in_scan->relation,
    };
  }
  if (closed_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = closed_completion,
        .is_prelimit_closed = true,
    };
  }
  return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                           limit_already_initialized);
}

LoweringResult<void> PlanLowerer::EmitVirtualTableFilter(CursorId cursor,
                                                         const PhysicalVirtualTablePlan& plan,
                                                         Label empty_target) {
  std::optional<SymbolId> idx_sym;
  if (!plan.idx_str.empty()) {
    auto sym = SymbolForName(plan.idx_str);
    if (!sym.has_value()) {
      return std::unexpected(sym.error());
    }
    idx_sym = *sym;
  }
  if (plan.filter_arguments.size() > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(
        InternalFailure("virtual table filter argument count exceeds 16-bit limit"));
  }
  RegisterId first_arg{0};
  const auto arg_count = static_cast<std::uint16_t>(plan.filter_arguments.size());
  if (arg_count > 0U) {
    auto regs = AllocateExpressionRegisters(arg_count);
    if (!regs.has_value()) {
      return std::unexpected(regs.error());
    }
    first_arg = *regs;
    for (std::size_t i = 0U; i < plan.filter_arguments.size(); ++i) {
      const RegisterId dst{first_arg.value() + static_cast<std::uint32_t>(i)};
      if (auto emitted = EmitExpression(plan.filter_arguments[i], dst); !emitted.has_value()) {
        return emitted;
      }
    }
  }
  auto filtered =
      ConvertProgramResult(AssumeValue(builder_).EmitFilterVirtualCursor(
                               cursor, plan.idx_num, idx_sym, first_arg, arg_count, empty_target),
                           "unable to emit virtual table filter");
  if (!filtered.has_value()) {
    return std::unexpected(filtered.error());
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitTableScan() {
  if (!read_registers_->cursor.has_value()) {
    return std::unexpected(InternalFailure("table scan has no cursor"));
  }
  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  const bool limit_already_initialized = read_registers_->limit_initialized;
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }

  auto empty = CreateLabel();
  auto row_loop = CreateLabel();
  auto advance = CreateLabel();
  if (!empty.has_value()) {
    return std::unexpected(empty.error());
  }
  if (!row_loop.has_value()) {
    return std::unexpected(row_loop.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  if (table_scan_->source_kind == BoundSourceKind::VirtualTable) {
    if (!table_scan_->virtual_table.has_value()) {
      return std::unexpected(InternalFailure("virtual table scan missing BestIndex plan"));
    }
    if (auto filtered = EmitVirtualTableFilter(AssumeValue(read_registers_->cursor),
                                               *table_scan_->virtual_table, AssumeValue(empty));
        !filtered.has_value()) {
      return filtered;
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        table_scan_->direction == PhysicalScanDirection::Forward
            ? AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor),
                                               AssumeValue(empty))
            : AssumeValue(builder_).EmitLast(AssumeValue(read_registers_->cursor),
                                             AssumeValue(empty));
    auto rewound = ConvertProgramResult(positioned, "unable to emit table positioning");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }
  if (auto bound = BindLabel(*row_loop); !bound.has_value()) {
    return bound;
  }
  if (auto filters = EmitFilters(*advance); !filters.has_value()) {
    return filters;
  }
  if (auto offset = EmitOffset(*advance); !offset.has_value()) {
    return offset;
  }
  if (auto projection = EmitProjection(*advance); !projection.has_value()) {
    return projection;
  }

  std::optional<Label> positioned_completion;
  if (AppliesLimitToSourceRows()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    positioned_completion = *label;
    if (auto countdown = EmitLimitCountdown(
            {.continue_target = *advance, .exhausted_target = *positioned_completion});
        !countdown.has_value()) {
      return countdown;
    }
  }

  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  const ProgramResult<InstructionAddress> advanced =
      (table_scan_->source_kind == BoundSourceKind::VirtualTable ||
       table_scan_->direction == PhysicalScanDirection::Forward)
          ? AssumeValue(builder_).EmitNext(AssumeValue(read_registers_->cursor),
                                           AssumeValue(row_loop))
          : AssumeValue(builder_).EmitPrevious(AssumeValue(read_registers_->cursor),
                                               AssumeValue(row_loop));
  auto next = ConvertProgramResult(advanced, "unable to emit table advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  std::array<ReadExitSite, 3U> exits{};
  std::size_t exit_count = 0U;
  exits[exit_count++] = ReadExitSite{
      .label = *empty,
      .cursor = read_registers_->cursor,
  };
  if (positioned_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = positioned_completion,
        .cursor = read_registers_->cursor,
    };
  }
  if (closed_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = closed_completion,
        .is_prelimit_closed = true,
    };
  }
  return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                           limit_already_initialized);
}

LoweringResult<RegisterId> PlanLowerer::EmitRowIdLookupKey(BoundExpressionId expression) {
  return EmitExpressionAtHome(expression);
}

LoweringResult<void> PlanLowerer::EmitRowIdLookup(const PhysicalRowIdLookupNode& lookup) {
  if (!read_registers_->cursor.has_value()) {
    return std::unexpected(InternalFailure("rowid lookup has no cursor"));
  }
  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  const bool limit_already_initialized = read_registers_->limit_initialized;
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }

  if (lookup.in_source.has_value()) {
    if (!read_registers_->in_relation.has_value() ||
        !read_registers_->in_key_register.has_value()) {
      return std::unexpected(InternalFailure("rowid IN lookup resources are incomplete"));
    }
    auto in_empty = CreateLabel();
    auto in_loop = CreateLabel();
    auto in_adv_pos = CreateLabel();
    auto in_adv_unpos = CreateLabel();
    if (!in_empty.has_value() || !in_loop.has_value() || !in_adv_pos.has_value() ||
        !in_adv_unpos.has_value()) {
      return std::unexpected(InternalFailure("unable to create rowid IN lookup labels"));
    }
    std::optional<Label> positioned_completion;
    if (AppliesLimitToSourceRows()) {
      auto lbl = CreateLabel();
      if (!lbl.has_value()) {
        return std::unexpected(lbl.error());
      }
      positioned_completion = *lbl;
    }
    if (auto populated = EmitPopulateInKeyRelation(*read_registers_->in_relation,
                                                   *read_registers_->in_key_register,
                                                   *lookup.in_source, true, false);
        !populated.has_value()) {
      return populated;
    }
    auto rewound = ConvertProgramResult(
        AssumeValue(builder_).EmitRewindRelation(*read_registers_->in_relation, *in_empty),
        "unable to rewind rowid IN relation");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
    if (auto opened =
            Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
        !opened.has_value()) {
      return opened;
    }
    if (auto bound = BindLabel(*in_loop); !bound.has_value()) {
      return bound;
    }
    if (auto read_key = Append(ReadRelationFieldInstruction{
            .relation = *read_registers_->in_relation,
            .field = 0,
            .output = *read_registers_->in_key_register,
        });
        !read_key.has_value()) {
      return read_key;
    }
    if (auto skipped =
            EmitJumpIf(*read_registers_->in_key_register, JumpCondition::IfNull, *in_adv_unpos);
        !skipped.has_value()) {
      return skipped;
    }
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor),
                                            *read_registers_->in_key_register, *in_adv_unpos),
        "unable to emit rowid IN seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
    if (auto filters = EmitFilters(*in_adv_pos); !filters.has_value()) {
      return filters;
    }
    if (auto offset = EmitOffset(*in_adv_pos); !offset.has_value()) {
      return offset;
    }
    if (auto projection = EmitProjection(*in_adv_pos); !projection.has_value()) {
      return projection;
    }
    if (AppliesLimitToSourceRows()) {
      if (auto countdown =
              EmitLimitCountdown({.continue_target = *in_adv_pos,
                                  .exhausted_target = AssumeValue(positioned_completion)});
          !countdown.has_value()) {
        return countdown;
      }
    }
    if (auto bound = BindLabel(*in_adv_pos); !bound.has_value()) {
      return bound;
    }
    if (auto cleared = Append(
            NullRowInstruction{.cursor = AssumeValue(read_registers_->cursor), .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
    if (auto bound = BindLabel(*in_adv_unpos); !bound.has_value()) {
      return bound;
    }
    auto next_in = ConvertProgramResult(
        AssumeValue(builder_).EmitNextRelation(*read_registers_->in_relation, *in_loop),
        "unable to advance rowid IN relation");
    if (!next_in.has_value()) {
      return std::unexpected(next_in.error());
    }
    std::array<ReadExitSite, 4U> exits{};
    std::size_t exit_count = 0U;
    exits[exit_count++] = ReadExitSite{
        .cursor = read_registers_->cursor,
        .close_relation = read_registers_->in_relation,
    };
    if (positioned_completion.has_value()) {
      exits[exit_count++] = ReadExitSite{
          .label = positioned_completion,
          .cursor = read_registers_->cursor,
          .close_relation = read_registers_->in_relation,
      };
    }
    exits[exit_count++] = ReadExitSite{
        .label = *in_empty,
        .close_relation = read_registers_->in_relation,
    };
    if (closed_completion.has_value()) {
      exits[exit_count++] = ReadExitSite{
          .label = closed_completion,
          .is_prelimit_closed = true,
      };
    }
    return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                             limit_already_initialized);
  }

  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }

  auto key = EmitRowIdLookupKey(lookup.key);
  if (!key.has_value()) {
    return std::unexpected(key.error());
  }
  auto missing = CreateLabel();
  if (!missing.has_value()) {
    return std::unexpected(missing.error());
  }
  if (auto sought = ConvertProgramStatus(
          AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor), *key,
                                              AssumeValue(missing)),
          "unable to emit rowid seek");
      !sought.has_value()) {
    return sought;
  }
  if (filter_ == nullptr && !HasLimit() && !HasOrdering() && !grouped_aggregate_query_ &&
      !closed_completion.has_value() &&
      bound_select_->query().destination == BoundQueryDestination::Client) [[likely]] {
    if (auto projection = EmitProjection(*missing); !projection.has_value()) {
      return projection;
    }
    if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
      return halted;
    }
    if (auto bound = BindLabel(*missing); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  auto positioned = CreateLabel();
  if (!positioned.has_value()) {
    return std::unexpected(positioned.error());
  }
  if (filter_ != nullptr) {
    if (auto filters = EmitFilters(*positioned); !filters.has_value()) {
      return filters;
    }
  }
  if (HasLimit()) {
    if (auto offset = EmitOffset(*positioned); !offset.has_value()) {
      return offset;
    }
  }
  if (auto projection = EmitProjection(*positioned); !projection.has_value()) {
    return projection;
  }
  std::array<ReadExitSite, 3U> exits{};
  std::size_t exit_count = 0U;
  exits[exit_count++] = ReadExitSite{
      .label = *positioned,
      .cursor = read_registers_->cursor,
  };
  exits[exit_count++] = ReadExitSite{
      .label = *missing,
      .cursor = read_registers_->cursor,
  };
  if (closed_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = closed_completion,
        .is_prelimit_closed = true,
    };
  }
  return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                           limit_already_initialized);
}

LoweringResult<void> PlanLowerer::EmitRowIdRange(const PhysicalRowIdRangeNode& range) {
  if (!read_registers_->cursor.has_value()) {
    return std::unexpected(InternalFailure("rowid range has no cursor"));
  }
  auto resolved = ResolveRowIdTraversal(range);
  if (!resolved.has_value()) {
    return std::unexpected(resolved.error());
  }
  const lowering_internal::RowIdTraversal& traversal = *resolved;
  if (traversal.end != nullptr && !read_registers_->rowid_range_end.has_value()) {
    return std::unexpected(InternalFailure("rowid range end resources are incomplete"));
  }

  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  const bool limit_already_initialized = read_registers_->limit_initialized;
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }

  auto unpositioned = CreateLabel();
  auto row_loop = CreateLabel();
  auto advance = CreateLabel();
  if (!unpositioned.has_value()) {
    return std::unexpected(unpositioned.error());
  }
  if (!row_loop.has_value()) {
    return std::unexpected(row_loop.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  if (traversal.start != nullptr) {
    auto emitted = EmitExpressionAtHome(traversal.start->key);
    if (!emitted.has_value()) {
      return std::unexpected(emitted.error());
    }
    const RegisterId key = *emitted;
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor), key,
                                            *unpositioned, traversal.start_mode),
        "unable to emit rowid range seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        traversal.reverse
            ? AssumeValue(builder_).EmitLast(AssumeValue(read_registers_->cursor), *unpositioned)
            : AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor), *unpositioned);
    auto rewound = ConvertProgramResult(positioned, "unable to emit rowid range positioning");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }

  std::optional<Label> positioned_end;
  std::optional<RegisterId> end_key;
  if (traversal.end != nullptr) {
    auto emitted = EmitExpressionAtHome(traversal.end->key);
    if (!emitted.has_value()) {
      return std::unexpected(emitted.error());
    }
    const RegisterId key = *emitted;
    end_key = key;
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    positioned_end = *label;
  }
  if (auto bound = BindLabel(*row_loop); !bound.has_value()) {
    return bound;
  }
  if (positioned_end.has_value()) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    const lowering_internal::RowIdRangeEndRegisters& range_end =
        AssumeValue(read_registers_->rowid_range_end);
    if (auto checked = EmitRowIdTraversalEndCheck(
            AssumeValue(builder_), traversal, AssumeValue(read_registers_->cursor),
            AssumeValue(end_key), range_end.rowid, range_end.comparison, *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  if (auto filters = EmitFilters(*advance); !filters.has_value()) {
    return filters;
  }
  if (auto offset = EmitOffset(*advance); !offset.has_value()) {
    return offset;
  }
  if (auto projection = EmitProjection(*advance); !projection.has_value()) {
    return projection;
  }

  std::optional<Label> limit_completion;
  if (AppliesLimitToSourceRows()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    limit_completion = *label;
    if (auto countdown = EmitLimitCountdown(
            {.continue_target = *advance, .exhausted_target = *limit_completion});
        !countdown.has_value()) {
      return countdown;
    }
  }

  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  const ProgramResult<InstructionAddress> advanced =
      traversal.reverse
          ? AssumeValue(builder_).EmitPrevious(AssumeValue(read_registers_->cursor), *row_loop)
          : AssumeValue(builder_).EmitNext(AssumeValue(read_registers_->cursor), *row_loop);
  auto next = ConvertProgramResult(advanced, "unable to emit rowid range advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  std::array<ReadExitSite, 4U> exits{};
  std::size_t exit_count = 0U;
  exits[exit_count++] = ReadExitSite{
      .label = *unpositioned,
      .cursor = read_registers_->cursor,
  };
  if (positioned_end.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = positioned_end,
        .cursor = read_registers_->cursor,
    };
  }
  if (limit_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = limit_completion,
        .cursor = read_registers_->cursor,
    };
  }
  if (closed_completion.has_value()) {
    exits[exit_count++] = ReadExitSite{
        .label = closed_completion,
        .is_prelimit_closed = true,
    };
  }
  return EmitReadExitSites(std::span<const ReadExitSite>{exits.data(), exit_count},
                           limit_already_initialized);
}

}  // namespace modern_sqlite::lowering_detail
