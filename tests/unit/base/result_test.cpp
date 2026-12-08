#include "modern_sqlite/base/result.hpp"

#include <gtest/gtest.h>

#include <array>
#include <concepts>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace modern_sqlite {
namespace {

static_assert(std::same_as<Result<int>, std::expected<int, Error>>);
static_assert(std::same_as<Status, std::expected<void, Error>>);

constexpr int ExtendedSqliteCode(int primary_code, int extension) {
  return primary_code + (extension * 256);
}

constexpr std::array<std::pair<ErrorCode, int>, 26> kPrimaryCodes{{
    {ErrorCode::Generic, 1},
    {ErrorCode::Internal, 2},
    {ErrorCode::PermissionDenied, 3},
    {ErrorCode::Aborted, 4},
    {ErrorCode::Busy, 5},
    {ErrorCode::Locked, 6},
    {ErrorCode::OutOfMemory, 7},
    {ErrorCode::ReadOnly, 8},
    {ErrorCode::Interrupted, 9},
    {ErrorCode::Io, 10},
    {ErrorCode::Corruption, 11},
    {ErrorCode::NotFound, 12},
    {ErrorCode::Full, 13},
    {ErrorCode::CannotOpen, 14},
    {ErrorCode::Protocol, 15},
    {ErrorCode::Empty, 16},
    {ErrorCode::SchemaChanged, 17},
    {ErrorCode::TooLarge, 18},
    {ErrorCode::Constraint, 19},
    {ErrorCode::TypeMismatch, 20},
    {ErrorCode::Misuse, 21},
    {ErrorCode::NoLargeFileSupport, 22},
    {ErrorCode::Authorization, 23},
    {ErrorCode::Format, 24},
    {ErrorCode::OutOfRange, 25},
    {ErrorCode::NotDatabase, 26},
}};

Result<int> ReadValue(bool fail) {
  if (fail) {
    return std::unexpected(Error::Create(ErrorCode::Io, "read failed"));
  }
  return 7;
}

Result<std::string> FormatValue(bool fail) {
  auto value = ReadValue(fail);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  return std::to_string(*value);
}

TEST(Result, DefaultStatusIsSuccess) {
  const Status status;

  EXPECT_TRUE(status.has_value());
}

TEST(Result, StoresSuccessfulValue) {
  const Result<std::string> result = std::string{"value"};

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ("value", *result);
}

TEST(Result, PropagatesTypedFailureWithoutDefaultValue) {
  const Result<std::string> result = FormatValue(true);

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(ErrorCode::Io, result.error().code());
  EXPECT_EQ("read failed", result.error().message());
}

TEST(Result, PropagatesSuccessfulValue) {
  const Result<std::string> result = FormatValue(false);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ("7", *result);
}

TEST(Error, PrimaryCodesMatchSQLite) {
  for (const auto& [code, sqlite_code] : kPrimaryCodes) {
    EXPECT_EQ(sqlite_code, ToSqlitePrimaryCode(code));
    EXPECT_NE("unknown", ErrorCodeName(code));
    const Error error = Error::Create(code, "");
    EXPECT_EQ(sqlite_code, error.sqlite_code());
    EXPECT_EQ(sqlite_code, error.primary_sqlite_code());
    EXPECT_FALSE(error.is_extended());

    const auto mapped = Error::FromSqliteCode(sqlite_code, "");
    ASSERT_TRUE(mapped.has_value()) << sqlite_code;
    EXPECT_EQ(code, mapped->code());
  }
}

TEST(Error, HasStableCodeNames) {
  EXPECT_EQ("generic", ErrorCodeName(ErrorCode::Generic));
  EXPECT_EQ("permission_denied", ErrorCodeName(ErrorCode::PermissionDenied));
  EXPECT_EQ("out_of_memory", ErrorCodeName(ErrorCode::OutOfMemory));
  EXPECT_EQ("io", ErrorCodeName(ErrorCode::Io));
  EXPECT_EQ("schema_changed", ErrorCodeName(ErrorCode::SchemaChanged));
  EXPECT_EQ("no_large_file_support", ErrorCodeName(ErrorCode::NoLargeFileSupport));
  EXPECT_EQ("not_database", ErrorCodeName(ErrorCode::NotDatabase));
}

TEST(Error, StoresMessageAndFormatsDiagnostics) {
  const Error error = Error::Create(ErrorCode::Corruption, "malformed page");

  EXPECT_EQ(ErrorCode::Corruption, error.code());
  EXPECT_EQ("malformed page", error.message());
  EXPECT_EQ("corruption: malformed page", error.ToString());
}

TEST(Error, CapturesFactoryCallSite) {
  const std::uint_least32_t expected_line = __LINE__ + 1;
  const Error error = Error::Create(ErrorCode::Internal, "broken invariant");

  EXPECT_EQ(expected_line, error.location().line());
  EXPECT_NE(std::string_view{error.location().file_name()}.find("result_test.cpp"),
            std::string_view::npos);
}

TEST(Error, PreservesExtendedIoCode) {
  constexpr int kSqliteIoErrorRead = ExtendedSqliteCode(10, 1);

  const auto result = Error::FromSqliteCode(kSqliteIoErrorRead, "read failed");

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(ErrorCode::Io, result->code());
  EXPECT_EQ(10, result->primary_sqlite_code());
  EXPECT_EQ(kSqliteIoErrorRead, result->sqlite_code());
  EXPECT_TRUE(result->is_extended());
  EXPECT_EQ("io[266]: read failed", result->ToString());
}

TEST(Error, PreservesExtendedConstraintCode) {
  constexpr int kSqliteConstraintUnique = ExtendedSqliteCode(19, 8);

  const auto result = Error::FromSqliteCode(kSqliteConstraintUnique, "duplicate key");

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, result->code());
  EXPECT_EQ(kSqliteConstraintUnique, result->sqlite_code());
}

TEST(Error, RejectsNonErrorSQLiteCodes) {
  constexpr std::array<int, 7> kNonErrors{
      0, ExtendedSqliteCode(0, 1), 27, ExtendedSqliteCode(27, 1), 28, 100, 101,
  };

  for (const int sqlite_code : kNonErrors) {
    const auto result = Error::FromSqliteCode(sqlite_code, "not an error");

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(SqliteCodeMappingError::NotAnError, result.error());
  }
}

TEST(Error, RejectsUnknownSQLitePrimaryCode) {
  constexpr std::array<int, 3> kUnknownCodes{-1, -246, 255};

  for (const int sqlite_code : kUnknownCodes) {
    const auto result = Error::FromSqliteCode(sqlite_code, "unknown");

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(SqliteCodeMappingError::UnknownPrimaryCode, result.error());
  }
}

TEST(Error, NamedNoexceptFactoriesAndWithCleanupFailurePreserveCodeAndLocation) {
  const std::uint_least32_t expected_line = __LINE__ + 1;
  const Error misuse = Error::Misuse("bad argument");
  EXPECT_EQ(ErrorCode::Misuse, misuse.code());
  EXPECT_EQ("bad argument", misuse.message());
  EXPECT_EQ(expected_line, misuse.location().line());

  const std::uint_least32_t make_line = __LINE__ + 1;
  const Error made = Error::Make(ErrorCode::Generic, "generic failure");
  EXPECT_EQ(ErrorCode::Generic, made.code());
  EXPECT_EQ("generic failure", made.message());
  EXPECT_EQ(make_line, made.location().line());

  EXPECT_EQ(ErrorCode::Generic, Error::Generic("gen").code());
  EXPECT_EQ(ErrorCode::Corruption, Error::Corruption("bad page").code());
  EXPECT_EQ(ErrorCode::TooLarge, Error::TooLarge("too big").code());
  EXPECT_EQ(ErrorCode::Internal, Error::Internal("bug").code());
  EXPECT_EQ(ErrorCode::Busy, Error::Busy("locked").code());
  EXPECT_EQ(ErrorCode::Locked, Error::Locked("table locked").code());
  EXPECT_EQ(ErrorCode::ReadOnly, Error::ReadOnly("ro").code());
  EXPECT_EQ(ErrorCode::Interrupted, Error::Interrupted("stop").code());
  EXPECT_EQ(ErrorCode::Io, Error::Io("io").code());
  EXPECT_EQ(ErrorCode::NotFound, Error::NotFound("missing").code());
  EXPECT_EQ(ErrorCode::Full, Error::Full("disk full").code());
  EXPECT_EQ(ErrorCode::CannotOpen, Error::CannotOpen("open").code());
  EXPECT_EQ(ErrorCode::Protocol, Error::Protocol("proto").code());
  EXPECT_EQ(ErrorCode::SchemaChanged, Error::SchemaChanged("schema").code());
  EXPECT_EQ(ErrorCode::Constraint, Error::Constraint("unique").code());
  EXPECT_EQ(ErrorCode::Format, Error::Format("fmt").code());
  EXPECT_EQ(ErrorCode::OutOfRange, Error::OutOfRange("range").code());
  EXPECT_EQ(ErrorCode::NotDatabase, Error::NotDatabase("notdb").code());

  const auto primary = Error::FromSqliteCode(516, "primary abort");
  ASSERT_TRUE(primary.has_value());
  const Error cleanup = Error::Io("disk sync failed");
  const std::uint_least32_t cleanup_line = __LINE__ + 1;
  const Error combined = primary->WithCleanupFailure(cleanup, "rollback");
  EXPECT_EQ(ErrorCode::Aborted, combined.code());
  EXPECT_EQ(516, combined.sqlite_code());
  EXPECT_EQ("primary abort; rollback failed with io: disk sync failed", combined.message());
  EXPECT_EQ(cleanup_line, combined.location().line());
}

}  // namespace
}  // namespace modern_sqlite
