#include "tests/unit/session/read_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace read_session_test_support;

TEST(ReadSession, StreamsNativeCompoundRowsBeforeLaterArmErrors) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT id FROM items "
                       "WHERE id<=4 AND iif(id=4,abs(-9223372036854775808),1) "
                       "UNION SELECT id FROM items WHERE id<=3 LIMIT 2");
  for (const std::int64_t expected : {1, 2}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ResetsEmptyGroupedAndCapturedNativeCompoundSources) {
  struct TestCase {
    std::string_view sql;
    std::vector<std::int64_t> rows;
  };
  const std::array cases{
      TestCase{"SELECT count(*) FROM items HAVING 0 UNION SELECT 42", {42}},
      TestCase{"SELECT count(*) FROM items HAVING 0 "
               "EXCEPT SELECT abs(-9223372036854775808)",
               {}},
      TestCase{"SELECT count(*) FROM items GROUP BY id HAVING 0 "
               "INTERSECT SELECT abs(-9223372036854775808)",
               {}},
      TestCase{"SELECT count(*) FROM items WHERE id=0 GROUP BY id UNION SELECT 7", {7}},
      TestCase{"SELECT (SELECT iif(o.id=1,1,(SELECT o.id EXCEPT SELECT -1)) "
               "UNION SELECT 0 ORDER BY 1 LIMIT 1) "
               "FROM items o WHERE o.id<=2 ORDER BY o.id",
               {0, 0}},
  };
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const TestCase& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    ReadStatement statement = PrepareStatement(session, test_case.sql);
    for (int execution = 0; execution < 2; ++execution) {
      for (const std::int64_t expected : test_case.rows) {
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Reset());
    }
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, ResetsSuspendedBalancedCompoundsWithRepeatedCompleteKeys) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT 2,'b' UNION SELECT 1,'a' UNION SELECT 2,'b' UNION SELECT 3,'c' "
                       "UNION ALL SELECT 4,'d' UNION ALL SELECT 5,'e' UNION ALL SELECT 6,'f' "
                       "UNION ALL SELECT 7,'g' ORDER BY 2,1,2,1 LIMIT 2 OFFSET 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(2, IntegerValue(statement.row()[0]));
  EXPECT_EQ("b", TextValue(statement.row()[1]));
  RequireStatus(statement.Reset());
  for (const auto& [id, text] :
       {std::pair{2, std::string_view{"b"}}, std::pair{3, std::string_view{"c"}}}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    EXPECT_EQ(text, TextValue(statement.row()[1]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, PreservesNativeCompoundGroupingCollationBarriers) {
  struct TestCase {
    std::string_view result;
    std::string_view grouping;
    bool reports_error;
  };
  const std::array cases{
      TestCase{"id+0", "id+0", true},
      TestCase{"id+0", "(id+0) COLLATE BINARY", false},
      TestCase{"id+0", "1", true},
      TestCase{"id+0", "1 COLLATE BINARY COLLATE BINARY", false},
      TestCase{"id+0", "g", true},
      TestCase{"(id+0) COLLATE BINARY", "id+0", true},
      TestCase{"(id+0) COLLATE BINARY", "(id+0) COLLATE BINARY", false},
      TestCase{"(id+0) COLLATE BINARY", "1", true},
      TestCase{"(id+0) COLLATE BINARY", "g", false},
  };
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const TestCase& test_case : cases) {
    const std::string sql =
        "SELECT " + std::string{test_case.result} +
        " AS g,count(iif(id=4,abs(-9223372036854775808),id)) FROM items GROUP BY " +
        std::string{test_case.grouping} +
        " UNION ALL SELECT -1,count(id) FROM items ORDER BY 1 LIMIT 1 OFFSET 1";
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    const auto first = statement.Step();
    if (test_case.reports_error) {
      EXPECT_FALSE(first.has_value());
      if (!first.has_value()) {
        EXPECT_EQ(ErrorCode::Generic, first.error().code());
        EXPECT_NE(std::string_view::npos, first.error().message().find("integer overflow"));
      }
    } else {
      ASSERT_TRUE(first.has_value()) << first.error().message();
      EXPECT_EQ(ReadStep::Row, *first);
      EXPECT_EQ(1, IntegerValue(statement.row()[0]));
      EXPECT_EQ(1, IntegerValue(statement.row()[1]));
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    }
  }
}

TEST(ReadSession, KeepsCompoundDuplicateCollationsLocalWithoutInheritedOrdering) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const std::string_view collation : {"NOCASE", "missing"}) {
    SCOPED_TRACE(collation);
    ReadStatement statement =
        PrepareStatement(session, "SELECT 'a' UNION SELECT 'A' UNION ALL SELECT 'b' COLLATE " +
                                      std::string{collation});
    for (const std::string_view expected : {"A", "a", "b"}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(expected, TextValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, StopsJoinedInputOrderedRowsBeforeLaterPredicateError) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage = TemporaryStorageOptions{.mode = mode},
    };
    ReadSession session =
        TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                    ReadCompatibilityFixturePath().string(), options));
    state->writes_until_failure = 0U;
    ReadStatement statement = PrepareStatement(
        session,
        "SELECT a.id FROM items a JOIN model_rows b ON b.id=a.id "
        "WHERE a.id<=4 AND iif(a.id=4,abs(-9223372036854775808),1) ORDER BY a.id LIMIT 2");
    for (const std::int64_t expected : {1, 2}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(0U, state->open_count);
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, StopsMixedDirectionJoinedRowsBeforeInnerPredicateErrors) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  {
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT a.id,b.id FROM items a CROSS JOIN items b "
                         "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) "
                         "ORDER BY a.id DESC,b.id ASC LIMIT 2");
    for (const std::int64_t inner : {1, 2}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(2, IntegerValue(statement.row()[0]));
      EXPECT_EQ(inner, IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  ReadStatement reversed =
      PrepareStatement(session,
                       "SELECT a.id,b.id FROM items a CROSS JOIN items b "
                       "WHERE a.id<=2 AND b.id<=2 AND iif(b.id=1,abs(-9223372036854775808),1) "
                       "ORDER BY a.id ASC,b.id DESC LIMIT 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(reversed.Step()));
  EXPECT_EQ(1, IntegerValue(reversed.row()[0]));
  EXPECT_EQ(2, IntegerValue(reversed.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(reversed.Step()));
}

TEST(ReadSession, ReusesReverseJoinedStoredIndexPositioningAndRangePhases) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  {
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT a.id,b.id,b.payload FROM items a CROSS JOIN items b "
                         "WHERE a.id=1 AND iif(b.id=4,abs(-9223372036854775808),1) "
                         "ORDER BY b.score ASC LIMIT 2");
    for (const std::int64_t expected : {4096, 3840}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(1, IntegerValue(statement.row()[0]));
      EXPECT_EQ(expected, IntegerValue(statement.row()[1]));
      EXPECT_NE(SqlValueType::Null, statement.row()[2].type());
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  ReadStatement bounded =
      PrepareStatement(session,
                       "SELECT a.id,b.id FROM items a CROSS JOIN items b "
                       "WHERE a.id=1 AND b.score>=1 AND b.score<=4 "
                       "AND iif(b.id=4,abs(-9223372036854775808),1) ORDER BY b.score ASC LIMIT 2");
  for (const std::int64_t expected : {3841, 3585}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(bounded.Step()));
    EXPECT_EQ(1, IntegerValue(bounded.row()[0]));
    EXPECT_EQ(expected, IntegerValue(bounded.row()[1]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(bounded.Step()));
}

TEST(ReadSession, RetainsRightReplayAndCapturedOnlyJoinedOrderingErrors) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT a.id FROM items a RIGHT JOIN model_rows b ON b.id=a.id "
           "WHERE iif(a.id=4,abs(-9223372036854775808),1) ORDER BY a.id LIMIT 2",
           "SELECT (SELECT a.id FROM items a CROSS JOIN items b ORDER BY a.id,b.id,"
           "iif(o.id=o.id,abs(-9223372036854775808),0) LIMIT 1) FROM items o LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  }
  ReadStatement local =
      PrepareStatement(session,
                       "SELECT (SELECT a.id FROM items a CROSS JOIN items b ORDER BY a.id,b.id,"
                       "iif(a.id=o.id,abs(-9223372036854775808),0) LIMIT 1) FROM items o LIMIT 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(local.Step()));
  EXPECT_EQ(1, IntegerValue(local.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(local.Step()));
}

TEST(ReadSession, AppliesNativeJoinedOrderMaskBoundaryBeforePublication) {
  constexpr std::size_t kNativeOrderMaskTerms = 63;
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::size_t terms : {kNativeOrderMaskTerms, kNativeOrderMaskTerms + 1U}) {
    SCOPED_TRACE(terms);
    std::string sql = "SELECT a.id,b.id FROM items a CROSS JOIN items b ORDER BY a.id,b.id";
    for (std::size_t term = 0; term < terms - 3U; ++term) {
      sql += ",a.id+" + std::to_string(term);
    }
    sql += ",abs(-9223372036854775808) LIMIT 1";
    ReadStatement statement = PrepareStatement(session, sql);
    const auto first = statement.Step();
    if (terms > kNativeOrderMaskTerms) {
      ASSERT_FALSE(first.has_value());
      EXPECT_EQ(ErrorCode::Generic, first.error().code());
      EXPECT_NE(std::string_view::npos, first.error().message().find("integer overflow"));
    } else {
      ASSERT_EQ(ReadStep::Row, TakeValue(first));
      EXPECT_EQ(1, IntegerValue(statement.row()[0]));
      EXPECT_EQ(1, IntegerValue(statement.row()[1]));
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    }
  }
}

TEST(ReadSession, ReversesTheSixtyFourthJoinedLoop) {
  const std::size_t last = kMaximumSelectSources - 1U;
  std::string sql = "SELECT t" + std::to_string(last) + ".id FROM model_rows t0";
  for (std::size_t source = 1; source < kMaximumSelectSources; ++source) {
    sql += " CROSS JOIN model_rows t" + std::to_string(source);
  }
  sql += " WHERE t0.id=1";
  for (std::size_t source = 1; source < last; ++source) {
    sql += " AND t" + std::to_string(source) + ".id=1";
  }
  sql += " ORDER BY t" + std::to_string(last) + ".id DESC LIMIT 1";
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(session, sql);
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(32, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, PublishesInputOrderedBlocksBeforeLaterPredicateError) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT category,score FROM items "
      "WHERE iif(id=4096,abs(-9223372036854775808),1) ORDER BY category,score+0 LIMIT 2");
  for (const std::int64_t expected : {1, 2}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ("category-000" + std::to_string(expected), TextValue(statement.row()[0]));
    EXPECT_EQ(expected, IntegerValue(statement.row()[1]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RetainsNextBlockPredicateErrorBeforePriorBlockRows) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT category,score FROM items "
      "WHERE iif(id=2,abs(-9223372036854775808),1) ORDER BY category,score+0 LIMIT 1");
  const auto failed = statement.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
}

TEST(ReadSession, ReusesTheBlockProducerForJoinedRowsAndScalarDemand) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  {
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT b.category,b.score FROM items a CROSS JOIN items b "
                         "WHERE a.id=1 AND iif(b.id=4096,abs(-9223372036854775808),1) "
                         "ORDER BY b.category,b.score+0 LIMIT 2");
    for (const std::int64_t expected : {1, 2}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ("category-000" + std::to_string(expected), TextValue(statement.row()[0]));
      EXPECT_EQ(expected, IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  ReadStatement scalar = PrepareStatement(
      session,
      "SELECT (SELECT score FROM items WHERE iif(id=4096,abs(-9223372036854775808),1) "
      "ORDER BY category,score+0 LIMIT 2)");
  ASSERT_EQ(ReadStep::Row, TakeValue(scalar.Step()));
  EXPECT_EQ(1, IntegerValue(scalar.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(scalar.Step()));
}

TEST(ReadSession, EvaluatesTheNextBlockPayloadBeforePublishingThePreviousBlock) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT category,iif(id=2,abs(-9223372036854775808),score) FROM items "
                       "ORDER BY category,score+0 LIMIT 1");
  const auto failed = statement.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
}

TEST(ReadSession, SpillsAndResetsOrderedBlocksWithoutLosingPendingRows) {
  const std::string padding(256, 'x');
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = mode,
                .sorter_memory_threshold =
                    ByteCount{mode == TemporaryStoreMode::File ? 32U : 1U << 20U},
            },
    };
    ReadSession session = TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                                      IndexFixturePath().string(), options));
    {
      ReadStatement statement =
          PrepareStatement(session, "SELECT category,score,payload||'" + padding +
                                        "' FROM items WHERE category<='category-0004' "
                                        "ORDER BY category,score+0");
      for (const std::int64_t expected : {1, 2, 3, 4}) {
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        EXPECT_EQ(expected, IntegerValue(statement.row()[1]));
        EXPECT_GE(TextValue(statement.row()[2]).size(), padding.size());
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      EXPECT_EQ(0U, state->live_count);
      EXPECT_EQ(mode == TemporaryStoreMode::File, state->open_count > 0U);
      RequireStatus(statement.Reset());
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(1, IntegerValue(statement.row()[1]));
      RequireStatus(statement.Reset());
      EXPECT_EQ(0U, state->live_count);
    }
    ReadStatement bounded =
        PrepareStatement(session,
                         "SELECT category,score FROM items WHERE category<='category-0004' "
                         "ORDER BY category,score+0 LIMIT ?1 OFFSET ?2");
    for (const std::int64_t offset : {0, 1}) {
      RequireStatus(bounded.Bind(1, SqlValue::Integer(2)));
      RequireStatus(bounded.Bind(2, SqlValue::Integer(offset)));
      for (std::int64_t expected = offset + 1; expected <= offset + 2; ++expected) {
        ASSERT_EQ(ReadStep::Row, TakeValue(bounded.Step()));
        EXPECT_EQ(expected, IntegerValue(bounded.row()[1]));
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(bounded.Step()));
      RequireStatus(bounded.Reset());
      EXPECT_EQ(0U, state->live_count);
    }
    const std::size_t opens = state->open_count;
    RequireStatus(bounded.Bind(1, SqlValue::Integer(0)));
    RequireStatus(bounded.Bind(2, SqlValue::Text("not evaluated")));
    EXPECT_EQ(ReadStep::Done, TakeValue(bounded.Step()));
    EXPECT_EQ(opens, state->open_count);
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, RetainsNullableCollatedAndGrowingPrefixesAcrossBlockYields) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT id,text_key FROM key_rows "
                                             "ORDER BY text_key COLLATE NOCASE,numeric_key+0,id");
  for (const std::int64_t expected : {6, 12, 7, 3, 2, 1, 4, 5, 8, 9, 10, 11}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
    EXPECT_EQ(expected == 6 || expected == 12 || expected == 7,
              statement.row()[1].type() == SqlValueType::Null);
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, StopsAnOrderedInnerLoopAfterTopNRejectsItsNextRow) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT a.id,b.id FROM items a CROSS JOIN items b "
      "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.id LIMIT 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, KeepsOrderedInnerPredicateAndReplayFailuresBeforeCutoff) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT a.id,b.id FROM items a CROSS JOIN items b "
           "WHERE a.id<=2 AND iif(b.id=2,abs(-9223372036854775808),1) ORDER BY b.id LIMIT 1",
           "SELECT a.id,b.id FROM items a CROSS JOIN items b "
           "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.id DESC LIMIT 1",
           "SELECT a.id,b.id FROM items a CROSS JOIN items b "
           "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.id LIMIT -1",
           "SELECT b.id FROM items a RIGHT JOIN items b ON 0 "
           "WHERE iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.id LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  }
}

TEST(ReadSession, PreservesRejectedPayloadOffsetAndOuterReplayOrder) {
  struct Case {
    std::string_view sql;
    std::int64_t first;
    std::int64_t second;
  };
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const Case& test : {
           Case{"SELECT a.id,iif(b.id=2,abs(-9223372036854775808),b.id) "
                "FROM items a CROSS JOIN items b WHERE a.id<=2 ORDER BY b.id LIMIT 1",
                1, 1},
           Case{"SELECT a.id,b.id FROM items a CROSS JOIN items b "
                "WHERE a.id<=2 AND iif(b.id=4,abs(-9223372036854775808),1) "
                "ORDER BY b.id LIMIT 1 OFFSET 1",
                2, 1},
           Case{"SELECT a.id,b.id FROM items a CROSS JOIN model_rows b "
                "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) "
                "ORDER BY b.id DESC LIMIT 1",
                1, 32},
           Case{"SELECT b.id,c.id FROM items a RIGHT JOIN model_rows b ON 0 "
                "CROSS JOIN items c WHERE b.id<=2 "
                "AND iif(c.id=3,abs(-9223372036854775808),1) ORDER BY c.id LIMIT 1",
                1, 1},
       }) {
    SCOPED_TRACE(test.sql);
    ReadStatement statement = PrepareStatement(session, test.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test.first, IntegerValue(statement.row()[0]));
    EXPECT_EQ(test.second, IntegerValue(statement.row()[1]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  ReadStatement null_row = PrepareStatement(session,
                                            "SELECT a.id,b.id FROM items a LEFT JOIN items b ON 0 "
                                            "WHERE a.id<=2 ORDER BY b.id LIMIT 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(null_row.Step()));
  EXPECT_EQ(1, IntegerValue(null_row.row()[0]));
  EXPECT_EQ(SqlValueType::Null, null_row.row()[1].type());
  EXPECT_EQ(ReadStep::Done, TakeValue(null_row.Step()));
  ReadStatement exists = PrepareStatement(
      session,
      "SELECT EXISTS(SELECT a.id FROM items a CROSS JOIN model_rows b "
      "WHERE a.id<=2 AND iif(b.id=32,abs(-9223372036854775808),1) ORDER BY b.id DESC)");
  ASSERT_EQ(ReadStep::Row, TakeValue(exists.Step()));
  EXPECT_EQ(1, IntegerValue(exists.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(exists.Step()));
}

TEST(ReadSession, RetiresNoncoveringOrderedInnerIndexRangesInEitherDirection) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  for (const bool descending : {false, true}) {
    SCOPED_TRACE(descending);
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT a.id,b.id,b.payload,a.payload FROM items a CROSS JOIN items b "
                         "WHERE a.id<=2 AND b.score>=a.id AND b.score<=4 "
                         "AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.score " +
                             std::string{descending ? "DESC" : "ASC"} + " LIMIT 1");
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(descending ? 4 : 3841, IntegerValue(statement.row()[1]));
    EXPECT_NE(SqlValueType::Null, statement.row()[2].type());
    EXPECT_NE(SqlValueType::Null, statement.row()[3].type());
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, KeepsNativeOuterRowIdRangeTraversalBeforeInnerCutoff) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT a.id,b.id,b.payload FROM items a CROSS JOIN items b "
                       "WHERE a.id<=2 AND b.score>=a.id AND b.score<=4 "
                       "AND iif(b.id=3,abs(-9223372036854775808),1) "
                       "ORDER BY b.score DESC LIMIT 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(4, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RebindsJoinedRowIdRangesAcrossDirectionsAndNumericKeyClasses) {
  struct Case {
    SqlValue lower;
    SqlValue upper;
    std::vector<std::int64_t> ids;
  };
  const std::array cases{
      Case{SqlValue::Real(1.5), SqlValue::Text("3"), {2, 3}},
      Case{SqlValue::Text("1"), SqlValue::Real(3.5), {2, 3}},
      Case{SqlValue{}, SqlValue::Integer(4), {}},
      Case{SqlValue::Integer(1), SqlValue{}, {}},
      Case{SqlValue::Text("not-numeric"), SqlValue::Integer(4), {}},
      Case{SqlValue::Integer(1), SqlValue::Blob(ByteBuffer{ByteCount{1}}), {2, 3, 4}},
      Case{SqlValue::Integer(2), SqlValue::Integer(2), {}},
      Case{SqlValue::Real(1.5), SqlValue::Text("3"), {2, 3}},
  };
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const bool reverse : {false, true}) {
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT b.id FROM items a CROSS JOIN items b "
                         "WHERE a.id=1 AND b.id>?1 AND b.id<=?2 ORDER BY b.id " +
                             std::string{reverse ? "DESC" : "ASC"});
    for (const Case& test : cases) {
      SCOPED_TRACE(reverse);
      RequireStatus(statement.Bind(1, test.lower));
      RequireStatus(statement.Bind(2, test.upper));
      for (std::size_t index = 0; index < test.ids.size(); ++index) {
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        EXPECT_EQ(test.ids[reverse ? test.ids.size() - index - 1U : index],
                  IntegerValue(statement.row()[0]));
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Reset());
    }
  }
}

TEST(ReadSession, PreservesJoinedRowIdRangeEndTimingAndCompleteOuterReplay) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view start : {"b.id>10000", "b.id>NULL"}) {
    ReadStatement statement = PrepareStatement(
        session, "SELECT count(*) FROM items a CROSS JOIN items b WHERE a.id=1 AND " +
                     std::string{start} + " AND b.id<abs(-9223372036854775808)");
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  ReadStatement failed =
      PrepareStatement(session,
                       "SELECT count(*) FROM items a CROSS JOIN items b "
                       "WHERE a.id=1 AND b.id>0 AND b.id<abs(-9223372036854775808)");
  const auto error = failed.Step();
  ASSERT_FALSE(error.has_value());
  EXPECT_EQ(ErrorCode::Generic, error.error().code());
  EXPECT_NE(std::string_view::npos, error.error().message().find("integer overflow"));
  const Status finalized = failed.Finalize();
  ASSERT_FALSE(finalized.has_value());
  EXPECT_EQ(ErrorCode::Generic, finalized.error().code());
  for (const std::string_view join : {"RIGHT", "FULL"}) {
    SCOPED_TRACE(join);
    ReadStatement statement = PrepareStatement(
        session, "SELECT a.id,b.id FROM model_rows a " + std::string{join} +
                     " JOIN model_rows b ON a.id=1 AND b.id>=a.id AND b.id<=a.id+1 "
                     "WHERE b.id<=4 ORDER BY b.id");
    for (const std::int64_t id : {1, 2, 3, 4}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      if (id <= 2) {
        EXPECT_EQ(1, IntegerValue(statement.row()[0]));
      } else {
        EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
      }
      EXPECT_EQ(id, IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, PreservesNativeLeadingAndOrderDistinctHiddenKeyErrors) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement leading = PrepareStatement(
      session, "SELECT id FROM items ORDER BY abs(-9223372036854775808),id LIMIT 2");
  const auto failed = leading.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));

  ReadStatement trailing = PrepareStatement(
      session, "SELECT id FROM items ORDER BY id,abs(-9223372036854775808) LIMIT 2");
  for (const std::int64_t expected : {1, 2}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(trailing.Step()));
    EXPECT_EQ(expected, IntegerValue(trailing.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(trailing.Step()));

  ReadStatement single = PrepareStatement(
      session, "SELECT id FROM items WHERE id=1 ORDER BY abs(-9223372036854775808) LIMIT 2");
  ASSERT_EQ(ReadStep::Row, TakeValue(single.Step()));
  EXPECT_EQ(1, IntegerValue(single.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(single.Step()));
}

TEST(ReadSession, AppliesNativeOrderMaskBoundaryBeforeOneRowShortcut) {
  constexpr std::size_t kNativeOrderMaskTerms = 63;
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::size_t terms : {kNativeOrderMaskTerms, kNativeOrderMaskTerms + 1U}) {
    for (const bool one_row : {false, true}) {
      SCOPED_TRACE(terms);
      SCOPED_TRACE(one_row);
      std::string sql = "SELECT id FROM items";
      if (one_row) {
        sql += " WHERE id=1";
      }
      sql += " ORDER BY id";
      for (std::size_t term = 0; term < terms - 2U; ++term) {
        sql += ",id+" + std::to_string(term);
      }
      sql += ",abs(-9223372036854775808) LIMIT 2";
      ReadStatement statement = PrepareStatement(session, sql);
      if (terms > kNativeOrderMaskTerms) {
        const auto failed = statement.Step();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(ErrorCode::Generic, failed.error().code());
        EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
      } else {
        for (std::int64_t expected = 1; expected <= (one_row ? 1 : 2); ++expected) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
        }
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      }
    }
  }
}

TEST(ReadSession, RebindsInputOrderedLimitAndOffsetWithoutVisitingLaterErrors) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT id FROM items "
      "WHERE id<=4 AND iif(id=4,abs(-9223372036854775808),1) ORDER BY id LIMIT ?1 OFFSET ?2");
  for (const std::int64_t offset : {0, 1}) {
    RequireStatus(statement.Bind(1, SqlValue::Integer(2)));
    RequireStatus(statement.Bind(2, SqlValue::Integer(offset)));
    for (std::int64_t expected = offset + 1; expected <= offset + 2; ++expected) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
  RequireStatus(statement.Bind(2, SqlValue::Text("not evaluated")));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ReusesInputOrderedRowsForScalarDemand) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT (SELECT id FROM items "
      "WHERE id<=4 AND iif(id=4,abs(-9223372036854775808),1) ORDER BY id LIMIT 2)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RetainsCapturedOnlyHiddenOrderingErrors) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  {
    ReadStatement captured = PrepareStatement(
        session,
        "SELECT (SELECT i.id FROM items AS i ORDER BY i.id,"
        "iif(o.id=o.id,abs(-9223372036854775808),0) LIMIT 1) FROM items AS o LIMIT 1");
    const auto failed = captured.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  }
  for (const std::string_view sql : {
           "SELECT (SELECT i.id FROM items AS i ORDER BY i.id,"
           "iif(i.id=o.id,abs(-9223372036854775808),0) LIMIT 1) FROM items AS o LIMIT 1",
           "SELECT (SELECT i.id FROM items AS i WHERE i.id=1 ORDER BY i.id,"
           "iif(o.id=o.id,abs(-9223372036854775808),0) LIMIT 1) FROM items AS o LIMIT 1",
       }) {
    ReadStatement safe = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(safe.Step()));
    EXPECT_EQ(1, IntegerValue(safe.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(safe.Step()));
  }
}

TEST(ReadSession, RebindsOrderedLimitBetweenTopNAndExternalSorterStrategies) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session, "SELECT id, name FROM items ORDER BY name||'' LIMIT ?1 OFFSET ?2");

  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(2, IntegerValue(statement.row()[0]));
  EXPECT_EQ("beta", TextValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(-1)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ("beta", TextValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ("gamma", TextValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(std::numeric_limits<std::int64_t>::max())));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ("beta", TextValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ("gamma", TextValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  ReadStatement invalid =
      PrepareStatement(session, "SELECT name FROM items ORDER BY name||'' LIMIT ?1");
  RequireStatus(invalid.Bind(1, SqlValue::Text("invalid")));
  const auto rejected = invalid.Step();
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, rejected.error().code());

  ReadStatement zero =
      PrepareStatement(session, "SELECT name FROM items ORDER BY name||'' LIMIT 0 OFFSET ?1");
  RequireStatus(zero.Bind(1, SqlValue::Text("not evaluated")));
  EXPECT_EQ(ReadStep::Done, TakeValue(zero.Step()));
}

TEST(ReadSession, RejectsNonSelectStatementsAtTheReadOnlyBoundary) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));

  for (const std::string_view sql : {
           "INSERT INTO items(id, name) VALUES(99, 'write')",
           "UPDATE items SET name='write' WHERE id=1",
           "DELETE FROM items WHERE id=1",
           "CREATE TABLE write_attempt(id)",
           "BEGIN",
           "SAVEPOINT write_attempt",
       }) {
    const auto prepared = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(prepared.has_value()) << sql;
    EXPECT_EQ(ErrorCode::Generic, prepared.error().code()) << sql;
    EXPECT_NE(std::string_view::npos,
              prepared.error().message().find("only supports SELECT statements"))
        << sql;
  }
}

TEST(ReadSession, AccumulatesJoinedAggregateRowsAndRetainsEachSourceOwner) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement global =
      PrepareStatement(session,
                       "SELECT count(),sum(a.id),sum(b.id),sum(a._rowid_),sum(b._rowid_) "
                       "FROM Items a CROSS JOIN Items b WHERE a.id<=2");
  ASSERT_EQ(ReadStep::Row, TakeValue(global.Step()));
  const std::array<std::int64_t, 5> expected{6, 9, 12, 9, 12};
  ASSERT_EQ(expected.size(), global.row().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(expected[index], IntegerValue(global.row()[index]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(global.Step()));
  ReadStatement grouped =
      PrepareStatement(session,
                       "SELECT b.id,count(),sum(a.id),min(a._rowid_),max(b.oid) "
                       "FROM Items a,Items b WHERE a.id<=2 GROUP BY b.id ORDER BY b.id");
  for (std::int64_t id = 1; id <= 3; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(grouped.Step()));
    EXPECT_EQ(id, IntegerValue(grouped.row()[0]));
    EXPECT_EQ(2, IntegerValue(grouped.row()[1]));
    EXPECT_EQ(3, IntegerValue(grouped.row()[2]));
    EXPECT_EQ(1, IntegerValue(grouped.row()[3]));
    EXPECT_EQ(id, IntegerValue(grouped.row()[4]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(grouped.Step()));
}

TEST(ReadSession, RebindsJoinedGroupingThroughCompletedRowLimits) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT b.id,sum(a.id) FROM Items a CROSS JOIN Items b WHERE a.id<=?1 "
                       "GROUP BY b.id ORDER BY b.id DESC LIMIT ?2");
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(3, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(2)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(-1)));
  for (std::int64_t id = 3; id > 0; --id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    EXPECT_EQ(3, IntegerValue(statement.row()[1]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ExecutesAndResetsGroupedAggregates) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT score IS NULL,count(),min(id) FROM items "
                                             "GROUP BY score IS NULL ORDER BY 1");

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(3U, statement.row().size());
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ(2, IntegerValue(statement.row()[1]));
  EXPECT_EQ(1, IntegerValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(3, IntegerValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  RequireStatus(statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
}

TEST(ReadSession, ExecutesAndResetsAggregateModifiers) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT score IS NULL,"
                       "group_concat(name ORDER BY id DESC) FILTER (WHERE id>1),"
                       "count(DISTINCT category) "
                       "FROM items GROUP BY score IS NULL ORDER BY 1");

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(3U, statement.row().size());
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ("beta", TextValue(statement.row()[1]));
  EXPECT_EQ(2, IntegerValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ("gamma", TextValue(statement.row()[1]));
  EXPECT_EQ(0, IntegerValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));

  RequireStatus(statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ("beta", TextValue(statement.row()[1]));
  RequireStatus(statement.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
}

TEST(ReadSession, ExecutesAndResetsAggregateDistinctAndCompoundCores) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement distinct = PrepareStatement(
      session, "SELECT DISTINCT count() AS row_count FROM items GROUP BY score IS NULL ORDER BY 1");
  ASSERT_EQ(1U, distinct.result_columns().size());
  EXPECT_EQ("row_count", distinct.result_columns()[0].name);
  EXPECT_EQ(ReadStep::Row, TakeValue(distinct.Step()));
  EXPECT_EQ(1, IntegerValue(distinct.row()[0]));
  EXPECT_EQ(ReadStep::Row, TakeValue(distinct.Step()));
  EXPECT_EQ(2, IntegerValue(distinct.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(distinct.Step()));
  RequireStatus(distinct.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(distinct.Step()));
  EXPECT_EQ(1, IntegerValue(distinct.row()[0]));

  ReadStatement compound =
      PrepareStatement(session,
                       "SELECT count() AS value FROM items WHERE id>=?1 "
                       "UNION ALL SELECT sum(id) FROM items WHERE id>=?2 ORDER BY 1");
  const auto execute = [&](std::int64_t first, std::int64_t second, std::int64_t expected_first,
                           std::int64_t expected_second) {
    RequireStatus(compound.Bind(1, SqlValue::Integer(first)));
    RequireStatus(compound.Bind(2, SqlValue::Integer(second)));
    EXPECT_EQ(ReadStep::Row, TakeValue(compound.Step()));
    EXPECT_EQ(expected_first, IntegerValue(compound.row()[0]));
    EXPECT_EQ(ReadStep::Row, TakeValue(compound.Step()));
    EXPECT_EQ(expected_second, IntegerValue(compound.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(compound.Step()));
  };
  execute(2, 2, 2, 5);
  RequireStatus(compound.Reset());
  execute(3, 3, 1, 3);
}

TEST(ReadSession, IntegratesAggregateMetadataRebindingAndTemporaryModes) {
  constexpr ByteCount kMemoryBudget{64U * 1024U};
  constexpr ByteCount kFileBudget{2048};
  const ReadSessionOptions memory_options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::Memory,
              .sorter_memory_threshold = kMemoryBudget,
          },
  };
  ReadSession memory =
      TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string(), memory_options));
  ReadStatement memory_statement = PrepareStatement(memory, kIntegratedAggregateSql);
  ExerciseIntegratedAggregate(memory_statement);

  const auto file_state = std::make_shared<TemporaryFileState>();
  const ReadSessionOptions file_options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = kFileBudget,
          },
  };
  ReadSession file =
      TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(file_state),
                                  ReadCompatibilityFixturePath().string(), file_options));
  ReadStatement file_statement = PrepareStatement(file, kIntegratedAggregateSql);
  ExerciseIntegratedAggregate(file_statement);
  EXPECT_GT(file_state->open_count, 0U);
  EXPECT_LE(file_state->peak_live_count, 2U);
  EXPECT_EQ(0U, file_state->live_count);
}

TEST(ReadSession, CleansAggregateTemporaryFilesAfterInjectedFailure) {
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
  ReadStatement statement = PrepareStatement(session, kIntegratedAggregateSql);
  RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(0)));
  state->writes_until_failure = 0U;

  const Result<ReadStep> failed = statement.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_GT(state->open_count, 0U);
  EXPECT_LE(state->peak_live_count, 2U);
  EXPECT_EQ(0U, state->live_count);

  const Status reset = statement.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  while (TakeValue(statement.Step()) == ReadStep::Row) {
  }
  EXPECT_EQ(0U, state->live_count);
  RequireStatus(statement.Finalize());
}

TEST(ReadSession, CleansJoinedAggregateStateAfterPmaFlushFailure) {
  struct Case {
    std::string_view sql;
    std::int64_t first_count = 32;
  };
  const std::array queries{
      Case{.sql = "SELECT b.id,count(),group_concat(a.id ORDER BY a.id DESC) "
                  "FROM model_rows a CROSS JOIN model_rows b GROUP BY b.id ORDER BY b.id"},
      Case{.sql =
               "SELECT a.id,count(),group_concat(b.id ORDER BY b.id DESC) "
               "FROM model_rows a LEFT JOIN model_rows b ON a.id<32 GROUP BY a.id ORDER BY a.id"},
      Case{.sql = "SELECT a.id,count(),group_concat(c.id ORDER BY c.id DESC) "
                  "FROM model_rows a LEFT JOIN items b USING(id) CROSS JOIN model_rows c "
                  "GROUP BY a.id ORDER BY a.id"},
      Case{.sql = "SELECT coalesce(a.id,b.id),count(),group_concat(c.id ORDER BY c.id DESC) "
                  "FROM model_rows a FULL JOIN model_rows b ON 0 CROSS JOIN model_rows c "
                  "GROUP BY coalesce(a.id,b.id) ORDER BY coalesce(a.id,b.id)",
           .first_count = 64},
  };
  for (const Case& test_case : queries) {
    SCOPED_TRACE(test_case.sql);
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = TemporaryStoreMode::File,
                .sorter_memory_threshold = ByteCount{32U << 10U},
            },
    };
    ReadSession session =
        TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                    ReadCompatibilityFixturePath().string(), options));
    ReadStatement statement = PrepareStatement(session, test_case.sql);
    state->writes_until_failure = 0U;
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_GT(state->open_count, 0U);
    EXPECT_LE(state->peak_live_count, 2U);
    EXPECT_EQ(0U, state->live_count);
    const auto reset = statement.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(ErrorCode::Io, reset.error().code());
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(test_case.first_count, IntegerValue(statement.row()[1]));
    std::size_t rows = 1;
    while (TakeValue(statement.Step()) == ReadStep::Row) {
      ++rows;
    }
    EXPECT_EQ(32U, rows);
    EXPECT_EQ(0U, state->live_count);
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, PreservesNumericComparisonAgainstIndexedTextSpellings) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session,
      "SELECT id FROM key_rows "
      "WHERE text_key=(SELECT numeric_key FROM probe_rows WHERE id=1) ORDER BY id");
  for (const std::int64_t expected : {1, 2, 3}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RebindsTypedJoinedIndexKeysAfterSuspensionAndCompletion) {
  struct Case {
    SqlValue key;
    std::vector<std::int64_t> ids;
  };
  const std::array cases{
      Case{.key = SqlValue::Integer(1), .ids = {1}},
      Case{.key = SqlValue::Text("01"), .ids = {2}},
      Case{.key = SqlValue::Real(1.0), .ids = {}},
      Case{.key = SqlValue::Text("ALPHA"), .ids = {4, 5}},
      Case{.key = SqlValue{}, .ids = {}},
      Case{.key = SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("1"))), .ids = {}},
      Case{.key = SqlValue::Text("1"), .ids = {1}},
  };
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const bool noncovering : {false, true}) {
    SCOPED_TRACE(noncovering);
    ReadStatement statement = PrepareStatement(
        session, "SELECT b.id" +
                     std::string{noncovering ? ",b.payload,b.default_text,b.real_key" : ""} +
                     " FROM probe_rows p CROSS JOIN key_rows b "
                     "WHERE p.id=1 AND b.text_key=?1" +
                     (noncovering ? "" : " ORDER BY b.id"));
    for (const bool complete : {false, true}) {
      for (const Case& test_case : cases) {
        RequireStatus(statement.Bind(1, test_case.key));
        for (const std::int64_t id : test_case.ids) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          EXPECT_EQ(id, IntegerValue(statement.row()[0]));
          if (noncovering) {
            ASSERT_EQ(4U, statement.row().size());
            EXPECT_EQ(SqlValueType::Text, statement.row()[1].type());
            EXPECT_EQ("fallback", TextValue(statement.row()[2]));
            EXPECT_EQ(SqlValueType::Real, statement.row()[3].type());
          }
          if (!complete) {
            break;
          }
        }
        if (complete || test_case.ids.empty()) {
          EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        }
        RequireStatus(statement.Reset());
      }
    }
  }
}

TEST(ReadSession, PublishesPreservedUsingKeysForQualifiedWildcards) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT a.*,a.id,b.id FROM probe_rows a "
                                             "FULL JOIN key_rows b USING(id) WHERE b.id=12");
  ASSERT_EQ(7U, statement.result_columns().size());
  EXPECT_EQ(std::nullopt, statement.result_columns()[0].declared_type);
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(7U, statement.row().size());
  EXPECT_EQ(12, statement.row()[0].integer_value());
  for (std::size_t index = 1; index <= 5; ++index) {
    EXPECT_EQ(SqlValueType::Null, statement.row()[index].type());
  }
  EXPECT_EQ(12, statement.row()[6].integer_value());
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, KeepsWildcardOwnerNamesSeparateFromPreservedValueMetadata) {
  const auto fixture = JoinedIndexFixturePath().parent_path().parent_path() / "wildcard_namespace" /
                       "sqlite-3.54.0-wildcard-namespace.db";
  ReadSession session = TakeValue(ReadSession::Open(fixture.string()));
  for (const std::string_view join : {"LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    for (const bool key_column : {false, true}) {
      for (const bool qualified : {false, true}) {
        SCOPED_TRACE(join);
        SCOPED_TRACE(key_column);
        SCOPED_TRACE(qualified);
        ReadStatement statement = PrepareStatement(
            session, "SELECT " + std::string{qualified ? "a.*" : "*"} +
                         ",a.ID,b.id FROM wild_l a " + std::string{join} + " wild_r b USING(" +
                         std::string{key_column ? "\"Key\"" : "ID"} + ")");
        const std::size_t wildcard_columns = qualified ? 3U : 5U;
        ASSERT_EQ(wildcard_columns + 2U, statement.result_columns().size());
        const std::size_t key = key_column ? 1U : 0U;
        EXPECT_EQ(key_column ? "Key" : "ID", statement.result_columns()[key].name);
        const std::optional<std::string> expected =
            join == "FULL JOIN"    ? std::nullopt
            : join == "RIGHT JOIN" ? std::optional<std::string>{key_column ? "NUMERIC" : "INTEGER"}
                                   : std::optional<std::string>{key_column ? "TEXT" : "INT"};
        EXPECT_EQ(expected, statement.result_columns()[key].declared_type);
        EXPECT_EQ(std::optional<std::string>{"INT"},
                  statement.result_columns()[wildcard_columns].declared_type);
        EXPECT_EQ(std::optional<std::string>{"INTEGER"},
                  statement.result_columns()[wildcard_columns + 1U].declared_type);
        EXPECT_EQ("ID", statement.result_columns()[wildcard_columns].name);
        EXPECT_EQ("id", statement.result_columns()[wildcard_columns + 1U].name);
        RequireStatus(statement.Finalize());
      }
    }
  }
}

TEST(ReadSession, MatchesIndependentJoinedIndexNullAndPreservationModels) {
  const std::array<std::optional<std::string_view>, 6> left_keys{
      "1", "ALPHA", std::nullopt, "beta", "missing", "fallback",
  };
  const std::array<std::optional<std::string_view>, 12> right_keys{
      "1",          "01",   "0001", "alpha", "ALPHA", std::nullopt,
      std::nullopt, "beta", "beta", "same",  "same",  std::nullopt,
  };
  struct Join {
    std::string_view sql;
    bool preserve_left = false;
    bool preserve_right = false;
  };
  const std::array joins{
      Join{.sql = "JOIN"},
      Join{.sql = "LEFT JOIN", .preserve_left = true},
      Join{.sql = "RIGHT JOIN", .preserve_right = true},
      Join{.sql = "FULL JOIN", .preserve_left = true, .preserve_right = true},
  };
  const auto matches = [](std::optional<std::string_view> left,
                          std::optional<std::string_view> right, std::string_view operation) {
    if (!left.has_value() || !right.has_value()) {
      return operation == " IS " && !left.has_value() && !right.has_value();
    }
    const auto fold = [](char character) {
      return character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a')
                                                  : character;
    };
    const auto order = std::lexicographical_compare_three_way(
        left->begin(), left->end(), right->begin(), right->end(),
        [&](char first, char second) { return fold(first) <=> fold(second); });
    if (operation == "=" || operation == " IS ") {
      return order == 0;
    }
    if (operation == ">") {
      return order > 0;
    }
    if (operation == ">=") {
      return order >= 0;
    }
    if (operation == "<") {
      return order < 0;
    }
    if (operation == "<=") {
      return order <= 0;
    }
    throw std::runtime_error{"unknown independent joined-index model operation"};
  };
  using Pair = std::pair<std::optional<std::int64_t>, std::optional<std::int64_t>>;
  constexpr std::array<std::string_view, 12> kPayloads{
      "one",      "zero-one",  "zeros-one", "alpha",    "upper-alpha", "null-one",
      "null-two", "beta-null", "beta-five", "same-one", "same-two",    "null-three",
  };
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const bool noncovering : {false, true}) {
    SCOPED_TRACE(noncovering);
    for (const Join& join : joins) {
      for (const std::string_view operation : {"=", " IS ", ">", ">=", "<", "<="}) {
        ReadStatement statement = PrepareStatement(
            session,
            "SELECT p.id,b.id" + std::string{noncovering ? ",b.payload" : ""} +
                " FROM probe_rows p " + std::string{join.sql} + " key_rows b ON b.text_key" +
                std::string{operation} +
                "p.text_key AND b.id>?1 WHERE p.id IS NULL OR p.id<=?2 ORDER BY p.id,b.id");
        for (const std::int64_t floor : {0, 4, 12}) {
          for (const std::int64_t cutoff : {0, 2, 6}) {
            SCOPED_TRACE(::testing::Message() << join.sql << " operation=" << operation
                                              << " floor=" << floor << " cutoff=" << cutoff);
            std::vector<Pair> expected;
            std::array<bool, right_keys.size()> matched_right{};
            for (std::size_t left = 0; left < left_keys.size(); ++left) {
              const auto left_id = static_cast<std::int64_t>(left + 1U);
              bool matched_left = false;
              for (std::size_t right = 0; right < right_keys.size(); ++right) {
                const auto right_id = static_cast<std::int64_t>(right + 1U);
                if (right_id > floor && matches(right_keys[right], left_keys[left], operation)) {
                  matched_left = true;
                  matched_right[right] = true;
                  if (left_id <= cutoff) {
                    expected.emplace_back(left_id, right_id);
                  }
                }
              }
              if (join.preserve_left && !matched_left && left_id <= cutoff) {
                expected.emplace_back(left_id, std::nullopt);
              }
            }
            if (join.preserve_right) {
              for (std::size_t right = 0; right < right_keys.size(); ++right) {
                if (!matched_right[right]) {
                  expected.emplace_back(std::nullopt, static_cast<std::int64_t>(right + 1U));
                }
              }
            }
            std::ranges::sort(expected);
            RequireStatus(statement.Bind(1, SqlValue::Integer(floor)));
            RequireStatus(statement.Bind(2, SqlValue::Integer(cutoff)));
            for (const Pair& row : expected) {
              ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
              ASSERT_EQ(noncovering ? 3U : 2U, statement.row().size());
              EXPECT_EQ(row.first.has_value() ? SqlValueType::Integer : SqlValueType::Null,
                        statement.row()[0].type());
              EXPECT_EQ(row.second.has_value() ? SqlValueType::Integer : SqlValueType::Null,
                        statement.row()[1].type());
              EXPECT_EQ(row.first, statement.row()[0].integer_value());
              EXPECT_EQ(row.second, statement.row()[1].integer_value());
              if (noncovering) {
                if (row.second.has_value()) {
                  EXPECT_EQ(kPayloads[static_cast<std::size_t>(*row.second - 1)],
                            TextValue(statement.row()[2]));
                } else {
                  EXPECT_EQ(SqlValueType::Null, statement.row()[2].type());
                }
              }
            }
            EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
            RequireStatus(statement.Reset());
          }
        }
      }
    }
  }
}

TEST(ReadSession, RejectsNullKeysFromUpperOnlyIndexRanges) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session, "SELECT count(*) FROM key_rows WHERE numeric_key<3");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(1U, statement.row().size());
  EXPECT_EQ(4, statement.row()[0].integer_value());
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RebindsUpperOnlyRangesAcrossNullablePrefixesAndSuspension) {
  const std::array<std::optional<std::int64_t>, 12> numeric_keys{
      1, 1, 1, 2, 3, std::nullopt, 4, std::nullopt, 5, 6, 6, std::nullopt,
  };
  struct Prefix {
    std::string_view predicate;
    bool is_null_prefix = false;
  };
  const std::array prefixes{
      Prefix{.predicate = ""},
      Prefix{.predicate = "default_text='fallback' AND "},
      Prefix{.predicate = "text_key IS NULL AND ", .is_null_prefix = true},
  };
  struct Key {
    SqlValue value;
    std::optional<std::int64_t> upper;
  };
  const std::array keys{
      Key{.value = SqlValue{}, .upper = std::nullopt},
      Key{.value = SqlValue::Integer(3), .upper = 3},
      Key{.value = SqlValue::Text("3"), .upper = 3},
      Key{.value = SqlValue::Integer(5), .upper = 5},
      Key{.value = SqlValue::Integer(0), .upper = 0},
  };
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const bool noncovering : {false, true}) {
    for (const Prefix& prefix : prefixes) {
      SCOPED_TRACE(prefix.predicate);
      SCOPED_TRACE(noncovering);
      ReadStatement statement =
          PrepareStatement(session, "SELECT id" + std::string{noncovering ? ",payload" : ""} +
                                        " FROM key_rows WHERE " + std::string{prefix.predicate} +
                                        "numeric_key<?1 ORDER BY id");
      for (const bool complete : {false, true}) {
        for (const Key& key : keys) {
          std::vector<std::int64_t> expected;
          for (std::size_t index = 0; index < numeric_keys.size(); ++index) {
            if (key.upper.has_value() && numeric_keys[index].has_value() &&
                *numeric_keys[index] < *key.upper &&
                (!prefix.is_null_prefix || index == 5U || index == 6U || index == 11U)) {
              expected.push_back(static_cast<std::int64_t>(index + 1U));
            }
          }
          RequireStatus(statement.Bind(1, key.value));
          for (const std::int64_t id : expected) {
            ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
            EXPECT_EQ(id, IntegerValue(statement.row()[0]));
            if (noncovering) {
              ASSERT_EQ(2U, statement.row().size());
              EXPECT_EQ(SqlValueType::Text, statement.row()[1].type());
            }
            if (!complete) {
              break;
            }
          }
          if (complete || expected.empty()) {
            EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
          }
          RequireStatus(statement.Reset());
        }
      }
    }
  }
}

TEST(ReadSession, ExcludesRangeNullsFromGroupedHavingAndIndexedExtrema) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const std::string_view sql :
       {"SELECT numeric_key,count(*) FROM key_rows WHERE numeric_key<3 "
        "GROUP BY numeric_key ORDER BY numeric_key",
        "SELECT numeric_key,count(*) FROM key_rows GROUP BY numeric_key "
        "HAVING numeric_key<3 ORDER BY numeric_key"}) {
    SCOPED_TRACE(sql);
    ReadStatement grouped = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(grouped.Step()));
    EXPECT_EQ(1, IntegerValue(grouped.row()[0]));
    EXPECT_EQ(3, IntegerValue(grouped.row()[1]));
    ASSERT_EQ(ReadStep::Row, TakeValue(grouped.Step()));
    EXPECT_EQ(2, IntegerValue(grouped.row()[0]));
    EXPECT_EQ(1, IntegerValue(grouped.row()[1]));
    EXPECT_EQ(ReadStep::Done, TakeValue(grouped.Step()));
  }
  for (const std::string_view prefix : {"", "default_text='fallback' AND "}) {
    for (const bool maximum : {false, true}) {
      const std::string sql = "SELECT " + std::string{maximum ? "max" : "min"} +
                              "(numeric_key) FROM key_rows WHERE " + std::string{prefix} +
                              "numeric_key<3";
      SCOPED_TRACE(sql);
      ReadStatement extremum = PrepareStatement(session, sql);
      ASSERT_EQ(ReadStep::Row, TakeValue(extremum.Step()));
      EXPECT_EQ(maximum ? 2 : 1, IntegerValue(extremum.row()[0]));
      EXPECT_EQ(ReadStep::Done, TakeValue(extremum.Step()));
    }
  }
  ReadStatement empty = PrepareStatement(session,
                                         "SELECT min(numeric_key),payload FROM key_rows "
                                         "WHERE numeric_key<0");
  ASSERT_EQ(ReadStep::Row, TakeValue(empty.Step()));
  ASSERT_EQ(2U, empty.row().size());
  EXPECT_EQ(SqlValueType::Null, empty.row()[0].type());
  EXPECT_EQ(SqlValueType::Null, empty.row()[1].type());
  EXPECT_EQ(ReadStep::Done, TakeValue(empty.Step()));
}

TEST(ReadSession, RebindsJoinedRangesAcrossNullContradictoryAndTypedKeys) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT b.id,b.payload,typeof(b.real_key),b.real_key FROM probe_rows p "
                       "LEFT JOIN key_rows b ON b.numeric_key>=?1 AND b.numeric_key<?2 "
                       "WHERE p.id=2 ORDER BY b.id");
  struct Case {
    SqlValue lower;
    SqlValue upper;
    std::vector<std::int64_t> ids;
  };
  const std::array cases{
      Case{.lower = SqlValue::Integer(1), .upper = SqlValue::Integer(3), .ids = {1, 2, 3, 4}},
      Case{.lower = SqlValue{}, .upper = SqlValue::Integer(3), .ids = {}},
      Case{.lower = SqlValue::Integer(3), .upper = SqlValue::Integer(3), .ids = {}},
      Case{.lower = SqlValue::Real(2.5), .upper = SqlValue::Text("5"), .ids = {5, 7}},
      Case{.lower = SqlValue::Text("2"), .upper = SqlValue::Real(5.0), .ids = {4, 5, 7}},
      Case{.lower = SqlValue::Integer(1), .upper = SqlValue{}, .ids = {}},
      Case{.lower = SqlValue::Integer(99), .upper = SqlValue::Integer(100), .ids = {}},
      Case{.lower = SqlValue::Integer(1), .upper = SqlValue::Integer(3), .ids = {1, 2, 3, 4}},
  };
  for (const Case& test_case : cases) {
    RequireStatus(statement.Bind(1, test_case.lower));
    RequireStatus(statement.Bind(2, test_case.upper));
    if (test_case.ids.empty()) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      ASSERT_EQ(4U, statement.row().size());
      EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
      EXPECT_EQ(SqlValueType::Null, statement.row()[1].type());
      EXPECT_EQ("null", TextValue(statement.row()[2]));
      EXPECT_EQ(SqlValueType::Null, statement.row()[3].type());
    } else {
      for (const std::int64_t id : test_case.ids) {
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        ASSERT_EQ(4U, statement.row().size());
        EXPECT_EQ(id, IntegerValue(statement.row()[0]));
        EXPECT_EQ(SqlValueType::Text, statement.row()[1].type());
        EXPECT_EQ("real", TextValue(statement.row()[2]));
        EXPECT_EQ(SqlValueType::Real, statement.row()[3].type());
      }
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
}

TEST(ReadSession, DefersJoinedIndexReadsForZeroLimitAndRecoversTypedReadFailure) {
  for (const std::string_view predicate :
       {"b.text_key=p.text_key", "b.text_key>=p.text_key AND b.text_key<=p.text_key",
        "b.text_key<=p.text_key AND +b.id>=4 AND +b.id<=5"}) {
    SCOPED_TRACE(predicate);
    const auto state = std::make_shared<TemporaryFileState>();
    ReadSession session = TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                                      JoinedIndexFixturePath().string()));
    ReadStatement root =
        PrepareStatement(session, "SELECT rootpage FROM sqlite_schema WHERE name='keys_text_num'");
    ASSERT_EQ(ReadStep::Row, TakeValue(root.Step()));
    const auto page = IntegerValue(root.row()[0]);
    ASSERT_GT(page, 0);
    RequireStatus(root.Finalize());
    ReadStatement statement = PrepareStatement(
        session, "SELECT p.id,b.id FROM probe_rows p JOIN key_rows b ON " + std::string{predicate} +
                     " WHERE p.id=2 ORDER BY b.id+0 LIMIT ?1");
    RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
    state->main_read_failure_offset = FileOffset{(static_cast<std::uint64_t>(page) - 1U) * 512U};
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(0U, state->main_read_failures);
    ASSERT_TRUE(state->main_read_failure_offset.has_value());
    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Integer(-1)));
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(1U, state->main_read_failures);
    EXPECT_EQ(0U, state->live_count);
    const auto reset = statement.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(ErrorCode::Io, reset.error().code());
    for (const std::int64_t id : {4, 5}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(2, IntegerValue(statement.row()[0]));
      EXPECT_EQ(id, IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(4, IntegerValue(statement.row()[1]));
    RequireStatus(statement.Finalize());
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, BypassesBothNoncoveringRootsForZeroLimitAndRecoversEitherReadFailure) {
  for (const std::string_view predicate :
       {"b.text_key=p.text_key", "b.text_key>=p.text_key AND b.text_key<=p.text_key"}) {
    for (const std::string_view object : {"keys_text_num", "key_rows"}) {
      for (const std::int64_t probe : {2, 5}) {
        SCOPED_TRACE(::testing::Message() << predicate << " " << object << " probe=" << probe);
        const auto state = std::make_shared<TemporaryFileState>();
        ReadSession session = TakeValue(ReadSession::Open(
            std::make_unique<TemporaryTrackingVfs>(state), JoinedIndexFixturePath().string()));
        ReadStatement root = PrepareStatement(
            session, "SELECT rootpage FROM sqlite_schema WHERE name='" + std::string{object} + "'");
        ASSERT_EQ(ReadStep::Row, TakeValue(root.Step()));
        const auto page = IntegerValue(root.row()[0]);
        ASSERT_GT(page, 0);
        RequireStatus(root.Finalize());
        ReadStatement statement = PrepareStatement(
            session,
            "SELECT p.id,b.id,b.payload,b.default_text,b.real_key FROM probe_rows p "
            "JOIN key_rows b ON " +
                std::string{predicate} + " WHERE p.id=" + std::to_string(probe) + " LIMIT ?1");
        RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
        state->main_read_failure_offset =
            FileOffset{(static_cast<std::uint64_t>(page) - 1U) * 512U};
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        EXPECT_EQ(0U, state->main_read_failures);
        ASSERT_TRUE(state->main_read_failure_offset.has_value());
        RequireStatus(statement.Reset());
        RequireStatus(statement.Bind(1, SqlValue::Integer(-1)));
        const auto failed = statement.Step();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(ErrorCode::Io, failed.error().code());
        EXPECT_EQ(1U, state->main_read_failures);
        EXPECT_EQ(0U, state->live_count);
        const auto reset = statement.Reset();
        ASSERT_FALSE(reset.has_value());
        EXPECT_EQ(ErrorCode::Io, reset.error().code());
        if (probe == 2) {
          for (const std::int64_t id : {4, 5}) {
            ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
            ASSERT_EQ(5U, statement.row().size());
            EXPECT_EQ(2, IntegerValue(statement.row()[0]));
            EXPECT_EQ(id, IntegerValue(statement.row()[1]));
            EXPECT_EQ(id == 4 ? "alpha" : "upper-alpha", TextValue(statement.row()[2]));
            EXPECT_EQ("fallback", TextValue(statement.row()[3]));
            EXPECT_EQ(SqlValueType::Real, statement.row()[4].type());
            EXPECT_EQ(id == 4 ? 2.5 : 3.5, statement.row()[4].real_value());
          }
        }
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        RequireStatus(statement.Reset());
        RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
        if (probe == 2) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          EXPECT_EQ(4, IntegerValue(statement.row()[1]));
        } else {
          EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        }
        RequireStatus(statement.Finalize());
        EXPECT_EQ(0U, state->live_count);
      }
    }
  }
}

TEST(ReadSession, RetainsJoinedScanWhenMemoryTemporaryBudgetIsOneByte) {
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::Memory,
              .sorter_memory_threshold = ByteCount{1},
          },
  };
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string(), options));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT count(b.id) FROM items a JOIN items b "
                                             "ON b.payload=a.payload WHERE a.id<=32");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(32, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ExecutesSixtyFourJoinedCoveringPrefixesInOneSourcePipeline) {
  ReadSession session = TakeValue(ReadSession::Open(IndexFixturePath().string()));
  std::string sql = "SELECT t0.id,t63.id FROM items t0";
  for (std::size_t source = 1; source < 64U; ++source) {
    sql += " JOIN items t" + std::to_string(source) + " ON t" + std::to_string(source) +
           ".category=t" + std::to_string(source - 1U) + ".category";
  }
  sql += " WHERE t0.id=1";
  ReadStatement statement = PrepareStatement(session, sql);
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(2U, statement.row().size());
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}
}  // namespace
}  // namespace modern_sqlite
