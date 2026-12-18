#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "writer_core.hpp"
#include "writer_index_search.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] Error Misuse(std::string_view message) noexcept { return Error::Misuse(message); }

[[nodiscard]] Error Corruption(std::string_view message) noexcept {
  return Error::Corruption(message);
}

[[nodiscard]] Error NotFound(std::string_view message) noexcept { return Error::NotFound(message); }

}  // namespace

using btree_internal::TryEncodeIndexRecordStack;
using btree_internal::ValidateIndexWriterHandle;

bool IndexBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

bool IndexBtreeWriter::TryFindPrefixRowIdFast(
    std::span<const SqlValue> key, std::optional<std::int64_t>& rowid_out) const noexcept {
  if (core_ == nullptr || key.empty() || key.size() >= comparison_info_.columns().size() ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return false;
  }
  return core_->TryFastFindIndexPrefixRowId(root_page_, key, comparison_info_, rowid_out);
}

Result<std::optional<std::int64_t>> IndexBtreeWriter::FindPrefixRowId(
    std::span<const SqlValue> key) {
  std::optional<std::int64_t> fast_rowid;
  if (TryFindPrefixRowIdFast(key, fast_rowid)) {
    return fast_rowid;
  }
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (key.empty() || key.size() >= comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index prefix does not match comparison metadata"));
  }
  auto cursor = IndexBtreeCursor::Open(core_->database(), root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(key, BtreeSeekMode::GreaterOrEqual);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::optional<std::int64_t>{};
  }
  auto comparison = cursor->CompareCurrent(key);
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  if (*comparison != std::weak_ordering::equivalent) {
    return std::optional<std::int64_t>{};
  }
  auto payload = cursor->CopyPayload();
  if (!payload.has_value()) {
    return std::unexpected(std::move(payload.error()));
  }
  auto record = RecordView::Parse(payload->view(), core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  if (record->field_count() != comparison_info_.columns().size()) {
    return std::unexpected(Corruption("index record field count does not match metadata"));
  }
  auto field = record->field(record->field_count() - 1U);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  const std::optional<std::int64_t> rowid = field->integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(Corruption("index record rowid suffix is not an integer"));
  }
  return rowid;
}

IndexBtreeWriter::FastMutationStatus IndexBtreeWriter::TryInsertFast(
    std::span<const SqlValue> values, std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != comparison_info_.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size())) {
    return FastMutationStatus::Fallback;
  }
  const auto* const entry = core_->FindValidatedRootFast(
      root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
  if (entry == nullptr) {
    return FastMutationStatus::Fallback;
  }
  const btree_internal::PreparedIndexKey prepared_key =
      btree_internal::PrepareIndexKey(values, comparison_info_, core_->record_options(), 0);
  const ByteView rec_view = btree_internal::TryEncodePreparedIndexRecord(
      prepared_key, values, core_->fast_index_record_buf());
  if (rec_view.empty()) {
    return FastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafInsertBorrowOnly(root_page_, rec_view, values, comparison_info_,
                                                 unique_key_count, entry, &prepared_key);
}

Status IndexBtreeWriter::Insert(std::span<const SqlValue> values) {
  if (core_ != nullptr && values.size() == comparison_info_.columns().size()) {
    if (const auto* const entry = core_->FindValidatedRootFast(
            root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
        entry != nullptr) {
      const btree_internal::PreparedIndexKey prepared_key =
          btree_internal::PrepareIndexKey(values, comparison_info_, core_->record_options(), 0);
      const ByteView rec_view = btree_internal::TryEncodePreparedIndexRecord(
          prepared_key, values, core_->fast_index_record_buf());
      if (!rec_view.empty()) {
        if (core_->TryFastIndexLeafInsertBorrowOnly(root_page_, rec_view, values, comparison_info_,
                                                    std::nullopt, entry,
                                                    &prepared_key) == FastMutationStatus::Done) {
          return {};
        }
        auto scoped_owner = core_->BorrowMutationPageOwner();
        btree_internal::MutationPageOwner& owner = scoped_owner.get();
        auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
        if (!cursor.has_value()) {
          return std::unexpected(std::move(cursor.error()));
        }
        std::vector<std::byte> scratch;
        return cursor->InsertIndex(rec_view, values, btree_internal::BtreeInsertMode::InsertOnly,
                                   scratch, core_->workspace(), true);
      }
    }
  }
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  auto record = EncodeRecord(values, core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  return cursor->InsertIndex(record->view(), values, btree_internal::BtreeInsertMode::InsertOnly,
                             scratch, core_->workspace(), true);
}

Status IndexBtreeWriter::InsertSlow(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  if (const ByteView rec_view =
          TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
      !rec_view.empty()) {
    auto scoped_owner = core_->BorrowMutationPageOwner();
    btree_internal::MutationPageOwner& owner = scoped_owner.get();
    auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    std::vector<std::byte> scratch;
    return cursor->InsertIndex(rec_view, values, btree_internal::BtreeInsertMode::InsertOnly,
                               scratch, core_->workspace(), true);
  }
  auto record = EncodeRecord(values, core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  return cursor->InsertIndex(record->view(), values, btree_internal::BtreeInsertMode::InsertOnly,
                             scratch, core_->workspace(), true);
}

Status IndexBtreeWriter::InsertEncoded(ByteView record) {
  auto inserted = InsertEncodedRecord(record, btree_internal::BtreeInsertMode::InsertOnly);
  return inserted.has_value() ? Status{} : Status{std::unexpected(std::move(inserted.error()))};
}

Result<bool> IndexBtreeWriter::InsertOrReplaceEncoded(ByteView record) {
  return InsertEncodedRecord(record, btree_internal::BtreeInsertMode::Replace);
}

Result<bool> IndexBtreeWriter::InsertIfAbsentEncoded(ByteView record) {
  return InsertEncodedRecord(record, btree_internal::BtreeInsertMode::KeepExisting);
}

Result<bool> IndexBtreeWriter::InsertEncodedRecord(ByteView record,
                                                   btree_internal::BtreeInsertMode mode) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;  // BYTE_VECTOR_RESIZABLE_SCRATCH
  return cursor->InsertIndexRecord(record, mode, scratch, core_->workspace());
}

class IndexBtreeAppendCursor::Impl final : public btree_internal::RetainedMutationCursorState {
 public:
  using RetainedMutationCursorState::RetainedMutationCursorState;

  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
      btree_internal::BtreeWriterCore::RootValidation validation,
      IndexComparisonInfo comparison_info) {
    auto impl = RetainedMutationCursorState::Create<Impl>(std::move(core), root_page, validation,
                                                          std::move(comparison_info));
    if (!impl.has_value()) {
      return std::unexpected(std::move(impl.error()));
    }
    auto& cursor = (*impl)->cursor_;
    if (!cursor.has_value()) {
      return std::unexpected(Misuse("retained append cursor was not initialized"));
    }
    auto prepared = cursor->BeginIndexAppend();
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    return impl;
  }
};

Result<IndexBtreeAppendCursor> IndexBtreeWriter::OpenAppendCursor() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto impl = IndexBtreeAppendCursor::Impl::Create(
      core_, root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_},
      comparison_info_);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return IndexBtreeAppendCursor{std::move(*impl)};
}

IndexBtreeAppendCursor::IndexBtreeAppendCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
IndexBtreeAppendCursor::IndexBtreeAppendCursor(IndexBtreeAppendCursor&&) noexcept = default;
IndexBtreeAppendCursor& IndexBtreeAppendCursor::operator=(IndexBtreeAppendCursor&&) noexcept =
    default;
IndexBtreeAppendCursor::~IndexBtreeAppendCursor() = default;

Status IndexBtreeAppendCursor::AppendSorted(const RecordView& record) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("index append cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return valid;
  }
  if (impl_->core_->record_options().schema_format == RecordSchemaFormat::Four) {
    if (record.field_count() != impl_->cursor_->IndexColumns().size()) {
      return std::unexpected(Misuse("index append record does not match its physical metadata"));
    }
    auto fast = impl_->cursor_->TryFastAppendIndexLeaf(record.encoded());
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (*fast) {
      return {};
    }
    return impl_->ApplyMutation([this, &record] {
      return impl_->cursor_->AppendIndexRecord(record, impl_->core_->workspace());
    });
  }
  auto checked = RecordView::Parse(record.encoded(), impl_->core_->record_options());
  if (!checked.has_value()) {
    return std::unexpected(std::move(checked.error()));
  }
  if (checked->field_count() != impl_->cursor_->IndexColumns().size()) {
    return std::unexpected(Misuse("index append record does not match its physical metadata"));
  }
  auto fast = impl_->cursor_->TryFastAppendIndexLeaf(checked->encoded());
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast) {
    return {};
  }
  return impl_->ApplyMutation([this, &checked] {
    return impl_->cursor_->AppendIndexRecord(*checked, impl_->core_->workspace());
  });
}

Status IndexBtreeAppendCursor::AppendSortedEncoded(ByteView encoded,
                                                   std::size_t expected_field_count) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("index append cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return valid;
  }
  if (impl_->core_->record_options().schema_format == RecordSchemaFormat::Four &&
      expected_field_count == impl_->cursor_->IndexColumns().size()) {
    auto fast = impl_->cursor_->TryFastAppendIndexLeaf(encoded);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (*fast) {
      return {};
    }
  }
  auto parsed = RecordView::Parse(encoded, impl_->core_->record_options());
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  return AppendSorted(*parsed);
}

Result<bool> IndexBtreeWriter::ContainsEncoded(ByteView key) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto key_view = RecordView::Parse(key, core_->record_options());
  if (!key_view.has_value()) {
    return std::unexpected(std::move(key_view.error()));
  }
  if (key_view->field_count() < comparison_info_.columns().size()) {
    return std::unexpected(
        Misuse("encoded index key has fewer fields than its comparison metadata"));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto seek = cursor->SeekIndexRecord(*key_view, scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  return seek->exact;
}

Status IndexBtreeWriter::ReplaceEncoded(ByteView record) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto record_view = RecordView::Parse(record, core_->record_options());
  if (!record_view.has_value()) {
    return std::unexpected(std::move(record_view.error()));
  }
  if (record_view->field_count() < comparison_info_.columns().size()) {
    return std::unexpected(Misuse("encoded index record has fewer fields than its comparison key"));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto seek = cursor->SeekIndexRecord(*record_view, scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return std::unexpected(NotFound("encoded index key does not exist"));
  }
  auto replaced = cursor->InsertIndexRecord(record, btree_internal::BtreeInsertMode::Replace,
                                            scratch, core_->workspace());
  return replaced.has_value() ? Status{} : Status{std::unexpected(std::move(replaced.error()))};
}

IndexBtreeWriter::FastMutationStatus IndexBtreeWriter::TryDeleteFast(
    std::span<const SqlValue> values) noexcept {
  if (core_ == nullptr || values.size() != comparison_info_.columns().size()) {
    return FastMutationStatus::Fallback;
  }
  const auto* const entry = core_->FindValidatedRootFast(
      root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
  if (entry == nullptr) {
    return FastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(root_page_, values, comparison_info_, entry);
}

Result<bool> IndexBtreeWriter::Delete(std::span<const SqlValue> values) {
  const FastMutationStatus fast = TryDeleteFast(values);
  if (fast == FastMutationStatus::Done) {
    return true;
  }
  if (fast == FastMutationStatus::NotFound) {
    return false;
  }
  return DeleteSlow(values);
}

Result<bool> IndexBtreeWriter::DeleteSlow(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto deleted = cursor->DeleteIndex(values, scratch, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

Result<bool> IndexBtreeWriter::DeleteEncoded(ByteView record) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto deleted = cursor->DeleteIndexRecord(record, scratch, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

Result<bool> IndexBtreeWriter::DeleteLast() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  return cursor->DeleteLastIndex(core_->workspace());
}

Result<std::uint64_t> IndexBtreeWriter::Clear() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->ClearRoot(root_page_, *geometry);
}

Status IndexBtreeWriter::Drop() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->DropRoot(root_page_, *geometry);
}

}  // namespace modern_sqlite
