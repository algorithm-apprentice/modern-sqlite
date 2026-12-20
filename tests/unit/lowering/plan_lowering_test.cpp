#include "modern_sqlite/lowering/plan_lowering.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "src/lowering/plan_lowering_internal.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<LowerPlanResult>);
static_assert(std::is_move_constructible_v<LowerPlanResult>);
static_assert(std::is_copy_constructible_v<PlanLoweringError>);
static_assert(sizeof(decltype(PlanLoweringError::cause)) <= sizeof(std::optional<ProgramError>));

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

template <typename T>
[[nodiscard]] T TakeOptional(std::optional<T> value, std::string_view message) {
  if (!value.has_value()) {
    throw std::runtime_error{std::string{message}};
  }
  return *value;
}

[[nodiscard]] std::string_view TextBytes(const SqlValue& value) {
  return TakeOptional(value.text_value(), "expected SQL text").bytes();
}

[[nodiscard]] ByteView BlobBytes(const SqlValue& value) {
  return TakeOptional(value.blob_value(), "expected SQL blob");
}

void ExpectInteger(const SqlValue& value, std::int64_t expected) {
  EXPECT_EQ(SqlValueType::Integer, value.type());
  EXPECT_EQ(expected, value.integer_value());
}

void ExpectReal(const SqlValue& value, double expected) {
  EXPECT_EQ(SqlValueType::Real, value.type());
  ASSERT_TRUE(value.real_value().has_value());
  EXPECT_DOUBLE_EQ(expected, *value.real_value());
}

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql) {
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    throw std::runtime_error{std::string{ParseErrorMessage(parsed.error())}};
  }
  if (!parsed->tree.has_value()) {
    throw std::runtime_error{"lowering test SQL did not produce a statement"};
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] CatalogSnapshotPtr TestCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 31, .generation = 17},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, score REAL)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "name",
                  .declared_type = "TEXT",
              },
              CatalogColumnInput{
                  .name = "score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] ExpressionId ColumnDefaultExpression(const SyntaxTree& tree,
                                                   std::size_t column_index) {
  const auto& table = std::get<CreateTableStatement>(tree.statement());
  for (const ColumnConstraint& constraint : table.columns.at(column_index).constraints) {
    if (const auto* default_value = std::get_if<DefaultColumnConstraint>(&constraint.payload);
        default_value != nullptr) {
      return default_value->expression;
    }
  }
  throw std::runtime_error{"test column has no default expression"};
}

[[nodiscard]] CatalogSnapshotPtr MutationCatalog(
    std::string_view name_default_sql = "'seed'",
    std::shared_ptr<const SqlValue> name_missing_value =
        std::make_shared<const SqlValue>(SqlValue::Text("seed"))) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 11},
  };
  SyntaxTree definition = ParseTree(
      "CREATE TABLE Items("
      "id INTEGER PRIMARY KEY NOT NULL DEFAULT 9, "
      "Name TEXT NOT NULL DEFAULT " +
      std::string{name_default_sql} +
      ", "
      "Score REAL"
      ")");
  const ExpressionId id_default = ColumnDefaultExpression(definition, 0);
  const ExpressionId name_default = ColumnDefaultExpression(definition, 1);
  input.definitions.push_back(std::move(definition));
  SyntaxTree plain_definition =
      ParseTree("CREATE TABLE Plain(Value TEXT NOT NULL DEFAULT 'plain')");
  const ExpressionId plain_default = ColumnDefaultExpression(plain_definition, 0);
  input.definitions.push_back(std::move(plain_definition));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .not_null_conflict = ConflictAction::Default,
                  .primary_key = true,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = id_default,
                      },
                  .missing_record_value = std::make_shared<const SqlValue>(SqlValue::Integer(9)),
              },
              CatalogColumnInput{
                  .name = "Name",
                  .declared_type = "TEXT",
                  .not_null_conflict = ConflictAction::Default,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = name_default,
                      },
                  .missing_record_value = std::move(name_missing_value),
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "Plain",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
                  .not_null_conflict = ConflictAction::Default,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{1},
                          .expression = plain_default,
                      },
                  .missing_record_value = std::make_shared<const SqlValue>(SqlValue::Text("plain")),
              },
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr IndexedMutationCatalog(bool name_not_null = false,
                                                        bool has_stat1 = false) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 17},
  };
  input.definitions.push_back(ParseTree(
      name_not_null ? "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT NOT NULL, Score REAL)"
                    : "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
  input.definitions.push_back(ParseTree("CREATE UNIQUE INDEX items_name ON Items(Name)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_score ON Items(Score DESC)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_id ON Items(id)"));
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
                  .not_null_conflict =
                      name_not_null ? std::optional{ConflictAction::Default} : std::nullopt,
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  if (has_stat1) {
    input.definitions.push_back(ParseTree("CREATE TABLE sqlite_stat1(tbl,idx,stat)"));
    input.tables.push_back(CatalogTableInput{
        .definition = SchemaDefinitionId{4},
        .name = "sqlite_stat1",
        .root_page = RootPageId{6},
        .columns =
            {
                CatalogColumnInput{.name = "tbl"},
                CatalogColumnInput{.name = "idx"},
                CatalogColumnInput{.name = "stat"},
            },
    });
  }
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_name",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .unique = true,
      .conflict_action = ConflictAction::Default,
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
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "items_score",
      .table = TableId{0},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{2},
                  .collation_name = "BINARY",
                  .order = SortOrder::Descending,
              },
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "items_id",
      .table = TableId{0},
      .root_page = RootPageId{5},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{0},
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
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr NameIndexedMutationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 18},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
  input.definitions.push_back(ParseTree("CREATE UNIQUE INDEX items_name ON Items(Name)"));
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
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_name",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .unique = true,
      .conflict_action = ConflictAction::Default,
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
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr ScoreIndexedMutationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 20},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_score ON Items(Score)"));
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
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_score",
      .table = TableId{0},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{2},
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
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr MissingRealCreateIndexCatalog(std::string_view default_sql,
                                                               SqlValue missing_value) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 21},
  };
  SyntaxTree definition =
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Score REAL DEFAULT " +
                std::string{default_sql} + ")");
  const ExpressionId default_expression = ColumnDefaultExpression(definition, 1);
  input.definitions.push_back(std::move(definition));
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
                  .name = "Score",
                  .declared_type = "REAL",
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = default_expression,
                      },
                  .missing_record_value =
                      std::make_shared<const SqlValue>(std::move(missing_value)),
              },
          },
      .rowid_alias = ColumnId{0},
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr CreateIndexCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 19},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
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
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr EmptyCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 11},
  };
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] PhysicalPlan OptimizeOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment = BindEnvironment::Core(),
                                           OptimizerOptions options = {}) {
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{logical.error().detail};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical), options);
  if (!physical.has_value()) {
    throw std::runtime_error{physical.error().detail};
  }
  return std::move(*physical);
}

[[nodiscard]] PhysicalMutationPlan OptimizeMutationOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core()) {
  BindStatementResult bound = BindStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{logical.error().detail};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value()) {
    throw std::runtime_error{physical.error().detail};
  }
  if (!std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"lowering test statement did not produce a mutation plan"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] BytecodeProgram LowerOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment = BindEnvironment::Core(),
                                           OptimizerOptions options = {}) {
  const PhysicalPlan plan = OptimizeOrThrow(sql, catalog, environment, options);
  LowerPlanResult lowered = LowerPlan(plan);
  if (!lowered.has_value()) {
    std::string detail = lowered.error().detail;
    if (const auto* program_error = lowered.error().program_error(); program_error != nullptr) {
      detail.append(": ");
      detail.append(std::to_string(static_cast<unsigned>(program_error->code)));
      detail.append(" at ");
      detail.append(std::to_string(program_error->instruction));
      detail.append(" detail ");
      detail.append(std::to_string(program_error->detail));
    }
    throw std::runtime_error(std::string{sql} + ": " + detail);
  }
  return std::move(*lowered);
}

TEST(ReadLowering, PreservesMixedValueAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view function : {"iif", "abs"}) {
    SCOPED_TRACE(function);
    std::string sql = "SELECT ";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += std::string{function} + '(';
    }
    sql += "?1";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += function == "iif" ? ",1,0)" : ")";
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST(ReadLowering, PreservesMixedComparisonTruthAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view suffix : {"=0)", " IS TRUE)"}) {
    SCOPED_TRACE(suffix);
    std::string sql = "SELECT " + std::string(400U, '(') + "?1";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += suffix;
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST(ReadLowering, PreservesMixedMembershipAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view suffix : {" IN (?2,?3))", " IN (0,1,2))"}) {
    SCOPED_TRACE(suffix);
    std::string sql = "SELECT " + std::string(400U, '(') + "?1";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += suffix;
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST(ReadLowering, PreservesMixedLogicalSelectionAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view suffix : {" AND ?2)", " OR ?2)"}) {
    SCOPED_TRACE(suffix);
    std::string sql = "SELECT " + std::string(480U, '(') + "?1";
    for (std::size_t depth = 0; depth < 480U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 480U; ++depth) {
      sql += suffix;
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

[[nodiscard]] BytecodeProgram LowerMutationOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core()) {
  const PhysicalMutationPlan plan = OptimizeMutationOrThrow(sql, catalog, environment);
  LowerPlanResult lowered = LowerPlan(plan);
  if (!lowered.has_value()) {
    throw std::runtime_error(lowered.error().detail);
  }
  return std::move(*lowered);
}

[[nodiscard]] std::vector<InstructionKind> InstructionKinds(const BytecodeProgram& program) {
  std::vector<InstructionKind> result;
  result.reserve(program.instructions().size());
  for (const Instruction& instruction : program.instructions()) {
    result.push_back(InstructionKindOf(instruction));
  }
  return result;
}

[[nodiscard]] std::vector<IndexSeekMode> IndexSeekModes(const BytecodeProgram& program) {
  std::vector<IndexSeekMode> result;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
      result.push_back(seek->mode);
    }
  }
  return result;
}

[[nodiscard]] std::vector<IndexRangeEndMode> IndexRangeEndModes(const BytecodeProgram& program) {
  std::vector<IndexRangeEndMode> result;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* check = std::get_if<CheckIndexRangeInstruction>(&instruction);
        check != nullptr) {
      result.push_back(check->mode);
    }
  }
  return result;
}

[[nodiscard]] std::filesystem::path FixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "catalog_loader" / "sqlite-3.54.0-catalog.db";
}

[[nodiscard]] std::filesystem::path IndexFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "index_performance" / "indexed.db";
}

[[nodiscard]] std::filesystem::path JoinedIndexFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "joined_index" / "sqlite-3.54.0-joined-index.db";
}

[[nodiscard]] std::filesystem::path ReadCompatibilityFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "read_compatibility" / "sqlite-3.54.0-read-compatibility.db";
}

[[nodiscard]] std::filesystem::path AlterDefaultsFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "lowering" / "sqlite-3.54.0-alter-defaults.db";
}

[[nodiscard]] std::filesystem::path MembershipFixturePath() {
  return AlterDefaultsFixturePath().parent_path().parent_path() / "in_membership" /
         "sqlite-3.54.0-in-membership.db";
}

[[nodiscard]] std::vector<std::vector<SqlValue>> ExecuteRows(
    const BytecodeProgram& program, BtreeDatabase& database, std::uint64_t catalog_generation,
    VmEnvironment environment = VmEnvironment::Core(),
    const TemporaryStorageFactory* temporary_storage = nullptr,
    std::span<const SqlValue> parameters = {}) {
  Vm vm = TakeValue(Vm::Create(program, environment));
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    RequireStatus(vm.Bind(ParameterId{static_cast<std::uint32_t>(index)}, parameters[index]));
  }
  if (temporary_storage == nullptr) {
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{database, catalog_generation}));
  } else {
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{database, catalog_generation, *temporary_storage}));
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    const VmStep step = TakeValue(vm.Step());
    if (step == VmStep::Done) {
      return rows;
    }
    std::vector<SqlValue> row;
    row.reserve(vm.row().size());
    for (const SqlValue& value : vm.row()) {
      row.push_back(value.Clone());
    }
    rows.push_back(std::move(row));
  }
}

[[nodiscard]] TransactionCoordinator OpenWriteCoordinator(test::WritePagerFixedVfs& vfs) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to open lowering write-test pager"};
  }
  return TakeValue(TransactionCoordinator::Open(std::move(pager_database)));
}

void InitializeMutationDatabase(test::WritePagerFixedVfs& vfs) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  RequireStatus(statement.writer()->InitializeDatabase());
  const TableBtreeWriter table = TakeValue(statement.writer()->CreateTableBtree());
  if (table.root_page() != PageNumber{2}) {
    throw std::runtime_error{"lowering write-test table root is not page 2"};
  }
  const TableBtreeWriter plain = TakeValue(statement.writer()->CreateTableBtree());
  if (plain.root_page() != PageNumber{3}) {
    throw std::runtime_error{"lowering write-test table root is not page 3"};
  }
  RequireStatus(statement.Succeed());
}

void InitializeIndexedMutationDatabase(test::WritePagerFixedVfs& vfs) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  RequireStatus(statement.writer()->InitializeDatabase());
  const TableBtreeWriter table = TakeValue(statement.writer()->CreateTableBtree());
  if (table.root_page() != PageNumber{2}) {
    throw std::runtime_error{"indexed mutation table root is not page 2"};
  }
  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const IndexBtreeWriter name = TakeValue(modern_sqlite::test::CreateIndexBtree(
      *(statement.writer()), name_columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (name_columns).size(),
                                   .all_field_count = (name_columns).size()}));
  if (name.root_page() != PageNumber{3}) {
    throw std::runtime_error{"indexed mutation name root is not page 3"};
  }
  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const IndexBtreeWriter score = TakeValue(modern_sqlite::test::CreateIndexBtree(
      *(statement.writer()), score_columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (score_columns).size(),
                                   .all_field_count = (score_columns).size()}));
  if (score.root_page() != PageNumber{4}) {
    throw std::runtime_error{"indexed mutation score root is not page 4"};
  }
  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const IndexBtreeWriter id = TakeValue(modern_sqlite::test::CreateIndexBtree(
      *(statement.writer()), id_columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (id_columns).size(),
                                   .all_field_count = (id_columns).size()}));
  if (id.root_page() != PageNumber{5}) {
    throw std::runtime_error{"indexed mutation id root is not page 5"};
  }
  RequireStatus(statement.Succeed());
}

void InsertRawMutationRow(TransactionCoordinator& coordinator, std::int64_t rowid,
                          std::span<const SqlValue> fields) {
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  TableBtreeWriter table = TakeValue(statement.writer()->OpenTableBtree(PageNumber{2}));
  const ByteBuffer record = TakeValue(EncodeRecord(fields));
  RequireStatus(table.Insert(rowid, record.view()));
  RequireStatus(statement.Succeed());
}

void InsertRawMutationRow(test::WritePagerFixedVfs& vfs, std::int64_t rowid,
                          std::span<const SqlValue> fields) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  InsertRawMutationRow(coordinator, rowid, fields);
}

struct MutationOutcome {
  std::uint64_t changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
};

[[nodiscard]] TransactionStatementOptions MutationStatementOptions(const BytecodeProgram& program) {
  return TransactionStatementOptions{
      .access = program.transaction_access() == ProgramTransactionAccess::Write
                    ? StatementAccess::Write
                    : StatementAccess::Read,
      .rollback = program.rollback_mode() == ProgramRollbackMode::StatementScope
                      ? StatementRollbackMode::StatementScope
                      : StatementRollbackMode::TransactionScope,
      .uses_statement_journal = program.uses_statement_journal(),
      .read_only = program.read_only(),
  };
}

[[nodiscard]] Result<MutationOutcome> ExecuteMutationProgram(
    const BytecodeProgram& program, test::WritePagerFixedVfs& vfs,
    std::span<const SqlValue> parameters = {}, VmEnvironment environment = VmEnvironment::Core()) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to open lowering write-test pager"};
  }
  Pager& execution_pager = *pager;
  BtreeDatabase& execution_database = *pager_database;
  TransactionCoordinator coordinator =
      TakeValue(TransactionCoordinator::Open(std::move(pager_database)));
  TransactionStatement statement =
      TakeValue(coordinator.BeginStatement(MutationStatementOptions(program)));
  const TemporaryStorageFactory temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, execution_pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  Vm vm = TakeValue(Vm::Create(program, environment));
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    RequireStatus(vm.Bind(ParameterId{static_cast<std::uint32_t>(index)}, parameters[index]));
  }
  RequireStatus(vm.AttachExecutionContext(
      statement.writer() != nullptr
          ? VmExecutionContext{*statement.writer(), program.schema_version().generation, temporary}
          : VmExecutionContext{execution_database, program.schema_version().generation,
                               temporary}));
  Result<VmStep> stepped = vm.Step();
  if (!stepped.has_value()) {
    const Error error = std::move(stepped.error());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
    return std::unexpected(error);
  }
  if (*stepped != VmStep::Done) {
    throw std::runtime_error{"mutation program unexpectedly produced a row"};
  }
  MutationOutcome outcome{
      .changes = vm.change_count(),
      .last_insert_rowid = vm.last_insert_rowid_event(),
  };
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(statement.Succeed());
  return outcome;
}

[[nodiscard]] CatalogSnapshotPtr InitializeCorrelatedSourceDatabase(test::WritePagerFixedVfs& vfs) {
  InitializeMutationDatabase(vfs);
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(?1,?2)", catalog);
  for (std::int64_t id = 1; id <= 3; ++id) {
    ByteBuffer payload{ByteCount{4096}};
    payload.mutable_view()[0] = static_cast<std::byte>(id);
    const std::array parameters{SqlValue::Integer(id), SqlValue::Blob(std::move(payload))};
    [[maybe_unused]] const auto inserted =
        TakeValue(ExecuteMutationProgram(insert, vfs, parameters));
  }
  [[maybe_unused]] const auto inserted = TakeValue(ExecuteMutationProgram(
      LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('left')", catalog), vfs));
  return catalog;
}

[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadMutationRows(
    BtreeDatabase& database, PageNumber root_page = PageNumber{2}) {
  std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> rows;
  TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(database, root_page));
  bool has_row = TakeValue(cursor.First());
  while (has_row) {
    const std::int64_t rowid = TakeValue(cursor.rowid());
    const ByteBuffer payload = TakeValue(cursor.CopyPayload());
    rows.emplace_back(rowid, TakeValue(DecodeRecord(payload.view())));
    has_row = TakeValue(cursor.Next());
  }
  return rows;
}

[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadMutationRows(
    test::WritePagerFixedVfs& vfs, PageNumber root_page = PageNumber{2}) {
  const std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  if (database == nullptr) {
    throw std::runtime_error{"failed to reopen lowering write-test pager"};
  }
  Pager* const pager = &database->pager();
  RequireStatus(pager->BeginRead());
  auto rows = ReadMutationRows(*database, root_page);
  RequireStatus(pager->EndRead());
  return rows;
}

void ExpectMutationSchemaGuardRetainsPriorWork(std::string_view sql,
                                               const CatalogSnapshotPtr& catalog, bool indexed,
                                               bool named, bool retry, bool journaled) {
  SCOPED_TRACE(sql);
  SCOPED_TRACE(named);
  SCOPED_TRACE(retry);
  const auto expect_rows = [](const auto& rows, std::size_t count) {
    const std::array<std::string_view, 3> names{"base", "prior", "retry"};
    ASSERT_EQ(count, rows.size());
    for (std::size_t index = 0; index < count; ++index) {
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index].first);
      const auto& fields = rows[index].second;
      ASSERT_EQ(3U, fields.size());
      EXPECT_EQ(SqlValueType::Null, fields[0].type());
      EXPECT_EQ(names[index], TextBytes(fields[1]));
      ExpectReal(fields[2], 1.25 * static_cast<double>(index + 1U));
    }
  };
  test::WritePagerFixedVfs vfs{false};
  if (indexed) {
    InitializeIndexedMutationDatabase(vfs);
  } else {
    InitializeMutationDatabase(vfs);
  }
  const std::array base{SqlValue{}, SqlValue::Text("base"), SqlValue::Real(1.25)};
  InsertRawMutationRow(vfs, 1, base);
  const BytecodeProgram program = LowerMutationOrThrow(sql, catalog);
  EXPECT_EQ(journaled, program.uses_statement_journal());
  const std::uint64_t journal_delta = journaled ? 1U : 0U;
  {
    std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    BtreeDatabase& borrowed = *database;
    TransactionCoordinator coordinator =
        TakeValue(TransactionCoordinator::Open(std::move(database)));
    RequireStatus(coordinator.Begin(TransactionMode::Immediate));
    const std::array prior{SqlValue{}, SqlValue::Text("prior"), SqlValue::Real(2.5)};
    InsertRawMutationRow(coordinator, 2, prior);
    if (named) {
      RequireStatus(coordinator.Savepoint(Utf8View{"kept"}));
    }
    const TransactionWorkCounters before = coordinator.work_counters();
    const std::size_t database_writes = vfs.total_database_writes();
    const std::size_t journal_writes = vfs.total_journal_writes();
    const std::size_t subjournal_writes = vfs.total_subjournal_writes();
    const TransactionStatementOptions options = MutationStatementOptions(program);
    TransactionStatement statement = TakeValue(coordinator.BeginStatement(options));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    const auto attach = [&](TransactionStatement& token, std::uint64_t generation) {
      return vm.AttachExecutionContext(token.writer() != nullptr
                                           ? VmExecutionContext{*token.writer(), generation}
                                           : VmExecutionContext{borrowed, generation});
    };
    const auto attached = attach(statement, program.schema_version().generation + 1U);
    ASSERT_FALSE(attached.has_value());
    EXPECT_EQ(ErrorCode::SchemaChanged, attached.error().code());
    EXPECT_EQ(0U, vm.executed_instruction_count());
    EXPECT_FALSE(vm.has_execution_context());
    RequireStatus(statement.Rollback(attached.error().code()));
    EXPECT_FALSE(statement.valid());
    EXPECT_FALSE(coordinator.statement_active());
    EXPECT_FALSE(coordinator.pending_completion().has_value());
    ASSERT_FALSE(coordinator.autocommit());
    EXPECT_EQ(named ? 1U : 0U, coordinator.savepoint_count());
    const TransactionWorkCounters after = coordinator.work_counters();
    EXPECT_EQ(before.pager_savepoint_creates + journal_delta, after.pager_savepoint_creates);
    EXPECT_EQ(before.pager_savepoint_releases + journal_delta, after.pager_savepoint_releases);
    EXPECT_EQ(before.pager_savepoint_rollbacks + journal_delta, after.pager_savepoint_rollbacks);
    EXPECT_EQ(before.pager_rollbacks, after.pager_rollbacks);
    EXPECT_EQ(database_writes, vfs.total_database_writes());
    EXPECT_EQ(journal_writes, vfs.total_journal_writes());
    EXPECT_EQ(subjournal_writes, vfs.total_subjournal_writes());
    {
      TransactionStatement read = TakeValue(coordinator.BeginStatement());
      expect_rows(ReadMutationRows(borrowed), 2U);
      RequireStatus(read.Succeed());
    }
    if (named) {
      RequireStatus(coordinator.RollbackTo(Utf8View{"kept"}));
      EXPECT_EQ(1U, coordinator.savepoint_count());
    }
    if (retry) {
      const TransactionWorkCounters retry_before = coordinator.work_counters();
      TransactionStatement retried = TakeValue(coordinator.BeginStatement(options));
      RequireStatus(attach(retried, program.schema_version().generation));
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      EXPECT_EQ(0U, vm.change_count());
      EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
      RequireStatus(vm.DetachExecutionContext());
      RequireStatus(retried.Succeed());
      const TransactionWorkCounters retry_after = coordinator.work_counters();
      EXPECT_EQ(retry_before.pager_savepoint_creates + journal_delta,
                retry_after.pager_savepoint_creates);
      EXPECT_EQ(retry_before.pager_savepoint_releases + journal_delta,
                retry_after.pager_savepoint_releases);
      EXPECT_EQ(retry_before.pager_savepoint_rollbacks, retry_after.pager_savepoint_rollbacks);
      const std::array added{SqlValue{}, SqlValue::Text("retry"), SqlValue::Real(3.75)};
      InsertRawMutationRow(coordinator, 3, added);
    }
    {
      TransactionStatement read = TakeValue(coordinator.BeginStatement());
      expect_rows(ReadMutationRows(borrowed), retry ? 3U : 2U);
      RequireStatus(read.Succeed());
    }
    RequireStatus(coordinator.Commit());
    EXPECT_TRUE(coordinator.autocommit());
    EXPECT_EQ(0U, coordinator.savepoint_count());
    EXPECT_FALSE(coordinator.statement_active());
    EXPECT_FALSE(coordinator.pending_completion().has_value());
  }
  vfs.Crash();
  expect_rows(ReadMutationRows(vfs), retry ? 3U : 2U);
}

[[nodiscard]] std::vector<std::vector<SqlValue>> ReadIndexRows(
    test::WritePagerFixedVfs& vfs, PageNumber root_page,
    std::span<const IndexColumnOrder> columns) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to reopen indexed lowering test pager"};
  }
  RequireStatus(pager->BeginRead());
  std::vector<std::vector<SqlValue>> rows;
  {
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *pager_database, root_page, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    bool has_row = TakeValue(cursor.First());
    while (has_row) {
      const ByteBuffer payload = TakeValue(cursor.CopyPayload());
      rows.push_back(TakeValue(DecodeRecord(payload.view())));
      has_row = TakeValue(cursor.Next());
    }
  }
  RequireStatus(pager->EndRead());
  return rows;
}

std::size_t callback_count = 0;
std::vector<std::string> callback_trace;

[[nodiscard]] Result<SqlValue> ReturnOne(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Integer(1);
}

[[nodiscard]] Result<SqlValue> ReturnTwo(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Integer(2);
}

[[nodiscard]] Result<SqlValue> CountCall(const ScalarFunctionContext&, std::span<const SqlValue>) {
  ++callback_count;
  return SqlValue::Integer(static_cast<std::int64_t>(callback_count));
}

[[nodiscard]] Result<SqlValue> NumericRepresentative(const ScalarFunctionContext&,
                                                     std::span<const SqlValue>) {
  ++callback_count;
  return callback_count == 1U ? SqlValue::Integer(1) : SqlValue::Real(1.0);
}

[[nodiscard]] Result<SqlValue> TextRepresentative(const ScalarFunctionContext&,
                                                  std::span<const SqlValue>) {
  ++callback_count;
  if (callback_count == 1U) {
    return SqlValue::Text("A");
  }
  if (callback_count == 2U) {
    return SqlValue::Text("a");
  }
  return SqlValue::Text("B");
}

[[nodiscard]] Result<SqlValue> ReverseTextRepresentative(const ScalarFunctionContext&,
                                                         std::span<const SqlValue>) {
  ++callback_count;
  if (callback_count == 1U) {
    return SqlValue::Text("a");
  }
  if (callback_count == 2U) {
    return SqlValue::Text("A");
  }
  return SqlValue::Text("B");
}

[[nodiscard]] Result<SqlValue> FailCall(const ScalarFunctionContext&, std::span<const SqlValue>) {
  ++callback_count;
  return std::unexpected(Error::Create(ErrorCode::Generic, "failing function executed"));
}

[[nodiscard]] Result<SqlValue> DeterministicFailCall(const ScalarFunctionContext&,
                                                     std::span<const SqlValue>) {
  ++callback_count;
  return std::unexpected(
      Error::Create(ErrorCode::Generic, "deterministic failing function executed"));
}

[[nodiscard]] Result<SqlValue> FailAfterOne(const ScalarFunctionContext&,
                                            std::span<const SqlValue>) {
  ++callback_count;
  if (callback_count > 1U) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "second function call failed"));
  }
  return SqlValue::Integer(1);
}

[[nodiscard]] Result<SqlValue> TraceFilter(const ScalarFunctionContext&,
                                           std::span<const SqlValue> arguments) {
  callback_trace.emplace_back("filter");
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> TraceKey(const ScalarFunctionContext&,
                                        std::span<const SqlValue> arguments) {
  callback_trace.emplace_back("key");
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> TraceArgument(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  callback_trace.emplace_back("argument");
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> DeterministicTrace(const ScalarFunctionContext&,
                                                  std::span<const SqlValue> arguments) {
  ++callback_count;
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> TraceZeroSign(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  const auto value = arguments.front().real_value();
  if (!value.has_value() || *value != 0.0) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "expected REAL zero"));
  }
  callback_trace.emplace_back(std::signbit(*value) ? "negative" : "positive");
  return arguments.front().Clone();
}

struct CustomEnvironment {
  std::array<ScalarFunction, 16> functions{{
      ScalarFunction{"stable_guard", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnOne},
      ScalarFunction{"volatile_key", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, ReturnTwo},
      ScalarFunction{"volatile_counter", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None, CountCall},
      ScalarFunction{"numeric_representative", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     NumericRepresentative},
      ScalarFunction{"text_representative", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     TextRepresentative},
      ScalarFunction{"reverse_text_representative", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     ReverseTextRepresentative},
      ScalarFunction{"failing", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, FailCall},
      ScalarFunction{"deterministic_failing", FunctionArity::Exact(0),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                     DeterministicFailCall},
      ScalarFunction{"deterministic_counter", FunctionArity::Exact(1),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None, CountCall},
      ScalarFunction{"deterministic_trace", FunctionArity::Exact(1),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                     DeterministicTrace},
      ScalarFunction{"fail_after_one", FunctionArity::Exact(1),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     FailAfterOne},
      ScalarFunction{"trace_filter", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, TraceFilter},
      ScalarFunction{"trace_key", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, TraceKey},
      ScalarFunction{"trace_argument", FunctionArity::Exact(1),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     TraceArgument},
      ScalarFunction{"stable_trace_key", FunctionArity::Exact(1),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None, TraceKey},
      ScalarFunction{"trace_zero_sign", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, TraceZeroSign},
  }};
  FunctionRegistry registry{functions, CoreFunctionRegistry().aggregate_functions()};
  std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };

  [[nodiscard]] BindEnvironment Binder() const noexcept {
    return BindEnvironment{registry, collations, 29};
  }

  [[nodiscard]] VmEnvironment Vm() const noexcept { return VmEnvironment{registry, collations}; }
};

class ReadLoweringAggregateIntegration : public ::testing::Test {
 protected:
  void SetUp() override { OpenFixture(FixturePath()); }

  void OpenFixture(const std::filesystem::path& path) {
    database_ = TakeValue(BtreeDatabase::Open(vfs_, path.string()));
    pager_ = &database_->pager();
    RequireStatus(pager_->BeginRead());
    catalog_ = TakeValue(LoadCatalog(*database_, CatalogLoadOptions{.generation = 141}));
    UseTemporaryStorage(TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory});
    callback_count = 0;
  }

  [[nodiscard]] std::vector<std::vector<SqlValue>> Execute(
      std::string_view sql, BindEnvironment binding = BindEnvironment::Core(),
      VmEnvironment environment = VmEnvironment::Core(),
      std::span<const SqlValue> parameters = {}) {
    const BytecodeProgram program = LowerOrThrow(
        sql, catalog_, binding,
        OptimizerOptions{.allow_file_backed_automatic_indexes = temporary_->file_spill_enabled()});
    if (temporary_->file_spill_enabled()) {
      const bool uses_auto_lookup =
          !program.hash_joins().empty() ||
          std::ranges::any_of(program.relations(), [](const auto& relation) {
            return relation.relation_purpose == RelationPurpose::Lookup;
          });
      EXPECT_TRUE(uses_auto_lookup) << sql;
    }
    return Execute(program, environment, parameters);
  }

  [[nodiscard]] std::vector<std::vector<SqlValue>> Execute(
      const BytecodeProgram& program, VmEnvironment environment = VmEnvironment::Core(),
      std::span<const SqlValue> parameters = {}) {
    return ExecuteRows(program, *database_, catalog_->version().generation, environment,
                       &*temporary_, parameters);
  }

  void UseTemporaryStorage(TemporaryStorageOptions options) {
    temporary_.emplace(TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_, options)));
  }

  [[nodiscard]] const CatalogSnapshotPtr& catalog() const noexcept { return catalog_; }

 private:
  NativeVfs vfs_;
  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_ = nullptr;
  CatalogSnapshotPtr catalog_;
  std::optional<TemporaryStorageFactory> temporary_;
};

class ReadLoweringJoin : public ReadLoweringAggregateIntegration {};

TEST_F(ReadLoweringAggregateIntegration, OmitsUnrequestedDistinctAccumulators) {
  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT (SELECT group_concat(DISTINCT Name,',') FROM Items))",
           "SELECT EXISTS(SELECT (SELECT 1 "
           "LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items)))",
       }) {
    SCOPED_TRACE(sql);
    const auto program = LowerOrThrow(sql, catalog());
    EXPECT_FALSE(std::ranges::any_of(program.instructions(), [](const Instruction& instruction) {
      return std::holds_alternative<OpenAggregateInstruction>(instruction);
    }));
    const auto rows = Execute(program);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(1U, rows.front().size());
    ExpectInteger(rows.front().front(), 1);
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesValuesAggregatesInTheirOuterOwner) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::vector<std::int64_t> expected;
    std::size_t callbacks;
  };
  const std::array cases{
      Case{"SELECT (VALUES(8),(sum(id))) FROM items", {8}, 0},
      Case{"SELECT (VALUES(sum(id))) FROM items", {6}, 0},
      Case{"SELECT (VALUES(sum(deterministic_trace(id))),(8)) FROM items", {6}, 3},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) FROM items", {8}, 3},
      Case{"SELECT EXISTS(VALUES(8),(sum(deterministic_trace(id)))) FROM items", {1}, 3},
      Case{"SELECT 1 OR (VALUES(8),(sum(deterministic_trace(id)))) FROM items", {1}, 3},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) FROM items WHERE 0", {8}, 0},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) FROM items "
           "GROUP BY id%2 ORDER BY id%2",
           {8, 8},
           3},
      Case{"SELECT (VALUES(8),(9),(sum(deterministic_trace(id)))) FROM items", {8}, 3},
      Case{"SELECT (VALUES(id),(8),(9),(sum(deterministic_trace(id)))) FROM items", {2}, 3},
      Case{"SELECT (VALUES(8),(sum(id)) UNION ALL SELECT 9) FROM items", {8}, 0},
      Case{
          "SELECT (VALUES(8),(sum(1) FILTER(WHERE deterministic_trace(id)>1))) FROM items", {8}, 3},
      Case{"SELECT (VALUES(8),(group_concat(1 ORDER BY deterministic_trace(id)))) FROM items",
           {8},
           3},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) AS v FROM items ORDER BY v", {8}, 3},
      Case{"SELECT (VALUES(8),(sum((SELECT deterministic_trace(id))))) AS v "
           "FROM items ORDER BY v",
           {8},
           6},
      Case{"SELECT (VALUES(8),(sum((SELECT deterministic_trace(id))))) AS v "
           "FROM items HAVING v",
           {8},
           6},
      Case{"SELECT (SELECT (VALUES(8),(sum(i.id))) FROM items i WHERE i.id<=2) FROM items o",
           {8, 8, 8},
           0},
      Case{"SELECT (SELECT (VALUES(8),(sum(o.id)))) FROM items o", {8}, 0},
      Case{"SELECT (VALUES(8),(sum(o.id+i.id))) FROM items o,items i", {8}, 0},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto program = LowerOrThrow(test.sql, catalog(), environment.Binder());
    EXPECT_EQ(0U, callback_count);
    const auto rows = Execute(program, environment.Vm());
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
    EXPECT_EQ(test.callbacks, callback_count);
  }

  const auto missing_collation =
      LowerOrThrow("SELECT (VALUES(8),(min(id COLLATE missing))) FROM items", catalog());
  const auto rejected = Vm::Create(missing_collation, VmEnvironment::Core());
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_NE(std::string::npos,
            rejected.error().ToString().find("required collation is not registered"));
}

TEST_F(ReadLoweringAggregateIntegration, GeneratesOnlyTheFirstOrdinaryValuesRow) {
  struct Case {
    std::string_view sql;
    std::array<std::int64_t, 3> expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(8),(id+0x10000000000000000)) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(8),(id+0x10000000000000000)) AS v FROM items WHERE v", {8, 8, 8}},
      Case{"SELECT (VALUES(8),(max(id,0x10000000000000000))) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(8),((SELECT 0x10000000000000000))) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(8),((SELECT id,name))) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(id),(0x10000000000000000)) FROM items", {2, 1, 3}},
      Case{"SELECT (VALUES(id),(0x10000000000000000 IS 0x10000000000000000)) FROM items",
           {2, 1, 3}},
      Case{"SELECT EXISTS(VALUES(8),(id+0x10000000000000000)) FROM items", {1, 1, 1}},
      Case{"SELECT 1 OR (VALUES(8),(id+0x10000000000000000)) FROM items", {1, 1, 1}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesFallbackValuesInvocationAndGenerationOwners) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t callbacks;
    std::size_t generated_calls;
    std::vector<std::int64_t> expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(volatile_counter()),(id)) FROM items", 3, 1, {1, 2, 3}},
      Case{"SELECT (VALUES(volatile_counter()),(id)) AS v FROM items WHERE v", 6, 2, {2, 4, 6}},
      Case{"SELECT (VALUES(8),(deterministic_trace(id))) FROM items", 0, 0, {8, 8, 8}},
      Case{"SELECT (VALUES(8),(deterministic_trace(id)) UNION ALL SELECT 9) FROM items",
           0,
           1,
           {8, 8, 8}},
      Case{"SELECT (VALUES(8),(9),(deterministic_trace(id))) FROM items", 0, 1, {8, 8, 8}},
      Case{"SELECT EXISTS(VALUES(volatile_counter()),(id)) FROM items", 0, 0, {1, 1, 1}},
      Case{"VALUES(volatile_counter()),(2 IS 2)", 1, 1, {1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8)) FROM items", 1, 1, {7, 7, 7}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto program = LowerOrThrow(test.sql, catalog(), environment.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_EQ(test.generated_calls,
              std::ranges::count_if(program.instructions(), [](const Instruction& instruction) {
                return std::holds_alternative<CallScalarInstruction>(instruction) ||
                       std::holds_alternative<CallColumnScalarInstruction>(instruction);
              }));
    const auto rows = Execute(program, environment.Vm());
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
    EXPECT_EQ(test.callbacks, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, AllocatesScalarArgumentsOnlyForGeneratedCalls) {
  const CustomEnvironment environment;
  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT deterministic_trace(7)) FROM items",
           "SELECT EXISTS(SELECT fail_after_one(7)) FROM items",
           "SELECT EXISTS(SELECT deterministic_trace(?1)) FROM items",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog(), environment.Binder());
    ProgramLimits limits;
    limits.maximum_registers = 8;
    const auto lowered = LowerPlan(plan, limits);
    ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
    const auto rows = Execute(*lowered, environment.Vm());
    ASSERT_EQ(3U, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectInteger(row.front(), 1);
    }
    EXPECT_EQ(0U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, RetainsConstantScalarArgumentsPerGenerationSite) {
  const BytecodeProgram program =
      LowerOrThrow("SELECT max(id,7) AS v FROM items WHERE v", catalog());
  std::vector<CallScalarInstruction> calls;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* call = std::get_if<CallScalarInstruction>(&instruction);
        call != nullptr && program.symbol(call->function) == "max") {
      calls.push_back(*call);
    }
  }
  ASSERT_EQ(2U, calls.size());
  ASSERT_EQ(2U, calls[0].argument_count);
  ASSERT_EQ(2U, calls[1].argument_count);
  const auto first_end =
      static_cast<std::uint64_t>(calls[0].first_argument.value()) + calls[0].argument_count;
  const auto second_end =
      static_cast<std::uint64_t>(calls[1].first_argument.value()) + calls[1].argument_count;
  EXPECT_TRUE(first_end <= calls[1].first_argument.value() ||
              second_end <= calls[0].first_argument.value())
      << "generated retained argument ranges overlap";
  const auto rows = Execute(program);
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row.front(), 7);
  }
}

TEST_F(ReadLoweringAggregateIntegration, RetainsScalarArgumentValuesBeyondTheNativeMaskWidth) {
  for (const std::size_t dynamic_arguments : {31U, 32U, 64U}) {
    SCOPED_TRACE(dynamic_arguments);
    std::string arguments = "id";
    for (std::size_t index = 1; index < dynamic_arguments; ++index) {
      arguments += ",id";
    }
    const BytecodeProgram program = LowerOrThrow(
        "SELECT max(" + arguments + ",111) AS x,max(" + arguments + ",222) FROM items WHERE x",
        catalog());
    std::size_t calls = 0;
    std::uint64_t previous_end = 0;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* call = std::get_if<CallScalarInstruction>(&instruction);
          call != nullptr && program.symbol(call->function) == "max") {
        EXPECT_EQ(dynamic_arguments + 1U, call->argument_count);
        EXPECT_GE(call->first_argument.value(), previous_end);
        previous_end =
            static_cast<std::uint64_t>(call->first_argument.value()) + call->argument_count;
        ++calls;
      }
    }
    EXPECT_EQ(3U, calls);
    const auto rows = Execute(program);
    ASSERT_EQ(3U, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(2U, row.size());
      ExpectInteger(row[0], 111);
      ExpectInteger(row[1], 222);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, ChecksGeneratedScalarRangesAtTheirExactLimit) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t registers;
    std::vector<std::int64_t> rows;
    std::size_t calls;
    bool core_registry = false;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(id) FROM items", 4, {2, 1, 3}, 3},
      Case{"SELECT deterministic_trace(7) FROM items WHERE 0", 6, {}, 0},
      Case{"SELECT iif(id>0,1,deterministic_trace(7)) FROM items", 10, {1, 1, 1}, 0},
      Case{"SELECT volatile_counter() FROM items", 2, {1, 2, 3}, 3},
      Case{"SELECT max(id,7) AS v FROM items WHERE v", 9, {7, 7, 7}, 0, true},
      Case{"SELECT max(id,?1) AS v FROM items WHERE v", 9, {}, 0, true},
      Case{"SELECT max(id,coalesce(7,8)) AS v FROM items WHERE v", 13, {7, 7, 7}, 0, true},
      Case{"SELECT max(id,id) AS v FROM items WHERE v", 7, {2, 1, 3}, 0, true},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto binding = test.core_registry ? BindEnvironment::Core() : environment.Binder();
    const auto runtime = test.core_registry ? VmEnvironment::Core() : environment.Vm();
    const PhysicalPlan plan = OptimizeOrThrow(test.sql, catalog(), binding);
    ProgramLimits limits;
    limits.maximum_registers = test.registers;
    const auto lowered = LowerPlan(plan, limits);
    ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
    const auto rows = Execute(*lowered, runtime);
    ASSERT_EQ(test.rows.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.rows[index]);
    }
    EXPECT_EQ(test.calls, callback_count);
    --limits.maximum_registers;
    const auto rejected = LowerPlan(plan, limits);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
    const auto* cause = rejected.error().program_error();
    ASSERT_NE(nullptr, cause);
    EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, cause->code);
    ++limits.maximum_registers;
    EXPECT_TRUE(LowerPlan(plan, limits).has_value());
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, RetainsGeneratedBodiesBehindFalseInputGuards) {
  const CustomEnvironment environment;
  for (const std::string_view sql : {
           "SELECT deterministic_trace(7)+id FROM items WHERE 0",
           "SELECT deterministic_trace(7)+id FROM items WHERE NULL",
           "SELECT deterministic_trace(7) WHERE 0",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const BytecodeProgram program = LowerOrThrow(sql, catalog(), environment.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_EQ(1, std::ranges::count_if(program.instructions(), [&](const Instruction& instruction) {
                const auto* call = std::get_if<CallScalarInstruction>(&instruction);
                return call != nullptr && program.symbol(call->function) == "deterministic_trace";
              }));
    EXPECT_TRUE(Execute(sql, environment.Binder(), environment.Vm()).empty());
    EXPECT_EQ(0U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesConstantScalarOncePerReachedGenerationSite) {
  const CustomEnvironment environment;
  constexpr std::string_view sql = "SELECT deterministic_trace(7) FROM items";
  callback_count = 0;
  static_cast<void>(LowerOrThrow(sql, catalog(), environment.Binder()));
  EXPECT_EQ(0U, callback_count);
  const auto rows = Execute(sql, environment.Binder(), environment.Vm());
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row[0], 7);
  }
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SharesOriginalValuesOnceSitesAcrossAliasConsumers) {
  const CustomEnvironment environment;
  constexpr std::string_view sql =
      "SELECT (VALUES(deterministic_trace(7)),(8)) AS v FROM items WHERE v";
  callback_count = 0;
  static_cast<void>(LowerOrThrow(sql, catalog(), environment.Binder()));
  EXPECT_EQ(0U, callback_count);
  const auto rows = Execute(sql, environment.Binder(), environment.Vm());
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row[0], 7);
  }
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, PreservesOriginalValuesSitesAndCallerBoundaries) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::vector<std::int64_t> rows;
  };
  const std::array cases{
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) AS v FROM items WHERE v",
           1,
           {7, 7, 7}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) AS v FROM items "
           "WHERE v IN (7,8)",
           1,
           {7, 7, 7}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) IN (7,8) AS v "
           "FROM items WHERE v",
           1,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id))+"
           "(VALUES(deterministic_trace(7)),(8),(items.id)) FROM items",
           2,
           {14, 14, 14}},
      Case{"SELECT (VALUES(deterministic_trace(7)+deterministic_trace(7)),(8)) AS v "
           "FROM items WHERE v",
           2,
           {14, 14, 14}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8) UNION ALL SELECT items.id ORDER BY 1) "
           "AS v FROM items WHERE v",
           1,
           {2, 1, 3}},
      Case{"SELECT (VALUES(0),(deterministic_trace(7)) UNION ALL SELECT items.id ORDER BY 1) "
           "AS v FROM items WHERE v IS NOT NULL",
           1,
           {0, 0, 0}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(9 IS 9),(deterministic_trace(10)) "
           "UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v",
           2,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8)) AS v FROM items "
           "WHERE v GROUP BY id%2",
           1,
           {7, 7}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(items.id)) AS v FROM items "
           "WHERE v IN (7,8)",
           4,
           {7, 7, 7}},
      Case{"SELECT (VALUES(volatile_counter()),(8),(items.id)) AS v FROM items WHERE v",
           6,
           {2, 4, 6}},
      Case{"SELECT (VALUES(deterministic_trace(items.id)),(8)) AS v FROM items WHERE v",
           6,
           {2, 1, 3}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8)) AS v FROM items WHERE v LIMIT 0", 0, {}},
      Case{"SELECT 0 AND (VALUES(deterministic_trace(7)),(8))", 0, {0}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.rows[index]);
    }
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST(PlanLowering, SharesOriginalValuesMembershipProductsInBothTemporaryModes) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const CustomEnvironment environment;
  const auto program = LowerOrThrow(
      "SELECT (VALUES(deterministic_trace(?1 IN (7,8,9))),(8) "
      "UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v",
      catalog, environment.Binder());
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto temporary = TakeValue(
        TemporaryStorageFactory::Create(vfs, pager, TemporaryStorageOptions{.mode = mode}));
    for (const std::int64_t value : {7, 8}) {
      callback_count = 0;
      const std::array parameters{SqlValue::Integer(value)};
      const auto rows = ExecuteRows(program, *database, catalog->version().generation,
                                    environment.Vm(), &temporary, parameters);
      ASSERT_EQ(3U, rows.size());
      for (const auto& row : rows) {
        ASSERT_EQ(1U, row.size());
        ExpectInteger(row[0], 1);
      }
      EXPECT_EQ(1U, callback_count);
    }
  }
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, RecomputesOriginalValuesProductsAfterInstructionBudgetFailure) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const CustomEnvironment environment;
  const auto program = LowerOrThrow(
      "SELECT (VALUES(iif(?1,deterministic_trace(?2 IN (1,2,3,4,5,6,7,8,9,10)),"
      "deterministic_trace(?2))),(8)) AS v FROM items WHERE v IS NOT NULL",
      catalog, environment.Binder());
  const auto attach = [&](Vm& vm, bool long_branch, std::int64_t value) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(long_branch ? 1 : 0)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(value)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation, temporary}));
  };
  Vm ordinary = TakeValue(Vm::Create(program, environment.Vm()));
  attach(ordinary, false, 7);
  ASSERT_EQ(VmStep::Row, TakeValue(ordinary.Step()));
  const auto short_step = ordinary.executed_instruction_count();
  RequireStatus(ordinary.Reset());
  Vm limited = TakeValue(
      Vm::Create(program, environment.Vm(), VmLimits{.maximum_instructions_per_step = short_step}));
  attach(limited, true, 7);
  const auto failed = limited.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Interrupted, failed.error().code());
  EXPECT_EQ(VmState::Error, limited.state());
  EXPECT_TRUE(limited.row().empty());
  RequireStatus(limited.Reset());
  callback_count = 0;
  attach(limited, false, 9);
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(VmStep::Row, TakeValue(limited.Step()));
    ASSERT_EQ(1U, limited.row().size());
    ExpectInteger(limited.row()[0], 9);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(limited.Step()));
  EXPECT_EQ(1U, callback_count);
  RequireStatus(limited.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST(MutationLowering, RetainsGeneratedReadQueryBodiesBehindFalseInputGuards) {
  const CustomEnvironment environment;
  test::WritePagerFixedVfs vfs{false};
  const auto catalog = InitializeCorrelatedSourceDatabase(vfs);
  callback_count = 0;
  const auto program = LowerMutationOrThrow(
      "INSERT INTO Items(id,Name,Score) VALUES(9,'guarded',"
      "(SELECT deterministic_trace(7) FROM Items WHERE 0))",
      catalog, environment.Binder());
  EXPECT_EQ(0U, callback_count);
  EXPECT_EQ(1, std::ranges::count_if(program.instructions(), [&](const Instruction& instruction) {
              const auto* call = std::get_if<CallScalarInstruction>(&instruction);
              return call != nullptr && program.symbol(call->function) == "deterministic_trace";
            }));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(program, vfs, {}, environment.Vm())).changes);
  EXPECT_EQ(0U, callback_count);
  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, rows.size());
  EXPECT_EQ(9, rows.back().first);
  ASSERT_EQ(3U, rows.back().second.size());
  EXPECT_EQ(SqlValueType::Null, rows.back().second[2].type());
}

TEST(MutationLowering, SharesOriginalValuesSitesThroughMutationQueryHosts) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment environment;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  for (const std::string_view sql : {
           "INSERT INTO Items(id,Name,Score) VALUES(9,'original',"
           "(SELECT (VALUES(deterministic_trace(7)),(8)) AS v WHERE v))",
           "UPDATE Items SET Score=(SELECT (VALUES(deterministic_trace(7)),(8)) AS v WHERE v) "
           "WHERE id=9",
           "DELETE FROM Items WHERE id=9 AND "
           "(SELECT (VALUES(deterministic_trace(7)),(8)) AS v WHERE v)",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const auto program = LowerMutationOrThrow(sql, catalog, environment.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(program, vfs, {}, environment.Vm())).changes);
    EXPECT_EQ(1U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, SharesReachedOnceSitesAcrossGroupedOutputCopies) {
  const CustomEnvironment environment;
  callback_count = 0;
  const auto rows = Execute("SELECT deterministic_trace(7) FROM items GROUP BY id%2",
                            environment.Binder(), environment.Vm());
  ASSERT_EQ(2U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row[0], 7);
  }
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, KeepsNestedGroupedCompoundDefinitionsAcrossOuterReplay) {
  const CustomEnvironment environment;
  for (const bool eventful_second_arm : {false, true}) {
    SCOPED_TRACE(eventful_second_arm);
    const std::string sql =
        std::string{
            "SELECT (SELECT deterministic_trace(7) FROM items i GROUP BY i.id%2 "
            "HAVING max(i.id)>o.id UNION ALL SELECT "} +
        (eventful_second_arm ? "deterministic_trace(99)" : "99") +
        " FROM items j GROUP BY j.id%2) FROM items o GROUP BY o.id%2";
    callback_count = 0;
    const auto rows = Execute(sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(2U, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectInteger(row[0], 7);
    }
    EXPECT_EQ(1U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsGroupedOnceDefinitionsNestedAndOccurrenceOwned) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows;
    std::int64_t value = 7;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(deterministic_trace(7)) FROM items "
           "GROUP BY deterministic_trace(7),id",
           3, 3},
      Case{"SELECT deterministic_trace(7)+deterministic_trace(7) FROM items GROUP BY id%2", 2, 2,
           14},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY id%2 "
           "UNION ALL SELECT deterministic_trace(7) FROM items GROUP BY id%2 ORDER BY 1",
           2, 4},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY id%1", 1, 1},
      Case{"SELECT deterministic_trace(7) FROM items WHERE 0 GROUP BY id%2", 0, 0},
      Case{"SELECT (SELECT deterministic_trace(7) FROM items i GROUP BY i.id%2 "
           "HAVING max(i.id)>o.id) FROM items o GROUP BY o.id%2",
           1, 2},
      Case{"SELECT (SELECT deterministic_trace(7) FROM items i GROUP BY i.id%2 "
           "HAVING max(i.id)>o.id) IN (7,8) FROM items o GROUP BY o.id%2",
           2, 2, 1},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY id%2 HAVING max(id)>99", 0, 0},
      Case{"SELECT deterministic_trace(7)+deterministic_trace(7) FROM items GROUP BY id%2 "
           "HAVING deterministic_trace(7)",
           3, 2, 14},
      Case{"SELECT deterministic_trace(1 IN (1,2,3))+deterministic_trace(2) "
           "FROM items GROUP BY id%2",
           2, 2, 3},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectInteger(row[0], test.value);
    }
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsConstantFunctionSitesDistinctAndReachabilityLazy) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows = 3;
    std::optional<std::int64_t> value = 7;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(7)+deterministic_trace(7) FROM items", 2, 3, 14},
      Case{"SELECT deterministic_trace(7) AS v FROM items WHERE v", 2},
      Case{"SELECT coalesce(deterministic_trace(NULL),deterministic_trace(7)) FROM items", 2},
      Case{"SELECT iif(id>0,deterministic_trace(7),deterministic_trace(8)) FROM items", 1},
      Case{"SELECT deterministic_trace(NULL) FROM items", 1, 3, std::nullopt},
      Case{"SELECT deterministic_trace(7) FROM items WHERE 0", 0, 0},
      Case{"SELECT deterministic_trace(7) FROM items LIMIT 0", 0, 0},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY deterministic_trace(7)", 1, 1},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY deterministic_trace(7) HAVING 0", 1,
           0},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      if (test.value.has_value()) {
        ExpectInteger(row[0], *test.value);
      } else {
        EXPECT_EQ(SqlValueType::Null, row[0].type());
      }
    }
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesFactoringModesAcrossQueriesAndValuesProducers) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::vector<std::int64_t> rows;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(7) IN (7,8) FROM items", 3, {1, 1, 1}},
      Case{"SELECT 7 IN (7,deterministic_trace(8),9) FROM items", 1, {1, 1, 1}},
      Case{"SELECT deterministic_trace(7 IN (7,8,9)) FROM items", 1, {1, 1, 1}},
      Case{"SELECT (SELECT deterministic_trace(7)+items.id "
           "UNION ALL SELECT deterministic_trace(8)+items.id ORDER BY 1) FROM items",
           2,
           {8, 9, 10}},
      Case{"SELECT (SELECT deterministic_trace(7)+items.id "
           "UNION ALL SELECT deterministic_trace(8)+items.id ORDER BY 1) IN (8,9,10) FROM items",
           6,
           {1, 1, 1}},
      Case{"SELECT (SELECT sum(deterministic_trace(7)) FROM items) FROM items", 1, {21, 21, 21}},
      Case{"SELECT (SELECT sum(deterministic_trace(7)) FROM items) IN (21,22) FROM items",
           3,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) IN (7,8) FROM items",
           1,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(items.id)) IN (7,8) FROM items", 3, {1, 1, 1}},
      Case{"SELECT (VALUES(0),(deterministic_trace(7)) UNION ALL SELECT items.id "
           "LIMIT 1 OFFSET 1) IN (7,8) FROM items",
           1,
           {1, 1, 1}},
      Case{"SELECT (VALUES(items.id),(deterministic_trace(7)),(8) UNION ALL SELECT 9 "
           "LIMIT 1 OFFSET 1) IN (7,8) FROM items",
           1,
           {1, 1, 1}},
      Case{"SELECT deterministic_trace(id) FROM items", 3, {1, 2, 3}},
      Case{"SELECT volatile_counter() FROM items", 3, {1, 2, 3}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows.size(), rows.size());
    std::vector<std::int64_t> values;
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ASSERT_EQ(SqlValueType::Integer, row[0].type());
      values.push_back(TakeOptional(row[0].integer_value(), "expected an integer result"));
    }
    std::ranges::sort(values);
    EXPECT_EQ(test.rows, values);
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsEffectiveOuterOnProtectionForConstantFunctions) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
  };
  const std::array cases{
      Case{"SELECT a.id FROM items a LEFT JOIN items b ON deterministic_trace(7)", 9},
      Case{"SELECT a.id FROM items a LEFT JOIN items b ON deterministic_trace(7) WHERE b.id>0", 1},
      Case{"SELECT deterministic_trace(7) AS v FROM items a LEFT JOIN items b ON v", 2},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(9U, rows.size());
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST(PlanLowering, RetainsGeneratedOnceValuesAcrossCoroutineMovesResetAndFailure) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const CustomEnvironment environment;
  const auto attach = [&](Vm& vm, const SqlValue& value, bool fail) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(fail ? 1 : 0)));
    RequireStatus(vm.Bind(ParameterId{1}, value));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation, temporary}));
  };
  std::string text(128, 'a');
  std::string bytes(192, 'b');
  text[31] = '\0';
  bytes[31] = '\0';
  struct Case {
    std::string_view sql;
    std::size_t rows;
    std::size_t sites;
  };
  const std::array cases{
      Case{"SELECT iif(?1,deterministic_failing(),deterministic_trace(?2)) FROM items "
           "UNION ALL SELECT iif(?1,deterministic_failing(),deterministic_trace(?2)) FROM items "
           "ORDER BY 1",
           6, 2},
      Case{"SELECT iif(?1,deterministic_failing(),deterministic_trace(?2)) "
           "FROM items GROUP BY id%2",
           2, 1},
      Case{"SELECT (VALUES(iif(?1,deterministic_failing(),deterministic_trace(?2))),(8)) AS v "
           "FROM items WHERE v IS NOT NULL",
           3, 1},
      Case{"SELECT (VALUES(iif(?1,deterministic_failing(),deterministic_trace(?2))),(?2) "
           "UNION ALL SELECT ?2 ORDER BY 1) AS v FROM items WHERE v IS NOT NULL",
           3, 1},
      Case{"SELECT ?2 FROM items WHERE "
           "iif(?1,deterministic_failing(),deterministic_trace(?2))=?2",
           3, 1},
      Case{"SELECT ?2 FROM items WHERE "
           "iif(?1,deterministic_failing(),deterministic_trace(?2))=?2 "
           "UNION ALL SELECT ?2 FROM items WHERE "
           "iif(?1,deterministic_failing(),deterministic_trace(?2))=?2 ORDER BY 1",
           6, 2},
      Case{"SELECT ?2 FROM items WHERE "
           "(VALUES(iif(?1,deterministic_failing(),deterministic_trace(?2))=?2),(0))",
           3, 1},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto program = LowerOrThrow(test.sql, catalog, environment.Binder());
    ASSERT_EQ(0U, callback_count);
    Vm first = TakeValue(Vm::Create(program, environment.Vm()));
    attach(first, SqlValue::Integer(7), true);
    const auto failed = first.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_EQ(VmState::Error, first.state());
    EXPECT_TRUE(first.row().empty());
    EXPECT_EQ(1U, callback_count);
    RequireStatus(first.Reset());
    Vm second = TakeValue(Vm::Create(program, environment.Vm()));
    attach(first, SqlValue::Text(text), false);
    attach(second, SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes))), false);
    for (std::size_t row = 0; row < test.rows; ++row) {
      ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
      ASSERT_EQ(1U, first.row().size());
      EXPECT_EQ(text, TextBytes(first.row()[0]));
      ASSERT_EQ(VmStep::Row, TakeValue(second.Step()));
      ASSERT_EQ(1U, second.row().size());
      EXPECT_TRUE(std::ranges::equal(AsBytes(bytes), BlobBytes(second.row()[0])));
    }
    EXPECT_EQ(1U + 2U * test.sites, callback_count);
    EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    EXPECT_EQ(VmStep::Done, TakeValue(second.Step()));

    RequireStatus(first.Reset());
    attach(first, SqlValue::Text(text), false);
    ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
    ASSERT_EQ(1U, first.row().size());
    EXPECT_EQ(text, TextBytes(first.row()[0]));
    RequireStatus(first.Reset());
    EXPECT_TRUE(first.row().empty());
    attach(first, SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes))), false);
    for (std::size_t row = 0; row < test.rows; ++row) {
      ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
      ASSERT_EQ(1U, first.row().size());
      EXPECT_TRUE(std::ranges::equal(AsBytes(bytes), BlobBytes(first.row()[0])));
    }
    EXPECT_EQ(1U + 4U * test.sites, callback_count);
    EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    RequireStatus(first.DetachExecutionContext());
    RequireStatus(second.DetachExecutionContext());
  }
  RequireStatus(pager.EndRead());
}

TEST_F(ReadLoweringAggregateIntegration, UsesNativeSubtractionForGeneralUnaryMinus) {
  struct Case {
    std::string_view sql;
    bool negative;
  };
  for (const Case& test : {
           Case{"SELECT -'0.0'", false},
           Case{"SELECT -x'302e30'", false},
           Case{"SELECT -0.0", true},
           Case{"SELECT -((0.0))", true},
           Case{"SELECT -(+((+0.0)))", true},
           Case{"SELECT -(-0.0)", false},
           Case{"SELECT -(-(-0.0))", false},
           Case{"SELECT -(0.0 COLLATE BINARY)", false},
           Case{"SELECT -likely(0.0)", false},
           Case{"SELECT -(SELECT 0.0)", false},
           Case{"SELECT -(score-score) FROM items WHERE score IS NOT NULL GROUP BY score LIMIT 1",
                false},
       }) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(1U, rows[0].size());
    const auto value = rows[0][0].real_value();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(0.0, *value);
    EXPECT_EQ(test.negative, std::signbit(*value));
  }
  const std::array parameters{SqlValue::Real(0.0), SqlValue::Real(-0.0), SqlValue::Text("0.0"),
                              SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("0.0")))};
  for (const SqlValue& parameter : parameters) {
    const auto rows = Execute("SELECT -?1", BindEnvironment::Core(), VmEnvironment::Core(),
                              std::span{&parameter, 1U});
    ASSERT_EQ(1U, rows.size());
    const auto value = rows[0][0].real_value();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(0.0, *value);
    EXPECT_FALSE(std::signbit(*value));
  }
  const auto null = Execute("SELECT -NULL");
  ASSERT_EQ(1U, null.size());
  EXPECT_EQ(SqlValueType::Null, null[0][0].type());
  const std::array minimum{SqlValue::Integer(std::numeric_limits<std::int64_t>::min())};
  const auto overflow =
      Execute("SELECT -?1", BindEnvironment::Core(), VmEnvironment::Core(), minimum);
  ASSERT_EQ(1U, overflow.size());
  ExpectReal(overflow[0][0], 9223372036854775808.0);
  const auto folded_minimum = Execute("SELECT -(-9223372036854775808)");
  ASSERT_EQ(1U, folded_minimum.size());
  ExpectReal(folded_minimum[0][0], 9223372036854775808.0);
  const CustomEnvironment custom;
  callback_count = 0;
  const auto function = Execute("SELECT -deterministic_trace(0.0)", custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, function.size());
  const auto value = function[0][0].real_value();
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(0.0, *value);
  EXPECT_FALSE(std::signbit(*value));
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, GeneratesSignedIntegerAliasesFromTheirOriginalTokens) {
  struct Case {
    std::string_view sql;
    std::size_t rows = 3;
  };
  for (const Case& test : {
           Case{"SELECT 9223372036854775808 AS x FROM items WHERE typeof(-x)='integer'"},
           Case{"SELECT 9_223_372_036_854_775_808 AS x FROM items "
                "WHERE typeof(-(+x))='integer'"},
           Case{"SELECT 9223372036854775808 AS x FROM items "
                "WHERE (SELECT typeof(-x))='integer'"},
           Case{"SELECT 9223372036854775808 AS x FROM items "
                "GROUP BY x HAVING typeof(-x)='integer'",
                1},
           Case{"SELECT 9223372036854775808.0 AS x FROM items WHERE typeof(-x)='real'"},
           Case{"SELECT +9223372036854775808 AS x FROM items WHERE typeof(-x)='real'"},
           Case{"SELECT 9223372036854775808 AS x FROM items "
                "WHERE typeof(-(x COLLATE BINARY))='real'"},
           Case{"SELECT 0x8000000000000000 AS x FROM items WHERE 0 AND -x", 0},
       }) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(test.rows, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectReal(row[0], 9223372036854775808.0);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesSignedNumericKindsAndBoundaryBits) {
  const auto rows = Execute(
      "SELECT -7,-0x7fffffffffffffff,-0xffffffffffffffff,-9223372036854775809,"
      "-0.0,-5e-324,-(-5e-324),"
      "EXISTS(SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer')");
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(8U, rows[0].size());
  ExpectInteger(rows[0][0], -7);
  ExpectInteger(rows[0][1], -9223372036854775807LL);
  ExpectInteger(rows[0][2], 1);
  ExpectReal(rows[0][3], -9223372036854775808.0);
  for (const auto index : {4U, 5U, 6U}) {
    ASSERT_EQ(SqlValueType::Real, rows[0][index].type());
  }
  const auto zero = TakeOptional(rows[0][4].real_value(), "expected signed REAL zero");
  EXPECT_EQ(0.0, zero);
  EXPECT_TRUE(std::signbit(zero));
  EXPECT_EQ(-std::numeric_limits<double>::denorm_min(), rows[0][5].real_value());
  EXPECT_EQ(std::numeric_limits<double>::denorm_min(), rows[0][6].real_value());
  ExpectInteger(rows[0][7], 1);
}

TEST(PlanLowering, OwnsSignedConstantsAcrossPlanRetirementAndVmReset) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 142}));
  BytecodeProgram original = [&catalog] {
    const std::string sql =
        "SELECT 9223372036854775808 AS x,iif(?1,-0.0,-5e-324) "
        "WHERE typeof(-x)='integer'";
    return LowerOrThrow(sql, catalog);
  }();
  const BytecodeProgram program = std::move(original);
  Vm first = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  Vm second = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(first.Bind(ParameterId{0}, SqlValue::Integer(1)));
  RequireStatus(second.Bind(ParameterId{0}, SqlValue::Integer(0)));
  for (const auto pass : {0, 1}) {
    SCOPED_TRACE(pass);
    RequireStatus(
        first.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    RequireStatus(second.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation}));
    ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
    ASSERT_EQ(VmStep::Row, TakeValue(second.Step()));
    ASSERT_EQ(2U, first.row().size());
    ASSERT_EQ(2U, second.row().size());
    ExpectReal(first.row()[0], 9223372036854775808.0);
    ExpectReal(second.row()[0], 9223372036854775808.0);
    const auto zero = TakeOptional(first.row()[1].real_value(), "expected owned negative zero");
    EXPECT_EQ(0.0, zero);
    EXPECT_TRUE(std::signbit(zero));
    EXPECT_EQ(-std::numeric_limits<double>::denorm_min(), second.row()[1].real_value());
    EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    EXPECT_EQ(VmStep::Done, TakeValue(second.Step()));
    RequireStatus(first.Reset());
    RequireStatus(second.Reset());
    EXPECT_FALSE(first.has_execution_context());
    EXPECT_FALSE(second.has_execution_context());
  }
  RequireStatus(pager.EndRead());

  const PhysicalPlan plan = OptimizeOrThrow("SELECT -0.0", TestCatalog());
  ProgramLimits limits;
  limits.maximum_constants = 1;
  const auto limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* cause = limited.error().program_error();
  ASSERT_NE(nullptr, cause);
  EXPECT_EQ(ProgramErrorCode::ConstantLimitExceeded, cause->code);
  EXPECT_TRUE(LowerPlan(plan).has_value());
}

TEST(PlanLowering, RejectsSignedHexadecimalMinimumAtGeneratedValueSites) {
  struct Case {
    std::string_view sql;
    bool mutation = false;
    std::string_view token = "0x8000000000000000";
  };
  const auto read_catalog = TestCatalog();
  const auto mutation_catalog = MutationCatalog();
  for (const Case& test : {
           Case{"SELECT -0x8000000000000000"},
           Case{"SELECT -((0x8_000_0000_0000_0000))", false, "0x8_000_0000_0000_0000"},
           Case{"SELECT -(+0x8000000000000000)"},
           Case{"SELECT 0x8000000000000000 AS x FROM items WHERE -x"},
           Case{"SELECT -0x8000000000000000 FROM items WHERE 0"},
           Case{"SELECT EXISTS(SELECT 0x8000000000000000 AS x GROUP BY -x)"},
           Case{"INSERT INTO Items(id) VALUES(-0x8000000000000000)", true},
           Case{"UPDATE Items SET Score=-0x8000000000000000 WHERE 0", true},
           Case{"DELETE FROM Items WHERE -0x8000000000000000", true},
       }) {
    SCOPED_TRACE(test.sql);
    const auto failed = test.mutation
                            ? LowerPlan(OptimizeMutationOrThrow(test.sql, mutation_catalog))
                            : LowerPlan(OptimizeOrThrow(test.sql, read_catalog));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::LiteralMaterialization, failed.error().code);
    EXPECT_EQ(ErrorCode::Generic, failed.error().base_error_code());
    EXPECT_EQ("hex literal too big: -0x8000000000000000", failed.error().detail);
    const auto* cause = failed.error().bind_error();
    ASSERT_NE(nullptr, cause);
    EXPECT_EQ(BindErrorCode::InvalidLiteral, cause->code);
    EXPECT_TRUE(cause->value_requirement);
    EXPECT_EQ(test.sql.find(test.token), cause->span.begin().value());
    EXPECT_EQ(test.token.size(), cause->span.length().value());
  }
}

TEST(MutationLowering, MaterializesSignedNumericAliasesInMutationQueries) {
  const auto catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto insert = LowerMutationOrThrow(
      "INSERT INTO Items(id,Name,Score) VALUES(1,'signed',"
      "(SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer'))",
      catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs)).changes);
  {
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].second.size());
    ExpectReal(rows[0].second[2], 9223372036854775808.0);
  }
  const auto update = LowerMutationOrThrow(
      "UPDATE Items SET Name=iif(EXISTS("
      "SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer'),"
      "'updated','wrong') WHERE id=1",
      catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(update, vfs)).changes);
  {
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].second.size());
    EXPECT_EQ("updated", TextBytes(rows[0].second[1]));
    ExpectReal(rows[0].second[2], 9223372036854775808.0);
  }
  const auto deletion = LowerMutationOrThrow(
      "DELETE FROM Items WHERE EXISTS("
      "SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer')",
      catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(deletion, vfs)).changes);
  EXPECT_TRUE(ReadMutationRows(vfs).empty());
}

TEST_F(ReadLoweringAggregateIntegration, KeepsUnaryConstructionBeforeAliasReplacement) {
  struct Case {
    std::string_view sql;
    std::string_view sign;
    bool existence = false;
  };
  const CustomEnvironment custom;
  for (const Case& test : {
           Case{"SELECT 0.0 AS x WHERE trace_zero_sign(-x)", "negative"},
           Case{"SELECT +0.0 AS x WHERE trace_zero_sign(-x)", "positive"},
           Case{"SELECT -0.0 AS x WHERE trace_zero_sign(-x)", "positive"},
           Case{"SELECT 0.0 COLLATE BINARY AS x WHERE trace_zero_sign(-x)", "positive"},
           Case{"SELECT 0.0 AS x WHERE trace_zero_sign(-(+x))", "negative"},
           Case{"SELECT +0.0 AS x WHERE trace_zero_sign(-(+x))", "positive"},
           Case{"SELECT EXISTS(SELECT -0.0 AS x WHERE trace_zero_sign(-x))", "positive", true},
       }) {
    SCOPED_TRACE(test.sql);
    callback_trace.clear();
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, callback_trace.size());
    EXPECT_EQ(test.sign, callback_trace[0]);
    if (test.existence) {
      ASSERT_EQ(1U, rows.size());
      ExpectInteger(rows[0][0], 0);
    } else {
      EXPECT_TRUE(rows.empty());
    }
  }
}

TEST(MutationLowering, SharesGeneralUnarySubtractionAcrossInsertAndUpdate) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  for (const auto sql : {
           "INSERT INTO Items(id,Name,Score) VALUES(1,'zero',trace_zero_sign(-'0.0'))",
           "UPDATE Items SET Score=trace_zero_sign(-Score) WHERE id=1",
       }) {
    SCOPED_TRACE(sql);
    callback_trace.clear();
    const auto program = LowerMutationOrThrow(sql, catalog, custom.Binder());
    EXPECT_TRUE(callback_trace.empty());
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(program, vfs, {}, custom.Vm())).changes);
    EXPECT_EQ((std::vector<std::string>{"positive"}), callback_trace);
  }
}

TEST(PlanLowering, SelectsNativeInListsAndTracksNullsOnlyForDistinctDestinations) {
  struct Case {
    std::string_view sql;
    std::size_t relations;
    bool track_nulls;
  };
  const std::array cases{
      Case{.sql = "SELECT ?1 IN (1,2)", .relations = 0, .track_nulls = false},
      Case{.sql = "SELECT id IN (1,id,3) FROM items", .relations = 0, .track_nulls = false},
      Case{.sql = "SELECT ?1 IN (1,2,3)", .relations = 1, .track_nulls = true},
      Case{.sql = "SELECT 1 WHERE ?1 IN (1,2,3)", .relations = 1, .track_nulls = false},
      Case{.sql = "SELECT 1 WHERE ?1 NOT IN (1,2,3)", .relations = 1, .track_nulls = true},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto program = LowerOrThrow(test_case.sql, TestCatalog());
    ASSERT_EQ(test_case.relations, program.relations().size());
    if (!program.relations().empty()) {
      EXPECT_EQ(RelationPurpose::ReusableMembership, program.relations().front().relation_purpose);
      EXPECT_EQ(test_case.track_nulls, program.relations().front().track_nulls);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesNativeInCallbackOrderAndShortCircuiting) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::vector<std::string> trace;
    bool is_null = false;
  };
  const std::array cases{
      Case{.sql = "SELECT trace_argument(1) IN (1,stable_trace_key(2),3)",
           .trace = {"key", "argument"}},
      Case{.sql = "SELECT trace_argument(1) IN (1,stable_trace_key(2))", .trace = {"argument"}},
      Case{.sql = "SELECT trace_argument(1) IN (stable_trace_key(1))",
           .trace = {"argument", "key"}},
      Case{.sql = "SELECT 1 IN (1,trace_key(2),3)", .trace = {}},
      Case{.sql = "SELECT NULL IN (trace_key(1),trace_key(2))",
           .trace = {"key", "key"},
           .is_null = true},
  };
  for (const auto& test_case : cases) {
    callback_trace.clear();
    const auto rows = Execute(test_case.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(1U, rows.size());
    if (test_case.is_null) {
      EXPECT_EQ(SqlValueType::Null, rows[0][0].type());
    } else {
      ExpectInteger(rows[0][0], 1);
    }
    EXPECT_EQ(test_case.trace, callback_trace);
  }
}

TEST_F(ReadLoweringAggregateIntegration,
       KeepsNativeInCachesOccurrenceOwnedAcrossCallsAndCoroutines) {
  OpenFixture(MembershipFixturePath());
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t relations;
  };
  const std::array cases{
      Case{.sql = "SELECT x IN (1,deterministic_trace(2),3) AS v FROM t WHERE v",
           .calls = 2,
           .relations = 2},
      Case{.sql = "SELECT x IN (1,deterministic_trace(2),3) AS v FROM t ORDER BY v",
           .calls = 1,
           .relations = 1},
      Case{.sql = "SELECT x,(SELECT x IN (1,deterministic_trace(2),3)) FROM t",
           .calls = 1,
           .relations = 1},
      Case{.sql = "SELECT x IN (1,deterministic_trace(2),3) FROM t "
                  "UNION SELECT x IN (1,deterministic_trace(2),3) FROM t ORDER BY 1",
           .calls = 2,
           .relations = 2},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto program = LowerOrThrow(test_case.sql, catalog(), environment.Binder());
    EXPECT_EQ(test_case.relations, program.relations().size());
    callback_count = 0;
    const auto rows = Execute(test_case.sql, environment.Binder(), environment.Vm());
    EXPECT_FALSE(rows.empty());
    EXPECT_EQ(test_case.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesNativeInLateErrorsAndUnreachedListLaziness) {
  const CustomEnvironment environment;
  callback_count = 0;
  const auto skipped = Execute(
      "SELECT 1 IN (1,deterministic_failing()),"
      "1 IN (1,failing(),3),failing() IN (),"
      "iif(0,1 IN (1,deterministic_failing(),3),99)",
      environment.Binder(), environment.Vm());
  ASSERT_EQ(1U, skipped.size());
  ExpectInteger(skipped[0][0], 1);
  ExpectInteger(skipped[0][1], 1);
  ExpectInteger(skipped[0][2], 0);
  ExpectInteger(skipped[0][3], 99);
  EXPECT_EQ(0U, callback_count);
  for (const auto sql : {"SELECT 1 IN (1,deterministic_failing(),3)",
                         "SELECT NULL IN (1,deterministic_failing())"}) {
    callback_count = 0;
    EXPECT_THROW(static_cast<void>(Execute(sql, environment.Binder(), environment.Vm())),
                 std::runtime_error);
    EXPECT_EQ(1U, callback_count);
  }
}

TEST(PlanLowering, AppliesNativeColumnArgumentHintsBeforeNonlocalValueLimits) {
  constexpr std::size_t kValueLimit = 64U;
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto program =
      LowerOrThrow("SELECT typeof(value),length(value) FROM storage_values WHERE id=11", catalog);
  Vm vm = TakeValue(
      Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = kValueLimit}));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  const auto row = vm.Step();
  ASSERT_TRUE(row.has_value()) << row.error().ToString();
  ASSERT_EQ(VmStep::Row, *row);
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ("blob", TextBytes(vm.row()[0]));
  ExpectInteger(vm.row()[1], 2'000);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, PreservesColumnHintFallbackAndCapturedPhases) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  struct Case {
    std::string_view sql;
    bool too_large = false;
    std::optional<std::string_view> text{};
    std::optional<std::int64_t> integer{};
  };
  const std::array cases{
      Case{.sql = "SELECT typeof(value) FROM storage_values WHERE id=10", .text = "text"},
      Case{.sql = "SELECT length(value) FROM storage_values WHERE id=10", .too_large = true},
      Case{.sql = "SELECT typeof(coalesce(value,NULL)) FROM storage_values WHERE id=11",
           .too_large = true},
      Case{.sql = "SELECT length(value) FROM storage_values WHERE id=5", .integer = 4},
      Case{.sql = "SELECT typeof(score) FROM items WHERE id=2", .text = "real"},
      Case{.sql = "SELECT count(*),typeof(value) FROM storage_values WHERE id=11",
           .too_large = true},
      Case{.sql = "SELECT (SELECT typeof(o.value)) FROM storage_values o WHERE id=11",
           .text = "blob"},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto program = LowerOrThrow(test_case.sql, catalog);
    Vm vm =
        TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 64U}));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    const auto row = vm.Step();
    if (test_case.too_large) {
      ASSERT_FALSE(row.has_value());
      EXPECT_EQ(ErrorCode::TooLarge, row.error().code());
      EXPECT_TRUE(vm.row().empty());
    } else {
      ASSERT_TRUE(row.has_value()) << row.error().ToString();
      ASSERT_EQ(VmStep::Row, *row);
      ASSERT_EQ(1U, vm.row().size());
      if (test_case.text.has_value()) {
        EXPECT_EQ(*test_case.text, TextBytes(vm.row()[0]));
      } else {
        ASSERT_TRUE(test_case.integer.has_value());
        ExpectInteger(vm.row()[0], *test_case.integer);
      }
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    }
    RequireStatus(vm.DetachExecutionContext());
  }
  RequireStatus(pager.EndRead());
}

class ColumnOverrideBinary final : public Collation {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return BinaryCollation().name(); }
  [[nodiscard]] std::weak_ordering Compare(Utf8View left, Utf8View right) const noexcept override {
    return BinaryCollation().Compare(left, right);
  }
};

class ColumnOverrideProbe final {
 public:
  explicit ColumnOverrideProbe(const Collation& collation) noexcept { collation_ = &collation; }
  ColumnOverrideProbe(const ColumnOverrideProbe&) = delete;
  ColumnOverrideProbe& operator=(const ColumnOverrideProbe&) = delete;
  ~ColumnOverrideProbe() { collation_ = nullptr; }

  [[nodiscard]] static Result<SqlValue> Invoke(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments) {
    ++callback_count;
    if (&context.collation() != collation_ || arguments.size() != 1U ||
        !arguments[0].blob_value().has_value() || arguments[0].blob_value()->size() != 2'000U) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "column override received incomplete arguments"));
    }
    return SqlValue::Integer(static_cast<std::int64_t>(arguments[0].blob_value()->size()));
  }

 private:
  static inline const Collation* collation_ = nullptr;
};

TEST(PlanLowering, GivesRuntimeColumnFunctionOverridesRealBytesAndTheRegisteredCollation) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto program =
      LowerOrThrow("SELECT typeof(value),length(value) FROM storage_values WHERE id=11", catalog);
  EXPECT_EQ(2, std::ranges::count_if(program.instructions(), [](const auto& instruction) {
              return std::holds_alternative<CallColumnScalarInstruction>(instruction);
            }));
  const std::array functions{
      ScalarFunction{"typeof", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::Required, ColumnOverrideProbe::Invoke},
      ScalarFunction{"length", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::Required, ColumnOverrideProbe::Invoke},
  };
  const FunctionRegistry registry{functions};
  const ColumnOverrideBinary binary;
  const std::array<const Collation*, 2> collations{&binary, &NoCaseCollation()};
  const VmEnvironment environment{registry, collations};
  {
    const ColumnOverrideProbe probe{binary};
    callback_count = 0;
    Vm vm = TakeValue(Vm::Create(program, environment));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(2U, vm.row().size());
    ExpectInteger(vm.row()[0], 2'000);
    ExpectInteger(vm.row()[1], 2'000);
    EXPECT_EQ(2U, callback_count);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.DetachExecutionContext());
    callback_count = 0;
    Vm limited = TakeValue(Vm::Create(program, environment, VmLimits{.maximum_value_bytes = 64U}));
    RequireStatus(limited.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation}));
    const auto failed = limited.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::TooLarge, failed.error().code());
    EXPECT_EQ(0U, callback_count);
    RequireStatus(limited.DetachExecutionContext());
  }
  const auto custom =
      LowerOrThrow("SELECT length(value COLLATE NOCASE) FROM storage_values WHERE id=11", catalog,
                   BindEnvironment{registry, collations, 0});
  EXPECT_FALSE(std::ranges::any_of(custom.instructions(), [](const auto& instruction) {
    return std::holds_alternative<CallColumnScalarInstruction>(instruction);
  }));
  {
    const ColumnOverrideProbe probe{NoCaseCollation()};
    const auto rows = ExecuteRows(custom, *database, catalog->version().generation, environment);
    ASSERT_EQ(1U, rows.size());
    ExpectInteger(rows[0][0], 2'000);
  }
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, SkipsOnlyUnneededPayloadReadsAndPreservesHeaderErrorsAndRetry) {
  test::WritePagerFixedVfs vfs{false};
  const auto catalog = InitializeCorrelatedSourceDatabase(vfs);
  [[maybe_unused]] const auto updated = TakeValue(ExecuteMutationProgram(
      LowerMutationOrThrow("UPDATE Items SET Score=1.0 WHERE id=1", catalog), vfs));
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto metadata =
      LowerOrThrow("SELECT typeof(Name),length(Name),typeof(Score) FROM Items WHERE id=1", catalog);
  {
    Vm cold = TakeValue(Vm::Create(metadata, VmEnvironment::Core()));
    RequireStatus(
        cold.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    vfs.FailDatabaseReadAfter(0, ErrorCode::Io);
    const auto failed = cold.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_TRUE(cold.row().empty());
    RequireStatus(cold.DetachExecutionContext());
  }
  {
    auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
    ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
    ASSERT_FALSE(TakeValue(cursor.payload()).is_fully_local());
  }
  const auto reads = vfs.total_database_reads();
  const auto pins = pager.cache_pin_count();
  vfs.FailDatabaseReadAfter(0, ErrorCode::Io);
  Vm vm = TakeValue(Vm::Create(metadata, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(3U, vm.row().size());
  EXPECT_EQ("blob", TextBytes(vm.row()[0]));
  ExpectInteger(vm.row()[1], 4'096);
  EXPECT_EQ("real", TextBytes(vm.row()[2]));
  EXPECT_EQ(reads, vfs.total_database_reads());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  EXPECT_EQ(pins, pager.cache_pin_count());
  RequireStatus(vm.DetachExecutionContext());
  const auto ordinary = LowerOrThrow("SELECT Name FROM Items WHERE id=1", catalog);
  Vm full = TakeValue(Vm::Create(ordinary, VmEnvironment::Core()));
  RequireStatus(
      full.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  const auto failed = full.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_TRUE(full.row().empty());
  EXPECT_EQ(pins, pager.cache_pin_count());
  RequireStatus(full.Reset());
  RequireStatus(
      full.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  ASSERT_EQ(VmStep::Row, TakeValue(full.Step()));
  EXPECT_EQ(4'096U, BlobBytes(full.row()[0]).size());
  EXPECT_EQ(VmStep::Done, TakeValue(full.Step()));
  RequireStatus(full.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesUnconstrainedNoncoveringOrderedIndexSources) {
  for (const bool reverse : {false, true}) {
    const std::string sql =
        std::string{"SELECT Score FROM Items ORDER BY Name "} + (reverse ? "DESC" : "ASC");
    SCOPED_TRACE(sql);
    const auto plan = OptimizeOrThrow(sql, catalog());
    const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes().front().payload);
    ASSERT_NE(nullptr, index);
    EXPECT_FALSE(index->covering);
    EXPECT_TRUE(index->equalities.empty());
    EXPECT_FALSE(index->range.has_value());
    EXPECT_EQ(reverse ? PhysicalScanDirection::Reverse : PhysicalScanDirection::Forward,
              index->direction);
    const auto rows = Execute(sql);
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(3.0, rows[1][0].real_value());
    EXPECT_EQ(1.5, rows[reverse ? 2U : 0U][0].real_value());
    EXPECT_EQ(SqlValueType::Null, rows[reverse ? 0U : 2U][0].type());
  }
}

TEST_F(ReadLoweringAggregateIntegration, ShortCircuitsDeadLogicalPredicateBranches) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT id FROM items WHERE id>0 OR failing() ORDER BY id",
                            custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ShortCircuitsDeadIifConditionBranches) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT iif(id>0 OR failing(),id,0) FROM items ORDER BY id",
                            custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ShortCircuitsDeadAggregateFilterBranches) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(*) FILTER (WHERE id>0 OR failing()),"
      "count(DISTINCT id) FILTER (WHERE id>0 OR failing()),"
      "group_concat(id ORDER BY id) FILTER (WHERE id>0 OR failing()) FROM items",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[0][1].integer_value());
  EXPECT_EQ("1,2,3", TextBytes(rows[0][2]));
  EXPECT_EQ(0U, callback_count);

  const auto grouped = Execute(
      "SELECT name,count(*) FILTER (WHERE id>0 OR failing()) "
      "FROM items GROUP BY name ORDER BY name",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, grouped.size());
  for (const auto& row : grouped) {
    EXPECT_EQ(1, row[1].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, PreservesPredicateTruthTestNullSemantics) {
  const CustomEnvironment custom;
  for (const std::string_view sql : {
           "SELECT 1 WHERE (1 OR failing()) IS TRUE",
           "SELECT 1 WHERE (0 AND failing()) IS NOT TRUE",
           "SELECT 1 WHERE (0 AND failing()) IS FALSE",
           "SELECT 1 WHERE (1 OR failing()) IS NOT FALSE",
           "SELECT 1 WHERE NULL IS NOT TRUE",
           "SELECT 1 WHERE NULL IS NOT FALSE",
       }) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
  }
  for (const std::string_view sql : {
           "SELECT 1 WHERE NULL IS TRUE",
           "SELECT 1 WHERE NULL IS FALSE",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(Execute(sql, custom.Binder(), custom.Vm()).empty());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, MatchesConditionalQueryOperandScheduling) {
  const CustomEnvironment custom;
  for (const std::string_view sql : {
           "SELECT 1 WHERE (SELECT failing()) OR 1",
           "SELECT 1 WHERE (SELECT failing())=NULL",
           "SELECT 1 WHERE NULL=(SELECT failing())",
           "SELECT 1 WHERE (SELECT NULL)=(SELECT failing())",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    if (sql == std::string_view{"SELECT 1 WHERE (SELECT failing()) OR 1"}) {
      ASSERT_EQ(1U, rows.size());
    } else {
      EXPECT_TRUE(rows.empty());
    }
    EXPECT_EQ(0U, callback_count);
  }

  callback_count = 0;
  EXPECT_THROW(static_cast<void>(
                   Execute("SELECT 1 WHERE (SELECT failing())=1", custom.Binder(), custom.Vm())),
               std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_THROW(static_cast<void>(Execute("SELECT 1 WHERE (SELECT failing()) IS NULL",
                                         custom.Binder(), custom.Vm())),
               std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT 1 FROM items WHERE id=1 AND (SELECT failing())=name",
                                custom.Binder(), custom.Vm())),
      std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_TRUE(Execute("SELECT 1 FROM items WHERE id=3 AND (SELECT failing())=score",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const auto null_extended = Execute(
      "SELECT iif(b.name=(SELECT failing()+a.id),1,0) "
      "FROM items a LEFT JOIN items b ON b.id<0 ORDER BY a.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, null_extended.size());
  for (const auto& row : null_extended) {
    EXPECT_EQ(0, row[0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, UsesNativeConstructionFlagsForConditionalQueryOrder) {
  struct Case {
    std::string_view sql;
    std::vector<std::string> trace;
    std::size_t rows;
  };
  const std::array cases{
      Case{"SELECT 7 WHERE ((SELECT trace_argument(10)) COLLATE BINARY) OR trace_key(1)",
           {"argument"},
           1},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE q OR trace_key(1) LIMIT 1 OFFSET 1",
           {"key"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE +q OR trace_key(1) LIMIT 1 OFFSET 1",
           {"argument"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q "
           "WHERE likely(q) OR trace_key(1) LIMIT 1 OFFSET 1",
           {"argument"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q "
           "WHERE (q+0) OR trace_key(1) LIMIT 1 OFFSET 1",
           {"argument"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE q=NULL", {"argument"}, 0},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE NULL=q", {"argument"}, 0},
      Case{"SELECT 7 WHERE ((SELECT trace_argument(10)) COLLATE BINARY)=NULL", {"argument"}, 0},
      Case{"SELECT 7 WHERE (+(SELECT trace_argument(10)))=NULL", {}, 0},
  };
  const CustomEnvironment custom;
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_trace.clear();
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    EXPECT_EQ(test.rows, rows.size());
    EXPECT_EQ(test.trace, callback_trace);
  }
}

TEST(ReadLowering, RetainsOriginalChildrenAndFlagsWhenRecursiveSelectionKeepsTheParent) {
  for (const std::string_view sql : {
           "SELECT (?1 OR 0) OR (?2 AND 1)",
           "SELECT ((SELECT ?1) OR 0) OR (?2 AND 1)",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, TestCatalog());
    const auto expressions = plan.logical_plan().bound_select().expressions();
    const auto results = plan.logical_plan().bound_select().result_columns();
    ASSERT_EQ(1U, results.size());
    const auto root = results[0].expression;
    const auto parent = std::get<BoundBinaryExpression>(expressions[root.value()].payload);
    const auto left = std::get<BoundBinaryExpression>(expressions[parent.left.value()].payload);
    const auto right = std::get<BoundBinaryExpression>(expressions[parent.right.value()].payload);
    const auto flags = expressions[root.value()].properties.has_subquery_flag;
    for (int attempt = 0; attempt < 2; ++attempt) {
      const auto lowered = LowerPlan(plan);
      ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
      const auto& retained = std::get<BoundBinaryExpression>(expressions[root.value()].payload);
      EXPECT_EQ(parent.left, retained.left);
      EXPECT_EQ(parent.right, retained.right);
      EXPECT_EQ(left.left,
                std::get<BoundBinaryExpression>(expressions[parent.left.value()].payload).left);
      EXPECT_EQ(left.right,
                std::get<BoundBinaryExpression>(expressions[parent.left.value()].payload).right);
      EXPECT_EQ(right.left,
                std::get<BoundBinaryExpression>(expressions[parent.right.value()].payload).left);
      EXPECT_EQ(right.right,
                std::get<BoundBinaryExpression>(expressions[parent.right.value()].payload).right);
      EXPECT_EQ(flags, expressions[root.value()].properties.has_subquery_flag);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, MatchesNativeLogicalQueryValueCallbackWork) {
  struct Case {
    std::string_view sql;
    std::vector<std::string> trace;
    std::optional<std::int64_t> value;
  };
  const std::array cases{
      Case{"SELECT trace_argument(10) OR (0 OR 1)", {}, 1},
      Case{"SELECT (1 OR 1) OR trace_key(0)", {}, 1},
      Case{"SELECT (SELECT trace_argument(10)) OR (0 OR 1)", {}, 1},
      Case{"SELECT trace_argument(10) OR ((SELECT trace_key(0)) OR 1)", {}, 1},
      Case{"SELECT trace_argument(0) OR (trace_key(1) OR 0)", {"argument", "key"}, 1},
      Case{"SELECT trace_argument(NULL) OR (trace_filter(0) AND 1)",
           {"argument", "filter"},
           std::nullopt},
      Case{"SELECT (SELECT trace_argument(10)) OR trace_key(1)", {"key"}, 1},
      Case{"SELECT trace_key(1) OR (SELECT trace_argument(10))", {"key"}, 1},
      Case{"SELECT (SELECT trace_argument(10)) AND trace_filter(0)", {"filter"}, 0},
      Case{"SELECT trace_filter(0) AND (SELECT trace_argument(10))", {"filter"}, 0},
      Case{"SELECT (SELECT trace_key(1)) OR (SELECT trace_argument(10))", {"key"}, 1},
      Case{"SELECT (SELECT trace_filter(0)) AND (SELECT trace_argument(10))", {"filter"}, 0},
      Case{"SELECT trace_argument(10) OR trace_key(1)", {"argument", "key"}, 1},
      Case{"SELECT NULL OR (SELECT trace_filter(0))", {"filter"}, std::nullopt},
      Case{"SELECT NULL AND (SELECT trace_key(1))", {"key"}, std::nullopt},
      Case{"SELECT ((SELECT trace_argument(10)) COLLATE BINARY) OR trace_key(1)",
           {"argument", "key"},
           1},
      Case{"SELECT trace_key(1) OR ((SELECT trace_argument(10)) COLLATE BINARY)",
           {"key", "argument"},
           1},
      Case{"SELECT (+(SELECT trace_argument(10))) OR trace_key(1)", {"key"}, 1},
      Case{"SELECT likely((SELECT trace_argument(10))) OR trace_key(1)", {"key"}, 1},
      Case{"SELECT trace_argument(-12) OR (SELECT failing())", {"argument"}, 1},
      Case{"SELECT trace_argument(NULL) OR (SELECT trace_key(0))",
           {"argument", "key"},
           std::nullopt},
  };
  const CustomEnvironment custom;
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_trace.clear();
    callback_count = 0;
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(1U, rows[0].size());
    if (test.value.has_value()) {
      ExpectInteger(rows[0][0], *test.value);
    } else {
      EXPECT_EQ(SqlValueType::Null, rows[0][0].type());
    }
    EXPECT_EQ(test.trace, callback_trace);
    EXPECT_EQ(0U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsScalarValuesAndConstantGuardsEager) {
  const CustomEnvironment custom;
  callback_count = 0;
  EXPECT_THROW(static_cast<void>(
                   Execute("SELECT id>0 OR failing() FROM items", custom.Binder(), custom.Vm())),
               std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT id FROM items WHERE id<0 AND deterministic_failing()",
                                custom.Binder(), custom.Vm())),
      std::runtime_error);
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsEmptyRowIdRangeBeforeResidualErrors) {
  EXPECT_TRUE(Execute("SELECT id FROM items "
                      "WHERE (NULL OR abs(id-id-9223372036854775807-1)) AND id<0 "
                      "ORDER BY id")
                  .empty());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesRowIdRangesAcrossAggregateConsumers) {
  const auto global = Execute("SELECT count(),sum(id) FROM items WHERE id>1 AND id<=3");
  ASSERT_EQ(1U, global.size());
  EXPECT_EQ(2, global[0][0].integer_value());
  EXPECT_EQ(5, global[0][1].integer_value());

  const auto extremum = Execute("SELECT max(id) FROM items WHERE id<3");
  ASSERT_EQ(1U, extremum.size());
  EXPECT_EQ(2, extremum[0][0].integer_value());

  const auto grouped = Execute("SELECT id,count() FROM items WHERE id>=2 GROUP BY id ORDER BY id");
  ASSERT_EQ(2U, grouped.size());
  EXPECT_EQ(2, grouped[0][0].integer_value());
  EXPECT_EQ(1, grouped[0][1].integer_value());
  EXPECT_EQ(3, grouped[1][0].integer_value());
  EXPECT_EQ(1, grouped[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesRowIdRangesAcrossCompoundArms) {
  const auto rows = Execute(
      "SELECT id FROM items WHERE id<3 "
      "UNION ALL SELECT id FROM items WHERE id>2 ORDER BY id");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[2][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, UsesRowIdAccessInDemandOneCompoundArms) {
  const auto client = Execute("SELECT id FROM items WHERE id<3 UNION SELECT 99 LIMIT 1");
  ASSERT_EQ(1U, client.size());
  EXPECT_EQ(1, client[0][0].integer_value());

  const auto point = Execute("SELECT id FROM items WHERE id=1 UNION SELECT 99 LIMIT 1");
  ASSERT_EQ(1U, point.size());
  EXPECT_EQ(1, point[0][0].integer_value());

  const auto filtered = Execute(
      "SELECT id FROM items WHERE id<4 AND name='missing' "
      "UNION SELECT 99 LIMIT 1");
  ASSERT_EQ(1U, filtered.size());
  EXPECT_EQ(99, filtered[0][0].integer_value());

  const auto exists = Execute(
      "SELECT EXISTS(SELECT id FROM items WHERE id<0 "
      "UNION SELECT id FROM items WHERE id<0 LIMIT 1)");
  ASSERT_EQ(1U, exists.size());
  EXPECT_EQ(0, exists[0][0].integer_value());
  const auto point_exists = Execute(
      "SELECT EXISTS(SELECT id FROM items WHERE id=99 "
      "UNION SELECT id FROM items WHERE id=98 LIMIT 1)");
  ASSERT_EQ(1U, point_exists.size());
  EXPECT_EQ(0, point_exists[0][0].integer_value());

  const auto scalar = Execute(
      "SELECT (SELECT id FROM items WHERE id<0 "
      "UNION SELECT id FROM items WHERE id<0 LIMIT 1)");
  ASSERT_EQ(1U, scalar.size());
  EXPECT_EQ(SqlValueType::Null, scalar[0][0].type());
  const auto point_scalar = Execute(
      "SELECT (SELECT id FROM items WHERE id=99 "
      "UNION SELECT id FROM items WHERE id=98 LIMIT 1)");
  ASSERT_EQ(1U, point_scalar.size());
  EXPECT_EQ(SqlValueType::Null, point_scalar[0][0].type());
}

TEST_F(ReadLoweringAggregateIntegration, UsesUniqueShortcutsAcrossOrdinaryCompoundCores) {
  for (const std::string_view sql :
       {"SELECT DISTINCT id FROM items WHERE name=(SELECT name FROM items WHERE id=1)",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1)",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "LIMIT 1",
        "SELECT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "UNION SELECT 99,NULL LIMIT +1",
        "SELECT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "UNION ALL SELECT 99,NULL ORDER BY 1 LIMIT 1"}) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
  }
  for (const std::string_view sql :
       {"SELECT DISTINCT id,score FROM items WHERE name='missing'",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=99)",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "AND id<0"}) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(Execute(sql).empty());
  }

  const auto compound = Execute(
      "SELECT id FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
      "UNION ALL SELECT count() FROM items WHERE id=99");
  ASSERT_EQ(2U, compound.size());
  EXPECT_EQ(1, compound[0][0].integer_value());
  EXPECT_EQ(0, compound[1][0].integer_value());
}

TEST_F(ReadLoweringJoin, EvaluatesNativeAccessKeysOncePerOuterRow) {
  const CustomEnvironment custom;
  for (const std::string_view sql :
       {"SELECT count() FROM items a CROSS JOIN items b ON b.id=trace_key(a.id)",
        "SELECT count() FROM items a CROSS JOIN items b WHERE b.id=trace_key(a.id)",
        "SELECT count() FROM items a CROSS JOIN items b ON b.name=trace_key(a.name)"}) {
    SCOPED_TRACE(sql);
    callback_trace.clear();
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(3U, callback_trace.size());
  }
}

TEST_F(ReadLoweringAggregateIntegration, AppliesSqliteRowIdRangeKeyConversions) {
  const auto ids = [&](std::string_view sql, SqlValue key) {
    std::array<SqlValue, 1> parameters{std::move(key)};
    const auto rows = Execute(sql, BindEnvironment::Core(), VmEnvironment::Core(), parameters);
    std::vector<std::int64_t> result;
    result.reserve(rows.size());
    for (const auto& row : rows) {
      result.push_back(*row[0].integer_value());
    }
    return result;
  };

  EXPECT_EQ((std::vector<std::int64_t>{2, 3}),
            ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{2, 3}),
            ids("SELECT id FROM items WHERE id>=?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{1}),
            ids("SELECT id FROM items WHERE id<?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{1}),
            ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Real(-0.5)));
  EXPECT_TRUE(ids("SELECT id FROM items WHERE id<?1 ORDER BY id", SqlValue::Real(-0.5)).empty());
  EXPECT_EQ((std::vector<std::int64_t>{2, 3}),
            ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Text("1.5")));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Text("not-numeric")).empty());
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Text("not-numeric")));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Blob(ByteBuffer{ByteCount{1}}))
          .empty());
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id<?1 ORDER BY id",
                SqlValue::Blob(ByteBuffer{ByteCount{1}})));
  EXPECT_TRUE(ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue{}).empty());

  const double infinity = std::numeric_limits<double>::infinity();
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Real(infinity)));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id>=?1 ORDER BY id", SqlValue::Real(infinity)).empty());
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id>=?1 ORDER BY id", SqlValue::Real(-infinity)));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Real(-infinity)).empty());
}

TEST_F(ReadLoweringAggregateIntegration, EvaluatesRowIdRangeEndOnlyAfterPositioning) {
  EXPECT_TRUE(Execute("SELECT id FROM items "
                      "WHERE id>99 AND id<abs(-9223372036854775808)")
                  .empty());
  EXPECT_TRUE(Execute("SELECT id FROM items "
                      "WHERE id>NULL AND id<abs(-9223372036854775808)")
                  .empty());
  EXPECT_TRUE(Execute("SELECT id,count() FROM items "
                      "WHERE (NULL OR abs(id-id-9223372036854775807-1)) AND id<0 "
                      "GROUP BY id ORDER BY id")
                  .empty());
}

TEST_F(ReadLoweringAggregateIntegration, ReusesGroupedKeysInConditionalBranches) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT volatile_counter()>3 AS k,count() FROM items "
      "GROUP BY 1 HAVING k OR count()=0",
      custom.Binder(), custom.Vm());
  EXPECT_TRUE(rows.empty());
  EXPECT_EQ(3U, callback_count);
}

class ReadLoweringAutomaticJoin : public ReadLoweringAggregateIntegration {
 protected:
  void SetUp() override {
    OpenFixture(ReadCompatibilityFixturePath());
    UseTemporaryStorage(TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                                                .sorter_memory_threshold = ByteCount{1024}});
  }
};

TEST_F(ReadLoweringAutomaticJoin, UsesNativePartialConstructionWithoutConsumingItsResidual) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view sql;
    std::int64_t rows;
    std::size_t calls;
  };
  for (const Case& test : {
           Case{"SELECT count() FROM items a CROSS JOIN items b "
                "WHERE b.score IS a.score AND deterministic_trace(b.id)>1",
                3, 7},
           Case{"SELECT count() FROM items a CROSS JOIN items b "
                "WHERE b.score IS a.score AND trace_argument(b.id)>1",
                3, 0},
           Case{"SELECT count() FROM items a LEFT JOIN items b "
                "ON b.score IS a.score AND deterministic_trace(b.id)>1",
                4, 7},
           Case{"SELECT count() FROM items a LEFT JOIN items b "
                "ON b.score IS a.score WHERE deterministic_trace(b.id)>1",
                3, 4},
       }) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    callback_trace.clear();
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(test.rows, rows[0][0].integer_value());
    EXPECT_EQ(test.calls, callback_count);
    EXPECT_EQ(test.calls == 0U ? 4U : 0U, callback_trace.size());
  }
}

class ReadLoweringJoinedPhase : public ReadLoweringAggregateIntegration {
 protected:
  void SetUp() override { OpenFixture(JoinedIndexFixturePath()); }
};

TEST_F(ReadLoweringJoinedPhase, KeepsDeclaredFieldsWhenCrossRightSourcesAreReordered) {
  const auto rows = Execute(
      "SELECT a.id,b.id,c.id FROM key_rows a CROSS JOIN key_rows b "
      "JOIN probe_rows c ON c.id=a.id WHERE a.id<=3 ORDER BY a.id,b.id,c.id");
  constexpr std::size_t kOuterRows = 3;
  constexpr std::size_t kInnerRows = 12;
  ASSERT_EQ(kOuterRows * kInnerRows, rows.size());
  for (std::size_t row = 0; row < rows.size(); ++row) {
    const auto outer = static_cast<std::int64_t>(row / kInnerRows + 1U);
    EXPECT_EQ(outer, rows[row][0].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(row % kInnerRows + 1U), rows[row][1].integer_value());
    EXPECT_EQ(outer, rows[row][2].integer_value());
  }
}

TEST_F(ReadLoweringJoinedPhase, MatchesJoinedOnReadinessAndCandidateMissPhases) {
  constexpr std::string_view kOverflow = "abs(-9223372036854775808)";
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN empty_key_rows b ON " +
                                std::string{kOverflow} + " AND b.id=a.id+1000")),
      std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM empty_key_rows a JOIN key_rows b ON " +
                                std::string{kOverflow} + " AND b.id=a.id+1000")),
      std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN empty_key_rows b "
                                "ON abs(a.id-a.id-9223372036854775807-1) AND b.id=a.id+1000")),
      std::runtime_error);

  const auto left = Execute(
      "SELECT count() FROM key_rows a LEFT JOIN key_rows b "
      "ON abs(-9223372036854775808) AND b.id=a.id+1000");
  ASSERT_EQ(1U, left.size());
  EXPECT_EQ(12, left[0][0].integer_value());

  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a LEFT JOIN empty_key_rows b "
                                "ON a.id<0 AND b.id=abs(a.id-a.id-9223372036854775807-1)")),
      std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN key_rows b "
                                "ON b.id=abs(a.id-a.id-9223372036854775807-1) AND b.id=a.id+1000")),
      std::runtime_error);
  EXPECT_THROW(static_cast<void>(
                   Execute("SELECT count() FROM key_rows a JOIN key_rows b "
                           "ON b.id=iif(a.id>0,abs(-9223372036854775808),1) AND b.id=a.id+1000")),
               std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN key_rows b "
                                "ON b.id=(SELECT abs(-9223372036854775808)) AND b.id=a.id+1000")),
      std::runtime_error);

  for (const std::string_view join : {"RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(join);
    const auto rows = Execute(
        "SELECT count() FROM key_rows a JOIN empty_key_rows x "
        "ON abs(a.id-a.id-9223372036854775807-1) " +
        std::string{join} + " key_rows b ON x.id=b.id");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(12, rows[0][0].integer_value());
  }
  const auto source_free = Execute(
      "SELECT count() FROM key_rows a JOIN empty_key_rows x "
      "ON abs(-9223372036854775808) RIGHT JOIN key_rows b ON x.id=b.id");
  ASSERT_EQ(1U, source_free.size());
  EXPECT_EQ(12, source_free[0][0].integer_value());
  EXPECT_THROW(static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN key_rows x "
                                         "ON abs(a.id-a.id-9223372036854775807-1) "
                                         "RIGHT JOIN key_rows b ON x.id=b.id")),
               std::runtime_error);
}

TEST_F(ReadLoweringJoinedPhase, UsesNativeProbeAffinityForStoredEquality) {
  const auto rows = Execute(
      "SELECT p.id,b.id FROM probe_rows p JOIN key_rows b "
      "ON b.text_key=p.raw_key ORDER BY p.id,b.id");
  constexpr std::array<std::array<std::int64_t, 2>, 4> kExpected{{
      {2, 4},
      {2, 5},
      {4, 8},
      {4, 9},
  }};
  ASSERT_EQ(kExpected.size(), rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(kExpected[index][0], rows[index][0].integer_value());
    EXPECT_EQ(kExpected[index][1], rows[index][1].integer_value());
  }
}

TEST_F(ReadLoweringJoinedPhase, AppliesProbeAffinitiesIndependentlyToRangeBounds) {
  const auto open = Execute(
      "SELECT p.id,count(b.id) FROM probe_rows p JOIN key_rows b "
      "ON b.text_key>p.raw_key GROUP BY p.id ORDER BY p.id");
  constexpr std::array<std::array<std::int64_t, 2>, 4> kOpen{{
      {1, 9},
      {2, 4},
      {4, 2},
      {5, 2},
  }};
  ASSERT_EQ(kOpen.size(), open.size());
  for (std::size_t row = 0; row < open.size(); ++row) {
    EXPECT_EQ(kOpen[row][0], open[row][0].integer_value());
    EXPECT_EQ(kOpen[row][1], open[row][1].integer_value());
  }
  const auto closed = Execute(
      "SELECT p.id,count(b.id) FROM probe_rows p JOIN key_rows b "
      "ON b.text_key>p.raw_key AND b.text_key<'same' GROUP BY p.id ORDER BY p.id");
  ASSERT_EQ(2U, closed.size());
  EXPECT_EQ(1, closed[0][0].integer_value());
  EXPECT_EQ(7, closed[0][1].integer_value());
  EXPECT_EQ(2, closed[1][0].integer_value());
  EXPECT_EQ(2, closed[1][1].integer_value());
}

TEST_F(ReadLoweringJoinedPhase, EvaluatesStoredEndKeysOnlyAfterSuccessfulPositioning) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view sql;
    std::size_t rows = 0;
    bool null_extended = false;
  };
  for (const Case& test : {
           Case{"SELECT default_text,numeric_key FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()"},
           Case{"SELECT payload FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()"},
           Case{"SELECT count(),sum(numeric_key) FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()",
                1},
           Case{"SELECT count(payload) FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()",
                1},
           Case{"SELECT min(numeric_key) FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()",
                1},
           Case{"SELECT DISTINCT default_text FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()"},
           Case{"SELECT p.id,b.payload FROM probe_rows p CROSS JOIN key_rows b "
                "WHERE p.id=1 AND b.default_text='zzzz' AND b.numeric_key<failing()"},
           Case{"SELECT text_key,numeric_key FROM empty_key_rows "
                "WHERE text_key<'x' AND text_key>failing()"},
           Case{"SELECT text_key,numeric_key FROM empty_key_rows "
                "WHERE text_key>'x' AND text_key<failing() ORDER BY text_key ASC"},
           Case{"SELECT payload FROM key_rows "
                "WHERE default_text='fallback' AND numeric_key<NULL"},
           Case{"SELECT count(payload) FROM key_rows "
                "WHERE default_text='fallback' AND numeric_key<NULL",
                1},
           Case{"SELECT p.id,b.payload FROM probe_rows p LEFT JOIN key_rows b "
                "ON b.default_text='fallback' AND b.numeric_key<NULL WHERE p.id=1",
                1, true},
       }) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    std::vector<std::vector<SqlValue>> rows;
    EXPECT_NO_THROW(rows = Execute(test.sql, custom.Binder(), custom.Vm()));
    EXPECT_EQ(test.rows, rows.size());
    EXPECT_EQ(0U, callback_count);
    if (test.null_extended) {
      ASSERT_EQ(1U, rows.size());
      ASSERT_EQ(2U, rows[0].size());
      EXPECT_EQ(1, rows[0][0].integer_value());
      EXPECT_EQ(SqlValueType::Null, rows[0][1].type());
    }
  }
  for (const std::string_view sql :
       {"SELECT default_text,numeric_key FROM key_rows "
        "WHERE default_text='fallback' AND numeric_key<failing()",
        "SELECT payload FROM key_rows WHERE default_text='fallback' AND numeric_key<failing()",
        "SELECT min(numeric_key) FROM key_rows "
        "WHERE default_text='fallback' AND numeric_key<failing()",
        "SELECT default_text,numeric_key FROM key_rows "
        "WHERE default_text='aaaa' AND numeric_key<failing()"}) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    EXPECT_THROW(static_cast<void>(Execute(sql, custom.Binder(), custom.Vm())), std::runtime_error);
    EXPECT_EQ(1U, callback_count);
  }
}

TEST_F(ReadLoweringJoinedPhase, EvaluatesCompositeKeysInPhysicalPrefixOrder) {
  const CustomEnvironment custom;
  for (const std::string_view sql :
       {"SELECT text_key,numeric_key FROM key_rows "
        "WHERE numeric_key=trace_argument(1) AND text_key=trace_key('a')",
        "SELECT payload FROM key_rows "
        "WHERE numeric_key=trace_argument(1) AND text_key=trace_key('a')",
        "SELECT p.id,b.payload FROM probe_rows p CROSS JOIN key_rows b WHERE p.id=1 "
        "AND b.numeric_key=trace_argument(1) AND b.text_key=trace_key('a')"}) {
    SCOPED_TRACE(sql);
    callback_trace.clear();
    static_cast<void>(Execute(sql, custom.Binder(), custom.Vm()));
    EXPECT_EQ((std::vector<std::string>{"key", "argument"}), callback_trace);
  }
}

TEST_F(ReadLoweringAutomaticJoin,
       PreservesAutomaticSourcesAcrossOrderingDistinctAndAggregateConsumers) {
  const auto ordered = Execute(
      "SELECT a.id,b.id,c.id,b.score,c.name FROM items a JOIN items b ON b.score IS a.score "
      "JOIN items c ON c.score IS b.score WHERE a.id<=3 ORDER BY a.id DESC LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, ordered.size());
  for (std::size_t row = 0; row < ordered.size(); ++row) {
    const auto id = static_cast<std::int64_t>(2U - row);
    for (std::size_t field = 0; field < 3U; ++field) {
      EXPECT_EQ(id, ordered[row][field].integer_value());
    }
    EXPECT_EQ(SqlValueType::Real, ordered[row][3].type());
    EXPECT_EQ(row == 0U ? 3.0 : 1.5, ordered[row][3].real_value());
    EXPECT_EQ(row == 0U ? "beta" : "alpha", TextBytes(ordered[row][4]));
  }
  const auto distinct = Execute(
      "SELECT DISTINCT b.name FROM items a JOIN items b ON b.score IS a.score WHERE a.id<=3 "
      "UNION SELECT 'tail' ORDER BY 1");
  ASSERT_EQ(4U, distinct.size());
  const std::array<std::string_view, 4> names{"alpha", "beta", "gamma", "tail"};
  for (std::size_t row = 0; row < distinct.size(); ++row) {
    EXPECT_EQ(names[row], TextBytes(distinct[row][0]));
  }
  const auto grouped = Execute(
      "SELECT a.id,count(DISTINCT b.score),group_concat(c.name ORDER BY c.id) "
      "FROM items a LEFT JOIN items b ON b.score IS a.score "
      "JOIN items c ON c.score IS b.score WHERE a.id<=3 GROUP BY a.id ORDER BY a.id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t row = 0; row < grouped.size(); ++row) {
    EXPECT_EQ(static_cast<std::int64_t>(row + 1U), grouped[row][0].integer_value());
    EXPECT_EQ(row == 2U ? 0 : 1, grouped[row][1].integer_value());
    EXPECT_EQ(names[row], TextBytes(grouped[row][2]));
  }
  const auto global = Execute(
      "SELECT count(b.id),sum(b.score) FROM items a JOIN items b ON b.score IS a.score "
      "WHERE a.id<=3");
  ASSERT_EQ(1U, global.size());
  EXPECT_EQ(3, global[0][0].integer_value());
  EXPECT_EQ(4.5, global[0][1].real_value());
}

TEST_F(ReadLoweringAutomaticJoin, KeepsAutomaticPrivateDemandAndUnenteredSourcesLazy) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT (SELECT b.name FROM items a JOIN items b ON b.score IS a.score "
      "WHERE a.id<=3 ORDER BY b.id DESC LIMIT 1 OFFSET 1),"
      "EXISTS(SELECT failing() FROM items a JOIN items b ON b.score IS a.score),"
      "coalesce(9,(SELECT failing() FROM items a JOIN items b ON b.score IS a.score))",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("beta", TextBytes(rows[0][0]));
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(9, rows[0][2].integer_value());
  EXPECT_EQ(0U, callback_count);
  EXPECT_TRUE(Execute("SELECT failing() FROM items a JOIN items b ON b.score IS a.score "
                      "LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_TRUE(Execute("SELECT failing() FROM items a JOIN items b ON b.score IS a.score "
                      "WHERE a.id<0 AND failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST(PlanLowering, UsesTypedReadRegionsForFlatNestedQueryCalls) {
  const BytecodeProgram program = LowerOrThrow(
      "SELECT (SELECT (SELECT id FROM items)),EXISTS(SELECT 1 FROM items)", TestCatalog());
  ASSERT_EQ(3U, program.subroutines().size());
  EXPECT_EQ(program.subroutines().size(), program.once_site_count());
  EXPECT_EQ(2U, program.cursors().size());
  EXPECT_EQ(2U, program.verification_metrics().maximum_subroutine_depth);
  const auto instructions = program.instructions();
  const auto* entry = std::get_if<JumpInstruction>(&instructions.front());
  ASSERT_NE(nullptr, entry);
  const std::size_t construction = entry->target.value();
  ASSERT_LT(construction, instructions.size());
  EXPECT_EQ(program.subroutines().size() + 1U, instructions.size() - construction);
  for (std::size_t index = construction; index + 1U < instructions.size(); ++index) {
    const auto* initialized = std::get_if<LoadConstantInstruction>(&instructions[index]);
    ASSERT_NE(nullptr, initialized);
    EXPECT_EQ(SqlValueType::Null, program.constant(initialized->constant).type());
  }
  const auto* continuation = std::get_if<JumpInstruction>(&instructions.back());
  ASSERT_NE(nullptr, continuation);
  EXPECT_EQ(1U, continuation->target.value());
  for (const SubroutineDescriptor& subroutine : program.subroutines()) {
    EXPECT_LE(subroutine.end.value(), construction);
  }
  std::size_t result_rows = 0;
  for (const Instruction& instruction : program.instructions()) {
    result_rows += std::holds_alternative<ResultRowInstruction>(instruction) ? 1U : 0U;
  }
  EXPECT_EQ(1U, result_rows);
  for (std::size_t index = 0; index < program.subroutines().size(); ++index) {
    const SubroutineDescriptor& subroutine = program.subroutines()[index];
    EXPECT_EQ(SubroutineKind::Read, subroutine.kind);
    ASSERT_LT(subroutine.entry.value(), subroutine.end.value());
    const auto* once = std::get_if<OnceInstruction>(&instructions[subroutine.entry.value()]);
    ASSERT_NE(nullptr, once);
    EXPECT_EQ(subroutine.end.value() - 1U, once->already_seen_target.value());
    EXPECT_EQ(1, std::ranges::count_if(instructions, [once](const Instruction& instruction) {
                const auto* gate = std::get_if<OnceInstruction>(&instruction);
                return gate != nullptr && gate->site == once->site;
              }));
    for (std::uint32_t address = subroutine.entry.value(); address < subroutine.end.value();
         ++address) {
      EXPECT_FALSE(std::holds_alternative<HaltInstruction>(program.instructions()[address]));
      EXPECT_FALSE(std::holds_alternative<ResultRowInstruction>(program.instructions()[address]));
    }
    const auto* returned = std::get_if<ReturnSubroutineInstruction>(
        &program.instructions()[subroutine.end.value() - 1U]);
    ASSERT_NE(nullptr, returned);
    EXPECT_EQ(SubroutineId{static_cast<std::uint32_t>(index)}, returned->subroutine);
  }
}

TEST_F(ReadLoweringAggregateIntegration, LazilyCachesVolatileUncorrelatedQueriesPerExecution) {
  const CustomEnvironment custom;
  const auto rows =
      Execute("SELECT (SELECT volatile_counter()) FROM Items", custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(1U, callback_count);
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    EXPECT_EQ(1, row[0].integer_value());
  }
  const auto next_execution =
      Execute("SELECT (SELECT volatile_counter()) FROM Items", custom.Binder(), custom.Vm());
  ASSERT_EQ(rows.size(), next_execution.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : next_execution) {
    EXPECT_EQ(2, row[0].integer_value());
  }
  callback_count = 0;
  const auto exists =
      Execute("SELECT EXISTS(SELECT failing() FROM Items)", custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, exists.size());
  EXPECT_EQ(1, exists[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
  const auto lazy =
      Execute("SELECT coalesce(7,(SELECT failing())) FROM Items", custom.Binder(), custom.Vm());
  ASSERT_EQ(rows.size(), lazy.size());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, InstantiatesIndependentQueryAliasCopies) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();

  callback_count = 0;
  const auto local = Execute("SELECT (SELECT volatile_counter()) AS x FROM Items WHERE x+x>0",
                             custom.Binder(), custom.Vm());
  ASSERT_EQ(count, local.size());
  EXPECT_EQ(3U, callback_count);
  for (const auto& row : local) {
    EXPECT_EQ(3, row[0].integer_value());
  }

  callback_count = 0;
  const auto outer =
      Execute("SELECT (SELECT volatile_counter()) AS x FROM Items WHERE (SELECT x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(count, outer.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : outer) {
    EXPECT_EQ(2, row[0].integer_value());
  }

  callback_count = 0;
  const auto named_group =
      Execute("SELECT (SELECT volatile_counter()) AS x,count() FROM Items GROUP BY x",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, named_group.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(2, named_group[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(count), named_group[0][1].integer_value());

  callback_count = 0;
  const auto ordinal_group =
      Execute("SELECT (SELECT volatile_counter()),count() FROM Items GROUP BY 1,1", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, ordinal_group.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(1, ordinal_group[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(count), ordinal_group[0][1].integer_value());

  callback_count = 0;
  const auto compound = Execute(
      "SELECT (SELECT volatile_counter() UNION ALL SELECT 0) AS x "
      "FROM Items WHERE (SELECT x)>0",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(count, compound.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : compound) {
    EXPECT_EQ(2, row[0].integer_value());
  }

  callback_count = 0;
  const auto values =
      Execute("SELECT (VALUES(volatile_counter()),(0)) AS x FROM Items WHERE (SELECT x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(count, values.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : values) {
    EXPECT_EQ(2, row[0].integer_value());
  }

  callback_count = 0;
  const auto aggregate =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items HAVING x>0", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, aggregate.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), aggregate[0][0].integer_value());

  callback_count = 0;
  const auto direct_aggregate_order =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items ORDER BY x", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, direct_aggregate_order.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), direct_aggregate_order[0][0].integer_value());

  callback_count = 0;
  const auto ordinal_aggregate_order =
      Execute("SELECT sum((SELECT volatile_counter())) FROM Items ORDER BY 1", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, ordinal_aggregate_order.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), ordinal_aggregate_order[0][0].integer_value());

  callback_count = 0;
  const auto scalar_sibling_order =
      Execute("SELECT sum(Id)+(SELECT volatile_counter()) AS x FROM Items ORDER BY x",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, scalar_sibling_order.size());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const auto compound_order = Execute(
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "UNION ALL SELECT sum((SELECT volatile_counter())) FROM Items ORDER BY x",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(2U, compound_order.size());
  EXPECT_EQ(4U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), compound_order[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(3U * count), compound_order[1][0].integer_value());

  callback_count = 0;
  const std::string phased_sql =
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "HAVING sum((SELECT volatile_counter()))=" +
      std::to_string(3U * count) + " UNION ALL SELECT 0 ORDER BY x";
  const auto phased = Execute(phased_sql, custom.Binder(), custom.Vm());
  ASSERT_EQ(2U, phased.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(0, phased[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(count), phased[1][0].integer_value());

  callback_count = 0;
  const auto ignored_order = Execute(
      "SELECT EXISTS("
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "UNION ALL SELECT 0 ORDER BY x)",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, ignored_order.size());
  EXPECT_EQ(1, ignored_order[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesOuterOwnedAggregatesInOwnerPhases) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();

  callback_count = 0;
  const auto direct = Execute("SELECT (SELECT sum(volatile_counter()+o.id)) FROM Items o",
                              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, direct.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(12, direct[0][0].integer_value());

  callback_count = 0;
  const auto mixed = Execute(
      "SELECT o.id,(SELECT sum(volatile_counter()+i.id+o.id) FROM Items i) "
      "FROM Items o ORDER BY o.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(count, mixed.size());
  EXPECT_EQ(9U, callback_count);

  callback_count = 0;
  const auto pure_alias =
      Execute("SELECT sum(volatile_counter()) AS x FROM Items HAVING (SELECT x)>0", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, pure_alias.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(6, pure_alias[0][0].integer_value());

  callback_count = 0;
  const auto query_alias =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items HAVING (SELECT x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, query_alias.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), query_alias[0][0].integer_value());

  callback_count = 0;
  const auto repeated_alias =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items HAVING (SELECT x+x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, repeated_alias.size());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto phases = Execute(
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "HAVING (SELECT x)=9 ORDER BY (SELECT x)",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, phases.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), phases[0][0].integer_value());

  callback_count = 0;
  const auto discarded =
      Execute("SELECT EXISTS(SELECT 1 ORDER BY sum(volatile_counter()+o.id)) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, discarded.size());
  EXPECT_EQ(1, discarded[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto discarded_surviving_alias = Execute(
      "SELECT EXISTS("
      "SELECT o.Id+volatile_counter() AS x ORDER BY sum(x)"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, discarded_surviving_alias.size());
  EXPECT_EQ(1, discarded_surviving_alias[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto outer_filter = Execute(
      "SELECT (SELECT sum(volatile_counter()) FILTER(WHERE o.Id>0) FROM Items i) "
      "FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, outer_filter.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(6, outer_filter[0][0].integer_value());

  callback_count = 0;
  const auto outer_order = Execute(
      "SELECT (SELECT group_concat(volatile_counter() ORDER BY o.Id) FROM Items i) "
      "FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, outer_order.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ("2,1,3", TextBytes(outer_order[0][0]));

  callback_count = 0;
  const auto source_free_order =
      Execute("SELECT (SELECT 1 ORDER BY sum(volatile_counter())) FROM Items", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(count, source_free_order.size());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const auto skipped =
      Execute("SELECT coalesce(1,(SELECT sum(volatile_counter()+o.id))) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, skipped.size());
  EXPECT_EQ(1, skipped[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto exists_zero =
      Execute("SELECT EXISTS(SELECT sum(volatile_counter()+o.Id) LIMIT 0) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, exists_zero.size());
  EXPECT_EQ(0, exists_zero[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto scalar_zero =
      Execute("SELECT (SELECT sum(volatile_counter()+o.Id) LIMIT 0) FROM Items o", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, scalar_zero.size());
  EXPECT_EQ(SqlValueType::Null, scalar_zero[0][0].type());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto direct_order =
      Execute("SELECT (SELECT sum(o.id+(SELECT volatile_counter())) AS x ORDER BY x) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, direct_order.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(9, direct_order[0][0].integer_value());

  callback_count = 0;
  const auto compound_order = Execute(
      "SELECT ("
      "SELECT sum(o.id+(SELECT volatile_counter())) AS x "
      "UNION ALL SELECT 0 ORDER BY x"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, compound_order.size());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const auto mixed_direct_order = Execute(
      "SELECT ("
      "SELECT sum((SELECT volatile_counter())+0*o.id)+"
      "sum((SELECT volatile_counter())+0*i.id) AS x "
      "FROM Items i ORDER BY x"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, mixed_direct_order.size());
  EXPECT_EQ(4U, callback_count);

  callback_count = 0;
  const auto mixed_compound_order = Execute(
      "SELECT ("
      "SELECT sum((SELECT volatile_counter())+0*o.id)+"
      "sum((SELECT volatile_counter())+0*i.id) AS x "
      "FROM Items i UNION ALL SELECT 0 ORDER BY x"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, mixed_compound_order.size());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto grouped = Execute(
      "SELECT o.Name,(SELECT sum((SELECT volatile_counter())+o.Id)) "
      "FROM Items o GROUP BY o.Name ORDER BY o.Name",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(count, grouped.size());
  EXPECT_EQ(1U, callback_count);
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 2U), grouped[index][1].integer_value());
  }

  const auto intermediate_alias =
      Execute("SELECT (SELECT sum(o.Id) AS x WHERE (SELECT x)>0) FROM Items o");
  ASSERT_EQ(1U, intermediate_alias.size());
  EXPECT_EQ(6, intermediate_alias[0][0].integer_value());

  const auto nested_discarded = Execute(
      "SELECT EXISTS("
      "SELECT 1 FROM Items i "
      "ORDER BY sum(EXISTS(SELECT 1 ORDER BY sum(i.Id)))"
      ")");
  ASSERT_EQ(1U, nested_discarded.size());
  EXPECT_EQ(1, nested_discarded[0][0].integer_value());

  const auto speculative_compound = Execute(
      "SELECT o.Id,EXISTS("
      "SELECT 0 UNION ALL SELECT sum(i.Id) FROM Items i ORDER BY sum(Id)"
      ") FROM Items o ORDER BY o.Id");
  ASSERT_EQ(count, speculative_compound.size());
  for (std::size_t index = 0; index < speculative_compound.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U),
              speculative_compound[index][0].integer_value());
    EXPECT_EQ(1, speculative_compound[index][1].integer_value());
  }

  const auto capture_rollback = Execute(
      "SELECT count(*) AS x FROM Items o HAVING ("
      "SELECT sum(("
      "SELECT x UNION ALL "
      "SELECT sum(i.Id) FROM Items i ORDER BY sum(Id) LIMIT 1"
      "))"
      ")>0");
  ASSERT_EQ(1U, capture_rollback.size());
  EXPECT_EQ(static_cast<std::int64_t>(count), capture_rollback[0][0].integer_value());

  const auto surviving_alias = Execute(
      "SELECT Id AS x FROM Items GROUP BY Id "
      "HAVING EXISTS(SELECT 1 ORDER BY sum(x)) ORDER BY Id");
  ASSERT_EQ(count, surviving_alias.size());

  const auto source_free_alias =
      Execute("SELECT (SELECT 1 AS y ORDER BY sum(y+o.Id)) FROM Items o");
  ASSERT_EQ(1U, source_free_alias.size());
  EXPECT_EQ(1, source_free_alias[0][0].integer_value());

  const auto discarded_where =
      Execute("SELECT Id FROM Items o WHERE (SELECT 1 ORDER BY sum(o.Id)) ORDER BY Id");
  ASSERT_EQ(count, discarded_where.size());

  const auto discarded_argument = Execute("SELECT sum((SELECT 1 ORDER BY sum(o.Id))) FROM Items o");
  ASSERT_EQ(1U, discarded_argument.size());
  EXPECT_EQ(static_cast<std::int64_t>(count), discarded_argument[0][0].integer_value());

  const auto nested_discarded_where = Execute(
      "SELECT Id FROM Items o "
      "WHERE (SELECT 1 ORDER BY (SELECT sum(o.Id))) ORDER BY Id");
  ASSERT_EQ(count, nested_discarded_where.size());

  const auto nested_discarded_argument =
      Execute("SELECT sum((SELECT 1 ORDER BY (SELECT sum(o.Id)))) FROM Items o");
  ASSERT_EQ(1U, nested_discarded_argument.size());
  EXPECT_EQ(static_cast<std::int64_t>(count), nested_discarded_argument[0][0].integer_value());

  const auto nested_retained =
      Execute("SELECT (SELECT 1 ORDER BY (SELECT sum(o.Id))) FROM Items o");
  ASSERT_EQ(1U, nested_retained.size());
  EXPECT_EQ(1, nested_retained[0][0].integer_value());

  const auto nested_rollback_retained = Execute(
      "SELECT ("
      "SELECT 1 ORDER BY EXISTS(SELECT 1 ORDER BY sum(o.Id))"
      ") FROM Items o");
  ASSERT_EQ(1U, nested_rollback_retained.size());
  EXPECT_EQ(1, nested_rollback_retained[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ReevaluatesConstantAliasContextWithoutSourceFields) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT 1 AS x FROM Items WHERE (SELECT volatile_counter()+x)>0",
                            custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(rows.size(), callback_count);
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    EXPECT_EQ(1, row[0].integer_value());
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesAliasContextFrequencyAndSourceFreeCaching) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows;
  };
  for (const Case& test_case : {
           Case{"SELECT 1 AS x FROM Items ORDER BY (SELECT volatile_counter()+x)", count, count},
           Case{"SELECT 1 AS x FROM Items WHERE (SELECT (SELECT volatile_counter()+x))>0", count,
                count},
           Case{"SELECT 1 AS x FROM Items WHERE "
                "EXISTS(SELECT x FROM Items WHERE volatile_counter()>0 LIMIT 1)",
                count, count},
           Case{"SELECT 1 AS x FROM Items WHERE "
                "EXISTS(SELECT 1 FROM Items WHERE volatile_counter()>0 ORDER BY x LIMIT 1)",
                count, count},
           Case{"SELECT 1 AS x FROM Items WHERE "
                "EXISTS(SELECT 1 FROM Items WHERE volatile_counter()>0 LIMIT 1)",
                1, count},
           Case{"SELECT 1 AS x FROM Items a CROSS JOIN Items b "
                "WHERE (SELECT volatile_counter()+x)>0",
                count, count * count},
           Case{"SELECT 1 AS x FROM Items WHERE id=(SELECT volatile_counter()+x)", 1, 1},
       }) {
    SCOPED_TRACE(test_case.sql);
    callback_count = 0;
    const auto rows = Execute(test_case.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(test_case.rows, rows.size());
    EXPECT_EQ(test_case.calls, callback_count);
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      EXPECT_EQ(1, row[0].integer_value());
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, EvaluatesVolatileAliasesOnlyAtReachedSites) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows;
  };
  for (const Case& test_case : {
           Case{"SELECT volatile_counter() AS x FROM Items WHERE (SELECT x)>0", 2U * count, count},
           Case{"SELECT volatile_counter() AS x FROM Items WHERE (SELECT coalesce(1,x))=1", count,
                count},
           Case{"SELECT volatile_counter() AS x FROM Items WHERE (SELECT sum(x) FROM Items)>0",
                count * (count + 1U), count},
           Case{"SELECT (SELECT volatile_counter() AS x WHERE (SELECT x)>0) FROM Items", 2, count},
           Case{"SELECT failing() AS x FROM Items WHERE (SELECT coalesce(1,x))=0", 0, 0},
       }) {
    SCOPED_TRACE(test_case.sql);
    callback_count = 0;
    const auto rows = Execute(test_case.sql, custom.Binder(), custom.Vm());
    EXPECT_EQ(test_case.rows, rows.size());
    EXPECT_EQ(test_case.calls, callback_count);
  }
}

TEST(PlanLowering, KeepsAliasContextsInsideTheirNearestPrivateOwner) {
  struct Case {
    std::string_view sql;
    std::size_t private_queries;
  };
  for (const Case& test_case : {
           Case{"SELECT 1 AS x FROM Items WHERE (SELECT x)>0", 0},
           Case{"SELECT (SELECT 1 AS x WHERE (SELECT x)>0)", 1},
           Case{"SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0", 0},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerOrThrow(test_case.sql, TestCatalog());
    EXPECT_EQ(test_case.private_queries, program.subroutines().size());
    EXPECT_EQ(test_case.private_queries, program.verification_metrics().maximum_subroutine_depth);
    EXPECT_FALSE(std::ranges::any_of(program.instructions(), [](const Instruction& instruction) {
      return std::holds_alternative<ReadFieldInstruction>(instruction);
    }));
  }
}

TEST(PlanLowering, PublishesDeferredLiteralsOnceInTheExistingConstantPool) {
  const auto program = LowerOrThrow(
      "SELECT EXISTS(SELECT 'it''s a retained literal' AS x GROUP BY x,x)", TestCatalog());
  std::size_t copies = 0;
  for (const auto& value : program.constants()) {
    const auto text = value.text_value();
    if (text.has_value() && text->bytes() == "it's a retained literal") {
      ++copies;
    }
  }
  EXPECT_EQ(1U, copies);
  std::size_t loads = 0;
  for (const auto& instruction : program.instructions()) {
    const auto* load = std::get_if<LoadConstantInstruction>(&instruction);
    if (load == nullptr) {
      continue;
    }
    const auto text = program.constant(load->constant).text_value();
    if (text.has_value() && text->bytes() == "it's a retained literal") {
      ++loads;
    }
  }
  EXPECT_GE(loads, 2U);
  const auto ignored =
      LowerOrThrow("SELECT EXISTS(SELECT 'not a value consumer',x'CAFE')", TestCatalog());
  EXPECT_FALSE(std::ranges::any_of(ignored.constants(), [](const SqlValue& value) {
    return value.type() == SqlValueType::Text || value.type() == SqlValueType::Blob;
  }));
}

TEST(PlanLowering, RetainsTypedLiteralMaterializationFailures) {
  PlanLoweringError literal{
      .code = PlanLoweringErrorCode::LiteralMaterialization,
      .cause = std::make_shared<const BindError>(
          BindError{.code = BindErrorCode::InvalidLiteral, .value_requirement = true}),
  };
  EXPECT_EQ(ErrorCode::Generic, literal.base_error_code());
  EXPECT_EQ("literal_materialization", PlanLoweringErrorCodeName(literal.code));
  const PlanLoweringError retained = literal;
  literal = PlanLoweringError{};
  const auto* retained_error = retained.bind_error();
  ASSERT_NE(nullptr, retained_error);
  EXPECT_EQ(BindErrorCode::InvalidLiteral, retained_error->code);
  EXPECT_TRUE(retained_error->value_requirement);
  EXPECT_EQ(nullptr, retained.program_error());
  EXPECT_EQ(
      ErrorCode::Internal,
      (PlanLoweringError{.code = PlanLoweringErrorCode::LiteralMaterialization}).base_error_code());
}

TEST_F(ReadLoweringAggregateIntegration, UsesCanonicalPrivatePointAccessAndStatementGuards) {
  for (const std::int64_t allowed : {0, 1}) {
    const std::array parameters{SqlValue::Integer(allowed)};
    const auto rows = Execute(
        "SELECT (SELECT id FROM Items WHERE ?1 AND id=1),"
        "EXISTS(SELECT Name FROM Items WHERE ?1)",
        BindEnvironment::Core(), VmEnvironment::Core(), parameters);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(2U, rows[0].size());
    if (allowed == 0) {
      EXPECT_EQ(SqlValueType::Null, rows[0][0].type());
    } else {
      EXPECT_EQ(1, rows[0][0].integer_value());
    }
    EXPECT_EQ(allowed, rows[0][1].integer_value());
  }
}

TEST(PlanLowering, KeepsInlineCapturesInsideTheirNearestSourceFreeReadRegion) {
  struct Case {
    std::string_view sql;
    std::size_t private_queries;
  };
  for (const Case& test_case : {
           Case{"SELECT (SELECT (SELECT o.name)) FROM items o", 0},
           Case{"SELECT (SELECT (SELECT a.name) FROM items a)", 1},
           Case{"SELECT (SELECT (SELECT o.name)||(SELECT '!')) FROM items o", 1},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerOrThrow(test_case.sql, TestCatalog());
    EXPECT_EQ(test_case.private_queries, program.subroutines().size());
    EXPECT_EQ(test_case.private_queries, program.once_site_count());
    EXPECT_EQ(test_case.private_queries, program.verification_metrics().maximum_subroutine_depth);
    std::size_t output_rows = 0;
    for (const Instruction& instruction : program.instructions()) {
      output_rows += std::holds_alternative<ResultRowInstruction>(instruction) ? 1U : 0U;
    }
    EXPECT_EQ(1U, output_rows);
  }
}

TEST(PlanLowering, ReadsFullUsingCaptureBranchesOnlyAfterTheirNullGuard) {
  const BytecodeProgram program = LowerOrThrow(
      "SELECT (SELECT name) FROM items a FULL JOIN items b USING(name)", TestCatalog());
  EXPECT_TRUE(program.subroutines().empty());
  const auto instructions = program.instructions();
  bool guarded_source_read = false;
  for (std::size_t index = 2; index < instructions.size(); ++index) {
    const auto* left = std::get_if<ReadFieldInstruction>(&instructions[index - 2U]);
    const auto* guard = std::get_if<JumpIfInstruction>(&instructions[index - 1U]);
    const auto* right = std::get_if<ReadFieldInstruction>(&instructions[index]);
    if (left != nullptr && guard != nullptr && right != nullptr &&
        guard->condition == JumpCondition::IfNotNull && guard->input == left->output &&
        right->output == left->output && right->cursor != left->cursor &&
        guard->target.value() > index) {
      guarded_source_read = true;
    }
  }
  EXPECT_TRUE(guarded_source_read);
}

TEST_F(ReadLoweringAggregateIntegration,
       ReevaluatesBindingCorrelationsButCachesSourceFreeChildren) {
  const CustomEnvironment custom;
  for (const std::string_view expression : {
           "(SELECT volatile_counter()+o.id)",
           "(SELECT volatile_counter() WHERE o.id IS NOT NULL)",
           "EXISTS(SELECT o.name WHERE volatile_counter()>0)",
           "EXISTS(SELECT 1 WHERE volatile_counter()>0 ORDER BY o.name)",
           "EXISTS(SELECT 1 WHERE volatile_counter()>0 ORDER BY (SELECT o.name))",
           "EXISTS(SELECT (SELECT o.name) WHERE volatile_counter()>0)",
       }) {
    SCOPED_TRACE(expression);
    callback_count = 0;
    const auto rows = Execute("SELECT o.id," + std::string{expression} + " FROM items o",
                              custom.Binder(), custom.Vm());
    ASSERT_GT(rows.size(), 1U);
    EXPECT_EQ(rows.size(), callback_count);
    for (std::size_t index = 0; index < rows.size(); ++index) {
      if (expression.starts_with("EXISTS")) {
        EXPECT_EQ(1, rows[index][1].integer_value());
      } else {
        const std::int64_t rowid = TakeOptional(rows[index][0].integer_value(), "expected rowid");
        const auto expected = static_cast<std::int64_t>(index + 1U) +
                              (expression.find("+o.id") != std::string_view::npos ? rowid : 0);
        EXPECT_EQ(expected, rows[index][1].integer_value());
      }
    }
  }
  callback_count = 0;
  const auto rows = Execute("SELECT o.id,(SELECT o.id+(SELECT volatile_counter())) FROM items o",
                            custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(1U, callback_count);
  for (const auto& row : rows) {
    EXPECT_EQ(TakeOptional(row[0].integer_value(), "expected rowid") + 1, row[1].integer_value());
  }
}

TEST_F(ReadLoweringAggregateIntegration, ReemitsEachCorrelatedProducerAtLocalAliasSites) {
  const std::array<std::string_view, 20> bodies{
      "SELECT o.id",
      "VALUES(o.id),(o.id+1)",
      "SELECT i.id FROM items i WHERE i.id=o.id",
      "SELECT o.id FROM items i ORDER BY i.name DESC LIMIT ?1",
      "SELECT DISTINCT o.id FROM items i",
      "SELECT DISTINCT o.id FROM items i ORDER BY i.name",
      "SELECT o.id UNION SELECT o.id",
      "SELECT o.id EXCEPT SELECT -1",
      "SELECT o.id UNION ALL SELECT o.id ORDER BY 1 DESC",
      "SELECT max(i.id) FROM items i WHERE i.id=o.id",
      "SELECT i.id+count(*)-1 FROM items i WHERE i.id=o.id",
      "SELECT i.id FROM items i WHERE i.id=o.id GROUP BY i.id",
      "SELECT i.id FROM items i WHERE i.id=o.id GROUP BY i.name",
      "SELECT DISTINCT max(i.id) FROM items i WHERE i.id=o.id",
      "SELECT max(i.id) FROM items i WHERE i.id=o.id UNION ALL SELECT o.id",
      "SELECT max(i.id) FROM items i WHERE i.id=o.id EXCEPT SELECT -1",
      "SELECT o.id UNION SELECT max(i.id) FROM items i WHERE i.id=o.id",
      "SELECT b.id FROM items a JOIN items b ON b.id=a.id WHERE a.id=o.id",
      "SELECT max(b.id) FROM items a JOIN items b ON b.id=a.id WHERE a.id=o.id",
      "SELECT id FROM items a FULL JOIN items b USING(id) WHERE a.id=o.id",
  };
  const std::size_t expected_rows = Execute("SELECT id FROM items").size();
  for (const std::string_view body : bodies) {
    SCOPED_TRACE(body);
    const bool parameterized = body.find("?1") != std::string_view::npos;
    for (const std::int64_t limit : {1, -1}) {
      SCOPED_TRACE(limit);
      const std::string sql =
          "SELECT o.id,(" + std::string{body} + ") AS x FROM items o WHERE x IS o.id ORDER BY o.id";
      const std::array parameters{SqlValue::Integer(limit)};
      const auto rows = Execute(
          sql, BindEnvironment::Core(), VmEnvironment::Core(),
          parameterized ? std::span<const SqlValue>{parameters} : std::span<const SqlValue>{});
      ASSERT_EQ(expected_rows, rows.size());
      for (const auto& row : rows) {
        ASSERT_EQ(2U, row.size());
        EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
      }
      if (!parameterized) {
        break;
      }
    }
  }
}

TEST(PlanLowering, PreservesLazyCapturedFieldsAndNativeAggregateSnapshotPhases) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  struct Case {
    std::string_view sql;
    std::size_t rows = 0;
    bool too_large = false;
    std::optional<std::int64_t> integer{};
    std::optional<std::string_view> text{};
  };
  const std::array cases{
      Case{.sql = "SELECT (SELECT coalesce(1,o.Name)) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT (SELECT coalesce(NULL,o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT (SELECT iif(1,1,o.Name)) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT (SELECT iif(0,1,o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT (SELECT o.Name WHERE 0) FROM Items o", .rows = 3},
      Case{.sql = "SELECT (SELECT o.Name FROM Plain WHERE 0) FROM Items o", .rows = 3},
      Case{.sql = "SELECT (SELECT o.Name LIMIT 0) FROM Items o", .rows = 3},
      Case{.sql = "SELECT EXISTS(SELECT o.Name) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT EXISTS(SELECT 1 ORDER BY o.Name) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT (SELECT coalesce(t.Value,o.Name)) FROM Plain t FULL JOIN Items o "
                  "ON t.rowid=o.id WHERE o.id=1",
           .rows = 1,
           .text = "left"},
      Case{.sql = "SELECT (SELECT coalesce(t.Value,o.Name)) FROM Plain t FULL JOIN Items o "
                  "ON t.rowid=o.id WHERE o.id=2",
           .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT coalesce(1,o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT coalesce(1,o.Name)) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT sum((SELECT coalesce(1,o.Name))) FROM Items o", .rows = 1, .integer = 3},
      Case{.sql = "SELECT sum((SELECT coalesce(1,o.Name))) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT o.Name LIMIT 0) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT o.Name EXCEPT SELECT NULL UNION SELECT 1) FROM Items o",
           .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT o.Name) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT o.Name) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT 1 ORDER BY o.Name) FROM Items o",
           .too_large = true},
      Case{.sql = "SELECT sum(EXISTS(SELECT o.Name)) FROM Items o", .rows = 1, .integer = 3},
      Case{.sql = "SELECT sum(EXISTS(SELECT o.Name)) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT (SELECT o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT o.Name UNION SELECT 1) FROM Items o",
           .too_large = true},
      Case{.sql = "SELECT min(o.id),EXISTS(SELECT o.Name) FROM Items o", .too_large = true},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
    Vm vm =
        TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 256}));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, temporary}));
    for (std::size_t index = 0; index < test_case.rows; ++index) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(1U, vm.row().size());
      if (test_case.integer.has_value()) {
        EXPECT_EQ(SqlValueType::Integer, vm.row()[0].type());
        EXPECT_EQ(*test_case.integer, vm.row()[0].integer_value());
      } else if (test_case.text.has_value()) {
        EXPECT_EQ(*test_case.text, TextBytes(vm.row()[0]));
      } else {
        EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
      }
    }
    const auto terminal = vm.Step();
    if (test_case.too_large) {
      ASSERT_FALSE(terminal.has_value());
      EXPECT_EQ(ErrorCode::TooLarge, terminal.error().code());
      EXPECT_EQ(VmState::Error, vm.state());
      EXPECT_TRUE(vm.row().empty());
    } else {
      ASSERT_TRUE(terminal.has_value()) << terminal.error().ToString();
      EXPECT_EQ(VmStep::Done, *terminal);
    }
    RequireStatus(vm.Reset());
  }
  RequireStatus(pager->EndRead());
}

TEST(PlanLowering, OwnsCapturedOverflowValuesBeyondOnePageCacheAndSourceLifetimes) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  struct Case {
    std::string_view sql;
    std::size_t fields;
  };
  for (const Case& test_case : {
           Case{"SELECT o.id,(SELECT o.Name),(SELECT (SELECT o.Name)),"
                "(SELECT i.Name FROM Items i WHERE i.id=o.id) FROM Items o ORDER BY o.id",
                4},
           Case{"SELECT o.id,o.Name AS payload FROM Items o "
                "WHERE (SELECT (SELECT length(payload)))=4096 ORDER BY o.id",
                2},
       }) {
    SCOPED_TRACE(test_case.sql);
    std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    const auto temporary = TakeValue(TemporaryStorageFactory::Create(
        vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
    const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &temporary);
    RequireStatus(pager->EndRead());
    pager_database.reset();
    pager = nullptr;
    ASSERT_EQ(3U, rows.size());
    for (std::size_t row = 0; row < rows.size(); ++row) {
      ASSERT_EQ(test_case.fields, rows[row].size());
      for (std::size_t field = 1; field < test_case.fields; ++field) {
        const ByteView blob = BlobBytes(rows[row][field]);
        ASSERT_EQ(4096U, blob.size());
        EXPECT_EQ(static_cast<std::byte>(row + 1U), blob[0]);
        EXPECT_TRUE(std::ranges::equal(BlobBytes(rows[row][1]), blob));
      }
    }
  }
}

TEST(PlanLowering, SkipsUnreachedOuterOverflowReadsAndReportsTakenIoAndCorruption) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  const ByteBuffer valid = ByteBuffer::CopyOf(vfs.database_bytes());
  ByteBuffer corrupt = valid.Clone();
  const auto geometry = TakeValue(BtreePageGeometry::Create(ByteCount{test::kWritePagerPageSize},
                                                            ByteCount{test::kWritePagerPageSize}));
  const auto page = TakeValue(BtreePageView::Parse(
      valid.view().subspan(test::kWritePagerPageSize, test::kWritePagerPageSize), PageNumber{2},
      geometry));
  ASSERT_EQ(BtreePageType::LeafTable, page.type());
  const auto cell = TakeValue(page.cell(0));
  ASSERT_TRUE(cell.first_overflow_page().has_value());
  const auto overflow_offset = static_cast<std::size_t>(cell.first_overflow_page()->value() - 1U) *
                               test::kWritePagerPageSize;
  std::ranges::fill(corrupt.mutable_view().subspan(overflow_offset, 4U), std::byte{0});
  const std::array<std::string_view, 5> queries{
      "SELECT (SELECT coalesce(?1,o.Name)) FROM Items o",
      "SELECT (SELECT iif(?1 IS NULL,o.Name,1)) FROM Items o",
      "SELECT (SELECT coalesce(t.Value,o.Name)) FROM Plain t FULL JOIN Items o "
      "ON o.id=t.rowid-?1 WHERE o.id=1",
      "SELECT EXISTS(SELECT o.Name AS x FROM Items o WHERE "
      "(SELECT coalesce(?1,x)) IS 1)",
      "SELECT EXISTS(SELECT o.Name AS x FROM Items o WHERE "
      "(SELECT iif(?1 IS NULL,x,1)) IS 1)",
  };
  for (std::size_t query = 0; query < queries.size(); ++query) {
    for (const bool corrupt_input : {false, true}) {
      for (const bool taken : {false, true}) {
        const bool full_join = query == 2U;
        const bool existence = queries[query].starts_with("SELECT EXISTS(");
        SCOPED_TRACE(queries[query]);
        SCOPED_TRACE(::testing::Message{} << "corrupt=" << corrupt_input << " taken=" << taken);
        vfs.LoadDatabase(corrupt_input ? corrupt.view() : valid.view());
        std::unique_ptr<BtreeDatabase> pager_database =
            test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
        Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
        ASSERT_NE(nullptr, pager);
        RequireStatus(pager->BeginRead());
        const auto temporary = TakeValue(TemporaryStorageFactory::Create(
            vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
        const BytecodeProgram program = LowerOrThrow(queries[query], catalog);
        Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
        RequireStatus(vm.Bind(ParameterId{0}, full_join ? SqlValue::Integer(taken ? 1 : 0)
                                              : taken   ? SqlValue{}
                                                        : SqlValue::Integer(1)));
        RequireStatus(vm.AttachExecutionContext(
            VmExecutionContext{*pager_database, catalog->version().generation, temporary}));
        if (!corrupt_input) {
          vfs.FailDatabaseReadAfter(full_join ? 2U : 1U, ErrorCode::Io);
        }
        if (taken) {
          const auto failed = vm.Step();
          ASSERT_FALSE(failed.has_value());
          EXPECT_EQ(corrupt_input ? ErrorCode::Corruption : ErrorCode::Io, failed.error().code());
          EXPECT_TRUE(vm.row().empty());
          EXPECT_EQ(VmState::Error, vm.state());
        } else {
          for (std::size_t row = 0; row < (full_join || existence ? 1U : 3U); ++row) {
            ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
            if (full_join) {
              EXPECT_EQ("left", TextBytes(vm.row()[0]));
            } else {
              EXPECT_EQ(1, vm.row()[0].integer_value());
            }
          }
          EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
        }
        RequireStatus(vm.Reset());
        RequireStatus(pager->EndRead());
      }
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesDeepFlatQueryCallGraphs) {
  for (const std::uint32_t depth : {1U, 8U, 43U}) {
    SCOPED_TRACE(depth);
    std::string sql = "SELECT 7";
    for (std::uint32_t index = 0; index < depth; ++index) {
      sql = "SELECT (" + sql + ")";
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    EXPECT_EQ(depth, program.subroutines().size());
    EXPECT_EQ(depth, program.verification_metrics().maximum_subroutine_depth);
    const auto rows = Execute(sql);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(7, rows[0][0].integer_value());
  }
  for (const std::uint32_t depth : {1U, 8U, 42U}) {
    SCOPED_TRACE(depth);
    std::string sql = "o.id";
    for (std::uint32_t index = 0; index < depth; ++index) {
      sql = "(SELECT " + sql + ")";
    }
    sql = "SELECT o.id," + sql + " FROM items o";
    const BytecodeProgram correlated = LowerOrThrow(sql, catalog());
    EXPECT_TRUE(correlated.subroutines().empty());
    const auto correlated_rows = Execute(sql);
    ASSERT_GT(correlated_rows.size(), 1U);
    for (const auto& row : correlated_rows) {
      EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesThePinnedOuterAliasDepthLimit) {
  for (const std::string_view definition : {"1", "o.id"}) {
    std::string expression = "x";
    for (std::size_t depth = 0; depth < 43U; ++depth) {
      expression = "(SELECT " + expression + ")";
    }
    const std::string prefix = "SELECT " + std::string{definition} + " AS x FROM Items o ORDER BY ";
    const auto rows = Execute(prefix + expression);
    ASSERT_GT(rows.size(), 1U);
    for (std::size_t row = 0; row < rows.size(); ++row) {
      EXPECT_EQ(definition == "1" ? 1 : static_cast<std::int64_t>(row + 1U),
                rows[row][0].integer_value());
    }
    const auto rejected =
        BindSelectStatement(ParseTree(prefix + "(SELECT " + expression + ")"), catalog());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, rejected.error().code);
  }
}

TEST(PlanLowering, RecoversCorrelatedQueryIoFailureWithAParentCursorOpen) {
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto catalog = MutationCatalog();
  ASSERT_TRUE(
      ExecuteMutationProgram(
          LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(9,'inline-')", catalog), vfs)
          .has_value());
  ASSERT_TRUE(ExecuteMutationProgram(
                  LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('parent')", catalog), vfs)
                  .has_value());
  for (const std::string_view sql : {
           "SELECT p.Value,(SELECT Name||p.Value FROM Items WHERE id=p.rowid+8) FROM Plain p",
           "SELECT p.Value AS suffix,(SELECT Name||p.Value FROM Items WHERE id=p.rowid+8) "
           "FROM Plain p WHERE "
           "(SELECT Name||suffix FROM Items WHERE id=p.rowid+8) IS NOT NULL",
       }) {
    SCOPED_TRACE(sql);
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_TRUE(program.subroutines().empty());
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    vfs.FailDatabaseReadAfter(1U, ErrorCode::Io);
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(VmState::Error, vm.state());
    EXPECT_TRUE(vm.row().empty());
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ("parent", TextBytes(vm.row()[0]));
    EXPECT_EQ("inline-parent", TextBytes(vm.row()[1]));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(pager->EndRead());
  }
}

TEST(PlanLowering, RecoversPrivateQueryIoFailureWithAParentCursorOpen) {
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto catalog = MutationCatalog();
  ASSERT_TRUE(
      ExecuteMutationProgram(
          LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(9,'private')", catalog), vfs)
          .has_value());
  ASSERT_TRUE(ExecuteMutationProgram(
                  LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('parent')", catalog), vfs)
                  .has_value());
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program =
      LowerOrThrow("SELECT Value,(SELECT Name FROM Items WHERE id=9) FROM Plain", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  vfs.FailDatabaseReadAfter(1U, ErrorCode::Io);
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ("parent", TextBytes(vm.row()[0]));
  EXPECT_EQ("private", TextBytes(vm.row()[1]));
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(PlanLowering, RecoversPrivateAndInlineAggregatePmaWriteFailures) {
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto catalog = MutationCatalog();
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(?1,?2)", catalog);
  for (std::int64_t id = 1; id <= 32; ++id) {
    const std::array parameters{SqlValue::Integer(id), SqlValue::Text("row" + std::to_string(id))};
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  }
  ASSERT_TRUE(ExecuteMutationProgram(
                  LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('parent')", catalog), vfs)
                  .has_value());
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                              .sorter_memory_threshold = ByteCount{32U << 10U}}));
  for (const std::string_view sql : {
           "SELECT (SELECT group_concat(a.Name ORDER BY b.id,a.id) "
           "FROM Items a CROSS JOIN Items b)",
           "SELECT (SELECT group_concat(a.Name||p.Value ORDER BY b.id,a.id) "
           "FROM Items a CROSS JOIN Items b) FROM Plain p",
           "SELECT p.Value AS suffix FROM Plain p WHERE "
           "(SELECT group_concat(a.Name||suffix ORDER BY b.id,a.id) "
           "FROM Items a CROSS JOIN Items b) IS NOT NULL",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, factory}));
    vfs.FailPathlessWriteAfter(0U, ErrorCode::Io);
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(VmState::Error, vm.state());
    EXPECT_GT(vfs.pathless_open_count(), 0U);
    EXPECT_FALSE(vfs.pathless_file_present());
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, factory}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(1U, vm.row().size());
    EXPECT_FALSE(TextBytes(vm.row()[0]).empty());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_FALSE(vfs.pathless_file_present());
  }
  RequireStatus(pager->EndRead());
}

TEST_F(ReadLoweringJoin, PreservesEarliestReadyPredicateCallSchedules) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view predicate;
    std::size_t calls;
  };
  const std::array cases{
      Case{.predicate = "volatile_counter()", .calls = 2U},
      Case{.predicate = "trace_filter(a.id)", .calls = 2U},
      Case{.predicate = "trace_filter(b.id)", .calls = 6U},
      Case{.predicate = "trace_filter(a.id+b.id)", .calls = 6U},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.predicate);
    callback_count = 0;
    callback_trace.clear();
    const std::string sql =
        "SELECT a.id,b.id FROM items a CROSS JOIN items b "
        "WHERE a.id<=2 AND b.id<=3 AND " +
        std::string{test_case.predicate};
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(6U, rows.size());
    EXPECT_EQ(test_case.calls, callback_count + callback_trace.size());
  }
}

TEST_F(ReadLoweringJoin, SkipsProjectionAndLaterWorkForLimitOffsetAndRejectedPrefixes) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT volatile_counter(),a.id,b.id FROM items a CROSS JOIN items b LIMIT 1 OFFSET 2",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1U, callback_count);
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(3, rows[0][2].integer_value());
  EXPECT_TRUE(
      Execute("SELECT failing() FROM items a CROSS JOIN items b WHERE a.id>99 AND failing()",
              custom.Binder(), custom.Vm())
          .empty());
  EXPECT_TRUE(Execute("SELECT failing() FROM items a CROSS JOIN items b LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringJoin, SendsJoinedRowsThroughExistingOrderMembershipAndSetDestinations) {
  const auto distinct = Execute(
      "SELECT DISTINCT b.id FROM items a CROSS JOIN items b ORDER BY 1 DESC LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, distinct.size());
  EXPECT_EQ(2, distinct[0][0].integer_value());
  EXPECT_EQ(1, distinct[1][0].integer_value());
  const auto united = Execute(
      "SELECT a.id+b.id FROM items a CROSS JOIN items b WHERE a.id=1 "
      "UNION SELECT 99 ORDER BY 1");
  ASSERT_EQ(4U, united.size());
  for (std::size_t index = 0; index < 3U; ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 2U), united[index][0].integer_value());
  }
  EXPECT_EQ(99, united[3][0].integer_value());
  const auto except = Execute(
      "SELECT b.id FROM items a CROSS JOIN items b "
      "EXCEPT SELECT 2 ORDER BY 1");
  ASSERT_EQ(2U, except.size());
  EXPECT_EQ(1, except[0][0].integer_value());
  EXPECT_EQ(3, except[1][0].integer_value());
}

TEST_F(ReadLoweringJoin, StopsDemandOneWithoutAnUnreachableInnerAdvance) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT a.id FROM items a CROSS JOIN items b "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
  const auto filtered = Execute(
      "SELECT b.id FROM items a CROSS JOIN items b WHERE b.id>2 "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, filtered.size());
  EXPECT_EQ(3, filtered[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, EmitsThreeOwnedSourcesWithoutRowIdOrFieldAliasing) {
  const auto rows = Execute(
      "SELECT a.oid,b._rowid_,c.id FROM items a CROSS JOIN items b,items c "
      "WHERE a.id=1 AND b.id<=2 AND c.id<=3 ORDER BY 1,2,3");
  ASSERT_EQ(6U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(1, rows[index][0].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index / 3U + 1U), rows[index][1].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index % 3U + 1U), rows[index][2].integer_value());
  }
}

TEST_F(ReadLoweringJoin, RetainsSeparateRowIdsAndPrimaryKeyAliasesForJoinedRepresentatives) {
  const auto global = Execute(
      "SELECT a.id,a._rowid_,b.id,b._rowid_,max(b.id*10-a.id) "
      "FROM items a CROSS JOIN items b");
  ASSERT_EQ(1U, global.size());
  const std::array<std::int64_t, 5> expected{1, 1, 3, 3, 29};
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(expected[index], global[0][index].integer_value());
  }
  const auto grouped = Execute(
      "SELECT a.id,a._rowid_,b.id,b._rowid_,max(a.id) "
      "FROM items a CROSS JOIN items b GROUP BY b.id ORDER BY b.id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(3, grouped[index][0].integer_value());
    EXPECT_EQ(3, grouped[index][1].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), grouped[index][2].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), grouped[index][3].integer_value());
    EXPECT_EQ(3, grouped[index][4].integer_value());
  }
}

TEST_F(ReadLoweringJoin, FinalizesEmptyJoinedGlobalsButProducesNoEmptyGroups) {
  const auto empty = Execute(
      "SELECT count(),sum(a.id),total(b.id),min(a.id) "
      "FROM items a CROSS JOIN items b WHERE a.id>99");
  ASSERT_EQ(1U, empty.size());
  EXPECT_EQ(0, empty[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, empty[0][1].type());
  EXPECT_EQ(0.0, empty[0][2].real_value());
  EXPECT_EQ(SqlValueType::Null, empty[0][3].type());
  EXPECT_TRUE(Execute("SELECT b.id,count() FROM items a CROSS JOIN items b WHERE 0 "
                      "GROUP BY b.id ORDER BY b.id")
                  .empty());
  const auto rejected = Execute("SELECT count() FROM items a CROSS JOIN items b WHERE 0");
  ASSERT_EQ(1U, rejected.size());
  EXPECT_EQ(0, rejected[0][0].integer_value());
}

TEST_F(ReadLoweringJoin, ReusesJoinedModifierGroupingAndCompletedRowConsumers) {
  const auto rows = Execute(
      "SELECT b.id,count(DISTINCT a.id) FILTER (WHERE a.id>1),"
      "group_concat(a.id ORDER BY a.id DESC) "
      "FROM items a CROSS JOIN items b GROUP BY b.id HAVING count()>1 "
      "ORDER BY b.id DESC LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  for (const auto& row : rows) {
    EXPECT_EQ(2, row[1].integer_value());
    EXPECT_EQ("3,2,1", TextBytes(row[2]));
  }
}

TEST_F(ReadLoweringJoin, RoutesJoinedAggregateSetAndDemandOneArmsThroughTheirLifecycle) {
  for (const std::string_view sql : {
           "SELECT count() FROM items a CROSS JOIN items b UNION SELECT 99 ORDER BY 1",
           "SELECT 99 UNION SELECT count() FROM items a CROSS JOIN items b ORDER BY 1",
       }) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql);
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(9, rows[0][0].integer_value());
    EXPECT_EQ(99, rows[1][0].integer_value());
  }
  const auto grouped = Execute(
      "SELECT a.id FROM items a CROSS JOIN items b GROUP BY a.id "
      "UNION SELECT 99 ORDER BY 1");
  ASSERT_EQ(4U, grouped.size());
  const CustomEnvironment custom;
  callback_count = 0;
  for (const std::string_view sql : {
           "SELECT count() FROM items a CROSS JOIN items b UNION SELECT failing() LIMIT 1",
           "SELECT max(a.id) FROM items a CROSS JOIN items b GROUP BY b.id "
           "UNION SELECT failing() LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
  }
  const auto reverse =
      Execute("SELECT 99 UNION SELECT count() FROM items a CROSS JOIN items b LIMIT 1");
  ASSERT_EQ(1U, reverse.size());
  EXPECT_EQ(99, reverse[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, KeepsAggregateFiltersAndOrderingAtCompleteJoinedRowPhase) {
  const CustomEnvironment custom;
  callback_trace.clear();
  const auto rows = Execute(
      "SELECT group_concat(trace_argument(a.id) ORDER BY trace_key(b.id)) "
      "FILTER (WHERE trace_filter(a.id)>1) FROM items a CROSS JOIN items b",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(9U, std::ranges::count(callback_trace, "filter"));
  EXPECT_EQ(6U, std::ranges::count(callback_trace, "argument"));
  EXPECT_EQ(6U, std::ranges::count(callback_trace, "key"));
  callback_count = 0;
  EXPECT_TRUE(
      Execute("SELECT count(failing()) FROM items a CROSS JOIN items b LIMIT 0 OFFSET failing()",
              custom.Binder(), custom.Vm())
          .empty());
  const auto empty = Execute("SELECT count(failing()) FROM items a CROSS JOIN items b WHERE 0",
                             custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, empty.size());
  EXPECT_EQ(0, empty[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, ExecutesLeftChainsAndNeverExtendsWhereRejectedMatches) {
  const auto chain = Execute(
      "SELECT a.id,b.id,c.id FROM items a LEFT JOIN items b ON a.id=b.id AND b.id<2 "
      "LEFT JOIN items c ON b.id=c.id ORDER BY a.id");
  ASSERT_EQ(3U, chain.size());
  for (std::size_t index = 0; index < chain.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), chain[index][0].integer_value());
    if (index == 0U) {
      EXPECT_EQ(1, chain[index][1].integer_value());
      EXPECT_EQ(1, chain[index][2].integer_value());
    } else {
      EXPECT_EQ(SqlValueType::Null, chain[index][1].type());
      EXPECT_EQ(SqlValueType::Null, chain[index][2].type());
    }
  }
  EXPECT_TRUE(
      Execute("SELECT a.id FROM items a LEFT JOIN items b ON a.id=b.id WHERE b.id>99").empty());
  const auto unmatched = Execute(
      "SELECT a.id,b.id FROM items a LEFT JOIN items b ON 0 WHERE b.id IS NULL ORDER BY a.id");
  ASSERT_EQ(3U, unmatched.size());
  for (const auto& row : unmatched) {
    EXPECT_EQ(SqlValueType::Null, row[1].type());
  }
}

TEST_F(ReadLoweringJoin, ReplaysRightRowsAfterAnUnmatchedLeftPrefix) {
  const auto rows = Execute(
      "SELECT a.id,b.id,c.id FROM items a LEFT JOIN items b ON 0 "
      "RIGHT JOIN items c ON b.id=c.id ORDER BY c.id");
  ASSERT_EQ(3U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(SqlValueType::Null, rows[index][0].type());
    EXPECT_EQ(SqlValueType::Null, rows[index][1].type());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][2].integer_value());
  }
}

TEST_F(ReadLoweringJoin, SharesOneReadableBodyAcrossSixtyFourRightReplays) {
  for (const std::size_t sources : {2U, 8U, 32U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT 1 FROM Items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " RIGHT JOIN Items t" + std::to_string(index) + " ON 0";
    }
    sql += " LIMIT 0";
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(sources,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRead)));
    EXPECT_EQ(sources - 1U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_LE(program.instructions().size(), sources * sources * 2U + sources * 64U + 32U);
    RecordProperty("instructions_for_" + std::to_string(sources) + "_right_sources",
                   std::to_string(program.instructions().size()));
  }
}

TEST_F(ReadLoweringJoin, ComposesFullExtensionsThroughSixtyFourSourcesWithoutCopyingConsumers) {
  for (const std::size_t sources : {2U, 8U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT count() FROM Items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " FULL JOIN Items t" + std::to_string(index) + " ON 0";
    }
    const auto rows = Execute(sql);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(static_cast<std::int64_t>(sources * 3U), rows[0][0].integer_value());
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_EQ(sources - 1U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
    EXPECT_LE(program.instructions().size(), sources * sources * 2U + sources * 96U + 128U);
  }
}

TEST_F(ReadLoweringJoin, AppliesInnerForwardConditionsAndConsumesLeftRowsInAllDestinations) {
  const auto forward = Execute(
      "SELECT a.id,b.id,c.id FROM items a JOIN items b ON c.id=b.id "
      "JOIN items c ON a.id=c.id ORDER BY a.id");
  ASSERT_EQ(3U, forward.size());
  const auto grouped = Execute(
      "SELECT a.id,count(),count(b.id),sum(b.id),b._rowid_ "
      "FROM items a LEFT JOIN items b ON a.id=b.id AND b.id<2 "
      "GROUP BY a.id ORDER BY a.id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(1, grouped[index][1].integer_value());
    EXPECT_EQ(index == 0U ? 1 : 0, grouped[index][2].integer_value());
    if (index == 0U) {
      EXPECT_EQ(1, grouped[index][3].integer_value());
      EXPECT_EQ(1, grouped[index][4].integer_value());
    } else {
      EXPECT_EQ(SqlValueType::Null, grouped[index][3].type());
      EXPECT_EQ(SqlValueType::Null, grouped[index][4].type());
    }
  }
  const auto distinct = Execute(
      "SELECT DISTINCT b.id FROM items a LEFT JOIN items b ON a.id=b.id AND b.id<2 "
      "ORDER BY b.id");
  ASSERT_EQ(2U, distinct.size());
  EXPECT_EQ(SqlValueType::Null, distinct[0][0].type());
  EXPECT_EQ(1, distinct[1][0].integer_value());
  const auto demanded = Execute(
      "SELECT a.id,b.id FROM items a LEFT JOIN items b ON 0 "
      "UNION SELECT 99,99 LIMIT 1");
  ASSERT_EQ(1U, demanded.size());
  EXPECT_EQ(2, demanded[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, demanded[0][1].type());
  const auto unconditional =
      Execute("SELECT a.id,b.id FROM items a LEFT JOIN items b UNION SELECT 99,99 LIMIT 1");
  ASSERT_EQ(1U, unconditional.size());
}

TEST_F(ReadLoweringJoin, EvaluatesLeftOnOnlyForPhysicalCandidates) {
  const CustomEnvironment custom;
  callback_trace.clear();
  const auto rows = Execute(
      "SELECT trace_argument(a.id),b.id FROM items a LEFT JOIN items b "
      "ON trace_filter(b.id)>99",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(9U, std::ranges::count(callback_trace, "filter"));
  EXPECT_EQ(3U, std::ranges::count(callback_trace, "argument"));
  for (const auto& row : rows) {
    EXPECT_EQ(SqlValueType::Null, row[1].type());
  }
  callback_count = 0;
  EXPECT_TRUE(Execute("SELECT failing() FROM items a LEFT JOIN items b ON failing() "
                      "LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, EvaluatesFullOnOnceAndNeverMarksVirtualRightRows) {
  const CustomEnvironment custom;
  callback_trace.clear();
  const auto rows = Execute(
      "SELECT trace_argument(coalesce(a.id,b.id)),a.id,b.id FROM items a "
      "FULL JOIN items b ON trace_filter(b.id)>99",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(6U, rows.size());
  EXPECT_EQ(9U, std::ranges::count(callback_trace, "filter"));
  EXPECT_EQ(6U, std::ranges::count(callback_trace, "argument"));
  std::size_t left_only = 0;
  std::size_t right_only = 0;
  for (const auto& row : rows) {
    if (row[1].type() == SqlValueType::Null) {
      ++right_only;
      EXPECT_NE(SqlValueType::Null, row[2].type());
    } else {
      ++left_only;
      EXPECT_EQ(SqlValueType::Null, row[2].type());
    }
  }
  EXPECT_EQ(3U, left_only);
  EXPECT_EQ(3U, right_only);
}

TEST_F(ReadLoweringJoin, ShortCircuitsComputedJoinKeysWithinTheirExistingCandidatePhase) {
  const auto rows = Execute(
      "SELECT count() FROM items a JOIN items b ON 0 "
      "AND b.id=abs(a.id-a.id-9223372036854775807-1)");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  const auto guarded = Execute(
      "SELECT count() FROM items a JOIN items b ON a.id<0 "
      "AND b.id=abs(a.id-a.id-9223372036854775807-1)");
  ASSERT_EQ(1U, guarded.size());
  EXPECT_EQ(0, guarded[0][0].integer_value());
}

TEST_F(ReadLoweringJoin, KeepsComputedProbesBehindForwardOnCallbacks) {
  EXPECT_THROW(static_cast<void>(Execute("SELECT count() FROM items a JOIN items b "
                                         "ON c.id>0 AND abs(a.id-a.id-9223372036854775807-1)>0 "
                                         "JOIN items c ON c.id=a.id+1000")),
               std::runtime_error);
}

TEST_F(ReadLoweringJoin, UsesNativeVolatileKeyInvocationPhases) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view key;
    std::size_t calls;
  };
  for (const Case test : {Case{"trace_argument(a.id)", 3U}, Case{"trace_argument(2)", 1U}}) {
    SCOPED_TRACE(test.key);
    callback_trace.clear();
    const auto rows =
        Execute("SELECT a.id,b.id FROM items a JOIN items b ON b.id=" + std::string{test.key},
                custom.Binder(), custom.Vm());
    EXPECT_EQ(3U, rows.size());
    EXPECT_EQ(test.calls, static_cast<std::size_t>(std::ranges::count(callback_trace, "argument")));
  }
}

TEST_F(ReadLoweringJoin, EvaluatesDeterministicScalarAccessKeysOncePerPrefix) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT a.id,b.id FROM items a JOIN items b "
      "ON b.id=deterministic_trace(a.id) ORDER BY a.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(3U, callback_count);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][1].integer_value());
  }
}

TEST_F(ReadLoweringJoin, ConsumesOnlyTheSelectedRepeatedOnOccurrence) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT (b.id=deterministic_trace(a.id) AND 1) AS x "
      "FROM items a LEFT JOIN items b ON x AND x ORDER BY a.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(9U, callback_count);
  for (const auto& row : rows) {
    EXPECT_EQ(1, row[0].integer_value());
  }
}

TEST_F(ReadLoweringJoin, PreservesMergedScopesAcrossGroupingSetsAndValuesCores) {
  const auto grouped = Execute(
      "SELECT id,count(),count(b.id) FROM items a LEFT JOIN items b USING(id) "
      "GROUP BY id HAVING count()>0 ORDER BY id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), grouped[index][0].integer_value());
    EXPECT_EQ(1, grouped[index][1].integer_value());
    EXPECT_EQ(1, grouped[index][2].integer_value());
  }
  struct Case {
    std::string_view sql;
    std::array<std::int64_t, 4> expected;
  };
  const std::array cases{
      Case{.sql = "SELECT id FROM items a LEFT JOIN items b USING(id) UNION SELECT 99 ORDER BY 1",
           .expected = {1, 2, 3, 99}},
      Case{.sql = "VALUES(0) UNION ALL SELECT id FROM items a NATURAL LEFT JOIN items b ORDER BY 1",
           .expected = {0, 1, 2, 3}},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto rows = Execute(test_case.sql);
    ASSERT_EQ(4U, rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      EXPECT_EQ(test_case.expected[index], rows[index][0].integer_value());
    }
  }
  const CustomEnvironment custom;
  callback_count = 0;
  const auto demanded = Execute(
      "SELECT id FROM items a LEFT JOIN items b USING(id) "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, demanded.size());
  EXPECT_EQ(2, demanded[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, KeepsUsingRepresentativesInTheirCoreAcrossSixtyFourSources) {
  for (const std::size_t sources : {2U, 8U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT id,t" + std::to_string(sources - 1U) + ".id FROM items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " LEFT JOIN items t" + std::to_string(index) + " USING(id)";
    }
    sql += " ORDER BY id";
    const auto rows = Execute(sql);
    ASSERT_EQ(3U, rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      const auto id = static_cast<std::int64_t>(index + 1U);
      EXPECT_EQ(id, rows[index][0].integer_value());
      EXPECT_EQ(id, rows[index][1].integer_value());
    }
  }
}

TEST_F(ReadLoweringJoin, SharesOneReadableBodyAcrossSixtyFourLeftSources) {
  for (const std::size_t sources : {2U, 8U, 32U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT 1 FROM Items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " LEFT JOIN Items t" + std::to_string(index) + " ON 0";
    }
    sql += " LIMIT 0";
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(sources,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRead)));
    EXPECT_EQ(sources - 1U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::NullRow)));
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_LE(program.instructions().size(), sources * 48U + 32U);
    RecordProperty("instructions_for_" + std::to_string(sources) + "_sources",
                   std::to_string(program.instructions().size()));
  }
}

TEST(PlanLoweringApi, ExposesStableErrorsAndBaseMappings) {
  EXPECT_EQ("invalid_input", PlanLoweringErrorCodeName(PlanLoweringErrorCode::InvalidInput));
  EXPECT_EQ("unsupported_plan", PlanLoweringErrorCodeName(PlanLoweringErrorCode::UnsupportedPlan));
  EXPECT_EQ("resource_limit", PlanLoweringErrorCodeName(PlanLoweringErrorCode::ResourceLimit));
  EXPECT_EQ("internal_invariant",
            PlanLoweringErrorCodeName(PlanLoweringErrorCode::InternalInvariant));
  EXPECT_EQ("unknown",
            PlanLoweringErrorCodeName(static_cast<PlanLoweringErrorCode>(255)));  // NOLINT
  EXPECT_EQ(ErrorCode::Misuse,
            PlanLoweringError{.code = PlanLoweringErrorCode::InvalidInput}.base_error_code());
  EXPECT_EQ(ErrorCode::Generic,
            PlanLoweringError{.code = PlanLoweringErrorCode::UnsupportedPlan}.base_error_code());
  EXPECT_EQ(ErrorCode::TooLarge,
            PlanLoweringError{.code = PlanLoweringErrorCode::ResourceLimit}.base_error_code());
  EXPECT_EQ(ErrorCode::Internal,
            PlanLoweringError{.code = PlanLoweringErrorCode::InternalInvariant}.base_error_code());
}

TEST(PlanLowering, LowersGlobalAggregatePlans) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow("SELECT count() FROM Items", catalog);

  LowerPlanResult lowered = LowerPlan(plan);
  ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
  const std::vector<InstructionKind> kinds = InstructionKinds(*lowered);
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::OpenAggregate));
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::StepAggregate));
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::FinalizeAggregate));
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::CloseAggregate));
}

TEST(PlanLowering, RunsOrderOnlyAggregatesAndSkipsGlobalScalarOrderKeys) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const CustomEnvironment custom;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT count() FROM Items ORDER BY sum(id), failing()", catalog, custom.Binder());
  const std::vector<InstructionKind> kinds = InstructionKinds(program);

  EXPECT_EQ(2U, std::ranges::count(kinds, InstructionKind::OpenAggregate));
  EXPECT_EQ(2U, std::ranges::count(kinds, InstructionKind::StepAggregate));
  EXPECT_EQ(2U, std::ranges::count(kinds, InstructionKind::FinalizeAggregate));
  EXPECT_EQ(0U, std::ranges::count(kinds, InstructionKind::CallScalar));
  EXPECT_EQ(0U, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0U, std::ranges::count(kinds, InstructionKind::OpenTopN));
}

TEST(PlanLowering, RetainsGlobalOrderSnapshotsWithoutReadingInactiveGlobalInputCaptures) {
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  ASSERT_TRUE(
      ExecuteMutationProgram(
          LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(1,'hit',7.0)", catalog),
          vfs)
          .has_value());
  const ByteBuffer valid = ByteBuffer::CopyOf(vfs.database_bytes());
  ByteBuffer corrupt = valid.Clone();
  corrupt.mutable_view()[test::kWritePagerPageSize] = std::byte{0};
  struct Case {
    std::string_view sql;
    bool requires_table = false;
  };
  for (const Case& test_case :
       {Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 ORDER BY (SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 "
                    "ORDER BY EXISTS(SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o CROSS JOIN Items i "
                    "WHERE o.Name=?1 AND i.Name=?1 ORDER BY (SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT sum(EXISTS(SELECT o.Score)) FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*) FILTER(WHERE EXISTS(SELECT o.Score)) "
                    "FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 "
                    "ORDER BY sum(EXISTS(SELECT o.Score))"},
        Case{.sql = "SELECT (SELECT count(*) FROM Items i WHERE i.Name=?1 "
                    "ORDER BY o.Score) FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*),EXISTS(SELECT o.Score) FROM Items o WHERE o.Name=?1",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 "
                    "HAVING EXISTS(SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 ORDER BY sum(o.Score)",
             .requires_table = true}}) {
    for (const bool corrupt_input : {false, true}) {
      SCOPED_TRACE(test_case.sql);
      SCOPED_TRACE(corrupt_input);
      vfs.LoadDatabase(corrupt_input ? corrupt.view() : valid.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
      Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
      RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Text("hit")));
      RequireStatus(vm.AttachExecutionContext(
          VmExecutionContext{*pager_database, catalog->version().generation}));
      if (!corrupt_input) {
        vfs.FailDatabaseReadAfter(1U, ErrorCode::Io);
      }
      const auto stepped = vm.Step();
      if (test_case.requires_table) {
        ASSERT_FALSE(stepped.has_value());
        EXPECT_EQ(corrupt_input ? ErrorCode::Corruption : ErrorCode::Io, stepped.error().code());
        EXPECT_TRUE(vm.row().empty());
      } else {
        ASSERT_TRUE(stepped.has_value()) << stepped.error().ToString();
        EXPECT_EQ(VmStep::Row, *stepped);
        ASSERT_EQ(1U, vm.row().size());
        EXPECT_EQ(1, vm.row()[0].integer_value());
        EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      }
      RequireStatus(vm.Reset());
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(PlanLowering, RetainsGlobalOrderBindingLeavesBeforeElidingScalarKeys) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  const ByteBuffer valid = ByteBuffer::CopyOf(vfs.database_bytes());
  struct Case {
    std::string_view sql;
    bool retains_value = true;
    bool joined = false;
  };
  for (const Case& test_case :
       {Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY o.Name"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY coalesce(1,o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY (SELECT o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY EXISTS(SELECT o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 "
                    "ORDER BY EXISTS(SELECT 1 ORDER BY o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY (SELECT o.Name LIMIT 0)"},
        Case{.sql = "SELECT count(*) FROM Items o CROSS JOIN Plain p ORDER BY (SELECT o.Name)",
             .joined = true},
        Case{.sql = "SELECT sum(EXISTS(SELECT o.Name)) FROM Items o", .retains_value = false},
        Case{.sql = "SELECT count(*) FROM Items o ORDER BY (SELECT o.Name)",
             .retains_value = false}}) {
    for (const bool io_failure : {false, true}) {
      SCOPED_TRACE(test_case.sql);
      SCOPED_TRACE(io_failure);
      vfs.LoadDatabase(valid.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
      VmLimits limits{};
      if (!io_failure) {
        limits.maximum_value_bytes = 256;
      }
      Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core(), limits));
      RequireStatus(vm.AttachExecutionContext(
          VmExecutionContext{*pager_database, catalog->version().generation}));
      if (io_failure) {
        vfs.FailDatabaseReadAfter(test_case.joined ? 2U : 1U, ErrorCode::Io);
      }
      const auto stepped = vm.Step();
      if (test_case.retains_value) {
        ASSERT_FALSE(stepped.has_value());
        EXPECT_EQ(io_failure ? ErrorCode::Io : ErrorCode::TooLarge, stepped.error().code());
        EXPECT_TRUE(vm.row().empty());
      } else {
        ASSERT_TRUE(stepped.has_value()) << stepped.error().ToString();
        EXPECT_EQ(VmStep::Row, *stepped);
        ASSERT_EQ(1U, vm.row().size());
        EXPECT_EQ(3, vm.row()[0].integer_value());
        EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      }
      RequireStatus(vm.Reset());
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(PlanLowering, LowersIndexedMinMaxDirectionsAndReverseRanges) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();

  const BytecodeProgram minimum = LowerOrThrow("SELECT min(Score) FROM Items", catalog);
  const std::vector<InstructionKind> minimum_kinds = InstructionKinds(minimum);
  EXPECT_EQ(0U, std::ranges::count(minimum_kinds, InstructionKind::Last));
  EXPECT_EQ(1U, std::ranges::count(minimum_kinds, InstructionKind::Previous));
  EXPECT_EQ(2U, std::ranges::count(minimum_kinds, InstructionKind::SeekIndex));
  EXPECT_EQ(2U, std::ranges::count(minimum_kinds, InstructionKind::StepAggregate));

  const BytecodeProgram maximum = LowerOrThrow("SELECT max(Score) FROM Items", catalog);
  const std::vector<InstructionKind> maximum_kinds = InstructionKinds(maximum);
  EXPECT_EQ(1U, std::ranges::count(maximum_kinds, InstructionKind::Rewind));
  EXPECT_EQ(1U, std::ranges::count(maximum_kinds, InstructionKind::Next));
  EXPECT_EQ(1U, std::ranges::count(maximum_kinds, InstructionKind::SeekIndex));
  EXPECT_EQ(2U, std::ranges::count(maximum_kinds, InstructionKind::StepAggregate));

  const BytecodeProgram ranged =
      LowerOrThrow("SELECT min(Score) FROM Items WHERE Score>=?1 AND Score<?2", catalog);
  const auto seek = std::ranges::find_if(ranged.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<SeekIndexInstruction>(instruction);
  });
  const auto end = std::ranges::find_if(ranged.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<CheckIndexRangeInstruction>(instruction);
  });
  ASSERT_NE(ranged.instructions().end(), seek);
  ASSERT_NE(ranged.instructions().end(), end);
  EXPECT_EQ(IndexSeekMode::LessOrEqual, std::get<SeekIndexInstruction>(*seek).mode);
  EXPECT_EQ(IndexRangeEndMode::ReverseExclusive, std::get<CheckIndexRangeInstruction>(*end).mode);
}

TEST(PlanLowering, SeeksPastNullableMinMaxNullRegions) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();

  const BytecodeProgram ascending_min = LowerOrThrow("SELECT min(Name) FROM Items", catalog);
  const std::vector<IndexSeekMode> ascending_min_seeks = IndexSeekModes(ascending_min);
  ASSERT_FALSE(ascending_min_seeks.empty());
  EXPECT_EQ(IndexSeekMode::Greater, ascending_min_seeks.front());

  const BytecodeProgram descending_min = LowerOrThrow("SELECT min(Score) FROM Items", catalog);
  const std::vector<IndexSeekMode> descending_min_seeks = IndexSeekModes(descending_min);
  ASSERT_FALSE(descending_min_seeks.empty());
  EXPECT_EQ(IndexSeekMode::Less, descending_min_seeks.front());

  const BytecodeProgram ascending_max = LowerOrThrow("SELECT max(Name) FROM Items", catalog);
  const std::vector<IndexRangeEndMode> ascending_max_ends = IndexRangeEndModes(ascending_max);
  ASSERT_FALSE(ascending_max_ends.empty());
  EXPECT_EQ(IndexRangeEndMode::ReverseExclusive, ascending_max_ends.front());

  const BytecodeProgram descending_max = LowerOrThrow("SELECT max(Score) FROM Items", catalog);
  const std::vector<IndexRangeEndMode> descending_max_ends = IndexRangeEndModes(descending_max);
  ASSERT_FALSE(descending_max_ends.empty());
  EXPECT_EQ(IndexRangeEndMode::Exclusive, descending_max_ends.front());
}

TEST(PlanLowering, UsesCanonicalHomesForPrivateIndexedAggregateIsKeys) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const std::string_view sql : {
           "SELECT (SELECT min(Name) FROM Items WHERE Name IS ?1)",
           "SELECT (SELECT max(Name) FROM Items WHERE Name IS ?1)",
           "SELECT (SELECT min(Score) FROM Items WHERE Score IS NULL)",
           "SELECT (SELECT max(Score) FROM Items WHERE Score IS NULL)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_NO_THROW(static_cast<void>(LowerOrThrow(sql, catalog)));
  }
}

TEST(PlanLowering, ClassifiesIndexRangeNullabilityFromCanonicalCatalogMetadata) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 17},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE nullable_pk(id INTEGER PRIMARY KEY DESC, value TEXT)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "nullable_pk",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{.name = "value", .declared_type = "TEXT"},
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{0},
      .name = "sqlite_autoindex_nullable_pk_1",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::PrimaryKey,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{0},
                  .collation_name = "BINARY",
                  .order = SortOrder::Descending,
              },
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
  });
  auto created = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(created.has_value()) << created.error().detail;
  const CatalogSnapshotPtr nullable = IndexedMutationCatalog();
  struct Case {
    CatalogSnapshotPtr catalog;
    ColumnId column;
    bool nullable = false;
  };
  const std::array cases{
      Case{.catalog = nullable, .column = ColumnId{1}, .nullable = true},
      Case{.catalog = IndexedMutationCatalog(true), .column = ColumnId{1}},
      Case{.catalog = nullable, .column = ColumnId{0}},
      Case{.catalog = *created, .column = ColumnId{0}, .nullable = true},
  };
  for (const Case& test_case : cases) {
    for (const SortOrder order : {SortOrder::Ascending, SortOrder::Descending}) {
      for (const PhysicalScanDirection direction :
           {PhysicalScanDirection::Forward, PhysicalScanDirection::Reverse}) {
        for (const bool prefix : {false, true}) {
          SCOPED_TRACE(test_case.catalog->table(TableId{0}).name);
          SCOPED_TRACE(test_case.column.value);
          SCOPED_TRACE(static_cast<int>(order));
          SCOPED_TRACE(static_cast<int>(direction));
          SCOPED_TRACE(prefix);
          PhysicalIndexScanNode index{
              .table = TableId{0},
              .range =
                  PhysicalIndexRange{
                      .column = test_case.column,
                      .order = order,
                      .upper = PhysicalRangeBound{.inclusive = false},
                  },
              .direction = direction,
          };
          if (prefix) {
            index.equalities.push_back(PhysicalIndexEquality{});
          }
          auto resolved = lowering_internal::ResolveIndexTraversal(index, *test_case.catalog);
          ASSERT_TRUE(resolved.has_value()) << resolved.error().detail;
          const auto& traversal = *resolved;
          const bool lower_starts =
              (order == SortOrder::Ascending) == (direction == PhysicalScanDirection::Forward);
          const PhysicalRangeBound* upper = &*index.range->upper;
          EXPECT_EQ(lower_starts ? nullptr : upper, traversal.start.expression);
          EXPECT_EQ(lower_starts ? upper : nullptr, traversal.end.expression);
          EXPECT_EQ(test_case.nullable && lower_starts, traversal.start.implicit_null);
          EXPECT_EQ(test_case.nullable && !lower_starts, traversal.end.implicit_null);
          const std::size_t prefix_count = prefix ? 1U : 0U;
          const std::size_t start_count =
              prefix_count + static_cast<std::size_t>(traversal.start.has_range_term());
          const std::size_t end_count =
              prefix_count + static_cast<std::size_t>(traversal.end.has_range_term());
          EXPECT_EQ(prefix_count + static_cast<std::size_t>(!lower_starts || test_case.nullable),
                    start_count);
          EXPECT_EQ(prefix_count + static_cast<std::size_t>(lower_starts || test_case.nullable),
                    end_count);
          EXPECT_EQ(start_count != 0U, traversal.has_start_key);
          EXPECT_EQ(end_count != 0U, traversal.has_end_key);
          EXPECT_EQ(!traversal.start.has_range_term(), traversal.start.inclusive());
          EXPECT_EQ(!traversal.end.has_range_term(), traversal.end.inclusive());
        }
      }
    }
  }
}

TEST(PlanLowering, OmitsImplicitNullSeekForEffectiveNotNullRanges) {
  for (const bool not_null : {false, true}) {
    SCOPED_TRACE(not_null);
    const BytecodeProgram program =
        LowerOrThrow("SELECT Name FROM Items WHERE Name<?1", IndexedMutationCatalog(not_null));
    ASSERT_EQ(1U, program.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, program.cursors()[0].storage);
    const auto seeks = IndexSeekModes(program);
    EXPECT_EQ(not_null ? 0U : 1U, seeks.size());
    if (!not_null) {
      ASSERT_FALSE(seeks.empty());
      EXPECT_EQ(IndexSeekMode::Greater, seeks.front());
    }
    const auto end = std::ranges::find_if(program.instructions(), [](const Instruction& value) {
      return std::holds_alternative<CheckIndexRangeInstruction>(value);
    });
    ASSERT_NE(program.instructions().end(), end);
    EXPECT_EQ(1U, std::get<CheckIndexRangeInstruction>(*end).key_count);
    EXPECT_EQ(IndexRangeEndMode::Exclusive, std::get<CheckIndexRangeInstruction>(*end).mode);
  }
}

TEST(PlanLowering, LowersNoncoveringTwoPassNullOrderingWithoutASorter) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const std::string_view ordering : {"Name NULLS LAST", "Name DESC NULLS FIRST"}) {
    SCOPED_TRACE(ordering);
    const BytecodeProgram program =
        LowerOrThrow("SELECT Score FROM Items ORDER BY " + std::string{ordering}, catalog);
    EXPECT_EQ(2U, program.cursors().size());
    EXPECT_EQ(0, std::ranges::count(InstructionKinds(program), InstructionKind::OpenSorter));
    EXPECT_EQ(0, std::ranges::count(InstructionKinds(program), InstructionKind::OpenTopN));
  }
}

TEST(PlanLowering, ResolvesNativeNullPartitionsAcrossPhysicalDirections) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const IndexId index : {IndexId{0}, IndexId{1}}) {
    for (const PhysicalScanDirection direction :
         {PhysicalScanDirection::Forward, PhysicalScanDirection::Reverse}) {
      const PhysicalIndexScanNode scan{
          .index = index,
          .direction = direction,
          .two_pass_null_order = true,
      };
      const auto resolved = lowering_internal::ResolveIndexTraversal(scan, *catalog);
      ASSERT_TRUE(resolved.has_value()) << resolved.error().detail;
      EXPECT_TRUE(resolved->has_start_key);
      EXPECT_TRUE(resolved->has_end_key);
      EXPECT_TRUE(resolved->start.implicit_null);
      EXPECT_TRUE(resolved->end.implicit_null);
      EXPECT_EQ((index == IndexId{1}) != (direction == PhysicalScanDirection::Reverse),
                resolved->nulls_first);
    }
  }
}

TEST(PlanLowering, RejectsInvalidTwoPassNullIndexMetadata) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  PhysicalIndexScanNode scan{
      .index = IndexId{catalog->indexes().size()},
      .two_pass_null_order = true,
  };
  EXPECT_FALSE(lowering_internal::ResolveIndexTraversal(scan, *catalog).has_value());
  scan.index = IndexId{0};
  scan.equalities.resize(catalog->index(scan.index).terms.size());
  EXPECT_FALSE(lowering_internal::ResolveIndexTraversal(scan, *catalog).has_value());
  scan.equalities.clear();
  scan.range = PhysicalIndexRange{};
  EXPECT_FALSE(lowering_internal::ResolveIndexTraversal(scan, *catalog).has_value());
}

TEST(PlanLowering, RejectsInvalidCatalogIdentitiesDuringIndexTraversal) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  PhysicalIndexScanNode index{
      .table = TableId{catalog->tables().size()},
      .range =
          PhysicalIndexRange{
              .column = ColumnId{1},
              .upper = PhysicalRangeBound{},
          },
  };
  auto invalid_table = lowering_internal::ResolveIndexTraversal(index, *catalog);
  ASSERT_FALSE(invalid_table.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InternalInvariant, invalid_table.error().code);
  index.table = TableId{0};
  index.range->column = ColumnId{catalog->table(index.table).columns.size()};
  auto invalid_column = lowering_internal::ResolveIndexTraversal(index, *catalog);
  ASSERT_FALSE(invalid_column.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InternalInvariant, invalid_column.error().code);
}

TEST(PlanLowering, LowersGroupedAggregateModifiers) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram distinct =
      LowerOrThrow("SELECT name,count(DISTINCT id) FROM items GROUP BY name", catalog);
  EXPECT_EQ(1U, distinct.relations().size());
  EXPECT_EQ(1U, std::ranges::count(InstructionKinds(distinct), InstructionKind::OpenRelation));

  const BytecodeProgram filtered =
      LowerOrThrow("SELECT name,count() FILTER (WHERE id>1) FROM items GROUP BY name", catalog);
  EXPECT_TRUE(filtered.relations().empty());
  EXPECT_TRUE(filtered.sorters().empty());
  EXPECT_EQ(1U, filtered.hash_groups().size());

  const BytecodeProgram ordered =
      LowerOrThrow("SELECT name,group_concat(id ORDER BY id) FROM items GROUP BY name", catalog);
  EXPECT_EQ(2U, ordered.sorters().size());
  EXPECT_EQ(2U, std::ranges::count(InstructionKinds(ordered), InstructionKind::OpenSorter));
}

TEST(ReadLowering, PreservesGlobalAggregateSkippingAndErrors) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));
  const CustomEnvironment custom;

  const BytecodeProgram zero =
      LowerOrThrow("SELECT sum(failing()) FROM items LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());

  const BytecodeProgram offset = LowerOrThrow(
      "SELECT failing(),count() FROM items LIMIT -1 OFFSET 1", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(offset, *pager_database, catalog->version().generation, custom.Vm()).empty());

  const BytecodeProgram immediate =
      LowerOrThrow("SELECT sum(failing()) FROM items", catalog, custom.Binder());
  Vm immediate_vm = TakeValue(Vm::Create(immediate, custom.Vm()));
  RequireStatus(immediate_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto immediate_error = immediate_vm.Step();
  ASSERT_FALSE(immediate_error.has_value());
  EXPECT_EQ(ErrorCode::Generic, immediate_error.error().code());

  const BytecodeProgram delayed =
      LowerOrThrow("SELECT group_concat(name) FROM items", catalog, custom.Binder());
  Vm delayed_vm = TakeValue(Vm::Create(delayed, custom.Vm(), VmLimits{.maximum_value_bytes = 5}));
  RequireStatus(delayed_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto delayed_error = delayed_vm.Step();
  ASSERT_FALSE(delayed_error.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, delayed_error.error().code());
}

TEST(ReadLowering, PreservesGlobalAggregateRepresentatives) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  };
  add_row(1, "alpha", SqlValue::Real(1.5));
  add_row(2, "beta", SqlValue::Real(3.0));
  add_row(3, "gamma", SqlValue{});

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());

  const BytecodeProgram ordinary = LowerOrThrow("SELECT id,count() FROM Items", catalog);
  const auto ordinary_rows = ExecuteRows(ordinary, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, ordinary_rows.size());
  EXPECT_EQ(1, ordinary_rows[0][0].integer_value());
  EXPECT_EQ(3, ordinary_rows[0][1].integer_value());

  const BytecodeProgram minimum_then_maximum =
      LowerOrThrow("SELECT id,min(Score),max(Score) FROM Items", catalog);
  const auto minimum_then_maximum_rows =
      ExecuteRows(minimum_then_maximum, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, minimum_then_maximum_rows.size());
  EXPECT_EQ(2, minimum_then_maximum_rows[0][0].integer_value());
  EXPECT_EQ(1.5, minimum_then_maximum_rows[0][1].real_value());
  EXPECT_EQ(3.0, minimum_then_maximum_rows[0][2].real_value());

  const BytecodeProgram maximum_then_minimum =
      LowerOrThrow("SELECT id,max(Score),min(Score) FROM Items", catalog);
  const auto maximum_then_minimum_rows =
      ExecuteRows(maximum_then_minimum, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, maximum_then_minimum_rows.size());
  EXPECT_EQ(1, maximum_then_minimum_rows[0][0].integer_value());
  EXPECT_EQ(3.0, maximum_then_minimum_rows[0][1].real_value());
  EXPECT_EQ(1.5, maximum_then_minimum_rows[0][2].real_value());

  const BytecodeProgram all_null =
      LowerOrThrow("SELECT id,min(Score) FROM Items WHERE Score IS NULL", catalog);
  const auto all_null_rows = ExecuteRows(all_null, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, all_null_rows.size());
  EXPECT_EQ(3, all_null_rows[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, all_null_rows[0][1].type());

  const BytecodeProgram empty = LowerOrThrow("SELECT id,count() FROM Items WHERE 0", catalog);
  const auto empty_rows = ExecuteRows(empty, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, empty_rows.size());
  EXPECT_EQ(SqlValueType::Null, empty_rows[0][0].type());
  EXPECT_EQ(0, empty_rows[0][1].integer_value());

  const BytecodeProgram representative_having =
      LowerOrThrow("SELECT count() FROM Items HAVING id=1", catalog);
  EXPECT_EQ(
      1U,
      ExecuteRows(representative_having, *pager_database, catalog->version().generation).size());

  RequireStatus(pager->EndRead());
  NativeVfs indexed_vfs;
  pager_database = TakeValue(BtreeDatabase::Open(indexed_vfs, IndexFixturePath().string()));
  pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr indexed =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 107}));
  const BytecodeProgram indexed_covering = LowerOrThrow("SELECT id,min(score) FROM items", indexed);
  EXPECT_TRUE(
      std::ranges::any_of(indexed_covering.instructions(), [](const Instruction& instruction) {
        const auto* step = std::get_if<StepAggregateInstruction>(&instruction);
        return step != nullptr && step->effect_output.has_value();
      }));
  const auto indexed_covering_rows =
      ExecuteRows(indexed_covering, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, indexed_covering_rows.size());
  EXPECT_EQ(4096, indexed_covering_rows[0][0].integer_value());
  EXPECT_EQ(0, indexed_covering_rows[0][1].integer_value());

  const BytecodeProgram indexed_noncovering =
      LowerOrThrow("SELECT payload,min(score) FROM items", indexed);
  const auto indexed_noncovering_rows =
      ExecuteRows(indexed_noncovering, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, indexed_noncovering_rows.size());
  EXPECT_FALSE(BlobBytes(indexed_noncovering_rows[0][0]).empty());
  EXPECT_EQ(0, indexed_noncovering_rows[0][1].integer_value());
}

TEST(ReadLowering, ExecutesAggregateFiltersDistinctAndLocalOrdering) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT count(DISTINCT score) FILTER (WHERE id>1),"
      "group_concat(name ORDER BY id DESC),"
      "group_concat(DISTINCT category ORDER BY category) "
      "FROM items",
      catalog);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &memory);

  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("gamma,beta,alpha", TextBytes(rows[0][1]));
  EXPECT_EQ("one,two", TextBytes(rows[0][2]));
}

TEST(ReadLowering, PreservesAggregateModifierEvaluationSchedules) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 111}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  callback_trace.clear();
  const BytecodeProgram filtered = LowerOrThrow(
      "SELECT group_concat(trace_argument(name) ORDER BY trace_key(id)) "
      "FILTER (WHERE trace_filter(id>1)) FROM items",
      catalog, custom.Binder());
  const auto filtered_rows =
      ExecuteRows(filtered, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, filtered_rows.size());
  EXPECT_EQ("beta,gamma", TextBytes(filtered_rows[0][0]));
  EXPECT_EQ((std::vector<std::string>{
                "filter",
                "filter",
                "key",
                "argument",
                "filter",
                "key",
                "argument",
            }),
            callback_trace);

  callback_trace.clear();
  const BytecodeProgram minimum =
      LowerOrThrow("SELECT min(trace_argument(score) ORDER BY trace_key(id)) FROM items", catalog,
                   custom.Binder());
  const auto minimum_rows =
      ExecuteRows(minimum, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, minimum_rows.size());
  EXPECT_EQ(1.5, minimum_rows[0][0].real_value());
  EXPECT_EQ((std::vector<std::string>{"argument", "argument", "argument"}), callback_trace);

  callback_count = 0;
  const BytecodeProgram reused =
      LowerOrThrow("SELECT group_concat(volatile_counter() ORDER BY volatile_counter()) FROM items",
                   catalog, custom.Binder());
  const auto reused_rows =
      ExecuteRows(reused, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, reused_rows.size());
  EXPECT_EQ("1,2,3", TextBytes(reused_rows[0][0]));
  EXPECT_EQ(3U, callback_count);

  const BytecodeProgram separator = LowerOrThrow(
      "SELECT group_concat(name,'-' ORDER BY id DESC),"
      "string_agg(name,'/' ORDER BY id DESC),"
      "count(name ORDER BY id DESC),"
      "sum(id ORDER BY name DESC),"
      "total(id ORDER BY name DESC),"
      "avg(id ORDER BY name DESC) "
      "FROM items",
      catalog);
  const auto separator_rows = ExecuteRows(separator, *pager_database, catalog->version().generation,
                                          VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, separator_rows.size());
  EXPECT_EQ("gamma-beta-alpha", TextBytes(separator_rows[0][0]));
  EXPECT_EQ("gamma/beta/alpha", TextBytes(separator_rows[0][1]));
  EXPECT_EQ(3, separator_rows[0][2].integer_value());
  EXPECT_EQ(6, separator_rows[0][3].integer_value());
  EXPECT_EQ(6.0, separator_rows[0][4].real_value());
  EXPECT_EQ(2.0, separator_rows[0][5].real_value());

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT group_concat(failing() ORDER BY failing()) "
      "FILTER (WHERE failing()) FROM items LIMIT 0",
      catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm(), &memory)
          .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram numeric_distinct = LowerOrThrow(
      "SELECT count(DISTINCT numeric_representative()) FROM items", catalog, custom.Binder());
  const auto numeric_distinct_rows = ExecuteRows(
      numeric_distinct, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, numeric_distinct_rows.size());
  EXPECT_EQ(1, numeric_distinct_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);
}

TEST(ReadLowering, PreservesAggregateDistinctOrderedRepresentatives) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        SqlValue::Integer(score),
    };
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  };
  add_row(1, "A", 30);
  add_row(2, "a", 10);
  add_row(3, "B", 20);
  add_row(4, "b", 40);

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram unique = LowerOrThrow(
      "SELECT group_concat(DISTINCT Name COLLATE NOCASE "
      "ORDER BY Name COLLATE NOCASE) FROM Items",
      catalog);
  const auto unique_rows = ExecuteRows(unique, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, unique_rows.size());
  EXPECT_EQ("a,b", TextBytes(unique_rows[0][0]));

  const BytecodeProgram ordinary = LowerOrThrow(
      "SELECT group_concat(DISTINCT Name COLLATE NOCASE ORDER BY Score) FROM Items", catalog);
  const auto ordinary_rows = ExecuteRows(ordinary, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, ordinary_rows.size());
  EXPECT_EQ("B,A", TextBytes(ordinary_rows[0][0]));

  const BytecodeProgram grouped = LowerOrThrow(
      "SELECT id<=3,group_concat(DISTINCT Name COLLATE NOCASE ORDER BY Score) "
      "FROM Items GROUP BY id<=3 ORDER BY 1",
      catalog);
  const auto grouped_rows = ExecuteRows(grouped, *pager_database, catalog->version().generation,
                                        VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, grouped_rows.size());
  EXPECT_EQ(0, grouped_rows[0][0].integer_value());
  EXPECT_EQ("b", TextBytes(grouped_rows[0][1]));
  EXPECT_EQ(1, grouped_rows[1][0].integer_value());
  EXPECT_EQ("B,A", TextBytes(grouped_rows[1][1]));
}

TEST(ReadLowering, PreservesFilteredAndDistinctMinMaxRepresentativeGates) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        SqlValue::Integer(score),
    };
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  };
  add_row(1, "replace", 2);
  add_row(2, "replace", 1);
  add_row(3, "replace", 1);
  add_row(4, "keep", 1);
  add_row(5, "keep", 2);
  add_row(6, "keep", 2);
  add_row(7, "filtered", 2);
  add_row(8, "filtered", 1);

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram stale_replace =
      LowerOrThrow("SELECT id,min(DISTINCT Score) FROM Items WHERE id<=3", catalog);
  const auto stale_replace_rows =
      ExecuteRows(stale_replace, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, stale_replace_rows.size());
  EXPECT_EQ(3, stale_replace_rows[0][0].integer_value());
  EXPECT_EQ(1.0, stale_replace_rows[0][1].real_value());

  const BytecodeProgram stale_keep =
      LowerOrThrow("SELECT id,min(DISTINCT Score) FROM Items WHERE id>=4 AND id<=6", catalog);
  const auto stale_keep_rows = ExecuteRows(
      stale_keep, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, stale_keep_rows.size());
  EXPECT_EQ(4, stale_keep_rows[0][0].integer_value());
  EXPECT_EQ(1.0, stale_keep_rows[0][1].real_value());

  const BytecodeProgram grouped = LowerOrThrow(
      "SELECT Name,id,min(DISTINCT Score) FROM Items WHERE id<=6 GROUP BY Name ORDER BY Name",
      catalog);
  const auto grouped_rows = ExecuteRows(grouped, *pager_database, catalog->version().generation,
                                        VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, grouped_rows.size());
  EXPECT_EQ("keep", TextBytes(grouped_rows[0][0]));
  EXPECT_EQ(4, grouped_rows[0][1].integer_value());
  EXPECT_EQ("replace", TextBytes(grouped_rows[1][0]));
  EXPECT_EQ(3, grouped_rows[1][1].integer_value());

  const BytecodeProgram filtered =
      LowerOrThrow("SELECT id,min(Score) FILTER (WHERE id=3) FROM Items WHERE id<=3", catalog);
  const auto filtered_rows = ExecuteRows(filtered, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, filtered_rows.size());
  EXPECT_EQ(3, filtered_rows[0][0].integer_value());

  const BytecodeProgram rejected =
      LowerOrThrow("SELECT id,min(Score) FILTER (WHERE 0) FROM Items WHERE id<=3", catalog);
  const auto rejected_rows = ExecuteRows(rejected, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, rejected_rows.size());
  EXPECT_EQ(1, rejected_rows[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, rejected_rows[0][1].type());

  const BytecodeProgram global_final_skip = LowerOrThrow(
      "SELECT id,min(Score),max(id) FILTER (WHERE 0) "
      "FROM Items WHERE Name='filtered'",
      catalog);
  const auto global_final_skip_rows =
      ExecuteRows(global_final_skip, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, global_final_skip_rows.size());
  EXPECT_EQ(8, global_final_skip_rows[0][0].integer_value());

  const BytecodeProgram grouped_final_skip = LowerOrThrow(
      "SELECT Name,id,min(Score),max(id) FILTER (WHERE 0) "
      "FROM Items WHERE Name='filtered' GROUP BY Name",
      catalog);
  const auto grouped_final_skip_rows =
      ExecuteRows(grouped_final_skip, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, grouped_final_skip_rows.size());
  EXPECT_EQ(7, grouped_final_skip_rows[0][1].integer_value());
}

TEST(ReadLowering, SharesTemporaryStorageAcrossAggregateModifiers) {
  constexpr ByteCount kModifierSpillThreshold{64U * 1024U};
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 139}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const TemporaryStorageFactory file = TakeValue(
      TemporaryStorageFactory::Create(vfs, *pager,
                                      TemporaryStorageOptions{
                                          .mode = TemporaryStoreMode::File,
                                          .sorter_memory_threshold = kModifierSpillThreshold,
                                      }));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT flag+0,"
      "count(DISTINCT category),"
      "group_concat(category ORDER BY score DESC),"
      "group_concat(DISTINCT category ORDER BY category DESC) "
      "FROM items GROUP BY flag+0 ORDER BY 1",
      catalog);

  const auto memory_rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  const auto file_rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &file);
  ASSERT_EQ(memory_rows.size(), file_rows.size());
  ASSERT_EQ(2U, memory_rows.size());
  for (std::size_t row = 0; row < memory_rows.size(); ++row) {
    ASSERT_EQ(4U, memory_rows[row].size());
    ASSERT_EQ(4U, file_rows[row].size());
    EXPECT_EQ(memory_rows[row][0].integer_value(), file_rows[row][0].integer_value());
    EXPECT_EQ(memory_rows[row][1].integer_value(), file_rows[row][1].integer_value());
    EXPECT_EQ(TextBytes(memory_rows[row][2]), TextBytes(file_rows[row][2]));
    EXPECT_EQ(TextBytes(memory_rows[row][3]), TextBytes(file_rows[row][3]));
  }
}

TEST_F(ReadLoweringAggregateIntegration, DeduplicatesCompletedGroups) {
  const auto rows = Execute("SELECT DISTINCT count() FROM items GROUP BY id");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StreamsGlobalCompoundArms) {
  const auto rows = Execute("SELECT count() FROM items UNION ALL SELECT sum(id) FROM items");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(6, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, DeduplicatesGlobalUnionRows) {
  const auto rows = Execute("SELECT count() FROM items UNION SELECT count() FROM items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, OrdersMixedCompoundArms) {
  const auto rows = Execute(
      "SELECT count() FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 3 OFFSET 1");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[2][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, OrdersCompoundsThroughExpressionAliases) {
  const auto rows = Execute("SELECT 7 AS true,7+0 UNION ALL SELECT true+0,9 ORDER BY true+0");
  ASSERT_EQ(2U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  ASSERT_EQ(2U, rows[1].size());
  EXPECT_EQ(7, rows[0][0].integer_value());
  EXPECT_EQ(7, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(9, rows[1][1].integer_value());

  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"SELECT 7 AS false,7+0 UNION ALL SELECT false+0,9 ORDER BY false+0", {{7, 7}, {0, 9}}},
      Case{R"(SELECT 7 AS x,7+0 UNION ALL SELECT 2,9 ORDER BY "X"+0)", {{7, 7}, {2, 9}}},
      Case{"SELECT 7 AS x,3 AS x,7+1 UNION ALL SELECT 2,9,1 ORDER BY x+1", {{2, 9, 1}, {7, 3, 8}}},
      Case{"SELECT id AS x,id+1 FROM items UNION ALL SELECT 9,10 ORDER BY x+1",
           {{1, 2}, {2, 3}, {3, 4}, {9, 10}}},
      Case{"SELECT sum(id) AS x,sum(id)+1 FROM items UNION ALL SELECT 0,1 ORDER BY x+1",
           {{0, 1}, {6, 7}}},
      Case{"SELECT (SELECT 7) AS x,(SELECT 7)+0 "
           "UNION ALL SELECT 1 AS x,1+0 ORDER BY x+0",
           {{1, 1}, {7, 7}}},
      Case{"SELECT (SELECT 7) IN () AS x,((SELECT 7) IN ())+0 "
           "UNION ALL SELECT 2,9 ORDER BY x+0",
           {{0, 0}, {2, 9}}},
      Case{"SELECT a.id+b.id AS x,a.id+b.id+1 FROM items a JOIN items b ON b.id=a.id "
           "UNION ALL SELECT 0,1 ORDER BY x+1",
           {{0, 1}, {2, 3}, {4, 5}, {6, 7}}},
      Case{"SELECT EXISTS(SELECT o.id AS x,o.id+1 UNION ALL SELECT 0,1 ORDER BY x+1) "
           "FROM items o",
           {{1}, {1}, {1}}},
      Case{R"(SELECT 7 AS x WHERE EXISTS(SELECT "x" AS y,"x"+0 )"
           "UNION ALL SELECT 0,1 ORDER BY y+0)",
           {{7}}},
      Case{"SELECT EXISTS(SELECT o.id AS x,sum(o.id)+0 "
           "UNION ALL SELECT 0,1 ORDER BY sum(x)+0) FROM items o",
           {{1}}},
      Case{"SELECT sum(id) AS x FROM items HAVING EXISTS(SELECT x AS y,x+0 "
           "UNION ALL SELECT 0,1 ORDER BY y+0)",
           {{6}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto actual = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), actual.size());
    for (std::size_t row = 0; row < actual.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), actual[row].size());
      for (std::size_t column = 0; column < actual[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, actual[row][column].type());
        EXPECT_EQ(test.expected[row][column], actual[row][column].integer_value());
      }
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, OrdersByNativeEagerComparisonSources) {
  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"VALUES(7,30),(8,20) UNION ALL SELECT 2,40 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column2,1",
           {{8, 20}, {7, 30}, {2, 40}}},
      Case{"VALUES(7,30),(8,20),(9,10) UNION ALL SELECT 2,40 "
           "ORDER BY \"*\".\"3-row values clause\".CoLuMn2",
           {{9, 10}, {8, 20}, {7, 30}, {2, 40}}},
      Case{"VALUES(7),(8) UNION ALL SELECT 9 "
           "ORDER BY (\"2-ROW VALUES CLAUSE\".column1) COLLATE NOCASE DESC",
           {{9}, {8}, {7}}},
      Case{"VALUES(7,30),(8,20),(9 IS 9,10),(10,40),(11 IS 11,50),(12,60) "
           "UNION ALL SELECT 2,70 ORDER BY \"2-ROW VALUES CLAUSE\".column2",
           {{1, 10}, {8, 20}, {7, 30}, {10, 40}, {1, 50}, {12, 60}, {2, 70}}},
      Case{"SELECT (VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM items o WHERE v",
           {{1}, {1}, {1}}},
      Case{"SELECT EXISTS(VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM items o WHERE v",
           {{1}, {1}, {1}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto actual = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), actual.size());
    for (std::size_t row = 0; row < actual.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), actual[row].size());
      for (std::size_t column = 0; column < actual[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, actual[row][column].type());
        EXPECT_EQ(test.expected[row][column], actual[row][column].integer_value());
      }
    }
  }
  const auto collated = Execute(
      "VALUES('b' COLLATE NOCASE),('A') UNION ALL SELECT 'x' "
      "ORDER BY \"2-ROW VALUES CLAUSE\".column1");
  ASSERT_EQ(3U, collated.size());
  EXPECT_EQ("A", TextBytes(collated[0][0]));
  EXPECT_EQ("b", TextBytes(collated[1][0]));
  EXPECT_EQ("x", TextBytes(collated[2][0]));
}

TEST_F(ReadLoweringAggregateIntegration, OrdersInterleavedCompoundKeysInSqlOrder) {
  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"SELECT 1 AS x,9 UNION ALL SELECT 2,8 AS y ORDER BY y,x", {{2, 8}, {1, 9}}},
      Case{"SELECT 7 AS x,3 AS y UNION ALL SELECT 2,9 ORDER BY y,x,y", {{7, 3}, {2, 9}}},
      Case{"SELECT 2 AS x,7 UNION ALL SELECT 1,7 AS y ORDER BY y,x", {{1, 7}, {2, 7}}},
      Case{"SELECT 1,9 UNION ALL SELECT 2,8 AS y UNION ALL SELECT 3 AS x,7 ORDER BY x,y",
           {{1, 9}, {2, 8}, {3, 7}}},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS y ORDER BY y,column1,y",
           {{7, 3}, {1, 4}, {9, 5}, {2, 9}}},
      Case{"SELECT (SELECT 7) AS x,7+0 UNION ALL SELECT 8 AS x,8+0 ORDER BY x+0,1 DESC",
           {{7, 7}, {8, 8}}},
      Case{"SELECT sum((SELECT id)) AS x,sum((SELECT id))+1 FROM items "
           "UNION ALL SELECT 0,1 AS y ORDER BY y,x",
           {{0, 1}, {6, 7}}},
      Case{"SELECT EXISTS(SELECT 1,2 UNION ALL SELECT 3,4 "
           "ORDER BY 1 COLLATE missing_a,2 COLLATE missing_b)",
           {{1}}},
      Case{"SELECT 2 AS x,7 UNION SELECT 1,7 AS y ORDER BY y COLLATE BINARY,x", {{1, 7}, {2, 7}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto actual = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), actual.size());
    for (std::size_t row = 0; row < actual.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), actual[row].size());
      for (std::size_t column = 0; column < actual[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, actual[row][column].type());
        EXPECT_EQ(test.expected[row][column], actual[row][column].integer_value());
      }
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, ResolvesCompoundNamesThroughTheirNativeOutputTerms) {
  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", {{7, 3}, {2, 9}}},
      Case{R"(VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY "COLUMN1")", {{7, 3}, {2, 9}}},
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1 COLLATE NOCASE DESC",
           {{2, 9}, {7, 3}}},
      Case{R"(SELECT 7,3 UNION ALL SELECT 2,9 AS "7" ORDER BY "7")", {{7, 3}, {2, 9}}},
      Case{R"(SELECT 5+2,3 UNION ALL SELECT 2,9 AS "5+2" ORDER BY "5+2")", {{7, 3}, {2, 9}}},
      Case{"SELECT 7 AS column1,3 UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{2, 9}, {7, 3}}},
      Case{"VALUES(7,3),(8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{2, 9}, {7, 3}, {8, 4}}},
      Case{"VALUES(7,3),(8 IS 8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{7, 3}, {1, 4}, {2, 9}}},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{1, 4}, {2, 9}, {7, 3}, {9, 5}}},
      Case{"VALUES(7,3),(8,4),(9 IS 9,5),(10,6) "
           "UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{1, 5}, {2, 9}, {7, 3}, {8, 4}, {10, 6}}},
      Case{"VALUES(7),(8 IS 8) UNION ALL SELECT 9 ORDER BY (8 IS 8)", {{1}, {7}, {9}}},
      Case{"VALUES(1),(2) UNION ALL SELECT abs(7) ORDER BY abs(7)", {{1}, {2}, {7}}},
      Case{"VALUES(7,3) UNION SELECT 2,9 AS column1 ORDER BY column1", {{7, 3}, {2, 9}}},
      Case{"SELECT (SELECT o.id AS x UNION ALL SELECT 0 ORDER BY x) FROM items o", {{0}, {0}, {0}}},
      Case{"SELECT (SELECT o.id UNION ALL SELECT 0 AS id ORDER BY id) FROM items o",
           {{0}, {0}, {0}}},
      Case{"SELECT id,9 FROM items UNION ALL SELECT 8,0 AS id ORDER BY id",
           {{1, 9}, {2, 9}, {3, 9}, {8, 0}}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t row = 0; row < rows.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), rows[row].size());
      for (std::size_t column = 0; column < rows[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, rows[row][column].type());
        EXPECT_EQ(test.expected[row][column], rows[row][column].integer_value());
      }
    }
  }

  const auto mixed = Execute(R"(VALUES(7,'column1'),(8 IS 8,'z'),(9,'a') )"
                             R"(UNION ALL SELECT 2,'b' AS column1 ORDER BY "column1")");
  const std::array<std::int64_t, 4> expected_ids{9, 2, 7, 1};
  const std::array expected_text{"a", "b", "column1", "z"};
  ASSERT_EQ(expected_ids.size(), mixed.size());
  for (std::size_t index = 0; index < mixed.size(); ++index) {
    ASSERT_EQ(2U, mixed[index].size());
    EXPECT_EQ(expected_ids[index], mixed[index][0].integer_value());
    EXPECT_EQ(expected_text[index], TextBytes(mixed[index][1]));
  }

  const auto strings = Execute(R"(SELECT "y",3 UNION ALL SELECT "x",9 AS y ORDER BY y)");
  ASSERT_EQ(2U, strings.size());
  ASSERT_EQ(2U, strings[0].size());
  ASSERT_EQ(2U, strings[1].size());
  EXPECT_EQ("y", TextBytes(strings[0][0]));
  EXPECT_EQ(3, strings[0][1].integer_value());
  EXPECT_EQ("x", TextBytes(strings[1][0]));
  EXPECT_EQ(9, strings[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, OrdersDistinctGroupedRows) {
  const auto rows = Execute("SELECT DISTINCT count() FROM items GROUP BY score IS NULL ORDER BY 1");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesIndexedMinMaxCompoundArms) {
  const auto rows = Execute("SELECT min(name) FROM items UNION ALL SELECT max(name) FROM items");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ("gamma", TextBytes(rows[1][0]));
}

TEST_F(ReadLoweringAggregateIntegration, CompletesNoncoveringGroupedIndexArms) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name='alpha' GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ("fallback", TextBytes(rows[1][0]));
  EXPECT_EQ(0, rows[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ClosesGroupedIndexOnMissingSeekWithoutOpeningTable) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name='missing' GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("fallback", TextBytes(rows[0][0]));
  EXPECT_EQ(0, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ClosesGroupedIndexOnRangeEndWithoutOpeningTable) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name<'a' GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("fallback", TextBytes(rows[0][0]));
  EXPECT_EQ(0, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, CompletesNullGroupedIndexKeysBeforeOpeningCursors) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name=?1 GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const std::array parameters{SqlValue{}};
  const auto rows = Execute(kSql, BindEnvironment::Core(), VmEnvironment::Core(), parameters);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("fallback", TextBytes(rows[0][0]));
  EXPECT_EQ(0, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StopsCoveringGroupedIndexUnionAfterOneRow) {
  constexpr std::string_view kSql =
      "SELECT count() FROM items GROUP BY name UNION SELECT 0 LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_TRUE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StopsCoveringGroupedIndexUnionAllAfterOneRow) {
  constexpr std::string_view kSql =
      "SELECT count() FROM items GROUP BY name UNION ALL SELECT 0 LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_TRUE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, SkipsSatisfiedGlobalDistinctOrderOnlyExpressions) {
  constexpr std::string_view kSql =
      "SELECT DISTINCT count() FROM items ORDER BY abs(-9223372036854775808)";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  const auto order = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), order);
  ASSERT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const BytecodeProgram program = LowerOrThrow(kSql, catalog());
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenTopN));
  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, CoalescesSatisfiedGroupedDistinctOrdering) {
  constexpr std::string_view kSql =
      "SELECT DISTINCT name,count() FROM items GROUP BY name ORDER BY name LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  const auto order = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), order);
  ASSERT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const BytecodeProgram program = LowerOrThrow(kSql, catalog());
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenTopN));
  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ(1, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StopsSatisfiedSortedDistinctOrderBeforeLaterArguments) {
  const CustomEnvironment custom;
  constexpr std::string_view kSql =
      "SELECT DISTINCT score IS NULL,count(fail_after_one(name)) FROM items "
      "GROUP BY score IS NULL ORDER BY score IS NULL DESC LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog(), custom.Binder());
  const auto order = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), order);
  ASSERT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const BytecodeProgram program = LowerOrThrow(kSql, catalog(), custom.Binder());
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenTopN));
  const auto rows = Execute(kSql, custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, OrdersSingletonDistinctAggregatePayloadColumns) {
  constexpr std::string_view kSql =
      "SELECT DISTINCT name,count() FROM items GROUP BY name ORDER BY count()";
  const auto rows = Execute(kSql);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ("beta", TextBytes(rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(rows[2][0]));
  for (const auto& row : rows) {
    EXPECT_EQ(1, row[1].integer_value());
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesGroupedModifierCompoundArms) {
  const auto rows = Execute(
      "SELECT score IS NULL,count(DISTINCT category) FROM items GROUP BY score IS NULL "
      "UNION ALL SELECT 2,count() FROM items ORDER BY 1");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(0, rows[1][1].integer_value());
  EXPECT_EQ(2, rows[2][0].integer_value());
  EXPECT_EQ(3, rows[2][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, PreservesMixedSetBarriers) {
  const auto rows = Execute(
      "SELECT count() FROM items EXCEPT SELECT sum(id) FROM items "
      "UNION SELECT count() FROM items INTERSECT SELECT 3");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ContinuesAfterSuppressedAggregateArm) {
  const auto rows =
      Execute("SELECT count() FROM items HAVING 0 UNION ALL SELECT id FROM items WHERE rowid=2");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, AcceptsEmptyGroupedCompoundArms) {
  const auto rows =
      Execute("SELECT count() FROM items WHERE 0 GROUP BY id UNION ALL SELECT count() FROM items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, AcceptsSourceFreeGroupedCompoundArms) {
  const auto rows = Execute("SELECT 1,count() GROUP BY 1 UNION ALL SELECT 2,count() FROM items");
  ASSERT_EQ(2U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  ASSERT_EQ(2U, rows[1].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, AcceptsRowIdGroupedCompoundArms) {
  const auto rows = Execute(
      "SELECT count() FROM items WHERE rowid=2 GROUP BY id "
      "UNION ALL SELECT count() FROM items WHERE rowid=3 GROUP BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, DeduplicatesSourceFreeGroupedRows) {
  const auto rows = Execute("SELECT DISTINCT 1,count() GROUP BY 1");
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, EmitsEmptyGlobalAndSourceFreeAggregateRows) {
  const auto rows = Execute("SELECT count() FROM items WHERE 0 UNION ALL SELECT count()");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, SkipsGlobalProjectionBeforeOffset) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT failing()+count() FROM items "
      "UNION ALL SELECT sum(id) FROM items LIMIT 1 OFFSET 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(6, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SkipsGroupedProjectionBeforeOffset) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT failing()+count() FROM items GROUP BY id "
      "UNION ALL SELECT sum(id) FROM items LIMIT 1 OFFSET 3",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(6, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsGlobalUnionAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT count() FROM items UNION SELECT failing() LIMIT 1",
                            custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsGroupedUnionAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items GROUP BY id "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsSortedGroupedUnionAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items GROUP BY id+0 "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SkipsHavingRejectedGroupsBeforeDemandOneOutput) {
  const CustomEnvironment custom;
  constexpr std::string_view kSql =
      "SELECT volatile_counter()+count() FROM items GROUP BY id HAVING count()+id>2 "
      "UNION SELECT failing() LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog(), custom.Binder());
  ASSERT_TRUE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalHavingNode>(node.payload);
  }));
  const auto rows = Execute(kSql, custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsGroupedUnionAllAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items GROUP BY id "
      "UNION ALL SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsAfterFinalGroupedUnionRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items WHERE rowid=2 GROUP BY id "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsAfterFinalGroupedUnionAllRow) {
  const CustomEnvironment custom;
  const auto rows =
      Execute("SELECT count() FROM items GROUP BY id UNION ALL SELECT failing() LIMIT 3",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    EXPECT_EQ(1, row[0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SharesOffsetAcrossAggregateArms) {
  const auto rows = Execute(
      "SELECT count() FROM items UNION ALL SELECT sum(id) FROM items "
      "UNION ALL SELECT max(id)+100 FROM items LIMIT 1 OFFSET 2");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(103, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, EvaluatesCompoundLimitOnce) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count() FROM items UNION ALL SELECT sum(id) FROM items LIMIT volatile_counter()",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, BypassesEveryAggregateArmAndOffsetForLimitZero) {
  const CustomEnvironment custom;
  EXPECT_TRUE(Execute("SELECT count(failing()) FROM items GROUP BY id "
                      "UNION ALL SELECT count(failing()) FROM items LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ContinuesDemandOneAfterSuppressedAggregateArm) {
  const auto rows =
      Execute("SELECT count() FROM items HAVING 0 UNION SELECT count() FROM items LIMIT 1");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, SkipsAggregateRightArmOfEmptyExcept) {
  const CustomEnvironment custom;
  EXPECT_TRUE(Execute("SELECT 1 WHERE 0 EXCEPT SELECT count(failing()) FROM items", custom.Binder(),
                      custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SkipsAggregateRightArmOfEmptyIntersect) {
  const CustomEnvironment custom;
  EXPECT_TRUE(Execute("SELECT 1 WHERE 0 INTERSECT SELECT count(failing()) FROM items",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST(ReadLowering, BuildsCanonicalLookupAndRetainedProbeForEachAutomaticJoinedSource) {
  const auto catalog = TestCatalog();
  const PhysicalPlan physical = OptimizeOrThrow(
      "SELECT a.id,b.id,c.id,b.score,c.score FROM items a JOIN items b ON b.name=a.name "
      "JOIN items c ON c.name=b.name",
      catalog, BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  ASSERT_EQ(2, std::ranges::count_if(physical.nodes(), [](const PhysicalNode& node) {
              return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
            }));
  auto lowered = LowerPlan(physical);
  ASSERT_TRUE(lowered.has_value());
  const BytecodeProgram& program = *lowered;
  ASSERT_TRUE(program.relations().empty());
  ASSERT_EQ(2U, program.hash_joins().size());
  ASSERT_EQ(3U, program.cursors().size());
  const auto kinds = InstructionKinds(program);
  for (const InstructionKind kind : {InstructionKind::CheckHashJoin, InstructionKind::BuildHashJoin,
                                     InstructionKind::SealHashJoin, InstructionKind::ProbeHashJoin,
                                     InstructionKind::NextHashJoin}) {
    EXPECT_EQ(2, std::ranges::count(kinds, kind));
  }
  std::vector<const ProbeHashJoinInstruction*> probes;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* probe = std::get_if<ProbeHashJoinInstruction>(&instruction); probe != nullptr) {
      probes.push_back(probe);
    }
    if (const auto* rowid = std::get_if<ReadRowIdInstruction>(&instruction); rowid != nullptr) {
      EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursor(rowid->cursor).storage);
    }
  }

  ASSERT_EQ(2U, probes.size());
  EXPECT_LE(probes[0]->first_key.value() + probes[0]->key_count, probes[1]->first_key.value());
  for (const ProbeHashJoinInstruction* probe : probes) {
    EXPECT_EQ(1U, probe->key_count);
    const HashJoinDescriptor& desc = program.hash_join(probe->hash_join);
    EXPECT_EQ(1U, desc.key_columns.size());
    EXPECT_EQ(1U, desc.key_reject_null.size());
    EXPECT_EQ(3U, desc.total_field_count());
    const auto next =
        std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
          const auto* operation = std::get_if<NextHashJoinInstruction>(&instruction);
          return operation != nullptr && operation->hash_join == probe->hash_join;
        });
    ASSERT_NE(program.instructions().end(), next);
  }
}

TEST(ReadLowering, PreservesLiveOuterAutomaticRecordsWithOneSharedCachePage) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::Open(
      vfs, ReadCompatibilityFixturePath().string(), PagerOptions{.cache_capacity_pages = 1}));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 142}));
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                              .sorter_memory_threshold = ByteCount{1024}}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.name,c.name,b.score,c.score,b.name FROM items a "
      "JOIN items b ON b.score IS a.score JOIN items c ON c.score IS b.score "
      "WHERE a.id<=3 ORDER BY a.id",
      catalog, BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = factory.file_spill_enabled()});
  ASSERT_EQ(2U, program.hash_joins().size());
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &factory);
  ASSERT_EQ(3U, rows.size());
  const std::array<std::string_view, 3> names{"alpha", "beta", "gamma"};
  for (std::size_t row = 0; row < rows.size(); ++row) {
    EXPECT_EQ(static_cast<std::int64_t>(row + 1U), rows[row][0].integer_value());
    for (const std::size_t field : {1U, 2U, 5U}) {
      EXPECT_EQ(names[row], TextBytes(rows[row][field]));
    }
    for (const std::size_t field : {3U, 4U}) {
      EXPECT_EQ(row == 2U ? SqlValueType::Null : SqlValueType::Real, rows[row][field].type());
    }
  }
}

TEST(ReadLowering, CompilesSixtyFourDeclaredSourcesWithBoundedAutomaticAdmission) {
  std::string sql = "SELECT t0.id,t63.name FROM items t0";
  for (std::size_t source = 1; source < 64U; ++source) {
    sql += " JOIN items t" + std::to_string(source) + " ON t" + std::to_string(source) + ".name=t" +
           std::to_string(source - 1U) + ".name";
  }
  sql += " LIMIT 1";
  const PhysicalPlan physical =
      OptimizeOrThrow(sql, TestCatalog(), BindEnvironment::Core(),
                      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  const auto automatic = static_cast<std::size_t>(
      std::ranges::count_if(physical.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
      }));
  ASSERT_GT(automatic, 0U);
  const auto lowered = LowerPlan(physical);
  ASSERT_TRUE(lowered.has_value());
  EXPECT_EQ(automatic, lowered->hash_joins().size());
  EXPECT_EQ(64U, lowered->cursors().size());
}

TEST(ReadLowering, KeepsNestedJoinedIndexPrefixesInDisjointRegisterBlocks) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 149}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.id,c.id FROM items a JOIN items b ON b.category=a.category "
      "JOIN items c ON c.category=b.category AND c.score=b.score WHERE a.id=1",
      catalog);
  std::vector<const SeekIndexInstruction*> seeks;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
      seeks.push_back(seek);
    }
  }
  ASSERT_EQ(2U, seeks.size());
  EXPECT_NE(seeks[0]->cursor, seeks[1]->cursor);
  EXPECT_EQ(1U, seeks[0]->key_count);
  EXPECT_EQ(2U, seeks[1]->key_count);
  EXPECT_LE(seeks[0]->first_key.value() + seeks[0]->key_count, seeks[1]->first_key.value());
  ASSERT_EQ(3U, program.cursors().size());
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[2].storage);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  for (const SqlValue& value : rows[0]) {
    EXPECT_EQ(1, value.integer_value());
  }
}

TEST(ReadLowering, RetiresOrderedInnerCursorsBeforeTheNextOuterIteration) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 181}));
  const auto program = LowerOrThrow(
      "SELECT a.id,b.id FROM items a CROSS JOIN items b "
      "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.id LIMIT 1",
      catalog);
  const auto check =
      std::ranges::find_if(program.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<CheckTopNInstruction>(instruction);
      });
  ASSERT_NE(program.instructions().end(), check);
  const auto rejected = std::get<CheckTopNInstruction>(*check).rejected_target.value();
  ASSERT_LT(rejected + 1U, program.instructions().size());
  const auto* retired = std::get_if<NullRowInstruction>(&program.instructions()[rejected]);
  ASSERT_NE(nullptr, retired);
  EXPECT_FALSE(retired->enabled);
  EXPECT_TRUE(std::holds_alternative<JumpInstruction>(program.instructions()[rejected + 1U]));
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, database->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const auto rows = ExecuteRows(program, *database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
}

TEST(ReadLowering, RetiresBothCursorsOnOrderedInnerNoncoveringRangeRejection) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 183}));
  const auto program = LowerOrThrow(
      "SELECT a.id,b.id,b.payload FROM items a CROSS JOIN items b "
      "WHERE a.id<=2 AND b.score>=a.id AND b.score<=4 "
      "AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.score ASC LIMIT 1",
      catalog);
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, database->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const auto rows = ExecuteRows(program, *database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(3841, rows[0][1].integer_value());
}

TEST(ReadLowering, RejectsOversizedLookaheadRecordsBeforePublishingPriorBlocks) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 179}));
  const auto program = LowerOrThrow(
      "SELECT category,iif(id=2,'0123456789abcdef',''),iif(id=2,'abcdefghijklmnop','') "
      "FROM items WHERE category<='category-0002' ORDER BY category,score+0 LIMIT 1",
      catalog);
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, database->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  Vm vm =
      TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 32}));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*database, catalog->version().generation, temporary}));
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, failed.error().code());
  EXPECT_TRUE(vm.row().empty());
}

TEST(ReadLowering, RetainsNestedRangeEndsBeforeBackedgesInDisjointSourceBlocks) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 173}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const bool implicit_end : {false, true}) {
    SCOPED_TRACE(implicit_end);
    // Unary plus keeps the lower predicate but excludes it from index matching.
    const std::string barrier = implicit_end ? "+" : "";
    const BytecodeProgram program = LowerOrThrow(
        "SELECT p.id,b.id,c.id,b.payload,c.payload FROM probe_rows p JOIN key_rows b ON " +
            barrier +
            "b.numeric_key>=p.numeric_key AND b.numeric_key<=3 "
            "JOIN key_rows c ON " +
            barrier +
            "c.numeric_key>b.numeric_key AND c.numeric_key<=4 "
            "ORDER BY p.id+0,b.id,c.id",
        catalog);
    std::vector<const SeekIndexInstruction*> seeks;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
        seeks.push_back(seek);
      }
    }
    ASSERT_EQ(2U, seeks.size());
    ASSERT_EQ(5U, program.cursors().size());
    EXPECT_LE(seeks[0]->first_key.value() + seeks[0]->key_count, seeks[1]->first_key.value());
    for (const SeekIndexInstruction* seek : seeks) {
      ASSERT_EQ(1U, seek->key_count);
      const auto start =
          std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
            const auto* candidate = std::get_if<SeekIndexInstruction>(&instruction);
            return candidate != nullptr && candidate->cursor == seek->cursor;
          });
      const auto end =
          std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
            const auto* candidate = std::get_if<CheckIndexRangeInstruction>(&instruction);
            return candidate != nullptr && candidate->cursor == seek->cursor;
          });
      ASSERT_NE(program.instructions().end(), end);
      const auto& check = std::get<CheckIndexRangeInstruction>(*end);
      EXPECT_EQ(seek->first_key, check.first_key);
      EXPECT_EQ(1U, check.key_count);
      if (implicit_end) {
        EXPECT_EQ(IndexRangeEndMode::Exclusive, check.mode);
      }
      const auto start_position =
          static_cast<std::size_t>(std::ranges::distance(program.instructions().begin(), start));
      const auto end_position =
          static_cast<std::size_t>(std::ranges::distance(program.instructions().begin(), end));
      ASSERT_LT(start_position, end_position);
      EXPECT_TRUE(std::ranges::any_of(
          program.instructions().subspan(start_position + 1U, end_position - start_position - 1U),
          [&](const Instruction& instruction) {
            if (implicit_end) {
              const auto* load = std::get_if<LoadConstantInstruction>(&instruction);
              return load != nullptr && load->output == seek->first_key &&
                     program.constant(load->constant).type() == SqlValueType::Null;
            }
            const auto* copy = std::get_if<CopyInstruction>(&instruction);
            return copy != nullptr && copy->output == seek->first_key;
          }));
      if (implicit_end) {
        EXPECT_FALSE(std::ranges::any_of(
            program.instructions().subspan(start_position + 1U, end_position - start_position - 1U),
            [&](const Instruction& instruction) {
              const auto* affinity = std::get_if<ApplyAffinityInstruction>(&instruction);
              return affinity != nullptr &&
                     (affinity->input == seek->first_key || affinity->output == seek->first_key);
            }));
      }
      const auto next =
          std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
            const auto* candidate = std::get_if<NextInstruction>(&instruction);
            return candidate != nullptr && candidate->cursor == seek->cursor;
          });
      ASSERT_NE(program.instructions().end(), next);
      EXPECT_EQ(end_position, std::get<NextInstruction>(*next).next_target.value());
    }
    constexpr std::array<std::array<std::int64_t, 3>, 15> kExpected{{
        {1, 1, 4},
        {1, 1, 5},
        {1, 1, 7},
        {1, 2, 4},
        {1, 2, 5},
        {1, 2, 7},
        {1, 3, 4},
        {1, 3, 5},
        {1, 3, 7},
        {1, 4, 5},
        {1, 4, 7},
        {1, 5, 7},
        {2, 4, 5},
        {2, 4, 7},
        {2, 5, 7},
    }};
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(kExpected.size(), rows.size());
    for (std::size_t row = 0; row < rows.size(); ++row) {
      ASSERT_EQ(5U, rows[row].size());
      for (std::size_t column = 0; column < kExpected[row].size(); ++column) {
        EXPECT_EQ(kExpected[row][column], rows[row][column].integer_value());
      }
      EXPECT_EQ(SqlValueType::Text, rows[row][3].type());
      EXPECT_EQ(SqlValueType::Text, rows[row][4].type());
    }
  }
}

TEST(ReadLowering, ExecutesJoinedCoveringPrefixesAndCompletePreservedReplay) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 151}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  struct Case {
    std::string_view join;
    std::int64_t rows;
    std::int64_t left;
    std::int64_t right;
  };
  const std::array cases{
      Case{.join = "JOIN", .rows = 5, .left = 5, .right = 5},
      Case{.join = "LEFT JOIN", .rows = 8, .left = 8, .right = 5},
      Case{.join = "RIGHT JOIN", .rows = 12, .left = 5, .right = 12},
      Case{.join = "FULL JOIN", .rows = 15, .left = 8, .right = 12},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.join);
    const BytecodeProgram program =
        LowerOrThrow("SELECT count(),count(p.rowid),count(b.rowid) FROM probe_rows p " +
                         std::string{test_case.join} + " key_rows b ON b.text_key=p.text_key",
                     catalog);
    ASSERT_EQ(2U, program.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].size());
    EXPECT_EQ(test_case.rows, rows[0][0].integer_value());
    EXPECT_EQ(test_case.left, rows[0][1].integer_value());
    EXPECT_EQ(test_case.right, rows[0][2].integer_value());
  }
}

TEST(ReadLowering, KeepsNestedNoncoveringSourcesAndTheirRetainedPrefixesDistinct) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 157}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.payload,c.payload FROM items a JOIN items b ON b.category=a.category "
      "JOIN items c ON c.category=b.category AND c.score=b.score WHERE a.id=1",
      catalog);
  std::vector<const SeekIndexInstruction*> seeks;
  std::vector<const SeekTableRowIdInstruction*> lookups;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
      seeks.push_back(seek);
    } else if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
               lookup != nullptr) {
      lookups.push_back(lookup);
    }
  }
  ASSERT_EQ(2U, seeks.size());
  EXPECT_EQ(1U, seeks[0]->key_count);
  EXPECT_EQ(2U, seeks[1]->key_count);
  EXPECT_LE(seeks[0]->first_key.value() + seeks[0]->key_count, seeks[1]->first_key.value());
  ASSERT_EQ(2U, lookups.size());
  EXPECT_NE(lookups[0]->cursor, lookups[1]->cursor);
  EXPECT_EQ(lookups[0]->key, lookups[1]->key);
  ASSERT_EQ(5U, program.cursors().size());
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
  EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[2].storage);
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[3].storage);
  EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[4].storage);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(128U, BlobBytes(rows[0][1]).size());
  EXPECT_EQ(128U, BlobBytes(rows[0][2]).size());
}

TEST(ReadLowering, ExecutesJoinedNoncoveringPrefixesAndCompleteTableReplay) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 159}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  struct Case {
    std::string_view join;
    std::int64_t rows;
    std::int64_t left;
    std::int64_t right;
    bool replay = false;
  };
  const std::array cases{
      Case{.join = "JOIN", .rows = 5, .left = 5, .right = 5},
      Case{.join = "LEFT JOIN", .rows = 8, .left = 8, .right = 5},
      Case{.join = "RIGHT JOIN", .rows = 12, .left = 5, .right = 12, .replay = true},
      Case{.join = "FULL JOIN", .rows = 15, .left = 8, .right = 12, .replay = true},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.join);
    const BytecodeProgram program = LowerOrThrow(
        "SELECT count(),count(p.rowid),count(b.rowid),count(b.payload) "
        "FROM probe_rows p " +
            std::string{test_case.join} + " key_rows b ON b.text_key=p.text_key",
        catalog);
    ASSERT_EQ(3U, program.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
    EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[2].storage);
    const auto table_rewinds =
        std::ranges::count_if(program.instructions(), [](const Instruction& instruction) {
          const auto* rewind = std::get_if<RewindInstruction>(&instruction);
          return rewind != nullptr && rewind->cursor == CursorId{2};
        });
    EXPECT_EQ(test_case.replay ? 1 : 0, table_rewinds);
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(4U, rows[0].size());
    EXPECT_EQ(test_case.rows, rows[0][0].integer_value());
    EXPECT_EQ(test_case.left, rows[0][1].integer_value());
    EXPECT_EQ(test_case.right, rows[0][2].integer_value());
    EXPECT_EQ(test_case.right, rows[0][3].integer_value());
  }
}

TEST(ReadLowering, ExecutesEmptyJoinedNoncoveringSourcesAndReplay) {
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog = IndexedMutationCatalog();
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const std::string_view join : {"CROSS JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    for (const std::string_view operation : {"=", ">", "<"}) {
      SCOPED_TRACE(::testing::Message() << join << " " << operation);
      const BytecodeProgram program =
          LowerOrThrow("SELECT a.Name,b.Score FROM Items a " + std::string{join} +
                           " Items b ON b.Name" + std::string{operation} + "a.Name",
                       catalog);
      ASSERT_EQ(3U, program.cursors().size());
      EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
      EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[2].storage);
      EXPECT_TRUE(ExecuteRows(program, *pager_database, catalog->version().generation,
                              VmEnvironment::Core(), &memory)
                      .empty());
    }
  }
}

TEST(ReadLowering, ReplaysNoncoveringTablesInNativeOrderForPrivateAndAggregateConsumers) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 161}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const std::string_view predicate : {"b.text_key=p.text_key", "b.numeric_key>p.id"}) {
    for (const std::string_view join : {"RIGHT JOIN", "FULL JOIN"}) {
      SCOPED_TRACE(::testing::Message() << join << " " << predicate);
      const std::string source = " FROM empty_probe_rows p " + std::string{join} +
                                 " key_rows b ON " + std::string{predicate};
      const BytecodeProgram aggregate =
          LowerOrThrow("SELECT group_concat(b.payload)" + source, catalog);
      const auto rows = ExecuteRows(aggregate, *pager_database, catalog->version().generation,
                                    VmEnvironment::Core(), &memory);
      ASSERT_EQ(1U, rows.size());
      EXPECT_EQ(
          "one,zero-one,zeros-one,alpha,upper-alpha,null-one,null-two,"
          "beta-null,beta-five,same-one,same-two,null-three",
          TextBytes(rows[0][0]));
      const BytecodeProgram scalar =
          LowerOrThrow("SELECT (SELECT b.payload" + source + ")", catalog);
      const auto first = ExecuteRows(scalar, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &memory);
      ASSERT_EQ(1U, first.size());
      EXPECT_EQ("one", TextBytes(first[0][0]));
    }
  }
}

TEST(ReadLowering, ReplaysUnboundedCoveringRangeInputForPrivateAndAggregateConsumers) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 175}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const std::string_view join : {"RIGHT JOIN", "FULL JOIN"}) {
    const std::string source =
        " FROM empty_probe_rows p " + std::string{join} + " key_rows b ON b.numeric_key>p.id";
    const BytecodeProgram aggregate = LowerOrThrow("SELECT group_concat(b.id)" + source, catalog);
    ASSERT_EQ(2U, aggregate.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, aggregate.cursors()[1].storage);
    const auto rows = ExecuteRows(aggregate, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ("10,11,9,7,5,4,1,2,3,12,6,8", TextBytes(rows[0][0]));
    const BytecodeProgram scalar = LowerOrThrow("SELECT (SELECT b.id" + source + ")", catalog);
    const auto first = ExecuteRows(scalar, *pager_database, catalog->version().generation,
                                   VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, first.size());
    EXPECT_EQ(10, first[0][0].integer_value());
  }
}

TEST(ReadLowering, ReusesOneRowidScratchAcrossJoinedAndOrdinaryNoncoveringAggregateCores) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 163}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT count(b.payload) FROM probe_rows p JOIN key_rows b ON b.text_key=p.text_key "
      "UNION ALL SELECT count(payload) FROM key_rows WHERE text_key='alpha'",
      catalog);
  std::optional<RegisterId> rowid;
  std::size_t lookups = 0;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
        lookup != nullptr) {
      if (rowid.has_value()) {
        EXPECT_EQ(*rowid, lookup->key);
      } else {
        rowid = lookup->key;
      }
      ++lookups;
    }
  }
  EXPECT_EQ(3U, lookups);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(5, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
}

TEST(ReadLowering, SharesRowidScratchAcrossJoinedRangeOrdinaryRangeAndIndexedMinMax) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 177}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT count(b.payload) FROM probe_rows p JOIN key_rows b "
      "ON b.numeric_key>=p.numeric_key AND b.numeric_key<=5 "
      "UNION ALL SELECT count(payload) FROM key_rows WHERE text_key>'alpha' "
      "UNION ALL SELECT max(real_key) FROM key_rows WHERE numeric_key=1 AND payload!='none'",
      catalog);
  std::optional<RegisterId> rowid;
  std::size_t lookups = 0;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
        lookup != nullptr) {
      if (rowid.has_value()) {
        EXPECT_EQ(*rowid, lookup->key);
      } else {
        rowid = lookup->key;
      }
      ++lookups;
    }
  }
  EXPECT_EQ(7U, lookups);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(12, rows[0][0].integer_value());
  EXPECT_EQ(4, rows[1][0].integer_value());
  EXPECT_EQ(SqlValueType::Real, rows[2][0].type());
  EXPECT_EQ(1.0, rows[2][0].real_value());
}

TEST(ReadLowering, RetainsEachJoinedRowIdEndWhileSharingHeadComparisonScratch) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.id,c.id FROM items a CROSS JOIN items b CROSS JOIN items c "
      "WHERE a.id<=2 AND b.id>=a.id AND b.id<=a.id+1 AND c.id>=b.id AND c.id<=b.id+1 "
      "ORDER BY a.id,b.id,c.id",
      catalog);
  std::optional<RegisterId> rowid;
  std::optional<RegisterId> comparison;
  std::vector<RegisterId> ends;
  const auto instructions = program.instructions();
  for (std::size_t index = 1; index < instructions.size(); ++index) {
    const auto* compared = std::get_if<CompareInstruction>(&instructions[index]);
    const auto* read = std::get_if<ReadRowIdInstruction>(&instructions[index - 1U]);
    if (compared == nullptr || read == nullptr || compared->left != read->output) {
      continue;
    }
    EXPECT_EQ(TypeAffinity::Numeric, compared->affinity);
    if (rowid.has_value()) {
      EXPECT_EQ(*rowid, read->output);
      EXPECT_EQ(*comparison, compared->output);
    } else {
      rowid = read->output;
      comparison = compared->output;
    }
    EXPECT_FALSE(std::ranges::contains(ends, compared->right));
    ends.push_back(compared->right);
  }
  EXPECT_EQ(3U, ends.size());
  const auto rows = ExecuteRows(program, *database, catalog->version().generation);
  ASSERT_EQ(8U, rows.size());
  std::size_t index = 0;
  for (std::int64_t first = 1; first <= 2; ++first) {
    for (std::int64_t second = first; second <= first + 1; ++second) {
      for (std::int64_t third = second; third <= second + 1; ++third) {
        EXPECT_EQ(first, rows[index][0].integer_value());
        EXPECT_EQ(second, rows[index][1].integer_value());
        EXPECT_EQ(third, rows[index][2].integer_value());
        ++index;
      }
    }
  }
}

TEST(ReadLowering, ExecutesSixtyFourNoncoveringSourcesWithOneConsumerAndRowidScratch) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 165}));
  constexpr std::size_t kSources = 64;
  for (const bool range : {false, true}) {
    SCOPED_TRACE(range);
    std::string sql = "SELECT t0.id,t63.id,t63.payload FROM items t0";
    for (std::size_t source = 1; source < kSources; ++source) {
      const std::string current = "t" + std::to_string(source);
      const std::string previous = "t" + std::to_string(source - 1U);
      sql += " JOIN items " + current + " ON " + current + ".category" + (range ? ">=" : "=") +
             previous + ".category";
      if (range) {
        sql += " AND " + current + ".category<=" + previous + ".category";
      }
      sql += " AND " + current + ".payload=" + previous + ".payload";
    }
    sql += " WHERE t0.id=1";
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(kSources * 2U - 1U, program.cursors().size());
    EXPECT_EQ(kSources - 1U, std::ranges::count(kinds, InstructionKind::SeekIndex));
    EXPECT_EQ(kSources - 1U, std::ranges::count(kinds, InstructionKind::SeekTableRowId));
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_LE(program.instructions().size(), kSources * 32U + 128U);
    std::optional<RegisterId> rowid;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
          lookup != nullptr) {
        if (rowid.has_value()) {
          EXPECT_EQ(*rowid, lookup->key);
        } else {
          rowid = lookup->key;
        }
      }
    }
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1, rows[0][1].integer_value());
    EXPECT_EQ(128U, BlobBytes(rows[0][2]).size());
  }
}

void ExerciseJoinedIndexSuffixFailures(std::string_view predicate) {
  NativeVfs source_vfs;
  std::unique_ptr<BtreeDatabase> source_database =
      TakeValue(BtreeDatabase::Open(source_vfs, JoinedIndexFixturePath().string()));
  Pager* source = source_database == nullptr ? nullptr : &source_database->pager();
  RequireStatus(source->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*source_database, CatalogLoadOptions{.generation = 167}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT p.id,b.payload FROM probe_rows p JOIN key_rows b "
      "ON " +
          std::string{predicate} + " WHERE p.id=2",
      catalog);
  ASSERT_EQ(3U, program.cursors().size());
  ASSERT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
  const PageNumber root{program.cursors()[1].root_page.value()};
  ASSERT_EQ(ByteCount{512}, source->page_size());
  const auto geometry = TakeValue(BtreePageGeometry::Create(ByteCount{512}, ByteCount{512}));
  const auto size = std::filesystem::file_size(JoinedIndexFixturePath());
  ASSERT_LE(size, test::kWritePagerFileCapacity);
  ByteBuffer image{ByteCount{static_cast<std::size_t>(size)}};
  {
    std::ifstream input(JoinedIndexFixturePath(), std::ios::binary);
    ASSERT_TRUE(input);
    input.read(reinterpret_cast<char*>(image.mutable_view().data()),
               static_cast<std::streamsize>(size));
    ASSERT_TRUE(input);
  }
  enum class Fault {
    None,
    DanglingRowid,
    NonintegerRowid,
    MalformedRecord,
  };
  for (const Fault fault :
       {Fault::None, Fault::DanglingRowid, Fault::NonintegerRowid, Fault::MalformedRecord}) {
    SCOPED_TRACE(static_cast<int>(fault));
    ByteBuffer corrupted = image.Clone();
    const std::size_t page_offset = (root.value() - 1U) * 512U;
    const MutableByteView bytes = corrupted.mutable_view().subspan(page_offset, 512U);
    const auto page = TakeValue(BtreePageView::Parse(bytes, root, geometry));
    ASSERT_EQ(BtreePageType::LeafIndex, page.type());
    bool patched = false;
    for (std::size_t index = 0; index < page.cell_count(); ++index) {
      const auto cell = TakeValue(page.cell(index));
      const ByteView payload = cell.local_payload();
      const auto record = TakeValue(RecordView::Parse(payload));
      ASSERT_EQ(3U, record.field_count());
      if (TakeValue(record.field(2)).integer_value() != 4) {
        continue;
      }
      const auto offset = static_cast<std::size_t>(payload.data() - bytes.data());
      ASSERT_EQ(std::byte{1}, payload[record.header_size().value() - 1U]);
      ASSERT_EQ(std::byte{4}, payload.back());
      if (fault == Fault::DanglingRowid) {
        bytes[offset + payload.size() - 1U] = std::byte{127};
      } else if (fault == Fault::NonintegerRowid) {
        bytes[offset + record.header_size().value() - 1U] = std::byte{15};
      } else if (fault == Fault::MalformedRecord) {
        bytes[offset + record.header_size().value() - 1U] = std::byte{7};
      }
      patched = true;
      break;
    }
    ASSERT_TRUE(patched);
    test::WritePagerFixedVfs vfs{false};
    vfs.LoadDatabase(corrupted.view());
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    if (fault == Fault::None) {
      for (const std::string_view payload : {"alpha", "upper-alpha"}) {
        ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
        EXPECT_EQ(2, vm.row()[0].integer_value());
        EXPECT_EQ(payload, TextBytes(vm.row()[1]));
      }
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    } else {
      const auto failed = vm.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Corruption, failed.error().code());
      EXPECT_TRUE(vm.row().empty());
    }
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(pager->EndRead());
  }
}

TEST(ReadLowering, RejectsDanglingNonintegerAndMalformedJoinedIndexSuffixes) {
  for (const std::string_view predicate :
       {"b.text_key=p.text_key", "b.text_key>=p.text_key AND b.text_key<=p.text_key",
        "b.text_key<=p.text_key AND +b.id>=4 AND +b.id<=5"}) {
    SCOPED_TRACE(predicate);
    ExerciseJoinedIndexSuffixFailures(predicate);
  }
}

TEST(ReadLowering, SharesOneConsumerAcrossSixtyFourIndexedFullSources) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 153}));
  constexpr std::size_t kSources = 64;
  std::string sql = "SELECT 1 FROM items t0";
  for (std::size_t source = 1; source < kSources; ++source) {
    sql += " FULL JOIN items t" + std::to_string(source) + " ON t" + std::to_string(source) +
           ".category=t" + std::to_string(source - 1U) + ".category";
  }
  sql += " LIMIT 0";
  const BytecodeProgram program = LowerOrThrow(sql, catalog);
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(kSources - 1U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::SeekIndex)));
  EXPECT_EQ(kSources - 1U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
  EXPECT_LE(program.instructions().size(), kSources * kSources * 2U + kSources * 96U + 128U);
}

TEST(ReadLowering, ExecutesStableSortedGroupedAggregates) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 107}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT score IS NULL,count(),min(id) FROM items "
      "GROUP BY score IS NULL ORDER BY 1",
      catalog);
  const std::vector<std::vector<SqlValue>> rows = ExecuteRows(
      program, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);

  ASSERT_EQ(2U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[0][2].integer_value());
  ASSERT_EQ(3U, rows[1].size());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(1, rows[1][1].integer_value());
  EXPECT_EQ(3, rows[1][2].integer_value());

  const BytecodeProgram keys_only =
      LowerOrThrow("SELECT score IS NULL FROM items GROUP BY score IS NULL ORDER BY 1", catalog);
  const auto key_rows = ExecuteRows(keys_only, *pager_database, catalog->version().generation,
                                    VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, key_rows.size());
  EXPECT_EQ(0, key_rows[0][0].integer_value());
  EXPECT_EQ(1, key_rows[1][0].integer_value());
}

TEST(ReadLowering, ExecutesOrderedGroupedAggregatesAndStopsAfterLimit) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT flag,count(volatile_counter()) FROM items "
      "GROUP BY flag ORDER BY flag LIMIT 1",
      catalog, custom.Binder());
  const std::vector<std::vector<SqlValue>> rows =
      ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm());

  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2048, rows[0][1].integer_value());
  EXPECT_EQ(2048U, callback_count);
}

TEST(ReadLowering, ClosesPrivateOrderedGroupIndexesOnEarlyOutput) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const CustomEnvironment custom;
  callback_count = 0;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT (SELECT count(volatile_counter()) FROM items GROUP BY flag ORDER BY flag LIMIT 1)",
      catalog, custom.Binder());
  const auto rows =
      ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(1U, rows[0].size());
  EXPECT_EQ(2048, rows[0][0].integer_value());
  EXPECT_EQ(2048U, callback_count);
}

TEST(ReadLowering, PreservesGroupedRepresentativesAndSelectedKeys) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    const MutationOutcome outcome = TakeValue(ExecuteMutationProgram(insert, vfs, parameters));
    EXPECT_EQ(1U, outcome.changes);
  };
  add_row(1, "g", SqlValue::Integer(1));
  add_row(2, "g", SqlValue::Integer(0));
  add_row(3, "n", SqlValue{});
  add_row(4, "n", SqlValue{});
  add_row(5, "t", SqlValue::Integer(5));
  add_row(6, "t", SqlValue::Integer(5));
  add_row(7, "A", SqlValue::Integer(2));
  add_row(8, "a", SqlValue::Integer(1));

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram ordinary = LowerOrThrow(
      "SELECT Name,id,count() FROM Items WHERE id<=6 GROUP BY Name ORDER BY Name", catalog);
  const auto ordinary_rows = ExecuteRows(ordinary, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, ordinary_rows.size());
  EXPECT_EQ("g", TextBytes(ordinary_rows[0][0]));
  EXPECT_EQ(1, ordinary_rows[0][1].integer_value());
  EXPECT_EQ("n", TextBytes(ordinary_rows[1][0]));
  EXPECT_EQ(3, ordinary_rows[1][1].integer_value());
  EXPECT_EQ("t", TextBytes(ordinary_rows[2][0]));
  EXPECT_EQ(5, ordinary_rows[2][1].integer_value());

  const BytecodeProgram minimum_then_maximum = LowerOrThrow(
      "SELECT Name,id,min(Score),max(Score) FROM Items "
      "WHERE id<=6 GROUP BY Name ORDER BY Name",
      catalog);
  const auto minimum_then_maximum_rows =
      ExecuteRows(minimum_then_maximum, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, minimum_then_maximum_rows.size());
  EXPECT_EQ(1, minimum_then_maximum_rows[0][1].integer_value());
  EXPECT_EQ(4, minimum_then_maximum_rows[1][1].integer_value());
  EXPECT_EQ(5, minimum_then_maximum_rows[2][1].integer_value());

  const BytecodeProgram maximum_then_minimum = LowerOrThrow(
      "SELECT Name,id,max(Score),min(Score) FROM Items "
      "WHERE id<=6 GROUP BY Name ORDER BY Name",
      catalog);
  const auto maximum_then_minimum_rows =
      ExecuteRows(maximum_then_minimum, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, maximum_then_minimum_rows.size());
  EXPECT_EQ(2, maximum_then_minimum_rows[0][1].integer_value());
  EXPECT_EQ(4, maximum_then_minimum_rows[1][1].integer_value());
  EXPECT_EQ(5, maximum_then_minimum_rows[2][1].integer_value());

  const BytecodeProgram selected_key = LowerOrThrow(
      "SELECT Name,(Name||'') COLLATE NOCASE,id,min(Score) FROM Items "
      "WHERE id>=7 GROUP BY (Name||'') COLLATE NOCASE",
      catalog);
  const auto selected_key_rows = ExecuteRows(
      selected_key, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, selected_key_rows.size());
  ASSERT_EQ(4U, selected_key_rows[0].size());
  EXPECT_EQ("a", TextBytes(selected_key_rows[0][0]));
  EXPECT_EQ("A", TextBytes(selected_key_rows[0][1]));
  EXPECT_EQ(8, selected_key_rows[0][2].integer_value());
  EXPECT_EQ(1.0, selected_key_rows[0][3].real_value());

  const BytecodeProgram ordinary_having =
      LowerOrThrow("SELECT Name,count() FROM Items WHERE id<=2 GROUP BY Name HAVING id=2", catalog);
  EXPECT_TRUE(ExecuteRows(ordinary_having, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &memory)
                  .empty());

  const BytecodeProgram minimum_having = LowerOrThrow(
      "SELECT Name,min(Score) FROM Items WHERE id<=2 GROUP BY Name HAVING id=2", catalog);
  const auto minimum_having_rows =
      ExecuteRows(minimum_having, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, minimum_having_rows.size());
  EXPECT_EQ("g", TextBytes(minimum_having_rows[0][0]));
  EXPECT_EQ(0.0, minimum_having_rows[0][1].real_value());
}

TEST(ReadLowering, PreservesGroupedHavingOffsetAndTopNSkipping) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 113}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT volatile_counter(),count(volatile_counter()) FROM items "
      "GROUP BY score IS NULL LIMIT 0",
      catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram numeric = LowerOrThrow(
      "SELECT count() FROM items GROUP BY numeric_representative()", catalog, custom.Binder());
  const auto numeric_rows =
      ExecuteRows(numeric, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, numeric_rows.size());
  EXPECT_EQ(3, numeric_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram offset = LowerOrThrow(
      "SELECT volatile_counter(),score IS NULL,count() FROM items "
      "GROUP BY score IS NULL ORDER BY 2 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  const auto offset_rows =
      ExecuteRows(offset, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, offset_rows.size());
  EXPECT_EQ(1, offset_rows[0][0].integer_value());
  EXPECT_EQ(1, offset_rows[0][1].integer_value());
  EXPECT_EQ(1, offset_rows[0][2].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram having = LowerOrThrow(
      "SELECT volatile_counter(),score IS NULL,count() FROM items "
      "GROUP BY score IS NULL HAVING count()>1 ORDER BY 2",
      catalog, custom.Binder());
  const auto having_rows =
      ExecuteRows(having, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, having_rows.size());
  EXPECT_EQ(1, having_rows[0][0].integer_value());
  EXPECT_EQ(0, having_rows[0][1].integer_value());
  EXPECT_EQ(2, having_rows[0][2].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram sorted_limit =
      LowerOrThrow("SELECT count(fail_after_one(name)) FROM items GROUP BY id+0 LIMIT 1", catalog,
                   custom.Binder());
  const auto sorted_limit_rows = ExecuteRows(sorted_limit, *pager_database,
                                             catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, sorted_limit_rows.size());
  EXPECT_EQ(1, sorted_limit_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram top_n = LowerOrThrow(
      "SELECT volatile_counter(),score IS NULL,count() FROM items "
      "GROUP BY score IS NULL ORDER BY count() DESC LIMIT 1",
      catalog, custom.Binder());
  const auto top_n_rows =
      ExecuteRows(top_n, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, top_n_rows.size());
  EXPECT_EQ(1, top_n_rows[0][0].integer_value());
  EXPECT_EQ(0, top_n_rows[0][1].integer_value());
  EXPECT_EQ(2, top_n_rows[0][2].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST(ReadLowering, ExecutesGroupedEmptySingleLookupAndIndexAccess) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 127}));

  const BytecodeProgram empty =
      LowerOrThrow("SELECT count() FROM items WHERE 0 GROUP BY score IS NULL", catalog);
  {
    const TemporaryStorageFactory memory = TakeValue(TemporaryStorageFactory::Create(
        vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
    EXPECT_TRUE(ExecuteRows(empty, *pager_database, catalog->version().generation,
                            VmEnvironment::Core(), &memory)
                    .empty());
  }

  const BytecodeProgram single = LowerOrThrow("SELECT 1,count() GROUP BY 1", catalog);
  const auto single_rows = ExecuteRows(single, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, single_rows.size());
  EXPECT_EQ(1, single_rows[0][0].integer_value());
  EXPECT_EQ(1, single_rows[0][1].integer_value());

  const BytecodeProgram lookup =
      LowerOrThrow("SELECT name,count() FROM items WHERE id=2 GROUP BY name", catalog);
  const auto lookup_rows = ExecuteRows(lookup, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, lookup_rows.size());
  EXPECT_EQ("beta", TextBytes(lookup_rows[0][0]));
  EXPECT_EQ(1, lookup_rows[0][1].integer_value());

  RequireStatus(pager->EndRead());
  pager_database = TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr indexed =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 131}));

  const BytecodeProgram reverse = LowerOrThrow(
      "SELECT flag,count() FROM items GROUP BY flag ORDER BY flag DESC LIMIT 1", indexed);
  const auto reverse_rows = ExecuteRows(reverse, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, reverse_rows.size());
  EXPECT_EQ(1, reverse_rows[0][0].integer_value());
  EXPECT_EQ(2048, reverse_rows[0][1].integer_value());

  const BytecodeProgram ranged = LowerOrThrow(
      "SELECT score,count() FROM items WHERE score>=10 AND score<13 "
      "GROUP BY score ORDER BY score DESC",
      indexed);
  const auto ranged_rows = ExecuteRows(ranged, *pager_database, indexed->version().generation);
  ASSERT_EQ(3U, ranged_rows.size());
  EXPECT_EQ(12, ranged_rows[0][0].integer_value());
  EXPECT_EQ(11, ranged_rows[1][0].integer_value());
  EXPECT_EQ(10, ranged_rows[2][0].integer_value());

  const BytecodeProgram noncovering = LowerOrThrow(
      "SELECT category,payload,count() FROM items "
      "GROUP BY category ORDER BY category LIMIT 1",
      indexed);
  const auto noncovering_rows =
      ExecuteRows(noncovering, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, noncovering_rows.size());
  EXPECT_EQ("category-0001", TextBytes(noncovering_rows[0][0]));
  EXPECT_FALSE(BlobBytes(noncovering_rows[0][1]).empty());
  EXPECT_EQ(1, noncovering_rows[0][2].integer_value());
}

TEST(ReadLowering, ExecutesSpilledSortedGroupingWithOuterOrder) {
  constexpr ByteCount kGroupedSpillThreshold{64U * 1024U};
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 137}));
  const TemporaryStorageFactory temporary_storage = TakeValue(
      TemporaryStorageFactory::Create(vfs, *pager,
                                      TemporaryStorageOptions{
                                          .mode = TemporaryStoreMode::File,
                                          .sorter_memory_threshold = kGroupedSpillThreshold,
                                      }));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT flag+0,count() FROM items "
      "GROUP BY flag+0 ORDER BY count() DESC,1",
      catalog);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary_storage);

  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2048, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(2048, rows[1][1].integer_value());
}

TEST(ReadLowering, LowersAndExecutesValuesAndStreamingUnionAll) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));
  const CustomEnvironment custom;

  const BytecodeProgram values = LowerOrThrow("VALUES(1,'a'),(2,'b')", catalog);
  EXPECT_TRUE(values.cursors().empty());
  const auto value_rows = ExecuteRows(values, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, value_rows.size());
  EXPECT_EQ(1, value_rows[0][0].integer_value());
  EXPECT_EQ("a", TextBytes(value_rows[0][1]));
  EXPECT_EQ(2, value_rows[1][0].integer_value());
  EXPECT_EQ("b", TextBytes(value_rows[1][1]));

  const BytecodeProgram cohorts =
      LowerOrThrow("VALUES(7),(8),(9 IS 9),(10) UNION ALL SELECT 99 LIMIT 2 OFFSET 2", catalog);
  const auto cohort_rows = ExecuteRows(cohorts, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, cohort_rows.size());
  EXPECT_EQ(1, cohort_rows[0][0].integer_value());
  EXPECT_EQ(10, cohort_rows[1][0].integer_value());

  const BytecodeProgram table_values =
      LowerOrThrow("SELECT name FROM items UNION ALL VALUES('tail')", catalog);
  const auto table_value_rows =
      ExecuteRows(table_values, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, table_value_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_value_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(table_value_rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(table_value_rows[2][0]));
  EXPECT_EQ("tail", TextBytes(table_value_rows[3][0]));

  const BytecodeProgram two_tables =
      LowerOrThrow("SELECT name FROM items UNION ALL SELECT name FROM items WHERE id=2", catalog);
  ASSERT_EQ(2U, two_tables.cursors().size());
  const auto two_table_rows =
      ExecuteRows(two_tables, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, two_table_rows.size());
  EXPECT_EQ("alpha", TextBytes(two_table_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(two_table_rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(two_table_rows[2][0]));
  EXPECT_EQ("beta", TextBytes(two_table_rows[3][0]));

  const BytecodeProgram without_rowid =
      LowerOrThrow("SELECT a FROM wr UNION ALL SELECT a FROM wr", catalog);
  const auto without_rowid_rows =
      ExecuteRows(without_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, without_rowid_rows.size());
  EXPECT_EQ("right", TextBytes(without_rowid_rows[0][0]));
  EXPECT_EQ("left", TextBytes(without_rowid_rows[1][0]));
  EXPECT_EQ("right", TextBytes(without_rowid_rows[2][0]));
  EXPECT_EQ("left", TextBytes(without_rowid_rows[3][0]));

  callback_count = 0;
  const BytecodeProgram row_major = LowerOrThrow(
      "VALUES(volatile_counter(),volatile_counter()),"
      "(volatile_counter(),volatile_counter())",
      catalog, custom.Binder());
  const auto row_major_rows =
      ExecuteRows(row_major, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(2U, row_major_rows.size());
  EXPECT_EQ(1, row_major_rows[0][0].integer_value());
  EXPECT_EQ(2, row_major_rows[0][1].integer_value());
  EXPECT_EQ(3, row_major_rows[1][0].integer_value());
  EXPECT_EQ(4, row_major_rows[1][1].integer_value());
  EXPECT_EQ(4U, callback_count);

  callback_count = 0;
  const BytecodeProgram limited = LowerOrThrow(
      "SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT failing() LIMIT 1", catalog, custom.Binder());
  const auto limited_rows =
      ExecuteRows(limited, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, limited_rows.size());
  EXPECT_EQ(1, limited_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram table_limited =
      LowerOrThrow("SELECT name FROM items UNION ALL SELECT 'tail' LIMIT 2", catalog);
  const auto table_limited_rows =
      ExecuteRows(table_limited, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, table_limited_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_limited_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(table_limited_rows[1][0]));

  const BytecodeProgram source_free_offset = LowerOrThrow(
      "SELECT abs(-9223372036854775808) "
      "UNION ALL SELECT 2 LIMIT 1 OFFSET 1",
      catalog);
  const auto source_free_offset_rows =
      ExecuteRows(source_free_offset, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, source_free_offset_rows.size());
  EXPECT_EQ(2, source_free_offset_rows[0][0].integer_value());

  const BytecodeProgram table_offset = LowerOrThrow(
      "SELECT abs(-9223372036854775808) FROM items WHERE id=1 "
      "UNION ALL SELECT 2 LIMIT 1 OFFSET 1",
      catalog);
  const auto table_offset_rows =
      ExecuteRows(table_offset, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, table_offset_rows.size());
  EXPECT_EQ(2, table_offset_rows[0][0].integer_value());

  callback_count = 0;
  const BytecodeProgram eager = LowerOrThrow(
      "VALUES(deterministic_failing()),(2) "
      "UNION ALL SELECT 3 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  Vm eager_vm = TakeValue(Vm::Create(eager, custom.Vm()));
  RequireStatus(eager_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto eager_failure = eager_vm.Step();
  ASSERT_FALSE(eager_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, eager_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram null_test_eager = LowerOrThrow(
      "VALUES(deterministic_failing() IS NULL),(2) "
      "UNION ALL SELECT 3 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  Vm null_test_vm = TakeValue(Vm::Create(null_test_eager, custom.Vm()));
  RequireStatus(null_test_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto null_test_failure = null_test_vm.Step();
  ASSERT_FALSE(null_test_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, null_test_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram restarted_eager = LowerOrThrow(
      "VALUES(1),(2),(deterministic_failing() IS NULL),(4) "
      "UNION ALL SELECT 5 LIMIT 1 OFFSET 3",
      catalog, custom.Binder());
  Vm restarted_vm = TakeValue(Vm::Create(restarted_eager, custom.Vm()));
  RequireStatus(restarted_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto restarted_failure = restarted_vm.Step();
  ASSERT_FALSE(restarted_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, restarted_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram completed_cohort = LowerOrThrow(
      "VALUES(1),(2),(3 IS 3),(deterministic_failing()) "
      "UNION ALL SELECT 5 LIMIT 1 OFFSET 2",
      catalog, custom.Binder());
  const auto completed_rows =
      ExecuteRows(completed_cohort, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, completed_rows.size());
  EXPECT_EQ(1, completed_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram filtered = LowerOrThrow(
      "VALUES(deterministic_failing()),(2 IS 2) "
      "UNION ALL SELECT 3 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  const auto filtered_rows =
      ExecuteRows(filtered, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, filtered_rows.size());
  EXPECT_EQ(1, filtered_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero =
      LowerOrThrow("VALUES(failing()),(2) UNION ALL SELECT 3 LIMIT 0 OFFSET failing()", catalog,
                   custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram later =
      LowerOrThrow("SELECT 1 UNION ALL SELECT failing()", catalog, custom.Binder());
  Vm later_vm = TakeValue(Vm::Create(later, custom.Vm()));
  RequireStatus(later_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(later_vm.Step()));
  EXPECT_EQ(1, later_vm.row()[0].integer_value());
  const auto later_failure = later_vm.Step();
  ASSERT_FALSE(later_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, later_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram distinct_arm =
      LowerOrThrow("SELECT DISTINCT 1 FROM items UNION ALL SELECT 2", catalog);
  const auto distinct_arm_rows =
      ExecuteRows(distinct_arm, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(2U, distinct_arm_rows.size());
  EXPECT_EQ(1, distinct_arm_rows[0][0].integer_value());
  EXPECT_EQ(2, distinct_arm_rows[1][0].integer_value());

  const BytecodeProgram distinct_limited =
      LowerOrThrow("SELECT DISTINCT 1 FROM items UNION ALL SELECT 2 LIMIT 1", catalog);
  const auto distinct_limited_rows =
      ExecuteRows(distinct_limited, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(1U, distinct_limited_rows.size());
  EXPECT_EQ(1, distinct_limited_rows[0][0].integer_value());

  const BytecodeProgram distinct_zero = LowerOrThrow(
      "SELECT DISTINCT failing() FROM items UNION ALL SELECT 2 LIMIT 0", catalog, custom.Binder());
  callback_count = 0;
  EXPECT_TRUE(
      ExecuteRows(distinct_zero, *pager_database, catalog->version().generation, custom.Vm())
          .empty());
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram guarded = LowerOrThrow(
      "SELECT 1 FROM items WHERE id<0 AND abs(-9223372036854775808) "
      "UNION ALL SELECT 2",
      catalog);
  Vm guarded_vm = TakeValue(Vm::Create(guarded, VmEnvironment::Core()));
  RequireStatus(guarded_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto guard_failure = guarded_vm.Step();
  ASSERT_FALSE(guard_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, guard_failure.error().code());
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsValuesUnionAllParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 107}));
  const BytecodeProgram program =
      LowerOrThrow("VALUES(?1),(?2) UNION ALL SELECT ?3 LIMIT ?4 OFFSET ?5", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(first)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(second)));
    RequireStatus(vm.Bind(ParameterId{2}, SqlValue::Integer(third)));
    RequireStatus(vm.Bind(ParameterId{3}, SqlValue::Integer(2)));
    RequireStatus(vm.Bind(ParameterId{4}, SqlValue::Integer(1)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(second, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(third, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  run(1, 2, 3);
  RequireStatus(vm.Reset());
  run(4, 5, 6);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ExecutesOrderedUnionAllWithStablePerArmTopN) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 137}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  const BytecodeProgram stable =
      LowerOrThrow("SELECT 1,'left' UNION ALL SELECT 1,'right' ORDER BY 1", catalog);
  const auto stable_rows = ExecuteRows(stable, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, stable_rows.size());
  EXPECT_EQ("left", TextBytes(stable_rows[0][1]));
  EXPECT_EQ("right", TextBytes(stable_rows[1][1]));
  EXPECT_GT(std::ranges::count(InstructionKinds(stable), InstructionKind::CompareRecords), 0);

  const BytecodeProgram native_identity =
      LowerOrThrow("SELECT 7.0 AS a,2 AS b UNION ALL SELECT 3,7.00 ORDER BY 7.00", catalog);
  const auto native_identity_rows =
      ExecuteRows(native_identity, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, native_identity_rows.size());
  EXPECT_EQ(7.0, native_identity_rows[0][0].real_value());
  EXPECT_EQ(2, native_identity_rows[0][1].integer_value());
  EXPECT_EQ(3, native_identity_rows[1][0].integer_value());
  EXPECT_EQ(7.0, native_identity_rows[1][1].real_value());

  const BytecodeProgram grouped_stable = LowerOrThrow(
      "SELECT 1,'left' UNION ALL SELECT 1,'middle' UNION ALL SELECT 1,'right' "
      "ORDER BY 1",
      catalog);
  const auto grouped_stable_rows =
      ExecuteRows(grouped_stable, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, grouped_stable_rows.size());
  EXPECT_EQ("left", TextBytes(grouped_stable_rows[0][1]));
  EXPECT_EQ("middle", TextBytes(grouped_stable_rows[1][1]));
  EXPECT_EQ("right", TextBytes(grouped_stable_rows[2][1]));

  callback_count = 0;
  const BytecodeProgram bounded = LowerOrThrow(
      "SELECT id,volatile_counter() FROM items "
      "UNION ALL SELECT id,volatile_counter() FROM items "
      "ORDER BY 1 LIMIT 1",
      catalog, custom.Binder());
  const auto bounded_rows =
      ExecuteRows(bounded, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, bounded_rows.size());
  EXPECT_EQ(1, bounded_rows[0][0].integer_value());
  EXPECT_EQ(1, bounded_rows[0][1].integer_value());
  EXPECT_EQ(2U, callback_count);

  const BytecodeProgram bounded_distinct = LowerOrThrow(
      "SELECT DISTINCT id FROM items "
      "UNION ALL SELECT id FROM items "
      "ORDER BY 1 LIMIT 1",
      catalog);
  EXPECT_EQ(0, std::ranges::count(InstructionKinds(bounded_distinct), InstructionKind::OpenTopN));
  EXPECT_TRUE(bounded_distinct.sorters().empty());
  const auto bounded_distinct_rows =
      ExecuteRows(bounded_distinct, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, bounded_distinct_rows.size());
  EXPECT_EQ(1, bounded_distinct_rows[0][0].integer_value());

  const BytecodeProgram bounded_values =
      LowerOrThrow("VALUES(3),(1),(2) UNION ALL SELECT 4 ORDER BY 1 LIMIT 1", catalog);
  EXPECT_EQ(1, std::ranges::count(InstructionKinds(bounded_values), InstructionKind::OpenTopN));
  const auto bounded_value_rows =
      ExecuteRows(bounded_values, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, bounded_value_rows.size());
  EXPECT_EQ(1, bounded_value_rows[0][0].integer_value());

  const BytecodeProgram global_limit = LowerOrThrow(
      "SELECT 3 UNION ALL SELECT 1 UNION ALL SELECT 2 "
      "ORDER BY 1 LIMIT 2 OFFSET 1",
      catalog);
  const auto global_rows = ExecuteRows(global_limit, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, global_rows.size());
  EXPECT_EQ(2, global_rows[0][0].integer_value());
  EXPECT_EQ(3, global_rows[1][0].integer_value());

  callback_count = 0;
  const BytecodeProgram unlimited = LowerOrThrow(
      "SELECT id,volatile_counter() FROM items "
      "UNION ALL SELECT id,volatile_counter() FROM items "
      "ORDER BY 1 LIMIT -1",
      catalog, custom.Binder());
  const auto unlimited_rows =
      ExecuteRows(unlimited, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(6U, unlimited_rows.size());
  EXPECT_EQ(1, unlimited_rows[0][1].integer_value());
  EXPECT_EQ(2, unlimited_rows[1][1].integer_value());
  EXPECT_EQ(6U, callback_count);

  callback_count = 0;
  const BytecodeProgram overflow = LowerOrThrow(
      "SELECT id,volatile_counter() FROM items "
      "UNION ALL SELECT id,volatile_counter() FROM items "
      "ORDER BY 1 LIMIT ?1 OFFSET ?2",
      catalog, custom.Binder());
  Vm overflow_vm = TakeValue(Vm::Create(overflow, custom.Vm()));
  RequireStatus(overflow_vm.Bind(ParameterId{0},
                                 SqlValue::Integer(std::numeric_limits<std::int64_t>::max())));
  RequireStatus(overflow_vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(overflow_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  std::size_t overflow_rows = 0;
  while (TakeValue(overflow_vm.Step()) == VmStep::Row) {
    ++overflow_rows;
  }
  EXPECT_EQ(5U, overflow_rows);
  EXPECT_EQ(6U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT failing() UNION ALL SELECT failing() ORDER BY 1 LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  const TemporaryStorageFactory file =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));
  const BytecodeProgram file_program = LowerOrThrow(
      "SELECT 8 UNION ALL SELECT 3 UNION ALL SELECT 6 UNION ALL SELECT 1 "
      "UNION ALL SELECT 7 UNION ALL SELECT 2 UNION ALL SELECT 5 UNION ALL SELECT 4 "
      "ORDER BY 1",
      catalog);
  const auto file_rows = ExecuteRows(file_program, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &file);
  ASSERT_EQ(8U, file_rows.size());
  for (std::size_t index = 0; index < file_rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), file_rows[index][0].integer_value());
  }
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ExecutesOrderedSetMergesAndSetThenOrder) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 139}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;
  const auto execute = [&](std::string_view sql) {
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    return ExecuteRows(program, *pager_database, catalog->version().generation,
                       VmEnvironment::Core(), &memory);
  };

  const auto union_rows = execute("SELECT 1.0 UNION SELECT 1 ORDER BY 1");
  ASSERT_EQ(1U, union_rows.size());
  EXPECT_EQ(SqlValueType::Integer, union_rows[0][0].type());
  EXPECT_EQ(1, union_rows[0][0].integer_value());

  const auto grouped_union = execute("SELECT 1.0 UNION SELECT 1 UNION SELECT 1.0 ORDER BY 1");
  ASSERT_EQ(1U, grouped_union.size());
  EXPECT_EQ(SqlValueType::Real, grouped_union[0][0].type());
  EXPECT_EQ(1.0, grouped_union[0][0].real_value());

  callback_count = 0;
  const BytecodeProgram grouped_union_arm = LowerOrThrow(
      "SELECT 'x' COLLATE NOCASE "
      "UNION SELECT 'y' "
      "UNION SELECT reverse_text_representative() FROM items "
      "ORDER BY 1",
      catalog, custom.Binder());
  const auto grouped_union_arm_rows = ExecuteRows(
      grouped_union_arm, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(4U, grouped_union_arm_rows.size());
  EXPECT_EQ("a", TextBytes(grouped_union_arm_rows[0][0]));
  EXPECT_EQ("B", TextBytes(grouped_union_arm_rows[1][0]));
  EXPECT_EQ("x", TextBytes(grouped_union_arm_rows[2][0]));
  EXPECT_EQ("y", TextBytes(grouped_union_arm_rows[3][0]));
  EXPECT_EQ(3U, callback_count);

  const auto intersect_rows = execute("SELECT 1 INTERSECT SELECT 1.0 ORDER BY 1");
  ASSERT_EQ(1U, intersect_rows.size());
  EXPECT_EQ(SqlValueType::Integer, intersect_rows[0][0].type());
  EXPECT_EQ(1, intersect_rows[0][0].integer_value());

  const auto except_rows = execute("SELECT 2 UNION SELECT 1 EXCEPT SELECT 2 ORDER BY 1");
  ASSERT_EQ(1U, except_rows.size());
  EXPECT_EQ(1, except_rows[0][0].integer_value());

  const auto set_then_order = execute(
      "SELECT 'A' COLLATE NOCASE "
      "UNION SELECT 'B' "
      "UNION SELECT 'a' "
      "ORDER BY 1 COLLATE BINARY");
  ASSERT_EQ(2U, set_then_order.size());
  EXPECT_EQ("B", TextBytes(set_then_order[0][0]));
  EXPECT_EQ("a", TextBytes(set_then_order[1][0]));

  const auto set_then_order_limit = execute(
      "SELECT 'A' COLLATE NOCASE "
      "UNION SELECT 'a' "
      "UNION ALL SELECT 'B' "
      "ORDER BY 1 COLLATE BINARY LIMIT 2");
  ASSERT_EQ(2U, set_then_order_limit.size());
  EXPECT_EQ("B", TextBytes(set_then_order_limit[0][0]));
  EXPECT_EQ("a", TextBytes(set_then_order_limit[1][0]));

  callback_count = 0;
  const BytecodeProgram distinct_union = LowerOrThrow(
      "SELECT 'x' COLLATE NOCASE "
      "UNION SELECT DISTINCT reverse_text_representative() FROM items "
      "ORDER BY 1",
      catalog, custom.Binder());
  const auto distinct_union_rows = ExecuteRows(distinct_union, *pager_database,
                                               catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(3U, distinct_union_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_union_rows[0][0]));
  EXPECT_EQ("B", TextBytes(distinct_union_rows[1][0]));
  EXPECT_EQ("x", TextBytes(distinct_union_rows[2][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram empty_left = LowerOrThrow(
      "SELECT 1 WHERE 0 INTERSECT SELECT failing() ORDER BY 1", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(empty_left, *pager_database, catalog->version().generation, custom.Vm(), &memory)
          .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram empty_except =
      LowerOrThrow("SELECT 1 WHERE 0 EXCEPT SELECT failing() ORDER BY 1", catalog, custom.Binder());
  EXPECT_TRUE(ExecuteRows(empty_except, *pager_database, catalog->version().generation, custom.Vm(),
                          &memory)
                  .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram materialized =
      LowerOrThrow("SELECT 1 UNION SELECT failing() ORDER BY 1 LIMIT 1", catalog, custom.Binder());
  Vm materialized_vm = TakeValue(Vm::Create(materialized, custom.Vm()));
  RequireStatus(materialized_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto materialized_failure = materialized_vm.Step();
  ASSERT_FALSE(materialized_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, materialized_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  const auto limit_one = execute("SELECT 3 UNION SELECT 1 ORDER BY 1 LIMIT +1");
  ASSERT_EQ(1U, limit_one.size());
  EXPECT_EQ(1, limit_one[0][0].integer_value());

  callback_count = 0;
  const BytecodeProgram bounded_union = LowerOrThrow(
      "SELECT volatile_counter()%2 FROM items "
      "UNION SELECT volatile_counter()%2 FROM items "
      "ORDER BY 1 LIMIT 1",
      catalog, custom.Binder());
  const auto bounded_union_rows = ExecuteRows(bounded_union, *pager_database,
                                              catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, bounded_union_rows.size());
  EXPECT_EQ(0, bounded_union_rows[0][0].integer_value());
  EXPECT_EQ(6U, callback_count);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsOrderedCompoundParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 149}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram program =
      LowerOrThrow("VALUES(?1),(?2) UNION ALL SELECT ?3 ORDER BY 1 LIMIT ?4 OFFSET ?5", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(first)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(second)));
    RequireStatus(vm.Bind(ParameterId{2}, SqlValue::Integer(third)));
    RequireStatus(vm.Bind(ParameterId{3}, SqlValue::Integer(2)));
    RequireStatus(vm.Bind(ParameterId{4}, SqlValue::Integer(1)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, memory}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(second, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(third, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  run(1, 2, 3);
  RequireStatus(vm.Reset());
  run(4, 5, 6);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ExecutesUnorderedSetOperatorsAndRepresentatives) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  const auto execute = [&](std::string_view sql) {
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    return ExecuteRows(program, *pager_database, catalog->version().generation,
                       VmEnvironment::Core(), &memory);
  };

  const auto union_rows = execute("SELECT 1 UNION SELECT 1.0");
  ASSERT_EQ(1U, union_rows.size());
  EXPECT_EQ(SqlValueType::Real, union_rows[0][0].type());
  EXPECT_EQ(1.0, union_rows[0][0].real_value());

  const auto intersect_rows = execute("SELECT 1 INTERSECT SELECT 1.0");
  ASSERT_EQ(1U, intersect_rows.size());
  EXPECT_EQ(SqlValueType::Integer, intersect_rows[0][0].type());
  EXPECT_EQ(1, intersect_rows[0][0].integer_value());

  EXPECT_TRUE(execute("SELECT 1 EXCEPT SELECT 1.0").empty());
  const auto null_rows = execute("SELECT NULL UNION SELECT NULL");
  ASSERT_EQ(1U, null_rows.size());
  EXPECT_EQ(SqlValueType::Null, null_rows[0][0].type());

  const auto nocase = execute("SELECT 'a' UNION SELECT 'A' COLLATE NOCASE");
  ASSERT_EQ(1U, nocase.size());
  EXPECT_EQ("A", TextBytes(nocase[0][0]));

  const auto binary = execute("SELECT 'a' COLLATE BINARY UNION SELECT 'A' COLLATE NOCASE");
  ASSERT_EQ(2U, binary.size());
  EXPECT_EQ("A", TextBytes(binary[0][0]));
  EXPECT_EQ("a", TextBytes(binary[1][0]));

  const auto mixed = execute("SELECT 1 UNION SELECT 2 EXCEPT SELECT 1");
  ASSERT_EQ(1U, mixed.size());
  EXPECT_EQ(2, mixed[0][0].integer_value());

  const auto sorted = execute("SELECT 3 UNION SELECT 1 UNION SELECT 2");
  ASSERT_EQ(3U, sorted.size());
  EXPECT_EQ(1, sorted[0][0].integer_value());
  EXPECT_EQ(2, sorted[1][0].integer_value());
  EXPECT_EQ(3, sorted[2][0].integer_value());

  const auto distinct_arm = execute("SELECT DISTINCT 1 FROM items UNION SELECT 2");
  ASSERT_EQ(2U, distinct_arm.size());
  EXPECT_EQ(1, distinct_arm[0][0].integer_value());
  EXPECT_EQ(2, distinct_arm[1][0].integer_value());

  callback_count = 0;
  const BytecodeProgram distinct_union = LowerOrThrow(
      "SELECT 'x' COLLATE NOCASE "
      "UNION SELECT DISTINCT reverse_text_representative() FROM items",
      catalog, custom.Binder());
  const auto distinct_union_rows = ExecuteRows(distinct_union, *pager_database,
                                               catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(3U, distinct_union_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_union_rows[0][0]));
  EXPECT_EQ("B", TextBytes(distinct_union_rows[1][0]));
  EXPECT_EQ("x", TextBytes(distinct_union_rows[2][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram distinct_intersect = LowerOrThrow(
      "SELECT DISTINCT reverse_text_representative() FROM items "
      "INTERSECT SELECT 'a' COLLATE NOCASE",
      catalog, custom.Binder());
  const auto distinct_intersect_rows = ExecuteRows(
      distinct_intersect, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, distinct_intersect_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_intersect_rows[0][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram distinct_except = LowerOrThrow(
      "SELECT DISTINCT reverse_text_representative() FROM items "
      "EXCEPT SELECT 'B' COLLATE NOCASE",
      catalog, custom.Binder());
  const auto distinct_except_rows = ExecuteRows(
      distinct_except, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, distinct_except_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_except_rows[0][0]));
  EXPECT_EQ(3U, callback_count);

  const auto mixed_union_all = execute("SELECT 1 UNION SELECT 2 UNION ALL SELECT 2");
  ASSERT_EQ(3U, mixed_union_all.size());
  EXPECT_EQ(1, mixed_union_all[0][0].integer_value());
  EXPECT_EQ(2, mixed_union_all[1][0].integer_value());
  EXPECT_EQ(2, mixed_union_all[2][0].integer_value());

  const auto global_limit = execute("SELECT 1 UNION SELECT 2 UNION ALL SELECT 3 LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, global_limit.size());
  EXPECT_EQ(2, global_limit[0][0].integer_value());
  EXPECT_EQ(3, global_limit[1][0].integer_value());

  const auto collapsed_union_all = execute("SELECT 1.0 UNION ALL SELECT 1 UNION SELECT 2");
  ASSERT_EQ(2U, collapsed_union_all.size());
  EXPECT_EQ(SqlValueType::Real, collapsed_union_all[0][0].type());
  EXPECT_EQ(1.0, collapsed_union_all[0][0].real_value());
  EXPECT_EQ(2, collapsed_union_all[1][0].integer_value());

  const auto table_rows = execute("SELECT name FROM items UNION SELECT name FROM items WHERE id=2");
  ASSERT_EQ(3U, table_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(table_rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(table_rows[2][0]));

  const auto without_rowid_rows = execute("SELECT a FROM wr INTERSECT SELECT a FROM wr");
  ASSERT_EQ(2U, without_rowid_rows.size());
  EXPECT_EQ("left", TextBytes(without_rowid_rows[0][0]));
  EXPECT_EQ("right", TextBytes(without_rowid_rows[1][0]));

  const TemporaryStorageFactory file =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                }));
  const BytecodeProgram file_program =
      LowerOrThrow("SELECT 3 UNION SELECT 1 UNION SELECT 2", catalog);
  const auto file_rows = ExecuteRows(file_program, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &file);
  ASSERT_EQ(3U, file_rows.size());
  EXPECT_EQ(1, file_rows[0][0].integer_value());
  EXPECT_EQ(2, file_rows[1][0].integer_value());
  EXPECT_EQ(3, file_rows[2][0].integer_value());

  const BytecodeProgram file_intersect =
      LowerOrThrow("SELECT 1 UNION SELECT 2 INTERSECT SELECT 2 INTERSECT SELECT 2", catalog);
  const auto file_intersect_rows = ExecuteRows(
      file_intersect, *pager_database, catalog->version().generation, VmEnvironment::Core(), &file);
  ASSERT_EQ(1U, file_intersect_rows.size());
  EXPECT_EQ(2, file_intersect_rows[0][0].integer_value());

  const BytecodeProgram missing_program = LowerOrThrow("SELECT 1 UNION SELECT 2", catalog);
  Vm streaming = TakeValue(Vm::Create(missing_program, VmEnvironment::Core()));
  RequireStatus(streaming.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(streaming.Step()));
  EXPECT_EQ(1, streaming.row()[0].integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(streaming.Step()));
  EXPECT_EQ(2, streaming.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(streaming.Step()));
  const BytecodeProgram required_sort =
      LowerOrThrow("SELECT id+0 FROM items UNION SELECT 2", catalog);
  Vm missing = TakeValue(Vm::Create(required_sort, VmEnvironment::Core()));
  RequireStatus(missing.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto missing_storage = missing.Step();
  ASSERT_FALSE(missing_storage.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_storage.error().code());
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, SuppressesEmptySetRightArmsAndKeepsNativeUnionErrors) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 113}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  for (const std::string_view sql : {
           "SELECT 1 WHERE 0 EXCEPT SELECT failing()",
           "SELECT 1 WHERE 0 INTERSECT SELECT failing()",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const BytecodeProgram program = LowerOrThrow(sql, catalog, custom.Binder());
    EXPECT_TRUE(
        ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm(), &memory)
            .empty());
    EXPECT_EQ(0U, callback_count);
  }

  const BytecodeProgram empty_intersect =
      LowerOrThrow("SELECT 1 WHERE 0 INTERSECT SELECT failing()", catalog, custom.Binder());
  const std::vector<InstructionKind> empty_intersect_kinds = InstructionKinds(empty_intersect);
  EXPECT_EQ(2U, empty_intersect.coroutines().size());
  EXPECT_EQ(0, std::ranges::count(empty_intersect_kinds, InstructionKind::OpenRelation));
  EXPECT_EQ(4, std::ranges::count(empty_intersect_kinds, InstructionKind::ResumeCoroutine));
  EXPECT_EQ(2, std::ranges::count(empty_intersect_kinds, InstructionKind::YieldCoroutine));

  const BytecodeProgram distinct_right = LowerOrThrow(
      "SELECT 1 INTERSECT "
      "SELECT DISTINCT reverse_text_representative() FROM items",
      catalog, custom.Binder());
  const std::vector<InstructionKind> distinct_right_kinds = InstructionKinds(distinct_right);
  std::vector<std::size_t> relation_opens;
  for (std::size_t index = 0; index < distinct_right_kinds.size(); ++index) {
    if (distinct_right_kinds[index] == InstructionKind::OpenRelation) {
      relation_opens.push_back(index);
    }
  }
  const auto first_relation_close =
      std::ranges::find(distinct_right_kinds, InstructionKind::CloseRelation);
  ASSERT_EQ(1U, relation_opens.size());
  ASSERT_NE(distinct_right_kinds.end(), first_relation_close);
  EXPECT_GT(
      static_cast<std::size_t>(std::distance(distinct_right_kinds.begin(), first_relation_close)),
      relation_opens[0]);
  EXPECT_TRUE(distinct_right.coroutine_owner(RelationId{0}).has_value());

  callback_count = 0;
  const BytecodeProgram ordinary =
      LowerOrThrow("SELECT 1 UNION SELECT failing()", catalog, custom.Binder());
  Vm ordinary_vm = TakeValue(Vm::Create(ordinary, custom.Vm()));
  RequireStatus(ordinary_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto failed = ordinary_vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero =
      LowerOrThrow("SELECT failing() UNION SELECT failing() LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, PreservesExactUnionLimitOneShortCircuitClassifier) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 127}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  for (const std::string_view limit : {"1", "+1", "(1)", "-(-1)"}) {
    SCOPED_TRACE(limit);
    callback_count = 0;
    const std::string sql =
        "SELECT volatile_counter() FROM items UNION SELECT failing() LIMIT " + std::string{limit};
    const BytecodeProgram program = LowerOrThrow(sql, catalog, custom.Binder());
    const auto rows =
        ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1U, callback_count);
  }

  const BytecodeProgram representative = LowerOrThrow("SELECT 1.0 UNION SELECT 1 LIMIT 1", catalog);
  const auto representative_rows =
      ExecuteRows(representative, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, representative_rows.size());
  EXPECT_EQ(SqlValueType::Real, representative_rows[0][0].type());
  EXPECT_EQ(1.0, representative_rows[0][0].real_value());

  for (const std::string_view limit : {"1+0", "1.0", "TRUE", "+TRUE", "-(-TRUE)"}) {
    SCOPED_TRACE(limit);
    callback_count = 0;
    const std::string sql =
        "SELECT volatile_counter() FROM items UNION SELECT failing() LIMIT " + std::string{limit};
    const BytecodeProgram program = LowerOrThrow(sql, catalog, custom.Binder());
    Vm vm = TakeValue(Vm::Create(program, custom.Vm()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, memory}));
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_GT(callback_count, 1U);
  }

  callback_count = 0;
  const BytecodeProgram parameter =
      LowerOrThrow("SELECT volatile_counter() FROM items UNION SELECT failing() LIMIT ?1", catalog,
                   custom.Binder());
  Vm parameter_vm = TakeValue(Vm::Create(parameter, custom.Vm()));
  RequireStatus(parameter_vm.Bind(ParameterId{0}, SqlValue::Integer(1)));
  RequireStatus(parameter_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto parameter_failure = parameter_vm.Step();
  ASSERT_FALSE(parameter_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, parameter_failure.error().code());
  EXPECT_GT(callback_count, 1U);

  callback_count = 0;
  const BytecodeProgram empty_left = LowerOrThrow(
      "SELECT 1 WHERE 0 UNION SELECT volatile_counter() LIMIT 1", catalog, custom.Binder());
  const auto empty_left_rows =
      ExecuteRows(empty_left, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, empty_left_rows.size());
  EXPECT_EQ(1, empty_left_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram resumed = LowerOrThrow(
      "SELECT 2 EXCEPT SELECT 1 UNION SELECT failing() LIMIT 1", catalog, custom.Binder());
  const auto resumed_rows =
      ExecuteRows(resumed, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, resumed_rows.size());
  EXPECT_EQ(2, resumed_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsUnorderedSetParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 131}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram program =
      LowerOrThrow("VALUES(?1),(?2) UNION SELECT ?3 LIMIT 2 OFFSET 1", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(first)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(second)));
    RequireStatus(vm.Bind(ParameterId{2}, SqlValue::Integer(third)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, memory}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(second, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(third, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  run(1, 2, 3);
  RequireStatus(vm.Reset());
  run(4, 5, 6);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, LowersSimpleDistinctIntoMembershipAndOptionalOrderingBytecode) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram simple = LowerOrThrow("SELECT DISTINCT name FROM items", catalog);
  ASSERT_EQ(1U, simple.relations().size());
  EXPECT_TRUE(simple.sorters().empty());
  const OrderingRecordDescriptor& membership = simple.relations().front();
  EXPECT_EQ(1U, membership.field_count);
  EXPECT_EQ(1U, membership.key_field_count);
  ASSERT_EQ(1U, membership.key_columns.size());
  EXPECT_EQ("BINARY", simple.symbol(membership.key_columns[0].collation));
  const std::vector<InstructionKind> simple_kinds = InstructionKinds(simple);
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(simple_kinds, InstructionKind::OpenRelation)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(simple_kinds, InstructionKind::InsertRelation)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(simple_kinds, InstructionKind::CloseRelation)));

  const CustomEnvironment custom;
  const BytecodeProgram ordered = LowerOrThrow(
      "SELECT DISTINCT 1 FROM items ORDER BY volatile_counter()", catalog, custom.Binder());
  ASSERT_EQ(1U, ordered.relations().size());
  ASSERT_EQ(1U, ordered.sorters().size());
  EXPECT_TRUE(ordered.top_ns().empty());
  const auto relation_insert =
      std::ranges::find_if(ordered.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<InsertRelationInstruction>(instruction);
      });
  const auto hidden_call =
      std::ranges::find_if(ordered.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<CallScalarInstruction>(instruction);
      });
  const auto sorter_insert =
      std::ranges::find_if(ordered.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<InsertSorterInstruction>(instruction);
      });
  ASSERT_NE(ordered.instructions().end(), relation_insert);
  ASSERT_NE(ordered.instructions().end(), hidden_call);
  ASSERT_NE(ordered.instructions().end(), sorter_insert);
  EXPECT_LT(relation_insert, hidden_call);
  EXPECT_LT(hidden_call, sorter_insert);
}

TEST(ReadLowering, ExecutesSimpleDistinctRepresentativesLimitsOrderingAndCleanup) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 97}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram representative =
      LowerOrThrow("SELECT DISTINCT numeric_representative() FROM items", catalog, custom.Binder());
  const auto representative_rows = ExecuteRows(representative, *pager_database,
                                               catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, representative_rows.size());
  EXPECT_EQ(SqlValueType::Integer, representative_rows[0][0].type());
  EXPECT_EQ(1, representative_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  const BytecodeProgram nulls = LowerOrThrow("SELECT DISTINCT NULL FROM items", catalog);
  const auto null_rows = ExecuteRows(nulls, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, null_rows.size());
  EXPECT_EQ(SqlValueType::Null, null_rows[0][0].type());

  const BytecodeProgram offset_after_membership =
      LowerOrThrow("SELECT DISTINCT 1 FROM items LIMIT 1 OFFSET 1", catalog);
  EXPECT_TRUE(ExecuteRows(offset_after_membership, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &memory)
                  .empty());

  const BytecodeProgram source_free = LowerOrThrow("SELECT DISTINCT 7", catalog);
  const auto source_free_rows = ExecuteRows(
      source_free, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, source_free_rows.size());
  EXPECT_EQ(7, source_free_rows[0][0].integer_value());

  callback_count = 0;
  const BytecodeProgram collated =
      LowerOrThrow("SELECT DISTINCT text_representative() COLLATE NOCASE FROM items ORDER BY 1",
                   catalog, custom.Binder());
  const auto collated_rows =
      ExecuteRows(collated, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(2U, collated_rows.size());
  EXPECT_EQ("A", TextBytes(collated_rows[0][0]));
  EXPECT_EQ("B", TextBytes(collated_rows[1][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT DISTINCT failing() FROM items LIMIT 0 OFFSET failing()", catalog, custom.Binder());
  Vm zero_without_storage = TakeValue(Vm::Create(zero, custom.Vm()));
  RequireStatus(zero_without_storage.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Done, TakeValue(zero_without_storage.Step()));
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram limited = LowerOrThrow(
      "SELECT DISTINCT volatile_counter() FROM items LIMIT 1", catalog, custom.Binder());
  const auto limited_rows =
      ExecuteRows(limited, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, limited_rows.size());
  EXPECT_EQ(1, limited_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram hidden = LowerOrThrow(
      "SELECT DISTINCT 1 FROM items ORDER BY volatile_counter()", catalog, custom.Binder());
  const auto hidden_rows =
      ExecuteRows(hidden, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, hidden_rows.size());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram ordered_limit =
      LowerOrThrow("SELECT DISTINCT volatile_counter()%2 FROM items ORDER BY 1 LIMIT 1", catalog,
                   custom.Binder());
  const auto ordered_limit_rows = ExecuteRows(ordered_limit, *pager_database,
                                              catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, ordered_limit_rows.size());
  EXPECT_EQ(0, ordered_limit_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram later_error =
      LowerOrThrow("SELECT DISTINCT fail_after_one(name) FROM items", catalog, custom.Binder());
  Vm later_error_vm = TakeValue(Vm::Create(later_error, custom.Vm()));
  RequireStatus(later_error_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  EXPECT_EQ(VmStep::Row, TakeValue(later_error_vm.Step()));
  EXPECT_EQ(1, later_error_vm.row()[0].integer_value());
  const auto failed_after_row = later_error_vm.Step();
  ASSERT_FALSE(failed_after_row.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed_after_row.error().code());
  EXPECT_EQ(2U, callback_count);

  const TemporaryStorageFactory file =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));
  const BytecodeProgram file_program =
      LowerOrThrow("SELECT DISTINCT name FROM items ORDER BY name", catalog);
  EXPECT_EQ(3U, ExecuteRows(file_program, *pager_database, catalog->version().generation,
                            VmEnvironment::Core(), &file)
                    .size());

  Vm missing = TakeValue(Vm::Create(representative, custom.Vm()));
  RequireStatus(missing.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto missing_storage = missing.Step();
  ASSERT_FALSE(missing_storage.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_storage.error().code());

  const BytecodeProgram empty_guard = LowerOrThrow(
      "SELECT DISTINCT 1 FROM items WHERE id<0 AND abs(-9223372036854775808)", catalog);
  Vm empty_guard_vm = TakeValue(Vm::Create(empty_guard, VmEnvironment::Core()));
  RequireStatus(empty_guard_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto guard_failure = empty_guard_vm.Step();
  ASSERT_FALSE(guard_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, guard_failure.error().code());
  EXPECT_EQ("integer overflow", guard_failure.error().message());
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsSimpleDistinctParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 101}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram program = LowerOrThrow("SELECT DISTINCT ?1 FROM items LIMIT ?2", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));

  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(5)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(5, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(7)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(7, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, LowersAndExecutesOrderedStreamDistinctWithoutRelationOrTempStorage) {
  const CatalogSnapshotPtr indexed = NameIndexedMutationCatalog();
  const BytecodeProgram ordered_distinct = LowerOrThrow("SELECT DISTINCT name FROM items", indexed);
  EXPECT_TRUE(ordered_distinct.relations().empty());
  EXPECT_TRUE(ordered_distinct.sorters().empty());
  ASSERT_EQ(1U, ordered_distinct.record_comparisons().size());
  const std::vector<InstructionKind> kinds = InstructionKinds(ordered_distinct);
  EXPECT_EQ(0U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::InsertRelation)));
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CloseRelation)));
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CompareRecords)));

  // Rowid-ordered DISTINCT also emits kCompareRecords without opening an ephemeral relation,
  // and executes cleanly even without a TemporaryStorageFactory attached.
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));

  const BytecodeProgram rowid_distinct =
      LowerOrThrow("SELECT DISTINCT id FROM items NOT INDEXED", catalog);
  EXPECT_TRUE(rowid_distinct.relations().empty());
  ASSERT_EQ(1U, rowid_distinct.record_comparisons().size());
  const auto rows = ExecuteRows(rowid_distinct, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), nullptr);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[2][0].integer_value());

  // Reset and re-execute with LIMIT and OFFSET to verify distinct_has_previous reinitialization.
  const BytecodeProgram bounded =
      LowerOrThrow("SELECT DISTINCT id FROM items NOT INDEXED LIMIT ?1 OFFSET ?2", catalog);
  EXPECT_TRUE(bounded.relations().empty());
  Vm vm = TakeValue(Vm::Create(bounded, VmEnvironment::Core()));
  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(1)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(2)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(0)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(1, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, LowersRuntimeLimitOrderByIntoTopNAndExternalFallbackBytecode) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram program =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT ?1 OFFSET ?2", catalog);

  ASSERT_EQ(1U, program.sorters().size());
  ASSERT_EQ(1U, program.top_ns().size());
  EXPECT_EQ(program.sorters()[0].field_count, program.top_ns()[0].field_count);
  EXPECT_EQ(program.sorters()[0].key_field_count, program.top_ns()[0].key_field_count);
  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenTopN)));
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CheckTopN), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::InsertTopN), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::RewindTopN), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::RewindSorter), kinds.end());
}

TEST(ReadLowering, LowersConstantPositiveLimitOrderByWithoutDeadSorterFallback) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram simple =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT 5", catalog);
  EXPECT_TRUE(simple.sorters().empty());
  ASSERT_EQ(1U, simple.top_ns().size());
  const std::vector<InstructionKind> simple_kinds = InstructionKinds(simple);
  EXPECT_EQ(
      0U, static_cast<std::size_t>(std::ranges::count(simple_kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(simple_kinds, InstructionKind::OpenTopN)));

  const BytecodeProgram with_offset =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT 2 OFFSET 1", catalog);
  EXPECT_TRUE(with_offset.sorters().empty());
  ASSERT_EQ(1U, with_offset.top_ns().size());

  // Joined single-core ORDER BY ... LIMIT <const> (active_core_order_) also avoids dead Sorter.
  const BytecodeProgram joined = LowerOrThrow(
      "SELECT a.id, b.name FROM items a JOIN items b ON a.id = b.id ORDER BY b.name DESC LIMIT 3",
      catalog);
  EXPECT_TRUE(joined.sorters().empty());
  ASSERT_EQ(1U, joined.top_ns().size());

  // Non-positive or overflowing constant limits keep the Sorter fallback path intact.
  const BytecodeProgram negative =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT -1", catalog);
  EXPECT_EQ(1U, negative.sorters().size());
  EXPECT_EQ(1U, negative.top_ns().size());

  const BytecodeProgram overflowing = LowerOrThrow(
      "SELECT id, name FROM items ORDER BY name LIMIT 9223372036854775807 OFFSET 1", catalog);
  EXPECT_EQ(1U, overflowing.sorters().size());
  EXPECT_EQ(1U, overflowing.top_ns().size());
}

TEST(ReadLowering, SharesReadCompletionAcrossNoncoveringIndexScanExits) {
  const CatalogSnapshotPtr catalog = NameIndexedMutationCatalog();
  // Noncovering index scan with GROUP BY has multiple exits (exhausted, first_end, missing,
  // closed); sharing completion emits a single grouped drain rather than duplicating it 4x.
  const BytecodeProgram grouped = LowerOrThrow(
      "SELECT Name, SUM(Score), COUNT(*) FROM Items "
      "WHERE Name >= 'a' AND Name <= 'z' GROUP BY Name HAVING COUNT(*) > 0",
      catalog);
  const std::vector<InstructionKind> kinds = InstructionKinds(grouped);
  EXPECT_LE(static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CloseAggregate)),
            4U);
  EXPECT_LE(static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::Halt)), 1U);

  const BytecodeProgram ordered = LowerOrThrow(
      "SELECT Name, Score FROM Items WHERE Name >= 'a' AND Name <= 'z' ORDER BY Score DESC",
      catalog);
  const std::vector<InstructionKind> ord_kinds = InstructionKinds(ordered);
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(ord_kinds, InstructionKind::RewindSorter)));
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(ord_kinds, InstructionKind::CloseSorter)));
}

TEST(ReadLowering, LowersExternalOrderByIntoVerifiedSorterBytecode) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram program =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name DESC NULLS FIRST", catalog);

  ASSERT_EQ(1U, program.sorters().size());
  const OrderingRecordDescriptor& sorter = program.sorters().front();
  EXPECT_EQ(2U, sorter.field_count);
  EXPECT_EQ(1U, sorter.key_field_count);
  ASSERT_EQ(1U, sorter.key_columns.size());
  EXPECT_EQ("BINARY", program.symbol(sorter.key_columns[0].collation));
  EXPECT_EQ(BytecodeSortOrder::Descending, sorter.key_columns[0].order);
  EXPECT_EQ(BytecodeNullPlacement::First, sorter.key_columns[0].null_placement);

  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::InsertSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::RewindSorter)));
  EXPECT_EQ(2U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::ReadSorterField)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::NextSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CloseSorter)));

  const auto insert = std::ranges::find_if(program.instructions(), [](const Instruction& value) {
    return std::holds_alternative<InsertSorterInstruction>(value);
  });
  ASSERT_NE(program.instructions().end(), insert);
  const auto& insert_operation = std::get<InsertSorterInstruction>(*insert);
  std::optional<std::size_t> payload_copy;
  std::optional<std::size_t> key_copy;
  std::size_t insert_index = 0;
  for (auto current = program.instructions().begin(); current != insert;
       ++current, ++insert_index) {
    const auto* copy = std::get_if<CopyInstruction>(&*current);
    if (copy == nullptr) {
      continue;
    }
    if (copy->output.value() == insert_operation.first_value.value()) {
      key_copy = insert_index;
    } else if (copy->output.value() == insert_operation.first_value.value() + 1U) {
      payload_copy = insert_index;
    }
  }
  ASSERT_TRUE(payload_copy.has_value());
  ASSERT_TRUE(key_copy.has_value());
  EXPECT_LT(*payload_copy, *key_copy);
  const auto rewind = std::ranges::find(kinds, InstructionKind::RewindSorter) - kinds.begin();
  EXPECT_LT(insert_index, static_cast<std::size_t>(rewind));

  std::vector<std::uint32_t> output_fields;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* read = std::get_if<ReadSorterFieldInstruction>(&instruction); read != nullptr) {
      output_fields.push_back(read->field);
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{1, 0}), output_fields);
}

TEST(ReadLowering, ExecutesExternalOrderByWithPmaSpillAndEmptyInputs) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 83}));
  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));

  const BytecodeProgram ordered =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name||'' DESC", catalog);
  const auto rows = ExecuteRows(ordered, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ("gamma", TextBytes(rows[0][1]));
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ("beta", TextBytes(rows[1][1]));
  EXPECT_EQ(1, rows[2][0].integer_value());
  EXPECT_EQ("alpha", TextBytes(rows[2][1]));

  const BytecodeProgram empty =
      LowerOrThrow("SELECT name FROM items WHERE 0 ORDER BY name||''", catalog);
  EXPECT_TRUE(ExecuteRows(empty, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &temporary_storage)
                  .empty());
}

TEST(ReadLowering, ExecutesOrderByForSourceFreeGuardFilterAndLookupPlans) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 89}));
  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram source_free = LowerOrThrow(
      "SELECT volatile_counter() AS value ORDER BY value, value DESC", catalog, custom.Binder());
  ASSERT_FALSE(source_free.requires_database_snapshot());
  ASSERT_EQ(1U, source_free.sorters().size());
  EXPECT_EQ(2U, source_free.sorters()[0].field_count);
  std::vector<std::uint32_t> source_free_output_fields;
  for (const Instruction& instruction : source_free.instructions()) {
    if (const auto* read = std::get_if<ReadSorterFieldInstruction>(&instruction); read != nullptr) {
      source_free_output_fields.push_back(read->field);
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{1}), source_free_output_fields);
  const auto source_free_rows = ExecuteRows(
      source_free, *pager_database, catalog->version().generation, custom.Vm(), &temporary_storage);
  ASSERT_EQ(1U, source_free_rows.size());
  EXPECT_EQ(2, source_free_rows[0][0].integer_value());
  EXPECT_EQ(2U, callback_count);

  callback_count = 0;
  const BytecodeProgram source_free_limited = LowerOrThrow(
      "SELECT volatile_counter() AS value ORDER BY value LIMIT 1", catalog, custom.Binder());
  const auto source_free_limited_rows =
      ExecuteRows(source_free_limited, *pager_database, catalog->version().generation, custom.Vm(),
                  &temporary_storage);
  ASSERT_EQ(1U, source_free_limited_rows.size());
  EXPECT_EQ(1, source_free_limited_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram evaluation_order = LowerOrThrow(
      "SELECT volatile_counter() AS payload FROM items "
      "WHERE rowid=1 ORDER BY volatile_counter()+0",
      catalog, custom.Binder());
  const auto evaluation_rows =
      ExecuteRows(evaluation_order, *pager_database, catalog->version().generation, custom.Vm(),
                  &temporary_storage);
  ASSERT_EQ(1U, evaluation_rows.size());
  EXPECT_EQ(1, evaluation_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
  EXPECT_TRUE(evaluation_order.sorters().empty());
  EXPECT_TRUE(evaluation_order.top_ns().empty());

  const BytecodeProgram rejected_guard = LowerOrThrow(
      "SELECT name FROM items WHERE stable_guard(1)=0 ORDER BY name", catalog, custom.Binder());
  EXPECT_TRUE(ExecuteRows(rejected_guard, *pager_database, catalog->version().generation,
                          custom.Vm(), &temporary_storage)
                  .empty());
  const BytecodeProgram rejected_guard_limited =
      LowerOrThrow("SELECT name FROM items WHERE stable_guard(1)=0 ORDER BY name LIMIT 1", catalog,
                   custom.Binder());
  EXPECT_TRUE(ExecuteRows(rejected_guard_limited, *pager_database, catalog->version().generation,
                          custom.Vm(), &temporary_storage)
                  .empty());

  const BytecodeProgram rejected_filter =
      LowerOrThrow("SELECT name FROM items WHERE id<0 ORDER BY name", catalog);
  EXPECT_TRUE(ExecuteRows(rejected_filter, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &temporary_storage)
                  .empty());
  const BytecodeProgram rejected_filter_limited =
      LowerOrThrow("SELECT name FROM items WHERE id<0 ORDER BY name LIMIT 1", catalog);
  EXPECT_TRUE(ExecuteRows(rejected_filter_limited, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &temporary_storage)
                  .empty());

  const BytecodeProgram lookup =
      LowerOrThrow("SELECT id, name FROM items WHERE rowid=2 ORDER BY name DESC", catalog);
  const auto lookup_rows = ExecuteRows(lookup, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(1U, lookup_rows.size());
  EXPECT_EQ(2, lookup_rows[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(lookup_rows[0][1]));
  const BytecodeProgram limited_lookup =
      LowerOrThrow("SELECT id, name FROM items WHERE rowid=2 ORDER BY name DESC LIMIT 1", catalog);
  const auto limited_lookup_rows =
      ExecuteRows(limited_lookup, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(1U, limited_lookup_rows.size());
  EXPECT_EQ("beta", TextBytes(limited_lookup_rows[0][1]));
}

TEST(ReadLowering, ExecutesExternalOrderByAcrossCoveringAndNoncoveringIndexScans) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 101}));
  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));

  const BytecodeProgram covering = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC",
      catalog);
  ASSERT_EQ(1U, covering.cursors().size());
  const auto covering_rows = ExecuteRows(covering, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(4U, covering_rows.size());
  for (std::size_t index = 0; index < covering_rows.size(); ++index) {
    const std::int64_t expected = 13 - static_cast<std::int64_t>(index);
    EXPECT_EQ(expected, covering_rows[index][0].integer_value());
    EXPECT_EQ(expected, covering_rows[index][1].integer_value());
  }

  const BytecodeProgram noncovering = LowerOrThrow(
      "SELECT id, payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC",
      catalog);
  ASSERT_EQ(2U, noncovering.cursors().size());
  const auto noncovering_rows =
      ExecuteRows(noncovering, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(4U, noncovering_rows.size());
  for (std::size_t index = 0; index < noncovering_rows.size(); ++index) {
    EXPECT_EQ(13 - static_cast<std::int64_t>(index), noncovering_rows[index][0].integer_value());
    EXPECT_EQ(128U, BlobBytes(noncovering_rows[index][1]).size());
  }

  const BytecodeProgram limited_covering = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC LIMIT 2 OFFSET 1",
      catalog);
  ASSERT_EQ(1U, limited_covering.cursors().size());
  const auto limited_covering_rows =
      ExecuteRows(limited_covering, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(2U, limited_covering_rows.size());
  EXPECT_EQ(12, limited_covering_rows[0][0].integer_value());
  EXPECT_EQ(11, limited_covering_rows[1][0].integer_value());

  const BytecodeProgram limited_noncovering = LowerOrThrow(
      "SELECT id, payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC LIMIT 2 OFFSET 1",
      catalog);
  ASSERT_EQ(2U, limited_noncovering.cursors().size());
  const auto limited_noncovering_rows =
      ExecuteRows(limited_noncovering, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(2U, limited_noncovering_rows.size());
  EXPECT_EQ(12, limited_noncovering_rows[0][0].integer_value());
  EXPECT_EQ(11, limited_noncovering_rows[1][0].integer_value());
}

TEST(ReadLowering, PublishesInputOrderedRowsWithoutTemporaryFactory) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 103}));
  const CustomEnvironment custom;
  const auto program = LowerOrThrow(
      "SELECT volatile_counter() AS payload,name FROM items ORDER BY name LIMIT ?1 OFFSET ?2",
      catalog, custom.Binder());
  EXPECT_TRUE(program.sorters().empty());
  EXPECT_TRUE(program.top_ns().empty());
  callback_count = 0;
  const std::array<SqlValue, 2> parameters{SqlValue::Integer(1), SqlValue::Integer(1)};
  const auto rows = ExecuteRows(program, *database, catalog->version().generation, custom.Vm(),
                                nullptr, parameters);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(rows[0][1]));
  EXPECT_EQ(1U, callback_count);
}

TEST(ReadLowering, ExecutesRuntimeLimitOrderByStrategiesAndLazyPayloadEvaluation) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));
  const TemporaryStorageFactory memory_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));
  const CustomEnvironment custom;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT volatile_counter() AS payload, name FROM items "
      "ORDER BY name||'' LIMIT ?1 OFFSET ?2",
      catalog, custom.Binder());
  EXPECT_FALSE(program.sorters().empty());

  callback_count = 0;
  std::array<SqlValue, 2> bounded_parameters{
      SqlValue::Integer(1),
      SqlValue::Integer(1),
  };
  const auto bounded = ExecuteRows(program, *pager_database, catalog->version().generation,
                                   custom.Vm(), &memory_storage, bounded_parameters);
  ASSERT_EQ(1U, bounded.size());
  EXPECT_EQ(2, bounded[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(bounded[0][1]));
  EXPECT_EQ(2U, callback_count);

  callback_count = 0;
  std::array<SqlValue, 2> negative_parameters{
      SqlValue::Integer(-1),
      SqlValue::Integer(1),
  };
  const auto negative = ExecuteRows(program, *pager_database, catalog->version().generation,
                                    custom.Vm(), &memory_storage, negative_parameters);
  ASSERT_EQ(2U, negative.size());
  EXPECT_EQ(2, negative[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(negative[0][1]));
  EXPECT_EQ(3, negative[1][0].integer_value());
  EXPECT_EQ("gamma", TextBytes(negative[1][1]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  std::array<SqlValue, 2> overflow_parameters{
      SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
      SqlValue::Integer(1),
  };
  const auto overflow = ExecuteRows(program, *pager_database, catalog->version().generation,
                                    custom.Vm(), &memory_storage, overflow_parameters);
  ASSERT_EQ(2U, overflow.size());
  EXPECT_EQ("beta", TextBytes(overflow[0][1]));
  EXPECT_EQ("gamma", TextBytes(overflow[1][1]));
  EXPECT_EQ(3U, callback_count);

  const BytecodeProgram zero =
      LowerOrThrow("SELECT failing() FROM items ORDER BY name||'' LIMIT 0 OFFSET failing()",
                   catalog, custom.Binder());
  callback_count = 0;
  EXPECT_TRUE(ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm(),
                          &memory_storage)
                  .empty());
  EXPECT_EQ(0U, callback_count);
  Vm zero_without_storage = TakeValue(Vm::Create(zero, custom.Vm()));
  RequireStatus(zero_without_storage.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Done, TakeValue(zero_without_storage.Step()));
}

TEST(ReadLowering, VerifiesNativeCompoundProducerRegions) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT id FROM items WHERE id<=4 AND iif(id=4,abs(-9223372036854775808),1) "
           "UNION SELECT id FROM items WHERE id<=3 LIMIT 2",
           "SELECT 'a' UNION SELECT 'A' UNION ALL SELECT 'b' COLLATE NOCASE",
       }) {
    SCOPED_TRACE(sql);
    const auto program = LowerOrThrow(sql, catalog);
    EXPECT_GE(program.coroutines().size(), 2U);
  }
}

TEST(ReadLowering, LowersConstantRowsIntoVerifiedOwnedPrograms) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow("SELECT 1 AS answer", catalog);

  LowerPlanResult lowered = LowerPlan(plan);
  ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
  EXPECT_EQ((SchemaVersionRequirement{.schema_cookie = 31, .generation = 17}),
            lowered->schema_version());
  ASSERT_EQ(1U, lowered->result_columns().size());
  EXPECT_EQ("answer", lowered->result_columns()[0].name);
  EXPECT_EQ(TypeAffinity::None, lowered->result_columns()[0].affinity);
  ASSERT_EQ(1U, lowered->constants().size());
  EXPECT_EQ(1, lowered->constants()[0].integer_value());
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::LoadConstant,
                InstructionKind::ResultRow,
                InstructionKind::Halt,
            }),
            InstructionKinds(*lowered));
  EXPECT_EQ(lowered->instructions().size(),
            lowered->verification_metrics().reachable_instruction_count);
}

TEST(InsertLowering, EmitsVerifiedWriteProgramAndPreservesDuplicateInputOwnership) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const PhysicalMutationPlan plan = OptimizeMutationOrThrow(
      "INSERT INTO Items(Name,name,rowid,id,Score) VALUES(?1,?2,?3,?4,?5)", catalog);

  LowerPlanResult lowered = LowerPlan(plan);
  ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
  EXPECT_EQ((SchemaVersionRequirement{.schema_cookie = 0, .generation = 11}),
            lowered->schema_version());
  EXPECT_EQ(ProgramStatementKind::Insert, lowered->statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, lowered->transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, lowered->rollback_mode());
  EXPECT_TRUE(lowered->mutation_result().publishes_changes);
  EXPECT_TRUE(lowered->mutation_result().publishes_last_insert_rowid);
  EXPECT_TRUE(lowered->requires_database_snapshot());
  EXPECT_EQ(5U, lowered->parameter_count());
  EXPECT_TRUE(lowered->cursors().empty());
  EXPECT_TRUE(lowered->result_columns().empty());

  ASSERT_EQ(1U, lowered->write_cursors().size());
  const WriteCursorDescriptor& cursor = lowered->write_cursor(WriteCursorId{0});
  EXPECT_EQ(RootPageNumber{2}, cursor.root_page);
  ASSERT_EQ(3U, cursor.columns.size());
  EXPECT_EQ(std::optional<std::uint32_t>{0}, cursor.rowid_alias);
  EXPECT_TRUE(cursor.columns[0].rowid_alias);
  EXPECT_TRUE(cursor.columns[0].not_null);
  EXPECT_FALSE(cursor.columns[0].default_value.has_value());
  EXPECT_FALSE(cursor.columns[1].default_value.has_value());
  EXPECT_EQ(TypeAffinity::Real, cursor.columns[2].affinity);

  std::vector<std::uint32_t> loaded_parameters;
  for (const Instruction& instruction : lowered->instructions()) {
    if (const auto* load = std::get_if<LoadParameterInstruction>(&instruction); load != nullptr) {
      loaded_parameters.push_back(load->parameter.value());
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{0, 4, 3}), loaded_parameters);
  EXPECT_EQ((std::vector{
                InstructionKind::LoadConstant,
                InstructionKind::LoadParameter,
                InstructionKind::LoadParameter,
                InstructionKind::LoadParameter,
                InstructionKind::OpenWrite,
                InstructionKind::ResolveInsertRowId,
                InstructionKind::BuildTableRecord,
                InstructionKind::InsertTable,
                InstructionKind::CloseWrite,
                InstructionKind::Halt,
            }),
            InstructionKinds(*lowered));
}

TEST(MutationLowering, PreservesGuardErrorsBeforeFalsePredicates) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  for (const std::string_view sql :
       {"UPDATE Items SET Score=Score WHERE abs(-9223372036854775808)>0 AND 0",
        "UPDATE Items SET Score=Score WHERE abs(-9223372036854775808)>0 AND NULL",
        "DELETE FROM Items WHERE abs(-9223372036854775808)>0 AND NULL",
        "UPDATE Items SET Score=Score WHERE id=1 AND abs(-9223372036854775808)>0 AND NULL",
        "DELETE FROM Items WHERE id=1 AND abs(-9223372036854775808)>0 AND NULL"}) {
    SCOPED_TRACE(sql);
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array fields{SqlValue{}, SqlValue::Text("kept"), SqlValue::Real(1.25)};
    InsertRawMutationRow(vfs, 1, fields);
    const BytecodeProgram program = LowerMutationOrThrow(sql, catalog);
    const Result<MutationOutcome> failed = ExecuteMutationProgram(program, vfs);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_EQ("integer overflow", failed.error().message());
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows.front().first);
    ASSERT_EQ(3U, rows.front().second.size());
    EXPECT_EQ(SqlValueType::Null, rows.front().second[0].type());
    EXPECT_EQ("kept", TextBytes(rows.front().second[1]));
    ExpectReal(rows.front().second[2], 1.25);
  }
}

TEST(MutationLowering, RetainsPriorWorkAfterAnEmptyProgramSchemaGuardFailure) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    bool journaled;
  };
  const std::array cases{
      Case{"UPDATE Items SET Name='unused' WHERE 0", true},
      Case{"DELETE FROM Items WHERE 0", false},
      Case{"UPDATE Items SET Name='unused' WHERE id=99", false},
  };
  for (const Case& test : cases) {
    for (const bool named : {false, true}) {
      for (const bool retry : {false, true}) {
        ExpectMutationSchemaGuardRetainsPriorWork(test.sql, catalog, false, named, retry,
                                                  test.journaled);
      }
    }
  }
}

TEST(MutationLowering, RetainsPriorWorkAfterANoOpSchemaGuardFailure) {
  for (const bool indexed : {false, true}) {
    const CatalogSnapshotPtr catalog = indexed ? IndexedMutationCatalog() : MutationCatalog();
    const std::string_view sql =
        indexed ? "CREATE INDEX IF NOT EXISTS items_name ON Items(no_such_column)"
                : "CREATE TABLE IF NOT EXISTS Items(a UNIQUE)";
    for (const bool named : {false, true}) {
      for (const bool retry : {false, true}) {
        ExpectMutationSchemaGuardRetainsPriorWork(sql, catalog, indexed, named, retry, false);
      }
    }
  }
}

TEST(MutationLowering, PublishesSQLiteStatementJournalEffects) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    ProgramWriteEffects effects;
  };
  const std::array cases{
      Case{"INSERT INTO Items VALUES(1,'x',2)", {false, true}},
      Case{"UPDATE Items SET Name='x' WHERE id=1", {false, true}},
      Case{"UPDATE Items SET Score=2", {true, false}},
      Case{"UPDATE Items SET Score=abs(Score)", {true, true}},
      Case{"UPDATE Items SET id=id+1", {true, true}},
      Case{"UPDATE Items SET Score=2 WHERE 0", {true, false}},
      Case{"UPDATE Items SET Name='x' WHERE 0", {true, true}},
      Case{"UPDATE Items SET id=id+1 WHERE NULL", {true, true}},
      Case{"UPDATE Items SET Score=abs(Score) WHERE NULL AND id=1", {false, true}},
      Case{"DELETE FROM Items WHERE id=1", {false, false}},
      Case{"DELETE FROM Items WHERE 0", {true, false}},
      Case{"DELETE FROM Items WHERE NULL AND abs(Score)>1", {true, true}},
      Case{"DELETE FROM Items WHERE Score>1", {true, false}},
      Case{"DELETE FROM Items WHERE abs(Score)>1", {true, true}},
      Case{"CREATE TABLE Added(id INTEGER)", {true, true}},
      Case{"CREATE TABLE IF NOT EXISTS Items(id INTEGER)", {false, false}},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerMutationOrThrow(test_case.sql, catalog);
    EXPECT_EQ(test_case.effects, program.write_effects());
    EXPECT_EQ(test_case.effects.multi_write && test_case.effects.may_abort,
              program.uses_statement_journal());
  }
}

TEST(MutationLowering, PreservesPrivateReadRegionsAndStatementOwnedQueryEffects) {
  const auto catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    ProgramWriteEffects effects;
  };
  const std::array cases{
      Case{"UPDATE Items SET Score=(SELECT 2)", {true, false}},
      Case{"UPDATE Items SET Score=(SELECT abs(Score) FROM Items WHERE id=1)", {true, true}},
      Case{"UPDATE Items SET Score=iif(id=3,(SELECT abs(-9223372036854775808)),Score+1)",
           {true, true}},
      Case{"UPDATE Items SET Score=(SELECT abs(2)) WHERE id=1", {false, true}},
      Case{"UPDATE Items SET Score=(SELECT abs(2)) WHERE 0", {true, true}},
      Case{"DELETE FROM Items WHERE EXISTS(SELECT abs(-9223372036854775808))", {true, false}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto program = LowerMutationOrThrow(test.sql, catalog);
    ASSERT_FALSE(program.subroutines().empty());
    for (const auto& region : program.subroutines()) {
      EXPECT_EQ(SubroutineKind::Read, region.kind);
    }
    EXPECT_EQ(test.effects, program.write_effects());
    EXPECT_EQ(test.effects.multi_write && test.effects.may_abort, program.uses_statement_journal());
  }
}

TEST(MutationLowering, RetainsGuardedBodiesWithoutExecutingUnreachedCallbacks) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  struct Case {
    std::string_view sql;
    bool multi_write;
  };
  const std::array cases{
      Case{"UPDATE Items SET Score=deterministic_trace(7) WHERE 0", true},
      Case{"UPDATE Items SET Score=deterministic_trace(7) WHERE NULL", true},
      Case{"UPDATE Items SET id=deterministic_trace(7) WHERE NULL", true},
      Case{"UPDATE Items SET Score=(SELECT deterministic_trace(7)) WHERE 0", true},
      Case{"UPDATE Items SET Score=deterministic_trace(7) WHERE NULL AND id=1", false},
      Case{"DELETE FROM Items WHERE NULL AND deterministic_failing()", true},
      Case{"DELETE FROM Items WHERE failing() AND NULL", true},
      Case{"DELETE FROM Items WHERE NULL AND deterministic_counter(Score)>0", true},
      Case{"DELETE FROM Items WHERE NULL AND (SELECT deterministic_trace(7))", true},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array fields{SqlValue{}, SqlValue::Text("kept"), SqlValue::Real(1.25)};
    InsertRawMutationRow(vfs, 1, fields);
    callback_count = 0;
    const auto program = LowerMutationOrThrow(test.sql, catalog, custom.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_FALSE(program.cursors().empty());
    EXPECT_TRUE(std::ranges::any_of(program.instructions(), [](const Instruction& instruction) {
      return std::holds_alternative<CallScalarInstruction>(instruction) ||
             std::holds_alternative<CallColumnScalarInstruction>(instruction);
    }));
    EXPECT_EQ((ProgramWriteEffects{test.multi_write, true}), program.write_effects());
    EXPECT_EQ(test.multi_write, program.uses_statement_journal());
    const auto outcome = TakeValue(ExecuteMutationProgram(program, vfs, {}, custom.Vm()));
    EXPECT_EQ(0U, outcome.changes);
    EXPECT_FALSE(outcome.last_insert_rowid.has_value());
    EXPECT_EQ(0U, callback_count);
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows.front().first);
    ASSERT_EQ(3U, rows.front().second.size());
    EXPECT_EQ(SqlValueType::Null, rows.front().second[0].type());
    EXPECT_EQ("kept", TextBytes(rows.front().second[1]));
    ExpectReal(rows.front().second[2], 1.25);
  }
}

TEST(MutationLowering, PreservesPriorWorkWhenGuardErrorsRepeatAfterReset) {
  const auto catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    bool journaled;
  };
  const std::array cases{
      Case{"UPDATE Items SET Score=Score WHERE abs(-9223372036854775808)>0 AND NULL", true},
      Case{"DELETE FROM Items WHERE abs(-9223372036854775808)>0 AND NULL", true},
      Case{"DELETE FROM Items WHERE id=1 AND abs(-9223372036854775808)>0 AND NULL", false},
  };
  for (const Case& test : cases) {
    for (const bool named : {false, true}) {
      SCOPED_TRACE(test.sql);
      SCOPED_TRACE(named);
      test::WritePagerFixedVfs vfs{false};
      InitializeMutationDatabase(vfs);
      const std::array base{SqlValue{}, SqlValue::Text("base"), SqlValue::Real(1.25)};
      InsertRawMutationRow(vfs, 1, base);
      const auto program = LowerMutationOrThrow(test.sql, catalog);
      EXPECT_EQ(test.journaled, program.uses_statement_journal());
      const std::uint64_t journal_delta = test.journaled ? 1U : 0U;
      {
        auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
        ASSERT_NE(nullptr, database);
        BtreeDatabase& borrowed = *database;
        auto coordinator = TakeValue(TransactionCoordinator::Open(std::move(database)));
        RequireStatus(coordinator.Begin(TransactionMode::Immediate));
        const std::array prior{SqlValue{}, SqlValue::Text("prior"), SqlValue::Real(2.5)};
        InsertRawMutationRow(coordinator, 2, prior);
        if (named) {
          RequireStatus(coordinator.Savepoint(Utf8View{"kept"}));
        }
        Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
        for (std::size_t attempt = 0; attempt < 2U; ++attempt) {
          SCOPED_TRACE(attempt);
          const auto before = coordinator.work_counters();
          auto statement = TakeValue(coordinator.BeginStatement(MutationStatementOptions(program)));
          ASSERT_NE(nullptr, statement.writer());
          RequireStatus(vm.AttachExecutionContext(
              VmExecutionContext{*statement.writer(), program.schema_version().generation}));
          const auto failed = vm.Step();
          ASSERT_FALSE(failed.has_value());
          EXPECT_EQ(ErrorCode::Generic, failed.error().code());
          EXPECT_EQ("integer overflow", failed.error().message());
          EXPECT_EQ(0U, vm.change_count());
          RequireStatus(vm.DetachExecutionContext());
          RequireStatus(statement.Rollback(failed.error().code()));
          EXPECT_FALSE(statement.valid());
          EXPECT_FALSE(coordinator.statement_active());
          EXPECT_FALSE(coordinator.pending_completion().has_value());
          EXPECT_FALSE(coordinator.autocommit());
          EXPECT_EQ(named ? 1U : 0U, coordinator.savepoint_count());
          const auto after = coordinator.work_counters();
          EXPECT_EQ(before.pager_savepoint_creates + journal_delta, after.pager_savepoint_creates);
          EXPECT_EQ(before.pager_savepoint_releases + journal_delta,
                    after.pager_savepoint_releases);
          EXPECT_EQ(before.pager_savepoint_rollbacks + journal_delta,
                    after.pager_savepoint_rollbacks);
          EXPECT_EQ(before.pager_rollbacks, after.pager_rollbacks);
          {
            auto read = TakeValue(coordinator.BeginStatement());
            const auto rows = ReadMutationRows(borrowed);
            ASSERT_EQ(2U, rows.size());
            EXPECT_EQ(1, rows[0].first);
            EXPECT_EQ(2, rows[1].first);
            EXPECT_EQ("base", TextBytes(rows[0].second[1]));
            EXPECT_EQ("prior", TextBytes(rows[1].second[1]));
            RequireStatus(read.Succeed());
          }
          RequireStatus(vm.Reset());
        }
        RequireStatus(coordinator.Commit());
        EXPECT_TRUE(coordinator.autocommit());
        EXPECT_EQ(0U, coordinator.savepoint_count());
      }
      vfs.Crash();
      const auto rows = ReadMutationRows(vfs);
      ASSERT_EQ(2U, rows.size());
      EXPECT_EQ(1, rows[0].first);
      EXPECT_EQ(2, rows[1].first);
      EXPECT_EQ("base", TextBytes(rows[0].second[1]));
      EXPECT_EQ("prior", TextBytes(rows[1].second[1]));
    }
  }
}

TEST(MutationLowering, CachesReachedQueryCallbacksAndSkipsUnusedQueryValues) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto insert = LowerMutationOrThrow("INSERT INTO Items(id) VALUES(?1)", catalog);
  for (std::int64_t id = 1; id <= 3; ++id) {
    const std::array parameters{SqlValue::Integer(id)};
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, parameters)).changes);
  }
  const auto cached = LowerMutationOrThrow("UPDATE Items SET Score=(SELECT volatile_counter())",
                                           catalog, custom.Binder());
  callback_count = 0;
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(cached, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(1U, callback_count);
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(cached, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(2U, callback_count);

  const auto skipped = LowerMutationOrThrow("UPDATE Items SET Score=iif(0,(SELECT failing()),7)",
                                            catalog, custom.Binder());
  callback_count = 0;
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(skipped, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(0U, callback_count);
  const auto existence = LowerMutationOrThrow(
      "DELETE FROM Items WHERE EXISTS(SELECT failing() FROM Items)", catalog, custom.Binder());
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(existence, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(0U, callback_count);
}

TEST(MutationLowering, IncludesPrivateQueryLayoutsInTheExactRegisterLimit) {
  const auto plan = OptimizeMutationOrThrow(
      "UPDATE Items SET Score=(SELECT sum(Score) FROM Items) WHERE EXISTS(SELECT 1)",
      MutationCatalog());
  const auto baseline = LowerPlan(plan);
  ASSERT_TRUE(baseline.has_value());
  ASSERT_GT(baseline->register_count(), 0U);
  ProgramLimits limit;
  limit.maximum_registers = baseline->register_count();
  EXPECT_TRUE(LowerPlan(plan, limit).has_value());
  --limit.maximum_registers;
  const auto rejected = LowerPlan(plan, limit);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
  const auto* program_error = rejected.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, program_error->code);
}

TEST(MutationLowering, EmitsEffectiveQueryValuesInSchemaOrderWithoutOverwrittenCalls) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto insert = LowerMutationOrThrow("INSERT INTO Items(id) VALUES(1)", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs)).changes);
  const auto ordered = LowerMutationOrThrow(
      "UPDATE Items SET Score=(SELECT trace_key(2)),Name=(SELECT trace_argument('x')) WHERE id=1",
      catalog, custom.Binder());
  callback_trace.clear();
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(ordered, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ((std::vector<std::string>{"argument", "key"}), callback_trace);
  const auto overwritten = LowerMutationOrThrow(
      "UPDATE Items SET Score=(SELECT abs(-9223372036854775808)),Score=7", catalog);
  EXPECT_TRUE(overwritten.subroutines().empty());
  EXPECT_FALSE(overwritten.write_effects().may_abort);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(overwritten, vfs)).changes);
}

TEST(AnalyzeLowering, DistinguishesDatabaseAndScopedCleanupEffects) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog(false, true);
  for (const std::string_view sql : {"ANALYZE", "ANALYZE Items", "ANALYZE items_name"}) {
    SCOPED_TRACE(sql);
    const BytecodeProgram program = LowerMutationOrThrow(sql, catalog);
    EXPECT_TRUE(program.write_effects().may_abort);
    EXPECT_EQ(sql != "ANALYZE", program.write_effects().multi_write);
    EXPECT_EQ(sql != "ANALYZE", program.uses_statement_journal());
  }
  const BytecodeProgram creating = LowerMutationOrThrow("ANALYZE", IndexedMutationCatalog());
  EXPECT_TRUE(creating.uses_statement_journal());
}

TEST(InsertLowering, WritesGeneratedDefaultSpellingInsteadOfTheOldRecordExtractionValue) {
  auto catalog = MutationCatalog("5.00", std::make_shared<const SqlValue>(SqlValue::Text("5.00")));
  const BytecodeProgram program = LowerMutationOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);
  catalog.reset();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto outcome = TakeValue(ExecuteMutationProgram(program, vfs));
  EXPECT_EQ(1U, outcome.changes);
  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].second.size());
  EXPECT_EQ("5.0", TextBytes(rows[0].second[1]));
}

TEST(InsertLowering, EmitsOnlyEffectiveValuesInNativeFieldOrder) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  callback_count = 0;
  callback_trace.clear();
  const BytecodeProgram program = LowerMutationOrThrow(
      "INSERT INTO Items(Score,id,Name,name,Score) "
      "VALUES(trace_key(7),trace_filter(31),trace_argument('kept'),"
      "failing(),0x10000000000000000)",
      catalog, custom.Binder());
  EXPECT_EQ(0U, callback_count);
  EXPECT_TRUE(callback_trace.empty());
  const auto outcome = ExecuteMutationProgram(program, vfs, {}, custom.Vm());
  ASSERT_TRUE(outcome.has_value()) << outcome.error().ToString();
  EXPECT_EQ((std::vector<std::string>{"argument", "key", "filter"}), callback_trace);
  EXPECT_EQ(0U, callback_count);
  EXPECT_EQ(1U, outcome->changes);
  EXPECT_EQ(std::optional<std::int64_t>{31}, outcome->last_insert_rowid);
  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(31, rows[0].first);
  ASSERT_EQ(3U, rows[0].second.size());
  EXPECT_EQ(SqlValueType::Null, rows[0].second[0].type());
  EXPECT_EQ("kept", TextBytes(rows[0].second[1]));
  EXPECT_EQ(7, rows[0].second[2].integer_value());
}

TEST(InsertLowering, ExecutesDefaultsAffinityDuplicateTargetsAndRowidAliases) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  callback_count = 0;
  const BytecodeProgram duplicate = LowerMutationOrThrow(
      "INSERT INTO Items(Name,name,Score) "
      "VALUES(volatile_counter(),volatile_counter(),?1)",
      catalog, custom.Binder());
  std::vector<SqlValue> duplicate_parameters;
  duplicate_parameters.push_back(SqlValue::Integer(7));
  const MutationOutcome duplicate_outcome =
      TakeValue(ExecuteMutationProgram(duplicate, vfs, duplicate_parameters, custom.Vm()));
  EXPECT_EQ(1U, callback_count);
  EXPECT_EQ(1U, duplicate_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{1}, duplicate_outcome.last_insert_rowid);

  const BytecodeProgram defaults =
      LowerMutationOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);
  const MutationOutcome default_outcome = TakeValue(ExecuteMutationProgram(defaults, vfs));
  EXPECT_EQ(1U, default_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{2}, default_outcome.last_insert_rowid);

  const BytecodeProgram rowid =
      LowerMutationOrThrow("INSERT INTO Items(rowid,id,Name) VALUES(?1,?2,?3)", catalog);
  std::vector<SqlValue> rowid_parameters;
  rowid_parameters.push_back(SqlValue::Integer(10));
  rowid_parameters.push_back(SqlValue::Text("11"));
  rowid_parameters.push_back(SqlValue::Text("alias"));
  const MutationOutcome rowid_outcome =
      TakeValue(ExecuteMutationProgram(rowid, vfs, rowid_parameters));
  EXPECT_EQ(1U, rowid_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{11}, rowid_outcome.last_insert_rowid);

  const BytecodeProgram plain_default =
      LowerMutationOrThrow("INSERT INTO Plain DEFAULT VALUES", catalog);
  const MutationOutcome plain_default_outcome =
      TakeValue(ExecuteMutationProgram(plain_default, vfs));
  EXPECT_EQ(std::optional<std::int64_t>{1}, plain_default_outcome.last_insert_rowid);

  const BytecodeProgram plain_explicit =
      LowerMutationOrThrow("INSERT INTO Plain(rowid,Value) VALUES(?1,?2)", catalog);
  std::vector<SqlValue> plain_parameters;
  plain_parameters.push_back(SqlValue::Text("20"));
  plain_parameters.push_back(SqlValue::Integer(42));
  const MutationOutcome plain_explicit_outcome =
      TakeValue(ExecuteMutationProgram(plain_explicit, vfs, plain_parameters));
  EXPECT_EQ(std::optional<std::int64_t>{20}, plain_explicit_outcome.last_insert_rowid);

  const BytecodeProgram null_plain =
      LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES(NULL)", catalog);
  const Result<MutationOutcome> null_failed = ExecuteMutationProgram(null_plain, vfs);
  ASSERT_FALSE(null_failed.has_value());
  EXPECT_EQ(ErrorCode::Constraint, null_failed.error().code());

  callback_count = 0;
  const BytecodeProgram ignored_failure = LowerMutationOrThrow(
      "INSERT INTO Items(Name,name) VALUES('kept',failing())", catalog, custom.Binder());
  const auto ignored_outcome =
      TakeValue(ExecuteMutationProgram(ignored_failure, vfs, {}, custom.Vm()));
  EXPECT_EQ(1U, ignored_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{12}, ignored_outcome.last_insert_rowid);
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram failing = LowerMutationOrThrow(
      "INSERT INTO Items(Name,name) VALUES(failing(),'ignored')", catalog, custom.Binder());
  const Result<MutationOutcome> failed = ExecuteMutationProgram(failing, vfs, {}, custom.Vm());
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(1U, callback_count);

  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, rows.size());

  EXPECT_EQ(1, rows[0].first);
  ASSERT_EQ(3U, rows[0].second.size());
  EXPECT_EQ(SqlValueType::Null, rows[0].second[0].type());
  EXPECT_EQ("1", TextBytes(rows[0].second[1]));
  EXPECT_EQ(7, rows[0].second[2].integer_value());

  EXPECT_EQ(2, rows[1].first);
  EXPECT_EQ(SqlValueType::Null, rows[1].second[0].type());
  EXPECT_EQ("seed", TextBytes(rows[1].second[1]));
  EXPECT_EQ(SqlValueType::Null, rows[1].second[2].type());

  EXPECT_EQ(11, rows[2].first);
  EXPECT_EQ(SqlValueType::Null, rows[2].second[0].type());
  EXPECT_EQ("alias", TextBytes(rows[2].second[1]));
  EXPECT_EQ(SqlValueType::Null, rows[2].second[2].type());

  EXPECT_EQ(12, rows[3].first);
  EXPECT_EQ(SqlValueType::Null, rows[3].second[0].type());
  EXPECT_EQ("kept", TextBytes(rows[3].second[1]));
  EXPECT_EQ(SqlValueType::Null, rows[3].second[2].type());

  const auto plain_rows = ReadMutationRows(vfs, PageNumber{3});
  ASSERT_EQ(2U, plain_rows.size());
  EXPECT_EQ(1, plain_rows[0].first);
  ASSERT_EQ(1U, plain_rows[0].second.size());
  EXPECT_EQ("plain", TextBytes(plain_rows[0].second[0]));
  EXPECT_EQ(20, plain_rows[1].first);
  EXPECT_EQ("42", TextBytes(plain_rows[1].second[0]));
}

TEST(InsertLowering, MaintainsIndexesAndEnforcesUniquePrefixes) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const std::vector<InstructionKind> kinds = InstructionKinds(insert);
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CheckInsertRowId), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CheckUniqueIndex), kinds.end());
  EXPECT_EQ(3U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(kinds, InstructionKind::RealStorageAffinity)));
  const auto build_record =
      std::ranges::find_if(insert.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(insert.instructions().end(), build_record);
  EXPECT_EQ(TableRecordAffinityMode::AffinityPreapplied,
            std::get<BuildTableRecordInstruction>(*build_record).affinity_mode);
  const auto table_insert = std::ranges::find(kinds, InstructionKind::InsertTable);
  const auto first_index_insert = std::ranges::find(kinds, InstructionKind::InsertIndex);
  ASSERT_NE(kinds.end(), table_insert);
  ASSERT_NE(kinds.end(), first_index_insert);
  EXPECT_LT(first_index_insert, table_insert);

  const auto execute = [&](std::int64_t rowid, SqlValue name, SqlValue score) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(std::move(name));
    parameters.push_back(std::move(score));
    return ExecuteMutationProgram(insert, vfs, parameters);
  };

  EXPECT_EQ(1U, TakeValue(execute(1, SqlValue::Text("alpha"), SqlValue::Integer(7))).changes);
  const auto duplicate = execute(2, SqlValue::Text("alpha"), SqlValue::Integer(8));
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
  EXPECT_EQ(1U, ReadMutationRows(vfs).size());

  EXPECT_EQ(1U, TakeValue(execute(2, SqlValue{}, SqlValue::Integer(8))).changes);
  EXPECT_EQ(1U, TakeValue(execute(3, SqlValue{}, SqlValue::Integer(9))).changes);
  const auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, table_rows.size());
  ExpectReal(table_rows[0].second[2], 7.0);

  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(3U, name_rows.size());
  EXPECT_EQ(SqlValueType::Null, name_rows[0][0].type());
  EXPECT_EQ(SqlValueType::Null, name_rows[1][0].type());
  EXPECT_EQ("alpha", TextBytes(name_rows[2][0]));
  EXPECT_EQ(1, name_rows[2][1].integer_value());

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 9.0);
  ExpectReal(score_rows[1][0], 8.0);
  ExpectReal(score_rows[2][0], 7.0);

  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(3U, id_rows.size());
  EXPECT_EQ(1, id_rows[0][0].integer_value());
  EXPECT_EQ(1, id_rows[0][1].integer_value());
  EXPECT_EQ(2, id_rows[1][0].integer_value());
  EXPECT_EQ(2, id_rows[1][1].integer_value());
  EXPECT_EQ(3, id_rows[2][0].integer_value());
  EXPECT_EQ(3, id_rows[2][1].integer_value());
}

TEST(InsertLowering, UsesMakeRecordIntRealOnlyWithoutAffectedIndexes) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto build_record =
      std::ranges::find_if(insert.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(insert.instructions().end(), build_record);
  EXPECT_EQ(TableRecordAffinityMode::ApplyColumnAffinity,
            std::get<BuildTableRecordInstruction>(*build_record).affinity_mode);
  EXPECT_EQ(0U, static_cast<std::size_t>(std::ranges::count(InstructionKinds(insert),
                                                            InstructionKind::RealStorageAffinity)));
  const auto execute = [&](std::int64_t rowid, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text("row-" + std::to_string(rowid)),
        std::move(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };

  EXPECT_EQ(1U, TakeValue(execute(1, SqlValue::Integer(42))).changes);
  EXPECT_EQ(1U, TakeValue(execute(2, SqlValue::Integer(INT64_C(9007199254740993)))).changes);
  EXPECT_EQ(1U, TakeValue(execute(3, SqlValue::Real(-0.0))).changes);
  EXPECT_EQ(1U, TakeValue(execute(4, SqlValue::Real(-9223372036854775808.0))).changes);

  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, rows.size());
  ExpectInteger(rows[0].second[2], 42);
  ExpectReal(rows[1].second[2], 9007199254740992.0);
  ExpectInteger(rows[2].second[2], 0);
  ExpectReal(rows[3].second[2], -9223372036854775808.0);
}

TEST(IndexedMutationLowering, AppliesStorageAffinityOnlyForAffectedIndexes) {
  const CatalogSnapshotPtr catalog = NameIndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(1,'alpha',42)", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs)).changes);
  auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ExpectReal(rows[0].second[2], 42.0);

  const BytecodeProgram unaffected =
      LowerMutationOrThrow("UPDATE Items SET Score=43 WHERE id=1", catalog);
  const std::vector<InstructionKind> unaffected_kinds = InstructionKinds(unaffected);
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::RealStorageAffinity)));
  const auto unaffected_record =
      std::ranges::find_if(unaffected.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(unaffected.instructions().end(), unaffected_record);
  EXPECT_EQ(TableRecordAffinityMode::ApplyColumnAffinity,
            std::get<BuildTableRecordInstruction>(*unaffected_record).affinity_mode);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(unaffected, vfs)).changes);
  rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ExpectInteger(rows[0].second[2], 43);

  const BytecodeProgram affected =
      LowerMutationOrThrow("UPDATE Items SET Name='beta' WHERE id=1", catalog);
  const std::vector<InstructionKind> affected_kinds = InstructionKinds(affected);
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(affected_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(affected_kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(affected_kinds, InstructionKind::RealStorageAffinity)));
  const auto affected_record =
      std::ranges::find_if(affected.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(affected.instructions().end(), affected_record);
  EXPECT_EQ(TableRecordAffinityMode::AffinityPreapplied,
            std::get<BuildTableRecordInstruction>(*affected_record).affinity_mode);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(affected, vfs)).changes);
  rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ExpectReal(rows[0].second[2], 43.0);
}

TEST(IndexedMutationLowering, MaintainsIndexesForExactUpdateAndDelete) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto execute_insert = [&](std::int64_t rowid, std::string name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text(std::move(name)),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(execute_insert(1, "alpha", 7)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(2, "beta", 8)).changes);

  const BytecodeProgram update =
      LowerMutationOrThrow("UPDATE Items SET id=?1,Name=?2,Score=?3 WHERE id=?4", catalog);
  const std::vector<InstructionKind> update_kinds = InstructionKinds(update);
  EXPECT_EQ(
      3U, static_cast<std::size_t>(std::ranges::count(update_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(
      3U, static_cast<std::size_t>(std::ranges::count(update_kinds, InstructionKind::InsertIndex)));
  const auto rowid_check = std::ranges::find(update_kinds, InstructionKind::CheckUpdateRowId);
  const auto first_index_delete = std::ranges::find(update_kinds, InstructionKind::DeleteIndex);
  const auto last_unique_check = std::ranges::find(update_kinds.rbegin(), update_kinds.rend(),
                                                   InstructionKind::CheckUniqueIndex);
  ASSERT_NE(update_kinds.end(), rowid_check);
  ASSERT_NE(update_kinds.end(), first_index_delete);
  ASSERT_NE(update_kinds.rend(), last_unique_check);
  EXPECT_LT(rowid_check, first_index_delete);
  EXPECT_LT(std::prev(last_unique_check.base()), first_index_delete);
  const auto table_update = std::ranges::find(update_kinds, InstructionKind::UpdateTable);
  const auto last_index_insert =
      std::ranges::find(update_kinds.rbegin(), update_kinds.rend(), InstructionKind::InsertIndex);
  ASSERT_NE(update_kinds.end(), table_update);
  ASSERT_NE(update_kinds.rend(), last_index_insert);
  EXPECT_LT(std::distance(update_kinds.begin(), std::prev(last_index_insert.base())),
            std::distance(update_kinds.begin(), table_update));

  const std::array rowid_conflict_parameters{
      SqlValue::Integer(2),
      SqlValue::Text("zeta"),
      SqlValue::Integer(12),
      SqlValue::Integer(1),
  };
  const Result<MutationOutcome> rowid_conflict =
      ExecuteMutationProgram(update, vfs, rowid_conflict_parameters);
  ASSERT_FALSE(rowid_conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, rowid_conflict.error().code());

  const std::array update_parameters{
      SqlValue::Integer(4),
      SqlValue::Text("delta"),
      SqlValue::Integer(11),
      SqlValue::Integer(1),
  };
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(update, vfs, update_parameters)).changes);

  const BytecodeProgram duplicate =
      LowerMutationOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  const std::array duplicate_parameters{
      SqlValue::Text("delta"),
      SqlValue::Integer(2),
  };
  const Result<MutationOutcome> duplicate_result =
      ExecuteMutationProgram(duplicate, vfs, duplicate_parameters);
  ASSERT_FALSE(duplicate_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_result.error().code());

  auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(2U, table_rows.size());
  EXPECT_EQ(2, table_rows[0].first);
  EXPECT_EQ("beta", TextBytes(table_rows[0].second[1]));
  ExpectReal(table_rows[0].second[2], 8.0);
  EXPECT_EQ(4, table_rows[1].first);
  EXPECT_EQ("delta", TextBytes(table_rows[1].second[1]));
  ExpectReal(table_rows[1].second[2], 11.0);

  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(2U, name_rows.size());
  EXPECT_EQ("beta", TextBytes(name_rows[0][0]));
  EXPECT_EQ(2, name_rows[0][1].integer_value());
  EXPECT_EQ("delta", TextBytes(name_rows[1][0]));
  EXPECT_EQ(4, name_rows[1][1].integer_value());

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(2U, score_rows.size());
  ExpectReal(score_rows[0][0], 11.0);
  EXPECT_EQ(4, score_rows[0][1].integer_value());
  ExpectReal(score_rows[1][0], 8.0);
  EXPECT_EQ(2, score_rows[1][1].integer_value());

  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(2U, id_rows.size());
  EXPECT_EQ(2, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[0][1].integer_value());
  EXPECT_EQ(4, id_rows[1][0].integer_value());
  EXPECT_EQ(4, id_rows[1][1].integer_value());

  const BytecodeProgram delete_program =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=?1", catalog);
  const std::vector<InstructionKind> delete_kinds = InstructionKinds(delete_program);
  EXPECT_EQ(
      3U, static_cast<std::size_t>(std::ranges::count(delete_kinds, InstructionKind::DeleteIndex)));
  const auto table_delete = std::ranges::find(delete_kinds, InstructionKind::DeleteTable);
  const auto last_index_delete =
      std::ranges::find(delete_kinds.rbegin(), delete_kinds.rend(), InstructionKind::DeleteIndex);
  ASSERT_NE(delete_kinds.end(), table_delete);
  ASSERT_NE(delete_kinds.rend(), last_index_delete);
  EXPECT_LT(std::distance(delete_kinds.begin(), std::prev(last_index_delete.base())),
            std::distance(delete_kinds.begin(), table_delete));

  const std::array delete_parameters{SqlValue::Integer(4)};
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(delete_program, vfs, delete_parameters)).changes);
  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, table_rows.size());
  EXPECT_EQ(2, table_rows[0].first);
  EXPECT_EQ("beta", TextBytes(table_rows[0].second[1]));

  name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(1U, name_rows.size());
  EXPECT_EQ("beta", TextBytes(name_rows[0][0]));
  EXPECT_EQ(2, name_rows[0][1].integer_value());
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(1U, score_rows.size());
  ExpectReal(score_rows[0][0], 8.0);
  EXPECT_EQ(2, score_rows[0][1].integer_value());
  id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(1U, id_rows.size());
  EXPECT_EQ(2, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[0][1].integer_value());
}

TEST(IndexedMutationLowering, CollectsScanRowidsAndRollsBackPartialIndexWork) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto execute_insert = [&](std::int64_t rowid, SqlValue name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        std::move(name),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(execute_insert(1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(2, SqlValue::Text("beta"), 8)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(3, SqlValue::Text("gamma"), 9)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(4, SqlValue{}, 10)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(5, SqlValue{}, 11)).changes);

  const BytecodeProgram conflicting =
      LowerMutationOrThrow("UPDATE Items SET Name='same' WHERE Score>=7", catalog);
  const Result<MutationOutcome> conflict = ExecuteMutationProgram(conflicting, vfs);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, conflict.error().code());
  auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(5U, table_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_rows[0].second[1]));
  EXPECT_EQ("beta", TextBytes(table_rows[1].second[1]));

  const BytecodeProgram stable_scan =
      LowerMutationOrThrow("UPDATE Items SET Score=Score+10 WHERE Score>=9", catalog);
  const std::vector<InstructionKind> update_kinds = InstructionKinds(stable_scan);
  EXPECT_EQ(std::ranges::find(update_kinds, InstructionKind::ClearRowIdList), update_kinds.end());
  EXPECT_EQ(std::ranges::find(update_kinds, InstructionKind::AppendRowIdList), update_kinds.end());
  EXPECT_EQ(std::ranges::find(update_kinds, InstructionKind::UpdateTable), update_kinds.end());
  EXPECT_NE(std::ranges::find(update_kinds, InstructionKind::OpenMutation), update_kinds.end());
  EXPECT_NE(std::ranges::find(update_kinds, InstructionKind::UpdateCurrentTable),
            update_kinds.end());
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(stable_scan, vfs)).changes);

  const BytecodeProgram moving_scan =
      LowerMutationOrThrow("UPDATE Items SET id=id+10 WHERE Score>=20", catalog);
  const std::vector<InstructionKind> moving_kinds = InstructionKinds(moving_scan);
  EXPECT_NE(std::ranges::find(moving_kinds, InstructionKind::ClearRowIdList), moving_kinds.end());
  EXPECT_NE(std::ranges::find(moving_kinds, InstructionKind::AppendRowIdList), moving_kinds.end());
  EXPECT_NE(std::ranges::find(moving_kinds, InstructionKind::UpdateTable), moving_kinds.end());
  EXPECT_EQ(2U, TakeValue(ExecuteMutationProgram(moving_scan, vfs)).changes);
  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(5U, table_rows.size());
  EXPECT_EQ(1, table_rows[0].first);
  EXPECT_EQ(2, table_rows[1].first);
  EXPECT_EQ(3, table_rows[2].first);
  EXPECT_EQ(14, table_rows[3].first);
  EXPECT_EQ(15, table_rows[4].first);

  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(5U, name_rows.size());
  EXPECT_EQ(SqlValueType::Null, name_rows[0][0].type());
  EXPECT_EQ(14, name_rows[0][1].integer_value());
  EXPECT_EQ(SqlValueType::Null, name_rows[1][0].type());
  EXPECT_EQ(15, name_rows[1][1].integer_value());

  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(5U, id_rows.size());
  EXPECT_EQ(1, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[1][0].integer_value());
  EXPECT_EQ(3, id_rows[2][0].integer_value());
  EXPECT_EQ(14, id_rows[3][0].integer_value());
  EXPECT_EQ(15, id_rows[4][0].integer_value());
  for (const auto& row : id_rows) {
    EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
  }

  const BytecodeProgram delete_scan =
      LowerMutationOrThrow("DELETE FROM Items WHERE Score>=20", catalog);
  const std::vector<InstructionKind> delete_kinds = InstructionKinds(delete_scan);
  EXPECT_EQ(std::ranges::find(delete_kinds, InstructionKind::ClearRowIdList), delete_kinds.end());
  EXPECT_EQ(std::ranges::find(delete_kinds, InstructionKind::AppendRowIdList), delete_kinds.end());
  EXPECT_EQ(std::ranges::find(delete_kinds, InstructionKind::DeleteTable), delete_kinds.end());
  EXPECT_NE(std::ranges::find(delete_kinds, InstructionKind::OpenMutation), delete_kinds.end());
  EXPECT_NE(std::ranges::find(delete_kinds, InstructionKind::DeleteCurrentTable),
            delete_kinds.end());
  EXPECT_EQ(2U, TakeValue(ExecuteMutationProgram(delete_scan, vfs)).changes);

  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, table_rows.size());
  EXPECT_EQ(1, table_rows[0].first);
  EXPECT_EQ("alpha", TextBytes(table_rows[0].second[1]));
  ExpectReal(table_rows[0].second[2], 7.0);
  EXPECT_EQ(2, table_rows[1].first);
  EXPECT_EQ("beta", TextBytes(table_rows[1].second[1]));
  ExpectReal(table_rows[1].second[2], 8.0);
  EXPECT_EQ(3, table_rows[2].first);
  EXPECT_EQ("gamma", TextBytes(table_rows[2].second[1]));
  ExpectReal(table_rows[2].second[2], 19.0);

  name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(3U, name_rows.size());
  EXPECT_EQ("alpha", TextBytes(name_rows[0][0]));
  EXPECT_EQ(1, name_rows[0][1].integer_value());
  EXPECT_EQ("beta", TextBytes(name_rows[1][0]));
  EXPECT_EQ(2, name_rows[1][1].integer_value());
  EXPECT_EQ("gamma", TextBytes(name_rows[2][0]));
  EXPECT_EQ(3, name_rows[2][1].integer_value());

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 19.0);
  EXPECT_EQ(3, score_rows[0][1].integer_value());
  ExpectReal(score_rows[1][0], 8.0);
  EXPECT_EQ(2, score_rows[1][1].integer_value());
  ExpectReal(score_rows[2][0], 7.0);
  EXPECT_EQ(1, score_rows[2][1].integer_value());
  id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(3U, id_rows.size());
  EXPECT_EQ(1, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[1][0].integer_value());
  EXPECT_EQ(3, id_rows[2][0].integer_value());
  for (const auto& row : id_rows) {
    EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
  }
}

TEST(IndexedMutationLowering, RoundsRealAffinityBeforeBuildingPhysicalKeys) {
  constexpr std::int64_t kInput = INT64_C(9007199254740993);
  constexpr std::int64_t kRounded = INT64_C(9007199254740992);
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const std::array insert_parameters{
      SqlValue::Integer(1),
      SqlValue::Text("large"),
      SqlValue::Integer(kInput),
  };
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, insert_parameters)).changes);

  const BytecodeProgram select =
      LowerOrThrow("SELECT id FROM Items WHERE Score=9007199254740993", catalog);
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto rows = ExecuteRows(select, *pager_database, catalog->version().generation);
  RequireStatus(pager->EndRead());
  EXPECT_TRUE(rows.empty());

  const BytecodeProgram rounded_select =
      LowerOrThrow("SELECT id FROM Items WHERE Score=9007199254740992", catalog);
  RequireStatus(pager->BeginRead());
  const auto rounded_rows =
      ExecuteRows(rounded_select, *pager_database, catalog->version().generation);
  RequireStatus(pager->EndRead());
  ASSERT_EQ(1U, rounded_rows.size());
  EXPECT_EQ(1, rounded_rows[0][0].integer_value());

  const BytecodeProgram update =
      LowerMutationOrThrow("UPDATE Items SET id=2,Name='updated' WHERE id=1", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(update, vfs)).changes);
  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(1U, score_rows.size());
  ExpectReal(score_rows[0][0], static_cast<double>(kRounded));
  EXPECT_EQ(2, score_rows[0][1].integer_value());

  const BytecodeProgram delete_program =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=2", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(delete_program, vfs)).changes);
  EXPECT_TRUE(ReadIndexRows(vfs, PageNumber{4}, score_columns).empty());
}

TEST(InsertLowering, RetainsLimitsAndRejectsMovedFromPlans) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  PhysicalMutationPlan plan = OptimizeMutationOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);

  ProgramLimits limits;
  limits.maximum_constants = 1;
  LowerPlanResult limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::ConstantLimitExceeded, program_error->code);

  const PhysicalMutationPlan moved = std::move(plan);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  LowerPlanResult invalid = LowerPlan(plan);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InvalidInput, invalid.error().code);
  EXPECT_TRUE(LowerPlan(moved).has_value());
}

TEST(DeleteLowering, EmitsEmptyExactAndSafeScanPrograms) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;

  const BytecodeProgram empty = LowerMutationOrThrow("DELETE FROM Items WHERE 0", catalog);
  EXPECT_EQ(ProgramStatementKind::Delete, empty.statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, empty.transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, empty.rollback_mode());
  EXPECT_EQ((ProgramWriteEffects{true, false}), empty.write_effects());
  EXPECT_FALSE(empty.uses_statement_journal());
  EXPECT_TRUE(empty.mutation_result().publishes_changes);
  EXPECT_FALSE(empty.mutation_result().publishes_last_insert_rowid);
  EXPECT_EQ(1U, empty.cursors().size());
  EXPECT_TRUE(empty.write_cursors().empty());
  EXPECT_TRUE(std::ranges::any_of(empty.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<DeleteCurrentTableInstruction>(instruction);
  }));

  const BytecodeProgram exact =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=?1 AND Name=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, exact.rollback_mode());
  ASSERT_EQ(1U, exact.cursors().size());
  ASSERT_EQ(1U, exact.write_cursors().size());
  EXPECT_EQ(RootPageNumber{2}, exact.cursor(CursorId{0}).root_page);
  EXPECT_EQ(RootPageNumber{2}, exact.write_cursor(WriteCursorId{0}).root_page);
  bool exact_seek = false;
  bool exact_delete = false;
  std::optional<std::size_t> exact_close;
  std::optional<std::size_t> exact_delete_index;
  for (std::size_t index = 0; index < exact.instructions().size(); ++index) {
    const Instruction& instruction = exact.instructions()[index];
    if (const auto* seek = std::get_if<SeekRowIdInstruction>(&instruction); seek != nullptr) {
      exact_seek = true;
      EXPECT_EQ(RowIdSeekMode::Equal, seek->mode);
    }
    if (!exact_close.has_value() && std::holds_alternative<CloseCursorInstruction>(instruction)) {
      exact_close = index;
    }
    if (std::holds_alternative<DeleteTableInstruction>(instruction)) {
      exact_delete = true;
      exact_delete_index = index;
    }
  }
  EXPECT_TRUE(exact_seek);
  EXPECT_TRUE(exact_delete);
  ASSERT_TRUE(exact_close.has_value());
  ASSERT_TRUE(exact_delete_index.has_value());
  EXPECT_LT(TakeOptional(exact_close, "missing exact read close"),
            TakeOptional(exact_delete_index, "missing exact delete"));

  const BytecodeProgram scan = LowerMutationOrThrow("DELETE FROM Items WHERE Score>=?1", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, scan.rollback_mode());
  ASSERT_EQ(1U, scan.cursors().size());
  EXPECT_TRUE(scan.write_cursors().empty());
  EXPECT_TRUE(std::ranges::any_of(scan.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<RewindInstruction>(instruction);
  }));
  bool mutation_open = false;
  bool scan_delete = false;
  std::optional<std::size_t> scan_close;
  std::optional<std::size_t> scan_delete_index;
  for (std::size_t index = 0; index < scan.instructions().size(); ++index) {
    const Instruction& instruction = scan.instructions()[index];
    if (std::holds_alternative<OpenMutationCursorInstruction>(instruction)) {
      mutation_open = true;
    }
    if (!scan_close.has_value() && std::holds_alternative<CloseCursorInstruction>(instruction)) {
      scan_close = index;
    }
    if (std::holds_alternative<DeleteCurrentTableInstruction>(instruction)) {
      scan_delete = true;
      scan_delete_index = index;
    }
    EXPECT_FALSE(std::holds_alternative<OpenWriteCursorInstruction>(instruction));
    EXPECT_FALSE(std::holds_alternative<DeleteTableInstruction>(instruction));
    if (const auto* seek = std::get_if<SeekRowIdInstruction>(&instruction); seek != nullptr) {
      EXPECT_NE(RowIdSeekMode::Greater, seek->mode);
    }
  }
  EXPECT_TRUE(mutation_open);
  EXPECT_TRUE(scan_delete);
  ASSERT_TRUE(scan_close.has_value());
  ASSERT_TRUE(scan_delete_index.has_value());
  EXPECT_LT(TakeOptional(scan_delete_index, "missing scan delete"),
            TakeOptional(scan_close, "missing scan cursor close"));

  const PhysicalMutationPlan limited_plan =
      OptimizeMutationOrThrow("DELETE FROM Items WHERE Score>=?1", catalog);
  ProgramLimits limits;
  limits.maximum_cursors = 0;
  LowerPlanResult limited = LowerPlan(limited_plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::CursorLimitExceeded, program_error->code);

  const BytecodeProgram function_scan = LowerMutationOrThrow(
      "DELETE FROM Items WHERE fail_after_one(Score)", catalog, custom.Binder());
  std::optional<std::size_t> function_close;
  std::optional<std::size_t> function_call;
  std::optional<std::size_t> function_delete;
  for (std::size_t index = 0; index < function_scan.instructions().size(); ++index) {
    const Instruction& instruction = function_scan.instructions()[index];
    if (!function_close.has_value() &&
        std::holds_alternative<CloseCursorInstruction>(instruction)) {
      function_close = index;
    }
    if (!function_call.has_value() && std::holds_alternative<CallScalarInstruction>(instruction)) {
      function_call = index;
    }
    if (!function_delete.has_value() &&
        std::holds_alternative<DeleteCurrentTableInstruction>(instruction)) {
      function_delete = index;
    }
  }
  EXPECT_LT(TakeOptional(function_call, "missing function scan call"),
            TakeOptional(function_delete, "missing function scan delete"));
  EXPECT_LT(TakeOptional(function_delete, "missing function scan delete"),
            TakeOptional(function_close, "missing function scan cursor close"));
}

TEST(DeleteLowering, ExecutesExactAndScanDeletesWithStatementRollback) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto insert_item = [&](std::int64_t rowid, std::string name, std::int64_t score) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(name)));
    parameters.push_back(SqlValue::Integer(score));
    return TakeValue(ExecuteMutationProgram(insert, vfs, parameters));
  };
  static_cast<void>(insert_item(1, "alpha", 1));
  static_cast<void>(insert_item(2, "beta", 2));
  static_cast<void>(insert_item(3, "gamma", 3));
  static_cast<void>(insert_item(4, "beta", 4));

  const BytecodeProgram exact =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=?1 AND Name=?2", catalog);
  std::vector<SqlValue> exact_parameters;
  exact_parameters.push_back(SqlValue::Integer(2));
  exact_parameters.push_back(SqlValue::Text("beta"));
  const MutationOutcome exact_outcome =
      TakeValue(ExecuteMutationProgram(exact, vfs, exact_parameters));
  EXPECT_EQ(1U, exact_outcome.changes);
  EXPECT_FALSE(exact_outcome.last_insert_rowid.has_value());

  std::vector<SqlValue> rejected_parameters;
  rejected_parameters.push_back(SqlValue::Integer(3));
  rejected_parameters.push_back(SqlValue::Text("not-gamma"));
  const MutationOutcome rejected =
      TakeValue(ExecuteMutationProgram(exact, vfs, rejected_parameters));
  EXPECT_EQ(0U, rejected.changes);

  std::vector<SqlValue> invalid_key_parameters;
  invalid_key_parameters.push_back(SqlValue::Text("not-rowid"));
  invalid_key_parameters.push_back(SqlValue::Text("alpha"));
  const MutationOutcome invalid_key =
      TakeValue(ExecuteMutationProgram(exact, vfs, invalid_key_parameters));
  EXPECT_EQ(0U, invalid_key.changes);

  const BytecodeProgram scan = LowerMutationOrThrow("DELETE FROM Items WHERE Score>=?1", catalog);
  std::vector<SqlValue> scan_parameters;
  scan_parameters.push_back(SqlValue::Integer(3));
  const MutationOutcome scan_outcome =
      TakeValue(ExecuteMutationProgram(scan, vfs, scan_parameters));
  EXPECT_EQ(2U, scan_outcome.changes);

  callback_count = 0;
  const BytecodeProgram guarded = LowerMutationOrThrow(
      "DELETE FROM Items WHERE stable_guard(?1)=0 AND failing()", catalog, custom.Binder());
  std::vector<SqlValue> guard_parameters;
  guard_parameters.push_back(SqlValue::Integer(1));
  const MutationOutcome guard_outcome =
      TakeValue(ExecuteMutationProgram(guarded, vfs, guard_parameters, custom.Vm()));
  EXPECT_EQ(0U, guard_outcome.changes);
  EXPECT_EQ(0U, callback_count);

  const auto remaining = ReadMutationRows(vfs);
  ASSERT_EQ(1U, remaining.size());
  EXPECT_EQ(1, remaining[0].first);
  EXPECT_EQ("alpha", TextBytes(remaining[0].second[1]));

  const BytecodeProgram plain_insert =
      LowerMutationOrThrow("INSERT INTO Plain(rowid,Value) VALUES(?1,?2)", catalog);
  const auto insert_plain = [&](std::int64_t rowid, std::string value) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(value)));
    return TakeValue(ExecuteMutationProgram(plain_insert, vfs, parameters));
  };
  static_cast<void>(insert_plain(5, "five"));
  static_cast<void>(insert_plain(6, "six"));

  const BytecodeProgram plain_exact =
      LowerMutationOrThrow("DELETE FROM Plain WHERE rowid=?1", catalog);
  std::vector<SqlValue> plain_key;
  plain_key.push_back(SqlValue::Integer(5));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(plain_exact, vfs, plain_key)).changes);
  const BytecodeProgram plain_scan = LowerMutationOrThrow("DELETE FROM Plain", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(plain_scan, vfs)).changes);
  EXPECT_TRUE(ReadMutationRows(vfs, PageNumber{3}).empty());

  test::WritePagerFixedVfs rollback_vfs{false};
  InitializeMutationDatabase(rollback_vfs);
  const auto seed_rollback = [&](std::int64_t rowid, std::string name) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(name)));
    parameters.push_back(SqlValue::Integer(rowid));
    return TakeValue(ExecuteMutationProgram(insert, rollback_vfs, parameters));
  };
  static_cast<void>(seed_rollback(1, "first"));
  static_cast<void>(seed_rollback(2, "second"));

  callback_count = 0;
  const BytecodeProgram failing = LowerMutationOrThrow(
      "DELETE FROM Items WHERE fail_after_one(Score)", catalog, custom.Binder());
  const Result<MutationOutcome> failed =
      ExecuteMutationProgram(failing, rollback_vfs, {}, custom.Vm());
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(2U, callback_count);

  const auto restored = ReadMutationRows(rollback_vfs);
  ASSERT_EQ(2U, restored.size());
  EXPECT_EQ(1, restored[0].first);
  EXPECT_EQ(2, restored[1].first);
}

TEST(DeleteLowering, ShortCircuitsDeadLogicalPredicateBranches) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text("row-" + std::to_string(rowid)));
    parameters.push_back(SqlValue::Integer(rowid));
    static_cast<void>(TakeValue(ExecuteMutationProgram(insert, vfs, parameters)));
  }

  callback_count = 0;
  const BytecodeProgram remove =
      LowerMutationOrThrow("DELETE FROM Items WHERE id>0 OR failing()", catalog, custom.Binder());
  const MutationOutcome outcome = TakeValue(ExecuteMutationProgram(remove, vfs, {}, custom.Vm()));
  EXPECT_EQ(3U, outcome.changes);
  EXPECT_EQ(0U, callback_count);
  EXPECT_TRUE(ReadMutationRows(vfs).empty());
}

TEST(UpdateLowering, EmitsEmptyExactAndSafeStableRowidScanPrograms) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;

  const BytecodeProgram empty =
      LowerMutationOrThrow("UPDATE Items SET Name='unused' WHERE 0", catalog);
  EXPECT_EQ(ProgramStatementKind::Update, empty.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, empty.rollback_mode());
  EXPECT_EQ((ProgramWriteEffects{true, true}), empty.write_effects());
  EXPECT_TRUE(empty.uses_statement_journal());
  EXPECT_EQ(1U, empty.cursors().size());
  EXPECT_EQ(1U, empty.write_cursors().size());
  EXPECT_TRUE(std::ranges::any_of(empty.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<UpdateCurrentTableInstruction>(instruction);
  }));

  const BytecodeProgram exact =
      LowerMutationOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, exact.rollback_mode());
  EXPECT_TRUE(std::ranges::any_of(exact.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<UpdateTableInstruction>(instruction);
  }));

  const BytecodeProgram moving =
      LowerMutationOrThrow("UPDATE Items SET id=?1 WHERE id=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, moving.rollback_mode());
  EXPECT_TRUE(std::ranges::any_of(moving.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<MustBeIntegerInstruction>(instruction);
  }));

  const BytecodeProgram scan =
      LowerMutationOrThrow("UPDATE Items SET Name=Name||?1 WHERE Score>=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, scan.rollback_mode());
  bool mutation_open = false;
  bool update = false;
  for (const Instruction& instruction : scan.instructions()) {
    mutation_open =
        mutation_open || std::holds_alternative<OpenMutationCursorInstruction>(instruction);
    if (const auto* seek = std::get_if<SeekRowIdInstruction>(&instruction); seek != nullptr) {
      EXPECT_NE(RowIdSeekMode::Greater, seek->mode);
    }
    EXPECT_FALSE(std::holds_alternative<UpdateTableInstruction>(instruction));
    update = update || std::holds_alternative<UpdateCurrentTableInstruction>(instruction);
  }
  EXPECT_TRUE(mutation_open);
  EXPECT_TRUE(update);

  const BytecodeProgram function_scan = LowerMutationOrThrow(
      "UPDATE Items SET Name=volatile_counter() WHERE Score>=0", catalog, custom.Binder());
  std::optional<std::size_t> close;
  std::optional<std::size_t> call;
  std::optional<std::size_t> update_index;
  for (std::size_t index = 0; index < function_scan.instructions().size(); ++index) {
    const Instruction& instruction = function_scan.instructions()[index];
    if (!close.has_value() && std::holds_alternative<CloseCursorInstruction>(instruction)) {
      close = index;
    }
    if (!call.has_value() && std::holds_alternative<CallScalarInstruction>(instruction)) {
      call = index;
    }
    if (!update_index.has_value() &&
        std::holds_alternative<UpdateCurrentTableInstruction>(instruction)) {
      update_index = index;
    }
  }
  EXPECT_LT(TakeOptional(call, "missing UPDATE assignment call"),
            TakeOptional(update_index, "missing UPDATE current mutation"));
  EXPECT_LT(TakeOptional(update_index, "missing UPDATE current mutation"),
            TakeOptional(close, "missing UPDATE mutation cursor close"));

  const BytecodeProgram moving_scan =
      LowerMutationOrThrow("UPDATE Items SET id=id+10 WHERE Score>=?1", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, moving_scan.rollback_mode());
  const auto kinds = InstructionKinds(moving_scan);
  const auto has_kind = [&](InstructionKind kind) {
    return std::ranges::find(kinds, kind) != kinds.end();
  };
  EXPECT_TRUE(has_kind(InstructionKind::ClearRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::AppendRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::RewindRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::NextRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::UpdateTable));
  EXPECT_FALSE(has_kind(InstructionKind::UpdateCurrentTable));
}

TEST(UpdateLowering, ExecutesAssignmentsRowidMovesAndStatementRollback) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto insert_item = [&](test::WritePagerFixedVfs& target_vfs, std::int64_t rowid,
                               std::string name, std::int64_t score) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(name)));
    parameters.push_back(SqlValue::Integer(score));
    return TakeValue(ExecuteMutationProgram(insert, target_vfs, parameters));
  };
  static_cast<void>(insert_item(vfs, 1, "alpha", 1));
  static_cast<void>(insert_item(vfs, 2, "beta", 2));
  static_cast<void>(insert_item(vfs, 3, "gamma", 3));

  const BytecodeProgram exact =
      LowerMutationOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  std::vector<SqlValue> exact_parameters;
  exact_parameters.push_back(SqlValue::Integer(42));
  exact_parameters.push_back(SqlValue::Integer(2));
  const MutationOutcome exact_outcome =
      TakeValue(ExecuteMutationProgram(exact, vfs, exact_parameters));
  EXPECT_EQ(1U, exact_outcome.changes);
  EXPECT_FALSE(exact_outcome.last_insert_rowid.has_value());

  const BytecodeProgram move = LowerMutationOrThrow("UPDATE Items SET id=?1 WHERE id=?2", catalog);
  std::vector<SqlValue> move_parameters;
  move_parameters.push_back(SqlValue::Text("5"));
  move_parameters.push_back(SqlValue::Integer(3));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(move, vfs, move_parameters)).changes);

  callback_count = 0;
  const BytecodeProgram duplicates = LowerMutationOrThrow(
      "UPDATE Items SET Name=volatile_counter(),name=volatile_counter() WHERE id=1", catalog,
      custom.Binder());
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(duplicates, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(1U, callback_count);

  const BytecodeProgram scan =
      LowerMutationOrThrow("UPDATE Items SET Score=Score+10 WHERE Score>=?1", catalog);
  std::vector<SqlValue> scan_parameters;
  scan_parameters.push_back(SqlValue::Integer(2));
  EXPECT_EQ(2U, TakeValue(ExecuteMutationProgram(scan, vfs, scan_parameters)).changes);

  std::vector<SqlValue> conflict_parameters;
  conflict_parameters.push_back(SqlValue::Integer(2));
  conflict_parameters.push_back(SqlValue::Integer(1));
  const Result<MutationOutcome> conflict = ExecuteMutationProgram(move, vfs, conflict_parameters);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, conflict.error().code());

  std::vector<SqlValue> null_parameters;
  null_parameters.emplace_back();
  null_parameters.push_back(SqlValue::Integer(1));
  const Result<MutationOutcome> null_rowid = ExecuteMutationProgram(move, vfs, null_parameters);
  ASSERT_FALSE(null_rowid.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, null_rowid.error().code());

  std::vector<SqlValue> missing_parameters;
  missing_parameters.push_back(SqlValue::Text("missing"));
  missing_parameters.push_back(SqlValue::Integer(99));
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(exact, vfs, missing_parameters)).changes);

  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0].first);
  EXPECT_EQ("1", TextBytes(rows[0].second[1]));
  EXPECT_EQ(1, rows[0].second[2].integer_value());
  EXPECT_EQ(2, rows[1].first);
  EXPECT_EQ("42", TextBytes(rows[1].second[1]));
  EXPECT_EQ(12, rows[1].second[2].integer_value());
  EXPECT_EQ(5, rows[2].first);
  EXPECT_EQ("gamma", TextBytes(rows[2].second[1]));
  EXPECT_EQ(13, rows[2].second[2].integer_value());

  const BytecodeProgram plain_insert =
      LowerMutationOrThrow("INSERT INTO Plain(rowid,Value) VALUES(?1,?2)", catalog);
  std::vector<SqlValue> plain_insert_parameters;
  plain_insert_parameters.push_back(SqlValue::Integer(5));
  plain_insert_parameters.push_back(SqlValue::Text("five"));
  static_cast<void>(TakeValue(ExecuteMutationProgram(plain_insert, vfs, plain_insert_parameters)));
  const BytecodeProgram plain_update =
      LowerMutationOrThrow("UPDATE Plain SET Value=?1 WHERE rowid=?2", catalog);
  std::vector<SqlValue> plain_update_parameters;
  plain_update_parameters.push_back(SqlValue::Integer(42));
  plain_update_parameters.push_back(SqlValue::Integer(5));
  EXPECT_EQ(1U,
            TakeValue(ExecuteMutationProgram(plain_update, vfs, plain_update_parameters)).changes);
  const BytecodeProgram plain_move =
      LowerMutationOrThrow("UPDATE Plain SET rowid=?1 WHERE rowid=?2", catalog);
  std::vector<SqlValue> plain_move_parameters;
  plain_move_parameters.push_back(SqlValue::Integer(6));
  plain_move_parameters.push_back(SqlValue::Integer(5));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(plain_move, vfs, plain_move_parameters)).changes);
  const auto plain_rows = ReadMutationRows(vfs, PageNumber{3});
  ASSERT_EQ(1U, plain_rows.size());
  EXPECT_EQ(6, plain_rows[0].first);
  EXPECT_EQ("42", TextBytes(plain_rows[0].second[0]));

  test::WritePagerFixedVfs moving_vfs{false};
  InitializeMutationDatabase(moving_vfs);
  static_cast<void>(insert_item(moving_vfs, 1, "one", 1));
  static_cast<void>(insert_item(moving_vfs, 2, "two", 2));
  static_cast<void>(insert_item(moving_vfs, 3, "three", 3));
  const BytecodeProgram moving_scan =
      LowerMutationOrThrow("UPDATE Items SET id=id+10,Name=Name||'x' WHERE Score>=1", catalog);
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(moving_scan, moving_vfs)).changes);
  const auto moved_rows = ReadMutationRows(moving_vfs);
  ASSERT_EQ(3U, moved_rows.size());
  EXPECT_EQ(11, moved_rows[0].first);
  EXPECT_EQ("onex", TextBytes(moved_rows[0].second[1]));
  EXPECT_EQ(12, moved_rows[1].first);
  EXPECT_EQ("twox", TextBytes(moved_rows[1].second[1]));
  EXPECT_EQ(13, moved_rows[2].first);
  EXPECT_EQ("threex", TextBytes(moved_rows[2].second[1]));

  test::WritePagerFixedVfs conflict_vfs{false};
  InitializeMutationDatabase(conflict_vfs);
  static_cast<void>(insert_item(conflict_vfs, 1, "one", 1));
  static_cast<void>(insert_item(conflict_vfs, 2, "two", 2));
  const BytecodeProgram moving_conflict = LowerMutationOrThrow("UPDATE Items SET id=id+1", catalog);
  const Result<MutationOutcome> moving_conflict_result =
      ExecuteMutationProgram(moving_conflict, conflict_vfs);
  ASSERT_FALSE(moving_conflict_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, moving_conflict_result.error().code());
  const auto conflict_rows = ReadMutationRows(conflict_vfs);
  ASSERT_EQ(2U, conflict_rows.size());
  EXPECT_EQ(1, conflict_rows[0].first);
  EXPECT_EQ(2, conflict_rows[1].first);

  test::WritePagerFixedVfs collection_failure_vfs{false};
  InitializeMutationDatabase(collection_failure_vfs);
  static_cast<void>(insert_item(collection_failure_vfs, 1, "one", 1));
  static_cast<void>(insert_item(collection_failure_vfs, 2, "two", 2));
  callback_count = 0;
  const BytecodeProgram collection_failure = LowerMutationOrThrow(
      "UPDATE Items SET id=id+10 WHERE fail_after_one(Score)", catalog, custom.Binder());
  const Result<MutationOutcome> collection_failed =
      ExecuteMutationProgram(collection_failure, collection_failure_vfs, {}, custom.Vm());
  ASSERT_FALSE(collection_failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, collection_failed.error().code());
  EXPECT_EQ(2U, callback_count);
  const auto collection_restored = ReadMutationRows(collection_failure_vfs);
  ASSERT_EQ(2U, collection_restored.size());
  EXPECT_EQ(1, collection_restored[0].first);
  EXPECT_EQ(2, collection_restored[1].first);

  test::WritePagerFixedVfs moving_failure_vfs{false};
  InitializeMutationDatabase(moving_failure_vfs);
  static_cast<void>(insert_item(moving_failure_vfs, 1, "one", 1));
  static_cast<void>(insert_item(moving_failure_vfs, 2, "two", 2));
  callback_count = 0;
  const BytecodeProgram moving_failure = LowerMutationOrThrow(
      "UPDATE Items SET id=id+10,Name=fail_after_one(Name)", catalog, custom.Binder());
  const Result<MutationOutcome> moving_failed =
      ExecuteMutationProgram(moving_failure, moving_failure_vfs, {}, custom.Vm());
  ASSERT_FALSE(moving_failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, moving_failed.error().code());
  EXPECT_EQ(2U, callback_count);
  const auto moving_restored = ReadMutationRows(moving_failure_vfs);
  ASSERT_EQ(2U, moving_restored.size());
  EXPECT_EQ(1, moving_restored[0].first);
  EXPECT_EQ("one", TextBytes(moving_restored[0].second[1]));
  EXPECT_EQ(2, moving_restored[1].first);
  EXPECT_EQ("two", TextBytes(moving_restored[1].second[1]));

  test::WritePagerFixedVfs rollback_vfs{false};
  InitializeMutationDatabase(rollback_vfs);
  static_cast<void>(insert_item(rollback_vfs, 1, "first", 1));
  static_cast<void>(insert_item(rollback_vfs, 2, "second", 2));
  callback_count = 0;
  const BytecodeProgram failing =
      LowerMutationOrThrow("UPDATE Items SET Name=fail_after_one(Name)", catalog, custom.Binder());
  const Result<MutationOutcome> failed =
      ExecuteMutationProgram(failing, rollback_vfs, {}, custom.Vm());
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(2U, callback_count);
  const auto restored = ReadMutationRows(rollback_vfs);
  ASSERT_EQ(2U, restored.size());
  EXPECT_EQ("first", TextBytes(restored[0].second[1]));
  EXPECT_EQ("second", TextBytes(restored[1].second[1]));
}

TEST(CreateTableLowering, EmitsSchemaMutationAndNoOpPrograms) {
  const CatalogSnapshotPtr catalog = EmptyCatalog();
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE TABLE main.NewItems("
      "id INTEGER PRIMARY KEY, "
      "Name TEXT NOT NULL DEFAULT 'seed'"
      ")",
      catalog);
  EXPECT_EQ(ProgramStatementKind::CreateTable, program.statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, program.transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, program.rollback_mode());
  EXPECT_FALSE(program.mutation_result().publishes_changes);
  EXPECT_FALSE(program.mutation_result().publishes_last_insert_rowid);
  EXPECT_EQ(8U, program.register_count());
  ASSERT_EQ(1U, program.write_cursors().size());
  const WriteCursorDescriptor& schema = program.write_cursor(WriteCursorId{0});
  EXPECT_EQ(RootPageNumber{1}, schema.root_page);
  ASSERT_EQ(5U, schema.columns.size());
  EXPECT_EQ(TypeAffinity::Integer, schema.columns[3].affinity);
  EXPECT_FALSE(schema.rowid_alias.has_value());
  EXPECT_EQ((std::vector{
                InstructionKind::EnsureDatabaseInitialized,
                InstructionKind::CreateTableRoot,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::OpenWrite,
                InstructionKind::ResolveInsertRowId,
                InstructionKind::BuildTableRecord,
                InstructionKind::InsertTable,
                InstructionKind::CloseWrite,
                InstructionKind::IncrementSchemaCookie,
                InstructionKind::Halt,
            }),
            InstructionKinds(program));

  const CatalogSnapshotPtr existing = MutationCatalog();
  const BytecodeProgram no_op =
      LowerMutationOrThrow("CREATE TABLE IF NOT EXISTS Items(a UNIQUE)", existing);
  EXPECT_EQ(ProgramStatementKind::CreateTable, no_op.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, no_op.rollback_mode());
  EXPECT_EQ(ProgramTransactionAccess::Read, no_op.transaction_access());
  EXPECT_FALSE(no_op.read_only());
  EXPECT_TRUE(no_op.requires_database_snapshot());
  EXPECT_EQ(MutationResultMetadata{}, no_op.mutation_result());
  EXPECT_EQ(ProgramWriteEffects{}, no_op.write_effects());
  EXPECT_FALSE(no_op.uses_statement_journal());
  EXPECT_EQ(existing->version().schema_cookie, no_op.schema_version().schema_cookie);
  EXPECT_EQ(existing->version().generation, no_op.schema_version().generation);
  EXPECT_EQ(0U, no_op.register_count());
  EXPECT_TRUE(no_op.constants().empty());
  EXPECT_TRUE(no_op.write_cursors().empty());
  EXPECT_EQ((std::vector{InstructionKind::Halt}), InstructionKinds(no_op));
}

TEST(CreateTableLowering, WritesLoadableCanonicalSchema) {
  const CatalogSnapshotPtr catalog = EmptyCatalog();
  test::WritePagerFixedVfs vfs{false};
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE TABLE main.NewItems("
      "id INTEGER PRIMARY KEY, "
      "Name TEXT NOT NULL DEFAULT 'seed'"
      ")",
      catalog);
  CatalogSnapshotPtr candidate;
  {
    std::unique_ptr<BtreeDatabase> active_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, active_database);
    BtreeDatabase* const database_identity = active_database.get();
    TransactionCoordinator coordinator =
        TakeValue(TransactionCoordinator::Open(std::move(active_database)));
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 11}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(0U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    candidate = TakeValue(LoadCatalog(*database_identity, CatalogLoadOptions{.generation = 12}));
    RequireStatus(statement.Succeed());
  }

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr durable =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 12}));
  const auto expect_catalog = [&](const CatalogSnapshotPtr& loaded) {
    EXPECT_EQ((CatalogVersion{.schema_cookie = 1, .generation = 12}), loaded->version());
    const std::optional<TableId> table_id = loaded->FindTable("newitems");
    ASSERT_TRUE(table_id.has_value());
    const CatalogTable& table = loaded->table(TakeOptional(table_id, "missing created table"));
    EXPECT_EQ(RootPageId{2}, table.root_page);
    ASSERT_EQ(2U, table.columns.size());
    EXPECT_EQ(std::optional<ColumnId>{ColumnId{0}}, table.rowid_alias);
    ASSERT_NE(nullptr, table.columns[1].missing_record_value);
    EXPECT_EQ("seed", TextBytes(*table.columns[1].missing_record_value));
    EXPECT_EQ("CREATE TABLE NewItems(id INTEGER PRIMARY KEY, Name TEXT NOT NULL DEFAULT 'seed')",
              loaded->definition(table.definition).source().bytes());
  };
  expect_catalog(candidate);
  expect_catalog(durable);
  RequireStatus(pager->EndRead());
}

TEST(CreateIndexLowering, SortsLogicalKeysBeforePopulation) {
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)",
      CreateIndexCatalog());
  ASSERT_EQ(1U, program.sorters().size());
  const OrderingRecordDescriptor& sorter = program.sorters()[0];
  EXPECT_EQ(std::optional{WriteCursorId{1}}, sorter.index_refill_cursor);
  EXPECT_EQ(3U, sorter.field_count);
  EXPECT_EQ(2U, sorter.key_field_count);
  ASSERT_EQ(2U, sorter.key_columns.size());
  EXPECT_EQ("NOCASE", program.symbol(sorter.key_columns[0].collation));
  EXPECT_EQ(BytecodeSortOrder::Descending, sorter.key_columns[0].order);
  EXPECT_EQ(BytecodeNullPlacement::Last, sorter.key_columns[0].null_placement);
  EXPECT_EQ("BINARY", program.symbol(sorter.key_columns[1].collation));
  EXPECT_EQ(BytecodeSortOrder::Ascending, sorter.key_columns[1].order);
  EXPECT_TRUE(program.write_effects().multi_write);
  EXPECT_TRUE(program.write_effects().may_abort);
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::InsertSorter));
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::RewindSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::InsertIndex));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::CheckUniqueIndex));
}

TEST(CreateIndexLowering, EmitsSchemaPopulationProgram) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)", catalog);
  EXPECT_EQ(ProgramStatementKind::CreateIndex, program.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, program.rollback_mode());
  EXPECT_TRUE(program.requires_database_snapshot());
  EXPECT_FALSE(program.mutation_result().publishes_changes);
  EXPECT_EQ(11U, program.register_count());
  ASSERT_EQ(1U, program.cursors().size());
  ASSERT_EQ(2U, program.write_cursors().size());
  EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[0].storage);
  EXPECT_EQ(WriteCursorStorageKind::RowIdTable, program.write_cursors()[0].storage);
  EXPECT_EQ(WriteCursorStorageKind::Index, program.write_cursors()[1].storage);
  EXPECT_TRUE(program.write_cursors()[1].pending_root);
  EXPECT_EQ(RootPageNumber{0}, program.write_cursors()[1].root_page);
  EXPECT_EQ(2U, program.write_cursors()[1].key_term_count);
  EXPECT_TRUE(program.write_cursors()[1].unique);
  ASSERT_EQ(3U, program.write_cursors()[1].index_columns.size());
  EXPECT_EQ(BytecodeSortOrder::Descending, program.write_cursors()[1].index_columns[0].order);

  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::ApplyAffinity)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(kinds, InstructionKind::RealStorageAffinity)));
  const auto create_root = std::ranges::find(kinds, InstructionKind::CreateIndexRoot);
  const auto schema_insert = std::ranges::find(kinds, InstructionKind::InsertTable);
  const auto index_insert = std::ranges::find(kinds, InstructionKind::InsertSorterIndex);
  const auto cookie = std::ranges::find(kinds, InstructionKind::IncrementSchemaCookie);
  ASSERT_NE(kinds.end(), create_root);
  ASSERT_NE(kinds.end(), schema_insert);
  ASSERT_NE(kinds.end(), index_insert);
  ASSERT_NE(kinds.end(), cookie);
  EXPECT_LT(create_root, schema_insert);
  EXPECT_LT(schema_insert, index_insert);
  EXPECT_LT(index_insert, cookie);

  const CatalogSnapshotPtr indexed = IndexedMutationCatalog();
  const BytecodeProgram no_op = LowerMutationOrThrow(
      "CREATE INDEX IF NOT EXISTS items_name ON Items(no_such_column)", indexed);
  EXPECT_EQ(ProgramStatementKind::CreateIndex, no_op.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, no_op.rollback_mode());
  EXPECT_EQ(ProgramTransactionAccess::Read, no_op.transaction_access());
  EXPECT_FALSE(no_op.read_only());
  EXPECT_TRUE(no_op.requires_database_snapshot());
  EXPECT_EQ(MutationResultMetadata{}, no_op.mutation_result());
  EXPECT_EQ(ProgramWriteEffects{}, no_op.write_effects());
  EXPECT_FALSE(no_op.uses_statement_journal());
  EXPECT_EQ(indexed->version().schema_cookie, no_op.schema_version().schema_cookie);
  EXPECT_EQ(indexed->version().generation, no_op.schema_version().generation);
  EXPECT_EQ(0U, no_op.register_count());
  EXPECT_TRUE(no_op.cursors().empty());
  EXPECT_TRUE(no_op.write_cursors().empty());
  EXPECT_TRUE(no_op.sorters().empty());
  EXPECT_EQ((std::vector{InstructionKind::Halt}), InstructionKinds(no_op));
}

TEST(CreateIndexLowering, PopulatesPhysicalRecordsAndRollsBackUniqueFailure) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const BytecodeProgram create = LowerMutationOrThrow(
      "CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)", catalog);
  const auto insert_row = [&](test::WritePagerFixedVfs& vfs, std::int64_t rowid, SqlValue name,
                              std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        std::move(name),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };

  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 2, SqlValue::Text("beta"), 8)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 3, SqlValue{}, 9)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 4, SqlValue{}, 9)).changes);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);

  const auto schema_rows = ReadMutationRows(vfs, PageNumber{1});
  ASSERT_EQ(1U, schema_rows.size());
  ASSERT_EQ(5U, schema_rows[0].second.size());
  EXPECT_EQ("index", TextBytes(schema_rows[0].second[0]));
  EXPECT_EQ("items_name_score", TextBytes(schema_rows[0].second[1]));
  EXPECT_EQ("Items", TextBytes(schema_rows[0].second[2]));
  EXPECT_EQ(4, schema_rows[0].second[3].integer_value());
  EXPECT_EQ("CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)",
            TextBytes(schema_rows[0].second[4]));

  const std::array<IndexColumnOrder, 3> columns{
      IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto index_rows = ReadIndexRows(vfs, PageNumber{4}, columns);
  ASSERT_EQ(4U, index_rows.size());
  EXPECT_EQ("beta", TextBytes(index_rows[0][0]));
  EXPECT_EQ(8, index_rows[0][1].integer_value());
  EXPECT_EQ(2, index_rows[0][2].integer_value());
  EXPECT_EQ("alpha", TextBytes(index_rows[1][0]));
  EXPECT_EQ(7, index_rows[1][1].integer_value());
  EXPECT_EQ(1, index_rows[1][2].integer_value());
  EXPECT_EQ(SqlValueType::Null, index_rows[2][0].type());
  EXPECT_EQ(3, index_rows[2][2].integer_value());
  EXPECT_EQ(SqlValueType::Null, index_rows[3][0].type());
  EXPECT_EQ(4, index_rows[3][2].integer_value());

  {
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    ASSERT_NE(nullptr, pager->header());
    EXPECT_EQ(1U, pager->header()->schema_cookie());
    RequireStatus(pager->EndRead());
  }

  test::WritePagerFixedVfs conflict_vfs{false};
  InitializeMutationDatabase(conflict_vfs);
  EXPECT_EQ(1U, TakeValue(insert_row(conflict_vfs, 1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(conflict_vfs, 2, SqlValue::Text("ALPHA"), 7)).changes);
  const Result<MutationOutcome> conflict = ExecuteMutationProgram(create, conflict_vfs);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, conflict.error().code());
  EXPECT_TRUE(ReadMutationRows(conflict_vfs, PageNumber{1}).empty());

  const BytecodeProgram nonunique = LowerMutationOrThrow(
      "CREATE INDEX items_name_score_nonunique "
      "ON Items(Name COLLATE NOCASE DESC,Score)",
      catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(nonunique, conflict_vfs)).changes);
  const auto restored_schema = ReadMutationRows(conflict_vfs, PageNumber{1});
  ASSERT_EQ(1U, restored_schema.size());
  EXPECT_EQ(4, restored_schema[0].second[3].integer_value());

  test::WritePagerFixedVfs empty_vfs{false};
  InitializeMutationDatabase(empty_vfs);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(nonunique, empty_vfs)).changes);
  EXPECT_TRUE(ReadIndexRows(empty_vfs, PageNumber{4}, columns).empty());
}

TEST(CreateIndexLowering, PreservesRawRealStorageAcrossMixedWriteHistory) {
  const CatalogSnapshotPtr initial_catalog = CreateIndexCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram initial_insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", initial_catalog);
  const auto insert_initial = [&](std::int64_t rowid, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    return ExecuteMutationProgram(initial_insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(insert_initial(1, "compact", SqlValue::Integer(42))).changes);
  EXPECT_EQ(
      1U,
      TakeValue(insert_initial(2, "wide", SqlValue::Integer(INT64_C(9007199254740993)))).changes);

  const BytecodeProgram create =
      LowerMutationOrThrow("CREATE INDEX items_score ON Items(Score)", initial_catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(2U, table_rows.size());
  ExpectInteger(table_rows[0].second[2], 42);
  ExpectReal(table_rows[1].second[2], 9007199254740992.0);
  auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(2U, score_rows.size());
  ExpectInteger(score_rows[0][0], 42);
  ExpectReal(score_rows[1][0], 9007199254740992.0);

  const CatalogSnapshotPtr indexed_catalog = ScoreIndexedMutationCatalog();
  const BytecodeProgram indexed_insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", indexed_catalog);
  const auto insert_indexed = [&](std::int64_t rowid, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    return ExecuteMutationProgram(indexed_insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(insert_indexed(3, "post-index", SqlValue::Integer(43))).changes);
  EXPECT_EQ(1U, TakeValue(insert_indexed(4, "negative-zero", SqlValue::Real(-0.0))).changes);

  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, table_rows.size());
  ExpectReal(table_rows[2].second[2], 43.0);
  ExpectReal(table_rows[3].second[2], 0.0);
  ASSERT_TRUE(table_rows[3].second[2].real_value().has_value());
  EXPECT_FALSE(std::signbit(*table_rows[3].second[2].real_value()));
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(4U, score_rows.size());
  ExpectReal(score_rows[0][0], 0.0);
  ASSERT_TRUE(score_rows[0][0].real_value().has_value());
  EXPECT_FALSE(std::signbit(*score_rows[0][0].real_value()));
  ExpectInteger(score_rows[1][0], 42);
  ExpectReal(score_rows[2][0], 43.0);
  ExpectReal(score_rows[3][0], 9007199254740992.0);

  const BytecodeProgram unaffected =
      LowerMutationOrThrow("UPDATE Items SET Name='renamed' WHERE id=1", indexed_catalog);
  const std::vector<InstructionKind> unaffected_kinds = InstructionKinds(unaffected);
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(unaffected, vfs)).changes);
  table_rows = ReadMutationRows(vfs);
  ExpectInteger(table_rows[0].second[2], 42);

  const BytecodeProgram delete_program =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=1", indexed_catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(delete_program, vfs)).changes);
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 0.0);
  ExpectReal(score_rows[1][0], 43.0);
  ExpectReal(score_rows[2][0], 9007199254740992.0);

  const BytecodeProgram affected =
      LowerMutationOrThrow("UPDATE Items SET Score=44 WHERE id=2", indexed_catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(affected, vfs)).changes);
  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, table_rows.size());
  ExpectReal(table_rows[0].second[2], 44.0);
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 0.0);
  ExpectReal(score_rows[1][0], 43.0);
  ExpectReal(score_rows[2][0], 44.0);
}

TEST(CreateIndexLowering, NormalizesOnlySynthesizedRealDefaults) {
  {
    const CatalogSnapshotPtr catalog = MissingRealCreateIndexCatalog("42", SqlValue::Integer(42));
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array missing_fields{SqlValue{}};
    const std::array physical_fields{SqlValue{}, SqlValue::Real(42.0)};
    InsertRawMutationRow(vfs, 1, missing_fields);
    InsertRawMutationRow(vfs, 2, physical_fields);

    const BytecodeProgram create =
        LowerMutationOrThrow("CREATE INDEX items_score ON Items(Score)", catalog);
    EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
    const std::array<IndexColumnOrder, 2> score_columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    const auto rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
    ASSERT_EQ(2U, rows.size());
    ExpectInteger(rows[0][0], 42);
    EXPECT_EQ(1, rows[0][1].integer_value());
    ExpectReal(rows[1][0], 42.0);
    EXPECT_EQ(2, rows[1][1].integer_value());
  }

  struct Case {
    std::string_view default_sql;
    SqlValue missing_value;
    bool expect_integer;
    double expected_real;
  };
  std::vector<Case> cases;
  cases.push_back(Case{
      .default_sql = "-0.0",
      .missing_value = SqlValue::Real(-0.0),
      .expect_integer = true,
      .expected_real = 0.0,
  });
  cases.push_back(Case{
      .default_sql = "9007199254740993",
      .missing_value = SqlValue::Integer(INT64_C(9007199254740993)),
      .expect_integer = false,
      .expected_real = 9007199254740992.0,
  });
  for (Case& test_case : cases) {
    SCOPED_TRACE(test_case.default_sql);
    const CatalogSnapshotPtr catalog =
        MissingRealCreateIndexCatalog(test_case.default_sql, std::move(test_case.missing_value));
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array fields{SqlValue{}};
    InsertRawMutationRow(vfs, 1, fields);
    const BytecodeProgram create =
        LowerMutationOrThrow("CREATE INDEX items_score ON Items(Score)", catalog);
    EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
    const std::array<IndexColumnOrder, 2> score_columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    const auto rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
    ASSERT_EQ(1U, rows.size());
    if (test_case.expect_integer) {
      ExpectInteger(rows[0][0], 0);
    } else {
      ExpectReal(rows[0][0], test_case.expected_real);
    }
  }
}

TEST(CreateIndexLowering, PreservesTableScanAcrossIndexPageSplits) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  for (std::int64_t index = 0; index < 96; ++index) {
    const std::array parameters{
        SqlValue::Integer(index + 1),
        SqlValue::Text("name-" + std::to_string(196 - index)),
        SqlValue::Integer(index),
    };
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, parameters)).changes);
  }

  const BytecodeProgram create =
      LowerMutationOrThrow("CREATE INDEX items_name ON Items(Name)", catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto schema_rows = ReadMutationRows(vfs, PageNumber{1});
  ASSERT_EQ(1U, schema_rows.size());
  const std::optional<std::int64_t> root_page = schema_rows[0].second[3].integer_value();
  ASSERT_TRUE(root_page.has_value());
  ASSERT_GT(*root_page, 0);
  const auto rows = ReadIndexRows(vfs, PageNumber{static_cast<std::uint32_t>(*root_page)}, columns);
  ASSERT_EQ(96U, rows.size());
  EXPECT_EQ("name-101", TextBytes(rows.front()[0]));
  EXPECT_EQ("name-196", TextBytes(rows.back()[0]));
  for (std::size_t index = 1; index < rows.size(); ++index) {
    EXPECT_LT(TextBytes(rows[index - 1U][0]), TextBytes(rows[index][0]));
  }
}

TEST(CreateIndexLowering, PopulatesIntegerPrimaryKeyTermsFromRowids) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  for (const std::int64_t rowid : std::array<std::int64_t, 3>{1, 3, 2}) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text("row"),
        SqlValue::Integer(rowid),
    };
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, parameters)).changes);
  }

  const BytecodeProgram create =
      LowerMutationOrThrow("CREATE INDEX items_id ON Items(id DESC)", catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto rows = ReadIndexRows(vfs, PageNumber{4}, columns);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[0][1].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(2, rows[1][1].integer_value());
  EXPECT_EQ(1, rows[2][0].integer_value());
  EXPECT_EQ(1, rows[2][1].integer_value());
}

TEST(CreateIndexLowering, RetainsResourceLimitsAndMoveSafety) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  PhysicalMutationPlan plan =
      OptimizeMutationOrThrow("CREATE INDEX items_name ON Items(Name)", catalog);

  ProgramLimits limits;
  limits.maximum_cursors = 2;
  LowerPlanResult limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::CursorLimitExceeded, program_error->code);

  const PhysicalMutationPlan moved = std::move(plan);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  LowerPlanResult invalid = LowerPlan(plan);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InvalidInput, invalid.error().code);
  EXPECT_TRUE(LowerPlan(moved).has_value());
}

TEST(ReadLowering, SeparatesRangeEndFromPositionedLimitCompletion) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  const auto expect_separate = [&](std::string_view sql) {
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    std::vector<InstructionAddress> range_targets;
    std::vector<InstructionAddress> limit_targets;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* range = std::get_if<CheckIndexRangeInstruction>(&instruction);
          range != nullptr) {
        range_targets.push_back(range->end_target);
      }
      if (const auto* jump = std::get_if<JumpIfInstruction>(&instruction);
          jump != nullptr && jump->condition == JumpCondition::IfFalse) {
        limit_targets.push_back(jump->target);
      }
    }
    ASSERT_FALSE(range_targets.empty());
    ASSERT_FALSE(limit_targets.empty());
    EXPECT_EQ(0U,
              static_cast<std::size_t>(std::ranges::count(limit_targets, range_targets.back())));
  };

  expect_separate("SELECT Score FROM Items WHERE Score>=1 AND Score<5 LIMIT 2");
  expect_separate("SELECT Name FROM Items WHERE Score>=1 AND Score<5 LIMIT 2");
}

TEST(AnalyzeLowering, CreatesStat1AndComputesIndexPrefixes) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  const BytecodeProgram program = LowerMutationOrThrow("ANALYZE items_name", catalog);
  EXPECT_EQ(ProgramStatementKind::Analyze, program.statement_kind());
  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CreateTableRoot), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::ClearStat1), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::ComputeIndexStat1), kinds.end());

  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto insert_row = [&](std::int64_t rowid, SqlValue name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        std::move(name),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(insert_row(1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(2, SqlValue::Text("beta"), 8)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(3, SqlValue{}, 9)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(4, SqlValue{}, 10)).changes);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(program, vfs)).changes);

  const auto schema_rows = ReadMutationRows(vfs, PageNumber{1});
  ASSERT_EQ(1U, schema_rows.size());
  EXPECT_EQ("sqlite_stat1", TextBytes(schema_rows[0].second[1]));
  EXPECT_EQ(6, schema_rows[0].second[3].integer_value());
  EXPECT_EQ("CREATE TABLE sqlite_stat1(tbl,idx,stat)", TextBytes(schema_rows[0].second[4]));
  const auto stat_rows = ReadMutationRows(vfs, PageNumber{6});
  ASSERT_EQ(1U, stat_rows.size());
  EXPECT_EQ("Items", TextBytes(stat_rows[0].second[0]));
  EXPECT_EQ("items_name", TextBytes(stat_rows[0].second[1]));
  EXPECT_EQ("4 2", TextBytes(stat_rows[0].second[2]));
}

TEST(AnalyzeLowering, PropagatesNativeIndexDistinctnessPolicies) {
  struct Case {
    std::string_view sql;
    bool not_null;
    Stat1IndexPolicy policy;
  };
  for (const Case& test : {
           Case{"ANALYZE items_name", false, Stat1IndexPolicy::UniqueNullable},
           Case{"ANALYZE items_name", true, Stat1IndexPolicy::UniqueNotNull},
           Case{"ANALYZE items_score", false, Stat1IndexPolicy::Ordinary},
       }) {
    const BytecodeProgram program =
        LowerMutationOrThrow(test.sql, IndexedMutationCatalog(test.not_null));
    bool found = false;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* compute = std::get_if<ComputeIndexStat1Instruction>(&instruction);
          compute != nullptr) {
        found = true;
        EXPECT_EQ(test.policy, compute->policy);
      }
    }
    EXPECT_TRUE(found);
  }
}

TEST(ReadLowering, EmitsStableCanonicalAccessPathShapes) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BytecodeProgram empty = LowerOrThrow("SELECT name FROM items WHERE 0", catalog);
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::LoadConstant,
                InstructionKind::JumpIf,
                InstructionKind::OpenRead,
                InstructionKind::Rewind,
                InstructionKind::ReadField,
                InstructionKind::ResultRow,
                InstructionKind::Next,
                InstructionKind::Halt,
                InstructionKind::Halt,
            }),
            InstructionKinds(empty));

  const BytecodeProgram scan = LowerOrThrow("SELECT name FROM items", catalog);
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::OpenRead,
                InstructionKind::Rewind,
                InstructionKind::ReadField,
                InstructionKind::ResultRow,
                InstructionKind::Next,
                InstructionKind::Halt,
            }),
            InstructionKinds(scan));

  const BytecodeProgram lookup = LowerOrThrow("SELECT name FROM items WHERE rowid=2", catalog);
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::OpenRead,
                InstructionKind::LoadConstant,
                InstructionKind::SeekRowId,
                InstructionKind::ReadField,
                InstructionKind::ResultRow,
                InstructionKind::Halt,
                InstructionKind::Halt,
            }),
            InstructionKinds(lookup));
}

TEST(ReadLowering, RetainsExactProgramLimitFailuresAndRejectsMovedFromPlans) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  PhysicalPlan plan = OptimizeOrThrow("SELECT 1", catalog);

  ProgramLimits limits;
  limits.maximum_instructions = 2;
  LowerPlanResult limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::InstructionLimitExceeded, program_error->code);

  const PhysicalPlan moved = std::move(plan);
  // NOLINTNEXTLINE(bugprone-use-after-move)
  ASSERT_FALSE(LowerPlan(plan).has_value());
  EXPECT_TRUE(LowerPlan(moved).has_value());
}

TEST(ReadLowering, PreservesNestedProgramResourceLimitCodes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const auto expect_limit = [&](std::string_view sql, ProgramLimits limits,
                                ProgramErrorCode expected) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    LowerPlanResult lowered = LowerPlan(plan, limits);
    ASSERT_FALSE(lowered.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, lowered.error().code);
    const auto* program_error = lowered.error().program_error();
    ASSERT_NE(nullptr, program_error);
    EXPECT_EQ(expected, program_error->code);
  };

  ProgramLimits register_limit;
  register_limit.maximum_registers = 0;
  expect_limit("SELECT 1", register_limit, ProgramErrorCode::RegisterLimitExceeded);

  ProgramLimits parameter_limit;
  parameter_limit.maximum_parameters = 0;
  expect_limit("SELECT ?1", parameter_limit, ProgramErrorCode::ParameterLimitExceeded);

  ProgramLimits constant_limit;
  constant_limit.maximum_constants = 0;
  expect_limit("SELECT 1", constant_limit, ProgramErrorCode::ConstantLimitExceeded);

  ProgramLimits symbol_limit;
  symbol_limit.maximum_symbols = 0;
  expect_limit("SELECT name FROM items", symbol_limit, ProgramErrorCode::SymbolLimitExceeded);

  ProgramLimits cursor_limit;
  cursor_limit.maximum_cursors = 0;
  expect_limit("SELECT name FROM items", cursor_limit, ProgramErrorCode::CursorLimitExceeded);

  ProgramLimits sorter_limit;
  sorter_limit.maximum_sorters = 0;
  expect_limit("SELECT name FROM items ORDER BY name", sorter_limit,
               ProgramErrorCode::SorterLimitExceeded);

  ProgramLimits top_n_limit;
  top_n_limit.maximum_top_ns = 0;
  expect_limit("SELECT name FROM items ORDER BY name LIMIT 1", top_n_limit,
               ProgramErrorCode::TopNLimitExceeded);

  ProgramLimits relation_limit;
  relation_limit.maximum_relations = 0;
  expect_limit("SELECT DISTINCT name FROM items", relation_limit,
               ProgramErrorCode::RelationLimitExceeded);

  ProgramLimits result_limit;
  result_limit.maximum_result_columns = 0;
  expect_limit("SELECT 1", result_limit, ProgramErrorCode::ResultColumnLimitExceeded);

  ProgramLimits label_limit;
  label_limit.maximum_labels = 0;
  expect_limit("SELECT 1", label_limit, ProgramErrorCode::LabelLimitExceeded);

  ProgramLimits owned_bytes_limit;
  owned_bytes_limit.maximum_owned_bytes = 0;
  expect_limit("SELECT 1", owned_bytes_limit, ProgramErrorCode::OwnedBytesLimitExceeded);

  ProgramLimits analysis_limit;
  analysis_limit.maximum_analysis_words = 0;
  expect_limit("SELECT 1", analysis_limit, ProgramErrorCode::AnalysisLimitExceeded);

  ProgramLimits analysis_work_limit;
  analysis_work_limit.maximum_analysis_edge_words = 0;
  expect_limit("SELECT 1", analysis_work_limit, ProgramErrorCode::AnalysisWorkLimitExceeded);
}

TEST(ReadLowering, LowersCursorDescriptorsAndSourceOrdering) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog = TakeValue(LoadCatalog(*pager_database));

  const BytecodeProgram table = LowerOrThrow("SELECT id, name, score FROM items", catalog);
  EXPECT_TRUE(table.requires_database_snapshot());
  ASSERT_EQ(1U, table.cursors().size());
  EXPECT_EQ(CursorStorageKind::RowIdTable, table.cursors()[0].storage);
  ASSERT_EQ(4U, table.cursors()[0].fields.size());
  EXPECT_EQ(CursorFieldSourceKind::RowId, table.cursors()[0].fields[0].kind);
  EXPECT_EQ(CursorFieldSourceKind::RecordField, table.cursors()[0].fields[2].kind);
  const std::vector<InstructionKind> table_kinds = InstructionKinds(table);
  EXPECT_NE(std::ranges::find(table_kinds, InstructionKind::RealAffinity), table_kinds.end());

  const BytecodeProgram without_rowid = LowerOrThrow("SELECT a, b, c, payload FROM wr", catalog);
  ASSERT_EQ(1U, without_rowid.cursors().size());
  const ReadCursorDescriptor& descriptor = without_rowid.cursors()[0];
  EXPECT_EQ(CursorStorageKind::Index, descriptor.storage);
  EXPECT_EQ(4U, descriptor.record_field_count);
  ASSERT_EQ(4U, descriptor.index_columns.size());
  ASSERT_EQ(4U, descriptor.fields.size());
  for (std::uint32_t index = 0; index < 4U; ++index) {
    EXPECT_EQ(index, descriptor.fields[index].record_field);
  }

  const CustomEnvironment custom;
  const BytecodeProgram lookup = LowerOrThrow(
      "SELECT name FROM items "
      "WHERE stable_guard(?)=1 AND rowid=volatile_key()",
      catalog, custom.Binder());
  std::optional<std::size_t> guard_call;
  std::optional<std::size_t> open;
  std::optional<std::size_t> key_call;
  std::optional<std::size_t> seek;
  for (std::size_t index = 0; index < lookup.instructions().size(); ++index) {
    const Instruction& instruction = lookup.instructions()[index];
    if (const auto* call = std::get_if<CallScalarInstruction>(&instruction); call != nullptr) {
      if (lookup.symbol(call->function) == "stable_guard") {
        guard_call = index;
      } else if (lookup.symbol(call->function) == "volatile_key") {
        key_call = index;
      }
    } else if (std::holds_alternative<OpenReadCursorInstruction>(instruction)) {
      open = index;
    } else if (std::holds_alternative<SeekRowIdInstruction>(instruction)) {
      seek = index;
    }
  }
  ASSERT_TRUE(guard_call.has_value());
  ASSERT_TRUE(open.has_value());
  ASSERT_TRUE(key_call.has_value());
  ASSERT_TRUE(seek.has_value());
  EXPECT_LT(*guard_call, *open);
  EXPECT_LT(*open, *key_call);
  EXPECT_LT(*key_call, *seek);
}

TEST(ReadLowering, MarksTableDependentEmptyPlansButNotConstantRowsAsSnapshotRequired) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BytecodeProgram constant = LowerOrThrow("SELECT 1", catalog);
  const BytecodeProgram empty = LowerOrThrow("SELECT name FROM items WHERE 0", catalog);

  EXPECT_FALSE(constant.requires_database_snapshot());
  EXPECT_TRUE(empty.requires_database_snapshot());
  EXPECT_EQ(1U, empty.cursors().size());
}

TEST(ReadLowering, ExecutesScansLookupsLimitsAndRealAffinity) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 73}));

  const BytecodeProgram scan = LowerOrThrow("SELECT id, name, score FROM items", catalog);
  const auto rows = ExecuteRows(scan, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("alpha", TextBytes(rows[0][1]));
  EXPECT_EQ(1.5, rows[0][2].real_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3.0, rows[1][2].real_value());
  EXPECT_EQ(SqlValueType::Null, rows[2][2].type());

  const BytecodeProgram lookup = LowerOrThrow("SELECT name FROM items WHERE rowid=2", catalog);
  const auto lookup_rows = ExecuteRows(lookup, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, lookup_rows.size());
  EXPECT_EQ("beta", TextBytes(lookup_rows[0][0]));

  const BytecodeProgram limited =
      LowerOrThrow("SELECT name FROM items LIMIT ?1 OFFSET ?2", catalog);
  Vm limited_vm = TakeValue(Vm::Create(limited, VmEnvironment::Core()));
  RequireStatus(limited_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const SqlValue one = SqlValue::Integer(1);
  RequireStatus(limited_vm.Bind(ParameterId{0}, one));
  RequireStatus(limited_vm.Bind(ParameterId{1}, one));
  ASSERT_EQ(VmStep::Row, TakeValue(limited_vm.Step()));
  EXPECT_EQ("beta", TextBytes(limited_vm.row()[0]));
  EXPECT_EQ(VmStep::Done, TakeValue(limited_vm.Step()));

  const BytecodeProgram negative =
      LowerOrThrow("SELECT name FROM items LIMIT -1 OFFSET -2", catalog);
  const auto negative_rows = ExecuteRows(negative, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, negative_rows.size());
  EXPECT_EQ("alpha", TextBytes(negative_rows[0][0]));

  const BytecodeProgram without_rowid = LowerOrThrow("SELECT a, b, c, payload FROM wr", catalog);
  const auto wr_rows = ExecuteRows(without_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, wr_rows.size());
  EXPECT_EQ("right", TextBytes(wr_rows[0][0]));
  EXPECT_EQ(2, wr_rows[0][1].integer_value());
  EXPECT_EQ("second", TextBytes(wr_rows[0][2]));
  EXPECT_EQ("left", TextBytes(wr_rows[1][0]));
}

TEST(ReadLowering, LowersAndExecutesIndexRanges) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 97}));

  const BytecodeProgram equality =
      LowerOrThrow("SELECT id, score FROM items WHERE category='category-000a'", catalog);
  ASSERT_EQ(1U, equality.cursors().size());
  const ReadCursorDescriptor& equality_cursor = equality.cursors()[0];
  EXPECT_EQ(CursorStorageKind::Index, equality_cursor.storage);
  const IndexId category_index =
      TakeOptional(catalog->FindIndex("items_category_score"), "missing category index");
  EXPECT_EQ(catalog->index(category_index).root_page.value, equality_cursor.root_page.value());
  EXPECT_EQ(3U, equality_cursor.record_field_count);
  ASSERT_EQ(3U, equality_cursor.fields.size());
  ASSERT_EQ(3U, equality_cursor.index_columns.size());
  const std::vector<InstructionKind> equality_kinds = InstructionKinds(equality);
  EXPECT_NE(std::ranges::find(equality_kinds, InstructionKind::ApplyAffinity),
            equality_kinds.end());
  EXPECT_NE(std::ranges::find(equality_kinds, InstructionKind::SeekIndex), equality_kinds.end());
  EXPECT_NE(std::ranges::find(equality_kinds, InstructionKind::CheckIndexRange),
            equality_kinds.end());

  const auto equality_rows = ExecuteRows(equality, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, equality_rows.size());
  EXPECT_EQ(10, equality_rows[0][0].integer_value());
  EXPECT_EQ(10, equality_rows[0][1].integer_value());

  const BytecodeProgram is_equality =
      LowerOrThrow("SELECT id, score FROM items WHERE category IS 'category-000a'", catalog);
  const auto is_rows = ExecuteRows(is_equality, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, is_rows.size());
  EXPECT_EQ(10, is_rows[0][0].integer_value());

  const BytecodeProgram is_null =
      LowerOrThrow("SELECT id FROM items WHERE category IS NULL", catalog);
  EXPECT_TRUE(ExecuteRows(is_null, *pager_database, catalog->version().generation).empty());

  const BytecodeProgram range = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE category>='category-000a' AND category<'category-000e'",
      catalog);
  const auto range_rows = ExecuteRows(range, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, range_rows.size());
  for (std::size_t index = 0; index < range_rows.size(); ++index) {
    const auto expected = static_cast<std::int64_t>(index) + 10;
    EXPECT_EQ(expected, range_rows[index][0].integer_value());
    EXPECT_EQ(expected, range_rows[index][1].integer_value());
  }

  const BytecodeProgram reordered =
      LowerOrThrow("SELECT id FROM items WHERE score=?2 AND category=?1", catalog);
  std::vector<std::uint32_t> key_parameter_order;
  for (const Instruction& instruction : reordered.instructions()) {
    if (std::holds_alternative<OpenReadCursorInstruction>(instruction)) {
      break;
    }
    if (const auto* parameter = std::get_if<LoadParameterInstruction>(&instruction);
        parameter != nullptr) {
      key_parameter_order.push_back(parameter->parameter.value());
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{0, 1}), key_parameter_order);
  const auto reordered_seek = std::ranges::find_if(
      reordered.instructions(),
      [](const Instruction& value) { return std::holds_alternative<SeekIndexInstruction>(value); });
  ASSERT_NE(reordered.instructions().end(), reordered_seek);
  EXPECT_EQ(2U, std::get<SeekIndexInstruction>(*reordered_seek).key_count);

  const BytecodeProgram descending =
      LowerOrThrow("SELECT id, score FROM items WHERE score>=250 AND score<252", catalog);
  const auto seek = std::ranges::find_if(descending.instructions(), [](const Instruction& value) {
    return std::holds_alternative<SeekIndexInstruction>(value);
  });
  ASSERT_NE(descending.instructions().end(), seek);
  EXPECT_EQ(IndexSeekMode::Greater, std::get<SeekIndexInstruction>(*seek).mode);
  const auto end = std::ranges::find_if(descending.instructions(), [](const Instruction& value) {
    return std::holds_alternative<CheckIndexRangeInstruction>(value);
  });
  ASSERT_NE(descending.instructions().end(), end);
  EXPECT_EQ(IndexRangeEndMode::Inclusive, std::get<CheckIndexRangeInstruction>(*end).mode);

  const auto descending_rows =
      ExecuteRows(descending, *pager_database, catalog->version().generation);
  ASSERT_EQ(32U, descending_rows.size());
  EXPECT_EQ(251, descending_rows.front()[1].integer_value());
  EXPECT_EQ(251, descending_rows[15][1].integer_value());
  EXPECT_EQ(250, descending_rows[16][1].integer_value());
  EXPECT_EQ(250, descending_rows.back()[1].integer_value());

  const BytecodeProgram reversed =
      LowerOrThrow("SELECT id, score FROM items WHERE 249<score AND 251>=score", catalog);
  const auto reversed_rows = ExecuteRows(reversed, *pager_database, catalog->version().generation);
  ASSERT_EQ(32U, reversed_rows.size());
  EXPECT_EQ(251, reversed_rows.front()[1].integer_value());
  EXPECT_EQ(250, reversed_rows.back()[1].integer_value());

  const BytecodeProgram affinity = LowerOrThrow("SELECT id FROM items WHERE score='250'", catalog);
  const auto affinity_rows = ExecuteRows(affinity, *pager_database, catalog->version().generation);
  ASSERT_EQ(16U, affinity_rows.size());
  EXPECT_EQ(250, affinity_rows.front()[0].integer_value());

  const BytecodeProgram residual =
      LowerOrThrow("SELECT id FROM items WHERE flag=0 AND id>10", catalog);
  const auto residual_rows = ExecuteRows(residual, *pager_database, catalog->version().generation);
  ASSERT_EQ(2043U, residual_rows.size());
  EXPECT_EQ(12, residual_rows.front()[0].integer_value());
  EXPECT_EQ(4096, residual_rows.back()[0].integer_value());

  const BytecodeProgram limited =
      LowerOrThrow("SELECT id FROM items WHERE flag=0 LIMIT 2 OFFSET 1", catalog);
  const auto limited_rows = ExecuteRows(limited, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, limited_rows.size());
  EXPECT_EQ(4, limited_rows[0][0].integer_value());
  EXPECT_EQ(6, limited_rows[1][0].integer_value());

  const BytecodeProgram hidden_rowid =
      LowerOrThrow("SELECT rowid FROM items WHERE flag=0 LIMIT 2", catalog);
  const auto hidden_rowid_rows =
      ExecuteRows(hidden_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, hidden_rowid_rows.size());
  EXPECT_EQ(2, hidden_rowid_rows[0][0].integer_value());
  EXPECT_EQ(4, hidden_rowid_rows[1][0].integer_value());

  const BytecodeProgram full = LowerOrThrow("SELECT id, score FROM items LIMIT 3", catalog);
  const auto full_rows = ExecuteRows(full, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, full_rows.size());
  EXPECT_EQ(255, full_rows[0][0].integer_value());
  EXPECT_EQ(255, full_rows[0][1].integer_value());
  EXPECT_EQ(511, full_rows[1][0].integer_value());
  EXPECT_EQ(767, full_rows[2][0].integer_value());

  const BytecodeProgram nullable = LowerOrThrow("SELECT id FROM items WHERE category=?1", catalog);
  Vm null_vm = TakeValue(Vm::Create(nullable, VmEnvironment::Core()));
  RequireStatus(null_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  RequireStatus(null_vm.Bind(ParameterId{0}, SqlValue{}));
  EXPECT_EQ(VmStep::Done, TakeValue(null_vm.Step()));

  const BytecodeProgram missing =
      LowerOrThrow("SELECT id FROM items WHERE category='missing'", catalog);
  EXPECT_TRUE(ExecuteRows(missing, *pager_database, catalog->version().generation).empty());

  const BytecodeProgram noncovering =
      LowerOrThrow("SELECT payload FROM items WHERE category='category-000a'", catalog);
  ASSERT_EQ(2U, noncovering.cursors().size());
  EXPECT_EQ(CursorStorageKind::Index, noncovering.cursors()[0].storage);
  EXPECT_EQ(CursorStorageKind::RowIdTable, noncovering.cursors()[1].storage);
  const std::vector<InstructionKind> noncovering_kinds = InstructionKinds(noncovering);
  EXPECT_EQ(2U, static_cast<std::size_t>(
                    std::ranges::count(noncovering_kinds, InstructionKind::OpenRead)));
  EXPECT_NE(std::ranges::find(noncovering_kinds, InstructionKind::ReadField),
            noncovering_kinds.end());
  EXPECT_NE(std::ranges::find(noncovering_kinds, InstructionKind::SeekTableRowId),
            noncovering_kinds.end());
  const auto noncovering_rows =
      ExecuteRows(noncovering, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, noncovering_rows.size());
  EXPECT_EQ(128U, BlobBytes(noncovering_rows[0][0]).size());

  const BytecodeProgram noncovering_range = LowerOrThrow(
      "SELECT payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e'",
      catalog);
  const auto noncovering_range_rows =
      ExecuteRows(noncovering_range, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, noncovering_range_rows.size());
  for (const auto& row : noncovering_range_rows) {
    EXPECT_EQ(128U, BlobBytes(row[0]).size());
  }

  const BytecodeProgram upper_only =
      LowerOrThrow("SELECT payload FROM items WHERE category<'category-0003'", catalog);
  EXPECT_EQ(2U, ExecuteRows(upper_only, *pager_database, catalog->version().generation).size());

  const BytecodeProgram descending_noncovering =
      LowerOrThrow("SELECT payload FROM items WHERE score>=250", catalog);
  EXPECT_EQ(
      96U,
      ExecuteRows(descending_noncovering, *pager_database, catalog->version().generation).size());

  const BytecodeProgram noncovering_residual = LowerOrThrow(
      "SELECT payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' AND flag=0",
      catalog);
  EXPECT_EQ(
      2U, ExecuteRows(noncovering_residual, *pager_database, catalog->version().generation).size());

  const BytecodeProgram noncovering_limit = LowerOrThrow(
      "SELECT payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' LIMIT 2 OFFSET 1",
      catalog);
  EXPECT_EQ(2U,
            ExecuteRows(noncovering_limit, *pager_database, catalog->version().generation).size());

  const BytecodeProgram unselective_noncovering =
      LowerOrThrow("SELECT payload FROM items WHERE flag=0", catalog);
  ASSERT_EQ(1U, unselective_noncovering.cursors().size());
  EXPECT_EQ(CursorStorageKind::RowIdTable, unselective_noncovering.cursors()[0].storage);

  const CustomEnvironment custom;
  callback_count = 0;
  const BytecodeProgram ordered_keys = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE score>=volatile_counter() AND score<volatile_counter()",
      catalog, custom.Binder());
  const auto ordered_rows =
      ExecuteRows(ordered_keys, *pager_database, catalog->version().generation, custom.Vm());
  EXPECT_EQ(2U, callback_count);
  EXPECT_TRUE(ordered_rows.empty());

  callback_count = 0;
  const BytecodeProgram reversed_keys = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE score>=volatile_counter() AND score<volatile_counter() ORDER BY score ASC",
      catalog, custom.Binder());
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const auto reversed_key_rows = ExecuteRows(
      reversed_keys, *pager_database, catalog->version().generation, custom.Vm(), &temporary);
  EXPECT_EQ(2U, callback_count);
  ASSERT_EQ(16U, reversed_key_rows.size());
  for (const auto& row : reversed_key_rows) {
    EXPECT_EQ(1, row[1].integer_value());
  }

  callback_count = 0;
  const BytecodeProgram zero_limit = LowerOrThrow(
      "SELECT id FROM items WHERE score=volatile_counter() LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero_limit, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram rejected_guard = LowerOrThrow(
      "SELECT id FROM items "
      "WHERE stable_guard(1)=0 AND score=volatile_counter()",
      catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(rejected_guard, *pager_database, catalog->version().generation, custom.Vm())
          .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST(ReadLowering, PreservesLazyExpressionsAndNoFromEffects) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 79}));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram guarded =
      LowerOrThrow("SELECT 1 WHERE volatile_counter() AND 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(guarded, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram lazy = LowerOrThrow(
      "SELECT 0 AND failing(), coalesce('ok', failing()), "
      "iif(0, failing(), 'chosen')",
      catalog, custom.Binder());
  const auto rows = ExecuteRows(lazy, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ("ok", TextBytes(rows[0][1]));
  EXPECT_EQ("chosen", TextBytes(rows[0][2]));
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero_limit =
      LowerOrThrow("SELECT 1 LIMIT 0 OFFSET failing()", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero_limit, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram barrier = LowerOrThrow("SELECT +0 AND failing()", catalog, custom.Binder());
  Vm barrier_vm = TakeValue(Vm::Create(barrier, custom.Vm()));
  RequireStatus(barrier_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto failed = barrier_vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram high_bit_hex =
      LowerOrThrow("SELECT 0xffffffffffffffff OR failing()", catalog, custom.Binder());
  Vm high_bit_hex_vm = TakeValue(Vm::Create(high_bit_hex, custom.Vm()));
  RequireStatus(high_bit_hex_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto high_bit_hex_failed = high_bit_hex_vm.Step();
  ASSERT_FALSE(high_bit_hex_failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, high_bit_hex_failed.error().code());
  EXPECT_EQ(1U, callback_count);
}

TEST(ReadLowering, ReportsStrictLimitTypeMismatchBeforeRowWork) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 83}));

  const BytecodeProgram program =
      LowerOrThrow("SELECT name FROM items LIMIT 'not-an-integer'", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto stepped = vm.Step();
  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, stepped.error().code());
  EXPECT_EQ("datatype mismatch", stepped.error().message());
}

TEST(ReadLowering, SubstitutesAlterDefaultsOnlyForPhysicallyMissingFields) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, AlterDefaultsFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 89}));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT id, existing, text_default, real_default, null_default, "
      "blob_default, negative_default FROM altered",
      catalog);
  ASSERT_EQ(1U, program.cursors().size());
  const ReadCursorDescriptor& descriptor = program.cursors()[0];
  ASSERT_EQ(7U, descriptor.fields.size());
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[2].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[3].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[4].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[5].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[6].missing_value_kind);

  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("old", TextBytes(rows[0][1]));
  EXPECT_EQ("legacy", TextBytes(rows[0][2]));
  EXPECT_EQ(7.0, rows[0][3].real_value());
  EXPECT_EQ(SqlValueType::Null, rows[0][4].type());
  const ByteView blob = BlobBytes(rows[0][5]);
  ASSERT_EQ(2U, blob.size());
  EXPECT_EQ(std::byte{0x01}, blob[0]);
  EXPECT_EQ(std::byte{0x02}, blob[1]);
  EXPECT_EQ(-5, rows[0][6].integer_value());

  EXPECT_EQ(2, rows[1][0].integer_value());
  for (std::size_t index = 2; index < rows[1].size(); ++index) {
    EXPECT_EQ(SqlValueType::Null, rows[1][index].type()) << index;
  }

  const BytecodeProgram without_rowid =
      LowerOrThrow("SELECT key, existing, added FROM wr", catalog);
  const auto wr_rows = ExecuteRows(without_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, wr_rows.size());
  EXPECT_EQ("new", TextBytes(wr_rows[0][0]));
  EXPECT_EQ(SqlValueType::Null, wr_rows[0][2].type());
  EXPECT_EQ("old", TextBytes(wr_rows[1][0]));
  EXPECT_EQ("wr-default", TextBytes(wr_rows[1][2]));
}

TEST_F(ReadLoweringAggregateIntegration, KeepsSharedValuesScratchPrivateAcrossOrderedAliases) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view values;
    std::array<std::int64_t, 3> expected;
  };
  for (const Case& test : {
           Case{"VALUES(deterministic_trace(7)),(8)", {2, 1, 3}},
           Case{"VALUES(1+6),(8)", {2, 1, 3}},
           Case{"VALUES(-(1+6)),(8)", {-7, -7, -7}},
           Case{"VALUES(7 IN (7,8)),(8)", {1, 1, 1}},
           Case{"VALUES(7 IN (7,8,9)),(8)", {1, 1, 1}},
           Case{"VALUES(iif(0,deterministic_failing(),7)),(8)", {2, 1, 3}},
           Case{"VALUES(deterministic_trace(7))", {2, 1, 3}},
       }) {
    SCOPED_TRACE(test.values);
    const std::string sql = "SELECT (" + std::string{test.values} +
                            " UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v";
    const auto rows = Execute(sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < test.expected.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, AccountsForPrivateExpressionRegisterGrowthAtItsLimit) {
  const CustomEnvironment environment;
  const auto plan = OptimizeOrThrow(
      "SELECT (VALUES(deterministic_trace(7)),(8) "
      "UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v",
      catalog(), environment.Binder());
  const auto baseline = LowerPlan(plan);
  ASSERT_TRUE(baseline.has_value());
  ASSERT_GT(baseline->register_count(), 0U);
  ProgramLimits limits;
  limits.maximum_registers = baseline->register_count();
  EXPECT_TRUE(LowerPlan(plan, limits).has_value());
  --limits.maximum_registers;
  const auto rejected = LowerPlan(plan, limits);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
  const auto* cause = rejected.error().program_error();
  ASSERT_NE(nullptr, cause);
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, cause->code);
}

TEST(PlanLowering, BoundsPrivateGlobalAggregateRangeExpressionHomes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (SELECT min(id) FROM Items WHERE id>?1 AND id<?2)",
           "SELECT (SELECT max(id) FROM Items WHERE id>?1 AND id<?2)",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    const auto baseline = LowerPlan(plan);
    ASSERT_TRUE(baseline.has_value());
    ASSERT_GT(baseline->register_count(), 0U);
    ProgramLimits limits;
    limits.maximum_registers = baseline->register_count();
    EXPECT_TRUE(LowerPlan(plan, limits).has_value());
    --limits.maximum_registers;
    const auto rejected = LowerPlan(plan, limits);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
    const auto* cause = rejected.error().program_error();
    ASSERT_NE(nullptr, cause);
    EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, cause->code);
  }
}

TEST_F(ReadLoweringAggregateIntegration, DoesNotCacheVolatileCapturedQueryBodies) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT o.id,(SELECT o.id+volatile_counter()) FROM Items o",
                            custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(rows.size(), callback_count);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    ASSERT_EQ(2U, rows[index].size());
    ASSERT_TRUE(rows[index][0].integer_value().has_value());
    EXPECT_EQ(*rows[index][0].integer_value() + static_cast<std::int64_t>(index) + 1,
              rows[index][1].integer_value());
  }
}

TEST(PlanLowering, NonCoveringMultiColumnIndexCursorRegistersSingleRowIdField) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE items(id INTEGER PRIMARY KEY, a INT, b INT, payload TEXT)"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_ab ON items(a, b)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "a", .declared_type = "INT"},
              CatalogColumnInput{.name = "b", .declared_type = "INT"},
              CatalogColumnInput{.name = "payload", .declared_type = "TEXT"},
          },
      .rowid_alias = ColumnId{0},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "idx_ab",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .key_term_count = 2U,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{1}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = ColumnId{2}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
  });
  auto catalog = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(catalog.has_value());
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT payload FROM items WHERE a = 1 AND b = 2", *catalog);
  const auto program = LowerPlan(plan);
  ASSERT_TRUE(program.has_value());
  bool found_index_cursor = false;
  for (const ReadCursorDescriptor& cursor : program->cursors()) {
    if (cursor.storage == CursorStorageKind::Index) {
      found_index_cursor = true;
      ASSERT_EQ(1U, cursor.fields.size());
      EXPECT_EQ(CursorFieldSourceKind::RecordField, cursor.fields[0].kind);
      EXPECT_EQ(2U, cursor.fields[0].record_field);
    }
  }
  EXPECT_TRUE(found_index_cursor);
}

TEST(PlanLowering, SelectsHashGroupModeWhenEligibleAndFallsBackOtherwise) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  // Eligible expression, multi-column, NOCASE, RTRIM, and FILTER queries lower to HashGroup
  // without any sorter.
  for (const std::string_view sql : {
           "SELECT name, count(*), sum(id) FROM items GROUP BY name",
           "SELECT name COLLATE NOCASE, count(*) FROM items GROUP BY name COLLATE NOCASE",
           "SELECT name COLLATE RTRIM, sum(id) FROM items GROUP BY name COLLATE RTRIM",
           "SELECT (id % 3), name, count(*) FILTER (WHERE id > 1) FROM items "
           "GROUP BY (id % 3), name",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram prog = LowerOrThrow(sql, catalog);
    EXPECT_EQ(1U, prog.hash_groups().size());
    EXPECT_TRUE(prog.sorters().empty());
  }

  // Non-streaming outer ORDER BY + LIMIT forces full group materialization, so HashGroup stays
  // enabled (alongside the outer ordering capability).
  const BytecodeProgram ordered_limit = LowerOrThrow(
      "SELECT name, sum(id) FROM items GROUP BY name ORDER BY sum(id) DESC LIMIT 1", catalog);
  EXPECT_EQ(1U, ordered_limit.hash_groups().size());

  // Ineligible queries cleanly fall back to SortedGroup (DISTINCT, ORDER BY inside agg,
  // bare-column MIN/MAX representative controller, LIMIT without outer ORDER BY, EXISTS/scalar).
  for (const std::string_view sql : {
           "SELECT name, count(DISTINCT id) FROM items GROUP BY name",
           "SELECT name, group_concat(id ORDER BY id) FROM items GROUP BY name",
           "SELECT name, id, min(id) FROM items GROUP BY name",
           "SELECT name, sum(id) FROM items GROUP BY name LIMIT 1",
           "SELECT name, sum(id) FROM items GROUP BY name ORDER BY name LIMIT 1",
           "SELECT EXISTS(SELECT name, sum(id) FROM items GROUP BY name)",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram prog = LowerOrThrow(sql, catalog);
    EXPECT_TRUE(prog.hash_groups().empty());
    EXPECT_FALSE(prog.sorters().empty());
  }
}

TEST(PlanLowering, SelectsHashJoinModeWhenEligibleAndFallsBackOtherwise) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const OptimizerOptions auto_opts{.allow_file_backed_automatic_indexes = true};

  // Eligible forward built-in collation joins (BINARY, NOCASE, RTRIM, LEFT JOIN, IS) -> HashJoin.
  for (const std::string_view sql : {
           "SELECT a.id, b.id FROM items a JOIN items b ON b.name = a.name",
           "SELECT a.id, b.id FROM items a LEFT JOIN items b ON b.name = a.name COLLATE NOCASE",
           "SELECT a.id, b.id FROM items a JOIN items b ON b.name = a.name COLLATE RTRIM",
           "SELECT a.id, b.id FROM items a JOIN items b ON b.name IS a.name",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram prog = LowerOrThrow(sql, catalog, BindEnvironment::Core(), auto_opts);
    EXPECT_EQ(1U, prog.hash_joins().size());
    EXPECT_TRUE(prog.relations().empty());
  }

  // Reverse automatic scan (PRAGMA reverse_unordered_selects) falls back to Lookup relation.
  const BytecodeProgram reversed =
      LowerOrThrow("SELECT a.id, b.id FROM items a JOIN items b ON b.name = a.name", catalog,
                   BindEnvironment::Core(),
                   OptimizerOptions{
                       .allow_file_backed_automatic_indexes = true,
                       .reverse_unordered_selects = true,
                   });
  EXPECT_TRUE(reversed.hash_joins().empty());
  EXPECT_EQ(1U, reversed.relations().size());
  EXPECT_EQ(RelationPurpose::Lookup, reversed.relation(RelationId{0}).relation_purpose);
}

TEST(PlanLowering, LowerPlanSharedMatchesLowerPlan) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT name, score FROM items WHERE id = 2",
           "SELECT a.id, b.name FROM items a JOIN items b ON b.id = a.id ORDER BY a.id DESC LIMIT "
           "2",
           "SELECT name, count(*), sum(score) FROM items GROUP BY name HAVING count(*) > 0",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    const auto by_value = LowerPlan(plan);
    ASSERT_TRUE(by_value.has_value()) << by_value.error().detail;
    const auto by_shared = LowerPlanShared(plan);
    ASSERT_TRUE(by_shared.has_value()) << by_shared.error().detail;
    ASSERT_NE(nullptr, *by_shared);
    EXPECT_EQ(by_value->instructions().size(), (*by_shared)->instructions().size());
    EXPECT_EQ(by_value->cursors().size(), (*by_shared)->cursors().size());
    EXPECT_EQ(by_value->constants().size(), (*by_shared)->constants().size());
    EXPECT_EQ(by_value->symbols().size(), (*by_shared)->symbols().size());
    EXPECT_EQ(by_value->result_columns().size(), (*by_shared)->result_columns().size());
    EXPECT_EQ(by_value->verification_metrics(), (*by_shared)->verification_metrics());
  }
}

TEST(PlanLowering, LowerPlanSharedReusingReusesExclusiveProgramsAndResetsMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  RecycledProgramStorage pool;
  EXPECT_TRUE(pool.empty());

  const BytecodeProgram* first_addr = nullptr;
  for (int pass = 0; pass < 2; ++pass) {
    for (const std::string_view sql : {
             "SELECT name, score FROM items WHERE id = 2",
             "SELECT a.id, b.name, c.score FROM items a JOIN items b ON b.id = a.id "
             "JOIN items c ON c.id = b.id ORDER BY a.id DESC LIMIT 2",
             "SELECT name, count(*), sum(score) FROM items GROUP BY name HAVING count(*) > 0",
         }) {
      SCOPED_TRACE(sql);
      const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
      const auto fresh = LowerPlanShared(plan);
      ASSERT_TRUE(fresh.has_value()) << fresh.error().detail;

      auto reused = LowerPlanSharedReusing(pool, plan);
      ASSERT_TRUE(reused.has_value()) << reused.error().detail;
      ASSERT_NE(nullptr, *reused);
      if (first_addr == nullptr) {
        first_addr = reused->get();
      } else {
        EXPECT_EQ(first_addr, reused->get());
      }
      EXPECT_EQ((*fresh)->instructions().size(), (*reused)->instructions().size());
      EXPECT_EQ((*fresh)->cursors().size(), (*reused)->cursors().size());
      EXPECT_EQ((*fresh)->result_columns().size(), (*reused)->result_columns().size());
      EXPECT_EQ((*fresh)->verification_metrics().analysis_words,
                (*reused)->verification_metrics().analysis_words);
      EXPECT_EQ((*fresh)->verification_metrics().processed_edge_words,
                (*reused)->verification_metrics().processed_edge_words);
      EXPECT_EQ((*fresh)->verification_metrics().reachable_instruction_count,
                (*reused)->verification_metrics().reachable_instruction_count);
      EXPECT_EQ((*fresh)->verification_metrics().maximum_subroutine_depth,
                (*reused)->verification_metrics().maximum_subroutine_depth);
      EXPECT_GE((*reused)->verification_metrics().owned_bytes,
                (*fresh)->verification_metrics().owned_bytes);

      pool.TryRecycle(*reused);
      EXPECT_EQ(nullptr, *reused);
      EXPECT_FALSE(pool.empty());
    }
  }

  // Shared programs (use_count > 1) must NOT be reclaimed into the pool.
  const PhysicalPlan plan = OptimizeOrThrow("SELECT name FROM items WHERE id = 1", catalog);
  auto prog = LowerPlanSharedReusing(pool, plan);
  ASSERT_TRUE(prog.has_value());
  EXPECT_TRUE(pool.empty());
  const std::shared_ptr<BytecodeProgram> alias = *prog;
  pool.TryRecycle(*prog);
  EXPECT_TRUE(pool.empty());
  EXPECT_NE(nullptr, *prog);

  // Once exclusively owned again, recycling succeeds; Reset() clears the slot.
  std::shared_ptr<BytecodeProgram> exclusive = std::move(*prog);
  prog->reset();
  // Drop alias by scoping a fresh copy check: alias still holds 1 ref, so test with a fresh one.
  auto sole = LowerPlanShared(plan);
  ASSERT_TRUE(sole.has_value());
  pool.TryRecycle(*sole);
  EXPECT_FALSE(pool.empty());

  // Moving RecycledProgramStorage must zero moved-from slot counters and transfer ownership.
  RecycledProgramStorage moved_pool = std::move(pool);
  EXPECT_TRUE(pool.empty());
  EXPECT_FALSE(moved_pool.empty());

  // Tight maximum_owned_bytes after recycling a larger GROUP BY/ORDER BY program must shrink
  // unused auxiliary vector capacities and succeed identically to fresh LowerPlanShared.
  const PhysicalPlan big_plan = OptimizeOrThrow(
      "SELECT name, count(*), sum(score) FROM items GROUP BY name HAVING count(*) > 0", catalog);
  auto big_prog = LowerPlanSharedReusing(moved_pool, big_plan);
  ASSERT_TRUE(big_prog.has_value());
  moved_pool.TryRecycle(*big_prog);

  const PhysicalPlan small_plan = OptimizeOrThrow("SELECT name FROM items WHERE id = 1", catalog);
  const auto fresh_small = LowerPlanShared(small_plan);
  ASSERT_TRUE(fresh_small.has_value());
  ProgramLimits tight{};
  tight.maximum_owned_bytes = (*fresh_small)->verification_metrics().owned_bytes;
  const auto tight_fresh = LowerPlanShared(small_plan, tight);
  ASSERT_TRUE(tight_fresh.has_value());
  auto tight_reused = LowerPlanSharedReusing(moved_pool, small_plan, tight);
  ASSERT_TRUE(tight_reused.has_value()) << tight_reused.error().detail;
  EXPECT_LE((*tight_reused)->verification_metrics().owned_bytes, tight.maximum_owned_bytes);

  moved_pool.Reset();
  EXPECT_TRUE(moved_pool.empty());
  (void)alias;
  (void)exclusive;
}

TEST_F(ReadLoweringAggregateIntegration,
       Stage4LeafComparisonBranchFastPathAndGroupedAggregateReuse) {
  // Exercises EmitConditionalBranch leaf-comparison fast path across column, literal, parameter,
  // aggregate, representative-column, NULL, and non-leaf comparisons, plus CTE + GROUP BY + HAVING
  // lowering with RecycledProgramStorage reuse across distinct query shapes.
  const auto p3_rows = Execute(
      "WITH sub AS (SELECT Id, Score FROM Items WHERE Id >= ?1) "
      "SELECT Id, SUM(Score), COUNT(*) FROM sub GROUP BY Id HAVING COUNT(*) > 0 ORDER BY Id",
      BindEnvironment::Core(), VmEnvironment::Core(), std::array{SqlValue::Integer(1)});
  ASSERT_FALSE(p3_rows.empty());
  for (const auto& row : p3_rows) {
    ASSERT_EQ(3U, row.size());
    EXPECT_GT(row[2].integer_value().value_or(0), 0);
  }

  // Leaf comparisons with NULL and IS / IS NOT / != / < / > vs compound expression fallback.
  const auto null_eq = Execute("SELECT Id FROM Items WHERE Score = NULL ORDER BY Id");
  EXPECT_TRUE(null_eq.empty());
  const auto non_null_is =
      Execute("SELECT Id FROM Items WHERE Score IS NOT NULL AND Id + 0 >= 1 ORDER BY Id");
  const auto leaf_eq =
      Execute("SELECT Id FROM Items WHERE Score IS NOT NULL AND Id >= 1 ORDER BY Id");
  ASSERT_EQ(leaf_eq.size(), non_null_is.size());
  for (std::size_t i = 0U; i < leaf_eq.size(); ++i) {
    EXPECT_EQ(leaf_eq[i][0].integer_value(), non_null_is[i][0].integer_value());
  }

  // Many grouped expressions (> 8 expressions) exercising 32-slot inline
  // grouped_key_expression_registers and inline ReadRepresentativeVectors with pool reuse.
  const CatalogSnapshotPtr catalog = TestCatalog();
  RecycledProgramStorage pool;
  for (const std::string_view sql : {
           std::string_view{"SELECT name FROM items WHERE id = ?1"},
           std::string_view{"WITH s AS (SELECT id, name, score FROM items WHERE id >= ?1) "
                            "SELECT id, name, SUM(score), COUNT(*), MIN(score), MAX(score) "
                            "FROM s GROUP BY id, name HAVING COUNT(*) > 0 AND SUM(score) >= 0"},
           std::string_view{"SELECT name FROM items WHERE id = ?1"},
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    auto shared = LowerPlanSharedReusing(pool, plan);
    ASSERT_TRUE(shared.has_value()) << shared.error().detail;
    EXPECT_FALSE((*shared)->instructions().empty());
    pool.TryRecycle(*shared);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KnownPositiveLiteralLimitFastPathAndBoundaries) {
  // Compile-time positive integer LIMIT without OFFSET/limit_input/non-Client destination elides
  // negative_limit_register and pre-loop <= 0 checks across all read emission paths.
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Pair {
    std::string_view literal_sql;
    std::string_view param_sql;
  };
  const std::array pairs{
      Pair{.literal_sql = "SELECT id FROM items LIMIT 2",
           .param_sql = "SELECT id FROM items LIMIT ?1"},
      Pair{.literal_sql = "SELECT id FROM items ORDER BY score DESC LIMIT 2",
           .param_sql = "SELECT id FROM items ORDER BY score DESC LIMIT ?1"},
      Pair{.literal_sql = "SELECT id, SUM(score) FROM items GROUP BY id LIMIT 2",
           .param_sql = "SELECT id, SUM(score) FROM items GROUP BY id LIMIT ?1"},
      Pair{.literal_sql = "SELECT DISTINCT score FROM items LIMIT 2",
           .param_sql = "SELECT DISTINCT score FROM items LIMIT ?1"},
      Pair{.literal_sql = "SELECT a.id FROM items a JOIN items b ON a.id = b.id LIMIT 2",
           .param_sql = "SELECT a.id FROM items a JOIN items b ON a.id = b.id LIMIT ?1"},
      Pair{.literal_sql = "SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 2",
           .param_sql = "SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT ?1"},
  };
  for (const Pair& p : pairs) {
    SCOPED_TRACE(p.literal_sql);
    const BytecodeProgram lit_prog = LowerOrThrow(p.literal_sql, catalog);
    const BytecodeProgram par_prog = LowerOrThrow(p.param_sql, catalog);
    EXPECT_LT(lit_prog.instructions().size(), par_prog.instructions().size());
    EXPECT_LT(lit_prog.register_count(), par_prog.register_count());

    const auto lit_rows = Execute(p.literal_sql);
    const auto par_rows = Execute(p.param_sql, BindEnvironment::Core(), VmEnvironment::Core(),
                                  std::array{SqlValue::Integer(2)});
    ASSERT_EQ(lit_rows.size(), par_rows.size());
    EXPECT_EQ(2U, lit_rows.size());
    for (std::size_t i = 0U; i < lit_rows.size(); ++i) {
      EXPECT_EQ(lit_rows[i][0].integer_value(), par_rows[i][0].integer_value());
    }
  }

  // Boundary fallbacks: 0, negative, OFFSET, INT64_MAX, non-integer/overflow, and non-Client
  // nested.
  EXPECT_TRUE(Execute("SELECT id FROM items LIMIT 0").empty());
  EXPECT_EQ(3U, Execute("SELECT id FROM items LIMIT -1").size());
  EXPECT_EQ(2U, Execute("SELECT id FROM items ORDER BY id LIMIT 2 OFFSET 1").size());
  EXPECT_EQ(3U, Execute("SELECT id FROM items LIMIT 9223372036854775807").size());
  NativeVfs local_vfs;
  std::unique_ptr<BtreeDatabase> local_db =
      TakeValue(BtreeDatabase::Open(local_vfs, FixturePath().string()));
  RequireStatus(local_db->pager().BeginRead());
  const CatalogSnapshotPtr local_catalog =
      TakeValue(LoadCatalog(*local_db, CatalogLoadOptions{.generation = 84}));
  for (const std::string_view bad_limit : {
           std::string_view{"SELECT id FROM items LIMIT 9223372036854775808"},
           std::string_view{"SELECT id FROM items LIMIT 1.5"},
       }) {
    SCOPED_TRACE(bad_limit);
    const BytecodeProgram prog = LowerOrThrow(bad_limit, local_catalog);
    Vm vm = TakeValue(Vm::Create(prog, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*local_db, local_catalog->version().generation}));
    const auto stepped = vm.Step();
    ASSERT_FALSE(stepped.has_value());
    EXPECT_EQ(ErrorCode::TypeMismatch, stepped.error().code());
  }
  EXPECT_EQ(3U, Execute("SELECT (SELECT id FROM items ORDER BY id LIMIT 1) FROM items").size());
  EXPECT_EQ(2U,
            Execute("SELECT id FROM items WHERE id IN (SELECT id FROM items ORDER BY id LIMIT 2)")
                .size());
  EXPECT_EQ(
      2U, Execute("SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 2 OFFSET 1")
              .size());
  EXPECT_TRUE(
      Execute("SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 0").empty());
  EXPECT_EQ(
      6U,
      Execute("SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT -1").size());
  EXPECT_TRUE(Execute("SELECT id FROM items LIMIT ?1", BindEnvironment::Core(),
                      VmEnvironment::Core(), std::array{SqlValue::Integer(0)})
                  .empty());
  EXPECT_EQ(3U, Execute("SELECT id FROM items LIMIT ?1", BindEnvironment::Core(),
                        VmEnvironment::Core(), std::array{SqlValue::Integer(-1)})
                    .size());
}

TEST_F(ReadLoweringAggregateIntegration,
       TrustedInternalReleaseMatchesCanonicalSummaryAndExecution) {
  const CatalogSnapshotPtr catalog = this->catalog();
  RecycledProgramStorage pool;
  const std::array queries{
      std::string_view{"SELECT name FROM items WHERE id = 1"},
      std::string_view{"SELECT id, score FROM items WHERE id >= 2 ORDER BY id"},
      std::string_view{"SELECT id, score FROM items"},
      std::string_view{"SELECT a.id, b.name FROM items a JOIN items b ON a.id = b.id "
                       "ORDER BY a.score DESC LIMIT 2"},
      std::string_view{"WITH sub AS (SELECT id, score FROM items WHERE id >= 1) "
                       "SELECT id, SUM(score), COUNT(*) FROM sub GROUP BY id HAVING COUNT(*) > 0"},
      std::string_view{"SELECT abs(score) FROM items WHERE name = 'alpha-long-constant'"},
      std::string_view{"SELECT length(CURRENT_TIMESTAMP), name FROM items WHERE id = 1"},
      std::string_view{"SELECT DISTINCT score FROM items LIMIT 2"},
      std::string_view{"SELECT id FROM items UNION SELECT id FROM items ORDER BY 1 LIMIT 2"},
      std::string_view{"SELECT (SELECT id FROM items ORDER BY id LIMIT 1) FROM items"},
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    auto full = LowerPlanShared(plan);
    ASSERT_TRUE(full.has_value()) << full.error().detail;
    auto trusted =
        LowerPlanSharedReusing(pool, plan, {}, ProgramVerificationMode::TrustedInternalRelease);
    ASSERT_TRUE(trusted.has_value()) << trusted.error().detail;

    EXPECT_EQ((*full)->execution_summary(), (*trusted)->execution_summary());
    EXPECT_EQ((*full)->requires_database_snapshot(), (*trusted)->requires_database_snapshot());
    EXPECT_EQ((*full)->uses_extra_databases(), (*trusted)->uses_extra_databases());
    EXPECT_EQ((*full)->verification_metrics().reachable_instruction_count,
              (*trusted)->verification_metrics().reachable_instruction_count);
    EXPECT_EQ((*full)->verification_metrics().maximum_subroutine_depth,
              (*trusted)->verification_metrics().maximum_subroutine_depth);

    const auto full_rows = Execute(**full);
    const auto trusted_rows = Execute(**trusted);
    ASSERT_EQ(full_rows.size(), trusted_rows.size());
    for (std::size_t r = 0U; r < full_rows.size(); ++r) {
      ASSERT_EQ(full_rows[r].size(), trusted_rows[r].size());
      for (std::size_t c = 0U; c < full_rows[r].size(); ++c) {
        EXPECT_EQ(full_rows[r][c].type(), trusted_rows[r][c].type());
        EXPECT_EQ(full_rows[r][c].integer_value(), trusted_rows[r][c].integer_value());
        EXPECT_EQ(full_rows[r][c].real_value(), trusted_rows[r][c].real_value());
        EXPECT_EQ(full_rows[r][c].text_value(), trusted_rows[r][c].text_value());
        const auto fb = full_rows[r][c].blob_value();
        const auto tb = trusted_rows[r][c].blob_value();
        EXPECT_EQ(fb.has_value(), tb.has_value());
        if (fb.has_value() && tb.has_value()) {
          EXPECT_TRUE(std::ranges::equal(*fb, *tb));
        }
      }
    }
    pool.TryRecycle(*trusted);
  }
}

}  // namespace
}  // namespace modern_sqlite
