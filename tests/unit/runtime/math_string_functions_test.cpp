#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

template <typename T>
T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void ExecAll(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prepared = Must(session.Prepare(Utf8View{sql.substr(offset)}));
    offset += prepared.next_offset.value();
    if (!prepared.statement.has_value()) {
      break;
    }
    while (Must(prepared.statement->Step()) == WriteStep::Row) {
    }
  }
}

SqlValue QueryScalar(WriteSession& session, std::string_view expr) {
  const std::string sql = "SELECT " + std::string{expr};
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    throw std::runtime_error("expected statement");
  }
  auto& stmt = *prepared.statement;
  if (Must(stmt.Step()) != WriteStep::Row || stmt.row().empty()) {
    throw std::runtime_error("expected single scalar row");
  }
  return stmt.row()[0].Clone();
}

std::string TextBytes(const SqlValue& value) {
  const auto tv = value.text_value();
  if (!tv.has_value()) {
    return "<NOT_TEXT>";
  }
  return std::string{tv->bytes()};
}

std::string BlobHex(const SqlValue& value) {
  const auto bv = value.blob_value();
  if (!bv.has_value()) {
    return "<NOT_BLOB>";
  }
  static constexpr std::array<char, 16U> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                 '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
  std::string out;
  out.reserve(bv->size() * 2U);
  for (const std::byte b : *bv) {
    const auto u = std::to_integer<unsigned int>(b);
    out.push_back(kHex[(u >> 4U) & 0x0fU]);
    out.push_back(kHex[u & 0x0fU]);
  }
  return out;
}

TEST(MathStringFunctionsTest, MathFunctionsParityAndBoundaries) {
  auto session = Must(WriteSession::Open(":memory:"));

  // Integer-preserving rounding: ceil, ceiling, floor, trunc.
  {
    const auto v1 = QueryScalar(session, "ceil(42)");
    EXPECT_EQ(v1.type(), SqlValueType::Integer);
    EXPECT_EQ(v1.integer_value(), 42);

    const auto v2 = QueryScalar(session, "ceiling('42')");
    EXPECT_EQ(v2.type(), SqlValueType::Integer);
    EXPECT_EQ(v2.integer_value(), 42);

    const auto v3 = QueryScalar(session, "ceil('42.1')");
    EXPECT_EQ(v3.type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(v3.real_value().value_or(0.0), 43.0);

    const auto v4 = QueryScalar(session, "ceil(3.0)");
    EXPECT_EQ(v4.type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(v4.real_value().value_or(0.0), 3.0);

    const auto v4b = QueryScalar(session, "ceil('3.0')");
    EXPECT_EQ(v4b.type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(v4b.real_value().value_or(0.0), 3.0);

    const auto v4c = QueryScalar(session, "ceil(-0.5)");
    EXPECT_EQ(v4c.type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(v4c.real_value().value_or(1.0), 0.0);

    const auto v5 = QueryScalar(session, "floor(-0.5)");
    EXPECT_EQ(v5.type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(v5.real_value().value_or(0.0), -1.0);

    const auto v6 = QueryScalar(session, "trunc(-1.9)");
    EXPECT_EQ(v6.type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(v6.real_value().value_or(0.0), -1.0);

    const auto v7 = QueryScalar(session, "trunc('42')");
    EXPECT_EQ(v7.type(), SqlValueType::Integer);
    EXPECT_EQ(v7.integer_value(), 42);

    const auto vmax = QueryScalar(session, "ceil(9223372036854775807)");
    EXPECT_EQ(vmax.type(), SqlValueType::Integer);
    EXPECT_EQ(vmax.integer_value(), (std::numeric_limits<std::int64_t>::max)());

    const auto vmin = QueryScalar(session, "floor(-9223372036854775808)");
    EXPECT_EQ(vmin.type(), SqlValueType::Integer);
    EXPECT_EQ(vmin.integer_value(), (std::numeric_limits<std::int64_t>::min)());

    EXPECT_EQ(QueryScalar(session, "ceil(NULL)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "ceil('abc')").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "ceil(X'34')").type(), SqlValueType::Null);
  }

  // Logarithms: ln, log (base-10), log10, log2, log(B, X).
  {
    EXPECT_NEAR(QueryScalar(session, "ln(exp(2.5))").real_value().value_or(0.0), 2.5, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log(1000)").real_value().value_or(0.0), 3.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log10(1000)").real_value().value_or(0.0), 3.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log2(256)").real_value().value_or(0.0), 8.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log(2, 8)").real_value().value_or(0.0), 3.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log('2', '8')").real_value().value_or(0.0), 3.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log(2, '8abc')").real_value().value_or(0.0), 3.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "log(2, X'38')").real_value().value_or(0.0), 3.0, 1e-12);

    EXPECT_EQ(QueryScalar(session, "ln(0)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log(-1)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log2(0)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log(0.5, 4)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log(1, 8)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log(2, 0)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log(2, 'abc')").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log(2, NULL)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "log('abc', 8)").type(), SqlValueType::Null);
  }

  // Powers, roots, modulo, constants, trig & hyperbolic functions.
  {
    EXPECT_DOUBLE_EQ(QueryScalar(session, "pi()").real_value().value_or(0.0), std::numbers::pi);
    EXPECT_NEAR(QueryScalar(session, "degrees(pi())").real_value().value_or(0.0), 180.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "radians(180)").real_value().value_or(0.0), std::numbers::pi,
                1e-12);
    EXPECT_DOUBLE_EQ(QueryScalar(session, "pow(2, 10)").real_value().value_or(0.0), 1024.0);
    EXPECT_DOUBLE_EQ(QueryScalar(session, "power(2, 10)").real_value().value_or(0.0), 1024.0);
    EXPECT_DOUBLE_EQ(QueryScalar(session, "pow(0, 0)").real_value().value_or(0.0), 1.0);
    EXPECT_DOUBLE_EQ(QueryScalar(session, "sqrt(81)").real_value().value_or(0.0), 9.0);
    EXPECT_DOUBLE_EQ(QueryScalar(session, "mod(5.5, 2)").real_value().value_or(0.0), 1.5);
    EXPECT_DOUBLE_EQ(QueryScalar(session, "mod(-5, 3)").real_value().value_or(0.0), -2.0);
    EXPECT_NEAR(QueryScalar(session, "sin(pi() / 2)").real_value().value_or(0.0), 1.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "cos(0)").real_value().value_or(0.0), 1.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "tan(pi() / 4)").real_value().value_or(0.0), 1.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "asin(1)").real_value().value_or(0.0), std::numbers::pi / 2.0,
                1e-12);
    EXPECT_NEAR(QueryScalar(session, "acos(0)").real_value().value_or(0.0), std::numbers::pi / 2.0,
                1e-12);
    EXPECT_NEAR(QueryScalar(session, "atan(1)").real_value().value_or(0.0), std::numbers::pi / 4.0,
                1e-12);
    EXPECT_NEAR(QueryScalar(session, "atan2(1, 0)").real_value().value_or(0.0),
                std::numbers::pi / 2.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "sinh(0)").real_value().value_or(1.0), 0.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "cosh(0)").real_value().value_or(0.0), 1.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "tanh(0)").real_value().value_or(1.0), 0.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "asinh(0)").real_value().value_or(1.0), 0.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "acosh(1)").real_value().value_or(1.0), 0.0, 1e-12);
    EXPECT_NEAR(QueryScalar(session, "atanh(0)").real_value().value_or(1.0), 0.0, 1e-12);

    // Domain errors -> NULL; overflow -> +inf.
    EXPECT_EQ(QueryScalar(session, "sqrt(-1)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "acos(2)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "asin(-2)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "acosh(0.5)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "pow(-1, 0.5)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "mod(5, 0)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "sqrt(X'34')").type(), SqlValueType::Null);
    EXPECT_TRUE(std::isinf(QueryScalar(session, "exp(1000)").real_value().value_or(0.0)));
    EXPECT_TRUE(std::isinf(QueryScalar(session, "atanh(1)").real_value().value_or(0.0)));
  }

  // Math functions are deterministic and usable in expression indexes and generated columns.
  ExecAll(session,
          "CREATE TABLE pts(id INTEGER PRIMARY KEY, x REAL, r REAL GENERATED ALWAYS AS (sqrt(x)));"
          "CREATE INDEX idx_pts_floor ON pts(floor(x));"
          "INSERT INTO pts(id, x) VALUES (1, 9.7), (2, 16.2);");
  EXPECT_DOUBLE_EQ(
      QueryScalar(session, "r FROM pts WHERE floor(x) = 16").real_value().value_or(0.0),
      std::sqrt(16.2));
}

TEST(MathStringFunctionsTest, ConcatConcatWsAndUnhexParity) {
  auto session = Must(WriteSession::Open(":memory:"));

  // Arity rejections.
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT concat()"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT concat_ws(',')"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT unhex()"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"SELECT unhex('41', ' ', 'x')"}).has_value());

  // concat(...)
  {
    const auto empty = QueryScalar(session, "concat(NULL)");
    ASSERT_EQ(empty.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(empty), "");

    const auto mixed = QueryScalar(session, "concat(1, NULL, 'a', 2.5, X'42')");
    ASSERT_EQ(mixed.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(mixed), "1a2.5B");

    const auto nul_preserved = QueryScalar(session, "concat(X'410042', 'C')");
    ASSERT_EQ(nul_preserved.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(nul_preserved), std::string_view("A\0BC", 4U));
  }

  // concat_ws(sep, ...)
  {
    EXPECT_EQ(QueryScalar(session, "concat_ws(NULL, 'a', 'b')").type(), SqlValueType::Null);

    const auto all_null = QueryScalar(session, "concat_ws(',', NULL, NULL)");
    ASSERT_EQ(all_null.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(all_null), "");

    const auto joined = QueryScalar(session, "concat_ws('-', 'a', NULL, 'b', 3, NULL)");
    ASSERT_EQ(joined.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(joined), "a-b-3");

    const auto empty_pieces = QueryScalar(session, "concat_ws(',', '', '')");
    ASSERT_EQ(empty_pieces.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(empty_pieces), ",");

    const auto nul_sep = QueryScalar(session, "concat_ws(X'00', 'A', 'B')");
    ASSERT_EQ(nul_sep.type(), SqlValueType::Text);
    EXPECT_EQ(TextBytes(nul_sep), std::string_view("A\0B", 3U));
  }

  // unhex(x) and unhex(x, y)
  {
    const auto empty = QueryScalar(session, "unhex('')");
    ASSERT_EQ(empty.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(empty), "");

    const auto basic = QueryScalar(session, "unhex('aAbBcCdDeEfF0123456789')");
    ASSERT_EQ(basic.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(basic), "AABBCCDDEEFF0123456789");

    const auto num_cast = QueryScalar(session, "unhex(4142)");
    ASSERT_EQ(num_cast.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(num_cast), "4142");

    const auto spaced = QueryScalar(session, "unhex('  41-42 : 43 ', ' -:')");
    ASSERT_EQ(spaced.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(spaced), "414243");

    const auto only_pass = QueryScalar(session, "unhex('   ', ' ')");
    ASSERT_EQ(only_pass.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(only_pass), "");

    // Multi-byte UTF-8 pass character (em-dash U+2014).
    const auto utf8_pass = QueryScalar(session,
                                       "unhex('41\xe2\x80\x94"
                                       "42', '\xe2\x80\x94')");
    ASSERT_EQ(utf8_pass.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(utf8_pass), "4142");

    // SQLite READ_UTF8 invalid/non-canonical UTF-8 parity (P0-2).
    EXPECT_EQ(QueryScalar(session, "unhex(X'3431803432', X'81')").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex(X'3431803432', X'efbfbd')").type(), SqlValueType::Null);
    EXPECT_EQ(BlobHex(QueryScalar(session, "unhex(X'3431803432', X'80')")), "4142");
    EXPECT_EQ(BlobHex(QueryScalar(session, "unhex(X'3431e082803432', X'c280')")), "4142");
    EXPECT_EQ(QueryScalar(session, "unhex(X'3431c280803432', X'c280efbfbd')").type(),
              SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex(X'3431f49080803432', X'efbfbd')").type(),
              SqlValueType::Null);
    EXPECT_EQ(BlobHex(QueryScalar(session, "unhex(X'3431e2803432', X'c280')")), "4142");

    // Embedded NUL stops hex parsing (matching SQLite func.c).
    const auto nul_stop = QueryScalar(session, "unhex(X'3431003432')");
    ASSERT_EQ(nul_stop.type(), SqlValueType::Blob);
    EXPECT_EQ(BlobHex(nul_stop), "41");
    EXPECT_EQ(BlobHex(QueryScalar(session, "unhex(X'3431003432', char(0))")), "41");

    // Invalid inputs -> NULL.
    EXPECT_EQ(QueryScalar(session, "unhex(NULL)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex('41', NULL)").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex('414')").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex('41 42')").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex('4 142', ' ')").type(), SqlValueType::Null);
    EXPECT_EQ(QueryScalar(session, "unhex('ZZ')").type(), SqlValueType::Null);
  }

  // Length limit enforcement on concat, concat_ws, and direct unhex context limit.
  (void)session.Limit(WriteSession::LimitId::Length, 8);
  {
    auto p1 = Must(session.Prepare(Utf8View{"SELECT concat('12345', '67890')"}));
    ASSERT_TRUE(p1.statement.has_value());
    EXPECT_FALSE(p1.statement->Step().has_value());

    auto p2 = Must(session.Prepare(Utf8View{"SELECT concat_ws('---', 'aaaa', 'bbbb')"}));
    ASSERT_TRUE(p2.statement.has_value());
    EXPECT_FALSE(p2.statement->Step().has_value());

    const auto* const fn = Must(CoreFunctionRegistry().Resolve("unhex", 1U));
    const std::array<SqlValue, 1U> args = {SqlValue::Text("0102030405")};
    const ScalarFunctionContext tight_ctx{BinaryCollation(), ByteCount{4U}};
    const auto too_big = fn->Invoke(tight_ctx, args);
    ASSERT_FALSE(too_big.has_value());
    EXPECT_EQ(too_big.error().code(), ErrorCode::TooLarge);
  }
}

TEST(MathStringFunctionsTest, MetadataCompileOptionsAndRandomFunctions) {
  auto session = Must(WriteSession::Open(":memory:"));

  // sqlite_version(), sqlite_source_id(), sqlite_compileoption_used/get.
  EXPECT_EQ(TextBytes(QueryScalar(session, "sqlite_version()")), "3.54.0");
  EXPECT_FALSE(TextBytes(QueryScalar(session, "sqlite_source_id()")).empty());
  EXPECT_EQ(
      QueryScalar(session, "sqlite_compileoption_used('ENABLE_MATH_FUNCTIONS')").integer_value(),
      1);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used('SQLITE_ENABLE_MATH_FUNCTIONS')")
                .integer_value(),
            1);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used('THREADSAFE')").integer_value(), 1);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used('THREADSAFE=0')").integer_value(), 0);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used('')").integer_value(), 0);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used('SQLITE_')").integer_value(), 0);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used(X'454e41424c455f46545335005858')")
                .integer_value(),
            1);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used('NO_SUCH_OPT')").integer_value(), 0);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_used(NULL)").type(), SqlValueType::Null);

  const auto opt0 = QueryScalar(session, "sqlite_compileoption_get(0)");
  ASSERT_EQ(opt0.type(), SqlValueType::Text);
  EXPECT_EQ(TextBytes(QueryScalar(session, "sqlite_compileoption_get(NULL)")), TextBytes(opt0));
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_get(-1)").type(), SqlValueType::Null);
  EXPECT_EQ(QueryScalar(session, "sqlite_compileoption_get(999)").type(), SqlValueType::Null);
  EXPECT_TRUE(CompileOptionUsed("ENABLE_MATH_FUNCTIONS"));

  // Index-by-index consistency across CompiledOptions(), PRAGMA compile_options, and SQL function.
  const auto all_opts = CompiledOptions();
  for (std::size_t i = 0U; i < all_opts.size(); ++i) {
    EXPECT_EQ(
        TextBytes(QueryScalar(session, "sqlite_compileoption_get(" + std::to_string(i) + ")")),
        std::string_view{all_opts[i]});
  }
  EXPECT_EQ(
      QueryScalar(session, "sqlite_compileoption_get(" + std::to_string(all_opts.size()) + ")")
          .type(),
      SqlValueType::Null);

  // PRAGMA compile_options includes ENABLE_MATH_FUNCTIONS.
  {
    auto prep = Must(session.Prepare(
        Utf8View{"SELECT COUNT(*) FROM pragma_compile_options WHERE compile_options = "
                 "'ENABLE_MATH_FUNCTIONS'"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_EQ(Must(prep.statement->Step()), WriteStep::Row);
    EXPECT_EQ(prep.statement->row()[0].integer_value(), 1);
  }

  // P0-1: sqlite_version/source_id/compileoption_* are non-deterministic (SQLITE_FUNC_SLOCHNG)
  // and must be rejected in expression indexes, partial index WHERE clauses, and generated columns.
  ExecAll(session, "CREATE TABLE rt(a INT);");
  EXPECT_FALSE(session.Prepare(Utf8View{"CREATE INDEX bad_v ON rt(sqlite_version())"}).has_value());
  EXPECT_FALSE(
      session.Prepare(Utf8View{"CREATE INDEX bad_s ON rt(sqlite_source_id())"}).has_value());
  EXPECT_FALSE(
      session
          .Prepare(Utf8View{
              "CREATE INDEX bad_u ON rt(a) WHERE sqlite_compileoption_used('ENABLE_FTS5') = 1"})
          .has_value());
  EXPECT_FALSE(session
                   .Prepare(Utf8View{"CREATE TABLE bad_g(a INT, g TEXT GENERATED ALWAYS AS "
                                     "(sqlite_compileoption_get(0)))"})
                   .has_value());
  for (const std::string_view fn_name : {"sqlite_version", "sqlite_source_id",
                                         "sqlite_compileoption_used", "sqlite_compileoption_get"}) {
    EXPECT_EQ(QueryScalar(session, "flags FROM pragma_function_list WHERE name = '" +
                                       std::string{fn_name} + "'")
                  .integer_value(),
              0)
        << fn_name;
  }

  // random() and randomblob(n).
  for (int i = 0; i < 16; ++i) {
    const auto r = QueryScalar(session, "random()");
    ASSERT_EQ(r.type(), SqlValueType::Integer);
    EXPECT_NE(r.integer_value(), (std::numeric_limits<std::int64_t>::min)());
  }
  EXPECT_EQ(QueryScalar(session, "length(randomblob(NULL))").integer_value(), 1);
  EXPECT_EQ(QueryScalar(session, "length(randomblob(0))").integer_value(), 1);
  EXPECT_EQ(QueryScalar(session, "length(randomblob(-5))").integer_value(), 1);
  EXPECT_EQ(QueryScalar(session, "length(randomblob(32))").integer_value(), 32);

  // Non-deterministic random()/randomblob() are rejected in expression indexes.
  EXPECT_FALSE(session.Prepare(Utf8View{"CREATE INDEX bad_r ON rt(random())"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"CREATE INDEX bad_rb ON rt(randomblob(4))"}).has_value());

  // randomblob enforces SQLITE_LIMIT_LENGTH before allocating.
  (void)session.Limit(WriteSession::LimitId::Length, 16);
  auto too_big = Must(session.Prepare(Utf8View{"SELECT randomblob(100)"}));
  ASSERT_TRUE(too_big.statement.has_value());
  EXPECT_FALSE(too_big.statement->Step().has_value());
}

TEST(MathStringFunctionsTest, RoundFastPathAndHalfwayBoundaries) {
  auto session = Must(WriteSession::Open(":memory:"));
  ExecAll(session, "CREATE TABLE nums(id INTEGER PRIMARY KEY, x REAL, d INT)");
  ExecAll(session, "BEGIN");
  for (int i = 1; i <= 160; ++i) {
    const double val = (static_cast<double>(i) - 80.5) * 0.125;
    ExecAll(session, "INSERT INTO nums VALUES(" + std::to_string(i) + ", " + std::to_string(val) +
                         ", " + std::to_string(i % 4) + ")");
  }
  ExecAll(session, "COMMIT");

  // Direct scalar boundary checks (fast path, halfway ties, negative zero, extreme digits/scale).
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(0.5)").real_value().value_or(-99.0), 1.0);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(-0.5)").real_value().value_or(99.0), -1.0);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(2.5)").real_value().value_or(-99.0), 3.0);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(-2.5)").real_value().value_or(99.0), -3.0);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(1.2345, 2)").real_value().value_or(-99.0), 1.23);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(-1.2345, 2)").real_value().value_or(99.0), -1.23);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(1.236, 2)").real_value().value_or(-99.0), 1.24);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(0.125, 2)").real_value().value_or(-99.0), 0.13);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(-0.125, 2)").real_value().value_or(99.0), -0.13);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(1.234567891, 9)").real_value().value_or(-99.0),
                   1.234567891);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(1.2345678915, 10)").real_value().value_or(-99.0),
                   1.2345678915);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(42, 2)").real_value().value_or(-99.0), 42.0);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(12.7, -3)").real_value().value_or(-99.0), 13.0);
  EXPECT_DOUBLE_EQ(QueryScalar(session, "round(1e16, 2)").real_value().value_or(-99.0), 1e16);
  EXPECT_EQ(QueryScalar(session, "round(NULL, 2)").type(), SqlValueType::Null);
  EXPECT_EQ(QueryScalar(session, "round(1.5, NULL)").type(), SqlValueType::Null);

  // Trigger FastOps loop (> 64 rows) exercising BuiltinScalarKind::Round both 1-arg and 2-arg.
  const auto fast_sum = QueryScalar(session, "SUM(round(x, 2) + round(x, d) + round(x)) FROM nums");
  ASSERT_EQ(fast_sum.type(), SqlValueType::Real);
  const auto expected_sum = QueryScalar(
      session, "SUM(round(CAST(x AS TEXT), 2) + round(CAST(x AS TEXT), d) + round(x)) FROM nums");
  ASSERT_EQ(expected_sum.type(), SqlValueType::Real);
  EXPECT_NEAR(*fast_sum.real_value(), *expected_sum.real_value(), 1e-9);
}

}  // namespace
}  // namespace modern_sqlite
