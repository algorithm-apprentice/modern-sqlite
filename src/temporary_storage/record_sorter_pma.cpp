#include "record_sorter_pma.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "record_sorter_prefix.hpp"

namespace modern_sqlite::temporary_storage_detail {

DetachedPmaRun& DetachedPmaRun::operator=(DetachedPmaRun&& other) noexcept {
  if (this != &other) {
    Release();
    account = std::exchange(other.account, nullptr);
    run = std::move(other.run);
    reserved_bytes = std::exchange(other.reserved_bytes, 0U);
  }
  return *this;
}

void DetachedPmaRun::Release() noexcept {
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

std::unique_ptr<PmaRun> DetachedPmaRun::Commit() noexcept {
  account = nullptr;
  reserved_bytes = 0;
  return std::move(run);
}

Status ReservePmaBytes(TemporaryMemoryAccount& account, ByteCount amount, PmaMemoryUse use) {
  if (use == PmaMemoryUse::Spill) {
    return account.ReserveWorkingSet(amount);
  }
  auto reserved = account.Reserve(amount);
  if (reserved.has_value() || reserved.error().code() != ErrorCode::TooLarge) {
    return reserved;
  }
  return account.ReserveWorkingSet(amount);
}

void ReleasePmaBytes(TemporaryMemoryAccount& account, std::size_t amount) noexcept {
  const auto released = account.Release(ByteCount{amount});
  if (!released.has_value()) {
    std::terminate();
  }
}

Result<ByteBuffer> AllocatePmaBuffer(TemporaryMemoryAccount& account, ByteCount size,
                                     PmaMemoryUse use) {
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

Result<std::uint64_t> PmaRecordStorageSize(ByteView record) {
  if (record.size() > std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(Error::TooLarge("PMA record size is not representable"));
  }
  std::array<std::byte, 9> header{};
  auto encoded = EncodeSqliteVarint(static_cast<std::uint64_t>(record.size()), header);
  if (!encoded.has_value()) {
    std::terminate();
  }
  const std::uint64_t header_size = encoded->value();
  const auto record_size = static_cast<std::uint64_t>(record.size());
  if (record_size > std::numeric_limits<std::uint64_t>::max() - header_size) {
    return std::unexpected(Error::TooLarge("PMA record size overflows"));
  }
  return header_size + record_size;
}

Result<PmaWriter> PmaWriter::Create(const SorterExtentLease& extent,
                                    TemporaryMemoryAccount& account, ByteCount page_size) {
  auto buffer = AllocatePmaBuffer(account, page_size, PmaMemoryUse::Spill);
  if (!buffer.has_value()) {
    return std::unexpected(std::move(buffer.error()));
  }
  return PmaWriter{extent, account, std::move(*buffer)};
}

Status PmaWriter::WriteRecord(ByteView record) {
  auto storage_size = PmaRecordStorageSize(record);
  if (!storage_size.has_value()) {
    return std::unexpected(std::move(storage_size.error()));
  }
  if (offset_ > limit_ || *storage_size > limit_ - offset_) {
    return std::unexpected(Error::Internal("PMA record exceeds its allocated extent"));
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

Status PmaWriter::Finish() {
  if (offset_ != limit_) {
    return std::unexpected(Error::Internal("PMA run did not fill its allocated extent"));
  }
  auto flushed = Flush();
  if (!flushed.has_value()) {
    return std::unexpected(std::move(flushed.error()));
  }
  ReleaseBuffer();
  return {};
}

Status PmaWriter::Append(ByteView source) {
  if (buffer_.empty()) {
    return std::unexpected(Error::Misuse("PMA writer has already finished"));
  }
  if (offset_ > limit_ || source.size() > limit_ - offset_) {
    return std::unexpected(Error::Internal("PMA output crosses its allocated extent"));
  }
  while (!source.empty()) {
    const std::size_t amount = std::min(source.size(), buffer_.size().value() - buffer_end_);
    std::memcpy(buffer_.mutable_view().data() + buffer_end_, source.data(), amount);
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

Status PmaWriter::Flush() {
  if (buffer_begin_ == buffer_end_) {
    return {};
  }
  const std::size_t amount = buffer_end_ - buffer_begin_;
  auto written =
      file_->WriteAt(buffer_.view().subspan(buffer_begin_, amount), FileOffset{offset_ - amount});
  if (!written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::SorterSpillWrites);
  buffer_begin_ = 0;
  buffer_end_ = 0;
  return {};
}

void PmaWriter::ReleaseBuffer() noexcept {
  const std::size_t bytes = buffer_.capacity().value();
  buffer_ = ByteBuffer{};
  if (account_ != nullptr && bytes != 0U) {
    ReleasePmaBytes(*account_, bytes);
  }
}

PmaMergeCursor::~PmaMergeCursor() {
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

Result<std::unique_ptr<PmaMergeCursor>> PmaMergeCursor::Create(
    File& file, std::span<PmaRun* const> runs, const RecordSorterDescriptor& descriptor,
    TemporaryMemoryAccount& account, ByteCount page_size, PmaMemoryUse use) {
  if (runs.empty() || runs.size() > kPmaMergeFanIn) {
    return std::unexpected(Error::Misuse("PMA merge fan-in is invalid"));
  }
  if (runs.size() > std::numeric_limits<std::size_t>::max() / sizeof(std::optional<PmaReader>) ||
      runs.size() > std::numeric_limits<std::size_t>::max() / sizeof(std::size_t)) {
    return std::unexpected(Error::TooLarge("PMA merge allocation size overflows"));
  }
  const std::size_t reader_bytes = runs.size() * sizeof(std::optional<PmaReader>);
  const std::size_t heap_bytes = runs.size() * sizeof(std::size_t);
  if (reader_bytes > std::numeric_limits<std::size_t>::max() - sizeof(PmaMergeCursor) ||
      heap_bytes >
          std::numeric_limits<std::size_t>::max() - sizeof(PmaMergeCursor) - reader_bytes) {
    return std::unexpected(Error::TooLarge("PMA merge memory accounting overflows"));
  }
  const std::size_t base_bytes = sizeof(PmaMergeCursor) + reader_bytes + heap_bytes;
  auto reserved = ReservePmaBytes(account, ByteCount{base_bytes}, use);
  if (!reserved.has_value()) {
    return std::unexpected(std::move(reserved.error()));
  }
  std::unique_ptr<PmaMergeCursor> cursor;
  try {
    // Exact-size arrays avoid charging the unused portion of the 16-way fan-in.
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    auto readers = std::make_unique<std::optional<PmaReader>[]>(runs.size());
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    auto heap = std::make_unique<std::size_t[]>(runs.size());
    cursor = std::make_unique<PmaMergeCursor>(descriptor, account, use, std::move(readers),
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

const RecordView& PmaMergeCursor::current() const noexcept {
  if (empty()) {
    std::terminate();
  }
  const std::optional<PmaReader>& reader = readers[heap[0]];
  if (!reader.has_value() || !reader->view.has_value()) {
    std::terminate();
  }
  return *reader->view;  // NOLINT(bugprone-unchecked-optional-access)
}

ByteView PmaMergeCursor::current_bytes() const noexcept {
  if (empty()) {
    std::terminate();
  }
  const std::optional<PmaReader>& reader = readers[heap[0]];
  if (!reader.has_value() || !reader->view.has_value()) {
    std::terminate();
  }
  return reader->current_bytes;
}

Result<bool> PmaMergeCursor::Next() {
  if (empty()) {
    return std::unexpected(Error::Misuse("PMA merge cursor is exhausted"));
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

PmaReader& PmaMergeCursor::Reader(std::size_t index) noexcept {
  if (index >= reader_count || !readers[index].has_value()) {
    std::terminate();
  }
  return *readers[index];  // NOLINT(bugprone-unchecked-optional-access)
}

const PmaReader& PmaMergeCursor::Reader(std::size_t index) const noexcept {
  if (index >= reader_count || !readers[index].has_value()) {
    std::terminate();
  }
  return *readers[index];  // NOLINT(bugprone-unchecked-optional-access)
}

Result<void> PmaMergeCursor::AdvanceReader(std::size_t index) {
  PmaReader& reader = Reader(index);
  reader.view.reset();
  reader.current_bytes = {};
  if (!reader.record.empty()) {
    ReleaseBuffer(reader.record);
  }
  if (reader.offset == reader.end) {
    ReleaseBuffer(reader.buffer);
    reader.exhausted = true;
    return {};
  }
  if (reader.offset < reader.begin || reader.offset > reader.end) {
    return std::unexpected(Error::Corruption("PMA reader advanced beyond its extent"));
  }

  bool borrowed_from_page = false;
  if (reader.buffer_position < reader.buffer_limit) {
    const std::size_t avail = reader.buffer_limit - reader.buffer_position;
    const std::uint64_t extent_avail = reader.end - reader.offset;
    const ByteView buf = reader.buffer.view();
    const auto b0 = std::to_integer<std::uint8_t>(buf[reader.buffer_position]);
    if ((b0 & 0x80U) == 0U) {
      const std::size_t rec_size = b0;
      const std::size_t total = 1U + rec_size;
      if (total <= avail && static_cast<std::uint64_t>(total) <= extent_avail) {
        reader.current_bytes = buf.subspan(reader.buffer_position + 1U, rec_size);
        reader.buffer_position += total;
        reader.offset += total;
        borrowed_from_page = true;
      }
    } else if (avail >= 2U) {
      const auto b1 = std::to_integer<std::uint8_t>(buf[reader.buffer_position + 1U]);
      if ((b1 & 0x80U) == 0U) {
        const std::size_t rec_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) | b1;
        const std::size_t total = 2U + rec_size;
        if (total <= avail && static_cast<std::uint64_t>(total) <= extent_avail) {
          reader.current_bytes = buf.subspan(reader.buffer_position + 2U, rec_size);
          reader.buffer_position += total;
          reader.offset += total;
          borrowed_from_page = true;
        }
      }
    }
  }

  if (!borrowed_from_page) {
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
      return std::unexpected(Error::Corruption("PMA record-size varint is malformed"));
    }
    const std::uint64_t size = decoded->value;
    const std::uint64_t header_bytes = decoded->bytes_consumed.value();
    if (header_bytes > reader.end - record_offset) {
      return std::unexpected(Error::Corruption("PMA record-size varint crosses its extent"));
    }
    const std::uint64_t payload_offset = reader.offset;
    if (size > reader.end - payload_offset || size > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Corruption("PMA record payload crosses its extent"));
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
    reader.current_bytes = reader.record.view();
  }

  auto parsed = RecordView::Parse(reader.current_bytes, descriptor->record_options);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  if (parsed->field_count() != descriptor->field_count) {
    return std::unexpected(
        Error::Corruption("PMA record field count does not match the descriptor"));
  }
  reader.view = *parsed;
  reader.key0_prefix = 0U;
  reader.key1_prefix = 0U;
  reader.key0_exact = false;
  reader.key1_exact = false;
  RecordCursor rc = reader.view->cursor();
  if (const auto f0 = rc.Next(); f0.has_value()) {
    reader.key0_prefix = ComputeSortablePrefix64(*f0, descriptor->key_columns[0], key0_is_binary);
    reader.key0_exact = IsExactSortableKey(*f0);
  }
  if (descriptor->key_columns.size() >= 2U) {
    if (const auto f1 = rc.Next(); f1.has_value()) {
      reader.key1_prefix = ComputeSortablePrefix64(*f1, descriptor->key_columns[1], key1_is_binary);
      reader.key1_exact = IsExactSortableKey(*f1);
    }
  }
  reader.exhausted = false;
  return {};
}

Status PmaMergeCursor::ReadBuffered(PmaReader& reader, MutableByteView destination) {
  if (reader.offset > reader.end || destination.size() > reader.end - reader.offset) {
    return std::unexpected(Error::Corruption("PMA read crosses its extent"));
  }
  while (!destination.empty()) {
    if (reader.buffer_position == reader.buffer_limit) {
      const std::size_t page_size = reader.buffer.size().value();
      if (page_size == 0U) {
        return std::unexpected(Error::Create(ErrorCode::Internal, "PMA read buffer is empty"));
      }
      const auto page_remaining = page_size - static_cast<std::size_t>(reader.offset % page_size);
      const auto amount = static_cast<std::size_t>(
          std::min<std::uint64_t>(page_remaining, reader.end - reader.offset));
      auto read = reader.file->ReadAt(reader.buffer.mutable_view().first(amount),
                                      FileOffset{reader.offset});
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      if (!read->complete()) {
        return std::unexpected(Error::Corruption("PMA input refill is truncated"));
      }
      reader.buffer_position = 0;
      reader.buffer_limit = amount;
    }
    const std::size_t amount =
        std::min(destination.size(), reader.buffer_limit - reader.buffer_position);
    std::memcpy(destination.data(), reader.buffer.view().data() + reader.buffer_position, amount);
    reader.buffer_position += amount;
    reader.offset += amount;
    destination = destination.subspan(amount);
  }
  return {};
}

void PmaMergeCursor::ReleaseBuffer(ByteBuffer& buffer) noexcept {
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

bool PmaMergeCursor::ComesBefore(std::size_t left_index, std::size_t right_index) const noexcept {
  const PmaReader& left = Reader(left_index);
  const PmaReader& right = Reader(right_index);
  if (left.key0_prefix != right.key0_prefix) {
    return left.key0_prefix < right.key0_prefix;
  }
  if (left.key0_exact && right.key0_exact) {
    if (descriptor->key_columns.size() == 1U) {
      return left.ordinal < right.ordinal;
    }
    if (left.key1_prefix != right.key1_prefix) {
      return left.key1_prefix < right.key1_prefix;
    }
    if (left.key1_exact && right.key1_exact && descriptor->key_columns.size() == 2U) {
      return left.ordinal < right.ordinal;
    }
  } else {
    int cmp0 = 0;
    if (TryCompareRecordField0Bytes(left.current_bytes.data(), left.current_bytes.size(),
                                    right.current_bytes.data(), right.current_bytes.size(),
                                    key0_is_binary, key0_descending, cmp0)) {
      if (cmp0 != 0) {
        return cmp0 < 0;
      }
      if (descriptor->key_columns.size() == 1U) {
        return left.ordinal < right.ordinal;
      }
      if (left.key1_prefix != right.key1_prefix) {
        return left.key1_prefix < right.key1_prefix;
      }
      if (left.key1_exact && right.key1_exact && descriptor->key_columns.size() == 2U) {
        return left.ordinal < right.ordinal;
      }
    }
  }
  if (!left.view.has_value() || !right.view.has_value()) {
    std::terminate();
  }
  const auto comparison = CompareRecordPrefixes(*left.view, *right.view, descriptor->key_columns);
  if (!comparison.has_value()) {
    std::terminate();
  }
  if (*comparison == std::weak_ordering::equivalent) {
    return left.ordinal < right.ordinal;
  }
  return *comparison == std::weak_ordering::less;
}

void PmaMergeCursor::SiftDown(std::size_t parent) noexcept {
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

}  // namespace modern_sqlite::temporary_storage_detail
