#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "../catalog/default_expression.hpp"
#include "../runtime/sqlite_float.hpp"
#include "../syntax/token_text.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/text/text.hpp"
#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {
namespace {

constexpr std::size_t kMaxImplicationDepth = 32U;

struct ColumnRef {
  bool is_rowid = false;
  ColumnId column{};

  constexpr bool operator==(const ColumnRef&) const noexcept = default;
};

[[nodiscard]] TypeAffinity NormalizeComparisonAffinity(TypeAffinity affinity) noexcept {
  switch (affinity) {
    case TypeAffinity::None:
    case TypeAffinity::Blob:
      return TypeAffinity::None;
    case TypeAffinity::Numeric:
    case TypeAffinity::Integer:
    case TypeAffinity::Real:
      return TypeAffinity::Numeric;
    case TypeAffinity::Text:
      return TypeAffinity::Text;
  }
  return TypeAffinity::None;
}

[[nodiscard]] bool TableHasColumnName(const CatalogTable& table, std::string_view name) noexcept {
  return std::ranges::any_of(
      table.columns, [&](const CatalogColumn& col) { return CatalogNamesEqual(col.name, name); });
}

[[nodiscard]] std::string_view SpanText(const SyntaxTree& tree, SourceSpan span) noexcept {
  const auto sliced = Slice(tree.source(), span);
  return sliced.has_value() ? sliced->bytes() : std::string_view{};
}

[[nodiscard]] std::optional<std::string> DequoteSpan(const SyntaxTree& tree, SourceSpan span) {
  auto decoded = internal::DequoteSqlToken(SpanText(tree, span));
  if (!decoded.has_value()) {
    return std::nullopt;
  }
  return std::move(*decoded);
}

[[nodiscard]] const Collation* ResolveBuiltinCollation(std::string_view name) noexcept {
  if (CatalogNamesEqual(name, "BINARY")) {
    return &BinaryCollation();
  }
  if (CatalogNamesEqual(name, "NOCASE")) {
    return &NoCaseCollation();
  }
  if (CatalogNamesEqual(name, "RTRIM")) {
    return &RTrimCollation();
  }
  return nullptr;
}

[[nodiscard]] std::string_view BoundCollationName(const PartialIndexImplicationContext& ctx,
                                                  BoundCollationId id) noexcept {
  if (id.value() < ctx.collations.size()) {
    return ctx.collations[id.value()].name;
  }
  return "BINARY";
}

[[nodiscard]] bool IsValidBoundId(const PartialIndexImplicationContext& ctx,
                                  BoundExpressionId id) noexcept {
  return id.value() < ctx.expressions.size();
}

[[nodiscard]] BoundExpressionId UnwrapBoundAliasOnly(const PartialIndexImplicationContext& ctx,
                                                     BoundExpressionId id) noexcept {
  for (std::size_t steps = 0; steps < kMaxImplicationDepth && IsValidBoundId(ctx, id); ++steps) {
    const auto& payload = ctx.expressions[id.value()].payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      id = alias->target;
    } else {
      break;
    }
  }
  return id;
}

[[nodiscard]] BoundExpressionId UnwrapBoundTransparent(const PartialIndexImplicationContext& ctx,
                                                       BoundExpressionId id) noexcept {
  for (std::size_t steps = 0; steps < kMaxImplicationDepth && IsValidBoundId(ctx, id); ++steps) {
    const auto& payload = ctx.expressions[id.value()].payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      id = alias->target;
    } else if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&payload);
               likelihood != nullptr) {
      id = likelihood->operand;
    } else {
      break;
    }
  }
  return id;
}

[[nodiscard]] ExpressionId UnwrapAstParens(const SyntaxTree& tree, ExpressionId id) noexcept {
  for (std::size_t steps = 0; steps < kMaxImplicationDepth; ++steps) {
    const auto* paren = std::get_if<ParenthesizedExpression>(&tree.expression(id).payload);
    if (paren == nullptr) {
      break;
    }
    id = paren->inner;
  }
  return id;
}

[[nodiscard]] ExpressionId StripAstCollate(const SyntaxTree& tree, ExpressionId id,
                                           std::optional<std::string>* explicit_collation) {
  for (std::size_t steps = 0; steps < kMaxImplicationDepth; ++steps) {
    id = UnwrapAstParens(tree, id);
    const auto* collate = std::get_if<CollateExpression>(&tree.expression(id).payload);
    if (collate == nullptr) {
      break;
    }
    if (explicit_collation != nullptr && !explicit_collation->has_value()) {
      *explicit_collation = DequoteSpan(tree, collate->collation);
    }
    id = collate->operand;
  }
  return id;
}

[[nodiscard]] BoundExpressionId StripBoundCollate(const PartialIndexImplicationContext& ctx,
                                                  BoundExpressionId id) noexcept {
  for (std::size_t steps = 0; steps < kMaxImplicationDepth && IsValidBoundId(ctx, id); ++steps) {
    id = UnwrapBoundTransparent(ctx, id);
    if (!IsValidBoundId(ctx, id)) {
      break;
    }
    const auto* collate = std::get_if<BoundCollateExpression>(&ctx.expressions[id.value()].payload);
    if (collate == nullptr) {
      break;
    }
    id = collate->operand;
  }
  return id;
}

[[nodiscard]] std::optional<ColumnRef> ResolveAstColumn(const SyntaxTree& tree, ExpressionId id,
                                                        const CatalogTable& table) {
  id = UnwrapAstParens(tree, id);
  const auto* ident = std::get_if<IdentifierExpression>(&tree.expression(id).payload);
  if (ident == nullptr) {
    return std::nullopt;
  }
  SourceSpan col_span{};
  if (ident->name.parts.size() == 1U) {
    col_span = ident->name.parts.front();
  } else if (ident->name.parts.size() == 2U) {
    const auto qual = DequoteSpan(tree, ident->name.parts[0]);
    if (!qual.has_value() || !CatalogNamesEqual(*qual, table.name)) {
      return std::nullopt;
    }
    col_span = ident->name.parts[1];
  } else {
    return std::nullopt;
  }
  const auto name = DequoteSpan(tree, col_span);
  if (!name.has_value()) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < table.columns.size(); ++i) {
    if (CatalogNamesEqual(table.columns[i].name, *name)) {
      if (table.columns[i].is_virtual()) {
        return std::nullopt;
      }
      if (table.rowid_alias.has_value() && table.rowid_alias->value == i) {
        return ColumnRef{.is_rowid = true};
      }
      return ColumnRef{.is_rowid = false, .column = ColumnId{i}};
    }
  }
  if (!table.without_rowid &&
      (CatalogNamesEqual(*name, "rowid") || CatalogNamesEqual(*name, "_rowid_") ||
       CatalogNamesEqual(*name, "oid"))) {
    return ColumnRef{.is_rowid = true};
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<ColumnRef> ResolveBoundColumn(const PartialIndexImplicationContext& ctx,
                                                          const CatalogTable& table,
                                                          BoundExpressionId id,
                                                          bool allow_collate = false,
                                                          bool allow_likelihood = true) noexcept {
  if (allow_collate) {
    id = StripBoundCollate(ctx, id);
  } else if (allow_likelihood) {
    id = UnwrapBoundTransparent(ctx, id);
  } else {
    id = UnwrapBoundAliasOnly(ctx, id);
  }
  if (!IsValidBoundId(ctx, id)) {
    return std::nullopt;
  }
  const auto& payload = ctx.expressions[id.value()].payload;
  if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
    if (col->column.value() >= ctx.source_columns.size()) {
      return std::nullopt;
    }
    const BoundSourceColumn& sc = ctx.source_columns[col->column.value()];
    if (sc.source != ctx.source_id || !sc.catalog_column.has_value()) {
      return std::nullopt;
    }
    if (sc.rowid_alias ||
        (table.rowid_alias.has_value() && *table.rowid_alias == *sc.catalog_column)) {
      return ColumnRef{.is_rowid = true};
    }
    return ColumnRef{.is_rowid = false, .column = *sc.catalog_column};
  }
  if (const auto* rid = std::get_if<BoundRowIdExpression>(&payload);
      rid != nullptr && rid->source == ctx.source_id) {
    return ColumnRef{.is_rowid = true};
  }
  return std::nullopt;
}

[[nodiscard]] TypeAffinity ColumnAffinity(const CatalogTable& table,
                                          const ColumnRef& ref) noexcept {
  if (ref.is_rowid) {
    return TypeAffinity::Integer;
  }
  if (ref.column.value < table.columns.size()) {
    return table.columns[ref.column.value].affinity;
  }
  return TypeAffinity::None;
}

[[nodiscard]] std::string_view ColumnCollation(const CatalogTable& table,
                                               const ColumnRef& ref) noexcept {
  if (ref.is_rowid) {
    return "BINARY";
  }
  if (ref.column.value < table.columns.size()) {
    return table.columns[ref.column.value].collation_name;
  }
  return "BINARY";
}

[[nodiscard]] std::optional<std::uint8_t> HexDigit(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint8_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<std::uint8_t>(10 + (ch - 'a'));
  }
  if (ch >= 'A' && ch <= 'F') {
    return static_cast<std::uint8_t>(10 + (ch - 'A'));
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<SqlValue> EvalAstConstant(const SyntaxTree& tree, ExpressionId id,
                                                      const CatalogTable& table,
                                                      std::size_t depth = 0U) {
  if (depth >= kMaxImplicationDepth) {
    return std::nullopt;
  }
  id = UnwrapAstParens(tree, id);
  const Expression& expr = tree.expression(id);
  if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload); lit != nullptr) {
    const std::string_view token = SpanText(tree, lit->token);
    switch (lit->kind) {
      case LiteralKind::Null:
        return SqlValue{};
      case LiteralKind::True:
        return SqlValue::Integer(1);
      case LiteralKind::False:
        return SqlValue::Integer(0);
      case LiteralKind::Integer: {
        std::string stripped;
        stripped.reserve(token.size());
        for (const char ch : token) {
          if (ch != '_') {
            stripped.push_back(ch);
          }
        }
        if (stripped.size() > 2U && stripped[0] == '0' &&
            (stripped[1] == 'x' || stripped[1] == 'X')) {
          std::string_view digits{stripped};
          digits.remove_prefix(2);
          while (!digits.empty() && digits.front() == '0') {
            digits.remove_prefix(1);
          }
          if (digits.size() > 16U) {
            return std::nullopt;
          }
          std::uint64_t val = 0;
          for (const char ch : digits) {
            const auto d = HexDigit(ch);
            if (!d.has_value()) {
              return std::nullopt;
            }
            val = (val << 4U) | *d;
          }
          return SqlValue::Integer(static_cast<std::int64_t>(val));
        }
        std::uint64_t parsed = 0;
        const auto res =
            std::from_chars(stripped.data(), stripped.data() + stripped.size(), parsed, 10);
        if (res.ec == std::errc{} && res.ptr == stripped.data() + stripped.size() &&
            parsed <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
          return SqlValue::Integer(static_cast<std::int64_t>(parsed));
        }
        return std::nullopt;
      }
      case LiteralKind::Real: {
        std::string stripped;
        stripped.reserve(token.size());
        for (const char ch : token) {
          if (ch != '_') {
            stripped.push_back(ch);
          }
        }
        const double val = internal::ParseSqliteReal(stripped);
        if (std::isnan(val)) {
          return std::nullopt;
        }
        return SqlValue::Real(val);
      }
      case LiteralKind::String: {
        auto text = DequoteSpan(tree, lit->token);
        if (!text.has_value()) {
          return std::nullopt;
        }
        return SqlValue::Text(std::move(*text));
      }
      case LiteralKind::Blob: {
        if (token.size() < 3U || (token[0] != 'x' && token[0] != 'X') || token[1] != '\'' ||
            token.back() != '\'' || ((token.size() - 3U) % 2U) != 0U) {
          return std::nullopt;
        }
        ByteBuffer bytes{ByteCount{(token.size() - 3U) / 2U}};
        const MutableByteView out = bytes.mutable_view();
        for (std::size_t i = 2U, dst = 0U; i + 1U < token.size(); i += 2U, ++dst) {
          const auto hi = HexDigit(token[i]);
          const auto lo = HexDigit(token[i + 1U]);
          if (!hi.has_value() || !lo.has_value()) {
            return std::nullopt;
          }
          out[dst] = static_cast<std::byte>((static_cast<std::uint32_t>(*hi) << 4U) | *lo);
        }
        return SqlValue::Blob(std::move(bytes));
      }
      case LiteralKind::CurrentDate:
      case LiteralKind::CurrentTime:
      case LiteralKind::CurrentTimestamp:
        return std::nullopt;
    }
  }
  if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
    if (ident->name.parts.size() == 1U) {
      const auto name = DequoteSpan(tree, ident->name.parts.front());
      if (name.has_value() && !TableHasColumnName(table, *name)) {
        if (const auto b = internal::DefaultBooleanValue(tree, *ident); b.has_value()) {
          return SqlValue::Integer(*b ? 1 : 0);
        }
        const std::string_view raw = SpanText(tree, ident->name.parts.front());
        if (!raw.empty() && raw.front() == '"') {
          return SqlValue::Text(*name);
        }
      }
    }
    return std::nullopt;
  }
  if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
    if (unary->op == UnaryOperator::Positive) {
      return EvalAstConstant(tree, unary->operand, table, depth + 1U);
    }
    if (unary->op == UnaryOperator::Negative) {
      const ExpressionId inner_id = UnwrapAstParens(tree, unary->operand);
      if (const auto* inner_lit =
              std::get_if<LiteralExpression>(&tree.expression(inner_id).payload);
          inner_lit != nullptr && inner_lit->kind == LiteralKind::Integer) {
        const std::string_view token = SpanText(tree, inner_lit->token);
        std::string stripped;
        stripped.reserve(token.size());
        for (const char ch : token) {
          if (ch != '_') {
            stripped.push_back(ch);
          }
        }
        constexpr std::uint64_t kAbsMin =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U;
        std::uint64_t parsed = 0;
        const auto res =
            std::from_chars(stripped.data(), stripped.data() + stripped.size(), parsed, 10);
        if (res.ec == std::errc{} && res.ptr == stripped.data() + stripped.size() &&
            parsed == kAbsMin) {
          return SqlValue::Integer(std::numeric_limits<std::int64_t>::min());
        }
      }
      const auto inner = EvalAstConstant(tree, unary->operand, table, depth + 1U);
      if (!inner.has_value()) {
        return std::nullopt;
      }
      if (const auto iv = inner->integer_value(); iv.has_value()) {
        if (*iv == std::numeric_limits<std::int64_t>::min()) {
          return std::nullopt;
        }
        return SqlValue::Integer(-*iv);
      }
      if (const auto rv = inner->real_value(); rv.has_value()) {
        return SqlValue::Real(-*rv);
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<SqlValue> EvalBoundConstant(const PartialIndexImplicationContext& ctx,
                                                        BoundExpressionId id,
                                                        std::size_t depth = 0U,
                                                        bool allow_likelihood = true) {
  if (depth >= kMaxImplicationDepth) {
    return std::nullopt;
  }
  id = allow_likelihood ? UnwrapBoundTransparent(ctx, id) : UnwrapBoundAliasOnly(ctx, id);
  if (!IsValidBoundId(ctx, id)) {
    return std::nullopt;
  }
  const auto& payload = ctx.expressions[id.value()].payload;
  if (const auto* lit = std::get_if<BoundLiteralExpression>(&payload); lit != nullptr) {
    return lit->value.Clone();
  }
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload); unary != nullptr) {
    if (unary->operation == BoundUnaryOperation::Positive) {
      return EvalBoundConstant(ctx, unary->operand, depth + 1U, allow_likelihood);
    }
    if (unary->operation == BoundUnaryOperation::Negative) {
      const auto inner = EvalBoundConstant(ctx, unary->operand, depth + 1U, allow_likelihood);
      if (!inner.has_value()) {
        return std::nullopt;
      }
      if (const auto iv = inner->integer_value(); iv.has_value()) {
        if (*iv == std::numeric_limits<std::int64_t>::min()) {
          return std::nullopt;
        }
        return SqlValue::Integer(-*iv);
      }
      if (const auto rv = inner->real_value(); rv.has_value()) {
        return SqlValue::Real(-*rv);
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] bool IsBoundNullLiteral(const PartialIndexImplicationContext& ctx,
                                      BoundExpressionId id) noexcept {
  id = UnwrapBoundTransparent(ctx, id);
  if (!IsValidBoundId(ctx, id)) {
    return false;
  }
  const auto* lit = std::get_if<BoundLiteralExpression>(&ctx.expressions[id.value()].payload);
  return lit != nullptr && lit->value.type() == SqlValueType::Null;
}

[[nodiscard]] std::optional<SqlComparison> ToSqlComparison(BinaryOperator op) noexcept {
  switch (op) {
    case BinaryOperator::Equal:
      return SqlComparison::Equal;
    case BinaryOperator::NotEqual:
      return SqlComparison::NotEqual;
    case BinaryOperator::Less:
      return SqlComparison::Less;
    case BinaryOperator::LessOrEqual:
      return SqlComparison::LessEqual;
    case BinaryOperator::Greater:
      return SqlComparison::Greater;
    case BinaryOperator::GreaterOrEqual:
      return SqlComparison::GreaterEqual;
    case BinaryOperator::Is:
      return SqlComparison::Is;
    case BinaryOperator::IsNot:
      return SqlComparison::IsNot;
    default:
      return std::nullopt;
  }
}

[[nodiscard]] std::optional<SqlComparison> NegateComparison(SqlComparison op) noexcept {
  switch (op) {
    case SqlComparison::Equal:
      return SqlComparison::NotEqual;
    case SqlComparison::NotEqual:
      return SqlComparison::Equal;
    case SqlComparison::Less:
      return SqlComparison::GreaterEqual;
    case SqlComparison::LessEqual:
      return SqlComparison::Greater;
    case SqlComparison::Greater:
      return SqlComparison::LessEqual;
    case SqlComparison::GreaterEqual:
      return SqlComparison::Less;
    case SqlComparison::Is:
      return SqlComparison::IsNot;
    case SqlComparison::IsNot:
      return SqlComparison::Is;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<BoundBinaryOperation> ToBoundBinaryOp(BinaryOperator op) noexcept {
  switch (op) {
    case BinaryOperator::Add:
      return BoundBinaryOperation::Add;
    case BinaryOperator::Subtract:
      return BoundBinaryOperation::Subtract;
    case BinaryOperator::Multiply:
      return BoundBinaryOperation::Multiply;
    case BinaryOperator::Divide:
      return BoundBinaryOperation::Divide;
    case BinaryOperator::Remainder:
      return BoundBinaryOperation::Remainder;
    case BinaryOperator::LeftShift:
      return BoundBinaryOperation::ShiftLeft;
    case BinaryOperator::RightShift:
      return BoundBinaryOperation::ShiftRight;
    case BinaryOperator::BitwiseAnd:
      return BoundBinaryOperation::BitwiseAnd;
    case BinaryOperator::BitwiseOr:
      return BoundBinaryOperation::BitwiseOr;
    case BinaryOperator::Concatenate:
      return BoundBinaryOperation::Concatenate;
    case BinaryOperator::And:
      return BoundBinaryOperation::LogicalAnd;
    case BinaryOperator::Or:
      return BoundBinaryOperation::LogicalOr;
    default:
      return std::nullopt;
  }
}

[[nodiscard]] CastTarget CastTargetFromTypeName(std::string_view type_name) noexcept {
  const TypeAffinity aff = DetermineTypeAffinity(type_name);
  switch (aff) {
    case TypeAffinity::Integer:
      return CastTarget::Integer;
    case TypeAffinity::Real:
      return CastTarget::Real;
    case TypeAffinity::Text:
      return CastTarget::Text;
    case TypeAffinity::Blob:
    case TypeAffinity::None:
      return CastTarget::Blob;
    case TypeAffinity::Numeric:
      return CastTarget::Numeric;
  }
  return CastTarget::Numeric;
}

[[nodiscard]] bool ExactValueEqual(
    const SqlValue& a,  // NOLINT(bugprone-easily-swappable-parameters)
    const SqlValue& b) noexcept {
  if (a.type() != b.type()) {
    return false;
  }
  return CompareSqlValues(a, b) == std::strong_ordering::equal;
}

[[nodiscard]] std::optional<std::weak_ordering> CompareConstantsUnderCollation(
    const SqlValue& left,  // NOLINT(bugprone-easily-swappable-parameters)
    const SqlValue& right, std::string_view collation_name) noexcept {
  if (left.type() == SqlValueType::Null || right.type() == SqlValueType::Null) {
    return std::nullopt;
  }
  const bool both_numeric =
      (left.type() == SqlValueType::Integer || left.type() == SqlValueType::Real) &&
      (right.type() == SqlValueType::Integer || right.type() == SqlValueType::Real);
  if (both_numeric || left.type() != SqlValueType::Text || right.type() != SqlValueType::Text) {
    return CompareSqlValues(left, right, BinaryCollation());
  }
  if (const Collation* builtin = ResolveBuiltinCollation(collation_name); builtin != nullptr) {
    return CompareSqlValues(left, right, *builtin);
  }
  if (ExactValueEqual(left, right)) {
    return std::weak_ordering::equivalent;
  }
  return std::nullopt;
}

[[nodiscard]] bool CompareImplies(SqlComparison q_op, const SqlValue& q_val, SqlComparison i_op,
                                  const SqlValue& i_val, TypeAffinity aff,
                                  std::string_view collation_name) {
  if (q_val.type() == SqlValueType::Null || i_val.type() == SqlValueType::Null) {
    return false;
  }
  // Runtime CompareInstruction treats REAL comparison affinity identically to NUMERIC
  // (never lossily casting int64_t to double).
  const TypeAffinity cmp_aff = NormalizeComparisonAffinity(aff);
  const SqlValue qv = ApplyAffinity(q_val.Clone(), cmp_aff);
  const SqlValue iv = ApplyAffinity(i_val.Clone(), cmp_aff);
  const auto ord = CompareConstantsUnderCollation(qv, iv, collation_name);
  if (!ord.has_value()) {
    return false;
  }
  const bool eq = (*ord == std::weak_ordering::equivalent);
  const bool lt = (*ord == std::weak_ordering::less);
  const bool gt = (*ord == std::weak_ordering::greater);

  // Normalize query `IS <non-null>` to `=`, and index `IS <non-null>` to `=`.
  if (q_op == SqlComparison::Is) {
    q_op = SqlComparison::Equal;
  }
  if (i_op == SqlComparison::Is) {
    i_op = SqlComparison::Equal;
  }
  // Index `IS NOT <non-null>` is strictly weaker than `!= <non-null>` (also true on NULL).
  if (i_op == SqlComparison::IsNot) {
    i_op = SqlComparison::NotEqual;
  }
  // Query `IS NOT <non-null>` allows NULL, so it can only imply `IS NOT` of the exact same value.
  if (q_op == SqlComparison::IsNot) {
    return false;
  }

  switch (q_op) {
    case SqlComparison::Equal:
      switch (i_op) {
        case SqlComparison::Equal:
          return eq;
        case SqlComparison::NotEqual:
          return !eq;
        case SqlComparison::Greater:
          return gt;
        case SqlComparison::GreaterEqual:
          return gt || eq;
        case SqlComparison::Less:
          return lt;
        case SqlComparison::LessEqual:
          return lt || eq;
        default:
          return false;
      }
    case SqlComparison::Greater:
      switch (i_op) {
        case SqlComparison::Greater:
        case SqlComparison::GreaterEqual:
        case SqlComparison::NotEqual:
          return gt || eq;
        default:
          return false;
      }
    case SqlComparison::GreaterEqual:
      switch (i_op) {
        case SqlComparison::Greater:
        case SqlComparison::NotEqual:
          return gt;
        case SqlComparison::GreaterEqual:
          return gt || eq;
        default:
          return false;
      }
    case SqlComparison::Less:
      switch (i_op) {
        case SqlComparison::Less:
        case SqlComparison::LessEqual:
        case SqlComparison::NotEqual:
          return lt || eq;
        default:
          return false;
      }
    case SqlComparison::LessEqual:
      switch (i_op) {
        case SqlComparison::Less:
        case SqlComparison::NotEqual:
          return lt;
        case SqlComparison::LessEqual:
          return lt || eq;
        default:
          return false;
      }
    case SqlComparison::NotEqual:
      return i_op == SqlComparison::NotEqual && eq;
    case SqlComparison::Is:
    case SqlComparison::IsNot:
      return false;
  }
  return false;
}

struct ExtractedColConstCmp {
  ColumnRef column{};
  SqlComparison op = SqlComparison::Equal;
  SqlValue value{};
  TypeAffinity affinity = TypeAffinity::None;
  std::string collation = "BINARY";
};

[[nodiscard]] std::optional<bool> AstTruthLiteral(const SyntaxTree& tree, ExpressionId id,
                                                  const CatalogTable& table) {
  id = StripAstCollate(tree, id, nullptr);
  const Expression& expr = tree.expression(id);
  if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload); lit != nullptr) {
    if (lit->kind == LiteralKind::True) {
      return true;
    }
    if (lit->kind == LiteralKind::False) {
      return false;
    }
    return std::nullopt;
  }
  if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
    if (ident->name.parts.size() == 1U) {
      const auto name = DequoteSpan(tree, ident->name.parts.front());
      if (name.has_value() && !TableHasColumnName(table, *name)) {
        return internal::DefaultBooleanValue(tree, *ident);
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<ExtractedColConstCmp> ExtractAstColConstCmp(const SyntaxTree& tree,
                                                                        ExpressionId id,
                                                                        const CatalogTable& table) {
  id = UnwrapAstParens(tree, id);
  const auto* bin = std::get_if<BinaryExpression>(&tree.expression(id).payload);
  if (bin == nullptr) {
    return std::nullopt;
  }
  const auto op = ToSqlComparison(bin->op);
  if (!op.has_value()) {
    return std::nullopt;
  }
  // `expr IS [NOT] TRUE/FALSE` is a SQL truth test (e.g., `2 IS TRUE` is true), not `IS 1`/`IS 0`.
  if ((bin->op == BinaryOperator::Is || bin->op == BinaryOperator::IsNot) &&
      AstTruthLiteral(tree, bin->right, table).has_value()) {
    return std::nullopt;
  }
  std::optional<std::string> left_coll;
  std::optional<std::string> right_coll;
  const ExpressionId lhs = StripAstCollate(tree, bin->left, &left_coll);
  const ExpressionId rhs = StripAstCollate(tree, bin->right, &right_coll);

  const auto left_col = ResolveAstColumn(tree, lhs, table);
  const auto right_col = ResolveAstColumn(tree, rhs, table);
  if (left_col.has_value() && !right_col.has_value()) {
    auto val = EvalAstConstant(tree, rhs, table);
    if (!val.has_value()) {
      return std::nullopt;
    }
    std::string coll =
        left_coll.has_value()
            ? std::move(*left_coll)
            : (right_coll.has_value() ? std::move(*right_coll)
                                      : std::string{ColumnCollation(table, *left_col)});
    return ExtractedColConstCmp{
        .column = *left_col,
        .op = *op,
        .value = std::move(*val),
        .affinity = ColumnAffinity(table, *left_col),
        .collation = std::move(coll),
    };
  }
  if (!left_col.has_value() && right_col.has_value()) {
    auto val = EvalAstConstant(tree, lhs, table);
    if (!val.has_value()) {
      return std::nullopt;
    }
    std::string coll =
        left_coll.has_value()
            ? std::move(*left_coll)
            : (right_coll.has_value() ? std::move(*right_coll)
                                      : std::string{ColumnCollation(table, *right_col)});
    return ExtractedColConstCmp{
        .column = *right_col,
        .op = ReverseComparison(*op),
        .value = std::move(*val),
        .affinity = ColumnAffinity(table, *right_col),
        .collation = std::move(coll),
    };
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<ExtractedColConstCmp> ExtractBoundColConstCmp(
    const PartialIndexImplicationContext& ctx, const CatalogTable& table, BoundExpressionId id) {
  id = UnwrapBoundTransparent(ctx, id);
  if (!IsValidBoundId(ctx, id)) {
    return std::nullopt;
  }
  const auto* cmp = std::get_if<BoundComparisonExpression>(&ctx.expressions[id.value()].payload);
  if (cmp == nullptr) {
    return std::nullopt;
  }
  const auto left_col = ResolveBoundColumn(ctx, table, cmp->left, /*allow_collate=*/true);
  const auto right_col = ResolveBoundColumn(ctx, table, cmp->right, /*allow_collate=*/true);
  if (left_col.has_value() && !right_col.has_value()) {
    auto val = EvalBoundConstant(ctx, StripBoundCollate(ctx, cmp->right));
    if (!val.has_value()) {
      return std::nullopt;
    }
    return ExtractedColConstCmp{
        .column = *left_col,
        .op = cmp->comparison,
        .value = std::move(*val),
        .affinity = cmp->affinity,
        .collation = std::string{BoundCollationName(ctx, cmp->collation)},
    };
  }
  if (!left_col.has_value() && right_col.has_value()) {
    auto val = EvalBoundConstant(ctx, StripBoundCollate(ctx, cmp->left));
    if (!val.has_value()) {
      return std::nullopt;
    }
    return ExtractedColConstCmp{
        .column = *right_col,
        .op = ReverseComparison(cmp->comparison),
        .value = std::move(*val),
        .affinity = cmp->affinity,
        .collation = std::string{BoundCollationName(ctx, cmp->collation)},
    };
  }
  return std::nullopt;
}

struct AstNullCheck {
  ColumnRef column{};
  bool is_not_null = false;
};

[[nodiscard]] std::optional<AstNullCheck> ExtractAstNullCheck(const SyntaxTree& tree,
                                                              ExpressionId id,
                                                              const CatalogTable& table) {
  id = UnwrapAstParens(tree, id);
  const auto& payload = tree.expression(id).payload;
  if (const auto* nt = std::get_if<NullTestExpression>(&payload); nt != nullptr) {
    const ExpressionId inner = StripAstCollate(tree, nt->operand, nullptr);
    if (const auto col = ResolveAstColumn(tree, inner, table); col.has_value()) {
      return AstNullCheck{.column = *col, .is_not_null = nt->negated};
    }
    return std::nullopt;
  }
  if (const auto* bin = std::get_if<BinaryExpression>(&payload);
      bin != nullptr && (bin->op == BinaryOperator::Is || bin->op == BinaryOperator::IsNot)) {
    const ExpressionId lhs = StripAstCollate(tree, bin->left, nullptr);
    const ExpressionId rhs = StripAstCollate(tree, bin->right, nullptr);
    const auto left_col = ResolveAstColumn(tree, lhs, table);
    const auto right_col = ResolveAstColumn(tree, rhs, table);
    const auto left_val = EvalAstConstant(tree, lhs, table);
    const auto right_val = EvalAstConstant(tree, rhs, table);
    if (left_col.has_value() && right_val.has_value() && right_val->type() == SqlValueType::Null) {
      return AstNullCheck{.column = *left_col, .is_not_null = bin->op == BinaryOperator::IsNot};
    }
    if (right_col.has_value() && left_val.has_value() && left_val->type() == SqlValueType::Null) {
      return AstNullCheck{.column = *right_col, .is_not_null = bin->op == BinaryOperator::IsNot};
    }
  }
  return std::nullopt;
}

[[nodiscard]] bool BoundTermImpliesColumnNull(const PartialIndexImplicationContext& ctx,
                                              const CatalogTable& table, BoundExpressionId id,
                                              const ColumnRef& target) noexcept {
  id = UnwrapBoundTransparent(ctx, id);
  if (!IsValidBoundId(ctx, id)) {
    return false;
  }
  const auto* cmp = std::get_if<BoundComparisonExpression>(&ctx.expressions[id.value()].payload);
  if (cmp == nullptr || cmp->comparison != SqlComparison::Is) {
    return false;
  }
  const auto lc = ResolveBoundColumn(ctx, table, cmp->left, /*allow_collate=*/true);
  const auto rc = ResolveBoundColumn(ctx, table, cmp->right, /*allow_collate=*/true);
  if (lc == target && IsBoundNullLiteral(ctx, StripBoundCollate(ctx, cmp->right))) {
    return true;
  }
  if (rc == target && IsBoundNullLiteral(ctx, StripBoundCollate(ctx, cmp->left))) {
    return true;
  }
  return false;
}

[[nodiscard]] bool BoundTermImpliesColumnNotNull(const PartialIndexImplicationContext& ctx,
                                                 const CatalogTable& table, BoundExpressionId id,
                                                 const ColumnRef& target, std::size_t depth = 0U) {
  if (depth >= kMaxImplicationDepth) {
    return false;
  }
  id = UnwrapBoundTransparent(ctx, id);
  if (!IsValidBoundId(ctx, id)) {
    return false;
  }
  const auto& payload = ctx.expressions[id.value()].payload;
  if (const auto col = ResolveBoundColumn(ctx, table, id, /*allow_collate=*/true); col == target) {
    // Bare column used as truth predicate is only truthy when non-NULL and non-zero.
    return true;
  }
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
      unary != nullptr && unary->operation == BoundUnaryOperation::LogicalNot) {
    if (BoundTermImpliesColumnNull(ctx, table, unary->operand, target)) {
      return true;
    }
  }
  if (const auto* bin = std::get_if<BoundBinaryExpression>(&payload); bin != nullptr) {
    if (bin->operation == BoundBinaryOperation::LogicalAnd) {
      return BoundTermImpliesColumnNotNull(ctx, table, bin->left, target, depth + 1U) ||
             BoundTermImpliesColumnNotNull(ctx, table, bin->right, target, depth + 1U);
    }
    if (bin->operation == BoundBinaryOperation::LogicalOr) {
      return BoundTermImpliesColumnNotNull(ctx, table, bin->left, target, depth + 1U) &&
             BoundTermImpliesColumnNotNull(ctx, table, bin->right, target, depth + 1U);
    }
  }
  if (const auto* cmp = std::get_if<BoundComparisonExpression>(&payload); cmp != nullptr) {
    const auto lc = ResolveBoundColumn(ctx, table, cmp->left, /*allow_collate=*/true);
    const auto rc = ResolveBoundColumn(ctx, table, cmp->right, /*allow_collate=*/true);
    const bool matches_left = (lc == target);
    const bool matches_right = (rc == target);
    if (!matches_left && !matches_right) {
      return false;
    }
    switch (cmp->comparison) {
      case SqlComparison::Equal:
      case SqlComparison::NotEqual:
      case SqlComparison::Less:
      case SqlComparison::LessEqual:
      case SqlComparison::Greater:
      case SqlComparison::GreaterEqual:
        return true;
      case SqlComparison::IsNot: {
        const BoundExpressionId other =
            matches_left ? StripBoundCollate(ctx, cmp->right) : StripBoundCollate(ctx, cmp->left);
        return IsBoundNullLiteral(ctx, other);
      }
      case SqlComparison::Is: {
        const BoundExpressionId other =
            matches_left ? StripBoundCollate(ctx, cmp->right) : StripBoundCollate(ctx, cmp->left);
        const auto val = EvalBoundConstant(ctx, other);
        return val.has_value() && val->type() != SqlValueType::Null;
      }
    }
  }
  if (const auto* between = std::get_if<BoundBetweenExpression>(&payload);
      between != nullptr && !between->negated) {
    return ResolveBoundColumn(ctx, table, between->operand, /*allow_collate=*/true) == target;
  }
  if (const auto* in = std::get_if<BoundInExpression>(&payload); in != nullptr && !in->negated) {
    return ResolveBoundColumn(ctx, table, in->operand, /*allow_collate=*/true) == target;
  }
  if (const auto* tt = std::get_if<BoundTruthTestExpression>(&payload);
      tt != nullptr && !tt->negated) {
    return ResolveBoundColumn(ctx, table, tt->operand, /*allow_collate=*/true) == target;
  }
  if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload);
      call != nullptr && call->function.value() < ctx.scalar_functions.size()) {
    const BoundScalarFunction& fn = ctx.scalar_functions[call->function.value()];
    if (fn.is_builtin && fn.deterministic &&
        (CatalogNamesEqual(fn.name, "like") || CatalogNamesEqual(fn.name, "glob")) &&
        call->arguments.size() >= 2U) {
      return ResolveBoundColumn(ctx, table, call->arguments[1], /*allow_collate=*/true) == target;
    }
  }
  return false;
}

struct InferredAstCollation {
  bool known = false;
  bool is_explicit = false;
  std::optional<std::string> name{};
};

[[nodiscard]] InferredAstCollation InferAstOperandCollation(const SyntaxTree& tree, ExpressionId id,
                                                            const CatalogTable& table,
                                                            std::size_t depth = 0U) {
  if (depth >= kMaxImplicationDepth) {
    return {};
  }
  id = UnwrapAstParens(tree, id);
  const auto& payload = tree.expression(id).payload;
  if (const auto* coll = std::get_if<CollateExpression>(&payload); coll != nullptr) {
    auto decoded = DequoteSpan(tree, coll->collation);
    if (!decoded.has_value()) {
      return {};
    }
    return InferredAstCollation{
        .known = true,
        .is_explicit = true,
        .name = std::move(decoded),
    };
  }
  if (std::holds_alternative<LiteralExpression>(payload)) {
    return InferredAstCollation{.known = true};
  }
  if (const auto* ident = std::get_if<IdentifierExpression>(&payload); ident != nullptr) {
    if (const auto col = ResolveAstColumn(tree, id, table); col.has_value()) {
      return InferredAstCollation{
          .known = true,
          .is_explicit = false,
          .name = std::string{ColumnCollation(table, *col)},
      };
    }
    if (ident->name.parts.size() == 1U) {
      const auto decoded = DequoteSpan(tree, ident->name.parts.front());
      if (decoded.has_value() && !TableHasColumnName(table, *decoded) &&
          internal::DefaultBooleanValue(tree, *ident).has_value()) {
        return InferredAstCollation{.known = true};
      }
    }
    return {};
  }
  if (const auto* cast = std::get_if<CastExpression>(&payload); cast != nullptr) {
    return InferAstOperandCollation(tree, cast->operand, table, depth + 1U);
  }
  if (const auto* unary = std::get_if<UnaryExpression>(&payload); unary != nullptr) {
    InferredAstCollation child = InferAstOperandCollation(tree, unary->operand, table, depth + 1U);
    if (!child.known) {
      return {};
    }
    if (unary->op == UnaryOperator::Positive) {
      return child;
    }
    if (child.is_explicit) {
      return child;
    }
    return InferredAstCollation{.known = true};
  }
  return {};
}

[[nodiscard]] std::optional<std::string> SelectAstComparisonCollation(
    const InferredAstCollation& left,  // NOLINT(bugprone-easily-swappable-parameters)
    const InferredAstCollation& right) {
  if (!left.known || !right.known) {
    return std::nullopt;
  }
  if (left.is_explicit && left.name.has_value()) {
    return left.name;
  }
  if (right.is_explicit && right.name.has_value()) {
    return right.name;
  }
  if (left.name.has_value()) {
    return left.name;
  }
  if (right.name.has_value()) {
    return right.name;
  }
  return std::string{"BINARY"};
}

[[nodiscard]] bool AstEqualsBound(const SyntaxTree& tree, ExpressionId ast_id,
                                  const PartialIndexImplicationContext& ctx,
                                  const CatalogTable& table, BoundExpressionId bound_id,
                                  std::size_t depth = 0U);

[[nodiscard]] bool AstEqualsBound(const SyntaxTree& tree, ExpressionId ast_id,
                                  const PartialIndexImplicationContext& ctx,
                                  const CatalogTable& table, BoundExpressionId bound_id,
                                  std::size_t depth) {
  if (depth >= kMaxImplicationDepth) {
    return false;
  }
  ast_id = UnwrapAstParens(tree, ast_id);
  // Do NOT unwrap BoundLikelihoodExpression on nested operands: likely()/unlikely()/likelihood()
  // strip column affinity and collation from their operand. Top-level predicate likelihood is
  // already unwrapped by SingleTermImpliesAst before calling AstEqualsBound.
  bound_id = UnwrapBoundAliasOnly(ctx, bound_id);
  if (!IsValidBoundId(ctx, bound_id)) {
    return false;
  }

  // Constant-to-constant structural match.
  if (const auto ast_c = EvalAstConstant(tree, ast_id, table); ast_c.has_value()) {
    if (const auto b_c = EvalBoundConstant(ctx, bound_id, 0U, /*allow_likelihood=*/false);
        b_c.has_value()) {
      return ExactValueEqual(*ast_c, *b_c);
    }
  }
  // Column-to-column structural match.
  if (const auto ast_col = ResolveAstColumn(tree, ast_id, table); ast_col.has_value()) {
    if (const auto b_col = ResolveBoundColumn(ctx, table, bound_id, /*allow_collate=*/false,
                                              /*allow_likelihood=*/false);
        b_col.has_value()) {
      return *ast_col == *b_col;
    }
  }

  const auto& ast_payload = tree.expression(ast_id).payload;
  const auto& bound_payload = ctx.expressions[bound_id.value()].payload;

  if (const auto* a_coll = std::get_if<CollateExpression>(&ast_payload); a_coll != nullptr) {
    const auto* b_coll = std::get_if<BoundCollateExpression>(&bound_payload);
    if (b_coll == nullptr) {
      return false;
    }
    const auto a_name = DequoteSpan(tree, a_coll->collation);
    if (!a_name.has_value() ||
        !CatalogNamesEqual(*a_name, BoundCollationName(ctx, b_coll->collation))) {
      return false;
    }
    return AstEqualsBound(tree, a_coll->operand, ctx, table, b_coll->operand, depth + 1U);
  }
  if (const auto* a_cast = std::get_if<CastExpression>(&ast_payload); a_cast != nullptr) {
    const auto* b_cast = std::get_if<BoundCastExpression>(&bound_payload);
    if (b_cast == nullptr) {
      return false;
    }
    const auto type_name = DequoteSpan(tree, a_cast->type_name);
    if (!type_name.has_value() || CastTargetFromTypeName(*type_name) != b_cast->target) {
      return false;
    }
    return AstEqualsBound(tree, a_cast->operand, ctx, table, b_cast->operand, depth + 1U);
  }
  if (const auto* a_nt = std::get_if<NullTestExpression>(&ast_payload); a_nt != nullptr) {
    const auto* b_cmp = std::get_if<BoundComparisonExpression>(&bound_payload);
    if (b_cmp == nullptr) {
      return false;
    }
    const SqlComparison expected = a_nt->negated ? SqlComparison::IsNot : SqlComparison::Is;
    if (b_cmp->comparison != expected || !IsBoundNullLiteral(ctx, b_cmp->right)) {
      return false;
    }
    return AstEqualsBound(tree, a_nt->operand, ctx, table, b_cmp->left, depth + 1U);
  }
  if (const auto* a_unary = std::get_if<UnaryExpression>(&ast_payload); a_unary != nullptr) {
    const auto* b_unary = std::get_if<BoundUnaryExpression>(&bound_payload);
    if (b_unary == nullptr) {
      return false;
    }
    BoundUnaryOperation expected = BoundUnaryOperation::Positive;
    switch (a_unary->op) {
      case UnaryOperator::Positive:
        expected = BoundUnaryOperation::Positive;
        break;
      case UnaryOperator::Negative:
        expected = BoundUnaryOperation::Negative;
        break;
      case UnaryOperator::BitwiseNot:
        expected = BoundUnaryOperation::BitwiseNot;
        break;
      case UnaryOperator::Not:
        expected = BoundUnaryOperation::LogicalNot;
        break;
    }
    return b_unary->operation == expected &&
           AstEqualsBound(tree, a_unary->operand, ctx, table, b_unary->operand, depth + 1U);
  }
  if (const auto* a_bin = std::get_if<BinaryExpression>(&ast_payload); a_bin != nullptr) {
    if (a_bin->op == BinaryOperator::Is || a_bin->op == BinaryOperator::IsNot) {
      if (const auto truth = AstTruthLiteral(tree, a_bin->right, table); truth.has_value()) {
        const auto* b_tt = std::get_if<BoundTruthTestExpression>(&bound_payload);
        if (b_tt == nullptr) {
          return false;
        }
        const BoundTruthValue expected = *truth ? BoundTruthValue::True : BoundTruthValue::False;
        return b_tt->expected == expected &&
               b_tt->negated == (a_bin->op == BinaryOperator::IsNot) &&
               AstEqualsBound(tree, a_bin->left, ctx, table, b_tt->operand, depth + 1U);
      }
    }
    if (const auto cmp_op = ToSqlComparison(a_bin->op); cmp_op.has_value()) {
      const auto* b_cmp = std::get_if<BoundComparisonExpression>(&bound_payload);
      if (b_cmp == nullptr) {
        return false;
      }
      const InferredAstCollation left_coll = InferAstOperandCollation(tree, a_bin->left, table);
      const InferredAstCollation right_coll = InferAstOperandCollation(tree, a_bin->right, table);
      const std::optional<std::string> expected_coll =
          SelectAstComparisonCollation(left_coll, right_coll);
      if (expected_coll.has_value() &&
          !CatalogNamesEqual(*expected_coll, BoundCollationName(ctx, b_cmp->collation))) {
        return false;
      }
      if (b_cmp->comparison == *cmp_op &&
          AstEqualsBound(tree, a_bin->left, ctx, table, b_cmp->left, depth + 1U) &&
          AstEqualsBound(tree, a_bin->right, ctx, table, b_cmp->right, depth + 1U)) {
        return true;
      }
      // Commuting operands can change left-wins collation precedence; require known collations.
      if (expected_coll.has_value() && b_cmp->comparison == ReverseComparison(*cmp_op) &&
          AstEqualsBound(tree, a_bin->left, ctx, table, b_cmp->right, depth + 1U) &&
          AstEqualsBound(tree, a_bin->right, ctx, table, b_cmp->left, depth + 1U)) {
        return true;
      }
      return false;
    }
    if (a_bin->op == BinaryOperator::Like || a_bin->op == BinaryOperator::NotLike ||
        a_bin->op == BinaryOperator::Glob || a_bin->op == BinaryOperator::NotGlob) {
      const bool negated =
          a_bin->op == BinaryOperator::NotLike || a_bin->op == BinaryOperator::NotGlob;
      const std::string_view fn_name =
          (a_bin->op == BinaryOperator::Glob || a_bin->op == BinaryOperator::NotGlob) ? "glob"
                                                                                      : "like";
      BoundExpressionId target_call = bound_id;
      if (negated) {
        const auto* b_not = std::get_if<BoundUnaryExpression>(&bound_payload);
        if (b_not == nullptr || b_not->operation != BoundUnaryOperation::LogicalNot) {
          return false;
        }
        target_call = UnwrapBoundAliasOnly(ctx, b_not->operand);
        if (!IsValidBoundId(ctx, target_call)) {
          return false;
        }
      }
      const auto* b_call =
          std::get_if<BoundScalarCallExpression>(&ctx.expressions[target_call.value()].payload);
      const std::size_t expected_args = a_bin->escape.has_value() ? 3U : 2U;
      if (b_call == nullptr || b_call->function.value() >= ctx.scalar_functions.size() ||
          b_call->arguments.size() != expected_args) {
        return false;
      }
      const BoundScalarFunction& fn = ctx.scalar_functions[b_call->function.value()];
      return fn.deterministic && CatalogNamesEqual(fn.name, fn_name) &&
             AstEqualsBound(tree, a_bin->right, ctx, table, b_call->arguments[0], depth + 1U) &&
             AstEqualsBound(tree, a_bin->left, ctx, table, b_call->arguments[1], depth + 1U) &&
             (!a_bin->escape.has_value() ||
              AstEqualsBound(tree, *a_bin->escape, ctx, table, b_call->arguments[2], depth + 1U));
    }
    if (a_bin->op == BinaryOperator::JsonExtract || a_bin->op == BinaryOperator::JsonExtractText) {
      const auto* b_call = std::get_if<BoundScalarCallExpression>(&bound_payload);
      if (b_call == nullptr || b_call->function.value() >= ctx.scalar_functions.size() ||
          b_call->arguments.size() != 2U) {
        return false;
      }
      const std::string_view fn_name = a_bin->op == BinaryOperator::JsonExtractText ? "->>" : "->";
      const BoundScalarFunction& fn = ctx.scalar_functions[b_call->function.value()];
      return fn.deterministic && CatalogNamesEqual(fn.name, fn_name) &&
             AstEqualsBound(tree, a_bin->left, ctx, table, b_call->arguments[0], depth + 1U) &&
             AstEqualsBound(tree, a_bin->right, ctx, table, b_call->arguments[1], depth + 1U);
    }
    if (const auto b_op = ToBoundBinaryOp(a_bin->op); b_op.has_value()) {
      const auto* b_bin = std::get_if<BoundBinaryExpression>(&bound_payload);
      if (b_bin == nullptr || b_bin->operation != *b_op) {
        return false;
      }
      return AstEqualsBound(tree, a_bin->left, ctx, table, b_bin->left, depth + 1U) &&
             AstEqualsBound(tree, a_bin->right, ctx, table, b_bin->right, depth + 1U);
    }
    return false;
  }
  if (const auto* a_fn = std::get_if<FunctionCallExpression>(&ast_payload); a_fn != nullptr) {
    if (a_fn->distinct || !a_fn->order_by.empty() || a_fn->filter.has_value() ||
        a_fn->over.has_value() || a_fn->name.parts.size() != 1U) {
      return false;
    }
    const auto fn_name = DequoteSpan(tree, a_fn->name.parts.front());
    if (!fn_name.has_value()) {
      return false;
    }
    if (CatalogNamesEqual(*fn_name, "coalesce") || CatalogNamesEqual(*fn_name, "ifnull")) {
      const auto* b_coal = std::get_if<BoundCoalesceExpression>(&bound_payload);
      if (b_coal == nullptr || b_coal->arguments.size() != a_fn->arguments.size()) {
        return false;
      }
      for (std::size_t i = 0; i < a_fn->arguments.size(); ++i) {
        if (!AstEqualsBound(tree, a_fn->arguments[i], ctx, table, b_coal->arguments[i],
                            depth + 1U)) {
          return false;
        }
      }
      return true;
    }
    if (CatalogNamesEqual(*fn_name, "iif") || CatalogNamesEqual(*fn_name, "if")) {
      const auto* b_cond = std::get_if<BoundConditionalExpression>(&bound_payload);
      if (b_cond == nullptr || b_cond->arguments.size() != a_fn->arguments.size()) {
        return false;
      }
      for (std::size_t i = 0; i < a_fn->arguments.size(); ++i) {
        if (!AstEqualsBound(tree, a_fn->arguments[i], ctx, table, b_cond->arguments[i],
                            depth + 1U)) {
          return false;
        }
      }
      return true;
    }
    if (CatalogNamesEqual(*fn_name, "likely") || CatalogNamesEqual(*fn_name, "unlikely") ||
        CatalogNamesEqual(*fn_name, "likelihood")) {
      const auto* b_like = std::get_if<BoundLikelihoodExpression>(&bound_payload);
      if (b_like == nullptr || a_fn->arguments.empty()) {
        return false;
      }
      const bool is_likelihood = CatalogNamesEqual(*fn_name, "likelihood");
      if (is_likelihood ? (a_fn->arguments.size() != 2U) : (a_fn->arguments.size() != 1U)) {
        return false;
      }
      return AstEqualsBound(tree, a_fn->arguments[0], ctx, table, b_like->operand, depth + 1U);
    }
    const auto* b_call = std::get_if<BoundScalarCallExpression>(&bound_payload);
    if (b_call == nullptr || b_call->function.value() >= ctx.scalar_functions.size() ||
        b_call->arguments.size() != a_fn->arguments.size()) {
      return false;
    }
    const BoundScalarFunction& fn = ctx.scalar_functions[b_call->function.value()];
    if (!fn.deterministic || !CatalogNamesEqual(fn.name, *fn_name)) {
      return false;
    }
    for (std::size_t i = 0; i < a_fn->arguments.size(); ++i) {
      if (!AstEqualsBound(tree, a_fn->arguments[i], ctx, table, b_call->arguments[i], depth + 1U)) {
        return false;
      }
    }
    return true;
  }
  if (const auto* a_bet = std::get_if<BetweenExpression>(&ast_payload); a_bet != nullptr) {
    const auto* b_bet = std::get_if<BoundBetweenExpression>(&bound_payload);
    if (b_bet == nullptr || a_bet->negated != b_bet->negated) {
      return false;
    }
    return AstEqualsBound(tree, a_bet->operand, ctx, table, b_bet->operand, depth + 1U) &&
           AstEqualsBound(tree, a_bet->low, ctx, table, b_bet->low, depth + 1U) &&
           AstEqualsBound(tree, a_bet->high, ctx, table, b_bet->high, depth + 1U);
  }
  if (const auto* a_in = std::get_if<InExpression>(&ast_payload); a_in != nullptr) {
    const auto* b_in = std::get_if<BoundInExpression>(&bound_payload);
    if (b_in == nullptr || a_in->negated != b_in->negated || b_in->query.has_value() ||
        a_in->values.size() != b_in->values.size()) {
      return false;
    }
    if (!AstEqualsBound(tree, a_in->operand, ctx, table, b_in->operand, depth + 1U)) {
      return false;
    }
    for (std::size_t i = 0; i < a_in->values.size(); ++i) {
      if (!AstEqualsBound(tree, a_in->values[i], ctx, table, b_in->values[i], depth + 1U)) {
        return false;
      }
    }
    return true;
  }
  if (const auto* a_case = std::get_if<CaseExpression>(&ast_payload); a_case != nullptr) {
    if (a_case->base.has_value()) {
      const auto* b_case = std::get_if<BoundCaseExpression>(&bound_payload);
      if (b_case == nullptr ||
          a_case->else_expression.has_value() != b_case->else_expression.has_value() ||
          a_case->branches.size() != b_case->branches.size()) {
        return false;
      }
      if (!AstEqualsBound(tree, *a_case->base, ctx, table, b_case->base, depth + 1U)) {
        return false;
      }
      for (std::size_t i = 0; i < a_case->branches.size(); ++i) {
        if (!AstEqualsBound(tree, a_case->branches[i].when, ctx, table, b_case->branches[i].when,
                            depth + 1U) ||
            !AstEqualsBound(tree, a_case->branches[i].then, ctx, table, b_case->branches[i].then,
                            depth + 1U)) {
          return false;
        }
      }
      if (a_case->else_expression.has_value() &&
          !AstEqualsBound(tree, *a_case->else_expression, ctx, table, *b_case->else_expression,
                          depth + 1U)) {
        return false;
      }
      return true;
    }
    const auto* b_cond = std::get_if<BoundConditionalExpression>(&bound_payload);
    const std::size_t expected_args =
        a_case->branches.size() * 2U + (a_case->else_expression.has_value() ? 1U : 0U);
    if (b_cond == nullptr || b_cond->arguments.size() != expected_args) {
      return false;
    }
    for (std::size_t i = 0; i < a_case->branches.size(); ++i) {
      if (!AstEqualsBound(tree, a_case->branches[i].when, ctx, table, b_cond->arguments[i * 2U],
                          depth + 1U) ||
          !AstEqualsBound(tree, a_case->branches[i].then, ctx, table,
                          b_cond->arguments[i * 2U + 1U], depth + 1U)) {
        return false;
      }
    }
    if (a_case->else_expression.has_value() &&
        !AstEqualsBound(tree, *a_case->else_expression, ctx, table, b_cond->arguments.back(),
                        depth + 1U)) {
      return false;
    }
    return true;
  }
  return false;
}

class PartialIndexImplicationChecker final {
 public:
  PartialIndexImplicationChecker(const PartialIndexImplicationContext& ctx,
                                 const CatalogTable& table, const SyntaxTree& idx_tree,
                                 std::span<const BoundExpressionId> query_terms)
      : ctx_(ctx), table_(table), idx_tree_(idx_tree), query_terms_(query_terms) {}

  [[nodiscard]] bool Check(ExpressionId idx_expr) const {
    return TermsImplyAst(query_terms_, idx_expr, /*negated=*/false, 0U);
  }

 private:
  [[nodiscard]] bool TermsImplyAst(std::span<const BoundExpressionId> terms, ExpressionId idx_expr,
                                   bool negated, std::size_t depth) const {
    if (depth >= kMaxImplicationDepth) {
      return false;
    }
    idx_expr = UnwrapAstParens(idx_tree_, idx_expr);
    const auto& payload = idx_tree_.expression(idx_expr).payload;

    // Handle NOT wrapper on the index predicate via Kleene 3-valued logic equivalences.
    if (const auto* unary = std::get_if<UnaryExpression>(&payload);
        unary != nullptr && unary->op == UnaryOperator::Not) {
      return TermsImplyAst(terms, unary->operand, !negated, depth + 1U);
    }

    // Constant index predicate (e.g., WHERE 1 / WHERE TRUE).
    if (const auto c = EvalAstConstant(idx_tree_, idx_expr, table_); c.has_value()) {
      const SqlTruthValue truth = EvaluateSqlTruth(*c);
      if (truth == SqlTruthValue::Null) {
        return false;
      }
      return negated ? (truth == SqlTruthValue::False) : (truth == SqlTruthValue::True);
    }

    // Logical AND / OR decomposition on index side.
    if (const auto* bin = std::get_if<BinaryExpression>(&payload); bin != nullptr) {
      if ((!negated && bin->op == BinaryOperator::And) ||
          (negated && bin->op == BinaryOperator::Or)) {
        return TermsImplyAst(terms, bin->left, negated, depth + 1U) &&
               TermsImplyAst(terms, bin->right, negated, depth + 1U);
      }
      if ((!negated && bin->op == BinaryOperator::Or) ||
          (negated && bin->op == BinaryOperator::And)) {
        if (TermsImplyAst(terms, bin->left, negated, depth + 1U) ||
            TermsImplyAst(terms, bin->right, negated, depth + 1U)) {
          return true;
        }
        // Check if any single query term (e.g. a query OR or IN) implies the whole disjunction.
        for (const BoundExpressionId q : terms) {
          if (SingleTermImpliesAst(q, idx_expr, negated, depth + 1U)) {
            return true;
          }
        }
        return false;
      }
    }

    // Non-negated BETWEEN on index side: `col BETWEEN lo AND hi` <=> `col >= lo AND col <= hi`.
    if (const auto* bet = std::get_if<BetweenExpression>(&payload);
        bet != nullptr && !bet->negated && !negated) {
      std::optional<std::string> op_coll;
      const ExpressionId op_id = StripAstCollate(idx_tree_, bet->operand, &op_coll);
      if (const auto col = ResolveAstColumn(idx_tree_, op_id, table_); col.has_value()) {
        std::optional<std::string> lo_coll;
        std::optional<std::string> hi_coll;
        const ExpressionId lo_id = StripAstCollate(idx_tree_, bet->low, &lo_coll);
        const ExpressionId hi_id = StripAstCollate(idx_tree_, bet->high, &hi_coll);
        const auto lo = EvalAstConstant(idx_tree_, lo_id, table_);
        const auto hi = EvalAstConstant(idx_tree_, hi_id, table_);
        if (lo.has_value() && hi.has_value() && lo->type() != SqlValueType::Null &&
            hi->type() != SqlValueType::Null) {
          std::string resolved_lo_coll =
              op_coll.has_value()
                  ? *op_coll
                  : (lo_coll.has_value() ? std::move(*lo_coll)
                                         : std::string{ColumnCollation(table_, *col)});
          std::string resolved_hi_coll =
              op_coll.has_value()
                  ? std::move(*op_coll)
                  : (hi_coll.has_value() ? std::move(*hi_coll)
                                         : std::string{ColumnCollation(table_, *col)});
          const ExtractedColConstCmp lower_cmp{
              .column = *col,
              .op = SqlComparison::GreaterEqual,
              .value = lo->Clone(),
              .affinity = ColumnAffinity(table_, *col),
              .collation = std::move(resolved_lo_coll),
          };
          const ExtractedColConstCmp upper_cmp{
              .column = *col,
              .op = SqlComparison::LessEqual,
              .value = hi->Clone(),
              .affinity = ColumnAffinity(table_, *col),
              .collation = std::move(resolved_hi_coll),
          };
          if (TermsImplyComparison(terms, lower_cmp, depth + 1U) &&
              TermsImplyComparison(terms, upper_cmp, depth + 1U)) {
            return true;
          }
        }
      }
    }

    // Non-negated IN on index side: `col IN (v1, v2, ...)` <=> `col = v1 OR col = v2 OR ...`.
    if (const auto* in = std::get_if<InExpression>(&payload);
        in != nullptr && !in->negated && !negated && !in->values.empty()) {
      std::optional<std::string> op_coll;
      const ExpressionId op_id = StripAstCollate(idx_tree_, in->operand, &op_coll);
      if (const auto col = ResolveAstColumn(idx_tree_, op_id, table_); col.has_value()) {
        const std::string resolved_coll =
            op_coll.has_value() ? std::move(*op_coll) : std::string{ColumnCollation(table_, *col)};
        for (const ExpressionId val_id : in->values) {
          const auto v = EvalAstConstant(idx_tree_, val_id, table_);
          if (v.has_value() && v->type() != SqlValueType::Null) {
            const ExtractedColConstCmp eq_cmp{
                .column = *col,
                .op = SqlComparison::Equal,
                .value = v->Clone(),
                .affinity = ColumnAffinity(table_, *col),
                .collation = resolved_coll,
            };
            if (TermsImplyComparison(terms, eq_cmp, depth + 1U)) {
              return true;
            }
          }
        }
      }
    }

    // Check whether any single query term implies this index atom.
    for (const BoundExpressionId q : terms) {
      if (SingleTermImpliesAst(q, idx_expr, negated, depth + 1U)) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool TermsImplyComparison(std::span<const BoundExpressionId> terms,
                                          const ExtractedColConstCmp& target_cmp,
                                          std::size_t depth) const {
    if (depth >= kMaxImplicationDepth) {
      return false;
    }
    for (const BoundExpressionId q : terms) {
      if (SingleTermImpliesComparison(q, target_cmp, depth + 1U)) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool SingleTermImpliesComparison(BoundExpressionId q_id,
                                                 const ExtractedColConstCmp& target_cmp,
                                                 std::size_t depth) const {
    if (depth >= kMaxImplicationDepth) {
      return false;
    }
    q_id = UnwrapBoundTransparent(ctx_, q_id);
    if (!IsValidBoundId(ctx_, q_id)) {
      return false;
    }
    const auto& payload = ctx_.expressions[q_id.value()].payload;

    // Query AND: either branch suffices.
    if (const auto* bin = std::get_if<BoundBinaryExpression>(&payload); bin != nullptr) {
      if (bin->operation == BoundBinaryOperation::LogicalAnd) {
        return SingleTermImpliesComparison(bin->left, target_cmp, depth + 1U) ||
               SingleTermImpliesComparison(bin->right, target_cmp, depth + 1U);
      }
      // Query OR: BOTH branches must imply target_cmp.
      if (bin->operation == BoundBinaryOperation::LogicalOr) {
        return SingleTermImpliesComparison(bin->left, target_cmp, depth + 1U) &&
               SingleTermImpliesComparison(bin->right, target_cmp, depth + 1U);
      }
    }

    // Query BETWEEN (non-negated): either `col >= lo` or `col <= hi` suffices.
    if (const auto* bet = std::get_if<BoundBetweenExpression>(&payload);
        bet != nullptr && !bet->negated) {
      const auto col = ResolveBoundColumn(ctx_, table_, bet->operand, /*allow_collate=*/true);
      if (col == target_cmp.column) {
        const auto lo = EvalBoundConstant(ctx_, StripBoundCollate(ctx_, bet->low));
        if (lo.has_value() &&
            NormalizeComparisonAffinity(bet->low_affinity) ==
                NormalizeComparisonAffinity(target_cmp.affinity) &&
            CatalogNamesEqual(BoundCollationName(ctx_, bet->low_collation), target_cmp.collation) &&
            CompareImplies(SqlComparison::GreaterEqual, *lo, target_cmp.op, target_cmp.value,
                           target_cmp.affinity, target_cmp.collation)) {
          return true;
        }
        const auto hi = EvalBoundConstant(ctx_, StripBoundCollate(ctx_, bet->high));
        if (hi.has_value() &&
            NormalizeComparisonAffinity(bet->high_affinity) ==
                NormalizeComparisonAffinity(target_cmp.affinity) &&
            CatalogNamesEqual(BoundCollationName(ctx_, bet->high_collation),
                              target_cmp.collation) &&
            CompareImplies(SqlComparison::LessEqual, *hi, target_cmp.op, target_cmp.value,
                           target_cmp.affinity, target_cmp.collation)) {
          return true;
        }
      }
    }

    // Query IN (non-negated, constant list): EVERY element must imply target_cmp.
    if (const auto* in = std::get_if<BoundInExpression>(&payload);
        in != nullptr && !in->negated && !in->query.has_value() && !in->values.empty()) {
      const auto col = ResolveBoundColumn(ctx_, table_, in->operand, /*allow_collate=*/true);
      if (col == target_cmp.column &&
          NormalizeComparisonAffinity(in->affinity) ==
              NormalizeComparisonAffinity(target_cmp.affinity) &&
          CatalogNamesEqual(BoundCollationName(ctx_, in->collation), target_cmp.collation)) {
        bool all_ok = true;
        for (const BoundExpressionId val_id : in->values) {
          const auto v = EvalBoundConstant(ctx_, val_id);
          if (!v.has_value() ||
              !CompareImplies(SqlComparison::Equal, *v, target_cmp.op, target_cmp.value,
                              target_cmp.affinity, target_cmp.collation)) {
            all_ok = false;
            break;
          }
        }
        if (all_ok) {
          return true;
        }
      }
    }

    // Direct `col IS NULL` implies `col IS NOT <non-null const>`.
    if (target_cmp.op == SqlComparison::IsNot && target_cmp.value.type() != SqlValueType::Null &&
        BoundTermImpliesColumnNull(ctx_, table_, q_id, target_cmp.column)) {
      return true;
    }

    // Direct comparison-to-comparison implication.
    if (const auto q_cmp = ExtractBoundColConstCmp(ctx_, table_, q_id); q_cmp.has_value()) {
      if (q_cmp->column == target_cmp.column &&
          NormalizeComparisonAffinity(q_cmp->affinity) ==
              NormalizeComparisonAffinity(target_cmp.affinity) &&
          CatalogNamesEqual(q_cmp->collation, target_cmp.collation)) {
        if (q_cmp->op == SqlComparison::IsNot && target_cmp.op == SqlComparison::IsNot) {
          const TypeAffinity cmp_aff = NormalizeComparisonAffinity(target_cmp.affinity);
          const SqlValue qv = ApplyAffinity(q_cmp->value.Clone(), cmp_aff);
          const SqlValue iv = ApplyAffinity(target_cmp.value.Clone(), cmp_aff);
          const auto ord = CompareConstantsUnderCollation(qv, iv, target_cmp.collation);
          if (ord.has_value() && *ord == std::weak_ordering::equivalent) {
            return true;
          }
        }
        if (CompareImplies(q_cmp->op, q_cmp->value, target_cmp.op, target_cmp.value,
                           target_cmp.affinity, target_cmp.collation)) {
          return true;
        }
      }
    }
    return false;
  }

  [[nodiscard]] bool ConstEqImpliesAst(const ColumnRef& col, const SqlValue& q_val,
                                       TypeAffinity q_aff, std::string_view q_coll,
                                       ExpressionId idx_expr, bool negated,
                                       std::size_t depth) const {
    if (depth >= kMaxImplicationDepth || q_val.type() == SqlValueType::Null) {
      return false;
    }
    idx_expr = UnwrapAstParens(idx_tree_, idx_expr);
    const auto& payload = idx_tree_.expression(idx_expr).payload;
    if (const auto* unary = std::get_if<UnaryExpression>(&payload);
        unary != nullptr && unary->op == UnaryOperator::Not) {
      return ConstEqImpliesAst(col, q_val, q_aff, q_coll, unary->operand, !negated, depth + 1U);
    }
    if (const auto* bin = std::get_if<BinaryExpression>(&payload); bin != nullptr) {
      if ((!negated && bin->op == BinaryOperator::And) ||
          (negated && bin->op == BinaryOperator::Or)) {
        return ConstEqImpliesAst(col, q_val, q_aff, q_coll, bin->left, negated, depth + 1U) &&
               ConstEqImpliesAst(col, q_val, q_aff, q_coll, bin->right, negated, depth + 1U);
      }
      if ((!negated && bin->op == BinaryOperator::Or) ||
          (negated && bin->op == BinaryOperator::And)) {
        return ConstEqImpliesAst(col, q_val, q_aff, q_coll, bin->left, negated, depth + 1U) ||
               ConstEqImpliesAst(col, q_val, q_aff, q_coll, bin->right, negated, depth + 1U);
      }
    }
    if (const auto null_check = ExtractAstNullCheck(idx_tree_, idx_expr, table_);
        null_check.has_value()) {
      const bool need_not_null = negated ? !null_check->is_not_null : null_check->is_not_null;
      return need_not_null && null_check->column == col;
    }
    if (const auto* idx_in = std::get_if<InExpression>(&payload);
        idx_in != nullptr && !idx_in->negated && !negated && !idx_in->values.empty()) {
      std::optional<std::string> op_coll;
      const ExpressionId op_id = StripAstCollate(idx_tree_, idx_in->operand, &op_coll);
      const auto idx_col = ResolveAstColumn(idx_tree_, op_id, table_);
      const std::string resolved_coll =
          op_coll.has_value() ? std::move(*op_coll) : std::string{ColumnCollation(table_, col)};
      if (idx_col == col &&
          NormalizeComparisonAffinity(q_aff) ==
              NormalizeComparisonAffinity(ColumnAffinity(table_, col)) &&
          CatalogNamesEqual(q_coll, resolved_coll)) {
        const TypeAffinity aff = ColumnAffinity(table_, col);
        for (const ExpressionId iv_id : idx_in->values) {
          const auto iv = EvalAstConstant(idx_tree_, iv_id, table_);
          if (iv.has_value() && CompareImplies(SqlComparison::Equal, q_val, SqlComparison::Equal,
                                               *iv, aff, resolved_coll)) {
            return true;
          }
        }
      }
    }
    if (auto idx_cmp = ExtractAstColConstCmp(idx_tree_, idx_expr, table_); idx_cmp.has_value()) {
      if (negated) {
        const auto neg_op = NegateComparison(idx_cmp->op);
        if (!neg_op.has_value()) {
          return false;
        }
        idx_cmp->op = *neg_op;
      }
      return idx_cmp->column == col &&
             NormalizeComparisonAffinity(q_aff) == NormalizeComparisonAffinity(idx_cmp->affinity) &&
             CatalogNamesEqual(q_coll, idx_cmp->collation) &&
             CompareImplies(SqlComparison::Equal, q_val, idx_cmp->op, idx_cmp->value,
                            idx_cmp->affinity, idx_cmp->collation);
    }
    return false;
  }

  [[nodiscard]] bool SingleTermImpliesAst(BoundExpressionId q_id, ExpressionId idx_expr,
                                          bool negated, std::size_t depth) const {
    if (depth >= kMaxImplicationDepth) {
      return false;
    }
    q_id = UnwrapBoundTransparent(ctx_, q_id);
    if (!IsValidBoundId(ctx_, q_id)) {
      return false;
    }
    const auto& q_payload = ctx_.expressions[q_id.value()].payload;

    // Query AND: pass both conjuncts into TermsImplyAst.
    if (const auto* q_bin = std::get_if<BoundBinaryExpression>(&q_payload); q_bin != nullptr) {
      if (q_bin->operation == BoundBinaryOperation::LogicalAnd) {
        const std::array<BoundExpressionId, 2> pair{q_bin->left, q_bin->right};
        return TermsImplyAst(pair, idx_expr, negated, depth + 1U);
      }
      // Query OR: BOTH branches must independently imply idx_expr!
      if (q_bin->operation == BoundBinaryOperation::LogicalOr) {
        const std::array<BoundExpressionId, 1> lhs{q_bin->left};
        const std::array<BoundExpressionId, 1> rhs{q_bin->right};
        return TermsImplyAst(lhs, idx_expr, negated, depth + 1U) &&
               TermsImplyAst(rhs, idx_expr, negated, depth + 1U);
      }
    }

    // Query IN (non-negated, constant list): every element must independently imply idx_expr!
    if (const auto* q_in = std::get_if<BoundInExpression>(&q_payload);
        q_in != nullptr && !q_in->negated && !q_in->query.has_value() && !q_in->values.empty()) {
      if (const auto col = ResolveBoundColumn(ctx_, table_, q_in->operand, /*allow_collate=*/true);
          col.has_value()) {
        const std::string_view coll = BoundCollationName(ctx_, q_in->collation);
        bool all_covered = true;
        for (const BoundExpressionId qv_id : q_in->values) {
          const auto qv = EvalBoundConstant(ctx_, qv_id);
          if (!qv.has_value() ||
              !ConstEqImpliesAst(*col, *qv, q_in->affinity, coll, idx_expr, negated, depth + 1U)) {
            all_covered = false;
            break;
          }
        }
        if (all_covered) {
          return true;
        }
      }
    }

    // Index `col IS NULL` / `col IS NOT NULL`.
    if (const auto null_check = ExtractAstNullCheck(idx_tree_, idx_expr, table_);
        null_check.has_value()) {
      const bool need_not_null = negated ? !null_check->is_not_null : null_check->is_not_null;
      return need_not_null ? BoundTermImpliesColumnNotNull(ctx_, table_, q_id, null_check->column)
                           : BoundTermImpliesColumnNull(ctx_, table_, q_id, null_check->column);
    }

    // Index `col <op> const` comparison (with optional NOT negation).
    if (auto idx_cmp = ExtractAstColConstCmp(idx_tree_, idx_expr, table_); idx_cmp.has_value()) {
      if (negated) {
        const auto neg_op = NegateComparison(idx_cmp->op);
        if (!neg_op.has_value()) {
          return false;
        }
        idx_cmp->op = *neg_op;
      }
      if (SingleTermImpliesComparison(q_id, *idx_cmp, depth + 1U)) {
        return true;
      }
    }

    // Exact structural equivalence fallback (handles arbitrary deterministic predicates such as
    // `length(a) > 3`, `a LIKE 'foo%'`, `a + b = 10`, `coalesce(a, 0) > 0`, etc.).
    if (!negated && AstEqualsBound(idx_tree_, idx_expr, ctx_, table_, q_id)) {
      return true;
    }
    if (negated) {
      if (const auto* q_not = std::get_if<BoundUnaryExpression>(&q_payload);
          q_not != nullptr && q_not->operation == BoundUnaryOperation::LogicalNot &&
          AstEqualsBound(idx_tree_, idx_expr, ctx_, table_, q_not->operand)) {
        return true;
      }
    }
    return false;
  }

  const PartialIndexImplicationContext& ctx_;
  const CatalogTable& table_;
  const SyntaxTree& idx_tree_;
  std::span<const BoundExpressionId> query_terms_;
};

[[nodiscard]] bool TermCanImplyPartialIndex(const BoundSelectCore& core, std::size_t position,
                                            std::span<const SourceJoinKind> joins,
                                            const ReadPredicateTerm& term) noexcept {
  const auto& source = core.table_sources[position];
  if (SourceIsLeftOfRightJoin(joins, position)) {
    return false;
  }
  const bool preserves_left = SourceJoinPreservesLeft(joins[position]);
  const bool preserves_right = SourceJoinPreservesRight(joins[position]);
  if (preserves_left && preserves_right) {
    return false;
  }
  if (preserves_left) {
    return term.outer_on && term.constraint_owner == source.id;
  }
  return !term.outer_on;
}

[[nodiscard]] std::optional<AstNullCheck> ExtractBoundNullCheck(
    const PartialIndexImplicationContext& ctx, const CatalogTable& table, BoundExpressionId id,
    std::size_t depth = 0U) noexcept {
  if (depth >= kMaxImplicationDepth) {
    return std::nullopt;
  }
  id = UnwrapBoundTransparent(ctx, id);
  if (!IsValidBoundId(ctx, id)) {
    return std::nullopt;
  }
  const auto& payload = ctx.expressions[id.value()].payload;
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
      unary != nullptr && unary->operation == BoundUnaryOperation::LogicalNot) {
    const auto inner = ExtractBoundNullCheck(ctx, table, unary->operand, depth + 1U);
    if (inner.has_value()) {
      return AstNullCheck{.column = inner->column, .is_not_null = !inner->is_not_null};
    }
    return std::nullopt;
  }
  const auto* cmp = std::get_if<BoundComparisonExpression>(&payload);
  if (cmp == nullptr ||
      (cmp->comparison != SqlComparison::Is && cmp->comparison != SqlComparison::IsNot)) {
    return std::nullopt;
  }
  const bool is_not_null = cmp->comparison == SqlComparison::IsNot;
  if (const auto lc = ResolveBoundColumn(ctx, table, cmp->left, /*allow_collate=*/true);
      lc.has_value() && IsBoundNullLiteral(ctx, StripBoundCollate(ctx, cmp->right))) {
    return AstNullCheck{.column = *lc, .is_not_null = is_not_null};
  }
  if (const auto rc = ResolveBoundColumn(ctx, table, cmp->right, /*allow_collate=*/true);
      rc.has_value() && IsBoundNullLiteral(ctx, StripBoundCollate(ctx, cmp->left))) {
    return AstNullCheck{.column = *rc, .is_not_null = is_not_null};
  }
  return std::nullopt;
}

[[nodiscard]] bool AstTermImpliesColumnNull(const SyntaxTree& tree, ExpressionId ast_id,
                                            const CatalogTable& table, const ColumnRef& target) {
  const auto check = ExtractAstNullCheck(tree, ast_id, table);
  return check.has_value() && !check->is_not_null && check->column == target;
}

[[nodiscard]] bool AstTermImpliesColumnNotNull(const SyntaxTree& tree, ExpressionId ast_id,
                                               const CatalogTable& table, const ColumnRef& target) {
  ast_id = UnwrapAstParens(tree, ast_id);
  if (const auto check = ExtractAstNullCheck(tree, ast_id, table);
      check.has_value() && check->is_not_null && check->column == target) {
    return true;
  }
  if (const auto col = ResolveAstColumn(tree, ast_id, table); col == target) {
    return true;
  }
  if (const auto cmp = ExtractAstColConstCmp(tree, ast_id, table);
      cmp.has_value() && cmp->column == target && cmp->op != SqlComparison::Is &&
      cmp->op != SqlComparison::IsNot && cmp->value.type() != SqlValueType::Null) {
    return true;
  }
  if (ast_id.value < tree.expressions().size()) {
    if (const auto* in = std::get_if<InExpression>(&tree.expression(ast_id).payload);
        in != nullptr && !in->negated && !in->values.empty()) {
      const ExpressionId op_id = StripAstCollate(tree, in->operand, nullptr);
      if (ResolveAstColumn(tree, op_id, table) == target) {
        return true;
      }
    }
  }
  return false;
}

void CollectAstAndConjuncts(const SyntaxTree& tree, ExpressionId root,
                            std::vector<ExpressionId>& out) {
  std::vector<ExpressionId> stack{root};
  while (!stack.empty() && out.size() < 64U) {
    const ExpressionId cur = UnwrapAstParens(tree, stack.back());
    stack.pop_back();
    if (cur.value >= tree.expressions().size()) {
      continue;
    }
    if (const auto* bin = std::get_if<BinaryExpression>(&tree.expression(cur).payload);
        bin != nullptr && bin->op == BinaryOperator::And) {
      stack.push_back(bin->right);
      stack.push_back(bin->left);
    } else {
      out.push_back(cur);
    }
  }
}

[[nodiscard]] bool PartialIndexConjunctsImplyBound(const PartialIndexImplicationContext& ctx,
                                                   const CatalogTable& table,
                                                   const SyntaxTree& idx_tree,
                                                   std::span<const ExpressionId> idx_conjuncts,
                                                   BoundExpressionId q_id, std::size_t depth) {
  if (depth >= kMaxImplicationDepth) {
    return false;
  }
  q_id = UnwrapBoundTransparent(ctx, q_id);
  if (!IsValidBoundId(ctx, q_id)) {
    return false;
  }
  if (const auto* q_bin =
          std::get_if<BoundBinaryExpression>(&ctx.expressions[q_id.value()].payload);
      q_bin != nullptr && q_bin->operation == BoundBinaryOperation::LogicalAnd) {
    return PartialIndexConjunctsImplyBound(ctx, table, idx_tree, idx_conjuncts, q_bin->left,
                                           depth + 1U) &&
           PartialIndexConjunctsImplyBound(ctx, table, idx_tree, idx_conjuncts, q_bin->right,
                                           depth + 1U);
  }
  const auto q_null = ExtractBoundNullCheck(ctx, table, q_id);
  const auto q_cmp = !q_null.has_value() ? ExtractBoundColConstCmp(ctx, table, q_id) : std::nullopt;
  for (const ExpressionId idx_expr : idx_conjuncts) {
    if (AstEqualsBound(idx_tree, idx_expr, ctx, table, q_id)) {
      return true;
    }
    if (q_cmp.has_value()) {
      if (const auto idx_cmp = ExtractAstColConstCmp(idx_tree, idx_expr, table);
          idx_cmp.has_value() && idx_cmp->column == q_cmp->column &&
          NormalizeComparisonAffinity(idx_cmp->affinity) ==
              NormalizeComparisonAffinity(q_cmp->affinity) &&
          CatalogNamesEqual(idx_cmp->collation, q_cmp->collation) &&
          CompareImplies(idx_cmp->op, idx_cmp->value, q_cmp->op, q_cmp->value, idx_cmp->affinity,
                         idx_cmp->collation)) {
        return true;
      }
    }
    if (q_null.has_value()) {
      const bool implied =
          q_null->is_not_null
              ? AstTermImpliesColumnNotNull(idx_tree, idx_expr, table, q_null->column)
              : AstTermImpliesColumnNull(idx_tree, idx_expr, table, q_null->column);
      if (implied) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool PartialIndexImpliedByExpression(const PartialIndexImplicationContext& ctx,
                                     std::optional<BoundExpressionId> where,
                                     const CatalogIndex& index) {
  if (!index.partial_predicate.has_value()) {
    return true;
  }
  if (ctx.catalog == nullptr || ctx.table_id.value >= ctx.catalog->tables().size()) {
    return false;
  }
  const CatalogTable& table = ctx.catalog->table(ctx.table_id);
  const SyntaxTree& idx_tree = ctx.catalog->definition(index.partial_predicate->definition);
  std::vector<BoundExpressionId> terms;
  if (where.has_value()) {
    std::vector<BoundExpressionId> stack{*where};
    while (!stack.empty()) {
      const BoundExpressionId cur = UnwrapBoundTransparent(ctx, stack.back());
      stack.pop_back();
      if (!IsValidBoundId(ctx, cur)) {
        continue;
      }
      if (const auto* bin =
              std::get_if<BoundBinaryExpression>(&ctx.expressions[cur.value()].payload);
          bin != nullptr && bin->operation == BoundBinaryOperation::LogicalAnd) {
        stack.push_back(bin->right);
        stack.push_back(bin->left);
      } else {
        terms.push_back(cur);
      }
    }
  }
  return PartialIndexImplicationChecker{ctx, table, idx_tree, terms}.Check(
      index.partial_predicate->expression);
}

bool PartialIndexImpliedByTerms(const BoundQueryView& bound, const BoundSelectCore& core,
                                std::size_t position, std::span<const SourceJoinKind> joins,
                                std::span<const ReadPredicateTerm> terms,
                                const CatalogIndex& index) {
  if (!index.partial_predicate.has_value()) {
    return true;
  }
  if (position >= core.table_sources.size() || bound.catalog() == nullptr) {
    return false;
  }
  const BoundTableSource& source = core.table_sources[position];
  if (!source.table.has_value() || (*source.table).value >= bound.catalog()->tables().size()) {
    return false;
  }
  const CatalogTable& table = bound.catalog()->table(*source.table);
  const SyntaxTree& idx_tree = bound.catalog()->definition(index.partial_predicate->definition);

  std::vector<BoundExpressionId> eligible;
  eligible.reserve(terms.size());
  for (const ReadPredicateTerm& term : terms) {
    if (TermCanImplyPartialIndex(core, position, joins, term)) {
      eligible.push_back(term.predicate);
    }
  }
  const PartialIndexImplicationContext ctx{
      .expressions = bound.expressions(),
      .source_columns = bound.source_columns(),
      .collations = bound.collations(),
      .scalar_functions = bound.functions(),
      .catalog = bound.catalog(),
      .source_id = source.id,
      .table_id = *source.table,
  };
  return PartialIndexImplicationChecker{ctx, table, idx_tree, eligible}.Check(
      index.partial_predicate->expression);
}

void CollectTermsImpliedByPartialIndex(const BoundQueryView& bound, const BoundSelectCore& core,
                                       std::size_t position, std::span<const SourceJoinKind> joins,
                                       std::span<const ReadPredicateTerm> terms,
                                       const CatalogIndex& index, SmallBitset& selected_terms) {
  if (!index.partial_predicate.has_value() || position >= core.table_sources.size() ||
      position >= joins.size() || SourceJoinPreservesRight(joins[position]) ||
      bound.catalog() == nullptr) {
    return;
  }
  const BoundTableSource& source = core.table_sources[position];
  if (!source.table.has_value() || (*source.table).value >= bound.catalog()->tables().size()) {
    return;
  }
  const CatalogTable& table = bound.catalog()->table(*source.table);
  const SyntaxTree& idx_tree = bound.catalog()->definition(index.partial_predicate->definition);
  std::vector<ExpressionId> idx_conjuncts;
  CollectAstAndConjuncts(idx_tree, index.partial_predicate->expression, idx_conjuncts);
  if (idx_conjuncts.empty()) {
    return;
  }
  const PartialIndexImplicationContext ctx{
      .expressions = bound.expressions(),
      .source_columns = bound.source_columns(),
      .collations = bound.collations(),
      .scalar_functions = bound.functions(),
      .catalog = bound.catalog(),
      .source_id = source.id,
      .table_id = *source.table,
  };
  for (std::size_t ti = 0U; ti < terms.size() && ti < selected_terms.size(); ++ti) {
    if (selected_terms.Test(ti)) {
      continue;
    }
    const ReadPredicateTerm& term = terms[ti];
    if (term.equivalence || !TermCanImplyPartialIndex(core, position, joins, term)) {
      continue;
    }
    if (PartialIndexConjunctsImplyBound(ctx, table, idx_tree, idx_conjuncts, term.predicate, 0U)) {
      selected_terms.Set(ti);
    }
  }
}

bool BoundExpressionMatchesIndexExpression(const BoundQueryView& bound, BoundSourceId source_id,
                                           TableId table_id, const SchemaExpression& schema_expr,
                                           BoundExpressionId bound_id, bool strip_outer_collate) {
  if (bound.catalog() == nullptr || table_id.value >= bound.catalog()->tables().size()) {
    return false;
  }
  const CatalogTable& table = bound.catalog()->table(table_id);
  const SyntaxTree& idx_tree = bound.catalog()->definition(schema_expr.definition);
  const PartialIndexImplicationContext ctx{
      .expressions = bound.expressions(),
      .source_columns = bound.source_columns(),
      .collations = bound.collations(),
      .scalar_functions = bound.functions(),
      .catalog = bound.catalog(),
      .source_id = source_id,
      .table_id = table_id,
  };
  const ExpressionId stripped_ast = StripAstCollate(idx_tree, schema_expr.expression, nullptr);
  BoundExpressionId candidate = bound_id;
  if (strip_outer_collate) {
    for (std::size_t steps = 0; steps < kMaxImplicationDepth && IsValidBoundId(ctx, candidate);
         ++steps) {
      candidate = UnwrapBoundAliasOnly(ctx, candidate);
      if (!IsValidBoundId(ctx, candidate)) {
        break;
      }
      const auto* collate =
          std::get_if<BoundCollateExpression>(&ctx.expressions[candidate.value()].payload);
      if (collate == nullptr) {
        break;
      }
      candidate = collate->operand;
    }
  }
  return AstEqualsBound(idx_tree, stripped_ast, ctx, table, candidate, 0U);
}

TypeAffinity IndexTermAffinity(const CatalogSnapshot& catalog, const CatalogTable& table,
                               const CatalogIndexTerm& term) noexcept {
  if (const auto* col = std::get_if<ColumnId>(&term.target); col != nullptr) {
    return col->value < table.columns.size() ? table.columns[col->value].affinity
                                             : TypeAffinity::None;
  }
  if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
    return TypeAffinity::Integer;
  }
  const auto* expr_ref = std::get_if<SchemaExpression>(&term.target);
  if (expr_ref == nullptr) {
    return TypeAffinity::None;
  }
  const SyntaxTree& tree = catalog.definition(expr_ref->definition);
  ExpressionId id = expr_ref->expression;
  for (std::size_t steps = 0; steps < kMaxImplicationDepth; ++steps) {
    const auto& payload = tree.expression(id).payload;
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&payload); paren != nullptr) {
      id = paren->inner;
      continue;
    }
    if (const auto* coll = std::get_if<CollateExpression>(&payload); coll != nullptr) {
      id = coll->operand;
      continue;
    }
    break;
  }
  if (const auto* cast = std::get_if<CastExpression>(&tree.expression(id).payload);
      cast != nullptr) {
    return DetermineTypeAffinity(SpanText(tree, cast->type_name));
  }
  return TypeAffinity::None;
}

}  // namespace modern_sqlite::optimizer_detail
