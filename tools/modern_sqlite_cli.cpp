#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

enum class OutputMode : std::uint8_t {
  kList,
  kCsv,
  kColumn,
  kBox,
  kJson,
};

struct ShellConfig {
  OutputMode mode = OutputMode::kList;
  std::string separator = "|";
  std::string null_value{};
  bool show_headers = false;
  bool headers_explicit = false;
  bool timer = false;
  bool bail = false;
  bool echo = false;
  bool read_only = false;
};

[[nodiscard]] bool IsInteractiveStdin() noexcept {
#if defined(_WIN32)
  return _isatty(_fileno(stdin)) != 0;
#else
  return isatty(STDIN_FILENO) != 0;
#endif
}

[[nodiscard]] std::string TrimSpaces(std::string_view input) {
  std::size_t begin = 0U;
  while (begin < input.size() && (input[begin] == ' ' || input[begin] == '\t' ||
                                  input[begin] == '\r' || input[begin] == '\n')) {
    ++begin;
  }
  std::size_t end = input.size();
  while (end > begin && (input[end - 1U] == ' ' || input[end - 1U] == '\t' ||
                         input[end - 1U] == '\r' || input[end - 1U] == '\n')) {
    --end;
  }
  return std::string{input.substr(begin, end - begin)};
}

[[nodiscard]] std::string ToLowerAscii(std::string_view input) {
  std::string out{input};
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch + ('a' - 'A'));
    }
  }
  return out;
}

[[nodiscard]] std::vector<std::string> SplitShellArgs(std::string_view line) {
  std::vector<std::string> args;
  std::size_t i = 0U;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
      ++i;
    }
    if (i >= line.size()) {
      break;
    }
    std::string token;
    if (line[i] == '"' || line[i] == '\'') {
      const char quote = line[i++];
      while (i < line.size() && line[i] != quote) {
        if (quote == '"' && line[i] == '\\' && i + 1U < line.size()) {
          ++i;
        }
        token.push_back(line[i++]);
      }
      if (i < line.size() && line[i] == quote) {
        ++i;
      }
    } else {
      while (i < line.size() && line[i] != ' ' && line[i] != '\t') {
        token.push_back(line[i++]);
      }
    }
    args.push_back(std::move(token));
  }
  return args;
}

[[nodiscard]] std::string EscapeCsv(std::string_view value) {
  bool needs_quote = false;
  for (const char ch : value) {
    if (ch == ',' || ch == '"' || ch == '\n' || ch == '\r') {
      needs_quote = true;
      break;
    }
  }
  if (!needs_quote) {
    return std::string{value};
  }
  std::string out;
  out.reserve(value.size() + 2U);
  out.push_back('"');
  for (const char ch : value) {
    if (ch == '"') {
      out.push_back('"');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] std::string EscapeJsonString(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2U);
  out.push_back('"');
  for (const char raw_ch : value) {
    const auto ch = static_cast<unsigned char>(raw_ch);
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
        if (ch < 0x20U) {
          std::array<char, 8> buf{};
          std::snprintf(buf.data(), buf.size(), "\\u%04x", static_cast<unsigned int>(ch));
          out.append(buf.data());
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] std::string SqlQuoteIdent(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 2U);
  out.push_back('"');
  for (const char ch : name) {
    if (ch == '"') {
      out.push_back('"');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] std::string FormatSqlLiteral(sqlite3_stmt* stmt, int col) {
  const int type = sqlite3_column_type(stmt, col);
  switch (type) {
    case SQLITE_NULL:
      return "NULL";
    case SQLITE_INTEGER:
      return std::to_string(sqlite3_column_int64(stmt, col));
    case SQLITE_FLOAT: {
      std::array<char, 64> buf{};
      const double d = sqlite3_column_double(stmt, col);
      std::snprintf(buf.data(), buf.size(), "%.17g", d);
      std::string s{buf.data()};
      if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
          s.find('E') == std::string::npos) {
        s.append(".0");
      }
      return s;
    }
    case SQLITE_TEXT: {
      const unsigned char* const txt = sqlite3_column_text(stmt, col);
      const int len = sqlite3_column_bytes(stmt, col);
      const std::string_view sv{txt != nullptr ? reinterpret_cast<const char*>(txt) : "",
                                len > 0 ? static_cast<std::size_t>(len) : 0U};
      std::string out;
      out.reserve(sv.size() + 2U);
      out.push_back('\'');
      for (const char ch : sv) {
        if (ch == '\'') {
          out.push_back('\'');
        }
        out.push_back(ch);
      }
      out.push_back('\'');
      return out;
    }
    case SQLITE_BLOB: {
      const auto* const ptr = static_cast<const unsigned char*>(sqlite3_column_blob(stmt, col));
      const int len = sqlite3_column_bytes(stmt, col);
      static constexpr std::string_view kHex = "0123456789ABCDEF";
      std::string out = "X'";
      out.reserve(static_cast<std::size_t>(len > 0 ? len : 0) * 2U + 3U);
      for (int i = 0; i < len && ptr != nullptr; ++i) {
        const auto byte_val = static_cast<unsigned int>(ptr[i]);
        out.push_back(kHex[(byte_val >> 4U) & 0x0FU]);
        out.push_back(kHex[byte_val & 0x0FU]);
      }
      out.push_back('\'');
      return out;
    }
    default:
      return "NULL";
  }
}

struct CapturedCell {
  int type = SQLITE_NULL;
  std::string text{};
  sqlite3_int64 int_val = 0;
  double real_val = 0.0;
};

struct CapturedResult {
  std::vector<std::string> headers{};
  std::vector<std::vector<CapturedCell>> rows{};
};

void RenderResult(const CapturedResult& result, const ShellConfig& config, std::ostream& out) {
  if (result.headers.empty()) {
    return;
  }
  const bool print_headers = config.headers_explicit ? config.show_headers
                                                     : (config.mode == OutputMode::kColumn ||
                                                        config.mode == OutputMode::kBox);

  if (config.mode == OutputMode::kJson) {
    out << '[';
    for (std::size_t r = 0U; r < result.rows.size(); ++r) {
      if (r > 0U) {
        out << ",\n";
      }
      out << '{';
      for (std::size_t c = 0U; c < result.headers.size(); ++c) {
        if (c > 0U) {
          out << ',';
        }
        out << EscapeJsonString(result.headers[c]) << ':';
        const CapturedCell& cell = result.rows[r][c];
        if (cell.type == SQLITE_NULL) {
          out << "null";
        } else if (cell.type == SQLITE_INTEGER) {
          out << cell.int_val;
        } else if (cell.type == SQLITE_FLOAT) {
          std::array<char, 64> buf{};
          std::snprintf(buf.data(), buf.size(), "%.17g", cell.real_val);
          out << buf.data();
        } else {
          out << EscapeJsonString(cell.text);
        }
      }
      out << '}';
    }
    out << "]\n";
    return;
  }

  if (config.mode == OutputMode::kList) {
    if (print_headers) {
      for (std::size_t c = 0U; c < result.headers.size(); ++c) {
        if (c > 0U) {
          out << config.separator;
        }
        out << result.headers[c];
      }
      out << '\n';
    }
    for (const auto& row : result.rows) {
      for (std::size_t c = 0U; c < row.size(); ++c) {
        if (c > 0U) {
          out << config.separator;
        }
        out << (row[c].type == SQLITE_NULL ? config.null_value : row[c].text);
      }
      out << '\n';
    }
    return;
  }

  if (config.mode == OutputMode::kCsv) {
    if (print_headers) {
      for (std::size_t c = 0U; c < result.headers.size(); ++c) {
        if (c > 0U) {
          out << ',';
        }
        out << EscapeCsv(result.headers[c]);
      }
      out << '\n';
    }
    for (const auto& row : result.rows) {
      for (std::size_t c = 0U; c < row.size(); ++c) {
        if (c > 0U) {
          out << ',';
        }
        out << EscapeCsv(row[c].type == SQLITE_NULL ? std::string_view{config.null_value}
                                                    : std::string_view{row[c].text});
      }
      out << '\n';
    }
    return;
  }

  // Column or Box mode: compute column widths.
  std::vector<std::size_t> widths(result.headers.size(), 0U);
  for (std::size_t c = 0U; c < result.headers.size(); ++c) {
    widths[c] = std::max<std::size_t>(widths[c], result.headers[c].size());
  }
  for (const auto& row : result.rows) {
    for (std::size_t c = 0U; c < row.size(); ++c) {
      const std::string_view txt = row[c].type == SQLITE_NULL ? std::string_view{config.null_value}
                                                              : std::string_view{row[c].text};
      widths[c] = std::max(widths[c], txt.size());
    }
  }

  if (config.mode == OutputMode::kColumn) {
    if (print_headers) {
      for (std::size_t c = 0U; c < result.headers.size(); ++c) {
        if (c > 0U) {
          out << "  ";
        }
        out << std::left << std::setw(static_cast<int>(widths[c])) << result.headers[c];
      }
      out << '\n';
      for (std::size_t c = 0U; c < result.headers.size(); ++c) {
        if (c > 0U) {
          out << "  ";
        }
        out << std::string(widths[c], '-');
      }
      out << '\n';
    }
    for (const auto& row : result.rows) {
      for (std::size_t c = 0U; c < row.size(); ++c) {
        if (c > 0U) {
          out << "  ";
        }
        const std::string_view txt = row[c].type == SQLITE_NULL
                                         ? std::string_view{config.null_value}
                                         : std::string_view{row[c].text};
        out << std::left << std::setw(static_cast<int>(widths[c])) << txt;
      }
      out << '\n';
    }
    return;
  }

  // Box mode (ASCII border for guaranteed cross-platform terminal rendering).
  const auto print_border = [&]() {
    out << '+';
    for (const std::size_t w : widths) {
      out << std::string(w + 2U, '-') << '+';
    }
    out << '\n';
  };
  print_border();
  if (print_headers) {
    out << '|';
    for (std::size_t c = 0U; c < result.headers.size(); ++c) {
      out << ' ' << std::left << std::setw(static_cast<int>(widths[c])) << result.headers[c]
          << " |";
    }
    out << '\n';
    print_border();
  }
  for (const auto& row : result.rows) {
    out << '|';
    for (std::size_t c = 0U; c < row.size(); ++c) {
      const std::string_view txt = row[c].type == SQLITE_NULL ? std::string_view{config.null_value}
                                                              : std::string_view{row[c].text};
      out << ' ' << std::left << std::setw(static_cast<int>(widths[c])) << txt << " |";
    }
    out << '\n';
  }
  print_border();
}

struct ShellStreams {
  std::ostream* out = &std::cout;
  std::ostream* err = &std::cerr;
};

class CliShell final {
 public:
  CliShell(ShellConfig cfg, ShellStreams streams) noexcept
      : config_(std::move(cfg)), out_(*streams.out), err_(*streams.err) {}

  ~CliShell() { CloseDb(); }

  CliShell(const CliShell&) = delete;
  CliShell& operator=(const CliShell&) = delete;

  [[nodiscard]] bool OpenDb(const std::string& path) {
    CloseDb();
    const int flags = config_.read_only
                          ? SQLITE_OPEN_READONLY
                          : static_cast<int>(static_cast<unsigned int>(SQLITE_OPEN_READWRITE) |
                                             static_cast<unsigned int>(SQLITE_OPEN_CREATE));
    const std::string effective = path.empty() ? std::string{":memory:"} : path;
    const int rc = sqlite3_open_v2(effective.c_str(), &db_, flags, nullptr);
    if (rc != SQLITE_OK) {
      err_ << "Error: unable to open database \"" << effective
           << "\": " << (db_ != nullptr ? sqlite3_errmsg(db_) : sqlite3_errstr(rc)) << '\n';
      CloseDb();
      return false;
    }
    db_path_ = effective;
    return true;
  }

  void CloseDb() noexcept {
    if (db_ != nullptr) {
      (void)sqlite3_close(db_);
      db_ = nullptr;
    }
  }

  [[nodiscard]] bool ExecuteSql(std::string_view sql) {
    if (db_ == nullptr) {
      err_ << "Error: no open database\n";
      return false;
    }
    if (config_.echo) {
      out_ << sql << '\n';
    }
    const auto start = std::chrono::steady_clock::now();
    const char* cursor = sql.data();
    const char* const end = sql.data() + sql.size();
    bool ok = true;
    while (cursor < end) {
      sqlite3_stmt* stmt = nullptr;
      const char* tail = nullptr;
      const int rc = sqlite3_prepare_v2(db_, cursor, static_cast<int>(end - cursor), &stmt, &tail);
      if (rc != SQLITE_OK) {
        err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
        ok = false;
        break;
      }
      if (stmt == nullptr) {
        if (tail == nullptr || tail <= cursor) {
          break;
        }
        cursor = tail;
        continue;
      }

      const int ncols = sqlite3_column_count(stmt);
      CapturedResult result;
      result.headers.reserve(static_cast<std::size_t>(ncols));
      for (int c = 0; c < ncols; ++c) {
        const char* const name = sqlite3_column_name(stmt, c);
        result.headers.emplace_back(name != nullptr ? name : "");
      }

      int step_rc = SQLITE_OK;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::vector<CapturedCell> row;
        row.reserve(static_cast<std::size_t>(ncols));
        for (int c = 0; c < ncols; ++c) {
          CapturedCell cell;
          cell.type = sqlite3_column_type(stmt, c);
          if (cell.type == SQLITE_INTEGER) {
            cell.int_val = sqlite3_column_int64(stmt, c);
          } else if (cell.type == SQLITE_FLOAT) {
            cell.real_val = sqlite3_column_double(stmt, c);
          }
          if (cell.type != SQLITE_NULL) {
            const unsigned char* const txt = sqlite3_column_text(stmt, c);
            const int len = sqlite3_column_bytes(stmt, c);
            if (txt != nullptr && len > 0) {
              cell.text.assign(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(len));
            }
          }
          row.push_back(std::move(cell));
        }
        result.rows.push_back(std::move(row));
      }
      const int fin_rc = sqlite3_finalize(stmt);
      if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
        err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
        ok = false;
        if (config_.bail) {
          break;
        }
      } else if (ncols > 0 && (!result.rows.empty() || config_.mode == OutputMode::kJson)) {
        RenderResult(result, config_, out_);
      }
      if (tail == nullptr || tail <= cursor) {
        break;
      }
      cursor = tail;
    }
    if (config_.timer) {
      const auto elapsed = std::chrono::steady_clock::now() - start;
      const double secs = std::chrono::duration<double>(elapsed).count();
      std::array<char, 64> buf{};
      std::snprintf(buf.data(), buf.size(), "Run Time: real %.6f", secs);
      out_ << buf.data() << '\n';
    }
    return ok;
  }

  // Returns false when the shell should exit (.quit/.exit).
  [[nodiscard]] bool HandleDotCommand(std::string_view line, bool& had_error) {
    const auto args = SplitShellArgs(line);
    if (args.empty()) {
      return true;
    }
    const std::string cmd = ToLowerAscii(args[0]);
    if (cmd == ".quit" || cmd == ".exit") {
      return false;
    }
    if (cmd == ".help") {
      PrintDotHelp();
      return true;
    }
    if (cmd == ".version") {
      out_ << "modern-sqlite " << sqlite3_libversion() << " (" << sqlite3_sourceid() << ")\n";
      return true;
    }
    if (cmd == ".open") {
      const std::string target = args.size() >= 2U ? args[1] : std::string{":memory:"};
      if (!OpenDb(target)) {
        had_error = true;
      }
      return true;
    }
    if (cmd == ".headers") {
      if (args.size() < 2U) {
        err_ << "Usage: .headers on|off\n";
        had_error = true;
        return true;
      }
      const std::string v = ToLowerAscii(args[1]);
      config_.show_headers = (v == "on" || v == "1" || v == "true" || v == "yes");
      config_.headers_explicit = true;
      return true;
    }
    if (cmd == ".timer") {
      if (args.size() < 2U) {
        err_ << "Usage: .timer on|off\n";
        had_error = true;
        return true;
      }
      const std::string v = ToLowerAscii(args[1]);
      config_.timer = (v == "on" || v == "1" || v == "true" || v == "yes");
      return true;
    }
    if (cmd == ".bail") {
      if (args.size() < 2U) {
        err_ << "Usage: .bail on|off\n";
        had_error = true;
        return true;
      }
      const std::string v = ToLowerAscii(args[1]);
      config_.bail = (v == "on" || v == "1" || v == "true" || v == "yes");
      return true;
    }
    if (cmd == ".echo") {
      if (args.size() < 2U) {
        err_ << "Usage: .echo on|off\n";
        had_error = true;
        return true;
      }
      const std::string v = ToLowerAscii(args[1]);
      config_.echo = (v == "on" || v == "1" || v == "true" || v == "yes");
      return true;
    }
    if (cmd == ".separator") {
      if (args.size() < 2U) {
        err_ << "Usage: .separator COL\n";
        had_error = true;
        return true;
      }
      config_.separator = args[1];
      return true;
    }
    if (cmd == ".nullvalue") {
      config_.null_value = args.size() >= 2U ? args[1] : std::string{};
      return true;
    }
    if (cmd == ".mode") {
      if (args.size() < 2U) {
        err_ << "Usage: .mode list|csv|column|box|json\n";
        had_error = true;
        return true;
      }
      const std::string m = ToLowerAscii(args[1]);
      if (m == "list") {
        config_.mode = OutputMode::kList;
      } else if (m == "csv") {
        config_.mode = OutputMode::kCsv;
      } else if (m == "column") {
        config_.mode = OutputMode::kColumn;
      } else if (m == "box") {
        config_.mode = OutputMode::kBox;
      } else if (m == "json") {
        config_.mode = OutputMode::kJson;
      } else {
        err_ << "Error: unknown mode \"" << args[1] << "\"\n";
        had_error = true;
      }
      return true;
    }
    if (cmd == ".databases") {
      const ShellConfig saved = config_;
      config_.mode = OutputMode::kList;
      config_.separator = ": ";
      config_.headers_explicit = true;
      config_.show_headers = false;
      if (!ExecuteSql("SELECT name, file FROM pragma_database_list;")) {
        // Fallback using PRAGMA directly.
        if (!ExecuteSql("PRAGMA database_list;")) {
          had_error = true;
        }
      }
      config_ = saved;
      return true;
    }
    if (cmd == ".tables") {
      std::string sql =
          "SELECT name FROM sqlite_schema WHERE type IN ('table','view') "
          "AND name NOT LIKE 'sqlite_%'";
      if (args.size() >= 2U) {
        sql.append(" AND name LIKE '");
        for (const char ch : args[1]) {
          if (ch == '\'') {
            sql.push_back('\'');
          }
          sql.push_back(ch);
        }
        sql.push_back('\'');
      }
      sql.append(" ORDER BY name;");
      const ShellConfig saved = config_;
      config_.mode = OutputMode::kList;
      config_.headers_explicit = true;
      config_.show_headers = false;
      if (!ExecuteSql(sql)) {
        had_error = true;
      }
      config_ = saved;
      return true;
    }
    if (cmd == ".indexes") {
      std::string sql = "SELECT name FROM sqlite_schema WHERE type = 'index'";
      if (args.size() >= 2U) {
        sql.append(" AND tbl_name LIKE '");
        for (const char ch : args[1]) {
          if (ch == '\'') {
            sql.push_back('\'');
          }
          sql.push_back(ch);
        }
        sql.push_back('\'');
      }
      sql.append(" ORDER BY name;");
      const ShellConfig saved = config_;
      config_.mode = OutputMode::kList;
      config_.headers_explicit = true;
      config_.show_headers = false;
      if (!ExecuteSql(sql)) {
        had_error = true;
      }
      config_ = saved;
      return true;
    }
    if (cmd == ".schema") {
      std::string sql = "SELECT sql || ';' FROM sqlite_schema WHERE sql IS NOT NULL";
      if (args.size() >= 2U) {
        sql.append(" AND name LIKE '");
        for (const char ch : args[1]) {
          if (ch == '\'') {
            sql.push_back('\'');
          }
          sql.push_back(ch);
        }
        sql.push_back('\'');
      }
      sql.append(" ORDER BY rowid;");
      const ShellConfig saved = config_;
      config_.mode = OutputMode::kList;
      config_.headers_explicit = true;
      config_.show_headers = false;
      if (!ExecuteSql(sql)) {
        had_error = true;
      }
      config_ = saved;
      return true;
    }
    if (cmd == ".read") {
      if (args.size() < 2U) {
        err_ << "Usage: .read FILENAME\n";
        had_error = true;
        return true;
      }
      std::ifstream file(args[1]);
      if (!file.is_open()) {
        err_ << "Error: cannot open \"" << args[1] << "\"\n";
        had_error = true;
        return true;
      }
      if (!RunStream(file, false)) {
        had_error = true;
      }
      return true;
    }
    if (cmd == ".dump") {
      const std::string filter = args.size() >= 2U ? args[1] : std::string{};
      if (!DumpDatabase(filter)) {
        had_error = true;
      }
      return true;
    }
    err_ << "Error: unknown command or invalid arguments: \"" << args[0]
         << "\". Enter \".help\" for help\n";
    had_error = true;
    return true;
  }

  [[nodiscard]] bool RunStream(std::istream& in, bool interactive) {
    bool all_ok = true;
    std::string buffer;
    std::string line;
    while (true) {
      if (interactive) {
        out_ << (buffer.empty() ? "modern-sqlite> " : "          ...> ") << std::flush;
      }
      if (!std::getline(in, line)) {
        break;
      }
      if (buffer.empty()) {
        const std::string trimmed = TrimSpaces(line);
        if (trimmed.empty()) {
          continue;
        }
        if (trimmed[0] == '.') {
          bool dot_err = false;
          const bool keep_going = HandleDotCommand(trimmed, dot_err);
          if (dot_err) {
            all_ok = false;
            if (config_.bail) {
              return false;
            }
          }
          if (!keep_going) {
            return all_ok;
          }
          continue;
        }
      }
      if (!buffer.empty()) {
        buffer.push_back('\n');
      }
      buffer.append(line);
      if (sqlite3_complete(buffer.c_str()) != 0) {
        const bool ok = ExecuteSql(buffer);
        buffer.clear();
        if (!ok) {
          all_ok = false;
          if (config_.bail) {
            return false;
          }
        }
      }
    }
    const std::string leftover = TrimSpaces(buffer);
    if (!leftover.empty()) {
      if (!ExecuteSql(leftover)) {
        all_ok = false;
      }
    }
    return all_ok;
  }

 private:
  void PrintDotHelp() {
    out_ << ".bail on|off             Stop after hitting an error\n"
         << ".databases               List names and files of attached databases\n"
         << ".dump ?TABLE?            Render database content as SQL\n"
         << ".echo on|off             Turn command echo on or off\n"
         << ".exit / .quit            Exit this program\n"
         << ".headers on|off          Turn display of headers on or off\n"
         << ".help                    Show this help message\n"
         << ".indexes ?TABLE?         Show names of indexes\n"
         << ".mode MODE               Set output mode: list, csv, column, box, json\n"
         << ".nullvalue STRING        Use STRING in place of NULL values\n"
         << ".open ?FILE?             Close existing database and reopen FILE\n"
         << ".read FILE               Read input from FILE\n"
         << ".schema ?PATTERN?        Show the CREATE statements matching PATTERN\n"
         << ".separator COL           Change the column separator for list mode\n"
         << ".tables ?PATTERN?        List names of tables matching LIKE pattern\n"
         << ".timer on|off            Turn SQL timer on or off\n"
         << ".version                 Show library version\n";
  }

  [[nodiscard]] bool DumpDatabase(const std::string& filter) {
    if (db_ == nullptr) {
      err_ << "Error: no open database\n";
      return false;
    }
    out_ << "PRAGMA foreign_keys=OFF;\nBEGIN TRANSACTION;\n";
    sqlite3_stmt* schema_stmt = nullptr;
    const std::string query =
        "SELECT type, name, sql FROM sqlite_schema WHERE sql IS NOT NULL ORDER BY rowid;";
    if (sqlite3_prepare_v2(db_, query.c_str(), -1, &schema_stmt, nullptr) != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    struct SchemaRow {
      std::string type;
      std::string name;
      std::string sql;
    };
    std::vector<SchemaRow> schema_rows;
    while (sqlite3_step(schema_stmt) == SQLITE_ROW) {
      const auto* const tptr = sqlite3_column_text(schema_stmt, 0);
      const auto* const nptr = sqlite3_column_text(schema_stmt, 1);
      const auto* const sptr = sqlite3_column_text(schema_stmt, 2);
      schema_rows.push_back(SchemaRow{
          .type = tptr != nullptr ? reinterpret_cast<const char*>(tptr) : "",
          .name = nptr != nullptr ? reinterpret_cast<const char*>(nptr) : "",
          .sql = sptr != nullptr ? reinterpret_cast<const char*>(sptr) : "",
      });
    }
    (void)sqlite3_finalize(schema_stmt);

    std::vector<std::string> deferred_ddls;
    for (const SchemaRow& item : schema_rows) {
      if (!filter.empty() && ToLowerAscii(item.name) != ToLowerAscii(filter)) {
        continue;
      }
      if (item.type == "table") {
        if (ToLowerAscii(item.name).starts_with("sqlite_")) {
          continue;
        }
        out_ << item.sql << ";\n";
        sqlite3_stmt* row_stmt = nullptr;
        const std::string sel = "SELECT * FROM " + SqlQuoteIdent(item.name) + ";";
        if (sqlite3_prepare_v2(db_, sel.c_str(), -1, &row_stmt, nullptr) == SQLITE_OK) {
          const int ncols = sqlite3_column_count(row_stmt);
          while (sqlite3_step(row_stmt) == SQLITE_ROW) {
            out_ << "INSERT INTO " << SqlQuoteIdent(item.name) << " VALUES(";
            for (int c = 0; c < ncols; ++c) {
              if (c > 0) {
                out_ << ',';
              }
              out_ << FormatSqlLiteral(row_stmt, c);
            }
            out_ << ");\n";
          }
          (void)sqlite3_finalize(row_stmt);
        }
      } else {
        deferred_ddls.push_back(item.sql);
      }
    }
    for (const std::string& ddl : deferred_ddls) {
      out_ << ddl << ";\n";
    }
    out_ << "COMMIT;\n";
    return true;
  }

  ShellConfig config_{};
  sqlite3* db_ = nullptr;
  std::string db_path_{};
  std::ostream& out_;
  std::ostream& err_;
};

void PrintCliUsage(std::ostream& out) {
  out << "Usage: modern-sqlite [OPTIONS] [DATABASE [SQL ...]]\n"
      << "Options:\n"
      << "  -bail                Stop after hitting an error\n"
      << "  -box                 Set output mode to 'box'\n"
      << "  -cmd COMMAND         Run COMMAND before reading stdin\n"
      << "  -column              Set output mode to 'column'\n"
      << "  -csv                 Set output mode to 'csv'\n"
      << "  -header              Turn headers on\n"
      << "  -help / --help       Show this help message\n"
      << "  -json                Set output mode to 'json'\n"
      << "  -list                Set output mode to 'list'\n"
      << "  -noheader            Turn headers off\n"
      << "  -nullvalue TEXT      Set text string for NULL values\n"
      << "  -readonly            Open the database read-only\n"
      << "  -separator SEP       Set output column separator\n"
      << "  -version / --version Show Modern SQLite version\n";
}

}  // namespace

int main(int argc, char** argv) {  // NOLINT(misc-const-correctness)
  ShellConfig config{};
  std::vector<std::string> init_commands;
  std::string db_path;
  std::vector<std::string> trailing_sql;
  bool seen_db = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    if (!seen_db && !arg.empty() && arg[0] == '-') {
      if (arg == "-help" || arg == "--help" || arg == "-h") {
        PrintCliUsage(std::cout);
        return 0;
      }
      if (arg == "-version" || arg == "--version" || arg == "-v") {
        std::cout << "modern-sqlite " << sqlite3_libversion() << " (" << sqlite3_sourceid()
                  << ")\n";
        return 0;
      }
      if (arg == "-readonly") {
        config.read_only = true;
      } else if (arg == "-header") {
        config.show_headers = true;
        config.headers_explicit = true;
      } else if (arg == "-noheader") {
        config.show_headers = false;
        config.headers_explicit = true;
      } else if (arg == "-list") {
        config.mode = OutputMode::kList;
      } else if (arg == "-csv") {
        config.mode = OutputMode::kCsv;
      } else if (arg == "-column") {
        config.mode = OutputMode::kColumn;
      } else if (arg == "-box") {
        config.mode = OutputMode::kBox;
      } else if (arg == "-json") {
        config.mode = OutputMode::kJson;
      } else if (arg == "-bail") {
        config.bail = true;
      } else if (arg == "-separator" && i + 1 < argc) {
        config.separator = argv[++i];
      } else if (arg == "-nullvalue" && i + 1 < argc) {
        config.null_value = argv[++i];
      } else if (arg == "-cmd" && i + 1 < argc) {
        init_commands.emplace_back(argv[++i]);
      } else {
        std::cerr << "Error: unknown option: " << arg << '\n';
        return 1;
      }
    } else if (!seen_db) {
      db_path = std::string{arg};
      seen_db = true;
    } else {
      trailing_sql.emplace_back(arg);
    }
  }

  CliShell shell{config, ShellStreams{.out = &std::cout, .err = &std::cerr}};
  if (!shell.OpenDb(db_path)) {
    return 1;
  }

  bool ok = true;
  for (const std::string& cmd : init_commands) {
    const std::string trimmed = TrimSpaces(cmd);
    if (!trimmed.empty() && trimmed[0] == '.') {
      bool dot_err = false;
      const bool cont = shell.HandleDotCommand(trimmed, dot_err);
      if (dot_err) {
        ok = false;
        if (config.bail) {
          return 1;
        }
      }
      if (!cont) {
        return ok ? 0 : 1;
      }
    } else if (!trimmed.empty()) {
      if (!shell.ExecuteSql(trimmed)) {
        ok = false;
        if (config.bail) {
          return 1;
        }
      }
    }
  }

  if (!trailing_sql.empty()) {
    for (const std::string& item : trailing_sql) {
      const std::string trimmed = TrimSpaces(item);
      if (!trimmed.empty() && trimmed[0] == '.') {
        bool dot_err = false;
        const bool cont = shell.HandleDotCommand(trimmed, dot_err);
        if (dot_err) {
          ok = false;
          if (config.bail) {
            return 1;
          }
        }
        if (!cont) {
          return ok ? 0 : 1;
        }
      } else if (!trimmed.empty()) {
        if (!shell.ExecuteSql(trimmed)) {
          ok = false;
          if (config.bail) {
            return 1;
          }
        }
      }
    }
    return ok ? 0 : 1;
  }

  const bool interactive = IsInteractiveStdin();
  if (interactive) {
    std::cout << "Modern SQLite version " << sqlite3_libversion()
              << "\nEnter \".help\" for usage hints.\n";
  }
  if (!shell.RunStream(std::cin, interactive)) {
    ok = false;
  }
  return ok ? 0 : 1;
}
