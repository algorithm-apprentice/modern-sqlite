#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "json1_internal.hpp"
#include "jsonb_codec.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"

namespace modern_sqlite::json1 {
namespace {

constexpr int kColKey = 0;
constexpr int kColValue = 1;
constexpr int kColType = 2;
constexpr int kColAtom = 3;
constexpr int kColId = 4;
constexpr int kColParent = 5;
constexpr int kColFullkey = 6;
constexpr int kColPath = 7;
constexpr int kColJson = 8;
constexpr int kColRoot = 9;

constexpr unsigned int kMaskHasJson = 1U;
constexpr unsigned int kMaskHasRoot = 2U;

constexpr ByteCount kVtabMaxValueBytes{1'000'000'000U};

struct JsonPathPair {
  std::string fullkey{};
  std::string path{};
};

struct JsonRow {
  SqlValue key{};
  SqlValue value{};
  std::string type{};
  SqlValue atom{};
  std::int64_t id = 0;
  std::optional<std::int64_t> parent{};
  std::string fullkey{};
  std::string path{};
};

[[nodiscard]] VirtualTableSchema MakeJsonTableSchema() {
  return VirtualTableSchema{
      .columns =
          {
              VirtualTableColumnSpec{.name = "key", .declared_type = "ANY", .hidden = false},
              VirtualTableColumnSpec{.name = "value", .declared_type = "ANY", .hidden = false},
              VirtualTableColumnSpec{.name = "type", .declared_type = "TEXT", .hidden = false},
              VirtualTableColumnSpec{.name = "atom", .declared_type = "ANY", .hidden = false},
              VirtualTableColumnSpec{.name = "id", .declared_type = "INTEGER", .hidden = false},
              VirtualTableColumnSpec{.name = "parent", .declared_type = "INTEGER", .hidden = false},
              VirtualTableColumnSpec{.name = "fullkey", .declared_type = "TEXT", .hidden = false},
              VirtualTableColumnSpec{.name = "path", .declared_type = "TEXT", .hidden = false},
              VirtualTableColumnSpec{.name = "json", .declared_type = "TEXT", .hidden = true},
              VirtualTableColumnSpec{.name = "root", .declared_type = "TEXT", .hidden = true},
          },
      .without_rowid = false,
  };
}

[[nodiscard]] Result<JsonRow> BuildJsonRow(const JsonDocument& doc, std::uint32_t node_id,
                                           SqlValue key, std::int64_t row_id,
                                           std::optional<std::int64_t> parent_id,
                                           JsonPathPair paths) {
  const JsonNode& node = doc.nodes[node_id];
  auto sql_val = JsonNodeToSqlValue(doc, node_id, kVtabMaxValueBytes, true);
  if (!sql_val.has_value()) {
    return std::unexpected(std::move(sql_val.error()));
  }
  SqlValue atom;
  if (node.kind != JsonNodeKind::Array && node.kind != JsonNodeKind::Object) {
    atom = sql_val->Clone();
  }
  return JsonRow{
      .key = std::move(key),
      .value = std::move(*sql_val),
      .type = std::string{JsonTypeName(node.kind)},
      .atom = std::move(atom),
      .id = row_id,
      .parent = parent_id,
      .fullkey = std::move(paths.fullkey),
      .path = std::move(paths.path),
  };
}

struct EvaluatedStart {
  std::uint32_t target_id = 0U;
  SqlValue root_key{};
  std::string root_fullkey{"$"};
  std::string root_parent_path{"$"};
};

[[nodiscard]] std::optional<EvaluatedStart> ResolveStartNode(const JsonDocument& doc,
                                                             const JsonPath& path,
                                                             std::string_view raw_root_path) {
  if (doc.nodes.empty()) {
    return std::nullopt;
  }
  std::uint32_t cur = doc.root;
  std::string cur_path{"$"};
  std::string parent_path{"$"};
  SqlValue last_key;
  for (const JsonPathStep& step : path.steps) {
    const JsonNode& node = doc.nodes[cur];
    parent_path = cur_path;
    if (step.kind == JsonPathStepKind::ObjectKey) {
      if (node.kind != JsonNodeKind::Object) {
        return std::nullopt;
      }
      bool found = false;
      for (const JsonObjectMember& member : node.object_members) {
        if (member.key == step.key) {
          cur = member.value;
          last_key = SqlValue::Text(member.key);
          AppendJsonPathSegment(cur_path, member.key);
          found = true;
          break;
        }
      }
      if (!found) {
        return std::nullopt;
      }
    } else if (step.kind == JsonPathStepKind::ArrayIndex ||
               step.kind == JsonPathStepKind::ArrayFromEnd) {
      if (node.kind != JsonNodeKind::Array) {
        return std::nullopt;
      }
      const std::size_t n = node.array_elements.size();
      std::size_t resolved_idx = 0U;
      if (step.kind == JsonPathStepKind::ArrayIndex) {
        if (step.index >= n) {
          return std::nullopt;
        }
        resolved_idx = step.index;
      } else {
        if (step.index == 0U || step.index > n) {
          return std::nullopt;
        }
        resolved_idx = n - step.index;
      }
      cur = node.array_elements[resolved_idx];
      last_key = SqlValue::Integer(static_cast<std::int64_t>(resolved_idx));
      cur_path.push_back('[');
      cur_path.append(std::to_string(resolved_idx));
      cur_path.push_back(']');
    } else {
      return std::nullopt;
    }
  }
  return EvaluatedStart{
      .target_id = cur,
      .root_key = std::move(last_key),
      .root_fullkey = raw_root_path.empty() ? std::move(cur_path) : std::string{raw_root_path},
      .root_parent_path = std::move(parent_path),
  };
}

class JsonVtabCursor final : public VirtualTableCursor {
 public:
  explicit JsonVtabCursor(bool is_tree) noexcept : is_tree_(is_tree) {}

  [[nodiscard]] Status Filter(int idx_num, std::string_view /*idx_str*/,
                              std::span<const SqlValue> args) override try {
    rows_.clear();
    pos_ = 0U;
    json_arg_ = SqlValue{};
    root_arg_ = SqlValue::Text("$");

    const auto mask = static_cast<unsigned int>(idx_num);
    const bool has_json = (mask & kMaskHasJson) != 0U;
    const bool has_root = (mask & kMaskHasRoot) != 0U;
    std::size_t arg_idx = 0U;
    if (!has_json || arg_idx >= args.size()) {
      return {};
    }
    if (args[arg_idx].type() == SqlValueType::Null) {
      return {};
    }
    std::optional<JsonDocument> parsed_doc;
    if (args[arg_idx].type() == SqlValueType::Blob &&
        IsSuperficialJsonb(args[arg_idx].blob_value().value_or(ByteView{}))) {
      const SqlValue& blob_arg = args[arg_idx++];
      json_arg_ = blob_arg.Clone();
      auto decoded = DecodeJsonb(blob_arg.blob_value().value_or(ByteView{}));
      if (!decoded.has_value()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, std::move(decoded.error().message)));
      }
      parsed_doc.emplace(std::move(*decoded));
    } else {
      auto json_text = SqlValueToInputJsonText(args[arg_idx++]);
      if (!json_text.has_value()) {
        return std::unexpected(std::move(json_text.error()));
      }
      json_arg_ = SqlValue::Text(*json_text);
      auto parsed = ParseJson(*json_text, kParseDefault);
      if (!parsed.has_value()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, std::move(parsed.error().message)));
      }
      parsed_doc.emplace(std::move(*parsed));
    }
    const JsonDocument& doc = *parsed_doc;

    JsonPath start_path;
    std::string raw_root_str;
    if (has_root && arg_idx < args.size()) {
      if (args[arg_idx].type() == SqlValueType::Null) {
        root_arg_ = SqlValue{};
        return {};
      }
      if (args[arg_idx].type() == SqlValueType::Blob) {
        const ByteView blob = args[arg_idx].blob_value().value_or(ByteView{});
        raw_root_str.assign(reinterpret_cast<const char*>(blob.data()), blob.size());
      } else {
        const SqlValue path_text = CastValue(args[arg_idx].Clone(), CastTarget::Text);
        raw_root_str.assign(path_text.text_value().value_or(Utf8View{}).bytes());
      }
      root_arg_ = SqlValue::Text(raw_root_str);
      auto parsed_path = ParseJsonPath(raw_root_str);
      if (!parsed_path.has_value()) {
        return std::unexpected(std::move(parsed_path.error()));
      }
      start_path = std::move(*parsed_path);
    }

    auto start = ResolveStartNode(doc, start_path, raw_root_str);
    if (!start.has_value()) {
      return {};
    }

    if (!is_tree_) {
      const JsonNode& target = doc.nodes[start->target_id];
      if (target.kind == JsonNodeKind::Array) {
        rows_.reserve(target.array_elements.size());
        for (std::size_t i = 0U; i < target.array_elements.size(); ++i) {
          std::string fk = start->root_fullkey;
          fk.push_back('[');
          fk.append(std::to_string(i));
          fk.push_back(']');
          auto row = BuildJsonRow(
              doc, target.array_elements[i], SqlValue::Integer(static_cast<std::int64_t>(i)),
              static_cast<std::int64_t>(i) + 1, std::nullopt,
              JsonPathPair{.fullkey = std::move(fk), .path = start->root_fullkey});
          if (!row.has_value()) {
            return std::unexpected(std::move(row.error()));
          }
          rows_.push_back(std::move(*row));
        }
      } else if (target.kind == JsonNodeKind::Object) {
        rows_.reserve(target.object_members.size());
        for (std::size_t i = 0U; i < target.object_members.size(); ++i) {
          std::string fk = start->root_fullkey;
          AppendJsonPathSegment(fk, target.object_members[i].key);
          auto row = BuildJsonRow(
              doc, target.object_members[i].value, SqlValue::Text(target.object_members[i].key),
              static_cast<std::int64_t>(i) + 1, std::nullopt,
              JsonPathPair{.fullkey = std::move(fk), .path = start->root_fullkey});
          if (!row.has_value()) {
            return std::unexpected(std::move(row.error()));
          }
          rows_.push_back(std::move(*row));
        }
      } else {
        auto row =
            BuildJsonRow(doc, start->target_id, SqlValue{}, 0, std::nullopt,
                         JsonPathPair{.fullkey = start->root_fullkey, .path = start->root_fullkey});
        if (!row.has_value()) {
          return std::unexpected(std::move(row.error()));
        }
        rows_.push_back(std::move(*row));
      }
      return {};
    }

    // Iterative pre-order DFS for json_tree (depth bounded by kJsonMaxDepth during parse).
    struct Frame {
      std::uint32_t node_id = 0U;
      SqlValue key{};
      std::optional<std::int64_t> parent_id{};
      std::string fullkey{};
      std::string path{};
    };
    std::vector<Frame> stack;
    stack.push_back(Frame{
        .node_id = start->target_id,
        .key = std::move(start->root_key),
        .parent_id = std::nullopt,
        .fullkey = std::move(start->root_fullkey),
        .path = std::move(start->root_parent_path),
    });
    std::int64_t next_id = 0;
    while (!stack.empty()) {
      Frame frame = std::move(stack.back());
      stack.pop_back();
      const std::int64_t cur_id = next_id++;
      auto row =
          BuildJsonRow(doc, frame.node_id, std::move(frame.key), cur_id, frame.parent_id,
                       JsonPathPair{.fullkey = frame.fullkey, .path = std::move(frame.path)});
      if (!row.has_value()) {
        return std::unexpected(std::move(row.error()));
      }
      rows_.push_back(std::move(*row));

      const JsonNode& node = doc.nodes[frame.node_id];
      if (node.kind == JsonNodeKind::Array) {
        for (std::size_t idx = node.array_elements.size(); idx > 0U; --idx) {
          const std::size_t i = idx - 1U;
          std::string child_fk = frame.fullkey;
          child_fk.push_back('[');
          child_fk.append(std::to_string(i));
          child_fk.push_back(']');
          stack.push_back(Frame{
              .node_id = node.array_elements[i],
              .key = SqlValue::Integer(static_cast<std::int64_t>(i)),
              .parent_id = cur_id,
              .fullkey = std::move(child_fk),
              .path = frame.fullkey,
          });
        }
      } else if (node.kind == JsonNodeKind::Object) {
        for (std::size_t idx = node.object_members.size(); idx > 0U; --idx) {
          const std::size_t i = idx - 1U;
          std::string child_fk = frame.fullkey;
          AppendJsonPathSegment(child_fk, node.object_members[i].key);
          stack.push_back(Frame{
              .node_id = node.object_members[i].value,
              .key = SqlValue::Text(node.object_members[i].key),
              .parent_id = cur_id,
              .fullkey = std::move(child_fk),
              .path = frame.fullkey,
          });
        }
      }
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Next() override {
    if (pos_ < rows_.size()) {
      ++pos_;
    }
    return {};
  }

  [[nodiscard]] bool Eof() const noexcept override { return pos_ >= rows_.size(); }

  [[nodiscard]] Result<SqlValue> Column(std::size_t column_index) override try {
    if (pos_ >= rows_.size()) {
      return SqlValue{};
    }
    const JsonRow& r = rows_[pos_];
    switch (static_cast<int>(column_index)) {
      case kColKey:
        return r.key.Clone();
      case kColValue:
        return r.value.Clone();
      case kColType:
        return SqlValue::Text(r.type);
      case kColAtom:
        return r.atom.Clone();
      case kColId:
        return SqlValue::Integer(r.id);
      case kColParent:
        return r.parent.has_value() ? SqlValue::Integer(*r.parent) : SqlValue{};
      case kColFullkey:
        return SqlValue::Text(r.fullkey);
      case kColPath:
        return SqlValue::Text(r.path);
      case kColJson:
        return json_arg_.Clone();
      case kColRoot:
        return root_arg_.Clone();
      default:
        return SqlValue{};
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Result<std::int64_t> Rowid() override {
    if (pos_ >= rows_.size()) {
      return std::int64_t{0};
    }
    return rows_[pos_].id;
  }

 private:
  bool is_tree_ = false;
  std::vector<JsonRow> rows_{};
  std::size_t pos_ = 0U;
  SqlValue json_arg_{};
  SqlValue root_arg_{};
};

class JsonVtab final : public VirtualTable {
 public:
  explicit JsonVtab(bool is_tree) : is_tree_(is_tree), schema_(MakeJsonTableSchema()) {}

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override try {
    info.constraint_usage.assign(info.constraints.size(), VirtualTableConstraintUsage{});
    std::optional<std::size_t> json_idx;
    std::optional<std::size_t> root_idx;
    bool unusable_hidden_eq = false;
    for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
      const auto& c = info.constraints[i];
      if (c.op != VirtualTableConstraintOp::Eq) {
        continue;
      }
      if (c.column == kColJson) {
        if (!c.usable) {
          unusable_hidden_eq = true;
        } else if (!json_idx.has_value()) {
          json_idx = i;
        }
      } else if (c.column == kColRoot) {
        if (!c.usable) {
          unusable_hidden_eq = true;
        } else if (!root_idx.has_value()) {
          root_idx = i;
        }
      }
    }
    if (unusable_hidden_eq) {
      return std::unexpected(
          Error::Create(ErrorCode::Constraint, "hidden json/root constraint is not usable"));
    }
    unsigned int mask = 0U;
    int next_argv = 1;
    if (json_idx.has_value()) {
      mask |= kMaskHasJson;
      info.constraint_usage[*json_idx] =
          VirtualTableConstraintUsage{.argv_index = next_argv++, .omit = true};
    }
    if (root_idx.has_value()) {
      mask |= kMaskHasRoot;
      info.constraint_usage[*root_idx] =
          VirtualTableConstraintUsage{.argv_index = next_argv++, .omit = true};
    }
    info.idx_num = static_cast<int>(mask);
    if (!json_idx.has_value()) {
      info.estimated_cost = 1e12;
      info.estimated_rows = 1000;
    } else {
      info.estimated_cost = is_tree_ ? 50.0 : 25.0;
      info.estimated_rows = is_tree_ ? 50 : 25;
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override try {
    return std::make_unique<JsonVtabCursor>(is_tree_);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

 private:
  bool is_tree_ = false;
  VirtualTableSchema schema_;
};

class JsonVtabModule final : public VirtualTableModule {
 public:
  JsonVtabModule(std::string_view module_name, bool is_tree) noexcept
      : name_(module_name), is_tree_(is_tree) {}

  [[nodiscard]] std::string_view name() const noexcept override { return name_; }
  [[nodiscard]] bool supports_create() const noexcept override { return false; }
  [[nodiscard]] bool is_eponymous() const noexcept override { return true; }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Create(
      std::string_view /*db_name*/, std::string_view /*table_name*/,
      std::span<const std::string_view> /*args*/) override {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, std::string{name_} + " is eponymous-only"));
  }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Connect(
      std::string_view /*db_name*/, std::string_view /*table_name*/,
      std::span<const std::string_view> /*args*/) override try {
    return std::make_shared<JsonVtab>(is_tree_);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

 private:
  std::string_view name_;
  bool is_tree_ = false;
};

}  // namespace

std::shared_ptr<VirtualTableModule> CreateJsonEachModule() {
  return std::make_shared<JsonVtabModule>("json_each", false);
}

std::shared_ptr<VirtualTableModule> CreateJsonTreeModule() {
  return std::make_shared<JsonVtabModule>("json_tree", true);
}

}  // namespace modern_sqlite::json1
