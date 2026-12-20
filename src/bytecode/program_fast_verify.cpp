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
  const Instruction* const insns = input.instructions.data();
  const std::size_t n = input.instructions.size();
  if (n > kMaxFastInstructions || states.size() < n || worklist.size() < n) [[unlikely]] {
    return false;
  }
  FastPackedState* const state_ptr = states.data();
  std::uint16_t* const wl_ptr = worklist.data();
  const ReadCursorDescriptor* const cursors_ptr = input.cursors.data();
  const OrderingRecordDescriptor* const sorters_ptr = input.sorters.data();
  const OrderingRecordDescriptor* const top_ns_ptr = input.top_ns.data();
  const OrderingRecordDescriptor* const relations_ptr = input.relations.data();
  const HashGroupDescriptor* const hash_groups_ptr = input.hash_groups.data();
  const RecordComparisonDescriptor* const cmps_ptr = input.record_comparisons.data();
  const AggregateDescriptor* const aggs_ptr = input.aggregates.data();
  const std::uint32_t reg_count = input.register_count;
  const std::uint32_t param_count = input.parameter_count;
  const std::size_t const_count = input.constants.size();
  const std::size_t sym_count = input.symbols.size();
  const std::size_t read_cursor_count = input.cursors.size();
  const std::size_t sorter_count = input.sorters.size();
  const std::size_t top_n_count = input.top_ns.size();
  const std::size_t relation_count = input.relations.size();
  const std::size_t hash_group_count = input.hash_groups.size();
  const std::size_t cmp_count = input.record_comparisons.size();
  const std::size_t res_col_count = input.result_columns.size();
  const std::size_t top_n_base = cfg.top_n_base;
  const std::size_t relation_base = cfg.relation_base;
  const std::size_t hash_group_base = cfg.hash_group_base;
  const std::size_t agg_base = cfg.agg_base;
  const std::size_t agg_count = cfg.agg_count;

  const auto rel_open = [&](std::uint64_t cap_bits, std::size_t r) noexcept -> bool {
    const std::uint8_t st = GetCap4(cap_bits, relation_base + r);
    return st != static_cast<std::uint8_t>(CapabilityState::Closed) &&
           st != static_cast<std::uint8_t>(CapabilityState::MembershipMaybeReady);
  };
  const auto rel_borrower_ok = [&](std::size_t r, bool require_closed,
                                   std::uint64_t cur_bits) noexcept -> bool {
    if (!cfg.has_relation_borrowers) {
      return true;
    }
    const std::uint8_t b = cfg.relation_borrower_cursor.data()[r];
    if (b == FastDataflowConfig::kNoBorrower) {
      return true;
    }
    const CursorState actual = GetCur2(cur_bits, b);
    return require_closed ? actual == CursorState::Closed : actual != CursorState::Positioned;
  };

  const auto reg_ok = [reg_count](RegisterId r) noexcept -> bool { return r.value() < reg_count; };
  const auto range_ok = [reg_count](RegisterId first, std::uint32_t count) noexcept -> bool {
    return first.value() <= reg_count && count <= reg_count - first.value();
  };

  constexpr unsigned int kFlagReachable = 1U << 0U;
  constexpr unsigned int kFlagQueued = 1U << 1U;
  constexpr unsigned int kFlagJumpTarget = 1U << 2U;
  constexpr unsigned int kFlagRevisited = 1U << 3U;
  constexpr unsigned int kFlagKnownTarget = 1U << 4U;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint8_t, kMaxFastInstructions> pc_flags_buf;
  std::uint8_t* const pc_flags = pc_flags_buf.data();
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
  std::size_t reachable_count = 1U;
  std::size_t worklist_size = 1U;
  wl_ptr[0] = 0U;

  const std::size_t edge_words = std::max<std::size_t>(cfg.state_words, 1U);
  std::size_t remaining_edge_words = limits.maximum_analysis_edge_words;

  const bool peek_is_write =
      input.transaction_access == ProgramTransactionAccess::Write || !input.write_cursors.empty();
  std::uint64_t peek_mask = 0U;
  if (read_cursor_count != 0U &&
      (!peek_is_write || (read_cursor_count == 1U && !input.write_cursors.empty()))) {
    for (std::size_t i = 0U; i < read_cursor_count; ++i) {
      if (cursors_ptr[i].database_index == 0U &&
          cursors_ptr[i].storage == CursorStorageKind::RowIdTable) {
        peek_mask |= (std::uint64_t{1} << i);
      }
    }
  }
  std::uint64_t compare_collation_mask = 0U;
  bool compare_collation_overflow = false;
  bool has_scalar_calls = false;

  const auto merge_edge_impl = [&](std::size_t target, FastPackedState incoming,
                                   bool is_jump) noexcept -> bool {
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
  };
  const auto merge_edge = [&](std::size_t target, FastPackedState incoming) noexcept -> bool {
    return merge_edge_impl(target, incoming, true);
  };

  while (worklist_size > 0U) {
    std::size_t pc = wl_ptr[--worklist_size];
    pc_flags[pc] =
        static_cast<std::uint8_t>(static_cast<unsigned int>(pc_flags[pc]) & ~kFlagQueued);
    std::uint64_t regs = state_ptr[pc].regs;
    std::uint64_t curs = state_ptr[pc].curs;
    std::uint64_t caps = state_ptr[pc].caps;

    const auto jump_or_merge = [&](std::size_t target) noexcept -> int {
      if (target >= n || edge_words > remaining_edge_words) [[unlikely]] {
        return -1;
      }
      std::uint8_t& flags = pc_flags[target];
      const unsigned int fv = flags;
      if (has_known_targets && (fv & kFlagKnownTarget) == 0U) [[unlikely]] {
        return -1;
      }
      if ((fv & kFlagReachable) == 0U) {
        flags = static_cast<std::uint8_t>(fv | kFlagJumpTarget | kFlagReachable);
        ++reachable_count;
        remaining_edge_words -= edge_words;
        state_ptr[target] = FastPackedState{.regs = regs, .curs = curs, .caps = caps};
        pc = target;
        return 1;
      }
      return merge_edge(target, FastPackedState{.regs = regs, .curs = curs, .caps = caps}) ? 0 : -1;
    };

    while (true) {
      const Instruction& inst = insns[pc];
      bool fallthrough = true;

      switch (InstructionKindOf(inst)) {
        case InstructionKind::Halt: {
          if (agg_count != 0U) {
            for (std::size_t a = 0U; a < agg_count; ++a) {
              if (GetCap4(caps, agg_base + a) ==
                  static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating)) {
                return false;
              }
            }
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::LoadConstant: {
          const auto& op = InstructionGet<LoadConstantInstruction>(inst);
          if (op.constant.value() >= const_count || !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::LoadParameter: {
          const auto& op = InstructionGet<LoadParameterInstruction>(inst);
          if (op.parameter.value() >= param_count || !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Copy: {
          const auto& op = InstructionGet<CopyInstruction>(inst);
          if (!reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Move: {
          const auto& op = InstructionGet<MoveInstruction>(inst);
          if (op.count == 0U || !range_ok(op.first_input, op.count) ||
              !range_ok(op.first_output, op.count) ||
              (op.first_input.value() < op.first_output.value() + op.count &&
               op.first_output.value() < op.first_input.value() + op.count)) [[unlikely]] {
            return false;
          }
          const std::uint64_t in_mask = RegRangeMask(op.first_input.value(), op.count);
          if ((regs & in_mask) != in_mask) [[unlikely]] {
            return false;
          }
          regs |= RegRangeMask(op.first_output.value(), op.count);
          break;
        }
        case InstructionKind::Unary: {
          const auto& op = InstructionGet<UnaryInstruction>(inst);
          if (!IsValid(op.operation) || !reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Binary: {
          const auto& op = InstructionGet<BinaryInstruction>(inst);
          if (!IsValid(op.operation) || !reg_ok(op.left) || !reg_ok(op.right) || !reg_ok(op.output))
              [[unlikely]] {
            return false;
          }
          const std::uint64_t req =
              (std::uint64_t{1} << op.left.value()) | (std::uint64_t{1} << op.right.value());
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::ApplyAffinity: {
          const auto& op = InstructionGet<ApplyAffinityInstruction>(inst);
          if (!IsValid(op.affinity) || !reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::MustBeInteger: {
          const auto& op = InstructionGet<MustBeIntegerInstruction>(inst);
          if (!reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::RealAffinity: {
          const auto& op = InstructionGet<RealAffinityInstruction>(inst);
          if (!reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::RealStorageAffinity: {
          const auto& op = InstructionGet<RealStorageAffinityInstruction>(inst);
          if (!reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Cast: {
          const auto& op = InstructionGet<CastInstruction>(inst);
          if (!IsValid(op.target) || !reg_ok(op.input) || !reg_ok(op.output) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Compare: {
          const auto& op = InstructionGet<CompareInstruction>(inst);
          if (!IsValid(op.comparison) || !IsValid(op.affinity) ||
              op.collation.value() >= sym_count || !reg_ok(op.left) || !reg_ok(op.right) ||
              !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          if (op.collation.value() < 64U) [[likely]] {
            compare_collation_mask |= (std::uint64_t{1} << op.collation.value());
          } else {
            compare_collation_overflow = true;
          }
          const std::uint64_t req =
              (std::uint64_t{1} << op.left.value()) | (std::uint64_t{1} << op.right.value());
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::CompareRecords: {
          const auto& op = InstructionGet<CompareRecordsInstruction>(inst);
          if (op.comparison.value() >= cmp_count) [[unlikely]] {
            return false;
          }
          const RecordComparisonDescriptor& cmp_desc = cmps_ptr[op.comparison.value()];
          if (!range_ok(op.left_first, cmp_desc.field_count) ||
              !range_ok(op.right_first, cmp_desc.field_count) || !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          const auto& keys = cmp_desc.key_columns;
          if (keys.size() > remaining_edge_words) [[unlikely]] {
            return false;
          }
          remaining_edge_words -= keys.size();
          for (const RecordComparisonColumnMetadata& key : keys) {
            const std::uint64_t req =
                (std::uint64_t{1} << (op.left_first.value() + key.field_index)) |
                (std::uint64_t{1} << (op.right_first.value() + key.field_index));
            if ((regs & req) != req) [[unlikely]] {
              return false;
            }
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::CallScalar: {
          const auto& op = InstructionGet<CallScalarInstruction>(inst);
          if (op.function.value() >= sym_count || op.collation.value() >= sym_count ||
              !range_ok(op.first_argument, op.argument_count) || !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          has_scalar_calls = true;
          const std::uint64_t req = RegRangeMask(op.first_argument.value(), op.argument_count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::CallColumnScalar: {
          const auto& op = InstructionGet<CallColumnScalarInstruction>(inst);
          if (op.cursor.value() >= read_cursor_count ||
              op.field.value() >= cursors_ptr[op.cursor.value()].fields.size() ||
              op.function.value() >= sym_count || !reg_ok(op.argument) || !reg_ok(op.output) ||
              GetCur2(curs, op.cursor.value()) != CursorState::Positioned) [[unlikely]] {
            return false;
          }
          has_scalar_calls = true;
          regs |=
              (std::uint64_t{1} << op.output.value()) | (std::uint64_t{1} << op.argument.value());
          break;
        }
        case InstructionKind::EncodeRecord: {
          const auto& op = InstructionGet<EncodeRecordInstruction>(inst);
          if (op.value_count == 0U || !range_ok(op.first_value, op.value_count) ||
              !reg_ok(op.output) ||
              (op.output.value() >= op.first_value.value() &&
               op.output.value() - op.first_value.value() < op.value_count)) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Jump: {
          const int j = jump_or_merge(InstructionGet<JumpInstruction>(inst).target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::JumpIf: {
          const auto& op = InstructionGet<JumpIfInstruction>(inst);
          if (!IsValid(op.condition) || !reg_ok(op.input) ||
              (regs & (std::uint64_t{1} << op.input.value())) == 0ULL ||
              !merge_edge(op.target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::Once: {
          const auto& op = InstructionGet<OnceInstruction>(inst);
          if (op.site.value() >= input.once_site_count ||
              !merge_edge(op.already_seen_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::ResultRow: {
          const auto& op = InstructionGet<ResultRowInstruction>(inst);
          if (input.statement_kind != ProgramStatementKind::Select || op.count != res_col_count ||
              !range_ok(op.first, op.count)) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first.value(), op.count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::OpenRead: {
          const std::size_t c = InstructionGet<OpenReadCursorInstruction>(inst).cursor.value();
          if (c >= read_cursor_count || GetCur2(curs, c) != CursorState::Closed) [[unlikely]] {
            return false;
          }
          if (const auto rel = cursors_ptr[c].relation; rel.has_value()) {
            if (!rel_open(caps, rel->value())) [[unlikely]] {
              return false;
            }
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          break;
        }
        case InstructionKind::Close: {
          const std::size_t c = InstructionGet<CloseCursorInstruction>(inst).cursor.value();
          if (c >= read_cursor_count || GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Closed);
          break;
        }
        case InstructionKind::NullRow: {
          const auto& op = InstructionGet<NullRowInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
            return false;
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
            return false;
          }
          if (cursors_ptr[c].storage == CursorStorageKind::EphemeralTable) {
            if (const auto rel = cursors_ptr[c].relation;
                rel.has_value() && GetCap4(caps, relation_base + rel->value()) !=
                                       static_cast<std::uint8_t>(CapabilityState::LookupReady))
                [[unlikely]] {
              return false;
            }
          }
          peek_mask &= ~(std::uint64_t{1} << c);
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          const int j = jump_or_merge(op.empty_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::Last: {
          const auto& op = InstructionGet<LastInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || cursors_ptr[c].storage == CursorStorageKind::VirtualTable ||
              cursors_ptr[c].storage == CursorStorageKind::EphemeralIndex ||
              GetCur2(curs, c) == CursorState::Closed || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          if (cursors_ptr[c].storage == CursorStorageKind::EphemeralTable) {
            if (const auto rel = cursors_ptr[c].relation;
                rel.has_value() && GetCap4(caps, relation_base + rel->value()) !=
                                       static_cast<std::uint8_t>(CapabilityState::LookupReady))
                [[unlikely]] {
              return false;
            }
          }
          peek_mask &= ~(std::uint64_t{1} << c);
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          const int j = jump_or_merge(op.empty_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::Next: {
          const auto& op = InstructionGet<NextInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
            return false;
          }
          const ReadCursorDescriptor& cdesc = cursors_ptr[c];
          if (cdesc.storage == CursorStorageKind::EphemeralIndex) {
            if (!cdesc.relation.has_value() ||
                relations_ptr[cdesc.relation->value()].relation_purpose !=
                    RelationPurpose::OrderedLookup ||
                GetCap4(caps, relation_base + cdesc.relation->value()) !=
                    static_cast<std::uint8_t>(CapabilityState::LookupReady)) [[unlikely]] {
              return false;
            }
          } else if (cdesc.storage == CursorStorageKind::EphemeralTable &&
                     cdesc.relation.has_value() &&
                     GetCap4(caps, relation_base + cdesc.relation->value()) !=
                         static_cast<std::uint8_t>(CapabilityState::LookupReady)) [[unlikely]] {
            return false;
          }
          if (!merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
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
            return false;
          }
          if (cursors_ptr[c].storage == CursorStorageKind::EphemeralTable) {
            if (const auto rel = cursors_ptr[c].relation;
                rel.has_value() && GetCap4(caps, relation_base + rel->value()) !=
                                       static_cast<std::uint8_t>(CapabilityState::LookupReady))
                [[unlikely]] {
              return false;
            }
          }
          if (!merge_edge(op.previous_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          peek_mask &= ~(std::uint64_t{1} << c);
          SetCur2(curs, c, CursorState::Unpositioned);
          break;
        }
        case InstructionKind::SeekRowId: {
          const auto& op = InstructionGet<SeekRowIdInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || !IsValid(op.mode) ||
              cursors_ptr[c].storage != CursorStorageKind::RowIdTable || !reg_ok(op.key) ||
              GetCur2(curs, c) == CursorState::Closed ||
              (regs & (std::uint64_t{1} << op.key.value())) == 0ULL || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          if (op.mode != RowIdSeekMode::Equal) {
            peek_mask &= ~(std::uint64_t{1} << c);
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          const int j = jump_or_merge(op.missing_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::SeekTableRowId: {
          const auto& op = InstructionGet<SeekTableRowIdInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
            return false;
          }
          if (peek_is_write || op.without_rowid_pk_count != 0U) {
            peek_mask &= ~(std::uint64_t{1} << c);
          }
          const ReadCursorDescriptor& desc = cursors_ptr[c];
          if (op.without_rowid_pk_count > 0U) {
            if (desc.storage != CursorStorageKind::Index ||
                op.without_rowid_pk_count != desc.index_key_field_count ||
                !range_ok(op.key, op.without_rowid_pk_count)) [[unlikely]] {
              return false;
            }
            const std::uint64_t req = RegRangeMask(op.key.value(), op.without_rowid_pk_count);
            if ((regs & req) != req) [[unlikely]] {
              return false;
            }
          } else {
            if (desc.storage != CursorStorageKind::RowIdTable || !reg_ok(op.key) ||
                (regs & (std::uint64_t{1} << op.key.value())) == 0ULL) [[unlikely]] {
              return false;
            }
          }
          SetCur2(curs, c, CursorState::Positioned);
          break;
        }
        case InstructionKind::SeekIndex: {
          const auto& op = InstructionGet<SeekIndexInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || !IsValid(op.mode) || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const ReadCursorDescriptor& desc = cursors_ptr[c];
          const bool ordered_ephemeral = desc.storage == CursorStorageKind::EphemeralIndex &&
                                         desc.relation.has_value() &&
                                         relations_ptr[desc.relation->value()].relation_purpose ==
                                             RelationPurpose::OrderedLookup;
          const std::size_t key_limit = ordered_ephemeral ? 1U : desc.index_columns.size();
          if ((desc.storage != CursorStorageKind::Index && !ordered_ephemeral) ||
              op.key_count == 0U || op.key_count > key_limit ||
              !range_ok(op.first_key, op.key_count) || GetCur2(curs, c) == CursorState::Closed)
              [[unlikely]] {
            return false;
          }
          if (ordered_ephemeral && GetCap4(caps, relation_base + desc.relation->value()) !=
                                       static_cast<std::uint8_t>(CapabilityState::LookupReady))
              [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          const int j = jump_or_merge(op.missing_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::CheckIndexRange: {
          const auto& op = InstructionGet<CheckIndexRangeInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || !IsValid(op.mode) || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const ReadCursorDescriptor& desc = cursors_ptr[c];
          const bool ordered_ephemeral = desc.storage == CursorStorageKind::EphemeralIndex &&
                                         desc.relation.has_value() &&
                                         relations_ptr[desc.relation->value()].relation_purpose ==
                                             RelationPurpose::OrderedLookup;
          const std::size_t key_limit = ordered_ephemeral ? 1U : desc.index_columns.size();
          if ((desc.storage != CursorStorageKind::Index && !ordered_ephemeral) ||
              op.key_count == 0U || op.key_count > key_limit ||
              !range_ok(op.first_key, op.key_count) || GetCur2(curs, c) != CursorState::Positioned)
              [[unlikely]] {
            return false;
          }
          if (ordered_ephemeral && GetCap4(caps, relation_base + desc.relation->value()) !=
                                       static_cast<std::uint8_t>(CapabilityState::LookupReady))
              [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if ((regs & req) != req ||
              !merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          const int j = jump_or_merge(op.end_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::SeekRelationPrefix: {
          const auto& op = InstructionGet<SeekRelationPrefixInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const ReadCursorDescriptor& desc = cursors_ptr[c];
          if (desc.storage != CursorStorageKind::EphemeralIndex || !desc.relation.has_value())
              [[unlikely]] {
            return false;
          }
          const std::size_t r = desc.relation->value();
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if (rdesc.relation_purpose == RelationPurpose::OrderedLookup || op.key_count == 0U ||
              op.key_count > rdesc.key_field_count || !range_ok(op.first_key, op.key_count) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::LookupReady) ||
              GetCur2(curs, c) == CursorState::Closed) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          const int j = jump_or_merge(op.missing_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::NextRelationPrefix: {
          const auto& op = InstructionGet<NextRelationPrefixInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count) [[unlikely]] {
            return false;
          }
          const ReadCursorDescriptor& desc = cursors_ptr[c];
          if (desc.storage != CursorStorageKind::EphemeralIndex || !desc.relation.has_value())
              [[unlikely]] {
            return false;
          }
          const std::size_t r = desc.relation->value();
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if (rdesc.relation_purpose == RelationPurpose::OrderedLookup || op.key_count == 0U ||
              op.key_count > rdesc.key_field_count || !range_ok(op.first_key, op.key_count) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::LookupReady) ||
              GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if ((regs & req) != req ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          break;
        }
        case InstructionKind::ReadField: {
          const auto& op = InstructionGet<ReadFieldInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || op.field.value() >= cursors_ptr[c].fields.size() ||
              (op.missing_value_affinity.has_value() && !IsValid(*op.missing_value_affinity)) ||
              !reg_ok(op.output) || GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::ReadRowId: {
          const auto& op = InstructionGet<ReadRowIdInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (c >= read_cursor_count || !reg_ok(op.output) ||
              GetCur2(curs, c) != CursorState::Positioned) [[unlikely]] {
            return false;
          }
          const CursorStorageKind st = cursors_ptr[c].storage;
          if (st != CursorStorageKind::RowIdTable && st != CursorStorageKind::EphemeralTable &&
              st != CursorStorageKind::VirtualTable) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::OpenSorter: {
          const std::size_t s = InstructionGet<OpenSorterInstruction>(inst).sorter.value();
          if (s >= sorter_count ||
              GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, s, CapabilityState::Writing);
          break;
        }
        case InstructionKind::InsertSorter: {
          const auto& op = InstructionGet<InsertSorterInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (s >= sorter_count || op.value_count != sorters_ptr[s].field_count ||
              !range_ok(op.first_value, op.value_count) ||
              GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing))
              [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::InsertEncodedSorter: {
          const auto& op = InstructionGet<InsertEncodedSorterInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (s >= sorter_count || !reg_ok(op.record) ||
              GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & (std::uint64_t{1} << op.record.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::RewindSorter: {
          const auto& op = InstructionGet<RewindSorterInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (s >= sorter_count || sorters_ptr[s].index_refill_cursor.has_value() ||
              GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              pc + 1U >= n) [[unlikely]] {
            return false;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, s, CapabilityState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                               false)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, s, CapabilityState::Exhausted);
          const int j = jump_or_merge(op.empty_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadSorterField: {
          const auto& op = InstructionGet<ReadSorterFieldInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (s >= sorter_count || op.field >= sorters_ptr[s].field_count || !reg_ok(op.output) ||
              GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Positioned))
              [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextSorter: {
          const auto& op = InstructionGet<NextSorterInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (s >= sorter_count ||
              GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          SetCap4(caps, s, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::ResetSorter: {
          const std::size_t s = InstructionGet<ResetSorterInstruction>(inst).sorter.value();
          if (s >= sorter_count || sorters_ptr[s].index_refill_cursor.has_value() ||
              GetCap4(caps, s) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, s, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CloseSorter: {
          const std::size_t s = InstructionGet<CloseSorterInstruction>(inst).sorter.value();
          if (s >= sorter_count ||
              GetCap4(caps, s) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, s, CapabilityState::Closed);
          break;
        }
        case InstructionKind::OpenTopN: {
          const auto& op = InstructionGet<OpenTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count || !reg_ok(op.bound)) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Closed) ||
              (regs & (std::uint64_t{1} << op.bound.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CheckTopN: {
          const auto& op = InstructionGet<CheckTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count ||
              op.key_count != top_ns_ptr[op.top_n.value()].key_field_count ||
              !range_ok(op.first_key, op.key_count) || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & req) != req) [[unlikely]] {
            return false;
          }
          std::uint64_t k_pend = caps;
          SetCap4(k_pend, t, CapabilityState::CandidatePending);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pend},
                               false)) [[unlikely]] {
            return false;
          }
          const int j = jump_or_merge(op.rejected_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::InsertTopN: {
          const auto& op = InstructionGet<InsertTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count ||
              op.value_count != top_ns_ptr[op.top_n.value()].field_count ||
              !range_ok(op.first_value, op.value_count)) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::CandidatePending) ||
              (regs & req) != req) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::InsertEncodedTopN: {
          const auto& op = InstructionGet<InsertEncodedTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count || !reg_ok(op.record)) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::CandidatePending) ||
              (regs & (std::uint64_t{1} << op.record.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::RewindTopN: {
          const auto& op = InstructionGet<RewindTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Writing))
              [[unlikely]] {
            return false;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, t, CapabilityState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                               false)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Exhausted);
          const int j = jump_or_merge(op.empty_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadTopNField: {
          const auto& op = InstructionGet<ReadTopNFieldInstruction>(inst);
          if (op.top_n.value() >= top_n_count ||
              op.field >= top_ns_ptr[op.top_n.value()].field_count || !reg_ok(op.output) ||
              GetCap4(caps, top_n_base + op.top_n.value()) !=
                  static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextTopN: {
          const auto& op = InstructionGet<NextTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::ResetTopN: {
          const auto& op = InstructionGet<ResetTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count ||
              (op.residual_bound.has_value() && !reg_ok(*op.residual_bound))) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) == static_cast<std::uint8_t>(CapabilityState::Closed) ||
              (op.residual_bound.has_value() &&
               (regs & (std::uint64_t{1} << op.residual_bound->value())) == 0ULL)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CloseTopN: {
          const auto& op = InstructionGet<CloseTopNInstruction>(inst);
          if (op.top_n.value() >= top_n_count) [[unlikely]] {
            return false;
          }
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, t, CapabilityState::Closed);
          break;
        }
        case InstructionKind::OpenHashGroup: {
          const auto& op = InstructionGet<OpenHashGroupInstruction>(inst);
          if (op.hash_group.value() >= hash_group_count) [[unlikely]] {
            return false;
          }
          const std::size_t h = hash_group_base + op.hash_group.value();
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, h, CapabilityState::Writing);
          break;
        }
        case InstructionKind::StepHashGroup: {
          const auto& op = InstructionGet<StepHashGroupInstruction>(inst);
          if (op.hash_group.value() >= hash_group_count ||
              op.value_count != hash_groups_ptr[op.hash_group.value()].step_value_count ||
              !range_ok(op.first_value, op.value_count)) [[unlikely]] {
            return false;
          }
          const std::size_t h = hash_group_base + op.hash_group.value();
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & req) != req) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::RewindHashGroup: {
          const auto& op = InstructionGet<RewindHashGroupInstruction>(inst);
          if (op.hash_group.value() >= hash_group_count || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const std::size_t h = hash_group_base + op.hash_group.value();
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Writing))
              [[unlikely]] {
            return false;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, h, CapabilityState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                               false)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, h, CapabilityState::Exhausted);
          const int j = jump_or_merge(op.empty_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadHashGroupField: {
          const auto& op = InstructionGet<ReadHashGroupFieldInstruction>(inst);
          if (op.hash_group.value() >= hash_group_count ||
              op.field >= hash_groups_ptr[op.hash_group.value()].output_field_count() ||
              !reg_ok(op.output) ||
              GetCap4(caps, hash_group_base + op.hash_group.value()) !=
                  static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextHashGroup: {
          const auto& op = InstructionGet<NextHashGroupInstruction>(inst);
          if (op.hash_group.value() >= hash_group_count) [[unlikely]] {
            return false;
          }
          const std::size_t h = hash_group_base + op.hash_group.value();
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          SetCap4(caps, h, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::CloseHashGroup: {
          const auto& op = InstructionGet<CloseHashGroupInstruction>(inst);
          if (op.hash_group.value() >= hash_group_count) [[unlikely]] {
            return false;
          }
          const std::size_t h = hash_group_base + op.hash_group.value();
          if (GetCap4(caps, h) == static_cast<std::uint8_t>(CapabilityState::Closed)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, h, CapabilityState::Closed);
          break;
        }
        case InstructionKind::OpenRelation: {
          const std::size_t r = InstructionGet<OpenRelationInstruction>(inst).relation.value();
          if (r >= relation_count || GetCap4(caps, relation_base + r) !=
                                         static_cast<std::uint8_t>(CapabilityState::Closed))
              [[unlikely]] {
            return false;
          }
          SetCap4(caps, relation_base + r, CapabilityState::Writing);
          break;
        }
        case InstructionKind::InsertRelation: {
          const auto& op = InstructionGet<InsertRelationInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count || !IsValid(op.mode) || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if (((rdesc.relation_purpose == RelationPurpose::Materialized ||
                rdesc.relation_purpose == RelationPurpose::Queue ||
                rdesc.relation_purpose == RelationPurpose::OrderedLookup) &&
               op.mode != RelationInsertMode::KeepExisting) ||
              op.value_count != rdesc.field_count || !range_ok(op.first_value, op.value_count) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing) ||
              !rel_borrower_ok(r, false, curs)) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if ((regs & req) != req ||
              !merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          const int j = jump_or_merge(op.duplicate_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ContainsRelation: {
          const auto& op = InstructionGet<ContainsRelationInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count || pc + 1U >= n) [[unlikely]] {
            return false;
          }
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if (rdesc.relation_purpose == RelationPurpose::Materialized ||
              rdesc.relation_purpose == RelationPurpose::Queue ||
              rdesc.relation_purpose == RelationPurpose::OrderedLookup ||
              op.key_count != rdesc.key_field_count || !range_ok(op.first_key, op.key_count) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing)) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if ((regs & req) != req ||
              !merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps},
                               false)) [[unlikely]] {
            return false;
          }
          const int j = jump_or_merge(op.found_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::DeleteRelation: {
          const auto& op = InstructionGet<DeleteRelationInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count) [[unlikely]] {
            return false;
          }
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if (rdesc.relation_purpose == RelationPurpose::Materialized ||
              rdesc.relation_purpose == RelationPurpose::Queue ||
              rdesc.relation_purpose == RelationPurpose::OrderedLookup ||
              op.key_count != rdesc.key_field_count || !range_ok(op.first_key, op.key_count) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing)) [[unlikely]] {
            return false;
          }
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if ((regs & req) != req) [[unlikely]] {
            return false;
          }
          break;
        }
        case InstructionKind::RewindRelation: {
          const auto& op = InstructionGet<RewindRelationInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count ||
              relations_ptr[r].relation_purpose != RelationPurpose::Membership ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing) ||
              pc + 1U >= n) [[unlikely]] {
            return false;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, relation_base + r, CapabilityState::Positioned);
          if (!merge_edge_impl(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos},
                               false)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, relation_base + r, CapabilityState::Exhausted);
          const int j = jump_or_merge(op.empty_target.value());
          if (j > 0) {
            continue;
          }
          if (j < 0) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadRelationField: {
          const auto& op = InstructionGet<ReadRelationFieldInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count ||
              relations_ptr[r].relation_purpose != RelationPurpose::Membership ||
              op.field >= relations_ptr[r].field_count || !reg_ok(op.output) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Positioned)) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextRelation: {
          const auto& op = InstructionGet<NextRelationInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count ||
              relations_ptr[r].relation_purpose != RelationPurpose::Membership ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          SetCap4(caps, relation_base + r, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::PopRelation: {
          const auto& op = InstructionGet<PopRelationInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count) [[unlikely]] {
            return false;
          }
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if (rdesc.relation_purpose != RelationPurpose::Queue ||
              op.output_count != rdesc.field_count + 1U - rdesc.key_field_count ||
              !range_ok(op.first_output, op.output_count) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing) ||
              !merge_edge(op.empty_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) [[unlikely]] {
            return false;
          }
          regs |= RegRangeMask(op.first_output.value(), op.output_count);
          break;
        }
        case InstructionKind::SealRelation: {
          const std::size_t r = InstructionGet<SealRelationInstruction>(inst).relation.value();
          if (r >= relation_count) [[unlikely]] {
            return false;
          }
          const auto purpose = relations_ptr[r].relation_purpose;
          if ((purpose != RelationPurpose::Lookup && purpose != RelationPurpose::OrderedLookup &&
               purpose != RelationPurpose::ReusableMembership &&
               purpose != RelationPurpose::ScopedMembership &&
               purpose != RelationPurpose::Materialized) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing) ||
              !rel_borrower_ok(r, false, curs)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, relation_base + r, CapabilityState::LookupReady);
          break;
        }
        case InstructionKind::ResetRelation: {
          const std::size_t r = InstructionGet<ResetRelationInstruction>(inst).relation.value();
          if (r >= relation_count) [[unlikely]] {
            return false;
          }
          const auto purpose = relations_ptr[r].relation_purpose;
          if ((purpose == RelationPurpose::ReusableMembership ||
               purpose == RelationPurpose::ScopedMembership) &&
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing)) [[unlikely]] {
            return false;
          }
          if (!rel_open(caps, r) || !rel_borrower_ok(r, true, curs)) [[unlikely]] {
            return false;
          }
          SetCap4(caps, relation_base + r, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CloseRelation: {
          const std::size_t r = InstructionGet<CloseRelationInstruction>(inst).relation.value();
          if (r >= relation_count || !rel_open(caps, r) || !rel_borrower_ok(r, true, curs))
              [[unlikely]] {
            return false;
          }
          SetCap4(caps, relation_base + r, CapabilityState::Closed);
          break;
        }
        case InstructionKind::ProbeRelationMembership: {
          const auto& op = InstructionGet<ProbeRelationMembershipInstruction>(inst);
          const std::size_t r = op.relation.value();
          if (r >= relation_count) [[unlikely]] {
            return false;
          }
          const OrderingRecordDescriptor& rdesc = relations_ptr[r];
          if ((rdesc.relation_purpose != RelationPurpose::ReusableMembership &&
               rdesc.relation_purpose != RelationPurpose::ScopedMembership) ||
              (!rdesc.track_nulls && op.missing_target != op.null_target) || !reg_ok(op.key) ||
              GetCap4(caps, relation_base + r) !=
                  static_cast<std::uint8_t>(CapabilityState::LookupReady) ||
              (regs & (std::uint64_t{1} << op.key.value())) == 0ULL) [[unlikely]] {
            return false;
          }
          const FastPackedState out{.regs = regs, .curs = curs, .caps = caps};
          if (!merge_edge(op.found_target.value(), out) ||
              !merge_edge(op.missing_target.value(), out) ||
              !merge_edge(op.null_target.value(), out)) [[unlikely]] {
            return false;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::OpenAggregate: {
          const auto& op = InstructionGet<OpenAggregateInstruction>(inst);
          if (op.aggregate.value() >= agg_count) [[unlikely]] {
            return false;
          }
          const std::size_t a = agg_base + op.aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Closed))
              [[unlikely]] {
            return false;
          }
          SetAggCap4(caps, a, AggregateCapabilityState::Accumulating);
          break;
        }
        case InstructionKind::StepAggregate: {
          const auto& op = InstructionGet<StepAggregateInstruction>(inst);
          if (op.aggregate.value() >= agg_count) [[unlikely]] {
            return false;
          }
          const std::uint32_t arg_cnt = aggs_ptr[op.aggregate.value()].argument_count;
          if (!range_ok(op.first_argument, arg_cnt) ||
              (op.effect_output.has_value() && !reg_ok(*op.effect_output))) [[unlikely]] {
            return false;
          }
          const std::size_t a = agg_base + op.aggregate.value();
          const std::uint64_t req = RegRangeMask(op.first_argument.value(), arg_cnt);
          if (GetCap4(caps, a) !=
                  static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating) ||
              (regs & req) != req) [[unlikely]] {
            return false;
          }
          if (op.effect_output.has_value()) {
            regs |= (std::uint64_t{1} << op.effect_output->value());
          }
          break;
        }
        case InstructionKind::FinalizeAggregate: {
          const auto& op = InstructionGet<FinalizeAggregateInstruction>(inst);
          if (op.aggregate.value() >= agg_count || !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          const std::size_t a = agg_base + op.aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating))
              [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          SetAggCap4(caps, a, AggregateCapabilityState::Finalized);
          break;
        }
        case InstructionKind::ResetAggregate: {
          const auto& op = InstructionGet<ResetAggregateInstruction>(inst);
          if (op.aggregate.value() >= agg_count) [[unlikely]] {
            return false;
          }
          const std::size_t a = agg_base + op.aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Finalized))
              [[unlikely]] {
            return false;
          }
          SetAggCap4(caps, a, AggregateCapabilityState::Accumulating);
          break;
        }
        case InstructionKind::CloseAggregate: {
          const auto& op = InstructionGet<CloseAggregateInstruction>(inst);
          if (op.aggregate.value() >= agg_count) [[unlikely]] {
            return false;
          }
          const std::size_t a = agg_base + op.aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Finalized))
              [[unlikely]] {
            return false;
          }
          SetAggCap4(caps, a, AggregateCapabilityState::Closed);
          break;
        }
        case InstructionKind::CurrentTime: {
          const auto& op = InstructionGet<CurrentTimeInstruction>(inst);
          if (!IsValid(op.kind) || !reg_ok(op.output)) [[unlikely]] {
            return false;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        default:
          return false;
      }

      if (!fallthrough) {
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
      if (!merge_edge_impl(next_pc, FastPackedState{.regs = regs, .curs = curs, .caps = caps},
                           false)) [[unlikely]] {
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
