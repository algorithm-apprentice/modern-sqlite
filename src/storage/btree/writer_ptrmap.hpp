#ifndef MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_PTRMAP_HPP_
#define MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_PTRMAP_HPP_

#include <cstdint>
#include <optional>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {
class Pager;
class BtreeDatabase;
}  // namespace modern_sqlite

namespace modern_sqlite::btree_internal {

class MutationPageOwner;

struct InitializedDatabaseState {
  DatabaseHeader header;
  BtreePageGeometry geometry;
  RecordCodecOptions record_options;
};

[[nodiscard]] Result<InitializedDatabaseState> InitializeBtreeDatabasePageOne(
    Pager& pager, BtreeDatabaseOptions options);

[[nodiscard]] Status ValidateWritableDatabaseHeader(const Pager& pager,
                                                    const DatabaseHeader& header,
                                                    BtreePageGeometry geometry);

[[nodiscard]] Result<std::uint32_t> RunAutoVacuumOnCommitImpl(BtreeDatabase& database);

[[nodiscard]] bool IsAutoVacuumActive(const MutationPageOwner& owner) noexcept;

[[nodiscard]] Status PutPointerMapEntry(MutationPageOwner& owner, BtreePageGeometry geometry,
                                        PageNumber target, PointerMapType type, PageNumber parent);

[[nodiscard]] Result<PointerMapEntry> GetPointerMapEntry(MutationPageOwner& owner,
                                                         BtreePageGeometry geometry,
                                                         PageNumber target);

[[nodiscard]] Status UpdateCellOverflowPointerMap(MutationPageOwner& owner,
                                                  BtreePageGeometry geometry, PageNumber owner_page,
                                                  BtreePageType page_type, ByteView cell_bytes);

[[nodiscard]] Status UpdatePageOwnedPointerMaps(MutationPageOwner& owner,
                                                BtreePageGeometry geometry, PageNumber page_number,
                                                ByteView page_bytes);

[[nodiscard]] Status RemovePageFromFreelist(MutationPageOwner& owner, BtreePageGeometry geometry,
                                            PageNumber target);

[[nodiscard]] Status RelocateBtreePage(MutationPageOwner& owner, BtreePageGeometry geometry,
                                       PageNumber from_page, PageNumber to_page);

[[nodiscard]] Result<PageNumber> CreateAutoVacuumBtreeRoot(MutationPageOwner& owner,
                                                           BtreePageGeometry geometry, bool table);

[[nodiscard]] Result<std::optional<BtreeRelocatedRoot>> DropBtreeAndCompactRoot(
    MutationPageOwner& owner, BtreePageGeometry geometry, PageNumber root_page,
    bool allow_relocate_largest);

[[nodiscard]] Result<std::uint32_t> RunIncrementalVacuumPages(Pager& pager, BtreeDatabase* database,
                                                              BtreePageGeometry geometry,
                                                              std::uint32_t max_pages);

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_PTRMAP_HPP_
