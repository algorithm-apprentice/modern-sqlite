#include "modern_sqlite/runtime/virtual_table.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fts5_vtab.hpp"
#include "json1_internal.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] bool IsIdentStart(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u >= 0x80U;
}

[[nodiscard]] bool IsIdentChar(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return IsIdentStart(ch) || (u >= '0' && u <= '9') || u == '$';
}

struct SchemaToken {
  std::string text{};
  bool quoted = false;
  char punct = '\0';
};

[[nodiscard]] Result<std::vector<SchemaToken>> TokenizeSchemaSql(std::string_view sql) try {
  std::vector<SchemaToken> tokens;
  std::size_t i = 0U;
  while (i < sql.size()) {
    if (IsAsciiSpace(sql[i])) {
      ++i;
      continue;
    }
    if (sql[i] == '-' && i + 1U < sql.size() && sql[i + 1U] == '-') {
      i += 2U;
      while (i < sql.size() && sql[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (sql[i] == '/' && i + 1U < sql.size() && sql[i + 1U] == '*') {
      i += 2U;
      while (i + 1U < sql.size() && !(sql[i] == '*' && sql[i + 1U] == '/')) {
        ++i;
      }
      if (i + 1U >= sql.size()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "unterminated comment in virtual table schema"));
      }
      i += 2U;
      continue;
    }
    if (sql[i] == '"' || sql[i] == '`' || sql[i] == '\'') {
      const char quote = sql[i++];
      std::string content;
      bool closed = false;
      while (i < sql.size()) {
        if (sql[i] == quote) {
          ++i;
          if (i < sql.size() && sql[i] == quote) {
            content.push_back(quote);
            ++i;
            continue;
          }
          closed = true;
          break;
        }
        content.push_back(sql[i++]);
      }
      if (!closed) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "unterminated quoted identifier in vtab schema"));
      }
      tokens.push_back(SchemaToken{.text = std::move(content), .quoted = true, .punct = '\0'});
      continue;
    }
    if (sql[i] == '[') {
      ++i;
      const std::size_t start = i;
      while (i < sql.size() && sql[i] != ']') {
        ++i;
      }
      if (i >= sql.size()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "unterminated bracketed identifier in vtab schema"));
      }
      tokens.push_back(SchemaToken{
          .text = std::string{sql.substr(start, i - start)},
          .quoted = true,
          .punct = '\0',
      });
      ++i;
      continue;
    }
    if (IsIdentChar(sql[i])) {
      const std::size_t start = i;
      while (i < sql.size() && IsIdentChar(sql[i])) {
        ++i;
      }
      tokens.push_back(SchemaToken{
          .text = std::string{sql.substr(start, i - start)},
          .quoted = false,
          .punct = '\0',
      });
      continue;
    }
    tokens.push_back(
        SchemaToken{.text = std::string{1U, sql[i]}, .quoted = false, .punct = sql[i]});
    ++i;
  }
  return tokens;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] bool IsTableConstraintStart(const SchemaToken& tok) noexcept {
  if (tok.quoted || tok.punct != '\0') {
    return false;
  }
  return EqualAsciiCaseInsensitive(tok.text, "CONSTRAINT") ||
         EqualAsciiCaseInsensitive(tok.text, "PRIMARY") ||
         EqualAsciiCaseInsensitive(tok.text, "UNIQUE") ||
         EqualAsciiCaseInsensitive(tok.text, "CHECK") ||
         EqualAsciiCaseInsensitive(tok.text, "FOREIGN");
}

[[nodiscard]] bool IsColumnConstraintKeyword(std::string_view word) noexcept {
  return EqualAsciiCaseInsensitive(word, "CONSTRAINT") ||
         EqualAsciiCaseInsensitive(word, "PRIMARY") || EqualAsciiCaseInsensitive(word, "NOT") ||
         EqualAsciiCaseInsensitive(word, "NULL") || EqualAsciiCaseInsensitive(word, "UNIQUE") ||
         EqualAsciiCaseInsensitive(word, "CHECK") || EqualAsciiCaseInsensitive(word, "DEFAULT") ||
         EqualAsciiCaseInsensitive(word, "COLLATE") ||
         EqualAsciiCaseInsensitive(word, "REFERENCES") ||
         EqualAsciiCaseInsensitive(word, "GENERATED") || EqualAsciiCaseInsensitive(word, "AS") ||
         EqualAsciiCaseInsensitive(word, "HIDDEN");
}

// ============================================================================
// Built-in generate_series(start [, stop [, step]]) Eponymous Virtual Table
// ============================================================================

constexpr std::int64_t kGenerateSeriesDefaultStop = std::int64_t{4'294'967'295};
constexpr std::uint32_t kGsHasStart = 1U;
constexpr std::uint32_t kGsHasStop = 2U;
constexpr std::uint32_t kGsHasStep = 4U;
constexpr std::uint32_t kGsDesc = 8U;
constexpr std::uint32_t kGsHasValEq = 16U;
constexpr std::uint32_t kGsHasValGe = 32U;
constexpr std::uint32_t kGsHasValGt = 64U;
constexpr std::uint32_t kGsHasValLe = 128U;
constexpr std::uint32_t kGsHasValLt = 256U;
constexpr std::uint32_t kGsAsc = 512U;

[[nodiscard]] std::optional<std::int64_t> CoerceToInteger(const SqlValue& val) noexcept {
  if (val.type() == SqlValueType::Null) {
    return std::nullopt;
  }
  if (const auto iv = val.integer_value(); iv.has_value()) {
    return iv;
  }
  try {
    const SqlValue coerced = CastValue(val.Clone(), CastTarget::Integer);
    return coerced.integer_value();
  } catch (...) {
    return std::nullopt;
  }
}

void ApplyValueRangeBound(const SqlValue& val, VirtualTableConstraintOp op,
                          std::optional<std::int64_t>& min_bound,
                          std::optional<std::int64_t>& max_bound, bool& eof) noexcept {
  const auto update_min = [&](std::int64_t bound) {
    min_bound = min_bound.has_value() ? std::max(*min_bound, bound) : bound;
  };
  const auto update_max = [&](std::int64_t bound) {
    max_bound = max_bound.has_value() ? std::min(*max_bound, bound) : bound;
  };

  if (val.type() == SqlValueType::Null) {
    eof = true;
    return;
  }
  // In SQLite's storage-class ordering, every INTEGER is strictly less than every TEXT/BLOB.
  if (val.type() == SqlValueType::Text || val.type() == SqlValueType::Blob) {
    if (op == VirtualTableConstraintOp::Eq || op == VirtualTableConstraintOp::Gt ||
        op == VirtualTableConstraintOp::Ge) {
      eof = true;
    }
    return;
  }
  if (const auto iv = val.integer_value(); iv.has_value()) {
    switch (op) {
      case VirtualTableConstraintOp::Eq:
        update_min(*iv);
        update_max(*iv);
        break;
      case VirtualTableConstraintOp::Ge:
        update_min(*iv);
        break;
      case VirtualTableConstraintOp::Gt:
        if (*iv == (std::numeric_limits<std::int64_t>::max)()) {
          eof = true;
        } else {
          update_min(*iv + 1);
        }
        break;
      case VirtualTableConstraintOp::Le:
        update_max(*iv);
        break;
      case VirtualTableConstraintOp::Lt:
        if (*iv == (std::numeric_limits<std::int64_t>::min)()) {
          eof = true;
        } else {
          update_max(*iv - 1);
        }
        break;
      default:
        break;
    }
    return;
  }

  // Exact IEEE-754 REAL comparisons against 64-bit signed integers.
  const double d = val.real_value().value_or(0.0);
  if (std::isnan(d)) {
    eof = true;
    return;
  }
  constexpr double kMinInt64AsDouble = -9223372036854775808.0;  // -2^63 (exact)
  constexpr double kMaxInt64PlusOne = 9223372036854775808.0;    // +2^63 (exact)
  if (d >= kMaxInt64PlusOne) {
    if (op == VirtualTableConstraintOp::Eq || op == VirtualTableConstraintOp::Gt ||
        op == VirtualTableConstraintOp::Ge) {
      eof = true;
    }
    return;
  }
  if (d < kMinInt64AsDouble) {
    if (op == VirtualTableConstraintOp::Eq || op == VirtualTableConstraintOp::Lt ||
        op == VirtualTableConstraintOp::Le) {
      eof = true;
    }
    return;
  }

  const double floored = std::floor(d);
  const double ceiled = std::ceil(d);
  const bool is_exact_int = (floored == d);
  const auto floor_i = static_cast<std::int64_t>(floored);
  if (op == VirtualTableConstraintOp::Eq) {
    if (!is_exact_int) {
      eof = true;
    } else {
      update_min(floor_i);
      update_max(floor_i);
    }
  } else if (op == VirtualTableConstraintOp::Le) {
    update_max(floor_i);
  } else if (op == VirtualTableConstraintOp::Lt) {
    if (is_exact_int) {
      if (floor_i == (std::numeric_limits<std::int64_t>::min)()) {
        eof = true;
      } else {
        update_max(floor_i - 1);
      }
    } else {
      update_max(floor_i);
    }
  } else if (op == VirtualTableConstraintOp::Ge) {
    if (ceiled >= kMaxInt64PlusOne) {
      eof = true;
    } else {
      update_min(static_cast<std::int64_t>(ceiled));
    }
  } else if (op == VirtualTableConstraintOp::Gt) {
    if (floor_i == (std::numeric_limits<std::int64_t>::max)()) {
      eof = true;
    } else {
      update_min(floor_i + 1);
    }
  }
}

class GenerateSeriesCursor final : public VirtualTableCursor {
 public:
  [[nodiscard]] Status Filter(int idx_num, std::string_view,
                              std::span<const SqlValue> args) override {
    const auto flags = static_cast<std::uint32_t>(idx_num);
    eof_ = false;
    has_null_arg_ = false;
    start_ = 0;
    stop_ = kGenerateSeriesDefaultStop;
    step_ = 1;
    const bool force_desc = (flags & kGsDesc) != 0U;
    const bool force_asc = (flags & kGsAsc) != 0U;

    std::size_t arg_pos = 0U;
    const auto next_int = [&]() -> std::optional<std::int64_t> {
      if (arg_pos >= args.size()) {
        return std::nullopt;
      }
      const SqlValue& v = args[arg_pos++];
      if (v.type() == SqlValueType::Null) {
        has_null_arg_ = true;
        return std::nullopt;
      }
      return CoerceToInteger(v);
    };
    const auto next_val = [&]() -> const SqlValue* {
      return arg_pos < args.size() ? &args[arg_pos++] : nullptr;
    };

    if ((flags & kGsHasStart) != 0U) {
      if (const auto v = next_int(); v.has_value()) {
        start_ = *v;
      }
    }
    if ((flags & kGsHasStop) != 0U) {
      if (const auto v = next_int(); v.has_value()) {
        stop_ = *v;
      }
    }
    if ((flags & kGsHasStep) != 0U) {
      if (const auto v = next_int(); v.has_value()) {
        step_ = *v;
      }
    }
    if (step_ == 0) {
      step_ = 1;
    }

    std::optional<std::int64_t> min_bound;
    std::optional<std::int64_t> max_bound;
    if ((flags & kGsHasValEq) != 0U) {
      if (const SqlValue* v = next_val(); v != nullptr) {
        ApplyValueRangeBound(*v, VirtualTableConstraintOp::Eq, min_bound, max_bound, eof_);
      }
    }
    if ((flags & kGsHasValGe) != 0U) {
      if (const SqlValue* v = next_val(); v != nullptr) {
        ApplyValueRangeBound(*v, VirtualTableConstraintOp::Ge, min_bound, max_bound, eof_);
      }
    }
    if ((flags & kGsHasValGt) != 0U) {
      if (const SqlValue* v = next_val(); v != nullptr) {
        ApplyValueRangeBound(*v, VirtualTableConstraintOp::Gt, min_bound, max_bound, eof_);
      }
    }
    if ((flags & kGsHasValLe) != 0U) {
      if (const SqlValue* v = next_val(); v != nullptr) {
        ApplyValueRangeBound(*v, VirtualTableConstraintOp::Le, min_bound, max_bound, eof_);
      }
    }
    if ((flags & kGsHasValLt) != 0U) {
      if (const SqlValue* v = next_val(); v != nullptr) {
        ApplyValueRangeBound(*v, VirtualTableConstraintOp::Lt, min_bound, max_bound, eof_);
      }
    }

    if (has_null_arg_ || eof_) {
      eof_ = true;
      return {};
    }

    // Compute inclusive [lo, hi] range along the arithmetic progression using unsigned magnitude
    // so full 64-bit signed range (including step == INT64_MIN) is exact without overflow.
    if (step_ > 0) {
      if (start_ > stop_) {
        eof_ = true;
        return {};
      }
      const auto span = static_cast<std::uint64_t>(stop_) - static_cast<std::uint64_t>(start_);
      const auto ustep = static_cast<std::uint64_t>(step_);
      const std::uint64_t count_minus_one = span / ustep;
      const auto seq_last =
          static_cast<std::int64_t>(static_cast<std::uint64_t>(start_) + count_minus_one * ustep);

      std::int64_t lo = start_;
      std::int64_t hi = seq_last;
      if (min_bound.has_value() && *min_bound > lo) {
        if (*min_bound > hi) {
          eof_ = true;
          return {};
        }
        const auto diff =
            static_cast<std::uint64_t>(*min_bound) - static_cast<std::uint64_t>(start_);
        const std::uint64_t k = (diff / ustep) + ((diff % ustep) != 0U ? 1U : 0U);
        lo = static_cast<std::int64_t>(static_cast<std::uint64_t>(start_) + k * ustep);
      }
      if (max_bound.has_value() && *max_bound < hi) {
        if (*max_bound < lo) {
          eof_ = true;
          return {};
        }
        const auto diff =
            static_cast<std::uint64_t>(*max_bound) - static_cast<std::uint64_t>(start_);
        const std::uint64_t k = diff / ustep;
        hi = static_cast<std::int64_t>(static_cast<std::uint64_t>(start_) + k * ustep);
      }
      if (lo > hi) {
        eof_ = true;
        return {};
      }
      eff_asc_ = !force_desc;
      eff_start_ = eff_asc_ ? lo : hi;
      eff_stop_ = eff_asc_ ? hi : lo;
      eff_ustep_ = ustep;
    } else {
      if (start_ < stop_) {
        eof_ = true;
        return {};
      }
      const auto span = static_cast<std::uint64_t>(start_) - static_cast<std::uint64_t>(stop_);
      const auto ustep = static_cast<std::uint64_t>(0ULL - static_cast<std::uint64_t>(step_));
      const std::uint64_t count_minus_one = span / ustep;
      const auto seq_last =
          static_cast<std::int64_t>(static_cast<std::uint64_t>(start_) - count_minus_one * ustep);

      std::int64_t lo = seq_last;
      std::int64_t hi = start_;
      if (min_bound.has_value() && *min_bound > lo) {
        if (*min_bound > hi) {
          eof_ = true;
          return {};
        }
        const auto diff =
            static_cast<std::uint64_t>(start_) - static_cast<std::uint64_t>(*min_bound);
        const std::uint64_t k = diff / ustep;
        lo = static_cast<std::int64_t>(static_cast<std::uint64_t>(start_) - k * ustep);
      }
      if (max_bound.has_value() && *max_bound < hi) {
        if (*max_bound < lo) {
          eof_ = true;
          return {};
        }
        const auto diff =
            static_cast<std::uint64_t>(start_) - static_cast<std::uint64_t>(*max_bound);
        const std::uint64_t k = (diff / ustep) + ((diff % ustep) != 0U ? 1U : 0U);
        hi = static_cast<std::int64_t>(static_cast<std::uint64_t>(start_) - k * ustep);
      }
      if (lo > hi) {
        eof_ = true;
        return {};
      }
      eff_asc_ = force_asc;
      eff_start_ = eff_asc_ ? lo : hi;
      eff_stop_ = eff_asc_ ? hi : lo;
      eff_ustep_ = ustep;
    }

    current_ = eff_start_;
    rowid_ = 1;
    return {};
  }

  [[nodiscard]] Status Next() override {
    if (eof_) {
      return {};
    }
    if (current_ == eff_stop_) {
      eof_ = true;
      return {};
    }
    if (eff_asc_) {
      const auto dist =
          static_cast<std::uint64_t>(eff_stop_) - static_cast<std::uint64_t>(current_);
      if (dist < eff_ustep_) {
        eof_ = true;
        return {};
      }
      current_ = static_cast<std::int64_t>(static_cast<std::uint64_t>(current_) + eff_ustep_);
    } else {
      const auto dist =
          static_cast<std::uint64_t>(current_) - static_cast<std::uint64_t>(eff_stop_);
      if (dist < eff_ustep_) {
        eof_ = true;
        return {};
      }
      current_ = static_cast<std::int64_t>(static_cast<std::uint64_t>(current_) - eff_ustep_);
    }
    ++rowid_;
    return {};
  }

  [[nodiscard]] bool Eof() const noexcept override { return eof_; }

  [[nodiscard]] Result<SqlValue> Column(std::size_t column_index) override {
    switch (column_index) {
      case 0U:
        return SqlValue::Integer(current_);
      case 1U:
        return SqlValue::Integer(start_);
      case 2U:
        return SqlValue::Integer(stop_);
      case 3U:
        return SqlValue::Integer(step_);
      default:
        return SqlValue{};
    }
  }

  [[nodiscard]] Result<std::int64_t> Rowid() override { return rowid_; }

 private:
  bool eof_ = true;
  bool has_null_arg_ = false;
  bool eff_asc_ = true;
  std::int64_t start_ = 0;
  std::int64_t stop_ = kGenerateSeriesDefaultStop;
  std::int64_t step_ = 1;
  std::int64_t eff_start_ = 0;
  std::int64_t eff_stop_ = 0;
  std::uint64_t eff_ustep_ = 1U;
  std::int64_t current_ = 0;
  std::int64_t rowid_ = 0;
};

class GenerateSeriesTable final : public VirtualTable {
 public:
  GenerateSeriesTable() {
    schema_.columns = {
        VirtualTableColumnSpec{.name = "value", .declared_type = std::nullopt, .hidden = false},
        VirtualTableColumnSpec{.name = "start", .declared_type = std::nullopt, .hidden = true},
        VirtualTableColumnSpec{.name = "stop", .declared_type = std::nullopt, .hidden = true},
        VirtualTableColumnSpec{.name = "step", .declared_type = std::nullopt, .hidden = true},
    };
  }

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override {
    info.constraint_usage.assign(info.constraints.size(), VirtualTableConstraintUsage{});
    int start_idx = -1;
    int stop_idx = -1;
    int step_idx = -1;
    int val_eq_idx = -1;
    int val_ge_idx = -1;
    int val_gt_idx = -1;
    int val_le_idx = -1;
    int val_lt_idx = -1;
    bool has_unusable_hidden = false;

    for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
      const auto& c = info.constraints[i];
      if (!c.usable) {
        if (c.column >= 1 && c.column <= 3 && c.op == VirtualTableConstraintOp::Eq) {
          has_unusable_hidden = true;
        }
        continue;
      }
      if (c.op == VirtualTableConstraintOp::Eq) {
        if (c.column == 1 && start_idx < 0) {
          start_idx = static_cast<int>(i);
        } else if (c.column == 2 && stop_idx < 0) {
          stop_idx = static_cast<int>(i);
        } else if (c.column == 3 && step_idx < 0) {
          step_idx = static_cast<int>(i);
        } else if (c.column == 0 && val_eq_idx < 0) {
          val_eq_idx = static_cast<int>(i);
        }
      } else if (c.column == 0) {
        if (c.op == VirtualTableConstraintOp::Ge && val_ge_idx < 0) {
          val_ge_idx = static_cast<int>(i);
        } else if (c.op == VirtualTableConstraintOp::Gt && val_gt_idx < 0) {
          val_gt_idx = static_cast<int>(i);
        } else if (c.op == VirtualTableConstraintOp::Le && val_le_idx < 0) {
          val_le_idx = static_cast<int>(i);
        } else if (c.op == VirtualTableConstraintOp::Lt && val_lt_idx < 0) {
          val_lt_idx = static_cast<int>(i);
        }
      }
    }

    if (has_unusable_hidden) {
      return std::unexpected(
          Error::Create(ErrorCode::Constraint, "generate_series hidden constraint is not usable"));
    }

    std::uint32_t idx_flags = 0U;
    int next_arg = 1;
    struct GsArgBind {
      int constraint_index = -1;
      std::uint32_t flag = 0U;
      bool omit = false;
    };
    const auto bind_arg = [&](GsArgBind spec) {
      if (spec.constraint_index >= 0) {
        idx_flags |= spec.flag;
        info.constraint_usage[static_cast<std::size_t>(spec.constraint_index)].argv_index =
            next_arg++;
        info.constraint_usage[static_cast<std::size_t>(spec.constraint_index)].omit = spec.omit;
      }
    };
    bind_arg(GsArgBind{.constraint_index = start_idx, .flag = kGsHasStart, .omit = true});
    bind_arg(GsArgBind{.constraint_index = stop_idx, .flag = kGsHasStop, .omit = true});
    bind_arg(GsArgBind{.constraint_index = step_idx, .flag = kGsHasStep, .omit = true});
    bind_arg(GsArgBind{.constraint_index = val_eq_idx, .flag = kGsHasValEq, .omit = false});
    bind_arg(GsArgBind{.constraint_index = val_ge_idx, .flag = kGsHasValGe, .omit = false});
    bind_arg(GsArgBind{.constraint_index = val_gt_idx, .flag = kGsHasValGt, .omit = false});
    bind_arg(GsArgBind{.constraint_index = val_le_idx, .flag = kGsHasValLe, .omit = false});
    bind_arg(GsArgBind{.constraint_index = val_lt_idx, .flag = kGsHasValLt, .omit = false});

    if (info.order_by.size() == 1U && info.order_by[0].column == 0) {
      info.order_by_consumed = true;
      idx_flags |= info.order_by[0].desc ? kGsDesc : kGsAsc;
    }

    info.idx_num = static_cast<int>(idx_flags);
    if ((idx_flags & (kGsHasStart | kGsHasStop)) == (kGsHasStart | kGsHasStop)) {
      info.estimated_cost = 100.0;
      info.estimated_rows = 1000;
    } else {
      info.estimated_cost = 1'000'000.0;
      info.estimated_rows = 1'000'000;
    }
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override {
    try {
      return std::make_unique<GenerateSeriesCursor>();
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

 private:
  VirtualTableSchema schema_{};
};

class GenerateSeriesModule final : public VirtualTableModule {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return "generate_series"; }
  [[nodiscard]] bool supports_create() const noexcept override { return false; }
  [[nodiscard]] bool is_eponymous() const noexcept override { return true; }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Create(
      std::string_view, std::string_view, std::span<const std::string_view>) override {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "generate_series is an eponymous-only virtual table"));
  }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Connect(
      std::string_view, std::string_view, std::span<const std::string_view>) override {
    try {
      return std::make_shared<GenerateSeriesTable>();
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

}  // namespace

Result<VirtualTableSchema> ParseVirtualTableSchemaSql(std::string_view sql) try {
  auto tokenized = TokenizeSchemaSql(sql);
  if (!tokenized.has_value()) {
    return std::unexpected(std::move(tokenized.error()));
  }
  const auto& tokens = *tokenized;
  std::size_t pos = 0U;
  if (pos >= tokens.size() || tokens[pos].quoted ||
      !EqualAsciiCaseInsensitive(tokens[pos].text, "CREATE")) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "virtual table schema must begin with CREATE TABLE"));
  }
  ++pos;
  if (pos < tokens.size() && !tokens[pos].quoted &&
      (EqualAsciiCaseInsensitive(tokens[pos].text, "TEMP") ||
       EqualAsciiCaseInsensitive(tokens[pos].text, "TEMPORARY"))) {
    ++pos;
  }
  if (pos >= tokens.size() || tokens[pos].quoted ||
      !EqualAsciiCaseInsensitive(tokens[pos].text, "TABLE")) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "virtual table schema must declare CREATE TABLE"));
  }
  ++pos;
  if (pos + 2U < tokens.size() && !tokens[pos].quoted &&
      EqualAsciiCaseInsensitive(tokens[pos].text, "IF") && !tokens[pos + 1U].quoted &&
      EqualAsciiCaseInsensitive(tokens[pos + 1U].text, "NOT") && !tokens[pos + 2U].quoted &&
      EqualAsciiCaseInsensitive(tokens[pos + 2U].text, "EXISTS")) {
    pos += 3U;
  }

  // Require table name (optionally schema.table) immediately before '('.
  const auto is_valid_ident_tok = [](const SchemaToken& tok) noexcept {
    if (tok.punct != '\0' || tok.text.empty()) {
      return false;
    }
    return tok.quoted || IsIdentStart(tok.text.front());
  };
  if (pos >= tokens.size() || !is_valid_ident_tok(tokens[pos])) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "virtual table schema missing table name"));
  }
  ++pos;
  if (pos < tokens.size() && tokens[pos].punct == '.') {
    ++pos;
    if (pos >= tokens.size() || !is_valid_ident_tok(tokens[pos])) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "virtual table schema has invalid qualified name"));
    }
    ++pos;
  }
  if (pos >= tokens.size() || tokens[pos].punct != '(') {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "virtual table schema missing column list"));
  }
  ++pos;

  VirtualTableSchema schema;
  int paren_depth = 1;
  std::vector<SchemaToken> item_tokens;
  const auto flush_item = [&]() -> Status {
    if (item_tokens.empty()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "empty column definition in virtual table schema"));
    }
    if (IsTableConstraintStart(item_tokens.front())) {
      item_tokens.clear();
      return {};
    }
    if (!is_valid_ident_tok(item_tokens.front())) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "invalid column name in virtual table schema"));
    }
    VirtualTableColumnSpec col;
    col.name = item_tokens.front().text;
    for (const VirtualTableColumnSpec& existing : schema.columns) {
      if (EqualAsciiCaseInsensitive(existing.name, col.name)) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic, "duplicate column name in virtual table schema: " + col.name));
      }
    }

    std::string type_buf;
    bool collecting_type = true;
    int nested = 0;
    for (std::size_t k = 1U; k < item_tokens.size(); ++k) {
      const SchemaToken& tok = item_tokens[k];
      if (tok.punct == '(') {
        ++nested;
        if (collecting_type) {
          type_buf.push_back('(');
        }
        continue;
      }
      if (tok.punct == ')') {
        if (nested > 0) {
          --nested;
        }
        if (collecting_type) {
          type_buf.push_back(')');
        }
        continue;
      }
      if (nested == 0 && !tok.quoted && tok.punct == '\0') {
        if (EqualAsciiCaseInsensitive(tok.text, "GENERATED") ||
            EqualAsciiCaseInsensitive(tok.text, "AS")) {
          return std::unexpected(Error::Create(
              ErrorCode::Generic, "generated columns are not allowed in virtual tables"));
        }
        if (EqualAsciiCaseInsensitive(tok.text, "COLLATE")) {
          collecting_type = false;
          if (k + 1U >= item_tokens.size() || !is_valid_ident_tok(item_tokens[k + 1U])) {
            return std::unexpected(
                Error::Create(ErrorCode::Generic, "COLLATE requires a collation name"));
          }
          col.collation_name = item_tokens[++k].text;
          continue;
        }
        if (EqualAsciiCaseInsensitive(tok.text, "CONSTRAINT") ||
            EqualAsciiCaseInsensitive(tok.text, "REFERENCES")) {
          collecting_type = false;
          // Consume the constraint / referenced table identifier so it is not misclassified as
          // HIDDEN.
          if (k + 1U < item_tokens.size()) {
            ++k;
          }
          continue;
        }
        if (EqualAsciiCaseInsensitive(tok.text, "DEFAULT")) {
          collecting_type = false;
          if (k + 1U < item_tokens.size() && item_tokens[k + 1U].punct != '(') {
            ++k;
          }
          continue;
        }
        if (EqualAsciiCaseInsensitive(tok.text, "HIDDEN")) {
          col.hidden = true;
          collecting_type = false;
          continue;
        }
        if (IsColumnConstraintKeyword(tok.text)) {
          collecting_type = false;
          continue;
        }
      }
      if (collecting_type) {
        if (!type_buf.empty() && type_buf.back() != '(' && tok.punct != ',') {
          type_buf.push_back(' ');
        }
        type_buf.append(tok.text);
      }
    }
    if (!type_buf.empty()) {
      col.declared_type = std::move(type_buf);
    }
    schema.columns.push_back(std::move(col));
    item_tokens.clear();
    return {};
  };

  while (pos < tokens.size() && paren_depth > 0) {
    const SchemaToken& tok = tokens[pos++];
    if (tok.punct == '(') {
      ++paren_depth;
      item_tokens.push_back(tok);
    } else if (tok.punct == ')') {
      --paren_depth;
      if (paren_depth == 0) {
        if (auto st = flush_item(); !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
        break;
      }
      item_tokens.push_back(tok);
    } else if (tok.punct == ',' && paren_depth == 1) {
      if (auto st = flush_item(); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
    } else {
      item_tokens.push_back(tok);
    }
  }

  if (paren_depth != 0) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "unbalanced parentheses in virtual table schema"));
  }
  if (schema.columns.empty()) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "virtual table schema must define at least one column"));
  }

  // Validate optional trailing table options (WITHOUT ROWID, STRICT, optional trailing ';').
  while (pos < tokens.size()) {
    if (tokens[pos].punct == ';') {
      ++pos;
      break;
    }
    if (tokens[pos].punct == ',') {
      ++pos;
      continue;
    }
    if (pos + 1U < tokens.size() && !tokens[pos].quoted &&
        EqualAsciiCaseInsensitive(tokens[pos].text, "WITHOUT") && !tokens[pos + 1U].quoted &&
        EqualAsciiCaseInsensitive(tokens[pos + 1U].text, "ROWID")) {
      schema.without_rowid = true;
      pos += 2U;
      continue;
    }
    if (!tokens[pos].quoted && EqualAsciiCaseInsensitive(tokens[pos].text, "STRICT")) {
      ++pos;
      continue;
    }
    return std::unexpected(
        Error::Create(ErrorCode::Generic,
                      "unexpected trailing token in virtual table schema: " + tokens[pos].text));
  }
  if (pos < tokens.size()) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "unexpected trailing SQL in virtual table schema"));
  }

  return schema;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

VirtualTableRegistry::VirtualTableRegistry(
    std::vector<std::shared_ptr<VirtualTableModule>> modules,
    std::vector<ConnectedVirtualTableEntry> connected_tables,
    std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> eponymous_tables,
    std::shared_ptr<const EponymousTableResolver> fallback_eponymous_resolver)
    : modules_(std::move(modules)),
      connected_tables_(std::move(connected_tables)),
      fallback_eponymous_resolver_(std::move(fallback_eponymous_resolver)),
      eponymous_tables_(std::move(eponymous_tables)) {}

std::shared_ptr<VirtualTableModule> VirtualTableRegistry::FindModule(std::string_view name) const {
  for (const auto& mod : modules_) {
    if (mod != nullptr && EqualAsciiCaseInsensitive(mod->name(), name)) {
      return mod;
    }
  }
  return nullptr;
}

std::shared_ptr<VirtualTable> VirtualTableRegistry::FindConnectedTable(
    std::string_view table_name) const {
  for (const auto& entry : connected_tables_) {
    if (EqualAsciiCaseInsensitive(entry.table_name, table_name)) {
      return entry.instance;
    }
  }
  return nullptr;
}

std::shared_ptr<VirtualTable> VirtualTableRegistry::FindEponymousTable(
    std::string_view module_name) const {
  {
    const std::scoped_lock lock(eponymous_mutex_);
    for (const auto& [name, inst] : eponymous_tables_) {
      if (EqualAsciiCaseInsensitive(name, module_name)) {
        return inst;
      }
    }
  }
  const auto mod = FindModule(module_name);
  if (mod != nullptr && mod->is_eponymous()) {
    auto connected = mod->Connect("main", mod->name(), {});
    if (!connected.has_value()) {
      return nullptr;
    }
    const std::scoped_lock lock(eponymous_mutex_);
    for (const auto& [name, inst] : eponymous_tables_) {
      if (EqualAsciiCaseInsensitive(name, module_name)) {
        return inst;
      }
    }
    eponymous_tables_.emplace_back(std::string{mod->name()}, *connected);
    return *connected;
  }
  if (fallback_eponymous_resolver_ != nullptr) {
    auto resolved = fallback_eponymous_resolver_->ResolveEponymous(module_name);
    if (resolved != nullptr) {
      const std::scoped_lock lock(eponymous_mutex_);
      for (const auto& [name, inst] : eponymous_tables_) {
        if (EqualAsciiCaseInsensitive(name, module_name)) {
          return inst;
        }
      }
      eponymous_tables_.emplace_back(std::string{module_name}, resolved);
      return resolved;
    }
  }
  return nullptr;
}

std::shared_ptr<VirtualTableModule> CreateGenerateSeriesModule() {
  return std::make_shared<GenerateSeriesModule>();
}

bool IsCoreVirtualTableModuleName(std::string_view name) noexcept {
  return EqualAsciiCaseInsensitive(name, "generate_series") ||
         EqualAsciiCaseInsensitive(name, "json_each") ||
         EqualAsciiCaseInsensitive(name, "json_tree") || EqualAsciiCaseInsensitive(name, "fts5");
}

const VirtualTableRegistry& CoreVirtualTableRegistry() {
  static const VirtualTableRegistry kCore = [] {
    std::vector<std::shared_ptr<VirtualTableModule>> mods;
    std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> epon;
    const auto add_core = [&](std::shared_ptr<VirtualTableModule> mod) {
      auto inst = mod->Connect("main", mod->name(), {});
      if (inst.has_value()) {
        epon.emplace_back(std::string{mod->name()}, std::move(*inst));
      }
      mods.push_back(std::move(mod));
    };
    add_core(CreateGenerateSeriesModule());
    add_core(json1::CreateJsonEachModule());
    add_core(json1::CreateJsonTreeModule());
    mods.push_back(fts5_detail::CreateFts5Module());
    return VirtualTableRegistry{std::move(mods), {}, std::move(epon)};
  }();
  return kCore;
}

}  // namespace modern_sqlite
