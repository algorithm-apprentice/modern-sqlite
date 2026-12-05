#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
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
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "record_sorter_prefix.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kMergeRunCount = std::numeric_limits<std::size_t>::digits + 1U;
constexpr std::size_t kMergeFanIn = 16;

using temporary_storage_detail::ComputeSortablePrefix64;
using temporary_storage_detail::Corruption;
using temporary_storage_detail::Internal;
using temporary_storage_detail::IsExactSortableKey;
using temporary_storage_detail::Misuse;
using temporary_storage_detail::TooLarge;
using temporary_storage_detail::ValidateRecordSorterDescriptor;

}  // namespace

struct RecordSorter::Impl final : TemporaryStorageSpillTarget {
  struct EntryAllocation {
    std::size_t record_size;
    std::size_t memory_bytes;
  };

  struct Entry {
    Entry(RecordView record_view, EntryAllocation allocation) noexcept
        : view(record_view),
          record_size(allocation.record_size),
          memory_bytes(allocation.memory_bytes) {}

    [[nodiscard]] static Result<std::unique_ptr<Entry>> Create(ByteView encoded,
                                                               RecordCodecOptions options) {
      return Allocate(encoded.size(), options, [encoded](MutableByteView destination) -> Status {
        std::ranges::copy(encoded, destination.begin());
        return {};
      });
    }

    [[nodiscard]] static Result<std::unique_ptr<Entry>> Create(std::span<const SqlValue> values,
                                                               std::size_t record_size,
                                                               RecordCodecOptions options) {
      return Allocate(record_size, options,
                      [values, options](MutableByteView destination) -> Status {
                        auto encoded = EncodeRecordInto(values, destination, options);
                        if (!encoded.has_value()) {
                          return std::unexpected(std::move(encoded.error()));
                        }
                        return {};
                      });
    }

    [[nodiscard]] ByteView encoded() const noexcept {
      return ByteView{reinterpret_cast<const std::byte*>(this + 1), record_size};
    }

    static void operator delete(void* storage) noexcept { ::operator delete(storage); }
    static void operator delete(void* storage, std::size_t) noexcept { ::operator delete(storage); }

   private:
    template <typename Encoder>
    [[nodiscard]] static Result<std::unique_ptr<Entry>> Allocate(std::size_t record_size,
                                                                 RecordCodecOptions options,
                                                                 Encoder&& encode) {
      if (record_size > std::numeric_limits<std::size_t>::max() - sizeof(Entry)) {
        return std::unexpected(TooLarge("sorter record allocation size overflows"));
      }
      const std::size_t allocation_size = sizeof(Entry) + record_size;
      void* storage = nullptr;
      try {
        storage = ::operator new(allocation_size);
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      }
      const MutableByteView destination{
          static_cast<std::byte*>(storage) + sizeof(Entry),
          record_size,
      };
      auto encoded = std::forward<Encoder>(encode)(destination);
      if (!encoded.has_value()) {
        ::operator delete(storage);
        return std::unexpected(std::move(encoded.error()));
      }
      auto parsed = RecordView::Parse(destination, options);
      if (!parsed.has_value()) {
        ::operator delete(storage);
        return std::unexpected(std::move(parsed.error()));
      }
      Entry* entry = std::construct_at(static_cast<Entry*>(storage), *parsed,
                                       EntryAllocation{
                                           .record_size = record_size,
                                           .memory_bytes = allocation_size,
                                       });
      return std::unique_ptr<Entry>{entry};
    }

   public:
    RecordView view;
    std::size_t record_size;
    std::size_t memory_bytes;
    std::unique_ptr<Entry> next;
  };

  using Run = std::unique_ptr<Entry>;

  static constexpr std::uint64_t kNoBulkOffset = std::numeric_limits<std::uint64_t>::max();
  static constexpr std::size_t kBulkHeaderSize = 5U * sizeof(std::uint64_t);
  static constexpr std::size_t kBulkAlignment = 8U;

  enum class BulkHeaderField : std::uint8_t {
    Next = 0,
    SizeAndHeaderOffset = 1,
    HeaderEndAndFieldCount = 2,
    Key0Prefix = 3,
    Key1Prefix = 4,
  };

  [[nodiscard]] static Result<std::size_t> BulkCellSize(std::size_t record_size) {
    if (record_size > std::numeric_limits<std::size_t>::max() - kBulkHeaderSize) {
      return std::unexpected(TooLarge("sorter bulk record size overflows"));
    }
    const std::size_t unaligned = kBulkHeaderSize + record_size;
    if (unaligned > std::numeric_limits<std::size_t>::max() - (kBulkAlignment - 1U)) {
      return std::unexpected(TooLarge("sorter bulk alignment overflows"));
    }
    return (unaligned + kBulkAlignment - 1U) & ~(kBulkAlignment - 1U);
  }

  struct PmaRun {
    explicit PmaRun(std::uint64_t run_ordinal) noexcept : ordinal(run_ordinal) {}

    temporary_storage_detail::SorterExtentLease extent;
    std::uint64_t ordinal;
    std::unique_ptr<PmaRun> next;
  };

  static_assert(sizeof(PmaRun) <= sizeof(Entry));

  struct BulkGrowth {
    std::size_t required_size;
    std::size_t preferred_size;
  };

  struct DetachedPmaRun {
    DetachedPmaRun(TemporaryMemoryAccount& owned_account, std::unique_ptr<PmaRun> owned_run,
                   std::size_t owned_reserved_bytes) noexcept
        : account(&owned_account),
          run(std::move(owned_run)),
          reserved_bytes(owned_reserved_bytes) {}

    DetachedPmaRun(const DetachedPmaRun&) = delete;
    DetachedPmaRun& operator=(const DetachedPmaRun&) = delete;
    DetachedPmaRun(DetachedPmaRun&& other) noexcept
        : account(std::exchange(other.account, nullptr)),
          run(std::move(other.run)),
          reserved_bytes(std::exchange(other.reserved_bytes, 0U)) {}
    DetachedPmaRun& operator=(DetachedPmaRun&& other) noexcept {
      if (this != &other) {
        Release();
        account = std::exchange(other.account, nullptr);
        run = std::move(other.run);
        reserved_bytes = std::exchange(other.reserved_bytes, 0U);
      }
      return *this;
    }

    ~DetachedPmaRun() { Release(); }

    void Release() noexcept {
      run.reset();
      if (account != nullptr && reserved_bytes != 0U) {
        const auto released = account->Release(ByteCount{reserved_bytes});
        if (!released.has_value()) {
          std::terminate();
        }
      }
      account = nullptr;
      reserved_bytes = 0;
    }

    [[nodiscard]] std::unique_ptr<PmaRun> Commit() noexcept {
      account = nullptr;
      reserved_bytes = 0;
      return std::move(run);
    }

    TemporaryMemoryAccount* account;
    std::unique_ptr<PmaRun> run;
    std::size_t reserved_bytes;
  };

  enum class PmaMemoryUse : std::uint8_t {
    Drain,
    Spill,
  };

  [[nodiscard]] static Status ReservePmaBytes(TemporaryMemoryAccount& account, ByteCount amount,
                                              PmaMemoryUse use) {
    if (use == PmaMemoryUse::Spill) {
      return account.ReserveWorkingSet(amount);
    }
    auto reserved = account.Reserve(amount);
    if (reserved.has_value() || reserved.error().code() != ErrorCode::kTooLarge) {
      return reserved;
    }
    return account.ReserveWorkingSet(amount);
  }

  static void ReleasePmaBytes(TemporaryMemoryAccount& account, std::size_t amount) noexcept {
    const auto released = account.Release(ByteCount{amount});
    if (!released.has_value()) {
      std::terminate();
    }
  }

  [[nodiscard]] static Result<ByteBuffer> AllocatePmaBuffer(TemporaryMemoryAccount& account,
                                                            ByteCount size, PmaMemoryUse use) {
    auto reserved = ReservePmaBytes(account, size, use);
    if (!reserved.has_value()) {
      return std::unexpected(std::move(reserved.error()));
    }
    ByteBuffer buffer;
    try {
      buffer = ByteBuffer{size};
    } catch (const std::bad_alloc&) {
      ReleasePmaBytes(account, size.value());
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      ReleasePmaBytes(account, size.value());
      return std::unexpected(Error::OutOfMemory());
    }
    const std::size_t actual_bytes = buffer.capacity().value();
    if (actual_bytes > size.value()) {
      auto additional = ReservePmaBytes(account, ByteCount{actual_bytes - size.value()}, use);
      if (!additional.has_value()) {
        buffer = ByteBuffer{};
        ReleasePmaBytes(account, size.value());
        return std::unexpected(std::move(additional.error()));
      }
    }
    return buffer;
  }

  class PmaWriter final {
   public:
    PmaWriter(const PmaWriter&) = delete;
    PmaWriter& operator=(const PmaWriter&) = delete;
    PmaWriter(PmaWriter&& other) noexcept
        : file_(other.file_),
          account_(std::exchange(other.account_, nullptr)),
          buffer_(std::move(other.buffer_)),
          offset_(other.offset_),
          limit_(other.limit_),
          buffer_begin_(other.buffer_begin_),
          buffer_end_(other.buffer_end_) {}
    PmaWriter& operator=(PmaWriter&&) = delete;
    ~PmaWriter() { ReleaseBuffer(); }

    [[nodiscard]] static Result<PmaWriter> Create(
        const temporary_storage_detail::SorterExtentLease& extent, TemporaryMemoryAccount& account,
        ByteCount page_size) {
      auto buffer = AllocatePmaBuffer(account, page_size, PmaMemoryUse::Spill);
      if (!buffer.has_value()) {
        return std::unexpected(std::move(buffer.error()));
      }
      return PmaWriter{extent, account, std::move(*buffer)};
    }

    [[nodiscard]] Status WriteRecord(ByteView record) {
      auto storage_size = RecordStorageSize(record);
      if (!storage_size.has_value()) {
        return std::unexpected(std::move(storage_size.error()));
      }
      if (offset_ > limit_ || *storage_size > limit_ - offset_) {
        return std::unexpected(Internal("PMA record exceeds its allocated extent"));
      }
      std::array<std::byte, 9> header{};
      auto encoded = EncodeSqliteVarint(static_cast<std::uint64_t>(record.size()), header);
      if (!encoded.has_value()) {
        std::terminate();
      }
      auto appended = Append(ByteView{header}.first(encoded->value()));
      if (!appended.has_value()) {
        return std::unexpected(std::move(appended.error()));
      }
      return Append(record);
    }

    [[nodiscard]] Status Finish() {
      if (offset_ != limit_) {
        return std::unexpected(Internal("PMA run did not fill its allocated extent"));
      }
      auto flushed = Flush();
      if (!flushed.has_value()) {
        return std::unexpected(std::move(flushed.error()));
      }
      ReleaseBuffer();
      return {};
    }

   private:
    PmaWriter(const temporary_storage_detail::SorterExtentLease& extent,
              TemporaryMemoryAccount& account, ByteBuffer buffer) noexcept
        : file_(&extent.file()),
          account_(&account),
          buffer_(std::move(buffer)),
          offset_(extent.begin()),
          limit_(offset_ + extent.size()),
          buffer_begin_(static_cast<std::size_t>(offset_ % buffer_.size().value())),
          buffer_end_(buffer_begin_) {}

    [[nodiscard]] Status Append(ByteView source) {
      if (buffer_.empty()) {
        return std::unexpected(Misuse("PMA writer has already finished"));
      }
      if (offset_ > limit_ || source.size() > limit_ - offset_) {
        return std::unexpected(Internal("PMA output crosses its allocated extent"));
      }
      while (!source.empty()) {
        const std::size_t amount = std::min(source.size(), buffer_.size().value() - buffer_end_);
        std::ranges::copy(source.first(amount),
                          buffer_.mutable_view().subspan(buffer_end_).begin());
        buffer_end_ += amount;
        offset_ += amount;
        source = source.subspan(amount);
        if (buffer_end_ == buffer_.size().value()) {
          auto flushed = Flush();
          if (!flushed.has_value()) {
            return std::unexpected(std::move(flushed.error()));
          }
        }
      }
      return {};
    }

    [[nodiscard]] Status Flush() {
      if (buffer_begin_ == buffer_end_) {
        return {};
      }
      const std::size_t amount = buffer_end_ - buffer_begin_;
      auto written = file_->WriteAt(buffer_.view().subspan(buffer_begin_, amount),
                                    FileOffset{offset_ - amount});
      if (!written.has_value()) {
        return std::unexpected(std::move(written.error()));
      }
      MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(
          instrumentation::AggregateWorkMetric::SorterSpillWrites);
      buffer_begin_ = 0;
      buffer_end_ = 0;
      return {};
    }

    void ReleaseBuffer() noexcept {
      const std::size_t bytes = buffer_.capacity().value();
      buffer_ = ByteBuffer{};
      if (account_ != nullptr && bytes != 0U) {
        ReleasePmaBytes(*account_, bytes);
      }
    }

    File* file_;
    TemporaryMemoryAccount* account_;
    ByteBuffer buffer_;
    std::uint64_t offset_;
    std::uint64_t limit_;
    std::size_t buffer_begin_;
    std::size_t buffer_end_;
  };

  struct PmaReader {
    PmaReader(File& input, const PmaRun& input_run, ByteBuffer page_buffer) noexcept
        : file(&input),
          begin(input_run.extent.begin()),
          end(begin + input_run.extent.size()),
          offset(begin),
          ordinal(input_run.ordinal),
          buffer(std::move(page_buffer)) {}

    File* file;
    std::uint64_t begin;
    std::uint64_t end;
    std::uint64_t offset;
    std::uint64_t ordinal;
    ByteBuffer buffer;
    std::size_t buffer_position = 0;
    std::size_t buffer_limit = 0;
    ByteBuffer record;
    std::optional<RecordView> view;
    bool exhausted = false;
  };

  struct MergeCursor {
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    using ReaderArray = std::unique_ptr<std::optional<PmaReader>[]>;
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    using HeapArray = std::unique_ptr<std::size_t[]>;

    MergeCursor(const RecordSorterDescriptor& sorter_descriptor,
                TemporaryMemoryAccount& memory_account, PmaMemoryUse memory_use,
                ReaderArray owned_readers, HeapArray owned_heap, std::size_t input_count) noexcept
        : descriptor(&sorter_descriptor),
          account(memory_account),
          use(memory_use),
          readers(std::move(owned_readers)),
          heap(std::move(owned_heap)),
          reader_count(input_count) {}

    ~MergeCursor() {
      for (std::size_t index = 0; index < reader_count; ++index) {
        std::optional<PmaReader>& reader = readers[index];
        if (reader.has_value()) {
          reader->view.reset();
          reader->record = ByteBuffer{};
          reader->buffer = ByteBuffer{};
        }
      }
      if (charged_bytes != 0U) {
        ReleasePmaBytes(account, charged_bytes);
      }
    }

    [[nodiscard]] static Result<std::unique_ptr<MergeCursor>> Create(
        File& file, std::span<PmaRun* const> runs, const RecordSorterDescriptor& descriptor,
        TemporaryMemoryAccount& account, ByteCount page_size, PmaMemoryUse use) {
      if (runs.empty() || runs.size() > kMergeFanIn) {
        return std::unexpected(Misuse("PMA merge fan-in is invalid"));
      }
      if (runs.size() >
              std::numeric_limits<std::size_t>::max() / sizeof(std::optional<PmaReader>) ||
          runs.size() > std::numeric_limits<std::size_t>::max() / sizeof(std::size_t)) {
        return std::unexpected(TooLarge("PMA merge allocation size overflows"));
      }
      const std::size_t reader_bytes = runs.size() * sizeof(std::optional<PmaReader>);
      const std::size_t heap_bytes = runs.size() * sizeof(std::size_t);
      if (reader_bytes > std::numeric_limits<std::size_t>::max() - sizeof(MergeCursor) ||
          heap_bytes >
              std::numeric_limits<std::size_t>::max() - sizeof(MergeCursor) - reader_bytes) {
        return std::unexpected(TooLarge("PMA merge memory accounting overflows"));
      }
      const std::size_t base_bytes = sizeof(MergeCursor) + reader_bytes + heap_bytes;
      auto reserved = ReservePmaBytes(account, ByteCount{base_bytes}, use);
      if (!reserved.has_value()) {
        return std::unexpected(std::move(reserved.error()));
      }
      std::unique_ptr<MergeCursor> cursor;
      try {
        // Exact-size arrays avoid charging the unused portion of the 16-way fan-in.
        // NOLINTNEXTLINE(modernize-avoid-c-arrays)
        auto readers = std::make_unique<std::optional<PmaReader>[]>(runs.size());
        // NOLINTNEXTLINE(modernize-avoid-c-arrays)
        auto heap = std::make_unique<std::size_t[]>(runs.size());
        cursor = std::make_unique<MergeCursor>(descriptor, account, use, std::move(readers),
                                               std::move(heap), runs.size());
      } catch (const std::bad_alloc&) {
        ReleasePmaBytes(account, base_bytes);
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        ReleasePmaBytes(account, base_bytes);
        return std::unexpected(Error::OutOfMemory());
      }
      cursor->charged_bytes = base_bytes;
      for (std::size_t index = 0; index < runs.size(); ++index) {
        auto buffer = AllocatePmaBuffer(account, page_size, use);
        if (!buffer.has_value()) {
          return std::unexpected(std::move(buffer.error()));
        }
        cursor->charged_bytes += buffer->capacity().value();
        cursor->readers[index].emplace(file, *runs[index], std::move(*buffer));
        auto advanced = cursor->AdvanceReader(index);
        if (!advanced.has_value()) {
          return std::unexpected(std::move(advanced.error()));
        }
        if (!cursor->Reader(index).exhausted) {
          cursor->heap[cursor->heap_size++] = index;
        }
      }
      for (std::size_t index = cursor->heap_size / 2U; index > 0U; --index) {
        cursor->SiftDown(index - 1U);
      }
      return cursor;
    }

    [[nodiscard]] bool empty() const noexcept { return heap_size == 0U; }

    [[nodiscard]] const RecordView& current() const noexcept {
      if (empty()) {
        std::terminate();
      }
      const std::optional<PmaReader>& reader = readers[heap[0]];
      if (!reader.has_value() || !reader->view.has_value()) {
        std::terminate();
      }
      return *reader->view;  // NOLINT(bugprone-unchecked-optional-access)
    }

    [[nodiscard]] Result<bool> Next() {
      if (empty()) {
        return std::unexpected(Misuse("PMA merge cursor is exhausted"));
      }
      auto advanced = AdvanceReader(heap[0]);
      if (!advanced.has_value()) {
        return std::unexpected(std::move(advanced.error()));
      }
      if (Reader(heap[0]).exhausted) {
        heap[0] = heap[heap_size - 1U];
        --heap_size;
      }
      if (!empty()) {
        SiftDown(0);
      }
      return !empty();
    }

   private:
    [[nodiscard]] PmaReader& Reader(std::size_t index) noexcept {
      if (index >= reader_count || !readers[index].has_value()) {
        std::terminate();
      }
      return *readers[index];  // NOLINT(bugprone-unchecked-optional-access)
    }

    [[nodiscard]] const PmaReader& Reader(std::size_t index) const noexcept {
      if (index >= reader_count || !readers[index].has_value()) {
        std::terminate();
      }
      return *readers[index];  // NOLINT(bugprone-unchecked-optional-access)
    }

    [[nodiscard]] Result<void> AdvanceReader(std::size_t index) {
      PmaReader& reader = Reader(index);
      reader.view.reset();
      ReleaseBuffer(reader.record);
      if (reader.offset == reader.end) {
        ReleaseBuffer(reader.buffer);
        reader.exhausted = true;
        return {};
      }
      if (reader.offset < reader.begin || reader.offset > reader.end) {
        return std::unexpected(Corruption("PMA reader advanced beyond its extent"));
      }

      std::array<std::byte, 9> header{};
      const std::uint64_t record_offset = reader.offset;
      std::size_t header_size = 0;
      while (header_size < header.size() && reader.offset < reader.end) {
        auto read = ReadBuffered(reader, MutableByteView{header}.subspan(header_size, 1U));
        if (!read.has_value()) {
          return std::unexpected(std::move(read.error()));
        }
        const std::byte byte = header[header_size++];
        if ((std::to_integer<std::uint8_t>(byte) & 0x80U) == 0U) {
          break;
        }
      }
      auto decoded = DecodeSqliteVarint(ByteView{header}.first(header_size));
      if (!decoded.has_value()) {
        return std::unexpected(Corruption("PMA record-size varint is malformed"));
      }
      const std::uint64_t size = decoded->value;
      const std::uint64_t header_bytes = decoded->bytes_consumed.value();
      if (header_bytes > reader.end - record_offset) {
        return std::unexpected(Corruption("PMA record-size varint crosses its extent"));
      }
      const std::uint64_t payload_offset = reader.offset;
      if (size > reader.end - payload_offset || size > std::numeric_limits<std::size_t>::max()) {
        return std::unexpected(Corruption("PMA record payload crosses its extent"));
      }
      const auto allocation_size = static_cast<std::size_t>(size);
      auto next_record = AllocatePmaBuffer(account, ByteCount{allocation_size}, use);
      if (!next_record.has_value()) {
        return std::unexpected(std::move(next_record.error()));
      }
      charged_bytes += next_record->capacity().value();
      reader.record = std::move(*next_record);
      auto payload_read = ReadBuffered(reader, reader.record.mutable_view());
      if (!payload_read.has_value()) {
        return std::unexpected(std::move(payload_read.error()));
      }
      auto parsed = RecordView::Parse(reader.record.view(), descriptor->record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      if (parsed->field_count() != descriptor->field_count) {
        return std::unexpected(Corruption("PMA record field count does not match the descriptor"));
      }
      reader.view = *parsed;
      reader.exhausted = false;
      return {};
    }

    [[nodiscard]] static Status ReadBuffered(PmaReader& reader, MutableByteView destination) {
      if (reader.offset > reader.end || destination.size() > reader.end - reader.offset) {
        return std::unexpected(Corruption("PMA read crosses its extent"));
      }
      while (!destination.empty()) {
        if (reader.buffer_position == reader.buffer_limit) {
          const std::size_t page_size = reader.buffer.size().value();
          const auto page_remaining =
              page_size - static_cast<std::size_t>(reader.offset % page_size);
          const auto amount = static_cast<std::size_t>(
              std::min<std::uint64_t>(page_remaining, reader.end - reader.offset));
          auto read = reader.file->ReadAt(reader.buffer.mutable_view().first(amount),
                                          FileOffset{reader.offset});
          if (!read.has_value()) {
            return std::unexpected(std::move(read.error()));
          }
          if (!read->complete()) {
            return std::unexpected(Corruption("PMA input refill is truncated"));
          }
          reader.buffer_position = 0;
          reader.buffer_limit = amount;
        }
        const std::size_t amount =
            std::min(destination.size(), reader.buffer_limit - reader.buffer_position);
        std::ranges::copy(reader.buffer.view().subspan(reader.buffer_position, amount),
                          destination.begin());
        reader.buffer_position += amount;
        reader.offset += amount;
        destination = destination.subspan(amount);
      }
      return {};
    }

    void ReleaseBuffer(ByteBuffer& buffer) noexcept {
      const std::size_t bytes = buffer.capacity().value();
      buffer = ByteBuffer{};
      if (bytes > charged_bytes) {
        std::terminate();
      }
      if (bytes != 0U) {
        ReleasePmaBytes(account, bytes);
        charged_bytes -= bytes;
      }
    }

    [[nodiscard]] bool ComesBefore(std::size_t left_index, std::size_t right_index) const noexcept {
      const PmaReader& left = Reader(left_index);
      const PmaReader& right = Reader(right_index);
      if (!left.view.has_value() || !right.view.has_value()) {
        std::terminate();
      }
      const auto comparison =
          CompareRecordPrefixes(*left.view, *right.view, descriptor->key_columns);
      if (!comparison.has_value()) {
        std::terminate();
      }
      if (*comparison == std::weak_ordering::equivalent) {
        return left.ordinal < right.ordinal;
      }
      return *comparison == std::weak_ordering::less;
    }

    void SiftDown(std::size_t parent) noexcept {
      while (true) {
        const std::size_t left = parent * 2U + 1U;
        if (left >= heap_size) {
          return;
        }
        const std::size_t right = left + 1U;
        std::size_t selected = left;
        if (right < heap_size && ComesBefore(heap[right], heap[left])) {
          selected = right;
        }
        if (!ComesBefore(heap[selected], heap[parent])) {
          return;
        }
        std::swap(heap[selected], heap[parent]);
        parent = selected;
      }
    }

    const RecordSorterDescriptor* descriptor;
    TemporaryMemoryAccount& account;
    PmaMemoryUse use;
    ReaderArray readers;
    HeapArray heap;
    std::size_t reader_count = 0;
    std::size_t heap_size = 0;
    std::size_t charged_bytes = 0;
  };

  Impl(RecordSorterDescriptor owned_descriptor,
       temporary_storage_detail::StatementState& owning_state, ByteCount threshold,
       std::uint64_t owned_sorter_ordinal) noexcept
      : descriptor(std::move(owned_descriptor)),
        statement_state(&owning_state),
        memory_threshold(threshold),
        sorter_ordinal(owned_sorter_ordinal),
        key0_is_binary(!descriptor.key_columns.empty() &&
                       &descriptor.key_columns[0].collation() == &BinaryCollation()),
        key1_is_binary(descriptor.key_columns.size() >= 2U &&
                       &descriptor.key_columns[1].collation() == &BinaryCollation()) {}

  ~Impl() override { ClearAll(); }

  [[nodiscard]] TemporaryMemoryAccount& Account() noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] bool UsesBulkArena() const noexcept { return true; }

  [[nodiscard]] bool FileSpillEnabled() const noexcept {
    return temporary_storage_detail::SorterStorageAccess::FileSpill(*statement_state);
  }

  [[nodiscard]] static std::size_t BulkFieldOffset(BulkHeaderField field) noexcept {
    return static_cast<std::size_t>(field) * sizeof(std::uint64_t);
  }

  [[nodiscard]] std::uint64_t LoadBulkField(std::uint64_t offset,
                                            BulkHeaderField field) const noexcept {
    std::uint64_t value = 0U;
    std::memcpy(
        &value,
        bulk_memory.view().data() + static_cast<std::size_t>(offset) + BulkFieldOffset(field),
        sizeof(std::uint64_t));
    return value;
  }

  void StoreBulkField(MutableByteView bytes, std::uint64_t offset, BulkHeaderField field,
                      std::uint64_t value) const noexcept {
    std::memcpy(bytes.data() + static_cast<std::size_t>(offset) + BulkFieldOffset(field), &value,
                sizeof(std::uint64_t));
  }

  void StoreBulkField(std::uint64_t offset, BulkHeaderField field, std::uint64_t value) noexcept {
    StoreBulkField(bulk_memory.mutable_view(), offset, field, value);
  }

  [[nodiscard]] ByteView BulkRecord(std::uint64_t offset) const noexcept {
    const std::uint64_t packed = LoadBulkField(offset, BulkHeaderField::SizeAndHeaderOffset);
    const auto record_size = static_cast<std::size_t>(packed >> 8U);
    const std::size_t start = static_cast<std::size_t>(offset) + kBulkHeaderSize;
    return bulk_memory.view().subspan(start, record_size);
  }

  [[nodiscard]] RecordView BulkView(std::uint64_t offset) const noexcept {
    const std::uint64_t packed0 = LoadBulkField(offset, BulkHeaderField::SizeAndHeaderOffset);
    const std::uint64_t packed1 = LoadBulkField(offset, BulkHeaderField::HeaderEndAndFieldCount);
    const auto record_size = static_cast<std::size_t>(packed0 >> 8U);
    const auto header_offset = static_cast<std::size_t>(packed0 & 0x0fU);
    const auto header_end = static_cast<std::size_t>(packed1 >> 16U);
    const auto field_count = static_cast<std::size_t>(packed1 & 0xffffU);
    const ByteView encoded =
        bulk_memory.view().subspan(static_cast<std::size_t>(offset) + kBulkHeaderSize, record_size);
    auto rebound = record_codec_detail::ValidatedRecordAccess::Rebind(
        encoded, record_codec_detail::ValidatedRecordLayout{
                     .encoded_size = record_size,
                     .header_offset = header_offset,
                     .header_end = header_end,
                     .field_count = field_count,
                 });
    if (!rebound.has_value()) {
      std::terminate();
    }
    return *rebound;
  }

  [[nodiscard]] std::uint64_t BulkNext(std::uint64_t offset) const noexcept {
    return LoadBulkField(offset, BulkHeaderField::Next);
  }

  void SetBulkNext(std::uint64_t offset, std::uint64_t next) noexcept {
    StoreBulkField(offset, BulkHeaderField::Next, next);
  }

  void ReleaseAccountBytes(std::size_t amount) noexcept {
    if (amount == 0U) {
      return;
    }
    const auto released = Account().Release(ByteCount{amount});
    if (!released.has_value()) {
      std::terminate();
    }
  }

  [[nodiscard]] Result<DetachedPmaRun> PreparePmaRun(ByteCount transferable_bytes,
                                                     std::uint64_t ordinal) {
    const std::size_t reserved_bytes = transferable_bytes.value() < sizeof(PmaRun)
                                           ? sizeof(PmaRun) - transferable_bytes.value()
                                           : 0U;
    if (reserved_bytes != 0U) {
      auto reserved = Account().ReserveExcludingSelf(ByteCount{reserved_bytes});
      if (!reserved.has_value()) {
        return std::unexpected(std::move(reserved.error()));
      }
    }

    std::unique_ptr<PmaRun> run;
    try {
      run = std::make_unique<PmaRun>(ordinal);
    } catch (const std::bad_alloc&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    }
    return DetachedPmaRun{Account(), std::move(run), reserved_bytes};
  }

  [[nodiscard]] std::size_t BulkFairnessThreshold() const noexcept {
    if (temporary_storage_detail::SorterStorageAccess::OwnerCount(*statement_state) == 0U) {
      std::terminate();
    }
    return std::max<std::size_t>(
        1U, temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) /
                temporary_storage_detail::SorterStorageAccess::OwnerCount(*statement_state));
  }

  [[nodiscard]] Status ReplaceBulkBuffer(BulkGrowth growth) {
    const std::size_t old_charge = bulk_charged_bytes;
    const std::size_t exact_charge = std::max(growth.required_size, old_charge);
    std::size_t reserved_bytes = exact_charge - old_charge;
    if (reserved_bytes != 0U) {
      auto reserved = Account().ReserveExcludingSelf(ByteCount{reserved_bytes});
      if (!reserved.has_value()) {
        return reserved;
      }
    }

    const std::size_t retained =
        temporary_storage_detail::SorterStorageAccess::Retained(*statement_state);
    const std::size_t headroom =
        retained < temporary_storage_detail::SorterStorageAccess::Budget(*statement_state)
            ? temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) - retained
            : 0U;
    const std::size_t optional_limit = std::max(exact_charge, growth.preferred_size);
    const std::size_t target_charge =
        std::min(optional_limit, exact_charge > std::numeric_limits<std::size_t>::max() - headroom
                                     ? std::numeric_limits<std::size_t>::max()
                                     : exact_charge + headroom);
    if (target_charge > exact_charge) {
      const std::size_t optional_bytes = target_charge - exact_charge;
      auto optional = Account().ReserveExcludingSelf(ByteCount{optional_bytes});
      if (optional.has_value()) {
        reserved_bytes += optional_bytes;
      } else if (optional.error().code() != ErrorCode::kTooLarge) {
        Error error = std::move(optional.error());
        ReleaseAccountBytes(reserved_bytes);
        return std::unexpected(std::move(error));
      }
    }

    const std::size_t requested_size = old_charge + reserved_bytes;
    ByteBuffer replacement;
    try {
      replacement = ByteBuffer{ByteCount{requested_size}};
    } catch (const std::bad_alloc&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    }

    const std::size_t actual_charge = replacement.capacity().value();
    const std::size_t projected_charge = old_charge + reserved_bytes;
    if (actual_charge > projected_charge) {
      const std::size_t additional = actual_charge - projected_charge;
      auto reconciled = Account().ReserveExcludingSelf(ByteCount{additional});
      if (!reconciled.has_value()) {
        replacement = ByteBuffer{};
        ReleaseAccountBytes(reserved_bytes);
        return reconciled;
      }
      reserved_bytes += additional;
    } else if (actual_charge < projected_charge) {
      const std::size_t excess = projected_charge - actual_charge;
      ReleaseAccountBytes(excess);
      reserved_bytes -= excess;
    }

    if (bulk_used != 0U) {
      std::ranges::copy(bulk_memory.view().first(bulk_used), replacement.mutable_view().begin());
    }
    bulk_memory = std::move(replacement);
    bulk_charged_bytes = actual_charge;
    entry_memory_bytes = actual_charge;
    return {};
  }

  [[nodiscard]] Status EnsureBulkCapacity(std::size_t required) {
    if (required <= bulk_memory.size().value()) {
      return {};
    }
    if (required > memory_threshold.value()) {
      return std::unexpected(TooLarge("sorter bulk record exceeds the memory threshold"));
    }

    const std::size_t page_size =
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state).value();
    std::size_t requested = required;
    if (bulk_memory.empty()) {
      const std::size_t geometric_target =
          required > memory_threshold.value() - required ? memory_threshold.value() : required * 2U;
      const std::size_t initial_target = std::min(
          {page_size, memory_threshold.value(), BulkFairnessThreshold(), geometric_target});
      requested = std::max(required, initial_target);
    } else {
      const std::size_t current_size = bulk_memory.size().value();
      const std::size_t doubled = current_size > memory_threshold.value() - current_size
                                      ? memory_threshold.value()
                                      : current_size * 2U;
      requested = std::max(required, doubled);
    }
    return ReplaceBulkBuffer(BulkGrowth{
        .required_size = required,
        .preferred_size = requested,
    });
  }

  [[nodiscard]] Status PublishBulkRecord(ByteView encoded,
                                         record_codec_detail::ValidatedRecordLayout layout,
                                         const RecordView& view) {
    auto cell_size = BulkCellSize(encoded.size());
    if (!cell_size.has_value()) {
      return std::unexpected(std::move(cell_size.error()));
    }
    if (*cell_size > std::numeric_limits<std::size_t>::max() - bulk_used) {
      return std::unexpected(TooLarge("sorter bulk arena size overflows"));
    }
    const std::size_t required = bulk_used + *cell_size;
    auto capacity = EnsureBulkCapacity(required);
    if (!capacity.has_value()) {
      return capacity;
    }

    std::uint64_t key0 = 0U;
    std::uint64_t key1 = 0U;
    std::uint64_t exact_flag = 0U;
    bool exact1 = false;
    RecordCursor rc = view.cursor();
    if (const auto f0 = rc.Next(); f0.has_value()) {
      key0 = ComputeSortablePrefix64(*f0, descriptor.key_columns[0], key0_is_binary);
      if (IsExactSortableKey(*f0)) {
        exact_flag = 0x10U;
      }
    }
    if (descriptor.key_field_count >= 2U) {
      if (const auto f1 = rc.Next(); f1.has_value()) {
        key1 = ComputeSortablePrefix64(*f1, descriptor.key_columns[1], key1_is_binary);
        exact1 = IsExactSortableKey(*f1);
      }
    }
    RecordBulkSortKey(key0, exact_flag != 0U, key1, exact1);

    const std::uint64_t offset = bulk_used;
    const MutableByteView arena = bulk_memory.mutable_view();
    StoreBulkField(arena, offset, BulkHeaderField::Next, kNoBulkOffset);
    StoreBulkField(arena, offset, BulkHeaderField::SizeAndHeaderOffset,
                   (static_cast<std::uint64_t>(encoded.size()) << 8U) | exact_flag |
                       static_cast<std::uint64_t>(layout.header_offset & 0x0fU));
    StoreBulkField(arena, offset, BulkHeaderField::HeaderEndAndFieldCount,
                   (static_cast<std::uint64_t>(layout.header_end) << 16U) |
                       static_cast<std::uint64_t>(layout.field_count & 0xffffU));
    StoreBulkField(arena, offset, BulkHeaderField::Key0Prefix, key0);
    StoreBulkField(arena, offset, BulkHeaderField::Key1Prefix, key1);
    std::memcpy(arena.data() + bulk_used + kBulkHeaderSize, encoded.data(), encoded.size());
    if (bulk_tail == kNoBulkOffset) {
      bulk_head = offset;
    } else {
      SetBulkNext(bulk_tail, offset);
    }
    bulk_tail = offset;
    bulk_used = required;
    ++bulk_record_count;
    ++count;
    return {};
  }

  [[nodiscard]] bool TryInsertSmallBulk(std::span<const SqlValue> values) noexcept {
    constexpr std::size_t kMaxFastFields = 4U;
    const std::size_t n = values.size();
    if (n == 0U || n > kMaxFastFields || bulk_memory.size().value() <= bulk_used) {
      return false;
    }
    const bool allow_const = descriptor.record_options.schema_format >= RecordSchemaFormat::kFour;
    std::array<std::uint8_t, kMaxFastFields> serial_types{};
    std::array<std::uint8_t, kMaxFastFields> field_sizes{};
    std::array<const void*, kMaxFastFields> byte_ptrs{};
    std::size_t body_size = 0U;
    for (std::size_t i = 0U; i < n; ++i) {
      const SqlValue& src = values[i];
      switch (src.type()) {
        case SqlValueType::kNull:
          serial_types[i] = 0U;
          field_sizes[i] = 0U;
          break;
        case SqlValueType::kInteger: {
          const std::int64_t v = src.integer_value().value_or(0);
          if (v == 0 && allow_const) {
            serial_types[i] = 8U;
            field_sizes[i] = 0U;
          } else if (v == 1 && allow_const) {
            serial_types[i] = 9U;
            field_sizes[i] = 0U;
          } else if (v >= -128 && v <= 127) {
            serial_types[i] = 1U;
            field_sizes[i] = 1U;
            body_size += 1U;
          } else if (v >= -32768 && v <= 32767) {
            serial_types[i] = 2U;
            field_sizes[i] = 2U;
            body_size += 2U;
          } else if (v >= -8388608 && v <= 8388607) {
            serial_types[i] = 3U;
            field_sizes[i] = 3U;
            body_size += 3U;
          } else if (v >= std::numeric_limits<std::int32_t>::min() &&
                     v <= std::numeric_limits<std::int32_t>::max()) {
            serial_types[i] = 4U;
            field_sizes[i] = 4U;
            body_size += 4U;
          } else if (v >= std::int64_t{-140737488355328} && v <= std::int64_t{140737488355327}) {
            serial_types[i] = 5U;
            field_sizes[i] = 6U;
            body_size += 6U;
          } else {
            serial_types[i] = 6U;
            field_sizes[i] = 8U;
            body_size += 8U;
          }
          break;
        }
        case SqlValueType::kReal:
          serial_types[i] = 7U;
          field_sizes[i] = 8U;
          body_size += 8U;
          break;
        case SqlValueType::kText: {
          const auto tv = src.text_value();
          if (!tv.has_value() || tv->bytes().size() > 57U) {
            return false;
          }
          const std::size_t len = tv->bytes().size();
          serial_types[i] = static_cast<std::uint8_t>(13U + (len * 2U));
          field_sizes[i] = static_cast<std::uint8_t>(len);
          byte_ptrs[i] = tv->bytes().data();
          body_size += len;
          break;
        }
        case SqlValueType::kBlob: {
          const auto bv = src.blob_value();
          if (!bv.has_value() || bv->size() > 57U) {
            return false;
          }
          const std::size_t len = bv->size();
          serial_types[i] = static_cast<std::uint8_t>(12U + (len * 2U));
          field_sizes[i] = static_cast<std::uint8_t>(len);
          byte_ptrs[i] = bv->data();
          body_size += len;
          break;
        }
      }
    }
    const std::size_t header_end = 1U + n;
    const std::size_t encoded_size = header_end + body_size;
    const std::size_t unaligned = kBulkHeaderSize + encoded_size;
    const std::size_t cell_size = (unaligned + kBulkAlignment - 1U) & ~(kBulkAlignment - 1U);
    if (cell_size > memory_threshold.value() || bulk_used > memory_threshold.value() - cell_size ||
        cell_size > bulk_memory.size().value() - bulk_used) {
      return false;
    }

    const std::uint64_t offset = bulk_used;
    const MutableByteView arena = bulk_memory.mutable_view();
    std::byte* const dst = arena.data() + bulk_used + kBulkHeaderSize;
    dst[0] = static_cast<std::byte>(header_end);
    for (std::size_t i = 0U; i < n; ++i) {
      dst[1U + i] = static_cast<std::byte>(serial_types[i]);
    }
    std::size_t pos = header_end;
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint8_t sz = field_sizes[i];
      if (sz == 0U) {
        continue;
      }
      const std::uint8_t st = serial_types[i];
      const SqlValue& src = values[i];
      if (st <= 6U) {
        const auto bits = std::bit_cast<std::uint64_t>(src.integer_value().value_or(0));
        for (std::size_t b = 0U; b < sz; ++b) {
          dst[pos + b] = static_cast<std::byte>((bits >> ((sz - 1U - b) * 8U)) & 0xFFU);
        }
      } else if (st == 7U) {
        const auto bits = std::bit_cast<std::uint64_t>(src.real_value().value_or(0.0));
        for (std::size_t b = 0U; b < 8U; ++b) {
          dst[pos + b] = static_cast<std::byte>((bits >> ((7U - b) * 8U)) & 0xFFU);
        }
      } else {
        std::memcpy(dst + pos, byte_ptrs[i], sz);
      }
      pos += sz;
    }

    const std::uint64_t key0 =
        ComputeSortablePrefix64(values[0], descriptor.key_columns[0], key0_is_binary);
    const bool exact0 = IsExactSortableKey(values[0]);
    const std::uint64_t exact_flag = exact0 ? 0x10U : 0U;
    std::uint64_t key1 = 0U;
    bool exact1 = false;
    if (descriptor.key_field_count >= 2U) {
      key1 = ComputeSortablePrefix64(values[1], descriptor.key_columns[1], key1_is_binary);
      exact1 = IsExactSortableKey(values[1]);
    }
    RecordBulkSortKey(key0, exact0, key1, exact1);
    StoreBulkField(arena, offset, BulkHeaderField::Next, kNoBulkOffset);
    StoreBulkField(arena, offset, BulkHeaderField::SizeAndHeaderOffset,
                   (static_cast<std::uint64_t>(encoded_size) << 8U) | exact_flag | 1U);
    StoreBulkField(arena, offset, BulkHeaderField::HeaderEndAndFieldCount,
                   (static_cast<std::uint64_t>(header_end) << 16U) | (n & 0xffffU));
    StoreBulkField(arena, offset, BulkHeaderField::Key0Prefix, key0);
    StoreBulkField(arena, offset, BulkHeaderField::Key1Prefix, key1);
    if (bulk_tail == kNoBulkOffset) {
      bulk_head = offset;
    } else {
      SetBulkNext(bulk_tail, offset);
    }
    bulk_tail = offset;
    bulk_used += cell_size;
    ++bulk_record_count;
    ++count;
    return true;
  }

  [[nodiscard]] Status InsertBulk(std::span<const SqlValue> values,
                                  record_codec_detail::ValidatedRecordLayout layout) {
    auto cell_size = BulkCellSize(layout.encoded_size);
    if (!cell_size.has_value()) {
      return std::unexpected(std::move(cell_size.error()));
    }
    if (*cell_size > memory_threshold.value()) {
      return std::unexpected(TooLarge("sorter bulk record exceeds the memory threshold"));
    }
    if (*cell_size > std::numeric_limits<std::size_t>::max() - bulk_used) {
      return std::unexpected(TooLarge("sorter bulk arena size overflows"));
    }
    const std::size_t required = bulk_used + *cell_size;
    auto capacity = EnsureBulkCapacity(required);
    if (!capacity.has_value()) {
      return capacity;
    }
    const std::uint64_t offset = bulk_used;
    const MutableByteView arena = bulk_memory.mutable_view();
    const MutableByteView destination =
        arena.subspan(bulk_used + kBulkHeaderSize, layout.encoded_size);
    record_codec_detail::EncodeMeasuredRecordInto(values, layout, destination,
                                                  descriptor.record_options);
    const std::uint64_t key0 =
        ComputeSortablePrefix64(values[0], descriptor.key_columns[0], key0_is_binary);
    const bool exact0 = IsExactSortableKey(values[0]);
    const std::uint64_t exact_flag = exact0 ? 0x10U : 0U;
    std::uint64_t key1 = 0U;
    bool exact1 = false;
    if (descriptor.key_field_count >= 2U) {
      key1 = ComputeSortablePrefix64(values[1], descriptor.key_columns[1], key1_is_binary);
      exact1 = IsExactSortableKey(values[1]);
    }
    RecordBulkSortKey(key0, exact0, key1, exact1);
    StoreBulkField(arena, offset, BulkHeaderField::Next, kNoBulkOffset);
    StoreBulkField(arena, offset, BulkHeaderField::SizeAndHeaderOffset,
                   (static_cast<std::uint64_t>(layout.encoded_size) << 8U) | exact_flag |
                       static_cast<std::uint64_t>(layout.header_offset & 0x0fU));
    StoreBulkField(arena, offset, BulkHeaderField::HeaderEndAndFieldCount,
                   (static_cast<std::uint64_t>(layout.header_end) << 16U) |
                       static_cast<std::uint64_t>(layout.field_count & 0xffffU));
    StoreBulkField(arena, offset, BulkHeaderField::Key0Prefix, key0);
    StoreBulkField(arena, offset, BulkHeaderField::Key1Prefix, key1);
    if (bulk_tail == kNoBulkOffset) {
      bulk_head = offset;
    } else {
      SetBulkNext(bulk_tail, offset);
    }
    bulk_tail = offset;
    bulk_used = required;
    ++bulk_record_count;
    ++count;
    return {};
  }

  void AppendMemoryEntry(std::unique_ptr<Entry> entry) noexcept {
    Entry* const inserted = entry.get();
    if (tail == nullptr) {
      head = std::move(entry);
    } else {
      tail->next = std::move(entry);
    }
    tail = inserted;
    ++count;
    entry_memory_bytes += inserted->memory_bytes;
  }

  [[nodiscard]] Result<void> CheckStorage() const {
    if (temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return std::unexpected(Misuse("statement temporary storage is failed"));
    }
    return {};
  }

  [[nodiscard]] bool HasActiveRun() const noexcept {
    return UsesBulkArena() ? bulk_head != kNoBulkOffset : head != nullptr;
  }

  void MarkFailed() noexcept {
    temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
  }

  [[nodiscard]] ByteCount reclaimable_bytes() const noexcept override {
    if (state != RecordSorterState::kWriting) {
      return ByteCount{0};
    }
    if (HasActiveRun()) {
      return ByteCount{entry_memory_bytes > sizeof(PmaRun) ? entry_memory_bytes - sizeof(PmaRun)
                                                           : 0U};
    }
    return ByteCount{run_count > 1U && run_memory_bytes > sizeof(PmaRun)
                         ? run_memory_bytes - sizeof(PmaRun)
                         : 0U};
  }

  [[nodiscard]] Status SpillForPressure() override {
    if (state != RecordSorterState::kWriting) {
      return std::unexpected(Misuse("temporary sorter cannot spill outside the writing state"));
    }
    if (HasActiveRun()) {
      return SpillCurrentRun();
    }
    if (run_count > 1U) {
      return BuildMergeLevels(1U);
    }
    return {};
  }

  [[nodiscard]] Status ReclaimForBulkAdmission(std::size_t pending_cell_size) {
    if (HasActiveRun()) {
      auto spilled_run = SpillCurrentRun();
      if (!spilled_run.has_value()) {
        return std::unexpected(std::move(spilled_run.error()));
      }
    }
    const bool exact_cell_fits =
        temporary_storage_detail::SorterStorageAccess::Retained(*statement_state) <=
            temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) &&
        pending_cell_size <=
            temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) -
                temporary_storage_detail::SorterStorageAccess::Retained(*statement_state);
    if (!exact_cell_fits && run_count > 1U) {
      return BuildMergeLevels(1U);
    }
    return {};
  }

  void ResetBulkSortMeta() noexcept {
    bulk_record_count = 0U;
    bulk_all_exact_key0 = true;
    bulk_all_exact_key1 = true;
    bulk_key1_nondecreasing = true;
    bulk_last_key1 = 0U;
    bulk_key0_or = 0U;
    bulk_key0_and = ~std::uint64_t{0U};
    bulk_key1_or = 0U;
    bulk_key1_and = ~std::uint64_t{0U};
  }

  void RecordBulkSortKey(std::uint64_t key0, bool exact0, std::uint64_t key1,
                         bool exact1) noexcept {
    if (!exact0) {
      bulk_all_exact_key0 = false;
    }
    bulk_key0_or |= key0;
    bulk_key0_and &= key0;
    if (descriptor.key_field_count == 2U) {
      if (!exact1) {
        bulk_all_exact_key1 = false;
      }
      if (bulk_record_count != 0U && key1 < bulk_last_key1) {
        bulk_key1_nondecreasing = false;
      }
      bulk_last_key1 = key1;
      bulk_key1_or |= key1;
      bulk_key1_and &= key1;
    } else if (descriptor.key_field_count > 2U) {
      bulk_all_exact_key1 = false;
    }
  }

  void DestroyListWithoutAccounting() noexcept {
    if (UsesBulkArena()) {
      bulk_memory = ByteBuffer{};
      bulk_used = 0;
      bulk_charged_bytes = 0;
      bulk_head = kNoBulkOffset;
      bulk_tail = kNoBulkOffset;
      bulk_current = kNoBulkOffset;
      ResetBulkSortMeta();
      entry_memory_bytes = 0;
      return;
    }
    while (head != nullptr) {
      Run next = std::move(head->next);
      head.reset();
      head = std::move(next);
    }
    tail = nullptr;
    current = nullptr;
    entry_memory_bytes = 0;
  }

  void ClearList() noexcept {
    const std::size_t released_bytes = entry_memory_bytes;
    DestroyListWithoutAccounting();
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  void ClearRuns() noexcept {
    while (runs != nullptr) {
      std::unique_ptr<PmaRun> next = std::move(runs->next);
      runs.reset();
      runs = std::move(next);
    }
    run_tail = nullptr;
    run_count = 0;
    const std::size_t released_bytes = run_memory_bytes;
    run_memory_bytes = 0;
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  void ClearAll() noexcept {
    merge.reset();
    ClearList();
    ClearRuns();
    count = 0;
    next_run_ordinal = 0;
    merge_levels = 0;
    spilled = false;
  }

  [[nodiscard]] Run MergeRuns(Run left, Run right) const noexcept {
    Run merged;
    Run* output = &merged;
    while (left != nullptr && right != nullptr) {
      const auto comparison =
          CompareRecordPrefixes(left->view, right->view, descriptor.key_columns);
      if (!comparison.has_value()) {
        std::terminate();
      }
      Run selected;
      if (*comparison != std::weak_ordering::greater) {
        selected = std::move(left);
        left = std::move(selected->next);
      } else {
        selected = std::move(right);
        right = std::move(selected->next);
      }
      selected->next.reset();
      *output = std::move(selected);
      output = &((*output)->next);
    }
    *output = left != nullptr ? std::move(left) : std::move(right);
    return merged;
  }

  [[nodiscard]] std::uint64_t MergeBulkRuns(std::uint64_t left, std::uint64_t right) noexcept {
    std::byte* const base = bulk_memory.mutable_view().data();
    const bool has_key1 = descriptor.key_field_count >= 2U;
    std::uint64_t merged = kNoBulkOffset;
    std::uint64_t tail_offset = kNoBulkOffset;
    while (left != kNoBulkOffset && right != kNoBulkOffset) {
      std::uint64_t lk0 = 0U;
      std::uint64_t rk0 = 0U;
      std::memcpy(&lk0, base + static_cast<std::size_t>(left) + 24U, sizeof(std::uint64_t));
      std::memcpy(&rk0, base + static_cast<std::size_t>(right) + 24U, sizeof(std::uint64_t));
      bool take_left = false;
      if (lk0 != rk0) {
        take_left = lk0 < rk0;
      } else {
        std::uint64_t lp0 = 0U;
        std::uint64_t rp0 = 0U;
        std::memcpy(&lp0, base + static_cast<std::size_t>(left) + 8U, sizeof(std::uint64_t));
        std::memcpy(&rp0, base + static_cast<std::size_t>(right) + 8U, sizeof(std::uint64_t));
        if ((lp0 & rp0 & 0x10U) != 0U) {
          if (!has_key1) {
            take_left = true;
          } else {
            std::uint64_t lk1 = 0U;
            std::uint64_t rk1 = 0U;
            std::memcpy(&lk1, base + static_cast<std::size_t>(left) + 32U, sizeof(std::uint64_t));
            std::memcpy(&rk1, base + static_cast<std::size_t>(right) + 32U, sizeof(std::uint64_t));
            if (lk1 != rk1) {
              take_left = lk1 < rk1;
            } else {
              const RecordView left_view = BulkView(left);
              const RecordView right_view = BulkView(right);
              const auto comparison =
                  CompareRecordPrefixes(left_view, right_view, descriptor.key_columns);
              if (!comparison.has_value()) {
                std::terminate();
              }
              take_left = (*comparison != std::weak_ordering::greater);
            }
          }
        } else {
          const RecordView left_view = BulkView(left);
          const RecordView right_view = BulkView(right);
          const auto comparison =
              CompareRecordPrefixes(left_view, right_view, descriptor.key_columns);
          if (!comparison.has_value()) {
            std::terminate();
          }
          take_left = (*comparison != std::weak_ordering::greater);
        }
      }
      std::uint64_t selected = kNoBulkOffset;
      if (take_left) {
        selected = left;
        std::memcpy(&left, base + static_cast<std::size_t>(left), sizeof(std::uint64_t));
      } else {
        selected = right;
        std::memcpy(&right, base + static_cast<std::size_t>(right), sizeof(std::uint64_t));
      }
      if (merged == kNoBulkOffset) {
        merged = selected;
      } else {
        std::memcpy(base + static_cast<std::size_t>(tail_offset), &selected, sizeof(std::uint64_t));
      }
      tail_offset = selected;
    }
    const std::uint64_t remainder = left != kNoBulkOffset ? left : right;
    if (merged == kNoBulkOffset) {
      return remainder;
    }
    std::memcpy(base + static_cast<std::size_t>(tail_offset), &remainder, sizeof(std::uint64_t));
    return merged;
  }

  void RadixPassBulk(BulkHeaderField key_field, unsigned shift) noexcept {
    const std::size_t key_field_offset =
        static_cast<std::size_t>(key_field) * sizeof(std::uint64_t);
    std::byte* const base = bulk_memory.mutable_view().data();
    std::array<std::uint64_t, 256> heads{};
    std::array<std::uint64_t, 256> tails{};
    heads.fill(kNoBulkOffset);
    tails.fill(kNoBulkOffset);
    std::uint64_t cur = bulk_head;
    while (cur != kNoBulkOffset) {
      std::uint64_t next = kNoBulkOffset;
      std::uint64_t key = 0U;
      std::memcpy(&next, base + static_cast<std::size_t>(cur), sizeof(std::uint64_t));
      std::memcpy(&key, base + static_cast<std::size_t>(cur) + key_field_offset,
                  sizeof(std::uint64_t));
      const auto bucket = static_cast<std::size_t>((key >> shift) & 0xffU);
      if (heads[bucket] == kNoBulkOffset) {
        heads[bucket] = cur;
      } else {
        std::memcpy(base + static_cast<std::size_t>(tails[bucket]), &cur, sizeof(std::uint64_t));
      }
      tails[bucket] = cur;
      cur = next;
    }
    std::uint64_t new_head = kNoBulkOffset;
    std::uint64_t new_tail = kNoBulkOffset;
    for (std::size_t bucket = 0U; bucket < 256U; ++bucket) {
      if (heads[bucket] == kNoBulkOffset) {
        continue;
      }
      if (new_head == kNoBulkOffset) {
        new_head = heads[bucket];
      } else {
        std::memcpy(base + static_cast<std::size_t>(new_tail), &heads[bucket],
                    sizeof(std::uint64_t));
      }
      new_tail = tails[bucket];
    }
    if (new_tail != kNoBulkOffset) {
      std::memcpy(base + static_cast<std::size_t>(new_tail), &kNoBulkOffset, sizeof(std::uint64_t));
    }
    bulk_head = new_head;
  }

  void SortBulk() noexcept {
    const bool radix_eligible = bulk_record_count >= 64U && bulk_all_exact_key0 &&
                                (descriptor.key_field_count == 1U ||
                                 (descriptor.key_field_count == 2U && bulk_all_exact_key1));
    if (radix_eligible) {
      if (descriptor.key_field_count == 2U && !bulk_key1_nondecreasing) {
        const std::uint64_t diff1 = bulk_key1_or ^ bulk_key1_and;
        for (unsigned shift = 0U; shift < 64U; shift += 8U) {
          if (((diff1 >> shift) & 0xffU) != 0U) {
            RadixPassBulk(BulkHeaderField::Key1Prefix, shift);
          }
        }
      }
      const std::uint64_t diff0 = bulk_key0_or ^ bulk_key0_and;
      for (unsigned shift = 0U; shift < 64U; shift += 8U) {
        if (((diff0 >> shift) & 0xffU) != 0U) {
          RadixPassBulk(BulkHeaderField::Key0Prefix, shift);
        }
      }
      bulk_tail = kNoBulkOffset;
      return;
    }
    std::array<std::uint64_t, kMergeRunCount> sort_runs{};
    sort_runs.fill(kNoBulkOffset);
    while (bulk_head != kNoBulkOffset) {
      std::uint64_t run = bulk_head;
      bulk_head = BulkNext(run);
      SetBulkNext(run, kNoBulkOffset);

      std::size_t level = 0;
      while (sort_runs[level] != kNoBulkOffset) {
        run = MergeBulkRuns(sort_runs[level], run);
        sort_runs[level] = kNoBulkOffset;
        ++level;
        if (level == sort_runs.size()) {
          std::terminate();
        }
      }
      sort_runs[level] = run;
    }

    std::uint64_t sorted = kNoBulkOffset;
    for (std::uint64_t& run : sort_runs) {
      if (run == kNoBulkOffset) {
        continue;
      }
      sorted = sorted == kNoBulkOffset ? run : MergeBulkRuns(run, sorted);
      run = kNoBulkOffset;
    }
    bulk_head = sorted;
    bulk_tail = kNoBulkOffset;
  }

  void Sort() noexcept {
    if (UsesBulkArena()) {
      SortBulk();
      return;
    }
    std::array<Run, kMergeRunCount> sort_runs;
    while (head != nullptr) {
      Run run = std::move(head);
      head = std::move(run->next);
      run->next.reset();

      std::size_t level = 0;
      while (sort_runs[level] != nullptr) {
        run = MergeRuns(std::move(sort_runs[level]), std::move(run));
        ++level;
        if (level == sort_runs.size()) {
          std::terminate();
        }
      }
      sort_runs[level] = std::move(run);
    }

    Run sorted;
    for (Run& run : sort_runs) {
      if (run == nullptr) {
        continue;
      }
      sorted = sorted == nullptr ? std::move(run) : MergeRuns(std::move(run), std::move(sorted));
    }
    head = std::move(sorted);
    tail = nullptr;
  }

  [[nodiscard]] static Result<std::uint64_t> RecordStorageSize(ByteView record) {
    if (record.size() > std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(TooLarge("PMA record size is not representable"));
    }
    std::array<std::byte, 9> header{};
    auto encoded = EncodeSqliteVarint(static_cast<std::uint64_t>(record.size()), header);
    if (!encoded.has_value()) {
      std::terminate();
    }
    const std::uint64_t header_size = encoded->value();
    const auto record_size = static_cast<std::uint64_t>(record.size());
    if (record_size > std::numeric_limits<std::uint64_t>::max() - header_size) {
      return std::unexpected(TooLarge("PMA record size overflows"));
    }
    return header_size + record_size;
  }

  [[nodiscard]] Result<std::uint64_t> CurrentRunStorageSize() const {
    std::uint64_t total = 0;
    if (UsesBulkArena()) {
      for (std::uint64_t offset = bulk_head; offset != kNoBulkOffset; offset = BulkNext(offset)) {
        auto size = RecordStorageSize(BulkRecord(offset));
        if (!size.has_value()) {
          return std::unexpected(std::move(size.error()));
        }
        if (*size > std::numeric_limits<std::uint64_t>::max() - total) {
          return std::unexpected(TooLarge("PMA run size overflows"));
        }
        total += *size;
      }
      return total;
    }
    for (const Entry* entry = head.get(); entry != nullptr; entry = entry->next.get()) {
      auto size = RecordStorageSize(entry->encoded());
      if (!size.has_value()) {
        return std::unexpected(std::move(size.error()));
      }
      if (*size > std::numeric_limits<std::uint64_t>::max() - total) {
        return std::unexpected(TooLarge("PMA run size overflows"));
      }
      total += *size;
    }
    return total;
  }

  void AppendRun(std::unique_ptr<PmaRun> run) noexcept {
    PmaRun* inserted = run.get();
    if (run_tail == nullptr) {
      runs = std::move(run);
    } else {
      run_tail->next = std::move(run);
    }
    run_tail = inserted;
    ++run_count;
  }

  [[nodiscard]] Result<void> SpillCurrentRun() {
    if (!HasActiveRun()) {
      return std::unexpected(Misuse("cannot spill an empty sorter run"));
    }
    if (next_run_ordinal == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(TooLarge("temporary sorter run ordinal is exhausted"));
    }
    auto size = CurrentRunStorageSize();
    if (!size.has_value()) {
      return std::unexpected(std::move(size.error()));
    }
    auto prepared = PreparePmaRun(ByteCount{entry_memory_bytes}, next_run_ordinal);
    if (!prepared.has_value() && prepared.error().code() == ErrorCode::kTooLarge &&
        run_count > 1U) {
      auto merged = BuildMergeLevels(1U);
      if (!merged.has_value()) {
        return std::unexpected(std::move(merged.error()));
      }
      prepared = PreparePmaRun(ByteCount{entry_memory_bytes}, next_run_ordinal);
    }
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }

    Sort();
    auto extent = temporary_storage_detail::SorterStorageAccess::AllocateSorterExtent(
        *statement_state, *size, sorter_ordinal, next_run_ordinal);
    if (!extent.has_value()) {
      return std::unexpected(std::move(extent.error()));
    }
    prepared->run->extent = std::move(*extent);
    auto writer = PmaWriter::Create(
        prepared->run->extent, Account(),
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state));
    if (!writer.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(writer.error()));
    }
    if (UsesBulkArena()) {
      for (std::uint64_t offset = bulk_head; offset != kNoBulkOffset; offset = BulkNext(offset)) {
        auto written = writer->WriteRecord(BulkRecord(offset));
        if (!written.has_value()) {
          MarkFailed();
          return std::unexpected(std::move(written.error()));
        }
      }
    } else {
      for (const Entry* entry = head.get(); entry != nullptr; entry = entry->next.get()) {
        auto written = writer->WriteRecord(entry->encoded());
        if (!written.has_value()) {
          MarkFailed();
          return std::unexpected(std::move(written.error()));
        }
      }
    }
    auto finished = writer->Finish();
    if (!finished.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(finished.error()));
    }
    if (prepared->reserved_bytes > std::numeric_limits<std::size_t>::max() - entry_memory_bytes) {
      std::terminate();
    }
    const std::size_t retained_owner_bytes = entry_memory_bytes + prepared->reserved_bytes;
    if (retained_owner_bytes < sizeof(PmaRun)) {
      std::terminate();
    }
    std::unique_ptr<PmaRun> run = prepared->Commit();
    const std::size_t released_bytes = retained_owner_bytes - sizeof(PmaRun);
    AppendRun(std::move(run));
    ++next_run_ordinal;
    DestroyListWithoutAccounting();
    run_memory_bytes += sizeof(PmaRun);
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
    spilled = true;
    return {};
  }

  [[nodiscard]] Result<void> SpillDirect(ByteView record) {
    if (next_run_ordinal == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(TooLarge("temporary sorter run ordinal is exhausted"));
    }
    auto prepared = PreparePmaRun(ByteCount{0}, next_run_ordinal);
    if (!prepared.has_value() && prepared.error().code() == ErrorCode::kTooLarge &&
        run_count > 1U) {
      auto merged = BuildMergeLevels(1U);
      if (!merged.has_value()) {
        return std::unexpected(std::move(merged.error()));
      }
      prepared = PreparePmaRun(ByteCount{0}, next_run_ordinal);
    }
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }

    auto size = RecordStorageSize(record);
    if (!size.has_value()) {
      return std::unexpected(std::move(size.error()));
    }
    auto extent = temporary_storage_detail::SorterStorageAccess::AllocateSorterExtent(
        *statement_state, *size, sorter_ordinal, next_run_ordinal);
    if (!extent.has_value()) {
      return std::unexpected(std::move(extent.error()));
    }
    prepared->run->extent = std::move(*extent);
    auto writer = PmaWriter::Create(
        prepared->run->extent, Account(),
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state));
    if (!writer.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(writer.error()));
    }
    auto written = writer->WriteRecord(record);
    if (!written.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(written.error()));
    }
    auto finished = writer->Finish();
    if (!finished.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(finished.error()));
    }
    std::unique_ptr<PmaRun> run = prepared->Commit();
    AppendRun(std::move(run));
    run_memory_bytes += sizeof(PmaRun);
    ++next_run_ordinal;
    ++count;
    spilled = true;
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<PmaRun>> MergeGroup(std::span<PmaRun* const> group) {
    std::uint64_t size = 0;
    for (const PmaRun* run : group) {
      if (run->extent.size() > std::numeric_limits<std::uint64_t>::max() - size) {
        return std::unexpected(TooLarge("merged PMA extent size overflows"));
      }
      size += run->extent.size();
    }
    auto prepared = PreparePmaRun(ByteCount{sizeof(PmaRun)}, group.front()->ordinal);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    auto output = temporary_storage_detail::SorterStorageAccess::AllocateSorterExtent(
        *statement_state, size, sorter_ordinal, group.front()->ordinal);
    if (!output.has_value()) {
      return std::unexpected(std::move(output.error()));
    }
    prepared->run->extent = std::move(*output);
    auto writer = PmaWriter::Create(
        prepared->run->extent, Account(),
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state));
    if (!writer.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(writer.error()));
    }
    auto cursor = MergeCursor::Create(
        group.front()->extent.file(), group, descriptor, Account(),
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state),
        PmaMemoryUse::Spill);
    if (!cursor.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(cursor.error()));
    }
    while (!(*cursor)->empty()) {
      auto written = writer->WriteRecord((*cursor)->current().encoded());
      if (!written.has_value()) {
        MarkFailed();
        return std::unexpected(std::move(written.error()));
      }
      auto advanced = (*cursor)->Next();
      if (!advanced.has_value()) {
        MarkFailed();
        return std::unexpected(std::move(advanced.error()));
      }
    }
    auto finished = writer->Finish();
    if (!finished.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(finished.error()));
    }
    return prepared->Commit();
  }

  [[nodiscard]] Result<void> BuildMergeLevels(std::size_t target_run_count = kMergeFanIn) {
    if (target_run_count == 0U || target_run_count > kMergeFanIn) {
      return std::unexpected(Misuse("temporary sorter merge target is invalid"));
    }
    while (run_count > target_run_count) {
      const std::size_t old_count = run_count;
      std::unique_ptr<PmaRun> input = std::move(runs);
      run_tail = nullptr;
      std::unique_ptr<PmaRun> output;
      PmaRun* output_tail = nullptr;
      std::size_t output_count = 0;

      while (input != nullptr) {
        std::array<PmaRun*, kMergeFanIn> group{};
        std::size_t group_count = 0;
        PmaRun* scan = input.get();
        while (scan != nullptr && group_count < kMergeFanIn) {
          group[group_count++] = scan;
          scan = scan->next.get();
        }
        auto merged = MergeGroup(std::span<PmaRun* const>{group}.first(group_count));
        if (!merged.has_value()) {
          return std::unexpected(std::move(merged.error()));
        }

        const std::unique_ptr<PmaRun> consumed = std::move(input);
        PmaRun* consumed_tail = consumed.get();
        for (std::size_t index = 1; index < group_count; ++index) {
          consumed_tail = consumed_tail->next.get();
        }
        input = std::move(consumed_tail->next);
        consumed_tail->next.reset();

        PmaRun* inserted = merged->get();
        if (output_tail == nullptr) {
          output = std::move(*merged);
        } else {
          output_tail->next = std::move(*merged);
        }
        output_tail = inserted;
        ++output_count;
      }

      runs = std::move(output);
      run_tail = output_tail;
      run_count = output_count;
      const std::size_t released_nodes = old_count - output_count;
      const std::size_t released_bytes = released_nodes * sizeof(PmaRun);
      if (released_bytes > run_memory_bytes) {
        std::terminate();
      }
      run_memory_bytes -= released_bytes;
      if (released_bytes != 0U) {
        const auto released = Account().Release(ByteCount{released_bytes});
        if (!released.has_value()) {
          std::terminate();
        }
      }
      ++merge_levels;
    }
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<MergeCursor>> CreateFinalMerge() {
    std::array<PmaRun*, kMergeFanIn> group{};
    std::size_t index = 0;
    for (PmaRun* run = runs.get(); run != nullptr; run = run->next.get()) {
      if (index == group.size()) {
        return std::unexpected(Internal("final PMA merge exceeds its fan-in"));
      }
      group[index++] = run;
    }
    if (index == 0U) {
      return std::unexpected(Internal("final PMA merge has no runs"));
    }
    return MergeCursor::Create(
        runs->extent.file(), std::span<PmaRun* const>{group}.first(index), descriptor, Account(),
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state),
        PmaMemoryUse::Drain);
  }

  RecordSorterDescriptor descriptor;
  temporary_storage_detail::StatementState* statement_state;
  ByteCount memory_threshold;
  std::uint64_t sorter_ordinal;
  std::optional<TemporaryMemoryAccount> memory_account;
  Run head;
  Entry* tail = nullptr;
  Entry* current = nullptr;
  ByteBuffer bulk_memory;
  std::size_t bulk_used = 0;
  std::size_t bulk_charged_bytes = 0;
  std::uint64_t bulk_head = kNoBulkOffset;
  std::uint64_t bulk_tail = kNoBulkOffset;
  std::uint64_t bulk_current = kNoBulkOffset;
  std::size_t bulk_record_count = 0U;
  std::uint64_t bulk_last_key1 = 0U;
  std::uint64_t bulk_key0_or = 0U;
  std::uint64_t bulk_key0_and = ~std::uint64_t{0U};
  std::uint64_t bulk_key1_or = 0U;
  std::uint64_t bulk_key1_and = ~std::uint64_t{0U};
  std::size_t count = 0;
  std::size_t entry_memory_bytes = 0;
  std::unique_ptr<PmaRun> runs;
  PmaRun* run_tail = nullptr;
  std::size_t run_count = 0;
  std::size_t run_memory_bytes = 0;
  std::uint64_t next_run_ordinal = 0;
  std::size_t merge_levels = 0;
  std::unique_ptr<MergeCursor> merge;
  bool key0_is_binary = false;
  bool key1_is_binary = false;
  bool bulk_all_exact_key0 = true;
  bool bulk_all_exact_key1 = true;
  bool bulk_key1_nondecreasing = true;
  bool spilled = false;
  RecordSorterState state = RecordSorterState::kWriting;
};

std::string_view RecordSorterStateName(RecordSorterState state) noexcept {
  switch (state) {
    case RecordSorterState::kWriting:
      return "writing";
    case RecordSorterState::kPositioned:
      return "positioned";
    case RecordSorterState::kExhausted:
      return "exhausted";
    case RecordSorterState::kClosed:
      return "closed";
  }
  return "unknown";
}

RecordSorter::RecordSorter(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

RecordSorter::RecordSorter(RecordSorter&&) noexcept = default;

RecordSorter& RecordSorter::operator=(RecordSorter&&) noexcept = default;

RecordSorter::~RecordSorter() = default;

Result<RecordSorter> RecordSorter::Create(const RecordSorterDescriptor& descriptor,
                                          StatementTemporaryStorage& storage) {
  auto validated = ValidateRecordSorterDescriptor(descriptor);
  if (!validated.has_value()) {
    return std::unexpected(std::move(validated.error()));
  }
  try {
    temporary_storage_detail::StatementState& state =
        temporary_storage_detail::StatementStorageAccess::State(storage);
    auto ordinal = temporary_storage_detail::SorterStorageAccess::AllocateSorterOrdinal(state);
    if (!ordinal.has_value()) {
      return std::unexpected(std::move(ordinal.error()));
    }
    auto impl = std::make_unique<Impl>(descriptor, state, storage.memory_budget(), *ordinal);
    Result<TemporaryMemoryAccount> account = storage.file_spill_enabled()
                                                 ? storage.RegisterMemoryOwner(*impl)
                                                 : storage.RegisterMemoryOwner();
    if (!account.has_value()) {
      return std::unexpected(std::move(account.error()));
    }
    impl->memory_account.emplace(std::move(*account));
    return RecordSorter{std::move(impl)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool RecordSorter::valid() const noexcept { return impl_ != nullptr; }

RecordSorterState RecordSorter::state() const noexcept {
  return impl_ == nullptr ? RecordSorterState::kClosed : impl_->state;
}

std::size_t RecordSorter::record_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->count;
}

ByteCount RecordSorter::memory_usage() const noexcept {
  return impl_ == nullptr ? ByteCount{0} : impl_->Account().retained_bytes();
}

bool RecordSorter::has_spilled() const noexcept { return impl_ != nullptr && impl_->spilled; }

std::size_t RecordSorter::spilled_run_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->run_count;
}

std::size_t RecordSorter::merge_level_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->merge_levels;
}

Status RecordSorter::Insert(std::span<const SqlValue> values) {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kWriting) {
    return std::unexpected(Misuse("records can only be inserted while the sorter is writing"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (values.size() != impl_->descriptor.field_count) {
    return std::unexpected(Misuse("sorter record field count does not match the descriptor"));
  }
  if (impl_->count == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(TooLarge("sorter record count is exhausted"));
  }
  if (impl_->TryInsertSmallBulk(values)) {
    return {};
  }
  auto layout = record_codec_detail::MeasureRecordLayout(values, impl_->descriptor.record_options);
  if (!layout.has_value()) {
    return std::unexpected(std::move(layout.error()));
  }

  auto cell_size = Impl::BulkCellSize(layout->encoded_size);
  if (!cell_size.has_value()) {
    return std::unexpected(std::move(cell_size.error()));
  }
  const bool file_spill = impl_->FileSpillEnabled();
  if (*cell_size > impl_->memory_threshold.value()) {
    if (!file_spill) {
      return std::unexpected(TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    if (impl_->HasActiveRun()) {
      auto current_spill = impl_->SpillCurrentRun();
      if (!current_spill.has_value()) {
        Error error = std::move(current_spill.error());
        Close();
        return std::unexpected(std::move(error));
      }
    }
    auto encoded = EncodeRecord(values, impl_->descriptor.record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto spilled = impl_->SpillDirect(encoded->view());
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (impl_->bulk_used > impl_->memory_threshold.value() - *cell_size) {
    if (!file_spill) {
      return std::unexpected(TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    auto current_spill = impl_->SpillCurrentRun();
    if (!current_spill.has_value()) {
      Error error = std::move(current_spill.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  auto inserted = impl_->InsertBulk(values, *layout);
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::kTooLarge && file_spill) {
    auto reclaimed = impl_->ReclaimForBulkAdmission(*cell_size);
    if (!reclaimed.has_value()) {
      Error error = std::move(reclaimed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    inserted = impl_->InsertBulk(values, *layout);
  }
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::kTooLarge && file_spill) {
    auto encoded = EncodeRecord(values, impl_->descriptor.record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto spilled = impl_->SpillDirect(encoded->view());
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (!inserted.has_value()) {
    Error error = std::move(inserted.error());
    if ((!file_spill && error.code() == ErrorCode::kOutOfMemory) ||
        temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
      Close();
    }
    return std::unexpected(std::move(error));
  }
  return {};
}

Status RecordSorter::Insert(ByteBuffer record) { return InsertEncoded(record.view()); }

Status RecordSorter::InsertEncoded(ByteView record) {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kWriting) {
    return std::unexpected(Misuse("records can only be inserted while the sorter is writing"));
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
    return std::unexpected(Misuse("sorter record field count does not match the descriptor"));
  }
  if (impl_->count == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(TooLarge("sorter record count is exhausted"));
  }
  const std::size_t record_bytes = record.size();
  const bool file_spill = impl_->FileSpillEnabled();

  auto cell_size = Impl::BulkCellSize(record_bytes);
  if (!cell_size.has_value()) {
    return std::unexpected(std::move(cell_size.error()));
  }
  if (*cell_size > impl_->memory_threshold.value()) {
    if (!file_spill) {
      return std::unexpected(TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    if (impl_->HasActiveRun()) {
      auto current_spill = impl_->SpillCurrentRun();
      if (!current_spill.has_value()) {
        Error error = std::move(current_spill.error());
        Close();
        return std::unexpected(std::move(error));
      }
    }
    auto spilled = impl_->SpillDirect(record);
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (impl_->bulk_used > impl_->memory_threshold.value() - *cell_size) {
    if (!file_spill) {
      return std::unexpected(TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    auto current_spill = impl_->SpillCurrentRun();
    if (!current_spill.has_value()) {
      Error error = std::move(current_spill.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  const auto captured_layout = record_codec_detail::ValidatedRecordAccess::Capture(*view);
  auto inserted = impl_->PublishBulkRecord(record, captured_layout, *view);
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::kTooLarge && file_spill) {
    auto reclaimed = impl_->ReclaimForBulkAdmission(*cell_size);
    if (!reclaimed.has_value()) {
      Error error = std::move(reclaimed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    inserted = impl_->PublishBulkRecord(record, captured_layout, *view);
  }
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::kTooLarge && file_spill) {
    auto spilled = impl_->SpillDirect(record);
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (!inserted.has_value()) {
    Error error = std::move(inserted.error());
    if ((!file_spill && error.code() == ErrorCode::kOutOfMemory) ||
        temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
      Close();
    }
    return std::unexpected(std::move(error));
  }
  return {};
}

Status RecordSorter::Rewind() {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kWriting) {
    return std::unexpected(Misuse("sorter rewind requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->runs == nullptr) {
    impl_->Sort();
    if (impl_->UsesBulkArena()) {
      impl_->bulk_current = impl_->bulk_head;
      impl_->state = impl_->bulk_current == Impl::kNoBulkOffset ? RecordSorterState::kExhausted
                                                                : RecordSorterState::kPositioned;
    } else {
      impl_->current = impl_->head.get();
      impl_->state = impl_->current == nullptr ? RecordSorterState::kExhausted
                                               : RecordSorterState::kPositioned;
    }
    return {};
  }

  if (impl_->HasActiveRun()) {
    auto spilled = impl_->SpillCurrentRun();
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  auto levels = impl_->BuildMergeLevels();
  if (!levels.has_value()) {
    Error error = std::move(levels.error());
    Close();
    return std::unexpected(std::move(error));
  }
  // Final merge buffers may trigger statement pressure. The published runs
  // must not be rewritten while their pointers seed the merge cursor.
  impl_->state = RecordSorterState::kPositioned;
  auto merge = impl_->CreateFinalMerge();
  if (!merge.has_value()) {
    Error error = std::move(merge.error());
    if (error.code() != ErrorCode::kOutOfMemory && error.code() != ErrorCode::kTooLarge &&
        error.code() != ErrorCode::kMisuse) {
      impl_->MarkFailed();
    }
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->merge = std::move(*merge);
  if (impl_->merge->empty()) {
    impl_->merge.reset();
    impl_->ClearRuns();
    impl_->state = RecordSorterState::kExhausted;
  } else {
    impl_->state = RecordSorterState::kPositioned;
  }
  return {};
}

Result<RecordView> RecordSorter::current_record() const {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kPositioned) {
    return std::unexpected(Misuse("sorter has no current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  if (impl_->merge != nullptr) {
    return impl_->merge->current();
  }
  if (impl_->UsesBulkArena()) {
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      return std::unexpected(Misuse("sorter has no current record"));
    }
    return impl_->BulkView(impl_->bulk_current);
  }
  if (impl_->current == nullptr) {
    return std::unexpected(Misuse("sorter has no current record"));
  }
  return impl_->current->view;
}

bool RecordSorter::TryBorrowCurrentBytes(ByteView& out) const noexcept {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kPositioned ||
      impl_->merge != nullptr ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
    return false;
  }
  if (impl_->UsesBulkArena()) {
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      return false;
    }
    out = impl_->BulkRecord(impl_->bulk_current);
    return true;
  }
  if (impl_->current == nullptr) {
    return false;
  }
  out = impl_->current->encoded();
  return true;
}

bool RecordSorter::TryNextInMemory(bool& advanced_out) noexcept {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kPositioned ||
      impl_->merge != nullptr) {
    return false;
  }
  if (impl_->current == nullptr) {
    if (!impl_->UsesBulkArena() || impl_->bulk_current == Impl::kNoBulkOffset) {
      return false;
    }
    impl_->bulk_current = impl_->BulkNext(impl_->bulk_current);
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      impl_->state = RecordSorterState::kExhausted;
      advanced_out = false;
      return true;
    }
    advanced_out = true;
    return true;
  }
  impl_->current = impl_->current->next.get();
  if (impl_->current == nullptr) {
    impl_->state = RecordSorterState::kExhausted;
    advanced_out = false;
    return true;
  }
  advanced_out = true;
  return true;
}

Result<bool> RecordSorter::Next() {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kPositioned) {
    return std::unexpected(Misuse("sorter next requires a current record"));
  }
  if (impl_->merge != nullptr) {
    auto advanced = impl_->merge->Next();
    if (!advanced.has_value()) {
      Error error = std::move(advanced.error());
      if (error.code() != ErrorCode::kOutOfMemory && error.code() != ErrorCode::kTooLarge &&
          error.code() != ErrorCode::kMisuse) {
        impl_->MarkFailed();
      }
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*advanced) {
      impl_->merge.reset();
      impl_->ClearRuns();
      impl_->state = RecordSorterState::kExhausted;
    }
    return *advanced;
  }
  if (impl_->current == nullptr) {
    if (!impl_->UsesBulkArena() || impl_->bulk_current == Impl::kNoBulkOffset) {
      return std::unexpected(Misuse("sorter next requires a current record"));
    }
    impl_->bulk_current = impl_->BulkNext(impl_->bulk_current);
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      impl_->state = RecordSorterState::kExhausted;
      return false;
    }
    return true;
  }
  impl_->current = impl_->current->next.get();
  if (impl_->current == nullptr) {
    impl_->state = RecordSorterState::kExhausted;
    return false;
  }
  return true;
}

Result<std::weak_ordering> RecordSorter::CompareCurrent(const RecordView& record) const {
  if (impl_ == nullptr || impl_->state != RecordSorterState::kPositioned) {
    return std::unexpected(Misuse("sorter comparison requires a current record"));
  }
  auto current = current_record();
  if (!current.has_value()) {
    return std::unexpected(std::move(current.error()));
  }
  return CompareRecordPrefixes(*current, record, impl_->descriptor.key_columns);
}

Status RecordSorter::Reset() {
  if (impl_ == nullptr) {
    return std::unexpected(Misuse("cannot reset a closed sorter"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearAll();
  impl_->state = RecordSorterState::kWriting;
  return {};
}

void RecordSorter::Close() noexcept { impl_.reset(); }

Result<RecordSorter> StatementTemporaryStorage::CreateRecordSorter(
    const RecordSorterDescriptor& descriptor) {
  if (!valid()) {
    return std::unexpected(Misuse("statement temporary storage is invalid"));
  }
  return RecordSorter::Create(descriptor, *this);
}

}  // namespace modern_sqlite
