#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vm_window_internal.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::CompareOrderedValue;
using vm_detail::DispatchResult;
using vm_detail::EvaluatedFrameOffsets;
using vm_detail::EvaluateWindowInvocationOnPartition;
using vm_detail::LosslessRowId;
using vm_detail::RuntimeWindow;
using vm_detail::RuntimeWindowInvocation;
using vm_detail::WindowInterruptChecker;
using vm_detail::WindowPartitionView;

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
            Error::Create(ErrorCode::TooLarge, "record text field exceeds the VM value limit"));
      }
      return SqlValue::Text(std::string{text.bytes()});
    }
    case SqlValueType::Blob: {
      const ByteView blob = vm_detail::VerifiedOpen(field.blob_value());
      if (blob.size_bytes() > max_bytes) {
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "record blob field exceeds the VM value limit"));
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
    return std::unexpected(Error::Create(
        ErrorCode::Generic, is_start ? "frame starting offset must be a non-negative integer"
                                     : "frame ending offset must be a non-negative integer"));
  }
  return *integer;
}

[[nodiscard]] Result<SqlValue> ValidateRangeFrameOffset(const SqlValue& value, bool is_start) {
  const auto fail = [is_start]() -> Result<SqlValue> {
    return std::unexpected(Error::Create(
        ErrorCode::Generic, is_start ? "frame starting offset must be a non-negative number"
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

[[nodiscard]] Status ValidateBoundSlot(const SqlValue& reg_val, BytecodeWindowFrameUnits units,
                                       bool is_start, EvaluatedFrameOffsets& out) {
  if (units == BytecodeWindowFrameUnits::Range) {
    auto validated = ValidateRangeFrameOffset(reg_val, is_start);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    if (is_start) {
      out.start_range = std::move(*validated);
    } else {
      out.end_range = std::move(*validated);
    }
    return {};
  }
  auto validated = ValidateIntegerFrameOffset(reg_val, is_start);
  if (!validated.has_value()) {
    return std::unexpected(std::move(validated.error()));
  }
  if (is_start) {
    out.start_int = *validated;
  } else {
    out.end_int = *validated;
  }
  return {};
}

struct WindowSortGroup {
  std::size_t leader = 0U;
  std::vector<std::size_t> members{};
};

[[nodiscard]] std::vector<WindowSortGroup> GroupWindowInvocations(
    std::span<const WindowInvocationDescriptor> invocations) {
  std::vector<WindowSortGroup> groups;
  for (std::size_t inv_idx = 0U; inv_idx < invocations.size(); ++inv_idx) {
    const WindowInvocationDescriptor& inv = invocations[inv_idx];
    bool placed = false;
    for (WindowSortGroup& group : groups) {
      const WindowInvocationDescriptor& leader = invocations[group.leader];
      if (leader.partition_by == inv.partition_by && leader.order_by == inv.order_by) {
        group.members.push_back(inv_idx);
        placed = true;
        break;
      }
    }
    if (!placed) {
      groups.push_back(WindowSortGroup{.leader = inv_idx, .members = {inv_idx}});
    }
  }
  return groups;
}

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

void SortWindowTextIntKeys(std::vector<WindowTextIntKey>& keys, BytecodeSortOrder p_order,
                           BytecodeSortOrder o_order) {
  const bool p_desc = p_order == BytecodeSortOrder::Descending;
  const bool o_desc = o_order == BytecodeSortOrder::Descending;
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

[[nodiscard]] int CompareRowKeyList(const SqlValue* ra, const SqlValue* rb,
                                    std::span<const WindowColumnKeyDescriptor> keys,
                                    std::span<const Collation* const> collations) noexcept {
  for (std::size_t k = 0U; k < keys.size(); ++k) {
    const WindowColumnKeyDescriptor& key = keys[k];
    const int c = CompareOrderedValue(ra[key.field_index], rb[key.field_index], *collations[k],
                                      key.order, key.null_placement);
    if (c != 0) {
      return c;
    }
  }
  return 0;
}

void SortWindowGroup(const SqlValue* flat_rows, std::size_t input_cols,
                     const WindowInvocationDescriptor& leader_desc,
                     const RuntimeWindowInvocation& leader_rt, std::vector<std::size_t>& order) {
  const std::size_t row_count = order.size();
  const auto row_ptr = [&](std::size_t idx) noexcept -> const SqlValue* {
    return flat_rows + (idx * input_cols);
  };

  if (leader_desc.partition_by.size() == 1U && leader_desc.order_by.size() == 1U &&
      leader_rt.partition_collations[0] == &BinaryCollation() &&
      leader_rt.order_collations[0] == &BinaryCollation()) {
    const auto p_col = leader_desc.partition_by[0].field_index;
    const auto o_col = leader_desc.order_by[0].field_index;
    const BytecodeSortOrder p_order = leader_desc.partition_by[0].order;
    const BytecodeSortOrder o_order = leader_desc.order_by[0].order;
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
      SortWindowTextIntKeys(keys, p_order, o_order);
      for (std::size_t i = 0U; i < row_count; ++i) {
        order[i] = keys[i].idx;
      }
      return;
    }
    if (all_int_int) {
      const bool p_desc = p_order == BytecodeSortOrder::Descending;
      const bool o_desc = o_order == BytecodeSortOrder::Descending;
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
      return;
    }
  } else if (leader_desc.partition_by.empty() && leader_desc.order_by.size() == 1U &&
             leader_rt.order_collations[0] == &BinaryCollation()) {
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
      return;
    }
  }

  std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) noexcept {
    const SqlValue* const ra = row_ptr(a);
    const SqlValue* const rb = row_ptr(b);
    const int p =
        CompareRowKeyList(ra, rb, leader_desc.partition_by, leader_rt.partition_collations);
    if (p != 0) {
      return p < 0;
    }
    return CompareRowKeyList(ra, rb, leader_desc.order_by, leader_rt.order_collations) < 0;
  });
}

struct PeerGroupBuffers {
  std::vector<std::size_t> peer_starts{};
  std::vector<std::size_t> peer_ends{};
  std::vector<std::size_t> row_to_peer{};
};

void BuildPartitionPeerGroups(const SqlValue* flat_rows, std::size_t input_cols,
                              std::span<const std::size_t> part_order,
                              const WindowInvocationDescriptor& leader_desc,
                              const RuntimeWindowInvocation& leader_rt, PeerGroupBuffers& out) {
  const std::size_t part_size = part_order.size();
  out.peer_starts.clear();
  out.peer_ends.clear();
  out.row_to_peer.assign(part_size, 0U);
  if (leader_desc.order_by.empty()) {
    out.peer_starts.push_back(0U);
    out.peer_ends.push_back(part_size);
    return;
  }
  std::size_t g_begin = 0U;
  while (g_begin < part_size) {
    const std::size_t group_id = out.peer_starts.size();
    std::size_t g_end = g_begin + 1U;
    out.row_to_peer[g_begin] = group_id;
    const SqlValue* const base_row = flat_rows + (part_order[g_begin] * input_cols);
    while (g_end < part_size &&
           CompareRowKeyList(base_row, flat_rows + (part_order[g_end] * input_cols),
                             leader_desc.order_by, leader_rt.order_collations) == 0) {
      out.row_to_peer[g_end] = group_id;
      ++g_end;
    }
    out.peer_starts.push_back(g_begin);
    out.peer_ends.push_back(g_end);
    g_begin = g_end;
  }
}

void AssembleWindowOutputRow(SqlValue* dst_row, SqlValue* src_row, std::uint32_t passthrough_count,
                             SqlValue* src_res, std::size_t inv_count) noexcept {
  for (std::uint32_t p = 0U; p < passthrough_count; ++p) {
    dst_row[p] = std::move(src_row[p]);
  }
  for (std::size_t j = 0U; j < inv_count; ++j) {
    dst_row[passthrough_count + j] = std::move(src_res[j]);
  }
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

    // 1. Read all input rows from sealed Materialized input relation into flat 1D storage.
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
          return std::unexpected(
              Error::Create(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        auto record = input.current_record();
        if (!record.has_value()) {
          return std::unexpected(std::move(record.error()));
        }
        RecordCursor cursor = record->cursor();
        // Skip hidden sequence column at field 0.
        if (!cursor.Next().has_value()) {
          return std::unexpected(Error::Create(ErrorCode::Corruption,
                                               "window input record is missing sequence field"));
        }
        for (std::size_t col = 0U; col < input_cols; ++col) {
          const std::optional<RecordFieldView> field = cursor.Next();
          if (!field.has_value()) {
            return std::unexpected(Error::Create(ErrorCode::Corruption,
                                                 "window input record field count is truncated"));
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
      ClearRelationSubtypes(operation.input_relation);
      input.Close();
    }

    if (row_count == 0U) {
      return std::nullopt;
    }

    const std::size_t inv_count = win_desc.invocations.size();

    // 2. Parse & validate frame offset registers once (matches SQLite: checked on non-empty input).
    std::vector<EvaluatedFrameOffsets> offsets(inv_count);
    for (std::size_t inv_idx = 0U; inv_idx < inv_count; ++inv_idx) {
      const WindowInvocationDescriptor& inv = win_desc.invocations[inv_idx];
      if (inv.start_bound_slot.has_value()) {
        const SqlValue& reg_val =
            Register(RegisterId{operation.first_bound.value() + *inv.start_bound_slot});
        if (auto st = ValidateBoundSlot(reg_val, inv.frame_units, true, offsets[inv_idx]);
            !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
      if (inv.end_bound_slot.has_value()) {
        const SqlValue& reg_val =
            Register(RegisterId{operation.first_bound.value() + *inv.end_bound_slot});
        if (auto st = ValidateBoundSlot(reg_val, inv.frame_units, false, offsets[inv_idx]);
            !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
    }

    // 3. Group invocations by identical (partition_by, order_by) keys to sort once per group.
    const std::vector<WindowSortGroup> groups = GroupWindowInvocations(win_desc.invocations);
    std::vector<SqlValue> flat_results(row_count * inv_count);
    std::vector<std::size_t> output_order(row_count);
    for (std::size_t i = 0U; i < row_count; ++i) {
      output_order[i] = i;
    }
    bool output_order_set = false;

    WindowInterruptChecker interrupt{
        .interrupt_flag = interrupt_flag_,
        .check_progress = [](void* ctx, std::uint64_t ops) -> bool {
          return static_cast<Vm::Impl*>(ctx)->CheckProgressCallback(ops);
        },
        .progress_context = this,
    };
    PeerGroupBuffers peers{};

    // 4. Evaluate each sort group across its partitions.
    for (const WindowSortGroup& group : groups) {
      const WindowInvocationDescriptor& leader_desc = win_desc.invocations[group.leader];
      const RuntimeWindowInvocation& leader_rt = runtime_win.invocations[group.leader];

      std::vector<std::size_t> order(row_count);
      for (std::size_t i = 0U; i < row_count; ++i) {
        order[i] = i;
      }
      if (!leader_desc.partition_by.empty() || !leader_desc.order_by.empty()) {
        SortWindowGroup(flat_rows.data(), input_cols, leader_desc, leader_rt, order);
        if (!output_order_set) {
          output_order = order;
          output_order_set = true;
        }
      }

      std::size_t p_begin = 0U;
      while (p_begin < row_count) {
        std::size_t p_end = p_begin + 1U;
        if (leader_desc.partition_by.empty()) {
          p_end = row_count;
        } else {
          const SqlValue* const first_row = flat_rows.data() + (order[p_begin] * input_cols);
          while (p_end < row_count &&
                 CompareRowKeyList(first_row, flat_rows.data() + (order[p_end] * input_cols),
                                   leader_desc.partition_by, leader_rt.partition_collations) == 0) {
            ++p_end;
          }
        }
        const std::size_t part_size = p_end - p_begin;
        BuildPartitionPeerGroups(flat_rows.data(), input_cols,
                                 std::span<const std::size_t>{order}.subspan(p_begin, part_size),
                                 leader_desc, leader_rt, peers);

        for (const std::size_t inv_idx : group.members) {
          if (auto ok = interrupt.Tick(); !ok.has_value()) {
            return std::unexpected(std::move(ok.error()));
          }
          const WindowInvocationDescriptor& inv = win_desc.invocations[inv_idx];
          const RuntimeWindowInvocation& inv_rt = runtime_win.invocations[inv_idx];
          const bool strip_result_subtype =
              inv.kind != BytecodeWindowFunctionKind::Aggregate ||
              (inv_rt.aggregate_function != nullptr &&
               inv_rt.aggregate_function->extremum_kind() != AggregateExtremumKind::None);
          const WindowPartitionView part{
              .flat_rows = flat_rows.data(),
              .input_cols = input_cols,
              .order = order,
              .p_begin = p_begin,
              .part_size = part_size,
              .peer_starts = peers.peer_starts,
              .peer_ends = peers.peer_ends,
              .row_to_peer = peers.row_to_peer,
              .flat_results = flat_results.data(),
              .inv_count = inv_count,
              .inv_idx = inv_idx,
              .max_value_bytes = limits_.maximum_value_bytes,
              .strip_result_subtype = strip_result_subtype,
          };
          if (auto st = EvaluateWindowInvocationOnPartition(part, inv, inv_rt, offsets[inv_idx],
                                                            interrupt);
              !st.has_value()) {
            return std::unexpected(std::move(st.error()));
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
        if (auto ok = interrupt.Tick(); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        SqlValue* const dst_row = flat_out.data() + (out_row_idx * out_cols);
        AssembleWindowOutputRow(dst_row, flat_rows.data() + (row_idx * input_cols),
                                win_desc.passthrough_count,
                                flat_results.data() + (row_idx * inv_count), inv_count);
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
        if (auto ok = interrupt.Tick(); !ok.has_value()) {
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
      if (auto ok = interrupt.Tick(); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      AssembleWindowOutputRow(out_row.data(), flat_rows.data() + (row_idx * input_cols),
                              win_desc.passthrough_count,
                              flat_results.data() + (row_idx * inv_count), inv_count);
      if (auto appended = output.AppendRow(out_row); !appended.has_value()) {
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
