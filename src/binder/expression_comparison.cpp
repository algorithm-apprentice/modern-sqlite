#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

bool IsQuotedToken(std::string_view token) noexcept {
  if (token.empty()) {
    return false;
  }
  return token.front() == '\'' || token.front() == '"' || token.front() == '`' ||
         token.front() == '[';
}

bool IsExactlyTokenKind(std::string_view token, TokenKind expected) noexcept {
  Lexer lexer{Utf8View{token}};
  const Token first = lexer.Next();
  const Token second = lexer.Next();
  return first.kind == expected && first.span.begin().value() == 0U &&
         first.span.length().value() == token.size() && second.kind == TokenKind::kEndOfInput;
}

bool IsBareDefaultNameToken(std::string_view token) noexcept {
  Lexer lexer{Utf8View{token}};
  const Token first = lexer.Next();
  const Token second = lexer.Next();
  return (first.kind == TokenKind::kIdentifier || first.kind == TokenKind::kIndexed ||
          first.kind == TokenKind::kJoinKeyword || IsKeyword(first.kind)) &&
         first.span.begin().value() == 0U && first.span.length().value() == token.size() &&
         second.kind == TokenKind::kEndOfInput;
}

bool NumericUnderscoresAreValid(std::string_view token) noexcept {
  const bool hexadecimal = IsHexadecimalLiteral(token);
  const auto is_digit = [hexadecimal](char value) noexcept {
    if (value >= '0' && value <= '9') {
      return true;
    }
    return hexadecimal && ((value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F'));
  };
  for (std::size_t index = 0; index < token.size(); ++index) {
    if (token[index] == '_' && (index == 0U || index + 1U == token.size() ||
                                !is_digit(token[index - 1U]) || !is_digit(token[index + 1U]))) {
      return false;
    }
  }
  return true;
}

bool LiteralTokenMatchesKind(LiteralKind kind, std::string_view token) noexcept {
  switch (kind) {
    case LiteralKind::kNull:
      return NamesEqual(token, "null");
    case LiteralKind::kInteger:
      return IsExactlyTokenKind(token, TokenKind::kInteger) ||
             (IsExactlyTokenKind(token, TokenKind::kQuotedNumber) &&
              NumericUnderscoresAreValid(token) &&
              (IsHexadecimalLiteral(token) ||
               token.find_first_of(".eE") == std::string_view::npos));
    case LiteralKind::kReal:
      return IsExactlyTokenKind(token, TokenKind::kFloat) ||
             (IsExactlyTokenKind(token, TokenKind::kQuotedNumber) && !IsHexadecimalLiteral(token) &&
              NumericUnderscoresAreValid(token) &&
              token.find_first_of(".eE") != std::string_view::npos);
    case LiteralKind::kString:
      return !token.empty() &&
             ((token.front() == '\'' && IsExactlyTokenKind(token, TokenKind::kString)) ||
              (token.front() == '"' && IsExactlyTokenKind(token, TokenKind::kIdentifier)));
    case LiteralKind::kBlob:
      return IsExactlyTokenKind(token, TokenKind::kBlob);
    case LiteralKind::kCurrentDate:
      return NamesEqual(token, "current_date");
    case LiteralKind::kCurrentTime:
      return NamesEqual(token, "current_time");
    case LiteralKind::kCurrentTimestamp:
      return NamesEqual(token, "current_timestamp");
    case LiteralKind::kTrue:
      return NamesEqual(token, "true");
    case LiteralKind::kFalse:
      return NamesEqual(token, "false");
  }
  return false;
}

SpecialScalarKind SelectSpecialScalar(std::string_view name) noexcept {
  if (NamesEqual(name, "coalesce") || NamesEqual(name, "ifnull")) {
    return SpecialScalarKind::Coalesce;
  }
  if (NamesEqual(name, "iif") || NamesEqual(name, "if")) {
    return SpecialScalarKind::Conditional;
  }
  if (NamesEqual(name, "likely") || NamesEqual(name, "unlikely") ||
      NamesEqual(name, "likelihood")) {
    return SpecialScalarKind::Likelihood;
  }
  return SpecialScalarKind::None;
}

bool SpecialScalarAcceptsArgumentCount(SpecialScalarKind kind, std::string_view name,
                                       std::size_t count) noexcept {
  switch (kind) {
    case SpecialScalarKind::Coalesce:
      return NamesEqual(name, "ifnull") ? count == 2U : count >= 2U;
    case SpecialScalarKind::Conditional:
      return count >= 2U;
    case SpecialScalarKind::Likelihood:
      return count == (NamesEqual(name, "likelihood") ? 2U : 1U);
    case SpecialScalarKind::None:
      return false;
  }
  return false;
}

std::optional<std::uint8_t> HexDigit(char byte) noexcept {
  if (byte >= '0' && byte <= '9') {
    return static_cast<std::uint8_t>(byte - '0');
  }
  if (byte >= 'a' && byte <= 'f') {
    return static_cast<std::uint8_t>(byte - 'a' + 10);
  }
  if (byte >= 'A' && byte <= 'F') {
    return static_cast<std::uint8_t>(byte - 'A' + 10);
  }
  return std::nullopt;
}

std::optional<std::int32_t> NonnegativeIntegerLiteralValue(std::string_view token) noexcept {
  if (token.empty() || !NumericUnderscoresAreValid(token)) {
    return std::nullopt;
  }
  std::uint32_t radix = 10;
  if (IsHexadecimalLiteral(token)) {
    token.remove_prefix(2);
    radix = 16;
  }
  constexpr auto maximum = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
  std::uint32_t value = 0;
  for (const char byte : token) {
    if (byte == '_') {
      continue;
    }
    const std::optional<std::uint8_t> digit = HexDigit(byte);
    if (!digit.has_value() || *digit >= radix || value > (maximum - *digit) / radix) {
      return std::nullopt;
    }
    value = value * radix + *digit;
  }
  return static_cast<std::int32_t>(value);
}

BoundTruthHint IntegerLiteralTruthHint(std::string_view token) noexcept {
  if (token.find('_') != std::string_view::npos) {
    return BoundTruthHint::kNone;
  }
  const std::optional<std::int32_t> value = NonnegativeIntegerLiteralValue(token);
  if (!value.has_value()) {
    return BoundTruthHint::kNone;
  }
  return *value == 0 ? BoundTruthHint::kAlwaysFalse : BoundTruthHint::kAlwaysTrue;
}

bool IsComparisonOperation(BinaryOperator operation) noexcept {
  switch (operation) {
    case BinaryOperator::kLess:
    case BinaryOperator::kLessOrEqual:
    case BinaryOperator::kGreater:
    case BinaryOperator::kGreaterOrEqual:
    case BinaryOperator::kEqual:
    case BinaryOperator::kNotEqual:
    case BinaryOperator::kIs:
    case BinaryOperator::kIsNot:
      return true;
    default:
      return false;
  }
}

std::string StripNumericUnderscores(std::string_view token) {
  std::string stripped;
  stripped.reserve(token.size());
  for (const char byte : NumericTokenCharacters(token)) {
    stripped.push_back(byte);
  }
  return stripped;
}

bool IsSignedMinimumMagnitude(std::string_view token) {
  if (IsHexadecimalLiteral(token)) {
    return false;
  }
  constexpr std::string_view magnitude = "9223372036854775808";
  std::size_t index = 0;
  for (const char byte : token) {
    if (byte == '_' || (index == 0U && byte == '0')) {
      continue;
    }
    if (index == magnitude.size() || byte != magnitude[index]) {
      return false;
    }
    ++index;
  }
  return index == magnitude.size();
}

BindExpected<SqlValue> ParseIntegerLiteral(std::string_view token, SourceSpan span, bool negative) {
  if (negative && IsSignedMinimumMagnitude(token)) {
    return SqlValue::Integer(std::numeric_limits<std::int64_t>::min());
  }
  const std::string stripped = StripNumericUnderscores(token);
  if (IsHexadecimalLiteral(stripped)) {
    const auto invalid_hexadecimal = [&] {
      std::string detail{"hex literal too big: "};
      if (negative) {
        detail.push_back('-');
      }
      detail.append(stripped);
      return std::unexpected(
          ValueBinderError(BindErrorCode::kInvalidLiteral, span, std::move(detail)));
    };
    std::string_view digits{stripped};
    digits.remove_prefix(2);
    while (!digits.empty() && digits.front() == '0') {
      digits.remove_prefix(1);
    }
    if (digits.size() > 16U) {
      return invalid_hexadecimal();
    }
    std::uint64_t value = 0;
    for (const char byte : digits) {
      const std::optional<std::uint8_t> digit = HexDigit(byte);
      if (!digit.has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::kInternalInvariant, span, "malformed hexadecimal literal"));
      }
      value = (value << 4U) | *digit;
    }
    if (negative && value == (std::uint64_t{1} << 63U)) {
      return invalid_hexadecimal();
    }
    const auto integer = static_cast<std::int64_t>(value);
    return SqlValue::Integer(negative ? -integer : integer);
  }

  std::uint64_t parsed = 0;
  const auto conversion =
      std::from_chars(stripped.data(), stripped.data() + stripped.size(), parsed, 10);
  if (conversion.ec == std::errc{} && conversion.ptr == stripped.data() + stripped.size() &&
      parsed <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    const auto integer = static_cast<std::int64_t>(parsed);
    return SqlValue::Integer(negative ? -integer : integer);
  }
  const double real = internal::ParseSqliteReal(stripped);
  return SqlValue::Real(negative ? -real : real);
}

BindExpected<ByteBuffer> ParseBlobLiteral(std::string_view token, SourceSpan span) {
  if (token.size() < 3U || (token.front() != 'x' && token.front() != 'X') || token[1] != '\'' ||
      token.back() != '\'' || ((token.size() - 3U) % 2U) != 0U) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "malformed blob literal"));
  }
  ByteBuffer bytes{ByteCount{(token.size() - 3U) / 2U}};
  const MutableByteView output = bytes.mutable_view();
  for (std::size_t input = 2U, index = 0; input + 1U < token.size(); input += 2U, ++index) {
    const std::optional<std::uint8_t> high = HexDigit(token[input]);
    const std::optional<std::uint8_t> low = HexDigit(token[input + 1U]);
    if (!high.has_value() || !low.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "malformed blob literal"));
    }
    const auto combined = static_cast<std::uint8_t>((static_cast<std::uint32_t>(*high) << 4U) |
                                                    static_cast<std::uint32_t>(*low));
    output[index] = static_cast<std::byte>(combined);
  }
  return bytes;
}

BindExpected<SqlValue> MaterializeLiteralValue(LiteralKind kind, std::string_view token,
                                               SourceSpan span, bool negative) {
  if (negative && kind != LiteralKind::kInteger && kind != LiteralKind::kReal) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "signed literal generation requires a numeric token"));
  }
  switch (kind) {
    case LiteralKind::kNull:
      return SqlValue{};
    case LiteralKind::kInteger:
      return ParseIntegerLiteral(token, span, negative);
    case LiteralKind::kReal: {
      const double real = internal::ParseSqliteReal(StripNumericUnderscores(token));
      return SqlValue::Real(negative ? -real : real);
    }
    case LiteralKind::kString: {
      auto value = internal::DequoteSqlToken(token);
      if (!value.has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::kInternalInvariant, span, "unterminated quoted token"));
      }
      return SqlValue::Text(std::move(*value));
    }
    case LiteralKind::kBlob: {
      auto value = ParseBlobLiteral(token, span);
      if (!value.has_value()) {
        return std::unexpected(std::move(value.error()));
      }
      return SqlValue::Blob(std::move(*value));
    }
    case LiteralKind::kTrue:
      return SqlValue::Integer(1);
    case LiteralKind::kFalse:
      return SqlValue::Integer(0);
    case LiteralKind::kCurrentDate:
    case LiteralKind::kCurrentTime:
    case LiteralKind::kCurrentTimestamp:
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                         "current-time literals are not supported"));
  }
  return std::unexpected(
      BinderError(BindErrorCode::kInternalInvariant, span, "unknown literal kind"));
}

TypeAffinity SelectComparisonAffinity(TypeAffinity left, TypeAffinity right) noexcept {
  const auto is_numeric = [](TypeAffinity affinity) noexcept {
    return affinity == TypeAffinity::kNumeric || affinity == TypeAffinity::kInteger ||
           affinity == TypeAffinity::kReal;
  };
  if (left != TypeAffinity::kNone && right != TypeAffinity::kNone) {
    return is_numeric(left) || is_numeric(right) ? TypeAffinity::kNumeric : TypeAffinity::kBlob;
  }
  return left != TypeAffinity::kNone ? left : right;
}

BoundUnaryOperation ToBoundUnary(UnaryOperator operation) noexcept {
  switch (operation) {
    case UnaryOperator::kPositive:
      return BoundUnaryOperation::kPositive;
    case UnaryOperator::kNegative:
      return BoundUnaryOperation::kNegative;
    case UnaryOperator::kBitwiseNot:
      return BoundUnaryOperation::kBitwiseNot;
    case UnaryOperator::kNot:
      return BoundUnaryOperation::kLogicalNot;
  }
  return BoundUnaryOperation::kPositive;
}

BoundBinaryOperation ToBoundBinary(BinaryOperator operation) noexcept {
  switch (operation) {
    case BinaryOperator::kAdd:
      return BoundBinaryOperation::kAdd;
    case BinaryOperator::kSubtract:
      return BoundBinaryOperation::kSubtract;
    case BinaryOperator::kMultiply:
      return BoundBinaryOperation::kMultiply;
    case BinaryOperator::kDivide:
      return BoundBinaryOperation::kDivide;
    case BinaryOperator::kRemainder:
      return BoundBinaryOperation::kRemainder;
    case BinaryOperator::kLeftShift:
      return BoundBinaryOperation::kShiftLeft;
    case BinaryOperator::kRightShift:
      return BoundBinaryOperation::kShiftRight;
    case BinaryOperator::kBitwiseAnd:
      return BoundBinaryOperation::kBitwiseAnd;
    case BinaryOperator::kBitwiseOr:
      return BoundBinaryOperation::kBitwiseOr;
    case BinaryOperator::kConcatenate:
      return BoundBinaryOperation::kConcatenate;
    case BinaryOperator::kAnd:
      return BoundBinaryOperation::kLogicalAnd;
    case BinaryOperator::kOr:
      return BoundBinaryOperation::kLogicalOr;
    default:
      return BoundBinaryOperation::kAdd;
  }
}

SqlComparison ToSqlComparison(BinaryOperator operation) noexcept {
  switch (operation) {
    case BinaryOperator::kLess:
      return SqlComparison::kLess;
    case BinaryOperator::kLessOrEqual:
      return SqlComparison::kLessEqual;
    case BinaryOperator::kGreater:
      return SqlComparison::kGreater;
    case BinaryOperator::kGreaterOrEqual:
      return SqlComparison::kGreaterEqual;
    case BinaryOperator::kEqual:
      return SqlComparison::kEqual;
    case BinaryOperator::kNotEqual:
      return SqlComparison::kNotEqual;
    case BinaryOperator::kIs:
      return SqlComparison::kIs;
    case BinaryOperator::kIsNot:
      return SqlComparison::kIsNot;
    default:
      return SqlComparison::kEqual;
  }
}

BoundAggregateExtremumKind ToBoundExtremum(AggregateExtremumKind extremum) noexcept {
  switch (extremum) {
    case AggregateExtremumKind::kNone:
      return BoundAggregateExtremumKind::kNone;
    case AggregateExtremumKind::kMinimum:
      return BoundAggregateExtremumKind::kMinimum;
    case AggregateExtremumKind::kMaximum:
      return BoundAggregateExtremumKind::kMaximum;
  }
  return BoundAggregateExtremumKind::kNone;
}

BindExpected<std::string> DequoteSourceToken(const SyntaxTree& tree, SourceSpan span) {
  auto dequoted = internal::DequoteSqlToken(SourceSpanText(tree, span));
  if (!dequoted.has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "unterminated quoted token"));
  }
  return std::move(*dequoted);
}

BindExpected<DecodedNameParts> DecodeQualifiedName(const SyntaxTree& tree,
                                                   const QualifiedName& name) {
  if (name.parts.size() > DecodedNameParts{}.parts.size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, name.span,
                                       "qualified name has too many parts"));
  }
  DecodedNameParts result;
  for (const SourceSpan part : name.parts) {
    const std::string_view token = SourceSpanText(tree, part);
    DecodedNamePart& output = result.parts[result.count];
    if (IsQuotedToken(token)) {
      auto dequoted = DequoteSourceToken(tree, part);
      if (!dequoted.has_value()) {
        return std::unexpected(std::move(dequoted.error()));
      }
      output.owned = std::move(*dequoted);
    } else {
      output.borrowed = token;
    }
    ++result.count;
  }
  return result;
}

const Expression& UnparenthesizedExpression(const SyntaxTree& tree, ExpressionId id) noexcept {
  while (true) {
    const Expression& expression = tree.expression(id);
    const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
    if (parenthesized == nullptr) {
      return expression;
    }
    id = parenthesized->inner;
  }
}

const BoundAggregateInvocation* FindAggregateInvocation(
    std::span<const PendingAggregateInvocation> pending,
    std::span<const BoundAggregateInvocation> finalized, BoundExpressionId expression,
    const BoundAggregateCallExpression& call) noexcept {
  for (const PendingAggregateInvocation& candidate : pending) {
    if (!candidate.finalized && candidate.expression == expression) {
      return &candidate.invocation;
    }
  }
  return call.invocation.value() < finalized.size() ? &finalized[call.invocation.value()] : nullptr;
}

BindExpected<bool> NativeExpressionComparison::AggregateInvocationsEquivalent(
    const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const {
  return CompareBoundExpressions(BoundEquivalenceFrame{
      .left_invocation = &left,
      .right_invocation = &right,
  });
}

BindExpected<bool> NativeExpressionComparison::NativeFunctionNamesEquivalent(
    const QualifiedName& left, const QualifiedName& right) const {
  BindExpected<DecodedNameParts> left_parts = DecodeQualifiedName(view_.syntax, left);
  BindExpected<DecodedNameParts> right_parts = DecodeQualifiedName(view_.syntax, right);
  if (!left_parts.has_value()) {
    return std::unexpected(std::move(left_parts.error()));
  }
  if (!right_parts.has_value()) {
    return std::unexpected(std::move(right_parts.error()));
  }
  if (left_parts->size() != right_parts->size()) {
    return false;
  }
  for (std::size_t index = 0; index < left_parts->size(); ++index) {
    if (!NamesEqual((*left_parts)[index], (*right_parts)[index])) {
      return false;
    }
  }
  return true;
}

const BoundAggregateInvocation* NativeExpressionComparison::AggregateInvocationForExpression(
    BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept {
  return FindAggregateInvocation(view_.pending_aggregates, view_.aggregate_invocations, expression,
                                 call);
}

BindExpected<std::optional<ExpressionId>> NativeExpressionComparison::ExpressionOrigin(
    BoundExpressionId id) const {
  if (view_.origins.size() != view_.expressions.size() || id.value() >= view_.origins.size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                       "bound expression origin arena is inconsistent"));
  }
  const auto origin = view_.origins[id.value()];
  if (origin.has_value() && origin->value >= view_.syntax.expressions().size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                       "bound expression syntax origin is out of range"));
  }
  return origin;
}

NativeExpressionComparison::NativeLiteralIdentity NativeExpressionComparison::NativeLiteralToken(
    LiteralKind kind, std::string_view token, SourceSpan span) {
  return NativeLiteralIdentity{
      .kind = kind,
      .integer =
          kind == LiteralKind::kInteger ? NonnegativeIntegerLiteralValue(token) : std::nullopt,
      .token = token,
      .span = span,
  };
}

BindExpected<std::optional<NativeExpressionComparison::NativeLiteralIdentity>>
NativeExpressionComparison::NativeLiteralIdentityOf(BoundExpressionId id) const {
  while (const auto* alias =
             std::get_if<BoundAliasReferenceExpression>(&view_.expressions[id.value()].payload)) {
    id = alias->target;
  }
  const BoundExpression& expression = view_.expressions[id.value()];
  if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
      token != nullptr) {
    return NativeLiteralToken(token->kind, token->token.bytes(), expression.span);
  }
  const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
  if (literal == nullptr) {
    return std::optional<NativeLiteralIdentity>{};
  }
  if (literal->value.type() == SqlValueType::kNull) {
    return NativeLiteralIdentity{};
  }
  if (literal->value.type() == SqlValueType::kText) {
    const auto text = literal->value.text_value();
    if (!text.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, expression.span,
                                         "native string identity has no text value"));
    }
    return NativeLiteralIdentity{
        .kind = LiteralKind::kString,
        .token = text->bytes(),
        .span = expression.span,
        .decoded_text = true,
    };
  }
  auto origin = ExpressionOrigin(id);
  if (!origin.has_value()) {
    return std::unexpected(std::move(origin.error()));
  }
  if (origin->has_value()) {
    const Expression& syntax = UnparenthesizedExpression(view_.syntax, **origin);
    if (const auto* source = std::get_if<LiteralExpression>(&syntax.payload); source != nullptr) {
      return NativeLiteralToken(source->kind, SourceSpanText(view_.syntax, source->token),
                                source->token);
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&syntax.payload);
        unary != nullptr && unary->op == UnaryOperator::kNegative) {
      const auto* source = internal::UnaryNumericLiteral(view_.syntax, unary->operand);
      if (source != nullptr && source->kind == LiteralKind::kInteger &&
          IsSignedMinimumMagnitude(SourceSpanText(view_.syntax, source->token))) {
        auto identity = NativeLiteralToken(
            source->kind, SourceSpanText(view_.syntax, source->token), source->token);
        identity.negative = true;
        return identity;
      }
    }
    if (literal->boolean_keyword) {
      if (const auto* name = std::get_if<IdentifierExpression>(&syntax.payload);
          name != nullptr && name->name.parts.size() == 1U) {
        return NativeLiteralToken(
            literal->value.integer_value() == 1 ? LiteralKind::kTrue : LiteralKind::kFalse,
            SourceSpanText(view_.syntax, name->name.parts.front()), syntax.span);
      }
    }
  }
  if (literal->boolean_keyword) {
    const bool value = literal->value.integer_value() == 1;
    return NativeLiteralIdentity{
        .kind = value ? LiteralKind::kTrue : LiteralKind::kFalse,
        .token = value ? "true" : "false",
        .span = expression.span,
    };
  }
  if (const auto value = literal->value.integer_value();
      value.has_value() && *value >= std::numeric_limits<std::int32_t>::min() &&
      *value <= std::numeric_limits<std::int32_t>::max()) {
    return NativeLiteralIdentity{
        .kind = LiteralKind::kInteger,
        .integer = static_cast<std::int32_t>(*value),
        .span = expression.span,
    };
  }
  return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, expression.span,
                                     "native literal identity has no retained origin"));
}

BindExpected<bool> NativeExpressionComparison::NativeLiteralsEquivalent(
    const NativeLiteralIdentity& left, const NativeLiteralIdentity& right) {
  if (left.kind != right.kind || left.negative != right.negative) {
    return false;
  }
  if (left.integer.has_value() || right.integer.has_value()) {
    return left.integer == right.integer;
  }
  switch (left.kind) {
    case LiteralKind::kNull:
      return true;
    case LiteralKind::kInteger:
    case LiteralKind::kReal:
      return std::ranges::equal(NumericTokenCharacters(left.token),
                                NumericTokenCharacters(right.token));
    case LiteralKind::kString: {
      std::optional<std::string> left_decoded;
      std::optional<std::string> right_decoded;
      auto left_text = left.token;
      auto right_text = right.token;
      if (!left.decoded_text) {
        auto decoded = internal::DequoteSqlToken(left.token);
        if (!decoded.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, left.span,
                                             "native string identity has an invalid token"));
        }
        left_decoded = std::move(*decoded);
        left_text = *left_decoded;
      }
      if (!right.decoded_text) {
        auto decoded = internal::DequoteSqlToken(right.token);
        if (!decoded.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, right.span,
                                             "native string identity has an invalid token"));
        }
        right_decoded = std::move(*decoded);
        right_text = *right_decoded;
      }
      return left_text == right_text;
    }
    case LiteralKind::kBlob:
    case LiteralKind::kTrue:
    case LiteralKind::kFalse:
      return left.token == right.token;
    case LiteralKind::kCurrentDate:
    case LiteralKind::kCurrentTime:
    case LiteralKind::kCurrentTimestamp:
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, left.span,
                                         "native literal identity contains a temporal function"));
  }
  std::terminate();
}

BindExpected<bool> NativeExpressionComparison::IsCaseExpressionOrigin(BoundExpressionId id) const {
  auto origin = ExpressionOrigin(id);
  if (!origin.has_value()) {
    return std::unexpected(std::move(origin.error()));
  }
  return origin->has_value() && std::holds_alternative<CaseExpression>(
                                    UnparenthesizedExpression(view_.syntax, **origin).payload);
}

BindExpected<const FunctionCallExpression*> NativeExpressionComparison::NativeFunctionSyntax(
    BoundExpressionId id) const {
  auto origin = ExpressionOrigin(id);
  if (!origin.has_value()) {
    return std::unexpected(std::move(origin.error()));
  }
  if (!origin->has_value()) {
    return nullptr;
  }
  return std::get_if<FunctionCallExpression>(
      &UnparenthesizedExpression(view_.syntax, **origin).payload);
}

BindExpected<bool> NativeExpressionComparison::NativeFunctionIdentityEquivalent(
    const std::array<BoundExpressionId, 2>& expressions, std::string_view synthesized) const {
  auto left_call = NativeFunctionSyntax(expressions[0]);
  auto right_call = NativeFunctionSyntax(expressions[1]);
  if (!left_call.has_value()) {
    return std::unexpected(std::move(left_call.error()));
  }
  if (!right_call.has_value()) {
    return std::unexpected(std::move(right_call.error()));
  }
  if (*left_call == nullptr || *right_call == nullptr) {
    if (synthesized.empty()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "native function identity has no retained origin"));
    }
    const auto* call = *left_call != nullptr ? *left_call : *right_call;
    if (call == nullptr) {
      return true;
    }
    auto parts = DecodeQualifiedName(view_.syntax, call->name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    return !call->distinct && parts->size() == 1U && NamesEqual(parts->front(), synthesized);
  }
  if ((*left_call)->distinct != (*right_call)->distinct) {
    return false;
  }
  return NativeFunctionNamesEquivalent((*left_call)->name, (*right_call)->name);
}

BindExpected<NativeExpressionComparison::BoundEquivalenceStep>
NativeExpressionComparison::CompleteEquivalence(BindExpected<bool> equivalent) {
  if (!equivalent.has_value()) {
    return std::unexpected(std::move(equivalent.error()));
  }
  return *equivalent;
}

BindExpected<bool> NativeExpressionComparison::NativeSignedLiteralEquivalent(
    const NativeLiteralIdentity& literal, const BoundExpression& expression) const {
  const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
  if (!literal.negative || unary == nullptr || unary->operation != BoundUnaryOperation::kNegative) {
    return false;
  }
  auto operand = NativeLiteralIdentityOf(unary->operand);
  if (!operand.has_value()) {
    return std::unexpected(std::move(operand.error()));
  }
  if (!operand->has_value()) {
    return false;
  }
  auto magnitude = literal;
  magnitude.negative = false;
  return NativeLiteralsEquivalent(magnitude, **operand);
}

BindExpected<bool> NativeExpressionComparison::NativeExpressionMatchesInteger(
    BoundExpressionId id, std::int32_t value) const {
  auto literal = NativeLiteralIdentityOf(id);
  if (!literal.has_value()) {
    return std::unexpected(std::move(literal.error()));
  }
  if (!literal->has_value()) {
    return false;
  }
  return NativeLiteralsEquivalent(
      **literal, NativeLiteralIdentity{.kind = LiteralKind::kInteger, .integer = value});
}

BindExpected<bool> NativeExpressionComparison::NativeExpressionsEquivalent(
    BoundExpressionId left_id, BoundExpressionId right_id, bool allow_root_collation) const {
  while (allow_root_collation) {
    const auto* left_alias =
        std::get_if<BoundAliasReferenceExpression>(&view_.expressions[left_id.value()].payload);
    const auto* right_alias =
        std::get_if<BoundAliasReferenceExpression>(&view_.expressions[right_id.value()].payload);
    if (left_alias != nullptr) {
      left_id = left_alias->target;
      continue;
    }
    if (right_alias != nullptr) {
      right_id = right_alias->target;
      continue;
    }
    const auto* left_collate =
        std::get_if<BoundCollateExpression>(&view_.expressions[left_id.value()].payload);
    const auto* right_collate =
        std::get_if<BoundCollateExpression>(&view_.expressions[right_id.value()].payload);
    if ((left_collate != nullptr) == (right_collate != nullptr)) {
      break;
    }
    if (left_collate != nullptr) {
      left_id = left_collate->operand;
    } else {
      right_id = right_collate->operand;
    }
  }
  return CompareBoundExpressions(BoundEquivalenceFrame{.left = left_id, .right = right_id});
}

BindExpected<bool> NativeExpressionComparison::CompareBoundExpressions(
    BoundEquivalenceFrame current) const {
  compiler_detail::ContinuationStack<BoundEquivalenceFrame> pending;
  while (true) {
    auto step = CompareBoundNode(current);
    if (!step.has_value()) {
      return std::unexpected(std::move(step.error()));
    }
    if (const auto* equivalent = std::get_if<bool>(&*step); equivalent != nullptr) {
      if (!*equivalent || pending.empty()) {
        return *equivalent;
      }
      current = pending.Pop();
    } else {
      const auto child = std::get<EquivalenceChild<BoundExpressionId>>(*step);
      if (child.pending_parent) {
        pending.Push(BoundEquivalenceFrame{current});
      }
      current = BoundEquivalenceFrame{.left = child.left, .right = child.right};
    }
  }
}

NativeExpressionComparison::BoundEquivalenceStep NativeExpressionComparison::CompareBoundArguments(
    BoundEquivalenceFrame& frame, std::span<const BoundExpressionId> left,
    std::span<const BoundExpressionId> right) const {
  if (left.size() != right.size()) {
    return false;
  }
  const std::size_t index = frame.next_child++;
  if (index >= left.size()) {
    return true;
  }
  return EquivalenceChild<BoundExpressionId>{
      .left = left[index], .right = right[index], .pending_parent = index + 1U < left.size()};
}

NativeExpressionComparison::BoundEquivalenceStep NativeExpressionComparison::CompareAggregateNode(
    BoundEquivalenceFrame& frame) const {
  assert(frame.left_invocation != nullptr && frame.right_invocation != nullptr);
  const BoundAggregateInvocation& left = *frame.left_invocation;
  const BoundAggregateInvocation& right = *frame.right_invocation;
  if (frame.next_child == 0U &&
      (left.function != right.function || left.collation != right.collation ||
       left.owner != right.owner || left.distinct != right.distinct ||
       left.arguments.size() != right.arguments.size() ||
       left.order_by.size() != right.order_by.size() ||
       left.filter.has_value() != right.filter.has_value())) {
    return false;
  }
  const std::size_t index = frame.next_child++;
  const std::size_t child_count =
      left.arguments.size() + left.order_by.size() + (left.filter.has_value() ? 1U : 0U);
  if (index >= child_count) {
    return true;
  }
  const bool pending_parent = index + 1U < child_count;
  if (index < left.arguments.size()) {
    return EquivalenceChild<BoundExpressionId>{.left = left.arguments[index],
                                               .right = right.arguments[index],
                                               .pending_parent = pending_parent};
  }
  const std::size_t attachment = index - left.arguments.size();
  if (attachment < left.order_by.size()) {
    const BoundOrderingTerm& left_term = left.order_by[attachment];
    const BoundOrderingTerm& right_term = right.order_by[attachment];
    if (left_term.collation != right_term.collation || left_term.order != right_term.order ||
        left_term.null_placement != right_term.null_placement) {
      return false;
    }
    return EquivalenceChild<BoundExpressionId>{.left = left_term.expression,
                                               .right = right_term.expression,
                                               .pending_parent = pending_parent};
  }
  assert(left.filter.has_value() && right.filter.has_value());
  return EquivalenceChild<BoundExpressionId>{.left = *left.filter, .right = *right.filter};
}

BindExpected<NativeExpressionComparison::BoundEquivalenceStep>
NativeExpressionComparison::CompareBoundNode(BoundEquivalenceFrame& frame) const {
  if (frame.left_invocation != nullptr) {
    return CompareAggregateNode(frame);
  }
  const BoundExpression& left = view_.expressions[frame.left.value()];
  const BoundExpression& right = view_.expressions[frame.right.value()];
  if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&left.payload);
      alias != nullptr) {
    return EquivalenceChild<BoundExpressionId>{.left = alias->target, .right = frame.right};
  }
  if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&right.payload);
      alias != nullptr) {
    return EquivalenceChild<BoundExpressionId>{.left = frame.left, .right = alias->target};
  }
  const std::optional<BoundSourceLeafIdentity> left_identity =
      BoundSourceLeafIdentityOf(left, view_.source_columns);
  const std::optional<BoundSourceLeafIdentity> right_identity =
      BoundSourceLeafIdentityOf(right, view_.source_columns);
  if (left_identity.has_value() || right_identity.has_value()) {
    return left_identity.has_value() && right_identity.has_value() &&
           *left_identity == *right_identity;
  }
  auto left_literal = NativeLiteralIdentityOf(frame.left);
  auto right_literal = NativeLiteralIdentityOf(frame.right);
  if (!left_literal.has_value()) {
    return std::unexpected(std::move(left_literal.error()));
  }
  if (!right_literal.has_value()) {
    return std::unexpected(std::move(right_literal.error()));
  }
  if (left_literal->has_value() && right_literal->has_value()) {
    return CompleteEquivalence(NativeLiteralsEquivalent(**left_literal, **right_literal));
  }
  if (left_literal->has_value()) {
    return CompleteEquivalence(NativeSignedLiteralEquivalent(**left_literal, right));
  }
  if (right_literal->has_value()) {
    return CompleteEquivalence(NativeSignedLiteralEquivalent(**right_literal, left));
  }
  if (left.payload.index() != right.payload.index()) {
    return false;
  }
  if (const auto* parameter = std::get_if<BoundParameterExpression>(&left.payload);
      parameter != nullptr) {
    return parameter->parameter == std::get<BoundParameterExpression>(right.payload).parameter &&
           SourceSpanText(view_.syntax, left.span) == SourceSpanText(view_.syntax, right.span);
  }
  if (const auto* current_time = std::get_if<BoundCurrentTimeExpression>(&left.payload);
      current_time != nullptr) {
    return current_time->kind == std::get<BoundCurrentTimeExpression>(right.payload).kind;
  }
  if (const auto* raise = std::get_if<BoundRaiseExpression>(&left.payload); raise != nullptr) {
    const auto& other = std::get<BoundRaiseExpression>(right.payload);
    if (raise->action != other.action || raise->message.has_value() != other.message.has_value()) {
      return false;
    }
    if (!raise->message.has_value()) {
      return true;
    }
    return EquivalenceChild<BoundExpressionId>{.left = *raise->message, .right = *other.message};
  }
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&left.payload); unary != nullptr) {
    const auto& other = std::get<BoundUnaryExpression>(right.payload);
    if (unary->operation != other.operation) {
      return false;
    }
    return EquivalenceChild<BoundExpressionId>{.left = unary->operand, .right = other.operand};
  }
  if (const auto* cast = std::get_if<BoundCastExpression>(&left.payload); cast != nullptr) {
    const auto& other = std::get<BoundCastExpression>(right.payload);
    if (cast->target != other.target) {
      return false;
    }
    return EquivalenceChild<BoundExpressionId>{.left = cast->operand, .right = other.operand};
  }
  if (const auto* aff = std::get_if<BoundAffinityExpression>(&left.payload); aff != nullptr) {
    const auto& other = std::get<BoundAffinityExpression>(right.payload);
    if (aff->affinity != other.affinity || aff->check_strict != other.check_strict ||
        aff->catalog_table != other.catalog_table || aff->catalog_column != other.catalog_column) {
      return false;
    }
    return EquivalenceChild<BoundExpressionId>{.left = aff->operand, .right = other.operand};
  }
  if (const auto* between = std::get_if<BoundBetweenExpression>(&left.payload);
      between != nullptr) {
    const auto& other = std::get<BoundBetweenExpression>(right.payload);
    if (between->negated != other.negated || between->low_collation != other.low_collation ||
        between->high_collation != other.high_collation) {
      return false;
    }
    if (frame.next_child == 0U) {
      ++frame.next_child;
      return EquivalenceChild<BoundExpressionId>{
          .left = between->operand, .right = other.operand, .pending_parent = true};
    }
    if (frame.next_child == 1U) {
      ++frame.next_child;
      return EquivalenceChild<BoundExpressionId>{
          .left = between->low, .right = other.low, .pending_parent = true};
    }
    return EquivalenceChild<BoundExpressionId>{.left = between->high, .right = other.high};
  }
  if (const auto* case_expr = std::get_if<BoundCaseExpression>(&left.payload);
      case_expr != nullptr) {
    const auto& other = std::get<BoundCaseExpression>(right.payload);
    if (case_expr->branches.size() != other.branches.size() ||
        case_expr->else_expression.has_value() != other.else_expression.has_value()) {
      return false;
    }
    const std::size_t total =
        1U + case_expr->branches.size() * 2U + (case_expr->else_expression.has_value() ? 1U : 0U);
    const std::size_t slot = frame.next_child++;
    const bool pending = frame.next_child < total;
    if (slot == 0U) {
      return EquivalenceChild<BoundExpressionId>{
          .left = case_expr->base, .right = other.base, .pending_parent = pending};
    }
    const std::size_t branch_slot = slot - 1U;
    const std::size_t branch_index = branch_slot / 2U;
    if (branch_index < case_expr->branches.size()) {
      const auto& lhs_b = case_expr->branches[branch_index];
      const auto& rhs_b = other.branches[branch_index];
      if (lhs_b.collation != rhs_b.collation) {
        return false;
      }
      return (branch_slot % 2U == 0U)
                 ? EquivalenceChild<BoundExpressionId>{.left = lhs_b.when,
                                                       .right = rhs_b.when,
                                                       .pending_parent = pending}
                 : EquivalenceChild<BoundExpressionId>{
                       .left = lhs_b.then, .right = rhs_b.then, .pending_parent = pending};
    }
    if (!case_expr->else_expression.has_value() || !other.else_expression.has_value()) {
      return true;
    }
    return EquivalenceChild<BoundExpressionId>{.left = *case_expr->else_expression,
                                               .right = *other.else_expression};
  }
  if (const auto* binary = std::get_if<BoundBinaryExpression>(&left.payload); binary != nullptr) {
    const auto& other = std::get<BoundBinaryExpression>(right.payload);
    if (binary->operation != other.operation) {
      return false;
    }
    if (frame.next_child++ == 0U) {
      return EquivalenceChild<BoundExpressionId>{
          .left = binary->left, .right = other.left, .pending_parent = true};
    }
    return EquivalenceChild<BoundExpressionId>{.left = binary->right, .right = other.right};
  }
  if (const auto* comparison = std::get_if<BoundComparisonExpression>(&left.payload);
      comparison != nullptr) {
    const auto& other = std::get<BoundComparisonExpression>(right.payload);
    if (comparison->comparison != other.comparison || comparison->collation != other.collation) {
      return false;
    }
    if (frame.next_child++ == 0U) {
      return EquivalenceChild<BoundExpressionId>{
          .left = comparison->left, .right = other.left, .pending_parent = true};
    }
    return EquivalenceChild<BoundExpressionId>{.left = comparison->right, .right = other.right};
  }
  if (const auto* truth = std::get_if<BoundTruthTestExpression>(&left.payload); truth != nullptr) {
    const auto& other = std::get<BoundTruthTestExpression>(right.payload);
    if (truth->expected != other.expected || truth->negated != other.negated) {
      return false;
    }
    return EquivalenceChild<BoundExpressionId>{.left = truth->operand, .right = other.operand};
  }
  if (const auto* call = std::get_if<BoundScalarCallExpression>(&left.payload); call != nullptr) {
    const auto& other = std::get<BoundScalarCallExpression>(right.payload);
    if (call->function != other.function || call->collation != other.collation) {
      return false;
    }
    if (frame.next_child == 0U) {
      auto left_call = NativeFunctionSyntax(frame.left);
      auto right_call = NativeFunctionSyntax(frame.right);
      if (!left_call.has_value()) {
        return std::unexpected(std::move(left_call.error()));
      }
      if (!right_call.has_value()) {
        return std::unexpected(std::move(right_call.error()));
      }
      if (*left_call != nullptr && *right_call != nullptr) {
        if ((*left_call)->distinct != (*right_call)->distinct) {
          return false;
        }
        auto identical = NativeFunctionNamesEquivalent((*left_call)->name, (*right_call)->name);
        if (!identical.has_value()) {
          return std::unexpected(std::move(identical.error()));
        }
        if (!*identical) {
          return false;
        }
      } else if (const auto* explicit_call = *left_call != nullptr ? *left_call : *right_call;
                 explicit_call != nullptr && explicit_call->distinct) {
        return false;
      }
    }
    return CompareBoundArguments(frame, call->arguments, other.arguments);
  }
  if (const auto* call = std::get_if<BoundAggregateCallExpression>(&left.payload);
      call != nullptr) {
    const auto& other = std::get<BoundAggregateCallExpression>(right.payload);
    frame.left_invocation = AggregateInvocationForExpression(frame.left, *call);
    frame.right_invocation = AggregateInvocationForExpression(frame.right, other);
    if (frame.left_invocation == nullptr || frame.right_invocation == nullptr) {
      return false;
    }
    return CompareAggregateNode(frame);
  }
  if (const auto* call = std::get_if<BoundWindowCallExpression>(&left.payload); call != nullptr) {
    const auto& other = std::get<BoundWindowCallExpression>(right.payload);
    return call->owner == other.owner && call->invocation == other.invocation;
  }
  if (const auto* coalesce = std::get_if<BoundCoalesceExpression>(&left.payload);
      coalesce != nullptr) {
    if (frame.next_child == 0U) {
      auto identical = NativeFunctionIdentityEquivalent({frame.left, frame.right}, "coalesce");
      if (!identical.has_value()) {
        return std::unexpected(std::move(identical.error()));
      }
      if (!*identical) {
        return false;
      }
    }
    return CompareBoundArguments(frame, coalesce->arguments,
                                 std::get<BoundCoalesceExpression>(right.payload).arguments);
  }
  if (const auto* conditional = std::get_if<BoundConditionalExpression>(&left.payload);
      conditional != nullptr) {
    if (frame.next_child == 0U) {
      auto left_case = IsCaseExpressionOrigin(frame.left);
      auto right_case = IsCaseExpressionOrigin(frame.right);
      if (!left_case.has_value()) {
        return std::unexpected(std::move(left_case.error()));
      }
      if (!right_case.has_value()) {
        return std::unexpected(std::move(right_case.error()));
      }
      if (*left_case != *right_case) {
        return false;
      }
      if (!*left_case) {
        auto identical = NativeFunctionIdentityEquivalent({frame.left, frame.right});
        if (!identical.has_value()) {
          return std::unexpected(std::move(identical.error()));
        }
        if (!*identical) {
          return false;
        }
      }
    }
    return CompareBoundArguments(frame, conditional->arguments,
                                 std::get<BoundConditionalExpression>(right.payload).arguments);
  }
  if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&left.payload);
      likelihood != nullptr) {
    const auto& other = std::get<BoundLikelihoodExpression>(right.payload);
    if (likelihood->probability != other.probability) {
      return false;
    }
    auto identical = NativeFunctionIdentityEquivalent({frame.left, frame.right});
    if (!identical.has_value()) {
      return std::unexpected(std::move(identical.error()));
    }
    if (!*identical) {
      return false;
    }
    auto left_call = NativeFunctionSyntax(frame.left);
    auto right_call = NativeFunctionSyntax(frame.right);
    if (!left_call.has_value() || !right_call.has_value() || *left_call == nullptr ||
        *right_call == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, left.span,
                                         "likelihood identity has no function syntax"));
    }
    if ((*left_call)->arguments.size() == 2U && (*right_call)->arguments.size() == 2U) {
      const auto* left_probability = std::get_if<LiteralExpression>(
          &UnparenthesizedExpression(view_.syntax, (*left_call)->arguments[1]).payload);
      const auto* right_probability = std::get_if<LiteralExpression>(
          &UnparenthesizedExpression(view_.syntax, (*right_call)->arguments[1]).payload);
      if (left_probability == nullptr || right_probability == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, left.span,
                                           "likelihood identity has no probability literal"));
      }
      if (!std::ranges::equal(
              NumericTokenCharacters(SourceSpanText(view_.syntax, left_probability->token)),
              NumericTokenCharacters(SourceSpanText(view_.syntax, right_probability->token)))) {
        return false;
      }
    }
    return EquivalenceChild<BoundExpressionId>{.left = likelihood->operand, .right = other.operand};
  }
  if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&left.payload);
      subquery != nullptr) {
    return false;
  }
  if (const auto* membership = std::get_if<BoundInExpression>(&left.payload);
      membership != nullptr) {
    const auto& other = std::get<BoundInExpression>(right.payload);
    if (membership->query.has_value() || other.query.has_value()) {
      return false;
    }
    if (membership->negated != other.negated || membership->affinity != other.affinity ||
        membership->collation != other.collation ||
        membership->rhs_is_constant != other.rhs_is_constant) {
      return false;
    }
    const std::size_t index = frame.next_child++;
    if (index == 0U) {
      return EquivalenceChild<BoundExpressionId>{
          .left = membership->operand, .right = other.operand, .pending_parent = true};
    }
    if (membership->values.size() != other.values.size()) {
      return false;
    }
    if (index - 1U >= membership->values.size()) {
      return true;
    }
    return EquivalenceChild<BoundExpressionId>{.left = membership->values[index - 1U],
                                               .right = other.values[index - 1U],
                                               .pending_parent = index < membership->values.size()};
  }
  const auto& collate = std::get<BoundCollateExpression>(left.payload);
  const auto& other = std::get<BoundCollateExpression>(right.payload);
  if (collate.collation != other.collation) {
    return false;
  }
  return EquivalenceChild<BoundExpressionId>{.left = collate.operand, .right = other.operand};
}

}  // namespace modern_sqlite::binder_detail
