#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "vm_window_internal.hpp"

namespace modern_sqlite::vm_detail {
namespace {

struct AggregateCleanupGuard {
  const AggregateFunction* fn = nullptr;
  AggregateState* st = nullptr;
  ~AggregateCleanupGuard() {
    if (fn != nullptr && st != nullptr && st->valid() && !st->finalized()) {
      [[maybe_unused]] const auto cleanup = fn->Finalize(*st);
    }
  }
};

struct ExactSigned128 {
  std::uint64_t lo = 0U;
  std::int64_t hi = 0;

  constexpr void Add(std::int64_t v) noexcept {
    const auto uv = static_cast<std::uint64_t>(v);
    const std::uint64_t next_lo = lo + uv;
    const std::int64_t carry = next_lo < lo ? 1 : 0;
    const std::int64_t sign_ext = v < 0 ? -1 : 0;
    lo = next_lo;
    hi = static_cast<std::int64_t>(static_cast<std::uint64_t>(hi) +
                                   static_cast<std::uint64_t>(sign_ext) +
                                   static_cast<std::uint64_t>(carry));
  }

  constexpr void Sub(std::int64_t v) noexcept {
    const auto uv = static_cast<std::uint64_t>(v);
    const std::int64_t borrow = lo < uv ? 1 : 0;
    const std::int64_t sign_ext = v < 0 ? -1 : 0;
    lo = lo - uv;
    hi = static_cast<std::int64_t>(static_cast<std::uint64_t>(hi) -
                                   static_cast<std::uint64_t>(sign_ext) -
                                   static_cast<std::uint64_t>(borrow));
  }

  [[nodiscard]] constexpr bool FitsInt64(std::int64_t& out) const noexcept {
    const auto signed_lo = static_cast<std::int64_t>(lo);
    const std::int64_t expected_hi = signed_lo < 0 ? -1 : 0;
    if (hi != expected_hi) {
      return false;
    }
    out = signed_lo;
    return true;
  }
};

struct KbnAccumulator {
  double sum = 0.0;
  double err = 0.0;

  void InitFromInt64(std::int64_t value) noexcept {
    constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
    if (value <= -kExactDoubleLimit || value >= kExactDoubleLimit) {
      const std::int64_t small = value % INT64_C(16384);
      sum = static_cast<double>(value - small);
      err = static_cast<double>(small);
      return;
    }
    sum = static_cast<double>(value);
    err = 0.0;
  }

  void StepDouble(double value) noexcept {
    const double next = sum + value;
    if (std::fabs(sum) > std::fabs(value)) {
      err += (sum - next) + value;
    } else {
      err += (value - next) + sum;
    }
    sum = next;
  }

  void StepInt64(std::int64_t value) noexcept {
    constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
    if (value <= -kExactDoubleLimit || value >= kExactDoubleLimit) {
      const std::int64_t small = value % INT64_C(16384);
      StepDouble(static_cast<double>(value - small));
      StepDouble(static_cast<double>(small));
      return;
    }
    StepDouble(static_cast<double>(value));
  }

  [[nodiscard]] double Total() const noexcept { return std::isfinite(err) ? (sum + err) : sum; }
};

struct RangeCheckArgs {
  const SqlValue& candidate;
  const SqlValue& current;
  const SqlValue& offset;
  bool is_following = false;
  const Collation& collation;
  BytecodeSortOrder order = BytecodeSortOrder::Ascending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::First;
};

[[nodiscard]] SqlValue SqliteAddOrSubtract(const SqlValue& left_orig, const SqlValue& right_orig,
                                           bool subtract) {
  if (left_orig.type() == SqlValueType::Null || right_orig.type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (subtract) {
    SqlValue out;
    SqlValueAccess::Subtract(out, left_orig, right_orig);
    return out;
  }
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;
  const SqlValue& left = SqlValueAccess::NumericOperand(
      left_orig, converted_left, SqlValueAccess::NumericOperandPolicy::Arithmetic);
  const SqlValue& right = SqlValueAccess::NumericOperand(
      right_orig, converted_right, SqlValueAccess::NumericOperandPolicy::Arithmetic);
  const auto li = left.integer_value();
  const auto ri = right.integer_value();
  if (li.has_value() && ri.has_value()) {
    if (const auto sum = CheckedAdd(*li, *ri); sum.has_value()) {
      return SqlValue::Integer(*sum);
    }
  }
  return SqlValue::Real(NumericAsDouble(left) + NumericAsDouble(right));
}

[[nodiscard]] SqlValue RangeShiftForward(const SqlValue& value, const SqlValue& offset,
                                         bool is_desc) {
  if (value.type() != SqlValueType::Integer && value.type() != SqlValueType::Real) {
    return value.Clone();
  }
  return SqliteAddOrSubtract(value, offset, is_desc);
}

[[nodiscard]] bool RangeSatisfiesStart(const RangeCheckArgs& a) {
  const bool cand_null = a.candidate.type() == SqlValueType::Null;
  const bool cur_null = a.current.type() == SqlValueType::Null;
  if (cand_null || cur_null) {
    if (cand_null && cur_null) {
      return true;
    }
    const bool nulls_first = a.null_placement == BytecodeNullPlacement::First;
    return cand_null ? !nulls_first : nulls_first;
  }
  const bool is_desc = a.order == BytecodeSortOrder::Descending;
  const BytecodeNullPlacement post_shift_null =
      is_desc ? BytecodeNullPlacement::Last : BytecodeNullPlacement::First;
  if (a.is_following) {
    // candidate >= current + offset (in sort order)
    const SqlValue shifted = RangeShiftForward(a.current, a.offset, is_desc);
    return CompareOrderedValue(shifted, a.candidate, a.collation, a.order, post_shift_null) <= 0;
  }
  // start is PRECEDING: candidate + offset >= current (in sort order)
  if ((a.candidate.type() == SqlValueType::Integer || a.candidate.type() == SqlValueType::Real) &&
      CompareOrderedValue(a.candidate, a.current, a.collation, a.order, post_shift_null) >= 0) {
    return true;
  }
  const SqlValue shifted = RangeShiftForward(a.candidate, a.offset, is_desc);
  return CompareOrderedValue(shifted, a.current, a.collation, a.order, post_shift_null) >= 0;
}

[[nodiscard]] bool RangeSatisfiesEnd(const RangeCheckArgs& a) {
  const bool cand_null = a.candidate.type() == SqlValueType::Null;
  const bool cur_null = a.current.type() == SqlValueType::Null;
  if (cand_null || cur_null) {
    if (cand_null && cur_null) {
      return true;
    }
    const bool nulls_first = a.null_placement == BytecodeNullPlacement::First;
    return cand_null ? nulls_first : !nulls_first;
  }
  const bool is_desc = a.order == BytecodeSortOrder::Descending;
  const BytecodeNullPlacement post_shift_null =
      is_desc ? BytecodeNullPlacement::Last : BytecodeNullPlacement::First;
  if (a.is_following) {
    // candidate <= current + offset (in sort order), i.e. current + offset >= candidate
    if ((a.current.type() == SqlValueType::Integer || a.current.type() == SqlValueType::Real) &&
        CompareOrderedValue(a.current, a.candidate, a.collation, a.order, post_shift_null) >= 0) {
      return true;
    }
    const SqlValue shifted = RangeShiftForward(a.current, a.offset, is_desc);
    return CompareOrderedValue(shifted, a.candidate, a.collation, a.order, post_shift_null) >= 0;
  }
  // end is PRECEDING: candidate + offset <= current (in sort order)
  const SqlValue shifted = RangeShiftForward(a.candidate, a.offset, is_desc);
  return CompareOrderedValue(shifted, a.current, a.collation, a.order, post_shift_null) <= 0;
}

[[nodiscard]] Result<std::int64_t> ParsePositiveNthValue(const SqlValue& value) {
  const auto n = LosslessRowId(value);
  if (!n.has_value() || *n <= 0) {
    return std::unexpected(Error::Create(
        ErrorCode::Generic, "second argument to nth_value must be a positive integer"));
  }
  return *n;
}

[[nodiscard]] std::int64_t NtileParameterToInt64(const SqlValue& value) {
  if (value.type() == SqlValueType::Null) {
    return 0;
  }
  if (value.type() == SqlValueType::Integer) {
    return value.integer_value().value_or(0);
  }
  const SqlValue cast = CastValue(value.Clone(), CastTarget::Integer);
  return cast.integer_value().value_or(0);
}

void CopyRowArgs(const WindowPartitionView& part, std::size_t row_idx,
                 std::span<const std::uint32_t> arg_fields, std::vector<SqlValue>& out_args) {
  const SqlValue* const row = part.RowAt(row_idx);
  for (std::size_t a = 0U; a < arg_fields.size(); ++a) {
    out_args[a] = row[arg_fields[a]].Clone();
  }
}

struct WindowFrameBounds {
  std::size_t start = 0U;
  std::size_t end = 0U;
};

// Monotonic frame-bound cursor advancing [start, end) across r = 0..part_size-1.
class WindowFrameCursor final {
 public:
  WindowFrameCursor(const WindowPartitionView& part, const WindowInvocationDescriptor& inv,
                    const RuntimeWindowInvocation& inv_rt,
                    const EvaluatedFrameOffsets& off) noexcept
      : part_(part), inv_(inv), inv_rt_(inv_rt), off_(off) {}

  [[nodiscard]] WindowFrameBounds NextBounds(std::size_t r) {
    const std::size_t part_size = part_.part_size;
    std::size_t f_start = 0U;
    std::size_t f_end = 0U;
    if (inv_.frame_units == BytecodeWindowFrameUnits::Rows) {
      f_start = ComputeRowsStart(r, part_size);
      f_end = ComputeRowsEnd(r, part_size);
    } else if (inv_.frame_units == BytecodeWindowFrameUnits::Groups ||
               (!off_.start_range.has_value() && !off_.end_range.has_value())) {
      const std::size_t g = part_.row_to_peer[r];
      f_start = ComputeGroupsStart(g, part_size);
      f_end = ComputeGroupsEnd(g, part_size);
    } else {
      // RANGE with offset PRECEDING/FOLLOWING (exactly one ORDER BY expression).
      const WindowColumnKeyDescriptor& ord_key = inv_.order_by[0];
      const Collation& ord_coll = *inv_rt_.order_collations[0];
      const SqlValue& cur_val = part_.RowAt(r)[ord_key.field_index];
      const std::size_t g = part_.row_to_peer[r];
      f_start = ComputeRangeStart(g, cur_val, ord_key, ord_coll, part_size);
      f_end = ComputeRangeEnd(g, cur_val, ord_key, ord_coll, part_size);
    }
    if (f_start > f_end) {
      f_start = f_end;
    }
    return WindowFrameBounds{.start = f_start, .end = f_end};
  }

 private:
  [[nodiscard]] std::size_t ComputeRowsStart(std::size_t r, std::size_t part_size) const noexcept {
    switch (inv_.start_kind) {
      case BytecodeWindowFrameBoundKind::UnboundedPreceding:
        return 0U;
      case BytecodeWindowFrameBoundKind::Preceding: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.start_int));
        return k >= r ? 0U : (r - static_cast<std::size_t>(k));
      }
      case BytecodeWindowFrameBoundKind::CurrentRow:
        return r;
      case BytecodeWindowFrameBoundKind::Following: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.start_int));
        return k >= (part_size - r) ? part_size : (r + static_cast<std::size_t>(k));
      }
      case BytecodeWindowFrameBoundKind::UnboundedFollowing:
        return part_size;
    }
    return 0U;
  }

  [[nodiscard]] std::size_t ComputeRowsEnd(std::size_t r, std::size_t part_size) const noexcept {
    switch (inv_.end_kind) {
      case BytecodeWindowFrameBoundKind::UnboundedPreceding:
        return 0U;
      case BytecodeWindowFrameBoundKind::Preceding: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.end_int));
        return k > r ? 0U : (r - static_cast<std::size_t>(k) + 1U);
      }
      case BytecodeWindowFrameBoundKind::CurrentRow:
        return r + 1U;
      case BytecodeWindowFrameBoundKind::Following: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.end_int));
        return k >= (part_size - r - 1U) ? part_size : (r + static_cast<std::size_t>(k) + 1U);
      }
      case BytecodeWindowFrameBoundKind::UnboundedFollowing:
        return part_size;
    }
    return part_size;
  }

  [[nodiscard]] std::size_t ComputeGroupsStart(std::size_t g,
                                               std::size_t part_size) const noexcept {
    const std::size_t peer_count = part_.peer_starts.size();
    switch (inv_.start_kind) {
      case BytecodeWindowFrameBoundKind::UnboundedPreceding:
        return 0U;
      case BytecodeWindowFrameBoundKind::Preceding: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.start_int));
        return k >= g ? 0U : part_.peer_starts[g - static_cast<std::size_t>(k)];
      }
      case BytecodeWindowFrameBoundKind::CurrentRow:
        return part_.peer_starts[g];
      case BytecodeWindowFrameBoundKind::Following: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.start_int));
        return k >= (peer_count - g) ? part_size
                                     : part_.peer_starts[g + static_cast<std::size_t>(k)];
      }
      case BytecodeWindowFrameBoundKind::UnboundedFollowing:
        return part_size;
    }
    return 0U;
  }

  [[nodiscard]] std::size_t ComputeGroupsEnd(std::size_t g, std::size_t part_size) const noexcept {
    const std::size_t peer_count = part_.peer_starts.size();
    switch (inv_.end_kind) {
      case BytecodeWindowFrameBoundKind::UnboundedPreceding:
        return 0U;
      case BytecodeWindowFrameBoundKind::Preceding: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.end_int));
        return k > g ? 0U : part_.peer_ends[g - static_cast<std::size_t>(k)];
      }
      case BytecodeWindowFrameBoundKind::CurrentRow:
        return part_.peer_ends[g];
      case BytecodeWindowFrameBoundKind::Following: {
        const auto k = static_cast<std::uint64_t>(VerifiedOpen(off_.end_int));
        return k >= (peer_count - g - 1U) ? part_size
                                          : part_.peer_ends[g + static_cast<std::size_t>(k)];
      }
      case BytecodeWindowFrameBoundKind::UnboundedFollowing:
        return part_size;
    }
    return part_size;
  }

  [[nodiscard]] std::size_t ComputeRangeStart(std::size_t g, const SqlValue& cur_val,
                                              const WindowColumnKeyDescriptor& ord_key,
                                              const Collation& ord_coll, std::size_t part_size) {
    switch (inv_.start_kind) {
      case BytecodeWindowFrameBoundKind::UnboundedPreceding:
        return 0U;
      case BytecodeWindowFrameBoundKind::Preceding:
      case BytecodeWindowFrameBoundKind::Following: {
        const bool is_following = inv_.start_kind == BytecodeWindowFrameBoundKind::Following;
        const SqlValue& start_offset = VerifiedOpen(off_.start_range);
        while (range_start_ptr_ < part_size &&
               !RangeSatisfiesStart(RangeCheckArgs{
                   .candidate = part_.RowAt(range_start_ptr_)[ord_key.field_index],
                   .current = cur_val,
                   .offset = start_offset,
                   .is_following = is_following,
                   .collation = ord_coll,
                   .order = ord_key.order,
                   .null_placement = ord_key.null_placement,
               })) {
          ++range_start_ptr_;
        }
        return range_start_ptr_;
      }
      case BytecodeWindowFrameBoundKind::CurrentRow:
        return part_.peer_starts[g];
      case BytecodeWindowFrameBoundKind::UnboundedFollowing:
        return part_size;
    }
    return 0U;
  }

  [[nodiscard]] std::size_t ComputeRangeEnd(std::size_t g, const SqlValue& cur_val,
                                            const WindowColumnKeyDescriptor& ord_key,
                                            const Collation& ord_coll, std::size_t part_size) {
    switch (inv_.end_kind) {
      case BytecodeWindowFrameBoundKind::UnboundedPreceding:
        return 0U;
      case BytecodeWindowFrameBoundKind::Preceding:
      case BytecodeWindowFrameBoundKind::Following: {
        const bool is_following = inv_.end_kind == BytecodeWindowFrameBoundKind::Following;
        const SqlValue& end_offset = VerifiedOpen(off_.end_range);
        while (range_end_ptr_ < part_size &&
               RangeSatisfiesEnd(RangeCheckArgs{
                   .candidate = part_.RowAt(range_end_ptr_)[ord_key.field_index],
                   .current = cur_val,
                   .offset = end_offset,
                   .is_following = is_following,
                   .collation = ord_coll,
                   .order = ord_key.order,
                   .null_placement = ord_key.null_placement,
               })) {
          ++range_end_ptr_;
        }
        return range_end_ptr_;
      }
      case BytecodeWindowFrameBoundKind::CurrentRow:
        return part_.peer_ends[g];
      case BytecodeWindowFrameBoundKind::UnboundedFollowing:
        return part_size;
    }
    return part_size;
  }

  const WindowPartitionView& part_;
  const WindowInvocationDescriptor& inv_;
  const RuntimeWindowInvocation& inv_rt_;
  const EvaluatedFrameOffsets& off_;
  std::size_t range_start_ptr_ = 0U;
  std::size_t range_end_ptr_ = 0U;
};

[[nodiscard]] Result<bool> TryEvaluateRankingOrNavigation(const WindowPartitionView& part,
                                                          const WindowInvocationDescriptor& inv) {
  const std::size_t part_size = part.part_size;
  switch (inv.kind) {
    case BytecodeWindowFunctionKind::RowNumber:
      for (std::size_t r = 0U; r < part_size; ++r) {
        part.SetResult(r, SqlValue::Integer(static_cast<std::int64_t>(r) + 1));
      }
      return true;
    case BytecodeWindowFunctionKind::Rank:
      for (std::size_t r = 0U; r < part_size; ++r) {
        part.SetResult(
            r, SqlValue::Integer(static_cast<std::int64_t>(part.peer_starts[part.row_to_peer[r]]) +
                                 1));
      }
      return true;
    case BytecodeWindowFunctionKind::DenseRank:
      for (std::size_t r = 0U; r < part_size; ++r) {
        part.SetResult(r, SqlValue::Integer(static_cast<std::int64_t>(part.row_to_peer[r]) + 1));
      }
      return true;
    case BytecodeWindowFunctionKind::PercentRank:
      for (std::size_t r = 0U; r < part_size; ++r) {
        const double pr = part_size <= 1U
                              ? 0.0
                              : static_cast<double>(part.peer_starts[part.row_to_peer[r]]) /
                                    static_cast<double>(part_size - 1U);
        part.SetResult(r, SqlValue::Real(pr));
      }
      return true;
    case BytecodeWindowFunctionKind::CumeDist:
      for (std::size_t r = 0U; r < part_size; ++r) {
        const double cd = static_cast<double>(part.peer_ends[part.row_to_peer[r]]) /
                          static_cast<double>(part_size);
        part.SetResult(r, SqlValue::Real(cd));
      }
      return true;
    case BytecodeWindowFunctionKind::Ntile: {
      const std::int64_t n_param = NtileParameterToInt64(part.RowAt(0U)[inv.argument_fields[0]]);
      if (n_param <= 0) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "argument of ntile must be a positive integer"));
      }
      const auto total = static_cast<std::int64_t>(part_size);
      const std::int64_t bucket_size = total / n_param;
      for (std::size_t r = 0U; r < part_size; ++r) {
        const auto i_row = static_cast<std::int64_t>(r);
        if (bucket_size == 0) {
          part.SetResult(r, SqlValue::Integer(i_row + 1));
        } else {
          const std::int64_t n_large = total - (n_param * bucket_size);
          const std::int64_t i_small = n_large * (bucket_size + 1);
          const std::int64_t bucket = i_row < i_small
                                          ? (1 + (i_row / (bucket_size + 1)))
                                          : (1 + n_large + ((i_row - i_small) / bucket_size));
          part.SetResult(r, SqlValue::Integer(bucket));
        }
      }
      return true;
    }
    case BytecodeWindowFunctionKind::Lag:
    case BytecodeWindowFunctionKind::Lead: {
      const bool is_lead = inv.kind == BytecodeWindowFunctionKind::Lead;
      const std::uint32_t val_col = inv.argument_fields[0];
      for (std::size_t r = 0U; r < part_size; ++r) {
        SqlValue def_val = inv.argument_fields.size() >= 3U
                               ? part.RowAt(r)[inv.argument_fields[2]].Clone()
                               : SqlValue{};
        const auto cur_rowid = static_cast<std::int64_t>(r) + 1;
        std::optional<std::int64_t> target_rowid;
        if (inv.argument_fields.size() < 2U) {
          target_rowid = is_lead ? (cur_rowid + 1) : (cur_rowid - 1);
        } else {
          const SqlValue& off_val = part.RowAt(r)[inv.argument_fields[1]];
          const SqlValue sum = SqliteAddOrSubtract(SqlValue::Integer(cur_rowid), off_val, !is_lead);
          target_rowid = LosslessRowId(sum);
        }
        if (target_rowid.has_value() && *target_rowid >= 1 &&
            std::cmp_less_equal(*target_rowid, part_size)) {
          part.SetResult(r,
                         part.RowAt(static_cast<std::size_t>(*target_rowid - 1))[val_col].Clone());
        } else {
          part.SetResult(r, std::move(def_val));
        }
      }
      return true;
    }
    default:
      return false;
  }
}

[[nodiscard]] Status EvaluateWholePartitionAggregate(const WindowPartitionView& part,
                                                     const WindowInvocationDescriptor& inv,
                                                     const RuntimeWindowInvocation& inv_rt,
                                                     WindowInterruptChecker& interrupt) {
  AggregateState state = inv_rt.aggregate_function->CreateState();
  const AggregateCleanupGuard cleanup_guard{.fn = inv_rt.aggregate_function, .st = &state};
  const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                         ByteCount{part.max_value_bytes});
  std::vector<SqlValue> args(inv.argument_fields.size());
  for (std::size_t i = 0U; i < part.part_size; ++i) {
    if (auto ok = interrupt.Tick(); !ok.has_value()) {
      return ok;
    }
    if (!part.PassesFilter(i, inv.filter_field)) {
      continue;
    }
    CopyRowArgs(part, i, inv.argument_fields, args);
    if (auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, args);
        !stepped.has_value()) {
      return std::unexpected(std::move(stepped.error()));
    }
  }
  auto final_val = inv_rt.aggregate_function->Finalize(state);
  if (!final_val.has_value()) {
    return std::unexpected(std::move(final_val.error()));
  }
  for (std::size_t r = 0U; r < part.part_size; ++r) {
    part.SetResult(r, r + 1U == part.part_size ? std::move(*final_val) : final_val->Clone());
  }
  return {};
}

[[nodiscard]] Result<bool> TryEvaluateUnboundedPrecedingBuiltin(
    const WindowPartitionView& part, const WindowInvocationDescriptor& inv,
    const RuntimeWindowInvocation& inv_rt, WindowFrameCursor& cursor,
    WindowInterruptChecker& interrupt) {
  const BuiltinAggregateKind bkind = inv_rt.aggregate_function->builtin_kind();
  if (inv.filter_field.has_value() || inv.argument_fields.size() > 1U ||
      (bkind != BuiltinAggregateKind::Sum && bkind != BuiltinAggregateKind::Total &&
       bkind != BuiltinAggregateKind::Average && bkind != BuiltinAggregateKind::Count)) {
    return false;
  }
  const bool has_arg = inv.argument_fields.size() == 1U;
  const std::uint32_t arg_col = has_arg ? inv.argument_fields[0] : 0U;
  if (has_arg && bkind != BuiltinAggregateKind::Count) {
    for (std::size_t i = 0U; i < part.part_size; ++i) {
      const SqlValueType t = part.RowAt(i)[arg_col].type();
      if (t != SqlValueType::Integer && t != SqlValueType::Real && t != SqlValueType::Null) {
        return false;
      }
    }
  }

  std::int64_t int_acc = 0;
  KbnAccumulator kbn{};
  std::size_t non_null_count = 0U;
  bool approximate = false;
  bool overflow = false;
  std::size_t stepped_until = 0U;
  for (std::size_t r = 0U; r < part.part_size; ++r) {
    if (auto ok = interrupt.Tick(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    const WindowFrameBounds bounds = cursor.NextBounds(r);
    while (stepped_until < bounds.end) {
      if (bkind == BuiltinAggregateKind::Count) {
        if (!has_arg || part.RowAt(stepped_until)[arg_col].type() != SqlValueType::Null) {
          ++int_acc;
        }
      } else {
        const SqlValue& v = part.RowAt(stepped_until)[arg_col];
        const SqlValueType t = v.type();
        if (t == SqlValueType::Integer) {
          const std::int64_t iv = SqlValueAccess::Integer(v);
          ++non_null_count;
          if (!approximate) {
            if ((iv > 0 && int_acc > std::numeric_limits<std::int64_t>::max() - iv) ||
                (iv < 0 && int_acc < std::numeric_limits<std::int64_t>::min() - iv)) {
              overflow = true;
              kbn.InitFromInt64(int_acc);
              approximate = true;
              kbn.StepInt64(iv);
            } else {
              int_acc += iv;
            }
          } else {
            kbn.StepInt64(iv);
          }
        } else if (t == SqlValueType::Real) {
          const double rv = SqlValueAccess::Real(v);
          ++non_null_count;
          if (!approximate) {
            kbn.InitFromInt64(int_acc);
            approximate = true;
          } else {
            overflow = false;
          }
          kbn.StepDouble(rv);
        }
      }
      ++stepped_until;
    }
    if (bkind == BuiltinAggregateKind::Count) {
      part.SetResult(r, SqlValue::Integer(int_acc));
    } else if (bkind == BuiltinAggregateKind::Sum) {
      if (overflow) {
        return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
      }
      if (non_null_count == 0U) {
        part.SetResult(r, SqlValue{});
      } else if (approximate) {
        part.SetResult(r, SqlValue::Real(kbn.Total()));
      } else {
        part.SetResult(r, SqlValue::Integer(int_acc));
      }
    } else if (bkind == BuiltinAggregateKind::Total) {
      part.SetResult(r, SqlValue::Real(approximate ? kbn.Total() : static_cast<double>(int_acc)));
    } else {
      if (non_null_count == 0U) {
        part.SetResult(r, SqlValue{});
      } else {
        const double total = approximate ? kbn.Total() : static_cast<double>(int_acc);
        part.SetResult(r, SqlValue::Real(total / static_cast<double>(non_null_count)));
      }
    }
  }
  return true;
}

[[nodiscard]] Status EvaluateUnboundedPrecedingAggregate(const WindowPartitionView& part,
                                                         const WindowInvocationDescriptor& inv,
                                                         const RuntimeWindowInvocation& inv_rt,
                                                         WindowFrameCursor& cursor,
                                                         WindowInterruptChecker& interrupt) {
  auto fast = TryEvaluateUnboundedPrecedingBuiltin(part, inv, inv_rt, cursor, interrupt);
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast) {
    return {};
  }
  AggregateState state = inv_rt.aggregate_function->CreateState();
  const AggregateCleanupGuard cleanup_guard{.fn = inv_rt.aggregate_function, .st = &state};
  const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                         ByteCount{part.max_value_bytes});
  std::vector<SqlValue> args(inv.argument_fields.size());
  std::size_t stepped_until = 0U;
  for (std::size_t r = 0U; r < part.part_size; ++r) {
    if (auto ok = interrupt.Tick(); !ok.has_value()) {
      return ok;
    }
    const WindowFrameBounds bounds = cursor.NextBounds(r);
    while (stepped_until < bounds.end) {
      if (part.PassesFilter(stepped_until, inv.filter_field)) {
        CopyRowArgs(part, stepped_until, inv.argument_fields, args);
        if (auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, args);
            !stepped.has_value()) {
          return std::unexpected(std::move(stepped.error()));
        }
      }
      ++stepped_until;
    }
    auto val = inv_rt.aggregate_function->CurrentValue(state);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    part.SetResult(r, std::move(*val));
  }
  return {};
}

[[nodiscard]] Status EvaluateSlidingBuiltinAggregate(const WindowPartitionView& part,
                                                     const WindowInvocationDescriptor& inv,
                                                     const RuntimeWindowInvocation& inv_rt,
                                                     WindowFrameCursor& cursor,
                                                     WindowInterruptChecker& interrupt) {
  const BuiltinAggregateKind bkind = inv_rt.aggregate_function->builtin_kind();
  const bool has_arg = inv.argument_fields.size() == 1U;
  const std::uint32_t arg_col = has_arg ? inv.argument_fields[0] : 0U;
  ExactSigned128 int_sum{};
  ExactSigned128 pos_sum{};
  ExactSigned128 neg_sum{};
  std::size_t non_null_count = 0U;
  std::size_t non_int_count = 0U;
  std::size_t win_start = 0U;
  std::size_t win_end = 0U;
  std::vector<SqlValue> fallback_args(inv.argument_fields.size());
  const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                         ByteCount{part.max_value_bytes});

  const auto adjust_row = [&]<bool Add>(std::size_t idx) noexcept {
    if (!part.PassesFilter(idx, inv.filter_field)) {
      return;
    }
    if (bkind == BuiltinAggregateKind::Count) {
      if (!has_arg || part.RowAt(idx)[arg_col].type() != SqlValueType::Null) {
        if constexpr (Add) {
          ++non_null_count;
        } else {
          --non_null_count;
        }
      }
      return;
    }
    const SqlValue& v = part.RowAt(idx)[arg_col];
    const SqlValueType t = v.type();
    if (t == SqlValueType::Integer) {
      const std::int64_t iv = SqlValueAccess::Integer(v);
      if constexpr (Add) {
        ++non_null_count;
        int_sum.Add(iv);
        if (iv > 0) {
          pos_sum.Add(iv);
        } else if (iv < 0) {
          neg_sum.Add(iv);
        }
      } else {
        --non_null_count;
        int_sum.Sub(iv);
        if (iv > 0) {
          pos_sum.Sub(iv);
        } else if (iv < 0) {
          neg_sum.Sub(iv);
        }
      }
    } else if (t != SqlValueType::Null) {
      if constexpr (Add) {
        ++non_null_count;
        ++non_int_count;
      } else {
        --non_null_count;
        --non_int_count;
      }
    }
  };

  for (std::size_t r = 0U; r < part.part_size; ++r) {
    if (auto ok = interrupt.Tick(); !ok.has_value()) {
      return ok;
    }
    const WindowFrameBounds bounds = cursor.NextBounds(r);
    if (bounds.start >= win_end || bounds.start < win_start || bounds.end < win_end) {
      int_sum = {};
      pos_sum = {};
      neg_sum = {};
      non_null_count = 0U;
      non_int_count = 0U;
      win_start = bounds.start;
      win_end = bounds.start;
    }
    while (win_end < bounds.end) {
      adjust_row.template operator()<true>(win_end);
      ++win_end;
    }
    while (win_start < bounds.start) {
      adjust_row.template operator()<false>(win_start);
      ++win_start;
    }
    if (bkind == BuiltinAggregateKind::Count) {
      part.SetResult(r, SqlValue::Integer(static_cast<std::int64_t>(non_null_count)));
      continue;
    }
    if (non_null_count == 0U) {
      part.SetResult(r, bkind == BuiltinAggregateKind::Total ? SqlValue::Real(0.0) : SqlValue{});
      continue;
    }
    std::int64_t exact_sum = 0;
    std::int64_t exact_pos = 0;
    std::int64_t exact_neg = 0;
    if (non_int_count == 0U && int_sum.FitsInt64(exact_sum) && pos_sum.FitsInt64(exact_pos) &&
        neg_sum.FitsInt64(exact_neg)) {
      if (bkind == BuiltinAggregateKind::Sum) {
        part.SetResult(r, SqlValue::Integer(exact_sum));
      } else if (bkind == BuiltinAggregateKind::Total) {
        part.SetResult(r, SqlValue::Real(static_cast<double>(exact_sum)));
      } else {
        part.SetResult(r, SqlValue::Real(static_cast<double>(exact_sum) /
                                         static_cast<double>(non_null_count)));
      }
      continue;
    }
    // Exact forward fallback for floating-point/text/overflow frames.
    AggregateState state = inv_rt.aggregate_function->CreateState();
    const AggregateCleanupGuard cleanup_guard{.fn = inv_rt.aggregate_function, .st = &state};
    for (std::size_t i = bounds.start; i < bounds.end; ++i) {
      if (auto ok = interrupt.Tick(); !ok.has_value()) {
        return ok;
      }
      if (!part.PassesFilter(i, inv.filter_field)) {
        continue;
      }
      CopyRowArgs(part, i, inv.argument_fields, fallback_args);
      if (auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, fallback_args);
          !stepped.has_value()) {
        return std::unexpected(std::move(stepped.error()));
      }
    }
    auto final_val = inv_rt.aggregate_function->Finalize(state);
    if (!final_val.has_value()) {
      return std::unexpected(std::move(final_val.error()));
    }
    part.SetResult(r, std::move(*final_val));
  }
  return {};
}

[[nodiscard]] Status EvaluateSlidingInverseAggregate(const WindowPartitionView& part,
                                                     const WindowInvocationDescriptor& inv,
                                                     const RuntimeWindowInvocation& inv_rt,
                                                     WindowFrameCursor& cursor,
                                                     WindowInterruptChecker& interrupt) {
  AggregateState state = inv_rt.aggregate_function->CreateState();
  const AggregateCleanupGuard cleanup_guard{.fn = inv_rt.aggregate_function, .st = &state};
  const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                         ByteCount{part.max_value_bytes});
  std::vector<SqlValue> args(inv.argument_fields.size());
  std::size_t win_start = 0U;
  std::size_t win_end = 0U;

  const auto inverse_until = [&](std::size_t target) -> Status {
    while (win_start < target) {
      if (part.PassesFilter(win_start, inv.filter_field)) {
        CopyRowArgs(part, win_start, inv.argument_fields, args);
        if (auto inv_st = inv_rt.aggregate_function->Inverse(state, agg_ctx, args);
            !inv_st.has_value()) {
          return std::unexpected(std::move(inv_st.error()));
        }
      }
      ++win_start;
    }
    return {};
  };

  for (std::size_t r = 0U; r < part.part_size; ++r) {
    if (auto ok = interrupt.Tick(); !ok.has_value()) {
      return ok;
    }
    const WindowFrameBounds bounds = cursor.NextBounds(r);
    if (bounds.start >= win_end) {
      if (auto inv_st = inverse_until(win_end); !inv_st.has_value()) {
        return inv_st;
      }
      win_start = bounds.start;
      win_end = bounds.start;
    }
    while (win_end < bounds.end) {
      if (part.PassesFilter(win_end, inv.filter_field)) {
        CopyRowArgs(part, win_end, inv.argument_fields, args);
        if (auto step_st = inv_rt.aggregate_function->Step(state, agg_ctx, args);
            !step_st.has_value()) {
          return std::unexpected(std::move(step_st.error()));
        }
      }
      ++win_end;
    }
    if (auto inv_st = inverse_until(bounds.start); !inv_st.has_value()) {
      return inv_st;
    }
    auto val = inv_rt.aggregate_function->CurrentValue(state);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    part.SetResult(r, std::move(*val));
  }
  return {};
}

[[nodiscard]] Status EvaluateGeneralFrameWindow(const WindowPartitionView& part,
                                                const WindowInvocationDescriptor& inv,
                                                const RuntimeWindowInvocation& inv_rt,
                                                WindowFrameCursor& cursor,
                                                WindowInterruptChecker& interrupt) {
  std::vector<SqlValue> args(inv.argument_fields.size());
  for (std::size_t r = 0U; r < part.part_size; ++r) {
    if (auto ok = interrupt.Tick(); !ok.has_value()) {
      return ok;
    }
    const WindowFrameBounds bounds = cursor.NextBounds(r);

    if (inv.kind == BytecodeWindowFunctionKind::FirstValue) {
      SqlValue out;
      for (std::size_t i = bounds.start; i < bounds.end; ++i) {
        if (auto ok = interrupt.Tick(); !ok.has_value()) {
          return ok;
        }
        if (!part.IsExcluded(i, r, inv.exclude)) {
          out = part.RowAt(i)[inv.argument_fields[0]].Clone();
          break;
        }
      }
      part.SetResult(r, std::move(out));
      continue;
    }
    if (inv.kind == BytecodeWindowFunctionKind::LastValue) {
      SqlValue out;
      for (std::size_t i = bounds.end; i > bounds.start; --i) {
        if (auto ok = interrupt.Tick(); !ok.has_value()) {
          return ok;
        }
        if (!part.IsExcluded(i - 1U, r, inv.exclude)) {
          out = part.RowAt(i - 1U)[inv.argument_fields[0]].Clone();
          break;
        }
      }
      part.SetResult(r, std::move(out));
      continue;
    }
    if (inv.kind == BytecodeWindowFunctionKind::NthValue) {
      const SqlValue& n_arg = part.RowAt(r)[inv.argument_fields[1]];
      if (inv.exclude == BytecodeWindowFrameExclude::NoOthers) {
        auto n_res = ParsePositiveNthValue(n_arg);
        if (!n_res.has_value()) {
          return std::unexpected(std::move(n_res.error()));
        }
        const auto n = static_cast<std::uint64_t>(*n_res);
        if (n <= bounds.end - bounds.start) {
          part.SetResult(
              r, part.RowAt(bounds.start + static_cast<std::size_t>(n - 1U))[inv.argument_fields[0]]
                     .Clone());
        } else {
          part.SetResult(r, SqlValue{});
        }
      } else {
        SqlValue out;
        std::int64_t seen = 0;
        std::optional<std::int64_t> parsed_n;
        for (std::size_t i = bounds.start; i < bounds.end; ++i) {
          if (auto ok = interrupt.Tick(); !ok.has_value()) {
            return ok;
          }
          if (part.IsExcluded(i, r, inv.exclude)) {
            continue;
          }
          if (!parsed_n.has_value()) {
            auto n_res = ParsePositiveNthValue(n_arg);
            if (!n_res.has_value()) {
              return std::unexpected(std::move(n_res.error()));
            }
            parsed_n = *n_res;
          }
          ++seen;
          if (seen == *parsed_n) {
            out = part.RowAt(i)[inv.argument_fields[0]].Clone();
            break;
          }
        }
        part.SetResult(r, std::move(out));
      }
      continue;
    }

    // General aggregate frame evaluation.
    AggregateState state = inv_rt.aggregate_function->CreateState();
    const AggregateCleanupGuard cleanup_guard{.fn = inv_rt.aggregate_function, .st = &state};
    const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                           ByteCount{part.max_value_bytes});
    for (std::size_t i = bounds.start; i < bounds.end; ++i) {
      if (auto ok = interrupt.Tick(); !ok.has_value()) {
        return ok;
      }
      if (part.IsExcluded(i, r, inv.exclude) || !part.PassesFilter(i, inv.filter_field)) {
        continue;
      }
      CopyRowArgs(part, i, inv.argument_fields, args);
      if (auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, args);
          !stepped.has_value()) {
        return std::unexpected(std::move(stepped.error()));
      }
    }
    auto final_val = inv_rt.aggregate_function->Finalize(state);
    if (!final_val.has_value()) {
      return std::unexpected(std::move(final_val.error()));
    }
    part.SetResult(r, std::move(*final_val));
  }
  return {};
}

}  // namespace

Status EvaluateWindowInvocationOnPartition(const WindowPartitionView& part,
                                           const WindowInvocationDescriptor& inv,
                                           const RuntimeWindowInvocation& inv_rt,
                                           const EvaluatedFrameOffsets& off,
                                           WindowInterruptChecker& interrupt) {
  auto handled = TryEvaluateRankingOrNavigation(part, inv);
  if (!handled.has_value()) {
    return std::unexpected(std::move(handled.error()));
  }
  if (*handled) {
    return {};
  }

  // Whole-partition aggregate fast path with EXCLUDE NO OTHERS.
  if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
      inv.start_kind == BytecodeWindowFrameBoundKind::UnboundedPreceding &&
      inv.end_kind == BytecodeWindowFrameBoundKind::UnboundedFollowing &&
      inv.exclude == BytecodeWindowFrameExclude::NoOthers &&
      !inv_rt.aggregate_function->has_inverse()) {
    return EvaluateWholePartitionAggregate(part, inv, inv_rt, interrupt);
  }

  WindowFrameCursor cursor(part, inv, inv_rt, off);

  // UNBOUNDED PRECEDING aggregate with EXCLUDE NO OTHERS (O(M) incremental).
  if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
      inv.start_kind == BytecodeWindowFrameBoundKind::UnboundedPreceding &&
      inv.exclude == BytecodeWindowFrameExclude::NoOthers) {
    return EvaluateUnboundedPrecedingAggregate(part, inv, inv_rt, cursor, interrupt);
  }

  // Sliding-window incremental path for built-in COUNT/SUM/TOTAL/AVG.
  if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
      inv.exclude == BytecodeWindowFrameExclude::NoOthers && inv.argument_fields.size() <= 1U) {
    const BuiltinAggregateKind bkind = inv_rt.aggregate_function->builtin_kind();
    if (bkind == BuiltinAggregateKind::Count ||
        (inv.argument_fields.size() == 1U &&
         (bkind == BuiltinAggregateKind::Sum || bkind == BuiltinAggregateKind::Total ||
          bkind == BuiltinAggregateKind::Average))) {
      return EvaluateSlidingBuiltinAggregate(part, inv, inv_rt, cursor, interrupt);
    }
  }

  // Sliding-window incremental path for custom window functions with xInverse.
  if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
      inv.exclude == BytecodeWindowFrameExclude::NoOthers &&
      inv_rt.aggregate_function->has_inverse()) {
    return EvaluateSlidingInverseAggregate(part, inv, inv_rt, cursor, interrupt);
  }

  return EvaluateGeneralFrameWindow(part, inv, inv_rt, cursor, interrupt);
}

}  // namespace modern_sqlite::vm_detail
