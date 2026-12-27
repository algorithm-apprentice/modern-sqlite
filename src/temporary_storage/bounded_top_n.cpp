#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstring>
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

using temporary_storage_detail::ValidateRecordSorterDescriptor;

}  // namespace

Result<std::int64_t> temporary_storage_detail::CheckedTopNSequence(std::uint64_t sequence) {
  if (sequence > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(Error::TooLarge("top-N sequence is exhausted"));
  }
  return static_cast<std::int64_t>(sequence);
}

struct BoundedTopN::Impl final : TemporaryStorageSpillTarget {
  enum class FastKeyKind : std::uint8_t {
    None = 0,
    Integer = 1,
    Real = 2,
    TextBinary = 3,
    Blob = 4,
  };

  struct FastPrimaryKey {
    FastKeyKind kind = FastKeyKind::None;
    std::int64_t int_val = 0;
    double real_val = 0.0;
    std::uint32_t bytes_offset = 0;
    std::uint32_t bytes_size = 0;
  };

  [[nodiscard]] static bool IsFastNumeric(FastKeyKind kind) noexcept {
    return kind == FastKeyKind::Integer || kind == FastKeyKind::Real;
  }

  [[nodiscard]] static FastPrimaryKey ExtractFastKey(const SqlValue& value) noexcept {
    if (value.type() == SqlValueType::Integer) {
      return FastPrimaryKey{
          .kind = FastKeyKind::Integer,
          .int_val = SqlValueAccess::Integer(value),
      };
    }
    if (value.type() == SqlValueType::Real) {
      const double real = SqlValueAccess::Real(value);
      if (!std::isnan(real)) {
        return FastPrimaryKey{
            .kind = FastKeyKind::Real,
            .real_val = real,
        };
      }
    }
    return FastPrimaryKey{};
  }

  [[nodiscard]] static FastPrimaryKey ExtractFastKeyFromField(const RecordFieldView& field,
                                                              ByteView record,
                                                              bool key0_is_binary) noexcept {
    if (field.type() == SqlValueType::Integer) {
      return FastPrimaryKey{
          .kind = FastKeyKind::Integer,
          .int_val = field.integer_value().value_or(0),
      };
    }
    if (field.type() == SqlValueType::Real) {
      const double real = field.real_value().value_or(0.0);
      if (!std::isnan(real)) {
        return FastPrimaryKey{
            .kind = FastKeyKind::Real,
            .real_val = real,
        };
      }
    }
    if (field.type() == SqlValueType::Text && key0_is_binary) {
      if (const auto tv = field.text_value(); tv.has_value()) {
        const auto* const ptr = reinterpret_cast<const std::byte*>(tv->bytes().data());
        const std::size_t sz = tv->bytes().size();
        if (sz == 0U) {
          return FastPrimaryKey{.kind = FastKeyKind::TextBinary};
        }
        if (ptr >= record.data() && ptr <= record.data() + record.size()) {
          const auto off = static_cast<std::size_t>(ptr - record.data());
          if (sz <= record.size() - off && off <= std::numeric_limits<std::uint32_t>::max() &&
              sz <= std::numeric_limits<std::uint32_t>::max()) {
            return FastPrimaryKey{
                .kind = FastKeyKind::TextBinary,
                .bytes_offset = static_cast<std::uint32_t>(off),
                .bytes_size = static_cast<std::uint32_t>(sz),
            };
          }
        }
      }
    }
    if (field.type() == SqlValueType::Blob) {
      if (const auto bv = field.blob_value(); bv.has_value()) {
        const std::size_t sz = bv->size();
        if (sz == 0U) {
          return FastPrimaryKey{.kind = FastKeyKind::Blob};
        }
        if (bv->data() >= record.data() && bv->data() <= record.data() + record.size()) {
          const auto off = static_cast<std::size_t>(bv->data() - record.data());
          if (sz <= record.size() - off && off <= std::numeric_limits<std::uint32_t>::max() &&
              sz <= std::numeric_limits<std::uint32_t>::max()) {
            return FastPrimaryKey{
                .kind = FastKeyKind::Blob,
                .bytes_offset = static_cast<std::uint32_t>(off),
                .bytes_size = static_cast<std::uint32_t>(sz),
            };
          }
        }
      }
    }
    return FastPrimaryKey{};
  }

  [[nodiscard]] static std::weak_ordering CompareFastNumeric(const FastPrimaryKey& a,
                                                             const FastPrimaryKey& b) noexcept {
    if (a.kind == FastKeyKind::Integer) {
      if (b.kind == FastKeyKind::Integer) {
        return CompareSqlIntegers(a.int_val, b.int_val);
      }
      return CompareSqlIntegerAndReal(a.int_val, b.real_val);
    }
    if (b.kind == FastKeyKind::Integer) {
      return CompareSqlRealAndInteger(a.real_val, b.int_val);
    }
    if (a.real_val < b.real_val) {
      return std::weak_ordering::less;
    }
    if (a.real_val > b.real_val) {
      return std::weak_ordering::greater;
    }
    return std::weak_ordering::equivalent;
  }

  struct HeapEntry {
    ByteBuffer record;
    std::int64_t sequence = 0;
    FastPrimaryKey fast_key{};
  };

  struct HeapBackend {
    std::vector<HeapEntry> entries;
    std::vector<RecordValueComparisonKey> comparison_keys;
    std::uint64_t next_sequence = 0;
    std::size_t read_index = 0;
    std::size_t retained_bytes = 0;
    std::optional<RecordView> current_record;
    bool single_key = false;
    bool single_int_desc = false;
    bool key0_is_binary = false;
    bool sorted = false;
  };

  struct BtreeBackend {
    explicit BtreeBackend(temporary_storage_detail::RelationRootLease owned_root) noexcept
        : root(std::move(owned_root)) {}

    temporary_storage_detail::RelationRootLease root;
    std::optional<IndexBtreeCursor> cursor;
    bool cursor_at_largest = false;
    bool has_largest_key = false;
    bool fast_single_int = false;
    bool single_int_desc = false;
    std::int64_t largest_int = 0;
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

  ~Impl() override {
    ClearFastThreshold();
    if (pending_after_eviction && btree.has_value()) {
      btree->root.MarkStatementFailed();
    }
    ClearTransient();
    heap.reset();
    memory_account.reset();
  }

  void ClearFastThreshold() noexcept {
    fast_threshold.kind = TopNFastThresholdKind::None;
    fast_threshold.bytes_key = {};
  }

  [[nodiscard]] ByteCount reclaimable_bytes() const noexcept override {
    if (!heap.has_value() || state == BoundedTopNState::Positioned ||
        state == BoundedTopNState::CandidatePending) {
      return ByteCount{0};
    }
    return ByteCount{heap->retained_bytes};
  }

  [[nodiscard]] Status SpillForPressure() override { return SpillHeapToBtree(); }

  [[nodiscard]] bool HeapEntryBetter(const HeapBackend& hb, const HeapEntry& a,
                                     const HeapEntry& b) const noexcept {
    if (IsFastNumeric(a.fast_key.kind) && IsFastNumeric(b.fast_key.kind)) {
      const std::weak_ordering ord = CompareFastNumeric(a.fast_key, b.fast_key);
      if (ord != std::weak_ordering::equivalent) {
        return hb.single_int_desc ? (ord == std::weak_ordering::greater)
                                  : (ord == std::weak_ordering::less);
      }
      if (hb.single_key) {
        return a.sequence < b.sequence;
      }
    } else if ((a.fast_key.kind == FastKeyKind::TextBinary &&
                b.fast_key.kind == FastKeyKind::TextBinary) ||
               (a.fast_key.kind == FastKeyKind::Blob && b.fast_key.kind == FastKeyKind::Blob)) {
      const std::string_view sa =
          AsStringView(a.record.view().subspan(a.fast_key.bytes_offset, a.fast_key.bytes_size));
      const std::string_view sb =
          AsStringView(b.record.view().subspan(b.fast_key.bytes_offset, b.fast_key.bytes_size));
      const int cmp = sa.compare(sb);
      if (cmp != 0) {
        return hb.single_int_desc ? (cmp > 0) : (cmp < 0);
      }
      if (hb.single_key) {
        return a.sequence < b.sequence;
      }
    }
    const auto va = RecordView::Parse(a.record.view(), descriptor.record_options);
    const auto vb = RecordView::Parse(b.record.view(), descriptor.record_options);
    if (!va.has_value() || !vb.has_value()) {
      return a.sequence < b.sequence;
    }
    const auto cmp = CompareRecordPrefixes(*va, *vb, descriptor.key_columns);
    if (cmp.has_value() && *cmp != std::weak_ordering::equivalent) {
      return *cmp == std::weak_ordering::less;
    }
    return a.sequence < b.sequence;
  }

  [[nodiscard]] Status EnsureBtreeBackend() {
    if (btree.has_value()) {
      return {};
    }
    std::vector<IndexColumnOrder> columns = descriptor.key_columns;
    columns.emplace_back(BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First);
    auto comparison_info = IndexComparisonInfo::CopyOf(
        columns, IndexKeyShape{
                     .key_field_count = descriptor.key_field_count,
                     .all_field_count = descriptor.key_field_count + kTopNQueueSuffixFieldCount,
                 });
    if (!comparison_info.has_value()) {
      temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
      return std::unexpected(std::move(comparison_info.error()));
    }
    auto root = temporary_storage_detail::RelationArenaAccess::Acquire(*statement_state,
                                                                       std::move(*comparison_info));
    if (!root.has_value()) {
      temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
      return std::unexpected(std::move(root.error()));
    }
    btree.emplace(std::move(*root));
    btree->queue_fields.reserve(descriptor.key_field_count + kTopNQueueSuffixFieldCount);
    btree->largest_key_values.reserve(descriptor.key_field_count);
    btree->comparison_keys.reserve(descriptor.key_field_count);
    for (std::size_t index = 0U; index < descriptor.key_field_count; ++index) {
      btree->comparison_keys.push_back(RecordValueComparisonKey{
          .field_index = static_cast<std::uint32_t>(index),
          .ordering = descriptor.key_columns[index],
      });
    }
    return {};
  }

  [[nodiscard]] Status SpillHeapToBtree() {
    if (!heap.has_value()) {
      return {};
    }
    auto created = EnsureBtreeBackend();
    if (!created.has_value()) {
      return created;
    }
    if (!heap.has_value()) {
      return {};
    }
    const HeapBackend& src = *heap;
    BtreeBackend& dst = Btree();
    dst.next_sequence = src.next_sequence;
    for (const HeapEntry& entry : src.entries) {
      auto view = RecordView::Parse(entry.record.view(), descriptor.record_options);
      if (!view.has_value()) {
        return std::unexpected(std::move(view.error()));
      }
      dst.queue_fields.clear();
      RecordCursor rc = view->cursor();
      for (std::size_t k = 0U; k < descriptor.key_field_count; ++k) {
        const auto field = rc.Next();
        if (!field.has_value()) {
          return std::unexpected(Error::Corruption("top-N spilled heap record ended early"));
        }
        dst.queue_fields.push_back(field->ToOwned());
      }
      dst.queue_fields.push_back(SqlValue::Integer(entry.sequence));
      dst.queue_fields.emplace_back();
      SqlValueAccess::BorrowStableBlob(dst.queue_fields.back(), entry.record.view());
      auto queue_record = EncodeRecord(dst.queue_fields, descriptor.record_options);
      if (!queue_record.has_value()) {
        return std::unexpected(std::move(queue_record.error()));
      }
      dst.queue_fields.clear();
      auto inserted = dst.root.writer().InsertEncoded(queue_record->view());
      if (!inserted.has_value()) {
        MarkBtreeFailure();
        return std::unexpected(std::move(inserted.error()));
      }
    }
    const std::size_t bytes = src.retained_bytes;
    ClearFastThreshold();
    heap.reset();
    if (bytes != 0U) {
      const auto released = Account().Release(ByteCount{bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
    return {};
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
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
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
      return std::unexpected(Error::Internal("top-N B-tree is unavailable"));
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
      return std::unexpected(Error::Internal("top-N B-tree is unavailable"));
    }
    return temporary_storage_detail::CheckedTopNSequence(Btree().next_sequence);
  }

  [[nodiscard]] Result<void> LoadCurrent() {
    if (!btree.has_value() || !Btree().cursor.has_value()) {
      return std::unexpected(Error::Internal("top-N B-tree cursor is unavailable"));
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
          reserved.error().code() == ErrorCode::TooLarge &&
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
      return std::unexpected(Error::Corruption("top-N queue record has an invalid field count"));
    }
    auto sequence = wrapper->field(descriptor.key_field_count);
    if (!sequence.has_value()) {
      return std::unexpected(std::move(sequence.error()));
    }
    const std::optional<std::int64_t> sequence_value = sequence->integer_value();
    if (!sequence_value.has_value() || *sequence_value < 0) {
      return std::unexpected(
          Error::Corruption("top-N queue sequence is not a nonnegative integer"));
    }
    auto packed = wrapper->field(descriptor.key_field_count + kTopNPackedRecordFieldOffset);
    if (!packed.has_value()) {
      return std::unexpected(std::move(packed.error()));
    }
    const std::optional<ByteView> packed_bytes = packed->blob_value();
    if (!packed_bytes.has_value()) {
      return std::unexpected(Error::Corruption("top-N queue payload is not a blob"));
    }
    auto record = RecordView::Parse(*packed_bytes, descriptor.record_options);
    if (!record.has_value()) {
      return std::unexpected(std::move(record.error()));
    }
    if (record->field_count() != descriptor.field_count) {
      return std::unexpected(Error::Corruption("top-N packed record has an invalid field count"));
    }
    auto key_comparison = CompareRecordPrefixes(*record, *wrapper, descriptor.key_columns);
    if (!key_comparison.has_value()) {
      return std::unexpected(std::move(key_comparison.error()));
    }
    if (*key_comparison != std::weak_ordering::equivalent) {
      return std::unexpected(Error::Corruption("top-N queue key does not match its packed record"));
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
  void RefreshFastThreshold() noexcept {
    if (state != BoundedTopNState::Writing || !heap.has_value() || maximum_records == 0U ||
        heap->entries.size() != maximum_records ||
        temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      ClearFastThreshold();
      return;
    }
    const HeapBackend& hb = *heap;
    const FastPrimaryKey& fk = hb.entries[0].fast_key;
    fast_threshold.multi_key = !hb.single_key;
    fast_threshold.statement_failed =
        temporary_storage_detail::StatementStorageAccess::FailedFlag(*statement_state);
    fast_threshold.bytes_key = {};
    if (fk.kind == FastKeyKind::Real && !std::isnan(fk.real_val)) {
      fast_threshold.kind =
          hb.single_int_desc ? TopNFastThresholdKind::RealDesc : TopNFastThresholdKind::RealAsc;
      fast_threshold.real_key = fk.real_val;
    } else if (fk.kind == FastKeyKind::Integer) {
      fast_threshold.kind =
          hb.single_int_desc ? TopNFastThresholdKind::Int64Desc : TopNFastThresholdKind::Int64Asc;
      fast_threshold.int_key = fk.int_val;
    } else if (fk.kind == FastKeyKind::TextBinary && hb.key0_is_binary) {
      fast_threshold.kind = hb.single_int_desc ? TopNFastThresholdKind::TextBinaryDesc
                                               : TopNFastThresholdKind::TextBinaryAsc;
      fast_threshold.bytes_key =
          hb.entries[0].record.view().subspan(fk.bytes_offset, fk.bytes_size);
    } else if (fk.kind == FastKeyKind::Blob) {
      fast_threshold.kind =
          hb.single_int_desc ? TopNFastThresholdKind::BlobDesc : TopNFastThresholdKind::BlobAsc;
      fast_threshold.bytes_key =
          hb.entries[0].record.view().subspan(fk.bytes_offset, fk.bytes_size);
    } else {
      fast_threshold.kind = TopNFastThresholdKind::None;
    }
  }

  std::optional<std::int64_t> pending_sequence;
  std::size_t pending_bytes = 0;
  std::size_t count = 0;
  BoundedTopNState state = BoundedTopNState::Writing;
  bool pending_after_eviction = false;
  bool pending_heap_candidate = false;
  std::optional<HeapBackend> heap;
  std::optional<BtreeBackend> btree;
  TopNFastThreshold fast_threshold{};
};

std::string_view BoundedTopNStateName(BoundedTopNState state) noexcept {
  switch (state) {
    case BoundedTopNState::Writing:
      return "writing";
    case BoundedTopNState::CandidatePending:
      return "candidate_pending";
    case BoundedTopNState::Positioned:
      return "positioned";
    case BoundedTopNState::Exhausted:
      return "exhausted";
    case BoundedTopNState::Closed:
      return "closed";
  }
  return "unknown";
}

BoundedTopN::BoundedTopN(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)),
      fast_threshold_(impl_ != nullptr ? &impl_->fast_threshold : nullptr) {}

BoundedTopN::BoundedTopN(BoundedTopN&& other) noexcept
    : impl_(std::move(other.impl_)),
      fast_threshold_(std::exchange(other.fast_threshold_, nullptr)) {}

BoundedTopN& BoundedTopN::operator=(BoundedTopN&& other) noexcept {
  if (this != &other) {
    impl_ = std::move(other.impl_);
    fast_threshold_ = std::exchange(other.fast_threshold_, nullptr);
  }
  return *this;
}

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
    return std::unexpected(Error::Misuse("top-N comparison key leaves no queue payload fields"));
  }
  try {
    temporary_storage_detail::StatementState& state =
        temporary_storage_detail::StatementStorageAccess::State(storage);
    auto impl = std::make_unique<Impl>(descriptor, bound, state, storage.file_spill_enabled());
    const bool use_heap =
        descriptor.prefer_in_memory_heap && bound != 0U && bound <= 4096U &&
        (!storage.file_spill_enabled() || storage.memory_budget().value() >= 4096U);
    auto account = use_heap ? storage.RegisterMemoryOwner(*impl) : storage.RegisterMemoryOwner();
    if (!account.has_value()) {
      return std::unexpected(std::move(account.error()));
    }
    impl->memory_account.emplace(std::move(*account));
    if (bound != 0U) {
      if (use_heap) {
        impl->heap.emplace();
        impl->heap->entries.reserve(std::min<std::size_t>(bound, 256U));
        impl->heap->single_key = (descriptor.key_field_count == 1U);
        impl->heap->single_int_desc =
            descriptor.key_columns[0].direction() == IndexSortDirection::Descending;
        impl->heap->key0_is_binary = (&descriptor.key_columns[0].collation() == &BinaryCollation());
        impl->heap->comparison_keys.reserve(descriptor.key_field_count);
        for (std::size_t index = 0U; index < descriptor.key_field_count; ++index) {
          impl->heap->comparison_keys.push_back(RecordValueComparisonKey{
              .field_index = static_cast<std::uint32_t>(index),
              .ordering = descriptor.key_columns[index],
          });
        }
      } else {
        auto created = impl->EnsureBtreeBackend();
        if (!created.has_value()) {
          return std::unexpected(std::move(created.error()));
        }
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
  return impl_ == nullptr ? BoundedTopNState::Closed : impl_->state;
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
  return impl_ != nullptr && impl_->state == BoundedTopNState::CandidatePending;
}

std::optional<TopNInt64Threshold> BoundedTopN::TryGetInt64RejectThreshold() const noexcept {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Writing || !impl_->heap.has_value() ||
      impl_->maximum_records == 0U ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
    return std::nullopt;
  }
  const Impl::HeapBackend& hb = *impl_->heap;
  if (hb.entries.size() != impl_->maximum_records ||
      hb.entries[0].fast_key.kind != Impl::FastKeyKind::Integer) {
    return std::nullopt;
  }
  return TopNInt64Threshold{
      .descending = hb.single_int_desc,
      .multi_key = !hb.single_key,
      .worst_key = hb.entries[0].fast_key.int_val,
  };
}

std::optional<TopNRealThreshold> BoundedTopN::TryGetRealRejectThreshold() const noexcept {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Writing || !impl_->heap.has_value() ||
      impl_->maximum_records == 0U ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
    return std::nullopt;
  }
  const Impl::HeapBackend& hb = *impl_->heap;
  if (hb.entries.size() != impl_->maximum_records ||
      hb.entries[0].fast_key.kind != Impl::FastKeyKind::Real) {
    return std::nullopt;
  }
  return TopNRealThreshold{
      .descending = hb.single_int_desc,
      .multi_key = !hb.single_key,
      .worst_key = hb.entries[0].fast_key.real_val,
  };
}

Result<TopNCheckResult> BoundedTopN::CheckCandidate(ByteBuffer key) {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Writing) {
    return std::unexpected(Error::Misuse("top-N admission requires the writing state"));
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
    return std::unexpected(
        Error::Misuse("top-N candidate key shape does not match the descriptor"));
  }
  if (impl_->maximum_records == 0U) {
    return TopNCheckResult::Rejected;
  }
  if (impl_->heap.has_value()) {
    auto spilled = impl_->SpillHeapToBtree();
    if (!spilled.has_value()) {
      Close();
      return std::unexpected(std::move(spilled.error()));
    }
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
        Error error = Error::Internal("full top-N B-tree is empty");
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
      return TopNCheckResult::Rejected;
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
    impl_->Btree().fast_single_int = false;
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
      Error error = Error::Internal("largest top-N B-tree record disappeared");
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
  impl_->state = BoundedTopNState::CandidatePending;
  return TopNCheckResult::Accepted;
}

Result<TopNCheckResult> BoundedTopN::CheckCandidateValues(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Writing) {
    return std::unexpected(Error::Misuse("top-N admission requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (key.size() != impl_->descriptor.key_field_count) {
    return std::unexpected(
        Error::Misuse("top-N candidate key shape does not match the descriptor"));
  }
  if (impl_->maximum_records == 0U) {
    return TopNCheckResult::Rejected;
  }

  if (impl_->heap.has_value()) {
    Impl::HeapBackend& hb = *impl_->heap;
    if (hb.entries.size() == impl_->maximum_records) {
      const Impl::FastPrimaryKey& worst_key = hb.entries[0].fast_key;
      bool decided = false;
      if (Impl::IsFastNumeric(worst_key.kind)) {
        const Impl::FastPrimaryKey cand_key = Impl::ExtractFastKey(key[0]);
        if (Impl::IsFastNumeric(cand_key.kind)) {
          const std::weak_ordering ord = Impl::CompareFastNumeric(cand_key, worst_key);
          if (ord != std::weak_ordering::equivalent) {
            const bool better = hb.single_int_desc ? (ord == std::weak_ordering::greater)
                                                   : (ord == std::weak_ordering::less);
            if (!better) {
              return TopNCheckResult::Rejected;
            }
            decided = true;
          } else if (hb.single_key) {
            return TopNCheckResult::Rejected;
          }
        }
      } else if (worst_key.kind == Impl::FastKeyKind::TextBinary && hb.key0_is_binary &&
                 key[0].type() == SqlValueType::Text) {
        const std::string_view worst_sv = AsStringView(
            hb.entries[0].record.view().subspan(worst_key.bytes_offset, worst_key.bytes_size));
        const int cmp = SqlValueAccess::Text(key[0]).bytes().compare(worst_sv);
        if (cmp != 0) {
          const bool better = hb.single_int_desc ? (cmp > 0) : (cmp < 0);
          if (!better) {
            return TopNCheckResult::Rejected;
          }
          decided = true;
        } else if (hb.single_key) {
          return TopNCheckResult::Rejected;
        }
      } else if (worst_key.kind == Impl::FastKeyKind::Blob && key[0].type() == SqlValueType::Blob) {
        const std::string_view worst_sv = AsStringView(
            hb.entries[0].record.view().subspan(worst_key.bytes_offset, worst_key.bytes_size));
        const int cmp = AsStringView(SqlValueAccess::Blob(key[0])).compare(worst_sv);
        if (cmp != 0) {
          const bool better = hb.single_int_desc ? (cmp > 0) : (cmp < 0);
          if (!better) {
            return TopNCheckResult::Rejected;
          }
          decided = true;
        } else if (hb.single_key) {
          return TopNCheckResult::Rejected;
        }
      }
      if (!decided) {
        auto worst_view =
            RecordView::Parse(hb.entries[0].record.view(), impl_->descriptor.record_options);
        if (!worst_view.has_value()) {
          Error error = std::move(worst_view.error());
          Close();
          return std::unexpected(std::move(error));
        }
        auto cmp = CompareIndexRecord(*worst_view, key, impl_->descriptor.key_columns,
                                      EqualPrefixResult::Equivalent);
        if (!cmp.has_value()) {
          Error error = std::move(cmp.error());
          Close();
          return std::unexpected(std::move(error));
        }
        if (cmp->ordering != std::weak_ordering::greater) {
          return TopNCheckResult::Rejected;
        }
      }
    }
    auto seq = temporary_storage_detail::CheckedTopNSequence(hb.next_sequence);
    if (!seq.has_value()) {
      Error error = std::move(seq.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->pending_sequence = *seq;
    impl_->pending_heap_candidate = true;
    impl_->state = BoundedTopNState::CandidatePending;
    impl_->ClearFastThreshold();
    return TopNCheckResult::Accepted;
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
          Error error = Error::Internal("full top-N B-tree is empty");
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
            if (ftype == SqlValueType::Null) {
              backend.largest_key_values.emplace_back();
            } else if (ftype == SqlValueType::Integer) {
              backend.largest_key_values.push_back(
                  SqlValue::Integer(field->integer_value().value_or(0)));
            } else if (ftype == SqlValueType::Real) {
              backend.largest_key_values.push_back(
                  SqlValue::Real(field->real_value().value_or(0.0)));
            } else {
              all_inline = false;
              break;
            }
          }
          if (all_inline) {
            backend.has_largest_key = true;
            if (const auto first_int = backend.largest_key_values[0].integer_value();
                impl_->descriptor.key_field_count == 1U && first_int.has_value()) {
              backend.fast_single_int = true;
              backend.largest_int = *first_int;
              backend.single_int_desc =
                  impl_->descriptor.key_columns[0].direction() == IndexSortDirection::Descending;
            } else {
              backend.fast_single_int = false;
            }
          } else {
            backend.largest_key_values.clear();
            backend.has_largest_key = false;
            backend.fast_single_int = false;
          }
        }
      }
    }
    if (const auto cand = key[0].integer_value(); backend.fast_single_int && cand.has_value()) {
      const bool better =
          backend.single_int_desc ? (*cand > backend.largest_int) : (*cand < backend.largest_int);
      if (!better) {
        return TopNCheckResult::Rejected;
      }
    } else if (backend.has_largest_key) {
      auto cmp = CompareRecordValues(backend.largest_key_values, key, backend.comparison_keys);
      if (!cmp.has_value()) {
        impl_->MarkBtreeFailure();
        Error error = std::move(cmp.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (*cmp != std::weak_ordering::greater) {
        return TopNCheckResult::Rejected;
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
        return TopNCheckResult::Rejected;
      }
    }
  }

  auto encoded = EncodeRecord(key, impl_->descriptor.record_options);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  auto view = RecordView::Parse(encoded->view(), impl_->descriptor.record_options);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  const std::size_t key_bytes = encoded->capacity().value();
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
    impl_->Btree().fast_single_int = false;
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
      Error error = Error::Internal("largest top-N B-tree record disappeared");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
    impl_->pending_after_eviction = true;
  }
  impl_->pending_record.emplace(std::move(*encoded));
  impl_->pending_view = *view;
  impl_->pending_sequence = *sequence;
  impl_->pending_bytes = key_bytes;
  impl_->state = BoundedTopNState::CandidatePending;
  return TopNCheckResult::Accepted;
}

Status BoundedTopN::Insert(ByteBuffer record) { return InsertEncoded(record.view()); }

Status BoundedTopN::InsertEncoded(ByteView record) {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::CandidatePending ||
      (!impl_->pending_view.has_value() && !impl_->pending_heap_candidate)) {
    return std::unexpected(Error::Misuse("top-N insertion requires a pending candidate"));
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
    return std::unexpected(Error::Misuse("top-N record shape does not match the descriptor"));
  }

  if (impl_->heap.has_value() && impl_->pending_heap_candidate) {
    Impl::HeapBackend& hb = *impl_->heap;
    const std::int64_t seq = impl_->PendingSequence();
    const bool full = hb.entries.size() == impl_->maximum_records;
    const std::size_t new_bytes = record.size();
    const std::size_t evicted_bytes = full ? hb.entries[0].record.capacity().value() : 0U;
    const std::size_t net_add = new_bytes > evicted_bytes ? (new_bytes - evicted_bytes) : 0U;
    bool spilled = false;
    if (net_add != 0U) {
      auto res = impl_->Account().ReserveExcludingSelf(ByteCount{net_add});
      if (!res.has_value()) {
        if (res.error().code() == ErrorCode::TooLarge &&
            !temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
          auto sp = impl_->SpillHeapToBtree();
          if (!sp.has_value()) {
            Close();
            return std::unexpected(std::move(sp.error()));
          }
          spilled = true;
        } else {
          Error error = std::move(res.error());
          if (temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
            Close();
          }
          return std::unexpected(std::move(error));
        }
      }
    }
    if (!spilled) {
      try {
        Impl::FastPrimaryKey fast_key{};
        {
          RecordCursor rc = view->cursor();
          if (const auto f0 = rc.Next(); f0.has_value()) {
            fast_key = Impl::ExtractFastKeyFromField(*f0, record, hb.key0_is_binary);
          }
        }
        const auto cmp = [&](const Impl::HeapEntry& a, const Impl::HeapEntry& b) {
          return impl_->HeapEntryBetter(hb, a, b);
        };
        if (full) {
          Impl::HeapEntry& root = hb.entries[0];
          if (root.record.size().value() == record.size()) {
            // In-place overwrite reuses the exact ByteBuffer allocation with zero heap churn.
            if (!record.empty()) {
              std::memcpy(root.record.mutable_view().data(), record.data(), record.size());
            }
            root.sequence = seq;
            root.fast_key = fast_key;
            if (net_add != 0U) {
              [[maybe_unused]] const auto r = impl_->Account().Release(ByteCount{net_add});
            }
          } else {
            ByteBuffer copied = ByteBuffer::CopyOf(record);
            const std::size_t actual_cap = copied.capacity().value();
            const std::size_t old_cap = root.record.capacity().value();
            root = Impl::HeapEntry{
                .record = std::move(copied),
                .sequence = seq,
                .fast_key = fast_key,
            };
            // Reconcile exact capacity delta with memory account.
            if (actual_cap > old_cap) {
              const std::size_t extra = actual_cap - old_cap;
              if (extra > net_add) {
                [[maybe_unused]] const auto r =
                    impl_->Account().ReserveWorkingSet(ByteCount{extra - net_add});
              } else if (net_add > extra) {
                [[maybe_unused]] const auto r =
                    impl_->Account().Release(ByteCount{net_add - extra});
              }
              hb.retained_bytes += extra;
            } else {
              const std::size_t release_total = net_add + (old_cap - actual_cap);
              if (release_total != 0U) {
                [[maybe_unused]] const auto r = impl_->Account().Release(ByteCount{release_total});
              }
              hb.retained_bytes -= (old_cap - actual_cap);
            }
          }
          // Restore max-heap invariant directly via sift-down from root (half the comparisons of
          // pop_heap + push_heap).
          std::size_t idx = 0U;
          const std::size_t heap_size = hb.entries.size();
          while (true) {
            const std::size_t left = (idx * 2U) + 1U;
            if (left >= heap_size) {
              break;
            }
            std::size_t worst = left;
            const std::size_t right = left + 1U;
            if (right < heap_size && cmp(hb.entries[left], hb.entries[right])) {
              worst = right;
            }
            if (!cmp(hb.entries[idx], hb.entries[worst])) {
              break;
            }
            std::swap(hb.entries[idx], hb.entries[worst]);
            idx = worst;
          }
        } else {
          ByteBuffer copied = ByteBuffer::CopyOf(record);
          const std::size_t actual_cap = copied.capacity().value();
          if (actual_cap > net_add) {
            [[maybe_unused]] const auto r =
                impl_->Account().ReserveWorkingSet(ByteCount{actual_cap - net_add});
          } else if (net_add > actual_cap) {
            [[maybe_unused]] const auto r =
                impl_->Account().Release(ByteCount{net_add - actual_cap});
          }
          hb.retained_bytes += actual_cap;
          hb.entries.push_back(Impl::HeapEntry{
              .record = std::move(copied),
              .sequence = seq,
              .fast_key = fast_key,
          });
          std::ranges::push_heap(hb.entries, cmp);
        }
        ++hb.next_sequence;
        impl_->count = hb.entries.size();
        impl_->pending_heap_candidate = false;
        impl_->pending_sequence.reset();
        impl_->state = BoundedTopNState::Writing;
        impl_->RefreshFastThreshold();
        return {};
      } catch (const std::bad_alloc&) {
        if (net_add != 0U) {
          [[maybe_unused]] const auto r = impl_->Account().Release(ByteCount{net_add});
        }
        Close();
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        if (net_add != 0U) {
          [[maybe_unused]] const auto r = impl_->Account().Release(ByteCount{net_add});
        }
        Close();
        return std::unexpected(Error::OutOfMemory());
      }
    }
    // Spilled to B-tree: evict largest if full, then insert directly into BtreeBackend below.
    if (full) {
      auto deleted = impl_->Btree().root.writer().DeleteLast();
      if (!deleted.has_value() || !*deleted) {
        impl_->MarkBtreeFailure();
        Close();
        return std::unexpected(!deleted.has_value()
                                   ? std::move(deleted.error())
                                   : Error::Internal("largest top-N record disappeared"));
      }
      --impl_->count;
    }
    // Fall through to BtreeBackend insertion using *view directly!
    Impl::BtreeBackend& backend = impl_->Btree();
    try {
      backend.queue_fields.clear();
      RecordCursor cursor = view->cursor();
      for (std::size_t index = 0; index < impl_->descriptor.key_field_count; ++index) {
        const std::optional<RecordFieldView> field = cursor.Next();
        if (!field.has_value()) {
          Close();
          return std::unexpected(Error::Corruption("top-N key ended before its descriptor"));
        }
        backend.queue_fields.push_back(field->ToOwned());
      }
      backend.queue_fields.push_back(SqlValue::Integer(seq));
      backend.queue_fields.emplace_back();
      SqlValueAccess::BorrowStableBlob(backend.queue_fields.back(), record);
      auto queue_record = EncodeRecord(backend.queue_fields, impl_->descriptor.record_options);
      if (!queue_record.has_value()) {
        Close();
        return std::unexpected(std::move(queue_record.error()));
      }
      backend.queue_fields.clear();
      auto inserted = backend.root.writer().InsertEncoded(queue_record->view());
      if (!inserted.has_value()) {
        impl_->MarkBtreeFailure();
        Close();
        return std::unexpected(std::move(inserted.error()));
      }
      ++backend.next_sequence;
      ++impl_->count;
      impl_->pending_heap_candidate = false;
      impl_->pending_sequence.reset();
      impl_->state = BoundedTopNState::Writing;
      return {};
    } catch (const std::bad_alloc&) {
      Close();
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      Close();
      return std::unexpected(Error::OutOfMemory());
    }
  }

  const RecordView pending_view = impl_->PendingView();
  auto key_comparison = CompareRecordPrefixes(*view, pending_view, impl_->descriptor.key_columns);
  if (!key_comparison.has_value()) {
    return std::unexpected(std::move(key_comparison.error()));
  }
  if (*key_comparison != std::weak_ordering::equivalent) {
    return std::unexpected(Error::Misuse("top-N record key does not match the pending candidate"));
  }

  if (!impl_->btree.has_value() || !impl_->pending_sequence.has_value()) {
    Error error = Error::Internal("top-N pending B-tree state is incomplete");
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
        Error error = Error::Corruption("top-N pending key ended before its descriptor");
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
    impl_->state = BoundedTopNState::Writing;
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
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Writing) {
    return std::unexpected(Error::Misuse("top-N rewind requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearCurrent();
  impl_->ClearFastThreshold();
  if (impl_->heap.has_value()) {
    Impl::HeapBackend& hb = *impl_->heap;
    if (hb.entries.empty()) {
      hb.current_record.reset();
      impl_->state = BoundedTopNState::Exhausted;
      return {};
    }
    if (!hb.sorted) {
      std::ranges::sort_heap(hb.entries, [&](const Impl::HeapEntry& a, const Impl::HeapEntry& b) {
        return impl_->HeapEntryBetter(hb, a, b);
      });
      hb.sorted = true;
    }
    hb.read_index = 0U;
    auto parsed = RecordView::Parse(hb.entries[0].record.view(), impl_->descriptor.record_options);
    if (!parsed.has_value()) {
      Error error = std::move(parsed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    hb.current_record = *parsed;
    impl_->state = BoundedTopNState::Positioned;
    return {};
  }
  if (impl_->count == 0U) {
    if (impl_->btree.has_value()) {
      impl_->Btree().cursor.reset();
      impl_->Btree().cursor_at_largest = false;
    }
    impl_->state = BoundedTopNState::Exhausted;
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
    Error error = Error::Corruption("nonempty top-N B-tree has no first record");
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->Btree().cursor_at_largest = false;
  impl_->state = BoundedTopNState::Positioned;
  return {};
}

Result<RecordView> BoundedTopN::current_record() const {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Positioned) {
    return std::unexpected(Error::Misuse("top-N has no current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  if (impl_->heap.has_value()) {
    if (!impl_->heap->current_record.has_value()) {
      return std::unexpected(Error::Internal("top-N heap current record is missing"));
    }
    return *impl_->heap->current_record;
  }
  auto loaded = impl_->LoadCurrent();
  if (!loaded.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(loaded.error());
    fast_threshold_ = nullptr;
    impl_.reset();
    return std::unexpected(std::move(error));
  }
  return impl_->Btree().CurrentRecord();
}

Result<bool> BoundedTopN::Next() {
  if (impl_ == nullptr || impl_->state != BoundedTopNState::Positioned) {
    return std::unexpected(Error::Misuse("top-N next requires a current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->heap.has_value()) {
    Impl::HeapBackend& hb = *impl_->heap;
    ++hb.read_index;
    if (hb.read_index >= hb.entries.size()) {
      hb.current_record.reset();
      impl_->state = BoundedTopNState::Exhausted;
      return false;
    }
    auto parsed = RecordView::Parse(hb.entries[hb.read_index].record.view(),
                                    impl_->descriptor.record_options);
    if (!parsed.has_value()) {
      Error error = std::move(parsed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    hb.current_record = *parsed;
    return true;
  }
  Impl::BtreeBackend& backend = impl_->Btree();
  if (!backend.cursor.has_value()) {
    Error error = Error::Internal("top-N B-tree cursor is unavailable");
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
    impl_->state = BoundedTopNState::Exhausted;
    return false;
  }
  return true;
}

Status BoundedTopN::Reset() { return ResetContents(std::nullopt); }

Status BoundedTopN::ResetBlock(std::size_t residual_bound) { return ResetContents(residual_bound); }

Status BoundedTopN::ResetContents(std::optional<std::size_t> residual_bound) {
  if (impl_ == nullptr) {
    return std::unexpected(Error::Misuse("cannot reset a closed top-N relation"));
  }
  if (residual_bound.has_value() && *residual_bound > impl_->maximum_records) {
    return std::unexpected(Error::Misuse("top-N block reset cannot increase its residual bound"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearFastThreshold();
  if (impl_->heap.has_value()) {
    Impl::HeapBackend& hb = *impl_->heap;
    hb.entries.clear();
    hb.current_record.reset();
    hb.read_index = 0U;
    hb.sorted = false;
    const std::size_t bytes = hb.retained_bytes;
    hb.retained_bytes = 0U;
    if (bytes != 0U && impl_->memory_account.has_value()) {
      const auto released = impl_->memory_account->Release(ByteCount{bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
    if (!residual_bound.has_value()) {
      hb.next_sequence = 0U;
    }
    impl_->pending_heap_candidate = false;
    impl_->pending_sequence.reset();
  }
  if (impl_->btree.has_value()) {
    Impl::BtreeBackend& backend = impl_->Btree();
    impl_->ClearCurrent();
    backend.cursor.reset();
    backend.cursor_at_largest = false;
    backend.has_largest_key = false;
    backend.fast_single_int = false;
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
  impl_->state = BoundedTopNState::Writing;
  impl_->ClearFastThreshold();
  return {};
}

void BoundedTopN::Close() noexcept {
  fast_threshold_ = nullptr;
  impl_.reset();
}

Result<BoundedTopN> StatementTemporaryStorage::CreateTopN(const RecordSorterDescriptor& descriptor,
                                                          std::size_t bound) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("statement temporary storage is invalid"));
  }
  return BoundedTopN::Create(descriptor, bound, *this);
}

}  // namespace modern_sqlite
