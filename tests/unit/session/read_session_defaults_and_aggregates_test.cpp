#include "tests/unit/session/read_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace read_session_test_support;

TEST(ReadSession, UsesExtractedDefaultsOnlyForPhysicallyMissingFields) {
  ReadSession session = TakeValue(ReadSession::Open(
      (FixturePath().parent_path() / "sqlite-3.54.0-default-extraction.db").string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT real_text,minimum_text,wrapped_minimum,ordinary_any FROM spelling ORDER BY a");
  for (std::size_t execution = 0; execution < 2U; ++execution) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(4U, statement.row().size());
    EXPECT_EQ("5.00", TextValue(statement.row()[0]));
    EXPECT_EQ("-0009223372036854775808", TextValue(statement.row()[1]));
    EXPECT_EQ(std::numeric_limits<std::int64_t>::min(), IntegerValue(statement.row()[2]));
    EXPECT_EQ(5, IntegerValue(statement.row()[3]));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    for (const SqlValue& value : statement.row()) {
      EXPECT_EQ(SqlValueType::Null, value.type());
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
}

TEST(ReadSession, OpensLazilyAndReportsMissingCorruptAndEmptyDatabases) {
  const auto null_vfs = ReadSession::Open(std::unique_ptr<Vfs>{}, "unused.db");
  ASSERT_FALSE(null_vfs.has_value());
  EXPECT_EQ(ErrorCode::Misuse, null_vfs.error().code());

  const std::filesystem::path missing = UniquePath("missing");
  const auto missing_open = ReadSession::Open(missing.string());
  ASSERT_FALSE(missing_open.has_value());
  EXPECT_EQ(ErrorCode::CannotOpen, missing_open.error().code());

  const TemporaryFile corrupt{"corrupt", TemporaryFile::Contents{"not a database"}};
  ReadSession corrupt_session = TakeValue(ReadSession::Open(corrupt.path().string()));
  const auto corrupt_prepare = corrupt_session.Prepare(Utf8View{"SELECT 1"});
  ASSERT_FALSE(corrupt_prepare.has_value());
  EXPECT_EQ(ErrorCode::NotDatabase, corrupt_prepare.error().code());

  const TemporaryFile empty{"empty", TemporaryFile::Contents{}};
  ReadSession empty_session = TakeValue(ReadSession::Open(empty.path().string()));
  ReadStatement constant = PrepareStatement(empty_session, "SELECT 1");
  EXPECT_EQ(ReadStep::Row, TakeValue(constant.Step()));
  EXPECT_EQ(1, IntegerValue(constant.row().front()));
  EXPECT_EQ(ReadStep::Done, TakeValue(constant.Step()));

  ReadStatement schema = PrepareStatement(empty_session, "SELECT name FROM sqlite_schema");
  EXPECT_EQ(ReadStep::Done, TakeValue(schema.Step()));
}

TEST(ReadSession, AcceptsTemporaryStorageOptionsOnPathAndVfsOverloads) {
  const ReadSessionOptions memory_options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::Memory,
              .sorter_memory_threshold = ByteCount{4096},
          },
  };
  ReadSession path_session = TakeValue(ReadSession::Open(FixturePath().string(), memory_options));
  ReadStatement path_statement = PrepareStatement(
      path_session, "SELECT id, name FROM items ORDER BY name DESC LIMIT 2 OFFSET 1");
  EXPECT_EQ(ReadStep::Row, TakeValue(path_statement.Step()));
  EXPECT_EQ(2, IntegerValue(path_statement.row()[0]));
  EXPECT_EQ("beta", TextValue(path_statement.row()[1]));
  EXPECT_EQ(ReadStep::Row, TakeValue(path_statement.Step()));
  EXPECT_EQ(1, IntegerValue(path_statement.row()[0]));
  EXPECT_EQ("alpha", TextValue(path_statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(path_statement.Step()));
  RequireStatus(path_statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(path_statement.Step()));
  EXPECT_EQ(2, IntegerValue(path_statement.row()[0]));
  RequireStatus(path_statement.Finalize());

  const ReadSessionOptions file_options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = ByteCount{256},
          },
  };
  ReadSession vfs_session = TakeValue(
      ReadSession::Open(std::make_unique<NativeVfs>(), FixturePath().string(), file_options));
  ReadStatement vfs_statement =
      PrepareStatement(vfs_session, "SELECT id, name FROM items ORDER BY name LIMIT 2");
  EXPECT_EQ(ReadStep::Row, TakeValue(vfs_statement.Step()));
  EXPECT_EQ(1, IntegerValue(vfs_statement.row()[0]));
  EXPECT_EQ("alpha", TextValue(vfs_statement.row()[1]));
  EXPECT_EQ(ReadStep::Row, TakeValue(vfs_statement.Step()));
  EXPECT_EQ(2, IntegerValue(vfs_statement.row()[0]));
  EXPECT_EQ("beta", TextValue(vfs_statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(vfs_statement.Step()));
  RequireStatus(vfs_statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(vfs_statement.Step()));
  EXPECT_EQ(1, IntegerValue(vfs_statement.row()[0]));
  RequireStatus(vfs_statement.Finalize());

  ReadSessionOptions invalid = memory_options;
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  invalid.temporary_storage.mode = static_cast<TemporaryStoreMode>(2);
  const auto rejected = ReadSession::Open(FixturePath().string(), invalid);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
}

TEST(ReadSession, ConstructsNativeFalseAndWithoutMembershipContext) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement = PrepareStatement(session, "SELECT missing_name AND 0");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(1U, statement.row().size());
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, PreservesOrdinaryConstructorDeletionAcrossQueryBoundaries) {
  struct Case {
    std::string_view sql;
    std::int64_t value;
  };
  const std::array cases{
      Case{"SELECT 0 AND missing_name", 0},
      Case{"SELECT missing_name AND 0x0", 0},
      Case{"SELECT 0 AND (SELECT missing_name)", 0},
      Case{"SELECT 0 AND (SELECT missing_function(1))", 0},
      Case{"SELECT 0 AND (SELECT 1,2)", 0},
      Case{"SELECT 0 AND (SELECT 1 UNION ALL SELECT 1,2)", 0},
      Case{"SELECT 0x10000000000000000 IS NULL", 0},
      Case{"SELECT +0x10000000000000000 IS NULL", 0},
      Case{"SELECT 0x10000000000000000 IS NOT NULL", 1},
      Case{"SELECT x'CAFE' IS NOT NULL", 1},
  };
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    auto statement = PrepareStatement(session, test.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(1U, statement.row().size());
    EXPECT_EQ(test.value, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test.value, IntegerValue(statement.row()[0]));
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, RetainsDeletedConstructorParametersAcrossMovesAndRebinding) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  std::optional<ReadStatement> published;
  {
    std::string sql = "SELECT missing_name AND 0 AS zero,0 AND ?9 AS parameter_zero";
    published.emplace(PrepareStatement(session, sql));
    sql.assign(sql.size(), 'z');
  }
  ASSERT_TRUE(published.has_value());
  auto statement = std::move(*published);
  published.reset();
  EXPECT_EQ(9U, statement.parameter_count());
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("zero", statement.result_columns()[0].name);
  EXPECT_EQ("parameter_zero", statement.result_columns()[1].name);
  for (const std::int64_t value : {0, 1, -1}) {
    RequireStatus(statement.Bind(9, SqlValue::Integer(value)));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    EXPECT_EQ(0, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, RetainsNativeConstructorFlagsFunctionsAndEagerValuesErrors) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT -0 AND missing_name",
           "SELECT +0 AND missing_name",
           "SELECT 0_0 AND missing_name",
           "SELECT FALSE AND missing_name",
           "SELECT 0 AND missing_function(1)",
           "SELECT (0x10000000000000000 COLLATE BINARY) IS NULL",
           "SELECT likely(0x10000000000000000) IS NULL",
           "SELECT 0 AND (VALUES(0x10000000000000000),(2))",
           "SELECT 1 OR (VALUES(0x10000000000000000),(2))",
           "SELECT 0 AND ?32767",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  }
}

TEST(ReadSession, OmitsNativeUnusedLiteralMaterializationForExists) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement = PrepareStatement(session, "SELECT EXISTS(SELECT 0x10000000000000000)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(1U, statement.row().size());
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, PreservesNativeLiteralDemandAcrossIgnoredQueryConsumers) {
  struct Case {
    std::string_view sql;
    std::int64_t value = 1;
  };
  const std::array cases{
      Case{"SELECT EXISTS(SELECT -0x10000000000000000)"},
      Case{"SELECT EXISTS(SELECT 1 ORDER BY 0x10000000000000000)"},
      Case{"SELECT EXISTS(SELECT 1 ORDER BY -0x10000000000000000)"},
      Case{"SELECT EXISTS(SELECT (SELECT 0x10000000000000000))"},
      Case{"SELECT EXISTS(VALUES(0x10000000000000000))"},
      Case{"SELECT EXISTS(SELECT DISTINCT 0x10000000000000000)"},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000 UNION ALL SELECT 1)"},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000 UNION SELECT 1)"},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000,count() FROM t)"},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000 AS x,count() FROM t HAVING x)"},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000 WHERE 0)", 0},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000 LIMIT 0)", 0},
      Case{"SELECT EXISTS(SELECT 0x10000000000000000 WHERE 0 UNION SELECT 1)"},
      Case{"SELECT EXISTS(SELECT 'it''s a retained literal' AS x GROUP BY x,x)"},
      Case{"SELECT EXISTS(SELECT x'CAFE' AS x GROUP BY x)"},
      Case{"SELECT EXISTS(SELECT 1_2.5e1 AS x GROUP BY x)"},
  };
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    auto statement = PrepareStatement(session, test.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(1U, statement.row().size());
    EXPECT_EQ(test.value, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test.value, IntegerValue(statement.row()[0]));
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, RetainsUnusedLiteralParametersAcrossResetAndRebinding) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  std::optional<ReadStatement> published;
  {
    std::string sql = "SELECT EXISTS(SELECT 0x10000000000000000+?9 WHERE ?1) AS present";
    published.emplace(PrepareStatement(session, sql));
    sql.assign(sql.size(), 'z');
  }
  ASSERT_TRUE(published.has_value());
  auto statement = std::move(*published);
  published.reset();
  EXPECT_EQ(9U, statement.parameter_count());
  ASSERT_EQ(1U, statement.result_columns().size());
  EXPECT_EQ("present", statement.result_columns()[0].name);
  for (const std::int64_t allowed : {0, 1, 0, 1}) {
    RequireStatus(statement.Bind(1, SqlValue::Integer(allowed)));
    RequireStatus(statement.Bind(9, SqlValue::Text("ignored value")));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(allowed, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, RetainsNativeRequiredLiteralAndConstructorDiagnostics) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT 0x10000000000000000",
           "SELECT 0x10000000000000000 WHERE 0",
           "SELECT 0x10000000000000000 LIMIT 0",
           "SELECT (SELECT 0x10000000000000000 LIMIT 0)",
           "SELECT EXISTS(SELECT 1 WHERE 0x10000000000000000)",
           "SELECT EXISTS(SELECT 0x10000000000000000 AS x WHERE x)",
           "SELECT EXISTS(SELECT 0x10000000000000000 FROM t GROUP BY 1)",
           "SELECT EXISTS(SELECT 0x10000000000000000 AS literal_value,count() "
           "FROM t HAVING literal_value)",
           "SELECT EXISTS(SELECT 0x10000000000000000 INTERSECT SELECT 1)",
           "SELECT EXISTS(SELECT 0x10000000000000000 EXCEPT SELECT 1)",
           "SELECT EXISTS(VALUES(0x10000000000000000),(1))",
           "SELECT EXISTS(VALUES(0),(0x10000000000000000))",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string::npos, rejected.error().ToString().find("hex literal too big"));
  }
  for (const std::string_view sql : {
           "SELECT 9 ORDER BY 1_0",
           "SELECT 9 ORDER BY +1_0",
           "SELECT 9 ORDER BY -0_1",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string::npos, rejected.error().ToString().find("ORDER BY term out of range"));
  }
  auto ordinal = PrepareStatement(session, "SELECT 9 ORDER BY 0_1");
  ASSERT_EQ(ReadStep::Row, TakeValue(ordinal.Step()));
  EXPECT_EQ(9, IntegerValue(ordinal.row()[0]));
  const auto missing =
      session.Prepare(Utf8View{"SELECT EXISTS(SELECT 0x10000000000000000,missing_name)"});
  ASSERT_FALSE(missing.has_value());
  EXPECT_NE(std::string::npos, missing.error().ToString().find("missing_name"));
}

TEST(ReadSession, PreservesNativeMultirowValuesConstructorBooleanRewrites) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement = PrepareStatement(session, "SELECT (VALUES(TRUE),(2)) FROM booleans");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(1U, statement.row().size());
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, DistinguishesRawIsFromNativeValuesConstructorNullTests) {
  struct Case {
    std::string_view sql;
    std::int64_t expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(TRUE)) FROM booleans", 0},
      Case{"SELECT (VALUES(TRUE),(x)) FROM booleans,t WHERE x=1", 0},
      Case{"SELECT (VALUES(TRUE),(TRUE IS FALSE)) FROM booleans", 0},
      Case{"SELECT (VALUES(TRUE),(NULL IS NULL)) FROM booleans", 1},
      Case{"SELECT (VALUES(TRUE),(1 IS NULL)) FROM booleans", 1},
      Case{"SELECT (VALUES(2),(TRUE+(FALSE IS 0)) UNION ALL SELECT 3 "
           "LIMIT 1 OFFSET 1) FROM booleans",
           1},
  };
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    auto statement = PrepareStatement(session, test.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test.expected, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, PreservesNativeValuesConstructorDiagnosticPhases) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT (VALUES(min('a' COLLATE missing,'b')),(2)) IN ()",
           "SELECT (VALUES(0),(min('a' COLLATE missing,'b'))) IN ()",
           "SELECT (VALUES(1),(('a' COLLATE missing)='b')) IN ()",
           "SELECT (VALUES(1),(1,2)) IN ()",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  }
  for (const std::string_view sql : {
           "SELECT (VALUES(1),(abs())) IN ()",
           "SELECT (VALUES(1),(missing,2)) IN ()",
       }) {
    SCOPED_TRACE(sql);
    auto statement = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, RejectsMissingValuesSourceCollationDuringPreparation) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  const auto rejected =
      session.Prepare(Utf8View{"SELECT (VALUES('a' COLLATE missing_collation),('b'))"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_NE(std::string::npos,
            rejected.error().ToString().find("no such collation sequence: missing_collation"));
}

TEST(ReadSession, RetainsValuesSourceTypesWithoutRequiringDeletedOrIncomingSources) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT EXISTS(VALUES('a' COLLATE missing_collation),('b'))",
           "SELECT 1 OR (VALUES('a' COLLATE missing_collation),('b'))",
           "SELECT (VALUES(abs(1 COLLATE missing_collation)),(2))",
           "SELECT EXISTS(SELECT 1 ORDER BY (VALUES('a' COLLATE missing_collation),('b')))",
           "VALUES(1),(2),((3 IS 3) COLLATE missing_collation),(4)",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string::npos,
              rejected.error().ToString().find("no such collation sequence: missing_collation"));
  }
  struct Case {
    std::string_view sql;
    std::int64_t expected;
  };
  for (const auto& test : {
           Case{.sql = "SELECT 0 AND (VALUES('a' COLLATE missing_collation),('b'))", .expected = 0},
           Case{.sql = "SELECT (VALUES('a' COLLATE missing_collation),('b')) IN ()", .expected = 0},
           Case{.sql = "SELECT EXISTS(VALUES('a'),('b' COLLATE missing_collation))", .expected = 1},
           Case{.sql = "SELECT EXISTS(VALUES('a' COLLATE missing_collation))", .expected = 1},
           Case{.sql = "SELECT EXISTS(VALUES('a' COLLATE missing_collation),(t.x)) FROM t LIMIT 1",
                .expected = 1},
       }) {
    SCOPED_TRACE(test.sql);
    auto statement = PrepareStatement(session, test.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test.expected, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  auto reusable = PrepareStatement(session, "SELECT (VALUES(?1 COLLATE NOCASE),(?2))='same'");
  RequireStatus(reusable.Bind(1, SqlValue::Text("same")));
  RequireStatus(reusable.Bind(2, SqlValue::Text("ignored")));
  ASSERT_EQ(ReadStep::Row, TakeValue(reusable.Step()));
  EXPECT_EQ(1, IntegerValue(reusable.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(reusable.Step()));
  RequireStatus(reusable.Reset());
  RequireStatus(reusable.Bind(1, SqlValue::Text("different")));
  ASSERT_EQ(ReadStep::Row, TakeValue(reusable.Step()));
  EXPECT_EQ(0, IntegerValue(reusable.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(reusable.Step()));
}

TEST(ReadSession, PreservesValuesSourceTypeErrorOrderAcrossClausesChunksAndReferences) {
  const std::string first = "EXISTS(VALUES('a' COLLATE first_missing),('b'))";
  const std::string second = "EXISTS(VALUES('c' COLLATE second_missing),('d'))";
  struct Case {
    std::string sql;
    std::string_view collation;
  };
  const std::array cases{
      Case{.sql = "VALUES('a' COLLATE first_missing,'b' COLLATE second_missing),('c','d')",
           .collation = "second_missing"},
      Case{.sql = "SELECT " + first + "," + second, .collation = "second_missing"},
      Case{.sql = "SELECT " + first + " UNION ALL SELECT " + second, .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " FROM t WHERE " + second, .collation = "second_missing"},
      Case{.sql = "SELECT 1 FROM t GROUP BY " + first + " ORDER BY " + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT count() FROM t HAVING " + first + " ORDER BY " + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT count() FROM t WHERE " + first + " HAVING " + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT count() FROM t GROUP BY " + first + " HAVING " + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT " + first + " LIMIT " + second, .collation = "second_missing"},
      Case{.sql = "VALUES('a' COLLATE first_missing),('b'),((3 IS 3) COLLATE second_missing),(4)",
           .collation = "first_missing"},
      Case{.sql = "VALUES(('a' COLLATE first_missing)+('b' COLLATE second_missing)),(2)",
           .collation = "first_missing"},
      Case{.sql = "VALUES(('a' COLLATE first_missing) COLLATE second_missing),('b')",
           .collation = "second_missing"},
      Case{.sql = "SELECT 1 FROM t a JOIN t b ON " + first + " WHERE " + second,
           .collation = "first_missing"},
      Case{.sql = "SELECT " + second + " FROM t a JOIN t b ON " + first,
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v WHERE " + second + " AND v",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v WHERE v AND " + second, .collation = "second_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t GROUP BY " + second + ",v",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t GROUP BY v," + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY " + second + ",v",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY v," + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY " + second + ",1",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY 1," + second,
           .collation = "second_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY 1," + second + ",1",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY v," + second + ",v",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v FROM t ORDER BY " + second + ",+1",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v UNION ALL SELECT " + second + " ORDER BY v",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " AS v UNION ALL SELECT " + second + " ORDER BY 1",
           .collation = "first_missing"},
      Case{.sql = "SELECT " + first + " UNION ALL SELECT 1 LIMIT " + second,
           .collation = "first_missing"},
      Case{.sql = "SELECT (SELECT " + first + ")," + second, .collation = "second_missing"},
      Case{.sql = "SELECT EXISTS(SELECT " + first + " ORDER BY " + second + ")",
           .collation = "second_missing"},
      Case{.sql = "SELECT (VALUES('a'),('b'),((SELECT " + second +
                  ")),('e' COLLATE third_missing),('f'))",
           .collation = "second_missing"},
      Case{.sql = "SELECT (VALUES('a' COLLATE first_missing),('b'),((SELECT " + second +
                  ")),('e' COLLATE third_missing),('f'))",
           .collation = "first_missing"},
      Case{.sql = "SELECT EXISTS(SELECT 1 ORDER BY sum(o.x+" + first + "))," + second + " FROM t o",
           .collation = "second_missing"},
      Case{.sql = "SELECT " + second + ",EXISTS(SELECT 1 ORDER BY sum(o.x+" + first + ")) FROM t o",
           .collation = "first_missing"},
      Case{.sql = "SELECT sum(" + first + ") AS v FROM t UNION ALL SELECT sum(" + second +
                  ") FROM t ORDER BY v",
           .collation = "first_missing"},
      Case{.sql = "SELECT EXISTS(SELECT sum(o.x+" + first + ") ORDER BY " + second + ") FROM t o",
           .collation = "second_missing"},
  };
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rejected = session.Prepare(Utf8View{test.sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string::npos, rejected.error().ToString().find("no such collation sequence: " +
                                                                  std::string{test.collation}));
  }
}

TEST(ReadSession, ResolvesCompleteSelectNamesBeforeValuesSourceMetadata) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT (VALUES('a' COLLATE missing_collation),('b')),missing_name",
           "SELECT (VALUES('a' COLLATE missing_collation),('b')) WHERE missing_name",
           "SELECT (SELECT EXISTS(VALUES('a' COLLATE missing_collation),('b'))),missing_name",
           "SELECT EXISTS(SELECT 1 ORDER BY EXISTS(VALUES('a' COLLATE missing_collation),('b'))),"
           "missing_name",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_NE(std::string::npos, rejected.error().ToString().find("no such column: missing_name"));
  }
  const auto speculative = session.Prepare(Utf8View{
      "SELECT 1 UNION ALL SELECT 2 ORDER BY EXISTS(VALUES('a' COLLATE missing_collation),('b'))"});
  ASSERT_FALSE(speculative.has_value());
  EXPECT_NE(std::string::npos,
            speculative.error().ToString().find("ORDER BY term does not match any column"));
}

TEST(ReadSession, PreservesNativeMixedValuesProducerChunksBeforeConsumerOffset) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT (VALUES(abs(-9223372036854775808)),(2),(x) "
           "UNION ALL SELECT 99 LIMIT 1 OFFSET 1) FROM t WHERE x=1",
           "SELECT (VALUES(1),(2),(x),(abs(-9223372036854775808)),(5) "
           "UNION ALL SELECT 99 LIMIT 1 OFFSET 4) FROM t WHERE x=1",
       }) {
    SCOPED_TRACE(sql);
    auto statement = PrepareStatement(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  }
  auto filtered =
      PrepareStatement(session,
                       "SELECT (VALUES(1),(2),(iif(x=1,abs(-9223372036854775808),x)),(4),(5) "
                       "UNION ALL SELECT 99 LIMIT 1 OFFSET 3) FROM t WHERE x=1");
  ASSERT_EQ(ReadStep::Row, TakeValue(filtered.Step()));
  EXPECT_EQ(4, IntegerValue(filtered.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(filtered.Step()));
}

TEST(ReadSession, KeepsSingleValuesRowsConsumerFilteredBeforeOffset) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement = PrepareStatement(session,
                                    "SELECT (VALUES(abs(-9223372036854775808)) "
                                    "UNION ALL SELECT 2 LIMIT 1 OFFSET 1)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(2, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, PreservesNativeValuesProducerEvaluationForExists) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT EXISTS(VALUES(abs(-9223372036854775808)))",
           "SELECT EXISTS(VALUES(abs(-9223372036854775808)),(2 IS 2))",
           "SELECT EXISTS(VALUES(1),(2),(abs(-9223372036854775808)))",
       }) {
    SCOPED_TRACE(sql);
    auto statement = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  auto eager = PrepareStatement(session, "SELECT EXISTS(VALUES(abs(-9223372036854775808)),(2))");
  for (int execution = 0; execution < 2; ++execution) {
    SCOPED_TRACE(execution);
    const auto failed = eager.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    const auto reset = eager.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(ErrorCode::Generic, reset.error().code());
  }
}

TEST(ReadSession, KeepsInvalidValuesFunctionAritiesInNativeFallbackRows) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view function : {
           "ifnull(1)",
           "ifnull(1,2,3)",
           "coalesce()",
           "coalesce(1)",
           "iif()",
           "iif(1)",
           "if()",
           "if(1)",
           "likely()",
           "likely(1,2)",
           "unlikely()",
           "unlikely(1,2)",
           "likelihood(1)",
           "likelihood(1,0.5,2)",
       }) {
    SCOPED_TRACE(function);
    auto statement =
        PrepareStatement(session, "SELECT (VALUES(1),(" + std::string{function} + ")) IN ()");
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, PreservesNativeIncomingValuesCodeWithoutLateResolution) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "VALUES(1),(likelihood(1,2))",
           "VALUES(1),(likelihood(1,min('a' COLLATE missing,'b')))",
           "VALUES(1),(abs(1 ORDER BY 1))",
       }) {
    SCOPED_TRACE(sql);
    auto statement = PrepareStatement(session, sql);
    for (int row = 0; row < 2; ++row) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  for (const std::string_view sql : {
           "VALUES(likelihood(1,2)),(2)",
           "VALUES(abs(1 ORDER BY 1)),(2)",
           "VALUES(1),(likelihood(min('a' COLLATE missing,'b'),2))",
           "SELECT (VALUES(0),(likelihood(1,2)))+likelihood(1,2)",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  }
}

TEST(ReadSession, KeepsNativeValuesConstantWalksWithinTheExpressionDepthLimit) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  std::string expression = "1";
  for (std::size_t height = 1; height < kMaximumExpressionConstructionDepth; ++height) {
    expression += "+1";
  }
  for (const bool first_row : {false, true}) {
    SCOPED_TRACE(first_row);
    const std::string sql =
        first_row ? "VALUES(" + expression + "),(0)" : "VALUES(0),(" + expression + ")";
    auto statement = PrepareStatement(session, sql);
    for (int row = 0; row < 2; ++row) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ((first_row == (row == 0)) ? kMaximumExpressionConstructionDepth : 0U,
                IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const auto rejected = session.Prepare(Utf8View{"VALUES(0),(" + expression + "+1)"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
}

TEST(ReadSession, KeepsIncomingValuesLikelihoodCollationsWithoutBindingTheUnusedValue) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "VALUES(0),(likelihood('a','ignored' COLLATE NOCASE)='A')",
           "VALUES(0),(likelihood('a',min('x' COLLATE NOCASE,'y'))='A')",
           "VALUES(0),(likelihood(1,0x10000000000000000))",
       }) {
    SCOPED_TRACE(sql);
    auto statement = PrepareStatement(session, sql);
    for (std::int64_t expected = 0; expected < 2; ++expected) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const auto rejected =
      session.Prepare(Utf8View{"VALUES(0),(likelihood('a','ignored' COLLATE missing)='A')"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
}

TEST(ReadSession, ExecutesDistinctValuesAndCompoundsThroughThePublicApi) {
  const ReadSessionOptions memory_options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::Memory,
          },
  };
  ReadSession memory = TakeValue(ReadSession::Open(FixturePath().string(), memory_options));
  ReadStatement set = PrepareStatement(
      memory, "VALUES(3),(1),(2) UNION SELECT DISTINCT id FROM items ORDER BY 1 LIMIT 4");
  for (std::int64_t expected = 1; expected <= 3; ++expected) {
    EXPECT_EQ(ReadStep::Row, TakeValue(set.Step()));
    EXPECT_EQ(expected, IntegerValue(set.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(set.Step()));

  ReadStatement rebound =
      PrepareStatement(memory, "VALUES(?1),(?2) UNION ALL SELECT ?3 ORDER BY 1 LIMIT 2 OFFSET 1");
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(rebound.Bind(1, SqlValue::Integer(first)));
    RequireStatus(rebound.Bind(2, SqlValue::Integer(second)));
    RequireStatus(rebound.Bind(3, SqlValue::Integer(third)));
    EXPECT_EQ(ReadStep::Row, TakeValue(rebound.Step()));
    EXPECT_EQ(second, IntegerValue(rebound.row()[0]));
    EXPECT_EQ(ReadStep::Row, TakeValue(rebound.Step()));
    EXPECT_EQ(third, IntegerValue(rebound.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(rebound.Step()));
  };
  run(1, 2, 3);
  RequireStatus(rebound.Reset());
  run(4, 5, 6);

  const ReadSessionOptions file_options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = ByteCount{256},
          },
  };
  ReadSession file = TakeValue(ReadSession::Open(FixturePath().string(), file_options));
  ReadStatement ordered = PrepareStatement(file,
                                           "SELECT 'A' COLLATE NOCASE "
                                           "UNION SELECT 'B' "
                                           "UNION SELECT 'a' "
                                           "ORDER BY 1 COLLATE BINARY");
  EXPECT_EQ(ReadStep::Row, TakeValue(ordered.Step()));
  EXPECT_EQ("B", TextValue(ordered.row()[0]));
  EXPECT_EQ(ReadStep::Row, TakeValue(ordered.Step()));
  EXPECT_EQ("a", TextValue(ordered.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(ordered.Step()));
}

TEST(ReadSession, PreparesOneStatementAndPublishesTheTailOffset) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  constexpr std::string_view sql = " ; /* empty */ ; SELECT 1; SELECT 2";

  ReadPrepareOutput first = TakeValue(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(first.statement.has_value());
  EXPECT_EQ(26U, first.next_offset.value());
  EXPECT_EQ(ReadStep::Row, TakeValue(first.statement->Step()));
  EXPECT_EQ(1, IntegerValue(first.statement->row().front()));

  constexpr std::string_view empty = " ; -- only empty\n ; ";
  const ReadPrepareOutput none = TakeValue(session.Prepare(Utf8View{empty}));
  EXPECT_FALSE(none.statement.has_value());
  EXPECT_EQ(empty.size(), none.next_offset.value());

  const auto syntax = session.Prepare(Utf8View{"SELECT )"});
  ASSERT_FALSE(syntax.has_value());
  EXPECT_EQ(ErrorCode::Generic, syntax.error().code());

  ReadStatement order_by =
      PrepareStatement(session, "SELECT Name FROM Items ORDER BY Name LIMIT 1");
  EXPECT_EQ(ReadStep::Row, TakeValue(order_by.Step()));
  EXPECT_EQ("alpha", TextValue(order_by.row().front()));
  EXPECT_EQ(ReadStep::Done, TakeValue(order_by.Step()));
}

TEST(ReadSession, ExecutesInnerLeftOnAndWhereWithoutFakeUnmatchedRows) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement inner =
      PrepareStatement(session,
                       "SELECT a.id,b.id FROM Items a INNER JOIN Items b ON a.id=b.id AND b.id<2 "
                       "ORDER BY a.id");
  ASSERT_EQ(ReadStep::Row, TakeValue(inner.Step()));
  EXPECT_EQ(1, IntegerValue(inner.row()[0]));
  EXPECT_EQ(1, IntegerValue(inner.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(inner.Step()));
  ReadStatement left = PrepareStatement(session,
                                        "SELECT a.id,b.id,b._rowid_ FROM Items a LEFT JOIN Items b "
                                        "ON a.id=b.id AND b.id<2 ORDER BY a.id");
  for (std::int64_t id = 1; id <= 3; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(left.Step()));
    EXPECT_EQ(id, IntegerValue(left.row()[0]));
    if (id == 1) {
      EXPECT_EQ(1, IntegerValue(left.row()[1]));
      EXPECT_EQ(1, IntegerValue(left.row()[2]));
    } else {
      EXPECT_EQ(SqlValueType::Null, left.row()[1].type());
      EXPECT_EQ(SqlValueType::Null, left.row()[2].type());
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(left.Step()));
  ReadStatement filtered =
      PrepareStatement(session,
                       "SELECT a.id FROM Items a LEFT JOIN Items b ON a.id=b.id "
                       "WHERE b.id IS NULL");
  EXPECT_EQ(ReadStep::Done, TakeValue(filtered.Step()));
}

TEST(ReadSession, DistinguishesWholeAliasOnTermsFromPreservedOuterOnTerms) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const std::string_view join : {"LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(join);
    ReadStatement copied = PrepareStatement(
        session, "SELECT 0 AS no FROM Items a " + std::string{join} + " Items b ON no");
    EXPECT_EQ(ReadStep::Done, TakeValue(copied.Step()));
    for (const std::string_view condition : {"0", "+no"}) {
      SCOPED_TRACE(condition);
      ReadStatement preserved =
          PrepareStatement(session, "SELECT 0 AS no FROM Items a " + std::string{join} +
                                        " Items b ON " + std::string{condition});
      const std::size_t rows = join == "FULL JOIN" ? 6U : 3U;
      for (std::size_t index = 0; index < rows; ++index) {
        ASSERT_EQ(ReadStep::Row, TakeValue(preserved.Step()));
        EXPECT_EQ(0, IntegerValue(preserved.row()[0]));
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(preserved.Step()));
    }
  }
}

TEST(ReadSession, ObservesNativeTruthOnlyAfterEffectiveOuterOnRetirement) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const std::string_view sql : {
           "SELECT a.id FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR 1",
           "SELECT 1 AS yes FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR +yes",
           "SELECT b.id,count() FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR 1 GROUP BY b.id HAVING b.id IS NOT NULL",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  }
  for (const std::string_view sql : {
           "SELECT 1 FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR 1 WHERE b.id IS NOT NULL LIMIT 1",
           "SELECT 1 AS yes FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR yes LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, RetainsUnvisitedNativeOuterOnFlagsInReducedJoinInLists) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  struct Join {
    std::string_view operation;
    std::string_view predicate;
  };
  struct Condition {
    std::string_view sql;
    bool overflow;
  };
  const std::array conditions{
      Condition{"1 IN (abs(-9223372036854775808) OR 1,2)", true},
      Condition{"1 IN (coalesce(abs(-9223372036854775808) OR 1,0),2)", true},
      Condition{"coalesce(1 IN (abs(-9223372036854775808) OR 1,2),0)", true},
      Condition{"1 IN (1 IN (abs(-9223372036854775808) OR 1,2),0)", true},
      Condition{"1 IN (abs(-9223372036854775808) OR 1)", false},
      Condition{"(abs(-9223372036854775808) OR 1) IN (1,2)", false},
      Condition{"coalesce(abs(-9223372036854775808) OR 1,0)", false},
      Condition{"1 IN (abs(-9223372036854775808) OR yes,2)", false},
      Condition{"1 IN (abs(-9223372036854775808) OR +yes,2)", true},
      Condition{"1 IN ((SELECT abs(-9223372036854775808) OR 1),2)", false},
  };
  for (const Join join :
       {Join{"LEFT JOIN", "b.id IS NOT NULL"}, Join{"RIGHT JOIN", "a.id IS NOT NULL"},
        Join{"FULL JOIN", "a.id>0 AND b.id>0"}}) {
    for (const Condition condition : conditions) {
      const std::string sql = "SELECT 1 AS yes FROM Items a " + std::string{join.operation} +
                              " Items b ON " + std::string{condition.sql} + " WHERE " +
                              std::string{join.predicate} + " LIMIT 1";
      SCOPED_TRACE(sql);
      ReadStatement statement = PrepareStatement(session, sql);
      const auto step = statement.Step();
      if (condition.overflow) {
        ASSERT_FALSE(step.has_value());
        EXPECT_EQ(ErrorCode::Generic, step.error().code());
        EXPECT_NE(std::string_view::npos, step.error().message().find("integer overflow"));
      } else {
        ASSERT_TRUE(step.has_value()) << step.error().ToString();
        ASSERT_EQ(ReadStep::Row, *step);
        EXPECT_EQ(1, IntegerValue(statement.row()[0]));
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      }
    }
  }
}

TEST(ReadSession, RunsFlagFreeOnGuardsBeforeEvenEmptyPreservingInputs) {
  struct Case {
    std::string_view definition;
    bool bypasses_empty_inputs;
  };
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const std::string_view join : {"LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(join);
    for (const Case test : {Case{"abs(-9223372036854775808)", true},
                            Case{"(SELECT abs(-9223372036854775808))", false}}) {
      SCOPED_TRACE(test.definition);
      const std::string prefix = "SELECT " + std::string{test.definition} +
                                 " AS flag FROM empty_probe_rows a " + std::string{join} +
                                 " empty_probe_rows b ON ";
      ReadStatement copied = PrepareStatement(session, prefix + "flag");
      const auto step = copied.Step();
      if (test.bypasses_empty_inputs) {
        ASSERT_FALSE(step.has_value());
        EXPECT_EQ(ErrorCode::Generic, step.error().code());
        EXPECT_NE(std::string_view::npos, step.error().message().find("integer overflow"));
      } else {
        ASSERT_TRUE(step.has_value()) << step.error().ToString();
        EXPECT_EQ(ReadStep::Done, *step);
      }
      ReadStatement raw = PrepareStatement(session, prefix + std::string{test.definition});
      EXPECT_EQ(ReadStep::Done, TakeValue(raw.Step()));
    }
  }
}

TEST(ReadSession, AppliesCopiedOnTermsAtTheirForwardSourceWithoutChangingTheirOwner) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT c.id=2 AS later FROM Items a LEFT JOIN Items b ON later "
                       "CROSS JOIN Items c ORDER BY a.id,b.id");
  for (int row = 0; row < 9; ++row) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, AppliesFlagFreeOnTermsInsideNullExtensionAndRightReplayBodies) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT coalesce(b.id,0) AS key FROM probe_rows a "
           "LEFT JOIN empty_probe_rows b ON key",
           "SELECT coalesce(a.id,0) AS key FROM empty_probe_rows a "
           "RIGHT JOIN key_rows b ON key",
           "SELECT coalesce(a.id,0) AS key FROM empty_probe_rows a "
           "FULL JOIN key_rows b ON key",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, ExecutesMergedUsingAndNaturalOutputWithoutLosingQualifiedRightNulls) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement using_columns =
      PrepareStatement(session,
                       "SELECT id,a.id,b.id FROM model_rows a LEFT JOIN items b USING(id) "
                       "WHERE a.id<=5 ORDER BY id");
  for (std::int64_t id = 1; id <= 5; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(using_columns.Step()));
    EXPECT_EQ(id, IntegerValue(using_columns.row()[0]));
    EXPECT_EQ(id, IntegerValue(using_columns.row()[1]));
    if (id == 5) {
      EXPECT_EQ(SqlValueType::Null, using_columns.row()[2].type());
    } else {
      EXPECT_EQ(id, IntegerValue(using_columns.row()[2]));
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(using_columns.Step()));
  ReadStatement natural = PrepareStatement(
      session, "SELECT a.id,b.id FROM items a NATURAL LEFT JOIN items b ORDER BY a.id");
  for (std::int64_t id = 1; id <= 4; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(natural.Step()));
    EXPECT_EQ(id, IntegerValue(natural.row()[0]));
    if (id == 3) {
      EXPECT_EQ(SqlValueType::Null, natural.row()[1].type());
    } else {
      EXPECT_EQ(id, IntegerValue(natural.row()[1]));
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(natural.Step()));
}

TEST(ReadSession, PreservesUnmatchedRightRowsAndNeverReplaysWhereRejectedMatches) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT a.id,b.id FROM items a RIGHT JOIN model_rows b ON a.id=b.id "
                       "WHERE b.id<=5 ORDER BY b.id");
  for (std::int64_t id = 1; id <= 5; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[1]));
    if (id == 5) {
      EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
    } else {
      EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  ReadStatement rejected =
      PrepareStatement(session,
                       "SELECT a.id,b.id FROM items a RIGHT JOIN items b ON a.id=b.id "
                       "WHERE a.id IS NULL");
  EXPECT_EQ(ReadStep::Done, TakeValue(rejected.Step()));
}

TEST(ReadSession, PreservesBothFullJoinSidesAndPublishesMergedKeys) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement disjoint = PrepareStatement(
      session, "SELECT count(),count(a.id),count(b.id) FROM items a FULL JOIN items b ON 0");
  ASSERT_EQ(ReadStep::Row, TakeValue(disjoint.Step()));
  EXPECT_EQ(8, IntegerValue(disjoint.row()[0]));
  EXPECT_EQ(4, IntegerValue(disjoint.row()[1]));
  EXPECT_EQ(4, IntegerValue(disjoint.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(disjoint.Step()));
  ReadStatement merged =
      PrepareStatement(session,
                       "SELECT id,a.id,b.id FROM items a FULL JOIN model_rows b USING(id) "
                       "WHERE id<=5 ORDER BY id");
  EXPECT_EQ(std::nullopt, merged.result_columns()[0].declared_type);
  for (std::int64_t id = 1; id <= 5; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(merged.Step()));
    EXPECT_EQ(id, IntegerValue(merged.row()[0]));
    EXPECT_EQ(id, IntegerValue(merged.row()[2]));
    if (id == 5) {
      EXPECT_EQ(SqlValueType::Null, merged.row()[1].type());
    } else {
      EXPECT_EQ(id, IntegerValue(merged.row()[1]));
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(merged.Step()));
}

TEST(ReadSession, ExecutesNativeScalarInExpressionLists) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT 2 IN (1,2,3),4 NOT IN (1,2,NULL),NULL IN (),NULL NOT IN ()");
  ASSERT_EQ(4U, statement.result_columns().size());
  for (std::size_t execution = 0; execution < 2U; ++execution) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(4U, statement.row().size());
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(SqlValueType::Null, statement.row()[1].type());
    EXPECT_EQ(0, IntegerValue(statement.row()[2]));
    EXPECT_EQ(1, IntegerValue(statement.row()[3]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
}

TEST(ReadSession, PreservesNativeInParserRewritesCollationsAndBooleanNameResolution) {
  struct Case {
    std::string_view sql;
    std::vector<std::optional<std::int64_t>> expected;
  };
  const std::array cases{
      Case{.sql = "SELECT absent_column IN (),absent_column NOT IN (),"
                  "(SELECT missing_function()) IN ()",
           .expected = {0, 1, 0}},
      Case{.sql = "SELECT 'a' IN ('A' COLLATE NOCASE),"
                  "'a' IN ('A' COLLATE NOCASE,'b'),"
                  "'a' IN ('A' COLLATE NOCASE,'b','c'),"
                  "'a' COLLATE NOCASE IN ('A','b','c')",
           .expected = {1, 0, 0, 1}},
      Case{.sql = "SELECT 'a' IN (\"A\" COLLATE NOCASE),"
                  "1 IN (1 COLLATE missing,2),1 IN (1 COLLATE missing,2,3)",
           .expected = {0, 1, 1}},
      Case{.sql = "SELECT ((1 IN (1 COLLATE NOCASE,2))||'a')='1A',"
                  "((1 IN (1 COLLATE NOCASE))||'a')='1A'",
           .expected = {1, 1}},
      Case{.sql = "SELECT TRUE,TRUE IN (TRUE),FALSE,FALSE IN (FALSE) FROM booleans",
           .expected = {0, 0, 1, 0}},
      Case{.sql = "SELECT TRUE IN (TRUE,99),FALSE IN (FALSE,99) FROM booleans", .expected = {1, 1}},
      Case{.sql = "SELECT 1 IN (TRUE+x),1 IN (x+TRUE),"
                  "1 IN (abs(TRUE)+x),1 IN (x+abs(TRUE)) FROM booleans,t WHERE x=1",
           .expected = {0, 1, 0, 1}},
      Case{.sql = "SELECT 'abc' IS (abs(1) IN ()),'abc' IS (1 IN ())", .expected = {0, 1}},
      Case{.sql = "SELECT coalesce((SELECT 1,2),0) IN (),"
                  "coalesce(1 COLLATE missing,0) IN ()",
           .expected = {0, 0}},
      Case{.sql = "SELECT 2 IN (+(SELECT x FROM t WHERE x IS NOT NULL)),"
                  "2 IN ((SELECT x FROM t WHERE x IS NOT NULL),99)",
           .expected = {0, 0}},
      Case{.sql = "SELECT 3 IN (1,NULL),3 NOT IN (1,NULL),NULL IN (1,2,3)",
           .expected = {std::nullopt, std::nullopt, std::nullopt}},
      Case{.sql = "SELECT 1 IN (1,abs(-9223372036854775808)),"
                  "abs(-9223372036854775808) IN ()",
           .expected = {1, 0}},
  };
  ReadSession session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    auto statement = PrepareStatement(session, test_case.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(test_case.expected.size(), statement.row().size());
    for (std::size_t index = 0; index < test_case.expected.size(); ++index) {
      if (test_case.expected[index].has_value()) {
        EXPECT_EQ(*test_case.expected[index], IntegerValue(statement.row()[index]));
      } else {
        EXPECT_EQ(SqlValueType::Null, statement.row()[index].type());
      }
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, RejectsNormalizedInConstructionOverflowBeforeAnEmptyListCanDeleteIt) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  const auto query = [](std::size_t singletons) {
    std::string sql = "SELECT 1";
    for (std::size_t index = 0; index < singletons; ++index) {
      sql += " IN (1)";
    }
    return sql;
  };
  const auto rejected =
      session.Prepare(Utf8View{query(kMaximumExpressionConstructionDepth - 1U) + " IN ()"});
  EXPECT_FALSE(rejected.has_value());
  auto admitted =
      PrepareStatement(session, query(kMaximumExpressionConstructionDepth - 2U) + " IN ()");
  ASSERT_EQ(ReadStep::Row, TakeValue(admitted.Step()));
  EXPECT_EQ(0, IntegerValue(admitted.row()[0]));
  auto discarded = PrepareStatement(session, "SELECT absent_column IN (1) IN ()");
  ASSERT_EQ(ReadStep::Row, TakeValue(discarded.Step()));
  EXPECT_EQ(0, IntegerValue(discarded.row()[0]));
  EXPECT_FALSE(session
                   .Prepare(Utf8View{"SELECT (" + query(kMaximumExpressionConstructionDepth - 2U) +
                                     ") IN ()"})
                   .has_value());
  constexpr std::size_t kUnaryPrefixes = 400;
  constexpr std::size_t kAdditionalSingletons =
      kMaximumExpressionConstructionDepth - kUnaryPrefixes - 2U;
  std::string folded = "SELECT 1 IN (" + std::string(kUnaryPrefixes, '+') + "1)";
  for (std::size_t index = 0; index < kAdditionalSingletons; ++index) {
    folded += " IN (1)";
  }
  auto unary = PrepareStatement(session, folded + " IN ()");
  ASSERT_EQ(ReadStep::Row, TakeValue(unary.Step()));
  EXPECT_EQ(0, IntegerValue(unary.row()[0]));
}

TEST(ReadSession, PreservesNativeCollateConstructionHeightAfterValidatingItsOperand) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  std::string operand = "1 IN (1 IN (1))";
  constexpr std::size_t kNestedSingletonHeight = 5;
  for (std::size_t index = kNestedSingletonHeight; index < kMaximumExpressionConstructionDepth;
       ++index) {
    operand += " IN (1)";
  }
  const auto collate = [](const std::string& value) {
    return "SELECT (NOT ((" + value + ") COLLATE BINARY)) IN ()";
  };
  auto admitted = PrepareStatement(session, collate(operand));
  ASSERT_EQ(ReadStep::Row, TakeValue(admitted.Step()));
  EXPECT_EQ(0, IntegerValue(admitted.row()[0]));
  const auto rejected = session.Prepare(Utf8View{collate(operand + " IN (1)")});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
}

TEST(ReadSession, PreservesNativeFunctionAttachmentConstructionHeights) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  std::string operand = "1 IN (1 IN (1))";
  constexpr std::size_t kNestedSingletonHeight = 5;
  for (std::size_t index = kNestedSingletonHeight; index < kMaximumExpressionConstructionDepth;
       ++index) {
    operand += " IN (1)";
  }
  for (const std::string& sql : {"SELECT sum(1) FILTER (WHERE " + operand + ") IN ()",
                                 "SELECT sum(1 ORDER BY " + operand + ") IN ()"}) {
    auto statement = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  }
}

TEST(ReadSession, PreservesNativeCollateFunctionAndAggregatePresence) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto scalar = PrepareStatement(session, "SELECT missing_function() COLLATE BINARY IN ()");
  ASSERT_EQ(ReadStep::Row, TakeValue(scalar.Step()));
  EXPECT_EQ(0, IntegerValue(scalar.row()[0]));
  auto aggregate = PrepareStatement(session, "SELECT sum(x) COLLATE BINARY IN () FROM t");
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(ReadStep::Row, TakeValue(aggregate.Step()));
    EXPECT_EQ(0, IntegerValue(aggregate.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(aggregate.Step()));
}

TEST(ReadSession, PreservesNativeInInducedAndDeletionAndIntegerConstantIdentity) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement =
      PrepareStatement(session,
                       "SELECT (1 IN ()) AND absent_column,absent_column AND (1 IN ()),"
                       "((1 IN ()) AND absent_column) AND another_column,"
                       "'abc' IS ((1 IN ()) AND absent_column),1 IN ((1 IN ()) AND absent_column),"
                       "(1 IN ()) AND (SELECT missing_function()),"
                       "(1 IN ()) AND (missing_function() COLLATE BINARY)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(7U, statement.row().size());
  for (const auto& value : statement.row()) {
    EXPECT_EQ(0, IntegerValue(value));
  }
  auto parameters = PrepareStatement(session, "SELECT ?9 AND (1 IN ())");
  EXPECT_EQ(9U, parameters.parameter_count());
  ASSERT_EQ(ReadStep::Row, TakeValue(parameters.Step()));
  EXPECT_EQ(0, IntegerValue(parameters.row()[0]));
  for (const std::string_view sql : {
           "SELECT (1 IN ()) AND missing_function()",
           "SELECT (1 NOT IN ()) OR absent_column",
           "SELECT ((1 IN ()) COLLATE BINARY) AND absent_column",
       }) {
    EXPECT_FALSE(session.Prepare(Utf8View{sql}).has_value());
  }
}

TEST(ReadSession, PreservesNativeIntegerZeroFlagsBeforeInClassification) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view operand : {"0", "00", "0x0", "0X00000000000000000000", "(0)"}) {
    SCOPED_TRACE(operand);
    const std::string sql =
        "SELECT 1 IN (1," + std::string{operand} + " AND x,abs(-9223372036854775808)) FROM t";
    auto prepared = session.Prepare(Utf8View{sql});
    ASSERT_TRUE(prepared.has_value()) << sql;
    ASSERT_TRUE(prepared->statement.has_value());
    auto statement = std::move(*prepared->statement);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  }
  for (const std::string_view operand :
       {"0_0", "0_1", "0x0_0", "0.0", "0e0", "+0", "-0", "0 COLLATE BINARY"}) {
    SCOPED_TRACE(operand);
    const std::string sql =
        "SELECT 1 IN (1," + std::string{operand} + " AND x,abs(-9223372036854775808)) FROM t";
    auto prepared = session.Prepare(Utf8View{sql});
    ASSERT_TRUE(prepared.has_value()) << sql;
    ASSERT_TRUE(prepared->statement.has_value());
    auto statement = std::move(*prepared->statement);
    for (std::size_t row = 0; row < 3U; ++row) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  auto deleted =
      PrepareStatement(session, "SELECT 1 IN (0 AND absent_column),(0x10000000000000000) IN ()");
  ASSERT_EQ(ReadStep::Row, TakeValue(deleted.Step()));
  EXPECT_EQ(0, IntegerValue(deleted.row()[0]));
  EXPECT_EQ(0, IntegerValue(deleted.row()[1]));
}

TEST(ReadSession, PreservesNativeNullTestFoldedConstructionHeights) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  std::string sql = "SELECT 1 IN (1 IS NULL)";
  constexpr std::size_t kLeadingExpressionHeight = 3;
  for (std::size_t index = kLeadingExpressionHeight; index < kMaximumExpressionConstructionDepth;
       ++index) {
    sql += " IN (1)";
  }
  auto statement = PrepareStatement(session, sql + " IN ()");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
}

TEST(ReadSession, RetainsNativeFunctionConstructorLimitsBeforeInDeletion) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  const auto query = [](std::size_t arguments) {
    std::string sql = "SELECT missing_function(";
    for (std::size_t index = 0; index < arguments; ++index) {
      sql += index == 0U ? "1" : ",1";
    }
    return sql + ") COLLATE BINARY IN ()";
  };
  constexpr std::size_t kMaximumArguments = BindOptions{}.maximum_function_arguments;
  const auto rejected = session.Prepare(Utf8View{query(kMaximumArguments + 1U)});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  auto admitted = PrepareStatement(session, query(kMaximumArguments));
  ASSERT_EQ(ReadStep::Row, TakeValue(admitted.Step()));
  EXPECT_EQ(0, IntegerValue(admitted.row()[0]));
}

TEST(ReadSession, KeepsInConstructorNullTestsSeparateFromQuotedColumnResolution) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement = PrepareStatement(session, "SELECT \"x\" IS NULL,x IN (1,2,3) FROM t");
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(row == 2U ? 1 : 0, IntegerValue(statement.row()[0]));
    if (row == 2U) {
      EXPECT_EQ(SqlValueType::Null, statement.row()[1].type());
    } else {
      EXPECT_EQ(1, IntegerValue(statement.row()[1]));
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  auto filtered = PrepareStatement(
      session, "SELECT x FROM t WHERE \"x\" IS NULL AND (x IN (1,2,NULL)) IS NULL");
  ASSERT_EQ(ReadStep::Row, TakeValue(filtered.Step()));
  EXPECT_EQ(SqlValueType::Null, filtered.row()[0].type());
  EXPECT_EQ(ReadStep::Done, TakeValue(filtered.Step()));
}

TEST(ReadSession, DoesNotRewriteInBooleansInsideFilteredAggregateArguments) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  auto statement = PrepareStatement(
      session, "SELECT 1 IN (sum(TRUE) FILTER(WHERE TRUE>=0)),1 IN (sum(TRUE)) FROM booleans");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
}

TEST(ReadSession, RetainsNativeInAggregateGroupingAndCorrelatedProducerSemantics) {
  ReadSession session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {"SELECT sum(x) IN (),sum(x) NOT IN () FROM t",
                                     "SELECT sum(x) IN (),sum(x) NOT IN () FROM empty"}) {
    auto statement = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    EXPECT_EQ(1, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  auto correlated = PrepareStatement(session, "SELECT x,(SELECT x IN (1,2,3)) FROM t");
  for (const std::optional<std::int64_t> x :
       {std::optional<std::int64_t>{1}, std::optional<std::int64_t>{2},
        std::optional<std::int64_t>{}}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(correlated.Step()));
    if (x.has_value()) {
      EXPECT_EQ(*x, IntegerValue(correlated.row()[0]));
      EXPECT_EQ(1, IntegerValue(correlated.row()[1]));
    } else {
      EXPECT_EQ(SqlValueType::Null, correlated.row()[1].type());
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(correlated.Step()));
  auto grouped =
      PrepareStatement(session, "SELECT x IN (1,2,3),count() FROM t GROUP BY 1 ORDER BY 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(grouped.Step()));
  EXPECT_EQ(SqlValueType::Null, grouped.row()[0].type());
  EXPECT_EQ(1, IntegerValue(grouped.row()[1]));
  ASSERT_EQ(ReadStep::Row, TakeValue(grouped.Step()));
  EXPECT_EQ(1, IntegerValue(grouped.row()[0]));
  EXPECT_EQ(2, IntegerValue(grouped.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(grouped.Step()));
  auto joined = PrepareStatement(session, "SELECT count() FROM t a JOIN t b ON a.x IN (b.x,99)");
  ASSERT_EQ(ReadStep::Row, TakeValue(joined.Step()));
  EXPECT_EQ(2, IntegerValue(joined.row()[0]));
}

TEST(ReadSession, RebuildsNativeInParameterSetsOnResetInBothTemporaryModes) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    auto session = TakeValue(ReadSession::Open(
        MembershipFixturePath().string(),
        ReadSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}));
    auto statement = PrepareStatement(session, "SELECT ?1 IN (?2,?3,?4),?1 NOT IN (?2,?3,?4)");
    EXPECT_EQ(4U, statement.parameter_count());
    const auto execute = [&](const SqlValue& left, const std::array<SqlValue, 3>& values,
                             std::optional<std::int64_t> expected) {
      RequireStatus(statement.Bind(1, left));
      for (std::size_t index = 0; index < values.size(); ++index) {
        RequireStatus(statement.Bind(index + 2U, values[index]));
      }
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      if (expected.has_value()) {
        EXPECT_EQ(*expected, IntegerValue(statement.row()[0]));
        EXPECT_EQ(1 - *expected, IntegerValue(statement.row()[1]));
      } else {
        EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
        EXPECT_EQ(SqlValueType::Null, statement.row()[1].type());
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Reset());
    };
    execute(SqlValue::Integer(3),
            {SqlValue::Integer(1), SqlValue::Integer(2), SqlValue::Integer(3)}, 1);
    execute(SqlValue::Integer(3), {SqlValue::Integer(1), SqlValue::Integer(2), SqlValue{}},
            std::nullopt);
    execute(SqlValue{}, {SqlValue::Integer(1), SqlValue::Integer(2), SqlValue::Integer(3)},
            std::nullopt);
    execute(SqlValue::Text("3"), {SqlValue::Integer(1), SqlValue::Integer(2), SqlValue::Integer(3)},
            0);
    execute(SqlValue::Real(3.0), {SqlValue::Integer(1), SqlValue::Integer(2), SqlValue::Integer(3)},
            1);
  }
}

TEST(ReadSession, PreservesNativeInPrepareAndLateErrorBoundaries) {
  auto session = TakeValue(ReadSession::Open(MembershipFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT missing_function() IN ()",
           "SELECT 1 IN (1 COLLATE missing)",
           "SELECT 1 IN no_such_table",
           "SELECT (1,2) IN ((1,2))",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_FALSE(session.Prepare(Utf8View{sql}).has_value());
  }
  {
    auto stmt = PrepareStatement(session, "SELECT 1 IN empty, 1 NOT IN empty, NULL IN empty");
    ASSERT_EQ(ReadStep::Row, TakeValue(stmt.Step()));
    EXPECT_EQ(0, IntegerValue(stmt.row()[0]));
    EXPECT_EQ(1, IntegerValue(stmt.row()[1]));
    EXPECT_EQ(0, IntegerValue(stmt.row()[2]));
  }
  for (const std::string_view sql : {
           "SELECT 1 IN (1,abs(-9223372036854775808),3)",
           "SELECT NULL IN (1,abs(-9223372036854775808))",
           "SELECT sum(abs(-9223372036854775808)) IN () FROM t",
       }) {
    SCOPED_TRACE(sql);
    auto statement = PrepareStatement(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  }
}

TEST(ReadSession, ExecutesScalarAndExistsQueriesThroughPrivateReadCalls) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT (SELECT id FROM items ORDER BY id DESC),"
                                             "EXISTS(SELECT abs(-9223372036854775808) FROM items)");
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("INTEGER", statement.result_columns()[0].declared_type);
  EXPECT_EQ(std::nullopt, statement.result_columns()[1].declared_type);
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(4, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(4, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
}

TEST(ReadSession, ExecutesSourceCorrelatedScalarAndExistsPerOuterRow) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT o.id,o.name,(SELECT o.name),"
                       "(SELECT i.id FROM model_rows i WHERE i.id=o.id),"
                       "EXISTS(SELECT 1 FROM model_rows i WHERE i.id=o.id AND i.id>?1) "
                       "FROM items o ORDER BY o.id");
  ASSERT_EQ(5U, statement.result_columns().size());
  EXPECT_EQ("TEXT", statement.result_columns()[2].declared_type);
  EXPECT_EQ("INTEGER", statement.result_columns()[3].declared_type);
  for (const std::int64_t threshold : {2, 3}) {
    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Integer(threshold)));
    for (std::int64_t id = 1; id <= 4; ++id) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      ASSERT_EQ(5U, statement.row().size());
      EXPECT_EQ(id, IntegerValue(statement.row()[0]));
      EXPECT_EQ(statement.row()[1].type(), statement.row()[2].type());
      if (statement.row()[1].type() == SqlValueType::Text) {
        EXPECT_EQ(TextValue(statement.row()[1]), TextValue(statement.row()[2]));
      } else {
        EXPECT_EQ(SqlValueType::Null, statement.row()[2].type());
      }
      EXPECT_EQ(id, IntegerValue(statement.row()[3]));
      EXPECT_EQ(id > threshold ? 1 : 0, IntegerValue(statement.row()[4]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, ExecutesOuterExpressionAliasesInNestedConsumers) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT o.id+?1 AS shifted FROM items o "
                                             "WHERE (SELECT shifted)>?2 ORDER BY o.id");
  RequireStatus(statement.Bind(1, SqlValue::Integer(10)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(12)));
  for (const std::int64_t value : {13, 14}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(1U, statement.row().size());
    EXPECT_EQ(value, IntegerValue(statement.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RequiresOnlyExecutedOuterAliasComparisonsToResolveCollations) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  const auto live = session.Prepare(
      Utf8View{"SELECT EXISTS(SELECT (1 COLLATE missing)=2 AS x WHERE (SELECT x)=0)"});
  ASSERT_FALSE(live.has_value());
  EXPECT_EQ(ErrorCode::Generic, live.error().code());

  ReadStatement ignored =
      PrepareStatement(session,
                       "SELECT EXISTS(SELECT (1 COLLATE missing)=2 AS x WHERE EXISTS(SELECT x)),"
                       "EXISTS(SELECT 1 COLLATE missing AS x WHERE (SELECT x)=1)");
  ASSERT_EQ(ReadStep::Row, TakeValue(ignored.Step()));
  ASSERT_EQ(2U, ignored.row().size());
  EXPECT_EQ(1, IntegerValue(ignored.row()[0]));
  EXPECT_EQ(1, IntegerValue(ignored.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(ignored.Step()));

  ReadStatement inherited =
      PrepareStatement(session, "SELECT name AS x FROM items WHERE (SELECT x='ALPHA')");
  ASSERT_EQ(ReadStep::Row, TakeValue(inherited.Step()));
  EXPECT_EQ("alpha", TextValue(inherited.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(inherited.Step()));
  ReadStatement scalar =
      PrepareStatement(session, "SELECT name AS x FROM items WHERE (SELECT x)='ALPHA'");
  EXPECT_EQ(ReadStep::Done, TakeValue(scalar.Step()));
}

TEST(ReadSession, CapturesMergedAndQualifiedFullJoinValuesIncludingNullRows) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT a.id,b.id,score,(SELECT score),a.score,(SELECT a.score),"
                       "b.score,(SELECT b.score) FROM items a FULL JOIN items b USING(score) "
                       "ORDER BY coalesce(a.id,b.id),a.id");
  bool saw_left_only = false;
  bool saw_right_only = false;
  std::size_t rows = 0;
  while (TakeValue(statement.Step()) == ReadStep::Row) {
    ++rows;
    saw_right_only = saw_right_only || statement.row()[0].type() == SqlValueType::Null;
    saw_left_only = saw_left_only || statement.row()[1].type() == SqlValueType::Null;
    for (const std::size_t field : {2U, 4U, 6U}) {
      const SqlValue& direct = statement.row()[field];
      const SqlValue& captured = statement.row()[field + 1U];
      EXPECT_EQ(direct.type(), captured.type());
      if (direct.type() != SqlValueType::Null) {
        EXPECT_EQ(direct.real_value(), captured.real_value());
      }
    }
  }
  EXPECT_GT(rows, 4U);
  EXPECT_TRUE(saw_left_only);
  EXPECT_TRUE(saw_right_only);
}

TEST(ReadSession, IgnoresExistsDistinctProjectionWithoutIgnoringBinding) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT EXISTS(SELECT DISTINCT abs(-9223372036854775808) FROM items),"
                       "EXISTS(SELECT DISTINCT 1 COLLATE missing FROM items)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT EXISTS(SELECT missing FROM items)"}).has_value());
}

TEST(ReadSession, BindsButDoesNotExecuteIgnoredExistsOrdering) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT EXISTS(SELECT 1 FROM items ORDER BY abs(-9223372036854775808)),"
                       "EXISTS(SELECT 1 FROM items WHERE 0 ORDER BY sum(9223372036854775807)),"
                       "EXISTS(SELECT 1 ORDER BY 1 COLLATE missing)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(0, IntegerValue(statement.row()[1]));
  EXPECT_EQ(1, IntegerValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT EXISTS(SELECT 1 ORDER BY missing)"}).has_value());
}

TEST(ReadSession, OnlyNameBindsDiscardedNestedExistsExpressions) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT EXISTS(SELECT (SELECT 1,2)),"
                       "EXISTS(SELECT (SELECT 1 ORDER BY 1 COLLATE missing)),"
                       "EXISTS(SELECT (SELECT DISTINCT 1 COLLATE missing)),"
                       "EXISTS(SELECT 1 ORDER BY (SELECT 1,2)),"
                       "EXISTS(SELECT 1 FROM items ORDER BY sum((SELECT 1,2))),"
                       "EXISTS(SELECT (1 COLLATE missing)=2)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(6U, statement.row().size());
  for (const SqlValue& value : statement.row()) {
    EXPECT_EQ(1, IntegerValue(value));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT (SELECT missing))",
           "SELECT EXISTS(SELECT sum((SELECT 1,2)) FROM items)",
           "SELECT EXISTS(SELECT (SELECT 1,2) AS x FROM items GROUP BY x)",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  }
}

TEST(ReadSession, ResetsDeferredAggregateReplayAfterStatementMoves) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  std::string sql =
      "SELECT EXISTS(SELECT ?1 AS Id ORDER BY (SELECT sum(abs(Id)+o.Id))) FROM items o";
  ReadStatement statement = PrepareStatement(session, sql);
  sql.assign(sql.size(), 'x');
  RequireStatus(statement.Bind(1, SqlValue::Integer(7)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));

  ReadStatement moved = std::move(statement);
  RequireStatus(moved.Reset());
  RequireStatus(moved.Bind(1, SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  const auto failed = moved.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  const auto reset = moved.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Generic, reset.error().code());

  RequireStatus(moved.Bind(1, SqlValue::Integer(3)));
  ASSERT_EQ(ReadStep::Row, TakeValue(moved.Step()));
  EXPECT_EQ(1, IntegerValue(moved.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(moved.Step()));
  RequireStatus(moved.Finalize());
}
}  // namespace
}  // namespace modern_sqlite
