#include <array>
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
#include "vm_record_fast.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::EvaluateIndexRangeEnd;
using vm_detail::EvaluateOrdering;
using vm_detail::FastOp;
using vm_detail::FastOpCode;
using vm_detail::HoistedConstant;
using vm_detail::kFastOpFlagBackward;
using vm_detail::kFastOpFlagBinaryNonNumericCmp;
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
using vm_detail::TryReadInlineInt64Field0;
using vm_detail::ValueByteSize;
using vm_detail::VmError;

enum class FastExecAction : std::uint8_t {
  Next,
  JumpD,
  Failed,
};

enum class FastCompareStep : std::uint8_t {
  Next,
  JumpD,
  Fallback,
};

template <BinaryOperation Op>
[[nodiscard]] bool TryFastArithNonInt(SqlValue* regs, const FastOp& op) noexcept {
  const SqlValue& lhs = regs[op.a];
  const SqlValue& rhs = regs[op.b];
  const SqlValueType lt = lhs.type();
  const SqlValueType rt = rhs.type();
  if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
      (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
    const double lv = lt == SqlValueType::Real ? SqlValueAccess::Real(lhs)
                                               : static_cast<double>(SqlValueAccess::Integer(lhs));
    const double rv = rt == SqlValueType::Real ? SqlValueAccess::Real(rhs)
                                               : static_cast<double>(SqlValueAccess::Integer(rhs));
    if constexpr (Op == BinaryOperation::Add) {
      SqlValueAccess::SetReal(regs[op.c], lv + rv);
    } else if constexpr (Op == BinaryOperation::Subtract) {
      SqlValueAccess::SetReal(regs[op.c], lv - rv);
    } else if constexpr (Op == BinaryOperation::Multiply) {
      SqlValueAccess::SetReal(regs[op.c], lv * rv);
    } else if (rv == 0.0) {
      SqlValueAccess::SetNull(regs[op.c]);
    } else {
      SqlValueAccess::SetReal(regs[op.c], lv / rv);
    }
    return true;
  }
  if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
    SqlValueAccess::SetNull(regs[op.c]);
    return true;
  }
  return false;
}

template <BinaryOperation Op>
[[nodiscard]] inline bool TryFastArith(SqlValue* regs, const FastOp& op) noexcept {
  const SqlValue& lhs = regs[op.a];
  const SqlValue& rhs = regs[op.b];
  if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) [[likely]] {
    const std::int64_t lv = SqlValueAccess::Integer(lhs);
    const std::int64_t rv = SqlValueAccess::Integer(rhs);
    if constexpr (Op == BinaryOperation::Add) {
      if (const auto r = CheckedAdd(lv, rv); r.has_value()) [[likely]] {
        SqlValueAccess::SetInteger(regs[op.c], *r);
      } else {
        SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) + static_cast<double>(rv));
      }
    } else if constexpr (Op == BinaryOperation::Subtract) {
      if (const auto r = CheckedSubtract(lv, rv); r.has_value()) [[likely]] {
        SqlValueAccess::SetInteger(regs[op.c], *r);
      } else {
        SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) - static_cast<double>(rv));
      }
    } else if constexpr (Op == BinaryOperation::Multiply) {
      if (const auto r = CheckedMultiply(lv, rv); r.has_value()) [[likely]] {
        SqlValueAccess::SetInteger(regs[op.c], *r);
      } else {
        SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) * static_cast<double>(rv));
      }
    } else {
      if (rv == 0) {
        SqlValueAccess::SetNull(regs[op.c]);
      } else if (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) {
        SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) / static_cast<double>(rv));
      } else {
        SqlValueAccess::SetInteger(regs[op.c], lv / rv);
      }
    }
    return true;
  }
  return TryFastArithNonInt<Op>(regs, op);
}

template <BinaryOperation Op>
[[nodiscard]] inline bool TryFastIntBinary(SqlValue* regs, const FastOp& op) noexcept {
  const SqlValue& lhs = regs[op.a];
  const SqlValue& rhs = regs[op.b];
  if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
    const std::int64_t lv = SqlValueAccess::Integer(lhs);
    const std::int64_t rv = SqlValueAccess::Integer(rhs);
    if constexpr (Op == BinaryOperation::BitwiseAnd) {
      SqlValueAccess::SetInteger(regs[op.c], BitwiseAnd(lv, rv));
    } else if constexpr (Op == BinaryOperation::BitwiseOr) {
      SqlValueAccess::SetInteger(regs[op.c], BitwiseOr(lv, rv));
    } else if constexpr (Op == BinaryOperation::ShiftLeft) {
      SqlValueAccess::SetInteger(regs[op.c],
                                 ShiftInteger(ShiftArguments{.value = lv, .count = rv}, true));
    } else {
      SqlValueAccess::SetInteger(regs[op.c],
                                 ShiftInteger(ShiftArguments{.value = lv, .count = rv}, false));
    }
    return true;
  }
  if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
    SqlValueAccess::SetNull(regs[op.c]);
    return true;
  }
  return false;
}

template <bool IsAnd>
[[nodiscard]] inline bool TryFastLogical(SqlValue* regs, const FastOp& op) noexcept {
  const SqlValue& lhs = regs[op.a];
  const SqlValue& rhs = regs[op.b];
  if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
    const bool l = SqlValueAccess::Integer(lhs) != 0;
    const bool r = SqlValueAccess::Integer(rhs) != 0;
    SqlValueAccess::SetInteger(regs[op.c], (IsAnd ? (l && r) : (l || r)) ? 1 : 0);
    return true;
  }
  return false;
}

template <SqlComparison Cmp, typename T>
[[nodiscard]] constexpr bool ApplyFastScalarCompare(T lv, T rv) noexcept {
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
}

template <SqlComparison Cmp, bool IsJump>
[[nodiscard]] FastCompareStep TryFastCompareNonInt(SqlValue* regs, const FastOp& op) noexcept {
  const SqlValue& lhs = regs[op.a];
  const SqlValue& rhs = regs[op.b];
  const SqlValueType lt = lhs.type();
  const SqlValueType rt = rhs.type();
  bool matched = false;
  if (lt == SqlValueType::Real && rt == SqlValueType::Real) {
    matched = ApplyFastScalarCompare<Cmp>(SqlValueAccess::Real(lhs), SqlValueAccess::Real(rhs));
  } else if (lt == SqlValueType::Integer && rt == SqlValueType::Real) {
    matched = EvaluateOrdering(
        CompareSqlIntegerAndReal(SqlValueAccess::Integer(lhs), SqlValueAccess::Real(rhs)), Cmp);
  } else if (lt == SqlValueType::Real && rt == SqlValueType::Integer) {
    matched = EvaluateOrdering(
        CompareSqlRealAndInteger(SqlValueAccess::Real(lhs), SqlValueAccess::Integer(rhs)), Cmp);
  } else if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
    if constexpr (Cmp == SqlComparison::Is) {
      matched = (lt == rt);
    } else if constexpr (Cmp == SqlComparison::IsNot) {
      matched = (lt != rt);
    } else if constexpr (IsJump) {
      return (op.flags & kFastOpFlagCmpJumpOnNull) != 0U ? FastCompareStep::JumpD
                                                         : FastCompareStep::Next;
    } else {
      SqlValueAccess::SetNull(regs[op.c]);
      return FastCompareStep::Next;
    }
  } else if (lt == SqlValueType::Text && rt == SqlValueType::Text &&
             (op.flags & (IsJump ? kFastOpFlagCmpJumpBinaryNonNumeric
                                 : kFastOpFlagBinaryNonNumericCmp)) != 0U) {
    const int c = SqlValueAccess::Text(lhs).bytes().compare(SqlValueAccess::Text(rhs).bytes());
    const std::strong_ordering ord = c < 0   ? std::strong_ordering::less
                                     : c > 0 ? std::strong_ordering::greater
                                             : std::strong_ordering::equal;
    matched = EvaluateOrdering(ord, Cmp);
  } else {
    return FastCompareStep::Fallback;
  }
  if constexpr (IsJump) {
    const bool jump_on_match = (op.flags & kFastOpFlagCmpJumpOnMatch) != 0U;
    return (matched == jump_on_match) ? FastCompareStep::JumpD : FastCompareStep::Next;
  } else {
    SqlValueAccess::SetInteger(regs[op.c], matched ? 1 : 0);
    return FastCompareStep::Next;
  }
}

template <SqlComparison Cmp, bool IsJump>
[[nodiscard]] inline FastCompareStep TryFastCompareStep(SqlValue* regs, const FastOp& op) noexcept {
  const SqlValue& lhs = regs[op.a];
  const SqlValue& rhs = regs[op.b];
  if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) [[likely]] {
    const bool matched =
        ApplyFastScalarCompare<Cmp>(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs));
    if constexpr (IsJump) {
      const bool jump_on_match = (op.flags & kFastOpFlagCmpJumpOnMatch) != 0U;
      return (matched == jump_on_match) ? FastCompareStep::JumpD : FastCompareStep::Next;
    } else {
      SqlValueAccess::SetInteger(regs[op.c], matched ? 1 : 0);
      return FastCompareStep::Next;
    }
  }
  return TryFastCompareNonInt<Cmp, IsJump>(regs, op);
}

template <bool OnTrue, bool OnNull>
[[nodiscard]] inline bool EvalFastTruthJump(const SqlValue& input) noexcept {
  if (input.type() == SqlValueType::Integer) {
    return OnTrue ? (SqlValueAccess::Integer(input) != 0) : (SqlValueAccess::Integer(input) == 0);
  }
  const SqlTruthValue tv = TruthValue(input);
  if constexpr (OnTrue && !OnNull) {
    return tv == SqlTruthValue::True;
  } else if constexpr (!OnTrue && !OnNull) {
    return tv == SqlTruthValue::False;
  } else if constexpr (OnTrue && OnNull) {
    return tv != SqlTruthValue::False;
  } else {
    return tv != SqlTruthValue::True;
  }
}

}  // namespace

bool Vm::Impl::TryRunFastOps(VmStep& step_out) {
  const FastOp* const ops = fast_ops_.ops.data();
  const Instruction* const orig_insns = program_->instructions().data();
  const std::uint32_t* const orig_to_fast = fast_ops_.orig_to_fast_pc.data();
  SqlValue* const regs = registers_.data();
  const WriteCursorDescriptor* const write_descs = program_->write_cursors().data();
  const bool allow_format4_ints = record_options_.schema_format >= RecordSchemaFormat::Four;

  if (!fast_ops_constants_loaded_) {
    for (const HoistedConstant& hc : fast_ops_.hoisted_constants) {
      if (SqlValueAccess::HasExternalStorage(regs[hc.reg])) [[unlikely]] {
        SqlValueAccess::Release(regs[hc.reg]);
      }
      SqlValueAccess::BorrowStable(regs[hc.reg], program_->constant(ConstantId{hc.constant}));
    }
    fast_ops_constants_loaded_ = true;
  }

  // Keep pc strictly local (never captured by any helper lambda) so both Clang and MSVC keep it
  // in a CPU register for the entire interpreter loop. Inside the switch, `continue` advances to
  // the next FastOp and `break` jumps to `op.d` via the shared backward-interrupt check below.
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
  bool any_peek_used = peek_single_row_active_count_ != 0U;

  const auto flush_active_batch = [&]() noexcept {
    if (active_batch.cursor_id != kNoActiveCursor) {
      if (active_batch.dirty) {
        RuntimeCursor& crt = cursors_[active_batch.cursor_id];
        if (active_batch.is_table) {
          if (auto* tbl = std::get_if<TableBtreeCursor>(&crt.storage); tbl != nullptr) {
            tbl->CommitLeafIndex(active_batch.batch.current_index);
          }
        } else if (auto* idx = std::get_if<IndexBtreeCursor>(&crt.storage); idx != nullptr) {
          idx->CommitLeafIndex(active_batch.batch.current_index);
        }
        active_batch.dirty = false;
      }
      active_batch.cursor_id = kNoActiveCursor;
    }
  };
  struct ActiveLeafBatchGuard {
    decltype(flush_active_batch)& flush;
    BtreeWriteSession*& active_session;
    ~ActiveLeafBatchGuard() noexcept {
      flush();
      active_session = nullptr;
    }
  };
  active_write_session_ = writer_ != nullptr ? writer_->TryActiveWriteSessionFast() : nullptr;
  const ActiveLeafBatchGuard active_batch_guard{.flush = flush_active_batch,
                                                .active_session = active_write_session_};

  const auto fail_step = [&](std::uint32_t orig_pc, Error&& error) noexcept -> bool {
    return FailFastStep(orig_pc, std::move(error), step_instruction_count);
  };
  const auto fallback_binary = [&](const FastOp& op) -> bool {
    flush_active_batch();
    return ExecFastPatchedBinary(op, step_instruction_count);
  };
  const auto fallback_unary = [&](const FastOp& op) -> bool {
    flush_active_batch();
    return ExecFastPatchedUnary(op, step_instruction_count);
  };
  const auto fallback_compare = [&](const FastOp& op) -> bool {
    flush_active_batch();
    return ExecFastPatchedCompare(op, step_instruction_count);
  };
  const auto fallback_compare_jump = [&](const FastOp& op) -> FastExecAction {
    flush_active_batch();
    bool taken = false;
    if (!ExecFastPatchedCompareJump(op, step_instruction_count,
                                    (op.flags & kFastOpFlagCmpJumpOnMatch) != 0U,
                                    (op.flags & kFastOpFlagCmpJumpOnNull) != 0U, taken)) {
      return FastExecAction::Failed;
    }
    return taken ? FastExecAction::JumpD : FastExecAction::Next;
  };

  const auto exec_seek_rowid = [&]<bool IsEqual>(const FastOp& op) -> FastExecAction {
    step_instruction_count += op.c;
    if (active_batch.cursor_id == op.a) {
      flush_active_batch();
    }
    const SqlValue& key = regs[op.b];
    RuntimeCursor& rt = cursors_[op.a];
    if (key.type() == SqlValueType::Integer) [[likely]] {
      if (rt.peek_single_row_active) {
        bool found = false;
        if (TryPeekSingleRowLookup(CursorId{op.a}, SqlValueAccess::Integer(key), found)) {
          any_peek_used = true;
          if (!found) {
            if constexpr (IsEqual) {
              return FastExecAction::JumpD;
            } else {
              (void)FailStepCode(op.orig_pc + 1U, ErrorCode::Corruption, step_instruction_count,
                                 "index rowid does not resolve to a table record");
              return FastExecAction::Failed;
            }
          }
          return FastExecAction::Next;
        }
      } else if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        rt.ClearRecordCacheAndBytes();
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
            if constexpr (IsEqual) {
              return FastExecAction::JumpD;
            } else {
              (void)FailStepCode(op.orig_pc + 1U, ErrorCode::Corruption, step_instruction_count,
                                 "index rowid does not resolve to a table record");
              return FastExecAction::Failed;
            }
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
            if constexpr (IsEqual) {
              if (!peek_only && !write_cursors_.empty() && seek_res.leaf_page.value() != 0U &&
                  pager_ != nullptr && program_->cursor(CursorId{op.a}).database_index == 0U) {
                RecordTableLeafHint(PageNumber(program_->cursor(CursorId{op.a}).root_page.value()),
                                    TableLeafHint{
                                        .leaf_page = seek_res.leaf_page,
                                        .cell_index = seek_res.cell_index,
                                    },
                                    seek_res.rowid);
              }
            }
          }
          return FastExecAction::Next;
        }
      }
    }
    flush_active_batch();
    if constexpr (IsEqual) {
      bool jumped = false;
      if (!ExecFastOrigJumpFallback(op, step_instruction_count, jumped)) {
        return FastExecAction::Failed;
      }
      return jumped ? FastExecAction::JumpD : FastExecAction::Next;
    } else {
      return ExecFastOrigCursorStepFallback(op, step_instruction_count) ? FastExecAction::Next
                                                                        : FastExecAction::Failed;
    }
  };

  while (true) {
    const FastOp& op = *pc++;
    switch (op.op) {
      case FastOpCode::Add:
        if (!TryFastArith<BinaryOperation::Add>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::Subtract:
        if (!TryFastArith<BinaryOperation::Subtract>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::Multiply:
        if (!TryFastArith<BinaryOperation::Multiply>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::Divide:
        if (!TryFastArith<BinaryOperation::Divide>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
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
      case FastOpCode::BitwiseAnd:
        if (!TryFastIntBinary<BinaryOperation::BitwiseAnd>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::BitwiseOr:
        if (!TryFastIntBinary<BinaryOperation::BitwiseOr>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::ShiftLeft:
        if (!TryFastIntBinary<BinaryOperation::ShiftLeft>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::ShiftRight:
        if (!TryFastIntBinary<BinaryOperation::ShiftRight>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::LogicalAnd:
        if (!TryFastLogical<true>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
      case FastOpCode::LogicalOr:
        if (!TryFastLogical<false>(regs, op) && !fallback_binary(op)) {
          return false;
        }
        continue;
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
        if (TryFastCompareStep<SqlComparison::Equal, false>(regs, op) ==
                FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpNe:
        if (TryFastCompareStep<SqlComparison::NotEqual, false>(regs, op) ==
                FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpLt:
        if (TryFastCompareStep<SqlComparison::Less, false>(regs, op) == FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpLe:
        if (TryFastCompareStep<SqlComparison::LessEqual, false>(regs, op) ==
                FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpGt:
        if (TryFastCompareStep<SqlComparison::Greater, false>(regs, op) ==
                FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpGe:
        if (TryFastCompareStep<SqlComparison::GreaterEqual, false>(regs, op) ==
                FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpIs:
        if (TryFastCompareStep<SqlComparison::Is, false>(regs, op) == FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpIsNot:
        if (TryFastCompareStep<SqlComparison::IsNot, false>(regs, op) ==
                FastCompareStep::Fallback &&
            !fallback_compare(op)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfCmpEq:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::Equal, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpNe:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::NotEqual, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpLt:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::Less, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpLe:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::LessEqual, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpGt:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::Greater, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpGe:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::GreaterEqual, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpIs:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::Is, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::JumpIfCmpIsNot:
        step_instruction_count += op.c;
        if (const auto s = TryFastCompareStep<SqlComparison::IsNot, true>(regs, op);
            s == FastCompareStep::JumpD) {
          break;
        } else if (s == FastCompareStep::Fallback) {
          if (const auto act = fallback_compare_jump(op); act == FastExecAction::JumpD) {
            break;
          } else if (act == FastExecAction::Failed) {
            return false;
          }
        }
        continue;
      case FastOpCode::Jump:
        step_instruction_count += op.a;
        break;
      case FastOpCode::JumpIfTrue:
        step_instruction_count += op.b;
        if (EvalFastTruthJump<true, false>(regs[op.a])) {
          break;
        }
        continue;
      case FastOpCode::JumpIfFalse:
        step_instruction_count += op.b;
        if (EvalFastTruthJump<false, false>(regs[op.a])) {
          break;
        }
        continue;
      case FastOpCode::JumpIfTrueOrNull:
        step_instruction_count += op.b;
        if (EvalFastTruthJump<true, true>(regs[op.a])) {
          break;
        }
        continue;
      case FastOpCode::JumpIfFalseOrNull:
        step_instruction_count += op.b;
        if (EvalFastTruthJump<false, true>(regs[op.a])) {
          break;
        }
        continue;
      case FastOpCode::JumpIfNull:
        step_instruction_count += op.b;
        if (regs[op.a].type() == SqlValueType::Null) {
          break;
        }
        continue;
      case FastOpCode::JumpIfNotNull:
        step_instruction_count += op.b;
        if (regs[op.a].type() != SqlValueType::Null) {
          break;
        }
        continue;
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
        if (SqlValueAccess::IsStaticBorrow(src) &&
            ValueByteSize(src) <= limits_.maximum_value_bytes) [[likely]] {
          SqlValueAccess::BorrowStable(regs[op.c], src);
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
        if (!ExecFastPatchedCopyOrRealAffinity(op, step_instruction_count)) {
          return false;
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
        if (!ExecFastPatchedCopyOrRealAffinity(op, step_instruction_count)) {
          return false;
        }
        continue;
      }
      case FastOpCode::MustBeInteger: {
        const SqlValue& src = regs[op.a];
        if (src.type() == SqlValueType::Integer) [[likely]] {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src));
          continue;
        }
        const std::optional<std::int64_t> integer = vm_detail::LosslessRowId(src);
        if (!integer.has_value()) [[unlikely]] {
          return fail_step(op.orig_pc, VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
        }
        SqlValueAccess::SetInteger(regs[op.c], *integer);
        continue;
      }
      case FastOpCode::ApplyAffinity: {
        if (op.a == op.c &&
            vm_detail::IsNoOpInPlaceAffinity(regs[op.a], static_cast<TypeAffinity>(op.flags),
                                             limits_.maximum_value_bytes)) [[likely]] {
          continue;
        }
        auto st = ExecFastApplyAffinity(op);
        if (!st.has_value()) {
          return fail_step(op.orig_pc, std::move(st.error()));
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
              if (rt.fast_flat_row != nullptr && rt.fast_row_counter == fast_row_epoch_ &&
                  op.b >= 1U && op.b <= rt.fast_flat_cols) [[likely]] {
                const SqlValue& src = rt.fast_flat_row[op.b - 1U];
                if (src.type() == SqlValueType::Integer) [[likely]] {
                  const std::int64_t iv = SqlValueAccess::Integer(src);
                  if (real_aff) {
                    SqlValueAccess::SetReal(regs[op.c], static_cast<double>(iv));
                  } else {
                    SqlValueAccess::SetInteger(regs[op.c], iv);
                  }
                  continue;
                }
                if (src.type() == SqlValueType::Real) {
                  SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
                  continue;
                }
                if (src.type() == SqlValueType::Null) {
                  SqlValueAccess::SetNull(regs[op.c]);
                  continue;
                }
                if ((op.flags & kFastOpFlagReadFieldBorrow) != 0U) {
                  if (src.type() == SqlValueType::Text) {
                    const std::string_view sv = SqlValueAccess::Text(src).bytes();
                    if (sv.size() <= limits_.maximum_value_bytes) [[likely]] {
                      SqlValueAccess::BorrowEphemeralText(regs[op.c], sv);
                      continue;
                    }
                  } else {
                    const ByteView bv = SqlValueAccess::Blob(src);
                    if (bv.size() <= limits_.maximum_value_bytes) [[likely]] {
                      SqlValueAccess::BorrowEphemeralBlob(regs[op.c], bv);
                      continue;
                    }
                  }
                }
                if (!ExecFastCopyFlatValue(op, step_instruction_count, regs[op.c], src)) {
                  return false;
                }
                continue;
              }
              if (rt.has_deferred_peek_rowid) {
                if (!ExecFastMaterializeDeferredPeek(
                        rt, {.orig_pc = op.orig_pc, .step_count = step_instruction_count})) {
                  return false;
                }
              }
              if (active_batch.cursor_id == op.a) {
                flush_active_batch();
              }
              ready = TryPopulateFastRowForReadField(CursorId{op.a}, rt);
            }
            if (ready) {
              const bool already_reset =
                  rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
              const bool use_inline =
                  !already_reset && (op.flags & kFastOpFlagReadFieldUseCache) == 0U && op.b <= 16U;
              const std::byte* const row_data = rt.row_bytes.data();
              const std::size_t row_len = rt.row_bytes.size();
              const std::uint64_t packed =
                  use_inline
                      ? TryLookupInlineRecordField(row_data, row_len, op.b, allow_format4_ints)
                      : rt.columns.TryLookupLocalField(row_data, row_len, op.b, already_reset,
                                                       allow_format4_ints);
              if (packed != kFastLocalFieldFallback) [[likely]] {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                const auto st = static_cast<std::uint32_t>(packed);
                const auto off = static_cast<std::uint32_t>(packed >> 32U);
                if (st <= 6U) {
                  if (st == 0U) {
                    SqlValueAccess::SetNull(regs[op.c]);
                  } else {
                    const std::int64_t iv = DecodeRecordSignedIntFast(
                        ByteView{row_data + off, row_len - off}, static_cast<std::uint8_t>(st));
                    if (real_aff) {
                      SqlValueAccess::SetReal(regs[op.c], static_cast<double>(iv));
                    } else {
                      SqlValueAccess::SetInteger(regs[op.c], iv);
                    }
                  }
                  continue;
                }
                if (st >= 12U) {
                  const auto byte_len = static_cast<std::size_t>((st - 12U) >> 1U);
                  if (off <= row_len && byte_len <= row_len - off &&
                      byte_len <= limits_.maximum_value_bytes) [[likely]] {
                    const bool is_text = (st & 1U) != 0U;
                    if ((op.flags & kFastOpFlagReadFieldBorrow) != 0U) {
                      if (is_text) {
                        SqlValueAccess::BorrowEphemeralText(
                            regs[op.c],
                            std::string_view{reinterpret_cast<const char*>(row_data + off),
                                             byte_len});
                      } else {
                        SqlValueAccess::BorrowEphemeralBlob(regs[op.c],
                                                            ByteView{row_data + off, byte_len});
                      }
                      continue;
                    }
                    if (!ExecFastCopyRecordBytes(
                            op, step_instruction_count, regs[op.c], row_data + off,
                            (byte_len << 1U) | static_cast<std::size_t>(is_text))) {
                      return false;
                    }
                    continue;
                  }
                } else if (st == 7U) {
                  if (off <= row_len && row_len - off >= 8U) [[likely]] {
                    SqlValueAccess::SetReal(regs[op.c], DecodeRecordReal(row_data + off));
                    continue;
                  }
                } else if (allow_format4_ints && (st == 8U || st == 9U)) {
                  const auto iv = static_cast<std::int64_t>(st - 8U);
                  if (real_aff) {
                    SqlValueAccess::SetReal(regs[op.c], static_cast<double>(iv));
                  } else {
                    SqlValueAccess::SetInteger(regs[op.c], iv);
                  }
                  continue;
                }
              }
            }
          } else if ((op.flags & kFastOpFlagReadFieldRowId) != 0U) {
            if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) [[likely]] {
              SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
              continue;
            }
            if (active_batch.cursor_id == op.a) {
              flush_active_batch();
            }
            bool handled = false;
            if (!ExecFastReadRowIdSlow(op, step_instruction_count, handled)) {
              return false;
            }
            if (handled) {
              continue;
            }
          }
        }
        if (rt.has_deferred_peek_rowid) {
          if (!ExecFastMaterializeDeferredPeek(
                  rt, {.orig_pc = op.orig_pc, .step_count = step_instruction_count})) {
            return false;
          }
        }
        flush_active_batch();
        if (!ExecFastReadFieldFallback(op, step_instruction_count, any_peek_used)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ReadRowId: {
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) [[likely]] {
            SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
            continue;
          }
          if (active_batch.cursor_id == op.a) {
            flush_active_batch();
          }
          bool handled = false;
          if (!ExecFastReadRowIdSlow(op, step_instruction_count, handled)) {
            return false;
          }
          if (handled) {
            continue;
          }
        }
        if (rt.has_deferred_peek_rowid) {
          if (!ExecFastMaterializeDeferredPeek(
                  rt, {.orig_pc = op.orig_pc, .step_count = step_instruction_count})) {
            return false;
          }
        }
        flush_active_batch();
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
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
            ByteView local{};
            std::int64_t rid = 0;
            if (active_batch.is_table
                    ? active_batch.batch.page->TryDecodeTableLeafLocalCellFast(next_idx, local, rid)
                    : active_batch.batch.page->TryDecodeIndexLeafLocalCellFast(next_idx, local)) {
              active_batch.batch.current_index = next_idx;
              active_batch.dirty = true;
              PrimeFastLocalRow(
                  rt, local,
                  active_batch.is_table ? std::optional<std::int64_t>{rid} : std::nullopt);
              break;
            }
          }
          flush_active_batch();
        } else if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (active_batch.cursor_id != kNoActiveCursor) {
            flush_active_batch();
          }
          const bool borrow_batch = (last_next_cursor == op.a);
          last_next_cursor = op.a;
          if (const auto* rel = std::get_if<RelationId>(&rt.storage); rel != nullptr) {
            bool has_row = false;
            const SqlValue* flat_row = nullptr;
            std::size_t flat_cols = 0U;
            if (program_->relation(*rel).relation_purpose == RelationPurpose::Materialized &&
                Relation(*rel).TryAdvanceMaterializedFlatRow(has_row, flat_row, flat_cols)) {
              if (!has_row) {
                rt.ClearRecordCache();
                continue;
              }
              if (rt.column_cache_status != 0U) {
                rt.columns.Invalidate();
                rt.column_cache_status = 0U;
              }
              if (rel->value() >= relation_subtypes_.size() ||
                  relation_subtypes_[rel->value()].subtypes.empty()) {
                rt.fast_flat_row = flat_row;
                rt.fast_flat_cols = static_cast<std::uint32_t>(flat_cols);
                rt.fast_row_counter = fast_row_epoch_;
              } else {
                rt.fast_flat_row = nullptr;
                rt.fast_flat_cols = 0U;
              }
              rt.has_fast_local_row = false;
              rt.has_fast_rowid = false;
              rt.fast_columns_ready = false;
              break;
            }
          }
          const FastNonBatchStepResult step = ExecFastNextNonBatch(op, borrow_batch);
          if (step.borrowed_batch) {
            active_batch.cursor_id = op.a;
            active_batch.batch = step.batch;
            active_batch.is_table = step.is_table;
            active_batch.dirty = true;
          }
          if (step.outcome == FastStepOutcome::Jumped) {
            break;
          }
          if (step.outcome == FastStepOutcome::Exhausted) {
            continue;
          }
        }
        flush_active_batch();
        if (!ExecFastOrigCursorStepFallback(op, step_instruction_count)) {
          return false;
        }
        if (program_counter_ <= op.orig_pc && IsBackwardInterrupted(op)) [[unlikely]] {
          return FailFastInterrupted(op.orig_pc, step_instruction_count);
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
            ByteView local{};
            std::int64_t rid = 0;
            if (active_batch.is_table
                    ? active_batch.batch.page->TryDecodeTableLeafLocalCellFast(prev_idx, local, rid)
                    : active_batch.batch.page->TryDecodeIndexLeafLocalCellFast(prev_idx, local)) {
              active_batch.batch.current_index = prev_idx;
              active_batch.dirty = true;
              PrimeFastLocalRow(
                  rt, local,
                  active_batch.is_table ? std::optional<std::int64_t>{rid} : std::nullopt);
              break;
            }
          }
          flush_active_batch();
        } else if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (active_batch.cursor_id != kNoActiveCursor) {
            flush_active_batch();
          }
          const FastNonBatchStepResult step = ExecFastPreviousNonBatch(op);
          if (step.borrowed_batch) {
            active_batch.cursor_id = op.a;
            active_batch.batch = step.batch;
            active_batch.is_table = step.is_table;
            active_batch.dirty = true;
          }
          if (step.outcome == FastStepOutcome::Jumped) {
            break;
          }
        }
        flush_active_batch();
        if (!ExecFastOrigCursorStepFallback(op, step_instruction_count)) {
          return false;
        }
        if (program_counter_ <= op.orig_pc && IsBackwardInterrupted(op)) [[unlikely]] {
          return FailFastInterrupted(op.orig_pc, step_instruction_count);
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
      case FastOpCode::CallColumnScalar: {
        const RuntimeCursor& rt = cursors_[op.a];
        if (active_batch.cursor_id == op.a &&
            !(rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_)) {
          flush_active_batch();
        }
        auto handled = ExecFastCallColumnScalar(op, allow_format4_ints);
        if (!handled.has_value()) {
          return fail_step(op.orig_pc, std::move(handled.error()));
        }
        if (*handled) {
          continue;
        }
        flush_active_batch();
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        if (any_peek_used) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        }
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::CallScalar: {
        ResolvedCall& call = resolved_calls_[op.d];
        const auto bkind = static_cast<BuiltinScalarKind>(op.flags & 0x7FU);
        switch (bkind) {
          case BuiltinScalarKind::Abs:
          case BuiltinScalarKind::Sqrt:
          case BuiltinScalarKind::Length:
          case BuiltinScalarKind::OctetLength:
          case BuiltinScalarKind::Instr: {
            auto cold_ok = ExecFastCallScalarCold(op, bkind);
            if (!cold_ok.has_value()) {
              return fail_step(op.orig_pc, std::move(cold_ok.error()));
            }
            if (*cold_ok) {
              continue;
            }
            break;
          }
          case BuiltinScalarKind::Round:
            if (op.b == 1U || op.b == 2U) {
              const SqlValue& a0 = regs[op.a];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              int digits = 0;
              bool arg1_ok = true;
              if (op.b == 2U) {
                const SqlValue& a1 = regs[op.a + 1U];
                const SqlValueType t1 = a1.type();
                if (t1 == SqlValueType::Null) {
                  SqlValueAccess::SetNull(regs[op.c]);
                  continue;
                }
                if (t1 == SqlValueType::Integer) {
                  const std::int64_t raw = SqlValueAccess::Integer(a1);
                  digits = raw > 30 ? 30 : (raw > 0 ? static_cast<int>(raw) : 0);
                } else {
                  arg1_ok = false;
                }
              }
              if (arg1_ok && (t0 == SqlValueType::Real || t0 == SqlValueType::Integer)) {
                const double d = t0 == SqlValueType::Real
                                     ? SqlValueAccess::Real(a0)
                                     : static_cast<double>(SqlValueAccess::Integer(a0));
                if (digits >= 1 && digits <= 9 && std::isfinite(d)) [[likely]] {
                  static constexpr std::array<double, 10> kPow10{
                      1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9,
                  };
                  const bool neg = std::signbit(d);
                  const double scale = kPow10[static_cast<std::size_t>(digits)];
                  const double scaled = std::fabs(d) * scale;
                  if (scaled < 1e12) [[likely]] {
                    const double fl = std::floor(scaled);
                    const double frac = scaled - fl;
                    if (std::fabs(frac - 0.5) > 1e-3) [[likely]] {
                      const double rounded = (frac > 0.5 ? (fl + 1.0) : fl) / scale;
                      SqlValueAccess::SetReal(regs[op.c], neg ? -rounded : rounded);
                      continue;
                    }
                  }
                }
                SqlValueAccess::SetReal(regs[op.c], RoundSqliteReal(d, digits));
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Substr: {
            const std::uint32_t arg_base = op.a;
            const std::uint32_t arg_count = op.b;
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
                    } else if (!ExecFastCopyRecordBytes(
                                   op, step_instruction_count, regs[op.c],
                                   reinterpret_cast<const std::byte*>(slice.data()),
                                   (slice.size() << 1U) | 1U)) {
                      return false;
                    }
                    continue;
                  }
                }
              }
            }
            break;
          }
          case BuiltinScalarKind::Like:
            if (op.b == 2U) {
              const SqlValue& a0 = regs[op.a];
              const SqlValue& a1 = regs[op.a + 1U];
              if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Text) [[likely]] {
                const std::string_view pat = SqlValueAccess::Text(a0).bytes();
                const std::string_view tgt = SqlValueAccess::Text(a1).bytes();
                if (pat.size() <= 50'000U) [[likely]] {
                  bool matched = false;
                  if (call.cached_like.MatchesCacheKey(pat)) [[likely]] {
                    matched = runtime_detail::EvalCompiledLike(call.cached_like, pat, tgt);
                  } else if (pat.size() <= call.cached_like.raw_pat.size()) {
                    call.cached_like = runtime_detail::CompileLikePattern(pat);
                    matched = runtime_detail::EvalCompiledLike(call.cached_like, pat, tgt);
                  } else {
                    matched = runtime_detail::MatchLikeUtf8(runtime_detail::TruncateAtNulFast(pat),
                                                            runtime_detail::TruncateAtNulFast(tgt));
                  }
                  SqlValueAccess::SetInteger(regs[op.c], matched ? 1 : 0);
                  continue;
                }
              }
            }
            break;
          case BuiltinScalarKind::Typeof:
          case BuiltinScalarKind::Other:
            break;
        }
        if (!ExecFastInvokePureScalar(
                call, PureScalarCallArgs{
                          .output = RegisterId{op.c},
                          .first_arg = RegisterId{op.a},
                          .arg_count = op.b,
                          .loc = {.orig_pc = op.orig_pc, .step_count = step_instruction_count},
                      })) {
          return false;
        }
        continue;
      }
      case FastOpCode::AggregateControl:
        if (!ExecFastAggregateControl(op, step_instruction_count)) {
          return false;
        }
        continue;
      case FastOpCode::StepAggregate: {
        RuntimeAggregate& rt = aggregates_[op.a];
        AggregateState& state = vm_detail::VerifiedOpen(rt.state);
        if (op.c == 0U && rt.function->TryStepCountStarFast(state)) [[likely]] {
          MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
          continue;
        }
        const std::span<const SqlValue> args =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
        if (rt.function->TryStepFast(state, args, effect)) {
          MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
          continue;
        }
        flush_active_batch();
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::StepHashGroup: {
        vm_detail::RuntimeHashGroup& rt = vm_detail::VerifiedOpen(hash_groups_[op.a]);
        const std::span<const SqlValue> vals =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        vm_detail::RuntimeHashGroup::FastMissHint miss{};
        if ((op.flags & vm_detail::kFastOpFlagHashGroupPure) != 0U) {
          Status stepped;
          if (rt.TryStepFastIntHit(vals, stepped) ||
              rt.TryStepFastTextHit(vals, stepped, nullptr, &miss)) {
            if (!stepped.has_value()) {
              return fail_step(op.orig_pc, std::move(stepped.error()));
            }
            continue;
          }
        } else {
          flush_active_batch();
        }
        if (!ExecFastStepHashGroupSlow(op, step_instruction_count, miss.valid ? &miss : nullptr)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ReadHashGroupField: {
        const vm_detail::RuntimeHashGroup& rt = vm_detail::VerifiedOpen(hash_groups_[op.a]);
        const SqlValue& val = rt.field(op.b);
        const SqlValueType vt = val.type();
        if (vt == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(val));
          regs[op.c].set_subtype(val.subtype());
        } else if (vt == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(val));
          regs[op.c].set_subtype(val.subtype());
        } else if (vt == SqlValueType::Null && !val.has_pointer()) {
          SqlValueAccess::SetNull(regs[op.c]);
          regs[op.c].set_subtype(val.subtype());
        } else {
          if (vm_detail::ValueByteSize(val) > limits_.maximum_value_bytes) {
            return fail_step(op.orig_pc,
                             vm_detail::VmError(ErrorCode::TooLarge,
                                                "hash-group field exceeds the VM value limit"));
          }
          if (auto copied = SqlValueAccess::Copy(regs[op.c], val); !copied.has_value()) {
            return fail_step(op.orig_pc, std::move(copied.error()));
          }
        }
        continue;
      }
      case FastOpCode::NextHashGroup: {
        step_instruction_count += op.c;
        vm_detail::RuntimeHashGroup& rt = vm_detail::VerifiedOpen(hash_groups_[op.a]);
        const bool pure_hg = (op.flags & vm_detail::kFastOpFlagHashGroupPure) != 0U;
        if (!pure_hg) {
          flush_active_batch();
        }
        auto advanced = rt.Next();
        if (!advanced.has_value()) {
          return fail_step(op.orig_pc, std::move(advanced.error()));
        }
        if (!pure_hg) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          RefreshActiveWriteSession();
        }
        if ((op.flags & vm_detail::kFastOpFlagHashGroupDeferOverflow) != 0U) {
          deferred_sum_overflow_ = *advanced && rt.current_group_overflowed();
        }
        if (*advanced) {
          break;
        }
        continue;
      }
      case FastOpCode::CheckHashJoin: {
        step_instruction_count += op.c;
        const vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        if (rt.is_sealed()) {
          if (rt.is_empty()) {
            if ((op.flags & vm_detail::kFastOpFlagCheckHashJoinEmptyBack) != 0U &&
                interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed))
                [[unlikely]] {
              return FailFastInterrupted(op.orig_pc, step_instruction_count);
            }
            pc = ops + op.d;
          } else {
            if (IsBackwardInterrupted(op)) [[unlikely]] {
              return FailFastInterrupted(op.orig_pc, step_instruction_count);
            }
            pc = ops + op.b;
          }
        }
        continue;
      }
      case FastOpCode::BuildHashJoin: {
        if ((op.flags & vm_detail::kFastOpFlagHashJoinPure) == 0U) {
          flush_active_batch();
        }
        if (!ExecFastBuildHashJoin(op, step_instruction_count)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ProbeHashJoin: {
        vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
        bool found = false;
        if (pure_hj && op.c == 1U && rt.TryProbeFastInt(regs[op.b], found)) {
          if (!found) {
            break;
          }
          if (rt.current_row_overflowed()) [[unlikely]] {
            return FailStepCode(op.orig_pc + 1U, ErrorCode::Generic, step_instruction_count,
                                "integer overflow");
          }
          continue;
        }
        if (!pure_hj) {
          flush_active_batch();
        }
        bool matched = false;
        if (!ExecFastProbeHashJoinSlow(op, step_instruction_count, matched)) {
          return false;
        }
        if (!matched) {
          break;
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
            break;
          }
          continue;
        }
        if (!pure_hj) {
          flush_active_batch();
        }
        bool matched = false;
        if (!ExecFastNextHashJoinSlow(op, step_instruction_count, matched)) {
          return false;
        }
        if (matched) {
          break;
        }
        continue;
      }
      case FastOpCode::ReadHashJoinField: {
        auto st = ExecFastReadHashJoinField(op);
        if (!st.has_value()) {
          return fail_step(op.orig_pc, std::move(st.error()));
        }
        continue;
      }
      case FastOpCode::NullHashJoin:
        vm_detail::VerifiedOpen(hash_joins_[op.a]).SetNullRow(op.flags != 0U);
        continue;
      case FastOpCode::SeekRowIdEqual:
        if (const auto act = exec_seek_rowid.template operator()<true>(op);
            act == FastExecAction::JumpD) {
          break;
        } else if (act == FastExecAction::Failed) {
          return false;
        }
        continue;
      case FastOpCode::SeekTableRowId:
        if (exec_seek_rowid.template operator()<false>(op) == FastExecAction::Failed) {
          return false;
        }
        continue;
      case FastOpCode::InsertRelation: {
        ++step_instruction_count;
        const bool pure_rel = (op.flags & vm_detail::kFastOpFlagRelPure) != 0U;
        if (!pure_rel) {
          flush_active_batch();
        }
        bool duplicate = false;
        auto inserted = ExecFastInsertRelation(op, duplicate);
        if (!inserted.has_value()) {
          return fail_step(op.orig_pc, std::move(inserted.error()));
        }
        if (!pure_rel) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          RefreshActiveWriteSession();
        }
        if (duplicate) {
          break;
        }
        continue;
      }
      case FastOpCode::DeleteRelation:
      case FastOpCode::PopRelation:
      case FastOpCode::ContainsRelation: {
        ++step_instruction_count;
        if (op.op != FastOpCode::PopRelation && (op.flags & vm_detail::kFastOpFlagRelPure) == 0U) {
          flush_active_batch();
        }
        bool jumped = false;
        if (!ExecFastColdRelationOp(op, step_instruction_count, jumped)) {
          return false;
        }
        if (jumped) {
          break;
        }
        continue;
      }
      case FastOpCode::SealRelation:
      case FastOpCode::ResetRelation: {
        step_instruction_count += op.b;
        bool jumped = false;
        if (!ExecFastColdRelationOp(op, step_instruction_count, jumped)) {
          return false;
        }
        continue;
      }
      case FastOpCode::RewindRelation: {
        step_instruction_count += op.b;
        bool jumped = false;
        if (ExecFastRewindRelation(op, jumped)) {
          if (jumped) {
            break;
          }
          continue;
        }
        flush_active_batch();
        if (!ExecFastOrigJumpFallback(op, step_instruction_count, jumped)) {
          return false;
        }
        if (jumped) {
          break;
        }
        continue;
      }
      case FastOpCode::SeekIndex1: {
        step_instruction_count += op.c;
        if (active_batch.cursor_id == op.a) {
          flush_active_batch();
        }
        const std::uint8_t sres = ExecFastSeekIndex1(op, any_peek_used);
        if (sres == 0U) [[likely]] {
          continue;
        }
        if (sres == 1U) {
          break;
        }
        flush_active_batch();
        bool jumped = false;
        if (!ExecFastOrigJumpFallback(op, step_instruction_count, jumped)) {
          return false;
        }
        if (jumped) {
          break;
        }
        continue;
      }
      case FastOpCode::CheckIndexRange1: {
        step_instruction_count += op.c;
        std::uint8_t checked = 2U;
        const RuntimeCursor& rt = cursors_[op.a];
        const SqlValue& kv = regs[op.b];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary && rt.has_fast_local_row &&
            rt.fast_row_counter == fast_row_epoch_ &&
            (op.flags & vm_detail::kFastOpFlagIndex2Keys) == 0U &&
            kv.type() == SqlValueType::Integer) [[likely]] {
          std::int64_t lv = 0;
          if (TryReadInlineInt64Field0(rt.row_bytes, allow_format4_ints, lv)) [[likely]] {
            const std::int64_t rv = SqlValueAccess::Integer(kv);
            MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
            checked = EvaluateIndexRangeEnd(lv <=> rv, op.flags) ? 1U : 0U;
          }
        }
        if (checked == 2U) {
          checked = ExecFastCheckIndexRange1(op, allow_format4_ints);
        }
        if (checked == 0U) {
          continue;
        }
        if (checked == 1U) {
          break;
        }
        flush_active_batch();
        bool jumped = false;
        if (!ExecFastOrigJumpFallback(op, step_instruction_count, jumped)) {
          return false;
        }
        if (jumped) {
          break;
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
        if (!runtime.TryInsertInMemoryFast(values)) [[unlikely]] {
          if (!ExecFastInsertSorterSlow(op, step_instruction_count, runtime, values)) {
            return false;
          }
        }
        if (!pure_srt) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          RefreshActiveWriteSession();
        }
        continue;
      }
      case FastOpCode::ReadSorterField: {
        auto& sc = sorter_caches_[op.a];
        if (!sc.has_row) {
          const RecordSorter& runtime = vm_detail::VerifiedOpen(sorters_[op.a]);
          if (runtime.TryBorrowCurrentBytes(sc.row_bytes)) [[likely]] {
            sc.has_row = true;
            sc.columns_ready = false;
          }
        }
        if (sc.has_row) [[likely]] {
          const std::byte* const row_data = sc.row_bytes.data();
          const std::size_t row_len = sc.row_bytes.size();
          const std::uint64_t packed = sc.columns.TryLookupLocalField(
              row_data, row_len, op.b, sc.columns_ready, allow_format4_ints);
          if (packed != kFastLocalFieldFallback) [[likely]] {
            sc.columns_ready = true;
            const auto st = static_cast<std::uint32_t>(packed);
            const auto off = static_cast<std::uint32_t>(packed >> 32U);
            if (st <= 6U) {
              if (st == 0U) {
                SqlValueAccess::SetNull(regs[op.c]);
              } else {
                SqlValueAccess::SetInteger(
                    regs[op.c], DecodeRecordSignedIntFast(ByteView{row_data + off, row_len - off},
                                                          static_cast<std::uint8_t>(st)));
              }
              continue;
            }
            if (st >= 12U) {
              const auto byte_len = static_cast<std::size_t>((st - 12U) >> 1U);
              if (off <= row_len && byte_len <= row_len - off &&
                  byte_len <= limits_.maximum_value_bytes) [[likely]] {
                if (!ExecFastCopyRecordBytes(
                        op, step_instruction_count, regs[op.c], row_data + off,
                        (byte_len << 1U) | static_cast<std::size_t>((st & 1U) != 0U))) {
                  return false;
                }
                continue;
              }
            } else if (st == 7U) {
              if (off <= row_len && row_len - off >= 8U) [[likely]] {
                SqlValueAccess::SetReal(regs[op.c], DecodeRecordReal(row_data + off));
                continue;
              }
            } else if (allow_format4_ints && (st == 8U || st == 9U)) {
              SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(st - 8U));
              continue;
            }
          }
        }
        flush_active_batch();
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        continue;
      }
      case FastOpCode::NextSorter: {
        step_instruction_count += op.c;
        RecordSorter& runtime = vm_detail::VerifiedOpen(sorters_[op.a]);
        auto& sc = sorter_caches_[op.a];
        bool advanced_fast = false;
        ByteView next_bytes{};
        if (runtime.TryNextInMemoryBytes(advanced_fast, next_bytes)) [[likely]] {
          if (advanced_fast) {
            sc.row_bytes = next_bytes;
            sc.has_row = true;
            sc.columns_ready = false;
            break;
          }
          sc.Invalidate();
          continue;
        }
        sc.Invalidate();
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
          RefreshActiveWriteSession();
        }
        if (*advanced) {
          break;
        }
        continue;
      }
      case FastOpCode::CheckRelationMembership: {
        step_instruction_count += op.b;
        if (relations_[op.a].has_value()) [[likely]] {
          break;
        }
        flush_active_batch();
        bool jumped = false;
        if (!ExecFastColdRelationOp(op, step_instruction_count, jumped)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ProbeRelationMembership: {
        ++step_instruction_count;
        const bool pure_rel = (op.flags & vm_detail::kFastOpFlagRelPure) != 0U;
        if (!pure_rel) {
          flush_active_batch();
        }
        auto outcome = ExecFastProbeRelationMembership(op);
        if (!outcome.has_value()) {
          return fail_step(op.orig_pc, std::move(outcome.error()));
        }
        if (!pure_rel) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          RefreshActiveWriteSession();
        }
        if (*outcome == 1U) {
          if ((op.flags & vm_detail::kFastOpFlagProbeRelFoundBack) != 0U &&
              interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed))
              [[unlikely]] {
            return FailFastInterrupted(op.orig_pc, step_instruction_count);
          }
          pc = ops + op.c;
          continue;
        }
        if (*outcome == 0U) {
          break;
        }
        const auto& orig =
            InstructionGet<ProbeRelationMembershipInstruction>(orig_insns[op.orig_pc]);
        const std::uint32_t nt = orig_to_fast[orig.null_target.value()];
        if (std::cmp_less_equal(nt, pc - ops - 1) && interrupt_flag_ != nullptr &&
            interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
          return FailFastInterrupted(op.orig_pc, step_instruction_count);
        }
        pc = ops + nt;
        continue;
      }
      case FastOpCode::OpenRead:
      case FastOpCode::NullRow: {
        step_instruction_count += op.b;
        if (op.op == FastOpCode::OpenRead &&
            (op.flags & vm_detail::kFastOpFlagOpenReadTable) != 0U) {
          RuntimeCursor& rt = cursors_[op.a];
          if (rt.peek_single_row_eligible && rt.columns.prepared_field_count() == op.c &&
              !rt.column_cache.bytes &&
              (writer_ != nullptr || (database_ != nullptr && pager_ != nullptr &&
                                      pager_->TryPeekCachedFrame(PageNumber(op.d)) != nullptr)))
              [[likely]] {
            rt.row_state = RuntimeCursor::RowState::Ordinary;
            rt.row_bytes = {};
            rt.column_cache_status = 0U;
            rt.fast_row_counter = 0U;
            rt.has_fast_local_row = false;
            rt.has_fast_rowid = false;
            rt.fast_columns_ready = false;
            rt.has_deferred_peek_rowid = false;
            if (!rt.peek_single_row_active) {
              rt.peek_single_row_active = true;
              ++peek_single_row_active_count_;
            }
            rt.peek_single_row_rowid.reset();
            rt.peek_leaf_cache.Reset();
            continue;
          }
        }
        if (op.op == FastOpCode::NullRow && active_batch.cursor_id == op.a) {
          flush_active_batch();
        }
        const FastHandledOutcome outcome = ExecFastTryOpenOrNullRow(op, step_instruction_count);
        if (outcome == FastHandledOutcome::Handled) [[likely]] {
          continue;
        }
        if (outcome == FastHandledOutcome::Failed) {
          return false;
        }
        flush_active_batch();
        if (!ExecFastOpenOrNullRowFallback(op, step_instruction_count)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Close: {
        step_instruction_count += op.b;
        if (active_batch.cursor_id == op.a) {
          flush_active_batch();
        }
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.peek_single_row_active && rt.IsClosed()) [[likely]] {
          rt.peek_single_row_active = false;
          --peek_single_row_active_count_;
          rt.peek_single_row_rowid.reset();
          rt.ClearRecordCacheAndBytes();
          continue;
        }
        if (!ExecFastClose(op, step_instruction_count)) {
          return false;
        }
        continue;
      }
      case FastOpCode::CheckTopN: {
        ++step_instruction_count;
        const bool pure_topn = (op.flags & vm_detail::kFastOpFlagTopNPure) != 0U;
        if (pure_topn && top_ns_[op.a].has_value() &&
            top_ns_[op.a]->TryFastRejectFirstKey(regs[op.b])) [[likely]] {
          break;
        }
        if (!pure_topn) {
          flush_active_batch();
        }
        auto rejected = ExecFastCheckTopN(op);
        if (!rejected.has_value()) {
          return fail_step(op.orig_pc, std::move(rejected.error()));
        }
        if (!pure_topn) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          RefreshActiveWriteSession();
        }
        if (*rejected) {
          break;
        }
        continue;
      }
      case FastOpCode::InsertTopN: {
        ++step_instruction_count;
        const bool pure_topn = (op.flags & vm_detail::kFastOpFlagTopNPure) != 0U;
        if (!pure_topn) {
          flush_active_batch();
        }
        auto inserted = ExecFastInsertTopN(op);
        if (!inserted.has_value()) {
          return fail_step(op.orig_pc, std::move(inserted.error()));
        }
        if (!pure_topn) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          RefreshActiveWriteSession();
        }
        continue;
      }
      case FastOpCode::CloseWrite:
        write_cursors_.data()[op.a].CloseFast();
        continue;
      case FastOpCode::ResolveInsertRowId:
        if (regs[op.a].type() == SqlValueType::Integer) [[likely]] {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(regs[op.a]));
          continue;
        }
        flush_active_batch();
        if (!ExecFastWriteFallback(op, step_instruction_count)) {
          return false;
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      case FastOpCode::OpenWrite: {
        const WriteCursorDescriptor& desc = write_descs[op.a];
        auto& rt = write_cursors_.data()[op.a];
        if (desc.database_index == 0U && !desc.pending_root && active_write_session_ != nullptr)
            [[likely]] {
          const bool is_table = desc.storage == WriteCursorStorageKind::RowIdTable;
          if ((is_table || rt.cached_index_info.has_value()) &&
              active_write_session_->TryOpenFastWriteRoot(PageNumber(desc.root_page.value()),
                                                          is_table, rt.fast_root)) [[likely]] {
            rt.fast_open = true;
            continue;
          }
        }
        [[fallthrough]];
      }
      case FastOpCode::BuildTableRecord:
      case FastOpCode::InsertIndex:
      case FastOpCode::DeleteIndex:
      case FastOpCode::CheckInsertRowId:
      case FastOpCode::InsertTable:
      case FastOpCode::UpdateTable:
      case FastOpCode::UpdateCurrentTable:
      case FastOpCode::DeleteTable: {
        if (op.op == FastOpCode::BuildTableRecord) {
          const auto st = vm_detail::TryBuildSmallTableRecord(
              write_descs[op.a], regs + op.b, static_cast<TableRecordAffinityMode>(op.flags),
              allow_format4_ints, limits_.maximum_value_bytes, record_build_buffer_, regs[op.c]);
          if (st == vm_detail::FastBuildRecordStatus::Built) [[likely]] {
            continue;
          }
          if (st != vm_detail::FastBuildRecordStatus::Fallback) {
            return FailStepCode(op.orig_pc + 1U,
                                st == vm_detail::FastBuildRecordStatus::NotNullViolation
                                    ? ErrorCode::Constraint
                                    : ErrorCode::TooLarge,
                                step_instruction_count,
                                st == vm_detail::FastBuildRecordStatus::NotNullViolation
                                    ? "NOT NULL constraint failed"
                                    : "encoded record exceeds value limit");
          }
        } else if ((op.op == FastOpCode::InsertIndex || op.op == FastOpCode::DeleteIndex) &&
                   active_write_session_ != nullptr && write_cursors_.data()[op.a].fast_open &&
                   write_cursors_.data()[op.a].cached_index_info.has_value()) [[likely]] {
          flush_active_batch();
          auto& rt = write_cursors_.data()[op.a];
          const std::span<const SqlValue> vals{regs + op.b, op.c};
          const auto& desc = write_descs[op.a];
          const IndexFastMutationStatus st =
              op.op == FastOpCode::InsertIndex
                  ? active_write_session_->TryInsertIndexFast(
                        rt.fast_root, vals, *rt.cached_index_info,
                        desc.unique ? std::optional<std::size_t>{desc.key_term_count}
                                    : std::nullopt)
                  : active_write_session_->TryDeleteIndexFast(rt.fast_root, vals,
                                                              *rt.cached_index_info);
          if (st == IndexFastMutationStatus::Done) [[likely]] {
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
            if (!cursors_.empty()) {
              SyncExternalCursorInvalidation();
            }
            continue;
          }
          if (st == IndexFastMutationStatus::Duplicate || st == IndexFastMutationStatus::NotFound) {
            return FailStepCode(op.orig_pc + 1U,
                                st == IndexFastMutationStatus::Duplicate ? ErrorCode::Constraint
                                                                         : ErrorCode::Corruption,
                                step_instruction_count,
                                st == IndexFastMutationStatus::Duplicate
                                    ? "UNIQUE constraint failed"
                                    : "old index key does not exist");
          }
        } else {
          if (op.op != FastOpCode::OpenWrite && op.op != FastOpCode::CheckInsertRowId) {
            flush_active_batch();
          }
          const FastHandledOutcome outcome = ExecFastTryWriteOp(op, step_instruction_count);
          if (outcome == FastHandledOutcome::Handled) [[likely]] {
            continue;
          }
          if (outcome == FastHandledOutcome::Failed) {
            return false;
          }
        }
        flush_active_batch();
        if (!ExecFastWriteFallback(op, step_instruction_count)) {
          return false;
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
      case FastOpCode::CheckRowIdExists:
      case FastOpCode::DeleteCurrentTable: {
        step_instruction_count += op.c;
        flush_active_batch();
        const FastJumpWriteOutcome outcome =
            ExecFastJumpWriteAndFallback(op, step_instruction_count);
        if (outcome == FastJumpWriteOutcome::Failed) {
          return false;
        }
        if (outcome == FastJumpWriteOutcome::ReloadPc) [[unlikely]] {
          if (program_counter_ <= op.orig_pc && IsBackwardInterrupted(op)) [[unlikely]] {
            return FailFastInterrupted(op.orig_pc, step_instruction_count);
          }
          pc = ops + orig_to_fast[program_counter_];
          continue;
        }
        if (outcome == FastJumpWriteOutcome::Jumped) {
          break;
        }
        continue;
      }
      case FastOpCode::AddSteps:
        step_instruction_count += op.a;
        continue;
      case FastOpCode::ResultRow:
        step_instruction_count += op.c;
        program_counter_ = op.orig_pc + 1U;
        FlushInstructionCounters(step_instruction_count);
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
        FlushInstructionCounters(step_instruction_count);
        ClearExecution();
        state_ = VmState::Done;
        step_out = VmStep::Done;
        return true;
      case FastOpCode::FallbackOrig: {
        flush_active_batch();
        step_instruction_count += op.a;
        bool returned_step = false;
        if (!ExecFastFallbackOrig(op, step_instruction_count, any_peek_used, returned_step,
                                  step_out)) {
          return false;
        }
        if (returned_step) {
          return true;
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
    }
    if (IsBackwardInterrupted(op)) [[unlikely]] {
      return FailFastInterrupted(op.orig_pc, step_instruction_count);
    }
    pc = ops + op.d;
  }
}

}  // namespace modern_sqlite
