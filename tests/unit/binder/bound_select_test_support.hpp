#ifndef MODERN_SQLITE_TESTS_UNIT_BINDER_BOUND_SELECT_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_BINDER_BOUND_SELECT_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::binder_test_support {

static_assert(!std::is_copy_constructible_v<BoundSelect>);
static_assert(!std::is_copy_assignable_v<BoundSelect>);
static_assert(std::is_nothrow_move_constructible_v<BoundSelect>);
static_assert(std::is_nothrow_move_assignable_v<BoundSelect>);
static_assert(!std::is_copy_constructible_v<BoundInsert>);
static_assert(!std::is_copy_assignable_v<BoundInsert>);
static_assert(std::is_nothrow_move_constructible_v<BoundInsert>);
static_assert(std::is_nothrow_move_assignable_v<BoundInsert>);
static_assert(!std::is_copy_constructible_v<BoundUpdate>);
static_assert(!std::is_copy_constructible_v<BoundDelete>);
static_assert(!std::is_copy_constructible_v<BoundCreateTable>);
static_assert(!std::is_copy_constructible_v<BoundCreateIndex>);
static_assert(!std::is_copy_constructible_v<BoundAnalyze>);
static_assert(!std::is_copy_constructible_v<BoundStatement>);
static_assert(std::is_nothrow_move_constructible_v<BoundStatement>);
static_assert(std::is_nothrow_move_assignable_v<BoundStatement>);

extern const BindEnvironment kStaticInitializationEnvironment;

static_assert(!std::is_convertible_v<BoundSourceId, BoundSourceColumnId>);
static_assert(!std::is_convertible_v<BoundSourceColumnId, BoundSourceId>);
static_assert(!std::is_convertible_v<BoundQueryId, BoundSourceId>);
static_assert(!std::is_convertible_v<BoundQueryId, BoundExpressionId>);
[[nodiscard]] SourceSpan Span(std::size_t begin, std::size_t end);
[[nodiscard]] SyntaxTree ParseTree(std::string_view sql);
[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column, std::string collation = "BINARY");
[[nodiscard]] CatalogSnapshotPtr TestCatalog();
[[nodiscard]] CatalogSnapshotPtr CollatedRowIdCatalog();
[[nodiscard]] ExpressionId ColumnDefaultExpression(const SyntaxTree& tree,
                                                   std::size_t column_index);
[[nodiscard]] std::string_view CreateDefaultText(const BoundCreateTable& table, ColumnId column);
[[nodiscard]] CatalogSnapshotPtr DefaultOwnerCatalog(
    SyntaxTree definition, std::vector<std::shared_ptr<const SqlValue>> extracted_values);
[[nodiscard]] CatalogSnapshotPtr MutationCatalog();
[[nodiscard]] BoundSelect BindOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                      BindEnvironment environment = BindEnvironment::Core(),
                                      BindOptions options = {});
[[nodiscard]] BoundStatement BindStatementOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core(), BindOptions options = {});
void ExpectStatementBindError(std::string_view sql, const CatalogSnapshotPtr& catalog,
                              BindErrorCode code, ErrorCode base_code,
                              std::string_view detail_fragment);
void ExpectBindError(std::string_view sql, const CatalogSnapshotPtr& catalog, BindErrorCode code,
                     std::string_view detail, BindEnvironment environment = BindEnvironment::Core(),
                     BindOptions options = {});
void ExpectPreparationError(std::string_view sql, const CatalogSnapshotPtr& catalog,
                            BindErrorCode code, std::string_view detail, bool schema_check,
                            BindOptions options = {});
[[nodiscard]] const BoundExpression& ResultExpression(const BoundSelect& select, std::size_t index);
template <typename T>
[[nodiscard]] T RequiredOptional(std::optional<T> value) {
  if (!value.has_value()) {
    throw std::runtime_error{"binder test expected an optional value"};
  }
  return std::move(*value);
}

template <typename Tag>
[[nodiscard]] BoundId<Tag> RequiredOptional(CompactOptionalBoundId<Tag> value) {
  if (!value.has_value()) {
    throw std::runtime_error{"binder test expected an optional value"};
  }
  return *value;
}

[[nodiscard]] std::string_view CollationName(const BoundSelect& select, BoundCollationId id);
[[nodiscard]] std::string_view FunctionName(const BoundSelect& select, BoundFunctionId id);
[[nodiscard]] Result<SqlValue> StubScalar(const ScalarFunctionContext&, std::span<const SqlValue>);
[[nodiscard]] std::string DeepInspectionExpression(std::string_view leaf);

}  // namespace modern_sqlite::binder_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_BINDER_BOUND_SELECT_TEST_SUPPORT_HPP
