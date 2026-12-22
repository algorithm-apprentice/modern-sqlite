#ifndef MODERN_SQLITE_SRC_VM_VM_FAST_OPS_BUILD_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_VM_VM_FAST_OPS_BUILD_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "vm_internal.hpp"

namespace modern_sqlite::vm_detail {

inline constexpr std::uint32_t kNoPc = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::uint16_t kMaxFastId = 65534U;
inline constexpr std::uint16_t kStepFlushThreshold = 60000U;

// Shared read-only VM context consumed by FastOp build passes (analysis, lowering, post-pass).
struct FastOpBuildContext {
  const BytecodeProgram& program;
  std::span<const std::uint32_t> resolved_call_slots;
  std::span<const ResolvedCall> resolved_calls;
  std::span<const Collation* const> resolved_collations;
  std::span<const ResolvedHashGroupConfig> hash_groups;
  std::span<const ResolvedHashJoinConfig> hash_joins;
  std::span<const RuntimeAggregate> aggregates;
  std::span<const RuntimeCursor> cursors;
};

struct FastOpPass1Buffers {
  std::span<InsnPass1> insn_info;
  std::span<RegPass1> reg_info;
  std::span<std::uint32_t> cursor_record_reads;
  std::span<std::uint8_t> cursor_peek_eligible;
};

[[nodiscard]] inline bool AllBuiltinCollations(
    std::span<const OrderingColumnMetadata> key_columns,
    std::span<const Collation* const> resolved_collations) noexcept {
  for (const OrderingColumnMetadata& kc : key_columns) {
    const std::uint32_t cidx = kc.collation.value();
    if (cidx >= resolved_collations.size() || !IsBuiltinCollationPtr(resolved_collations[cidx])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] constexpr bool IsMembershipRelationPurpose(RelationPurpose purpose) noexcept {
  return purpose == RelationPurpose::Membership || purpose == RelationPurpose::ReusableMembership ||
         purpose == RelationPurpose::ScopedMembership;
}

void MarkBasicBlockLeaders(const Instruction& ins, std::uint32_t pc, std::size_t insn_count,
                           std::span<InsnPass1> insn_info,
                           std::uint32_t* earliest_back_target = nullptr) noexcept;

void AnalyzeInstructionRegisters(const FastOpBuildContext& ctx, const Instruction& ins,
                                 InstructionLocation loc, std::span<RegPass1> out) noexcept;

void RunFastOpsPass1(const FastOpBuildContext& ctx, FastOpPass1Buffers out,
                     std::vector<HoistedConstant>& hoisted_constants);

void PatchFastOpJumps(std::span<FastOp> ops,
                      std::span<const std::uint32_t> orig_to_fast_pc) noexcept;

void RunFastOpsPostPass(const FastOpBuildContext& ctx, std::span<const InsnPass1> insn_info,
                        std::span<const std::uint8_t> cursor_peek_eligible,
                        std::span<RegPass1> reg_info, VmFastOpProgram& fast_ops);

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_FAST_OPS_BUILD_INTERNAL_HPP_
