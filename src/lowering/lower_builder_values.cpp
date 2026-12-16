#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<ConstantId> PlanLowerer::AddConstant(SqlValue value) {
  return ConvertProgramResult(AssumeValue(builder_).AddConstant(std::move(value)),
                              "unable to add a bytecode constant");
}

LoweringResult<ConstantId> PlanLowerer::MaterializeLiteralConstant(
    const BoundLiteralTokenExpression& literal, SourceSpan span, bool negative) {
  auto value = MaterializeBoundLiteral(literal, span, negative);
  if (!value.has_value()) {
    return std::unexpected(lowering_internal::BoundValueFailure(
        PlanLoweringErrorCode::LiteralMaterialization, std::move(value.error())));
  }
  return AddConstant(std::move(*value));
}

LoweringResult<ConstantId> PlanLowerer::EnsureNullConstant() {
  if (!null_constant_.has_value()) {
    auto constant = AddConstant(SqlValue{});
    if (!constant.has_value()) {
      return std::unexpected(std::move(constant.error()));
    }
    null_constant_ = *constant;
  }
  return *null_constant_;
}

LoweringResult<ConstantId> PlanLowerer::EnsureZeroConstant() {
  if (!zero_constant_.has_value()) {
    auto constant = AddConstant(SqlValue::Integer(0));
    if (!constant.has_value()) {
      return std::unexpected(std::move(constant.error()));
    }
    zero_constant_ = *constant;
  }
  return *zero_constant_;
}

LoweringResult<ConstantId> PlanLowerer::EnsureOneConstant() {
  if (!one_constant_.has_value()) {
    auto constant = AddConstant(SqlValue::Integer(1));
    if (!constant.has_value()) {
      return std::unexpected(std::move(constant.error()));
    }
    one_constant_ = *constant;
  }
  return *one_constant_;
}

LoweringResult<ConstantId> PlanLowerer::EnsureMaximumIntegerConstant() {
  if (!maximum_integer_constant_.has_value()) {
    auto constant = AddConstant(SqlValue::Integer(std::numeric_limits<std::int64_t>::max()));
    if (!constant.has_value()) {
      return std::unexpected(std::move(constant.error()));
    }
    maximum_integer_constant_ = *constant;
  }
  return *maximum_integer_constant_;
}

LoweringResult<SymbolId> PlanLowerer::EnsureBinarySymbol() {
  if (!binary_symbol_.has_value()) {
    auto symbol = SymbolForName("BINARY");
    if (!symbol.has_value()) {
      return std::unexpected(std::move(symbol.error()));
    }
    binary_symbol_ = *symbol;
  }
  return *binary_symbol_;
}

const PlanLowerer::MaterializedCursorBinding* PlanLowerer::FindMaterializedCursor(
    CursorId cursor) const noexcept {
  const auto found =
      std::ranges::find(materialized_cursors_, cursor, &MaterializedCursorBinding::cursor);
  return found != materialized_cursors_.end() ? &*found : nullptr;
}

LoweringResult<void> PlanLowerer::EmitOpenReadCursor(CursorId cursor) {
  return Append(OpenReadCursorInstruction{.cursor = cursor});
}

LoweringResult<void> PlanLowerer::EmitCloseReadCursor(CursorId cursor) {
  return Append(CloseCursorInstruction{.cursor = cursor});
}

LoweringResult<void> PlanLowerer::Append(Instruction instruction) {
  if (!materialized_cursors_.empty()) {
    if (const auto* open = InstructionAs<OpenReadCursorInstruction>(&instruction);
        open != nullptr) {
      if (const auto* binding = FindMaterializedCursor(open->cursor); binding != nullptr) {
        if (binding->query.value() == 0U ||
            binding->query.value() > statement_.query_frames.size()) {
          return std::unexpected(InternalFailure("materialized source has invalid query frame"));
        }
        if (auto opened =
                ConvertProgramResult(AssumeValue(builder_).Append(
                                         OpenRelationInstruction{.relation = binding->relation}),
                                     "unable to open materialized derived-table relation");
            !opened.has_value()) {
          return std::unexpected(std::move(opened.error()));
        }
        if (auto populated =
                statement_.query_frames[binding->query.value() - 1U]->EmitMaterializedQuery(
                    *this, binding->relation);
            !populated.has_value()) {
          return populated;
        }
        if (auto sealed =
                ConvertProgramResult(AssumeValue(builder_).Append(
                                         SealRelationInstruction{.relation = binding->relation}),
                                     "unable to seal materialized derived-table relation");
            !sealed.has_value()) {
          return std::unexpected(std::move(sealed.error()));
        }
      }
    } else if (const auto* close = InstructionAs<CloseCursorInstruction>(&instruction);
               close != nullptr) {
      if (const auto* binding = FindMaterializedCursor(close->cursor); binding != nullptr) {
        if (auto closed = ConvertProgramResult(AssumeValue(builder_).Append(instruction),
                                               "unable to append materialized cursor close");
            !closed.has_value()) {
          return std::unexpected(std::move(closed.error()));
        }
        if (auto closed_rel =
                ConvertProgramResult(AssumeValue(builder_).Append(
                                         CloseRelationInstruction{.relation = binding->relation}),
                                     "unable to close materialized derived-table relation");
            !closed_rel.has_value()) {
          return std::unexpected(std::move(closed_rel.error()));
        }
        return {};
      }
    }
  }
  if (statement_.write_statement && (IsInstruction<CallScalarInstruction>(instruction) ||
                                     IsInstruction<CallColumnScalarInstruction>(instruction) ||
                                     IsInstruction<CheckInsertRowIdInstruction>(instruction) ||
                                     IsInstruction<CheckUniqueIndexInstruction>(instruction) ||
                                     IsInstruction<EvaluateWindowInstruction>(instruction))) {
    auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                       "unable to mark abortable mutation");
    if (!marked.has_value()) {
      return std::unexpected(std::move(marked.error()));
    }
  }
  if (read_registers_->row_destination.has_value()) {
    const SelectOutputContext& destination = *read_registers_->row_destination;
    if (const auto* row = InstructionAs<ResultRowInstruction>(&instruction); row != nullptr) {
      if (row->count != bound_select_->result_columns().size()) {
        return std::unexpected(InternalFailure("coroutine row destination has invalid width"));
      }
      if (const auto* set_sink = std::get_if<SetRelationOutputSink>(&destination.sink);
          set_sink != nullptr) {
        if (set_sink->delete_mode) {
          if (auto del =
                  ConvertProgramResult(AssumeValue(builder_).Append(DeleteRelationInstruction{
                                           .relation = set_sink->target,
                                           .first_key = row->first,
                                           .key_count = row->count,
                                       }),
                                       "unable to emit compound set deletion");
              !del.has_value()) {
            return std::unexpected(std::move(del.error()));
          }
          return {};
        }
        auto done = CreateLabel();
        if (!done.has_value()) {
          return std::unexpected(std::move(done.error()));
        }
        if (set_sink->intersect_probe.has_value()) {
          auto matched = CreateLabel();
          if (!matched.has_value()) {
            return std::unexpected(std::move(matched.error()));
          }
          if (auto contains = ConvertProgramResult(
                  AssumeValue(builder_).EmitContainsRelation(*set_sink->intersect_probe, row->first,
                                                             row->count, *matched),
                  "unable to emit compound intersect probe");
              !contains.has_value()) {
            return std::unexpected(std::move(contains.error()));
          }
          if (auto skipped = EmitJump(*done); !skipped.has_value()) {
            return skipped;
          }
          if (auto bound = BindLabel(*matched); !bound.has_value()) {
            return bound;
          }
        }
        if (set_sink->mark_nonempty.has_value()) {
          auto one = EnsureOneConstant();
          if (!one.has_value()) {
            return std::unexpected(std::move(one.error()));
          }
          if (auto marked =
                  ConvertProgramResult(AssumeValue(builder_).Append(LoadConstantInstruction{
                                           .constant = *one, .output = *set_sink->mark_nonempty}),
                                       "unable to mark compound set left arm nonempty");
              !marked.has_value()) {
            return std::unexpected(std::move(marked.error()));
          }
        }
        if (auto ins = ConvertProgramResult(
                AssumeValue(builder_).EmitInsertRelation(set_sink->target, row->first, row->count,
                                                         RelationInsertMode::KeepExisting, *done),
                "unable to emit compound set insertion");
            !ins.has_value()) {
          return std::unexpected(std::move(ins.error()));
        }
        return BindLabel(*done);
      }
      if (row->first != read_registers_->result_block_first) {
        if (auto moved = Append(MoveInstruction{.first_input = row->first,
                                                .first_output = read_registers_->result_block_first,
                                                .count = row->count});
            !moved.has_value()) {
          return moved;
        }
      }
      if (destination.coroutine.has_value()) {
        instruction = YieldCoroutineInstruction{.coroutine = *destination.coroutine};
      } else if (const auto* ordered = std::get_if<OrderedOutputSink>(&destination.sink);
                 ordered != nullptr) {
        auto rejected = CreateLabel();
        if (!rejected.has_value()) {
          return std::unexpected(std::move(rejected.error()));
        }
        if (auto candidate = EmitOrderedCandidate(*ordered->layout, ordered->sorter, ordered->top_n,
                                                  ordered->record_first, *rejected);
            !candidate.has_value()) {
          return candidate;
        }
        return BindLabel(*rejected);
      }
    } else if (IsInstruction<HaltInstruction>(instruction)) {
      if (!destination.final_completion.has_value()) {
        return std::unexpected(InternalFailure("coroutine row destination has no completion"));
      }
      return EmitJump(*destination.final_completion);
    }
  }
  if (bound_select_ != nullptr &&
      bound_select_->query().destination != BoundQueryDestination::Client) {
    if (const auto* row = InstructionAs<ResultRowInstruction>(&instruction); row != nullptr) {
      const SubqueryCallBinding& call =
          statement_.subqueries[bound_select_->query().id.value() - 1U];
      if (bound_select_->query().destination == BoundQueryDestination::Scalar) {
        if (row->count != 1U) {
          return std::unexpected(InternalFailure("scalar result destination has invalid width"));
        }
        instruction = CopyInstruction{.input = row->first, .output = call.result};
      } else if (bound_select_->query().destination == BoundQueryDestination::Membership) {
        if (row->count != 1U || !membership_target_.has_value()) {
          return std::unexpected(
              InternalFailure("membership result destination has invalid width or target"));
        }
        const MembershipTarget target = *membership_target_;
        RegisterId key_reg = row->first;
        if (target.affinity != TypeAffinity::None && target.affinity != TypeAffinity::Blob) {
          auto applied = ConvertProgramResult(
              AssumeValue(builder_).Append(ApplyAffinityInstruction{
                  .input = row->first, .affinity = target.affinity, .output = call.result}),
              "unable to emit membership key affinity");
          if (!applied.has_value()) {
            return std::unexpected(std::move(applied.error()));
          }
          key_reg = call.result;
        }
        auto inserted = CreateLabel();
        if (!inserted.has_value()) {
          return std::unexpected(std::move(inserted.error()));
        }
        auto insertion = ConvertProgramResult(
            AssumeValue(builder_).EmitInsertRelation(target.relation, key_reg, 1,
                                                     RelationInsertMode::KeepExisting, *inserted),
            "unable to emit membership subquery key insertion");
        if (!insertion.has_value()) {
          return std::unexpected(std::move(insertion.error()));
        }
        return BindLabel(*inserted);
      } else if (bound_select_->query().destination == BoundQueryDestination::Materialized) {
        if (row->count != bound_select_->query().output_columns.size()) {
          return std::unexpected(
              InternalFailure("materialized result destination has invalid width"));
        }
        if (queue_target_.has_value()) {
          const RecursiveQueueTarget target = *queue_target_;
          std::optional<Label> dup_skip;
          if (target.seen_relation.has_value()) {
            auto skip = CreateLabel();
            if (!skip.has_value()) {
              return std::unexpected(std::move(skip.error()));
            }
            dup_skip = *skip;
            auto inserted =
                ConvertProgramResult(AssumeValue(builder_).EmitInsertRelation(
                                         *target.seen_relation, row->first, row->count,
                                         RelationInsertMode::KeepExisting, *skip),
                                     "unable to emit recursive deduplication insertion");
            if (!inserted.has_value()) {
              return std::unexpected(std::move(inserted.error()));
            }
          }
          RegisterId insert_first = row->first;
          std::uint32_t insert_count = row->count;
          if (!target.order_by.empty()) {
            if (!target.enqueue_base.has_value()) {
              return std::unexpected(
                  InternalFailure("ordered recursive queue target has no enqueue registers"));
            }
            const auto key_count = static_cast<std::uint32_t>(target.order_by.size());
            const RegisterId base = *target.enqueue_base;
            for (std::uint32_t index = 0; index < key_count; ++index) {
              auto copied = ConvertProgramResult(
                  AssumeValue(builder_).Append(CopyInstruction{
                      .input = RegisterId(row->first.value() + target.order_by[index].column_index),
                      .output = RegisterId(base.value() + index),
                  }),
                  "unable to copy recursive order key");
              if (!copied.has_value()) {
                return std::unexpected(std::move(copied.error()));
              }
            }
            for (std::uint32_t index = 0; index < row->count; ++index) {
              auto copied =
                  ConvertProgramResult(AssumeValue(builder_).Append(CopyInstruction{
                                           .input = RegisterId(row->first.value() + index),
                                           .output = RegisterId(base.value() + key_count + index),
                                       }),
                                       "unable to copy recursive payload field");
              if (!copied.has_value()) {
                return std::unexpected(std::move(copied.error()));
              }
            }
            insert_first = base;
            insert_count = key_count + row->count;
          }
          auto enq_done = CreateLabel();
          if (!enq_done.has_value()) {
            return std::unexpected(std::move(enq_done.error()));
          }
          auto enqueued =
              ConvertProgramResult(AssumeValue(builder_).EmitInsertRelation(
                                       target.queue_relation, insert_first, insert_count,
                                       RelationInsertMode::KeepExisting, *enq_done),
                                   "unable to emit recursive queue insertion");
          if (!enqueued.has_value()) {
            return std::unexpected(std::move(enqueued.error()));
          }
          if (auto bound = BindLabel(*enq_done); !bound.has_value()) {
            return bound;
          }
          if (dup_skip.has_value()) {
            return BindLabel(*dup_skip);
          }
          return {};
        }
        if (hash_join_build_target_.has_value()) {
          const HashJoinBuildTarget target = *hash_join_build_target_;
          if (target.parent == nullptr || target.automatic == nullptr ||
              row->count != target.source_column_count) {
            return std::unexpected(InternalFailure("direct hash-join build target is invalid"));
          }
          std::optional<Label> skip;
          if (!target.automatic->construction_predicates.empty()) {
            auto skip_label = CreateLabel();
            if (!skip_label.has_value()) {
              return std::unexpected(std::move(skip_label.error()));
            }
            skip = *skip_label;
            struct RestoreSnapshots {
              std::vector<RegisterId>& slot;
              std::vector<RegisterId> previous;
              ~RestoreSnapshots() { slot = std::move(previous); }
            };
            std::vector<RegisterId> prev_snapshots = std::exchange(
                target.parent->source_snapshot_registers_,
                std::vector<RegisterId>(target.parent->bound_select_->source_columns().size(),
                                        RegisterId{0}));
            const RestoreSnapshots restore{
                .slot = target.parent->source_snapshot_registers_,
                .previous = std::move(prev_snapshots),
            };
            for (std::size_t i = 0; i < target.source_column_count; ++i) {
              target.parent->source_snapshot_registers_[target.source_column_begin + i] =
                  RegisterId{row->first.value() + static_cast<std::uint32_t>(i)};
            }
            for (const BoundExpressionId predicate : target.automatic->construction_predicates) {
              if (auto emitted = target.parent->EmitAggregatePredicate(
                      predicate, *skip, lowering_internal::AggregateExpressionSource::AccessRow);
                  !emitted.has_value()) {
                return emitted;
              }
            }
          }
          std::uint32_t dst_slot = 0;
          const auto copy_field = [&](ColumnId col,
                                      TypeAffinity build_affinity) -> LoweringResult<void> {
            const RegisterId src{row->first.value() + static_cast<std::uint32_t>(col.value)};
            const RegisterId dst{target.record_first.value() + dst_slot++};
            if (auto copied = ConvertProgramResult(
                    AssumeValue(builder_).Append(CopyInstruction{.input = src, .output = dst}),
                    "unable to copy direct hash-join build field");
                !copied.has_value()) {
              return std::unexpected(std::move(copied.error()));
            }
            const std::size_t source_index = target.source_column_begin + col.value;
            if (source_index < target.parent->source_field_real_affinity_.size() &&
                target.parent->source_field_real_affinity_[source_index]) {
              if (auto real = ConvertProgramResult(
                      AssumeValue(builder_).Append(
                          RealAffinityInstruction{.input = dst, .output = dst}),
                      "unable to apply real affinity to direct hash-join build field");
                  !real.has_value()) {
                return std::unexpected(std::move(real.error()));
              }
            }
            if (build_affinity != TypeAffinity::None && build_affinity != TypeAffinity::Blob) {
              const TypeAffinity key_affinity =
                  build_affinity == TypeAffinity::Real ? TypeAffinity::Numeric : build_affinity;
              if (auto aff = ConvertProgramResult(
                      AssumeValue(builder_).Append(ApplyAffinityInstruction{
                          .input = dst,
                          .affinity = key_affinity,
                          .output = dst,
                      }),
                      "unable to apply build key affinity to direct hash-join field");
                  !aff.has_value()) {
                return std::unexpected(std::move(aff.error()));
              }
            }
            return {};
          };
          for (const PhysicalIndexEquality& equality : target.automatic->equalities) {
            if (auto copied = copy_field(equality.column, equality.build_key_affinity);
                !copied.has_value()) {
              return copied;
            }
          }
          for (const ColumnId col : target.automatic->covering_columns) {
            if (auto copied = copy_field(col, TypeAffinity::None); !copied.has_value()) {
              return copied;
            }
          }
          if (auto built =
                  ConvertProgramResult(AssumeValue(builder_).Append(BuildHashJoinInstruction{
                                           .hash_join = target.hash_join,
                                           .first_value = target.record_first,
                                           .value_count = dst_slot,
                                       }),
                                       "unable to emit direct hash-join build row");
              !built.has_value()) {
            return std::unexpected(std::move(built.error()));
          }
          if (skip.has_value()) {
            return BindLabel(*skip);
          }
          return {};
        }
        if (decorrelated_build_target_.has_value()) {
          const DecorrelatedBuildTarget target = *decorrelated_build_target_;
          if (target.plan == nullptr) {
            return std::unexpected(
                InternalFailure("decorrelated hash-join build target is incomplete"));
          }
          const std::size_t key_count = target.plan->keys.size();
          const std::size_t expected_width =
              key_count + (target.plan->kind == BoundDecorrelationKind::Exists ? 0U : 1U);
          if (row->count != expected_width) {
            return std::unexpected(
                InternalFailure("decorrelated hash-join build width does not match plan"));
          }
          for (std::size_t i = 0; i < expected_width; ++i) {
            const RegisterId src{row->first.value() + static_cast<std::uint32_t>(i)};
            const RegisterId dst{target.record_first.value() + static_cast<std::uint32_t>(i)};
            if (auto copied = ConvertProgramResult(
                    AssumeValue(builder_).Append(CopyInstruction{.input = src, .output = dst}),
                    "unable to copy decorrelated hash-join build field");
                !copied.has_value()) {
              return std::unexpected(std::move(copied.error()));
            }
            if (i < key_count) {
              const TypeAffinity aff = target.plan->keys[i].build_affinity;
              if (aff != TypeAffinity::None && aff != TypeAffinity::Blob) {
                const TypeAffinity key_aff =
                    aff == TypeAffinity::Real ? TypeAffinity::Numeric : aff;
                if (auto applied = ConvertProgramResult(
                        AssumeValue(builder_).Append(ApplyAffinityInstruction{
                            .input = dst,
                            .affinity = key_aff,
                            .output = dst,
                        }),
                        "unable to apply build affinity to decorrelated hash-join key");
                    !applied.has_value()) {
                  return std::unexpected(std::move(applied.error()));
                }
              }
            }
          }
          if (auto built = ConvertProgramResult(
                  AssumeValue(builder_).Append(BuildHashJoinInstruction{
                      .hash_join = target.hash_join,
                      .first_value = target.record_first,
                      .value_count = static_cast<std::uint32_t>(expected_width),
                  }),
                  "unable to emit decorrelated hash-join build row");
              !built.has_value()) {
            return std::unexpected(std::move(built.error()));
          }
          return {};
        }
        if (!materialized_target_.has_value()) {
          return std::unexpected(
              InternalFailure("materialized result destination has no target relation"));
        }
        const RelationId target = *materialized_target_;
        auto inserted = CreateLabel();
        if (!inserted.has_value()) {
          return std::unexpected(std::move(inserted.error()));
        }
        auto insertion = ConvertProgramResult(
            AssumeValue(builder_).EmitInsertRelation(target, row->first, row->count,
                                                     RelationInsertMode::KeepExisting, *inserted),
            "unable to emit materialized derived-table row insertion");
        if (!insertion.has_value()) {
          return std::unexpected(std::move(insertion.error()));
        }
        return BindLabel(*inserted);
      } else {
        auto one = EnsureOneConstant();
        if (!one.has_value()) {
          return std::unexpected(std::move(one.error()));
        }
        instruction = LoadConstantInstruction{.constant = *one, .output = call.result};
      }
    } else if (IsInstruction<HaltInstruction>(instruction)) {
      if (!subquery_completion_.has_value()) {
        return std::unexpected(InternalFailure("subquery has no private completion target"));
      }
      return EmitJump(*subquery_completion_);
    }
  }
  if (bound_select_ != nullptr && bound_select_->query().id.value() == 0U &&
      !read_registers_->row_destination.has_value() &&
      IsInstruction<HaltInstruction>(instruction) && !owned_decorrelated_queries_.empty()) {
    if (auto closed = EmitCloseDecorrelatedHashJoins(); !closed.has_value()) {
      return closed;
    }
  }
  auto appended = ConvertProgramResult(AssumeValue(builder_).Append(instruction),
                                       "unable to append a bytecode instruction");
  if (!appended.has_value()) {
    return std::unexpected(std::move(appended.error()));
  }
  return {};
}

LoweringResult<Label> PlanLowerer::CreateLabelSlow() {
  return ConvertProgramResult(AssumeValue(builder_).CreateLabel(),
                              "unable to create a bytecode label");
}

LoweringResult<void> PlanLowerer::BindLabelSlow(Label label) {
  auto bound = ConvertProgramResult(AssumeValue(builder_).BindLabel(label),
                                    "unable to bind a bytecode label");
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitJumpSlow(Label target) {
  return ConvertProgramStatus(AssumeValue(builder_).EmitJump(target),
                              lowering_internal::kEmitJumpFailureDetail);
}

LoweringResult<void> PlanLowerer::EmitJumpIfSlow(RegisterId input, JumpCondition condition,
                                                 Label target) {
  return ConvertProgramStatus(AssumeValue(builder_).EmitJumpIf(input, condition, target),
                              lowering_internal::kEmitConditionalJumpFailureDetail);
}

std::optional<std::size_t> PlanLowerer::ExpressionArgumentCount(
    const BoundExpression& expression) noexcept {
  if (const auto* call = std::get_if<BoundScalarCallExpression>(&expression.payload);
      call != nullptr) {
    return call->arguments.size();
  }
  if (std::holds_alternative<BoundInExpression>(expression.payload)) {
    return kMembershipScratchRegisters;
  }
  if (std::holds_alternative<BoundBetweenExpression>(expression.payload)) {
    return std::size_t{3U};
  }
  if (std::holds_alternative<BoundCaseExpression>(expression.payload)) {
    return std::size_t{2U};
  }
  return std::nullopt;
}

LoweringResult<void> PlanLowerer::BeginPrivateExpressionScope(ExpressionRegisterOwner owner) {
  if (!std::holds_alternative<std::monostate>(statement_.expression_register_owner) ||
      std::holds_alternative<std::monostate>(owner)) {
    return std::unexpected(InternalFailure("private expression definitions are interleaved"));
  }
  statement_.expression_register_owner = owner;
  return {};
}

LoweringResult<RegisterId> PlanLowerer::AllocateExpressionRegisters(std::size_t count) {
  return ConvertProgramResult(AssumeValue(builder_).AllocateRegisters(count),
                              "unable to allocate expression registers");
}

LoweringResult<RegisterId> PlanLowerer::EnsureExpressionRegister(
    std::optional<RegisterId>& destination, std::size_t count) {
  if (!destination.has_value()) {
    auto allocated = AllocateExpressionRegisters(count);
    if (!allocated.has_value()) {
      return std::unexpected(std::move(allocated.error()));
    }
    destination = *allocated;
  }
  return *destination;
}

LoweringResult<RegisterId> PlanLowerer::ExpressionRegister(BoundExpressionId id,
                                                           ExpressionRegisterUse use) {
  if (id.value() >= expressions_.size() ||
      expression_register_blocks_.size() != expressions_.size()) {
    return std::unexpected(InternalFailure("expression register identity is invalid"));
  }
  const auto count = use == ExpressionRegisterUse::Home ? std::optional<std::size_t>{1}
                                                        : ExpressionArgumentCount(Expression(id));
  if (!count.has_value()) {
    return std::unexpected(InternalFailure("expression has no argument register range"));
  }
  if (use == ExpressionRegisterUse::Arguments) {
    const auto* call = std::get_if<BoundScalarCallExpression>(&Expression(id).payload);
    if (call != nullptr && std::ranges::any_of(call->arguments, [this](BoundExpressionId argument) {
          return binder_detail::InspectConstantExpression(
              expressions_, functions_, argument, binder_detail::ConstantExpressionMode::Value,
              [](BoundExpressionId) { return binder_detail::ExpressionWalkControl::Continue; });
        })) {
      // Retained arguments belong to a generated call, not its bound expression.
      return AllocateExpressionRegisters(*count);
    }
  }
  const auto& owner = statement_.expression_register_owner;
  if (std::holds_alternative<std::monostate>(owner)) {
    if (use == ExpressionRegisterUse::Home) {
      return RegisterId{id.value()};
    }
    auto& block = expression_register_blocks_[id.value()];
    if (!block.has_value() &&
        !std::holds_alternative<BoundScalarCallExpression>(Expression(id).payload)) {
      return std::unexpected(InternalFailure("expression has no initial argument range"));
    }
    return EnsureExpressionRegister(block, *count);
  }
  auto& bindings = statement_.private_expression_registers;
  if (bindings.empty()) {
    if (expressions_.size() > bindings.max_size()) {
      return std::unexpected(
          ProgramFailure(ProgramError{.code = ProgramErrorCode::RegisterLimitExceeded},
                         "private expression register bindings exceed the container limit"));
    }
    bindings.resize(expressions_.size());
  }
  if (bindings.size() != expressions_.size()) {
    return std::unexpected(InternalFailure("private expression register owner differs"));
  }
  auto& binding = bindings[id.value()];
  if (binding.owner != owner) {
    // Private definitions are contiguous; earlier instructions retain their concrete registers.
    binding = PrivateExpressionRegisters{.owner = owner};
  }
  auto& destination = use == ExpressionRegisterUse::Home ? binding.home : binding.arguments;
  return EnsureExpressionRegister(destination, *count);
}

LoweringResult<RegisterId> PlanLowerer::Home(BoundExpressionId id) {
  return ExpressionRegister(id, ExpressionRegisterUse::Home);
}

LoweringResult<RegisterId> PlanLowerer::ArgumentBlock(BoundExpressionId id) {
  return ExpressionRegister(id, ExpressionRegisterUse::Arguments);
}

LoweringResult<void> PlanLowerer::EmitSubqueryValue(BoundQueryId query, RegisterId destination) {
  if (query.value() == 0U || query.value() > statement_.subqueries.size()) {
    return std::unexpected(InternalFailure("subquery expression has invalid query ownership"));
  }
  const BoundSelect* owner = QueryOwner();
  if (owner == nullptr) {
    return std::unexpected(InternalFailure("subquery has no statement query owner"));
  }
  const BoundQuery& target = owner->query(query);
  if (target.destination == BoundQueryDestination::Membership ||
      target.destination == BoundQueryDestination::Materialized) {
    return std::unexpected(
        InternalFailure("non-expression subquery cannot be lowered as an expression value"));
  }
  if (target.destination == BoundQueryDestination::Scalar && target.output_columns.size() != 1U) {
    return std::unexpected(UnsupportedFailure("sub-select returns " +
                                              std::to_string(target.output_columns.size()) +
                                              " columns - expected 1"));
  }
  SubqueryCallBinding& call = statement_.subqueries[query.value() - 1U];
  if (call.decorrelated.has_value()) {
    return EmitDecorrelatedSubqueryLookup(query, *call.decorrelated, destination);
  }
  if (!target.captures.empty()) {
    if (bound_select_ == nullptr) {
      return std::unexpected(InternalFailure("mutation query retains unsupported captures"));
    }
    if (query.value() > statement_.query_frames.size()) {
      return std::unexpected(InternalFailure("inline query has no prepared compiler frame"));
    }
    if (auto emitted = statement_.query_frames[query.value() - 1U]->EmitInlineQuery(*this);
        !emitted.has_value()) {
      return emitted;
    }
    return Append(CopyInstruction{.input = call.result, .output = destination});
  }
  if (!call.subroutine.has_value()) {
    auto entry = CreateLabel();
    auto last = CreateLabel();
    if (!entry.has_value()) {
      return std::unexpected(std::move(entry.error()));
    }
    if (!last.has_value()) {
      return std::unexpected(std::move(last.error()));
    }
    auto subroutine = ConvertProgramResult(
        AssumeValue(builder_).AddSubroutine(*entry, *last, SubroutineKind::Read),
        "unable to register a private query subroutine");
    if (!subroutine.has_value()) {
      return std::unexpected(std::move(subroutine.error()));
    }
    auto once_site = ConvertProgramResult(AssumeValue(builder_).AddOnceSite(),
                                          "unable to allocate a private query once site");
    if (!once_site.has_value()) {
      return std::unexpected(std::move(once_site.error()));
    }
    call.entry = *entry;
    call.last = *last;
    call.subroutine = *subroutine;
    call.once_site = *once_site;
    call.factoring = statement_.constant_factoring;
  }
  return EmitSubroutineValue(*call.subroutine, call.result, destination);
}

LoweringResult<void> PlanLowerer::EmitDecorrelatedSubqueryLookup(
    BoundQueryId query, const DecorrelatedSubqueryBinding& binding, RegisterId destination) {
  const BoundSelect* owner = QueryOwner();
  if (owner == nullptr || query.value() == 0U || query.value() >= owner->query_count() ||
      !binding.hash_join_added || binding.build_query.value() == 0U ||
      binding.build_query.value() > statement_.query_frames.size() ||
      statement_.query_frames[binding.build_query.value() - 1U] == nullptr) {
    return std::unexpected(InternalFailure("decorrelated subquery lookup resources are invalid"));
  }
  const BoundQuery& target_q = owner->query(query);
  if (!target_q.decorrelated.has_value()) {
    return std::unexpected(InternalFailure("decorrelated subquery is missing plan metadata"));
  }
  const BoundDecorrelatedSubquery& plan = *target_q.decorrelated;
  const auto key_count = static_cast<std::uint32_t>(plan.keys.size());

  auto ready = CreateLabel();
  auto miss = CreateLabel();
  auto done = CreateLabel();
  if (!ready.has_value() || !miss.has_value() || !done.has_value()) {
    return std::unexpected(InternalFailure("unable to allocate decorrelated lookup labels"));
  }

  if (!binding.eager_build) {
    auto check = CreateLabel();
    if (!check.has_value()) {
      return std::unexpected(InternalFailure("unable to allocate decorrelated lookup labels"));
    }
    // Lazy build-once gate via CheckHashJoin.
    if (auto bound = BindLabel(*check); !bound.has_value()) {
      return bound;
    }
    if (auto checked = ConvertProgramResult(
            AssumeValue(builder_).EmitCheckHashJoin(binding.hash_join, *ready, *miss),
            "unable to check decorrelated hash-join readiness");
        !checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
    const DecorrelatedBuildTarget build_target{
        .hash_join = binding.hash_join,
        .record_first = binding.build_record_first,
        .plan = &plan,
    };
    if (auto built = statement_.query_frames[binding.build_query.value() - 1U]
                         ->EmitDecorrelatedHashJoinBuild(build_target);
        !built.has_value()) {
      return built;
    }
    if (auto sealed = Append(SealHashJoinInstruction{.hash_join = binding.hash_join});
        !sealed.has_value()) {
      return sealed;
    }
    if (auto repeated = EmitJump(*check); !repeated.has_value()) {
      return repeated;
    }
  } else {
    // Already sealed in EmitOpenDecorrelatedHashJoins: fast-path empty inner tables before
    // evaluating potentially fallible outer correlation expressions (matching SQLite 3.54.0).
    if (auto checked = ConvertProgramResult(
            AssumeValue(builder_).EmitCheckHashJoin(binding.hash_join, *ready, *miss),
            "unable to check eager decorrelated hash-join emptiness");
        !checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
  }
  if (auto bound = BindLabel(*ready); !bound.has_value()) {
    return bound;
  }

  // Ready: evaluate outer correlation keys and probe HashJoin in O(1).
  for (std::uint32_t k = 0U; k < key_count; ++k) {
    const RegisterId key_reg{binding.probe_key_first.value() + k};
    if (auto emitted = EmitExpression(plan.keys[k].outer_expression, key_reg);
        !emitted.has_value()) {
      return emitted;
    }
    const TypeAffinity aff = plan.keys[k].probe_affinity;
    if (aff != TypeAffinity::None && aff != TypeAffinity::Blob) {
      const TypeAffinity key_aff = aff == TypeAffinity::Real ? TypeAffinity::Numeric : aff;
      if (auto applied = Append(ApplyAffinityInstruction{
              .input = key_reg,
              .affinity = key_aff,
              .output = key_reg,
          });
          !applied.has_value()) {
        return applied;
      }
    }
  }
  if (auto probed =
          ConvertProgramResult(AssumeValue(builder_).EmitProbeHashJoin(
                                   binding.hash_join, binding.probe_key_first, key_count, *miss),
                               "unable to probe decorrelated hash-join");
      !probed.has_value()) {
    return std::unexpected(std::move(probed.error()));
  }
  if (plan.kind == BoundDecorrelationKind::Exists) {
    auto one = EnsureOneConstant();
    if (!one.has_value()) {
      return std::unexpected(std::move(one.error()));
    }
    if (auto loaded = Append(LoadConstantInstruction{.constant = *one, .output = destination});
        !loaded.has_value()) {
      return loaded;
    }
  } else {
    if (auto read = Append(ReadHashJoinFieldInstruction{
            .hash_join = binding.hash_join,
            .field = key_count,
            .output = destination,
        });
        !read.has_value()) {
      return read;
    }
  }
  if (auto unpos = Append(NullHashJoinInstruction{
          .hash_join = binding.hash_join,
          .enabled = false,
      });
      !unpos.has_value()) {
    return unpos;
  }
  if (auto jumped = EmitJump(*done); !jumped.has_value()) {
    return jumped;
  }

  // Miss path: empty-group / no-match value.
  if (auto bound = BindLabel(*miss); !bound.has_value()) {
    return bound;
  }
  if (plan.kind == BoundDecorrelationKind::Exists) {
    auto zero = EnsureZeroConstant();
    if (!zero.has_value()) {
      return std::unexpected(std::move(zero.error()));
    }
    if (auto loaded = Append(LoadConstantInstruction{.constant = *zero, .output = destination});
        !loaded.has_value()) {
      return loaded;
    }
  } else if (plan.kind == BoundDecorrelationKind::ScalarFirstRow) {
    auto null = EnsureNullConstant();
    if (!null.has_value()) {
      return std::unexpected(std::move(null.error()));
    }
    if (auto loaded = Append(LoadConstantInstruction{.constant = *null, .output = destination});
        !loaded.has_value()) {
      return loaded;
    }
  } else {
    if (!plan.empty_group_expression.has_value()) {
      return std::unexpected(
          InternalFailure("decorrelated aggregate lacks empty-group expression"));
    }
    if (plan.empty_group_having.has_value()) {
      auto miss_null = CreateLabel();
      if (!miss_null.has_value()) {
        return std::unexpected(std::move(miss_null.error()));
      }
      if (auto filtered = EmitPredicate(*plan.empty_group_having, *miss_null);
          !filtered.has_value()) {
        return filtered;
      }
      if (auto emitted = EmitExpression(*plan.empty_group_expression, destination);
          !emitted.has_value()) {
        return emitted;
      }
      if (auto jumped = EmitJump(*done); !jumped.has_value()) {
        return jumped;
      }
      if (auto bound_null = BindLabel(*miss_null); !bound_null.has_value()) {
        return bound_null;
      }
      auto null = EnsureNullConstant();
      if (!null.has_value()) {
        return std::unexpected(std::move(null.error()));
      }
      if (auto loaded = Append(LoadConstantInstruction{.constant = *null, .output = destination});
          !loaded.has_value()) {
        return loaded;
      }
    } else {
      if (auto emitted = EmitExpression(*plan.empty_group_expression, destination);
          !emitted.has_value()) {
        return emitted;
      }
    }
  }
  return BindLabel(*done);
}

LoweringResult<void> PlanLowerer::EmitSubroutineValue(SubroutineId subroutine, RegisterId result,
                                                      RegisterId destination) {
  if (auto called = Append(CallSubroutineInstruction{.subroutine = subroutine});
      !called.has_value()) {
    return called;
  }
  if (result == destination) {
    return {};
  }
  return Append(CopyInstruction{.input = result, .output = destination});
}

const BoundExpression& PlanLowerer::Expression(BoundExpressionId id) const noexcept {
  assert(id.value() < expressions_.size());
  return expressions_[id.value()];
}

LoweringResult<SymbolId> PlanLowerer::CollationSymbol(BoundCollationId id) const {
  if (id.value() >= collation_symbols_.size()) {
    return std::unexpected(InternalFailure("bound collation ID is out of range"));
  }
  return collation_symbols_[id.value()];
}

LoweringResult<SymbolId> PlanLowerer::FunctionSymbol(BoundFunctionId id) const {
  if (id.value() >= function_symbols_.size()) {
    return std::unexpected(InternalFailure("bound function ID is out of range"));
  }
  return function_symbols_[id.value()];
}

UnaryOperation PlanLowerer::ToUnaryOperation(BoundUnaryOperation operation) {
  switch (operation) {
    case BoundUnaryOperation::Negative:
      return UnaryOperation::Negate;
    case BoundUnaryOperation::BitwiseNot:
      return UnaryOperation::BitwiseNot;
    case BoundUnaryOperation::LogicalNot:
      return UnaryOperation::LogicalNot;
    case BoundUnaryOperation::Positive:
      break;
  }
  return UnaryOperation::Negate;
}

BinaryOperation PlanLowerer::ToBinaryOperation(BoundBinaryOperation operation) {
  switch (operation) {
    case BoundBinaryOperation::Add:
      return BinaryOperation::Add;
    case BoundBinaryOperation::Subtract:
      return BinaryOperation::Subtract;
    case BoundBinaryOperation::Multiply:
      return BinaryOperation::Multiply;
    case BoundBinaryOperation::Divide:
      return BinaryOperation::Divide;
    case BoundBinaryOperation::Remainder:
      return BinaryOperation::Remainder;
    case BoundBinaryOperation::ShiftLeft:
      return BinaryOperation::ShiftLeft;
    case BoundBinaryOperation::ShiftRight:
      return BinaryOperation::ShiftRight;
    case BoundBinaryOperation::BitwiseAnd:
      return BinaryOperation::BitwiseAnd;
    case BoundBinaryOperation::BitwiseOr:
      return BinaryOperation::BitwiseOr;
    case BoundBinaryOperation::Concatenate:
      return BinaryOperation::Concatenate;
    case BoundBinaryOperation::LogicalAnd:
      return BinaryOperation::LogicalAnd;
    case BoundBinaryOperation::LogicalOr:
      return BinaryOperation::LogicalOr;
  }
  return BinaryOperation::Add;
}

std::expected<bool, PlanLoweringErrorCode> PlanLowerer::HasEffectiveOuterOnOrigin(
    BoundExpressionId id) const {
  const auto& properties = Expression(id).properties;
  if (!properties.on_origin.has_value()) {
    return false;
  }
  const auto ordinal = properties.on_origin->source_ordinal();
  if (ordinal == 0U || ordinal >= kMaximumSelectSources || active_streaming_core_ == nullptr ||
      active_streaming_core_->access_plan == nullptr || active_streaming_core_->bound == nullptr) {
    return std::unexpected(PlanLoweringErrorCode::InternalInvariant);
  }
  const auto* select = std::get_if<BoundSelectCore>(active_streaming_core_->bound);
  if (select == nullptr || ordinal >= select->table_sources.size()) {
    return std::unexpected(PlanLoweringErrorCode::InternalInvariant);
  }
  const auto declared = select->table_sources[ordinal].join;
  const bool effective_outer =
      (active_streaming_core_->access_plan->outer_on_owners & (std::uint64_t{1} << ordinal)) != 0U;
  return properties.on_origin->IsOuter(
      SourceJoinPreservesLeft(declared) || SourceJoinPreservesRight(declared), effective_outer);
}

std::expected<BoundTruthHint, PlanLoweringErrorCode> PlanLowerer::NativeTruthHint(
    BoundExpressionId id) const {
  const auto outer = HasEffectiveOuterOnOrigin(id);
  if (!outer.has_value()) {
    return std::unexpected(outer.error());
  }
  return *outer ? BoundTruthHint::None : Expression(id).properties.truth_hint;
}

std::expected<bool, PlanLoweringErrorCode> PlanLowerer::IsConstantNotJoin(
    BoundExpressionId id) const {
  std::optional<PlanLoweringErrorCode> failure;
  const bool constant = binder_detail::InspectConstantExpression(
      expressions_, functions_, id, binder_detail::ConstantExpressionMode::Value,
      [this, &failure](BoundExpressionId current) {
        using Control = binder_detail::ExpressionWalkControl;
        const auto outer = HasEffectiveOuterOnOrigin(current);
        if (!outer.has_value()) {
          failure = outer.error();
          return Control::Abort;
        }
        return *outer ? Control::Abort : Control::Continue;
      });
  if (failure.has_value()) {
    return std::unexpected(*failure);
  }
  return constant;
}

LoweringResult<void> PlanLowerer::NativeOriginFailure(PlanLoweringErrorCode code) {
  return std::unexpected(
      PlanLoweringError{.code = code, .detail = "expression ON origin has no valid core metadata"});
}

std::expected<std::optional<BoundExpressionId>, PlanLoweringErrorCode>
PlanLowerer::SimplifiedLogicalOperand(const BoundBinaryExpression& binary) const {
  return SelectLogicalOperand(expressions_, binary,
                              [this](BoundExpressionId id) { return NativeTruthHint(id); });
}

bool PlanLowerer::ExpressionHasSubqueryFlag(BoundExpressionId id) const {
  return Expression(id).properties.has_subquery_flag;
}

std::optional<BoundExpressionId> PlanLowerer::NumericLiteralOperand(BoundExpressionId id) const {
  const auto root = UnaliasedExpressionId(expressions_, id);
  const auto& payload = Expression(root).payload;
  if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&payload); token != nullptr) {
    return token->kind == LiteralKind::Integer || token->kind == LiteralKind::Real
               ? std::optional{root}
               : std::nullopt;
  }
  const auto* literal = std::get_if<BoundLiteralExpression>(&payload);
  if (literal == nullptr) {
    return std::nullopt;
  }
  if (literal->numeric_token_kind.has_value()) {
    assert(*literal->numeric_token_kind == LiteralKind::Integer ||
           *literal->numeric_token_kind == LiteralKind::Real);
    return root;
  }
  return BoundExpressionIntegerLiteralValue(expressions_, root).has_value() ? std::optional{root}
                                                                            : std::nullopt;
}

const BoundTableSource* PlanLowerer::FindSource(BoundSourceId source) const noexcept {
  if (bound_select_ == nullptr) {
    return nullptr;
  }
  for (const BoundQueryCore& core : bound_select_->query_cores()) {
    const auto* select = std::get_if<BoundSelectCore>(&core);
    if (select == nullptr) {
      continue;
    }
    const auto found = std::ranges::find(select->table_sources, source, &BoundTableSource::id);
    if (found != select->table_sources.end()) {
      return &*found;
    }
  }
  return lexical_parent_.has_value() ? lexical_parent_->frame->FindSource(source) : nullptr;
}

bool PlanLowerer::SourceCanBeNullExtended(BoundSourceId source) const noexcept {
  if (bound_select_ == nullptr) {
    return false;
  }
  for (const BoundQueryCore& core : bound_select_->query_cores()) {
    const auto* select = std::get_if<BoundSelectCore>(&core);
    if (select == nullptr) {
      continue;
    }
    const auto found = std::ranges::find(select->table_sources, source, &BoundTableSource::id);
    if (found == select->table_sources.end()) {
      continue;
    }
    const auto index =
        static_cast<std::size_t>(std::distance(select->table_sources.begin(), found));
    if (index != 0U && SourceJoinPreservesLeft(found->join)) {
      return true;
    }
    return std::ranges::any_of(
        select->table_sources.begin() + static_cast<std::ptrdiff_t>(index + 1U),
        select->table_sources.end(),
        [](const BoundTableSource& candidate) { return SourceJoinPreservesRight(candidate.join); });
  }
  return lexical_parent_.has_value() ? lexical_parent_->frame->SourceCanBeNullExtended(source)
                                     : true;
}

bool PlanLowerer::ExpressionMayBeNull(BoundExpressionId id) const noexcept {
  while (true) {
    const BoundExpression& expression = Expression(id);
    const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
    if (unary == nullptr || (unary->operation != BoundUnaryOperation::Positive &&
                             unary->operation != BoundUnaryOperation::Negative)) {
      break;
    }
    id = unary->operand;
  }

  const BoundExpression& expression = Expression(id);
  if (std::holds_alternative<BoundLiteralTokenExpression>(expression.payload)) {
    return false;
  }
  if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
      literal != nullptr) {
    return literal->value.type() == SqlValueType::Null;
  }
  if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
      rowid != nullptr) {
    return SourceCanBeNullExtended(rowid->source);
  }
  const auto* column = std::get_if<BoundColumnExpression>(&expression.payload);
  if (column == nullptr || column->column.value() >= source_columns_.size()) {
    return true;
  }
  const BoundSourceColumn& source_column = source_columns_[column->column.value()];
  if (SourceCanBeNullExtended(source_column.source)) {
    return true;
  }
  if (source_column.rowid_alias) {
    return false;
  }
  const BoundTableSource* source = FindSource(source_column.source);
  if (source == nullptr || !source->table.has_value() ||
      !source_column.catalog_column.has_value() || bound_select_->catalog() == nullptr) {
    return true;
  }
  const CatalogTable& table = bound_select_->catalog()->table(*source->table);
  if (source_column.catalog_column->value >= table.columns.size()) {
    return true;
  }
  return !table.columns[source_column.catalog_column->value]
              .effective_not_null_conflict.has_value();
}

LoweringResult<void> PlanLowerer::EmitRegisterBranch(RegisterId value, Label target,
                                                     ConditionalBranch branch, bool jump_on_null) {
  const JumpCondition condition =
      branch == ConditionalBranch::True
          ? (jump_on_null ? JumpCondition::IfTrueOrNull : JumpCondition::IfTrue)
          : (jump_on_null ? JumpCondition::IfFalseOrNull : JumpCondition::IfFalse);
  return EmitJumpIf(value, condition, target);
}

LoweringResult<void> PlanLowerer::EmitConditionalBranch(BoundExpressionId id, Label target,
                                                        ConditionalBranch branch,
                                                        bool jump_on_null) {
  return EmitOperationLoop(EmissionRequest{.expression = id,
                                           .factoring = statement_.constant_factoring,
                                           .target = target,
                                           .branch = branch,
                                           .jump_on_null = jump_on_null});
}

LoweringResult<void> PlanLowerer::FinishTruthTest(RegisterId operand,
                                                  const BoundTruthTestExpression& truth_test,
                                                  RegisterId destination) {
  const std::int64_t matching = truth_test.negated ? 0 : 1;
  const std::int64_t nonmatching = truth_test.negated ? 1 : 0;
  auto matching_constant = matching == 0 ? EnsureZeroConstant() : EnsureOneConstant();
  auto nonmatching_constant = nonmatching == 0 ? EnsureZeroConstant() : EnsureOneConstant();
  if (!matching_constant.has_value()) {
    return std::unexpected(std::move(matching_constant.error()));
  }
  if (!nonmatching_constant.has_value()) {
    return std::unexpected(std::move(nonmatching_constant.error()));
  }
  auto match = CreateLabel();
  auto end = CreateLabel();
  if (!match.has_value()) {
    return std::unexpected(std::move(match.error()));
  }
  if (!end.has_value()) {
    return std::unexpected(std::move(end.error()));
  }
  if (auto loaded = Append(LoadConstantInstruction{
          .constant = *nonmatching_constant,
          .output = destination,
      });
      !loaded.has_value()) {
    return loaded;
  }
  const JumpCondition condition =
      truth_test.expected == BoundTruthValue::True ? JumpCondition::IfTrue : JumpCondition::IfFalse;
  if (auto jumped = EmitJumpIf(operand, condition, *match); !jumped.has_value()) {
    return jumped;
  }
  if (auto jumped = EmitJump(*end); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*match); !bound.has_value()) {
    return bound;
  }
  if (auto loaded = Append(LoadConstantInstruction{
          .constant = *matching_constant,
          .output = destination,
      });
      !loaded.has_value()) {
    return loaded;
  }
  return BindLabel(*end);
}

LoweringResult<void> PlanLowerer::RejectConditionalValue() {
  return std::unexpected(InternalFailure("conditional expression has too few arguments"));
}

LoweringResult<void> PlanLowerer::PropagateEmissionFailure(PlanLoweringError&& error) {
  return std::unexpected(std::move(error));
}

LoweringResult<void> PlanLowerer::FinishConditionalArm(Label end, Label next) {
  if (auto jumped = EmitJump(end); !jumped.has_value()) {
    return jumped;
  }
  return BindLabel(next);
}

LoweringResult<void> PlanLowerer::FinishConditionalNull(RegisterId destination, Label end) {
  auto null_constant = EnsureNullConstant();
  if (!null_constant.has_value()) {
    return PropagateEmissionFailure(std::move(null_constant.error()));
  }
  if (auto loaded =
          Append(LoadConstantInstruction{.constant = *null_constant, .output = destination});
      !loaded.has_value()) {
    return loaded;
  }
  return BindLabel(end);
}

std::optional<RegisterId> PlanLowerer::RetainedAggregateRegister(
    const BoundSourceLeafIdentity& identity) const noexcept {
  if (!read_registers_->rep_vecs.has_value()) {
    return std::nullopt;
  }
  const ReadRepresentativeVectors& rv = *read_registers_->rep_vecs;
  const auto& mapping = global_aggregate_query_ && global_representative_query_
                            ? rv.global_representative_register_map
                        : read_registers_->aggregate_expression_source ==
                                lowering_internal::AggregateExpressionSource::SortedRow
                            ? rv.grouped_sorted_register_map
                            : rv.grouped_representative_register_map;
  const auto* const found = std::ranges::find(mapping, identity, &AggregateLeafRegister::leaf);
  return found != mapping.end() ? std::optional{found->reg} : std::nullopt;
}

std::optional<RegisterId> PlanLowerer::GroupedColumnRegister(
    BoundSourceColumnId column) const noexcept {
  const BoundExpression expression{.payload = BoundColumnExpression{.column = column}};
  const auto identity = BoundSourceLeafIdentityOf(expression, source_columns_);
  if (!identity.has_value()) {
    std::terminate();
  }
  return RetainedAggregateRegister(*identity);
}

std::optional<RegisterId> PlanLowerer::GroupedRowIdRegister(BoundSourceId source) const noexcept {
  return RetainedAggregateRegister(BoundSourceLeafIdentity{.source = source});
}

LoweringResult<void> PlanLowerer::EmitCursorFieldValue(CursorId cursor, CursorFieldId field,
                                                       RegisterId destination, bool real_affinity) {
  if (auto read =
          Append(ReadFieldInstruction{.cursor = cursor, .field = field, .output = destination});
      !read.has_value()) {
    return read;
  }
  if (real_affinity) {
    return Append(RealAffinityInstruction{.input = destination, .output = destination});
  }
  return {};
}

LoweringResult<std::optional<PlanLowerer::DirectColumnSource>> PlanLowerer::FindDirectColumnSource(
    const BoundColumnExpression& column) {
  if (bound_select_ == nullptr) {
    return std::optional<DirectColumnSource>{};
  }
  const std::span<const BoundSourceColumn> src_cols = source_columns_;
  if (column.column.value() >= src_cols.size()) [[unlikely]] {
    return std::unexpected(InternalFailure("bound column ID is out of range"));
  }
  const BoundSourceColumn& src_col = src_cols[column.column.value()];
  if (!bound_select_->query().captures.empty()) [[unlikely]] {
    const BoundSourceLeafIdentity identity{
        .source = src_col.source,
        .column =
            src_col.rowid_alias ? std::nullopt : std::optional<BoundSourceColumnId>{column.column},
    };
    auto owner = SourceFrame(identity);
    if (!owner.has_value()) {
      return std::unexpected(std::move(owner.error()));
    }
    if (*owner != this) {
      return (*owner)->FindDirectColumnSource(column);
    }
  }
  if (((grouped_aggregate_query_ || global_representative_query_) &&
       read_registers_->aggregate_expression_source !=
           lowering_internal::AggregateExpressionSource::AccessRow) ||
      !source_snapshot_registers_.empty()) {
    return std::optional<DirectColumnSource>{};
  }
  if (column.column.value() >= source_field_real_affinity_.size() ||
      column.column.value() >= source_cursor_fields_.size() ||
      !source_cursor_fields_[column.column.value()].has_value()) {
    return std::unexpected(InternalFailure("bound column has no cursor field"));
  }
  auto binding = SourceCursor(src_col.source);
  if (!binding.has_value()) {
    return std::unexpected(std::move(binding.error()));
  }
  if (binding->hash_join.has_value() ||
      (binding->is_recursive_working && recursive_working_row_base_.has_value())) {
    return std::optional<DirectColumnSource>{};
  }
  return std::optional<DirectColumnSource>{DirectColumnSource{
      .cursor = binding->cursor,
      .field = AssumeValue(source_cursor_fields_[column.column.value()]),
      .real_affinity = source_field_real_affinity_[column.column.value()] != 0U,
  }};
}

LoweringResult<void> PlanLowerer::EmitColumnValue(const BoundColumnExpression& column,
                                                  RegisterId destination) {
  if (mut_ != nullptr) [[unlikely]] {
    if (mut_->check_register_binding.has_value()) {
      const CheckRegisterBinding& binding = *mut_->check_register_binding;
      if (column.column.value() >= binding.source_column_begin &&
          column.column.value() < binding.source_column_begin + binding.column_count) {
        const std::size_t col_index = column.column.value() - binding.source_column_begin;
        if (binding.rowid_alias.has_value() && binding.rowid_alias->value == col_index) {
          return Append(CopyInstruction{.input = binding.rowid_register, .output = destination});
        }
        return Append(CopyInstruction{
            .input =
                RegisterId{binding.values_first.value() + static_cast<std::uint32_t>(col_index)},
            .output = destination,
        });
      }
    }
    if (bound_insert_ != nullptr && !bound_insert_->upserts().empty()) {
      const BoundMutationTarget& target = bound_insert_->target();
      const std::size_t col_count = target.columns.size();
      const std::size_t target_begin = bound_insert_->target_source_column_begin();
      if (bound_insert_->target_source_id().has_value() && column.column.value() >= target_begin &&
          column.column.value() < target_begin + col_count) {
        if (!mut_->upsert_target_row_first.has_value() ||
            !mut_->mutation_conflict_rowid_register.has_value()) {
          return std::unexpected(InternalFailure("UPSERT target row registers are unavailable"));
        }
        const std::size_t col_index = column.column.value() - target_begin;
        if (target.rowid_alias.has_value() && target.rowid_alias->value == col_index) {
          return Append(CopyInstruction{.input = *mut_->mutation_conflict_rowid_register,
                                        .output = destination});
        }
        return Append(CopyInstruction{
            .input = RegisterId{mut_->upsert_target_row_first->value() +
                                static_cast<std::uint32_t>(col_index)},
            .output = destination,
        });
      }
      const std::size_t excl_begin = bound_insert_->excluded_source_column_begin();
      if (bound_insert_->excluded_source_id().has_value() && column.column.value() >= excl_begin &&
          column.column.value() < excl_begin + col_count) {
        if (!mut_->insert_values_first.has_value() || !mut_->insert_rowid_register.has_value()) {
          return std::unexpected(InternalFailure("UPSERT excluded row registers are unavailable"));
        }
        const std::size_t col_index = column.column.value() - excl_begin;
        if (target.rowid_alias.has_value() && target.rowid_alias->value == col_index) {
          return Append(
              CopyInstruction{.input = *mut_->insert_rowid_register, .output = destination});
        }
        return Append(CopyInstruction{
            .input = RegisterId{mut_->insert_values_first->value() +
                                static_cast<std::uint32_t>(col_index)},
            .output = destination,
        });
      }
    }
  }
  if (bound_select_ != nullptr && !bound_select_->query().captures.empty()) [[unlikely]] {
    if (column.column.value() >= source_columns_.size()) [[unlikely]] {
      return std::unexpected(InternalFailure("bound column ID is out of range"));
    }
    const BoundSourceColumn& src_col = source_columns_[column.column.value()];
    const BoundSourceLeafIdentity identity{
        .source = src_col.source,
        .column =
            src_col.rowid_alias ? std::nullopt : std::optional<BoundSourceColumnId>{column.column},
    };
    auto owner = SourceFrame(identity);
    if (!owner.has_value()) {
      return std::unexpected(std::move(owner.error()));
    }
    if (*owner != this) {
      return (*owner)->EmitColumnValue(column, destination);
    }
  }
  if ((grouped_aggregate_query_ || global_representative_query_) &&
      read_registers_->aggregate_expression_source !=
          lowering_internal::AggregateExpressionSource::AccessRow) {
    const std::optional<RegisterId> source = GroupedColumnRegister(column.column);
    if (!source.has_value()) {
      return std::unexpected(InternalFailure("grouped column has no retained source register"));
    }
    return Append(CopyInstruction{.input = *source, .output = destination});
  }
  if (!source_snapshot_registers_.empty()) {
    if (column.column.value() >= source_snapshot_registers_.size() ||
        column.column.value() >= source_field_real_affinity_.size()) {
      return std::unexpected(InternalFailure("bound column has no source snapshot field"));
    }
    if (auto copied = Append(CopyInstruction{
            .input = source_snapshot_registers_[column.column.value()],
            .output = destination,
        });
        !copied.has_value()) {
      return copied;
    }
    if (source_field_real_affinity_[column.column.value()]) {
      return Append(RealAffinityInstruction{.input = destination, .output = destination});
    }
    return {};
  }
  if (bound_select_ != nullptr && column.column.value() < source_cursor_fields_.size() &&
      source_cursor_fields_[column.column.value()].has_value() &&
      column.column.value() < source_field_real_affinity_.size()) [[likely]] {
    auto binding = SourceCursor(source_columns_[column.column.value()].source);
    if (!binding.has_value()) {
      return std::unexpected(std::move(binding.error()));
    }
    const CursorFieldId field_id = AssumeValue(source_cursor_fields_[column.column.value()]);
    const bool real_aff = source_field_real_affinity_[column.column.value()] != 0U;
    if (binding->is_recursive_working && recursive_working_row_base_.has_value()) {
      if (auto copied = Append(CopyInstruction{
              .input = RegisterId{recursive_working_row_base_->value() + field_id.value()},
              .output = destination,
          });
          !copied.has_value()) {
        return copied;
      }
      if (real_aff) {
        return Append(RealAffinityInstruction{.input = destination, .output = destination});
      }
      return {};
    }
    if (binding->hash_join.has_value()) {
      if (auto read = Append(ReadHashJoinFieldInstruction{
              .hash_join = *binding->hash_join,
              .field = field_id.value(),
              .output = destination,
          });
          !read.has_value()) {
        return read;
      }
      if (real_aff) {
        return Append(RealAffinityInstruction{.input = destination, .output = destination});
      }
      return {};
    }
    return EmitCursorFieldValue(binding->cursor, field_id, destination, real_aff);
  }
  auto direct = FindDirectColumnSource(column);
  if (!direct.has_value()) {
    return std::unexpected(std::move(direct.error()));
  }
  if (!direct->has_value()) {
    return std::unexpected(InternalFailure("bound column has no direct source"));
  }
  return EmitCursorFieldValue((**direct).cursor, (**direct).field, destination,
                              (**direct).real_affinity);
}

LoweringResult<void> PlanLowerer::EmitCursorRowIdValue(BoundSourceId source,
                                                       RegisterId destination) {
  auto binding = SourceCursor(source);
  if (!binding.has_value()) {
    return std::unexpected(std::move(binding.error()));
  }
  if (binding->hash_join.has_value()) {
    if (!binding->rowid_field.has_value()) {
      return std::unexpected(InternalFailure("hash-join source has no rowid field"));
    }
    return Append(ReadHashJoinFieldInstruction{
        .hash_join = *binding->hash_join,
        .field = binding->rowid_field->value(),
        .output = destination,
    });
  }
  if (binding->rowid_field.has_value()) {
    return Append(ReadFieldInstruction{
        .cursor = binding->cursor, .field = *binding->rowid_field, .output = destination});
  }
  return Append(ReadRowIdInstruction{.cursor = binding->cursor, .output = destination});
}

LoweringResult<void> PlanLowerer::EmitRowIdValue(const BoundRowIdExpression& rowid,
                                                 RegisterId destination) {
  if (mut_ != nullptr) [[unlikely]] {
    if (mut_->check_register_binding.has_value()) {
      return Append(CopyInstruction{
          .input = mut_->check_register_binding->rowid_register,
          .output = destination,
      });
    }
    if (bound_insert_ != nullptr && !bound_insert_->upserts().empty()) {
      if (bound_insert_->excluded_source_id().has_value() &&
          rowid.source == *bound_insert_->excluded_source_id()) {
        if (!mut_->insert_rowid_register.has_value()) {
          return std::unexpected(InternalFailure("UPSERT excluded rowid register is unavailable"));
        }
        return Append(
            CopyInstruction{.input = *mut_->insert_rowid_register, .output = destination});
      }
      if (bound_insert_->target_source_id().has_value() &&
          rowid.source == *bound_insert_->target_source_id()) {
        if (!mut_->mutation_conflict_rowid_register.has_value()) {
          return std::unexpected(InternalFailure("UPSERT target rowid register is unavailable"));
        }
        return Append(CopyInstruction{.input = *mut_->mutation_conflict_rowid_register,
                                      .output = destination});
      }
    }
  }
  auto owner = SourceFrame(BoundSourceLeafIdentity{.source = rowid.source});
  if (!owner.has_value()) {
    return std::unexpected(std::move(owner.error()));
  }
  if (*owner != this) {
    return (*owner)->EmitRowIdValue(rowid, destination);
  }
  if ((grouped_aggregate_query_ || global_representative_query_) &&
      read_registers_->aggregate_expression_source !=
          lowering_internal::AggregateExpressionSource::AccessRow) {
    const std::optional<RegisterId> source = GroupedRowIdRegister(rowid.source);
    if (!source.has_value()) {
      return std::unexpected(InternalFailure("grouped rowid has no retained source register"));
    }
    return Append(CopyInstruction{.input = *source, .output = destination});
  }
  if (source_rowid_register_.has_value()) {
    return Append(CopyInstruction{
        .input = AssumeValue(source_rowid_register_),
        .output = destination,
    });
  }
  return EmitCursorRowIdValue(rowid.source, destination);
}

LoweringResult<PlanLowerer*> PlanLowerer::SourceFrame(const BoundSourceLeafIdentity& identity) {
  if (bound_select_ == nullptr) {
    return this;
  }
  const auto& captures = bound_select_->query().captures;
  const auto* capture = binder_detail::FindSourceCapture(std::span{captures}, identity);
  if (capture == nullptr) {
    return this;
  }
  if (!capture->value.has_value() || !lexical_parent_.has_value()) {
    return std::unexpected(InternalFailure("source leaf has no lexical read binding"));
  }
  return lexical_parent_->frame->SourceFrame(identity);
}

LoweringResult<PlanLowerer*> PlanLowerer::QueryFrame(BoundQueryId query) {
  if (bound_select_ == nullptr) {
    return std::unexpected(InternalFailure("aggregate owner has no bound query"));
  }
  if (bound_select_->query().id == query) {
    return this;
  }
  if (!lexical_parent_.has_value()) {
    return std::unexpected(InternalFailure("aggregate owner has no lexical read binding"));
  }
  return lexical_parent_->frame->QueryFrame(query);
}

LoweringResult<void> PlanLowerer::EmitAggregateResult(const BoundAggregateCallExpression& call,
                                                      RegisterId destination) {
  if (call.invocation.value() >= aggregate_invocations_.size()) {
    return std::unexpected(InternalFailure("aggregate call has invalid invocation"));
  }
  const BoundAggregateInvocation& invocation = aggregate_invocations_[call.invocation.value()];
  if (bound_select_ == nullptr) {
    return std::unexpected(InternalFailure("aggregate call has no bound query"));
  }
  if (invocation.owner != bound_select_->query().id) {
    auto owner = QueryFrame(invocation.owner);
    if (!owner.has_value()) {
      return std::unexpected(std::move(owner.error()));
    }
    return (*owner)->EmitAggregateResult(call, destination);
  }
  if ((!global_aggregate_query_ && !grouped_aggregate_query_) || !agg_state_.has_value() ||
      call.invocation.value() >= agg_state_->result_registers.size() ||
      !agg_state_->result_registers[call.invocation.value()].has_value()) {
    return std::unexpected(InternalFailure("aggregate call has no finalized register"));
  }
  return Append(CopyInstruction{
      .input = AssumeValue(agg_state_->result_registers[call.invocation.value()]),
      .output = destination,
  });
}

LoweringResult<void> PlanLowerer::EmitLogicalCoercion(RegisterId input, RegisterId destination) {
  return Append(BinaryInstruction{
      .operation = BinaryOperation::LogicalOr,
      .left = input,
      .right = input,
      .output = destination,
  });
}

LoweringResult<void> PlanLowerer::EmitBinaryResult(BinaryOperation operation,
                                                   const std::array<RegisterId, 2>& operands,
                                                   RegisterId destination) {
  return Append(BinaryInstruction{
      .operation = operation,
      .left = operands[0],
      .right = operands[1],
      .output = destination,
  });
}

LoweringResult<void> PlanLowerer::EmitComparisonResult(const BoundComparisonExpression& comparison,
                                                       const std::array<RegisterId, 2>& operands,
                                                       RegisterId destination) {
  auto collation = CollationSymbol(comparison.collation);
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  return Append(CompareInstruction{
      .comparison = comparison.comparison,
      .affinity = comparison.affinity,
      .collation = *collation,
      .left = operands[0],
      .right = operands[1],
      .output = destination,
  });
}

}  // namespace modern_sqlite::lowering_detail
