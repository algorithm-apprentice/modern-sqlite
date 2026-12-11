#ifndef MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_CORE_HPP_
#define MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_CORE_HPP_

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
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite::btree_internal {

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

  BtreeWriterCore(BtreeDatabase& database, std::uint64_t generation, BtreeWriteWorkspace workspace,
                  std::optional<BtreePageGeometry> geometry, RecordCodecOptions record_options,
                  bool managed)
      : database_(&database),
        pager_(&database.pager()),
        pager_lifetime_(database.pager().lifetime_token()),
        generation_(generation),
        workspace_(std::move(workspace)),
        geometry_(geometry),
        record_options_(record_options),
        managed_(managed),
        primary_statement_active_(!managed) {}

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
    return database_ != nullptr && database_->HasCursors(root_page);
  }

  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
      PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs);
  [[nodiscard]] Result<bool> TryBulkBuildRealIndex(PageNumber root_page,
                                                   std::span<const BulkIndexRealPair> sorted_pairs);

  [[nodiscard]] bool TryFastRightmostTableInsertBorrowOnly(PageNumber root_page, std::int64_t rowid,
                                                           ByteView payload) noexcept;
  [[nodiscard]] bool TryFastTableReplaceInPlaceBorrowOnly(PageNumber root_page, std::int64_t rowid,
                                                          ByteView payload,
                                                          TableLeafHint hint) noexcept;
  [[nodiscard]] Result<bool> TryFastRightmostTableInsert(PageNumber root_page, std::int64_t rowid,
                                                         ByteView payload);
  [[nodiscard]] static bool TryParseCachedPage(const PageFrame& frame, PageNumber expected_page,
                                               BtreePageGeometry geometry,
                                               std::optional<BtreePageView>& out) noexcept;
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
  [[nodiscard]] RecordCodecOptions record_options() const noexcept { return record_options_; }
  [[nodiscard]] Result<WritableCursor> OpenTableCursor(MutationPageOwner& owner,
                                                       PageNumber root_page) const;
  [[nodiscard]] Result<WritableCursor> OpenIndexCursor(MutationPageOwner& owner,
                                                       PageNumber root_page,
                                                       IndexComparisonInfo comparison_info) const;
  [[nodiscard]] static Result<ReadPagePin> ReadPage1ForValidation(Pager& pager);

 private:
  struct RootEntry {
    std::uint64_t incarnation = 0;
    PageNumber rightmost_leaf{};
    std::int64_t rightmost_max_rowid = 0;
    std::uint64_t rightmost_write_generation = 0;
    bool verified = false;
    bool is_table = false;
    bool rightmost_leaf_valid = false;
  };

  [[nodiscard]] Pager* LivePager() const noexcept {
    return pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ ? pager_ : nullptr;
  }

  [[nodiscard]] const RootEntry* FindRootEntry(PageNumber root_page) const noexcept {
    if (last_root_entry_ != nullptr && last_root_page_ == root_page) {
      return last_root_entry_;
    }
    const auto found = root_incarnations_.find(root_page.value());
    if (found == root_incarnations_.end()) {
      return nullptr;
    }
    return &found->second;
  }

  [[nodiscard]] RootEntry* FindRootEntry(PageNumber root_page) noexcept {
    if (last_root_entry_ != nullptr && last_root_page_ == root_page) {
      return last_root_entry_;
    }
    const auto found = root_incarnations_.find(root_page.value());
    if (found == root_incarnations_.end()) {
      return nullptr;
    }
    last_root_page_ = root_page;
    last_root_entry_ = &found->second;
    return last_root_entry_;
  }

  [[nodiscard]] Result<std::uint64_t> TrackRoot(PageNumber root_page, bool recreate, bool verified,
                                                bool is_table);
  [[nodiscard]] Result<bool> RootOnFreelist(PageNumber root_page, BtreePageGeometry geometry) const;

  BtreeDatabase* database_;
  Pager* pager_;
  std::shared_ptr<pager_internal::PagerLifetime> pager_lifetime_;
  std::uint64_t generation_;
  BtreeWriteWorkspace workspace_;
  std::optional<BtreePageGeometry> geometry_;
  RecordCodecOptions record_options_;
  std::unordered_map<std::uint32_t, RootEntry> root_incarnations_;
  PageNumber last_root_page_{};
  RootEntry* last_root_entry_ = nullptr;
  bool managed_ = false;
  bool primary_statement_active_ = true;
  std::uint64_t next_statement_epoch_ = 0;
  std::uint64_t primary_statement_epoch_ = 0;
  std::vector<std::uint64_t> extra_statement_epochs_;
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
