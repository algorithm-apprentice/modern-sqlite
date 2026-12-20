#ifndef MODERN_SQLITE_BYTECODE_PROGRAM_POOL_HPP_
#define MODERN_SQLITE_BYTECODE_PROGRAM_POOL_HPP_

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"

namespace modern_sqlite {

// Single-slot reusable storage for unshared BytecodeProgram instances and their arena buffers.
// Recycled programs are cleared and detached from all previous SQL values, strings, and metadata
// while retaining bounded vector capacities to eliminate repeated heap traffic across prepares.
class RecycledProgramStorage final {
 public:
  RecycledProgramStorage() noexcept = default;
  RecycledProgramStorage(const RecycledProgramStorage&) = delete;
  RecycledProgramStorage& operator=(const RecycledProgramStorage&) = delete;
  RecycledProgramStorage(RecycledProgramStorage&& other) noexcept
      : slot_(std::move(other.slot_)),
        result_columns_(std::move(other.result_columns_)),
        cursor_fields_(std::move(other.cursor_fields_)),
        cursor_fields_count_(std::exchange(other.cursor_fields_count_, 0U)),
        index_columns_(std::move(other.index_columns_)),
        index_columns_count_(std::exchange(other.index_columns_count_, 0U)) {}
  RecycledProgramStorage& operator=(RecycledProgramStorage&& other) noexcept {
    if (this != &other) {
      slot_ = std::move(other.slot_);
      result_columns_ = std::move(other.result_columns_);
      cursor_fields_ = std::move(other.cursor_fields_);
      cursor_fields_count_ = std::exchange(other.cursor_fields_count_, 0U);
      index_columns_ = std::move(other.index_columns_);
      index_columns_count_ = std::exchange(other.index_columns_count_, 0U);
    }
    return *this;
  }
  ~RecycledProgramStorage() = default;

  [[nodiscard]] bool empty() const noexcept { return slot_ == nullptr; }

  void Reset() noexcept;

  // Reclaims an exclusively owned program (use_count() == 1) when the pool slot is empty.
  void TryRecycle(std::shared_ptr<BytecodeProgram>& program) noexcept;

  [[nodiscard]] ProgramResult<void> EmplaceBuilder(std::optional<ProgramBuilder>& target,
                                                   SchemaVersionRequirement schema_version,
                                                   ProgramResourceCounts resources,
                                                   ProgramLimits limits = {});

  [[nodiscard]] ProgramResult<std::shared_ptr<BytecodeProgram>> BuildShared(
      ProgramBuilder&& builder, std::vector<ResultColumnMetadata> result_columns,
      ProgramVerificationMode verification = ProgramVerificationMode::Full);

  [[nodiscard]] std::vector<ResultColumnMetadata> TakeResultColumnsBuffer() noexcept;
  [[nodiscard]] std::vector<CursorFieldSource> TakeCursorFieldsBuffer(
      std::size_t min_capacity = 0U) noexcept;
  [[nodiscard]] std::vector<IndexColumnMetadata> TakeIndexColumnsBuffer(
      std::size_t min_capacity = 0U) noexcept;

 private:
  static constexpr std::size_t kMaxRecycledCursors = 4U;

  std::shared_ptr<BytecodeProgram> slot_{};
  std::vector<ResultColumnMetadata> result_columns_{};
  std::array<std::vector<CursorFieldSource>, kMaxRecycledCursors> cursor_fields_{};
  std::size_t cursor_fields_count_ = 0U;
  std::array<std::vector<IndexColumnMetadata>, kMaxRecycledCursors> index_columns_{};
  std::size_t index_columns_count_ = 0U;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BYTECODE_PROGRAM_POOL_HPP_
