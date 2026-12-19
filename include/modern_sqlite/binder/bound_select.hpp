#ifndef MODERN_SQLITE_BINDER_BOUND_SELECT_HPP_
#define MODERN_SQLITE_BINDER_BOUND_SELECT_HPP_

#include <algorithm>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

class Collation;
class FunctionRegistry;
class VirtualTableRegistry;
enum class ColumnArgumentUse : std::uint8_t;
namespace binder_detail {
class StatementBinder;
struct SubqueryRewriter;
struct SubqueryDecorrelator;
}  // namespace binder_detail

template <typename Tag>
class BoundId final {
 public:
  constexpr explicit BoundId(std::uint32_t value) noexcept : value_(value) {}

  [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }

  constexpr auto operator<=>(const BoundId&) const noexcept = default;

 private:
  std::uint32_t value_;
};

struct BoundExpressionIdTag;
struct BoundSourceIdTag;
struct BoundSourceColumnIdTag;
struct BoundParameterIdTag;
struct BoundCollationIdTag;
struct BoundFunctionIdTag;
struct BoundAggregateFunctionIdTag;
struct BoundAggregateInvocationIdTag;
struct BoundQueryIdTag;
struct BoundValuesProducerIdTag;

using BoundExpressionId = BoundId<BoundExpressionIdTag>;
using BoundSourceId = BoundId<BoundSourceIdTag>;
using BoundSourceColumnId = BoundId<BoundSourceColumnIdTag>;
using BoundParameterId = BoundId<BoundParameterIdTag>;
using BoundCollationId = BoundId<BoundCollationIdTag>;
using BoundFunctionId = BoundId<BoundFunctionIdTag>;
using BoundAggregateFunctionId = BoundId<BoundAggregateFunctionIdTag>;
using BoundAggregateInvocationId = BoundId<BoundAggregateInvocationIdTag>;
using BoundQueryId = BoundId<BoundQueryIdTag>;
using BoundValuesProducerId = BoundId<BoundValuesProducerIdTag>;

class OptionalStringView final {
 public:
  constexpr OptionalStringView() noexcept = default;
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr OptionalStringView(std::nullopt_t) noexcept {}
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr OptionalStringView(std::string_view sv) noexcept
      : data_(sv.data() != nullptr ? sv.data() : kEmptySentinel), size_(sv.size()) {}
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr OptionalStringView(const char* text) noexcept
      : data_(text != nullptr ? text : kEmptySentinel),
        size_(text != nullptr ? std::char_traits<char>::length(text) : 0U) {}
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr OptionalStringView(std::optional<std::string_view> opt) noexcept {
    if (opt.has_value()) {
      data_ = opt->data() != nullptr ? opt->data() : kEmptySentinel;
      size_ = opt->size();
    }
  }
  OptionalStringView(std::nullptr_t) = delete;

  [[nodiscard]] constexpr bool has_value() const noexcept { return data_ != nullptr; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return has_value(); }
  [[nodiscard]] constexpr std::string_view operator*() const noexcept {
    assert(has_value());
    return std::string_view{data_, size_};
  }
  [[nodiscard]] constexpr std::string_view value() const noexcept {
    assert(has_value());
    return std::string_view{data_, size_};
  }
  [[nodiscard]] constexpr std::string_view value_or(std::string_view fallback) const noexcept {
    return has_value() ? std::string_view{data_, size_} : fallback;
  }
  constexpr void reset() noexcept {
    data_ = nullptr;
    size_ = 0U;
  }
  // NOLINTNEXTLINE(google-explicit-constructor)
  [[nodiscard]] constexpr operator std::optional<std::string_view>() const noexcept {
    return has_value() ? std::optional<std::string_view>{std::string_view{data_, size_}}
                       : std::nullopt;
  }

  [[nodiscard]] friend constexpr bool operator==(OptionalStringView lhs,
                                                 OptionalStringView rhs) noexcept {
    return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || (*lhs == *rhs));
  }
  [[nodiscard]] friend constexpr bool operator==(OptionalStringView lhs, std::nullopt_t) noexcept {
    return !lhs.has_value();
  }
  [[nodiscard]] friend constexpr bool operator==(OptionalStringView lhs,
                                                 std::string_view rhs) noexcept {
    return lhs.has_value() && (*lhs == rhs);
  }
  [[nodiscard]] friend constexpr bool operator==(OptionalStringView lhs, const char* rhs) noexcept {
    return lhs.has_value() && rhs != nullptr && (*lhs == std::string_view{rhs});
  }
  [[nodiscard]] friend constexpr bool operator==(
      OptionalStringView lhs, const std::optional<std::string_view>& rhs) noexcept {
    return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || (*lhs == *rhs));
  }
  [[nodiscard]] friend constexpr bool operator==(OptionalStringView lhs,
                                                 const std::optional<std::string>& rhs) noexcept {
    return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || (*lhs == *rhs));
  }

 private:
  static constexpr const char kEmptySentinel[1] = {'\0'};
  const char* data_ = nullptr;
  std::size_t size_ = 0U;
};
static_assert(sizeof(OptionalStringView) == 16U);
static_assert(std::is_trivially_copyable_v<OptionalStringView>);
static_assert(std::is_trivially_destructible_v<OptionalStringView>);

template <typename Tag>
class CompactOptionalBoundId final {
 public:
  static constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();

  constexpr CompactOptionalBoundId() noexcept = default;
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr CompactOptionalBoundId(std::nullopt_t) noexcept {}
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr CompactOptionalBoundId(BoundId<Tag> id) noexcept : value_(id) {
    assert(id.value() != kNone);
  }
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr CompactOptionalBoundId(std::optional<BoundId<Tag>> opt) noexcept
      : value_(opt.has_value() ? *opt : BoundId<Tag>{kNone}) {
    assert(!opt.has_value() || opt->value() != kNone);
  }

  [[nodiscard]] constexpr bool has_value() const noexcept { return value_.value() != kNone; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return has_value(); }
  [[nodiscard]] constexpr const BoundId<Tag>& operator*() const noexcept {
    assert(has_value());
    return value_;
  }
  [[nodiscard]] constexpr BoundId<Tag>& operator*() noexcept {
    assert(has_value());
    return value_;
  }
  [[nodiscard]] constexpr const BoundId<Tag>* operator->() const noexcept {
    assert(has_value());
    return &value_;
  }
  [[nodiscard]] constexpr BoundId<Tag>* operator->() noexcept {
    assert(has_value());
    return &value_;
  }
  [[nodiscard]] constexpr BoundId<Tag> value() const noexcept {
    assert(has_value());
    return value_;
  }
  [[nodiscard]] constexpr BoundId<Tag> value_or(BoundId<Tag> fallback) const noexcept {
    return has_value() ? value_ : fallback;
  }
  constexpr void reset() noexcept { value_ = BoundId<Tag>{kNone}; }
  // NOLINTNEXTLINE(google-explicit-constructor)
  [[nodiscard]] constexpr operator std::optional<BoundId<Tag>>() const noexcept {
    return has_value() ? std::optional<BoundId<Tag>>{value_} : std::nullopt;
  }

  [[nodiscard]] friend constexpr bool operator==(CompactOptionalBoundId lhs,
                                                 CompactOptionalBoundId rhs) noexcept {
    return lhs.value_ == rhs.value_;
  }
  [[nodiscard]] friend constexpr bool operator==(CompactOptionalBoundId lhs,
                                                 std::nullopt_t) noexcept {
    return !lhs.has_value();
  }
  [[nodiscard]] friend constexpr bool operator==(CompactOptionalBoundId lhs,
                                                 BoundId<Tag> rhs) noexcept {
    return lhs.has_value() && lhs.value_ == rhs;
  }
  [[nodiscard]] friend constexpr bool operator==(CompactOptionalBoundId lhs,
                                                 const std::optional<BoundId<Tag>>& rhs) noexcept {
    return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || lhs.value_ == *rhs);
  }

 private:
  BoundId<Tag> value_{kNone};
};
static_assert(sizeof(CompactOptionalBoundId<BoundExpressionIdTag>) == 4U);
static_assert(std::is_trivially_copyable_v<CompactOptionalBoundId<BoundExpressionIdTag>>);

template <typename Id>
class CompactOptionalCatalogId final {
 public:
  static constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();

  constexpr CompactOptionalCatalogId() noexcept = default;
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr CompactOptionalCatalogId(std::nullopt_t) noexcept {}
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr CompactOptionalCatalogId(Id id) noexcept : raw_(static_cast<std::uint32_t>(id.value)) {
    assert(id.value < kNone);
  }
  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr CompactOptionalCatalogId(std::optional<Id> opt) noexcept
      : raw_(opt.has_value() ? static_cast<std::uint32_t>(opt->value) : kNone) {
    assert(!opt.has_value() || opt->value < kNone);
  }

  [[nodiscard]] constexpr bool has_value() const noexcept { return raw_ != kNone; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return has_value(); }
  [[nodiscard]] constexpr Id operator*() const noexcept {
    assert(has_value());
    return Id{raw_};
  }
  [[nodiscard]] constexpr Id value() const noexcept {
    assert(has_value());
    return Id{raw_};
  }
  [[nodiscard]] constexpr Id value_or(Id fallback) const noexcept {
    return has_value() ? Id{raw_} : fallback;
  }
  constexpr void reset() noexcept { raw_ = kNone; }
  // NOLINTNEXTLINE(google-explicit-constructor)
  [[nodiscard]] constexpr operator std::optional<Id>() const noexcept {
    return has_value() ? std::optional<Id>{Id{raw_}} : std::nullopt;
  }

  [[nodiscard]] friend constexpr bool operator==(CompactOptionalCatalogId lhs,
                                                 CompactOptionalCatalogId rhs) noexcept {
    return lhs.raw_ == rhs.raw_;
  }
  [[nodiscard]] friend constexpr bool operator==(CompactOptionalCatalogId lhs,
                                                 std::nullopt_t) noexcept {
    return !lhs.has_value();
  }
  [[nodiscard]] friend constexpr bool operator==(CompactOptionalCatalogId lhs, Id rhs) noexcept {
    return lhs.has_value() && lhs.raw_ == rhs.value;
  }
  [[nodiscard]] friend constexpr bool operator==(CompactOptionalCatalogId lhs,
                                                 const std::optional<Id>& rhs) noexcept {
    return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || lhs.raw_ == rhs->value);
  }

 private:
  std::uint32_t raw_ = kNone;
};
static_assert(sizeof(CompactOptionalCatalogId<TableId>) == 4U);
static_assert(std::is_trivially_copyable_v<CompactOptionalCatalogId<TableId>>);

enum class BoundSourceKind : std::uint8_t {
  CatalogTable,
  SchemaTable,
  Subquery,
  RecursiveWorkingTable,
  VirtualTable,
};

enum class BoundUnaryOperation : std::uint8_t {
  Positive,
  Negative,
  BitwiseNot,
  LogicalNot,
};

enum class BoundBinaryOperation : std::uint8_t {
  Add,
  Subtract,
  Multiply,
  Divide,
  Remainder,
  ShiftLeft,
  ShiftRight,
  BitwiseAnd,
  BitwiseOr,
  Concatenate,
  LogicalAnd,
  LogicalOr,
};

enum class BoundTruthValue : std::uint8_t {
  False,
  True,
};

enum class BoundTruthHint : std::uint8_t {
  None,
  AlwaysFalse,
  AlwaysTrue,
};

struct BoundVirtualArgument {
  std::size_t column_index = 0;
  BoundExpressionId expression{0};
};

enum class BoundSubqueryRewritePolicy : std::uint8_t {
  Default,
  Materialized,
  NotMaterialized,
};

struct BoundVirtualSourceInfo {
  std::optional<VirtualTableId> virtual_table{};
  std::string_view table_name{};
  std::string_view module_name{};
  bool eponymous = false;
  bool without_rowid = false;
  std::vector<BoundVirtualArgument> arguments{};
};

struct BoundTableSource {
  SourceSpan span{};
  OptionalBox<BoundVirtualSourceInfo> virtual_info{};
  BoundSourceId id{0};
  CompactOptionalCatalogId<TableId> table{};
  CompactOptionalBoundId<BoundQueryIdTag> subquery{};
  CompactOptionalCatalogId<IndexId> indexed_by{};
  CompactOptionalBoundId<BoundExpressionIdTag> on{};
  std::uint32_t source_column_begin = 0;
  std::uint32_t source_column_count = 0;
  std::uint32_t cte_group_id = 0U;
  BoundSourceKind kind = BoundSourceKind::CatalogTable;
  SourceJoinKind join = SourceJoinKind::First;
  bool not_indexed = false;
  BoundSubqueryRewritePolicy subquery_rewrite_policy = BoundSubqueryRewritePolicy::Default;

  [[nodiscard]] std::optional<VirtualTableId> virtual_table() const noexcept {
    return virtual_info.has_value() ? virtual_info->virtual_table : std::nullopt;
  }
  [[nodiscard]] std::string_view virtual_table_name() const noexcept {
    return virtual_info.has_value() ? virtual_info->table_name : std::string_view{};
  }
  [[nodiscard]] std::string_view virtual_module_name() const noexcept {
    return virtual_info.has_value() ? virtual_info->module_name : std::string_view{};
  }
  [[nodiscard]] bool virtual_eponymous() const noexcept {
    return virtual_info.has_value() && virtual_info->eponymous;
  }
  [[nodiscard]] bool virtual_without_rowid() const noexcept {
    return virtual_info.has_value() && virtual_info->without_rowid;
  }
  [[nodiscard]] std::span<const BoundVirtualArgument> virtual_arguments() const noexcept {
    return virtual_info.has_value() ? std::span<const BoundVirtualArgument>{virtual_info->arguments}
                                    : std::span<const BoundVirtualArgument>{};
  }
  [[nodiscard]] std::span<BoundVirtualArgument> mutable_virtual_arguments() noexcept {
    return virtual_info.has_value() ? std::span<BoundVirtualArgument>{virtual_info->arguments}
                                    : std::span<BoundVirtualArgument>{};
  }
};
static_assert(sizeof(BoundTableSource) == 64U);

struct BoundSourceColumn {
  std::string_view name{};
  std::string_view collation_name{};
  BoundSourceId source{0};
  std::uint32_t source_column_begin = 0;
  CompactOptionalCatalogId<TableId> catalog_table{};
  CompactOptionalCatalogId<ColumnId> catalog_column{};
  // A direct link to the visible USING/NATURAL representative in this core.
  CompactOptionalBoundId<BoundSourceColumnIdTag> merged_into{};
  CompactOptionalBoundId<BoundExpressionIdTag> joined_value{};
  TypeAffinity affinity = TypeAffinity::None;
  bool rowid_alias = false;
  bool source_nullable = false;
  bool hidden = false;
  bool is_virtual_column = false;
  bool is_binary_collation = false;
  bool has_catalog_origin = false;
};
static_assert(sizeof(BoundSourceColumn) == 64U);
static_assert(std::is_trivially_copyable_v<BoundSourceColumn>);
static_assert(std::is_trivially_destructible_v<BoundSourceColumn>);

struct BoundCollation {
  std::string name{};
};

struct BoundScalarFunction {
  std::string name{};
  bool deterministic = false;
  bool uses_collation = false;
  bool is_builtin = true;
  ColumnArgumentUse column_argument_use{};
};

using BoundAggregateExtremumKind = AggregateExtremumKind;

struct BoundAggregateFunction {
  std::string name{};
  bool deterministic = false;
  bool uses_collation = false;
  bool is_builtin = true;
  BoundAggregateExtremumKind extremum = BoundAggregateExtremumKind::None;
};

struct BoundParameter {
  std::optional<std::string> name{};
};

class BoundOnOrigin final {
 public:
  constexpr explicit BoundOnOrigin(std::uint8_t ordinal) noexcept : encoded_(ordinal) {
    if (ordinal >= kMaximumSelectSources) {
      std::terminate();
    }
  }

  [[nodiscard]] constexpr std::uint8_t source_ordinal() const noexcept {
    return static_cast<std::uint8_t>(encoded_ & (kMaximumSelectSources - 1U));
  }
  [[nodiscard]] constexpr bool retirement_reachable() const noexcept {
    return (encoded_ & kMaximumSelectSources) == 0U;
  }
  [[nodiscard]] constexpr BoundOnOrigin WithRetirementBlocked() const noexcept {
    auto result = *this;
    result.encoded_ = static_cast<std::uint8_t>(encoded_ | kMaximumSelectSources);
    return result;
  }
  [[nodiscard]] constexpr bool IsOuter(bool declared_outer, bool effective_outer) const noexcept {
    return retirement_reachable() ? effective_outer : declared_outer;
  }
  constexpr auto operator<=>(const BoundOnOrigin&) const noexcept = default;

 private:
  static_assert(kMaximumSelectSources == 64U);
  std::uint8_t encoded_;
};

struct BoundExpressionProperties {
  TypeAffinity affinity = TypeAffinity::None;
  // Native construction properties, not semantic containment.
  bool has_subquery_flag : 1 = false;
  bool has_function_flag : 1 = false;
  bool contains_window : 1 = false;
  bool outer_trigger_row_ref : 1 = false;
  // Native ON owner and whether join reduction visits this syntax position.
  std::optional<BoundOnOrigin> on_origin{};
  std::optional<BoundCollationId> collation{};
  bool has_explicit_collation = false;
  BoundTruthHint truth_hint = BoundTruthHint::None;
  bool contains_aggregate = false;
  bool references_aggregate = false;
};

struct BoundLiteralExpression {
  SqlValue value{};
  bool boolean_keyword = false;
  // Original numeric token kind; the containing expression span names that token.
  std::optional<LiteralKind> numeric_token_kind{};
};

struct BoundLiteralTokenExpression {
  LiteralKind kind = LiteralKind::Integer;
  // Borrows the immutable SQL copy owned by BoundSelect.
  Utf8View token{};

  [[nodiscard]] bool operator==(const BoundLiteralTokenExpression& other) const noexcept;
};

struct BoundColumnExpression {
  BoundSourceColumnId column;
};

struct BoundRowIdExpression {
  BoundSourceId source{0};
};

struct BoundParameterExpression {
  BoundParameterId parameter;
};

struct BoundCurrentTimeExpression {
  LiteralKind kind = LiteralKind::CurrentTimestamp;
};

struct BoundRaiseExpression {
  RaiseAction action = RaiseAction::Ignore;
  std::optional<BoundExpressionId> message{};
};

struct BoundUnaryExpression {
  BoundUnaryOperation operation = BoundUnaryOperation::Positive;
  BoundExpressionId operand;
};

struct BoundBinaryExpression {
  BoundBinaryOperation operation = BoundBinaryOperation::Add;
  BoundExpressionId left;
  BoundExpressionId right;
};

struct BoundComparisonExpression {
  SqlComparison comparison = SqlComparison::Equal;
  TypeAffinity affinity = TypeAffinity::None;
  BoundCollationId collation;
  BoundExpressionId left;
  BoundExpressionId right;
};

struct BoundTruthTestExpression {
  BoundExpressionId operand;
  BoundTruthValue expected = BoundTruthValue::True;
  bool negated = false;
};

struct BoundAliasReferenceExpression {
  BoundExpressionId target;
  std::optional<BoundQueryId> context{};
};

struct BoundScalarCallExpression {
  BoundFunctionId function;
  BoundCollationId collation;
  std::vector<BoundExpressionId> arguments{};
};

struct BoundAggregateCallExpression {
  BoundAggregateInvocationId invocation;
  BoundQueryId owner{0};
};

// Transient expression node during SelectCore binding; RewriteWindowSelectCore replaces every
// BoundWindowCallExpression with a column reference on the rewritten window source query.
struct BoundWindowCallExpression {
  std::uint32_t invocation = 0;
  BoundQueryId owner{0};
};

struct BoundSubqueryExpression {
  BoundQueryId query;
};

struct BoundCoalesceExpression {
  std::vector<BoundExpressionId> arguments{};
};

struct BoundConditionalExpression {
  std::vector<BoundExpressionId> arguments{};
};

struct BoundLikelihoodExpression {
  BoundExpressionId operand;
  // Incoming VALUES functions have no resolved native likelihood annotation.
  std::optional<double> probability{};
};

struct BoundCollateExpression {
  BoundExpressionId operand;
  BoundCollationId collation;
};

struct BoundCastExpression {
  BoundExpressionId operand;
  CastTarget target = CastTarget::Numeric;
};

struct BoundAffinityExpression {
  BoundExpressionId operand;
  TypeAffinity affinity = TypeAffinity::None;
  bool check_strict = false;
  TableId catalog_table{};
  ColumnId catalog_column{};
  std::optional<BoundSourceColumnId> source_column{};
};

struct BoundBetweenExpression {
  BoundExpressionId operand;
  BoundExpressionId low;
  BoundExpressionId high;
  TypeAffinity low_affinity = TypeAffinity::None;
  BoundCollationId low_collation;
  TypeAffinity high_affinity = TypeAffinity::None;
  BoundCollationId high_collation;
  bool negated = false;
};

struct BoundCaseBranch {
  BoundExpressionId when;
  BoundExpressionId then;
  TypeAffinity affinity = TypeAffinity::None;
  BoundCollationId collation;
};

struct BoundCaseExpression {
  BoundExpressionId base;
  std::vector<BoundCaseBranch> branches{};
  std::optional<BoundExpressionId> else_expression{};
};

struct BoundInExpression {
  BoundExpressionId operand;
  std::vector<BoundExpressionId> values{};
  std::optional<BoundQueryId> query{};
  TypeAffinity affinity = TypeAffinity::None;
  BoundCollationId collation;
  bool rhs_is_constant = false;
  bool negated = false;
};

using BoundExpressionPayload =
    std::variant<BoundLiteralExpression, BoundColumnExpression, BoundRowIdExpression,
                 BoundParameterExpression, BoundUnaryExpression, BoundBinaryExpression,
                 BoundComparisonExpression, BoundTruthTestExpression, BoundAliasReferenceExpression,
                 BoundScalarCallExpression, BoundCoalesceExpression, BoundConditionalExpression,
                 BoundLikelihoodExpression, BoundCollateExpression, BoundAggregateCallExpression,
                 BoundWindowCallExpression, BoundSubqueryExpression, BoundInExpression,
                 BoundLiteralTokenExpression, BoundCastExpression, BoundBetweenExpression,
                 BoundCaseExpression, BoundCurrentTimeExpression, BoundRaiseExpression,
                 BoundAffinityExpression>;

struct BoundExpression {
  SourceSpan span{};
  BoundExpressionProperties properties{};
  BoundExpressionPayload payload;
};

struct BoundSourceLeafIdentity {
  BoundSourceId source{0};
  // An omitted column identifies this source's rowid.
  std::optional<BoundSourceColumnId> column{};

  [[nodiscard]] constexpr bool is_rowid() const noexcept { return !column.has_value(); }
  constexpr auto operator<=>(const BoundSourceLeafIdentity&) const noexcept = default;
};

struct BoundSourceCapture {
  BoundSourceLeafIdentity identity{};
  std::optional<BoundExpressionId> value{};
};

struct BoundQueryContextCapture {
  BoundQueryId query{0};
};

struct BoundAggregateContextCapture {
  BoundQueryId query{0};
  BoundExpressionId expression;
};

using BoundQueryCapture =
    std::variant<BoundSourceCapture, BoundQueryContextCapture, BoundAggregateContextCapture>;

enum class BoundSourceDependency : std::uint8_t {
  Binding,
  Value,
};

[[nodiscard]] inline std::optional<BoundSourceLeafIdentity> BoundSourceLeafIdentityOf(
    const BoundExpression& expression, std::span<const BoundSourceColumn> source_columns) noexcept {
  if (const auto* column = std::get_if<BoundColumnExpression>(&expression.payload);
      column != nullptr) {
    if (column->column.value() >= source_columns.size()) {
      std::terminate();
    }
    const BoundSourceColumn& source = source_columns[column->column.value()];
    return BoundSourceLeafIdentity{
        .source = source.source,
        .column =
            source.rowid_alias ? std::nullopt : std::optional<BoundSourceColumnId>{column->column},
    };
  }
  if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
      rowid != nullptr) {
    return BoundSourceLeafIdentity{.source = rowid->source};
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::int32_t> BoundExpressionIntegerLiteralValue(
    std::span<const BoundExpression> expressions, BoundExpressionId id) noexcept;

[[nodiscard]] bool BoundExpressionIsIntegerOne(std::span<const BoundExpression> expressions,
                                               BoundExpressionId id) noexcept;

namespace binder_detail {
template <typename Capture>
  requires(std::is_same_v<std::remove_const_t<Capture>, BoundQueryCapture>)
[[nodiscard]] auto FindSourceCapture(std::span<Capture> captures,
                                     const BoundSourceLeafIdentity& identity) noexcept
    -> std::conditional_t<std::is_const_v<Capture>, const BoundSourceCapture*,
                          BoundSourceCapture*> {
  for (Capture& capture : captures) {
    if (auto* source = std::get_if<BoundSourceCapture>(&capture);
        source != nullptr && source->identity == identity) {
      return source;
    }
  }
  return nullptr;
}

enum class ExpressionWalkControl : std::uint8_t { Continue, Prune, Abort };

[[nodiscard]] inline std::optional<BoundExpressionId> OrdinaryExpressionChild(
    const BoundExpression& expression, std::size_t index) {
  return std::visit(
      [index](const auto& payload) -> std::optional<BoundExpressionId> {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, BoundUnaryExpression> ||
                      std::is_same_v<Payload, BoundTruthTestExpression> ||
                      std::is_same_v<Payload, BoundLikelihoodExpression> ||
                      std::is_same_v<Payload, BoundCollateExpression> ||
                      std::is_same_v<Payload, BoundCastExpression> ||
                      std::is_same_v<Payload, BoundAffinityExpression>) {
          return index == 0U ? std::optional{payload.operand} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundAliasReferenceExpression>) {
          return index == 0U ? std::optional{payload.target} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundBinaryExpression> ||
                             std::is_same_v<Payload, BoundComparisonExpression>) {
          if (index == 0U) {
            return payload.left;
          }
          return index == 1U ? std::optional{payload.right} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundInExpression>) {
          if (index == 0U) {
            return payload.operand;
          }
          return index - 1U < payload.values.size() ? std::optional{payload.values[index - 1U]}
                                                    : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundBetweenExpression>) {
          if (index == 0U) {
            return payload.operand;
          }
          if (index == 1U) {
            return payload.low;
          }
          return index == 2U ? std::optional{payload.high} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundCaseExpression>) {
          if (index == 0U) {
            return payload.base;
          }
          const std::size_t branch_slot = index - 1U;
          const std::size_t branch_index = branch_slot / 2U;
          if (branch_index < payload.branches.size()) {
            return (branch_slot % 2U == 0U) ? std::optional{payload.branches[branch_index].when}
                                            : std::optional{payload.branches[branch_index].then};
          }
          if (branch_slot == payload.branches.size() * 2U) {
            return payload.else_expression;
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundScalarCallExpression> ||
                             std::is_same_v<Payload, BoundCoalesceExpression> ||
                             std::is_same_v<Payload, BoundConditionalExpression>) {
          return index < payload.arguments.size() ? std::optional{payload.arguments[index]}
                                                  : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BoundRaiseExpression>) {
          return index == 0U ? payload.message : std::nullopt;
        } else {
          return std::nullopt;
        }
      },
      expression.payload);
}

template <typename CaptureLookup, typename Visitor, typename NodeVisitor = std::nullptr_t>
[[nodiscard]] ExpressionWalkControl EnterQueryDependencyNode(
    std::span<const BoundExpression> expressions, std::span<const BoundSourceColumn> columns,
    BoundExpressionId id, const CaptureLookup& captures, BoundSourceDependency dependency,
    Visitor& visitor, const NodeVisitor& node_visitor = nullptr) {
  if (id.value() >= expressions.size()) {
    return ExpressionWalkControl::Abort;
  }
  const BoundExpression& expression = expressions[id.value()];
  if constexpr (!std::is_same_v<NodeVisitor, std::nullptr_t>) {
    const auto control = node_visitor(id, expression);
    if (control != ExpressionWalkControl::Continue) {
      return control;
    }
  }
  if (const auto identity = BoundSourceLeafIdentityOf(expression, columns); identity.has_value()) {
    return visitor(BoundQueryCapture{BoundSourceCapture{.identity = *identity, .value = id}})
               ? ExpressionWalkControl::Prune
               : ExpressionWalkControl::Abort;
  }
  return std::visit(
      [&](const auto& payload) {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, BoundLiteralExpression> ||
                      std::is_same_v<Payload, BoundLiteralTokenExpression> ||
                      std::is_same_v<Payload, BoundParameterExpression> ||
                      std::is_same_v<Payload, BoundCurrentTimeExpression> ||
                      std::is_same_v<Payload, BoundWindowCallExpression>) {
          return ExpressionWalkControl::Prune;
        } else if constexpr (std::is_same_v<Payload, BoundRaiseExpression>) {
          return payload.message.has_value() ? ExpressionWalkControl::Continue
                                             : ExpressionWalkControl::Prune;
        } else if constexpr (std::is_same_v<Payload, BoundAggregateCallExpression>) {
          return visitor(BoundQueryCapture{BoundAggregateContextCapture{
                     .query = payload.owner,
                     .expression = id,
                 }})
                     ? ExpressionWalkControl::Prune
                     : ExpressionWalkControl::Abort;
        } else if constexpr (std::is_same_v<Payload, BoundSubqueryExpression>) {
          const auto inputs = captures(payload.query);
          if (!inputs.has_value()) {
            return ExpressionWalkControl::Abort;
          }
          for (const BoundQueryCapture& capture : *inputs) {
            const auto* source = std::get_if<BoundSourceCapture>(&capture);
            if ((dependency == BoundSourceDependency::Binding || source == nullptr ||
                 source->value.has_value()) &&
                !visitor(capture)) {
              return ExpressionWalkControl::Abort;
            }
          }
          return ExpressionWalkControl::Prune;
        } else if constexpr (std::is_same_v<Payload, BoundInExpression>) {
          if (payload.query.has_value()) {
            const auto inputs = captures(*payload.query);
            if (!inputs.has_value()) {
              return ExpressionWalkControl::Abort;
            }
            for (const BoundQueryCapture& capture : *inputs) {
              const auto* source = std::get_if<BoundSourceCapture>(&capture);
              if ((dependency == BoundSourceDependency::Binding || source == nullptr ||
                   source->value.has_value()) &&
                  !visitor(capture)) {
                return ExpressionWalkControl::Abort;
              }
            }
          }
          return ExpressionWalkControl::Continue;
        } else if constexpr (std::is_same_v<Payload, BoundUnaryExpression> ||
                             std::is_same_v<Payload, BoundTruthTestExpression> ||
                             std::is_same_v<Payload, BoundLikelihoodExpression> ||
                             std::is_same_v<Payload, BoundCollateExpression> ||
                             std::is_same_v<Payload, BoundCastExpression> ||
                             std::is_same_v<Payload, BoundAffinityExpression> ||
                             std::is_same_v<Payload, BoundBetweenExpression> ||
                             std::is_same_v<Payload, BoundCaseExpression> ||
                             std::is_same_v<Payload, BoundBinaryExpression> ||
                             std::is_same_v<Payload, BoundComparisonExpression>) {
          return ExpressionWalkControl::Continue;
        } else if constexpr (std::is_same_v<Payload, BoundScalarCallExpression> ||
                             std::is_same_v<Payload, BoundCoalesceExpression> ||
                             std::is_same_v<Payload, BoundConditionalExpression>) {
          return payload.arguments.empty() ? ExpressionWalkControl::Prune
                                           : ExpressionWalkControl::Continue;
        } else if constexpr (std::is_same_v<Payload, BoundAliasReferenceExpression>) {
          if (payload.context.has_value() &&
              !visitor(BoundQueryCapture{BoundQueryContextCapture{.query = *payload.context}})) {
            return ExpressionWalkControl::Abort;
          }
          return ExpressionWalkControl::Continue;
        } else {
          return ExpressionWalkControl::Abort;
        }
      },
      expression.payload);
}

template <typename CaptureLookup, typename Visitor, typename NodeVisitor = std::nullptr_t>
[[nodiscard]] bool VisitQueryDependencies(std::span<const BoundExpression> expressions,
                                          std::span<const BoundSourceColumn> columns,
                                          BoundExpressionId id, const CaptureLookup& captures,
                                          BoundSourceDependency dependency, Visitor& visitor,
                                          const NodeVisitor& node_visitor = nullptr) {
  const auto root = EnterQueryDependencyNode(expressions, columns, id, captures, dependency,
                                             visitor, node_visitor);
  if (root != ExpressionWalkControl::Continue) {
    return root == ExpressionWalkControl::Prune;
  }
  struct Frame {
    BoundExpressionId expression;
    std::size_t next_child = 0;
  };
  compiler_detail::ContinuationStack<Frame> pending;
  Frame current{.expression = id};
  while (true) {
    const auto child =
        OrdinaryExpressionChild(expressions[current.expression.value()], current.next_child);
    if (!child.has_value()) {
      if (pending.empty()) {
        return true;
      }
      current = pending.Pop();
      continue;
    }
    ++current.next_child;
    const auto control = EnterQueryDependencyNode(expressions, columns, *child, captures,
                                                  dependency, visitor, node_visitor);
    if (control != ExpressionWalkControl::Continue) {
      if (control != ExpressionWalkControl::Prune) {
        return false;
      }
      continue;
    }
    if (OrdinaryExpressionChild(expressions[current.expression.value()], current.next_child)
            .has_value()) {
      pending.Push(Frame{current});
    }
    current = Frame{.expression = *child};
  }
}

template <typename CaptureLookup, typename Visitor>
[[nodiscard]] bool VisitSourceLeaves(std::span<const BoundExpression> expressions,
                                     std::span<const BoundSourceColumn> columns,
                                     BoundExpressionId id, const CaptureLookup& captures,
                                     BoundSourceDependency dependency, Visitor& visitor) {
  auto source = [&](const BoundQueryCapture& capture) {
    const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
    return leaf == nullptr || visitor(leaf->identity, leaf->value);
  };
  return VisitQueryDependencies(expressions, columns, id, captures, dependency, source);
}

template <typename CaptureLookup, typename Visitor>
[[nodiscard]] bool VisitSourceOwners(std::span<const BoundExpression> expressions,
                                     std::span<const BoundSourceColumn> columns,
                                     BoundExpressionId id, const CaptureLookup& captures,
                                     Visitor& visitor) {
  auto owner = [&](const BoundSourceLeafIdentity& identity, std::optional<BoundExpressionId>) {
    visitor(identity.source);
    return true;
  };
  return VisitSourceLeaves(expressions, columns, id, captures, BoundSourceDependency::Binding,
                           owner);
}
}  // namespace binder_detail

enum class BoundExpressionKind : std::uint8_t {
  Literal,
  Column,
  RowId,
  Parameter,
  Unary,
  Binary,
  Comparison,
  TruthTest,
  AliasReference,
  ScalarCall,
  Coalesce,
  Conditional,
  Likelihood,
  Collate,
  AggregateCall,
  WindowCall,
  Subquery,
  In,
  LiteralToken,
  Cast,
  Between,
  Case,
  CurrentTime,
  Raise,
  Affinity,
};

[[nodiscard]] BoundExpressionKind BoundExpressionKindOf(const BoundExpression& expression) noexcept;
[[nodiscard]] std::string_view BoundExpressionKindName(BoundExpressionKind kind) noexcept;

struct BoundResultColumn {
  BoundExpressionId expression{0};
  TypeAffinity affinity = TypeAffinity::None;
  std::string_view name{};
  OptionalStringView declared_type{};
  OptionalStringView database_name{};
  OptionalStringView table_name{};
  OptionalStringView origin_name{};
};
static_assert(sizeof(BoundResultColumn) == 88U);
static_assert(std::is_trivially_copyable_v<BoundResultColumn>);
static_assert(std::is_trivially_destructible_v<BoundResultColumn>);

enum class BoundValuesGenerationPhase : std::uint8_t {
  FirstRow,
  IncomingRow,
};

struct BoundValuesGenerationRoot {
  BoundExpressionId expression;
  BoundValuesProducerId producer;
  std::size_t column = 0;
  BoundValuesGenerationPhase phase = BoundValuesGenerationPhase::FirstRow;
};

enum class BoundValuesEvaluationSchedule : std::uint8_t {
  ProducerEager,
  ConsumerFiltered,
};

struct BoundValuesChunk {
  std::size_t row_begin = 0;
  std::size_t row_count = 0;
  BoundValuesEvaluationSchedule schedule = BoundValuesEvaluationSchedule::ConsumerFiltered;
};

using BoundNullPlacement = NullPlacement;

struct BoundOrderingTerm {
  BoundExpressionId expression;
  BoundCollationId collation;
  SortOrder order = SortOrder::Ascending;
  BoundNullPlacement null_placement = BoundNullPlacement::First;
  std::optional<std::size_t> result_column{};
  bool explicit_collation = false;

  constexpr auto operator<=>(const BoundOrderingTerm&) const noexcept = default;
};

struct BoundAggregateInvocation {
  SourceSpan span{};
  BoundAggregateFunctionId function;
  BoundCollationId collation;
  BoundQueryId owner{0};
  std::vector<BoundExpressionId> arguments{};
  bool distinct = false;
  std::vector<BoundOrderingTerm> order_by{};
  std::optional<BoundExpressionId> filter{};
  bool argument_reuses_single_order_key = false;
  bool source_anchored = false;
  bool defer_integer_overflow = false;
};

struct BoundGroupingTerm {
  BoundExpressionId expression;
  BoundCollationId collation;
  std::optional<std::size_t> result_column{};
  bool ordinal_reference = false;
};

struct BoundAggregateProgram {
  std::vector<BoundAggregateInvocationId> invocations{};
  std::size_t having_invocation_begin = 0;
  std::vector<BoundGroupingTerm> group_by{};
  std::optional<BoundExpressionId> having{};
  std::vector<BoundExpressionId> source_leaves{};
  std::vector<BoundExpressionId> representative_leaves{};
};

struct BoundSelectCore {
  SelectQuantifier quantifier = SelectQuantifier::Default;
  std::vector<BoundTableSource> table_sources{};
  std::size_t source_column_begin = 0;
  std::size_t source_column_count = 0;
  std::vector<BoundResultColumn> result_columns{};
  std::optional<BoundExpressionId> where{};
  // The earlier preparation phase must not consume moved HAVING terms.
  std::optional<BoundExpressionId> pre_having_where{};
  std::optional<BoundAggregateProgram> aggregate{};
};

struct BoundValuesCore {
  std::vector<std::vector<BoundExpressionId>> rows{};
  std::vector<BoundResultColumn> result_columns{};
  BoundValuesEvaluationSchedule schedule = BoundValuesEvaluationSchedule::ProducerEager;
  std::vector<BoundValuesChunk> chunks{};
};

using BoundQueryCore = std::variant<BoundSelectCore, BoundValuesCore>;

struct BoundLimit {
  BoundExpressionId limit;
  std::optional<BoundExpressionId> offset{};

  constexpr auto operator<=>(const BoundLimit&) const noexcept = default;
};

enum class BoundQueryDestination : std::uint8_t {
  Client,
  Scalar,
  Exists,
  Membership,
  Materialized,
};

struct BoundRecursiveOrderTerm {
  std::uint32_t column_index = 0;
  BoundCollationId collation;
  SortOrder order = SortOrder::Ascending;
  BoundNullPlacement null_placement = BoundNullPlacement::First;

  constexpr auto operator<=>(const BoundRecursiveOrderTerm&) const noexcept = default;
};

struct BoundRecursiveQuery {
  BoundQueryId base_query{0};
  std::vector<BoundQueryId> step_queries{};
  bool union_distinct = false;
  std::vector<BoundCollationId> union_collations{};
  std::vector<BoundRecursiveOrderTerm> order_by{};
  std::optional<BoundLimit> limit{};
};

enum class BoundWindowFunctionKind : std::uint8_t {
  Aggregate,
  RowNumber,
  Rank,
  DenseRank,
  PercentRank,
  CumeDist,
  Ntile,
  FirstValue,
  LastValue,
  NthValue,
  Lag,
  Lead,
};

struct BoundWindowColumnKey {
  std::uint32_t field_index = 0;
  BoundCollationId collation{0};
  SortOrder order = SortOrder::Ascending;
  BoundNullPlacement null_placement = BoundNullPlacement::First;

  constexpr auto operator<=>(const BoundWindowColumnKey&) const noexcept = default;
};

struct BoundWindowInvocation {
  BoundWindowFunctionKind kind = BoundWindowFunctionKind::Aggregate;
  std::optional<BoundAggregateFunctionId> aggregate_function{};
  BoundCollationId aggregate_collation{0};
  std::vector<BoundWindowColumnKey> partition_by{};
  std::vector<BoundWindowColumnKey> order_by{};
  std::vector<std::uint32_t> argument_fields{};
  std::optional<std::uint32_t> filter_field{};
  WindowFrameUnits frame_units = WindowFrameUnits::Range;
  WindowFrameBoundKind start_kind = WindowFrameBoundKind::UnboundedPreceding;
  std::optional<BoundExpressionId> start_offset{};
  WindowFrameBoundKind end_kind = WindowFrameBoundKind::CurrentRow;
  std::optional<BoundExpressionId> end_offset{};
  WindowFrameExclude exclude = WindowFrameExclude::NoOthers;
};

struct BoundWindowQuery {
  BoundQueryId input_query{0};
  std::uint32_t input_column_count = 0;
  std::uint32_t passthrough_count = 0;
  std::vector<BoundWindowInvocation> invocations{};
};

enum class BoundDecorrelationKind : std::uint8_t {
  Exists,
  ScalarFirstRow,
  ScalarAggregate,
};

struct BoundDecorrelatedKey {
  BoundExpressionId outer_expression{0};
  BoundCollationId collation{0};
  TypeAffinity build_affinity = TypeAffinity::None;
  TypeAffinity probe_affinity = TypeAffinity::None;
  bool reject_null = true;
};

struct BoundDecorrelatedSubquery {
  BoundQueryId build_query{0};
  BoundDecorrelationKind kind = BoundDecorrelationKind::Exists;
  std::vector<BoundDecorrelatedKey> keys{};
  std::optional<BoundExpressionId> empty_group_expression{};
  std::optional<BoundExpressionId> empty_group_having{};
  bool check_deferred_overflow = false;
};

struct BoundQuery {
  BoundQueryId id{0};
  std::optional<BoundQueryId> parent{};
  BoundQueryDestination destination = BoundQueryDestination::Client;
  std::vector<BoundQueryCapture> captures{};
  std::size_t core_begin = 0;
  std::size_t core_count = 0;
  std::vector<CompoundOperator> compound_operators{};
  std::vector<BoundCollationId> compound_collations{};
  std::vector<BoundResultColumn> output_columns{};
  std::vector<BoundOrderingTerm> order_by{};
  std::optional<BoundLimit> limit{};
  std::unique_ptr<BoundRecursiveQuery> recursive{};
  std::unique_ptr<BoundWindowQuery> window{};
  bool references_outer_trigger_row = false;
  bool elided = false;
  bool decorrelation_helper = false;
  std::optional<BoundDecorrelatedSubquery> decorrelated{};
};

[[nodiscard]] bool BoundExpressionContainsQuery(
    std::span<const BoundExpression> expressions, BoundExpressionId id,
    std::span<const BoundAggregateInvocation> invocations = {});

[[nodiscard]] bool BoundQueryHasSingleRowDemand(
    const BoundQuery& query, std::span<const BoundExpression> expressions) noexcept;

[[nodiscard]] bool BoundQueryCanOmitSetComparisons(
    const BoundQuery& query, std::span<const BoundExpression> expressions) noexcept;

[[nodiscard]] bool BoundQueryRequiresResultValues(
    const BoundQuery& query, std::span<const BoundExpression> expressions) noexcept;

[[nodiscard]] bool BoundValuesGenerateOnlyFirstRow(
    const BoundQuery& query, BoundValuesEvaluationSchedule schedule,
    std::span<const BoundValuesChunk> chunks) noexcept;

[[nodiscard]] std::span<const BoundResultColumn> BoundCoreResultColumns(
    const BoundQueryCore& core) noexcept;
[[nodiscard]] std::optional<BoundCollationId> BoundCompoundResultCollation(
    std::span<const BoundQueryCore> cores, std::span<const BoundExpression> expressions,
    std::size_t column) noexcept;
[[nodiscard]] bool BoundQueryHasCompoundOrderWrapper(const BoundQuery& query) noexcept;
[[nodiscard]] bool BoundCompoundRequiresMerge(CompoundOperator operation, bool ordered,
                                              bool limit_one) noexcept;
[[nodiscard]] std::optional<std::size_t> BoundCompoundSplit(
    std::span<const CompoundOperator> operations, bool merge) noexcept;

enum class BindErrorCode : std::uint8_t {
  InvalidInput,
  UnsupportedFeature,
  NoSuchTable,
  NoSuchColumn,
  AmbiguousColumn,
  NoTablesSpecified,
  NoSuchFunction,
  WrongFunctionArity,
  AggregateMisuse,
  HavingWithoutAggregate,
  NoSuchCollation,
  OrderByTermOutOfRange,
  GroupByTermOutOfRange,
  CompoundOrderByTerm,
  CompoundColumnCount,
  ValuesColumnCount,
  InvalidLiteral,
  InvalidVariableNumber,
  ParameterLimitExceeded,
  FunctionArgumentLimitExceeded,
  AggregateTermLimitExceeded,
  ResultColumnLimitExceeded,
  ColumnCountMismatch,
  DuplicateColumn,
  TableAlreadyExists,
  IndexAlreadyExists,
  ViewAlreadyExists,
  TriggerAlreadyExists,
  NoSuchIndex,
  NoSuchView,
  NoSuchTrigger,
  ObjectNameReserved,
  IndexedTableUnsupported,
  JoinConditionScope,
  ExpressionDepthExceeded,
  InternalInvariant,
  InvalidDefault,
};

struct BindError {
  BindErrorCode code = BindErrorCode::InternalInvariant;
  SourceSpan span{};
  std::string detail{};
  bool requires_schema_check = false;
  // A value-only diagnostic may follow complete name resolution, never be dropped.
  bool value_requirement = false;

  [[nodiscard]] ErrorCode base_error_code() const noexcept;
};

[[nodiscard]] std::string_view BindErrorCodeName(BindErrorCode code) noexcept;

[[nodiscard]] std::expected<SqlValue, BindError> MaterializeBoundLiteral(
    const BoundLiteralTokenExpression& literal, SourceSpan span, bool negative = false);

[[nodiscard]] std::expected<void, BindError> ValidateDistinctAggregateArgumentCount(
    std::size_t argument_count, SourceSpan span);

struct BindOptions {
  std::size_t maximum_parameters = 32'766;
  std::size_t maximum_result_columns = 2'000;
  std::size_t maximum_function_arguments = 1'000;
  bool enable_double_quoted_strings = true;
  std::size_t maximum_aggregate_terms = 2'000;
};

class BindEnvironment final {
 public:
  BindEnvironment(const FunctionRegistry& functions, std::span<const Collation* const> collations,
                  std::uint64_t registration_generation,
                  const VirtualTableRegistry* virtual_tables = nullptr,
                  bool allow_virtual_tables = true) noexcept
      : functions_(&functions),
        collations_(collations),
        registration_generation_(registration_generation),
        virtual_tables_(virtual_tables),
        allow_virtual_tables_(allow_virtual_tables) {}

  [[nodiscard]] static BindEnvironment Core() noexcept;
  [[nodiscard]] const FunctionRegistry& functions() const noexcept { return *functions_; }
  [[nodiscard]] std::span<const Collation* const> collations() const noexcept {
    return collations_;
  }
  [[nodiscard]] std::uint64_t registration_generation() const noexcept {
    return registration_generation_;
  }
  [[nodiscard]] const VirtualTableRegistry* virtual_tables() const noexcept {
    return virtual_tables_;
  }
  [[nodiscard]] bool allow_virtual_tables() const noexcept { return allow_virtual_tables_; }
  [[nodiscard]] BindEnvironment WithAllowVirtualTables(bool allow) const noexcept {
    return BindEnvironment{*functions_, collations_, registration_generation_, virtual_tables_,
                           allow};
  }

 private:
  const FunctionRegistry* functions_;
  std::span<const Collation* const> collations_;
  std::uint64_t registration_generation_;
  const VirtualTableRegistry* virtual_tables_;
  bool allow_virtual_tables_;
};

struct BoundSelectHotSpans {
  const CatalogSnapshot* catalog = nullptr;
  std::span<const BoundQueryCore> query_cores{};
  std::span<const BoundSourceColumn> source_columns{};
  std::span<const BoundExpression> expressions{};
  std::span<const BoundCollation> collations{};
  std::span<const BoundAggregateFunction> aggregate_functions{};
  std::span<const BoundAggregateInvocation> aggregate_invocations{};
  bool has_all_core_collations = false;
};

class BoundSelect final {
 private:
  struct Impl;

 public:
  // Opaque reusable bound-select allocation detached from any SyntaxTree or CatalogSnapshot.
  class RecycledStorage final {
   public:
    RecycledStorage() noexcept;
    RecycledStorage(const RecycledStorage&) = delete;
    RecycledStorage& operator=(const RecycledStorage&) = delete;
    RecycledStorage(RecycledStorage&&) noexcept;
    RecycledStorage& operator=(RecycledStorage&&) noexcept;
    ~RecycledStorage();

    [[nodiscard]] bool empty() const noexcept { return impl_ == nullptr; }
    void Reset() noexcept;

   private:
    friend class BoundSelect;
    friend std::expected<BoundSelect, BindError> BindSelectStatementReusing(
        RecycledStorage& storage, SyntaxTree tree, CatalogSnapshotPtr catalog,
        BindEnvironment environment, BindOptions options);

    explicit RecycledStorage(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_{};
  };

  BoundSelect(const BoundSelect&) = delete;
  BoundSelect& operator=(const BoundSelect&) = delete;
  BoundSelect(BoundSelect&&) noexcept;
  BoundSelect& operator=(BoundSelect&&) noexcept;
  ~BoundSelect();

  using HotSpans = BoundSelectHotSpans;
  [[nodiscard]] const HotSpans* hot_spans_ptr() const noexcept {
    return impl_ != nullptr ? hot_spans_ : nullptr;
  }
  [[nodiscard]] bool has_all_core_collations() const noexcept {
    return hot_spans_->has_all_core_collations;
  }

  [[nodiscard]] RecycledStorage ReleaseStorageForReuse(
      SyntaxTree::RecycledStorage* syntax_storage = nullptr) && noexcept;

  [[nodiscard]] bool valid() const noexcept { return impl_ != nullptr; }
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept { return hot_spans_->catalog; }
  [[nodiscard]] std::uint64_t registration_generation() const noexcept;
  [[nodiscard]] std::span<const BoundTableSource> table_sources() const noexcept;
  [[nodiscard]] std::span<const BoundSourceColumn> source_columns() const noexcept {
    return hot_spans_->source_columns;
  }
  [[nodiscard]] std::span<const std::string> registered_collations() const noexcept;
  [[nodiscard]] std::span<const BoundCollation> collations() const noexcept {
    return hot_spans_->collations;
  }
  [[nodiscard]] std::span<const BoundScalarFunction> functions() const noexcept;
  [[nodiscard]] std::span<const BoundAggregateFunction> aggregate_functions() const noexcept {
    return hot_spans_->aggregate_functions;
  }
  [[nodiscard]] std::span<const BoundAggregateInvocation> aggregate_invocations() const noexcept {
    return hot_spans_->aggregate_invocations;
  }
  [[nodiscard]] std::span<const BoundParameter> parameters() const noexcept;
  [[nodiscard]] std::span<const BoundExpression> expressions() const noexcept {
    return hot_spans_->expressions;
  }
  [[nodiscard]] std::span<const BoundValuesGenerationRoot> native_values_generation_roots()
      const noexcept;
  [[nodiscard]] const BoundExpression& expression(BoundExpressionId id) const noexcept {
    if (id.value() >= hot_spans_->expressions.size()) {
      std::terminate();
    }
    return hot_spans_->expressions[id.value()];
  }
  void MaskColumnExpressionToNull(BoundExpressionId id) noexcept;
  [[nodiscard]] std::expected<void, BindError> RewriteSubqueries();
  [[nodiscard]] const BoundQuery& root_query() const noexcept;
  [[nodiscard]] const BoundQuery& query(BoundQueryId id) const noexcept;
  [[nodiscard]] std::size_t query_count() const noexcept;
  [[nodiscard]] std::span<const BoundQueryCore> query_cores() const noexcept {
    return hot_spans_->query_cores;
  }
  [[nodiscard]] std::span<const CompoundOperator> compound_operators() const noexcept;
  [[nodiscard]] std::span<const BoundCollationId> compound_collations() const noexcept;
  [[nodiscard]] std::span<const BoundResultColumn> result_columns() const noexcept;
  [[nodiscard]] std::size_t max_scalar_arg_count() const noexcept;
  [[nodiscard]] std::size_t max_aggregate_arg_count() const noexcept;
  [[nodiscard]] std::optional<BoundExpressionId> where_expression() const noexcept;
  [[nodiscard]] std::span<const BoundOrderingTerm> order_by() const noexcept;
  [[nodiscard]] const BoundLimit* limit() const noexcept;

 private:
  friend class binder_detail::StatementBinder;
  friend struct binder_detail::SubqueryRewriter;
  friend struct binder_detail::SubqueryDecorrelator;
  friend std::expected<bool, BindError> NativeBoundExpressionsEquivalent(
      const BoundSelect& owner, BoundExpressionId left_id, BoundExpressionId right_id);
  friend std::expected<bool, BindError> NativeBoundExpressionMatchesInteger(
      const BoundSelect& owner, BoundExpressionId id, std::int32_t value);
  friend std::expected<BoundSelect, BindError> BindSelectStatementReusing(
      RecycledStorage& storage, SyntaxTree tree, CatalogSnapshotPtr catalog,
      BindEnvironment environment, BindOptions options);

  friend class BoundQueryView;
  static inline constexpr HotSpans kEmptyHotSpans{};

  explicit BoundSelect(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
  const HotSpans* hot_spans_ = &kEmptyHotSpans;
};

[[nodiscard]] std::expected<bool, BindError> NativeBoundExpressionsEquivalent(
    const BoundSelect& owner, BoundExpressionId left_id, BoundExpressionId right_id);

[[nodiscard]] std::expected<bool, BindError> NativeBoundExpressionMatchesInteger(
    const BoundSelect& owner, BoundExpressionId id, std::int32_t value);

class LogicalQueryView;

class BoundQueryView final {
 public:
  explicit BoundQueryView(const BoundSelect& owner, BoundQueryId id = BoundQueryId{0}) noexcept
      : owner_(&owner),
        query_(owner.valid() && id.value() < owner.query_count() ? &owner.query(id) : nullptr),
        spans_(owner.hot_spans_) {}

  [[nodiscard]] bool valid() const noexcept { return query_ != nullptr && owner_->valid(); }
  [[nodiscard]] const BoundSelect& owner() const noexcept { return *owner_; }
  [[nodiscard]] const BoundQuery& query() const noexcept {
    if (query_ == nullptr || !owner_->valid()) {
      std::terminate();
    }
    return *query_;
  }
  [[nodiscard]] Utf8View source() const noexcept { return owner_->source(); }
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept { return spans_->catalog; }
  [[nodiscard]] bool has_all_core_collations() const noexcept {
    return spans_->has_all_core_collations;
  }
  [[nodiscard]] std::span<const BoundQueryCore> query_cores() const noexcept {
    const BoundQuery& q = query();
    return spans_->query_cores.subspan(q.core_begin, q.core_count);
  }
  [[nodiscard]] std::span<const BoundTableSource> table_sources() const noexcept {
    const auto cores = query_cores();
    const auto* core = cores.empty() ? nullptr : std::get_if<BoundSelectCore>(&cores.front());
    return core != nullptr ? std::span<const BoundTableSource>{core->table_sources}
                           : std::span<const BoundTableSource>{};
  }
  [[nodiscard]] std::optional<BoundExpressionId> where_expression() const noexcept {
    const auto cores = query_cores();
    const auto* core = cores.empty() ? nullptr : std::get_if<BoundSelectCore>(&cores.front());
    return core != nullptr ? core->where : std::nullopt;
  }
  [[nodiscard]] std::span<const BoundSourceColumn> source_columns() const noexcept {
    return spans_->source_columns;
  }
  [[nodiscard]] std::span<const BoundParameter> parameters() const noexcept {
    return owner_->parameters();
  }
  [[nodiscard]] std::span<const BoundExpression> expressions() const noexcept {
    return spans_->expressions;
  }
  [[nodiscard]] const BoundExpression& expression(BoundExpressionId id) const noexcept {
    if (id.value() >= spans_->expressions.size()) {
      std::terminate();
    }
    return spans_->expressions[id.value()];
  }
  [[nodiscard]] std::span<const std::string> registered_collations() const noexcept {
    return owner_->registered_collations();
  }
  [[nodiscard]] std::span<const BoundCollation> collations() const noexcept {
    return spans_->collations;
  }
  [[nodiscard]] std::span<const BoundScalarFunction> functions() const noexcept {
    return owner_->functions();
  }
  [[nodiscard]] std::span<const BoundAggregateFunction> aggregate_functions() const noexcept {
    return spans_->aggregate_functions;
  }
  [[nodiscard]] std::span<const BoundAggregateInvocation> aggregate_invocations() const noexcept {
    return spans_->aggregate_invocations;
  }
  [[nodiscard]] std::span<const CompoundOperator> compound_operators() const noexcept {
    return query().compound_operators;
  }
  [[nodiscard]] std::span<const BoundCollationId> compound_collations() const noexcept {
    return query().compound_collations;
  }
  [[nodiscard]] std::span<const BoundResultColumn> result_columns() const noexcept {
    return query().output_columns;
  }
  [[nodiscard]] std::span<const BoundOrderingTerm> order_by() const noexcept {
    return query().order_by;
  }
  [[nodiscard]] const BoundLimit* limit() const noexcept {
    const BoundQuery& q = query();
    return q.limit.has_value() ? &*q.limit : nullptr;
  }

 private:
  friend class LogicalQueryView;

  BoundQueryView(const BoundSelect& owner, const BoundQuery* query) noexcept
      : owner_(&owner), query_(query), spans_(owner.hot_spans_) {}

  const BoundSelect* owner_;
  const BoundQuery* query_;
  const BoundSelect::HotSpans* spans_;
};

using BindSelectResult = std::expected<BoundSelect, BindError>;

[[nodiscard]] BindSelectResult BindSelectStatement(
    SyntaxTree tree, CatalogSnapshotPtr catalog,
    BindEnvironment environment = BindEnvironment::Core(), BindOptions options = {});

[[nodiscard]] BindSelectResult BindSelectStatementReusing(
    BoundSelect::RecycledStorage& storage, SyntaxTree tree, CatalogSnapshotPtr catalog,
    BindEnvironment environment = BindEnvironment::Core(), BindOptions options = {});

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BINDER_BOUND_SELECT_HPP_
