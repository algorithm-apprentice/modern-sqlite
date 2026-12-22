#ifndef MODERN_SQLITE_STORAGE_BTREE_CURSOR_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_CURSOR_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {

class BtreePageView;

inline constexpr std::size_t kMaximumBtreeDepth = 20;

enum class BtreeSeekMode : std::uint8_t {
  Equal,
  GreaterOrEqual,
  Greater,
  LessOrEqual,
  Less,
};

class BtreePayloadView final {
 public:
  [[nodiscard]] constexpr ByteCount size() const noexcept { return size_; }
  [[nodiscard]] constexpr ByteView local_bytes() const noexcept { return local_bytes_; }
  [[nodiscard]] constexpr bool is_fully_local() const noexcept {
    return size_.value() == local_bytes_.size();
  }

 private:
  friend class TableBtreeCursor;
  friend class TableBtreeMutationCursor;
  friend class IndexBtreeCursor;

  constexpr BtreePayloadView(ByteCount size, ByteView local_bytes) noexcept
      : size_(size), local_bytes_(local_bytes) {}

  ByteCount size_;
  ByteView local_bytes_;
};

struct BtreeSeekLocalResult {
  bool found = false;
  bool has_local = false;
  ByteView local_payload{};
  std::int64_t rowid = 0;
  PageNumber leaf_page{};
  std::size_t cell_index = 0;
};

struct BtreeLeafBatch {
  const BtreePageView* page = nullptr;
  std::size_t current_index = 0;
  std::size_t cell_count = 0;
};

class TableBtreeCursor final {
 private:
  struct Impl;

  explicit TableBtreeCursor(std::unique_ptr<Impl> impl) noexcept;

 public:
  [[nodiscard]] static Result<TableBtreeCursor> Open(BtreeDatabase& database, PageNumber root_page);

  TableBtreeCursor(const TableBtreeCursor&) = delete;
  TableBtreeCursor& operator=(const TableBtreeCursor&) = delete;
  TableBtreeCursor(TableBtreeCursor&&) noexcept;
  TableBtreeCursor& operator=(TableBtreeCursor&&) noexcept;
  ~TableBtreeCursor();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool is_allocated() const noexcept { return impl_ != nullptr; }
  void Close() noexcept;
  [[nodiscard]] Status Reopen(BtreeDatabase& database, PageNumber root_page);
  [[nodiscard]] bool TryReopenFast(BtreeDatabase& database, PageNumber root_page) noexcept;
  [[nodiscard]] bool HasMoved() const noexcept;
  // Includes a nearby row awaiting directional movement after the original was deleted.
  [[nodiscard]] bool HasPosition() const noexcept;
  // Returns true only when the original row still exists.
  [[nodiscard]] Result<bool> RestorePosition();
  [[nodiscard]] Status ClearPosition();
  void ParkPosition() noexcept;
  // Counts physical entries by page and invalidates the current row position.
  [[nodiscard]] Result<std::uint64_t> CountEntries();
  [[nodiscard]] Result<bool> First();
  [[nodiscard]] Result<bool> Last();
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] bool TryNextLeafLocal(ByteView& local_payload_out,
                                      std::int64_t* rowid_out = nullptr) noexcept;
  [[nodiscard]] bool TryPreviousLeafLocal(ByteView& local_payload_out,
                                          std::int64_t* rowid_out = nullptr) noexcept;
  [[nodiscard]] bool TryBorrowLocalPayload(ByteView& local_payload_out,
                                           std::int64_t* rowid_out = nullptr) const noexcept;
  [[nodiscard]] bool TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept;
  void CommitLeafIndex(std::size_t cell_index) noexcept;
  [[nodiscard]] Result<bool> Previous();
  [[nodiscard]] Result<bool> Seek(std::int64_t rowid, BtreeSeekMode mode);
  [[nodiscard]] Result<BtreeSeekLocalResult> SeekWithLocal(std::int64_t rowid, BtreeSeekMode mode);
  [[nodiscard]] bool TrySeekEqualLocalFast(std::int64_t rowid, BtreeSeekLocalResult& out) noexcept;
  // Zero-pin table lookup via Pager::TryPeekCachedFrame; does not modify cursor frames.
  [[nodiscard]] bool TryPeekEqualLocalFast(std::int64_t rowid,
                                           BtreeSeekLocalResult& out) const noexcept;
  [[nodiscard]] bool TryCurrentLeafPosition(PageNumber& leaf_page_out,
                                            std::size_t& cell_index_out) const noexcept;

  [[nodiscard]] Result<std::int64_t> rowid() const;
  // Logical database-byte offset, including for memory databases.
  [[nodiscard]] Result<FileOffset> payload_offset() const;
  // Borrowed bytes expire on movement, destruction, a peer mutation attempt on this tree,
  // or coordinated cursor saving/tripping.
  [[nodiscard]] Result<BtreePayloadView> payload() const;
  [[nodiscard]] Status ReadPayload(ByteOffset offset, MutableByteView destination);
  [[nodiscard]] Result<ByteBuffer> CopyPayload();

 private:
  std::unique_ptr<Impl> impl_;
};

class IndexBtreeCursor final {
 private:
  struct Impl;

  explicit IndexBtreeCursor(std::unique_ptr<Impl> impl) noexcept;

 public:
  [[nodiscard]] static Result<IndexBtreeCursor> Open(BtreeDatabase& database, PageNumber root_page,
                                                     IndexComparisonInfo comparison_info);

  IndexBtreeCursor(const IndexBtreeCursor&) = delete;
  IndexBtreeCursor& operator=(const IndexBtreeCursor&) = delete;
  IndexBtreeCursor(IndexBtreeCursor&&) noexcept;
  IndexBtreeCursor& operator=(IndexBtreeCursor&&) noexcept;
  ~IndexBtreeCursor();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool is_allocated() const noexcept { return impl_ != nullptr; }
  void Close() noexcept;
  void CloseForReuse() noexcept;
  [[nodiscard]] Status Reopen(BtreeDatabase& database, PageNumber root_page,
                              IndexComparisonInfo comparison_info);
  [[nodiscard]] Status Reopen(BtreeDatabase& database, PageNumber root_page);
  [[nodiscard]] bool TryReopenFast(BtreeDatabase& database, PageNumber root_page) noexcept;
  [[nodiscard]] bool TryReopenFast(BtreeDatabase& database, PageNumber root_page,
                                   IndexComparisonInfo& comparison_info) noexcept;
  [[nodiscard]] bool HasMoved() const noexcept;
  // Includes a nearby entry awaiting directional movement after deletion.
  [[nodiscard]] bool HasPosition() const noexcept;
  // Returns true only when the original encoded-key identity still exists.
  [[nodiscard]] Result<bool> RestorePosition();
  [[nodiscard]] Status ClearPosition();
  void ParkPosition() noexcept;
  // Counts physical entries by page and invalidates the current row position.
  [[nodiscard]] Result<std::uint64_t> CountEntries();
  [[nodiscard]] Result<bool> First();
  [[nodiscard]] Result<bool> Last();
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] bool TryNextLeafLocal(ByteView& local_payload_out) noexcept;
  [[nodiscard]] bool TryPreviousLeafLocal(ByteView& local_payload_out) noexcept;
  [[nodiscard]] bool TryBorrowLocalPayload(ByteView& local_payload_out) const noexcept;
  [[nodiscard]] bool TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept;
  void CommitLeafIndex(std::size_t cell_index) noexcept;
  [[nodiscard]] Result<bool> Previous();
  [[nodiscard]] Result<bool> Seek(std::span<const SqlValue> key, BtreeSeekMode mode);
  [[nodiscard]] Result<BtreeSeekLocalResult> SeekWithLocal(std::span<const SqlValue> key,
                                                           BtreeSeekMode mode);
  [[nodiscard]] bool TrySeekInt64EqualLocalFast(std::int64_t key,
                                                BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TryPeekInt64EqualLocalFast(std::int64_t key,
                                                BtreeSeekLocalResult& out) const noexcept;
  [[nodiscard]] bool TrySeekInt64GeLocalFast(std::int64_t key, BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TrySeekInt64LeLocalFast(std::int64_t key, BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TrySeekEqualLocalFast(std::span<const SqlValue> key,
                                           BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TryPeekEqualLocalFast(std::span<const SqlValue> key,
                                           BtreeSeekLocalResult& out) const noexcept;
  [[nodiscard]] bool TrySeekGeLocalFast(std::span<const SqlValue> key,
                                        BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] Result<std::weak_ordering> CompareCurrent(std::span<const SqlValue> key);
  // Returns the ordering of the current stored record relative to the encoded key prefix.
  [[nodiscard]] Result<std::weak_ordering> CompareCurrentRecordPrefix(const RecordView& key,
                                                                      std::size_t key_field_count);
  // Borrows the current page or scratch until movement or scratch modification.
  [[nodiscard]] Result<RecordPrefixView> ReadRecordPrefix(std::size_t requested_fields,
                                                          ByteBuffer& scratch,
                                                          ByteCount maximum_record_bytes);

  // Borrowed bytes expire on movement, destruction, a peer mutation attempt on this tree,
  // or coordinated cursor saving/tripping.
  [[nodiscard]] Result<BtreePayloadView> payload() const;
  [[nodiscard]] Status ReadPayload(ByteOffset offset, MutableByteView destination);
  [[nodiscard]] Result<ByteBuffer> CopyPayload();

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_BTREE_CURSOR_HPP_
