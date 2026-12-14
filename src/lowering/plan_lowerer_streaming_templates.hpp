#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STREAMING_TEMPLATES_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STREAMING_TEMPLATES_HPP_

// Included at the end of plan_lowerer_internal.hpp after class PlanLowerer is complete.
#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

template <typename RowConsumer>
[[nodiscard]] LoweringResult<void> PlanLowerer::EmitJoinedLoop(
    const StreamingCorePlan& core, std::size_t depth, RowConsumer& consume, bool always_stops,
    std::optional<Label> stopped, std::span<const RightJoinContinuation> replays,
    std::optional<TopNId> ordered_top_n) {
  std::optional<JoinedLoopFrame> opened;
  if (auto emitted = OpenJoinedLoop(core, depth, always_stops, replays, ordered_top_n, opened);
      !emitted.has_value()) {
    return emitted;
  }
  const auto& loop = AssumeValue(opened);
  if (loop.has_inner) {
    if (auto inner = EmitJoinedLoop(core, depth + 1U, consume, always_stops, stopped, replays,
                                    ordered_top_n);
        !inner.has_value()) {
      return inner;
    }
  } else if (auto emitted = consume(JoinedRowTargets{
                 .rejected = loop.advance.value_or(loop.done),
                 .stopped = stopped,
                 .ordered_rejected = loop.ordered_rejected,
             });
             !emitted.has_value()) {
    return emitted;
  }
  return CloseJoinedLoop(core, depth, loop);
}

template <typename RowConsumer>
[[nodiscard]] LoweringResult<void> PlanLowerer::EmitJoinedSourceRows(
    const StreamingCorePlan& core, RowConsumer& consume, bool always_stops,
    std::optional<Label> final_completion, std::optional<RelationId> membership,
    std::optional<TopNId> ordered_top_n) {
  if (core.join == nullptr || core.joined_sources.size() < 2U ||
      core.joined_sources.size() > kMaximumSelectSources) {
    return std::unexpected(InternalFailure("joined core has invalid source shape"));
  }
  std::vector<RightJoinContinuation> replays;
  for (std::size_t depth = 0; depth < core.joined_sources.size(); ++depth) {
    if (!core.joined_sources[depth].right_matches.has_value()) {
      continue;
    }
    auto published = CreateLabel();
    auto candidate = CreateLabel();
    auto done = CreateLabel();
    if (!published.has_value()) {
      return std::unexpected(std::move(published.error()));
    }
    if (!candidate.has_value()) {
      return std::unexpected(std::move(candidate.error()));
    }
    if (!done.has_value()) {
      return std::unexpected(std::move(done.error()));
    }
    std::optional<Label> exhausted;
    if (core.joined_sources[depth].table_cursor.has_value()) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      exhausted = *label;
    }
    replays.push_back(RightJoinContinuation{
        .depth = depth,
        .published = *published,
        .replay_candidate = *candidate,
        .replay_done = *done,
        .replay_exhausted = exhausted,
    });
  }
  SetStreamingCoreContext(core);
  auto after = CreateLabel();
  if (!after.has_value()) {
    return std::unexpected(std::move(after.error()));
  }
  if (auto guards = EmitStreamingGuards(core, *after); !guards.has_value()) {
    return guards;
  }
  for (const PhysicalNode& node : core.source_nodes) {
    const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
    if (join == nullptr) {
      continue;
    }
    for (const PhysicalJoinPredicatePlacement& predicate : join->predicates) {
      if (!predicate.source.has_value()) {
        if (predicate.outer_on) {
          return std::unexpected(InternalFailure("outer ON predicate has no source phase"));
        }
        if (auto emitted = EmitPredicate(predicate.predicate, *after); !emitted.has_value()) {
          return emitted;
        }
      }
    }
  }
  if (membership.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *membership});
        !opened.has_value()) {
      return opened;
    }
  }
  for (const JoinedSourcePlan& source : core.joined_sources) {
    if (!source.cursor.has_value() && !source.hash_join.has_value()) {
      return std::unexpected(InternalFailure("joined source has no cursor descriptor"));
    }
    if (source.index_null_pass.has_value()) {
      auto zero = EnsureZeroConstant();
      if (!zero.has_value()) {
        return std::unexpected(std::move(zero.error()));
      }
      if (auto initialized =
              Append(LoadConstantInstruction{.constant = *zero, .output = *source.index_null_pass});
          !initialized.has_value()) {
        return initialized;
      }
    }
    if (source.access_key_first.has_value() &&
        (source.automatic_relation.has_value() || source.hash_join.has_value() ||
         !replays.empty() ||
         (source.join != nullptr && SourceJoinPreservesLeft(source.join->join)))) {
      const RegisterId first = AssumeValue(source.access_key_first);
      auto null = EnsureNullConstant();
      if (!null.has_value()) {
        return std::unexpected(std::move(null.error()));
      }
      for (std::uint32_t term = 0; term < source.access_key_capacity; ++term) {
        if (auto initialized = Append(LoadConstantInstruction{
                .constant = *null,
                .output = RegisterId{first.value() + term},
            });
            !initialized.has_value()) {
          return initialized;
        }
      }
    }
    if (!replays.empty() && source.matched.has_value()) {
      auto zero = EnsureZeroConstant();
      if (!zero.has_value()) {
        return std::unexpected(std::move(zero.error()));
      }
      if (auto initialized = Append(LoadConstantInstruction{
              .constant = *zero,
              .output = AssumeValue(source.matched),
          });
          !initialized.has_value()) {
        return initialized;
      }
    }
    if (source.automatic_relation.has_value()) {
      if (auto opened =
              Append(OpenRelationInstruction{.relation = AssumeValue(source.automatic_relation)});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.hash_join.has_value()) {
      if (auto opened = Append(OpenHashJoinInstruction{.hash_join = *source.hash_join});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.in_relation.has_value()) {
      if (source.in_key_register.has_value()) {
        auto null = EnsureNullConstant();
        if (!null.has_value()) {
          return std::unexpected(std::move(null.error()));
        }
        if (auto initialized = Append(
                LoadConstantInstruction{.constant = *null, .output = *source.in_key_register});
            !initialized.has_value()) {
          return initialized;
        }
      }
      if (auto opened =
              Append(OpenRelationInstruction{.relation = AssumeValue(source.in_relation)});
          !opened.has_value()) {
        return opened;
      }
    }
    const bool skip_direct_working =
        recursive_working_row_base_.has_value() && source.declaration != nullptr &&
        source.declaration->kind == BoundSourceKind::RecursiveWorkingTable;
    if (source.cursor.has_value() && !skip_direct_working && !IsHoistedReadCursor(*source.cursor)) {
      if (auto opened = Append(OpenReadCursorInstruction{.cursor = *source.cursor});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.table_cursor.has_value() && !IsHoistedReadCursor(*source.table_cursor)) {
      if (auto opened =
              Append(OpenReadCursorInstruction{.cursor = AssumeValue(source.table_cursor)});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.right_matches.has_value()) {
      auto zero = EnsureZeroConstant();
      if (!zero.has_value()) {
        return std::unexpected(std::move(zero.error()));
      }
      if (auto initialized = Append(LoadConstantInstruction{
              .constant = *zero,
              .output = AssumeValue(source.replay_mode),
          });
          !initialized.has_value()) {
        return initialized;
      }
      if (auto opened =
              Append(OpenRelationInstruction{.relation = AssumeValue(source.right_matches)});
          !opened.has_value()) {
        return opened;
      }
    }
  }
  std::optional<Label> stopped;
  if (final_completion.has_value()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    stopped = *label;
  }
  if (auto loop = EmitJoinedLoop(core, 0U, consume, always_stops, stopped, replays, ordered_top_n);
      !loop.has_value()) {
    return loop;
  }
  for (const RightJoinContinuation& replay : replays) {
    if (auto emitted = EmitRightJoinReplay(core, replay); !emitted.has_value()) {
      return emitted;
    }
  }
  if (auto closed = EmitJoinedSourceClose(core, membership); !closed.has_value()) {
    return closed;
  }
  if (stopped.has_value()) {
    if (auto jumped = EmitJump(*after); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*stopped); !bound.has_value()) {
      return bound;
    }
    if (auto closed = EmitJoinedSourceClose(core, membership); !closed.has_value()) {
      return closed;
    }
    if (auto jumped = EmitJump(AssumeValue(final_completion)); !jumped.has_value()) {
      return jumped;
    }
  }
  return BindLabel(*after);
}

template <typename Consume>
[[nodiscard]] LoweringResult<void> PlanLowerer::EmitStreamingCursorRows(
    const StreamingCorePlan& core, Label unpositioned_completion,
    std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
    Consume&& consume) {
  if (!core.cursor.has_value()) {
    return std::unexpected(InternalFailure("streaming cursor access has no cursor"));
  }
  const PhysicalIndexScanNode* index = core.index_scan;
  if (index != nullptr && !core.index_cursor.has_value()) {
    return std::unexpected(InternalFailure("streaming index access has no index cursor"));
  }
  const CursorId cursor = index != nullptr ? AssumeValue(core.index_cursor) : *core.cursor;
  const bool table_lookup = index != nullptr && !index->covering;
  if (core.in_relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *core.in_relation});
        !opened.has_value()) {
      return opened;
    }
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  if (table_lookup) {
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = *core.cursor});
        !opened.has_value()) {
      return opened;
    }
  }
  if (core.rowid_lookup != nullptr) {
    if (core.rowid_lookup->in_source.has_value()) {
      if (!core.in_relation.has_value() || !read_registers_->in_key_register.has_value()) {
        return std::unexpected(
            InternalFailure("streaming rowid IN lookup resources are incomplete"));
      }
      const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
      const bool needs_adv_pos = !consumed_completion.has_value() || may_reject;
      auto in_loop = CreateLabel();
      std::optional<Label> in_adv_pos;
      if (needs_adv_pos) {
        auto lbl = CreateLabel();
        if (!lbl.has_value()) {
          return std::unexpected(std::move(lbl.error()));
        }
        in_adv_pos = *lbl;
      }
      auto in_adv_unpos = CreateLabel();
      if (!in_loop.has_value() || !in_adv_unpos.has_value()) {
        return std::unexpected(InternalFailure("unable to create streaming rowid IN labels"));
      }
      if (auto populated =
              EmitPopulateInKeyRelation(*core.in_relation, *read_registers_->in_key_register,
                                        *core.rowid_lookup->in_source, true, true);
          !populated.has_value()) {
        return populated;
      }
      auto rewound = ConvertProgramResult(
          AssumeValue(builder_).EmitRewindRelation(*core.in_relation, unpositioned_completion),
          "unable to rewind streaming rowid IN relation");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
      if (auto bound = BindLabel(*in_loop); !bound.has_value()) {
        return bound;
      }
      if (auto read_key = Append(ReadRelationFieldInstruction{
              .relation = *core.in_relation,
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
      auto sought =
          ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(
                                   cursor, *read_registers_->in_key_register, *in_adv_unpos),
                               "unable to emit streaming rowid IN seek");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
      const Label rejected =
          in_adv_pos.has_value() ? *in_adv_pos : AssumeValue(consumed_completion);
      if (auto consumed = std::forward<Consume>(consume)(rejected); !consumed.has_value()) {
        return consumed;
      }
      if (consumed_completion.has_value()) {
        if (auto jumped = EmitJump(*consumed_completion); !jumped.has_value()) {
          return jumped;
        }
      }
      if (in_adv_pos.has_value()) {
        if (auto bound = BindLabel(*in_adv_pos); !bound.has_value()) {
          return bound;
        }
        if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
            !cleared.has_value()) {
          return cleared;
        }
      }
      if (auto bound = BindLabel(*in_adv_unpos); !bound.has_value()) {
        return bound;
      }
      auto next_in =
          ConvertProgramResult(AssumeValue(builder_).EmitNextRelation(*core.in_relation, *in_loop),
                               "unable to advance streaming rowid IN relation");
      if (!next_in.has_value()) {
        return std::unexpected(std::move(next_in.error()));
      }
      return EmitJump(unpositioned_completion);
    }
    auto key = EmitRowIdLookupKey(core.rowid_lookup->key);
    if (!key.has_value()) {
      return std::unexpected(std::move(key.error()));
    }
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(cursor, *key, unpositioned_completion),
        "unable to emit streaming rowid seek");
    if (!sought.has_value()) {
      return std::unexpected(std::move(sought.error()));
    }
    const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
    if (!positioned_completion.has_value() && (!consumed_completion.has_value() || may_reject)) {
      return std::unexpected(InternalFailure("streaming rowid seek has no positioned completion"));
    }
    const Label rejected = positioned_completion.has_value() ? *positioned_completion
                                                             : AssumeValue(consumed_completion);
    if (auto consumed = std::forward<Consume>(consume)(rejected); !consumed.has_value()) {
      return consumed;
    }
    const Label completed =
        consumed_completion.has_value() ? *consumed_completion : AssumeValue(positioned_completion);
    return EmitJump(completed);
  }

  auto row = CreateLabel();
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
  std::optional<Label> advance;
  if (!consumed_completion.has_value() || may_reject) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    advance = *label;
  }
  bool reverse = false;
  std::optional<lowering_internal::RowIdTraversal> range_traversal;
  std::optional<IndexTraversal> index_traversal;
  std::optional<IndexNullScan> null_scan;
  struct StreamingInScan {
    RelationId relation;
    RegisterId key_reg;
    Label loop;
    std::optional<Label> adv_pos{};
    Label adv_unpos;
    Label done_reset;
  };
  std::optional<StreamingInScan> in_scan;
  std::uint32_t index_end_key_count = 0;
  std::optional<Label> positioned_end;
  std::optional<RegisterId> end_key;
  if (index != nullptr) {
    auto resolved = ResolveIndexTraversal(*index, *bound_select_->catalog());
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    index_traversal = *resolved;
    reverse = index->direction == PhysicalScanDirection::Reverse;
    const PhysicalInKeySource* in_source = nullptr;
    for (const PhysicalIndexEquality& equality : index->equalities) {
      if (equality.in_source.has_value()) {
        in_source = &*equality.in_source;
        break;
      }
    }
    if (index->two_pass_null_order || index->like_blob_fallback) {
      auto created = CreateIndexNullScan(*index_traversal, read_registers_->index_null_pass,
                                         index->like_blob_fallback);
      if (!created.has_value()) {
        return std::unexpected(std::move(created.error()));
      }
      null_scan = *created;
    }
    if (!index->equalities.empty() || index->range.has_value()) {
      if (auto keys = EmitIndexKeyExpressions(*index, *index_traversal, IndexKeyPhase::start,
                                              unpositioned_completion);
          !keys.has_value()) {
        return keys;
      }
    }
    if (in_source != nullptr) {
      if (null_scan.has_value()) {
        return std::unexpected(InternalFailure(
            "streaming index IN scan cannot combine with two-pass NULL or LIKE fallback scan"));
      }
      if (!core.in_relation.has_value() || !read_registers_->in_key_register.has_value()) {
        return std::unexpected(InternalFailure("streaming index IN scan resources are incomplete"));
      }
      auto loop_lbl = CreateLabel();
      std::optional<Label> adv_pos;
      if (!null_scan.has_value() && index_traversal->has_end_key) {
        auto lbl = CreateLabel();
        if (!lbl.has_value()) {
          return std::unexpected(std::move(lbl.error()));
        }
        adv_pos = *lbl;
      }
      auto adv_unpos = CreateLabel();
      auto done_reset = CreateLabel();
      if (!loop_lbl.has_value() || !adv_unpos.has_value() || !done_reset.has_value()) {
        return std::unexpected(InternalFailure("unable to create streaming index IN labels"));
      }
      in_scan = StreamingInScan{
          .relation = *core.in_relation,
          .key_reg = *read_registers_->in_key_register,
          .loop = *loop_lbl,
          .adv_pos = adv_pos,
          .adv_unpos = *adv_unpos,
          .done_reset = *done_reset,
      };
      if (auto populated = EmitPopulateInKeyRelation(in_scan->relation, in_scan->key_reg,
                                                     *in_source, false, true);
          !populated.has_value()) {
        return populated;
      }
      auto rewound_in = ConvertProgramResult(
          AssumeValue(builder_).EmitRewindRelation(in_scan->relation, in_scan->done_reset),
          "unable to rewind streaming index IN relation");
      if (!rewound_in.has_value()) {
        return std::unexpected(std::move(rewound_in.error()));
      }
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
      if (auto skipped = EmitJumpIf(in_scan->key_reg, JumpCondition::IfNull, in_scan->adv_unpos);
          !skipped.has_value()) {
        return skipped;
      }
    }
    const Label seek_miss_target =
        in_scan.has_value() ? in_scan->adv_unpos : unpositioned_completion;
    std::uint32_t start_key_count = 0;
    if (index_traversal->has_start_key) {
      auto key = EmitIndexKeyBlock(*index, index_traversal->start);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      start_key_count = *key;
      if (null_scan.has_value()) {
        if (auto started = EmitIndexNullScanStart(
                *index, *null_scan, cursor, AssumeValue(read_registers_->index_key_first), *key);
            !started.has_value()) {
          return started;
        }
      } else {
        auto sought = ConvertProgramResult(
            EmitIndexTraversalSeek(AssumeValue(builder_), *index, *index_traversal, cursor,
                                   AssumeValue(read_registers_->index_key_first), *key,
                                   seek_miss_target),
            "unable to emit streaming index seek");
        if (!sought.has_value()) {
          return std::unexpected(std::move(sought.error()));
        }
      }
    } else {
      auto positioned =
          ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, seek_miss_target)
                                       : AssumeValue(builder_).EmitRewind(cursor, seek_miss_target),
                               "unable to emit streaming index positioning");
      if (!positioned.has_value()) {
        return std::unexpected(std::move(positioned.error()));
      }
    }
    if (index->like_blob_fallback) {
      index_end_key_count = start_key_count;
    } else if (index_traversal->has_end_key) {
      if (auto keys = EmitIndexKeyExpressions(*index, *index_traversal, IndexKeyPhase::end,
                                              seek_miss_target, cursor);
          !keys.has_value()) {
        return keys;
      }
      auto key = EmitIndexKeyBlock(*index, index_traversal->end, IndexKeyPhase::end);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      index_end_key_count = *key;
    }
  } else if (core.rowid_range != nullptr) {
    auto resolved = lowering_internal::ResolveRowIdTraversal(*core.rowid_range);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    range_traversal = *resolved;
    if (range_traversal->end != nullptr && !read_registers_->rowid_range_end.has_value()) {
      return std::unexpected(InternalFailure("streaming rowid range end registers are incomplete"));
    }
    reverse = range_traversal->reverse;
    if (range_traversal->start != nullptr) {
      auto key = EmitExpressionAtHome(range_traversal->start->key);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, *key, unpositioned_completion,
                                              range_traversal->start_mode),
          "unable to emit streaming rowid range seek");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
    } else {
      const ProgramResult<InstructionAddress> positioned =
          reverse ? AssumeValue(builder_).EmitLast(cursor, unpositioned_completion)
                  : AssumeValue(builder_).EmitRewind(cursor, unpositioned_completion);
      auto rewound =
          ConvertProgramResult(positioned, "unable to emit streaming rowid range positioning");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
    }
    if (range_traversal->end != nullptr) {
      auto key = EmitExpressionAtHome(range_traversal->end->key);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      end_key = *key;
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      positioned_end = *label;
    }
  } else {
    if (core.table_scan == nullptr) {
      return std::unexpected(InternalFailure("streaming cursor access kind is unsupported"));
    }
    if (core.table_scan->source_kind == BoundSourceKind::VirtualTable) {
      if (!core.table_scan->virtual_table.has_value()) {
        return std::unexpected(InternalFailure("virtual table scan missing BestIndex plan"));
      }
      reverse = false;
      if (auto filtered = EmitVirtualTableFilter(cursor, *core.table_scan->virtual_table,
                                                 unpositioned_completion);
          !filtered.has_value()) {
        return filtered;
      }
    } else {
      reverse = core.table_scan->direction == PhysicalScanDirection::Reverse;
      const ProgramResult<InstructionAddress> positioned =
          reverse ? AssumeValue(builder_).EmitLast(cursor, unpositioned_completion)
                  : AssumeValue(builder_).EmitRewind(cursor, unpositioned_completion);
      auto rewound = ConvertProgramResult(positioned, "unable to emit streaming table positioning");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
    }
  }

  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (null_scan.has_value()) {
    if (auto checked = EmitIndexNullScanEndCheck(*index, *null_scan, cursor,
                                                 AssumeValue(read_registers_->index_key_first),
                                                 index_end_key_count);
        !checked.has_value()) {
      return checked;
    }
  } else if (index_traversal.has_value() && index_traversal->has_end_key) {
    const Label end_target =
        in_scan.has_value() ? AssumeValue(in_scan->adv_pos) : unpositioned_completion;
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(AssumeValue(builder_), *index, *index_traversal, cursor,
                                   AssumeValue(read_registers_->index_key_first),
                                   index_end_key_count, end_target),
        "unable to check streaming index boundary");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
  }
  if (table_lookup) {
    if (!read_registers_->index_rowid_register.has_value()) {
      return std::unexpected(InternalFailure("streaming index lookup has no rowid register"));
    }
    if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), cursor, *core.cursor,
                                           *read_registers_->index_rowid_register, false,
                                           core.index_lookup_pk_count);
        !sought.has_value()) {
      return sought;
    }
  }
  if (positioned_end.has_value()) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    const lowering_internal::RowIdRangeEndRegisters& range_end =
        AssumeValue(read_registers_->rowid_range_end);
    if (auto checked = EmitRowIdTraversalEndCheck(
            AssumeValue(builder_), AssumeValue(range_traversal), cursor, AssumeValue(end_key),
            range_end.rowid, range_end.comparison, *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  const Label rejected = advance.has_value() ? *advance : AssumeValue(consumed_completion);
  if (auto consumed = std::forward<Consume>(consume)(rejected); !consumed.has_value()) {
    return consumed;
  }
  if (consumed_completion.has_value()) {
    if (auto jumped = EmitJump(*consumed_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  if (advance.has_value()) {
    if (auto bound = BindLabel(*advance); !bound.has_value()) {
      return bound;
    }
    if (table_lookup) {
      // Match the unpositioned table state on seek-miss and index-end edges.
      if (auto cleared = Append(NullRowInstruction{.cursor = *core.cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
    }
    const ProgramResult<InstructionAddress> advanced =
        reverse ? AssumeValue(builder_).EmitPrevious(cursor, *row)
                : AssumeValue(builder_).EmitNext(cursor, *row);
    auto next = ConvertProgramResult(advanced, "unable to emit streaming cursor advance");
    if (!next.has_value()) {
      return std::unexpected(std::move(next.error()));
    }
    if (in_scan.has_value()) {
      if (auto jumped = EmitJump(in_scan->adv_unpos); !jumped.has_value()) {
        return jumped;
      }
    } else if (!null_scan.has_value()) {
      if (auto jumped = EmitJump(unpositioned_completion); !jumped.has_value()) {
        return jumped;
      }
    }
  }
  if (in_scan.has_value()) {
    if (in_scan->adv_pos.has_value()) {
      if (auto bound = BindLabel(*in_scan->adv_pos); !bound.has_value()) {
        return bound;
      }
      if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
    }
    if (auto bound = BindLabel(in_scan->adv_unpos); !bound.has_value()) {
      return bound;
    }
    auto next_in = ConvertProgramResult(
        AssumeValue(builder_).EmitNextRelation(in_scan->relation, in_scan->loop),
        "unable to advance streaming index IN relation");
    if (!next_in.has_value()) {
      return std::unexpected(std::move(next_in.error()));
    }
    if (auto bound = BindLabel(in_scan->done_reset); !bound.has_value()) {
      return bound;
    }
    // Reset in_relation back to Writing state so Exhausted edges from RewindRelation/NextRelation
    // match the Writing edge from NULL-rejecting start key expressions at unpositioned_completion.
    if (auto reset = Append(ResetRelationInstruction{.relation = in_scan->relation});
        !reset.has_value()) {
      return reset;
    }
    if (auto jumped = EmitJump(unpositioned_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  if (null_scan.has_value()) {
    if (auto completed = EmitIndexNullScanCompletion(
            *null_scan, cursor, table_lookup ? core.cursor : std::nullopt, unpositioned_completion);
        !completed.has_value()) {
      return completed;
    }
  }
  if (positioned_end.has_value()) {
    if (!positioned_completion.has_value()) {
      return std::unexpected(InternalFailure("streaming rowid range has no positioned completion"));
    }
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto jumped = EmitJump(*positioned_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  return {};
}

template <typename Visitor>
[[nodiscard]] LoweringResult<void> PlanLowerer::VisitValuesRows(const BoundValuesCore& values,
                                                                Visitor&& emit_row) {
  const bool first_only =
      BoundValuesGenerateOnlyFirstRow(bound_select_->query(), values.schedule, values.chunks);
  std::size_t next_chunk = 0;
  std::size_t chunk_end = 0;
  auto schedule = values.schedule;
  for (std::size_t row_index = 0; row_index < values.rows.size(); ++row_index) {
    if (!values.chunks.empty() && row_index == chunk_end) {
      if (next_chunk >= values.chunks.size()) {
        return std::unexpected(InternalFailure("VALUES chunks do not cover every row"));
      }
      const BoundValuesChunk& chunk = values.chunks[next_chunk++];
      if (chunk.row_begin != row_index || chunk.row_count == 0U ||
          chunk.row_count > values.rows.size() - row_index) {
        return std::unexpected(InternalFailure("VALUES chunk boundaries are invalid"));
      }
      chunk_end = row_index + chunk.row_count;
      schedule = chunk.schedule;
    }
    if (schedule != BoundValuesEvaluationSchedule::ConsumerFiltered &&
        schedule != BoundValuesEvaluationSchedule::ProducerEager) {
      return std::unexpected(InternalFailure("VALUES chunk schedule is invalid"));
    }
    const std::vector<BoundExpressionId>& row = values.rows[row_index];
    if (row.size() != bound_select_->result_columns().size()) {
      return std::unexpected(InternalFailure("VALUES row width is invalid"));
    }
    if (!first_only || row_index == 0U) {
      if (auto emitted = emit_row(row, schedule); !emitted.has_value()) {
        return emitted;
      }
    }
  }
  if (!values.chunks.empty() && next_chunk != values.chunks.size()) {
    return std::unexpected(InternalFailure("VALUES chunks retain unused rows"));
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STREAMING_TEMPLATES_HPP_
