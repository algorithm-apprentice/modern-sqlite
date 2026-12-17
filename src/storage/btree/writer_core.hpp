#ifndef MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_CORE_HPP_
#define MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_CORE_HPP_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite::btree_internal {

struct LeafFreeSpaceRequest {
  std::size_t header_offset = 0;
  std::size_t usable_size = 0;
  std::size_t cell_offset = 0;
  std::size_t cell_size = 0;
  bool is_root = false;
  bool removing_cell = false;
  std::optional<std::size_t> known_free_bytes{};
};

struct PreparedIndexKey;

struct LeafFreeSpacePlan {
  std::size_t start = 0;
  std::size_t end = 0;
  std::size_t prev_link = 0;
  std::size_t next_link = 0;
  std::size_t new_fragments = 0;
  std::size_t new_free_bytes = 0;
  std::size_t content_offset = 0;
  std::size_t updated_content_offset = 0;
  std::size_t updated_first_freeblock = 0;
  std::size_t cell_count = 0;
  bool coalesced_with_prev = false;
  bool merges_into_content = false;
  bool empties_root = false;
};

struct LeafFreeSpaceUnknownCtx {
  std::size_t hdr = 0;
  std::size_t usable = 0;
  std::size_t first_fb = 0;
  std::size_t cell_count = 0;
  std::size_t content_offset = 0;
  std::size_t recorded_frags = 0;
  std::size_t pointer_end = 0;
};

[[nodiscard]] inline bool PlanLeafFreeSpaceUnknownFree(ByteView ro, LeafFreeSpaceRequest req,
                                                       LeafFreeSpaceUnknownCtx ctx,
                                                       LeafFreeSpacePlan& out) noexcept {
  const std::byte* const base = ro.data();
  const auto load32 = [base](std::size_t off) noexcept -> std::uint32_t {
    std::uint32_t raw = 0U;
    std::memcpy(&raw, base + off, sizeof(raw));
    return std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
  };
  const std::size_t max_fb = ctx.usable - 4U;
  std::size_t prev_link = ctx.hdr + 1U;
  std::size_t prev_end = 0U;
  bool has_prev = false;
  std::size_t next_after = 0U;
  std::size_t next_after_size = 0U;
  std::size_t next_after_next = 0U;
  std::size_t total_fb_bytes = 0U;
  bool found_insert = false;
  std::size_t cur = ctx.first_fb;
  if (cur != 0U && (cur < ctx.content_offset || cur > max_fb)) {
    return false;
  }
  while (cur != 0U) {
    const std::uint32_t fb_hdr = load32(cur);
    const std::size_t fb_next = fb_hdr >> 16U;
    const std::size_t fb_size = fb_hdr & 0xFFFFU;
    if (fb_size < 4U || fb_size > ctx.usable - cur) {
      return false;
    }
    if (fb_next != 0U && (fb_next < cur + fb_size + 4U || fb_next > max_fb)) {
      return false;
    }
    total_fb_bytes += fb_size;
    if (!found_insert) {
      if (cur < req.cell_offset) {
        prev_link = cur;
        prev_end = cur + fb_size;
        has_prev = true;
      } else {
        next_after = cur;
        next_after_size = fb_size;
        next_after_next = fb_next;
        found_insert = true;
      }
    }
    cur = fb_next;
  }
  if (has_prev && prev_end > req.cell_offset) {
    return false;
  }
  if (next_after != 0U && req.cell_offset + req.cell_size > next_after) {
    return false;
  }
  std::size_t start = req.cell_offset;
  std::size_t end = req.cell_offset + req.cell_size;
  std::size_t frags = 0U;
  std::size_t final_next = next_after;
  bool coalesced_with_prev = false;
  if (next_after != 0U && end + 3U >= next_after) {
    frags += next_after - end;
    end = next_after + next_after_size;
    final_next = next_after_next;
  }
  if (has_prev && prev_end + 3U >= start) {
    frags += start - prev_end;
    start = prev_link;
    coalesced_with_prev = true;
  }
  if (frags > ctx.recorded_frags || start < ctx.content_offset) {
    return false;
  }
  const bool merges = (start == ctx.content_offset);
  if (merges && prev_link != ctx.hdr + 1U) {
    return false;
  }
  const std::size_t new_free_bytes = (ctx.content_offset - ctx.pointer_end) + total_fb_bytes +
                                     ctx.recorded_frags + req.cell_size +
                                     (req.removing_cell ? 2U : 0U);
  if (req.removing_cell && !req.is_root) {
    if (ctx.cell_count < 2U || new_free_bytes * 3U > ctx.usable * 2U) {
      return false;
    }
  }
  const std::size_t updated_first_fb =
      merges ? final_next
             : ((!coalesced_with_prev && prev_link == ctx.hdr + 1U) ? start : ctx.first_fb);
  out = LeafFreeSpacePlan{
      .start = start,
      .end = end,
      .prev_link = prev_link,
      .next_link = final_next,
      .new_fragments = ctx.recorded_frags - frags,
      .new_free_bytes = new_free_bytes,
      .content_offset = ctx.content_offset,
      .updated_content_offset = merges ? end : ctx.content_offset,
      .updated_first_freeblock = updated_first_fb,
      .cell_count = ctx.cell_count,
      .coalesced_with_prev = coalesced_with_prev,
      .merges_into_content = merges,
      .empties_root = false,
  };
  return true;
}

[[nodiscard]] inline bool PlanLeafFreeSpace(ByteView ro, LeafFreeSpaceRequest req,
                                            LeafFreeSpacePlan& out) noexcept {
  const std::size_t hdr = req.header_offset;
  const std::size_t usable = req.usable_size;
  if (usable < hdr + 8U || ro.size() < usable) {
    return false;
  }
  const std::byte* const base = ro.data();
  const auto load32 = [base](std::size_t off) noexcept -> std::uint32_t {
    std::uint32_t raw = 0U;
    std::memcpy(&raw, base + off, sizeof(raw));
    return std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
  };
  std::uint64_t hdr_word = 0U;
  std::memcpy(&hdr_word, base + hdr, sizeof(hdr_word));
  if constexpr (std::endian::native == std::endian::little) {
    hdr_word = std::byteswap(hdr_word);
  }
  const auto first_fb = static_cast<std::size_t>((hdr_word >> 40U) & 0xFFFFU);
  const auto cell_count = static_cast<std::size_t>((hdr_word >> 24U) & 0xFFFFU);
  auto content_offset = static_cast<std::size_t>((hdr_word >> 8U) & 0xFFFFU);
  if (content_offset == 0U && usable == 65536U) {
    content_offset = 65536U;
  }
  const auto recorded_frags = static_cast<std::size_t>(hdr_word & 0xFFU);
  const std::size_t cell_offset = req.cell_offset;
  const std::size_t cell_size = req.cell_size;
  const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
  if (cell_count == 0U || content_offset < pointer_end || content_offset > usable ||
      cell_size < 4U || cell_offset < content_offset || cell_offset > usable - 4U ||
      cell_size > usable - cell_offset) {
    return false;
  }
  if (req.removing_cell && req.is_root && cell_count == 1U) {
    out = LeafFreeSpacePlan{
        .cell_count = 1U,
        .empties_root = true,
    };
    return true;
  }
  if (!req.known_free_bytes.has_value()) [[unlikely]] {
    return PlanLeafFreeSpaceUnknownFree(ro, req,
                                        LeafFreeSpaceUnknownCtx{
                                            .hdr = hdr,
                                            .usable = usable,
                                            .first_fb = first_fb,
                                            .cell_count = cell_count,
                                            .content_offset = content_offset,
                                            .recorded_frags = recorded_frags,
                                            .pointer_end = pointer_end,
                                        },
                                        out);
  }
  const std::size_t known_new_free =
      *req.known_free_bytes + cell_size + (req.removing_cell ? 2U : 0U);
  if (req.removing_cell && !req.is_root) {
    if (cell_count < 2U || known_new_free * 3U > usable * 2U) {
      return false;
    }
  }
  if (first_fb == 0U) {
    const std::size_t start = cell_offset;
    const std::size_t end = cell_offset + cell_size;
    const bool merges = (start == content_offset);
    out = LeafFreeSpacePlan{
        .start = start,
        .end = end,
        .prev_link = hdr + 1U,
        .next_link = 0U,
        .new_fragments = recorded_frags,
        .new_free_bytes = known_new_free,
        .content_offset = content_offset,
        .updated_content_offset = merges ? end : content_offset,
        .updated_first_freeblock = merges ? 0U : start,
        .cell_count = cell_count,
        .coalesced_with_prev = false,
        .merges_into_content = merges,
        .empties_root = false,
    };
    return true;
  }

  const std::size_t max_fb = usable - 4U;
  if (first_fb < content_offset || first_fb > max_fb) [[unlikely]] {
    return false;
  }
  std::size_t prev_link = hdr + 1U;
  std::size_t prev_end = 0U;
  bool has_prev = false;
  std::size_t cur = first_fb;
  std::size_t prev_size = 0U;
  while (cur < cell_offset) {
    prev_link = cur;
    has_prev = true;
    const std::uint32_t fb_hdr = load32(cur);
    const std::size_t fb_next = fb_hdr >> 16U;
    prev_size = fb_hdr & 0xFFFFU;
    if (fb_next == 0U) {
      cur = 0U;
      break;
    }
    if (fb_next <= cur || fb_next > max_fb) [[unlikely]] {
      return false;
    }
    cur = fb_next;
  }
  if (has_prev) {
    if (prev_size < 4U || prev_size > usable - prev_link) [[unlikely]] {
      return false;
    }
    prev_end = prev_link + prev_size;
    if (prev_end > cell_offset) [[unlikely]] {
      return false;
    }
  }
  std::size_t next_after = 0U;
  std::size_t next_after_size = 0U;
  std::size_t next_after_next = 0U;
  if (cur != 0U) {
    const std::uint32_t fb_hdr = load32(cur);
    const std::size_t fb_next = fb_hdr >> 16U;
    const std::size_t fb_size = fb_hdr & 0xFFFFU;
    if (fb_size < 4U || fb_size > usable - cur ||
        (fb_next != 0U && (fb_next < cur + fb_size + 4U || fb_next > max_fb))) [[unlikely]] {
      return false;
    }
    next_after = cur;
    next_after_size = fb_size;
    next_after_next = fb_next;
    if (cell_offset + cell_size > next_after) [[unlikely]] {
      return false;
    }
  }

  std::size_t start = cell_offset;
  std::size_t end = cell_offset + cell_size;
  std::size_t frags = 0U;
  std::size_t final_next = next_after;
  bool coalesced_with_prev = false;
  if (next_after != 0U && end + 3U >= next_after) {
    frags += next_after - end;
    end = next_after + next_after_size;
    final_next = next_after_next;
  }
  if (has_prev && prev_end + 3U >= start) {
    frags += start - prev_end;
    start = prev_link;
    coalesced_with_prev = true;
  }
  if (frags > recorded_frags || start < content_offset) [[unlikely]] {
    return false;
  }
  const bool merges = (start == content_offset);
  if (merges && prev_link != hdr + 1U) [[unlikely]] {
    return false;
  }
  const std::size_t updated_first_fb =
      merges ? final_next : ((!coalesced_with_prev && prev_link == hdr + 1U) ? start : first_fb);
  out = LeafFreeSpacePlan{
      .start = start,
      .end = end,
      .prev_link = prev_link,
      .next_link = final_next,
      .new_fragments = recorded_frags - frags,
      .new_free_bytes = known_new_free,
      .content_offset = content_offset,
      .updated_content_offset = merges ? end : content_offset,
      .updated_first_freeblock = updated_first_fb,
      .cell_count = cell_count,
      .coalesced_with_prev = coalesced_with_prev,
      .merges_into_content = merges,
      .empties_root = false,
  };
  return true;
}

inline void ApplyLeafFreeSpace(MutableByteView writable, std::size_t header_offset,
                               const LeafFreeSpacePlan& plan) noexcept {
  const auto store16 = [&](std::size_t off, std::size_t value) noexcept {
    StoreBigEndian<std::uint16_t>(writable.subspan(off, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(value == 65536U ? 0U : value));
  };
  writable[header_offset + 7U] = static_cast<std::byte>(plan.new_fragments);
  if (plan.merges_into_content) {
    store16(header_offset + 1U, plan.next_link);
    store16(header_offset + 5U, plan.end);
    return;
  }
  if (!plan.coalesced_with_prev) {
    store16(plan.prev_link, plan.start);
  }
  store16(plan.start, plan.next_link);
  store16(plan.start + 2U, plan.end - plan.start);
}

struct LeafAllocRequest {
  std::size_t header_offset = 0;
  std::size_t usable_size = 0;
  std::size_t cell_count = 0;
  std::size_t cell_size = 0;
  bool adding_cell = true;
};

struct LeafAllocPlan {
  std::size_t alloc_offset = 0;
  std::size_t updated_content_offset = 0;
  std::size_t updated_first_freeblock = 0;
  std::size_t updated_fragments = 0;
  std::size_t patch_offset = 0;
  std::size_t patch_value = 0;
  std::size_t source_fb_offset = 0;
  std::size_t source_fb_size = 0;
  bool from_freeblock = false;
  bool update_fragments = false;
};

[[nodiscard]] inline bool PlanLeafAllocateSpace(ByteView ro, LeafAllocRequest req,
                                                LeafAllocPlan& out) noexcept {
  const std::size_t hdr = req.header_offset;
  const std::size_t usable = req.usable_size;
  if (usable < hdr + 8U || ro.size() < usable || req.cell_size < 4U ||
      req.cell_size >= usable - 8U) {
    return false;
  }
  const std::byte* const base = ro.data();
  const auto load16 = [base](std::size_t off) noexcept -> std::size_t {
    std::uint16_t raw = 0U;
    std::memcpy(&raw, base + off, sizeof(raw));
    return std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
  };
  const auto load32 = [base](std::size_t off) noexcept -> std::uint32_t {
    std::uint32_t raw = 0U;
    std::memcpy(&raw, base + off, sizeof(raw));
    return std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
  };
  const std::size_t first_fb = load16(hdr + 1U);
  std::size_t content_offset = load16(hdr + 5U);
  if (content_offset == 0U && usable == 65536U) {
    content_offset = 65536U;
  }
  const std::size_t recorded_frags = std::to_integer<std::uint8_t>(ro[hdr + 7U]);
  const std::size_t pointer_end = hdr + 8U + (req.cell_count * 2U);
  const std::size_t ptr_delta = req.adding_cell ? 2U : 0U;
  if (content_offset < pointer_end || content_offset > usable ||
      content_offset - pointer_end < ptr_delta) {
    return false;
  }

  if (first_fb != 0U) {
    const std::size_t max_fb = usable - 4U;
    if (first_fb < content_offset || first_fb > max_fb || first_fb < pointer_end + ptr_delta)
        [[unlikely]] {
      return false;
    }
    std::size_t prev_link = hdr + 1U;
    std::size_t block = first_fb;
    const std::size_t max_start = usable - req.cell_size;
    while (block != 0U && block <= max_start) {
      const std::uint32_t fb_hdr = load32(block);
      const std::size_t next = fb_hdr >> 16U;
      const std::size_t block_size = fb_hdr & 0xFFFFU;
      if (block_size < 4U || block_size > usable - block) [[unlikely]] {
        return false;
      }
      if (next != 0U && (next < block + block_size + 4U || next > max_fb)) [[unlikely]] {
        return false;
      }
      if (block_size >= req.cell_size) {
        const std::size_t excess = block_size - req.cell_size;
        if (excess < 4U) {
          if (recorded_frags <= 57U) {
            out = LeafAllocPlan{
                .alloc_offset = block,
                .updated_content_offset = content_offset,
                .updated_first_freeblock = (prev_link == hdr + 1U) ? next : first_fb,
                .updated_fragments = recorded_frags + excess,
                .patch_offset = prev_link,
                .patch_value = next,
                .source_fb_offset = block,
                .source_fb_size = block_size,
                .from_freeblock = true,
                .update_fragments = excess != 0U,
            };
            return true;
          }
          break;
        }
        out = LeafAllocPlan{
            .alloc_offset = block + excess,
            .updated_content_offset = content_offset,
            .updated_first_freeblock = first_fb,
            .updated_fragments = recorded_frags,
            .patch_offset = block + 2U,
            .patch_value = excess,
            .source_fb_offset = block,
            .source_fb_size = block_size,
            .from_freeblock = true,
            .update_fragments = false,
        };
        return true;
      }
      prev_link = block;
      block = next;
    }
  }

  if (req.cell_size + ptr_delta > content_offset - pointer_end) {
    return false;
  }
  const std::size_t new_offset = content_offset - req.cell_size;
  out = LeafAllocPlan{
      .alloc_offset = new_offset,
      .updated_content_offset = new_offset,
      .updated_first_freeblock = first_fb,
      .updated_fragments = recorded_frags,
      .patch_offset = hdr + 5U,
      .patch_value = new_offset,
      .source_fb_offset = 0U,
      .source_fb_size = 0U,
      .from_freeblock = false,
      .update_fragments = false,
  };
  return true;
}

inline void ApplyLeafAllocateSpace(MutableByteView writable, std::size_t header_offset,
                                   const LeafAllocPlan& plan) noexcept {
  StoreBigEndian<std::uint16_t>(
      writable.subspan(plan.patch_offset, 2U).first<2U>(),
      static_cast<std::uint16_t>(plan.patch_value == 65536U ? 0U : plan.patch_value));
  if (plan.update_fragments) {
    writable[header_offset + 7U] = static_cast<std::byte>(plan.updated_fragments);
  }
}

struct FastRootEntry {
  std::uint64_t incarnation = 0;
  PageNumber rightmost_leaf{};
  std::int64_t rightmost_max_rowid = 0;
  std::uint64_t rightmost_write_generation = 0;
  mutable PageNumber last_index_leaf{};
  mutable std::int64_t last_index_k_first = 0;
  mutable std::int64_t last_index_k_last = 0;
  mutable std::uint64_t last_index_prefix_word = 0;
  mutable std::uint64_t last_index_write_generation = 0;
  mutable PageNumber last_lookup_leaf{};
  mutable std::uint64_t last_lookup_generation = 0;
  bool verified = false;
  bool is_table = false;
  bool rightmost_leaf_valid = false;
  mutable bool last_index_desc0 = false;
  mutable bool last_index_leaf_valid = false;
  mutable std::uint8_t last_index_prefix_len = 0;
  mutable std::uint8_t last_index_kind = 0;
};

[[nodiscard]] inline std::uint64_t NextWriterCoreInstanceId() noexcept {
  static std::atomic<std::uint64_t> counter{0U};
  return counter.fetch_add(1U, std::memory_order_relaxed) + 1U;
}

class BtreeWriterCore final {
 public:
  struct RootValidation {
    std::uint64_t incarnation;
    std::uint64_t statement_epoch;
  };

  struct RightmostHintUpdate {
    PageNumber root_page;
    PageNumber leaf_page;
    std::int64_t max_rowid;
  };

  class ScopedMutationPageOwner final {
   public:
    explicit ScopedMutationPageOwner(BtreeWriterCore& core) : core_(&core) {
      if (!core.scratch_owner_in_use_) [[likely]] {
        core.scratch_owner_in_use_ = true;
        owner_ = &core.scratch_owner_;
        owner_->ResetForReuse(core.pager(), &core.database());
      } else {
        fallback_ = std::make_unique<MutationPageOwner>(core.pager(), &core.database());
        owner_ = fallback_.get();
      }
    }

    ScopedMutationPageOwner(const ScopedMutationPageOwner&) = delete;
    ScopedMutationPageOwner& operator=(const ScopedMutationPageOwner&) = delete;
    ScopedMutationPageOwner(ScopedMutationPageOwner&&) = delete;
    ScopedMutationPageOwner& operator=(ScopedMutationPageOwner&&) = delete;

    ~ScopedMutationPageOwner() {
      if (fallback_ == nullptr && owner_ != nullptr) [[likely]] {
        owner_->ReleaseAll();
        core_->scratch_owner_in_use_ = false;
      }
    }

    [[nodiscard]] MutationPageOwner& get() noexcept { return *owner_; }

   private:
    BtreeWriterCore* core_ = nullptr;
    MutationPageOwner* owner_ = nullptr;
    std::unique_ptr<MutationPageOwner> fallback_;
  };

  [[nodiscard]] ScopedMutationPageOwner BorrowMutationPageOwner() {
    return ScopedMutationPageOwner{*this};
  }

  BtreeWriterCore(BtreeDatabase& database, std::uint64_t generation, BtreeWriteWorkspace workspace,
                  std::optional<BtreePageGeometry> geometry, RecordCodecOptions record_options,
                  bool managed)
      : database_(&database),
        pager_(&database.pager()),
        pager_lifetime_(database.pager().lifetime_token()),
        instance_id_(NextWriterCoreInstanceId()),
        generation_(generation),
        workspace_(std::move(workspace)),
        geometry_(geometry),
        record_options_(record_options),
        managed_(managed),
        primary_statement_active_(!managed),
        scratch_owner_(database.pager(), &database) {}

  [[nodiscard]] std::uint64_t instance_id() const noexcept { return instance_id_; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

  [[nodiscard]] bool TryValidateFastWriteRoot(const FastWriteRootHandle& handle,
                                              bool expected_table) const noexcept {
    if (handle.core_instance_id_ != instance_id_ || handle.core_generation_ != generation_ ||
        handle.entry_ == nullptr || handle.is_table_ != expected_table || !IsActiveFast() ||
        !geometry_.has_value()) [[unlikely]] {
      return false;
    }
    const FastRootEntry& entry = *handle.entry_;
    return entry.verified && entry.is_table == expected_table &&
           entry.incarnation == handle.incarnation_ &&
           handle.root_page_.value() <= pager_->page_count();
  }

  [[nodiscard]] bool TryBindFastWriteRoot(PageNumber root_page, bool is_table,
                                          FastWriteRootHandle& handle) noexcept {
    if (handle.root_page_ == root_page && TryValidateFastWriteRoot(handle, is_table)) [[likely]] {
      return true;
    }
    if (!IsActiveFast() || !geometry_.has_value() || root_page.value() == 0U ||
        root_page.value() > pager_->page_count() || root_page == geometry_->locking_page()) {
      return false;
    }
    FastRootEntry* const cached = FindRootEntry(root_page);
    if (cached == nullptr || !cached->verified || cached->is_table != is_table) {
      return false;
    }
    handle.core_instance_id_ = instance_id_;
    handle.core_generation_ = generation_;
    handle.incarnation_ = cached->incarnation;
    handle.entry_ = cached;
    handle.root_page_ = root_page;
    handle.is_table_ = is_table;
    return true;
  }

  [[nodiscard]] Status CheckTransaction() const;

  [[nodiscard]] bool HasActiveStatement() const noexcept {
    return !managed_ || primary_statement_active_ || !extra_statement_epochs_.empty();
  }

  [[nodiscard]] bool IsEpochActive(std::uint64_t epoch) const noexcept {
    if (!managed_) {
      return true;
    }
    if (primary_statement_active_ && primary_statement_epoch_ == epoch) {
      return true;
    }
    for (const std::uint64_t extra_epoch : extra_statement_epochs_) {
      if (extra_epoch == epoch) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool IsActiveFast() const noexcept {
    return pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ &&
           pager_->in_write_transaction() &&
           pager_->write_transaction_generation() == generation_ &&
           !pager_->write_failure_code().has_value() && HasActiveStatement();
  }

  [[nodiscard]] bool ValidateRootFast(PageNumber root_page,
                                      RootValidation validation) const noexcept {
    if (!IsActiveFast()) {
      return false;
    }
    if (!IsEpochActive(validation.statement_epoch)) {
      return false;
    }
    const RootEntry* const found = FindRootEntry(root_page);
    return found != nullptr && found->incarnation == validation.incarnation;
  }

  [[nodiscard]] Status CheckActive() const;
  [[nodiscard]] bool TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept;
  [[nodiscard]] Result<std::uint64_t> BeginManagedStatement();
  void EndManagedStatement(std::uint64_t epoch) noexcept;
  [[nodiscard]] Status OnSavepointRollback();

  [[nodiscard]] std::uint64_t statement_epoch() const noexcept { return primary_statement_epoch_; }

  [[nodiscard]] bool requires_rollback() const noexcept {
    const Pager* const pager = LivePager();
    return pager != nullptr && pager->write_failure_code().has_value();
  }

  [[nodiscard]] Result<BtreePageGeometry> geometry() const;
  [[nodiscard]] Status InitializeDatabase(BtreeDatabaseOptions options);
  void InvalidateAllRightmostHints() noexcept;
  [[nodiscard]] Result<std::pair<PageNumber, std::uint64_t>> CreateRoot(bool table);
  [[nodiscard]] bool TryOpenRootFast(PageNumber root_page, bool table,
                                     std::uint64_t& incarnation_out) const noexcept;
  [[nodiscard]] Result<std::uint64_t> OpenRoot(PageNumber root_page, bool table);
  [[nodiscard]] Result<std::uint64_t> ClearRoot(PageNumber root_page, BtreePageGeometry geometry);
  [[nodiscard]] Result<std::optional<BtreeRelocatedRoot>> DropAnyRoot(
      PageNumber root_page, bool allow_relocate_largest = false);
  [[nodiscard]] Status DropRoot(PageNumber root_page, BtreePageGeometry geometry);
  [[nodiscard]] Result<std::optional<BtreeRelocatedRoot>> DropRootCompact(
      PageNumber root_page, BtreePageGeometry geometry, bool allow_relocate_largest);
  [[nodiscard]] Result<std::uint32_t> RunIncrementalVacuum(std::uint32_t max_pages);
  [[nodiscard]] Status ValidateRoot(PageNumber root_page, RootValidation validation) const;
  void InvalidateRoot(PageNumber root_page) noexcept;
  void InvalidateRightmostHint(PageNumber root_page) noexcept;
  void UpdateRightmostHint(RightmostHintUpdate update) noexcept;

  [[nodiscard]] bool HasCursorsOnRoot(PageNumber root_page) const noexcept {
    return database_ != nullptr && database_->HasCursorsFast(root_page);
  }

  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
      PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs);
  [[nodiscard]] Result<bool> TryBulkBuildRealIndex(PageNumber root_page,
                                                   std::span<const BulkIndexRealPair> sorted_pairs);

  [[nodiscard]] bool TryFastRightmostTableInsertBorrowOnly(
      PageNumber root_page, std::int64_t rowid, ByteView payload,
      FastRootEntry* known_entry = nullptr) noexcept;
  [[nodiscard]] bool TryFastTableReplaceInPlaceBorrowOnly(
      PageNumber root_page, std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> hint) noexcept;
  [[nodiscard]] bool TryFastTableLeafDeleteBorrowOnly(
      PageNumber root_page, std::int64_t rowid, bool& deleted_out,
      std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] bool TryContainsTableRowIdFast(
      PageNumber root_page, std::int64_t rowid, bool& found_out, TableLeafHint* hint_out = nullptr,
      const FastRootEntry* known_entry = nullptr) const noexcept;
  [[nodiscard]] bool TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                         std::optional<TableLeafHint> hint, bool& found_out,
                                         ByteView& local_payload_out,
                                         TableLeafHint* hint_out = nullptr) const noexcept;
  [[nodiscard]] IndexBtreeWriter::FastMutationStatus TryFastIndexLeafInsertBorrowOnly(
      PageNumber root_page, ByteView record, std::span<const SqlValue> values,
      const IndexComparisonInfo& info, std::optional<std::size_t> unique_key_count,
      const FastRootEntry* known_entry = nullptr) noexcept;
  [[nodiscard]] IndexBtreeWriter::FastMutationStatus TryFastIndexLeafDeleteBorrowOnly(
      PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
      const FastRootEntry* known_entry = nullptr) noexcept;
  [[nodiscard]] bool TryFastFindIndexPrefixRowId(
      PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
      std::optional<std::int64_t>& rowid_out) const noexcept;
  [[nodiscard]] Result<bool> TryFastRightmostTableInsert(PageNumber root_page, std::int64_t rowid,
                                                         ByteView payload);
  [[nodiscard]] static inline bool TryParseCachedPage(
      const PageFrame& frame, PageNumber expected_page, const BtreePageGeometry& geometry,
      std::optional<BtreePageView>& out, std::optional<std::size_t>* cached_free_out = nullptr,
      std::uint64_t* hint_key_out = nullptr) noexcept {
    const ByteView bytes = frame.bytes();
    if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
        frame.page_number() == expected_page) {
      const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
      if (hint_key_out != nullptr) {
        *hint_key_out = key;
      }
      const PageFrame::HeaderHint& hint = frame.header_hint();
      if (hint.key == key) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
            instrumentation::BtreeReadWorkMetric::PageHeaderParse);
        if (cached_free_out != nullptr && ((hint.word1 >> 32U) & 1U) == 0U &&
            (hint.word1 & kLeafFreeBytesValidBit) != 0U) {
          *cached_free_out = static_cast<std::size_t>(hint.word1 & kLeafFreeBytesMask);
        }
        out.emplace(BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0,
                                                    hint.word1));
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] static Result<BtreePageView> ParseCachedPage(const PageFrame& frame,
                                                             PageNumber expected_page,
                                                             BtreePageGeometry geometry);
  [[nodiscard]] Result<bool> ContainsTableRowId(PageNumber root_page, std::int64_t rowid) const;
  [[nodiscard]] Result<std::optional<std::int64_t>> FindTableMaxRowId(PageNumber root_page) const;
  enum class FastReplaceResult : std::uint8_t {
    Fallback,
    NotFound,
    Replaced,
  };

  [[nodiscard]] Result<FastReplaceResult> TryFastTableReplaceInPlace(
      PageNumber root_page, std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> leaf_hint = std::nullopt);

  [[nodiscard]] Pager& pager() const noexcept { return *pager_; }
  [[nodiscard]] BtreeDatabase& database() const noexcept { return *database_; }
  [[nodiscard]] BtreeWriteWorkspace& workspace() noexcept { return workspace_; }
  [[nodiscard]] std::array<std::byte, 256>& fast_index_record_buf() noexcept {
    return fast_index_record_buf_;
  }
  [[nodiscard]] RecordCodecOptions record_options() const noexcept { return record_options_; }
  [[nodiscard]] Result<WritableCursor> OpenTableCursor(MutationPageOwner& owner,
                                                       PageNumber root_page) const;
  [[nodiscard]] Result<WritableCursor> OpenIndexCursor(MutationPageOwner& owner,
                                                       PageNumber root_page,
                                                       IndexComparisonInfo comparison_info) const;
  [[nodiscard]] static Result<ReadPagePin> ReadPage1ForValidation(Pager& pager);

 private:
  using RootEntry = FastRootEntry;

  [[nodiscard]] Pager* LivePager() const noexcept {
    return pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ ? pager_ : nullptr;
  }

  struct RootCacheSlot {
    PageNumber page{};
    RootEntry* entry = nullptr;
  };
  static constexpr std::size_t kRootCacheSlots = 8U;

  void CacheRootEntry(PageNumber root_page, RootEntry* entry) const noexcept {
    for (RootCacheSlot& slot : root_cache_) {
      if (slot.entry != nullptr && slot.page == root_page) {
        slot.entry = entry;
        return;
      }
    }
    root_cache_[root_cache_next_] = RootCacheSlot{.page = root_page, .entry = entry};
    root_cache_next_ = static_cast<std::uint8_t>((root_cache_next_ + 1U) & (kRootCacheSlots - 1U));
  }

  [[nodiscard]] const RootEntry* FindRootEntry(PageNumber root_page) const noexcept {
    for (const RootCacheSlot& slot : root_cache_) {
      if (slot.entry != nullptr && slot.page == root_page) {
        return slot.entry;
      }
    }
    const auto found = root_incarnations_.find(root_page.value());
    if (found == root_incarnations_.end()) {
      return nullptr;
    }
    CacheRootEntry(root_page, const_cast<RootEntry*>(&found->second));
    return &found->second;
  }

  [[nodiscard]] RootEntry* FindRootEntry(PageNumber root_page) noexcept {
    for (const RootCacheSlot& slot : root_cache_) {
      if (slot.entry != nullptr && slot.page == root_page) {
        return slot.entry;
      }
    }
    const auto found = root_incarnations_.find(root_page.value());
    if (found == root_incarnations_.end()) {
      return nullptr;
    }
    CacheRootEntry(root_page, &found->second);
    return &found->second;
  }

  [[nodiscard]] Result<std::uint64_t> TrackRoot(PageNumber root_page, bool recreate, bool verified,
                                                bool is_table);
  [[nodiscard]] Result<bool> RootOnFreelist(PageNumber root_page, BtreePageGeometry geometry) const;
  struct IndexFallbackSearchRequest {
    const PageFrame* peek = nullptr;
    PageNumber cur_page{};
    BtreePageGeometry geom;
    std::uint64_t hint_key = 0U;
    std::size_t depth = 0U;
    bool allow_empty_root_not_found = false;
    const PreparedIndexKey* prepared_key = nullptr;
    std::span<const SqlValue> values;
    std::span<const IndexColumnOrder> columns;
  };
  struct IndexFallbackSearchResult {
    BtreePageSearchResult search{};
    bool is_leaf = false;
    std::size_t cell_count = 0U;
    std::size_t content_offset = 0U;
    std::size_t first_fb = 0U;
    std::size_t fragments = 0U;
    std::size_t ptr_array_off = 0U;
    bool has_rightmost = false;
    PageNumber rightmost_child{};
    std::optional<std::size_t> cached_free;
    bool empty_root_not_found = false;
  };
  struct FastIndexUniqueCheckRequest {
    const PageFrame* peek = nullptr;
    ByteView ro;
    PageNumber cur_page{};
    BtreePageGeometry geom;
    std::size_t depth = 0U;
    std::size_t cell_count = 0U;
    std::size_t insertion_index = 0U;
    std::size_t unique_key_count = 0U;
    std::span<const SqlValue> values;
    std::span<const IndexColumnOrder> columns;
  };
  [[nodiscard]] bool TrySearchIndexPageFallback(const IndexFallbackSearchRequest& req,
                                                IndexFallbackSearchResult& out) const noexcept;
  [[nodiscard]] IndexBtreeWriter::FastMutationStatus CheckFastIndexUniqueNeighbors(
      const FastIndexUniqueCheckRequest& req) const noexcept;
  [[nodiscard]] static inline bool TrySearchCachedIndexPageRaw(
      const RawIndexPageView& raw_page, const PreparedIndexKey& pk, const PageFrame& frame,
      std::uint64_t hint_key, BtreePageSearchResult& result_out) noexcept;
  [[nodiscard]] inline bool TryMatchLastIndexLeaf(
      PageNumber root_page, const BtreePageGeometry& geom, const PreparedIndexKey& pk,
      const PageCache* fast_cache, std::uint32_t page_count, PageNumber& leaf_out,
      const FastRootEntry* known_entry = nullptr,
      PageCache::BorrowableSlot* slot_out = nullptr) const noexcept;
  [[nodiscard]] bool VerifyLastIndexLeafTwoInt64(
      PageNumber root_page, const BtreePageGeometry& geom, const PreparedIndexKey& pk,
      const PageCache* fast_cache, std::uint32_t page_count, const FastRootEntry& entry,
      PageNumber& leaf_out, PageCache::BorrowableSlot* slot_out) const noexcept;
  [[nodiscard]] bool VerifyLastIndexLeafText(PageNumber root_page, const BtreePageGeometry& geom,
                                             const PreparedIndexKey& pk,
                                             const PageCache* fast_cache, std::uint32_t page_count,
                                             const FastRootEntry& entry, PageNumber& leaf_out,
                                             PageCache::BorrowableSlot* slot_out) const noexcept;
  inline void RecordLastIndexLeaf(PageNumber root_page, PageNumber leaf_page, std::int64_t k_first,
                                  std::int64_t k_last, bool desc0,
                                  const FastRootEntry* known_entry = nullptr) const noexcept;
  inline void RecordLastIndexLeafText(PageNumber root_page, PageNumber leaf_page,
                                      std::uint8_t prefix_len, std::uint64_t prefix_word,
                                      std::uint64_t w_first, std::uint64_t w_last, bool desc0,
                                      const FastRootEntry* known_entry = nullptr) const noexcept;

  BtreeDatabase* database_;
  Pager* pager_;
  std::shared_ptr<pager_internal::PagerLifetime> pager_lifetime_;
  std::uint64_t instance_id_;
  std::uint64_t generation_;
  BtreeWriteWorkspace workspace_;
  std::optional<BtreePageGeometry> geometry_;
  RecordCodecOptions record_options_;
  std::unordered_map<std::uint32_t, RootEntry> root_incarnations_;
  mutable std::array<RootCacheSlot, kRootCacheSlots> root_cache_{};
  mutable std::uint8_t root_cache_next_ = 0;
  bool managed_ = false;
  bool primary_statement_active_ = true;
  std::uint64_t next_statement_epoch_ = 0;
  std::uint64_t primary_statement_epoch_ = 0;
  std::vector<std::uint64_t> extra_statement_epochs_;
  std::array<std::byte, 256> fast_index_record_buf_{};
  MutationPageOwner scratch_owner_;
  bool scratch_owner_in_use_ = false;
};

class RetainedMutationCursorState {
 public:
  template <typename Impl, typename... Args>
  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<BtreeWriterCore> core, PageNumber root_page,
      BtreeWriterCore::RootValidation validation,
      std::optional<IndexComparisonInfo> comparison_info, Args&&... args) {
    std::unique_ptr<Impl> impl;
    try {
      impl = std::make_unique<Impl>(std::move(core), root_page, validation,
                                    std::forward<Args>(args)...);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
    auto cursor =
        comparison_info.has_value()
            ? impl->core_->OpenIndexCursor(impl->owner_, root_page, std::move(*comparison_info))
            : impl->core_->OpenTableCursor(impl->owner_, root_page);
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    impl->cursor_.emplace(std::move(*cursor));
    return impl;
  }

  RetainedMutationCursorState(std::shared_ptr<BtreeWriterCore> core, PageNumber root_page,
                              BtreeWriterCore::RootValidation validation) noexcept
      : core_(std::move(core)),
        root_page_(root_page),
        validation_(validation),
        owner_(core_->pager(), &core_->database()) {}

  [[nodiscard]] Status Validate() const {
    if (cursor_.has_value()) {
      auto tripped = cursor_->CheckTripped();
      if (!tripped.has_value()) {
        return tripped;
      }
    }
    auto valid = core_->ValidateRoot(root_page_, validation_);
    if (!valid.has_value()) {
      return valid;
    }
    owner_.SyncTransactionGeneration();
    return {};
  }

  [[nodiscard]] Status RequireOriginalTableRow() {
    if (!cursor_.has_value()) {
      return std::unexpected(Error::Misuse("table mutation cursor has no physical cursor"));
    }
    const bool saved = cursor_->state() == BtreeCursorPhase::RequireSeek ||
                       cursor_->state() == BtreeCursorPhase::SkipNext;
    auto restored = cursor_->RestorePosition();
    if (!restored.has_value()) {
      return std::unexpected(std::move(restored.error()));
    }
    if (!*restored) {
      return std::unexpected(
          Error::Make(saved ? ErrorCode::NotFound : ErrorCode::Misuse,
                      saved ? "original table row was deleted" : "table cursor is not positioned"));
    }
    return {};
  }

  template <typename Operation>
  [[nodiscard]] auto ApplyMutation(Operation&& operation) {
    const std::uint64_t checkpoint = owner_.mutation_sequence();
    const TemporaryOwnedPage header_lease{owner_, PageNumber{1},
                                          !owner_.Find(PageNumber{1}).has_value()};
    auto result = std::forward<Operation>(operation)();
    if (!result.has_value()) {
      return result;
    }
    auto handed_off = owner_.DemoteWrites(checkpoint);
    if (!handed_off.has_value()) {
      return decltype(result){std::unexpected(std::move(handed_off.error()))};
    }
    return result;
  }

  std::shared_ptr<BtreeWriterCore> core_;
  PageNumber root_page_;
  BtreeWriterCore::RootValidation validation_;
  MutationPageOwner owner_;
  std::optional<WritableCursor> cursor_;
};

[[nodiscard]] inline Status ValidateWriterHandle(const std::shared_ptr<BtreeWriterCore>& core,
                                                 PageNumber root_page, std::uint64_t incarnation,
                                                 std::uint64_t statement_epoch,
                                                 std::string_view moved_message) {
  if (core == nullptr) {
    return std::unexpected(Error::Misuse(moved_message));
  }
  return core->ValidateRoot(root_page,
                            {.incarnation = incarnation, .statement_epoch = statement_epoch});
}

[[nodiscard]] inline Status ValidateTableWriterHandle(const std::shared_ptr<BtreeWriterCore>& core,
                                                      PageNumber root_page,
                                                      std::uint64_t incarnation,
                                                      std::uint64_t statement_epoch) {
  return ValidateWriterHandle(core, root_page, incarnation, statement_epoch,
                              "table B-tree writer is moved from");
}

[[nodiscard]] inline Status ValidateIndexWriterHandle(const std::shared_ptr<BtreeWriterCore>& core,
                                                      PageNumber root_page,
                                                      std::uint64_t incarnation,
                                                      std::uint64_t statement_epoch) {
  return ValidateWriterHandle(core, root_page, incarnation, statement_epoch,
                              "index B-tree writer is moved from");
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_CORE_HPP_
