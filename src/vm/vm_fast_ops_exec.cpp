#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_fast_ops.hpp"
#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::CountSqliteUtf8Chars;
using vm_detail::DispatchResult;
using vm_detail::EvaluateOrdering;
using vm_detail::FastOp;
using vm_detail::FastOpCode;
using vm_detail::FindSqliteInstrText;
using vm_detail::HoistedConstant;
using vm_detail::IsBuiltinCollationPtr;
using vm_detail::IsPureValueInstruction;
using vm_detail::kFastOpFlagBackward;
using vm_detail::kFastOpFlagBinaryNonNumericCmp;
using vm_detail::kFastOpFlagCallColUseCache;
using vm_detail::kFastOpFlagCallScalarBorrow;
using vm_detail::kFastOpFlagCmpJumpBinaryNonNumeric;
using vm_detail::kFastOpFlagCmpJumpOnMatch;
using vm_detail::kFastOpFlagCmpJumpOnNull;
using vm_detail::kFastOpFlagReadFieldBorrow;
using vm_detail::kFastOpFlagReadFieldRealAffinity;
using vm_detail::kFastOpFlagReadFieldRecord;
using vm_detail::kFastOpFlagReadFieldRowId;
using vm_detail::kFastOpFlagReadFieldUseCache;
using vm_detail::ResolvedCall;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::SliceSqliteSubstrPositive;
using vm_detail::TruthValue;
using vm_detail::ValueByteSize;
using vm_detail::VmError;

}  // namespace

bool Vm::Impl::TryRunFastOps(VmStep& step_out) {
  const FastOp* const ops = fast_ops_.ops.data();
  const Instruction* const orig_insns = program_->instructions().data();
  const std::uint32_t* const orig_to_fast = fast_ops_.orig_to_fast_pc.data();
  SqlValue* const regs = registers_.data();
  const bool allow_format4_ints = record_options_.schema_format >= RecordSchemaFormat::Four;

  if (!fast_ops_constants_loaded_) {
    for (const HoistedConstant& hc : fast_ops_.hoisted_constants) {
      SqlValueAccess::BorrowStable(regs[hc.reg], program_->constant(ConstantId{hc.constant}));
    }
    fast_ops_constants_loaded_ = true;
  }

  const FastOp* pc = ops + orig_to_fast[program_counter_];
  std::uint64_t step_instruction_count = 0U;

  constexpr std::uint32_t kNoActiveCursor = std::numeric_limits<std::uint32_t>::max();
  struct ActiveLeafBatch {
    std::uint32_t cursor_id = kNoActiveCursor;
    BtreeLeafBatch batch{};
    bool is_table = false;
    bool dirty = false;
  };
  ActiveLeafBatch active_batch{};
  std::uint32_t last_next_cursor = kNoActiveCursor;
  bool any_peek_used = false;

  const auto flush_active_batch = [&]() noexcept {
    if (active_batch.cursor_id != kNoActiveCursor) {
      if (active_batch.dirty) {
        RuntimeCursor& crt = cursors_[active_batch.cursor_id];
        if (active_batch.is_table) {
          if (auto* tbl = std::get_if<TableBtreeCursor>(&crt.storage); tbl != nullptr) {
            tbl->CommitLeafIndex(active_batch.batch.current_index);
          }
        } else {
          if (auto* idx = std::get_if<IndexBtreeCursor>(&crt.storage); idx != nullptr) {
            idx->CommitLeafIndex(active_batch.batch.current_index);
          }
        }
        active_batch.dirty = false;
      }
      active_batch.cursor_id = kNoActiveCursor;
    }
  };
  struct ActiveLeafBatchGuard {
    decltype(flush_active_batch)& flush;
    ~ActiveLeafBatchGuard() noexcept { flush(); }
  };
  const ActiveLeafBatchGuard active_batch_guard{flush_active_batch};

  const auto flush_counters = [&]() noexcept {
    if (step_instruction_count != 0U) {
      constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
      if (step_instruction_count >= kMaxU64 - executed_instruction_count_) {
        executed_instruction_count_ = kMaxU64;
      } else {
        executed_instruction_count_ += step_instruction_count;
      }
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions,
                                   step_instruction_count);
    }
  };
  const auto fail_step = [&](std::uint32_t orig_pc, Error error) noexcept -> bool {
    program_counter_ = orig_pc + 1U;
    flush_counters();
    return FailFast(std::move(error));
  };
  const auto check_backward_interrupt = [&](const FastOp& op) -> bool {
    if ((op.flags & kFastOpFlagBackward) != 0U && interrupt_flag_ != nullptr &&
        interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
      program_counter_ = op.orig_pc;
      flush_counters();
      return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
    }
    return true;
  };
  const auto materialize_deferred_peek = [&](RuntimeCursor& crt) -> Status {
    if (!crt.has_deferred_peek_rowid) {
      return {};
    }
    crt.has_deferred_peek_rowid = false;
    if (auto* tbl = std::get_if<TableBtreeCursor>(&crt.storage); tbl != nullptr) {
      auto found = tbl->Seek(crt.fast_rowid, BtreeSeekMode::Equal);
      if (!found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    return {};
  };
  const auto fallback_binary = [&](const FastOp& op) -> bool {
    flush_active_batch();
    BinaryInstruction patched = InstructionGet<BinaryInstruction>(orig_insns[op.orig_pc]);
    patched.left = RegisterId{op.a};
    patched.right = RegisterId{op.b};
    patched.output = RegisterId{op.c};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return fail_step(op.orig_pc, std::move(res.error()));
    }
    return true;
  };
  const auto fallback_unary = [&](const FastOp& op) -> bool {
    flush_active_batch();
    UnaryInstruction patched = InstructionGet<UnaryInstruction>(orig_insns[op.orig_pc]);
    patched.input = RegisterId{op.a};
    patched.output = RegisterId{op.c};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return fail_step(op.orig_pc, std::move(res.error()));
    }
    return true;
  };
  const auto fallback_compare = [&](const FastOp& op) -> bool {
    flush_active_batch();
    CompareInstruction patched = InstructionGet<CompareInstruction>(orig_insns[op.orig_pc]);
    patched.left = RegisterId{op.a};
    patched.right = RegisterId{op.b};
    patched.output = RegisterId{op.c};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return fail_step(op.orig_pc, std::move(res.error()));
    }
    if (!IsBuiltinCollationPtr(resolved_collations_[patched.collation.value()])) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      SyncExternalCursorInvalidation();
    }
    return true;
  };

  const auto exec_compare = [&]<SqlComparison Cmp>(const FastOp& op) -> bool {
    const SqlValue& lhs = regs[op.a];
    const SqlValue& rhs = regs[op.b];
    const SqlValueType lt = lhs.type();
    const SqlValueType rt = rhs.type();
    const auto apply_cmp = [](auto lv, auto rv) constexpr noexcept -> bool {
      if constexpr (Cmp == SqlComparison::Equal || Cmp == SqlComparison::Is) {
        return lv == rv;
      } else if constexpr (Cmp == SqlComparison::NotEqual || Cmp == SqlComparison::IsNot) {
        return lv != rv;
      } else if constexpr (Cmp == SqlComparison::Less) {
        return lv < rv;
      } else if constexpr (Cmp == SqlComparison::LessEqual) {
        return lv <= rv;
      } else if constexpr (Cmp == SqlComparison::Greater) {
        return lv > rv;
      } else {
        return lv >= rv;
      }
    };
    if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
      SqlValueAccess::SetInteger(
          regs[op.c],
          apply_cmp(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Real && rt == SqlValueType::Real) {
      SqlValueAccess::SetInteger(
          regs[op.c], apply_cmp(SqlValueAccess::Real(lhs), SqlValueAccess::Real(rhs)) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Integer && rt == SqlValueType::Real) {
      const std::strong_ordering ord =
          CompareSqlIntegerAndReal(SqlValueAccess::Integer(lhs), SqlValueAccess::Real(rhs));
      SqlValueAccess::SetInteger(regs[op.c], EvaluateOrdering(ord, Cmp) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Real && rt == SqlValueType::Integer) {
      const std::strong_ordering ord =
          CompareSqlRealAndInteger(SqlValueAccess::Real(lhs), SqlValueAccess::Integer(rhs));
      SqlValueAccess::SetInteger(regs[op.c], EvaluateOrdering(ord, Cmp) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
      if constexpr (Cmp == SqlComparison::Is) {
        SqlValueAccess::SetInteger(regs[op.c], lt == rt ? 1 : 0);
      } else if constexpr (Cmp == SqlComparison::IsNot) {
        SqlValueAccess::SetInteger(regs[op.c], lt != rt ? 1 : 0);
      } else {
        SqlValueAccess::SetNull(regs[op.c]);
      }
      return true;
    }
    if (lt == SqlValueType::Text && rt == SqlValueType::Text &&
        (op.flags & kFastOpFlagBinaryNonNumericCmp) != 0U) {
      const std::string_view lv = SqlValueAccess::Text(lhs).bytes();
      const std::string_view rv = SqlValueAccess::Text(rhs).bytes();
      const int c = lv.compare(rv);
      const std::strong_ordering ord = c < 0   ? std::strong_ordering::less
                                       : c > 0 ? std::strong_ordering::greater
                                               : std::strong_ordering::equal;
      SqlValueAccess::SetInteger(regs[op.c], EvaluateOrdering(ord, Cmp) ? 1 : 0);
      return true;
    }
    return fallback_compare(op);
  };

  const auto exec_compare_jump = [&]<SqlComparison Cmp>(const FastOp& op) -> bool {
    step_instruction_count += op.c;
    const SqlValue& lhs = regs[op.a];
    const SqlValue& rhs = regs[op.b];
    const SqlValueType lt = lhs.type();
    const SqlValueType rt = rhs.type();
    const bool jump_on_match = (op.flags & kFastOpFlagCmpJumpOnMatch) != 0U;
    const bool jump_on_null = (op.flags & kFastOpFlagCmpJumpOnNull) != 0U;
    const auto apply_cmp = [](auto lv, auto rv) constexpr noexcept -> bool {
      if constexpr (Cmp == SqlComparison::Equal || Cmp == SqlComparison::Is) {
        return lv == rv;
      } else if constexpr (Cmp == SqlComparison::NotEqual || Cmp == SqlComparison::IsNot) {
        return lv != rv;
      } else if constexpr (Cmp == SqlComparison::Less) {
        return lv < rv;
      } else if constexpr (Cmp == SqlComparison::LessEqual) {
        return lv <= rv;
      } else if constexpr (Cmp == SqlComparison::Greater) {
        return lv > rv;
      } else {
        return lv >= rv;
      }
    };
    bool taken = false;
    if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
      taken =
          (apply_cmp(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)) == jump_on_match);
    } else if (lt == SqlValueType::Real && rt == SqlValueType::Real) {
      taken = (apply_cmp(SqlValueAccess::Real(lhs), SqlValueAccess::Real(rhs)) == jump_on_match);
    } else if (lt == SqlValueType::Integer && rt == SqlValueType::Real) {
      const std::strong_ordering ord =
          CompareSqlIntegerAndReal(SqlValueAccess::Integer(lhs), SqlValueAccess::Real(rhs));
      taken = (EvaluateOrdering(ord, Cmp) == jump_on_match);
    } else if (lt == SqlValueType::Real && rt == SqlValueType::Integer) {
      const std::strong_ordering ord =
          CompareSqlRealAndInteger(SqlValueAccess::Real(lhs), SqlValueAccess::Integer(rhs));
      taken = (EvaluateOrdering(ord, Cmp) == jump_on_match);
    } else if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
      if constexpr (Cmp == SqlComparison::Is) {
        taken = ((lt == rt) == jump_on_match);
      } else if constexpr (Cmp == SqlComparison::IsNot) {
        taken = ((lt != rt) == jump_on_match);
      } else {
        taken = jump_on_null;
      }
    } else if (lt == SqlValueType::Text && rt == SqlValueType::Text &&
               (op.flags & kFastOpFlagCmpJumpBinaryNonNumeric) != 0U) {
      const std::string_view lv = SqlValueAccess::Text(lhs).bytes();
      const std::string_view rv = SqlValueAccess::Text(rhs).bytes();
      const int c = lv.compare(rv);
      const std::strong_ordering ord = c < 0   ? std::strong_ordering::less
                                       : c > 0 ? std::strong_ordering::greater
                                               : std::strong_ordering::equal;
      taken = (EvaluateOrdering(ord, Cmp) == jump_on_match);
    } else {
      flush_active_batch();
      CompareInstruction patched = InstructionGet<CompareInstruction>(orig_insns[op.orig_pc]);
      patched.left = RegisterId{op.a};
      patched.right = RegisterId{op.b};
      DispatchResult res = Execute(op.orig_pc, patched);
      if (!res.has_value()) {
        return fail_step(op.orig_pc, std::move(res.error()));
      }
      if (!IsBuiltinCollationPtr(resolved_collations_[patched.collation.value()])) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
      }
      const SqlValue& out_val = regs[patched.output.value()];
      if (out_val.type() == SqlValueType::Null) {
        taken = jump_on_null;
      } else {
        taken = ((SqlValueAccess::Integer(out_val) != 0) == jump_on_match);
      }
    }
    if (taken) {
      if (!check_backward_interrupt(op)) {
        return false;
      }
      pc = ops + op.d;
    }
    return true;
  };

  while (true) {
    const FastOp op = *pc++;
    switch (op.op) {
      case FastOpCode::Add: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (const auto r = CheckedAdd(lv, rv); r.has_value()) {
            SqlValueAccess::SetInteger(regs[op.c], *r);
          } else {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) + static_cast<double>(rv));
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetReal(regs[op.c], lv + rv);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Subtract: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (const auto r = CheckedSubtract(lv, rv); r.has_value()) {
            SqlValueAccess::SetInteger(regs[op.c], *r);
          } else {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) - static_cast<double>(rv));
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetReal(regs[op.c], lv - rv);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Multiply: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (const auto r = CheckedMultiply(lv, rv); r.has_value()) {
            SqlValueAccess::SetInteger(regs[op.c], *r);
          } else {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) * static_cast<double>(rv));
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetReal(regs[op.c], lv * rv);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Divide: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (rv == 0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else if (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) / static_cast<double>(rv));
          } else {
            SqlValueAccess::SetInteger(regs[op.c], lv / rv);
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          if (rv == 0.0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else {
            SqlValueAccess::SetReal(regs[op.c], lv / rv);
          }
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Remainder: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (rv == 0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else {
            const std::int64_t rem =
                (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) ? 0 : (lv % rv);
            SqlValueAccess::SetInteger(regs[op.c], rem);
          }
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::BitwiseAnd: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], BitwiseAnd(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::BitwiseOr: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], BitwiseOr(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ShiftLeft: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], ShiftInteger(ShiftArguments{.value = SqlValueAccess::Integer(lhs),
                                                      .count = SqlValueAccess::Integer(rhs)},
                                       true));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ShiftRight: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], ShiftInteger(ShiftArguments{.value = SqlValueAccess::Integer(lhs),
                                                      .count = SqlValueAccess::Integer(rhs)},
                                       false));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::LogicalAnd: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c],
              (SqlValueAccess::Integer(lhs) != 0 && SqlValueAccess::Integer(rhs) != 0) ? 1 : 0);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::LogicalOr: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c],
              (SqlValueAccess::Integer(lhs) != 0 || SqlValueAccess::Integer(rhs) != 0) ? 1 : 0);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Negate: {
        const SqlValue& src = regs[op.a];
        const SqlValueType st = src.type();
        if (st == SqlValueType::Integer) {
          const std::int64_t v = SqlValueAccess::Integer(src);
          if (v == std::numeric_limits<std::int64_t>::min()) {
            SqlValueAccess::SetReal(regs[op.c], -static_cast<double>(v));
          } else {
            SqlValueAccess::SetInteger(regs[op.c], -v);
          }
          continue;
        }
        if (st == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.c], -SqlValueAccess::Real(src));
          continue;
        }
        if (st == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_unary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::BitwiseNot: {
        const SqlValue& src = regs[op.a];
        if (src.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], BitwiseNot(SqlValueAccess::Integer(src)));
          continue;
        }
        if (src.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_unary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::LogicalNot: {
        const SqlValue& src = regs[op.a];
        const SqlValueType st = src.type();
        if (st == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src) == 0 ? 1 : 0);
          continue;
        }
        if (st == SqlValueType::Real) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Real(src) == 0.0 ? 1 : 0);
          continue;
        }
        if (st == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_unary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::CmpEq:
        if (!exec_compare.template operator()<SqlComparison::Equal>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpNe:
        if (!exec_compare.template operator()<SqlComparison::NotEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpLt:
        if (!exec_compare.template operator()<SqlComparison::Less>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpLe:
        if (!exec_compare.template operator()<SqlComparison::LessEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpGt:
        if (!exec_compare.template operator()<SqlComparison::Greater>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpGe:
        if (!exec_compare.template operator()<SqlComparison::GreaterEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpIs:
        if (!exec_compare.template operator()<SqlComparison::Is>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpIsNot:
        if (!exec_compare.template operator()<SqlComparison::IsNot>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpEq:
        if (!exec_compare_jump.template operator()<SqlComparison::Equal>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpNe:
        if (!exec_compare_jump.template operator()<SqlComparison::NotEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpLt:
        if (!exec_compare_jump.template operator()<SqlComparison::Less>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpLe:
        if (!exec_compare_jump.template operator()<SqlComparison::LessEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpGt:
        if (!exec_compare_jump.template operator()<SqlComparison::Greater>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpGe:
        if (!exec_compare_jump.template operator()<SqlComparison::GreaterEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpIs:
        if (!exec_compare_jump.template operator()<SqlComparison::Is>(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpIsNot:
        if (!exec_compare_jump.template operator()<SqlComparison::IsNot>(op)) {
          return false;
        }
        continue;
      case FastOpCode::Jump:
        step_instruction_count += op.a;
        if (!check_backward_interrupt(op)) {
          return false;
        }
        pc = ops + op.d;
        continue;
      case FastOpCode::JumpIfTrue: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) != 0)
                               : (TruthValue(input) == SqlTruthValue::True);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfFalse: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) == 0)
                               : (TruthValue(input) == SqlTruthValue::False);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfTrueOrNull: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) != 0)
                               : (TruthValue(input) != SqlTruthValue::False);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfFalseOrNull: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) == 0)
                               : (TruthValue(input) != SqlTruthValue::True);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfNull: {
        step_instruction_count += op.b;
        if (regs[op.a].type() == SqlValueType::Null) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfNotNull: {
        step_instruction_count += op.b;
        if (regs[op.a].type() != SqlValueType::Null) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::LoadConstant:
        SqlValueAccess::BorrowStable(regs[op.c], program_->constant(ConstantId{op.a}));
        continue;
      case FastOpCode::LoadParameter:
        SqlValueAccess::BorrowStable(regs[op.c], parameters_[op.a]);
        continue;
      case FastOpCode::Copy: {
        const SqlValue& src = regs[op.a];
        const SqlValueType t = src.type();
        const std::uint8_t st = src.subtype();
        if (t == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src));
          regs[op.c].set_subtype(st);
          continue;
        }
        if (t == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
          regs[op.c].set_subtype(st);
          continue;
        }
        if (t == SqlValueType::Null && !src.has_pointer()) {
          SqlValueAccess::SetNull(regs[op.c]);
          regs[op.c].set_subtype(st);
          continue;
        }
        if (ValueByteSize(src) <= limits_.maximum_value_bytes) {
          auto copied = SqlValueAccess::Copy(regs[op.c], src);
          if (!copied.has_value()) {
            return fail_step(op.orig_pc, std::move(copied.error()));
          }
          continue;
        }
        flush_active_batch();
        const CopyInstruction patched{.input = RegisterId{op.a}, .output = RegisterId{op.c}};
        DispatchResult res = Execute(op.orig_pc, patched);
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        continue;
      }
      case FastOpCode::RealAffinity: {
        const SqlValue& src = regs[op.a];
        const SqlValueType t = src.type();
        if (t == SqlValueType::Integer) {
          SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(src)));
          continue;
        }
        if (t == SqlValueType::Real) {
          if (op.a != op.c) {
            const std::uint8_t st = src.subtype();
            SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
            regs[op.c].set_subtype(st);
          }
          continue;
        }
        if (t == SqlValueType::Null && !src.has_pointer()) {
          if (op.a != op.c) {
            const std::uint8_t st = src.subtype();
            SqlValueAccess::SetNull(regs[op.c]);
            regs[op.c].set_subtype(st);
          }
          continue;
        }
        if (op.a == op.c && (t == SqlValueType::Text || t == SqlValueType::Blob) &&
            ValueByteSize(src) <= limits_.maximum_value_bytes) {
          continue;
        }
        flush_active_batch();
        const RealAffinityInstruction patched{.input = RegisterId{op.a},
                                              .output = RegisterId{op.c}};
        DispatchResult res = Execute(op.orig_pc, patched);
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        continue;
      }
      case FastOpCode::ApplyAffinity: {
        const auto affinity = static_cast<TypeAffinity>(op.flags);
        const SqlValue& src = regs[op.a];
        const SqlValueType t = src.type();
        const std::uint8_t st = src.subtype();
        if (t == SqlValueType::Null && !src.has_pointer()) {
          SqlValueAccess::SetNull(regs[op.c]);
          regs[op.c].set_subtype(st);
          continue;
        }
        if (t == SqlValueType::Integer) {
          if (affinity == TypeAffinity::Real) {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(src)));
            continue;
          }
          if (affinity != TypeAffinity::Text) {
            SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src));
            regs[op.c].set_subtype(st);
            continue;
          }
        } else if (t == SqlValueType::Real) {
          if (affinity == TypeAffinity::None || affinity == TypeAffinity::Blob ||
              affinity == TypeAffinity::Real) {
            SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
            regs[op.c].set_subtype(st);
            continue;
          }
        } else if ((t == SqlValueType::Text &&
                    (affinity == TypeAffinity::None || affinity == TypeAffinity::Blob ||
                     affinity == TypeAffinity::Text)) ||
                   t == SqlValueType::Blob) {
          if (ValueByteSize(src) <= limits_.maximum_value_bytes) {
            if (op.a != op.c) {
              auto copied = SqlValueAccess::Copy(regs[op.c], src);
              if (!copied.has_value()) {
                return fail_step(op.orig_pc, std::move(copied.error()));
              }
            }
            continue;
          }
        }
        try {
          SqlValue converted = modern_sqlite::ApplyAffinity(src.Clone(), affinity);
          if (ValueByteSize(converted) > limits_.maximum_value_bytes) {
            return fail_step(op.orig_pc,
                             VmError(ErrorCode::TooLarge, "value exceeds the configured VM limit"));
          }
          regs[op.c] = std::move(converted);
        } catch (const std::bad_alloc&) {
          return fail_step(op.orig_pc, Error::OutOfMemory());
        } catch (const std::length_error&) {
          return fail_step(op.orig_pc, Error::OutOfMemory());
        }
        continue;
      }
      case FastOpCode::ReadField: {
        RuntimeCursor& rt = cursors_[op.a];
        const bool real_aff = (op.flags & kFastOpFlagReadFieldRealAffinity) != 0U;
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if ((op.flags & kFastOpFlagReadFieldRecord) != 0U) {
            bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
            if (!ready) {
              if (rt.has_deferred_peek_rowid) {
                auto mat = materialize_deferred_peek(rt);
                if (!mat.has_value()) {
                  return fail_step(op.orig_pc, std::move(mat.error()));
                }
              }
              if (active_batch.cursor_id == op.a) {
                flush_active_batch();
              }
              if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
                ByteView local{};
                std::int64_t rid = 0;
                if (tbl->TryBorrowLocalPayload(local, &rid)) {
                  if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                    rt.columns.Invalidate();
                  }
                  rt.row_bytes = local;
                  rt.fast_rowid = rid;
                  rt.column_cache_status = 0;
                  rt.fast_row_counter = fast_row_epoch_;
                  rt.has_fast_local_row = true;
                  rt.has_fast_rowid = true;
                  rt.fast_columns_ready = false;
                  ready = true;
                }
              } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage);
                         idx != nullptr) {
                ByteView local{};
                if (idx->TryBorrowLocalPayload(local)) {
                  if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                    rt.columns.Invalidate();
                  }
                  rt.row_bytes = local;
                  rt.column_cache_status = 0;
                  rt.fast_row_counter = fast_row_epoch_;
                  rt.has_fast_local_row = true;
                  rt.has_fast_rowid = false;
                  rt.fast_columns_ready = false;
                  ready = true;
                }
              }
            }
            if (ready) {
              const bool already_reset =
                  rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
              const bool use_inline =
                  !already_reset && (op.flags & kFastOpFlagReadFieldUseCache) == 0U && op.b <= 3U;
              const FastRecordScalar col =
                  use_inline ? TryReadInlineRecordField(rt.row_bytes, op.b, allow_format4_ints)
                             : rt.columns.TryReadLocalScalar(rt.row_bytes, op.b, already_reset,
                                                             allow_format4_ints);
              if (col.kind == FastRecordScalarKind::Integer) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (real_aff) {
                  SqlValueAccess::SetReal(regs[op.c], static_cast<double>(col.integer_value));
                } else {
                  SqlValueAccess::SetInteger(regs[op.c], col.integer_value);
                }
                continue;
              }
              if (col.kind == FastRecordScalarKind::Real) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetReal(regs[op.c], col.real_value);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Null) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Text) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  if ((op.flags & kFastOpFlagReadFieldBorrow) != 0U) {
                    SqlValueAccess::BorrowEphemeralText(regs[op.c], AsStringView(col.bytes_value));
                  } else {
                    auto copied = SqlValueAccess::CopyText(regs[op.c],
                                                           Utf8View{AsStringView(col.bytes_value)});
                    if (!copied.has_value()) {
                      return fail_step(op.orig_pc, std::move(copied.error()));
                    }
                  }
                  continue;
                }
              }
              if (col.kind == FastRecordScalarKind::Blob) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  if ((op.flags & kFastOpFlagReadFieldBorrow) != 0U) {
                    SqlValueAccess::BorrowEphemeralBlob(regs[op.c], col.bytes_value);
                  } else {
                    auto copied = SqlValueAccess::CopyBlob(regs[op.c], col.bytes_value);
                    if (!copied.has_value()) {
                      return fail_step(op.orig_pc, std::move(copied.error()));
                    }
                  }
                  continue;
                }
              }
            }
          } else if ((op.flags & kFastOpFlagReadFieldRowId) != 0U) {
            if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
              SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
              continue;
            }
            if (rt.has_deferred_peek_rowid) {
              auto mat = materialize_deferred_peek(rt);
              if (!mat.has_value()) {
                return fail_step(op.orig_pc, std::move(mat.error()));
              }
            }
            if (active_batch.cursor_id == op.a) {
              flush_active_batch();
            }
            if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
              ByteView local{};
              std::int64_t rid = 0;
              if (tbl->TryBorrowLocalPayload(local, &rid)) {
                rt.columns.Invalidate();
                rt.row_bytes = local;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.fast_rowid = rid;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
                SqlValueAccess::SetInteger(regs[op.c], rid);
                continue;
              }
            }
          }
        }
        if (rt.has_deferred_peek_rowid) {
          auto mat = materialize_deferred_peek(rt);
          if (!mat.has_value()) {
            return fail_step(op.orig_pc, std::move(mat.error()));
          }
        }
        flush_active_batch();
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<ReadFieldInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        if (any_peek_used) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        }
        SyncExternalCursorInvalidation();
        if (real_aff) {
          DispatchResult ra_res = Execute(
              op.orig_pc + 1U,
              RealAffinityInstruction{.input = RegisterId{op.c}, .output = RegisterId{op.c}});
          if (!ra_res.has_value()) {
            return fail_step(op.orig_pc + 1U, std::move(ra_res.error()));
          }
        }
        continue;
      }
      case FastOpCode::ReadRowId: {
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
            SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
            continue;
          }
          if (rt.has_deferred_peek_rowid) {
            auto mat = materialize_deferred_peek(rt);
            if (!mat.has_value()) {
              return fail_step(op.orig_pc, std::move(mat.error()));
            }
          }
          if (active_batch.cursor_id == op.a) {
            flush_active_batch();
          }
          if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            ByteView local{};
            std::int64_t rid = 0;
            if (tbl->TryBorrowLocalPayload(local, &rid)) {
              rt.columns.Invalidate();
              rt.row_bytes = local;
              rt.column_cache_status = 0;
              rt.fast_row_counter = fast_row_epoch_;
              rt.fast_rowid = rid;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              SqlValueAccess::SetInteger(regs[op.c], rid);
              continue;
            }
          }
        }
        if (rt.has_deferred_peek_rowid) {
          auto mat = materialize_deferred_peek(rt);
          if (!mat.has_value()) {
            return fail_step(op.orig_pc, std::move(mat.error()));
          }
        }
        flush_active_batch();
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<ReadRowIdInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        if (any_peek_used) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        }
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::Next: {
        step_instruction_count += op.b;
        RuntimeCursor& rt = cursors_[op.a];
        if (active_batch.cursor_id == op.a) {
          const std::size_t next_idx = active_batch.batch.current_index + 1U;
          if (next_idx < active_batch.batch.cell_count) {
            if (active_batch.is_table) {
              ByteView local{};
              std::int64_t rid = 0;
              if (active_batch.batch.page->TryDecodeLeafLocalCell(next_idx, local, &rid)) {
                active_batch.batch.current_index = next_idx;
                active_batch.dirty = true;
                if (rt.column_cache_status != 0U) {
                  rt.columns.Invalidate();
                  rt.column_cache_status = 0U;
                }
                rt.row_bytes = local;
                rt.fast_row_counter = fast_row_epoch_;
                rt.fast_rowid = rid;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
                if (!check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
                continue;
              }
            } else {
              ByteView local{};
              if (active_batch.batch.page->TryDecodeLeafLocalCell(next_idx, local, nullptr)) {
                active_batch.batch.current_index = next_idx;
                active_batch.dirty = true;
                if (rt.column_cache_status != 0U) {
                  rt.columns.Invalidate();
                  rt.column_cache_status = 0U;
                }
                rt.row_bytes = local;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = false;
                rt.fast_columns_ready = false;
                if (!check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
                continue;
              }
            }
          }
          flush_active_batch();
        } else if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (active_batch.cursor_id != kNoActiveCursor) {
            flush_active_batch();
          }
          const bool borrow_batch = (last_next_cursor == op.a);
          last_next_cursor = op.a;
          if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            ByteView local{};
            std::int64_t rid = 0;
            bool advanced = false;
            if (borrow_batch) {
              BtreeLeafBatch batch{};
              if (tbl->TryBorrowLeafBatch(batch)) {
                const std::size_t next_idx = batch.current_index + 1U;
                if (next_idx < batch.cell_count &&
                    batch.page->TryDecodeLeafLocalCell(next_idx, local, &rid)) {
                  active_batch.cursor_id = op.a;
                  active_batch.batch = BtreeLeafBatch{
                      .page = batch.page,
                      .current_index = next_idx,
                      .cell_count = batch.cell_count,
                  };
                  active_batch.is_table = true;
                  active_batch.dirty = true;
                  advanced = true;
                }
              }
            } else {
              advanced = tbl->TryNextLeafLocal(local, &rid);
            }
            if (advanced) {
              if (rt.column_cache_status != 0U) {
                rt.columns.Invalidate();
                rt.column_cache_status = 0U;
              }
              rt.row_bytes = local;
              rt.fast_row_counter = fast_row_epoch_;
              rt.fast_rowid = rid;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              if (!check_backward_interrupt(op)) {
                return false;
              }
              pc = ops + op.d;
              continue;
            }
          } else if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
            ByteView local{};
            bool advanced = false;
            if (borrow_batch) {
              BtreeLeafBatch batch{};
              if (idx->TryBorrowLeafBatch(batch)) {
                const std::size_t next_idx = batch.current_index + 1U;
                if (next_idx < batch.cell_count &&
                    batch.page->TryDecodeLeafLocalCell(next_idx, local, nullptr)) {
                  active_batch.cursor_id = op.a;
                  active_batch.batch = BtreeLeafBatch{
                      .page = batch.page,
                      .current_index = next_idx,
                      .cell_count = batch.cell_count,
                  };
                  active_batch.is_table = false;
                  active_batch.dirty = true;
                  advanced = true;
                }
              }
            } else {
              advanced = idx->TryNextLeafLocal(local);
            }
            if (advanced) {
              if (rt.column_cache_status != 0U) {
                rt.columns.Invalidate();
                rt.column_cache_status = 0U;
              }
              rt.row_bytes = local;
              rt.fast_row_counter = fast_row_epoch_;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = false;
              rt.fast_columns_ready = false;
              if (!check_backward_interrupt(op)) {
                return false;
              }
              pc = ops + op.d;
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<NextInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ <= op.orig_pc && !check_backward_interrupt(op)) {
          return false;
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
      case FastOpCode::Previous: {
        step_instruction_count += op.b;
        RuntimeCursor& rt = cursors_[op.a];
        if (active_batch.cursor_id == op.a) {
          if (active_batch.batch.current_index > 0U) {
            const std::size_t prev_idx = active_batch.batch.current_index - 1U;
            if (active_batch.is_table) {
              ByteView local{};
              std::int64_t rid = 0;
              if (active_batch.batch.page->TryDecodeLeafLocalCell(prev_idx, local, &rid)) {
                active_batch.batch.current_index = prev_idx;
                active_batch.dirty = true;
                if (rt.column_cache_status != 0U) {
                  rt.columns.Invalidate();
                  rt.column_cache_status = 0U;
                }
                rt.row_bytes = local;
                rt.fast_row_counter = fast_row_epoch_;
                rt.fast_rowid = rid;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
                if (!check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
                continue;
              }
            } else {
              ByteView local{};
              if (active_batch.batch.page->TryDecodeLeafLocalCell(prev_idx, local, nullptr)) {
                active_batch.batch.current_index = prev_idx;
                active_batch.dirty = true;
                if (rt.column_cache_status != 0U) {
                  rt.columns.Invalidate();
                  rt.column_cache_status = 0U;
                }
                rt.row_bytes = local;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = false;
                rt.fast_columns_ready = false;
                if (!check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
                continue;
              }
            }
          }
          flush_active_batch();
        } else if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (active_batch.cursor_id != kNoActiveCursor) {
            flush_active_batch();
          }
          if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            BtreeLeafBatch batch{};
            ByteView local{};
            std::int64_t rid = 0;
            if (tbl->TryBorrowLeafBatch(batch) && batch.current_index > 0U &&
                batch.page->TryDecodeLeafLocalCell(batch.current_index - 1U, local, &rid)) {
              active_batch.cursor_id = op.a;
              active_batch.batch = BtreeLeafBatch{
                  .page = batch.page,
                  .current_index = batch.current_index - 1U,
                  .cell_count = batch.cell_count,
              };
              active_batch.is_table = true;
              active_batch.dirty = true;
              if (rt.column_cache_status != 0U) {
                rt.columns.Invalidate();
                rt.column_cache_status = 0U;
              }
              rt.row_bytes = local;
              rt.fast_row_counter = fast_row_epoch_;
              rt.fast_rowid = rid;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              if (!check_backward_interrupt(op)) {
                return false;
              }
              pc = ops + op.d;
              continue;
            }
          } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
            BtreeLeafBatch batch{};
            ByteView local{};
            if (idx->TryBorrowLeafBatch(batch) && batch.current_index > 0U &&
                batch.page->TryDecodeLeafLocalCell(batch.current_index - 1U, local, nullptr)) {
              active_batch.cursor_id = op.a;
              active_batch.batch = BtreeLeafBatch{
                  .page = batch.page,
                  .current_index = batch.current_index - 1U,
                  .cell_count = batch.cell_count,
              };
              active_batch.is_table = false;
              active_batch.dirty = true;
              if (rt.column_cache_status != 0U) {
                rt.columns.Invalidate();
                rt.column_cache_status = 0U;
              }
              rt.row_bytes = local;
              rt.fast_row_counter = fast_row_epoch_;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = false;
              rt.fast_columns_ready = false;
              if (!check_backward_interrupt(op)) {
                return false;
              }
              pc = ops + op.d;
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<PreviousInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ <= op.orig_pc && !check_backward_interrupt(op)) {
          return false;
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
      case FastOpCode::CallColumnScalar: {
        const auto bkind = static_cast<BuiltinScalarKind>((op.flags & 0x7EU) >> 1U);
        const bool real_aff = (op.flags & 1U) != 0U;
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
          if (!ready) {
            if (active_batch.cursor_id == op.a) {
              flush_active_batch();
            }
            if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
              ByteView local{};
              std::int64_t rid = 0;
              if (tbl->TryBorrowLocalPayload(local, &rid)) {
                if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                  rt.columns.Invalidate();
                }
                rt.row_bytes = local;
                rt.fast_rowid = rid;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
                ready = true;
              }
            } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage);
                       idx != nullptr) {
              ByteView local{};
              if (idx->TryBorrowLocalPayload(local)) {
                if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                  rt.columns.Invalidate();
                }
                rt.row_bytes = local;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = false;
                rt.fast_columns_ready = false;
                ready = true;
              }
            }
          }
          if (ready) {
            const bool already_reset =
                rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
            const bool use_inline =
                !already_reset && (op.flags & kFastOpFlagCallColUseCache) == 0U && op.b <= 3U;
            const FastRecordScalar col =
                use_inline ? TryReadInlineRecordField(rt.row_bytes, op.b, allow_format4_ints)
                           : rt.columns.TryReadLocalScalar(rt.row_bytes, op.b, already_reset,
                                                           allow_format4_ints);
            if (col.kind != FastRecordScalarKind::Fallback &&
                col.kind != FastRecordScalarKind::Missing) {
              if (!use_inline) {
                rt.fast_columns_ready = true;
              }
              if (bkind == BuiltinScalarKind::Length) {
                if (col.kind == FastRecordScalarKind::Null) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetNull(regs[op.c]);
                  continue;
                }
                if (col.kind == FastRecordScalarKind::Text &&
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  const std::size_t nchars = CountSqliteUtf8Chars(AsStringView(col.bytes_value));
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(nchars));
                  continue;
                }
                if (col.kind == FastRecordScalarKind::Blob &&
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetInteger(regs[op.c],
                                             static_cast<std::int64_t>(col.bytes_value.size()));
                  continue;
                }
              } else if (bkind == BuiltinScalarKind::OctetLength) {
                if (col.kind == FastRecordScalarKind::Null) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetNull(regs[op.c]);
                  continue;
                }
                if ((col.kind == FastRecordScalarKind::Text ||
                     col.kind == FastRecordScalarKind::Blob) &&
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetInteger(regs[op.c],
                                             static_cast<std::int64_t>(col.bytes_value.size()));
                  continue;
                }
              } else if (bkind == BuiltinScalarKind::Typeof) {
                if ((col.kind != FastRecordScalarKind::Text &&
                     col.kind != FastRecordScalarKind::Blob) ||
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  std::string_view type_name;
                  switch (col.kind) {
                    case FastRecordScalarKind::Null:
                      type_name = "null";
                      break;
                    case FastRecordScalarKind::Integer:
                      type_name = real_aff ? "real" : "integer";
                      break;
                    case FastRecordScalarKind::Real:
                      type_name = "real";
                      break;
                    case FastRecordScalarKind::Text:
                      type_name = "text";
                      break;
                    case FastRecordScalarKind::Blob:
                      type_name = "blob";
                      break;
                    case FastRecordScalarKind::Missing:
                    case FastRecordScalarKind::Fallback:
                      break;
                  }
                  if (type_name.size() <= limits_.maximum_value_bytes) {
                    SqlValueAccess::SetNull(regs[op.d]);
                    auto copied = SqlValueAccess::CopyText(regs[op.c], Utf8View{type_name});
                    if (!copied.has_value()) {
                      return fail_step(op.orig_pc, std::move(copied.error()));
                    }
                    continue;
                  }
                }
              }
            }
          }
        }
        flush_active_batch();
        DispatchResult res = Execute(
            op.orig_pc, InstructionGet<CallColumnScalarInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        if (any_peek_used) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        }
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::CallScalar: {
        const ResolvedCall& call = resolved_calls_[op.d];
        const auto bkind = static_cast<BuiltinScalarKind>(op.flags & 0x7FU);
        const std::uint32_t arg_base = op.a;
        const std::uint32_t arg_count = op.b;
        switch (bkind) {
          case BuiltinScalarKind::Abs:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Integer) {
                const std::int64_t v = SqlValueAccess::Integer(a0);
                if (v != std::numeric_limits<std::int64_t>::min()) {
                  SqlValueAccess::SetInteger(regs[op.c], v < 0 ? -v : v);
                  continue;
                }
              } else if (t0 == SqlValueType::Real) {
                const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(a0));
                constexpr std::uint64_t kMagnitudeMask = 0x7fffffffffffffffULL;
                const std::uint64_t mag = bits & kMagnitudeMask;
                const auto abs_val = std::bit_cast<double>(mag != 0ULL ? mag : bits);
                SqlValueAccess::SetReal(regs[op.c], abs_val);
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Sqrt:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Real || t0 == SqlValueType::Integer) {
                const double d = t0 == SqlValueType::Real
                                     ? SqlValueAccess::Real(a0)
                                     : static_cast<double>(SqlValueAccess::Integer(a0));
                if (d < 0.0) {
                  SqlValueAccess::SetNull(regs[op.c]);
                } else {
                  SqlValueAccess::SetReal(regs[op.c], std::sqrt(d));
                }
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Length:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Text) {
                const std::size_t nchars = CountSqliteUtf8Chars(SqlValueAccess::Text(a0).bytes());
                SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(nchars));
                continue;
              }
              if (t0 == SqlValueType::Blob) {
                SqlValueAccess::SetInteger(
                    regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Blob(a0).size()));
                continue;
              }
            }
            break;
          case BuiltinScalarKind::OctetLength:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Text) {
                SqlValueAccess::SetInteger(
                    regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Text(a0).bytes().size()));
                continue;
              }
              if (t0 == SqlValueType::Blob) {
                SqlValueAccess::SetInteger(
                    regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Blob(a0).size()));
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Substr:
            if ((arg_count == 2U || arg_count == 3U) &&
                (op.c < arg_base || op.c >= arg_base + arg_count)) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValue& a1 = regs[arg_base + 1U];
              const bool has_len = arg_count == 3U;
              if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null ||
                  (has_len && regs[arg_base + 2U].type() == SqlValueType::Null)) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Integer &&
                  (!has_len || regs[arg_base + 2U].type() == SqlValueType::Integer)) {
                const std::int64_t start = SqlValueAccess::Integer(a1);
                const std::optional<std::int64_t> len =
                    has_len
                        ? std::optional<std::int64_t>{SqlValueAccess::Integer(regs[arg_base + 2U])}
                        : std::nullopt;
                if (start >= 1 && (!len.has_value() || *len >= 0)) {
                  const std::string_view slice =
                      SliceSqliteSubstrPositive(SqlValueAccess::Text(a0).bytes(), start, len);
                  if (slice.size() <= limits_.maximum_value_bytes) {
                    if ((op.flags & kFastOpFlagCallScalarBorrow) != 0U) {
                      SqlValueAccess::BorrowEphemeralText(regs[op.c], slice);
                    } else {
                      auto copied = SqlValueAccess::CopyText(regs[op.c], Utf8View{slice});
                      if (!copied.has_value()) {
                        return fail_step(op.orig_pc, std::move(copied.error()));
                      }
                    }
                    continue;
                  }
                }
              }
            }
            break;
          case BuiltinScalarKind::Instr:
            if (arg_count == 2U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValue& a1 = regs[arg_base + 1U];
              if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Text) {
                const std::int64_t found = FindSqliteInstrText(SqlValueAccess::Text(a0).bytes(),
                                                               SqlValueAccess::Text(a1).bytes());
                SqlValueAccess::SetInteger(regs[op.c], found);
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Typeof:
          case BuiltinScalarKind::Other:
            break;
        }
        const std::span<const SqlValue> args =
            arg_count == 0U ? std::span<const SqlValue>{}
                            : std::span<const SqlValue>{regs + arg_base, arg_count};
        const ScalarFunctionContext ctx(*call.collation, ByteCount{limits_.maximum_value_bytes});
        auto value = call.function->Invoke(ctx, args);
        if (!value.has_value()) {
          return fail_step(op.orig_pc, std::move(value.error()));
        }
        auto stored = SetRegister(RegisterId{op.c}, std::move(*value));
        if (!stored.has_value()) {
          return fail_step(op.orig_pc, std::move(stored.error()));
        }
        continue;
      }
      case FastOpCode::StepAggregate: {
        RuntimeAggregate& rt = aggregates_[op.a];
        AggregateState& state = vm_detail::VerifiedOpen(rt.state);
        const std::span<const SqlValue> args =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
        if (rt.function->TryStepFast(state, args, effect)) {
          MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
          continue;
        }
        flush_active_batch();
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<StepAggregateInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::StepHashGroup: {
        vm_detail::RuntimeHashGroup& rt = vm_detail::VerifiedOpen(hash_groups_[op.a]);
        const std::span<const SqlValue> vals =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        Status stepped;
        if (op.flags != 0U) {
          if (rt.TryStepFastIntHit(vals, stepped)) {
            if (!stepped.has_value()) {
              return fail_step(op.orig_pc, std::move(stepped.error()));
            }
            continue;
          }
          stepped = rt.Step(vals, [this]() { return EnsureStatementTemporaryStorage(); });
          if (!stepped.has_value()) {
            return fail_step(op.orig_pc, std::move(stepped.error()));
          }
          continue;
        }
        flush_active_batch();
        stepped = rt.Step(vals, [this]() { return EnsureStatementTemporaryStorage(); });
        if (!stepped.has_value()) {
          return fail_step(op.orig_pc, std::move(stepped.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::CheckHashJoin: {
        step_instruction_count += op.c;
        const vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        if (rt.is_sealed()) {
          if (rt.is_empty()) {
            if ((op.flags & vm_detail::kFastOpFlagCheckHashJoinEmptyBack) != 0U) {
              FastOp back_op = op;
              back_op.flags = vm_detail::kFastOpFlagBackward;
              if (!check_backward_interrupt(back_op)) {
                return false;
              }
            }
            pc = ops + op.d;
          } else {
            if ((op.flags & vm_detail::kFastOpFlagBackward) != 0U &&
                !check_backward_interrupt(op)) {
              return false;
            }
            pc = ops + op.b;
          }
        }
        continue;
      }
      case FastOpCode::BuildHashJoin: {
        vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        const std::span<const SqlValue> vals =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
        if (!pure_hj) {
          flush_active_batch();
        }
        const bool check_ov = hash_join_configs_[op.a].check_deferred_overflow;
        const bool row_ov = check_ov && deferred_sum_overflow_;
        if (check_ov) {
          deferred_sum_overflow_ = false;
        }
        auto built = rt.Build(vals, [this]() { return EnsureStatementTemporaryStorage(); }, row_ov);
        if (!built.has_value()) {
          return fail_step(op.orig_pc, std::move(built.error()));
        }
        if (!pure_hj) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        continue;
      }
      case FastOpCode::ProbeHashJoin: {
        vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        const std::span<const SqlValue> keys =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
        bool found = false;
        if (pure_hj && op.c == 1U && rt.TryProbeFastInt(keys[0], found)) {
          if (!found) {
            if ((op.flags & vm_detail::kFastOpFlagBackward) != 0U &&
                !check_backward_interrupt(op)) {
              return false;
            }
            pc = ops + op.d;
          } else if (rt.current_row_overflowed()) [[unlikely]] {
            return fail_step(op.orig_pc, Error::Create(ErrorCode::Generic, "integer overflow"));
          }
          continue;
        }
        if (!pure_hj) {
          flush_active_batch();
        }
        auto probed = rt.Probe(keys);
        if (!probed.has_value()) {
          return fail_step(op.orig_pc, std::move(probed.error()));
        }
        if (!pure_hj) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        if (!*probed) {
          if ((op.flags & vm_detail::kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        } else if (rt.current_row_overflowed()) [[unlikely]] {
          return fail_step(op.orig_pc, Error::Create(ErrorCode::Generic, "integer overflow"));
        }
        continue;
      }
      case FastOpCode::NextHashJoin: {
        step_instruction_count += op.b;
        vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
        bool found = false;
        if (pure_hj && rt.TryNextFastInt(found)) {
          if (found) {
            if ((op.flags & vm_detail::kFastOpFlagBackward) != 0U &&
                !check_backward_interrupt(op)) {
              return false;
            }
            pc = ops + op.d;
          }
          continue;
        }
        if (!pure_hj) {
          flush_active_batch();
        }
        auto advanced = rt.Next();
        if (!advanced.has_value()) {
          return fail_step(op.orig_pc, std::move(advanced.error()));
        }
        if (!pure_hj) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        if (*advanced) {
          if ((op.flags & vm_detail::kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::ReadHashJoinField: {
        const vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        const SqlValue* val = rt.TryCurrentFieldFast(op.b);
        if (val == nullptr) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        const SqlValueType vt = val->type();
        if (vt == SqlValueType::Integer) {
          if ((op.flags & vm_detail::kFastOpFlagReadFieldRealAffinity) != 0U) {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(*val)));
          } else {
            SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(*val));
            regs[op.c].set_subtype(val->subtype());
          }
          continue;
        }
        if (vt == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(*val));
          regs[op.c].set_subtype(val->subtype());
          continue;
        }
        if (vt == SqlValueType::Null && !val->has_pointer()) {
          SqlValueAccess::SetNull(regs[op.c]);
          regs[op.c].set_subtype(val->subtype());
          continue;
        }
        if (ValueByteSize(*val) > limits_.maximum_value_bytes) {
          return fail_step(op.orig_pc, VmError(ErrorCode::TooLarge,
                                               "hash-join field exceeds the VM value limit"));
        }
        if ((op.flags & vm_detail::kFastOpFlagReadFieldBorrow) != 0U && val->subtype() == 0U) {
          if (vt == SqlValueType::Text) {
            SqlValueAccess::BorrowEphemeralText(regs[op.c], SqlValueAccess::Text(*val).bytes());
            continue;
          }
          if (vt == SqlValueType::Blob) {
            SqlValueAccess::BorrowEphemeralBlob(regs[op.c], SqlValueAccess::Blob(*val));
            continue;
          }
        }
        auto copied = SqlValueAccess::Copy(regs[op.c], *val);
        if (!copied.has_value()) {
          return fail_step(op.orig_pc, std::move(copied.error()));
        }
        continue;
      }
      case FastOpCode::NullHashJoin: {
        vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        rt.SetNullRow(op.flags != 0U);
        continue;
      }
      case FastOpCode::SeekRowIdEqual: {
        step_instruction_count += op.c;
        if (active_batch.cursor_id == op.a) {
          flush_active_batch();
        }
        const SqlValue& key = regs[op.b];
        RuntimeCursor& rt = cursors_[op.a];
        if (key.type() == SqlValueType::Integer) [[likely]] {
          if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            rt.ClearRecordCache();
            if (rt.column_cache.bytes) {
              rt.column_cache.bytes.reset();
            }
            BtreeSeekLocalResult seek_res{};
            const bool peek_only = (op.flags & vm_detail::kFastOpFlagSeekPeekOnly) != 0U;
            const bool seek_ok =
                peek_only ? tbl->TryPeekEqualLocalFast(SqlValueAccess::Integer(key), seek_res)
                          : tbl->TrySeekEqualLocalFast(SqlValueAccess::Integer(key), seek_res);
            if (seek_ok) [[likely]] {
              if (!peek_only && any_peek_used) {
                fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
              }
              if (!seek_res.found) {
                if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
                continue;
              }
              if (peek_only) {
                any_peek_used = true;
              }
              if (!seek_res.local_payload.empty()) {
                rt.row_bytes = seek_res.local_payload;
                rt.fast_rowid = seek_res.rowid;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.has_deferred_peek_rowid = peek_only;
                if (!peek_only && !write_cursors_.empty() && seek_res.leaf_page.value() != 0U &&
                    pager_ != nullptr && program_->cursor(CursorId{op.a}).database_index == 0U) {
                  last_table_root_ = PageNumber(program_->cursor(CursorId{op.a}).root_page.value());
                  last_table_leaf_ = seek_res.leaf_page;
                  last_table_cell_index_ = seek_res.cell_index;
                  last_table_rowid_ = seek_res.rowid;
                  last_table_write_counter_ = column_write_counter_;
                  last_table_data_version_ = pager_->data_version();
                  has_last_table_leaf_hint_ = true;
                }
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<SeekRowIdInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U) {
          if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::SeekTableRowId: {
        step_instruction_count += op.c;
        if (active_batch.cursor_id == op.a) {
          flush_active_batch();
        }
        const SqlValue& key = regs[op.b];
        RuntimeCursor& rt = cursors_[op.a];
        if (key.type() == SqlValueType::Integer) [[likely]] {
          if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            rt.ClearRecordCache();
            if (rt.column_cache.bytes) {
              rt.column_cache.bytes.reset();
            }
            BtreeSeekLocalResult seek_res{};
            const bool peek_only = (op.flags & vm_detail::kFastOpFlagSeekPeekOnly) != 0U;
            const bool seek_ok =
                peek_only ? tbl->TryPeekEqualLocalFast(SqlValueAccess::Integer(key), seek_res)
                          : tbl->TrySeekEqualLocalFast(SqlValueAccess::Integer(key), seek_res);
            if (seek_ok) [[likely]] {
              if (!peek_only && any_peek_used) {
                fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
              }
              if (!seek_res.found) {
                return fail_step(op.orig_pc,
                                 VmError(ErrorCode::Corruption,
                                         "index rowid does not resolve to a table record"));
              }
              if (peek_only) {
                any_peek_used = true;
              }
              if (!seek_res.local_payload.empty()) {
                rt.row_bytes = seek_res.local_payload;
                rt.fast_rowid = seek_res.rowid;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.has_deferred_peek_rowid = peek_only;
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<SeekTableRowIdInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::InsertRelation: {
        ++step_instruction_count;
        const bool pure_rel = (op.flags & vm_detail::kFastOpFlagRelPure) != 0U;
        if (!pure_rel) {
          flush_active_batch();
        }
        EphemeralRelation& runtime = Relation(RelationId{op.a});
        const std::span<const SqlValue> values{regs + op.b, op.c};
        InvalidateRelationBorrower(RelationId{op.a});
        const EphemeralInsertMode mode = (op.flags & vm_detail::kFastOpFlagRelReplace) != 0U
                                             ? EphemeralInsertMode::ReplaceExisting
                                             : EphemeralInsertMode::KeepExisting;
        auto inserted = runtime.InsertValues(values, mode);
        if (!inserted.has_value()) {
          return fail_step(op.orig_pc, std::move(inserted.error()));
        }
        if (!pure_rel) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        if (*inserted != EphemeralInsertResult::Inserted) {
          if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::ContainsRelation: {
        ++step_instruction_count;
        const bool pure_rel = (op.flags & vm_detail::kFastOpFlagRelPure) != 0U;
        if (!pure_rel) {
          flush_active_batch();
        }
        EphemeralRelation& runtime = Relation(RelationId{op.a});
        const std::span<const SqlValue> key{regs + op.b, op.c};
        auto contained = runtime.ContainsValues(key);
        if (!contained.has_value()) {
          return fail_step(op.orig_pc, std::move(contained.error()));
        }
        if (!pure_rel) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        if (*contained) {
          if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::SeekIndex1: {
        step_instruction_count += op.c;
        if (active_batch.cursor_id == op.a) {
          flush_active_batch();
        }
        const SqlValue& key = regs[op.b];
        RuntimeCursor& rt = cursors_[op.a];
        if (key.type() == SqlValueType::Integer) [[likely]] {
          if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
            rt.ClearRecordCache();
            if (rt.column_cache.bytes) {
              rt.column_cache.bytes.reset();
            }
            BtreeSeekLocalResult seek_res{};
            const bool is_le = (op.flags & vm_detail::kFastOpFlagSeekIndexLe) != 0U;
            const bool seek_ok =
                is_le ? idx->TrySeekInt64LeLocalFast(SqlValueAccess::Integer(key), seek_res)
                      : idx->TrySeekInt64GeLocalFast(SqlValueAccess::Integer(key), seek_res);
            if (seek_ok) [[likely]] {
              if (any_peek_used) {
                fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
              }
              if (!seek_res.found) {
                if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
                continue;
              }
              if (seek_res.has_local) {
                rt.row_bytes = seek_res.local_payload;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<SeekIndexInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U) {
          if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::CheckIndexRange1: {
        step_instruction_count += op.c;
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary && rt.has_fast_local_row &&
            rt.fast_row_counter == fast_row_epoch_) [[likely]] {
          const SqlValue& kv = regs[op.b];
          const SqlValueType kt = kv.type();
          if (kt == SqlValueType::Integer || kt == SqlValueType::Real ||
              (kt == SqlValueType::Text && (op.flags & vm_detail::kFastOpFlagIndexBin) != 0U))
              [[likely]] {
            const FastRecordScalar col =
                TryReadInlineRecordField(rt.row_bytes, 0U, allow_format4_ints);
            bool compared = false;
            int cmp = 0;
            if (col.kind == FastRecordScalarKind::Integer && kt == SqlValueType::Integer) {
              const std::int64_t lv = col.integer_value;
              const std::int64_t rv = SqlValueAccess::Integer(kv);
              cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
              compared = true;
            } else if (col.kind == FastRecordScalarKind::Real && kt == SqlValueType::Real) {
              const double lv = col.real_value;
              const double rv = SqlValueAccess::Real(kv);
              cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
              compared = true;
            } else if (col.kind == FastRecordScalarKind::Text && kt == SqlValueType::Text) {
              const std::string_view lv = AsStringView(col.bytes_value);
              const std::string_view rv = SqlValueAccess::Text(kv).bytes();
              const int sc = lv.compare(rv);
              cmp = sc < 0 ? -1 : (sc > 0 ? 1 : 0);
              compared = true;
            }
            if (compared) [[likely]] {
              if ((op.flags & vm_detail::kFastOpFlagIndexDesc) != 0U) {
                cmp = -cmp;
              }
              MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
              const auto mode = static_cast<IndexRangeEndMode>(
                  (static_cast<std::uint32_t>(op.flags) >> 1U) & 0x03U);
              bool ended = false;
              switch (mode) {
                case IndexRangeEndMode::Inclusive:
                  ended = cmp > 0;
                  break;
                case IndexRangeEndMode::Exclusive:
                  ended = cmp >= 0;
                  break;
                case IndexRangeEndMode::ReverseInclusive:
                  ended = cmp < 0;
                  break;
                case IndexRangeEndMode::ReverseExclusive:
                  ended = cmp <= 0;
                  break;
              }
              if (ended) {
                if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
                  return false;
                }
                pc = ops + op.d;
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<CheckIndexRangeInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U) {
          if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::InsertSorter: {
        ++step_instruction_count;
        const bool pure_srt = (op.flags & vm_detail::kFastOpFlagSorterPure) != 0U;
        if (!pure_srt) {
          flush_active_batch();
        }
        RecordSorter& runtime = vm_detail::VerifiedOpen(sorters_[op.a]);
        const std::span<const SqlValue> values{regs + op.b, op.c};
        auto inserted = runtime.Insert(values);
        if (!inserted.has_value()) {
          return fail_step(op.orig_pc, std::move(inserted.error()));
        }
        if (!pure_srt) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        continue;
      }
      case FastOpCode::ReadSorterField: {
        const RecordSorter& runtime = vm_detail::VerifiedOpen(sorters_[op.a]);
        ByteView raw_bytes{};
        if (runtime.TryBorrowCurrentBytes(raw_bytes)) [[likely]] {
          const FastRecordScalar col =
              TryReadInlineRecordField(raw_bytes, op.b, allow_format4_ints);
          if (col.kind == FastRecordScalarKind::Integer) {
            SqlValueAccess::SetInteger(regs[op.c], col.integer_value);
            continue;
          }
          if (col.kind == FastRecordScalarKind::Null) {
            SqlValueAccess::SetNull(regs[op.c]);
            continue;
          }
          if (col.kind == FastRecordScalarKind::Real) {
            SqlValueAccess::SetReal(regs[op.c], col.real_value);
            continue;
          }
          if (col.kind == FastRecordScalarKind::Text &&
              col.bytes_value.size() <= limits_.maximum_value_bytes) {
            auto copied =
                SqlValueAccess::CopyText(regs[op.c], Utf8View{AsStringView(col.bytes_value)});
            if (!copied.has_value()) {
              return fail_step(op.orig_pc, std::move(copied.error()));
            }
            continue;
          }
          if (col.kind == FastRecordScalarKind::Blob &&
              col.bytes_value.size() <= limits_.maximum_value_bytes) {
            auto copied = SqlValueAccess::CopyBlob(regs[op.c], col.bytes_value);
            if (!copied.has_value()) {
              return fail_step(op.orig_pc, std::move(copied.error()));
            }
            continue;
          }
        }
        flush_active_batch();
        DispatchResult res =
            Execute(op.orig_pc, InstructionGet<ReadSorterFieldInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        continue;
      }
      case FastOpCode::NextSorter: {
        step_instruction_count += op.c;
        RecordSorter& runtime = vm_detail::VerifiedOpen(sorters_[op.a]);
        bool advanced_fast = false;
        if (runtime.TryNextInMemory(advanced_fast)) {
          if (advanced_fast) {
            if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
              return false;
            }
            pc = ops + op.d;
          }
          continue;
        }
        const bool pure_srt = (op.flags & vm_detail::kFastOpFlagSorterPure) != 0U;
        if (!pure_srt) {
          flush_active_batch();
        }
        auto advanced = runtime.Next();
        if (!advanced.has_value()) {
          return fail_step(op.orig_pc, std::move(advanced.error()));
        }
        if (!pure_srt) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
        }
        if (*advanced) {
          if ((op.flags & kFastOpFlagBackward) != 0U && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::AddSteps:
        step_instruction_count += op.a;
        continue;
      case FastOpCode::ResultRow:
        step_instruction_count += op.c;
        program_counter_ = op.orig_pc + 1U;
        flush_counters();
        column_cache_counter_ = (column_cache_counter_ + 2U) | 1U;
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        has_last_table_leaf_hint_ = false;
        row_first_ = op.a;
        row_count_ = op.b;
        state_ = VmState::Row;
        step_out = VmStep::Row;
        return true;
      case FastOpCode::Halt:
        step_instruction_count += op.a;
        program_counter_ = op.orig_pc + 1U;
        flush_counters();
        ClearExecution();
        state_ = VmState::Done;
        step_out = VmStep::Done;
        return true;
      case FastOpCode::FallbackOrig: {
        flush_active_batch();
        step_instruction_count += op.a;
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res = Dispatch(op.orig_pc, orig_insns[op.orig_pc]);
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        const auto orig_kind = static_cast<InstructionKind>(orig_insns[op.orig_pc].index());
        if (!IsPureValueInstruction(orig_kind)) {
          if (any_peek_used || (orig_kind != InstructionKind::ReadField &&
                                orig_kind != InstructionKind::ReadRowId)) {
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          }
          SyncExternalCursorInvalidation();
        }
        if (res->has_value()) {
          flush_counters();
          step_out = **res;
          return true;
        }
        if (program_counter_ <= op.orig_pc && interrupt_flag_ != nullptr &&
            interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
          flush_counters();
          return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
    }
  }
}

}  // namespace modern_sqlite
