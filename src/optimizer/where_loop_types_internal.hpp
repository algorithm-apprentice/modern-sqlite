#ifndef MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_TYPES_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_TYPES_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/base/small_vector.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::optimizer_detail {

inline constexpr std::uint64_t kDefaultEstimatedRows = 1U << 20U;

inline constexpr std::uint64_t kMinimumDefaultIndexRows = 1'000;

using LogEst = std::int32_t;

using SourceMask = std::uint64_t;

inline constexpr std::size_t kTopColumn = std::numeric_limits<SourceMask>::digits - 1U;

inline constexpr std::size_t kMaximumOrderedTerms = std::numeric_limits<SourceMask>::digits - 1U;

inline constexpr LogEst kLogEstScale = 10;

inline constexpr LogEst kTableScanCostBias = 16;

inline constexpr LogEst kIndexScanCostBase = 1;

inline constexpr LogEst kIndexWidthCostScale = 15;

inline constexpr LogEst kRowIdShortcutCost = 33;

inline constexpr LogEst kUniqueShortcutCost = 39;

inline constexpr LogEst kShortcutOutput = 1;

inline constexpr LogEst kRangeReduction = 20;

inline constexpr LogEst kMinimumRangeOutput = 10;

inline constexpr std::size_t kShortcutIndexTermLimit = 3;

inline constexpr std::size_t kPlannerSearchLimit = 20'000;

inline constexpr std::size_t kPlannerSearchLimitIncrement = 1'000;

inline constexpr std::size_t kMaximumEquivalentColumns = 11;

inline constexpr LogEst kAutomaticIndexSetupBias = 28;

inline constexpr LogEst kAutomaticIndexOutput = 43;

inline constexpr LogEst kMaximumOuterLoopEstimate = 48;

inline constexpr LogEst kDistinctOutputReduction = 30;

inline constexpr LogEst kDefaultSelectRows = 320;

inline constexpr LogEst kPartialSortPercentScale = 66;

inline constexpr std::string_view kTwoPassNullOrderExplanation = " TWO-PASS NULL ORDER";

[[nodiscard]] inline std::optional<std::size_t> SourcePosition(
    std::span<const BoundTableSource> sources, BoundSourceId source) noexcept {
  const std::size_t n = sources.size();
  const BoundTableSource* const data = sources.data();
  for (std::size_t idx = 0U; idx < n; ++idx) {
    if (data[idx].id == source) {
      return idx;
    }
  }
  return std::nullopt;
}

[[nodiscard]] inline constexpr SourceMask SourceBit(std::size_t position) noexcept {
  if (position >= kMaximumSelectSources) {
    std::terminate();
  }
  return SourceMask{1} << position;
}

[[nodiscard]] inline constexpr SourceMask AllSources(std::size_t count) noexcept {
  return count == kMaximumSelectSources ? ~SourceMask{0} : SourceBit(count) - 1U;
}

[[nodiscard]] inline constexpr LogEst ToLogEst(std::uint64_t value) noexcept {
  constexpr std::array<LogEst, 8> kFraction{0, 2, 3, 5, 6, 7, 8, 9};
  LogEst exponent = 4 * kLogEstScale;
  if (value < kFraction.size()) {
    if (value < 2U) {
      return 0;
    }
    while (value < kFraction.size()) {
      exponent -= kLogEstScale;
      value <<= 1U;
    }
  } else {
    const auto shift = static_cast<unsigned>(std::bit_width(value)) - 4U;
    exponent += static_cast<LogEst>(shift) * kLogEstScale;
    value >>= shift;
  }
  return kFraction[value & 7U] + exponent - kLogEstScale;
}

[[nodiscard]] inline constexpr LogEst AddLogEst(LogEst left, LogEst right) noexcept {
  constexpr std::array<LogEst, 32> kCorrection{
      10, 10, 9, 9, 8, 8, 7, 7, 7, 6, 6, 6, 5, 5, 5, 4,
      4,  4,  4, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2,
  };
  if (left < right) {
    std::swap(left, right);
  }
  const LogEst difference = left - right;
  if (difference > 49) {
    return left;
  }
  if (std::cmp_greater_equal(difference, kCorrection.size())) {
    return left + 1;
  }
  return left + kCorrection[static_cast<std::size_t>(difference)];
}

[[nodiscard]] inline constexpr LogEst LogEstLogarithm(LogEst value) noexcept {
  return value <= kLogEstScale ? 0 : ToLogEst(static_cast<std::uint64_t>(value)) - 33;
}

[[nodiscard]] inline constexpr std::uint64_t SaturatingAdd(std::uint64_t left,
                                                           std::uint64_t right) noexcept {
  if (right > std::numeric_limits<std::uint64_t>::max() - left) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return left + right;
}

[[nodiscard]] inline constexpr std::uint64_t SaturatingMultiply(std::uint64_t left,
                                                                std::uint64_t right) noexcept {
  if (left != 0U && right > std::numeric_limits<std::uint64_t>::max() / left) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return left * right;
}

[[nodiscard]] inline constexpr bool IsNumericIndexAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::Numeric || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Real;
}

struct SourceInfo {
  std::uint64_t estimated_rows = 0;
  std::uint64_t estimated_row_size = 1;
  std::optional<TableId> table{};
  std::optional<BoundQueryId> subquery{};
  BoundSourceId id{0};
  RootPageId root_page{};
  LogEst estimated_row_size_log_est = 1;
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  bool single_row = false;
  bool rowid_eligible = false;
};
static_assert(sizeof(SourceInfo) <= 56U);

struct PredicateAnalysis {
  std::optional<BoundExpressionId> rowid_key{};
  std::optional<PhysicalRangeBound> rowid_lower{};
  std::optional<PhysicalRangeBound> rowid_upper{};
  std::vector<BoundExpressionId> guards{};
  std::vector<BoundExpressionId> residuals{};
};

struct LoopColumnReference {
  std::uint32_t source_position = 0;
  CompactOptionalCatalogId<ColumnId> column{};

  constexpr bool operator==(const LoopColumnReference&) const noexcept = default;
};
static_assert(sizeof(LoopColumnReference) == 8U);

struct LikePrefixConstraint {
  LoopColumnReference column{};
  std::string lower_prefix{};
  std::string upper_prefix{};
  bool nocase = false;
};

struct InListConstraint {
  LoopColumnReference column{};
  std::vector<BoundExpressionId> values{};
  std::optional<BoundQueryId> subquery{};
  TypeAffinity affinity = TypeAffinity::None;
  BoundCollationId collation{0};
  SourceMask rhs_prerequisites = 0;
  bool from_or = false;
};

struct ReadPredicateTerm {
  SourceMask prerequisites = 0;
  SourceMask key_floor = 0;
  SourceMask left_prerequisites = 0;
  SourceMask right_prerequisites = 0;
  const BoundComparisonExpression* comparison = nullptr;
  const BoundBetweenExpression* between = nullptr;
  OptionalBox<LikePrefixConstraint> like_prefix{};
  OptionalBox<InListConstraint> in_list{};
  std::optional<LoopColumnReference> left_column{};
  std::optional<LoopColumnReference> right_column{};
  BoundExpressionId predicate{0};
  std::uint32_t conjunct_position = 0;
  CompactOptionalBoundId<BoundSourceIdTag> on_source{};
  CompactOptionalBoundId<BoundSourceIdTag> constraint_owner{};
  CompactOptionalBoundId<BoundSourceIdTag> evaluation_source{};
  LogEst truth_probability = 1;
  PhysicalPredicateOrigin origin = PhysicalPredicateOrigin::Where;
  bool outer_on = false;
  bool equivalence = false;
  bool left_is_column = false;
  bool right_is_column = false;
  bool consumed_by_access = false;
};
static_assert(sizeof(ReadPredicateTerm) <= 128U);

using ReadPredicateTermList = compiler_detail::SmallVector<ReadPredicateTerm, 3U>;

struct ReadPredicateAnalysis {
  std::vector<BoundExpressionId> guards{};
  ReadPredicateTermList terms{};
};

struct RowIdCandidatePlan {
  BoundExpressionId key{0};
  std::size_t selected_term = 0;
  PhysicalAccessPredicate constraint{};
  OptionalBox<PhysicalInKeySource> in_source{};
};

class SmallBitset final {
 public:
  SmallBitset() noexcept = default;
  SmallBitset(const SmallBitset&) = default;
  SmallBitset& operator=(const SmallBitset& other) {
    if (this != &other) {
      OptionalBox<std::vector<std::uint64_t>> next_overflow = other.overflow_;
      size_ = other.size_;
      inline_bits_ = other.inline_bits_;
      overflow_ = std::move(next_overflow);
    }
    return *this;
  }
  SmallBitset(SmallBitset&& other) noexcept
      : size_(std::exchange(other.size_, 0U)),
        inline_bits_(std::exchange(other.inline_bits_, 0U)),
        overflow_(std::move(other.overflow_)) {}
  SmallBitset& operator=(SmallBitset&& other) noexcept {
    if (this != &other) {
      size_ = std::exchange(other.size_, 0U);
      inline_bits_ = std::exchange(other.inline_bits_, 0U);
      overflow_ = std::move(other.overflow_);
    }
    return *this;
  }
  ~SmallBitset() = default;
  explicit SmallBitset(std::size_t bit_count) { AssignFalse(bit_count); }

  void AssignFalse(std::size_t bit_count) {
    if (bit_count <= 64U) {
      size_ = bit_count;
      inline_bits_ = 0U;
      if (overflow_.has_value()) [[unlikely]] {
        overflow_.reset();
      }
      return;
    }
    const std::size_t words = ((bit_count - 1U) >> 6U) + 1U;
    if (overflow_.has_value()) {
      overflow_->assign(words, 0U);
    } else {
      overflow_.emplace(words, 0U);
    }
    size_ = bit_count;
    inline_bits_ = 0U;
  }

  void ClearAll() noexcept {
    inline_bits_ = 0U;
    if (overflow_.has_value()) [[unlikely]] {
      std::ranges::fill(*overflow_, std::uint64_t{0U});
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
  [[nodiscard]] std::uint64_t inline_bits() const noexcept { return inline_bits_; }

  [[nodiscard]] bool NoneSet() const noexcept {
    if (size_ <= 64U) {
      return inline_bits_ == 0U;
    }
    return !overflow_.has_value() ||
           std::ranges::all_of(*overflow_, [](std::uint64_t w) noexcept { return w == 0U; });
  }

  [[nodiscard]] bool Test(std::size_t index) const noexcept {
    assert(index < size_);
    if (size_ <= 64U) {
      return (inline_bits_ & (std::uint64_t{1} << index)) != 0U;
    }
    if (!overflow_.has_value()) {
      return false;
    }
    return ((*overflow_)[index >> 6U] & (std::uint64_t{1} << (index & 63U))) != 0U;
  }

  void Set(std::size_t index, bool value = true) noexcept {
    assert(index < size_);
    if (size_ <= 64U) {
      const std::uint64_t mask = std::uint64_t{1} << index;
      if (value) {
        inline_bits_ |= mask;
      } else {
        inline_bits_ &= ~mask;
      }
    } else if (overflow_.has_value()) {
      const std::uint64_t mask = std::uint64_t{1} << (index & 63U);
      if (value) {
        (*overflow_)[index >> 6U] |= mask;
      } else {
        (*overflow_)[index >> 6U] &= ~mask;
      }
    }
  }

  [[nodiscard]] std::size_t CountFalse() const noexcept {
    if (size_ == 0U) {
      return 0U;
    }
    if (size_ <= 64U) {
      return size_ - static_cast<std::size_t>(std::popcount(inline_bits_));
    }
    if (!overflow_.has_value()) {
      return size_;
    }
    std::size_t ones = 0U;
    for (const std::uint64_t w : *overflow_) {
      ones += static_cast<std::size_t>(std::popcount(w));
    }
    return size_ - ones;
  }

  [[nodiscard]] bool SubsetOf(const SmallBitset& other) const noexcept {
    assert(size_ == other.size_);
    if (size_ <= 64U) {
      return (inline_bits_ & ~other.inline_bits_) == 0U;
    }
    if (!overflow_.has_value() || !other.overflow_.has_value()) {
      return !overflow_.has_value();
    }
    const auto& lhs = *overflow_;
    const auto& rhs = *other.overflow_;
    const std::size_t count = std::min(lhs.size(), rhs.size());
    for (std::size_t i = 0U; i < count; ++i) {
      if ((lhs[i] & ~rhs[i]) != 0U) {
        return false;
      }
    }
    return true;
  }

  template <typename Fn>
  void ForEachSet(Fn&& fn) const {
    if (size_ <= 64U) {
      std::uint64_t bits = inline_bits_;
      while (bits != 0U) {
        const auto idx = static_cast<std::size_t>(std::countr_zero(bits));
        fn(idx);
        bits &= bits - 1U;
      }
      return;
    }
    if (!overflow_.has_value()) {
      return;
    }
    const auto& words = *overflow_;
    for (std::size_t w = 0U; w < words.size(); ++w) {
      std::uint64_t bits = words[w];
      while (bits != 0U) {
        const auto idx = (w << 6U) + static_cast<std::size_t>(std::countr_zero(bits));
        fn(idx);
        bits &= bits - 1U;
      }
    }
  }

  [[nodiscard]] bool operator==(const SmallBitset& other) const noexcept {
    if (size_ != other.size_) {
      return false;
    }
    return size_ <= 64U ? inline_bits_ == other.inline_bits_ : overflow_ == other.overflow_;
  }

 private:
  std::size_t size_ = 0U;
  std::uint64_t inline_bits_ = 0U;
  OptionalBox<std::vector<std::uint64_t>> overflow_{};
};

struct RowIdRangeCandidatePlan {
  PhysicalRowIdRangeNode node{};
  SmallBitset selected_terms{};
};

struct IndexCandidateNode {
  std::size_t core_index = 0;
  BoundSourceId source{0};
  TableId table{};
  RootPageId table_root_page{};
  IndexId index{};
  RootPageId index_root_page{};
  compiler_detail::SmallVector<PhysicalIndexEquality, 2U> equalities{};
  OptionalBox<PhysicalIndexRange> range{};
  bool covering = false;
  OptionalBox<std::vector<PhysicalCoveringIndexExpression>> covering_expressions{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  bool two_pass_null_order = false;
  bool like_blob_fallback = false;

  [[nodiscard]] std::span<const PhysicalCoveringIndexExpression> covering_expressions_span()
      const noexcept {
    return covering_expressions.has_value()
               ? std::span<const PhysicalCoveringIndexExpression>{*covering_expressions}
               : std::span<const PhysicalCoveringIndexExpression>{};
  }

  [[nodiscard]] PhysicalIndexScanNode ToPhysicalNode() const {
    return PhysicalIndexScanNode{
        .core_index = core_index,
        .table = table,
        .index = index,
        .equalities = {equalities.begin(), equalities.end()},
        .covering_expressions = covering_expressions.has_value()
                                    ? *covering_expressions
                                    : std::vector<PhysicalCoveringIndexExpression>{},
        .range = range,
        .source = source,
        .table_root_page = table_root_page,
        .index_root_page = index_root_page,
        .direction = direction,
        .covering = covering,
        .two_pass_null_order = two_pass_null_order,
        .like_blob_fallback = like_blob_fallback,
    };
  }

  [[nodiscard]] PhysicalIndexScanNode TakePhysicalNode(
      std::vector<PhysicalIndexEquality>* recycled_equalities = nullptr) {
    std::vector<PhysicalIndexEquality> eq_vec;
    if (recycled_equalities != nullptr && recycled_equalities->capacity() != 0U) {
      eq_vec = std::move(*recycled_equalities);
      eq_vec.clear();
      eq_vec.reserve(equalities.size());
      for (PhysicalIndexEquality& item : equalities) {
        eq_vec.push_back(std::move(item));
      }
      equalities.clear();
    } else {
      eq_vec = equalities.ReleaseAsVector();
    }
    return PhysicalIndexScanNode{
        .core_index = core_index,
        .table = table,
        .index = index,
        .equalities = std::move(eq_vec),
        .covering_expressions = covering_expressions.has_value()
                                    ? std::move(*covering_expressions)
                                    : std::vector<PhysicalCoveringIndexExpression>{},
        .range = std::move(range),
        .source = source,
        .table_root_page = table_root_page,
        .index_root_page = index_root_page,
        .direction = direction,
        .covering = covering,
        .two_pass_null_order = two_pass_null_order,
        .like_blob_fallback = like_blob_fallback,
    };
  }
};

struct IndexCandidatePlan {
  IndexCandidateNode node{};
  SmallBitset selected_terms{};
};

struct AutomaticCandidatePlan {
  std::size_t core_index = 0;
  BoundSourceId source{0};
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  std::optional<TableId> table{};
  RootPageId table_root_page{};
  std::optional<BoundQueryId> subquery{};
  std::optional<PhysicalIndexEquality> initial_equality{};
  OptionalBox<PhysicalAutomaticRange> range{};
  OptionalBox<PhysicalAutomaticIndexNode> completed{};
  SmallBitset selected_terms{};
};

struct VirtualTableCandidatePlan {
  OptionalBox<PhysicalVirtualTablePlan> plan{};
  SmallBitset selected_terms{};
};

using ReadAccessPayload =
    std::variant<std::monostate, RowIdCandidatePlan, RowIdRangeCandidatePlan, IndexCandidatePlan,
                 AutomaticCandidatePlan, VirtualTableCandidatePlan>;

// Hot trivially-copyable loop search header (56 bytes, <= 1 cache line).
// Dominance pruning, subset costing, path width, and join-order solving operate
// exclusively on WhereLoopHeader without touching cold access payloads.
struct WhereLoopHeader {
  static constexpr std::uint32_t kNoIndex = std::numeric_limits<std::uint32_t>::max();
  static constexpr std::uint32_t kNoPayload = std::numeric_limits<std::uint32_t>::max();

  static constexpr std::uint8_t kFlagCovering = 1U << 0U;
  static constexpr std::uint8_t kFlagShortcut = 1U << 1U;
  static constexpr std::uint8_t kFlagTransitive = 1U << 2U;
  static constexpr std::uint8_t kFlagSubsetHasIn = 1U << 3U;
  static constexpr std::uint8_t kFlagSubsetOverflow = 1U << 4U;
  static constexpr std::uint8_t kFlagSubsetReady = 1U << 5U;

  SourceMask prerequisites = 0U;
  std::uint64_t subset_term_mask = 0U;
  AccessPathCost cost{};
  std::uint32_t index_value = kNoIndex;
  std::uint32_t payload_index = kNoPayload;
  std::uint32_t sort_index = 0U;
  std::uint16_t equality_term_count = 0U;
  std::uint16_t range_bound_count = 0U;
  std::uint16_t subset_term_count = 0U;
  std::uint8_t source_position = 0U;
  PhysicalAccessKind kind = PhysicalAccessKind::SingleRow;
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  std::uint8_t flags = 0U;

  [[nodiscard]] bool covering() const noexcept { return (flags & kFlagCovering) != 0U; }
  [[nodiscard]] bool single_row_shortcut() const noexcept { return (flags & kFlagShortcut) != 0U; }
  [[nodiscard]] bool transitive() const noexcept { return (flags & kFlagTransitive) != 0U; }
  [[nodiscard]] bool subset_has_in_source() const noexcept {
    return (flags & kFlagSubsetHasIn) != 0U;
  }
  [[nodiscard]] bool subset_summary_overflow() const noexcept {
    return (flags & kFlagSubsetOverflow) != 0U;
  }
  [[nodiscard]] bool subset_summary_ready() const noexcept {
    return (flags & kFlagSubsetReady) != 0U;
  }
  [[nodiscard]] bool has_index() const noexcept { return index_value != kNoIndex; }
  [[nodiscard]] std::optional<IndexId> index() const noexcept {
    return has_index() ? std::optional{IndexId{index_value}} : std::nullopt;
  }
  [[nodiscard]] bool has_payload() const noexcept { return payload_index != kNoPayload; }

  void set_flag(std::uint8_t bit, bool value) noexcept {
    if (value) {
      flags |= bit;
    } else {
      flags &= static_cast<std::uint8_t>(~bit);
    }
  }

  void SetPublished(const AccessPathCandidate& c) noexcept {
    kind = c.kind;
    cost = c.cost;
    index_value = c.index.has_value() ? static_cast<std::uint32_t>(c.index->value) : kNoIndex;
    set_flag(kFlagCovering, c.covering);
    equality_term_count = static_cast<std::uint16_t>(c.equality_term_count);
    range_bound_count = static_cast<std::uint16_t>(c.range_bound_count);
  }

  [[nodiscard]] AccessPathCandidate Published() const noexcept {
    return AccessPathCandidate{
        .kind = kind,
        .cost = cost,
        .index = index(),
        .covering = covering(),
        .equality_term_count = equality_term_count,
        .range_bound_count = range_bound_count,
    };
  }
};
static_assert(std::is_trivially_copyable_v<WhereLoopHeader>);
static_assert(std::is_trivially_destructible_v<WhereLoopHeader>);
static_assert(sizeof(WhereLoopHeader) <= 64U);

struct WhereLoopColdPayload {
  ReadAccessPayload payload{};
  OptionalBox<PhysicalVirtualTablePlan> virtual_table{};
};

// Hot/Cold SoA storage for candidate WhereLoops.
// Hot headers live in a compact contiguous array (<= 64 B/entry); cold payloads are
// allocated only for accepted non-TableScan candidates and never shifted on pruning.
class WhereLoopTable final {
 public:
  compiler_detail::SmallVector<WhereLoopHeader, 4U> headers{};
  compiler_detail::SmallVector<WhereLoopColdPayload, 1U> payloads{};

  [[nodiscard]] std::size_t size() const noexcept { return headers.size(); }
  [[nodiscard]] bool empty() const noexcept { return headers.empty(); }

  void clear() noexcept {
    headers.clear();
    payloads.clear();
  }

  void clear_and_trim(std::size_t max_retained = 32U) noexcept {
    headers.clear_and_trim(max_retained);
    payloads.clear_and_trim(max_retained);
  }

  void reserve_headers(std::size_t count) { headers.reserve(count); }

  void TakeRecycledFrom(WhereLoopTable& pool) noexcept {
    if (pool.headers.capacity() > headers.capacity()) {
      headers = std::move(pool.headers);
      headers.clear();
    }
    if (pool.payloads.capacity() > payloads.capacity()) {
      payloads = std::move(pool.payloads);
      payloads.clear();
    }
  }

  void RecycleInto(WhereLoopTable& pool) noexcept {
    if (headers.capacity() > pool.headers.capacity()) {
      pool.headers = std::move(headers);
      pool.headers.clear_and_trim(32U);
    }
    if (payloads.capacity() > pool.payloads.capacity()) {
      pool.payloads = std::move(payloads);
      pool.payloads.clear_and_trim(32U);
    }
  }

  [[nodiscard]] const WhereLoopHeader& header(std::size_t i) const noexcept { return headers[i]; }
  [[nodiscard]] WhereLoopHeader& header(std::size_t i) noexcept { return headers[i]; }

  [[nodiscard]] const ReadAccessPayload& payload(std::size_t i) const noexcept {
    const std::uint32_t idx = headers[i].payload_index;
    return idx != WhereLoopHeader::kNoPayload ? payloads[idx].payload : EmptyPayload();
  }

  [[nodiscard]] ReadAccessPayload* payload_ptr(std::size_t i) noexcept {
    const std::uint32_t idx = headers[i].payload_index;
    return idx != WhereLoopHeader::kNoPayload ? &payloads[idx].payload : nullptr;
  }

  [[nodiscard]] const ReadAccessPayload* payload_ptr(std::size_t i) const noexcept {
    const std::uint32_t idx = headers[i].payload_index;
    return idx != WhereLoopHeader::kNoPayload ? &payloads[idx].payload : nullptr;
  }

  [[nodiscard]] OptionalBox<PhysicalVirtualTablePlan>& mutable_virtual_table(std::size_t i) {
    assert(headers[i].has_payload());
    return payloads[headers[i].payload_index].virtual_table;
  }

  [[nodiscard]] const OptionalBox<PhysicalVirtualTablePlan>& virtual_table(
      std::size_t i) const noexcept {
    const std::uint32_t idx = headers[i].payload_index;
    return idx != WhereLoopHeader::kNoPayload ? payloads[idx].virtual_table : EmptyVtab();
  }

  [[nodiscard]] std::uint32_t StorePayload(WhereLoopColdPayload p) {
    const auto idx = static_cast<std::uint32_t>(payloads.size());
    payloads.push_back(std::move(p));
    return idx;
  }

  template <typename T, typename... Args>
  [[nodiscard]] std::uint32_t EmplacePayload(Args&&... args) {
    const auto idx = static_cast<std::uint32_t>(payloads.size());
    auto& slot = payloads.emplace_back();
    slot.payload.emplace<T>(std::forward<Args>(args)...);
    return idx;
  }

 private:
  [[nodiscard]] static const ReadAccessPayload& EmptyPayload() noexcept {
    static const ReadAccessPayload kEmpty{};
    return kEmpty;
  }
  [[nodiscard]] static const OptionalBox<PhysicalVirtualTablePlan>& EmptyVtab() noexcept {
    static const OptionalBox<PhysicalVirtualTablePlan> kEmpty{};
    return kEmpty;
  }
};

[[nodiscard]] std::uint64_t DerivedTableRowSize(const CatalogTable& table) noexcept;

[[nodiscard]] bool IsNullLiteral(const BoundQueryView& bound_select, BoundExpressionId id) noexcept;

struct OptimizeFailure {};
static_assert(sizeof(OptimizeFailure) == 1U);
static_assert(std::is_trivially_copyable_v<OptimizeFailure>);
static_assert(std::is_trivially_destructible_v<OptimizeFailure>);

struct OptimizerErrorSlot {
  std::optional<OptimizerError> error{};
};

template <typename T>
using OptimizerExpected = std::expected<T, OptimizeFailure>;

[[nodiscard]] OptimizerError OptimizerFailure(OptimizerErrorCode code, std::string_view detail);

[[nodiscard]] OptimizerError InvariantFailure(std::string_view detail);

[[nodiscard]] OptimizeFailure RecordOptimizerFailure(OptimizerErrorSlot& slot,
                                                     OptimizerErrorCode code,
                                                     std::string_view detail);

[[nodiscard]] OptimizeFailure RecordOptimizerFailureOwned(OptimizerErrorSlot& slot,
                                                          OptimizerErrorCode code,
                                                          std::string detail);

[[nodiscard]] OptimizeFailure RecordOptimizerError(OptimizerErrorSlot& slot,
                                                   OptimizerError error) noexcept;

[[nodiscard]] OptimizeFailure RecordInvariantFailure(OptimizerErrorSlot& slot,
                                                     std::string_view detail);

[[nodiscard]] OptimizerError TakeRecordedOptimizerFailure(OptimizerErrorSlot& slot) noexcept;

[[nodiscard]] OptimizerErrorCode CurrentOptimizerErrorCode(const OptimizerErrorSlot& slot) noexcept;

template <typename T>
[[nodiscard]] T& AssumePresent(std::optional<T>& value) noexcept {
  if (!value.has_value()) {
    std::terminate();
  }
  return *value;
}

template <typename T>
[[nodiscard]] const T& AssumePresent(const std::optional<T>& value) noexcept {
  if (!value.has_value()) {
    std::terminate();
  }
  return *value;
}

template <typename Id>
[[nodiscard]] Id AssumePresent(CompactOptionalCatalogId<Id> value) noexcept {
  if (!value.has_value()) {
    std::terminate();
  }
  return *value;
}

template <typename Tag>
[[nodiscard]] BoundId<Tag> AssumePresent(CompactOptionalBoundId<Tag> value) noexcept {
  if (!value.has_value()) {
    std::terminate();
  }
  return *value;
}

[[nodiscard]] bool OrderingTermsEqual(const BoundOrderingTerm& left,
                                      const BoundOrderingTerm& right) noexcept;

}  // namespace modern_sqlite::optimizer_detail

#endif  // MODERN_SQLITE_SRC_OPTIMIZER_WHERE_LOOP_TYPES_INTERNAL_HPP_
