#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

inline constexpr std::size_t kMaxReadDepth = 64U;

enum class OutputMode : std::uint8_t {
  List,
  Csv,
  Column,
  Box,
  Json,
};

struct ShellConfig {
  OutputMode mode = OutputMode::List;
  std::string separator = "|";
  bool separator_explicit = false;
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

[[nodiscard]] std::optional<bool> ParseBoolToggle(std::string_view value) {
  const std::string lower = ToLowerAscii(value);
  if (lower == "on" || lower == "1" || lower == "true" || lower == "yes") {
    return true;
  }
  if (lower == "off" || lower == "0" || lower == "false" || lower == "no") {
    return false;
  }
  return std::nullopt;
}

[[nodiscard]] bool HasOnlyWhitespaceOrComments(std::string_view sql) noexcept {
  std::size_t i = 0U;
  while (i < sql.size()) {
    const char ch = sql[i];
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v') {
      ++i;
      continue;
    }
    if (ch == '-' && i + 1U < sql.size() && sql[i + 1U] == '-') {
      i += 2U;
      while (i < sql.size() && sql[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (ch == '/' && i + 1U < sql.size() && sql[i + 1U] == '*') {
      i += 2U;
      bool closed = false;
      while (i + 1U < sql.size()) {
        if (sql[i] == '*' && sql[i + 1U] == '/') {
          i += 2U;
          closed = true;
          break;
        }
        ++i;
      }
      if (!closed) {
        return false;
      }
      continue;
    }
    return false;
  }
  return true;
}

[[nodiscard]] bool IsAsciiIdentChar(unsigned char ch) noexcept {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
         ch == '_';
}

[[nodiscard]] bool EqualsAsciiCaseInsensitive(std::string_view left,
                                              std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < left.size(); ++i) {
    auto a = static_cast<unsigned char>(left[i]);
    auto b = static_cast<unsigned char>(right[i]);
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<unsigned char>(a + ('a' - 'A'));
    }
    if (b >= 'A' && b <= 'Z') {
      b = static_cast<unsigned char>(b + ('a' - 'A'));
    }
    if (a != b) {
      return false;
    }
  }
  return true;
}

// Advances past the current SQL statement using SQLite's canonical trigger-aware 8-state DFA
// (matching sqlite3_complete) so a failed CREATE [TEMP|TEMPORARY] TRIGGER ... BEGIN ...; END;
// is skipped atomically without executing statements inside its body or committing transactions.
[[nodiscard]] const char* SkipToNextStatement(const char* cursor, const char* end) noexcept {
  enum class State : std::uint8_t {
    Start = 0,
    Normal = 1,
    Create = 2,
    Trigger1 = 3,
    Trigger2 = 4,
    TriggerSemi = 5,
    TriggerEnd = 6,
    Explain = 7,
  };
  enum class Tok : std::uint8_t {
    Semi = 0,
    Ws = 1,
    Other = 2,
    Explain = 3,
    Create = 4,
    Temp = 5,
    Trigger = 6,
    End = 7,
  };
  constexpr std::array<std::array<State, 8>, 8> kTrans = {{
      // Start
      {State::Start, State::Start, State::Normal, State::Explain, State::Create, State::Normal,
       State::Normal, State::Normal},
      // Normal
      {State::Start, State::Normal, State::Normal, State::Normal, State::Normal, State::Normal,
       State::Normal, State::Normal},
      // Create
      {State::Start, State::Create, State::Normal, State::Normal, State::Normal, State::Create,
       State::Trigger1, State::Normal},
      // Trigger1
      {State::TriggerSemi, State::Trigger1, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::Trigger2},
      // Trigger2
      {State::TriggerSemi, State::Trigger2, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::Trigger2},
      // TriggerSemi
      {State::TriggerSemi, State::TriggerSemi, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::TriggerEnd},
      // TriggerEnd
      {State::Start, State::TriggerEnd, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::Trigger2},
      // Explain
      {State::Start, State::Explain, State::Normal, State::Explain, State::Create, State::Normal,
       State::Normal, State::Normal},
  }};

  State state = State::Start;
  const char* p = cursor;
  while (p < end) {
    const auto ch = static_cast<unsigned char>(*p);
    Tok tok = Tok::Other;
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v') {
      ++p;
      tok = Tok::Ws;
    } else if (*p == ';') {
      ++p;
      tok = Tok::Semi;
    } else if (*p == '-' && p + 1 < end && p[1] == '-') {
      p += 2;
      while (p < end && *p != '\n') {
        ++p;
      }
      if (p < end) {
        ++p;
      }
      tok = Tok::Ws;
    } else if (*p == '/' && p + 1 < end && p[1] == '*') {
      p += 2;
      while (p + 1 < end && !(*p == '*' && p[1] == '/')) {
        ++p;
      }
      p = (p + 1 < end) ? (p + 2) : end;
      tok = Tok::Ws;
    } else if (*p == '\'' || *p == '"' || *p == '`') {
      const char q = *p++;
      while (p < end) {
        if (*p == q) {
          ++p;
          if (p < end && *p == q) {
            ++p;
            continue;
          }
          break;
        }
        ++p;
      }
      tok = Tok::Other;
    } else if (*p == '[') {
      ++p;
      while (p < end && *p != ']') {
        ++p;
      }
      if (p < end) {
        ++p;
      }
      tok = Tok::Other;
    } else if (IsAsciiIdentChar(ch)) {
      const char* const word_start = p;
      while (p < end && IsAsciiIdentChar(static_cast<unsigned char>(*p))) {
        ++p;
      }
      const std::string_view word{word_start, static_cast<std::size_t>(p - word_start)};
      if (EqualsAsciiCaseInsensitive(word, "explain")) {
        tok = Tok::Explain;
      } else if (EqualsAsciiCaseInsensitive(word, "create")) {
        tok = Tok::Create;
      } else if (EqualsAsciiCaseInsensitive(word, "temp") ||
                 EqualsAsciiCaseInsensitive(word, "temporary")) {
        tok = Tok::Temp;
      } else if (EqualsAsciiCaseInsensitive(word, "trigger")) {
        tok = Tok::Trigger;
      } else if (EqualsAsciiCaseInsensitive(word, "end")) {
        tok = Tok::End;
      } else {
        tok = Tok::Other;
      }
    } else {
      ++p;
      tok = Tok::Other;
    }
    state = kTrans[static_cast<std::size_t>(state)][static_cast<std::size_t>(tok)];
    if (tok == Tok::Semi && state == State::Start) {
      return p;
    }
  }
  return end;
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
        // Only unescape \" and \\ inside double quotes so Windows paths like "C:\temp\a.sql"
        // are preserved intact.
        if (quote == '"' && line[i] == '\\' && i + 1U < line.size() &&
            (line[i + 1U] == '"' || line[i + 1U] == '\\')) {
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

[[nodiscard]] std::size_t Utf8DisplayWidth(std::string_view text) noexcept {
  std::size_t count = 0U;
  std::size_t i = 0U;
  while (i < text.size()) {
    const auto lead = static_cast<std::uint8_t>(static_cast<unsigned char>(text[i]));
    std::size_t step = 1U;
    if ((lead & 0x80U) == 0U) {
      step = 1U;
    } else if ((lead & 0xE0U) == 0xC0U) {
      step = 2U;
    } else if ((lead & 0xF0U) == 0xE0U) {
      step = 3U;
    } else if ((lead & 0xF8U) == 0xF0U) {
      step = 4U;
    }
    i += std::min(step, text.size() - i);
    ++count;
  }
  return count;
}

[[nodiscard]] std::string SanitizeTabularCell(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char ch : value) {
    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '\0') {
      out.push_back(' ');
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

[[nodiscard]] std::string EscapeCsv(std::string_view value, std::string_view separator) {
  bool needs_quote = false;
  if (!separator.empty() && value.find(separator) != std::string_view::npos) {
    needs_quote = true;
  }
  if (!needs_quote) {
    for (const char ch : value) {
      if (ch == '"' || ch == '\n' || ch == '\r') {
        needs_quote = true;
        break;
      }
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

[[nodiscard]] std::size_t ValidUtf8SequenceLength(std::string_view text, std::size_t pos) noexcept {
  if (pos >= text.size()) {
    return 0U;
  }
  const auto b0 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos]));
  if (b0 < 0x80U) {
    return 1U;
  }
  if ((b0 & 0xE0U) == 0xC0U && pos + 1U < text.size()) {
    const auto b1 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos + 1U]));
    if (b0 >= 0xC2U && (b1 & 0xC0U) == 0x80U) {
      return 2U;
    }
    return 0U;
  }
  if ((b0 & 0xF0U) == 0xE0U && pos + 2U < text.size()) {
    const auto b1 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos + 1U]));
    const auto b2 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos + 2U]));
    const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x0FU) << 12U) |
                             (static_cast<std::uint32_t>(b1 & 0x3FU) << 6U) |
                             static_cast<std::uint32_t>(b2 & 0x3FU);
    if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && cp >= 0x800U &&
        !(cp >= 0xD800U && cp <= 0xDFFFU)) {
      return 3U;
    }
    return 0U;
  }
  if ((b0 & 0xF8U) == 0xF0U && pos + 3U < text.size()) {
    const auto b1 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos + 1U]));
    const auto b2 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos + 2U]));
    const auto b3 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[pos + 3U]));
    const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x07U) << 18U) |
                             (static_cast<std::uint32_t>(b1 & 0x3FU) << 12U) |
                             (static_cast<std::uint32_t>(b2 & 0x3FU) << 6U) |
                             static_cast<std::uint32_t>(b3 & 0x3FU);
    if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U && cp >= 0x10000U &&
        cp <= 0x10FFFFU) {
      return 4U;
    }
    return 0U;
  }
  return 0U;
}

[[nodiscard]] std::string EscapeJsonString(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2U);
  out.push_back('"');
  std::size_t i = 0U;
  while (i < value.size()) {
    const auto ch = static_cast<unsigned char>(value[i]);
    switch (ch) {
      case '"':
        out.append("\\\"");
        ++i;
        break;
      case '\\':
        out.append("\\\\");
        ++i;
        break;
      case '\b':
        out.append("\\b");
        ++i;
        break;
      case '\f':
        out.append("\\f");
        ++i;
        break;
      case '\n':
        out.append("\\n");
        ++i;
        break;
      case '\r':
        out.append("\\r");
        ++i;
        break;
      case '\t':
        out.append("\\t");
        ++i;
        break;
      default:
        if (ch < 0x20U || ch == 0x7FU) {
          std::array<char, 8> buf{};
          std::snprintf(buf.data(), buf.size(), "\\u%04x", static_cast<unsigned int>(ch));
          out.append(buf.data());
          ++i;
        } else if (ch >= 0x80U) {
          const std::size_t seq_len = ValidUtf8SequenceLength(value, i);
          if (seq_len > 0U) {
            out.append(value.data() + i, seq_len);
            i += seq_len;
          } else {
            std::array<char, 8> buf{};
            std::snprintf(buf.data(), buf.size(), "\\u%04x", static_cast<unsigned int>(ch));
            out.append(buf.data());
            ++i;
          }
        } else {
          out.push_back(static_cast<char>(ch));
          ++i;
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

[[nodiscard]] std::string SqlQuoteTextLiteral(std::string_view sv) {
  const auto append_quoted_chunk = [](std::string& dst, std::string_view chunk) {
    dst.push_back('\'');
    for (const char ch : chunk) {
      if (ch == '\'') {
        dst.push_back('\'');
      }
      dst.push_back(ch);
    }
    dst.push_back('\'');
  };
  const auto is_special = [](char ch) noexcept -> bool {
    return ch == '\0' || ch == '\r' || ch == '\n';
  };
  const auto find_special = [&](std::size_t from) noexcept -> std::size_t {
    for (std::size_t i = from; i < sv.size(); ++i) {
      if (is_special(sv[i])) {
        return i;
      }
    }
    return std::string_view::npos;
  };
  if (find_special(0U) == std::string_view::npos) {
    std::string out;
    out.reserve(sv.size() + 2U);
    append_quoted_chunk(out, sv);
    return out;
  }
  // Preserve embedded NUL, CR, and LF bytes via SQLite char() concatenation so dumped INSERT
  // statements remain single-line and immune to text-mode newline translation.
  std::string out;
  out.reserve(sv.size() + 24U);
  std::size_t pos = 0U;
  bool first = true;
  while (pos <= sv.size()) {
    const std::size_t sp = find_special(pos);
    const std::string_view chunk =
        sp == std::string_view::npos ? sv.substr(pos) : sv.substr(pos, sp - pos);
    if (!chunk.empty() || (first && sp == std::string_view::npos)) {
      if (!first) {
        out.append("||");
      }
      append_quoted_chunk(out, chunk);
      first = false;
    }
    if (sp == std::string_view::npos) {
      break;
    }
    if (!first) {
      out.append("||");
    }
    if (sv[sp] == '\0') {
      out.append("char(0)");
    } else if (sv[sp] == '\r') {
      out.append("char(13)");
    } else {
      out.append("char(10)");
    }
    first = false;
    pos = sp + 1U;
  }
  return out;
}

void WriteDdlStatement(std::ostream& out, std::string_view sql) {
  out << sql;
  const std::size_t last_nl = sql.rfind('\n');
  const std::string_view tail = last_nl == std::string_view::npos ? sql : sql.substr(last_nl + 1U);
  if (tail.find("--") != std::string_view::npos) {
    out << "\n;\n";
  } else {
    out << ";\n";
  }
}

[[nodiscard]] std::string FormatSqlLiteral(sqlite3_stmt* stmt, int col) {
  const int type = sqlite3_column_type(stmt, col);
  switch (type) {
    case SQLITE_NULL:
      return "NULL";
    case SQLITE_INTEGER:
      return std::to_string(sqlite3_column_int64(stmt, col));
    case SQLITE_FLOAT: {
      const double d = sqlite3_column_double(stmt, col);
      if (std::isnan(d)) {
        return "NULL";
      }
      if (std::isinf(d)) {
        return std::signbit(d) ? "-9.0e999" : "9.0e999";
      }
      std::array<char, 64> buf{};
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
      return SqlQuoteTextLiteral(sv);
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

[[nodiscard]] CapturedCell CaptureColumnCell(sqlite3_stmt* stmt, int col) {
  CapturedCell cell;
  cell.type = sqlite3_column_type(stmt, col);
  if (cell.type == SQLITE_INTEGER) {
    cell.int_val = sqlite3_column_int64(stmt, col);
    const unsigned char* const txt = sqlite3_column_text(stmt, col);
    const int len = sqlite3_column_bytes(stmt, col);
    if (txt != nullptr && len > 0) {
      cell.text.assign(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(len));
    }
  } else if (cell.type == SQLITE_FLOAT) {
    cell.real_val = sqlite3_column_double(stmt, col);
    const unsigned char* const txt = sqlite3_column_text(stmt, col);
    const int len = sqlite3_column_bytes(stmt, col);
    if (txt != nullptr && len > 0) {
      cell.text.assign(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(len));
    }
  } else if (cell.type == SQLITE_BLOB) {
    const auto* const ptr = static_cast<const char*>(sqlite3_column_blob(stmt, col));
    const int len = sqlite3_column_bytes(stmt, col);
    if (ptr != nullptr && len > 0) {
      cell.text.assign(ptr, static_cast<std::size_t>(len));
    }
  } else if (cell.type == SQLITE_TEXT) {
    const unsigned char* const txt = sqlite3_column_text(stmt, col);
    const int len = sqlite3_column_bytes(stmt, col);
    if (txt != nullptr && len > 0) {
      cell.text.assign(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(len));
    }
  }
  return cell;
}

void WriteJsonCellValue(std::ostream& out, const CapturedCell& cell) {
  if (cell.type == SQLITE_NULL) {
    out << "null";
  } else if (cell.type == SQLITE_INTEGER) {
    out << cell.int_val;
  } else if (cell.type == SQLITE_FLOAT) {
    if (std::isnan(cell.real_val)) {
      out << "null";
    } else if (std::isinf(cell.real_val)) {
      out << (std::signbit(cell.real_val) ? "-9.0e+999" : "9.0e+999");
    } else {
      std::array<char, 64> buf{};
      std::snprintf(buf.data(), buf.size(), "%.17g", cell.real_val);
      out << buf.data();
    }
  } else {
    out << EscapeJsonString(cell.text);
  }
}

struct CapturedResult {
  std::vector<std::string> headers{};
  std::vector<std::vector<CapturedCell>> rows{};
};

void WritePaddedCell(std::ostream& out, std::string_view text, std::size_t col_width) {
  out << text;
  const std::size_t display_w = Utf8DisplayWidth(text);
  if (col_width > display_w) {
    out << std::string(col_width - display_w, ' ');
  }
}

void RenderTabularResult(const CapturedResult& result, const ShellConfig& config,
                         std::ostream& out) {
  if (result.headers.empty()) {
    return;
  }
  const bool print_headers = config.headers_explicit ? config.show_headers : true;

  std::vector<std::string> sanitized_headers;
  sanitized_headers.reserve(result.headers.size());
  std::vector<std::size_t> widths(result.headers.size(), 0U);
  for (std::size_t c = 0U; c < result.headers.size(); ++c) {
    sanitized_headers.push_back(SanitizeTabularCell(result.headers[c]));
    widths[c] = std::max<std::size_t>(widths[c], Utf8DisplayWidth(sanitized_headers[c]));
  }
  std::vector<std::vector<std::string>> sanitized_rows;
  sanitized_rows.reserve(result.rows.size());
  for (const auto& row : result.rows) {
    std::vector<std::string> srow;
    srow.reserve(row.size());
    for (std::size_t c = 0U; c < row.size(); ++c) {
      const std::string_view raw = row[c].type == SQLITE_NULL ? std::string_view{config.null_value}
                                                              : std::string_view{row[c].text};
      srow.push_back(SanitizeTabularCell(raw));
      widths[c] = std::max(widths[c], Utf8DisplayWidth(srow.back()));
    }
    sanitized_rows.push_back(std::move(srow));
  }

  if (config.mode == OutputMode::Column) {
    if (print_headers) {
      for (std::size_t c = 0U; c < sanitized_headers.size(); ++c) {
        if (c > 0U) {
          out << "  ";
        }
        WritePaddedCell(out, sanitized_headers[c], widths[c]);
      }
      out << '\n';
      for (std::size_t c = 0U; c < sanitized_headers.size(); ++c) {
        if (c > 0U) {
          out << "  ";
        }
        out << std::string(widths[c], '-');
      }
      out << '\n';
    }
    for (const auto& row : sanitized_rows) {
      for (std::size_t c = 0U; c < row.size(); ++c) {
        if (c > 0U) {
          out << "  ";
        }
        WritePaddedCell(out, row[c], widths[c]);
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
    for (std::size_t c = 0U; c < sanitized_headers.size(); ++c) {
      out << ' ';
      WritePaddedCell(out, sanitized_headers[c], widths[c]);
      out << " |";
    }
    out << '\n';
    print_border();
  }
  for (const auto& row : sanitized_rows) {
    out << '|';
    for (std::size_t c = 0U; c < row.size(); ++c) {
      out << ' ';
      WritePaddedCell(out, row[c], widths[c]);
      out << " |";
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

  [[nodiscard]] bool bail() const noexcept { return config_.bail; }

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
      const auto remaining = static_cast<std::size_t>(end - cursor);
      const int prepare_len = remaining > static_cast<std::size_t>(std::numeric_limits<int>::max())
                                  ? std::numeric_limits<int>::max()
                                  : static_cast<int>(remaining);
      const int rc = sqlite3_prepare_v2(db_, cursor, prepare_len, &stmt, &tail);
      if (rc != SQLITE_OK) {
        err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
        ok = false;
        if (config_.bail) {
          break;
        }
        const char* const next = SkipToNextStatement(cursor, end);
        if (next <= cursor) {
          break;
        }
        cursor = next;
        continue;
      }
      if (stmt == nullptr) {
        if (tail == nullptr || tail <= cursor) {
          break;
        }
        cursor = tail;
        continue;
      }

      const int ncols = sqlite3_column_count(stmt);
      std::vector<std::string> headers;
      headers.reserve(static_cast<std::size_t>(ncols));
      for (int c = 0; c < ncols; ++c) {
        const char* const name = sqlite3_column_name(stmt, c);
        headers.emplace_back(name != nullptr ? name : "");
      }

      const bool streaming_mode = config_.mode == OutputMode::List ||
                                  config_.mode == OutputMode::Csv ||
                                  config_.mode == OutputMode::Json;
      const bool print_headers = config_.headers_explicit ? config_.show_headers : false;

      CapturedResult buffered;
      if (!streaming_mode) {
        buffered.headers = headers;
      }

      bool emitted_any_row = false;
      bool emitted_json_open = false;
      int step_rc = SQLITE_OK;
      while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (!streaming_mode) {
          std::vector<CapturedCell> row;
          row.reserve(static_cast<std::size_t>(ncols));
          for (int c = 0; c < ncols; ++c) {
            row.push_back(CaptureColumnCell(stmt, c));
          }
          buffered.rows.push_back(std::move(row));
          continue;
        }
        if (ncols == 0) {
          continue;
        }
        if (config_.mode == OutputMode::Json) {
          if (!emitted_json_open) {
            out_ << '[';
            emitted_json_open = true;
          } else {
            out_ << ",\n";
          }
          out_ << '{';
          for (int c = 0; c < ncols; ++c) {
            if (c > 0) {
              out_ << ',';
            }
            out_ << EscapeJsonString(headers[static_cast<std::size_t>(c)]) << ':';
            WriteJsonCellValue(out_, CaptureColumnCell(stmt, c));
          }
          out_ << '}';
          emitted_any_row = true;
        } else if (config_.mode == OutputMode::List) {
          if (!emitted_any_row && print_headers) {
            for (int c = 0; c < ncols; ++c) {
              if (c > 0) {
                out_ << config_.separator;
              }
              out_ << headers[static_cast<std::size_t>(c)];
            }
            out_ << '\n';
          }
          for (int c = 0; c < ncols; ++c) {
            if (c > 0) {
              out_ << config_.separator;
            }
            const CapturedCell cell = CaptureColumnCell(stmt, c);
            out_ << (cell.type == SQLITE_NULL ? config_.null_value : cell.text);
          }
          out_ << '\n';
          emitted_any_row = true;
        } else {  // OutputMode::Csv
          if (!emitted_any_row && print_headers) {
            for (int c = 0; c < ncols; ++c) {
              if (c > 0) {
                out_ << config_.separator;
              }
              out_ << EscapeCsv(headers[static_cast<std::size_t>(c)], config_.separator);
            }
            out_ << '\n';
          }
          for (int c = 0; c < ncols; ++c) {
            if (c > 0) {
              out_ << config_.separator;
            }
            const CapturedCell cell = CaptureColumnCell(stmt, c);
            out_ << EscapeCsv(cell.type == SQLITE_NULL ? std::string_view{config_.null_value}
                                                       : std::string_view{cell.text},
                              config_.separator);
          }
          out_ << '\n';
          emitted_any_row = true;
        }
      }
      const int fin_rc = sqlite3_finalize(stmt);
      if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
        if (emitted_json_open) {
          out_ << "]\n";
        }
        err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
        ok = false;
        if (config_.bail) {
          break;
        }
      } else if (ncols > 0) {
        if (config_.mode == OutputMode::Json) {
          if (!emitted_json_open) {
            out_ << "[]\n";
          } else {
            out_ << "]\n";
          }
        } else if (!streaming_mode && !buffered.rows.empty()) {
          RenderTabularResult(buffered, config_, out_);
        }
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
      const auto parsed = ParseBoolToggle(args[1]);
      if (!parsed.has_value()) {
        err_ << "Error: invalid boolean value \"" << args[1] << "\" for .headers\n";
        had_error = true;
        return true;
      }
      config_.show_headers = *parsed;
      config_.headers_explicit = true;
      return true;
    }
    if (cmd == ".timer") {
      if (args.size() < 2U) {
        err_ << "Usage: .timer on|off\n";
        had_error = true;
        return true;
      }
      const auto parsed = ParseBoolToggle(args[1]);
      if (!parsed.has_value()) {
        err_ << "Error: invalid boolean value \"" << args[1] << "\" for .timer\n";
        had_error = true;
        return true;
      }
      config_.timer = *parsed;
      return true;
    }
    if (cmd == ".bail") {
      if (args.size() < 2U) {
        err_ << "Usage: .bail on|off\n";
        had_error = true;
        return true;
      }
      const auto parsed = ParseBoolToggle(args[1]);
      if (!parsed.has_value()) {
        err_ << "Error: invalid boolean value \"" << args[1] << "\" for .bail\n";
        had_error = true;
        return true;
      }
      config_.bail = *parsed;
      return true;
    }
    if (cmd == ".echo") {
      if (args.size() < 2U) {
        err_ << "Usage: .echo on|off\n";
        had_error = true;
        return true;
      }
      const auto parsed = ParseBoolToggle(args[1]);
      if (!parsed.has_value()) {
        err_ << "Error: invalid boolean value \"" << args[1] << "\" for .echo\n";
        had_error = true;
        return true;
      }
      config_.echo = *parsed;
      return true;
    }
    if (cmd == ".separator") {
      if (args.size() < 2U) {
        err_ << "Usage: .separator COL\n";
        had_error = true;
        return true;
      }
      config_.separator = args[1];
      config_.separator_explicit = true;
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
        config_.mode = OutputMode::List;
        if (!config_.separator_explicit) {
          config_.separator = "|";
        }
      } else if (m == "csv") {
        config_.mode = OutputMode::Csv;
        if (!config_.separator_explicit) {
          config_.separator = ",";
        }
      } else if (m == "column") {
        config_.mode = OutputMode::Column;
      } else if (m == "box") {
        config_.mode = OutputMode::Box;
      } else if (m == "json") {
        config_.mode = OutputMode::Json;
      } else {
        err_ << "Error: unknown mode \"" << args[1] << "\"\n";
        had_error = true;
      }
      return true;
    }
    if (cmd == ".databases") {
      if (!ListDatabases()) {
        had_error = true;
      }
      return true;
    }
    if (cmd == ".tables") {
      std::string sql =
          "SELECT name FROM sqlite_schema WHERE type IN ('table','view') "
          "AND name NOT LIKE 'sqlite_%'";
      if (args.size() >= 2U) {
        sql.append(" AND name LIKE ");
        sql.append(SqlQuoteTextLiteral(args[1]));
      }
      sql.append(" ORDER BY name;");
      const ShellConfig saved = config_;
      config_.mode = OutputMode::List;
      config_.headers_explicit = true;
      config_.show_headers = false;
      config_.echo = false;
      config_.timer = false;
      if (!ExecuteSql(sql)) {
        had_error = true;
      }
      config_ = saved;
      return true;
    }
    if (cmd == ".indexes") {
      std::string sql = "SELECT name FROM sqlite_schema WHERE type = 'index'";
      if (args.size() >= 2U) {
        sql.append(" AND tbl_name LIKE ");
        sql.append(SqlQuoteTextLiteral(args[1]));
      }
      sql.append(" ORDER BY name;");
      const ShellConfig saved = config_;
      config_.mode = OutputMode::List;
      config_.headers_explicit = true;
      config_.show_headers = false;
      config_.echo = false;
      config_.timer = false;
      if (!ExecuteSql(sql)) {
        had_error = true;
      }
      config_ = saved;
      return true;
    }
    if (cmd == ".schema") {
      if (!PrintSchema(args.size() >= 2U ? std::optional<std::string_view>{args[1]}
                                         : std::nullopt)) {
        had_error = true;
      }
      return true;
    }
    if (cmd == ".read") {
      if (args.size() < 2U) {
        err_ << "Usage: .read FILENAME\n";
        had_error = true;
        return true;
      }
      if (read_depth_ >= kMaxReadDepth) {
        err_ << "Error: .read recursion depth limit exceeded\n";
        had_error = true;
        return true;
      }
      std::ifstream file(args[1]);
      if (!file.is_open()) {
        err_ << "Error: cannot open \"" << args[1] << "\"\n";
        had_error = true;
        return true;
      }
      struct DepthGuard {
        std::size_t& depth;
        ~DepthGuard() { --depth; }
      };
      ++read_depth_;
      const DepthGuard guard{.depth = read_depth_};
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
      if (buffer.empty() || HasOnlyWhitespaceOrComments(buffer)) {
        const std::string trimmed = TrimSpaces(line);
        if (trimmed.empty()) {
          continue;
        }
        if (trimmed[0] == '.') {
          buffer.clear();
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
      const bool complete =
          buffer.find('\0') == std::string::npos ? (sqlite3_complete(buffer.c_str()) != 0) : true;
      if (complete) {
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
    if (!leftover.empty() && !HasOnlyWhitespaceOrComments(leftover)) {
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
         << ".separator COL           Change the column separator for list/csv mode\n"
         << ".tables ?PATTERN?        List names of tables matching LIKE pattern\n"
         << ".timer on|off            Turn SQL timer on or off\n"
         << ".version                 Show library version\n";
  }

  [[nodiscard]] bool ListDatabases() {
    if (db_ == nullptr) {
      err_ << "Error: no open database\n";
      return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA database_list;", -1, &stmt, nullptr) != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      const auto* const name_ptr = sqlite3_column_text(stmt, 1);
      const auto* const file_ptr = sqlite3_column_text(stmt, 2);
      const char* const name = name_ptr != nullptr ? reinterpret_cast<const char*>(name_ptr) : "";
      const char* const file = file_ptr != nullptr ? reinterpret_cast<const char*>(file_ptr) : "";
      out_ << name << ": " << file << '\n';
    }
    const int fin_rc = sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    return true;
  }

  [[nodiscard]] bool PrintSchema(std::optional<std::string_view> pattern) {
    if (db_ == nullptr) {
      err_ << "Error: no open database\n";
      return false;
    }
    std::string sql = "SELECT sql FROM sqlite_schema WHERE sql IS NOT NULL";
    if (pattern.has_value()) {
      sql.append(" AND name LIKE ");
      sql.append(SqlQuoteTextLiteral(*pattern));
    }
    sql.append(" ORDER BY rowid;");
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      const auto* const ddl_ptr = sqlite3_column_text(stmt, 0);
      const int len = sqlite3_column_bytes(stmt, 0);
      if (ddl_ptr != nullptr && len > 0) {
        WriteDdlStatement(out_, std::string_view{reinterpret_cast<const char*>(ddl_ptr),
                                                 static_cast<std::size_t>(len)});
      }
    }
    const int fin_rc = sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    return true;
  }

  [[nodiscard]] bool CollectDumpColumns(const std::string& table_name,
                                        std::vector<std::string>& cols_out) {
    cols_out.clear();
    const std::string pragma = "PRAGMA table_xinfo(" + SqlQuoteIdent(table_name) + ");";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, pragma.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      const int hidden = sqlite3_column_int(stmt, 6);
      // Skip non-normal columns (hidden = 1 hidden, 2 VIRTUAL, 3 STORED) so dumped INSERT
      // statements without column lists restore cleanly.
      if (hidden != 0) {
        continue;
      }
      const auto* const name_ptr = sqlite3_column_text(stmt, 1);
      if (name_ptr != nullptr) {
        cols_out.emplace_back(reinterpret_cast<const char*>(name_ptr));
      }
    }
    const int fin_rc = sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      return false;
    }
    return true;
  }

  [[nodiscard]] bool DumpDatabase(const std::string& filter) {
    if (db_ == nullptr) {
      err_ << "Error: no open database\n";
      return false;
    }
    out_ << "PRAGMA foreign_keys=OFF;\nBEGIN TRANSACTION;\n";
    sqlite3_stmt* schema_stmt = nullptr;
    const std::string query =
        "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE sql IS NOT NULL ORDER BY rowid;";
    if (sqlite3_prepare_v2(db_, query.c_str(), -1, &schema_stmt, nullptr) != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      out_ << "ROLLBACK; -- due to errors\n";
      return false;
    }
    struct SchemaRow {
      std::string type;
      std::string name;
      std::string tbl_name;
      std::string sql;
    };
    std::vector<SchemaRow> schema_rows;
    bool has_sqlite_sequence = false;
    int schema_step_rc = SQLITE_OK;
    while ((schema_step_rc = sqlite3_step(schema_stmt)) == SQLITE_ROW) {
      const auto* const tptr = sqlite3_column_text(schema_stmt, 0);
      const auto* const nptr = sqlite3_column_text(schema_stmt, 1);
      const auto* const tblptr = sqlite3_column_text(schema_stmt, 2);
      const auto* const sptr = sqlite3_column_text(schema_stmt, 3);
      SchemaRow row{
          .type = tptr != nullptr ? reinterpret_cast<const char*>(tptr) : "",
          .name = nptr != nullptr ? reinterpret_cast<const char*>(nptr) : "",
          .tbl_name = tblptr != nullptr ? reinterpret_cast<const char*>(tblptr) : "",
          .sql = sptr != nullptr ? reinterpret_cast<const char*>(sptr) : "",
      };
      if (row.type == "table" && ToLowerAscii(row.name) == "sqlite_sequence") {
        has_sqlite_sequence = true;
      }
      schema_rows.push_back(std::move(row));
    }
    const int schema_fin_rc = sqlite3_finalize(schema_stmt);
    if (schema_step_rc != SQLITE_DONE || schema_fin_rc != SQLITE_OK) {
      err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
      out_ << "ROLLBACK; -- due to errors\n";
      return false;
    }

    const std::string filter_lower = ToLowerAscii(filter);
    bool dump_ok = true;
    std::vector<std::string> deferred_ddls;
    for (const SchemaRow& item : schema_rows) {
      const bool matches_filter = filter_lower.empty() || ToLowerAscii(item.name) == filter_lower ||
                                  ((item.type == "index" || item.type == "trigger") &&
                                   ToLowerAscii(item.tbl_name) == filter_lower);
      if (!matches_filter) {
        continue;
      }
      if (item.type == "table") {
        if (ToLowerAscii(item.name).starts_with("sqlite_")) {
          continue;
        }
        WriteDdlStatement(out_, item.sql);
        std::vector<std::string> cols;
        if (!CollectDumpColumns(item.name, cols)) {
          dump_ok = false;
          continue;
        }
        if (cols.empty()) {
          continue;
        }
        std::string sel = "SELECT ";
        for (std::size_t i = 0U; i < cols.size(); ++i) {
          if (i > 0U) {
            sel.push_back(',');
          }
          sel.append(SqlQuoteIdent(cols[i]));
        }
        sel.append(" FROM ");
        sel.append(SqlQuoteIdent(item.name));
        sel.push_back(';');

        sqlite3_stmt* row_stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sel.c_str(), -1, &row_stmt, nullptr) != SQLITE_OK) {
          err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
          dump_ok = false;
          continue;
        }
        const int ncols = sqlite3_column_count(row_stmt);
        int row_step_rc = SQLITE_OK;
        while ((row_step_rc = sqlite3_step(row_stmt)) == SQLITE_ROW) {
          out_ << "INSERT INTO " << SqlQuoteIdent(item.name) << " VALUES(";
          for (int c = 0; c < ncols; ++c) {
            if (c > 0) {
              out_ << ',';
            }
            out_ << FormatSqlLiteral(row_stmt, c);
          }
          out_ << ");\n";
        }
        const int row_fin_rc = sqlite3_finalize(row_stmt);
        if (row_step_rc != SQLITE_DONE || row_fin_rc != SQLITE_OK) {
          err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
          dump_ok = false;
        }
      } else {
        deferred_ddls.push_back(item.sql);
      }
    }

    if (dump_ok && has_sqlite_sequence) {
      std::string seq_sql = "SELECT name, seq FROM sqlite_sequence";
      if (!filter_lower.empty()) {
        seq_sql.append(" WHERE lower(name) = ");
        seq_sql.append(SqlQuoteTextLiteral(filter_lower));
      }
      seq_sql.push_back(';');
      sqlite3_stmt* seq_stmt = nullptr;
      if (sqlite3_prepare_v2(db_, seq_sql.c_str(), -1, &seq_stmt, nullptr) != SQLITE_OK) {
        err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
        dump_ok = false;
      } else {
        bool emitted_delete = false;
        int seq_step_rc = SQLITE_OK;
        while ((seq_step_rc = sqlite3_step(seq_stmt)) == SQLITE_ROW) {
          if (!emitted_delete) {
            if (filter_lower.empty()) {
              out_ << "DELETE FROM sqlite_sequence;\n";
            } else {
              out_ << "DELETE FROM sqlite_sequence WHERE lower(name)="
                   << SqlQuoteTextLiteral(filter_lower) << ";\n";
            }
            emitted_delete = true;
          }
          out_ << "INSERT INTO sqlite_sequence VALUES(" << FormatSqlLiteral(seq_stmt, 0) << ','
               << FormatSqlLiteral(seq_stmt, 1) << ");\n";
        }
        const int seq_fin_rc = sqlite3_finalize(seq_stmt);
        if (seq_step_rc != SQLITE_DONE || seq_fin_rc != SQLITE_OK) {
          err_ << "Error: " << sqlite3_errmsg(db_) << '\n';
          dump_ok = false;
        }
      }
    }

    for (const std::string& ddl : deferred_ddls) {
      WriteDdlStatement(out_, ddl);
    }
    if (!dump_ok) {
      out_ << "ROLLBACK; -- due to errors\n";
      return false;
    }
    out_ << "COMMIT;\n";
    return true;
  }

  ShellConfig config_{};
  sqlite3* db_ = nullptr;
  std::size_t read_depth_ = 0U;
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
  bool end_of_options = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    if (!seen_db && !end_of_options && !arg.empty() && arg[0] == '-') {
      if (arg == "--") {
        end_of_options = true;
        continue;
      }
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
        config.mode = OutputMode::List;
        if (!config.separator_explicit) {
          config.separator = "|";
        }
      } else if (arg == "-csv") {
        config.mode = OutputMode::Csv;
        if (!config.separator_explicit) {
          config.separator = ",";
        }
      } else if (arg == "-column") {
        config.mode = OutputMode::Column;
      } else if (arg == "-box") {
        config.mode = OutputMode::Box;
      } else if (arg == "-json") {
        config.mode = OutputMode::Json;
      } else if (arg == "-bail") {
        config.bail = true;
      } else if (arg == "-separator") {
        if (i + 1 >= argc) {
          std::cerr << "Error: missing argument for -separator\n";
          return 1;
        }
        config.separator = argv[++i];
        config.separator_explicit = true;
      } else if (arg == "-nullvalue") {
        if (i + 1 >= argc) {
          std::cerr << "Error: missing argument for -nullvalue\n";
          return 1;
        }
        config.null_value = argv[++i];
      } else if (arg == "-cmd") {
        if (i + 1 >= argc) {
          std::cerr << "Error: missing argument for -cmd\n";
          return 1;
        }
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
  bool should_exit = false;
  const auto run_command_item = [&](std::string_view item) -> bool {
    const std::string trimmed = TrimSpaces(item);
    if (trimmed.empty()) {
      return true;
    }
    if (trimmed[0] == '.') {
      bool dot_err = false;
      const bool cont = shell.HandleDotCommand(trimmed, dot_err);
      if (dot_err) {
        ok = false;
        if (shell.bail()) {
          should_exit = true;
          return false;
        }
      }
      if (!cont) {
        should_exit = true;
        return ok;
      }
      return true;
    }
    if (!shell.ExecuteSql(trimmed)) {
      ok = false;
      if (shell.bail()) {
        should_exit = true;
        return false;
      }
    }
    return true;
  };

  for (const std::string& cmd : init_commands) {
    if (!run_command_item(cmd) || should_exit) {
      return ok ? 0 : 1;
    }
  }

  if (!trailing_sql.empty()) {
    for (const std::string& item : trailing_sql) {
      if (!run_command_item(item) || should_exit) {
        return ok ? 0 : 1;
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
