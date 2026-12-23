#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "json1_internal.hpp"
#include "jsonb_codec.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::json1 {
namespace {

constexpr ByteCount kJsonMaxOutputBytes{1'000'000'000U};
constexpr std::size_t kMaxFastJsonPathSteps = 16U;
constexpr std::size_t kMaxFastJsonDepth = 64U;

using FastJsonPathStep = JsonbFastPathStep;

[[nodiscard]] inline bool IsSimpleFastPathKeyChar(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '-';
}

[[nodiscard]] bool TryParseFastJsonPath(std::string_view path,
                                        std::array<FastJsonPathStep, kMaxFastJsonPathSteps>& steps,
                                        std::size_t& step_count,
                                        bool allow_root_only = false) noexcept {
  step_count = 0U;
  if (path.empty() || path[0] != '$') {
    return false;
  }
  if (path.size() == 1U) {
    return allow_root_only;
  }
  std::size_t pos = 1U;
  while (pos < path.size()) {
    if (step_count >= kMaxFastJsonPathSteps) {
      return false;
    }
    const char ch = path[pos];
    if (ch == '.') {
      ++pos;
      const std::size_t start = pos;
      while (pos < path.size() && IsSimpleFastPathKeyChar(static_cast<unsigned char>(path[pos]))) {
        ++pos;
      }
      if (pos == start) {
        return false;
      }
      steps[step_count++] = FastJsonPathStep{
          .key = std::string_view{path.data() + start, pos - start},
          .array_index = 0U,
          .is_object_key = true,
      };
    } else if (ch == '[') {
      ++pos;
      const std::size_t start = pos;
      while (pos < path.size() && path[pos] >= '0' && path[pos] <= '9') {
        ++pos;
      }
      if (pos == start || pos >= path.size() || path[pos] != ']') {
        return false;
      }
      std::size_t idx = 0U;
      const auto res = std::from_chars(path.data() + start, path.data() + pos, idx);
      if (res.ec != std::errc{} || res.ptr != path.data() + pos) {
        return false;
      }
      ++pos;
      steps[step_count++] = FastJsonPathStep{
          .key = {},
          .array_index = idx,
          .is_object_key = false,
      };
    } else {
      return false;
    }
  }
  return step_count > 0U;
}

[[nodiscard]] bool TryParseFastArrowPath(const SqlValue& rhs,
                                         std::array<FastJsonPathStep, kMaxFastJsonPathSteps>& steps,
                                         std::size_t& step_count) noexcept {
  step_count = 0U;
  if (rhs.type() == SqlValueType::Text) {
    const auto tv = rhs.text_value();
    if (!tv.has_value() || tv->bytes().empty()) {
      return false;
    }
    const std::string_view s = tv->bytes();
    if (s[0] == '$') {
      return TryParseFastJsonPath(s, steps, step_count, true);
    }
    steps[0] = FastJsonPathStep{.key = s, .array_index = 0U, .is_object_key = true};
    step_count = 1U;
    return true;
  }
  if (rhs.type() == SqlValueType::Integer) {
    const auto iv = rhs.integer_value();
    if (!iv.has_value() || *iv < 0 ||
        static_cast<std::uint64_t>(*iv) > std::numeric_limits<std::size_t>::max()) {
      return false;
    }
    steps[0] = FastJsonPathStep{
        .key = {},
        .array_index = static_cast<std::size_t>(*iv),
        .is_object_key = false,
    };
    step_count = 1U;
    return true;
  }
  return false;
}

class FastRfc8259ExtractScanner final {
 public:
  enum class ScalarKind : std::uint8_t {
    None = 0,
    Null = 1,
    False = 2,
    True = 3,
    Integer = 4,
    Real = 5,
    String = 6,
    Complex = 7,
  };

  FastRfc8259ExtractScanner(std::string_view json,
                            const std::array<FastJsonPathStep, kMaxFastJsonPathSteps>& steps,
                            std::size_t step_count) noexcept
      : end_(json.data() + json.size()),
        cur_(json.data()),
        steps_(steps),
        step_count_(step_count) {}

  [[nodiscard]] bool Run() noexcept {
    SkipWs();
    if (!ScanValue(0U, 0U, true)) {
      return false;
    }
    SkipWs();
    return cur_ == end_;
  }

  [[nodiscard]] bool found() const noexcept { return found_; }
  [[nodiscard]] ScalarKind found_kind() const noexcept { return found_kind_; }
  [[nodiscard]] std::string_view found_slice() const noexcept { return found_slice_; }
  [[nodiscard]] bool found_has_escape() const noexcept { return found_has_escape_; }

 private:
  void SkipWs() noexcept {
    while (cur_ < end_) {
      const char c = *cur_;
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++cur_;
      } else {
        break;
      }
    }
  }

  [[nodiscard]] static bool IsHexDigit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  }

  [[nodiscard]] bool ScanString(std::string_view& out_inner, bool& out_has_escape) noexcept {
    if (cur_ >= end_ || *cur_ != '"') {
      return false;
    }
    ++cur_;
    const char* const inner_start = cur_;
    bool has_escape = false;
    while (cur_ < end_) {
      const auto uc = static_cast<unsigned char>(*cur_);
      if (uc == '"') {
        out_inner = std::string_view{inner_start, static_cast<std::size_t>(cur_ - inner_start)};
        out_has_escape = has_escape;
        ++cur_;
        return true;
      }
      if (uc < 0x20U) {
        return false;
      }
      if (uc == '\\') {
        has_escape = true;
        ++cur_;
        if (cur_ >= end_) {
          return false;
        }
        const char esc = *cur_++;
        switch (esc) {
          case '"':
          case '\\':
          case '/':
          case 'b':
          case 'f':
          case 'n':
          case 'r':
          case 't':
            break;
          case 'u':
            if (end_ - cur_ < 4 || !IsHexDigit(cur_[0]) || !IsHexDigit(cur_[1]) ||
                !IsHexDigit(cur_[2]) || !IsHexDigit(cur_[3])) {
              return false;
            }
            cur_ += 4;
            break;
          default:
            return false;
        }
        continue;
      }
      ++cur_;
    }
    return false;
  }

  [[nodiscard]] bool ScanNumber(std::string_view& out_num, bool& out_is_real) noexcept {
    const char* const start = cur_;
    if (cur_ < end_ && *cur_ == '-') {
      ++cur_;
    }
    if (cur_ >= end_) {
      return false;
    }
    if (*cur_ == '0') {
      ++cur_;
      // Reject JSON5 hex (0x) or leading zeros (01) -> fall back to full parser.
      if (cur_ < end_ && ((*cur_ >= '0' && *cur_ <= '9') || *cur_ == 'x' || *cur_ == 'X')) {
        return false;
      }
    } else if (*cur_ >= '1' && *cur_ <= '9') {
      ++cur_;
      while (cur_ < end_ && *cur_ >= '0' && *cur_ <= '9') {
        ++cur_;
      }
    } else {
      return false;
    }
    bool is_real = false;
    if (cur_ < end_ && *cur_ == '.') {
      is_real = true;
      ++cur_;
      if (cur_ >= end_ || *cur_ < '0' || *cur_ > '9') {
        return false;
      }
      while (cur_ < end_ && *cur_ >= '0' && *cur_ <= '9') {
        ++cur_;
      }
    }
    if (cur_ < end_ && (*cur_ == 'e' || *cur_ == 'E')) {
      is_real = true;
      ++cur_;
      if (cur_ < end_ && (*cur_ == '+' || *cur_ == '-')) {
        ++cur_;
      }
      if (cur_ >= end_ || *cur_ < '0' || *cur_ > '9') {
        return false;
      }
      while (cur_ < end_ && *cur_ >= '0' && *cur_ <= '9') {
        ++cur_;
      }
    }
    out_num = std::string_view{start, static_cast<std::size_t>(cur_ - start)};
    out_is_real = is_real;
    return true;
  }

  [[nodiscard]] bool ScanValue(std::size_t depth, std::size_t step_idx, bool matching) noexcept {
    if (cur_ >= end_) {
      return false;
    }
    const bool capture = matching && step_idx == step_count_ && !found_;
    const char ch = *cur_;
    if (ch == '{') {
      if (depth >= kMaxFastJsonDepth) {
        return false;
      }
      if (capture) {
        found_ = true;
        found_kind_ = ScalarKind::Complex;
      }
      ++cur_;
      SkipWs();
      if (cur_ < end_ && *cur_ == '}') {
        ++cur_;
        return true;
      }
      const bool match_here =
          matching && step_idx < step_count_ && steps_[step_idx].is_object_key && !found_;
      bool key_matched_this_level = false;
      while (true) {
        std::string_view key{};
        bool key_has_escape = false;
        if (!ScanString(key, key_has_escape)) {
          return false;
        }
        // If an object key contains escapes while we are actively matching at this level,
        // bail out so the full parser can unescape and compare accurately.
        if (match_here && !key_matched_this_level && key_has_escape) {
          return false;
        }
        SkipWs();
        if (cur_ >= end_ || *cur_ != ':') {
          return false;
        }
        ++cur_;
        SkipWs();
        // SQLite commits to the FIRST matching key at each object level (no duplicate-key
        // backtracking).
        const bool child_matches =
            match_here && !key_matched_this_level && !found_ && key == steps_[step_idx].key;
        if (child_matches) {
          key_matched_this_level = true;
        }
        if (!ScanValue(depth + 1U, child_matches ? (step_idx + 1U) : step_idx, child_matches)) {
          return false;
        }
        SkipWs();
        if (cur_ >= end_) {
          return false;
        }
        if (*cur_ == '}') {
          ++cur_;
          return true;
        }
        if (*cur_ != ',') {
          return false;
        }
        ++cur_;
        SkipWs();
      }
    }
    if (ch == '[') {
      if (depth >= kMaxFastJsonDepth) {
        return false;
      }
      if (capture) {
        found_ = true;
        found_kind_ = ScalarKind::Complex;
      }
      ++cur_;
      SkipWs();
      if (cur_ < end_ && *cur_ == ']') {
        ++cur_;
        return true;
      }
      const bool match_here =
          matching && step_idx < step_count_ && !steps_[step_idx].is_object_key && !found_;
      std::size_t elem_idx = 0U;
      while (true) {
        const bool child_matches =
            match_here && !found_ && elem_idx == steps_[step_idx].array_index;
        if (!ScanValue(depth + 1U, child_matches ? (step_idx + 1U) : step_idx, child_matches)) {
          return false;
        }
        ++elem_idx;
        SkipWs();
        if (cur_ >= end_) {
          return false;
        }
        if (*cur_ == ']') {
          ++cur_;
          return true;
        }
        if (*cur_ != ',') {
          return false;
        }
        ++cur_;
        SkipWs();
      }
    }
    if (ch == '"') {
      std::string_view inner{};
      bool has_escape = false;
      if (!ScanString(inner, has_escape)) {
        return false;
      }
      if (capture) {
        found_ = true;
        found_kind_ = ScalarKind::String;
        found_slice_ = inner;
        found_has_escape_ = has_escape;
      }
      return true;
    }
    if (ch == 't') {
      if (end_ - cur_ < 4 || cur_[1] != 'r' || cur_[2] != 'u' || cur_[3] != 'e') {
        return false;
      }
      cur_ += 4;
      if (capture) {
        found_ = true;
        found_kind_ = ScalarKind::True;
      }
      return true;
    }
    if (ch == 'f') {
      if (end_ - cur_ < 5 || cur_[1] != 'a' || cur_[2] != 'l' || cur_[3] != 's' || cur_[4] != 'e') {
        return false;
      }
      cur_ += 5;
      if (capture) {
        found_ = true;
        found_kind_ = ScalarKind::False;
      }
      return true;
    }
    if (ch == 'n') {
      if (end_ - cur_ < 4 || cur_[1] != 'u' || cur_[2] != 'l' || cur_[3] != 'l') {
        return false;
      }
      cur_ += 4;
      if (capture) {
        found_ = true;
        found_kind_ = ScalarKind::Null;
      }
      return true;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
      std::string_view num{};
      bool is_real = false;
      if (!ScanNumber(num, is_real)) {
        return false;
      }
      if (capture) {
        found_ = true;
        found_kind_ = is_real ? ScalarKind::Real : ScalarKind::Integer;
        found_slice_ = num;
      }
      return true;
    }
    return false;
  }

  const char* end_;
  const char* cur_;
  const std::array<FastJsonPathStep, kMaxFastJsonPathSteps>& steps_;
  std::size_t step_count_;
  bool found_ = false;
  ScalarKind found_kind_ = ScalarKind::None;
  std::string_view found_slice_{};
  bool found_has_escape_ = false;
};

[[nodiscard]] std::optional<SqlValue> TryFastJsonExtractSinglePath(const SqlValue& doc_arg,
                                                                   const SqlValue& path_arg) {
  if (doc_arg.type() != SqlValueType::Text || path_arg.type() != SqlValueType::Text) {
    return std::nullopt;
  }
  const auto doc_text = doc_arg.text_value();
  const auto path_text = path_arg.text_value();
  if (!doc_text.has_value() || !path_text.has_value()) {
    return std::nullopt;
  }
  std::array<FastJsonPathStep, kMaxFastJsonPathSteps> steps{};
  std::size_t step_count = 0U;
  if (!TryParseFastJsonPath(path_text->bytes(), steps, step_count)) {
    return std::nullopt;
  }
  FastRfc8259ExtractScanner scanner{doc_text->bytes(), steps, step_count};
  if (!scanner.Run()) {
    return std::nullopt;
  }
  if (!scanner.found()) {
    return SqlValue{};
  }
  switch (scanner.found_kind()) {
    case FastRfc8259ExtractScanner::ScalarKind::Null:
      return SqlValue{};
    case FastRfc8259ExtractScanner::ScalarKind::False:
      return SqlValue::Integer(0);
    case FastRfc8259ExtractScanner::ScalarKind::True:
      return SqlValue::Integer(1);
    case FastRfc8259ExtractScanner::ScalarKind::Integer: {
      const std::string_view s = scanner.found_slice();
      std::int64_t val = 0;
      const auto res = std::from_chars(s.data(), s.data() + s.size(), val);
      if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return std::nullopt;
      }
      return SqlValue::Integer(val);
    }
    case FastRfc8259ExtractScanner::ScalarKind::Real: {
      const double d = internal::ParseSqliteReal(scanner.found_slice());
      if (!std::isfinite(d)) {
        return std::nullopt;
      }
      return SqlValue::Real(d);
    }
    case FastRfc8259ExtractScanner::ScalarKind::String: {
      if (scanner.found_has_escape()) {
        return std::nullopt;
      }
      return SqlValue::Text(std::string{scanner.found_slice()});
    }
    case FastRfc8259ExtractScanner::ScalarKind::None:
    case FastRfc8259ExtractScanner::ScalarKind::Complex:
      return std::nullopt;
  }
  return std::nullopt;
}

[[nodiscard]] Result<std::optional<JsonDocument>> ParseInputDocument(const SqlValue& arg) {
  if (arg.type() == SqlValueType::Null) {
    return std::optional<JsonDocument>{std::nullopt};
  }
  if (arg.type() == SqlValueType::Blob) {
    const ByteView blob = arg.blob_value().value_or(ByteView{});
    if (IsSuperficialJsonb(blob)) {
      auto decoded = DecodeJsonb(blob);
      if (!decoded.has_value()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, std::move(decoded.error().message)));
      }
      return std::optional<JsonDocument>{std::move(*decoded)};
    }
  }
  auto text = SqlValueToInputJsonText(arg);
  if (!text.has_value()) {
    return std::unexpected(std::move(text.error()));
  }
  auto parsed = ParseJson(*text, kParseDefault);
  if (!parsed.has_value()) {
    return std::unexpected(Error::Create(ErrorCode::Generic, std::move(parsed.error().message)));
  }
  return std::optional<JsonDocument>{std::move(*parsed)};
}

[[nodiscard]] std::string PathArgToString(const SqlValue& arg) {
  switch (arg.type()) {
    case SqlValueType::Text:
      return std::string{arg.text_value().value_or(Utf8View{}).bytes()};
    case SqlValueType::Blob: {
      const ByteView blob = arg.blob_value().value_or(ByteView{});
      return std::string{reinterpret_cast<const char*>(blob.data()), blob.size()};
    }
    case SqlValueType::Integer:
      return std::to_string(arg.integer_value().value_or(0));
    case SqlValueType::Real: {
      const double d = arg.real_value().value_or(0.0);
      return internal::FormatSqliteReal(d == 0.0 ? 0.0 : d);
    }
    case SqlValueType::Null:
      return std::string{};
  }
  return std::string{};
}

[[nodiscard]] Result<SqlValue> RunMutationFunction(std::span<const SqlValue> arguments,
                                                   JsonMutationMode mode, std::string_view fn_name,
                                                   bool return_jsonb) {
  if (arguments.empty()) {
    return SqlValue{};
  }
  if ((arguments.size() % 2U) == 0U) {
    return std::unexpected(Error::Create(
        ErrorCode::Generic, std::string{fn_name} + "() needs an odd number of arguments"));
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  JsonDocument& doc = *maybe_doc;
  for (std::size_t i = 1U; i + 1U < arguments.size(); i += 2U) {
    if (arguments[i].type() == SqlValueType::Null) {
      continue;
    }
    const std::string path_str = PathArgToString(arguments[i]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    if (auto st = ApplyJsonMutation(doc, *path, arguments[i + 1U], mode); !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
  }
  return return_jsonb ? JsonNodeToJsonbValue(doc, doc.root, kJsonMaxOutputBytes)
                      : JsonNodeToJsonTextValue(doc, doc.root, kJsonMaxOutputBytes);
}

[[nodiscard]] Result<SqlValue> RunRemoveFunction(std::span<const SqlValue> arguments,
                                                 bool return_jsonb) {
  if (arguments.empty()) {
    return SqlValue{};
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  JsonDocument& doc = *maybe_doc;
  for (std::size_t i = 1U; i < arguments.size(); ++i) {
    if (arguments[i].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[i]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    if (ApplyJsonRemove(doc, *path)) {
      return SqlValue{};
    }
  }
  return return_jsonb ? JsonNodeToJsonbValue(doc, doc.root, kJsonMaxOutputBytes)
                      : JsonNodeToJsonTextValue(doc, doc.root, kJsonMaxOutputBytes);
}

[[nodiscard]] Result<SqlValue> RunPatchFunction(std::span<const SqlValue> arguments,
                                                std::string_view fn_name, bool return_jsonb) {
  if (arguments.size() != 2U) {
    return std::unexpected(Error::Create(
        ErrorCode::Generic, "wrong number of arguments to " + std::string{fn_name} + "()"));
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  auto target_opt = ParseInputDocument(arguments[0]);
  if (!target_opt.has_value()) {
    return std::unexpected(std::move(target_opt.error()));
  }
  std::optional<JsonDocument>& maybe_target = *target_opt;
  if (!maybe_target.has_value() || arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  auto patch_opt = ParseInputDocument(arguments[1]);
  if (!patch_opt.has_value()) {
    return std::unexpected(std::move(patch_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_patch = *patch_opt;
  if (!maybe_patch.has_value()) {
    return SqlValue{};
  }
  JsonDocument& target = *maybe_target;
  const JsonDocument& patch = *maybe_patch;
  auto merged_root = ApplyJsonPatch(target, target.root, patch, patch.root, 0U);
  if (!merged_root.has_value()) {
    return std::unexpected(std::move(merged_root.error()));
  }
  target.root = *merged_root;
  return return_jsonb ? JsonNodeToJsonbValue(target, target.root, kJsonMaxOutputBytes)
                      : JsonNodeToJsonTextValue(target, target.root, kJsonMaxOutputBytes);
}

[[nodiscard]] Result<SqlValue> RunArrowOperator(std::span<const SqlValue> arguments,
                                                bool extract_sql_value) {
  if (arguments.size() != 2U) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "wrong number of arguments"));
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (arguments[0].type() == SqlValueType::Blob) {
    std::array<FastJsonPathStep, kMaxFastJsonPathSteps> steps{};
    std::size_t step_count = 0U;
    if (TryParseFastArrowPath(arguments[1], steps, step_count)) {
      const auto blob = arguments[0].blob_value();
      if (blob.has_value()) {
        if (auto fast = TryFastExtractJsonb(
                *blob, std::span<const FastJsonPathStep>{steps.data(), step_count},
                extract_sql_value ? JsonbFastExtractKind::SqlScalar
                                  : JsonbFastExtractKind::JsonText);
            fast.has_value()) {
          return std::move(*fast);
        }
      }
    }
  } else if (extract_sql_value && arguments[0].type() == SqlValueType::Text &&
             arguments[1].type() == SqlValueType::Text) {
    if (auto fast = TryFastJsonExtractSinglePath(arguments[0], arguments[1]); fast.has_value()) {
      return std::move(*fast);
    }
  }
  // Parse LHS before short-circuiting NULL RHS so '{bad}' -> NULL reports malformed JSON.
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value() || arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  auto path = ParseArrowPath(arguments[1]);
  if (!path.has_value()) {
    return std::unexpected(std::move(path.error()));
  }
  const auto target = EvaluateJsonPath(*maybe_doc, *path);
  if (!target.has_value()) {
    return SqlValue{};
  }
  // ->> returns plain TEXT (no subtype 'J'); -> always returns JSON text with subtype 'J'.
  return extract_sql_value ? JsonNodeToSqlValue(*maybe_doc, *target, kJsonMaxOutputBytes, false)
                           : JsonNodeToJsonTextValue(*maybe_doc, *target, kJsonMaxOutputBytes);
}

}  // namespace

Result<SqlValue> JsonFunction(const ScalarFunctionContext& /*context*/,
                              std::span<const SqlValue> arguments) {
  if (arguments.size() != 1U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json()"));
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  return JsonNodeToJsonTextValue(*maybe_doc, maybe_doc->root, kJsonMaxOutputBytes);
}

Result<SqlValue> JsonValidFunction(const ScalarFunctionContext& /*context*/,
                                   std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments.size() > 2U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_valid()"));
  }
  std::uint32_t flags = kParseAllowRfc8259;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "FLAGS parameter to json_valid() must be between 1 and 15"));
    }
    const SqlValue numeric = CastValue(arguments[1].Clone(), CastTarget::Integer);
    const std::int64_t raw_flags = numeric.integer_value().value_or(0);
    if (raw_flags < 1 || raw_flags > 15) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "FLAGS parameter to json_valid() must be between 1 and 15"));
    }
    flags = static_cast<std::uint32_t>(raw_flags);
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (arguments[0].type() == SqlValueType::Blob) {
    const ByteView blob = arguments[0].blob_value().value_or(ByteView{});
    if (IsSuperficialJsonb(blob)) {
      if ((flags & kValidFlagJsonbSuperficial) != 0U) {
        return SqlValue::Integer(1);
      }
      if ((flags & kValidFlagJsonbStrict) != 0U) {
        return SqlValue::Integer(DecodeJsonb(blob).has_value() ? 1 : 0);
      }
      return SqlValue::Integer(0);
    }
  }
  const std::uint32_t text_flags = flags & (kValidFlagRfc8259 | kValidFlagJson5);
  if (text_flags == 0U) {
    return SqlValue::Integer(0);
  }
  auto text = SqlValueToInputJsonText(arguments[0]);
  if (!text.has_value()) {
    return SqlValue::Integer(0);
  }
  const auto parsed = ParseJson(*text, text_flags);
  return SqlValue::Integer(parsed.has_value() ? 1 : 0);
}

Result<SqlValue> JsonErrorPositionFunction(const ScalarFunctionContext& /*context*/,
                                           std::span<const SqlValue> arguments) {
  if (arguments.size() != 1U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_error_position()"));
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (arguments[0].type() == SqlValueType::Blob) {
    const ByteView blob = arguments[0].blob_value().value_or(ByteView{});
    if (IsSuperficialJsonb(blob)) {
      const auto decoded = DecodeJsonb(blob);
      if (decoded.has_value()) {
        return SqlValue::Integer(0);
      }
      return SqlValue::Integer(static_cast<std::int64_t>(decoded.error().error_position));
    }
  }
  auto text = SqlValueToInputJsonText(arguments[0]);
  if (!text.has_value()) {
    return SqlValue::Integer(1);
  }
  const auto parsed = ParseJson(*text, kParseDefault);
  if (parsed.has_value()) {
    return SqlValue::Integer(0);
  }
  return SqlValue::Integer(static_cast<std::int64_t>(parsed.error().error_position));
}

Result<SqlValue> JsonPrettyFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments.size() > 2U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_pretty()"));
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  std::string indent_storage{"    "};
  if (arguments.size() == 2U && arguments[1].type() != SqlValueType::Null) {
    const SqlValue as_text = CastValue(arguments[1].Clone(), CastTarget::Text);
    indent_storage.assign(as_text.text_value().value_or(Utf8View{}).bytes());
  }
  auto pretty =
      SerializeJsonPretty(*maybe_doc, maybe_doc->root, indent_storage, kJsonMaxOutputBytes);
  if (!pretty.has_value()) {
    return std::unexpected(std::move(pretty.error()));
  }
  // SQLite json_pretty() returns plain TEXT without JSON subtype 'J'.
  return SqlValue::Text(std::move(*pretty));
}

Result<SqlValue> JsonArrayFunction(const ScalarFunctionContext& /*context*/,
                                   std::span<const SqlValue> arguments) {
  std::string out;
  out.push_back('[');
  for (std::size_t i = 0U; i < arguments.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    auto elem = SqlValueToJsonText(arguments[i], kJsonMaxOutputBytes);
    if (!elem.has_value()) {
      return std::unexpected(std::move(elem.error()));
    }
    if (elem->size() > kJsonMaxOutputBytes.value() ||
        out.size() > kJsonMaxOutputBytes.value() - elem->size()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    out.append(*elem);
  }
  if (out.size() >= kJsonMaxOutputBytes.value()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  out.push_back(']');
  return MakeJsonTextValue(std::move(out));
}

Result<SqlValue> JsonObjectFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  if ((arguments.size() % 2U) != 0U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "json_object() requires an even number of arguments"));
  }
  std::string out;
  out.push_back('{');
  for (std::size_t i = 0U; i < arguments.size(); i += 2U) {
    if (arguments[i].type() != SqlValueType::Text) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "json_object() labels must be TEXT"));
    }
    if (i > 0U) {
      out.push_back(',');
    }
    AppendJsonEscapedString(out, arguments[i].text_value().value_or(Utf8View{}).bytes());
    out.push_back(':');
    auto val = SqlValueToJsonText(arguments[i + 1U], kJsonMaxOutputBytes);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    if (val->size() > kJsonMaxOutputBytes.value() ||
        out.size() > kJsonMaxOutputBytes.value() - val->size()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    out.append(*val);
  }
  if (out.size() >= kJsonMaxOutputBytes.value()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  out.push_back('}');
  return MakeJsonTextValue(std::move(out));
}

Result<SqlValue> JsonArrayLengthFunction(const ScalarFunctionContext& /*context*/,
                                         std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments.size() > 2U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_array_length()"));
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  const JsonDocument& doc = *maybe_doc;
  std::uint32_t target_id = doc.root;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[1]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    const auto found = EvaluateJsonPath(doc, *path);
    if (!found.has_value()) {
      return SqlValue{};
    }
    target_id = *found;
  }
  const JsonNode& node = doc.nodes[target_id];
  if (node.kind == JsonNodeKind::Array) {
    return SqlValue::Integer(static_cast<std::int64_t>(node.array_elements.size()));
  }
  return SqlValue::Integer(0);
}

Result<SqlValue> JsonTypeFunction(const ScalarFunctionContext& /*context*/,
                                  std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments.size() > 2U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_type()"));
  }
  if (arguments[0].type() == SqlValueType::Blob) {
    if (const auto blob = arguments[0].blob_value(); blob.has_value()) {
      if (arguments.size() == 1U) {
        if (auto fast = TryFastExtractJsonb(*blob, {}, JsonbFastExtractKind::TypeName);
            fast.has_value()) {
          return std::move(*fast);
        }
      } else if (arguments[1].type() == SqlValueType::Text) {
        std::array<FastJsonPathStep, kMaxFastJsonPathSteps> steps{};
        std::size_t step_count = 0U;
        if (const auto tv = arguments[1].text_value();
            tv.has_value() && TryParseFastJsonPath(tv->bytes(), steps, step_count, true)) {
          if (auto fast = TryFastExtractJsonb(
                  *blob, std::span<const FastJsonPathStep>{steps.data(), step_count},
                  JsonbFastExtractKind::TypeName);
              fast.has_value()) {
            return std::move(*fast);
          }
        }
      }
    }
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  const JsonDocument& doc = *maybe_doc;
  std::uint32_t target_id = doc.root;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[1]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    const auto found = EvaluateJsonPath(doc, *path);
    if (!found.has_value()) {
      return SqlValue{};
    }
    target_id = *found;
  }
  return SqlValue::Text(std::string{JsonTypeName(doc.nodes[target_id].kind)});
}

Result<SqlValue> JsonQuoteFunction(const ScalarFunctionContext& /*context*/,
                                   std::span<const SqlValue> arguments) {
  if (arguments.size() != 1U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_quote()"));
  }
  auto json_text = SqlValueToJsonText(arguments[0], kJsonMaxOutputBytes);
  if (!json_text.has_value()) {
    return std::unexpected(std::move(json_text.error()));
  }
  return MakeJsonTextValue(std::move(*json_text));
}

Result<SqlValue> JsonExtractFunction(const ScalarFunctionContext& /*context*/,
                                     std::span<const SqlValue> arguments) {
  if (arguments.size() < 2U) {
    return SqlValue{};
  }
  if (arguments.size() == 2U && arguments[1].type() == SqlValueType::Text) {
    if (arguments[0].type() == SqlValueType::Blob) {
      std::array<FastJsonPathStep, kMaxFastJsonPathSteps> steps{};
      std::size_t step_count = 0U;
      const auto blob = arguments[0].blob_value();
      const auto tv = arguments[1].text_value();
      if (blob.has_value() && tv.has_value() &&
          TryParseFastJsonPath(tv->bytes(), steps, step_count, true)) {
        if (auto fast = TryFastExtractJsonb(
                *blob, std::span<const FastJsonPathStep>{steps.data(), step_count},
                JsonbFastExtractKind::SqlScalar);
            fast.has_value()) {
          return std::move(*fast);
        }
      }
    } else if (arguments[0].type() == SqlValueType::Text) {
      if (auto fast = TryFastJsonExtractSinglePath(arguments[0], arguments[1]); fast.has_value()) {
        return std::move(*fast);
      }
    }
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  const JsonDocument& doc = *maybe_doc;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[1]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    const auto found = EvaluateJsonPath(doc, *path);
    if (!found.has_value()) {
      return SqlValue{};
    }
    return JsonNodeToSqlValue(doc, *found, kJsonMaxOutputBytes, true);
  }

  // Multi-path json_extract returns a JSON array; any NULL path causes SQL NULL.
  std::string out;
  out.push_back('[');
  for (std::size_t i = 1U; i < arguments.size(); ++i) {
    if (arguments[i].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[i]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    if (i > 1U) {
      out.push_back(',');
    }
    const auto found = EvaluateJsonPath(doc, *path);
    if (!found.has_value()) {
      out.append("null");
    } else {
      auto elem = SerializeJson(doc, *found, kJsonMaxOutputBytes);
      if (!elem.has_value()) {
        return std::unexpected(std::move(elem.error()));
      }
      if (elem->size() > kJsonMaxOutputBytes.value() ||
          out.size() > kJsonMaxOutputBytes.value() - elem->size()) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      out.append(*elem);
    }
  }
  if (out.size() >= kJsonMaxOutputBytes.value()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  out.push_back(']');
  return MakeJsonTextValue(std::move(out));
}

Result<SqlValue> JsonArrowFunction(const ScalarFunctionContext& /*context*/,
                                   std::span<const SqlValue> arguments) {
  return RunArrowOperator(arguments, false);
}

Result<SqlValue> JsonDoubleArrowFunction(const ScalarFunctionContext& /*context*/,
                                         std::span<const SqlValue> arguments) {
  return RunArrowOperator(arguments, true);
}

Result<SqlValue> JsonInsertFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::Insert, "json_insert", false);
}

Result<SqlValue> JsonReplaceFunction(const ScalarFunctionContext& /*context*/,
                                     std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::Replace, "json_replace", false);
}

Result<SqlValue> JsonSetFunction(const ScalarFunctionContext& /*context*/,
                                 std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::Set, "json_set", false);
}

Result<SqlValue> JsonArrayInsertFunction(const ScalarFunctionContext& /*context*/,
                                         std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::ArrayInsert, "json_array_insert", false);
}

Result<SqlValue> JsonRemoveFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  return RunRemoveFunction(arguments, false);
}

Result<SqlValue> JsonPatchFunction(const ScalarFunctionContext& /*context*/,
                                   std::span<const SqlValue> arguments) {
  return RunPatchFunction(arguments, "json_patch", false);
}

Result<SqlValue> JsonbFunction(const ScalarFunctionContext& /*context*/,
                               std::span<const SqlValue> arguments) {
  if (arguments.size() != 1U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to jsonb()"));
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (arguments[0].type() == SqlValueType::Blob) {
    const ByteView blob = arguments[0].blob_value().value_or(ByteView{});
    if (IsSuperficialJsonb(blob)) {
      return SqlValue::Blob(ByteBuffer::CopyOf(blob));
    }
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  return JsonNodeToJsonbValue(*maybe_doc, maybe_doc->root, kJsonMaxOutputBytes);
}

Result<SqlValue> JsonbArrayFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  std::string body;
  for (const SqlValue& arg : arguments) {
    auto elem = SqlValueToJsonb(arg, kJsonMaxOutputBytes);
    if (!elem.has_value()) {
      return std::unexpected(std::move(elem.error()));
    }
    const ByteView bytes = elem->view();
    if (bytes.size() > kJsonMaxOutputBytes.value() ||
        body.size() > kJsonMaxOutputBytes.value() - bytes.size()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    body.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  }
  auto wrapped = WrapJsonbContainer(body, false, kJsonMaxOutputBytes);
  if (!wrapped.has_value()) {
    return std::unexpected(std::move(wrapped.error()));
  }
  return SqlValue::Blob(std::move(*wrapped));
}

Result<SqlValue> JsonbObjectFunction(const ScalarFunctionContext& /*context*/,
                                     std::span<const SqlValue> arguments) {
  if ((arguments.size() % 2U) != 0U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "jsonb_object() requires an even number of arguments"));
  }
  std::string body;
  for (std::size_t i = 0U; i < arguments.size(); i += 2U) {
    if (arguments[i].type() != SqlValueType::Text) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "json_object() labels must be TEXT"));
    }
    auto key_bytes = EncodeJsonbStringElement(
        arguments[i].text_value().value_or(Utf8View{}).bytes(), kJsonMaxOutputBytes);
    if (!key_bytes.has_value()) {
      return std::unexpected(std::move(key_bytes.error()));
    }
    auto val_bytes = SqlValueToJsonb(arguments[i + 1U], kJsonMaxOutputBytes);
    if (!val_bytes.has_value()) {
      return std::unexpected(std::move(val_bytes.error()));
    }
    const ByteView val_view = val_bytes->view();
    if (key_bytes->size() > kJsonMaxOutputBytes.value() ||
        val_view.size() > kJsonMaxOutputBytes.value() - key_bytes->size() ||
        body.size() > kJsonMaxOutputBytes.value() - key_bytes->size() - val_view.size()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    body.append(*key_bytes);
    body.append(reinterpret_cast<const char*>(val_view.data()), val_view.size());
  }
  auto wrapped = WrapJsonbContainer(body, true, kJsonMaxOutputBytes);
  if (!wrapped.has_value()) {
    return std::unexpected(std::move(wrapped.error()));
  }
  return SqlValue::Blob(std::move(*wrapped));
}

Result<SqlValue> JsonbExtractFunction(const ScalarFunctionContext& /*context*/,
                                      std::span<const SqlValue> arguments) {
  if (arguments.size() < 2U) {
    return SqlValue{};
  }
  if (arguments.size() == 2U && arguments[1].type() == SqlValueType::Text) {
    if (arguments[0].type() == SqlValueType::Blob) {
      std::array<FastJsonPathStep, kMaxFastJsonPathSteps> steps{};
      std::size_t step_count = 0U;
      const auto blob = arguments[0].blob_value();
      const auto tv = arguments[1].text_value();
      if (blob.has_value() && tv.has_value() &&
          TryParseFastJsonPath(tv->bytes(), steps, step_count, true)) {
        if (auto fast = TryFastExtractJsonb(
                *blob, std::span<const FastJsonPathStep>{steps.data(), step_count},
                JsonbFastExtractKind::SqlScalar);
            fast.has_value()) {
          return std::move(*fast);
        }
      }
    } else if (arguments[0].type() == SqlValueType::Text) {
      if (auto fast = TryFastJsonExtractSinglePath(arguments[0], arguments[1]); fast.has_value()) {
        return std::move(*fast);
      }
    }
  }
  auto doc_opt = ParseInputDocument(arguments[0]);
  if (!doc_opt.has_value()) {
    return std::unexpected(std::move(doc_opt.error()));
  }
  const std::optional<JsonDocument>& maybe_doc = *doc_opt;
  if (!maybe_doc.has_value()) {
    return SqlValue{};
  }
  const JsonDocument& doc = *maybe_doc;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[1]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    const auto found = EvaluateJsonPath(doc, *path);
    if (!found.has_value()) {
      return SqlValue{};
    }
    return JsonNodeToJsonbExtractSqlValue(doc, *found, kJsonMaxOutputBytes);
  }

  std::string body;
  for (std::size_t i = 1U; i < arguments.size(); ++i) {
    if (arguments[i].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::string path_str = PathArgToString(arguments[i]);
    auto path = ParseJsonPath(path_str);
    if (!path.has_value()) {
      return std::unexpected(std::move(path.error()));
    }
    const auto found = EvaluateJsonPath(doc, *path);
    if (!found.has_value()) {
      if (body.size() >= kJsonMaxOutputBytes.value()) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      body.push_back(static_cast<char>(kJsonbNull));
    } else {
      auto elem = EncodeJsonb(doc, *found, kJsonMaxOutputBytes);
      if (!elem.has_value()) {
        return std::unexpected(std::move(elem.error()));
      }
      const ByteView view = elem->view();
      if (view.size() > kJsonMaxOutputBytes.value() ||
          body.size() > kJsonMaxOutputBytes.value() - view.size()) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      body.append(reinterpret_cast<const char*>(view.data()), view.size());
    }
  }
  auto wrapped = WrapJsonbContainer(body, false, kJsonMaxOutputBytes);
  if (!wrapped.has_value()) {
    return std::unexpected(std::move(wrapped.error()));
  }
  return SqlValue::Blob(std::move(*wrapped));
}

Result<SqlValue> JsonbInsertFunction(const ScalarFunctionContext& /*context*/,
                                     std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::Insert, "jsonb_insert", true);
}

Result<SqlValue> JsonbReplaceFunction(const ScalarFunctionContext& /*context*/,
                                      std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::Replace, "jsonb_replace", true);
}

Result<SqlValue> JsonbSetFunction(const ScalarFunctionContext& /*context*/,
                                  std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::Set, "jsonb_set", true);
}

Result<SqlValue> JsonbArrayInsertFunction(const ScalarFunctionContext& /*context*/,
                                          std::span<const SqlValue> arguments) {
  return RunMutationFunction(arguments, JsonMutationMode::ArrayInsert, "jsonb_array_insert", true);
}

Result<SqlValue> JsonbRemoveFunction(const ScalarFunctionContext& /*context*/,
                                     std::span<const SqlValue> arguments) {
  return RunRemoveFunction(arguments, true);
}

Result<SqlValue> JsonbPatchFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  return RunPatchFunction(arguments, "jsonb_patch", true);
}

Status StepJsonGroupArray(JsonGroupAggregateState& state, const AggregateFunctionContext& context,
                          std::span<const SqlValue> arguments) {
  if (state.error.has_value()) {
    return {};
  }
  if (arguments.size() != 1U) {
    state.error =
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_group_array()");
    return std::unexpected(*state.error);
  }
  const std::size_t limit = context.maximum_value_bytes().value();
  auto elem = SqlValueToJsonText(arguments[0], context.maximum_value_bytes());
  if (!elem.has_value()) {
    state.error = std::move(elem.error());
    return std::unexpected(*state.error);
  }
  const std::size_t extra = (state.has_entry ? 1U : 0U) + elem->size() + 2U;
  if (extra > limit || state.buffer.size() > limit - extra) {
    state.error = Error::Create(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  if (state.has_entry) {
    state.buffer.push_back(',');
  }
  state.buffer.append(*elem);
  state.has_entry = true;
  return {};
}

Status StepJsonGroupObject(JsonGroupAggregateState& state, const AggregateFunctionContext& context,
                           std::span<const SqlValue> arguments) {
  if (state.error.has_value()) {
    return {};
  }
  if (arguments.size() != 2U) {
    state.error =
        Error::Create(ErrorCode::Generic, "wrong number of arguments to json_group_object()");
    return std::unexpected(*state.error);
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return {};
  }
  const std::size_t limit = context.maximum_value_bytes().value();
  const SqlValue key_text = CastValue(arguments[0].Clone(), CastTarget::Text);
  std::string escaped_key;
  AppendJsonEscapedString(escaped_key, key_text.text_value().value_or(Utf8View{}).bytes());
  auto val = SqlValueToJsonText(arguments[1], context.maximum_value_bytes());
  if (!val.has_value()) {
    state.error = std::move(val.error());
    return std::unexpected(*state.error);
  }
  const std::size_t overhead = (state.has_entry ? 1U : 0U) + 3U;
  if (escaped_key.size() > limit || val->size() > limit - escaped_key.size() ||
      overhead > limit - escaped_key.size() - val->size() ||
      state.buffer.size() > limit - escaped_key.size() - val->size() - overhead) {
    state.error = Error::Create(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  if (state.has_entry) {
    state.buffer.push_back(',');
  }
  state.buffer.append(escaped_key);
  state.buffer.push_back(':');
  state.buffer.append(*val);
  state.has_entry = true;
  return {};
}

Result<SqlValue> ValueJsonGroupAggregate(const JsonGroupAggregateState& state, bool is_object) {
  if (state.error.has_value()) {
    return std::unexpected(*state.error);
  }
  std::string out;
  out.reserve(state.buffer.size() + 2U);
  out.push_back(is_object ? '{' : '[');
  out.append(state.buffer);
  out.push_back(is_object ? '}' : ']');
  return MakeJsonTextValue(std::move(out));
}

Status StepJsonbGroupArray(JsonGroupAggregateState& state, const AggregateFunctionContext& context,
                           std::span<const SqlValue> arguments) {
  if (state.error.has_value()) {
    return {};
  }
  if (arguments.size() != 1U) {
    state.error =
        Error::Create(ErrorCode::Generic, "wrong number of arguments to jsonb_group_array()");
    return std::unexpected(*state.error);
  }
  const std::size_t limit = context.maximum_value_bytes().value();
  auto elem = SqlValueToJsonb(arguments[0], context.maximum_value_bytes());
  if (!elem.has_value()) {
    state.error = std::move(elem.error());
    return std::unexpected(*state.error);
  }
  const ByteView view = elem->view();
  if (view.size() > limit || state.buffer.size() > limit - view.size()) {
    state.error = Error::Create(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  const std::size_t next_payload = state.buffer.size() + view.size();
  const std::size_t hdr_size = JsonbHeaderSize(next_payload);
  if (hdr_size > limit - next_payload) {
    state.error = Error::Create(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  state.buffer.append(reinterpret_cast<const char*>(view.data()), view.size());
  state.has_entry = true;
  return {};
}

Status StepJsonbGroupObject(JsonGroupAggregateState& state, const AggregateFunctionContext& context,
                            std::span<const SqlValue> arguments) {
  if (state.error.has_value()) {
    return {};
  }
  if (arguments.size() != 2U) {
    state.error =
        Error::Create(ErrorCode::Generic, "wrong number of arguments to jsonb_group_object()");
    return std::unexpected(*state.error);
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return {};
  }
  const std::size_t limit = context.maximum_value_bytes().value();
  const SqlValue key_text = CastValue(arguments[0].Clone(), CastTarget::Text);
  auto key_bytes = EncodeJsonbStringElement(key_text.text_value().value_or(Utf8View{}).bytes(),
                                            context.maximum_value_bytes());
  if (!key_bytes.has_value()) {
    state.error = std::move(key_bytes.error());
    return std::unexpected(*state.error);
  }
  auto val = SqlValueToJsonb(arguments[1], context.maximum_value_bytes());
  if (!val.has_value()) {
    state.error = std::move(val.error());
    return std::unexpected(*state.error);
  }
  const ByteView val_view = val->view();
  if (key_bytes->size() > limit || val_view.size() > limit - key_bytes->size() ||
      state.buffer.size() > limit - key_bytes->size() - val_view.size()) {
    state.error = Error::Create(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  const std::size_t next_payload = state.buffer.size() + key_bytes->size() + val_view.size();
  const std::size_t hdr_size = JsonbHeaderSize(next_payload);
  if (hdr_size > limit - next_payload) {
    state.error = Error::Create(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  state.buffer.append(*key_bytes);
  state.buffer.append(reinterpret_cast<const char*>(val_view.data()), val_view.size());
  state.has_entry = true;
  return {};
}

Result<SqlValue> ValueJsonbGroupAggregate(const JsonGroupAggregateState& state, bool is_object) {
  if (state.error.has_value()) {
    return std::unexpected(*state.error);
  }
  auto wrapped = WrapJsonbContainer(state.buffer, is_object, kJsonMaxOutputBytes);
  if (!wrapped.has_value()) {
    return std::unexpected(std::move(wrapped.error()));
  }
  return SqlValue::Blob(std::move(*wrapped));
}

}  // namespace modern_sqlite::json1
