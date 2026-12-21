#ifndef MODERN_SQLITE_SRC_TEMPORARY_STORAGE_RECORD_SORTER_PMA_HPP_
#define MODERN_SQLITE_SRC_TEMPORARY_STORAGE_RECORD_SORTER_PMA_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite::temporary_storage_detail {

inline constexpr std::size_t kPmaMergeFanIn = 16U;

struct PmaRun {
  explicit PmaRun(std::uint64_t run_ordinal) noexcept : ordinal(run_ordinal) {}

  SorterExtentLease extent;
  std::uint64_t ordinal;
  std::unique_ptr<PmaRun> next;
};

struct DetachedPmaRun {
  DetachedPmaRun(TemporaryMemoryAccount& owned_account, std::unique_ptr<PmaRun> owned_run,
                 std::size_t owned_reserved_bytes) noexcept
      : account(&owned_account), run(std::move(owned_run)), reserved_bytes(owned_reserved_bytes) {}

  DetachedPmaRun(const DetachedPmaRun&) = delete;
  DetachedPmaRun& operator=(const DetachedPmaRun&) = delete;
  DetachedPmaRun(DetachedPmaRun&& other) noexcept
      : account(std::exchange(other.account, nullptr)),
        run(std::move(other.run)),
        reserved_bytes(std::exchange(other.reserved_bytes, 0U)) {}
  DetachedPmaRun& operator=(DetachedPmaRun&& other) noexcept;
  ~DetachedPmaRun() { Release(); }

  void Release() noexcept;
  [[nodiscard]] std::unique_ptr<PmaRun> Commit() noexcept;

  TemporaryMemoryAccount* account;
  std::unique_ptr<PmaRun> run;
  std::size_t reserved_bytes;
};

enum class PmaMemoryUse : std::uint8_t {
  Drain,
  Spill,
};

[[nodiscard]] Status ReservePmaBytes(TemporaryMemoryAccount& account, ByteCount amount,
                                     PmaMemoryUse use);
void ReleasePmaBytes(TemporaryMemoryAccount& account, std::size_t amount) noexcept;
[[nodiscard]] Result<ByteBuffer> AllocatePmaBuffer(TemporaryMemoryAccount& account, ByteCount size,
                                                   PmaMemoryUse use);
[[nodiscard]] Result<std::uint64_t> PmaRecordStorageSize(ByteView record);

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

  [[nodiscard]] static Result<PmaWriter> Create(const SorterExtentLease& extent,
                                                TemporaryMemoryAccount& account,
                                                ByteCount page_size);
  [[nodiscard]] Status WriteRecord(ByteView record);
  [[nodiscard]] Status Finish();

 private:
  PmaWriter(const SorterExtentLease& extent, TemporaryMemoryAccount& account,
            ByteBuffer buffer) noexcept
      : file_(&extent.file()),
        account_(&account),
        buffer_(std::move(buffer)),
        offset_(extent.begin()),
        limit_(offset_ + extent.size()),
        buffer_begin_(static_cast<std::size_t>(offset_ % buffer_.size().value())),
        buffer_end_(buffer_begin_) {}

  [[nodiscard]] Status Append(ByteView source);
  [[nodiscard]] Status Flush();
  void ReleaseBuffer() noexcept;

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
  ByteView current_bytes;
  std::optional<RecordView> view;
  std::uint64_t key0_prefix = 0;
  std::uint64_t key1_prefix = 0;
  bool key0_exact = false;
  bool key1_exact = false;
  bool exhausted = false;
};

struct PmaMergeCursor {
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  using ReaderArray = std::unique_ptr<std::optional<PmaReader>[]>;
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  using HeapArray = std::unique_ptr<std::size_t[]>;

  PmaMergeCursor(const RecordSorterDescriptor& sorter_descriptor,
                 TemporaryMemoryAccount& memory_account, PmaMemoryUse memory_use,
                 ReaderArray owned_readers, HeapArray owned_heap, std::size_t input_count) noexcept
      : descriptor(&sorter_descriptor),
        account(memory_account),
        use(memory_use),
        readers(std::move(owned_readers)),
        heap(std::move(owned_heap)),
        reader_count(input_count),
        key0_is_binary(!sorter_descriptor.key_columns.empty() &&
                       &sorter_descriptor.key_columns[0].collation() == &BinaryCollation()),
        key0_descending(!sorter_descriptor.key_columns.empty() &&
                        sorter_descriptor.key_columns[0].direction() ==
                            IndexSortDirection::Descending),
        key1_is_binary(sorter_descriptor.key_columns.size() >= 2U &&
                       &sorter_descriptor.key_columns[1].collation() == &BinaryCollation()) {}
  ~PmaMergeCursor();

  [[nodiscard]] static Result<std::unique_ptr<PmaMergeCursor>> Create(
      File& file, std::span<PmaRun* const> runs, const RecordSorterDescriptor& descriptor,
      TemporaryMemoryAccount& account, ByteCount page_size, PmaMemoryUse use);

  [[nodiscard]] bool empty() const noexcept { return heap_size == 0U; }
  [[nodiscard]] const RecordView& current() const noexcept;
  [[nodiscard]] ByteView current_bytes() const noexcept;
  [[nodiscard]] Result<bool> Next();

 private:
  [[nodiscard]] PmaReader& Reader(std::size_t index) noexcept;
  [[nodiscard]] const PmaReader& Reader(std::size_t index) const noexcept;
  [[nodiscard]] Result<void> AdvanceReader(std::size_t index);
  [[nodiscard]] static Status ReadBuffered(PmaReader& reader, MutableByteView destination);
  void ReleaseBuffer(ByteBuffer& buffer) noexcept;
  [[nodiscard]] bool ComesBefore(std::size_t left_index, std::size_t right_index) const noexcept;
  void SiftDown(std::size_t parent) noexcept;

  const RecordSorterDescriptor* descriptor;
  TemporaryMemoryAccount& account;
  PmaMemoryUse use;
  ReaderArray readers;
  HeapArray heap;
  std::size_t reader_count = 0;
  std::size_t heap_size = 0;
  std::size_t charged_bytes = 0;
  bool key0_is_binary = false;
  bool key0_descending = false;
  bool key1_is_binary = false;
};

}  // namespace modern_sqlite::temporary_storage_detail

#endif  // MODERN_SQLITE_SRC_TEMPORARY_STORAGE_RECORD_SORTER_PMA_HPP_
