#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "json1_internal.hpp"
#include "jsonb_codec.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::json1 {
namespace {

[[nodiscard]] Error JsonError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] constexpr bool IsAsciiHex(char c) noexcept { return IsAsciiHexDigit(c); }

[[nodiscard]] constexpr std::uint32_t HexValue(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return static_cast<std::uint32_t>(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return 10U + static_cast<std::uint32_t>(c - 'a');
  }
  return 10U + static_cast<std::uint32_t>(c - 'A');
}

[[nodiscard]] bool AsciiEqualNoCase(std::string_view a, std::string_view b) noexcept {
  return EqualAsciiCaseInsensitive(a, b);
}

[[nodiscard]] constexpr bool IsRfcSpace(unsigned char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

void AppendUtf8CodePoint(std::string& out, std::uint32_t cp) {
  if (cp <= 0x7FU) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0x10FFFFU) {
    out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out.append("\xEF\xBF\xBD");
  }
}

[[nodiscard]] bool IsJson5IdentStart(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$' || c >= 0x80U;
}

[[nodiscard]] bool IsJson5IdentPart(unsigned char c) noexcept {
  return IsJson5IdentStart(c) || (c >= '0' && c <= '9');
}

class JsonParser final {
 public:
  JsonParser(std::string_view input, bool allow_json5) noexcept
      : input_(input), allow_json5_(allow_json5) {}

  [[nodiscard]] std::expected<JsonDocument, JsonParseFailure> Parse() {
    struct ContainerFrame {
      std::uint32_t node_id = 0U;
      bool is_object = false;
      std::string pending_key{};
    };

    SkipWhitespace();
    if (pos_ >= input_.size()) {
      return FailAt(pos_, "malformed JSON");
    }

    std::vector<ContainerFrame> stack;
    bool have_root = false;

    const auto attach_child = [&](std::uint32_t child_id) {
      if (stack.empty()) {
        doc_.root = child_id;
        have_root = true;
        return;
      }
      ContainerFrame& parent = stack.back();
      if (parent.is_object) {
        doc_.nodes[parent.node_id].object_members.push_back(
            JsonObjectMember{.key = std::move(parent.pending_key), .value = child_id});
        parent.pending_key.clear();
      } else {
        doc_.nodes[parent.node_id].array_elements.push_back(child_id);
      }
    };

    while (true) {
      const std::size_t before_ws = pos_;
      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return FailAt(before_ws, "malformed JSON");
      }
      const char c = input_[pos_];
      if (c == '}' || c == ']' || c == ',') {
        return FailAt(before_ws, "malformed JSON");
      }
      if (c == '[' || c == '{') {
        if (stack.size() >= kJsonMaxDepth) {
          return FailAt(pos_, "JSON nesting depth exceeded");
        }
        const bool is_object = (c == '{');
        ++pos_;
        const std::uint32_t container_id = doc_.AddNode(JsonNode{
            .kind = is_object ? JsonNodeKind::Object : JsonNodeKind::Array,
        });
        attach_child(container_id);
        SkipWhitespace();
        const char close_ch = is_object ? '}' : ']';
        if (pos_ < input_.size() && input_[pos_] == close_ch) {
          ++pos_;
        } else {
          stack.push_back(ContainerFrame{.node_id = container_id, .is_object = is_object});
          if (is_object) {
            auto key = ParseObjectKey();
            if (!key.has_value()) {
              return std::unexpected(std::move(key.error()));
            }
            SkipWhitespace();
            if (pos_ >= input_.size() || input_[pos_] != ':') {
              return FailAt(pos_, "malformed JSON");
            }
            ++pos_;
            stack.back().pending_key = std::move(*key);
          }
          continue;
        }
      } else {
        auto scalar = ParseScalar();
        if (!scalar.has_value()) {
          return std::unexpected(std::move(scalar.error()));
        }
        attach_child(*scalar);
      }

      // Finished a value (scalar or empty container); advance enclosing containers.
      bool need_next_value = false;
      while (!stack.empty()) {
        SkipWhitespace();
        if (pos_ >= input_.size()) {
          return FailAt(pos_, "malformed JSON");
        }
        ContainerFrame& top = stack.back();
        const char close_ch = top.is_object ? '}' : ']';
        if (input_[pos_] == close_ch) {
          ++pos_;
          stack.pop_back();
          continue;
        }
        if (input_[pos_] != ',') {
          return FailAt(pos_, "malformed JSON");
        }
        ++pos_;
        SkipWhitespace();
        if (allow_json5_ && pos_ < input_.size() && input_[pos_] == close_ch) {
          ++pos_;
          stack.pop_back();
          continue;
        }
        if (top.is_object) {
          auto key = ParseObjectKey();
          if (!key.has_value()) {
            return std::unexpected(std::move(key.error()));
          }
          SkipWhitespace();
          if (pos_ >= input_.size() || input_[pos_] != ':') {
            return FailAt(pos_, "malformed JSON");
          }
          ++pos_;
          top.pending_key = std::move(*key);
        }
        need_next_value = true;
        break;
      }
      if (!need_next_value) {
        break;
      }
    }

    if (!have_root) {
      return FailAt(pos_, "malformed JSON");
    }
    SkipWhitespace();
    if (pos_ < input_.size()) {
      return FailAt(pos_, "malformed JSON");
    }
    return std::move(doc_);
  }

 private:
  [[nodiscard]] std::unexpected<JsonParseFailure> FailAt(std::size_t byte_pos,
                                                         std::string msg) const {
    const std::size_t clamped = std::min(byte_pos, input_.size());
    std::size_t chars = 0U;
    for (std::size_t i = 0U; i < clamped; ++i) {
      if ((static_cast<unsigned char>(input_[i]) & 0xC0U) != 0x80U) {
        ++chars;
      }
    }
    return std::unexpected(
        JsonParseFailure{.error_position = chars + 1U, .message = std::move(msg)});
  }

  [[nodiscard]] bool MatchUtf8WhitespaceAt(std::size_t& p) const noexcept {
    const auto b0 = static_cast<unsigned char>(input_[p]);
    if (IsRfcSpace(b0)) {
      ++p;
      return true;
    }
    if (!allow_json5_) {
      return false;
    }
    if (b0 == '\v' || b0 == '\f') {
      ++p;
      return true;
    }
    if (b0 == 0xC2U && p + 1U < input_.size() &&
        static_cast<unsigned char>(input_[p + 1U]) == 0xA0U) {
      p += 2U;
      return true;
    }
    if (p + 2U < input_.size()) {
      const auto b1 = static_cast<unsigned char>(input_[p + 1U]);
      const auto b2 = static_cast<unsigned char>(input_[p + 2U]);
      // BOM (EF BB BF), LS/PS (E2 80 A8 / A9), IDEOGRAPHIC SPACE (E3 80 80), OGHAM/EN/EM spaces.
      if ((b0 == 0xEFU && b1 == 0xBBU && b2 == 0xBFU) ||
          (b0 == 0xE2U && b1 == 0x80U &&
           (b2 == 0xA8U || b2 == 0xA9U || b2 == 0xAFU || (b2 >= 0x80U && b2 <= 0x8AU))) ||
          (b0 == 0xE3U && b1 == 0x80U && b2 == 0x80U) ||
          (b0 == 0xE1U && b1 == 0x9AU && b2 == 0x80U) ||
          (b0 == 0xE2U && b1 == 0x81U && b2 == 0x9FU)) {
        p += 3U;
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool IsUtf8WhitespaceAt(std::size_t p) const noexcept {
    std::size_t probe = p;
    return p < input_.size() && MatchUtf8WhitespaceAt(probe);
  }

  void SkipWhitespace() noexcept {
    while (pos_ < input_.size()) {
      if (MatchUtf8WhitespaceAt(pos_)) {
        continue;
      }
      if (allow_json5_ && input_[pos_] == '/' && pos_ + 1U < input_.size()) {
        if (input_[pos_ + 1U] == '/') {
          pos_ += 2U;
          while (pos_ < input_.size() && input_[pos_] != '\n' && input_[pos_] != '\r') {
            if (pos_ + 2U < input_.size() && static_cast<unsigned char>(input_[pos_]) == 0xE2U &&
                static_cast<unsigned char>(input_[pos_ + 1U]) == 0x80U &&
                (static_cast<unsigned char>(input_[pos_ + 2U]) == 0xA8U ||
                 static_cast<unsigned char>(input_[pos_ + 2U]) == 0xA9U)) {
              pos_ += 3U;
              break;
            }
            ++pos_;
          }
          continue;
        }
        if (input_[pos_ + 1U] == '*') {
          const std::size_t comment_start = pos_;
          pos_ += 2U;
          bool closed = false;
          while (pos_ + 1U < input_.size()) {
            if (input_[pos_] == '*' && input_[pos_ + 1U] == '/') {
              pos_ += 2U;
              closed = true;
              break;
            }
            ++pos_;
          }
          if (!closed) {
            // Rewind so the main parser reports the error at the unclosed comment start.
            pos_ = comment_start;
            return;
          }
          continue;
        }
      }
      break;
    }
  }

  [[nodiscard]] bool MatchKeyword(std::string_view kw) noexcept {
    if (kw.size() > input_.size() - pos_) {
      return false;
    }
    for (std::size_t i = 0U; i < kw.size(); ++i) {
      if (input_[pos_ + i] != kw[i]) {
        return false;
      }
    }
    pos_ += kw.size();
    return true;
  }

  [[nodiscard]] bool MatchKeywordNoCase(std::string_view kw) noexcept {
    if (kw.size() > input_.size() - pos_) {
      return false;
    }
    for (std::size_t i = 0U; i < kw.size(); ++i) {
      if (ToLowerAscii(input_[pos_ + i]) != ToLowerAscii(kw[i])) {
        return false;
      }
    }
    pos_ += kw.size();
    return true;
  }

  [[nodiscard]] std::expected<std::uint32_t, JsonParseFailure> ParseHexDigits(std::size_t count) {
    if (pos_ + count > input_.size()) {
      return FailAt(pos_, "malformed JSON");
    }
    std::uint32_t value = 0U;
    for (std::size_t i = 0U; i < count; ++i) {
      const char c = input_[pos_ + i];
      if (!IsAsciiHex(c)) {
        return FailAt(pos_ + i, "malformed JSON");
      }
      value = (value << 4U) | HexValue(c);
    }
    pos_ += count;
    return value;
  }

  [[nodiscard]] std::expected<std::string, JsonParseFailure> ParseQuotedString(char quote) {
    ++pos_;  // consume opening quote
    std::string out;
    while (pos_ < input_.size()) {
      const char ch = input_[pos_];
      if (ch == quote) {
        ++pos_;
        return out;
      }
      const auto uch = static_cast<unsigned char>(ch);
      if (uch < 0x20U && !allow_json5_) {
        return FailAt(pos_, "malformed JSON");
      }
      if (ch != '\\') {
        out.push_back(ch);
        ++pos_;
        continue;
      }
      ++pos_;  // consume '\'
      if (pos_ >= input_.size()) {
        return FailAt(pos_, "malformed JSON");
      }
      const char esc = input_[pos_];
      switch (esc) {
        case '"':
          out.push_back('"');
          ++pos_;
          break;
        case '\\':
          out.push_back('\\');
          ++pos_;
          break;
        case '/':
          out.push_back('/');
          ++pos_;
          break;
        case 'b':
          out.push_back('\b');
          ++pos_;
          break;
        case 'f':
          out.push_back('\f');
          ++pos_;
          break;
        case 'n':
          out.push_back('\n');
          ++pos_;
          break;
        case 'r':
          out.push_back('\r');
          ++pos_;
          break;
        case 't':
          out.push_back('\t');
          ++pos_;
          break;
        case 'u': {
          ++pos_;
          auto code = ParseHexDigits(4U);
          if (!code.has_value()) {
            return std::unexpected(std::move(code.error()));
          }
          std::uint32_t cp = *code;
          if (cp >= 0xD800U && cp <= 0xDBFFU && pos_ + 6U <= input_.size() &&
              input_[pos_] == '\\' && input_[pos_ + 1U] == 'u') {
            const std::size_t saved = pos_;
            pos_ += 2U;
            auto low = ParseHexDigits(4U);
            if (low.has_value() && *low >= 0xDC00U && *low <= 0xDFFFU) {
              cp = 0x10000U + (((cp - 0xD800U) << 10U) | (*low - 0xDC00U));
            } else {
              pos_ = saved;
            }
          }
          AppendUtf8CodePoint(out, cp);
          break;
        }
        default: {
          if (!allow_json5_) {
            return FailAt(pos_, "malformed JSON");
          }
          if (esc == '\'') {
            out.push_back('\'');
            ++pos_;
          } else if (esc == 'v') {
            out.push_back('\v');
            ++pos_;
          } else if (esc == '0') {
            if (pos_ + 1U < input_.size() && IsAsciiDigit(input_[pos_ + 1U])) {
              return FailAt(pos_, "malformed JSON");
            }
            out.push_back('\0');
            ++pos_;
          } else if (esc == 'x') {
            ++pos_;
            auto code = ParseHexDigits(2U);
            if (!code.has_value()) {
              return std::unexpected(std::move(code.error()));
            }
            AppendUtf8CodePoint(out, *code);
          } else if (esc == '\n') {
            ++pos_;
          } else if (esc == '\r') {
            ++pos_;
            if (pos_ < input_.size() && input_[pos_] == '\n') {
              ++pos_;
            }
          } else if (pos_ + 2U < input_.size() &&
                     static_cast<unsigned char>(input_[pos_]) == 0xE2U &&
                     static_cast<unsigned char>(input_[pos_ + 1U]) == 0x80U &&
                     (static_cast<unsigned char>(input_[pos_ + 2U]) == 0xA8U ||
                      static_cast<unsigned char>(input_[pos_ + 2U]) == 0xA9U)) {
            pos_ += 3U;
          } else {
            return FailAt(pos_, "malformed JSON");
          }
          break;
        }
      }
    }
    return FailAt(pos_, "malformed JSON");
  }

  [[nodiscard]] std::expected<std::string, JsonParseFailure> ParseObjectKey() {
    if (pos_ >= input_.size()) {
      return FailAt(pos_, "malformed JSON");
    }
    if (input_[pos_] == '"') {
      return ParseQuotedString('"');
    }
    if (!allow_json5_) {
      return FailAt(pos_, "malformed JSON");
    }
    if (input_[pos_] == '\'') {
      return ParseQuotedString('\'');
    }
    const std::size_t key_start = pos_;
    std::string key;
    bool first = true;
    while (pos_ < input_.size()) {
      if (IsUtf8WhitespaceAt(pos_)) {
        break;
      }
      const auto ch = static_cast<unsigned char>(input_[pos_]);
      if (ch == '\\' && pos_ + 1U < input_.size() && input_[pos_ + 1U] == 'u') {
        pos_ += 2U;
        auto code = ParseHexDigits(4U);
        if (!code.has_value()) {
          return std::unexpected(std::move(code.error()));
        }
        AppendUtf8CodePoint(key, *code);
        first = false;
        continue;
      }
      if (first ? IsJson5IdentStart(ch) : IsJson5IdentPart(ch)) {
        key.push_back(input_[pos_]);
        ++pos_;
        first = false;
        continue;
      }
      break;
    }
    if (key.empty() || AsciiEqualNoCase(key, "true") || AsciiEqualNoCase(key, "false") ||
        AsciiEqualNoCase(key, "null") || AsciiEqualNoCase(key, "infinity") ||
        AsciiEqualNoCase(key, "nan")) {
      return FailAt(key_start, "malformed JSON");
    }
    return key;
  }

  [[nodiscard]] std::expected<std::uint32_t, JsonParseFailure> ParseNumber() {
    const std::size_t start = pos_;
    bool negative = false;
    bool had_plus = false;
    if (input_[pos_] == '-') {
      negative = true;
      ++pos_;
    } else if (input_[pos_] == '+') {
      if (!allow_json5_) {
        return FailAt(pos_, "malformed JSON");
      }
      had_plus = true;
      ++pos_;
    }
    if (pos_ >= input_.size()) {
      return FailAt(pos_, "malformed JSON");
    }
    if (allow_json5_) {
      if (MatchKeywordNoCase("Infinity")) {
        JsonNode node;
        node.kind = JsonNodeKind::Real;
        node.real_value = negative ? -std::numeric_limits<double>::infinity()
                                   : std::numeric_limits<double>::infinity();
        node.text_value = negative ? "-9e999" : "9e999";
        return doc_.AddNode(std::move(node));
      }
      if (input_[pos_] == '0' && pos_ + 1U < input_.size() &&
          (input_[pos_ + 1U] == 'x' || input_[pos_ + 1U] == 'X')) {
        pos_ += 2U;
        const std::size_t hex_start = pos_;
        std::uint64_t mag = 0U;
        bool overflow = false;
        double approx = 0.0;
        while (pos_ < input_.size() && IsAsciiHex(input_[pos_])) {
          const std::uint32_t digit = HexValue(input_[pos_]);
          approx = (approx * 16.0) + static_cast<double>(digit);
          if (!overflow) {
            if (mag > (std::numeric_limits<std::uint64_t>::max() - digit) / 16U) {
              overflow = true;
            } else {
              mag = (mag << 4U) | digit;
            }
          }
          ++pos_;
        }
        if (pos_ == hex_start) {
          return FailAt(pos_, "malformed JSON");
        }
        JsonNode node;
        const std::uint64_t limit =
            negative ? (std::uint64_t{1} << 63U)
                     : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (!overflow && mag == 0U) {
          node.kind = JsonNodeKind::Integer;
          node.integer_value = 0;
          node.text_value = negative ? "-0" : "0";
        } else if (!overflow && mag <= limit) {
          node.kind = JsonNodeKind::Integer;
          if (negative && mag == (std::uint64_t{1} << 63U)) {
            node.integer_value = std::numeric_limits<std::int64_t>::min();
          } else {
            node.integer_value =
                negative ? -static_cast<std::int64_t>(mag) : static_cast<std::int64_t>(mag);
          }
          node.text_value = std::to_string(node.integer_value);
        } else if (!overflow) {
          node.kind = JsonNodeKind::Integer;
          node.integer_overflow = true;
          node.real_value = negative ? -approx : approx;
          node.text_value = (negative ? "-" : "") + std::to_string(mag);
        } else {
          node.kind = JsonNodeKind::Real;
          node.real_value = negative ? -approx : approx;
          node.text_value = std::isinf(node.real_value)
                                ? (negative ? "-9e999" : "9e999")
                                : internal::FormatSqliteReal(node.real_value);
        }
        return doc_.AddNode(std::move(node));
      }
    }

    const std::size_t digits_start = pos_;
    bool leading_dot = false;
    bool trailing_dot = false;
    bool is_real = false;

    if (input_[pos_] == '.') {
      if (!allow_json5_) {
        return FailAt(pos_, "malformed JSON");
      }
      leading_dot = true;
      is_real = true;
      ++pos_;
      const std::size_t frac_start = pos_;
      while (pos_ < input_.size() && IsAsciiDigit(input_[pos_])) {
        ++pos_;
      }
      if (pos_ == frac_start) {
        return FailAt(pos_, "malformed JSON");
      }
    } else {
      if (!IsAsciiDigit(input_[pos_])) {
        return FailAt(pos_, "malformed JSON");
      }
      if (input_[pos_] == '0') {
        ++pos_;
        if (pos_ < input_.size() && IsAsciiDigit(input_[pos_])) {
          return FailAt(pos_, "malformed JSON");
        }
      } else {
        while (pos_ < input_.size() && IsAsciiDigit(input_[pos_])) {
          ++pos_;
        }
      }
      if (pos_ < input_.size() && input_[pos_] == '.') {
        is_real = true;
        ++pos_;
        const std::size_t frac_start = pos_;
        while (pos_ < input_.size() && IsAsciiDigit(input_[pos_])) {
          ++pos_;
        }
        if (pos_ == frac_start) {
          if (!allow_json5_) {
            return FailAt(pos_, "malformed JSON");
          }
          trailing_dot = true;
        }
      }
    }

    const std::size_t before_exp = pos_;
    if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
      is_real = true;
      ++pos_;
      if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
        ++pos_;
      }
      const std::size_t exp_start = pos_;
      while (pos_ < input_.size() && IsAsciiDigit(input_[pos_])) {
        ++pos_;
      }
      if (pos_ == exp_start) {
        return FailAt(pos_, "malformed JSON");
      }
    }

    const std::string_view raw = input_.substr(start, pos_ - start);
    std::string canonical;
    if (!had_plus && !leading_dot && !trailing_dot) {
      canonical.assign(raw);
    } else {
      if (negative) {
        canonical.push_back('-');
      }
      if (leading_dot) {
        canonical.push_back('0');
      }
      canonical.append(input_.substr(digits_start, before_exp - digits_start));
      if (trailing_dot) {
        canonical.push_back('0');
      }
      canonical.append(input_.substr(before_exp, pos_ - before_exp));
    }

    JsonNode node;
    if (!is_real) {
      node.kind = JsonNodeKind::Integer;
      node.text_value = canonical;
      std::int64_t val = 0;
      const auto res = std::from_chars(canonical.data(), canonical.data() + canonical.size(), val);
      if (res.ec == std::errc{} && res.ptr == canonical.data() + canonical.size()) {
        node.integer_value = val;
        node.integer_overflow = false;
      } else {
        node.integer_overflow = true;
        node.real_value = internal::ParseSqliteReal(canonical);
      }
    } else {
      node.kind = JsonNodeKind::Real;
      node.text_value = canonical;
      node.real_value = internal::ParseSqliteReal(canonical);
    }
    return doc_.AddNode(std::move(node));
  }

  [[nodiscard]] std::expected<std::uint32_t, JsonParseFailure> ParseScalar() {
    if (pos_ >= input_.size()) {
      return FailAt(pos_, "malformed JSON");
    }
    const char c = input_[pos_];
    switch (c) {
      case '"': {
        auto str = ParseQuotedString('"');
        if (!str.has_value()) {
          return std::unexpected(std::move(str.error()));
        }
        return doc_.AddNode(JsonNode{.kind = JsonNodeKind::String, .text_value = std::move(*str)});
      }
      case '\'': {
        if (!allow_json5_) {
          return FailAt(pos_, "malformed JSON");
        }
        auto str = ParseQuotedString('\'');
        if (!str.has_value()) {
          return std::unexpected(std::move(str.error()));
        }
        return doc_.AddNode(JsonNode{.kind = JsonNodeKind::String, .text_value = std::move(*str)});
      }
      case 't':
        if (MatchKeyword("true")) {
          return doc_.AddNode(JsonNode{.kind = JsonNodeKind::True});
        }
        return FailAt(pos_, "malformed JSON");
      case 'f':
        if (MatchKeyword("false")) {
          return doc_.AddNode(JsonNode{.kind = JsonNodeKind::False});
        }
        return FailAt(pos_, "malformed JSON");
      case 'I':
      case 'i':
        if (allow_json5_ && MatchKeywordNoCase("Infinity")) {
          return doc_.AddNode(JsonNode{
              .kind = JsonNodeKind::Real,
              .real_value = std::numeric_limits<double>::infinity(),
              .text_value = "9e999",
          });
        }
        return FailAt(pos_, "malformed JSON");
      case 'N':
      case 'n':
        if (c == 'n' && MatchKeyword("null")) {
          return doc_.AddNode(JsonNode{.kind = JsonNodeKind::Null});
        }
        if (allow_json5_ && MatchKeywordNoCase("NaN")) {
          return doc_.AddNode(JsonNode{.kind = JsonNodeKind::Null});
        }
        return FailAt(pos_, "malformed JSON");
      default:
        if (c == '-' || c == '+' || c == '.' || IsAsciiDigit(c)) {
          return ParseNumber();
        }
        return FailAt(pos_, "malformed JSON");
    }
  }

  std::string_view input_;
  bool allow_json5_ = true;
  std::size_t pos_ = 0U;
  JsonDocument doc_{};
};

[[nodiscard]] Status SerializeNode(const JsonDocument& doc, std::uint32_t root_id,
                                   std::optional<std::string_view> indent, std::size_t start_depth,
                                   ByteCount max_bytes, std::string& out) {
  struct Frame {
    std::uint32_t node_id = 0U;
    std::size_t child_idx = 0U;
    std::size_t depth = 0U;
    bool opened = false;
  };
  const auto append_indent = [&](std::size_t levels) {
    if (!indent.has_value()) {
      return;
    }
    for (std::size_t d = 0U; d < levels; ++d) {
      out.append(*indent);
    }
  };

  std::vector<Frame> stack;
  stack.push_back(Frame{.node_id = root_id, .depth = start_depth});

  while (!stack.empty()) {
    if (out.size() > max_bytes.value()) {
      return std::unexpected(JsonError(ErrorCode::TooLarge, "string or blob too big"));
    }
    Frame& top = stack.back();
    if (top.depth > kJsonMaxDepth) {
      return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
    }
    const JsonNode& node = doc.nodes[top.node_id];
    if (node.kind == JsonNodeKind::Array) {
      const std::size_t count = node.array_elements.size();
      if (count == 0U) {
        out.append("[]");
        stack.pop_back();
        continue;
      }
      if (!top.opened) {
        out.push_back('[');
        if (indent.has_value()) {
          out.push_back('\n');
        }
        top.opened = true;
      }
      if (top.child_idx < count) {
        if (top.child_idx > 0U) {
          out.push_back(',');
          if (indent.has_value()) {
            out.push_back('\n');
          }
        }
        append_indent(top.depth + 1U);
        const std::uint32_t child = node.array_elements[top.child_idx++];
        const std::size_t child_depth = top.depth + 1U;
        stack.push_back(Frame{.node_id = child, .depth = child_depth});
        continue;
      }
      if (indent.has_value()) {
        out.push_back('\n');
        append_indent(top.depth);
      }
      out.push_back(']');
      stack.pop_back();
      continue;
    }
    if (node.kind == JsonNodeKind::Object) {
      const std::size_t count = node.object_members.size();
      if (count == 0U) {
        out.append("{}");
        stack.pop_back();
        continue;
      }
      if (!top.opened) {
        out.push_back('{');
        if (indent.has_value()) {
          out.push_back('\n');
        }
        top.opened = true;
      }
      if (top.child_idx < count) {
        if (top.child_idx > 0U) {
          out.push_back(',');
          if (indent.has_value()) {
            out.push_back('\n');
          }
        }
        append_indent(top.depth + 1U);
        const JsonObjectMember& member = node.object_members[top.child_idx++];
        AppendJsonEscapedString(out, member.key);
        out.push_back(':');
        if (indent.has_value()) {
          out.push_back(' ');
        }
        const std::size_t child_depth = top.depth + 1U;
        stack.push_back(Frame{.node_id = member.value, .depth = child_depth});
        continue;
      }
      if (indent.has_value()) {
        out.push_back('\n');
        append_indent(top.depth);
      }
      out.push_back('}');
      stack.pop_back();
      continue;
    }

    switch (node.kind) {
      case JsonNodeKind::Null:
        out.append("null");
        break;
      case JsonNodeKind::False:
        out.append("false");
        break;
      case JsonNodeKind::True:
        out.append("true");
        break;
      case JsonNodeKind::Integer:
        if (!node.text_value.empty()) {
          out.append(node.text_value);
        } else {
          out.append(std::to_string(node.integer_value));
        }
        break;
      case JsonNodeKind::Real:
        if (!node.text_value.empty()) {
          out.append(node.text_value);
        } else if (std::isnan(node.real_value)) {
          out.append("null");
        } else if (std::isinf(node.real_value)) {
          out.append(node.real_value > 0.0 ? "9.0e+999" : "-9.0e+999");
        } else {
          const double normalized = node.real_value == 0.0 ? 0.0 : node.real_value;
          out.append(internal::FormatSqliteReal(normalized));
        }
        break;
      case JsonNodeKind::String:
        AppendJsonEscapedString(out, node.text_value);
        break;
      case JsonNodeKind::Array:
      case JsonNodeKind::Object:
        break;
    }
    stack.pop_back();
  }
  if (out.size() > max_bytes.value()) {
    return std::unexpected(JsonError(ErrorCode::TooLarge, "string or blob too big"));
  }
  return {};
}

[[nodiscard]] Result<std::uint32_t> CloneSubtree(const JsonDocument& src, std::uint32_t src_root,
                                                 JsonDocument& dst, std::size_t start_depth) {
  struct CloneItem {
    std::uint32_t src_id = 0U;
    std::uint32_t dst_id = 0U;
    std::size_t depth = 0U;
  };
  const auto clone_shallow = [&](std::uint32_t sid) -> std::uint32_t {
    const JsonNode& s = src.nodes[sid];
    JsonNode copy;
    copy.kind = s.kind;
    copy.integer_value = s.integer_value;
    copy.integer_overflow = s.integer_overflow;
    copy.real_value = s.real_value;
    copy.text_value = s.text_value;
    return dst.AddNode(std::move(copy));
  };

  if (start_depth > kJsonMaxDepth) {
    return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
  }
  const std::uint32_t dst_root = clone_shallow(src_root);
  std::vector<CloneItem> stack;
  stack.push_back(CloneItem{.src_id = src_root, .dst_id = dst_root, .depth = start_depth});

  while (!stack.empty()) {
    const CloneItem item = stack.back();
    stack.pop_back();
    const JsonNode& s = src.nodes[item.src_id];
    if (s.kind == JsonNodeKind::Array) {
      if (item.depth + 1U > kJsonMaxDepth) {
        return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
      }
      std::vector<std::uint32_t> elems;
      elems.reserve(s.array_elements.size());
      for (const std::uint32_t child : s.array_elements) {
        const std::uint32_t c_dst = clone_shallow(child);
        elems.push_back(c_dst);
        if (src.nodes[child].kind == JsonNodeKind::Array ||
            src.nodes[child].kind == JsonNodeKind::Object) {
          stack.push_back(CloneItem{.src_id = child, .dst_id = c_dst, .depth = item.depth + 1U});
        }
      }
      dst.nodes[item.dst_id].array_elements = std::move(elems);
    } else if (s.kind == JsonNodeKind::Object) {
      if (item.depth + 1U > kJsonMaxDepth) {
        return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
      }
      std::vector<JsonObjectMember> members;
      members.reserve(s.object_members.size());
      for (const JsonObjectMember& member : s.object_members) {
        const std::uint32_t c_dst = clone_shallow(member.value);
        members.push_back(JsonObjectMember{.key = member.key, .value = c_dst});
        if (src.nodes[member.value].kind == JsonNodeKind::Array ||
            src.nodes[member.value].kind == JsonNodeKind::Object) {
          stack.push_back(
              CloneItem{.src_id = member.value, .dst_id = c_dst, .depth = item.depth + 1U});
        }
      }
      dst.nodes[item.dst_id].object_members = std::move(members);
    }
  }
  return dst_root;
}

[[nodiscard]] std::optional<std::size_t> ResolveArrayStep(const JsonNode& arr,
                                                          const JsonPathStep& step) noexcept {
  if (arr.kind != JsonNodeKind::Array) {
    return std::nullopt;
  }
  const std::size_t n = arr.array_elements.size();
  if (step.kind == JsonPathStepKind::ArrayIndex) {
    return step.index < n ? std::optional<std::size_t>{step.index} : std::nullopt;
  }
  if (step.kind == JsonPathStepKind::ArrayFromEnd) {
    return (step.index >= 1U && step.index <= n) ? std::optional<std::size_t>{n - step.index}
                                                 : std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

void AppendJsonEscapedString(std::string& out, std::string_view text) {
  static constexpr std::string_view kHex{"0123456789abcdef"};
  out.push_back('"');
  for (const char ch : text) {
    const auto u = static_cast<unsigned int>(static_cast<unsigned char>(ch));
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (u < 0x20U) {
          out.append("\\u00");
          out.push_back(kHex[(u >> 4U) & 0x0FU]);
          out.push_back(kHex[u & 0x0FU]);
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
}

void AppendJsonPathSegment(std::string& path, std::string_view key) {
  path.push_back('.');
  const bool simple = !key.empty() && IsAsciiAlpha(key[0]) &&
                      std::ranges::all_of(key, [](char c) noexcept { return IsAsciiAlnum(c); });
  if (simple) {
    path.append(key);
  } else {
    AppendJsonEscapedString(path, key);
  }
}

std::string_view JsonTypeName(JsonNodeKind kind) noexcept {
  switch (kind) {
    case JsonNodeKind::Null:
      return "null";
    case JsonNodeKind::False:
      return "false";
    case JsonNodeKind::True:
      return "true";
    case JsonNodeKind::Integer:
      return "integer";
    case JsonNodeKind::Real:
      return "real";
    case JsonNodeKind::String:
      return "text";
    case JsonNodeKind::Array:
      return "array";
    case JsonNodeKind::Object:
      return "object";
  }
  return "null";
}

std::expected<JsonDocument, JsonParseFailure> ParseJson(std::string_view input,
                                                        std::uint32_t flags) {
  if ((flags & (kParseAllowRfc8259 | kParseAllowJson5)) == 0U) {
    return std::unexpected(JsonParseFailure{.error_position = 1U, .message = "malformed JSON"});
  }
  const std::size_t nul_pos = input.find('\0');
  if (nul_pos != std::string_view::npos) {
    input = input.substr(0U, nul_pos);
  }
  const bool allow_json5 = (flags & kParseAllowJson5) != 0U;
  JsonParser parser{input, allow_json5};
  return parser.Parse();
}

Result<JsonPath> ParseJsonPath(std::string_view path_text) {
  const auto bad = [&]() {
    return std::unexpected(
        JsonError(ErrorCode::Generic, "bad JSON path: '" + std::string{path_text} + "'"));
  };
  if (path_text.empty() || path_text[0] != '$') {
    return bad();
  }
  JsonPath path;
  std::size_t pos = 1U;
  while (pos < path_text.size()) {
    const char c = path_text[pos];
    if (c == '.') {
      ++pos;
      if (pos >= path_text.size()) {
        return bad();
      }
      if (path_text[pos] == '"') {
        ++pos;
        std::string key;
        bool closed = false;
        while (pos < path_text.size()) {
          const char ch = path_text[pos];
          if (ch == '"') {
            ++pos;
            closed = true;
            break;
          }
          if (ch == '\\') {
            ++pos;
            if (pos >= path_text.size()) {
              return bad();
            }
            const char esc = path_text[pos];
            switch (esc) {
              case '"':
                key.push_back('"');
                ++pos;
                break;
              case '\\':
                key.push_back('\\');
                ++pos;
                break;
              case '/':
                key.push_back('/');
                ++pos;
                break;
              case 'b':
                key.push_back('\b');
                ++pos;
                break;
              case 'f':
                key.push_back('\f');
                ++pos;
                break;
              case 'n':
                key.push_back('\n');
                ++pos;
                break;
              case 'r':
                key.push_back('\r');
                ++pos;
                break;
              case 't':
                key.push_back('\t');
                ++pos;
                break;
              case '\'':
                key.push_back('\'');
                ++pos;
                break;
              case 'v':
                key.push_back('\v');
                ++pos;
                break;
              case '0':
                key.push_back('\0');
                ++pos;
                break;
              case 'x': {
                ++pos;
                if (pos + 2U > path_text.size() || !IsAsciiHex(path_text[pos]) ||
                    !IsAsciiHex(path_text[pos + 1U])) {
                  return bad();
                }
                const std::uint32_t cp =
                    (HexValue(path_text[pos]) << 4U) | HexValue(path_text[pos + 1U]);
                pos += 2U;
                AppendUtf8CodePoint(key, cp);
                break;
              }
              case 'u': {
                ++pos;
                if (pos + 4U > path_text.size()) {
                  return bad();
                }
                std::uint32_t cp = 0U;
                for (std::size_t i = 0U; i < 4U; ++i) {
                  if (!IsAsciiHex(path_text[pos + i])) {
                    return bad();
                  }
                  cp = (cp << 4U) | HexValue(path_text[pos + i]);
                }
                pos += 4U;
                if (cp >= 0xD800U && cp <= 0xDBFFU && pos + 6U <= path_text.size() &&
                    path_text[pos] == '\\' && path_text[pos + 1U] == 'u') {
                  std::uint32_t low = 0U;
                  bool ok = true;
                  for (std::size_t i = 0U; i < 4U; ++i) {
                    if (!IsAsciiHex(path_text[pos + 2U + i])) {
                      ok = false;
                      break;
                    }
                    low = (low << 4U) | HexValue(path_text[pos + 2U + i]);
                  }
                  if (ok && low >= 0xDC00U && low <= 0xDFFFU) {
                    cp = 0x10000U + (((cp - 0xD800U) << 10U) | (low - 0xDC00U));
                    pos += 6U;
                  }
                }
                AppendUtf8CodePoint(key, cp);
                break;
              }
              default:
                return bad();
            }
          } else {
            key.push_back(ch);
            ++pos;
          }
        }
        if (!closed) {
          return bad();
        }
        path.steps.push_back(
            JsonPathStep{.kind = JsonPathStepKind::ObjectKey, .key = std::move(key)});
      } else {
        const std::size_t key_start = pos;
        while (pos < path_text.size() && path_text[pos] != '.' && path_text[pos] != '[') {
          ++pos;
        }
        if (pos == key_start) {
          return bad();
        }
        path.steps.push_back(JsonPathStep{
            .kind = JsonPathStepKind::ObjectKey,
            .key = std::string{path_text.substr(key_start, pos - key_start)},
        });
      }
    } else if (c == '[') {
      ++pos;
      if (pos >= path_text.size()) {
        return bad();
      }
      if (path_text[pos] == '#') {
        ++pos;
        if (pos < path_text.size() && path_text[pos] == ']') {
          ++pos;
          path.steps.push_back(JsonPathStep{.kind = JsonPathStepKind::ArrayAppend});
          continue;
        }
        if (pos < path_text.size() && path_text[pos] == '-') {
          ++pos;
          const std::size_t num_start = pos;
          std::size_t offset = 0U;
          while (pos < path_text.size() && IsAsciiDigit(path_text[pos])) {
            const auto d = static_cast<std::size_t>(path_text[pos] - '0');
            if (offset > (std::numeric_limits<std::size_t>::max() - d) / 10U) {
              offset = std::numeric_limits<std::size_t>::max();
            } else {
              offset = (offset * 10U) + d;
            }
            ++pos;
          }
          if (pos == num_start || pos >= path_text.size() || path_text[pos] != ']') {
            return bad();
          }
          ++pos;
          path.steps.push_back(
              JsonPathStep{.kind = JsonPathStepKind::ArrayFromEnd, .index = offset});
          continue;
        }
        return bad();
      }
      const std::size_t num_start = pos;
      std::size_t idx = 0U;
      while (pos < path_text.size() && IsAsciiDigit(path_text[pos])) {
        const auto d = static_cast<std::size_t>(path_text[pos] - '0');
        if (idx > (std::numeric_limits<std::size_t>::max() - d) / 10U) {
          idx = std::numeric_limits<std::size_t>::max();
        } else {
          idx = (idx * 10U) + d;
        }
        ++pos;
      }
      if (pos == num_start || pos >= path_text.size() || path_text[pos] != ']') {
        return bad();
      }
      ++pos;
      path.steps.push_back(JsonPathStep{.kind = JsonPathStepKind::ArrayIndex, .index = idx});
    } else {
      return bad();
    }
  }
  return path;
}

Result<JsonPath> ParseArrowPath(const SqlValue& rhs) {
  switch (rhs.type()) {
    case SqlValueType::Null:
      return JsonPath{};
    case SqlValueType::Integer: {
      const std::int64_t v = rhs.integer_value().value_or(0);
      JsonPath path;
      if (v >= 0) {
        path.steps.push_back(JsonPathStep{
            .kind = JsonPathStepKind::ArrayIndex,
            .index = static_cast<std::size_t>(v),
        });
      } else {
        const std::uint64_t mag = static_cast<std::uint64_t>(-(v + 1)) + 1U;
        const std::size_t clamped =
            mag > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())
                ? std::numeric_limits<std::size_t>::max()
                : static_cast<std::size_t>(mag);
        path.steps.push_back(JsonPathStep{
            .kind = JsonPathStepKind::ArrayFromEnd,
            .index = clamped,
        });
      }
      return path;
    }
    case SqlValueType::Real: {
      const double d = rhs.real_value().value_or(0.0);
      JsonPath path;
      path.steps.push_back(JsonPathStep{
          .kind = JsonPathStepKind::ObjectKey,
          .key = internal::FormatSqliteReal(d == 0.0 ? 0.0 : d),
      });
      return path;
    }
    case SqlValueType::Text: {
      const std::string_view text = rhs.text_value().value_or(Utf8View{}).bytes();
      if (text.empty()) {
        return std::unexpected(JsonError(ErrorCode::Generic, "bad JSON path: ''"));
      }
      if (text[0] == '$') {
        return ParseJsonPath(text);
      }
      JsonPath path;
      path.steps.push_back(JsonPathStep{
          .kind = JsonPathStepKind::ObjectKey,
          .key = std::string{text},
      });
      return path;
    }
    case SqlValueType::Blob: {
      const ByteView blob = rhs.blob_value().value_or(ByteView{});
      const std::string_view text{reinterpret_cast<const char*>(blob.data()), blob.size()};
      if (text.empty()) {
        return std::unexpected(JsonError(ErrorCode::Generic, "bad JSON path: ''"));
      }
      if (text[0] == '$') {
        return ParseJsonPath(text);
      }
      JsonPath path;
      path.steps.push_back(JsonPathStep{
          .kind = JsonPathStepKind::ObjectKey,
          .key = std::string{text},
      });
      return path;
    }
  }
  return JsonPath{};
}

std::optional<std::uint32_t> EvaluateJsonPath(const JsonDocument& doc,
                                              const JsonPath& path) noexcept {
  if (doc.nodes.empty()) {
    return std::nullopt;
  }
  std::uint32_t cur = doc.root;
  for (const JsonPathStep& step : path.steps) {
    const JsonNode& node = doc.nodes[cur];
    switch (step.kind) {
      case JsonPathStepKind::ObjectKey: {
        if (node.kind != JsonNodeKind::Object) {
          return std::nullopt;
        }
        bool found = false;
        for (const JsonObjectMember& member : node.object_members) {
          if (member.key == step.key) {
            cur = member.value;
            found = true;
            break;
          }
        }
        if (!found) {
          return std::nullopt;
        }
        break;
      }
      case JsonPathStepKind::ArrayIndex:
      case JsonPathStepKind::ArrayFromEnd: {
        const auto pos = ResolveArrayStep(node, step);
        if (!pos.has_value()) {
          return std::nullopt;
        }
        cur = node.array_elements[*pos];
        break;
      }
      case JsonPathStepKind::ArrayAppend:
        return std::nullopt;
    }
  }
  return cur;
}

Result<std::string> SerializeJson(const JsonDocument& doc, std::uint32_t node_id,
                                  ByteCount max_bytes) {
  std::string out;
  if (auto st = SerializeNode(doc, node_id, std::nullopt, 0U, max_bytes, out); !st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  return out;
}

Result<std::string> SerializeJsonPretty(const JsonDocument& doc, std::uint32_t node_id,
                                        std::string_view indent, ByteCount max_bytes) {
  std::string out;
  if (auto st = SerializeNode(doc, node_id, indent, 0U, max_bytes, out); !st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  return out;
}

Result<std::uint32_t> SqlValueToJsonNode(JsonDocument& doc, const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return doc.AddNode(JsonNode{.kind = JsonNodeKind::Null});
    case SqlValueType::Integer: {
      const std::int64_t v = value.integer_value().value_or(0);
      return doc.AddNode(JsonNode{
          .kind = JsonNodeKind::Integer,
          .integer_value = v,
          .text_value = std::to_string(v),
      });
    }
    case SqlValueType::Real: {
      const double d = value.real_value().value_or(0.0);
      if (std::isnan(d)) {
        return doc.AddNode(JsonNode{.kind = JsonNodeKind::Null});
      }
      if (std::isinf(d)) {
        return doc.AddNode(JsonNode{
            .kind = JsonNodeKind::Real,
            .real_value = d,
            .text_value = d > 0.0 ? "9.0e+999" : "-9.0e+999",
        });
      }
      const double normalized = d == 0.0 ? 0.0 : d;
      return doc.AddNode(JsonNode{
          .kind = JsonNodeKind::Real,
          .real_value = normalized,
          .text_value = internal::FormatSqliteReal(normalized),
      });
    }
    case SqlValueType::Text: {
      const std::string_view text = value.text_value().value_or(Utf8View{}).bytes();
      if (value.subtype() == kJsonSqlValueSubtype) {
        auto parsed = ParseJson(text, kParseDefault);
        if (parsed.has_value()) {
          return CloneSubtree(*parsed, parsed->root, doc, 0U);
        }
      }
      return doc.AddNode(JsonNode{.kind = JsonNodeKind::String, .text_value = std::string{text}});
    }
    case SqlValueType::Blob: {
      const ByteView blob = value.blob_value().value_or(ByteView{});
      if (!IsSuperficialJsonb(blob)) {
        return std::unexpected(JsonError(ErrorCode::Generic, "JSON cannot hold BLOB values"));
      }
      auto decoded = DecodeJsonb(blob);
      if (!decoded.has_value()) {
        return std::unexpected(JsonError(ErrorCode::Generic, std::move(decoded.error().message)));
      }
      return CloneSubtree(*decoded, decoded->root, doc, 0U);
    }
  }
  return doc.AddNode(JsonNode{.kind = JsonNodeKind::Null});
}

Result<SqlValue> JsonNodeToSqlValue(const JsonDocument& doc, std::uint32_t node_id,
                                    ByteCount max_bytes, bool stamp_subtype) {
  const JsonNode& node = doc.nodes[node_id];
  switch (node.kind) {
    case JsonNodeKind::Null:
      return SqlValue{};
    case JsonNodeKind::False:
      return SqlValue::Integer(0);
    case JsonNodeKind::True:
      return SqlValue::Integer(1);
    case JsonNodeKind::Integer:
      if (node.integer_overflow) {
        return SqlValue::Real(node.real_value);
      }
      return SqlValue::Integer(node.integer_value);
    case JsonNodeKind::Real:
      return SqlValue::Real(node.real_value);
    case JsonNodeKind::String:
      if (node.text_value.size() > max_bytes.value()) {
        return std::unexpected(JsonError(ErrorCode::TooLarge, "string or blob too big"));
      }
      return SqlValue::Text(node.text_value);
    case JsonNodeKind::Array:
    case JsonNodeKind::Object: {
      auto serialized = SerializeJson(doc, node_id, max_bytes);
      if (!serialized.has_value()) {
        return std::unexpected(std::move(serialized.error()));
      }
      return stamp_subtype ? MakeJsonTextValue(std::move(*serialized))
                           : SqlValue::Text(std::move(*serialized));
    }
  }
  return SqlValue{};
}

Result<SqlValue> JsonNodeToJsonTextValue(const JsonDocument& doc, std::uint32_t node_id,
                                         ByteCount max_bytes) {
  auto serialized = SerializeJson(doc, node_id, max_bytes);
  if (!serialized.has_value()) {
    return std::unexpected(std::move(serialized.error()));
  }
  return MakeJsonTextValue(std::move(*serialized));
}

Result<std::string> SqlValueToJsonText(const SqlValue& value, ByteCount max_bytes) {
  switch (value.type()) {
    case SqlValueType::Null:
      return std::string{"null"};
    case SqlValueType::Integer:
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::Real: {
      const double d = value.real_value().value_or(0.0);
      if (std::isnan(d)) {
        return std::string{"null"};
      }
      if (std::isinf(d)) {
        return std::string{d > 0.0 ? "9.0e+999" : "-9.0e+999"};
      }
      return internal::FormatSqliteReal(d == 0.0 ? 0.0 : d);
    }
    case SqlValueType::Text: {
      const std::string_view text = value.text_value().value_or(Utf8View{}).bytes();
      if (value.subtype() == kJsonSqlValueSubtype) {
        if (text.size() > max_bytes.value()) {
          return std::unexpected(JsonError(ErrorCode::TooLarge, "string or blob too big"));
        }
        return std::string{text};
      }
      std::string out;
      out.reserve(text.size() + 2U);
      AppendJsonEscapedString(out, text);
      if (out.size() > max_bytes.value()) {
        return std::unexpected(JsonError(ErrorCode::TooLarge, "string or blob too big"));
      }
      return out;
    }
    case SqlValueType::Blob: {
      const ByteView blob = value.blob_value().value_or(ByteView{});
      if (!IsSuperficialJsonb(blob)) {
        return std::unexpected(JsonError(ErrorCode::Generic, "JSON cannot hold BLOB values"));
      }
      auto decoded = DecodeJsonb(blob);
      if (!decoded.has_value()) {
        return std::unexpected(JsonError(ErrorCode::Generic, std::move(decoded.error().message)));
      }
      return SerializeJson(*decoded, decoded->root, max_bytes);
    }
  }
  return std::string{"null"};
}

Result<std::string> SqlValueToInputJsonText(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return std::string{};
    case SqlValueType::Integer:
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::Real: {
      const double d = value.real_value().value_or(0.0);
      if (std::isnan(d)) {
        return std::string{"null"};
      }
      if (std::isinf(d)) {
        return std::string{d > 0.0 ? "9e999" : "-9e999"};
      }
      return internal::FormatSqliteReal(d == 0.0 ? 0.0 : d);
    }
    case SqlValueType::Text:
      return std::string{value.text_value().value_or(Utf8View{}).bytes()};
    case SqlValueType::Blob: {
      const ByteView blob = value.blob_value().value_or(ByteView{});
      return std::string{reinterpret_cast<const char*>(blob.data()), blob.size()};
    }
  }
  return std::string{};
}

Status ApplyJsonMutation(JsonDocument& doc, const JsonPath& path, const SqlValue& value,
                         JsonMutationMode mode) {
  if (value.type() == SqlValueType::Blob &&
      !IsSuperficialJsonb(value.blob_value().value_or(ByteView{}))) {
    return std::unexpected(JsonError(ErrorCode::Generic, "JSON cannot hold BLOB values"));
  }
  if (path.steps.empty()) {
    if (mode == JsonMutationMode::Insert || mode == JsonMutationMode::ArrayInsert) {
      return {};
    }
    auto replacement = SqlValueToJsonNode(doc, value);
    if (!replacement.has_value()) {
      return std::unexpected(std::move(replacement.error()));
    }
    doc.root = *replacement;
    return {};
  }
  if (mode == JsonMutationMode::ArrayInsert &&
      path.steps.back().kind == JsonPathStepKind::ObjectKey) {
    return std::unexpected(JsonError(ErrorCode::Generic, "not an array element"));
  }

  const bool auto_create = mode != JsonMutationMode::Replace;
  const auto can_auto_create_suffix = [&](std::size_t from_idx) noexcept -> bool {
    for (std::size_t j = from_idx; j < path.steps.size(); ++j) {
      const JsonPathStep& s = path.steps[j];
      if (s.kind == JsonPathStepKind::ArrayIndex && s.index != 0U) {
        return false;
      }
      if (s.kind == JsonPathStepKind::ArrayFromEnd && s.index != 0U) {
        return false;
      }
    }
    return true;
  };
  std::uint32_t parent_id = doc.root;
  for (std::size_t i = 0U; i + 1U < path.steps.size(); ++i) {
    const JsonPathStep& step = path.steps[i];
    const JsonNodeKind next_container_kind = path.steps[i + 1U].kind == JsonPathStepKind::ObjectKey
                                                 ? JsonNodeKind::Object
                                                 : JsonNodeKind::Array;
    const JsonNodeKind cur_kind = doc.nodes[parent_id].kind;
    if (step.kind == JsonPathStepKind::ObjectKey) {
      if (cur_kind != JsonNodeKind::Object) {
        return {};
      }
      std::optional<std::uint32_t> found_child;
      for (const JsonObjectMember& member : doc.nodes[parent_id].object_members) {
        if (member.key == step.key) {
          found_child = member.value;
          break;
        }
      }
      if (found_child.has_value()) {
        parent_id = *found_child;
      } else if (auto_create && can_auto_create_suffix(i + 1U)) {
        if (i + 2U >= kJsonMaxDepth) {
          return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
        }
        const std::uint32_t created = doc.AddNode(JsonNode{.kind = next_container_kind});
        doc.nodes[parent_id].object_members.push_back(
            JsonObjectMember{.key = step.key, .value = created});
        parent_id = created;
      } else {
        return {};
      }
    } else {
      if (cur_kind != JsonNodeKind::Array) {
        return {};
      }
      const std::size_t n = doc.nodes[parent_id].array_elements.size();
      const bool is_append = (step.kind == JsonPathStepKind::ArrayAppend) ||
                             (step.kind == JsonPathStepKind::ArrayIndex && step.index == n) ||
                             (step.kind == JsonPathStepKind::ArrayFromEnd && step.index == 0U);
      if (is_append) {
        if (!auto_create || !can_auto_create_suffix(i + 1U)) {
          return {};
        }
        if (i + 2U >= kJsonMaxDepth) {
          return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
        }
        const std::uint32_t created = doc.AddNode(JsonNode{.kind = next_container_kind});
        doc.nodes[parent_id].array_elements.push_back(created);
        parent_id = created;
      } else {
        const auto pos = ResolveArrayStep(doc.nodes[parent_id], step);
        if (!pos.has_value()) {
          return {};
        }
        parent_id = doc.nodes[parent_id].array_elements[*pos];
      }
    }
  }

  const JsonPathStep& leaf = path.steps.back();
  const JsonNodeKind parent_kind = doc.nodes[parent_id].kind;
  if (leaf.kind == JsonPathStepKind::ObjectKey) {
    if (parent_kind != JsonNodeKind::Object) {
      return {};
    }
    std::optional<std::size_t> existing;
    const auto& members = doc.nodes[parent_id].object_members;
    for (std::size_t i = 0U; i < members.size(); ++i) {
      if (members[i].key == leaf.key) {
        existing = i;
        break;
      }
    }
    if (existing.has_value()) {
      if (mode == JsonMutationMode::Insert) {
        return {};
      }
      auto new_node = SqlValueToJsonNode(doc, value);
      if (!new_node.has_value()) {
        return std::unexpected(std::move(new_node.error()));
      }
      doc.nodes[parent_id].object_members[*existing].value = *new_node;
    } else {
      if (mode == JsonMutationMode::Replace) {
        return {};
      }
      auto new_node = SqlValueToJsonNode(doc, value);
      if (!new_node.has_value()) {
        return std::unexpected(std::move(new_node.error()));
      }
      doc.nodes[parent_id].object_members.push_back(
          JsonObjectMember{.key = leaf.key, .value = *new_node});
    }
    return {};
  }

  if (parent_kind != JsonNodeKind::Array) {
    return {};
  }
  const std::size_t n = doc.nodes[parent_id].array_elements.size();
  const bool is_append = (leaf.kind == JsonPathStepKind::ArrayAppend) ||
                         (leaf.kind == JsonPathStepKind::ArrayIndex && leaf.index == n) ||
                         (leaf.kind == JsonPathStepKind::ArrayFromEnd && leaf.index == 0U);
  if (is_append) {
    if (mode == JsonMutationMode::Replace) {
      return {};
    }
    auto new_node = SqlValueToJsonNode(doc, value);
    if (!new_node.has_value()) {
      return std::unexpected(std::move(new_node.error()));
    }
    doc.nodes[parent_id].array_elements.push_back(*new_node);
    return {};
  }

  const auto pos = ResolveArrayStep(doc.nodes[parent_id], leaf);
  if (!pos.has_value()) {
    return {};
  }
  if (mode == JsonMutationMode::Insert) {
    return {};
  }
  auto new_node = SqlValueToJsonNode(doc, value);
  if (!new_node.has_value()) {
    return std::unexpected(std::move(new_node.error()));
  }
  auto& elements = doc.nodes[parent_id].array_elements;
  if (mode == JsonMutationMode::ArrayInsert) {
    elements.insert(elements.begin() + static_cast<std::ptrdiff_t>(*pos), *new_node);
  } else {
    elements[*pos] = *new_node;
  }
  return {};
}

bool ApplyJsonRemove(JsonDocument& doc, const JsonPath& path) {
  if (path.steps.empty()) {
    return true;  // removed entire root document -> caller returns NULL
  }
  std::uint32_t parent_id = doc.root;
  for (std::size_t i = 0U; i + 1U < path.steps.size(); ++i) {
    const JsonPathStep& step = path.steps[i];
    const JsonNode& node = doc.nodes[parent_id];
    if (step.kind == JsonPathStepKind::ObjectKey) {
      if (node.kind != JsonNodeKind::Object) {
        return false;
      }
      bool found = false;
      for (const JsonObjectMember& member : node.object_members) {
        if (member.key == step.key) {
          parent_id = member.value;
          found = true;
          break;
        }
      }
      if (!found) {
        return false;
      }
    } else if (step.kind == JsonPathStepKind::ArrayIndex ||
               step.kind == JsonPathStepKind::ArrayFromEnd) {
      const auto pos = ResolveArrayStep(node, step);
      if (!pos.has_value()) {
        return false;
      }
      parent_id = node.array_elements[*pos];
    } else {
      return false;
    }
  }

  const JsonPathStep& leaf = path.steps.back();
  JsonNode& parent = doc.nodes[parent_id];
  if (leaf.kind == JsonPathStepKind::ObjectKey && parent.kind == JsonNodeKind::Object) {
    for (auto it = parent.object_members.begin(); it != parent.object_members.end(); ++it) {
      if (it->key == leaf.key) {
        parent.object_members.erase(it);
        break;
      }
    }
  } else if ((leaf.kind == JsonPathStepKind::ArrayIndex ||
              leaf.kind == JsonPathStepKind::ArrayFromEnd) &&
             parent.kind == JsonNodeKind::Array) {
    const auto pos = ResolveArrayStep(parent, leaf);
    if (pos.has_value()) {
      parent.array_elements.erase(parent.array_elements.begin() +
                                  static_cast<std::ptrdiff_t>(*pos));
    }
  }
  return false;
}

Result<std::uint32_t> ApplyJsonPatch(JsonDocument& target_doc, std::uint32_t root_target_id,
                                     const JsonDocument& patch_doc, std::uint32_t root_patch_id,
                                     std::size_t start_depth) {
  if (start_depth > kJsonMaxDepth) {
    return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
  }
  if (patch_doc.nodes[root_patch_id].kind != JsonNodeKind::Object) {
    return CloneSubtree(patch_doc, root_patch_id, target_doc, start_depth);
  }
  std::uint32_t result_root = root_target_id;
  if (target_doc.nodes[result_root].kind != JsonNodeKind::Object) {
    result_root = target_doc.AddNode(JsonNode{.kind = JsonNodeKind::Object});
  }

  struct PatchTask {
    std::uint32_t target_obj = 0U;
    std::uint32_t patch_obj = 0U;
    std::size_t depth = 0U;
  };
  std::vector<PatchTask> stack;
  stack.push_back(
      PatchTask{.target_obj = result_root, .patch_obj = root_patch_id, .depth = start_depth});

  while (!stack.empty()) {
    const PatchTask task = stack.back();
    stack.pop_back();
    if (task.depth > kJsonMaxDepth) {
      return std::unexpected(JsonError(ErrorCode::Generic, "JSON nesting depth exceeded"));
    }
    const JsonNode& patch_node = patch_doc.nodes[task.patch_obj];
    std::vector<PatchTask> child_tasks;
    for (const JsonObjectMember& member : patch_node.object_members) {
      const JsonNode& patch_val = patch_doc.nodes[member.value];
      if (patch_val.kind == JsonNodeKind::Null) {
        auto& target_members = target_doc.nodes[task.target_obj].object_members;
        for (auto it = target_members.begin(); it != target_members.end(); ++it) {
          if (it->key == member.key) {
            target_members.erase(it);
            break;
          }
        }
        continue;
      }
      std::optional<std::size_t> existing;
      {
        const auto& target_members = target_doc.nodes[task.target_obj].object_members;
        for (std::size_t i = 0U; i < target_members.size(); ++i) {
          if (target_members[i].key == member.key) {
            existing = i;
            break;
          }
        }
      }
      if (patch_val.kind == JsonNodeKind::Object) {
        std::uint32_t child_obj = 0U;
        if (existing.has_value()) {
          child_obj = target_doc.nodes[task.target_obj].object_members[*existing].value;
          if (target_doc.nodes[child_obj].kind != JsonNodeKind::Object) {
            child_obj = target_doc.AddNode(JsonNode{.kind = JsonNodeKind::Object});
            target_doc.nodes[task.target_obj].object_members[*existing].value = child_obj;
          }
        } else {
          child_obj = target_doc.AddNode(JsonNode{.kind = JsonNodeKind::Object});
          target_doc.nodes[task.target_obj].object_members.push_back(
              JsonObjectMember{.key = member.key, .value = child_obj});
        }
        child_tasks.push_back(PatchTask{
            .target_obj = child_obj,
            .patch_obj = member.value,
            .depth = task.depth + 1U,
        });
      } else {
        auto cloned = CloneSubtree(patch_doc, member.value, target_doc, task.depth + 1U);
        if (!cloned.has_value()) {
          return std::unexpected(std::move(cloned.error()));
        }
        if (existing.has_value()) {
          target_doc.nodes[task.target_obj].object_members[*existing].value = *cloned;
        } else {
          target_doc.nodes[task.target_obj].object_members.push_back(
              JsonObjectMember{.key = member.key, .value = *cloned});
        }
      }
    }
    // Push child tasks in reverse so popping preserves exact forward document order.
    for (std::size_t idx = child_tasks.size(); idx > 0U; --idx) {
      stack.push_back(child_tasks[idx - 1U]);
    }
  }
  return result_root;
}

}  // namespace modern_sqlite::json1
