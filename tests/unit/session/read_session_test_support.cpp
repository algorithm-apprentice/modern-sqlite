#include "tests/unit/session/read_session_test_support.hpp"

namespace modern_sqlite::read_session_test_support {

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] std::filesystem::path FixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "catalog_loader" / "sqlite-3.54.0-catalog.db";
}

[[nodiscard]] std::filesystem::path ReadCompatibilityFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "read_compatibility" / "sqlite-3.54.0-read-compatibility.db";
}

[[nodiscard]] std::filesystem::path MembershipFixturePath() {
  return ReadCompatibilityFixturePath().parent_path().parent_path() / "in_membership" /
         "sqlite-3.54.0-in-membership.db";
}

[[nodiscard]] std::filesystem::path IndexFixturePath() {
  return ReadCompatibilityFixturePath().parent_path().parent_path() / "index_performance" /
         "indexed.db";
}

[[nodiscard]] std::filesystem::path JoinedIndexFixturePath() {
  return ReadCompatibilityFixturePath().parent_path().parent_path() / "joined_index" /
         "sqlite-3.54.0-joined-index.db";
}

[[nodiscard]] std::filesystem::path SessionFixturePath(std::string_view name) {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "session" / std::string{name};
}

[[nodiscard]] std::filesystem::path UniquePath(std::string_view label) {
  static std::atomic<std::uint64_t> sequence{0};
  return std::filesystem::temp_directory_path() /
         ("modern-sqlite-session-" + std::string{label} + "-" +
          std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".db");
}

[[nodiscard]] ReadStatement PrepareStatement(ReadSession& session, std::string_view sql) {
  ReadPrepareOutput output = TakeValue(session.Prepare(Utf8View{sql}));
  if (!output.statement.has_value()) {
    throw std::runtime_error{"session test SQL produced no statement"};
  }
  return std::move(*output.statement);
}

[[nodiscard]] std::int64_t IntegerValue(const SqlValue& value) {
  const std::optional<std::int64_t> integer = value.integer_value();
  if (!integer.has_value()) {
    throw std::runtime_error{"expected integer session result"};
  }
  return *integer;
}

[[nodiscard]] std::string_view TextValue(const SqlValue& value) {
  const std::optional<Utf8View> text = value.text_value();
  if (!text.has_value()) {
    throw std::runtime_error{"expected text session result"};
  }
  return text->bytes();
}

void ExpectIntegratedAggregateMetadata(const ReadStatement& statement) {
  constexpr std::array<std::string_view, 5> kNames{
      "missing_value", "row_count", "first_label", "labels", "signs",
  };
  ASSERT_EQ(kNames.size(), statement.result_columns().size());
  for (std::size_t index = 0; index < kNames.size(); ++index) {
    EXPECT_EQ(kNames[index], statement.result_columns()[index].name);
    EXPECT_EQ(std::nullopt, statement.result_columns()[index].declared_type);
    EXPECT_EQ(TypeAffinity::None, statement.result_columns()[index].affinity);
  }
}

void ExpectIntegratedAggregateFirstExecution(ReadStatement& statement) {
  RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(0)));

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(5U, statement.row().size());
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ(21, IntegerValue(statement.row()[1]));
  EXPECT_EQ("row-02", TextValue(statement.row()[2]));
  EXPECT_EQ(
      "row-32,row-30,row-29,row-27,row-26,row-24,row-23,row-21,row-20,row-18,"
      "row-17,row-15,row-14",
      TextValue(statement.row()[3]));
  EXPECT_EQ(2, IntegerValue(statement.row()[4]));

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(11, IntegerValue(statement.row()[1]));
  EXPECT_EQ("row-01", TextValue(statement.row()[2]));
  EXPECT_EQ("row-31,row-28,row-25,row-22,row-19,row-16,row-13", TextValue(statement.row()[3]));
  EXPECT_EQ(2, IntegerValue(statement.row()[4]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

void ExpectIntegratedAggregateReboundExecution(ReadStatement& statement) {
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(40)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(15)));

  EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  ASSERT_EQ(5U, statement.row().size());
  EXPECT_EQ(0, IntegerValue(statement.row()[0]));
  EXPECT_EQ(21, IntegerValue(statement.row()[1]));
  EXPECT_EQ("row-02", TextValue(statement.row()[2]));
  EXPECT_EQ("row-32,row-30,row-29,row-27", TextValue(statement.row()[3]));
  EXPECT_EQ(2, IntegerValue(statement.row()[4]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

void ExerciseIntegratedAggregate(ReadStatement& statement) {
  ExpectIntegratedAggregateMetadata(statement);
  ExpectIntegratedAggregateFirstExecution(statement);
  ExpectIntegratedAggregateReboundExecution(statement);
  RequireStatus(statement.Finalize());
}

void ExercisePreservedRightMatchFailure(std::string_view sql, std::int64_t expected) {
  const auto state = std::make_shared<TemporaryFileState>();
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = ByteCount{32U << 10U},
          },
  };
  ReadSession session = TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                                    IndexFixturePath().string(), options));
  ReadStatement statement = PrepareStatement(session, sql);
  state->writes_until_failure = 0U;
  const auto failed = statement.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_GT(state->open_count, 0U);
  EXPECT_EQ(0U, state->live_count);
  const auto reset = statement.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
  EXPECT_EQ(expected, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  EXPECT_EQ(0U, state->live_count);
  RequireStatus(statement.Finalize());
}

}  // namespace modern_sqlite::read_session_test_support
