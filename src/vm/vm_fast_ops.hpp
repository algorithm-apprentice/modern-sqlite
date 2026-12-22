#ifndef MODERN_SQLITE_SRC_VM_VM_FAST_OPS_HPP_
#define MODERN_SQLITE_SRC_VM_VM_FAST_OPS_HPP_

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"

namespace modern_sqlite::vm_detail {

[[nodiscard]] inline bool IsBuiltinCollationPtr(const Collation* collation) noexcept {
  return collation == &BinaryCollation() || collation == &NoCaseCollation() ||
         collation == &RTrimCollation();
}

[[nodiscard]] constexpr bool EvaluateOrdering(std::strong_ordering ordering,
                                              SqlComparison comparison) noexcept {
  switch (comparison) {
    case SqlComparison::Equal:
    case SqlComparison::Is:
      return ordering == std::strong_ordering::equal;
    case SqlComparison::NotEqual:
    case SqlComparison::IsNot:
      return ordering != std::strong_ordering::equal;
    case SqlComparison::Less:
      return ordering == std::strong_ordering::less;
    case SqlComparison::LessEqual:
      return ordering != std::strong_ordering::greater;
    case SqlComparison::Greater:
      return ordering == std::strong_ordering::greater;
    case SqlComparison::GreaterEqual:
      return ordering != std::strong_ordering::less;
  }
  return false;
}

// Instructions that strictly operate on registers/epochs without touching cursors, mutating
// pages, or invoking foreign callbacks (UDFs, collations, or virtual table methods).
[[nodiscard]] constexpr bool IsPureValueInstruction(InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::LoadConstant:
    case InstructionKind::LoadParameter:
    case InstructionKind::Copy:
    case InstructionKind::Move:
    case InstructionKind::Unary:
    case InstructionKind::Binary:
    case InstructionKind::ApplyAffinity:
    case InstructionKind::MustBeInteger:
    case InstructionKind::RealAffinity:
    case InstructionKind::RealStorageAffinity:
    case InstructionKind::Cast:
    case InstructionKind::EncodeRecord:
    case InstructionKind::CurrentTime:
    case InstructionKind::Once:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline std::size_t CountSqliteUtf8Chars(std::string_view text) noexcept {
  std::size_t offset = 0;
  std::size_t count = 0;
  while (offset < text.size()) {
    const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
    if (first == 0U) {
      break;
    }
    ++offset;
    ++count;
    if (first >= 0x80U) {
      while (offset < text.size()) {
        const auto cont = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
        if ((cont & 0xc0U) != 0x80U) {
          break;
        }
        ++offset;
      }
    }
  }
  return count;
}

[[nodiscard]] inline std::size_t AdvanceSqliteUtf8Char(std::string_view text,
                                                       std::size_t offset) noexcept {
  if (offset >= text.size()) {
    return text.size();
  }
  const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
  ++offset;
  if (first >= 0x80U) {
    while (offset < text.size()) {
      const auto cont = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
      if ((cont & 0xc0U) != 0x80U) {
        break;
      }
      ++offset;
    }
  }
  return offset;
}

[[nodiscard]] inline std::string_view SliceSqliteSubstrPositive(
    std::string_view raw, std::int64_t start, std::optional<std::int64_t> length) noexcept {
  const auto skip = static_cast<std::uint64_t>(start - 1);
  const std::size_t n = raw.size();
  if (skip >= n) {
    return {};
  }
  const char* const p = raw.data();
  std::size_t offset = 0;
  for (std::uint64_t i = 0; i < skip; ++i) {
    if (offset >= n || p[offset] == '\0') {
      return {};
    }
    const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset]));
    ++offset;
    if (first >= 0x80U) [[unlikely]] {
      while (offset < n &&
             (static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset])) & 0xc0U) == 0x80U) {
        ++offset;
      }
    }
  }
  if (offset >= n || p[offset] == '\0') {
    return {};
  }
  const std::size_t begin_byte = offset;
  if (!length.has_value()) {
    const void* const nul = std::memchr(p + begin_byte, '\0', n - begin_byte);
    const std::size_t end_byte =
        nul != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nul) - p) : n;
    return std::string_view{p + begin_byte, end_byte - begin_byte};
  }
  const auto take = static_cast<std::uint64_t>(*length);
  for (std::uint64_t i = 0; i < take && offset < n && p[offset] != '\0'; ++i) {
    const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset]));
    ++offset;
    if (first >= 0x80U) [[unlikely]] {
      while (offset < n &&
             (static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset])) & 0xc0U) == 0x80U) {
        ++offset;
      }
    }
  }
  return std::string_view{p + begin_byte, offset - begin_byte};
}

[[nodiscard]] inline std::int64_t FindSqliteInstrText(std::string_view haystack,
                                                      std::string_view needle) noexcept {
  if (needle.empty()) {
    return 1;
  }
  std::int64_t char_index = 1;
  std::size_t offset = 0;
  while (offset < haystack.size()) {
    const std::size_t found = haystack.find(needle, offset);
    if (found == std::string_view::npos) {
      return 0;
    }
    while (offset < found) {
      offset = AdvanceSqliteUtf8Char(haystack, offset);
      ++char_index;
    }
    if (offset == found) {
      return char_index;
    }
  }
  return 0;
}

enum class FastOpCode : std::uint8_t {
  Add = 0,
  Subtract,
  Multiply,
  Divide,
  Remainder,
  BitwiseAnd,
  BitwiseOr,
  ShiftLeft,
  ShiftRight,
  LogicalAnd,
  LogicalOr,
  Negate,
  BitwiseNot,
  LogicalNot,
  CmpEq,
  CmpNe,
  CmpLt,
  CmpLe,
  CmpGt,
  CmpGe,
  CmpIs,
  CmpIsNot,
  JumpIfCmpEq,
  JumpIfCmpNe,
  JumpIfCmpLt,
  JumpIfCmpLe,
  JumpIfCmpGt,
  JumpIfCmpGe,
  JumpIfCmpIs,
  JumpIfCmpIsNot,
  Jump,
  JumpIfTrue,
  JumpIfFalse,
  JumpIfTrueOrNull,
  JumpIfFalseOrNull,
  JumpIfNull,
  JumpIfNotNull,
  LoadConstant,
  LoadParameter,
  Copy,
  RealAffinity,
  ApplyAffinity,
  MustBeInteger,
  OpenRead,
  Close,
  NullRow,
  ReadField,
  ReadRowId,
  SeekRowIdEqual,
  SeekTableRowId,
  SeekIndex1,
  CheckIndexRange1,
  InsertRelation,
  DeleteRelation,
  PopRelation,
  SealRelation,
  ResetRelation,
  RewindRelation,
  ContainsRelation,
  CheckRelationMembership,
  ProbeRelationMembership,
  InsertSorter,
  ReadSorterField,
  NextSorter,
  CheckTopN,
  InsertTopN,
  Next,
  Previous,
  CallScalar,
  CallColumnScalar,
  StepAggregate,
  AggregateControl,
  StepHashGroup,
  ReadHashGroupField,
  NextHashGroup,
  CheckHashJoin,
  BuildHashJoin,
  ProbeHashJoin,
  NextHashJoin,
  ReadHashJoinField,
  NullHashJoin,
  OpenWrite,
  CloseWrite,
  ResolveInsertRowId,
  CheckInsertRowId,
  CheckRowIdExists,
  BuildTableRecord,
  InsertTable,
  UpdateTable,
  UpdateCurrentTable,
  DeleteTable,
  DeleteCurrentTable,
  InsertIndex,
  DeleteIndex,
  AddSteps,
  ResultRow,
  Halt,
  FallbackOrig,
};

inline constexpr std::uint8_t kFastOpFlagBackward = 0x01U;
inline constexpr std::uint8_t kFastOpFlagHashJoinPure = 0x02U;
inline constexpr std::uint8_t kFastOpFlagCheckHashJoinEmptyBack = 0x02U;
inline constexpr std::uint8_t kFastOpFlagSeekPeekOnly = 0x02U;
inline constexpr std::uint8_t kFastOpFlagSeekIndexLe = 0x02U;
inline constexpr std::uint8_t kFastOpFlagSeekIndexGt = 0x04U;
inline constexpr std::uint8_t kFastOpFlagSeekIndex2Keys = 0x08U;
inline constexpr std::uint8_t kFastOpFlagSeekIndexEq = 0x10U;
inline constexpr std::uint8_t kFastOpFlagSeekIndexPeekOnly = 0x20U;
inline constexpr std::uint8_t kFastOpFlagRelReplace = 0x02U;
inline constexpr std::uint8_t kFastOpFlagProbeRelFoundBack = 0x02U;
inline constexpr std::uint8_t kFastOpFlagRelPure = 0x04U;
inline constexpr std::uint8_t kFastOpFlagRelMaterialized = 0x08U;
inline constexpr std::uint8_t kFastOpFlagRelQueue = 0x10U;
inline constexpr std::uint8_t kFastOpFlagProbeRelSameNull = 0x08U;
inline constexpr std::uint8_t kFastOpFlagSorterPure = 0x04U;
inline constexpr std::uint8_t kFastOpFlagHashGroupDeferOverflow = 0x02U;
inline constexpr std::uint8_t kFastOpFlagHashGroupPure = 0x04U;
static_assert((kFastOpFlagHashGroupPure & kFastOpFlagBackward) == 0U);
static_assert((kFastOpFlagHashGroupDeferOverflow & kFastOpFlagBackward) == 0U);
static_assert((kFastOpFlagHashGroupPure & kFastOpFlagHashGroupDeferOverflow) == 0U);
inline constexpr std::uint8_t kFastOpFlagTopNPure = 0x04U;
inline constexpr std::uint8_t kFastOpFlagOpenReadTable = 0x01U;
inline constexpr std::uint8_t kFastOpFlagOpenReadRelation = 0x02U;
inline constexpr std::uint8_t kFastOpFlagIndexDesc = 0x08U;
inline constexpr std::uint8_t kFastOpFlagIndexBin = 0x10U;
inline constexpr std::uint8_t kFastOpFlagIndex2Keys = 0x20U;
inline constexpr std::uint8_t kFastOpFlagIndexDesc1 = 0x40U;
inline constexpr std::uint8_t kFastOpFlagIndexBin1 = 0x80U;
inline constexpr std::uint8_t kFastOpFlagBinaryNonNumericCmp = 0x01U;
inline constexpr std::uint8_t kFastOpFlagCmpJumpBinaryNonNumeric = 0x02U;
inline constexpr std::uint8_t kFastOpFlagCmpJumpOnMatch = 0x04U;
inline constexpr std::uint8_t kFastOpFlagCmpJumpOnNull = 0x08U;
inline constexpr std::uint8_t kFastOpFlagReadFieldRecord = 0x01U;
inline constexpr std::uint8_t kFastOpFlagReadFieldRowId = 0x02U;
inline constexpr std::uint8_t kFastOpFlagReadFieldRealAffinity = 0x04U;
inline constexpr std::uint8_t kFastOpFlagReadFieldUseCache = 0x08U;
inline constexpr std::uint8_t kFastOpFlagReadFieldBorrow = 0x10U;
inline constexpr std::uint8_t kFastOpFlagCallScalarBorrow = 0x80U;
inline constexpr std::uint8_t kFastOpFlagCallColUseCache = 0x80U;
inline constexpr std::uint8_t kFastOpFlagAggOpen = 0U;
inline constexpr std::uint8_t kFastOpFlagAggFinalize = 1U;
inline constexpr std::uint8_t kFastOpFlagAggReset = 2U;
inline constexpr std::uint8_t kFastOpFlagAggClose = 3U;
static_assert(static_cast<std::uint32_t>(BuiltinScalarKind::Like) < kFastOpFlagCallScalarBorrow);
static_assert((static_cast<std::uint32_t>(BuiltinScalarKind::Like) << 1U) <
              kFastOpFlagCallColUseCache);

struct FastOp {
  FastOpCode op = FastOpCode::Halt;
  std::uint8_t flags = 0;
  std::uint16_t a = 0;
  std::uint16_t b = 0;
  std::uint16_t c = 0;
  std::uint32_t d = 0;
  std::uint32_t orig_pc = 0;
};

static_assert(sizeof(FastOp) == 16U);

struct HoistedConstant {
  std::uint16_t reg = 0;
  std::uint16_t constant = 0;
};

struct VmFastOpProgram {
  std::vector<FastOp> ops;
  std::vector<std::uint32_t> orig_to_fast_pc;
  std::vector<HoistedConstant> hoisted_constants;
};

[[nodiscard]] inline bool IsPurePeekBorrowStep(const FastOp& hop) noexcept {
  switch (hop.op) {
    case FastOpCode::LoadConstant:
    case FastOpCode::LoadParameter:
    case FastOpCode::Add:
    case FastOpCode::Subtract:
    case FastOpCode::Multiply:
    case FastOpCode::Divide:
    case FastOpCode::Remainder:
    case FastOpCode::BitwiseAnd:
    case FastOpCode::BitwiseOr:
    case FastOpCode::ShiftLeft:
    case FastOpCode::ShiftRight:
    case FastOpCode::LogicalAnd:
    case FastOpCode::LogicalOr:
    case FastOpCode::Negate:
    case FastOpCode::BitwiseNot:
    case FastOpCode::LogicalNot:
    case FastOpCode::CmpEq:
    case FastOpCode::CmpNe:
    case FastOpCode::CmpLt:
    case FastOpCode::CmpLe:
    case FastOpCode::CmpGt:
    case FastOpCode::CmpGe:
    case FastOpCode::CmpIs:
    case FastOpCode::CmpIsNot:
    case FastOpCode::JumpIfCmpEq:
    case FastOpCode::JumpIfCmpNe:
    case FastOpCode::JumpIfCmpLt:
    case FastOpCode::JumpIfCmpLe:
    case FastOpCode::JumpIfCmpGt:
    case FastOpCode::JumpIfCmpGe:
    case FastOpCode::JumpIfCmpIs:
    case FastOpCode::JumpIfCmpIsNot:
    case FastOpCode::JumpIfNull:
    case FastOpCode::JumpIfNotNull:
    case FastOpCode::JumpIfTrue:
    case FastOpCode::JumpIfFalse:
    case FastOpCode::JumpIfTrueOrNull:
    case FastOpCode::JumpIfFalseOrNull:
      return true;
    case FastOpCode::CallScalar: {
      const auto bkind = static_cast<BuiltinScalarKind>(hop.flags & 0x7FU);
      return bkind != BuiltinScalarKind::Other &&
             (hop.c < hop.a || hop.c >= static_cast<std::uint32_t>(hop.a) + hop.b);
    }
    default:
      return false;
  }
}

[[nodiscard]] inline bool IsNoOpInPlaceAffinity(const SqlValue& src, TypeAffinity affinity,
                                                std::size_t max_value_bytes) noexcept {
  const SqlValueType t = src.type();
  if (t == SqlValueType::Integer) [[likely]] {
    return affinity != TypeAffinity::Real && affinity != TypeAffinity::Text;
  }
  if (t == SqlValueType::Text) {
    return (affinity == TypeAffinity::Text || affinity == TypeAffinity::None ||
            affinity == TypeAffinity::Blob) &&
           src.text_value().value_or(Utf8View{}).bytes().size() <= max_value_bytes;
  }
  if (t == SqlValueType::Real) {
    return affinity == TypeAffinity::Real || affinity == TypeAffinity::None ||
           affinity == TypeAffinity::Blob;
  }
  if (t == SqlValueType::Null) {
    return !src.has_pointer();
  }
  return src.blob_value().value_or(ByteView{}).size() <= max_value_bytes;
}

template <typename T, std::size_t InlineN>
class SmallBuffer final {
 public:
  SmallBuffer(std::size_t count, const T& init) {
    if (count <= InlineN) {
      std::fill_n(inline_.data(), count, init);
      view_ = std::span<T>{inline_.data(), count};
    } else {
      heap_.assign(count, init);
      view_ = std::span<T>{heap_};
    }
  }
  SmallBuffer(const SmallBuffer&) = delete;
  SmallBuffer& operator=(const SmallBuffer&) = delete;
  SmallBuffer(SmallBuffer&&) = delete;
  SmallBuffer& operator=(SmallBuffer&&) = delete;
  ~SmallBuffer() = default;

  [[nodiscard]] std::span<T> span() noexcept { return view_; }
  [[nodiscard]] std::size_t size() const noexcept { return view_.size(); }
  [[nodiscard]] T& operator[](std::size_t idx) noexcept { return view_[idx]; }
  [[nodiscard]] const T& operator[](std::size_t idx) const noexcept { return view_[idx]; }

 private:
  std::array<T, InlineN> inline_;
  std::vector<T> heap_;
  std::span<T> view_;
};

template <typename T, std::size_t InlineN>
class SmallList final {
 public:
  void clear() noexcept {
    count_ = 0U;
    heap_.clear();
  }

  void push_back(const T& item) {
    if (!heap_.empty()) {
      heap_.push_back(item);
      return;
    }
    if (count_ < InlineN) {
      inline_[count_++] = item;
      return;
    }
    heap_.reserve(InlineN * 2U);
    heap_.assign(inline_.begin(), inline_.begin() + static_cast<std::ptrdiff_t>(count_));
    heap_.push_back(item);
  }

  [[nodiscard]] std::span<const T> span() const noexcept {
    return heap_.empty() ? std::span<const T>{inline_.data(), count_} : std::span<const T>{heap_};
  }

 private:
  std::array<T, InlineN> inline_;
  std::size_t count_ = 0U;
  std::vector<T> heap_;
};

[[nodiscard]] constexpr bool HasJumpTargetD(FastOpCode op) noexcept {
  switch (op) {
    case FastOpCode::Jump:
    case FastOpCode::JumpIfTrue:
    case FastOpCode::JumpIfFalse:
    case FastOpCode::JumpIfTrueOrNull:
    case FastOpCode::JumpIfFalseOrNull:
    case FastOpCode::JumpIfNull:
    case FastOpCode::JumpIfNotNull:
    case FastOpCode::JumpIfCmpEq:
    case FastOpCode::JumpIfCmpNe:
    case FastOpCode::JumpIfCmpLt:
    case FastOpCode::JumpIfCmpLe:
    case FastOpCode::JumpIfCmpGt:
    case FastOpCode::JumpIfCmpGe:
    case FastOpCode::JumpIfCmpIs:
    case FastOpCode::JumpIfCmpIsNot:
    case FastOpCode::Next:
    case FastOpCode::Previous:
    case FastOpCode::SeekRowIdEqual:
    case FastOpCode::SeekIndex1:
    case FastOpCode::CheckIndexRange1:
    case FastOpCode::InsertRelation:
    case FastOpCode::PopRelation:
    case FastOpCode::RewindRelation:
    case FastOpCode::ContainsRelation:
    case FastOpCode::CheckRelationMembership:
    case FastOpCode::NextSorter:
    case FastOpCode::NextHashGroup:
    case FastOpCode::CheckTopN:
    case FastOpCode::ProbeHashJoin:
    case FastOpCode::NextHashJoin:
    case FastOpCode::CheckRowIdExists:
    case FastOpCode::DeleteCurrentTable:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] constexpr FastOpCode MapBinaryOp(BinaryOperation op) noexcept {
  switch (op) {
    case BinaryOperation::Add:
      return FastOpCode::Add;
    case BinaryOperation::Subtract:
      return FastOpCode::Subtract;
    case BinaryOperation::Multiply:
      return FastOpCode::Multiply;
    case BinaryOperation::Divide:
      return FastOpCode::Divide;
    case BinaryOperation::Remainder:
      return FastOpCode::Remainder;
    case BinaryOperation::BitwiseAnd:
      return FastOpCode::BitwiseAnd;
    case BinaryOperation::BitwiseOr:
      return FastOpCode::BitwiseOr;
    case BinaryOperation::ShiftLeft:
      return FastOpCode::ShiftLeft;
    case BinaryOperation::ShiftRight:
      return FastOpCode::ShiftRight;
    case BinaryOperation::LogicalAnd:
      return FastOpCode::LogicalAnd;
    case BinaryOperation::LogicalOr:
      return FastOpCode::LogicalOr;
    case BinaryOperation::Concatenate:
      return FastOpCode::FallbackOrig;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] constexpr FastOpCode MapCompareOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::CmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::CmpNe;
    case SqlComparison::Less:
      return FastOpCode::CmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::CmpLe;
    case SqlComparison::Greater:
      return FastOpCode::CmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::CmpGe;
    case SqlComparison::Is:
      return FastOpCode::CmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::CmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] constexpr FastOpCode MapCompareJumpOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::JumpIfCmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::JumpIfCmpNe;
    case SqlComparison::Less:
      return FastOpCode::JumpIfCmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::JumpIfCmpLe;
    case SqlComparison::Greater:
      return FastOpCode::JumpIfCmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::JumpIfCmpGe;
    case SqlComparison::Is:
      return FastOpCode::JumpIfCmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::JumpIfCmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] constexpr FastOpCode MapJumpIfOp(JumpCondition cond) noexcept {
  switch (cond) {
    case JumpCondition::IfTrue:
      return FastOpCode::JumpIfTrue;
    case JumpCondition::IfFalse:
      return FastOpCode::JumpIfFalse;
    case JumpCondition::IfTrueOrNull:
      return FastOpCode::JumpIfTrueOrNull;
    case JumpCondition::IfFalseOrNull:
      return FastOpCode::JumpIfFalseOrNull;
    case JumpCondition::IfNull:
      return FastOpCode::JumpIfNull;
    case JumpCondition::IfNotNull:
      return FastOpCode::JumpIfNotNull;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] constexpr bool EvaluateIndexRangeEndDirected(std::strong_ordering ordering,
                                                           std::uint8_t flags) noexcept {
  const auto mode =
      static_cast<IndexRangeEndMode>((static_cast<std::uint32_t>(flags) >> 1U) & 0x03U);
  switch (mode) {
    case IndexRangeEndMode::Inclusive:
      return ordering == std::strong_ordering::greater;
    case IndexRangeEndMode::Exclusive:
      return ordering != std::strong_ordering::less;
    case IndexRangeEndMode::ReverseInclusive:
      return ordering == std::strong_ordering::less;
    case IndexRangeEndMode::ReverseExclusive:
      return ordering != std::strong_ordering::greater;
  }
  return false;
}

[[nodiscard]] constexpr bool EvaluateIndexRangeEnd(std::strong_ordering ordering,
                                                   std::uint8_t flags) noexcept {
  if ((flags & kFastOpFlagIndexDesc) != 0U) {
    ordering = ordering == std::strong_ordering::less      ? std::strong_ordering::greater
               : ordering == std::strong_ordering::greater ? std::strong_ordering::less
                                                           : std::strong_ordering::equal;
  }
  return EvaluateIndexRangeEndDirected(ordering, flags);
}

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_FAST_OPS_HPP_
