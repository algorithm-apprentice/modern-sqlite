#include "modern_sqlite/storage/btree/database.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "cursor_search.hpp"
#include "cursor_state.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/storage/btree/page.hpp"

namespace modern_sqlite {

namespace {
constexpr int kAbortRollbackSqliteCode = 516;
constexpr std::size_t kOverflowPageListGrowthFactor = 2U;

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
constexpr std::uint32_t kMaximumTablePageNumber = 0xfffffffeU;
#endif

[[nodiscard]] Error CursorMisuse(std::string_view message) noexcept {
  return Error::Misuse(message);
}

[[nodiscard]] Error CursorTripError(int sqlite_code) noexcept {
  try {
    auto error = Error::FromSqliteCode(sqlite_code, "B-tree cursor was invalidated by rollback");
    if (!error.has_value()) {
      std::terminate();
    }
    return std::move(*error);
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}
}  // namespace

template <typename OpenPager>
Result<std::unique_ptr<BtreeDatabase>> BtreeDatabase::OpenWith(OpenPager&& open_pager) {
  try {
    auto database = std::make_unique<BtreeDatabase>(ConstructionKey{});
    auto pager = std::forward<OpenPager>(open_pager)();
    if (!pager.has_value()) {
      return std::unexpected(std::move(pager.error()));
    }
    database->pager_ = std::move(*pager);
    return database;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::unique_ptr<BtreeDatabase>> BtreeDatabase::Open(Vfs& vfs, std::string_view path,
                                                           PagerOptions options) {
  return OpenWith([&] { return Pager::Open(vfs, path, options); });
}

Result<std::unique_ptr<BtreeDatabase>> BtreeDatabase::OpenWritable(Vfs& vfs, std::string_view path,
                                                                   WritablePagerOptions options) {
  return OpenWith([&] { return Pager::OpenWritable(vfs, path, options); });
}

Result<std::unique_ptr<BtreeDatabase>> BtreeDatabase::OpenEphemeral(Vfs& services,
                                                                    PagerOptions options) {
  return OpenWith([&] { return Pager::OpenEphemeral(services, options); });
}

Result<std::unique_ptr<BtreeDatabase>> BtreeDatabase::OpenEphemeralMemory(Vfs& services,
                                                                          PagerOptions options) {
  return OpenWith([&] { return Pager::OpenEphemeralMemory(services, options); });
}

BtreeDatabase::~BtreeDatabase() { assert(cursors_ == nullptr); }

void BtreeDatabase::RegisterCursor(btree_internal::CursorState& cursor) noexcept {
  for (auto* peer = cursors_; peer != nullptr; peer = peer->next_) {
    if (peer->root_page_ == cursor.root_page_) {
      peer->multiple_ = true;
      cursor.multiple_ = true;
    }
  }
  cursor.next_ = cursors_;
  cursors_ = &cursor;
}

void BtreeDatabase::UnregisterCursor(btree_internal::CursorState& cursor) noexcept {
  auto** link = &cursors_;
  while (*link != nullptr && *link != &cursor) {
    link = &(*link)->next_;
  }
  if (*link == nullptr) {
    std::terminate();
  }
  *link = cursor.next_;
}

void BtreeDatabase::RelocateCursor(const btree_internal::CursorState* previous_identity,
                                   btree_internal::CursorState& replacement) noexcept {
  auto** link = &cursors_;
  while (*link != nullptr && *link != previous_identity) {
    link = &(*link)->next_;
  }
  if (*link == nullptr) {
    std::terminate();
  }
  *link = &replacement;
}

Status BtreeDatabase::SaveAllCursors() { return SaveCursors(PageNumber{}, nullptr); }

Status BtreeDatabase::SaveCursorsOnRoot(PageNumber root) { return SaveCursors(root, nullptr); }

Status BtreeDatabase::SaveCursors(PageNumber root, btree_internal::CursorState* except) {
  bool found = false;
  for (auto* cursor = cursors_; cursor != nullptr; cursor = cursor->next_) {
    if (cursor == except || (root.value() != 0U && cursor->root_page_ != root)) {
      continue;
    }
    found = true;
    auto saved = cursor->SavePosition();
    if (!saved.has_value()) {
      ++cursor_invalidation_epoch_;
      return std::unexpected(std::move(saved.error()));
    }
  }
  if (found) {
    ++cursor_invalidation_epoch_;
  }
  if (!found && except != nullptr) {
    except->multiple_ = false;
  }
  return {};
}

bool BtreeDatabase::HasCursors(PageNumber root) const noexcept {
  for (const auto* cursor = cursors_; cursor != nullptr; cursor = cursor->next_) {
    if (cursor->root_page_ == root) {
      return true;
    }
  }
  return false;
}

Status BtreeDatabase::RollbackToSavepoint(JournalSavepointId savepoint) {
  if (pager().in_write_transaction()) {
    auto saved = SaveCursors(PageNumber{}, nullptr);
    if (!saved.has_value()) {
      return saved;
    }
  }
  return pager().RollbackToSavepoint(savepoint);
}

void BtreeDatabase::TripAllCursors(int sqlite_code) noexcept {
  if (cursors_ != nullptr) {
    ++cursor_invalidation_epoch_;
  }
  for (auto* cursor = cursors_; cursor != nullptr; cursor = cursor->next_) {
    cursor->Trip(sqlite_code);
  }
}

Status BtreeDatabase::TripCursors(BtreeCursorTripMode mode) {
  switch (mode) {
    case BtreeCursorTripMode::All:
      TripAllCursors(kAbortRollbackSqliteCode);
      return {};
    case BtreeCursorTripMode::WriteOnly:
      break;
    default:
      return std::unexpected(CursorMisuse("B-tree cursor trip mode is invalid"));
  }
  if (cursors_ != nullptr) {
    ++cursor_invalidation_epoch_;
  }
  for (auto* cursor = cursors_; cursor != nullptr; cursor = cursor->next_) {
    if (cursor->access_ == btree_internal::CursorAccess::Read) {
      auto saved = cursor->SavePosition();
      if (!saved.has_value()) {
        TripAllCursors(saved.error().sqlite_code());
        return saved;
      }
    } else {
      cursor->Trip(kAbortRollbackSqliteCode);
    }
  }
  return {};
}

Status BtreeDatabase::PrepareRollbackCursors(std::optional<BtreeCursorTripMode> trip_mode) {
  if (trip_mode.has_value()) {
    return TripCursors(*trip_mode);
  }
  auto saved = SaveCursors(PageNumber{}, nullptr);
  if (!saved.has_value()) {
    TripAllCursors(saved.error().sqlite_code());
  }
  return saved;
}

Pager& BtreeDatabase::pager() noexcept {
  if (pager_ == nullptr) {
    std::terminate();
  }
  return *pager_;
}

const Pager& BtreeDatabase::pager() const noexcept {
  if (pager_ == nullptr) {
    std::terminate();
  }
  return *pager_;
}

namespace {

struct PeekTableDescentArgs {
  const Pager* pager = nullptr;
  const PageCache* fast_cache = nullptr;
  std::uint64_t invalidation_epoch = 0U;
  PageNumber root_page{};
  std::int64_t rowid = 0;
  TablePeekLeafCache* leaf_cache = nullptr;
  bool allow_leaf_cache = false;
  bool cache_epoch_ok = false;
  std::uint32_t live_page_count = 0U;
};

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
struct TablePeekLeafCacheUpdate {
  const Pager* pager = nullptr;
  std::uint64_t invalidation_epoch = 0U;
  std::uint64_t hkey = 0U;
  PageNumber root_page{};
  PageNumber cur_page{};
  std::uint32_t page_count = 0U;
  std::size_t page_size = 0U;
  std::size_t usable_size = 0U;
  std::uint32_t locking_page = 0U;
  std::size_t content_off = 0U;
  std::size_t ptr_off = 0U;
  std::size_t n_cells = 0U;
  std::int64_t k_first = 0;
  std::int64_t k_last = 0;
  bool dense = false;
};

inline void StoreTablePeekLeafCache(TablePeekLeafCache* leaf_cache,
                                    const TablePeekLeafCacheUpdate& u) noexcept {
  leaf_cache->data_version = u.pager->data_version();
  leaf_cache->write_generation = u.pager->write_transaction_generation();
  leaf_cache->invalidation_epoch = u.invalidation_epoch;
  leaf_cache->leaf_hint_key = u.hkey;
  leaf_cache->k_first = u.k_first;
  leaf_cache->k_last = u.k_last;
  leaf_cache->root_page = u.root_page;
  leaf_cache->leaf_page = u.cur_page;
  leaf_cache->page_count = u.page_count;
  leaf_cache->page_size = static_cast<std::uint32_t>(u.page_size);
  leaf_cache->usable_size = static_cast<std::uint32_t>(u.usable_size);
  leaf_cache->locking_page = u.locking_page;
  leaf_cache->cell_content_offset = static_cast<std::uint32_t>(u.content_off);
  leaf_cache->cell_ptr_offset = static_cast<std::uint16_t>(u.ptr_off);
  leaf_cache->leaf_cell_count = static_cast<std::uint16_t>(u.n_cells);
  leaf_cache->dense = u.dense;
  leaf_cache->valid = true;
}

[[nodiscard]] bool TryPeekTableRowDescentCold(const PeekTableDescentArgs& a, PageNumber cur_page,
                                              std::size_t start_depth, bool& found_out,
                                              ByteView& local_payload_out) noexcept {
  const Pager* const pager_ = a.pager;
  const PageCache* const fast_cache = a.fast_cache;
  const PageNumber root_page = a.root_page;
  const std::int64_t rowid = a.rowid;
  TablePeekLeafCache* const leaf_cache = a.leaf_cache;
  const std::uint64_t cursor_invalidation_epoch_ = a.invalidation_epoch;
  const bool allow_leaf_cache = a.allow_leaf_cache;
  const DatabaseHeader* const header = pager_->TryHeaderFast();
  if (header == nullptr) {
    return false;
  }
  const auto geom_opt =
      BtreePageGeometry::TryCreateFast(header->page_size(), header->usable_size());
  if (!geom_opt.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geom_opt;
  const std::size_t page_size = geom.page_size().value();
  const std::size_t usable_size = geom.usable_size().value();
  const std::uint32_t locking_page = geom.locking_page().value();
  const std::uint32_t page_count = a.live_page_count;
  const std::uint64_t hkey_lo = (static_cast<std::uint64_t>(usable_size - 1U) << 16U) |
                                static_cast<std::uint64_t>(page_size - 1U);
  for (std::size_t depth = start_depth; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return false;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(cur_page)
                                      : pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return false;
    }
    const std::uint64_t hkey = (static_cast<std::uint64_t>(pg) << 32U) | hkey_lo;
    std::optional<BtreePageView> view = btree_internal::TryParseCachedPage(*peek, cur_page, geom);
    if (!view.has_value()) {
      auto parsed = btree_internal::ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return false;
      }
      view.emplace(*parsed);
    }
    const BtreePageView& page_view = *view;
    if (!page_view.is_table()) {
      return false;
    }
    const std::size_t n = page_view.cell_count();
    if (n == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        found_out = false;
        local_payload_out = {};
        return true;
      }
      return false;
    }
    if (page_view.is_leaf()) {
      if (n >= 4U) [[likely]] {
        PageFrame::IndexPivotHint& hint = peek->index_pivot_hint();
        const std::size_t content_off = page_view.cell_content_offset().value();
        const std::size_t ptr_off = (cur_page == PageNumber{1} ? 100U : 0U) + 8U;
        if (hint.state == 5U && hint.key == hkey && hint.cell_count == n) [[likely]] {
          const TableLeafRowidBounds bounds{
              .k_first = hint.pivots[0], .k_last = hint.pivots[1], .dense = hint.prefix_len != 0U};
          if (page_view.TryPeekLeafRowidWithBounds(rowid, bounds, found_out, local_payload_out)) {
            if (allow_leaf_cache) {
              StoreTablePeekLeafCache(leaf_cache,
                                      TablePeekLeafCacheUpdate{
                                          .pager = pager_,
                                          .invalidation_epoch = cursor_invalidation_epoch_,
                                          .hkey = hkey,
                                          .root_page = root_page,
                                          .cur_page = cur_page,
                                          .page_count = page_count,
                                          .page_size = page_size,
                                          .usable_size = usable_size,
                                          .locking_page = locking_page,
                                          .content_off = content_off,
                                          .ptr_off = ptr_off,
                                          .n_cells = n,
                                          .k_first = bounds.k_first,
                                          .k_last = bounds.k_last,
                                          .dense = bounds.dense,
                                      });
            }
            return true;
          }
        } else if (hint.state != 3U || hint.key != hkey || hint.cell_count != n) {
          TableLeafRowidBounds bounds{};
          if (page_view.TryBuildTableLeafBounds(bounds)) {
            hint.key = hkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.pivots[0] = bounds.k_first;
            hint.pivots[1] = bounds.k_last;
            hint.prefix_len = bounds.dense ? 1U : 0U;
            hint.state = 5U;
            if (page_view.TryPeekLeafRowidWithBounds(rowid, bounds, found_out, local_payload_out)) {
              if (allow_leaf_cache) {
                StoreTablePeekLeafCache(leaf_cache,
                                        TablePeekLeafCacheUpdate{
                                            .pager = pager_,
                                            .invalidation_epoch = cursor_invalidation_epoch_,
                                            .hkey = hkey,
                                            .root_page = root_page,
                                            .cur_page = cur_page,
                                            .page_count = page_count,
                                            .page_size = page_size,
                                            .usable_size = usable_size,
                                            .locking_page = locking_page,
                                            .content_off = content_off,
                                            .ptr_off = ptr_off,
                                            .n_cells = n,
                                            .k_first = bounds.k_first,
                                            .k_last = bounds.k_last,
                                            .dense = bounds.dense,
                                        });
              }
              return true;
            }
          } else {
            hint.key = hkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      BtreePageSearchResult search{};
      if (!page_view.TrySearchRowid(rowid, search)) {
        const auto slow = page_view.SearchRowid(rowid);
        if (!slow.has_value()) {
          return false;
        }
        search = *slow;
      }
      if (search.comparison != 0) {
        found_out = false;
        local_payload_out = {};
        return true;
      }
      ByteView local{};
      std::int64_t decoded_rowid = 0;
      if (!page_view.TryDecodeTableLeafLocalCellFast(search.cell_index, local, decoded_rowid)) {
        return false;
      }
      found_out = true;
      local_payload_out = local;
      return true;
    }
    std::size_t child_slot = 0U;
    bool searched = false;
    if (n >= 16U) [[likely]] {
      PageFrame::IndexPivotHint& hint = peek->index_pivot_hint();
      if (hint.state != 6U || hint.key != hkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != hkey || hint.cell_count != n) {
          if (page_view.TryBuildTableInteriorPivots(hint.pivots)) {
            hint.key = hkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 6U;
          } else {
            hint.key = hkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 6U) [[likely]] {
        static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
        const std::int64_t* const piv = hint.pivots.data();
        std::size_t j = 0U;
        j += (piv[j + 7U] < rowid) ? 8U : 0U;
        j += (piv[j + 3U] < rowid) ? 4U : 0U;
        j += (piv[j + 1U] < rowid) ? 2U : 0U;
        j += (piv[j] < rowid) ? 1U : 0U;
        if (j < 15U && piv[j] == rowid) {
          child_slot = ((j + 1U) * n) / 16U;
          searched = true;
        } else {
          const std::size_t lo = (j == 0U) ? 0U : (((j * n) / 16U) + 1U);
          const std::size_t hi = (j == 15U) ? n : (((j + 1U) * n) / 16U);
          searched = page_view.TrySearchInteriorRowidRange(
              rowid, InteriorRowidRange{.lo = lo, .hi = hi}, child_slot);
        }
      }
    }
    if (!searched) {
      BtreePageSearchResult search{};
      if (!page_view.TrySearchRowid(rowid, search)) {
        const auto slow = page_view.SearchRowid(rowid);
        if (!slow.has_value()) {
          return false;
        }
        search = *slow;
      }
      child_slot = search.insertion_index;
    }
    PageNumber next_page{};
    if (!page_view.TryReadInteriorChild(child_slot, next_page)) {
      return false;
    }
    cur_page = next_page;
  }
  return false;
}

[[nodiscard]] bool TryPeekTableRowDescent(const PeekTableDescentArgs& a, bool& found_out,
                                          ByteView& local_payload_out) noexcept {
  const Pager* const pager_ = a.pager;
  const PageCache* const fast_cache = a.fast_cache;
  const PageNumber root_page = a.root_page;
  const std::int64_t rowid = a.rowid;
  TablePeekLeafCache* const leaf_cache = a.leaf_cache;
  const std::uint32_t page_count = a.live_page_count;
  std::size_t page_size = 0U;
  std::size_t usable_size = 0U;
  std::uint32_t locking_page = 0U;
  if (a.cache_epoch_ok && leaf_cache->page_size != 0U) [[likely]] {
    page_size = leaf_cache->page_size;
    usable_size = leaf_cache->usable_size;
    locking_page = leaf_cache->locking_page;
  } else {
    const DatabaseHeader* const header = pager_->TryHeaderFast();
    if (header == nullptr) {
      return false;
    }
    const auto geom_opt =
        BtreePageGeometry::TryCreateFast(header->page_size(), header->usable_size());
    if (!geom_opt.has_value()) {
      return false;
    }
    page_size = geom_opt->page_size().value();
    usable_size = geom_opt->usable_size().value();
    locking_page = geom_opt->locking_page().value();
  }
  const std::uint64_t hkey_lo = (static_cast<std::uint64_t>(usable_size - 1U) << 16U) |
                                static_cast<std::uint64_t>(page_size - 1U);
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) [[unlikely]] {
      return false;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(cur_page)
                                      : pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) [[unlikely]] {
      return false;
    }
    const std::uint64_t hkey = (static_cast<std::uint64_t>(pg) << 32U) | hkey_lo;
    const PageFrame::HeaderHint& hh = peek->header_hint();
    const ByteView raw_bytes = peek->bytes();
    if (hh.key != hkey || peek->page_number() != cur_page || raw_bytes.size() != page_size)
        [[unlikely]] {
      return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
    }
    const auto ptype = static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU));
    const auto n_cells = static_cast<std::size_t>((hh.word0 >> 32U) & 0xFFFFU);
    const auto raw_content = static_cast<std::size_t>((hh.word0 >> 48U) & 0xFFFFU);
    const std::size_t content_off = raw_content == 0U ? 65536U : raw_content;
    const auto ptr_off = static_cast<std::size_t>((hh.word1 >> 33U) & 0xFFFFU);
    if (ptype == BtreePageType::InteriorTable && n_cells > 0U) {
      std::size_t child_slot = 0U;
      bool searched = false;
      std::size_t lo = 0U;
      std::size_t hi = n_cells;
      bool run_bsearch = true;
      if (n_cells >= 16U) [[likely]] {
        const PageFrame::IndexPivotHint& ph = peek->index_pivot_hint();
        if (ph.state == 6U && ph.key == hkey && ph.cell_count == n_cells) [[likely]] {
          static_assert(std::tuple_size_v<decltype(ph.pivots)> == 15U);
          const std::int64_t* const piv = ph.pivots.data();
          std::size_t j = 0U;
          j += (piv[j + 7U] < rowid) ? 8U : 0U;
          j += (piv[j + 3U] < rowid) ? 4U : 0U;
          j += (piv[j + 1U] < rowid) ? 2U : 0U;
          j += (piv[j] < rowid) ? 1U : 0U;
          if (j < 15U && piv[j] == rowid) {
            child_slot = ((j + 1U) * n_cells) / 16U;
            searched = true;
            run_bsearch = false;
          } else {
            lo = (j == 0U) ? 0U : (((j * n_cells) / 16U) + 1U);
            hi = (j == 15U) ? n_cells : (((j + 1U) * n_cells) / 16U);
          }
        } else {
          run_bsearch = false;
        }
      }
      std::uint32_t ge_child = 0U;
      if (run_bsearch) {
        if (lo > hi || usable_size < 8U || ptr_off > usable_size ||
            hi > (usable_size - ptr_off) / 2U) [[unlikely]] {
          return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
        }
        const std::byte* const page_data = raw_bytes.data();
        const std::byte* const ptr_base = page_data + ptr_off;
        const std::size_t max_off = usable_size - 5U;
        const std::size_t fast_varint_max_off = usable_size - 8U;
        std::size_t base = lo;
        std::size_t len = hi - lo;
        while (len > 0U) {
          const std::size_t half = len >> 1U;
          const std::size_t mid = base + half;
          std::uint16_t raw_off = 0U;
          std::memcpy(&raw_off, ptr_base + (mid * 2U), sizeof(raw_off));
          const std::size_t offset =
              std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
          if (offset < content_off || offset > max_off) [[unlikely]] {
            return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
          }
          const std::byte* const cell_ptr = page_data + offset;
          std::uint32_t raw_child = 0U;
          std::memcpy(&raw_child, cell_ptr, sizeof(raw_child));
          const std::uint32_t child =
              std::endian::native == std::endian::little ? std::byteswap(raw_child) : raw_child;
          if (child == 0U || child > kMaximumTablePageNumber || child == locking_page)
              [[unlikely]] {
            return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
          }
          const std::byte* const rp = cell_ptr + 4U;
          const auto r0 = std::to_integer<std::uint8_t>(rp[0]);
          std::uint64_t ukey = r0;
          if (r0 >= 0x80U) {
            if (offset <= fast_varint_max_off) [[likely]] {
              const auto r1 = std::to_integer<std::uint8_t>(rp[1]);
              if (r1 < 0x80U) {
                ukey = (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) | r1;
              } else {
                const auto r2 = std::to_integer<std::uint8_t>(rp[2]);
                if (r2 < 0x80U) {
                  ukey = (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
                         (static_cast<std::uint64_t>(r1 & 0x7FU) << 7U) | r2;
                } else {
                  const auto r3 = std::to_integer<std::uint8_t>(rp[3]);
                  if (r3 >= 0x80U) [[unlikely]] {
                    return TryPeekTableRowDescentCold(a, cur_page, depth, found_out,
                                                      local_payload_out);
                  }
                  ukey = (static_cast<std::uint64_t>(r0 & 0x7FU) << 21U) |
                         (static_cast<std::uint64_t>(r1 & 0x7FU) << 14U) |
                         (static_cast<std::uint64_t>(r2 & 0x7FU) << 7U) | r3;
                }
              }
            } else {
              const std::size_t ravail = usable_size - offset - 4U;
              const auto r1 = ravail >= 2U ? std::to_integer<std::uint8_t>(rp[1]) : 0x80U;
              if (r1 < 0x80U) {
                ukey = (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) | r1;
              } else if (ravail >= 3U && std::to_integer<std::uint8_t>(rp[2]) < 0x80U) {
                ukey = (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
                       (static_cast<std::uint64_t>(r1 & 0x7FU) << 7U) |
                       std::to_integer<std::uint8_t>(rp[2]);
              } else {
                return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
              }
            }
          }
          const bool lt = std::cmp_less(ukey, rowid);
          ge_child = lt ? ge_child : child;
          base = lt ? (mid + 1U) : base;
          len = lt ? (len - half - 1U) : half;
        }
        child_slot = base;
        searched = true;
      }
      if (!searched) [[unlikely]] {
        return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
      }
      if (ge_child != 0U) [[likely]] {
        if (ge_child > page_count) [[unlikely]] {
          return false;
        }
        cur_page = PageNumber{ge_child};
        continue;
      }
      if (child_slot == n_cells) {
        if (((hh.word1 >> 32U) & 1U) == 0U) [[unlikely]] {
          return false;
        }
        cur_page = PageNumber{static_cast<std::uint32_t>(hh.word1 & 0xFFFFFFFFU)};
        continue;
      }
      std::uint16_t raw_cell_off = 0U;
      std::memcpy(&raw_cell_off, raw_bytes.data() + ptr_off + (child_slot * 2U),
                  sizeof(raw_cell_off));
      const std::size_t cell_off =
          std::endian::native == std::endian::little ? std::byteswap(raw_cell_off) : raw_cell_off;
      if (cell_off < content_off || cell_off > usable_size - 5U) [[unlikely]] {
        return false;
      }
      std::uint32_t raw_child = 0U;
      std::memcpy(&raw_child, raw_bytes.data() + cell_off, sizeof(raw_child));
      const std::uint32_t child =
          std::endian::native == std::endian::little ? std::byteswap(raw_child) : raw_child;
      if (child == 0U || child > page_count || child == locking_page) [[unlikely]] {
        return false;
      }
      cur_page = PageNumber{child};
      continue;
    }
    if (ptype == BtreePageType::LeafTable && n_cells >= 4U) [[likely]] {
      const PageFrame::IndexPivotHint& lh = peek->index_pivot_hint();
      if (lh.state == 5U && lh.key == hkey && lh.cell_count == n_cells && lh.prefix_len != 0U)
          [[likely]] {
        const std::int64_t k_first = lh.pivots[0];
        const std::int64_t k_last = lh.pivots[1];
        if (rowid < k_first || rowid > k_last) {
          found_out = false;
          local_payload_out = {};
        } else {
          const auto exact = static_cast<std::size_t>(static_cast<std::uint64_t>(rowid) -
                                                      static_cast<std::uint64_t>(k_first));
          if (exact >= n_cells) [[unlikely]] {
            return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
          }
          const std::byte* const page_data = raw_bytes.data();
          std::uint16_t raw_off = 0U;
          std::memcpy(&raw_off, page_data + ptr_off + (exact * 2U), sizeof(raw_off));
          const std::size_t offset =
              std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
          if (offset < content_off || offset > usable_size - 4U) [[unlikely]] {
            return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
          }
          const std::byte* const ptr = page_data + offset;
          const std::size_t avail = usable_size - offset;
          const auto payload_size = std::to_integer<std::uint8_t>(ptr[0]);
          if (payload_size >= 0x80U) [[unlikely]] {
            return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
          }
          const auto r0 = std::to_integer<std::uint8_t>(ptr[1]);
          std::size_t cursor = 2U;
          std::uint64_t rid = r0;
          if (r0 >= 0x80U) {
            const auto r1 = std::to_integer<std::uint8_t>(ptr[2]);
            rid = (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) | (r1 & 0x7FU);
            cursor = 3U;
            if (r1 >= 0x80U) {
              const auto r2 = std::to_integer<std::uint8_t>(ptr[3]);
              rid = (rid << 7U) | (r2 & 0x7FU);
              cursor = 4U;
              if (r2 >= 0x80U) {
                if (avail < 5U) [[unlikely]] {
                  return TryPeekTableRowDescentCold(a, cur_page, depth, found_out,
                                                    local_payload_out);
                }
                const auto r3 = std::to_integer<std::uint8_t>(ptr[4]);
                if (r3 >= 0x80U) [[unlikely]] {
                  return TryPeekTableRowDescentCold(a, cur_page, depth, found_out,
                                                    local_payload_out);
                }
                rid = (rid << 7U) | r3;
                cursor = 5U;
              }
            }
          }
          if (cursor + payload_size > avail || std::cmp_not_equal(rid, rowid)) [[unlikely]] {
            return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
          }
          found_out = true;
          local_payload_out = ByteView{ptr + cursor, payload_size};
        }
        if (a.allow_leaf_cache) {
          StoreTablePeekLeafCache(leaf_cache, TablePeekLeafCacheUpdate{
                                                  .pager = pager_,
                                                  .invalidation_epoch = a.invalidation_epoch,
                                                  .hkey = hkey,
                                                  .root_page = root_page,
                                                  .cur_page = cur_page,
                                                  .page_count = page_count,
                                                  .page_size = page_size,
                                                  .usable_size = usable_size,
                                                  .locking_page = locking_page,
                                                  .content_off = content_off,
                                                  .ptr_off = ptr_off,
                                                  .n_cells = n_cells,
                                                  .k_first = k_first,
                                                  .k_last = k_last,
                                                  .dense = true,
                                              });
        }
        return true;
      }
    }
    return TryPeekTableRowDescentCold(a, cur_page, depth, found_out, local_payload_out);
  }
  return false;
}

[[nodiscard]] bool TryPeekCachedNonDenseLeaf(const Pager* pager, const PageFrame& leaf_peek,
                                             const TablePeekLeafCache& leaf_cache,
                                             std::int64_t rowid, bool& found_out,
                                             ByteView& local_payload_out) noexcept {
  const DatabaseHeader* const hdr = pager->TryHeaderFast();
  if (hdr == nullptr) {
    return false;
  }
  const auto geom_opt = BtreePageGeometry::TryCreateFast(hdr->page_size(), hdr->usable_size());
  if (!geom_opt.has_value()) {
    return false;
  }
  const auto lview = btree_internal::TryParseCachedPage(leaf_peek, leaf_cache.leaf_page, *geom_opt);
  return lview.has_value() &&
         lview->TryPeekLeafRowidWithBounds(
             rowid,
             TableLeafRowidBounds{
                 .k_first = leaf_cache.k_first, .k_last = leaf_cache.k_last, .dense = false},
             found_out, local_payload_out);
}
#else
[[nodiscard]] bool TryPeekTableRowDescent(const PeekTableDescentArgs& a, bool& found_out,
                                          ByteView& local_payload_out) noexcept {
  const Pager* const pager_ = a.pager;
  const PageCache* const fast_cache = a.fast_cache;
  const PageNumber root_page = a.root_page;
  const std::int64_t rowid = a.rowid;
  const DatabaseHeader* const header = pager_->TryHeaderFast();
  if (header == nullptr) {
    return false;
  }
  const auto geom_opt =
      BtreePageGeometry::TryCreateFast(header->page_size(), header->usable_size());
  if (!geom_opt.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geom_opt;
  const std::uint32_t page_count = pager_->page_count();
  const std::uint32_t locking_page = geom.locking_page().value();
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return false;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(cur_page)
                                      : pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return false;
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::CacheHits, 1U);
    std::optional<BtreePageView> view = btree_internal::TryParseCachedPage(*peek, cur_page, geom);
    if (!view.has_value()) {
      auto parsed = btree_internal::ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return false;
      }
      view.emplace(*parsed);
    }
    const BtreePageView& page_view = *view;
    if (!page_view.is_table()) {
      return false;
    }
    const std::size_t n = page_view.cell_count();
    if (n == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        found_out = false;
        local_payload_out = {};
        return true;
      }
      return false;
    }
    if (page_view.is_leaf()) {
      BtreePageSearchResult search{};
      if (!page_view.TrySearchRowid(rowid, search)) {
        const auto slow = page_view.SearchRowid(rowid);
        if (!slow.has_value()) {
          return false;
        }
        search = *slow;
      }
      if (search.comparison != 0) {
        found_out = false;
        local_payload_out = {};
        return true;
      }
      ByteView local{};
      std::int64_t decoded_rowid = 0;
      if (!page_view.TryDecodeTableLeafLocalCellFast(search.cell_index, local, decoded_rowid)) {
        return false;
      }
      found_out = true;
      local_payload_out = local;
      return true;
    }
    BtreePageSearchResult search{};
    if (!page_view.TrySearchRowid(rowid, search)) {
      const auto slow = page_view.SearchRowid(rowid);
      if (!slow.has_value()) {
        return false;
      }
      search = *slow;
    }
    PageNumber next_page{};
    if (!page_view.TryReadInteriorChild(search.insertion_index, next_page)) {
      return false;
    }
    cur_page = next_page;
  }
  return false;
}
#endif

}  // namespace

bool BtreeDatabase::TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid, bool& found_out,
                                        ByteView& local_payload_out,
                                        TablePeekLeafCache* leaf_cache) const noexcept {
  if (pager_ == nullptr || root_page.value() == 0U) {
    return false;
  }
  const PageCache* const fast_cache = pager_->TryFastReadCacheForPeek();
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  const bool allow_leaf_cache = leaf_cache != nullptr && !pager_->in_write_transaction();
  const std::uint32_t live_page_count = pager_->page_count();
  const bool cache_epoch_ok =
      allow_leaf_cache && leaf_cache->valid && leaf_cache->root_page == root_page &&
      fast_cache != nullptr && leaf_cache->data_version == pager_->data_version() &&
      leaf_cache->write_generation == pager_->write_transaction_generation() &&
      leaf_cache->invalidation_epoch == cursor_invalidation_epoch_ &&
      leaf_cache->page_count == live_page_count;
  if (cache_epoch_ok && rowid >= leaf_cache->k_first && rowid <= leaf_cache->k_last) [[likely]] {
    const PageFrame* const leaf_peek = fast_cache->TryPeekCachedFrameFast(leaf_cache->leaf_page);
    if (leaf_peek != nullptr && leaf_peek->page_number() == leaf_cache->leaf_page &&
        leaf_peek->header_hint().key == leaf_cache->leaf_hint_key) [[likely]] {
      const auto raw_live_content =
          static_cast<std::size_t>((leaf_peek->header_hint().word0 >> 48U) & 0xFFFFU);
      const std::size_t live_content_off = raw_live_content == 0U ? 65536U : raw_live_content;
      const PageFrame::IndexPivotHint& lh = leaf_peek->index_pivot_hint();
      if (live_content_off == leaf_cache->cell_content_offset && lh.state == 5U &&
          lh.key == leaf_cache->leaf_hint_key && lh.cell_count == leaf_cache->leaf_cell_count &&
          lh.pivots[0] == leaf_cache->k_first && lh.pivots[1] == leaf_cache->k_last &&
          (lh.prefix_len != 0U) == leaf_cache->dense) [[likely]] {
        if (leaf_cache->dense) [[likely]] {
          const auto exact = static_cast<std::size_t>(
              static_cast<std::uint64_t>(rowid) - static_cast<std::uint64_t>(leaf_cache->k_first));
          const ByteView leaf_bytes = leaf_peek->bytes();
          const std::size_t usable_sz = leaf_cache->usable_size;
          if (exact < leaf_cache->leaf_cell_count && leaf_bytes.size() >= usable_sz) [[likely]] {
            const std::byte* const page_data = leaf_bytes.data();
            std::uint16_t raw_off = 0U;
            std::memcpy(&raw_off, page_data + leaf_cache->cell_ptr_offset + (exact * 2U),
                        sizeof(raw_off));
            const std::size_t offset =
                std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
            if (offset >= leaf_cache->cell_content_offset && offset <= usable_sz - 4U) [[likely]] {
              const std::byte* const ptr = page_data + offset;
              const std::size_t avail = usable_sz - offset;
              const auto payload_size = std::to_integer<std::uint8_t>(ptr[0]);
              if (payload_size < 0x80U) [[likely]] {
                const auto r0 = std::to_integer<std::uint8_t>(ptr[1]);
                std::size_t cursor = 2U;
                std::uint64_t rid = r0;
                bool rid_ok = true;
                if (r0 >= 0x80U) {
                  const auto r1 = std::to_integer<std::uint8_t>(ptr[2]);
                  rid = (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) | (r1 & 0x7FU);
                  cursor = 3U;
                  if (r1 >= 0x80U) {
                    const auto r2 = std::to_integer<std::uint8_t>(ptr[3]);
                    rid = (rid << 7U) | (r2 & 0x7FU);
                    cursor = 4U;
                    if (r2 >= 0x80U) {
                      if (avail < 5U) [[unlikely]] {
                        rid_ok = false;
                      } else {
                        const auto r3 = std::to_integer<std::uint8_t>(ptr[4]);
                        rid_ok = (r3 < 0x80U);
                        rid = (rid << 7U) | r3;
                        cursor = 5U;
                      }
                    }
                  }
                }
                if (rid_ok && cursor + payload_size <= avail && std::cmp_equal(rid, rowid))
                    [[likely]] {
                  found_out = true;
                  local_payload_out = ByteView{ptr + cursor, payload_size};
                  return true;
                }
              }
            }
          }
        } else if (TryPeekCachedNonDenseLeaf(pager_.get(), *leaf_peek, *leaf_cache, rowid,
                                             found_out, local_payload_out)) {
          return true;
        }
      }
    }
  }
  return TryPeekTableRowDescent(
      PeekTableDescentArgs{
          .pager = pager_.get(),
          .fast_cache = fast_cache,
          .invalidation_epoch = cursor_invalidation_epoch_,
          .root_page = root_page,
          .rowid = rowid,
          .leaf_cache = leaf_cache,
          .allow_leaf_cache = allow_leaf_cache,
          .cache_epoch_ok = cache_epoch_ok,
          .live_page_count = live_page_count,
      },
      found_out, local_payload_out);
#else
  return TryPeekTableRowDescent(
      PeekTableDescentArgs{
          .pager = pager_.get(),
          .fast_cache = fast_cache,
          .invalidation_epoch = cursor_invalidation_epoch_,
          .root_page = root_page,
          .rowid = rowid,
          .leaf_cache = leaf_cache,
      },
      found_out, local_payload_out);
#endif
}

namespace btree_internal {

FileOffset PayloadFileOffset(PageNumber page_number, BtreePageGeometry geometry, ByteView page,
                             const BtreeCellView& cell) noexcept {
  assert(page_number != PageNumber{});
  assert(cell.local_payload().data() != nullptr);
  const auto offset = cell.local_payload().data() - page.data();
  assert(offset >= 0 && static_cast<std::size_t>(offset) <= page.size());
  return FileOffset{static_cast<std::uint64_t>(page_number.value() - 1U) *
                        geometry.page_size().value() +
                    static_cast<std::uint64_t>(offset)};
}

Result<std::optional<PageNumber>> OverflowPageCandidate(PageNumber current,
                                                        BtreePageGeometry geometry,
                                                        std::uint32_t page_count) try {
  if (current == PageNumber{}) {
    return std::unexpected(CursorMisuse("overflow candidate requires a nonzero current page"));
  }
  if (current.value() > page_count) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "current overflow page is outside the snapshot"));
  }
  std::uint64_t candidate = static_cast<std::uint64_t>(current.value()) + 1U;
  while (candidate <= page_count) {
    const PageNumber page{static_cast<std::uint32_t>(candidate)};
    if (page != geometry.locking_page()) {
      auto is_map = IsPointerMapPage(page, geometry);
      if (!is_map.has_value()) {
        return std::unexpected(std::move(is_map.error()));
      }
      if (!*is_map) {
        return std::optional{page};
      }
    }
    ++candidate;
  }
  return std::optional<PageNumber>{};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

CursorState::CursorState(BtreeDatabase& database, PageNumber root_page,
                         CursorAccess access) noexcept
    : database_(&database), access_(access), root_page_(root_page) {
  database.RegisterCursor(*this);
}

CursorState::CursorState(CursorState&& other) noexcept
    : database_(std::exchange(other.database_, nullptr)),
      next_(std::exchange(other.next_, nullptr)),
      access_(other.access_),
      multiple_(std::exchange(other.multiple_, false)),
      position_data_(std::move(other.position_data_)),
      skip_direction_(std::exchange(other.skip_direction_, 0)),
      overflow_pages_(std::move(other.overflow_pages_)),
      overflow_pages_valid_(std::exchange(other.overflow_pages_valid_, false)),
      root_page_(other.root_page_),
      state_(std::exchange(other.state_, BtreeCursorPhase::Invalid)) {
  other.position_data_ = std::int64_t{0};
  other.overflow_pages_.clear();
  if (database_ != nullptr) {
    database_->RelocateCursor(&other, *this);
  }
}

CursorState::~CursorState() { Detach(); }

Result<std::optional<PageNumber>> CursorState::ReadOverflowLink(PageNumber current,
                                                                BtreePageGeometry geometry) {
  Pager& pager = database_->pager();
  const auto* header = pager.header();
  if (header != nullptr && header->largest_root_page() != PageNumber{}) {
    auto candidate = OverflowPageCandidate(current, geometry, pager.page_count());
    if (!candidate.has_value()) {
      return std::unexpected(std::move(candidate.error()));
    }
    if (candidate->has_value()) {
      auto map_page = PointerMapPageFor(**candidate, geometry);
      if (!map_page.has_value()) {
        return std::unexpected(std::move(map_page.error()));
      }
      auto pin = pager.ReadPage(*map_page);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      auto map = PointerMapView::Parse(pin->frame().bytes(), *map_page, geometry);
      if (!map.has_value()) {
        return std::unexpected(std::move(map.error()));
      }
      auto entry = map->raw_entry(**candidate);
      if (!entry.has_value()) {
        return std::unexpected(std::move(entry.error()));
      }
      if (entry->type == PointerMapType::LaterOverflow && entry->parent == current) {
        return *candidate;
      }
    }
  }
  auto pin = pager.ReadPage(current);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  auto page = OverflowPageView::Parse(pin->frame().bytes(), geometry);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  return page->next_page();
}

Status CursorState::ReadPayloadRange(const BtreeCellView& cell, BtreePageGeometry geometry,
                                     ByteOffset offset, MutableByteView destination,
                                     PayloadReadExtent extent) try {
  const std::size_t payload_size = cell.payload_size().value();
  const std::size_t payload_offset = offset.value();
  if (payload_offset > payload_size || destination.size() > payload_size - payload_offset) {
    return std::unexpected(
        Error::Create(ErrorCode::OutOfRange, "B-tree payload range is out of bounds"));
  }
  if (destination.empty() && extent == PayloadReadExtent::RequestedRange) {
    return {};
  }

  Pager& pager = database_->pager();
  const std::size_t local_size = cell.local_payload().size();
  const std::size_t range_end = payload_offset + destination.size();
  const std::size_t walk_end =
      extent == PayloadReadExtent::CompletePayload ? payload_size : range_end;
  const std::size_t capacity = geometry.overflow_payload_capacity().value();
  if (walk_end > local_size && 1U + (walk_end - local_size - 1U) / capacity > pager.page_count()) {
    return std::unexpected(Error::Create(
        ErrorCode::Corruption, "B-tree payload range cannot fit in the current snapshot"));
  }

  const auto copy_overlap = [this, payload_offset, range_end, destination](
                                ByteView source, std::size_t source_offset) {
    const std::size_t first = std::max(payload_offset, source_offset);
    const std::size_t last = std::min(range_end, source_offset + source.size());
    if (first >= last) {
      return;
    }
    const std::size_t count = last - first;
    std::memcpy(destination.data() + (first - payload_offset),
                source.data() + (first - source_offset), count);
    if (access_ == CursorAccess::Read) {
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BytesCopied, count);
    }
  };
  copy_overlap(cell.local_payload(), 0U);
  if (walk_end <= local_size) {
    return {};
  }

  const std::size_t required = 1U + (payload_size - local_size - 1U) / capacity;
  if (!overflow_pages_valid_) {
    if (required > overflow_pages_.capacity()) {
      if (required > overflow_pages_.max_size() / kOverflowPageListGrowthFactor) {
        return std::unexpected(Error::OutOfMemory());
      }
      overflow_pages_.reserve(required * kOverflowPageListGrowthFactor);
    }
    overflow_pages_.resize(required);
    std::ranges::fill(overflow_pages_, PageNumber{});
    overflow_pages_valid_ = true;
  }
  assert(overflow_pages_.size() == required);

  std::size_t index = 0U;
  std::optional<PageNumber> next_page = cell.first_overflow_page();
  if (extent == PayloadReadExtent::RequestedRange && payload_offset > local_size) {
    const std::size_t first = (payload_offset - local_size) / capacity;
    if (overflow_pages_[first] != PageNumber{}) {
      index = first;
      next_page = overflow_pages_[first];
    }
  }
  std::size_t source_offset = local_size + index * capacity;
  while (source_offset < walk_end) {
    if (!next_page.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "B-tree overflow chain ends prematurely"));
    }
    if (next_page->value() > pager.page_count()) {
      return std::unexpected(Error::Create(ErrorCode::Corruption,
                                           "B-tree overflow page is outside the current snapshot"));
    }
    overflow_pages_[index] = *next_page;
    const std::size_t count = std::min(capacity, walk_end - source_offset);
    if (extent == PayloadReadExtent::RequestedRange && source_offset + count <= payload_offset) {
      if (index + 1U < required && overflow_pages_[index + 1U] != PageNumber{}) {
        next_page = overflow_pages_[index + 1U];
      } else {
        auto next = ReadOverflowLink(*next_page, geometry);
        if (!next.has_value()) {
          return std::unexpected(std::move(next.error()));
        }
        next_page = *next;
      }
      ++index;
      source_offset += count;
      continue;
    }

    std::array<std::byte, sizeof(std::uint32_t)> link{};
    bool direct = false;
    if (source_offset >= payload_offset) {
      const auto emitted = source_offset - payload_offset;
      if (emitted >= link.size() && emitted <= destination.size() &&
          count <= destination.size() - emitted) {
        std::array<std::byte, sizeof(std::uint32_t)> saved{};
        const auto output = destination.subspan(emitted - link.size(), link.size() + count);
        std::ranges::copy(output.first(link.size()), saved.begin());
        auto read = pager.ReadOverflowDirect(*next_page, output);
        if (read.has_value() && *read) {
          std::ranges::copy(output.first(link.size()), link.begin());
          direct = true;
        }
        std::ranges::copy(saved, output.begin());
        if (!read.has_value()) {
          return std::unexpected(std::move(read.error()));
        }
        if (direct && access_ == CursorAccess::Read) {
          MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BytesCopied, saved.size() * 2U);
        }
      }
    }
    if (!direct) {
      auto pin = pager.ReadPage(*next_page);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      const ByteView page = pin->frame().bytes();
      copy_overlap(page.subspan(link.size(), count), source_offset);
      if (source_offset + count < walk_end) {
        std::ranges::copy(page.first(link.size()), link.begin());
      }
    }
    source_offset += count;
    if (source_offset == walk_end) {
      return {};
    }
    auto next = OverflowPageView::DecodeNextPage(link, geometry);
    if (!next.has_value()) {
      return std::unexpected(std::move(next.error()));
    }
    next_page = *next;
    ++index;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

Status CursorState::SavePosition() {
  if (state_ != BtreeCursorPhase::Valid && state_ != BtreeCursorPhase::SkipNext) {
    InvalidatePositionMetadata();
    ReleasePathPages();
    return {};
  }
  if (state_ == BtreeCursorPhase::SkipNext) {
    state_ = BtreeCursorPhase::Valid;
  } else {
    skip_direction_ = 0;
  }
  auto key = CapturePositionKey();
  InvalidatePositionMetadata();
  if (!key.has_value()) {
    return std::unexpected(std::move(key.error()));
  }
  position_data_ = std::move(*key);
  ReleasePathPages();
  state_ = BtreeCursorPhase::RequireSeek;
  return {};
}

Status CursorState::SavePeers() {
  InvalidateOverflowPages();
  if (!multiple_) {
    return {};
  }
  return database_->SaveCursors(root_page_, this);
}

Result<bool> CursorState::RestorePosition() {
  auto active = CheckPositionActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (state_ == BtreeCursorPhase::RequireSeek) {
    const int previous_skip = skip_direction_;
    state_ = BtreeCursorPhase::Invalid;
    auto moved = MoveToSavedKey(position_data_);
    if (!moved.has_value()) {
      return std::unexpected(std::move(moved.error()));
    }
    position_data_ = std::int64_t{0};
    skip_direction_ = *moved != 0 ? *moved : previous_skip;
    if (skip_direction_ != 0 && state_ == BtreeCursorPhase::Valid) {
      state_ = BtreeCursorPhase::SkipNext;
    }
  }
  return state_ == BtreeCursorPhase::Valid;
}

Result<std::optional<bool>> CursorState::PrepareStep(bool forward) {
  auto active = CheckPositionActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (state_ == BtreeCursorPhase::RequireSeek || state_ == BtreeCursorPhase::SkipNext) {
    auto restored = RestorePosition();
    if (!restored.has_value()) {
      return std::unexpected(std::move(restored.error()));
    }
    if (state_ == BtreeCursorPhase::Invalid) {
      return std::optional<bool>{false};
    }
    if (state_ == BtreeCursorPhase::SkipNext) {
      state_ = BtreeCursorPhase::Valid;
      if ((forward && skip_direction_ > 0) || (!forward && skip_direction_ < 0)) {
        return std::optional<bool>{true};
      }
    }
  }
  if (state_ != BtreeCursorPhase::Valid) {
    return std::unexpected(CursorMisuse("movement requires a valid B-tree cursor position"));
  }
  return std::optional<bool>{};
}

void CursorState::DiscardSavedPosition() noexcept {
  if (std::holds_alternative<CursorTripCode>(position_data_)) {
    return;
  }
  position_data_ = std::int64_t{0};
  skip_direction_ = 0;
  if (state_ == BtreeCursorPhase::RequireSeek || state_ == BtreeCursorPhase::SkipNext) {
    state_ = BtreeCursorPhase::Invalid;
  }
}

Status CursorState::CheckTripped() const noexcept {
  if (const auto* code = std::get_if<CursorTripCode>(&position_data_); code != nullptr) {
    assert(state_ == BtreeCursorPhase::Fault);
    return std::unexpected(CursorTripError(code->sqlite_code));
  }
  return {};
}

void CursorState::Trip(int sqlite_code) noexcept {
  position_data_ = CursorTripCode{sqlite_code};
  skip_direction_ = 0;
  state_ = BtreeCursorPhase::Fault;
  InvalidatePositionMetadata();
  ReleasePathPages();
}

void CursorState::Detach() noexcept {
  InvalidateOverflowPages();
  if (database_ != nullptr) {
    database_->UnregisterCursor(*this);
    database_ = nullptr;
    next_ = nullptr;
    multiple_ = false;
    state_ = BtreeCursorPhase::Invalid;
    position_data_ = std::int64_t{0};
    skip_direction_ = 0;
  }
}

void CursorState::AttachFresh(BtreeDatabase& database, PageNumber root_page,
                              CursorAccess access) noexcept {
  assert(database_ == nullptr);
  database_ = &database;
  root_page_ = root_page;
  access_ = access;
  database_->RegisterCursor(*this);
}

void CursorState::Reattach(BtreeDatabase& database, PageNumber root_page,
                           CursorAccess access) noexcept {
  Detach();
  AttachFresh(database, root_page, access);
}

}  // namespace btree_internal

}  // namespace modern_sqlite
