#ifndef MODERN_SQLITE_SRC_OPTIMIZER_PHYSICAL_PLAN_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_OPTIMIZER_PHYSICAL_PLAN_INTERNAL_HPP_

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

template <typename Bound>
[[nodiscard]] bool IsValidExpressionId(const Bound& bound, BoundExpressionId id) noexcept {
  return id.value() < bound.expressions().size();
}

template <typename Bound>
[[nodiscard]] BoundExpressionId TransparentPredicateId(const Bound& bound_select,
                                                       BoundExpressionId id) noexcept {
  while (IsValidExpressionId(bound_select, id)) {
    const BoundExpression& expression = bound_select.expression(id);
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
        alias != nullptr) {
      id = alias->target;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
        collate != nullptr) {
      id = collate->operand;
      continue;
    }
    if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&expression.payload);
        likelihood != nullptr && likelihood->probability.has_value()) {
      id = likelihood->operand;
      continue;
    }
    break;
  }
  return id;
}

template <typename Bound>
[[nodiscard]] BoundExpressionId TransparentRowIdOperandId(const Bound& bound_select,
                                                          BoundExpressionId id) noexcept {
  while (IsValidExpressionId(bound_select, id)) {
    const BoundExpression& expression = bound_select.expression(id);
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
        alias != nullptr) {
      id = alias->target;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
        collate != nullptr) {
      id = collate->operand;
      continue;
    }
    break;
  }
  return id;
}

template <typename Bound>
void CollectConjuncts(const Bound& bound_select, BoundExpressionId id,
                      std::vector<BoundExpressionId>* output) {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, id);
  if (IsValidExpressionId(bound_select, transparent)) {
    const BoundExpression& expression = bound_select.expression(transparent);
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
        binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
      CollectConjuncts(bound_select, binary->left, output);
      CollectConjuncts(bound_select, binary->right, output);
      return;
    }
  }
  output->push_back(id);
}

template <typename Bound>
[[nodiscard]] std::size_t CountConjuncts(const Bound& bound_select, BoundExpressionId id) noexcept {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, id);
  if (IsValidExpressionId(bound_select, transparent)) {
    const BoundExpression& expression = bound_select.expression(transparent);
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
        binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
      return CountConjuncts(bound_select, binary->left) +
             CountConjuncts(bound_select, binary->right);
    }
  }
  return 1;
}

template <typename Bound, typename Visitor>
[[nodiscard]] bool VisitConjuncts(const Bound& bound_select, BoundExpressionId id,
                                  Visitor* visitor) {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, id);
  if (IsValidExpressionId(bound_select, transparent)) {
    const BoundExpression& expression = bound_select.expression(transparent);
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
        binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
      return VisitConjuncts(bound_select, binary->left, visitor) &&
             VisitConjuncts(bound_select, binary->right, visitor);
    }
  }
  return (*visitor)(id);
}

[[nodiscard]] SqlTruthValue LogicalNot(SqlTruthValue value) noexcept;

[[nodiscard]] SqlTruthValue LogicalAnd(SqlTruthValue left, SqlTruthValue right) noexcept;

[[nodiscard]] SqlTruthValue LogicalOr(SqlTruthValue left, SqlTruthValue right) noexcept;

template <typename Bound>
[[nodiscard]] std::optional<SqlTruthValue> ConstantTruth(const Bound& bound_select,
                                                         BoundExpressionId id) noexcept {
  if (id.value() < bound_select.expressions().size()) [[likely]] {
    const auto& fast_payload = bound_select.expression(id).payload;
    if (std::holds_alternative<BoundComparisonExpression>(fast_payload) ||
        std::holds_alternative<BoundColumnExpression>(fast_payload) ||
        std::holds_alternative<BoundParameterExpression>(fast_payload)) [[likely]] {
      return std::nullopt;
    }
  }
  id = TransparentPredicateId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return std::nullopt;
  }
  const BoundExpression& expression = bound_select.expression(id);
  if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
      literal != nullptr) {
    return EvaluateSqlTruth(literal->value);
  }
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
      unary != nullptr && unary->operation == BoundUnaryOperation::LogicalNot) {
    const std::optional<SqlTruthValue> operand = ConstantTruth(bound_select, unary->operand);
    return operand.has_value() ? std::optional<SqlTruthValue>{LogicalNot(*operand)} : std::nullopt;
  }
  if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
      binary != nullptr) {
    const std::optional<SqlTruthValue> left = ConstantTruth(bound_select, binary->left);
    const std::optional<SqlTruthValue> right = ConstantTruth(bound_select, binary->right);
    if (binary->operation == BoundBinaryOperation::LogicalAnd) {
      if ((left.has_value() && *left == SqlTruthValue::False) ||
          (right.has_value() && *right == SqlTruthValue::False)) {
        return SqlTruthValue::False;
      }
      if (left.has_value() && right.has_value()) {
        return LogicalAnd(*left, *right);
      }
    }
    if (binary->operation == BoundBinaryOperation::LogicalOr && left.has_value() &&
        right.has_value()) {
      return LogicalOr(*left, *right);
    }
    return std::nullopt;
  }
  if (const auto* truth = std::get_if<BoundTruthTestExpression>(&expression.payload);
      truth != nullptr) {
    const std::optional<SqlTruthValue> operand = ConstantTruth(bound_select, truth->operand);
    if (!operand.has_value()) {
      return std::nullopt;
    }
    const bool expected = truth->expected == BoundTruthValue::True
                              ? *operand == SqlTruthValue::True
                              : *operand == SqlTruthValue::False;
    const bool result = truth->negated ? !expected : expected;
    return result ? SqlTruthValue::True : SqlTruthValue::False;
  }
  return std::nullopt;
}

template <typename Bound>
[[nodiscard]] const BoundSelect* BoundQueryOwnerOf(const Bound& bound_select) noexcept {
  if constexpr (requires { bound_select.owner().query_count(); }) {
    return &bound_select.owner();
  } else if constexpr (requires { bound_select.query_owner(); }) {
    return bound_select.query_owner();
  } else {
    return nullptr;
  }
}

template <typename Bound>
[[nodiscard]] auto CaptureLookup(const Bound& bound_select) noexcept {
  return [owner = BoundQueryOwnerOf(bound_select)](
             BoundQueryId query) -> std::optional<std::span<const BoundQueryCapture>> {
    if (owner != nullptr && query.value() < owner->query_count()) {
      return std::span<const BoundQueryCapture>{owner->query(query).captures};
    }
    return std::nullopt;
  };
}

template <typename Bound>
[[nodiscard]] bool IsCapturedSource(const Bound& bound_select, BoundSourceId source) noexcept {
  if constexpr (requires { bound_select.query().captures; }) {
    const auto& captures = bound_select.query().captures;
    if (captures.empty()) [[likely]] {
      return false;
    }
    for (const BoundQueryCapture& dependency : captures) {
      const auto* capture = std::get_if<BoundSourceCapture>(&dependency);
      if (capture != nullptr && capture->identity.source == source) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool ExpressionDependsOnSourceSlow(std::span<const BoundExpression> expressions,
                                                 std::span<const BoundSourceColumn> source_columns,
                                                 const BoundSelect* owner,
                                                 std::span<const BoundQueryCapture> captures,
                                                 BoundExpressionId id);

[[nodiscard]] std::optional<SourceMask> ExpressionSourceMaskSlow(
    std::span<const BoundExpression> expressions, std::span<const BoundSourceColumn> source_columns,
    const BoundSelect* owner, std::span<const BoundQueryCapture> captures,
    std::span<const BoundTableSource> sources, BoundExpressionId id);

[[nodiscard]] bool ExpressionIsDeterministicSlow(std::span<const BoundExpression> expressions,
                                                 std::span<const BoundScalarFunction> functions,
                                                 BoundExpressionId id);

template <typename Bound, typename Visitor>
[[nodiscard]] bool VisitExpressionSources(const Bound& bound_select, BoundExpressionId id,
                                          Visitor& visitor) {
  return binder_detail::VisitSourceOwners(bound_select.expressions(), bound_select.source_columns(),
                                          id, CaptureLookup(bound_select), visitor);
}

template <typename Bound>
[[nodiscard]] bool ExpressionDependsOnSource(const Bound& bound_select, BoundExpressionId id) {
  const auto expressions = bound_select.expressions();
  const auto columns = bound_select.source_columns();
  const auto leaf_depends = [&](BoundExpressionId leaf_id) noexcept -> std::optional<bool> {
    if (leaf_id.value() >= expressions.size()) [[unlikely]] {
      return true;
    }
    const BoundExpression& expr = expressions[leaf_id.value()];
    switch (BoundExpressionKindOf(expr)) {
      case BoundExpressionKind::Literal:
      case BoundExpressionKind::LiteralToken:
      case BoundExpressionKind::Parameter:
      case BoundExpressionKind::CurrentTime:
      case BoundExpressionKind::WindowCall:
        return false;
      case BoundExpressionKind::Column: {
        const auto* col = std::get_if<BoundColumnExpression>(&expr.payload);
        if (col == nullptr || col->column.value() >= columns.size()) [[unlikely]] {
          return true;
        }
        return !IsCapturedSource(bound_select, columns[col->column.value()].source);
      }
      case BoundExpressionKind::RowId: {
        const auto* rowid = std::get_if<BoundRowIdExpression>(&expr.payload);
        return rowid == nullptr || !IsCapturedSource(bound_select, rowid->source);
      }
      default:
        return std::nullopt;
    }
  };
  if (const auto direct = leaf_depends(id); direct.has_value()) {
    return *direct;
  }
  const BoundExpression& root = expressions[id.value()];
  if (BoundExpressionKindOf(root) == BoundExpressionKind::Comparison) [[likely]] {
    const auto& cmp = std::get<BoundComparisonExpression>(root.payload);
    const auto left = leaf_depends(cmp.left);
    if (left.has_value() && *left) {
      return true;
    }
    const auto right = leaf_depends(cmp.right);
    if (right.has_value() && *right) {
      return true;
    }
    if (left.has_value() && right.has_value()) {
      return false;
    }
  }
  const BoundSelect* const owner = BoundQueryOwnerOf(bound_select);
  std::span<const BoundQueryCapture> captures{};
  if constexpr (requires { bound_select.query().captures; }) {
    captures = bound_select.query().captures;
  }
  return ExpressionDependsOnSourceSlow(expressions, columns, owner, captures, id);
}

template <typename Bound>
[[nodiscard]] std::optional<SourceMask> ExpressionSourceMask(
    const Bound& bound_select, std::span<const BoundTableSource> sources, BoundExpressionId id) {
  const auto expressions = bound_select.expressions();
  const auto columns = bound_select.source_columns();
  enum class LeafMaskState : std::uint8_t { NotLeaf, Invalid, Valid };
  const auto leaf_mask = [&](BoundExpressionId leaf_id, SourceMask& out) noexcept -> LeafMaskState {
    if (leaf_id.value() >= expressions.size()) [[unlikely]] {
      return LeafMaskState::Invalid;
    }
    const BoundExpression& expr = expressions[leaf_id.value()];
    switch (BoundExpressionKindOf(expr)) {
      case BoundExpressionKind::Literal:
      case BoundExpressionKind::LiteralToken:
      case BoundExpressionKind::Parameter:
      case BoundExpressionKind::CurrentTime:
      case BoundExpressionKind::WindowCall:
        out = SourceMask{0};
        return LeafMaskState::Valid;
      case BoundExpressionKind::Column: {
        const auto* col = std::get_if<BoundColumnExpression>(&expr.payload);
        if (col == nullptr || col->column.value() >= columns.size()) [[unlikely]] {
          return LeafMaskState::Invalid;
        }
        const BoundSourceId source = columns[col->column.value()].source;
        if (IsCapturedSource(bound_select, source)) {
          out = SourceMask{0};
          return LeafMaskState::Valid;
        }
        const auto position = SourcePosition(sources, source);
        if (!position.has_value()) {
          return LeafMaskState::Invalid;
        }
        out = SourceBit(*position);
        return LeafMaskState::Valid;
      }
      case BoundExpressionKind::RowId: {
        const auto* rowid = std::get_if<BoundRowIdExpression>(&expr.payload);
        if (rowid == nullptr) [[unlikely]] {
          return LeafMaskState::Invalid;
        }
        const BoundSourceId source = rowid->source;
        if (IsCapturedSource(bound_select, source)) {
          out = SourceMask{0};
          return LeafMaskState::Valid;
        }
        const auto position = SourcePosition(sources, source);
        if (!position.has_value()) {
          return LeafMaskState::Invalid;
        }
        out = SourceBit(*position);
        return LeafMaskState::Valid;
      }
      default:
        return LeafMaskState::NotLeaf;
    }
  };
  SourceMask direct_mask = 0;
  const LeafMaskState direct = leaf_mask(id, direct_mask);
  if (direct == LeafMaskState::Valid) {
    return direct_mask;
  }
  if (direct == LeafMaskState::Invalid) {
    return std::nullopt;
  }
  const BoundExpression& root = expressions[id.value()];
  if (BoundExpressionKindOf(root) == BoundExpressionKind::Comparison) [[likely]] {
    const auto& cmp = std::get<BoundComparisonExpression>(root.payload);
    SourceMask left_mask = 0;
    SourceMask right_mask = 0;
    const LeafMaskState ls = leaf_mask(cmp.left, left_mask);
    const LeafMaskState rs = leaf_mask(cmp.right, right_mask);
    if (ls == LeafMaskState::Valid && rs == LeafMaskState::Valid) [[likely]] {
      return left_mask | right_mask;
    }
    if (ls == LeafMaskState::Invalid || rs == LeafMaskState::Invalid) {
      return std::nullopt;
    }
  }
  const BoundSelect* const owner = BoundQueryOwnerOf(bound_select);
  std::span<const BoundQueryCapture> captures{};
  if constexpr (requires { bound_select.query().captures; }) {
    captures = bound_select.query().captures;
  }
  return ExpressionSourceMaskSlow(expressions, columns, owner, captures, sources, id);
}

[[nodiscard]] LogEst PredicateTruthProbability(const BoundQueryView& bound,
                                               BoundExpressionId id) noexcept;

[[nodiscard]] bool SourceIsLeftOfRightJoin(std::span<const SourceJoinKind> joins,
                                           std::size_t position) noexcept;

[[nodiscard]] OptimizerExpected<void> ReduceNativeJoins(OptimizerErrorSlot& error_slot,
                                                        const BoundQueryView& bound,
                                                        const BoundSelectCore& core,
                                                        std::span<SourceJoinKind> joins);

[[nodiscard]] bool ConstraintCompatibleWithSource(const BoundSelectCore& core, std::size_t position,
                                                  std::span<const SourceJoinKind> joins,
                                                  const ReadPredicateTerm& term) noexcept;

[[nodiscard]] std::optional<LoopColumnReference> LoopColumnOf(const BoundQueryView& bound,
                                                              const BoundSelectCore& core,
                                                              BoundExpressionId expression);

[[nodiscard]] OptimizerExpected<void> PrepareLoopTerms(OptimizerErrorSlot& error_slot,
                                                       const BoundQueryView& bound,
                                                       const BoundSelectCore& core,
                                                       std::span<const SourceJoinKind> joins,
                                                       std::span<ReadPredicateTerm> terms);

[[nodiscard]] ReadPredicateTermList CollectLoopTerms(const BoundQueryView& bound,
                                                     const BoundSelectCore& core);

[[nodiscard]] OptimizerExpected<std::optional<InListConstraint>> BuildInListConstraintFromBoundIn(
    OptimizerErrorSlot* error_slot, const BoundQueryView& bound, const BoundSelectCore& core,
    LoopColumnReference column, const BoundInExpression& in);

template <typename Bound>
[[nodiscard]] bool ExpressionIsDeterministic(const Bound& bound_select, BoundExpressionId id) {
  const auto expressions = bound_select.expressions();
  if (id.value() >= expressions.size()) [[unlikely]] {
    return false;
  }
  switch (BoundExpressionKindOf(expressions[id.value()])) {
    case BoundExpressionKind::Literal:
    case BoundExpressionKind::LiteralToken:
    case BoundExpressionKind::Column:
    case BoundExpressionKind::RowId:
    case BoundExpressionKind::Parameter:
      return true;
    case BoundExpressionKind::AggregateCall:
    case BoundExpressionKind::WindowCall:
    case BoundExpressionKind::Subquery:
    case BoundExpressionKind::CurrentTime:
    case BoundExpressionKind::Raise:
      return false;
    default:
      return ExpressionIsDeterministicSlow(expressions, bound_select.functions(), id);
  }
}

template <typename Bound>
[[nodiscard]] bool IsStatementGuard(const Bound& bound_select, BoundExpressionId id) {
  return !ExpressionDependsOnSource(bound_select, id) &&
         ExpressionIsDeterministic(bound_select, id);
}

template <typename Bound>
[[nodiscard]] bool IsOrderingConstant(const Bound& bound_select, BoundExpressionId id) {
  bool has_source = false;
  auto visitor = [&](BoundSourceId) { has_source = true; };
  // Captures are stable for a WHERE invocation, not ORDER BY elimination.
  return VisitExpressionSources(bound_select, id, visitor) && !has_source &&
         ExpressionIsDeterministic(bound_select, id);
}

[[nodiscard]] bool CanFilterAutomaticIndex(const BoundQueryView& bound, const BoundSelectCore& core,
                                           std::span<const SourceJoinKind> joins,
                                           std::size_t position, const ReadPredicateTerm& term);

template <typename Bound>
[[nodiscard]] bool IsRowIdReference(const Bound& bound_select, const SourceInfo& source,
                                    BoundExpressionId id) noexcept {
  if (!source.rowid_eligible) {
    return false;
  }
  id = TransparentRowIdOperandId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return false;
  }
  const BoundExpression& expression = bound_select.expression(id);
  const auto identity = BoundSourceLeafIdentityOf(expression, bound_select.source_columns());
  return identity.has_value() && identity->source == source.id && identity->is_rowid();
}

template <typename Bound>
[[nodiscard]] std::optional<BoundExpressionId> RowIdEqualityKey(const Bound& bound_select,
                                                                const SourceInfo& source,
                                                                BoundExpressionId predicate) {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, predicate);
  if (!IsValidExpressionId(bound_select, transparent)) {
    return std::nullopt;
  }
  const auto* comparison =
      std::get_if<BoundComparisonExpression>(&bound_select.expression(transparent).payload);
  if (comparison == nullptr || (comparison->comparison != SqlComparison::Equal &&
                                comparison->comparison != SqlComparison::Is)) {
    return std::nullopt;
  }
  const bool left_rowid = IsRowIdReference(bound_select, source, comparison->left);
  const bool right_rowid = IsRowIdReference(bound_select, source, comparison->right);
  if (left_rowid == right_rowid) {
    return std::nullopt;
  }
  return left_rowid ? comparison->right : comparison->left;
}

template <typename Bound>
[[nodiscard]] std::optional<BoundExpressionId> RowIdLookupKey(const Bound& bound_select,
                                                              const SourceInfo& source,
                                                              BoundExpressionId predicate) {
  const auto key = RowIdEqualityKey(bound_select, source, predicate);
  if (!key.has_value() || ExpressionDependsOnSource(bound_select, *key)) {
    return std::nullopt;
  }
  return key;
}

[[nodiscard]] SourceInfo ResolveTableSource(const BoundQueryView& bound_select,
                                            const BoundTableSource& source);

[[nodiscard]] SourceInfo ResolveCoreSource(const BoundQueryView& bound_select,
                                           std::size_t core_index);

[[nodiscard]] bool IsAdvancedLogicalPlan(const LogicalQueryView& logical_plan);

[[nodiscard]] bool UsesUnionLimitOne(const BoundQueryView& bound_select,
                                     std::size_t compound_index);
[[nodiscard]] bool UsesEphemeralSetCompound(const BoundQueryView& bound_select) noexcept;

[[nodiscard]] std::optional<std::size_t> OrderedUnionLimitOneCoreStart(
    const BoundQueryView& bound_select, bool set_then_order);

[[nodiscard]] bool UsesOrderedUnionAllRuntimeLimit(const BoundQueryView& bound_select,
                                                   bool set_then_order);

[[nodiscard]] const LogicalOrderNode* LogicalOrderOf(const LogicalQueryView& logical_plan) noexcept;

template <typename Bound>
[[nodiscard]] PredicateAnalysis AnalyzePredicate(const Bound& bound_select,
                                                 const SourceInfo& source,
                                                 std::optional<BoundExpressionId> where) {
  PredicateAnalysis analysis;
  if (!where.has_value()) {
    return analysis;
  }

  std::vector<BoundExpressionId> terms;
  terms.reserve(CountConjuncts(bound_select, *where));
  CollectConjuncts(bound_select, *where, &terms);

  if (source.single_row) {
    analysis.guards.reserve(terms.size());
    for (const BoundExpressionId term : terms) {
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
      if (truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      analysis.guards.push_back(term);
    }
    return analysis;
  }

  std::size_t guard_count = 0;
  std::size_t unknown_count = 0;
  for (const BoundExpressionId term : terms) {
    const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
    if (truth.has_value() && *truth == SqlTruthValue::True) {
      continue;
    }
    if (IsStatementGuard(bound_select, term)) {
      ++guard_count;
    } else {
      ++unknown_count;
    }
  }

  std::optional<std::size_t> selected_term;
  std::optional<std::size_t> lower_term;
  std::optional<std::size_t> upper_term;
  if (source.rowid_eligible) {
    for (std::size_t index = 0; index < terms.size(); ++index) {
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
      if (truth.has_value() || IsStatementGuard(bound_select, terms[index])) {
        continue;
      }
      const std::optional<BoundExpressionId> key =
          RowIdLookupKey(bound_select, source, terms[index]);
      if (key.has_value()) {
        selected_term = index;
        analysis.rowid_key = *key;
        --unknown_count;
        break;
      }
    }
    if (!selected_term.has_value()) {
      const auto is_numeric_affinity = [](TypeAffinity aff) noexcept {
        return aff == TypeAffinity::Integer || aff == TypeAffinity::Numeric;
      };
      for (std::size_t index = 0; index < terms.size(); ++index) {
        const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
        if (truth.has_value() || IsStatementGuard(bound_select, terms[index])) {
          continue;
        }
        const BoundExpressionId transparent = TransparentPredicateId(bound_select, terms[index]);
        if (!IsValidExpressionId(bound_select, transparent)) {
          continue;
        }
        const auto& payload = bound_select.expression(transparent).payload;
        if (const auto* cmp = std::get_if<BoundComparisonExpression>(&payload); cmp != nullptr) {
          if (!is_numeric_affinity(cmp->affinity)) {
            continue;
          }
          const bool left_rowid = IsRowIdReference(bound_select, source, cmp->left);
          const bool right_rowid = IsRowIdReference(bound_select, source, cmp->right);
          if (left_rowid == right_rowid) {
            continue;
          }
          const BoundExpressionId rhs = left_rowid ? cmp->right : cmp->left;
          if (ExpressionDependsOnSource(bound_select, rhs) ||
              !ExpressionIsDeterministic(bound_select, rhs)) {
            continue;
          }
          SqlComparison op = cmp->comparison;
          if (right_rowid) {
            switch (op) {
              case SqlComparison::Less:
                op = SqlComparison::Greater;
                break;
              case SqlComparison::LessEqual:
                op = SqlComparison::GreaterEqual;
                break;
              case SqlComparison::Greater:
                op = SqlComparison::Less;
                break;
              case SqlComparison::GreaterEqual:
                op = SqlComparison::LessEqual;
                break;
              default:
                continue;
            }
          }
          if ((op == SqlComparison::Greater || op == SqlComparison::GreaterEqual) &&
              !analysis.rowid_lower.has_value()) {
            analysis.rowid_lower = PhysicalRangeBound{
                .key = rhs,
                .predicate = terms[index],
                .conjunct_position = index,
                .origin = PhysicalPredicateOrigin::Where,
                .inclusive = (op == SqlComparison::GreaterEqual),
            };
            lower_term = index;
            --unknown_count;
          } else if ((op == SqlComparison::Less || op == SqlComparison::LessEqual) &&
                     !analysis.rowid_upper.has_value()) {
            analysis.rowid_upper = PhysicalRangeBound{
                .key = rhs,
                .predicate = terms[index],
                .conjunct_position = index,
                .origin = PhysicalPredicateOrigin::Where,
                .inclusive = (op == SqlComparison::LessEqual),
            };
            upper_term = index;
            --unknown_count;
          }
        } else if (const auto* between = std::get_if<BoundBetweenExpression>(&payload);
                   between != nullptr && !between->negated && !analysis.rowid_lower.has_value() &&
                   !analysis.rowid_upper.has_value() &&
                   is_numeric_affinity(between->low_affinity) &&
                   is_numeric_affinity(between->high_affinity) &&
                   IsRowIdReference(bound_select, source, between->operand) &&
                   !ExpressionDependsOnSource(bound_select, between->low) &&
                   !ExpressionDependsOnSource(bound_select, between->high) &&
                   ExpressionIsDeterministic(bound_select, between->low) &&
                   ExpressionIsDeterministic(bound_select, between->high)) {
          analysis.rowid_lower = PhysicalRangeBound{
              .key = between->low,
              .predicate = terms[index],
              .conjunct_position = index,
              .origin = PhysicalPredicateOrigin::Where,
              .inclusive = true,
          };
          analysis.rowid_upper = PhysicalRangeBound{
              .key = between->high,
              .predicate = terms[index],
              .conjunct_position = index,
              .origin = PhysicalPredicateOrigin::Where,
              .inclusive = true,
          };
          lower_term = index;
          upper_term = index;
          --unknown_count;
        }
      }
    }
  }
  const auto is_consumed = [&](std::size_t index) noexcept {
    return (selected_term.has_value() && index == *selected_term) ||
           (lower_term.has_value() && index == *lower_term) ||
           (upper_term.has_value() && index == *upper_term);
  };

  if (guard_count > 0U && unknown_count > 0U) {
    analysis.guards.reserve(guard_count);
    std::size_t residual_write = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
      if (const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
          truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      if (IsStatementGuard(bound_select, terms[index])) {
        analysis.guards.push_back(terms[index]);
      } else if (!is_consumed(index)) {
        terms[residual_write++] = terms[index];
      }
    }
    terms.erase(terms.begin() + static_cast<std::ptrdiff_t>(residual_write), terms.end());
    analysis.residuals = std::move(terms);
  } else if (guard_count > 0U) {
    std::size_t guard_write = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
      if (const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
          truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      if (IsStatementGuard(bound_select, terms[index])) {
        terms[guard_write++] = terms[index];
      }
    }
    terms.erase(terms.begin() + static_cast<std::ptrdiff_t>(guard_write), terms.end());
    analysis.guards = std::move(terms);
  } else if (unknown_count > 0U) {
    std::size_t residual_write = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
      if ((truth.has_value() && *truth == SqlTruthValue::True) || is_consumed(index)) {
        continue;
      }
      terms[residual_write++] = terms[index];
    }
    terms.erase(terms.begin() + static_cast<std::ptrdiff_t>(residual_write), terms.end());
    analysis.residuals = std::move(terms);
  }
  return analysis;
}

[[nodiscard]] ReadPredicateAnalysis AnalyzeReadPredicate(const BoundQueryView& bound_select,
                                                         const SourceInfo& source,
                                                         std::optional<BoundExpressionId> where);

[[nodiscard]] std::uint64_t DerivedIndexRowSize(const CatalogSnapshot& catalog,
                                                const CatalogIndex& index) noexcept;

[[nodiscard]] bool IsSupportedIndexShape(const BoundQueryView& bound_select,
                                         const CatalogTable& table,
                                         const CatalogIndex& index) noexcept;

struct PartialIndexImplicationContext {
  std::span<const BoundExpression> expressions{};
  std::span<const BoundSourceColumn> source_columns{};
  std::span<const BoundCollation> collations{};
  std::span<const BoundScalarFunction> scalar_functions{};
  const CatalogSnapshot* catalog = nullptr;
  BoundSourceId source_id{0};
  TableId table_id{};
};

[[nodiscard]] bool PartialIndexImpliedByTerms(const BoundQueryView& bound,
                                              const BoundSelectCore& core, std::size_t position,
                                              std::span<const SourceJoinKind> joins,
                                              std::span<const ReadPredicateTerm> terms,
                                              const CatalogIndex& index);

[[nodiscard]] bool PartialIndexImpliedByExpression(const PartialIndexImplicationContext& ctx,
                                                   std::optional<BoundExpressionId> where,
                                                   const CatalogIndex& index);

[[nodiscard]] SqlComparison ReverseComparison(SqlComparison comparison) noexcept;

enum class IndexConstraintKind : std::uint8_t {
  Equality,
  Lower,
  Upper,
  Between,
  LikePrefix,
  InList,
};

struct IndexConstraintMatch {
  IndexConstraintKind kind = IndexConstraintKind::Equality;
  BoundExpressionId key{0};
  BoundExpressionId upper_key{0};
  BoundExpressionId predicate{0};
  std::size_t conjunct_position = 0;
  bool inclusive = false;
  bool reject_null = true;
  std::string_view lower_text{};
  std::string_view upper_text{};
  OptionalBox<PhysicalInKeySource> in_source{};
};

[[nodiscard]] std::uint64_t EstimateSubqueryRows(const BoundQueryView& bound_select,
                                                 BoundQueryId subquery_id) noexcept;

[[nodiscard]] LogEst EstimateInKeyCountLogEst(const BoundQueryView& bound_select,
                                              const PhysicalInKeySource& in_source) noexcept;

[[nodiscard]] inline bool IndexHasInSource(const IndexCandidateNode& node) noexcept {
  return std::ranges::any_of(node.equalities, [](const PhysicalIndexEquality& equality) noexcept {
    return equality.in_source.has_value();
  });
}

struct RequiredSourceValues {
  SmallBitset columns{};
  bool rowid = false;
};

[[nodiscard]] RequiredSourceValues DiscoverRequiredSourceValues(
    const BoundQueryView& bound_select, BoundSourceId source_id, const CatalogTable& table,
    std::span<const ReadPredicateTerm> predicates, const SmallBitset& selected_terms,
    const BoundSelectCore* select_core);

[[nodiscard]] RequiredSourceValues DiscoverRequiredSubqueryValues(
    const BoundQueryView& bound_select, const BoundTableSource& source,
    std::span<const ReadPredicateTerm> predicates, const SmallBitset& selected_terms,
    const BoundSelectCore* select_core);

[[nodiscard]] bool IsCoveringIndex(
    const BoundQueryView& bound_select, BoundSourceId source_id, const CatalogTable& table,
    const CatalogIndex& index, std::span<const ReadPredicateTerm> predicates,
    const SmallBitset& selected_terms, const BoundSelectCore* select_core = nullptr,
    std::vector<PhysicalCoveringIndexExpression>* covering_expressions = nullptr,
    bool allow_expr_substitution = true,
    const RequiredSourceValues* precomputed_required = nullptr);

[[nodiscard]] bool BoundExpressionMatchesIndexExpression(const BoundQueryView& bound,
                                                         BoundSourceId source_id, TableId table_id,
                                                         const SchemaExpression& schema_expr,
                                                         BoundExpressionId bound_id,
                                                         bool strip_outer_collate = true);

[[nodiscard]] TypeAffinity IndexTermAffinity(const CatalogSnapshot& catalog,
                                             const CatalogTable& table,
                                             const CatalogIndexTerm& term) noexcept;

struct LoopConstraintMatch {
  IndexConstraintMatch constraint{};
  std::size_t term = 0;
  SourceMask prerequisites = 0;
  bool transitive = false;
};

[[nodiscard]] std::vector<LoopConstraintMatch> CollectExpressionIndexMatches(
    const BoundQueryView& bound, const BoundSelectCore& core, std::span<const SourceJoinKind> joins,
    std::span<const ReadPredicateTerm> terms, std::size_t source_position,
    const CatalogIndexTerm& index_term, SourceMask available);

[[nodiscard]] LogEst DefaultPrefixLogEst(std::size_t equality_count) noexcept;

[[nodiscard]] std::uint64_t IndexCardinality(const CatalogIndex& index,
                                             std::uint64_t table_rows) noexcept;

[[nodiscard]] AccessPathCost ScanCost(std::uint64_t rows) noexcept;

[[nodiscard]] AccessPathCost RowIdCost(std::uint64_t rows, bool shortcut = false) noexcept;

[[nodiscard]] bool IsOneRowIndexLookup(const BoundQueryView& bound_select,
                                       const IndexCandidateNode& node) noexcept;

struct IndexCostContext {
  std::uint64_t index_rows = 0U;
  LogEst index_rows_log = 0;
  LogEst width_cost = 0;
};

[[nodiscard]] IndexCostContext MakeIndexCostContext(const CatalogSnapshot& catalog,
                                                    const CatalogIndex& index,
                                                    const SourceInfo& source) noexcept;

[[nodiscard]] AccessPathCandidate PublishIndexCandidateWithContext(
    const BoundQueryView& bound_select, const CatalogIndex& index, const IndexCostContext& ctx,
    const IndexCandidatePlan& plan, bool allow_shortcut = false,
    std::optional<LogEst> output_estimate = std::nullopt) noexcept;

[[nodiscard]] AccessPathCandidate PublishIndexCandidate(
    const BoundQueryView& bound_select, const SourceInfo& source, const IndexCandidatePlan& plan,
    bool allow_shortcut = false, std::optional<LogEst> output_estimate = std::nullopt) noexcept;

[[nodiscard]] bool PreferCandidate(const AccessPathCandidate& candidate,
                                   const AccessPathCandidate& selected) noexcept;

template <typename Visitor>
void VisitPayloadTerms(const ReadAccessPayload& payload, Visitor&& visitor) {
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&payload)) {
    visitor(rowid->selected_term);
  } else if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&payload)) {
    range->selected_terms.ForEachSet(visitor);
  } else if (const auto* index = std::get_if<IndexCandidatePlan>(&payload)) {
    index->selected_terms.ForEachSet(visitor);
  } else if (const auto* automatic = std::get_if<AutomaticCandidatePlan>(&payload)) {
    automatic->selected_terms.ForEachSet(visitor);
  } else if (const auto* vtab = std::get_if<VirtualTableCandidatePlan>(&payload)) {
    vtab->selected_terms.ForEachSet(visitor);
  }
}

[[nodiscard]] bool PayloadUsesTerm(const ReadAccessPayload& payload, std::size_t term) noexcept;

struct WhereLoopId {
  std::uint16_t value = 0U;
};

[[nodiscard]] bool LoopUsesTerm(const WhereLoopTable& loops, WhereLoopId loop,
                                std::size_t term) noexcept;

[[nodiscard]] std::size_t LoopTermCount(const WhereLoopHeader& header) noexcept;

struct WhereLoopState {
  std::array<std::uint16_t, kMaximumSelectSources> selected{};
  std::array<SourceJoinKind, kMaximumSelectSources> effective_joins{};
  std::size_t level_count = 0;
  LogEst output_log_est = 0;
  bool search_limited = false;
  std::uint8_t ordered_prefix = 0;
  SourceMask reverse_mask = 0;
  SourceMask null_order_mask = 0;
  bool star_used = false;
  bool ordered_inner_loop = false;

  [[nodiscard]] std::span<const SourceJoinKind> JoinKinds(std::size_t count) const noexcept {
    return std::span{effective_joins}.first(count);
  }
};

struct WhereLoopPlan : WhereLoopState {
  WhereLoopTable loops{};
};

enum class WhereLoopAcceptStatus : std::uint8_t {
  BudgetExhausted,
  Dominated,
  Accepted,
};

struct WhereLoopAcceptance {
  WhereLoopAcceptStatus status = WhereLoopAcceptStatus::Dominated;
  std::size_t slot = 0U;
};

// Hot-header dominance check & budget accounting. Distinguishes budget exhaustion from
// dominance rejection so subsequent join sources that receive fresh budget increments
// continue accepting candidates cleanly even after plan.search_limited becomes true.
[[nodiscard]] WhereLoopAcceptance TryAcceptWhereLoop(WhereLoopState& plan,
                                                     const WhereLoopTable& loops,
                                                     WhereLoopHeader& candidate,
                                                     const IndexCandidatePlan* candidate_index,
                                                     std::size_t& budget);

void CommitWhereLoop(WhereLoopTable& loops, std::size_t slot, const WhereLoopHeader& candidate);

[[nodiscard]] bool InsertWhereLoopHeaderOnly(WhereLoopState& plan, WhereLoopTable& loops,
                                             WhereLoopHeader candidate, std::size_t& budget);

[[nodiscard]] bool InsertWhereLoopPayload(WhereLoopState& plan, WhereLoopTable& loops,
                                          WhereLoopHeader candidate, WhereLoopColdPayload&& payload,
                                          std::size_t& budget);

[[nodiscard]] bool InsertWhereLoopIndexCopy(WhereLoopState& plan, WhereLoopTable& loops,
                                            WhereLoopHeader candidate,
                                            const IndexCandidatePlan& index_plan,
                                            std::size_t& budget);

template <typename T, typename... Args>
[[nodiscard]] bool InsertWhereLoopEmplace(WhereLoopState& plan, WhereLoopTable& loops,
                                          WhereLoopHeader candidate, std::size_t& budget,
                                          Args&&... args) {
  const IndexCandidatePlan* idx_plan = nullptr;
  if constexpr (std::is_same_v<T, IndexCandidatePlan> && sizeof...(Args) == 1U) {
    const auto first_addr = [](const IndexCandidatePlan& v) noexcept { return &v; };
    idx_plan = first_addr(args...);
  }
  const WhereLoopAcceptance accepted = TryAcceptWhereLoop(plan, loops, candidate, idx_plan, budget);
  if (accepted.status == WhereLoopAcceptStatus::BudgetExhausted) {
    return false;
  }
  if (accepted.status == WhereLoopAcceptStatus::Dominated) {
    return true;
  }
  if (accepted.slot < loops.headers.size() && loops.headers[accepted.slot].has_payload()) {
    const std::uint32_t reuse_idx = loops.headers[accepted.slot].payload_index;
    WhereLoopColdPayload& dst = loops.payloads[reuse_idx];
    dst.virtual_table.reset();
    dst.payload.emplace<T>(std::forward<Args>(args)...);
    candidate.payload_index = reuse_idx;
  } else {
    candidate.payload_index = loops.EmplacePayload<T>(std::forward<Args>(args)...);
  }
  CommitWhereLoop(loops, accepted.slot, candidate);
  return true;
}

[[nodiscard]] bool IsJoinBarrier(SourceJoinKind join) noexcept;

[[nodiscard]] std::size_t ComputePathWidth(WhereLoopState& plan, WhereLoopTable& loops,
                                           const BoundSelectCore& core);

[[nodiscard]] bool LoopIsNoBetter(const BoundQueryView& bound, const WhereLoopHeader& candidate,
                                  const WhereLoopHeader& baseline) noexcept;

[[nodiscard]] bool IndexAffinityMatches(TypeAffinity comparison, TypeAffinity column) noexcept;

[[nodiscard]] TypeAffinity IndexProbeAffinity(const BoundQueryView& bound, BoundExpressionId key,
                                              TypeAffinity column) noexcept;

[[nodiscard]] bool IsSmallIntegerKey(const BoundQueryView& bound, BoundExpressionId key);

[[nodiscard]] bool HasMinMaxOrder(const BoundQueryView& bound, const BoundSelectCore& core);

[[nodiscard]] bool RequestsInputDistinct(const BoundQueryView& bound, const BoundSelectCore& core,
                                         std::size_t ordered_terms) noexcept;

struct CoreOrderRequest {
  std::span<const BoundOrderingTerm> terms;
  // An inherited coroutine row bound is not a syntactic LIMIT for path costing.
  const BoundLimit* syntax_limit;
  bool block_producer;
};

struct NonjoinedCoreAccessAnalysis {
  std::size_t core_index = 0;
  SourceInfo source{};
  ReadPredicateAnalysis predicates{};
  WhereLoopTable access_candidates{};
  std::size_t selected_access = 0;
  SmallBitset selected_terms{};
  std::vector<BoundExpressionId> residuals{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  std::uint32_t ordered_prefix = 0;
  LogEst output_log_est = 0;
  bool search_limited = false;
  // These buffers remain stable when ownership moves into the published nodes.
  std::span<const BoundExpressionId> published_guards{};
  std::span<const BoundExpressionId> published_residuals{};
  std::span<const PhysicalIndexEquality> published_equalities{};
  std::span<const PhysicalCoveringIndexExpression> published_covering_expressions{};
};

[[nodiscard]] OptimizerExpected<void> AnalyzeNonjoinedCoreAccessInto(
    OptimizerErrorSlot& error_slot, NonjoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound_select, std::size_t core_index, OptimizerOptions options = {},
    LogEst outer_loops = 0, std::optional<CoreOrderRequest> order = std::nullopt,
    WhereLoopTable* recycled_loops = nullptr);

[[nodiscard]] PhysicalCoreAccessPlan PublishCoreAccessPlan(
    const NonjoinedCoreAccessAnalysis& analysis, bool publish_candidates = true);

[[nodiscard]] PhysicalNodePayload BuildNonjoinedAccessLeaf(
    const NonjoinedCoreAccessAnalysis& analysis);

struct JoinedCoreAccessAnalysis {
  std::size_t core_index = 0;
  ReadPredicateTermList terms{};
  WhereLoopPlan plan{};
};

[[nodiscard]] OptimizerExpected<void> AnalyzeJoinedCoreAccessInto(
    OptimizerErrorSlot& error_slot, JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    std::size_t core_index, OptimizerOptions options, LogEst outer_loops = 0,
    std::optional<CoreOrderRequest> order = std::nullopt, WhereLoopTable* recycled_loops = nullptr);

struct PhysicalPlanPool {
  std::vector<PhysicalIndexEquality> index_equalities{};
  std::array<std::vector<PhysicalJoinPredicatePlacement>, 4U> join_predicates{};
  std::size_t join_predicates_count = 0U;
  std::vector<BoundExpressionId> filter_predicates{};
  std::vector<BoundSourceId> filter_sources{};
  std::vector<LogicalOrderValue> order_key_values{};
  std::vector<LogicalOrderValue> order_payload_values{};
  std::vector<SortOutputField> order_output_fields{};
  std::array<std::vector<BoundOrderingTerm>, 2U> order_terms{};
  std::size_t order_terms_count = 0U;
  std::vector<BoundSourceId> source_order{};

  template <typename T, std::size_t I = 0U>
  static consteval std::size_t PayloadIndexOf() noexcept {
    using Payload = decltype(PhysicalNode::payload);
    if constexpr (I >= std::variant_size_v<Payload>) {
      return std::variant_size_v<Payload>;
    } else if constexpr (std::is_same_v<T, std::variant_alternative_t<I, Payload>>) {
      return I;
    } else {
      return PayloadIndexOf<T, I + 1U>();
    }
  }

  void HarvestQuery(PhysicalQueryPlan& query) noexcept {
    constexpr std::size_t kIndexScanIdx = PayloadIndexOf<PhysicalIndexScanNode>();
    constexpr std::size_t kJoinIdx = PayloadIndexOf<PhysicalNestedLoopJoinNode>();
    constexpr std::size_t kFilterIdx = PayloadIndexOf<PhysicalFilterNode>();
    constexpr std::size_t kAdvOrderIdx = PayloadIndexOf<PhysicalAdvancedOrderNode>();
    const bool need_node_harvest =
        index_equalities.capacity() == 0U || join_predicates_count < join_predicates.size() ||
        filter_predicates.capacity() == 0U || filter_sources.capacity() == 0U ||
        order_terms_count < order_terms.size();
    if (need_node_harvest) {
      for (PhysicalNode& node : query.nodes) {
        switch (node.payload.index()) {
          case kIndexScanIdx: {
            auto& idx = *std::get_if<kIndexScanIdx>(&node.payload);
            if (index_equalities.capacity() == 0U && idx.equalities.capacity() > 0U &&
                idx.equalities.capacity() <= 8U) {
              idx.equalities.clear();
              index_equalities = std::move(idx.equalities);
            }
            break;
          }
          case kJoinIdx: {
            auto& join = *std::get_if<kJoinIdx>(&node.payload);
            if (join_predicates_count < join_predicates.size() && join.predicates.capacity() > 0U &&
                join.predicates.capacity() <= 16U) {
              join.predicates.clear();
              join_predicates[join_predicates_count++] = std::move(join.predicates);
            }
            break;
          }
          case kFilterIdx: {
            auto& filt = *std::get_if<kFilterIdx>(&node.payload);
            if (filter_predicates.capacity() == 0U && filt.predicates.capacity() > 0U &&
                filt.predicates.capacity() <= 16U) {
              filt.predicates.clear();
              filter_predicates = std::move(filt.predicates);
            }
            if (filter_sources.capacity() == 0U && filt.predicate_sources.capacity() > 0U &&
                filt.predicate_sources.capacity() <= 16U) {
              filt.predicate_sources.clear();
              filter_sources = std::move(filt.predicate_sources);
            }
            break;
          }
          case kAdvOrderIdx: {
            auto& adv = *std::get_if<kAdvOrderIdx>(&node.payload);
            if (order_terms_count < order_terms.size() && adv.terms.capacity() > 0U &&
                adv.terms.capacity() <= 16U) {
              adv.terms.clear();
              order_terms[order_terms_count++] = std::move(adv.terms);
            }
            break;
          }
          default:
            break;
        }
      }
    }
    if (!query.core_orders.empty()) {
      PhysicalCoreOrderPlan& first = query.core_orders.front();
      if (order_key_values.capacity() == 0U && first.layout.key_values.capacity() > 0U &&
          first.layout.key_values.capacity() <= 16U) {
        first.layout.key_values.clear();
        order_key_values = std::move(first.layout.key_values);
      }
      if (order_payload_values.capacity() == 0U && first.layout.payload_values.capacity() > 0U &&
          first.layout.payload_values.capacity() <= 32U) {
        first.layout.payload_values.clear();
        order_payload_values = std::move(first.layout.payload_values);
      }
      if (order_output_fields.capacity() == 0U && first.layout.output_fields.capacity() > 0U &&
          first.layout.output_fields.capacity() <= 32U) {
        first.layout.output_fields.clear();
        order_output_fields = std::move(first.layout.output_fields);
      }
      if (order_terms_count < order_terms.size() && first.terms.capacity() > 0U &&
          first.terms.capacity() <= 16U) {
        first.terms.clear();
        order_terms[order_terms_count++] = std::move(first.terms);
      }
    }
    if (query.root_core_access.has_value()) {
      auto& first_src = query.root_core_access->source_order;
      if (source_order.capacity() == 0U && first_src.capacity() > 0U &&
          first_src.capacity() <= 16U) {
        first_src.clear();
        source_order = std::move(first_src);
      }
    } else if (!query.core_accesses.empty()) {
      auto& first_src = query.core_accesses.front().source_order;
      if (source_order.capacity() == 0U && first_src.capacity() > 0U &&
          first_src.capacity() <= 16U) {
        first_src.clear();
        source_order = std::move(first_src);
      }
    }
  }

  [[nodiscard]] std::vector<PhysicalJoinPredicatePlacement> TakeJoinPredicates() noexcept {
    if (join_predicates_count == 0U) {
      return {};
    }
    std::vector<PhysicalJoinPredicatePlacement> out =
        std::move(join_predicates[--join_predicates_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<BoundOrderingTerm> TakeOrderTerms() noexcept {
    if (order_terms_count == 0U) {
      return {};
    }
    std::vector<BoundOrderingTerm> out = std::move(order_terms[--order_terms_count]);
    out.clear();
    return out;
  }
};

[[nodiscard]] PhysicalCoreAccessPlan PublishJoinedCoreAccessPlan(
    const JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    PhysicalPlanPool* pool = nullptr);

[[nodiscard]] OptimizerExpected<PhysicalNodePayload> BuildJoinedAccessLeaf(
    OptimizerErrorSlot& error_slot, const JoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound, BoundSourceId source_id);

[[nodiscard]] OptimizerExpected<PhysicalNodePayload> TakeJoinedAccessLeaf(
    OptimizerErrorSlot& error_slot, JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    BoundSourceId source_id, PhysicalPlanPool* pool = nullptr);

[[nodiscard]] std::vector<PhysicalJoinPredicatePlacement> PublishJoinedPredicates(
    const JoinedCoreAccessAnalysis& analysis, BoundSourceId owner,
    PhysicalPlanPool* pool = nullptr);

[[nodiscard]] OptimizerExpected<PhysicalFilterNode> PublishJoinedFilter(
    OptimizerErrorSlot& error_slot, const JoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound, PhysicalNodeId input, PhysicalPlanPool* pool = nullptr);

[[nodiscard]] bool MatchesJoinedAccess(const PhysicalNode& actual,
                                       const PhysicalNodePayload& expected);

[[nodiscard]] bool MatchesNonjoinedAccess(const PhysicalNode& actual,
                                          const PhysicalNodePayload& expected);

[[nodiscard]] bool MatchesIndexScan(
    const PhysicalIndexScanNode& actual, const IndexCandidateNode& expected, std::size_t core_index,
    PhysicalScanDirection direction, std::span<const PhysicalIndexEquality> equalities,
    std::span<const PhysicalCoveringIndexExpression> covering_expressions) noexcept;

struct AggregateCorePlan {
  bool joined = false;
  SourceInfo source{};
  ReadPredicateAnalysis predicates{};
  WhereLoopTable access_candidates{};
  std::optional<std::size_t> selected_access{};
  std::vector<BoundExpressionId> residuals{};
  PhysicalAggregateStrategy strategy = PhysicalAggregateStrategy::Global;
  std::optional<PhysicalMinMaxPlan> min_max{};
  std::vector<PhysicalGroupingOrderTerm> grouping_order{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  bool at_most_one_row = false;
  bool order_satisfied = false;
  LogEst output_log_est = 0;
  bool search_limited = false;
};

[[nodiscard]] OptimizerExpected<void> BuildAggregateCorePlanInto(
    OptimizerErrorSlot& error_slot, AggregateCorePlan& plan, const BoundQueryView& bound_select,
    std::size_t core_index, OptimizerOptions options = {}, LogEst outer_loops = 0,
    std::optional<CoreOrderRequest> order = std::nullopt, WhereLoopTable* recycled_loops = nullptr);

[[nodiscard]] std::uint32_t InputOrderedPrefix(
    const BoundQueryView& bound, std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans);

[[nodiscard]] PhysicalDistinctStrategy SelectDistinctStrategy(
    const BoundQueryView& bound_select, const LogicalDistinctNode& node,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans);

[[nodiscard]] OptimizerExpected<PhysicalSortNode> BuildPhysicalSortNode(
    OptimizerErrorSlot& error_slot, const LogicalOrderNode& logical, PhysicalNodeId input,
    const BoundQueryView& bound, std::uint32_t ordered_prefix);

[[nodiscard]] OptimizerExpected<LogicalCoreOrderLayout> BuildPhysicalOrderLayout(
    OptimizerErrorSlot& error_slot, const BoundQueryView& bound,
    const LogicalCoreOrderLayout& logical, std::uint32_t ordered_prefix,
    std::span<const BoundOrderingTerm> terms, PhysicalPlanPool* pool = nullptr);

struct NativeCompoundPlan {
  std::size_t first_compound = 0;
  std::vector<PhysicalCompoundNode> compounds;
  std::vector<PhysicalCoreOrderPlan> core_orders;

  [[nodiscard]] static OptimizerExpected<std::optional<NativeCompoundPlan>> Build(
      OptimizerErrorSlot& error_slot, const LogicalQueryView& logical);
};

[[nodiscard]] OptimizerExpected<void> QualifyNativeCoreOrders(
    OptimizerErrorSlot& error_slot, NativeCompoundPlan& native, const BoundQueryView& bound,
    std::span<const std::optional<AggregateCorePlan>> aggregates,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined);

[[nodiscard]] OptimizerExpected<void> ValidatePhysicalPlan(
    OptimizerErrorSlot& error_slot, const LogicalQueryView& logical_plan,
    std::span<const PhysicalNode> nodes, PhysicalNodeId root,
    std::span<const AccessPathCandidate> candidates, std::size_t selected_candidate_index,
    std::span<const PhysicalCoreAccessPlan> core_accesses,
    const NonjoinedCoreAccessAnalysis* root_analysis,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans = {},
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans = {},
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans = {},
    std::span<const PhysicalCoreOrderPlan> core_orders = {});

}  // namespace modern_sqlite::optimizer_detail

#endif  // MODERN_SQLITE_SRC_OPTIMIZER_PHYSICAL_PLAN_INTERNAL_HPP_
