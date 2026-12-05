#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "../format/record_codec_internal.hpp"
#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kTopNQueueSuffixFieldCount = 2;
constexpr std::size_t kTopNPackedRecordFieldOffset = 1;

using temporary_storage_detail::Corruption;
using temporary_storage_detail::Internal;
using temporary_storage_detail::Misuse;
using temporary_storage_detail::TooLarge;
using temporary_storage_detail::ValidateRecordSorterDescriptor;

}  // namespace

Result<std::int64_t> temporary_storage_detail::CheckedTopNSequence(std::uint64_t sequence) {
  if (sequence > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(TooLarge("top-N sequence is exhausted"));
  }
  return static_cast<std::int64_t>(sequence);
}

struct BoundedTopN::Impl {
  struct BtreeBackend {
    explicit BtreeBackend(temporary_storage_detail::RelationRootLease owned_root) noexcept
        : root(std::move(owned_root)) {}

    temporary_storage_detail::RelationRootLease root;
    std::optional<IndexBtreeCursor> cursor;
    bool cursor_at_largest = false;
    bool has_largest_key = false;
    std::vector<SqlValue> largest_key_values;
    std::vector<RecordValueComparisonKey> comparison_keys;
    ByteBuffer current_wrapper;
    std::optional<RecordView> current_record;
    std::size_t current_bytes = 0;
    std::uint64_t next_sequence = 0;
    std::vector<SqlValue> queue_fields;

    [[nodiscard]] IndexBtreeCursor& Cursor() noexcept {
      if (!cursor.has_value()) {
        std::terminate();
      }
      return *cursor;
    }

    [[nodiscard]] RecordView CurrentRecord() const noexcept {
      if (!current_record.has_value()) {
        std::terminate();
      }
      return *current_record;
    }
  };

  Impl(RecordSorterDescriptor owned_descriptor, std::size_t retained_limit,
       temporary_storage_detail::StatementState& owning_state, bool file_mode) noexcept
      : descriptor(std::move(owned_descriptor)),
        maximum_records(retained_limit),
        statement_state(&owning_state),
        physical_file_mode(file_mode) {}

  ~Impl() {
    if (pending_after_eviction && btree.has_value()) {
      btree->root.MarkStatementFailed();
    }
    ClearTransient();
  }

  [[nodiscard]] TemporaryMemoryAccount& Account() noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] const TemporaryMemoryAccount& Account() const noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] Result<void> CheckStorage() const {
    if (temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return std::unexpected(Misuse("statement temporary storage is failed"));
    }
    return {};
  }

  void MarkBtreeFailure() noexcept {
    if (btree.has_value()) {
      btree->root.MarkStatementFailed();
    } else {
      temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
    }
  }

  void ClearPending() noexcept {
    pending_view.reset();
    pending_record.reset();
    pending_sequence.reset();
    const std::size_t released_bytes = pending_bytes;
    pending_bytes = 0;
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  void ClearCurrent() noexcept {
    if (!btree.has_value()) {
      return;
    }
    BtreeBackend& backend = Btree();
    backend.current_record.reset();
    backend.current_wrapper = ByteBuffer{};
    const std::size_t released_bytes = backend.current_bytes;
    backend.current_bytes = 0;
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  void ClearTransient() noexcept {
    ClearCurrent();
    ClearPending();
    count = 0;
    if (btree.has_value()) {
      btree->cursor.reset();
      btree->cursor_at_largest = false;
      btree->has_largest_key = false;
      btree->largest_key_values.clear();
      btree->queue_fields.clear();
    }
    if (memory_account.has_value()) {
      const ByteCount retained = memory_account->retained_bytes();
      if (retained.value() != 0U) {
        const auto released = memory_account->Release(retained);
        if (!released.has_value()) {
          std::terminate();
        }
      }
    }
  }

  [[nodiscard]] BtreeBackend& Btree() noexcept {
    if (!btree.has_value()) {
      std::terminate();
    }
    return *btree;
  }

  [[nodiscard]] const BtreeBackend& Btree() const noexcept {
    if (!btree.has_value()) {
      std::terminate();
    }
    return *btree;
  }

  [[nodiscard]] RecordView PendingView() const noexcept {
    if (!pending_view.has_value()) {
      std::terminate();
    }
    return *pending_view;
  }

  [[nodiscard]] std::int64_t PendingSequence() const noexcept {
    if (!pending_sequence.has_value()) {
      std::terminate();
    }
    return *pending_sequence;
  }

  [[nodiscard]] Result<void> EnsureCursor() {
    if (!btree.has_value()) {
      return std::unexpected(Internal("top-N B-tree is unavailable"));
    }
    BtreeBackend& backend = Btree();
    if (backend.cursor.has_value()) {
      return {};
    }
    auto cursor = IndexBtreeCursor::Open(backend.root.database(), backend.root.root_page(),
                                         backend.root.writer().comparison_info());
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    backend.cursor.emplace(std::move(*cursor));
    return {};
  }

  [[nodiscard]] Result<std::int64_t> NextSequence() const {
    if (!btree.has_value()) {
      return std::unexpected(Internal("top-N B-tree is unavailable"));
    }
    return temporary_storage_detail::CheckedTopNSequence(Btree().next_sequence);
  }

  [[nodiscard]] Result<void> LoadCurrent() {
    if (!btree.has_value() || !Btree().cursor.has_value()) {
      return std::unexpected(Internal("top-N B-tree cursor is unavailable"));
    }
    BtreeBackend& backend = Btree();
    if (backend.current_record.has_value()) {
      return {};
    }
    auto payload = backend.Cursor().payload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    ByteView wrapper_bytes;
    if (payload->is_fully_local()) {
      wrapper_bytes = payload->local_bytes();
    } else {
      auto copied = backend.Cursor().CopyPayload();
      if (!copied.has_value()) {
        return std::unexpected(std::move(copied.error()));
      }
      const std::size_t copied_bytes = copied->capacity().value();
      auto reserved = Account().Reserve(ByteCount{copied_bytes});
      if (!reserved.has_value() && physical_file_mode &&
          reserved.error().code() == ErrorCode::kTooLarge &&
          !temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
        reserved = Account().ReserveWorkingSet(ByteCount{copied_bytes});
      }
      if (!reserved.has_value()) {
        return std::unexpected(std::move(reserved.error()));
      }
      backend.current_wrapper = std::move(*copied);
      backend.current_bytes = copied_bytes;
      wrapper_bytes = backend.current_wrapper.view();
    }
    auto wrapper = RecordView::Parse(wrapper_bytes, descriptor.record_options);
    if (!wrapper.has_value()) {
      return std::unexpected(std::move(wrapper.error()));
    }
    if (wrapper->field_count() != descriptor.key_field_count + kTopNQueueSuffixFieldCount) {
      return std::unexpected(Corruption("top-N queue record has an invalid field count"));
    }
    auto sequence = wrapper->field(descriptor.key_field_count);
    if (!sequence.has_value()) {
      return std::unexpected(std::move(sequence.error()));
    }
    const std::optional<std::int64_t> sequence_value = sequence->integer_value();
    if (!sequence_value.has_value() || *sequence_value < 0) {
      return std::unexpected(Corruption("top-N queue sequence is not a nonnegative integer"));
    }
    auto packed = wrapper->field(descriptor.key_field_count + kTopNPackedRecordFieldOffset);
    if (!packed.has_value()) {
      return std::unexpected(std::move(packed.error()));
    }
    const std::optional<ByteView> packed_bytes = packed->blob_value();
    if (!packed_bytes.has_value()) {
      return std::unexpected(Corruption("top-N queue payload is not a blob"));
    }
    auto record = RecordView::Parse(*packed_bytes, descriptor.record_options);
    if (!record.has_value()) {
      return std::unexpected(std::move(record.error()));
    }
    if (record->field_count() != descriptor.field_count) {
      return std::unexpected(Corruption("top-N packed record has an invalid field count"));
    }
    auto key_comparison = CompareRecordPrefixes(*record, *wrapper, descriptor.key_columns);
    if (!key_comparison.has_value()) {
      return std::unexpected(std::move(key_comparison.error()));
    }
    if (*key_comparison != std::weak_ordering::equivalent) {
      return std::unexpected(Corruption("top-N queue key does not match its packed record"));
    }
    backend.current_record = *record;
    return {};
  }

  RecordSorterDescriptor descriptor;
  std::size_t maximum_records;
  temporary_storage_detail::StatementState* statement_state;
  bool physical_file_mode;
  std::optional<TemporaryMemoryAccount> memory_account;
  std::optional<ByteBuffer> pending_record;
  std::optional<RecordView> pending_view;
  std::optional<std::int64_t> pending_sequence;
  std::size_t pending_bytes = 0;
  std::size_t count = 0;
  BoundedTopNState state = BoundedTopNState::kWriting;
  bool pending_after_eviction = false;
  std::optional<BtreeBackend> btree;
};

std::string_view BoundedTopNStateName(BoundedTopNState state) noexcept {
  switch (state) {
    case BoundedTopNState::kWriting:
      return "writing";
    case BoundedTopNState::kCandidatePending:
      return "candidate_pending";
    case BoundedTopNState::kPositioned:
      return "positioned";
    case BoundedTopNState::kExhausted:
      return "exhausted";
    case BoundedTopNState::kClosed:
      return "closed";
  }
  return "unknown";
}

BoundedTopN::BoundedTopN(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundedTopN::BoundedTopN(BoundedTopN&&) noexcept = default;

BoundedTopN& BoundedTopN::operator=(BoundedTopN&&) noexcept = default;

BoundedTopN::~BoundedTopN() = default;

void temporary_storage_detail::BoundedTopNAccess::SetNextSequence(BoundedTopN& top_n,
                                                                  std::uint64_t sequence) noexcept {
  if (top_n.impl_ == nullptr || !top_n.impl_->btree.has_value()) {
    std::terminate();
  }
  top_n.impl_->Btree().next_sequence = sequence;
}

BtreeDatabase& temporary_storage_detail::BoundedTopNAccess::DatabaseFor(
    BoundedTopN& top_n) noexcept {
  if (top_n.impl_ == nullptr || !top_n.impl_->btree.has_value()) {
    std::terminate();
  }
  return top_n.impl_->Btree().root.database();
}

PageNumber temporary_storage_detail::BoundedTopNAccess::RootPage(
    const BoundedTopN& top_n) noexcept {
  if (top_n.impl_ == nullptr || !top_n.impl_->btree.has_value()) {
    std::terminate();
  }
  return top_n.impl_->Btree().root.root_page();
}

Result<BoundedTopN> BoundedTopN::Create(const RecordSorterDescriptor& descriptor, std::size_t bound,
                                        StatementTemporaryStorage& storage) {
  auto validated = ValidateRecordSorterDescriptor(descriptor);
  if (!validated.has_value()) {
    return std::unexpected(std::move(validated.error()));
  }
  if (bound != 0U &&
      descriptor.key_field_count > kMaximumRecordFieldCount - kTopNQueueSuffixFieldCount) {
    return std::unexpected(Misuse("top-N comparison key leaves no queue payload fields"));
  }
  try {
    temporary_storage_detail::StatementState& state =
        temporary_storage_detail::StatementStorageAccess::State(storage);
    auto impl = std::make_unique<Impl>(descriptor, bound, state, storage.file_spill_enabled());
    auto account = storage.RegisterMemoryOwner();
    if (!account.has_value()) {
      return std::unexpected(std::move(account.error()));
    }
    impl->memory_account.emplace(std::move(*account));
    if (bound != 0U) {
      std::vector<IndexColumnOrder> columns = descriptor.key_columns;
      columns.emplace_back(BinaryCollation(), IndexSortDirection::kAscending,
                           IndexNullPlacement::kFirst);
      auto comparison_info = IndexComparisonInfo::CopyOf(
          columns, IndexKeyShape{
                       .key_field_count = descriptor.key_field_count,
                       .all_field_count = descriptor.key_field_count + kTopNQueueSuffixFieldCount,
                   });
      if (!comparison_info.has_value()) {
        temporary_storage_detail::StatementStorageAccess::MarkFailed(state);
        return std::unexpected(std::move(comparison_info.error()));
      }
      auto root = temporary_storage_detail::RelationArenaAccess::Acquire(
          state, std::move(*comparison_info));
      if (!root.has_value()) {
        temporary_storage_detail::StatementStorageAccess::MarkFailed(state);
        return std::unexpected(std::move(root.error()));
      }
      impl->btree.emplace(std::move(*root));
      impl->btree->queue_fields.reserve(descriptor.key_field_count + kTopNQueueSuffixFieldCount);
      impl->btree->largest_key_values.reserve(descriptor.key_field_count);
      impl->btree->comparison_keys.reserve(descriptor.key_field_count);
      for (std::size_t index = 0U; index < descriptor.key_field_count; ++index) {
        impl->btree->comparison_keys.push_back(RecordValueComparisonKey{
            .field_index = static_cast<std::uint32_t>(index),
            .ordering = descriptor.key_columns[index],
        });
      }
    }
    return BoundedTopN{std::move(impl)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool BoundedTopN::valid() const noexcept { return impl_ != nullptr; }

BoundedTopNState BoundedTopN::state() const noexcept {
  return impl_ == nullptr ? BoundedTopNState::kClosed : impl_->state;
}

std::size_t BoundedTopN::bound() const noexcept {
  return impl_ == nullptr ? 0U : impl_->maximum_records;
}

std::size_t BoundedTopN::record_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->count;
}

ByteCount BoundedTopN::memory_usage() const noexcept {
  return impl_ == nullptr ? ByteCount{0} : impl_->Account().retained_bytes();
}

bool BoundedTopN::has_pending_candidate() const noexcept {
  return impl_ != nullptr && impl_->state == BoundedTopNState::kCandidatePending;
}

Result<TopNCheckResult> BoundedTopN::CheckCandidate(ByteBuffer key) {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::kWriting) {
    return std::unexpected(Misuse("top-N admission requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto view = RecordView::Parse(key.view(), impl_->descriptor.record_options);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  if (view->field_count() != impl_->descriptor.key_field_count) {
    return std::unexpected(Misuse("top-N candidate key shape does not match the descriptor"));
  }
  if (impl_->maximum_records == 0U) {
    return TopNCheckResult::kRejected;
  }

  const bool full = impl_->count == impl_->maximum_records;
  const std::size_t key_bytes = key.capacity().value();
  if (full) {
    auto cursor = impl_->EnsureCursor();
    if (!cursor.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(cursor.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!impl_->Btree().cursor_at_largest) {
      auto positioned = impl_->Btree().Cursor().Last();
      if (!positioned.has_value()) {
        impl_->MarkBtreeFailure();
        Error error = std::move(positioned.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (!*positioned) {
        impl_->MarkBtreeFailure();
        Error error = Internal("full top-N B-tree is empty");
        Close();
        return std::unexpected(std::move(error));
      }
      impl_->Btree().cursor_at_largest = true;
    }
    auto comparison = impl_->Btree().Cursor().CompareCurrentRecordPrefix(
        *view, impl_->descriptor.key_field_count);
    if (!comparison.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(comparison.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (*comparison != std::weak_ordering::greater) {
      return TopNCheckResult::kRejected;
    }
  }

  auto sequence = impl_->NextSequence();
  if (!sequence.has_value()) {
    Error error = std::move(sequence.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto reserved = impl_->Account().Reserve(ByteCount{key_bytes});
  if (!reserved.has_value()) {
    Error error = std::move(reserved.error());
    if (temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
      Close();
    }
    return std::unexpected(std::move(error));
  }
  if (full) {
    impl_->Btree().cursor.reset();
    impl_->Btree().cursor_at_largest = false;
    impl_->Btree().has_largest_key = false;
    impl_->Btree().largest_key_values.clear();
    auto deleted = impl_->Btree().root.writer().DeleteLast();
    if (!deleted.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(deleted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*deleted) {
      impl_->MarkBtreeFailure();
      Error error = Internal("largest top-N B-tree record disappeared");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
    impl_->pending_after_eviction = true;
  }
  impl_->pending_record.emplace(std::move(key));
  impl_->pending_view = *view;
  impl_->pending_sequence = *sequence;
  impl_->pending_bytes = key_bytes;
  impl_->state = BoundedTopNState::kCandidatePending;
  return TopNCheckResult::kAccepted;
}

Result<TopNCheckResult> BoundedTopN::CheckCandidateValues(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::kWriting) {
    return std::unexpected(Misuse("top-N admission requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (key.size() != impl_->descriptor.key_field_count) {
    return std::unexpected(Misuse("top-N candidate key shape does not match the descriptor"));
  }
  if (impl_->maximum_records == 0U) {
    return TopNCheckResult::kRejected;
  }

  const bool full = impl_->count == impl_->maximum_records;
  if (full) {
    Impl::BtreeBackend& backend = impl_->Btree();
    if (!backend.has_largest_key) {
      auto cursor = impl_->EnsureCursor();
      if (!cursor.has_value()) {
        impl_->MarkBtreeFailure();
        Error error = std::move(cursor.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (!backend.cursor_at_largest) {
        auto positioned = backend.Cursor().Last();
        if (!positioned.has_value()) {
          impl_->MarkBtreeFailure();
          Error error = std::move(positioned.error());
          Close();
          return std::unexpected(std::move(error));
        }
        if (!*positioned) {
          impl_->MarkBtreeFailure();
          Error error = Internal("full top-N B-tree is empty");
          Close();
          return std::unexpected(std::move(error));
        }
        backend.cursor_at_largest = true;
      }
      auto payload = backend.Cursor().payload();
      if (payload.has_value() && payload->is_fully_local() &&
          payload->local_bytes().size() <= 256U) {
        auto prefix = RecordPrefixView::Parse(
            payload->local_bytes(), ByteCount{payload->local_bytes().size()},
            impl_->descriptor.key_field_count, impl_->descriptor.record_options);
        if (prefix.has_value() &&
            prefix->complete_field_count() >= impl_->descriptor.key_field_count) {
          backend.largest_key_values.clear();
          RecordCursor rc = prefix->cursor();
          bool all_inline = true;
          for (std::size_t i = 0U; i < impl_->descriptor.key_field_count; ++i) {
            const auto field = rc.Next();
            if (!field.has_value()) {
              all_inline = false;
              break;
            }
            const SqlValueType ftype = field->type();
            if (ftype == SqlValueType::kNull) {
              backend.largest_key_values.emplace_back();
            } else if (ftype == SqlValueType::kInteger) {
              backend.largest_key_values.push_back(
                  SqlValue::Integer(field->integer_value().value_or(0)));
            } else if (ftype == SqlValueType::kReal) {
              backend.largest_key_values.push_back(
                  SqlValue::Real(field->real_value().value_or(0.0)));
            } else {
              all_inline = false;
              break;
            }
          }
          if (all_inline) {
            backend.has_largest_key = true;
          } else {
            backend.largest_key_values.clear();
            backend.has_largest_key = false;
          }
        }
      }
    }
    if (backend.has_largest_key) {
      auto cmp = CompareRecordValues(backend.largest_key_values, key, backend.comparison_keys);
      if (!cmp.has_value()) {
        impl_->MarkBtreeFailure();
        Error error = std::move(cmp.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (*cmp != std::weak_ordering::greater) {
        return TopNCheckResult::kRejected;
      }
    } else {
      auto cmp = backend.Cursor().CompareCurrent(key);
      if (!cmp.has_value()) {
        impl_->MarkBtreeFailure();
        Error error = std::move(cmp.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (*cmp != std::weak_ordering::greater) {
        return TopNCheckResult::kRejected;
      }
    }
  }

  auto encoded = EncodeRecord(key, impl_->descriptor.record_options);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  return CheckCandidate(std::move(*encoded));
}

Status BoundedTopN::Insert(ByteBuffer record) { return InsertEncoded(record.view()); }

Status BoundedTopN::InsertEncoded(ByteView record) {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::kCandidatePending ||
      !impl_->pending_view.has_value()) {
    return std::unexpected(Misuse("top-N insertion requires a pending candidate"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto view = RecordView::Parse(record, impl_->descriptor.record_options);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  if (view->field_count() != impl_->descriptor.field_count) {
    return std::unexpected(Misuse("top-N record shape does not match the descriptor"));
  }
  const RecordView pending_view = impl_->PendingView();
  auto key_comparison = CompareRecordPrefixes(*view, pending_view, impl_->descriptor.key_columns);
  if (!key_comparison.has_value()) {
    return std::unexpected(std::move(key_comparison.error()));
  }
  if (*key_comparison != std::weak_ordering::equivalent) {
    return std::unexpected(Misuse("top-N record key does not match the pending candidate"));
  }

  if (!impl_->btree.has_value() || !impl_->pending_sequence.has_value()) {
    Error error = Internal("top-N pending B-tree state is incomplete");
    Close();
    return std::unexpected(std::move(error));
  }
  Impl::BtreeBackend& backend = impl_->Btree();
  try {
    backend.queue_fields.clear();
    RecordCursor cursor = pending_view.cursor();
    for (std::size_t index = 0; index < impl_->descriptor.key_field_count; ++index) {
      const std::optional<RecordFieldView> field = cursor.Next();
      if (!field.has_value()) {
        Error error = Corruption("top-N pending key ended before its descriptor");
        Close();
        return std::unexpected(std::move(error));
      }
      backend.queue_fields.push_back(field->ToOwned());
    }
    backend.queue_fields.push_back(SqlValue::Integer(impl_->PendingSequence()));
    backend.queue_fields.emplace_back();
    SqlValueAccess::BorrowStableBlob(backend.queue_fields.back(), record);
    auto queue_record = EncodeRecord(backend.queue_fields, impl_->descriptor.record_options);
    if (!queue_record.has_value()) {
      Error error = std::move(queue_record.error());
      Close();
      return std::unexpected(std::move(error));
    }
    backend.queue_fields.clear();
    auto inserted = backend.root.writer().InsertEncoded(queue_record->view());
    if (!inserted.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(inserted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    ++backend.next_sequence;
    ++impl_->count;
    impl_->pending_after_eviction = false;
    impl_->ClearPending();
    impl_->state = BoundedTopNState::kWriting;
    return {};
  } catch (const std::bad_alloc&) {
    Error error = Error::OutOfMemory();
    Close();
    return std::unexpected(std::move(error));
  } catch (const std::length_error&) {
    Error error = Error::OutOfMemory();
    Close();
    return std::unexpected(std::move(error));
  }
}

Status BoundedTopN::Rewind() {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::kWriting) {
    return std::unexpected(Misuse("top-N rewind requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearCurrent();
  if (impl_->count == 0U) {
    if (impl_->btree.has_value()) {
      impl_->Btree().cursor.reset();
      impl_->Btree().cursor_at_largest = false;
    }
    impl_->state = BoundedTopNState::kExhausted;
    return {};
  }
  auto cursor = impl_->EnsureCursor();
  if (!cursor.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(cursor.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto positioned = impl_->Btree().Cursor().First();
  if (!positioned.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(positioned.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (!*positioned) {
    impl_->MarkBtreeFailure();
    Error error = Corruption("nonempty top-N B-tree has no first record");
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->Btree().cursor_at_largest = false;
  impl_->state = BoundedTopNState::kPositioned;
  return {};
}

Result<RecordView> BoundedTopN::current_record() const {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::kPositioned) {
    return std::unexpected(Misuse("top-N has no current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  auto loaded = impl_->LoadCurrent();
  if (!loaded.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(loaded.error());
    impl_.reset();
    return std::unexpected(std::move(error));
  }
  return impl_->Btree().CurrentRecord();
}

Result<bool> BoundedTopN::Next() {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::kPositioned) {
    return std::unexpected(Misuse("top-N next requires a current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  Impl::BtreeBackend& backend = impl_->Btree();
  if (!backend.cursor.has_value()) {
    Error error = Internal("top-N B-tree cursor is unavailable");
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearCurrent();
  auto advanced = backend.cursor->Next();
  if (!advanced.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(advanced.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (!*advanced) {
    backend.cursor.reset();
    backend.cursor_at_largest = false;
    impl_->state = BoundedTopNState::kExhausted;
    return false;
  }
  return true;
}

Status BoundedTopN::Reset() { return ResetContents(std::nullopt); }

Status BoundedTopN::ResetBlock(std::size_t residual_bound) { return ResetContents(residual_bound); }

Status BoundedTopN::ResetContents(std::optional<std::size_t> residual_bound) {
  if (impl_ == nullptr) {
    return std::unexpected(Misuse("cannot reset a closed top-N relation"));
  }
  if (residual_bound.has_value() && *residual_bound > impl_->maximum_records) {
    return std::unexpected(Misuse("top-N block reset cannot increase its residual bound"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->btree.has_value()) {
    Impl::BtreeBackend& backend = impl_->Btree();
    impl_->ClearCurrent();
    backend.cursor.reset();
    backend.cursor_at_largest = false;
    backend.has_largest_key = false;
    backend.largest_key_values.clear();
    impl_->ClearPending();
    auto cleared = backend.root.writer().Clear();
    if (!cleared.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(cleared.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!residual_bound.has_value()) {
      backend.next_sequence = 0;
    }
    backend.queue_fields.clear();
  }
  impl_->pending_after_eviction = false;
  impl_->count = 0;
  if (residual_bound.has_value()) {
    impl_->maximum_records = *residual_bound;
  }
  if (impl_->memory_account.has_value()) {
    const ByteCount retained = impl_->memory_account->retained_bytes();
    if (retained.value() != 0U) {
      const auto released = impl_->memory_account->Release(retained);
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }
  impl_->state = BoundedTopNState::kWriting;
  return {};
}

void BoundedTopN::Close() noexcept { impl_.reset(); }

Result<BoundedTopN> StatementTemporaryStorage::CreateTopN(const RecordSorterDescriptor& descriptor,
                                                          std::size_t bound) {
  if (!valid()) {
    return std::unexpected(Misuse("statement temporary storage is invalid"));
  }
  return BoundedTopN::Create(descriptor, bound, *this);
}

}  // namespace modern_sqlite
