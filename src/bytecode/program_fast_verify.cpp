#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {

namespace {

inline constexpr std::size_t kMaxFastInstructions = 256U;
inline constexpr std::size_t kFastBitsetWords = kMaxFastInstructions / kBitsPerWord;

[[nodiscard]] constexpr std::uint64_t RegRangeMask(std::uint32_t first,
                                                   std::uint32_t count) noexcept {
  if (count == 0U) {
    return 0ULL;
  }
  const std::uint64_t width_mask =
      count == 64U ? std::numeric_limits<std::uint64_t>::max() : ((std::uint64_t{1} << count) - 1U);
  return width_mask << first;
}

[[nodiscard]] constexpr bool TestBit4(const std::array<std::uint64_t, kFastBitsetWords>& bits,
                                      std::size_t idx) noexcept {
  return (bits[idx >> 6U] & (std::uint64_t{1} << (idx & 63U))) != 0ULL;
}

constexpr void SetBit4(std::array<std::uint64_t, kFastBitsetWords>& bits,
                       std::size_t idx) noexcept {
  bits[idx >> 6U] |= (std::uint64_t{1} << (idx & 63U));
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
  std::size_t owned_bytes = 0U;
  std::size_t analysis_words = 0U;
  std::size_t state_words = 0U;
  std::size_t top_n_base = 0U;
  std::size_t hash_group_base = 0U;
  std::size_t agg_base = 0U;
  std::size_t agg_count = 0U;
};

struct FastPackedState {
  std::uint64_t regs = 0ULL;
  std::uint64_t curs = 0ULL;
  std::uint64_t caps = 0ULL;
};

template <std::size_t MaxInsns>
[[nodiscard]] std::optional<ProgramAnalysis> RunSingleScopeDataflowFast(
    const ProgramInput& input, const ProgramLimits& limits, const FastDataflowConfig& cfg,
    const std::array<std::uint64_t, kFastBitsetWords>& merge_targets) {
  const std::size_t n = input.instructions.size();
  const std::size_t top_n_base = cfg.top_n_base;
  const std::size_t hash_group_base = cfg.hash_group_base;
  const std::size_t agg_base = cfg.agg_base;
  const std::size_t agg_count = cfg.agg_count;
  constexpr std::size_t kWords = (MaxInsns + 63U) / 64U;
  std::array<std::uint64_t, kWords> reachable{};
  std::array<std::uint64_t, kWords> queued{};
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint64_t, MaxInsns> st_regs;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint64_t, MaxInsns> st_curs;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint64_t, MaxInsns> st_caps;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint16_t, MaxInsns> worklist;

  const auto test_bit = [](const std::array<std::uint64_t, kWords>& bits,
                           std::size_t idx) noexcept -> bool {
    if constexpr (kWords == 1U) {
      return (bits[0] & (std::uint64_t{1} << idx)) != 0ULL;
    } else {
      return (bits[idx >> 6U] & (std::uint64_t{1} << (idx & 63U))) != 0ULL;
    }
  };
  const auto set_bit = [](std::array<std::uint64_t, kWords>& bits, std::size_t idx) noexcept {
    if constexpr (kWords == 1U) {
      bits[0] |= (std::uint64_t{1} << idx);
    } else {
      bits[idx >> 6U] |= (std::uint64_t{1} << (idx & 63U));
    }
  };
  const auto clear_bit = [](std::array<std::uint64_t, kWords>& bits, std::size_t idx) noexcept {
    if constexpr (kWords == 1U) {
      bits[0] &= ~(std::uint64_t{1} << idx);
    } else {
      bits[idx >> 6U] &= ~(std::uint64_t{1} << (idx & 63U));
    }
  };

  st_regs[0] = 0ULL;
  st_curs[0] = 0ULL;
  st_caps[0] = 0ULL;
  set_bit(reachable, 0U);
  set_bit(queued, 0U);
  std::size_t reachable_count = 1U;
  std::size_t worklist_size = 1U;
  worklist[0] = 0U;

  const std::size_t edge_words = std::max<std::size_t>(cfg.state_words, 1U);
  std::size_t processed_edge_words = 0U;

  const auto merge_edge = [&](std::size_t target, FastPackedState incoming) noexcept -> bool {
    if (edge_words > limits.maximum_analysis_edge_words - processed_edge_words) {
      return false;
    }
    processed_edge_words += edge_words;
    if (!test_bit(reachable, target)) {
      set_bit(reachable, target);
      ++reachable_count;
      st_regs[target] = incoming.regs;
      st_curs[target] = incoming.curs;
      st_caps[target] = incoming.caps;
      if (!test_bit(queued, target)) {
        set_bit(queued, target);
        worklist[worklist_size++] = static_cast<std::uint16_t>(target);
      }
      return true;
    }
    if (st_curs[target] != incoming.curs || st_caps[target] != incoming.caps) {
      return false;
    }
    const std::uint64_t merged_regs = st_regs[target] & incoming.regs;
    if (merged_regs != st_regs[target]) {
      st_regs[target] = merged_regs;
      if (!test_bit(queued, target)) {
        set_bit(queued, target);
        worklist[worklist_size++] = static_cast<std::uint16_t>(target);
      }
    }
    return true;
  };

  while (worklist_size > 0U) {
    std::size_t pc = worklist[--worklist_size];
    clear_bit(queued, pc);
    std::uint64_t regs = st_regs[pc];
    std::uint64_t curs = st_curs[pc];
    std::uint64_t caps = st_caps[pc];

    while (true) {
      const Instruction& inst = input.instructions[pc];
      bool fallthrough = true;

      switch (InstructionKindOf(inst)) {
        case InstructionKind::Halt: {
          for (std::size_t a = 0U; a < agg_count; ++a) {
            if (GetCap4(caps, agg_base + a) ==
                static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating)) {
              return std::nullopt;
            }
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::LoadConstant:
          regs |=
              (std::uint64_t{1} << InstructionGet<LoadConstantInstruction>(inst).output.value());
          break;
        case InstructionKind::LoadParameter:
          regs |=
              (std::uint64_t{1} << InstructionGet<LoadParameterInstruction>(inst).output.value());
          break;
        case InstructionKind::Copy: {
          const auto& op = InstructionGet<CopyInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Move: {
          const auto& op = InstructionGet<MoveInstruction>(inst);
          const std::uint64_t in_mask = RegRangeMask(op.first_input.value(), op.count);
          if ((regs & in_mask) != in_mask) {
            return std::nullopt;
          }
          regs |= RegRangeMask(op.first_output.value(), op.count);
          break;
        }
        case InstructionKind::Unary: {
          const auto& op = InstructionGet<UnaryInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Binary: {
          const auto& op = InstructionGet<BinaryInstruction>(inst);
          const std::uint64_t req =
              (std::uint64_t{1} << op.left.value()) | (std::uint64_t{1} << op.right.value());
          if ((regs & req) != req) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::ApplyAffinity: {
          const auto& op = InstructionGet<ApplyAffinityInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::MustBeInteger: {
          const auto& op = InstructionGet<MustBeIntegerInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::RealAffinity: {
          const auto& op = InstructionGet<RealAffinityInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::RealStorageAffinity: {
          const auto& op = InstructionGet<RealStorageAffinityInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Cast: {
          const auto& op = InstructionGet<CastInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Compare: {
          const auto& op = InstructionGet<CompareInstruction>(inst);
          const std::uint64_t req =
              (std::uint64_t{1} << op.left.value()) | (std::uint64_t{1} << op.right.value());
          if ((regs & req) != req) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::CompareRecords: {
          const auto& op = InstructionGet<CompareRecordsInstruction>(inst);
          const auto& keys = input.record_comparisons[op.comparison.value()].key_columns;
          if (keys.size() > limits.maximum_analysis_edge_words - processed_edge_words) {
            return std::nullopt;
          }
          processed_edge_words += keys.size();
          for (const RecordComparisonColumnMetadata& key : keys) {
            const std::uint64_t req =
                (std::uint64_t{1} << (op.left_first.value() + key.field_index)) |
                (std::uint64_t{1} << (op.right_first.value() + key.field_index));
            if ((regs & req) != req) {
              return std::nullopt;
            }
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::CallScalar: {
          const auto& op = InstructionGet<CallScalarInstruction>(inst);
          const std::uint64_t req = RegRangeMask(op.first_argument.value(), op.argument_count);
          if ((regs & req) != req) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::CallColumnScalar: {
          const auto& op = InstructionGet<CallColumnScalarInstruction>(inst);
          if (GetCur2(curs, op.cursor.value()) != CursorState::Positioned) {
            return std::nullopt;
          }
          regs |=
              (std::uint64_t{1} << op.output.value()) | (std::uint64_t{1} << op.argument.value());
          break;
        }
        case InstructionKind::EncodeRecord: {
          const auto& op = InstructionGet<EncodeRecordInstruction>(inst);
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if ((regs & req) != req) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::Jump: {
          if (!merge_edge(InstructionGet<JumpInstruction>(inst).target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::JumpIf: {
          const auto& op = InstructionGet<JumpIfInstruction>(inst);
          if ((regs & (std::uint64_t{1} << op.input.value())) == 0ULL ||
              !merge_edge(op.target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          break;
        }
        case InstructionKind::Once: {
          const auto& op = InstructionGet<OnceInstruction>(inst);
          if (!merge_edge(op.already_seen_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          break;
        }
        case InstructionKind::ResultRow: {
          const auto& op = InstructionGet<ResultRowInstruction>(inst);
          const std::uint64_t req = RegRangeMask(op.first.value(), op.count);
          if ((regs & req) != req) {
            return std::nullopt;
          }
          break;
        }
        case InstructionKind::OpenRead: {
          const std::size_t c = InstructionGet<OpenReadCursorInstruction>(inst).cursor.value();
          if (GetCur2(curs, c) != CursorState::Closed) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          break;
        }
        case InstructionKind::Close: {
          const std::size_t c = InstructionGet<CloseCursorInstruction>(inst).cursor.value();
          if (GetCur2(curs, c) == CursorState::Closed) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Closed);
          break;
        }
        case InstructionKind::NullRow: {
          const auto& op = InstructionGet<NullRowInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) == CursorState::Closed) {
            return std::nullopt;
          }
          SetCur2(curs, c, op.enabled ? CursorState::Positioned : CursorState::Unpositioned);
          break;
        }
        case InstructionKind::Rewind: {
          const auto& op = InstructionGet<RewindInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) == CursorState::Closed || pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          if (!merge_edge(op.empty_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::Last: {
          const auto& op = InstructionGet<LastInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) == CursorState::Closed || pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          if (!merge_edge(op.empty_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::Next: {
          const auto& op = InstructionGet<NextInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) != CursorState::Positioned ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          break;
        }
        case InstructionKind::Previous: {
          const auto& op = InstructionGet<PreviousInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) != CursorState::Positioned ||
              !merge_edge(op.previous_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          break;
        }
        case InstructionKind::SeekRowId: {
          const auto& op = InstructionGet<SeekRowIdInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) == CursorState::Closed ||
              (regs & (std::uint64_t{1} << op.key.value())) == 0ULL || pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          if (!merge_edge(op.missing_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::SeekTableRowId: {
          const auto& op = InstructionGet<SeekTableRowIdInstruction>(inst);
          const std::size_t c = op.cursor.value();
          if (GetCur2(curs, c) == CursorState::Closed) {
            return std::nullopt;
          }
          const std::uint64_t req = op.without_rowid_pk_count > 0U
                                        ? RegRangeMask(op.key.value(), op.without_rowid_pk_count)
                                        : (std::uint64_t{1} << op.key.value());
          if ((regs & req) != req) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Positioned);
          break;
        }
        case InstructionKind::SeekIndex: {
          const auto& op = InstructionGet<SeekIndexInstruction>(inst);
          const std::size_t c = op.cursor.value();
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if (GetCur2(curs, c) == CursorState::Closed || (regs & req) != req || pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t c_pos = curs;
          SetCur2(c_pos, c, CursorState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = c_pos, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          if (!merge_edge(op.missing_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::CheckIndexRange: {
          const auto& op = InstructionGet<CheckIndexRangeInstruction>(inst);
          const std::size_t c = op.cursor.value();
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if (GetCur2(curs, c) != CursorState::Positioned || (regs & req) != req || pc + 1U >= n) {
            return std::nullopt;
          }
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          SetCur2(curs, c, CursorState::Unpositioned);
          if (!merge_edge(op.end_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadField: {
          const auto& op = InstructionGet<ReadFieldInstruction>(inst);
          if (GetCur2(curs, op.cursor.value()) != CursorState::Positioned) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::ReadRowId: {
          const auto& op = InstructionGet<ReadRowIdInstruction>(inst);
          if (GetCur2(curs, op.cursor.value()) != CursorState::Positioned) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::OpenSorter: {
          const std::size_t s = InstructionGet<OpenSorterInstruction>(inst).sorter.value();
          if (GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Closed)) {
            return std::nullopt;
          }
          SetCap4(caps, s, CapabilityState::Writing);
          break;
        }
        case InstructionKind::InsertSorter: {
          const auto& op = InstructionGet<InsertSorterInstruction>(inst);
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if (GetCap4(caps, op.sorter.value()) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & req) != req) {
            return std::nullopt;
          }
          break;
        }
        case InstructionKind::InsertEncodedSorter: {
          const auto& op = InstructionGet<InsertEncodedSorterInstruction>(inst);
          if (GetCap4(caps, op.sorter.value()) !=
                  static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & (std::uint64_t{1} << op.record.value())) == 0ULL) {
            return std::nullopt;
          }
          break;
        }
        case InstructionKind::RewindSorter: {
          const auto& op = InstructionGet<RewindSorterInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, s, CapabilityState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos})) {
            return std::nullopt;
          }
          SetCap4(caps, s, CapabilityState::Exhausted);
          if (!merge_edge(op.empty_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadSorterField: {
          const auto& op = InstructionGet<ReadSorterFieldInstruction>(inst);
          if (GetCap4(caps, op.sorter.value()) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned)) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextSorter: {
          const auto& op = InstructionGet<NextSorterInstruction>(inst);
          const std::size_t s = op.sorter.value();
          if (GetCap4(caps, s) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          SetCap4(caps, s, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::ResetSorter: {
          const std::size_t s = InstructionGet<ResetSorterInstruction>(inst).sorter.value();
          if (GetCap4(caps, s) == static_cast<std::uint8_t>(CapabilityState::Closed)) {
            return std::nullopt;
          }
          SetCap4(caps, s, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CloseSorter: {
          const std::size_t s = InstructionGet<CloseSorterInstruction>(inst).sorter.value();
          if (GetCap4(caps, s) == static_cast<std::uint8_t>(CapabilityState::Closed)) {
            return std::nullopt;
          }
          SetCap4(caps, s, CapabilityState::Closed);
          break;
        }
        case InstructionKind::OpenTopN: {
          const auto& op = InstructionGet<OpenTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Closed) ||
              (regs & (std::uint64_t{1} << op.bound.value())) == 0ULL) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CheckTopN: {
          const auto& op = InstructionGet<CheckTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          const std::uint64_t req = RegRangeMask(op.first_key.value(), op.key_count);
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & req) != req || pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t k_pend = caps;
          SetCap4(k_pend, t, CapabilityState::CandidatePending);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pend})) {
            return std::nullopt;
          }
          if (!merge_edge(op.rejected_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::InsertTopN: {
          const auto& op = InstructionGet<InsertTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::CandidatePending) ||
              (regs & req) != req) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::InsertEncodedTopN: {
          const auto& op = InstructionGet<InsertEncodedTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::CandidatePending) ||
              (regs & (std::uint64_t{1} << op.record.value())) == 0ULL) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::RewindTopN: {
          const auto& op = InstructionGet<RewindTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, t, CapabilityState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos})) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Exhausted);
          if (!merge_edge(op.empty_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadTopNField: {
          const auto& op = InstructionGet<ReadTopNFieldInstruction>(inst);
          if (GetCap4(caps, top_n_base + op.top_n.value()) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned)) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextTopN: {
          const auto& op = InstructionGet<NextTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::ResetTopN: {
          const auto& op = InstructionGet<ResetTopNInstruction>(inst);
          const std::size_t t = top_n_base + op.top_n.value();
          if (GetCap4(caps, t) == static_cast<std::uint8_t>(CapabilityState::Closed) ||
              (op.residual_bound.has_value() &&
               (regs & (std::uint64_t{1} << op.residual_bound->value())) == 0ULL)) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Writing);
          break;
        }
        case InstructionKind::CloseTopN: {
          const std::size_t t =
              top_n_base + InstructionGet<CloseTopNInstruction>(inst).top_n.value();
          if (GetCap4(caps, t) == static_cast<std::uint8_t>(CapabilityState::Closed)) {
            return std::nullopt;
          }
          SetCap4(caps, t, CapabilityState::Closed);
          break;
        }
        case InstructionKind::OpenHashGroup: {
          const std::size_t h =
              hash_group_base + InstructionGet<OpenHashGroupInstruction>(inst).hash_group.value();
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Closed)) {
            return std::nullopt;
          }
          SetCap4(caps, h, CapabilityState::Writing);
          break;
        }
        case InstructionKind::StepHashGroup: {
          const auto& op = InstructionGet<StepHashGroupInstruction>(inst);
          const std::size_t h = hash_group_base + op.hash_group.value();
          const std::uint64_t req = RegRangeMask(op.first_value.value(), op.value_count);
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              (regs & req) != req) {
            return std::nullopt;
          }
          break;
        }
        case InstructionKind::RewindHashGroup: {
          const auto& op = InstructionGet<RewindHashGroupInstruction>(inst);
          const std::size_t h = hash_group_base + op.hash_group.value();
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Writing) ||
              pc + 1U >= n) {
            return std::nullopt;
          }
          std::uint64_t k_pos = caps;
          SetCap4(k_pos, h, CapabilityState::Positioned);
          if (!merge_edge(pc + 1U, FastPackedState{.regs = regs, .curs = curs, .caps = k_pos})) {
            return std::nullopt;
          }
          SetCap4(caps, h, CapabilityState::Exhausted);
          if (!merge_edge(op.empty_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          fallthrough = false;
          break;
        }
        case InstructionKind::ReadHashGroupField: {
          const auto& op = InstructionGet<ReadHashGroupFieldInstruction>(inst);
          if (GetCap4(caps, hash_group_base + op.hash_group.value()) !=
              static_cast<std::uint8_t>(CapabilityState::Positioned)) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          break;
        }
        case InstructionKind::NextHashGroup: {
          const auto& op = InstructionGet<NextHashGroupInstruction>(inst);
          const std::size_t h = hash_group_base + op.hash_group.value();
          if (GetCap4(caps, h) != static_cast<std::uint8_t>(CapabilityState::Positioned) ||
              !merge_edge(op.next_target.value(),
                          FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
            return std::nullopt;
          }
          SetCap4(caps, h, CapabilityState::Exhausted);
          break;
        }
        case InstructionKind::CloseHashGroup: {
          const std::size_t h =
              hash_group_base + InstructionGet<CloseHashGroupInstruction>(inst).hash_group.value();
          if (GetCap4(caps, h) == static_cast<std::uint8_t>(CapabilityState::Closed)) {
            return std::nullopt;
          }
          SetCap4(caps, h, CapabilityState::Closed);
          break;
        }
        case InstructionKind::OpenAggregate: {
          const std::size_t a =
              agg_base + InstructionGet<OpenAggregateInstruction>(inst).aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Closed)) {
            return std::nullopt;
          }
          SetAggCap4(caps, a, AggregateCapabilityState::Accumulating);
          break;
        }
        case InstructionKind::StepAggregate: {
          const auto& op = InstructionGet<StepAggregateInstruction>(inst);
          const std::size_t a = agg_base + op.aggregate.value();
          const std::uint32_t arg_cnt = input.aggregates[op.aggregate.value()].argument_count;
          const std::uint64_t req = RegRangeMask(op.first_argument.value(), arg_cnt);
          if (GetCap4(caps, a) !=
                  static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating) ||
              (regs & req) != req) {
            return std::nullopt;
          }
          if (op.effect_output.has_value()) {
            regs |= (std::uint64_t{1} << op.effect_output->value());
          }
          break;
        }
        case InstructionKind::FinalizeAggregate: {
          const auto& op = InstructionGet<FinalizeAggregateInstruction>(inst);
          const std::size_t a = agg_base + op.aggregate.value();
          if (GetCap4(caps, a) !=
              static_cast<std::uint8_t>(AggregateCapabilityState::Accumulating)) {
            return std::nullopt;
          }
          regs |= (std::uint64_t{1} << op.output.value());
          SetAggCap4(caps, a, AggregateCapabilityState::Finalized);
          break;
        }
        case InstructionKind::ResetAggregate: {
          const std::size_t a =
              agg_base + InstructionGet<ResetAggregateInstruction>(inst).aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Finalized)) {
            return std::nullopt;
          }
          SetAggCap4(caps, a, AggregateCapabilityState::Accumulating);
          break;
        }
        case InstructionKind::CloseAggregate: {
          const std::size_t a =
              agg_base + InstructionGet<CloseAggregateInstruction>(inst).aggregate.value();
          if (GetCap4(caps, a) != static_cast<std::uint8_t>(AggregateCapabilityState::Finalized)) {
            return std::nullopt;
          }
          SetAggCap4(caps, a, AggregateCapabilityState::Closed);
          break;
        }
        default:
          return std::nullopt;
      }

      if (!fallthrough) {
        break;
      }
      const std::size_t next_pc = pc + 1U;
      if (next_pc >= n) {
        return std::nullopt;
      }
      if (!TestBit4(merge_targets, next_pc)) {
        if (edge_words > limits.maximum_analysis_edge_words - processed_edge_words) {
          return std::nullopt;
        }
        processed_edge_words += edge_words;
        if (!test_bit(reachable, next_pc)) {
          set_bit(reachable, next_pc);
          ++reachable_count;
        }
        pc = next_pc;
        continue;
      }
      if (!merge_edge(next_pc, FastPackedState{.regs = regs, .curs = curs, .caps = caps})) {
        return std::nullopt;
      }
      break;
    }
  }

  if (reachable_count != n) {
    return std::nullopt;
  }

  return ProgramAnalysis{
      .metrics =
          ProgramVerificationMetrics{
              .owned_bytes = cfg.owned_bytes,
              .analysis_words = cfg.analysis_words,
              .processed_edge_words = processed_edge_words,
              .reachable_instruction_count = reachable_count,
              .maximum_subroutine_depth = 0U,
          },
      .relation_borrowers = {},
      .coroutine_ownership = {},
  };
}

}  // namespace

std::optional<ProgramAnalysis> TryVerifyAndAnalyzeSingleScopeFast(const ProgramInput& input,
                                                                  const ProgramLimits& limits,
                                                                  std::size_t owned_bytes) {
  const std::size_t n = input.instructions.size();
  if (n == 0U || n > kMaxFastInstructions || !input.subroutines.empty() ||
      !input.coroutines.empty() || !input.windows.empty() || !input.conflict_deletes.empty() ||
      input.register_count > 64U) {
    return std::nullopt;
  }
  const std::size_t read_cursor_count = input.cursors.size();
  const std::size_t write_cursor_count = input.write_cursors.size();
  const std::size_t storage_cursor_count = read_cursor_count + write_cursor_count;
  if (storage_cursor_count > 32U) {
    return std::nullopt;
  }
  for (const ReadCursorDescriptor& cursor : input.cursors) {
    if (IsEphemeralCursor(cursor.storage)) {
      return std::nullopt;
    }
  }
  const std::size_t sorter_count = input.sorters.size();
  const std::size_t top_n_count = input.top_ns.size();
  const std::size_t hash_group_count = input.hash_groups.size();
  const std::size_t hash_join_count = input.hash_joins.size();
  const std::size_t relation_count = input.relations.size();
  const std::size_t agg_count = input.aggregates.size();
  const std::size_t top_n_base = sorter_count;
  const std::size_t hash_group_base = top_n_base + top_n_count;
  const std::size_t hash_join_base = hash_group_base + hash_group_count;
  const std::size_t relation_base = hash_join_base + hash_join_count;
  const std::size_t agg_base = relation_base + relation_count;
  const std::size_t cap_count = agg_base + agg_count;
  if (cap_count > 16U || hash_join_count != 0U || relation_count != 0U) {
    return std::nullopt;
  }

  const std::size_t reg_words = input.register_count > 0U ? 1U : 0U;
  const std::size_t cur_words = storage_cursor_count > 0U ? 1U : 0U;
  const std::size_t cap_words = cap_count > 0U ? 1U : 0U;
  const std::size_t state_words = reg_words + cur_words + cap_words;
  const std::size_t bitset_words = CeilingDivide(n, kBitsPerWord);
  const std::size_t analysis_words =
      (n * state_words) + (bitset_words * 3U) + CeilingDivide(n, 2U) + state_words;
  if (analysis_words > limits.maximum_analysis_words) {
    return std::nullopt;
  }

  const std::uint32_t reg_count = input.register_count;
  const std::size_t const_count = input.constants.size();
  const std::uint32_t param_count = input.parameter_count;
  const std::size_t sym_count = input.symbols.size();
  const std::size_t cmp_count = input.record_comparisons.size();
  const std::size_t res_col_count = input.result_columns.size();

  const auto reg_ok = [reg_count](RegisterId r) noexcept -> bool { return r.value() < reg_count; };
  const auto range_ok = [reg_count](RegisterId first, std::uint32_t count) noexcept -> bool {
    return first.value() <= reg_count && count <= reg_count - first.value();
  };

  std::array<std::uint64_t, kFastBitsetWords> merge_targets{};
  SetBit4(merge_targets, 0U);
  const auto mark_target = [&](InstructionAddress target) noexcept -> bool {
    const std::size_t t = target.value();
    if (t >= n) {
      return false;
    }
    SetBit4(merge_targets, t);
    return true;
  };

  // Pass 1: validate every instruction's operands/enums/storage kinds and mark branch targets.
  for (std::size_t idx = 0U; idx < n; ++idx) {
    const Instruction& inst = input.instructions[idx];
    switch (InstructionKindOf(inst)) {
      case InstructionKind::Halt:
        break;
      case InstructionKind::LoadConstant: {
        const auto& op = InstructionGet<LoadConstantInstruction>(inst);
        if (op.constant.value() >= const_count || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::LoadParameter: {
        const auto& op = InstructionGet<LoadParameterInstruction>(inst);
        if (op.parameter.value() >= param_count || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Copy: {
        const auto& op = InstructionGet<CopyInstruction>(inst);
        if (!reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Move: {
        const auto& op = InstructionGet<MoveInstruction>(inst);
        if (op.count == 0U || !range_ok(op.first_input, op.count) ||
            !range_ok(op.first_output, op.count)) {
          return std::nullopt;
        }
        if (op.first_input.value() < op.first_output.value() + op.count &&
            op.first_output.value() < op.first_input.value() + op.count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Unary: {
        const auto& op = InstructionGet<UnaryInstruction>(inst);
        if (!IsValid(op.operation) || !reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Binary: {
        const auto& op = InstructionGet<BinaryInstruction>(inst);
        if (!IsValid(op.operation) || !reg_ok(op.left) || !reg_ok(op.right) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ApplyAffinity: {
        const auto& op = InstructionGet<ApplyAffinityInstruction>(inst);
        if (!IsValid(op.affinity) || !reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::MustBeInteger: {
        const auto& op = InstructionGet<MustBeIntegerInstruction>(inst);
        if (!reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::RealAffinity: {
        const auto& op = InstructionGet<RealAffinityInstruction>(inst);
        if (!reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::RealStorageAffinity: {
        const auto& op = InstructionGet<RealStorageAffinityInstruction>(inst);
        if (!reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Cast: {
        const auto& op = InstructionGet<CastInstruction>(inst);
        if (!IsValid(op.target) || !reg_ok(op.input) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Compare: {
        const auto& op = InstructionGet<CompareInstruction>(inst);
        if (!IsValid(op.comparison) || !IsValid(op.affinity) || op.collation.value() >= sym_count ||
            !reg_ok(op.left) || !reg_ok(op.right) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CompareRecords: {
        const auto& op = InstructionGet<CompareRecordsInstruction>(inst);
        if (op.comparison.value() >= cmp_count) {
          return std::nullopt;
        }
        const std::uint32_t fc = input.record_comparisons[op.comparison.value()].field_count;
        if (!range_ok(op.left_first, fc) || !range_ok(op.right_first, fc) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CallScalar: {
        const auto& op = InstructionGet<CallScalarInstruction>(inst);
        if (op.function.value() >= sym_count || op.collation.value() >= sym_count ||
            !range_ok(op.first_argument, op.argument_count) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CallColumnScalar: {
        const auto& op = InstructionGet<CallColumnScalarInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count ||
            op.field.value() >= input.cursors[op.cursor.value()].fields.size() ||
            op.function.value() >= sym_count || !reg_ok(op.argument) || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::EncodeRecord: {
        const auto& op = InstructionGet<EncodeRecordInstruction>(inst);
        if (op.value_count == 0U || !range_ok(op.first_value, op.value_count) ||
            !reg_ok(op.output) ||
            (op.output.value() >= op.first_value.value() &&
             op.output.value() - op.first_value.value() < op.value_count)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Jump: {
        if (!mark_target(InstructionGet<JumpInstruction>(inst).target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::JumpIf: {
        const auto& op = InstructionGet<JumpIfInstruction>(inst);
        if (!IsValid(op.condition) || !reg_ok(op.input) || !mark_target(op.target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Once: {
        const auto& op = InstructionGet<OnceInstruction>(inst);
        if (op.site.value() >= input.once_site_count || !mark_target(op.already_seen_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ResultRow: {
        const auto& op = InstructionGet<ResultRowInstruction>(inst);
        if (input.statement_kind != ProgramStatementKind::Select || op.count != res_col_count ||
            !range_ok(op.first, op.count)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::OpenRead: {
        if (InstructionGet<OpenReadCursorInstruction>(inst).cursor.value() >= read_cursor_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Close: {
        if (InstructionGet<CloseCursorInstruction>(inst).cursor.value() >= read_cursor_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::NullRow: {
        if (InstructionGet<NullRowInstruction>(inst).cursor.value() >= read_cursor_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Rewind: {
        const auto& op = InstructionGet<RewindInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count ||
            input.cursors[op.cursor.value()].storage == CursorStorageKind::VirtualTable ||
            !mark_target(op.empty_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Next: {
        const auto& op = InstructionGet<NextInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count || !mark_target(op.next_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Last: {
        const auto& op = InstructionGet<LastInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count ||
            input.cursors[op.cursor.value()].storage == CursorStorageKind::VirtualTable ||
            !mark_target(op.empty_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::Previous: {
        const auto& op = InstructionGet<PreviousInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count ||
            input.cursors[op.cursor.value()].storage == CursorStorageKind::VirtualTable ||
            !mark_target(op.previous_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::SeekRowId: {
        const auto& op = InstructionGet<SeekRowIdInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count || !IsValid(op.mode) ||
            input.cursors[op.cursor.value()].storage != CursorStorageKind::RowIdTable ||
            !reg_ok(op.key) || !mark_target(op.missing_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::SeekTableRowId: {
        const auto& op = InstructionGet<SeekTableRowIdInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count) {
          return std::nullopt;
        }
        const ReadCursorDescriptor& c = input.cursors[op.cursor.value()];
        if (op.without_rowid_pk_count > 0U) {
          if (c.storage != CursorStorageKind::Index ||
              op.without_rowid_pk_count != c.index_key_field_count ||
              !range_ok(op.key, op.without_rowid_pk_count)) {
            return std::nullopt;
          }
        } else if (c.storage != CursorStorageKind::RowIdTable || !reg_ok(op.key)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::SeekIndex: {
        const auto& op = InstructionGet<SeekIndexInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count || !IsValid(op.mode)) {
          return std::nullopt;
        }
        const ReadCursorDescriptor& c = input.cursors[op.cursor.value()];
        if (c.storage != CursorStorageKind::Index || op.key_count == 0U ||
            op.key_count > c.index_columns.size() || !range_ok(op.first_key, op.key_count) ||
            !mark_target(op.missing_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CheckIndexRange: {
        const auto& op = InstructionGet<CheckIndexRangeInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count || !IsValid(op.mode)) {
          return std::nullopt;
        }
        const ReadCursorDescriptor& c = input.cursors[op.cursor.value()];
        if (c.storage != CursorStorageKind::Index || op.key_count == 0U ||
            op.key_count > c.index_columns.size() || !range_ok(op.first_key, op.key_count) ||
            !mark_target(op.end_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ReadField: {
        const auto& op = InstructionGet<ReadFieldInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count ||
            op.field.value() >= input.cursors[op.cursor.value()].fields.size() ||
            (op.missing_value_affinity.has_value() && !IsValid(*op.missing_value_affinity)) ||
            !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ReadRowId: {
        const auto& op = InstructionGet<ReadRowIdInstruction>(inst);
        if (op.cursor.value() >= read_cursor_count || !reg_ok(op.output)) {
          return std::nullopt;
        }
        const CursorStorageKind st = input.cursors[op.cursor.value()].storage;
        if (st != CursorStorageKind::RowIdTable && st != CursorStorageKind::VirtualTable) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::OpenSorter: {
        if (InstructionGet<OpenSorterInstruction>(inst).sorter.value() >= sorter_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::InsertSorter: {
        const auto& op = InstructionGet<InsertSorterInstruction>(inst);
        if (op.sorter.value() >= sorter_count ||
            op.value_count != input.sorters[op.sorter.value()].field_count ||
            !range_ok(op.first_value, op.value_count)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::InsertEncodedSorter: {
        const auto& op = InstructionGet<InsertEncodedSorterInstruction>(inst);
        if (op.sorter.value() >= sorter_count || !reg_ok(op.record)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::RewindSorter: {
        const auto& op = InstructionGet<RewindSorterInstruction>(inst);
        if (op.sorter.value() >= sorter_count ||
            input.sorters[op.sorter.value()].index_refill_cursor.has_value() ||
            !mark_target(op.empty_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ReadSorterField: {
        const auto& op = InstructionGet<ReadSorterFieldInstruction>(inst);
        if (op.sorter.value() >= sorter_count ||
            op.field >= input.sorters[op.sorter.value()].field_count || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::NextSorter: {
        const auto& op = InstructionGet<NextSorterInstruction>(inst);
        if (op.sorter.value() >= sorter_count || !mark_target(op.next_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ResetSorter: {
        const auto& op = InstructionGet<ResetSorterInstruction>(inst);
        if (op.sorter.value() >= sorter_count ||
            input.sorters[op.sorter.value()].index_refill_cursor.has_value()) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CloseSorter: {
        if (InstructionGet<CloseSorterInstruction>(inst).sorter.value() >= sorter_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::OpenTopN: {
        const auto& op = InstructionGet<OpenTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count || !reg_ok(op.bound)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CheckTopN: {
        const auto& op = InstructionGet<CheckTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count ||
            op.key_count != input.top_ns[op.top_n.value()].key_field_count ||
            !range_ok(op.first_key, op.key_count) || !mark_target(op.rejected_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::InsertTopN: {
        const auto& op = InstructionGet<InsertTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count ||
            op.value_count != input.top_ns[op.top_n.value()].field_count ||
            !range_ok(op.first_value, op.value_count)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::InsertEncodedTopN: {
        const auto& op = InstructionGet<InsertEncodedTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count || !reg_ok(op.record)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::RewindTopN: {
        const auto& op = InstructionGet<RewindTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count || !mark_target(op.empty_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ReadTopNField: {
        const auto& op = InstructionGet<ReadTopNFieldInstruction>(inst);
        if (op.top_n.value() >= top_n_count ||
            op.field >= input.top_ns[op.top_n.value()].field_count || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::NextTopN: {
        const auto& op = InstructionGet<NextTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count || !mark_target(op.next_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ResetTopN: {
        const auto& op = InstructionGet<ResetTopNInstruction>(inst);
        if (op.top_n.value() >= top_n_count ||
            (op.residual_bound.has_value() && !reg_ok(*op.residual_bound))) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CloseTopN: {
        if (InstructionGet<CloseTopNInstruction>(inst).top_n.value() >= top_n_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::OpenHashGroup: {
        if (InstructionGet<OpenHashGroupInstruction>(inst).hash_group.value() >= hash_group_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::StepHashGroup: {
        const auto& op = InstructionGet<StepHashGroupInstruction>(inst);
        if (op.hash_group.value() >= hash_group_count ||
            op.value_count != input.hash_groups[op.hash_group.value()].step_value_count ||
            !range_ok(op.first_value, op.value_count)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::RewindHashGroup: {
        const auto& op = InstructionGet<RewindHashGroupInstruction>(inst);
        if (op.hash_group.value() >= hash_group_count || !mark_target(op.empty_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ReadHashGroupField: {
        const auto& op = InstructionGet<ReadHashGroupFieldInstruction>(inst);
        if (op.hash_group.value() >= hash_group_count ||
            op.field >= input.hash_groups[op.hash_group.value()].output_field_count() ||
            !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::NextHashGroup: {
        const auto& op = InstructionGet<NextHashGroupInstruction>(inst);
        if (op.hash_group.value() >= hash_group_count || !mark_target(op.next_target)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CloseHashGroup: {
        if (InstructionGet<CloseHashGroupInstruction>(inst).hash_group.value() >=
            hash_group_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::OpenAggregate: {
        if (InstructionGet<OpenAggregateInstruction>(inst).aggregate.value() >= agg_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::StepAggregate: {
        const auto& op = InstructionGet<StepAggregateInstruction>(inst);
        if (op.aggregate.value() >= agg_count ||
            !range_ok(op.first_argument, input.aggregates[op.aggregate.value()].argument_count) ||
            (op.effect_output.has_value() && !reg_ok(*op.effect_output))) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::FinalizeAggregate: {
        const auto& op = InstructionGet<FinalizeAggregateInstruction>(inst);
        if (op.aggregate.value() >= agg_count || !reg_ok(op.output)) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::ResetAggregate: {
        if (InstructionGet<ResetAggregateInstruction>(inst).aggregate.value() >= agg_count) {
          return std::nullopt;
        }
        break;
      }
      case InstructionKind::CloseAggregate: {
        if (InstructionGet<CloseAggregateInstruction>(inst).aggregate.value() >= agg_count) {
          return std::nullopt;
        }
        break;
      }
      default:
        return std::nullopt;
    }
  }

  // Pass 2: 3-register {regs, curs, caps} dataflow worklist with compact stack framing.
  const FastDataflowConfig cfg{
      .owned_bytes = owned_bytes,
      .analysis_words = analysis_words,
      .state_words = state_words,
      .top_n_base = top_n_base,
      .hash_group_base = hash_group_base,
      .agg_base = agg_base,
      .agg_count = agg_count,
  };
  if (n <= 64U) [[likely]] {
    return RunSingleScopeDataflowFast<64U>(input, limits, cfg, merge_targets);
  }
  return RunSingleScopeDataflowFast<kMaxFastInstructions>(input, limits, cfg, merge_targets);
}

}  // namespace modern_sqlite::bytecode_detail
