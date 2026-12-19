#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql) {
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    throw std::runtime_error("parse failed");
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] CatalogSnapshotPtr BuildOptimizerCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  input.definitions.push_back(ParseTree(
      "CREATE TABLE docs(id INTEGER PRIMARY KEY, grp INT, title TEXT COLLATE NOCASE, path TEXT)"));
  input.definitions.push_back(
      ParseTree("CREATE TABLE strict_docs(id INTEGER PRIMARY KEY, title TEXT COLLATE NOCASE, path "
                "TEXT) STRICT"));
  input.definitions.push_back(ParseTree("CREATE TABLE small(id INTEGER PRIMARY KEY, k INT)"));
  input.definitions.push_back(
      ParseTree("CREATE INDEX idx_docs_grp_title ON docs(grp, title COLLATE NOCASE)"));
  input.definitions.push_back(
      ParseTree("CREATE INDEX idx_docs_title_nc ON docs(title COLLATE NOCASE)"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_docs_path ON docs(path)"));
  input.definitions.push_back(
      ParseTree("CREATE INDEX idx_strict_title ON strict_docs(title COLLATE NOCASE)"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_strict_path ON strict_docs(path)"));

  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "docs",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "grp", .declared_type = "INT"},
              CatalogColumnInput{
                  .name = "title", .declared_type = "TEXT", .collation_name = "NOCASE"},
              CatalogColumnInput{.name = "path", .declared_type = "TEXT"},
          },
      .rowid_alias = ColumnId{0},
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 100'000U},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "strict_docs",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{
                  .name = "title", .declared_type = "TEXT", .collation_name = "NOCASE"},
              CatalogColumnInput{.name = "path", .declared_type = "TEXT"},
          },
      .rowid_alias = ColumnId{0},
      .strict = true,
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 100'000U},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{2},
      .name = "small",
      .root_page = RootPageId{4},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "k", .declared_type = "INT"},
          },
      .rowid_alias = ColumnId{0},
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 10U},
  });

  const auto col = [](std::size_t idx, std::string coll = "BINARY") {
    return CatalogIndexTerm{
        .target = ColumnId{idx},
        .collation_name = std::move(coll),
        .order = SortOrder::Ascending,
    };
  };
  const auto rid = []() {
    return CatalogIndexTerm{
        .target = RowIdIndexTerm{},
        .collation_name = "BINARY",
        .order = SortOrder::Ascending,
    };
  };

  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "idx_docs_grp_title",
      .table = TableId{0},
      .root_page = RootPageId{5},
      .key_term_count = 2U,
      .terms = {col(1), col(2, "NOCASE"), rid()},
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {100'000U, 500U, 5U}},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{4},
      .name = "idx_docs_title_nc",
      .table = TableId{0},
      .root_page = RootPageId{6},
      .key_term_count = 1U,
      .terms = {col(2, "NOCASE"), rid()},
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {100'000U, 5U}},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{5},
      .name = "idx_docs_path",
      .table = TableId{0},
      .root_page = RootPageId{7},
      .key_term_count = 1U,
      .terms = {col(3, "BINARY"), rid()},
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {100'000U, 2U}},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{6},
      .name = "idx_strict_title",
      .table = TableId{1},
      .root_page = RootPageId{8},
      .key_term_count = 1U,
      .terms = {col(1, "NOCASE"), rid()},
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {100'000U, 5U}},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{7},
      .name = "idx_strict_path",
      .table = TableId{1},
      .root_page = RootPageId{9},
      .key_term_count = 1U,
      .terms = {col(2, "BINARY"), rid()},
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {100'000U, 2U}},
  });

  auto built = CatalogSnapshot::Create(std::move(input));
  if (!built.has_value()) {
    throw std::runtime_error("catalog build failed: " + built.error().detail);
  }
  return std::move(*built);
}

[[nodiscard]] PhysicalPlan Optimize(std::string_view sql, const CatalogSnapshotPtr& catalog) {
  auto bound = BindSelectStatement(ParseTree(sql), catalog, BindEnvironment::Core());
  if (!bound.has_value()) {
    throw std::runtime_error("bind failed: " + bound.error().detail);
  }
  auto logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error("logical plan failed: " + logical.error().detail);
  }
  auto physical = OptimizeLogicalPlan(std::move(*logical));
  if (!physical.has_value()) {
    throw std::runtime_error("optimize failed: " + physical.error().detail);
  }
  return std::move(*physical);
}

TEST(OptimizerC2Test, InListAndOrToInSelectIndexedAndRowIdSeeks) {
  const auto catalog = BuildOptimizerCatalog();

  // Rowid IN list chooses PhysicalRowIdLookupNode with in_source and eliminates ORDER BY sorter.
  {
    const PhysicalPlan plan =
        Optimize("SELECT id FROM docs WHERE id IN (3, 1, 2) ORDER BY id DESC", catalog);
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&plan.nodes()[0].payload);
    ASSERT_NE(lookup, nullptr);
    ASSERT_TRUE(lookup->in_source.has_value());
    EXPECT_EQ(lookup->in_source->values.size(), 3U);
    EXPECT_EQ(lookup->direction, PhysicalScanDirection::Reverse);
    EXPECT_NE(ExplainPhysicalPlan(plan).find("USING INPUT ORDER"), std::string::npos);
  }

  // Rowid OR-chain rewrites to IN-list rowid seek.
  {
    const PhysicalPlan plan =
        Optimize("SELECT id, path FROM docs WHERE id = 1 OR id = 5 OR id = 9", catalog);
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&plan.nodes()[0].payload);
    ASSERT_NE(lookup, nullptr);
    ASSERT_TRUE(lookup->in_source.has_value());
    EXPECT_EQ(lookup->in_source->values.size(), 3U);
  }

  // Secondary index IN list & composite prefix + IN list.
  {
    const PhysicalPlan plan = Optimize(
        "SELECT id FROM docs WHERE grp = 7 AND title IN ('alpha', 'beta') ORDER BY title", catalog);
    const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
    ASSERT_NE(idx, nullptr);
    ASSERT_EQ(idx->equalities.size(), 2U);
    EXPECT_FALSE(idx->equalities[0].in_source.has_value());
    ASSERT_TRUE(idx->equalities[1].in_source.has_value());
    EXPECT_EQ(idx->equalities[1].in_source->values.size(), 2U);
    EXPECT_NE(ExplainPhysicalPlan(plan).find("USING INPUT ORDER"), std::string::npos);
  }

  // Secondary index OR-to-IN rewrite.
  {
    const PhysicalPlan plan =
        Optimize("SELECT id FROM docs WHERE path = 'a' OR path = 'b' OR path = 'c'", catalog);
    const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
    ASSERT_NE(idx, nullptr);
    ASSERT_EQ(idx->equalities.size(), 1U);
    ASSERT_TRUE(idx->equalities[0].in_source.has_value());
    EXPECT_EQ(idx->equalities[0].in_source->values.size(), 3U);
  }

  // Semi-join IN (SELECT ...) chooses indexed seek driven by small table.
  {
    const PhysicalPlan plan =
        Optimize("SELECT id FROM docs WHERE id IN (SELECT k FROM small)", catalog);
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&plan.nodes()[0].payload);
    ASSERT_NE(lookup, nullptr);
    ASSERT_TRUE(lookup->in_source.has_value());
    EXPECT_TRUE(lookup->in_source->subquery.has_value());
  }
}

TEST(OptimizerC2Test, LikeAndGlobPrefixChooseIndexRangeWithStrictBlobSafety) {
  const auto catalog = BuildOptimizerCatalog();

  // Non-STRICT TEXT table LIKE 'ab%' uses NOCASE index range with blob fallback enabled.
  {
    const PhysicalPlan plan = Optimize("SELECT id FROM docs WHERE title LIKE 'ab%'", catalog);
    const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
    ASSERT_NE(idx, nullptr);
    ASSERT_TRUE(idx->range.has_value());
    ASSERT_TRUE(idx->range->lower.has_value());
    ASSERT_TRUE(idx->range->upper.has_value());
    EXPECT_EQ(idx->range->lower->synthetic_text_key, std::optional<std::string>{"ab"});
    EXPECT_EQ(idx->range->upper->synthetic_text_key, std::optional<std::string>{"ac"});
    EXPECT_TRUE(idx->like_blob_fallback);
  }

  // STRICT TEXT table LIKE 'ab%' uses pure 1-pass index range (like_blob_fallback == false).
  {
    const PhysicalPlan plan =
        Optimize("SELECT id FROM strict_docs WHERE title LIKE 'Ab%' ORDER BY title DESC", catalog);
    const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
    ASSERT_NE(idx, nullptr);
    ASSERT_TRUE(idx->range.has_value());
    EXPECT_EQ(idx->range->lower->synthetic_text_key, std::optional<std::string>{"ab"});
    EXPECT_EQ(idx->range->upper->synthetic_text_key, std::optional<std::string>{"ac"});
    EXPECT_FALSE(idx->like_blob_fallback);
    EXPECT_EQ(idx->direction, PhysicalScanDirection::Reverse);
    EXPECT_NE(ExplainPhysicalPlan(plan).find("USING INPUT ORDER"), std::string::npos);
  }

  // GLOB 'src/*' uses BINARY index range ['src/', 'src0').
  {
    const PhysicalPlan plan = Optimize("SELECT id FROM docs WHERE path GLOB 'src/*'", catalog);
    const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
    ASSERT_NE(idx, nullptr);
    ASSERT_TRUE(idx->range.has_value());
    EXPECT_EQ(idx->range->lower->synthetic_text_key, std::optional<std::string>{"src/"});
    EXPECT_EQ(idx->range->upper->synthetic_text_key, std::optional<std::string>{"src0"});
    EXPECT_TRUE(idx->like_blob_fallback);
  }

  // Leading wildcard and non-matching collation do NOT produce a LIKE prefix range bound.
  {
    const PhysicalPlan leading = Optimize("SELECT id FROM docs WHERE title LIKE '%ab'", catalog);
    if (const auto* idx = std::get_if<PhysicalIndexScanNode>(&leading.nodes()[0].payload);
        idx != nullptr) {
      EXPECT_FALSE(idx->range.has_value());
    }
    const PhysicalPlan binary_like = Optimize("SELECT id FROM docs WHERE path LIKE 'ab%'", catalog);
    if (const auto* idx = std::get_if<PhysicalIndexScanNode>(&binary_like.nodes()[0].payload);
        idx != nullptr) {
      EXPECT_FALSE(idx->range.has_value());
    }
  }
}

TEST(OptimizerC2Test, DerivedTableAndCteCardinalityDriveOptimalJoinOrder) {
  const auto catalog = BuildOptimizerCatalog();

  // Derived table with LIMIT 3 must drive the join before 100,000-row docs!
  {
    const PhysicalPlan plan = Optimize(
        "SELECT d.id, s.id FROM docs d JOIN (SELECT id FROM small LIMIT 3) s ON d.id = s.id",
        catalog);
    const auto& sources = plan.logical_plan().bound_select().table_sources();
    ASSERT_EQ(sources.size(), 2U);
    ASSERT_EQ(plan.core_access_plans().size(), 1U);
    ASSERT_EQ(plan.core_access_plans()[0].source_order.size(), 2U);
    // Derived table s (sources[1]) must be outer loop before 100,000-row docs d (sources[0]).
    EXPECT_EQ(plan.core_access_plans()[0].source_order[0], sources[1].id);
    EXPECT_EQ(plan.core_access_plans()[0].source_order[1], sources[0].id);
  }

  // VALUES CTE with 3 rows must drive the join before 100,000-row docs!
  {
    const PhysicalPlan plan = Optimize(
        "WITH tiny(id) AS (VALUES (1), (2), (3)) "
        "SELECT d.id FROM docs d JOIN tiny t ON d.id = t.id",
        catalog);
    const auto& sources = plan.logical_plan().bound_select().table_sources();
    ASSERT_EQ(sources.size(), 2U);
    ASSERT_EQ(plan.core_access_plans().size(), 1U);
    ASSERT_EQ(plan.core_access_plans()[0].source_order.size(), 2U);
    EXPECT_EQ(plan.core_access_plans()[0].source_order[0], sources[1].id);
    EXPECT_EQ(plan.core_access_plans()[0].source_order[1], sources[0].id);
  }
}

TEST(OptimizerC2Test, LikeNulPatternsAndInLoopCostingAvoidMisoptimization) {
  const auto catalog = BuildOptimizerCatalog();

  // Embedded NUL bytes in LIKE and GLOB patterns must not emit synthetic prefix bounds.
  {
    const PhysicalPlan like_plan =
        Optimize("SELECT id FROM docs WHERE title LIKE char(97, 0, 98, 37)", catalog);
    if (const auto* idx = std::get_if<PhysicalIndexScanNode>(&like_plan.nodes()[0].payload);
        idx != nullptr) {
      EXPECT_FALSE(idx->range.has_value());
    }
    const PhysicalPlan glob_plan =
        Optimize("SELECT id FROM docs WHERE path GLOB char(97, 0, 98, 42)", catalog);
    if (const auto* idx = std::get_if<PhysicalIndexScanNode>(&glob_plan.nodes()[0].payload);
        idx != nullptr) {
      EXPECT_FALSE(idx->range.has_value());
    }
  }

  // Deterministic custom like()/glob() UDF (is_builtin == false) must not emit prefix bounds.
  {
    const auto custom_fn = [](const ScalarFunctionContext&, std::span<const SqlValue>,
                              void*) -> Result<SqlValue> { return SqlValue::Integer(1); };
    const std::array<ScalarFunction, 2> custom_fns = {
        ScalarFunction{"like", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, custom_fn, nullptr},
        ScalarFunction{"glob", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, custom_fn, nullptr},
    };
    const FunctionRegistry custom_reg{custom_fns};
    const BindEnvironment custom_env{custom_reg, BindEnvironment::Core().collations(), 1U};
    for (const std::string_view sql : {
             std::string_view{"SELECT id FROM docs WHERE title LIKE 'ab%'"},
             std::string_view{"SELECT id FROM docs WHERE path GLOB 'src/*'"},
         }) {
      auto bound = BindSelectStatement(ParseTree(sql), catalog, custom_env);
      ASSERT_TRUE(bound.has_value()) << bound.error().detail;
      auto logical = BuildLogicalPlan(std::move(*bound));
      ASSERT_TRUE(logical.has_value()) << logical.error().detail;
      auto physical = OptimizeLogicalPlan(std::move(*logical));
      ASSERT_TRUE(physical.has_value()) << physical.error().detail;
      if (const auto* idx = std::get_if<PhysicalIndexScanNode>(&physical->nodes()[0].payload);
          idx != nullptr) {
        EXPECT_FALSE(idx->range.has_value());
      }
    }
  }

  // LoopIsCheaperProperSubset must not crush a large multi-seek IN loop's cost below a cheaper
  // single-equality prefix scan on the same index.
  {
    std::string sql = "SELECT id FROM docs WHERE grp = 1 AND title IN (";
    for (int i = 0; i < 200; ++i) {
      if (i > 0) {
        sql += ",";
      }
      sql += "'t" + std::to_string(i) + "'";
    }
    sql += ")";
    const PhysicalPlan plan = Optimize(sql, catalog);
    const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
    ASSERT_NE(idx, nullptr);
    // Single-seek grp = 1 (500 rows) beats 200-seek (grp = 1 AND title IN (200 keys))!
    EXPECT_EQ(idx->equalities.size(), 1U);
    EXPECT_FALSE(idx->equalities[0].in_source.has_value());
  }
}

TEST(OptimizerC2Test, TransitiveEqualityConsumptionRespectsAffinityCollationAndDeterminism) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE accounts(id INTEGER PRIMARY KEY, code TEXT, name TEXT)"));
  input.definitions.push_back(ParseTree("CREATE UNIQUE INDEX idx_acct_code ON accounts(code)"));
  input.definitions.push_back(ParseTree(
      "CREATE TABLE txns(id INTEGER PRIMARY KEY, acct_id INTEGER, code TEXT, ts INTEGER)"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_txns_acct_ts ON txns(acct_id, ts)"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_txns_code ON txns(code COLLATE NOCASE)"));

  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "accounts",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "code", .declared_type = "TEXT"},
              CatalogColumnInput{.name = "name", .declared_type = "TEXT"},
          },
      .rowid_alias = ColumnId{0},
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 50'000},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "idx_acct_code",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .unique = true,
      .conflict_action = ConflictAction::Abort,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{1}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {50'000, 1}},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{2},
      .name = "txns",
      .root_page = RootPageId{4},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "acct_id", .declared_type = "INTEGER"},
              CatalogColumnInput{.name = "code", .declared_type = "TEXT"},
              CatalogColumnInput{.name = "ts", .declared_type = "INTEGER"},
          },
      .rowid_alias = ColumnId{0},
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 500'000},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "idx_txns_acct_ts",
      .table = TableId{1},
      .root_page = RootPageId{5},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 2,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{1}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = ColumnId{3}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {500'000, 10, 1}},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{4},
      .name = "idx_txns_code",
      .table = TableId{1},
      .root_page = RootPageId{6},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{2}, .collation_name = "NOCASE"},
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {500'000, 10}},
  });
  auto catalog_result = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(catalog_result.has_value()) << catalog_result.error().detail;
  const CatalogSnapshotPtr catalog = *std::move(catalog_result);

  const auto count_residual_filter_preds = [](const PhysicalPlan& plan) -> std::size_t {
    std::size_t count = 0U;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload); filter != nullptr) {
        count += filter->predicates.size();
      }
    }
    return count;
  };

  // Positive: inner equi-join with matching INTEGER affinity and BINARY collation omits the
  // transitively satisfied `t.acct_id = 10042` filter once `a.id = 10042` and `t.acct_id = a.id`
  // are both enforced by seeks.
  {
    const PhysicalPlan plan = Optimize(
        "SELECT t.id, a.name FROM txns t JOIN accounts a ON a.id = t.acct_id "
        "WHERE t.acct_id = 10042 ORDER BY t.ts DESC LIMIT 5",
        catalog);
    EXPECT_EQ(count_residual_filter_preds(plan), 0U);
  }

  // Negative 1: collation mismatch (BINARY filter vs NOCASE join equality) must keep residual.
  {
    const PhysicalPlan plan = Optimize(
        "SELECT t.id, a.name FROM txns t JOIN accounts a ON a.code COLLATE NOCASE = t.code "
        "WHERE t.code = 'Abc' COLLATE BINARY",
        catalog);
    EXPECT_GT(count_residual_filter_preds(plan), 0U);
  }

  // Negative 2: non-deterministic key must never be omitted transitively.
  {
    const auto nondet_fn = [](const ScalarFunctionContext&, std::span<const SqlValue>,
                              void*) -> Result<SqlValue> { return SqlValue::Integer(10042); };
    const std::array<ScalarFunction, 1> fns = {
        ScalarFunction{"volatile_id", FunctionArity::Exact(0),
                       FunctionDeterminism::NonDeterministic, FunctionCollationUse::None, nondet_fn,
                       nullptr},
    };
    const FunctionRegistry reg{fns};
    const BindEnvironment env{reg, BindEnvironment::Core().collations(), 1U};
    auto bound = BindSelectStatement(
        ParseTree("SELECT t.id, a.name FROM txns t JOIN accounts a ON a.id = t.acct_id "
                  "WHERE t.acct_id = volatile_id()"),
        catalog, env);
    ASSERT_TRUE(bound.has_value()) << bound.error().detail;
    auto logical = BuildLogicalPlan(std::move(*bound));
    ASSERT_TRUE(logical.has_value()) << logical.error().detail;
    auto physical = OptimizeLogicalPlan(std::move(*logical));
    ASSERT_TRUE(physical.has_value()) << physical.error().detail;
    EXPECT_GT(count_residual_filter_preds(*physical), 0U);
  }
}

TEST(OptimizerC2Test, WideTableAndManyWhereConjunctsExerciseOverflowBitsetAndWhereLoopSoA) {
  std::string ddl = "CREATE TABLE wide(id INTEGER PRIMARY KEY";
  std::vector<CatalogColumnInput> cols;
  cols.push_back(CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true});
  for (int i = 1; i <= 70; ++i) {
    ddl += ", c" + std::to_string(i) + " INTEGER";
    cols.push_back(CatalogColumnInput{.name = "c" + std::to_string(i), .declared_type = "INTEGER"});
  }
  ddl += ")";
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  input.definitions.push_back(ParseTree(ddl));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_wide_c68_c69 ON wide(c68, c69)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "wide",
      .root_page = RootPageId{2},
      .columns = std::move(cols),
      .rowid_alias = ColumnId{0},
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 100'000},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "idx_wide_c68_c69",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 2,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{68}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = ColumnId{69}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
      .statistics = IndexStatistics{.has_stat1 = true, .rows_per_prefix = {100'000, 50, 2}},
  });
  auto catalog_result = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(catalog_result.has_value()) << catalog_result.error().detail;
  const CatalogSnapshotPtr catalog = *std::move(catalog_result);

  std::string sql = "SELECT id, c68, c69 FROM wide WHERE ";
  for (int i = 1; i <= 69; ++i) {
    if (i > 1) {
      sql += " AND ";
    }
    sql += "c" + std::to_string(i) + " = " + std::to_string(i);
  }
  const PhysicalPlan plan = Optimize(sql, catalog);
  const auto* idx = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
  ASSERT_NE(idx, nullptr);
  EXPECT_EQ(idx->equalities.size(), 2U);
  EXPECT_EQ(idx->equalities[0].column, ColumnId{68});
  EXPECT_EQ(idx->equalities[1].column, ColumnId{69});
}

}  // namespace
}  // namespace modern_sqlite
