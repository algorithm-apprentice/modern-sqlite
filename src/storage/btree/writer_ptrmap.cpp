#include "writer_ptrmap.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "writer_internal.hpp"
#include "writer_internal_helpers.hpp"

namespace modern_sqlite::btree_internal {
namespace {

constexpr std::size_t kHeaderPageCountOffset = 28U;
constexpr std::size_t kHeaderFirstFreelistTrunkOffset = 32U;
constexpr std::size_t kHeaderFreelistCountOffset = 36U;
constexpr std::size_t kHeaderLargestRootOffset = 52U;

[[nodiscard]] Result<bool> IsPointerMapOrLocking(PageNumber page, BtreePageGeometry geometry) {
  if (page == geometry.locking_page()) {
    return true;
  }
  return IsPointerMapPage(page, geometry);
}

[[nodiscard]] Result<PageNumber> FindLargestRootAtOrBelow(MutationPageOwner& owner,
                                                          BtreePageGeometry geometry,
                                                          std::uint32_t upper_bound) {
  for (std::uint32_t raw = upper_bound; raw >= 2U; --raw) {
    const PageNumber candidate{raw};
    auto special = IsPointerMapOrLocking(candidate, geometry);
    if (!special.has_value()) {
      return std::unexpected(std::move(special.error()));
    }
    if (*special) {
      continue;
    }
    auto entry = GetPointerMapEntry(owner, geometry, candidate);
    if (!entry.has_value()) {
      return std::unexpected(std::move(entry.error()));
    }
    if (entry->type == PointerMapType::RootPage) {
      return candidate;
    }
  }
  return PageNumber{1U};
}

}  // namespace

Result<InitializedDatabaseState> InitializeBtreeDatabasePageOne(Pager& pager,
                                                                BtreeDatabaseOptions options) {
  if (pager.page_count() != 0U || pager.header() != nullptr) {
    return std::unexpected(Error::Misuse("database is already initialized"));
  }
  if (options.reserved_bytes.value() > 255U) {
    return std::unexpected(Error::Misuse("database reserved-byte count exceeds SQLite's limit"));
  }
  const std::size_t page_size = pager.page_size().value();
  if (page_size < 512U || page_size > 65536U || !std::has_single_bit(page_size) ||
      options.reserved_bytes.value() > page_size ||
      page_size - options.reserved_bytes.value() < 480U) {
    return std::unexpected(Error::Misuse("database page geometry is invalid"));
  }
  switch (options.schema_format) {
    case DatabaseSchemaFormat::One:
    case DatabaseSchemaFormat::Two:
    case DatabaseSchemaFormat::Three:
    case DatabaseSchemaFormat::Four:
      break;
    default:
      return std::unexpected(Error::Misuse("database schema format is invalid"));
  }
  if (options.text_encoding != DatabaseTextEncoding::Utf8) {
    return std::unexpected(Error::Misuse("initial writable database requires UTF-8 encoding"));
  }
  auto next_geometry = BtreePageGeometry::Create(
      pager.page_size(), ByteCount{page_size - options.reserved_bytes.value()});
  if (!next_geometry.has_value()) {
    return std::unexpected(std::move(next_geometry.error()));
  }

  auto page = pager.AllocatePage();
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  if (page->frame().page_number() != PageNumber{1U}) {
    pager.ReportWriteCoordinatorFailure(ErrorCode::Corruption);
    return std::unexpected(Error::Corruption("database initialization did not allocate page one"));
  }
  auto mutable_bytes = page->mutable_bytes();
  if (!mutable_bytes.has_value()) {
    return std::unexpected(std::move(mutable_bytes.error()));
  }
  const MutableByteView bytes = *mutable_bytes;
  std::ranges::fill(bytes, std::byte{0});
  static constexpr std::array<std::byte, 16> kMagic{
      std::byte{0x53}, std::byte{0x51}, std::byte{0x4c}, std::byte{0x69},
      std::byte{0x74}, std::byte{0x65}, std::byte{0x20}, std::byte{0x66},
      std::byte{0x6f}, std::byte{0x72}, std::byte{0x6d}, std::byte{0x61},
      std::byte{0x74}, std::byte{0x20}, std::byte{0x33}, std::byte{0x00},
  };
  std::ranges::copy(kMagic, bytes.begin());
  const auto encoded_page_size = static_cast<std::uint16_t>(page_size == 65536U ? 1U : page_size);
  StoreBigEndian<std::uint16_t>(std::span<std::byte, 2>{bytes.data() + 16U, 2U}, encoded_page_size);
  bytes[18] = std::byte{1};
  bytes[19] = std::byte{1};
  bytes[20] = static_cast<std::byte>(options.reserved_bytes.value());
  bytes[21] = std::byte{64};
  bytes[22] = std::byte{32};
  bytes[23] = std::byte{32};
  Store32(bytes, 28U, 1U);
  Store32(bytes, 44U, static_cast<std::uint32_t>(options.schema_format));
  if (options.auto_vacuum != AutoVacuumMode::None) {
    Store32(bytes, 52U, 1U);
    Store32(bytes, 64U, options.auto_vacuum == AutoVacuumMode::Incremental ? 1U : 0U);
  }
  Store32(bytes, 56U, static_cast<std::uint32_t>(options.text_encoding));
  Store32(bytes, 96U, 3'054'000U);
  bytes[100] = static_cast<std::byte>(BtreePageType::LeafTable);
  StoreBigEndian<std::uint16_t>(
      std::span<std::byte, 2>{bytes.data() + 105U, 2U},
      static_cast<std::uint16_t>(next_geometry->usable_size().value() == 65536U
                                     ? 0U
                                     : next_geometry->usable_size().value()));
  auto header = ParseDatabaseHeader(bytes);
  if (!header.has_value()) {
    return std::unexpected(std::move(header.error()));
  }
  return InitializedDatabaseState{
      .header = *header,
      .geometry = *next_geometry,
      .record_options =
          RecordCodecOptions{
              .schema_format = static_cast<RecordSchemaFormat>(options.schema_format),
          },
  };
}

Status ValidateWritableDatabaseHeader(const Pager& pager, const DatabaseHeader& header,
                                      BtreePageGeometry geometry) {
  if (header.largest_root_page().value() == 0U && header.incremental_vacuum() != 0U) {
    return std::unexpected(
        Error::Corruption("incremental_vacuum flag is nonzero while auto_vacuum is disabled"));
  }
  if (header.largest_root_page().value() > pager.page_count()) {
    return std::unexpected(Error::Corruption("largest_root_page exceeds database page count"));
  }
  if (header.largest_root_page().value() >= 2U) {
    auto is_pm = IsPointerMapPage(header.largest_root_page(), geometry);
    if (!is_pm.has_value()) {
      return std::unexpected(std::move(is_pm.error()));
    }
    if (*is_pm || header.largest_root_page() == geometry.locking_page()) {
      return std::unexpected(Error::Corruption("largest_root_page points to a reserved page"));
    }
  }
  return {};
}

Result<std::uint32_t> RunAutoVacuumOnCommitImpl(BtreeDatabase& database) {
  Pager& pager = database.pager();
  const DatabaseHeader* const header = pager.header();
  if (header == nullptr || header->largest_root_page().value() == 0U ||
      header->incremental_vacuum() != 0U || pager.page_count() <= 1U) {
    return std::uint32_t{0U};
  }
  auto geom = BtreePageGeometry::Create(header->page_size(), header->usable_size());
  if (!geom.has_value()) {
    return std::unexpected(std::move(geom.error()));
  }
  if (auto saved = database.SaveAllCursors(); !saved.has_value()) {
    return std::unexpected(std::move(saved.error()));
  }
  return RunIncrementalVacuumPages(pager, &database, *geom, 0U);
}

bool IsAutoVacuumActive(const MutationPageOwner& owner) noexcept {
  const DatabaseHeader* const hdr = owner.pager().header();
  return hdr != nullptr && hdr->largest_root_page().value() != 0U;
}

Status PutPointerMapEntry(MutationPageOwner& owner, BtreePageGeometry geometry, PageNumber target,
                          PointerMapType type, PageNumber parent) {
  if (!IsAutoVacuumActive(owner) || target.value() <= 1U || target == geometry.locking_page()) {
    return {};
  }
  auto map_page = PointerMapPageFor(target, geometry);
  if (!map_page.has_value()) {
    return std::unexpected(std::move(map_page.error()));
  }
  if (*map_page == target) {
    return std::unexpected(
        Error::Corruption("attempted to write pointer-map entry for pointer-map page"));
  }
  const std::uint64_t rel = static_cast<std::uint64_t>(target.value()) - map_page->value() - 1U;
  const std::uint64_t raw_offset = rel * 5U;
  if (raw_offset + 5U > geometry.usable_size().value()) {
    return std::unexpected(Error::Make(ErrorCode::OutOfRange, "pointer-map offset out of range"));
  }
  const auto offset = static_cast<std::size_t>(raw_offset);

  const bool already_owned = owner.Find(*map_page).has_value();
  auto slot = OwnWrite(owner, *map_page);
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  const TemporaryOwnedPage lease{owner, *map_page, !already_owned};
  auto bytes = owner.MutableBytes(*slot);
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const std::uint32_t encoded_parent =
      (type == PointerMapType::RootPage || type == PointerMapType::FreePage) ? 0U : parent.value();
  owner.NoteMutation();
  (*bytes)[offset] = static_cast<std::byte>(type);
  Store32(*bytes, offset + 1U, encoded_parent);
  return {};
}

Result<PointerMapEntry> GetPointerMapEntry(MutationPageOwner& owner, BtreePageGeometry geometry,
                                           PageNumber target) {
  auto map_page = PointerMapPageFor(target, geometry);
  if (!map_page.has_value()) {
    return std::unexpected(std::move(map_page.error()));
  }
  if (*map_page == target) {
    return std::unexpected(Error::Misuse("pointer-map page itself has no pointer-map entry"));
  }
  const bool already_owned = owner.Find(*map_page).has_value();
  auto slot = OwnRead(owner, *map_page);
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  const TemporaryOwnedPage lease{owner, *map_page, !already_owned};
  auto frame = owner.Frame(*slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  auto view = PointerMapView::Parse(frame->get().bytes(), *map_page, geometry);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  return view->entry(target);
}

Status UpdateCellOverflowPointerMap(MutationPageOwner& owner, BtreePageGeometry geometry,
                                    PageNumber owner_page, BtreePageType page_type,
                                    ByteView cell_bytes) {
  if (!IsAutoVacuumActive(owner) || page_type == BtreePageType::InteriorTable) {
    return {};
  }
  std::size_t cursor = 0U;
  if (page_type == BtreePageType::InteriorIndex) {
    if (cell_bytes.size() < sizeof(std::uint32_t)) {
      return std::unexpected(Error::Corruption("interior index cell is truncated"));
    }
    cursor = sizeof(std::uint32_t);
  }
  const auto payload_varint = DecodeSqliteVarint(cell_bytes.subspan(cursor));
  if (!payload_varint.has_value() || payload_varint->value > kMaximumPayloadSize) {
    return std::unexpected(Error::Corruption("B-tree cell payload size is invalid"));
  }
  const auto payload_size = static_cast<std::size_t>(payload_varint->value);
  cursor += payload_varint->bytes_consumed.value();
  if (page_type == BtreePageType::LeafTable) {
    const auto rowid_varint = DecodeSqliteVarint(cell_bytes.subspan(cursor));
    if (!rowid_varint.has_value()) {
      return std::unexpected(Error::Corruption("table leaf cell rowid is invalid"));
    }
    cursor += rowid_varint->bytes_consumed.value();
  }
  const std::size_t local = LocalPayloadSize(geometry, page_type, payload_size);
  if (local >= payload_size) {
    return {};
  }
  const std::size_t ovfl_offset = cursor + local;
  if (ovfl_offset + sizeof(std::uint32_t) > cell_bytes.size()) {
    return std::unexpected(Error::Corruption("B-tree cell overflow link is truncated"));
  }
  const PageNumber first_overflow{Load32(cell_bytes, ovfl_offset)};
  if (!IsValidPageReference(first_overflow, geometry)) {
    return std::unexpected(
        Error::Corruption("B-tree cell first overflow page reference is invalid"));
  }
  return PutPointerMapEntry(owner, geometry, first_overflow, PointerMapType::FirstOverflow,
                            owner_page);
}

Status UpdatePageOwnedPointerMaps(MutationPageOwner& owner, BtreePageGeometry geometry,
                                  PageNumber page_number, ByteView page_bytes) try {
  if (!IsAutoVacuumActive(owner)) {
    return {};
  }
  auto view = BtreePageView::Parse(page_bytes, page_number, geometry);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  std::vector<PageNumber> child_pages;
  std::vector<PageNumber> overflow_pages;
  if (!view->is_leaf()) {
    child_pages.reserve(view->cell_count() + 1U);
    if (const auto right = view->rightmost_child(); right.has_value()) {
      child_pages.push_back(*right);
    }
  }
  const bool has_payload = view->type() != BtreePageType::InteriorTable;
  for (std::size_t i = 0U; i < view->cell_count(); ++i) {
    auto cell = view->cell(i);
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    if (!view->is_leaf()) {
      if (const auto lc = cell->left_child(); lc.has_value()) {
        child_pages.push_back(*lc);
      }
    }
    if (has_payload) {
      if (const auto ovfl = cell->first_overflow_page(); ovfl.has_value()) {
        overflow_pages.push_back(*ovfl);
      }
    }
  }
  for (const PageNumber child : child_pages) {
    if (auto st =
            PutPointerMapEntry(owner, geometry, child, PointerMapType::BtreeChild, page_number);
        !st.has_value()) {
      return st;
    }
  }
  for (const PageNumber ovfl : overflow_pages) {
    if (auto st =
            PutPointerMapEntry(owner, geometry, ovfl, PointerMapType::FirstOverflow, page_number);
        !st.has_value()) {
      return st;
    }
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status RemovePageFromFreelist(MutationPageOwner& owner, BtreePageGeometry geometry,
                              PageNumber target) {
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  try {
    const bool p1_already_owned = owner.Find(PageNumber{1U}).has_value();
    auto page_one_slot = OwnWrite(owner, PageNumber{1U});
    if (!page_one_slot.has_value()) {
      return std::unexpected(std::move(page_one_slot.error()));
    }
    const TemporaryOwnedPage p1_lease{owner, PageNumber{1U}, !p1_already_owned};
    auto page_one = owner.MutableBytes(*page_one_slot);
    if (!page_one.has_value()) {
      return std::unexpected(std::move(page_one.error()));
    }
    const std::uint32_t page_count = owner.pager().page_count();
    const std::uint32_t free_count = Load32(*page_one, kHeaderFreelistCountOffset);
    if (free_count == 0U || free_count >= page_count) {
      return std::unexpected(
          Error::Corruption("freelist count is inconsistent during page removal"));
    }
    PageNumber current_trunk{Load32(*page_one, kHeaderFirstFreelistTrunkOffset)};
    PageNumber prev_trunk{};
    std::uint32_t steps = 0U;

    while (current_trunk.value() != 0U) {
      if (++steps > free_count || current_trunk.value() < 2U ||
          current_trunk.value() > page_count || current_trunk == geometry.locking_page()) {
        return fail(Error::Corruption("freelist trunk chain is invalid during page removal"));
      }
      const bool trunk_owned = owner.Find(current_trunk).has_value();
      auto trunk_slot = OwnRead(owner, current_trunk);
      if (!trunk_slot.has_value()) {
        return fail(std::move(trunk_slot.error()));
      }
      const TemporaryOwnedPage trunk_lease{owner, current_trunk, !trunk_owned};
      auto trunk_frame = owner.Frame(*trunk_slot);
      if (!trunk_frame.has_value()) {
        return fail(std::move(trunk_frame.error()));
      }
      auto trunk = FreelistTrunkView::Parse(trunk_frame->get().bytes(), geometry);
      if (!trunk.has_value()) {
        return fail(std::move(trunk.error()));
      }
      const PageNumber next_trunk = trunk->next_trunk().value_or(PageNumber{0U});
      const std::size_t leaf_count = trunk->leaf_count();

      if (current_trunk == target) {
        owner.NoteMutation();
        PageNumber replacement_link = next_trunk;
        if (leaf_count > 0U) {
          auto last_leaf = trunk->leaf_page(leaf_count - 1U);
          if (!last_leaf.has_value()) {
            return fail(std::move(last_leaf.error()));
          }
          if (last_leaf->value() < 2U || last_leaf->value() > page_count ||
              *last_leaf == geometry.locking_page() || *last_leaf == current_trunk) {
            return fail(Error::Corruption("freelist trunk replacement leaf is invalid"));
          }
          // Copy trunk body into the promoted leaf so the remaining leaves stay linked.
          ByteBuffer copy{geometry.page_size()};
          std::memcpy(copy.mutable_view().data(), trunk_frame->get().bytes().data(),
                      geometry.page_size().value());
          Store32(copy.mutable_view(), 4U, static_cast<std::uint32_t>(leaf_count - 1U));

          const bool repl_owned = owner.Find(*last_leaf).has_value();
          auto repl_slot = OwnWrite(owner, *last_leaf);
          if (!repl_slot.has_value()) {
            return fail(std::move(repl_slot.error()));
          }
          const TemporaryOwnedPage repl_lease{owner, *last_leaf, !repl_owned};
          auto repl_bytes = owner.MutableBytes(*repl_slot);
          if (!repl_bytes.has_value()) {
            return fail(std::move(repl_bytes.error()));
          }
          std::memcpy(repl_bytes->data(), copy.view().data(), geometry.page_size().value());
          replacement_link = *last_leaf;
        }
        if (prev_trunk.value() == 0U) {
          page_one = owner.MutableBytes(*page_one_slot);
          if (!page_one.has_value()) {
            return fail(std::move(page_one.error()));
          }
          Store32(*page_one, kHeaderFirstFreelistTrunkOffset, replacement_link.value());
        } else {
          const bool prev_owned = owner.Find(prev_trunk).has_value();
          auto prev_slot = OwnWrite(owner, prev_trunk);
          if (!prev_slot.has_value()) {
            return fail(std::move(prev_slot.error()));
          }
          const TemporaryOwnedPage prev_lease{owner, prev_trunk, !prev_owned};
          auto prev_bytes = owner.MutableBytes(*prev_slot);
          if (!prev_bytes.has_value()) {
            return fail(std::move(prev_bytes.error()));
          }
          Store32(*prev_bytes, 0U, replacement_link.value());
        }
        page_one = owner.MutableBytes(*page_one_slot);
        if (!page_one.has_value()) {
          return fail(std::move(page_one.error()));
        }
        Store32(*page_one, kHeaderFreelistCountOffset, free_count - 1U);
        return {};
      }

      for (std::size_t rev = leaf_count; rev > 0U; --rev) {
        const std::size_t i = rev - 1U;
        auto leaf = trunk->leaf_page(i);
        if (!leaf.has_value()) {
          return fail(std::move(leaf.error()));
        }
        if (*leaf == target) {
          auto last_leaf = trunk->leaf_page(leaf_count - 1U);
          if (!last_leaf.has_value()) {
            return fail(std::move(last_leaf.error()));
          }
          auto promoted = owner.Promote(*trunk_slot);
          if (!promoted.has_value()) {
            return fail(std::move(promoted.error()));
          }
          auto trunk_bytes = owner.MutableBytes(*trunk_slot);
          if (!trunk_bytes.has_value()) {
            return fail(std::move(trunk_bytes.error()));
          }
          owner.NoteMutation();
          if (i + 1U < leaf_count) {
            Store32(*trunk_bytes, 8U + i * sizeof(std::uint32_t), last_leaf->value());
          }
          Store32(*trunk_bytes, 4U, static_cast<std::uint32_t>(leaf_count - 1U));
          page_one = owner.MutableBytes(*page_one_slot);
          if (!page_one.has_value()) {
            return fail(std::move(page_one.error()));
          }
          Store32(*page_one, kHeaderFreelistCountOffset, free_count - 1U);
          return {};
        }
      }

      prev_trunk = current_trunk;
      current_trunk = next_trunk;
    }

    return fail(Error::Corruption("freelist page not found in freelist chain"));
  } catch (const std::bad_alloc&) {
    return fail(Error::OutOfMemory());
  }
}

Status RelocateBtreePageWithScratch(MutationPageOwner& owner, BtreePageGeometry geometry,
                                    PageNumber from_page, PageNumber to_page,
                                    MutableByteView page_copy) {
  if (from_page == to_page) {
    return {};
  }
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  try {
    auto entry = GetPointerMapEntry(owner, geometry, from_page);
    if (!entry.has_value()) {
      return fail(std::move(entry.error()));
    }
    if (entry->type == PointerMapType::RootPage || entry->type == PointerMapType::FreePage ||
        !entry->parent.has_value()) {
      return fail(Error::Corruption("cannot relocate root or free page with RelocateBtreePage"));
    }
    const PageNumber parent_page = *entry->parent;

    // Copy full page image out of from_page into the reusable scratch buffer, then into to_page.
    {
      const bool from_owned = owner.Find(from_page).has_value();
      auto from_slot = OwnRead(owner, from_page);
      if (!from_slot.has_value()) {
        return fail(std::move(from_slot.error()));
      }
      const TemporaryOwnedPage from_lease{owner, from_page, !from_owned};
      auto from_frame = owner.Frame(*from_slot);
      if (!from_frame.has_value()) {
        return fail(std::move(from_frame.error()));
      }
      std::memcpy(page_copy.data(), from_frame->get().bytes().data(), geometry.page_size().value());
    }
    {
      const bool to_owned = owner.Find(to_page).has_value();
      auto to_slot = OwnWrite(owner, to_page);
      if (!to_slot.has_value()) {
        return fail(std::move(to_slot.error()));
      }
      const TemporaryOwnedPage to_lease{owner, to_page, !to_owned};
      auto to_bytes = owner.MutableBytes(*to_slot);
      if (!to_bytes.has_value()) {
        return fail(std::move(to_bytes.error()));
      }
      owner.NoteMutation();
      std::memcpy(to_bytes->data(), page_copy.data(), geometry.page_size().value());
    }

    // Record to_page's pointer-map entry matching from_page's role & parent.
    if (auto st = PutPointerMapEntry(owner, geometry, to_page, entry->type, parent_page);
        !st.has_value()) {
      return fail(std::move(st.error()));
    }

    // Patch parent_page to reference to_page instead of from_page.
    {
      const bool parent_owned = owner.Find(parent_page).has_value();
      auto parent_slot = OwnWrite(owner, parent_page);
      if (!parent_slot.has_value()) {
        return fail(std::move(parent_slot.error()));
      }
      const TemporaryOwnedPage parent_lease{owner, parent_page, !parent_owned};
      auto parent_bytes = owner.MutableBytes(*parent_slot);
      if (!parent_bytes.has_value()) {
        return fail(std::move(parent_bytes.error()));
      }
      owner.NoteMutation();
      if (entry->type == PointerMapType::LaterOverflow) {
        if (Load32(*parent_bytes, 0U) != from_page.value()) {
          return fail(
              Error::Corruption("overflow parent does not point to relocated overflow page"));
        }
        Store32(*parent_bytes, 0U, to_page.value());
      } else if (entry->type == PointerMapType::BtreeChild) {
        auto parent_view = BtreePageView::Parse(*parent_bytes, parent_page, geometry);
        if (!parent_view.has_value()) {
          return fail(std::move(parent_view.error()));
        }
        if (parent_view->is_leaf()) {
          return fail(Error::Corruption("pointer-map parent of B-tree child is a leaf page"));
        }
        const std::size_t hdr_off = parent_page == PageNumber{1U} ? 100U : 0U;
        bool patched = false;
        if (parent_view->rightmost_child() == from_page) {
          Store32(*parent_bytes, hdr_off + 8U, to_page.value());
          patched = true;
        } else {
          const std::size_t ptr_off = hdr_off + 12U;
          for (std::size_t i = 0U; i < parent_view->cell_count(); ++i) {
            const std::size_t cell_off = Load16(*parent_bytes, ptr_off + i * 2U);
            if (cell_off + sizeof(std::uint32_t) > geometry.usable_size().value()) {
              return fail(Error::Corruption("interior parent cell offset is out of range"));
            }
            if (Load32(*parent_bytes, cell_off) == from_page.value()) {
              Store32(*parent_bytes, cell_off, to_page.value());
              patched = true;
              break;
            }
          }
        }
        if (!patched) {
          return fail(
              Error::Corruption("interior parent does not reference relocated B-tree child"));
        }
      } else if (entry->type == PointerMapType::FirstOverflow) {
        auto parent_view = BtreePageView::Parse(*parent_bytes, parent_page, geometry);
        if (!parent_view.has_value()) {
          return fail(std::move(parent_view.error()));
        }
        const std::size_t hdr_off = parent_page == PageNumber{1U} ? 100U : 0U;
        const std::size_t ptr_off = hdr_off + (parent_view->is_leaf() ? 8U : 12U);
        bool patched = false;
        for (std::size_t i = 0U; i < parent_view->cell_count(); ++i) {
          auto cell = parent_view->cell(i);
          if (!cell.has_value()) {
            return fail(std::move(cell.error()));
          }
          if (cell->first_overflow_page() == from_page) {
            const std::size_t cell_off = Load16(*parent_bytes, ptr_off + i * 2U);
            const std::size_t ovfl_off = cell_off + cell->encoded_size().value() - 4U;
            if (ovfl_off + 4U > geometry.usable_size().value() ||
                Load32(*parent_bytes, ovfl_off) != from_page.value()) {
              return fail(
                  Error::Corruption("parent cell overflow pointer disagrees with parsed cell"));
            }
            Store32(*parent_bytes, ovfl_off, to_page.value());
            patched = true;
            break;
          }
        }
        if (!patched) {
          return fail(
              Error::Corruption("B-tree parent does not reference relocated first overflow page"));
        }
      }
    }

    // Update pointer-map entries of children or next overflow page owned by the moved page.
    const ByteView copied_view{page_copy.data(), page_copy.size()};
    if (entry->type == PointerMapType::BtreeChild) {
      if (auto st = UpdatePageOwnedPointerMaps(owner, geometry, to_page, copied_view);
          !st.has_value()) {
        return fail(std::move(st.error()));
      }
    } else {
      const std::uint32_t next_ovfl = Load32(copied_view, 0U);
      if (next_ovfl != 0U) {
        if (auto st = PutPointerMapEntry(owner, geometry, PageNumber{next_ovfl},
                                         PointerMapType::LaterOverflow, to_page);
            !st.has_value()) {
          return fail(std::move(st.error()));
        }
      }
    }
    return {};
  } catch (const std::bad_alloc&) {
    return fail(Error::OutOfMemory());
  }
}

Status RelocateBtreePage(MutationPageOwner& owner, BtreePageGeometry geometry, PageNumber from_page,
                         PageNumber to_page) {
  try {
    ByteBuffer page_copy{geometry.page_size()};
    return RelocateBtreePageWithScratch(owner, geometry, from_page, to_page,
                                        page_copy.mutable_view());
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<PageNumber> CreateAutoVacuumBtreeRoot(MutationPageOwner& owner, BtreePageGeometry geometry,
                                             bool table) {
  const std::uint64_t checkpoint = owner.operation_checkpoint();
  const auto fail = [&owner, checkpoint](Error error) -> Result<PageNumber> {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };

  const bool p1_already_owned = owner.Find(PageNumber{1U}).has_value();
  auto page_one_slot = OwnWrite(owner, PageNumber{1U});
  if (!page_one_slot.has_value()) {
    return fail(std::move(page_one_slot.error()));
  }
  const TemporaryOwnedPage p1_lease{owner, PageNumber{1U}, !p1_already_owned};
  auto page_one = owner.MutableBytes(*page_one_slot);
  if (!page_one.has_value()) {
    return fail(std::move(page_one.error()));
  }

  const std::uint32_t largest_root = Load32(*page_one, kHeaderLargestRootOffset);
  if (largest_root == 0U) {
    return fail(Error::Corruption("CreateAutoVacuumBtreeRoot called when auto_vacuum is disabled"));
  }
  std::uint32_t candidate = largest_root + 1U;
  while (true) {
    if (candidate > kMaximumPageNumber) {
      return fail(Error::TooLarge("database page-number space is exhausted"));
    }
    auto special = IsPointerMapOrLocking(PageNumber{candidate}, geometry);
    if (!special.has_value()) {
      return fail(std::move(special.error()));
    }
    if (!*special) {
      break;
    }
    ++candidate;
  }
  const PageNumber next_root{candidate};
  const std::uint32_t page_count = owner.pager().page_count();

  if (next_root.value() <= page_count) {
    auto entry = GetPointerMapEntry(owner, geometry, next_root);
    if (!entry.has_value()) {
      return fail(std::move(entry.error()));
    }
    if (entry->type == PointerMapType::FreePage) {
      if (auto removed = RemovePageFromFreelist(owner, geometry, next_root); !removed.has_value()) {
        return fail(std::move(removed.error()));
      }
    } else if (entry->type == PointerMapType::RootPage) {
      return fail(Error::Corruption("found root page above largest_root_page"));
    } else {
      auto dest = AllocateBtreePage(owner, geometry);
      if (!dest.has_value()) {
        return fail(std::move(dest.error()));
      }
      const TemporaryOwnedPage dest_lease{owner, dest->page_number, true};
      if (auto relocated = RelocateBtreePage(owner, geometry, next_root, dest->page_number);
          !relocated.has_value()) {
        return fail(std::move(relocated.error()));
      }
    }
  } else {
    while (owner.pager().page_count() < next_root.value()) {
      auto slot = owner.AllocatePage();
      if (!slot.has_value()) {
        return fail(std::move(slot.error()));
      }
      auto frame = owner.Frame(*slot);
      if (!frame.has_value()) {
        owner.Release(*slot);
        return fail(std::move(frame.error()));
      }
      const PageNumber allocated = frame->get().page_number();
      auto bytes = owner.MutableBytes(*slot);
      if (!bytes.has_value()) {
        owner.Release(*slot);
        return fail(std::move(bytes.error()));
      }
      owner.NoteMutation();
      std::ranges::fill(*bytes, std::byte{0});
      owner.Release(*slot);
      page_one = owner.MutableBytes(*page_one_slot);
      if (!page_one.has_value()) {
        return fail(std::move(page_one.error()));
      }
      Store32(*page_one, kHeaderPageCountOffset, owner.pager().page_count());
      if (allocated == next_root) {
        break;
      }
    }
  }

  {
    const bool root_owned = owner.Find(next_root).has_value();
    auto root_slot = OwnWrite(owner, next_root);
    if (!root_slot.has_value()) {
      return fail(std::move(root_slot.error()));
    }
    const TemporaryOwnedPage root_lease{owner, next_root, !root_owned};
    auto initialized = MutableBtreePage::Initialize(
        owner, *root_slot, geometry, table ? BtreePageType::LeafTable : BtreePageType::LeafIndex);
    if (!initialized.has_value()) {
      return fail(std::move(initialized.error()));
    }
  }

  if (auto st =
          PutPointerMapEntry(owner, geometry, next_root, PointerMapType::RootPage, PageNumber{0U});
      !st.has_value()) {
    return fail(std::move(st.error()));
  }
  page_one = owner.MutableBytes(*page_one_slot);
  if (!page_one.has_value()) {
    return fail(std::move(page_one.error()));
  }
  owner.NoteMutation();
  Store32(*page_one, kHeaderLargestRootOffset, next_root.value());
  return next_root;
}

Result<std::optional<BtreeRelocatedRoot>> DropBtreeAndCompactRoot(MutationPageOwner& owner,
                                                                  BtreePageGeometry geometry,
                                                                  PageNumber root_page,
                                                                  bool allow_relocate_largest) {
  const std::uint64_t checkpoint = owner.operation_checkpoint();
  const auto fail = [&owner, checkpoint](Error error) -> Result<std::optional<BtreeRelocatedRoot>> {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  try {
    if (auto dropped = DropBtree(owner, geometry, root_page); !dropped.has_value()) {
      return std::unexpected(std::move(dropped.error()));
    }
    if (!IsAutoVacuumActive(owner)) {
      return std::optional<BtreeRelocatedRoot>{};
    }

    const bool p1_already_owned = owner.Find(PageNumber{1U}).has_value();
    auto page_one_slot = OwnWrite(owner, PageNumber{1U});
    if (!page_one_slot.has_value()) {
      return fail(std::move(page_one_slot.error()));
    }
    const TemporaryOwnedPage p1_lease{owner, PageNumber{1U}, !p1_already_owned};
    auto page_one = owner.MutableBytes(*page_one_slot);
    if (!page_one.has_value()) {
      return fail(std::move(page_one.error()));
    }
    const std::uint32_t largest_root = Load32(*page_one, kHeaderLargestRootOffset);
    if (largest_root <= 1U) {
      return std::optional<BtreeRelocatedRoot>{};
    }

    if (root_page.value() == largest_root) {
      auto new_largest = FindLargestRootAtOrBelow(owner, geometry, largest_root - 1U);
      if (!new_largest.has_value()) {
        return fail(std::move(new_largest.error()));
      }
      page_one = owner.MutableBytes(*page_one_slot);
      if (!page_one.has_value()) {
        return fail(std::move(page_one.error()));
      }
      owner.NoteMutation();
      Store32(*page_one, kHeaderLargestRootOffset, new_largest->value());
      return std::optional<BtreeRelocatedRoot>{};
    }

    if (!allow_relocate_largest || root_page.value() > largest_root) {
      return std::optional<BtreeRelocatedRoot>{};
    }

    const PageNumber src_root{largest_root};
    auto src_entry = GetPointerMapEntry(owner, geometry, src_root);
    if (!src_entry.has_value()) {
      return fail(std::move(src_entry.error()));
    }
    if (src_entry->type != PointerMapType::RootPage) {
      auto new_largest = FindLargestRootAtOrBelow(owner, geometry, largest_root - 1U);
      if (!new_largest.has_value()) {
        return fail(std::move(new_largest.error()));
      }
      page_one = owner.MutableBytes(*page_one_slot);
      if (!page_one.has_value()) {
        return fail(std::move(page_one.error()));
      }
      owner.NoteMutation();
      Store32(*page_one, kHeaderLargestRootOffset, new_largest->value());
      return std::optional<BtreeRelocatedRoot>{};
    }

    // Move live root at largest_root down into the just-freed root_page slot.
    if (auto removed = RemovePageFromFreelist(owner, geometry, root_page); !removed.has_value()) {
      return fail(std::move(removed.error()));
    }
    ByteBuffer root_copy{geometry.page_size()};
    {
      const bool src_owned = owner.Find(src_root).has_value();
      auto src_slot = OwnRead(owner, src_root);
      if (!src_slot.has_value()) {
        return fail(std::move(src_slot.error()));
      }
      const TemporaryOwnedPage src_lease{owner, src_root, !src_owned};
      auto src_frame = owner.Frame(*src_slot);
      if (!src_frame.has_value()) {
        return fail(std::move(src_frame.error()));
      }
      std::memcpy(root_copy.mutable_view().data(), src_frame->get().bytes().data(),
                  geometry.page_size().value());
    }
    {
      const bool dst_owned = owner.Find(root_page).has_value();
      auto dst_slot = OwnWrite(owner, root_page);
      if (!dst_slot.has_value()) {
        return fail(std::move(dst_slot.error()));
      }
      const TemporaryOwnedPage dst_lease{owner, root_page, !dst_owned};
      auto dst_bytes = owner.MutableBytes(*dst_slot);
      if (!dst_bytes.has_value()) {
        return fail(std::move(dst_bytes.error()));
      }
      owner.NoteMutation();
      std::memcpy(dst_bytes->data(), root_copy.view().data(), geometry.page_size().value());
    }
    if (auto st = PutPointerMapEntry(owner, geometry, root_page, PointerMapType::RootPage,
                                     PageNumber{0U});
        !st.has_value()) {
      return fail(std::move(st.error()));
    }
    if (auto st = UpdatePageOwnedPointerMaps(owner, geometry, root_page, root_copy.view());
        !st.has_value()) {
      return fail(std::move(st.error()));
    }
    if (auto freed = FreeBtreePage(owner, geometry, src_root); !freed.has_value()) {
      return fail(std::move(freed.error()));
    }
    auto new_largest = FindLargestRootAtOrBelow(owner, geometry, largest_root - 1U);
    if (!new_largest.has_value()) {
      return fail(std::move(new_largest.error()));
    }
    page_one = owner.MutableBytes(*page_one_slot);
    if (!page_one.has_value()) {
      return fail(std::move(page_one.error()));
    }
    owner.NoteMutation();
    Store32(*page_one, kHeaderLargestRootOffset, new_largest->value());
    return BtreeRelocatedRoot{.from = src_root, .to = root_page};
  } catch (const std::bad_alloc&) {
    return fail(Error::OutOfMemory());
  }
}

Result<std::uint32_t> RunIncrementalVacuumPages(Pager& pager, BtreeDatabase* database,
                                                BtreePageGeometry geometry,
                                                std::uint32_t max_pages) {
  if (pager.page_count() <= 1U || pager.header() == nullptr ||
      pager.header()->largest_root_page().value() == 0U) {
    return std::uint32_t{0U};
  }

  std::uint32_t freed_pages = 0U;
  std::uint32_t logical_page_count = pager.page_count();
  std::optional<ByteBuffer> page_copy;
  try {
    page_copy.emplace(geometry.page_size());
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
  {
    MutationPageOwner owner{pager, database};
    auto p1_slot = OwnRead(owner, PageNumber{1U});
    if (!p1_slot.has_value()) {
      return std::unexpected(std::move(p1_slot.error()));
    }
    bool p1_promoted = false;
    const std::uint64_t checkpoint = owner.mutation_sequence();
    const auto fail = [&owner, checkpoint](Error error) -> Result<std::uint32_t> {
      owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
      return std::unexpected(std::move(error));
    };

    try {
      while (max_pages == 0U || freed_pages < max_pages) {
        auto p1_frame = owner.Frame(*p1_slot);
        if (!p1_frame.has_value()) {
          return fail(std::move(p1_frame.error()));
        }
        const std::uint32_t free_count =
            Load32(p1_frame->get().bytes(), kHeaderFreelistCountOffset);
        if (free_count == 0U) {
          break;
        }

        std::uint32_t last_pg = logical_page_count;
        while (last_pg > 1U) {
          auto special = IsPointerMapOrLocking(PageNumber{last_pg}, geometry);
          if (!special.has_value()) {
            return fail(std::move(special.error()));
          }
          if (!*special) {
            break;
          }
          --last_pg;
        }
        if (last_pg <= 1U) {
          break;
        }

        auto entry = GetPointerMapEntry(owner, geometry, PageNumber{last_pg});
        if (!entry.has_value()) {
          return fail(std::move(entry.error()));
        }
        if (entry->type == PointerMapType::RootPage) {
          break;
        }

        if (entry->type == PointerMapType::FreePage) {
          if (auto removed = RemovePageFromFreelist(owner, geometry, PageNumber{last_pg});
              !removed.has_value()) {
            return fail(std::move(removed.error()));
          }
        } else {
          auto dest = AllocateBtreePage(owner, geometry);
          if (!dest.has_value()) {
            return fail(std::move(dest.error()));
          }
          const TemporaryOwnedPage dest_lease{owner, dest->page_number, true};
          if (dest->page_number.value() >= last_pg) {
            return fail(
                Error::Corruption("incremental vacuum allocated destination beyond tail page"));
          }
          if (auto relocated =
                  RelocateBtreePageWithScratch(owner, geometry, PageNumber{last_pg},
                                               dest->page_number, page_copy->mutable_view());
              !relocated.has_value()) {
            return fail(std::move(relocated.error()));
          }
        }

        std::uint32_t new_page_count = last_pg - 1U;
        while (new_page_count > 1U) {
          auto special = IsPointerMapOrLocking(PageNumber{new_page_count}, geometry);
          if (!special.has_value()) {
            return fail(std::move(special.error()));
          }
          if (!*special) {
            break;
          }
          --new_page_count;
        }

        if (!p1_promoted) {
          auto p1_write = owner.Promote(*p1_slot);
          if (!p1_write.has_value()) {
            return fail(std::move(p1_write.error()));
          }
          p1_promoted = true;
        }
        logical_page_count = new_page_count;
        ++freed_pages;
      }

      if (freed_pages > 0U) {
        auto p1_bytes = owner.MutableBytes(*p1_slot);
        if (!p1_bytes.has_value()) {
          return fail(std::move(p1_bytes.error()));
        }
        owner.NoteMutation();
        Store32(*p1_bytes, kHeaderPageCountOffset, logical_page_count);
        const std::uint32_t largest_root = Load32(*p1_bytes, kHeaderLargestRootOffset);
        if (largest_root > logical_page_count) {
          auto resynced = FindLargestRootAtOrBelow(owner, geometry, logical_page_count);
          if (!resynced.has_value()) {
            return fail(std::move(resynced.error()));
          }
          p1_bytes = owner.MutableBytes(*p1_slot);
          if (!p1_bytes.has_value()) {
            return fail(std::move(p1_bytes.error()));
          }
          Store32(*p1_bytes, kHeaderLargestRootOffset, resynced->value());
        }
      }
    } catch (const std::bad_alloc&) {
      return fail(Error::OutOfMemory());
    }
  }

  if (freed_pages > 0U) {
    if (auto shrunk = pager.ShrinkPageCount(logical_page_count); !shrunk.has_value()) {
      pager.ReportWriteCoordinatorFailure(shrunk.error().code());
      return std::unexpected(std::move(shrunk.error()));
    }
  }
  return freed_pages;
}

}  // namespace modern_sqlite::btree_internal
