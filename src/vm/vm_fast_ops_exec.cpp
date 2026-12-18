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
#include "vm_record_fast.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::CountSqliteUtf8Chars;
using vm_detail::EvaluateOrdering;
using vm_detail::FastOp;
using vm_detail::FastOpCode;
using vm_detail::FindSqliteInstrText;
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
    BtreeWriteSession*& active_session;
    ~ActiveLeafBatchGuard() noexcept {
      flush();
      active_session = nullptr;
    }
  };
  active_write_session_ = writer_ != nullptr ? writer_->TryActiveWriteSessionFast() : nullptr;
  const ActiveLeafBatchGuard active_batch_guard{.flush = flush_active_batch,
                                                .active_session = active_write_session_};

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
  const auto fail_step = [&](std::uint32_t orig_pc, Error&& error) noexcept -> bool {
    return FailFastStep(orig_pc, std::move(error), step_instruction_count);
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
  const auto jump_to = [&](const FastOp& op, std::uint32_t target) -> bool {
    if (!check_backward_interrupt(op)) {
      return false;
    }
    pc = ops + target;
    return true;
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
      if (!ExecFastPatchedCompareJump(op, step_instruction_count, jump_on_match, jump_on_null,
                                      taken)) {
        return false;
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
    const FastOp& op = *pc++;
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
        if (!jump_to(op, op.d)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfTrue: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) != 0)
                               : (TruthValue(input) == SqlTruthValue::True);
        if (taken && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      }
      case FastOpCode::JumpIfFalse: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) == 0)
                               : (TruthValue(input) == SqlTruthValue::False);
        if (taken && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      }
      case FastOpCode::JumpIfTrueOrNull: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) != 0)
                               : (TruthValue(input) != SqlTruthValue::False);
        if (taken && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      }
      case FastOpCode::JumpIfFalseOrNull: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) == 0)
                               : (TruthValue(input) != SqlTruthValue::True);
        if (taken && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      }
      case FastOpCode::JumpIfNull:
        step_instruction_count += op.b;
        if (regs[op.a].type() == SqlValueType::Null && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      case FastOpCode::JumpIfNotNull:
        step_instruction_count += op.b;
        if (regs[op.a].type() != SqlValueType::Null && !jump_to(op, op.d)) {
          return false;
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
            if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
              SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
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
            if (TryPopulateFastRowForReadField(CursorId{op.a}, rt) && rt.has_fast_rowid) {
              SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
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
          if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
            SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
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
          if (TryPopulateFastRowForReadField(CursorId{op.a}, rt) && rt.has_fast_rowid) {
            SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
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
            if (active_batch.is_table) {
              ByteView local{};
              std::int64_t rid = 0;
              if (active_batch.batch.page->TryDecodeTableLeafLocalCellFast(next_idx, local, rid)) {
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
                if (!jump_to(op, op.d)) {
                  return false;
                }
                continue;
              }
            } else {
              ByteView local{};
              if (active_batch.batch.page->TryDecodeIndexLeafLocalCellFast(next_idx, local)) {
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
                if (!jump_to(op, op.d)) {
                  return false;
                }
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
                    batch.page->TryDecodeTableLeafLocalCellFast(next_idx, local, rid)) {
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
              if (!jump_to(op, op.d)) {
                return false;
              }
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
                    batch.page->TryDecodeIndexLeafLocalCellFast(next_idx, local)) {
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
              if (!jump_to(op, op.d)) {
                return false;
              }
              continue;
            }
          } else if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
                     mut != nullptr) {
            bool has_next = false;
            ByteView local{};
            std::int64_t rid = 0;
            if (mut->TryNextLocalFast(has_next, local, rid)) {
              if (!has_next) {
                rt.ClearRecordCache();
                continue;
              }
              if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                rt.columns.Invalidate();
                rt.column_cache_status = 0U;
              }
              rt.row_bytes = local;
              rt.fast_row_counter = fast_row_epoch_;
              rt.fast_rowid = rid;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              if (!jump_to(op, op.d)) {
                return false;
              }
              continue;
            }
          } else if (const auto* rel = std::get_if<RelationId>(&rt.storage); rel != nullptr) {
            bool has_row = false;
            EphemeralRelation& erel = Relation(*rel);
            const RelationPurpose purpose = program_->relation(*rel).relation_purpose;
            const SqlValue* flat_row = nullptr;
            std::size_t flat_cols = 0U;
            if (purpose == RelationPurpose::Materialized &&
                erel.TryAdvanceMaterializedFlatRow(has_row, flat_row, flat_cols)) {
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
              if (!jump_to(op, op.d)) {
                return false;
              }
              continue;
            }
            ByteView local{};
            const bool advanced_ok = purpose == RelationPurpose::OrderedLookup
                                         ? erel.TryAdvanceOrderedInMemory(has_row, local)
                                         : erel.TryAdvanceMaterializedInMemory(has_row, local);
            if (advanced_ok) {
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
                rt.row_bytes = local;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
              } else {
                rt.has_fast_local_row = false;
              }
              rt.has_fast_rowid = false;
              rt.fast_columns_ready = false;
              if (!jump_to(op, op.d)) {
                return false;
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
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
              if (active_batch.batch.page->TryDecodeTableLeafLocalCellFast(prev_idx, local, rid)) {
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
                if (!jump_to(op, op.d)) {
                  return false;
                }
                continue;
              }
            } else {
              ByteView local{};
              if (active_batch.batch.page->TryDecodeIndexLeafLocalCellFast(prev_idx, local)) {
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
                if (!jump_to(op, op.d)) {
                  return false;
                }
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
                batch.page->TryDecodeTableLeafLocalCellFast(batch.current_index - 1U, local, rid)) {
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
              if (!jump_to(op, op.d)) {
                return false;
              }
              continue;
            }
          } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
            BtreeLeafBatch batch{};
            ByteView local{};
            if (idx->TryBorrowLeafBatch(batch) && batch.current_index > 0U &&
                batch.page->TryDecodeIndexLeafLocalCellFast(batch.current_index - 1U, local)) {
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
              if (!jump_to(op, op.d)) {
                return false;
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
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
        const std::uint32_t arg_base = op.a;
        const std::uint32_t arg_count = op.b;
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
            if (arg_count == 1U || arg_count == 2U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              int digits = 0;
              bool arg1_ok = true;
              if (arg_count == 2U) {
                const SqlValue& a1 = regs[arg_base + 1U];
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
                    } else if (!ExecFastCopyTextOrBlob(
                                   regs[op.c],
                                   ByteView{reinterpret_cast<const std::byte*>(slice.data()),
                                            slice.size()},
                                   true,
                                   {.orig_pc = op.orig_pc, .step_count = step_instruction_count})) {
                      return false;
                    }
                    continue;
                  }
                }
              }
            }
            break;
          case BuiltinScalarKind::Like:
            if (arg_count == 2U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValue& a1 = regs[arg_base + 1U];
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
                          .first_arg = RegisterId{arg_base},
                          .arg_count = arg_count,
                          .loc = {.orig_pc = op.orig_pc, .step_count = step_instruction_count},
                      })) {
          return false;
        }
        continue;
      }
      case FastOpCode::AggregateControl: {
        if (!ExecFastAggregateControl(op, step_instruction_count)) {
          return false;
        }
        continue;
      }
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
        if (op.flags != 0U) {
          Status stepped;
          if (rt.TryStepFastIntHit(vals, stepped) || rt.TryStepFastTextHit(vals, stepped)) {
            if (!stepped.has_value()) {
              return fail_step(op.orig_pc, std::move(stepped.error()));
            }
            continue;
          }
          if (!ExecFastStepHashGroupSlow(op, step_instruction_count)) {
            return false;
          }
          continue;
        }
        flush_active_batch();
        if (!ExecFastStepHashGroupSlow(op, step_instruction_count)) {
          return false;
        }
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
        const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
        if (!pure_hj) {
          flush_active_batch();
        }
        if (!ExecFastBuildHashJoin(op, step_instruction_count)) {
          return false;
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
            if (!jump_to(op, op.d)) {
              return false;
            }
          } else if (rt.current_row_overflowed()) [[unlikely]] {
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
        if (!matched && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      }
      case FastOpCode::NextHashJoin: {
        step_instruction_count += op.b;
        vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
        const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
        bool found = false;
        if (pure_hj && rt.TryNextFastInt(found)) {
          if (found && !jump_to(op, op.d)) {
            return false;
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
        if (matched && !jump_to(op, op.d)) {
          return false;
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
          if (rt.peek_single_row_active) {
            bool found = false;
            if (TryPeekSingleRowLookup(CursorId{op.a}, SqlValueAccess::Integer(key), found)) {
              any_peek_used = true;
              if (!found) {
                if (!jump_to(op, op.d)) {
                  return false;
                }
              }
              continue;
            }
          } else if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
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
                if (!jump_to(op, op.d)) {
                  return false;
                }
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
                  RecordTableLeafHint(
                      PageNumber(program_->cursor(CursorId{op.a}).root_page.value()),
                      TableLeafHint{
                          .leaf_page = seek_res.leaf_page,
                          .cell_index = seek_res.cell_index,
                      },
                      seek_res.rowid);
                }
              }
              continue;
            }
          }
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U && !jump_to(op, op.d)) {
          return false;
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
          if (rt.peek_single_row_active) {
            bool found = false;
            if (TryPeekSingleRowLookup(CursorId{op.a}, SqlValueAccess::Integer(key), found)) {
              any_peek_used = true;
              if (!found) {
                return fail_step(op.orig_pc,
                                 VmError(ErrorCode::Corruption,
                                         "index rowid does not resolve to a table record"));
              }
              continue;
            }
          } else if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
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
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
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
        if (duplicate && !jump_to(op, op.d)) {
          return false;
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
        if (jumped && !jump_to(op, op.d)) {
          return false;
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
        RuntimeCursor& rt = cursors_[op.a];
        EphemeralRelation& erel = Relation(RelationId{op.c});
        bool has_row = false;
        const SqlValue* flat_row = nullptr;
        std::size_t flat_cols = 0U;
        if (erel.TryFirstMaterializedFlatRow(has_row, flat_row, flat_cols)) {
          rt.ClearRecordCache();
          if (!has_row) {
            if (!jump_to(op, op.d)) {
              return false;
            }
          } else if (op.c >= relation_subtypes_.size() ||
                     relation_subtypes_[op.c].subtypes.empty()) {
            rt.fast_flat_row = flat_row;
            rt.fast_flat_cols = static_cast<std::uint32_t>(flat_cols);
            rt.fast_row_counter = fast_row_epoch_;
          }
          continue;
        }
        ByteView local{};
        if (erel.TryFirstMaterializedInMemory(has_row, local)) {
          rt.ClearRecordCache();
          if (!has_row) {
            if (!jump_to(op, op.d)) {
              return false;
            }
          } else if (op.c >= relation_subtypes_.size() ||
                     relation_subtypes_[op.c].subtypes.empty()) {
            rt.row_bytes = local;
            rt.fast_row_counter = fast_row_epoch_;
            rt.has_fast_local_row = true;
          }
          continue;
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U && !jump_to(op, op.d)) {
          return false;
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
          if (!jump_to(op, op.d)) {
            return false;
          }
          continue;
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U && !jump_to(op, op.d)) {
          return false;
        }
        continue;
      }
      case FastOpCode::CheckIndexRange1: {
        step_instruction_count += op.c;
        std::uint8_t checked = 2U;
        const RuntimeCursor& rt = cursors_[op.a];
        const SqlValue& kv = regs[op.b];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary && rt.has_fast_local_row &&
            rt.fast_row_counter == fast_row_epoch_ && kv.type() == SqlValueType::Integer)
            [[likely]] {
          std::int64_t lv = 0;
          if (TryReadInlineInt64Field0(rt.row_bytes, allow_format4_ints, lv)) [[likely]] {
            const std::int64_t rv = SqlValueAccess::Integer(kv);
            int cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
            if ((op.flags & vm_detail::kFastOpFlagIndexDesc) != 0U) {
              cmp = -cmp;
            }
            MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
            const auto mode = static_cast<IndexRangeEndMode>(
                (static_cast<std::uint32_t>(op.flags) >> 1U) & 0x03U);
            const bool ended =
                mode == IndexRangeEndMode::Inclusive
                    ? (cmp > 0)
                    : (mode == IndexRangeEndMode::Exclusive
                           ? (cmp >= 0)
                           : (mode == IndexRangeEndMode::ReverseInclusive ? (cmp < 0)
                                                                          : (cmp <= 0)));
            checked = ended ? 1U : 0U;
          }
        }
        if (checked == 2U) {
          checked = ExecFastCheckIndexRange1(op, allow_format4_ints);
        }
        if (checked == 0U) {
          continue;
        }
        if (checked == 1U) {
          if (!jump_to(op, op.d)) {
            return false;
          }
          continue;
        }
        flush_active_batch();
        program_counter_ = op.orig_pc + 1U;
        if (!ExecFastOrigDispatch(op, step_instruction_count)) {
          return false;
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ != op.orig_pc + 1U && !jump_to(op, op.d)) {
          return false;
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
            if (!jump_to(op, op.d)) {
              return false;
            }
          } else {
            sc.Invalidate();
          }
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
          if (!jump_to(op, op.d)) {
            return false;
          }
        }
        continue;
      }
      case FastOpCode::CheckRelationMembership: {
        step_instruction_count += op.b;
        if (relations_[op.a].has_value()) [[likely]] {
          if (!jump_to(op, op.d)) {
            return false;
          }
          continue;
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
            program_counter_ = op.orig_pc;
            flush_counters();
            return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
          }
          pc = ops + op.c;
        } else if (*outcome == 0U) {
          if (!jump_to(op, op.d)) {
            return false;
          }
        } else {
          const auto& orig =
              InstructionGet<ProbeRelationMembershipInstruction>(orig_insns[op.orig_pc]);
          const std::uint32_t nt = orig_to_fast[orig.null_target.value()];
          if (std::cmp_less_equal(nt, pc - ops - 1) && interrupt_flag_ != nullptr &&
              interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
            program_counter_ = op.orig_pc;
            flush_counters();
            return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
          }
          pc = ops + nt;
        }
        continue;
      }
      case FastOpCode::OpenRead:
      case FastOpCode::NullRow: {
        step_instruction_count += op.b;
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
        DeactivatePeekSingleRowCursor(rt);
        rt.ClearRecordCache();
        if (rt.column_cache.bytes) {
          rt.column_cache.bytes.reset();
        }
        if (const auto* rel = std::get_if<RelationId>(&rt.storage); rel != nullptr) {
          if (auto cleared = Relation(*rel).ClearPosition(); !cleared.has_value()) {
            return fail_step(op.orig_pc, std::move(cleared.error()));
          }
        }
        rt.ReleaseStorageToReusePool();
        continue;
      }
      case FastOpCode::CheckTopN: {
        ++step_instruction_count;
        const bool pure_topn = (op.flags & vm_detail::kFastOpFlagTopNPure) != 0U;
        if (pure_topn && top_ns_[op.a].has_value() &&
            top_ns_[op.a]->TryFastRejectFirstKey(regs[op.b])) [[likely]] {
          if (!jump_to(op, op.d)) {
            return false;
          }
          continue;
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
          if (!jump_to(op, op.d)) {
            return false;
          }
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
      case FastOpCode::ResolveInsertRowId:
        if (op.op == FastOpCode::ResolveInsertRowId && regs[op.a].type() == SqlValueType::Integer)
            [[likely]] {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(regs[op.a]));
          continue;
        }
        [[fallthrough]];
      case FastOpCode::BuildTableRecord:
      case FastOpCode::InsertIndex:
      case FastOpCode::DeleteIndex:
      case FastOpCode::CheckInsertRowId:
      case FastOpCode::InsertTable:
      case FastOpCode::UpdateTable:
      case FastOpCode::UpdateCurrentTable:
      case FastOpCode::DeleteTable: {
        FastHandledOutcome outcome = FastHandledOutcome::NeedFallback;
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
          outcome = ExecFastTryWriteOp(op, allow_format4_ints, step_instruction_count);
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
          if (program_counter_ <= op.orig_pc && !check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + orig_to_fast[program_counter_];
          continue;
        }
        if (outcome == FastJumpWriteOutcome::Jumped && !jump_to(op, op.d)) {
          return false;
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
  }
}

}  // namespace modern_sqlite
