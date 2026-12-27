#ifndef MODERN_SQLITE_SRC_VM_VM_WINDOW_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_VM_VM_WINDOW_INTERNAL_HPP_

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include "vm_internal.hpp"

namespace modern_sqlite::vm_detail {

struct EvaluatedFrameOffsets {
  std::optional<std::int64_t> start_int{};
  std::optional<std::int64_t> end_int{};
  std::optional<SqlValue> start_range{};
  std::optional<SqlValue> end_range{};
};

struct WindowInterruptChecker {
  const std::atomic<bool>* interrupt_flag = nullptr;
  bool (*check_progress)(void* context, std::uint64_t ops) = nullptr;
  void* progress_context = nullptr;
  std::size_t work_ticks = 0U;

  [[nodiscard]] Status Tick() {
    if ((++work_ticks & 0x3ffU) == 0U) {
      if (interrupt_flag != nullptr && interrupt_flag->load(std::memory_order_acquire)) {
        return std::unexpected(
            Error::Create(ErrorCode::Interrupted, "VM execution was interrupted"));
      }
      if (check_progress != nullptr && check_progress(progress_context, 1024U)) {
        return std::unexpected(Error::Create(ErrorCode::Interrupted, "interrupted"));
      }
    }
    return {};
  }
};

struct WindowPartitionView {
  const SqlValue* flat_rows = nullptr;
  std::size_t input_cols = 0U;
  std::span<const std::size_t> order{};
  std::size_t p_begin = 0U;
  std::size_t part_size = 0U;
  std::span<const std::size_t> peer_starts{};
  std::span<const std::size_t> peer_ends{};
  std::span<const std::size_t> row_to_peer{};
  SqlValue* flat_results = nullptr;
  std::size_t inv_count = 0U;
  std::size_t inv_idx = 0U;
  std::size_t max_value_bytes = 0U;
  bool strip_result_subtype = false;

  [[nodiscard]] const SqlValue* RowAt(std::size_t r) const noexcept {
    return flat_rows + (order[p_begin + r] * input_cols);
  }

  void SetResult(std::size_t r, SqlValue val) const noexcept {
    if (strip_result_subtype) {
      val.set_subtype(0U);
    }
    flat_results[(order[p_begin + r] * inv_count) + inv_idx] = std::move(val);
  }

  [[nodiscard]] bool IsExcluded(std::size_t candidate_idx, std::size_t current_idx,
                                BytecodeWindowFrameExclude exclude) const noexcept {
    switch (exclude) {
      case BytecodeWindowFrameExclude::NoOthers:
        return false;
      case BytecodeWindowFrameExclude::CurrentRow:
        return candidate_idx == current_idx;
      case BytecodeWindowFrameExclude::Group:
        return row_to_peer[candidate_idx] == row_to_peer[current_idx];
      case BytecodeWindowFrameExclude::Ties:
        return row_to_peer[candidate_idx] == row_to_peer[current_idx] &&
               candidate_idx != current_idx;
    }
    return false;
  }

  [[nodiscard]] bool PassesFilter(std::size_t idx,
                                  std::optional<std::uint32_t> filter_field) const noexcept {
    if (!filter_field.has_value()) {
      return true;
    }
    return TruthValue(RowAt(idx)[*filter_field]) == SqlTruthValue::True;
  }
};

[[nodiscard]] inline int CompareOrderedValue(const SqlValue& left, const SqlValue& right,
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

[[nodiscard]] Status EvaluateWindowInvocationOnPartition(const WindowPartitionView& part,
                                                         const WindowInvocationDescriptor& inv,
                                                         const RuntimeWindowInvocation& inv_rt,
                                                         const EvaluatedFrameOffsets& off,
                                                         WindowInterruptChecker& interrupt);

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_WINDOW_INTERNAL_HPP_
