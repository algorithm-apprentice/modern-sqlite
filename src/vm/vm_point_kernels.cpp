#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_kernel_helpers.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::ApplyFastIntBinaryOp;
using vm_detail::CheckInt64RangeEnded;
using vm_detail::EndsWithCloseAndHalt;
using vm_detail::FastGlobalAggOp;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::FindOrAddReadCol;
using vm_detail::IsFastBuiltinAggregate;
using vm_detail::IsIntPreservingAffinity;
using vm_detail::IsSupportedIntBinaryOp;
using vm_detail::JoinAggTerm;
using vm_detail::kMaxFastAggregates;
using vm_detail::kMaxFastReadCols;
using vm_detail::PeekIndexNestedLoopJoinAggPlan;
using vm_detail::PeekIndexPointLookupPlan;
using vm_detail::PeekIndexRangeTableAggPlan;
using vm_detail::PeekTablePointLookupPlan;
using vm_detail::RangeComparisonEnded;
using vm_detail::ReadFastColumn;
using vm_detail::RefreshCachedPagerGeometry;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::TryPeekPageView;
using vm_detail::TryViewFromFrame;
using vm_detail::VmError;
using vm_detail::VmFastKernelPlan;

constexpr std::uint32_t kMaxInlineFieldIndex = 7U;
constexpr std::size_t kMaxPeekDepth = 20U;
constexpr std::size_t kMaxTrackedJoinRegs = 64U;

[[nodiscard]] inline std::optional<FastReadColumn> TryDecodeReadSource(
    const BytecodeProgram& program, CursorId cursor, const Instruction& ins,
    RegisterId& out_reg) noexcept {
  return vm_detail::TryDecodeReadSource(program, cursor, ins, out_reg, kMaxInlineFieldIndex);
}

[[nodiscard]] inline bool StoreFastScalar(SqlValue& dst, const FastRecordScalar& scalar,
                                          std::size_t max_value_bytes,
                                          bool apply_real_affinity = false) noexcept {
  switch (scalar.kind) {
    case FastRecordScalarKind::Null:
    case FastRecordScalarKind::Missing:
      SqlValueAccess::SetNull(dst);
      return true;
    case FastRecordScalarKind::Integer:
      if (apply_real_affinity) {
        SqlValueAccess::SetReal(dst, static_cast<double>(scalar.integer_value));
      } else {
        SqlValueAccess::SetInteger(dst, scalar.integer_value);
      }
      return true;
    case FastRecordScalarKind::Real:
      SqlValueAccess::SetReal(dst, scalar.real_value);
      return true;
    case FastRecordScalarKind::Text:
      if (scalar.bytes_value.size() > max_value_bytes) {
        return false;
      }
      return SqlValueAccess::CopyText(
                 dst,
                 Utf8View{std::string_view{reinterpret_cast<const char*>(scalar.bytes_value.data()),
                                           scalar.bytes_value.size()}})
          .has_value();
    case FastRecordScalarKind::Blob:
      if (scalar.bytes_value.size() > max_value_bytes) {
        return false;
      }
      return SqlValueAccess::CopyBlob(dst, scalar.bytes_value).has_value();
    case FastRecordScalarKind::Fallback:
      return false;
  }
  return false;
}

[[nodiscard]] inline bool IsStorableFastScalar(const FastRecordScalar& scalar,
                                               std::size_t max_value_bytes) noexcept {
  switch (scalar.kind) {
    case FastRecordScalarKind::Null:
    case FastRecordScalarKind::Missing:
    case FastRecordScalarKind::Integer:
    case FastRecordScalarKind::Real:
      return true;
    case FastRecordScalarKind::Text:
    case FastRecordScalarKind::Blob:
      return scalar.bytes_value.size() <= max_value_bytes;
    case FastRecordScalarKind::Fallback:
      return false;
  }
  return false;
}

struct TwoIntRangeBounds {
  std::int64_t b0 = 0;
  std::int64_t b1 = 0;
  bool desc0 = false;
  bool desc1 = false;
  IndexRangeEndMode mode = IndexRangeEndMode::Inclusive;
};

[[nodiscard]] inline bool CheckTwoInt64RangeEnded(std::int64_t k0, std::int64_t k1,
                                                  TwoIntRangeBounds bounds) noexcept {
  int cmp = 0;
  if (k0 != bounds.b0) {
    cmp = (k0 < bounds.b0) ? (bounds.desc0 ? 1 : -1) : (bounds.desc0 ? -1 : 1);
  } else if (k1 != bounds.b1) {
    cmp = (k1 < bounds.b1) ? (bounds.desc1 ? 1 : -1) : (bounds.desc1 ? -1 : 1);
  }
  return RangeComparisonEnded(cmp, bounds.mode);
}

[[nodiscard]] inline bool TryMakePagerGeometry(const Pager& pager,
                                               BtreePageGeometry& out) noexcept {
  const DatabaseHeader* const hdr = pager.TryHeaderFast();
  if (hdr == nullptr || hdr->text_encoding() != 1U) {
    return false;
  }
  const auto geom = BtreePageGeometry::TryCreateFast(hdr->page_size(), hdr->usable_size());
  if (!geom.has_value()) {
    return false;
  }
  out = *geom;
  return true;
}

[[nodiscard]] bool TryLoadPageViewCold(Pager& pager, PageNumber page_number,
                                       BtreePageGeometry geometry, BtreePageView& out,
                                       std::optional<ReadPagePin>& miss_pin,
                                       std::optional<Error>& load_error,
                                       const PageFrame** frame_out = nullptr) noexcept {
  miss_pin.reset();
  try {
    auto loaded = pager.ReadPage(page_number);
    if (!loaded.has_value()) {
      load_error = std::move(loaded.error());
      return false;
    }
    miss_pin.emplace(std::move(*loaded));
    return TryViewFromFrame(miss_pin->frame(), page_number, geometry, out, frame_out);
  } catch (const std::bad_alloc&) {
    load_error = Error::OutOfMemory();
    return false;
  } catch (const std::length_error&) {
    load_error = Error::OutOfMemory();
    return false;
  } catch (...) {
    return false;
  }
}

[[nodiscard]] inline bool TryPeekOrLoadPageView(Pager& pager, PageNumber page_number,
                                                BtreePageGeometry geometry, BtreePageView& out,
                                                std::optional<ReadPagePin>& miss_pin,
                                                std::optional<Error>& load_error,
                                                const PageFrame** frame_out = nullptr) noexcept {
  const PageFrame* const frame = pager.TryPeekCachedFrame(page_number);
  if (frame != nullptr) [[likely]] {
    return TryViewFromFrame(*frame, page_number, geometry, out, frame_out);
  }
  return TryLoadPageViewCold(pager, page_number, geometry, out, miss_pin, load_error, frame_out);
}

[[nodiscard]] bool TryBuildAndSearchIndexPivotsCold(const PageFrame& frame,
                                                    const BtreePageView& cur,
                                                    IndexInt64ProbeOptions probe,
                                                    std::uint64_t pkey,
                                                    BtreePageSearchResult& result) noexcept {
  PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
  const auto n = static_cast<std::uint32_t>(cur.cell_count());
  if (hint.key != pkey) {
    hint.key = pkey;
    hint.cell_count = static_cast<std::uint16_t>(n);
    hint.state = 1U;
    return cur.TrySearchIndexInt64(probe, result);
  }
  if (hint.state == 1U) {
    if (cur.TryBuildIndexInt64Pivots(probe.allow_const_ints, probe.descending, hint.pivots)) {
      hint.cell_count = static_cast<std::uint16_t>(n);
      hint.state = 2U;
      const std::int64_t* const pv = hint.pivots.data();
      const std::int64_t target = probe.target;
      std::uint32_t j = 0U;
      if (!probe.descending) {
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
      } else {
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
      }
      const std::uint32_t b = j - 15U;
      const std::uint32_t lo = (b == 0U) ? 0U : (((b * n) >> 4U) + 1U);
      const std::uint32_t hi = (b == 15U) ? n : (((b + 1U) * n) >> 4U);
      return cur.TrySearchIndexInt64Range(probe, lo, hi, result);
    }
    hint.state = 3U;
  }
  return cur.TrySearchIndexInt64(probe, result);
}

[[nodiscard]] inline bool TrySearchIndexWithPivotHint(const PageFrame* frame,
                                                      const BtreePageView& cur,
                                                      IndexInt64ProbeOptions probe,
                                                      BtreePageSearchResult& result) noexcept {
  const auto n = static_cast<std::uint32_t>(cur.cell_count());
  if (frame != nullptr && n >= 16U && probe.prefix_bias > 0) [[likely]] {
    const std::uint64_t pkey = frame->header_hint().key ^
                               (probe.allow_const_ints ? 0x9E3779B97F4A7C15ULL : 0ULL) ^
                               (probe.descending ? 0x517CC1B727220A95ULL : 0ULL);
    const PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
    if (hint.state == 2U && hint.key == pkey && hint.cell_count == n) [[likely]] {
      const std::int64_t* const pv = hint.pivots.data();
      const std::int64_t target = probe.target;
      std::uint32_t j = 0U;
      if (!probe.descending) {
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] < target);
      } else {
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(pv[j] > target);
      }
      const std::uint32_t b = j - 15U;
      const std::uint32_t lo = (b == 0U) ? 0U : (((b * n) >> 4U) + 1U);
      const std::uint32_t hi = (b == 15U) ? n : (((b + 1U) * n) >> 4U);
      return cur.TrySearchIndexInt64Range(probe, lo, hi, result);
    }
    if (hint.state != 3U || hint.key != pkey) [[unlikely]] {
      return TryBuildAndSearchIndexPivotsCold(*frame, cur, probe, pkey, result);
    }
  }
  return cur.TrySearchIndexInt64(probe, result);
}

enum class PeekTableSeekStatus : std::uint8_t {
  Fallback = 0,
  NotFound = 1,
  Found = 2,
};

struct LastTableLeafCache {
  std::optional<BtreePageView> leaf;
  std::int64_t min_rowid = 0;
  std::int64_t max_rowid = 0;
  std::int64_t last_rowid = 0;
  std::size_t last_index = 0;
  std::int64_t prev_target = 0;
  bool has_prev_target = false;
};

[[nodiscard]] PeekTableSeekStatus PeekTableSeekRowidFromRoot(
    const Pager& pager, BtreePageGeometry geometry, const BtreePageView& root_page,
    std::int64_t target, ByteView& local_payload_out,
    std::optional<BtreePageView>* leaf_out = nullptr, std::size_t* cell_index_out = nullptr,
    Pager* mutable_pager_for_miss = nullptr, std::optional<ReadPagePin>* miss_pin = nullptr,
    std::optional<Error>* load_error = nullptr) noexcept {
  if (!root_page.is_table()) {
    return PeekTableSeekStatus::Fallback;
  }
  if (root_page.cell_count() == 0U) {
    return root_page.is_leaf() ? PeekTableSeekStatus::NotFound : PeekTableSeekStatus::Fallback;
  }
  BtreePageView cur = root_page;
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!cur.TrySearchRowid(target, search)) {
      return PeekTableSeekStatus::Fallback;
    }
    if (cur.is_leaf()) {
      if (search.comparison != 0) {
        return PeekTableSeekStatus::NotFound;
      }
      if (!cur.TryDecodeLeafLocalCell(search.cell_index, local_payload_out)) {
        return PeekTableSeekStatus::Fallback;
      }
      if (leaf_out != nullptr) {
        leaf_out->emplace(cur);
      }
      if (cell_index_out != nullptr) {
        *cell_index_out = search.cell_index;
      }
      return PeekTableSeekStatus::Found;
    }
    ++depth;
    if (depth >= kMaxPeekDepth) [[unlikely]] {
      return PeekTableSeekStatus::Fallback;
    }
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return PeekTableSeekStatus::Fallback;
    }
    BtreePageView next_page = cur;
    const bool loaded =
        (mutable_pager_for_miss != nullptr && miss_pin != nullptr && load_error != nullptr)
            ? TryPeekOrLoadPageView(*mutable_pager_for_miss, child, geometry, next_page, *miss_pin,
                                    *load_error)
            : TryPeekPageView(pager, child, geometry, next_page);
    if (!loaded || !next_page.is_table()) {
      return PeekTableSeekStatus::Fallback;
    }
    cur = next_page;
  }
}

[[nodiscard]] PeekTableSeekStatus PeekTableSeekRowidCached(
    const Pager& pager, BtreePageGeometry geometry, const BtreePageView& root_page,
    std::int64_t target, LastTableLeafCache& cache, ByteView& local_payload_out) noexcept {
  if (cache.leaf.has_value() && target >= cache.min_rowid && target <= cache.max_rowid) {
    const BtreePageView& leaf = *cache.leaf;
    const std::size_t next_idx = cache.last_index + 1U;
    if (target > cache.last_rowid && next_idx < leaf.cell_count()) {
      std::int64_t next_rid = 0;
      if (leaf.TryDecodeLeafLocalCell(next_idx, local_payload_out, &next_rid) &&
          next_rid == target) {
        cache.last_index = next_idx;
        cache.last_rowid = target;
        return PeekTableSeekStatus::Found;
      }
    }
    BtreePageSearchResult search{};
    if (leaf.TrySearchRowid(target, search)) {
      if (search.comparison != 0) {
        return PeekTableSeekStatus::NotFound;
      }
      if (leaf.TryDecodeLeafLocalCell(search.cell_index, local_payload_out)) {
        cache.last_index = search.cell_index;
        cache.last_rowid = target;
        return PeekTableSeekStatus::Found;
      }
      return PeekTableSeekStatus::Fallback;
    }
  }
  // Only pay leaf-range capture when consecutive probes show rowid locality (e.g. clustered joins).
  const bool localized =
      cache.has_prev_target &&
      ((target >= cache.prev_target
            ? (static_cast<std::uint64_t>(target) - static_cast<std::uint64_t>(cache.prev_target))
            : (static_cast<std::uint64_t>(cache.prev_target) -
               static_cast<std::uint64_t>(target))) <= 512U);
  cache.prev_target = target;
  cache.has_prev_target = true;
  if (!localized) {
    return PeekTableSeekRowidFromRoot(pager, geometry, root_page, target, local_payload_out);
  }
  std::optional<BtreePageView> found_leaf;
  std::size_t found_idx = 0U;
  const PeekTableSeekStatus st = PeekTableSeekRowidFromRoot(
      pager, geometry, root_page, target, local_payload_out, &found_leaf, &found_idx);
  if (st == PeekTableSeekStatus::Found && found_leaf.has_value() && found_leaf->cell_count() > 0U) {
    ByteView dummy{};
    std::int64_t min_r = 0;
    std::int64_t max_r = 0;
    if (found_leaf->TryDecodeLeafLocalCell(0U, dummy, &min_r) &&
        found_leaf->TryDecodeLeafLocalCell(found_leaf->cell_count() - 1U, dummy, &max_r)) {
      cache.leaf.emplace(*found_leaf);
      cache.min_rowid = min_r;
      cache.max_rowid = max_r;
      cache.last_rowid = target;
      cache.last_index = found_idx;
    } else {
      cache.leaf.reset();
    }
  }
  return st;
}

enum class PeekIndexStatus : std::uint8_t {
  Fallback = 0,
  Eof = 1,
  Ok = 2,
};

class PeekIndexScanner final {
 public:
  [[nodiscard]] PeekIndexStatus SeekGeFromRoot(const Pager& pager, BtreePageGeometry geometry,
                                               const BtreePageView& root_page, std::int64_t target,
                                               bool descending, bool allow_const_ints) noexcept {
    pager_ = &pager;
    geometry_ = geometry;
    depth_ = 0U;
    if (root_page.is_table()) {
      return PeekIndexStatus::Fallback;
    }
    if (root_page.cell_count() == 0U) {
      return root_page.is_leaf() ? PeekIndexStatus::Eof : PeekIndexStatus::Fallback;
    }
    const IndexInt64ProbeOptions probe{
        .target = target,
        .prefix_bias = 1,
        .descending = descending,
        .allow_const_ints = allow_const_ints,
    };
    pages_[0].emplace(root_page);
    while (true) {
      const BtreePageView& cur = PageAt(depth_);
      BtreePageSearchResult search{};
      if (!cur.TrySearchIndexInt64(probe, search)) {
        return PeekIndexStatus::Fallback;
      }
      if (cur.is_leaf()) {
        if (search.insertion_index < cur.cell_count()) {
          indices_[depth_] = search.insertion_index;
          return PeekIndexStatus::Ok;
        }
        // Past end of leaf: climb to nearest ancestor with a pending separator cell.
        while (depth_ > 0U) {
          --depth_;
          if (indices_[depth_] < PageAt(depth_).cell_count()) {
            return PeekIndexStatus::Ok;
          }
        }
        return PeekIndexStatus::Eof;
      }
      if (depth_ + 1U >= kMaxPeekDepth) {
        return PeekIndexStatus::Fallback;
      }
      indices_[depth_] = search.insertion_index;
      PageNumber child{};
      if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
        return PeekIndexStatus::Fallback;
      }
      BtreePageView child_view = cur;
      if (!TryPeekPageView(*pager_, child, geometry_, child_view) || child_view.is_table() ||
          child_view.cell_count() == 0U) {
        return PeekIndexStatus::Fallback;
      }
      ++depth_;
      pages_[depth_].emplace(child_view);
    }
  }

  [[nodiscard]] bool TryDecodeCurrentPayload(ByteView& payload_out) const noexcept {
    const BtreePageView& cur = PageAt(depth_);
    const std::size_t idx = indices_[depth_];
    if (cur.is_leaf()) {
      return cur.TryDecodeLeafLocalCell(idx, payload_out);
    }
    return cur.TryDecodeIndexLocalCell(idx, payload_out);
  }

  [[nodiscard]] PeekIndexStatus Next() noexcept {
    const BtreePageView& cur = PageAt(depth_);
    if (cur.is_leaf()) {
      const std::size_t next_idx = indices_[depth_] + 1U;
      if (next_idx < cur.cell_count()) [[likely]] {
        indices_[depth_] = next_idx;
        return PeekIndexStatus::Ok;
      }
      while (depth_ > 0U) {
        --depth_;
        if (indices_[depth_] < PageAt(depth_).cell_count()) {
          return PeekIndexStatus::Ok;
        }
      }
      return PeekIndexStatus::Eof;
    }
    // Currently positioned on an interior separator cell; descend leftmost into its right child.
    ++indices_[depth_];
    while (true) {
      if (depth_ + 1U >= kMaxPeekDepth) {
        return PeekIndexStatus::Fallback;
      }
      const BtreePageView& parent = PageAt(depth_);
      PageNumber child{};
      if (!parent.TryReadInteriorChild(indices_[depth_], child)) {
        return PeekIndexStatus::Fallback;
      }
      BtreePageView child_view = parent;
      if (!TryPeekPageView(*pager_, child, geometry_, child_view) || child_view.is_table() ||
          child_view.cell_count() == 0U) {
        return PeekIndexStatus::Fallback;
      }
      ++depth_;
      pages_[depth_].emplace(child_view);
      indices_[depth_] = 0U;
      if (child_view.is_leaf()) {
        return PeekIndexStatus::Ok;
      }
    }
  }

 private:
  [[nodiscard]] const BtreePageView& PageAt(std::size_t d) const noexcept {
    const std::optional<BtreePageView>& slot = pages_[d];
    if (!slot.has_value()) {
      std::terminate();
    }
    return *slot;
  }

  const Pager* pager_ = nullptr;
  BtreePageGeometry geometry_ = BtreePageGeometry::Default4096();
  std::array<std::optional<BtreePageView>, kMaxPeekDepth> pages_{};
  std::array<std::size_t, kMaxPeekDepth> indices_{};
  std::size_t depth_ = 0U;
};

[[nodiscard]] bool TryAnalyzePeekTablePointLookup(const BytecodeProgram& program,
                                                  VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 6U || !program.write_cursors().empty()) {
    return false;
  }
  const auto* open = std::get_if<OpenReadCursorInstruction>(&insns[0]);
  const auto* load_param = std::get_if<LoadParameterInstruction>(&insns[1]);
  const auto* seek = std::get_if<SeekRowIdInstruction>(&insns[2]);
  if (open == nullptr || load_param == nullptr || seek == nullptr) {
    return false;
  }
  if (program.cursor(open->cursor).storage != CursorStorageKind::RowIdTable) {
    return false;
  }
  if (seek->cursor != open->cursor || seek->mode != RowIdSeekMode::Equal ||
      seek->key != load_param->output ||
      !EndsWithCloseAndHalt(insns, seek->missing_target.value())) {
    return false;
  }
  PeekTablePointLookupPlan plan{};
  plan.cursor = open->cursor;
  plan.param = load_param->parameter;

  struct ReadEntry {
    RegisterId reg{0};
    FastReadColumn col{};
    bool real_affinity = false;
  };
  std::size_t pos = 3U;
  std::array<ReadEntry, kMaxFastReadCols> reads{};
  std::uint8_t read_count = 0U;
  while (pos < insns.size()) {
    if (const auto* ra = std::get_if<RealAffinityInstruction>(&insns[pos]);
        ra != nullptr && ra->input == ra->output) {
      bool matched = false;
      for (std::uint8_t i = 0U; i < read_count; ++i) {
        if (reads[i].reg == ra->input) {
          reads[i].real_affinity = true;
          matched = true;
          break;
        }
      }
      if (!matched) {
        break;
      }
      ++pos;
      continue;
    }
    RegisterId out_reg{0};
    const auto src = TryDecodeReadSource(program, open->cursor, insns[pos], out_reg);
    if (!src.has_value()) {
      break;
    }
    if (read_count >= kMaxFastReadCols) {
      return false;
    }
    reads[read_count++] = ReadEntry{.reg = out_reg, .col = *src, .real_affinity = false};
    ++pos;
  }
  if (read_count == 0U || pos >= insns.size()) {
    return false;
  }
  const auto* rr = std::get_if<ResultRowInstruction>(&insns[pos]);
  if (rr == nullptr || rr->count != read_count || !EndsWithCloseAndHalt(insns, pos + 1U)) {
    return false;
  }
  plan.result_first = rr->first;
  plan.output_count = read_count;
  std::array<bool, kMaxFastReadCols> filled{};
  for (std::uint8_t i = 0U; i < read_count; ++i) {
    const std::uint32_t reg_val = reads[i].reg.value();
    if (reg_val < rr->first.value() || reg_val >= rr->first.value() + read_count) {
      return false;
    }
    const std::uint32_t slot = reg_val - rr->first.value();
    if (filled[slot]) {
      return false;
    }
    filled[slot] = true;
    plan.output_cols[slot] = reads[i].col;
    if (reads[i].real_affinity) {
      plan.real_affinity_mask |= static_cast<std::uint8_t>(1U << slot);
    }
  }
  out.kind = FastKernelKind::PeekTablePointLookup;
  out.entry_pc = 0U;
  out.peek_table_point = plan;
  return true;
}

[[nodiscard]] bool TryAnalyzePeekIndexPointLookup(const BytecodeProgram& program,
                                                  VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 10U || !program.write_cursors().empty()) {
    return false;
  }
  const auto* load_param = std::get_if<LoadParameterInstruction>(&insns[0]);
  const auto* jump_null = std::get_if<JumpIfInstruction>(&insns[1]);
  if (load_param == nullptr || jump_null == nullptr ||
      jump_null->condition != JumpCondition::IfNull || jump_null->input != load_param->output ||
      !EndsWithCloseAndHalt(insns, jump_null->target.value())) {
    return false;
  }
  std::size_t pos = 2U;
  RegisterId key_reg = load_param->output;
  TypeAffinity affinity = TypeAffinity::None;
  if (const auto* cp = std::get_if<CopyInstruction>(&insns[pos]);
      cp != nullptr && cp->input == key_reg) {
    key_reg = cp->output;
    ++pos;
  }
  if (pos < insns.size()) {
    if (const auto* aff = std::get_if<ApplyAffinityInstruction>(&insns[pos]);
        aff != nullptr && aff->input == key_reg && aff->output == key_reg) {
      if (!IsIntPreservingAffinity(aff->affinity) && aff->affinity != TypeAffinity::Text) {
        return false;
      }
      affinity = aff->affinity;
      ++pos;
    }
  }
  if (pos + 4U >= insns.size()) {
    return false;
  }
  const auto* open_idx = std::get_if<OpenReadCursorInstruction>(&insns[pos]);
  if (open_idx == nullptr) {
    return false;
  }
  const ReadCursorDescriptor& idx_desc = program.cursor(open_idx->cursor);
  if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty()) {
    return false;
  }
  ++pos;
  const auto* seek_idx = std::get_if<SeekIndexInstruction>(&insns[pos]);
  if (seek_idx == nullptr || seek_idx->cursor != open_idx->cursor ||
      seek_idx->mode != IndexSeekMode::GreaterOrEqual || seek_idx->key_count != 1U ||
      seek_idx->first_key != key_reg ||
      !EndsWithCloseAndHalt(insns, seek_idx->missing_target.value())) {
    return false;
  }
  ++pos;
  const std::size_t first_check_pc = pos;
  const auto* check1 = std::get_if<CheckIndexRangeInstruction>(&insns[pos]);
  if (check1 == nullptr || check1->cursor != open_idx->cursor ||
      check1->mode != IndexRangeEndMode::Inclusive || check1->key_count != 1U ||
      check1->first_key != key_reg || !EndsWithCloseAndHalt(insns, check1->end_target.value())) {
    return false;
  }
  ++pos;

  PeekIndexPointLookupPlan plan{};
  plan.index_cursor = open_idx->cursor;
  plan.param = load_param->parameter;
  plan.affinity = affinity;
  plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
  plan.key_collation_is_binary =
      program.symbol(idx_desc.index_columns[0].collation) == BinaryCollation().name();
  if (affinity == TypeAffinity::Text && !plan.key_collation_is_binary) {
    return false;
  }

  std::size_t loop_target_pc = first_check_pc;
  // Detect non-covering index-to-table lookup prologue:
  //   read_field idx -> r_rid
  //   open_read tbl
  //   seek_table_rowid tbl, r_rid
  //   jump -> body_pc
  //   check_index_range idx end->halt
  //   read_field idx -> r_rid
  //   seek_table_rowid tbl, r_rid
  // body_pc: ...
  if (pos + 7U < insns.size()) {
    const auto* rf_rid1 = std::get_if<ReadFieldInstruction>(&insns[pos]);
    const auto* open_tbl = std::get_if<OpenReadCursorInstruction>(&insns[pos + 1U]);
    const auto* seek_tbl1 = std::get_if<SeekTableRowIdInstruction>(&insns[pos + 2U]);
    const auto* jmp_body = std::get_if<JumpInstruction>(&insns[pos + 3U]);
    const auto* check2 = std::get_if<CheckIndexRangeInstruction>(&insns[pos + 4U]);
    const auto* rf_rid2 = std::get_if<ReadFieldInstruction>(&insns[pos + 5U]);
    const auto* seek_tbl2 = std::get_if<SeekTableRowIdInstruction>(&insns[pos + 6U]);
    if (rf_rid1 != nullptr && open_tbl != nullptr && seek_tbl1 != nullptr && jmp_body != nullptr &&
        check2 != nullptr && rf_rid2 != nullptr && seek_tbl2 != nullptr &&
        rf_rid1->cursor == open_idx->cursor && !rf_rid1->missing_value_affinity.has_value() &&
        rf_rid1->field.value() < idx_desc.fields.size() && open_tbl->cursor != open_idx->cursor &&
        program.cursor(open_tbl->cursor).storage == CursorStorageKind::RowIdTable &&
        seek_tbl1->cursor == open_tbl->cursor && seek_tbl1->key == rf_rid1->output &&
        jmp_body->target.value() == pos + 7U && check2->cursor == open_idx->cursor &&
        check2->mode == IndexRangeEndMode::Inclusive && check2->key_count == 1U &&
        check2->first_key == key_reg && EndsWithCloseAndHalt(insns, check2->end_target.value()) &&
        rf_rid2->cursor == open_idx->cursor && !rf_rid2->missing_value_affinity.has_value() &&
        rf_rid2->field == rf_rid1->field && seek_tbl2->cursor == open_tbl->cursor &&
        seek_tbl2->key == rf_rid2->output) {
      const CursorFieldSource& rid_src = idx_desc.fields[rf_rid1->field.value()];
      if (rid_src.kind != CursorFieldSourceKind::RecordField ||
          rid_src.record_field > kMaxInlineFieldIndex ||
          rid_src.missing_value_kind != MissingFieldValueKind::Null) {
        return false;
      }
      plan.has_table_cursor = true;
      plan.table_cursor = open_tbl->cursor;
      plan.index_rowid_field = rid_src.record_field;
      loop_target_pc = pos + 4U;
      pos += 7U;
    }
  }

  struct IndexReadEntry {
    RegisterId reg{0};
    FastReadColumn col{};
    bool from_index = false;
    bool real_affinity = false;
  };
  std::array<IndexReadEntry, kMaxFastReadCols> reads{};
  std::uint8_t read_count = 0U;
  while (pos < insns.size()) {
    if (const auto* ra = std::get_if<RealAffinityInstruction>(&insns[pos]);
        ra != nullptr && ra->input == ra->output) {
      bool matched = false;
      for (std::uint8_t i = 0U; i < read_count; ++i) {
        if (reads[i].reg == ra->input) {
          reads[i].real_affinity = true;
          matched = true;
          break;
        }
      }
      if (!matched) {
        break;
      }
      ++pos;
      continue;
    }
    RegisterId out_reg{0};
    bool from_index = false;
    std::optional<FastReadColumn> src;
    if (plan.has_table_cursor) {
      src = TryDecodeReadSource(program, plan.table_cursor, insns[pos], out_reg);
    }
    if (!src.has_value()) {
      src = TryDecodeReadSource(program, plan.index_cursor, insns[pos], out_reg);
      from_index = true;
    }
    if (!src.has_value()) {
      break;
    }
    if (read_count >= kMaxFastReadCols) {
      return false;
    }
    reads[read_count++] = IndexReadEntry{
        .reg = out_reg,
        .col = *src,
        .from_index = from_index,
        .real_affinity = false,
    };
    ++pos;
  }
  if (read_count == 0U || pos + 2U >= insns.size()) {
    return false;
  }
  const auto* rr = std::get_if<ResultRowInstruction>(&insns[pos]);
  const auto* nxt = std::get_if<NextInstruction>(&insns[pos + 1U]);
  if (rr == nullptr || nxt == nullptr || rr->count != read_count ||
      nxt->cursor != plan.index_cursor || nxt->next_target.value() != loop_target_pc ||
      !EndsWithCloseAndHalt(insns, pos + 2U)) {
    return false;
  }
  plan.result_first = rr->first;
  plan.output_count = read_count;
  std::array<bool, kMaxFastReadCols> filled{};
  for (std::uint8_t i = 0U; i < read_count; ++i) {
    const std::uint32_t reg_val = reads[i].reg.value();
    if (reg_val < rr->first.value() || reg_val >= rr->first.value() + read_count) {
      return false;
    }
    const std::uint32_t slot = reg_val - rr->first.value();
    if (filled[slot]) {
      return false;
    }
    filled[slot] = true;
    plan.output_cols[slot] = reads[i].col;
    plan.output_from_index[slot] = reads[i].from_index;
    if (reads[i].real_affinity) {
      plan.real_affinity_mask |= static_cast<std::uint8_t>(1U << slot);
    }
  }
  out.kind = FastKernelKind::PeekIndexPointLookup;
  out.entry_pc = 0U;
  out.peek_index_point = plan;
  return true;
}

[[nodiscard]] bool TryAnalyzePeekIndexRangeTableAgg(const BytecodeProgram& program,
                                                    std::span<const RuntimeAggregate> aggregates,
                                                    VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (!program.write_cursors().empty()) {
    return false;
  }
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = std::get_if<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc + 4U > next_idx) {
      continue;
    }
    const ReadCursorDescriptor& idx_desc = program.cursor(next->cursor);
    if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty()) {
      continue;
    }
    const auto* rng = std::get_if<CheckIndexRangeInstruction>(&insns[loop_pc]);
    const auto* rf_rid = std::get_if<ReadFieldInstruction>(&insns[loop_pc + 1U]);
    const auto* seek_tbl = std::get_if<SeekTableRowIdInstruction>(&insns[loop_pc + 2U]);
    if (rng == nullptr || rf_rid == nullptr || seek_tbl == nullptr) {
      continue;
    }
    if (rng->cursor != next->cursor || (rng->key_count != 1U && rng->key_count != 2U) ||
        idx_desc.index_columns.size() < rng->key_count || rf_rid->cursor != next->cursor ||
        rf_rid->missing_value_affinity.has_value() ||
        rf_rid->field.value() >= idx_desc.fields.size() || seek_tbl->cursor == next->cursor ||
        program.cursor(seek_tbl->cursor).storage != CursorStorageKind::RowIdTable ||
        seek_tbl->key != rf_rid->output) {
      continue;
    }
    const CursorFieldSource& rid_src = idx_desc.fields[rf_rid->field.value()];
    if (rid_src.kind != CursorFieldSourceKind::RecordField ||
        rid_src.record_field > kMaxInlineFieldIndex ||
        rid_src.missing_value_kind != MissingFieldValueKind::Null) {
      continue;
    }

    PeekIndexRangeTableAggPlan plan{};
    plan.index_cursor = next->cursor;
    plan.table_cursor = seek_tbl->cursor;
    plan.loop_pc = loop_pc;
    plan.next_pc = static_cast<std::uint32_t>(next_idx);
    plan.range_mode = rng->mode;
    plan.range_key_reg = rng->first_key;
    plan.range_key_count = static_cast<std::uint8_t>(rng->key_count);
    plan.range_exit_pc = rng->end_target.value();
    plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
    if (rng->key_count == 2U) {
      plan.index_descending2 = idx_desc.index_columns[1].order == BytecodeSortOrder::Descending;
    }
    plan.index_rowid_field = rid_src.record_field;

    struct RegSlotEntry {
      RegisterId reg{0};
      std::uint8_t slot = 0U;
    };
    std::array<RegSlotEntry, kMaxFastReadCols> reg_slots{};
    std::uint8_t reg_slot_count = 0U;
    bool ok = true;
    for (std::size_t pos = loop_pc + 3U; pos < next_idx; ++pos) {
      RegisterId out_reg{0};
      if (const auto src = TryDecodeReadSource(program, plan.table_cursor, insns[pos], out_reg);
          src.has_value()) {
        const std::uint8_t slot = FindOrAddReadCol(plan.read_cols, plan.read_col_count, *src);
        if (slot >= kMaxFastReadCols || out_reg == plan.range_key_reg) {
          ok = false;
          break;
        }
        bool updated = false;
        for (std::uint8_t i = 0U; i < reg_slot_count; ++i) {
          if (reg_slots[i].reg == out_reg) {
            reg_slots[i].slot = slot;
            updated = true;
            break;
          }
        }
        if (!updated) {
          if (reg_slot_count >= kMaxFastReadCols) {
            ok = false;
            break;
          }
          reg_slots[reg_slot_count++] = RegSlotEntry{.reg = out_reg, .slot = slot};
        }
        continue;
      }
      if (const auto* sa = std::get_if<StepAggregateInstruction>(&insns[pos]); sa != nullptr) {
        if (sa->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          ok = false;
          break;
        }
        const std::uint32_t agg_idx = sa->aggregate.value();
        const auto& desc = program.aggregate(sa->aggregate);
        const BuiltinAggregateKind kind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(kind) || desc.argument_count > 1U) {
          ok = false;
          break;
        }
        FastGlobalAggOp op{};
        op.aggregate_index = agg_idx;
        op.kind = kind;
        op.has_argument = desc.argument_count == 1U;
        if (op.has_argument) {
          bool found = false;
          for (std::uint8_t i = 0U; i < reg_slot_count; ++i) {
            if (reg_slots[i].reg == sa->first_argument) {
              op.read_col_slot = reg_slots[i].slot;
              found = true;
              break;
            }
          }
          if (!found) {
            ok = false;
            break;
          }
        }
        plan.aggs[plan.agg_count++] = op;
        continue;
      }
      ok = false;
      break;
    }
    if (!ok || plan.agg_count == 0U) {
      continue;
    }
    out.kind = FastKernelKind::PeekIndexRangeTableAgg;
    out.entry_pc = plan.loop_pc;
    out.peek_range_table_agg = plan;
    return true;
  }
  return false;
}

struct JoinRegOrigin {
  enum class Kind : std::uint8_t {
    None = 0,
    Col = 1,
    Binary = 2,
  };
  Kind kind = Kind::None;
  bool lhs_is_outer = false;
  bool rhs_is_outer = false;
  BinaryOperation binary_op = BinaryOperation::Add;
  FastReadColumn lhs_col{};
  FastReadColumn rhs_col{};
};

[[nodiscard]] bool TryAnalyzePeekIndexNestedLoopJoinAgg(
    const BytecodeProgram& program, std::span<const RuntimeAggregate> aggregates,
    VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (!program.write_cursors().empty()) {
    return false;
  }
  for (std::size_t outer_next_idx = 0U; outer_next_idx < insns.size(); ++outer_next_idx) {
    const auto* outer_next = std::get_if<NextInstruction>(&insns[outer_next_idx]);
    if (outer_next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = outer_next->next_target.value();
    if (loop_pc + 8U > outer_next_idx) {
      continue;
    }
    const CursorId outer_cursor = outer_next->cursor;
    if (program.cursor(outer_cursor).storage != CursorStorageKind::RowIdTable) {
      continue;
    }

    // Parse outer key read + null skip + optional copy/affinity + seek_index.
    std::size_t pos = loop_pc;
    RegisterId outer_key_reg{0};
    const auto outer_key_col =
        TryDecodeReadSource(program, outer_cursor, insns[pos], outer_key_reg);
    if (!outer_key_col.has_value()) {
      continue;
    }
    ++pos;
    const auto* jump_null = std::get_if<JumpIfInstruction>(&insns[pos]);
    if (jump_null == nullptr || jump_null->condition != JumpCondition::IfNull ||
        jump_null->input != outer_key_reg || jump_null->target.value() != outer_next_idx) {
      continue;
    }
    ++pos;
    RegisterId key_reg = outer_key_reg;
    TypeAffinity key_affinity = TypeAffinity::None;
    if (pos < outer_next_idx) {
      if (const auto* cp = std::get_if<CopyInstruction>(&insns[pos]);
          cp != nullptr && cp->input == key_reg) {
        key_reg = cp->output;
        ++pos;
      }
    }
    if (pos < outer_next_idx) {
      if (const auto* aff = std::get_if<ApplyAffinityInstruction>(&insns[pos]);
          aff != nullptr && aff->input == key_reg && aff->output == key_reg) {
        if (!IsIntPreservingAffinity(aff->affinity)) {
          continue;
        }
        key_affinity = aff->affinity;
        ++pos;
      }
    }
    if (pos + 4U >= outer_next_idx) {
      continue;
    }
    const auto* seek_idx = std::get_if<SeekIndexInstruction>(&insns[pos]);
    if (seek_idx == nullptr || seek_idx->cursor == outer_cursor ||
        seek_idx->mode != IndexSeekMode::GreaterOrEqual || seek_idx->key_count != 1U ||
        seek_idx->first_key != key_reg || seek_idx->missing_target.value() != outer_next_idx) {
      continue;
    }
    const CursorId index_cursor = seek_idx->cursor;
    const ReadCursorDescriptor& idx_desc = program.cursor(index_cursor);
    if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty()) {
      continue;
    }
    ++pos;
    const std::size_t inner_loop_pc = pos;
    const auto* check_rng = std::get_if<CheckIndexRangeInstruction>(&insns[pos]);
    if (check_rng == nullptr || check_rng->cursor != index_cursor ||
        check_rng->mode != IndexRangeEndMode::Inclusive || check_rng->key_count != 1U ||
        check_rng->first_key != key_reg) {
      continue;
    }
    const std::size_t end_target = check_rng->end_target.value();
    if (end_target != outer_next_idx) {
      if (end_target + 1U != outer_next_idx) {
        continue;
      }
      const auto* nr_end = std::get_if<NullRowInstruction>(&insns[end_target]);
      if (nr_end == nullptr || nr_end->cursor != index_cursor || nr_end->enabled) {
        continue;
      }
    }
    ++pos;
    const auto* rf_rid = std::get_if<ReadFieldInstruction>(&insns[pos]);
    const auto* seek_tbl = std::get_if<SeekTableRowIdInstruction>(&insns[pos + 1U]);
    if (rf_rid == nullptr || seek_tbl == nullptr || rf_rid->cursor != index_cursor ||
        rf_rid->missing_value_affinity.has_value() ||
        rf_rid->field.value() >= idx_desc.fields.size() || seek_tbl->cursor == outer_cursor ||
        seek_tbl->cursor == index_cursor ||
        program.cursor(seek_tbl->cursor).storage != CursorStorageKind::RowIdTable ||
        seek_tbl->key != rf_rid->output) {
      continue;
    }
    const CursorFieldSource& rid_src = idx_desc.fields[rf_rid->field.value()];
    if (rid_src.kind != CursorFieldSourceKind::RecordField ||
        rid_src.record_field > kMaxInlineFieldIndex ||
        rid_src.missing_value_kind != MissingFieldValueKind::Null) {
      continue;
    }
    const CursorId table_cursor = seek_tbl->cursor;
    pos += 2U;

    // Locate inner NextInstruction(index_cursor -> inner_loop_pc) before outer_next_idx.
    std::size_t inner_next_idx = outer_next_idx;
    for (std::size_t k = pos; k < outer_next_idx; ++k) {
      if (const auto* inxt = std::get_if<NextInstruction>(&insns[k]);
          inxt != nullptr && inxt->cursor == index_cursor &&
          inxt->next_target.value() == inner_loop_pc) {
        inner_next_idx = k;
        break;
      }
    }
    if (inner_next_idx >= outer_next_idx) {
      continue;
    }
    // Verify tail between inner_next_idx + 1 and outer_next_idx contains only jump->outer_next_idx
    // and optional NullRow(index_cursor, false).
    bool tail_ok = true;
    for (std::size_t k = inner_next_idx + 1U; k < outer_next_idx; ++k) {
      if (const auto* jmp = std::get_if<JumpInstruction>(&insns[k]);
          jmp != nullptr && jmp->target.value() == outer_next_idx) {
        continue;
      }
      if (const auto* nr = std::get_if<NullRowInstruction>(&insns[k]);
          nr != nullptr && nr->cursor == index_cursor && !nr->enabled) {
        continue;
      }
      tail_ok = false;
      break;
    }
    if (!tail_ok) {
      continue;
    }

    PeekIndexNestedLoopJoinAggPlan plan{};
    plan.outer_cursor = outer_cursor;
    plan.index_cursor = index_cursor;
    plan.table_cursor = table_cursor;
    plan.loop_pc = loop_pc;
    plan.outer_next_pc = static_cast<std::uint32_t>(outer_next_idx);
    plan.outer_key_col = *outer_key_col;
    plan.key_affinity = key_affinity;
    plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
    plan.index_rowid_field = rid_src.record_field;

    std::array<JoinRegOrigin, kMaxTrackedJoinRegs> origins{};
    bool body_ok = true;
    for (std::size_t k = pos; k < inner_next_idx; ++k) {
      RegisterId out_reg{0};
      if (const auto src = TryDecodeReadSource(program, outer_cursor, insns[k], out_reg);
          src.has_value()) {
        if (out_reg == key_reg || out_reg.value() >= kMaxTrackedJoinRegs) {
          body_ok = false;
          break;
        }
        origins[out_reg.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::Col,
            .lhs_is_outer = true,
            .lhs_col = *src,
        };
        continue;
      }
      if (const auto src = TryDecodeReadSource(program, table_cursor, insns[k], out_reg);
          src.has_value()) {
        if (out_reg == key_reg || out_reg.value() >= kMaxTrackedJoinRegs) {
          body_ok = false;
          break;
        }
        origins[out_reg.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::Col,
            .lhs_is_outer = false,
            .lhs_col = *src,
        };
        continue;
      }
      if (const auto* bin = std::get_if<BinaryInstruction>(&insns[k]); bin != nullptr) {
        if (!IsSupportedIntBinaryOp(bin->operation) || bin->output == key_reg ||
            bin->output.value() >= kMaxTrackedJoinRegs ||
            bin->left.value() >= kMaxTrackedJoinRegs || bin->right.value() >= kMaxTrackedJoinRegs) {
          body_ok = false;
          break;
        }
        const JoinRegOrigin& lo = origins[bin->left.value()];
        const JoinRegOrigin& ro = origins[bin->right.value()];
        if (lo.kind != JoinRegOrigin::Kind::Col || ro.kind != JoinRegOrigin::Kind::Col) {
          body_ok = false;
          break;
        }
        origins[bin->output.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::Binary,
            .lhs_is_outer = lo.lhs_is_outer,
            .rhs_is_outer = ro.lhs_is_outer,
            .binary_op = bin->operation,
            .lhs_col = lo.lhs_col,
            .rhs_col = ro.lhs_col,
        };
        continue;
      }
      if (const auto* sa = std::get_if<StepAggregateInstruction>(&insns[k]); sa != nullptr) {
        if (sa->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          body_ok = false;
          break;
        }
        const std::uint32_t agg_idx = sa->aggregate.value();
        const auto& desc = program.aggregate(sa->aggregate);
        const BuiltinAggregateKind kind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(kind) || desc.argument_count > 1U) {
          body_ok = false;
          break;
        }
        JoinAggTerm term{};
        term.aggregate_index = agg_idx;
        term.kind = kind;
        term.has_argument = desc.argument_count == 1U;
        if (term.has_argument) {
          if (sa->first_argument.value() >= kMaxTrackedJoinRegs) {
            body_ok = false;
            break;
          }
          const JoinRegOrigin& src = origins[sa->first_argument.value()];
          if (src.kind == JoinRegOrigin::Kind::Col) {
            term.is_binary = false;
            term.lhs_is_outer = src.lhs_is_outer;
            term.lhs_col = src.lhs_col;
          } else if (src.kind == JoinRegOrigin::Kind::Binary) {
            term.is_binary = true;
            term.binary_op = src.binary_op;
            term.lhs_is_outer = src.lhs_is_outer;
            term.rhs_is_outer = src.rhs_is_outer;
            term.lhs_col = src.lhs_col;
            term.rhs_col = src.rhs_col;
          } else {
            body_ok = false;
            break;
          }
        }
        plan.aggs[plan.agg_count++] = term;
        continue;
      }
      if (const auto* nr = std::get_if<NullRowInstruction>(&insns[k]);
          nr != nullptr && nr->cursor == table_cursor && !nr->enabled) {
        continue;
      }
      body_ok = false;
      break;
    }
    if (!body_ok || plan.agg_count == 0U) {
      continue;
    }
    out.kind = FastKernelKind::PeekIndexNestedLoopJoinAgg;
    out.entry_pc = plan.loop_pc;
    out.peek_join_agg = plan;
    return true;
  }
  return false;
}

[[nodiscard]] inline bool StepFastAggValue(BuiltinAggregateKind kind, bool has_argument,
                                           FastRecordScalarKind val_kind, std::int64_t val,
                                           FastAggregateAccum& acc) noexcept {
  const bool is_null =
      val_kind == FastRecordScalarKind::Null || val_kind == FastRecordScalarKind::Missing;
  switch (kind) {
    case BuiltinAggregateKind::Count:
      if (has_argument) {
        if (val_kind == FastRecordScalarKind::Fallback) {
          return false;
        }
        if (is_null) {
          acc.active = true;
          return true;
        }
      }
      if (acc.count == std::numeric_limits<std::int64_t>::max()) {
        return false;
      }
      ++acc.count;
      acc.active = true;
      return true;
    case BuiltinAggregateKind::Sum:
    case BuiltinAggregateKind::Total:
    case BuiltinAggregateKind::Average:
      acc.active = true;
      if (is_null) {
        return true;
      }
      if (val_kind != FastRecordScalarKind::Integer ||
          acc.count == std::numeric_limits<std::int64_t>::max()) {
        return false;
      }
      if (const auto sum = CheckedAdd(acc.value, val); sum.has_value()) {
        acc.value = *sum;
        ++acc.count;
        return true;
      }
      return false;
    case BuiltinAggregateKind::Minimum:
      acc.active = true;
      if (is_null) {
        return true;
      }
      if (val_kind != FastRecordScalarKind::Integer) {
        return false;
      }
      if (!acc.has_value || val < acc.value) {
        acc.value = val;
        acc.has_value = true;
      }
      return true;
    case BuiltinAggregateKind::Maximum:
      acc.active = true;
      if (is_null) {
        return true;
      }
      if (val_kind != FastRecordScalarKind::Integer) {
        return false;
      }
      if (!acc.has_value || val > acc.value) {
        acc.value = val;
        acc.has_value = true;
      }
      return true;
    case BuiltinAggregateKind::Other:
      return false;
  }
  return false;
}

enum class IndexPointMatchStatus : std::uint8_t {
  Fallback = 0,
  NotFound = 1,
  FoundUnique = 2,
  FoundMulti = 3,
};

struct IndexMultiLeafSpan {
  std::optional<BtreePageView> leaf;
  std::size_t first_index = 0U;
  std::size_t match_count = 0U;
};

inline constexpr std::size_t kMaxFastIndexMultiRows = 64U;

[[nodiscard]] IndexPointMatchStatus TrySeekIndexPointBoundary(
    const Pager& pager, BtreePageGeometry geom, const BtreePageView& idx_root, std::int64_t target,
    bool descending, bool allow_format4, ByteView& idx_payload_out) noexcept {
  PeekIndexScanner scanner{};
  const PeekIndexStatus seek_st =
      scanner.SeekGeFromRoot(pager, geom, idx_root, target, descending, allow_format4);
  if (seek_st == PeekIndexStatus::Fallback) {
    return IndexPointMatchStatus::Fallback;
  }
  if (seek_st == PeekIndexStatus::Eof) {
    return IndexPointMatchStatus::NotFound;
  }
  if (!scanner.TryDecodeCurrentPayload(idx_payload_out)) {
    return IndexPointMatchStatus::Fallback;
  }
  const FastRecordScalar key0 = TryReadInlineRecordField(idx_payload_out, 0U, allow_format4);
  if (key0.kind != FastRecordScalarKind::Integer) {
    return IndexPointMatchStatus::Fallback;
  }
  if (key0.integer_value != target) {
    return IndexPointMatchStatus::NotFound;
  }
  const PeekIndexStatus next_st = scanner.Next();
  if (next_st == PeekIndexStatus::Fallback) {
    return IndexPointMatchStatus::Fallback;
  }
  if (next_st == PeekIndexStatus::Ok) {
    ByteView next_payload{};
    if (!scanner.TryDecodeCurrentPayload(next_payload)) {
      return IndexPointMatchStatus::Fallback;
    }
    const FastRecordScalar next_key = TryReadInlineRecordField(next_payload, 0U, allow_format4);
    if (next_key.kind != FastRecordScalarKind::Integer || next_key.integer_value == target) {
      return IndexPointMatchStatus::Fallback;
    }
  }
  return IndexPointMatchStatus::FoundUnique;
}

[[nodiscard]] IndexPointMatchStatus TrySeekIndexPointDirect(
    Pager& pager, BtreePageGeometry geom, const BtreePageView& idx_root,
    const PageFrame* idx_root_frame, std::int64_t target, bool descending, bool allow_format4,
    ByteView& idx_payload_out, IndexMultiLeafSpan* multi_out = nullptr,
    std::optional<ReadPagePin>* miss_pin = nullptr,
    std::optional<Error>* load_error = nullptr) noexcept {
  const IndexInt64ProbeOptions probe{
      .target = target,
      .prefix_bias = 1,
      .descending = descending,
      .allow_const_ints = allow_format4,
  };
  BtreePageView cur = idx_root;
  const PageFrame* cur_frame = idx_root_frame;
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!TrySearchIndexWithPivotHint(cur_frame, cur, probe, search)) {
      return IndexPointMatchStatus::Fallback;
    }
    if (cur.is_leaf()) {
      const std::size_t leaf_idx = search.insertion_index;
      if (leaf_idx >= cur.cell_count()) [[unlikely]] {
        if (miss_pin != nullptr && miss_pin->has_value()) {
          return IndexPointMatchStatus::Fallback;
        }
        return TrySeekIndexPointBoundary(pager, geom, idx_root, target, descending, allow_format4,
                                         idx_payload_out);
      }
      if (!cur.TryDecodeLeafLocalCell(leaf_idx, idx_payload_out)) {
        return IndexPointMatchStatus::Fallback;
      }
      const FastRecordScalar key0 = TryReadInlineRecordField(idx_payload_out, 0U, allow_format4);
      if (key0.kind != FastRecordScalarKind::Integer) {
        return IndexPointMatchStatus::Fallback;
      }
      if (key0.integer_value != target) {
        return IndexPointMatchStatus::NotFound;
      }
      if (leaf_idx + 1U < cur.cell_count()) [[likely]] {
        ByteView next_payload{};
        if (!cur.TryDecodeLeafLocalCell(leaf_idx + 1U, next_payload)) {
          return IndexPointMatchStatus::Fallback;
        }
        const FastRecordScalar next_key = TryReadInlineRecordField(next_payload, 0U, allow_format4);
        if (next_key.kind != FastRecordScalarKind::Integer) {
          return IndexPointMatchStatus::Fallback;
        }
        if (next_key.integer_value != target) {
          return IndexPointMatchStatus::FoundUnique;
        }
        if (multi_out == nullptr) {
          return IndexPointMatchStatus::Fallback;
        }
        std::size_t end_idx = leaf_idx + 2U;
        while (end_idx < cur.cell_count() && (end_idx - leaf_idx) <= kMaxFastIndexMultiRows) {
          ByteView scan_payload{};
          if (!cur.TryDecodeLeafLocalCell(end_idx, scan_payload)) {
            return IndexPointMatchStatus::Fallback;
          }
          const FastRecordScalar sk = TryReadInlineRecordField(scan_payload, 0U, allow_format4);
          if (sk.kind != FastRecordScalarKind::Integer) {
            return IndexPointMatchStatus::Fallback;
          }
          if (sk.integer_value != target) {
            multi_out->leaf.emplace(cur);
            multi_out->first_index = leaf_idx;
            multi_out->match_count = end_idx - leaf_idx;
            return IndexPointMatchStatus::FoundMulti;
          }
          ++end_idx;
        }
        return IndexPointMatchStatus::Fallback;
      }
      if (miss_pin != nullptr && miss_pin->has_value()) {
        return IndexPointMatchStatus::Fallback;
      }
      return TrySeekIndexPointBoundary(pager, geom, idx_root, target, descending, allow_format4,
                                       idx_payload_out);
    }
    ++depth;
    if (depth >= kMaxPeekDepth) [[unlikely]] {
      return IndexPointMatchStatus::Fallback;
    }
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return IndexPointMatchStatus::Fallback;
    }
    BtreePageView child_view = cur;
    const PageFrame* child_frame = nullptr;
    const bool loaded = (miss_pin != nullptr && load_error != nullptr)
                            ? TryPeekOrLoadPageView(pager, child, geom, child_view, *miss_pin,
                                                    *load_error, &child_frame)
                            : TryPeekPageView(pager, child, geom, child_view, &child_frame);
    if (!loaded || child_view.is_table() || child_view.cell_count() == 0U) {
      return IndexPointMatchStatus::Fallback;
    }
    cur = child_view;
    cur_frame = child_frame;
  }
}

[[nodiscard]] inline std::uint64_t LoadTextBe8ZeroPad(std::string_view sv,
                                                      std::size_t off) noexcept {
  if (off >= sv.size()) [[unlikely]] {
    return 0U;
  }
  const std::size_t rem = sv.size() - off;
  std::uint64_t w = 0U;
  if (rem >= 8U) [[likely]] {
    std::memcpy(&w, sv.data() + off, 8U);
  } else {
    const char* const p = sv.data() + off;
    for (std::size_t i = 0U; i < rem; ++i) {
      w |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << ((7U - i) * 8U);
    }
    return w;
  }
  if constexpr (std::endian::native == std::endian::little) {
    w = std::byteswap(w);
  }
  return w;
}

[[nodiscard]] inline bool FastTextEqual(std::string_view a, std::string_view b) noexcept {
  const std::size_t n = a.size();
  if (n != b.size()) {
    return false;
  }
  const char* pa = a.data();
  const char* pb = b.data();
  std::size_t i = 0U;
  while (i + 8U <= n) {
    std::uint64_t wa = 0U;
    std::uint64_t wb = 0U;
    std::memcpy(&wa, pa + i, 8U);
    std::memcpy(&wb, pb + i, 8U);
    if (wa != wb) {
      return false;
    }
    i += 8U;
  }
  if (i + 4U <= n) {
    std::uint32_t wa = 0U;
    std::uint32_t wb = 0U;
    std::memcpy(&wa, pa + i, 4U);
    std::memcpy(&wb, pb + i, 4U);
    if (wa != wb) {
      return false;
    }
    i += 4U;
  }
  while (i < n) {
    if (pa[i] != pb[i]) {
      return false;
    }
    ++i;
  }
  return true;
}

[[nodiscard]] bool TryBuildAndSearchIndexTextPivotsCold(const PageFrame& frame,
                                                        const BtreePageView& cur,
                                                        IndexTextProbeOptions probe,
                                                        std::uint64_t pkey,
                                                        BtreePageSearchResult& result) noexcept {
  PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
  const auto n = static_cast<std::uint16_t>(cur.cell_count());
  if (hint.key == pkey && hint.cell_count == n && hint.state == 1U) {
    IndexTextPivotBuildResult built{};
    if (cur.TryBuildIndexTextPivots(probe.allow_const_ints, probe.descending, built)) {
      hint.prefix_len = built.prefix_len;
      hint.prefix_word = built.prefix_word;
      hint.pivots = built.pivots;
      hint.state = 4U;
    } else {
      hint.state = 3U;
    }
  } else {
    hint.key = pkey;
    hint.cell_count = n;
    hint.state = 1U;
  }
  return cur.TrySearchIndexTextBinary(probe, result);
}

[[nodiscard]] inline bool TrySearchIndexTextWithPivotHint(const PageFrame* frame,
                                                          const BtreePageView& cur,
                                                          IndexTextProbeOptions probe,
                                                          BtreePageSearchResult& result) noexcept {
  const auto n = static_cast<std::uint32_t>(cur.cell_count());
  if (frame != nullptr && n >= 16U && probe.prefix_bias > 0) [[likely]] {
    const std::uint64_t pkey = frame->header_hint().key ^ 0xA24BAED4963EE407ULL ^
                               (probe.allow_const_ints ? 0x9E3779B97F4A7C15ULL : 0ULL) ^
                               (probe.descending ? 0x517CC1B727220A95ULL : 0ULL);
    const PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
    if (hint.state == 4U && hint.key == pkey && hint.cell_count == n) [[likely]] {
      const std::uint8_t plen = hint.prefix_len;
      if (plen > 0U) {
        if (probe.target.size() < plen) [[unlikely]] {
          return cur.TrySearchIndexTextBinary(probe, result);
        }
        const std::uint64_t tpref = LoadTextBe8ZeroPad(probe.target, 0U) >> ((8U - plen) * 8U);
        if (tpref != hint.prefix_word) {
          const bool before_first =
              !probe.descending ? (tpref < hint.prefix_word) : (tpref > hint.prefix_word);
          if (before_first) {
            result =
                BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
          } else {
            result =
                BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
          }
          return true;
        }
      }
      const std::uint64_t tw = LoadTextBe8ZeroPad(probe.target, plen);
      const std::int64_t* const pv = hint.pivots.data();
      static constexpr std::array<std::uint8_t, 15> kEytzRank = {8, 4, 12, 2, 6,  10, 14, 1,
                                                                 3, 5, 7,  9, 11, 13, 15};
      std::uint32_t lo = 0U;
      std::uint32_t hi = n;
      std::uint32_t j = 0U;
      for (int level = 0; level < 4; ++level) {
        const auto pw = std::bit_cast<std::uint64_t>(pv[j]);
        if (tw == pw) {
          break;
        }
        const std::uint32_t p_idx = (static_cast<std::uint32_t>(kEytzRank[j]) * n) >> 4U;
        const bool go_right = !probe.descending ? (tw > pw) : (tw < pw);
        if (go_right) {
          lo = p_idx + 1U;
          j = j * 2U + 2U;
        } else {
          hi = p_idx;
          j = j * 2U + 1U;
        }
      }
      return cur.TrySearchIndexTextBinaryRange(probe, lo, hi, result);
    }
    if (hint.state != 3U || hint.key != pkey) [[unlikely]] {
      return TryBuildAndSearchIndexTextPivotsCold(*frame, cur, probe, pkey, result);
    }
  }
  return cur.TrySearchIndexTextBinary(probe, result);
}

[[nodiscard]] IndexPointMatchStatus TrySeekIndexTextPointDirect(
    Pager& pager, BtreePageGeometry geom, const BtreePageView& idx_root,
    const PageFrame* idx_root_frame, std::string_view target, bool descending, bool allow_format4,
    ByteView& idx_payload_out, IndexMultiLeafSpan* multi_out = nullptr,
    std::optional<ReadPagePin>* miss_pin = nullptr,
    std::optional<Error>* load_error = nullptr) noexcept {
  const IndexTextProbeOptions probe{
      .target = target,
      .prefix_bias = 1,
      .descending = descending,
      .allow_const_ints = allow_format4,
  };
  BtreePageView cur = idx_root;
  const PageFrame* cur_frame = idx_root_frame;
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!TrySearchIndexTextWithPivotHint(cur_frame, cur, probe, search)) {
      return IndexPointMatchStatus::Fallback;
    }
    if (cur.is_leaf()) {
      const std::size_t leaf_idx = search.insertion_index;
      if (leaf_idx >= cur.cell_count()) [[unlikely]] {
        return IndexPointMatchStatus::Fallback;
      }
      if (!cur.TryDecodeLeafLocalCell(leaf_idx, idx_payload_out)) {
        return IndexPointMatchStatus::Fallback;
      }
      const auto extract_key0 = [&](ByteView payload, std::string_view& sv_out,
                                    bool& is_text) noexcept -> bool {
        const std::size_t psz = payload.size();
        const std::byte* const p = payload.data();
        if (psz >= 3U) [[likely]] {
          const auto hdr = std::to_integer<std::uint8_t>(p[0]);
          const auto st0 = std::to_integer<std::uint8_t>(p[1]);
          if (hdr >= 2U && hdr < 0x80U && hdr <= psz && st0 >= 13U && st0 < 0x80U &&
              (st0 & 1U) == 1U) [[likely]] {
            const auto tlen = static_cast<std::size_t>((st0 - 13U) >> 1U);
            if (tlen <= psz - hdr) [[likely]] {
              sv_out = std::string_view{reinterpret_cast<const char*>(p + hdr), tlen};
              is_text = true;
              return true;
            }
          }
        }
        const FastRecordScalar k0 = TryReadInlineRecordField(payload, 0U, allow_format4);
        if (k0.kind == FastRecordScalarKind::Fallback) {
          return false;
        }
        if (k0.kind != FastRecordScalarKind::Text) {
          is_text = false;
          return true;
        }
        sv_out = std::string_view{reinterpret_cast<const char*>(k0.bytes_value.data()),
                                  k0.bytes_value.size()};
        is_text = true;
        return true;
      };
      std::string_view key0_sv{};
      bool key0_is_text = false;
      if (!extract_key0(idx_payload_out, key0_sv, key0_is_text)) {
        return IndexPointMatchStatus::Fallback;
      }
      if (!key0_is_text || !FastTextEqual(key0_sv, target)) {
        return IndexPointMatchStatus::NotFound;
      }
      if (leaf_idx + 1U >= cur.cell_count()) [[unlikely]] {
        return IndexPointMatchStatus::Fallback;
      }
      ByteView next_payload{};
      if (!cur.TryDecodeLeafLocalCell(leaf_idx + 1U, next_payload)) {
        return IndexPointMatchStatus::Fallback;
      }
      std::string_view next_sv{};
      bool next_is_text = false;
      if (!extract_key0(next_payload, next_sv, next_is_text)) {
        return IndexPointMatchStatus::Fallback;
      }
      if (!next_is_text || !FastTextEqual(next_sv, target)) {
        return IndexPointMatchStatus::FoundUnique;
      }
      if (multi_out == nullptr) {
        return IndexPointMatchStatus::Fallback;
      }
      std::size_t end_idx = leaf_idx + 2U;
      while (end_idx < cur.cell_count() && (end_idx - leaf_idx) <= kMaxFastIndexMultiRows) {
        ByteView scan_payload{};
        if (!cur.TryDecodeLeafLocalCell(end_idx, scan_payload)) {
          return IndexPointMatchStatus::Fallback;
        }
        std::string_view scan_sv{};
        bool scan_is_text = false;
        if (!extract_key0(scan_payload, scan_sv, scan_is_text)) {
          return IndexPointMatchStatus::Fallback;
        }
        if (!scan_is_text || !FastTextEqual(scan_sv, target)) {
          multi_out->leaf.emplace(cur);
          multi_out->first_index = leaf_idx;
          multi_out->match_count = end_idx - leaf_idx;
          return IndexPointMatchStatus::FoundMulti;
        }
        ++end_idx;
      }
      return IndexPointMatchStatus::Fallback;
    }
    ++depth;
    if (depth >= kMaxPeekDepth) [[unlikely]] {
      return IndexPointMatchStatus::Fallback;
    }
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return IndexPointMatchStatus::Fallback;
    }
    BtreePageView child_view = cur;
    const PageFrame* child_frame = nullptr;
    const bool loaded = (miss_pin != nullptr && load_error != nullptr)
                            ? TryPeekOrLoadPageView(pager, child, geom, child_view, *miss_pin,
                                                    *load_error, &child_frame)
                            : TryPeekPageView(pager, child, geom, child_view, &child_frame);
    if (!loaded || child_view.is_table() || child_view.cell_count() == 0U) {
      return IndexPointMatchStatus::Fallback;
    }
    cur = child_view;
    cur_frame = child_frame;
  }
}

}  // namespace

bool Vm::Impl::TryAnalyzePointAndJoinKernels() noexcept {
  if (TryAnalyzePeekTablePointLookup(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzePeekIndexPointLookup(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzePeekCompositeIndexRangeAgg()) {
    return true;
  }
  if (TryAnalyzePeekOrderedIndexGroupBy()) {
    return true;
  }
  if (TryAnalyzePeekIndexNestedLoopJoinGroupBy()) {
    return true;
  }
  if (TryAnalyzePeekIndexNestedLoopJoinAgg(*program_, aggregates_, fast_kernels_)) {
    return true;
  }
  return TryAnalyzePeekIndexRangeTableAgg(*program_, aggregates_, fast_kernels_);
}

[[nodiscard]] bool Vm::Impl::TryRunZeroPinPointLookupFast(VmStep& step_out) noexcept {
  if (pager_ == nullptr ||
      !RefreshCachedPagerGeometry(*pager_, cached_geom_, cached_geom_page_size_,
                                  cached_geom_usable_size_)) {
    return false;
  }
  const BtreePageGeometry geom = cached_geom_;
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;

  if (fast_kernels_.kind == FastKernelKind::PeekTablePointLookup) {
    const PeekTablePointLookupPlan& plan = fast_kernels_.peek_table_point;
    const SqlValue& param = parameters_[plan.param.value()];
    if (param.type() == SqlValueType::Null) {
      executed_instruction_count_ += 4U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }
    if (param.type() != SqlValueType::Integer) {
      return false;
    }
    const PageNumber root_pg{program_->cursor(plan.cursor).root_page.value()};
    BtreePageView root_view = BtreePageView::FromCachedHeader(
        {}, root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
    std::optional<ReadPagePin> miss_pin;
    std::optional<Error> load_error;
    if (!TryPeekOrLoadPageView(*pager_, root_pg, geom, root_view, miss_pin, load_error)) {
      if (load_error.has_value()) {
        return FailFast(std::move(*load_error));
      }
      return false;
    }
    const std::int64_t rowid = SqlValueAccess::Integer(param);
    ByteView payload{};
    const PeekTableSeekStatus seek_status = PeekTableSeekRowidFromRoot(
        *pager_, geom, root_view, rowid, payload, nullptr, nullptr, pager_, &miss_pin, &load_error);
    if (seek_status == PeekTableSeekStatus::Fallback) {
      if (load_error.has_value()) {
        return FailFast(std::move(*load_error));
      }
      return false;
    }
    if (seek_status == PeekTableSeekStatus::NotFound) {
      executed_instruction_count_ += 4U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }
    std::array<FastRecordScalar, kMaxFastReadCols> decoded{};
    for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
      decoded[i] = ReadFastColumn(payload, rowid, true, plan.output_cols[i], allow_format4);
      if (!IsStorableFastScalar(decoded[i], limits_.maximum_value_bytes)) {
        return false;
      }
    }
    const std::uint32_t first = plan.result_first.value();
    for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
      const bool apply_real = (plan.real_affinity_mask & (1U << i)) != 0U;
      if (!StoreFastScalar(registers_[first + i], decoded[i], limits_.maximum_value_bytes,
                           apply_real)) {
        return false;
      }
    }
    executed_instruction_count_ += 5U + plan.output_count;
    row_first_ = first;
    row_count_ = plan.output_count;
    fast_stream_.kind = FastStreamKind::SingleRowDone;
    fast_stream_.single_row_first = first;
    fast_stream_.single_row_count = plan.output_count;
    execution_dirty_ = false;
    state_ = VmState::Row;
    step_out = VmStep::Row;
    return true;
  }

  if (fast_kernels_.kind == FastKernelKind::PeekIndexPointLookup) {
    const PeekIndexPointLookupPlan& plan = fast_kernels_.peek_index_point;
    const SqlValue& param = parameters_[plan.param.value()];
    if (param.type() == SqlValueType::Null) {
      executed_instruction_count_ += 3U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }
    const bool is_int_lookup =
        param.type() == SqlValueType::Integer && IsIntPreservingAffinity(plan.affinity);
    const bool is_text_lookup =
        param.type() == SqlValueType::Text && plan.key_collation_is_binary &&
        (plan.affinity == TypeAffinity::Text || plan.affinity == TypeAffinity::None);
    if (!is_int_lookup && !is_text_lookup) {
      return false;
    }
    const PageNumber idx_root_pg{program_->cursor(plan.index_cursor).root_page.value()};
    BtreePageView idx_root = BtreePageView::FromCachedHeader(
        {}, idx_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafIndex), 0U);
    const PageFrame* idx_root_frame = nullptr;
    std::optional<ReadPagePin> idx_miss_pin;
    std::optional<Error> load_error;
    if (!TryPeekOrLoadPageView(*pager_, idx_root_pg, geom, idx_root, idx_miss_pin, load_error,
                               &idx_root_frame) ||
        idx_root.is_table()) {
      if (load_error.has_value()) {
        return FailFast(std::move(*load_error));
      }
      return false;
    }
    if (idx_root.cell_count() == 0U) {
      if (!idx_root.is_leaf()) {
        return false;
      }
      executed_instruction_count_ += 7U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }
    ByteView idx_payload{};
    IndexMultiLeafSpan multi_span{};
    const IndexPointMatchStatus match_st =
        is_int_lookup ? TrySeekIndexPointDirect(*pager_, geom, idx_root, idx_root_frame,
                                                SqlValueAccess::Integer(param),
                                                plan.index_descending, allow_format4, idx_payload,
                                                &multi_span, &idx_miss_pin, &load_error)
                      : TrySeekIndexTextPointDirect(
                            *pager_, geom, idx_root, idx_root_frame,
                            SqlValueAccess::Text(param).bytes(), plan.index_descending,
                            allow_format4, idx_payload, &multi_span, &idx_miss_pin, &load_error);
    if (match_st == IndexPointMatchStatus::Fallback) {
      if (load_error.has_value()) {
        return FailFast(std::move(*load_error));
      }
      return false;
    }
    if (match_st == IndexPointMatchStatus::NotFound) {
      executed_instruction_count_ += 8U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }

    if (match_st == IndexPointMatchStatus::FoundMulti) {
      if (!multi_span.leaf.has_value() || multi_span.match_count < 2U) {
        return false;
      }
      // Strictly cache-hit zero-pin: never call ReadPage() inside FoundMulti so PageCache
      // eviction cannot invalidate multi_span.leaf or tbl_root.
      BtreePageView tbl_root = BtreePageView::FromCachedHeader(
          {}, PageNumber{1U}, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
      if (plan.has_table_cursor) {
        const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
        if (!TryPeekPageView(*pager_, tbl_root_pg, geom, tbl_root) || !tbl_root.is_table()) {
          return false;
        }
      }
      fast_stream_.Reset();
      try {
        fast_stream_.group_rows.resize(multi_span.match_count);
      } catch (...) {
        fast_stream_.Reset();
        return false;
      }
      const BtreePageView& leaf = *multi_span.leaf;
      for (std::size_t m = 0U; m < multi_span.match_count; ++m) {
        ByteView cur_idx_payload{};
        if (!leaf.TryDecodeLeafLocalCell(multi_span.first_index + m, cur_idx_payload)) {
          fast_stream_.Reset();
          return false;
        }
        std::int64_t rid_val = 0;
        ByteView cur_tbl_payload{};
        if (plan.has_table_cursor) {
          const FastRecordScalar rid =
              TryReadInlineRecordField(cur_idx_payload, plan.index_rowid_field, allow_format4);
          if (rid.kind != FastRecordScalarKind::Integer) {
            fast_stream_.Reset();
            return false;
          }
          rid_val = rid.integer_value;
          if (PeekTableSeekRowidFromRoot(*pager_, geom, tbl_root, rid_val, cur_tbl_payload) !=
              PeekTableSeekStatus::Found) {
            fast_stream_.Reset();
            return false;
          }
        }
        vm_detail::FastGroupRow& out_row = fast_stream_.group_rows[m];
        for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
          const FastRecordScalar sc =
              plan.output_from_index[i]
                  ? ReadFastColumn(cur_idx_payload, 0, false, plan.output_cols[i], allow_format4)
                  : ReadFastColumn(cur_tbl_payload, rid_val, true, plan.output_cols[i],
                                   allow_format4);
          const bool apply_real = (plan.real_affinity_mask & (1U << i)) != 0U;
          if (!vm_detail::StoreScalarToFastGroupValue(sc, apply_real, limits_.maximum_value_bytes,
                                                      fast_stream_.group_text_arena,
                                                      out_row.values[i])) {
            fast_stream_.Reset();
            return false;
          }
        }
      }
      const std::uint32_t first = plan.result_first.value();
      if (!vm_detail::PublishFastGroupRowToRegisters(fast_stream_.group_rows[0], plan.output_count,
                                                     fast_stream_.group_text_arena, registers_,
                                                     first)) {
        fast_stream_.Reset();
        return false;
      }
      fast_stream_.kind = FastStreamKind::GroupRows;
      fast_stream_.index = 1U;
      fast_stream_.group_result_first = first;
      fast_stream_.group_output_count = plan.output_count;
      executed_instruction_count_ += 8U + multi_span.match_count * (4U + plan.output_count);
      row_first_ = first;
      row_count_ = plan.output_count;
      state_ = VmState::Row;
      step_out = VmStep::Row;
      return true;
    }

    std::array<FastRecordScalar, kMaxFastReadCols> decoded{};
    for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
      if (plan.output_from_index[i]) {
        decoded[i] = ReadFastColumn(idx_payload, 0, false, plan.output_cols[i], allow_format4);
        if (!IsStorableFastScalar(decoded[i], limits_.maximum_value_bytes)) {
          return false;
        }
      }
    }

    std::int64_t rowid = 0;
    std::optional<ReadPagePin> tbl_miss_pin;
    if (plan.has_table_cursor) {
      const FastRecordScalar rid =
          TryReadInlineRecordField(idx_payload, plan.index_rowid_field, allow_format4);
      if (rid.kind != FastRecordScalarKind::Integer) {
        return false;
      }
      rowid = rid.integer_value;
      idx_miss_pin.reset();
      const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
      BtreePageView tbl_root = BtreePageView::FromCachedHeader(
          {}, tbl_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
      if (!TryPeekOrLoadPageView(*pager_, tbl_root_pg, geom, tbl_root, tbl_miss_pin, load_error)) {
        if (load_error.has_value()) {
          return FailFast(std::move(*load_error));
        }
        return false;
      }
      ByteView tbl_payload{};
      if (PeekTableSeekRowidFromRoot(*pager_, geom, tbl_root, rowid, tbl_payload, nullptr, nullptr,
                                     pager_, &tbl_miss_pin,
                                     &load_error) != PeekTableSeekStatus::Found) {
        if (load_error.has_value()) {
          return FailFast(std::move(*load_error));
        }
        return false;
      }
      for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
        if (!plan.output_from_index[i]) {
          decoded[i] = ReadFastColumn(tbl_payload, rowid, true, plan.output_cols[i], allow_format4);
          if (!IsStorableFastScalar(decoded[i], limits_.maximum_value_bytes)) {
            return false;
          }
        }
      }
    }
    const std::uint32_t first = plan.result_first.value();
    for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
      const bool apply_real = (plan.real_affinity_mask & (1U << i)) != 0U;
      if (!StoreFastScalar(registers_[first + i], decoded[i], limits_.maximum_value_bytes,
                           apply_real)) {
        return false;
      }
    }
    executed_instruction_count_ += 10U + plan.output_count;
    row_first_ = first;
    row_count_ = plan.output_count;
    fast_stream_.kind = FastStreamKind::SingleRowDone;
    fast_stream_.single_row_first = first;
    fast_stream_.single_row_count = plan.output_count;
    execution_dirty_ = false;
    state_ = VmState::Row;
    step_out = VmStep::Row;
    return true;
  }

  return false;
}

Result<Vm::Impl::FastKernelOutcome> Vm::Impl::TryRunPointAndJoinKernel(
    std::uint64_t& step_instruction_count) {
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;

  switch (fast_kernels_.kind) {
    case FastKernelKind::PeekIndexRangeTableAgg: {
      const PeekIndexRangeTableAggPlan& plan = fast_kernels_.peek_range_table_agg;
      if (pager_ == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                 .disable_fast_entry = true};
      }
      RuntimeCursor& idx_rt = cursors_[plan.index_cursor.value()];
      if (idx_rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      auto* idx_cursor = std::get_if<IndexBtreeCursor>(&idx_rt.storage);
      if (idx_cursor == nullptr || !idx_cursor->valid()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      const SqlValue& bound_val = registers_[plan.range_key_reg.value()];
      if (bound_val.type() != SqlValueType::Integer) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      const std::int64_t range_bound = SqlValueAccess::Integer(bound_val);
      std::int64_t range_bound2 = 0;
      if (plan.range_key_count == 2U) {
        const SqlValue& bound_val2 = registers_[plan.range_key_reg.value() + 1U];
        if (bound_val2.type() != SqlValueType::Integer) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }
        range_bound2 = SqlValueAccess::Integer(bound_val2);
      }

      BtreePageGeometry geom = BtreePageGeometry::Default4096();
      if (!TryMakePagerGeometry(*pager_, geom)) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
      BtreePageView tbl_root = BtreePageView::FromCachedHeader(
          {}, tbl_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
      if (!TryPeekPageView(*pager_, tbl_root_pg, geom, tbl_root)) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }

      std::array<FastAggregateAccum, kMaxFastAggregates> acc{};
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
        if (!agg_rt.state.has_value() ||
            !agg_rt.function->TryReadFastAccum(*agg_rt.state, acc[a])) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }
      }
      const auto commit_aggs = [&]() noexcept {
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
          (void)agg_rt.function->TryCommitFastAccum(*agg_rt.state, acc[a]);
        }
      };

      const std::uint64_t insns_per_row =
          static_cast<std::uint64_t>(plan.next_pc) - static_cast<std::uint64_t>(plan.loop_pc) + 1U;
      std::array<FastRecordScalar, kMaxFastReadCols> decoded{};
      LastTableLeafCache leaf_cache{};

      const auto process_index_payload = [&](ByteView idx_payload, bool& range_ended) noexcept {
        const FastRecordScalar key0 = TryReadInlineRecordField(idx_payload, 0U, allow_format4);
        if (key0.kind != FastRecordScalarKind::Integer) {
          return false;
        }
        if (plan.range_key_count == 1U) {
          if (CheckInt64RangeEnded(key0.integer_value, range_bound, plan.index_descending,
                                   plan.range_mode)) {
            range_ended = true;
            return true;
          }
        } else {
          const FastRecordScalar key1 = TryReadInlineRecordField(idx_payload, 1U, allow_format4);
          if (key1.kind != FastRecordScalarKind::Integer) {
            return false;
          }
          if (CheckTwoInt64RangeEnded(key0.integer_value, key1.integer_value,
                                      TwoIntRangeBounds{
                                          .b0 = range_bound,
                                          .b1 = range_bound2,
                                          .desc0 = plan.index_descending,
                                          .desc1 = plan.index_descending2,
                                          .mode = plan.range_mode,
                                      })) {
            range_ended = true;
            return true;
          }
        }
        const FastRecordScalar rid =
            TryReadInlineRecordField(idx_payload, plan.index_rowid_field, allow_format4);
        if (rid.kind != FastRecordScalarKind::Integer) {
          return false;
        }
        ByteView tbl_payload{};
        if (PeekTableSeekRowidCached(*pager_, geom, tbl_root, rid.integer_value, leaf_cache,
                                     tbl_payload) != PeekTableSeekStatus::Found) {
          return false;
        }
        for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
          decoded[c] = ReadFastColumn(tbl_payload, rid.integer_value, true, plan.read_cols[c],
                                      allow_format4);
          if (decoded[c].kind != FastRecordScalarKind::Integer &&
              decoded[c].kind != FastRecordScalarKind::Null) {
            return false;
          }
        }
        std::array<FastAggregateAccum, kMaxFastAggregates> next_acc = acc;
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          const auto& op = plan.aggs[a];
          const FastRecordScalar& d = decoded[op.read_col_slot];
          if (!StepFastAggValue(op.kind, op.has_argument, d.kind, d.integer_value, next_acc[a])) {
            return false;
          }
        }
        acc = next_acc;
        return true;
      };

      while (true) {
        if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
          idx_rt.ClearRecordCache();
          commit_aggs();
          return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        BtreeLeafBatch batch{};
        if (!idx_cursor->TryBorrowLeafBatch(batch)) {
          ByteView interior_payload{};
          if (idx_cursor->TryBorrowLocalPayload(interior_payload)) {
            bool range_ended = false;
            if (!process_index_payload(interior_payload, range_ended)) {
              idx_rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
            }
            if (range_ended) {
              idx_rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::JumpToPc,
                                       .next_pc = plan.range_exit_pc};
            }
            step_instruction_count += insns_per_row;
            auto next_res = idx_cursor->Next();
            if (!next_res.has_value()) {
              idx_rt.ClearRecordCache();
              commit_aggs();
              return std::unexpected(std::move(next_res.error()));
            }
            if (!*next_res) {
              idx_rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::JumpToPc,
                                       .next_pc = plan.next_pc + 1U};
            }
            continue;
          }
          idx_rt.ClearRecordCache();
          commit_aggs();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }

        std::uint64_t rows_done = 0U;
        for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
          ByteView idx_payload{};
          bool range_ended = false;
          if (!batch.page->TryDecodeLeafLocalCell(idx, idx_payload) ||
              !process_index_payload(idx_payload, range_ended)) {
            idx_cursor->CommitLeafIndex(idx);
            idx_rt.ClearRecordCache();
            step_instruction_count += rows_done * insns_per_row;
            commit_aggs();
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
          }
          if (range_ended) {
            idx_cursor->CommitLeafIndex(idx);
            idx_rt.ClearRecordCache();
            step_instruction_count += rows_done * insns_per_row;
            commit_aggs();
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::JumpToPc,
                                     .next_pc = plan.range_exit_pc};
          }
          ++rows_done;
        }
        step_instruction_count += rows_done * insns_per_row;
        idx_cursor->CommitLeafIndex(batch.cell_count - 1U);
        auto next_res = idx_cursor->Next();
        if (!next_res.has_value()) {
          idx_rt.ClearRecordCache();
          commit_aggs();
          return std::unexpected(std::move(next_res.error()));
        }
        if (!*next_res) {
          idx_rt.ClearRecordCache();
          commit_aggs();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::JumpToPc,
                                   .next_pc = plan.next_pc + 1U};
        }
      }
    }

    case FastKernelKind::PeekIndexNestedLoopJoinAgg: {
      const PeekIndexNestedLoopJoinAggPlan& plan = fast_kernels_.peek_join_agg;
      if (pager_ == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                 .disable_fast_entry = true};
      }
      RuntimeCursor& outer_rt = cursors_[plan.outer_cursor.value()];
      if (outer_rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      auto* outer_cursor = std::get_if<TableBtreeCursor>(&outer_rt.storage);
      if (outer_cursor == nullptr || !outer_cursor->valid()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }

      BtreePageGeometry geom = BtreePageGeometry::Default4096();
      if (!TryMakePagerGeometry(*pager_, geom)) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      const PageNumber idx_root_pg{program_->cursor(plan.index_cursor).root_page.value()};
      const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
      BtreePageView idx_root = BtreePageView::FromCachedHeader(
          {}, idx_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafIndex), 0U);
      BtreePageView tbl_root = BtreePageView::FromCachedHeader(
          {}, tbl_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
      const PageFrame* idx_root_frame = nullptr;
      if (!TryPeekPageView(*pager_, idx_root_pg, geom, idx_root, &idx_root_frame) ||
          !TryPeekPageView(*pager_, tbl_root_pg, geom, tbl_root)) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }

      std::array<FastAggregateAccum, kMaxFastAggregates> acc{};
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
        if (!agg_rt.state.has_value() ||
            !agg_rt.function->TryReadFastAccum(*agg_rt.state, acc[a])) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }
      }
      const auto commit_aggs = [&]() noexcept {
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
          (void)agg_rt.function->TryCommitFastAccum(*agg_rt.state, acc[a]);
        }
      };

      PeekIndexScanner scanner{};
      LastTableLeafCache leaf_cache{};

      const auto step_join_match =
          [&](ByteView outer_payload, std::int64_t outer_rowid, ByteView idx_payload,
              std::array<FastAggregateAccum, kMaxFastAggregates>& row_acc) noexcept -> bool {
        const FastRecordScalar rid =
            TryReadInlineRecordField(idx_payload, plan.index_rowid_field, allow_format4);
        if (rid.kind != FastRecordScalarKind::Integer) {
          return false;
        }
        ByteView inner_payload{};
        if (PeekTableSeekRowidCached(*pager_, geom, tbl_root, rid.integer_value, leaf_cache,
                                     inner_payload) != PeekTableSeekStatus::Found) {
          return false;
        }
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          const JoinAggTerm& term = plan.aggs[a];
          if (!term.has_argument) {
            if (!StepFastAggValue(term.kind, false, FastRecordScalarKind::Null, 0, row_acc[a])) {
              return false;
            }
            continue;
          }
          const FastRecordScalar lhs =
              term.lhs_is_outer
                  ? ReadFastColumn(outer_payload, outer_rowid, true, term.lhs_col, allow_format4)
                  : ReadFastColumn(inner_payload, rid.integer_value, true, term.lhs_col,
                                   allow_format4);
          if (!term.is_binary) {
            if (!StepFastAggValue(term.kind, true, lhs.kind, lhs.integer_value, row_acc[a])) {
              return false;
            }
            continue;
          }
          const FastRecordScalar rhs =
              term.rhs_is_outer
                  ? ReadFastColumn(outer_payload, outer_rowid, true, term.rhs_col, allow_format4)
                  : ReadFastColumn(inner_payload, rid.integer_value, true, term.rhs_col,
                                   allow_format4);
          if (lhs.kind == FastRecordScalarKind::Fallback ||
              rhs.kind == FastRecordScalarKind::Fallback) {
            return false;
          }
          if (lhs.kind == FastRecordScalarKind::Null || lhs.kind == FastRecordScalarKind::Missing ||
              rhs.kind == FastRecordScalarKind::Null || rhs.kind == FastRecordScalarKind::Missing) {
            if (!StepFastAggValue(term.kind, true, FastRecordScalarKind::Null, 0, row_acc[a])) {
              return false;
            }
            continue;
          }
          if (lhs.kind != FastRecordScalarKind::Integer ||
              rhs.kind != FastRecordScalarKind::Integer) {
            return false;
          }
          std::int64_t combined = 0;
          if (!ApplyFastIntBinaryOp(term.binary_op, lhs.integer_value, rhs.integer_value,
                                    combined)) {
            return false;
          }
          if (!StepFastAggValue(term.kind, true, FastRecordScalarKind::Integer, combined,
                                row_acc[a])) {
            return false;
          }
        }
        return true;
      };

      const auto process_outer_row = [&](ByteView outer_payload, std::int64_t outer_rowid,
                                         std::uint64_t& inner_matches_out) noexcept -> bool {
        const FastRecordScalar okey =
            ReadFastColumn(outer_payload, outer_rowid, true, plan.outer_key_col, allow_format4);
        if (okey.kind == FastRecordScalarKind::Null || okey.kind == FastRecordScalarKind::Missing) {
          return true;
        }
        if (okey.kind != FastRecordScalarKind::Integer) {
          return false;
        }
        const std::int64_t target = okey.integer_value;
        // Fast 1-match direct leaf probe (covers unique/1-to-1 FK joins without full scanner
        // state).
        ByteView single_payload{};
        const IndexPointMatchStatus direct_st =
            TrySeekIndexPointDirect(*pager_, geom, idx_root, idx_root_frame, target,
                                    plan.index_descending, allow_format4, single_payload);
        if (direct_st == IndexPointMatchStatus::NotFound) {
          return true;
        }
        if (direct_st == IndexPointMatchStatus::FoundUnique) [[likely]] {
          std::array<FastAggregateAccum, kMaxFastAggregates> row_acc = acc;
          if (!step_join_match(outer_payload, outer_rowid, single_payload, row_acc)) {
            return false;
          }
          ++inner_matches_out;
          acc = row_acc;
          return true;
        }
        // Multi-match or boundary case: use full in-order PeekIndexScanner.
        PeekIndexStatus scan_st = scanner.SeekGeFromRoot(*pager_, geom, idx_root, target,
                                                         plan.index_descending, allow_format4);
        if (scan_st == PeekIndexStatus::Fallback) {
          return false;
        }
        if (scan_st == PeekIndexStatus::Eof) {
          return true;
        }
        std::array<FastAggregateAccum, kMaxFastAggregates> row_acc = acc;
        while (scan_st == PeekIndexStatus::Ok) {
          ByteView idx_payload{};
          if (!scanner.TryDecodeCurrentPayload(idx_payload)) {
            return false;
          }
          const FastRecordScalar ikey = TryReadInlineRecordField(idx_payload, 0U, allow_format4);
          if (ikey.kind != FastRecordScalarKind::Integer) {
            return false;
          }
          if (ikey.integer_value != target) {
            break;
          }
          if (!step_join_match(outer_payload, outer_rowid, idx_payload, row_acc)) {
            return false;
          }
          ++inner_matches_out;
          scan_st = scanner.Next();
          if (scan_st == PeekIndexStatus::Fallback) {
            return false;
          }
        }
        acc = row_acc;
        return true;
      };

      const std::uint64_t outer_insns = 6U;
      const std::uint64_t inner_insns = 8U + plan.agg_count;
      while (true) {
        if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
          outer_rt.ClearRecordCache();
          commit_aggs();
          return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        BtreeLeafBatch batch{};
        if (!outer_cursor->TryBorrowLeafBatch(batch)) {
          outer_rt.ClearRecordCache();
          commit_aggs();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }
        std::uint64_t outer_rows = 0U;
        std::uint64_t inner_matches = 0U;
        for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
          ByteView outer_payload{};
          std::int64_t outer_rowid = 0;
          if (!batch.page->TryDecodeLeafLocalCell(idx, outer_payload, &outer_rowid) ||
              !process_outer_row(outer_payload, outer_rowid, inner_matches)) {
            outer_cursor->CommitLeafIndex(idx);
            outer_rt.ClearRecordCache();
            step_instruction_count += outer_rows * outer_insns + inner_matches * inner_insns;
            commit_aggs();
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
          }
          ++outer_rows;
        }
        step_instruction_count += outer_rows * outer_insns + inner_matches * inner_insns;
        outer_cursor->CommitLeafIndex(batch.cell_count - 1U);
        auto next_res = outer_cursor->Next();
        if (!next_res.has_value()) {
          outer_rt.ClearRecordCache();
          commit_aggs();
          return std::unexpected(std::move(next_res.error()));
        }
        if (!*next_res) {
          outer_rt.ClearRecordCache();
          commit_aggs();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::JumpToPc,
                                   .next_pc = plan.outer_next_pc + 1U};
        }
      }
    }

    default:
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
  }
}

}  // namespace modern_sqlite
