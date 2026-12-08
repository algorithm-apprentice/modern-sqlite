#ifndef MODERN_SQLITE_SRC_RUNTIME_JSON1_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_JSON1_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"

namespace modern_sqlite::json1 {

inline constexpr std::size_t kJsonMaxDepth = 1000U;
inline constexpr std::uint32_t kParseAllowRfc8259 = 0x01U;
inline constexpr std::uint32_t kParseAllowJson5 = 0x02U;
inline constexpr std::uint32_t kParseDefault = kParseAllowRfc8259 | kParseAllowJson5;

enum class JsonNodeKind : std::uint8_t {
  Null = 0,
  False = 1,
  True = 2,
  Integer = 3,
  Real = 4,
  String = 5,
  Array = 6,
  Object = 7,
};

struct JsonObjectMember {
  std::string key;
  std::uint32_t value = 0U;
};

struct JsonNode {
  JsonNodeKind kind = JsonNodeKind::Null;
  std::int64_t integer_value = 0;
  bool integer_overflow = false;
  double real_value = 0.0;
  std::string text_value{};
  std::vector<std::uint32_t> array_elements{};
  std::vector<JsonObjectMember> object_members{};
};

struct JsonDocument {
  std::vector<JsonNode> nodes{};
  std::uint32_t root = 0U;

  [[nodiscard]] std::uint32_t AddNode(JsonNode node) {
    nodes.push_back(std::move(node));
    return static_cast<std::uint32_t>(nodes.size() - 1U);
  }
};

struct JsonParseFailure {
  std::size_t error_position = 1U;  // 1-based byte offset
  std::string message{};
};

enum class JsonPathStepKind : std::uint8_t {
  ObjectKey = 0,
  ArrayIndex = 1,
  ArrayAppend = 2,
  ArrayFromEnd = 3,
};

struct JsonPathStep {
  JsonPathStepKind kind = JsonPathStepKind::ObjectKey;
  std::string key{};
  std::size_t index = 0U;
};

struct JsonPath {
  std::vector<JsonPathStep> steps{};
};

enum class JsonMutationMode : std::uint8_t {
  Insert = 0,
  Replace = 1,
  Set = 2,
  ArrayInsert = 3,
};

[[nodiscard]] inline SqlValue MakeJsonTextValue(std::string text) {
  SqlValue value = SqlValue::Text(std::move(text));
  value.set_subtype(kJsonSqlValueSubtype);
  return value;
}

[[nodiscard]] std::expected<JsonDocument, JsonParseFailure> ParseJson(
    std::string_view input, std::uint32_t flags = kParseDefault);

[[nodiscard]] Result<JsonPath> ParseJsonPath(std::string_view path_text);
[[nodiscard]] Result<JsonPath> ParseArrowPath(const SqlValue& rhs);

[[nodiscard]] std::optional<std::uint32_t> EvaluateJsonPath(const JsonDocument& doc,
                                                            const JsonPath& path) noexcept;

[[nodiscard]] Result<std::string> SerializeJson(const JsonDocument& doc, std::uint32_t node_id,
                                                ByteCount max_bytes);
[[nodiscard]] Result<std::string> SerializeJsonPretty(const JsonDocument& doc,
                                                      std::uint32_t node_id,
                                                      std::string_view indent, ByteCount max_bytes);

void AppendJsonEscapedString(std::string& out, std::string_view text);
void AppendJsonPathSegment(std::string& path, std::string_view key);
[[nodiscard]] std::string_view JsonTypeName(JsonNodeKind kind) noexcept;

[[nodiscard]] Result<std::uint32_t> SqlValueToJsonNode(JsonDocument& doc, const SqlValue& value);
[[nodiscard]] Result<SqlValue> JsonNodeToSqlValue(const JsonDocument& doc, std::uint32_t node_id,
                                                  ByteCount max_bytes, bool stamp_subtype = true);
[[nodiscard]] Result<SqlValue> JsonNodeToJsonTextValue(const JsonDocument& doc,
                                                       std::uint32_t node_id, ByteCount max_bytes);
[[nodiscard]] Result<std::string> SqlValueToJsonText(const SqlValue& value, ByteCount max_bytes);
[[nodiscard]] Result<std::string> SqlValueToInputJsonText(const SqlValue& value);

[[nodiscard]] Status ApplyJsonMutation(JsonDocument& doc, const JsonPath& path,
                                       const SqlValue& value, JsonMutationMode mode);
[[nodiscard]] bool ApplyJsonRemove(JsonDocument& doc, const JsonPath& path);
[[nodiscard]] Result<std::uint32_t> ApplyJsonPatch(JsonDocument& target_doc,
                                                   std::uint32_t target_id,
                                                   const JsonDocument& patch_doc,
                                                   std::uint32_t patch_id, std::size_t depth = 0U);

// Scalar functions (registered in CoreFunctionRegistry).
[[nodiscard]] Result<SqlValue> JsonFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonValidFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonErrorPositionFunction(const ScalarFunctionContext& context,
                                                         std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonPrettyFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonArrayFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonObjectFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonArrayLengthFunction(const ScalarFunctionContext& context,
                                                       std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonTypeFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonQuoteFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonExtractFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonArrowFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonDoubleArrowFunction(const ScalarFunctionContext& context,
                                                       std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonInsertFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonReplaceFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonSetFunction(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonArrayInsertFunction(const ScalarFunctionContext& context,
                                                       std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonRemoveFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonPatchFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbArrayFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbObjectFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbExtractFunction(const ScalarFunctionContext& context,
                                                    std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbInsertFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbReplaceFunction(const ScalarFunctionContext& context,
                                                    std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbSetFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbArrayInsertFunction(const ScalarFunctionContext& context,
                                                        std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbRemoveFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JsonbPatchFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);

// Aggregate state helpers for json_group_* / jsonb_group_*.
struct JsonGroupAggregateState {
  std::string buffer{};
  bool has_entry = false;
  std::optional<Error> error{};
};

[[nodiscard]] Status StepJsonGroupArray(JsonGroupAggregateState& state,
                                        const AggregateFunctionContext& context,
                                        std::span<const SqlValue> arguments);
[[nodiscard]] Status StepJsonGroupObject(JsonGroupAggregateState& state,
                                         const AggregateFunctionContext& context,
                                         std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ValueJsonGroupAggregate(const JsonGroupAggregateState& state,
                                                       bool is_object);
[[nodiscard]] Status StepJsonbGroupArray(JsonGroupAggregateState& state,
                                         const AggregateFunctionContext& context,
                                         std::span<const SqlValue> arguments);
[[nodiscard]] Status StepJsonbGroupObject(JsonGroupAggregateState& state,
                                          const AggregateFunctionContext& context,
                                          std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ValueJsonbGroupAggregate(const JsonGroupAggregateState& state,
                                                        bool is_object);

// Built-in eponymous virtual table modules.
[[nodiscard]] std::shared_ptr<VirtualTableModule> CreateJsonEachModule();
[[nodiscard]] std::shared_ptr<VirtualTableModule> CreateJsonTreeModule();

}  // namespace modern_sqlite::json1

#endif  // MODERN_SQLITE_SRC_RUNTIME_JSON1_INTERNAL_HPP_
