#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <forward_list>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "../catalog/default_expression.hpp"
#include "../runtime/sql_value_access.hpp"
#include "../runtime/sqlite_float.hpp"
#include "../syntax/literal_expression.hpp"
#include "../syntax/token_text.hpp"
#include "constant_expression.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace binder_detail {

inline constexpr std::size_t kNoValuesTypeInfoWork = std::numeric_limits<std::size_t>::max();

struct ValuesTypeInfoRange {
  std::size_t first = kNoValuesTypeInfoWork;
  std::size_t last = kNoValuesTypeInfoWork;
};

enum class ValuesTypeInfoClause : std::uint8_t {
  Result,
  Where,
  On,
  Group,
  Having,
  Order,
  Limit,
  Count,
};

struct ValuesTypeInfoWork {
  std::size_t construction = 0;
  std::size_t chunk = 0;
  std::size_t next = kNoValuesTypeInfoWork;
};

struct ValuesTypeInfoScope {
  std::array<ValuesTypeInfoRange, static_cast<std::size_t>(ValuesTypeInfoClause::Count)> clauses{};
  ValuesTypeInfoRange completed_cores{};
  ValuesTypeInfoClause clause = ValuesTypeInfoClause::Result;
};

struct ResultDefinition {
  std::optional<ExpressionId> syntax{};
  std::vector<ExpressionId> additional_syntax{};
  bool has_subqueries = false;
  bool value_checked = false;
  bool has_native_name = false;
  ValuesTypeInfoRange values_type_info{};
};

}  // namespace binder_detail

namespace {

using binder_detail::ResultDefinition;

template <typename T>
using BindExpected = std::expected<T, BindError>;

struct ExpressionProperties {
  TypeAffinity affinity = TypeAffinity::kNone;
  bool has_subquery_flag : 1 = false;
  bool has_function_flag : 1 = false;
  std::optional<BoundOnOrigin> on_origin{};
  std::optional<BoundCollationId> collation;
  bool explicit_collation = false;
  BoundTruthHint truth_hint = BoundTruthHint::kNone;
  bool contains_aggregate = false;
  bool references_aggregate = false;
};

enum class ExpressionFlagSource : std::uint8_t {
  Syntax,
  ExplicitProperties,
};

struct ConstructionProperties {
  bool has_subquery_flag = false;
  bool has_function_flag = false;
  std::optional<BoundOnOrigin> on_origin{};
};

struct ParameterOccurrence {
  ExpressionId expression;
  SourceSpan span;
};

enum class AggregatePermission : std::uint8_t {
  kProhibited,
  kAllowed,
  kGrouping,
  kOuterOnly,
  kDiscardedLocalOrder,
};

enum class BindingPurpose : std::uint8_t {
  Executable,
  ComparisonNames,
  OrdinaryNames,
};

struct BindScope {
  bool source_columns = true;
  bool result_aliases = false;
  bool outer_names = true;
  AggregatePermission aggregates = AggregatePermission::kProhibited;
  bool requires_value = true;
  bool requires_scalar_width = true;
  std::optional<BoundOnOrigin> on_origin{};
  BindingPurpose purpose = BindingPurpose::Executable;
};

struct ComparisonNameState {
  bool failed = false;
  bool encountered_query = false;
  bool encountered_exists = false;
  bool encountered_aggregate = false;
};

struct OrdinaryNameState {
  std::optional<BindError> error;
  bool aborted = false;
};

struct RestoreOrdinaryNames {
  OrdinaryNameState*& current;
  OrdinaryNameState* previous;
  ~RestoreOrdinaryNames() { current = previous; }
};

struct AliasAggregatePermissions {
  AggregatePermission definition = AggregatePermission::kProhibited;
  AggregatePermission consumer = AggregatePermission::kProhibited;
};

struct CteRef {
  std::size_t scope_id = 0;
  std::size_t entry_index = 0;

  constexpr bool operator==(const CteRef&) const noexcept = default;
};

struct ActiveCteEntry {
  std::string name;
  std::vector<std::string> explicit_columns;
  SelectQueryId query;
  SourceSpan span;
  std::size_t scope_id = 0;
  std::size_t recursive_ref_count = 0;
};

struct ActiveCteScope {
  std::optional<std::size_t> parent{};
  std::vector<ActiveCteEntry> entries{};
};

struct RecursiveWorkingTableState {
  CteRef cte{};
  std::vector<std::string> column_names{};
  std::vector<TypeAffinity> column_affinities{};
  std::vector<std::optional<std::string>> column_declared_types{};
  std::vector<std::string> column_collations{};
  bool direct_from_allowed = false;
  std::size_t bound_reference_count = 0;
};

struct TableSourceDefinition {
  BoundSourceKind kind;
  std::optional<TableId> table;
  std::optional<SelectQueryId> subquery{};
  std::optional<CteRef> cte{};
  std::string_view name;
  std::optional<std::string> alias;
  std::vector<std::string> subquery_columns{};
};

struct SourceState {
  BoundSourceId id{0};
  std::string name;
  std::optional<std::string> alias;
  std::optional<TableId> table;
  bool schema_table = false;
  bool subquery = false;
  std::size_t source_column_begin = 0;
  std::size_t source_column_count = 0;
};

struct SourceBindingScope {
  std::vector<SourceState> states;
  std::vector<BoundTableSource> table_sources;
  std::size_t column_begin = 0;
  std::size_t column_count = 0;
  std::size_t condition_height = 0;
};

struct SourceQualification {
  std::optional<std::string_view> schema{};
  std::string_view name;
  bool subquery_only = false;
};

enum class AggregateOccurrencePhase : std::uint8_t {
  kResult,
  kOrderBy,
  kHaving,
};

struct NameScopeView {
  BoundQueryId query{0};
  std::span<const SourceState> sources;
  std::span<const BoundTableSource> table_sources;
  std::span<const BoundResultColumn> result_columns;
  std::span<ResultDefinition> result_definitions;
  const NameScopeView* outer = nullptr;
  BindScope scope{};
  std::size_t aggregate_core = 0;
  AggregateOccurrencePhase aggregate_phase = AggregateOccurrencePhase::kResult;
  AggregatePermission aggregate_permission = AggregatePermission::kProhibited;
  bool aggregate_was_established = false;
};

struct CoreBindingMetadata {
  std::vector<SourceState> source_states{};
  std::size_t source_column_begin = 0;
  std::size_t source_column_count = 0;
  std::vector<ResultDefinition> result_definitions{};
};

struct CompoundOrderMatch {
  std::optional<std::size_t> result_column{};
  std::optional<std::string> requested_name{};
  bool classified = false;
};

struct AggregateLeafAnalysisView {
  std::span<const BoundTableSource> table_sources;
  std::span<const BoundResultColumn> result_columns;
  std::optional<BoundExpressionId> where;
  std::span<const BoundOrderingTerm> order_by;
  bool order_by_uses_result_columns = false;
};

struct PendingAggregateInvocation {
  ExpressionId syntax;
  BoundExpressionId expression;
  BoundAggregateInvocation invocation;
  BoundQueryId owner_query{0};
  std::size_t owner_core = 0;
  BoundQueryId site_query{0};
  AggregateOccurrencePhase phase = AggregateOccurrencePhase::kResult;
  bool finalized = false;
};

struct DeferredAggregateReplay {
  ExpressionId syntax;
  NameScopeView definition_scope;
  BindScope scope;
  BoundQueryId owner_query{0};
  std::size_t owner_core = 0;
  AggregateOccurrencePhase owner_phase = AggregateOccurrencePhase::kResult;
  AggregatePermission owner_permission = AggregatePermission::kProhibited;
  bool owner_was_established = false;
  BoundQueryId consumer_query{0};
};

struct DiscardedOrderBinding {
  BoundQueryId query{0};
  std::size_t query_prefix = 0;
  bool rolls_back = false;
};

struct QueryBindingScope {
  BoundQueryId query{0};
  std::size_t core = 0;
  NameScopeView names;
  SourceBindingScope source_scope;
  std::vector<BoundResultColumn> result_columns;
  std::vector<ResultDefinition> result_definitions;
  std::optional<BoundExpressionId> where;
  AggregateOccurrencePhase aggregate_phase = AggregateOccurrencePhase::kResult;
  bool is_aggregate = false;
  std::vector<BoundGroupingTerm> group_by;
  std::optional<BoundExpressionId> having;
  const NameScopeView* outer = nullptr;
  bool binding_only = false;
  bool has_subquery_flag = false;
  bool has_function_flag = false;
  std::optional<BoundOnOrigin> on_origin{};
};

struct BindingArenaCheckpoint {
  std::size_t expressions;
  std::size_t pending_aggregates;
  std::size_t deferred_aggregates;
  std::size_t collations;
  std::size_t functions;
  std::size_t aggregate_functions;
  std::size_t queries;
  std::size_t cores;
  std::size_t source_columns;
  std::size_t aggregate_invocations;
  std::size_t registered_collations;
  std::uint32_t next_source;
  std::size_t captures;
};

struct DecodedNamePart {
  std::string_view borrowed;
  std::optional<std::string> owned;

  [[nodiscard]] std::string_view value() const noexcept {
    return owned.has_value() ? std::string_view{*owned} : borrowed;
  }
};

struct DecodedNameParts {
  std::array<DecodedNamePart, 3> parts;
  std::size_t count = 0;

  [[nodiscard]] bool empty() const noexcept { return count == 0; }
  [[nodiscard]] std::size_t size() const noexcept { return count; }
  [[nodiscard]] std::string_view operator[](std::size_t index) const noexcept {
    return parts[index].value();
  }
  [[nodiscard]] std::string_view front() const noexcept { return parts[0].value(); }
  [[nodiscard]] std::string_view back() const noexcept { return parts[count - 1U].value(); }
};

struct SchemaColumnDefinition {
  std::string_view name;
  std::string_view declared_type;
  TypeAffinity affinity;
};

struct PreparedColumnPosition {
  std::size_t source;
  std::size_t column;
};

struct PreparedUsingColumn {
  PreparedColumnPosition left;
  std::size_t right;
  SourceSpan span;
  std::vector<PreparedColumnPosition> additional_left{};
};

struct PreparedTableSource {
  TableSourceDefinition definition;
  std::size_t source_column_count;
  std::vector<PreparedUsingColumn> using_columns{};
};

struct PreparedWildcard {
  std::size_t result;
  std::optional<DecodedNameParts> qualifier{};
};

struct PreparedSelectCore {
  std::vector<PreparedTableSource> sources{};
  std::vector<PreparedWildcard> wildcards{};
  std::size_t column_count = 0;
  std::size_t condition_height = 0;
};

struct PreparedQuerySources {
  PreparedSelectCore first;
  std::vector<PreparedSelectCore> compounds{};
  bool expanded = false;

  [[nodiscard]] PreparedSelectCore& core(std::size_t index) noexcept {
    return index == 0U ? first : compounds[index - 1U];
  }
};

constexpr std::array<SchemaColumnDefinition, 5> kSchemaColumns = {{
    {.name = "type", .declared_type = "TEXT", .affinity = TypeAffinity::kText},
    {.name = "name", .declared_type = "TEXT", .affinity = TypeAffinity::kText},
    {.name = "tbl_name", .declared_type = "TEXT", .affinity = TypeAffinity::kText},
    {.name = "rootpage", .declared_type = "INT", .affinity = TypeAffinity::kInteger},
    {.name = "sql", .declared_type = "TEXT", .affinity = TypeAffinity::kText},
}};

[[nodiscard]] BindError BinderError(BindErrorCode code, SourceSpan span, std::string detail) {
  return BindError{.code = code, .span = span, .detail = std::move(detail)};
}

[[nodiscard]] BindError ValueBinderError(BindErrorCode code, SourceSpan span, std::string detail) {
  BindError error = BinderError(code, span, std::move(detail));
  error.value_requirement = true;
  return error;
}

[[nodiscard]] bool NamesEqual(std::string_view left, std::string_view right) noexcept {
  return CatalogNamesEqual(left, right);
}

[[nodiscard]] bool IsRowIdName(std::string_view name) noexcept {
  return NamesEqual(name, "rowid") || NamesEqual(name, "_rowid_") || NamesEqual(name, "oid");
}

[[nodiscard]] bool IsSchemaTableName(std::string_view name) noexcept {
  return NamesEqual(name, "sqlite_schema") || NamesEqual(name, "sqlite_master");
}

[[nodiscard]] bool IsQuotedToken(std::string_view token) noexcept {
  if (token.empty()) {
    return false;
  }
  return token.front() == '\'' || token.front() == '"' || token.front() == '`' ||
         token.front() == '[';
}

[[nodiscard]] bool IsExactlyTokenKind(std::string_view token, TokenKind expected) noexcept {
  Lexer lexer{Utf8View{token}};
  const Token first = lexer.Next();
  const Token second = lexer.Next();
  return first.kind == expected && first.span.begin().value() == 0U &&
         first.span.length().value() == token.size() && second.kind == TokenKind::kEndOfInput;
}

[[nodiscard]] bool IsBareDefaultNameToken(std::string_view token) noexcept {
  Lexer lexer{Utf8View{token}};
  const Token first = lexer.Next();
  const Token second = lexer.Next();
  return (first.kind == TokenKind::kIdentifier || first.kind == TokenKind::kIndexed ||
          first.kind == TokenKind::kJoinKeyword || IsKeyword(first.kind)) &&
         first.span.begin().value() == 0U && first.span.length().value() == token.size() &&
         second.kind == TokenKind::kEndOfInput;
}

[[nodiscard]] bool IsHexadecimalLiteral(std::string_view token) noexcept {
  return token.size() > 2U && token[0] == '0' && (token[1] == 'x' || token[1] == 'X');
}

[[nodiscard]] bool NumericUnderscoresAreValid(std::string_view token) noexcept {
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

[[nodiscard]] bool LiteralTokenMatchesKind(LiteralKind kind, std::string_view token) noexcept {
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

enum class SpecialScalarKind : std::uint8_t {
  None,
  Coalesce,
  Conditional,
  Likelihood,
};

[[nodiscard]] bool IsValueLiteralKind(LiteralKind kind) noexcept {
  return kind == LiteralKind::kInteger || kind == LiteralKind::kReal ||
         kind == LiteralKind::kString || kind == LiteralKind::kBlob;
}

[[nodiscard]] SpecialScalarKind SelectSpecialScalar(std::string_view name) noexcept {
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

[[nodiscard]] bool SpecialScalarAcceptsArgumentCount(SpecialScalarKind kind, std::string_view name,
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

enum class InSyntaxForm : std::uint8_t {
  List,
  EmptyDiscarded,
  EmptyPreserved,
  SingletonEquality,
};

enum class ParserConstant : std::uint8_t {
  None,
  FalseInteger,
  TrueInteger,
  FalseBoolean,
  TrueBoolean,
};

enum class ParserConstantMode : std::uint8_t {
  Normal,
  NoIs,
};

enum class ExpressionPreparationPhase : std::uint8_t {
  Ordinary,
  IncomingValues,
};

struct SyntaxNormalization {
  std::uint16_t construction_height = 0;
  InSyntaxForm membership = InSyntaxForm::List;
  ParserConstant constant = ParserConstant::None;
  bool unary_positive = false;
  bool has_local_function = false;
  bool has_subquery = false;
  std::optional<SourceSpan> explicit_collation{};
  std::optional<BoundExpressionId> construction_binding{};
};

struct ParameterAssignmentState {
  std::optional<std::unordered_map<std::string, std::size_t>> named_slots;
  std::size_t maximum_slot = 0;
};

struct NativeValuesConstruction {
  const ValuesCore* syntax = nullptr;
  std::size_t current_row = 0;
  std::optional<BoundValuesProducerId> producer{};
  std::vector<BoundValuesChunk> chunks{};
  bool in_cte_body = false;
};

struct NativeConstructionEvent {
  std::size_t source_end = 0;
  std::optional<ExpressionId> expression{};
  std::size_t values = 0;
  std::size_t row = 0;
};

static_assert(kMaximumExpressionConstructionDepth <= std::numeric_limits<std::uint16_t>::max());

[[nodiscard]] std::optional<std::uint8_t> HexDigit(char byte) noexcept {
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

[[nodiscard]] std::optional<std::int32_t> NonnegativeIntegerLiteralValue(
    std::string_view token) noexcept {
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

[[nodiscard]] BoundTruthHint IntegerLiteralTruthHint(std::string_view token) noexcept {
  if (token.find('_') != std::string_view::npos) {
    return BoundTruthHint::kNone;
  }
  const std::optional<std::int32_t> value = NonnegativeIntegerLiteralValue(token);
  if (!value.has_value()) {
    return BoundTruthHint::kNone;
  }
  return *value == 0 ? BoundTruthHint::kAlwaysFalse : BoundTruthHint::kAlwaysTrue;
}

[[nodiscard]] bool IsComparisonOperation(BinaryOperator operation) noexcept {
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

[[nodiscard]] auto NumericTokenCharacters(std::string_view token) noexcept {
  return token | std::views::filter([](char byte) { return byte != '_'; });
}

[[nodiscard]] std::string StripNumericUnderscores(std::string_view token) {
  std::string stripped;
  stripped.reserve(token.size());
  for (const char byte : NumericTokenCharacters(token)) {
    stripped.push_back(byte);
  }
  return stripped;
}

[[nodiscard]] bool IsSignedMinimumMagnitude(std::string_view token) {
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

[[nodiscard]] BindExpected<SqlValue> ParseIntegerLiteral(std::string_view token, SourceSpan span,
                                                         bool negative) {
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

[[nodiscard]] BindExpected<ByteBuffer> ParseBlobLiteral(std::string_view token, SourceSpan span) {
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

[[nodiscard]] BindExpected<SqlValue> MaterializeLiteralValue(LiteralKind kind,
                                                             std::string_view token,
                                                             SourceSpan span,
                                                             bool negative = false) {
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

[[nodiscard]] TypeAffinity SelectComparisonAffinity(TypeAffinity left,
                                                    TypeAffinity right) noexcept {
  const auto is_numeric = [](TypeAffinity affinity) noexcept {
    return affinity == TypeAffinity::kNumeric || affinity == TypeAffinity::kInteger ||
           affinity == TypeAffinity::kReal;
  };
  if (left != TypeAffinity::kNone && right != TypeAffinity::kNone) {
    return is_numeric(left) || is_numeric(right) ? TypeAffinity::kNumeric : TypeAffinity::kBlob;
  }
  return left != TypeAffinity::kNone ? left : right;
}

[[nodiscard]] BoundUnaryOperation ToBoundUnary(UnaryOperator operation) noexcept {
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

[[nodiscard]] BoundBinaryOperation ToBoundBinary(BinaryOperator operation) noexcept {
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

[[nodiscard]] SqlComparison ToSqlComparison(BinaryOperator operation) noexcept {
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

[[nodiscard]] BoundAggregateExtremumKind ToBoundExtremum(AggregateExtremumKind extremum) noexcept {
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

[[nodiscard]] std::string_view SourceSpanText(const SyntaxTree& tree, SourceSpan span) noexcept {
  const auto sliced = Slice(tree.source(), span);
  return sliced.has_value() ? sliced->bytes() : std::string_view{};
}

[[nodiscard]] BindExpected<std::string> DequoteSourceToken(const SyntaxTree& tree,
                                                           SourceSpan span) {
  auto dequoted = internal::DequoteSqlToken(SourceSpanText(tree, span));
  if (!dequoted.has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "unterminated quoted token"));
  }
  return std::move(*dequoted);
}

[[nodiscard]] BindExpected<DecodedNameParts> DecodeQualifiedName(const SyntaxTree& tree,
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

[[nodiscard]] const Expression& UnparenthesizedExpression(const SyntaxTree& tree,
                                                          ExpressionId id) noexcept {
  while (true) {
    const Expression& expression = tree.expression(id);
    const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
    if (parenthesized == nullptr) {
      return expression;
    }
    id = parenthesized->inner;
  }
}

[[nodiscard]] const BoundAggregateInvocation* FindAggregateInvocation(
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

struct NativeExpressionComparisonView {
  const SyntaxTree& syntax;
  std::span<const BoundExpression> expressions;
  std::span<const std::optional<ExpressionId>> origins;
  std::span<const BoundSourceColumn> source_columns;
  std::span<const BoundAggregateInvocation> aggregate_invocations;
  std::span<const PendingAggregateInvocation> pending_aggregates;
};

class NativeExpressionComparison final {
 public:
  explicit NativeExpressionComparison(NativeExpressionComparisonView view) noexcept : view_(view) {}

  [[nodiscard]] BindExpected<bool> AggregateInvocationsEquivalent(
      const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const {
    return CompareBoundExpressions(BoundEquivalenceFrame{
        .left_invocation = &left,
        .right_invocation = &right,
    });
  }

 private:
  [[nodiscard]] BindExpected<bool> NativeFunctionNamesEquivalent(const QualifiedName& left,
                                                                 const QualifiedName& right) const {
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

  [[nodiscard]] const BoundAggregateInvocation* AggregateInvocationForExpression(
      BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept {
    return FindAggregateInvocation(view_.pending_aggregates, view_.aggregate_invocations,
                                   expression, call);
  }

  template <typename Id>
  struct EquivalenceChild {
    Id left;
    Id right;
    bool pending_parent = false;
  };

  struct NativeLiteralIdentity {
    LiteralKind kind = LiteralKind::kNull;
    std::optional<std::int32_t> integer{};
    std::string_view token{};
    SourceSpan span{};
    bool decoded_text = false;
    bool negative = false;
  };

  [[nodiscard]] BindExpected<std::optional<ExpressionId>> ExpressionOrigin(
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

  [[nodiscard]] static NativeLiteralIdentity NativeLiteralToken(LiteralKind kind,
                                                                std::string_view token,
                                                                SourceSpan span) {
    return NativeLiteralIdentity{
        .kind = kind,
        .integer =
            kind == LiteralKind::kInteger ? NonnegativeIntegerLiteralValue(token) : std::nullopt,
        .token = token,
        .span = span,
    };
  }

  [[nodiscard]] BindExpected<std::optional<NativeLiteralIdentity>> NativeLiteralIdentityOf(
      BoundExpressionId id) const {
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

  [[nodiscard]] static BindExpected<bool> NativeLiteralsEquivalent(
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

  [[nodiscard]] BindExpected<bool> IsCaseExpressionOrigin(BoundExpressionId id) const {
    auto origin = ExpressionOrigin(id);
    if (!origin.has_value()) {
      return std::unexpected(std::move(origin.error()));
    }
    return origin->has_value() && std::holds_alternative<CaseExpression>(
                                      UnparenthesizedExpression(view_.syntax, **origin).payload);
  }

  [[nodiscard]] BindExpected<const FunctionCallExpression*> NativeFunctionSyntax(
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

  [[nodiscard]] BindExpected<bool> NativeFunctionIdentityEquivalent(
      const std::array<BoundExpressionId, 2>& expressions,
      std::string_view synthesized = {}) const {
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

  struct BoundEquivalenceFrame {
    BoundExpressionId left{0};
    BoundExpressionId right{0};
    const BoundAggregateInvocation* left_invocation = nullptr;
    const BoundAggregateInvocation* right_invocation = nullptr;
    std::size_t next_child = 0;
  };

  using BoundEquivalenceStep = std::variant<bool, EquivalenceChild<BoundExpressionId>>;

  [[nodiscard]] static BindExpected<BoundEquivalenceStep> CompleteEquivalence(
      BindExpected<bool> equivalent) {
    if (!equivalent.has_value()) {
      return std::unexpected(std::move(equivalent.error()));
    }
    return *equivalent;
  }

  [[nodiscard]] BindExpected<bool> NativeSignedLiteralEquivalent(
      const NativeLiteralIdentity& literal, const BoundExpression& expression) const {
    const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
    if (!literal.negative || unary == nullptr ||
        unary->operation != BoundUnaryOperation::kNegative) {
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

 public:
  [[nodiscard]] BindExpected<bool> NativeExpressionMatchesInteger(BoundExpressionId id,
                                                                  std::int32_t value) const {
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

  [[nodiscard]] BindExpected<bool> NativeExpressionsEquivalent(
      BoundExpressionId left_id, BoundExpressionId right_id,
      bool allow_root_collation = false) const {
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

 private:
  [[nodiscard]] BindExpected<bool> CompareBoundExpressions(BoundEquivalenceFrame current) const {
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

  [[nodiscard]] BoundEquivalenceStep CompareBoundArguments(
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

  [[nodiscard]] BoundEquivalenceStep CompareAggregateNode(BoundEquivalenceFrame& frame) const {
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

  [[nodiscard]] BindExpected<BoundEquivalenceStep> CompareBoundNode(
      BoundEquivalenceFrame& frame) const {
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
    if (const auto* truth = std::get_if<BoundTruthTestExpression>(&left.payload);
        truth != nullptr) {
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
      return EquivalenceChild<BoundExpressionId>{.left = likelihood->operand,
                                                 .right = other.operand};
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
      return EquivalenceChild<BoundExpressionId>{
          .left = membership->values[index - 1U],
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

  NativeExpressionComparisonView view_;
};

}  // namespace

bool BoundLiteralTokenExpression::operator==(
    const BoundLiteralTokenExpression& other) const noexcept {
  if (kind != other.kind) {
    return false;
  }
  if (kind == LiteralKind::kInteger) {
    const auto left = NonnegativeIntegerLiteralValue(token.bytes());
    const auto right = NonnegativeIntegerLiteralValue(other.token.bytes());
    if (left.has_value() && right.has_value()) {
      return left == right;
    }
  }
  return token.bytes() == other.token.bytes();
}

std::expected<SqlValue, BindError> MaterializeBoundLiteral(
    const BoundLiteralTokenExpression& literal, SourceSpan span, bool negative) {
  if (!IsValueLiteralKind(literal.kind) ||
      !LiteralTokenMatchesKind(literal.kind, literal.token.bytes())) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "literal token does not match its bound kind"));
  }
  return MaterializeLiteralValue(literal.kind, literal.token.bytes(), span, negative);
}

std::expected<void, BindError> ValidateDistinctAggregateArgumentCount(std::size_t argument_count,
                                                                      SourceSpan span) {
  if (argument_count != 1U) {
    return std::unexpected(ValueBinderError(BindErrorCode::kWrongFunctionArity, span,
                                            "DISTINCT aggregates must have exactly one argument"));
  }
  return {};
}

struct BoundSelect::Impl final {
  explicit Impl(SyntaxTree tree) noexcept : syntax(std::move(tree)) {}

  SyntaxTree syntax;
  CatalogSnapshotPtr catalog;
  std::uint64_t registration_generation = 0;
  std::forward_list<std::string> owned_source_strings;
  std::vector<BoundSourceColumn> source_columns;
  std::vector<BoundCollation> collations;
  std::vector<BoundScalarFunction> functions;
  std::vector<BoundParameter> parameters;
  std::vector<BoundExpression> expressions;
  std::vector<std::optional<ExpressionId>> expression_origins;
  std::vector<BoundValuesGenerationRoot> native_values_generation_roots;
  std::vector<std::string> registered_collations;
  std::vector<BoundAggregateFunction> aggregate_functions;
  std::vector<BoundAggregateInvocation> aggregate_invocations;
  std::vector<BoundQueryCore> query_cores;
  BoundQuery root_query;
  std::vector<BoundQuery> nested_queries;
  std::vector<BoundResultColumn> result_columns;
  std::vector<ResultDefinition> result_definitions;
  std::optional<BoundExpressionId> where;

  [[nodiscard]] BindExpected<void> ValidateNativeComparisonOperands(
      BoundExpressionId left_id, BoundExpressionId right_id) const {
    if (left_id.value() >= expressions.size() || right_id.value() >= expressions.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInvalidInput, {},
                      "native comparison requires a valid owner and expressions"));
    }
    if (expression_origins.size() != expressions.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "bound expression origin arena is inconsistent"));
    }
    return {};
  }

  [[nodiscard]] NativeExpressionComparison NativeComparison(
      std::span<const PendingAggregateInvocation> pending = {}) const noexcept {
    return NativeExpressionComparison{NativeExpressionComparisonView{
        .syntax = syntax,
        .expressions = expressions,
        .origins = expression_origins,
        .source_columns = source_columns,
        .aggregate_invocations = aggregate_invocations,
        .pending_aggregates = pending,
    }};
  }
};

struct BoundInsert::Impl final {
  std::optional<BoundSelect> query_owner;
  BoundMutationTarget target;
  std::vector<BoundInsertValue> values;
  bool default_values = false;
  bool explicit_columns = false;
};

struct BoundUpdate::Impl final {
  std::optional<BoundSelect> query_owner;
  BoundMutationTarget target;
  std::vector<BoundUpdateAssignment> assignments;
  std::optional<BoundExpressionId> where;
  bool changes_rowid = false;
};

struct BoundDelete::Impl final {
  std::optional<BoundSelect> query_owner;
  BoundMutationTarget target;
  std::optional<BoundExpressionId> where;
};

struct BoundCreateTable::Impl final {
  std::string source;
  CatalogSnapshotPtr catalog;
  std::string table_name;
  bool if_not_exists = false;
  bool no_op = false;
  std::string canonical_sql;
  std::vector<BoundCreateColumn> columns;
  std::optional<ColumnId> rowid_alias;
};

struct BoundCreateIndex::Impl final {
  std::string source;
  CatalogSnapshotPtr catalog;
  TableId table{};
  RootPageId table_root_page{};
  std::string index_name;
  std::string table_name;
  bool unique = false;
  bool unique_not_null = false;
  bool if_not_exists = false;
  bool no_op = false;
  std::string canonical_sql;
  std::vector<BoundCreateIndexTerm> terms;
};

struct BoundAnalyze::Impl final {
  std::string source;
  CatalogSnapshotPtr catalog;
  BoundAnalyzeScope scope = BoundAnalyzeScope::kDatabase;
  std::string scope_name;
  std::optional<RootPageId> stat1_root_page;
  std::vector<BoundAnalyzeIndex> indexes;
  std::vector<BoundAnalyzeTable> tables;
};

namespace {

template <typename State>
[[nodiscard]] const BoundSelect& MutationQueryOwner(const State& state) noexcept {
  if (!state.query_owner.has_value()) {
    std::terminate();
  }
  return *state.query_owner;
}

}  // namespace

namespace binder_detail {

class StatementBinder final {
 public:
  StatementBinder(SyntaxTree tree, CatalogSnapshotPtr catalog, BindEnvironment environment,
                  BindOptions options)
      : impl_(std::make_unique<BoundSelect::Impl>(std::move(tree))),
        tree_(impl_->syntax),
        catalog_(std::move(catalog)),
        environment_(environment),
        options_(options) {}

  [[nodiscard]] bool requires_schema_check() const noexcept { return schema_check_requested_; }

  [[nodiscard]] BindSelectResult RunSelect() {
    if (!std::holds_alternative<SelectStatement>(tree_.statement())) {
      return std::unexpected(
          BinderError(BindErrorCode::kInvalidInput, {}, "syntax tree is not a SELECT statement"));
    }
    const auto& select = std::get<SelectStatement>(tree_.statement());
    if (!ValidateTree(select)) {
      return std::unexpected(BinderError(BindErrorCode::kInvalidInput, select.span,
                                         "syntax tree contains an invalid reference"));
    }
    BindExpected<void> initialized = InitializeCommon();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    if (auto bound = BindQueryWithSourceTypeInfo(select, true); !bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    std::vector<BoundTableSource>{}.swap(source_scope_.table_sources);
    return BoundSelect(std::move(impl_));
  }

  [[nodiscard]] BindStatementResult RunStatement() {
    if (std::holds_alternative<SelectStatement>(tree_.statement())) {
      BindSelectResult select = RunSelect();
      if (!select.has_value()) {
        return std::unexpected(std::move(select.error()));
      }
      return BoundStatement{std::in_place_type<BoundSelect>, std::move(*select)};
    }
    if (std::holds_alternative<InsertStatement>(tree_.statement())) {
      BindExpected<BoundInsert> insert = RunInsert();
      if (!insert.has_value()) {
        return std::unexpected(std::move(insert.error()));
      }
      return BoundStatement{std::in_place_type<BoundInsert>, std::move(*insert)};
    }
    if (std::holds_alternative<UpdateStatement>(tree_.statement())) {
      BindExpected<BoundUpdate> update = RunUpdate();
      if (!update.has_value()) {
        return std::unexpected(std::move(update.error()));
      }
      return BoundStatement{std::in_place_type<BoundUpdate>, std::move(*update)};
    }
    if (std::holds_alternative<DeleteStatement>(tree_.statement())) {
      BindExpected<BoundDelete> delete_statement = RunDelete();
      if (!delete_statement.has_value()) {
        return std::unexpected(std::move(delete_statement.error()));
      }
      return BoundStatement{std::in_place_type<BoundDelete>, std::move(*delete_statement)};
    }
    if (std::holds_alternative<CreateTableStatement>(tree_.statement())) {
      BindExpected<BoundCreateTable> create = RunCreateTable();
      if (!create.has_value()) {
        return std::unexpected(std::move(create.error()));
      }
      return BoundStatement{std::in_place_type<BoundCreateTable>, std::move(*create)};
    }
    if (std::holds_alternative<CreateIndexStatement>(tree_.statement())) {
      BindExpected<BoundCreateIndex> create = RunCreateIndex();
      if (!create.has_value()) {
        return std::unexpected(std::move(create.error()));
      }
      return BoundStatement{std::in_place_type<BoundCreateIndex>, std::move(*create)};
    }
    if (std::holds_alternative<AnalyzeStatement>(tree_.statement())) {
      BindExpected<BoundAnalyze> analyze = RunAnalyze();
      if (!analyze.has_value()) {
        return std::unexpected(std::move(analyze.error()));
      }
      return BoundStatement{std::in_place_type<BoundAnalyze>, std::move(*analyze)};
    }
    BindExpected<void> environment = ValidateEnvironment();
    if (!environment.has_value()) {
      return std::unexpected(std::move(environment.error()));
    }
    if (const auto* begin = std::get_if<BeginTransactionStatement>(&tree_.statement());
        begin != nullptr) {
      return BoundStatement{BoundBeginTransaction{.mode = begin->mode}};
    }
    if (const auto* commit = std::get_if<CommitTransactionStatement>(&tree_.statement());
        commit != nullptr) {
      return BoundStatement{BoundCommitTransaction{.syntax = commit->syntax}};
    }
    if (std::holds_alternative<RollbackTransactionStatement>(tree_.statement())) {
      return BoundStatement{BoundRollbackTransaction{}};
    }
    if (const auto* savepoint = std::get_if<SavepointStatement>(&tree_.statement());
        savepoint != nullptr) {
      BindExpected<std::string> name = Dequote(savepoint->name);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      return BoundStatement{BoundSavepoint{.name = std::move(*name)}};
    }
    if (const auto* release = std::get_if<ReleaseSavepointStatement>(&tree_.statement());
        release != nullptr) {
      BindExpected<std::string> name = Dequote(release->name);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      return BoundStatement{BoundReleaseSavepoint{.name = std::move(*name)}};
    }
    if (const auto* rollback = std::get_if<RollbackToSavepointStatement>(&tree_.statement());
        rollback != nullptr) {
      BindExpected<std::string> name = Dequote(rollback->name);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      return BoundStatement{BoundRollbackToSavepoint{.name = std::move(*name)}};
    }
    const SourceSpan span =
        std::visit([](const auto& statement) { return statement.span; }, tree_.statement());
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "statement execution is not supported"));
  }

  [[nodiscard]] BindExpected<BoundInsert> RunInsert() {
    const auto& insert = std::get<InsertStatement>(tree_.statement());
    BindExpected<void> initialized = InitializeCommon();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
    if (insert.with_clause.has_value()) {
      if (auto pushed = PushCteScope(*insert.with_clause); !pushed.has_value()) {
        return std::unexpected(std::move(pushed.error()));
      }
    }
    BindExpected<BoundMutationTarget> target = ResolveMutationTarget(insert.table);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }

    auto output = std::make_unique<BoundInsert::Impl>();
    output->target = std::move(*target);
    output->explicit_columns = !insert.columns.empty();
    if (std::holds_alternative<InsertDefaultValuesSource>(insert.source)) {
      if (!insert.columns.empty()) {
        return std::unexpected(
            BinderError(BindErrorCode::kColumnCountMismatch, insert.span,
                        "0 values for " + std::to_string(insert.columns.size()) + " columns"));
      }
      output->default_values = true;
      if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
        return std::unexpected(std::move(defaults.error()));
      }
      MoveCommon(*output);
      return BoundInsert(std::move(output));
    }

    const auto& values = std::get<InsertValuesSource>(insert.source).values;
    const std::size_t target_count =
        insert.columns.empty() ? output->target.columns.size() : insert.columns.size();
    if (values.size() != target_count) {
      return std::unexpected(BinderError(BindErrorCode::kColumnCountMismatch, insert.span,
                                         std::to_string(values.size()) + " values for " +
                                             std::to_string(target_count) + " columns"));
    }

    output->values.reserve(values.size());
    for (std::size_t index = 0; index < values.size(); ++index) {
      BindExpected<BoundMutationField> field =
          insert.columns.empty() ? BindExpected<BoundMutationField>{BoundMutationField{
                                       .column = ColumnId{index},
                                       .rowid = output->target.rowid_alias == ColumnId{index},
                                   }}
                                 : ResolveMutationField(output->target, insert.columns[index]);
      if (!field.has_value()) {
        return std::unexpected(std::move(field.error()));
      }
      output->values.push_back(BoundInsertValue{
          .target = *field,
          .expression = BoundExpressionId{0},
      });
    }
    MarkInsertEffectiveness(output->values);
    for (std::size_t index = 0; index < values.size(); ++index) {
      BoundInsertValue& bound = output->values[index];
      auto expression =
          BindMutationRhs(values[index], BindScope{.source_columns = false,
                                                   .result_aliases = false,
                                                   .requires_value = bound.effective});
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      bound.expression = *expression;
    }
    if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
      return std::unexpected(std::move(defaults.error()));
    }
    MoveCommon(*output);
    return BoundInsert(std::move(output));
  }

  [[nodiscard]] BindExpected<BoundUpdate> RunUpdate() {
    const auto& update = std::get<UpdateStatement>(tree_.statement());
    BindExpected<void> initialized = InitializeCommon();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
    if (update.with_clause.has_value()) {
      if (auto pushed = PushCteScope(*update.with_clause); !pushed.has_value()) {
        return std::unexpected(std::move(pushed.error()));
      }
    }
    BindExpected<BoundMutationTarget> target = ResolveMutationTarget(update.table);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }
    if (auto source = PublishMutationSource(*target); !source.has_value()) {
      return std::unexpected(std::move(source.error()));
    }

    auto output = std::make_unique<BoundUpdate::Impl>();
    output->target = std::move(*target);
    output->assignments.reserve(update.assignments.size());
    std::optional<std::size_t> missing_target;
    for (const UpdateAssignment& assignment : update.assignments) {
      auto field = LookupMutationField(output->target, assignment.column);
      if (!field.has_value()) {
        return std::unexpected(std::move(field.error()));
      }
      BoundMutationField resolved;
      if (field->has_value()) {
        resolved = field->value();
      } else if (!missing_target.has_value()) {
        missing_target = output->assignments.size();
      }
      output->assignments.push_back(BoundUpdateAssignment{
          .target = resolved,
          .expression = BoundExpressionId{0},
      });
    }
    MarkUpdateEffectiveness(output->assignments);
    const auto priority = [](const BoundMutationField& field) -> std::size_t {
      if (field.rowid) {
        return 0U;
      }
      if (!field.column.has_value()) {
        std::terminate();
      }
      return field.column->value + 1U;
    };
    std::optional<std::pair<std::size_t, BindError>> value_error;
    for (std::size_t index = 0; index < update.assignments.size(); ++index) {
      const UpdateAssignment& assignment = update.assignments[index];
      BoundUpdateAssignment& bound = output->assignments[index];
      BindScope scope{
          .source_columns = true,
          .result_aliases = false,
          .requires_value = bound.effective && !missing_target.has_value(),
      };
      const BindingArenaCheckpoint checkpoint = SaveBindingArena();
      auto expression = BindMutationRhs(assignment.expression, scope);
      if (!expression.has_value() && expression.error().value_requirement && scope.requires_value) {
        const std::size_t position = priority(bound.target);
        if (!value_error.has_value() || position < value_error->first) {
          value_error.emplace(position, std::move(expression.error()));
        }
        RestoreBindingArena(checkpoint);
        scope.requires_value = false;
        expression = BindMutationRhs(assignment.expression, scope);
      }
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      bound.expression = *expression;
      if (missing_target == index) {
        auto rejected = ResolveMutationField(output->target, assignment.column);
        if (!rejected.has_value()) {
          return std::unexpected(std::move(rejected.error()));
        }
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, assignment.column,
                                           "UPDATE target changed during binding"));
      }
    }
    output->changes_rowid =
        std::ranges::any_of(output->assignments, [](const BoundUpdateAssignment& assignment) {
          return assignment.effective && assignment.target.rowid;
        });
    if (update.where.has_value()) {
      BindExpected<BoundExpressionId> where =
          BindExpression(*update.where, BindScope{.source_columns = true, .result_aliases = false});
      if (!where.has_value()) {
        return std::unexpected(std::move(where.error()));
      }
      output->where = *where;
    }
    if (value_error.has_value()) {
      return std::unexpected(std::move(value_error->second));
    }
    MoveCommon(*output);
    return BoundUpdate(std::move(output));
  }

  [[nodiscard]] BindExpected<BoundDelete> RunDelete() {
    const auto& delete_statement = std::get<DeleteStatement>(tree_.statement());
    BindExpected<void> initialized = InitializeCommon();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
    if (delete_statement.with_clause.has_value()) {
      if (auto pushed = PushCteScope(*delete_statement.with_clause); !pushed.has_value()) {
        return std::unexpected(std::move(pushed.error()));
      }
    }
    BindExpected<BoundMutationTarget> target = ResolveMutationTarget(delete_statement.table);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }
    if (auto source = PublishMutationSource(*target); !source.has_value()) {
      return std::unexpected(std::move(source.error()));
    }

    auto output = std::make_unique<BoundDelete::Impl>();
    output->target = std::move(*target);
    if (delete_statement.where.has_value()) {
      BindExpected<BoundExpressionId> where = BindExpression(
          *delete_statement.where, BindScope{.source_columns = true, .result_aliases = false});
      if (!where.has_value()) {
        return std::unexpected(std::move(where.error()));
      }
      output->where = *where;
    }
    MoveCommon(*output);
    return BoundDelete(std::move(output));
  }

  [[nodiscard]] BindExpected<BoundCreateTable> RunCreateTable() {
    const auto& table = std::get<CreateTableStatement>(tree_.statement());
    BindExpected<void> initialized = InitializeCommon();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    BindExpected<DecodedNameParts> parts = NameParts(table.name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->empty() || parts->size() > 2U ||
        (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, table.name.span,
                                         "only the main schema is writable"));
    }
    const std::string_view table_name = parts->back();
    if (HasSqlitePrefix(table_name)) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kObjectNameReserved, table.name.span,
                            "object name reserved for internal use: " + std::string{table_name}));
    }
    if (catalog_->FindIndex(table_name).has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kTableAlreadyExists, table.name.span,
                            "there is already an index named " + std::string{table_name}));
    }

    auto output = std::make_unique<BoundCreateTable::Impl>();
    output->source.assign(tree_.source().bytes());
    output->catalog = catalog_;
    output->table_name = std::string{table_name};
    output->if_not_exists = table.if_not_exists;
    if (catalog_->FindTable(table_name).has_value()) {
      if (!table.if_not_exists) {
        return std::unexpected(
            SchemaLookupError(BindErrorCode::kTableAlreadyExists, table.name.span,
                              "table " + std::string{table_name} + " already exists"));
      }
      output->no_op = true;
      return BoundCreateTable(std::move(output));
    }

    if (table.temporary || table.without_rowid || table.strict || !table.constraints.empty()) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, table.span,
                                         "CREATE TABLE shape is not supported"));
    }

    const std::size_t retained_begin = table.name.parts.back().begin().value();
    const std::size_t retained_end = table.span.end().value();
    output->canonical_sql = "CREATE TABLE ";
    output->canonical_sql.append(
        tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
    output->columns.reserve(table.columns.size());

    std::vector<std::string> column_names;
    column_names.reserve(table.columns.size());
    std::optional<ColumnId> rowid_alias;
    for (std::size_t index = 0; index < table.columns.size(); ++index) {
      const ColumnDefinition& column = table.columns[index];
      BindExpected<std::string> column_name = Dequote(column.name);
      if (!column_name.has_value()) {
        return std::unexpected(std::move(column_name.error()));
      }
      if (std::ranges::any_of(column_names, [&column_name](const std::string& existing) {
            return NamesEqual(existing, *column_name);
          })) {
        return std::unexpected(BinderError(BindErrorCode::kDuplicateColumn, column.name,
                                           "duplicate column name: " + *column_name));
      }
      column_names.push_back(*column_name);

      std::optional<std::string> declared_type;
      if (column.type_name.has_value()) {
        BindExpected<std::string> decoded_type = Dequote(*column.type_name);
        if (!decoded_type.has_value()) {
          return std::unexpected(std::move(decoded_type.error()));
        }
        declared_type = std::move(*decoded_type);
      }
      const TypeAffinity affinity = DetermineTypeAffinity(
          declared_type.has_value() ? std::optional<std::string_view>{*declared_type}
                                    : std::nullopt);
      bool not_null = false;
      bool primary_key = false;
      std::optional<SourceSpan> default_expression;
      for (const ColumnConstraint& constraint : column.constraints) {
        if (constraint.name.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, constraint.span,
                                             "named constraints are not supported"));
        }
        if (const auto* null_value = std::get_if<NullColumnConstraint>(&constraint.payload);
            null_value != nullptr) {
          if (!IsDefaultAbort(null_value->conflict)) {
            return std::unexpected(UnsupportedConflict(constraint.span));
          }
          continue;
        }
        if (const auto* not_null_constraint =
                std::get_if<NotNullColumnConstraint>(&constraint.payload);
            not_null_constraint != nullptr) {
          if (!IsDefaultAbort(not_null_constraint->conflict)) {
            return std::unexpected(UnsupportedConflict(constraint.span));
          }
          not_null = true;
          continue;
        }
        if (const auto* key = std::get_if<PrimaryKeyColumnConstraint>(&constraint.payload);
            key != nullptr) {
          if (primary_key || rowid_alias.has_value() || key->order == SortOrder::kDescending ||
              !IsDefaultAbort(key->conflict) || key->autoincrement || !declared_type.has_value() ||
              !NamesEqual(*declared_type, "INTEGER")) {
            return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, constraint.span,
                                               "only one INTEGER PRIMARY KEY column is supported"));
          }
          primary_key = true;
          rowid_alias = ColumnId{index};
          continue;
        }
        if (const auto* default_constraint =
                std::get_if<DefaultColumnConstraint>(&constraint.payload);
            default_constraint != nullptr) {
          auto validated = ValidateCreateDefault(default_constraint->expression, *column_name);
          if (!validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          default_expression = tree_.expression(default_constraint->expression).span;
          continue;
        }
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, constraint.span,
                                           "column constraint is not supported"));
      }

      output->columns.push_back(BoundCreateColumn{
          .column = ColumnId{index},
          .name = std::move(*column_name),
          .declared_type = std::move(declared_type),
          .affinity = affinity,
          .not_null = not_null,
          .default_expression = default_expression,
          .rowid_alias = primary_key,
      });
    }
    output->rowid_alias = rowid_alias;
    return BoundCreateTable(std::move(output));
  }

  [[nodiscard]] BindExpected<BoundCreateIndex> RunCreateIndex() {
    const auto& index = std::get<CreateIndexStatement>(tree_.statement());
    BindExpected<void> environment = ValidateEnvironment();
    if (!environment.has_value()) {
      return std::unexpected(std::move(environment.error()));
    }

    BindExpected<DecodedNameParts> index_parts = NameParts(index.name);
    if (!index_parts.has_value()) {
      return std::unexpected(std::move(index_parts.error()));
    }
    if (index_parts->empty() || index_parts->size() > 2U ||
        (index_parts->size() == 2U && !NamesEqual(index_parts->front(), catalog_->schema_name()))) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.name.span,
                                         "only the main schema is writable"));
    }
    BindExpected<DecodedNameParts> table_parts = NameParts(index.table);
    if (!table_parts.has_value()) {
      return std::unexpected(std::move(table_parts.error()));
    }
    if (table_parts->size() != 1U) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.table.span,
                                         "CREATE INDEX table names must be unqualified"));
    }

    const std::string_view index_name = index_parts->back();
    const std::string_view table_name = table_parts->back();
    const std::optional<TableId> table_id = catalog_->FindTable(table_name);
    if (!table_id.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, index.table.span,
                                               "no such table: main." + std::string{table_name}));
    }
    const CatalogTable& table = catalog_->table(*table_id);
    if (table.without_rowid || HasSqlitePrefix(table.name)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.table.span,
                                         "table shape is not supported for CREATE INDEX"));
    }
    if (HasSqlitePrefix(index_name)) {
      return std::unexpected(
          BinderError(BindErrorCode::kObjectNameReserved, index.name.span,
                      "object name reserved for internal use: " + std::string{index_name}));
    }
    if (catalog_->FindTable(index_name).has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::kTableAlreadyExists, index.name.span,
                      "there is already a table named " + std::string{index_name}));
    }

    auto output = std::make_unique<BoundCreateIndex::Impl>();
    output->source.assign(tree_.source().bytes());
    output->catalog = catalog_;
    output->table = *table_id;
    output->table_root_page = table.root_page;
    output->index_name = std::string{index_name};
    output->table_name = table.name;
    output->unique = index.unique;
    output->unique_not_null = index.unique;
    output->if_not_exists = index.if_not_exists;

    if (catalog_->FindIndex(index_name).has_value()) {
      if (!index.if_not_exists) {
        return std::unexpected(BinderError(BindErrorCode::kIndexAlreadyExists, index.name.span,
                                           "index " + std::string{index_name} + " already exists"));
      }
      output->no_op = true;
      return BoundCreateIndex(std::move(output));
    }

    if (index.where.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.span,
                                         "partial indexes are not supported"));
    }

    output->terms.reserve(index.terms.size());
    for (const IndexedTerm& term : index.terms) {
      ExpressionId expression_id = term.expression;
      std::optional<SourceSpan> collation_span = term.collation;
      while (true) {
        const Expression& expression = tree_.expression(expression_id);
        if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
            parenthesized != nullptr) {
          expression_id = parenthesized->inner;
          continue;
        }
        if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
            collate != nullptr) {
          if (!collation_span.has_value()) {
            collation_span = collate->collation;
          }
          expression_id = collate->operand;
          continue;
        }
        break;
      }

      const Expression& expression = tree_.expression(expression_id);
      const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      if (identifier == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, term.span,
                                           "index expressions are not supported"));
      }
      BindExpected<DecodedNameParts> column_parts = NameParts(identifier->name);
      if (!column_parts.has_value()) {
        return std::unexpected(std::move(column_parts.error()));
      }
      if (column_parts->size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, term.span,
                                           "qualified index terms are not supported"));
      }
      const std::optional<ColumnId> column_id =
          catalog_->FindColumn(*table_id, column_parts->front());
      if (!column_id.has_value()) {
        return std::unexpected(
            SchemaLookupError(BindErrorCode::kNoSuchColumn, term.span,
                              "no such column: " + std::string{column_parts->front()}));
      }
      const CatalogColumn& column = table.columns[column_id->value];
      std::string collation_name = column.collation_name;
      if (collation_span.has_value()) {
        BindExpected<std::string> decoded = Dequote(*collation_span);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        collation_name = std::move(*decoded);
      }
      if (FindRegisteredCollation(collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, term.span,
                                           "no such collation sequence: " + collation_name));
      }
      const bool rowid = table.rowid_alias == *column_id;
      const bool not_null = rowid || column.effective_not_null_conflict.has_value();
      output->unique_not_null = output->unique_not_null && not_null;
      output->terms.push_back(BoundCreateIndexTerm{
          .column = *column_id,
          .affinity = column.affinity,
          .collation_name = std::move(collation_name),
          .order =
              term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending,
          .rowid = rowid,
      });
    }

    const std::size_t retained_begin = index.name.parts.back().begin().value();
    const std::size_t retained_end = index.span.end().value();
    output->canonical_sql = index.unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ";
    output->canonical_sql.append(
        tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
    return BoundCreateIndex(std::move(output));
  }

  [[nodiscard]] BindExpected<BoundAnalyze> RunAnalyze() {
    const auto& analyze = std::get<AnalyzeStatement>(tree_.statement());
    BindExpected<void> environment = ValidateEnvironment();
    if (!environment.has_value()) {
      return std::unexpected(std::move(environment.error()));
    }

    auto output = std::make_unique<BoundAnalyze::Impl>();
    output->source.assign(tree_.source().bytes());
    output->catalog = catalog_;
    if (const std::optional<TableId> stat1 = catalog_->FindTable("sqlite_stat1");
        stat1.has_value()) {
      const CatalogTable& table = catalog_->table(*stat1);
      if (table.without_rowid || table.root_page.value == 0U) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, analyze.span,
                                           "sqlite_stat1 has an unsupported table shape"));
      }
      output->stat1_root_page = table.root_page;
    }

    std::optional<TableId> selected_table;
    std::optional<IndexId> selected_index;
    if (analyze.target.has_value()) {
      BindExpected<DecodedNameParts> parts = NameParts(*analyze.target);
      if (!parts.has_value()) {
        return std::unexpected(std::move(parts.error()));
      }
      if (parts->empty() || parts->size() > 2U ||
          (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, analyze.target->span,
                                           "only the main schema can be analyzed"));
      }
      if (parts->size() == 1U && NamesEqual(parts->front(), catalog_->schema_name())) {
        output->scope = BoundAnalyzeScope::kDatabase;
      } else {
        const std::string_view object_name = parts->back();
        selected_index = catalog_->FindIndex(object_name);
        if (selected_index.has_value()) {
          output->scope = BoundAnalyzeScope::kIndex;
          output->scope_name = catalog_->index(*selected_index).name;
        } else {
          selected_table = catalog_->FindTable(object_name);
          if (!selected_table.has_value()) {
            return std::unexpected(
                SchemaLookupError(BindErrorCode::kNoSuchTable, analyze.target->span,
                                  "no such table or index: " + std::string{object_name}));
          }
          if (HasSqlitePrefix(catalog_->table(*selected_table).name)) {
            return std::unexpected(
                BinderError(BindErrorCode::kNoSuchTable, analyze.target->span,
                            "no such table or index: " + std::string{object_name}));
          }
          output->scope = BoundAnalyzeScope::kTable;
          output->scope_name = catalog_->table(*selected_table).name;
        }
      }
    }

    const auto append_index = [&](IndexId index_id) -> BindExpected<void> {
      const CatalogIndex& index = catalog_->index(index_id);
      const CatalogTable& table = catalog_->table(index.table);
      if (index.root_page.value == 0U || index.key_term_count == 0U ||
          index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
          index.terms.size() < index.key_term_count ||
          index.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, analyze.span,
                                           "catalog index metadata is invalid for ANALYZE"));
      }
      BoundAnalyzeIndex bound{
          .root_page = index.root_page,
          .table_name = table.name,
          .index_name = table.without_rowid && index.origin == IndexOrigin::kPrimaryKey
                            ? table.name
                            : index.name,
          .key_term_count = static_cast<std::uint32_t>(index.key_term_count),
          .columns = {},
          .unique = index.unique,
          .unique_not_null = index.unique_not_null,
          .primary_without_rowid = table.without_rowid && index.origin == IndexOrigin::kPrimaryKey,
          .partial = index.partial_predicate.has_value(),
      };
      bound.columns.reserve(index.terms.size());
      for (const CatalogIndexTerm& term : index.terms) {
        if (FindRegisteredCollation(term.collation_name) == nullptr) {
          return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, analyze.span,
                                             "no such collation sequence: " + term.collation_name));
        }
        bound.columns.push_back(BoundAnalyzeIndexColumn{
            .collation_name = term.collation_name,
            .order = term.order,
        });
      }
      output->indexes.push_back(std::move(bound));
      return {};
    };

    if (selected_index.has_value()) {
      if (auto appended = append_index(*selected_index); !appended.has_value()) {
        return std::unexpected(std::move(appended.error()));
      }
      return BoundAnalyze(std::move(output));
    }

    const auto append_table = [&](TableId table_id) -> BindExpected<void> {
      const CatalogTable& table = catalog_->table(table_id);
      if (HasSqlitePrefix(table.name)) {
        return {};
      }
      bool has_nonpartial_index = false;
      for (const IndexId index_id : catalog_->table_indexes(table_id)) {
        const CatalogIndex& index = catalog_->index(index_id);
        has_nonpartial_index = has_nonpartial_index || !index.partial_predicate.has_value();
        if (auto appended = append_index(index_id); !appended.has_value()) {
          return appended;
        }
      }
      if (!has_nonpartial_index && !table.without_rowid) {
        if (table.columns.empty() ||
            table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, analyze.span,
                                             "catalog table metadata is invalid for ANALYZE"));
        }
        output->tables.push_back(BoundAnalyzeTable{
            .root_page = table.root_page,
            .table_name = table.name,
            .record_field_count = static_cast<std::uint32_t>(table.columns.size()),
        });
      }
      return {};
    };

    if (selected_table.has_value()) {
      if (auto appended = append_table(*selected_table); !appended.has_value()) {
        return std::unexpected(std::move(appended.error()));
      }
      return BoundAnalyze(std::move(output));
    }

    for (std::size_t table = 0; table < catalog_->tables().size(); ++table) {
      if (auto appended = append_table(TableId{table}); !appended.has_value()) {
        return std::unexpected(std::move(appended.error()));
      }
    }
    return BoundAnalyze(std::move(output));
  }

 private:
  [[nodiscard]] BindExpected<void> ValidateEnvironment() const {
    if (catalog_ == nullptr) {
      return std::unexpected(
          BinderError(BindErrorCode::kInvalidInput, {}, "catalog snapshot is null"));
    }
    if (!LimitsAreRepresentable()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInvalidInput, {}, "binder limit exceeds bound ID range"));
    }
    if (FindRegisteredCollation("BINARY") == nullptr) {
      return std::unexpected(
          BinderError(BindErrorCode::kInvalidInput, {}, "BINARY collation is not registered"));
    }
    if (std::ranges::any_of(environment_.collations(),
                            [](const Collation* collation) { return collation == nullptr; })) {
      return std::unexpected(BinderError(BindErrorCode::kInvalidInput, {},
                                         "collation registry contains a null descriptor"));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ValidateWithClauseDuplicates(const WithClause& with) const {
    std::vector<std::string> seen;
    seen.reserve(with.expressions.size());
    for (const CommonTableExpression& cte : with.expressions) {
      auto name = Dequote(cte.name);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      for (const std::string& existing : seen) {
        if (NamesEqual(existing, *name)) {
          return std::unexpected(BinderError(BindErrorCode::kTableAlreadyExists, cte.name,
                                             "duplicate WITH table name: " + *name));
        }
      }
      seen.push_back(std::move(*name));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ValidateAllWithClauseDuplicates() const {
    const auto check_optional = [&](const std::optional<WithClause>& with) -> BindExpected<void> {
      return with.has_value() ? ValidateWithClauseDuplicates(*with) : BindExpected<void>{};
    };
    if (const auto* select = std::get_if<SelectStatement>(&tree_.statement()); select != nullptr) {
      if (auto ok = check_optional(select->with_clause); !ok.has_value()) {
        return ok;
      }
    } else if (const auto* insert = std::get_if<InsertStatement>(&tree_.statement());
               insert != nullptr) {
      if (auto ok = check_optional(insert->with_clause); !ok.has_value()) {
        return ok;
      }
    } else if (const auto* update = std::get_if<UpdateStatement>(&tree_.statement());
               update != nullptr) {
      if (auto ok = check_optional(update->with_clause); !ok.has_value()) {
        return ok;
      }
    } else if (const auto* del = std::get_if<DeleteStatement>(&tree_.statement()); del != nullptr) {
      if (auto ok = check_optional(del->with_clause); !ok.has_value()) {
        return ok;
      }
    }
    for (const SelectStatement& query : tree_.select_queries()) {
      if (auto ok = check_optional(query.with_clause); !ok.has_value()) {
        return ok;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> InitializeCommon() {
    BindExpected<void> environment = ValidateEnvironment();
    if (!environment.has_value()) {
      return environment;
    }
    if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
      return with_ok;
    }
    impl_->catalog = catalog_;
    impl_->registration_generation = environment_.registration_generation();
    parameter_bindings_.resize(tree_.expressions().size());
    query_source_preparations_.resize(tree_.select_queries().size());
    const bool native_values = HasMultirowValues();
    if (!native_values) {
      if (auto parameters = AssignParameters(); !parameters.has_value()) {
        return parameters;
      }
    }
    query_bindings_.resize(tree_.select_queries().size());
    impl_->nested_queries.reserve(tree_.select_queries().size());
    const auto* root = std::get_if<SelectStatement>(&tree_.statement());
    std::size_t core_count = root != nullptr ? root->compounds.size() + 1U : 0U;
    for (const SelectStatement& query : tree_.select_queries()) {
      const std::size_t count = query.compounds.size() + 1U;
      if (count > impl_->query_cores.max_size() - core_count) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, query.span,
                                           "bound query core arena size overflow"));
      }
      core_count += count;
    }
    impl_->query_cores.reserve(core_count);
    core_metadata_.reserve(core_count);
    if (native_values) {
      return NormalizeConstruction();
    }
    return {};
  }

  template <typename Output>
  void MoveCommon(Output& output) {
    output.query_owner.emplace(BoundSelect{std::move(impl_)});
  }

  [[nodiscard]] BindExpected<BoundMutationTarget> ResolveMutationTarget(const QualifiedName& name) {
    BindExpected<DecodedNameParts> parts = NameParts(name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->empty() || parts->size() > 2U ||
        (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kNoSuchTable, name.span,
                            "no such table: " + std::string{SpanText(name.span)}));
    }
    const std::string_view requested_name = parts->back();
    if (IsSchemaTableName(requested_name)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                         "sqlite_schema mutation is not supported"));
    }
    const std::optional<TableId> table_id = catalog_->FindTable(requested_name);
    if (!table_id.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, name.span,
                                               "no such table: " + std::string{requested_name}));
    }
    const CatalogTable& table = catalog_->table(*table_id);
    if (table.without_rowid || table.strict || table.autoincrement ||
        !table.check_constraints.empty()) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                         "table shape is not supported for mutation"));
    }
    if (table.rowid_primary_key_conflict != ConflictAction::kDefault &&
        table.rowid_primary_key_conflict != ConflictAction::kAbort) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                         "rowid conflict action is not supported"));
    }

    BoundMutationTarget target{
        .table = *table_id,
        .root_page = table.root_page,
        .span = name.span,
        .rowid_alias = table.rowid_alias,
    };
    target.columns.reserve(table.columns.size());
    for (std::size_t index = 0; index < table.columns.size(); ++index) {
      const CatalogColumn& column = table.columns[index];
      if (column.effective_not_null_conflict.has_value() &&
          *column.effective_not_null_conflict != ConflictAction::kDefault &&
          *column.effective_not_null_conflict != ConflictAction::kAbort) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                           "NOT NULL conflict action is not supported"));
      }
      if (column.default_expression.has_value() && column.missing_record_value == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                           "non-constant column defaults are not supported"));
      }
      target.columns.push_back(BoundMutationColumn{
          .column = ColumnId{index},
          .name = column.name,
          .declared_type = column.declared_type.has_value()
                               ? std::optional<std::string_view>{*column.declared_type}
                               : std::nullopt,
          .affinity = column.affinity,
          .not_null = column.effective_not_null_conflict.has_value(),
          .rowid_alias = table.rowid_alias == ColumnId{index},
      });
    }
    const std::span<const IndexId> table_indexes = catalog_->table_indexes(*table_id);
    target.indexes.reserve(table_indexes.size());
    for (const IndexId index_id : table_indexes) {
      const CatalogIndex& index = catalog_->index(index_id);
      const bool conflict_supported = !index.conflict_action.has_value() ||
                                      *index.conflict_action == ConflictAction::kDefault ||
                                      *index.conflict_action == ConflictAction::kAbort;
      if (index.partial_predicate.has_value() || index.key_term_count == 0U ||
          index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
          index.terms.size() != index.key_term_count + 1U || !conflict_supported ||
          !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target)) {
        return std::unexpected(BinderError(BindErrorCode::kIndexedTableUnsupported, name.span,
                                           "index shape is not supported for mutation"));
      }
      BoundIndexMaintenance maintenance{
          .index = index_id,
          .root_page = index.root_page,
          .unique = index.unique,
          .unique_not_null = index.unique_not_null,
          .key_term_count = static_cast<std::uint32_t>(index.key_term_count),
      };
      maintenance.terms.reserve(index.terms.size());
      for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
        const CatalogIndexTerm& term = index.terms[term_index];
        if (FindRegisteredCollation(term.collation_name) == nullptr) {
          return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, name.span,
                                             "no such collation sequence: " + term.collation_name));
        }
        BoundIndexTerm bound_term{
            .collation_name = term.collation_name,
            .order = term.order,
        };
        if (term_index < index.key_term_count) {
          const auto* column = std::get_if<ColumnId>(&term.target);
          if (column == nullptr || column->value >= table.columns.size()) {
            return std::unexpected(BinderError(BindErrorCode::kIndexedTableUnsupported, name.span,
                                               "index expression is not supported for mutation"));
          }
          if (target.rowid_alias == *column) {
            bound_term.rowid = true;
          } else {
            bound_term.column = *column;
          }
        } else {
          bound_term.rowid = true;
        }
        maintenance.terms.push_back(bound_term);
      }
      target.indexes.push_back(std::move(maintenance));
    }
    return target;
  }

  [[nodiscard]] BindExpected<void> PublishMutationSource(const BoundMutationTarget& target) {
    auto id = AllocateSourceId(target.span);
    if (!id.has_value()) {
      return std::unexpected(std::move(id.error()));
    }
    const CatalogTable& table = catalog_->table(target.table);
    source_scope_.states.push_back(SourceState{
        .id = *id,
        .name = table.name,
        .alias = std::nullopt,
        .table = target.table,
        .schema_table = false,
        .source_column_count = target.columns.size(),
    });
    source_scope_.table_sources.push_back(BoundTableSource{
        .id = *id,
        .kind = BoundSourceKind::kCatalogTable,
        .table = target.table,
        .span = target.span,
        .source_column_count = target.columns.size(),
    });
    impl_->source_columns.reserve(target.columns.size());
    for (const BoundMutationColumn& column : target.columns) {
      impl_->source_columns.push_back(BoundSourceColumn{
          .source = source_scope_.table_sources.front().id,
          .rowid_alias = target.rowid_alias == column.column,
          .name = column.name,
          .declared_type = column.declared_type,
          .affinity = column.affinity,
          .collation_name = catalog_->column(target.table, column.column).collation_name,
          .catalog_column = column.column,
      });
    }
    return {};
  }

  [[nodiscard]] BindExpected<std::optional<BoundMutationField>> LookupMutationField(
      const BoundMutationTarget& target, SourceSpan name_span) {
    BindExpected<std::string> name = Dequote(name_span);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    const std::optional<ColumnId> column = catalog_->FindColumn(target.table, *name);
    if (column.has_value()) {
      return std::optional{BoundMutationField{
          .column = column,
          .rowid = target.rowid_alias == *column,
      }};
    }
    if (IsRowIdName(*name)) {
      return std::optional{BoundMutationField{
          .column = target.rowid_alias,
          .rowid = true,
      }};
    }
    return std::optional<BoundMutationField>{};
  }

  [[nodiscard]] BindExpected<BoundMutationField> ResolveMutationField(
      const BoundMutationTarget& target, SourceSpan name_span) {
    auto field = LookupMutationField(target, name_span);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
    }
    if (field->has_value()) {
      return field->value();
    }
    auto name = Dequote(name_span);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kNoSuchColumn, name_span, "no such column: " + *name));
  }

  [[nodiscard]] static bool SameMutationField(const BoundMutationField& left,
                                              const BoundMutationField& right) noexcept {
    if (left.rowid || right.rowid) {
      return left.rowid && right.rowid;
    }
    return left.column == right.column;
  }

  static void MarkInsertEffectiveness(std::span<BoundInsertValue> values) noexcept {
    for (std::size_t current = 0; current < values.size(); ++current) {
      if (values[current].target.rowid) {
        for (std::size_t prior = 0; prior < current; ++prior) {
          if (SameMutationField(values[prior].target, values[current].target)) {
            values[prior].effective = false;
          }
        }
        continue;
      }
      for (std::size_t prior = 0; prior < current; ++prior) {
        if (SameMutationField(values[prior].target, values[current].target)) {
          values[current].effective = false;
          break;
        }
      }
    }
  }

  static void MarkUpdateEffectiveness(std::span<BoundUpdateAssignment> assignments) noexcept {
    for (std::size_t current = 0; current < assignments.size(); ++current) {
      for (std::size_t prior = 0; prior < current; ++prior) {
        if (SameMutationField(assignments[prior].target, assignments[current].target)) {
          assignments[prior].effective = false;
        }
      }
    }
  }

  [[nodiscard]] static bool HasSqlitePrefix(std::string_view name) noexcept {
    constexpr std::string_view prefix = "sqlite_";
    if (name.size() < prefix.size()) {
      return false;
    }
    for (std::size_t index = 0; index < prefix.size(); ++index) {
      const auto byte = static_cast<std::uint8_t>(static_cast<unsigned char>(name[index]));
      if (SqliteToLower(byte) != static_cast<std::uint8_t>(prefix[index])) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] static bool IsDefaultAbort(ConflictAction conflict) noexcept {
    return conflict == ConflictAction::kDefault || conflict == ConflictAction::kAbort;
  }

  [[nodiscard]] static BindError UnsupportedConflict(SourceSpan span) {
    return BinderError(BindErrorCode::kUnsupportedFeature, span,
                       "non-default conflict actions are not supported");
  }

  enum class ConstantSyntaxOrigin : std::uint8_t { Statement, Schema };

  [[nodiscard]] BindExpected<void> ValidateCreateDefault(ExpressionId id,
                                                         std::string_view column_name) const {
    const SourceSpan span = tree_.expression(id).span;
    while (true) {
      const auto& payload = tree_.expression(id).payload;
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
        continue;
      }
      if (const auto* unary = std::get_if<UnaryExpression>(&payload);
          unary != nullptr &&
          (unary->op == UnaryOperator::kPositive || unary->op == UnaryOperator::kNegative)) {
        id = unary->operand;
        continue;
      }
      if (const auto* literal = std::get_if<LiteralExpression>(&payload); literal != nullptr) {
        auto validated = ValidateLiteralToken(*literal, true);
        if (!validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        if (literal->kind == LiteralKind::kCurrentDate ||
            literal->kind == LiteralKind::kCurrentTime ||
            literal->kind == LiteralKind::kCurrentTimestamp) {
          return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                             "current-time defaults are not supported"));
        }
        return {};
      }
      const auto* identifier = std::get_if<IdentifierExpression>(&payload);
      if (identifier != nullptr && internal::DefaultBooleanValue(tree_, *identifier).has_value()) {
        return {};
      }
      if (identifier != nullptr || std::holds_alternative<VariableExpression>(payload)) {
        return std::unexpected(BinderError(
            BindErrorCode::InvalidDefault, span,
            "default value of column [" + std::string{column_name} + "] is not constant"));
      }
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                         "default value must be a constant literal"));
    }
  }

  [[nodiscard]] BindExpected<void> MaterializeInsertDefaults(BoundInsert::Impl& insert) {
    if (!insert.default_values && !insert.explicit_columns) {
      return {};
    }
    std::vector<bool> supplied(insert.explicit_columns ? insert.target.columns.size() : 0U, false);
    if (insert.explicit_columns) {
      for (const BoundInsertValue& value : insert.values) {
        if (value.target.column.has_value()) {
          supplied[value.target.column->value] = true;
        }
      }
    }
    std::optional<BindError> value_error;
    for (BoundMutationColumn& column : insert.target.columns) {
      if (column.rowid_alias || (!supplied.empty() && supplied[column.column.value])) {
        continue;
      }
      const auto& expression =
          catalog_->column(insert.target.table, column.column).default_expression;
      if (!expression.has_value()) {
        continue;
      }
      auto materialized = MaterializeConstantDefault(catalog_->definition(expression->definition),
                                                     expression->expression, column.affinity,
                                                     ConstantSyntaxOrigin::Schema);
      if (!materialized.has_value()) {
        BindError error = std::move(materialized.error());
        error.span = insert.target.span;
        if (!error.value_requirement) {
          return std::unexpected(std::move(error));
        }
        value_error = std::move(error);
        continue;
      }
      column.default_value = std::move(*materialized);
    }
    if (value_error.has_value()) {
      return std::unexpected(std::move(*value_error));
    }
    return {};
  }

  [[nodiscard]] static BindExpected<SqlValue> MaterializeSyntaxConstant(
      const SyntaxTree& tree, ExpressionId id, ConstantSyntaxOrigin origin) {
    compiler_detail::ContinuationStack<ExpressionId> negations;
    std::optional<SqlValue> signed_literal;
    while (true) {
      const auto& payload = tree.expression(id).payload;
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
        continue;
      }
      const auto* unary = std::get_if<UnaryExpression>(&payload);
      if (unary == nullptr ||
          (unary->op != UnaryOperator::kPositive && unary->op != UnaryOperator::kNegative)) {
        break;
      }
      if (unary->op == UnaryOperator::kNegative) {
        const auto* literal = internal::UnaryNumericLiteral(tree, unary->operand);
        if (literal != nullptr &&
            (literal->kind == LiteralKind::kInteger || literal->kind == LiteralKind::kReal)) {
          if (auto validated = ValidateLiteralToken(tree, *literal, true); !validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          auto materialized = MaterializeBoundLiteral(
              {.kind = literal->kind, .token = Utf8View{SpanText(tree, literal->token)}},
              literal->token, true);
          if (!materialized.has_value()) {
            return std::unexpected(std::move(materialized.error()));
          }
          signed_literal.emplace(std::move(*materialized));
          break;
        }
        negations.Push(ExpressionId{id});
      }
      id = unary->operand;
    }
    BindExpected<SqlValue> value = signed_literal.has_value()
                                       ? std::move(*signed_literal)
                                       : MaterializeSyntaxConstantLeaf(tree, id, origin);
    if (!value.has_value()) {
      return std::unexpected(std::move(value.error()));
    }
    if (!negations.empty()) {
      const SqlValue zero = SqlValue::Integer(0);
      while (!negations.empty()) {
        static_cast<void>(negations.Pop());
        SqlValue result;
        SqlValueAccess::Subtract(result, zero, *value);
        value = std::move(result);
      }
    }
    return value;
  }

  [[nodiscard]] static BindExpected<SqlValue> MaterializeSyntaxConstantLeaf(
      const SyntaxTree& tree, ExpressionId id, ConstantSyntaxOrigin origin) {
    const Expression& expression = tree.expression(id);
    if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
        literal != nullptr) {
      const std::string_view token = SpanText(tree, literal->token);
      if (origin == ConstantSyntaxOrigin::Schema && literal->kind == LiteralKind::kNull &&
          IsExactlyTokenKind(token, TokenKind::kVariable)) {
        return SqlValue{};
      }
      BindExpected<void> validated = ValidateLiteralToken(tree, *literal, true);
      if (!validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
      if (literal->kind == LiteralKind::kCurrentDate ||
          literal->kind == LiteralKind::kCurrentTime ||
          literal->kind == LiteralKind::kCurrentTimestamp) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expression.span,
                                           "current-time defaults are not supported"));
      }
      return MaterializeLiteralValue(literal->kind, token, literal->token);
    }
    if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
        identifier != nullptr) {
      if (const auto boolean = internal::DefaultBooleanValue(tree, *identifier);
          boolean.has_value()) {
        return SqlValue::Integer(*boolean ? 1 : 0);
      }
    }
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expression.span,
                                       "default value must be a constant literal"));
  }

  [[nodiscard]] static BindExpected<std::shared_ptr<const SqlValue>> MaterializeConstantDefault(
      const SyntaxTree& tree, ExpressionId id, TypeAffinity affinity, ConstantSyntaxOrigin origin) {
    BindExpected<SqlValue> value = MaterializeSyntaxConstant(tree, id, origin);
    if (!value.has_value()) {
      return std::unexpected(std::move(value.error()));
    }
    return std::make_shared<const SqlValue>(ApplyAffinity(std::move(*value), affinity));
  }

  [[nodiscard]] bool LimitsAreRepresentable() const noexcept {
    constexpr std::size_t maximum = std::numeric_limits<std::uint32_t>::max();
    return options_.maximum_parameters <= maximum && options_.maximum_result_columns <= maximum &&
           options_.maximum_function_arguments <= maximum &&
           options_.maximum_aggregate_terms <= maximum;
  }

  [[nodiscard]] BoundQuery& Query(BoundQueryId id) noexcept {
    return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] const BoundQuery& Query(BoundQueryId id) const noexcept {
    return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] BoundQuery& ActiveQuery() noexcept { return Query(active_query_); }
  [[nodiscard]] const BoundQuery& ActiveQuery() const noexcept { return Query(active_query_); }

  [[nodiscard]] auto CaptureLookup() const noexcept {
    return [this](BoundQueryId id) -> std::optional<std::span<const BoundQueryCapture>> {
      if (id.value() > impl_->nested_queries.size()) {
        return std::nullopt;
      }
      return std::span<const BoundQueryCapture>{Query(id).captures};
    };
  }

  [[nodiscard]] bool OwnsActiveSource(BoundSourceId source) const noexcept {
    return std::ranges::find(source_scope_.states, source, &SourceState::id) !=
           source_scope_.states.end();
  }

  [[nodiscard]] bool OwnsAggregateSource(BoundSourceId source) const noexcept {
    const std::span<const SourceState> sources =
        definition_name_scope_ != nullptr ? definition_name_scope_->sources
                                          : std::span<const SourceState>{source_scope_.states};
    return std::ranges::find(sources, source, &SourceState::id) != sources.end();
  }

  [[nodiscard]] bool OwnsQuerySource(BoundSourceId source) const noexcept {
    return std::ranges::any_of(ActiveCores(), [source](const BoundQueryCore& core) {
      const auto* select = std::get_if<BoundSelectCore>(&core);
      return select != nullptr &&
             std::ranges::find(select->table_sources, source, &BoundTableSource::id) !=
                 select->table_sources.end();
    });
  }

  [[nodiscard]] bool IsQueryAncestor(BoundQueryId ancestor,
                                     BoundQueryId descendant) const noexcept {
    while (descendant != ancestor) {
      const std::optional<BoundQueryId> parent = Query(descendant).parent;
      if (!parent.has_value()) {
        return false;
      }
      descendant = *parent;
    }
    return true;
  }

  [[nodiscard]] static const BoundAggregateContextCapture* FindAggregateContextCapture(
      std::span<const BoundQueryCapture> captures, BoundQueryId owner) noexcept {
    for (const BoundQueryCapture& capture : captures) {
      const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
      if (aggregate != nullptr && aggregate->query == owner) {
        return aggregate;
      }
    }
    return nullptr;
  }

  [[nodiscard]] BindExpected<void> MergeAggregateContextCapture(
      std::vector<BoundQueryCapture>& captures, const BoundAggregateContextCapture& candidate) {
    const auto found = std::ranges::find_if(captures, [&](const BoundQueryCapture& capture) {
      const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
      return aggregate != nullptr && aggregate->query == candidate.query &&
             aggregate->expression == candidate.expression;
    });
    if (found == captures.end()) {
      captures.emplace_back(candidate);
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> NormalizeAggregateContextCaptures() {
    auto& captures = ActiveQuery().captures;
    for (std::size_t index = 0; index < captures.size(); ++index) {
      auto* selected = std::get_if<BoundAggregateContextCapture>(&captures[index]);
      if (selected == nullptr) {
        continue;
      }
      const auto source_anchored = [&](BoundExpressionId expression) -> std::optional<bool> {
        if (expression.value() >= impl_->expressions.size()) {
          return std::nullopt;
        }
        const auto* call = std::get_if<BoundAggregateCallExpression>(
            &impl_->expressions[expression.value()].payload);
        const BoundAggregateInvocation* invocation =
            call == nullptr ? nullptr : AggregateInvocationForExpression(expression, *call);
        return invocation == nullptr ? std::nullopt : std::optional{invocation->source_anchored};
      };
      std::optional<bool> selected_anchored = source_anchored(selected->expression);
      if (!selected_anchored.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                           "aggregate context has no invocation"));
      }
      for (std::size_t candidate_index = index + 1U; candidate_index < captures.size();) {
        const auto* candidate =
            std::get_if<BoundAggregateContextCapture>(&captures[candidate_index]);
        if (candidate == nullptr || candidate->query != selected->query) {
          ++candidate_index;
          continue;
        }
        const std::optional<bool> candidate_anchored = source_anchored(candidate->expression);
        if (!candidate_anchored.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                             "aggregate context has no invocation"));
        }
        if (!*selected_anchored && *candidate_anchored) {
          selected->expression = candidate->expression;
          selected_anchored = true;
        }
        captures.erase(captures.begin() + static_cast<std::ptrdiff_t>(candidate_index));
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> RecordQueryCaptures(BoundExpressionId id) {
    auto visitor = [&](const BoundQueryCapture& dependency) {
      auto& captures = ActiveQuery().captures;
      if (const auto* source = std::get_if<BoundSourceCapture>(&dependency); source != nullptr) {
        if (!OwnsActiveSource(source->identity.source) &&
            FindSourceCapture(std::span{captures}, source->identity) == nullptr) {
          captures.emplace_back(BoundSourceCapture{.identity = source->identity});
        }
      } else if (const auto* context = std::get_if<BoundQueryContextCapture>(&dependency);
                 context != nullptr) {
        const bool recorded = std::ranges::any_of(captures, [context](const auto& capture) {
          const auto* existing = std::get_if<BoundQueryContextCapture>(&capture);
          return existing != nullptr && existing->query == context->query;
        });
        if (context->query != active_query_ && !recorded) {
          captures.emplace_back(*context);
        }
      } else {
        const auto aggregate = std::get<BoundAggregateContextCapture>(dependency);
        if (aggregate.query != active_query_) {
          if (const auto merged = MergeAggregateContextCapture(captures, aggregate);
              !merged.has_value()) {
            return false;
          }
        }
      }
      return true;
    };
    if (!VisitQueryDependencies(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                                BoundSourceDependency::kBinding, visitor)) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "captured expression has invalid query dependencies"));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> RecordOwnerAggregateCaptures(BoundExpressionId id) {
    auto visitor = [&](const BoundQueryCapture& dependency) {
      auto& captures = ActiveQuery().captures;
      if (const auto* source = std::get_if<BoundSourceCapture>(&dependency); source != nullptr) {
        if (!OwnsActiveSource(source->identity.source) &&
            FindSourceCapture(std::span{captures}, source->identity) == nullptr) {
          captures.emplace_back(BoundSourceCapture{.identity = source->identity});
        }
        return true;
      }
      if (const auto* context = std::get_if<BoundQueryContextCapture>(&dependency);
          context != nullptr) {
        if (context->query == active_query_ || IsQueryAncestor(active_query_, context->query)) {
          return true;
        }
        if (!IsQueryAncestor(context->query, active_query_)) {
          return false;
        }
        const bool recorded = std::ranges::any_of(captures, [context](const auto& capture) {
          const auto* existing = std::get_if<BoundQueryContextCapture>(&capture);
          return existing != nullptr && existing->query == context->query;
        });
        if (!recorded) {
          captures.emplace_back(*context);
        }
        return true;
      }
      const auto aggregate = std::get<BoundAggregateContextCapture>(dependency);
      if (aggregate.query == active_query_ || IsQueryAncestor(active_query_, aggregate.query)) {
        return false;
      }
      if (!IsQueryAncestor(aggregate.query, active_query_)) {
        return false;
      }
      if (const auto merged = MergeAggregateContextCapture(captures, aggregate);
          !merged.has_value()) {
        return false;
      }
      return true;
    };
    if (!VisitQueryDependencies(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                                BoundSourceDependency::kBinding, visitor)) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "outer aggregate has invalid query dependencies"));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ReparentExpressionQueries(BoundExpressionId id,
                                                             BoundQueryId previous,
                                                             BoundQueryId owner) {
    struct Frame {
      BoundExpressionId expression;
      std::size_t next_child = 0;
    };
    compiler_detail::ContinuationStack<Frame> pending;
    Frame current{.expression = id};
    while (true) {
      const BoundExpression& expression = impl_->expressions[current.expression.value()];
      if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&expression.payload);
          subquery != nullptr) {
        BoundQuery& query = Query(subquery->query);
        if (query.parent != previous && query.parent != owner) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, expression.span,
                                             "aggregate query has an invalid lexical parent"));
        }
        query.parent = owner;
      } else if (const auto* membership = std::get_if<BoundInExpression>(&expression.payload);
                 membership != nullptr && membership->query.has_value()) {
        BoundQuery& query = Query(*membership->query);
        if (query.parent != previous && query.parent != owner) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, expression.span,
                                             "aggregate query has an invalid lexical parent"));
        }
        query.parent = owner;
      }
      if (const auto child = BoundOrdinaryChild(current.expression, current.next_child);
          child.has_value()) {
        ++current.next_child;
        if (BoundOrdinaryChild(current.expression, current.next_child).has_value()) {
          pending.Push(Frame{current});
        }
        current = Frame{.expression = *child};
      } else if (pending.empty()) {
        return {};
      } else {
        current = pending.Pop();
      }
    }
  }

  [[nodiscard]] BindExpected<void> PrepareOuterAggregateInvocation(
      PendingAggregateInvocation& pending) {
    if (pending.site_query == pending.owner_query) {
      return {};
    }
    if (active_query_ != pending.owner_query || active_core_ != pending.owner_core) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "outer aggregate finalized under the wrong owner"));
    }
    const auto prepare = [&](BoundExpressionId id) -> BindExpected<void> {
      if (auto reparented = ReparentExpressionQueries(id, pending.site_query, pending.owner_query);
          !reparented.has_value()) {
        return reparented;
      }
      return RecordOwnerAggregateCaptures(id);
    };
    for (const BoundExpressionId argument : pending.invocation.arguments) {
      if (auto prepared = prepare(argument); !prepared.has_value()) {
        return prepared;
      }
    }
    for (const BoundOrderingTerm& term : pending.invocation.order_by) {
      if (auto prepared = prepare(term.expression); !prepared.has_value()) {
        return prepared;
      }
    }
    if (pending.invocation.filter.has_value()) {
      return prepare(*pending.invocation.filter);
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> FinalizeQueryCaptures() {
    if (auto normalized = NormalizeAggregateContextCaptures(); !normalized.has_value()) {
      return normalized;
    }
    if (ActiveQuery().captures.empty()) {
      return {};
    }
    auto visitor = [&](const BoundSourceLeafIdentity& identity,
                       std::optional<BoundExpressionId> value) {
      if (OwnsQuerySource(identity.source)) {
        return true;
      }
      auto& captures = ActiveQuery().captures;
      auto* capture = FindSourceCapture(std::span{captures}, identity);
      if (capture == nullptr || !value.has_value()) {
        return false;
      }
      if (!capture->value.has_value()) {
        capture->value = *value;
      }
      return true;
    };
    bool valid = true;
    const auto consume = [&](BoundExpressionId id) {
      valid = valid && VisitSourceLeaves(impl_->expressions, impl_->source_columns, id,
                                         CaptureLookup(), BoundSourceDependency::kValue, visitor);
    };
    const BoundQuery& query = ActiveQuery();
    if (query.recursive != nullptr) {
      const BoundQueryId base_id = query.recursive->base_query;
      const BoundQueryId step_id = query.recursive->step_query;
      const std::optional<BoundLimit> limit = query.recursive->limit;
      const auto consume_child = [&](BoundQueryId child_id) {
        for (const BoundQueryCapture& capture : Query(child_id).captures) {
          const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
          if (leaf != nullptr && leaf->value.has_value()) {
            valid = valid && visitor(leaf->identity, leaf->value);
          }
        }
      };
      consume_child(base_id);
      consume_child(step_id);
      if (limit.has_value()) {
        consume(limit->limit);
        if (limit->offset.has_value()) {
          consume(*limit->offset);
        }
      }
      if (!valid) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                           "query value has invalid capture ownership"));
      }
      return {};
    }
    const bool needs_values = BoundQueryRequiresResultValues(query, impl_->expressions);
    const auto cores = ActiveCores();
    for (const BoundQueryCore& core : cores) {
      if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
        for (const BoundTableSource& source : select->table_sources) {
          if (const auto subquery_id = source.subquery; subquery_id.has_value()) {
            const BoundQuery& subquery = Query(*subquery_id);
            for (const BoundQueryCapture& capture : subquery.captures) {
              const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
              if (leaf != nullptr && leaf->value.has_value()) {
                valid = valid && visitor(leaf->identity, leaf->value);
              }
            }
          }
          if (const auto on = source.on; on.has_value()) {
            consume(*on);
          }
        }
        if (select->where.has_value()) {
          consume(*select->where);
        }
        if (needs_values) {
          for (const BoundResultColumn& result : select->result_columns) {
            consume(result.expression);
          }
        }
        if (select->aggregate.has_value()) {
          const BoundAggregateProgram& aggregate = *select->aggregate;
          for (const BoundGroupingTerm& group : aggregate.group_by) {
            consume(group.expression);
          }
          if (const auto having = aggregate.having; having.has_value()) {
            consume(*having);
          }
          for (const BoundAggregateInvocationId id : aggregate.invocations) {
            const BoundAggregateInvocation& invocation = impl_->aggregate_invocations[id.value()];
            for (const BoundExpressionId argument : invocation.arguments) {
              consume(argument);
            }
            if (invocation.filter.has_value()) {
              consume(*invocation.filter);
            }
            if (impl_->aggregate_functions[invocation.function.value()].extremum ==
                BoundAggregateExtremumKind::kNone) {
              for (const BoundOrderingTerm& term : invocation.order_by) {
                consume(term.expression);
              }
            }
          }
        }
      } else if (needs_values) {
        const auto& values = std::get<BoundValuesCore>(core);
        const std::size_t row_count =
            BoundValuesGenerateOnlyFirstRow(query, values.schedule, values.chunks)
                ? 1U
                : values.rows.size();
        for (std::size_t row = 0; row < row_count; ++row) {
          for (const BoundExpressionId value : values.rows[row]) {
            consume(value);
          }
        }
      }
    }
    const auto* single_select =
        cores.size() == 1U ? std::get_if<BoundSelectCore>(&cores.front()) : nullptr;
    const bool elides_order_keys = single_select != nullptr &&
                                   single_select->aggregate.has_value() &&
                                   single_select->aggregate->group_by.empty();
    if (!elides_order_keys) {
      for (const BoundOrderingTerm& term : query.order_by) {
        consume(term.expression);
      }
    }
    if (query.limit.has_value()) {
      consume(query.limit->limit);
      if (query.limit->offset.has_value()) {
        consume(*query.limit->offset);
      }
    }
    if (!valid) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "query value has invalid capture ownership"));
    }
    return {};
  }

  [[nodiscard]] std::span<const BoundQueryCore> ActiveCores() const noexcept {
    const BoundQuery& query = ActiveQuery();
    return std::span<const BoundQueryCore>{impl_->query_cores}.subspan(query.core_begin,
                                                                       query.core_count);
  }

  [[nodiscard]] ValuesTypeInfoRange& ActiveValuesTypeInfoRange() noexcept {
    return values_type_info_scope_
        .clauses[static_cast<std::size_t>(values_type_info_scope_.clause)];
  }

  void AppendValuesTypeInfoRange(ValuesTypeInfoRange& target, ValuesTypeInfoRange added) noexcept {
    if (added.first == kNoValuesTypeInfoWork) {
      return;
    }
    assert(added.first < values_type_info_work_.size());
    assert(added.last < values_type_info_work_.size());
    if (target.first == kNoValuesTypeInfoWork) {
      target = added;
      return;
    }
    assert(target.last < values_type_info_work_.size());
    assert(values_type_info_work_[target.last].next == kNoValuesTypeInfoWork);
    values_type_info_work_[target.last].next = added.first;
    target.last = added.last;
  }

  void FinishValuesTypeInfoCore() noexcept {
    ValuesTypeInfoRange current;
    for (ValuesTypeInfoRange& clause : values_type_info_scope_.clauses) {
      AppendValuesTypeInfoRange(current, clause);
      clause = {};
    }
    AppendValuesTypeInfoRange(current, values_type_info_scope_.completed_cores);
    values_type_info_scope_.completed_cores = current;
  }

  [[nodiscard]] BindExpected<void> RecordValuesTypeInfoSource(std::size_t construction,
                                                              std::size_t chunk, SourceSpan span) {
    if (!record_values_type_info_) {
      return {};
    }
    if (values_type_info_work_.size() == values_type_info_work_.max_size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "VALUES source type work count overflow"));
    }
    const std::size_t index = values_type_info_work_.size();
    values_type_info_work_.push_back(
        ValuesTypeInfoWork{.construction = construction, .chunk = chunk});
    AppendValuesTypeInfoRange(ActiveValuesTypeInfoRange(),
                              ValuesTypeInfoRange{.first = index, .last = index});
    return {};
  }

  [[nodiscard]] ValuesTypeInfoRange ValuesTypeInfoSince(std::size_t previous_tail) const noexcept {
    const ValuesTypeInfoRange& range =
        values_type_info_scope_.clauses[static_cast<std::size_t>(ValuesTypeInfoClause::Result)];
    if (range.last == previous_tail) {
      return {};
    }
    assert(previous_tail == kNoValuesTypeInfoWork || previous_tail < values_type_info_work_.size());
    return ValuesTypeInfoRange{
        .first = previous_tail == kNoValuesTypeInfoWork
                     ? range.first
                     : values_type_info_work_[previous_tail].next,
        .last = range.last,
    };
  }

  [[nodiscard]] BindExpected<void> ReplayValuesTypeInfo(ValuesTypeInfoRange source,
                                                        SourceSpan span) {
    if (!record_values_type_info_ || source.first == kNoValuesTypeInfoWork) {
      return {};
    }
    const std::size_t original_size = values_type_info_work_.size();
    std::size_t index = source.first;
    if (source.last >= original_size) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "result source type range is invalid"));
    }
    for (std::size_t visited = 0; visited < original_size; ++visited) {
      if (index >= original_size) {
        break;
      }
      const ValuesTypeInfoWork work = values_type_info_work_[index];
      if (auto recorded = RecordValuesTypeInfoSource(work.construction, work.chunk, span);
          !recorded.has_value()) {
        return recorded;
      }
      if (index == source.last) {
        return {};
      }
      index = work.next;
    }
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "result source type range does not reach its tail"));
  }

  [[nodiscard]] BindExpected<void> RequireValuesSourceTypes(ValuesTypeInfoRange range) {
    std::optional<BindError> last_error;
    std::size_t index = range.first;
    std::size_t visited = 0;
    std::size_t last = kNoValuesTypeInfoWork;
    while (index != kNoValuesTypeInfoWork) {
      if (index >= values_type_info_work_.size() || visited++ >= values_type_info_work_.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                           "VALUES source type work is invalid"));
      }
      const ValuesTypeInfoWork& work = values_type_info_work_[index];
      if (work.construction >= values_constructions_.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                           "VALUES source type owner is invalid"));
      }
      const NativeValuesConstruction& construction = values_constructions_[work.construction];
      if (construction.syntax == nullptr || work.chunk >= construction.chunks.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                           "VALUES source type chunk is invalid"));
      }
      const BoundValuesChunk& chunk = construction.chunks[work.chunk];
      if (chunk.schedule != BoundValuesEvaluationSchedule::kProducerEager ||
          chunk.row_begin >= construction.syntax->rows.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                           construction.syntax->span,
                                           "VALUES source type row is invalid"));
      }
      for (const ExpressionId syntax : construction.syntax->rows[chunk.row_begin]) {
        if (syntax.value >= syntax_normalization_.size()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                             construction.syntax->span,
                                             "VALUES source type syntax is invalid"));
        }
        const auto cached = syntax_normalization_[syntax.value].construction_binding;
        if (!cached.has_value() || cached->value() >= impl_->expressions.size()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                             construction.syntax->span,
                                             "VALUES source type binding is invalid"));
        }
        const BoundExpression& expression = impl_->expressions[cached->value()];
        if (expression.properties.collation.has_value()) {
          auto required =
              RequireRegisteredCollation(*expression.properties.collation, expression.span);
          if (!required.has_value()) {
            if (required.error().code != BindErrorCode::kNoSuchCollation) {
              return required;
            }
            last_error = std::move(required.error());
          }
        }
      }
      last = index;
      index = work.next;
    }
    if (last != range.last) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "VALUES source type range does not reach its tail"));
    }
    return last_error.has_value() ? BindExpected<void>{std::unexpected(std::move(*last_error))}
                                  : BindExpected<void>{};
  }

  struct ScopedCteRestore {
    std::optional<std::size_t>& active;
    std::optional<std::size_t> previous;
    ~ScopedCteRestore() { active = previous; }
  };

  [[nodiscard]] const ActiveCteEntry& CteEntry(CteRef ref) const noexcept {
    assert(ref.scope_id < cte_scopes_.size());
    assert(ref.entry_index < cte_scopes_[ref.scope_id].entries.size());
    return cte_scopes_[ref.scope_id].entries[ref.entry_index];
  }

  [[nodiscard]] std::optional<CteRef> LookupCte(std::string_view name) const noexcept {
    std::optional<std::size_t> scope = active_cte_scope_;
    while (scope.has_value()) {
      const ActiveCteScope& current = cte_scopes_[*scope];
      for (std::size_t index = 0; index < current.entries.size(); ++index) {
        if (NamesEqual(current.entries[index].name, name)) {
          return CteRef{.scope_id = *scope, .entry_index = index};
        }
      }
      scope = current.parent;
    }
    return std::nullopt;
  }

  [[nodiscard]] bool IsExpandingCte(SelectQueryId query) const noexcept {
    return std::ranges::find(expanding_ctes_, query) != expanding_ctes_.end();
  }

  [[nodiscard]] BindExpected<std::size_t> CountRecursiveSelfReferences(
      const SelectStatement& query, std::string_view name) const {
    if (query.compounds.empty()) {
      return 0U;
    }
    const CompoundTerm& last = query.compounds.back();
    if (last.operation != CompoundOperator::kUnion &&
        last.operation != CompoundOperator::kUnionAll) {
      return 0U;
    }
    const auto* step = std::get_if<SelectCore>(&last.core);
    if (step == nullptr) {
      return 0U;
    }
    std::size_t count = 0U;
    for (const TableSource& source : step->from) {
      if (source.subquery.has_value()) {
        continue;
      }
      auto parts = NameParts(source.name);
      if (!parts.has_value()) {
        return std::unexpected(std::move(parts.error()));
      }
      if (parts->size() == 1U && NamesEqual(parts->front(), name)) {
        ++count;
      }
    }
    return count;
  }

  [[nodiscard]] BindExpected<std::size_t> PushCteScope(const WithClause& with) {
    const std::size_t scope_id = cte_scopes_.size();
    ActiveCteScope scope{.parent = active_cte_scope_};
    scope.entries.reserve(with.expressions.size());
    for (const CommonTableExpression& cte : with.expressions) {
      auto name = Dequote(cte.name);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      for (const ActiveCteEntry& existing : scope.entries) {
        if (NamesEqual(existing.name, *name)) {
          return std::unexpected(BinderError(BindErrorCode::kTableAlreadyExists, cte.name,
                                             "duplicate WITH table name: " + *name));
        }
      }
      std::vector<std::string> explicit_columns;
      explicit_columns.reserve(cte.columns.size());
      for (const SourceSpan column : cte.columns) {
        auto decoded = Dequote(column);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        explicit_columns.push_back(std::move(*decoded));
      }
      DeduplicateDerivedColumnNames(explicit_columns);
      auto recursive_refs = CountRecursiveSelfReferences(tree_.select_query(cte.query), *name);
      if (!recursive_refs.has_value()) {
        return std::unexpected(std::move(recursive_refs.error()));
      }
      scope.entries.push_back(ActiveCteEntry{
          .name = std::move(*name),
          .explicit_columns = std::move(explicit_columns),
          .query = cte.query,
          .span = cte.span,
          .scope_id = scope_id,
          .recursive_ref_count = *recursive_refs,
      });
    }
    cte_scopes_.push_back(std::move(scope));
    active_cte_scope_ = scope_id;
    return scope_id;
  }

  struct PreparedQueryCteState {
    std::optional<std::size_t> previous_cte_scope{};
    std::optional<std::size_t> previous_recursive_table{};
    std::optional<CteRef> cte{};
    bool pushed_expanding = false;
    bool recursive_step_pending = false;
  };

  struct SourceQueryPreparation {
    const SelectStatement* syntax;
    PreparedQuerySources* prepared;
    std::size_t next_core = 0;
    std::size_t next_child = 0;
    std::optional<CteRef> cte{};
    bool entered = false;
    bool converted = false;
    bool wrapper_started = false;
    bool has_cte_state = false;
  };

  struct SourceCorePreparation {
    const QueryCore* syntax;
    PreparedSelectCore* prepared;
    const SelectStatement* tail = nullptr;
    const NativeValuesConstruction* values = nullptr;
    std::size_t next_from_subquery = 0;
    std::size_t next_chunk = 0;
    std::size_t next_child = 0;
    bool entered = false;
    bool omit_group = false;
    bool chunk_entered = false;
    bool allow_recursive_from = false;
  };

  struct SourceExpressionPreparation {
    ExpressionId syntax;
    std::size_t next_child = 0;
  };

  struct SourceRowPreparation {
    std::span<const ExpressionId> expressions;
    std::size_t next_child = 0;
  };

  using SourcePreparationFrame = std::variant<SourceQueryPreparation, SourceCorePreparation,
                                              SourceExpressionPreparation, SourceRowPreparation>;
  using SourcePreparationStep = BindExpected<std::optional<SourcePreparationFrame>>;

  [[nodiscard]] static const QueryCore& SyntaxQueryCore(const SelectStatement& query,
                                                        std::size_t index) noexcept {
    return index == 0U ? query.first : query.compounds[index - 1U].core;
  }

  [[nodiscard]] std::optional<ExpressionId> SourceExpressionChild(ExpressionId id,
                                                                  std::size_t index) const {
    const auto* function = std::get_if<FunctionCallExpression>(&tree_.expression(id).payload);
    if (function == nullptr) {
      return SyntaxHeightChild(id, index);
    }
    const std::size_t order_count = function->arguments.empty() || HasWildcardArgument(*function)
                                        ? 0U
                                        : function->order_by.size();
    if (index < order_count) {
      return function->order_by[index].expression;
    }
    index -= order_count;
    if (index < function->arguments.size()) {
      return function->arguments[index];
    }
    return index == function->arguments.size() ? function->filter : std::nullopt;
  }

  [[nodiscard]] bool SyntaxHasConstructionCollation(ExpressionId id) const {
    if (!syntax_normalization_.empty()) {
      return syntax_normalization_[id.value].explicit_collation.has_value();
    }
    compiler_detail::ContinuationStack<SourceExpressionPreparation> pending;
    SourceExpressionPreparation current{.syntax = id};
    while (true) {
      const auto& payload = tree_.expression(current.syntax).payload;
      if (std::holds_alternative<CollateExpression>(payload)) {
        return true;
      }
      std::optional<ExpressionId> child;
      if (const auto* function = std::get_if<FunctionCallExpression>(&payload);
          function != nullptr) {
        if (current.next_child < function->arguments.size()) {
          child = function->arguments[current.next_child];
        }
      } else {
        child = SyntaxHeightChild(current.syntax, current.next_child);
      }
      if (child.has_value()) {
        ++current.next_child;
        pending.Push(SourceExpressionPreparation{current});
        current = SourceExpressionPreparation{.syntax = *child};
        continue;
      }
      if (pending.empty()) {
        return false;
      }
      current = pending.Pop();
    }
  }

  [[nodiscard]] bool SourceCompoundIsConverted(const SelectStatement& query) const {
    return std::ranges::any_of(query.compounds,
                               [](const CompoundTerm& term) {
                                 return term.operation != CompoundOperator::kUnionAll;
                               }) &&
           std::ranges::any_of(query.order_by, [this](const OrderingTerm& term) {
             return SyntaxHasConstructionCollation(term.expression);
           });
  }

  [[nodiscard]] static std::optional<ExpressionId> SourceGroupChild(const SelectCore& core,
                                                                    std::size_t index) noexcept {
    if (index < core.group_by.size()) {
      return core.group_by[index];
    }
    return index == core.group_by.size() ? core.having : std::nullopt;
  }

  [[nodiscard]] static std::optional<ExpressionId> SourceQueryTailChild(
      const SelectStatement& query, bool moved_group, std::size_t index) noexcept {
    if (moved_group) {
      const auto* core = std::get_if<SelectCore>(&SyntaxQueryCore(query, query.compounds.size()));
      if (core != nullptr) {
        const std::size_t count = core->group_by.size() + (core->having.has_value() ? 1U : 0U);
        if (index < count) {
          return SourceGroupChild(*core, index);
        }
        index -= count;
      }
    }
    if (index < query.order_by.size()) {
      return query.order_by[index].expression;
    }
    index -= query.order_by.size();
    if (query.limit.has_value()) {
      if (index == 0U) {
        return query.limit->limit;
      }
      if (index == 1U) {
        return query.limit->offset;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] static std::optional<ExpressionId> SourceCoreChild(const SelectCore& core,
                                                                   bool omit_group,
                                                                   const SelectStatement* tail,
                                                                   std::size_t index) noexcept {
    if (index < core.result_columns.size()) {
      return core.result_columns[index].expression;
    }
    index -= core.result_columns.size();
    if (core.where.has_value()) {
      if (index == 0U) {
        return core.where;
      }
      --index;
    }
    for (std::size_t source = 1; source < core.from.size(); ++source) {
      if (core.from[source].on.has_value()) {
        if (index == 0U) {
          return core.from[source].on;
        }
        --index;
      }
    }
    if (!omit_group) {
      const std::size_t count = core.group_by.size() + (core.having.has_value() ? 1U : 0U);
      if (index < count) {
        return SourceGroupChild(core, index);
      }
      index -= count;
    }
    return tail != nullptr ? SourceQueryTailChild(*tail, false, index) : std::nullopt;
  }

  [[nodiscard]] RecursiveWorkingTableState* ActiveRecursiveTable() noexcept {
    return active_recursive_table_.has_value() ? &recursive_tables_[*active_recursive_table_]
                                               : nullptr;
  }

  [[nodiscard]] const RecursiveWorkingTableState* ActiveRecursiveTable() const noexcept {
    return active_recursive_table_.has_value() ? &recursive_tables_[*active_recursive_table_]
                                               : nullptr;
  }

  [[nodiscard]] SourcePreparationStep AdvanceSourcePreparation(
      SourceQueryPreparation& frame, std::optional<BindError>& pending_error) {
    if (!frame.entered) {
      if (frame.prepared->expanded) {
        return std::nullopt;
      }
      bool recursive_cte = false;
      const bool needs_cte_state = frame.cte.has_value() || frame.syntax->with_clause.has_value() ||
                                   active_recursive_table_.has_value();
      if (needs_cte_state) {
        PreparedQueryCteState state{
            .previous_cte_scope = active_cte_scope_,
            .previous_recursive_table = active_recursive_table_,
            .cte = frame.cte,
        };
        active_recursive_table_.reset();
        if (frame.cte.has_value()) {
          const ActiveCteEntry& entry = CteEntry(*frame.cte);
          active_cte_scope_ = entry.scope_id;
          expanding_ctes_.push_back(entry.query);
          state.pushed_expanding = true;
          recursive_cte = entry.recursive_ref_count == 1U;
          state.recursive_step_pending = recursive_cte;
        }
        if (frame.syntax->with_clause.has_value()) {
          auto pushed = PushCteScope(*frame.syntax->with_clause);
          if (!pushed.has_value()) {
            return std::unexpected(std::move(pushed.error()));
          }
        }
        prep_cte_stack_.push_back(state);
        frame.has_cte_state = true;
      }
      frame.prepared->compounds.resize(frame.syntax->compounds.size());
      if (recursive_cte) {
        frame.next_core = frame.syntax->compounds.size();
        frame.converted = false;
      } else {
        frame.next_core = frame.syntax->compounds.size() + 1U;
        frame.converted = SourceCompoundIsConverted(*frame.syntax);
      }
      frame.entered = true;
    }
    const bool recursive_pending = frame.has_cte_state && !prep_cte_stack_.empty() &&
                                   prep_cte_stack_.back().recursive_step_pending;
    if (frame.next_core != 0U) {
      const std::size_t index = --frame.next_core;
      const bool rightmost = !recursive_pending && index == frame.syntax->compounds.size();
      return std::optional<SourcePreparationFrame>{SourceCorePreparation{
          .syntax = &SyntaxQueryCore(*frame.syntax, index),
          .prepared = &frame.prepared->core(index),
          .tail = rightmost && !frame.converted ? frame.syntax : nullptr,
          .omit_group = rightmost && frame.converted,
      }};
    }
    if (recursive_pending) {
      prep_cte_stack_.back().recursive_step_pending = false;
      if (pending_error.has_value()) {
        return std::unexpected(std::move(*pending_error));
      }
      if (!frame.cte.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, frame.syntax->span,
                                           "recursive CTE preparation frame has no CTE reference"));
      }
      const CteRef cte_ref = *frame.cte;
      const ActiveCteEntry& entry = CteEntry(cte_ref);
      auto base_columns = PrepareDerivedTableColumns(entry.query);
      if (!base_columns.has_value()) {
        return std::unexpected(std::move(base_columns.error()));
      }
      std::vector<std::string> working_columns;
      if (!entry.explicit_columns.empty()) {
        if (entry.explicit_columns.size() != base_columns->size()) {
          return std::unexpected(BinderError(
              BindErrorCode::kColumnCountMismatch, entry.span,
              "table " + entry.name + " has " + std::to_string(base_columns->size()) +
                  " values for " + std::to_string(entry.explicit_columns.size()) + " columns"));
        }
        working_columns = entry.explicit_columns;
      } else {
        working_columns = std::move(*base_columns);
      }
      active_recursive_table_ = recursive_tables_.size();
      recursive_tables_.push_back(RecursiveWorkingTableState{
          .cte = cte_ref,
          .column_names = std::move(working_columns),
          .direct_from_allowed = false,
      });
      return std::optional<SourcePreparationFrame>{SourceCorePreparation{
          .syntax = &frame.syntax->compounds.back().core,
          .prepared = &frame.prepared->compounds.back(),
          .tail = frame.syntax,
          .omit_group = false,
          .allow_recursive_from = true,
      }};
    }
    if (frame.converted) {
      if (!frame.wrapper_started) {
        if (pending_error.has_value()) {
          return std::unexpected(std::move(*pending_error));
        }
        frame.wrapper_started = true;
      }
      if (const auto child = SourceQueryTailChild(*frame.syntax, true, frame.next_child);
          child.has_value()) {
        ++frame.next_child;
        return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
      }
    }
    if (frame.has_cte_state) {
      const PreparedQueryCteState state = prep_cte_stack_.back();
      prep_cte_stack_.pop_back();
      active_recursive_table_ = state.previous_recursive_table;
      if (state.pushed_expanding) {
        expanding_ctes_.pop_back();
      }
      active_cte_scope_ = state.previous_cte_scope;
      frame.has_cte_state = false;
    }
    frame.prepared->expanded = true;
    return std::nullopt;
  }

  [[nodiscard]] SourcePreparationStep AdvanceSourcePreparation(
      SourceCorePreparation& frame, std::optional<BindError>& pending_error) {
    if (const auto* select = std::get_if<SelectCore>(frame.syntax); select != nullptr) {
      if (!frame.entered) {
        while (frame.next_from_subquery < select->from.size()) {
          const TableSource& source = select->from[frame.next_from_subquery++];
          if (source.subquery.has_value()) {
            return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
                .syntax = &tree_.select_query(*source.subquery),
                .prepared = &query_source_preparations_[source.subquery->value],
            }};
          }
          auto parts = NameParts(source.name);
          if (!parts.has_value()) {
            return std::unexpected(std::move(parts.error()));
          }
          if (parts->size() == 1U) {
            const RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
            if (frame.allow_recursive_from && active_rec != nullptr &&
                NamesEqual(parts->front(), CteEntry(active_rec->cte).name)) {
              continue;
            }
            if (const auto cte_ref = LookupCte(parts->front()); cte_ref.has_value()) {
              const ActiveCteEntry& entry = CteEntry(*cte_ref);
              if (IsExpandingCte(entry.query)) {
                const bool multiple_recursive =
                    active_rec != nullptr && active_rec->cte == *cte_ref;
                return std::unexpected(
                    BinderError(BindErrorCode::kUnsupportedFeature, source.name.span,
                                (multiple_recursive ? "multiple recursive references: "
                                                    : "circular reference: ") +
                                    entry.name));
              }
              if (entry.recursive_ref_count > 1U) {
                return std::unexpected(
                    BinderError(BindErrorCode::kUnsupportedFeature, source.name.span,
                                "multiple references to recursive table: " + entry.name));
              }
              if (!query_source_preparations_[entry.query.value].expanded) {
                return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
                    .syntax = &tree_.select_query(entry.query),
                    .prepared = &query_source_preparations_[entry.query.value],
                    .cte = cte_ref,
                }};
              }
            }
          }
        }
        struct RestoreDirectFrom {
          StatementBinder& binder;
          bool active;
          ~RestoreDirectFrom() {
            if (active) {
              if (auto* table = binder.ActiveRecursiveTable(); table != nullptr) {
                table->direct_from_allowed = false;
              }
            }
          }
        };
        const RestoreDirectFrom restore_direct{
            .binder = *this,
            .active = frame.allow_recursive_from && ActiveRecursiveTable() != nullptr,
        };
        if (restore_direct.active) {
          ActiveRecursiveTable()->direct_from_allowed = true;
        }
        if (auto prepared = PrepareSelectCoreSources(*select, *frame.prepared, pending_error);
            !prepared.has_value()) {
          return std::unexpected(std::move(prepared.error()));
        }
        frame.entered = true;
      }
      if (const auto child =
              SourceCoreChild(*select, frame.omit_group, frame.tail, frame.next_child);
          child.has_value()) {
        ++frame.next_child;
        return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
      }
      return std::nullopt;
    }

    const auto& values = std::get<ValuesCore>(*frame.syntax);
    if (!frame.entered) {
      if (values.rows.size() > 1U) {
        const auto found =
            std::ranges::find(values_constructions_, &values, &NativeValuesConstruction::syntax);
        if (found == values_constructions_.end() || found->chunks.empty()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, values.span,
                                             "VALUES source preparation schedule is missing"));
        }
        frame.values = &*found;
      }
      frame.next_chunk = frame.values != nullptr ? frame.values->chunks.size() : 1U;
      frame.prepared->column_count = values.rows.front().size();
      frame.entered = true;
    }
    while (frame.next_chunk != 0U) {
      const BoundValuesChunk* chunk =
          frame.values != nullptr ? &frame.values->chunks[frame.next_chunk - 1U] : nullptr;
      const auto& row = values.rows[chunk != nullptr ? chunk->row_begin : 0U];
      if (!frame.chunk_entered) {
        if (pending_error.has_value()) {
          return std::unexpected(std::move(*pending_error));
        }
        if (row.size() > options_.maximum_result_columns) {
          return std::unexpected(BinderError(BindErrorCode::kResultColumnLimitExceeded, values.span,
                                             "too many columns in result set"));
        }
        frame.chunk_entered = true;
      }
      const std::size_t expressions =
          chunk != nullptr && chunk->schedule == BoundValuesEvaluationSchedule::kProducerEager
              ? 0U
              : row.size();
      if (frame.next_child < expressions) {
        return std::optional<SourcePreparationFrame>{
            SourceExpressionPreparation{.syntax = row[frame.next_child++]}};
      }
      const bool rightmost =
          frame.next_chunk == (frame.values != nullptr ? frame.values->chunks.size() : 1U);
      if (rightmost && frame.tail != nullptr) {
        if (const auto child =
                SourceQueryTailChild(*frame.tail, false, frame.next_child - expressions);
            child.has_value()) {
          ++frame.next_child;
          return std::optional<SourcePreparationFrame>{
              SourceExpressionPreparation{.syntax = *child}};
        }
      }
      --frame.next_chunk;
      frame.next_child = 0;
      frame.chunk_entered = false;
    }
    return std::nullopt;
  }

  [[nodiscard]] SourcePreparationStep AdvanceSourcePreparation(SourceExpressionPreparation& frame,
                                                               std::optional<BindError>&) {
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[frame.syntax.value].constant != ParserConstant::None) {
      return std::nullopt;
    }
    const auto* query = std::get_if<SubqueryExpression>(&tree_.expression(frame.syntax).payload);
    if (query != nullptr) {
      if (frame.next_child != 0U) {
        return std::nullopt;
      }
      ++frame.next_child;
      return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
          .syntax = &tree_.select_query(query->query),
          .prepared = &query_source_preparations_[query->query.value],
      }};
    }
    if (const auto child = SourceExpressionChild(frame.syntax, frame.next_child);
        child.has_value()) {
      ++frame.next_child;
      return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
    }
    return std::nullopt;
  }

  [[nodiscard]] static SourcePreparationStep AdvanceSourcePreparation(SourceRowPreparation& frame,
                                                                      std::optional<BindError>&) {
    if (frame.next_child == frame.expressions.size()) {
      return std::nullopt;
    }
    return std::optional<SourcePreparationFrame>{
        SourceExpressionPreparation{.syntax = frame.expressions[frame.next_child++]}};
  }

  [[nodiscard]] BindExpected<void> PrepareSources(SourcePreparationFrame current) {
    struct RestorePreparationCteState {
      StatementBinder& binder;
      std::optional<std::size_t> saved_scope;
      std::size_t saved_expanding;
      std::size_t saved_prep_stack;
      std::optional<std::size_t> saved_recursive;
      ~RestorePreparationCteState() {
        binder.active_cte_scope_ = saved_scope;
        while (binder.expanding_ctes_.size() > saved_expanding) {
          binder.expanding_ctes_.pop_back();
        }
        while (binder.prep_cte_stack_.size() > saved_prep_stack) {
          binder.prep_cte_stack_.pop_back();
        }
        binder.active_recursive_table_ = saved_recursive;
      }
    };
    const RestorePreparationCteState restore{
        .binder = *this,
        .saved_scope = active_cte_scope_,
        .saved_expanding = expanding_ctes_.size(),
        .saved_prep_stack = prep_cte_stack_.size(),
        .saved_recursive = active_recursive_table_,
    };
    compiler_detail::ContinuationStack<SourcePreparationFrame> pending;
    std::optional<BindError> pending_error;
    while (true) {
      auto next = std::visit(
          [this, &pending_error](auto& frame) {
            return this->AdvanceSourcePreparation(frame, pending_error);
          },
          current);
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
      if (next->has_value()) {
        pending.Push(SourcePreparationFrame{current});
        current = **next;
        continue;
      }
      if (pending.empty()) {
        return pending_error.has_value()
                   ? BindExpected<void>{std::unexpected(std::move(*pending_error))}
                   : BindExpected<void>{};
      }
      current = pending.Pop();
    }
  }

  [[nodiscard]] BindExpected<void> BindQueryWithWithClause(const SelectStatement& select,
                                                           PreparedQuerySources& prepared) {
    if (!select.with_clause.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, select.span,
                                         "expected WITH clause on query"));
    }
    const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
    if (auto pushed = PushCteScope(*select.with_clause); !pushed.has_value()) {
      return std::unexpected(std::move(pushed.error()));
    }
    return select.limit.has_value() && !validating_expression_values_
               ? BindQuery<true>(select, prepared)
               : BindQuery<false>(select, prepared);
  }

  [[nodiscard]] BindExpected<void> BindQueryWithSourceTypeInfo(
      const SelectStatement& select, bool name_root,
      std::optional<SelectQueryId> syntax_query = std::nullopt) {
    PreparedQuerySources& prepared = syntax_query.has_value()
                                         ? query_source_preparations_[syntax_query->value]
                                         : root_source_preparation_;
    if (!prepared.expanded) {
      if (auto expanded =
              PrepareSources(SourceQueryPreparation{.syntax = &select, .prepared = &prepared});
          !expanded.has_value()) {
        return expanded;
      }
    }
    const auto bind_query = select.with_clause.has_value()
                                ? &StatementBinder::BindQueryWithWithClause
                                : (select.limit.has_value() && !validating_expression_values_
                                       ? &StatementBinder::BindQuery<true>
                                       : &StatementBinder::BindQuery<false>);
    if (values_constructions_.empty()) {
      return (this->*bind_query)(select, prepared);
    }
    ValuesTypeInfoScope saved = std::exchange(values_type_info_scope_, {});
    struct RestoreValuesTypeInfo {
      StatementBinder& binder;
      ValuesTypeInfoScope& saved;
      std::size_t work_begin;
      bool retain_work = false;
      ~RestoreValuesTypeInfo() {
        binder.values_type_info_scope_ = saved;
        if (!retain_work) {
          while (binder.values_type_info_work_.size() > work_begin) {
            binder.values_type_info_work_.pop_back();
          }
        }
      }
    };
    RestoreValuesTypeInfo restore{
        .binder = *this,
        .saved = saved,
        .work_begin = values_type_info_work_.size(),
    };
    if (auto bound = (this->*bind_query)(select, prepared); !bound.has_value()) {
      return bound;
    }
    FinishValuesTypeInfoCore();
    const ValuesTypeInfoRange completed = values_type_info_scope_.completed_cores;
    if (name_root) {
      return RequireValuesSourceTypes(completed);
    }
    AppendValuesTypeInfoRange(saved.clauses[static_cast<std::size_t>(saved.clause)], completed);
    restore.retain_work = true;
    return {};
  }

  template <bool bind_limit_names>
  [[nodiscard]] BindExpected<void> BindQuery(const SelectStatement& select,
                                             PreparedQuerySources& prepared) {
    if constexpr (!bind_limit_names) {
      if (!HasOrdinaryNameError()) {
        if (auto widths = ValidateSyntacticCompoundWidths(select); !widths.has_value()) {
          return widths;
        }
      }
    }
    const std::size_t begin = impl_->query_cores.size();
    const std::size_t count = select.compounds.size() + 1U;
    ActiveQuery().core_begin = begin;
    ActiveQuery().core_count = count;
    ActiveQuery().compound_operators.reserve(select.compounds.size());
    impl_->query_cores.resize(begin + count);
    core_metadata_.resize(begin + count);
    active_core_ = begin;

    [[maybe_unused]] std::conditional_t<bind_limit_names, ValuesTypeInfoRange, const std::monostate>
        limit_type_info{};
    if constexpr (bind_limit_names) {
      if (auto limit = BindLimitNames(select.limit); !limit.has_value()) {
        return limit;
      }
      limit_type_info = std::exchange(ActiveValuesTypeInfoRange(), {});
      if (auto widths = ValidateSyntacticCompoundWidths(select); !widths.has_value()) {
        return widths;
      }
    }
    if (HasOrdinaryNameError()) {
      return BindQueryAfterNameError(select, prepared);
    }

    if (select.compounds.empty() && std::holds_alternative<SelectCore>(select.first)) {
      const auto& core = std::get<SelectCore>(select.first);
      if (auto body = BindSelectCoreBody(core, prepared.first); !body.has_value()) {
        return body;
      }
      if (auto order = BindQueryOrdering(select, false); !order.has_value()) {
        return order;
      }
      if (auto group = BindGroupBy(core); !group.has_value()) {
        return group;
      }
      if (core.quantifier == SelectQuantifier::kDistinct &&
          ActiveQuery().destination != BoundQueryDestination::kExists) {
        if (auto distinct = RequireResultCollations(core.span, impl_->result_columns);
            !distinct.has_value()) {
          return distinct;
        }
      }
      if (auto finished = FinishSelectQueryCore(core.quantifier); !finished.has_value()) {
        return finished;
      }
    } else {
      if (auto first = BindQueryCore(select.first, prepared.first); !first.has_value()) {
        return first;
      }
      for (std::size_t index = 0; index < select.compounds.size(); ++index) {
        const CompoundTerm& term = select.compounds[index];
        ActiveQuery().compound_operators.push_back(term.operation);
        active_core_ = begin + index + 1U;
        if (auto core = BindQueryCore(term.core, prepared.compounds[index]); !core.has_value()) {
          return core;
        }
      }
      if (!select.compounds.empty()) {
        if (auto widths = ValidateCompoundWidths(select); !widths.has_value()) {
          return widths;
        }
        if (auto collations = BindCompoundCollations(select.span); !collations.has_value()) {
          return collations;
        }
        if (auto order = BindQueryOrdering(select, true); !order.has_value()) {
          return order;
        }
        if (auto distinct = RequireCompoundDistinctCollations(select); !distinct.has_value()) {
          return distinct;
        }
      }
    }
    if constexpr (bind_limit_names) {
      values_type_info_scope_.clause = ValuesTypeInfoClause::Limit;
      AppendValuesTypeInfoRange(ActiveValuesTypeInfoRange(), limit_type_info);
      if (auto values = ValidateLimitValues(select.limit); !values.has_value()) {
        return values;
      }
    } else {
      if (auto limit = BindLimit(select.limit); !limit.has_value()) {
        return limit;
      }
    }
    if (ActiveQuery().destination == BoundQueryDestination::kScalar ||
        ActiveQuery().destination == BoundQueryDestination::kExists) {
      if (auto demand = BindSingleRowDemand(select.span); !demand.has_value()) {
        return demand;
      }
    }
    if (auto collations = RequireSetCompoundCollations(select.span); !collations.has_value()) {
      return collations;
    }
    if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
      return validated;
    }
    PublishResultColumns();
    return FinalizeQueryCaptures();
  }

  [[nodiscard]] bool HasOrdinaryNameError() const noexcept {
    return ordinary_names_ != nullptr && ordinary_names_->error.has_value();
  }

  [[nodiscard]] BindExpected<void> BindQueryAfterNameError(const SelectStatement& select,
                                                           PreparedQuerySources& prepared) {
    assert(HasOrdinaryNameError());
    active_core_ = ActiveQuery().core_begin + ActiveQuery().core_count - 1U;
    auto bound = select.compounds.empty()
                     ? BindQueryCore(select.first, prepared.first)
                     : BindQueryCore(select.compounds.back().core, prepared.compounds.back());
    if (!bound.has_value()) {
      return bound;
    }
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, select.span,
                                       "query completed names after an inherited error"));
  }

  [[nodiscard]] BindExpected<void> BindSingleRowDemand(SourceSpan span) {
    auto& bound_limit = ActiveQuery().limit;
    if (!bound_limit.has_value()) {
      auto one = AppendExpression(span, BoundLiteralExpression{.value = SqlValue::Integer(1)}, {},
                                  ExpressionFlagSource::ExplicitProperties);
      if (!one.has_value()) {
        return std::unexpected(std::move(one.error()));
      }
      bound_limit = BoundLimit{.limit = *one};
      return {};
    }
    const BoundExpressionId limit = bound_limit->limit;
    const auto* literal =
        std::get_if<BoundLiteralExpression>(&impl_->expressions[limit.value()].payload);
    if (literal != nullptr && literal->value.type() == SqlValueType::kInteger &&
        (literal->value.integer_value() == 0 || literal->value.integer_value() == 1)) {
      return {};
    }
    if (const auto* token =
            std::get_if<BoundLiteralTokenExpression>(&impl_->expressions[limit.value()].payload);
        token != nullptr && token->kind == LiteralKind::kInteger) {
      const auto value = NonnegativeIntegerLiteralValue(token->token.bytes());
      if (value == 0 || value == 1) {
        return {};
      }
    }
    auto zero = AppendExpression(span, BoundLiteralExpression{.value = SqlValue::Integer(0)}, {},
                                 ExpressionFlagSource::ExplicitProperties);
    auto binary = InternCollation("BINARY", span);
    if (!zero.has_value()) {
      return std::unexpected(std::move(zero.error()));
    }
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    auto nonzero = AppendExpression(span,
                                    BoundComparisonExpression{
                                        .comparison = SqlComparison::kNotEqual,
                                        .affinity = TypeAffinity::kNumeric,
                                        .collation = *binary,
                                        .left = limit,
                                        .right = *zero,
                                    },
                                    ExpressionProperties{
                                        .has_subquery_flag = Properties(limit).has_subquery_flag,
                                        .has_function_flag = Properties(limit).has_function_flag,
                                        .collation = std::nullopt,
                                    },
                                    ExpressionFlagSource::ExplicitProperties);
    if (!nonzero.has_value()) {
      return std::unexpected(std::move(nonzero.error()));
    }
    bound_limit->limit = *nonzero;
    return {};
  }

  [[nodiscard]] BindingArenaCheckpoint SaveBindingArena() const noexcept {
    return BindingArenaCheckpoint{
        .expressions = impl_->expressions.size(),
        .pending_aggregates = pending_aggregates_.size(),
        .deferred_aggregates = deferred_aggregate_replays_.size(),
        .collations = impl_->collations.size(),
        .functions = impl_->functions.size(),
        .aggregate_functions = impl_->aggregate_functions.size(),
        .queries = impl_->nested_queries.size(),
        .cores = impl_->query_cores.size(),
        .source_columns = impl_->source_columns.size(),
        .aggregate_invocations = impl_->aggregate_invocations.size(),
        .registered_collations = impl_->registered_collations.size(),
        .next_source = next_source_id_,
        .captures = ActiveQuery().captures.size(),
    };
  }

  void RestoreBindingArena(const BindingArenaCheckpoint& checkpoint,
                           bool preserve_capture_dependencies = false,
                           bool preserve_deferred_aggregates = false) {
    impl_->expressions.resize(checkpoint.expressions);
    impl_->expression_origins.resize(checkpoint.expressions);
    while (pending_aggregates_.size() > checkpoint.pending_aggregates) {
      pending_aggregates_.pop_back();
    }
    if (!preserve_deferred_aggregates) {
      deferred_aggregate_replays_.resize(checkpoint.deferred_aggregates);
    }
    impl_->collations.resize(checkpoint.collations);
    impl_->functions.resize(checkpoint.functions);
    while (impl_->aggregate_functions.size() > checkpoint.aggregate_functions) {
      impl_->aggregate_functions.pop_back();
    }
    while (impl_->nested_queries.size() > checkpoint.queries) {
      impl_->nested_queries.pop_back();
    }
    impl_->query_cores.resize(checkpoint.cores);
    core_metadata_.resize(checkpoint.cores);
    impl_->source_columns.resize(checkpoint.source_columns);
    while (impl_->aggregate_invocations.size() > checkpoint.aggregate_invocations) {
      impl_->aggregate_invocations.pop_back();
    }
    impl_->registered_collations.resize(checkpoint.registered_collations);
    next_source_id_ = checkpoint.next_source;
    if (!preserve_capture_dependencies) {
      ActiveQuery().captures.resize(checkpoint.captures);
    } else {
      std::erase_if(ActiveQuery().captures, [&](const BoundQueryCapture& capture) {
        const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
        return aggregate != nullptr && (aggregate->query.value() > checkpoint.queries ||
                                        aggregate->expression.value() >= checkpoint.expressions);
      });
    }
    for (auto& binding : query_bindings_) {
      if (binding.has_value() && binding->value() > checkpoint.queries) {
        binding.reset();
      }
    }
  }

  [[nodiscard]] BindExpected<void> BindQueryOrdering(const SelectStatement& select, bool compound) {
    values_type_info_scope_.clause = ValuesTypeInfoClause::Order;
    const bool source_free_singleton =
        !compound && source_scope_.table_sources.empty() && !active_core_is_aggregate_;
    if (ActiveQuery().destination != BoundQueryDestination::kExists && source_free_singleton) {
      discarded_order_bindings_.push_back(DiscardedOrderBinding{
          .query = active_query_,
          .rolls_back = false,
      });
      auto bound = BindOrderBy(select);
      discarded_order_bindings_.pop_back();
      return bound;
    }
    if (ActiveQuery().destination != BoundQueryDestination::kExists) {
      return compound ? BindCompoundOrderBy(select) : BindOrderBy(select);
    }
    const bool owns_deferred_replay =
        std::ranges::none_of(discarded_order_bindings_, &DiscardedOrderBinding::rolls_back);
    const std::size_t replay_begin = deferred_aggregate_replays_.size();
    const BindingArenaCheckpoint checkpoint = SaveBindingArena();
    discarded_order_bindings_.push_back(DiscardedOrderBinding{
        .query = active_query_,
        .query_prefix = checkpoint.queries,
        .rolls_back = true,
    });
    const AggregateOccurrencePhase phase = active_aggregate_phase_;
    auto bound = compound ? BindCompoundOrderBy(select) : BindOrderBy(select);
    ActiveQuery().order_by.clear();
    RestoreBindingArena(checkpoint, true, true);
    active_aggregate_phase_ = phase;
    discarded_order_bindings_.pop_back();
    if (!bound.has_value()) {
      deferred_aggregate_replays_.resize(replay_begin);
      return bound;
    }
    if (!owns_deferred_replay) {
      return {};
    }
    BindExpected<void> replayed = [&]() -> BindExpected<void> {
      const RestoreMode restore_type_info{
          .mode = record_values_type_info_,
          .previous = std::exchange(record_values_type_info_, false),
      };
      for (std::size_t index = replay_begin; index < deferred_aggregate_replays_.size(); ++index) {
        const DeferredAggregateReplay replay = deferred_aggregate_replays_[index];
        if (replay.consumer_query != active_query_) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                             "discarded aggregate consumer is invalid"));
        }
        const SourceSpan replay_span = tree_.expression(replay.syntax).span;
        const std::size_t pending_begin = pending_aggregates_.size();
        const RestoreMode restore_binding_only{
            .mode = binding_only_,
            .previous = std::exchange(binding_only_, ordinary_names_ != nullptr),
        };
        auto expression = BindExpressionTemplateCopy(replay.syntax, replay.definition_scope,
                                                     replay.scope, replay_span, false);
        if (!expression.has_value()) {
          return std::unexpected(std::move(expression.error()));
        }
        const bool registered = std::ranges::any_of(
            std::span{pending_aggregates_}.subspan(pending_begin),
            [&](const PendingAggregateInvocation& pending) {
              return !pending.finalized && pending.owner_query == replay.owner_query &&
                     pending.owner_core == replay.owner_core && pending.phase == replay.owner_phase;
            });
        if (!registered) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, replay_span,
                                             "discarded aggregate replay was not registered"));
        }
      }
      return {};
    }();
    deferred_aggregate_replays_.resize(replay_begin);
    return replayed;
  }

  [[nodiscard]] NameScopeView CurrentNameScope(BindScope scope) const noexcept {
    if (definition_name_scope_ != nullptr) {
      NameScopeView view = *definition_name_scope_;
      const bool template_result_aliases = view.scope.result_aliases;
      const bool template_outer_names = view.scope.outer_names;
      view.scope = scope;
      view.scope.result_aliases = scope.result_aliases && template_result_aliases;
      view.scope.outer_names = scope.outer_names && template_outer_names;
      return view;
    }
    return NameScopeView{
        .query = active_query_,
        .sources = source_scope_.states,
        .table_sources = source_scope_.table_sources,
        .result_columns = impl_->result_columns,
        .result_definitions = impl_->result_definitions,
        .outer = outer_scope_,
        .scope = scope,
        .aggregate_core = active_core_,
        .aggregate_phase = active_aggregate_phase_,
        .aggregate_permission = scope.aggregates,
        .aggregate_was_established = active_core_is_aggregate_,
    };
  }

  [[nodiscard]] NameScopeView QueryCoreNameScope(std::size_t core_index, BindScope scope,
                                                 AggregateOccurrencePhase phase) noexcept {
    CoreBindingMetadata& metadata = core_metadata_[core_index];
    const BoundQueryCore& core = impl_->query_cores[core_index];
    const auto* select = std::get_if<BoundSelectCore>(&core);
    return NameScopeView{
        .query = active_query_,
        .sources = metadata.source_states,
        .table_sources = select != nullptr
                             ? std::span<const BoundTableSource>{select->table_sources}
                             : std::span<const BoundTableSource>{},
        .result_columns = BoundCoreResultColumns(core),
        .result_definitions = metadata.result_definitions,
        .outer = outer_scope_,
        .scope = scope,
        .aggregate_core = core_index,
        .aggregate_phase = phase,
        .aggregate_permission = scope.aggregates,
        .aggregate_was_established = select != nullptr && select->aggregate.has_value(),
    };
  }

  [[nodiscard]] static const NameScopeView* VisibleOuterNames(const NameScopeView& scope) noexcept {
    return scope.scope.outer_names ? scope.outer : nullptr;
  }

  [[nodiscard]] QueryBindingScope SaveQueryScope(BindScope scope) {
    // Moving scratch preserves the element storage borrowed by the name view.
    return QueryBindingScope{
        .query = active_query_,
        .core = active_core_,
        .names = CurrentNameScope(scope),
        .source_scope = std::move(source_scope_),
        .result_columns = std::move(impl_->result_columns),
        .result_definitions = std::move(impl_->result_definitions),
        .where = std::exchange(impl_->where, std::nullopt),
        .aggregate_phase = active_aggregate_phase_,
        .is_aggregate = active_core_is_aggregate_,
        .group_by = std::move(active_group_by_),
        .having = std::exchange(active_having_, std::nullopt),
        .outer = outer_scope_,
        .binding_only = binding_only_,
        .has_subquery_flag = active_syntax_query_flag_,
        .has_function_flag = active_syntax_function_flag_,
        .on_origin = active_on_origin_,
    };
  }

  void RestoreQueryScope(QueryBindingScope scope) {
    active_query_ = scope.query;
    active_core_ = scope.core;
    source_scope_ = std::move(scope.source_scope);
    impl_->result_columns = std::move(scope.result_columns);
    impl_->result_definitions = std::move(scope.result_definitions);
    impl_->where = scope.where;
    active_aggregate_phase_ = scope.aggregate_phase;
    active_core_is_aggregate_ = scope.is_aggregate;
    active_group_by_ = std::move(scope.group_by);
    active_having_ = scope.having;
    outer_scope_ = scope.outer;
    binding_only_ = scope.binding_only;
    active_syntax_query_flag_ = scope.has_subquery_flag;
    active_syntax_function_flag_ = scope.has_function_flag;
    active_on_origin_ = scope.on_origin;
  }

  struct RestoreMode {
    bool& mode;
    bool previous;
    ~RestoreMode() { mode = previous; }
  };

  [[nodiscard]] BindExpected<BoundExpressionId> BindMutationRhs(ExpressionId id, BindScope scope) {
    const RestoreMode restore{
        .mode = binding_only_,
        .previous = std::exchange(binding_only_, binding_only_ || !scope.requires_value),
    };
    return BindExpression(id, scope);
  }

  [[nodiscard]] BindExpected<void> BindSubqueryBody(SelectQueryId syntax_query, BoundQueryId id,
                                                    bool mutation_query, bool binding_only,
                                                    BindScope scope) {
    QueryBindingScope saved = SaveQueryScope(scope);
    struct RestoreSubqueryScope {
      StatementBinder& binder;
      QueryBindingScope& saved;
      const NameScopeView* definition_scope;
      std::optional<std::size_t> recursive_table;
      ~RestoreSubqueryScope() {
        binder.active_recursive_table_ = recursive_table;
        binder.definition_name_scope_ = definition_scope;
        binder.RestoreQueryScope(std::move(saved));
      }
    };
    const RestoreSubqueryScope restore{
        .binder = *this,
        .saved = saved,
        .definition_scope = std::exchange(definition_name_scope_, nullptr),
        .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
    };
    outer_scope_ = &saved.names;
    active_query_ = id;
    binding_only_ = binding_only;
    active_syntax_query_flag_ = false;
    active_syntax_function_flag_ = false;
    active_on_origin_.reset();
    return BindQueryWithSourceTypeInfo(tree_.select_query(syntax_query), mutation_query,
                                       syntax_query);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishBindSubquery(BoundQueryId query_id,
                                                                   const SourceSpan& span,
                                                                   BindScope scope,
                                                                   bool mutation_query,
                                                                   bool binding_only) {
    const BoundQuery& query = Query(query_id);
    if ((query.destination == BoundQueryDestination::kScalar ||
         query.destination == BoundQueryDestination::kMembership) &&
        query.output_columns.size() != 1U && scope.requires_scalar_width && !binding_only) {
      return std::unexpected(ValueBinderError(BindErrorCode::kColumnCountMismatch, span,
                                              "sub-select returns " +
                                                  std::to_string(query.output_columns.size()) +
                                                  " columns - expected 1"));
    }
    const BoundAggregateContextCapture* aggregate =
        FindAggregateContextCapture(query.captures, active_query_);
    if (aggregate != nullptr && (scope.aggregates == AggregatePermission::kProhibited ||
                                 scope.aggregates == AggregatePermission::kOuterOnly)) {
      const auto* call = std::get_if<BoundAggregateCallExpression>(
          &impl_->expressions[aggregate->expression.value()].payload);
      const BoundAggregateInvocation* invocation =
          call == nullptr ? nullptr
                          : AggregateInvocationForExpression(aggregate->expression, *call);
      if (invocation == nullptr ||
          invocation->function.value() >= impl_->aggregate_functions.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "aggregate context has no function"));
      }
      return std::unexpected(
          BinderError(BindErrorCode::kAggregateMisuse, span,
                      "misuse of aggregate function " +
                          impl_->aggregate_functions[invocation->function.value()].name + "()"));
    }
    if (mutation_query && !query.captures.empty()) {
      return std::unexpected(
          BinderError(BindErrorCode::kUnsupportedFeature, span,
                      "mutation-target correlated subqueries are not supported"));
    }
    const bool contains_owner_aggregate = aggregate != nullptr;
    const bool references_aggregate =
        std::ranges::any_of(query.captures, [](const BoundQueryCapture& capture) {
          return std::holds_alternative<BoundAggregateContextCapture>(capture);
        });
    TypeAffinity result_affinity = TypeAffinity::kNone;
    std::optional<BoundCollationId> result_collation;
    bool result_explicit_collation = false;
    if (query.destination == BoundQueryDestination::kScalar && !query.output_columns.empty()) {
      result_affinity = Properties(ScalarResultExpression(query_id)).affinity;
    } else if (query.destination == BoundQueryDestination::kMembership &&
               !query.output_columns.empty()) {
      const BoundQueryCore& last = impl_->query_cores[query.core_begin + query.core_count - 1U];
      if (const auto* select = std::get_if<BoundSelectCore>(&last); select != nullptr) {
        const BoundResultColumn& column = select->result_columns.front();
        const ExpressionProperties column_properties = Properties(column.expression);
        result_affinity = column.affinity;
        result_collation = column_properties.collation;
        result_explicit_collation = column_properties.explicit_collation;
      } else {
        const auto& values = std::get<BoundValuesCore>(last);
        const BoundValuesEvaluationSchedule final_schedule =
            values.chunks.empty() ? values.schedule : values.chunks.back().schedule;
        const std::size_t chunk_row_begin =
            values.chunks.empty() ? 0U : values.chunks.back().row_begin;
        if (final_schedule == BoundValuesEvaluationSchedule::kProducerEager) {
          const ExpressionProperties row_properties =
              Properties(values.rows[chunk_row_begin].front());
          result_affinity = TypeAffinity::kNone;
          result_collation = row_properties.collation;
          result_explicit_collation = row_properties.explicit_collation;
        } else {
          const ExpressionProperties row_properties = Properties(values.rows.back().front());
          result_affinity = row_properties.affinity;
          result_collation = row_properties.collation;
          result_explicit_collation = row_properties.explicit_collation;
        }
      }
    }
    auto expression =
        AppendExpression(span, BoundSubqueryExpression{.query = query_id},
                         ExpressionProperties{.affinity = result_affinity,
                                              .collation = result_collation,
                                              .explicit_collation = result_explicit_collation,
                                              .contains_aggregate = contains_owner_aggregate,
                                              .references_aggregate = references_aggregate},
                         ExpressionFlagSource::Syntax);
    if (!expression.has_value()) {
      return std::unexpected(std::move(expression.error()));
    }
    if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
      return std::unexpected(std::move(captured.error()));
    }
    return *expression;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindSubquery(const SubqueryExpression& syntax,
                                                             const SourceSpan& span,
                                                             BindScope scope) {
    const bool mutation_query = !std::holds_alternative<SelectStatement>(tree_.statement()) &&
                                active_query_ == BoundQueryId{0};
    const bool binding_only = binding_only_ || !scope.requires_value;
    if (syntax.query.value >= tree_.select_queries().size() ||
        query_binding_base_ > query_bindings_.size() ||
        syntax.query.value >= query_bindings_.size() - query_binding_base_) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "query binding cache index is invalid"));
    }
    const std::size_t binding_index = query_binding_base_ + syntax.query.value;
    if (!query_bindings_[binding_index].has_value()) {
      if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(
            BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
      }
      const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
      const BoundQueryDestination destination =
          syntax.kind == SubqueryKind::kScalar       ? BoundQueryDestination::kScalar
          : syntax.kind == SubqueryKind::kMembership ? BoundQueryDestination::kMembership
                                                     : BoundQueryDestination::kExists;
      impl_->nested_queries.push_back(BoundQuery{
          .id = id,
          .parent = active_query_,
          .destination = destination,
      });
      auto bound = BindSubqueryBody(syntax.query, id, mutation_query, binding_only, scope);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      query_bindings_[binding_index] = id;
    }
    return FinishBindSubquery(query_bindings_[binding_index].value_or(BoundQueryId{0}), span, scope,
                              mutation_query, binding_only);
  }

  [[nodiscard]] BoundExpressionId ScalarResultExpression(BoundQueryId id) const {
    const BoundQuery& query = Query(id);
    const BoundQueryCore& last = impl_->query_cores[query.core_begin + query.core_count - 1U];
    if (const auto* values = std::get_if<BoundValuesCore>(&last); values != nullptr) {
      return values->rows.back().front();
    }
    return std::get<BoundSelectCore>(last).result_columns.front().expression;
  }

  [[nodiscard]] std::optional<std::string> ExpressionDeclaredType(BoundExpressionId id) const {
    while (true) {
      const BoundExpression& expression = impl_->expressions[id.value()];
      if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
          alias != nullptr) {
        id = alias->target;
        continue;
      }
      if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&expression.payload);
          subquery != nullptr &&
          Query(subquery->query).destination == BoundQueryDestination::kScalar) {
        id = ScalarResultExpression(subquery->query);
        continue;
      }
      if (const auto* column = std::get_if<BoundColumnExpression>(&expression.payload);
          column != nullptr) {
        const auto type = impl_->source_columns[column->column.value()].declared_type;
        return type.has_value() ? std::optional<std::string>{std::string{*type}} : std::nullopt;
      }
      if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
          rowid != nullptr) {
        for (const BoundSourceColumn& column : impl_->source_columns) {
          if (column.source == rowid->source && column.rowid_alias &&
              column.declared_type.has_value()) {
            return std::string{*column.declared_type};
          }
        }
        return std::string{"INTEGER"};
      }
      return std::nullopt;
    }
  }

  void BeginQueryCore() {
    if (!values_constructions_.empty()) {
      FinishValuesTypeInfoCore();
    }
    values_type_info_scope_.clause = ValuesTypeInfoClause::Result;
    source_scope_.table_sources.clear();
    impl_->result_columns.clear();
    impl_->result_definitions.clear();
    impl_->where.reset();
    source_scope_.states.clear();
    source_scope_.column_begin = impl_->source_columns.size();
    source_scope_.column_count = 0;
    source_scope_.condition_height = 0;
    active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
    active_core_is_aggregate_ = false;
    active_group_by_.clear();
    active_having_.reset();
  }

  void RetainRegisteredCollations() {
    if (!impl_->registered_collations.empty()) {
      return;
    }
    impl_->registered_collations.reserve(environment_.collations().size());
    for (const Collation* collation : environment_.collations()) {
      impl_->registered_collations.emplace_back(collation->name());
    }
  }

  void RegisterActiveSourceCollations() {
    if (source_scope_.table_sources.size() < 2U &&
        !std::ranges::any_of(source_scope_.table_sources, [this](const BoundTableSource& source) {
          return source.table.has_value() && !catalog_->table_indexes(*source.table).empty();
        })) {
      return;
    }
    RetainRegisteredCollations();
  }

  [[nodiscard]] BindExpected<bool> AggregateInvocationsEquivalent(
      const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const {
    return NativeComparison().AggregateInvocationsEquivalent(left, right);
  }

  [[nodiscard]] const BoundAggregateInvocation* AggregateInvocationForExpression(
      BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept {
    return FindAggregateInvocation(pending_aggregates_, impl_->aggregate_invocations, expression,
                                   call);
  }

  [[nodiscard]] BindExpected<bool> MatchesBinaryGroupTerm(BoundExpressionId id) const {
    for (const BoundGroupingTerm& term : active_group_by_) {
      const std::string& collation = impl_->collations[term.collation.value()].name;
      if (!NamesEqual(collation, "BINARY")) {
        continue;
      }
      auto equivalent = NativeExpressionsEquivalent(id, term.expression, true);
      if (!equivalent.has_value()) {
        return std::unexpected(std::move(equivalent.error()));
      }
      if (*equivalent) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] BindExpected<bool> IsConstantOrBinaryGroupTerm(BoundExpressionId id) const {
    std::optional<BindError> failure;
    const bool constant = binder_detail::InspectConstantExpression(
        impl_->expressions, impl_->functions, id, ConstantExpressionMode::BinaryGroup,
        [this, &failure](BoundExpressionId current) {
          using Control = binder_detail::ExpressionWalkControl;
          auto matched = MatchesBinaryGroupTerm(current);
          if (!matched.has_value()) {
            failure = std::move(matched.error());
            return Control::Abort;
          }
          return *matched ? Control::Prune : Control::Continue;
        });
    if (failure.has_value()) {
      return std::unexpected(std::move(*failure));
    }
    return constant;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendLogicalAnd(BoundExpressionId left,
                                                                 BoundExpressionId right) {
    const BoundExpression& left_expression = impl_->expressions[left.value()];
    const BoundExpression& right_expression = impl_->expressions[right.value()];
    const auto span = SourceSpan::FromBounds(
        std::min(left_expression.span.begin(), right_expression.span.begin()),
        std::max(left_expression.span.end(), right_expression.span.end()));
    if (!span.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, left_expression.span,
                                         "aggregate AND span is invalid"));
    }
    return AppendBoundBinary(BoundBinaryOperation::kLogicalAnd, left, right, *span,
                             InputConstruction(left, right, std::nullopt));
  }

  struct HavingTransfer {
    BoundExpressionId expression{0};
    bool replaced_with_one = false;
  };

  [[nodiscard]] BindExpected<HavingTransfer> TransferHavingLeaf(BoundExpressionId id) {
    const SourceSpan span = impl_->expressions[id.value()].span;
    const ExpressionProperties properties = Properties(id);
    if (properties.truth_hint == BoundTruthHint::kAlwaysFalse || properties.contains_aggregate) {
      return HavingTransfer{.expression = id};
    }
    auto movable = IsConstantOrBinaryGroupTerm(id);
    if (!movable.has_value()) {
      return std::unexpected(std::move(movable.error()));
    }
    if (!*movable) {
      return HavingTransfer{.expression = id};
    }
    if (impl_->where.has_value()) {
      auto combined = AppendLogicalAnd(*impl_->where, id);
      if (!combined.has_value()) {
        return std::unexpected(std::move(combined.error()));
      }
      impl_->where = *combined;
    } else {
      impl_->where = id;
    }
    auto one = AppendParserConstant(ParserConstant::TrueInteger, span, std::nullopt);
    if (!one.has_value()) {
      return std::unexpected(std::move(one.error()));
    }
    return HavingTransfer{.expression = *one, .replaced_with_one = true};
  }

  [[nodiscard]] BindExpected<HavingTransfer> TransferHavingExpression(BoundExpressionId id) {
    struct Frame {
      BoundExpressionId expression{0};
      std::optional<HavingTransfer> left{};
    };
    std::vector<Frame> frames;
    std::optional<HavingTransfer> transferred;
    while (true) {
      if (!transferred.has_value()) {
        const auto& payload = impl_->expressions[id.value()].payload;
        if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
            alias != nullptr) {
          frames.push_back(Frame{.expression = id});
          id = alias->target;
          continue;
        }
        if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload);
            binary != nullptr && binary->operation == BoundBinaryOperation::kLogicalAnd) {
          frames.push_back(Frame{.expression = id});
          id = binary->left;
          continue;
        }
        auto leaf = TransferHavingLeaf(id);
        if (!leaf.has_value()) {
          return std::unexpected(std::move(leaf.error()));
        }
        transferred = *leaf;
      }
      if (frames.empty()) {
        return *transferred;
      }
      const BoundExpressionId original = frames.back().expression;
      const SourceSpan span = impl_->expressions[original.value()].span;
      const ExpressionProperties properties = Properties(original);
      if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
              &impl_->expressions[original.value()].payload);
          alias != nullptr) {
        BoundAliasReferenceExpression copied = *alias;
        if (transferred->expression == copied.target) {
          transferred = HavingTransfer{.expression = original};
        } else if (!transferred->replaced_with_one) {
          copied.target = transferred->expression;
          auto retained =
              AppendExpression(span, copied, properties, ExpressionFlagSource::ExplicitProperties);
          if (!retained.has_value()) {
            return std::unexpected(std::move(retained.error()));
          }
          impl_->expression_origins[retained->value()] =
              impl_->expression_origins[original.value()];
          transferred = HavingTransfer{.expression = *retained};
        }
        frames.pop_back();
        continue;
      }
      BoundBinaryExpression copied =
          std::get<BoundBinaryExpression>(impl_->expressions[original.value()].payload);
      std::optional<HavingTransfer>& left_transfer = frames.back().left;
      if (!left_transfer.has_value()) {
        left_transfer = *transferred;
        id = copied.right;
        transferred.reset();
        continue;
      }
      const HavingTransfer left = *left_transfer;
      if (left.expression == copied.left && transferred->expression == copied.right) {
        transferred = HavingTransfer{.expression = original};
      } else {
        copied.left = left.expression;
        copied.right = transferred->expression;
        auto retained =
            AppendExpression(span, copied, properties, ExpressionFlagSource::ExplicitProperties);
        if (!retained.has_value()) {
          return std::unexpected(std::move(retained.error()));
        }
        impl_->expression_origins[retained->value()] = impl_->expression_origins[original.value()];
        transferred = HavingTransfer{.expression = *retained};
      }
      frames.pop_back();
    }
  }

  [[nodiscard]] BindExpected<void> TransferHavingToWhere() {
    if (active_group_by_.empty() || !active_having_.has_value()) {
      return {};
    }
    auto transferred = TransferHavingExpression(*active_having_);
    if (!transferred.has_value()) {
      return std::unexpected(std::move(transferred.error()));
    }
    active_having_ = transferred->expression;
    return {};
  }

  [[nodiscard]] bool CollectAggregateLeaves(BoundExpressionId id,
                                            std::vector<BoundSourceCapture>& leaves) const {
    auto visitor = [&](const BoundSourceLeafIdentity& identity,
                       std::optional<BoundExpressionId> value) {
      if (!OwnsActiveSource(identity.source)) {
        return true;
      }
      const auto existing = std::ranges::find(leaves, identity, &BoundSourceCapture::identity);
      if (existing == leaves.end()) {
        leaves.push_back(BoundSourceCapture{.identity = identity, .value = value});
      } else if (!existing->value.has_value()) {
        existing->value = value;
      }
      return true;
    };
    return VisitSourceLeaves(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                             BoundSourceDependency::kBinding, visitor);
  }

  [[nodiscard]] BindExpected<void> PublishAggregateLeaves(
      std::span<const BoundSourceCapture> leaves, std::vector<BoundExpressionId>& output) {
    for (const BoundSourceCapture& leaf : leaves) {
      if (leaf.value.has_value()) {
        output.push_back(*leaf.value);
        continue;
      }
      auto value =
          leaf.identity.column.has_value()
              ? BindColumn(*leaf.identity.column, {}, ExpressionFlagSource::ExplicitProperties)
              : BindRowId(leaf.identity.source, {}, ExpressionFlagSource::ExplicitProperties);
      if (!value.has_value()) {
        return std::unexpected(std::move(value.error()));
      }
      output.push_back(*value);
    }
    return {};
  }

  [[nodiscard]] bool CanOmitCountOrderingRepresentatives(
      const BoundAggregateProgram& program, const AggregateLeafAnalysisView& view) const {
    if (!program.group_by.empty() || program.having.has_value() || view.where.has_value() ||
        view.table_sources.size() != 1U || view.result_columns.size() != 1U ||
        program.invocations.size() != 1U) {
      return false;
    }
    const BoundSourceKind kind = view.table_sources.front().kind;
    if (kind != BoundSourceKind::kCatalogTable && kind != BoundSourceKind::kSchemaTable) {
      return false;
    }
    const auto* call = std::get_if<BoundAggregateCallExpression>(
        &impl_->expressions[view.result_columns.front().expression.value()].payload);
    if (call == nullptr || call->invocation != program.invocations.front()) {
      return false;
    }
    const BoundAggregateInvocation& invocation =
        impl_->aggregate_invocations[call->invocation.value()];
    return NamesEqual(impl_->aggregate_functions[invocation.function.value()].name, "count") &&
           invocation.arguments.empty() && !invocation.distinct && !invocation.filter.has_value() &&
           invocation.order_by.empty();
  }

  [[nodiscard]] BindExpected<void> AnalyzeAggregateLeaves(BoundAggregateProgram& program,
                                                          const AggregateLeafAnalysisView& view) {
    std::vector<BoundSourceCapture> source_leaves;
    std::vector<BoundSourceCapture> representative_leaves;
    bool valid = true;
    const auto collect = [&](BoundExpressionId id, std::vector<BoundSourceCapture>& leaves) {
      valid = valid && CollectAggregateLeaves(id, leaves);
    };
    for (const BoundGroupingTerm& term : program.group_by) {
      collect(term.expression, source_leaves);
    }
    for (const BoundAggregateInvocationId id : program.invocations) {
      const BoundAggregateInvocation& invocation = impl_->aggregate_invocations[id.value()];
      for (const BoundExpressionId argument : invocation.arguments) {
        collect(argument, source_leaves);
      }
      if (invocation.filter.has_value()) {
        collect(*invocation.filter, source_leaves);
      }
      const BoundAggregateFunction& function =
          impl_->aggregate_functions[invocation.function.value()];
      if (function.extremum == BoundAggregateExtremumKind::kNone) {
        for (const BoundOrderingTerm& term : invocation.order_by) {
          collect(term.expression, source_leaves);
        }
      }
    }
    for (const BoundResultColumn& result : view.result_columns) {
      collect(result.expression, representative_leaves);
    }
    for (const BoundOrderingTerm& term : view.order_by) {
      if (!view.order_by_uses_result_columns) {
        collect(term.expression, representative_leaves);
        continue;
      }
      if (!term.result_column.has_value() || *term.result_column >= view.result_columns.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                           "compound aggregate ordering result is invalid"));
      }
      collect(view.result_columns[*term.result_column].expression, representative_leaves);
    }
    if (program.having.has_value()) {
      collect(*program.having, representative_leaves);
    }

    if (!valid) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "aggregate has invalid retained source dependencies"));
    }
    std::vector<BoundSourceLeafIdentity> retained;
    retained.reserve(source_leaves.size());
    for (const BoundSourceCapture& leaf : source_leaves) {
      retained.push_back(leaf.identity);
    }
    for (const BoundSourceCapture& leaf : representative_leaves) {
      if (!std::ranges::contains(retained, leaf.identity)) {
        retained.push_back(leaf.identity);
      }
    }
    if (retained.size() > options_.maximum_aggregate_terms) {
      const SourceSpan span =
          program.having.has_value() ? impl_->expressions[program.having->value()].span
          : !view.result_columns.empty() &&
                  view.result_columns.front().expression.value() < impl_->expressions.size()
              ? impl_->expressions[view.result_columns.front().expression.value()].span
              : SourceSpan{};
      return std::unexpected(BinderError(BindErrorCode::kAggregateTermLimitExceeded, span,
                                         "too many aggregate terms"));
    }
    if (CanOmitCountOrderingRepresentatives(program, view)) {
      representative_leaves.clear();
    }
    std::vector<BoundExpressionId> published_source_leaves;
    std::vector<BoundExpressionId> published_representative_leaves;
    if (auto published = PublishAggregateLeaves(source_leaves, published_source_leaves);
        !published.has_value()) {
      return published;
    }
    if (auto published =
            PublishAggregateLeaves(representative_leaves, published_representative_leaves);
        !published.has_value()) {
      return published;
    }
    program.source_leaves = std::move(published_source_leaves);
    program.representative_leaves = std::move(published_representative_leaves);
    return {};
  }

  [[nodiscard]] BindExpected<void> FinalizeAggregatePhase(BoundAggregateProgram& program,
                                                          AggregateOccurrencePhase phase) {
    if (program.having_invocation_begin > program.invocations.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "aggregate invocation phase boundary is invalid"));
    }
    for (PendingAggregateInvocation& pending : pending_aggregates_) {
      if (pending.finalized || pending.owner_query != active_query_ ||
          pending.owner_core != active_core_ || pending.phase != phase) {
        continue;
      }
      if (auto prepared = PrepareOuterAggregateInvocation(pending); !prepared.has_value()) {
        return prepared;
      }
      std::optional<std::size_t> selected_index;
      for (std::size_t index = 0; index < program.invocations.size(); ++index) {
        const BoundAggregateInvocationId id = program.invocations[index];
        auto equivalent = AggregateInvocationsEquivalent(impl_->aggregate_invocations[id.value()],
                                                         pending.invocation);
        if (!equivalent.has_value()) {
          return std::unexpected(std::move(equivalent.error()));
        }
        if (*equivalent) {
          selected_index = index;
          break;
        }
      }

      BoundAggregateInvocationId selected{0};
      if (selected_index.has_value()) {
        selected = program.invocations[*selected_index];
        if (phase == AggregateOccurrencePhase::kOrderBy &&
            *selected_index >= program.having_invocation_begin) {
          std::rotate(
              program.invocations.begin() +
                  static_cast<std::ptrdiff_t>(program.having_invocation_begin),
              program.invocations.begin() + static_cast<std::ptrdiff_t>(*selected_index),
              program.invocations.begin() + static_cast<std::ptrdiff_t>(*selected_index + 1U));
          ++program.having_invocation_begin;
        }
      } else {
        if (program.invocations.size() >= options_.maximum_aggregate_terms) {
          return std::unexpected(BinderError(BindErrorCode::kAggregateTermLimitExceeded,
                                             pending.invocation.span, "too many aggregate terms"));
        }
        if (impl_->aggregate_invocations.size() >= std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                             pending.invocation.span,
                                             "bound aggregate invocation ID overflow"));
        }
        selected = BoundAggregateInvocationId{
            static_cast<std::uint32_t>(impl_->aggregate_invocations.size())};
        impl_->aggregate_invocations.push_back(std::move(pending.invocation));
        if (phase == AggregateOccurrencePhase::kOrderBy) {
          program.invocations.insert(
              program.invocations.begin() +
                  static_cast<std::ptrdiff_t>(program.having_invocation_begin),
              selected);
          ++program.having_invocation_begin;
        } else {
          program.invocations.push_back(selected);
        }
      }
      auto* call = std::get_if<BoundAggregateCallExpression>(
          &impl_->expressions[pending.expression.value()].payload);
      if (call == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                           impl_->expressions[pending.expression.value()].span,
                                           "pending aggregate expression is invalid"));
      }
      call->invocation = selected;
      pending.finalized = true;
    }
    return {};
  }

  [[nodiscard]] BindExpected<std::optional<BoundAggregateProgram>> FinalizeAggregateProgram() {
    std::optional<BoundAggregateProgram> aggregate;
    const auto pending_count = static_cast<std::size_t>(std::ranges::count_if(
        pending_aggregates_, [this](const PendingAggregateInvocation& pending) {
          return !pending.finalized && pending.owner_query == active_query_ &&
                 pending.owner_core == active_core_;
        }));
    if (pending_count == 0U && active_group_by_.empty() && !active_having_.has_value()) {
      return aggregate;
    }
    BoundAggregateProgram program;
    program.invocations.reserve(pending_count);
    if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::kResult);
        !finalized.has_value()) {
      return std::unexpected(std::move(finalized.error()));
    }
    program.having_invocation_begin = program.invocations.size();
    if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::kOrderBy);
        !finalized.has_value()) {
      return std::unexpected(std::move(finalized.error()));
    }
    if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::kHaving);
        !finalized.has_value()) {
      return std::unexpected(std::move(finalized.error()));
    }
    program.group_by = std::move(active_group_by_);
    program.having = active_having_;
    aggregate = std::move(program);
    return aggregate;
  }

  [[nodiscard]] BindExpected<void> FinishSelectQueryCore(SelectQuantifier quantifier) {
    const std::optional<BoundExpressionId> pre_having_where = impl_->where;
    BindExpected<void> transferred = TransferHavingToWhere();
    if (!transferred.has_value()) {
      return transferred;
    }
    auto aggregate = FinalizeAggregateProgram();
    if (!aggregate.has_value()) {
      return std::unexpected(std::move(aggregate.error()));
    }
    if (aggregate->has_value()) {
      BindExpected<void> analyzed =
          AnalyzeAggregateLeaves(**aggregate, AggregateLeafAnalysisView{
                                                  .table_sources = source_scope_.table_sources,
                                                  .result_columns = impl_->result_columns,
                                                  .where = impl_->where,
                                                  .order_by = ActiveQuery().order_by,
                                              });
      if (!analyzed.has_value()) {
        return analyzed;
      }
    }
    core_metadata_[active_core_] = CoreBindingMetadata{
        .source_states = std::move(source_scope_.states),
        .source_column_begin = source_scope_.column_begin,
        .source_column_count = source_scope_.column_count,
        .result_definitions = std::move(impl_->result_definitions),
    };
    impl_->query_cores[active_core_] = BoundSelectCore{
        .quantifier = ActiveQuery().destination == BoundQueryDestination::kExists
                          ? SelectQuantifier::kDefault
                          : quantifier,
        .table_sources = std::move(source_scope_.table_sources),
        .source_column_begin = source_scope_.column_begin,
        .source_column_count = source_scope_.column_count,
        .result_columns = std::move(impl_->result_columns),
        .where = impl_->where,
        .pre_having_where = pre_having_where,
        .aggregate = std::move(*aggregate),
    };
    impl_->where.reset();
    return {};
  }

  [[nodiscard]] bool CheckNativeOnScope(BoundExpressionId id, bool has_right, SourceSpan span,
                                        std::optional<BindError>& error) const {
    using Control = binder_detail::ExpressionWalkControl;
    const auto check = [&](BoundExpressionId expression_id, const BoundExpression& expression) {
      const auto origin = expression.properties.on_origin;
      if (!origin.has_value()) {
        return Control::Continue;
      }
      const auto ordinal = origin->source_ordinal();
      if (ordinal == 0U || ordinal >= source_scope_.table_sources.size()) {
        error = BinderError(BindErrorCode::kInternalInvariant, span,
                            "ON condition has an invalid source owner");
        return Control::Abort;
      }
      const auto& owner = source_scope_.table_sources[ordinal];
      if (SourceJoinPreservesLeft(owner.join) || has_right) {
        bool forward = false;
        auto visitor = [&](BoundSourceId source) {
          forward = forward || (OwnsActiveSource(source) && source > owner.id);
        };
        if (!VisitSourceOwners(impl_->expressions, impl_->source_columns, expression_id,
                               CaptureLookup(), visitor)) {
          error = BinderError(BindErrorCode::kInternalInvariant, span,
                              "ON condition has invalid source dependencies");
          return Control::Abort;
        }
        if (forward) {
          error = BinderError(BindErrorCode::kJoinConditionScope, span,
                              "ON clause references tables to its right");
          return Control::Abort;
        }
        return Control::Prune;
      }
      return Control::Continue;
    };
    auto capture = [](const BoundQueryCapture&) { return true; };
    const bool valid = binder_detail::VisitQueryDependencies(
        impl_->expressions, impl_->source_columns, id, CaptureLookup(),
        BoundSourceDependency::kBinding, capture, check);
    if (!valid && !error.has_value()) {
      error = BinderError(BindErrorCode::kInternalInvariant, span,
                          "ON condition has invalid expression children");
    }
    return valid;
  }

  [[nodiscard]] BindExpected<void> BindSelectCoreBody(const SelectCore& core,
                                                      const PreparedSelectCore& prepared) {
    BeginQueryCore();
    BindExpected<void> source = BindSource(core, prepared);
    if (!source.has_value()) {
      return source;
    }
    if (auto joined = BindJoinedColumns(core, prepared); !joined.has_value()) {
      return joined;
    }
    RegisterActiveSourceCollations();
    ReserveOutputStorage(core);
    BindExpected<void> results = BindResults(core, prepared);
    if (!results.has_value()) {
      return results;
    }
    const bool has_right = std::ranges::any_of(core.from, [](const TableSource& candidate) {
      return SourceJoinPreservesRight(candidate.join);
    });
    values_type_info_scope_.clause = ValuesTypeInfoClause::On;
    for (std::size_t index = 1; index < core.from.size(); ++index) {
      const auto& on = core.from[index].on;
      if (!on.has_value()) {
        continue;
      }
      auto condition =
          BindExpression(*on,
                         BindScope{.source_columns = true,
                                   .result_aliases = true,
                                   .on_origin = BoundOnOrigin{static_cast<std::uint8_t>(index)}},
                         source_scope_.condition_height);
      if (!condition.has_value()) {
        return std::unexpected(std::move(condition.error()));
      }
      source_scope_.table_sources[index].on = *condition;
      std::optional<BindError> scope_error;
      if (!CheckNativeOnScope(*condition, has_right, tree_.expression(*on).span, scope_error)) {
        if (scope_error.has_value()) {
          return std::unexpected(std::move(*scope_error));
        }
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                           tree_.expression(*on).span,
                                           "ON scope validation failed without an error"));
      }
    }
    active_core_is_aggregate_ =
        !core.group_by.empty() ||
        std::ranges::any_of(impl_->result_columns, [this](const BoundResultColumn& result) {
          return Properties(result.expression).contains_aggregate;
        });
    if (core.having.has_value()) {
      values_type_info_scope_.clause = ValuesTypeInfoClause::Having;
      if (!active_core_is_aggregate_) {
        return std::unexpected(BinderError(BindErrorCode::kHavingWithoutAggregate,
                                           tree_.expression(*core.having).span,
                                           "HAVING clause on a non-aggregate query"));
      }
      active_aggregate_phase_ = AggregateOccurrencePhase::kHaving;
      BindExpected<BoundExpressionId> having =
          BindExpression(*core.having, BindScope{
                                           .source_columns = true,
                                           .result_aliases = true,
                                           .aggregates = AggregatePermission::kAllowed,
                                       });
      if (!having.has_value()) {
        return std::unexpected(std::move(having.error()));
      }
      active_having_ = *having;
    }
    if (core.where.has_value()) {
      values_type_info_scope_.clause = ValuesTypeInfoClause::Where;
      BindExpected<BoundExpressionId> where =
          BindExpression(*core.where, BindScope{.source_columns = true, .result_aliases = true},
                         source_scope_.condition_height);
      if (!where.has_value()) {
        return std::unexpected(std::move(where.error()));
      }
      impl_->where = *where;
    }
    active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
    return {};
  }

  [[nodiscard]] bool IsConstantExpression(BoundExpressionId id,
                                          bool allow_truth_tests = true) const {
    return InspectConstantExpression(id, allow_truth_tests
                                             ? ConstantExpressionMode::Value
                                             : ConstantExpressionMode::WithoutTruthTests);
  }

  using ConstantExpressionMode = binder_detail::ConstantExpressionMode;

  [[nodiscard]] std::optional<BoundExpressionId> BoundOrdinaryChild(BoundExpressionId id,
                                                                    std::size_t index) const {
    return OrdinaryExpressionChild(impl_->expressions[id.value()], index);
  }

  [[nodiscard]] bool InspectConstantExpression(BoundExpressionId id,
                                               ConstantExpressionMode mode) const {
    assert(mode != ConstantExpressionMode::BinaryGroup);
    return binder_detail::InspectConstantExpression(
        impl_->expressions, impl_->functions, id, mode,
        [](BoundExpressionId) { return binder_detail::ExpressionWalkControl::Continue; });
  }

  [[nodiscard]] BindExpected<void> BindValuesQueryCore(const ValuesCore& core) {
    BeginQueryCore();
    const std::size_t column_count = core.rows.front().size();
    if (column_count > options_.maximum_result_columns) {
      return std::unexpected(BinderError(BindErrorCode::kResultColumnLimitExceeded, core.span,
                                         "too many columns in result set"));
    }
    std::optional<std::size_t> construction_index;
    if (core.rows.size() > 1U) {
      const auto construction = std::ranges::find_if(
          values_constructions_,
          [&](const NativeValuesConstruction& value) { return value.syntax == &core; });
      if (construction == values_constructions_.end() || construction->chunks.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, core.span,
                                           "VALUES construction schedule is missing"));
      }
      construction_index = static_cast<std::size_t>(construction - values_constructions_.begin());
    }
    const auto construction_chunks =
        construction_index.has_value()
            ? std::span<const BoundValuesChunk>{values_constructions_[*construction_index].chunks}
            : std::span<const BoundValuesChunk>{};
    if (HasOrdinaryNameError()) {
      return BindValuesAfterNameError(core, construction_chunks);
    }
    const bool first_only = BoundValuesGenerateOnlyFirstRow(
        ActiveQuery(),
        construction_chunks.empty() ? BoundValuesEvaluationSchedule::kConsumerFiltered
                                    : construction_chunks.front().schedule,
        construction_chunks);
    const bool requires_value = ActiveQuery().destination != BoundQueryDestination::kExists;
    std::vector<std::vector<BoundExpressionId>> rows;
    rows.reserve(core.rows.size());
    impl_->result_definitions.reserve(column_count);
    std::size_t chunk_index = 0;
    for (const std::vector<ExpressionId>& syntax_row : core.rows) {
      if (syntax_row.size() != column_count) {
        return std::unexpected(BinderError(BindErrorCode::kValuesColumnCount, core.span,
                                           "all VALUES must have the same number of terms"));
      }
      const ValuesTypeInfoRange previous_rows = std::exchange(ActiveValuesTypeInfoRange(), {});
      std::vector<BoundExpressionId> row;
      row.reserve(syntax_row.size());
      const BindScope empty_scope{
          .source_columns = true,
          .result_aliases = false,
          .aggregates = AggregatePermission::kOuterOnly,
          .requires_value = requires_value && (!first_only || rows.empty()),
      };
      for (std::size_t index = 0; index < syntax_row.size(); ++index) {
        const ExpressionId expression = syntax_row[index];
        const std::size_t first_query = impl_->nested_queries.size();
        BindExpected<BoundExpressionId> bound = BindExpression(expression, empty_scope);
        if (!bound.has_value()) {
          return std::unexpected(std::move(bound.error()));
        }
        row.push_back(*bound);
        if (rows.empty()) {
          impl_->result_definitions.push_back(ResultDefinition{
              .syntax = expression,
              .has_subqueries = impl_->nested_queries.size() != first_query,
              .value_checked = empty_scope.requires_value && !binding_only_,
          });
        } else {
          ResultDefinition& definition = impl_->result_definitions[index];
          if (!first_only) {
            definition.additional_syntax.push_back(expression);
          }
          definition.has_subqueries =
              definition.has_subqueries || impl_->nested_queries.size() != first_query;
        }
      }
      if (construction_index.has_value()) {
        const auto& construction = values_constructions_[*construction_index];
        if (chunk_index + 1U < construction.chunks.size() &&
            construction.chunks[chunk_index + 1U].row_begin == rows.size()) {
          ++chunk_index;
        }
        const BoundValuesChunk& chunk = construction.chunks[chunk_index];
        if (chunk.row_begin == rows.size() &&
            chunk.schedule == BoundValuesEvaluationSchedule::kProducerEager) {
          if (auto recorded =
                  RecordValuesTypeInfoSource(*construction_index, chunk_index, core.span);
              !recorded.has_value()) {
            return recorded;
          }
        }
      }
      AppendValuesTypeInfoRange(ActiveValuesTypeInfoRange(), previous_rows);
      rows.push_back(std::move(row));
    }

    std::vector<BoundResultColumn> results;
    results.reserve(column_count);
    for (std::size_t index = 0; index < column_count; ++index) {
      const BoundExpressionId expression = rows.front()[index];
      results.push_back(BoundResultColumn{
          .expression = expression,
          .name = "column" + std::to_string(index + 1U),
          .declared_type = ExpressionDeclaredType(expression),
          .affinity = Properties(expression).affinity,
      });
    }

    auto schedule = BoundValuesEvaluationSchedule::kConsumerFiltered;
    std::vector<BoundValuesChunk> chunks;
    if (construction_index.has_value()) {
      const NativeValuesConstruction& construction = values_constructions_[*construction_index];
      schedule = construction.chunks.front().schedule;
      if (construction.chunks.size() > 1U &&
          std::ranges::any_of(construction.chunks, [](const BoundValuesChunk& chunk) {
            return chunk.schedule == BoundValuesEvaluationSchedule::kProducerEager;
          })) {
        chunks = construction.chunks;
      }
    }

    core_metadata_[active_core_] = CoreBindingMetadata{
        .source_states = {},
        .result_definitions = std::move(impl_->result_definitions),
    };
    impl_->query_cores[active_core_] = BoundValuesCore{
        .rows = std::move(rows),
        .result_columns = std::move(results),
        .schedule = schedule,
        .chunks = std::move(chunks),
    };
    return {};
  }

  [[nodiscard]] BindExpected<void> BindValuesAfterNameError(
      const ValuesCore& core, std::span<const BoundValuesChunk> chunks) {
    assert(ordinary_names_ != nullptr);
    assert(ordinary_names_->error.has_value());
    if (!chunks.empty() &&
        chunks.back().schedule == BoundValuesEvaluationSchedule::kProducerEager) {
      ordinary_names_->aborted = true;
      return std::unexpected(*ordinary_names_->error);
    }
    const std::size_t row = chunks.empty() ? 0U : chunks.back().row_begin;
    auto first =
        BindExpression(core.rows[row].front(), BindScope{
                                                   .source_columns = true,
                                                   .result_aliases = false,
                                                   .aggregates = AggregatePermission::kOuterOnly,
                                                   .requires_value = false,
                                               });
    if (!first.has_value()) {
      return std::unexpected(std::move(first.error()));
    }
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, core.span,
                                       "VALUES completed names after an inherited error"));
  }

  [[nodiscard]] BindExpected<void> BindQueryCore(const QueryCore& core,
                                                 const PreparedSelectCore& prepared) {
    if (const auto* select = std::get_if<SelectCore>(&core); select != nullptr) {
      BindExpected<void> bound = BindSelectCoreBody(*select, prepared);
      if (!bound.has_value()) {
        return bound;
      }
      BindExpected<void> group_by = BindGroupBy(*select);
      if (!group_by.has_value()) {
        return group_by;
      }
      return FinishSelectQueryCore(select->quantifier);
    }
    return BindValuesQueryCore(std::get<ValuesCore>(core));
  }

  void PublishResultColumns() {
    const auto cores = ActiveCores();
    if (cores.empty()) {
      return;
    }
    const std::span<const BoundResultColumn> leftmost = BoundCoreResultColumns(cores.front());
    ActiveQuery().output_columns.assign(leftmost.begin(), leftmost.end());
    const bool has_set_operator = std::ranges::any_of(
        ActiveQuery().compound_operators,
        [](CompoundOperator operation) { return operation != CompoundOperator::kUnionAll; });
    const bool has_explicit_order_collation =
        std::ranges::any_of(ActiveQuery().order_by,
                            [](const BoundOrderingTerm& term) { return term.explicit_collation; });
    if (!has_set_operator || !has_explicit_order_collation || cores.size() < 2U) {
      return;
    }
    const std::span<const BoundResultColumn> rightmost = BoundCoreResultColumns(cores.back());
    if (ActiveQuery().output_columns.size() != rightmost.size()) {
      return;
    }
    for (std::size_t index = 0; index < ActiveQuery().output_columns.size(); ++index) {
      ActiveQuery().output_columns[index].declared_type = rightmost[index].declared_type;
      ActiveQuery().output_columns[index].affinity = rightmost[index].affinity;
    }
  }

  [[nodiscard]] static std::string_view CompoundName(CompoundOperator operation) noexcept {
    switch (operation) {
      case CompoundOperator::kUnion:
        return "UNION";
      case CompoundOperator::kUnionAll:
        return "UNION ALL";
      case CompoundOperator::kIntersect:
        return "INTERSECT";
      case CompoundOperator::kExcept:
        return "EXCEPT";
    }
    return "UNION";
  }

  [[nodiscard]] bool CoreHasWildcard(const SelectCore& core) const {
    return std::ranges::any_of(core.result_columns, [this](const ResultColumn& result) {
      return std::holds_alternative<WildcardExpression>(
          tree_.expression(result.expression).payload);
    });
  }

  [[nodiscard]] std::optional<std::size_t> SyntacticCoreWidth(const QueryCore& core) const {
    if (const auto* select = std::get_if<SelectCore>(&core); select != nullptr) {
      return CoreHasWildcard(*select) ? std::nullopt
                                      : std::optional<std::size_t>{select->result_columns.size()};
    }
    return std::get<ValuesCore>(core).rows.front().size();
  }

  [[nodiscard]] BindExpected<void> ValidateSyntacticCompoundWidths(
      const SelectStatement& select) const {
    if (select.compounds.empty()) {
      return {};
    }
    const QueryCore* left = &select.first;
    for (const CompoundTerm& term : select.compounds) {
      const std::optional<std::size_t> left_width = SyntacticCoreWidth(*left);
      const std::optional<std::size_t> right_width = SyntacticCoreWidth(term.core);
      if (left_width.has_value() && right_width.has_value() && *left_width != *right_width) {
        return std::unexpected(BinderError(BindErrorCode::kCompoundColumnCount, term.span,
                                           "SELECTs to the left and right of " +
                                               std::string{CompoundName(term.operation)} +
                                               " do not have the same number of result columns"));
      }
      left = &term.core;
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ValidateCompoundWidths(const SelectStatement& select) const {
    const auto cores = ActiveCores();
    const std::size_t expected = BoundCoreResultColumns(cores.front()).size();
    for (std::size_t index = 1; index < cores.size(); ++index) {
      if (BoundCoreResultColumns(cores[index]).size() != expected) {
        const CompoundOperator operation = ActiveQuery().compound_operators[index - 1U];
        return std::unexpected(
            BinderError(BindErrorCode::kCompoundColumnCount, select.compounds[index - 1U].span,
                        "SELECTs to the left and right of " + std::string{CompoundName(operation)} +
                            " do not have the same number of result columns"));
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindCompoundCollations(SourceSpan span) {
    const auto cores = ActiveCores();
    const std::size_t column_count = BoundCoreResultColumns(cores.front()).size();
    ActiveQuery().compound_collations.reserve(column_count);
    for (std::size_t column = 0; column < column_count; ++column) {
      const auto selected = BoundCompoundResultCollation(cores, impl_->expressions, column);
      BindExpected<BoundCollationId> collation = selected.has_value()
                                                     ? BindExpected<BoundCollationId>{*selected}
                                                     : InternCollation("BINARY", span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      ActiveQuery().compound_collations.push_back(*collation);
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> RequireResultCollations(
      SourceSpan span, std::span<const BoundResultColumn> results) {
    for (const BoundResultColumn& result : results) {
      const ExpressionProperties properties = Properties(result.expression);
      BindExpected<BoundCollationId> collation =
          properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                           : InternCollation("BINARY", span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      BindExpected<void> required = RequireCollation(*collation, span);
      if (!required.has_value()) {
        return required;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> RequireCompoundDistinctCollations(
      const SelectStatement& select) {
    if (ActiveQuery().destination == BoundQueryDestination::kExists) {
      return {};
    }
    const auto cores = ActiveCores();
    for (std::size_t index = 0; index < cores.size(); ++index) {
      const auto* core = std::get_if<BoundSelectCore>(&cores[index]);
      if (core == nullptr || core->quantifier != SelectQuantifier::kDistinct) {
        continue;
      }
      const SourceSpan span = index == 0U
                                  ? std::get<SelectCore>(select.first).span
                                  : std::get<SelectCore>(select.compounds[index - 1U].core).span;
      BindExpected<void> required = RequireResultCollations(span, core->result_columns);
      if (!required.has_value()) {
        return required;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> RequireSetCompoundCollations(SourceSpan span) {
    const BoundQuery& query = ActiveQuery();
    if (query.compound_operators.empty()) {
      return {};
    }
    struct Range {
      std::size_t first;
      std::size_t last;
      bool ordered;
      bool limit_one;
    };
    const auto cores = ActiveCores();
    const bool wrapper = BoundQueryHasCompoundOrderWrapper(query);
    Range current{
        .first = 0,
        .last = cores.size() - 1U,
        .ordered = !wrapper && !query.order_by.empty(),
        .limit_one = !wrapper && BoundQueryHasSingleRowDemand(query, impl_->expressions),
    };
    std::vector<Range> pending;
    while (true) {
      if (current.first < current.last) {
        const CompoundOperator operation = query.compound_operators[current.last - 1U];
        const bool merge =
            BoundCompoundRequiresMerge(operation, current.ordered, current.limit_one);
        if (merge && operation != CompoundOperator::kUnionAll) {
          const auto local = cores.subspan(current.first, current.last - current.first + 1U);
          for (std::size_t column = 0; column < BoundCoreResultColumns(local.front()).size();
               ++column) {
            const auto selected = BoundCompoundResultCollation(local, impl_->expressions, column);
            auto collation = selected.has_value() ? BindExpected<BoundCollationId>{*selected}
                                                  : InternCollation("BINARY", span);
            if (!collation.has_value()) {
              return std::unexpected(std::move(collation.error()));
            }
            if (auto required = RequireCollation(*collation, span); !required.has_value()) {
              return required;
            }
          }
        }
        const auto split =
            BoundCompoundSplit(std::span<const CompoundOperator>{query.compound_operators}.subspan(
                                   current.first, current.last - current.first),
                               merge);
        assert(split.has_value());
        const std::size_t middle = current.first + *split;
        if (middle < current.last) {
          pending.push_back(Range{.first = middle,
                                  .last = current.last,
                                  .ordered = merge,
                                  .limit_one = !merge && current.limit_one});
        }
        if (current.first + 1U < middle) {
          current.last = middle - 1U;
          current.ordered = merge;
          current.limit_one = !merge && current.limit_one;
          continue;
        }
      }
      if (pending.empty()) {
        break;
      }
      current = pending.back();
      pending.pop_back();
    }
    return {};
  }

  [[nodiscard]] BindExpected<std::optional<std::string>> OrderByName(ExpressionId id) {
    const Expression& expression = tree_.expression(OrderByCore(id));
    if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
        identifier != nullptr) {
      BindExpected<DecodedNameParts> parts = NameParts(identifier->name);
      if (!parts.has_value()) {
        return std::unexpected(std::move(parts.error()));
      }
      if (parts->size() == 1U) {
        return std::optional<std::string>{std::string{parts->front()}};
      }
    } else if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
               literal != nullptr && literal->kind == LiteralKind::kString &&
               SpanText(literal->token).starts_with('"')) {
      BindExpected<std::string> name = Dequote(literal->token);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      return std::optional<std::string>{std::move(*name)};
    }
    return std::optional<std::string>{};
  }

  [[nodiscard]] static std::optional<std::size_t> FindResultName(
      std::string_view name, std::span<const BoundResultColumn> results,
      std::span<const ResultDefinition> definitions, bool generated_names = false) noexcept {
    assert(results.size() == definitions.size());
    for (std::size_t column = 0; column < results.size(); ++column) {
      if ((generated_names || definitions[column].has_native_name) &&
          NamesEqual(results[column].name, name)) {
        return column;
      }
    }
    return std::nullopt;
  }

  void ActivateQueryCore(std::size_t core_index) {
    const std::size_t global_index = ActiveQuery().core_begin + core_index;
    active_core_ = global_index;
    const CoreBindingMetadata& metadata = core_metadata_[global_index];
    source_scope_.states = metadata.source_states;
    source_scope_.column_begin = metadata.source_column_begin;
    source_scope_.column_count = metadata.source_column_count;
    source_scope_.table_sources.clear();
    if (const auto* select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
        select != nullptr) {
      source_scope_.table_sources = select->table_sources;
      active_core_is_aggregate_ = select->aggregate.has_value();
    } else {
      active_core_is_aggregate_ = false;
    }
  }

  [[nodiscard]] bool OrderByHasExplicitCollation(ExpressionId id) const noexcept {
    while (true) {
      const Expression& expression = tree_.expression(id);
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
        continue;
      }
      return std::holds_alternative<CollateExpression>(expression.payload);
    }
  }

  [[nodiscard]] bool ResultDefinitionNeedsAggregateOrderingCopy(
      const ResultDefinition& definition, const BoundResultColumn& result) const noexcept {
    return definition.has_subqueries && Properties(result.expression).references_aggregate;
  }

  [[nodiscard]] BindExpected<void> BindDirectOrderingCopy(std::size_t result_column,
                                                          SourceSpan span) {
    if (result_column >= impl_->result_columns.size() ||
        result_column >= impl_->result_definitions.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "aggregate ordering result definition is invalid"));
    }
    const ResultDefinition& definition = impl_->result_definitions[result_column];
    if (!ResultDefinitionNeedsAggregateOrderingCopy(definition,
                                                    impl_->result_columns[result_column])) {
      return ReplayValuesTypeInfo(definition.values_type_info, span);
    }
    const BindScope copy_scope{
        .source_columns = true,
        .result_aliases = false,
        .aggregates = AggregatePermission::kAllowed,
        .requires_value = ActiveQuery().destination != BoundQueryDestination::kExists,
    };
    const NameScopeView names = CurrentNameScope(copy_scope);
    auto copied = BindResultDefinitionCopy(definition, names, copy_scope, span);
    if (!copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindCompoundAggregateOrderingCopies() {
    const RestoreMode restore_type_info{
        .mode = record_values_type_info_,
        .previous = std::exchange(record_values_type_info_, false),
    };
    if (ActiveQuery().destination == BoundQueryDestination::kExists) {
      return {};
    }
    QueryBindingScope saved = SaveQueryScope(BindScope{
        .source_columns = true,
        .result_aliases = false,
        .aggregates = AggregatePermission::kAllowed,
        .requires_value = true,
    });
    BindExpected<void> registered = [&]() -> BindExpected<void> {
      const std::size_t core_count = ActiveQuery().core_count;
      const std::size_t order_count = ActiveQuery().order_by.size();
      for (std::size_t core_index = 0; core_index < core_count; ++core_index) {
        ActivateQueryCore(core_index);
        active_aggregate_phase_ = AggregateOccurrencePhase::kOrderBy;
        bool copied_definition = false;
        for (std::size_t order_index = 0; order_index < order_count; ++order_index) {
          const std::optional<std::size_t> result_column =
              ActiveQuery().order_by[order_index].result_column;
          if (!result_column.has_value()) {
            return std::unexpected(
                BinderError(BindErrorCode::kInternalInvariant, {},
                            "compound aggregate ordering has no selected result column"));
          }

          const std::size_t global_index = ActiveQuery().core_begin + core_index;
          const auto* select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
          if (select == nullptr || !select->aggregate.has_value()) {
            continue;
          }
          CoreBindingMetadata& metadata = core_metadata_[global_index];
          if (*result_column >= select->result_columns.size() ||
              *result_column >= metadata.result_definitions.size()) {
            return std::unexpected(
                BinderError(BindErrorCode::kInternalInvariant, {},
                            "compound aggregate ordering result definition is invalid"));
          }
          ResultDefinition& definition = metadata.result_definitions[*result_column];
          if (!ResultDefinitionNeedsAggregateOrderingCopy(definition,
                                                          select->result_columns[*result_column])) {
            continue;
          }

          const BindScope copy_scope{
              .source_columns = true,
              .result_aliases = false,
              .aggregates = AggregatePermission::kAllowed,
              .requires_value = true,
          };
          const NameScopeView names =
              QueryCoreNameScope(global_index, copy_scope, active_aggregate_phase_);
          const SourceSpan span = definition.syntax.has_value()
                                      ? tree_.expression(*definition.syntax).span
                                      : SourceSpan{};
          const BindingArenaCheckpoint checkpoint = SaveBindingArena();
          const std::size_t pending_begin = pending_aggregates_.size();
          auto copied = BindResultDefinitionCopy(definition, names, copy_scope, span);
          if (!copied.has_value()) {
            BindError error = std::move(copied.error());
            RestoreBindingArena(checkpoint);
            return std::unexpected(std::move(error));
          }
          std::vector<ExpressionId> local_calls;
          std::optional<SourceSpan> replay_error;
          for (const PendingAggregateInvocation& pending :
               std::span{pending_aggregates_}.subspan(pending_begin)) {
            if (pending.finalized || pending.owner_query != active_query_ ||
                pending.owner_core != global_index) {
              continue;
            }
            bool unsupported = false;
            auto dependency = [&](const BoundQueryCapture& capture) {
              if (const auto* context = std::get_if<BoundQueryContextCapture>(&capture);
                  context != nullptr) {
                unsupported = unsupported || context->query.value() > checkpoint.queries;
              } else if (const auto* aggregate =
                             std::get_if<BoundAggregateContextCapture>(&capture);
                         aggregate != nullptr) {
                unsupported = unsupported || aggregate->query != active_query_;
              }
              return !unsupported;
            };
            const auto inspect = [&](BoundExpressionId id) {
              return VisitQueryDependencies(impl_->expressions, impl_->source_columns, id,
                                            CaptureLookup(), BoundSourceDependency::kBinding,
                                            dependency);
            };
            bool valid = std::ranges::all_of(pending.invocation.arguments, inspect);
            for (const BoundOrderingTerm& ordering : pending.invocation.order_by) {
              valid = valid && inspect(ordering.expression);
            }
            if (pending.invocation.filter.has_value()) {
              valid = valid && inspect(*pending.invocation.filter);
            }
            if (!valid || unsupported) {
              replay_error = pending.invocation.span;
              break;
            }
            local_calls.push_back(pending.syntax);
          }
          RestoreBindingArena(checkpoint);
          if (replay_error.has_value()) {
            return std::unexpected(
                BinderError(BindErrorCode::kUnsupportedFeature, *replay_error,
                            "compound aggregate ordering replay is not supported"));
          }
          for (const ExpressionId local_call : local_calls) {
            const SourceSpan call_span = tree_.expression(local_call).span;
            auto replayed =
                BindExpressionTemplateCopy(local_call, names, copy_scope, call_span, true);
            if (!replayed.has_value()) {
              return std::unexpected(std::move(replayed.error()));
            }
            copied_definition = true;
          }
        }
        if (!copied_definition) {
          continue;
        }

        const std::size_t global_index = ActiveQuery().core_begin + core_index;
        auto* select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
        if (select == nullptr || !select->aggregate.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                             "compound aggregate program is unavailable"));
        }
        BoundAggregateProgram& program = *select->aggregate;
        program.invocations.reserve(program.invocations.size() + pending_aggregates_.size());
        if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::kOrderBy);
            !finalized.has_value()) {
          return finalized;
        }
        select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
        if (select == nullptr || !select->aggregate.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                             "compound aggregate program was invalidated"));
        }
        if (auto analyzed = AnalyzeAggregateLeaves(*select->aggregate,
                                                   AggregateLeafAnalysisView{
                                                       .table_sources = select->table_sources,
                                                       .result_columns = select->result_columns,
                                                       .where = select->where,
                                                       .order_by = ActiveQuery().order_by,
                                                       .order_by_uses_result_columns = true,
                                                   });
            !analyzed.has_value()) {
          return analyzed;
        }
      }
      return {};
    }();
    RestoreQueryScope(std::move(saved));
    return registered;
  }

  [[nodiscard]] BindExpected<std::optional<std::size_t>> MatchCompoundOrderByExpressions(
      ExpressionId comparable, const auto& results, const NameScopeView& names) {
    const BindingArenaCheckpoint checkpoint = SaveBindingArena();
    const RestoreOrdinaryNames restore_ordinary_names{
        .current = ordinary_names_,
        .previous = std::exchange(ordinary_names_, nullptr),
    };
    ComparisonNameState comparison;
    struct RestoreComparisonNames {
      ComparisonNameState*& current;
      ComparisonNameState* previous;
      ~RestoreComparisonNames() { current = previous; }
    };
    const RestoreComparisonNames restore_comparison{
        .current = comparison_names_,
        .previous = std::exchange(comparison_names_, &comparison),
    };
    const RestoreMode restore_type_info{
        .mode = record_values_type_info_,
        .previous = std::exchange(record_values_type_info_, false),
    };
    struct RestoreComparisonScope {
      const NameScopeView*& scope;
      const NameScopeView* previous;
      ~RestoreComparisonScope() { scope = previous; }
    };
    const RestoreComparisonScope restore_names{
        .scope = definition_name_scope_,
        .previous = std::exchange(definition_name_scope_, &names),
    };
    auto matched = [&]() -> BindExpected<std::optional<std::size_t>> {
      auto bound = BindExpression<BindingPurpose::ComparisonNames>(comparable, names.scope);
      if (!bound.has_value()) {
        if (bound.error().code == BindErrorCode::kInternalInvariant) {
          return std::unexpected(std::move(bound.error()));
        }
        return std::optional<std::size_t>{};
      }
      const auto* expression = std::get_if<BoundExpressionId>(&*bound);
      if (comparison.failed || comparison.encountered_query || expression == nullptr) {
        return std::optional<std::size_t>{};
      }
      std::size_t column = 0;
      for (const BoundExpressionId result : results) {
        auto equivalent = NativeExpressionsEquivalent(*expression, result, true);
        if (!equivalent.has_value()) {
          return std::unexpected(std::move(equivalent.error()));
        }
        if (*equivalent) {
          return std::optional<std::size_t>{column};
        }
        ++column;
      }
      return std::optional<std::size_t>{};
    }();
    RestoreBindingArena(checkpoint);
    return matched;
  }

  [[nodiscard]] BindExpected<void> MatchCompoundOrderByCore(const SelectStatement& select,
                                                            std::span<CompoundOrderMatch> matches,
                                                            std::size_t& remaining,
                                                            std::size_t core_index,
                                                            bool allow_generated_names = true) {
    ActivateQueryCore(core_index);
    const std::span<const BoundResultColumn> results =
        BoundCoreResultColumns(ActiveCores()[core_index]);
    const std::span<const ResultDefinition> definitions =
        core_metadata_[ActiveQuery().core_begin + core_index].result_definitions;
    assert(definitions.size() == results.size());
    const auto* values = std::get_if<BoundValuesCore>(&ActiveCores()[core_index]);
    const bool select_names = values == nullptr;
    const BindScope comparison_scope{
        .source_columns = true,
        .result_aliases = true,
        .outer_names = false,
        .aggregates = AggregatePermission::kAllowed,
        .requires_value = false,
        .requires_scalar_width = false,
        .purpose = BindingPurpose::ComparisonNames,
    };
    const auto match_terms = [&](const auto& compare, bool generated_names) -> BindExpected<void> {
      for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
        CompoundOrderMatch& match = matches[term_index];
        if (match.result_column.has_value()) {
          continue;
        }
        const OrderingTerm& term = select.order_by[term_index];
        if (!match.classified) {
          auto ordinal = OrderByOrdinal(term.expression);
          if (!ordinal.has_value()) {
            return std::unexpected(std::move(ordinal.error()));
          }
          if (ordinal->has_value()) {
            if (**ordinal < 1 || std::cmp_greater(**ordinal, results.size())) {
              return std::unexpected(
                  BinderError(BindErrorCode::kOrderByTermOutOfRange, term.span,
                              std::to_string(term_index + 1U) +
                                  " ORDER BY term out of range - should be between 1 and " +
                                  std::to_string(results.size())));
            }
            match.result_column = static_cast<std::size_t>(**ordinal - 1);
            --remaining;
            continue;
          }
          auto requested = OrderByName(term.expression);
          if (!requested.has_value()) {
            return std::unexpected(std::move(requested.error()));
          }
          match.requested_name = std::move(*requested);
          match.classified = true;
        }
        if ((select_names || (generated_names && allow_generated_names)) &&
            match.requested_name.has_value()) {
          match.result_column = FindResultName(*match.requested_name, results, definitions,
                                               generated_names && allow_generated_names);
        }
        if (!match.result_column.has_value()) {
          auto matched = compare(OrderByCore(term.expression));
          if (!matched.has_value()) {
            return std::unexpected(std::move(matched.error()));
          }
          match.result_column = *matched;
        }
        if (match.result_column.has_value()) {
          --remaining;
        }
      }
      return {};
    };
    const auto match_expressions = [&](const auto& expressions) {
      return match_terms(
          [&](ExpressionId comparable) {
            const NameScopeView names =
                QueryCoreNameScope(active_core_, comparison_scope, active_aggregate_phase_);
            return MatchCompoundOrderByExpressions(comparable, expressions, names);
          },
          false);
    };
    if (values == nullptr) {
      return match_expressions(results | std::views::transform(&BoundResultColumn::expression));
    }

    // Nested trials may relocate cores, but their moved vector storage stays valid.
    const std::span<const std::vector<BoundExpressionId>> rows = values->rows;
    const std::span<const BoundValuesChunk> chunks = values->chunks;
    const auto match_rows = [&](std::span<const std::vector<BoundExpressionId>> candidates,
                                BoundValuesEvaluationSchedule schedule) -> BindExpected<void> {
      if (schedule == BoundValuesEvaluationSchedule::kProducerEager && allow_generated_names) {
        const BindingArenaCheckpoint checkpoint = SaveBindingArena();
        std::optional<QueryBindingScope> saved;
        struct RestoreEagerScope {
          StatementBinder& binder;
          std::optional<QueryBindingScope>& saved;
          ~RestoreEagerScope() {
            if (saved.has_value()) {
              binder.RestoreQueryScope(std::move(*saved));
            }
          }
        };
        const RestoreEagerScope restore{.binder = *this, .saved = saved};
        std::size_t expression_begin = 0;
        auto matched = match_terms(
            [&](ExpressionId comparable) -> BindExpected<std::optional<std::size_t>> {
              if (!saved.has_value()) {
                saved.emplace(SaveQueryScope(comparison_scope));
                const SourceSpan span = tree_.expression(comparable).span;
                auto source = AllocateSourceId(span);
                if (!source.has_value()) {
                  return std::unexpected(std::move(source.error()));
                }
                const std::size_t column_begin = impl_->source_columns.size();
                constexpr std::size_t maximum = std::numeric_limits<std::uint32_t>::max();
                if (column_begin > maximum || results.size() > maximum - column_begin) {
                  return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                                     "eager comparison column ID overflow"));
                }
                source_scope_.states.clear();
                source_scope_.states.push_back(SourceState{
                    .id = *source,
                    .name = std::to_string(candidates.size()) + "-ROW VALUES CLAUSE",
                    .alias = std::nullopt,
                    .table = std::nullopt,
                    .schema_table = false,
                    .source_column_begin = column_begin,
                    .source_column_count = results.size(),
                });
                source_scope_.column_begin = column_begin;
                source_scope_.column_count = results.size();
                impl_->source_columns.reserve(column_begin + results.size());
                for (const BoundResultColumn& result : results) {
                  impl_->source_columns.push_back(
                      BoundSourceColumn{.source = *source, .name = result.name});
                }
                expression_begin = impl_->expressions.size();
                for (std::size_t column = 0; column < results.size(); ++column) {
                  auto expression = BindColumn(
                      BoundSourceColumnId{static_cast<std::uint32_t>(column_begin + column)}, span,
                      ExpressionFlagSource::ExplicitProperties);
                  if (!expression.has_value()) {
                    return std::unexpected(std::move(expression.error()));
                  }
                  assert(expression->value() == expression_begin + column);
                }
              }
              NameScopeView names =
                  QueryCoreNameScope(active_core_, comparison_scope, active_aggregate_phase_);
              names.sources = source_scope_.states;
              names.table_sources = {};
              // IDs survive nested arena relocation; producer expressions are not these outputs.
              const auto expressions =
                  std::views::iota(expression_begin, expression_begin + results.size()) |
                  std::views::transform([](std::size_t index) {
                    return BoundExpressionId{static_cast<std::uint32_t>(index)};
                  });
              return MatchCompoundOrderByExpressions(comparable, expressions, names);
            },
            true);
        if (saved.has_value()) {
          RestoreBindingArena(checkpoint);
        }
        return matched;
      }
      for (const auto& row : candidates) {
        auto matched = match_expressions(row);
        if (!matched.has_value() || remaining == 0U) {
          return matched;
        }
      }
      return {};
    };
    if (chunks.empty()) {
      return match_rows(rows, values->schedule);
    }
    for (const BoundValuesChunk& chunk : chunks) {
      auto matched = match_rows(rows.subspan(chunk.row_begin, chunk.row_count), chunk.schedule);
      if (!matched.has_value() || remaining == 0U) {
        return matched;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindCompoundOrderBy(const SelectStatement& select) {
    const std::span<const BoundResultColumn> output = BoundCoreResultColumns(ActiveCores().front());
    std::vector<CompoundOrderMatch> matches(select.order_by.size());
    std::size_t remaining = matches.size();
    for (std::size_t core_index = 0; core_index < ActiveQuery().core_count && remaining != 0U;
         ++core_index) {
      if (auto matched = MatchCompoundOrderByCore(select, matches, remaining, core_index);
          !matched.has_value()) {
        return matched;
      }
    }
    for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
      if (!matches[term_index].result_column.has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::kCompoundOrderByTerm, select.order_by[term_index].span,
                        std::to_string(term_index + 1U) +
                            " ORDER BY term does not match any column in the result set"));
      }
    }

    ActiveQuery().order_by.reserve(select.order_by.size());
    for (std::size_t term_index = 0; term_index < select.order_by.size(); ++term_index) {
      const OrderingTerm& term = select.order_by[term_index];
      const std::optional<std::size_t> result_column = matches[term_index].result_column;
      assert(result_column.has_value());
      const BoundExpressionId target = output[*result_column].expression;
      BindExpected<BoundExpressionId> expression =
          BindOrderByResultReference(term.expression, target);
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      const ExpressionProperties properties = Properties(*expression);
      const BoundCollationId collation =
          OrderByHasExplicitCollation(term.expression) && properties.collation.has_value()
              ? *properties.collation
              : ActiveQuery().compound_collations[*result_column];
      if (ActiveQuery().destination != BoundQueryDestination::kExists) {
        BindExpected<void> required = RequireCollation(collation, term.span);
        if (!required.has_value()) {
          return required;
        }
      }
      const SortOrder order =
          term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending;
      const BoundNullPlacement null_placement =
          term.null_order == NullOrder::kFirst  ? BoundNullPlacement::kFirst
          : term.null_order == NullOrder::kLast ? BoundNullPlacement::kLast
          : order == SortOrder::kDescending     ? BoundNullPlacement::kLast
                                                : BoundNullPlacement::kFirst;
      ActiveQuery().order_by.push_back(BoundOrderingTerm{
          .expression = *expression,
          .collation = collation,
          .order = order,
          .null_placement = null_placement,
          .result_column = result_column,
          .explicit_collation = OrderByHasExplicitCollation(term.expression),
      });
    }
    if (auto registered = BindCompoundAggregateOrderingCopies(); !registered.has_value()) {
      return registered;
    }
    active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
    return {};
  }

  [[nodiscard]] BindExpected<void> BindGroupBy(const SelectCore& core) {
    values_type_info_scope_.clause = ValuesTypeInfoClause::Group;
    active_group_by_.reserve(core.group_by.size());
    for (std::size_t term_index = 0; term_index < core.group_by.size(); ++term_index) {
      const ExpressionId syntax = core.group_by[term_index];
      const SourceSpan span = tree_.expression(syntax).span;
      std::optional<std::size_t> result_column;
      bool ordinal_aggregate_reference = false;
      BindExpected<std::optional<std::int64_t>> ordinal = ClassifyOrderByInteger(syntax, true);
      if (!ordinal.has_value()) {
        return std::unexpected(std::move(ordinal.error()));
      }

      BindExpected<BoundExpressionId> expression = std::unexpected(BinderError(
          BindErrorCode::kInternalInvariant, span, "GROUP BY expression was not bound"));
      if (ordinal->has_value()) {
        if (**ordinal < 1 || std::cmp_greater(**ordinal, impl_->result_columns.size())) {
          return std::unexpected(
              BinderError(BindErrorCode::kGroupByTermOutOfRange, span,
                          std::to_string(term_index + 1U) +
                              " GROUP BY term out of range - should be between 1 and " +
                              std::to_string(impl_->result_columns.size())));
        }
        result_column = static_cast<std::size_t>(**ordinal - 1);
        const ResultDefinition& definition = impl_->result_definitions[*result_column];
        ordinal_aggregate_reference =
            Properties(impl_->result_columns[*result_column].expression).references_aggregate;
        const BindScope copy_scope{
            .source_columns = true,
            .result_aliases = false,
            .aggregates = AggregatePermission::kGrouping,
        };
        const NameScopeView names = CurrentNameScope(copy_scope);
        if (definition.has_subqueries) {
          auto copied = BindResultDefinitionCopy(definition, names, copy_scope, span);
          if (!copied.has_value()) {
            return std::unexpected(std::move(copied.error()));
          }
          expression = BindOrderByResultReference(syntax, *copied);
        } else {
          if (auto validated = ValidateResultDefinition(*result_column, names, span);
              !validated.has_value()) {
            return std::unexpected(std::move(validated.error()));
          }
          expression = BindOrderByResultReference(syntax, *result_column);
        }
      } else {
        expression = BindExpression(syntax, BindScope{
                                                .source_columns = true,
                                                .result_aliases = true,
                                                .aggregates = AggregatePermission::kGrouping,
                                            });
      }
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      if (Properties(*expression).contains_aggregate || ordinal_aggregate_reference) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, span,
                        "aggregate functions are not allowed in the GROUP BY clause"));
      }

      if (!result_column.has_value()) {
        for (std::size_t index = impl_->result_columns.size(); index > 0U; --index) {
          auto equivalent = NativeExpressionsEquivalent(
              *expression, impl_->result_columns[index - 1U].expression);
          if (!equivalent.has_value()) {
            return std::unexpected(std::move(equivalent.error()));
          }
          if (*equivalent) {
            result_column = index - 1U;
            break;
          }
        }
      }

      const ExpressionProperties properties = Properties(*expression);
      BindExpected<BoundCollationId> collation =
          properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                           : InternCollation("BINARY", span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      BindExpected<void> required = RequireCollation(*collation, span);
      if (!required.has_value()) {
        return required;
      }
      active_group_by_.push_back(BoundGroupingTerm{
          .expression = *expression,
          .collation = *collation,
          .result_column = result_column,
          .ordinal_reference = ordinal->has_value(),
      });
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindLimit(const std::optional<LimitClause>& syntax,
                                             bool requires_value = true) {
    values_type_info_scope_.clause = ValuesTypeInfoClause::Limit;
    if (!syntax.has_value()) {
      return {};
    }
    const BindScope empty_scope{
        .source_columns = false,
        .result_aliases = false,
        .outer_names = false,
        .requires_value = requires_value,
        .requires_scalar_width = requires_value,
    };
    const std::size_t height = LimitExpressionHeight(
        *syntax, [this](ExpressionId id) { return ExpressionSyntaxHeight(id); });
    BindExpected<BoundExpressionId> limit = BindExpression(syntax->limit, empty_scope, height);
    if (!limit.has_value() && (ordinary_names_ == nullptr || ordinary_names_->aborted ||
                               limit.error().code == BindErrorCode::kInternalInvariant)) {
      return std::unexpected(std::move(limit.error()));
    }
    std::optional<BoundExpressionId> offset;
    if (syntax->offset.has_value()) {
      auto bound = BindExpression(*syntax->offset, empty_scope, height);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      offset = *bound;
    }
    if (ordinary_names_ != nullptr && ordinary_names_->error.has_value()) {
      return std::unexpected(*ordinary_names_->error);
    }
    if (!limit.has_value()) {
      return std::unexpected(std::move(limit.error()));
    }
    ActiveQuery().limit = BoundLimit{.limit = *limit, .offset = offset};
    return {};
  }

  [[nodiscard]] BindExpected<void> BindLimitNames(const std::optional<LimitClause>& syntax) {
    if (!syntax.has_value()) {
      return {};
    }
    OrdinaryNameState names;
    const RestoreOrdinaryNames restore_names{
        .current = ordinary_names_,
        .previous =
            std::exchange(ordinary_names_, ordinary_names_ == nullptr ? &names : ordinary_names_),
    };
    const RestoreMode restore_values{
        .mode = binding_only_,
        .previous = std::exchange(binding_only_, true),
    };
    if (ordinary_names_->error.has_value()) {
      const std::size_t height =
          BindingRootHeight(syntax->limit, LimitExpressionHeight(*syntax, [this](ExpressionId id) {
                              return ExpressionSyntaxHeight(id);
                            }));
      if (!ResolutionHeightAllowed(height)) {
        return std::unexpected(ResolutionHeightError(tree_.expression(syntax->limit).span));
      }
      ordinary_names_->aborted = true;
      return std::unexpected(*ordinary_names_->error);
    }
    return BindLimit(syntax, false);
  }

  [[nodiscard]] BindExpected<void> ValidateLimitValues(const std::optional<LimitClause>& syntax) {
    if (binding_only_ || !syntax.has_value()) {
      return {};
    }
    const BindScope empty_scope{
        .source_columns = false,
        .result_aliases = false,
        .outer_names = false,
    };
    const NameScopeView names = CurrentNameScope(empty_scope);
    if (auto limit = ValidateExpressionSyntax(syntax->limit, names, empty_scope,
                                              tree_.expression(syntax->limit).span);
        !limit.has_value()) {
      return limit;
    }
    if (syntax->offset.has_value()) {
      return ValidateExpressionSyntax(*syntax->offset, names, empty_scope,
                                      tree_.expression(*syntax->offset).span);
    }
    return {};
  }

  void ReserveOutputStorage(const SelectCore& select) {
    const std::size_t syntax_count = tree_.expressions().size();
    const std::size_t wildcard_slack = source_scope_.column_count;
    const std::size_t expression_capacity =
        syntax_count > std::numeric_limits<std::size_t>::max() - wildcard_slack
            ? syntax_count
            : syntax_count + wildcard_slack;
    const std::size_t result_capacity =
        select.result_columns.size() > std::numeric_limits<std::size_t>::max() - wildcard_slack
            ? select.result_columns.size()
            : select.result_columns.size() + wildcard_slack;
    impl_->expressions.reserve(expression_capacity);
    impl_->expression_origins.reserve(expression_capacity);
    impl_->result_columns.reserve(std::min(options_.maximum_result_columns, result_capacity));
    impl_->collations.reserve(source_scope_.column_count == std::numeric_limits<std::size_t>::max()
                                  ? source_scope_.column_count
                                  : source_scope_.column_count + 1U);
    impl_->functions.reserve(select.result_columns.size());
  }

  [[nodiscard]] bool SpanIsValid(SourceSpan span) const noexcept {
    return span.end().value() <= tree_.source().size_bytes();
  }

  [[nodiscard]] bool IdIsValid(ExpressionId id) const noexcept {
    return id.value < tree_.expressions().size();
  }

  [[nodiscard]] bool QualifiedNameIsValid(const QualifiedName& name) const noexcept {
    if (!SpanIsValid(name.span) || name.parts.empty()) {
      return false;
    }
    return std::ranges::all_of(name.parts, [this](SourceSpan part) { return SpanIsValid(part); });
  }

  [[nodiscard]] bool ValidateSelectCore(const SelectCore& core) const noexcept {
    if (!SpanIsValid(core.span) || core.result_columns.empty()) {
      return false;
    }
    for (const ResultColumn& result : core.result_columns) {
      if (!SpanIsValid(result.span) || !IdIsValid(result.expression) ||
          (result.alias.has_value() && !SpanIsValid(*result.alias))) {
        return false;
      }
    }
    if (core.from.size() > kMaximumSelectSources ||
        !std::ranges::all_of(core.from, [this](const TableSource& source) {
          const bool valid_target =
              source.subquery.has_value()
                  ? (source.subquery->value < tree_.select_queries().size() &&
                     source.subquery_span.has_value() && SpanIsValid(*source.subquery_span))
                  : QualifiedNameIsValid(source.name);
          return SpanIsValid(source.span) && valid_target &&
                 (!source.alias.has_value() || SpanIsValid(*source.alias)) &&
                 (!source.on.has_value() || IdIsValid(*source.on)) &&
                 (!source.using_clause.has_value() ||
                  (SpanIsValid(source.using_clause->span) &&
                   std::ranges::all_of(source.using_clause->columns,
                                       [this](SourceSpan column) { return SpanIsValid(column); })));
        })) {
      return false;
    }
    if (core.where.has_value() && !IdIsValid(*core.where)) {
      return false;
    }
    if (!std::ranges::all_of(core.group_by, [this](ExpressionId id) { return IdIsValid(id); })) {
      return false;
    }
    return !core.having.has_value() || IdIsValid(*core.having);
  }

  [[nodiscard]] bool ValidateQueryCore(const QueryCore& core) const noexcept {
    if (const auto* select = std::get_if<SelectCore>(&core); select != nullptr) {
      return ValidateSelectCore(*select);
    }
    const auto* values = std::get_if<ValuesCore>(&core);
    if (values == nullptr || !SpanIsValid(values->span) || values->rows.empty()) {
      return false;
    }
    for (const std::vector<ExpressionId>& row : values->rows) {
      if (row.empty() ||
          !std::ranges::all_of(row, [this](ExpressionId id) { return IdIsValid(id); })) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] bool ValidateWithClause(const WithClause& with) const noexcept {
    if (!SpanIsValid(with.span) || with.expressions.empty()) {
      return false;
    }
    for (const CommonTableExpression& cte : with.expressions) {
      if (!SpanIsValid(cte.span) || !SpanIsValid(cte.name) || !SpanIsValid(cte.query_span) ||
          cte.query.value >= tree_.select_queries().size()) {
        return false;
      }
      for (const SourceSpan column : cte.columns) {
        if (!SpanIsValid(column)) {
          return false;
        }
      }
    }
    return true;
  }

  [[nodiscard]] bool ValidateTree(const SelectStatement& select) const noexcept {
    if (!SpanIsValid(select.span) || !ValidateQueryCore(select.first)) {
      return false;
    }
    if (select.with_clause.has_value() && !ValidateWithClause(*select.with_clause)) {
      return false;
    }
    for (const CompoundTerm& term : select.compounds) {
      if (!SpanIsValid(term.span) || !ValidateQueryCore(term.core)) {
        return false;
      }
    }
    for (const OrderingTerm& term : select.order_by) {
      if (!SpanIsValid(term.span) || !IdIsValid(term.expression)) {
        return false;
      }
    }
    if (select.limit.has_value() &&
        (!SpanIsValid(select.limit->span) || !IdIsValid(select.limit->limit) ||
         (select.limit->offset.has_value() && !IdIsValid(*select.limit->offset)))) {
      return false;
    }
    for (const Expression& expression : tree_.expressions()) {
      if (!SpanIsValid(expression.span) || !ValidateExpression(expression)) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] bool ValidateExpression(const Expression& expression) const noexcept {
    if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
        literal != nullptr) {
      return SpanIsValid(literal->token);
    }
    if (const auto* variable = std::get_if<VariableExpression>(&expression.payload);
        variable != nullptr) {
      return SpanIsValid(variable->token);
    }
    if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
        identifier != nullptr) {
      return QualifiedNameIsValid(identifier->name);
    }
    if (const auto* wildcard = std::get_if<WildcardExpression>(&expression.payload);
        wildcard != nullptr) {
      return SpanIsValid(wildcard->asterisk) &&
             (!wildcard->qualifier.has_value() || QualifiedNameIsValid(*wildcard->qualifier));
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload); unary != nullptr) {
      return SpanIsValid(unary->operator_span) && IdIsValid(unary->operand);
    }
    if (const auto* binary = std::get_if<BinaryExpression>(&expression.payload);
        binary != nullptr) {
      return SpanIsValid(binary->operator_span) && IdIsValid(binary->left) &&
             IdIsValid(binary->right);
    }
    if (const auto* call = std::get_if<FunctionCallExpression>(&expression.payload);
        call != nullptr) {
      return QualifiedNameIsValid(call->name) &&
             std::ranges::all_of(call->arguments,
                                 [this](ExpressionId id) { return IdIsValid(id); }) &&
             std::ranges::all_of(call->order_by,
                                 [this](const OrderingTerm& term) {
                                   return SpanIsValid(term.span) && IdIsValid(term.expression);
                                 }) &&
             (!call->filter.has_value() || IdIsValid(*call->filter));
    }
    if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
        collate != nullptr) {
      return IdIsValid(collate->operand) && SpanIsValid(collate->keyword) &&
             SpanIsValid(collate->collation);
    }
    if (const auto* cast = std::get_if<CastExpression>(&expression.payload); cast != nullptr) {
      return IdIsValid(cast->operand) && SpanIsValid(cast->as_keyword) &&
             SpanIsValid(cast->type_name);
    }
    if (const auto* null_test = std::get_if<NullTestExpression>(&expression.payload);
        null_test != nullptr) {
      return IdIsValid(null_test->operand) && SpanIsValid(null_test->operator_span);
    }
    if (const auto* between = std::get_if<BetweenExpression>(&expression.payload);
        between != nullptr) {
      return IdIsValid(between->operand) && IdIsValid(between->low) && IdIsValid(between->high) &&
             SpanIsValid(between->operator_span) && SpanIsValid(between->and_span);
    }
    if (const auto* case_expr = std::get_if<CaseExpression>(&expression.payload);
        case_expr != nullptr) {
      return !case_expr->branches.empty() &&
             (!case_expr->base.has_value() || IdIsValid(*case_expr->base)) &&
             std::ranges::all_of(case_expr->branches,
                                 [this](const CaseWhenClause& branch) {
                                   return IdIsValid(branch.when) && IdIsValid(branch.then);
                                 }) &&
             (!case_expr->else_expression.has_value() || IdIsValid(*case_expr->else_expression));
    }
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
        parenthesized != nullptr) {
      return IdIsValid(parenthesized->inner);
    }
    if (const auto* subquery = std::get_if<SubqueryExpression>(&expression.payload);
        subquery != nullptr) {
      return subquery->query.value < tree_.select_queries().size() &&
             (subquery->kind == SubqueryKind::kScalar || subquery->kind == SubqueryKind::kExists ||
              subquery->kind == SubqueryKind::kMembership);
    }
    if (const auto* membership = std::get_if<InExpression>(&expression.payload);
        membership != nullptr) {
      return IdIsValid(membership->operand) && SpanIsValid(membership->operator_span) &&
             SpanIsValid(membership->list_span) &&
             !std::holds_alternative<WildcardExpression>(
                 tree_.expression(membership->operand).payload) &&
             std::ranges::all_of(membership->values,
                                 [this](ExpressionId id) { return IdIsValid(id); });
    }
    return false;
  }

  [[nodiscard]] static std::string_view SpanText(const SyntaxTree& tree, SourceSpan span) noexcept {
    return SourceSpanText(tree, span);
  }

  [[nodiscard]] std::string_view SpanText(SourceSpan span) const noexcept {
    return SourceSpanText(tree_, span);
  }

  [[nodiscard]] static BindExpected<std::string> Dequote(const SyntaxTree& tree, SourceSpan span) {
    return DequoteSourceToken(tree, span);
  }

  [[nodiscard]] BindExpected<std::string> Dequote(SourceSpan span) const {
    return DequoteSourceToken(tree_, span);
  }

  [[nodiscard]] BindExpected<DecodedNameParts> NameParts(const QualifiedName& name) const {
    return DecodeQualifiedName(tree_, name);
  }

  [[nodiscard]] BindExpected<void> AssignParameter(const ParameterOccurrence& occurrence,
                                                   ParameterAssignmentState& assignment) {
    auto& named_slots = assignment.named_slots;
    auto& maximum_slot = assignment.maximum_slot;
    const std::string_view token = SpanText(occurrence.span);
    std::size_t slot = 0;
    std::optional<std::string> name;
    if (token == "?") {
      if (maximum_slot >= options_.maximum_parameters) {
        return std::unexpected(BinderError(BindErrorCode::kParameterLimitExceeded, occurrence.span,
                                           "too many SQL variables"));
      }
      slot = maximum_slot + 1U;
    } else if (token.size() > 1U && token.front() == '?') {
      std::uint64_t parsed = 0;
      const auto conversion =
          std::from_chars(token.data() + 1, token.data() + token.size(), parsed, 10);
      if (conversion.ec != std::errc{} || conversion.ptr != token.data() + token.size() ||
          parsed == 0U || parsed > options_.maximum_parameters) {
        return std::unexpected(BinderError(BindErrorCode::kInvalidVariableNumber, occurrence.span,
                                           "variable number must be between ?1 and ?" +
                                               std::to_string(options_.maximum_parameters)));
      }
      slot = static_cast<std::size_t>(parsed);
      name = std::string{token};
    } else {
      {
        const std::string probe{token};
        if (named_slots.has_value()) {
          const auto existing = named_slots->find(probe);
          if (existing != named_slots->end()) {
            slot = existing->second;
          }
        }
      }
      if (slot == 0) {
        if (maximum_slot >= options_.maximum_parameters) {
          return std::unexpected(BinderError(BindErrorCode::kParameterLimitExceeded,
                                             occurrence.span, "too many SQL variables"));
        }
        slot = maximum_slot + 1U;
        if (!named_slots.has_value()) {
          named_slots.emplace();
        }
        named_slots->emplace(std::string{token}, slot);
      }
      name = std::string{token};
    }

    maximum_slot = std::max(maximum_slot, slot);
    if (impl_->parameters.size() < maximum_slot) {
      impl_->parameters.resize(maximum_slot);
    }
    if (name.has_value() && !impl_->parameters[slot - 1U].name.has_value()) {
      impl_->parameters[slot - 1U].name = std::move(*name);
    }
    parameter_bindings_[occurrence.expression.value] =
        BoundParameterId{static_cast<std::uint32_t>(slot - 1U)};
    return {};
  }

  [[nodiscard]] BindExpected<void> AssignParameters() {
    const bool needs_construction =
        std::ranges::any_of(tree_.expressions(), [](const Expression& expression) {
          const auto* binary = std::get_if<BinaryExpression>(&expression.payload);
          return std::holds_alternative<FunctionCallExpression>(expression.payload) ||
                 std::holds_alternative<InExpression>(expression.payload) ||
                 std::holds_alternative<SubqueryExpression>(expression.payload) ||
                 (binary != nullptr &&
                  (binary->op == BinaryOperator::kAnd || binary->op == BinaryOperator::kIs ||
                   binary->op == BinaryOperator::kIsNot));
        });
    if (needs_construction) {
      return NormalizeConstruction();
    }
    std::vector<ParameterOccurrence> occurrences;
    for (std::size_t index = 0; index < tree_.expressions().size(); ++index) {
      const Expression& expression = tree_.expressions()[index];
      const auto* variable = std::get_if<VariableExpression>(&expression.payload);
      if (variable != nullptr) {
        occurrences.push_back(ParameterOccurrence{
            .expression = ExpressionId{index},
            .span = variable->token,
        });
      }
    }
    std::ranges::sort(occurrences, {}, [](const ParameterOccurrence& occurrence) {
      return occurrence.span.begin().value();
    });

    ParameterAssignmentState assignment;
    for (const ParameterOccurrence& occurrence : occurrences) {
      if (auto assigned = AssignParameter(occurrence, assignment); !assigned.has_value()) {
        return assigned;
      }
    }
    return {};
  }

  [[nodiscard]] bool ConstructionHasSubquery(ExpressionId id) const noexcept {
    return !syntax_normalization_.empty() && syntax_normalization_[id.value].has_subquery;
  }

  [[nodiscard]] bool ConstructionHasFunction(ExpressionId id,
                                             bool children_have_function = false) const {
    if (!syntax_normalization_.empty()) {
      return syntax_normalization_[id.value].has_local_function;
    }
    return ExpressionHasLocalFunction(tree_.expression(id), [children_have_function](ExpressionId) {
      return children_have_function;
    });
  }

  [[nodiscard]] ConstructionProperties ActiveConstruction() const noexcept {
    return ConstructionProperties{
        .has_subquery_flag = active_syntax_query_flag_,
        .has_function_flag = active_syntax_function_flag_,
        .on_origin = active_on_origin_,
    };
  }

  [[nodiscard]] ConstructionProperties InputConstruction(
      BoundExpressionId left, BoundExpressionId right,
      std::optional<BoundOnOrigin> on_origin) const noexcept {
    const auto& left_properties = impl_->expressions[left.value()].properties;
    const auto& right_properties = impl_->expressions[right.value()].properties;
    return ConstructionProperties{
        .has_subquery_flag =
            left_properties.has_subquery_flag || right_properties.has_subquery_flag,
        .has_function_flag =
            left_properties.has_function_flag || right_properties.has_function_flag,
        .on_origin = on_origin,
    };
  }

  [[nodiscard]] bool IsParserTimeConstant(ExpressionId id,
                                          ParserConstantMode mode = ParserConstantMode::Normal) {
    struct Frame {
      ExpressionId syntax;
      std::size_t next_child = 0;
      bool entered = false;
    };
    compiler_detail::ContinuationStack<Frame> pending;
    Frame current{.syntax = id};
    std::optional<bool> result;
    while (true) {
      if (result.has_value()) {
        if (pending.empty()) {
          return *result;
        }
        current = pending.Pop();
        if (!*result) {
          continue;
        }
        result.reset();
      }
      if (!current.entered) {
        current.entered = true;
        result = ParserConstantTerminal(current.syntax, mode);
        if (result.has_value()) {
          continue;
        }
      }
      if (const auto child = ParserConstantChild(current.syntax, current.next_child, mode);
          child.has_value()) {
        ++current.next_child;
        pending.Push(Frame{current});
        current = Frame{.syntax = *child};
        continue;
      }
      result = FinishParserConstant(current.syntax);
    }
  }

  [[nodiscard]] std::optional<bool> ParserConstantTerminal(ExpressionId id,
                                                           ParserConstantMode mode) {
    if (syntax_normalization_[id.value].constant != ParserConstant::None) {
      return true;
    }
    const Expression& expression = tree_.expression(id);
    return std::visit(
        [&](const auto& payload) -> std::optional<bool> {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression>) {
            if (payload.kind == LiteralKind::kTrue || payload.kind == LiteralKind::kFalse) {
              syntax_normalization_[id.value].constant = payload.kind == LiteralKind::kTrue
                                                             ? ParserConstant::TrueBoolean
                                                             : ParserConstant::FalseBoolean;
              return true;
            }
            if (payload.kind == LiteralKind::kString && SpanText(payload.token).starts_with('"')) {
              return false;
            }
            return payload.kind != LiteralKind::kCurrentDate &&
                   payload.kind != LiteralKind::kCurrentTime &&
                   payload.kind != LiteralKind::kCurrentTimestamp;
          } else if constexpr (std::is_same_v<Payload, VariableExpression>) {
            return true;
          } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
            if (payload.name.parts.size() == 1U) {
              const auto name = SpanText(payload.name.parts.front());
              if (NamesEqual(name, "true") || NamesEqual(name, "false")) {
                syntax_normalization_[id.value].constant = NamesEqual(name, "true")
                                                               ? ParserConstant::TrueBoolean
                                                               : ParserConstant::FalseBoolean;
                return true;
              }
            }
            return false;
          } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                               std::is_same_v<Payload, CollateExpression> ||
                               std::is_same_v<Payload, CastExpression> ||
                               std::is_same_v<Payload, NullTestExpression> ||
                               std::is_same_v<Payload, BetweenExpression> ||
                               std::is_same_v<Payload, CaseExpression> ||
                               std::is_same_v<Payload, ParenthesizedExpression>) {
            return std::nullopt;
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            if (mode == ParserConstantMode::NoIs &&
                (payload.op == BinaryOperator::kIs || payload.op == BinaryOperator::kIsNot)) {
              const auto* right = std::get_if<LiteralExpression>(
                  &ParenthesesTransparentExpression(payload.right).payload);
              if (right != nullptr && right->kind == LiteralKind::kNull) {
                return std::nullopt;
              }
              return false;
            }
            return std::nullopt;
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            return syntax_normalization_[id.value].membership == InSyntaxForm::EmptyDiscarded
                       ? std::optional{true}
                       : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
            if (payload.filter.has_value()) {
              // Native EP_WinFunc prunes before argument boolean normalization.
              return false;
            }
            return std::nullopt;
          } else {
            return false;
          }
        },
        expression.payload);
  }

  [[nodiscard]] std::optional<ExpressionId> ParserConstantChild(ExpressionId id, std::size_t index,
                                                                ParserConstantMode mode) const {
    const auto& payload = tree_.expression(id).payload;
    if (const auto* function = std::get_if<FunctionCallExpression>(&payload); function != nullptr) {
      return index < function->arguments.size() ? std::optional{function->arguments[index]}
                                                : std::nullopt;
    }
    if (const auto* binary = std::get_if<BinaryExpression>(&payload);
        binary != nullptr && mode == ParserConstantMode::NoIs &&
        (binary->op == BinaryOperator::kIs || binary->op == BinaryOperator::kIsNot)) {
      return index == 0U ? std::optional{binary->left} : std::nullopt;
    }
    return SyntaxHeightChild(id, index);
  }

  [[nodiscard]] bool FinishParserConstant(ExpressionId id) {
    const auto* function = std::get_if<FunctionCallExpression>(&tree_.expression(id).payload);
    if (function == nullptr) {
      return true;
    }
    auto parts = NameParts(function->name);
    if (!parts.has_value() || parts->size() != 1U) {
      return false;
    }
    const auto name = parts->front();
    if (FunctionNameExists(name)) {
      const auto resolved = environment_.functions().Resolve(name, function->arguments.size());
      if (resolved.has_value()) {
        return (*resolved)->is_deterministic();
      }
    }
    return SpecialScalarAcceptsArgumentCount(SelectSpecialScalar(name), name,
                                             function->arguments.size());
  }

  [[nodiscard]] std::optional<SourceSpan> FirstConstructionCollation(
      std::span<const ExpressionId> children) const noexcept {
    for (const ExpressionId child : children) {
      const auto& collation = syntax_normalization_[child.value].explicit_collation;
      if (collation.has_value()) {
        return collation;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] BindExpected<void> NormalizeExpressionConstruction(ExpressionId id) {
    const std::size_t index = id.value;
    const auto& expression = tree_.expressions()[index];
    if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
        literal != nullptr) {
      if (auto validated = ValidateLiteralToken(
              *literal, std::holds_alternative<CreateTableStatement>(tree_.statement()));
          !validated.has_value()) {
        return validated;
      }
    }
    auto& normalized = syntax_normalization_[index];
    normalized.has_subquery = std::visit(
        [this](const auto& payload) -> bool {
          using Payload = std::decay_t<decltype(payload)>;
          const auto child_has_subquery = [this](ExpressionId child) {
            return ConstructionHasSubquery(child);
          };
          if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
            return true;
          } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                               std::is_same_v<Payload, CastExpression> ||
                               std::is_same_v<Payload, NullTestExpression>) {
            return child_has_subquery(payload.operand);
          } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
            return child_has_subquery(payload.operand) || child_has_subquery(payload.low) ||
                   child_has_subquery(payload.high);
          } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
            if (payload.base.has_value() && child_has_subquery(*payload.base)) {
              return true;
            }
            for (const CaseWhenClause& branch : payload.branches) {
              if (child_has_subquery(branch.when) || child_has_subquery(branch.then)) {
                return true;
              }
            }
            return payload.else_expression.has_value() &&
                   child_has_subquery(*payload.else_expression);
          } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            return child_has_subquery(payload.inner);
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            return child_has_subquery(payload.left) || child_has_subquery(payload.right);
          } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
            return std::ranges::any_of(payload.arguments, child_has_subquery);
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            return child_has_subquery(payload.operand) ||
                   std::ranges::any_of(payload.values, child_has_subquery);
          } else {
            return false;
          }
        },
        expression.payload);
    normalized.has_local_function =
        ExpressionHasLocalFunction(expression, [this](ExpressionId child) {
          return syntax_normalization_[child.value].has_local_function;
        });
    if (const auto* function = std::get_if<FunctionCallExpression>(&expression.payload);
        function != nullptr && function->arguments.size() > options_.maximum_function_arguments &&
        !HasWildcardArgument(*function)) {
      auto parts = NameParts(function->name);
      if (!parts.has_value()) {
        return std::unexpected(std::move(parts.error()));
      }
      return ValidateFunctionArgumentCount(function->arguments.size(), expression.span,
                                           parts->front());
    }
    if (const auto* membership = std::get_if<InExpression>(&expression.payload);
        membership != nullptr) {
      normalized.explicit_collation =
          syntax_normalization_[membership->operand.value].explicit_collation;
      if (!normalized.explicit_collation.has_value()) {
        normalized.explicit_collation = FirstConstructionCollation(membership->values);
      }
      if (membership->values.empty()) {
        normalized.membership = membership->has_local_function ? InSyntaxForm::EmptyPreserved
                                                               : InSyntaxForm::EmptyDiscarded;
        if (!membership->has_local_function) {
          normalized.constant =
              membership->negated ? ParserConstant::TrueBoolean : ParserConstant::FalseBoolean;
        }
      } else if (membership->values.size() == 1U &&
                 IsParserTimeConstant(membership->values.front())) {
        normalized.membership = InSyntaxForm::SingletonEquality;
      }
    } else if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
               literal != nullptr && literal->kind == LiteralKind::kInteger &&
               IntegerLiteralTruthHint(SpanText(literal->token)) == BoundTruthHint::kAlwaysFalse) {
      normalized.constant = ParserConstant::FalseInteger;
    } else if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
               unary != nullptr) {
      normalized.unary_positive = unary->op == UnaryOperator::kPositive;
      normalized.explicit_collation =
          syntax_normalization_[unary->operand.value].explicit_collation;
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expression.payload);
               binary != nullptr) {
      normalized.explicit_collation =
          FirstConstructionCollation(std::array{binary->left, binary->right});
      const auto known_false = [this](ExpressionId child) {
        const auto constant = syntax_normalization_[child.value].constant;
        return constant == ParserConstant::FalseBoolean || constant == ParserConstant::FalseInteger;
      };
      if (binary->op == BinaryOperator::kAnd && !normalized.has_local_function &&
          (known_false(binary->left) || known_false(binary->right))) {
        normalized.constant = ParserConstant::FalseInteger;
      } else if ((binary->op == BinaryOperator::kIs || binary->op == BinaryOperator::kIsNot) &&
                 IsParserFoldedNullTestOperand(binary->left)) {
        const auto* right = std::get_if<LiteralExpression>(
            &ParenthesesTransparentExpression(binary->right).payload);
        if (right != nullptr && right->kind == LiteralKind::kNull) {
          normalized.constant = binary->op == BinaryOperator::kIs ? ParserConstant::FalseInteger
                                                                  : ParserConstant::TrueInteger;
        }
      }
    } else if (const auto* parenthesized =
                   std::get_if<ParenthesizedExpression>(&expression.payload);
               parenthesized != nullptr) {
      normalized.unary_positive = syntax_normalization_[parenthesized->inner.value].unary_positive;
      normalized.constant = syntax_normalization_[parenthesized->inner.value].constant;
      normalized.explicit_collation =
          syntax_normalization_[parenthesized->inner.value].explicit_collation;
    } else if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
               collate != nullptr) {
      normalized.explicit_collation = collate->collation;
    } else if (const auto* cast = std::get_if<CastExpression>(&expression.payload);
               cast != nullptr) {
      normalized.explicit_collation = syntax_normalization_[cast->operand.value].explicit_collation;
    } else if (const auto* null_test = std::get_if<NullTestExpression>(&expression.payload);
               null_test != nullptr) {
      normalized.explicit_collation =
          syntax_normalization_[null_test->operand.value].explicit_collation;
    } else if (const auto* between = std::get_if<BetweenExpression>(&expression.payload);
               between != nullptr) {
      normalized.explicit_collation =
          FirstConstructionCollation(std::array{between->operand, between->low, between->high});
    } else if (const auto* case_expr = std::get_if<CaseExpression>(&expression.payload);
               case_expr != nullptr) {
      if (case_expr->base.has_value()) {
        normalized.explicit_collation =
            syntax_normalization_[case_expr->base->value].explicit_collation;
      }
      for (const CaseWhenClause& branch : case_expr->branches) {
        if (normalized.explicit_collation.has_value()) {
          break;
        }
        normalized.explicit_collation =
            FirstConstructionCollation(std::array{branch.when, branch.then});
      }
      if (!normalized.explicit_collation.has_value() && case_expr->else_expression.has_value()) {
        normalized.explicit_collation =
            syntax_normalization_[case_expr->else_expression->value].explicit_collation;
      }
    } else if (const auto* function = std::get_if<FunctionCallExpression>(&expression.payload);
               function != nullptr) {
      normalized.explicit_collation = FirstConstructionCollation(function->arguments);
    }
    if (normalized.constant != ParserConstant::None) {
      normalized.explicit_collation.reset();
      normalized.has_subquery = false;
    }
    const std::size_t height = ComputeExpressionSyntaxHeight(
        ExpressionId{index}, [this](ExpressionId child) -> std::size_t {
          return syntax_normalization_[child.value].construction_height;
        });
    if (auto admitted = ValidateResolutionHeight(height, expression.span); !admitted.has_value()) {
      return admitted;
    }
    normalized.construction_height = static_cast<std::uint16_t>(height);
    return {};
  }

  template <typename Visitor>
  void VisitSyntaxQueryCores(Visitor&& visitor) const {
    const auto visit_query = [&](const SelectStatement& query) {
      visitor(query.first);
      for (const CompoundTerm& term : query.compounds) {
        visitor(term.core);
      }
    };
    if (const auto* root = std::get_if<SelectStatement>(&tree_.statement()); root != nullptr) {
      visit_query(*root);
    }
    for (const SelectStatement& query : tree_.select_queries()) {
      visit_query(query);
    }
  }

  [[nodiscard]] bool HasMultirowValues() const {
    bool found = false;
    VisitSyntaxQueryCores([&](const QueryCore& core) {
      const auto* values = std::get_if<ValuesCore>(&core);
      found = found || (values != nullptr && values->rows.size() > 1U);
    });
    return found;
  }

  [[nodiscard]] BindExpected<void> PrepareConstructionValuesRow(
      const ValuesCore& core, std::size_t row, BoundValuesProducerId producer,
      ExpressionPreparationPhase phase = ExpressionPreparationPhase::Ordinary) {
    if (core.rows[row].size() > options_.maximum_result_columns) {
      return std::unexpected(BinderError(BindErrorCode::kResultColumnLimitExceeded, core.span,
                                         "too many columns in result set"));
    }
    struct RestorePreparationPhase {
      ExpressionPreparationPhase& phase;
      ExpressionPreparationPhase previous;
      ~RestorePreparationPhase() { phase = previous; }
    };
    const RestorePreparationPhase restore{
        .phase = preparation_phase_,
        .previous = std::exchange(preparation_phase_, phase),
    };
    if (phase == ExpressionPreparationPhase::Ordinary) {
      if (auto prepared = PrepareSources(SourceRowPreparation{.expressions = core.rows[row]});
          !prepared.has_value()) {
        return prepared;
      }
    }
    const BindScope scope{
        .source_columns = false,
        .result_aliases = false,
        .aggregates = AggregatePermission::kProhibited,
    };
    for (std::size_t column = 0; column < core.rows[row].size(); ++column) {
      const ExpressionId expression = core.rows[row][column];
      auto& cached = syntax_normalization_[expression.value].construction_binding;
      if (!cached.has_value()) {
        auto bound = BindExpression(expression, scope);
        if (!bound.has_value()) {
          return std::unexpected(std::move(bound.error()));
        }
        auto& roots = impl_->native_values_generation_roots;
        if (roots.size() == roots.max_size()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                             tree_.expression(expression).span,
                                             "VALUES generation root count overflow"));
        }
        roots.push_back(BoundValuesGenerationRoot{
            .expression = *bound,
            .producer = producer,
            .column = column,
            .phase = phase == ExpressionPreparationPhase::IncomingValues
                         ? BoundValuesGenerationPhase::IncomingRow
                         : BoundValuesGenerationPhase::FirstRow,
        });
        cached = *bound;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ConstructValuesRow(NativeValuesConstruction& construction,
                                                      std::size_t row) {
    const ValuesCore& core = *construction.syntax;
    if (row == 0U) {
      construction.chunks.push_back(BoundValuesChunk{
          .row_begin = 0,
          .row_count = 1,
          .schedule = BoundValuesEvaluationSchedule::kConsumerFiltered,
      });
      return {};
    }
    const auto constant_row = [&](std::size_t index, ParserConstantMode mode) {
      return std::ranges::all_of(core.rows[index], [&](ExpressionId expression) {
        return IsParserTimeConstant(expression, mode);
      });
    };
    bool coroutine = constant_row(row, ParserConstantMode::NoIs);
    if (construction.in_cte_body &&
        core.rows[row].size() != core.rows[construction.current_row].size()) {
      coroutine = false;
    }
    auto producer = construction.producer;
    if (coroutine && !producer.has_value()) {
      // Admitted pre-resolution constant syntax has no CAST/column affinity.
      coroutine = constant_row(construction.current_row, ParserConstantMode::Normal);
      if (coroutine) {
        if (next_values_producer_id_ == std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, core.span,
                                             "native VALUES producer ID overflow"));
        }
        producer = BoundValuesProducerId{next_values_producer_id_++};
        if (auto prepared = PrepareConstructionValuesRow(core, construction.current_row, *producer);
            !prepared.has_value()) {
          return prepared;
        }
      }
    }
    if (!coroutine) {
      construction.producer.reset();
      construction.current_row = row;
      construction.chunks.push_back(BoundValuesChunk{
          .row_begin = row,
          .row_count = 1,
          .schedule = BoundValuesEvaluationSchedule::kConsumerFiltered,
      });
      return {};
    }
    if (core.rows[row].size() != core.rows[construction.current_row].size()) {
      return std::unexpected(BinderError(BindErrorCode::kValuesColumnCount, core.span,
                                         "all VALUES must have the same number of terms"));
    }
    if (!producer.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, core.span,
                                         "native VALUES producer identity is missing"));
    }
    if (auto prepared = PrepareConstructionValuesRow(core, row, *producer,
                                                     ExpressionPreparationPhase::IncomingValues);
        !prepared.has_value()) {
      return prepared;
    }
    BoundValuesChunk& chunk = construction.chunks.back();
    chunk.schedule = BoundValuesEvaluationSchedule::kProducerEager;
    ++chunk.row_count;
    construction.producer = producer;
    return {};
  }

  [[nodiscard]] BindExpected<void> NormalizeConstruction() {
    syntax_normalization_.resize(tree_.expressions().size());
    std::vector<NativeConstructionEvent> events;
    std::size_t event_count = tree_.expressions().size();
    bool overflow = event_count > events.max_size();
    std::vector<SourceSpan> cte_query_spans;
    const auto collect_with = [&](const std::optional<WithClause>& with) {
      if (!with.has_value()) {
        return;
      }
      for (const CommonTableExpression& cte : with->expressions) {
        cte_query_spans.push_back(cte.query_span);
      }
    };
    if (const auto* select = std::get_if<SelectStatement>(&tree_.statement()); select != nullptr) {
      collect_with(select->with_clause);
    } else if (const auto* insert = std::get_if<InsertStatement>(&tree_.statement());
               insert != nullptr) {
      collect_with(insert->with_clause);
    } else if (const auto* update = std::get_if<UpdateStatement>(&tree_.statement());
               update != nullptr) {
      collect_with(update->with_clause);
    } else if (const auto* del = std::get_if<DeleteStatement>(&tree_.statement()); del != nullptr) {
      collect_with(del->with_clause);
    }
    for (const SelectStatement& query : tree_.select_queries()) {
      collect_with(query.with_clause);
    }
    const auto span_in_cte = [&](SourceSpan span) {
      return std::ranges::any_of(cte_query_spans, [&](SourceSpan outer) {
        return span.begin() >= outer.begin() && span.end() <= outer.end();
      });
    };
    VisitSyntaxQueryCores([&](const QueryCore& core) {
      const auto* values = std::get_if<ValuesCore>(&core);
      if (overflow || values == nullptr || values->rows.size() < 2U) {
        return;
      }
      if (values->rows.size() > events.max_size() - event_count ||
          values_constructions_.size() == values_constructions_.max_size()) {
        overflow = true;
        return;
      }
      event_count += values->rows.size();
      values_constructions_.push_back(NativeValuesConstruction{
          .syntax = values,
          .in_cte_body = span_in_cte(values->span),
      });
    });
    if (overflow) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "native construction event count overflow"));
    }
    events.reserve(event_count);
    for (std::size_t index = 0; index < tree_.expressions().size(); ++index) {
      events.push_back(NativeConstructionEvent{
          .source_end = tree_.expressions()[index].span.end().value(),
          .expression = ExpressionId{index},
      });
    }
    for (std::size_t index = 0; index < values_constructions_.size(); ++index) {
      auto& construction = values_constructions_[index];
      construction.chunks.reserve(construction.syntax->rows.size());
      for (std::size_t row = 0; row < construction.syntax->rows.size(); ++row) {
        std::size_t end = 0;
        for (const ExpressionId expression : construction.syntax->rows[row]) {
          end = std::max(end, tree_.expression(expression).span.end().value());
        }
        events.push_back(NativeConstructionEvent{
            .source_end = end,
            .values = index,
            .row = row,
        });
      }
    }
    std::ranges::sort(events, [](const NativeConstructionEvent& left,
                                 const NativeConstructionEvent& right) {
      if (left.source_end != right.source_end) {
        return left.source_end < right.source_end;
      }
      if (left.expression.has_value() != right.expression.has_value()) {
        return left.expression.has_value();
      }
      if (left.expression.has_value()) {
        return left.expression->value < right.expression->value;
      }
      return left.values < right.values || (left.values == right.values && left.row < right.row);
    });
    ParameterAssignmentState parameters;
    for (const NativeConstructionEvent& event : events) {
      if (event.expression.has_value()) {
        const ExpressionId expression = *event.expression;
        if (const auto* variable =
                std::get_if<VariableExpression>(&tree_.expression(expression).payload);
            variable != nullptr) {
          if (auto assigned = AssignParameter(
                  ParameterOccurrence{.expression = expression, .span = variable->token},
                  parameters);
              !assigned.has_value()) {
            return assigned;
          }
        }
        if (auto normalized = NormalizeExpressionConstruction(expression);
            !normalized.has_value()) {
          return normalized;
        }
      } else if (auto row = ConstructValuesRow(values_constructions_[event.values], event.row);
                 !row.has_value()) {
        return row;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<BoundSourceId> AllocateSourceId(SourceSpan span) {
    if (next_source_id_ == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound source ID overflow"));
    }
    return BoundSourceId{next_source_id_++};
  }

  [[nodiscard]] std::string_view InternSourceString(std::string value) {
    impl_->owned_source_strings.push_front(std::move(value));
    return impl_->owned_source_strings.front();
  }

  [[nodiscard]] BindExpected<void> PropagateChildCaptures(BoundQueryId child_id, SourceSpan span) {
    const std::vector<BoundQueryCapture> child_captures = Query(child_id).captures;
    auto& captures = ActiveQuery().captures;
    for (const BoundQueryCapture& dependency : child_captures) {
      if (const auto* source = std::get_if<BoundSourceCapture>(&dependency); source != nullptr) {
        if (!OwnsActiveSource(source->identity.source) &&
            FindSourceCapture(std::span{captures}, source->identity) == nullptr) {
          captures.emplace_back(BoundSourceCapture{.identity = source->identity});
        }
      } else if (const auto* context = std::get_if<BoundQueryContextCapture>(&dependency);
                 context != nullptr) {
        const bool recorded = std::ranges::any_of(captures, [context](const auto& capture) {
          const auto* existing = std::get_if<BoundQueryContextCapture>(&capture);
          return existing != nullptr && existing->query == context->query;
        });
        if (context->query != active_query_ && !recorded) {
          captures.emplace_back(*context);
        }
      } else {
        const auto aggregate = std::get<BoundAggregateContextCapture>(dependency);
        if (aggregate.query != active_query_) {
          if (const auto merged = MergeAggregateContextCapture(captures, aggregate);
              !merged.has_value()) {
            return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                               "derived table aggregate capture is invalid"));
          }
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<BoundQueryId> BindDerivedTableQuery(SelectQueryId syntax_query,
                                                                 SourceSpan span) {
    if (syntax_query.value >= tree_.select_queries().size() ||
        query_binding_base_ > query_bindings_.size() ||
        syntax_query.value >= query_bindings_.size() - query_binding_base_) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "query binding cache index is invalid"));
    }
    const std::size_t binding_index = query_binding_base_ + syntax_query.value;
    if (!query_bindings_[binding_index].has_value()) {
      if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(
            BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
      }
      const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
      impl_->nested_queries.push_back(BoundQuery{
          .id = id,
          .parent = active_query_,
          .destination = BoundQueryDestination::kMaterialized,
      });
      BindExpected<void> bound;
      {
        QueryBindingScope saved = SaveQueryScope(BindScope{});
        struct RestoreDerivedScope {
          StatementBinder& binder;
          QueryBindingScope& saved;
          const NameScopeView* definition_scope;
          std::optional<std::size_t> recursive_table;
          ~RestoreDerivedScope() {
            binder.active_recursive_table_ = recursive_table;
            binder.definition_name_scope_ = definition_scope;
            binder.RestoreQueryScope(std::move(saved));
          }
        };
        const RestoreDerivedScope restore{
            .binder = *this,
            .saved = saved,
            .definition_scope = std::exchange(definition_name_scope_, nullptr),
            .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
        };
        // Derived tables may reference enclosing queries, never sibling FROM sources.
        outer_scope_ = saved.outer;
        active_query_ = id;
        active_syntax_query_flag_ = false;
        active_syntax_function_flag_ = false;
        active_on_origin_.reset();
        bound = BindQueryWithSourceTypeInfo(tree_.select_query(syntax_query), false, syntax_query);
      }
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      query_bindings_[binding_index] = id;
    }
    const BoundQueryId query_id = query_bindings_[binding_index].value_or(BoundQueryId{0});
    if (auto propagated = PropagateChildCaptures(query_id, span); !propagated.has_value()) {
      return std::unexpected(std::move(propagated.error()));
    }
    return query_id;
  }

  static constexpr std::size_t kMaximumCteExpansionDepth = 32U;
  static constexpr std::size_t kMaximumExpandedCteQueries = 512U;

  [[nodiscard]] BindExpected<BoundQueryId> BindNonRecursiveCteQuery(CteRef cte_ref,
                                                                    SourceSpan span) {
    const ActiveCteEntry cte = CteEntry(cte_ref);
    if (cte.query.value >= tree_.select_queries().size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "CTE syntax query index is invalid"));
    }
    if (expanding_ctes_.size() >= kMaximumCteExpansionDepth ||
        impl_->nested_queries.size() >= kMaximumExpandedCteQueries) {
      return std::unexpected(BinderError(BindErrorCode::kExpressionDepthExceeded, span,
                                         "CTE expansion depth limit exceeded"));
    }
    if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
    }
    const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = id,
        .parent = active_query_,
        .destination = BoundQueryDestination::kMaterialized,
    });
    BindExpected<void> bound;
    {
      QueryBindingScope saved = SaveQueryScope(BindScope{});
      const std::size_t saved_binding_base = query_binding_base_;
      const std::size_t new_binding_base = query_bindings_.size();
      query_bindings_.resize(new_binding_base + tree_.select_queries().size());
      query_binding_base_ = new_binding_base;
      struct RestoreCteBindingScope {
        StatementBinder& binder;
        QueryBindingScope& saved;
        const NameScopeView* definition_scope;
        std::optional<std::size_t> cte_scope;
        std::optional<std::size_t> recursive_table;
        std::size_t binding_base;
        std::size_t binding_size;
        ~RestoreCteBindingScope() {
          binder.expanding_ctes_.pop_back();
          while (binder.query_bindings_.size() > binding_size) {
            binder.query_bindings_.pop_back();
          }
          binder.query_binding_base_ = binding_base;
          binder.active_recursive_table_ = recursive_table;
          binder.active_cte_scope_ = cte_scope;
          binder.definition_name_scope_ = definition_scope;
          binder.RestoreQueryScope(std::move(saved));
        }
      };
      expanding_ctes_.push_back(cte.query);
      const RestoreCteBindingScope restore{
          .binder = *this,
          .saved = saved,
          .definition_scope = std::exchange(definition_name_scope_, nullptr),
          .cte_scope = std::exchange(active_cte_scope_, cte.scope_id),
          .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
          .binding_base = saved_binding_base,
          .binding_size = new_binding_base,
      };
      outer_scope_ = saved.outer;
      active_query_ = id;
      active_syntax_query_flag_ = false;
      active_syntax_function_flag_ = false;
      active_on_origin_.reset();
      bound = BindQueryWithSourceTypeInfo(tree_.select_query(cte.query), false, cte.query);
    }
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    if (!cte.explicit_columns.empty() &&
        Query(id).output_columns.size() != cte.explicit_columns.size()) {
      return std::unexpected(BinderError(
          BindErrorCode::kColumnCountMismatch, cte.span,
          "table " + cte.name + " has " + std::to_string(Query(id).output_columns.size()) +
              " values for " + std::to_string(cte.explicit_columns.size()) + " columns"));
    }
    if (auto propagated = PropagateChildCaptures(id, span); !propagated.has_value()) {
      return std::unexpected(std::move(propagated.error()));
    }
    return id;
  }

  [[nodiscard]] BindExpected<std::optional<BoundCollationId>> ExplicitOrderByCollation(
      ExpressionId id) {
    std::optional<SourceSpan> collation_span;
    while (true) {
      const auto& payload = tree_.expression(id).payload;
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
      } else if (const auto* collate = std::get_if<CollateExpression>(&payload);
                 collate != nullptr) {
        if (!collation_span.has_value()) {
          collation_span = collate->collation;
        }
        id = collate->operand;
      } else {
        break;
      }
    }
    if (!collation_span.has_value()) {
      return std::optional<BoundCollationId>{};
    }
    auto collation = InternSyntaxCollation(*collation_span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    return std::optional<BoundCollationId>{*collation};
  }

  [[nodiscard]] BindExpected<std::vector<BoundRecursiveOrderTerm>> BindRecursiveOrderBy(
      const SelectStatement& query, BoundQueryId base_id, BoundQueryId step_id,
      std::span<const BoundCollationId> column_collations) {
    std::vector<BoundRecursiveOrderTerm> terms;
    if (query.order_by.empty()) {
      return terms;
    }
    std::vector<CompoundOrderMatch> matches(query.order_by.size());
    std::size_t remaining = matches.size();
    {
      QueryBindingScope saved = SaveQueryScope(BindScope{});
      struct RestoreOrderScope {
        StatementBinder& binder;
        QueryBindingScope& saved;
        ~RestoreOrderScope() { binder.RestoreQueryScope(std::move(saved)); }
      };
      const RestoreOrderScope restore{.binder = *this, .saved = saved};

      active_query_ = base_id;
      const std::size_t base_core_count = Query(base_id).core_count;
      for (std::size_t core_index = 0; core_index < base_core_count && remaining != 0U;
           ++core_index) {
        if (auto matched = MatchCompoundOrderByCore(query, matches, remaining, core_index, false);
            !matched.has_value()) {
          return std::unexpected(std::move(matched.error()));
        }
      }
      if (remaining != 0U) {
        active_query_ = step_id;
        if (auto matched = MatchCompoundOrderByCore(query, matches, remaining, 0U, false);
            !matched.has_value()) {
          return std::unexpected(std::move(matched.error()));
        }
      }
    }
    for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
      if (!matches[term_index].result_column.has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::kCompoundOrderByTerm, query.order_by[term_index].span,
                        std::to_string(term_index + 1U) +
                            " ORDER BY term does not match any column in the result set"));
      }
    }

    terms.reserve(query.order_by.size());
    for (std::size_t term_index = 0; term_index < query.order_by.size(); ++term_index) {
      const OrderingTerm& term = query.order_by[term_index];
      const std::optional<std::size_t> matched_column = matches[term_index].result_column;
      if (!matched_column.has_value() || *matched_column >= column_collations.size()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, term.span,
                                           "matched recursive ORDER BY column is out of range"));
      }
      auto explicit_collation = ExplicitOrderByCollation(term.expression);
      if (!explicit_collation.has_value()) {
        return std::unexpected(std::move(explicit_collation.error()));
      }
      const BoundCollationId collation = explicit_collation->has_value()
                                             ? **explicit_collation
                                             : column_collations[*matched_column];
      if (auto required = RequireCollation(collation, term.span); !required.has_value()) {
        return std::unexpected(std::move(required.error()));
      }
      const SortOrder order =
          term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending;
      const BoundNullPlacement null_placement =
          term.null_order == NullOrder::kFirst  ? BoundNullPlacement::kFirst
          : term.null_order == NullOrder::kLast ? BoundNullPlacement::kLast
          : order == SortOrder::kDescending     ? BoundNullPlacement::kLast
                                                : BoundNullPlacement::kFirst;
      terms.push_back(BoundRecursiveOrderTerm{
          .column_index = static_cast<std::uint32_t>(*matched_column),
          .collation = collation,
          .order = order,
          .null_placement = null_placement,
      });
    }
    return terms;
  }

  [[nodiscard]] BindExpected<BoundQueryId> BindRecursiveCteQuery(CteRef cte_ref, SourceSpan span) {
    const ActiveCteEntry cte = CteEntry(cte_ref);
    if (cte.query.value >= tree_.select_queries().size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "recursive CTE syntax query index is invalid"));
    }
    if (expanding_ctes_.size() >= kMaximumCteExpansionDepth ||
        impl_->nested_queries.size() + 3U > kMaximumExpandedCteQueries) {
      return std::unexpected(BinderError(BindErrorCode::kExpressionDepthExceeded, span,
                                         "CTE expansion depth limit exceeded"));
    }
    const SelectStatement& query = tree_.select_query(cte.query);
    if (query.compounds.empty() ||
        !std::holds_alternative<SelectCore>(query.compounds.back().core)) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "recursive CTE must end with a SELECT core"));
    }
    const PreparedQuerySources& cte_prepared = query_source_preparations_[cte.query.value];
    if (!cte_prepared.expanded || cte_prepared.compounds.size() != query.compounds.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "recursive CTE prepared sources are missing"));
    }
    if (impl_->nested_queries.size() > std::numeric_limits<std::uint32_t>::max() - 3U) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
    }
    const BoundQueryId rec_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = rec_id,
        .parent = active_query_,
        .destination = BoundQueryDestination::kMaterialized,
    });
    const BoundQueryId base_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = base_id,
        .parent = rec_id,
        .destination = BoundQueryDestination::kMaterialized,
    });
    const BoundQueryId step_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = step_id,
        .parent = rec_id,
        .destination = BoundQueryDestination::kMaterialized,
    });

    const std::size_t step_index = query.compounds.size() - 1U;
    const CompoundTerm& step_term = query.compounds[step_index];
    const bool union_distinct = step_term.operation == CompoundOperator::kUnion;
    const auto& step_core = std::get<SelectCore>(step_term.core);

    BindExpected<void> bound = [&]() -> BindExpected<void> {
      QueryBindingScope saved = SaveQueryScope(BindScope{});
      const std::size_t saved_binding_base = query_binding_base_;
      const std::size_t new_binding_base = query_bindings_.size();
      query_bindings_.resize(new_binding_base + tree_.select_queries().size());
      query_binding_base_ = new_binding_base;
      ValuesTypeInfoScope saved_values_type_info = std::exchange(values_type_info_scope_, {});
      struct RestoreRecursiveScope {
        StatementBinder& binder;
        QueryBindingScope& saved;
        const NameScopeView* definition_scope;
        std::optional<std::size_t> cte_scope;
        std::optional<std::size_t> recursive_table;
        ValuesTypeInfoScope& values_type_info;
        std::size_t values_work_begin;
        bool retain_values_work = false;
        std::size_t binding_base;
        std::size_t binding_size;
        ~RestoreRecursiveScope() {
          binder.expanding_ctes_.pop_back();
          binder.values_type_info_scope_ = values_type_info;
          if (!retain_values_work) {
            while (binder.values_type_info_work_.size() > values_work_begin) {
              binder.values_type_info_work_.pop_back();
            }
          }
          while (binder.query_bindings_.size() > binding_size) {
            binder.query_bindings_.pop_back();
          }
          binder.query_binding_base_ = binding_base;
          binder.active_recursive_table_ = recursive_table;
          binder.active_cte_scope_ = cte_scope;
          binder.definition_name_scope_ = definition_scope;
          binder.RestoreQueryScope(std::move(saved));
        }
      };
      expanding_ctes_.push_back(cte.query);
      RestoreRecursiveScope restore{
          .binder = *this,
          .saved = saved,
          .definition_scope = std::exchange(definition_name_scope_, nullptr),
          .cte_scope = std::exchange(active_cte_scope_, cte.scope_id),
          .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
          .values_type_info = saved_values_type_info,
          .values_work_begin = values_type_info_work_.size(),
          .binding_base = saved_binding_base,
          .binding_size = new_binding_base,
      };
      if (query.with_clause.has_value()) {
        if (auto pushed = PushCteScope(*query.with_clause); !pushed.has_value()) {
          return std::unexpected(std::move(pushed.error()));
        }
      }

      // 1. Bind base query (first + compounds[0 .. step_index - 1]).
      outer_scope_ = saved.outer;
      active_query_ = base_id;
      active_syntax_query_flag_ = false;
      active_syntax_function_flag_ = false;
      active_on_origin_.reset();
      const std::size_t base_begin = impl_->query_cores.size();
      const std::size_t base_count = step_index + 1U;
      ActiveQuery().core_begin = base_begin;
      ActiveQuery().core_count = base_count;
      ActiveQuery().compound_operators.reserve(step_index);
      impl_->query_cores.resize(base_begin + base_count);
      core_metadata_.resize(base_begin + base_count);
      active_core_ = base_begin;
      if (step_index == 0U && std::holds_alternative<SelectCore>(query.first)) {
        const auto& first_select = std::get<SelectCore>(query.first);
        if (auto body = BindSelectCoreBody(first_select, cte_prepared.first); !body.has_value()) {
          return body;
        }
        if (auto group = BindGroupBy(first_select); !group.has_value()) {
          return group;
        }
        if (first_select.quantifier == SelectQuantifier::kDistinct) {
          if (auto distinct = RequireResultCollations(first_select.span, impl_->result_columns);
              !distinct.has_value()) {
            return distinct;
          }
        }
        if (auto finished = FinishSelectQueryCore(first_select.quantifier); !finished.has_value()) {
          return finished;
        }
      } else {
        if (auto first = BindQueryCore(query.first, cte_prepared.first); !first.has_value()) {
          return first;
        }
        for (std::size_t index = 0; index < step_index; ++index) {
          const CompoundTerm& term = query.compounds[index];
          ActiveQuery().compound_operators.push_back(term.operation);
          active_core_ = base_begin + index + 1U;
          if (auto core = BindQueryCore(term.core, cte_prepared.compounds[index]);
              !core.has_value()) {
            return core;
          }
        }
        if (step_index > 0U) {
          if (auto widths = ValidateCompoundWidths(query); !widths.has_value()) {
            return widths;
          }
          if (auto collations = BindCompoundCollations(query.span); !collations.has_value()) {
            return collations;
          }
          if (auto distinct = RequireCompoundDistinctCollations(query); !distinct.has_value()) {
            return distinct;
          }
          if (auto set_collations = RequireSetCompoundCollations(query.span);
              !set_collations.has_value()) {
            return set_collations;
          }
        }
      }
      if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
        return validated;
      }
      PublishResultColumns();
      if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
        return finalized;
      }
      if (!values_constructions_.empty()) {
        FinishValuesTypeInfoCore();
      }

      const BoundQuery& base_query = Query(base_id);
      const std::size_t col_count = base_query.output_columns.size();
      if (!cte.explicit_columns.empty() && cte.explicit_columns.size() != col_count) {
        return std::unexpected(
            BinderError(BindErrorCode::kColumnCountMismatch, cte.span,
                        "table " + cte.name + " has " + std::to_string(col_count) + " values for " +
                            std::to_string(cte.explicit_columns.size()) + " columns"));
      }

      // Build recursive working table column metadata from the bound base query.
      RecursiveWorkingTableState working{.cte = cte_ref, .direct_from_allowed = true};
      if (!cte.explicit_columns.empty()) {
        working.column_names = cte.explicit_columns;
      } else {
        auto prepared_names = PrepareDerivedTableColumns(cte.query);
        if (!prepared_names.has_value()) {
          return std::unexpected(std::move(prepared_names.error()));
        }
        working.column_names = std::move(*prepared_names);
      }
      working.column_affinities.reserve(col_count);
      working.column_declared_types.reserve(col_count);
      working.column_collations.reserve(col_count);
      const std::span<const BoundResultColumn> base_leftmost =
          BoundCoreResultColumns(impl_->query_cores[base_query.core_begin]);
      for (std::size_t index = 0; index < col_count; ++index) {
        working.column_affinities.push_back(DerivedColumnAffinity(base_query, index));
        working.column_declared_types.push_back(base_query.output_columns[index].declared_type);
        std::string collation_name = "BINARY";
        if (index < base_leftmost.size()) {
          if (const auto collation = Properties(base_leftmost[index].expression).collation;
              collation.has_value()) {
            collation_name = impl_->collations[collation->value()].name;
          }
        }
        working.column_collations.push_back(std::move(collation_name));
      }

      // 2. Bind recursive step query (compounds.back()), rebinding once if the step branch
      //    narrows any working-table column affinity (e.g. INT UNION ALL TEXT -> NONE).
      const auto bind_step_pass =
          [&](const RecursiveWorkingTableState& working_state) -> BindExpected<std::size_t> {
        source_scope_ = {};
        impl_->result_columns.clear();
        impl_->result_definitions.clear();
        impl_->where.reset();
        active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
        active_core_is_aggregate_ = false;
        active_group_by_.clear();
        active_having_.reset();
        outer_scope_ = saved.outer;
        active_query_ = step_id;
        active_syntax_query_flag_ = false;
        active_syntax_function_flag_ = false;
        active_on_origin_.reset();
        active_recursive_table_ = recursive_tables_.size();
        recursive_tables_.push_back(working_state);

        const std::size_t step_begin = impl_->query_cores.size();
        ActiveQuery().core_begin = step_begin;
        ActiveQuery().core_count = 1U;
        impl_->query_cores.resize(step_begin + 1U);
        core_metadata_.resize(step_begin + 1U);
        active_core_ = step_begin;
        if (auto body = BindSelectCoreBody(step_core, cte_prepared.compounds[step_index]);
            !body.has_value()) {
          return std::unexpected(std::move(body.error()));
        }
        if (active_core_is_aggregate_) {
          return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, step_core.span,
                                             "recursive aggregate queries not supported"));
        }
        if (auto group = BindGroupBy(step_core); !group.has_value()) {
          return std::unexpected(std::move(group.error()));
        }
        if (step_core.quantifier == SelectQuantifier::kDistinct) {
          if (auto distinct = RequireResultCollations(step_core.span, impl_->result_columns);
              !distinct.has_value()) {
            return std::unexpected(std::move(distinct.error()));
          }
        }
        if (auto finished = FinishSelectQueryCore(step_core.quantifier); !finished.has_value()) {
          return std::unexpected(std::move(finished.error()));
        }
        const RecursiveWorkingTableState* bound_rec = ActiveRecursiveTable();
        if (bound_rec == nullptr || bound_rec->bound_reference_count != 1U) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, step_core.span,
                                             "recursive step did not bind its working table"));
        }
        active_recursive_table_.reset();
        if (BoundCoreResultColumns(impl_->query_cores[step_begin]).size() != col_count) {
          return std::unexpected(BinderError(BindErrorCode::kCompoundColumnCount, step_term.span,
                                             "SELECTs to the left and right of " +
                                                 std::string{CompoundName(step_term.operation)} +
                                                 " do not have the same number of result columns"));
        }
        if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        PublishResultColumns();
        if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
          return std::unexpected(std::move(finalized.error()));
        }
        return step_begin;
      };

      active_query_ = step_id;
      const BindingArenaCheckpoint step_checkpoint = SaveBindingArena();
      const ValuesTypeInfoScope step_saved_type_info = values_type_info_scope_;
      const std::size_t step_values_work_begin = values_type_info_work_.size();
      auto step_begin = bind_step_pass(working);
      if (!step_begin.has_value()) {
        return std::unexpected(std::move(step_begin.error()));
      }
      {
        const auto base_span = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
            Query(base_id).core_begin, Query(base_id).core_count);
        const auto step_span = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
            Query(step_id).core_begin, Query(step_id).core_count);
        std::vector<TypeAffinity> combined_affinities;
        combined_affinities.reserve(col_count);
        for (std::size_t index = 0; index < col_count; ++index) {
          combined_affinities.push_back(
              DerivedColumnAffinityFromCores(base_span, index, step_span));
        }
        if (combined_affinities != working.column_affinities) {
          RestoreBindingArena(step_checkpoint);
          values_type_info_scope_ = step_saved_type_info;
          values_type_info_work_.resize(step_values_work_begin);
          Query(step_id) = BoundQuery{
              .id = step_id,
              .parent = rec_id,
              .destination = BoundQueryDestination::kMaterialized,
          };
          working.column_affinities = std::move(combined_affinities);
          step_begin = bind_step_pass(working);
          if (!step_begin.has_value()) {
            return std::unexpected(std::move(step_begin.error()));
          }
        }
      }
      if (!values_constructions_.empty()) {
        FinishValuesTypeInfoCore();
      }

      // 3. Assemble rec_id (collations, ORDER BY, LIMIT, output_columns, captures).
      source_scope_ = {};
      impl_->result_columns.clear();
      impl_->result_definitions.clear();
      impl_->where.reset();
      active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
      active_core_is_aggregate_ = false;
      active_group_by_.clear();
      active_having_.reset();
      outer_scope_ = saved.outer;
      active_query_ = rec_id;
      active_syntax_query_flag_ = false;
      active_syntax_function_flag_ = false;
      active_on_origin_.reset();

      std::vector<BoundCollationId> column_collations;
      column_collations.reserve(col_count);
      const auto base_cores = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
          Query(base_id).core_begin, Query(base_id).core_count);
      const auto step_results = BoundCoreResultColumns(impl_->query_cores[*step_begin]);
      for (std::size_t col = 0; col < col_count; ++col) {
        std::optional<BoundCollationId> selected =
            BoundCompoundResultCollation(base_cores, impl_->expressions, col);
        if (!selected.has_value()) {
          selected = Properties(step_results[col].expression).collation;
        }
        BindExpected<BoundCollationId> collation = selected.has_value()
                                                       ? BindExpected<BoundCollationId>{*selected}
                                                       : InternCollation("BINARY", query.span);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        column_collations.push_back(*collation);
      }

      std::vector<BoundCollationId> union_collations;
      if (union_distinct) {
        union_collations = column_collations;
        for (const BoundCollationId collation : union_collations) {
          if (auto required = RequireCollation(collation, query.span); !required.has_value()) {
            return required;
          }
        }
      }

      auto order_by = BindRecursiveOrderBy(query, base_id, step_id, column_collations);
      if (!order_by.has_value()) {
        return std::unexpected(std::move(order_by.error()));
      }

      if (auto limit = BindLimit(query.limit); !limit.has_value()) {
        return limit;
      }
      const std::optional<BoundLimit> recursive_limit =
          std::exchange(ActiveQuery().limit, std::nullopt);

      ActiveQuery().output_columns = Query(base_id).output_columns;
      ActiveQuery().recursive = std::make_unique<BoundRecursiveQuery>(BoundRecursiveQuery{
          .base_query = base_id,
          .step_query = step_id,
          .union_distinct = union_distinct,
          .union_collations = std::move(union_collations),
          .order_by = std::move(*order_by),
          .limit = recursive_limit,
      });

      if (auto propagated = PropagateChildCaptures(base_id, span); !propagated.has_value()) {
        return propagated;
      }
      if (auto propagated = PropagateChildCaptures(step_id, span); !propagated.has_value()) {
        return propagated;
      }
      if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
        return finalized;
      }
      if (!values_constructions_.empty()) {
        FinishValuesTypeInfoCore();
        AppendValuesTypeInfoRange(
            saved_values_type_info.clauses[static_cast<std::size_t>(saved_values_type_info.clause)],
            values_type_info_scope_.completed_cores);
        restore.retain_values_work = true;
      }
      return {};
    }();
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    if (auto propagated = PropagateChildCaptures(rec_id, span); !propagated.has_value()) {
      return std::unexpected(std::move(propagated.error()));
    }
    return rec_id;
  }

  [[nodiscard]] BindExpected<BoundQueryId> BindSourceSubquery(
      const TableSourceDefinition& definition, const TableSource& source) {
    if (definition.cte.has_value()) {
      return CteEntry(*definition.cte).recursive_ref_count == 1U
                 ? BindRecursiveCteQuery(*definition.cte, source.span)
                 : BindNonRecursiveCteQuery(*definition.cte, source.span);
    }
    if (!source.subquery.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, source.span,
                                         "subquery source has no syntax query"));
    }
    return BindDerivedTableQuery(*source.subquery, source.span);
  }

  [[nodiscard]] BindExpected<void> BindSource(const SelectCore& select,
                                              const PreparedSelectCore& prepared) {
    assert(select.from.size() == prepared.sources.size());
    if (select.from.empty()) {
      source_scope_.column_begin = impl_->source_columns.size();
      source_scope_.column_count = 0;
      return {};
    }
    std::vector<std::optional<BoundQueryId>> bound_subqueries(select.from.size());
    for (std::size_t index = 0; index < select.from.size(); ++index) {
      const TableSourceDefinition& definition = prepared.sources[index].definition;
      if (definition.kind == BoundSourceKind::kSubquery) {
        auto query_id = BindSourceSubquery(definition, select.from[index]);
        if (!query_id.has_value()) {
          return std::unexpected(std::move(query_id.error()));
        }
        bound_subqueries[index] = *query_id;
      }
    }
    source_scope_.column_begin = impl_->source_columns.size();
    source_scope_.table_sources.reserve(select.from.size());
    source_scope_.states.reserve(select.from.size());
    for (std::size_t index = 0; index < select.from.size(); ++index) {
      auto bound = BindTableSource(select.from[index], prepared.sources[index].definition,
                                   bound_subqueries[index]);
      if (!bound.has_value()) {
        return bound;
      }
    }
    source_scope_.column_count = impl_->source_columns.size() - source_scope_.column_begin;
    if (auto* active_rec = ActiveRecursiveTable(); active_rec != nullptr) {
      active_rec->direct_from_allowed = false;
    }
    return {};
  }

  [[nodiscard]] BoundSourceColumnId JoinedColumnRepresentative(
      BoundSourceColumnId id) const noexcept {
    return impl_->source_columns[id.value()].merged_into.value_or(id);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindJoinedValue(BoundSourceColumnId id,
                                                                SourceSpan span,
                                                                ExpressionFlagSource flag_source) {
    const auto& value = impl_->source_columns[id.value()].joined_value;
    if (value.has_value()) {
      return AppendExpression(span, BoundAliasReferenceExpression{.target = *value},
                              Properties(*value), flag_source);
    }
    return BindColumn(id, span, flag_source);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendJoinedCoalesce(
      std::vector<BoundExpressionId> arguments, SourceSpan span, ExpressionFlagSource flag_source,
      bool has_function_flag) {
    if (arguments.size() < 2U) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "joined coalesce requires multiple contributors"));
    }
    ExpressionProperties properties = Properties(arguments.front());
    properties.has_subquery_flag = std::ranges::any_of(
        arguments,
        [this](BoundExpressionId argument) { return Properties(argument).has_subquery_flag; });
    properties.has_function_flag = has_function_flag;
    return AppendExpression(span, BoundCoalesceExpression{.arguments = std::move(arguments)},
                            properties, flag_source);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendJoinedCoalesce(
      BoundExpressionId left, BoundExpressionId right, SourceSpan span,
      ExpressionFlagSource flag_source) {
    BoundExpressionId target = left;
    while (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
               &impl_->expressions[target.value()].payload)) {
      target = alias->target;
    }
    std::vector<BoundExpressionId> arguments;
    if (const auto* coalesce =
            std::get_if<BoundCoalesceExpression>(&impl_->expressions[target.value()].payload);
        coalesce != nullptr) {
      arguments = coalesce->arguments;
    } else {
      arguments.push_back(left);
    }
    arguments.push_back(right);
    return AppendJoinedCoalesce(std::move(arguments), span, flag_source, false);
  }

  [[nodiscard]] bool JoinedValueMatches(BoundSourceColumnId column, BoundExpressionId value) const {
    struct Frame {
      BoundExpressionId expression;
      std::size_t next_argument = 0;
    };
    compiler_detail::ContinuationStack<Frame> pending;
    Frame current{.expression = value};
    while (true) {
      const auto& payload = impl_->expressions[current.expression.value()].payload;
      if (const auto* leaf = std::get_if<BoundColumnExpression>(&payload); leaf != nullptr) {
        if (JoinedColumnRepresentative(leaf->column) != JoinedColumnRepresentative(column)) {
          return false;
        }
      } else if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
                 alias != nullptr) {
        current.expression = alias->target;
        continue;
      } else if (const auto* coalesce = std::get_if<BoundCoalesceExpression>(&payload);
                 coalesce != nullptr) {
        if (current.next_argument < coalesce->arguments.size()) {
          const auto child = coalesce->arguments[current.next_argument++];
          if (current.next_argument < coalesce->arguments.size()) {
            pending.Push(Frame{current});
          }
          current = Frame{.expression = child};
          continue;
        }
      } else {
        return false;
      }
      if (pending.empty()) {
        return true;
      }
      current = pending.Pop();
    }
  }

  template <typename Column>
  [[nodiscard]] static std::optional<std::size_t> FindNamedSourceColumn(
      std::string_view name, std::span<const Column> columns) noexcept {
    for (std::size_t index = 0; index < columns.size(); ++index) {
      if (NamesEqual(columns[index].name, name)) {
        return index;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::size_t> FindSourceColumn(const TableSourceDefinition& source,
                                                            std::string_view name) const noexcept {
    if (source.table.has_value()) {
      const auto column = catalog_->FindColumn(*source.table, name);
      return column.has_value() ? std::optional{column->value} : std::nullopt;
    }
    if (source.kind == BoundSourceKind::kSubquery ||
        source.kind == BoundSourceKind::kRecursiveWorkingTable) {
      for (std::size_t index = 0; index < source.subquery_columns.size(); ++index) {
        if (NamesEqual(source.subquery_columns[index], name)) {
          return index;
        }
      }
      return std::nullopt;
    }
    assert(source.kind == BoundSourceKind::kSchemaTable);
    return FindNamedSourceColumn(name, std::span<const SchemaColumnDefinition>{kSchemaColumns});
  }

  [[nodiscard]] const CatalogTable* SourceCatalogTable(
      const TableSourceDefinition& definition) const noexcept {
    if (definition.kind == BoundSourceKind::kSchemaTable ||
        definition.kind == BoundSourceKind::kSubquery ||
        definition.kind == BoundSourceKind::kRecursiveWorkingTable) {
      assert(!definition.table.has_value());
      return nullptr;
    }
    assert(definition.kind == BoundSourceKind::kCatalogTable);
    assert(definition.table.has_value());
    return &catalog_->table(*definition.table);
  }

  [[nodiscard]] std::string_view PreparedColumnName(const PreparedTableSource& source,
                                                    std::size_t column) const noexcept {
    if (source.definition.kind == BoundSourceKind::kSubquery ||
        source.definition.kind == BoundSourceKind::kRecursiveWorkingTable) {
      return source.definition.subquery_columns[column];
    }
    const CatalogTable* table = SourceCatalogTable(source.definition);
    return table != nullptr ? table->columns[column].name : kSchemaColumns[column].name;
  }

  [[nodiscard]] static bool PreparedColumnIsMerged(const PreparedTableSource& source,
                                                   std::size_t column) noexcept {
    return std::ranges::any_of(
        source.using_columns,
        [column](const PreparedUsingColumn& using_column) { return using_column.right == column; });
  }

  [[nodiscard]] std::optional<PreparedColumnPosition> FindVisibleLeftColumn(
      std::string_view name, std::span<const PreparedTableSource> sources,
      std::size_t end) const noexcept {
    for (std::size_t index = 0; index < end; ++index) {
      const auto column = FindSourceColumn(sources[index].definition, name);
      if (column.has_value() && !PreparedColumnIsMerged(sources[index], *column)) {
        return PreparedColumnPosition{.source = index, .column = *column};
      }
    }
    return std::nullopt;
  }

  template <typename Visitor>
  [[nodiscard]] BindExpected<void> VisitUsingContributors(
      std::string_view name, SourceSpan span, std::span<const PreparedTableSource> sources,
      std::size_t begin, std::size_t end, Visitor&& visitor) const {
    for (std::size_t index = begin; index < end; ++index) {
      const auto column = FindSourceColumn(sources[index].definition, name);
      if (!column.has_value()) {
        continue;
      }
      if (!PreparedColumnIsMerged(sources[index], *column)) {
        return std::unexpected(
            BinderError(BindErrorCode::kJoinConditionScope, span,
                        "ambiguous reference to " + std::string{name} + " in USING()"));
      }
      if (auto visited = visitor(PreparedColumnPosition{.source = index, .column = *column});
          !visited.has_value()) {
        return visited;
      }
    }
    return {};
  }

  [[nodiscard]] BoundSourceColumnId BoundPreparedColumn(PreparedColumnPosition position) const {
    const SourceState& source = source_scope_.states[position.source];
    assert(position.column < source.source_column_count);
    const std::size_t index = source.source_column_begin + position.column;
    assert(index <= std::numeric_limits<std::uint32_t>::max());
    return BoundSourceColumnId{static_cast<std::uint32_t>(index)};
  }

  [[nodiscard]] BindExpected<std::size_t> BindUsingColumn(std::size_t source_index,
                                                          const PreparedUsingColumn& prepared,
                                                          bool right_core) {
    const SourceSpan span = prepared.span;
    const auto left = BoundPreparedColumn(prepared.left);
    const auto right = BoundPreparedColumn(
        PreparedColumnPosition{.source = source_index, .column = prepared.right});
    auto left_expression =
        right_core ? BindColumn(left, span, ExpressionFlagSource::ExplicitProperties)
                   : BindJoinedValue(left, span, ExpressionFlagSource::ExplicitProperties);
    if (!left_expression.has_value()) {
      return std::unexpected(std::move(left_expression.error()));
    }
    std::size_t equality_height = 2;
    if (!prepared.additional_left.empty()) {
      std::vector<BoundExpressionId> contributors;
      contributors.reserve(prepared.additional_left.size() + 1U);
      contributors.push_back(*left_expression);
      for (const PreparedColumnPosition position : prepared.additional_left) {
        auto argument = BindColumn(BoundPreparedColumn(position), span,
                                   ExpressionFlagSource::ExplicitProperties);
        if (!argument.has_value()) {
          return std::unexpected(std::move(argument.error()));
        }
        contributors.push_back(*argument);
      }
      left_expression = AppendJoinedCoalesce(std::move(contributors), span,
                                             ExpressionFlagSource::ExplicitProperties, true);
      if (!left_expression.has_value()) {
        return std::unexpected(std::move(left_expression.error()));
      }
      equality_height = 3;
    }
    auto right_expression = BindColumn(right, span, ExpressionFlagSource::ExplicitProperties);
    if (!right_expression.has_value()) {
      return std::unexpected(std::move(right_expression.error()));
    }
    auto equality = AppendBoundComparison(
        SqlComparison::kEqual, *left_expression, *right_expression, span,
        InputConstruction(*left_expression, *right_expression,
                          BoundOnOrigin{static_cast<std::uint8_t>(source_index)}));
    if (!equality.has_value()) {
      return std::unexpected(std::move(equality.error()));
    }
    auto& condition = source_scope_.table_sources[source_index].on;
    if (condition.has_value()) {
      auto conjunction =
          AppendBoundBinary(BoundBinaryOperation::kLogicalAnd, *condition, *equality, span,
                            InputConstruction(*condition, *equality, std::nullopt));
      if (!conjunction.has_value()) {
        return std::unexpected(std::move(conjunction.error()));
      }
      condition = *conjunction;
    } else {
      condition = *equality;
    }
    impl_->source_columns[right.value()].merged_into = left;
    const SourceJoinKind kind = source_scope_.table_sources[source_index].join;
    if (kind == SourceJoinKind::kFull) {
      auto current = BindJoinedValue(left, span, ExpressionFlagSource::ExplicitProperties);
      if (!current.has_value()) {
        return std::unexpected(std::move(current.error()));
      }
      auto merged = AppendJoinedCoalesce(*current, *right_expression, span,
                                         ExpressionFlagSource::ExplicitProperties);
      if (!merged.has_value()) {
        return std::unexpected(std::move(merged.error()));
      }
      impl_->source_columns[left.value()].joined_value = *merged;
    } else if (kind == SourceJoinKind::kRight) {
      impl_->source_columns[left.value()].joined_value = *right_expression;
    }
    return equality_height;
  }

  template <typename ExpressionHeight>
  [[nodiscard]] std::size_t ComputeExpressionSyntaxHeight(
      ExpressionId id, const ExpressionHeight& expression_height) const {
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[id.value].constant != ParserConstant::None) {
      return 1U;
    }
    return std::visit(
        [this, id, &expression_height](const auto& payload) -> std::size_t {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                        std::is_same_v<Payload, VariableExpression> ||
                        std::is_same_v<Payload, WildcardExpression>) {
            return 1;
          } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
            return payload.name.parts.size();
          } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            return expression_height(payload.inner);
          } else if constexpr (std::is_same_v<Payload, CollateExpression>) {
            return syntax_normalization_.empty() ? expression_height(payload.operand) : 1U;
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            const auto form = syntax_normalization_.empty()
                                  ? InSyntaxForm::List
                                  : syntax_normalization_[id.value].membership;
            if (form == InSyntaxForm::EmptyDiscarded) {
              return 1U;
            }
            std::size_t height = expression_height(payload.operand);
            if (form == InSyntaxForm::EmptyPreserved) {
              return std::min(height + 1U, kMaximumExpressionConstructionDepth + 1U);
            }
            for (const auto value : payload.values) {
              height = std::max(height, expression_height(value) +
                                            (form == InSyntaxForm::SingletonEquality ? 1U : 0U));
            }
            return std::min(height + (payload.negated ? 2U : 1U),
                            kMaximumExpressionConstructionDepth + 1U);
          } else {
            std::size_t height = 0;
            if constexpr (std::is_same_v<Payload, UnaryExpression>) {
              height = expression_height(payload.operand);
              if (!syntax_normalization_.empty() &&
                  (payload.op == UnaryOperator::kPositive ||
                   payload.op == UnaryOperator::kNegative) &&
                  syntax_normalization_[payload.operand.value].unary_positive) {
                return height;
              }
            } else if constexpr (std::is_same_v<Payload, CastExpression> ||
                                 std::is_same_v<Payload, NullTestExpression>) {
              height = expression_height(payload.operand);
            } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
              height = std::max({expression_height(payload.operand), expression_height(payload.low),
                                 expression_height(payload.high)});
            } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
              if (payload.base.has_value()) {
                height = std::max(height, expression_height(*payload.base));
              }
              for (const CaseWhenClause& branch : payload.branches) {
                height = std::max(
                    {height, expression_height(branch.when), expression_height(branch.then)});
              }
              if (payload.else_expression.has_value()) {
                height = std::max(height, expression_height(*payload.else_expression));
              }
            } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
              height = std::max(expression_height(payload.left), expression_height(payload.right));
            } else if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
              height = SelectExpressionHeight(tree_.select_query(payload.query), expression_height);
            } else {
              static_assert(std::is_same_v<Payload, FunctionCallExpression>);
              for (const ExpressionId argument : payload.arguments) {
                height = std::max(height, expression_height(argument));
              }
              if (syntax_normalization_.empty()) {
                for (const OrderingTerm& term : payload.order_by) {
                  height = std::max(height, expression_height(term.expression));
                }
                if (payload.filter.has_value()) {
                  height = std::max(height, expression_height(*payload.filter));
                }
              }
            }
            return std::min(height + 1U, kMaximumExpressionConstructionDepth + 1U);
          }
        },
        tree_.expression(id).payload);
  }

  [[nodiscard]] std::size_t ExpressionSyntaxHeight(ExpressionId id) const {
    if (!syntax_normalization_.empty()) {
      return syntax_normalization_[id.value].construction_height;
    }
    struct Frame {
      ExpressionId expression;
      std::size_t next_child = 0;
      std::size_t maximum_child = 0;
    };
    compiler_detail::ContinuationStack<Frame> pending;
    Frame current{.expression = id};
    while (true) {
      std::size_t height = 0;
      if (std::holds_alternative<SubqueryExpression>(
              tree_.expression(current.expression).payload)) {
        height = ComputeExpressionSyntaxHeight(current.expression, [this](ExpressionId child) {
          return ExpressionSyntaxHeight(child);
        });
      } else if (const auto child = SyntaxHeightChild(current.expression, current.next_child);
                 child.has_value()) {
        ++current.next_child;
        pending.Push(Frame{current});
        current = Frame{.expression = *child};
        continue;
      } else {
        height = ComputeExpressionSyntaxHeight(
            current.expression,
            [maximum = current.maximum_child](ExpressionId) { return maximum; });
      }
      if (pending.empty()) {
        return height;
      }
      current = pending.Pop();
      current.maximum_child = std::max(current.maximum_child, height);
    }
  }

  [[nodiscard]] std::optional<ExpressionId> SyntaxHeightChild(ExpressionId id,
                                                              std::size_t index) const {
    return std::visit(
        [index](const auto& payload) -> std::optional<ExpressionId> {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            return index == 0U ? std::optional{payload.inner} : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                               std::is_same_v<Payload, CollateExpression> ||
                               std::is_same_v<Payload, CastExpression> ||
                               std::is_same_v<Payload, NullTestExpression>) {
            return index == 0U ? std::optional{payload.operand} : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
            if (index == 0U) {
              return payload.operand;
            }
            if (index == 1U) {
              return payload.low;
            }
            return index == 2U ? std::optional{payload.high} : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
            std::size_t slot = index;
            if (payload.base.has_value()) {
              if (slot == 0U) {
                return payload.base;
              }
              --slot;
            }
            const std::size_t branch_index = slot / 2U;
            if (branch_index < payload.branches.size()) {
              return (slot % 2U == 0U) ? std::optional{payload.branches[branch_index].when}
                                       : std::optional{payload.branches[branch_index].then};
            }
            return slot == payload.branches.size() * 2U ? payload.else_expression : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            if (index == 0U) {
              return payload.left;
            }
            return index == 1U ? std::optional{payload.right} : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            if (index == 0U) {
              return payload.operand;
            }
            return index - 1U < payload.values.size() ? std::optional{payload.values[index - 1U]}
                                                      : std::nullopt;
          } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
            if (index < payload.arguments.size()) {
              return payload.arguments[index];
            }
            const std::size_t attachment = index - payload.arguments.size();
            if (attachment < payload.order_by.size()) {
              return payload.order_by[attachment].expression;
            }
            return attachment == payload.order_by.size() ? payload.filter : std::nullopt;
          } else {
            return std::nullopt;
          }
        },
        tree_.expression(id).payload);
  }

  [[nodiscard]] static std::size_t CombinedConditionHeight(std::size_t height,
                                                           std::size_t added) noexcept {
    return height == 0U ? added : std::max(height, added) + 1U;
  }

  [[nodiscard]] BindExpected<void> PrepareJoinedColumns(const SelectCore& core,
                                                        PreparedSelectCore& prepared,
                                                        std::optional<BindError>& pending_error) {
    if (core.from.size() < 2U) {
      return {};
    }
    auto& height = prepared.condition_height;
    const std::span<const PreparedTableSource> sources{prepared.sources};
    const bool right_core = std::ranges::any_of(
        core.from, [](const TableSource& source) { return SourceJoinPreservesRight(source.join); });
    const auto admit = [&](std::size_t added, SourceSpan span) {
      height = CombinedConditionHeight(height, added);
      if (height > kMaximumExpressionConstructionDepth) {
        pending_error = ResolutionHeightError(span);
      }
    };
    const auto finish_using = [&](std::size_t index, std::string_view name,
                                  PreparedUsingColumn& column) {
      if (right_core && !pending_error.has_value()) {
        auto visited =
            VisitUsingContributors(name, column.span, sources, column.left.source + 1U, index,
                                   [&](PreparedColumnPosition position) -> BindExpected<void> {
                                     column.additional_left.push_back(position);
                                     return {};
                                   });
        if (!visited.has_value()) {
          pending_error = std::move(visited.error());
        }
        if (!column.additional_left.empty()) {
          if (auto arguments = ValidateFunctionArgumentCount(column.additional_left.size() + 1U,
                                                             column.span, "coalesce");
              !arguments.has_value()) {
            pending_error = std::move(arguments.error());
          }
        }
      }
      const bool finalized_coalesce = !column.additional_left.empty() && !pending_error.has_value();
      admit(finalized_coalesce ? 3U : 2U, column.span);
    };
    if (core.where.has_value()) {
      admit(ExpressionSyntaxHeight(*core.where), tree_.expression(*core.where).span);
    }
    for (std::size_t index = 1; index < core.from.size(); ++index) {
      const TableSource& source = core.from[index];
      auto& right = prepared.sources[index];
      if (source.natural && (source.on.has_value() || source.using_clause.has_value())) {
        return std::unexpected(BinderError(BindErrorCode::kJoinConditionScope, source.span,
                                           "a NATURAL join may not have an ON or USING clause"));
      }
      if (source.on.has_value()) {
        admit(ExpressionSyntaxHeight(*source.on), source.span);
      }
      if (source.using_clause.has_value()) {
        right.using_columns.reserve(source.using_clause->columns.size());
        for (const SourceSpan span : source.using_clause->columns) {
          auto name = Dequote(span);
          if (!name.has_value()) {
            return std::unexpected(std::move(name.error()));
          }
          const auto left_column = FindVisibleLeftColumn(*name, sources, index);
          const auto right_column = FindSourceColumn(right.definition, *name);
          if (!left_column.has_value() || !right_column.has_value()) {
            return std::unexpected(BinderError(
                BindErrorCode::kJoinConditionScope, span,
                "cannot join using column " + *name + " - column not present in both tables"));
          }
          right.using_columns.push_back(
              PreparedUsingColumn{.left = *left_column, .right = *right_column, .span = span});
          finish_using(index, *name, right.using_columns.back());
        }
      } else if (source.natural) {
        for (std::size_t column = 0; column < right.source_column_count; ++column) {
          const auto left =
              FindVisibleLeftColumn(PreparedColumnName(right, column), sources, index);
          if (left.has_value()) {
            right.using_columns.push_back(
                PreparedUsingColumn{.left = *left, .right = column, .span = source.span});
          }
        }
        if (pending_error.has_value()) {
          return std::unexpected(std::move(*pending_error));
        }
        for (auto& column : right.using_columns) {
          finish_using(index, PreparedColumnName(right, column.right), column);
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> PrepareSelectCoreSources(
      const SelectCore& core, PreparedSelectCore& prepared,
      std::optional<BindError>& pending_error) {
    if (!core.from.empty() && core.from.front().on.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kJoinConditionScope,
                                         tree_.expression(*core.from.front().on).span,
                                         "a JOIN clause is required before ON"));
    }
    if (!core.from.empty() && core.from.front().using_clause.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kJoinConditionScope,
                                         core.from.front().using_clause->span,
                                         "a JOIN clause is required before USING"));
    }
    prepared.sources.reserve(core.from.size());
    for (const TableSource& source : core.from) {
      if (source.subquery.has_value() && pending_error.has_value()) {
        return std::unexpected(std::move(*pending_error));
      }
      auto definition = ResolveTableSourceDefinition(source);
      if (!definition.has_value()) {
        return std::unexpected(std::move(definition.error()));
      }
      const CatalogTable* table = SourceCatalogTable(*definition);
      const std::size_t count =
          (definition->kind == BoundSourceKind::kSubquery ||
           definition->kind == BoundSourceKind::kRecursiveWorkingTable)
              ? definition->subquery_columns.size()
              : (table != nullptr ? table->columns.size() : kSchemaColumns.size());
      prepared.sources.push_back(
          PreparedTableSource{.definition = std::move(*definition), .source_column_count = count});
    }
    if (pending_error.has_value()) {
      return std::unexpected(std::move(*pending_error));
    }
    if (auto joined = PrepareJoinedColumns(core, prepared, pending_error); !joined.has_value()) {
      return joined;
    }
    const std::span<const PreparedTableSource> sources{prepared.sources};
    for (std::size_t index = 0; index < core.result_columns.size(); ++index) {
      const auto& expression = tree_.expression(core.result_columns[index].expression);
      const auto* wildcard = std::get_if<WildcardExpression>(&expression.payload);
      if (wildcard == nullptr) {
        ++prepared.column_count;
        continue;
      }
      PreparedWildcard expansion{.result = index};
      if (wildcard->qualifier.has_value()) {
        auto parts = NameParts(*wildcard->qualifier);
        if (!parts.has_value()) {
          return std::unexpected(std::move(parts.error()));
        }
        expansion.qualifier = std::move(*parts);
      }
      std::size_t added = 0;
      auto counted = VisitWildcardColumns(
          expansion.qualifier, sources,
          [sources](std::size_t owner, std::size_t column) {
            return PreparedColumnIsMerged(sources[owner], column);
          },
          [&added](std::size_t, std::size_t) -> BindExpected<void> {
            ++added;
            return {};
          });
      if (!counted.has_value()) {
        return counted;
      }
      if (added == 0U) {
        if (wildcard->qualifier.has_value()) {
          assert(expansion.qualifier.has_value());
          const auto& parts = *expansion.qualifier;
          const std::string name = parts.empty() ? std::string{SpanText(wildcard->qualifier->span)}
                                                 : std::string{parts.back()};
          pending_error = BinderError(BindErrorCode::kNoSuchTable, wildcard->qualifier->span,
                                      "no such table: " + name);
        } else {
          pending_error = BinderError(BindErrorCode::kNoTablesSpecified, expression.span,
                                      "no tables specified");
        }
      }
      prepared.column_count += added;
      prepared.wildcards.push_back(std::move(expansion));
    }
    if (prepared.column_count > options_.maximum_result_columns) {
      return std::unexpected(BinderError(BindErrorCode::kResultColumnLimitExceeded, core.span,
                                         "too many columns in result set"));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindJoinedColumns(const SelectCore& core,
                                                     const PreparedSelectCore& prepared) {
    if (core.from.size() < 2U) {
      return {};
    }
    std::size_t height = 0;
    const bool right_core = std::ranges::any_of(
        core.from, [](const TableSource& source) { return SourceJoinPreservesRight(source.join); });
    const auto admit = [&](std::size_t added, SourceSpan span) -> BindExpected<void> {
      height = CombinedConditionHeight(height, added);
      return ValidateResolutionHeight(height, span);
    };
    if (core.where.has_value()) {
      if (auto admitted =
              admit(ExpressionSyntaxHeight(*core.where), tree_.expression(*core.where).span);
          !admitted.has_value()) {
        return admitted;
      }
    }
    for (std::size_t index = 1; index < core.from.size(); ++index) {
      const TableSource& source = core.from[index];
      if (source.on.has_value()) {
        if (auto admitted = admit(ExpressionSyntaxHeight(*source.on), source.span);
            !admitted.has_value()) {
          return admitted;
        }
      }
      for (const PreparedUsingColumn& column : prepared.sources[index].using_columns) {
        auto joined = BindUsingColumn(index, column, right_core);
        if (!joined.has_value()) {
          return std::unexpected(std::move(joined.error()));
        }
        if (auto admitted = admit(*joined, column.span); !admitted.has_value()) {
          return admitted;
        }
      }
    }
    assert(height == prepared.condition_height);
    source_scope_.condition_height = height;
    return {};
  }

  static void DeduplicateDerivedColumnNames(std::vector<std::string>& names) {
    for (std::size_t index = 0; index < names.size(); ++index) {
      const auto collides = [&](std::string_view candidate) {
        for (std::size_t prev = 0; prev < index; ++prev) {
          if (NamesEqual(names[prev], candidate)) {
            return true;
          }
        }
        return false;
      };
      if (!collides(names[index])) {
        continue;
      }
      // Strip any trailing ":<digits>" (or ":") before probing duplicate suffixes.
      std::string_view base_view{names[index]};
      std::size_t base_len = base_view.size();
      while (base_len > 0U && base_view[base_len - 1U] >= '0' && base_view[base_len - 1U] <= '9') {
        --base_len;
      }
      if (base_len > 0U && base_view[base_len - 1U] == ':') {
        base_view = base_view.substr(0U, base_len - 1U);
      }
      const std::string base{base_view};
      for (std::size_t suffix = 1;; ++suffix) {
        std::string candidate = base + ":" + std::to_string(suffix);
        if (!collides(candidate)) {
          names[index] = std::move(candidate);
          break;
        }
      }
    }
  }

  [[nodiscard]] BindExpected<std::vector<std::string>> PrepareDerivedTableColumns(
      SelectQueryId subquery_id) const {
    const SelectStatement& query = tree_.select_query(subquery_id);
    const PreparedQuerySources& sub_prepared = query_source_preparations_[subquery_id.value];
    std::vector<std::string> names;
    if (const auto* values = std::get_if<ValuesCore>(&query.first); values != nullptr) {
      const std::size_t count = values->rows.front().size();
      names.reserve(count);
      for (std::size_t index = 0; index < count; ++index) {
        names.push_back("column" + std::to_string(index + 1U));
      }
      return names;
    }
    const auto& select = std::get<SelectCore>(query.first);
    const std::span<const PreparedTableSource> sub_sources{sub_prepared.first.sources};
    names.reserve(sub_prepared.first.column_count);
    std::size_t wildcard_index = 0;
    for (const ResultColumn& result : select.result_columns) {
      const Expression& expression = tree_.expression(result.expression);
      if (std::holds_alternative<WildcardExpression>(expression.payload)) {
        assert(wildcard_index < sub_prepared.first.wildcards.size());
        const PreparedWildcard& expansion = sub_prepared.first.wildcards[wildcard_index++];
        auto visited = VisitWildcardColumns(
            expansion.qualifier, sub_sources,
            [sub_sources](std::size_t owner, std::size_t column) {
              return PreparedColumnIsMerged(sub_sources[owner], column);
            },
            [&](std::size_t owner, std::size_t column) -> BindExpected<void> {
              names.emplace_back(PreparedColumnName(sub_sources[owner], column));
              return {};
            });
        if (!visited.has_value()) {
          return std::unexpected(std::move(visited.error()));
        }
        continue;
      }
      if (result.alias.has_value()) {
        auto alias = Dequote(*result.alias);
        if (!alias.has_value()) {
          return std::unexpected(std::move(alias.error()));
        }
        names.push_back(std::move(*alias));
        continue;
      }
      ExpressionId unwrapped = result.expression;
      while (true) {
        const Expression& current = tree_.expression(unwrapped);
        if (const auto* parens = std::get_if<ParenthesizedExpression>(&current.payload);
            parens != nullptr) {
          unwrapped = parens->inner;
          continue;
        }
        if (const auto* collate = std::get_if<CollateExpression>(&current.payload);
            collate != nullptr) {
          unwrapped = collate->operand;
          continue;
        }
        break;
      }
      if (const auto* ident =
              std::get_if<IdentifierExpression>(&tree_.expression(unwrapped).payload);
          ident != nullptr) {
        auto parts = NameParts(ident->name);
        if (!parts.has_value()) {
          return std::unexpected(std::move(parts.error()));
        }
        if (!parts->empty()) {
          names.emplace_back(parts->back());
          continue;
        }
      }
      names.emplace_back(SpanText(expression.span));
    }
    DeduplicateDerivedColumnNames(names);
    return names;
  }

  [[nodiscard]] TypeAffinity DerivedColumnAffinityFromCores(
      std::span<const BoundQueryCore> primary_cores, std::size_t column,
      std::span<const BoundQueryCore> secondary_cores = {}) const noexcept {
    enum class SoftKind : std::uint8_t { kNeutral, kNumeric, kText };
    const auto is_numeric = [](TypeAffinity a) noexcept {
      return a == TypeAffinity::kInteger || a == TypeAffinity::kReal || a == TypeAffinity::kNumeric;
    };
    const auto unwrap = [&](BoundExpressionId id) noexcept -> BoundExpressionId {
      while (true) {
        const auto& payload = impl_->expressions[id.value()].payload;
        if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
            alias != nullptr) {
          id = alias->target;
          continue;
        }
        if (const auto* collate = std::get_if<BoundCollateExpression>(&payload);
            collate != nullptr) {
          id = collate->operand;
          continue;
        }
        return id;
      }
    };
    const auto classify_soft = [&](BoundExpressionId id) noexcept -> SoftKind {
      id = unwrap(id);
      while (const auto* unary =
                 std::get_if<BoundUnaryExpression>(&impl_->expressions[id.value()].payload)) {
        if (unary->operation == BoundUnaryOperation::kPositive ||
            unary->operation == BoundUnaryOperation::kNegative ||
            unary->operation == BoundUnaryOperation::kBitwiseNot) {
          if (unary->operation == BoundUnaryOperation::kBitwiseNot) {
            return SoftKind::kNumeric;
          }
          id = unwrap(unary->operand);
          continue;
        }
        break;
      }
      const auto& payload = impl_->expressions[id.value()].payload;
      if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&payload);
          token != nullptr) {
        return (token->kind == LiteralKind::kInteger || token->kind == LiteralKind::kReal)
                   ? SoftKind::kNumeric
                   : SoftKind::kNeutral;
      }
      if (const auto* literal = std::get_if<BoundLiteralExpression>(&payload); literal != nullptr) {
        switch (literal->value.type()) {
          case SqlValueType::kInteger:
          case SqlValueType::kReal:
            return SoftKind::kNumeric;
          case SqlValueType::kText:
            return SoftKind::kText;
          case SqlValueType::kNull:
          case SqlValueType::kBlob:
            return SoftKind::kNeutral;
        }
      }
      if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload); binary != nullptr) {
        switch (binary->operation) {
          case BoundBinaryOperation::kAdd:
          case BoundBinaryOperation::kSubtract:
          case BoundBinaryOperation::kMultiply:
          case BoundBinaryOperation::kDivide:
          case BoundBinaryOperation::kRemainder:
          case BoundBinaryOperation::kShiftLeft:
          case BoundBinaryOperation::kShiftRight:
          case BoundBinaryOperation::kBitwiseAnd:
          case BoundBinaryOperation::kBitwiseOr:
            return SoftKind::kNumeric;
          case BoundBinaryOperation::kConcatenate:
            return SoftKind::kText;
          case BoundBinaryOperation::kLogicalAnd:
          case BoundBinaryOperation::kLogicalOr:
            return SoftKind::kNeutral;
        }
      }
      return SoftKind::kNeutral;
    };

    std::optional<TypeAffinity> established;
    bool from_table_column = false;
    bool seen_soft_numeric = false;
    bool seen_soft_text = false;
    const auto inspect_cores =
        [&](std::span<const BoundQueryCore> span) -> std::optional<TypeAffinity> {
      for (const BoundQueryCore& core : span) {
        const auto results = BoundCoreResultColumns(core);
        if (column >= results.size()) {
          return TypeAffinity::kNone;
        }
        const BoundExpressionId expr = results[column].expression;
        const TypeAffinity declared = Properties(expr).affinity;
        if (declared != TypeAffinity::kNone) {
          const BoundExpressionId inner = unwrap(expr);
          const bool is_column = std::holds_alternative<BoundColumnExpression>(
                                     impl_->expressions[inner.value()].payload) ||
                                 std::holds_alternative<BoundRowIdExpression>(
                                     impl_->expressions[inner.value()].payload);
          if (!established.has_value()) {
            established = declared;
            from_table_column = is_column;
          } else if (*established != declared) {
            if (is_numeric(*established) && is_numeric(declared)) {
              if (!from_table_column) {
                established = TypeAffinity::kNumeric;
              }
            } else {
              return TypeAffinity::kNone;
            }
          }
        } else {
          switch (classify_soft(expr)) {
            case SoftKind::kNeutral:
              break;
            case SoftKind::kNumeric:
              seen_soft_numeric = true;
              break;
            case SoftKind::kText:
              seen_soft_text = true;
              break;
          }
        }
      }
      return std::nullopt;
    };
    if (const auto early = inspect_cores(primary_cores); early.has_value()) {
      return *early;
    }
    if (const auto early = inspect_cores(secondary_cores); early.has_value()) {
      return *early;
    }
    if (!established.has_value()) {
      return TypeAffinity::kNone;
    }
    if (seen_soft_numeric && !is_numeric(*established)) {
      return TypeAffinity::kNone;
    }
    if (seen_soft_text && *established != TypeAffinity::kText) {
      return TypeAffinity::kNone;
    }
    if (seen_soft_numeric && *established == TypeAffinity::kReal && !from_table_column) {
      return TypeAffinity::kNumeric;
    }
    return *established;
  }

  [[nodiscard]] TypeAffinity DerivedColumnAffinity(const BoundQuery& subquery,
                                                   std::size_t column) const noexcept {
    if (subquery.recursive != nullptr) {
      const BoundQuery& base = Query(subquery.recursive->base_query);
      const BoundQuery& step = Query(subquery.recursive->step_query);
      return DerivedColumnAffinityFromCores(
          std::span<const BoundQueryCore>{impl_->query_cores}.subspan(base.core_begin,
                                                                      base.core_count),
          column,
          std::span<const BoundQueryCore>{impl_->query_cores}.subspan(step.core_begin,
                                                                      step.core_count));
    }
    return DerivedColumnAffinityFromCores(
        std::span<const BoundQueryCore>{impl_->query_cores}.subspan(subquery.core_begin,
                                                                    subquery.core_count),
        column);
  }

  [[nodiscard]] BindExpected<TableSourceDefinition> ResolveTableSourceDefinition(
      const TableSource& source) {
    std::optional<std::string> alias;
    if (source.alias.has_value()) {
      BindExpected<std::string> bound_alias = Dequote(*source.alias);
      if (!bound_alias.has_value()) {
        return std::unexpected(std::move(bound_alias.error()));
      }
      alias = std::move(*bound_alias);
    }

    if (const auto subquery = source.subquery; subquery.has_value()) {
      auto columns = PrepareDerivedTableColumns(*subquery);
      if (!columns.has_value()) {
        return std::unexpected(std::move(columns.error()));
      }
      return TableSourceDefinition{
          .kind = BoundSourceKind::kSubquery,
          .table = std::nullopt,
          .subquery = subquery,
          .name = {},
          .alias = std::move(alias),
          .subquery_columns = std::move(*columns),
      };
    }

    BindExpected<DecodedNameParts> parts = NameParts(source.name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->empty() || parts->size() > 2U ||
        (parts->size() == 2U && !NamesEqual((*parts)[0], catalog_->schema_name()))) {
      return NoSuchTable(source.name.span);
    }

    const std::string_view requested_name = parts->back();
    if (parts->size() == 1U) {
      const RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
      if (active_rec != nullptr && active_rec->direct_from_allowed &&
          NamesEqual(requested_name, CteEntry(active_rec->cte).name)) {
        const ActiveCteEntry& rec_cte = CteEntry(active_rec->cte);
        return TableSourceDefinition{
            .kind = BoundSourceKind::kRecursiveWorkingTable,
            .table = std::nullopt,
            .subquery = std::nullopt,
            .cte = active_rec->cte,
            .name = InternSourceString(rec_cte.name),
            .alias = std::move(alias),
            .subquery_columns = active_rec->column_names,
        };
      }
      if (const auto cte_ref = LookupCte(requested_name); cte_ref.has_value()) {
        const ActiveCteEntry& cte = CteEntry(*cte_ref);
        auto columns = PrepareDerivedTableColumns(cte.query);
        if (!columns.has_value()) {
          return std::unexpected(std::move(columns.error()));
        }
        if (!cte.explicit_columns.empty()) {
          if (cte.explicit_columns.size() != columns->size()) {
            return std::unexpected(BinderError(
                BindErrorCode::kColumnCountMismatch, cte.span,
                "table " + cte.name + " has " + std::to_string(columns->size()) + " values for " +
                    std::to_string(cte.explicit_columns.size()) + " columns"));
          }
          *columns = cte.explicit_columns;
        }
        return TableSourceDefinition{
            .kind = BoundSourceKind::kSubquery,
            .table = std::nullopt,
            .subquery = cte.query,
            .cte = cte_ref,
            .name = InternSourceString(cte.name),
            .alias = std::move(alias),
            .subquery_columns = std::move(*columns),
        };
      }
    }
    if (IsSchemaTableName(requested_name)) {
      return TableSourceDefinition{
          .kind = BoundSourceKind::kSchemaTable,
          .table = std::nullopt,
          .name = "sqlite_schema",
          .alias = std::move(alias),
      };
    }

    const std::optional<TableId> table_id = catalog_->FindTable(requested_name);
    if (!table_id.has_value()) {
      return NoSuchTable(source.name.span);
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::kCatalogTable,
        .table = table_id,
        .name = catalog_->table(*table_id).name,
        .alias = std::move(alias),
    };
  }

  [[nodiscard]] BindExpected<void> BindTableSource(
      const TableSource& source, const TableSourceDefinition& definition,
      std::optional<BoundQueryId> bound_subquery = std::nullopt) {
    const bool schema_table = definition.kind == BoundSourceKind::kSchemaTable;
    const bool subquery_source = definition.kind == BoundSourceKind::kSubquery;
    const bool recursive_source = definition.kind == BoundSourceKind::kRecursiveWorkingTable;
    const bool virtual_source = subquery_source || recursive_source;
    const CatalogTable* table = SourceCatalogTable(definition);
    auto source_id = AllocateSourceId(source.span);
    if (!source_id.has_value()) {
      return std::unexpected(std::move(source_id.error()));
    }
    const std::size_t column_count =
        virtual_source ? definition.subquery_columns.size()
                       : (table != nullptr ? table->columns.size() : kSchemaColumns.size());
    const std::size_t column_begin = impl_->source_columns.size();
    source_scope_.states.push_back(SourceState{
        .id = *source_id,
        .name = std::string{definition.name},
        .alias = definition.alias,
        .table = definition.table,
        .schema_table = schema_table,
        .subquery = virtual_source,
        .source_column_begin = column_begin,
        .source_column_count = column_count,
    });
    source_scope_.table_sources.push_back(BoundTableSource{
        .id = *source_id,
        .kind = definition.kind,
        .table = definition.table,
        .subquery = bound_subquery,
        .span = source.span,
        .join = source.join,
        .source_column_begin = column_begin,
        .source_column_count = column_count,
    });
    impl_->source_columns.reserve(column_begin + column_count);
    if (recursive_source) {
      RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
      if (active_rec == nullptr || active_rec->column_names.size() != column_count) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, source.span,
                                           "recursive working table metadata is unavailable"));
      }
      ++active_rec->bound_reference_count;
      for (std::size_t index = 0; index < column_count; ++index) {
        const std::string_view column_name = InternSourceString(definition.subquery_columns[index]);
        std::optional<std::string_view> declared_type;
        if (const auto& output_type = active_rec->column_declared_types[index];
            output_type.has_value()) {
          declared_type = InternSourceString(*output_type);
        }
        const std::string_view collation_name =
            InternSourceString(active_rec->column_collations[index]);
        impl_->source_columns.push_back(BoundSourceColumn{
            .source = *source_id,
            .rowid_alias = false,
            .name = column_name,
            .declared_type = declared_type,
            .affinity = active_rec->column_affinities[index],
            .collation_name = collation_name,
            .catalog_column = std::nullopt,
        });
      }
    } else if (subquery_source) {
      if (!bound_subquery.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, source.span,
                                           "derived table source has no bound query"));
      }
      const BoundQuery& subquery = Query(*bound_subquery);
      if (subquery.output_columns.size() != column_count) {
        return std::unexpected(
            BinderError(BindErrorCode::kInternalInvariant, source.span,
                        "derived table column count disagrees with prepared metadata"));
      }
      const BoundQuery& leftmost_owner =
          subquery.recursive != nullptr ? Query(subquery.recursive->base_query) : subquery;
      const std::span<const BoundResultColumn> leftmost =
          BoundCoreResultColumns(impl_->query_cores[leftmost_owner.core_begin]);
      for (std::size_t index = 0; index < column_count; ++index) {
        const std::string_view column_name = InternSourceString(definition.subquery_columns[index]);
        std::optional<std::string_view> declared_type;
        if (const auto& output_type = subquery.output_columns[index].declared_type;
            output_type.has_value()) {
          declared_type = InternSourceString(*output_type);
        }
        std::string_view collation_name = "BINARY";
        if (index < leftmost.size()) {
          if (const auto collation = Properties(leftmost[index].expression).collation;
              collation.has_value()) {
            collation_name = InternSourceString(impl_->collations[collation->value()].name);
          }
        }
        impl_->source_columns.push_back(BoundSourceColumn{
            .source = *source_id,
            .rowid_alias = false,
            .name = column_name,
            .declared_type = declared_type,
            .affinity = DerivedColumnAffinity(subquery, index),
            .collation_name = collation_name,
            .catalog_column = std::nullopt,
        });
      }
    } else if (table == nullptr) {
      for (const SchemaColumnDefinition& column : kSchemaColumns) {
        impl_->source_columns.push_back(BoundSourceColumn{
            .source = *source_id,
            .name = column.name,
            .declared_type = column.declared_type,
            .affinity = column.affinity,
            .collation_name = "BINARY",
            .catalog_column = std::nullopt,
        });
      }
    } else {
      for (std::size_t index = 0; index < table->columns.size(); ++index) {
        const CatalogColumn& column = table->columns[index];
        impl_->source_columns.push_back(BoundSourceColumn{
            .source = *source_id,
            .rowid_alias = table->rowid_alias == ColumnId{index},
            .name = column.name,
            .declared_type = column.declared_type.has_value()
                                 ? std::optional<std::string_view>{*column.declared_type}
                                 : std::nullopt,
            .affinity = column.affinity,
            .collation_name = column.collation_name,
            .catalog_column = ColumnId{index},
        });
      }
    }
    return {};
  }

  [[nodiscard]] BindError SchemaLookupError(BindErrorCode code, SourceSpan span,
                                            std::string detail) const {
    schema_check_requested_ = true;
    return BinderError(code, span, std::move(detail));
  }

  [[nodiscard]] BindExpected<TableSourceDefinition> NoSuchTable(SourceSpan span) const {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, span,
                                             "no such table: " + std::string{SpanText(span)}));
  }

  [[nodiscard]] BindExpected<void> BindResults(const SelectCore& select,
                                               const PreparedSelectCore& prepared) {
    std::size_t wildcard_index = 0;
    for (std::size_t index = 0; index < select.result_columns.size(); ++index) {
      const ResultColumn& result = select.result_columns[index];
      const Expression& expression = tree_.expression(result.expression);
      if (const auto* wildcard = std::get_if<WildcardExpression>(&expression.payload);
          wildcard != nullptr) {
        assert(wildcard_index < prepared.wildcards.size());
        const PreparedWildcard& expansion = prepared.wildcards[wildcard_index++];
        assert(expansion.result == index);
        if (ordinary_names_ != nullptr && ordinary_names_->error.has_value()) {
          ordinary_names_->aborted = true;
          return std::unexpected(*ordinary_names_->error);
        }
        BindExpected<void> expanded =
            ExpandWildcard(expansion.qualifier, expression.span, select.from);
        if (!expanded.has_value()) {
          return std::unexpected(std::move(expanded.error()));
        }
        continue;
      }

      const std::size_t first_query = impl_->nested_queries.size();
      const std::size_t previous_type_info = ActiveValuesTypeInfoRange().last;
      const bool requires_value = ActiveQuery().destination != BoundQueryDestination::kExists;
      BindExpected<BoundExpressionId> bound =
          BindExpression(result.expression, BindScope{
                                                .source_columns = true,
                                                .result_aliases = false,
                                                .aggregates = AggregatePermission::kAllowed,
                                                .requires_value = requires_value,
                                            });
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      BoundResultColumn output{
          .expression = *bound,
          .affinity = Properties(*bound).affinity,
      };
      PopulateImplicitResultMetadata(*bound, expression.span, output);
      if (result.alias.has_value()) {
        BindExpected<std::string> alias = Dequote(*result.alias);
        if (!alias.has_value()) {
          return std::unexpected(std::move(alias.error()));
        }
        output.name = std::move(*alias);
      }

      impl_->result_columns.push_back(std::move(output));
      impl_->result_definitions.push_back(ResultDefinition{
          .syntax = result.expression,
          .has_subqueries = impl_->nested_queries.size() != first_query,
          .value_checked = requires_value && !binding_only_,
          .has_native_name = result.alias.has_value(),
          .values_type_info = ValuesTypeInfoSince(previous_type_info),
      });
    }
    return {};
  }

  [[nodiscard]] ExpressionId OrderByCore(ExpressionId id) const noexcept {
    while (true) {
      const Expression& expression = tree_.expression(id);
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
          collate != nullptr) {
        id = collate->operand;
        continue;
      }
      return id;
    }
  }

  [[nodiscard]] BindExpected<std::optional<std::size_t>> OrderByAlias(ExpressionId id) {
    auto requested = OrderByName(id);
    if (!requested.has_value()) {
      return std::unexpected(std::move(requested.error()));
    }
    if (!requested->has_value()) {
      return std::optional<std::size_t>{};
    }
    return FindResultName(**requested, impl_->result_columns, impl_->result_definitions);
  }

  [[nodiscard]] BindExpected<std::optional<std::int64_t>> OrderByOrdinal(ExpressionId id) {
    return ClassifyOrderByInteger(id, true);
  }

  [[nodiscard]] BindExpected<std::optional<std::int64_t>> ClassifyOrderByInteger(
      ExpressionId id, bool allow_collate) {
    bool negate = false;
    while (true) {
      if (!syntax_normalization_.empty()) {
        const ParserConstant constant = syntax_normalization_[id.value].constant;
        if (constant == ParserConstant::FalseInteger || constant == ParserConstant::TrueInteger) {
          const std::int64_t value = constant == ParserConstant::TrueInteger ? 1 : 0;
          return std::optional<std::int64_t>{negate ? -value : value};
        }
      }
      const Expression& expression = tree_.expression(id);
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
        continue;
      }
      if (allow_collate) {
        if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
            collate != nullptr) {
          id = collate->operand;
          continue;
        }
      }
      if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
          unary != nullptr &&
          (unary->op == UnaryOperator::kPositive || unary->op == UnaryOperator::kNegative)) {
        negate = negate != (unary->op == UnaryOperator::kNegative);
        allow_collate = false;
        id = unary->operand;
        continue;
      }
      const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      if (literal == nullptr || literal->kind != LiteralKind::kInteger) {
        return std::optional<std::int64_t>{};
      }
      if (auto validated = ValidateLiteralToken(*literal); !validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
      const auto value = NonnegativeIntegerLiteralValue(SpanText(literal->token));
      if (!value.has_value()) {
        return std::optional<std::int64_t>{};
      }
      return std::optional<std::int64_t>{negate ? -static_cast<std::int64_t>(*value)
                                                : static_cast<std::int64_t>(*value)};
    }
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindOrderByResultReference(
      ExpressionId id, std::size_t result_index) {
    return BindOrderByResultReference(id, impl_->result_columns[result_index].expression);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindOrderByResultReference(
      ExpressionId id, BoundExpressionId target) {
    compiler_detail::ContinuationStack<ExpressionId> pending;
    while (true) {
      const auto& payload = tree_.expression(id).payload;
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
      } else if (const auto* collate = std::get_if<CollateExpression>(&payload);
                 collate != nullptr) {
        pending.Push(ExpressionId{id});
        id = collate->operand;
      } else {
        break;
      }
    }
    auto operand =
        AppendExpression(tree_.expression(id).span, BoundAliasReferenceExpression{.target = target},
                         Properties(target), ExpressionFlagSource::ExplicitProperties);
    if (!operand.has_value()) {
      return std::unexpected(std::move(operand.error()));
    }
    while (!pending.empty()) {
      const Expression& expression = tree_.expression(pending.Pop());
      const auto& collate = std::get<CollateExpression>(expression.payload);
      BindExpected<BoundCollationId> collation = InternSyntaxCollation(collate.collation);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      ExpressionProperties properties = Properties(*operand);
      properties.has_subquery_flag = false;
      properties.has_function_flag = false;
      properties.collation = *collation;
      properties.explicit_collation = true;
      operand = AppendExpression(
          expression.span, BoundCollateExpression{.operand = *operand, .collation = *collation},
          properties, ExpressionFlagSource::ExplicitProperties);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
    }
    return operand;
  }

  [[nodiscard]] NativeExpressionComparison NativeComparison() const noexcept {
    return impl_->NativeComparison(pending_aggregates_);
  }

  [[nodiscard]] BindExpected<bool> NativeExpressionsEquivalent(
      BoundExpressionId left_id, BoundExpressionId right_id,
      bool allow_root_collation = false) const {
    return NativeComparison().NativeExpressionsEquivalent(left_id, right_id, allow_root_collation);
  }

  [[nodiscard]] BindExpected<void> BindOrderBy(const SelectStatement& select) {
    active_aggregate_phase_ = AggregateOccurrencePhase::kOrderBy;
    ActiveQuery().order_by.reserve(select.order_by.size());
    for (std::size_t term_index = 0; term_index < select.order_by.size(); ++term_index) {
      const OrderingTerm& term = select.order_by[term_index];
      BindExpected<std::optional<std::size_t>> alias = OrderByAlias(term.expression);
      if (!alias.has_value()) {
        return std::unexpected(std::move(alias.error()));
      }
      std::optional<std::size_t> result_column = *alias;
      if (!result_column.has_value()) {
        BindExpected<std::optional<std::int64_t>> ordinal = OrderByOrdinal(term.expression);
        if (!ordinal.has_value()) {
          return std::unexpected(std::move(ordinal.error()));
        }
        if (ordinal->has_value()) {
          if (**ordinal < 1 || std::cmp_greater(**ordinal, impl_->result_columns.size())) {
            return std::unexpected(
                BinderError(BindErrorCode::kOrderByTermOutOfRange, term.span,
                            std::to_string(term_index + 1U) +
                                " ORDER BY term out of range - should be between 1 and " +
                                std::to_string(impl_->result_columns.size())));
          }
          result_column = static_cast<std::size_t>(**ordinal - 1);
        }
      }

      if (result_column.has_value()) {
        if (auto copied = BindDirectOrderingCopy(*result_column, term.span); !copied.has_value()) {
          return copied;
        }
      }
      BindExpected<BoundExpressionId> expression =
          result_column.has_value()
              ? BindOrderByResultReference(term.expression, *result_column)
              : BindExpression(term.expression,
                               BindScope{
                                   .source_columns = true,
                                   .result_aliases = true,
                                   .aggregates = active_core_is_aggregate_ ||
                                                         ActiveQuery().destination ==
                                                             BoundQueryDestination::kExists ||
                                                         !discarded_order_bindings_.empty()
                                                     ? AggregatePermission::kAllowed
                                                 : source_scope_.table_sources.empty()
                                                     ? AggregatePermission::kDiscardedLocalOrder
                                                     : AggregatePermission::kOuterOnly,
                                   .requires_value =
                                       ActiveQuery().destination != BoundQueryDestination::kExists,
                               });
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      if (!result_column.has_value()) {
        for (std::size_t index = impl_->result_columns.size(); index > 0U; --index) {
          const BoundExpressionId result_expression = impl_->result_columns[index - 1U].expression;
          auto equivalent = NativeExpressionsEquivalent(*expression, result_expression);
          if (!equivalent.has_value()) {
            return std::unexpected(std::move(equivalent.error()));
          }
          if (*equivalent) {
            result_column = index - 1U;
            break;
          }
        }
      }

      const BoundExpressionProperties& properties =
          impl_->expressions[expression->value()].properties;
      BindExpected<BoundCollationId> collation =
          properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                           : InternCollation("BINARY", term.span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      if (ActiveQuery().destination != BoundQueryDestination::kExists) {
        BindExpected<void> required = RequireCollation(*collation, term.span);
        if (!required.has_value()) {
          return std::unexpected(std::move(required.error()));
        }
      }
      const SortOrder order =
          term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending;
      const BoundNullPlacement null_placement =
          term.null_order == NullOrder::kFirst  ? BoundNullPlacement::kFirst
          : term.null_order == NullOrder::kLast ? BoundNullPlacement::kLast
          : order == SortOrder::kDescending     ? BoundNullPlacement::kLast
                                                : BoundNullPlacement::kFirst;
      ActiveQuery().order_by.emplace_back(BoundOrderingTerm{
          .expression = *expression,
          .collation = *collation,
          .order = order,
          .null_placement = null_placement,
          .result_column = result_column,
          .explicit_collation = OrderByHasExplicitCollation(term.expression),
      });
    }
    return {};
  }

  void PopulateImplicitResultMetadata(
      BoundExpressionId expression, SourceSpan span, BoundResultColumn& result,
      std::optional<std::string_view> synthetic_name = std::nullopt) const {
    while (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
               &impl_->expressions[expression.value()].payload)) {
      expression = alias->target;
    }
    result.declared_type = ExpressionDeclaredType(expression);
    const BoundExpression& bound = impl_->expressions[expression.value()];
    if (const auto* column = std::get_if<BoundColumnExpression>(&bound.payload);
        column != nullptr) {
      const BoundSourceColumn& source = impl_->source_columns[column->column.value()];
      result.name = std::string{synthetic_name.value_or(source.name)};
      return;
    }
    if (const auto* rowid = std::get_if<BoundRowIdExpression>(&bound.payload); rowid != nullptr) {
      const auto owner = std::ranges::find(source_scope_.states, rowid->source, &SourceState::id);
      if (owner != source_scope_.states.end()) {
        const std::optional<TableId>& table_id = owner->table;
        if (table_id.has_value()) {
          const CatalogTable& table = catalog_->table(*table_id);
          if (table.rowid_alias.has_value() &&
              table.rowid_alias->value < owner->source_column_count) {
            const BoundSourceColumn& source =
                impl_->source_columns[owner->source_column_begin + table.rowid_alias->value];
            result.name = std::string{synthetic_name.value_or(source.name)};
            return;
          }
        }
      }
      result.name = std::string{synthetic_name.value_or("rowid")};
      return;
    }
    result.name = std::string{synthetic_name.value_or(SpanText(span))};
  }

  [[nodiscard]] bool WildcardUsesJoinedScope(std::span<const TableSource> from, std::size_t owner,
                                             std::string_view name) const noexcept {
    bool right_boundary = false;
    bool using_name = false;
    for (std::size_t index = owner + 1U; index < from.size(); ++index) {
      right_boundary = right_boundary || SourceJoinPreservesRight(from[index].join);
      if (!using_name) {
        const auto column =
            FindSourceColumn(source_scope_.states[index], name, impl_->source_columns);
        using_name =
            column.has_value() && impl_->source_columns[column->value()].merged_into.has_value();
      }
      if (right_boundary && using_name) {
        return true;
      }
    }
    return false;
  }

  template <typename Source, typename IsMerged, typename Visitor>
  [[nodiscard]] BindExpected<void> VisitWildcardColumns(
      const std::optional<DecodedNameParts>& qualifier, std::span<const Source> sources,
      IsMerged&& is_merged, Visitor&& visitor) const {
    for (std::size_t owner_index = 0; owner_index < sources.size(); ++owner_index) {
      const Source& owner = sources[owner_index];
      if (qualifier.has_value() && !WildcardQualifierMatches(owner, *qualifier)) {
        continue;
      }
      for (std::size_t index = 0; index < owner.source_column_count; ++index) {
        if (!qualifier.has_value() && is_merged(owner_index, index)) {
          continue;
        }
        if (auto visited = visitor(owner_index, index); !visited.has_value()) {
          return visited;
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindWildcardColumn(std::size_t owner_index,
                                                      BoundSourceColumnId column_id,
                                                      SourceSpan span, bool qualified,
                                                      std::span<const TableSource> from) {
    const SourceState& owner = source_scope_.states[owner_index];
    const BoundSourceColumn& column = impl_->source_columns[column_id.value()];
    const SourceState* value_owner = &owner;
    const BoundSourceColumn* value_column = &column;
    bool synthetic_value = false;
    if (!qualified && column.joined_value.has_value()) {
      const auto* value = std::get_if<BoundColumnExpression>(
          &impl_->expressions[column.joined_value->value()].payload);
      if (value == nullptr) {
        synthetic_value = true;
      } else {
        value_column = &impl_->source_columns[value->column.value()];
        const auto found =
            std::ranges::find(source_scope_.states, value_column->source, &SourceState::id);
        if (found == source_scope_.states.end()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                             "joined wildcard value has no source owner"));
        }
        value_owner = &*found;
      }
    }
    std::string_view source_name = value_owner->schema_table ? std::string_view{"sqlite_master"}
                                                             : std::string_view{value_owner->name};
    const std::optional<std::string>& alias = value_owner->alias;
    if (alias.has_value()) {
      source_name = *alias;
    }
    BindExpected<std::optional<BoundExpressionId>> resolved = std::optional<BoundExpressionId>{};
    if (synthetic_value ||
        (value_owner->subquery && source_name.empty() &&
         !(qualified && WildcardUsesJoinedScope(from, owner_index, column.name)))) {
      auto value = !qualified
                       ? BindJoinedValue(column_id, span, ExpressionFlagSource::ExplicitProperties)
                       : BindColumn(column_id, span, ExpressionFlagSource::ExplicitProperties);
      if (!value.has_value()) {
        return std::unexpected(std::move(value.error()));
      }
      resolved = std::optional{*value};
    } else {
      const std::optional<SourceQualification> qualification =
          qualified && WildcardUsesJoinedScope(from, owner_index, column.name)
              ? std::nullopt
              : (value_owner->subquery
                     ? std::optional{SourceQualification{.name = source_name,
                                                         .subquery_only = true}}
                     : std::optional{SourceQualification{.schema = catalog_->schema_name(),
                                                         .name = source_name}});
      resolved = ResolveSourceName(value_column->name, span, qualification, source_scope_.states,
                                   source_scope_.table_sources);
    }
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (!resolved->has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "expanded wildcard column did not resolve"));
    }
    const BoundExpressionId expression = **resolved;
    if (!JoinedValueMatches(column_id, expression)) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "expanded wildcard column has a different owner"));
    }
    BoundResultColumn result{
        .expression = expression,
        .affinity = Properties(expression).affinity,
    };
    PopulateImplicitResultMetadata(expression, span, result, column.name);
    impl_->result_columns.push_back(std::move(result));
    impl_->result_definitions.push_back(
        ResultDefinition{.value_checked = true, .has_native_name = true});
    return {};
  }

  [[nodiscard]] BindExpected<void> ExpandWildcard(const std::optional<DecodedNameParts>& qualifier,
                                                  SourceSpan span,
                                                  std::span<const TableSource> from) {
    if (from.size() != source_scope_.states.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "wildcard source metadata is inconsistent"));
    }
    const std::span<const SourceState> sources{source_scope_.states};
    const std::span<const BoundSourceColumn> columns{impl_->source_columns};
    return VisitWildcardColumns(
        qualifier, sources,
        [sources, columns](std::size_t owner, std::size_t column) {
          return columns[sources[owner].source_column_begin + column].merged_into.has_value();
        },
        [&](std::size_t owner_index, std::size_t column_index) {
          return BindWildcardColumn(owner_index,
                                    BoundPreparedColumn(PreparedColumnPosition{
                                        .source = owner_index, .column = column_index}),
                                    span, qualifier.has_value(), from);
        });
  }

  [[nodiscard]] bool WildcardQualifierMatches(std::string_view name,
                                              const std::optional<std::string>& alias,
                                              bool schema_table, bool subquery,
                                              const DecodedNameParts& parts) const noexcept {
    if (parts.empty() || parts.size() > 2U) {
      return false;
    }
    if (subquery) {
      const std::string_view effective = alias.has_value() ? std::string_view{*alias} : name;
      return parts.size() == 1U && !effective.empty() && NamesEqual(parts.back(), effective);
    }
    if (parts.size() == 2U && !NamesEqual(parts.front(), catalog_->schema_name())) {
      return false;
    }
    const std::string_view qualifier = parts.back();
    if (alias.has_value()) {
      return NamesEqual(qualifier, *alias);
    }
    if (schema_table) {
      return NamesEqual(qualifier, "sqlite_master");
    }
    return NamesEqual(qualifier, name);
  }

  [[nodiscard]] bool WildcardQualifierMatches(const SourceState& source,
                                              const DecodedNameParts& parts) const noexcept {
    return WildcardQualifierMatches(source.name, source.alias, source.schema_table, source.subquery,
                                    parts);
  }

  [[nodiscard]] bool WildcardQualifierMatches(const PreparedTableSource& source,
                                              const DecodedNameParts& parts) const noexcept {
    const auto& definition = source.definition;
    return WildcardQualifierMatches(definition.name, definition.alias,
                                    definition.kind == BoundSourceKind::kSchemaTable,
                                    definition.kind == BoundSourceKind::kSubquery ||
                                        definition.kind == BoundSourceKind::kRecursiveWorkingTable,
                                    parts);
  }

  [[nodiscard]] bool ResolutionHeightAllowed(std::size_t height) const noexcept {
    return height <= kMaximumExpressionConstructionDepth - resolution_height_;
  }

  [[nodiscard]] BindError ResolutionHeightError(SourceSpan span) const {
    return BinderError(BindErrorCode::kExpressionDepthExceeded, span,
                       "Expression tree is too large (maximum depth " +
                           std::to_string(kMaximumExpressionConstructionDepth) + ")");
  }

  [[nodiscard]] BindExpected<void> ValidateResolutionHeight(std::size_t height,
                                                            SourceSpan span) const {
    if (!ResolutionHeightAllowed(height)) {
      return std::unexpected(ResolutionHeightError(span));
    }
    return {};
  }

  [[nodiscard]] static BindExpected<BoundExpressionId> RejectExpression(BindErrorCode code,
                                                                        const SourceSpan& span,
                                                                        std::string_view message) {
    return std::unexpected(BinderError(code, span, std::string{message}));
  }

  [[nodiscard]] BindExpected<BoundExpressionId> RejectResolutionHeight(
      const SourceSpan& span) const {
    return std::unexpected(ResolutionHeightError(span));
  }

  enum class BindingPhase : std::uint8_t {
    Enter,
    Parenthesized,
    UnaryOperand,
    BinaryLeft,
    BinaryRight,
    NameNullOperand,
    NameIsRight,
    NameIsLeft,
    CollationOperand,
    CastOperand,
    NullTestOperand,
    BetweenOperand,
    BetweenLow,
    BetweenHigh,
    CaseChildren,
    MembershipOperand,
    MembershipValues,
    ScalarArguments,
    LazyArguments,
    LikelihoodOperand,
    LikelihoodArguments,
    InvalidArguments,
    AggregateArguments,
    AggregateOrdering,
    AggregateFilter,
  };

  struct AggregateBindingWork {
    BindingArenaCheckpoint checkpoint{};
    std::size_t capture_prefix = 0;
    BindScope argument_scope{};
    BindScope modifier_scope{};
    bool discarded_local_order = false;
    std::vector<BoundOrderingTerm> order_by{};
    std::optional<BoundExpressionId> filter{};
  };

  struct BindingFrame {
    ExpressionId syntax;
    BindScope scope;
    BindingPhase phase = BindingPhase::Enter;
    BoundExpressionId left{0};
    std::size_t next_argument = 0;
    std::vector<BoundExpressionId> arguments{};
    DecodedNamePart name{};
    const ScalarFunction* scalar = nullptr;
    SpecialScalarKind special = SpecialScalarKind::None;
    InSyntaxForm membership = InSyntaxForm::List;
    std::optional<double> probability{};
    bool wrong_arity = false;
    bool children_have_function = false;
    bool nonvalue_child = false;
    const AggregateFunction* aggregate = nullptr;
    std::optional<AggregateBindingWork> aggregate_work{};
  };

  struct BindingChild {
    ExpressionId syntax;
    BindScope scope;
  };

  struct UnmaterializedQuery {};
  struct SuppressedNameFailure {};
  struct AbortedNameWalk {};

  using BindingCompletion =
      std::variant<BoundExpressionId, UnmaterializedQuery, SuppressedNameFailure, AbortedNameWalk>;
  template <BindingPurpose purpose>
  using BindingOutput = std::conditional_t<purpose == BindingPurpose::Executable, BoundExpressionId,
                                           BindingCompletion>;
  using BindingStep = std::variant<BoundExpressionId, BindingChild, UnmaterializedQuery,
                                   SuppressedNameFailure, AbortedNameWalk>;
  using BindingStepResult = BindExpected<BindingStep>;
  using BindingRootMethod = BindExpected<BoundExpressionId> (StatementBinder::*)(ExpressionId,
                                                                                 BindScope);

  [[nodiscard]] static BindingStepResult CompleteBinding(BindExpected<BoundExpressionId> bound) {
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    return BindingStep{std::in_place_type<BoundExpressionId>, *bound};
  }

  [[nodiscard]] static BindingStepResult DescendBinding(ExpressionId syntax, BindScope scope) {
    return BindingStep{std::in_place_type<BindingChild>, syntax, scope};
  }

  [[nodiscard]] bool CanProduceBindingValue(const BindingFrame& frame) const noexcept {
    if (frame.scope.purpose == BindingPurpose::Executable) {
      return true;
    }
    if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
      assert(ordinary_names_ != nullptr);
      return !frame.nonvalue_child && !ordinary_names_->error.has_value();
    }
    assert(comparison_names_ != nullptr);
    return !frame.nonvalue_child && !comparison_names_->failed &&
           !comparison_names_->encountered_query;
  }

  [[nodiscard]] BindingStep CompleteNameBindingWithoutValue() const {
    if (ordinary_names_ != nullptr) {
      assert(ordinary_names_->error.has_value());
      return SuppressedNameFailure{};
    }
    assert(comparison_names_ != nullptr);
    return comparison_names_->failed ? BindingStep{SuppressedNameFailure{}}
                                     : BindingStep{UnmaterializedQuery{}};
  }

  [[nodiscard]] static BindExpected<BoundExpressionId> RequireBindingValue(
      BindExpected<BindingCompletion> completion, SourceSpan span) {
    if (!completion.has_value()) {
      return std::unexpected(std::move(completion.error()));
    }
    if (const auto* expression = std::get_if<BoundExpressionId>(&*completion);
        expression != nullptr) {
      return *expression;
    }
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "comparison-only completion escaped executable binding"));
  }

  template <BindingPurpose purpose = BindingPurpose::Executable>
  [[nodiscard]] BindExpected<BindingOutput<purpose>> BindExpression(ExpressionId id,
                                                                    BindScope scope,
                                                                    std::size_t root_height = 0) {
    assert(scope.purpose == purpose);
    if (ordinary_names_ == nullptr && !syntax_normalization_.empty()) {
      const auto& cached = syntax_normalization_[id.value].construction_binding;
      if (cached.has_value()) {
        const BoundExpressionId bound = *cached;
        if (bound.value() >= impl_->expressions.size()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                             tree_.expression(id).span,
                                             "VALUES construction binding is no longer retained"));
        }
        if constexpr (purpose == BindingPurpose::Executable) {
          return bound;
        } else {
          return BindingCompletion{bound};
        }
      }
    }
    const std::size_t height = BindingRootHeight(id, root_height);
    if (!ResolutionHeightAllowed(height)) {
      return std::unexpected(ResolutionHeightError(tree_.expression(id).span));
    }
    const bool function_flag = ConstructionHasFunction(id);
    struct RestoreBindingState {
      StatementBinder& binder;
      std::optional<BoundQueryId> previous_owner;
      bool previous_value;
      bool previous_subquery;
      bool previous_function;
      std::optional<BoundOnOrigin> previous_on_origin;
      std::size_t height;
      ~RestoreBindingState() {
        binder.resolution_height_ -= height;
        binder.expression_owner_ = previous_owner;
        binder.active_value_required_ = previous_value;
        binder.active_syntax_query_flag_ = previous_subquery;
        binder.active_syntax_function_flag_ = previous_function;
        binder.active_on_origin_ = previous_on_origin;
      }
    };
    const RestoreBindingState restore{
        .binder = *this,
        .previous_owner = std::exchange(expression_owner_, active_query_),
        .previous_value =
            std::exchange(active_value_required_, scope.purpose == BindingPurpose::Executable &&
                                                      scope.requires_value && !binding_only_),
        .previous_subquery = std::exchange(active_syntax_query_flag_, ConstructionHasSubquery(id)),
        .previous_function = std::exchange(active_syntax_function_flag_, function_flag),
        .previous_on_origin = std::exchange(active_on_origin_, scope.on_origin),
        .height = height,
    };
    resolution_height_ += height;
    if constexpr (purpose == BindingPurpose::ComparisonNames) {
      assert(comparison_names_ != nullptr);
      return BindExpressionLoop<BindingPurpose::ComparisonNames>(id, scope);
    } else {
      const BindingRootMethod bind = SelectBindingRoot(id);
      auto bound = (this->*bind)(id, scope);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      return RecordExpressionOrigin(*bound, id);
    }
  }

  [[nodiscard]] BindExpected<BoundExpressionId> RecordExpressionOrigin(BoundExpressionId bound,
                                                                       ExpressionId syntax) {
    if (bound.value() >= impl_->expression_origins.size() ||
        syntax.value >= tree_.expressions().size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, {},
                                         "bound expression origin is out of range"));
    }
    auto& origin = impl_->expression_origins[bound.value()];
    if (!origin.has_value()) {
      origin = syntax;
    }
    return bound;
  }

  [[nodiscard]] BindingRootMethod SelectBindingRoot(ExpressionId id) const {
    if (ordinary_names_ != nullptr) {
      return &StatementBinder::BindOrdinaryNameExpression;
    }
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[id.value].constant != ParserConstant::None) {
      return &StatementBinder::BindNormalizedExpression;
    }
    const auto& payload = tree_.expression(id).payload;
    if (payload.valueless_by_exception()) {
      return &StatementBinder::BindUnsupportedExpression;
    }
    return std::visit(
        [](const auto& value) -> BindingRootMethod {
          using Payload = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                        std::is_same_v<Payload, VariableExpression> ||
                        std::is_same_v<Payload, IdentifierExpression> ||
                        std::is_same_v<Payload, SubqueryExpression>) {
            return &StatementBinder::BindLeafPayload<Payload>;
          } else if constexpr (std::is_same_v<Payload, WildcardExpression>) {
            return &StatementBinder::BindUnsupportedExpression;
          } else {
            return &StatementBinder::BindExpressionLoop<>;
          }
        },
        payload);
  }

  [[nodiscard]] std::size_t BindingRootHeight(ExpressionId id, std::size_t requested_height) const {
    return binding_validated_template_ || expression_owner_ == active_query_
               ? 0U
               : (requested_height == 0U ? ExpressionSyntaxHeight(id) : requested_height);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindOrdinaryNameExpression(ExpressionId id,
                                                                           BindScope scope) {
    assert(ordinary_names_ != nullptr && binding_only_);
    scope.purpose = BindingPurpose::OrdinaryNames;
    auto bound = BindExpressionLoop<BindingPurpose::OrdinaryNames>(id, scope);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    if (ordinary_names_->error.has_value()) {
      return std::unexpected(*ordinary_names_->error);
    }
    return RequireBindingValue(std::move(bound), tree_.expression(id).span);
  }

  template <typename Payload>
  [[nodiscard]] BindExpected<BoundExpressionId> BindLeafPayload(ExpressionId id, BindScope scope) {
    const Expression& expression = tree_.expression(id);
    const auto& payload = std::get<Payload>(expression.payload);
    if constexpr (std::is_same_v<Payload, LiteralExpression>) {
      return BindLiteral(payload, expression.span, scope);
    } else if constexpr (std::is_same_v<Payload, VariableExpression>) {
      return BindVariable(id, payload, expression.span);
    } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
      return BindIdentifier(payload, scope);
    } else {
      static_assert(std::is_same_v<Payload, SubqueryExpression>);
      return BindSubquery(payload, expression.span, scope);
    }
  }

  void ActivateBindingExpression(ExpressionId id, const BindScope& scope,
                                 bool children_have_function = false) {
    const bool function_flag = ConstructionHasFunction(id, children_have_function);
    expression_owner_ = active_query_;
    active_value_required_ =
        scope.purpose == BindingPurpose::Executable && scope.requires_value && !binding_only_;
    active_syntax_query_flag_ = ConstructionHasSubquery(id);
    active_syntax_function_flag_ = function_flag;
    active_on_origin_ = scope.on_origin;
  }

  [[nodiscard]] bool RecoverFunctionNameAbort(BindingFrame& frame) const {
    const auto& call = std::get<FunctionCallExpression>(tree_.expression(frame.syntax).payload);
    frame.nonvalue_child = true;
    switch (frame.phase) {
      case BindingPhase::ScalarArguments:
      case BindingPhase::LazyArguments:
      case BindingPhase::InvalidArguments:
      case BindingPhase::LikelihoodArguments:
      case BindingPhase::AggregateArguments:
        assert(!call.arguments.empty());
        frame.next_argument = call.arguments.size() - 1U;
        return true;
      case BindingPhase::AggregateOrdering:
        assert(!call.order_by.empty());
        frame.next_argument = call.order_by.size() - 1U;
        return true;
      case BindingPhase::AggregateFilter:
        return true;
      default:
        return false;
    }
  }

  template <BindingPurpose purpose = BindingPurpose::Executable>
  [[nodiscard]] BindExpected<BindingOutput<purpose>> BindExpressionLoop(ExpressionId id,
                                                                        BindScope scope) {
    assert(scope.purpose == purpose);
    compiler_detail::ContinuationStack<BindingFrame> pending;
    BindingFrame current{.syntax = id, .scope = scope};
    std::optional<BindingCompletion> child_result;
    while (true) {
      ActivateBindingExpression(current.syntax, current.scope, current.children_have_function);
      auto step =
          child_result.has_value() ? ResumeBinding(current, *child_result) : BeginBinding(current);
      child_result.reset();
      if (!step.has_value()) {
        if constexpr (purpose == BindingPurpose::Executable) {
          return std::unexpected(std::move(step.error()));
        } else {
          if (step.error().code == BindErrorCode::kInternalInvariant) {
            return std::unexpected(std::move(step.error()));
          }
          if constexpr (purpose == BindingPurpose::ComparisonNames) {
            comparison_names_->failed = true;
          } else {
            ordinary_names_->error = std::move(step.error());
          }
          if (std::holds_alternative<FunctionCallExpression>(
                  tree_.expression(current.syntax).payload)) {
            step = BindingStep{SuppressedNameFailure{}};
          } else {
            step = BindingStep{AbortedNameWalk{}};
          }
        }
      }
      if (std::holds_alternative<AbortedNameWalk>(*step)) {
        bool recovered = false;
        while (!pending.empty()) {
          current = pending.Pop();
          if constexpr (purpose == BindingPurpose::OrdinaryNames) {
            if (current.phase == BindingPhase::NameNullOperand) {
              current.nonvalue_child = true;
              child_result = SuppressedNameFailure{};
              recovered = true;
              break;
            }
          }
          if (std::holds_alternative<FunctionCallExpression>(
                  tree_.expression(current.syntax).payload)) {
            if (!RecoverFunctionNameAbort(current)) {
              return std::unexpected(BinderError(
                  BindErrorCode::kInternalInvariant, tree_.expression(current.syntax).span,
                  "name-resolution function abort has no child list"));
            }
            child_result = SuppressedNameFailure{};
            recovered = true;
            break;
          }
        }
        if (recovered) {
          continue;
        }
        if constexpr (purpose == BindingPurpose::OrdinaryNames) {
          ordinary_names_->aborted = true;
          return BindingCompletion{AbortedNameWalk{}};
        } else if constexpr (purpose == BindingPurpose::ComparisonNames) {
          return BindingCompletion{SuppressedNameFailure{}};
        } else {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant,
                                             tree_.expression(id).span,
                                             "name abort escaped executable binding"));
        }
      }
      if (const auto* child = std::get_if<BindingChild>(&*step); child != nullptr) {
        const BindingChild next = *child;
        const bool cached =
            !syntax_normalization_.empty() &&
            syntax_normalization_[next.syntax.value].construction_binding.has_value();
        const auto bind =
            cached ? &StatementBinder::BindExpressionLoop<> : SelectBindingRoot(next.syntax);
        if (scope.purpose == BindingPurpose::Executable &&
            bind != &StatementBinder::BindExpressionLoop<>) {
          ActivateBindingExpression(next.syntax, next.scope);
          auto bound = (this->*bind)(next.syntax, next.scope);
          if (!bound.has_value()) {
            return std::unexpected(std::move(bound.error()));
          }
          bound = RecordExpressionOrigin(*bound, next.syntax);
          if (!bound.has_value()) {
            return std::unexpected(std::move(bound.error()));
          }
          current.children_have_function =
              current.children_have_function || ConstructionHasFunction(next.syntax);
          child_result = BindingCompletion{*bound};
          continue;
        }
        pending.Push(std::move(current));
        current = BindingFrame{.syntax = next.syntax, .scope = next.scope};
        continue;
      }
      BindingCompletion completed{SuppressedNameFailure{}};
      if (const auto* bound = std::get_if<BoundExpressionId>(&*step); bound != nullptr) {
        if (auto recorded = RecordExpressionOrigin(*bound, current.syntax); !recorded.has_value()) {
          return std::unexpected(std::move(recorded.error()));
        }
        completed = *bound;
      } else if (std::holds_alternative<UnmaterializedQuery>(*step)) {
        completed = UnmaterializedQuery{};
      } else {
        completed = SuppressedNameFailure{};
      }
      if (pending.empty()) {
        if constexpr (purpose == BindingPurpose::Executable) {
          return RequireBindingValue(BindExpected<BindingCompletion>{completed},
                                     tree_.expression(id).span);
        } else {
          if constexpr (purpose == BindingPurpose::OrdinaryNames) {
            ordinary_names_->aborted = false;
          }
          return completed;
        }
      }
      const bool child_has_function =
          ConstructionHasFunction(current.syntax, current.children_have_function);
      current = pending.Pop();
      current.children_have_function = current.children_have_function || child_has_function;
      child_result = completed;
    }
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindNormalizedExpression(ExpressionId id,
                                                                         BindScope) {
    const Expression& expression = tree_.expression(id);
    if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
        literal != nullptr) {
      if (auto validated = ValidateLiteralToken(*literal); !validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
    }
    return AppendParserConstant(syntax_normalization_[id.value].constant, expression.span,
                                active_on_origin_);
  }

  [[nodiscard]] bool IsOrdinaryNameIdentifier(ExpressionId id) const {
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[id.value].constant != ParserConstant::None) {
      return false;
    }
    const auto& expression = tree_.expression(id);
    if (std::holds_alternative<IdentifierExpression>(expression.payload)) {
      return true;
    }
    const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
    return literal != nullptr &&
           (literal->kind == LiteralKind::kTrue || literal->kind == LiteralKind::kFalse ||
            (literal->kind == LiteralKind::kString && SpanText(literal->token).starts_with('"')));
  }

  [[nodiscard]] bool IsOrdinaryNameNullTest(const BinaryExpression& binary) const {
    if (binary.op != BinaryOperator::kIs && binary.op != BinaryOperator::kIsNot) {
      return false;
    }
    const auto* literal =
        std::get_if<LiteralExpression>(&ParenthesesTransparentExpression(binary.right).payload);
    return literal != nullptr && literal->kind == LiteralKind::kNull;
  }

  [[nodiscard]] std::optional<ExpressionId> OrdinaryNameIsRight(
      const BinaryExpression& binary) const {
    if (binary.op != BinaryOperator::kIs && binary.op != BinaryOperator::kIsNot) {
      return std::nullopt;
    }
    ExpressionId id = binary.right;
    while (true) {
      const auto& payload = tree_.expression(id).payload;
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
      } else if (const auto* collate = std::get_if<CollateExpression>(&payload);
                 collate != nullptr) {
        id = collate->operand;
      } else {
        if (const auto* identifier = std::get_if<IdentifierExpression>(&payload);
            identifier != nullptr && identifier->name.parts.size() != 1U) {
          return std::nullopt;
        }
        if (IsOrdinaryNameIdentifier(id)) {
          return id;
        }
        if (!syntax_normalization_.empty()) {
          const ParserConstant constant = syntax_normalization_[id.value].constant;
          if (constant == ParserConstant::TrueBoolean || constant == ParserConstant::FalseBoolean) {
            return id;
          }
        }
        return std::nullopt;
      }
    }
  }

  [[nodiscard]] bool OrdinaryNameCallbackContinues(ExpressionId id) const {
    while (true) {
      if (!syntax_normalization_.empty() &&
          syntax_normalization_[id.value].constant != ParserConstant::None) {
        return false;
      }
      const auto& payload = tree_.expression(id).payload;
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
        continue;
      }
      if (std::holds_alternative<FunctionCallExpression>(payload) ||
          std::holds_alternative<SubqueryExpression>(payload) || IsOrdinaryNameIdentifier(id)) {
        return true;
      }
      const auto* binary = std::get_if<BinaryExpression>(&payload);
      return binary != nullptr &&
             (IsOrdinaryNameNullTest(*binary) || OrdinaryNameIsRight(*binary).has_value());
    }
  }

  [[nodiscard]] BindingStepResult BeginBinding(BindingFrame& frame) {
    const ExpressionId id = frame.syntax;
    const Expression& expression = tree_.expression(id);
    if (frame.scope.purpose == BindingPurpose::OrdinaryNames &&
        ordinary_names_->error.has_value() && !OrdinaryNameCallbackContinues(id)) {
      return BindingStep{AbortedNameWalk{}};
    }
    if (!syntax_normalization_.empty()) {
      const auto& cached = syntax_normalization_[id.value].construction_binding;
      if (cached.has_value()) {
        if (cached->value() >= impl_->expressions.size()) {
          return CompleteBinding(
              RejectExpression(BindErrorCode::kInternalInvariant, expression.span,
                               "VALUES construction binding is no longer retained"));
        }
        return BindingStep{std::in_place_type<BoundExpressionId>, *cached};
      }
    }
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[id.value].constant != ParserConstant::None) {
      return CompleteBinding(BindNormalizedExpression(id, frame.scope));
    }
    if (expression.payload.valueless_by_exception()) {
      return CompleteBinding(BindUnsupportedExpression(id, frame.scope));
    }
    return std::visit(
        [&](const auto& payload) -> BindingStepResult {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                        std::is_same_v<Payload, VariableExpression> ||
                        std::is_same_v<Payload, IdentifierExpression>) {
            return CompleteBinding(BindLeafPayload<Payload>(id, frame.scope));
          } else if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
            if (frame.scope.purpose == BindingPurpose::ComparisonNames) {
              comparison_names_->encountered_query = true;
              comparison_names_->encountered_exists =
                  comparison_names_->encountered_exists || payload.kind == SubqueryKind::kExists;
              return BindingStep{UnmaterializedQuery{}};
            }
            auto bound = BindLeafPayload<Payload>(id, frame.scope);
            if (!bound.has_value()) {
              return std::unexpected(std::move(bound.error()));
            }
            if (frame.scope.purpose == BindingPurpose::OrdinaryNames &&
                ordinary_names_->error.has_value()) {
              return BindingStep{AbortedNameWalk{}};
            }
            return BindingStep{*bound};
          } else if constexpr (std::is_same_v<Payload, UnaryExpression>) {
            auto literal = BindUnaryLiteral(payload, expression.span);
            if (!literal.has_value()) {
              return std::unexpected(std::move(literal.error()));
            }
            if (literal->has_value()) {
              return BindingStep{std::in_place_type<BoundExpressionId>, **literal};
            }
            frame.phase = BindingPhase::UnaryOperand;
            const ExpressionId operand =
                payload.op == UnaryOperator::kPositive || payload.op == UnaryOperator::kNegative
                    ? internal::UnaryConstructionOperand(tree_, payload.operand)
                    : payload.operand;
            return DescendBinding(operand, frame.scope);
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
              if (IsOrdinaryNameNullTest(payload)) {
                frame.phase = BindingPhase::NameNullOperand;
                return DescendBinding(payload.left, frame.scope);
              }
              if (const auto right = OrdinaryNameIsRight(payload); right.has_value()) {
                frame.phase = BindingPhase::NameIsRight;
                return DescendBinding(ordinary_names_->error.has_value() ? *right : payload.right,
                                      frame.scope);
              }
            }
            if (payload.op == BinaryOperator::kRegexp || payload.op == BinaryOperator::kNotRegexp ||
                payload.op == BinaryOperator::kMatch || payload.op == BinaryOperator::kNotMatch) {
              return CompleteBinding(RejectExpression(BindErrorCode::kUnsupportedFeature,
                                                      expression.span,
                                                      "pattern operators are not supported"));
            }
            frame.phase = BindingPhase::BinaryLeft;
            return DescendBinding(payload.left, frame.scope);
          } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
            return BeginFunctionBinding(frame, payload, expression.span);
          } else if constexpr (std::is_same_v<Payload, CollateExpression>) {
            frame.phase = BindingPhase::CollationOperand;
            return DescendBinding(payload.operand, frame.scope);
          } else if constexpr (std::is_same_v<Payload, CastExpression>) {
            frame.phase = BindingPhase::CastOperand;
            return DescendBinding(payload.operand, frame.scope);
          } else if constexpr (std::is_same_v<Payload, NullTestExpression>) {
            frame.phase = BindingPhase::NullTestOperand;
            return DescendBinding(payload.operand, frame.scope);
          } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
            frame.phase = BindingPhase::BetweenOperand;
            return DescendBinding(payload.operand, frame.scope);
          } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
            frame.phase = BindingPhase::CaseChildren;
            frame.next_argument = 0U;
            const auto first = CaseChildSyntax(payload, 0U);
            if (!first.has_value()) {
              return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant,
                                                      expression.span, "CASE expression is empty"));
            }
            return DescendBinding(*first, frame.scope);
          } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            frame.phase = BindingPhase::Parenthesized;
            return DescendBinding(payload.inner, frame.scope);
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            return BeginMembershipBinding(frame, payload, expression.span);
          } else {
            return CompleteBinding(BindUnsupportedExpression(id, frame.scope));
          }
        },
        expression.payload);
  }

  [[nodiscard]] BindingStepResult BeginMembershipBinding(BindingFrame& frame,
                                                         const InExpression& membership,
                                                         SourceSpan span) {
    if (syntax_normalization_.empty()) {
      return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant, span,
                                              "membership construction metadata is unavailable"));
    }
    frame.membership = syntax_normalization_[frame.syntax.value].membership;
    if (frame.membership == InSyntaxForm::EmptyDiscarded) {
      return CompleteBinding(AppendBooleanConstant(membership.negated, span, active_on_origin_));
    }
    frame.phase = BindingPhase::MembershipOperand;
    BindScope operand_scope = frame.scope;
    if (frame.membership == InSyntaxForm::EmptyPreserved) {
      operand_scope.requires_value = false;
    }
    return DescendBinding(membership.operand, operand_scope);
  }

  [[nodiscard]] bool HasWildcardArgument(const FunctionCallExpression& call) const {
    return std::ranges::any_of(call.arguments, [this](ExpressionId id) {
      return std::holds_alternative<WildcardExpression>(tree_.expression(id).payload);
    });
  }

  template <typename Value>
  [[nodiscard]] BindExpected<void> RecordOrdinaryNameDiagnostic(BindExpected<Value> result) {
    assert(ordinary_names_ != nullptr);
    if (result.has_value()) {
      return {};
    }
    if (result.error().code == BindErrorCode::kInternalInvariant ||
        result.error().value_requirement) {
      return std::unexpected(std::move(result.error()));
    }
    ordinary_names_->error = std::move(result.error());
    return {};
  }

  [[nodiscard]] static BindExpected<BoundExpressionId> RejectAggregateMisuse(
      const AggregateFunction& function, SourceSpan span) {
    return RejectExpression(BindErrorCode::kAggregateMisuse, span,
                            "misuse of aggregate function " + std::string{function.name()} + "()");
  }

  [[nodiscard]] BindingStepResult BeginFunctionBinding(BindingFrame& frame,
                                                       const FunctionCallExpression& call,
                                                       SourceSpan span) {
    auto part = FunctionNamePart(call.name);
    if (!part.has_value()) {
      return std::unexpected(std::move(part.error()));
    }
    frame.name = std::move(*part);
    const std::string_view name = frame.name.value();
    frame.special = SelectSpecialScalar(name);
    const bool has_wildcard = HasWildcardArgument(call);
    const std::size_t argument_count = has_wildcard ? 0U : call.arguments.size();
    if (auto admitted = ValidateFunctionArgumentCount(argument_count, span, name);
        !admitted.has_value()) {
      return std::unexpected(std::move(admitted.error()));
    }
    frame.scalar = FindRegisteredScalar(name, argument_count);
    if (frame.scalar != nullptr) {
      frame.phase = BindingPhase::ScalarArguments;
    } else if (frame.special == SpecialScalarKind::Coalesce ||
               frame.special == SpecialScalarKind::Conditional) {
      const bool valid =
          SpecialScalarAcceptsArgumentCount(frame.special, name, call.arguments.size());
      frame.phase = valid ? BindingPhase::LazyArguments : BindingPhase::InvalidArguments;
      frame.wrong_arity = true;
    } else if (frame.special == SpecialScalarKind::Likelihood) {
      if (!LikelihoodArgumentCountAccepted(call, name, has_wildcard)) {
        if (preparation_phase_ == ExpressionPreparationPhase::IncomingValues) {
          return CompleteBinding(WrongArity(call.name.span, name));
        }
        frame.phase = BindingPhase::InvalidArguments;
        frame.wrong_arity = true;
      } else {
        auto probability = LikelihoodProbability(call, name);
        if (frame.scope.purpose != BindingPurpose::Executable) {
          if (!probability.has_value()) {
            if (frame.scope.purpose == BindingPurpose::ComparisonNames) {
              comparison_names_->failed = true;
            } else {
              if (auto recorded = RecordOrdinaryNameDiagnostic(std::move(probability));
                  !recorded.has_value()) {
                return std::unexpected(std::move(recorded.error()));
              }
            }
          } else {
            frame.probability = *probability;
          }
          frame.phase = BindingPhase::LikelihoodArguments;
        } else if (!probability.has_value()) {
          return std::unexpected(std::move(probability.error()));
        } else {
          frame.probability = *probability;
          frame.phase = BindingPhase::LikelihoodOperand;
          return DescendBinding(call.arguments.front(), frame.scope);
        }
      }
    } else if (const AggregateFunction* aggregate = FindRegisteredAggregate(name, argument_count);
               aggregate != nullptr) {
      frame.aggregate = aggregate;
      return BeginAggregateBinding(frame, call, span, has_wildcard);
    } else {
      frame.phase = BindingPhase::InvalidArguments;
      frame.wrong_arity = FunctionNameExists(name) || AggregateFunctionNameExists(name) ||
                          frame.special != SpecialScalarKind::None;
    }
    if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
      auto diagnostic = frame.phase == BindingPhase::InvalidArguments
                            ? RecordOrdinaryNameDiagnostic(
                                  frame.wrong_arity ? WrongArity(call.name.span, name)
                                                    : NoSuchFunction(call.name.span, name))
                            : RecordOrdinaryNameDiagnostic(
                                  RejectScalarModifiers(call, span, name, argument_count));
      if (!diagnostic.has_value()) {
        return std::unexpected(std::move(diagnostic.error()));
      }
    }
    if (has_wildcard && frame.phase != BindingPhase::LazyArguments) {
      return FinishFunctionBinding(frame, call, span);
    }
    frame.arguments.reserve(call.arguments.size());
    if (call.arguments.empty()) {
      return FinishFunctionBinding(frame, call, span);
    }
    return DescendBinding(call.arguments.front(), frame.scope);
  }

  [[nodiscard]] BindingStepResult FinishFunctionBinding(BindingFrame& frame,
                                                        const FunctionCallExpression& call,
                                                        SourceSpan span) {
    if (frame.scope.purpose == BindingPurpose::OrdinaryNames &&
        ordinary_names_->error.has_value()) {
      return BindingStep{SuppressedNameFailure{}};
    }
    if (frame.phase != BindingPhase::InvalidArguments &&
        frame.scope.purpose == BindingPurpose::ComparisonNames && !CanProduceBindingValue(frame)) {
      const std::size_t arguments = HasWildcardArgument(call) ? 0U : call.arguments.size();
      if (auto modifiers = RejectScalarModifiers(call, span, frame.name.value(), arguments);
          !modifiers.has_value()) {
        return std::unexpected(std::move(modifiers.error()));
      }
      return CompleteNameBindingWithoutValue();
    }
    switch (frame.phase) {
      case BindingPhase::ScalarArguments:
        return CompleteBinding(
            FinishScalarCallBinding(*frame.scalar, call, span, std::move(frame.arguments)));
      case BindingPhase::LazyArguments:
        return CompleteBinding(FinishLazySpecialBinding(call, span, frame.name.value(),
                                                        frame.special, std::move(frame.arguments)));
      case BindingPhase::LikelihoodArguments:
        assert(!frame.arguments.empty());
        return CompleteBinding(FinishLikelihoodBinding(frame.syntax, call, span, frame.name.value(),
                                                       frame.arguments.front(), frame.probability));
      case BindingPhase::InvalidArguments: {
        {
          [[maybe_unused]] const auto discarded = std::move(frame.arguments);
        }
        return CompleteBinding(frame.wrong_arity
                                   ? WrongArity(call.name.span, frame.name.value())
                                   : NoSuchFunction(call.name.span, frame.name.value()));
      }
      default:
        return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant, span,
                                                "function binding continuation is invalid"));
    }
  }

  [[nodiscard]] BindingStepResult ResumeBinding(BindingFrame& frame,
                                                const BindingCompletion& completion) {
    const Expression& expression = tree_.expression(frame.syntax);
    const auto* child = std::get_if<BoundExpressionId>(&completion);
    assert(child != nullptr || frame.scope.purpose != BindingPurpose::Executable);
    frame.nonvalue_child = frame.nonvalue_child || child == nullptr;
    switch (frame.phase) {
      case BindingPhase::Parenthesized:
        return child != nullptr ? BindingStep{*child} : CompleteNameBindingWithoutValue();
      case BindingPhase::UnaryOperand:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(
            AppendBoundUnary(ToBoundUnary(std::get<UnaryExpression>(expression.payload).op), *child,
                             expression.span, ActiveConstruction()));
      case BindingPhase::BinaryLeft:
        if (child != nullptr) {
          frame.left = *child;
        }
        frame.phase = BindingPhase::BinaryRight;
        return DescendBinding(std::get<BinaryExpression>(expression.payload).right, frame.scope);
      case BindingPhase::BinaryRight:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(FinishBinaryBinding(std::get<BinaryExpression>(expression.payload),
                                                   expression.span, frame.left, *child));
      case BindingPhase::NameNullOperand:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        frame.left = *child;
        frame.phase = BindingPhase::BinaryRight;
        return DescendBinding(std::get<BinaryExpression>(expression.payload).right, frame.scope);
      case BindingPhase::NameIsRight:
        if (child == nullptr ||
            (ordinary_names_->error.has_value() && !TruthLiteral(*child).has_value())) {
          return BindingStep{AbortedNameWalk{}};
        }
        frame.left = *child;
        frame.phase = BindingPhase::NameIsLeft;
        return DescendBinding(std::get<BinaryExpression>(expression.payload).left, frame.scope);
      case BindingPhase::NameIsLeft:
        if (!CanProduceBindingValue(frame)) {
          return BindingStep{AbortedNameWalk{}};
        }
        assert(child != nullptr);
        return CompleteBinding(FinishBinaryBinding(std::get<BinaryExpression>(expression.payload),
                                                   expression.span, *child, frame.left));
      case BindingPhase::CollationOperand:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(FinishCollationBinding(
            std::get<CollateExpression>(expression.payload), expression.span, *child));
      case BindingPhase::CastOperand:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(FinishCastBinding(std::get<CastExpression>(expression.payload),
                                                 expression.span, *child));
      case BindingPhase::NullTestOperand:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(FinishNullTestBinding(
            std::get<NullTestExpression>(expression.payload), expression.span, *child));
      case BindingPhase::BetweenOperand:
        if (child != nullptr) {
          frame.arguments.push_back(*child);
        }
        frame.phase = BindingPhase::BetweenLow;
        return DescendBinding(std::get<BetweenExpression>(expression.payload).low, frame.scope);
      case BindingPhase::BetweenLow:
        if (child != nullptr) {
          frame.arguments.push_back(*child);
        }
        frame.phase = BindingPhase::BetweenHigh;
        return DescendBinding(std::get<BetweenExpression>(expression.payload).high, frame.scope);
      case BindingPhase::BetweenHigh:
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(FinishBetweenBinding(std::get<BetweenExpression>(expression.payload),
                                                    expression.span, frame.arguments[0],
                                                    frame.arguments[1], *child));
      case BindingPhase::CaseChildren: {
        const auto& case_expr = std::get<CaseExpression>(expression.payload);
        if (child != nullptr) {
          frame.arguments.push_back(*child);
        }
        ++frame.next_argument;
        if (const auto next = CaseChildSyntax(case_expr, frame.next_argument); next.has_value()) {
          return DescendBinding(*next, frame.scope);
        }
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        return CompleteBinding(
            FinishCaseBinding(case_expr, expression.span, std::move(frame.arguments)));
      }
      case BindingPhase::MembershipOperand: {
        if (child != nullptr) {
          frame.left = *child;
        }
        const auto& membership = std::get<InExpression>(expression.payload);
        if (frame.membership == InSyntaxForm::EmptyPreserved) {
          if (!CanProduceBindingValue(frame)) {
            return CompleteNameBindingWithoutValue();
          }
          assert(child != nullptr);
          return CompleteBinding(
              FinishInBinding(membership, expression.span, frame.membership, *child, {}));
        }
        frame.arguments.reserve(membership.values.size());
        frame.phase = BindingPhase::MembershipValues;
        return NextMembershipValue(frame, membership, expression.span);
      }
      case BindingPhase::MembershipValues: {
        const auto& membership = std::get<InExpression>(expression.payload);
        if (child != nullptr) {
          frame.arguments.push_back(*child);
        }
        ++frame.next_argument;
        return NextMembershipValue(frame, membership, expression.span);
      }
      case BindingPhase::ScalarArguments:
      case BindingPhase::LazyArguments:
      case BindingPhase::InvalidArguments:
      case BindingPhase::LikelihoodArguments: {
        const auto& call = std::get<FunctionCallExpression>(expression.payload);
        if (child != nullptr) {
          frame.arguments.push_back(*child);
        }
        ++frame.next_argument;
        return frame.next_argument < call.arguments.size()
                   ? DescendBinding(call.arguments[frame.next_argument], frame.scope)
                   : FinishFunctionBinding(frame, call, expression.span);
      }
      case BindingPhase::LikelihoodOperand:
        assert(child != nullptr);
        return CompleteBinding(FinishLikelihoodBinding(
            frame.syntax, std::get<FunctionCallExpression>(expression.payload), expression.span,
            frame.name.value(), *child, frame.probability));
      case BindingPhase::AggregateArguments:
      case BindingPhase::AggregateOrdering:
      case BindingPhase::AggregateFilter:
        return ResumeAggregateBinding(frame, child);
      case BindingPhase::Enter:
        return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant, expression.span,
                                                "binding continuation has no parent operation"));
    }
    return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant, expression.span,
                                            "binding continuation phase is invalid"));
  }

  [[nodiscard]] BindingStepResult ResumeAggregateBinding(BindingFrame& frame,
                                                         const BoundExpressionId* child) {
    const Expression& expression = tree_.expression(frame.syntax);
    if (!frame.aggregate_work.has_value()) {
      return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant, expression.span,
                                              "aggregate continuation has no work owner"));
    }
    auto& work = *frame.aggregate_work;
    const auto& call = std::get<FunctionCallExpression>(expression.payload);
    if (frame.phase == BindingPhase::AggregateArguments) {
      if (child != nullptr) {
        frame.arguments.push_back(*child);
      }
      ++frame.next_argument;
      if (frame.next_argument < call.arguments.size()) {
        return DescendBinding(call.arguments[frame.next_argument], work.argument_scope);
      }
      return BeginAggregateModifiers(frame, call, expression.span, work);
    }
    if (frame.phase == BindingPhase::AggregateOrdering) {
      if (CanProduceBindingValue(frame)) {
        assert(child != nullptr);
        auto term = FinishAggregateOrderingTerm(call.order_by[frame.next_argument],
                                                work.modifier_scope, *child);
        if (!term.has_value()) {
          return std::unexpected(std::move(term.error()));
        }
        work.order_by.push_back(*term);
      }
      ++frame.next_argument;
      return NextAggregateModifier(frame, call, expression.span, work);
    }
    if (frame.phase == BindingPhase::AggregateFilter) {
      if (child != nullptr) {
        work.filter = *child;
      }
      return FinishAggregateBinding(frame, call, expression.span, work);
    }
    return CompleteBinding(RejectExpression(BindErrorCode::kInternalInvariant, expression.span,
                                            "aggregate continuation phase is invalid"));
  }

  [[nodiscard]] BindingStepResult BeginAggregateBinding(BindingFrame& frame,
                                                        const FunctionCallExpression& call,
                                                        SourceSpan span, bool has_wildcard) {
    if (frame.scope.purpose == BindingPurpose::OrdinaryNames &&
        frame.scope.aggregates == AggregatePermission::kProhibited) {
      if (auto recorded =
              RecordOrdinaryNameDiagnostic(RejectAggregateMisuse(*frame.aggregate, span));
          !recorded.has_value()) {
        return std::unexpected(std::move(recorded.error()));
      }
    }
    auto& work = frame.aggregate_work.emplace(AggregateBindingWork{});
    if (frame.scope.purpose == BindingPurpose::ComparisonNames &&
        frame.scope.aggregates != AggregatePermission::kProhibited) {
      comparison_names_->encountered_aggregate = true;
    }
    work.checkpoint = SaveBindingArena();
    work.capture_prefix = ActiveQuery().captures.size();
    work.discarded_local_order =
        !replaying_discarded_aggregate_ &&
        std::ranges::any_of(discarded_order_bindings_, [](const DiscardedOrderBinding& binding) {
          return !binding.rolls_back;
        });
    work.argument_scope = frame.scope;
    work.argument_scope.requires_value =
        frame.scope.purpose == BindingPurpose::Executable &&
        (frame.scope.requires_value ||
         active_aggregate_phase_ != AggregateOccurrencePhase::kOrderBy);
    work.argument_scope.requires_scalar_width =
        !work.discarded_local_order &&
        frame.scope.aggregates != AggregatePermission::kDiscardedLocalOrder;
    work.argument_scope.aggregates = AggregatePermission::kProhibited;
    frame.phase = BindingPhase::AggregateArguments;
    if (!has_wildcard) {
      frame.arguments.reserve(call.arguments.size());
      if (!call.arguments.empty()) {
        return DescendBinding(call.arguments.front(), work.argument_scope);
      }
    }
    return BeginAggregateModifiers(frame, call, span, work);
  }

  [[nodiscard]] BindingStepResult BeginAggregateModifiers(BindingFrame& frame,
                                                          const FunctionCallExpression& call,
                                                          SourceSpan span,
                                                          AggregateBindingWork& work) {
    if (frame.scope.aggregates == AggregatePermission::kProhibited) {
      if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
        return BindingStep{SuppressedNameFailure{}};
      }
      return CompleteBinding(RejectAggregateMisuse(*frame.aggregate, span));
    }
    work.modifier_scope = work.argument_scope;
    if (work.discarded_local_order ||
        frame.scope.aggregates == AggregatePermission::kDiscardedLocalOrder) {
      work.modifier_scope.requires_value = false;
    }
    if (frame.scope.purpose != BindingPurpose::Executable
            ? (!call.arguments.empty() && !HasWildcardArgument(call))
            : !frame.arguments.empty()) {
      work.order_by.reserve(call.order_by.size());
    }
    frame.next_argument = 0;
    return NextAggregateModifier(frame, call, span, work);
  }

  [[nodiscard]] BindingStepResult NextAggregateModifier(BindingFrame& frame,
                                                        const FunctionCallExpression& call,
                                                        SourceSpan span,
                                                        AggregateBindingWork& work) {
    const bool has_arguments = frame.scope.purpose != BindingPurpose::Executable
                                   ? !call.arguments.empty() && !HasWildcardArgument(call)
                                   : !frame.arguments.empty();
    if (has_arguments && frame.next_argument < call.order_by.size()) {
      frame.phase = BindingPhase::AggregateOrdering;
      return DescendBinding(call.order_by[frame.next_argument].expression, work.modifier_scope);
    }
    if (call.filter.has_value()) {
      frame.phase = BindingPhase::AggregateFilter;
      BindScope filter_scope = frame.scope;
      filter_scope.aggregates = AggregatePermission::kProhibited;
      filter_scope.requires_value = work.modifier_scope.requires_value;
      filter_scope.requires_scalar_width = work.modifier_scope.requires_scalar_width;
      return DescendBinding(*call.filter, filter_scope);
    }
    return FinishAggregateBinding(frame, call, span, work);
  }

  [[nodiscard]] BindingStepResult FinishAggregateBinding(BindingFrame& frame,
                                                         const FunctionCallExpression& call,
                                                         SourceSpan span,
                                                         AggregateBindingWork& work) {
    if (!CanProduceBindingValue(frame)) {
      return CompleteNameBindingWithoutValue();
    }
    return CompleteBinding(FinishAggregateCall(
        frame.syntax, *frame.aggregate, call, span, frame.scope, work.checkpoint,
        work.capture_prefix, std::move(frame.arguments), std::move(work.order_by), work.filter));
  }

  [[nodiscard]] BindingStepResult NextMembershipValue(BindingFrame& frame,
                                                      const InExpression& membership,
                                                      SourceSpan span) {
    if (frame.next_argument == membership.values.size()) {
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      return CompleteBinding(FinishInBinding(membership, span, frame.membership, frame.left,
                                             std::move(frame.arguments)));
    }
    BindScope value_scope = frame.scope;
    if (frame.membership == InSyntaxForm::List && value_scope.on_origin.has_value()) {
      value_scope.on_origin = value_scope.on_origin->WithRetirementBlocked();
    }
    return DescendBinding(membership.values[frame.next_argument], value_scope);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindUnsupportedExpression(ExpressionId id,
                                                                          BindScope) {
    return RejectExpression(BindErrorCode::kUnsupportedFeature, tree_.expression(id).span,
                            "wildcard expressions are not supported here");
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendLiteralToken(
      const LiteralExpression& literal, SourceSpan span, ExpressionProperties properties) {
    const auto owned = Slice(impl_->syntax.source(), literal.token);
    if (!owned.has_value()) {
      return RejectExpression(BindErrorCode::kInternalInvariant, literal.token,
                              "literal token is outside its bound source owner");
    }
    return AppendExpression(span,
                            BoundLiteralTokenExpression{.kind = literal.kind, .token = *owned},
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindLiteral(const LiteralExpression& literal,
                                                            const SourceSpan& span,
                                                            BindScope scope) {
    BindExpected<void> validated = ValidateLiteralToken(literal);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    const std::string_view token = SpanText(literal.token);
    if (literal.kind == LiteralKind::kTrue || literal.kind == LiteralKind::kFalse) {
      BindExpected<std::optional<BoundExpressionId>> resolved =
          ResolveSingleName(token, span, scope);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      if (resolved->has_value()) {
        return **resolved;
      }
      return AppendBooleanConstant(literal.kind == LiteralKind::kTrue, span, active_on_origin_);
    }
    if (literal.kind == LiteralKind::kString && !token.empty() && token.front() == '"') {
      BindExpected<std::string> name = Dequote(literal.token);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      BindExpected<std::optional<BoundExpressionId>> resolved =
          ResolveSingleName(*name, span, scope);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      if (resolved->has_value()) {
        return **resolved;
      }
      if (!options_.enable_double_quoted_strings) {
        return NoSuchColumn(span);
      }
      if (active_value_required_) {
        return AppendExpression(span,
                                BoundLiteralExpression{.value = SqlValue::Text(std::move(*name))},
                                {}, ExpressionFlagSource::Syntax);
      }
    }

    ExpressionProperties properties;
    if (literal.kind == LiteralKind::kInteger) {
      properties.truth_hint = IntegerLiteralTruthHint(token);
    }
    if (!active_value_required_ && IsValueLiteralKind(literal.kind)) {
      return AppendLiteralToken(literal, span, properties);
    }
    auto value = MaterializeLiteralValue(literal.kind, token, literal.token);
    if (!value.has_value()) {
      return std::unexpected(std::move(value.error()));
    }
    const bool numeric =
        literal.kind == LiteralKind::kInteger || literal.kind == LiteralKind::kReal;
    return AppendExpression(
        span,
        BoundLiteralExpression{
            .value = std::move(*value),
            .numeric_token_kind = numeric ? std::optional{literal.kind} : std::nullopt,
        },
        properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<void> ValidateLiteralToken(const LiteralExpression& literal,
                                                        bool allow_default_name = false) const {
    return ValidateLiteralToken(tree_, literal, allow_default_name);
  }

  [[nodiscard]] static BindExpected<void> ValidateLiteralToken(const SyntaxTree& tree,
                                                               const LiteralExpression& literal,
                                                               bool allow_default_name) {
    const std::string_view token = SpanText(tree, literal.token);
    const bool bare_default = allow_default_name && literal.kind == LiteralKind::kString &&
                              !IsQuotedToken(token) && IsBareDefaultNameToken(token);
    if (!bare_default && !LiteralTokenMatchesKind(literal.kind, token)) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, literal.token,
                      "literal token does not match its AST kind: " + std::string{token}));
    }
    return {};
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindVariable(ExpressionId id,
                                                             const VariableExpression&,
                                                             const SourceSpan& span) {
    if (!parameter_bindings_[id.value].has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "parameter was not assigned"));
    }
    const std::optional<BoundParameterId>& parameter = parameter_bindings_[id.value];
    return AppendExpression(
        span, BoundParameterExpression{.parameter = parameter.value_or(BoundParameterId{0})}, {},
        ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindIdentifier(
      const IdentifierExpression& identifier, BindScope scope) {
    BindExpected<DecodedNameParts> parts = NameParts(identifier.name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->size() == 1U) {
      BindExpected<std::optional<BoundExpressionId>> resolved =
          ResolveSingleName(parts->front(), identifier.name.span, scope);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      if (resolved->has_value()) {
        return **resolved;
      }
      const std::string_view token = SpanText(identifier.name.parts.front());
      if (!IsQuotedToken(token) &&
          (NamesEqual(parts->front(), "true") || NamesEqual(parts->front(), "false"))) {
        return AppendExpression(
            identifier.name.span,
            BoundLiteralExpression{
                .value = SqlValue::Integer(NamesEqual(parts->front(), "true") ? 1 : 0),
                .boolean_keyword = true,
            },
            ExpressionProperties{
                .affinity = TypeAffinity::kNone,
                .collation = std::nullopt,
                .explicit_collation = false,
                .truth_hint = NamesEqual(parts->front(), "true") ? BoundTruthHint::kAlwaysTrue
                                                                 : BoundTruthHint::kAlwaysFalse,
            },
            ExpressionFlagSource::Syntax);
      }
      if (!token.empty() && token.front() == '"') {
        if (!options_.enable_double_quoted_strings) {
          return NoSuchColumn(identifier.name.span);
        }
        if (!active_value_required_) {
          return AppendLiteralToken(LiteralExpression{.kind = LiteralKind::kString,
                                                      .token = identifier.name.parts.front()},
                                    identifier.name.span, {});
        }
        return AppendExpression(
            identifier.name.span,
            BoundLiteralExpression{.value = SqlValue::Text(std::string{parts->front()})}, {},
            ExpressionFlagSource::Syntax);
      }
      return NoSuchColumn(identifier.name.span);
    }
    if (parts->size() < 2U || parts->size() > 3U || !scope.source_columns) {
      return NoSuchColumn(identifier.name.span);
    }
    const SourceQualification qualification{
        .schema =
            parts->size() == 3U ? std::optional<std::string_view>{parts->front()} : std::nullopt,
        .name = (*parts)[parts->size() - 2U],
    };
    const NameScopeView current = CurrentNameScope(scope);
    auto resolved = ResolveNameInScope(parts->back(), identifier.name.span, qualification, current,
                                       scope.aggregates);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (resolved->has_value()) {
      return **resolved;
    }
    auto outer = ResolveOuterSourceName(parts->back(), identifier.name.span, qualification,
                                        VisibleOuterNames(current), scope.aggregates);
    if (!outer.has_value()) {
      return std::unexpected(std::move(outer.error()));
    }
    if (outer->has_value()) {
      return **outer;
    }
    return NoSuchColumn(identifier.name.span);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindExpressionTemplateCopy(
      ExpressionId syntax, const NameScopeView& definition_scope, BindScope copy_scope,
      SourceSpan span, bool hide_result_aliases) {
    if (copy_scope.purpose == BindingPurpose::OrdinaryNames) {
      copy_scope.purpose = BindingPurpose::Executable;
    }
    const std::size_t binding_width = tree_.select_queries().size();
    const std::size_t previous_size = query_bindings_.size();
    if (binding_width > query_bindings_.max_size() - previous_size) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "query binding cache size overflow"));
    }
    const std::size_t previous_base = query_binding_base_;
    query_bindings_.resize(previous_size + binding_width);
    query_binding_base_ = previous_size;

    NameScopeView names = definition_scope;
    names.scope = copy_scope;
    names.scope.result_aliases = copy_scope.result_aliases && !hide_result_aliases;
    struct RestoreTemplateScope {
      StatementBinder& binder;
      const NameScopeView* previous_names;
      bool previous_template;
      std::optional<BoundQueryId> previous_owner;
      std::size_t previous_base;
      std::size_t previous_size;
      ~RestoreTemplateScope() {
        binder.expression_owner_ = previous_owner;
        binder.binding_validated_template_ = previous_template;
        binder.definition_name_scope_ = previous_names;
        binder.query_binding_base_ = previous_base;
        assert(binder.query_bindings_.size() >= previous_size);
        while (binder.query_bindings_.size() > previous_size) {
          binder.query_bindings_.pop_back();
        }
      }
    };
    const RestoreTemplateScope restore{
        .binder = *this,
        .previous_names = std::exchange(definition_name_scope_, &names),
        .previous_template = std::exchange(binding_validated_template_, true),
        .previous_owner = std::exchange(expression_owner_, active_query_),
        .previous_base = previous_base,
        .previous_size = previous_size,
    };
    if (copy_scope.purpose == BindingPurpose::ComparisonNames) {
      return RequireBindingValue(
          BindExpression<BindingPurpose::ComparisonNames>(syntax, copy_scope), span);
    }
    return BindExpression(syntax, copy_scope);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindResultDefinitionCopy(
      const ResultDefinition& definition, const NameScopeView& definition_scope,
      BindScope copy_scope, SourceSpan span) {
    if (!definition.syntax.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "result definition copy has no syntax"));
    }
    return BindExpressionTemplateCopy(*definition.syntax, definition_scope, copy_scope, span, true);
  }

  [[nodiscard]] BindExpected<void> ValidateExpressionSyntax(ExpressionId syntax,
                                                            const NameScopeView& definition_scope,
                                                            BindScope validation_scope,
                                                            SourceSpan span) {
    const RestoreOrdinaryNames restore_ordinary_names{
        .current = ordinary_names_,
        .previous = std::exchange(ordinary_names_, nullptr),
    };
    const RestoreMode restore_validation{
        .mode = validating_expression_values_,
        .previous = std::exchange(validating_expression_values_, true),
    };
    const RestoreMode restore_type_info{
        .mode = record_values_type_info_,
        .previous = std::exchange(record_values_type_info_, false),
    };
    const BindingArenaCheckpoint checkpoint = SaveBindingArena();
    auto bound = BindExpressionTemplateCopy(syntax, definition_scope, validation_scope, span, true);
    RestoreBindingArena(checkpoint);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    return {};
  }

  [[nodiscard]] static BindScope ResultValueScope(const NameScopeView& definition_scope) noexcept {
    return BindScope{
        .source_columns = definition_scope.scope.source_columns,
        .result_aliases = false,
        .aggregates = AggregatePermission::kAllowed,
        .requires_value = true,
    };
  }

  [[nodiscard]] BindExpected<void> ValidateResultDefinition(std::size_t definition_index,
                                                            const NameScopeView& definition_scope,
                                                            SourceSpan span) {
    if (definition_index >= definition_scope.result_definitions.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "result definition validation index is invalid"));
    }
    const ResultDefinition& definition = definition_scope.result_definitions[definition_index];
    if (definition.value_checked || !definition.syntax.has_value()) {
      return {};
    }
    const ExpressionId primary_syntax = definition.syntax.value();
    const std::size_t additional_count = definition.additional_syntax.size();
    if (auto validated = ValidateExpressionSyntax(primary_syntax, definition_scope,
                                                  ResultValueScope(definition_scope), span);
        !validated.has_value()) {
      return validated;
    }
    for (std::size_t index = 0; index < additional_count; ++index) {
      const ExpressionId syntax =
          definition_scope.result_definitions[definition_index].additional_syntax[index];
      if (auto validated = ValidateExpressionSyntax(syntax, definition_scope,
                                                    ResultValueScope(definition_scope), span);
          !validated.has_value()) {
        return validated;
      }
    }
    definition_scope.result_definitions[definition_index].value_checked = true;
    return {};
  }

  [[nodiscard]] BindExpected<void> ValidateResultDefinitionsInSyntaxOrder(
      const NameScopeView& definition_scope) {
    std::size_t additional_count = 0;
    for (const ResultDefinition& definition : definition_scope.result_definitions) {
      additional_count = std::max(additional_count, definition.additional_syntax.size());
      if (definition.value_checked || !definition.syntax.has_value()) {
        continue;
      }
      const ExpressionId syntax = *definition.syntax;
      if (auto validated =
              ValidateExpressionSyntax(syntax, definition_scope, ResultValueScope(definition_scope),
                                       tree_.expression(syntax).span);
          !validated.has_value()) {
        return validated;
      }
    }
    for (std::size_t row = 0; row < additional_count; ++row) {
      for (const ResultDefinition& definition : definition_scope.result_definitions) {
        if (definition.value_checked || row >= definition.additional_syntax.size()) {
          continue;
        }
        const ExpressionId syntax = definition.additional_syntax[row];
        if (auto validated = ValidateExpressionSyntax(syntax, definition_scope,
                                                      ResultValueScope(definition_scope),
                                                      tree_.expression(syntax).span);
            !validated.has_value()) {
          return validated;
        }
      }
    }
    for (ResultDefinition& definition : definition_scope.result_definitions) {
      if (definition.syntax.has_value()) {
        definition.value_checked = true;
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindAliasReference(
      std::size_t result_index, const NameScopeView& definition_scope, SourceSpan span,
      AliasAggregatePermissions permissions, std::optional<BoundQueryId> context = std::nullopt) {
    if (result_index >= definition_scope.result_columns.size() ||
        result_index >= definition_scope.result_definitions.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "result alias definition is unavailable"));
    }
    const BoundExpressionId target = definition_scope.result_columns[result_index].expression;
    const ResultDefinition& definition = definition_scope.result_definitions[result_index];
    const ExpressionProperties properties = Properties(target);
    if (properties.references_aggregate) {
      bool definition_owns_aggregate = false;
      auto dependency = [&](const BoundQueryCapture& capture) {
        const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
        definition_owns_aggregate =
            definition_owns_aggregate ||
            (aggregate != nullptr && aggregate->query == definition_scope.query);
        return true;
      };
      if (!VisitQueryDependencies(impl_->expressions, impl_->source_columns, target,
                                  CaptureLookup(), BoundSourceDependency::kBinding, dependency)) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "aggregate alias has invalid dependencies"));
      }
      if (definition_owns_aggregate &&
          (permissions.definition == AggregatePermission::kProhibited ||
           (context.has_value() && permissions.definition == AggregatePermission::kGrouping))) {
        return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, span,
                                           "misuse of aggregate function through result alias"));
      }
      if (context.has_value() && permissions.consumer == AggregatePermission::kGrouping) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, span,
                        "aggregate functions are not allowed in the GROUP BY clause"));
      }
    }
    if (context.has_value()) {
      const auto* subquery =
          std::get_if<BoundSubqueryExpression>(&impl_->expressions[target.value()].payload);
      if (subquery != nullptr) {
        const BoundQuery& query = Query(subquery->query);
        if (query.destination == BoundQueryDestination::kScalar &&
            query.output_columns.size() != 1U) {
          return std::unexpected(
              BinderError(BindErrorCode::kColumnCountMismatch, span, "row value misused"));
        }
      }
    }
    if (definition.has_subqueries &&
        definition_scope.scope.purpose == BindingPurpose::ComparisonNames) {
      assert(comparison_names_ != nullptr);
      comparison_names_->encountered_query = true;
    } else if (definition.has_subqueries) {
      if (!definition.syntax.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "query-containing result definition has no syntax"));
      }
      const BindScope copy_scope{
          .source_columns = definition_scope.scope.source_columns,
          .result_aliases = false,
          .aggregates = permissions.definition,
          .requires_value = active_value_required_,
      };
      auto copied = BindResultDefinitionCopy(definition, definition_scope, copy_scope, span);
      if (!copied.has_value()) {
        return std::unexpected(std::move(copied.error()));
      }
      auto expression =
          AppendExpression(span,
                           BoundAliasReferenceExpression{
                               .target = *copied,
                               .context = definition_scope.query,
                           },
                           Properties(*copied), ExpressionFlagSource::ExplicitProperties);
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
        return std::unexpected(std::move(captured.error()));
      }
      return *expression;
    }
    if (active_value_required_ && !definition.value_checked) {
      if (auto validated = ValidateResultDefinition(result_index, definition_scope, span);
          !validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
    }
    ExpressionProperties alias_properties = properties;
    if (context.has_value() && alias_properties.references_aggregate) {
      alias_properties.contains_aggregate = false;
    }
    auto expression = AppendExpression(span,
                                       BoundAliasReferenceExpression{
                                           .target = target,
                                           .context = definition_scope.query,
                                       },
                                       alias_properties, ExpressionFlagSource::ExplicitProperties);
    if (!expression.has_value()) {
      return std::unexpected(std::move(expression.error()));
    }
    if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
      return std::unexpected(std::move(captured.error()));
    }
    return *expression;
  }

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveSingleName(
      std::string_view name, SourceSpan span, BindScope scope) {
    const NameScopeView current = CurrentNameScope(scope);
    auto resolved = ResolveNameInScope(name, span, std::nullopt, current, scope.aggregates);
    if (!resolved.has_value() || resolved->has_value()) {
      return resolved;
    }
    if (scope.source_columns) {
      return ResolveOuterSourceName(name, span, std::nullopt, VisibleOuterNames(current),
                                    scope.aggregates);
    }
    return std::optional<BoundExpressionId>{};
  }

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveNameInScope(
      std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
      const NameScopeView& scope, AggregatePermission consumer_aggregates) {
    const std::optional<BoundQueryId> context =
        scope.query == active_query_ ? std::nullopt : std::optional{scope.query};
    if (scope.scope.source_columns) {
      auto resolved =
          ResolveSourceName(name, span, qualification, scope.sources, scope.table_sources);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      if (resolved->has_value()) {
        if (context.has_value()) {
          if (auto captured = RecordQueryCaptures(**resolved); !captured.has_value()) {
            return std::unexpected(std::move(captured.error()));
          }
        }
        return resolved;
      }
    }
    if (!qualification.has_value() && scope.scope.result_aliases) {
      const auto column = FindResultName(name, scope.result_columns, scope.result_definitions);
      if (column.has_value()) {
        auto expression = BindAliasReference(*column, scope, span,
                                             AliasAggregatePermissions{
                                                 .definition = scope.scope.aggregates,
                                                 .consumer = consumer_aggregates,
                                             },
                                             context);
        if (!expression.has_value()) {
          return std::unexpected(std::move(expression.error()));
        }
        return std::optional<BoundExpressionId>{*expression};
      }
    }
    return std::optional<BoundExpressionId>{};
  }

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveOuterSourceName(
      std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
      const NameScopeView* outer, AggregatePermission consumer_aggregates) {
    for (const NameScopeView* scope = outer; scope != nullptr; scope = VisibleOuterNames(*scope)) {
      if (!scope->scope.source_columns) {
        break;
      }
      auto resolved = ResolveNameInScope(name, span, qualification, *scope, consumer_aggregates);
      if (!resolved.has_value() || resolved->has_value()) {
        return resolved;
      }
    }
    return std::optional<BoundExpressionId>{};
  }

  [[nodiscard]] BindExpected<void> ValidateRequiredResultDefinitions() {
    if (binding_only_ || !BoundQueryRequiresResultValues(ActiveQuery(), impl_->expressions)) {
      return {};
    }
    const std::size_t core_begin = ActiveQuery().core_begin;
    const std::size_t core_count = ActiveQuery().core_count;
    for (std::size_t index = 0; index < core_count; ++index) {
      const std::size_t global_index = core_begin + index;
      const NameScopeView names =
          QueryCoreNameScope(global_index,
                             BindScope{
                                 .source_columns = true,
                                 .result_aliases = false,
                                 .aggregates = AggregatePermission::kAllowed,
                                 .requires_value = true,
                             },
                             AggregateOccurrencePhase::kResult);
      if (auto validated = ValidateResultDefinitionsInSyntaxOrder(names); !validated.has_value()) {
        return validated;
      }
    }
    return {};
  }

  [[nodiscard]] bool QualifiedSourceMatches(
      const SourceState& source, const SourceQualification& qualification) const noexcept {
    if (qualification.subquery_only) {
      const std::string_view effective = source.alias.has_value() ? std::string_view{*source.alias}
                                                                  : std::string_view{source.name};
      return source.subquery && !effective.empty() && NamesEqual(qualification.name, effective);
    }
    if (source.subquery) {
      const std::string_view effective = source.alias.has_value() ? std::string_view{*source.alias}
                                                                  : std::string_view{source.name};
      return !qualification.schema.has_value() && !effective.empty() &&
             NamesEqual(qualification.name, effective);
    }
    const std::string_view schema =
        source.table.has_value() || source.schema_table ? catalog_->schema_name() : "*";
    if (qualification.schema.has_value() && !NamesEqual(*qualification.schema, schema)) {
      return false;
    }
    const std::string_view qualifier = qualification.name;
    if (source.alias.has_value()) {
      return NamesEqual(qualifier, *source.alias);
    }
    if (source.schema_table) {
      return IsSchemaTableName(qualifier);
    }
    return NamesEqual(qualifier, source.name);
  }

  [[nodiscard]] std::optional<BoundSourceColumnId> FindSourceColumn(
      const SourceState& source, std::string_view name,
      std::span<const BoundSourceColumn> columns) const noexcept {
    if (source.table.has_value()) {
      const std::optional<ColumnId> column = catalog_->FindColumn(*source.table, name);
      if (!column.has_value() ||
          column->value > std::numeric_limits<std::size_t>::max() - source.source_column_begin) {
        return std::nullopt;
      }
      const std::size_t index = source.source_column_begin + column->value;
      if (index > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
      }
      return BoundSourceColumnId{static_cast<std::uint32_t>(index)};
    }
    const auto column = FindNamedSourceColumn(
        name, columns.subspan(source.source_column_begin, source.source_column_count));
    return column.has_value() ? std::optional{BoundSourceColumnId{static_cast<std::uint32_t>(
                                    source.source_column_begin + *column)}}
                              : std::nullopt;
  }

  [[nodiscard]] bool RowIdAvailable(const SourceState& source) const noexcept {
    return source.schema_table ||
           (source.table.has_value() && !catalog_->table(*source.table).without_rowid);
  }

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveSourceName(
      std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
      std::span<const SourceState> sources, std::span<const BoundTableSource> table_sources) {
    std::optional<BoundSourceColumnId> matched_column;
    std::optional<BoundExpressionId> matched_value;
    const auto matches = [&](const SourceState& source) {
      return !qualification.has_value() || QualifiedSourceMatches(source, *qualification);
    };
    const auto ambiguous = [&]() {
      std::string resolved_name;
      if (qualification.has_value()) {
        if (qualification->schema.has_value()) {
          resolved_name.append(*qualification->schema).push_back('.');
        }
        resolved_name.append(qualification->name).push_back('.');
      }
      resolved_name.append(name);
      return SchemaLookupError(BindErrorCode::kAmbiguousColumn, span,
                               "ambiguous column name: " + resolved_name);
    };
    for (const SourceState& source : sources) {
      if (!matches(source)) {
        continue;
      }
      if (const auto column = FindSourceColumn(source, name, impl_->source_columns);
          column.has_value()) {
        if (!qualification.has_value() &&
            impl_->source_columns[column->value()].merged_into.has_value()) {
          continue;
        }
        if (matched_column.has_value()) {
          if (JoinedColumnRepresentative(*matched_column) != JoinedColumnRepresentative(*column)) {
            return std::unexpected(ambiguous());
          }
          const auto owner = std::ranges::find(table_sources, source.id, &BoundTableSource::id);
          if (owner != table_sources.end()) {
            if (owner->join == SourceJoinKind::kRight) {
              matched_column = *column;
              matched_value.reset();
            } else if (owner->join == SourceJoinKind::kFull) {
              auto left =
                  matched_value.has_value()
                      ? BindExpected<BoundExpressionId>{*matched_value}
                      : BindColumn(*matched_column, span, ExpressionFlagSource::ExplicitProperties);
              if (!left.has_value()) {
                return std::unexpected(std::move(left.error()));
              }
              auto right = BindColumn(*column, span, ExpressionFlagSource::ExplicitProperties);
              if (!right.has_value()) {
                return std::unexpected(std::move(right.error()));
              }
              auto merged = AppendJoinedCoalesce(*left, *right, span, ExpressionFlagSource::Syntax);
              if (!merged.has_value()) {
                return std::unexpected(std::move(merged.error()));
              }
              matched_value = *merged;
              matched_column = *column;
            }
          }
          continue;
        }
        matched_column = *column;
      }
    }
    if (matched_column.has_value()) {
      if (matched_value.has_value()) {
        return matched_value;
      }
      auto bound = qualification.has_value()
                       ? BindColumn(*matched_column, span, ExpressionFlagSource::Syntax)
                       : BindJoinedValue(*matched_column, span, ExpressionFlagSource::Syntax);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      return std::optional{*bound};
    }
    if (IsRowIdName(name)) {
      std::optional<BoundSourceId> matched_rowid;
      for (const SourceState& source : sources) {
        if (matches(source) && RowIdAvailable(source)) {
          if (matched_rowid.has_value()) {
            return std::unexpected(ambiguous());
          }
          matched_rowid = source.id;
        }
      }
      if (matched_rowid.has_value()) {
        auto bound = BindRowId(*matched_rowid, span, ExpressionFlagSource::Syntax);
        if (!bound.has_value()) {
          return std::unexpected(std::move(bound.error()));
        }
        return std::optional{*bound};
      }
    }
    return std::optional<BoundExpressionId>{};
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindColumn(BoundSourceColumnId id, SourceSpan span,
                                                           ExpressionFlagSource flag_source) {
    const BoundSourceColumn& column = impl_->source_columns[id.value()];
    const std::string_view collation_name =
        column.rowid_alias ? std::string_view{"BINARY"} : column.collation_name;
    BindExpected<std::optional<BoundCollationId>> collation =
        InternOptionalCollation(collation_name, span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    return AppendExpression(span, BoundColumnExpression{.column = id},
                            ExpressionProperties{
                                .affinity = column.affinity,
                                .collation = *collation,
                                .explicit_collation = false,
                            },
                            flag_source);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> BindRowId(BoundSourceId source, SourceSpan span,
                                                          ExpressionFlagSource flag_source) {
    return AppendExpression(span, BoundRowIdExpression{.source = source},
                            ExpressionProperties{
                                .affinity = TypeAffinity::kInteger,
                                .collation = std::nullopt,
                                .explicit_collation = false,
                            },
                            flag_source);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> NoSuchColumn(SourceSpan span) const {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchColumn, span,
                                             "no such column: " + std::string{SpanText(span)}));
  }

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> BindUnaryLiteral(
      const UnaryExpression& unary, SourceSpan span) {
    if (unary.op == UnaryOperator::kNegative) {
      if (const LiteralExpression* literal = internal::UnaryNumericLiteral(tree_, unary.operand);
          literal != nullptr && literal->kind == LiteralKind::kInteger) {
        BindExpected<void> validated = ValidateLiteralToken(*literal);
        if (!validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        if (IsSignedMinimumMagnitude(SpanText(literal->token))) {
          auto value = MaterializeBoundLiteral(
              {.kind = literal->kind, .token = Utf8View{SpanText(literal->token)}}, literal->token,
              true);
          if (!value.has_value()) {
            return std::unexpected(std::move(value.error()));
          }
          auto bound = AppendExpression(span, BoundLiteralExpression{.value = std::move(*value)},
                                        {}, ExpressionFlagSource::Syntax);
          if (!bound.has_value()) {
            return std::unexpected(std::move(bound.error()));
          }
          return std::optional<BoundExpressionId>{*bound};
        }
        if (active_value_required_ && IsHexadecimalLiteral(SpanText(literal->token))) {
          const std::string stripped = StripNumericUnderscores(SpanText(literal->token));
          std::string_view digits{stripped};
          digits.remove_prefix(2);
          while (!digits.empty() && digits.front() == '0') {
            digits.remove_prefix(1);
          }
          if (digits.size() > 16U) {
            return std::unexpected(
                BinderError(BindErrorCode::kInvalidLiteral, span,
                            "hex literal too big: " + std::string{SpanText(span)}));
          }
        }
      }
    }
    return std::optional<BoundExpressionId>{};
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBoundUnary(
      BoundUnaryOperation operation, BoundExpressionId operand, SourceSpan span,
      ConstructionProperties construction) {
    ExpressionProperties properties;
    const ExpressionProperties child = Properties(operand);
    properties.contains_aggregate = child.contains_aggregate;
    properties.references_aggregate = child.references_aggregate;
    if (operation == BoundUnaryOperation::kPositive) {
      properties = child;
      properties.affinity = TypeAffinity::kNone;
      properties.truth_hint = BoundTruthHint::kNone;
    } else if (child.explicit_collation) {
      properties.collation = child.collation;
      properties.explicit_collation = true;
    }
    properties.has_subquery_flag = construction.has_subquery_flag;
    properties.has_function_flag = construction.has_function_flag;
    properties.on_origin = construction.on_origin;
    return AppendExpression(span,
                            BoundUnaryExpression{
                                .operation = operation,
                                .operand = operand,
                            },
                            properties, ExpressionFlagSource::ExplicitProperties);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBoundComparison(
      SqlComparison comparison, BoundExpressionId left, BoundExpressionId right, SourceSpan span,
      ConstructionProperties construction) {
    auto collation = SelectComparisonCollation(std::array{left, right}, span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    auto properties = PropagatedExplicitProperties(std::array{left, right});
    properties.has_subquery_flag = construction.has_subquery_flag;
    properties.has_function_flag = construction.has_function_flag;
    properties.on_origin = construction.on_origin;
    return AppendExpression(span,
                            BoundComparisonExpression{
                                .comparison = comparison,
                                .affinity = SelectComparisonAffinity(Properties(left).affinity,
                                                                     Properties(right).affinity),
                                .collation = *collation,
                                .left = left,
                                .right = right,
                            },
                            properties, ExpressionFlagSource::ExplicitProperties);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBoundBinary(
      BoundBinaryOperation operation, BoundExpressionId left, BoundExpressionId right,
      SourceSpan span, ConstructionProperties construction) {
    auto properties = PropagatedExplicitProperties(std::array{left, right});
    properties.has_subquery_flag = construction.has_subquery_flag;
    properties.has_function_flag = construction.has_function_flag;
    properties.on_origin = construction.on_origin;
    return AppendExpression(span,
                            BoundBinaryExpression{
                                .operation = operation,
                                .left = left,
                                .right = right,
                            },
                            properties, ExpressionFlagSource::ExplicitProperties);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishBinaryBinding(const BinaryExpression& binary,
                                                                    SourceSpan span,
                                                                    BoundExpressionId left,
                                                                    BoundExpressionId right) {
    if (binary.op == BinaryOperator::kLike || binary.op == BinaryOperator::kNotLike ||
        binary.op == BinaryOperator::kGlob || binary.op == BinaryOperator::kNotGlob) {
      const bool is_glob =
          binary.op == BinaryOperator::kGlob || binary.op == BinaryOperator::kNotGlob;
      const bool negated =
          binary.op == BinaryOperator::kNotLike || binary.op == BinaryOperator::kNotGlob;
      const std::string_view fn_name = is_glob ? "glob" : "like";
      auto resolved = environment_.functions().Resolve(fn_name, 2U);
      if (!resolved.has_value()) {
        return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchFunction, span,
                                                 std::string{resolved.error().message()}));
      }
      auto bound_function = InternFunction(**resolved, span);
      if (!bound_function.has_value()) {
        return std::unexpected(std::move(bound_function.error()));
      }
      auto collation = InternCollation("BINARY", span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      const ExpressionProperties properties = PropagatedExplicitProperties(std::array{left, right});
      auto call = AppendExpression(span,
                                   BoundScalarCallExpression{
                                       .function = *bound_function,
                                       .collation = *collation,
                                       .arguments = {right, left},
                                   },
                                   properties, ExpressionFlagSource::Syntax);
      if (!call.has_value() || !negated) {
        return call;
      }
      return AppendBoundUnary(BoundUnaryOperation::kLogicalNot, *call, span, ActiveConstruction());
    }
    if (binary.op == BinaryOperator::kIs || binary.op == BinaryOperator::kIsNot) {
      if (const std::optional<bool> truth = TruthLiteral(right); truth.has_value()) {
        return AppendExpression(
            span,
            BoundTruthTestExpression{
                .operand = left,
                .expected = *truth ? BoundTruthValue::kTrue : BoundTruthValue::kFalse,
                .negated = binary.op == BinaryOperator::kIsNot,
            },
            PropagatedExplicitProperties(std::array{left, right}), ExpressionFlagSource::Syntax);
      }
      if (IsDirectNullLiteral(right)) {
        BindExpected<BoundCollationId> collation = InternCollation("BINARY", span);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        ExpressionProperties properties = PropagatedExplicitProperties(std::array{left, right});
        if (IsParserFoldedNullTestOperand(binary.left)) {
          properties.truth_hint = binary.op == BinaryOperator::kIs ? BoundTruthHint::kAlwaysFalse
                                                                   : BoundTruthHint::kAlwaysTrue;
        }
        return AppendExpression(span,
                                BoundComparisonExpression{
                                    .comparison = ToSqlComparison(binary.op),
                                    .affinity = TypeAffinity::kNone,
                                    .collation = *collation,
                                    .left = left,
                                    .right = right,
                                },
                                properties, ExpressionFlagSource::Syntax);
      }
    }
    if (IsComparisonOperation(binary.op)) {
      return AppendBoundComparison(ToSqlComparison(binary.op), left, right, span,
                                   ActiveConstruction());
    }
    return AppendBoundBinary(ToBoundBinary(binary.op), left, right, span, ActiveConstruction());
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBooleanConstant(
      bool value, SourceSpan span, std::optional<BoundOnOrigin> on_origin) {
    return AppendParserConstant(value ? ParserConstant::TrueBoolean : ParserConstant::FalseBoolean,
                                span, on_origin);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendParserConstant(
      ParserConstant constant, SourceSpan span, std::optional<BoundOnOrigin> on_origin) {
    if (constant == ParserConstant::None) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "parser constant annotation is absent"));
    }
    const bool value =
        constant == ParserConstant::TrueInteger || constant == ParserConstant::TrueBoolean;
    const ExpressionProperties properties{
        .on_origin = on_origin,
        .collation = std::nullopt,
        .truth_hint = value ? BoundTruthHint::kAlwaysTrue : BoundTruthHint::kAlwaysFalse};
    return AppendExpression(
        span,
        BoundLiteralExpression{.value = SqlValue::Integer(value ? 1 : 0),
                               .boolean_keyword = constant == ParserConstant::TrueBoolean ||
                                                  constant == ParserConstant::FalseBoolean},
        properties, ExpressionFlagSource::ExplicitProperties);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishInBinding(
      const InExpression& membership, SourceSpan span, InSyntaxForm form, BoundExpressionId operand,
      std::vector<BoundExpressionId> values) {
    if (values.size() == 1U) {
      if (const auto* subquery = std::get_if<BoundSubqueryExpression>(
              &impl_->expressions[values.front().value()].payload);
          subquery != nullptr &&
          Query(subquery->query).destination == BoundQueryDestination::kMembership) {
        auto collation = SelectComparisonCollation(std::array{operand, values.front()}, span);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        auto properties = PropagatedExplicitProperties(std::array{operand});
        const ExpressionProperties rhs_properties = Properties(values.front());
        properties.contains_aggregate =
            properties.contains_aggregate || rhs_properties.contains_aggregate;
        properties.references_aggregate =
            properties.references_aggregate || rhs_properties.references_aggregate;
        return AppendExpression(
            span,
            BoundInExpression{
                .operand = operand,
                .values = {},
                .query = subquery->query,
                .affinity = SelectComparisonAffinity(Properties(operand).affinity,
                                                     Properties(values.front()).affinity),
                .collation = *collation,
                .rhs_is_constant = false,
                .negated = membership.negated,
            },
            properties, ExpressionFlagSource::Syntax);
      }
    }
    if (form == InSyntaxForm::EmptyPreserved) {
      auto value = AppendBooleanConstant(membership.negated, span, active_on_origin_);
      if (!value.has_value()) {
        return std::unexpected(std::move(value.error()));
      }
      return AppendBoundBinary(
          membership.negated ? BoundBinaryOperation::kLogicalOr : BoundBinaryOperation::kLogicalAnd,
          *value, operand, span, ActiveConstruction());
    }
    if (form == InSyntaxForm::SingletonEquality) {
      auto positive = AppendBoundUnary(
          BoundUnaryOperation::kPositive, values.front(),
          tree_.expression(membership.values.front()).span,
          ConstructionProperties{
              .has_subquery_flag = ConstructionHasSubquery(membership.values.front()),
              .has_function_flag = ConstructionHasFunction(membership.values.front()),
              .on_origin = active_on_origin_,
          });
      if (!positive.has_value()) {
        return std::unexpected(std::move(positive.error()));
      }
      auto comparison = AppendBoundComparison(SqlComparison::kEqual, operand, *positive, span,
                                              ActiveConstruction());
      if (!comparison.has_value() || !membership.negated) {
        return comparison;
      }
      return AppendBoundUnary(BoundUnaryOperation::kLogicalNot, *comparison, span,
                              ActiveConstruction());
    }
    auto collation = SelectFunctionCollation(std::array{operand}, span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    auto properties = PropagatedExplicitProperties(std::array{operand});
    PropagateExplicitProperties(properties, PropagatedExplicitProperties(values));
    const bool constant = std::ranges::all_of(
        values, [this](BoundExpressionId value) { return IsConstantExpression(value); });
    return AppendExpression(span,
                            BoundInExpression{
                                .operand = operand,
                                .values = std::move(values),
                                .affinity = Properties(operand).affinity,
                                .collation = *collation,
                                .rhs_is_constant = constant,
                                .negated = membership.negated,
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] std::optional<bool> TruthLiteral(BoundExpressionId id) const noexcept {
    while (true) {
      const BoundExpression& expression = impl_->expressions[id.value()];
      if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
          literal != nullptr && literal->boolean_keyword) {
        return literal->value.integer_value().value_or(0) != 0;
      }
      if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
          collate != nullptr) {
        id = collate->operand;
      } else if (const auto* alias =
                     std::get_if<BoundAliasReferenceExpression>(&expression.payload);
                 alias != nullptr) {
        id = alias->target;
      } else {
        return std::nullopt;
      }
    }
  }

  [[nodiscard]] bool IsDirectNullLiteral(BoundExpressionId id) const noexcept {
    const BoundExpression& expression = impl_->expressions[id.value()];
    const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
    return literal != nullptr && literal->value.type() == SqlValueType::kNull;
  }

  [[nodiscard]] bool IsParserFoldedNullTestOperand(ExpressionId id) const noexcept {
    while (true) {
      if (!syntax_normalization_.empty()) {
        const auto constant = syntax_normalization_[id.value].constant;
        if (constant == ParserConstant::FalseInteger || constant == ParserConstant::TrueInteger) {
          return true;
        }
      }
      const Expression& expression = tree_.expression(id);
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
          parenthesized != nullptr) {
        id = parenthesized->inner;
      } else if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
                 unary != nullptr &&
                 (unary->op == UnaryOperator::kPositive || unary->op == UnaryOperator::kNegative)) {
        id = unary->operand;
      } else {
        const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
        return literal != nullptr && IsValueLiteralKind(literal->kind) &&
               (literal->kind != LiteralKind::kString ||
                !SpanText(literal->token).starts_with('"'));
      }
    }
  }

  [[nodiscard]] BindExpected<BoundOrderingTerm> FinishAggregateOrderingTerm(
      const OrderingTerm& term, const BindScope& scope, BoundExpressionId expression) {
    const ExpressionProperties properties = Properties(expression);
    BindExpected<BoundCollationId> collation =
        properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                         : InternCollation("BINARY", term.span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    if (scope.requires_value) {
      BindExpected<void> required = RequireCollation(*collation, term.span);
      if (!required.has_value()) {
        return std::unexpected(std::move(required.error()));
      }
    }
    const SortOrder order =
        term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::kFirst  ? BoundNullPlacement::kFirst
        : term.null_order == NullOrder::kLast ? BoundNullPlacement::kLast
        : order == SortOrder::kDescending     ? BoundNullPlacement::kLast
                                              : BoundNullPlacement::kFirst;
    return BoundOrderingTerm{
        .expression = expression,
        .collation = *collation,
        .order = order,
        .null_placement = null_placement,
        .result_column = std::nullopt,
        .explicit_collation = OrderByHasExplicitCollation(term.expression),
    };
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishAggregateCall(
      ExpressionId syntax, const AggregateFunction& function, const FunctionCallExpression& call,
      SourceSpan span, BindScope scope, const BindingArenaCheckpoint& aggregate_checkpoint,
      std::size_t capture_prefix, std::vector<BoundExpressionId> arguments,
      std::vector<BoundOrderingTerm> order_by, std::optional<BoundExpressionId> filter) {
    if (call.distinct && scope.purpose == BindingPurpose::Executable && !binding_only_) {
      if (auto shape = ValidateDistinctAggregateArgumentCount(arguments.size(), span);
          !shape.has_value()) {
        return std::unexpected(std::move(shape.error()));
      }
    }
    std::vector<BoundSourceId> source_dependencies;
    std::vector<BoundQueryContextCapture> alias_dependencies;
    std::vector<BoundAggregateContextCapture> aggregate_dependencies;
    auto dependency = [&](const BoundQueryCapture& capture) {
      if (const auto* source = std::get_if<BoundSourceCapture>(&capture); source != nullptr) {
        if (!std::ranges::contains(source_dependencies, source->identity.source)) {
          source_dependencies.push_back(source->identity.source);
        }
      } else if (const auto* context = std::get_if<BoundQueryContextCapture>(&capture);
                 context != nullptr) {
        if (!std::ranges::contains(alias_dependencies, context->query,
                                   &BoundQueryContextCapture::query)) {
          alias_dependencies.push_back(*context);
        }
      } else {
        const auto aggregate = std::get<BoundAggregateContextCapture>(capture);
        if (!std::ranges::contains(aggregate_dependencies, aggregate.expression,
                                   &BoundAggregateContextCapture::expression)) {
          aggregate_dependencies.push_back(aggregate);
        }
      }
      return true;
    };
    const auto inspect = [&](BoundExpressionId id) {
      return VisitQueryDependencies(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                                    BoundSourceDependency::kBinding, dependency);
    };
    bool valid_ownership = std::ranges::all_of(arguments, inspect);
    for (const BoundOrderingTerm& term : order_by) {
      valid_ownership = valid_ownership && inspect(term.expression);
    }
    if (filter.has_value()) {
      valid_ownership = valid_ownership && inspect(*filter);
    }
    if (!valid_ownership) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "aggregate has invalid source dependencies"));
    }

    const NameScopeView definition_scope = CurrentNameScope(scope);
    NameScopeView owner_scope = definition_scope;
    bool source_anchored = !source_dependencies.empty();
    for (const BoundAggregateContextCapture& aggregate : aggregate_dependencies) {
      const auto* call_expression = std::get_if<BoundAggregateCallExpression>(
          &impl_->expressions[aggregate.expression.value()].payload);
      const BoundAggregateInvocation* invocation =
          call_expression == nullptr
              ? nullptr
              : AggregateInvocationForExpression(aggregate.expression, *call_expression);
      if (invocation == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "aggregate context has no invocation"));
      }
      source_anchored = source_anchored || invocation->source_anchored;
    }
    if (source_anchored) {
      const NameScopeView* selected = nullptr;
      for (const NameScopeView* candidate = &definition_scope; candidate != nullptr;
           candidate = candidate->outer) {
        const bool owns_source =
            std::ranges::any_of(source_dependencies, [&](BoundSourceId source) {
              return std::ranges::contains(candidate->sources, source, &SourceState::id);
            });
        const bool owns_aggregate = std::ranges::any_of(
            aggregate_dependencies, [&](const BoundAggregateContextCapture& aggregate) {
              const auto* call_expression = std::get_if<BoundAggregateCallExpression>(
                  &impl_->expressions[aggregate.expression.value()].payload);
              const BoundAggregateInvocation* invocation =
                  call_expression == nullptr
                      ? nullptr
                      : AggregateInvocationForExpression(aggregate.expression, *call_expression);
              return aggregate.query == candidate->query && invocation != nullptr &&
                     invocation->source_anchored;
            });
        if (owns_source || owns_aggregate) {
          selected = candidate;
          break;
        }
      }
      if (selected == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "aggregate owner scope is unavailable"));
      }
      owner_scope = *selected;
    }
    for (const BoundAggregateContextCapture& aggregate : aggregate_dependencies) {
      if (aggregate.query == owner_scope.query ||
          IsQueryAncestor(owner_scope.query, aggregate.query)) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, span,
                        "misuse of aggregate function " + std::string{function.name()} + "()"));
      }
      if (!IsQueryAncestor(aggregate.query, owner_scope.query)) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "aggregate context is not lexical"));
      }
    }
    if (scope.aggregates == AggregatePermission::kOuterOnly && owner_scope.query == active_query_) {
      return std::unexpected(
          BinderError(BindErrorCode::kAggregateMisuse, span,
                      "misuse of aggregate function " + std::string{function.name()} + "()"));
    }
    const auto rollback_binding =
        std::ranges::find(discarded_order_bindings_, true, &DiscardedOrderBinding::rolls_back);
    if (!replaying_discarded_aggregate_ && !discarded_order_bindings_.empty() &&
        rollback_binding == discarded_order_bindings_.end() &&
        !discarded_order_bindings_.front().rolls_back) {
      const BoundQueryId discarded_query = discarded_order_bindings_.front().query;
      bool retain = false;
      if (IsQueryAncestor(discarded_query, owner_scope.query)) {
        retain = false;
      } else if (IsQueryAncestor(owner_scope.query, discarded_query)) {
        if (owner_scope.aggregate_permission == AggregatePermission::kGrouping) {
          return std::unexpected(
              BinderError(BindErrorCode::kAggregateMisuse, span,
                          "aggregate functions are not allowed in the GROUP BY clause"));
        }
        retain = owner_scope.aggregate_permission == AggregatePermission::kAllowed &&
                 (owner_scope.aggregate_phase != AggregateOccurrencePhase::kOrderBy ||
                  owner_scope.aggregate_was_established);
      } else {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                           "discarded aggregate owner is not lexical"));
      }
      RestoreBindingArena(aggregate_checkpoint);
      if (!retain) {
        return AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {},
                                ExpressionFlagSource::Syntax);
      }
      BindScope replay_scope = scope;
      replay_scope.aggregates = AggregatePermission::kAllowed;
      replay_scope.requires_value = true;
      replay_scope.requires_scalar_width = true;
      const RestoreMode restore_replay{
          .mode = replaying_discarded_aggregate_,
          .previous = std::exchange(replaying_discarded_aggregate_, true),
      };
      const RestoreMode restore_type_info{
          .mode = record_values_type_info_,
          .previous = std::exchange(record_values_type_info_, false),
      };
      return BindExpressionTemplateCopy(syntax, definition_scope, replay_scope, span, false);
    }
    if (scope.aggregates == AggregatePermission::kDiscardedLocalOrder &&
        owner_scope.query != active_query_) {
      if (owner_scope.aggregate_permission == AggregatePermission::kGrouping) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, span,
                        "aggregate functions are not allowed in the GROUP BY clause"));
      }
      const bool retain = owner_scope.aggregate_permission == AggregatePermission::kAllowed &&
                          (owner_scope.aggregate_phase != AggregateOccurrencePhase::kOrderBy ||
                           owner_scope.aggregate_was_established);
      RestoreBindingArena(aggregate_checkpoint);
      if (!retain) {
        return AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {},
                                ExpressionFlagSource::Syntax);
      }
      BindScope replay_scope = scope;
      replay_scope.aggregates = AggregatePermission::kAllowed;
      replay_scope.requires_value = true;
      replay_scope.requires_scalar_width = true;
      const RestoreMode restore_type_info{
          .mode = record_values_type_info_,
          .previous = std::exchange(record_values_type_info_, false),
      };
      return BindExpressionTemplateCopy(syntax, definition_scope, replay_scope, span, false);
    }
    const bool deferred_outer = rollback_binding != discarded_order_bindings_.end() &&
                                owner_scope.query != rollback_binding->query &&
                                IsQueryAncestor(owner_scope.query, rollback_binding->query);
    bool retain_deferred = false;
    if (deferred_outer) {
      const bool vanished_alias =
          std::ranges::any_of(alias_dependencies, [&](const BoundQueryContextCapture& context) {
            return context.query != rollback_binding->query &&
                   IsQueryAncestor(rollback_binding->query, context.query);
          });
      if (vanished_alias) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                           "discarded outer aggregate aliases are not supported"));
      }
      if (!aggregate_dependencies.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                           "discarded nested outer aggregates are not supported"));
      }
      if (owner_scope.aggregate_permission == AggregatePermission::kGrouping) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, span,
                        "aggregate functions are not allowed in the GROUP BY clause"));
      }
      retain_deferred = owner_scope.aggregate_permission == AggregatePermission::kAllowed &&
                        (owner_scope.aggregate_phase != AggregateOccurrencePhase::kOrderBy ||
                         owner_scope.aggregate_was_established);
    }
    bool argument_reuses_single_order_key = false;
    if (arguments.size() == 1U && order_by.size() == 1U) {
      auto equivalent = NativeExpressionsEquivalent(arguments.front(), order_by.front().expression);
      if (!equivalent.has_value()) {
        return std::unexpected(std::move(equivalent.error()));
      }
      argument_reuses_single_order_key = *equivalent;
    }

    BindExpected<BoundAggregateFunctionId> bound_function = InternAggregateFunction(function, span);
    if (!bound_function.has_value()) {
      return std::unexpected(std::move(bound_function.error()));
    }
    const bool requires_argument_collation =
        (function.uses_collation() || call.distinct) && !arguments.empty();
    BindExpected<BoundCollationId> collation = requires_argument_collation
                                                   ? SelectFunctionCollation(arguments, span)
                                                   : InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    if (requires_argument_collation) {
      BindExpected<void> required = RequireCollation(*collation, span);
      if (!required.has_value()) {
        return std::unexpected(std::move(required.error()));
      }
    }
    if (scope.aggregates == AggregatePermission::kDiscardedLocalOrder &&
        owner_scope.query == active_query_) {
      RestoreBindingArena(aggregate_checkpoint);
      return AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {},
                              ExpressionFlagSource::Syntax);
    }
    if (pending_aggregates_.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "pending aggregate invocation ID overflow"));
    }
    ExpressionProperties properties = PropagatedExplicitProperties(arguments);
    properties.affinity = TypeAffinity::kNone;
    properties.contains_aggregate = owner_scope.query == active_query_;
    properties.references_aggregate = true;
    const BoundAggregateInvocationId pending_id{
        static_cast<std::uint32_t>(pending_aggregates_.size())};
    BindExpected<BoundExpressionId> expression =
        AppendExpression(span,
                         BoundAggregateCallExpression{
                             .invocation = pending_id,
                             .owner = owner_scope.query,
                         },
                         properties, ExpressionFlagSource::Syntax);
    if (!expression.has_value()) {
      return std::unexpected(std::move(expression.error()));
    }
    pending_aggregates_.push_back(PendingAggregateInvocation{
        .syntax = syntax,
        .expression = *expression,
        .invocation =
            BoundAggregateInvocation{
                .span = span,
                .function = *bound_function,
                .collation = *collation,
                .owner = owner_scope.query,
                .arguments = std::move(arguments),
                .distinct = call.distinct,
                .order_by = std::move(order_by),
                .filter = filter,
                .argument_reuses_single_order_key = argument_reuses_single_order_key,
                .source_anchored = source_anchored,
            },
        .owner_query = owner_scope.query,
        .owner_core = owner_scope.aggregate_core,
        .site_query = active_query_,
        .phase = owner_scope.aggregate_phase,
    });
    if (owner_scope.query != active_query_) {
      ActiveQuery().captures.resize(capture_prefix);
      if (!deferred_outer) {
        auto& captures = ActiveQuery().captures;
        if (auto merged = MergeAggregateContextCapture(captures,
                                                       BoundAggregateContextCapture{
                                                           .query = owner_scope.query,
                                                           .expression = *expression,
                                                       });
            !merged.has_value()) {
          return std::unexpected(std::move(merged.error()));
        }
      }
    }
    if (retain_deferred) {
      // Template name chains can bypass the checkpoint's semantic consumer.
      const NameScopeView* replay_definition = &definition_scope;
      while (replay_definition->query.value() > rollback_binding->query_prefix) {
        replay_definition = VisibleOuterNames(*replay_definition);
        if (replay_definition == nullptr) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                             "discarded aggregate has no surviving name scope"));
        }
      }
      BindScope replay_scope = scope;
      replay_scope.source_columns = replay_definition->scope.source_columns;
      replay_scope.result_aliases = replay_definition->scope.result_aliases;
      replay_scope.outer_names = replay_definition->scope.outer_names;
      replay_scope.aggregates = AggregatePermission::kAllowed;
      replay_scope.requires_value = true;
      replay_scope.requires_scalar_width = true;
      deferred_aggregate_replays_.push_back(DeferredAggregateReplay{
          .syntax = syntax,
          .definition_scope = *replay_definition,
          .scope = replay_scope,
          .owner_query = owner_scope.query,
          .owner_core = owner_scope.aggregate_core,
          .owner_phase = owner_scope.aggregate_phase,
          .owner_permission = owner_scope.aggregate_permission,
          .owner_was_established = owner_scope.aggregate_was_established,
          .consumer_query = rollback_binding->query,
      });
    }
    return *expression;
  }

  [[nodiscard]] BindExpected<void> RejectScalarModifiers(const FunctionCallExpression& call,
                                                         SourceSpan span, std::string_view name,
                                                         std::size_t argument_count) const {
    if (preparation_phase_ == ExpressionPreparationPhase::IncomingValues) {
      return {};
    }
    if (call.filter.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::kAggregateMisuse, span,
                      "FILTER may not be used with non-aggregate " + std::string{name} + "()"));
    }
    if (!call.order_by.empty() && argument_count != 0U) {
      return std::unexpected(
          BinderError(BindErrorCode::kAggregateMisuse, span,
                      "ORDER BY may not be used with non-aggregate " + std::string{name} + "()"));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ValidateFunctionArgumentCount(std::size_t count, SourceSpan span,
                                                                 std::string_view name) const {
    if (count > options_.maximum_function_arguments) {
      return std::unexpected(BinderError(BindErrorCode::kFunctionArgumentLimitExceeded, span,
                                         "too many arguments on function " + std::string{name}));
    }
    return {};
  }

  [[nodiscard]] BindExpected<DecodedNamePart> FunctionNamePart(const QualifiedName& name) const {
    auto parts = NameParts(name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->size() != 1U) {
      return std::unexpected(NoSuchFunctionError(name.span, SpanText(name.span)));
    }
    return std::move(parts->parts.front());
  }

  [[nodiscard]] const ScalarFunction* FindRegisteredScalar(const std::string_view& name,
                                                           std::size_t argument_count) const {
    const auto resolved = environment_.functions().Resolve(name, argument_count);
    return resolved.has_value() ? *resolved : nullptr;
  }

  [[nodiscard]] const AggregateFunction* FindRegisteredAggregate(const std::string_view& name,
                                                                 std::size_t argument_count) const {
    const auto resolved = environment_.functions().ResolveAggregate(name, argument_count);
    return resolved.has_value() ? *resolved : nullptr;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishScalarCallBinding(
      const ScalarFunction& function, const FunctionCallExpression& call, const SourceSpan& span,
      std::vector<BoundExpressionId>&& arguments) {
    auto modifiers = RejectScalarModifiers(call, span, function.name(), arguments.size());
    if (!modifiers.has_value()) {
      return std::unexpected(std::move(modifiers.error()));
    }
    const ExpressionProperties properties = PropagatedExplicitProperties(arguments);
    auto bound_function = InternFunction(function, span);
    if (!bound_function.has_value()) {
      return std::unexpected(std::move(bound_function.error()));
    }
    auto collation = function.uses_collation() ? SelectFunctionCollation(arguments, span)
                                               : InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    return AppendExpression(span,
                            BoundScalarCallExpression{
                                .function = *bound_function,
                                .collation = *collation,
                                .arguments = std::move(arguments),
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishLazySpecialBinding(
      const FunctionCallExpression& call, const SourceSpan& span, const std::string_view& name,
      SpecialScalarKind special, std::vector<BoundExpressionId>&& arguments) {
    auto modifiers = RejectScalarModifiers(call, span, name, call.arguments.size());
    if (!modifiers.has_value()) {
      return std::unexpected(std::move(modifiers.error()));
    }
    const ExpressionProperties properties = PropagatedExplicitProperties(arguments);
    if (special == SpecialScalarKind::Coalesce) {
      return AppendExpression(span, BoundCoalesceExpression{.arguments = std::move(arguments)},
                              properties, ExpressionFlagSource::Syntax);
    }
    return AppendExpression(span, BoundConditionalExpression{.arguments = std::move(arguments)},
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] bool LikelihoodArgumentCountAccepted(const FunctionCallExpression& call,
                                                     const std::string_view& name,
                                                     bool has_wildcard) const {
    const bool incoming = preparation_phase_ == ExpressionPreparationPhase::IncomingValues;
    const bool explicit_probability = NamesEqual(name, "likelihood");
    const std::size_t argument_count =
        (incoming || !explicit_probability) && has_wildcard ? 0U : call.arguments.size();
    return SpecialScalarAcceptsArgumentCount(SpecialScalarKind::Likelihood, name, argument_count);
  }

  [[nodiscard]] BindExpected<std::optional<double>> LikelihoodProbability(
      const FunctionCallExpression& call, const std::string_view& name) const {
    if (preparation_phase_ == ExpressionPreparationPhase::IncomingValues) {
      return std::optional<double>{};
    }
    if (!NamesEqual(name, "likelihood")) {
      return std::optional<double>{NamesEqual(name, "likely") ? 0.9375 : 0.0625};
    }
    auto probability = LikelihoodProbability(call.arguments[1]);
    if (!probability.has_value()) {
      return std::unexpected(std::move(probability.error()));
    }
    return std::optional<double>{*probability};
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishLikelihoodBinding(
      ExpressionId syntax, const FunctionCallExpression& call, const SourceSpan& span,
      const std::string_view& name, BoundExpressionId operand,
      const std::optional<double>& probability) {
    if (probability.has_value()) {
      auto modifiers = RejectScalarModifiers(call, span, name, call.arguments.size());
      if (!modifiers.has_value()) {
        return std::unexpected(std::move(modifiers.error()));
      }
    }
    auto properties = PropagatedExplicitProperties(std::array{operand});
    if (!probability.has_value()) {
      const auto& explicit_collation = syntax_normalization_[syntax.value].explicit_collation;
      if (explicit_collation.has_value()) {
        auto collation = InternSyntaxCollation(*explicit_collation);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        properties.collation = *collation;
        properties.explicit_collation = true;
      }
    }
    return AppendExpression(span,
                            BoundLikelihoodExpression{
                                .operand = operand,
                                .probability = probability,
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<double> LikelihoodProbability(ExpressionId id) const {
    const Expression& expression = ParenthesesTransparentExpression(id);
    const auto* probability = std::get_if<LiteralExpression>(&expression.payload);
    if (probability == nullptr || probability->kind != LiteralKind::kReal) {
      return InvalidLikelihoodProbability(tree_.expression(id).span);
    }
    auto validated = ValidateLiteralToken(*probability);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    const double parsed =
        internal::ParseSqliteReal(StripNumericUnderscores(SpanText(probability->token)));
    if (parsed < 0.0 || parsed > 1.0) {
      return InvalidLikelihoodProbability(expression.span);
    }
    return parsed;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> NoSuchFunction(SourceSpan span,
                                                               const std::string_view& name) const {
    return std::unexpected(NoSuchFunctionError(span, name));
  }

  [[nodiscard]] BindError NoSuchFunctionError(SourceSpan span, const std::string_view& name) const {
    return BinderError(BindErrorCode::kNoSuchFunction, span,
                       "no such function: " + std::string{name});
  }

  [[nodiscard]] bool FunctionNameExists(const std::string_view& name) const noexcept {
    return std::ranges::any_of(
        environment_.functions().functions(),
        [name](const ScalarFunction& function) { return NamesEqual(function.name(), name); });
  }

  [[nodiscard]] bool AggregateFunctionNameExists(const std::string_view& name) const noexcept {
    return std::ranges::any_of(
        environment_.functions().aggregate_functions(),
        [name](const AggregateFunction& function) { return NamesEqual(function.name(), name); });
  }

  [[nodiscard]] const Expression& ParenthesesTransparentExpression(ExpressionId id) const noexcept {
    return UnparenthesizedExpression(tree_, id);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> UnsupportedAggregate(SourceSpan span) const {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "aggregate functions are not supported"));
  }

  [[nodiscard]] BindExpected<double> InvalidLikelihoodProbability(SourceSpan span) const {
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidLiteral, span,
                    "second argument to likelihood() must be a constant between 0.0 and 1.0"));
  }

  [[nodiscard]] BindExpected<BoundExpressionId> WrongArity(SourceSpan span,
                                                           std::string_view name) const {
    return std::unexpected(
        BinderError(BindErrorCode::kWrongFunctionArity, span,
                    "wrong number of arguments to function " + std::string{name} + "()"));
  }

  [[nodiscard]] BindExpected<BoundCollationId> InternSyntaxCollation(SourceSpan span) {
    auto name = Dequote(span);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    return InternCollation(*name, span);
  }

  [[nodiscard]] static std::optional<ExpressionId> CaseChildSyntax(const CaseExpression& case_expr,
                                                                   std::size_t index) noexcept {
    std::size_t slot = index;
    if (case_expr.base.has_value()) {
      if (slot == 0U) {
        return case_expr.base;
      }
      --slot;
    }
    const std::size_t branch_index = slot / 2U;
    if (branch_index < case_expr.branches.size()) {
      return (slot % 2U == 0U) ? std::optional{case_expr.branches[branch_index].when}
                               : std::optional{case_expr.branches[branch_index].then};
    }
    return slot == case_expr.branches.size() * 2U ? case_expr.else_expression : std::nullopt;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishCaseBinding(
      const CaseExpression& case_expr, SourceSpan span,
      std::vector<BoundExpressionId> bound_children) {
    const ExpressionProperties properties = PropagatedExplicitProperties(bound_children);
    if (!case_expr.base.has_value()) {
      return AppendExpression(span,
                              BoundConditionalExpression{.arguments = std::move(bound_children)},
                              properties, ExpressionFlagSource::Syntax);
    }
    const BoundExpressionId base = bound_children.front();
    std::vector<BoundCaseBranch> branches;
    branches.reserve(case_expr.branches.size());
    for (std::size_t index = 0; index < case_expr.branches.size(); ++index) {
      const BoundExpressionId when = bound_children[1U + index * 2U];
      const BoundExpressionId then = bound_children[1U + index * 2U + 1U];
      auto collation = SelectComparisonCollation(std::array{base, when}, span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      branches.push_back(BoundCaseBranch{
          .when = when,
          .then = then,
          .affinity =
              SelectComparisonAffinity(Properties(base).affinity, Properties(when).affinity),
          .collation = *collation,
      });
    }
    std::optional<BoundExpressionId> else_expr;
    if (case_expr.else_expression.has_value()) {
      else_expr = bound_children.back();
    }
    return AppendExpression(span,
                            BoundCaseExpression{
                                .base = base,
                                .branches = std::move(branches),
                                .else_expression = else_expr,
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishNullTestBinding(
      const NullTestExpression& null_test, SourceSpan span, BoundExpressionId operand) {
    auto null_literal =
        AppendExpression(null_test.operator_span, BoundLiteralExpression{.value = SqlValue{}},
                         ExpressionProperties{}, ExpressionFlagSource::ExplicitProperties);
    if (!null_literal.has_value()) {
      return std::unexpected(std::move(null_literal.error()));
    }
    BindExpected<BoundCollationId> collation = InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    ExpressionProperties properties =
        PropagatedExplicitProperties(std::array{operand, *null_literal});
    if (IsParserFoldedNullTestOperand(null_test.operand)) {
      properties.truth_hint =
          null_test.negated ? BoundTruthHint::kAlwaysTrue : BoundTruthHint::kAlwaysFalse;
    }
    return AppendExpression(
        span,
        BoundComparisonExpression{
            .comparison = null_test.negated ? SqlComparison::kIsNot : SqlComparison::kIs,
            .affinity = TypeAffinity::kNone,
            .collation = *collation,
            .left = operand,
            .right = *null_literal,
        },
        properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishBetweenBinding(
      const BetweenExpression& between, SourceSpan span, BoundExpressionId operand,
      BoundExpressionId low, BoundExpressionId high) {
    auto low_collation = SelectComparisonCollation(std::array{operand, low}, span);
    if (!low_collation.has_value()) {
      return std::unexpected(std::move(low_collation.error()));
    }
    auto high_collation = SelectComparisonCollation(std::array{operand, high}, span);
    if (!high_collation.has_value()) {
      return std::unexpected(std::move(high_collation.error()));
    }
    const ExpressionProperties properties =
        PropagatedExplicitProperties(std::array{operand, low, high});
    return AppendExpression(span,
                            BoundBetweenExpression{
                                .operand = operand,
                                .low = low,
                                .high = high,
                                .low_affinity = SelectComparisonAffinity(
                                    Properties(operand).affinity, Properties(low).affinity),
                                .low_collation = *low_collation,
                                .high_affinity = SelectComparisonAffinity(
                                    Properties(operand).affinity, Properties(high).affinity),
                                .high_collation = *high_collation,
                                .negated = between.negated,
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishCastBinding(const CastExpression& cast,
                                                                  SourceSpan span,
                                                                  BoundExpressionId operand) {
    const TypeAffinity affinity = DetermineTypeAffinity(SpanText(cast.type_name));
    CastTarget target = CastTarget::kNumeric;
    switch (affinity) {
      case TypeAffinity::kInteger:
        target = CastTarget::kInteger;
        break;
      case TypeAffinity::kReal:
        target = CastTarget::kReal;
        break;
      case TypeAffinity::kText:
        target = CastTarget::kText;
        break;
      case TypeAffinity::kBlob:
      case TypeAffinity::kNone:
        target = CastTarget::kBlob;
        break;
      case TypeAffinity::kNumeric:
        target = CastTarget::kNumeric;
        break;
    }
    const ExpressionProperties operand_properties = Properties(operand);
    ExpressionProperties properties{};
    properties.affinity = affinity;
    properties.collation = operand_properties.collation;
    properties.explicit_collation = operand_properties.explicit_collation;
    properties.contains_aggregate = operand_properties.contains_aggregate;
    properties.references_aggregate = operand_properties.references_aggregate;
    return AppendExpression(span,
                            BoundCastExpression{
                                .operand = operand,
                                .target = target,
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> FinishCollationBinding(
      const CollateExpression& collate, SourceSpan span, BoundExpressionId operand) {
    BindExpected<BoundCollationId> id = InternSyntaxCollation(collate.collation);
    if (!id.has_value()) {
      return std::unexpected(std::move(id.error()));
    }
    ExpressionProperties properties = Properties(operand);
    properties.collation = *id;
    properties.explicit_collation = true;
    properties.truth_hint = BoundTruthHint::kNone;
    return AppendExpression(span,
                            BoundCollateExpression{
                                .operand = operand,
                                .collation = *id,
                            },
                            properties, ExpressionFlagSource::Syntax);
  }

  template <typename Payload>
  [[nodiscard]] BindExpected<BoundExpressionId> AppendExpression(SourceSpan span, Payload payload,
                                                                 ExpressionProperties properties,
                                                                 ExpressionFlagSource flag_source) {
    if (impl_->expressions.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound expression ID overflow"));
    }
    const ConstructionProperties construction =
        flag_source == ExpressionFlagSource::ExplicitProperties
            ? ConstructionProperties{.has_subquery_flag = properties.has_subquery_flag,
                                     .has_function_flag = properties.has_function_flag,
                                     .on_origin = properties.on_origin}
            : ActiveConstruction();
    const BoundExpressionProperties published_properties{
        .affinity = properties.affinity,
        .has_subquery_flag = construction.has_subquery_flag,
        .has_function_flag = construction.has_function_flag,
        .on_origin = construction.on_origin,
        .collation = properties.collation,
        .has_explicit_collation = properties.explicit_collation,
        .truth_hint = properties.truth_hint,
        .contains_aggregate = properties.contains_aggregate,
        .references_aggregate = properties.references_aggregate,
    };
    const BoundExpressionId id{static_cast<std::uint32_t>(impl_->expressions.size())};
    impl_->expressions.push_back(BoundExpression{
        .span = span,
        .properties = published_properties,
        .payload = std::move(payload),
    });
    impl_->expression_origins.emplace_back();
    return id;
  }

  [[nodiscard]] ExpressionProperties Properties(BoundExpressionId id) const noexcept {
    const BoundExpressionProperties& properties = impl_->expressions[id.value()].properties;
    return ExpressionProperties{
        .affinity = properties.affinity,
        .has_subquery_flag = properties.has_subquery_flag,
        .has_function_flag = properties.has_function_flag,
        .on_origin = properties.on_origin,
        .collation = properties.collation,
        .explicit_collation = properties.has_explicit_collation,
        .truth_hint = properties.truth_hint,
        .contains_aggregate = properties.contains_aggregate,
        .references_aggregate = properties.references_aggregate,
    };
  }

  [[nodiscard]] ExpressionProperties PropagatedExplicitProperties(
      std::span<const BoundExpressionId> expressions) const noexcept {
    ExpressionProperties result;
    for (const BoundExpressionId expression : expressions) {
      PropagateExplicitProperties(result, Properties(expression));
    }
    return result;
  }

  static void PropagateExplicitProperties(ExpressionProperties& result,
                                          const ExpressionProperties& properties) noexcept {
    result.contains_aggregate = result.contains_aggregate || properties.contains_aggregate;
    result.references_aggregate = result.references_aggregate || properties.references_aggregate;
    if (!result.explicit_collation && properties.explicit_collation) {
      result.collation = properties.collation;
      result.explicit_collation = true;
    }
  }

  template <std::size_t Size>
  [[nodiscard]] ExpressionProperties PropagatedExplicitProperties(
      const std::array<BoundExpressionId, Size>& expressions) const noexcept {
    return PropagatedExplicitProperties(
        std::span<const BoundExpressionId>{expressions.data(), expressions.size()});
  }

  [[nodiscard]] BindExpected<std::optional<BoundCollationId>> InternOptionalCollation(
      std::string_view name, SourceSpan span) {
    if (name.empty()) {
      return std::optional<BoundCollationId>{};
    }
    BindExpected<BoundCollationId> id = InternCollation(name, span);
    if (!id.has_value()) {
      return std::unexpected(std::move(id.error()));
    }
    return std::optional<BoundCollationId>{*id};
  }

  [[nodiscard]] BindExpected<BoundCollationId> InternCollation(std::string_view name,
                                                               SourceSpan span) {
    RetainRegisteredCollations();
    for (std::size_t index = 0; index < impl_->collations.size(); ++index) {
      if (NamesEqual(impl_->collations[index].name, name)) {
        return BoundCollationId{static_cast<std::uint32_t>(index)};
      }
    }
    if (impl_->collations.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound collation ID overflow"));
    }
    const BoundCollationId id{static_cast<std::uint32_t>(impl_->collations.size())};
    impl_->collations.push_back(BoundCollation{.name = std::string{name}});
    return id;
  }

  [[nodiscard]] BindExpected<BoundFunctionId> InternFunction(const ScalarFunction& function,
                                                             SourceSpan span) {
    for (std::size_t index = 0; index < impl_->functions.size(); ++index) {
      const BoundScalarFunction& existing = impl_->functions[index];
      if (NamesEqual(existing.name, function.name()) &&
          existing.deterministic == function.is_deterministic() &&
          existing.uses_collation == function.uses_collation() &&
          existing.column_argument_use == function.column_argument_use()) {
        return BoundFunctionId{static_cast<std::uint32_t>(index)};
      }
    }
    if (impl_->functions.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound function ID overflow"));
    }
    const BoundFunctionId id{static_cast<std::uint32_t>(impl_->functions.size())};
    impl_->functions.push_back(BoundScalarFunction{
        .name = std::string{function.name()},
        .deterministic = function.is_deterministic(),
        .uses_collation = function.uses_collation(),
        .column_argument_use = function.column_argument_use(),
    });
    return id;
  }

  [[nodiscard]] BindExpected<BoundAggregateFunctionId> InternAggregateFunction(
      const AggregateFunction& function, SourceSpan span) {
    const BoundAggregateExtremumKind extremum = ToBoundExtremum(function.extremum_kind());
    for (std::size_t index = 0; index < impl_->aggregate_functions.size(); ++index) {
      const BoundAggregateFunction& existing = impl_->aggregate_functions[index];
      if (NamesEqual(existing.name, function.name()) &&
          existing.deterministic == function.is_deterministic() &&
          existing.uses_collation == function.uses_collation() && existing.extremum == extremum) {
        return BoundAggregateFunctionId{static_cast<std::uint32_t>(index)};
      }
    }
    if (impl_->aggregate_functions.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "bound aggregate function ID overflow"));
    }
    const BoundAggregateFunctionId id{
        static_cast<std::uint32_t>(impl_->aggregate_functions.size())};
    impl_->aggregate_functions.push_back(BoundAggregateFunction{
        .name = std::string{function.name()},
        .deterministic = function.is_deterministic(),
        .uses_collation = function.uses_collation(),
        .extremum = extremum,
    });
    return id;
  }

  [[nodiscard]] const Collation* FindRegisteredCollation(std::string_view name) const noexcept {
    for (const Collation* collation : environment_.collations()) {
      if (collation != nullptr && NamesEqual(collation->name(), name)) {
        return collation;
      }
    }
    return nullptr;
  }

  [[nodiscard]] BindExpected<void> RequireRegisteredCollation(BoundCollationId id,
                                                              SourceSpan span) const {
    if (id.value() >= impl_->collations.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "required collation identity is invalid"));
    }
    const std::string& name = impl_->collations[id.value()].name;
    if (FindRegisteredCollation(name) == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, span,
                                         "no such collation sequence: " + name));
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> RequireCollation(BoundCollationId id, SourceSpan span) const {
    if (binding_only_ || !active_value_required_) {
      return {};
    }
    auto required = RequireRegisteredCollation(id, span);
    if (!required.has_value() && required.error().code == BindErrorCode::kNoSuchCollation) {
      required.error().value_requirement = true;
    }
    return required;
  }

  [[nodiscard]] BindExpected<BoundCollationId> SelectComparisonCollation(
      const std::array<BoundExpressionId, 2>& operands, SourceSpan span) {
    const std::array<ExpressionProperties, 2> properties{
        Properties(operands[0]),
        Properties(operands[1]),
    };
    std::optional<BoundCollationId> selected;
    for (const ExpressionProperties& candidate : properties) {
      if (candidate.explicit_collation) {
        selected = candidate.collation;
        break;
      }
    }
    if (!selected.has_value()) {
      for (const ExpressionProperties& candidate : properties) {
        if (candidate.collation.has_value()) {
          selected = candidate.collation;
          break;
        }
      }
    }
    if (!selected.has_value()) {
      BindExpected<BoundCollationId> binary = InternCollation("BINARY", span);
      if (!binary.has_value()) {
        return std::unexpected(std::move(binary.error()));
      }
      selected = *binary;
    }
    BindExpected<void> required = RequireCollation(*selected, span);
    if (!required.has_value()) {
      return std::unexpected(std::move(required.error()));
    }
    return *selected;
  }

  [[nodiscard]] BindExpected<BoundCollationId> SelectFunctionCollation(
      std::span<const BoundExpressionId> arguments, SourceSpan span) {
    for (const BoundExpressionId argument : arguments) {
      const ExpressionProperties properties = Properties(argument);
      if (properties.collation.has_value()) {
        BindExpected<void> required = RequireCollation(*properties.collation, span);
        if (!required.has_value()) {
          return std::unexpected(std::move(required.error()));
        }
        return *properties.collation;
      }
    }
    return InternCollation("BINARY", span);
  }

  std::unique_ptr<BoundSelect::Impl> impl_;
  const SyntaxTree& tree_;
  CatalogSnapshotPtr catalog_;
  mutable bool schema_check_requested_ = false;
  BindEnvironment environment_;
  BindOptions options_;
  BoundQueryId active_query_{0};
  std::optional<BoundQueryId> expression_owner_;
  std::size_t resolution_height_ = 0;
  bool active_value_required_ = true;
  bool binding_only_ = false;
  bool active_syntax_query_flag_ = false;
  bool active_syntax_function_flag_ = false;
  std::optional<BoundOnOrigin> active_on_origin_{};
  bool binding_validated_template_ = false;
  ExpressionPreparationPhase preparation_phase_ = ExpressionPreparationPhase::Ordinary;
  std::size_t active_core_ = 0;
  const NameScopeView* outer_scope_ = nullptr;
  const NameScopeView* definition_name_scope_ = nullptr;
  ComparisonNameState* comparison_names_ = nullptr;
  OrdinaryNameState* ordinary_names_ = nullptr;
  std::size_t query_binding_base_ = 0;
  std::vector<std::optional<BoundQueryId>> query_bindings_;
  PreparedQuerySources root_source_preparation_;
  std::vector<PreparedQuerySources> query_source_preparations_;
  std::vector<ActiveCteScope> cte_scopes_;
  std::optional<std::size_t> active_cte_scope_;
  std::vector<SelectQueryId> expanding_ctes_;
  std::vector<PreparedQueryCteState> prep_cte_stack_;
  std::vector<RecursiveWorkingTableState> recursive_tables_;
  std::optional<std::size_t> active_recursive_table_;
  SourceBindingScope source_scope_;
  std::uint32_t next_source_id_ = 0;
  AggregateOccurrencePhase active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
  bool active_core_is_aggregate_ = false;
  std::vector<BoundGroupingTerm> active_group_by_;
  std::optional<BoundExpressionId> active_having_;
  std::vector<PendingAggregateInvocation> pending_aggregates_;
  std::vector<DeferredAggregateReplay> deferred_aggregate_replays_;
  std::vector<DiscardedOrderBinding> discarded_order_bindings_;
  bool replaying_discarded_aggregate_ = false;
  std::vector<CoreBindingMetadata> core_metadata_;
  std::vector<std::optional<BoundParameterId>> parameter_bindings_;
  std::vector<SyntaxNormalization> syntax_normalization_;
  std::vector<NativeValuesConstruction> values_constructions_;
  std::uint32_t next_values_producer_id_ = 0;
  std::vector<ValuesTypeInfoWork> values_type_info_work_;
  ValuesTypeInfoScope values_type_info_scope_;
  bool record_values_type_info_ = true;
  bool validating_expression_values_ = false;
};

}  // namespace binder_detail

std::optional<BoundSourceLeafIdentity> BoundSourceLeafIdentityOf(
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

std::optional<std::int32_t> BoundExpressionIntegerLiteralValue(
    std::span<const BoundExpression> expressions, BoundExpressionId id) noexcept {
  bool negative = false;
  while (id.value() < expressions.size()) {
    const BoundExpression& expression = expressions[id.value()];
    if (const auto* literal = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
        literal != nullptr) {
      if (literal->kind != LiteralKind::kInteger) {
        return std::nullopt;
      }
      const auto magnitude = NonnegativeIntegerLiteralValue(literal->token.bytes());
      if (!magnitude.has_value()) {
        return std::nullopt;
      }
      return negative ? -*magnitude : *magnitude;
    }
    if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
        literal != nullptr) {
      const std::optional<std::int64_t> value = literal->value.integer_value();
      if (literal->boolean_keyword || !value.has_value() || *value < 0 ||
          *value > std::numeric_limits<std::int32_t>::max()) {
        return std::nullopt;
      }
      const auto magnitude = static_cast<std::int32_t>(*value);
      return negative ? -magnitude : magnitude;
    }
    const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
    if (unary == nullptr ||
        (unary->operation != BoundUnaryOperation::kPositive &&
         unary->operation != BoundUnaryOperation::kNegative) ||
        unary->operand >= id) {
      return std::nullopt;
    }
    negative = negative != (unary->operation == BoundUnaryOperation::kNegative);
    id = unary->operand;
  }
  return std::nullopt;
}

bool BoundExpressionIsIntegerOne(std::span<const BoundExpression> expressions,
                                 BoundExpressionId id) noexcept {
  const auto value = BoundExpressionIntegerLiteralValue(expressions, id);
  return value.has_value() && *value == 1;
}

bool BoundExpressionContainsQuery(std::span<const BoundExpression> expressions,
                                  BoundExpressionId id,
                                  std::span<const BoundAggregateInvocation> invocations) {
  assert(id.value() < expressions.size());
  const auto child_at = [&](BoundExpressionId parent,
                            std::size_t index) -> std::optional<BoundExpressionId> {
    const auto& expression = expressions[parent.value()];
    const auto* aggregate = std::get_if<BoundAggregateCallExpression>(&expression.payload);
    if (aggregate == nullptr) {
      return binder_detail::OrdinaryExpressionChild(expression, index);
    }
    assert(aggregate->invocation.value() < invocations.size());
    const auto& invocation = invocations[aggregate->invocation.value()];
    if (index < invocation.arguments.size()) {
      return invocation.arguments[index];
    }
    index -= invocation.arguments.size();
    if (invocation.filter.has_value()) {
      if (index == 0U) {
        return invocation.filter;
      }
      --index;
    }
    return index < invocation.order_by.size() ? std::optional{invocation.order_by[index].expression}
                                              : std::nullopt;
  };
  struct Frame {
    BoundExpressionId expression;
    std::size_t next_child = 0;
  };
  compiler_detail::ContinuationStack<Frame> pending;
  Frame current{.expression = id};
  while (true) {
    const auto& payload = expressions[current.expression.value()].payload;
    if (std::holds_alternative<BoundSubqueryExpression>(payload)) {
      return true;
    }
    if (const auto* membership = std::get_if<BoundInExpression>(&payload);
        membership != nullptr && membership->query.has_value()) {
      return true;
    }
    const auto child = child_at(current.expression, current.next_child);
    if (child.has_value()) {
      ++current.next_child;
      assert(child->value() < expressions.size());
      const auto& child_payload = expressions[child->value()].payload;
      if (std::holds_alternative<BoundSubqueryExpression>(child_payload)) {
        return true;
      }
      if (const auto* child_in = std::get_if<BoundInExpression>(&child_payload);
          child_in != nullptr && child_in->query.has_value()) {
        return true;
      }
      if (child_at(*child, 0).has_value()) {
        if (child_at(current.expression, current.next_child).has_value()) {
          pending.Push(Frame{current});
        }
        current = Frame{.expression = *child};
      }
    } else if (pending.empty()) {
      return false;
    } else {
      current = pending.Pop();
    }
  }
}

bool BoundQueryHasSingleRowDemand(const BoundQuery& query,
                                  std::span<const BoundExpression> expressions) noexcept {
  return query.limit.has_value() && !query.limit->offset.has_value() &&
         BoundExpressionIsIntegerOne(expressions, query.limit->limit);
}

bool BoundQueryCanOmitSetComparisons(const BoundQuery& query,
                                     std::span<const BoundExpression> expressions) noexcept {
  return query.destination != BoundQueryDestination::kClient && query.order_by.empty() &&
         BoundQueryHasSingleRowDemand(query, expressions) &&
         std::ranges::all_of(query.compound_operators, [](CompoundOperator operation) {
           return operation == CompoundOperator::kUnion || operation == CompoundOperator::kUnionAll;
         });
}

bool BoundQueryRequiresResultValues(const BoundQuery& query,
                                    std::span<const BoundExpression> expressions) noexcept {
  const bool compares_rows = std::ranges::any_of(
      query.compound_operators,
      [](CompoundOperator operation) { return operation != CompoundOperator::kUnionAll; });
  return query.destination != BoundQueryDestination::kExists ||
         (compares_rows && !BoundQueryCanOmitSetComparisons(query, expressions));
}

bool BoundValuesGenerateOnlyFirstRow(const BoundQuery& query,
                                     BoundValuesEvaluationSchedule schedule,
                                     std::span<const BoundValuesChunk> chunks) noexcept {
  return (query.destination == BoundQueryDestination::kScalar ||
          query.destination == BoundQueryDestination::kExists) &&
         query.core_count == 1U && schedule == BoundValuesEvaluationSchedule::kConsumerFiltered &&
         std::ranges::all_of(chunks, [](const BoundValuesChunk& chunk) {
           return chunk.schedule == BoundValuesEvaluationSchedule::kConsumerFiltered;
         });
}

std::span<const BoundResultColumn> BoundCoreResultColumns(const BoundQueryCore& core) noexcept {
  if (const auto* select = std::get_if<BoundSelectCore>(&core)) {
    return select->result_columns;
  }
  if (const auto* values = std::get_if<BoundValuesCore>(&core)) {
    return values->result_columns;
  }
  std::terminate();
}

std::optional<BoundCollationId> BoundCompoundResultCollation(
    std::span<const BoundQueryCore> cores, std::span<const BoundExpression> expressions,
    std::size_t column) noexcept {
  for (const BoundQueryCore& core : cores) {
    const auto results = BoundCoreResultColumns(core);
    assert(column < results.size());
    const BoundExpressionId expression = results[column].expression;
    assert(expression.value() < expressions.size());
    if (const auto collation = expressions[expression.value()].properties.collation;
        collation.has_value()) {
      return collation;
    }
  }
  return std::nullopt;
}

bool BoundQueryHasCompoundOrderWrapper(const BoundQuery& query) noexcept {
  return std::ranges::any_of(
             query.compound_operators,
             [](CompoundOperator operation) { return operation != CompoundOperator::kUnionAll; }) &&
         std::ranges::any_of(query.order_by,
                             [](const BoundOrderingTerm& term) { return term.explicit_collation; });
}

bool BoundCompoundRequiresMerge(CompoundOperator operation, bool ordered, bool limit_one) noexcept {
  return ordered || (operation != CompoundOperator::kUnionAll &&
                     (operation != CompoundOperator::kUnion || !limit_one));
}

std::optional<std::size_t> BoundCompoundSplit(std::span<const CompoundOperator> operations,
                                              bool merge) noexcept {
  if (operations.empty()) {
    return std::nullopt;
  }
  const CompoundOperator operation = operations.back();
  constexpr std::size_t kMinimumBalancedInputs = 4;
  std::size_t inputs = 1;
  if (merge &&
      (operation == CompoundOperator::kUnionAll || operation == CompoundOperator::kUnion)) {
    for (std::size_t index = operations.size(); index != 0U && operations[index - 1U] == operation;
         --index) {
      ++inputs;
    }
  }
  return inputs < kMinimumBalancedInputs ? operations.size()
                                         : operations.size() + 1U - (inputs + 1U) / 2U;
}

BoundExpressionKind BoundExpressionKindOf(const BoundExpression& expression) noexcept {
  return static_cast<BoundExpressionKind>(expression.payload.index());
}

std::string_view BoundExpressionKindName(BoundExpressionKind kind) noexcept {
  switch (kind) {
    case BoundExpressionKind::kLiteral:
      return "literal";
    case BoundExpressionKind::LiteralToken:
      return "literal_token";
    case BoundExpressionKind::kColumn:
      return "column";
    case BoundExpressionKind::kRowId:
      return "rowid";
    case BoundExpressionKind::kParameter:
      return "parameter";
    case BoundExpressionKind::kUnary:
      return "unary";
    case BoundExpressionKind::kBinary:
      return "binary";
    case BoundExpressionKind::kComparison:
      return "comparison";
    case BoundExpressionKind::kTruthTest:
      return "truth_test";
    case BoundExpressionKind::kAliasReference:
      return "alias_reference";
    case BoundExpressionKind::kScalarCall:
      return "scalar_call";
    case BoundExpressionKind::kAggregateCall:
      return "aggregate_call";
    case BoundExpressionKind::kSubquery:
      return "subquery";
    case BoundExpressionKind::In:
      return "in";
    case BoundExpressionKind::kCoalesce:
      return "coalesce";
    case BoundExpressionKind::kConditional:
      return "conditional";
    case BoundExpressionKind::kLikelihood:
      return "likelihood";
    case BoundExpressionKind::kCollate:
      return "collate";
    case BoundExpressionKind::Cast:
      return "cast";
    case BoundExpressionKind::Between:
      return "between";
    case BoundExpressionKind::Case:
      return "case";
  }
  return "unknown";
}

std::string_view BindErrorCodeName(BindErrorCode code) noexcept {
  switch (code) {
    case BindErrorCode::kInvalidInput:
      return "invalid_input";
    case BindErrorCode::kUnsupportedFeature:
      return "unsupported_feature";
    case BindErrorCode::kNoSuchTable:
      return "no_such_table";
    case BindErrorCode::kNoSuchColumn:
      return "no_such_column";
    case BindErrorCode::kAmbiguousColumn:
      return "ambiguous_column";
    case BindErrorCode::kNoTablesSpecified:
      return "no_tables_specified";
    case BindErrorCode::kNoSuchFunction:
      return "no_such_function";
    case BindErrorCode::kWrongFunctionArity:
      return "wrong_function_arity";
    case BindErrorCode::kAggregateMisuse:
      return "aggregate_misuse";
    case BindErrorCode::kHavingWithoutAggregate:
      return "having_without_aggregate";
    case BindErrorCode::kNoSuchCollation:
      return "no_such_collation";
    case BindErrorCode::kOrderByTermOutOfRange:
      return "order_by_term_out_of_range";
    case BindErrorCode::kGroupByTermOutOfRange:
      return "group_by_term_out_of_range";
    case BindErrorCode::kCompoundOrderByTerm:
      return "compound_order_by_term";
    case BindErrorCode::kCompoundColumnCount:
      return "compound_column_count";
    case BindErrorCode::kValuesColumnCount:
      return "values_column_count";
    case BindErrorCode::kInvalidLiteral:
      return "invalid_literal";
    case BindErrorCode::InvalidDefault:
      return "invalid_default";
    case BindErrorCode::kInvalidVariableNumber:
      return "invalid_variable_number";
    case BindErrorCode::kParameterLimitExceeded:
      return "parameter_limit_exceeded";
    case BindErrorCode::kFunctionArgumentLimitExceeded:
      return "function_argument_limit_exceeded";
    case BindErrorCode::kAggregateTermLimitExceeded:
      return "aggregate_term_limit_exceeded";
    case BindErrorCode::kResultColumnLimitExceeded:
      return "result_column_limit_exceeded";
    case BindErrorCode::kColumnCountMismatch:
      return "column_count_mismatch";
    case BindErrorCode::kDuplicateColumn:
      return "duplicate_column";
    case BindErrorCode::kTableAlreadyExists:
      return "table_already_exists";
    case BindErrorCode::kIndexAlreadyExists:
      return "index_already_exists";
    case BindErrorCode::kObjectNameReserved:
      return "object_name_reserved";
    case BindErrorCode::kIndexedTableUnsupported:
      return "indexed_table_unsupported";
    case BindErrorCode::kJoinConditionScope:
      return "join_condition_scope";
    case BindErrorCode::kExpressionDepthExceeded:
      return "expression_depth_exceeded";
    case BindErrorCode::kInternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

ErrorCode BindError::base_error_code() const noexcept {
  switch (code) {
    case BindErrorCode::kInvalidInput:
      return ErrorCode::kMisuse;
    case BindErrorCode::kParameterLimitExceeded:
    case BindErrorCode::kAggregateTermLimitExceeded:
    case BindErrorCode::kResultColumnLimitExceeded:
      return ErrorCode::kTooLarge;
    case BindErrorCode::kOrderByTermOutOfRange:
    case BindErrorCode::kGroupByTermOutOfRange:
    case BindErrorCode::kCompoundOrderByTerm:
    case BindErrorCode::kCompoundColumnCount:
    case BindErrorCode::kValuesColumnCount:
      return ErrorCode::kGeneric;
    case BindErrorCode::kIndexedTableUnsupported:
      return ErrorCode::kProtocol;
    case BindErrorCode::kInternalInvariant:
      return ErrorCode::kInternal;
    case BindErrorCode::kUnsupportedFeature:
    case BindErrorCode::kNoSuchTable:
    case BindErrorCode::kNoSuchColumn:
    case BindErrorCode::kAmbiguousColumn:
    case BindErrorCode::kJoinConditionScope:
    case BindErrorCode::kExpressionDepthExceeded:
    case BindErrorCode::kNoTablesSpecified:
    case BindErrorCode::kNoSuchFunction:
    case BindErrorCode::kWrongFunctionArity:
    case BindErrorCode::kFunctionArgumentLimitExceeded:
    case BindErrorCode::kAggregateMisuse:
    case BindErrorCode::kHavingWithoutAggregate:
    case BindErrorCode::kNoSuchCollation:
    case BindErrorCode::kInvalidLiteral:
    case BindErrorCode::InvalidDefault:
    case BindErrorCode::kInvalidVariableNumber:
    case BindErrorCode::kColumnCountMismatch:
    case BindErrorCode::kDuplicateColumn:
    case BindErrorCode::kTableAlreadyExists:
    case BindErrorCode::kIndexAlreadyExists:
    case BindErrorCode::kObjectNameReserved:
      return ErrorCode::kGeneric;
  }
  return ErrorCode::kInternal;
}

BindEnvironment BindEnvironment::Core() noexcept {
  static const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  return BindEnvironment{CoreFunctionRegistry(), collations, 0};
}

BoundSelect::BoundSelect(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundSelect::BoundSelect(BoundSelect&&) noexcept = default;

BoundSelect& BoundSelect::operator=(BoundSelect&&) noexcept = default;

BoundSelect::~BoundSelect() = default;

bool BoundSelect::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundSelect::source() const noexcept {
  return impl_ != nullptr ? impl_->syntax.source() : Utf8View{};
}

std::expected<bool, BindError> NativeBoundExpressionsEquivalent(const BoundSelect& owner,
                                                                BoundExpressionId left_id,
                                                                BoundExpressionId right_id) {
  if (owner.impl_ == nullptr) {
    return std::unexpected(BinderError(BindErrorCode::kInvalidInput, {},
                                       "native comparison requires a valid owner and expressions"));
  }
  auto valid = owner.impl_->ValidateNativeComparisonOperands(left_id, right_id);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return owner.impl_->NativeComparison().NativeExpressionsEquivalent(left_id, right_id);
}

std::expected<bool, BindError> NativeBoundExpressionMatchesInteger(const BoundSelect& owner,
                                                                   BoundExpressionId id,
                                                                   std::int32_t value) {
  if (owner.impl_ == nullptr) {
    return std::unexpected(BinderError(BindErrorCode::kInvalidInput, {},
                                       "native comparison requires a valid owner and expressions"));
  }
  auto valid = owner.impl_->ValidateNativeComparisonOperands(id, id);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return owner.impl_->NativeComparison().NativeExpressionMatchesInteger(id, value);
}

const CatalogSnapshot* BoundSelect::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

std::uint64_t BoundSelect::registration_generation() const noexcept {
  return impl_ != nullptr ? impl_->registration_generation : 0;
}

std::span<const BoundTableSource> BoundSelect::table_sources() const noexcept {
  if (impl_ == nullptr || impl_->root_query.core_count == 0U) {
    return {};
  }
  const auto* core = std::get_if<BoundSelectCore>(&impl_->query_cores.front());
  return core != nullptr ? std::span<const BoundTableSource>{core->table_sources}
                         : std::span<const BoundTableSource>{};
}

std::span<const BoundSourceColumn> BoundSelect::source_columns() const noexcept {
  return impl_ != nullptr ? std::span<const BoundSourceColumn>{impl_->source_columns}
                          : std::span<const BoundSourceColumn>{};
}

std::span<const std::string> BoundSelect::registered_collations() const noexcept {
  return impl_ != nullptr ? std::span<const std::string>{impl_->registered_collations}
                          : std::span<const std::string>{};
}

std::span<const BoundCollation> BoundSelect::collations() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCollation>{impl_->collations}
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundSelect::functions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundScalarFunction>{impl_->functions}
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundAggregateFunction> BoundSelect::aggregate_functions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAggregateFunction>{impl_->aggregate_functions}
                          : std::span<const BoundAggregateFunction>{};
}

std::span<const BoundAggregateInvocation> BoundSelect::aggregate_invocations() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAggregateInvocation>{impl_->aggregate_invocations}
                          : std::span<const BoundAggregateInvocation>{};
}

std::span<const BoundParameter> BoundSelect::parameters() const noexcept {
  return impl_ != nullptr ? std::span<const BoundParameter>{impl_->parameters}
                          : std::span<const BoundParameter>{};
}

std::span<const BoundExpression> BoundSelect::expressions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundExpression>{impl_->expressions}
                          : std::span<const BoundExpression>{};
}

std::span<const BoundValuesGenerationRoot> BoundSelect::native_values_generation_roots()
    const noexcept {
  return impl_ != nullptr
             ? std::span<const BoundValuesGenerationRoot>{impl_->native_values_generation_roots}
             : std::span<const BoundValuesGenerationRoot>{};
}

const BoundExpression& BoundSelect::expression(BoundExpressionId id) const noexcept {
  return impl_->expressions[id.value()];
}

const BoundQuery& BoundSelect::root_query() const noexcept { return impl_->root_query; }

const BoundQuery& BoundSelect::query(BoundQueryId id) const noexcept {
  if (impl_ == nullptr || id.value() >= query_count()) {
    std::terminate();
  }
  return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
}

std::size_t BoundSelect::query_count() const noexcept {
  return impl_ != nullptr ? impl_->nested_queries.size() + 1U : 0U;
}

std::span<const BoundQueryCore> BoundSelect::query_cores() const noexcept {
  return impl_ != nullptr ? std::span<const BoundQueryCore>{impl_->query_cores}
                          : std::span<const BoundQueryCore>{};
}

std::span<const CompoundOperator> BoundSelect::compound_operators() const noexcept {
  return impl_ != nullptr ? std::span<const CompoundOperator>{impl_->root_query.compound_operators}
                          : std::span<const CompoundOperator>{};
}

std::span<const BoundCollationId> BoundSelect::compound_collations() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCollationId>{impl_->root_query.compound_collations}
                          : std::span<const BoundCollationId>{};
}

std::span<const BoundResultColumn> BoundSelect::result_columns() const noexcept {
  return impl_ != nullptr ? std::span<const BoundResultColumn>{impl_->root_query.output_columns}
                          : std::span<const BoundResultColumn>{};
}

std::optional<BoundExpressionId> BoundSelect::where_expression() const noexcept {
  if (impl_ == nullptr || impl_->root_query.core_count == 0U) {
    return std::nullopt;
  }
  const auto* core = std::get_if<BoundSelectCore>(&impl_->query_cores.front());
  return core != nullptr ? core->where : std::nullopt;
}

std::span<const BoundOrderingTerm> BoundSelect::order_by() const noexcept {
  return impl_ != nullptr ? std::span<const BoundOrderingTerm>{impl_->root_query.order_by}
                          : std::span<const BoundOrderingTerm>{};
}

const BoundLimit* BoundSelect::limit() const noexcept {
  return impl_ != nullptr && impl_->root_query.limit.has_value() ? &*impl_->root_query.limit
                                                                 : nullptr;
}

BindSelectResult BindSelectStatement(SyntaxTree tree, CatalogSnapshotPtr catalog,
                                     BindEnvironment environment, BindOptions options) {
  binder_detail::StatementBinder binder(std::move(tree), std::move(catalog), environment, options);
  BindSelectResult result = binder.RunSelect();
  if (!result.has_value()) {
    result.error().requires_schema_check = binder.requires_schema_check();
  }
  return result;
}

BoundInsert::BoundInsert(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundInsert::BoundInsert(BoundInsert&&) noexcept = default;

BoundInsert& BoundInsert::operator=(BoundInsert&&) noexcept = default;

BoundInsert::~BoundInsert() = default;

bool BoundInsert::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundInsert::source() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source() : Utf8View{};
}

const CatalogSnapshot* BoundInsert::catalog() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).catalog() : nullptr;
}

CatalogVersion BoundInsert::required_catalog_version() const noexcept {
  const CatalogSnapshot* snapshot = catalog();
  return snapshot != nullptr ? snapshot->version() : CatalogVersion{};
}

std::uint64_t BoundInsert::registration_generation() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).registration_generation() : 0;
}

const BoundMutationTarget& BoundInsert::target() const noexcept { return impl_->target; }

std::span<const BoundParameter> BoundInsert::parameters() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).parameters()
                          : std::span<const BoundParameter>{};
}

std::span<const BoundCollation> BoundInsert::collations() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).collations()
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundInsert::functions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).functions()
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundExpression> BoundInsert::expressions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).expressions()
                          : std::span<const BoundExpression>{};
}

const BoundExpression& BoundInsert::expression(BoundExpressionId id) const noexcept {
  return MutationQueryOwner(*impl_).expression(id);
}

const BoundSelect* BoundInsert::query_owner() const noexcept {
  return impl_ != nullptr ? &MutationQueryOwner(*impl_) : nullptr;
}

std::span<const BoundInsertValue> BoundInsert::values() const noexcept {
  return impl_ != nullptr ? std::span<const BoundInsertValue>{impl_->values}
                          : std::span<const BoundInsertValue>{};
}

bool BoundInsert::default_values() const noexcept {
  return impl_ != nullptr && impl_->default_values;
}

bool BoundInsert::explicit_columns() const noexcept {
  return impl_ != nullptr && impl_->explicit_columns;
}

BoundUpdate::BoundUpdate(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundUpdate::BoundUpdate(BoundUpdate&&) noexcept = default;

BoundUpdate& BoundUpdate::operator=(BoundUpdate&&) noexcept = default;

BoundUpdate::~BoundUpdate() = default;

bool BoundUpdate::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundUpdate::source() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source() : Utf8View{};
}

const CatalogSnapshot* BoundUpdate::catalog() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).catalog() : nullptr;
}

CatalogVersion BoundUpdate::required_catalog_version() const noexcept {
  const CatalogSnapshot* snapshot = catalog();
  return snapshot != nullptr ? snapshot->version() : CatalogVersion{};
}

std::uint64_t BoundUpdate::registration_generation() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).registration_generation() : 0;
}

const BoundMutationTarget& BoundUpdate::target() const noexcept { return impl_->target; }

std::span<const BoundSourceColumn> BoundUpdate::source_columns() const noexcept {
  return impl_ != nullptr
             ? MutationQueryOwner(*impl_).source_columns().first(impl_->target.columns.size())
             : std::span<const BoundSourceColumn>{};
}

std::span<const BoundParameter> BoundUpdate::parameters() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).parameters()
                          : std::span<const BoundParameter>{};
}

std::span<const BoundCollation> BoundUpdate::collations() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).collations()
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundUpdate::functions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).functions()
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundExpression> BoundUpdate::expressions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).expressions()
                          : std::span<const BoundExpression>{};
}

const BoundExpression& BoundUpdate::expression(BoundExpressionId id) const noexcept {
  return MutationQueryOwner(*impl_).expression(id);
}

const BoundSelect* BoundUpdate::query_owner() const noexcept {
  return impl_ != nullptr ? &MutationQueryOwner(*impl_) : nullptr;
}

std::span<const BoundUpdateAssignment> BoundUpdate::assignments() const noexcept {
  return impl_ != nullptr ? std::span<const BoundUpdateAssignment>{impl_->assignments}
                          : std::span<const BoundUpdateAssignment>{};
}

std::optional<BoundExpressionId> BoundUpdate::where_expression() const noexcept {
  return impl_ != nullptr ? impl_->where : std::nullopt;
}

bool BoundUpdate::changes_rowid() const noexcept {
  return impl_ != nullptr && impl_->changes_rowid;
}

BoundDelete::BoundDelete(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundDelete::BoundDelete(BoundDelete&&) noexcept = default;

BoundDelete& BoundDelete::operator=(BoundDelete&&) noexcept = default;

BoundDelete::~BoundDelete() = default;

bool BoundDelete::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundDelete::source() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source() : Utf8View{};
}

const CatalogSnapshot* BoundDelete::catalog() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).catalog() : nullptr;
}

CatalogVersion BoundDelete::required_catalog_version() const noexcept {
  const CatalogSnapshot* snapshot = catalog();
  return snapshot != nullptr ? snapshot->version() : CatalogVersion{};
}

std::uint64_t BoundDelete::registration_generation() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).registration_generation() : 0;
}

const BoundMutationTarget& BoundDelete::target() const noexcept { return impl_->target; }

std::span<const BoundSourceColumn> BoundDelete::source_columns() const noexcept {
  return impl_ != nullptr
             ? MutationQueryOwner(*impl_).source_columns().first(impl_->target.columns.size())
             : std::span<const BoundSourceColumn>{};
}

std::span<const BoundParameter> BoundDelete::parameters() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).parameters()
                          : std::span<const BoundParameter>{};
}

std::span<const BoundCollation> BoundDelete::collations() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).collations()
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundDelete::functions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).functions()
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundExpression> BoundDelete::expressions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).expressions()
                          : std::span<const BoundExpression>{};
}

const BoundExpression& BoundDelete::expression(BoundExpressionId id) const noexcept {
  return MutationQueryOwner(*impl_).expression(id);
}

const BoundSelect* BoundDelete::query_owner() const noexcept {
  return impl_ != nullptr ? &MutationQueryOwner(*impl_) : nullptr;
}

std::optional<BoundExpressionId> BoundDelete::where_expression() const noexcept {
  return impl_ != nullptr ? impl_->where : std::nullopt;
}

BoundCreateTable::BoundCreateTable(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundCreateTable::BoundCreateTable(BoundCreateTable&&) noexcept = default;

BoundCreateTable& BoundCreateTable::operator=(BoundCreateTable&&) noexcept = default;

BoundCreateTable::~BoundCreateTable() = default;

bool BoundCreateTable::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundCreateTable::source() const noexcept {
  return impl_ != nullptr ? Utf8View{impl_->source} : Utf8View{};
}

const CatalogSnapshot* BoundCreateTable::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

CatalogVersion BoundCreateTable::required_catalog_version() const noexcept {
  return impl_ != nullptr && impl_->catalog != nullptr ? impl_->catalog->version()
                                                       : CatalogVersion{};
}

std::string_view BoundCreateTable::table_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->table_name} : std::string_view{};
}

bool BoundCreateTable::if_not_exists() const noexcept {
  return impl_ != nullptr && impl_->if_not_exists;
}

bool BoundCreateTable::no_op() const noexcept { return impl_ != nullptr && impl_->no_op; }

std::string_view BoundCreateTable::canonical_sql() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->canonical_sql} : std::string_view{};
}

std::span<const BoundCreateColumn> BoundCreateTable::columns() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCreateColumn>{impl_->columns}
                          : std::span<const BoundCreateColumn>{};
}

std::optional<ColumnId> BoundCreateTable::rowid_alias() const noexcept {
  return impl_ != nullptr ? impl_->rowid_alias : std::nullopt;
}

BoundCreateIndex::BoundCreateIndex(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundCreateIndex::BoundCreateIndex(BoundCreateIndex&&) noexcept = default;

BoundCreateIndex& BoundCreateIndex::operator=(BoundCreateIndex&&) noexcept = default;

BoundCreateIndex::~BoundCreateIndex() = default;

bool BoundCreateIndex::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundCreateIndex::source() const noexcept {
  return impl_ != nullptr ? Utf8View{impl_->source} : Utf8View{};
}

const CatalogSnapshot* BoundCreateIndex::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

CatalogVersion BoundCreateIndex::required_catalog_version() const noexcept {
  return impl_ != nullptr && impl_->catalog != nullptr ? impl_->catalog->version()
                                                       : CatalogVersion{};
}

TableId BoundCreateIndex::table() const noexcept {
  return impl_ != nullptr ? impl_->table : TableId{};
}

RootPageId BoundCreateIndex::table_root_page() const noexcept {
  return impl_ != nullptr ? impl_->table_root_page : RootPageId{};
}

std::string_view BoundCreateIndex::index_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->index_name} : std::string_view{};
}

std::string_view BoundCreateIndex::table_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->table_name} : std::string_view{};
}

bool BoundCreateIndex::unique() const noexcept { return impl_ != nullptr && impl_->unique; }

bool BoundCreateIndex::unique_not_null() const noexcept {
  return impl_ != nullptr && impl_->unique_not_null;
}

bool BoundCreateIndex::if_not_exists() const noexcept {
  return impl_ != nullptr && impl_->if_not_exists;
}

bool BoundCreateIndex::no_op() const noexcept { return impl_ != nullptr && impl_->no_op; }

std::string_view BoundCreateIndex::canonical_sql() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->canonical_sql} : std::string_view{};
}

std::span<const BoundCreateIndexTerm> BoundCreateIndex::terms() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCreateIndexTerm>{impl_->terms}
                          : std::span<const BoundCreateIndexTerm>{};
}

BoundAnalyze::BoundAnalyze(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundAnalyze::BoundAnalyze(BoundAnalyze&&) noexcept = default;

BoundAnalyze& BoundAnalyze::operator=(BoundAnalyze&&) noexcept = default;

BoundAnalyze::~BoundAnalyze() = default;

bool BoundAnalyze::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundAnalyze::source() const noexcept {
  return impl_ != nullptr ? Utf8View{impl_->source} : Utf8View{};
}

const CatalogSnapshot* BoundAnalyze::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

CatalogVersion BoundAnalyze::required_catalog_version() const noexcept {
  return impl_ != nullptr && impl_->catalog != nullptr ? impl_->catalog->version()
                                                       : CatalogVersion{};
}

BoundAnalyzeScope BoundAnalyze::scope() const noexcept {
  return impl_ != nullptr ? impl_->scope : BoundAnalyzeScope::kDatabase;
}

std::string_view BoundAnalyze::scope_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->scope_name} : std::string_view{};
}

std::optional<RootPageId> BoundAnalyze::stat1_root_page() const noexcept {
  return impl_ != nullptr ? impl_->stat1_root_page : std::nullopt;
}

std::span<const BoundAnalyzeIndex> BoundAnalyze::indexes() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAnalyzeIndex>{impl_->indexes}
                          : std::span<const BoundAnalyzeIndex>{};
}

std::span<const BoundAnalyzeTable> BoundAnalyze::tables() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAnalyzeTable>{impl_->tables}
                          : std::span<const BoundAnalyzeTable>{};
}

const BoundSelect* BoundStatementQueryOwner(const BoundStatement& statement) noexcept {
  if (statement.valueless_by_exception()) {
    std::terminate();
  }
  if (const auto* select = std::get_if<BoundSelect>(&statement); select != nullptr) {
    return select;
  }
  if (const auto* insert = std::get_if<BoundInsert>(&statement); insert != nullptr) {
    return insert->query_owner();
  }
  if (const auto* update = std::get_if<BoundUpdate>(&statement); update != nullptr) {
    return update->query_owner();
  }
  if (const auto* deletion = std::get_if<BoundDelete>(&statement); deletion != nullptr) {
    return deletion->query_owner();
  }
  return nullptr;
}

BindStatementResult BindStatement(SyntaxTree tree, CatalogSnapshotPtr catalog,
                                  BindEnvironment environment, BindOptions options) {
  binder_detail::StatementBinder binder(std::move(tree), std::move(catalog), environment, options);
  BindStatementResult result = binder.RunStatement();
  if (!result.has_value()) {
    result.error().requires_schema_check = binder.requires_schema_check();
  }
  return result;
}

}  // namespace modern_sqlite
