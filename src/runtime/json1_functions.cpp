#include <cstddef>
#include <cstdint>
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

[[nodiscard]] Error JsonFnError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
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
        return std::unexpected(JsonFnError(ErrorCode::Generic, std::move(decoded.error().message)));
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
    return std::unexpected(JsonFnError(ErrorCode::Generic, std::move(parsed.error().message)));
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
    return std::unexpected(JsonFnError(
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
    return std::unexpected(JsonFnError(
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
    return std::unexpected(JsonFnError(ErrorCode::Generic, "wrong number of arguments"));
  }
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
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
    return std::unexpected(JsonFnError(ErrorCode::Generic, "wrong number of arguments to json()"));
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_valid()"));
  }
  std::uint32_t flags = kParseAllowRfc8259;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return std::unexpected(JsonFnError(
          ErrorCode::Generic, "FLAGS parameter to json_valid() must be between 1 and 15"));
    }
    const SqlValue numeric = CastValue(arguments[1].Clone(), CastTarget::Integer);
    const std::int64_t raw_flags = numeric.integer_value().value_or(0);
    if (raw_flags < 1 || raw_flags > 15) {
      return std::unexpected(JsonFnError(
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_error_position()"));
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_pretty()"));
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
      return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
    }
    out.append(*elem);
  }
  if (out.size() >= kJsonMaxOutputBytes.value()) {
    return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
  }
  out.push_back(']');
  return MakeJsonTextValue(std::move(out));
}

Result<SqlValue> JsonObjectFunction(const ScalarFunctionContext& /*context*/,
                                    std::span<const SqlValue> arguments) {
  if ((arguments.size() % 2U) != 0U) {
    return std::unexpected(
        JsonFnError(ErrorCode::Generic, "json_object() requires an even number of arguments"));
  }
  std::string out;
  out.push_back('{');
  for (std::size_t i = 0U; i < arguments.size(); i += 2U) {
    if (arguments[i].type() != SqlValueType::Text) {
      return std::unexpected(JsonFnError(ErrorCode::Generic, "json_object() labels must be TEXT"));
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
      return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
    }
    out.append(*val);
  }
  if (out.size() >= kJsonMaxOutputBytes.value()) {
    return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
  }
  out.push_back('}');
  return MakeJsonTextValue(std::move(out));
}

Result<SqlValue> JsonArrayLengthFunction(const ScalarFunctionContext& /*context*/,
                                         std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments.size() > 2U) {
    return std::unexpected(
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_array_length()"));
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_type()"));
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_quote()"));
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
        return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
      }
      out.append(*elem);
    }
  }
  if (out.size() >= kJsonMaxOutputBytes.value()) {
    return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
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
    return std::unexpected(JsonFnError(ErrorCode::Generic, "wrong number of arguments to jsonb()"));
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
      return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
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
        JsonFnError(ErrorCode::Generic, "jsonb_object() requires an even number of arguments"));
  }
  std::string body;
  for (std::size_t i = 0U; i < arguments.size(); i += 2U) {
    if (arguments[i].type() != SqlValueType::Text) {
      return std::unexpected(JsonFnError(ErrorCode::Generic, "json_object() labels must be TEXT"));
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
      return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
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
        return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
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
        return std::unexpected(JsonFnError(ErrorCode::TooLarge, "string or blob too big"));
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_group_array()");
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
    state.error = JsonFnError(ErrorCode::TooLarge, "string or blob too big");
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to json_group_object()");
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
    state.error = JsonFnError(ErrorCode::TooLarge, "string or blob too big");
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to jsonb_group_array()");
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
    state.error = JsonFnError(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  const std::size_t next_payload = state.buffer.size() + view.size();
  const std::size_t hdr_size = JsonbHeaderSize(next_payload);
  if (hdr_size > limit - next_payload) {
    state.error = JsonFnError(ErrorCode::TooLarge, "string or blob too big");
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
        JsonFnError(ErrorCode::Generic, "wrong number of arguments to jsonb_group_object()");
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
    state.error = JsonFnError(ErrorCode::TooLarge, "string or blob too big");
    return std::unexpected(*state.error);
  }
  const std::size_t next_payload = state.buffer.size() + key_bytes->size() + val_view.size();
  const std::size_t hdr_size = JsonbHeaderSize(next_payload);
  if (hdr_size > limit - next_payload) {
    state.error = JsonFnError(ErrorCode::TooLarge, "string or blob too big");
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
