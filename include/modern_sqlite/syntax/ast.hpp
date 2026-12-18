#ifndef MODERN_SQLITE_SYNTAX_AST_HPP_
#define MODERN_SQLITE_SYNTAX_AST_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

struct ExpressionId {
  std::size_t value = 0;

  constexpr auto operator<=>(const ExpressionId&) const noexcept = default;
};

struct SelectQueryId {
  std::size_t value = 0;

  constexpr auto operator<=>(const SelectQueryId&) const noexcept = default;
};

inline constexpr std::size_t kMaximumExpressionConstructionDepth = 1000;

enum class SortOrder : std::uint8_t {
  Default,
  Ascending,
  Descending,
};

enum class NullOrder : std::uint8_t {
  Default,
  First,
  Last,
};

struct OrderingTerm {
  SourceSpan span;
  ExpressionId expression;
  SortOrder order = SortOrder::Default;
  NullOrder null_order = NullOrder::Default;
};

// Inline-2 span vector avoiding per-identifier heap allocations for 1- and 2-part names.
class SmallSpanVector final {
 public:
  static constexpr std::size_t kInlineCapacity = 2U;

  SmallSpanVector() = default;

  explicit SmallSpanVector(SourceSpan single) noexcept : inline_{single, {}}, inline_size_(1U) {}

  SmallSpanVector(SourceSpan first, SourceSpan second) noexcept
      : inline_{first, second}, inline_size_(2U) {}

  SmallSpanVector(std::initializer_list<SourceSpan> init) {
    for (const SourceSpan span : init) {
      push_back(span);
    }
  }

  SmallSpanVector(std::vector<SourceSpan> values) {
    if (values.size() <= kInlineCapacity) {
      for (const SourceSpan span : values) {
        inline_[inline_size_++] = span;
      }
    } else {
      overflow_ = std::make_unique<std::vector<SourceSpan>>(std::move(values));
    }
  }

  SmallSpanVector(const SmallSpanVector& other)
      : inline_(other.inline_),
        overflow_(other.overflow_ != nullptr
                      ? std::make_unique<std::vector<SourceSpan>>(*other.overflow_)
                      : nullptr),
        inline_size_(other.inline_size_) {}

  SmallSpanVector& operator=(const SmallSpanVector& other) {
    if (this != &other) {
      std::unique_ptr<std::vector<SourceSpan>> next_overflow =
          other.overflow_ != nullptr ? std::make_unique<std::vector<SourceSpan>>(*other.overflow_)
                                     : nullptr;
      inline_ = other.inline_;
      overflow_ = std::move(next_overflow);
      inline_size_ = other.inline_size_;
    }
    return *this;
  }

  SmallSpanVector(SmallSpanVector&& other) noexcept
      : inline_(other.inline_),
        overflow_(std::move(other.overflow_)),
        inline_size_(std::exchange(other.inline_size_, std::uint8_t{0})) {}

  SmallSpanVector& operator=(SmallSpanVector&& other) noexcept {
    if (this != &other) {
      inline_ = other.inline_;
      overflow_ = std::move(other.overflow_);
      inline_size_ = std::exchange(other.inline_size_, std::uint8_t{0});
    }
    return *this;
  }

  ~SmallSpanVector() = default;

  [[nodiscard]] bool empty() const noexcept { return size() == 0U; }
  [[nodiscard]] std::size_t size() const noexcept {
    return overflow_ != nullptr ? overflow_->size() : static_cast<std::size_t>(inline_size_);
  }
  [[nodiscard]] const SourceSpan* data() const noexcept {
    return overflow_ != nullptr ? overflow_->data() : inline_.data();
  }
  [[nodiscard]] SourceSpan* data() noexcept {
    return overflow_ != nullptr ? overflow_->data() : inline_.data();
  }
  [[nodiscard]] const SourceSpan* begin() const noexcept { return data(); }
  [[nodiscard]] const SourceSpan* end() const noexcept { return data() + size(); }
  [[nodiscard]] SourceSpan* begin() noexcept { return data(); }
  [[nodiscard]] SourceSpan* end() noexcept { return data() + size(); }
  [[nodiscard]] const SourceSpan& front() const noexcept { return data()[0]; }
  [[nodiscard]] SourceSpan& front() noexcept { return data()[0]; }
  [[nodiscard]] const SourceSpan& back() const noexcept { return data()[size() - 1U]; }
  [[nodiscard]] SourceSpan& back() noexcept { return data()[size() - 1U]; }
  [[nodiscard]] const SourceSpan& operator[](std::size_t idx) const noexcept { return data()[idx]; }
  [[nodiscard]] SourceSpan& operator[](std::size_t idx) noexcept { return data()[idx]; }

  void push_back(SourceSpan span) {
    if (overflow_ == nullptr && inline_size_ < kInlineCapacity) [[likely]] {
      inline_[inline_size_++] = span;
      return;
    }
    PushOverflow(span);
  }

  void clear() noexcept {
    overflow_.reset();
    inline_size_ = 0U;
  }

  [[nodiscard]] bool operator==(const SmallSpanVector& other) const noexcept {
    return std::ranges::equal(*this, other);
  }

 private:
  void PushOverflow(SourceSpan span) {
    if (overflow_ != nullptr) {
      overflow_->push_back(span);
      return;
    }
    auto vec = std::make_unique<std::vector<SourceSpan>>();
    vec->reserve(kInlineCapacity + 2U);
    vec->push_back(inline_[0]);
    vec->push_back(inline_[1]);
    vec->push_back(span);
    overflow_ = std::move(vec);
    inline_size_ = 0U;
  }

  std::array<SourceSpan, kInlineCapacity> inline_{};
  std::unique_ptr<std::vector<SourceSpan>> overflow_;
  std::uint8_t inline_size_ = 0U;
};

template <typename T>
class OptionalBox final {
 public:
  OptionalBox() noexcept = default;
  OptionalBox(std::nullopt_t) noexcept {}
  OptionalBox(const T& value) : ptr_(std::make_unique<T>(value)) {}
  OptionalBox(T&& value) : ptr_(std::make_unique<T>(std::move(value))) {}
  OptionalBox(std::optional<T> opt)
      : ptr_(opt.has_value() ? std::make_unique<T>(std::move(*opt)) : nullptr) {}

  OptionalBox(const OptionalBox& other)
      : ptr_(other.ptr_ != nullptr ? std::make_unique<T>(*other.ptr_) : nullptr) {}
  OptionalBox& operator=(const OptionalBox& other) {
    if (this != &other) {
      ptr_ = other.ptr_ != nullptr ? std::make_unique<T>(*other.ptr_) : nullptr;
    }
    return *this;
  }
  OptionalBox(OptionalBox&&) noexcept = default;
  OptionalBox& operator=(OptionalBox&&) noexcept = default;
  OptionalBox& operator=(std::nullopt_t) noexcept {
    ptr_.reset();
    return *this;
  }
  ~OptionalBox() = default;

  template <typename... Args>
  T& emplace(Args&&... args) {
    ptr_ = std::make_unique<T>(std::forward<Args>(args)...);
    return *ptr_;
  }

  [[nodiscard]] bool has_value() const noexcept { return ptr_ != nullptr; }
  [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }
  [[nodiscard]] const T& operator*() const noexcept { return *ptr_; }
  [[nodiscard]] T& operator*() noexcept { return *ptr_; }
  [[nodiscard]] const T* operator->() const noexcept { return ptr_.get(); }
  [[nodiscard]] T* operator->() noexcept { return ptr_.get(); }

  void reset() noexcept { ptr_.reset(); }

  [[nodiscard]] bool operator==(const OptionalBox& other) const
      noexcept(noexcept(*ptr_ == *other.ptr_))
    requires std::equality_comparable<T>
  {
    if (ptr_ == nullptr && other.ptr_ == nullptr) {
      return true;
    }
    if (ptr_ == nullptr || other.ptr_ == nullptr) {
      return false;
    }
    return *ptr_ == *other.ptr_;
  }

  [[nodiscard]] auto operator<=>(const OptionalBox& other) const
      noexcept(noexcept(*ptr_ <=> *other.ptr_))
    requires std::three_way_comparable<T>
  {
    using Order = std::compare_three_way_result_t<T>;
    if (ptr_ == nullptr && other.ptr_ == nullptr) {
      return Order::equivalent;
    }
    if (ptr_ == nullptr) {
      return Order::less;
    }
    if (other.ptr_ == nullptr) {
      return Order::greater;
    }
    return *ptr_ <=> *other.ptr_;
  }

 private:
  std::unique_ptr<T> ptr_;
};

struct QualifiedName {
  SourceSpan span;
  SmallSpanVector parts;
};

enum class LiteralKind : std::uint8_t {
  Null,
  Integer,
  Real,
  String,
  Blob,
  CurrentDate,
  CurrentTime,
  CurrentTimestamp,
  True,
  False,
};

enum class UnaryOperator : std::uint8_t {
  Positive,
  Negative,
  BitwiseNot,
  Not,
};

enum class BinaryOperator : std::uint8_t {
  Or,
  And,
  Less,
  LessOrEqual,
  Greater,
  GreaterOrEqual,
  Equal,
  NotEqual,
  Is,
  IsNot,
  Add,
  Subtract,
  Multiply,
  Divide,
  Remainder,
  LeftShift,
  RightShift,
  BitwiseAnd,
  BitwiseOr,
  Concatenate,
  JsonExtract,
  JsonExtractText,
  Like,
  NotLike,
  Glob,
  NotGlob,
  Regexp,
  NotRegexp,
  Match,
  NotMatch,
};

struct LiteralExpression {
  LiteralKind kind = LiteralKind::Null;
  SourceSpan token;
};

struct VariableExpression {
  SourceSpan token;
};

struct IdentifierExpression {
  QualifiedName name;
};

struct WildcardExpression {
  SourceSpan asterisk;
  std::optional<QualifiedName> qualifier{};
};

struct UnaryExpression {
  UnaryOperator op = UnaryOperator::Positive;
  SourceSpan operator_span;
  ExpressionId operand;
};

struct BinaryExpression {
  BinaryOperator op = BinaryOperator::Add;
  SourceSpan operator_span;
  ExpressionId left;
  ExpressionId right;
  std::optional<ExpressionId> escape{};
};

enum class WindowFrameUnits : std::uint8_t {
  Range,
  Rows,
  Groups,
};

enum class WindowFrameBoundKind : std::uint8_t {
  UnboundedPreceding,
  Preceding,
  CurrentRow,
  Following,
  UnboundedFollowing,
};

enum class WindowFrameExclude : std::uint8_t {
  NoOthers,
  CurrentRow,
  Group,
  Ties,
};

struct WindowFrameBound {
  SourceSpan span{};
  WindowFrameBoundKind kind = WindowFrameBoundKind::CurrentRow;
  std::optional<ExpressionId> offset{};
};

struct WindowFrameSpec {
  SourceSpan span{};
  WindowFrameUnits units = WindowFrameUnits::Range;
  WindowFrameBound start{};
  WindowFrameBound end{};
  WindowFrameExclude exclude = WindowFrameExclude::NoOthers;
};

struct WindowSpecification {
  SourceSpan span{};
  bool bare_name = false;
  std::optional<SourceSpan> base_name{};
  std::vector<ExpressionId> partition_by{};
  std::vector<OrderingTerm> order_by{};
  std::optional<WindowFrameSpec> frame{};
};

struct NamedWindowDefinition {
  SourceSpan span{};
  SourceSpan name{};
  WindowSpecification specification{};
};

struct FunctionCallExpression {
  QualifiedName name;
  std::vector<ExpressionId> arguments{};
  bool distinct = false;
  std::vector<OrderingTerm> order_by{};
  std::optional<ExpressionId> filter{};
  OptionalBox<WindowSpecification> over{};
};

struct CollateExpression {
  ExpressionId operand;
  SourceSpan keyword;
  SourceSpan collation;
};

struct CastExpression {
  ExpressionId operand;
  SourceSpan as_keyword;
  SourceSpan type_name;
};

struct NullTestExpression {
  ExpressionId operand;
  SourceSpan operator_span;
  bool negated = false;
};

struct BetweenExpression {
  ExpressionId operand;
  ExpressionId low;
  ExpressionId high;
  SourceSpan operator_span;
  SourceSpan and_span;
  bool negated = false;
};

struct CaseWhenClause {
  ExpressionId when;
  ExpressionId then;
};

struct CaseExpression {
  std::optional<ExpressionId> base{};
  std::vector<CaseWhenClause> branches{};
  std::optional<ExpressionId> else_expression{};
};

struct ParenthesizedExpression {
  ExpressionId inner;
};

enum class SubqueryKind : std::uint8_t {
  Scalar,
  Exists,
  Membership,
};

struct SubqueryExpression {
  SelectQueryId query;
  SubqueryKind kind = SubqueryKind::Scalar;
};

struct InExpression {
  ExpressionId operand;
  std::vector<ExpressionId> values{};
  SourceSpan operator_span;
  SourceSpan list_span;
  bool negated = false;
  bool has_local_function = false;
};

enum class RaiseAction : std::uint8_t {
  Ignore,
  Rollback,
  Abort,
  Fail,
};

struct RaiseExpression {
  RaiseAction action = RaiseAction::Ignore;
  std::optional<ExpressionId> message{};
};

using ExpressionPayload =
    std::variant<LiteralExpression, VariableExpression, IdentifierExpression, WildcardExpression,
                 UnaryExpression, BinaryExpression, FunctionCallExpression, CollateExpression,
                 CastExpression, NullTestExpression, BetweenExpression, CaseExpression,
                 ParenthesizedExpression, SubqueryExpression, InExpression, RaiseExpression>;

struct Expression {
  SourceSpan span;
  ExpressionPayload payload;
};

// Visits direct ExpressionId children of expr; does not descend into SubqueryExpression::query or
// FunctionCallExpression::over (WindowSpecification).
template <typename Fn>
void ForEachDirectExpressionChild(const Expression& expr, Fn&& fn) {
  std::visit(
      [&](const auto& payload) {
        using P = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<P, UnaryExpression> || std::is_same_v<P, CollateExpression> ||
                      std::is_same_v<P, CastExpression> || std::is_same_v<P, NullTestExpression>) {
          fn(payload.operand);
        } else if constexpr (std::is_same_v<P, ParenthesizedExpression>) {
          fn(payload.inner);
        } else if constexpr (std::is_same_v<P, BinaryExpression>) {
          fn(payload.left);
          fn(payload.right);
          if (payload.escape.has_value()) {
            fn(*payload.escape);
          }
        } else if constexpr (std::is_same_v<P, BetweenExpression>) {
          fn(payload.operand);
          fn(payload.low);
          fn(payload.high);
        } else if constexpr (std::is_same_v<P, CaseExpression>) {
          if (payload.base.has_value()) {
            fn(*payload.base);
          }
          for (const CaseWhenClause& br : payload.branches) {
            fn(br.when);
            fn(br.then);
          }
          if (payload.else_expression.has_value()) {
            fn(*payload.else_expression);
          }
        } else if constexpr (std::is_same_v<P, InExpression>) {
          fn(payload.operand);
          for (const ExpressionId v : payload.values) {
            fn(v);
          }
        } else if constexpr (std::is_same_v<P, FunctionCallExpression>) {
          for (const ExpressionId arg : payload.arguments) {
            fn(arg);
          }
          for (const OrderingTerm& ord : payload.order_by) {
            fn(ord.expression);
          }
          if (payload.filter.has_value()) {
            fn(*payload.filter);
          }
        } else if constexpr (std::is_same_v<P, RaiseExpression>) {
          if (payload.message.has_value()) {
            fn(*payload.message);
          }
        }
      },
      expr.payload);
}

[[nodiscard]] bool IsPatternOperation(BinaryOperator operation) noexcept;
template <typename ChildPresence>
[[nodiscard]] bool ExpressionHasLocalFunction(const Expression& expression,
                                              const ChildPresence& child_presence) {
  return std::visit(
      [&](const auto& payload) -> bool {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
          return true;
        } else if constexpr (std::is_same_v<Payload, LiteralExpression>) {
          return payload.kind == LiteralKind::CurrentDate ||
                 payload.kind == LiteralKind::CurrentTime ||
                 payload.kind == LiteralKind::CurrentTimestamp;
        } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                             std::is_same_v<Payload, CastExpression> ||
                             std::is_same_v<Payload, NullTestExpression>) {
          return child_presence(payload.operand);
        } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
          return child_presence(payload.operand) || child_presence(payload.low) ||
                 child_presence(payload.high);
        } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
          if (payload.base.has_value() && child_presence(*payload.base)) {
            return true;
          }
          for (const CaseWhenClause& branch : payload.branches) {
            if (child_presence(branch.when) || child_presence(branch.then)) {
              return true;
            }
          }
          return payload.else_expression.has_value() && child_presence(*payload.else_expression);
        } else if constexpr (std::is_same_v<Payload, CollateExpression>) {
          // Native COLLATE initializes flags instead of propagating its operand's flags.
          return false;
        } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
          return IsPatternOperation(payload.op) || child_presence(payload.left) ||
                 child_presence(payload.right);
        } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
          return child_presence(payload.inner);
        } else if constexpr (std::is_same_v<Payload, InExpression>) {
          return payload.has_local_function;
        } else if constexpr (std::is_same_v<Payload, RaiseExpression>) {
          return payload.message.has_value() && child_presence(*payload.message);
        } else {
          return false;
        }
      },
      expression.payload);
}

// Requires validated expression references; does not enter child SELECTs.
[[nodiscard]] bool ExpressionHasLocalFunction(std::span<const Expression> expressions,
                                              ExpressionId id);

enum class SelectQuantifier : std::uint8_t {
  Default,
  All,
  Distinct,
};

enum class ConflictAction : std::uint8_t {
  Default,
  Rollback,
  Abort,
  Fail,
  Ignore,
  Replace,
};

enum class LimitSyntax : std::uint8_t {
  LimitOnly,
  OffsetKeyword,
  Comma,
};

struct ResultColumn {
  SourceSpan span;
  ExpressionId expression;
  std::optional<SourceSpan> alias{};
};

inline constexpr std::size_t kMaximumSelectSources = 64;

enum class SourceJoinKind : std::uint8_t {
  First,
  Comma,
  Cross,
  Inner,
  Left,
  Right,
  Full,
};

[[nodiscard]] constexpr bool SourceJoinPreservesLeft(SourceJoinKind kind) noexcept {
  return kind == SourceJoinKind::Left || kind == SourceJoinKind::Full;
}

[[nodiscard]] constexpr bool SourceJoinPreservesRight(SourceJoinKind kind) noexcept {
  return kind == SourceJoinKind::Right || kind == SourceJoinKind::Full;
}

struct JoinUsingClause {
  SourceSpan span;
  std::vector<SourceSpan> columns;
};

enum class IndexHintKind : std::uint8_t {
  None,
  NotIndexed,
  IndexedBy,
};

struct IndexHint {
  IndexHintKind kind = IndexHintKind::None;
  SourceSpan span{};
  std::optional<SourceSpan> index_name{};
};

struct TableSource {
  SourceSpan span;
  QualifiedName name{};
  std::optional<SelectQueryId> subquery{};
  std::optional<SourceSpan> subquery_span{};
  bool is_parenthesized_join = false;
  bool is_table_function = false;
  std::optional<SourceSpan> function_span{};
  std::vector<ExpressionId> function_arguments{};
  std::optional<SourceSpan> alias{};
  IndexHint index_hint{};
  SourceJoinKind join = SourceJoinKind::First;
  std::optional<SourceSpan> join_span{};
  std::optional<ExpressionId> on{};
  bool natural = false;
  std::optional<JoinUsingClause> using_clause{};
};

struct LimitClause {
  SourceSpan span;
  ExpressionId limit;
  std::optional<ExpressionId> offset{};
  LimitSyntax syntax = LimitSyntax::LimitOnly;
};

template <typename ExpressionHeight>
[[nodiscard]] std::size_t LimitExpressionHeight(const LimitClause& limit,
                                                const ExpressionHeight& expression_height) {
  std::size_t height = expression_height(limit.limit);
  if (limit.offset.has_value()) {
    height = std::max(height, expression_height(*limit.offset));
  }
  return std::min(height, kMaximumExpressionConstructionDepth) + 1U;
}

enum class CompoundOperator : std::uint8_t {
  Union,
  UnionAll,
  Intersect,
  Except,
};

struct SelectCore {
  SourceSpan span;
  SelectQuantifier quantifier = SelectQuantifier::Default;
  std::vector<ResultColumn> result_columns;
  std::vector<TableSource> from{};
  std::optional<ExpressionId> where{};
  std::vector<ExpressionId> group_by{};
  std::optional<ExpressionId> having{};
  std::vector<NamedWindowDefinition> windows{};
};

struct ValuesCore {
  SourceSpan span;
  std::vector<std::vector<ExpressionId>> rows;
};

using QueryCore = std::variant<SelectCore, ValuesCore>;

struct CompoundTerm {
  SourceSpan span;
  CompoundOperator operation = CompoundOperator::Union;
  QueryCore core;
};

enum class CteMaterialization : std::uint8_t {
  Default,
  Materialized,
  NotMaterialized,
};

struct CommonTableExpression {
  SourceSpan span;
  SourceSpan name;
  std::vector<SourceSpan> columns{};
  CteMaterialization materialization = CteMaterialization::Default;
  SelectQueryId query{};
  SourceSpan query_span{};
};

struct WithClause {
  SourceSpan span;
  bool recursive = false;
  std::vector<CommonTableExpression> expressions{};
};

struct SelectStatement {
  SourceSpan span;
  QueryCore first;
  std::vector<CompoundTerm> compounds{};
  std::vector<OrderingTerm> order_by{};
  std::optional<LimitClause> limit{};
  std::optional<WithClause> with_clause{};
};

template <typename ExpressionHeight>
[[nodiscard]] std::size_t SelectExpressionHeight(const SelectStatement& query,
                                                 const ExpressionHeight& expression_height) {
  std::size_t height = 0;
  const auto include = [&height, &expression_height](ExpressionId expression) {
    height = std::max(height, expression_height(expression));
  };
  const auto include_core = [&include](const QueryCore& core) {
    std::visit(
        [&include](const auto& value) {
          using Core = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<Core, SelectCore>) {
            for (const ResultColumn& result : value.result_columns) {
              include(result.expression);
            }
            for (const TableSource& source : value.from) {
              for (const ExpressionId arg : source.function_arguments) {
                include(arg);
              }
            }
            if (value.where.has_value()) {
              include(*value.where);
            }
            for (const ExpressionId group : value.group_by) {
              include(group);
            }
            if (value.having.has_value()) {
              include(*value.having);
            }
            for (const NamedWindowDefinition& window : value.windows) {
              for (const ExpressionId partition : window.specification.partition_by) {
                include(partition);
              }
              for (const OrderingTerm& order : window.specification.order_by) {
                include(order.expression);
              }
              if (window.specification.frame.has_value()) {
                if (window.specification.frame->start.offset.has_value()) {
                  include(*window.specification.frame->start.offset);
                }
                if (window.specification.frame->end.offset.has_value()) {
                  include(*window.specification.frame->end.offset);
                }
              }
            }
          } else {
            for (const auto& row : value.rows) {
              for (const ExpressionId expression : row) {
                include(expression);
              }
            }
          }
        },
        core);
  };
  include_core(query.first);
  for (const CompoundTerm& compound : query.compounds) {
    include_core(compound.core);
  }
  for (const OrderingTerm& order : query.order_by) {
    include(order.expression);
  }
  if (query.limit.has_value()) {
    height = std::max(height, LimitExpressionHeight(*query.limit, expression_height));
  }
  return height;
}

struct IndexedTerm {
  SourceSpan span;
  ExpressionId expression;
  std::optional<SourceSpan> collation{};
  SortOrder order = SortOrder::Default;
};

struct PrimaryKeyColumnConstraint {
  SortOrder order = SortOrder::Default;
  ConflictAction conflict = ConflictAction::Default;
  bool autoincrement = false;
};

struct NullColumnConstraint {
  ConflictAction conflict = ConflictAction::Default;
};

struct NotNullColumnConstraint {
  ConflictAction conflict = ConflictAction::Default;
};

struct UniqueColumnConstraint {
  ConflictAction conflict = ConflictAction::Default;
};

struct CheckColumnConstraint {
  ExpressionId expression;
};

struct DefaultColumnConstraint {
  ExpressionId expression;
};

struct CollateColumnConstraint {
  SourceSpan collation;
};

enum class ForeignKeyAction : std::uint8_t {
  NoAction,
  Restrict,
  SetNull,
  SetDefault,
  Cascade,
};

enum class ForeignKeyDeferrable : std::uint8_t {
  None,
  DeferrableInitiallyImmediate,
  DeferrableInitiallyDeferred,
};

struct ForeignKeyClause {
  SourceSpan span;
  SourceSpan parent_table;
  std::vector<SourceSpan> parent_columns{};
  ForeignKeyAction on_delete = ForeignKeyAction::NoAction;
  ForeignKeyAction on_update = ForeignKeyAction::NoAction;
  ForeignKeyDeferrable deferrable = ForeignKeyDeferrable::None;
};

struct ForeignKeyColumnConstraint {
  ForeignKeyClause clause;
};

struct DeferrableColumnConstraint {
  ForeignKeyDeferrable deferrable = ForeignKeyDeferrable::None;
};

enum class GeneratedColumnStorage : std::uint8_t {
  Virtual,
  Stored,
};

struct GeneratedColumnConstraint {
  ExpressionId expression;
  GeneratedColumnStorage storage = GeneratedColumnStorage::Virtual;
};

using ColumnConstraintPayload =
    std::variant<PrimaryKeyColumnConstraint, NullColumnConstraint, NotNullColumnConstraint,
                 UniqueColumnConstraint, CheckColumnConstraint, DefaultColumnConstraint,
                 CollateColumnConstraint, ForeignKeyColumnConstraint, DeferrableColumnConstraint,
                 GeneratedColumnConstraint>;

struct ColumnConstraint {
  SourceSpan span;
  std::optional<SourceSpan> name{};
  ColumnConstraintPayload payload;
};

struct ColumnDefinition {
  SourceSpan span;
  SourceSpan name;
  std::optional<SourceSpan> type_name{};
  std::vector<ColumnConstraint> constraints{};
};

struct PrimaryKeyTableConstraint {
  std::vector<IndexedTerm> terms;
  ConflictAction conflict = ConflictAction::Default;
  bool autoincrement = false;
};

struct UniqueTableConstraint {
  std::vector<IndexedTerm> terms;
  ConflictAction conflict = ConflictAction::Default;
};

struct CheckTableConstraint {
  ExpressionId expression;
};

struct ForeignKeyTableConstraint {
  std::vector<SourceSpan> columns;
  ForeignKeyClause clause;
};

using TableConstraintPayload = std::variant<PrimaryKeyTableConstraint, UniqueTableConstraint,
                                            CheckTableConstraint, ForeignKeyTableConstraint>;

struct TableConstraint {
  SourceSpan span;
  std::optional<SourceSpan> name{};
  TableConstraintPayload payload;
};

struct CreateTableStatement {
  SourceSpan span;
  bool temporary = false;
  bool if_not_exists = false;
  QualifiedName name;
  std::vector<ColumnDefinition> columns;
  std::vector<TableConstraint> constraints{};
  bool without_rowid = false;
  bool strict = false;
  std::optional<SelectQueryId> as_query{};
};

struct CreateIndexStatement {
  SourceSpan span;
  bool unique = false;
  bool if_not_exists = false;
  QualifiedName name;
  QualifiedName table;
  std::vector<IndexedTerm> terms;
  std::optional<ExpressionId> where{};
};

struct AnalyzeStatement {
  SourceSpan span;
  std::optional<QualifiedName> target{};
};

struct InsertValuesSource {
  SourceSpan span;
  std::vector<ExpressionId> values;
};

struct InsertSelectSource {
  SourceSpan span;
  SelectQueryId query;
};

struct InsertDefaultValuesSource {
  SourceSpan span;
};

using InsertSource =
    std::variant<InsertValuesSource, InsertSelectSource, InsertDefaultValuesSource>;

struct UpdateAssignment {
  SourceSpan span;
  SourceSpan column;
  std::vector<SourceSpan> columns{};
  ExpressionId expression;
  std::vector<ExpressionId> tuple_expressions{};

  [[nodiscard]] bool is_column_list() const noexcept { return !columns.empty(); }
  [[nodiscard]] std::size_t column_count() const noexcept {
    return columns.empty() ? 1U : columns.size();
  }
  [[nodiscard]] SourceSpan column_span(std::size_t index) const noexcept {
    return columns.empty() ? column : columns[index];
  }
};

struct UpsertClause {
  SourceSpan span;
  std::vector<IndexedTerm> conflict_target{};
  std::optional<ExpressionId> target_where{};
  bool is_do_update = false;
  std::vector<UpdateAssignment> update_assignments{};
  std::optional<ExpressionId> update_where{};
};

struct InsertStatement {
  SourceSpan span;
  ConflictAction conflict = ConflictAction::Default;
  QualifiedName table;
  std::optional<SourceSpan> alias{};
  std::vector<SourceSpan> columns;
  InsertSource source;
  std::optional<WithClause> with_clause{};
  std::vector<UpsertClause> upserts{};
  std::vector<ResultColumn> returning{};
};

struct UpdateStatement {
  SourceSpan span;
  ConflictAction conflict = ConflictAction::Default;
  QualifiedName table;
  std::optional<SourceSpan> alias{};
  IndexHint index_hint{};
  std::vector<UpdateAssignment> assignments;
  std::vector<TableSource> from{};
  std::optional<SourceSpan> from_span{};
  std::optional<ExpressionId> where{};
  std::optional<WithClause> with_clause{};
  std::vector<ResultColumn> returning{};
};

struct DeleteStatement {
  SourceSpan span;
  QualifiedName table;
  std::optional<SourceSpan> alias{};
  IndexHint index_hint{};
  std::optional<ExpressionId> where{};
  std::optional<WithClause> with_clause{};
  std::vector<ResultColumn> returning{};
};

enum class BeginTransactionMode : std::uint8_t {
  Deferred,
  Immediate,
  Exclusive,
  Concurrent,
};

enum class CommitTransactionSyntax : std::uint8_t {
  Commit,
  End,
};

struct BeginTransactionStatement {
  SourceSpan span;
  BeginTransactionMode mode = BeginTransactionMode::Deferred;
  bool transaction_keyword = false;
};

struct CommitTransactionStatement {
  SourceSpan span;
  CommitTransactionSyntax syntax = CommitTransactionSyntax::Commit;
  bool transaction_keyword = false;
};

struct RollbackTransactionStatement {
  SourceSpan span;
  bool transaction_keyword = false;
};

struct SavepointStatement {
  SourceSpan span;
  SourceSpan name;
};

struct ReleaseSavepointStatement {
  SourceSpan span;
  SourceSpan name;
  bool savepoint_keyword = false;
};

struct RollbackToSavepointStatement {
  SourceSpan span;
  SourceSpan name;
  bool transaction_keyword = false;
  bool savepoint_keyword = false;
};

struct CreateViewStatement {
  SourceSpan span;
  bool temporary = false;
  bool if_not_exists = false;
  QualifiedName name;
  std::vector<SourceSpan> columns{};
  SelectQueryId query{};
};

enum class TriggerTiming : std::uint8_t {
  Before,
  After,
  InsteadOf,
};

enum class TriggerEvent : std::uint8_t {
  Insert,
  Delete,
  Update,
};

using TriggerBodyStatement =
    std::variant<SelectQueryId, InsertStatement, UpdateStatement, DeleteStatement>;

struct CreateTriggerStatement {
  SourceSpan span;
  bool temporary = false;
  bool if_not_exists = false;
  QualifiedName name;
  TriggerTiming timing = TriggerTiming::Before;
  TriggerEvent event = TriggerEvent::Insert;
  std::vector<SourceSpan> update_columns{};
  QualifiedName target;
  bool for_each_row = false;
  std::optional<ExpressionId> when{};
  std::vector<TriggerBodyStatement> body{};
};

enum class DropObjectKind : std::uint8_t {
  Table,
  Index,
  View,
  Trigger,
};

struct DropStatement {
  SourceSpan span;
  DropObjectKind kind = DropObjectKind::View;
  bool if_exists = false;
  QualifiedName name;
};

struct PragmaStatement {
  SourceSpan span;
  QualifiedName name;
  std::optional<SourceSpan> value{};
  bool has_value = false;
  bool is_call_syntax = false;
};

struct AlterTableRenameTable {
  SourceSpan new_name;
};

struct AlterTableRenameColumn {
  SourceSpan old_name;
  SourceSpan new_name;
};

struct AlterTableAddColumn {
  ColumnDefinition column;
};

struct AlterTableDropColumn {
  SourceSpan column_name;
};

using AlterTableAction = std::variant<AlterTableRenameTable, AlterTableRenameColumn,
                                      AlterTableAddColumn, AlterTableDropColumn>;

struct AlterTableStatement {
  SourceSpan span;
  QualifiedName table;
  AlterTableAction action;
};

struct CreateVirtualTableStatement {
  SourceSpan span;
  bool if_not_exists = false;
  QualifiedName name;
  SourceSpan module_name;
  std::vector<SourceSpan> module_arguments{};
};

struct ReindexStatement {
  SourceSpan span;
  std::optional<QualifiedName> target{};
};

struct AttachDatabaseStatement {
  SourceSpan span;
  ExpressionId file_expression;
  SourceSpan schema_name;
};

struct DetachDatabaseStatement {
  SourceSpan span;
  SourceSpan schema_name;
};

struct VacuumStatement {
  SourceSpan span;
  std::optional<SourceSpan> schema_name{};
  std::optional<ExpressionId> into_expression{};
};

using Statement =
    std::variant<SelectStatement, CreateTableStatement, CreateIndexStatement, CreateViewStatement,
                 CreateTriggerStatement, CreateVirtualTableStatement, DropStatement,
                 ReindexStatement, PragmaStatement, AlterTableStatement, AnalyzeStatement,
                 InsertStatement, UpdateStatement, DeleteStatement, BeginTransactionStatement,
                 CommitTransactionStatement, RollbackTransactionStatement, SavepointStatement,
                 ReleaseSavepointStatement, RollbackToSavepointStatement, AttachDatabaseStatement,
                 DetachDatabaseStatement, VacuumStatement>;

enum class ExplainMode : std::uint8_t {
  None = 0,
  Bytecode = 1,
  QueryPlan = 2,
};

namespace syntax_detail {
class Parser;
}

class SyntaxTree final {
 public:
  // Opaque reusable buffer pool for SyntaxTree arenas detached from any parsed statement.
  class RecycledStorage final {
   public:
    RecycledStorage() noexcept = default;
    RecycledStorage(const RecycledStorage&) = delete;
    RecycledStorage& operator=(const RecycledStorage&) = delete;
    RecycledStorage(RecycledStorage&& other) noexcept
        : source_(std::move(other.source_)),
          expressions_(std::move(other.expressions_)),
          select_queries_(std::move(other.select_queries_)),
          result_columns_(std::move(other.result_columns_)),
          result_columns_count_(std::exchange(other.result_columns_count_, 0U)),
          from_(std::move(other.from_)),
          from_count_(std::exchange(other.from_count_, 0U)),
          order_by_(std::move(other.order_by_)),
          ctes_(std::move(other.ctes_)),
          expr_lists_(std::move(other.expr_lists_)),
          expr_lists_count_(std::exchange(other.expr_lists_count_, 0U)) {}
    RecycledStorage& operator=(RecycledStorage&& other) noexcept {
      if (this != &other) {
        source_ = std::move(other.source_);
        expressions_ = std::move(other.expressions_);
        select_queries_ = std::move(other.select_queries_);
        result_columns_ = std::move(other.result_columns_);
        result_columns_count_ = std::exchange(other.result_columns_count_, 0U);
        from_ = std::move(other.from_);
        from_count_ = std::exchange(other.from_count_, 0U);
        order_by_ = std::move(other.order_by_);
        ctes_ = std::move(other.ctes_);
        expr_lists_ = std::move(other.expr_lists_);
        expr_lists_count_ = std::exchange(other.expr_lists_count_, 0U);
      }
      return *this;
    }
    ~RecycledStorage() = default;

    [[nodiscard]] bool empty() const noexcept {
      return source_.capacity() <= std::string{}.capacity() && expressions_.capacity() == 0U &&
             select_queries_.capacity() == 0U && result_columns_count_ == 0U && from_count_ == 0U &&
             order_by_.capacity() == 0U && ctes_.capacity() == 0U && expr_lists_count_ == 0U;
    }

    void Reset() noexcept {
      std::string{}.swap(source_);
      std::vector<Expression>{}.swap(expressions_);
      std::vector<SelectStatement>{}.swap(select_queries_);
      for (auto& buf : result_columns_) {
        std::vector<ResultColumn>{}.swap(buf);
      }
      result_columns_count_ = 0U;
      for (auto& buf : from_) {
        std::vector<TableSource>{}.swap(buf);
      }
      from_count_ = 0U;
      std::vector<OrderingTerm>{}.swap(order_by_);
      std::vector<CommonTableExpression>{}.swap(ctes_);
      for (auto& buf : expr_lists_) {
        std::vector<ExpressionId>{}.swap(buf);
      }
      expr_lists_count_ = 0U;
    }

   private:
    friend class SyntaxTree;
    friend class syntax_detail::Parser;

    static constexpr std::size_t kCoreSlots = 2U;
    static constexpr std::size_t kExprListSlots = 4U;

    std::string source_{};
    std::vector<Expression> expressions_{};
    std::vector<SelectStatement> select_queries_{};
    std::array<std::vector<ResultColumn>, kCoreSlots> result_columns_{};
    std::size_t result_columns_count_ = 0U;
    std::array<std::vector<TableSource>, kCoreSlots> from_{};
    std::size_t from_count_ = 0U;
    std::vector<OrderingTerm> order_by_{};
    std::vector<CommonTableExpression> ctes_{};
    std::array<std::vector<ExpressionId>, kExprListSlots> expr_lists_{};
    std::size_t expr_lists_count_ = 0U;
  };

  [[nodiscard]] static Result<SyntaxTree> Create(std::string source,
                                                 std::vector<Expression> expressions,
                                                 Statement statement,
                                                 std::vector<SelectStatement> select_queries = {},
                                                 ExplainMode explain_mode = ExplainMode::None,
                                                 ByteOffset source_offset = ByteOffset{0});

  SyntaxTree(const SyntaxTree&) = delete;
  SyntaxTree& operator=(const SyntaxTree&) = delete;
  SyntaxTree(SyntaxTree&&) noexcept = default;
  SyntaxTree& operator=(SyntaxTree&&) noexcept = default;
  ~SyntaxTree() = default;

  void ReleaseStorageForReuse(RecycledStorage& storage) && noexcept;

  [[nodiscard]] Utf8View source() const noexcept { return Utf8View{source_}; }
  [[nodiscard]] ExplainMode explain_mode() const noexcept { return explain_mode_; }
  [[nodiscard]] ByteOffset source_offset() const noexcept { return source_offset_; }
  [[nodiscard]] const Statement& statement() const noexcept { return statement_; }
  [[nodiscard]] std::span<const Expression> expressions() const noexcept {
    return std::span<const Expression>{expressions_};
  }
  [[nodiscard]] const Expression& expression(ExpressionId id) const noexcept {
    assert(id.value < expressions_.size());
    return expressions_[id.value];
  }
  [[nodiscard]] std::span<const SelectStatement> select_queries() const noexcept {
    return select_queries_;
  }
  [[nodiscard]] const SelectStatement& select_query(SelectQueryId id) const noexcept {
    assert(id.value < select_queries_.size());
    return select_queries_[id.value];
  }

  static constexpr std::uint8_t kExprFlagHasVariable = 1U << 0U;
  static constexpr std::uint8_t kExprFlagHasSubquery = 1U << 1U;
  static constexpr std::uint8_t kExprFlagNeedsNormalization = 1U << 2U;
  static constexpr std::uint8_t kExprFlagHasFunctionCall = 1U << 3U;

  [[nodiscard]] bool has_variables() const noexcept {
    return (expression_flags_ & kExprFlagHasVariable) != 0U;
  }
  [[nodiscard]] bool has_subquery_expressions() const noexcept {
    return (expression_flags_ & kExprFlagHasSubquery) != 0U;
  }
  [[nodiscard]] bool needs_construction_normalization() const noexcept {
    return (expression_flags_ & kExprFlagNeedsNormalization) != 0U;
  }
  [[nodiscard]] bool has_function_calls() const noexcept {
    return (expression_flags_ & kExprFlagHasFunctionCall) != 0U;
  }

 private:
  friend class syntax_detail::Parser;

  [[nodiscard]] static Result<SyntaxTree> CreateFromParser(
      std::string source, std::vector<Expression> expressions, Statement statement,
      std::vector<SelectStatement> select_queries, ExplainMode explain_mode,
      ByteOffset source_offset, std::uint8_t expression_flags);

  SyntaxTree(std::string source, std::vector<Expression> expressions, Statement statement,
             std::vector<SelectStatement> select_queries, ExplainMode explain_mode,
             ByteOffset source_offset, std::uint8_t expression_flags) noexcept
      : source_(std::move(source)),
        expressions_(std::move(expressions)),
        statement_(std::move(statement)),
        select_queries_(std::move(select_queries)),
        explain_mode_(explain_mode),
        source_offset_(source_offset),
        expression_flags_(expression_flags) {}

  std::string source_;
  std::vector<Expression> expressions_;
  Statement statement_;
  std::vector<SelectStatement> select_queries_;
  ExplainMode explain_mode_ = ExplainMode::None;
  ByteOffset source_offset_{0};
  std::uint8_t expression_flags_ = 0U;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SYNTAX_AST_HPP_
