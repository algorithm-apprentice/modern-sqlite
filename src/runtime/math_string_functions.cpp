#include "math_string_functions.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/text/text.hpp"
#include "sql_value_access.hpp"

namespace modern_sqlite {
namespace {

constexpr std::array<const char*, 6U> kCompiledOptions = {
    "ENABLE_COLUMN_METADATA", "ENABLE_FTS5",  "ENABLE_JSON1",
    "ENABLE_MATH_FUNCTIONS",  "ENABLE_RTREE", "THREADSAFE=1",
};

constexpr const char* kSqliteCompatVersion = "3.54.0";
constexpr const char* kSqliteCompatSourceId = "modern-sqlite 3.54.0-compat";

[[nodiscard]] std::optional<double> NumericOperandAsDouble(const SqlValue& arg) {
  std::optional<SqlValue> converted;
  const SqlValue& numeric = SqlValueAccess::NumericOperand(
      arg, converted, SqlValueAccess::NumericOperandPolicy::Function);
  if (numeric.type() == SqlValueType::Integer) {
    if (const auto iv = numeric.integer_value(); iv.has_value()) {
      return static_cast<double>(*iv);
    }
    return std::nullopt;
  }
  if (numeric.type() == SqlValueType::Real) {
    return numeric.real_value();
  }
  return std::nullopt;
}

[[nodiscard]] Result<SqlValue> IntegerPreservingRound(std::span<const SqlValue> arguments,
                                                      double (*fn)(double)) {
  std::optional<SqlValue> converted;
  const SqlValue& numeric = SqlValueAccess::NumericOperand(
      arguments[0], converted, SqlValueAccess::NumericOperandPolicy::Function);
  if (numeric.type() == SqlValueType::Integer) {
    if (const auto iv = numeric.integer_value(); iv.has_value()) {
      return SqlValue::Integer(*iv);
    }
    return SqlValue{};
  }
  if (numeric.type() == SqlValueType::Real) {
    if (const auto rv = numeric.real_value(); rv.has_value()) {
      return SqlValue::Real(fn(*rv));
    }
    return SqlValue{};
  }
  return SqlValue{};
}

[[nodiscard]] Result<SqlValue> UnaryMath(std::span<const SqlValue> arguments,
                                         double (*fn)(double)) {
  const std::optional<double> x = NumericOperandAsDouble(arguments[0]);
  if (!x.has_value()) {
    return SqlValue{};
  }
  return SqlValue::Real(fn(*x));
}

[[nodiscard]] Result<SqlValue> BinaryMath(std::span<const SqlValue> arguments,
                                          double (*fn)(double, double)) {
  const std::optional<double> x = NumericOperandAsDouble(arguments[0]);
  if (!x.has_value()) {
    return SqlValue{};
  }
  const std::optional<double> y = NumericOperandAsDouble(arguments[1]);
  if (!y.has_value()) {
    return SqlValue{};
  }
  return SqlValue::Real(fn(*x, *y));
}

[[nodiscard]] Result<SqlValue> UnaryLog(std::span<const SqlValue> arguments, double (*fn)(double)) {
  const std::optional<double> x = NumericOperandAsDouble(arguments[0]);
  if (!x.has_value() || *x <= 0.0) {
    return SqlValue{};
  }
  return SqlValue::Real(fn(*x));
}

[[nodiscard]] double CeilWrapper(double x) noexcept { return std::ceil(x); }
[[nodiscard]] double FloorWrapper(double x) noexcept { return std::floor(x); }
[[nodiscard]] double TruncWrapper(double x) noexcept { return std::trunc(x); }
[[nodiscard]] double LnWrapper(double x) noexcept { return std::log(x); }
[[nodiscard]] double Log10Wrapper(double x) noexcept { return std::log10(x); }
[[nodiscard]] double Log2Wrapper(double x) noexcept { return std::log2(x); }
[[nodiscard]] double ExpWrapper(double x) noexcept { return std::exp(x); }
[[nodiscard]] double PowWrapper(double x, double y) noexcept { return std::pow(x, y); }
[[nodiscard]] double FmodWrapper(double x, double y) noexcept { return std::fmod(x, y); }
[[nodiscard]] double AcosWrapper(double x) noexcept { return std::acos(x); }
[[nodiscard]] double AsinWrapper(double x) noexcept { return std::asin(x); }
[[nodiscard]] double AtanWrapper(double x) noexcept { return std::atan(x); }
[[nodiscard]] double Atan2Wrapper(double y, double x) noexcept { return std::atan2(y, x); }
[[nodiscard]] double CosWrapper(double x) noexcept { return std::cos(x); }
[[nodiscard]] double SinWrapper(double x) noexcept { return std::sin(x); }
[[nodiscard]] double TanWrapper(double x) noexcept { return std::tan(x); }
[[nodiscard]] double CoshWrapper(double x) noexcept { return std::cosh(x); }
[[nodiscard]] double SinhWrapper(double x) noexcept { return std::sinh(x); }
[[nodiscard]] double TanhWrapper(double x) noexcept { return std::tanh(x); }
[[nodiscard]] double AcoshWrapper(double x) noexcept { return std::acosh(x); }
[[nodiscard]] double AsinhWrapper(double x) noexcept { return std::asinh(x); }
[[nodiscard]] double AtanhWrapper(double x) noexcept { return std::atanh(x); }
[[nodiscard]] double SqrtWrapper(double x) noexcept { return std::sqrt(x); }
[[nodiscard]] double RadiansWrapper(double x) noexcept { return x * (std::numbers::pi / 180.0); }
[[nodiscard]] double DegreesWrapper(double x) noexcept { return x * (180.0 / std::numbers::pi); }

struct TextSlice {
  const SqlValue* borrowed = nullptr;
  std::optional<SqlValue> owned_value{};

  [[nodiscard]] std::string_view bytes() const noexcept {
    const SqlValue* const src = owned_value.has_value() ? &(*owned_value) : borrowed;
    if (src == nullptr) {
      return {};
    }
    if (src->type() == SqlValueType::Text) {
      if (const auto tv = src->text_value(); tv.has_value()) {
        return tv->bytes();
      }
      return {};
    }
    if (src->type() == SqlValueType::Blob) {
      if (const auto bv = src->blob_value(); bv.has_value()) {
        return AsStringView(*bv);
      }
      return {};
    }
    return {};
  }
};

[[nodiscard]] TextSlice BorrowOrCastText(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return {};
    case SqlValueType::Text:
    case SqlValueType::Blob:
      return TextSlice{.borrowed = &value};
    case SqlValueType::Integer:
    case SqlValueType::Real:
      return TextSlice{.owned_value = CastValue(value.Clone(), CastTarget::Text)};
  }
  return {};
}

[[nodiscard]] Result<SqlValue> ConcatCore(const ScalarFunctionContext& context,
                                          std::string_view separator,
                                          std::span<const SqlValue> args) {
  const std::size_t max_bytes = context.maximum_value_bytes().value();
  std::vector<TextSlice> pieces;
  pieces.reserve(args.size());
  std::size_t total_bytes = 0U;
  for (const SqlValue& arg : args) {
    if (arg.type() == SqlValueType::Null) {
      continue;
    }
    if (!pieces.empty()) {
      if (separator.size() > max_bytes - total_bytes) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      total_bytes += separator.size();
    }
    TextSlice slice = BorrowOrCastText(arg);
    const std::size_t piece_len = slice.bytes().size();
    if (piece_len > max_bytes - total_bytes) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    total_bytes += piece_len;
    pieces.push_back(std::move(slice));
  }
  std::string output;
  output.reserve(total_bytes);
  for (std::size_t i = 0U; i < pieces.size(); ++i) {
    if (i > 0U && !separator.empty()) {
      output.append(separator);
    }
    output.append(pieces[i].bytes());
  }
  return SqlValue::Text(std::move(output));
}

[[nodiscard]] constexpr bool IsAsciiHexDigit(unsigned char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] constexpr std::uint8_t HexNibble(unsigned char c) noexcept {
  if (c >= '0' && c <= '9') {
    return static_cast<std::uint8_t>(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return static_cast<std::uint8_t>(c - 'a' + 10U);
  }
  return static_cast<std::uint8_t>(c - 'A' + 10U);
}

constexpr std::array<std::uint8_t, 64U> kUtf8Trans1 = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
};

// Bounded port of SQLite's READ_UTF8 (utf.c): preserves stray 0x80..0xBF bytes as themselves,
// accepts overlong encodings >= 0x80, consumes all trailing 0x80..0xBF continuation bytes,
// and maps < 0x80 or UTF-16 surrogates (0xD800..0xDFFF) to U+FFFD.
[[nodiscard]] std::uint32_t ReadUtf8Codepoint(std::string_view text, std::size_t& pos) noexcept {
  std::uint32_t cp = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos++]));
  if (cp >= 0xc0U) {
    cp = kUtf8Trans1[cp - 0xc0U];
    while (pos < text.size()) {
      const auto cont = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos]));
      if ((cont & 0xc0U) != 0x80U) {
        break;
      }
      cp = (cp << 6U) + (cont & 0x3fU);
      ++pos;
    }
    if (cp < 0x80U || (cp & 0xfffff800U) == 0xd800U) {
      cp = 0xfffdU;
    }
  }
  return cp;
}

[[nodiscard]] bool PassSetContains(std::string_view pass, std::uint32_t needle) noexcept {
  std::size_t pos = 0U;
  while (pos < pass.size()) {
    if (ReadUtf8Codepoint(pass, pos) == needle) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] std::mt19937_64& ThreadRng() noexcept {
  thread_local std::mt19937_64 engine = []() {
    std::uint64_t seed =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    try {
      std::random_device rd;
      const auto lo = static_cast<std::uint64_t>(rd());
      const auto hi = static_cast<std::uint64_t>(rd());
      seed ^= (hi << 32U) ^ lo;
    } catch (...) {
      seed ^= 0x9e3779b97f4a7c15ULL;
    }
    return std::mt19937_64{seed};
  }();
  return engine;
}

[[nodiscard]] std::int64_t ValueAsInt64DefaultZero(const SqlValue& value) noexcept {
  return CoerceIntegerForBitwise(value);
}

}  // namespace

std::span<const char* const> CompiledOptions() noexcept {
  return std::span<const char* const>{kCompiledOptions};
}

const char* CompileOptionGet(int index) noexcept {
  if (index < 0 || static_cast<std::size_t>(index) >= kCompiledOptions.size()) {
    return nullptr;
  }
  return kCompiledOptions[static_cast<std::size_t>(index)];
}

bool CompileOptionUsed(std::string_view option_name) noexcept {
  constexpr std::string_view kPrefix = "SQLITE_";
  const auto prefix_view = [](std::string_view text, std::size_t len) noexcept {
    text.remove_suffix(text.size() - len);
    return text;
  };
  if (option_name.size() >= kPrefix.size() &&
      EqualAsciiCaseInsensitive(prefix_view(option_name, kPrefix.size()), kPrefix)) {
    option_name.remove_prefix(kPrefix.size());
  }
  if (option_name.empty()) {
    return false;
  }
  for (const char* const entry_cstr : kCompiledOptions) {
    const std::string_view entry{entry_cstr};
    if (EqualAsciiCaseInsensitive(entry, option_name)) {
      return true;
    }
    const std::size_t eq = entry.find('=');
    if (eq != std::string_view::npos &&
        EqualAsciiCaseInsensitive(prefix_view(entry, eq), option_name)) {
      return true;
    }
  }
  return false;
}

namespace math_string {

Result<SqlValue> CeilFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return IntegerPreservingRound(arguments, CeilWrapper);
}

Result<SqlValue> FloorFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return IntegerPreservingRound(arguments, FloorWrapper);
}

Result<SqlValue> TruncFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return IntegerPreservingRound(arguments, TruncWrapper);
}

Result<SqlValue> LnFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryLog(arguments, LnWrapper);
}

Result<SqlValue> Log10Function(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryLog(arguments, Log10Wrapper);
}

Result<SqlValue> Log2Function(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryLog(arguments, Log2Wrapper);
}

Result<SqlValue> LogBaseFunction(const ScalarFunctionContext&,
                                 std::span<const SqlValue> arguments) {
  const std::optional<double> base = NumericOperandAsDouble(arguments[0]);
  if (!base.has_value() || *base <= 0.0) {
    return SqlValue{};
  }
  const double log_base = std::log(*base);
  if (log_base <= 0.0 || std::isnan(log_base)) {
    return SqlValue{};
  }
  if (arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  const double x = SqlValueAccess::RealNumber(arguments[1]);
  if (x <= 0.0 || std::isnan(x)) {
    return SqlValue{};
  }
  return SqlValue::Real(std::log(x) / log_base);
}

Result<SqlValue> ExpFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, ExpWrapper);
}

Result<SqlValue> PowFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return BinaryMath(arguments, PowWrapper);
}

Result<SqlValue> ModFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return BinaryMath(arguments, FmodWrapper);
}

Result<SqlValue> AcosFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, AcosWrapper);
}

Result<SqlValue> AsinFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, AsinWrapper);
}

Result<SqlValue> AtanFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, AtanWrapper);
}

Result<SqlValue> Atan2Function(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return BinaryMath(arguments, Atan2Wrapper);
}

Result<SqlValue> CosFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, CosWrapper);
}

Result<SqlValue> SinFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, SinWrapper);
}

Result<SqlValue> TanFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, TanWrapper);
}

Result<SqlValue> CoshFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, CoshWrapper);
}

Result<SqlValue> SinhFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, SinhWrapper);
}

Result<SqlValue> TanhFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, TanhWrapper);
}

Result<SqlValue> AcoshFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, AcoshWrapper);
}

Result<SqlValue> AsinhFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, AsinhWrapper);
}

Result<SqlValue> AtanhFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, AtanhWrapper);
}

Result<SqlValue> SqrtFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, SqrtWrapper);
}

Result<SqlValue> RadiansFunction(const ScalarFunctionContext&,
                                 std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, RadiansWrapper);
}

Result<SqlValue> DegreesFunction(const ScalarFunctionContext&,
                                 std::span<const SqlValue> arguments) {
  return UnaryMath(arguments, DegreesWrapper);
}

Result<SqlValue> PiFunction(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Real(std::numbers::pi);
}

Result<SqlValue> ConcatFunction(const ScalarFunctionContext& context,
                                std::span<const SqlValue> arguments) {
  return ConcatCore(context, std::string_view{}, arguments);
}

Result<SqlValue> ConcatWsFunction(const ScalarFunctionContext& context,
                                  std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  const TextSlice sep = BorrowOrCastText(arguments[0]);
  return ConcatCore(context, sep.bytes(), arguments.subspan(1U));
}

Result<SqlValue> UnhexFunction(const ScalarFunctionContext& context,
                               std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  TextSlice pass_slice;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    pass_slice = BorrowOrCastText(arguments[1]);
  }
  const TextSlice hex_slice = BorrowOrCastText(arguments[0]);
  std::string_view hex = hex_slice.bytes();
  if (const std::size_t nul = hex.find('\0'); nul != std::string_view::npos) {
    hex = hex.substr(0U, nul);
  }
  const std::string_view pass = pass_slice.bytes();

  // Pass 1: validate input and count exact output byte length without allocating.
  std::size_t out_len = 0U;
  std::size_t pos = 0U;
  while (pos < hex.size()) {
    while (pos < hex.size() && !IsAsciiHexDigit(static_cast<unsigned char>(hex[pos]))) {
      const std::uint32_t cp = ReadUtf8Codepoint(hex, pos);
      if (pass.empty() || !PassSetContains(pass, cp)) {
        return SqlValue{};
      }
    }
    if (pos >= hex.size()) {
      break;
    }
    ++pos;
    if (pos >= hex.size() || !IsAsciiHexDigit(static_cast<unsigned char>(hex[pos]))) {
      return SqlValue{};
    }
    ++pos;
    ++out_len;
  }

  if (out_len > context.maximum_value_bytes().value()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  if (out_len == 0U) {
    return SqlValue::Blob(ByteBuffer{});
  }

  // Pass 2: decode directly into an exact-sized ByteBuffer.
  ByteBuffer out{ByteCount{out_len}};
  const MutableByteView dst = out.mutable_view();
  std::size_t write_pos = 0U;
  pos = 0U;
  while (pos < hex.size()) {
    while (pos < hex.size() && !IsAsciiHexDigit(static_cast<unsigned char>(hex[pos]))) {
      (void)ReadUtf8Codepoint(hex, pos);
    }
    if (pos >= hex.size()) {
      break;
    }
    const auto hi = static_cast<unsigned int>(HexNibble(static_cast<unsigned char>(hex[pos++])));
    const auto lo = static_cast<unsigned int>(HexNibble(static_cast<unsigned char>(hex[pos++])));
    dst[write_pos++] = static_cast<std::byte>((hi << 4U) | lo);
  }
  return SqlValue::Blob(std::move(out));
}

Result<SqlValue> SqliteVersionFunction(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Text(kSqliteCompatVersion);
}

Result<SqlValue> SqliteSourceIdFunction(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Text(kSqliteCompatSourceId);
}

Result<SqlValue> SqliteCompileOptionUsedFunction(const ScalarFunctionContext&,
                                                 std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  const TextSlice slice = BorrowOrCastText(arguments[0]);
  std::string_view opt = slice.bytes();
  if (const std::size_t nul = opt.find('\0'); nul != std::string_view::npos) {
    opt = opt.substr(0U, nul);
  }
  return SqlValue::Integer(CompileOptionUsed(opt) ? 1 : 0);
}

Result<SqlValue> SqliteCompileOptionGetFunction(const ScalarFunctionContext&,
                                                std::span<const SqlValue> arguments) {
  const std::int64_t idx = ValueAsInt64DefaultZero(arguments[0]);
  if (idx < 0 || idx > static_cast<std::int64_t>((std::numeric_limits<int>::max)())) {
    return SqlValue{};
  }
  const char* const opt = CompileOptionGet(static_cast<int>(idx));
  return opt != nullptr ? SqlValue::Text(opt) : SqlValue{};
}

Result<SqlValue> RandomFunction(const ScalarFunctionContext&, std::span<const SqlValue>) {
  const std::uint64_t raw = ThreadRng()();
  auto r = std::bit_cast<std::int64_t>(raw);
  if (r < 0) {
    // Match SQLite func.c: prevent INT64_MIN so abs(random()) never overflows.
    r = -static_cast<std::int64_t>(raw & 0x7fffffffffffffffULL);
  }
  return SqlValue::Integer(r);
}

Result<SqlValue> RandomBlobFunction(const ScalarFunctionContext& context,
                                    std::span<const SqlValue> arguments) {
  std::int64_t n = ValueAsInt64DefaultZero(arguments[0]);
  if (n < 1) {
    n = 1;
  }
  const auto count = static_cast<std::uint64_t>(n);
  if (count > context.maximum_value_bytes().value()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  ByteBuffer out{ByteCount{static_cast<std::size_t>(count)}};
  const MutableByteView dst = out.mutable_view();
  auto& rng = ThreadRng();
  std::size_t offset = 0U;
  while (offset < dst.size()) {
    const std::uint64_t word = rng();
    const std::size_t chunk = std::min<std::size_t>(sizeof(word), dst.size() - offset);
    std::memcpy(dst.data() + offset, &word, chunk);
    offset += chunk;
  }
  return SqlValue::Blob(std::move(out));
}

}  // namespace math_string
}  // namespace modern_sqlite
