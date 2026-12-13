#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "vm_fast_ops.hpp"
#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::FastOp;
using vm_detail::FastOpCode;
using vm_detail::HoistedConstant;
using vm_detail::IsBuiltinCollationPtr;
using vm_detail::IsPureValueInstruction;
using vm_detail::kFastOpFlagBackward;
using vm_detail::kFastOpFlagBinaryNonNumericCmp;
using vm_detail::kFastOpFlagCallColUseCache;
using vm_detail::kFastOpFlagCallScalarBorrow;
using vm_detail::kFastOpFlagCheckHashJoinEmptyBack;
using vm_detail::kFastOpFlagCmpJumpBinaryNonNumeric;
using vm_detail::kFastOpFlagCmpJumpOnMatch;
using vm_detail::kFastOpFlagCmpJumpOnNull;
using vm_detail::kFastOpFlagHashJoinPure;
using vm_detail::kFastOpFlagIndexBin;
using vm_detail::kFastOpFlagIndexDesc;
using vm_detail::kFastOpFlagReadFieldBorrow;
using vm_detail::kFastOpFlagReadFieldRealAffinity;
using vm_detail::kFastOpFlagReadFieldRecord;
using vm_detail::kFastOpFlagReadFieldRowId;
using vm_detail::kFastOpFlagReadFieldUseCache;
using vm_detail::kFastOpFlagRelPure;
using vm_detail::kFastOpFlagRelReplace;
using vm_detail::kFastOpFlagSeekIndexLe;
using vm_detail::kFastOpFlagSeekPeekOnly;
using vm_detail::kFastOpFlagSorterPure;
using vm_detail::kNoResolvedCallSlot;
using vm_detail::ResolvedCall;

constexpr std::uint32_t kNoPc = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint16_t kMaxFastId = 65534U;
constexpr std::uint16_t kStepFlushThreshold = 60000U;

struct FieldKey {
  std::uint16_t cursor = 0;
  std::uint32_t field = 0;
  std::uint16_t reg = 0;
};

template <typename T, std::size_t InlineN>
class SmallBuffer final {
 public:
  SmallBuffer(std::size_t count, const T& init) {
    if (count <= InlineN) {
      std::fill_n(inline_.data(), count, init);
      view_ = std::span<T>{inline_.data(), count};
    } else {
      heap_.assign(count, init);
      view_ = std::span<T>{heap_};
    }
  }
  SmallBuffer(const SmallBuffer&) = delete;
  SmallBuffer& operator=(const SmallBuffer&) = delete;
  SmallBuffer(SmallBuffer&&) = delete;
  SmallBuffer& operator=(SmallBuffer&&) = delete;
  ~SmallBuffer() = default;

  [[nodiscard]] std::span<T> span() noexcept { return view_; }
  [[nodiscard]] std::size_t size() const noexcept { return view_.size(); }
  [[nodiscard]] T& operator[](std::size_t idx) noexcept { return view_[idx]; }
  [[nodiscard]] const T& operator[](std::size_t idx) const noexcept { return view_[idx]; }

 private:
  std::array<T, InlineN> inline_;
  std::vector<T> heap_;
  std::span<T> view_;
};

template <typename T, std::size_t InlineN>
class SmallList final {
 public:
  void clear() noexcept {
    count_ = 0U;
    heap_.clear();
  }

  void push_back(const T& item) {
    if (!heap_.empty()) {
      heap_.push_back(item);
      return;
    }
    if (count_ < InlineN) {
      inline_[count_++] = item;
      return;
    }
    heap_.reserve(InlineN * 2U);
    heap_.assign(inline_.begin(), inline_.begin() + static_cast<std::ptrdiff_t>(count_));
    heap_.push_back(item);
  }

  [[nodiscard]] std::span<const T> span() const noexcept {
    return heap_.empty() ? std::span<const T>{inline_.data(), count_} : std::span<const T>{heap_};
  }

 private:
  std::array<T, InlineN> inline_;
  std::size_t count_ = 0U;
  std::vector<T> heap_;
};

[[nodiscard]] std::optional<std::uint16_t> LookupFieldCache(std::span<const FieldKey> cache,
                                                            std::uint16_t cursor,
                                                            std::uint32_t field) noexcept {
  for (const FieldKey& entry : cache) {
    if (entry.cursor == cursor && entry.field == field) {
      return entry.reg;
    }
  }
  return std::nullopt;
}

struct InstructionLocation {
  std::uint32_t pc = 0;
  std::uint32_t bb = 0;
};

struct InsnPass1 {
  std::uint32_t bb = 0U;
  std::uint8_t is_leader = 0U;
  std::uint8_t elided_const = 0U;
};

struct RegPass1 {
  std::uint32_t write_count = 0U;
  std::uint32_t read_count = 0U;
  std::uint32_t sole_const_pc = kNoPc;
  std::uint32_t def_bb = 0U;
  std::uint32_t min_read_bb = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_read_bb = 0U;
  std::uint16_t alias = 0U;
  std::uint8_t disqualified_cse = 0U;
  std::uint8_t disqualified_borrow = 0U;
};

struct FastInsnPass2 {
  std::uint32_t epoch = 0U;
  std::uint8_t is_leader = 0U;
};

struct FastRegPass2 {
  std::uint32_t write_count = 0U;
  std::uint32_t def_pc = kNoPc;
  std::uint32_t def_epoch = 0U;
  std::uint32_t read_count = 0U;
  std::uint32_t min_read_pc = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t min_read_epoch = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_read_epoch = 0U;
  std::uint8_t is_ephemeral = 0U;
};

// Exhaustive jump-target / basic-block-boundary collector.
void MarkBasicBlockLeaders(const Instruction& ins, std::uint32_t pc, std::size_t insn_count,
                           std::span<InsnPass1> insn_info) noexcept {
  const auto mark = [&](InstructionAddress target) noexcept {
    if (target.value() < insn_count) {
      insn_info[target.value()].is_leader = 1U;
    }
  };
  const auto mark_next = [&]() noexcept {
    if (static_cast<std::size_t>(pc) + 1U < insn_count) {
      insn_info[pc + 1U].is_leader = 1U;
    }
  };

  DispatchInstruction(ins, [&]<typename Op>(const Op& op) noexcept {
    if constexpr (std::is_same_v<Op, JumpInstruction> || std::is_same_v<Op, JumpIfInstruction>) {
      mark(op.target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, OnceInstruction>) {
      mark(op.already_seen_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, RewindInstruction> ||
                         std::is_same_v<Op, LastInstruction> ||
                         std::is_same_v<Op, RewindRowIdListInstruction> ||
                         std::is_same_v<Op, RewindSorterInstruction> ||
                         std::is_same_v<Op, RewindTopNInstruction> ||
                         std::is_same_v<Op, RewindHashGroupInstruction> ||
                         std::is_same_v<Op, RewindRelationInstruction> ||
                         std::is_same_v<Op, PopRelationInstruction> ||
                         std::is_same_v<Op, FilterVirtualCursorInstruction>) {
      mark(op.empty_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, NextInstruction> ||
                         std::is_same_v<Op, NextRowIdListInstruction> ||
                         std::is_same_v<Op, NextSorterInstruction> ||
                         std::is_same_v<Op, NextTopNInstruction> ||
                         std::is_same_v<Op, NextHashGroupInstruction> ||
                         std::is_same_v<Op, NextHashJoinInstruction> ||
                         std::is_same_v<Op, NextRelationInstruction> ||
                         std::is_same_v<Op, NextRelationPrefixInstruction>) {
      mark(op.next_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, PreviousInstruction>) {
      mark(op.previous_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                         std::is_same_v<Op, SeekIndexInstruction> ||
                         std::is_same_v<Op, ProbeHashJoinInstruction> ||
                         std::is_same_v<Op, SeekRelationPrefixInstruction>) {
      mark(op.missing_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckIndexRangeInstruction>) {
      mark(op.end_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckTopNInstruction>) {
      mark(op.rejected_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, InsertRelationInstruction>) {
      mark(op.duplicate_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ContainsRelationInstruction>) {
      mark(op.found_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRelationLookupInstruction> ||
                         std::is_same_v<Op, CheckHashJoinInstruction>) {
      mark(op.ready_target);
      mark(op.empty_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRelationMembershipInstruction>) {
      mark(op.ready_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
      mark(op.found_target);
      mark(op.missing_target);
      mark(op.null_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Op, ResumeCoroutineInstruction>) {
      mark(op.exhausted_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRowIdExistsInstruction>) {
      mark(op.not_found_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, FindUniqueIndexConflictInstruction>) {
      mark(op.no_conflict_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ResultRowInstruction> ||
                         std::is_same_v<Op, HaltInstruction> ||
                         std::is_same_v<Op, HaltConstraintInstruction> ||
                         std::is_same_v<Op, RaiseInstruction> ||
                         std::is_same_v<Op, CallSubroutineInstruction> ||
                         std::is_same_v<Op, ReturnSubroutineInstruction> ||
                         std::is_same_v<Op, YieldCoroutineInstruction> ||
                         std::is_same_v<Op, EndCoroutineInstruction>) {
      mark_next();
    } else {
      // Non-branching instruction: no jump target.
      (void)op;
    }
  });
}

// Exhaustively record every register write and read across all Instruction variants so that
// constant hoisting (write_count == 1), basic-block ReadField CSE, and ephemeral cursor-row
// borrowing are provably sound.
void AnalyzeInstructionRegisters(const BytecodeProgram& program, const Instruction& ins,
                                 InstructionLocation loc,
                                 std::span<const std::uint32_t> resolved_call_slots,
                                 std::span<const ResolvedCall> resolved_calls,
                                 std::span<const Collation* const> resolved_collations,
                                 std::span<const vm_detail::ResolvedHashGroupConfig> hash_groups,
                                 std::span<const vm_detail::ResolvedHashJoinConfig> hash_joins,
                                 std::span<RegPass1> out) noexcept {
  const std::uint32_t pc = loc.pc;
  const std::uint32_t bb = loc.bb;
  const auto note_write = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      ++out[r].write_count;
      out[r].def_bb = bb;
    }
  };
  const auto note_write_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      note_write(RegisterId{first.value() + i});
    }
  };
  const auto note_native_read = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      RegPass1& entry = out[r];
      ++entry.read_count;
      if (bb < entry.min_read_bb) {
        entry.min_read_bb = bb;
      }
      if (bb > entry.max_read_bb) {
        entry.max_read_bb = bb;
      }
    }
  };
  const auto disqualify_cse_only = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      out[r].disqualified_cse = 1U;
    }
  };
  const auto disqualify_cse_only_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify_cse_only(RegisterId{first.value() + i});
    }
  };
  const auto disqualify_borrow = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      out[r].disqualified_borrow = 1U;
    }
  };
  const auto disqualify = [&](RegisterId reg) noexcept {
    disqualify_cse_only(reg);
    disqualify_borrow(reg);
  };
  const auto disqualify_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify(RegisterId{first.value() + i});
    }
  };

  DispatchInstruction(ins, [&]<typename Op>(const Op& op) noexcept {
    if constexpr (std::is_same_v<Op, LoadConstantInstruction>) {
      const std::uint32_t r = op.output.value();
      if (r < out.size()) {
        RegPass1& entry = out[r];
        ++entry.write_count;
        entry.def_bb = bb;
        entry.sole_const_pc = pc;
      }
    } else if constexpr (std::is_same_v<Op, LoadParameterInstruction> ||
                         std::is_same_v<Op, ReadFieldInstruction> ||
                         std::is_same_v<Op, ReadRowIdInstruction> ||
                         std::is_same_v<Op, CurrentTimeInstruction> ||
                         std::is_same_v<Op, RewindRowIdListInstruction> ||
                         std::is_same_v<Op, NextRowIdListInstruction> ||
                         std::is_same_v<Op, ReadSorterFieldInstruction> ||
                         std::is_same_v<Op, ReadTopNFieldInstruction> ||
                         std::is_same_v<Op, ReadHashGroupFieldInstruction> ||
                         std::is_same_v<Op, ReadHashJoinFieldInstruction> ||
                         std::is_same_v<Op, ReadRelationFieldInstruction> ||
                         std::is_same_v<Op, FinalizeAggregateInstruction> ||
                         std::is_same_v<Op, CreateTableRootInstruction> ||
                         std::is_same_v<Op, CreateIndexRootInstruction> ||
                         std::is_same_v<Op, ComputeIndexStat1Instruction> ||
                         std::is_same_v<Op, ComputeTableStat1Instruction> ||
                         std::is_same_v<Op, IncrementSchemaCookieInstruction>) {
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CopyInstruction> ||
                         std::is_same_v<Op, UnaryInstruction> ||
                         std::is_same_v<Op, RealAffinityInstruction>) {
      note_native_read(op.input);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, BinaryInstruction>) {
      if (op.operation == BinaryOperation::Concatenate) {
        disqualify(op.left);
        disqualify(op.right);
      } else {
        note_native_read(op.left);
        note_native_read(op.right);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CompareInstruction>) {
      note_native_read(op.left);
      note_native_read(op.right);
      const std::uint32_t coll_idx = op.collation.value();
      if (coll_idx >= resolved_collations.size() ||
          !IsBuiltinCollationPtr(resolved_collations[coll_idx])) {
        disqualify_borrow(op.left);
        disqualify_borrow(op.right);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, JumpIfInstruction>) {
      note_native_read(op.input);
    } else if constexpr (std::is_same_v<Op, ApplyAffinityInstruction> ||
                         std::is_same_v<Op, MustBeIntegerInstruction> ||
                         std::is_same_v<Op, RealStorageAffinityInstruction> ||
                         std::is_same_v<Op, CastInstruction>) {
      disqualify(op.input);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, MoveInstruction>) {
      // MoveInstruction mutates BOTH source (clears to NULL) and destination!
      note_write_range(op.first_input, op.count);
      note_write_range(op.first_output, op.count);
      disqualify_range(op.first_input, op.count);
    } else if constexpr (std::is_same_v<Op, EncodeRecordInstruction> ||
                         std::is_same_v<Op, BuildTableRecordInstruction>) {
      disqualify_range(op.first_value, op.value_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CallScalarInstruction>) {
      const bool pure_fast_call = pc < resolved_call_slots.size() &&
                                  op.argument_count <= kMaxFastId &&
                                  resolved_call_slots[pc] != kNoResolvedCallSlot &&
                                  resolved_calls[resolved_call_slots[pc]].is_pure_builtin;
      if (pure_fast_call) {
        disqualify_cse_only_range(op.first_argument, op.argument_count);
      } else {
        disqualify_range(op.first_argument, op.argument_count);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CallColumnScalarInstruction>) {
      note_write(op.argument);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, ResultRowInstruction>) {
      disqualify_range(op.first, op.count);
    } else if constexpr (std::is_same_v<Op, StepAggregateInstruction>) {
      const AggregateDescriptor& desc = program.aggregate(op.aggregate);
      disqualify_range(op.first_argument, desc.argument_count);
      if (op.effect_output.has_value()) {
        note_write(*op.effect_output);
      }
    } else if constexpr (std::is_same_v<Op, StepHashGroupInstruction>) {
      const std::uint32_t hg_id = op.hash_group.value();
      bool pure_hg = hg_id < hash_groups.size() && op.first_value.value() <= kMaxFastId &&
                     op.value_count <= kMaxFastId && hg_id <= kMaxFastId &&
                     hash_groups[hg_id].all_aggregates_pure_builtin;
      if (pure_hg) {
        for (const auto& kc : hash_groups[hg_id].key_columns) {
          if (kc.kind == vm_detail::HashGroupCollationKind::Custom) {
            pure_hg = false;
            break;
          }
        }
      }
      if (pure_hg) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, BuildHashJoinInstruction>) {
      const std::uint32_t hj_id = op.hash_join.value();
      const bool pure_hj = hj_id < hash_joins.size() && op.first_value.value() <= kMaxFastId &&
                           op.value_count <= kMaxFastId && hj_id <= kMaxFastId &&
                           hash_joins[hj_id].all_keys_builtin_collation;
      if (pure_hj) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, ProbeHashJoinInstruction>) {
      const std::uint32_t hj_id = op.hash_join.value();
      const bool pure_hj = hj_id < hash_joins.size() && op.first_key.value() <= kMaxFastId &&
                           op.key_count <= kMaxFastId && hj_id <= kMaxFastId &&
                           hash_joins[hj_id].all_keys_builtin_collation;
      if (pure_hj) {
        disqualify_cse_only_range(op.first_key, op.key_count);
      } else {
        disqualify_range(op.first_key, op.key_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertRelationInstruction>) {
      const auto& rdesc = program.relation(op.relation);
      const bool rel_mem = rdesc.relation_purpose == RelationPurpose::Membership ||
                           rdesc.relation_purpose == RelationPurpose::ReusableMembership ||
                           rdesc.relation_purpose == RelationPurpose::ScopedMembership;
      bool pure_rel = rel_mem && op.relation.value() <= kMaxFastId &&
                      op.first_value.value() <= kMaxFastId && op.value_count <= kMaxFastId;
      if (pure_rel) {
        for (const auto& kc : rdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_rel = false;
            break;
          }
        }
      }
      if (pure_rel) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertSorterInstruction>) {
      const auto& sdesc = program.sorter(op.sorter);
      bool pure_srt = op.sorter.value() <= kMaxFastId && op.first_value.value() <= kMaxFastId &&
                      op.value_count <= kMaxFastId;
      if (pure_srt) {
        for (const auto& kc : sdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_srt = false;
            break;
          }
        }
      }
      if (pure_srt) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertTopNInstruction> ||
                         std::is_same_v<Op, InsertIndexInstruction> ||
                         std::is_same_v<Op, DeleteIndexInstruction>) {
      disqualify_range(op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, InsertEncodedSorterInstruction> ||
                         std::is_same_v<Op, InsertEncodedTopNInstruction> ||
                         std::is_same_v<Op, UpdateCurrentTableInstruction>) {
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, OpenTopNInstruction>) {
      disqualify(op.bound);
    } else if constexpr (std::is_same_v<Op, ResetTopNInstruction>) {
      if (op.residual_bound.has_value()) {
        disqualify(*op.residual_bound);
      }
    } else if constexpr (std::is_same_v<Op, ContainsRelationInstruction>) {
      const auto& rdesc = program.relation(op.relation);
      bool pure_rel = op.relation.value() <= kMaxFastId && op.first_key.value() <= kMaxFastId &&
                      op.key_count <= kMaxFastId;
      if (pure_rel) {
        for (const auto& kc : rdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_rel = false;
            break;
          }
        }
      }
      if (pure_rel) {
        disqualify_cse_only_range(op.first_key, op.key_count);
      } else {
        disqualify_range(op.first_key, op.key_count);
      }
    } else if constexpr (std::is_same_v<Op, CheckTopNInstruction> ||
                         std::is_same_v<Op, SeekIndexInstruction> ||
                         std::is_same_v<Op, CheckIndexRangeInstruction> ||
                         std::is_same_v<Op, DeleteRelationInstruction> ||
                         std::is_same_v<Op, SeekRelationPrefixInstruction> ||
                         std::is_same_v<Op, NextRelationPrefixInstruction>) {
      disqualify_range(op.first_key, op.key_count);
    } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                         std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
      disqualify(op.key);
    } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
      const std::uint32_t count = op.without_rowid_pk_count == 0U ? 1U : op.without_rowid_pk_count;
      disqualify_range(op.key, count);
    } else if constexpr (std::is_same_v<Op, PopRelationInstruction>) {
      note_write_range(op.first_output, op.output_count);
    } else if constexpr (std::is_same_v<Op, CompareRecordsInstruction>) {
      const RecordComparisonDescriptor& desc = program.record_comparison(op.comparison);
      disqualify_range(op.left_first, desc.field_count);
      disqualify_range(op.right_first, desc.field_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, EvaluateWindowInstruction>) {
      disqualify_range(op.first_bound, op.bound_count);
    } else if constexpr (std::is_same_v<Op, FilterVirtualCursorInstruction>) {
      disqualify_range(op.first_argument, op.argument_count);
    } else if constexpr (std::is_same_v<Op, AppendRowIdListInstruction>) {
      disqualify(op.input);
    } else if constexpr (std::is_same_v<Op, StrictTypeCheckInstruction>) {
      disqualify(op.value);
      note_write(op.value);
    } else if constexpr (std::is_same_v<Op, RaiseInstruction>) {
      if (op.message.has_value()) {
        disqualify(*op.message);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, ResolveInsertRowIdInstruction>) {
      disqualify(op.input);
      note_write(op.output);
      if (op.autoinc_max.has_value()) {
        disqualify(*op.autoinc_max);
        note_write(*op.autoinc_max);
      }
    } else if constexpr (std::is_same_v<Op, CheckInsertRowIdInstruction> ||
                         std::is_same_v<Op, DeleteTableInstruction> ||
                         std::is_same_v<Op, DeleteConflictingRowInstruction>) {
      disqualify(op.rowid);
    } else if constexpr (std::is_same_v<Op, CheckUpdateRowIdInstruction>) {
      disqualify(op.old_rowid);
      disqualify(op.new_rowid);
    } else if constexpr (std::is_same_v<Op, CheckRowIdExistsInstruction>) {
      disqualify(op.rowid);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
    } else if constexpr (std::is_same_v<Op, FindUniqueIndexConflictInstruction>) {
      const WriteCursorDescriptor& wdesc = program.write_cursor(op.cursor);
      disqualify_range(op.first_key, wdesc.key_term_count);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
      note_write(op.conflict_rowid_output);
    } else if constexpr (std::is_same_v<Op, LoadAutoIncrementInstruction>) {
      note_write_range(op.first_output, 3U);
    } else if constexpr (std::is_same_v<Op, UpdateAutoIncrementMaxInstruction>) {
      disqualify(op.max_register);
      note_write(op.max_register);
      disqualify(op.candidate_rowid);
    } else if constexpr (std::is_same_v<Op, StoreAutoIncrementInstruction>) {
      disqualify_range(op.first_state, 3U);
    } else if constexpr (std::is_same_v<Op, CheckUniqueIndexInstruction>) {
      disqualify_range(op.first_key, op.key_count);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
    } else if constexpr (std::is_same_v<Op, InsertTableInstruction>) {
      disqualify(op.rowid);
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, UpdateTableInstruction>) {
      disqualify(op.old_rowid);
      disqualify(op.new_rowid);
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, ClearStat1Instruction>) {
      if (op.name.has_value()) {
        disqualify(*op.name);
      }
    } else if constexpr (std::is_same_v<Op, ResumeCoroutineInstruction>) {
      if (op.first_destination.has_value()) {
        const CoroutineDescriptor& coro = program.coroutine(op.coroutine);
        note_write_range(*op.first_destination, coro.output_count);
      }
    } else if constexpr (std::is_same_v<Op, HaltInstruction> ||
                         std::is_same_v<Op, HaltConstraintInstruction> ||
                         std::is_same_v<Op, OpenReadCursorInstruction> ||
                         std::is_same_v<Op, OpenMutationCursorInstruction> ||
                         std::is_same_v<Op, OpenWriteCursorInstruction> ||
                         std::is_same_v<Op, CloseCursorInstruction> ||
                         std::is_same_v<Op, CloseWriteCursorInstruction> ||
                         std::is_same_v<Op, RewindInstruction> ||
                         std::is_same_v<Op, NextInstruction> ||
                         std::is_same_v<Op, LastInstruction> ||
                         std::is_same_v<Op, PreviousInstruction> ||
                         std::is_same_v<Op, ClearRowIdListInstruction> ||
                         std::is_same_v<Op, NullRowInstruction> ||
                         std::is_same_v<Op, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Op, EnsureDatabaseInitializedInstruction> ||
                         std::is_same_v<Op, JumpInstruction> ||
                         std::is_same_v<Op, OnceInstruction> ||
                         std::is_same_v<Op, OpenSorterInstruction> ||
                         std::is_same_v<Op, RewindSorterInstruction> ||
                         std::is_same_v<Op, NextSorterInstruction> ||
                         std::is_same_v<Op, ResetSorterInstruction> ||
                         std::is_same_v<Op, CloseSorterInstruction> ||
                         std::is_same_v<Op, InsertSorterIndexInstruction> ||
                         std::is_same_v<Op, RewindTopNInstruction> ||
                         std::is_same_v<Op, NextTopNInstruction> ||
                         std::is_same_v<Op, CloseTopNInstruction> ||
                         std::is_same_v<Op, OpenHashGroupInstruction> ||
                         std::is_same_v<Op, RewindHashGroupInstruction> ||
                         std::is_same_v<Op, NextHashGroupInstruction> ||
                         std::is_same_v<Op, CloseHashGroupInstruction> ||
                         std::is_same_v<Op, OpenHashJoinInstruction> ||
                         std::is_same_v<Op, CheckHashJoinInstruction> ||
                         std::is_same_v<Op, SealHashJoinInstruction> ||
                         std::is_same_v<Op, NextHashJoinInstruction> ||
                         std::is_same_v<Op, NullHashJoinInstruction> ||
                         std::is_same_v<Op, CloseHashJoinInstruction> ||
                         std::is_same_v<Op, OpenRelationInstruction> ||
                         std::is_same_v<Op, RewindRelationInstruction> ||
                         std::is_same_v<Op, NextRelationInstruction> ||
                         std::is_same_v<Op, ResetRelationInstruction> ||
                         std::is_same_v<Op, CloseRelationInstruction> ||
                         std::is_same_v<Op, CheckRelationLookupInstruction> ||
                         std::is_same_v<Op, SealRelationInstruction> ||
                         std::is_same_v<Op, CheckRelationMembershipInstruction> ||
                         std::is_same_v<Op, OpenAggregateInstruction> ||
                         std::is_same_v<Op, ResetAggregateInstruction> ||
                         std::is_same_v<Op, CloseAggregateInstruction> ||
                         std::is_same_v<Op, CallSubroutineInstruction> ||
                         std::is_same_v<Op, ReturnSubroutineInstruction> ||
                         std::is_same_v<Op, InitCoroutineInstruction> ||
                         std::is_same_v<Op, YieldCoroutineInstruction> ||
                         std::is_same_v<Op, EndCoroutineInstruction> ||
                         std::is_same_v<Op, CancelCoroutineInstruction>) {
      // Touches no registers.
      (void)op;
    } else {
      static_assert(sizeof(Op) == 0, "unhandled Instruction variant in FastOp analyzer");
    }
  });
}

[[nodiscard]] FastOpCode MapBinaryOp(BinaryOperation op) noexcept {
  switch (op) {
    case BinaryOperation::Add:
      return FastOpCode::Add;
    case BinaryOperation::Subtract:
      return FastOpCode::Subtract;
    case BinaryOperation::Multiply:
      return FastOpCode::Multiply;
    case BinaryOperation::Divide:
      return FastOpCode::Divide;
    case BinaryOperation::Remainder:
      return FastOpCode::Remainder;
    case BinaryOperation::BitwiseAnd:
      return FastOpCode::BitwiseAnd;
    case BinaryOperation::BitwiseOr:
      return FastOpCode::BitwiseOr;
    case BinaryOperation::ShiftLeft:
      return FastOpCode::ShiftLeft;
    case BinaryOperation::ShiftRight:
      return FastOpCode::ShiftRight;
    case BinaryOperation::LogicalAnd:
      return FastOpCode::LogicalAnd;
    case BinaryOperation::LogicalOr:
      return FastOpCode::LogicalOr;
    case BinaryOperation::Concatenate:
      return FastOpCode::FallbackOrig;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapCompareOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::CmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::CmpNe;
    case SqlComparison::Less:
      return FastOpCode::CmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::CmpLe;
    case SqlComparison::Greater:
      return FastOpCode::CmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::CmpGe;
    case SqlComparison::Is:
      return FastOpCode::CmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::CmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapCompareJumpOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::JumpIfCmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::JumpIfCmpNe;
    case SqlComparison::Less:
      return FastOpCode::JumpIfCmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::JumpIfCmpLe;
    case SqlComparison::Greater:
      return FastOpCode::JumpIfCmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::JumpIfCmpGe;
    case SqlComparison::Is:
      return FastOpCode::JumpIfCmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::JumpIfCmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapJumpIfOp(JumpCondition cond) noexcept {
  switch (cond) {
    case JumpCondition::IfTrue:
      return FastOpCode::JumpIfTrue;
    case JumpCondition::IfFalse:
      return FastOpCode::JumpIfFalse;
    case JumpCondition::IfTrueOrNull:
      return FastOpCode::JumpIfTrueOrNull;
    case JumpCondition::IfFalseOrNull:
      return FastOpCode::JumpIfFalseOrNull;
    case JumpCondition::IfNull:
      return FastOpCode::JumpIfNull;
    case JumpCondition::IfNotNull:
      return FastOpCode::JumpIfNotNull;
  }
  return FastOpCode::FallbackOrig;
}

}  // namespace

void Vm::Impl::BuildFastOps() {
  fast_ops_.ops.clear();
  fast_ops_.orig_to_fast_pc.clear();
  fast_ops_.hoisted_constants.clear();

  if (fast_kernels_.kind != vm_detail::FastKernelKind::None) {
    return;
  }
  if (!program_->subroutines().empty() || !program_->coroutines().empty() ||
      !program_->write_cursors().empty()) {
    return;
  }
  const std::span<const Instruction> insns = program_->instructions();
  if (insns.empty() || insns.size() > kMaxFastId || program_->register_count() > kMaxFastId ||
      program_->constants().size() > kMaxFastId || program_->parameter_count() > kMaxFastId ||
      program_->cursors().size() > kMaxFastId || program_->aggregates().size() > kMaxFastId) {
    return;
  }

  // Only build FastOp stream when the program contains an actual scan loop.
  bool has_scan_loop = false;
  for (const Instruction& ins : insns) {
    if (IsInstruction<NextInstruction>(ins) || IsInstruction<PreviousInstruction>(ins)) {
      has_scan_loop = true;
      break;
    }
  }
  if (!has_scan_loop) {
    return;
  }

  const std::size_t n = insns.size();
  const std::size_t nregs = program_->register_count();

  SmallBuffer<InsnPass1, 256U> insn_info(n, InsnPass1{});
  insn_info[0].is_leader = 1U;
  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    MarkBasicBlockLeaders(insns[pc], pc, n, insn_info.span());
  }

  std::uint32_t current_bb = 0U;
  for (std::size_t pc = 0U; pc < n; ++pc) {
    if (pc > 0U && insn_info[pc].is_leader != 0U) {
      ++current_bb;
    }
    insn_info[pc].bb = current_bb;
  }

  SmallBuffer<RegPass1, 64U> reg_info(nregs, RegPass1{});
  for (std::size_t r = 0U; r < nregs; ++r) {
    reg_info[r].alias = static_cast<std::uint16_t>(r);
  }
  for (const CoroutineDescriptor& coro : program_->coroutines()) {
    for (std::uint32_t i = 0U; i < coro.output_count; ++i) {
      const std::uint32_t r = coro.first_output.value() + i;
      if (r < nregs) {
        reg_info[r].disqualified_cse = 1U;
        reg_info[r].disqualified_borrow = 1U;
      }
    }
  }
  SmallBuffer<std::uint32_t, 16U> cursor_record_reads(program_->cursors().size(), 0U);
  SmallBuffer<std::uint8_t, 16U> cursor_peek_eligible(program_->cursors().size(), 0U);
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    if (program_->transaction_access() == ProgramTransactionAccess::Read &&
        program_->write_cursors().empty()) {
      for (std::size_t ci = 0U; ci < program_->cursors().size(); ++ci) {
        if (program_->cursor(CursorId{static_cast<std::uint32_t>(ci)}).storage ==
            CursorStorageKind::RowIdTable) {
          cursor_peek_eligible[ci] = 1U;
        }
      }
      for (std::uint32_t pc = 0U; pc < n; ++pc) {
        std::visit(
            [&](const auto& op) {
              using Op = std::remove_cvref_t<decltype(op)>;
              if constexpr (std::is_same_v<Op, OpenReadCursorInstruction> ||
                            std::is_same_v<Op, CloseCursorInstruction> ||
                            std::is_same_v<Op, NullRowInstruction>) {
                // Compatible with peek-only table cursor.
              } else if constexpr (std::is_same_v<Op, ReadRowIdInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size() &&
                    (op.cursor.value() > kMaxFastId || op.output.value() > kMaxFastId)) {
                  cursor_peek_eligible[op.cursor.value()] = 0U;
                }
              } else if constexpr (std::is_same_v<Op, ReadFieldInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size()) {
                  const ReadCursorDescriptor& cdesc = program_->cursor(op.cursor);
                  const CursorFieldSource& fsrc = cdesc.fields[op.field.value()];
                  const bool lowered_record = fsrc.kind == CursorFieldSourceKind::RecordField &&
                                              fsrc.record_field <= kMaxFastId &&
                                              !op.missing_value_affinity.has_value();
                  const bool lowered_rowid = fsrc.kind == CursorFieldSourceKind::RowId;
                  if (op.cursor.value() > kMaxFastId || op.output.value() > kMaxFastId ||
                      (!lowered_record && !lowered_rowid)) {
                    cursor_peek_eligible[op.cursor.value()] = 0U;
                  }
                }
              } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size() &&
                    (op.mode != RowIdSeekMode::Equal || op.cursor.value() > kMaxFastId ||
                     op.key.value() > kMaxFastId)) {
                  cursor_peek_eligible[op.cursor.value()] = 0U;
                }
              } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size() &&
                    (op.without_rowid_pk_count != 0U || op.cursor.value() > kMaxFastId ||
                     op.key.value() > kMaxFastId)) {
                  cursor_peek_eligible[op.cursor.value()] = 0U;
                }
              } else if constexpr (requires { op.cursor; }) {
                if constexpr (std::is_same_v<std::remove_cvref_t<decltype(op.cursor)>, CursorId>) {
                  if (op.cursor.value() < cursor_peek_eligible.size()) {
                    cursor_peek_eligible[op.cursor.value()] = 0U;
                  }
                }
              }
            },
            insns[pc]);
      }
    }
  }
  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    AnalyzeInstructionRegisters(*program_, insns[pc],
                                InstructionLocation{.pc = pc, .bb = insn_info[pc].bb},
                                resolved_call_slots_, resolved_calls_, resolved_collations_,
                                hash_group_configs_, hash_join_configs_, reg_info.span());
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[pc]); rf != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(rf->cursor);
      if (desc.fields[rf->field.value()].kind == CursorFieldSourceKind::RecordField) {
        ++cursor_record_reads[rf->cursor.value()];
      }
    } else if (const auto* ccs = InstructionAs<CallColumnScalarInstruction>(&insns[pc]);
               ccs != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(ccs->cursor);
      if (desc.fields[ccs->field.value()].kind == CursorFieldSourceKind::RecordField) {
        ++cursor_record_reads[ccs->cursor.value()];
      }
    }
  }

  // Identify loop-invariant constants: single-write registers written solely by LoadConstant.
  for (std::size_t r = 0U; r < nregs; ++r) {
    if (reg_info[r].write_count == 1U && reg_info[r].sole_const_pc != kNoPc) {
      const std::uint32_t cpc = reg_info[r].sole_const_pc;
      const auto& lc = InstructionGet<LoadConstantInstruction>(insns[cpc]);
      fast_ops_.hoisted_constants.push_back(HoistedConstant{
          .reg = static_cast<std::uint16_t>(r),
          .constant = static_cast<std::uint16_t>(lc.constant.value()),
      });
      insn_info[cpc].elided_const = 1U;
    }
  }

  const auto resolve_reg = [&](RegisterId reg) noexcept -> std::uint16_t {
    return reg_info[reg.value()].alias;
  };

  struct CseDupQuery {
    std::uint32_t reg;
    std::uint32_t expected_writes;
    std::uint32_t bb;
  };
  const auto can_cse_dup = [&](CseDupQuery q) noexcept -> bool {
    const RegPass1& info = reg_info[q.reg];
    return info.write_count == q.expected_writes && info.disqualified_cse == 0U &&
           info.def_bb == q.bb &&
           (info.min_read_bb > info.max_read_bb ||
            (info.min_read_bb == q.bb && info.max_read_bb == q.bb));
  };

  fast_ops_.orig_to_fast_pc.assign(n + 1U, 0U);
  fast_ops_.ops.reserve(n);

  SmallList<FieldKey, 16U> raw_field_cache;
  SmallList<FieldKey, 16U> real_field_cache;
  std::uint16_t pending_steps = 0U;

  const auto flush_pending_steps = [&](std::uint32_t orig_pc_anchor) {
    if (pending_steps > 0U) {
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::AddSteps,
          .flags = 0U,
          .a = pending_steps,
          .b = 0U,
          .c = 0U,
          .d = 0U,
          .orig_pc = orig_pc_anchor,
      });
      pending_steps = 0U;
    }
  };

  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    if (pc > 0U && insn_info[pc].is_leader != 0U) {
      flush_pending_steps(pc);
      raw_field_cache.clear();
      real_field_cache.clear();
    }
    fast_ops_.orig_to_fast_pc[pc] = static_cast<std::uint32_t>(fast_ops_.ops.size());

    if (insn_info[pc].elided_const != 0U) {
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    }

    const Instruction& ins = insns[pc];
    const auto kind = static_cast<InstructionKind>(ins.index());

    // ReadField (+ optional in-place RealAffinity fusion & intra-BB local CSE).
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&ins); rf != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(rf->cursor);
      const CursorFieldSource& src = desc.fields[rf->field.value()];
      const bool non_vtab =
          desc.storage == CursorStorageKind::RowIdTable || desc.storage == CursorStorageKind::Index;
      const bool is_record_field = non_vtab && src.kind == CursorFieldSourceKind::RecordField &&
                                   src.record_field <= kMaxFastId &&
                                   !rf->missing_value_affinity.has_value();
      const bool is_rowid_field =
          desc.storage == CursorStorageKind::RowIdTable && src.kind == CursorFieldSourceKind::RowId;

      if (is_record_field) {
        const auto cur_id = static_cast<std::uint16_t>(rf->cursor.value());
        const std::uint8_t cache_flag =
            cursor_record_reads[cur_id] >= 2U ? kFastOpFlagReadFieldUseCache : std::uint8_t{0U};
        const std::uint32_t field_desc_id = rf->field.value();
        const auto fld_id = static_cast<std::uint16_t>(src.record_field);
        const std::uint32_t out_r = rf->output.value();
        const bool fused_real =
            (static_cast<std::size_t>(pc) + 1U < n) && insn_info[pc + 1U].is_leader == 0U &&
            IsInstruction<RealAffinityInstruction>(insns[pc + 1U]) &&
            InstructionGet<RealAffinityInstruction>(insns[pc + 1U]).input == rf->output &&
            InstructionGet<RealAffinityInstruction>(insns[pc + 1U]).output == rf->output;

        if (fused_real) {
          if (const auto prev = LookupFieldCache(real_field_cache.span(), cur_id, field_desc_id);
              prev.has_value() &&
              can_cse_dup(
                  CseDupQuery{.reg = out_r, .expected_writes = 2U, .bb = insn_info[pc].bb})) {
            reg_info[out_r].alias = *prev;
            if (reg_info[out_r].disqualified_borrow != 0U) {
              reg_info[*prev].disqualified_borrow = 1U;
            }
            pending_steps += 2U;
            fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
            ++pc;
            if (pending_steps >= kStepFlushThreshold) {
              flush_pending_steps(pc);
            }
            continue;
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadField,
              .flags = static_cast<std::uint8_t>(
                  static_cast<std::uint32_t>(kFastOpFlagReadFieldRecord) |
                  static_cast<std::uint32_t>(kFastOpFlagReadFieldRealAffinity) |
                  static_cast<std::uint32_t>(cache_flag)),
              .a = cur_id,
              .b = fld_id,
              .c = static_cast<std::uint16_t>(out_r),
              .d = 0U,
              .orig_pc = pc,
          });
          if (reg_info[out_r].write_count == 2U) {
            real_field_cache.push_back(FieldKey{.cursor = cur_id,
                                                .field = field_desc_id,
                                                .reg = static_cast<std::uint16_t>(out_r)});
          }
          pending_steps += 2U;
          fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
          ++pc;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }

        if (const auto prev = LookupFieldCache(raw_field_cache.span(), cur_id, field_desc_id);
            prev.has_value() &&
            can_cse_dup(CseDupQuery{.reg = out_r, .expected_writes = 1U, .bb = insn_info[pc].bb})) {
          reg_info[out_r].alias = *prev;
          if (reg_info[out_r].disqualified_borrow != 0U) {
            reg_info[*prev].disqualified_borrow = 1U;
          }
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ReadField,
            .flags =
                static_cast<std::uint8_t>(static_cast<std::uint32_t>(kFastOpFlagReadFieldRecord) |
                                          static_cast<std::uint32_t>(cache_flag)),
            .a = cur_id,
            .b = fld_id,
            .c = static_cast<std::uint16_t>(out_r),
            .d = 0U,
            .orig_pc = pc,
        });
        if (reg_info[out_r].write_count == 1U) {
          raw_field_cache.push_back(FieldKey{
              .cursor = cur_id, .field = field_desc_id, .reg = static_cast<std::uint16_t>(out_r)});
        }
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      if (is_rowid_field) {
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ReadField,
            .flags = kFastOpFlagReadFieldRowId,
            .a = static_cast<std::uint16_t>(rf->cursor.value()),
            .b = 0U,
            .c = static_cast<std::uint16_t>(rf->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      // Virtual table / missing_value_affinity ReadField -> FallbackOrig.
      ++pending_steps;
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::FallbackOrig,
          .flags = 0U,
          .a = pending_steps,
          .b = 0U,
          .c = 0U,
          .d = 0U,
          .orig_pc = pc,
      });
      pending_steps = 0U;
      if (desc.storage == CursorStorageKind::VirtualTable) {
        raw_field_cache.clear();
        real_field_cache.clear();
      }
      continue;
    }

    if (const auto* rr = InstructionAs<ReadRowIdInstruction>(&ins); rr != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(rr->cursor);
      if (desc.storage == CursorStorageKind::RowIdTable) {
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ReadRowId,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(rr->cursor.value()),
            .b = 0U,
            .c = static_cast<std::uint16_t>(rr->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* bin = InstructionAs<BinaryInstruction>(&ins); bin != nullptr) {
      const FastOpCode fop = MapBinaryOp(bin->operation);
      if (fop != FastOpCode::FallbackOrig) {
        fast_ops_.ops.push_back(FastOp{
            .op = fop,
            .flags = 0U,
            .a = resolve_reg(bin->left),
            .b = resolve_reg(bin->right),
            .c = static_cast<std::uint16_t>(bin->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* un = InstructionAs<UnaryInstruction>(&ins); un != nullptr) {
      FastOpCode fop = FastOpCode::Negate;
      switch (un->operation) {
        case UnaryOperation::Negate:
          fop = FastOpCode::Negate;
          break;
        case UnaryOperation::BitwiseNot:
          fop = FastOpCode::BitwiseNot;
          break;
        case UnaryOperation::LogicalNot:
          fop = FastOpCode::LogicalNot;
          break;
      }
      fast_ops_.ops.push_back(FastOp{
          .op = fop,
          .flags = 0U,
          .a = resolve_reg(un->input),
          .b = 0U,
          .c = static_cast<std::uint16_t>(un->output.value()),
          .d = 0U,
          .orig_pc = pc,
      });
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    } else if (const auto* cmp = InstructionAs<CompareInstruction>(&ins); cmp != nullptr) {
      const bool binary_non_numeric =
          (cmp->affinity == TypeAffinity::None || cmp->affinity == TypeAffinity::Blob ||
           cmp->affinity == TypeAffinity::Text) &&
          resolved_collations_[cmp->collation.value()] == &BinaryCollation();
      // Fuse Compare + adjacent non-leader JumpIf when the boolean temp register has no other use.
      if (static_cast<std::size_t>(pc) + 1U < n && insn_info[pc + 1U].is_leader == 0U) {
        if (const auto* jif = InstructionAs<JumpIfInstruction>(&insns[pc + 1U]);
            jif != nullptr && jif->input == cmp->output &&
            jif->condition != JumpCondition::IfNull && jif->condition != JumpCondition::IfNotNull) {
          const std::uint32_t tmp_r = cmp->output.value();
          if (reg_info[tmp_r].write_count == 1U && reg_info[tmp_r].read_count == 1U &&
              reg_info[tmp_r].disqualified_cse == 0U) {
            std::uint8_t flags =
                binary_non_numeric ? kFastOpFlagCmpJumpBinaryNonNumeric : std::uint8_t{0U};
            if (jif->condition == JumpCondition::IfTrue ||
                jif->condition == JumpCondition::IfTrueOrNull) {
              flags |= kFastOpFlagCmpJumpOnMatch;
            }
            if (jif->condition == JumpCondition::IfTrueOrNull ||
                jif->condition == JumpCondition::IfFalseOrNull) {
              flags |= kFastOpFlagCmpJumpOnNull;
            }
            pending_steps += 2U;
            fast_ops_.ops.push_back(FastOp{
                .op = MapCompareJumpOp(cmp->comparison),
                .flags = flags,
                .a = resolve_reg(cmp->left),
                .b = resolve_reg(cmp->right),
                .c = pending_steps,
                .d = jif->target.value(),
                .orig_pc = pc,
            });
            pending_steps = 0U;
            fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
            ++pc;
            continue;
          }
        }
      }
      fast_ops_.ops.push_back(FastOp{
          .op = MapCompareOp(cmp->comparison),
          .flags = binary_non_numeric ? kFastOpFlagBinaryNonNumericCmp : std::uint8_t{0U},
          .a = resolve_reg(cmp->left),
          .b = resolve_reg(cmp->right),
          .c = static_cast<std::uint16_t>(cmp->output.value()),
          .d = 0U,
          .orig_pc = pc,
      });
      if (!IsBuiltinCollationPtr(resolved_collations_[cmp->collation.value()])) {
        raw_field_cache.clear();
        real_field_cache.clear();
      }
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    } else if (const auto* jmp = InstructionAs<JumpInstruction>(&ins); jmp != nullptr) {
      ++pending_steps;
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::Jump,
          .flags = 0U,
          .a = pending_steps,
          .b = 0U,
          .c = 0U,
          .d = jmp->target.value(),
          .orig_pc = pc,
      });
      pending_steps = 0U;
      continue;
    } else if (const auto* jif = InstructionAs<JumpIfInstruction>(&ins); jif != nullptr) {
      ++pending_steps;
      fast_ops_.ops.push_back(FastOp{
          .op = MapJumpIfOp(jif->condition),
          .flags = 0U,
          .a = resolve_reg(jif->input),
          .b = pending_steps,
          .c = 0U,
          .d = jif->target.value(),
          .orig_pc = pc,
      });
      pending_steps = 0U;
      continue;
    } else if (const auto* lc = InstructionAs<LoadConstantInstruction>(&ins); lc != nullptr) {
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::LoadConstant,
          .flags = 0U,
          .a = static_cast<std::uint16_t>(lc->constant.value()),
          .b = 0U,
          .c = static_cast<std::uint16_t>(lc->output.value()),
          .d = 0U,
          .orig_pc = pc,
      });
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    } else if (const auto* lp = InstructionAs<LoadParameterInstruction>(&ins); lp != nullptr) {
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::LoadParameter,
          .flags = 0U,
          .a = static_cast<std::uint16_t>(lp->parameter.value()),
          .b = 0U,
          .c = static_cast<std::uint16_t>(lp->output.value()),
          .d = 0U,
          .orig_pc = pc,
      });
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    } else if (const auto* cp = InstructionAs<CopyInstruction>(&ins); cp != nullptr) {
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::Copy,
          .flags = 0U,
          .a = resolve_reg(cp->input),
          .b = 0U,
          .c = static_cast<std::uint16_t>(cp->output.value()),
          .d = 0U,
          .orig_pc = pc,
      });
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    } else if (const auto* ra = InstructionAs<RealAffinityInstruction>(&ins); ra != nullptr) {
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::RealAffinity,
          .flags = 0U,
          .a = resolve_reg(ra->input),
          .b = 0U,
          .c = static_cast<std::uint16_t>(ra->output.value()),
          .d = 0U,
          .orig_pc = pc,
      });
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    } else if (const auto* nxt = InstructionAs<NextInstruction>(&ins); nxt != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(nxt->cursor);
      if (desc.storage == CursorStorageKind::RowIdTable ||
          desc.storage == CursorStorageKind::Index) {
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::Next,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(nxt->cursor.value()),
            .b = pending_steps,
            .c = 0U,
            .d = nxt->next_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* cs = InstructionAs<CallScalarInstruction>(&ins); cs != nullptr) {
      if (pc < resolved_call_slots_.size() && cs->argument_count <= kMaxFastId) {
        const std::uint32_t slot = resolved_call_slots_[pc];
        if (slot != kNoResolvedCallSlot && resolved_calls_[slot].is_pure_builtin) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::CallScalar,
              .flags = static_cast<std::uint8_t>(resolved_calls_[slot].builtin_kind),
              .a = static_cast<std::uint16_t>(cs->first_argument.value()),
              .b = static_cast<std::uint16_t>(cs->argument_count),
              .c = static_cast<std::uint16_t>(cs->output.value()),
              .d = slot,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
      }
    } else if (const auto* ccs = InstructionAs<CallColumnScalarInstruction>(&ins); ccs != nullptr) {
      if (pc < resolved_call_slots_.size()) {
        const std::uint32_t slot = resolved_call_slots_[pc];
        if (slot != kNoResolvedCallSlot && resolved_calls_[slot].is_pure_builtin) {
          const BuiltinScalarKind bkind = resolved_calls_[slot].builtin_kind;
          const ReadCursorDescriptor& desc = program_->cursor(ccs->cursor);
          const CursorFieldSource& src = desc.fields[ccs->field.value()];
          if ((bkind == BuiltinScalarKind::Length || bkind == BuiltinScalarKind::OctetLength ||
               bkind == BuiltinScalarKind::Typeof) &&
              (desc.storage == CursorStorageKind::RowIdTable ||
               desc.storage == CursorStorageKind::Index) &&
              src.kind == CursorFieldSourceKind::RecordField && src.record_field <= kMaxFastId) {
            const auto cur_id = static_cast<std::uint16_t>(ccs->cursor.value());
            const auto flags = static_cast<std::uint8_t>(
                (static_cast<std::uint32_t>(bkind) << 1U) | (ccs->real_affinity ? 1U : 0U) |
                (cursor_record_reads[cur_id] >= 2U ? kFastOpFlagCallColUseCache
                                                   : std::uint8_t{0U}));
            fast_ops_.ops.push_back(FastOp{
                .op = FastOpCode::CallColumnScalar,
                .flags = flags,
                .a = cur_id,
                .b = static_cast<std::uint16_t>(src.record_field),
                .c = static_cast<std::uint16_t>(ccs->output.value()),
                .d = ccs->argument.value(),
                .orig_pc = pc,
            });
            ++pending_steps;
            if (pending_steps >= kStepFlushThreshold) {
              flush_pending_steps(pc);
            }
            continue;
          }
        }
      }
    } else if (const auto* sa = InstructionAs<StepAggregateInstruction>(&ins); sa != nullptr) {
      const AggregateDescriptor& desc = program_->aggregate(sa->aggregate);
      if (!sa->effect_output.has_value() && desc.argument_count <= kMaxFastId) {
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::StepAggregate,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(sa->aggregate.value()),
            .b = static_cast<std::uint16_t>(sa->first_argument.value()),
            .c = static_cast<std::uint16_t>(desc.argument_count),
            .d = 0U,
            .orig_pc = pc,
        });
        // A custom aggregate could re-entrantly mutate cursors; conservatively clear CSE cache.
        raw_field_cache.clear();
        real_field_cache.clear();
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* shg = InstructionAs<StepHashGroupInstruction>(&ins); shg != nullptr) {
      if (shg->hash_group.value() <= kMaxFastId && shg->first_value.value() <= kMaxFastId &&
          shg->value_count <= kMaxFastId) {
        const auto& cfg = hash_group_configs_[shg->hash_group.value()];
        bool pure_hg = cfg.all_aggregates_pure_builtin;
        if (pure_hg) {
          for (const auto& kc : cfg.key_columns) {
            if (kc.kind == vm_detail::HashGroupCollationKind::Custom) {
              pure_hg = false;
              break;
            }
          }
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::StepHashGroup,
            .flags = pure_hg ? std::uint8_t{1U} : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(shg->hash_group.value()),
            .b = static_cast<std::uint16_t>(shg->first_value.value()),
            .c = static_cast<std::uint16_t>(shg->value_count),
            .d = 0U,
            .orig_pc = pc,
        });
        if (!pure_hg) {
          raw_field_cache.clear();
          real_field_cache.clear();
        }
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* aff = InstructionAs<ApplyAffinityInstruction>(&ins); aff != nullptr) {
      if (aff->input.value() <= kMaxFastId && aff->output.value() <= kMaxFastId) {
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ApplyAffinity,
            .flags = static_cast<std::uint8_t>(aff->affinity),
            .a = static_cast<std::uint16_t>(aff->input.value()),
            .b = 0U,
            .c = static_cast<std::uint16_t>(aff->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* chj = InstructionAs<CheckHashJoinInstruction>(&ins); chj != nullptr) {
      if (chj->hash_join.value() <= kMaxFastId && chj->ready_target.value() <= kMaxFastId) {
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::CheckHashJoin,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(chj->hash_join.value()),
            .b = static_cast<std::uint16_t>(chj->ready_target.value()),
            .c = pending_steps,
            .d = chj->empty_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* bhj = InstructionAs<BuildHashJoinInstruction>(&ins); bhj != nullptr) {
      if (bhj->hash_join.value() <= kMaxFastId && bhj->first_value.value() <= kMaxFastId &&
          bhj->value_count <= kMaxFastId) {
        const bool pure_hj = hash_join_configs_[bhj->hash_join.value()].all_keys_builtin_collation;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::BuildHashJoin,
            .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(bhj->hash_join.value()),
            .b = static_cast<std::uint16_t>(bhj->first_value.value()),
            .c = static_cast<std::uint16_t>(bhj->value_count),
            .d = 0U,
            .orig_pc = pc,
        });
        if (!pure_hj) {
          raw_field_cache.clear();
          real_field_cache.clear();
        }
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* phj = InstructionAs<ProbeHashJoinInstruction>(&ins); phj != nullptr) {
      if (phj->hash_join.value() <= kMaxFastId && phj->first_key.value() <= kMaxFastId &&
          phj->key_count <= kMaxFastId) {
        const bool pure_hj = hash_join_configs_[phj->hash_join.value()].all_keys_builtin_collation;
        // Flush pending steps (including this probe) BEFORE emitting the branch so miss jumps
        // never drop step counts.
        ++pending_steps;
        flush_pending_steps(pc);
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ProbeHashJoin,
            .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(phj->hash_join.value()),
            .b = static_cast<std::uint16_t>(phj->first_key.value()),
            .c = static_cast<std::uint16_t>(phj->key_count),
            .d = phj->missing_target.value(),
            .orig_pc = pc,
        });
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* nhj = InstructionAs<NextHashJoinInstruction>(&ins); nhj != nullptr) {
      if (nhj->hash_join.value() <= kMaxFastId) {
        const bool pure_hj = hash_join_configs_[nhj->hash_join.value()].all_keys_builtin_collation;
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::NextHashJoin,
            .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(nhj->hash_join.value()),
            .b = pending_steps,
            .c = 0U,
            .d = nhj->next_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* rhj = InstructionAs<ReadHashJoinFieldInstruction>(&ins);
               rhj != nullptr) {
      if (rhj->hash_join.value() <= kMaxFastId && rhj->field <= kMaxFastId &&
          rhj->output.value() <= kMaxFastId) {
        std::uint8_t flags = 0U;
        bool fused_real = false;
        if (pc + 1U < n && insn_info[pc + 1U].is_leader == 0U) {
          if (const auto* real_aff_ins = InstructionAs<RealAffinityInstruction>(&insns[pc + 1U]);
              real_aff_ins != nullptr && real_aff_ins->input == rhj->output &&
              real_aff_ins->output == rhj->output) {
            flags |= kFastOpFlagReadFieldRealAffinity;
            fused_real = true;
          }
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ReadHashJoinField,
            .flags = flags,
            .a = static_cast<std::uint16_t>(rhj->hash_join.value()),
            .b = static_cast<std::uint16_t>(rhj->field),
            .c = static_cast<std::uint16_t>(rhj->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (fused_real) {
          fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
          ++pending_steps;
          ++pc;
        }
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* nl = InstructionAs<NullHashJoinInstruction>(&ins); nl != nullptr) {
      if (nl->hash_join.value() <= kMaxFastId) {
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::NullHashJoin,
            .flags = nl->enabled ? std::uint8_t{1U} : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(nl->hash_join.value()),
            .b = 0U,
            .c = 0U,
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* prv = InstructionAs<PreviousInstruction>(&ins); prv != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(prv->cursor);
      if (desc.storage == CursorStorageKind::RowIdTable ||
          desc.storage == CursorStorageKind::Index) {
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::Previous,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(prv->cursor.value()),
            .b = pending_steps,
            .c = 0U,
            .d = prv->previous_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* srid = InstructionAs<SeekRowIdInstruction>(&ins); srid != nullptr) {
      if (srid->mode == RowIdSeekMode::Equal && srid->cursor.value() <= kMaxFastId &&
          srid->key.value() <= kMaxFastId) {
        ++pending_steps;
        const std::uint8_t peek_flag = (srid->cursor.value() < cursor_peek_eligible.size() &&
                                        cursor_peek_eligible[srid->cursor.value()] != 0U)
                                           ? kFastOpFlagSeekPeekOnly
                                           : std::uint8_t{0U};
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::SeekRowIdEqual,
            .flags = peek_flag,
            .a = static_cast<std::uint16_t>(srid->cursor.value()),
            .b = static_cast<std::uint16_t>(srid->key.value()),
            .c = pending_steps,
            .d = srid->missing_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* strid = InstructionAs<SeekTableRowIdInstruction>(&ins);
               strid != nullptr) {
      if (strid->without_rowid_pk_count == 0U && strid->cursor.value() <= kMaxFastId &&
          strid->key.value() <= kMaxFastId) {
        ++pending_steps;
        const std::uint8_t peek_flag = (strid->cursor.value() < cursor_peek_eligible.size() &&
                                        cursor_peek_eligible[strid->cursor.value()] != 0U)
                                           ? kFastOpFlagSeekPeekOnly
                                           : std::uint8_t{0U};
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::SeekTableRowId,
            .flags = peek_flag,
            .a = static_cast<std::uint16_t>(strid->cursor.value()),
            .b = static_cast<std::uint16_t>(strid->key.value()),
            .c = pending_steps,
            .d = 0U,
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* irel = InstructionAs<InsertRelationInstruction>(&ins); irel != nullptr) {
      const auto& rdesc = program_->relation(irel->relation);
      const bool rel_mem = rdesc.relation_purpose == RelationPurpose::Membership ||
                           rdesc.relation_purpose == RelationPurpose::ReusableMembership ||
                           rdesc.relation_purpose == RelationPurpose::ScopedMembership;
      if (rel_mem && irel->relation.value() <= kMaxFastId &&
          irel->first_value.value() <= kMaxFastId && irel->value_count <= kMaxFastId) {
        flush_pending_steps(pc);
        bool pure_rel = true;
        for (const auto& kc : rdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations_.size() ||
              !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
            pure_rel = false;
            break;
          }
        }
        std::uint8_t flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U};
        if (irel->mode == RelationInsertMode::ReplaceExisting) {
          flags |= kFastOpFlagRelReplace;
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::InsertRelation,
            .flags = flags,
            .a = static_cast<std::uint16_t>(irel->relation.value()),
            .b = static_cast<std::uint16_t>(irel->first_value.value()),
            .c = static_cast<std::uint16_t>(irel->value_count),
            .d = irel->duplicate_target.value(),
            .orig_pc = pc,
        });
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* crel = InstructionAs<ContainsRelationInstruction>(&ins);
               crel != nullptr) {
      if (crel->relation.value() <= kMaxFastId && crel->first_key.value() <= kMaxFastId &&
          crel->key_count <= kMaxFastId) {
        flush_pending_steps(pc);
        const auto& rdesc = program_->relation(crel->relation);
        bool pure_rel = true;
        for (const auto& kc : rdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations_.size() ||
              !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
            pure_rel = false;
            break;
          }
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ContainsRelation,
            .flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(crel->relation.value()),
            .b = static_cast<std::uint16_t>(crel->first_key.value()),
            .c = static_cast<std::uint16_t>(crel->key_count),
            .d = crel->found_target.value(),
            .orig_pc = pc,
        });
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* sidx = InstructionAs<SeekIndexInstruction>(&ins); sidx != nullptr) {
      const bool is_ge = sidx->mode == IndexSeekMode::GreaterOrEqual;
      const bool is_le =
          (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) && sidx->mode == IndexSeekMode::LessOrEqual;
      if ((is_ge || is_le) && sidx->key_count == 1U && sidx->cursor.value() <= kMaxFastId &&
          sidx->first_key.value() <= kMaxFastId) {
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::SeekIndex1,
            .flags = is_le ? kFastOpFlagSeekIndexLe : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(sidx->cursor.value()),
            .b = static_cast<std::uint16_t>(sidx->first_key.value()),
            .c = pending_steps,
            .d = sidx->missing_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* chk = InstructionAs<CheckIndexRangeInstruction>(&ins); chk != nullptr) {
      const ReadCursorDescriptor& cdesc = program_->cursor(chk->cursor);
      if (chk->key_count == 1U && chk->cursor.value() <= kMaxFastId &&
          chk->first_key.value() <= kMaxFastId && !cdesc.index_columns.empty()) {
        ++pending_steps;
        auto flags =
            static_cast<std::uint8_t>((static_cast<std::uint8_t>(chk->mode) & 0x03U) << 1U);
        if (cdesc.index_columns[0].order == BytecodeSortOrder::Descending) {
          flags |= kFastOpFlagIndexDesc;
        }
        const std::uint32_t cidx = cdesc.index_columns[0].collation.value();
        if (cidx < resolved_collations_.size() &&
            resolved_collations_[cidx] == &BinaryCollation()) {
          flags |= kFastOpFlagIndexBin;
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::CheckIndexRange1,
            .flags = flags,
            .a = static_cast<std::uint16_t>(chk->cursor.value()),
            .b = static_cast<std::uint16_t>(chk->first_key.value()),
            .c = pending_steps,
            .d = chk->end_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* isrt = InstructionAs<InsertSorterInstruction>(&ins); isrt != nullptr) {
      if (isrt->sorter.value() <= kMaxFastId && isrt->first_value.value() <= kMaxFastId &&
          isrt->value_count <= kMaxFastId) {
        flush_pending_steps(pc);
        const auto& sdesc = program_->sorter(isrt->sorter);
        bool pure_srt = true;
        for (const auto& kc : sdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations_.size() ||
              !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
            pure_srt = false;
            break;
          }
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::InsertSorter,
            .flags = pure_srt ? kFastOpFlagSorterPure : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(isrt->sorter.value()),
            .b = static_cast<std::uint16_t>(isrt->first_value.value()),
            .c = static_cast<std::uint16_t>(isrt->value_count),
            .d = 0U,
            .orig_pc = pc,
        });
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* rsf = InstructionAs<ReadSorterFieldInstruction>(&ins); rsf != nullptr) {
      if (rsf->sorter.value() <= kMaxFastId && rsf->field <= kMaxFastId &&
          rsf->output.value() <= kMaxFastId) {
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ReadSorterField,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(rsf->sorter.value()),
            .b = static_cast<std::uint16_t>(rsf->field),
            .c = static_cast<std::uint16_t>(rsf->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
    } else if (const auto* nsrt = InstructionAs<NextSorterInstruction>(&ins); nsrt != nullptr) {
      if (nsrt->sorter.value() <= kMaxFastId) {
        ++pending_steps;
        const auto& sdesc = program_->sorter(nsrt->sorter);
        bool pure_srt = true;
        for (const auto& kc : sdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations_.size() ||
              !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
            pure_srt = false;
            break;
          }
        }
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::NextSorter,
            .flags = pure_srt ? kFastOpFlagSorterPure : std::uint8_t{0U},
            .a = static_cast<std::uint16_t>(nsrt->sorter.value()),
            .b = 0U,
            .c = pending_steps,
            .d = nsrt->next_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (const auto* row = InstructionAs<ResultRowInstruction>(&ins); row != nullptr) {
      if (row->count <= kMaxFastId) {
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::ResultRow,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(row->first.value()),
            .b = static_cast<std::uint16_t>(row->count),
            .c = pending_steps,
            .d = 0U,
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
    } else if (IsInstruction<HaltInstruction>(ins)) {
      ++pending_steps;
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::Halt,
          .flags = 0U,
          .a = pending_steps,
          .b = 0U,
          .c = 0U,
          .d = 0U,
          .orig_pc = pc,
      });
      pending_steps = 0U;
      raw_field_cache.clear();
      real_field_cache.clear();
      continue;
    }

    // Fallback to original instruction dispatch.
    ++pending_steps;
    fast_ops_.ops.push_back(FastOp{
        .op = FastOpCode::FallbackOrig,
        .flags = 0U,
        .a = pending_steps,
        .b = 0U,
        .c = 0U,
        .d = 0U,
        .orig_pc = pc,
    });
    pending_steps = 0U;
    if (!IsPureValueInstruction(kind)) {
      raw_field_cache.clear();
      real_field_cache.clear();
    }
  }

  flush_pending_steps(static_cast<std::uint32_t>(n));
  fast_ops_.orig_to_fast_pc[n] = static_cast<std::uint32_t>(fast_ops_.ops.size());

  // Patch jump targets from original PCs to compacted FastOp PCs and mark backward edges.
  for (std::uint32_t fpc = 0U; fpc < fast_ops_.ops.size(); ++fpc) {
    FastOp& fop = fast_ops_.ops[fpc];
    switch (fop.op) {
      case FastOpCode::Jump:
      case FastOpCode::JumpIfTrue:
      case FastOpCode::JumpIfFalse:
      case FastOpCode::JumpIfTrueOrNull:
      case FastOpCode::JumpIfFalseOrNull:
      case FastOpCode::JumpIfNull:
      case FastOpCode::JumpIfNotNull:
      case FastOpCode::JumpIfCmpEq:
      case FastOpCode::JumpIfCmpNe:
      case FastOpCode::JumpIfCmpLt:
      case FastOpCode::JumpIfCmpLe:
      case FastOpCode::JumpIfCmpGt:
      case FastOpCode::JumpIfCmpGe:
      case FastOpCode::JumpIfCmpIs:
      case FastOpCode::JumpIfCmpIsNot:
      case FastOpCode::Next:
      case FastOpCode::Previous:
      case FastOpCode::SeekRowIdEqual:
      case FastOpCode::SeekIndex1:
      case FastOpCode::CheckIndexRange1:
      case FastOpCode::InsertRelation:
      case FastOpCode::ContainsRelation:
      case FastOpCode::NextSorter:
      case FastOpCode::ProbeHashJoin:
      case FastOpCode::NextHashJoin: {
        const std::uint32_t target = fast_ops_.orig_to_fast_pc[fop.d];
        fop.d = target;
        if (target <= fpc) {
          fop.flags |= kFastOpFlagBackward;
        }
        break;
      }
      case FastOpCode::CheckHashJoin: {
        const std::uint32_t ready_target = fast_ops_.orig_to_fast_pc[fop.b];
        const std::uint32_t empty_target = fast_ops_.orig_to_fast_pc[fop.d];
        if (ready_target > kMaxFastId) {
          fop.op = FastOpCode::FallbackOrig;
          fop.flags = 0U;
          fop.a = fop.c;
          fop.b = 0U;
          fop.c = 0U;
          fop.d = 0U;
        } else {
          fop.b = static_cast<std::uint16_t>(ready_target);
          fop.d = empty_target;
          if (ready_target <= fpc) {
            fop.flags |= kFastOpFlagBackward;
          }
          if (empty_target <= fpc) {
            fop.flags |= kFastOpFlagCheckHashJoinEmptyBack;
          }
        }
        break;
      }
      default:
        break;
    }
  }
  // Post-pass: mark single-epoch non-escaping ReadField and Substr FastOps for zero-copy
  // ephemeral borrowing (kFlagEphemeralBorrow) directly into the pinned cursor leaf page.
  const std::size_t nf = fast_ops_.ops.size();
  if (nf > 0U && nregs > 0U) {
    SmallBuffer<FastInsnPass2, 256U> fast_insn(nf, FastInsnPass2{});
    fast_insn[0].is_leader = 1U;
    // Propagate all original basic-block leaders (including jump targets of FallbackOrig
    // instructions such as SeekRowId, SeekIndex, Once, Previous, Rewind, CheckIndexRange, etc.).
    for (std::size_t orig_pc = 0U; orig_pc < n; ++orig_pc) {
      if (insn_info[orig_pc].is_leader != 0U) {
        const std::uint32_t target_fpc = fast_ops_.orig_to_fast_pc[orig_pc];
        if (target_fpc < nf) {
          fast_insn[target_fpc].is_leader = 1U;
        }
      }
    }
    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      const FastOp& fop = fast_ops_.ops[fpc];
      switch (fop.op) {
        case FastOpCode::Jump:
        case FastOpCode::JumpIfTrue:
        case FastOpCode::JumpIfFalse:
        case FastOpCode::JumpIfTrueOrNull:
        case FastOpCode::JumpIfFalseOrNull:
        case FastOpCode::JumpIfNull:
        case FastOpCode::JumpIfNotNull:
        case FastOpCode::JumpIfCmpEq:
        case FastOpCode::JumpIfCmpNe:
        case FastOpCode::JumpIfCmpLt:
        case FastOpCode::JumpIfCmpLe:
        case FastOpCode::JumpIfCmpGt:
        case FastOpCode::JumpIfCmpGe:
        case FastOpCode::JumpIfCmpIs:
        case FastOpCode::JumpIfCmpIsNot:
        case FastOpCode::Next:
        case FastOpCode::Previous:
        case FastOpCode::SeekRowIdEqual:
        case FastOpCode::SeekIndex1:
        case FastOpCode::CheckIndexRange1:
        case FastOpCode::InsertRelation:
        case FastOpCode::ContainsRelation:
        case FastOpCode::NextSorter:
        case FastOpCode::ProbeHashJoin:
        case FastOpCode::NextHashJoin:
          if (fop.d < nf) {
            fast_insn[fop.d].is_leader = 1U;
          }
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        case FastOpCode::CheckHashJoin:
          if (fop.b < nf) {
            fast_insn[fop.b].is_leader = 1U;
          }
          if (fop.d < nf) {
            fast_insn[fop.d].is_leader = 1U;
          }
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        case FastOpCode::ResultRow:
        case FastOpCode::Halt:
        case FastOpCode::FallbackOrig:
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        default:
          break;
      }
    }

    std::uint32_t cur_epoch = 0U;
    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      const FastOp& fop = fast_ops_.ops[fpc];
      if (fast_insn[fpc].is_leader != 0U) {
        ++cur_epoch;
      }
      bool barrier = false;
      switch (fop.op) {
        case FastOpCode::Next:
        case FastOpCode::Previous:
        case FastOpCode::SeekRowIdEqual:
        case FastOpCode::SeekTableRowId:
        case FastOpCode::SeekIndex1:
        case FastOpCode::CheckIndexRange1:
        case FastOpCode::NextSorter:
        case FastOpCode::ProbeHashJoin:
        case FastOpCode::NextHashJoin:
        case FastOpCode::NullHashJoin:
        case FastOpCode::StepAggregate:
        case FastOpCode::ResultRow:
        case FastOpCode::Halt:
        case FastOpCode::FallbackOrig:
          barrier = true;
          break;
        case FastOpCode::InsertRelation:
        case FastOpCode::ContainsRelation:
          barrier = ((fop.flags & kFastOpFlagRelPure) == 0U);
          break;
        case FastOpCode::InsertSorter:
          barrier = ((fop.flags & kFastOpFlagSorterPure) == 0U);
          break;
        case FastOpCode::StepHashGroup:
          barrier = (fop.flags == 0U);
          break;
        case FastOpCode::BuildHashJoin:
          barrier = ((fop.flags & kFastOpFlagHashJoinPure) == 0U);
          break;
        case FastOpCode::CmpEq:
        case FastOpCode::CmpNe:
        case FastOpCode::CmpLt:
        case FastOpCode::CmpLe:
        case FastOpCode::CmpGt:
        case FastOpCode::CmpGe:
        case FastOpCode::CmpIs:
        case FastOpCode::CmpIsNot:
        case FastOpCode::JumpIfCmpEq:
        case FastOpCode::JumpIfCmpNe:
        case FastOpCode::JumpIfCmpLt:
        case FastOpCode::JumpIfCmpLe:
        case FastOpCode::JumpIfCmpGt:
        case FastOpCode::JumpIfCmpGe:
        case FastOpCode::JumpIfCmpIs:
        case FastOpCode::JumpIfCmpIsNot: {
          const auto& orig_cmp = InstructionGet<CompareInstruction>(insns[fop.orig_pc]);
          const std::uint32_t coll_idx = orig_cmp.collation.value();
          barrier = coll_idx >= resolved_collations_.size() ||
                    !IsBuiltinCollationPtr(resolved_collations_[coll_idx]);
          break;
        }
        default:
          break;
      }
      if (barrier) {
        ++cur_epoch;
        fast_insn[fpc].epoch = cur_epoch;
        ++cur_epoch;
      } else {
        fast_insn[fpc].epoch = cur_epoch;
      }
    }

    SmallBuffer<FastRegPass2, 64U> fast_reg(nregs, FastRegPass2{});

    const auto note_fast_write = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
      if (r < nregs) {
        FastRegPass2& entry = fast_reg[r];
        ++entry.write_count;
        entry.def_pc = fpc;
        entry.def_epoch = fast_insn[fpc].epoch;
      }
    };
    const auto note_fast_read = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
      if (r < nregs) {
        FastRegPass2& entry = fast_reg[r];
        ++entry.read_count;
        if (fpc < entry.min_read_pc) {
          entry.min_read_pc = fpc;
        }
        const std::uint32_t ep = fast_insn[fpc].epoch;
        if (ep < entry.min_read_epoch) {
          entry.min_read_epoch = ep;
        }
        if (ep > entry.max_read_epoch) {
          entry.max_read_epoch = ep;
        }
      }
    };

    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      const FastOp& fop = fast_ops_.ops[fpc];
      switch (fop.op) {
        case FastOpCode::Add:
        case FastOpCode::Subtract:
        case FastOpCode::Multiply:
        case FastOpCode::Divide:
        case FastOpCode::Remainder:
        case FastOpCode::BitwiseAnd:
        case FastOpCode::BitwiseOr:
        case FastOpCode::ShiftLeft:
        case FastOpCode::ShiftRight:
        case FastOpCode::LogicalAnd:
        case FastOpCode::LogicalOr:
        case FastOpCode::CmpEq:
        case FastOpCode::CmpNe:
        case FastOpCode::CmpLt:
        case FastOpCode::CmpLe:
        case FastOpCode::CmpGt:
        case FastOpCode::CmpGe:
        case FastOpCode::CmpIs:
        case FastOpCode::CmpIsNot:
          note_fast_read(fop.a, fpc);
          note_fast_read(fop.b, fpc);
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::Negate:
        case FastOpCode::BitwiseNot:
        case FastOpCode::LogicalNot:
        case FastOpCode::Copy:
        case FastOpCode::RealAffinity:
          note_fast_read(fop.a, fpc);
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::ApplyAffinity:
          note_fast_read(fop.a, fpc);
          if (fop.a < nregs) {
            reg_info[fop.a].disqualified_borrow = 1U;
          }
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::JumpIfCmpEq:
        case FastOpCode::JumpIfCmpNe:
        case FastOpCode::JumpIfCmpLt:
        case FastOpCode::JumpIfCmpLe:
        case FastOpCode::JumpIfCmpGt:
        case FastOpCode::JumpIfCmpGe:
        case FastOpCode::JumpIfCmpIs:
        case FastOpCode::JumpIfCmpIsNot:
          note_fast_read(fop.a, fpc);
          note_fast_read(fop.b, fpc);
          break;
        case FastOpCode::JumpIfTrue:
        case FastOpCode::JumpIfFalse:
        case FastOpCode::JumpIfTrueOrNull:
        case FastOpCode::JumpIfFalseOrNull:
        case FastOpCode::JumpIfNull:
        case FastOpCode::JumpIfNotNull:
          note_fast_read(fop.a, fpc);
          break;
        case FastOpCode::LoadConstant:
        case FastOpCode::LoadParameter:
        case FastOpCode::ReadField:
        case FastOpCode::ReadRowId:
        case FastOpCode::ReadHashJoinField:
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::CallScalar:
          for (std::uint32_t i = 0U; i < fop.b; ++i) {
            note_fast_read(static_cast<std::uint32_t>(fop.a) + i, fpc);
          }
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::CallColumnScalar:
          note_fast_write(fop.d, fpc);
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::StepAggregate:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::StepHashGroup:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if (fop.flags == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::BuildHashJoin:
        case FastOpCode::ProbeHashJoin:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagHashJoinPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::InsertRelation:
        case FastOpCode::ContainsRelation:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagRelPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::InsertSorter:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagSorterPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::ReadSorterField:
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::SeekRowIdEqual:
        case FastOpCode::SeekTableRowId:
        case FastOpCode::SeekIndex1:
        case FastOpCode::CheckIndexRange1:
          note_fast_read(fop.b, fpc);
          if (fop.b < nregs) {
            reg_info[fop.b].disqualified_borrow = 1U;
          }
          break;
        case FastOpCode::NextSorter:
        case FastOpCode::Previous:
        case FastOpCode::CheckHashJoin:
        case FastOpCode::NextHashJoin:
        case FastOpCode::NullHashJoin:
          break;
        case FastOpCode::ResultRow:
          for (std::uint32_t i = 0U; i < fop.b; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.a) + i;
            note_fast_read(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::Jump:
        case FastOpCode::Next:
        case FastOpCode::AddSteps:
        case FastOpCode::Halt:
        case FastOpCode::FallbackOrig:
          break;
      }
    }

    const auto can_borrow_reg = [&](std::uint32_t r, std::uint32_t fpc) noexcept -> bool {
      if (r >= nregs) {
        return false;
      }
      const RegPass1& p1 = reg_info[r];
      const FastRegPass2& p2 = fast_reg[r];
      const std::uint32_t ep = fast_insn[fpc].epoch;
      return p1.disqualified_borrow == 0U && p1.write_count == 1U && p2.write_count == 1U &&
             p2.def_pc == fpc && p2.read_count > 0U && p2.min_read_pc > fpc &&
             p2.min_read_epoch == ep && p2.max_read_epoch == ep;
    };

    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      FastOp& fop = fast_ops_.ops[fpc];
      if (fop.op == FastOpCode::ReadField) {
        if ((fop.flags & kFastOpFlagReadFieldRecord) != 0U && can_borrow_reg(fop.c, fpc) &&
            (fop.a >= cursor_peek_eligible.size() || cursor_peek_eligible[fop.a] == 0U)) {
          fop.flags |= kFastOpFlagReadFieldBorrow;
          fast_reg[fop.c].is_ephemeral = 1U;
        }
      } else if (fop.op == FastOpCode::ReadHashJoinField) {
        if (can_borrow_reg(fop.c, fpc)) {
          fop.flags |= kFastOpFlagReadFieldBorrow;
          fast_reg[fop.c].is_ephemeral = 1U;
        }
      } else if (fop.op == FastOpCode::CallScalar) {
        const auto bkind = static_cast<BuiltinScalarKind>(fop.flags & 0x7FU);
        if (bkind == BuiltinScalarKind::Substr && (fop.b == 2U || fop.b == 3U) &&
            (fop.c < fop.a || fop.c >= static_cast<std::uint32_t>(fop.a) + fop.b) &&
            can_borrow_reg(fop.c, fpc)) {
          const std::uint32_t src = fop.a;
          const bool src_immutable_after =
              src < nregs && reg_info[src].write_count <= 1U && fast_reg[src].write_count <= 1U &&
              (fast_reg[src].write_count == 0U || fast_reg[src].def_pc < fpc);
          const bool src_alive_in_epoch =
              src < nregs &&
              (fast_reg[src].is_ephemeral == 0U || fast_reg[src].def_epoch == fast_insn[fpc].epoch);
          if (src_immutable_after && src_alive_in_epoch) {
            fop.flags |= kFastOpFlagCallScalarBorrow;
            fast_reg[fop.c].is_ephemeral = 1U;
          }
        }
      }
    }
  }
}

}  // namespace modern_sqlite
