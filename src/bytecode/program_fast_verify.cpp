#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {

namespace {

inline constexpr std::size_t kMaxFastInstructions = 256U;

[[nodiscard]] constexpr std::uint64_t RegRangeMask(std::uint32_t first,
                                                   std::uint32_t count) noexcept {
  if (count == 0U) {
    return 0ULL;
  }
  const std::uint64_t width_mask =
      count == 64U ? std::numeric_limits<std::uint64_t>::max() : ((std::uint64_t{1} << count) - 1U);
  return width_mask << first;
}

[[nodiscard]] constexpr CursorState GetCur2(std::uint64_t curs, std::size_t idx) noexcept {
  return static_cast<CursorState>((curs >> (idx * 2U)) & 3ULL);
}

constexpr void SetCur2(std::uint64_t& curs, std::size_t idx, CursorState st) noexcept {
  const std::size_t shift = idx * 2U;
  curs = (curs & ~(std::uint64_t{3} << shift)) | (static_cast<std::uint64_t>(st) << shift);
}

[[nodiscard]] constexpr std::uint8_t GetCap4(std::uint64_t caps, std::size_t idx) noexcept {
  return static_cast<std::uint8_t>((caps >> (idx * 4U)) & 0xFULL);
}

constexpr void SetCap4(std::uint64_t& caps, std::size_t idx, CapabilityState st) noexcept {
  const std::size_t shift = idx * 4U;
  caps = (caps & ~(std::uint64_t{0xFU} << shift)) | (static_cast<std::uint64_t>(st) << shift);
}

constexpr void SetAggCap4(std::uint64_t& caps, std::size_t idx,
                          AggregateCapabilityState st) noexcept {
  const std::size_t shift = idx * 4U;
  caps = (caps & ~(std::uint64_t{0xFU} << shift)) | (static_cast<std::uint64_t>(st) << shift);
}

struct FastDataflowConfig {
  static constexpr std::uint8_t kNoBorrower = 0xFFU;

  std::size_t owned_bytes = 0U;
  std::size_t analysis_words = 0U;
  std::size_t state_words = 0U;
  std::size_t top_n_base = 0U;
  std::size_t relation_base = 0U;
  std::size_t hash_group_base = 0U;
  std::size_t agg_base = 0U;
  std::size_t agg_count = 0U;
  bool has_relation_borrowers = false;
  std::array<std::uint8_t, 16U> relation_borrower_cursor{};
};

struct FastPackedState {
  std::uint64_t regs;
  std::uint64_t curs;
  std::uint64_t caps;
};

enum class FastStepAction : std::uint8_t {
  Fallthrough,
  Continue,
  Stop,
  Fail,
};

struct FastVerifyRunner final {
  static constexpr unsigned int kFlagReachable = 1U << 0U;
  static constexpr unsigned int kFlagQueued = 1U << 1U;
  static constexpr unsigned int kFlagJumpTarget = 1U << 2U;
  static constexpr unsigned int kFlagRevisited = 1U << 3U;
  static constexpr unsigned int kFlagKnownTarget = 1U << 4U;

  FastVerifyRunner(const ProgramInput& in, const ProgramLimits& lim,
                   const FastDataflowConfig& config, std::span<FastPackedState> states,
                   std::span<std::uint16_t> worklist, std::span<const std::size_t> known_labels,
                   bool known_targets) noexcept
      : input(in),
        limits(lim),
        cfg(config),
        insns(in.instructions.data()),
        n(in.instructions.size()),
        state_ptr(states.data()),
        wl_ptr(worklist.data()),
        cursors_ptr(in.cursors.data()),
        sorters_ptr(in.sorters.data()),
        top_ns_ptr(in.top_ns.data()),
        relations_ptr(in.relations.data()),
        hash_groups_ptr(in.hash_groups.data()),
        cmps_ptr(in.record_comparisons.data()),
        aggs_ptr(in.aggregates.data()),
        reg_count(in.register_count),
        param_count(in.parameter_count),
        const_count(in.constants.size()),
        sym_count(in.symbols.size()),
        read_cursor_count(in.cursors.size()),
        sorter_count(in.sorters.size()),
        top_n_count(in.top_ns.size()),
        relation_count(in.relations.size()),
        hash_group_count(in.hash_groups.size()),
        cmp_count(in.record_comparisons.size()),
        res_col_count(in.result_columns.size()),
        top_n_base(config.top_n_base),
        relation_base(config.relation_base),
        hash_group_base(config.hash_group_base),
        agg_base(config.agg_base),
        agg_count(config.agg_count),
        bound_label_addresses(known_labels),
        has_known_targets(known_targets),
        edge_words(std::max<std::size_t>(config.state_words, 1U)),
        remaining_edge_words(lim.maximum_analysis_edge_words),
        peek_is_write(in.transaction_access == ProgramTransactionAccess::Write ||
                      !in.write_cursors.empty()) {}

  [[nodiscard]] bool RelOpen(std::uint64_t cap_bits, std::size_t r) const noexcept {
    const std::uint8_t st = GetCap4(cap_bits, relation_base + r);
    return st != static_cast<std::uint8_t>(CapabilityState::Closed) &&
           st != static_cast<std::uint8_t>(CapabilityState::MembershipMaybeReady);
  }

  [[nodiscard]] bool RelBorrowerOk(std::size_t r, bool require_closed,
                                   std::uint64_t cur_bits) const noexcept {
    if (!cfg.has_relation_borrowers) {
      return true;
    }
    const std::uint8_t b = cfg.relation_borrower_cursor.data()[r];
    if (b == FastDataflowConfig::kNoBorrower) {
      return true;
    }
    const CursorState actual = GetCur2(cur_bits, b);
    return require_closed ? actual == CursorState::Closed : actual != CursorState::Positioned;
  }

  [[nodiscard]] bool RegOk(RegisterId r) const noexcept { return r.value() < reg_count; }

  [[nodiscard]] bool RangeOk(RegisterId first, std::uint32_t count) const noexcept {
    return first.value() <= reg_count && count <= reg_count - first.value();
  }

  [[nodiscard]] bool MergeEdgeImpl(std::size_t target, FastPackedState incoming,
                                   bool is_jump) noexcept {
    if (target >= n || edge_words > remaining_edge_words) [[unlikely]] {
      return false;
    }
    std::uint8_t& flags = pc_flags[target];
    unsigned int fv = flags;
    if (is_jump) {
      if ((fv & kFlagRevisited) != 0U || (has_known_targets && (fv & kFlagKnownTarget) == 0U))
          [[unlikely]] {
        return false;
      }
      fv |= kFlagJumpTarget;
      flags = static_cast<std::uint8_t>(fv);
    }
    remaining_edge_words -= edge_words;
    if ((fv & kFlagReachable) == 0U) {
      flags = static_cast<std::uint8_t>(fv | kFlagReachable | kFlagQueued);
      ++reachable_count;
      state_ptr[target] = incoming;
      wl_ptr[worklist_size++] = static_cast<std::uint16_t>(target);
      return true;
    }
    FastPackedState& existing = state_ptr[target];
    if (existing.curs != incoming.curs || existing.caps != incoming.caps) [[unlikely]] {
      return false;
    }
    const std::uint64_t merged_regs = existing.regs & incoming.regs;
    if (merged_regs != existing.regs) {
      existing.regs = merged_regs;
      if ((fv & kFlagQueued) == 0U) {
        flags = static_cast<std::uint8_t>(fv | kFlagQueued);
        wl_ptr[worklist_size++] = static_cast<std::uint16_t>(target);
      }
    }
    return true;
  }

  [[nodiscard]] bool MergeEdge(std::size_t target, FastPackedState incoming) noexcept {
    return MergeEdgeImpl(target, incoming, true);
  }

  [[nodiscard]] FastStepAction JumpOrMerge(std::size_t target) noexcept {
    if (target >= n || edge_words > remaining_edge_words) [[unlikely]] {
      return FastStepAction::Fail;
    }
    std::uint8_t& flags = pc_flags[target];
    const unsigned int fv = flags;
    if (has_known_targets && (fv & kFlagKnownTarget) == 0U) [[unlikely]] {
      return FastStepAction::Fail;
    }
    if ((fv & kFlagReachable) == 0U) {
      flags = static_cast<std::uint8_t>(fv | kFlagJumpTarget | kFlagReachable);
      ++reachable_count;
      remaining_edge_words -= edge_words;
      state_ptr[target] = FastPackedState{.regs = regs, .curs = curs, .caps = caps};
      pc = target;
      return FastStepAction::Continue;
    }
    return MergeEdge(target, FastPackedState{.regs = regs, .curs = curs, .caps = caps})
               ? FastStepAction::Stop
               : FastStepAction::Fail;
  }

  [[nodiscard]] bool Run(ProgramAnalysis& analysis_out);
  [[nodiscard]] FastStepAction StepInstruction(const Instruction& inst) noexcept;
  [[nodiscard]] FastStepAction StepScalarAndControl(const Instruction& inst,
                                                    InstructionKind kind) noexcept;
  [[nodiscard]] FastStepAction StepCursor(const Instruction& inst, InstructionKind kind) noexcept;
  [[nodiscard]] FastStepAction StepSorterAndTopN(const Instruction& inst,
                                                 InstructionKind kind) noexcept;
  [[nodiscard]] FastStepAction StepHashGroupAndRelation(const Instruction& inst,
                                                        InstructionKind kind) noexcept;
  [[nodiscard]] FastStepAction StepAggregate(const Instruction& inst,
                                             InstructionKind kind) noexcept;

  const ProgramInput& input;
  const ProgramLimits& limits;
  const FastDataflowConfig& cfg;
  const Instruction* const insns;
  const std::size_t n;
  FastPackedState* const state_ptr;
  std::uint16_t* const wl_ptr;
  const ReadCursorDescriptor* const cursors_ptr;
  const OrderingRecordDescriptor* const sorters_ptr;
  const OrderingRecordDescriptor* const top_ns_ptr;
  const OrderingRecordDescriptor* const relations_ptr;
  const HashGroupDescriptor* const hash_groups_ptr;
  const RecordComparisonDescriptor* const cmps_ptr;
  const AggregateDescriptor* const aggs_ptr;
  const std::uint32_t reg_count;
  const std::uint32_t param_count;
  const std::size_t const_count;
  const std::size_t sym_count;
  const std::size_t read_cursor_count;
  const std::size_t sorter_count;
  const std::size_t top_n_count;
  const std::size_t relation_count;
  const std::size_t hash_group_count;
  const std::size_t cmp_count;
  const std::size_t res_col_count;
  const std::size_t top_n_base;
  const std::size_t relation_base;
  const std::size_t hash_group_base;
  const std::size_t agg_base;
  const std::size_t agg_count;
  std::span<const std::size_t> bound_label_addresses;
  const bool has_known_targets;
  const std::size_t edge_words;
  std::size_t remaining_edge_words;
  const bool peek_is_write;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint8_t, kMaxFastInstructions> pc_flags_buf;
  std::uint8_t* pc_flags = pc_flags_buf.data();
  std::size_t reachable_count = 0U;
  std::size_t worklist_size = 0U;
  std::size_t pc = 0U;
  std::uint64_t regs = 0ULL;
  std::uint64_t curs = 0ULL;
  std::uint64_t caps = 0ULL;
  std::uint64_t peek_mask = 0U;
  std::uint64_t compare_collation_mask = 0U;
  bool compare_collation_overflow = false;
  bool has_scalar_calls = false;
};

FastStepAction FastVerifyRunner::StepScalarAndControl(const Instruction& inst,
                                                      InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::Halt: {
      if (agg_count != 0U) {
        for (std::size_t a = 0U; a < agg_count; ++a) {
          if (GetCap4(caps, agg_base + a) ==
              static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating)) {
            return FastStepAction::Fail;
          }
        }
      }
      return FastStepAction::Stop;
    }
    case InstructionKind::LoadConstant: {
      const auto& op = InstructionGet<LoadConstantInstruction>(inst);
      if (op.constant.value() >= const_count || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::LoadParameter: {
      const auto& op = InstructionGet<LoadParameterInstruction>(inst);
      if (op.parameter.value() >= param_count || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::Copy: {
      const auto& op = InstructionGet<CopyInstruction>(inst);
      if (!RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::Move: {
      const auto& op = InstructionGet<MoveInstruction>(inst);
      if (op.count == 0U || !RangeOk(op.first_input, op.count) ||
          !RangeOk(op.first_output, op.count) ||
          (op.first_input.value() < op.first_output.value() + op.count &&
           op.first_output.value() < op.first_input.value() + op.count)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t in_mask = RegRangeMask(op.first_input.value(), op.count);
      if ((regs & in_mask) != in_mask) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= RegRangeMask(op.first_output.value(), op.count);
      break;
    }
    case InstructionKind::Unary: {
      const auto& op = InstructionGet<UnaryInstruction>(inst);
      if (!IsValid(op.operation) || !RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::Binary: {
      const auto& op = InstructionGet<BinaryInstruction>(inst);
      if (!IsValid(op.operation) || !RegOk(op.left) || !RegOk(op.right) || !RegOk(op.output))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req =
          (std::uint64_t{1} << op.left.value()) | (std::uint64_t{1} << op.right.value());
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::ApplyAffinity: {
      const auto& op = InstructionGet<ApplyAffinityInstruction>(inst);
      if (!IsValid(op.affinity) || !RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::MustBeInteger: {
      const auto& op = InstructionGet<MustBeIntegerInstruction>(inst);
      if (!RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::RealAffinity: {
      const auto& op = InstructionGet<RealAffinityInstruction>(inst);
      if (!RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::RealStorageAffinity: {
      const auto& op = InstructionGet<RealStorageAffinityInstruction>(inst);
      if (!RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::Cast: {
      const auto& op = InstructionGet<CastInstruction>(inst);
      if (!IsValid(op.target) || !RegOk(op.input) || !RegOk(op.output) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::Compare: {
      const auto& op = InstructionGet<CompareInstruction>(inst);
      if (!IsValid(op.comparison) || !IsValid(op.affinity) || op.collation.value() >= sym_count ||
          !RegOk(op.left) || !RegOk(op.right) || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (op.collation.value() < 64U) [[likely]] {
        compare_collation_mask |= (std::uint64_t{1} << op.collation.value());
      } else {
        compare_collation_overflow = true;
      }
      const std::uint64_t req =
          (std::uint64_t{1} << op.left.value()) | (std::uint64_t{1} << op.right.value());
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::CompareRecords: {
      const auto& op = InstructionGet<CompareRecordsInstruction>(inst);
      if (op.comparison.value() >= cmp_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const RecordComparisonDescriptor& cmp_desc = cmps_ptr[op.comparison.value()];
      if (!RangeOk(op.left_first, cmp_desc.field_count) ||
          !RangeOk(op.right_first, cmp_desc.field_count) || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const auto& keys = cmp_desc.key_columns;
      if (keys.size() > remaining_edge_words) [[unlikely]] {
        return FastStepAction::Fail;
      }
      remaining_edge_words -= keys.size();
      for (const RecordComparisonColumnMetadata& key : keys) {
        const std::uint64_t req = (std::uint64_t{1} << (op.left_first.value() + key.field_index)) |
                                  (std::uint64_t{1} << (op.right_first.value() + key.field_index));
        if ((regs & req) != req) [[unlikely]] {
          return FastStepAction::Fail;
        }
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::CallScalar: {
      const auto& op = InstructionGet<CallScalarInstruction>(inst);
      if (op.function.value() >= sym_count || op.collation.value() >= sym_count ||
          !RangeOk(op.first_argument, op.argument_count) || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      has_scalar_calls = true;
      const std::uint64_t req = RegRangeMask(op.first_argument.value(), op.argument_count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::CallColumnScalar: {
      const auto& op = InstructionGet<CallColumnScalarInstruction>(inst);
      if (op.cursor.value() >= read_cursor_count ||
          op.field.value() >= cursors_ptr[op.cursor.value()].fields.size() ||
          op.function.value() >= sym_count || !RegOk(op.argument) || !RegOk(op.output) ||
          GetCur2(curs, op.cursor.value()) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      has_scalar_calls = true;
      regs |= (std::uint64_t{1} << op.output.value()) | (std::uint64_t{1} << op.argument.value());
      break;
    }
    case InstructionKind::EncodeRecord: {
      const auto& op = InstructionGet<EncodeRecordInstruction>(inst);
      if (op.value_count == 0U || !RangeOk(op.first_value, op.value_count) || !RegOk(op.output) ||
          (op.output.value() >= op.first_value.value() &&
           op.output.value() - op.first_value.value() < op.value_count)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::Jump: {
      return JumpOrMerge(InstructionGet<JumpInstruction>(inst).target.value());
    }
    case InstructionKind::JumpIf: {
      const auto& op = InstructionGet<JumpIfInstruction>(inst);
      if (!IsValid(op.condition) || !RegOk(op.input) ||
          (regs & (std::uint64_t{1} << op.input.value())) == 0ULL ||
          !MergeEdge(op.target.value(), FastPackedState{.regs = regs, .curs = curs, .caps = caps}))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::Once: {
      const auto& op = InstructionGet<OnceInstruction>(inst);
      if (op.site.value() >= input.once_site_count ||
          !MergeEdge(op.already_seen_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::ResultRow: {
      const auto& op = InstructionGet<ResultRowInstruction>(inst);
      if (input.statement_kind != ProgramStatementKind::Select || op.count != res_col_count ||
          !RangeOk(op.first, op.count)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first.value(), op.count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::CurrentTime: {
      const auto& op = InstructionGet<CurrentTimeInstruction>(inst);
      if (!IsValid(op.kind) || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    default:
      return FastStepAction::Fail;
  }
  return FastStepAction::Fallthrough;
}

FastStepAction FastVerifyRunner::StepCursor(const Instruction& inst,
                                            InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::OpenRead: {
      const std::size_t c = InstructionGet<OpenReadCursorInstruction>(inst).cursor.value();
      if (c >= read_cursor_count || GetCur2(curs, c) != CursorState::Closed) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (const auto rel = cursors_ptr[c].relation; rel.has_value()) {
        if (!RelOpen(caps, rel->value())) [[unlikely]] {
          return FastStepAction::Fail;
        }
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      break;
    }
    case InstructionKind::Close: {
      const std::size_t c = InstructionGet<CloseCursorInstruction>(inst).cursor.value();
      if (c >= read_cursor_count || GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Closed);
      break;
    }
    case InstructionKind::NullRow: {
      const auto& op = InstructionGet<NullRowInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, op.enabled ? CursorState::Positioned : CursorState::Unpositioned);
      break;
    }
    case InstructionKind::Rewind: {
      const auto& op = InstructionGet<RewindInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || cursors_ptr[c].storage == CursorStorageKind::VirtualTable ||
          cursors_ptr[c].storage == CursorStorageKind::EphemeralIndex ||
          GetCur2(curs, c) == CursorState::Closed || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (cursors_ptr[c].storage == CursorStorageKind::EphemeralTable) {
        if (const auto rel = cursors_ptr[c].relation;
            rel.has_value() && GetCap4(caps, relation_base + rel->value()) !=
                                   static_cast<std::uint8_t>(CapabilityState::LookupReady))
            [[unlikely]] {
          return FastStepAction::Fail;
        }
      }
      peek_mask &= ~(std::uint64_t{1} << c);
      std::uint64_t c_pos = curs;
      SetCur2(c_pos, c, CursorState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      return JumpOrMerge(op.empty_target.value());
    }
    case InstructionKind::Last: {
      const auto& op = InstructionGet<LastInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || cursors_ptr[c].storage == CursorStorageKind::VirtualTable ||
          cursors_ptr[c].storage == CursorStorageKind::EphemeralIndex ||
          GetCur2(curs, c) == CursorState::Closed || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (cursors_ptr[c].storage == CursorStorageKind::EphemeralTable) {
        if (const auto rel = cursors_ptr[c].relation;
            rel.has_value() && GetCap4(caps, relation_base + rel->value()) !=
                                   static_cast<std::uint8_t>(CapabilityState::LookupReady))
            [[unlikely]] {
          return FastStepAction::Fail;
        }
      }
      peek_mask &= ~(std::uint64_t{1} << c);
      std::uint64_t c_pos = curs;
      SetCur2(c_pos, c, CursorState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      return JumpOrMerge(op.empty_target.value());
    }
    case InstructionKind::Next: {
      const auto& op = InstructionGet<NextInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const ReadCursorDescriptor& cdesc = cursors_ptr[c];
      if (cdesc.storage == CursorStorageKind::EphemeralIndex) {
        if (!cdesc.relation.has_value() ||
            relations_ptr[cdesc.relation->value()].relation_purpose !=
                RelationPurpose::OrderedLookup ||
            GetCap4(caps, relation_base + cdesc.relation->value()) !=
                static_cast<std::uint8_t>(CapabilityState::LookupReady)) [[unlikely]] {
          return FastStepAction::Fail;
        }
      } else if (cdesc.storage == CursorStorageKind::EphemeralTable && cdesc.relation.has_value() &&
                 GetCap4(caps, relation_base + cdesc.relation->value()) !=
                     static_cast<std::uint8_t>(CapabilityState::LookupReady)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (!MergeEdge(op.next_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      peek_mask &= ~(std::uint64_t{1} << c);
      SetCur2(curs, c, CursorState::Unpositioned);
      break;
    }
    case InstructionKind::Previous: {
      const auto& op = InstructionGet<PreviousInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || cursors_ptr[c].storage == CursorStorageKind::VirtualTable ||
          cursors_ptr[c].storage == CursorStorageKind::EphemeralIndex ||
          GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (cursors_ptr[c].storage == CursorStorageKind::EphemeralTable) {
        if (const auto rel = cursors_ptr[c].relation;
            rel.has_value() && GetCap4(caps, relation_base + rel->value()) !=
                                   static_cast<std::uint8_t>(CapabilityState::LookupReady))
            [[unlikely]] {
          return FastStepAction::Fail;
        }
      }
      if (!MergeEdge(op.previous_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      peek_mask &= ~(std::uint64_t{1} << c);
      SetCur2(curs, c, CursorState::Unpositioned);
      break;
    }
    case InstructionKind::SeekRowId: {
      const auto& op = InstructionGet<SeekRowIdInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || !IsValid(op.mode) ||
          cursors_ptr[c].storage != CursorStorageKind::RowIdTable || !RegOk(op.key) ||
          GetCur2(curs, c) == CursorState::Closed ||
          (regs & (std::uint64_t{1} << op.key.value())) == 0ULL || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (op.mode != RowIdSeekMode::Equal) {
        peek_mask &= ~(std::uint64_t{1} << c);
      }
      std::uint64_t c_pos = curs;
      SetCur2(c_pos, c, CursorState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      return JumpOrMerge(op.missing_target.value());
    }
    case InstructionKind::SeekTableRowId: {
      const auto& op = InstructionGet<SeekTableRowIdInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (peek_is_write || op.without_rowid_pk_count != 0U) {
        peek_mask &= ~(std::uint64_t{1} << c);
      }
      const ReadCursorDescriptor& desc = cursors_ptr[c];
      if (op.without_rowid_pk_count > 0U) {
        if (desc.storage != CursorStorageKind::Index ||
            op.without_rowid_pk_count != desc.index_key_field_count ||
            !RangeOk(op.key, op.without_rowid_pk_count)) [[unlikely]] {
          return FastStepAction::Fail;
        }
        const std::uint64_t req = RegRangeMask(op.key.value(), op.without_rowid_pk_count);
        if ((regs & req) != req) [[unlikely]] {
          return FastStepAction::Fail;
        }
      } else {
        if (desc.storage != CursorStorageKind::RowIdTable || !RegOk(op.key) ||
            (regs & (std::uint64_t{1} << op.key.value())) == 0ULL) [[unlikely]] {
          return FastStepAction::Fail;
        }
      }
      SetCur2(curs, c, CursorState::Positioned);
      break;
    }
    case InstructionKind::SeekIndex: {
      const auto& op = InstructionGet<SeekIndexInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || !IsValid(op.mode) || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const ReadCursorDescriptor& desc = cursors_ptr[c];
      const bool ordered_ephemeral =
          desc.storage == CursorStorageKind::EphemeralIndex && desc.relation.has_value() &&
          relations_ptr[desc.relation->value()].relation_purpose == RelationPurpose::OrderedLookup;
      const std::size_t key_limit = ordered_ephemeral ? 1U : desc.index_columns.size();
      if ((desc.storage != CursorStorageKind::Index && !ordered_ephemeral) || op.key_count == 0U ||
          op.key_count > key_limit || !RangeOk(op.first_key, op.key_count) ||
          GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (ordered_ephemeral && GetCap4(caps, relation_base + desc.relation->value()) !=
                                   static_cast<std::uint8_t>(CapabilityState::LookupReady))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t c_pos = curs;
      SetCur2(c_pos, c, CursorState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      return JumpOrMerge(op.missing_target.value());
    }
    case InstructionKind::CheckIndexRange: {
      const auto& op = InstructionGet<CheckIndexRangeInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || !IsValid(op.mode) || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const ReadCursorDescriptor& desc = cursors_ptr[c];
      const bool ordered_ephemeral =
          desc.storage == CursorStorageKind::EphemeralIndex && desc.relation.has_value() &&
          relations_ptr[desc.relation->value()].relation_purpose == RelationPurpose::OrderedLookup;
      const std::size_t key_limit = ordered_ephemeral ? 1U : desc.index_columns.size();
      if ((desc.storage != CursorStorageKind::Index && !ordered_ephemeral) || op.key_count == 0U ||
          op.key_count > key_limit || !RangeOk(op.first_key, op.key_count) ||
          GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (ordered_ephemeral && GetCap4(caps, relation_base + desc.relation->value()) !=
                                   static_cast<std::uint8_t>(CapabilityState::LookupReady))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if ((regs & req) != req ||
          !MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps}, false))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      return JumpOrMerge(op.end_target.value());
    }
    case InstructionKind::SeekRelationPrefix: {
      const auto& op = InstructionGet<SeekRelationPrefixInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const ReadCursorDescriptor& desc = cursors_ptr[c];
      if (desc.storage != CursorStorageKind::EphemeralIndex || !desc.relation.has_value())
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t r = desc.relation->value();
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if (rdesc.relation_purpose == RelationPurpose::OrderedLookup || op.key_count == 0U ||
          op.key_count > rdesc.key_field_count || !RangeOk(op.first_key, op.key_count) ||
          GetCap4(caps, relation_base + r) !=
              static_cast<std::uint8_t>(CapabilityState::LookupReady) ||
          GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t c_pos = curs;
      SetCur2(c_pos, c, CursorState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      return JumpOrMerge(op.missing_target.value());
    }
    case InstructionKind::NextRelationPrefix: {
      const auto& op = InstructionGet<NextRelationPrefixInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const ReadCursorDescriptor& desc = cursors_ptr[c];
      if (desc.storage != CursorStorageKind::EphemeralIndex || !desc.relation.has_value())
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t r = desc.relation->value();
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if (rdesc.relation_purpose == RelationPurpose::OrderedLookup || op.key_count == 0U ||
          op.key_count > rdesc.key_field_count || !RangeOk(op.first_key, op.key_count) ||
          GetCap4(caps, relation_base + r) !=
              static_cast<std::uint8_t>(CapabilityState::LookupReady) ||
          GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if ((regs & req) != req ||
          !MergeEdge(op.next_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCur2(curs, c, CursorState::Unpositioned);
      break;
    }
    case InstructionKind::ReadField: {
      const auto& op = InstructionGet<ReadFieldInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || op.field.value() >= cursors_ptr[c].fields.size() ||
          (op.missing_value_affinity.has_value() && !IsValid(*op.missing_value_affinity)) ||
          !RegOk(op.output) || GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::ReadRowId: {
      const auto& op = InstructionGet<ReadRowIdInstruction>(inst);
      const std::size_t c = op.cursor.value();
      if (c >= read_cursor_count || !RegOk(op.output) ||
          GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const CursorStorageKind st = cursors_ptr[c].storage;
      if (st != CursorStorageKind::RowIdTable && st != CursorStorageKind::EphemeralTable &&
          st != CursorStorageKind::VirtualTable) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    default:
      return FastStepAction::Fail;
  }
  return FastStepAction::Fallthrough;
}

FastStepAction FastVerifyRunner::StepSorterAndTopN(const Instruction& inst,
                                                   InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::OpenSorter: {
      const std::size_t s = InstructionGet<OpenSorterInstruction>(inst).sorter.value();
      if (s >= sorter_count ||
          GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, s, CapabilityState::Writing);
      break;
    }
    case InstructionKind::InsertSorter: {
      const auto& op = InstructionGet<InsertSorterInstruction>(inst);
      const std::size_t s = op.sorter.value();
      if (s >= sorter_count || op.value_count != sorters_ptr[s].field_count ||
          !RangeOk(op.first_value, op.value_count) ||
          GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::InsertEncodedSorter: {
      const auto& op = InstructionGet<InsertEncodedSorterInstruction>(inst);
      const std::size_t s = op.sorter.value();
      if (s >= sorter_count || !RegOk(op.record) ||
          GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          (regs & (std::uint64_t{1} << op.record.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::RewindSorter: {
      const auto& op = InstructionGet<RewindSorterInstruction>(inst);
      const std::size_t s = op.sorter.value();
      if (s >= sorter_count || sorters_ptr[s].index_refill_cursor.has_value() ||
          GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing) || pc + 1U >= n)
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t k_pos = caps;
      SetCap4(k_pos, s, CapabilityState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, s, CapabilityState::Exhausted);
      return JumpOrMerge(op.empty_target.value());
    }
    case InstructionKind::ReadSorterField: {
      const auto& op = InstructionGet<ReadSorterFieldInstruction>(inst);
      const std::size_t s = op.sorter.value();
      if (s >= sorter_count || op.field >= sorters_ptr[s].field_count || !RegOk(op.output) ||
          GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::NextSorter: {
      const auto& op = InstructionGet<NextSorterInstruction>(inst);
      const std::size_t s = op.sorter.value();
      if (s >= sorter_count ||
          GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
          !MergeEdge(op.next_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, s, CapabilityState::Exhausted);
      break;
    }
    case InstructionKind::ResetSorter: {
      const std::size_t s = InstructionGet<ResetSorterInstruction>(inst).sorter.value();
      if (s >= sorter_count || sorters_ptr[s].index_refill_cursor.has_value() ||
          GetCap4(caps, s) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, s, CapabilityState::Writing);
      break;
    }
    case InstructionKind::CloseSorter: {
      const std::size_t s = InstructionGet<CloseSorterInstruction>(inst).sorter.value();
      if (s >= sorter_count ||
          GetCap4(caps, s) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, s, CapabilityState::Closed);
      break;
    }
    case InstructionKind::OpenTopN: {
      const auto& op = InstructionGet<OpenTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count || !RegOk(op.bound)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Closed) ||
          (regs & (std::uint64_t{1} << op.bound.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Writing);
      break;
    }
    case InstructionKind::CheckTopN: {
      const auto& op = InstructionGet<CheckTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count ||
          op.key_count != top_ns_ptr[op.top_n.value()].key_field_count ||
          !RangeOk(op.first_key, op.key_count) || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          (regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t k_pend = caps;
      SetCap4(k_pend, t, CapabilityState::CandidatePending);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pend},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      return JumpOrMerge(op.rejected_target.value());
    }
    case InstructionKind::InsertTopN: {
      const auto& op = InstructionGet<InsertTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count ||
          op.value_count != top_ns_ptr[op.top_n.value()].field_count ||
          !RangeOk(op.first_value, op.value_count)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
      if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::CandidatePending) ||
          (regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Writing);
      break;
    }
    case InstructionKind::InsertEncodedTopN: {
      const auto& op = InstructionGet<InsertEncodedTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count || !RegOk(op.record)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::CandidatePending) ||
          (regs & (std::uint64_t{1} << op.record.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Writing);
      break;
    }
    case InstructionKind::RewindTopN: {
      const auto& op = InstructionGet<RewindTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Writing)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t k_pos = caps;
      SetCap4(k_pos, t, CapabilityState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Exhausted);
      return JumpOrMerge(op.empty_target.value());
    }
    case InstructionKind::ReadTopNField: {
      const auto& op = InstructionGet<ReadTopNFieldInstruction>(inst);
      if (op.top_n.value() >= top_n_count || op.field >= top_ns_ptr[op.top_n.value()].field_count ||
          !RegOk(op.output) ||
          GetCap4(caps, top_n_base + op.top_n.value()) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::NextTopN: {
      const auto& op = InstructionGet<NextTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
          !MergeEdge(op.next_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Exhausted);
      break;
    }
    case InstructionKind::ResetTopN: {
      const auto& op = InstructionGet<ResetTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count ||
          (op.residual_bound.has_value() && !RegOk(*op.residual_bound))) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      if (GetCap4(caps, t) == static_cast<std::uint8_t>(CapabilityState::Closed) ||
          (op.residual_bound.has_value() &&
           (regs & (std::uint64_t{1} << op.residual_bound->value())) == 0ULL)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Writing);
      break;
    }
    case InstructionKind::CloseTopN: {
      const auto& op = InstructionGet<CloseTopNInstruction>(inst);
      if (op.top_n.value() >= top_n_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t t = top_n_base + op.top_n.value();
      if (GetCap4(caps, t) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, t, CapabilityState::Closed);
      break;
    }
    default:
      return FastStepAction::Fail;
  }
  return FastStepAction::Fallthrough;
}

FastStepAction FastVerifyRunner::StepHashGroupAndRelation(const Instruction& inst,
                                                          InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::OpenHashGroup: {
      const auto& op = InstructionGet<OpenHashGroupInstruction>(inst);
      if (op.hash_group.value() >= hash_group_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t h = hash_group_base + op.hash_group.value();
      if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, h, CapabilityState::Writing);
      break;
    }
    case InstructionKind::StepHashGroup: {
      const auto& op = InstructionGet<StepHashGroupInstruction>(inst);
      if (op.hash_group.value() >= hash_group_count ||
          op.value_count != hash_groups_ptr[op.hash_group.value()].step_value_count ||
          !RangeOk(op.first_value, op.value_count)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t h = hash_group_base + op.hash_group.value();
      const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
      if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          (regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::RewindHashGroup: {
      const auto& op = InstructionGet<RewindHashGroupInstruction>(inst);
      if (op.hash_group.value() >= hash_group_count || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t h = hash_group_base + op.hash_group.value();
      if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Writing)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t k_pos = caps;
      SetCap4(k_pos, h, CapabilityState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, h, CapabilityState::Exhausted);
      return JumpOrMerge(op.empty_target.value());
    }
    case InstructionKind::ReadHashGroupField: {
      const auto& op = InstructionGet<ReadHashGroupFieldInstruction>(inst);
      if (op.hash_group.value() >= hash_group_count ||
          op.field >= hash_groups_ptr[op.hash_group.value()].output_field_count() ||
          !RegOk(op.output) ||
          GetCap4(caps, hash_group_base + op.hash_group.value()) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::NextHashGroup: {
      const auto& op = InstructionGet<NextHashGroupInstruction>(inst);
      if (op.hash_group.value() >= hash_group_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t h = hash_group_base + op.hash_group.value();
      if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
          !MergeEdge(op.next_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, h, CapabilityState::Exhausted);
      break;
    }
    case InstructionKind::CloseHashGroup: {
      const auto& op = InstructionGet<CloseHashGroupInstruction>(inst);
      if (op.hash_group.value() >= hash_group_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t h = hash_group_base + op.hash_group.value();
      if (GetCap4(caps, h) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, h, CapabilityState::Closed);
      break;
    }
    case InstructionKind::OpenRelation: {
      const std::size_t r = InstructionGet<OpenRelationInstruction>(inst).relation.value();
      if (r >= relation_count ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Closed))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, relation_base + r, CapabilityState::Writing);
      break;
    }
    case InstructionKind::InsertRelation: {
      const auto& op = InstructionGet<InsertRelationInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count || !IsValid(op.mode) || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if (((rdesc.relation_purpose == RelationPurpose::Materialized ||
            rdesc.relation_purpose == RelationPurpose::Queue ||
            rdesc.relation_purpose == RelationPurpose::OrderedLookup) &&
           op.mode != RelationInsertMode::KeepExisting) ||
          op.value_count != rdesc.field_count || !RangeOk(op.first_value, op.value_count) ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          !RelBorrowerOk(r, false, curs)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
      if ((regs & req) != req ||
          !MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps}, false))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      return JumpOrMerge(op.duplicate_target.value());
    }
    case InstructionKind::ContainsRelation: {
      const auto& op = InstructionGet<ContainsRelationInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count || pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if (rdesc.relation_purpose == RelationPurpose::Materialized ||
          rdesc.relation_purpose == RelationPurpose::Queue ||
          rdesc.relation_purpose == RelationPurpose::OrderedLookup ||
          op.key_count != rdesc.key_field_count || !RangeOk(op.first_key, op.key_count) ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if ((regs & req) != req ||
          !MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps}, false))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      return JumpOrMerge(op.found_target.value());
    }
    case InstructionKind::DeleteRelation: {
      const auto& op = InstructionGet<DeleteRelationInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if (rdesc.relation_purpose == RelationPurpose::Materialized ||
          rdesc.relation_purpose == RelationPurpose::Queue ||
          rdesc.relation_purpose == RelationPurpose::OrderedLookup ||
          op.key_count != rdesc.key_field_count || !RangeOk(op.first_key, op.key_count) ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
      if ((regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      break;
    }
    case InstructionKind::RewindRelation: {
      const auto& op = InstructionGet<RewindRelationInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count || relations_ptr[r].relation_purpose != RelationPurpose::Membership ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          pc + 1U >= n) [[unlikely]] {
        return FastStepAction::Fail;
      }
      std::uint64_t k_pos = caps;
      SetCap4(k_pos, relation_base + r, CapabilityState::Positioned);
      if (!MergeEdgeImpl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                         false)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, relation_base + r, CapabilityState::Exhausted);
      return JumpOrMerge(op.empty_target.value());
    }
    case InstructionKind::ReadRelationField: {
      const auto& op = InstructionGet<ReadRelationFieldInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count || relations_ptr[r].relation_purpose != RelationPurpose::Membership ||
          op.field >= relations_ptr[r].field_count || !RegOk(op.output) ||
          GetCap4(caps, relation_base + r) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      break;
    }
    case InstructionKind::NextRelation: {
      const auto& op = InstructionGet<NextRelationInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count || relations_ptr[r].relation_purpose != RelationPurpose::Membership ||
          GetCap4(caps, relation_base + r) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned) ||
          !MergeEdge(op.next_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, relation_base + r, CapabilityState::Exhausted);
      break;
    }
    case InstructionKind::PopRelation: {
      const auto& op = InstructionGet<PopRelationInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if (rdesc.relation_purpose != RelationPurpose::Queue ||
          op.output_count != rdesc.field_count + 1U - rdesc.key_field_count ||
          !RangeOk(op.first_output, op.output_count) ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          !MergeEdge(op.empty_target.value(),
                     FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= RegRangeMask(op.first_output.value(), op.output_count);
      break;
    }
    case InstructionKind::SealRelation: {
      const std::size_t r = InstructionGet<SealRelationInstruction>(inst).relation.value();
      if (r >= relation_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const auto purpose = relations_ptr[r].relation_purpose;
      if ((purpose != RelationPurpose::Lookup && purpose != RelationPurpose::OrderedLookup &&
           purpose != RelationPurpose::ReusableMembership &&
           purpose != RelationPurpose::ScopedMembership &&
           purpose != RelationPurpose::Materialized) ||
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
          !RelBorrowerOk(r, false, curs)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, relation_base + r, CapabilityState::LookupReady);
      break;
    }
    case InstructionKind::ResetRelation: {
      const std::size_t r = InstructionGet<ResetRelationInstruction>(inst).relation.value();
      if (r >= relation_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const auto purpose = relations_ptr[r].relation_purpose;
      if ((purpose == RelationPurpose::ReusableMembership ||
           purpose == RelationPurpose::ScopedMembership) &&
          GetCap4(caps, relation_base + r) != static_cast<std::uint8_t>(CapabilityState::Writing))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (!RelOpen(caps, r) || !RelBorrowerOk(r, true, curs)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, relation_base + r, CapabilityState::Writing);
      break;
    }
    case InstructionKind::CloseRelation: {
      const std::size_t r = InstructionGet<CloseRelationInstruction>(inst).relation.value();
      if (r >= relation_count || !RelOpen(caps, r) || !RelBorrowerOk(r, true, curs)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetCap4(caps, relation_base + r, CapabilityState::Closed);
      break;
    }
    case InstructionKind::ProbeRelationMembership: {
      const auto& op = InstructionGet<ProbeRelationMembershipInstruction>(inst);
      const std::size_t r = op.relation.value();
      if (r >= relation_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const OrderingRecordDescriptor& rdesc = relations_ptr[r];
      if ((rdesc.relation_purpose != RelationPurpose::ReusableMembership &&
           rdesc.relation_purpose != RelationPurpose::ScopedMembership) ||
          (!rdesc.track_nulls && op.missing_target != op.null_target) || !RegOk(op.key) ||
          GetCap4(caps, relation_base + r) !=
              static_cast<std::uint8_t>(CapabilityState::LookupReady) ||
          (regs & (std::uint64_t{1} << op.key.value())) == 0ULL) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const FastPackedState out{.regs = regs, .curs = curs, .caps = caps};
      if (!MergeEdge(op.found_target.value(), out) || !MergeEdge(op.missing_target.value(), out) ||
          !MergeEdge(op.null_target.value(), out)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      return FastStepAction::Stop;
    }
    default:
      return FastStepAction::Fail;
  }
  return FastStepAction::Fallthrough;
}

FastStepAction FastVerifyRunner::StepAggregate(const Instruction& inst,
                                               InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::OpenAggregate: {
      const auto& op = InstructionGet<OpenAggregateInstruction>(inst);
      if (op.aggregate.value() >= agg_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t a = agg_base + op.aggregate.value();
      if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Closed))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetAggCap4(caps, a, AggregateCapabilityState::Accumulating);
      break;
    }
    case InstructionKind::StepAggregate: {
      const auto& op = InstructionGet<StepAggregateInstruction>(inst);
      if (op.aggregate.value() >= agg_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::uint32_t arg_cnt = aggs_ptr[op.aggregate.value()].argument_count;
      if (!RangeOk(op.first_argument, arg_cnt) ||
          (op.effect_output.has_value() && !RegOk(*op.effect_output))) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t a = agg_base + op.aggregate.value();
      const std::uint64_t req = RegRangeMask(op.first_argument.value(), arg_cnt);
      if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating) ||
          (regs & req) != req) [[unlikely]] {
        return FastStepAction::Fail;
      }
      if (op.effect_output.has_value()) {
        regs |= (std::uint64_t{1} << op.effect_output->value());
      }
      break;
    }
    case InstructionKind::FinalizeAggregate: {
      const auto& op = InstructionGet<FinalizeAggregateInstruction>(inst);
      if (op.aggregate.value() >= agg_count || !RegOk(op.output)) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t a = agg_base + op.aggregate.value();
      if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      regs |= (std::uint64_t{1} << op.output.value());
      SetAggCap4(caps, a, AggregateCapabilityState::Finalized);
      break;
    }
    case InstructionKind::ResetAggregate: {
      const auto& op = InstructionGet<ResetAggregateInstruction>(inst);
      if (op.aggregate.value() >= agg_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t a = agg_base + op.aggregate.value();
      if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Finalized))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetAggCap4(caps, a, AggregateCapabilityState::Accumulating);
      break;
    }
    case InstructionKind::CloseAggregate: {
      const auto& op = InstructionGet<CloseAggregateInstruction>(inst);
      if (op.aggregate.value() >= agg_count) [[unlikely]] {
        return FastStepAction::Fail;
      }
      const std::size_t a = agg_base + op.aggregate.value();
      if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Finalized))
          [[unlikely]] {
        return FastStepAction::Fail;
      }
      SetAggCap4(caps, a, AggregateCapabilityState::Closed);
      break;
    }
    default:
      return FastStepAction::Fail;
  }
  return FastStepAction::Fallthrough;
}

FastStepAction FastVerifyRunner::StepInstruction(const Instruction& inst) noexcept {
  const InstructionKind kind = InstructionKindOf(inst);
  switch (kind) {
    case InstructionKind::Halt:
    case InstructionKind::LoadConstant:
    case InstructionKind::LoadParameter:
    case InstructionKind::Copy:
    case InstructionKind::Move:
    case InstructionKind::Unary:
    case InstructionKind::Binary:
    case InstructionKind::ApplyAffinity:
    case InstructionKind::MustBeInteger:
    case InstructionKind::RealAffinity:
    case InstructionKind::RealStorageAffinity:
    case InstructionKind::Cast:
    case InstructionKind::Compare:
    case InstructionKind::CompareRecords:
    case InstructionKind::CallScalar:
    case InstructionKind::CallColumnScalar:
    case InstructionKind::EncodeRecord:
    case InstructionKind::Jump:
    case InstructionKind::JumpIf:
    case InstructionKind::Once:
    case InstructionKind::ResultRow:
    case InstructionKind::CurrentTime:
      return StepScalarAndControl(inst, kind);
    case InstructionKind::OpenRead:
    case InstructionKind::Close:
    case InstructionKind::NullRow:
    case InstructionKind::Rewind:
    case InstructionKind::Last:
    case InstructionKind::Next:
    case InstructionKind::Previous:
    case InstructionKind::SeekRowId:
    case InstructionKind::SeekTableRowId:
    case InstructionKind::SeekIndex:
    case InstructionKind::CheckIndexRange:
    case InstructionKind::SeekRelationPrefix:
    case InstructionKind::NextRelationPrefix:
    case InstructionKind::ReadField:
    case InstructionKind::ReadRowId:
      return StepCursor(inst, kind);
    case InstructionKind::OpenSorter:
    case InstructionKind::InsertSorter:
    case InstructionKind::InsertEncodedSorter:
    case InstructionKind::RewindSorter:
    case InstructionKind::ReadSorterField:
    case InstructionKind::NextSorter:
    case InstructionKind::ResetSorter:
    case InstructionKind::CloseSorter:
    case InstructionKind::OpenTopN:
    case InstructionKind::CheckTopN:
    case InstructionKind::InsertTopN:
    case InstructionKind::InsertEncodedTopN:
    case InstructionKind::RewindTopN:
    case InstructionKind::ReadTopNField:
    case InstructionKind::NextTopN:
    case InstructionKind::ResetTopN:
    case InstructionKind::CloseTopN:
      return StepSorterAndTopN(inst, kind);
    case InstructionKind::OpenHashGroup:
    case InstructionKind::StepHashGroup:
    case InstructionKind::RewindHashGroup:
    case InstructionKind::ReadHashGroupField:
    case InstructionKind::NextHashGroup:
    case InstructionKind::CloseHashGroup:
    case InstructionKind::OpenRelation:
    case InstructionKind::InsertRelation:
    case InstructionKind::ContainsRelation:
    case InstructionKind::DeleteRelation:
    case InstructionKind::RewindRelation:
    case InstructionKind::ReadRelationField:
    case InstructionKind::NextRelation:
    case InstructionKind::PopRelation:
    case InstructionKind::SealRelation:
    case InstructionKind::ResetRelation:
    case InstructionKind::CloseRelation:
    case InstructionKind::ProbeRelationMembership:
      return StepHashGroupAndRelation(inst, kind);
    case InstructionKind::OpenAggregate:
    case InstructionKind::StepAggregate:
    case InstructionKind::FinalizeAggregate:
    case InstructionKind::ResetAggregate:
    case InstructionKind::CloseAggregate:
      return StepAggregate(inst, kind);
    default:
      return FastStepAction::Fail;
  }
}

bool FastVerifyRunner::Run(ProgramAnalysis& analysis_out) {
  std::memset(pc_flags, 0, n);
  if (has_known_targets) {
    pc_flags[0] = static_cast<std::uint8_t>(kFlagKnownTarget);
    for (const std::size_t addr : bound_label_addresses) {
      if (addr < n) [[likely]] {
        pc_flags[addr] = static_cast<std::uint8_t>(kFlagKnownTarget);
      }
    }
  }

  state_ptr[0] = FastPackedState{.regs = 0ULL, .curs = 0ULL, .caps = 0ULL};
  pc_flags[0] = static_cast<std::uint8_t>(static_cast<unsigned int>(pc_flags[0]) | kFlagReachable |
                                          kFlagQueued | kFlagJumpTarget);
  reachable_count = 1U;
  worklist_size = 1U;
  wl_ptr[0] = 0U;

  if (read_cursor_count != 0U &&
      (!peek_is_write || (read_cursor_count == 1U && !input.write_cursors.empty()))) {
    for (std::size_t i = 0U; i < read_cursor_count; ++i) {
      if (cursors_ptr[i].database_index == 0U &&
          cursors_ptr[i].storage == CursorStorageKind::RowIdTable) {
        peek_mask |= (std::uint64_t{1} << i);
      }
    }
  }

  while (worklist_size > 0U) {
    pc = wl_ptr[--worklist_size];
    pc_flags[pc] =
        static_cast<std::uint8_t>(static_cast<unsigned int>(pc_flags[pc]) & ~kFlagQueued);
    regs = state_ptr[pc].regs;
    curs = state_ptr[pc].curs;
    caps = state_ptr[pc].caps;

    while (true) {
      const FastStepAction action = StepInstruction(insns[pc]);
      if (action == FastStepAction::Fail) [[unlikely]] {
        return false;
      }
      if (action == FastStepAction::Continue) {
        continue;
      }
      if (action == FastStepAction::Stop) {
        break;
      }
      const std::size_t next_pc = pc + 1U;
      if (next_pc >= n) [[unlikely]] {
        return false;
      }
      const unsigned int nf = pc_flags[next_pc];
      if (nf == 0U && has_known_targets) [[likely]] {
        if (edge_words > remaining_edge_words) [[unlikely]] {
          return false;
        }
        remaining_edge_words -= edge_words;
        pc_flags[next_pc] = static_cast<std::uint8_t>(kFlagReachable);
        ++reachable_count;
        pc = next_pc;
        continue;
      }
      if ((nf & kFlagReachable) == 0U) [[likely]] {
        if (edge_words > remaining_edge_words) [[unlikely]] {
          return false;
        }
        remaining_edge_words -= edge_words;
        pc_flags[next_pc] = static_cast<std::uint8_t>(nf | kFlagReachable);
        ++reachable_count;
        state_ptr[next_pc] = FastPackedState{.regs = regs, .curs = curs, .caps = caps};
        pc = next_pc;
        continue;
      }
      if ((nf & kFlagJumpTarget) == 0U) {
        if (has_known_targets && (nf & kFlagKnownTarget) == 0U) {
          return false;
        }
        FastPackedState& existing = state_ptr[next_pc];
        if (edge_words > remaining_edge_words || existing.curs != curs || existing.caps != caps)
            [[unlikely]] {
          return false;
        }
        remaining_edge_words -= edge_words;
        pc_flags[next_pc] = static_cast<std::uint8_t>(nf | kFlagRevisited);
        existing.regs &= regs;
        pc = next_pc;
        continue;
      }
      if (!MergeEdgeImpl(next_pc, FastPackedState{.regs = regs, .curs = curs, .caps = caps}, false))
          [[unlikely]] {
        return false;
      }
      break;
    }
  }

  if (reachable_count != n) [[unlikely]] {
    return false;
  }

  if (cfg.has_relation_borrowers) {
    analysis_out.relation_borrowers.resize(relation_count);
    for (std::size_t r = 0U; r < relation_count; ++r) {
      if (cfg.relation_borrower_cursor[r] != FastDataflowConfig::kNoBorrower) {
        analysis_out.relation_borrowers[r] = CursorId{cfg.relation_borrower_cursor[r]};
      }
    }
  }
  analysis_out.metrics = ProgramVerificationMetrics{
      .owned_bytes = cfg.owned_bytes,
      .analysis_words = cfg.analysis_words,
      .processed_edge_words = limits.maximum_analysis_edge_words - remaining_edge_words,
      .reachable_instruction_count = reachable_count,
      .maximum_subroutine_depth = 0U,
  };
  analysis_out.execution_summary = ProgramExecutionSummary{
      .peek_single_row_cursor_mask = peek_mask,
      .compare_collation_mask = compare_collation_mask,
      .max_constant_bytes = 0U,
      .instruction_summary_valid = true,
      .compare_collation_overflow = compare_collation_overflow,
      .has_scalar_calls = has_scalar_calls,
      .has_max_constant_bytes = false,
  };
  return true;
}

// Single-pass operand validation + 3-register {regs, curs, caps} dataflow analysis.
// Every reachable instruction is validated before use and executed at most once; any failure,
// unreachable instruction, or post-execution register-set shrink falls back to the canonical
// CheckInstructions + AnalyzeProgram path so error diagnostics and processed_edge_words remain
// bit-for-bit identical.
[[nodiscard]] bool RunSinglePassVerifyAndDataflowFast(
    const ProgramInput& input, const ProgramLimits& limits, const FastDataflowConfig& cfg,
    std::span<FastPackedState> states, std::span<std::uint16_t> worklist,
    std::span<const std::size_t> bound_label_addresses, bool has_known_targets,
    ProgramAnalysis& analysis_out) {
  const std::size_t n = input.instructions.size();
  if (n > kMaxFastInstructions || states.size() < n || worklist.size() < n) [[unlikely]] {
    return false;
  }
  FastVerifyRunner runner(input, limits, cfg, states, worklist, bound_label_addresses,
                          has_known_targets);
  return runner.Run(analysis_out);
}

[[nodiscard]] bool RunSinglePassVerifyLarge256(const ProgramInput& input,
                                               const ProgramLimits& limits,
                                               const FastDataflowConfig& cfg,
                                               std::span<const std::size_t> bound_label_addresses,
                                               bool has_bound_label_addresses,
                                               ProgramAnalysis& out) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<FastPackedState, kMaxFastInstructions> states;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint16_t, kMaxFastInstructions> worklist;
  return RunSinglePassVerifyAndDataflowFast(input, limits, cfg, states, worklist,
                                            bound_label_addresses, has_bound_label_addresses, out);
}

}  // namespace

bool TryVerifyAndAnalyzeSingleScopeFast(const ProgramInput& input, const ProgramLimits& limits,
                                        std::size_t owned_bytes, ProgramAnalysis& out,
                                        std::span<const std::size_t> bound_label_addresses,
                                        bool has_bound_label_addresses) {
  const std::size_t n = input.instructions.size();
  if (n == 0U || n > kMaxFastInstructions || !input.subroutines.empty() ||
      !input.coroutines.empty() || !input.windows.empty() || !input.conflict_deletes.empty() ||
      input.register_count > 64U) {
    return false;
  }
  const std::size_t read_cursor_count = input.cursors.size();
  const std::size_t write_cursor_count = input.write_cursors.size();
  const std::size_t storage_cursor_count = read_cursor_count + write_cursor_count;
  if (storage_cursor_count > 32U) {
    return false;
  }
  const std::size_t sorter_count = input.sorters.size();
  const std::size_t top_n_count = input.top_ns.size();
  const std::size_t relation_count = input.relations.size();
  const std::size_t hash_group_count = input.hash_groups.size();
  const std::size_t hash_join_count = input.hash_joins.size();
  const std::size_t agg_count = input.aggregates.size();
  if (hash_join_count != 0U) {
    return false;
  }
  const std::size_t total_caps =
      sorter_count + top_n_count + relation_count + hash_group_count + agg_count;
  if (total_caps > 16U) {
    return false;
  }
  bool has_relation_borrowers = false;
  std::array<std::uint8_t, 16U> relation_borrower_cursor{};
  if (relation_count != 0U) {
    relation_borrower_cursor.fill(FastDataflowConfig::kNoBorrower);
  }
  const ReadCursorDescriptor* const cursors_ptr = input.cursors.data();
  for (std::size_t i = 0U; i < read_cursor_count; ++i) {
    const ReadCursorDescriptor& cursor = cursors_ptr[i];
    if (IsEphemeralCursor(cursor.storage)) {
      has_relation_borrowers = true;
      if (!cursor.relation.has_value() || cursor.relation->value() >= relation_count) {
        return false;
      }
      std::uint8_t& slot = relation_borrower_cursor.data()[cursor.relation->value()];
      if (slot != FastDataflowConfig::kNoBorrower) {
        return false;
      }
      slot = static_cast<std::uint8_t>(i);
    } else if (cursor.relation.has_value()) {
      return false;
    }
  }
  const std::size_t top_n_base = sorter_count;
  const std::size_t relation_base = top_n_base + top_n_count;
  const std::size_t hash_group_base = relation_base + relation_count;
  const std::size_t agg_base = hash_group_base + hash_group_count;

  const std::size_t reg_words = CeilingDivide(input.register_count, kBitsPerWord);
  const std::size_t cur_words = CeilingDivide(storage_cursor_count, kCursorsPerWord);
  const std::size_t cap_words = CeilingDivide(total_caps, kCapabilitiesPerWord);
  const std::size_t state_words = reg_words + cur_words + cap_words;
  const std::size_t instruction_words = CeilingDivide(n, kBitsPerWord);
  const std::size_t borrower_bytes =
      has_relation_borrowers ? (relation_count * sizeof(std::optional<CursorId>)) : 0U;
  const std::size_t analysis_words = (n * state_words) + (instruction_words * 3U) +
                                     CeilingDivide(n, 2U) + state_words +
                                     CeilingDivide(borrower_bytes, sizeof(std::uint64_t));
  if (analysis_words > limits.maximum_analysis_words) {
    return false;
  }

  const FastDataflowConfig cfg{
      .owned_bytes = owned_bytes,
      .analysis_words = analysis_words,
      .state_words = state_words,
      .top_n_base = top_n_base,
      .relation_base = relation_base,
      .hash_group_base = hash_group_base,
      .agg_base = agg_base,
      .agg_count = agg_count,
      .has_relation_borrowers = has_relation_borrowers,
      .relation_borrower_cursor = relation_borrower_cursor,
  };
  if (n <= 64U) [[likely]] {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<FastPackedState, 64U> states;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<std::uint16_t, 64U> worklist;
    return RunSinglePassVerifyAndDataflowFast(input, limits, cfg, states, worklist,
                                              bound_label_addresses, has_bound_label_addresses,
                                              out);
  }
  return RunSinglePassVerifyLarge256(input, limits, cfg, bound_label_addresses,
                                     has_bound_label_addresses, out);
}

}  // namespace modern_sqlite::bytecode_detail
