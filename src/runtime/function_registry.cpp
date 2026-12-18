#include "modern_sqlite/runtime/function_registry.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "core_scalar_functions.hpp"
#include "datetime_internal.hpp"
#include "fts5_vtab.hpp"
#include "function_registry_internal.hpp"
#include "json1_internal.hpp"
#include "like_match.hpp"
#include "math_string_functions.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/text/text.hpp"
#include "printf_internal.hpp"

#ifndef MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE
#define MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE 0
#endif

#if MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE != 0 && MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE != 1
#error "MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE must be 0 or 1"
#endif

namespace modern_sqlite {
namespace {

using runtime_detail::LengthResult;
using runtime_detail::TypeofResult;
using runtime_detail::WrongArityError;

[[nodiscard]] Error PrefixedFunctionError(ErrorCode code, std::string_view prefix,
                                          std::string_view name) {
  std::string message;
  message.reserve(prefix.size() + name.size());
  message.append(prefix);
  message.append(name);
  return Error::Create(code, std::move(message));
}

[[nodiscard]] bool FunctionNamesEqual(std::string_view left, std::string_view right) noexcept {
  const std::size_t n = left.size();
  if (n != right.size()) {
    return false;
  }
  const char* const lp = left.data();
  const char* const rp = right.data();
  for (std::size_t i = 0U; i < n; ++i) {
    if (SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(lp[i]))) !=
        SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(rp[i])))) {
      return false;
    }
  }
  return true;
}

#if MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE
[[nodiscard]] Result<SqlValue> InstrumentationProbe(const ScalarFunctionContext&,
                                                    std::span<const SqlValue> arguments) {
  const std::optional<std::int64_t> tag = arguments[0].integer_value();
  if (!tag.has_value() || *tag <= 0 ||
      std::cmp_greater_equal(*tag, instrumentation::kProbeTagCount)) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "modern_sqlite_probe tag is invalid"));
  }
  MODERN_SQLITE_RECORD_PROBE_CALL(static_cast<std::size_t>(*tag));
  return arguments[1].Clone();
}
#endif

constexpr std::array kCoreFunctions{
    ScalarFunction{"typeof", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::TypeofFunction},
    ScalarFunction{"length", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::LengthFunction},
    ScalarFunction{"abs", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::AbsFunction},
    ScalarFunction{"lower", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::LowerFunction},
    ScalarFunction{"upper", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::UpperFunction},
    ScalarFunction{"sign", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::SignFunction},
    ScalarFunction{"nullif", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::Required, core_scalar::NullifFunction},
    ScalarFunction{"min", FunctionArity::AtLeast(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::Required, core_scalar::MinFunction},
    ScalarFunction{"max", FunctionArity::AtLeast(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::Required, core_scalar::MaxFunction},
    ScalarFunction{"substr", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::SubstrFunction},
    ScalarFunction{"substr", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::SubstrFunction},
    ScalarFunction{"substring", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::SubstrFunction},
    ScalarFunction{"substring", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::SubstrFunction},
    ScalarFunction{"trim", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::TrimFunction},
    ScalarFunction{"trim", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::TrimFunction},
    ScalarFunction{"ltrim", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::LtrimFunction},
    ScalarFunction{"ltrim", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::LtrimFunction},
    ScalarFunction{"rtrim", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::RtrimFunction},
    ScalarFunction{"rtrim", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::RtrimFunction},
    ScalarFunction{"replace", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::ReplaceFunction},
    ScalarFunction{"instr", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::InstrFunction},
    ScalarFunction{"round", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::RoundFunction},
    ScalarFunction{"round", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::RoundFunction},
    ScalarFunction{"hex", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::HexFunction},
    ScalarFunction{"quote", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::QuoteFunction},
    ScalarFunction{"zeroblob", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::ZeroblobFunction},
    ScalarFunction{"unicode", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::UnicodeFunction},
    ScalarFunction{"char", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::CharFunction},
    ScalarFunction{"octet_length", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::OctetLengthFunction},
    ScalarFunction{"like", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::LikeFunction},
    ScalarFunction{"like", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::LikeFunction},
    ScalarFunction{"glob", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, core_scalar::GlobFunction},
    ScalarFunction{"json", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonFunction},
    ScalarFunction{"json_valid", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonValidFunction},
    ScalarFunction{"json_valid", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonValidFunction},
    ScalarFunction{"json_error_position", FunctionArity::Exact(1),
                   FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                   json1::JsonErrorPositionFunction},
    ScalarFunction{"json_pretty", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonPrettyFunction},
    ScalarFunction{"json_pretty", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonPrettyFunction},
    ScalarFunction{"json_array", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrayFunction},
    ScalarFunction{"json_object", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonObjectFunction},
    ScalarFunction{"json_array_length", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrayLengthFunction},
    ScalarFunction{"json_array_length", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrayLengthFunction},
    ScalarFunction{"json_type", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonTypeFunction},
    ScalarFunction{"json_type", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonTypeFunction},
    ScalarFunction{"json_quote", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonQuoteFunction},
    ScalarFunction{"json_extract", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonExtractFunction},
    ScalarFunction{"->", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrowFunction},
    ScalarFunction{"->>", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonDoubleArrowFunction},
    ScalarFunction{"json_insert", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonInsertFunction},
    ScalarFunction{"json_replace", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonReplaceFunction},
    ScalarFunction{"json_set", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonSetFunction},
    ScalarFunction{"json_array_insert", FunctionArity::AtLeast(0),
                   FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                   json1::JsonArrayInsertFunction},
    ScalarFunction{"json_remove", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonRemoveFunction},
    ScalarFunction{"json_patch", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonPatchFunction},
    ScalarFunction{"jsonb", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbFunction},
    ScalarFunction{"jsonb_array", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbArrayFunction},
    ScalarFunction{"jsonb_object", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbObjectFunction},
    ScalarFunction{"jsonb_extract", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbExtractFunction},
    ScalarFunction{"jsonb_insert", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbInsertFunction},
    ScalarFunction{"jsonb_replace", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbReplaceFunction},
    ScalarFunction{"jsonb_set", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbSetFunction},
    ScalarFunction{"jsonb_array_insert", FunctionArity::AtLeast(0),
                   FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                   json1::JsonbArrayInsertFunction},
    ScalarFunction{"jsonb_remove", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbRemoveFunction},
    ScalarFunction{"jsonb_patch", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbPatchFunction},
    ScalarFunction{"printf", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, printf_fn::PrintfFunction},
    ScalarFunction{"format", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, printf_fn::PrintfFunction},
    ScalarFunction{"match", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5MatchFallbackFunction},
    ScalarFunction{"bm25", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5Bm25Function},
    ScalarFunction{"highlight", FunctionArity::Exact(4), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5HighlightFunction},
    ScalarFunction{"snippet", FunctionArity::Exact(6), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5SnippetFunction},
    ScalarFunction{"fts5_source_id", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5SourceIdFunction},
    ScalarFunction{"date", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::DateFunction},
    ScalarFunction{"time", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::TimeFunction},
    ScalarFunction{"datetime", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::DateTimeFunction},
    ScalarFunction{"julianday", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::JulianDayFunction},
    ScalarFunction{"unixepoch", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::UnixEpochFunction},
    ScalarFunction{"strftime", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::StrftimeFunction},
    ScalarFunction{"timediff", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::TimeDiffFunction},
    ScalarFunction{"ceil", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CeilFunction},
    ScalarFunction{"ceiling", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CeilFunction},
    ScalarFunction{"floor", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::FloorFunction},
    ScalarFunction{"trunc", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::TruncFunction},
    ScalarFunction{"ln", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::LnFunction},
    ScalarFunction{"log", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Log10Function},
    ScalarFunction{"log10", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Log10Function},
    ScalarFunction{"log2", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Log2Function},
    ScalarFunction{"log", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::LogBaseFunction},
    ScalarFunction{"exp", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ExpFunction},
    ScalarFunction{"pow", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::PowFunction},
    ScalarFunction{"power", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::PowFunction},
    ScalarFunction{"mod", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ModFunction},
    ScalarFunction{"acos", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AcosFunction},
    ScalarFunction{"asin", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AsinFunction},
    ScalarFunction{"atan", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AtanFunction},
    ScalarFunction{"atan2", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Atan2Function},
    ScalarFunction{"cos", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CosFunction},
    ScalarFunction{"sin", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::SinFunction},
    ScalarFunction{"tan", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::TanFunction},
    ScalarFunction{"cosh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CoshFunction},
    ScalarFunction{"sinh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::SinhFunction},
    ScalarFunction{"tanh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::TanhFunction},
    ScalarFunction{"acosh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AcoshFunction},
    ScalarFunction{"asinh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AsinhFunction},
    ScalarFunction{"atanh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AtanhFunction},
    ScalarFunction{"sqrt", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::SqrtFunction},
    ScalarFunction{"radians", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::RadiansFunction},
    ScalarFunction{"degrees", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::DegreesFunction},
    ScalarFunction{"pi", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::PiFunction},
    ScalarFunction{"concat", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ConcatFunction},
    ScalarFunction{"concat_ws", FunctionArity::AtLeast(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ConcatWsFunction},
    ScalarFunction{"unhex", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::UnhexFunction},
    ScalarFunction{"unhex", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::UnhexFunction},
    ScalarFunction{"sqlite_version", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                   FunctionCollationUse::None, math_string::SqliteVersionFunction},
    ScalarFunction{"sqlite_source_id", FunctionArity::Exact(0),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   math_string::SqliteSourceIdFunction},
    ScalarFunction{"sqlite_compileoption_used", FunctionArity::Exact(1),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   math_string::SqliteCompileOptionUsedFunction},
    ScalarFunction{"sqlite_compileoption_get", FunctionArity::Exact(1),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   math_string::SqliteCompileOptionGetFunction},
    ScalarFunction{"random", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                   FunctionCollationUse::None, math_string::RandomFunction},
    ScalarFunction{"randomblob", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                   FunctionCollationUse::None, math_string::RandomBlobFunction},
#if MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE
    ScalarFunction{"modern_sqlite_probe", FunctionArity::Exact(2),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   InstrumentationProbe},
#endif
};

constexpr std::size_t kCoreScalarBuckets = 256U;
constexpr std::size_t kMaxCoreScalars = 256U;
constexpr std::size_t kCoreAggBuckets = 64U;
constexpr std::size_t kMaxCoreAggs = 64U;
constexpr std::uint16_t kNoFuncEntry = 0xFFFFU;

[[nodiscard]] constexpr std::uint32_t HashFunctionName(std::string_view name) noexcept {
  std::uint32_t h = 2166136261U ^ static_cast<std::uint32_t>(name.size());
  for (const char ch : name) {
    h ^= static_cast<std::uint32_t>(SqliteToLower(static_cast<std::uint8_t>(ch)));
    h *= 16777619U;
  }
  return h;
}

template <std::size_t Buckets, std::size_t MaxEntries>
struct StaticFunctionIndex {
  std::array<std::uint16_t, Buckets> heads{};
  std::array<std::uint16_t, MaxEntries> next{};
  bool valid = false;

  template <typename Entry, typename NameFn>
  constexpr StaticFunctionIndex(std::span<const Entry> entries, NameFn&& get_name) noexcept {
    heads.fill(kNoFuncEntry);
    next.fill(kNoFuncEntry);
    if (entries.size() > MaxEntries) {
      return;
    }
    for (std::size_t i = entries.size(); i > 0U; --i) {
      const std::size_t idx = i - 1U;
      const std::size_t b = HashFunctionName(get_name(entries[idx])) & (Buckets - 1U);
      next[idx] = heads[b];
      heads[b] = static_cast<std::uint16_t>(idx);
    }
    valid = true;
  }
};

constexpr std::array<std::string_view, 14> kCoreAggregateNames{
    "count",
    "count",
    "sum",
    "total",
    "avg",
    "min",
    "max",
    "group_concat",
    "group_concat",
    "string_agg",
    "json_group_array",
    "json_group_object",
    "jsonb_group_array",
    "jsonb_group_object",
};

constexpr StaticFunctionIndex<kCoreScalarBuckets, kMaxCoreScalars> kCoreScalarIndex{
    std::span<const ScalarFunction>{kCoreFunctions},
    [](const ScalarFunction& fn) constexpr noexcept { return fn.name(); },
};
constexpr StaticFunctionIndex<kCoreAggBuckets, kMaxCoreAggs> kCoreAggIndex{
    std::span<const std::string_view>{kCoreAggregateNames},
    [](std::string_view name) constexpr noexcept { return name; },
};
static_assert(kCoreScalarIndex.valid);
static_assert(kCoreAggIndex.valid);

}  // namespace

Result<std::optional<SqlValue>> ScalarFunction::InvokeColumnMetadata(SqlValueType type,
                                                                     ByteCount size) const {
  switch (type) {
    case SqlValueType::Null:
    case SqlValueType::Integer:
    case SqlValueType::Real:
    case SqlValueType::Text:
    case SqlValueType::Blob:
      break;
    default:
      return std::unexpected(Error::Create(ErrorCode::Misuse, "invalid column storage class"));
  }
  const ColumnArgumentUse use = column_argument_use();
  if (use == ColumnArgumentUse::StorageType ||
      (use == ColumnArgumentUse::BlobLength && type == SqlValueType::Blob)) {
    auto result =
        use == ColumnArgumentUse::StorageType ? TypeofResult(type) : LengthResult(size.value());
    if (!result.has_value()) {
      return std::unexpected(std::move(result.error()));
    }
    return std::optional<SqlValue>{std::move(*result)};
  }
  return std::optional<SqlValue>{};
}

Result<SqlValue> ScalarFunction::Invoke(const ScalarFunctionContext& context,
                                        std::span<const SqlValue> arguments) const {
  try {
    if (!arity_.Accepts(arguments.size())) {
      return std::unexpected(WrongArityError(name_));
    }
    if (custom_callback_ != nullptr) {
      return custom_callback_(context, arguments, user_data_);
    }
    if (callback_ == nullptr) {
      return std::unexpected(PrefixedFunctionError(
          ErrorCode::Internal, "function has no scalar implementation: ", name_));
    }
    return callback_(context, arguments);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

FunctionLookupIndex FunctionLookupIndex::BuildScalars(std::span<const ScalarFunction> functions) {
  FunctionLookupIndex out;
  if (functions.empty() || functions.size() >= kEmpty) {
    return out;
  }
  std::size_t buckets = 256U;
  while (buckets < functions.size() * 2U && buckets < 32768U) {
    buckets <<= 1U;
  }
  out.heads_.assign(buckets, kEmpty);
  out.next_.assign(functions.size(), kEmpty);
  const std::size_t mask = buckets - 1U;
  for (std::size_t i = functions.size(); i > 0U; --i) {
    const std::size_t idx = i - 1U;
    const std::size_t bucket = HashFunctionName(functions[idx].name()) & mask;
    out.next_[idx] = out.heads_[bucket];
    out.heads_[bucket] = static_cast<std::uint16_t>(idx);
  }
  return out;
}

FunctionLookupIndex FunctionLookupIndex::BuildAggregates(
    std::span<const AggregateFunction* const> aggregates) {
  FunctionLookupIndex out;
  if (aggregates.empty() || aggregates.size() >= kEmpty) {
    return out;
  }
  std::size_t buckets = 64U;
  while (buckets < aggregates.size() * 2U && buckets < 8192U) {
    buckets <<= 1U;
  }
  out.heads_.assign(buckets, kEmpty);
  out.next_.assign(aggregates.size(), kEmpty);
  const std::size_t mask = buckets - 1U;
  for (std::size_t i = aggregates.size(); i > 0U; --i) {
    const std::size_t idx = i - 1U;
    if (aggregates[idx] == nullptr) {
      continue;
    }
    const std::size_t bucket = HashFunctionName(aggregates[idx]->name()) & mask;
    out.next_[idx] = out.heads_[bucket];
    out.heads_[bucket] = static_cast<std::uint16_t>(idx);
  }
  return out;
}

const ScalarFunction* FunctionRegistry::FindScalarWithHash(LookupKey key,
                                                           bool* name_found_out) const noexcept {
  const ScalarFunction* best = nullptr;
  bool name_found = false;
  const auto consider = [&](const ScalarFunction& function) noexcept {
    if (!FunctionNamesEqual(function.name(), key.name)) {
      return;
    }
    name_found = true;
    if (!function.arity().Accepts(key.argument_count)) {
      return;
    }
    if (best == nullptr || (!best->arity().is_exact() && function.arity().is_exact())) {
      best = &function;
    }
  };
  if (is_core_ || (scalar_index_ == nullptr && kCoreScalarIndex.valid &&
                   functions_.data() == CoreFunctionRegistry().functions().data() &&
                   functions_.size() == CoreFunctionRegistry().functions().size())) [[likely]] {
    for (std::uint16_t idx = kCoreScalarIndex.heads[key.hash & (kCoreScalarBuckets - 1U)];
         idx != kNoFuncEntry; idx = kCoreScalarIndex.next[idx]) {
      consider(functions_[idx]);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  } else if (scalar_index_ != nullptr && scalar_index_->valid() &&
             scalar_index_->next().size() == functions_.size()) {
    const auto heads = scalar_index_->heads();
    const auto next = scalar_index_->next();
    for (std::uint16_t idx = heads[key.hash & (heads.size() - 1U)];
         idx != FunctionLookupIndex::kEmpty; idx = next[idx]) {
      consider(functions_[idx]);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  } else {
    for (const ScalarFunction& function : functions_) {
      consider(function);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  }
  if (name_found_out != nullptr) {
    *name_found_out = name_found;
  }
  return best;
}

const ScalarFunction* FunctionRegistry::FindScalar(std::string_view name,
                                                   std::size_t argument_count,
                                                   bool* name_found_out) const noexcept {
  return FindScalarWithHash(
      LookupKey{.name = name, .argument_count = argument_count, .hash = HashFunctionName(name)},
      name_found_out);
}

Result<const ScalarFunction*> FunctionRegistry::Resolve(std::string_view name,
                                                        std::size_t argument_count) const {
  bool name_found = false;
  if (const ScalarFunction* best = FindScalar(name, argument_count, &name_found); best != nullptr) {
    return best;
  }
  if (name_found) {
    return std::unexpected(WrongArityError(name));
  }
  return std::unexpected(PrefixedFunctionError(ErrorCode::Generic, "no such function: ", name));
}

const AggregateFunction* FunctionRegistry::FindAggregateWithHash(
    LookupKey key, bool* name_found_out) const noexcept {
  const AggregateFunction* best = nullptr;
  bool name_found = false;
  const auto consider = [&](const AggregateFunction& function) noexcept {
    if (!FunctionNamesEqual(function.name(), key.name)) {
      return;
    }
    name_found = true;
    if (!function.arity().Accepts(key.argument_count)) {
      return;
    }
    if (best == nullptr || (!best->arity().is_exact() && function.arity().is_exact())) {
      best = &function;
    }
  };
  if (is_core_ ||
      (aggregate_index_ == nullptr && kCoreAggIndex.valid && aggregate_pointers_.empty() &&
       aggregate_functions_.data() == CoreFunctionRegistry().aggregate_functions().data() &&
       aggregate_functions_.size() == CoreFunctionRegistry().aggregate_functions().size()))
      [[likely]] {
    for (std::uint16_t idx = kCoreAggIndex.heads[key.hash & (kCoreAggBuckets - 1U)];
         idx != kNoFuncEntry; idx = kCoreAggIndex.next[idx]) {
      consider(aggregate_functions_[idx]);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  } else if (aggregate_index_ != nullptr && aggregate_index_->valid() &&
             aggregate_functions_.empty() &&
             aggregate_index_->next().size() == aggregate_pointers_.size()) {
    const auto heads = aggregate_index_->heads();
    const auto next = aggregate_index_->next();
    for (std::uint16_t idx = heads[key.hash & (heads.size() - 1U)];
         idx != FunctionLookupIndex::kEmpty; idx = next[idx]) {
      if (const AggregateFunction* fn = aggregate_pointers_[idx]; fn != nullptr) {
        consider(*fn);
        if (best != nullptr && best->arity().is_exact()) {
          break;
        }
      }
    }
  } else {
    for (const AggregateFunction& function : aggregate_functions_) {
      consider(function);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
    for (const AggregateFunction* function : aggregate_pointers_) {
      if (function != nullptr) {
        consider(*function);
        if (best != nullptr && best->arity().is_exact()) {
          break;
        }
      }
    }
  }
  if (name_found_out != nullptr) {
    *name_found_out = name_found;
  }
  return best;
}

const AggregateFunction* FunctionRegistry::FindAggregate(std::string_view name,
                                                         std::size_t argument_count,
                                                         bool* name_found_out) const noexcept {
  return FindAggregateWithHash(
      LookupKey{.name = name, .argument_count = argument_count, .hash = HashFunctionName(name)},
      name_found_out);
}

FunctionCallMatch FunctionRegistry::ResolveCall(std::string_view name,
                                                std::size_t argument_count) const noexcept {
  const LookupKey key{
      .name = name,
      .argument_count = argument_count,
      .hash = HashFunctionName(name),
  };
  const ScalarFunction* const scalar = FindScalarWithHash(key, nullptr);
  if (scalar != nullptr && scalar->arity().is_exact()) {
    return {.scalar = scalar, .aggregate = nullptr};
  }
  const AggregateFunction* const agg = FindAggregateWithHash(key, nullptr);
  if (agg != nullptr && (scalar == nullptr || agg->arity().is_exact())) {
    return {.scalar = nullptr, .aggregate = agg};
  }
  return {.scalar = scalar, .aggregate = nullptr};
}

Result<const AggregateFunction*> FunctionRegistry::ResolveAggregate(
    std::string_view name, std::size_t argument_count) const {
  bool name_found = false;
  if (const AggregateFunction* best = FindAggregate(name, argument_count, &name_found);
      best != nullptr) {
    return best;
  }
  if (name_found) {
    return std::unexpected(WrongArityError(name));
  }
  return std::unexpected(PrefixedFunctionError(ErrorCode::Generic, "no such function: ", name));
}

const FunctionRegistry& CoreFunctionRegistry() noexcept {
  static constexpr std::array kCoreAggregateFunctions{
      AggregateFunction{"count", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Count},
      AggregateFunction{"count", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Count},
      AggregateFunction{"sum", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Sum},
      AggregateFunction{"total", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Total},
      AggregateFunction{"avg", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Average},
      AggregateFunction{"min", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::Required, AggregateExtremumKind::Minimum,
                        AggregateFunction::Kind::Minimum},
      AggregateFunction{"max", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::Required, AggregateExtremumKind::Maximum,
                        AggregateFunction::Kind::Maximum},
      AggregateFunction{"group_concat", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::GroupConcat},
      AggregateFunction{"group_concat", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::GroupConcat},
      AggregateFunction{"string_agg", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::GroupConcat},
      AggregateFunction{"json_group_array", FunctionArity::Exact(1),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonGroupArray},
      AggregateFunction{"json_group_object", FunctionArity::Exact(2),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonGroupObject},
      AggregateFunction{"jsonb_group_array", FunctionArity::Exact(1),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonbGroupArray},
      AggregateFunction{"jsonb_group_object", FunctionArity::Exact(2),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonbGroupObject},
  };
  static_assert(kCoreAggregateFunctions.size() == kCoreAggregateNames.size());
  static_assert([]() consteval {
    for (std::size_t i = 0U; i < kCoreAggregateFunctions.size(); ++i) {
      if (kCoreAggregateFunctions[i].name() != kCoreAggregateNames[i]) {
        return false;
      }
    }
    return true;
  }());
  static constexpr auto kAnnotatedCoreFunctions = []() consteval {
    auto arr = kCoreFunctions;
    for (ScalarFunction& fn : arr) {
      fn.is_library_builtin_ = true;
      const std::string_view n = fn.name_;
      if (n == "typeof") {
        fn.builtin_kind_ = BuiltinScalarKind::Typeof;
        fn.column_argument_use_ = ColumnArgumentUse::StorageType;
      } else if (n == "length") {
        fn.builtin_kind_ = BuiltinScalarKind::Length;
        fn.column_argument_use_ = ColumnArgumentUse::BlobLength;
      } else if (n == "octet_length") {
        fn.builtin_kind_ = BuiltinScalarKind::OctetLength;
      } else if (n == "substr" || n == "substring") {
        fn.builtin_kind_ = BuiltinScalarKind::Substr;
      } else if (n == "instr") {
        fn.builtin_kind_ = BuiltinScalarKind::Instr;
      } else if (n == "abs") {
        fn.builtin_kind_ = BuiltinScalarKind::Abs;
      } else if (n == "sqrt") {
        fn.builtin_kind_ = BuiltinScalarKind::Sqrt;
      } else if (n == "like") {
        fn.builtin_kind_ = BuiltinScalarKind::Like;
      } else if (n == "round") {
        fn.builtin_kind_ = BuiltinScalarKind::Round;
      }
    }
    return arr;
  }();
  static constexpr FunctionRegistry kCoreRegistry{
      FunctionRegistry::CoreTag{},
      std::span<const ScalarFunction>{kAnnotatedCoreFunctions},
      std::span<const AggregateFunction>{kCoreAggregateFunctions},
  };
  return kCoreRegistry;
}

bool MatchGlobUtf8Pattern(std::string_view pattern, std::string_view text) noexcept {
  return runtime_detail::MatchGlobUtf8(pattern, text);
}

bool MatchLikeUtf8Pattern(std::string_view pattern, std::string_view text,
                          std::optional<std::uint32_t> escape) noexcept {
  return runtime_detail::MatchLikeUtf8(pattern, text, escape);
}

}  // namespace modern_sqlite
