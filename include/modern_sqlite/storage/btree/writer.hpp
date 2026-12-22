#ifndef MODERN_SQLITE_STORAGE_BTREE_WRITER_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_WRITER_HPP_

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {

class Pager;
class BtreeDatabase;
class TableBtreeWriter;
class TableBtreeMutationCursor;
class IndexBtreeWriter;
class IndexBtreeAppendCursor;

namespace transaction_detail {
class CoordinatorState;
}

namespace btree_internal {
class BtreeWriterCore;
struct FastRootEntry;
enum class BtreeInsertMode : std::uint8_t;
}  // namespace btree_internal

enum class BtreeInsertMode : std::uint8_t {
  InsertOnly,
  Replace,
};

struct BtreeDatabaseOptions {
  ByteCount reserved_bytes{0};
  DatabaseSchemaFormat schema_format = DatabaseSchemaFormat::Four;
  DatabaseTextEncoding text_encoding = DatabaseTextEncoding::Utf8;
  AutoVacuumMode auto_vacuum = AutoVacuumMode::None;
};

struct BtreeRelocatedRoot {
  PageNumber from;
  PageNumber to;
};

struct TableBtreeMutationRow {
  std::int64_t rowid;
  ByteView payload;
};

struct BulkIndexInt64Pair {
  std::int64_t key = 0;
  std::int64_t rowid = 0;
};

struct BulkIndexRealPair {
  double key = 0.0;
  std::int64_t int_key = 0;
  std::int64_t rowid = 0;
  bool is_integer = false;
};

struct TableLeafHint {
  PageNumber leaf_page{};
  std::size_t cell_index = 0;
  std::uint32_t local_payload_offset = 0;
  std::uint32_t local_payload_size = 0;
  bool has_local_payload = false;
};

enum class IndexFastMutationStatus : std::uint8_t {
  Fallback,
  Done,
  Duplicate,
  NotFound,
};

// Non-owning handle caching a validated root entry for a single live BtreeWriterCore.
// Safe to retain across statement resets because every lookup verifies core_instance_id_,
// core_generation_, root_page_, and entry_->incarnation before dereferencing entry_.
class FastWriteRootHandle final {
 public:
  FastWriteRootHandle() noexcept = default;

  [[nodiscard]] bool valid() const noexcept { return entry_ != nullptr; }
  [[nodiscard]] PageNumber root_page() const noexcept { return root_page_; }
  void Reset() noexcept {
    core_instance_id_ = 0U;
    core_generation_ = 0U;
    incarnation_ = 0U;
    entry_ = nullptr;
    root_page_ = PageNumber{};
    is_table_ = false;
  }

 private:
  friend class BtreeWriteSession;
  friend class btree_internal::BtreeWriterCore;

  std::uint64_t core_instance_id_ = 0U;
  std::uint64_t core_generation_ = 0U;
  std::uint64_t incarnation_ = 0U;
  btree_internal::FastRootEntry* entry_ = nullptr;
  PageNumber root_page_{};
  bool is_table_ = false;
};

class BtreeWriteSession final {
 public:
  [[nodiscard]] static Result<BtreeWriteSession> Open(BtreeDatabase& database);

  BtreeWriteSession(const BtreeWriteSession&) = delete;
  BtreeWriteSession& operator=(const BtreeWriteSession&) = delete;
  BtreeWriteSession(BtreeWriteSession&&) noexcept = default;
  BtreeWriteSession& operator=(BtreeWriteSession&&) noexcept = default;
  ~BtreeWriteSession() = default;

  [[nodiscard]] bool requires_rollback() const noexcept;

  [[nodiscard]] Status InitializeDatabase(BtreeDatabaseOptions options = {});
  [[nodiscard]] Result<TableBtreeWriter> CreateTableBtree();
  [[nodiscard]] Result<IndexBtreeWriter> CreateIndexBtree(IndexComparisonInfo comparison_info);
  [[nodiscard]] Result<TableBtreeWriter> OpenTableBtree(PageNumber root_page);
  [[nodiscard]] bool TryOpenTableBtreeFast(PageNumber root_page,
                                           std::optional<TableBtreeWriter>& out) noexcept;
  [[nodiscard]] bool TryInsertTableRightmostFast(PageNumber root_page, std::int64_t rowid,
                                                 ByteView payload) noexcept;
  [[nodiscard]] bool TryValidateTableWriteRootFast(PageNumber root_page) noexcept;
  [[nodiscard]] bool TryOpenWriteRootFast(PageNumber root_page, bool is_table) noexcept;
  [[nodiscard]] bool TryOpenFastWriteRoot(PageNumber root_page, bool is_table,
                                          FastWriteRootHandle& handle) noexcept;
  [[nodiscard]] bool TryContainsTableRowIdFast(const FastWriteRootHandle& handle,
                                               std::int64_t rowid, bool& found_out,
                                               TableLeafHint* hint_out = nullptr) noexcept;
  [[nodiscard]] bool TryPeekTableRowFast(const FastWriteRootHandle& handle, std::int64_t rowid,
                                         std::optional<TableLeafHint> hint, bool& found_out,
                                         ByteView& local_payload_out,
                                         TableLeafHint* hint_out = nullptr) noexcept;
  [[nodiscard]] bool TryInsertTableRightmostFast(const FastWriteRootHandle& handle,
                                                 std::int64_t rowid, ByteView payload) noexcept;
  [[nodiscard]] bool TryUpdateTableInPlaceFast(
      const FastWriteRootHandle& handle, std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] bool TryDeleteTableFast(const FastWriteRootHandle& handle, std::int64_t rowid,
                                        bool& deleted_out,
                                        std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] IndexFastMutationStatus TryInsertIndexFast(
      const FastWriteRootHandle& handle, std::span<const SqlValue> values,
      const IndexComparisonInfo& info,
      std::optional<std::size_t> unique_key_count = std::nullopt) noexcept;
  [[nodiscard]] IndexFastMutationStatus TryDeleteIndexFast(
      const FastWriteRootHandle& handle, std::span<const SqlValue> values,
      const IndexComparisonInfo& info) noexcept;
  [[nodiscard]] bool TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                               bool& found_out,
                                               TableLeafHint* hint_out = nullptr) noexcept;
  [[nodiscard]] bool TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                         std::optional<TableLeafHint> hint, bool& found_out,
                                         ByteView& local_payload_out,
                                         TableLeafHint* hint_out = nullptr) noexcept;
  [[nodiscard]] bool TryUpdateTableInPlaceFast(
      PageNumber root_page, std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] bool TryDeleteTableFast(PageNumber root_page, std::int64_t rowid, bool& deleted_out,
                                        std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] IndexFastMutationStatus TryInsertIndexFast(
      PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
      std::optional<std::size_t> unique_key_count = std::nullopt) noexcept;
  [[nodiscard]] IndexFastMutationStatus TryDeleteIndexFast(
      PageNumber root_page, std::span<const SqlValue> values,
      const IndexComparisonInfo& info) noexcept;
  [[nodiscard]] bool TryFindIndexPrefixRowIdFast(PageNumber root_page,
                                                 std::span<const SqlValue> key,
                                                 const IndexComparisonInfo& info,
                                                 std::optional<std::int64_t>& rowid_out) noexcept;
  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
      PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs);
  [[nodiscard]] Result<bool> TryBulkBuildRealIndex(PageNumber root_page,
                                                   std::span<const BulkIndexRealPair> sorted_pairs);
  [[nodiscard]] Result<IndexBtreeWriter> OpenIndexBtree(PageNumber root_page,
                                                        IndexComparisonInfo comparison_info);
  [[nodiscard]] bool TryOpenIndexBtreeFast(PageNumber root_page,
                                           const IndexComparisonInfo& comparison_info,
                                           std::optional<IndexBtreeWriter>& out) noexcept;
  [[nodiscard]] Status DropBtree(PageNumber root_page);
  [[nodiscard]] Result<std::optional<BtreeRelocatedRoot>> DropBtreeAndCompactRoot(
      PageNumber root_page);
  [[nodiscard]] Result<std::uint32_t> RunIncrementalVacuum(std::uint32_t max_pages = 0U);
  [[nodiscard]] static Result<std::uint32_t> RunAutoVacuumOnCommit(BtreeDatabase& database);

 private:
  friend class transaction_detail::CoordinatorState;

  [[nodiscard]] static Result<BtreeWriteSession> OpenManaged(BtreeDatabase& database);
  [[nodiscard]] Result<std::uint64_t> BeginManagedStatement();
  [[nodiscard]] bool TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept;
  void EndManagedStatement(std::uint64_t epoch) noexcept;
  [[nodiscard]] Status OnSavepointRollback();
  [[nodiscard]] Result<TableBtreeWriter> CreateTableBtreeForEpoch(std::uint64_t statement_epoch);
  [[nodiscard]] Result<IndexBtreeWriter> CreateIndexBtreeForEpoch(
      IndexComparisonInfo comparison_info, std::uint64_t statement_epoch);
  [[nodiscard]] Result<TableBtreeWriter> OpenTableBtreeForEpoch(PageNumber root_page,
                                                                std::uint64_t statement_epoch);
  [[nodiscard]] bool TryOpenTableBtreeFastForEpoch(PageNumber root_page,
                                                   std::uint64_t statement_epoch,
                                                   std::optional<TableBtreeWriter>& out) noexcept;
  [[nodiscard]] Result<IndexBtreeWriter> OpenIndexBtreeForEpoch(PageNumber root_page,
                                                                IndexComparisonInfo comparison_info,
                                                                std::uint64_t statement_epoch);
  [[nodiscard]] bool TryOpenIndexBtreeFastForEpoch(PageNumber root_page,
                                                   const IndexComparisonInfo& comparison_info,
                                                   std::uint64_t statement_epoch,
                                                   std::optional<IndexBtreeWriter>& out) noexcept;

  explicit BtreeWriteSession(std::shared_ptr<btree_internal::BtreeWriterCore> core) noexcept
      : core_(std::move(core)) {}

  std::shared_ptr<btree_internal::BtreeWriterCore> core_;
};

class TableBtreeWriter final {
 public:
  TableBtreeWriter(const TableBtreeWriter&) = delete;
  TableBtreeWriter& operator=(const TableBtreeWriter&) = delete;
  TableBtreeWriter(TableBtreeWriter&&) noexcept = default;
  TableBtreeWriter& operator=(TableBtreeWriter&&) noexcept = default;
  ~TableBtreeWriter() = default;

  [[nodiscard]] PageNumber root_page() const noexcept { return root_page_; }
  [[nodiscard]] bool requires_rollback() const noexcept;

  [[nodiscard]] Result<bool> ContainsRowId(std::int64_t rowid) const;
  [[nodiscard]] bool TryContainsRowIdFast(std::int64_t rowid, bool& found_out,
                                          TableLeafHint* hint_out = nullptr) const noexcept;
  [[nodiscard]] Result<std::optional<std::int64_t>> MaxRowId() const;
  [[nodiscard]] Status Insert(std::int64_t rowid, ByteView payload,
                              BtreeInsertMode mode = BtreeInsertMode::InsertOnly);
  [[nodiscard]] bool TryInsertRightmostFast(std::int64_t rowid, ByteView payload) noexcept;
  [[nodiscard]] Result<bool> UpdateExisting(std::int64_t rowid, ByteView payload,
                                            std::optional<TableLeafHint> leaf_hint = std::nullopt);
  [[nodiscard]] bool TryUpdateExistingInPlaceFast(
      std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> leaf_hint = std::nullopt) noexcept;
  [[nodiscard]] Result<bool> Delete(std::int64_t rowid);
  [[nodiscard]] bool TryDeleteFast(std::int64_t rowid, bool& deleted_out,
                                   std::optional<TableLeafHint> leaf_hint = std::nullopt) noexcept;
  [[nodiscard]] Result<TableBtreeMutationCursor> OpenMutationCursor();
  [[nodiscard]] Result<std::uint64_t> Clear();
  [[nodiscard]] Status Drop();

 private:
  friend class BtreeWriteSession;
  friend class TableBtreeMutationCursor;

  TableBtreeWriter(std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
                   std::uint64_t incarnation, std::uint64_t statement_epoch) noexcept
      : core_(std::move(core)),
        root_page_(root_page),
        incarnation_(incarnation),
        statement_epoch_(statement_epoch) {}

  std::shared_ptr<btree_internal::BtreeWriterCore> core_;
  PageNumber root_page_;
  std::uint64_t incarnation_ = 0;
  std::uint64_t statement_epoch_ = 0;
};

class TableBtreeMutationCursor final {
 public:
  TableBtreeMutationCursor(const TableBtreeMutationCursor&) = delete;
  TableBtreeMutationCursor& operator=(const TableBtreeMutationCursor&) = delete;
  TableBtreeMutationCursor(TableBtreeMutationCursor&&) noexcept;
  TableBtreeMutationCursor& operator=(TableBtreeMutationCursor&&) noexcept;
  ~TableBtreeMutationCursor();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool HasMoved() const noexcept;
  // Includes a nearby row awaiting movement after the original was deleted.
  [[nodiscard]] bool HasPosition() const noexcept;
  // Returns true only when the original row still exists.
  [[nodiscard]] Result<bool> RestorePosition();
  [[nodiscard]] Result<bool> First();
  [[nodiscard]] Result<bool> Seek(std::int64_t rowid, BtreeSeekMode mode);
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] bool TryBorrowLocalPayload(ByteView& payload_out,
                                           std::int64_t* rowid_out = nullptr) const noexcept;
  [[nodiscard]] bool TryNextLocalFast(bool& has_next_out, ByteView& payload_out,
                                      std::int64_t& rowid_out) noexcept;
  [[nodiscard]] Result<std::int64_t> rowid();
  [[nodiscard]] Result<FileOffset> payload_offset();
  // Borrowed cell bytes expire on movement, peer saving/tripping, or mutation.
  [[nodiscard]] Result<BtreePayloadView> payload();
  [[nodiscard]] Status ReadPayload(ByteOffset offset, MutableByteView destination);
  // The payload expires on movement, destruction, or any mutation attempt on this tree.
  [[nodiscard]] Result<TableBtreeMutationRow> row();
  [[nodiscard]] Status ReplaceCurrent(ByteView payload);
  [[nodiscard]] bool TryReplaceCurrentFast(ByteView payload) noexcept;
  [[nodiscard]] Result<bool> DeleteAndNext();
  [[nodiscard]] bool TryDeleteAndNextFast(bool& has_next_out) noexcept;

 private:
  friend class TableBtreeWriter;

  class Impl;

  explicit TableBtreeMutationCursor(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class IndexBtreeWriter final {
 public:
  IndexBtreeWriter(const IndexBtreeWriter&) = delete;
  IndexBtreeWriter& operator=(const IndexBtreeWriter&) = delete;
  IndexBtreeWriter(IndexBtreeWriter&&) noexcept = default;
  IndexBtreeWriter& operator=(IndexBtreeWriter&&) noexcept = default;
  ~IndexBtreeWriter() = default;

  [[nodiscard]] PageNumber root_page() const noexcept { return root_page_; }
  [[nodiscard]] bool requires_rollback() const noexcept;
  [[nodiscard]] const IndexComparisonInfo& comparison_info() const noexcept {
    return comparison_info_;
  }

  using FastMutationStatus = IndexFastMutationStatus;

  [[nodiscard]] Result<std::optional<std::int64_t>> FindPrefixRowId(std::span<const SqlValue> key);
  [[nodiscard]] bool TryFindPrefixRowIdFast(std::span<const SqlValue> key,
                                            std::optional<std::int64_t>& rowid_out) const noexcept;
  [[nodiscard]] Status Insert(std::span<const SqlValue> values);
  [[nodiscard]] Status InsertSlow(std::span<const SqlValue> values);
  [[nodiscard]] FastMutationStatus TryInsertFast(
      std::span<const SqlValue> values,
      std::optional<std::size_t> unique_key_count = std::nullopt) noexcept;
  // Encoded operations use the writer's columns as a unique comparison prefix
  // and may store additional payload fields. Do not mix them with SqlValue mutations.
  [[nodiscard]] Status InsertEncoded(ByteView record);
  // Returns true for insertion, false for replacement of an equivalent prefix.
  [[nodiscard]] Result<bool> InsertOrReplaceEncoded(ByteView record);
  // Returns false without mutation when an equivalent prefix already exists.
  [[nodiscard]] Result<bool> InsertIfAbsentEncoded(ByteView record);
  // Opens an empty root and retains its page pins until cursor destruction.
  [[nodiscard]] Result<IndexBtreeAppendCursor> OpenAppendCursor();
  [[nodiscard]] Result<bool> ContainsEncoded(ByteView key);
  [[nodiscard]] Status ReplaceEncoded(ByteView record);
  [[nodiscard]] Result<bool> Delete(std::span<const SqlValue> values);
  [[nodiscard]] Result<bool> DeleteSlow(std::span<const SqlValue> values);
  [[nodiscard]] FastMutationStatus TryDeleteFast(std::span<const SqlValue> values) noexcept;
  [[nodiscard]] Result<bool> DeleteEncoded(ByteView record);
  [[nodiscard]] Result<bool> DeleteLast();
  [[nodiscard]] Result<std::uint64_t> Clear();
  [[nodiscard]] Status Drop();

 private:
  friend class BtreeWriteSession;

  [[nodiscard]] Result<bool> InsertEncodedRecord(ByteView record,
                                                 btree_internal::BtreeInsertMode mode);

  IndexBtreeWriter(std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
                   std::uint64_t incarnation, std::uint64_t statement_epoch,
                   IndexComparisonInfo comparison_info) noexcept
      : core_(std::move(core)),
        root_page_(root_page),
        incarnation_(incarnation),
        statement_epoch_(statement_epoch),
        comparison_info_(std::move(comparison_info)) {}

  std::shared_ptr<btree_internal::BtreeWriterCore> core_;
  PageNumber root_page_;
  std::uint64_t incarnation_ = 0;
  std::uint64_t statement_epoch_ = 0;
  IndexComparisonInfo comparison_info_;
};

class IndexBtreeAppendCursor final {
 public:
  IndexBtreeAppendCursor(const IndexBtreeAppendCursor&) = delete;
  IndexBtreeAppendCursor& operator=(const IndexBtreeAppendCursor&) = delete;
  IndexBtreeAppendCursor(IndexBtreeAppendCursor&&) noexcept;
  IndexBtreeAppendCursor& operator=(IndexBtreeAppendCursor&&) noexcept;
  ~IndexBtreeAppendCursor();

  // Borrows only for this call; complete physical keys must strictly increase.
  [[nodiscard]] Status AppendSorted(const RecordView& record);
  [[nodiscard]] Status AppendSortedEncoded(ByteView encoded, std::size_t expected_field_count);

 private:
  friend class IndexBtreeWriter;
  class Impl;

  explicit IndexBtreeAppendCursor(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_BTREE_WRITER_HPP_
