#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::DispatchResult;
using vm_detail::LosslessRowId;
using vm_detail::NumericAsDouble;
using vm_detail::RuntimeWindow;
using vm_detail::RuntimeWindowInvocation;
using vm_detail::TruthValue;
using vm_detail::VmError;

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

[[nodiscard]] int CompareOrderedValue(const SqlValue& left, const SqlValue& right,
                                      const Collation& collation, BytecodeSortOrder order,
                                      BytecodeNullPlacement null_placement) noexcept {
  const bool left_null = left.type() == SqlValueType::Null;
  const bool right_null = right.type() == SqlValueType::Null;
  if (left_null && right_null) {
    return 0;
  }
  if (left_null) {
    return null_placement == BytecodeNullPlacement::First ? -1 : 1;
  }
  if (right_null) {
    return null_placement == BytecodeNullPlacement::First ? 1 : -1;
  }
  const std::weak_ordering cmp = CompareSqlValues(left, right, collation);
  int raw = cmp == std::weak_ordering::less ? -1 : (cmp == std::weak_ordering::greater ? 1 : 0);
  if (order == BytecodeSortOrder::Descending) {
    raw = -raw;
  }
  return raw;
}

[[nodiscard]] Result<SqlValue> DecodeRecordFieldValue(const RecordFieldView& field,
                                                      std::size_t max_bytes) {
  switch (field.type()) {
    case SqlValueType::Null:
      return SqlValue{};
    case SqlValueType::Integer:
      return SqlValue::Integer(vm_detail::VerifiedOpen(field.integer_value()));
    case SqlValueType::Real:
      return SqlValue::Real(vm_detail::VerifiedOpen(field.real_value()));
    case SqlValueType::Text: {
      const Utf8View text = vm_detail::VerifiedOpen(field.text_value());
      if (text.size_bytes() > max_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "record text field exceeds the VM value limit"));
      }
      return SqlValue::Text(std::string{text.bytes()});
    }
    case SqlValueType::Blob: {
      const ByteView blob = vm_detail::VerifiedOpen(field.blob_value());
      if (blob.size_bytes() > max_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "record blob field exceeds the VM value limit"));
      }
      return SqlValue::Blob(ByteBuffer::CopyOf(blob));
    }
  }
  assert(false && "RecordFieldView guarantees valid SqlValueType");
  std::unreachable();
}

[[nodiscard]] Result<std::int64_t> ValidateIntegerFrameOffset(const SqlValue& value,
                                                              bool is_start) {
  const auto integer = LosslessRowId(value);
  if (!integer.has_value() || *integer < 0) {
    return std::unexpected(VmError(
        ErrorCode::Generic, is_start ? "frame starting offset must be a non-negative integer"
                                     : "frame ending offset must be a non-negative integer"));
  }
  return *integer;
}

[[nodiscard]] Result<SqlValue> ValidateRangeFrameOffset(const SqlValue& value, bool is_start) {
  const auto fail = [is_start]() -> Result<SqlValue> {
    return std::unexpected(VmError(ErrorCode::Generic,
                                   is_start ? "frame starting offset must be a non-negative number"
                                            : "frame ending offset must be a non-negative number"));
  };
  if (value.type() == SqlValueType::Integer) {
    if (value.integer_value().value_or(-1) < 0) {
      return fail();
    }
    return value.Clone();
  }
  if (value.type() == SqlValueType::Real) {
    const double d = value.real_value().value_or(-1.0);
    if (std::isnan(d) || d < 0.0) {
      return fail();
    }
    return value.Clone();
  }
  if (value.type() == SqlValueType::Text) {
    SqlValue converted = ApplyAffinity(value.Clone(), TypeAffinity::Numeric);
    if (converted.type() == SqlValueType::Integer && converted.integer_value().value_or(-1) >= 0) {
      return converted;
    }
    if (converted.type() == SqlValueType::Real) {
      const double d = converted.real_value().value_or(-1.0);
      if (!std::isnan(d) && d >= 0.0) {
        return converted;
      }
    }
  }
  return fail();
}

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

[[nodiscard]] bool RangeSatisfiesStart(const SqlValue& candidate, const SqlValue& current,
                                       const SqlValue& offset, bool start_is_following,
                                       const Collation& collation, BytecodeSortOrder order,
                                       BytecodeNullPlacement null_placement) {
  const bool cand_null = candidate.type() == SqlValueType::Null;
  const bool cur_null = current.type() == SqlValueType::Null;
  if (cand_null || cur_null) {
    if (cand_null && cur_null) {
      return true;
    }
    const bool nulls_first = null_placement == BytecodeNullPlacement::First;
    return cand_null ? !nulls_first : nulls_first;
  }
  const bool is_desc = order == BytecodeSortOrder::Descending;
  const BytecodeNullPlacement post_shift_null =
      is_desc ? BytecodeNullPlacement::Last : BytecodeNullPlacement::First;
  if (start_is_following) {
    // candidate >= current + offset (in sort order)
    const SqlValue shifted = RangeShiftForward(current, offset, is_desc);
    return CompareOrderedValue(shifted, candidate, collation, order, post_shift_null) <= 0;
  }
  // start is PRECEDING: candidate + offset >= current (in sort order)
  if ((candidate.type() == SqlValueType::Integer || candidate.type() == SqlValueType::Real) &&
      CompareOrderedValue(candidate, current, collation, order, post_shift_null) >= 0) {
    return true;
  }
  const SqlValue shifted = RangeShiftForward(candidate, offset, is_desc);
  return CompareOrderedValue(shifted, current, collation, order, post_shift_null) >= 0;
}

[[nodiscard]] bool RangeSatisfiesEnd(const SqlValue& candidate, const SqlValue& current,
                                     const SqlValue& offset, bool end_is_following,
                                     const Collation& collation, BytecodeSortOrder order,
                                     BytecodeNullPlacement null_placement) {
  const bool cand_null = candidate.type() == SqlValueType::Null;
  const bool cur_null = current.type() == SqlValueType::Null;
  if (cand_null || cur_null) {
    if (cand_null && cur_null) {
      return true;
    }
    const bool nulls_first = null_placement == BytecodeNullPlacement::First;
    return cand_null ? nulls_first : !nulls_first;
  }
  const bool is_desc = order == BytecodeSortOrder::Descending;
  const BytecodeNullPlacement post_shift_null =
      is_desc ? BytecodeNullPlacement::Last : BytecodeNullPlacement::First;
  if (end_is_following) {
    // candidate <= current + offset (in sort order), i.e. current + offset >= candidate
    if ((current.type() == SqlValueType::Integer || current.type() == SqlValueType::Real) &&
        CompareOrderedValue(current, candidate, collation, order, post_shift_null) >= 0) {
      return true;
    }
    const SqlValue shifted = RangeShiftForward(current, offset, is_desc);
    return CompareOrderedValue(shifted, candidate, collation, order, post_shift_null) >= 0;
  }
  // end is PRECEDING: candidate + offset <= current (in sort order)
  const SqlValue shifted = RangeShiftForward(candidate, offset, is_desc);
  return CompareOrderedValue(shifted, current, collation, order, post_shift_null) <= 0;
}

[[nodiscard]] Result<std::int64_t> ParsePositiveNthValue(const SqlValue& value) {
  const auto n = LosslessRowId(value);
  if (!n.has_value() || *n <= 0) {
    return std::unexpected(
        VmError(ErrorCode::Generic, "second argument to nth_value must be a positive integer"));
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

[[nodiscard]] bool RowKeysMatch(const std::vector<WindowColumnKeyDescriptor>& left,
                                const std::vector<WindowColumnKeyDescriptor>& right) noexcept {
  return left == right;
}

struct EvaluatedFrameOffsets {
  std::optional<std::int64_t> start_int{};
  std::optional<std::int64_t> end_int{};
  std::optional<SqlValue> start_range{};
  std::optional<SqlValue> end_range{};
};

struct WindowTextIntKey {
  std::string_view p;
  std::int64_t o;
  std::size_t idx;
};

struct WindowIntIntKey {
  std::uint64_t p;
  std::uint64_t o;
  std::size_t idx;
};

struct WindowIntKey {
  std::uint64_t o;
  std::size_t idx;
};

[[nodiscard]] inline std::uint64_t EncodeSignedOrderKey(std::int64_t value, bool desc) noexcept {
  const std::uint64_t ordered = static_cast<std::uint64_t>(value) ^ (std::uint64_t{1U} << 63U);
  return desc ? ~ordered : ordered;
}

template <typename Key, typename Extract>
void RadixSortWindowKeys(std::vector<Key>& keys, std::vector<Key>& tmp, std::uint64_t active_bits,
                         Extract&& extract) noexcept {
  for (std::uint32_t shift = 0U; shift < 64U; shift += 8U) {
    if (((active_bits >> shift) & 0xFFU) == 0U) {
      continue;
    }
    std::array<std::size_t, 256U> counts{};
    for (const Key& item : keys) {
      ++counts[(extract(item) >> shift) & 0xFFU];
    }
    std::size_t running = 0U;
    for (std::size_t& bucket : counts) {
      const std::size_t c = bucket;
      bucket = running;
      running += c;
    }
    for (const Key& item : keys) {
      tmp[counts[(extract(item) >> shift) & 0xFFU]++] = item;
    }
    keys.swap(tmp);
  }
}

void SortWindowTextIntKeys(std::vector<WindowTextIntKey>& keys, bool p_desc, bool o_desc) {
  std::ranges::sort(
      keys, [p_desc, o_desc](const WindowTextIntKey& a, const WindowTextIntKey& b) noexcept {
        if (a.p != b.p) {
          return p_desc ? (a.p > b.p) : (a.p < b.p);
        }
        if (a.o != b.o) {
          return o_desc ? (a.o > b.o) : (a.o < b.o);
        }
        return a.idx < b.idx;
      });
}

void SortWindowIntIntKeys(std::vector<WindowIntIntKey>& keys) {
  if (keys.size() < 256U) {
    std::ranges::sort(keys, [](const WindowIntIntKey& a, const WindowIntIntKey& b) noexcept {
      if (a.p != b.p) {
        return a.p < b.p;
      }
      if (a.o != b.o) {
        return a.o < b.o;
      }
      return a.idx < b.idx;
    });
    return;
  }
  const std::uint64_t p0 = keys[0].p;
  const std::uint64_t o0 = keys[0].o;
  std::uint64_t p_diff = 0U;
  std::uint64_t o_diff = 0U;
  for (const WindowIntIntKey& k : keys) {
    p_diff |= (k.p ^ p0);
    o_diff |= (k.o ^ o0);
  }
  if ((p_diff | o_diff) == 0U) {
    return;
  }
  std::vector<WindowIntIntKey> tmp(keys.size());
  RadixSortWindowKeys(keys, tmp, o_diff, [](const WindowIntIntKey& k) noexcept { return k.o; });
  RadixSortWindowKeys(keys, tmp, p_diff, [](const WindowIntIntKey& k) noexcept { return k.p; });
}

void SortWindowIntKeys(std::vector<WindowIntKey>& keys) {
  if (keys.size() < 256U) {
    std::ranges::sort(keys, [](const WindowIntKey& a, const WindowIntKey& b) noexcept {
      if (a.o != b.o) {
        return a.o < b.o;
      }
      return a.idx < b.idx;
    });
    return;
  }
  const std::uint64_t o0 = keys[0].o;
  std::uint64_t o_diff = 0U;
  for (const WindowIntKey& k : keys) {
    o_diff |= (k.o ^ o0);
  }
  if (o_diff == 0U) {
    return;
  }
  std::vector<WindowIntKey> tmp(keys.size());
  RadixSortWindowKeys(keys, tmp, o_diff, [](const WindowIntKey& k) noexcept { return k.o; });
}

}  // namespace

DispatchResult Vm::Impl::Execute(std::uint32_t, const EvaluateWindowInstruction& operation) {
  try {
    EphemeralRelation& input = Relation(operation.input_relation);
    EphemeralRelation& output = Relation(operation.output_relation);
    InvalidateRelationBorrower(operation.input_relation);
    InvalidateRelationBorrower(operation.output_relation);

    const WindowDescriptor& win_desc = program_->window(operation.window);
    const RuntimeWindow& runtime_win = windows_[operation.window.value()];

    // 1. Read all input rows from sealed kMaterialized input relation into flat 1D storage.
    const std::size_t input_cols = win_desc.input_field_count;
    std::vector<SqlValue> flat_rows;
    std::size_t row_count = 0U;
    if (input.TryTakeMaterializedFlatRows(flat_rows, row_count)) {
      if (operation.input_relation.value() < relation_subtypes_.size()) {
        const WindowRelationSubtypeState& in_sub =
            relation_subtypes_[operation.input_relation.value()];
        if (!in_sub.subtypes.empty()) {
          const std::size_t r_lim = std::min(row_count, in_sub.row_count);
          const std::size_t c_lim =
              std::min(input_cols, static_cast<std::size_t>(in_sub.field_count));
          for (std::size_t r = 0U; r < r_lim; ++r) {
            for (std::size_t c = 0U; c < c_lim; ++c) {
              const std::uint8_t st = in_sub.subtypes[(r * in_sub.field_count) + c];
              if (st != 0U) {
                flat_rows[(r * input_cols) + c].set_subtype(st);
              }
            }
          }
        }
      }
      ClearRelationSubtypes(operation.input_relation);
    } else {
      const std::size_t estimated_rows = input.record_count();
      if (estimated_rows > 0U && input_cols > 0U &&
          estimated_rows <= std::numeric_limits<std::size_t>::max() / input_cols) {
        flat_rows.reserve(estimated_rows * input_cols);
      }
      auto has_row = input.First();
      if (!has_row.has_value()) {
        return std::unexpected(std::move(has_row.error()));
      }
      std::size_t read_counter = 0U;
      while (*has_row) {
        if ((++read_counter & 0xffU) == 0U && interrupt_flag_ != nullptr &&
            interrupt_flag_->load(std::memory_order_acquire)) {
          return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        auto record = input.current_record();
        if (!record.has_value()) {
          return std::unexpected(std::move(record.error()));
        }
        RecordCursor cursor = record->cursor();
        // Skip hidden sequence column at field 0.
        if (!cursor.Next().has_value()) {
          return std::unexpected(
              VmError(ErrorCode::Corruption, "window input record is missing sequence field"));
        }
        for (std::size_t col = 0U; col < input_cols; ++col) {
          const std::optional<RecordFieldView> field = cursor.Next();
          if (!field.has_value()) {
            return std::unexpected(
                VmError(ErrorCode::Corruption, "window input record field count is truncated"));
          }
          auto value = DecodeRecordFieldValue(*field, limits_.maximum_value_bytes);
          if (!value.has_value()) {
            return std::unexpected(std::move(value.error()));
          }
          if (operation.input_relation.value() < relation_subtypes_.size()) {
            const WindowRelationSubtypeState& in_sub =
                relation_subtypes_[operation.input_relation.value()];
            if (!in_sub.subtypes.empty() && row_count < in_sub.row_count &&
                col < in_sub.field_count) {
              const std::uint8_t st = in_sub.subtypes[(row_count * in_sub.field_count) + col];
              if (st != 0U) {
                value->set_subtype(st);
              }
            }
          }
          flat_rows.push_back(std::move(*value));
        }
        ++row_count;
        has_row = input.Advance();
        if (!has_row.has_value()) {
          return std::unexpected(std::move(has_row.error()));
        }
      }
      // Release input relation slabs back to TemporaryMemoryAccount before writing output.
      ClearRelationSubtypes(operation.input_relation);
      input.Close();
    }

    if (row_count == 0U) {
      return std::nullopt;
    }

    const auto row_ptr = [&](std::size_t row_idx) noexcept -> const SqlValue* {
      return flat_rows.data() + (row_idx * input_cols);
    };
    const auto mut_row_ptr = [&](std::size_t row_idx) noexcept -> SqlValue* {
      return flat_rows.data() + (row_idx * input_cols);
    };

    const std::size_t inv_count = win_desc.invocations.size();

    // 2. Validate frame offset registers (matches SQLite: checked on non-empty input).
    std::vector<EvaluatedFrameOffsets> offsets(inv_count);
    for (std::size_t inv_idx = 0; inv_idx < inv_count; ++inv_idx) {
      const WindowInvocationDescriptor& inv = win_desc.invocations[inv_idx];
      if (inv.start_bound_slot.has_value()) {
        const SqlValue& reg_val =
            Register(RegisterId{operation.first_bound.value() + *inv.start_bound_slot});
        if (inv.frame_units == BytecodeWindowFrameUnits::Range) {
          auto validated = ValidateRangeFrameOffset(reg_val, true);
          if (!validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          offsets[inv_idx].start_range = std::move(*validated);
        } else {
          auto validated = ValidateIntegerFrameOffset(reg_val, true);
          if (!validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          offsets[inv_idx].start_int = *validated;
        }
      }
      if (inv.end_bound_slot.has_value()) {
        const SqlValue& reg_val =
            Register(RegisterId{operation.first_bound.value() + *inv.end_bound_slot});
        if (inv.frame_units == BytecodeWindowFrameUnits::Range) {
          auto validated = ValidateRangeFrameOffset(reg_val, false);
          if (!validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          offsets[inv_idx].end_range = std::move(*validated);
        } else {
          auto validated = ValidateIntegerFrameOffset(reg_val, false);
          if (!validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          offsets[inv_idx].end_int = *validated;
        }
      }
    }

    // 3. Group invocations by identical (partition_by, order_by) keys to sort once per group.
    struct SortGroup {
      std::size_t leader = 0;
      std::vector<std::size_t> members{};
    };
    std::vector<SortGroup> groups;
    for (std::size_t inv_idx = 0; inv_idx < inv_count; ++inv_idx) {
      const WindowInvocationDescriptor& inv = win_desc.invocations[inv_idx];
      bool placed = false;
      for (SortGroup& group : groups) {
        const WindowInvocationDescriptor& leader = win_desc.invocations[group.leader];
        if (RowKeysMatch(leader.partition_by, inv.partition_by) &&
            RowKeysMatch(leader.order_by, inv.order_by)) {
          group.members.push_back(inv_idx);
          placed = true;
          break;
        }
      }
      if (!placed) {
        groups.push_back(SortGroup{.leader = inv_idx, .members = {inv_idx}});
      }
    }

    std::vector<SqlValue> flat_results(row_count * inv_count);

    std::vector<std::size_t> output_order(row_count);
    for (std::size_t i = 0U; i < row_count; ++i) {
      output_order[i] = i;
    }
    bool output_order_set = false;

    const auto check_interrupt = [&](std::size_t& ticks) -> Status {
      if ((++ticks & 0x3ffU) == 0U) {
        if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_acquire)) {
          return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        if (CheckProgressCallback(1024U)) {
          return std::unexpected(VmError(ErrorCode::Interrupted, "interrupted"));
        }
      }
      return {};
    };
    std::size_t work_ticks = 0U;

    std::vector<std::size_t> peer_starts;
    std::vector<std::size_t> peer_ends;
    std::vector<std::size_t> row_to_peer;

    // 4. Evaluate each sort group across its partitions.
    for (const SortGroup& group : groups) {
      const WindowInvocationDescriptor& leader_desc = win_desc.invocations[group.leader];
      const RuntimeWindowInvocation& leader_rt = runtime_win.invocations[group.leader];

      std::vector<std::size_t> order(row_count);
      for (std::size_t i = 0U; i < row_count; ++i) {
        order[i] = i;
      }

      const auto compare_partition = [&](std::size_t a, std::size_t b) noexcept -> int {
        const SqlValue* const ra = row_ptr(a);
        const SqlValue* const rb = row_ptr(b);
        for (std::size_t k = 0; k < leader_desc.partition_by.size(); ++k) {
          const WindowColumnKeyDescriptor& key = leader_desc.partition_by[k];
          const int c = CompareOrderedValue(ra[key.field_index], rb[key.field_index],
                                            *leader_rt.partition_collations[k], key.order,
                                            key.null_placement);
          if (c != 0) {
            return c;
          }
        }
        return 0;
      };
      const auto compare_order = [&](std::size_t a, std::size_t b) noexcept -> int {
        const SqlValue* const ra = row_ptr(a);
        const SqlValue* const rb = row_ptr(b);
        for (std::size_t k = 0; k < leader_desc.order_by.size(); ++k) {
          const WindowColumnKeyDescriptor& key = leader_desc.order_by[k];
          const int c =
              CompareOrderedValue(ra[key.field_index], rb[key.field_index],
                                  *leader_rt.order_collations[k], key.order, key.null_placement);
          if (c != 0) {
            return c;
          }
        }
        return 0;
      };

      if (!leader_desc.partition_by.empty() || !leader_desc.order_by.empty()) {
        bool sorted_fast = false;
        if (leader_desc.partition_by.size() == 1U && leader_desc.order_by.size() == 1U &&
            leader_rt.partition_collations[0]->name() == "BINARY" &&
            leader_rt.order_collations[0]->name() == "BINARY") {
          const auto p_col = leader_desc.partition_by[0].field_index;
          const auto o_col = leader_desc.order_by[0].field_index;
          const bool p_desc = leader_desc.partition_by[0].order == BytecodeSortOrder::Descending;
          const bool o_desc = leader_desc.order_by[0].order == BytecodeSortOrder::Descending;
          bool all_text_int = true;
          bool all_int_int = true;
          for (std::size_t i = 0U; i < row_count; ++i) {
            const SqlValue* const r = row_ptr(i);
            const SqlValueType pt = r[p_col].type();
            const SqlValueType ot = r[o_col].type();
            if (ot != SqlValueType::Integer) {
              all_text_int = false;
              all_int_int = false;
              break;
            }
            if (pt != SqlValueType::Text) {
              all_text_int = false;
            }
            if (pt != SqlValueType::Integer) {
              all_int_int = false;
            }
            if (!all_text_int && !all_int_int) {
              break;
            }
          }
          if (all_text_int) {
            std::vector<WindowTextIntKey> keys(row_count);
            for (std::size_t i = 0U; i < row_count; ++i) {
              const SqlValue* const r = row_ptr(i);
              keys[i] = WindowTextIntKey{
                  .p = SqlValueAccess::Text(r[p_col]).bytes(),
                  .o = SqlValueAccess::Integer(r[o_col]),
                  .idx = i,
              };
            }
            SortWindowTextIntKeys(keys, p_desc, o_desc);
            for (std::size_t i = 0U; i < row_count; ++i) {
              order[i] = keys[i].idx;
            }
            sorted_fast = true;
          } else if (all_int_int) {
            std::vector<WindowIntIntKey> keys(row_count);
            for (std::size_t i = 0U; i < row_count; ++i) {
              const SqlValue* const r = row_ptr(i);
              keys[i] = WindowIntIntKey{
                  .p = EncodeSignedOrderKey(SqlValueAccess::Integer(r[p_col]), p_desc),
                  .o = EncodeSignedOrderKey(SqlValueAccess::Integer(r[o_col]), o_desc),
                  .idx = i,
              };
            }
            SortWindowIntIntKeys(keys);
            for (std::size_t i = 0U; i < row_count; ++i) {
              order[i] = keys[i].idx;
            }
            sorted_fast = true;
          }
        } else if (leader_desc.partition_by.empty() && leader_desc.order_by.size() == 1U &&
                   leader_rt.order_collations[0]->name() == "BINARY") {
          const auto o_col = leader_desc.order_by[0].field_index;
          const bool o_desc = leader_desc.order_by[0].order == BytecodeSortOrder::Descending;
          bool all_int = true;
          bool already_sorted = true;
          std::int64_t prev = 0;
          for (std::size_t i = 0U; i < row_count; ++i) {
            const SqlValue& v = row_ptr(i)[o_col];
            if (v.type() != SqlValueType::Integer) {
              all_int = false;
              break;
            }
            const std::int64_t cur = SqlValueAccess::Integer(v);
            if (i > 0U && (o_desc ? (cur > prev) : (cur < prev))) {
              already_sorted = false;
            }
            prev = cur;
          }
          if (all_int) {
            if (!already_sorted) {
              std::vector<WindowIntKey> keys(row_count);
              for (std::size_t i = 0U; i < row_count; ++i) {
                keys[i] = WindowIntKey{
                    .o = EncodeSignedOrderKey(SqlValueAccess::Integer(row_ptr(i)[o_col]), o_desc),
                    .idx = i,
                };
              }
              SortWindowIntKeys(keys);
              for (std::size_t i = 0U; i < row_count; ++i) {
                order[i] = keys[i].idx;
              }
            }
            sorted_fast = true;
          }
        }
        if (!sorted_fast) {
          std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) noexcept {
            const int p = compare_partition(a, b);
            if (p != 0) {
              return p < 0;
            }
            return compare_order(a, b) < 0;
          });
        }
        if (!output_order_set) {
          output_order = order;
          output_order_set = true;
        }
      }

      // Split into contiguous partitions.
      std::size_t p_begin = 0U;
      while (p_begin < row_count) {
        std::size_t p_end = p_begin + 1U;
        if (leader_desc.partition_by.empty()) {
          p_end = row_count;
        } else {
          while (p_end < row_count && compare_partition(order[p_begin], order[p_end]) == 0) {
            ++p_end;
          }
        }
        const std::size_t part_size = p_end - p_begin;

        // Precompute peer groups within this partition (reusing scratch buffers).
        peer_starts.clear();
        peer_ends.clear();
        row_to_peer.assign(part_size, 0U);
        if (leader_desc.order_by.empty()) {
          peer_starts.push_back(0U);
          peer_ends.push_back(part_size);
        } else {
          std::size_t g_begin = 0U;
          while (g_begin < part_size) {
            const std::size_t group_id = peer_starts.size();
            std::size_t g_end = g_begin + 1U;
            row_to_peer[g_begin] = group_id;
            while (g_end < part_size &&
                   compare_order(order[p_begin + g_begin], order[p_begin + g_end]) == 0) {
              row_to_peer[g_end] = group_id;
              ++g_end;
            }
            peer_starts.push_back(g_begin);
            peer_ends.push_back(g_end);
            g_begin = g_end;
          }
        }
        const std::size_t peer_count = peer_starts.size();

        // Evaluate every invocation in this sort group on [p_begin, p_end).
        for (const std::size_t inv_idx : group.members) {
          if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
            return std::unexpected(std::move(ok.error()));
          }
          const WindowInvocationDescriptor& inv = win_desc.invocations[inv_idx];
          const RuntimeWindowInvocation& inv_rt = runtime_win.invocations[inv_idx];
          const EvaluatedFrameOffsets& off = offsets[inv_idx];

          const auto row_at = [&](std::size_t r) noexcept -> const SqlValue* {
            return row_ptr(order[p_begin + r]);
          };
          const bool strip_result_subtype =
              inv.kind != BytecodeWindowFunctionKind::Aggregate ||
              (inv_rt.aggregate_function != nullptr &&
               inv_rt.aggregate_function->extremum_kind() != AggregateExtremumKind::None);
          const auto set_result = [&](std::size_t r, SqlValue val) noexcept {
            if (strip_result_subtype) {
              val.set_subtype(0U);
            }
            flat_results[(order[p_begin + r] * inv_count) + inv_idx] = std::move(val);
          };

          // A. Non-frame-dependent ranking & navigation functions.
          if (inv.kind == BytecodeWindowFunctionKind::RowNumber) {
            for (std::size_t r = 0; r < part_size; ++r) {
              set_result(r, SqlValue::Integer(static_cast<std::int64_t>(r) + 1));
            }
            continue;
          }
          if (inv.kind == BytecodeWindowFunctionKind::Rank) {
            for (std::size_t r = 0; r < part_size; ++r) {
              set_result(
                  r, SqlValue::Integer(static_cast<std::int64_t>(peer_starts[row_to_peer[r]]) + 1));
            }
            continue;
          }
          if (inv.kind == BytecodeWindowFunctionKind::DenseRank) {
            for (std::size_t r = 0; r < part_size; ++r) {
              set_result(r, SqlValue::Integer(static_cast<std::int64_t>(row_to_peer[r]) + 1));
            }
            continue;
          }
          if (inv.kind == BytecodeWindowFunctionKind::PercentRank) {
            for (std::size_t r = 0; r < part_size; ++r) {
              const double pr = part_size <= 1U ? 0.0
                                                : static_cast<double>(peer_starts[row_to_peer[r]]) /
                                                      static_cast<double>(part_size - 1U);
              set_result(r, SqlValue::Real(pr));
            }
            continue;
          }
          if (inv.kind == BytecodeWindowFunctionKind::CumeDist) {
            for (std::size_t r = 0; r < part_size; ++r) {
              const double cd =
                  static_cast<double>(peer_ends[row_to_peer[r]]) / static_cast<double>(part_size);
              set_result(r, SqlValue::Real(cd));
            }
            continue;
          }
          if (inv.kind == BytecodeWindowFunctionKind::Ntile) {
            const std::int64_t n_param = NtileParameterToInt64(row_at(0U)[inv.argument_fields[0]]);
            if (n_param <= 0) {
              return std::unexpected(
                  VmError(ErrorCode::Generic, "argument of ntile must be a positive integer"));
            }
            const auto total = static_cast<std::int64_t>(part_size);
            const std::int64_t bucket_size = total / n_param;
            for (std::size_t r = 0; r < part_size; ++r) {
              const auto i_row = static_cast<std::int64_t>(r);
              if (bucket_size == 0) {
                set_result(r, SqlValue::Integer(i_row + 1));
              } else {
                const std::int64_t n_large = total - n_param * bucket_size;
                const std::int64_t i_small = n_large * (bucket_size + 1);
                const std::int64_t bucket = i_row < i_small
                                                ? (1 + i_row / (bucket_size + 1))
                                                : (1 + n_large + (i_row - i_small) / bucket_size);
                set_result(r, SqlValue::Integer(bucket));
              }
            }
            continue;
          }
          if (inv.kind == BytecodeWindowFunctionKind::Lag ||
              inv.kind == BytecodeWindowFunctionKind::Lead) {
            const bool is_lead = inv.kind == BytecodeWindowFunctionKind::Lead;
            const std::uint32_t val_col = inv.argument_fields[0];
            for (std::size_t r = 0; r < part_size; ++r) {
              SqlValue def_val = inv.argument_fields.size() >= 3U
                                     ? row_at(r)[inv.argument_fields[2]].Clone()
                                     : SqlValue{};
              const auto cur_rowid = static_cast<std::int64_t>(r) + 1;
              std::optional<std::int64_t> target_rowid;
              if (inv.argument_fields.size() < 2U) {
                target_rowid = is_lead ? (cur_rowid + 1) : (cur_rowid - 1);
              } else {
                const SqlValue& off_val = row_at(r)[inv.argument_fields[1]];
                const SqlValue sum =
                    SqliteAddOrSubtract(SqlValue::Integer(cur_rowid), off_val, !is_lead);
                target_rowid = LosslessRowId(sum);
              }
              if (target_rowid.has_value() && *target_rowid >= 1 &&
                  std::cmp_less_equal(*target_rowid, part_size)) {
                set_result(r, row_at(static_cast<std::size_t>(*target_rowid - 1))[val_col].Clone());
              } else {
                set_result(r, std::move(def_val));
              }
            }
            continue;
          }

          // B. Frame-dependent functions (first_value, last_value, nth_value, aggregates).
          const auto is_excluded = [&](std::size_t i, std::size_t r) noexcept -> bool {
            switch (inv.exclude) {
              case BytecodeWindowFrameExclude::NoOthers:
                return false;
              case BytecodeWindowFrameExclude::CurrentRow:
                return i == r;
              case BytecodeWindowFrameExclude::Group:
                return row_to_peer[i] == row_to_peer[r];
              case BytecodeWindowFrameExclude::Ties:
                return row_to_peer[i] == row_to_peer[r] && i != r;
            }
            return false;
          };

          const auto passes_filter = [&](std::size_t i) noexcept -> bool {
            if (!inv.filter_field.has_value()) {
              return true;
            }
            return TruthValue(row_at(i)[*inv.filter_field]) == SqlTruthValue::True;
          };

          // Fast path: whole-partition aggregate with EXCLUDE NO OTHERS.
          if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
              inv.start_kind == BytecodeWindowFrameBoundKind::UnboundedPreceding &&
              inv.end_kind == BytecodeWindowFrameBoundKind::UnboundedFollowing &&
              inv.exclude == BytecodeWindowFrameExclude::NoOthers &&
              !inv_rt.aggregate_function->has_inverse()) {
            AggregateState state = inv_rt.aggregate_function->CreateState();
            const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                                   ByteCount{limits_.maximum_value_bytes});
            std::vector<SqlValue> args(inv.argument_fields.size());
            for (std::size_t i = 0; i < part_size; ++i) {
              if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                return std::unexpected(std::move(ok.error()));
              }
              if (!passes_filter(i)) {
                continue;
              }
              for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                args[a] = row_at(i)[inv.argument_fields[a]].Clone();
              }
              auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, args);
              if (!stepped.has_value()) {
                return std::unexpected(std::move(stepped.error()));
              }
            }
            auto final_val = inv_rt.aggregate_function->Finalize(state);
            if (!final_val.has_value()) {
              return std::unexpected(std::move(final_val.error()));
            }
            for (std::size_t r = 0; r < part_size; ++r) {
              set_result(r, r + 1U == part_size ? std::move(*final_val) : final_val->Clone());
            }
            continue;
          }

          // Compute frame bounds [f_start, f_end) monotonically across r = 0..part_size-1.
          std::size_t range_start_ptr = 0U;
          std::size_t range_end_ptr = 0U;
          const auto compute_bounds = [&](std::size_t r) -> std::pair<std::size_t, std::size_t> {
            std::size_t f_start = 0U;
            std::size_t f_end = part_size;
            if (inv.frame_units == BytecodeWindowFrameUnits::Rows) {
              switch (inv.start_kind) {
                case BytecodeWindowFrameBoundKind::UnboundedPreceding:
                  f_start = 0U;
                  break;
                case BytecodeWindowFrameBoundKind::Preceding: {
                  const auto k = static_cast<std::uint64_t>(*off.start_int);
                  f_start = k >= r ? 0U : (r - static_cast<std::size_t>(k));
                  break;
                }
                case BytecodeWindowFrameBoundKind::CurrentRow:
                  f_start = r;
                  break;
                case BytecodeWindowFrameBoundKind::Following: {
                  const auto k = static_cast<std::uint64_t>(*off.start_int);
                  f_start = k >= (part_size - r) ? part_size : (r + static_cast<std::size_t>(k));
                  break;
                }
                case BytecodeWindowFrameBoundKind::UnboundedFollowing:
                  f_start = part_size;
                  break;
              }
              switch (inv.end_kind) {
                case BytecodeWindowFrameBoundKind::UnboundedPreceding:
                  f_end = 0U;
                  break;
                case BytecodeWindowFrameBoundKind::Preceding: {
                  const auto k = static_cast<std::uint64_t>(*off.end_int);
                  f_end = k > r ? 0U : (r - static_cast<std::size_t>(k) + 1U);
                  break;
                }
                case BytecodeWindowFrameBoundKind::CurrentRow:
                  f_end = r + 1U;
                  break;
                case BytecodeWindowFrameBoundKind::Following: {
                  const auto k = static_cast<std::uint64_t>(*off.end_int);
                  f_end = k >= (part_size - r - 1U) ? part_size
                                                    : (r + static_cast<std::size_t>(k) + 1U);
                  break;
                }
                case BytecodeWindowFrameBoundKind::UnboundedFollowing:
                  f_end = part_size;
                  break;
              }
            } else if (inv.frame_units == BytecodeWindowFrameUnits::Groups ||
                       (!off.start_range.has_value() && !off.end_range.has_value())) {
              const std::size_t g = row_to_peer[r];
              switch (inv.start_kind) {
                case BytecodeWindowFrameBoundKind::UnboundedPreceding:
                  f_start = 0U;
                  break;
                case BytecodeWindowFrameBoundKind::Preceding: {
                  const auto k = static_cast<std::uint64_t>(*off.start_int);
                  f_start = k >= g ? 0U : peer_starts[g - static_cast<std::size_t>(k)];
                  break;
                }
                case BytecodeWindowFrameBoundKind::CurrentRow:
                  f_start = peer_starts[g];
                  break;
                case BytecodeWindowFrameBoundKind::Following: {
                  const auto k = static_cast<std::uint64_t>(*off.start_int);
                  f_start = k >= (peer_count - g) ? part_size
                                                  : peer_starts[g + static_cast<std::size_t>(k)];
                  break;
                }
                case BytecodeWindowFrameBoundKind::UnboundedFollowing:
                  f_start = part_size;
                  break;
              }
              switch (inv.end_kind) {
                case BytecodeWindowFrameBoundKind::UnboundedPreceding:
                  f_end = 0U;
                  break;
                case BytecodeWindowFrameBoundKind::Preceding: {
                  const auto k = static_cast<std::uint64_t>(*off.end_int);
                  f_end = k > g ? 0U : peer_ends[g - static_cast<std::size_t>(k)];
                  break;
                }
                case BytecodeWindowFrameBoundKind::CurrentRow:
                  f_end = peer_ends[g];
                  break;
                case BytecodeWindowFrameBoundKind::Following: {
                  const auto k = static_cast<std::uint64_t>(*off.end_int);
                  f_end = k >= (peer_count - g - 1U) ? part_size
                                                     : peer_ends[g + static_cast<std::size_t>(k)];
                  break;
                }
                case BytecodeWindowFrameBoundKind::UnboundedFollowing:
                  f_end = part_size;
                  break;
              }
            } else {
              // RANGE with offset PRECEDING/FOLLOWING (exactly one ORDER BY expression).
              const WindowColumnKeyDescriptor& ord_key = inv.order_by[0];
              const Collation& ord_coll = *inv_rt.order_collations[0];
              const SqlValue& cur_val = row_at(r)[ord_key.field_index];
              const std::size_t g = row_to_peer[r];

              switch (inv.start_kind) {
                case BytecodeWindowFrameBoundKind::UnboundedPreceding:
                  f_start = 0U;
                  break;
                case BytecodeWindowFrameBoundKind::Preceding:
                case BytecodeWindowFrameBoundKind::Following: {
                  const bool is_following =
                      inv.start_kind == BytecodeWindowFrameBoundKind::Following;
                  while (range_start_ptr < part_size &&
                         !RangeSatisfiesStart(row_at(range_start_ptr)[ord_key.field_index], cur_val,
                                              *off.start_range, is_following, ord_coll,
                                              ord_key.order, ord_key.null_placement)) {
                    ++range_start_ptr;
                  }
                  f_start = range_start_ptr;
                  break;
                }
                case BytecodeWindowFrameBoundKind::CurrentRow:
                  f_start = peer_starts[g];
                  break;
                case BytecodeWindowFrameBoundKind::UnboundedFollowing:
                  f_start = part_size;
                  break;
              }
              switch (inv.end_kind) {
                case BytecodeWindowFrameBoundKind::UnboundedPreceding:
                  f_end = 0U;
                  break;
                case BytecodeWindowFrameBoundKind::Preceding:
                case BytecodeWindowFrameBoundKind::Following: {
                  const bool is_following = inv.end_kind == BytecodeWindowFrameBoundKind::Following;
                  while (range_end_ptr < part_size &&
                         RangeSatisfiesEnd(row_at(range_end_ptr)[ord_key.field_index], cur_val,
                                           *off.end_range, is_following, ord_coll, ord_key.order,
                                           ord_key.null_placement)) {
                    ++range_end_ptr;
                  }
                  f_end = range_end_ptr;
                  break;
                }
                case BytecodeWindowFrameBoundKind::CurrentRow:
                  f_end = peer_ends[g];
                  break;
                case BytecodeWindowFrameBoundKind::UnboundedFollowing:
                  f_end = part_size;
                  break;
              }
            }
            if (f_start > f_end) {
              f_start = f_end;
            }
            return {f_start, f_end};
          };

          // Fast path: UNBOUNDED PRECEDING aggregate with EXCLUDE NO OTHERS (O(M) incremental).
          if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
              inv.start_kind == BytecodeWindowFrameBoundKind::UnboundedPreceding &&
              inv.exclude == BytecodeWindowFrameExclude::NoOthers) {
            const BuiltinAggregateKind bkind = inv_rt.aggregate_function->builtin_kind();
            bool ran_fast_builtin = false;
            if (!inv.filter_field.has_value() && inv.argument_fields.size() <= 1U &&
                (bkind == BuiltinAggregateKind::Sum || bkind == BuiltinAggregateKind::Total ||
                 bkind == BuiltinAggregateKind::Average || bkind == BuiltinAggregateKind::Count)) {
              const bool has_arg = inv.argument_fields.size() == 1U;
              const std::uint32_t arg_col = has_arg ? inv.argument_fields[0] : 0U;
              bool numeric_compatible = true;
              if (has_arg && bkind != BuiltinAggregateKind::Count) {
                for (std::size_t i = 0U; i < part_size; ++i) {
                  const SqlValueType t = row_at(i)[arg_col].type();
                  if (t != SqlValueType::Integer && t != SqlValueType::Real &&
                      t != SqlValueType::Null) {
                    numeric_compatible = false;
                    break;
                  }
                }
              }
              if (numeric_compatible) {
                std::int64_t int_acc = 0;
                KbnAccumulator kbn{};
                std::size_t non_null_count = 0U;
                bool approximate = false;
                bool overflow = false;
                std::size_t stepped_until = 0U;
                for (std::size_t r = 0U; r < part_size; ++r) {
                  if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                    return std::unexpected(std::move(ok.error()));
                  }
                  const auto [f_start, f_end] = compute_bounds(r);
                  static_cast<void>(f_start);
                  while (stepped_until < f_end) {
                    if (bkind == BuiltinAggregateKind::Count) {
                      if (!has_arg || row_at(stepped_until)[arg_col].type() != SqlValueType::Null) {
                        ++int_acc;
                      }
                    } else {
                      const SqlValue& v = row_at(stepped_until)[arg_col];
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
                    set_result(r, SqlValue::Integer(int_acc));
                  } else if (bkind == BuiltinAggregateKind::Sum) {
                    if (overflow) {
                      return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
                    }
                    if (non_null_count == 0U) {
                      set_result(r, SqlValue{});
                    } else if (approximate) {
                      set_result(r, SqlValue::Real(kbn.Total()));
                    } else {
                      set_result(r, SqlValue::Integer(int_acc));
                    }
                  } else if (bkind == BuiltinAggregateKind::Total) {
                    set_result(r, SqlValue::Real(approximate ? kbn.Total()
                                                             : static_cast<double>(int_acc)));
                  } else {
                    if (non_null_count == 0U) {
                      set_result(r, SqlValue{});
                    } else {
                      const double total = approximate ? kbn.Total() : static_cast<double>(int_acc);
                      set_result(r, SqlValue::Real(total / static_cast<double>(non_null_count)));
                    }
                  }
                }
                ran_fast_builtin = true;
              }
            }
            if (ran_fast_builtin) {
              continue;
            }
            AggregateState state = inv_rt.aggregate_function->CreateState();
            const AggregateCleanupGuard cleanup_guard{
                .fn = inv_rt.aggregate_function,
                .st = &state,
            };
            const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                                   ByteCount{limits_.maximum_value_bytes});
            std::vector<SqlValue> args(inv.argument_fields.size());
            std::size_t stepped_until = 0U;
            for (std::size_t r = 0; r < part_size; ++r) {
              if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                return std::unexpected(std::move(ok.error()));
              }
              const auto [f_start, f_end] = compute_bounds(r);
              static_cast<void>(f_start);
              while (stepped_until < f_end) {
                if (passes_filter(stepped_until)) {
                  for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                    args[a] = row_at(stepped_until)[inv.argument_fields[a]].Clone();
                  }
                  auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, args);
                  if (!stepped.has_value()) {
                    return std::unexpected(std::move(stepped.error()));
                  }
                }
                ++stepped_until;
              }
              auto val = inv_rt.aggregate_function->CurrentValue(state);
              if (!val.has_value()) {
                return std::unexpected(std::move(val.error()));
              }
              set_result(r, std::move(*val));
            }
            continue;
          }

          // Sliding-window incremental path for built-in COUNT/SUM/TOTAL/AVG (O(M) for integers
          // and counts, falling back per-row to exact forward accumulation for floats/overflow).
          if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
              inv.exclude == BytecodeWindowFrameExclude::NoOthers &&
              inv.argument_fields.size() <= 1U) {
            const BuiltinAggregateKind bkind = inv_rt.aggregate_function->builtin_kind();
            if (bkind == BuiltinAggregateKind::Count ||
                (inv.argument_fields.size() == 1U &&
                 (bkind == BuiltinAggregateKind::Sum || bkind == BuiltinAggregateKind::Total ||
                  bkind == BuiltinAggregateKind::Average))) {
              const bool has_arg = inv.argument_fields.size() == 1U;
              const std::uint32_t arg_col = has_arg ? inv.argument_fields[0] : 0U;
              const bool has_filter = inv.filter_field.has_value();
              ExactSigned128 int_sum{};
              ExactSigned128 pos_sum{};
              ExactSigned128 neg_sum{};
              std::size_t non_null_count = 0U;
              std::size_t non_int_count = 0U;
              std::size_t win_start = 0U;
              std::size_t win_end = 0U;
              std::vector<SqlValue> fallback_args(inv.argument_fields.size());
              const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                                     ByteCount{limits_.maximum_value_bytes});
              const auto add_row = [&](std::size_t idx) noexcept {
                if (has_filter && !passes_filter(idx)) {
                  return;
                }
                if (bkind == BuiltinAggregateKind::Count) {
                  if (!has_arg || row_at(idx)[arg_col].type() != SqlValueType::Null) {
                    ++non_null_count;
                  }
                  return;
                }
                const SqlValue& v = row_at(idx)[arg_col];
                const SqlValueType t = v.type();
                if (t == SqlValueType::Integer) {
                  ++non_null_count;
                  const std::int64_t iv = SqlValueAccess::Integer(v);
                  int_sum.Add(iv);
                  if (iv > 0) {
                    pos_sum.Add(iv);
                  } else if (iv < 0) {
                    neg_sum.Add(iv);
                  }
                } else if (t != SqlValueType::Null) {
                  ++non_null_count;
                  ++non_int_count;
                }
              };
              const auto remove_row = [&](std::size_t idx) noexcept {
                if (has_filter && !passes_filter(idx)) {
                  return;
                }
                if (bkind == BuiltinAggregateKind::Count) {
                  if (!has_arg || row_at(idx)[arg_col].type() != SqlValueType::Null) {
                    --non_null_count;
                  }
                  return;
                }
                const SqlValue& v = row_at(idx)[arg_col];
                const SqlValueType t = v.type();
                if (t == SqlValueType::Integer) {
                  --non_null_count;
                  const std::int64_t iv = SqlValueAccess::Integer(v);
                  int_sum.Sub(iv);
                  if (iv > 0) {
                    pos_sum.Sub(iv);
                  } else if (iv < 0) {
                    neg_sum.Sub(iv);
                  }
                } else if (t != SqlValueType::Null) {
                  --non_null_count;
                  --non_int_count;
                }
              };
              for (std::size_t r = 0U; r < part_size; ++r) {
                if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                  return std::unexpected(std::move(ok.error()));
                }
                const auto [f_start, f_end] = compute_bounds(r);
                if (f_start >= win_end || f_start < win_start || f_end < win_end) {
                  int_sum = {};
                  pos_sum = {};
                  neg_sum = {};
                  non_null_count = 0U;
                  non_int_count = 0U;
                  win_start = f_start;
                  win_end = f_start;
                }
                while (win_end < f_end) {
                  add_row(win_end);
                  ++win_end;
                }
                while (win_start < f_start) {
                  remove_row(win_start);
                  ++win_start;
                }
                if (bkind == BuiltinAggregateKind::Count) {
                  set_result(r, SqlValue::Integer(static_cast<std::int64_t>(non_null_count)));
                  continue;
                }
                if (non_null_count == 0U) {
                  set_result(
                      r, bkind == BuiltinAggregateKind::Total ? SqlValue::Real(0.0) : SqlValue{});
                  continue;
                }
                std::int64_t exact_sum = 0;
                std::int64_t exact_pos = 0;
                std::int64_t exact_neg = 0;
                if (non_int_count == 0U && int_sum.FitsInt64(exact_sum) &&
                    pos_sum.FitsInt64(exact_pos) && neg_sum.FitsInt64(exact_neg)) {
                  if (bkind == BuiltinAggregateKind::Sum) {
                    set_result(r, SqlValue::Integer(exact_sum));
                  } else if (bkind == BuiltinAggregateKind::Total) {
                    set_result(r, SqlValue::Real(static_cast<double>(exact_sum)));
                  } else {
                    set_result(r, SqlValue::Real(static_cast<double>(exact_sum) /
                                                 static_cast<double>(non_null_count)));
                  }
                  continue;
                }
                // Exact forward fallback for floating-point/text/overflow frames.
                AggregateState state = inv_rt.aggregate_function->CreateState();
                const AggregateCleanupGuard cleanup_guard{
                    .fn = inv_rt.aggregate_function,
                    .st = &state,
                };
                for (std::size_t i = f_start; i < f_end; ++i) {
                  if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                    return std::unexpected(std::move(ok.error()));
                  }
                  if (has_filter && !passes_filter(i)) {
                    continue;
                  }
                  for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                    fallback_args[a] = row_at(i)[inv.argument_fields[a]].Clone();
                  }
                  auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, fallback_args);
                  if (!stepped.has_value()) {
                    return std::unexpected(std::move(stepped.error()));
                  }
                }
                auto final_val = inv_rt.aggregate_function->Finalize(state);
                if (!final_val.has_value()) {
                  return std::unexpected(std::move(final_val.error()));
                }
                set_result(r, std::move(*final_val));
              }
              continue;
            }
          }

          // Sliding-window incremental path for custom window functions with xInverse.
          if (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
              inv.exclude == BytecodeWindowFrameExclude::NoOthers &&
              inv_rt.aggregate_function->has_inverse()) {
            AggregateState state = inv_rt.aggregate_function->CreateState();
            const AggregateCleanupGuard cleanup_guard{
                .fn = inv_rt.aggregate_function,
                .st = &state,
            };
            const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                                   ByteCount{limits_.maximum_value_bytes});
            std::vector<SqlValue> args(inv.argument_fields.size());
            std::size_t win_start = 0U;
            std::size_t win_end = 0U;
            for (std::size_t r = 0U; r < part_size; ++r) {
              if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                return std::unexpected(std::move(ok.error()));
              }
              const auto [f_start, f_end] = compute_bounds(r);
              if (f_start >= win_end) {
                while (win_start < win_end) {
                  if (passes_filter(win_start)) {
                    for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                      args[a] = row_at(win_start)[inv.argument_fields[a]].Clone();
                    }
                    if (auto inv_st = inv_rt.aggregate_function->Inverse(state, agg_ctx, args);
                        !inv_st.has_value()) {
                      return std::unexpected(std::move(inv_st.error()));
                    }
                  }
                  ++win_start;
                }
                win_start = f_start;
                win_end = f_start;
              }
              while (win_end < f_end) {
                if (passes_filter(win_end)) {
                  for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                    args[a] = row_at(win_end)[inv.argument_fields[a]].Clone();
                  }
                  if (auto step_st = inv_rt.aggregate_function->Step(state, agg_ctx, args);
                      !step_st.has_value()) {
                    return std::unexpected(std::move(step_st.error()));
                  }
                }
                ++win_end;
              }
              while (win_start < f_start) {
                if (passes_filter(win_start)) {
                  for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                    args[a] = row_at(win_start)[inv.argument_fields[a]].Clone();
                  }
                  if (auto inv_st = inv_rt.aggregate_function->Inverse(state, agg_ctx, args);
                      !inv_st.has_value()) {
                    return std::unexpected(std::move(inv_st.error()));
                  }
                }
                ++win_start;
              }
              auto val = inv_rt.aggregate_function->CurrentValue(state);
              if (!val.has_value()) {
                return std::unexpected(std::move(val.error()));
              }
              set_result(r, std::move(*val));
            }
            continue;
          }

          // General frame evaluation for first_value, last_value, nth_value, and sliding/excluded
          // aggregates.
          std::vector<SqlValue> args(inv.argument_fields.size());
          for (std::size_t r = 0; r < part_size; ++r) {
            if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
              return std::unexpected(std::move(ok.error()));
            }
            const auto [f_start, f_end] = compute_bounds(r);

            if (inv.kind == BytecodeWindowFunctionKind::FirstValue) {
              SqlValue out;
              for (std::size_t i = f_start; i < f_end; ++i) {
                if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                  return std::unexpected(std::move(ok.error()));
                }
                if (!is_excluded(i, r)) {
                  out = row_at(i)[inv.argument_fields[0]].Clone();
                  break;
                }
              }
              set_result(r, std::move(out));
              continue;
            }
            if (inv.kind == BytecodeWindowFunctionKind::LastValue) {
              SqlValue out;
              for (std::size_t i = f_end; i > f_start; --i) {
                if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                  return std::unexpected(std::move(ok.error()));
                }
                if (!is_excluded(i - 1U, r)) {
                  out = row_at(i - 1U)[inv.argument_fields[0]].Clone();
                  break;
                }
              }
              set_result(r, std::move(out));
              continue;
            }
            if (inv.kind == BytecodeWindowFunctionKind::NthValue) {
              const SqlValue& n_arg = row_at(r)[inv.argument_fields[1]];
              if (inv.exclude == BytecodeWindowFrameExclude::NoOthers) {
                auto n_res = ParsePositiveNthValue(n_arg);
                if (!n_res.has_value()) {
                  return std::unexpected(std::move(n_res.error()));
                }
                const auto n = static_cast<std::uint64_t>(*n_res);
                if (n <= f_end - f_start) {
                  set_result(
                      r, row_at(f_start + static_cast<std::size_t>(n - 1U))[inv.argument_fields[0]]
                             .Clone());
                } else {
                  set_result(r, SqlValue{});
                }
              } else {
                SqlValue out;
                std::int64_t seen = 0;
                for (std::size_t i = f_start; i < f_end; ++i) {
                  if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                    return std::unexpected(std::move(ok.error()));
                  }
                  if (is_excluded(i, r)) {
                    continue;
                  }
                  auto n_res = ParsePositiveNthValue(n_arg);
                  if (!n_res.has_value()) {
                    return std::unexpected(std::move(n_res.error()));
                  }
                  ++seen;
                  if (seen == *n_res) {
                    out = row_at(i)[inv.argument_fields[0]].Clone();
                    break;
                  }
                }
                set_result(r, std::move(out));
              }
              continue;
            }

            // General aggregate frame evaluation.
            AggregateState state = inv_rt.aggregate_function->CreateState();
            const AggregateFunctionContext agg_ctx(*inv_rt.aggregate_collation,
                                                   ByteCount{limits_.maximum_value_bytes});
            for (std::size_t i = f_start; i < f_end; ++i) {
              if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
                return std::unexpected(std::move(ok.error()));
              }
              if (is_excluded(i, r) || !passes_filter(i)) {
                continue;
              }
              for (std::size_t a = 0; a < inv.argument_fields.size(); ++a) {
                args[a] = row_at(i)[inv.argument_fields[a]].Clone();
              }
              auto stepped = inv_rt.aggregate_function->Step(state, agg_ctx, args);
              if (!stepped.has_value()) {
                return std::unexpected(std::move(stepped.error()));
              }
            }
            auto final_val = inv_rt.aggregate_function->Finalize(state);
            if (!final_val.has_value()) {
              return std::unexpected(std::move(final_val.error()));
            }
            set_result(r, std::move(*final_val));
          }
        }

        p_begin = p_end;
      }
    }

    // 5. Append [passthrough..., window_results...] to output_relation.
    const std::size_t out_cols = win_desc.passthrough_count + inv_count;
    if (output.uses_typed_rows()) {
      if (out_cols != 0U && row_count > std::numeric_limits<std::size_t>::max() / out_cols) {
        return std::unexpected(Error::OutOfMemory());
      }
      std::vector<SqlValue> flat_out(row_count * out_cols);
      std::size_t out_row_idx = 0U;
      for (const std::size_t row_idx : output_order) {
        if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        SqlValue* const dst_row = flat_out.data() + (out_row_idx * out_cols);
        SqlValue* const src_row = mut_row_ptr(row_idx);
        for (std::uint32_t p = 0; p < win_desc.passthrough_count; ++p) {
          dst_row[p] = std::move(src_row[p]);
        }
        SqlValue* const src_res = flat_results.data() + (row_idx * inv_count);
        for (std::size_t j = 0; j < inv_count; ++j) {
          dst_row[win_desc.passthrough_count + j] = std::move(src_res[j]);
        }
        if (auto sub_st = RecordRelationRowSubtypes(operation.output_relation,
                                                    std::span<const SqlValue>{dst_row, out_cols});
            !sub_st.has_value()) {
          return std::unexpected(std::move(sub_st.error()));
        }
        ++out_row_idx;
      }
      flat_rows.clear();
      flat_rows.shrink_to_fit();
      flat_results.clear();
      flat_results.shrink_to_fit();
      auto assigned = output.TryAssignMaterializedFlatRows(flat_out, row_count);
      if (!assigned.has_value()) {
        return std::unexpected(std::move(assigned.error()));
      }
      if (*assigned) {
        return std::nullopt;
      }
      for (std::size_t r = 0U; r < row_count; ++r) {
        if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        auto appended =
            output.AppendRow(std::span<const SqlValue>{flat_out.data() + (r * out_cols), out_cols});
        if (!appended.has_value()) {
          return std::unexpected(std::move(appended.error()));
        }
      }
      return std::nullopt;
    }
    std::vector<SqlValue> out_row(out_cols);
    for (const std::size_t row_idx : output_order) {
      if (auto ok = check_interrupt(work_ticks); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      SqlValue* const src_row = mut_row_ptr(row_idx);
      for (std::uint32_t p = 0; p < win_desc.passthrough_count; ++p) {
        out_row[p] = std::move(src_row[p]);
      }
      SqlValue* const src_res = flat_results.data() + (row_idx * inv_count);
      for (std::size_t j = 0; j < inv_count; ++j) {
        out_row[win_desc.passthrough_count + j] = std::move(src_res[j]);
      }
      auto appended = output.AppendRow(out_row);
      if (!appended.has_value()) {
        return std::unexpected(std::move(appended.error()));
      }
      if (auto sub_st = RecordRelationRowSubtypes(operation.output_relation, out_row);
          !sub_st.has_value()) {
        return std::unexpected(std::move(sub_st.error()));
      }
    }
    return std::nullopt;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
