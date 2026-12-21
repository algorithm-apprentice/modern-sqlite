#ifndef MODERN_SQLITE_SRC_RUNTIME_JSONB_CODEC_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_JSONB_CODEC_HPP_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "json1_internal.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::json1 {

inline constexpr std::uint8_t kJsonbNull = 0U;
inline constexpr std::uint8_t kJsonbTrue = 1U;
inline constexpr std::uint8_t kJsonbFalse = 2U;
inline constexpr std::uint8_t kJsonbInt = 3U;
inline constexpr std::uint8_t kJsonbInt5 = 4U;
inline constexpr std::uint8_t kJsonbFloat = 5U;
inline constexpr std::uint8_t kJsonbFloat5 = 6U;
inline constexpr std::uint8_t kJsonbText = 7U;
inline constexpr std::uint8_t kJsonbTextJ = 8U;
inline constexpr std::uint8_t kJsonbText5 = 9U;
inline constexpr std::uint8_t kJsonbTextRaw = 10U;
inline constexpr std::uint8_t kJsonbArray = 11U;
inline constexpr std::uint8_t kJsonbObject = 12U;

inline constexpr std::uint32_t kValidFlagRfc8259 = 0x01U;
inline constexpr std::uint32_t kValidFlagJson5 = 0x02U;
inline constexpr std::uint32_t kValidFlagJsonbSuperficial = 0x04U;
inline constexpr std::uint32_t kValidFlagJsonbStrict = 0x08U;

// Exact JSONB header byte count for a given payload length.
[[nodiscard]] constexpr std::size_t JsonbHeaderSize(std::size_t payload_size) noexcept {
  if (payload_size <= 11U) {
    return 1U;
  }
  if (payload_size <= 0xFFU) {
    return 2U;
  }
  if (payload_size <= 0xFFFFU) {
    return 3U;
  }
  if (payload_size <= 0xFFFFFFFFU) {
    return 5U;
  }
  return 9U;
}

// Superficial top-level JSONB check matching SQLite json_valid(X, 4),
// including SQLite's disambiguation upgrade to strict JSONB when the leading
// byte could start JSON text ('[', '{', or '0'..'9').
[[nodiscard]] bool IsSuperficialJsonb(ByteView bytes) noexcept;

// Full iterative strict JSONB decode and validation matching SQLite json_valid(X, 8)
// and json_error_position(X).
[[nodiscard]] std::expected<JsonDocument, JsonParseFailure> DecodeJsonb(ByteView bytes);

// Iterative two-pass O(N) canonical SQLite 3.54.0 JSONB encoding.
[[nodiscard]] Result<ByteBuffer> EncodeJsonb(const JsonDocument& doc, std::uint32_t node_id,
                                             ByteCount max_bytes);

// Encode a single SQLite string as a JSONB TEXT/TEXTJ element (for object keys).
[[nodiscard]] Result<std::string> EncodeJsonbStringElement(std::string_view text,
                                                           ByteCount max_bytes);

// Encode an arbitrary SqlValue as a JSONB element (honoring JSON subtype and JSONB BLOBs).
[[nodiscard]] Result<ByteBuffer> SqlValueToJsonb(const SqlValue& value, ByteCount max_bytes);

// Wrap concatenated child JSONB bytes in a JSONB_ARRAY or JSONB_OBJECT header.
[[nodiscard]] Result<ByteBuffer> WrapJsonbContainer(std::string_view payload_bytes, bool is_object,
                                                    ByteCount max_bytes);

// Convert a JsonNode subtree to a JSONB BLOB SqlValue (with subtype 0).
[[nodiscard]] Result<SqlValue> JsonNodeToJsonbValue(const JsonDocument& doc, std::uint32_t node_id,
                                                    ByteCount max_bytes);

// Convert a JsonNode to SQL scalar (for scalars) or JSONB BLOB (for arrays/objects),
// matching single-path jsonb_extract().
[[nodiscard]] Result<SqlValue> JsonNodeToJsonbExtractSqlValue(const JsonDocument& doc,
                                                              std::uint32_t node_id,
                                                              ByteCount max_bytes);

struct JsonbFastPathStep {
  std::string_view key{};
  std::size_t array_index = 0U;
  bool is_object_key = true;
};

enum class JsonbFastExtractKind : std::uint8_t {
  SqlScalar,
  JsonText,
  TypeName,
};

// Zero-DOM O(path depth) streaming JSONB scalar extraction matching SQLite 3.54.1 semantics.
// Returns std::nullopt to fall back to strict DecodeJsonb for malformed/escaped/complex inputs.
[[nodiscard]] std::optional<SqlValue> TryFastExtractJsonb(ByteView blob,
                                                          std::span<const JsonbFastPathStep> steps,
                                                          JsonbFastExtractKind kind);

}  // namespace modern_sqlite::json1

#endif  // MODERN_SQLITE_SRC_RUNTIME_JSONB_CODEC_HPP_
