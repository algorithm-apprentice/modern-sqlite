#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "../runtime/sqlite_float.hpp"
#include "../syntax/literal_expression.hpp"
#include "catalog_loader_internal.hpp"
#include "default_expression.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "type_affinity.hpp"

namespace modern_sqlite::catalog_loader_detail {
namespace {

struct IndexedTermClassification {
  ExpressionId expression;
  std::optional<SourceSpan> collation;
};

[[nodiscard]] bool IsSqliteSpace(char value) noexcept { return IsAsciiSpace(value); }

[[nodiscard]] Result<std::string> UnqualifiedName(const SyntaxTree& tree,
                                                  const QualifiedName& name) {
  if (name.parts.size() != 1U) {
    return std::unexpected(Error::Corruption("persistent schema DDL contains a qualified name"));
  }
  return DequoteSpan(tree, name.parts.front());
}

[[nodiscard]] std::string StripNumericUnderscores(std::string_view token) {
  std::string stripped;
  stripped.reserve(token.size());
  for (const char byte : token) {
    if (byte != '_') {
      stripped.push_back(byte);
    }
  }
  return stripped;
}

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

[[nodiscard]] Result<SqlValue> MaterializeIntegerLiteral(std::string_view token, bool negative) {
  std::string stripped = StripNumericUnderscores(token);
  if (stripped.size() > 2U && stripped.front() == '0' &&
      (stripped[1] == 'x' || stripped[1] == 'X')) {
    assert(!negative);
    std::string_view digits{stripped};
    digits.remove_prefix(2);
    while (!digits.empty() && digits.front() == '0') {
      digits.remove_prefix(1);
    }
    std::uint64_t value = 0;
    for (const char byte : digits) {
      const std::optional<std::uint8_t> digit = HexDigit(byte);
      if (!digit.has_value()) {
        return std::unexpected(
            Error::Corruption("schema contains a malformed hexadecimal literal"));
      }
      if (digits.size() <= 16U) {
        value = (value << 4U) | *digit;
      }
    }
    if (digits.size() > 16U) {
      return SqlValue::Text(std::move(stripped));
    }
    return SqlValue::Integer(static_cast<std::int64_t>(value));
  }

  std::uint64_t parsed = 0;
  const auto conversion =
      std::from_chars(stripped.data(), stripped.data() + stripped.size(), parsed, 10);
  if (conversion.ec == std::errc{} && conversion.ptr == stripped.data() + stripped.size() &&
      parsed <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    const auto integer = static_cast<std::int64_t>(parsed);
    return SqlValue::Integer(negative ? -integer : integer);
  }
  if (conversion.ptr != stripped.data() + stripped.size() ||
      (conversion.ec != std::errc{} && conversion.ec != std::errc::result_out_of_range)) {
    return std::unexpected(Error::Corruption("schema contains a malformed integer literal"));
  }
  if (negative) {
    stripped.insert(stripped.begin(), '-');
  }
  return SqlValue::Text(std::move(stripped));
}

[[nodiscard]] Result<SqlValue> MaterializeNumericLiteral(const SyntaxTree& tree,
                                                         const LiteralExpression& literal,
                                                         TypeAffinity affinity, bool negative) {
  const std::string_view token = SpanText(tree, literal.token);
  if (literal.kind == LiteralKind::Integer) {
    auto value = MaterializeIntegerLiteral(token, negative);
    if (!value.has_value()) {
      return std::unexpected(std::move(value.error()));
    }
    return ApplyAffinity(std::move(*value),
                         affinity == TypeAffinity::Blob ? TypeAffinity::Numeric : affinity);
  }
  assert(literal.kind == LiteralKind::Real);
  std::string normalized = StripNumericUnderscores(token);
  if (negative) {
    normalized.insert(normalized.begin(), '-');
  }
  if (affinity == TypeAffinity::Blob) {
    return SqlValue::Real(internal::ParseSqliteReal(normalized));
  }
  return ApplyAffinity(SqlValue::Text(std::move(normalized)), affinity);
}

[[nodiscard]] Result<SqlValue> MaterializeBlobLiteral(std::string_view token) {
  if (token.size() < 3U || (token.front() != 'x' && token.front() != 'X') || token[1] != '\'' ||
      token.back() != '\'' || ((token.size() - 3U) % 2U) != 0U) {
    return std::unexpected(Error::Corruption("schema contains a malformed blob literal"));
  }
  ByteBuffer bytes{ByteCount{(token.size() - 3U) / 2U}};
  const MutableByteView output = bytes.mutable_view();
  for (std::size_t input = 2U, index = 0; input + 1U < token.size(); input += 2U, ++index) {
    const std::optional<std::uint8_t> high = HexDigit(token[input]);
    const std::optional<std::uint8_t> low = HexDigit(token[input + 1U]);
    if (!high.has_value() || !low.has_value()) {
      return std::unexpected(Error::Corruption("schema contains a malformed blob literal"));
    }
    output[index] = static_cast<std::byte>((static_cast<std::uint32_t>(*high) << 4U) |
                                           static_cast<std::uint32_t>(*low));
  }
  return SqlValue::Blob(std::move(bytes));
}

[[nodiscard]] Result<std::optional<SqlValue>> MaterializeDefaultValue(const SyntaxTree& tree,
                                                                      ExpressionId id,
                                                                      TypeAffinity affinity) {
  if (affinity == TypeAffinity::Real) {
    // REAL publication follows extraction; native recursive affinity prefers integers.
    affinity = TypeAffinity::Numeric;
  }
  const Expression& expression = tree.expression(id);
  if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
      parenthesized != nullptr) {
    return MaterializeDefaultValue(tree, parenthesized->inner, affinity);
  }
  if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      literal != nullptr) {
    const std::string_view token = SpanText(tree, literal->token);
    switch (literal->kind) {
      case LiteralKind::Null:
        return std::optional<SqlValue>{std::in_place};
      case LiteralKind::Integer:
      case LiteralKind::Real: {
        auto value = MaterializeNumericLiteral(tree, *literal, affinity, false);
        if (!value.has_value()) {
          return std::unexpected(std::move(value.error()));
        }
        return std::optional<SqlValue>{std::in_place, std::move(*value)};
      }
      case LiteralKind::String: {
        auto value = Dequote(token);
        if (!value.has_value()) {
          return std::unexpected(std::move(value.error()));
        }
        return std::optional<SqlValue>{std::in_place,
                                       ApplyAffinity(SqlValue::Text(std::move(*value)), affinity)};
      }
      case LiteralKind::Blob: {
        auto value = MaterializeBlobLiteral(token);
        if (!value.has_value()) {
          return std::unexpected(std::move(value.error()));
        }
        return std::optional<SqlValue>{std::in_place, std::move(*value)};
      }
      case LiteralKind::True:
        return std::optional<SqlValue>{std::in_place,
                                       ApplyAffinity(SqlValue::Integer(1), affinity)};
      case LiteralKind::False:
        return std::optional<SqlValue>{std::in_place,
                                       ApplyAffinity(SqlValue::Integer(0), affinity)};
      case LiteralKind::CurrentDate:
      case LiteralKind::CurrentTime:
      case LiteralKind::CurrentTimestamp:
        return std::optional<SqlValue>{};
    }
  }
  if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      identifier != nullptr) {
    if (const auto boolean = internal::DefaultBooleanValue(tree, *identifier);
        boolean.has_value()) {
      return std::optional<SqlValue>{std::in_place,
                                     ApplyAffinity(SqlValue::Integer(*boolean ? 1 : 0), affinity)};
    }
    return std::optional<SqlValue>{};
  }
  if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
      unary != nullptr &&
      (unary->op == UnaryOperator::Positive || unary->op == UnaryOperator::Negative)) {
    if (unary->op == UnaryOperator::Positive) {
      return MaterializeDefaultValue(tree, unary->operand, affinity);
    }
    const LiteralExpression* literal = internal::UnaryNumericLiteral(tree, unary->operand);
    if (literal != nullptr &&
        (literal->kind == LiteralKind::Integer || literal->kind == LiteralKind::Real)) {
      const std::string_view token = SpanText(tree, literal->token);
      if (!token.starts_with("0x") && !token.starts_with("0X")) {
        auto value = MaterializeNumericLiteral(tree, *literal, affinity, true);
        if (!value.has_value()) {
          return std::unexpected(std::move(value.error()));
        }
        return std::optional<SqlValue>{std::in_place, std::move(*value)};
      }
    }
    auto operand_value = MaterializeDefaultValue(tree, unary->operand, affinity);
    if (!operand_value.has_value()) {
      return std::unexpected(std::move(operand_value.error()));
    }
    if (!operand_value->has_value()) {
      return std::optional<SqlValue>{};
    }
    SqlValue value = CastValue(std::move(**operand_value), CastTarget::Numeric);
    if (value.type() == SqlValueType::Integer) {
      const std::int64_t integer = value.integer_value().value_or(0);
      value = integer == std::numeric_limits<std::int64_t>::min()
                  ? SqlValue::Real(-static_cast<double>(integer))
                  : SqlValue::Integer(-integer);
    } else if (value.type() == SqlValueType::Real) {
      value = SqlValue::Real(-value.real_value().value_or(0.0));
    }
    return std::optional<SqlValue>{std::in_place, ApplyAffinity(std::move(value), affinity)};
  }
  if (const auto* cast = std::get_if<CastExpression>(&expression.payload); cast != nullptr) {
    auto operand_value = MaterializeDefaultValue(tree, cast->operand, TypeAffinity::Blob);
    if (!operand_value.has_value()) {
      return std::unexpected(std::move(operand_value.error()));
    }
    if (!operand_value->has_value()) {
      return std::optional<SqlValue>{};
    }
    const TypeAffinity target_aff = DetermineTypeAffinity(SpanText(tree, cast->type_name));
    CastTarget cast_target = CastTarget::Numeric;
    switch (target_aff) {
      case TypeAffinity::Integer:
        cast_target = CastTarget::Integer;
        break;
      case TypeAffinity::Real:
        cast_target = CastTarget::Real;
        break;
      case TypeAffinity::Text:
        cast_target = CastTarget::Text;
        break;
      case TypeAffinity::Blob:
      case TypeAffinity::None:
        cast_target = CastTarget::Blob;
        break;
      case TypeAffinity::Numeric:
        cast_target = CastTarget::Numeric;
        break;
    }
    SqlValue cast_result = CastValue(std::move(**operand_value), cast_target);
    return std::optional<SqlValue>{std::in_place, ApplyAffinity(std::move(cast_result), affinity)};
  }
  return std::optional<SqlValue>{};
}

[[nodiscard]] Result<std::optional<std::string>> NormalizeDeclaredType(
    std::optional<std::string_view> raw_type) {
  if (!raw_type.has_value()) {
    return std::optional<std::string>{};
  }
  std::size_t end = raw_type->size();
  if (end >= 16U && EqualsAsciiCaseInsensitive(raw_type->substr(end - 6U), "ALWAYS")) {
    end -= 6U;
    while (end > 0U && IsSqliteSpace((*raw_type)[end - 1U])) {
      --end;
    }
    if (end >= 9U && EqualsAsciiCaseInsensitive(raw_type->substr(end - 9U, 9U), "GENERATED")) {
      end -= 9U;
      while (end > 0U && IsSqliteSpace((*raw_type)[end - 1U])) {
        --end;
      }
    }
  }
  if (end == 0U) {
    return std::optional<std::string>{};
  }
  auto dequoted = Dequote(raw_type->substr(0, end));
  if (!dequoted.has_value()) {
    return std::unexpected(std::move(dequoted.error()));
  }
  return std::optional<std::string>{std::move(*dequoted)};
}

[[nodiscard]] SortOrder EffectiveSortOrder(SortOrder order,
                                           DatabaseSchemaFormat schema_format) noexcept {
  if (schema_format != DatabaseSchemaFormat::Four) {
    return SortOrder::Ascending;
  }
  return order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending;
}

[[nodiscard]] Result<std::array<std::optional<std::string>, 3>> DecodeStat1Fields(
    const ByteBuffer& payload, RecordCodecOptions options,
    const std::array<std::size_t, 3>& columns) {
  auto record = RecordView::Parse(payload.view(), options);
  if (!record.has_value()) {
    return std::unexpected(Error::Corruption("sqlite_stat1 row is not a valid record"));
  }
  std::array<std::optional<std::string>, 3> fields;
  for (std::size_t index = 0; index < columns.size(); ++index) {
    if (columns[index] >= record->field_count()) {
      continue;
    }
    auto field = record->field(columns[index]);
    if (!field.has_value()) {
      return std::unexpected(Error::Corruption("sqlite_stat1 field cannot be decoded"));
    }
    fields[index] = CoerceText(*field);
  }
  return fields;
}

[[nodiscard]] std::uint32_t SqliteAtoi32(std::string_view value) noexcept {
  if (value.size() >= 3U && value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) {
    const auto hex_value = [](char byte) -> std::optional<std::uint32_t> {
      if (byte >= '0' && byte <= '9') {
        return static_cast<std::uint32_t>(byte - '0');
      }
      if (byte >= 'a' && byte <= 'f') {
        return static_cast<std::uint32_t>(byte - 'a' + 10);
      }
      if (byte >= 'A' && byte <= 'F') {
        return static_cast<std::uint32_t>(byte - 'A' + 10);
      }
      return std::nullopt;
    };
    if (!hex_value(value[2]).has_value()) {
      return 0;
    }
    std::size_t offset = 2U;
    while (offset < value.size() && value[offset] == '0') {
      ++offset;
    }
    std::uint32_t parsed = 0;
    std::size_t digits = 0;
    while (offset + digits < value.size() && digits < 8U) {
      const std::optional<std::uint32_t> digit = hex_value(value[offset + digits]);
      if (!digit.has_value()) {
        break;
      }
      parsed = parsed * 16U + *digit;
      ++digits;
    }
    if (offset + digits < value.size() && hex_value(value[offset + digits]).has_value()) {
      return 0;
    }
    return (parsed & 0x80000000U) == 0U ? parsed : 0U;
  }

  std::size_t offset = 0;
  while (offset < value.size() && value[offset] == '0') {
    ++offset;
  }
  std::uint64_t parsed = 0;
  std::size_t digits = 0;
  while (offset + digits < value.size() && digits < 11U && value[offset + digits] >= '0' &&
         value[offset + digits] <= '9') {
    parsed = parsed * 10U + static_cast<std::uint64_t>(value[offset + digits] - '0');
    ++digits;
  }
  if (digits == 0U || digits > 10U ||
      parsed > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
    return 0;
  }
  return static_cast<std::uint32_t>(parsed);
}

[[nodiscard]] ParsedStat1 DecodeStat1(std::string_view stat, std::size_t slots) {
  ParsedStat1 decoded;
  decoded.values.reserve(slots);
  std::size_t offset = 0;
  for (std::size_t slot = 0; offset < stat.size() && slot < slots; ++slot) {
    std::uint64_t value = 0;
    while (offset < stat.size() && stat[offset] >= '0' && stat[offset] <= '9') {
      value = value * 10U + static_cast<std::uint64_t>(stat[offset] - '0');
      ++offset;
    }
    decoded.values.push_back(value);
    if (offset < stat.size() && stat[offset] == ' ') {
      ++offset;
    }
  }

  while (offset < stat.size()) {
    const std::size_t token_begin = offset;
    while (offset < stat.size() && stat[offset] != ' ') {
      ++offset;
    }
    const std::string_view token = stat.substr(token_begin, offset - token_begin);
    if (token.starts_with("unordered")) {
      decoded.unordered = true;
    } else if (token.starts_with("noskipscan")) {
      decoded.no_skip_scan = true;
    } else if (token.starts_with("sz=")) {
      const std::string_view size_text = token.substr(3U);
      if (!size_text.empty() && size_text.front() >= '0' && size_text.front() <= '9') {
        decoded.average_row_size = std::max<std::uint64_t>(SqliteAtoi32(size_text), 2U);
      }
    }
    while (offset < stat.size() && stat[offset] == ' ') {
      ++offset;
    }
  }
  return decoded;
}

[[nodiscard]] IndexedTermClassification ClassifyIndexedTerm(const SyntaxTree& tree,
                                                            const IndexedTerm& term) {
  IndexedTermClassification classified{
      .expression = term.expression,
      .collation = term.collation,
  };
  while (true) {
    const Expression& expression = tree.expression(classified.expression);
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
        parenthesized != nullptr) {
      classified.expression = parenthesized->inner;
      continue;
    }
    if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
        collate != nullptr) {
      if (!classified.collation.has_value()) {
        classified.collation = collate->collation;
      }
      classified.expression = collate->operand;
      continue;
    }
    return classified;
  }
}

[[nodiscard]] bool SameIndexIdentity(const CatalogIndexTerm& left,
                                     const CatalogIndexTerm& right) noexcept {
  const auto* left_column = std::get_if<ColumnId>(&left.target);
  const auto* right_column = std::get_if<ColumnId>(&right.target);
  return left_column != nullptr && right_column != nullptr && *left_column == *right_column &&
         CatalogNamesEqual(left.collation_name, right.collation_name);
}

[[nodiscard]] Result<CatalogForeignKey> BuildCatalogForeignKey(
    const SyntaxTree& tree, const ForeignKeyClause& clause, std::vector<ColumnId> child_columns) {
  auto parent_table = DequoteSpan(tree, clause.parent_table);
  if (!parent_table.has_value()) {
    return std::unexpected(std::move(parent_table.error()));
  }
  std::vector<std::string> parent_columns;
  parent_columns.reserve(clause.parent_columns.size());
  for (const SourceSpan col_span : clause.parent_columns) {
    auto pcol = DequoteSpan(tree, col_span);
    if (!pcol.has_value()) {
      return std::unexpected(std::move(pcol.error()));
    }
    parent_columns.push_back(std::move(*pcol));
  }
  return CatalogForeignKey{
      .child_columns = std::move(child_columns),
      .parent_table = std::move(*parent_table),
      .parent_columns = std::move(parent_columns),
      .on_delete = clause.on_delete,
      .on_update = clause.on_update,
      .deferrable = clause.deferrable,
  };
}

}  // namespace

Result<CatalogIndexTerm> CatalogLoader::ResolveIndexedTerm(
    const SyntaxTree& tree, const IndexedTerm& term, SchemaExpressionContext context,
    SchemaDefinitionId definition, const CatalogTableInput& table,
    const std::unordered_map<std::string, ColumnId>& columns, bool require_column) const {
  const IndexedTermClassification classified = ClassifyIndexedTerm(tree, term);
  const Expression& expression = tree.expression(classified.expression);
  std::optional<ColumnId> column;
  if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      identifier != nullptr) {
    auto resolved = ResolveColumn(tree, identifier->name, columns);
    if (resolved.has_value()) {
      column = *resolved;
    } else {
      const bool literal_fallback =
          !require_column && identifier->name.parts.size() == 1U &&
          (internal::DefaultBooleanValue(tree, *identifier).has_value() ||
           (!SpanText(tree, identifier->name.parts.front()).empty() &&
            SpanText(tree, identifier->name.parts.front()).front() == '"'));
      if (!literal_fallback) {
        return std::unexpected(std::move(resolved.error()));
      }
    }
  } else if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
             literal != nullptr && literal->kind == LiteralKind::String) {
    auto legacy_name = DequoteSpan(tree, literal->token);
    if (!legacy_name.has_value()) {
      return std::unexpected(std::move(legacy_name.error()));
    }
    const auto found = columns.find(FoldName(*legacy_name));
    if (found == columns.end()) {
      return std::unexpected(Error::Corruption("legacy single-quoted index term names no column"));
    }
    column = found->second;
  }

  if (!column.has_value() && require_column) {
    return std::unexpected(
        Error::Corruption("PRIMARY KEY and UNIQUE constraints require column terms"));
  }
  if (!column.has_value()) {
    auto valid = ValidateExpression(tree, term.expression, context, columns, !table.without_rowid);
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
  }

  std::string collation = "BINARY";
  if (classified.collation.has_value()) {
    auto explicit_collation = DequoteSpan(tree, *classified.collation);
    if (!explicit_collation.has_value()) {
      return std::unexpected(std::move(explicit_collation.error()));
    }
    collation = std::move(*explicit_collation);
  } else if (column.has_value()) {
    collation = table.columns[column->value].collation_name;
  }

  return CatalogIndexTerm{
      .target = column.has_value() ? CatalogIndexTermTarget{*column}
                                   : CatalogIndexTermTarget{SchemaExpression{
                                         .definition = definition, .expression = term.expression}},
      .collation_name = std::move(collation),
      .order = EffectiveSortOrder(term.order, schema_format_),
  };
}

Status CatalogLoader::MergeConflictAction(CatalogIndexInput& existing,
                                          ConflictAction incoming) const {
  if (!existing.conflict_action.has_value()) {
    return std::unexpected(Error::Corruption("automatic index has no conflict policy"));
  }
  ConflictAction& current = *existing.conflict_action;
  if (current == ConflictAction::Default) {
    current = incoming;
  } else if (incoming != ConflictAction::Default && incoming != current) {
    return std::unexpected(
        Error::Corruption("equivalent constraints have incompatible conflict actions"));
  }
  return {};
}

Result<std::size_t> CatalogLoader::AddAutomaticIndex(std::vector<CatalogIndexInput>& indexes,
                                                     std::string_view table_name,
                                                     SchemaDefinitionId definition, TableId table,
                                                     IndexOrigin origin, ConflictAction conflict,
                                                     std::vector<CatalogIndexTerm> terms) {
  for (std::size_t index = 0; index < indexes.size(); ++index) {
    CatalogIndexInput& existing = indexes[index];
    if (existing.key_term_count != terms.size()) {
      continue;
    }
    bool equivalent = true;
    for (std::size_t term = 0; term < terms.size(); ++term) {
      if (!SameIndexIdentity(existing.terms[term], terms[term])) {
        equivalent = false;
        break;
      }
    }
    if (!equivalent) {
      continue;
    }
    auto merged = MergeConflictAction(existing, conflict);
    if (!merged.has_value()) {
      return std::unexpected(std::move(merged.error()));
    }
    if (origin == IndexOrigin::PrimaryKey) {
      existing.origin = IndexOrigin::PrimaryKey;
    }
    return index;
  }

  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return std::unexpected(std::move(consumed.error()));
  }
  const std::size_t ordinal = indexes.size() + 1U;
  indexes.push_back(CatalogIndexInput{
      .definition = definition,
      .name = "sqlite_autoindex_" + std::string{table_name} + "_" + std::to_string(ordinal),
      .table = table,
      .database_index = current_db_index_,
      .schema_name = current_schema_name_,
      .origin = origin,
      .unique = true,
      .conflict_action = conflict,
      .key_term_count = terms.size(),
      .terms = std::move(terms),
  });
  return indexes.size() - 1U;
}

Status CatalogLoader::FinalizeAutomaticIndexes(CatalogTableInput& table,
                                               std::vector<CatalogIndexInput>& indexes) const {
  CatalogIndexInput* primary = nullptr;
  for (CatalogIndexInput& index : indexes) {
    if (index.origin == IndexOrigin::PrimaryKey) {
      primary = &index;
      break;
    }
  }
  if (table.without_rowid && primary == nullptr) {
    return std::unexpected(Error::Corruption("WITHOUT ROWID table has no primary key"));
  }

  if (table.without_rowid) {
    std::vector<CatalogIndexTerm> normalized;
    normalized.reserve(primary->key_term_count);
    for (std::size_t term = 0; term < primary->key_term_count; ++term) {
      const CatalogIndexTerm& candidate = primary->terms[term];
      if (std::ranges::none_of(normalized, [&](const CatalogIndexTerm& existing) {
            return SameIndexIdentity(existing, candidate);
          })) {
        normalized.push_back(candidate);
      }
    }
    primary->terms = std::move(normalized);
    primary->key_term_count = primary->terms.size();
    primary->root_page = table.root_page;

    for (std::size_t column = 0; column < table.columns.size(); ++column) {
      if (table.columns[column].generated_kind == GeneratedColumnKind::Virtual) {
        continue;
      }
      const bool is_key_column =
          std::ranges::any_of(primary->terms, [column](const CatalogIndexTerm& term) {
            const auto* id = std::get_if<ColumnId>(&term.target);
            return id != nullptr && id->value == column;
          });
      if (!is_key_column) {
        primary->terms.push_back(CatalogIndexTerm{
            .target = ColumnId{column},
            .collation_name = table.columns[column].collation_name,
            .order = SortOrder::Ascending,
        });
      }
    }

    for (CatalogIndexInput& index : indexes) {
      if (&index == primary) {
        continue;
      }
      for (std::size_t term = 0; term < primary->key_term_count; ++term) {
        CatalogIndexTerm suffix = primary->terms[term];
        if (std::ranges::any_of(
                std::span<const CatalogIndexTerm>{index.terms}.first(index.key_term_count),
                [&](const CatalogIndexTerm& existing) {
                  return SameIndexIdentity(existing, suffix);
                })) {
          continue;
        }
        suffix.order = SortOrder::Ascending;
        index.terms.push_back(std::move(suffix));
      }
    }
    return {};
  }

  for (CatalogIndexInput& index : indexes) {
    index.terms.push_back(CatalogIndexTerm{
        .target = RowIdIndexTerm{},
        .collation_name = "BINARY",
        .order = SortOrder::Ascending,
    });
  }
  return {};
}

Result<std::vector<CatalogIndexTerm>> CatalogLoader::ResolveTableConstraintTerms(
    const TableBuildContext& ctx, std::span<const IndexedTerm> source_terms) const {
  std::vector<CatalogIndexTerm> terms;
  terms.reserve(source_terms.size());
  for (const IndexedTerm& term : source_terms) {
    auto resolved = ResolveIndexedTerm(ctx.tree, term, SchemaExpressionContext::Index,
                                       ctx.definition, ctx.table, ctx.columns, true);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    terms.push_back(std::move(*resolved));
  }
  return terms;
}

Status CatalogLoader::PopulateTableColumns(TableBuildContext& ctx,
                                           std::span<const ColumnDefinition> source_columns) const {
  ctx.table.columns.reserve(source_columns.size());
  ctx.columns.reserve(source_columns.size());
  for (std::size_t index = 0; index < source_columns.size(); ++index) {
    const ColumnDefinition& source_column = source_columns[index];
    auto name = DequoteSpan(ctx.tree, source_column.name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    const std::string folded = FoldName(*name);
    if (ctx.columns.contains(folded)) {
      return std::unexpected(Error::Corruption("CREATE TABLE contains duplicate column names"));
    }
    ctx.columns.emplace(folded, ColumnId{index});

    std::optional<std::string_view> raw_type;
    if (source_column.type_name.has_value()) {
      raw_type = SpanText(ctx.tree, *source_column.type_name);
    }
    auto declared_type = NormalizeDeclaredType(raw_type);
    if (!declared_type.has_value()) {
      return std::unexpected(std::move(declared_type.error()));
    }

    CatalogColumnInput column{
        .name = std::move(*name),
        .declared_type = std::move(*declared_type),
    };
    for (const ColumnConstraint& constraint : source_column.constraints) {
      if (const auto* collation = std::get_if<CollateColumnConstraint>(&constraint.payload);
          collation != nullptr) {
        auto name_value = DequoteSpan(ctx.tree, collation->collation);
        if (!name_value.has_value()) {
          return std::unexpected(std::move(name_value.error()));
        }
        column.collation_name = std::move(*name_value);
      } else if (const auto* not_null = std::get_if<NotNullColumnConstraint>(&constraint.payload);
                 not_null != nullptr) {
        column.not_null_conflict = not_null->conflict;
      }
    }
    ctx.table.columns.push_back(std::move(column));
  }
  return {};
}

Status CatalogLoader::RegisterTablePrimaryKey(TableBuildContext& ctx,
                                              PrimaryKeyRegistration registration) {
  if (ctx.primary_seen) {
    return std::unexpected(Error::Corruption("table declares more than one primary key"));
  }
  ctx.primary_seen = true;
  for (const CatalogIndexTerm& term : registration.terms) {
    const auto* column = std::get_if<ColumnId>(&term.target);
    if (column == nullptr) {
      return std::unexpected(Error::Corruption("primary key contains a non-column term"));
    }
    ctx.table.columns[column->value].primary_key = true;
  }

  bool rowid_alias = false;
  ColumnId alias{};
  if (registration.possible_alias.has_value() && registration.terms.size() == 1U &&
      !registration.declared_descending) {
    const CatalogColumnInput& column = ctx.table.columns[registration.possible_alias->value];
    rowid_alias = column.declared_type.has_value() &&
                  EqualsAsciiCaseInsensitive(*column.declared_type, "INTEGER");
    alias = *registration.possible_alias;
  }
  if (registration.autoincrement && (!rowid_alias || ctx.table.without_rowid)) {
    return std::unexpected(
        Error::Corruption("AUTOINCREMENT requires an INTEGER PRIMARY KEY rowid alias"));
  }
  if (rowid_alias && !ctx.table.without_rowid) {
    ctx.table.rowid_alias = alias;
    ctx.table.rowid_primary_key_conflict = registration.conflict;
    ctx.table.autoincrement = registration.autoincrement;
    return {};
  }
  if (rowid_alias && ctx.table.without_rowid) {
    ctx.deferred_rowid_primary = DeferredRowIdPrimary{
        .terms = std::move(registration.terms),
        .conflict = registration.conflict,
    };
    return {};
  }
  auto added = AddAutomaticIndex(ctx.indexes, ctx.table.name, ctx.definition, ctx.table_id,
                                 IndexOrigin::PrimaryKey, registration.conflict,
                                 std::move(registration.terms));
  if (!added.has_value()) {
    return std::unexpected(std::move(added.error()));
  }
  return {};
}

Status CatalogLoader::ApplyTableColumnConstraints(
    TableBuildContext& ctx, std::span<const ColumnDefinition> source_columns) {
  for (std::size_t column_index = 0; column_index < source_columns.size(); ++column_index) {
    const ColumnDefinition& source_column = source_columns[column_index];
    for (const ColumnConstraint& constraint : source_column.constraints) {
      if (const auto* primary = std::get_if<PrimaryKeyColumnConstraint>(&constraint.payload);
          primary != nullptr) {
        auto status = RegisterTablePrimaryKey(
            ctx, PrimaryKeyRegistration{
                     .terms = {CatalogIndexTerm{
                         .target = ColumnId{column_index},
                         .collation_name = ctx.table.columns[column_index].collation_name,
                         .order = EffectiveSortOrder(primary->order, schema_format_),
                     }},
                     .conflict = primary->conflict,
                     .autoincrement = primary->autoincrement,
                     .possible_alias = ColumnId{column_index},
                     .declared_descending = primary->order == SortOrder::Descending,
                 });
        if (!status.has_value()) {
          return status;
        }
      } else if (const auto* unique = std::get_if<UniqueColumnConstraint>(&constraint.payload);
                 unique != nullptr) {
        auto added =
            AddAutomaticIndex(ctx.indexes, ctx.table.name, ctx.definition, ctx.table_id,
                              IndexOrigin::UniqueConstraint, unique->conflict,
                              {CatalogIndexTerm{
                                  .target = ColumnId{column_index},
                                  .collation_name = ctx.table.columns[column_index].collation_name,
                                  .order = SortOrder::Ascending,
                              }});
        if (!added.has_value()) {
          return std::unexpected(std::move(added.error()));
        }
      } else if (const auto* check = std::get_if<CheckColumnConstraint>(&constraint.payload);
                 check != nullptr) {
        auto valid = ValidateExpression(ctx.tree, check->expression, SchemaExpressionContext::Check,
                                        ctx.columns, !ctx.table.without_rowid);
        if (!valid.has_value()) {
          return valid;
        }
        ctx.table.check_constraints.push_back(
            SchemaExpression{.definition = ctx.definition, .expression = check->expression});
      } else if (const auto* default_constraint =
                     std::get_if<DefaultColumnConstraint>(&constraint.payload);
                 default_constraint != nullptr) {
        auto valid = ValidateExpression(ctx.tree, default_constraint->expression,
                                        SchemaExpressionContext::Default, ctx.columns,
                                        !ctx.table.without_rowid);
        if (!valid.has_value()) {
          return valid;
        }
        CatalogColumnInput& column = ctx.table.columns[column_index];
        if (column.generated_kind != GeneratedColumnKind::None) {
          return std::unexpected(
              Error::Corruption("generated column cannot have a DEFAULT clause"));
        }
        column.default_expression = SchemaExpression{.definition = ctx.definition,
                                                     .expression = default_constraint->expression};
        const auto affinity = internal::DetermineColumnAffinity(
            column.declared_type ? std::optional<std::string_view>{*column.declared_type}
                                 : std::nullopt,
            ctx.table.strict);
        if (!affinity.has_value()) {
          // Canonical model validation rejects the invalid STRICT type before publication.
          continue;
        }
        auto missing_record_value =
            MaterializeDefaultValue(ctx.tree, default_constraint->expression, *affinity);
        if (!missing_record_value.has_value()) {
          return std::unexpected(std::move(missing_record_value.error()));
        }
        column.missing_record_value =
            missing_record_value->has_value()
                ? std::make_shared<const SqlValue>(std::move(**missing_record_value))
                : nullptr;
      } else if (const auto* fk = std::get_if<ForeignKeyColumnConstraint>(&constraint.payload);
                 fk != nullptr) {
        if (!fk->clause.parent_columns.empty() && fk->clause.parent_columns.size() != 1U) {
          return std::unexpected(
              Error::Corruption("column foreign-key references more than one parent column"));
        }
        auto built = BuildCatalogForeignKey(ctx.tree, fk->clause, {ColumnId{column_index}});
        if (!built.has_value()) {
          return std::unexpected(std::move(built.error()));
        }
        ctx.table.foreign_keys.push_back(std::move(*built));
      } else if (const auto* def = std::get_if<DeferrableColumnConstraint>(&constraint.payload);
                 def != nullptr) {
        if (!ctx.table.foreign_keys.empty()) {
          ctx.table.foreign_keys.back().deferrable = def->deferrable;
        }
      } else if (const auto* gen = std::get_if<GeneratedColumnConstraint>(&constraint.payload);
                 gen != nullptr) {
        CatalogColumnInput& column = ctx.table.columns[column_index];
        if (column.generated_kind != GeneratedColumnKind::None ||
            column.default_expression.has_value()) {
          return std::unexpected(Error::Corruption(
              "generated column conflicts with another generated or DEFAULT clause"));
        }
        auto valid =
            ValidateExpression(ctx.tree, gen->expression, SchemaExpressionContext::Generated,
                               ctx.columns, !ctx.table.without_rowid);
        if (!valid.has_value()) {
          return valid;
        }
        column.generated_kind = gen->storage == GeneratedColumnStorage::Stored
                                    ? GeneratedColumnKind::Stored
                                    : GeneratedColumnKind::Virtual;
        column.generated_expression =
            SchemaExpression{.definition = ctx.definition, .expression = gen->expression};
      }
    }
  }
  return {};
}

Status CatalogLoader::ApplyTableConstraints(TableBuildContext& ctx,
                                            std::span<const TableConstraint> constraints) {
  for (const TableConstraint& constraint : constraints) {
    if (const auto* primary = std::get_if<PrimaryKeyTableConstraint>(&constraint.payload);
        primary != nullptr) {
      auto terms = ResolveTableConstraintTerms(ctx, primary->terms);
      if (!terms.has_value()) {
        return std::unexpected(std::move(terms.error()));
      }
      std::optional<ColumnId> alias;
      if (terms->size() == 1U) {
        if (const auto* column = std::get_if<ColumnId>(&terms->front().target); column != nullptr) {
          alias = *column;
        }
      }
      auto status = RegisterTablePrimaryKey(ctx, PrimaryKeyRegistration{
                                                     .terms = std::move(*terms),
                                                     .conflict = primary->conflict,
                                                     .autoincrement = primary->autoincrement,
                                                     .possible_alias = alias,
                                                     .declared_descending = false,
                                                 });
      if (!status.has_value()) {
        return status;
      }
    } else if (const auto* unique = std::get_if<UniqueTableConstraint>(&constraint.payload);
               unique != nullptr) {
      auto terms = ResolveTableConstraintTerms(ctx, unique->terms);
      if (!terms.has_value()) {
        return std::unexpected(std::move(terms.error()));
      }
      auto added =
          AddAutomaticIndex(ctx.indexes, ctx.table.name, ctx.definition, ctx.table_id,
                            IndexOrigin::UniqueConstraint, unique->conflict, std::move(*terms));
      if (!added.has_value()) {
        return std::unexpected(std::move(added.error()));
      }
    } else if (const auto* check = std::get_if<CheckTableConstraint>(&constraint.payload);
               check != nullptr) {
      auto valid = ValidateExpression(ctx.tree, check->expression, SchemaExpressionContext::Check,
                                      ctx.columns, !ctx.table.without_rowid);
      if (!valid.has_value()) {
        return valid;
      }
      ctx.table.check_constraints.push_back(
          SchemaExpression{.definition = ctx.definition, .expression = check->expression});
    } else if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&constraint.payload);
               fk != nullptr) {
      if (!fk->clause.parent_columns.empty() &&
          fk->clause.parent_columns.size() != fk->columns.size()) {
        return std::unexpected(
            Error::Corruption("foreign-key column count disagrees with referenced column count"));
      }
      std::vector<ColumnId> child_cols;
      child_cols.reserve(fk->columns.size());
      for (const SourceSpan col_span : fk->columns) {
        auto col_name = DequoteSpan(ctx.tree, col_span);
        if (!col_name.has_value()) {
          return std::unexpected(std::move(col_name.error()));
        }
        const auto found = ctx.columns.find(FoldName(*col_name));
        if (found == ctx.columns.end()) {
          return std::unexpected(Error::Corruption("foreign-key references unknown child column"));
        }
        child_cols.push_back(found->second);
      }
      auto built = BuildCatalogForeignKey(ctx.tree, fk->clause, std::move(child_cols));
      if (!built.has_value()) {
        return std::unexpected(std::move(built.error()));
      }
      ctx.table.foreign_keys.push_back(std::move(*built));
    }
  }
  return {};
}

Status CatalogLoader::BuildTable(const SchemaRow& row, SchemaDefinitionId definition,
                                 const SyntaxTree& tree, const CreateTableStatement& statement) {
  if (statement.temporary && current_db_index_ != kTempDatabaseIndex) {
    return std::unexpected(Error::Protocol("temporary tables are not persistent schema objects"));
  }
  if (statement.as_query.has_value()) {
    return std::unexpected(
        Error::Corruption("stored sqlite_schema CREATE TABLE cannot use AS SELECT form"));
  }
  auto table_name = UnqualifiedName(tree, statement.name);
  if (!table_name.has_value()) {
    return std::unexpected(std::move(table_name.error()));
  }
  if (!row.table_name.has_value()) {
    return std::unexpected(Error::Corruption("table schema row is missing its owning table name"));
  }
  if (!EqualsAsciiCaseInsensitive(*table_name, row.name) ||
      !EqualsAsciiCaseInsensitive(*table_name, row.table_name.value())) {
    return std::unexpected(Error::Corruption("CREATE TABLE identity disagrees with sqlite_schema"));
  }
  if (table_lookup_.contains(FoldName(*table_name))) {
    return std::unexpected(Error::Corruption("sqlite_schema contains a duplicate table name"));
  }
  if (auto root_valid = ValidateRoot(row.root_page); !root_valid.has_value()) {
    return root_valid;
  }
  if (auto consumed = ConsumeObject(); !consumed.has_value()) {
    return consumed;
  }

  const TableId table_id{input_.tables.size()};
  CatalogTableInput table{
      .definition = definition,
      .name = *table_name,
      .root_page = RootPageId{row.root_page},
      .database_index = current_db_index_,
      .schema_name = current_schema_name_,
      .without_rowid = statement.without_rowid,
      .strict = statement.strict,
  };
  std::unordered_map<std::string, ColumnId> columns;
  std::vector<CatalogIndexInput> indexes;
  TableBuildContext ctx{
      .tree = tree,
      .definition = definition,
      .table_id = table_id,
      .table = table,
      .columns = columns,
      .indexes = indexes,
  };

  if (auto populated = PopulateTableColumns(ctx, statement.columns); !populated.has_value()) {
    return populated;
  }
  if (auto col_st = ApplyTableColumnConstraints(ctx, statement.columns); !col_st.has_value()) {
    return col_st;
  }
  if (auto tbl_st = ApplyTableConstraints(ctx, statement.constraints); !tbl_st.has_value()) {
    return tbl_st;
  }

  const std::size_t fk_count = table.foreign_keys.size();
  for (std::size_t fk_index = 0; fk_index < fk_count; ++fk_index) {
    table.foreign_keys[fk_index].fkid = static_cast<std::uint32_t>(fk_count - 1U - fk_index);
  }

  if (ctx.deferred_rowid_primary.has_value()) {
    auto added = AddAutomaticIndex(indexes, table.name, definition, table_id,
                                   IndexOrigin::PrimaryKey, ctx.deferred_rowid_primary->conflict,
                                   std::move(ctx.deferred_rowid_primary->terms));
    if (!added.has_value()) {
      return std::unexpected(std::move(added.error()));
    }
  }
  if (table.without_rowid && !ctx.primary_seen) {
    return std::unexpected(Error::Corruption("WITHOUT ROWID table has no primary key"));
  }
  if (auto finalized = FinalizeAutomaticIndexes(table, indexes); !finalized.has_value()) {
    return finalized;
  }

  input_.tables.push_back(std::move(table));
  table_lookup_.emplace(FoldName(*table_name), table_id);
  for (CatalogIndexInput& index : indexes) {
    if (auto appended = AppendIndex(std::move(index)); !appended.has_value()) {
      return appended;
    }
  }
  return {};
}

Status CatalogLoader::AppendIndex(CatalogIndexInput index) {
  const std::string folded = FoldName(index.name);
  if (index_lookup_.contains(folded)) {
    return std::unexpected(Error::Corruption("sqlite_schema contains a duplicate index name"));
  }
  const IndexId id{input_.indexes.size()};
  input_.indexes.push_back(std::move(index));
  index_lookup_.emplace(folded, id);
  return {};
}

const CatalogIndexInput* CatalogLoader::PrimaryIndex(TableId table) const {
  const auto found = std::ranges::find_if(input_.indexes, [table](const CatalogIndexInput& index) {
    return index.table == table && index.origin == IndexOrigin::PrimaryKey;
  });
  return found == input_.indexes.end() ? nullptr : &*found;
}

Status CatalogLoader::AppendSecondarySuffix(CatalogIndexInput& index,
                                            const CatalogTableInput& table,
                                            bool preserve_primary_order) const {
  if (!table.without_rowid) {
    index.terms.push_back(CatalogIndexTerm{
        .target = RowIdIndexTerm{},
        .collation_name = "BINARY",
        .order = SortOrder::Ascending,
    });
    return {};
  }
  const CatalogIndexInput* primary = PrimaryIndex(index.table);
  if (primary == nullptr) {
    return std::unexpected(Error::Corruption("WITHOUT ROWID secondary index has no primary index"));
  }
  for (std::size_t term = 0; term < primary->key_term_count; ++term) {
    CatalogIndexTerm suffix = primary->terms[term];
    if (std::ranges::any_of(
            std::span<const CatalogIndexTerm>{index.terms}.first(index.key_term_count),
            [&](const CatalogIndexTerm& existing) {
              return SameIndexIdentity(existing, suffix);
            })) {
      continue;
    }
    if (!preserve_primary_order) {
      suffix.order = SortOrder::Ascending;
    }
    index.terms.push_back(std::move(suffix));
  }
  return {};
}

Status CatalogLoader::BuildExplicitIndex(const SchemaRow& row, SchemaDefinitionId definition,
                                         const SyntaxTree& tree,
                                         const CreateIndexStatement& statement) {
  auto index_name = UnqualifiedName(tree, statement.name);
  if (!index_name.has_value()) {
    return std::unexpected(std::move(index_name.error()));
  }
  auto table_name = UnqualifiedName(tree, statement.table);
  if (!table_name.has_value()) {
    return std::unexpected(std::move(table_name.error()));
  }
  if (!row.table_name.has_value()) {
    return std::unexpected(Error::Corruption("index schema row is missing its owning table name"));
  }
  if (!EqualsAsciiCaseInsensitive(*index_name, row.name) ||
      !EqualsAsciiCaseInsensitive(*table_name, row.table_name.value())) {
    return std::unexpected(Error::Corruption("CREATE INDEX identity disagrees with sqlite_schema"));
  }
  const auto found_table = table_lookup_.find(FoldName(*table_name));
  if (found_table == table_lookup_.end()) {
    return std::unexpected(Error::Corruption("CREATE INDEX refers to an unknown table"));
  }
  auto root_valid = ValidateRoot(row.root_page);
  if (!root_valid.has_value()) {
    return root_valid;
  }
  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return consumed;
  }

  const TableId table_id = found_table->second;
  const CatalogTableInput& table = input_.tables[table_id.value];
  std::unordered_map<std::string, ColumnId> columns;
  columns.reserve(table.columns.size());
  for (std::size_t column = 0; column < table.columns.size(); ++column) {
    columns.emplace(FoldName(table.columns[column].name), ColumnId{column});
  }

  CatalogIndexInput index{
      .definition = definition,
      .name = *index_name,
      .table = table_id,
      .root_page = RootPageId{row.root_page},
      .database_index = current_db_index_,
      .schema_name = current_schema_name_,
      .origin = IndexOrigin::CreateIndex,
      .unique = statement.unique,
      .conflict_action = statement.unique ? std::optional{ConflictAction::Default} : std::nullopt,
  };
  index.terms.reserve(statement.terms.size() + 2U);
  for (const IndexedTerm& term : statement.terms) {
    auto resolved = ResolveIndexedTerm(tree, term, SchemaExpressionContext::Index, definition,
                                       table, columns, false);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    index.terms.push_back(std::move(*resolved));
  }
  index.key_term_count = index.terms.size();
  if (statement.where.has_value()) {
    auto valid = ValidateExpression(tree, *statement.where, SchemaExpressionContext::PartialIndex,
                                    columns, !table.without_rowid, table.name);
    if (!valid.has_value()) {
      return valid;
    }
    index.partial_predicate =
        SchemaExpression{.definition = definition, .expression = *statement.where};
  }
  auto suffix = AppendSecondarySuffix(index, table, true);
  if (!suffix.has_value()) {
    return suffix;
  }
  return AppendIndex(std::move(index));
}

Status CatalogLoader::AttachAutomaticIndexRoot(const SchemaRow& row) {
  const auto found = index_lookup_.find(FoldName(row.name));
  if (found == index_lookup_.end()) {
    return std::unexpected(Error::Corruption("blank sqlite_schema row names no automatic index"));
  }
  CatalogIndexInput& index = input_.indexes[found->second.value];
  if (index.origin == IndexOrigin::CreateIndex) {
    return std::unexpected(
        Error::Corruption("blank sqlite_schema row refers to an explicit index"));
  }
  auto valid = ValidateRoot(row.root_page);
  if (!valid.has_value()) {
    return valid;
  }
  index.root_page = RootPageId{row.root_page};
  return {};
}

void CatalogLoader::ApplyDecodedStatistics(IndexStatistics& statistics,
                                           const ParsedStat1& decoded) const {
  statistics.has_stat1 = true;
  if (statistics.rows_per_prefix.size() < decoded.values.size()) {
    statistics.rows_per_prefix.resize(decoded.values.size());
  }
  std::ranges::copy(decoded.values, statistics.rows_per_prefix.begin());
  statistics.unordered = decoded.unordered;
  statistics.no_skip_scan = decoded.no_skip_scan;
  if (decoded.average_row_size.has_value()) {
    statistics.average_row_size = decoded.average_row_size;
  }
}

void CatalogLoader::ApplyDecodedStatistics(TableStatistics& statistics,
                                           const ParsedStat1& decoded) const {
  statistics.has_stat1 = true;
  if (!decoded.values.empty()) {
    statistics.estimated_rows = decoded.values.front();
  }
  if (decoded.average_row_size.has_value()) {
    statistics.average_row_size = decoded.average_row_size;
  }
}

Status CatalogLoader::ApplyStat1Row(std::optional<std::string> table_name,
                                    std::optional<std::string> index_name,
                                    std::optional<std::string> stat) {
  if (!table_name.has_value() || !stat.has_value()) {
    return {};
  }
  const auto found_table = table_lookup_.find(FoldName(*table_name));
  if (found_table == table_lookup_.end()) {
    return {};
  }
  const TableId table_id = found_table->second;
  CatalogTableInput& table = input_.tables[table_id.value];

  std::optional<IndexId> target_index;
  if (index_name.has_value()) {
    if (CatalogNamesEqual(*index_name, *table_name)) {
      const CatalogIndexInput* primary = PrimaryIndex(table_id);
      if (primary != nullptr) {
        target_index = IndexId{static_cast<std::size_t>(primary - input_.indexes.data())};
      }
    } else {
      const auto found_index = index_lookup_.find(FoldName(*index_name));
      if (found_index != index_lookup_.end()) {
        target_index = found_index->second;
      }
    }
  }

  if (!target_index.has_value()) {
    const ParsedStat1 decoded = DecodeStat1(*stat, 1U);
    ApplyDecodedStatistics(table.statistics, decoded);
    return {};
  }

  CatalogIndexInput& index = input_.indexes[target_index->value];
  const ParsedStat1 decoded = DecodeStat1(*stat, index.key_term_count + 1U);
  ApplyDecodedStatistics(index.statistics, decoded);
  if (!index.partial_predicate.has_value()) {
    table.statistics.has_stat1 = true;
    table.statistics.estimated_rows = index.statistics.rows_per_prefix.empty()
                                          ? std::nullopt
                                          : std::optional{index.statistics.rows_per_prefix.front()};
  }
  return {};
}

Status CatalogLoader::LoadStatistics() {
  const auto found = table_lookup_.find(FoldName("sqlite_stat1"));
  if (found == table_lookup_.end()) {
    return {};
  }
  const CatalogTableInput& stat_table = input_.tables[found->second.value];
  if (stat_table.without_rowid) {
    return std::unexpected(Error::Protocol("WITHOUT ROWID sqlite_stat1 tables are not supported"));
  }
  std::array<std::size_t, 3> selected_columns{};
  std::array<bool, 3> column_selected{};
  constexpr std::array<std::string_view, 3> kNames{"tbl", "idx", "stat"};
  for (std::size_t column = 0; column < stat_table.columns.size(); ++column) {
    for (std::size_t selected = 0; selected < kNames.size(); ++selected) {
      if (CatalogNamesEqual(stat_table.columns[column].name, kNames[selected])) {
        selected_columns[selected] = column;
        column_selected[selected] = true;
      }
    }
  }
  if (std::ranges::any_of(column_selected, [](bool selected) { return !selected; })) {
    return std::unexpected(Error::Corruption("sqlite_stat1 is missing a required column"));
  }
  auto opened = TableBtreeCursor::Open(*database_, PageNumber{stat_table.root_page.value});
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  TableBtreeCursor cursor = std::move(*opened);
  auto positioned = cursor.First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  while (*positioned) {
    auto payload = cursor.CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto fields = DecodeStat1Fields(*payload, record_options_, selected_columns);
    if (!fields.has_value()) {
      return std::unexpected(std::move(fields.error()));
    }
    auto applied =
        ApplyStat1Row(std::move((*fields)[0]), std::move((*fields)[1]), std::move((*fields)[2]));
    if (!applied.has_value()) {
      return applied;
    }
    positioned = cursor.Next();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
  }
  return {};
}

}  // namespace modern_sqlite::catalog_loader_detail
