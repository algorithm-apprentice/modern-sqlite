#include "sqllogictest_runner.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"

namespace modern_sqlite::slt {
namespace {

constexpr std::array<std::uint32_t, 64> kMd5K{
    0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU, 0xf57c0fafU, 0x4787c62aU, 0xa8304613U,
    0xfd469501U, 0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU, 0x6b901122U, 0xfd987193U,
    0xa679438eU, 0x49b40821U, 0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU, 0xd62f105dU,
    0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U, 0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU,
    0xa9e3e905U, 0xfcefa3f8U, 0x676f02d9U, 0x8d2a4c8aU, 0xfffa3942U, 0x8771f681U, 0x6d9d6122U,
    0xfde5380cU, 0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U, 0x289b7ec6U, 0xeaa127faU,
    0xd4ef3085U, 0x04881d05U, 0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U, 0xf4292244U,
    0x432aff97U, 0xab9423a7U, 0xfc93a039U, 0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU, 0x85845dd1U,
    0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U, 0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU,
    0xeb86d391U,
};

constexpr std::array<std::uint32_t, 64> kMd5Shift{
    7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U,
    5U, 9U,  14U, 20U, 5U, 9U,  14U, 20U, 5U, 9U,  14U, 20U, 5U, 9U,  14U, 20U,
    4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U,
    6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U,
};

enum class ColumnFormat : std::uint8_t {
  kInteger = 0,
  kReal = 1,
  kText = 2,
};

enum class SortMode : std::uint8_t {
  kNoSort = 0,
  kRowSort = 1,
  kValueSort = 2,
};

[[nodiscard]] constexpr std::uint32_t RotateLeft32(std::uint32_t x, std::uint32_t c) noexcept {
  return (x << c) | (x >> (32U - c));
}

[[nodiscard]] std::string TrimSpaces(std::string_view s) {
  std::size_t begin = 0U;
  while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r')) {
    ++begin;
  }
  std::size_t end = s.size();
  while (end > begin && (s[end - 1U] == ' ' || s[end - 1U] == '\t' || s[end - 1U] == '\r')) {
    --end;
  }
  return std::string{s.substr(begin, end - begin)};
}

[[nodiscard]] std::vector<std::string_view> SplitTokens(std::string_view line) {
  std::vector<std::string_view> tokens;
  std::size_t pos = 0U;
  while (pos < line.size()) {
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t' || line[pos] == '\r')) {
      ++pos;
    }
    if (pos >= line.size()) {
      break;
    }
    const std::size_t start = pos;
    while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t' && line[pos] != '\r') {
      ++pos;
    }
    tokens.push_back(line.substr(start, pos - start));
  }
  return tokens;
}

[[nodiscard]] bool EqualsNoCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < a.size(); ++i) {
    const auto la = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
    const auto lb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
    if (la != lb) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::optional<std::vector<ColumnFormat>> ParseColumnFormats(std::string_view spec) {
  if (spec.empty()) {
    return std::nullopt;
  }
  std::vector<ColumnFormat> out;
  out.reserve(spec.size());
  for (const char ch : spec) {
    if (ch == 'I') {
      out.push_back(ColumnFormat::kInteger);
    } else if (ch == 'R') {
      out.push_back(ColumnFormat::kReal);
    } else if (ch == 'T') {
      out.push_back(ColumnFormat::kText);
    } else {
      return std::nullopt;
    }
  }
  return out;
}

[[nodiscard]] std::string FormatFixedReal(double val) {
  if (std::isnan(val)) {
    return "NULL";
  }
  if (val == 0.0) {
    val = 0.0;  // normalize -0.0 -> 0.000
  }
  std::array<char, 64> small_buf{};
  const int needed = std::snprintf(small_buf.data(), small_buf.size(), "%.3f", val);
  if (needed < 0) {
    return "0.000";
  }
  const auto len = static_cast<std::size_t>(needed);
  if (len < small_buf.size()) {
    return std::string{small_buf.data(), len};
  }
  std::string large(len + 1U, '\0');
  const int written = std::snprintf(large.data(), large.size(), "%.3f", val);
  if (written < 0) {
    return "0.000";
  }
  large.resize(std::min(static_cast<std::size_t>(written), len));
  return large;
}

[[nodiscard]] std::string FormatCell(sqlite3_stmt* stmt, int col, ColumnFormat format) {
  if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
    return "NULL";
  }
  if (format == ColumnFormat::kInteger) {
    const sqlite3_int64 val = sqlite3_column_int64(stmt, col);
    return std::to_string(static_cast<std::int64_t>(val));
  }
  if (format == ColumnFormat::kReal) {
    return FormatFixedReal(sqlite3_column_double(stmt, col));
  }
  const unsigned char* raw = sqlite3_column_text(stmt, col);
  const int raw_len = sqlite3_column_bytes(stmt, col);
  if (raw == nullptr || raw_len <= 0) {
    return "(empty)";
  }
  std::string out;
  out.reserve(static_cast<std::size_t>(raw_len));
  for (int i = 0; i < raw_len; ++i) {
    const unsigned char ch = raw[i];
    if (ch < 0x20U || ch > 0x7EU) {
      out.push_back('@');
    } else {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

struct HashExpectation {
  std::size_t count = 0U;
  std::string md5{};
};

[[nodiscard]] std::optional<HashExpectation> ParseHashExpectation(std::string_view line) {
  const auto tokens = SplitTokens(line);
  if (tokens.size() != 5U || tokens[1] != "values" || tokens[2] != "hashing" || tokens[3] != "to" ||
      tokens[4].size() != 32U) {
    return std::nullopt;
  }
  std::size_t count = 0U;
  const auto res = std::from_chars(tokens[0].data(), tokens[0].data() + tokens[0].size(), count);
  if (res.ec != std::errc{} || res.ptr != tokens[0].data() + tokens[0].size()) {
    return std::nullopt;
  }
  std::string hex;
  hex.reserve(32U);
  for (const char c : tokens[4]) {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
      hex.push_back(c);
    } else if (c >= 'A' && c <= 'F') {
      hex.push_back(static_cast<char>(c - 'A' + 'a'));
    } else {
      return std::nullopt;
    }
  }
  return HashExpectation{.count = count, .md5 = std::move(hex)};
}

[[nodiscard]] std::string HashValues(const std::vector<std::string>& values) {
  std::string payload;
  for (const std::string& v : values) {
    payload.append(v);
    payload.push_back('\n');
  }
  return ComputeMd5Hex(payload);
}

struct DbDeleter final {
  void operator()(sqlite3* db) const noexcept {
    if (db != nullptr) {
      [[maybe_unused]] const int rc = sqlite3_close(db);
    }
  }
};

struct StmtDeleter final {
  void operator()(sqlite3_stmt* stmt) const noexcept {
    if (stmt != nullptr) {
      [[maybe_unused]] const int rc = sqlite3_finalize(stmt);
    }
  }
};

using DbHandle = std::unique_ptr<sqlite3, DbDeleter>;
using StmtHandle = std::unique_ptr<sqlite3_stmt, StmtDeleter>;

void RecordFailure(RunStats& stats, const RunOptions& options, FailureRecord rec) {
  if (stats.failures.size() < options.max_recorded_failures) {
    stats.failures.push_back(std::move(rec));
  }
}

[[nodiscard]] bool ExecuteStatementBlock(sqlite3* db, std::string_view sql, std::string& err_out) {
  const char* cursor = sql.data();
  const char* const end = sql.data() + sql.size();
  while (cursor < end) {
    const auto span_bytes = static_cast<std::size_t>(end - cursor);
    if (span_bytes > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      err_out = "statement SQL exceeds sqlite3_prepare_v2 byte limit";
      return false;
    }
    sqlite3_stmt* raw_stmt = nullptr;
    const char* tail = nullptr;
    const int prep_rc =
        sqlite3_prepare_v2(db, cursor, static_cast<int>(span_bytes), &raw_stmt, &tail);
    if (prep_rc != SQLITE_OK) {
      err_out = sqlite3_errmsg(db);
      return false;
    }
    const StmtHandle stmt{raw_stmt};
    if (stmt != nullptr) {
      while (true) {
        const int step_rc = sqlite3_step(stmt.get());
        if (step_rc == SQLITE_ROW) {
          continue;
        }
        if (step_rc == SQLITE_DONE) {
          break;
        }
        err_out = sqlite3_errmsg(db);
        return false;
      }
    }
    if (tail == nullptr || tail <= cursor) {
      break;
    }
    cursor = tail;
  }
  return true;
}

[[nodiscard]] bool ExecuteQuery(sqlite3* db, std::string_view sql,
                                const std::vector<ColumnFormat>& col_formats, SortMode sort_mode,
                                std::vector<std::string>& flat_values, std::string& err_out) {
  flat_values.clear();
  if (sql.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    err_out = "query SQL exceeds sqlite3_prepare_v2 byte limit";
    return false;
  }
  sqlite3_stmt* raw_stmt = nullptr;
  const char* tail = nullptr;
  const int prep_rc =
      sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &raw_stmt, &tail);
  if (prep_rc != SQLITE_OK) {
    err_out = sqlite3_errmsg(db);
    return false;
  }
  const StmtHandle stmt{raw_stmt};
  if (stmt == nullptr) {
    err_out = "query did not produce a compiled statement";
    return false;
  }
  if (tail != nullptr) {
    const char* const sql_end = sql.data() + sql.size();
    if (tail < sql_end) {
      const auto tail_len = static_cast<std::size_t>(sql_end - tail);
      sqlite3_stmt* extra_stmt = nullptr;
      const int extra_rc =
          sqlite3_prepare_v2(db, tail, static_cast<int>(tail_len), &extra_stmt, nullptr);
      const StmtHandle extra_guard{extra_stmt};
      if (extra_rc != SQLITE_OK) {
        err_out = sqlite3_errmsg(db);
        return false;
      }
      if (extra_guard != nullptr) {
        err_out = "query block contains multiple SQL statements";
        return false;
      }
    }
  }
  const int ncols = sqlite3_column_count(stmt.get());
  if (ncols < 0 || static_cast<std::size_t>(ncols) != col_formats.size()) {
    std::ostringstream oss;
    oss << "column count mismatch: expected " << col_formats.size() << ", got " << ncols;
    err_out = oss.str();
    return false;
  }

  std::vector<std::vector<std::string>> rows;
  while (true) {
    const int step_rc = sqlite3_step(stmt.get());
    if (step_rc == SQLITE_ROW) {
      std::vector<std::string> row;
      row.reserve(col_formats.size());
      for (int c = 0; c < ncols; ++c) {
        row.push_back(FormatCell(stmt.get(), c, col_formats[static_cast<std::size_t>(c)]));
      }
      rows.push_back(std::move(row));
      continue;
    }
    if (step_rc == SQLITE_DONE) {
      break;
    }
    err_out = sqlite3_errmsg(db);
    return false;
  }

  if (sort_mode == SortMode::kRowSort) {
    std::ranges::sort(rows);
  }
  flat_values.reserve(rows.size() * col_formats.size());
  for (auto& row : rows) {
    for (auto& cell : row) {
      flat_values.push_back(std::move(cell));
    }
  }
  if (sort_mode == SortMode::kValueSort) {
    std::ranges::sort(flat_values);
  }
  return true;
}

}  // namespace

std::string ComputeMd5Hex(std::string_view input) {
  std::vector<std::uint8_t> msg;
  msg.reserve(input.size() + 72U);
  for (const char ch : input) {
    msg.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(ch)));
  }
  const std::uint64_t bit_len = static_cast<std::uint64_t>(input.size()) * 8U;
  msg.push_back(0x80U);
  while ((msg.size() % 64U) != 56U) {
    msg.push_back(0x00U);
  }
  for (unsigned int i = 0U; i < 8U; ++i) {
    msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8U)) & 0xFFU));
  }

  std::uint32_t a0 = 0x67452301U;
  std::uint32_t b0 = 0xefcdab89U;
  std::uint32_t c0 = 0x98badcfeU;
  std::uint32_t d0 = 0x10325476U;

  for (std::size_t offset = 0U; offset < msg.size(); offset += 64U) {
    std::array<std::uint32_t, 16> m{};
    for (std::size_t j = 0U; j < 16U; ++j) {
      const std::size_t idx = offset + (j * 4U);
      m[j] = static_cast<std::uint32_t>(msg[idx]) |
             (static_cast<std::uint32_t>(msg[idx + 1U]) << 8U) |
             (static_cast<std::uint32_t>(msg[idx + 2U]) << 16U) |
             (static_cast<std::uint32_t>(msg[idx + 3U]) << 24U);
    }

    std::uint32_t a = a0;
    std::uint32_t b = b0;
    std::uint32_t c = c0;
    std::uint32_t d = d0;

    for (std::size_t i = 0U; i < 64U; ++i) {
      std::uint32_t f = 0U;
      std::size_t g = 0U;
      if (i < 16U) {
        f = (b & c) | ((~b) & d);
        g = i;
      } else if (i < 32U) {
        f = (d & b) | ((~d) & c);
        g = ((5U * i) + 1U) % 16U;
      } else if (i < 48U) {
        f = b ^ c ^ d;
        g = ((3U * i) + 5U) % 16U;
      } else {
        f = c ^ (b | (~d));
        g = (7U * i) % 16U;
      }
      const std::uint32_t tmp = d;
      d = c;
      c = b;
      b = b + RotateLeft32(a + f + kMd5K[i] + m[g], kMd5Shift[i]);
      a = tmp;
    }

    a0 += a;
    b0 += b;
    c0 += c;
    d0 += d;
  }

  static constexpr std::string_view kHex{"0123456789abcdef"};
  const std::array<std::uint32_t, 4> words{a0, b0, c0, d0};
  std::string out;
  out.reserve(32U);
  for (const std::uint32_t w : words) {
    for (unsigned int byte_idx = 0U; byte_idx < 4U; ++byte_idx) {
      const unsigned int b = (w >> (byte_idx * 8U)) & 0xFFU;
      out.push_back(kHex[(b >> 4U) & 0x0FU]);
      out.push_back(kHex[b & 0x0FU]);
    }
  }
  return out;
}

RunStats RunScriptText(ScriptInput script, const RunOptions& options) {
  RunStats stats;
  stats.files_run = 1U;

  sqlite3* raw_db = nullptr;
  const int open_rc = sqlite3_open(":memory:", &raw_db);
  const DbHandle db{raw_db};
  if (open_rc != SQLITE_OK || db == nullptr) {
    ++stats.runner_errors;
    RecordFailure(stats, options,
                  FailureRecord{
                      .file = std::string{script.name},
                      .line = 1U,
                      .sql = {},
                      .reason = "failed to open in-memory database",
                  });
    return stats;
  }

  std::vector<std::string> lines;
  {
    std::size_t pos = 0U;
    while (pos <= script.content.size()) {
      const std::size_t nl = script.content.find('\n', pos);
      std::string_view slice = (nl == std::string_view::npos)
                                   ? script.content.substr(pos)
                                   : script.content.substr(pos, nl - pos);
      if (!slice.empty() && slice.back() == '\r') {
        slice.remove_suffix(1U);
      }
      lines.emplace_back(slice);
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1U;
    }
  }

  std::map<std::string, HashExpectation> label_hashes;
  std::size_t idx = 0U;
  bool skip_record = false;

  while (idx < lines.size()) {
    const std::string trimmed = TrimSpaces(lines[idx]);
    if (trimmed.empty()) {
      skip_record = false;
      ++idx;
      continue;
    }
    if (trimmed[0] == '#') {
      ++idx;
      continue;
    }
    const auto header_tokens = SplitTokens(trimmed);
    if (header_tokens.empty()) {
      skip_record = false;
      ++idx;
      continue;
    }
    const std::string_view directive = header_tokens[0];
    if (directive == "halt") {
      if (skip_record) {
        skip_record = false;
        ++stats.skipped;
        ++idx;
        continue;
      }
      break;
    }
    if (directive == "hash-threshold") {
      skip_record = false;
      ++idx;
      continue;
    }
    if (directive == "onlyif") {
      if (header_tokens.size() >= 2U && !EqualsNoCase(header_tokens[1], options.target_engine)) {
        skip_record = true;
      }
      ++idx;
      continue;
    }
    if (directive == "skipif") {
      if (header_tokens.size() >= 2U && EqualsNoCase(header_tokens[1], options.target_engine)) {
        skip_record = true;
      }
      ++idx;
      continue;
    }

    const std::size_t record_line = idx + 1U;
    if (directive == "statement") {
      const bool expect_ok = (header_tokens.size() >= 2U && header_tokens[1] == "ok");
      const bool expect_error = (header_tokens.size() >= 2U && header_tokens[1] == "error");
      ++idx;
      std::string sql;
      while (idx < lines.size()) {
        if (TrimSpaces(lines[idx]).empty()) {
          ++idx;
          break;
        }
        if (!sql.empty()) {
          sql.push_back('\n');
        }
        sql.append(lines[idx]);
        ++idx;
      }
      const bool should_skip = skip_record;
      skip_record = false;
      if (should_skip) {
        ++stats.skipped;
        continue;
      }
      if (!expect_ok && !expect_error) {
        ++stats.statements_failed;
        RecordFailure(stats, options,
                      FailureRecord{
                          .file = std::string{script.name},
                          .line = record_line,
                          .sql = sql,
                          .reason = "invalid statement directive (expected 'ok' or 'error')",
                      });
        if (options.stop_on_first_failure) {
          return stats;
        }
        continue;
      }
      std::string err_msg;
      const bool ok = ExecuteStatementBlock(db.get(), sql, err_msg);
      if (ok == expect_ok) {
        ++stats.statements_passed;
      } else {
        ++stats.statements_failed;
        std::string reason;
        if (expect_ok) {
          reason = "expected OK, got error: ";
          reason.append(err_msg);
        } else {
          reason = "expected error, but statement succeeded";
        }
        RecordFailure(stats, options,
                      FailureRecord{
                          .file = std::string{script.name},
                          .line = record_line,
                          .sql = sql,
                          .reason = std::move(reason),
                      });
        if (options.stop_on_first_failure) {
          return stats;
        }
      }
      continue;
    }

    if (directive == "query") {
      const std::string_view type_spec =
          header_tokens.size() >= 2U ? header_tokens[1] : std::string_view{};
      const auto col_formats = ParseColumnFormats(type_spec);
      SortMode sort_mode = SortMode::kNoSort;
      std::string label;
      bool bad_header = !col_formats.has_value() || header_tokens.size() > 4U;
      if (!bad_header && header_tokens.size() >= 3U) {
        if (header_tokens[2] == "nosort") {
          sort_mode = SortMode::kNoSort;
        } else if (header_tokens[2] == "rowsort") {
          sort_mode = SortMode::kRowSort;
        } else if (header_tokens[2] == "valuesort") {
          sort_mode = SortMode::kValueSort;
        } else {
          bad_header = true;
        }
      }
      if (!bad_header && header_tokens.size() == 4U) {
        label = std::string{header_tokens[3]};
      }

      ++idx;
      std::string sql;
      bool has_separator = false;
      while (idx < lines.size()) {
        const std::string l = TrimSpaces(lines[idx]);
        if (l == "----") {
          has_separator = true;
          ++idx;
          break;
        }
        if (l.empty()) {
          ++idx;
          break;
        }
        if (!sql.empty()) {
          sql.push_back('\n');
        }
        sql.append(lines[idx]);
        ++idx;
      }

      std::vector<std::string> expected_lines;
      if (has_separator) {
        while (idx < lines.size()) {
          // Preserve whitespace-only text cells (e.g. " "); only a truly empty line ends the block.
          if (lines[idx].empty()) {
            ++idx;
            break;
          }
          expected_lines.push_back(lines[idx]);
          ++idx;
        }
      }

      const bool should_skip = skip_record;
      skip_record = false;
      if (should_skip) {
        ++stats.skipped;
        continue;
      }

      if (bad_header || !col_formats.has_value()) {
        ++stats.queries_failed;
        RecordFailure(stats, options,
                      FailureRecord{
                          .file = std::string{script.name},
                          .line = record_line,
                          .sql = sql,
                          .reason = "malformed query header directive",
                      });
        if (options.stop_on_first_failure) {
          return stats;
        }
        continue;
      }
      if (!has_separator && label.empty()) {
        ++stats.queries_failed;
        RecordFailure(stats, options,
                      FailureRecord{
                          .file = std::string{script.name},
                          .line = record_line,
                          .sql = sql,
                          .reason = "query record missing '----' results separator and label",
                      });
        if (options.stop_on_first_failure) {
          return stats;
        }
        continue;
      }

      std::vector<std::string> actual_values;
      std::string err_msg;
      if (!ExecuteQuery(db.get(), sql, *col_formats, sort_mode, actual_values, err_msg)) {
        ++stats.queries_failed;
        std::string reason{"query execution failed: "};
        reason.append(err_msg);
        RecordFailure(stats, options,
                      FailureRecord{
                          .file = std::string{script.name},
                          .line = record_line,
                          .sql = sql,
                          .reason = std::move(reason),
                      });
        if (options.stop_on_first_failure) {
          return stats;
        }
        continue;
      }

      bool matched = true;
      std::string mismatch_reason;
      const std::string actual_hash = HashValues(actual_values);

      if (has_separator) {
        if (expected_lines.size() == 1U) {
          if (const auto hash_exp = ParseHashExpectation(expected_lines[0]); hash_exp.has_value()) {
            if (actual_values.size() != hash_exp->count || actual_hash != hash_exp->md5) {
              matched = false;
              std::ostringstream oss;
              oss << "hash mismatch: expected " << hash_exp->count << " values hashing to "
                  << hash_exp->md5 << ", got " << actual_values.size() << " values hashing to "
                  << actual_hash;
              mismatch_reason = oss.str();
            }
          } else if (actual_values != expected_lines) {
            matched = false;
            std::ostringstream oss;
            oss << "result mismatch (expected 1 value '" << expected_lines[0] << "', got "
                << actual_values.size() << " values";
            if (!actual_values.empty()) {
              oss << ", first='" << actual_values[0] << "'";
            }
            oss << ")";
            mismatch_reason = oss.str();
          }
        } else if (actual_values != expected_lines) {
          matched = false;
          std::ostringstream oss;
          oss << "result mismatch: expected " << expected_lines.size() << " values, got "
              << actual_values.size();
          const std::size_t n = std::min(expected_lines.size(), actual_values.size());
          for (std::size_t i = 0U; i < n; ++i) {
            if (expected_lines[i] != actual_values[i]) {
              oss << " (first diff at index " << i << ": expected '" << expected_lines[i]
                  << "', got '" << actual_values[i] << "')";
              break;
            }
          }
          mismatch_reason = oss.str();
        }
      }

      if (matched && !label.empty()) {
        const auto it = label_hashes.find(label);
        if (it == label_hashes.end()) {
          label_hashes.emplace(label,
                               HashExpectation{.count = actual_values.size(), .md5 = actual_hash});
        } else if (it->second.count != actual_values.size() || it->second.md5 != actual_hash) {
          matched = false;
          std::ostringstream oss;
          oss << "label '" << label << "' mismatch: previous " << it->second.count
              << " values hashing to " << it->second.md5 << ", got " << actual_values.size()
              << " values hashing to " << actual_hash;
          mismatch_reason = oss.str();
        }
      }

      if (matched) {
        ++stats.queries_passed;
      } else {
        ++stats.queries_failed;
        RecordFailure(stats, options,
                      FailureRecord{
                          .file = std::string{script.name},
                          .line = record_line,
                          .sql = sql,
                          .reason = std::move(mismatch_reason),
                      });
        if (options.stop_on_first_failure) {
          return stats;
        }
      }
      continue;
    }

    // Unknown top-level directive is a script syntax error.
    skip_record = false;
    ++stats.runner_errors;
    std::string reason{"unknown sqllogictest directive: "};
    reason.append(directive);
    RecordFailure(stats, options,
                  FailureRecord{
                      .file = std::string{script.name},
                      .line = record_line,
                      .sql = trimmed,
                      .reason = std::move(reason),
                  });
    if (options.stop_on_first_failure) {
      return stats;
    }
    ++idx;
  }

  return stats;
}

RunStats RunScriptFile(const std::filesystem::path& path, const RunOptions& options) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    RunStats stats;
    ++stats.runner_errors;
    RecordFailure(stats, options,
                  FailureRecord{
                      .file = path.string(),
                      .line = 0U,
                      .sql = {},
                      .reason = "script path is not a readable regular file",
                  });
    return stats;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    RunStats stats;
    ++stats.runner_errors;
    RecordFailure(stats, options,
                  FailureRecord{
                      .file = path.string(),
                      .line = 0U,
                      .sql = {},
                      .reason = "unable to open script file",
                  });
    return stats;
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  if (input.bad()) {
    RunStats stats;
    ++stats.runner_errors;
    RecordFailure(stats, options,
                  FailureRecord{
                      .file = path.string(),
                      .line = 0U,
                      .sql = {},
                      .reason = "I/O error while reading script file",
                  });
    return stats;
  }
  const std::string filename = path.filename().string();
  const std::string content = buffer.str();
  return RunScriptText(ScriptInput{.name = filename, .content = content}, options);
}

RunStats RunScriptDirectory(const std::filesystem::path& directory, const RunOptions& options) {
  RunStats aggregate;
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  std::filesystem::directory_iterator it(directory, ec);
  const std::filesystem::directory_iterator end;
  while (!ec && it != end) {
    std::error_code entry_ec;
    if (it->is_regular_file(entry_ec) && !entry_ec && it->path().extension() == ".test") {
      files.push_back(it->path());
    }
    it.increment(ec);
  }
  if (ec) {
    ++aggregate.runner_errors;
    RecordFailure(aggregate, options,
                  FailureRecord{
                      .file = directory.string(),
                      .line = 0U,
                      .sql = {},
                      .reason = "failed to list sqllogictest directory: " + ec.message(),
                  });
    return aggregate;
  }
  if (files.empty()) {
    ++aggregate.runner_errors;
    RecordFailure(aggregate, options,
                  FailureRecord{
                      .file = directory.string(),
                      .line = 0U,
                      .sql = {},
                      .reason = "no .test files found in sqllogictest directory",
                  });
    return aggregate;
  }
  std::ranges::sort(files);
  for (const auto& file : files) {
    RunStats single = RunScriptFile(file, options);
    aggregate.files_run += single.files_run;
    aggregate.statements_passed += single.statements_passed;
    aggregate.statements_failed += single.statements_failed;
    aggregate.queries_passed += single.queries_passed;
    aggregate.queries_failed += single.queries_failed;
    aggregate.runner_errors += single.runner_errors;
    aggregate.skipped += single.skipped;
    for (auto& fail : single.failures) {
      RecordFailure(aggregate, options, std::move(fail));
    }
    if (options.stop_on_first_failure && !aggregate.ok()) {
      break;
    }
  }
  return aggregate;
}

}  // namespace modern_sqlite::slt
