#include "jsonb_codec.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::json1 {
namespace {

constexpr unsigned int kSizeCode1Byte = 12U;
constexpr unsigned int kSizeCode2Byte = 13U;
constexpr unsigned int kSizeCode4Byte = 14U;
constexpr unsigned int kSizeCode8Byte = 15U;

struct JsonbHeader {
  std::uint8_t type = 0U;
  std::size_t header_size = 0U;
  std::size_t payload_size = 0U;
};

[[nodiscard]] Error JsonbError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] constexpr std::byte MakeHeaderByte(unsigned int size_code,
                                                 std::uint8_t type) noexcept {
  const unsigned int raw = (size_code << 4U) | static_cast<unsigned int>(type);
  return std::byte{static_cast<std::uint8_t>(raw)};
}

[[nodiscard]] std::expected<JsonbHeader, std::size_t> ParseJsonbHeader(
    ByteView bytes, std::size_t offset) noexcept {
  if (offset >= bytes.size()) {
    return std::unexpected(offset + 1U);
  }
  const auto first = std::to_integer<unsigned int>(bytes[offset]);
  const auto type = static_cast<std::uint8_t>(first & 0x0FU);
  const unsigned int size_code = (first >> 4U) & 0x0FU;
  if (type > kJsonbObject) {
    return std::unexpected(offset + 1U);
  }
  const std::size_t remaining = bytes.size() - offset;
  std::size_t header_size = 1U;
  std::uint64_t payload = 0U;
  if (size_code <= 11U) {
    payload = size_code;
  } else if (size_code == kSizeCode1Byte) {
    header_size = 2U;
    if (remaining < header_size) {
      return std::unexpected(offset + 1U);
    }
    payload = std::to_integer<std::uint8_t>(bytes[offset + 1U]);
  } else if (size_code == kSizeCode2Byte) {
    header_size = 3U;
    if (remaining < header_size) {
      return std::unexpected(offset + 1U);
    }
    payload =
        (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[offset + 1U])) << 8U) |
        static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[offset + 2U]));
  } else if (size_code == kSizeCode4Byte) {
    header_size = 5U;
    if (remaining < header_size) {
      return std::unexpected(offset + 1U);
    }
    for (std::size_t i = 0U; i < 4U; ++i) {
      payload = (payload << 8U) |
                static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[offset + 1U + i]));
    }
  } else {
    header_size = 9U;
    if (remaining < header_size) {
      return std::unexpected(offset + 1U);
    }
    for (std::size_t i = 0U; i < 8U; ++i) {
      payload = (payload << 8U) |
                static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[offset + 1U + i]));
    }
  }
  if (payload > remaining - header_size) {
    return std::unexpected(offset + 1U);
  }
  if (type <= kJsonbFalse && payload != 0U) {
    return std::unexpected(offset + 1U);
  }
  return JsonbHeader{
      .type = type,
      .header_size = header_size,
      .payload_size = static_cast<std::size_t>(payload),
  };
}

[[nodiscard]] constexpr bool IsAsciiDigit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

[[nodiscard]] constexpr bool IsAsciiHex(char ch) noexcept {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

[[nodiscard]] constexpr std::uint32_t HexValue(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint32_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<std::uint32_t>(ch - 'a' + 10);
  }
  return static_cast<std::uint32_t>(ch - 'A' + 10);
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
  } else {
    out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

[[nodiscard]] std::expected<std::string, std::size_t> DecodeJsonbEscapedText(
    std::string_view payload, std::size_t payload_offset, bool allow_json5) {
  std::string out;
  out.reserve(payload.size());
  std::size_t pos = 0U;
  while (pos < payload.size()) {
    const char ch = payload[pos];
    const auto uch = static_cast<unsigned char>(ch);
    if (!allow_json5 && (ch == '"' || uch < 0x20U)) {
      return std::unexpected(payload_offset + pos + 1U);
    }
    if (ch != '\\') {
      out.push_back(ch);
      ++pos;
      continue;
    }
    ++pos;
    if (pos >= payload.size()) {
      return std::unexpected(payload_offset + pos + 1U);
    }
    const char esc = payload[pos];
    switch (esc) {
      case '"':
        out.push_back('"');
        ++pos;
        break;
      case '\\':
        out.push_back('\\');
        ++pos;
        break;
      case '/':
        out.push_back('/');
        ++pos;
        break;
      case 'b':
        out.push_back('\b');
        ++pos;
        break;
      case 'f':
        out.push_back('\f');
        ++pos;
        break;
      case 'n':
        out.push_back('\n');
        ++pos;
        break;
      case 'r':
        out.push_back('\r');
        ++pos;
        break;
      case 't':
        out.push_back('\t');
        ++pos;
        break;
      case 'u': {
        ++pos;
        if (pos + 4U > payload.size()) {
          return std::unexpected(payload_offset + pos + 1U);
        }
        std::uint32_t cp = 0U;
        for (std::size_t i = 0U; i < 4U; ++i) {
          if (!IsAsciiHex(payload[pos + i])) {
            return std::unexpected(payload_offset + pos + i + 1U);
          }
          cp = (cp << 4U) | HexValue(payload[pos + i]);
        }
        pos += 4U;
        if (cp >= 0xD800U && cp <= 0xDBFFU && pos + 6U <= payload.size() && payload[pos] == '\\' &&
            payload[pos + 1U] == 'u') {
          std::uint32_t low = 0U;
          bool ok = true;
          for (std::size_t i = 0U; i < 4U; ++i) {
            if (!IsAsciiHex(payload[pos + 2U + i])) {
              ok = false;
              break;
            }
            low = (low << 4U) | HexValue(payload[pos + 2U + i]);
          }
          if (ok && low >= 0xDC00U && low <= 0xDFFFU) {
            cp = 0x10000U + (((cp - 0xD800U) << 10U) | (low - 0xDC00U));
            pos += 6U;
          }
        }
        AppendUtf8CodePoint(out, cp);
        break;
      }
      default: {
        if (!allow_json5) {
          return std::unexpected(payload_offset + pos + 1U);
        }
        if (esc == '\'') {
          out.push_back('\'');
          ++pos;
        } else if (esc == 'v') {
          out.push_back('\v');
          ++pos;
        } else if (esc == '0') {
          if (pos + 1U < payload.size() && IsAsciiDigit(payload[pos + 1U])) {
            return std::unexpected(payload_offset + pos + 1U);
          }
          out.push_back('\0');
          ++pos;
        } else if (esc == 'x') {
          ++pos;
          if (pos + 2U > payload.size() || !IsAsciiHex(payload[pos]) ||
              !IsAsciiHex(payload[pos + 1U])) {
            return std::unexpected(payload_offset + pos + 1U);
          }
          const std::uint32_t cp = (HexValue(payload[pos]) << 4U) | HexValue(payload[pos + 1U]);
          pos += 2U;
          AppendUtf8CodePoint(out, cp);
        } else if (esc == '\n') {
          ++pos;
        } else if (esc == '\r') {
          ++pos;
          if (pos < payload.size() && payload[pos] == '\n') {
            ++pos;
          }
        } else if (pos + 2U < payload.size() && static_cast<unsigned char>(payload[pos]) == 0xE2U &&
                   static_cast<unsigned char>(payload[pos + 1U]) == 0x80U &&
                   (static_cast<unsigned char>(payload[pos + 2U]) == 0xA8U ||
                    static_cast<unsigned char>(payload[pos + 2U]) == 0xA9U)) {
          pos += 3U;
        } else {
          return std::unexpected(payload_offset + pos + 1U);
        }
        break;
      }
    }
  }
  return out;
}

[[nodiscard]] bool IsValidJsonbIntPayload(std::string_view payload) noexcept {
  if (payload.empty()) {
    return false;
  }
  std::size_t i = 0U;
  if (payload[i] == '-') {
    ++i;
    if (i >= payload.size()) {
      return false;
    }
  }
  for (; i < payload.size(); ++i) {
    if (!IsAsciiDigit(payload[i])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool IsValidJsonbInt5Payload(std::string_view payload) noexcept {
  std::size_t i = 0U;
  if (i < payload.size() && payload[i] == '-') {
    ++i;
  }
  if (i + 3U > payload.size() || payload[i] != '0' ||
      (payload[i + 1U] != 'x' && payload[i + 1U] != 'X')) {
    return false;
  }
  i += 2U;
  for (; i < payload.size(); ++i) {
    if (!IsAsciiHex(payload[i])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool IsValidJsonbFloatPayload(std::string_view payload, bool allow_json5) noexcept {
  if (payload.empty()) {
    return false;
  }
  std::size_t i = 0U;
  if (payload[i] == '-') {
    ++i;
  }
  if (i >= payload.size()) {
    return false;
  }
  bool has_dot_or_exp = false;
  if (payload[i] == '.') {
    if (!allow_json5) {
      return false;
    }
    has_dot_or_exp = true;
    ++i;
    const std::size_t frac_start = i;
    while (i < payload.size() && IsAsciiDigit(payload[i])) {
      ++i;
    }
    if (i == frac_start) {
      return false;
    }
  } else {
    if (!IsAsciiDigit(payload[i])) {
      return false;
    }
    if (!allow_json5 && payload[i] == '0' && i + 1U < payload.size() &&
        IsAsciiDigit(payload[i + 1U])) {
      return false;
    }
    while (i < payload.size() && IsAsciiDigit(payload[i])) {
      ++i;
    }
    if (i < payload.size() && payload[i] == '.') {
      has_dot_or_exp = true;
      ++i;
      const std::size_t frac_start = i;
      while (i < payload.size() && IsAsciiDigit(payload[i])) {
        ++i;
      }
      if (i == frac_start && !allow_json5) {
        return false;
      }
    }
  }
  if (i < payload.size() && (payload[i] == 'e' || payload[i] == 'E')) {
    has_dot_or_exp = true;
    ++i;
    if (i < payload.size() && (payload[i] == '+' || payload[i] == '-')) {
      ++i;
    }
    const std::size_t exp_start = i;
    while (i < payload.size() && IsAsciiDigit(payload[i])) {
      ++i;
    }
    if (i == exp_start) {
      return false;
    }
  }
  return i == payload.size() && has_dot_or_exp;
}

[[nodiscard]] JsonNode ParseDecimalIntNode(std::string_view payload) {
  bool negative = false;
  std::size_t pos = 0U;
  if (!payload.empty() && payload[0] == '-') {
    negative = true;
    pos = 1U;
  }
  while (pos + 1U < payload.size() && payload[pos] == '0') {
    ++pos;
  }
  const std::string_view digits = payload.substr(pos);
  std::string canonical = (negative ? "-" : "") + std::string{digits};

  std::int64_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(canonical.data(), canonical.data() + canonical.size(), parsed);
  if (ec == std::errc{} && ptr == canonical.data() + canonical.size()) {
    return JsonNode{
        .kind = JsonNodeKind::Integer,
        .integer_value = parsed,
        .text_value = std::move(canonical),
    };
  }
  const double approx = internal::ParseSqliteReal(canonical);
  return JsonNode{
      .kind = JsonNodeKind::Integer,
      .integer_overflow = true,
      .real_value = approx,
      .text_value = std::move(canonical),
  };
}

[[nodiscard]] JsonNode ParseJsonbFloatNode(std::string_view payload) {
  std::string canonical;
  canonical.reserve(payload.size() + 2U);
  std::size_t i = 0U;
  if (i < payload.size() && payload[i] == '-') {
    canonical.push_back('-');
    ++i;
  }
  if (i < payload.size() && payload[i] == '.') {
    canonical.push_back('0');
  }
  while (i < payload.size()) {
    const char ch = payload[i];
    canonical.push_back(ch);
    ++i;
    if (ch == '.' && (i >= payload.size() || !IsAsciiDigit(payload[i]))) {
      canonical.push_back('0');
    }
  }
  const double value = internal::ParseSqliteReal(canonical);
  return JsonNode{
      .kind = JsonNodeKind::Real,
      .real_value = value,
      .text_value = std::move(canonical),
  };
}

[[nodiscard]] std::unexpected<JsonParseFailure> FailAt(std::size_t pos_1based) {
  return std::unexpected(JsonParseFailure{
      .error_position = pos_1based,
      .message = "malformed JSON",
  });
}

[[nodiscard]] std::expected<JsonNode, JsonParseFailure> DecodeJsonbScalarNode(
    const JsonbHeader& hdr, std::size_t offset, std::string_view payload) {
  const std::size_t payload_offset = offset + hdr.header_size;
  switch (hdr.type) {
    case kJsonbNull:
      if (hdr.header_size != 1U) {
        return FailAt(offset + 1U);
      }
      return JsonNode{.kind = JsonNodeKind::Null};
    case kJsonbTrue:
      if (hdr.header_size != 1U) {
        return FailAt(offset + 1U);
      }
      return JsonNode{.kind = JsonNodeKind::True};
    case kJsonbFalse:
      if (hdr.header_size != 1U) {
        return FailAt(offset + 1U);
      }
      return JsonNode{.kind = JsonNodeKind::False};
    case kJsonbInt:
      if (!IsValidJsonbIntPayload(payload)) {
        return FailAt(payload_offset + 1U);
      }
      return ParseDecimalIntNode(payload);
    case kJsonbInt5: {
      if (!IsValidJsonbInt5Payload(payload)) {
        return FailAt(payload_offset + 1U);
      }
      auto parsed = ParseJson(payload, kParseAllowJson5);
      if (!parsed.has_value()) {
        return FailAt(payload_offset + 1U);
      }
      return std::move(parsed->nodes[parsed->root]);
    }
    case kJsonbFloat:
    case kJsonbFloat5: {
      const bool is_json5 = (hdr.type == kJsonbFloat5);
      if (!IsValidJsonbFloatPayload(payload, is_json5)) {
        return FailAt(payload_offset + 1U);
      }
      return ParseJsonbFloatNode(payload);
    }
    case kJsonbText: {
      for (std::size_t i = 0U; i < payload.size(); ++i) {
        const char ch = payload[i];
        if (ch == '"' || ch == '\\' || static_cast<unsigned char>(ch) < 0x20U) {
          return FailAt(payload_offset + i + 1U);
        }
      }
      return JsonNode{
          .kind = JsonNodeKind::String,
          .text_value = std::string{payload},
      };
    }
    case kJsonbTextJ:
    case kJsonbText5: {
      auto text = DecodeJsonbEscapedText(payload, payload_offset, hdr.type == kJsonbText5);
      if (!text.has_value()) {
        return FailAt(text.error());
      }
      return JsonNode{
          .kind = JsonNodeKind::String,
          .text_value = std::move(*text),
      };
    }
    case kJsonbTextRaw:
      return JsonNode{
          .kind = JsonNodeKind::String,
          .text_value = std::string{payload},
      };
    default:
      return FailAt(offset + 1U);
  }
}

void WriteJsonbHeader(MutableByteView dst, std::size_t& pos, std::uint8_t type,
                      std::size_t payload_size) noexcept {
  if (payload_size <= 11U) {
    dst[pos++] = MakeHeaderByte(static_cast<unsigned int>(payload_size), type);
  } else if (payload_size <= 0xFFU) {
    dst[pos++] = MakeHeaderByte(kSizeCode1Byte, type);
    dst[pos++] = std::byte{static_cast<std::uint8_t>(payload_size & 0xFFU)};
  } else if (payload_size <= 0xFFFFU) {
    dst[pos++] = MakeHeaderByte(kSizeCode2Byte, type);
    dst[pos++] = std::byte{static_cast<std::uint8_t>((payload_size >> 8U) & 0xFFU)};
    dst[pos++] = std::byte{static_cast<std::uint8_t>(payload_size & 0xFFU)};
  } else if (payload_size <= 0xFFFFFFFFU) {
    dst[pos++] = MakeHeaderByte(kSizeCode4Byte, type);
    dst[pos++] = std::byte{static_cast<std::uint8_t>((payload_size >> 24U) & 0xFFU)};
    dst[pos++] = std::byte{static_cast<std::uint8_t>((payload_size >> 16U) & 0xFFU)};
    dst[pos++] = std::byte{static_cast<std::uint8_t>((payload_size >> 8U) & 0xFFU)};
    dst[pos++] = std::byte{static_cast<std::uint8_t>(payload_size & 0xFFU)};
  } else {
    const auto sz = static_cast<std::uint64_t>(payload_size);
    dst[pos++] = MakeHeaderByte(kSizeCode8Byte, type);
    for (int shift = 56; shift >= 0; shift -= 8) {
      dst[pos++] =
          std::byte{static_cast<std::uint8_t>((sz >> static_cast<unsigned int>(shift)) & 0xFFU)};
    }
  }
}

void AppendJsonbHeaderToString(std::string& out, std::uint8_t type, std::size_t payload_size) {
  std::array<std::byte, 9> buf{};
  std::size_t len = 0U;
  WriteJsonbHeader(MutableByteView{buf.data(), buf.size()}, len, type, payload_size);
  out.append(reinterpret_cast<const char*>(buf.data()), len);
}

[[nodiscard]] bool StringNeedsJsonEscaping(std::string_view text) noexcept {
  for (const char ch : text) {
    if (ch == '"' || ch == '\\' || static_cast<unsigned char>(ch) < 0x20U) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] std::size_t EscapedJsonStringInteriorSize(std::string_view text) noexcept {
  std::size_t total = 0U;
  for (const char ch : text) {
    const auto uch = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
      case '\\':
      case '\b':
      case '\f':
      case '\n':
      case '\r':
      case '\t':
        total += 2U;
        break;
      default:
        total += (uch < 0x20U) ? 6U : 1U;
        break;
    }
  }
  return total;
}

[[nodiscard]] std::size_t JsonbStringElementSize(std::string_view text) noexcept {
  const std::size_t payload_size =
      StringNeedsJsonEscaping(text) ? EscapedJsonStringInteriorSize(text) : text.size();
  return JsonbHeaderSize(payload_size) + payload_size;
}

void WriteJsonbStringElement(MutableByteView dst, std::size_t& pos, std::string_view text) {
  if (!StringNeedsJsonEscaping(text)) {
    WriteJsonbHeader(dst, pos, kJsonbText, text.size());
    if (!text.empty()) {
      std::memcpy(dst.data() + pos, text.data(), text.size());
      pos += text.size();
    }
    return;
  }
  std::string quoted;
  quoted.reserve(text.size() + 2U);
  AppendJsonEscapedString(quoted, text);
  const std::string_view interior = quoted.size() >= 2U
                                        ? std::string_view{quoted}.substr(1U, quoted.size() - 2U)
                                        : std::string_view{};
  WriteJsonbHeader(dst, pos, kJsonbTextJ, interior.size());
  if (!interior.empty()) {
    std::memcpy(dst.data() + pos, interior.data(), interior.size());
    pos += interior.size();
  }
}

[[nodiscard]] Status CheckedAddSize(std::size_t& total, std::size_t delta, std::size_t max_bytes) {
  if (delta > max_bytes || total > max_bytes - delta) {
    return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
  }
  total += delta;
  return {};
}

}  // namespace

bool IsSuperficialJsonb(ByteView bytes) noexcept {
  if (bytes.empty()) {
    return false;
  }
  const auto hdr = ParseJsonbHeader(bytes, 0U);
  if (!hdr.has_value() || hdr->header_size + hdr->payload_size != bytes.size()) {
    return false;
  }
  // SQLite 3.54.0 disambiguation: when the leading byte could begin UTF-8 JSON text
  // ('[', '{', or '0'..'9'), verify strict JSONB before classifying as JSONB.
  const auto first = std::to_integer<unsigned int>(bytes[0]);
  if (first == static_cast<unsigned int>('[') || first == static_cast<unsigned int>('{') ||
      (first >= static_cast<unsigned int>('0') && first <= static_cast<unsigned int>('9'))) {
    try {
      return DecodeJsonb(bytes).has_value();
    } catch (...) {
      return false;
    }
  }
  return true;
}

std::expected<JsonDocument, JsonParseFailure> DecodeJsonb(ByteView bytes) {
  if (bytes.empty()) {
    return FailAt(1U);
  }
  const auto top_hdr = ParseJsonbHeader(bytes, 0U);
  if (!top_hdr.has_value() || top_hdr->header_size + top_hdr->payload_size != bytes.size()) {
    return FailAt(1U);
  }

  JsonDocument doc;
  struct ContainerFrame {
    std::uint32_t node_id = 0U;
    bool is_object = false;
    std::size_t cursor = 0U;
    std::size_t payload_end = 0U;
    std::optional<std::string> pending_key{};
  };
  std::vector<ContainerFrame> stack;

  const auto attach_child = [&](std::uint32_t child_id) {
    if (stack.empty()) {
      doc.root = child_id;
      return;
    }
    ContainerFrame& parent = stack.back();
    if (!parent.is_object) {
      doc.nodes[parent.node_id].array_elements.push_back(child_id);
    } else {
      doc.nodes[parent.node_id].object_members.push_back(JsonObjectMember{
          .key = std::move(*parent.pending_key),
          .value = child_id,
      });
      parent.pending_key.reset();
    }
  };

  const auto begin_element = [&](std::size_t offset, std::size_t end,
                                 const JsonbHeader& hdr) -> std::expected<void, JsonParseFailure> {
    if (stack.size() >= kJsonMaxDepth) {
      return FailAt(offset + 1U);
    }
    if (hdr.type == kJsonbArray || hdr.type == kJsonbObject) {
      const bool is_object = (hdr.type == kJsonbObject);
      const std::uint32_t id =
          doc.AddNode(JsonNode{.kind = is_object ? JsonNodeKind::Object : JsonNodeKind::Array});
      attach_child(id);
      stack.push_back(ContainerFrame{
          .node_id = id,
          .is_object = is_object,
          .cursor = offset + hdr.header_size,
          .payload_end = offset + hdr.header_size + hdr.payload_size,
      });
      return {};
    }
    const std::size_t payload_offset = offset + hdr.header_size;
    if (payload_offset > end || hdr.payload_size > end - payload_offset) {
      return FailAt(offset + 1U);
    }
    const std::string_view payload{
        reinterpret_cast<const char*>(bytes.data() + payload_offset),
        hdr.payload_size,
    };
    auto scalar = DecodeJsonbScalarNode(hdr, offset, payload);
    if (!scalar.has_value()) {
      return std::unexpected(std::move(scalar.error()));
    }
    const std::uint32_t id = doc.AddNode(std::move(*scalar));
    attach_child(id);
    return {};
  };

  if (auto init = begin_element(0U, bytes.size(), *top_hdr); !init.has_value()) {
    return std::unexpected(std::move(init.error()));
  }

  while (!stack.empty()) {
    ContainerFrame& frame = stack.back();
    if (frame.cursor >= frame.payload_end) {
      if (frame.is_object && frame.pending_key.has_value()) {
        return FailAt(frame.payload_end + 1U);
      }
      stack.pop_back();
      continue;
    }
    if (frame.is_object && !frame.pending_key.has_value()) {
      const std::size_t key_offset = frame.cursor;
      const auto key_hdr = ParseJsonbHeader(bytes, key_offset);
      if (!key_hdr.has_value() || key_hdr->type < kJsonbText || key_hdr->type > kJsonbTextRaw ||
          key_hdr->header_size > frame.payload_end - key_offset ||
          key_hdr->payload_size > frame.payload_end - key_offset - key_hdr->header_size) {
        return FailAt(key_offset + 1U);
      }
      if (stack.size() >= kJsonMaxDepth) {
        return FailAt(key_offset + 1U);
      }
      const std::string_view key_payload{
          reinterpret_cast<const char*>(bytes.data() + key_offset + key_hdr->header_size),
          key_hdr->payload_size,
      };
      auto key_node = DecodeJsonbScalarNode(*key_hdr, key_offset, key_payload);
      if (!key_node.has_value()) {
        return std::unexpected(std::move(key_node.error()));
      }
      frame.cursor = key_offset + key_hdr->header_size + key_hdr->payload_size;
      if (frame.cursor >= frame.payload_end) {
        return FailAt(frame.cursor + 1U);
      }
      frame.pending_key = std::move(key_node->text_value);
      continue;
    }
    const std::size_t elem_offset = frame.cursor;
    const auto elem_hdr = ParseJsonbHeader(bytes, elem_offset);
    if (!elem_hdr.has_value() || elem_hdr->header_size > frame.payload_end - elem_offset ||
        elem_hdr->payload_size > frame.payload_end - elem_offset - elem_hdr->header_size) {
      return FailAt(elem_offset + 1U);
    }
    frame.cursor = elem_offset + elem_hdr->header_size + elem_hdr->payload_size;
    if (auto elem = begin_element(elem_offset, frame.payload_end, *elem_hdr); !elem.has_value()) {
      return std::unexpected(std::move(elem.error()));
    }
  }

  return doc;
}

Result<ByteBuffer> EncodeJsonb(const JsonDocument& doc, std::uint32_t root_id,
                               ByteCount max_bytes) {
  const std::size_t limit = max_bytes.value();
  std::vector<std::size_t> payload_sizes(doc.nodes.size(), 0U);
  std::vector<std::size_t> total_sizes(doc.nodes.size(), 0U);

  // Pass 1: Iterative post-order size & depth validation.
  struct MeasureFrame {
    std::uint32_t node_id = 0U;
    std::size_t child_index = 0U;
    std::size_t payload_acc = 0U;
  };
  std::vector<MeasureFrame> measure_stack;
  measure_stack.push_back(MeasureFrame{.node_id = root_id});

  while (!measure_stack.empty()) {
    MeasureFrame& frame = measure_stack.back();
    if (measure_stack.size() > kJsonMaxDepth) {
      return std::unexpected(JsonbError(ErrorCode::Generic, "JSON nesting too deep"));
    }
    const JsonNode& node = doc.nodes[frame.node_id];
    if (node.kind == JsonNodeKind::Array) {
      if (frame.child_index < node.array_elements.size()) {
        const std::uint32_t child_id = node.array_elements[frame.child_index++];
        measure_stack.push_back(MeasureFrame{.node_id = child_id});
        continue;
      }
      const std::size_t payload_sz = frame.payload_acc;
      const std::size_t hdr_sz = JsonbHeaderSize(payload_sz);
      if (payload_sz > limit || hdr_sz > limit - payload_sz) {
        return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
      }
      const std::size_t elem_sz = hdr_sz + payload_sz;
      payload_sizes[frame.node_id] = payload_sz;
      total_sizes[frame.node_id] = elem_sz;
      measure_stack.pop_back();
      if (!measure_stack.empty()) {
        if (auto st = CheckedAddSize(measure_stack.back().payload_acc, elem_sz, limit);
            !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
      continue;
    }
    if (node.kind == JsonNodeKind::Object) {
      if (frame.child_index < node.object_members.size()) {
        const JsonObjectMember& member = node.object_members[frame.child_index++];
        const std::size_t key_sz = JsonbStringElementSize(member.key);
        if (auto st = CheckedAddSize(frame.payload_acc, key_sz, limit); !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
        measure_stack.push_back(MeasureFrame{.node_id = member.value});
        continue;
      }
      const std::size_t payload_sz = frame.payload_acc;
      const std::size_t hdr_sz = JsonbHeaderSize(payload_sz);
      if (payload_sz > limit || hdr_sz > limit - payload_sz) {
        return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
      }
      const std::size_t elem_sz = hdr_sz + payload_sz;
      payload_sizes[frame.node_id] = payload_sz;
      total_sizes[frame.node_id] = elem_sz;
      measure_stack.pop_back();
      if (!measure_stack.empty()) {
        if (auto st = CheckedAddSize(measure_stack.back().payload_acc, elem_sz, limit);
            !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
      }
      continue;
    }

    std::size_t payload_sz = 0U;
    switch (node.kind) {
      case JsonNodeKind::Null:
      case JsonNodeKind::True:
      case JsonNodeKind::False:
        payload_sz = 0U;
        break;
      case JsonNodeKind::Integer:
        payload_sz = node.text_value.empty() ? std::to_string(node.integer_value).size()
                                             : node.text_value.size();
        break;
      case JsonNodeKind::Real:
        payload_sz = node.text_value.empty() ? internal::FormatSqliteReal(node.real_value).size()
                                             : node.text_value.size();
        break;
      case JsonNodeKind::String:
        payload_sz = StringNeedsJsonEscaping(node.text_value)
                         ? EscapedJsonStringInteriorSize(node.text_value)
                         : node.text_value.size();
        break;
      case JsonNodeKind::Array:
      case JsonNodeKind::Object:
        break;
    }
    const std::size_t hdr_sz = JsonbHeaderSize(payload_sz);
    if (payload_sz > limit || hdr_sz > limit - payload_sz) {
      return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
    }
    const std::size_t elem_sz = hdr_sz + payload_sz;
    payload_sizes[frame.node_id] = payload_sz;
    total_sizes[frame.node_id] = elem_sz;
    measure_stack.pop_back();
    if (!measure_stack.empty()) {
      if (auto st = CheckedAddSize(measure_stack.back().payload_acc, elem_sz, limit);
          !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
    }
  }

  // Pass 2: Iterative pre-order write into a single exact-sized ByteBuffer.
  ByteBuffer result{ByteCount{total_sizes[root_id]}};
  const MutableByteView dst = result.mutable_view();
  std::size_t write_pos = 0U;

  struct WriteFrame {
    std::uint32_t node_id = 0U;
    std::size_t child_index = 0U;
    bool header_written = false;
  };
  std::vector<WriteFrame> write_stack;
  write_stack.push_back(WriteFrame{.node_id = root_id});

  while (!write_stack.empty()) {
    WriteFrame& frame = write_stack.back();
    const JsonNode& node = doc.nodes[frame.node_id];
    if (node.kind == JsonNodeKind::Array) {
      if (!frame.header_written) {
        WriteJsonbHeader(dst, write_pos, kJsonbArray, payload_sizes[frame.node_id]);
        frame.header_written = true;
      }
      if (frame.child_index < node.array_elements.size()) {
        const std::uint32_t child_id = node.array_elements[frame.child_index++];
        write_stack.push_back(WriteFrame{.node_id = child_id});
        continue;
      }
      write_stack.pop_back();
      continue;
    }
    if (node.kind == JsonNodeKind::Object) {
      if (!frame.header_written) {
        WriteJsonbHeader(dst, write_pos, kJsonbObject, payload_sizes[frame.node_id]);
        frame.header_written = true;
      }
      if (frame.child_index < node.object_members.size()) {
        const JsonObjectMember& member = node.object_members[frame.child_index++];
        WriteJsonbStringElement(dst, write_pos, member.key);
        write_stack.push_back(WriteFrame{.node_id = member.value});
        continue;
      }
      write_stack.pop_back();
      continue;
    }

    switch (node.kind) {
      case JsonNodeKind::Null:
        dst[write_pos++] = std::byte{kJsonbNull};
        break;
      case JsonNodeKind::True:
        dst[write_pos++] = std::byte{kJsonbTrue};
        break;
      case JsonNodeKind::False:
        dst[write_pos++] = std::byte{kJsonbFalse};
        break;
      case JsonNodeKind::Integer: {
        const std::string fallback =
            node.text_value.empty() ? std::to_string(node.integer_value) : std::string{};
        const std::string_view num = node.text_value.empty() ? std::string_view{fallback}
                                                             : std::string_view{node.text_value};
        WriteJsonbHeader(dst, write_pos, kJsonbInt, num.size());
        std::memcpy(dst.data() + write_pos, num.data(), num.size());
        write_pos += num.size();
        break;
      }
      case JsonNodeKind::Real: {
        const std::string fallback =
            node.text_value.empty() ? internal::FormatSqliteReal(node.real_value) : std::string{};
        const std::string_view num = node.text_value.empty() ? std::string_view{fallback}
                                                             : std::string_view{node.text_value};
        const std::uint8_t float_type =
            IsValidJsonbFloatPayload(num, false) ? kJsonbFloat : kJsonbFloat5;
        WriteJsonbHeader(dst, write_pos, float_type, num.size());
        std::memcpy(dst.data() + write_pos, num.data(), num.size());
        write_pos += num.size();
        break;
      }
      case JsonNodeKind::String:
        WriteJsonbStringElement(dst, write_pos, node.text_value);
        break;
      case JsonNodeKind::Array:
      case JsonNodeKind::Object:
        break;
    }
    write_stack.pop_back();
  }

  return result;
}

Result<std::string> EncodeJsonbStringElement(std::string_view text, ByteCount max_bytes) {
  const std::size_t total = JsonbStringElementSize(text);
  if (total > max_bytes.value()) {
    return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
  }
  ByteBuffer buf{ByteCount{total}};
  std::size_t pos = 0U;
  WriteJsonbStringElement(buf.mutable_view(), pos, text);
  return std::string{reinterpret_cast<const char*>(buf.view().data()), pos};
}

Result<ByteBuffer> SqlValueToJsonb(const SqlValue& value, ByteCount max_bytes) {
  switch (value.type()) {
    case SqlValueType::Null:
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      JsonDocument doc;
      auto id = SqlValueToJsonNode(doc, value);
      if (!id.has_value()) {
        return std::unexpected(std::move(id.error()));
      }
      return EncodeJsonb(doc, *id, max_bytes);
    }
    case SqlValueType::Text: {
      const std::string_view text = value.text_value().value_or(Utf8View{}).bytes();
      if (value.subtype() == kJsonSqlValueSubtype) {
        auto parsed = ParseJson(text, kParseDefault);
        if (parsed.has_value()) {
          return EncodeJsonb(*parsed, parsed->root, max_bytes);
        }
      }
      const std::size_t total = JsonbStringElementSize(text);
      if (total > max_bytes.value()) {
        return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
      }
      ByteBuffer buf{ByteCount{total}};
      std::size_t pos = 0U;
      WriteJsonbStringElement(buf.mutable_view(), pos, text);
      return buf;
    }
    case SqlValueType::Blob: {
      const ByteView blob = value.blob_value().value_or(ByteView{});
      if (!IsSuperficialJsonb(blob)) {
        return std::unexpected(JsonbError(ErrorCode::Generic, "JSON cannot hold BLOB values"));
      }
      auto decoded = DecodeJsonb(blob);
      if (!decoded.has_value()) {
        return std::unexpected(JsonbError(ErrorCode::Generic, std::move(decoded.error().message)));
      }
      if (blob.size() > max_bytes.value()) {
        return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
      }
      return ByteBuffer::CopyOf(blob);
    }
  }
  return ByteBuffer::CopyOf(AsBytes(std::string_view{"\0", 1U}));
}

Result<ByteBuffer> WrapJsonbContainer(std::string_view payload_bytes, bool is_object,
                                      ByteCount max_bytes) {
  const std::size_t hdr_size = JsonbHeaderSize(payload_bytes.size());
  if (payload_bytes.size() > max_bytes.value() ||
      hdr_size > max_bytes.value() - payload_bytes.size()) {
    return std::unexpected(JsonbError(ErrorCode::TooLarge, "string or blob too big"));
  }
  std::string header;
  header.reserve(hdr_size);
  AppendJsonbHeaderToString(header, is_object ? kJsonbObject : kJsonbArray, payload_bytes.size());
  ByteBuffer result{ByteCount{hdr_size + payload_bytes.size()}};
  const MutableByteView dst = result.mutable_view();
  std::memcpy(dst.data(), header.data(), hdr_size);
  if (!payload_bytes.empty()) {
    std::memcpy(dst.data() + hdr_size, payload_bytes.data(), payload_bytes.size());
  }
  return result;
}

Result<SqlValue> JsonNodeToJsonbValue(const JsonDocument& doc, std::uint32_t node_id,
                                      ByteCount max_bytes) {
  auto encoded = EncodeJsonb(doc, node_id, max_bytes);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  return SqlValue::Blob(std::move(*encoded));
}

Result<SqlValue> JsonNodeToJsonbExtractSqlValue(const JsonDocument& doc, std::uint32_t node_id,
                                                ByteCount max_bytes) {
  const JsonNode& node = doc.nodes[node_id];
  if (node.kind == JsonNodeKind::Array || node.kind == JsonNodeKind::Object) {
    return JsonNodeToJsonbValue(doc, node_id, max_bytes);
  }
  return JsonNodeToSqlValue(doc, node_id, max_bytes, false);
}

std::optional<SqlValue> TryFastExtractJsonb(ByteView blob, std::span<const JsonbFastPathStep> steps,
                                            JsonbFastExtractKind kind) {
  if (blob.empty()) {
    return std::nullopt;
  }
  const auto root_hdr = ParseJsonbHeader(blob, 0U);
  if (!root_hdr.has_value() || root_hdr->header_size + root_hdr->payload_size != blob.size()) {
    return std::nullopt;
  }
  // Disambiguate BLOBs whose leading byte could begin UTF-8 JSON text ('[', '{', or '0'..'9')
  // by falling back to strict ParseInputDocument / DecodeJsonb.
  const auto first = std::to_integer<unsigned int>(blob[0]);
  if (first == static_cast<unsigned int>('[') || first == static_cast<unsigned int>('{') ||
      (first >= static_cast<unsigned int>('0') && first <= static_cast<unsigned int>('9'))) {
    return std::nullopt;
  }
  std::size_t elem_offset = 0U;
  JsonbHeader elem_hdr = *root_hdr;

  for (const JsonbFastPathStep& step : steps) {
    const std::size_t payload_begin = elem_offset + elem_hdr.header_size;
    const std::size_t payload_end = payload_begin + elem_hdr.payload_size;
    if (step.is_object_key) {
      if (elem_hdr.type != kJsonbObject) {
        return SqlValue{};
      }
      std::size_t cursor = payload_begin;
      bool matched = false;
      while (cursor < payload_end) {
        const auto key_hdr = ParseJsonbHeader(blob, cursor);
        if (!key_hdr.has_value() || key_hdr->type < kJsonbText || key_hdr->type > kJsonbTextRaw ||
            key_hdr->header_size > payload_end - cursor ||
            key_hdr->payload_size > payload_end - cursor - key_hdr->header_size) {
          return std::nullopt;
        }
        if (key_hdr->type != kJsonbText && key_hdr->type != kJsonbTextRaw) {
          return std::nullopt;
        }
        const std::size_t key_data_off = cursor + key_hdr->header_size;
        const std::size_t val_off = key_data_off + key_hdr->payload_size;
        if (val_off >= payload_end) {
          return std::nullopt;
        }
        const auto val_hdr = ParseJsonbHeader(blob, val_off);
        if (!val_hdr.has_value() || val_hdr->header_size > payload_end - val_off ||
            val_hdr->payload_size > payload_end - val_off - val_hdr->header_size) {
          return std::nullopt;
        }
        if (key_hdr->payload_size == step.key.size() &&
            (step.key.empty() ||
             std::memcmp(blob.data() + key_data_off, step.key.data(), step.key.size()) == 0)) {
          if (key_hdr->type == kJsonbText &&
              StringNeedsJsonEscaping(
                  std::string_view{reinterpret_cast<const char*>(blob.data() + key_data_off),
                                   key_hdr->payload_size})) {
            return std::nullopt;
          }
          elem_offset = val_off;
          elem_hdr = *val_hdr;
          matched = true;
          break;
        }
        cursor = val_off + val_hdr->header_size + val_hdr->payload_size;
      }
      if (!matched) {
        return SqlValue{};
      }
    } else {
      if (elem_hdr.type != kJsonbArray) {
        return SqlValue{};
      }
      std::size_t cursor = payload_begin;
      std::size_t idx = 0U;
      bool matched = false;
      while (cursor < payload_end) {
        const auto child_hdr = ParseJsonbHeader(blob, cursor);
        if (!child_hdr.has_value() || child_hdr->header_size > payload_end - cursor ||
            child_hdr->payload_size > payload_end - cursor - child_hdr->header_size) {
          return std::nullopt;
        }
        if (idx == step.array_index) {
          elem_offset = cursor;
          elem_hdr = *child_hdr;
          matched = true;
          break;
        }
        ++idx;
        cursor += child_hdr->header_size + child_hdr->payload_size;
      }
      if (!matched) {
        return SqlValue{};
      }
    }
  }

  const std::string_view payload{
      reinterpret_cast<const char*>(blob.data() + elem_offset + elem_hdr.header_size),
      elem_hdr.payload_size,
  };
  const auto make_json_text = [](std::string text) -> SqlValue {
    SqlValue v = SqlValue::Text(std::move(text));
    v.set_subtype(kJsonSqlValueSubtype);
    return v;
  };

  switch (elem_hdr.type) {
    case kJsonbNull:
      if (elem_hdr.header_size != 1U) {
        return std::nullopt;
      }
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("null");
      }
      return kind == JsonbFastExtractKind::JsonText ? make_json_text("null") : SqlValue{};
    case kJsonbFalse:
      if (elem_hdr.header_size != 1U) {
        return std::nullopt;
      }
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("false");
      }
      return kind == JsonbFastExtractKind::JsonText ? make_json_text("false")
                                                    : SqlValue::Integer(0);
    case kJsonbTrue:
      if (elem_hdr.header_size != 1U) {
        return std::nullopt;
      }
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("true");
      }
      return kind == JsonbFastExtractKind::JsonText ? make_json_text("true") : SqlValue::Integer(1);
    case kJsonbInt: {
      if (!IsValidJsonbIntPayload(payload)) {
        return std::nullopt;
      }
      if ((payload.size() > 1U && payload[0] == '0') ||
          (payload.size() > 2U && payload[0] == '-' && payload[1] == '0')) {
        return std::nullopt;
      }
      std::int64_t val = 0;
      const auto [ptr, ec] = std::from_chars(payload.data(), payload.data() + payload.size(), val);
      if (ec != std::errc{} || ptr != payload.data() + payload.size()) {
        return std::nullopt;
      }
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("integer");
      }
      return kind == JsonbFastExtractKind::JsonText ? make_json_text(std::string{payload})
                                                    : SqlValue::Integer(val);
    }
    case kJsonbFloat: {
      if (!IsValidJsonbFloatPayload(payload, false)) {
        return std::nullopt;
      }
      const double d = internal::ParseSqliteReal(payload);
      if (!std::isfinite(d)) {
        return std::nullopt;
      }
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("real");
      }
      if (kind == JsonbFastExtractKind::JsonText) {
        return std::nullopt;
      }
      return SqlValue::Real(d);
    }
    case kJsonbText: {
      if (StringNeedsJsonEscaping(payload)) {
        return std::nullopt;
      }
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("text");
      }
      if (kind == JsonbFastExtractKind::JsonText) {
        std::string quoted;
        quoted.reserve(payload.size() + 2U);
        quoted.push_back('"');
        quoted.append(payload);
        quoted.push_back('"');
        return make_json_text(std::move(quoted));
      }
      return SqlValue::Text(std::string{payload});
    }
    case kJsonbTextRaw: {
      if (kind == JsonbFastExtractKind::TypeName) {
        return SqlValue::Text("text");
      }
      if (kind == JsonbFastExtractKind::JsonText) {
        return std::nullopt;
      }
      return SqlValue::Text(std::string{payload});
    }
    default:
      return std::nullopt;
  }
}

}  // namespace modern_sqlite::json1
