#ifndef MODERN_SQLITE_STORAGE_BTREE_DATABASE_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_DATABASE_HPP_

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/pager/pager.hpp"

namespace modern_sqlite {

class BtreeDatabaseTestPeer;

namespace btree_internal {
class CursorState;
class BtreeWriterCore;
}  // namespace btree_internal

enum class BtreeCursorTripMode : std::uint8_t {
  WriteOnly,
  All,
};

struct TablePeekLeafCache {
  std::uint64_t data_version = 0U;
  std::uint64_t write_generation = 0U;
  std::uint64_t invalidation_epoch = 0U;
  std::uint64_t leaf_hint_key = 0U;
  std::int64_t k_first = 0;
  std::int64_t k_last = 0;
  PageNumber root_page{};
  PageNumber leaf_page{};
  std::uint32_t page_count = 0U;
  std::uint32_t page_size = 0U;
  std::uint32_t usable_size = 0U;
  std::uint32_t locking_page = 0U;
  std::uint32_t cell_content_offset = 0U;
  std::uint16_t cell_ptr_offset = 0U;
  std::uint16_t leaf_cell_count = 0U;
  bool dense = false;
  bool valid = false;

  void Reset() noexcept { valid = false; }
};

// Externally serialized. The VFS outlives the database; cursors and pins close first.
class BtreeDatabase final {
 private:
  class ConstructionKey final {
    friend class BtreeDatabase;
    ConstructionKey() noexcept = default;
  };

 public:
  [[nodiscard]] static Result<std::unique_ptr<BtreeDatabase>> Open(Vfs& vfs, std::string_view path,
                                                                   PagerOptions options = {});
  [[nodiscard]] static Result<std::unique_ptr<BtreeDatabase>> OpenWritable(
      Vfs& vfs, std::string_view path, WritablePagerOptions options = {});
  [[nodiscard]] static Result<std::unique_ptr<BtreeDatabase>> OpenEphemeral(
      Vfs& services, PagerOptions options = {});
  [[nodiscard]] static Result<std::unique_ptr<BtreeDatabase>> OpenEphemeralMemory(
      Vfs& services, PagerOptions options = {});

  explicit BtreeDatabase(ConstructionKey) noexcept {}
  BtreeDatabase(const BtreeDatabase&) = delete;
  BtreeDatabase& operator=(const BtreeDatabase&) = delete;
  BtreeDatabase(BtreeDatabase&&) = delete;
  BtreeDatabase& operator=(BtreeDatabase&&) = delete;
  ~BtreeDatabase();

  [[nodiscard]] Pager& pager() noexcept;
  [[nodiscard]] const Pager& pager() const noexcept;
  [[nodiscard]] std::uint64_t cursor_invalidation_epoch() const noexcept {
    return cursor_invalidation_epoch_;
  }
  void NoteExternalMutation() noexcept { ++cursor_invalidation_epoch_; }
  [[nodiscard]] Status SaveAllCursors();
  [[nodiscard]] Status SaveCursorsOnRoot(PageNumber root);
  [[nodiscard]] Status RollbackToSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Status TripCursors(BtreeCursorTripMode mode);
  [[nodiscard]] Status PrepareRollbackCursors(std::optional<BtreeCursorTripMode> trip_mode);
  [[nodiscard]] bool TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid, bool& found_out,
                                         ByteView& local_payload_out,
                                         TablePeekLeafCache* leaf_cache = nullptr) const noexcept;

 private:
  friend class BtreeDatabaseTestPeer;
  friend class btree_internal::CursorState;
  friend class btree_internal::BtreeWriterCore;

  template <typename OpenPager>
  [[nodiscard]] static Result<std::unique_ptr<BtreeDatabase>> OpenWith(OpenPager&& open_pager);

  void RegisterCursor(btree_internal::CursorState& cursor) noexcept;
  void UnregisterCursor(btree_internal::CursorState& cursor) noexcept;
  void RelocateCursor(const btree_internal::CursorState* previous_identity,
                      btree_internal::CursorState& replacement) noexcept;
  [[nodiscard]] Status SaveCursors(PageNumber root, btree_internal::CursorState* except);
  void TripAllCursors(int sqlite_code) noexcept;
  [[nodiscard]] bool HasCursors(PageNumber root) const noexcept;
  [[nodiscard]] bool HasCursorsFast(PageNumber root) const noexcept {
    return cursors_ != nullptr && HasCursors(root);
  }

  std::unique_ptr<Pager> pager_;
  btree_internal::CursorState* cursors_ = nullptr;
  std::uint64_t cursor_invalidation_epoch_ = 0U;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_BTREE_DATABASE_HPP_
