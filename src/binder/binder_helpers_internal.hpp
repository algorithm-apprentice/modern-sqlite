#ifndef MODERN_SQLITE_SRC_BINDER_BINDER_HELPERS_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BINDER_BINDER_HELPERS_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "binder_types_internal.hpp"

namespace modern_sqlite::binder_detail {

[[nodiscard]] inline BindError MakeBindError(BindErrorCode code, SourceSpan span,
                                             std::string detail) {
  return BindError{.code = code, .span = span, .detail = std::move(detail)};
}

[[nodiscard]] inline BindError MakeValueBindError(BindErrorCode code, SourceSpan span,
                                                  std::string detail) {
  BindError error = MakeBindError(code, span, std::move(detail));
  error.value_requirement = true;
  return error;
}

[[nodiscard]] BindFailure RecordBindFailure(BindErrorSlot& slot, BindError error) noexcept;

[[nodiscard]] BindFailure RecordBinderError(BindErrorSlot& slot, BindErrorCode code,
                                            SourceSpan span, std::string_view detail);

[[nodiscard]] BindFailure RecordBinderErrorOwned(BindErrorSlot& slot, BindErrorCode code,
                                                 SourceSpan span, std::string detail);

[[nodiscard]] BindFailure RecordValueBinderError(BindErrorSlot& slot, BindErrorCode code,
                                                 SourceSpan span, std::string_view detail);

[[nodiscard]] BindFailure RecordValueBinderErrorOwned(BindErrorSlot& slot, BindErrorCode code,
                                                      SourceSpan span, std::string detail);

[[nodiscard]] BindError TakeRecordedBindFailure(BindErrorSlot& slot) noexcept;

[[nodiscard]] BindErrorCode CurrentBindErrorCode(const BindErrorSlot& slot) noexcept;

[[nodiscard]] bool CurrentBindErrorRequiresValue(const BindErrorSlot& slot) noexcept;

void MarkCurrentBindErrorValueRequirement(BindErrorSlot& slot) noexcept;

[[nodiscard]] inline bool NamesEqual(std::string_view left, std::string_view right) noexcept {
  return CatalogNamesEqual(left, right);
}

[[nodiscard]] inline bool IsRowIdName(std::string_view name) noexcept {
  return NamesEqual(name, "rowid") || NamesEqual(name, "_rowid_") || NamesEqual(name, "oid");
}

[[nodiscard]] inline bool IsSchemaTableName(std::string_view name) noexcept {
  return NamesEqual(name, "sqlite_schema") || NamesEqual(name, "sqlite_master");
}

[[nodiscard]] inline bool IsTempSchemaName(std::string_view name) noexcept {
  return NamesEqual(name, "temp");
}

[[nodiscard]] inline bool IsTempSchemaTableName(std::string_view name) noexcept {
  return NamesEqual(name, "sqlite_temp_schema") || NamesEqual(name, "sqlite_temp_master");
}

[[nodiscard]] inline bool IsHexadecimalLiteral(std::string_view token) noexcept {
  return token.size() > 2U && token[0] == '0' && (token[1] == 'x' || token[1] == 'X');
}

[[nodiscard]] inline bool IsValueLiteralKind(LiteralKind kind) noexcept {
  return kind == LiteralKind::Integer || kind == LiteralKind::Real || kind == LiteralKind::String ||
         kind == LiteralKind::Blob;
}

[[nodiscard]] inline auto NumericTokenCharacters(std::string_view token) noexcept {
  return token | std::views::filter([](char byte) { return byte != '_'; });
}

[[nodiscard]] inline std::string_view SourceSpanText(const SyntaxTree& tree,
                                                     SourceSpan span) noexcept {
  const auto sliced = Slice(tree.source(), span);
  return sliced.has_value() ? sliced->bytes() : std::string_view{};
}

[[nodiscard]] bool IsQuotedToken(std::string_view token) noexcept;

[[nodiscard]] bool IsExactlyTokenKind(std::string_view token, TokenKind expected) noexcept;

[[nodiscard]] bool IsBareDefaultNameToken(std::string_view token) noexcept;

[[nodiscard]] bool NumericUnderscoresAreValid(std::string_view token) noexcept;

[[nodiscard]] bool LiteralTokenMatchesKind(LiteralKind kind, std::string_view token) noexcept;

[[nodiscard]] SpecialScalarKind SelectSpecialScalar(std::string_view name) noexcept;

[[nodiscard]] bool SpecialScalarAcceptsArgumentCount(SpecialScalarKind kind, std::string_view name,
                                                     std::size_t count) noexcept;

[[nodiscard]] std::optional<std::uint8_t> HexDigit(char byte) noexcept;

[[nodiscard]] std::optional<std::int32_t> NonnegativeIntegerLiteralValue(
    std::string_view token) noexcept;

[[nodiscard]] BoundTruthHint IntegerLiteralTruthHintSlow(std::string_view token) noexcept;

[[nodiscard]] inline BoundTruthHint IntegerLiteralTruthHint(std::string_view token) noexcept {
  const std::size_t n = token.size();
  if (n >= 1U && n <= 9U) [[likely]] {
    bool nonzero = false;
    bool all_digits = true;
    for (const char ch : token) {
      if (ch < '0' || ch > '9') [[unlikely]] {
        all_digits = false;
        break;
      }
      if (ch != '0') {
        nonzero = true;
      }
    }
    if (all_digits) [[likely]] {
      return nonzero ? BoundTruthHint::AlwaysTrue : BoundTruthHint::AlwaysFalse;
    }
  }
  return IntegerLiteralTruthHintSlow(token);
}

[[nodiscard]] bool IsComparisonOperation(BinaryOperator operation) noexcept;

[[nodiscard]] std::string StripNumericUnderscores(std::string_view token);

[[nodiscard]] bool IsSignedMinimumMagnitude(std::string_view token);

[[nodiscard]] BindExpected<SqlValue> ParseIntegerLiteral(BindErrorSlot& error_slot,
                                                         std::string_view token, SourceSpan span,
                                                         bool negative);

[[nodiscard]] BindExpected<ByteBuffer> ParseBlobLiteral(BindErrorSlot& error_slot,
                                                        std::string_view token, SourceSpan span);

[[nodiscard]] BindExpected<SqlValue> MaterializeLiteralValue(BindErrorSlot& error_slot,
                                                             LiteralKind kind,
                                                             std::string_view token,
                                                             SourceSpan span,
                                                             bool negative = false);

[[nodiscard]] TypeAffinity SelectComparisonAffinity(TypeAffinity left, TypeAffinity right) noexcept;

[[nodiscard]] BoundUnaryOperation ToBoundUnary(UnaryOperator operation) noexcept;

[[nodiscard]] BoundBinaryOperation ToBoundBinary(BinaryOperator operation) noexcept;

[[nodiscard]] SqlComparison ToSqlComparison(BinaryOperator operation) noexcept;

[[nodiscard]] BindExpected<std::string> DequoteSourceToken(BindErrorSlot& error_slot,
                                                           const SyntaxTree& tree, SourceSpan span);

[[nodiscard]] BindExpected<DecodedNameParts> DecodeQualifiedName(BindErrorSlot& error_slot,
                                                                 const SyntaxTree& tree,
                                                                 const QualifiedName& name);

class BindErrorContext {
 protected:
  explicit BindErrorContext(BindErrorSlot& slot) noexcept : error_slot_(&slot) {}
  ~BindErrorContext() = default;

  [[nodiscard]] BindErrorSlot& error_slot() const noexcept { return *error_slot_; }

  [[nodiscard]] BindFailure RecordFailure(BindError error) const noexcept {
    return RecordBindFailure(*error_slot_, std::move(error));
  }

  [[nodiscard]] BindFailure BinderError(BindErrorCode code, SourceSpan span,
                                        const char* detail) const {
    return RecordBinderError(*error_slot_, code, span, std::string_view{detail});
  }

  [[nodiscard]] BindFailure BinderError(BindErrorCode code, SourceSpan span,
                                        std::string_view detail) const {
    return RecordBinderError(*error_slot_, code, span, detail);
  }

  [[nodiscard]] BindFailure BinderError(BindErrorCode code, SourceSpan span,
                                        std::string detail) const {
    return RecordBinderErrorOwned(*error_slot_, code, span, std::move(detail));
  }

  [[nodiscard]] BindFailure ValueBinderError(BindErrorCode code, SourceSpan span,
                                             const char* detail) const {
    return RecordValueBinderError(*error_slot_, code, span, std::string_view{detail});
  }

  [[nodiscard]] BindFailure ValueBinderError(BindErrorCode code, SourceSpan span,
                                             std::string_view detail) const {
    return RecordValueBinderError(*error_slot_, code, span, detail);
  }

  [[nodiscard]] BindFailure ValueBinderError(BindErrorCode code, SourceSpan span,
                                             std::string detail) const {
    return RecordValueBinderErrorOwned(*error_slot_, code, span, std::move(detail));
  }

  [[nodiscard]] BindError TakeFailure() const noexcept {
    return TakeRecordedBindFailure(*error_slot_);
  }

  [[nodiscard]] BindErrorCode CurrentErrorCode() const noexcept {
    return CurrentBindErrorCode(*error_slot_);
  }

  [[nodiscard]] bool CurrentErrorRequiresValue() const noexcept {
    return CurrentBindErrorRequiresValue(*error_slot_);
  }

  void MarkCurrentErrorValueRequirement() const noexcept {
    MarkCurrentBindErrorValueRequirement(*error_slot_);
  }

  [[nodiscard]] BindExpected<SqlValue> ParseIntegerLiteral(std::string_view token, SourceSpan span,
                                                           bool negative) const {
    return binder_detail::ParseIntegerLiteral(*error_slot_, token, span, negative);
  }

  [[nodiscard]] BindExpected<ByteBuffer> ParseBlobLiteral(std::string_view token,
                                                          SourceSpan span) const {
    return binder_detail::ParseBlobLiteral(*error_slot_, token, span);
  }

  [[nodiscard]] BindExpected<SqlValue> MaterializeLiteralValue(LiteralKind kind,
                                                               std::string_view token,
                                                               SourceSpan span,
                                                               bool negative = false) const {
    return binder_detail::MaterializeLiteralValue(*error_slot_, kind, token, span, negative);
  }

  [[nodiscard]] BindExpected<std::string> DequoteSourceToken(const SyntaxTree& tree,
                                                             SourceSpan span) const {
    return binder_detail::DequoteSourceToken(*error_slot_, tree, span);
  }

  [[nodiscard]] BindExpected<DecodedNameParts> DecodeQualifiedName(
      const SyntaxTree& tree, const QualifiedName& name) const {
    return binder_detail::DecodeQualifiedName(*error_slot_, tree, name);
  }

 private:
  BindErrorSlot* error_slot_ = nullptr;
};

[[nodiscard]] const Expression& UnparenthesizedExpression(const SyntaxTree& tree,
                                                          ExpressionId id) noexcept;

[[nodiscard]] const BoundAggregateInvocation* FindAggregateInvocation(
    std::span<const PendingAggregateInvocation> pending,
    std::span<const BoundAggregateInvocation> finalized, BoundExpressionId expression,
    const BoundAggregateCallExpression& call) noexcept;

struct NativeExpressionComparisonView {
  const SyntaxTree& syntax;
  std::span<const BoundExpression> expressions;
  std::span<const CompactOptionalCatalogId<ExpressionId>> origins;
  std::span<const BoundSourceColumn> source_columns;
  std::span<const BoundAggregateInvocation> aggregate_invocations;
  std::span<const PendingAggregateInvocation> pending_aggregates;
};

class NativeExpressionComparison final : protected BindErrorContext {
 public:
  NativeExpressionComparison(BindErrorSlot& error_slot,
                             NativeExpressionComparisonView view) noexcept
      : BindErrorContext(error_slot), view_(view) {}

  [[nodiscard]] BindExpected<bool> AggregateInvocationsEquivalent(
      const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const;

  [[nodiscard]] BindExpected<bool> NativeExpressionMatchesInteger(BoundExpressionId id,
                                                                  std::int32_t value) const;

  [[nodiscard]] BindExpected<bool> NativeExpressionsEquivalent(
      BoundExpressionId left_id, BoundExpressionId right_id,
      bool allow_root_collation = false) const;

 private:
  [[nodiscard]] BindExpected<bool> NativeFunctionNamesEquivalent(const QualifiedName& left,
                                                                 const QualifiedName& right) const;

  [[nodiscard]] const BoundAggregateInvocation* AggregateInvocationForExpression(
      BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept;

  template <typename Id>
  struct EquivalenceChild {
    Id left;
    Id right;
    bool pending_parent = false;
  };

  struct NativeLiteralIdentity {
    LiteralKind kind = LiteralKind::Null;
    std::optional<std::int32_t> integer{};
    std::string_view token{};
    SourceSpan span{};
    bool decoded_text = false;
    bool negative = false;
  };

  [[nodiscard]] BindExpected<std::optional<ExpressionId>> ExpressionOrigin(
      BoundExpressionId id) const;

  [[nodiscard]] static NativeLiteralIdentity NativeLiteralToken(LiteralKind kind,
                                                                std::string_view token,
                                                                SourceSpan span);

  [[nodiscard]] BindExpected<std::optional<NativeLiteralIdentity>> NativeLiteralIdentityOf(
      BoundExpressionId id) const;

  [[nodiscard]] BindExpected<bool> NativeLiteralsEquivalent(
      const NativeLiteralIdentity& left, const NativeLiteralIdentity& right) const;

  [[nodiscard]] BindExpected<bool> IsCaseExpressionOrigin(BoundExpressionId id) const;

  [[nodiscard]] BindExpected<const FunctionCallExpression*> NativeFunctionSyntax(
      BoundExpressionId id) const;

  [[nodiscard]] BindExpected<bool> NativeFunctionIdentityEquivalent(
      const std::array<BoundExpressionId, 2>& expressions, std::string_view synthesized = {}) const;

  struct BoundEquivalenceFrame {
    BoundExpressionId left{0};
    BoundExpressionId right{0};
    const BoundAggregateInvocation* left_invocation = nullptr;
    const BoundAggregateInvocation* right_invocation = nullptr;
    std::size_t next_child = 0;
  };

  using BoundEquivalenceStep = std::variant<bool, EquivalenceChild<BoundExpressionId>>;

  [[nodiscard]] static BindExpected<BoundEquivalenceStep> CompleteEquivalence(
      BindExpected<bool> equivalent);

  [[nodiscard]] BindExpected<bool> NativeSignedLiteralEquivalent(
      const NativeLiteralIdentity& literal, const BoundExpression& expression) const;

  [[nodiscard]] BindExpected<bool> CompareBoundExpressions(BoundEquivalenceFrame current) const;

  [[nodiscard]] BoundEquivalenceStep CompareBoundArguments(
      BoundEquivalenceFrame& frame, std::span<const BoundExpressionId> left,
      std::span<const BoundExpressionId> right) const;

  [[nodiscard]] BoundEquivalenceStep CompareAggregateNode(BoundEquivalenceFrame& frame) const;

  [[nodiscard]] BindExpected<BoundEquivalenceStep> CompareBoundNode(
      BoundEquivalenceFrame& frame) const;

  NativeExpressionComparisonView view_;
};

}  // namespace modern_sqlite::binder_detail

#endif  // MODERN_SQLITE_SRC_BINDER_BINDER_HELPERS_INTERNAL_HPP_
