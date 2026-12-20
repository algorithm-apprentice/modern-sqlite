#ifndef MODERN_SQLITE_TESTS_UNIT_OPTIMIZER_PHYSICAL_PLAN_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_OPTIMIZER_PHYSICAL_PLAN_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::physical_plan_test_support {

static_assert(!std::is_copy_constructible_v<PhysicalPlan>);
static_assert(!std::is_copy_assignable_v<PhysicalPlan>);
static_assert(std::is_nothrow_move_constructible_v<PhysicalPlan>);
static_assert(std::is_nothrow_move_assignable_v<PhysicalPlan>);
static_assert(!std::is_copy_constructible_v<PhysicalMutationPlan>);
static_assert(std::is_nothrow_move_constructible_v<PhysicalMutationPlan>);
static_assert(!std::is_copy_constructible_v<PhysicalStatementPlan>);
static_assert(std::is_nothrow_move_constructible_v<PhysicalStatementPlan>);
static_assert(!std::is_convertible_v<PhysicalNodeId, LogicalNodeId>);
static_assert(!std::is_convertible_v<LogicalNodeId, PhysicalNodeId>);
static_assert(!std::is_convertible_v<PhysicalNodeId, BoundExpressionId>);

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql);
[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column);
[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column, std::string collation,
                                          SortOrder order = SortOrder::Ascending);
[[nodiscard]] CatalogIndexTerm RowIdTerm();
[[nodiscard]] CatalogSnapshotPtr TestCatalog(std::string item_name = "Items",
                                             std::uint64_t item_rows = 100);
[[nodiscard]] CatalogSnapshotPtr IndexedMutationCatalog(
    std::optional<std::uint64_t> estimated_rows = std::nullopt);
[[nodiscard]] CatalogSnapshotPtr IndexedCatalog();
[[nodiscard]] Result<SqlValue> ReturnOne(const ScalarFunctionContext&, std::span<const SqlValue>);
[[nodiscard]] BindEnvironment TestEnvironment();
class ReverseCollation final : public Collation {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return "REVERSE"; }

  [[nodiscard]] std::weak_ordering Compare(Utf8View left, Utf8View right) const noexcept override {
    const std::weak_ordering order = BinaryCollation().Compare(left, right);
    if (order == std::weak_ordering::less) {
      return std::weak_ordering::greater;
    }
    if (order == std::weak_ordering::greater) {
      return std::weak_ordering::less;
    }
    return std::weak_ordering::equivalent;
  }
};

[[nodiscard]] BindEnvironment CustomCollationEnvironment();
[[nodiscard]] CatalogSnapshotPtr CustomCollationCatalog();
[[nodiscard]] BoundSelect BindOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                      BindEnvironment environment = BindEnvironment::Core());
[[nodiscard]] PhysicalPlan OptimizeOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment = BindEnvironment::Core(),
                                           OptimizerOptions options = {});
[[nodiscard]] const PhysicalAggregateNode& AggregateNode(const PhysicalPlan& plan);
[[nodiscard]] const PhysicalSortNode& SortNode(const PhysicalPlan& plan);
[[nodiscard]] const PhysicalAdvancedOrderNode& AdvancedOrderNode(const PhysicalPlan& plan);
[[nodiscard]] PhysicalStatementPlan OptimizeStatementOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core(), OptimizerOptions options = {});
[[nodiscard]] std::string QuoteSqlIdentifier(std::string_view name);

}  // namespace modern_sqlite::physical_plan_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_OPTIMIZER_PHYSICAL_PLAN_TEST_SUPPORT_HPP
