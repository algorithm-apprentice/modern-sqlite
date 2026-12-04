#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<void> PlanLowerer::EmitEmpty() {
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(std::move(completion.error()));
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
    return std::unexpected(std::move(completion.error()));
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
    return std::unexpected(std::move(emitted.error()));
  }
  const RegisterId home = *emitted;
  if (reject_null) {
    if (!null_target.has_value()) {
      return std::unexpected(InternalFailure("NULL-rejecting index key has no completion label"));
    }
    if (positioned_cursor.has_value()) {
      auto accepted = CreateLabel();
      if (!accepted.has_value()) {
        return std::unexpected(std::move(accepted.error()));
      }
      if (auto jumped = EmitJumpIf(home, JumpCondition::kIfNotNull, *accepted);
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
    return EmitJumpIf(home, JumpCondition::kIfNull, *null_target);
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitIndexEqualityExpressions(
    std::span<const PhysicalIndexEquality> equalities, std::optional<Label> null_target) {
  for (const auto& equality : equalities) {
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
                           read_registers_->index_key_capacity, phase);
}

LoweringResult<std::uint32_t> PlanLowerer::EmitIndexKeyBlock(const PhysicalIndexScanNode& index,
                                                             IndexTraversalBound range_bound,
                                                             RegisterId first,
                                                             std::uint32_t capacity,
                                                             IndexKeyPhase phase) {
  return EmitIndexKeyBlock(index.equalities, index.range.has_value() ? &*index.range : nullptr,
                           range_bound, first, capacity, phase);
}

LoweringResult<std::uint32_t> PlanLowerer::EmitIndexKeyBlock(
    std::span<const PhysicalIndexEquality> equalities, const PhysicalIndexRange* range,
    IndexTraversalBound range_bound, RegisterId first, std::uint32_t capacity,
    IndexKeyPhase phase) {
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
      return std::unexpected(std::move(home.error()));
    }
    if (auto copied = Append(CopyInstruction{
            .input = *home,
            .output = destination,
        });
        !copied.has_value()) {
      return copied;
    }
    const TypeAffinity key_affinity =
        affinity == TypeAffinity::kReal ? TypeAffinity::kNumeric : affinity;
    return Append(ApplyAffinityInstruction{
        .input = destination,
        .affinity = key_affinity,
        .output = destination,
    });
  };
  if (phase == IndexKeyPhase::start) {
    for (const PhysicalIndexEquality& equality : equalities) {
      if (auto copied = copy_term(equality.key, equality.probe_affinity); !copied.has_value()) {
        return std::unexpected(std::move(copied.error()));
      }
    }
  }
  if (range_bound.expression != nullptr) {
    if (auto copied =
            copy_term(range_bound.expression->key, range_bound.expression->probe_affinity);
        !copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
  } else if (range_bound.implicit_null) {
    auto null = EnsureNullConstant();
    if (!null.has_value()) {
      return std::unexpected(std::move(null.error()));
    }
    const RegisterId destination{first.value() + static_cast<std::uint32_t>(offset)};
    if (auto loaded = Append(LoadConstantInstruction{.constant = *null, .output = destination});
        !loaded.has_value()) {
      return std::unexpected(std::move(loaded.error()));
    }
  }
  return static_cast<std::uint32_t>(count);
}

LoweringResult<PlanLowerer::IndexNullScan> PlanLowerer::CreateIndexNullScan(
    const IndexTraversal& traversal, std::optional<RegisterId> pass) {
  if (!pass.has_value()) {
    return std::unexpected(InternalFailure("two-pass index ordering has no pass register"));
  }
  auto second = CreateLabel();
  auto exhausted = CreateLabel();
  auto zero = EnsureZeroConstant();
  if (!second.has_value()) {
    return std::unexpected(std::move(second.error()));
  }
  if (!exhausted.has_value()) {
    return std::unexpected(std::move(exhausted.error()));
  }
  if (!zero.has_value()) {
    return std::unexpected(std::move(zero.error()));
  }
  if (auto initialized = Append(LoadConstantInstruction{.constant = *zero, .output = *pass});
      !initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  return IndexNullScan{
      .pass = *pass,
      .second_pass = *second,
      .exhausted = *exhausted,
      .nulls_first = traversal.nulls_first,
  };
}

LoweringResult<void> PlanLowerer::EmitIndexNullScanStart(const PhysicalIndexScanNode& index,
                                                         const IndexNullScan& scan, CursorId cursor,
                                                         RegisterId first, std::uint32_t count) {
  if (count == 0U) {
    return std::unexpected(InternalFailure("two-pass index ordering has no NULL key"));
  }
  auto positioned = CreateLabel();
  auto one = EnsureOneConstant();
  auto zero = EnsureZeroConstant();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  if (!one.has_value()) {
    return std::unexpected(std::move(one.error()));
  }
  if (!zero.has_value()) {
    return std::unexpected(std::move(zero.error()));
  }
  if (auto initialized = Append(LoadConstantInstruction{.constant = *one, .output = scan.pass});
      !initialized.has_value()) {
    return initialized;
  }
  auto sought = ConvertProgramResult(
      AssumeValue(builder_).EmitSeekIndex(
          cursor, first, count, scan.exhausted,
          lowering_internal::ResolveIndexSeekMode(index.direction, scan.nulls_first)),
      "unable to position the first NULL-order partition");
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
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
                 : (index.direction == PhysicalScanDirection::kReverse
                        ? AssumeValue(builder_).EmitLast(cursor, scan.exhausted)
                        : AssumeValue(builder_).EmitRewind(cursor, scan.exhausted));
  auto restarted =
      ConvertProgramResult(second, "unable to position the second NULL-order partition");
  if (!restarted.has_value()) {
    return std::unexpected(std::move(restarted.error()));
  }
  return BindLabel(*positioned);
}

LoweringResult<void> PlanLowerer::EmitIndexNullScanEndCheck(const PhysicalIndexScanNode& index,
                                                            const IndexNullScan& scan,
                                                            CursorId cursor, RegisterId first,
                                                            std::uint32_t count) {
  if (count == 0U) {
    return std::unexpected(InternalFailure("two-pass index ordering has no NULL end key"));
  }
  auto second = CreateLabel();
  auto accepted = CreateLabel();
  if (!second.has_value()) {
    return std::unexpected(std::move(second.error()));
  }
  if (!accepted.has_value()) {
    return std::unexpected(std::move(accepted.error()));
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
      return std::unexpected(std::move(checked.error()));
    }
    return {};
  };
  if (auto selected = EmitJumpIf(scan.pass, JumpCondition::kIfFalse, *second);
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
  if (auto finished = EmitJumpIf(scan.pass, JumpCondition::kIfFalse, completion);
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
    return std::unexpected(std::move(resolved_traversal.error()));
  }
  const IndexTraversal& traversal = *resolved_traversal;
  const bool reverse = index.direction == PhysicalScanDirection::kReverse;
  const bool has_start_key = traversal.has_start_key;
  const bool has_end_key = traversal.has_end_key;
  const bool rejects_null = std::ranges::any_of(index.equalities,
                                                [](const PhysicalIndexEquality& equality) {
                                                  return equality.reject_null;
                                                }) ||
                            traversal.start.expression != nullptr;

  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion() || rejects_null) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    closed_completion = *label;
  }
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  std::optional<IndexNullScan> null_scan;
  if (index.two_pass_null_order) {
    auto created = CreateIndexNullScan(traversal, read_registers_->index_null_pass);
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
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

  std::uint32_t start_key_count = 0;
  if (has_start_key) {
    auto key = EmitIndexKeyBlock(index, traversal.start);
    if (!key.has_value()) {
      return std::unexpected(std::move(key.error()));
    }
    start_key_count = *key;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }

  auto unpositioned_completion = CreateLabel();
  auto row_loop = CreateLabel();
  auto advance = CreateLabel();
  if (!unpositioned_completion.has_value()) {
    return std::unexpected(std::move(unpositioned_completion.error()));
  }
  if (!row_loop.has_value()) {
    return std::unexpected(std::move(row_loop.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  if (null_scan.has_value()) {
    if (auto started =
            EmitIndexNullScanStart(index, *null_scan, AssumeValue(read_registers_->cursor),
                                   AssumeValue(read_registers_->index_key_first), start_key_count);
        !started.has_value()) {
      return started;
    }
  } else if (has_start_key) {
    auto sought =
        ConvertProgramResult(EmitIndexTraversalSeek(AssumeValue(builder_), index, traversal,
                                                    AssumeValue(read_registers_->cursor),
                                                    AssumeValue(read_registers_->index_key_first),
                                                    start_key_count, *unpositioned_completion),
                             "unable to emit covering index seek");
    if (!sought.has_value()) {
      return std::unexpected(std::move(sought.error()));
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        reverse ? AssumeValue(builder_).EmitLast(AssumeValue(read_registers_->cursor),
                                                 *unpositioned_completion)
                : AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor),
                                                   *unpositioned_completion);
    auto rewound = ConvertProgramResult(positioned, "unable to emit covering index positioning");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
  }

  std::uint32_t end_key_count = 0;
  if (has_end_key) {
    if (auto keys = EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::end,
                                            *unpositioned_completion, read_registers_->cursor);
        !keys.has_value()) {
      return keys;
    }
    auto key = EmitIndexKeyBlock(index, traversal.end, IndexKeyPhase::end);
    if (!key.has_value()) {
      return std::unexpected(std::move(key.error()));
    }
    end_key_count = *key;
  }

  std::optional<Label> positioned_completion;
  if (AppliesLimitToSourceRows()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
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
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(
            AssumeValue(builder_), index, traversal, AssumeValue(read_registers_->cursor),
            AssumeValue(read_registers_->index_key_first), end_key_count, *unpositioned_completion),
        "unable to emit covering index end check");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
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
    if (!positioned_completion.has_value() ||
        !read_registers_->negative_limit_register.has_value() ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value()) {
      return std::unexpected(InternalFailure("covering index LIMIT has no loop registers"));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::kIfTrue, *advance);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                                 JumpCondition::kIfFalse, *positioned_completion);
        !jumped.has_value()) {
      return jumped;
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
    return std::unexpected(std::move(next.error()));
  }
  if (null_scan.has_value()) {
    if (auto completed =
            EmitIndexNullScanCompletion(*null_scan, AssumeValue(read_registers_->cursor),
                                        std::nullopt, *unpositioned_completion);
        !completed.has_value()) {
      return completed;
    }
  }
  if (auto bound = BindLabel(*unpositioned_completion); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
    return completed;
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
      return completed;
    }
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(); !completed.has_value()) {
      return completed;
    }
  }
  return {};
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
    return std::unexpected(std::move(resolved_traversal.error()));
  }
  const IndexTraversal& traversal = *resolved_traversal;
  const bool reverse = index.direction == PhysicalScanDirection::kReverse;
  const bool has_start_key = traversal.has_start_key;
  const bool has_end_key = traversal.has_end_key;
  const bool rejects_null = std::ranges::any_of(index.equalities,
                                                [](const PhysicalIndexEquality& equality) {
                                                  return equality.reject_null;
                                                }) ||
                            traversal.start.expression != nullptr;

  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion() || rejects_null) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    closed_completion = *label;
  }
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  std::optional<IndexNullScan> null_scan;
  if (index.two_pass_null_order) {
    auto created = CreateIndexNullScan(traversal, read_registers_->index_null_pass);
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    null_scan = *created;
  }
  if (auto keys =
          EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::start, closed_completion);
      !keys.has_value()) {
    return keys;
  }

  std::uint32_t start_key_count = 0;
  if (has_start_key) {
    auto key = EmitIndexKeyBlock(index, traversal.start);
    if (!key.has_value()) {
      return std::unexpected(std::move(key.error()));
    }
    start_key_count = *key;
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = index_cursor});
      !opened.has_value()) {
    return opened;
  }
  if (null_scan.has_value()) {
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = table_cursor});
        !opened.has_value()) {
      return opened;
    }
  }

  auto index_exhausted = CreateLabel();
  if (!index_exhausted.has_value()) {
    return std::unexpected(std::move(index_exhausted.error()));
  }
  auto index_missing = null_scan.has_value() ? index_exhausted : CreateLabel();
  if (!index_missing.has_value()) {
    return std::unexpected(std::move(index_missing.error()));
  }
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
                               *index_missing),
        "unable to emit noncovering index seek");
    if (!sought.has_value()) {
      return std::unexpected(std::move(sought.error()));
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        reverse ? AssumeValue(builder_).EmitLast(index_cursor, *index_missing)
                : AssumeValue(builder_).EmitRewind(index_cursor, *index_missing);
    auto rewound = ConvertProgramResult(positioned, "unable to emit noncovering index positioning");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
  }

  std::uint32_t end_key_count = 0;
  if (has_end_key) {
    if (auto keys = EmitIndexKeyExpressions(index, traversal, IndexKeyPhase::end, *index_missing,
                                            index_cursor);
        !keys.has_value()) {
      return keys;
    }
    auto key = EmitIndexKeyBlock(index, traversal.end, IndexKeyPhase::end);
    if (!key.has_value()) {
      return std::unexpected(std::move(key.error()));
    }
    end_key_count = *key;
  }

  std::optional<Label> first_end;
  std::optional<Label> positioned_completion;
  if (has_end_key && !null_scan.has_value()) {
    auto first = CreateLabel();
    if (!first.has_value()) {
      return std::unexpected(std::move(first.error()));
    }
    first_end = *first;
  }
  if (AppliesLimitToSourceRows()) {
    auto positioned = CreateLabel();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    positioned_completion = *positioned;
  }

  auto subsequent_candidate = CreateLabel();
  auto process_candidate = CreateLabel();
  auto advance = CreateLabel();
  if (!subsequent_candidate.has_value()) {
    return std::unexpected(std::move(subsequent_candidate.error()));
  }
  if (!process_candidate.has_value()) {
    return std::unexpected(std::move(process_candidate.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }

  if (null_scan.has_value()) {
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
        return std::unexpected(std::move(checked.error()));
      }
    }
    if (auto sought =
            EmitIndexTableLookup(AssumeValue(builder_), index_cursor, table_cursor,
                                 AssumeValue(read_registers_->index_rowid_register), true);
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
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(AssumeValue(builder_), index, traversal, index_cursor,
                                   AssumeValue(read_registers_->index_key_first), end_key_count,
                                   *index_exhausted),
        "unable to emit noncovering index end check");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
  }
  if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), index_cursor, table_cursor,
                                         AssumeValue(read_registers_->index_rowid_register));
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
    if (!positioned_completion.has_value() ||
        !read_registers_->negative_limit_register.has_value() ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value()) {
      return std::unexpected(InternalFailure("noncovering index LIMIT has no loop registers"));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::kIfTrue, *advance);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                                 JumpCondition::kIfFalse, AssumeValue(positioned_completion));
        !jumped.has_value()) {
      return jumped;
    }
  }

  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  if (null_scan.has_value()) {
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
    return std::unexpected(std::move(next.error()));
  }
  if (null_scan.has_value()) {
    if (auto completed =
            EmitIndexNullScanCompletion(*null_scan, index_cursor, table_cursor, *index_exhausted);
        !completed.has_value()) {
      return completed;
    }
  }
  if (auto bound = BindLabel(*index_exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(read_registers_->cursor, read_registers_->index_cursor);
      !completed.has_value()) {
    return completed;
  }
  if (first_end.has_value()) {
    if (auto bound = BindLabel(*first_end); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(std::nullopt, read_registers_->index_cursor);
        !completed.has_value()) {
      return completed;
    }
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(read_registers_->cursor, read_registers_->index_cursor);
        !completed.has_value()) {
      return completed;
    }
  }
  if (!null_scan.has_value()) {
    if (auto bound = BindLabel(*index_missing); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(std::nullopt, read_registers_->index_cursor);
        !completed.has_value()) {
      return completed;
    }
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(); !completed.has_value()) {
      return completed;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitVirtualTableFilter(CursorId cursor,
                                                         const PhysicalVirtualTablePlan& plan,
                                                         Label empty_target) {
  std::optional<SymbolId> idx_sym;
  if (!plan.idx_str.empty()) {
    auto sym = SymbolForName(plan.idx_str);
    if (!sym.has_value()) {
      return std::unexpected(std::move(sym.error()));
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
      return std::unexpected(std::move(regs.error()));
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
    return std::unexpected(std::move(filtered.error()));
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
      return std::unexpected(std::move(label.error()));
    }
    closed_completion = *label;
  }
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
    return std::unexpected(std::move(empty.error()));
  }
  if (!row_loop.has_value()) {
    return std::unexpected(std::move(row_loop.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  if (table_scan_->source_kind == BoundSourceKind::kVirtualTable) {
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
        table_scan_->direction == PhysicalScanDirection::kForward
            ? AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor),
                                               AssumeValue(empty))
            : AssumeValue(builder_).EmitLast(AssumeValue(read_registers_->cursor),
                                             AssumeValue(empty));
    auto rewound = ConvertProgramResult(positioned, "unable to emit table positioning");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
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
      return std::unexpected(std::move(label.error()));
    }
    positioned_completion = *label;
    if (!read_registers_->negative_limit_register.has_value() ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value()) {
      return std::unexpected(InternalFailure("table LIMIT has no loop registers"));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::kIfTrue, *advance);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                                 JumpCondition::kIfFalse, AssumeValue(positioned_completion));
        !jumped.has_value()) {
      return jumped;
    }
  }

  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  const ProgramResult<InstructionAddress> advanced =
      (table_scan_->source_kind == BoundSourceKind::kVirtualTable ||
       table_scan_->direction == PhysicalScanDirection::kForward)
          ? AssumeValue(builder_).EmitNext(AssumeValue(read_registers_->cursor),
                                           AssumeValue(row_loop))
          : AssumeValue(builder_).EmitPrevious(AssumeValue(read_registers_->cursor),
                                               AssumeValue(row_loop));
  auto next = ConvertProgramResult(advanced, "unable to emit table advance");
  if (!next.has_value()) {
    return std::unexpected(std::move(next.error()));
  }
  if (auto bound = BindLabel(*empty); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
    return completed;
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
      return completed;
    }
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(); !completed.has_value()) {
      return completed;
    }
  }
  return {};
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
      return std::unexpected(std::move(label.error()));
    }
    closed_completion = *label;
  }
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

  auto key = EmitRowIdLookupKey(lookup.key);
  if (!key.has_value()) {
    return std::unexpected(std::move(key.error()));
  }
  auto missing = CreateLabel();
  auto positioned = CreateLabel();
  if (!missing.has_value()) {
    return std::unexpected(std::move(missing.error()));
  }
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto sought =
      ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor),
                                                               *key, AssumeValue(missing)),
                           "unable to emit rowid seek");
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  if (auto filters = EmitFilters(*positioned); !filters.has_value()) {
    return filters;
  }
  if (auto offset = EmitOffset(*positioned); !offset.has_value()) {
    return offset;
  }
  if (auto projection = EmitProjection(*positioned); !projection.has_value()) {
    return projection;
  }
  if (auto bound = BindLabel(*positioned); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
    return completed;
  }
  if (auto bound = BindLabel(*missing); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
    return completed;
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(); !completed.has_value()) {
      return completed;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitRowIdRange(const PhysicalRowIdRangeNode& range) {
  if (!read_registers_->cursor.has_value()) {
    return std::unexpected(InternalFailure("rowid range has no cursor"));
  }
  auto resolved = lowering_internal::ResolveRowIdTraversal(range);
  if (!resolved.has_value()) {
    return std::unexpected(std::move(resolved.error()));
  }
  const lowering_internal::RowIdTraversal& traversal = *resolved;
  if (traversal.end != nullptr && (!read_registers_->rowid_range_rowid_register.has_value() ||
                                   !read_registers_->rowid_range_comparison_register.has_value())) {
    return std::unexpected(InternalFailure("rowid range end resources are incomplete"));
  }

  std::optional<Label> closed_completion;
  if (NeedsPreopenCompletion()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    closed_completion = *label;
  }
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
    return std::unexpected(std::move(unpositioned.error()));
  }
  if (!row_loop.has_value()) {
    return std::unexpected(std::move(row_loop.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  if (traversal.start != nullptr) {
    auto emitted = EmitExpressionAtHome(traversal.start->key);
    if (!emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
    const RegisterId key = *emitted;
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor), key,
                                            *unpositioned, traversal.start_mode),
        "unable to emit rowid range seek");
    if (!sought.has_value()) {
      return std::unexpected(std::move(sought.error()));
    }
  } else {
    const ProgramResult<InstructionAddress> positioned =
        traversal.reverse
            ? AssumeValue(builder_).EmitLast(AssumeValue(read_registers_->cursor), *unpositioned)
            : AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor), *unpositioned);
    auto rewound = ConvertProgramResult(positioned, "unable to emit rowid range positioning");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
  }

  std::optional<Label> positioned_end;
  std::optional<RegisterId> end_key;
  if (traversal.end != nullptr) {
    auto emitted = EmitExpressionAtHome(traversal.end->key);
    if (!emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
    const RegisterId key = *emitted;
    end_key = key;
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    positioned_end = *label;
  }
  if (auto bound = BindLabel(*row_loop); !bound.has_value()) {
    return bound;
  }
  if (positioned_end.has_value()) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    if (auto checked = EmitRowIdTraversalEndCheck(
            AssumeValue(builder_), traversal, AssumeValue(read_registers_->cursor),
            AssumeValue(end_key), AssumeValue(read_registers_->rowid_range_rowid_register),
            AssumeValue(read_registers_->rowid_range_comparison_register), *binary,
            *positioned_end);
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
      return std::unexpected(std::move(label.error()));
    }
    limit_completion = *label;
    if (!read_registers_->negative_limit_register.has_value() ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value()) {
      return std::unexpected(InternalFailure("rowid range LIMIT has no loop registers"));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::kIfTrue, *advance);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                                 JumpCondition::kIfFalse, *limit_completion);
        !jumped.has_value()) {
      return jumped;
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
    return std::unexpected(std::move(next.error()));
  }
  if (auto bound = BindLabel(*unpositioned); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
    return completed;
  }
  if (positioned_end.has_value()) {
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
      return completed;
    }
  }
  if (limit_completion.has_value()) {
    if (auto bound = BindLabel(*limit_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(read_registers_->cursor); !completed.has_value()) {
      return completed;
    }
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitReadCompletion(); !completed.has_value()) {
      return completed;
    }
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail
