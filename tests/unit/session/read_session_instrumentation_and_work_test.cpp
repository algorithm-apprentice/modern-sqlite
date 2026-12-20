#include "tests/unit/session/read_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace read_session_test_support;

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
TEST(ReadSession, RecordsOuterExpressionAliasFixedWorkBaseline) {
  for (const bool source_value : {false, true}) {
    for (const std::int64_t outer_rows : {1, 8, 32}) {
      SCOPED_TRACE(source_value);
      SCOPED_TRACE(outer_rows);
      ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
      const std::string definition = source_value ? "o.id+1" : "1";
      ReadStatement statement =
          PrepareStatement(session, "SELECT " + definition +
                                        " AS x FROM model_rows o "
                                        "WHERE o.id<=?1 AND (SELECT (SELECT x))>0 ORDER BY o.id");
      RequireStatus(statement.Bind(1, SqlValue::Integer(outer_rows)));
      instrumentation::CounterCollection work;
      {
        const instrumentation::ScopedCounterCollection scope{work};
        for (std::int64_t id = 1; id <= outer_rows; ++id) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          ASSERT_EQ(1U, statement.row().size());
          EXPECT_EQ(source_value ? id + 1 : 1, IntegerValue(statement.row()[0]));
        }
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      }
      const std::string prefix =
          std::string{source_value ? "source_" : "constant_"} + std::to_string(outer_rows) + "_";
      for (const auto counter :
           {instrumentation::Counter::VmInstructions, instrumentation::Counter::PagesRead,
            instrumentation::Counter::BytesCopied}) {
        RecordProperty(prefix + std::string{instrumentation::CounterName(counter)},
                       std::to_string(work.Value(counter)));
      }
      EXPECT_GT(work.Value(instrumentation::Counter::VmInstructions), 0U);
    }
  }
}

TEST(ReadSession, RecordsSourceCorrelatedScalarAndExistsFixedWorkBaseline) {
  struct Case {
    std::string_view name;
    std::string_view projection;
    bool grouped = false;
  };
  for (const Case& test_case :
       {Case{.name = "transitive", .projection = "(SELECT (SELECT o.id)),EXISTS(SELECT o.label)"},
        Case{.name = "point",
             .projection = "(SELECT i.id FROM model_rows i WHERE i.id=o.id),"
                           "EXISTS(SELECT 1 FROM model_rows i WHERE i.id=o.id)"},
        Case{.name = "grouped",
             .projection = "(SELECT sum(i.id) FROM model_rows i WHERE i.id<=o.id "
                           "GROUP BY i.id%2 ORDER BY 1 DESC),"
                           "EXISTS(SELECT 1 FROM model_rows i WHERE i.id>o.id)",
             .grouped = true}}) {
    for (const std::int64_t outer_rows : {1, 8, 32}) {
      SCOPED_TRACE(test_case.name);
      SCOPED_TRACE(outer_rows);
      ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
      ReadStatement statement =
          PrepareStatement(session, "SELECT o.id," + std::string{test_case.projection} +
                                        " FROM model_rows o WHERE o.id<=?1 ORDER BY o.id");
      RequireStatus(statement.Bind(1, SqlValue::Integer(outer_rows)));
      instrumentation::CounterCollection work;
      {
        const instrumentation::ScopedCounterCollection scope{work};
        for (std::int64_t id = 1; id <= outer_rows; ++id) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          ASSERT_EQ(3U, statement.row().size());
          EXPECT_EQ(id, IntegerValue(statement.row()[0]));
          EXPECT_EQ(test_case.grouped ? (id + 1) * (id + 1) / 4 : id,
                    IntegerValue(statement.row()[1]));
          EXPECT_EQ(test_case.grouped && id == 32 ? 0 : 1, IntegerValue(statement.row()[2]));
        }
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      }
      const std::string prefix =
          std::string{test_case.name} + "_" + std::to_string(outer_rows) + "_";
      for (const auto counter :
           {instrumentation::Counter::VmInstructions, instrumentation::Counter::PagesRead,
            instrumentation::Counter::BytesCopied}) {
        RecordProperty(prefix + std::string{instrumentation::CounterName(counter)},
                       std::to_string(work.Value(counter)));
      }
      EXPECT_GT(work.Value(instrumentation::Counter::VmInstructions), 0U);
    }
  }
}

TEST(ReadSession, BoundsJoinedCoveringEqualityWorkByIndexedPrefixes) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT count() FROM items a JOIN items b ON b.category=a.category WHERE a.id=1");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 256U);
}

TEST(ReadSession, BoundsJoinedNoncoveringEqualityWorkByIndexedPrefixes) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT count(b.payload) FROM items a JOIN items b ON b.category=a.category WHERE a.id=1");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 256U);
}

TEST(ReadSession, BoundsJoinedCoveringRangeWorkByIndexedIntervals) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT count(b.id) FROM items a JOIN items b "
                       "ON b.category>=a.category AND b.category<=a.category WHERE a.id=1");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 256U);
}

TEST(ReadSession, BoundsJoinedNoncoveringRangeWorkByIndexedIntervals) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT count(b.payload) FROM items a JOIN items b "
                       "ON b.category>=a.category AND b.category<=a.category WHERE a.id=1");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 256U);
}

TEST(ReadSession, BoundsJoinedRowIdWorkByItsParameterizedInterval) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT count(b.payload) FROM items a CROSS JOIN items b "
                       "WHERE a.id=1 AND b.id>=a.id AND b.id<=a.id+1");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(2, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const auto instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 256U);
}

TEST(ReadSession, BoundsJoinedEqualityWorkByPointPositionedPrefixes) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session, "SELECT count() FROM model_rows a JOIN model_rows b ON b.id=a.id");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(32, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 1024U);
}

TEST(ReadSession, BoundsDeterministicFunctionJoinedRowidWorkByPointPrefixes) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT count() FROM model_rows a JOIN model_rows b ON b.id=abs(a.id)+1000");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 1024U);
}

TEST(ReadSession, BoundsComputedFullJoinWorkByPointPositionedPrefixes) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT a.id,b.id,(SELECT coalesce(a.id,b.id)),(SELECT a.value),(SELECT b.nullable) "
      "FROM model_rows a FULL JOIN model_rows b "
      "ON b.id=a.id+?3 AND a.id<=?1 AND b.id<=?2 "
      "WHERE (a.id<=?1 OR a.id IS NULL) AND (b.id<=?2 OR b.id IS NULL) "
      "ORDER BY a.id IS NULL,a.id,b.id");
  RequireStatus(statement.Bind(1, SqlValue::Integer(8)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(8)));
  RequireStatus(statement.Bind(3, SqlValue::Integer(1)));
  constexpr std::array<std::array<std::optional<std::int64_t>, 5>, 9> kExpected{{
      {1, 2, 1, -31, 20},
      {2, 3, 2, -29, 30},
      {3, 4, 3, -23, std::nullopt},
      {4, 5, 4, -19, 50},
      {5, 6, 5, -17, 60},
      {6, 7, 6, -13, std::nullopt},
      {7, 8, 7, -11, 80},
      {8, std::nullopt, 8, -7, std::nullopt},
      {std::nullopt, 1, 1, std::nullopt, std::nullopt},
  }};
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    for (const auto& expected : kExpected) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      ASSERT_EQ(expected.size(), statement.row().size());
      for (std::size_t field = 0; field < expected.size(); ++field) {
        EXPECT_EQ(expected[field], statement.row()[field].integer_value());
        if (!expected[field].has_value()) {
          EXPECT_EQ(SqlValueType::Null, statement.row()[field].type());
        }
      }
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const auto instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 4096U);
}

TEST(ReadSession, RecordsUnindexedJoinedEqualityScalingBaseline) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  for (const std::int64_t outer_rows : {1, 8, 32}) {
    SCOPED_TRACE(outer_rows);
    const std::string predicate =
        outer_rows == 1 ? "a.id=1" : "a.id<=" + std::to_string(outer_rows);
    ReadStatement statement = PrepareStatement(session,
                                               "SELECT count(b.id) FROM items a JOIN items b "
                                               "ON b.payload=a.payload WHERE " +
                                                   predicate);
    instrumentation::CounterCollection work;
    {
      const instrumentation::ScopedCounterCollection scope{work};
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(outer_rows, IntegerValue(statement.row()[0]));
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    }
    RecordProperty("vm_instructions_" + std::to_string(outer_rows),
                   std::to_string(work.Value(instrumentation::Counter::VmInstructions)));
  }
}

TEST(ReadSession, BoundsAutomaticJoinedEqualityWorkByOneMaterialization) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT count(b.id) FROM items a JOIN items b "
                                             "ON b.payload=a.payload WHERE a.id<=32");
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(32, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  const std::uint64_t instructions = work.Value(instrumentation::Counter::VmInstructions);
  RecordProperty("vm_instructions", std::to_string(instructions));
  EXPECT_LT(instructions, 100000U);
}

TEST(ReadSession, CapturesAggregateLifecycleAndSharedTemporaryPeaks) {
  using instrumentation::AggregateWorkMetric;
  using instrumentation::ProbeCollectionKind;
  using instrumentation::ProbeCounterCollection;
  using instrumentation::ScopedProbeCounterCollection;
  constexpr ByteCount kBudget{64U * 1024U};
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::Memory,
              .sorter_memory_threshold = kBudget,
          },
  };
  ReadSession session =
      TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string(), options));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT nullable IS NULL,count(),group_concat(label ORDER BY id DESC),"
      "count(DISTINCT value<0) FROM model_rows GROUP BY nullable IS NULL ORDER BY 1");
  ProbeCounterCollection work{ProbeCollectionKind::AggregateWork};
  {
    const ScopedProbeCounterCollection scope{work};
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  EXPECT_EQ(3U, work.Value(AggregateWorkMetric::Open));
  EXPECT_EQ(68U, work.Value(AggregateWorkMetric::Step));
  EXPECT_EQ(6U, work.Value(AggregateWorkMetric::Finalize));
  EXPECT_EQ(3U, work.Value(AggregateWorkMetric::Reset));
  EXPECT_EQ(3U, work.Value(AggregateWorkMetric::Close));
  EXPECT_GT(work.Value(AggregateWorkMetric::RetainedBytesPeak), 0U);
  EXPECT_LE(work.Value(AggregateWorkMetric::RetainedBytesPeak), kBudget.value());
  EXPECT_EQ(0U, work.Value(AggregateWorkMetric::LiveFilesPeak));
  EXPECT_EQ(0U, work.Value(AggregateWorkMetric::FileAcquisitions));
}

TEST(ReadSession, CapturesActualSharedSorterSpillWrites) {
  using instrumentation::AggregateWorkMetric;
  using instrumentation::ProbeCollectionKind;
  using instrumentation::ProbeCounterCollection;
  using instrumentation::ScopedProbeCounterCollection;
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = ByteCount{2048},
          },
  };
  ReadSession session =
      TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string(), options));
  ReadStatement statement = PrepareStatement(session, kSpillingAggregateCompoundSql);
  ProbeCounterCollection work{ProbeCollectionKind::AggregateWork};
  {
    const ScopedProbeCounterCollection scope{work};
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  EXPECT_GT(work.Value(AggregateWorkMetric::SorterSpillWrites), 0U);
  EXPECT_GT(work.Value(AggregateWorkMetric::LiveFilesPeak), 0U);
  EXPECT_LE(work.Value(AggregateWorkMetric::LiveFilesPeak), 2U);
}
#endif

TEST(ReadSession, CleansSpilledAggregateCompoundFilesOnEarlyStop) {
  constexpr ByteCount kFileBudget{2048};
  const auto state = std::make_shared<TemporaryFileState>();
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = kFileBudget,
          },
  };
  ReadSession session =
      TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                  ReadCompatibilityFixturePath().string(), options));
  ReadStatement statement = PrepareStatement(session, kSpillingAggregateCompoundSql);

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(21, IntegerValue(statement.row()[0]));
  EXPECT_GT(state->open_count, 0U);
  EXPECT_LE(state->peak_live_count, 2U);
  RequireStatus(statement.Reset());
  EXPECT_EQ(0U, state->live_count);

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(21, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  EXPECT_EQ(0U, state->live_count);
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, RecoversAggregateCompoundAfterInjectedSpillFailure) {
  constexpr ByteCount kFileBudget{2048};
  const auto state = std::make_shared<TemporaryFileState>();
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = kFileBudget,
          },
  };
  ReadSession session =
      TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                  ReadCompatibilityFixturePath().string(), options));
  ReadStatement statement = PrepareStatement(session, kSpillingAggregateCompoundSql);
  state->writes_until_failure = 0U;

  const auto failed = statement.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_GT(state->open_count, 0U);
  EXPECT_LE(state->peak_live_count, 2U);
  EXPECT_EQ(0U, state->live_count);

  const Status reset = statement.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(21, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  EXPECT_EQ(0U, state->live_count);
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, RebindsNumericTextAggregatesWithoutChangingInputTypes) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session, "SELECT sum(?1),typeof(?1),total(?1),avg(?1),?1");
  struct Case {
    std::string_view bytes;
    SqlValueType type;
    std::int64_t integer = 0;
    double real = 0.0;
    bool blob = false;
  };
  const std::array cases{
      Case{.bytes = std::string_view{"1\0e2", 4},
           .type = SqlValueType::Integer,
           .integer = 1,
           .real = 1.0},
      Case{.bytes = std::string_view{"9007199254740992\0x", 18},
           .type = SqlValueType::Real,
           .real = 9007199254740992.0},
      Case{.bytes = std::string_view{"-2251799813685248\0x", 19},
           .type = SqlValueType::Integer,
           .integer = -2251799813685248,
           .real = -2251799813685248.0},
      Case{.bytes = std::string_view{"2251799813685248\0x", 18},
           .type = SqlValueType::Real,
           .real = 2251799813685248.0},
      Case{.bytes = std::string_view{"1.0\0x", 5}, .type = SqlValueType::Real, .real = 1.0},
      Case{.bytes = std::string_view{"1e\0x", 4}, .type = SqlValueType::Real, .real = 1.0},
      Case{.bytes = {}, .type = SqlValueType::Real},
      Case{.bytes = std::string_view{"1\0e2", 4},
           .type = SqlValueType::Real,
           .real = 1.0,
           .blob = true},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.bytes);
    RequireStatus(statement.Bind(1, test.blob
                                        ? SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(test.bytes)))
                                        : SqlValue::Text(std::string{test.bytes})));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(5U, statement.row().size());
    EXPECT_EQ(test.type, statement.row()[0].type());
    if (test.type == SqlValueType::Integer) {
      EXPECT_EQ(test.integer, statement.row()[0].integer_value());
    } else {
      EXPECT_EQ(test.real, statement.row()[0].real_value());
    }
    EXPECT_EQ(test.blob ? "blob" : "text", TextValue(statement.row()[1]));
    EXPECT_EQ(test.real, statement.row()[2].real_value());
    EXPECT_EQ(test.real, statement.row()[3].real_value());
    if (test.blob) {
      ASSERT_TRUE(statement.row()[4].blob_value().has_value());
      EXPECT_EQ(test.bytes, AsStringView(*statement.row()[4].blob_value()));
    } else {
      EXPECT_EQ(test.bytes, TextValue(statement.row()[4]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1.0, statement.row()[0].real_value());
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, ExecutesAndResetsGlobalCount) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement = PrepareStatement(session, "SELECT count() FROM items");

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(1U, statement.row().size());
  EXPECT_EQ(3, IntegerValue(statement.row().front()));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  RequireStatus(statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(3, IntegerValue(statement.row().front()));
}

TEST(ReadSession, ExecutesGlobalAggregateFunctionsEmptyHavingAndSkipping) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement functions = PrepareStatement(
      session, "SELECT count(),sum(id),total(id),avg(id),min(name),max(name) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(functions.Step()));
  ASSERT_EQ(6U, functions.row().size());
  EXPECT_EQ(3, IntegerValue(functions.row()[0]));
  EXPECT_EQ(6, IntegerValue(functions.row()[1]));
  EXPECT_EQ(6.0, functions.row()[2].real_value());
  EXPECT_EQ(2.0, functions.row()[3].real_value());
  EXPECT_EQ("alpha", TextValue(functions.row()[4]));
  EXPECT_EQ("gamma", TextValue(functions.row()[5]));
  EXPECT_EQ(ReadStep::Done, TakeValue(functions.Step()));

  ReadStatement empty = PrepareStatement(
      session, "SELECT count(),sum(id),total(id),avg(id),min(name) FROM items WHERE 0");
  EXPECT_EQ(ReadStep::Row, TakeValue(empty.Step()));
  ASSERT_EQ(5U, empty.row().size());
  EXPECT_EQ(0, IntegerValue(empty.row()[0]));
  EXPECT_EQ(SqlValueType::Null, empty.row()[1].type());
  EXPECT_EQ(0.0, empty.row()[2].real_value());
  EXPECT_EQ(SqlValueType::Null, empty.row()[3].type());
  EXPECT_EQ(SqlValueType::Null, empty.row()[4].type());

  ReadStatement representative =
      PrepareStatement(session, "SELECT id,min(score),max(score) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(representative.Step()));
  EXPECT_EQ(2, IntegerValue(representative.row()[0]));
  EXPECT_EQ(1.5, representative.row()[1].real_value());
  EXPECT_EQ(3.0, representative.row()[2].real_value());

  ReadStatement source_free = PrepareStatement(session, "SELECT count(),sum(2)");
  EXPECT_EQ(ReadStep::Row, TakeValue(source_free.Step()));
  EXPECT_EQ(1, IntegerValue(source_free.row()[0]));
  EXPECT_EQ(2, IntegerValue(source_free.row()[1]));

  ReadStatement having = PrepareStatement(session, "SELECT count() FROM items HAVING count()>2");
  EXPECT_EQ(ReadStep::Row, TakeValue(having.Step()));
  EXPECT_EQ(3, IntegerValue(having.row().front()));
  ReadStatement rejected = PrepareStatement(session, "SELECT count() FROM items HAVING count()>3");
  EXPECT_EQ(ReadStep::Done, TakeValue(rejected.Step()));

  ReadStatement zero = PrepareStatement(session, "SELECT count() FROM items LIMIT 0 OFFSET ?1");
  RequireStatus(zero.Bind(1, SqlValue::Text("not evaluated")));
  EXPECT_EQ(ReadStep::Done, TakeValue(zero.Step()));

  ReadStatement ignored_order =
      PrepareStatement(session, "SELECT count() FROM items ORDER BY abs(-9223372036854775808)");
  EXPECT_EQ(ReadStep::Row, TakeValue(ignored_order.Step()));
  EXPECT_EQ(3, IntegerValue(ignored_order.row().front()));

  ReadStatement order_only_leaf =
      PrepareStatement(session, "SELECT count() FROM items ORDER BY name");
  EXPECT_EQ(ReadStep::Row, TakeValue(order_only_leaf.Step()));
  EXPECT_EQ(3, IntegerValue(order_only_leaf.row().front()));

  ReadStatement rowid = PrepareStatement(session, "SELECT count() FROM items WHERE rowid=?1");
  RequireStatus(rowid.Bind(1, SqlValue::Integer(2)));
  EXPECT_EQ(ReadStep::Row, TakeValue(rowid.Step()));
  EXPECT_EQ(1, IntegerValue(rowid.row().front()));

  ReadStatement covering = PrepareStatement(session, "SELECT sum(id) FROM items WHERE name=?1");
  RequireStatus(covering.Bind(1, SqlValue::Text("beta")));
  EXPECT_EQ(ReadStep::Row, TakeValue(covering.Step()));
  EXPECT_EQ(2, IntegerValue(covering.row().front()));

  ReadStatement noncovering =
      PrepareStatement(session, "SELECT sum(score) FROM items WHERE name=?1");
  RequireStatus(noncovering.Bind(1, SqlValue::Text("beta")));
  EXPECT_EQ(ReadStep::Row, TakeValue(noncovering.Step()));
  EXPECT_EQ(3.0, noncovering.row().front().real_value().value_or(-1.0));

  ReadStatement rowid_min = PrepareStatement(session, "SELECT min(id) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(rowid_min.Step()));
  EXPECT_EQ(1, IntegerValue(rowid_min.row().front()));
  ReadStatement rowid_max = PrepareStatement(session, "SELECT max(_rowid_) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(rowid_max.Step()));
  EXPECT_EQ(3, IntegerValue(rowid_max.row().front()));

  ReadStatement name_min = PrepareStatement(session, "SELECT min(name) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(name_min.Step()));
  EXPECT_EQ("alpha", TextValue(name_min.row().front()));
  ReadStatement name_max = PrepareStatement(session, "SELECT max(name) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(name_max.Step()));
  EXPECT_EQ("gamma", TextValue(name_max.row().front()));

  ReadStatement category_min = PrepareStatement(session, "SELECT min(category) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(category_min.Step()));
  EXPECT_EQ("one", TextValue(category_min.row().front()));
  ReadStatement category_max = PrepareStatement(session, "SELECT max(category) FROM items");
  EXPECT_EQ(ReadStep::Row, TakeValue(category_max.Step()));
  EXPECT_EQ("two", TextValue(category_max.row().front()));
  ReadStatement null_category =
      PrepareStatement(session, "SELECT min(category) FROM items WHERE category IS NULL");
  EXPECT_EQ(ReadStep::Row, TakeValue(null_category.Step()));
  EXPECT_EQ(SqlValueType::Null, null_category.row().front().type());
}

TEST(ReadSession, ExecutesIndexedMinMaxRangesResidualsAndNullFallback) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));

  ReadStatement rowid_min = PrepareStatement(session, "SELECT min(id) FROM items WHERE score>?1");
  RequireStatus(rowid_min.Bind(1, SqlValue::Integer(2)));
  EXPECT_EQ(ReadStep::Row, TakeValue(rowid_min.Step()));
  EXPECT_EQ(2, IntegerValue(rowid_min.row().front()));

  ReadStatement rowid_max = PrepareStatement(session, "SELECT max(id) FROM items WHERE score<?1");
  RequireStatus(rowid_max.Bind(1, SqlValue::Integer(2)));
  EXPECT_EQ(ReadStep::Row, TakeValue(rowid_max.Step()));
  EXPECT_EQ(1, IntegerValue(rowid_max.row().front()));

  ReadStatement noncovering =
      PrepareStatement(session, "SELECT min(category) FROM items WHERE score>?1");
  RequireStatus(noncovering.Bind(1, SqlValue::Integer(2)));
  EXPECT_EQ(ReadStep::Row, TakeValue(noncovering.Step()));
  EXPECT_EQ("two", TextValue(noncovering.row().front()));

  ReadStatement residual_null =
      PrepareStatement(session, "SELECT min(category) FROM items WHERE score IS NULL");
  EXPECT_EQ(ReadStep::Row, TakeValue(residual_null.Step()));
  EXPECT_EQ(SqlValueType::Null, residual_null.row().front().type());

  ReadStatement ranged = PrepareStatement(
      session, "SELECT min(category) FROM items WHERE category>=?1 AND category<?2");
  RequireStatus(ranged.Bind(1, SqlValue::Text("one")));
  RequireStatus(ranged.Bind(2, SqlValue::Text("zzz")));
  EXPECT_EQ(ReadStep::Row, TakeValue(ranged.Step()));
  EXPECT_EQ("one", TextValue(ranged.row().front()));

  ReadStatement reverse_range =
      PrepareStatement(session, "SELECT max(category) FROM items WHERE category>?1");
  RequireStatus(reverse_range.Bind(1, SqlValue::Text("one")));
  EXPECT_EQ(ReadStep::Row, TakeValue(reverse_range.Step()));
  EXPECT_EQ("two", TextValue(reverse_range.row().front()));

  ReadStatement fixed =
      PrepareStatement(session, "SELECT min(category) FROM items WHERE category=?1");
  RequireStatus(fixed.Bind(1, SqlValue::Text("two")));
  EXPECT_EQ(ReadStep::Row, TakeValue(fixed.Step()));
  EXPECT_EQ("two", TextValue(fixed.row().front()));

  ReadStatement rejected_null =
      PrepareStatement(session, "SELECT min(category) FROM items WHERE category=?1");
  RequireStatus(rejected_null.Bind(1, SqlValue{}));
  EXPECT_EQ(ReadStep::Row, TakeValue(rejected_null.Step()));
  EXPECT_EQ(SqlValueType::Null, rejected_null.row().front().type());

  ReadStatement runtime_is =
      PrepareStatement(session, "SELECT min(category) FROM items WHERE category IS ?1");
  RequireStatus(runtime_is.Bind(1, SqlValue::Text("two")));
  EXPECT_EQ(ReadStep::Row, TakeValue(runtime_is.Step()));
  EXPECT_EQ("two", TextValue(runtime_is.row().front()));
  RequireStatus(runtime_is.Reset());
  RequireStatus(runtime_is.Bind(1, SqlValue{}));
  EXPECT_EQ(ReadStep::Row, TakeValue(runtime_is.Step()));
  EXPECT_EQ(SqlValueType::Null, runtime_is.row().front().type());
}

TEST(ReadSession, ExecutesPrivateIndexedMinMaxIsKeysAcrossRebinding) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const std::string_view function : {"min", "max"}) {
    SCOPED_TRACE(function);
    ReadStatement statement =
        PrepareStatement(session, "SELECT (SELECT " + std::string{function} +
                                      "(category) FROM items WHERE category IS ?1)");
    RequireStatus(statement.Bind(1, SqlValue::Text("two")));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ("two", TextValue(statement.row().front()));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue{}));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(SqlValueType::Null, statement.row().front().type());
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Text("missing")));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(SqlValueType::Null, statement.row().front().type());
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, ExecutesConstantsAfterThePublicSessionHandleIsDestroyed) {
  ReadStatement statement = [] {
    ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
    return PrepareStatement(session, "SELECT 1, 'constant'");
  }();

  EXPECT_TRUE(statement.valid());
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(2U, statement.row().size());
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ("constant", TextValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, PublishesCompoundMetadataAcrossSetThenOrder) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  const ReadStatement ordinary = PrepareStatement(session,
                                                  "SELECT id,'left' FROM Items "
                                                  "UNION SELECT Score,Name FROM Items "
                                                  "ORDER BY 2");
  ASSERT_EQ(2U, ordinary.result_columns().size());
  EXPECT_EQ("id", ordinary.result_columns()[0].name);
  EXPECT_EQ("'left'", ordinary.result_columns()[1].name);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, ordinary.result_columns()[0].declared_type);
  EXPECT_EQ(std::nullopt, ordinary.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, ordinary.result_columns()[0].affinity);
  EXPECT_EQ(TypeAffinity::None, ordinary.result_columns()[1].affinity);

  const ReadStatement set_then_order = PrepareStatement(session,
                                                        "SELECT id,'left' FROM Items "
                                                        "UNION SELECT Score,Name FROM Items "
                                                        "ORDER BY 2 COLLATE binary");
  ASSERT_EQ(2U, set_then_order.result_columns().size());
  EXPECT_EQ("id", set_then_order.result_columns()[0].name);
  EXPECT_EQ("'left'", set_then_order.result_columns()[1].name);
  EXPECT_EQ(std::optional<std::string>{"REAL"}, set_then_order.result_columns()[0].declared_type);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, set_then_order.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Real, set_then_order.result_columns()[0].affinity);
  EXPECT_EQ(TypeAffinity::Text, set_then_order.result_columns()[1].affinity);
}

TEST(ReadSession, UsesOneBasedBindingsAndPreservesThemAcrossResetAndAutomaticReset) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement = PrepareStatement(session, "SELECT ?0001, ?1, :name, :name, ?");

  ASSERT_EQ(3U, statement.parameter_count());
  EXPECT_EQ("?0001", statement.parameter_name(1));
  EXPECT_EQ(":name", statement.parameter_name(2));
  EXPECT_EQ(std::nullopt, statement.parameter_name(3));
  EXPECT_EQ(std::nullopt, statement.parameter_name(4));
  EXPECT_EQ(1U, statement.parameter_index("?0001"));
  EXPECT_EQ(0U, statement.parameter_index("?1"));
  EXPECT_EQ(2U, statement.parameter_index(":name"));
  EXPECT_EQ(0U, statement.parameter_index(":missing"));

  const Status zero = statement.Bind(0, SqlValue::Integer(1));
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, zero.error().code());
  RequireStatus(statement.Bind(1, SqlValue::Integer(73)));
  RequireStatus(statement.Bind(2, SqlValue::Text("named")));

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(5U, statement.row().size());
  EXPECT_EQ(73, IntegerValue(statement.row()[0]));
  EXPECT_EQ(73, IntegerValue(statement.row()[1]));
  EXPECT_EQ("named", TextValue(statement.row()[2]));
  EXPECT_EQ("named", TextValue(statement.row()[3]));
  EXPECT_EQ(SqlValueType::Null, statement.row()[4].type());

  const Status active_bind = statement.Bind(1, SqlValue::Integer(99));
  ASSERT_FALSE(active_bind.has_value());
  EXPECT_EQ(ErrorCode::Misuse, active_bind.error().code());
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(73, IntegerValue(statement.row()[0]));
  RequireStatus(statement.Reset());
  EXPECT_TRUE(statement.row().empty());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(73, IntegerValue(statement.row()[0]));
}

TEST(ReadSession, ExecutesScansLimitsAndSimultaneouslyActiveStatements) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement first =
      PrepareStatement(session, "SELECT id, name, score FROM items LIMIT ?1 OFFSET ?2");
  RequireStatus(first.Bind(1, SqlValue::Integer(1)));
  RequireStatus(first.Bind(2, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(first.Step()));
  ASSERT_EQ(3U, first.row().size());
  EXPECT_EQ(2, IntegerValue(first.row()[0]));
  EXPECT_EQ("beta", TextValue(first.row()[1]));
  EXPECT_DOUBLE_EQ(3.0, first.row()[2].real_value().value_or(0.0));

  ReadStatement second = PrepareStatement(session, "SELECT name FROM items WHERE rowid=?1");
  RequireStatus(second.Bind(1, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(second.Step()));
  EXPECT_EQ("alpha", TextValue(second.row().front()));

  EXPECT_EQ(ReadStep::Done, TakeValue(first.Step()));
  EXPECT_EQ(ReadStep::Done, TakeValue(second.Step()));
}

TEST(ReadSession, WarmPrepareUsesTheInitializedCatalogAndDefersReadFailureToStep) {
  const auto state = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(state), FixturePath().string()));
  ReadStatement warm = PrepareStatement(session, "SELECT id FROM items WHERE id=?1");
  RequireStatus(warm.Finalize());

  state->delegated_calls = 0;
  state->fail_reads = true;
  auto prepared = session.Prepare(Utf8View{"SELECT id FROM items WHERE id=?1"});
  ASSERT_TRUE(prepared.has_value());
  ASSERT_TRUE(prepared->statement.has_value());
  EXPECT_EQ(0U, state->delegated_calls);
  EXPECT_EQ(1U, prepared->statement->parameter_count());

  const auto step = prepared->statement->Step();
  ASSERT_FALSE(step.has_value());
  EXPECT_EQ(ErrorCode::Io, step.error().code());
  EXPECT_GT(state->delegated_calls, 0U);

  state->fail_reads = false;
  const Status reset = prepared->statement->Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
  RequireStatus(prepared->statement->Bind(1, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(prepared->statement->Step()));
  EXPECT_EQ(1, IntegerValue(prepared->statement->row().front()));
  RequireStatus(prepared->statement->Finalize());
}

TEST(ReadSession, CachedWildcardMetadataChangesOnlyWhenTheStatementEntersItsSnapshot) {
  TemporaryFile database{"cached-wildcard", SessionFixturePath("sqlite-3.54.0-session-v1.db")};
  ReadSession session = TakeValue(ReadSession::Open(database.path().string()));
  ReadStatement warm = PrepareStatement(session, "SELECT id FROM items");
  RequireStatus(warm.Finalize());

  database.RewriteFrom(SessionFixturePath("sqlite-3.54.0-session-v2.db"));
  ReadStatement statement = PrepareStatement(session, "SELECT * FROM items WHERE id=?1");
  ASSERT_EQ(2U, statement.result_columns().size());
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(3U, statement.result_columns().size());
  EXPECT_EQ("added", statement.result_columns()[2].name);
  EXPECT_EQ("added", TextValue(statement.row()[2]));
}

TEST(ReadSession, ReloadsCachedSchemaForANewNameAndPreservesTheRetryMetadata) {
  TemporaryFile database{"prepare-new-name", SessionFixturePath("sqlite-3.54.0-session-v1.db")};
  ReadSession session = TakeValue(ReadSession::Open(database.path().string()));
  ReadStatement warm = PrepareStatement(session, "SELECT id FROM items");
  RequireStatus(warm.Finalize());

  database.RewriteFrom(SessionFixturePath("sqlite-3.54.0-session-v2.db"));
  ReadStatement statement = PrepareStatement(session, "SELECT added FROM items WHERE id=?1");
  ASSERT_EQ(1U, statement.result_columns().size());
  EXPECT_EQ("added", statement.result_columns().front().name);
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ("added", TextValue(statement.row().front()));
}

TEST(ReadSession, PreservesSchemaRetryRequestsFromDiscardedCompoundOrderBinding) {
  TemporaryFile database{"prepare-compound-name",
                         SessionFixturePath("sqlite-3.54.0-session-v1.db")};
  ReadSession session = TakeValue(ReadSession::Open(database.path().string()));
  ReadStatement warm = PrepareStatement(session, "SELECT id FROM items");
  RequireStatus(warm.Finalize());

  database.RewriteFrom(SessionFixturePath("sqlite-3.54.0-session-v2.db"));
  ReadStatement statement =
      PrepareStatement(session, "SELECT * FROM items UNION ALL SELECT * FROM items ORDER BY added");
  ASSERT_EQ(3U, statement.result_columns().size());
  EXPECT_EQ("added", statement.result_columns()[2].name);
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ("added", TextValue(statement.row()[2]));
}

TEST(ReadSession, WarmSemanticErrorsProbeOnlyNativeSchemaLookupFailures) {
  const auto state = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(state), FixturePath().string()));
  ReadStatement warm = PrepareStatement(session, "SELECT id FROM items");
  RequireStatus(warm.Finalize());
  state->fail_reads = true;

  for (const std::string_view sql :
       {"SELECT absent_function(id) FROM items", "SELECT absent_alias.* FROM items",
        "VALUES(1),(2) UNION ALL SELECT id FROM items ORDER BY abs(7)",
        R"(VALUES(1),(2) UNION ALL SELECT name FROM items ORDER BY "absent_column")",
        "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY x+1",
        "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY abs(x)",
        "SELECT (SELECT id) AS x FROM items "
        "UNION ALL SELECT (SELECT id) AS x FROM items ORDER BY x+1",
        "SELECT EXISTS(SELECT (SELECT o.id) AS x "
        "UNION ALL SELECT (SELECT o.id) AS x ORDER BY x+1) FROM items o",
        "SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3",
        "SELECT EXISTS(SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3)",
        "SELECT 1 UNION ALL SELECT 2 ORDER BY 3,missing",
        "VALUES(7),(8) UNION ALL SELECT 9 AS column1 ORDER BY column1+0",
        "VALUES(7),(8) UNION ALL SELECT 9 AS column1 ORDER BY abs(column1)",
        "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".column1+0,3",
        "SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 99"}) {
    SCOPED_TRACE(sql);
    state->delegated_calls = 0;
    const auto result = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::Generic, result.error().code());
    EXPECT_EQ(0U, state->delegated_calls);
  }
  for (const std::string_view sql :
       {"SELECT id FROM absent_table", "SELECT absent_column FROM items",
        "VALUES(1),(2) UNION ALL SELECT name FROM items ORDER BY id",
        "VALUES(1),(2) UNION ALL SELECT name FROM items ORDER BY id+1",
        "SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1",
        "SELECT 1 UNION ALL SELECT 2 ORDER BY missing,3",
        "SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation,missing",
        "SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY absent_column"}) {
    SCOPED_TRACE(sql);
    state->delegated_calls = 0;
    const auto result = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::Generic, result.error().code());
    EXPECT_GT(state->delegated_calls, 0U);
    EXPECT_NE(std::string_view::npos, result.error().message().find("schema validation"));
    EXPECT_NE(std::string_view::npos, result.error().message().find("io"));
  }
  for (const std::string_view sql : {
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"*\".\"2-ROW VALUES CLAUSE\".column1",
       }) {
    SCOPED_TRACE(sql);
    state->delegated_calls = 0;
    ReadStatement statement = PrepareStatement(session, sql);
    EXPECT_EQ(0U, state->delegated_calls);
    RequireStatus(statement.Finalize());
  }
  state->fail_reads = false;
}

TEST(ReadSession, PreservesCompoundAliasBindingsAcrossResetAndFinalize) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement original =
      PrepareStatement(session, "SELECT ?1 AS x,?1+0 UNION ALL SELECT ?2,9 ORDER BY x+0");
  const std::optional<std::string_view> parameter_name = original.parameter_name(1);
  ReadStatement statement = std::move(original);
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("x", statement.result_columns()[0].name);
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    RequireStatus(statement.Bind(1, SqlValue::Integer(reverse ? 12 : 7)));
    RequireStatus(statement.Bind(2, SqlValue::Integer(reverse ? 3 : 2)));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(2U, statement.row().size());
    EXPECT_EQ(reverse ? 3 : 7, IntegerValue(statement.row()[0]));
    EXPECT_EQ(reverse ? 9 : 7, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(2U, statement.row().size());
    EXPECT_EQ(reverse ? 12 : 2, IntegerValue(statement.row()[0]));
    EXPECT_EQ(reverse ? 12 : 9, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ("?1", parameter_name);
    EXPECT_EQ("x", statement.result_columns()[0].name);
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Finalize());
  const auto rejected =
      session.Prepare(Utf8View{"SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY x+1"});
  ASSERT_FALSE(rejected.has_value());
  ReadStatement recovered =
      PrepareStatement(session, "SELECT 7 AS x,7+0 UNION ALL SELECT 2,9 ORDER BY x+0");
  EXPECT_EQ(ReadStep::Row, TakeValue(recovered.Step()));
  EXPECT_EQ(7, IntegerValue(recovered.row()[0]));
  RequireStatus(recovered.Finalize());
}

TEST(ReadSession, PreservesInterleavedCompoundKeysAcrossResetAndRecovery) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement original =
      PrepareStatement(session, "SELECT ?1 AS x,?2 UNION ALL SELECT ?3,?4 AS y ORDER BY y,x,y");
  const std::optional<std::string_view> parameter_name = original.parameter_name(1);
  ReadStatement statement = std::move(original);
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("x", statement.result_columns()[0].name);
  for (const bool tied : {false, true}) {
    SCOPED_TRACE(tied);
    RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
    RequireStatus(statement.Bind(2, SqlValue::Integer(tied ? 8 : 9)));
    RequireStatus(statement.Bind(3, SqlValue::Integer(2)));
    RequireStatus(statement.Bind(4, SqlValue::Integer(8)));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(2U, statement.row().size());
    EXPECT_EQ(tied ? 1 : 2, IntegerValue(statement.row()[0]));
    EXPECT_EQ(8, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(2U, statement.row().size());
    EXPECT_EQ(tied ? 2 : 1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(tied ? 8 : 9, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ("?1", parameter_name);
    EXPECT_EQ("x", statement.result_columns()[0].name);
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Finalize());
  const auto rejected =
      session.Prepare(Utf8View{"SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_NE(std::string_view::npos,
            rejected.error().message().find("2 ORDER BY term out of range"));
  ReadStatement recovered =
      PrepareStatement(session, "SELECT 1 AS x,9 UNION ALL SELECT 2,8 AS y ORDER BY y,x");
  EXPECT_EQ(ReadStep::Row, TakeValue(recovered.Step()));
  EXPECT_EQ(2, IntegerValue(recovered.row()[0]));
  EXPECT_EQ(8, IntegerValue(recovered.row()[1]));
  EXPECT_EQ(ReadStep::Row, TakeValue(recovered.Step()));
  EXPECT_EQ(1, IntegerValue(recovered.row()[0]));
  EXPECT_EQ(9, IntegerValue(recovered.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(recovered.Step()));
  RequireStatus(recovered.Finalize());
}

TEST(ReadSession, PreservesEagerSourceNamesAcrossResetAndRecovery) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement original = PrepareStatement(session,
                                            "VALUES(?1,?2),(?3,?4) UNION ALL SELECT ?5,?6 "
                                            "ORDER BY \"2-ROW VALUES CLAUSE\".column2,column1");
  const std::optional<std::string_view> parameter_name = original.parameter_name(1);
  ReadStatement statement = std::move(original);
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("column1", statement.result_columns()[0].name);
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    const std::array<std::int64_t, 6> values{7, reverse ? 10 : 30, 8, 20, 2, 40};
    for (std::size_t index = 0; index < values.size(); ++index) {
      RequireStatus(statement.Bind(index + 1U, SqlValue::Integer(values[index])));
    }
    const std::array expected{
        std::array<std::int64_t, 2>{reverse ? 7 : 8, reverse ? 10 : 20},
        std::array<std::int64_t, 2>{reverse ? 8 : 7, reverse ? 20 : 30},
        std::array<std::int64_t, 2>{2, 40},
    };
    for (const auto& row : expected) {
      EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      ASSERT_EQ(2U, statement.row().size());
      EXPECT_EQ(row[0], IntegerValue(statement.row()[0]));
      EXPECT_EQ(row[1], IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ("?1", parameter_name);
    EXPECT_EQ("column1", statement.result_columns()[0].name);
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Finalize());
  const auto rejected = session.Prepare(
      Utf8View{"VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"3-ROW VALUES CLAUSE\".column1"});
  ASSERT_FALSE(rejected.has_value());
  ReadStatement recovered = PrepareStatement(
      session, "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".column1");
  for (const std::int64_t value : {7, 8, 9}) {
    EXPECT_EQ(ReadStep::Row, TakeValue(recovered.Step()));
    EXPECT_EQ(value, IntegerValue(recovered.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(recovered.Step()));
  RequireStatus(recovered.Finalize());
}

TEST(ReadSession, PreservesNormalizedOrdinalsAcrossResetAndRecovery) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement original = PrepareStatement(
      session, "VALUES(?1),(?2) UNION ALL SELECT ?3 ORDER BY (1 IS NOT NULL) COLLATE BINARY");
  const std::optional<std::string_view> parameter_name = original.parameter_name(1);
  ReadStatement statement = std::move(original);
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    RequireStatus(statement.Bind(1, SqlValue::Integer(7)));
    RequireStatus(statement.Bind(2, SqlValue::Integer(reverse ? 12 : 2)));
    RequireStatus(statement.Bind(3, SqlValue::Integer(reverse ? 3 : 9)));
    const std::array<std::int64_t, 3> expected{reverse ? 3 : 2, 7, reverse ? 12 : 9};
    for (const std::int64_t value : expected) {
      EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      ASSERT_EQ(1U, statement.row().size());
      EXPECT_EQ(value, IntegerValue(statement.row().front()));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ("?1", parameter_name);
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Finalize());
  const auto rejected =
      session.Prepare(Utf8View{"SELECT 3 UNION ALL SELECT 2 ORDER BY 0 AND missing,missing_later"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_NE(std::string_view::npos,
            rejected.error().message().find("1 ORDER BY term out of range"));
  ReadStatement recovered =
      PrepareStatement(session, "SELECT 3 UNION ALL SELECT 2 ORDER BY 1 IS NOT NULL");
  for (const std::int64_t value : {2, 3}) {
    EXPECT_EQ(ReadStep::Row, TakeValue(recovered.Step()));
    EXPECT_EQ(value, IntegerValue(recovered.row().front()));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(recovered.Step()));
  RequireStatus(recovered.Finalize());
}

TEST(ReadSession, AFailedKnownSchemaReplacementCannotReauthorizeTheOldCatalog) {
  TemporaryFile database{"prepare-invalidated", SessionFixturePath("sqlite-3.54.0-session-v1.db")};
  const auto state = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(state), database.path().string()));
  ReadStatement warm = PrepareStatement(session, "SELECT id FROM items");
  RequireStatus(warm.Finalize());
  database.RewriteFrom(SessionFixturePath("sqlite-3.54.0-session-v2.db"));

  state->successful_reads_before_failure = 1U;
  const auto replacement = session.Prepare(Utf8View{"SELECT added FROM items"});
  ASSERT_FALSE(replacement.has_value());
  EXPECT_EQ(ErrorCode::Io, replacement.error().code());

  state->successful_reads_before_failure.reset();
  state->delegated_calls = 0;
  ReadStatement statement = PrepareStatement(session, "SELECT * FROM items");
  EXPECT_GT(state->delegated_calls, 0U);
  ASSERT_EQ(3U, statement.result_columns().size());
  EXPECT_EQ("added", statement.result_columns()[2].name);
}

TEST(ReadSession, WarmPrepareStillHonorsRetainedReadCleanupBeforeCompilation) {
  const auto state = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(state), FixturePath().string()));
  ReadStatement storage = PrepareStatement(session, "SELECT id FROM items WHERE id=1");
  EXPECT_EQ(ReadStep::Row, TakeValue(storage.Step()));
  state->failures_remaining = 2;
  const auto done = storage.Step();
  ASSERT_FALSE(done.has_value());
  EXPECT_EQ(ErrorCode::Io, done.error().code());

  const auto prepared = session.Prepare(Utf8View{"SELECT id FROM items"});
  ASSERT_FALSE(prepared.has_value());
  EXPECT_EQ(ErrorCode::Io, prepared.error().code());
  const std::size_t attempts = state->attempts;
  ReadStatement next = PrepareStatement(session, "SELECT id FROM items");
  EXPECT_GT(state->attempts, attempts);
  EXPECT_EQ(ReadStep::Row, TakeValue(next.Step()));
}

TEST(ReadSession, RepreparesAfterSchemaChangeAndPreservesBindingsAndMetadataViews) {
  TemporaryFile database{"reprepare", SessionFixturePath("sqlite-3.54.0-session-v1.db")};
  ReadSession session = TakeValue(ReadSession::Open(database.path().string()));
  ReadStatement statement = PrepareStatement(session, "SELECT * FROM items WHERE id=?1");
  ASSERT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("id", statement.result_columns()[0].name);
  EXPECT_EQ("name", statement.result_columns()[1].name);
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  const std::optional<std::string_view> parameter_name = statement.parameter_name(1);
  ASSERT_EQ("?1", parameter_name);

  database.RewriteFrom(SessionFixturePath("sqlite-3.54.0-session-v2.db"));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));

  ASSERT_EQ(3U, statement.result_columns().size());
  EXPECT_EQ("added", statement.result_columns()[2].name);
  ASSERT_EQ(3U, statement.row().size());
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ("one", TextValue(statement.row()[1]));
  EXPECT_EQ("added", TextValue(statement.row()[2]));
  EXPECT_EQ("?1", parameter_name);
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
}

TEST(ReadSession, RetainsSchemaFailureUntilOldReadCleanupCompletes) {
  TemporaryFile database{"reprepare-cleanup", SessionFixturePath("sqlite-3.54.0-session-v1.db")};
  const auto failure = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(failure), database.path().string()));
  ReadStatement statement = PrepareStatement(session, "SELECT * FROM items WHERE id=?1");
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  ASSERT_EQ(2U, statement.result_columns().size());
  database.RewriteFrom(SessionFixturePath("sqlite-3.54.0-session-v2.db"));
  const auto attempts_before = failure->attempts;
  failure->failures_remaining = 1U;

  const auto blocked = statement.Step();

  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, blocked.error().code());
  EXPECT_NE(std::string_view::npos, blocked.error().message().find("read transaction cleanup"));
  EXPECT_EQ(attempts_before + 1U, failure->attempts);
  EXPECT_EQ(2U, statement.result_columns().size());
  EXPECT_EQ("?1", statement.parameter_name(1));
  const auto reset = statement.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(blocked.error().ToString(), reset.error().ToString());
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(3U, statement.result_columns().size());
  ASSERT_EQ(3U, statement.row().size());
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ("one", TextValue(statement.row()[1]));
  EXPECT_EQ("added", TextValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, SnapshotFreeStepDrainsAFailedEndReadCleanup) {
  const auto failure = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(failure), FixturePath().string()));
  ReadStatement constant = PrepareStatement(session, "SELECT 1");
  ReadStatement storage = PrepareStatement(session, "SELECT name FROM items WHERE rowid=1");
  EXPECT_EQ(ReadStep::Row, TakeValue(storage.Step()));
  failure->failures_remaining = 1;

  const auto failed_done = storage.Step();
  ASSERT_FALSE(failed_done.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_done.error().code());
  const std::size_t attempts_after_failure = failure->attempts;

  EXPECT_EQ(ReadStep::Row, TakeValue(constant.Step()));
  EXPECT_EQ(1, IntegerValue(constant.row().front()));
  EXPECT_GT(failure->attempts, attempts_after_failure);
  const Status reset = storage.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
}

TEST(ReadSession, SuspendedSnapshotFreeStepHonorsTheCleanupBarrier) {
  const auto failure = std::make_shared<UnlockFailureState>();
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(failure), FixturePath().string()));
  ReadStatement constant = PrepareStatement(session, "SELECT 1");
  ReadStatement storage = PrepareStatement(session, "SELECT name FROM items WHERE rowid=1");
  EXPECT_EQ(ReadStep::Row, TakeValue(constant.Step()));
  EXPECT_EQ(ReadStep::Row, TakeValue(storage.Step()));
  failure->failures_remaining = 2;

  const auto failed_storage_done = storage.Step();
  ASSERT_FALSE(failed_storage_done.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_storage_done.error().code());
  const std::size_t attempts_after_storage = failure->attempts;

  const auto failed_constant_done = constant.Step();
  ASSERT_FALSE(failed_constant_done.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_constant_done.error().code());
  EXPECT_GT(failure->attempts, attempts_after_storage);

  EXPECT_EQ(ReadStep::Done, TakeValue(constant.Step()));
  const Status reset = storage.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
}

TEST(ReadSession, PrepareDrainsARetainedLockAfterFailedBeginCleanup) {
  TemporaryFile database{"retained-lock", TemporaryFile::Contents{"not a database"}};
  const auto failure = std::make_shared<UnlockFailureState>();
  failure->failures_remaining = 1;
  ReadSession session = TakeValue(
      ReadSession::Open(std::make_unique<UnlockFailingVfs>(failure), database.path().string()));

  const auto failed = session.Prepare(Utf8View{"SELECT 1"});
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("not_database"));
  const std::size_t attempts_after_failure = failure->attempts;

  database.RewriteFrom(FixturePath());
  ReadStatement statement = PrepareStatement(session, "SELECT 1");
  EXPECT_GT(failure->attempts, attempts_after_failure);
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
}

TEST(ReadSession, ResetAndFinalizeReturnThePriorExecutionError) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement reset = PrepareStatement(session, "SELECT abs(-9223372036854775808)");
  const auto reset_step = reset.Step();
  ASSERT_FALSE(reset_step.has_value());
  EXPECT_EQ(ErrorCode::Generic, reset_step.error().code());
  const Status reset_status = reset.Reset();
  ASSERT_FALSE(reset_status.has_value());
  EXPECT_EQ(ErrorCode::Generic, reset_status.error().code());
  EXPECT_TRUE(reset.valid());

  ReadStatement automatic = PrepareStatement(session, "SELECT abs(-9223372036854775808)");
  const auto first_automatic = automatic.Step();
  ASSERT_FALSE(first_automatic.has_value());
  const auto second_automatic = automatic.Step();
  ASSERT_FALSE(second_automatic.has_value());
  EXPECT_EQ(ErrorCode::Generic, second_automatic.error().code());
  const Status automatic_reset = automatic.Reset();
  ASSERT_FALSE(automatic_reset.has_value());
  EXPECT_EQ(ErrorCode::Generic, automatic_reset.error().code());

  ReadStatement finalize = PrepareStatement(session, "SELECT abs(-9223372036854775808)");
  const auto finalize_step = finalize.Step();
  ASSERT_FALSE(finalize_step.has_value());
  const Status finalized = finalize.Finalize();
  ASSERT_FALSE(finalized.has_value());
  EXPECT_EQ(ErrorCode::Generic, finalized.error().code());
  EXPECT_FALSE(finalize.valid());
  EXPECT_TRUE(finalize.Finalize().has_value());
}

TEST(ReadSession, MoveAssignmentFinalizesTheReplacedStatement) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement source = PrepareStatement(session, "SELECT 1");
  ReadStatement destination = PrepareStatement(session, "SELECT 2");

  destination = std::move(source);

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(source.valid());
  EXPECT_TRUE(source.Finalize().has_value());
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(ReadStep::Row, TakeValue(destination.Step()));
  EXPECT_EQ(1, IntegerValue(destination.row().front()));
}

TEST(ReadSessionInternal, ChecksCatalogGenerationOverflowDeterministically) {
  using session_detail::CatalogGenerationError;
  using session_detail::NextCatalogGeneration;

  EXPECT_EQ(1U, *NextCatalogGeneration(0));
  const auto overflow = NextCatalogGeneration(std::numeric_limits<std::uint64_t>::max());
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(CatalogGenerationError::Overflow, overflow.error());
}

TEST(ReadSessionInternal, BoundsRuntimeReplacementAndStopsAfterPreparationFailure) {
  struct Statement {
    std::size_t schema_failures;
    std::size_t executions = 0U;
    std::size_t preparations = 0U;
    std::optional<std::size_t> failed_preparation;

    [[nodiscard]] Result<ReadStep> StepExecution() {
      ++executions;
      if (schema_failures != 0U) {
        --schema_failures;
        return std::unexpected(Error::Create(ErrorCode::SchemaChanged, "schema changed"));
      }
      return ReadStep::Row;
    }

    [[nodiscard]] Status ReprepareAfterSchemaError(const Error&) {
      ++preparations;
      return failed_preparation == preparations ? Status{std::unexpected(Error::OutOfMemory())}
                                                : Status{};
    }

    [[nodiscard]] Result<ReadStep> Fail(Error error) { return std::unexpected(std::move(error)); }
  };

  Statement last_success{.schema_failures = 50U, .failed_preparation = std::nullopt};
  EXPECT_EQ(ReadStep::Row, TakeValue(session_detail::StepDataStatement(last_success)));
  EXPECT_EQ(51U, last_success.executions);
  EXPECT_EQ(50U, last_success.preparations);

  Statement exhausted{.schema_failures = 51U, .failed_preparation = std::nullopt};
  const auto failed = session_detail::StepDataStatement(exhausted);
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, failed.error().code());
  EXPECT_EQ(51U, exhausted.executions);
  EXPECT_EQ(50U, exhausted.preparations);

  Statement already_expired{
      .schema_failures = 50U, .preparations = 1U, .failed_preparation = std::nullopt};
  const auto still_stale = session_detail::StepDataStatement(already_expired, true);
  ASSERT_FALSE(still_stale.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, still_stale.error().code());
  EXPECT_EQ(50U, already_expired.executions);
  EXPECT_EQ(50U, already_expired.preparations);

  Statement preparation_error{.schema_failures = 5U, .failed_preparation = 3U};
  const auto unprepared = session_detail::StepDataStatement(preparation_error);
  ASSERT_FALSE(unprepared.has_value());
  EXPECT_EQ(ErrorCode::OutOfMemory, unprepared.error().code());
  EXPECT_EQ(3U, preparation_error.executions);
  EXPECT_EQ(3U, preparation_error.preparations);
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
TEST(ReadSessionInstrumentation, RecordsIntegratedReadPathWork) {
  using instrumentation::Counter;
  using instrumentation::CounterCollection;
  using instrumentation::ScopedCounterCollection;

  CounterCollection counters;
  {
    const ScopedCounterCollection scope{counters};
    ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
    ReadStatement statement = PrepareStatement(session, "SELECT name FROM items WHERE rowid=?1");
    RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_FALSE(TextValue(statement.row().front()).empty());
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Finalize());
  }

  EXPECT_GT(counters.Value(Counter::VfsCalls), 0U);
  EXPECT_GT(counters.Value(Counter::PagesRead), 0U);
  EXPECT_GT(counters.Value(Counter::CacheMisses), 0U);
  EXPECT_GT(counters.Value(Counter::BytesCopied), 0U);
  EXPECT_GT(counters.Value(Counter::BtreeComparisons), 0U);
  EXPECT_GT(counters.Value(Counter::VmInstructions), 0U);
  EXPECT_GT(counters.Value(Counter::PlannerWork), 0U);
  EXPECT_EQ(0U, counters.Value(Counter::PagesWritten));
}
#endif

}  // namespace
}  // namespace modern_sqlite
