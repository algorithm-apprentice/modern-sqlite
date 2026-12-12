#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "tests/support/aligned_allocation.hpp"
#include "tests/support/compiler_allocation_fault.hpp"

// Keep allocation-failure diagnostics independent of the C++ allocator under test.
// NOLINTBEGIN(modernize-use-std-print)

namespace {

namespace allocation_fault = modern_sqlite::test_support::compiler_allocation_fault;

using allocation_fault::Allocate;
using allocation_fault::AllocateAligned;
using allocation_fault::allocation_index;
using allocation_fault::allocation_tracking_active;
using allocation_fault::failing_allocation;
using allocation_fault::inject_failure;
using allocation_fault::registered_allocation_thread;
using allocation_fault::unregistered_allocation;

[[nodiscard]] modern_sqlite::SyntaxTree ParseTree(std::string_view sql) {
  modern_sqlite::ParseResult parsed = modern_sqlite::ParseOne(modern_sqlite::Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    throw std::runtime_error{"failed to parse plan lowering OOM fixture"};
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] modern_sqlite::CatalogSnapshotPtr TestCatalog(bool indexed = false) {
  using namespace modern_sqlite;
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  input.definitions.push_back(
      ParseTree(indexed ? "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Payload BLOB)"
                        : "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)"));
  if (indexed) {
    input.definitions.push_back(ParseTree("CREATE INDEX items_name ON Items(Name)"));
  }
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Name",
                  .declared_type = "TEXT",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  if (indexed) {
    input.tables.back().columns.push_back(CatalogColumnInput{
        .name = "Payload",
        .declared_type = "BLOB",
    });
  }
  if (indexed) {
    input.indexes.push_back(CatalogIndexInput{
        .definition = SchemaDefinitionId{1},
        .name = "items_name",
        .table = TableId{0},
        .root_page = RootPageId{3},
        .origin = IndexOrigin::CreateIndex,
        .key_term_count = 1,
        .terms =
            {
                CatalogIndexTerm{
                    .target = ColumnId{1},
                    .collation_name = "BINARY",
                    .order = SortOrder::Ascending,
                },
                CatalogIndexTerm{
                    .target = RowIdIndexTerm{},
                    .collation_name = "BINARY",
                    .order = SortOrder::Ascending,
                },
            },
    });
  }
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{"failed to create lowering OOM catalog"};
  }
  return *std::move(created);
}

[[nodiscard]] modern_sqlite::Result<modern_sqlite::SqlValue> ReturnOne(
    const modern_sqlite::ScalarFunctionContext&, std::span<const modern_sqlite::SqlValue>) {
  return modern_sqlite::SqlValue::Integer(1);
}

[[nodiscard]] modern_sqlite::BindEnvironment TestEnvironment() {
  using namespace modern_sqlite;
  static const std::array<ScalarFunction, 1> functions{{
      ScalarFunction{"stable_guard", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnOne},
  }};
  static const FunctionRegistry registry{functions};
  static const std::array<const Collation*, 1> collations{
      &BinaryCollation(),
  };
  return BindEnvironment{registry, collations, 1};
}

[[nodiscard]] modern_sqlite::PhysicalPlan PhysicalFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindSelectResult bound =
      BindSelectStatement(ParseTree("SELECT Name, ?, id+1 FROM Items "
                                    "WHERE stable_guard(?)=1 AND Name<>? LIMIT ? OFFSET ?"),
                          catalog, TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind lowering OOM fixture"};
  }
  BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan lowering OOM fixture"};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical));
  if (!physical.has_value()) {
    throw std::runtime_error{"failed to optimize lowering OOM fixture"};
  }
  return std::move(*physical);
}

[[nodiscard]] modern_sqlite::PhysicalPlan DistinctFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog, std::string_view sql,
    modern_sqlite::OptimizerOptions options = {}) {
  using namespace modern_sqlite;
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind DISTINCT lowering OOM fixture"};
  }
  BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan DISTINCT lowering OOM fixture"};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical), options);
  if (!physical.has_value()) {
    throw std::runtime_error{"failed to optimize DISTINCT lowering OOM fixture"};
  }
  return std::move(*physical);
}

[[nodiscard]] modern_sqlite::PhysicalPlan AggregateFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog, std::string_view sql,
    modern_sqlite::OptimizerOptions options = {}) {
  using namespace modern_sqlite;
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog);
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind aggregate lowering OOM fixture"};
  }
  BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan aggregate lowering OOM fixture"};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical), options);
  if (!physical.has_value()) {
    throw std::runtime_error{"failed to optimize aggregate lowering OOM fixture"};
  }
  return std::move(*physical);
}

[[nodiscard]] modern_sqlite::PhysicalPlan PhysicalIndexFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog,
    std::string_view sql = "SELECT id, Name FROM Items WHERE Name=?1") {
  using namespace modern_sqlite;
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog);
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind covering index lowering OOM fixture"};
  }
  BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan covering index lowering OOM fixture"};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical));
  if (!physical.has_value() || physical->selected_candidate() == nullptr ||
      physical->selected_candidate()->kind != PhysicalAccessKind::IndexScan) {
    throw std::runtime_error{"failed to optimize covering index lowering OOM fixture"};
  }
  return std::move(*physical);
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan MutationFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog,
    std::string_view sql =
        "INSERT INTO Items(Name,id) VALUES(coalesce(?1,'fallback'),stable_guard(?2))",
    modern_sqlite::BindEnvironment environment = TestEnvironment()) {
  using namespace modern_sqlite;
  BindStatementResult bound = BindStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan mutation lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize mutation lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan DeleteFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindStatementResult bound =
      BindStatement(ParseTree("DELETE FROM Items WHERE stable_guard(?1)=1 AND Name<>?2"), catalog,
                    TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind DELETE lowering OOM fixture"};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan DELETE lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize DELETE lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan UpdateFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindStatementResult bound =
      BindStatement(ParseTree("UPDATE Items SET id=id+10, Name=coalesce(?1,Name) "
                              "WHERE stable_guard(?2)=1 AND Name<>?3"),
                    catalog, TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind UPDATE lowering OOM fixture"};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan UPDATE lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize UPDATE lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan StableUpdateFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindStatementResult bound = BindStatement(ParseTree("UPDATE Items SET Name=coalesce(?1,Name) "
                                                      "WHERE stable_guard(?2)=1 AND Name<>?3"),
                                            catalog, TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind stable UPDATE lowering OOM fixture"};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan stable UPDATE lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize stable UPDATE lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan CreateFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindStatementResult bound = BindStatement(
      ParseTree("CREATE TABLE NewTable(id INTEGER PRIMARY KEY, Name TEXT DEFAULT 'seed')"), catalog,
      TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind CREATE TABLE lowering OOM fixture"};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan CREATE TABLE lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize CREATE TABLE lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan CreateIndexFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindStatementResult bound =
      BindStatement(ParseTree("CREATE UNIQUE INDEX items_name ON Items(Name COLLATE BINARY DESC)"),
                    catalog, TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind CREATE INDEX lowering OOM fixture"};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan CREATE INDEX lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize CREATE INDEX lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] modern_sqlite::PhysicalMutationPlan AnalyzeFixture(
    const modern_sqlite::CatalogSnapshotPtr& catalog) {
  using namespace modern_sqlite;
  BindStatementResult bound =
      BindStatement(ParseTree("ANALYZE items_name"), catalog, TestEnvironment());
  if (!bound.has_value()) {
    throw std::runtime_error{"failed to bind ANALYZE lowering OOM fixture"};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{"failed to plan ANALYZE lowering OOM fixture"};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value() || !std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"failed to optimize ANALYZE lowering OOM fixture"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] bool VerifyAllocationThreadDomains() {
  return allocation_fault::VerifyThreadDomains();
}

struct CaseWork {
  std::size_t allocations = 0;
  std::size_t prefixes = 0;
  std::size_t recoveries = 0;
  std::size_t maximum_allocations = 0;
  bool require_lookup = false;
};

[[nodiscard]] bool VerifyOomPlan(const auto& plan, CaseWork& work, std::size_t maximum_allocations,
                                 bool require_lookup, bool expect_literal_failure) {
  const auto matches_expected = [expect_literal_failure](
                                    const modern_sqlite::LowerPlanResult& result) {
    if (!expect_literal_failure) {
      return result.has_value();
    }
    if (result.has_value()) {
      return false;
    }
    const auto* cause = result.error().bind_error();
    return result.error().code == modern_sqlite::PlanLoweringErrorCode::LiteralMaterialization &&
           cause != nullptr && cause->code == modern_sqlite::BindErrorCode::InvalidLiteral &&
           cause->value_requirement;
  };
  allocation_index.store(0, std::memory_order_relaxed);
  const modern_sqlite::LowerPlanResult baseline = modern_sqlite::LowerPlan(plan);
  if (!matches_expected(baseline)) {
    std::fprintf(stderr, "lowering OOM baseline differs: expected=%s actual=%s\n",
                 expect_literal_failure ? "literal failure" : "program",
                 baseline.has_value() ? "program" : baseline.error().detail.c_str());
    return false;
  }
  if (require_lookup &&
      (!baseline.has_value() ||
       (baseline->hash_joins().empty() &&
        !std::ranges::any_of(
            baseline->relations(), [](const modern_sqlite::OrderingRecordDescriptor& relation) {
              return relation.relation_purpose == modern_sqlite::RelationPurpose::Lookup;
            })))) {
    std::fprintf(stderr, "lowering OOM required lookup relation was not published\n");
    return false;
  }
  const std::size_t allocation_count = allocation_index.load(std::memory_order_relaxed);
  if (allocation_count == 0U || allocation_count > maximum_allocations) {
    std::fprintf(stderr, "lowering OOM baseline allocations=%zu limit=%zu\n", allocation_count,
                 maximum_allocations);
    return false;
  }
  work.allocations = allocation_count;
  work.maximum_allocations = maximum_allocations;
  work.require_lookup = require_lookup;

  for (std::size_t failure = 0; failure < allocation_count; ++failure) {
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = failure;
    inject_failure = true;
    bool threw = false;
    try {
      [[maybe_unused]] const modern_sqlite::LowerPlanResult unexpected =
          modern_sqlite::LowerPlan(plan);
    } catch (const std::bad_alloc&) {
      threw = true;
    }
    inject_failure = false;
    if (!threw) {
      std::fprintf(stderr, "lowering OOM allocation prefix=%zu/%zu did not throw\n", failure,
                   allocation_count);
      return false;
    }
    ++work.prefixes;
  }

  const bool recovered = matches_expected(modern_sqlite::LowerPlan(plan));
  work.recoveries = recovered ? 1U : 0U;
  return recovered;
}

}  // namespace

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}

int main(int argc, char* argv[]) try {
  using namespace modern_sqlite;
  allocation_fault::owner_name = "lowering";
  registered_allocation_thread = true;
  allocation_tracking_active.store(true, std::memory_order_relaxed);
  if (argc == 2 && std::string_view{argv[1]} == "--verify-thread-domains") {
    return VerifyAllocationThreadDomains() ? 0 : 1;
  }
  if (argc != 1) {
    std::fprintf(stderr, "lowering OOM unexpected command-line arguments\n");
    return 1;
  }
  const CatalogSnapshotPtr catalog = TestCatalog();
  const CatalogSnapshotPtr indexed_catalog = TestCatalog(true);
  const PhysicalPlan physical = PhysicalFixture(catalog);
  const PhysicalPlan index = PhysicalIndexFixture(indexed_catalog);
  const PhysicalPlan noncovering_index =
      PhysicalIndexFixture(indexed_catalog, "SELECT Payload FROM Items WHERE Name=?1");
  const PhysicalPlan ordered_index = PhysicalIndexFixture(
      indexed_catalog, "SELECT Payload, Name FROM Items WHERE Name=?1 ORDER BY id DESC");
  const PhysicalPlan ordered_limit_index = PhysicalIndexFixture(
      indexed_catalog,
      "SELECT Payload, Name FROM Items WHERE Name=?1 ORDER BY id DESC LIMIT ?2 OFFSET ?3");
  const std::array<PhysicalPlan, 35> aggregate_plans{
      AggregateFixture(catalog, "SELECT count(),sum(id) FROM Items WHERE Name<>?1"),
      AggregateFixture(catalog,
                       "SELECT EXISTS(SELECT o.id AS x,sum(o.id)+0 "
                       "UNION ALL SELECT 0,1 ORDER BY sum(x)+0) FROM Items o"),
      AggregateFixture(catalog, "SELECT sum((SELECT 1)) AS x FROM Items ORDER BY x"),
      AggregateFixture(catalog,
                       "SELECT sum((SELECT 1)) AS x FROM Items "
                       "HAVING sum((SELECT 2))>0 "
                       "UNION ALL SELECT 0 ORDER BY x"),
      AggregateFixture(catalog, "SELECT (SELECT sum(o.id)) FROM Items o"),
      AggregateFixture(catalog,
                       "SELECT (VALUES(8),(sum((SELECT o.id+?1)))) AS v FROM Items o ORDER BY v"),
      AggregateFixture(catalog,
                       "SELECT sum((SELECT 1)) AS x FROM Items "
                       "HAVING (SELECT x)>0 ORDER BY (SELECT x)"),
      AggregateFixture(catalog, "SELECT EXISTS(SELECT 1 ORDER BY sum(o.id)) FROM Items o"),
      AggregateFixture(catalog,
                       "SELECT ("
                       "SELECT sum((SELECT 1)+0*o.id)+sum((SELECT 1)+0*i.id) AS x "
                       "FROM Items i UNION ALL SELECT 0 ORDER BY x"
                       ") FROM Items o"),
      AggregateFixture(catalog, "SELECT max(id) FROM Items"),
      AggregateFixture(indexed_catalog, "SELECT min(Name) FROM Items"),
      AggregateFixture(indexed_catalog, "SELECT (SELECT min(Name) FROM Items WHERE Name IS ?1)"),
      AggregateFixture(catalog, "SELECT (SELECT max(id) FROM Items WHERE id>?1 AND id<?2)"),
      AggregateFixture(indexed_catalog, "SELECT min(Name) FROM Items WHERE Payload=?1"),
      AggregateFixture(indexed_catalog, "SELECT Payload,min(Name) FROM Items"),
      AggregateFixture(indexed_catalog,
                       "SELECT Name,count(),min(id) FROM Items "
                       "GROUP BY Name ORDER BY Name LIMIT ?1 OFFSET ?2"),
      AggregateFixture(catalog,
                       "SELECT Name||'',count(),min(id) FROM Items "
                       "GROUP BY Name||'' ORDER BY count() DESC LIMIT ?1"),
      AggregateFixture(catalog,
                       "SELECT count(DISTINCT Name) FILTER (WHERE id>?1),"
                       "group_concat(Name ORDER BY id DESC) FROM Items"),
      AggregateFixture(catalog,
                       "SELECT Name||'',group_concat(DISTINCT Name ORDER BY Name) "
                       "FROM Items GROUP BY Name||''"),
      AggregateFixture(catalog,
                       "SELECT Name||'',group_concat(DISTINCT Name ORDER BY id),"
                       "count(DISTINCT id) FILTER (WHERE id>?1) "
                       "FROM Items GROUP BY Name||'' ORDER BY 1"),
      AggregateFixture(catalog, "SELECT DISTINCT count() FROM Items GROUP BY Name ORDER BY 1"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items UNION ALL SELECT sum(id) FROM Items ORDER BY 1"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items GROUP BY Name "
                       "UNION SELECT count() FROM Items LIMIT 1"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items UNION ALL SELECT sum(id) FROM Items "
                       "LIMIT ?1 OFFSET ?2"),
      AggregateFixture(catalog,
                       "SELECT 7 WHERE "
                       "((SELECT abs(-9223372036854775808)) COLLATE BINARY) OR abs(1)"),
      AggregateFixture(catalog,
                       "SELECT (SELECT 1) AS q FROM Items WHERE +q OR id LIMIT 1 OFFSET 1"),
      AggregateFixture(catalog, "SELECT 7 WHERE (SELECT abs(-9223372036854775808)) IN (?1)"),
      AggregateFixture(catalog,
                       "SELECT id FROM Items GROUP BY id "
                       "HAVING (SELECT abs(-9223372036854775808)) AND count() AND count()=0"),
      AggregateFixture(catalog,
                       "SELECT id,(SELECT abs(-9223372036854775808)) AS q FROM Items GROUP BY id "
                       "HAVING q AND count() AND count()=0"),
      AggregateFixture(catalog, "SELECT (SELECT ?1) OR ?2"),
      AggregateFixture(catalog, "SELECT ?1 AND (SELECT ?2)"),
      AggregateFixture(catalog, "SELECT (SELECT ?1) OR (SELECT ?2)"),
      AggregateFixture(catalog, "SELECT NULL AND (SELECT ?1)"),
      AggregateFixture(catalog, "SELECT abs(?1 IN (1,2,3))+abs(?2) FROM Items GROUP BY id%2"),
      AggregateFixture(catalog,
                       "SELECT (SELECT abs(?1) FROM Items i GROUP BY i.id%2 "
                       "HAVING max(i.id)>o.id UNION ALL SELECT abs(99) FROM Items j "
                       "GROUP BY j.id%2) FROM Items o GROUP BY o.id%2"),
  };
  const PhysicalPlan distinct =
      DistinctFixture(catalog, "SELECT DISTINCT Name, stable_guard(?) FROM Items LIMIT ?");
  const PhysicalPlan ordered_distinct = DistinctFixture(
      catalog, "SELECT DISTINCT Name FROM Items ORDER BY stable_guard(?) LIMIT ? OFFSET ?");
  const PhysicalPlan values_union =
      DistinctFixture(catalog, "VALUES(?1,?2),(?3,?4) UNION ALL SELECT ?5,?6 LIMIT ?7 OFFSET ?8");
  const PhysicalPlan table_union =
      DistinctFixture(catalog, "SELECT Name FROM Items UNION ALL SELECT 'tail' LIMIT ? OFFSET ?");
  const PhysicalPlan distinct_union =
      DistinctFixture(catalog, "SELECT DISTINCT Name FROM Items UNION ALL SELECT 'tail' LIMIT ?");
  const std::array<PhysicalPlan, 5> set_plans{
      DistinctFixture(catalog, "SELECT Name FROM Items UNION SELECT ?1"),
      DistinctFixture(catalog, "SELECT Name FROM Items EXCEPT SELECT ?1"),
      DistinctFixture(catalog, "SELECT Name FROM Items INTERSECT SELECT ?1"),
      DistinctFixture(catalog,
                      "VALUES(?1),(?2) UNION ALL SELECT ?3 EXCEPT SELECT ?4 UNION SELECT ?5"),
      DistinctFixture(catalog, "SELECT Name FROM Items UNION SELECT ?1 LIMIT 1"),
  };
  const std::array<PhysicalPlan, 13> ordered_compound_plans{
      DistinctFixture(catalog,
                      "VALUES(?1,?2),(?3,?4) UNION ALL SELECT ?5,?6 "
                      "ORDER BY \"*\".\"2-ROW VALUES CLAUSE\".column2,column1"),
      DistinctFixture(catalog,
                      "SELECT (VALUES(o.id),(8 IS 8),(?1) UNION ALL SELECT ?2 "
                      "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM Items o WHERE v"),
      DistinctFixture(catalog, "SELECT ?1,?2 UNION ALL SELECT ?3 AS x,?4 AS y ORDER BY y,x,y"),
      DistinctFixture(catalog,
                      "SELECT (SELECT ?1) AS x,(SELECT ?1)+0 "
                      "UNION ALL SELECT ?2 AS x,?2+0 ORDER BY x+0,1"),
      DistinctFixture(catalog,
                      "SELECT (SELECT ?1) AS x,(SELECT ?1)+0 "
                      "UNION ALL SELECT ?2 AS x,?2+0 ORDER BY x+0"),
      DistinctFixture(catalog,
                      "SELECT Name FROM Items UNION ALL SELECT ?1 ORDER BY 1 LIMIT ?2 OFFSET ?3"),
      DistinctFixture(catalog, "SELECT Name FROM Items UNION SELECT ?1 ORDER BY 1 LIMIT 1"),
      DistinctFixture(catalog,
                      "SELECT Name FROM Items EXCEPT SELECT ?1 INTERSECT SELECT ?2 ORDER BY 1"),
      DistinctFixture(catalog,
                      "SELECT Name FROM Items UNION SELECT ?1 "
                      "ORDER BY 1 COLLATE BINARY LIMIT ?2"),
      DistinctFixture(catalog,
                      "VALUES(?1,?2),(?3,?4) UNION ALL SELECT ?5,?6 ORDER BY 1 LIMIT ?7 OFFSET ?8"),
      DistinctFixture(catalog,
                      "SELECT (VALUES(stable_guard(7)),(8) "
                      "UNION ALL SELECT Items.id ORDER BY 1) AS v FROM Items WHERE v"),
      DistinctFixture(catalog,
                      "SELECT stable_guard(?1 IN (1,2,3)) FROM Items "
                      "UNION ALL SELECT stable_guard(?1 IN (1,2,3)) FROM Items ORDER BY 1"),
      DistinctFixture(catalog,
                      "SELECT (VALUES(o.id),(8 IS 8),(?1) "
                      "UNION ALL SELECT ?2 AS id ORDER BY id) AS v FROM Items o WHERE v"),
  };
  const std::array<PhysicalPlan, 38> joined_plans{
      DistinctFixture(catalog,
                      "SELECT a.id,b.id FROM Items a JOIN Items b ON a.id>?1 AND b.id=a.id"),
      DistinctFixture(catalog,
                      "SELECT a.id,b.Name FROM Items a CROSS JOIN Items b "
                      "WHERE a.id>?1 AND b.id>?2 LIMIT ?3 OFFSET ?4"),
      DistinctFixture(catalog, "SELECT DISTINCT b.Name FROM Items a,Items b ORDER BY 1"),
      DistinctFixture(catalog,
                      "SELECT a.Name FROM Items a CROSS JOIN Items b "
                      "UNION SELECT ?1 ORDER BY 1"),
      DistinctFixture(catalog,
                      "SELECT a.Name FROM Items a CROSS JOIN Items b "
                      "UNION SELECT ?1 LIMIT 1"),
      DistinctFixture(catalog,
                      "SELECT id,a.Name FROM Items a RIGHT JOIN Items b USING(id) "
                      "ORDER BY id LIMIT ?1"),
      AggregateFixture(catalog,
                       "SELECT b.id,count(a.id) FROM Items a RIGHT JOIN Items b ON a.id=b.id "
                       "RIGHT JOIN Items c ON b.id=c.id GROUP BY b.id ORDER BY b.id"),
      DistinctFixture(catalog,
                      "SELECT id,a.Name FROM Items a FULL JOIN Items b USING(id) "
                      "ORDER BY id LIMIT ?1"),
      AggregateFixture(catalog,
                       "SELECT b.id,count(a.id) FROM Items a FULL JOIN Items b ON 0 "
                       "FULL JOIN Items c ON b.id=c.id GROUP BY b.id ORDER BY b.id"),
      AggregateFixture(catalog,
                       "SELECT a.id,a._rowid_,b.id,b._rowid_,max(b.id-a.id) "
                       "FROM Items a CROSS JOIN Items b"),
      AggregateFixture(catalog,
                       "SELECT b.id,group_concat(a.Name ORDER BY a.id) "
                       "FROM Items a CROSS JOIN Items b GROUP BY b.id ORDER BY 1"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items a CROSS JOIN Items b "
                       "UNION SELECT count() FROM Items LIMIT 1"),
      DistinctFixture(catalog,
                      "SELECT a.Name,b.id FROM Items a LEFT JOIN Items b "
                      "ON b.id=a.id+1 WHERE b.id IS NULL OR a.id>?1 "
                      "ORDER BY a.Name LIMIT ?2"),
      AggregateFixture(catalog,
                       "SELECT a.id,count(b.id),group_concat(b.Name ORDER BY b.id) "
                       "FROM Items a LEFT JOIN Items b ON b.id=a.id+1 "
                       "GROUP BY a.id HAVING count()>?1 ORDER BY 1 LIMIT ?2"),
      DistinctFixture(catalog,
                      "SELECT id,b.Name FROM Items a LEFT JOIN Items b USING(id) "
                      "ORDER BY id LIMIT ?1"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items a NATURAL LEFT JOIN Items b "
                       "UNION SELECT ?1 LIMIT 1"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.Name=a.Name "
                      "JOIN Items c ON c.Name=b.Name ORDER BY a.id,b.id,c.id"),
      AggregateFixture(indexed_catalog,
                       "SELECT b.Name,count(a.id) FROM Items a FULL JOIN Items b "
                       "ON b.Name IS a.Name GROUP BY b.Name ORDER BY b.Name"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.id,c.id FROM Items a LEFT JOIN Items b ON b.Name=a.Name "
                      "FULL JOIN Items c ON c.Name=b.Name"),
      DistinctFixture(indexed_catalog,
                      "SELECT (SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name "
                      "ORDER BY b.id LIMIT 1)"),
      DistinctFixture(indexed_catalog,
                      "SELECT b.Payload FROM Items a JOIN Items b ON b.Name=a.Name"),
      AggregateFixture(indexed_catalog,
                       "SELECT count(b.Payload) FROM Items a FULL JOIN Items b "
                       "ON b.Name IS a.Name"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.Payload,c.Payload FROM Items a LEFT JOIN Items b "
                      "ON b.Name=a.Name FULL JOIN Items c ON c.Name=b.Name"),
      DistinctFixture(indexed_catalog,
                      "SELECT (SELECT b.Payload FROM Items a JOIN Items b ON b.Name=a.Name "
                      "LIMIT 1)"),
      DistinctFixture(indexed_catalog, "SELECT b.Name FROM Items a JOIN Items b ON b.Name>a.Name"),
      AggregateFixture(indexed_catalog,
                       "SELECT count(b.Payload) FROM Items a FULL JOIN Items b "
                       "ON b.Name>=a.Name AND b.Name<=?1"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.Payload,c.Payload FROM Items a LEFT JOIN Items b "
                      "ON b.Name<=a.Name FULL JOIN Items c ON c.Name>b.Name"),
      DistinctFixture(indexed_catalog,
                      "SELECT (SELECT b.Payload FROM Items a JOIN Items b ON b.Name<a.Name "
                      "LIMIT 1)"),
      DistinctFixture(catalog,
                      "SELECT a.id,b.id,(SELECT coalesce(a.id,b.id)),(SELECT a.Name),"
                      "(SELECT b.Name) FROM Items a FULL JOIN Items b "
                      "ON b.id=a.id+?3 AND a.id<=?1 AND b.id<=?2 "
                      "ORDER BY a.id IS NULL,a.id,b.id"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items a LEFT JOIN Items b "
                       "ON abs(-9223372036854775808) AND b.id=a.id+1000"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items a JOIN Items b "
                       "ON a.id<0 AND b.id=abs(a.id-a.id-9223372036854775807-1)"),
      AggregateFixture(catalog,
                       "SELECT count() FROM Items a JOIN Items x "
                       "ON abs(a.id-a.id-9223372036854775807-1) "
                       "RIGHT JOIN Items b ON x.id=b.id"),
      DistinctFixture(catalog,
                      "SELECT a.id,b.id,c.id FROM Items a CROSS JOIN Items b CROSS JOIN Items c "
                      "ORDER BY a.id DESC,b.id,c.id DESC LIMIT ?1"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.Payload FROM Items a CROSS JOIN Items b WHERE a.id=1 "
                      "AND b.Name>=?1 AND b.Name<=?2 ORDER BY b.Name DESC LIMIT 2"),
      DistinctFixture(indexed_catalog,
                      "SELECT Name,Payload FROM Items ORDER BY Name,id+0 LIMIT ?1 OFFSET ?2"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.Name FROM Items a CROSS JOIN Items b WHERE a.id=1 "
                      "ORDER BY b.Name,b.id+0 LIMIT ?1 OFFSET ?2"),
      DistinctFixture(catalog,
                      "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
                      "ORDER BY b.id DESC LIMIT ?1 OFFSET ?2"),
      DistinctFixture(catalog,
                      "SELECT a.id,b.Name FROM Items a FULL JOIN Items b "
                      "ON b.id>a.id AND b.id<=a.id+?1 ORDER BY b.id DESC LIMIT ?2"),
  };
  const PhysicalMutationPlan mutation = MutationFixture(catalog);
  const PhysicalMutationPlan indexed_insert = MutationFixture(indexed_catalog);
  const PhysicalMutationPlan deletion = DeleteFixture(catalog);
  const PhysicalMutationPlan indexed_deletion = DeleteFixture(indexed_catalog);
  const PhysicalMutationPlan update = UpdateFixture(catalog);
  const PhysicalMutationPlan indexed_update = UpdateFixture(indexed_catalog);
  const PhysicalMutationPlan stable_update = StableUpdateFixture(catalog);
  const PhysicalMutationPlan indexed_stable_update = StableUpdateFixture(indexed_catalog);
  const PhysicalMutationPlan create = CreateFixture(catalog);
  const PhysicalMutationPlan create_index = CreateIndexFixture(catalog);
  const PhysicalMutationPlan analyze = AnalyzeFixture(indexed_catalog);
  const std::array mutation_query_plans{
      MutationFixture(catalog, "INSERT INTO Items VALUES(?1,(SELECT Name FROM Items WHERE id=?2))"),
      MutationFixture(catalog, "INSERT INTO Items(Name,name) VALUES(?1,(SELECT 1,2))"),
      MutationFixture(catalog,
                      "UPDATE Items SET Name=(SELECT (SELECT q.Name) FROM Items q "
                      "ORDER BY q.id DESC) WHERE EXISTS(SELECT ?1)"),
      MutationFixture(catalog, "DELETE FROM Items WHERE Name=(SELECT min(Name) FROM Items)",
                      BindEnvironment::Core()),
      MutationFixture(catalog, "UPDATE Items SET id=id+1,Name=(SELECT abs(7)) WHERE ?1 AND NULL",
                      BindEnvironment::Core()),
      MutationFixture(catalog, "DELETE FROM Items WHERE NULL AND id=?1 AND abs(id)>0",
                      BindEnvironment::Core()),
  };
  constexpr OptimizerOptions kAutomaticOptions{.allow_file_backed_automatic_indexes = true};
  const std::array<PhysicalPlan, 7> automatic_plans{
      DistinctFixture(catalog,
                      "SELECT a.id,b.Name,c.Name FROM Items a JOIN Items b ON b.Name=a.Name "
                      "JOIN Items c ON c.Name=b.Name",
                      kAutomaticOptions),
      DistinctFixture(catalog,
                      "SELECT a.id,b.Name FROM Items a LEFT JOIN Items b ON b.Name IS a.Name "
                      "ORDER BY a.id,b.id LIMIT ?1 OFFSET ?2",
                      kAutomaticOptions),
      DistinctFixture(catalog,
                      "SELECT a.id,b.Name FROM Items a LEFT JOIN Items b "
                      "ON b.Name IS a.Name AND b.id>1",
                      kAutomaticOptions),
      DistinctFixture(catalog, "SELECT DISTINCT b.Name FROM Items a JOIN Items b ON b.Name=a.Name",
                      kAutomaticOptions),
      DistinctFixture(catalog,
                      "SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name "
                      "UNION SELECT ?1 ORDER BY 1",
                      kAutomaticOptions),
      DistinctFixture(catalog,
                      "SELECT (SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name "
                      "ORDER BY b.id LIMIT 1),"
                      "EXISTS(SELECT b.Name FROM Items a JOIN Items b ON b.Name IS a.Name)",
                      kAutomaticOptions),
      AggregateFixture(catalog,
                       "SELECT a.id,count(DISTINCT b.Name),group_concat(b.Name ORDER BY b.id) "
                       "FROM Items a LEFT JOIN Items b ON b.Name IS a.Name "
                       "GROUP BY a.id ORDER BY a.id",
                       kAutomaticOptions),
  };
  const std::array<PhysicalPlan, 8> correlated_plans{
      AggregateFixture(catalog,
                       "SELECT (SELECT (SELECT o.Name)),"
                       "EXISTS(SELECT 1 ORDER BY (SELECT o.Name)) FROM Items o"),
      AggregateFixture(catalog, "SELECT count(*),EXISTS(SELECT o.Name ORDER BY o.id) FROM Items o"),
      AggregateFixture(catalog,
                       "SELECT (SELECT group_concat(i.Name ORDER BY i.id) FROM Items i "
                       "WHERE i.id<=o.id GROUP BY i.Name ORDER BY 1 LIMIT ?1) AS x "
                       "FROM Items o WHERE x IS NOT NULL"),
      AggregateFixture(indexed_catalog,
                       "SELECT (SELECT i.Payload FROM Items i WHERE i.Name=o.Name) FROM Items o"),
      AggregateFixture(catalog,
                       "SELECT (SELECT b.Name||o.Name FROM Items a JOIN Items b ON b.Name=a.Name "
                       "WHERE a.id=o.id ORDER BY b.id LIMIT ?1) FROM Items o",
                       kAutomaticOptions),
      AggregateFixture(catalog, "SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0"),
      AggregateFixture(catalog,
                       "SELECT Name AS x FROM Items WHERE "
                       "EXISTS(SELECT x ORDER BY (SELECT x) LIMIT 1)"),
      AggregateFixture(catalog,
                       "SELECT Name AS x,count(*) FROM Items GROUP BY Name "
                       "HAVING (SELECT x) IS NOT NULL"),
  };
  const std::array<PhysicalPlan, 8> null_range_plans{
      PhysicalIndexFixture(indexed_catalog, "SELECT Name FROM Items WHERE Name<?1"),
      PhysicalIndexFixture(indexed_catalog, "SELECT Payload FROM Items WHERE Name<?1"),
      AggregateFixture(indexed_catalog, "SELECT count(*) FROM Items WHERE Name<?1"),
      AggregateFixture(indexed_catalog, "SELECT max(Name) FROM Items WHERE Name<?1"),
      AggregateFixture(indexed_catalog,
                       "SELECT Name,count(*) FROM Items WHERE Name<?1 GROUP BY Name"),
      DistinctFixture(indexed_catalog,
                      "SELECT (SELECT Payload FROM Items WHERE Name<?1),"
                      "EXISTS(SELECT 1 FROM Items WHERE Name<?2)"),
      DistinctFixture(indexed_catalog,
                      "SELECT a.id,b.Payload FROM Items a LEFT JOIN Items b ON b.Name<a.Name"),
      AggregateFixture(indexed_catalog,
                       "SELECT count(b.Payload) FROM Items a FULL JOIN Items b ON b.Name<a.Name"),
  };
  const std::array<PhysicalPlan, 7> rowid_range_plans{
      DistinctFixture(indexed_catalog, "SELECT Payload FROM Items WHERE id<?1"),
      AggregateFixture(indexed_catalog, "SELECT count(*) FROM Items WHERE id>=?1"),
      AggregateFixture(indexed_catalog, "SELECT id,count(*) FROM Items WHERE id>?1 GROUP BY id"),
      DistinctFixture(indexed_catalog, "SELECT DISTINCT Name FROM Items WHERE id<=?1"),
      DistinctFixture(indexed_catalog,
                      "SELECT id FROM Items WHERE id<?1 "
                      "UNION ALL SELECT id FROM Items WHERE id>?2"),
      DistinctFixture(indexed_catalog,
                      "SELECT (SELECT Payload FROM Items WHERE id<?1),"
                      "EXISTS(SELECT 1 FROM Items WHERE id>?2)"),
      DistinctFixture(indexed_catalog, "SELECT id FROM Items WHERE id=?1 UNION SELECT 99 LIMIT 1"),
  };
  const std::array null_order_plans{
      PhysicalIndexFixture(indexed_catalog, "SELECT Name FROM Items ORDER BY Name NULLS LAST"),
      PhysicalIndexFixture(indexed_catalog,
                           "SELECT Payload FROM Items ORDER BY Name DESC NULLS FIRST"),
      DistinctFixture(indexed_catalog,
                      "SELECT (SELECT Payload FROM Items ORDER BY Name NULLS LAST LIMIT 1)"),
      DistinctFixture(indexed_catalog,
                      "SELECT Name FROM Items UNION ALL SELECT ?1 ORDER BY 1 NULLS LAST"),
      DistinctFixture(indexed_catalog,
                      "SELECT b.Payload FROM Items a LEFT JOIN Items b ON b.Payload=a.Payload "
                      "ORDER BY a.id,b.Name NULLS LAST"),
  };
  const std::array literal_demand_plans{
      AggregateFixture(catalog,
                       "SELECT EXISTS(SELECT 'it''s a retained literal' AS x GROUP BY x,x)"),
      AggregateFixture(catalog, "SELECT EXISTS(SELECT x'00010203CAFE' AS x GROUP BY x)"),
      AggregateFixture(catalog, "SELECT EXISTS(SELECT 1_2.5e1 AS x GROUP BY x)"),
      AggregateFixture(catalog, "SELECT EXISTS(SELECT 0x10000000000000000,Name,?9 FROM Items)"),
      AggregateFixture(catalog,
                       "SELECT (VALUES(?1),(id+0x10000000000000000)) AS v FROM Items WHERE v"),
      AggregateFixture(catalog,
                       "SELECT 9223372036854775808 AS x,-0.0 FROM Items "
                       "WHERE typeof(-x)='integer'"),
      AggregateFixture(catalog,
                       "SELECT EXISTS(SELECT 9223372036854775808 AS x "
                       "GROUP BY -x HAVING typeof(-x)='integer')"),
  };
  const PhysicalPlan signed_literal_failure =
      AggregateFixture(catalog, "SELECT -0x8_000_0000_0000_0000");
  const std::array native_join_provenance_plans{
      AggregateFixture(catalog, "SELECT 0 AS no FROM Items a FULL JOIN Items b ON no AND 1"),
      AggregateFixture(catalog,
                       "SELECT (SELECT c.id) AS later FROM Items a LEFT JOIN Items b ON later "
                       "CROSS JOIN Items c"),
      AggregateFixture(catalog,
                       "SELECT a.id FROM Items a LEFT JOIN Items b "
                       "ON abs(-9223372036854775808) OR 1"),
      AggregateFixture(catalog,
                       "SELECT a.id FROM Items a LEFT JOIN Items b "
                       "ON abs(-9223372036854775808) OR 1 WHERE b.id IS NOT NULL"),
      AggregateFixture(catalog,
                       "SELECT b.id,count() FROM Items a LEFT JOIN Items b ON b.id=a.id "
                       "GROUP BY b.id HAVING b.id IS NOT NULL"),
      AggregateFixture(catalog,
                       "SELECT a.id,b.id FROM Items a FULL JOIN Items b ON b.id=a.id "
                       "WHERE a.id>0 AND b.id>0"),
      AggregateFixture(catalog,
                       "SELECT 1 FROM Items a LEFT JOIN Items b "
                       "ON 1 IN (abs(-9223372036854775808) OR 1,2) "
                       "WHERE b.id IS NOT NULL LIMIT 1"),
      AggregateFixture(catalog,
                       "SELECT 1 AS yes FROM Items a LEFT JOIN Items b "
                       "ON 1 IN ((SELECT yes OR 1),2) WHERE b.id IS NOT NULL LIMIT 1"),
  };
  const std::array recursive_logical_plans{
      AggregateFixture(catalog, "SELECT abs(-9223372036854775808) OR (0 OR 1)"),
      AggregateFixture(catalog, "SELECT abs(-9223372036854775808) OR ((SELECT 0) OR 1)"),
      AggregateFixture(catalog,
                       "SELECT (0 OR 1) AS yes FROM Items WHERE "
                       "(SELECT abs(-9223372036854775808) OR yes) LIMIT 1"),
      AggregateFixture(catalog,
                       "SELECT abs(-9223372036854775808) OR (0 OR 1) FROM Items GROUP BY (0 OR 1)"),
      AggregateFixture(catalog, "SELECT (?1 OR 0) OR (?2 AND 1)"),
      AggregateFixture(catalog, "VALUES(0),(abs(-9223372036854775808) OR likelihood(0 OR 1,99))"),
      AggregateFixture(catalog,
                       "SELECT iif(likely(NULL AND abs(-9223372036854775808)),7,8),"
                       "iif((NULL AND abs(-9223372036854775808)) COLLATE BINARY,7,8)"),
      AggregateFixture(catalog, "SELECT iif(iif(?1,?2,?3),iif(?4,?5),iif(?6,?7,?8))"),
      AggregateFixture(catalog,
                       "VALUES(0),(iif(iif(?1,?2),likely(NULL AND abs(-9223372036854775808)),"
                       "iif(?3,?4,?5)))"),
      AggregateFixture(catalog,
                       "SELECT 1 FROM Items a LEFT JOIN Items b "
                       "ON 1 IN (abs(-9223372036854775808) OR (0 OR 1)) "
                       "WHERE b.id IS NOT NULL LIMIT 1"),
      AggregateFixture(catalog, "SELECT abs(abs(abs(?1+?2+?3+?4)))"),
      AggregateFixture(catalog,
                       "SELECT (((?1+?2+?3)=0) IS TRUE) IN (?4,?5),"
                       "(?1+?2+?3) IN (0,1,2)"),
      AggregateFixture(catalog, "SELECT iif((?1 OR (?2 AND (?3 OR ?4))) AND (?5 OR ?6),7,8)"),
      AggregateFixture(catalog,
                       "VALUES(0),(iif(abs(abs(?1+?2+?3)),"
                       "?4 IN (0,1,2),?5 IN (?6,?7)))"),
      AggregateFixture(catalog, "SELECT -Name,-?1,-(id+1),-(SELECT 0.0) FROM Items"),
      AggregateFixture(catalog, "SELECT (VALUES(abs(?1)+abs(?2)),(8)) AS v FROM Items WHERE v"),
      AggregateFixture(catalog, "SELECT (VALUES(abs(?1 IN (1,2,3))),(8)) AS v FROM Items WHERE v"),
  };

  constexpr std::size_t case_count =
      18U + 4U + set_plans.size() + ordered_compound_plans.size() + aggregate_plans.size() +
      joined_plans.size() + automatic_plans.size() + correlated_plans.size() +
      null_range_plans.size() + rowid_range_plans.size() + null_order_plans.size() +
      literal_demand_plans.size() + native_join_provenance_plans.size() +
      recursive_logical_plans.size() + mutation_query_plans.size();
  static_assert(case_count == 186U);
  std::array<CaseWork, case_count> work{};
  std::array<std::atomic<bool>, case_count> claimed{};
  const auto run_lane = [&](std::size_t lane) {
    std::size_t next_case = 0;
    const auto verify_oom = [&](const auto& plan, std::size_t maximum_allocations = 128U,
                                bool require_lookup = false, bool expect_literal_failure = false) {
      const std::size_t case_index = next_case++;
      if (case_index >= case_count) {
        std::fprintf(stderr, "lowering OOM case index exceeds its fixed population\n");
        return false;
      }
      if (case_index % 2U != lane) {
        return true;
      }
      if (claimed[case_index].exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr, "lowering OOM case=%zu executed more than once\n", case_index);
        return false;
      }
      return VerifyOomPlan(plan, work[case_index], maximum_allocations, require_lookup,
                           expect_literal_failure);
    };

    if (!verify_oom(values_union)) {
      return 1;
    }
    if (!verify_oom(table_union)) {
      return 1;
    }
    if (!verify_oom(distinct_union)) {
      return 1;
    }
    if (!verify_oom(signed_literal_failure, 128U, false, true)) {
      return 1;
    }
    for (const PhysicalPlan& set_plan : set_plans) {
      if (!verify_oom(set_plan, 320U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& ordered_plan : ordered_compound_plans) {
      if (!verify_oom(ordered_plan, 512U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& aggregate_plan : aggregate_plans) {
      if (!verify_oom(aggregate_plan, 256U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& joined_plan : joined_plans) {
      if (!verify_oom(joined_plan, 256U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& automatic_plan : automatic_plans) {
      if (!verify_oom(automatic_plan, 256U, true)) {
        return 2;
      }
    }
    for (const PhysicalPlan& correlated_plan : correlated_plans) {
      if (!verify_oom(correlated_plan, 256U)) {
        return 3;
      }
    }
    for (const PhysicalPlan& range_plan : null_range_plans) {
      if (!verify_oom(range_plan, 256U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& range_plan : rowid_range_plans) {
      if (!verify_oom(range_plan, 256U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& plan : null_order_plans) {
      if (!verify_oom(plan)) {
        return 1;
      }
    }
    for (const PhysicalPlan& plan : literal_demand_plans) {
      if (!verify_oom(plan)) {
        return 1;
      }
    }
    for (const PhysicalPlan& plan : native_join_provenance_plans) {
      if (!verify_oom(plan, 256U)) {
        return 1;
      }
    }
    for (const PhysicalPlan& plan : recursive_logical_plans) {
      if (!verify_oom(plan, 256U)) {
        return 1;
      }
    }
    for (const PhysicalMutationPlan& plan : mutation_query_plans) {
      if (!verify_oom(plan, 256U)) {
        return 1;
      }
    }

    return verify_oom(physical) && verify_oom(index) && verify_oom(noncovering_index) &&
                   verify_oom(ordered_index) && verify_oom(ordered_limit_index) &&
                   verify_oom(distinct) && verify_oom(ordered_distinct) && verify_oom(mutation) &&
                   verify_oom(indexed_insert) && verify_oom(deletion) &&
                   verify_oom(indexed_deletion) && verify_oom(update) &&
                   verify_oom(indexed_update) && verify_oom(stable_update) &&
                   verify_oom(indexed_stable_update) && verify_oom(create) &&
                   verify_oom(create_index) && verify_oom(analyze)
               ? 0
               : 1;
  };
  std::array<int, 2> results{1, 1};
  {
    std::array<std::thread, 2> workers;
    for (std::size_t lane = 0; lane < workers.size(); ++lane) {
      workers[lane] = std::thread([&, lane] {
        registered_allocation_thread = true;
        try {
          results[lane] = run_lane(lane);
        } catch (const std::exception& error) {
          inject_failure = false;
          std::fprintf(stderr, "lowering OOM worker=%zu failed: %s\n", lane, error.what());
        } catch (...) {
          inject_failure = false;
          std::fprintf(stderr, "lowering OOM worker=%zu failed with a nonstandard exception\n",
                       lane);
        }
      });
    }
    for (auto& worker : workers) {
      worker.join();
    }
  }
  if (unregistered_allocation.load(std::memory_order_relaxed)) {
    std::fprintf(stderr, "lowering OOM owner observed an unregistered allocation\n");
    return 1;
  }

  for (const int result : results) {
    if (result != 0) {
      return result;
    }
  }
  std::size_t prefixes = 0;
  std::size_t recoveries = 0;
  std::size_t lookup_cases = 0;
  for (std::size_t case_index = 0; case_index < work.size(); ++case_index) {
    const CaseWork& item = work[case_index];
    if (!claimed[case_index].load(std::memory_order_relaxed) || item.allocations == 0U ||
        item.prefixes != item.allocations || item.recoveries != 1U) {
      std::fprintf(stderr, "lowering OOM case=%zu has incomplete allocation-failure coverage\n",
                   case_index);
      return 1;
    }
    prefixes += item.prefixes;
    recoveries += item.recoveries;
    lookup_cases += item.require_lookup ? 1U : 0U;
  }
  std::fprintf(stderr, "lowering OOM cases=%zu prefixes=%zu recovery=%zu lookup=%zu workers=2\n",
               case_count, prefixes, recoveries, lookup_cases);
  for (std::size_t case_index = 0; case_index < work.size(); ++case_index) {
    const CaseWork& item = work[case_index];
    std::fprintf(stderr,
                 "LOWERING_CASE index=%zu allocations=%zu ceiling=%zu lookup=%d "
                 "attempted=%zu recovery=%zu lane=%zu\n",
                 case_index, item.allocations, item.maximum_allocations, item.require_lookup,
                 item.prefixes, item.recoveries, case_index % 2U);
  }
  return 0;
} catch (const std::exception& error) {
  inject_failure = false;
  std::fprintf(stderr, "lowering OOM setup failed: %s\n", error.what());
  return 1;
} catch (...) {
  inject_failure = false;
  std::fprintf(stderr, "lowering OOM setup failed with a nonstandard exception\n");
  return 1;
}

// NOLINTEND(modernize-use-std-print)
