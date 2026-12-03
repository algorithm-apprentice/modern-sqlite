#ifndef MODERN_SQLITE_TEMPORARY_STORAGE_TEMPORARY_STORAGE_INTERNAL_HPP_
#define MODERN_SQLITE_TEMPORARY_STORAGE_TEMPORARY_STORAGE_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

namespace modern_sqlite {

class BtreeDatabase;
class File;
class IndexBtreeWriter;
class Pager;

namespace temporary_storage_detail {

[[nodiscard]] inline Error MakeError(ErrorCode code, std::string_view message) noexcept {
  try {
    return Error::Create(code, std::string{message});
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] inline Error Misuse(std::string_view message) noexcept {
  return MakeError(ErrorCode::kMisuse, message);
}

[[nodiscard]] inline Error TooLarge(std::string_view message) noexcept {
  return MakeError(ErrorCode::kTooLarge, message);
}

[[nodiscard]] inline Error Corruption(std::string_view message) noexcept {
  return MakeError(ErrorCode::kCorruption, message);
}

[[nodiscard]] inline Error Internal(std::string_view message) noexcept {
  return MakeError(ErrorCode::kInternal, message);
}

[[nodiscard]] inline bool IsValid(TemporaryStoreMode mode) noexcept {
  switch (mode) {
    case TemporaryStoreMode::kFile:
    case TemporaryStoreMode::kMemory:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(RecordSchemaFormat format) noexcept {
  switch (format) {
    case RecordSchemaFormat::kOne:
    case RecordSchemaFormat::kTwo:
    case RecordSchemaFormat::kThree:
    case RecordSchemaFormat::kFour:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(IndexSortDirection direction) noexcept {
  return direction == IndexSortDirection::kAscending ||
         direction == IndexSortDirection::kDescending;
}

[[nodiscard]] inline bool IsValid(IndexNullPlacement placement) noexcept {
  return placement == IndexNullPlacement::kFirst || placement == IndexNullPlacement::kLast;
}

[[nodiscard]] inline Result<void> ValidateRecordSorterDescriptor(
    const RecordSorterDescriptor& descriptor) {
  if (descriptor.field_count == 0 || descriptor.field_count > kMaximumRecordFieldCount ||
      descriptor.key_field_count == 0 || descriptor.key_field_count > descriptor.field_count ||
      descriptor.key_columns.size() != descriptor.key_field_count) {
    return std::unexpected(Misuse("record sorter descriptor has an invalid field shape"));
  }
  if (!IsValid(descriptor.record_options.schema_format)) {
    return std::unexpected(Misuse("record sorter descriptor has an invalid record format"));
  }
  for (const IndexColumnOrder& column : descriptor.key_columns) {
    if (!IsValid(column.direction()) || !IsValid(column.null_placement())) {
      return std::unexpected(Misuse("record sorter descriptor has invalid ordering metadata"));
    }
  }
  return {};
}

class RelationRootLease final {
 public:
  RelationRootLease(const RelationRootLease&) = delete;
  RelationRootLease& operator=(const RelationRootLease&) = delete;
  RelationRootLease(RelationRootLease&&) noexcept;
  RelationRootLease& operator=(RelationRootLease&&) noexcept;
  ~RelationRootLease();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Pager& pager() const noexcept;
  [[nodiscard]] BtreeDatabase& database() const noexcept;
  [[nodiscard]] IndexBtreeWriter& writer() noexcept;
  [[nodiscard]] PageNumber root_page() const noexcept;
  void MarkStatementFailed() noexcept;

 private:
  friend class RelationArenaAccess;

  struct Impl;

  explicit RelationRootLease(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class RelationArenaAccess final {
 public:
  [[nodiscard]] static Result<RelationRootLease> Acquire(StatementState& state,
                                                         IndexComparisonInfo comparison_info);
};

class StatementStorageAccess final {
 public:
  [[nodiscard]] static StatementState& State(StatementTemporaryStorage& storage) noexcept;
  [[nodiscard]] static bool Failed(const StatementState& state) noexcept;
  static void MarkFailed(StatementState& state) noexcept;
};

struct SorterArena;
struct SorterExtentNode;

class SorterExtentLease final {
 public:
  SorterExtentLease() noexcept;
  SorterExtentLease(const SorterExtentLease&) = delete;
  SorterExtentLease& operator=(const SorterExtentLease&) = delete;
  SorterExtentLease(SorterExtentLease&& other) noexcept;
  SorterExtentLease& operator=(SorterExtentLease&& other) noexcept;
  ~SorterExtentLease();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] File& file() const noexcept;
  [[nodiscard]] std::uint64_t begin() const noexcept;
  [[nodiscard]] std::uint64_t size() const noexcept;

 private:
  friend struct SorterArena;

  SorterExtentLease(SorterArena& arena, std::unique_ptr<SorterExtentNode> extent) noexcept;

  void Release() noexcept;

  SorterArena* arena_ = nullptr;
  std::unique_ptr<SorterExtentNode> extent_;
};

class SorterStorageAccess final {
 public:
  [[nodiscard]] static bool FileSpill(const StatementState& state) noexcept;
  [[nodiscard]] static std::size_t Budget(const StatementState& state) noexcept;
  [[nodiscard]] static std::size_t OwnerCount(const StatementState& state) noexcept;
  [[nodiscard]] static std::size_t Retained(const StatementState& state) noexcept;
  [[nodiscard]] static ByteCount SorterPageSize(const StatementState& state) noexcept;
  [[nodiscard]] static Result<std::uint64_t> AllocateSorterOrdinal(StatementState& state);
  [[nodiscard]] static Result<SorterExtentLease> AllocateSorterExtent(StatementState& state,
                                                                      std::uint64_t size,
                                                                      std::uint64_t sorter_ordinal,
                                                                      std::uint64_t run_ordinal);
};

class BoundedTopNAccess final {
 public:
  static void SetNextSequence(BoundedTopN& top_n, std::uint64_t sequence) noexcept;
  [[nodiscard]] static BtreeDatabase& DatabaseFor(BoundedTopN& top_n) noexcept;
  [[nodiscard]] static PageNumber RootPage(const BoundedTopN& top_n) noexcept;
};

[[nodiscard]] Result<std::int64_t> CheckedTopNSequence(std::uint64_t sequence);

}  // namespace temporary_storage_detail
}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_TEMPORARY_STORAGE_TEMPORARY_STORAGE_INTERNAL_HPP_
