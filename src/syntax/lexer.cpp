#include "modern_sqlite/syntax/lexer.hpp"

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <type_traits>

#include "lexer_internal.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace {

enum class CharacterClass : std::uint8_t {
  Illegal,
  Space,
  Minus,
  LeftParenthesis,
  RightParenthesis,
  Semicolon,
  Plus,
  Asterisk,
  Slash,
  Remainder,
  Equality,
  LessThan,
  GreaterThan,
  Bang,
  Pipe,
  Comma,
  BitwiseAnd,
  BitwiseNot,
  Dot,
  Digit,
  QuoteString,
  QuoteIdentifier,
  VariableNumeric,
  VariableAlpha,
  Keyword,
  Identifier,
  X,
  Bom,
};

[[nodiscard]] consteval std::array<CharacterClass, 256> BuildCharacterClasses() {
  std::array<CharacterClass, 256> classes{};
  classes.fill(CharacterClass::Illegal);

  for (std::size_t value = 0x80; value < classes.size(); ++value) {
    classes[value] = CharacterClass::Identifier;
  }
  for (auto value = static_cast<std::uint8_t>('A'); value <= static_cast<std::uint8_t>('Z');
       ++value) {
    classes[value] = CharacterClass::Keyword;
  }
  for (auto value = static_cast<std::uint8_t>('a'); value <= static_cast<std::uint8_t>('z');
       ++value) {
    classes[value] = CharacterClass::Keyword;
  }
  for (auto value = static_cast<std::uint8_t>('0'); value <= static_cast<std::uint8_t>('9');
       ++value) {
    classes[value] = CharacterClass::Digit;
  }

  classes[static_cast<std::uint8_t>('\t')] = CharacterClass::Space;
  classes[static_cast<std::uint8_t>('\n')] = CharacterClass::Space;
  classes[static_cast<std::uint8_t>('\f')] = CharacterClass::Space;
  classes[static_cast<std::uint8_t>('\r')] = CharacterClass::Space;
  classes[static_cast<std::uint8_t>(' ')] = CharacterClass::Space;
  classes[static_cast<std::uint8_t>('-')] = CharacterClass::Minus;
  classes[static_cast<std::uint8_t>('(')] = CharacterClass::LeftParenthesis;
  classes[static_cast<std::uint8_t>(')')] = CharacterClass::RightParenthesis;
  classes[static_cast<std::uint8_t>(';')] = CharacterClass::Semicolon;
  classes[static_cast<std::uint8_t>('+')] = CharacterClass::Plus;
  classes[static_cast<std::uint8_t>('*')] = CharacterClass::Asterisk;
  classes[static_cast<std::uint8_t>('/')] = CharacterClass::Slash;
  classes[static_cast<std::uint8_t>('%')] = CharacterClass::Remainder;
  classes[static_cast<std::uint8_t>('=')] = CharacterClass::Equality;
  classes[static_cast<std::uint8_t>('<')] = CharacterClass::LessThan;
  classes[static_cast<std::uint8_t>('>')] = CharacterClass::GreaterThan;
  classes[static_cast<std::uint8_t>('!')] = CharacterClass::Bang;
  classes[static_cast<std::uint8_t>('|')] = CharacterClass::Pipe;
  classes[static_cast<std::uint8_t>(',')] = CharacterClass::Comma;
  classes[static_cast<std::uint8_t>('&')] = CharacterClass::BitwiseAnd;
  classes[static_cast<std::uint8_t>('~')] = CharacterClass::BitwiseNot;
  classes[static_cast<std::uint8_t>('.')] = CharacterClass::Dot;
  classes[static_cast<std::uint8_t>('\'')] = CharacterClass::QuoteString;
  classes[static_cast<std::uint8_t>('"')] = CharacterClass::QuoteIdentifier;
  classes[static_cast<std::uint8_t>('`')] = CharacterClass::QuoteIdentifier;
  classes[static_cast<std::uint8_t>('[')] = CharacterClass::QuoteIdentifier;
  classes[static_cast<std::uint8_t>('?')] = CharacterClass::VariableNumeric;
  classes[static_cast<std::uint8_t>('$')] = CharacterClass::VariableAlpha;
  classes[static_cast<std::uint8_t>('@')] = CharacterClass::VariableAlpha;
  classes[static_cast<std::uint8_t>(':')] = CharacterClass::VariableAlpha;
  classes[static_cast<std::uint8_t>('#')] = CharacterClass::VariableAlpha;
  classes[static_cast<std::uint8_t>('_')] = CharacterClass::Identifier;
  classes[static_cast<std::uint8_t>('x')] = CharacterClass::X;
  classes[static_cast<std::uint8_t>('X')] = CharacterClass::X;
  classes[0xef] = CharacterClass::Bom;
  return classes;
}

inline constexpr auto kCharacterClasses = BuildCharacterClasses();

struct KeywordEntry {
  std::string_view text;
  TokenKind kind;
};

inline constexpr std::array kKeywords{
    KeywordEntry{.text = "ABORT", .kind = TokenKind::Abort},
    KeywordEntry{.text = "ACTION", .kind = TokenKind::Action},
    KeywordEntry{.text = "ADD", .kind = TokenKind::Add},
    KeywordEntry{.text = "AFTER", .kind = TokenKind::After},
    KeywordEntry{.text = "ALL", .kind = TokenKind::All},
    KeywordEntry{.text = "ALTER", .kind = TokenKind::Alter},
    KeywordEntry{.text = "ALWAYS", .kind = TokenKind::Always},
    KeywordEntry{.text = "ANALYZE", .kind = TokenKind::Analyze},
    KeywordEntry{.text = "AND", .kind = TokenKind::And},
    KeywordEntry{.text = "AS", .kind = TokenKind::As},
    KeywordEntry{.text = "ASC", .kind = TokenKind::Asc},
    KeywordEntry{.text = "ATTACH", .kind = TokenKind::Attach},
    KeywordEntry{.text = "AUTOINCREMENT", .kind = TokenKind::Autoincrement},
    KeywordEntry{.text = "BEFORE", .kind = TokenKind::Before},
    KeywordEntry{.text = "BEGIN", .kind = TokenKind::Begin},
    KeywordEntry{.text = "BETWEEN", .kind = TokenKind::Between},
    KeywordEntry{.text = "BY", .kind = TokenKind::By},
    KeywordEntry{.text = "CASCADE", .kind = TokenKind::Cascade},
    KeywordEntry{.text = "CASE", .kind = TokenKind::Case},
    KeywordEntry{.text = "CAST", .kind = TokenKind::Cast},
    KeywordEntry{.text = "CHECK", .kind = TokenKind::Check},
    KeywordEntry{.text = "COLLATE", .kind = TokenKind::Collate},
    KeywordEntry{.text = "COLUMN", .kind = TokenKind::ColumnKeyword},
    KeywordEntry{.text = "COMMIT", .kind = TokenKind::Commit},
    KeywordEntry{.text = "CONFLICT", .kind = TokenKind::Conflict},
    KeywordEntry{.text = "CONSTRAINT", .kind = TokenKind::Constraint},
    KeywordEntry{.text = "CREATE", .kind = TokenKind::Create},
    KeywordEntry{.text = "CROSS", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "CURRENT", .kind = TokenKind::Current},
    KeywordEntry{.text = "CURRENT_DATE", .kind = TokenKind::CurrentTimeKeyword},
    KeywordEntry{.text = "CURRENT_TIME", .kind = TokenKind::CurrentTimeKeyword},
    KeywordEntry{.text = "CURRENT_TIMESTAMP", .kind = TokenKind::CurrentTimeKeyword},
    KeywordEntry{.text = "DATABASE", .kind = TokenKind::Database},
    KeywordEntry{.text = "DEFAULT", .kind = TokenKind::Default},
    KeywordEntry{.text = "DEFERRABLE", .kind = TokenKind::Deferrable},
    KeywordEntry{.text = "DEFERRED", .kind = TokenKind::Deferred},
    KeywordEntry{.text = "DELETE", .kind = TokenKind::Delete},
    KeywordEntry{.text = "DESC", .kind = TokenKind::Desc},
    KeywordEntry{.text = "DETACH", .kind = TokenKind::Detach},
    KeywordEntry{.text = "DISTINCT", .kind = TokenKind::Distinct},
    KeywordEntry{.text = "DO", .kind = TokenKind::Do},
    KeywordEntry{.text = "DROP", .kind = TokenKind::Drop},
    KeywordEntry{.text = "EACH", .kind = TokenKind::Each},
    KeywordEntry{.text = "ELSE", .kind = TokenKind::Else},
    KeywordEntry{.text = "END", .kind = TokenKind::End},
    KeywordEntry{.text = "ESCAPE", .kind = TokenKind::Escape},
    KeywordEntry{.text = "EXCEPT", .kind = TokenKind::Except},
    KeywordEntry{.text = "EXCLUDE", .kind = TokenKind::Exclude},
    KeywordEntry{.text = "EXCLUSIVE", .kind = TokenKind::Exclusive},
    KeywordEntry{.text = "EXISTS", .kind = TokenKind::Exists},
    KeywordEntry{.text = "EXPLAIN", .kind = TokenKind::Explain},
    KeywordEntry{.text = "FAIL", .kind = TokenKind::Fail},
    KeywordEntry{.text = "FILTER", .kind = TokenKind::Filter},
    KeywordEntry{.text = "FIRST", .kind = TokenKind::First},
    KeywordEntry{.text = "FOLLOWING", .kind = TokenKind::Following},
    KeywordEntry{.text = "FOR", .kind = TokenKind::For},
    KeywordEntry{.text = "FOREIGN", .kind = TokenKind::Foreign},
    KeywordEntry{.text = "FROM", .kind = TokenKind::From},
    KeywordEntry{.text = "FULL", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "GENERATED", .kind = TokenKind::Generated},
    KeywordEntry{.text = "GLOB", .kind = TokenKind::LikeKeyword},
    KeywordEntry{.text = "GROUP", .kind = TokenKind::Group},
    KeywordEntry{.text = "GROUPS", .kind = TokenKind::Groups},
    KeywordEntry{.text = "HAVING", .kind = TokenKind::Having},
    KeywordEntry{.text = "IF", .kind = TokenKind::If},
    KeywordEntry{.text = "IGNORE", .kind = TokenKind::Ignore},
    KeywordEntry{.text = "IMMEDIATE", .kind = TokenKind::Immediate},
    KeywordEntry{.text = "IN", .kind = TokenKind::In},
    KeywordEntry{.text = "INDEX", .kind = TokenKind::Index},
    KeywordEntry{.text = "INDEXED", .kind = TokenKind::Indexed},
    KeywordEntry{.text = "INITIALLY", .kind = TokenKind::Initially},
    KeywordEntry{.text = "INNER", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "INSERT", .kind = TokenKind::Insert},
    KeywordEntry{.text = "INSTEAD", .kind = TokenKind::Instead},
    KeywordEntry{.text = "INTERSECT", .kind = TokenKind::Intersect},
    KeywordEntry{.text = "INTO", .kind = TokenKind::Into},
    KeywordEntry{.text = "IS", .kind = TokenKind::Is},
    KeywordEntry{.text = "ISNULL", .kind = TokenKind::IsNull},
    KeywordEntry{.text = "JOIN", .kind = TokenKind::Join},
    KeywordEntry{.text = "KEY", .kind = TokenKind::Key},
    KeywordEntry{.text = "LAST", .kind = TokenKind::Last},
    KeywordEntry{.text = "LEFT", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "LIKE", .kind = TokenKind::LikeKeyword},
    KeywordEntry{.text = "LIMIT", .kind = TokenKind::Limit},
    KeywordEntry{.text = "MATCH", .kind = TokenKind::Match},
    KeywordEntry{.text = "MATERIALIZED", .kind = TokenKind::Materialized},
    KeywordEntry{.text = "NATURAL", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "NO", .kind = TokenKind::No},
    KeywordEntry{.text = "NOT", .kind = TokenKind::Not},
    KeywordEntry{.text = "NOTHING", .kind = TokenKind::Nothing},
    KeywordEntry{.text = "NOTNULL", .kind = TokenKind::NotNull},
    KeywordEntry{.text = "NULL", .kind = TokenKind::Null},
    KeywordEntry{.text = "NULLS", .kind = TokenKind::Nulls},
    KeywordEntry{.text = "OF", .kind = TokenKind::Of},
    KeywordEntry{.text = "OFFSET", .kind = TokenKind::Offset},
    KeywordEntry{.text = "ON", .kind = TokenKind::On},
    KeywordEntry{.text = "OR", .kind = TokenKind::Or},
    KeywordEntry{.text = "ORDER", .kind = TokenKind::Order},
    KeywordEntry{.text = "OTHERS", .kind = TokenKind::Others},
    KeywordEntry{.text = "OUTER", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "OVER", .kind = TokenKind::Over},
    KeywordEntry{.text = "PARTITION", .kind = TokenKind::Partition},
    KeywordEntry{.text = "PLAN", .kind = TokenKind::Plan},
    KeywordEntry{.text = "PRAGMA", .kind = TokenKind::Pragma},
    KeywordEntry{.text = "PRECEDING", .kind = TokenKind::Preceding},
    KeywordEntry{.text = "PRIMARY", .kind = TokenKind::Primary},
    KeywordEntry{.text = "QUERY", .kind = TokenKind::Query},
    KeywordEntry{.text = "RAISE", .kind = TokenKind::Raise},
    KeywordEntry{.text = "RANGE", .kind = TokenKind::Range},
    KeywordEntry{.text = "RECURSIVE", .kind = TokenKind::Recursive},
    KeywordEntry{.text = "REFERENCES", .kind = TokenKind::References},
    KeywordEntry{.text = "REGEXP", .kind = TokenKind::LikeKeyword},
    KeywordEntry{.text = "REINDEX", .kind = TokenKind::Reindex},
    KeywordEntry{.text = "RELEASE", .kind = TokenKind::Release},
    KeywordEntry{.text = "RENAME", .kind = TokenKind::Rename},
    KeywordEntry{.text = "REPLACE", .kind = TokenKind::Replace},
    KeywordEntry{.text = "RESTRICT", .kind = TokenKind::Restrict},
    KeywordEntry{.text = "RETURNING", .kind = TokenKind::Returning},
    KeywordEntry{.text = "RIGHT", .kind = TokenKind::JoinKeyword},
    KeywordEntry{.text = "ROLLBACK", .kind = TokenKind::Rollback},
    KeywordEntry{.text = "ROW", .kind = TokenKind::Row},
    KeywordEntry{.text = "ROWS", .kind = TokenKind::Rows},
    KeywordEntry{.text = "SAVEPOINT", .kind = TokenKind::Savepoint},
    KeywordEntry{.text = "SELECT", .kind = TokenKind::Select},
    KeywordEntry{.text = "SET", .kind = TokenKind::Set},
    KeywordEntry{.text = "TABLE", .kind = TokenKind::Table},
    KeywordEntry{.text = "TEMP", .kind = TokenKind::Temp},
    KeywordEntry{.text = "TEMPORARY", .kind = TokenKind::Temp},
    KeywordEntry{.text = "THEN", .kind = TokenKind::Then},
    KeywordEntry{.text = "TIES", .kind = TokenKind::Ties},
    KeywordEntry{.text = "TO", .kind = TokenKind::To},
    KeywordEntry{.text = "TRANSACTION", .kind = TokenKind::Transaction},
    KeywordEntry{.text = "TRIGGER", .kind = TokenKind::Trigger},
    KeywordEntry{.text = "UNBOUNDED", .kind = TokenKind::Unbounded},
    KeywordEntry{.text = "UNION", .kind = TokenKind::Union},
    KeywordEntry{.text = "UNIQUE", .kind = TokenKind::Unique},
    KeywordEntry{.text = "UPDATE", .kind = TokenKind::Update},
    KeywordEntry{.text = "USING", .kind = TokenKind::Using},
    KeywordEntry{.text = "VACUUM", .kind = TokenKind::Vacuum},
    KeywordEntry{.text = "VALUES", .kind = TokenKind::Values},
    KeywordEntry{.text = "VIEW", .kind = TokenKind::View},
    KeywordEntry{.text = "VIRTUAL", .kind = TokenKind::Virtual},
    KeywordEntry{.text = "WHEN", .kind = TokenKind::When},
    KeywordEntry{.text = "WHERE", .kind = TokenKind::Where},
    KeywordEntry{.text = "WINDOW", .kind = TokenKind::Window},
    KeywordEntry{.text = "WITH", .kind = TokenKind::With},
    KeywordEntry{.text = "WITHOUT", .kind = TokenKind::Without},
};

constexpr std::size_t kShortKeywordHashSize = 256U;
constexpr std::size_t kShortKeywordHashMask = kShortKeywordHashSize - 1U;
constexpr std::uint64_t kShortKeywordMagic = 0xF1EEDBA313432E61ULL;
constexpr std::size_t kLongKeywordHashSize = 32U;
constexpr std::size_t kLongKeywordHashMask = kLongKeywordHashSize - 1U;
constexpr std::size_t kMaxKeywordLength = 17U;

[[nodiscard]] constexpr std::size_t ShortKeywordHash(std::uint64_t packed_word) noexcept {
  return static_cast<std::size_t>((packed_word * kShortKeywordMagic) >> 56U);
}

[[nodiscard]] constexpr std::size_t LongKeywordHash(std::string_view text) noexcept {
  const auto first = static_cast<std::uint32_t>(static_cast<unsigned char>(text.front())) | 0x20U;
  const auto last = static_cast<std::uint32_t>(static_cast<unsigned char>(text.back())) | 0x20U;
  const auto second = static_cast<std::uint32_t>(static_cast<unsigned char>(text[1])) | 0x20U;
  return (((first * 37U) ^ (second * 13U) ^ (last * 7U) ^
           (static_cast<std::uint32_t>(text.size()) * 53U)) +
          (first >> 2U)) &
         kLongKeywordHashMask;
}

struct ShortKeywordMeta {
  TokenKind kind = TokenKind::Identifier;
  std::uint8_t length = 0U;
};

struct ShortKeywordTables {
  std::array<std::uint64_t, kShortKeywordHashSize> words{};
  std::array<ShortKeywordMeta, kShortKeywordHashSize> meta{};
};

struct LongKeywordSlot {
  std::uint8_t length = 0U;
  std::uint8_t index = 0U;
  TokenKind kind = TokenKind::Identifier;
};

[[nodiscard]] consteval std::uint64_t PackKeywordWord(std::string_view text) noexcept {
  std::uint64_t word = 0ULL;
  const std::size_t n = text.size() < 8U ? text.size() : 8U;
  for (std::size_t i = 0U; i < n; ++i) {
    word |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(text[i])) << (i * 8U);
  }
  return word;
}

[[nodiscard]] consteval ShortKeywordTables BuildShortKeywordTables() {
  ShortKeywordTables tables{};
  for (const auto& kw : kKeywords) {
    if (kw.text.size() > 8U) {
      continue;
    }
    const std::uint64_t word = PackKeywordWord(kw.text);
    std::size_t slot = ShortKeywordHash(word);
    while (tables.words[slot] != 0ULL) {
      slot = (slot + 1U) & kShortKeywordHashMask;
    }
    tables.words[slot] = word;
    tables.meta[slot] = ShortKeywordMeta{
        .kind = kw.kind,
        .length = static_cast<std::uint8_t>(kw.text.size()),
    };
  }
  return tables;
}

[[nodiscard]] consteval std::array<LongKeywordSlot, kLongKeywordHashSize> BuildLongKeywordTable() {
  std::array<LongKeywordSlot, kLongKeywordHashSize> table{};
  for (std::size_t index = 0; index < kKeywords.size(); ++index) {
    if (kKeywords[index].text.size() <= 8U) {
      continue;
    }
    std::size_t slot = LongKeywordHash(kKeywords[index].text);
    while (table[slot].length != 0U) {
      slot = (slot + 1U) & kLongKeywordHashMask;
    }
    table[slot] = LongKeywordSlot{
        .length = static_cast<std::uint8_t>(kKeywords[index].text.size()),
        .index = static_cast<std::uint8_t>(index),
        .kind = kKeywords[index].kind,
    };
  }
  return table;
}

inline constexpr auto kShortKeywordTables = BuildShortKeywordTables();
inline constexpr auto kLongKeywordTable = BuildLongKeywordTable();

static_assert([]() consteval {
  for (const auto& kw : kKeywords) {
    if (kw.text.size() < 2U || kw.text.size() > kMaxKeywordLength) {
      return false;
    }
    if (kw.text.size() <= 8U) {
      for (const char ch : kw.text) {
        if (ch < 'A' || ch > 'Z') {
          return false;
        }
      }
      const std::uint64_t word = PackKeywordWord(kw.text);
      if (word == 0ULL) {
        return false;
      }
      std::size_t slot = ShortKeywordHash(word);
      std::size_t probes = 0U;
      while (true) {
        ++probes;
        if (probes > 3U || kShortKeywordTables.words[slot] == 0ULL) {
          return false;
        }
        if (kShortKeywordTables.words[slot] == word) {
          if (kShortKeywordTables.meta[slot].kind != kw.kind ||
              kShortKeywordTables.meta[slot].length != kw.text.size()) {
            return false;
          }
          break;
        }
        slot = (slot + 1U) & kShortKeywordHashMask;
      }
    }
  }
  return true;
}());

static_assert(kCharacterClasses[static_cast<std::uint8_t>('W')] == CharacterClass::Keyword &&
              kCharacterClasses[static_cast<std::uint8_t>('w')] == CharacterClass::Keyword &&
              kCharacterClasses[static_cast<std::uint8_t>('O')] == CharacterClass::Keyword &&
              kCharacterClasses[static_cast<std::uint8_t>('o')] == CharacterClass::Keyword &&
              kCharacterClasses[static_cast<std::uint8_t>('F')] == CharacterClass::Keyword &&
              kCharacterClasses[static_cast<std::uint8_t>('f')] == CharacterClass::Keyword);

inline constexpr std::array<std::uint64_t, 9U> kUpperKeywordMasks{
    0x0000000000000000ULL, 0x00000000000000DFULL, 0x000000000000DFDFULL,
    0x0000000000DFDFDFULL, 0x00000000DFDFDFDFULL, 0x000000DFDFDFDFDFULL,
    0x0000DFDFDFDFDFDFULL, 0x00DFDFDFDFDFDFDFULL, 0xDFDFDFDFDFDFDFDFULL,
};

[[nodiscard]] constexpr bool KeywordEqualsSameLength(std::string_view source,
                                                     std::string_view keyword) noexcept {
  const std::size_t n = source.size();
  const char* const s = source.data();
  const char* const k = keyword.data();
  for (std::size_t index = 0; index < n; ++index) {
    const auto sb = static_cast<std::uint8_t>(static_cast<unsigned char>(s[index]));
    const auto kb = static_cast<std::uint8_t>(k[index]);
    const std::uint8_t mask = kb == static_cast<std::uint8_t>('_') ? 0xFFU : 0xDFU;
    if ((sb & mask) != kb) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] TokenKind LookupLongKeyword(std::string_view source) noexcept {
  const std::size_t len = source.size();
  std::size_t slot = LongKeywordHash(source);
  const LongKeywordSlot* const table = kLongKeywordTable.data();
  const KeywordEntry* const kws = kKeywords.data();
  while (true) {
    const LongKeywordSlot& entry = table[slot];
    if (entry.length == 0U) [[likely]] {
      return TokenKind::Identifier;
    }
    if (entry.length == len && KeywordEqualsSameLength(source, kws[entry.index].text)) {
      return entry.kind;
    }
    slot = (slot + 1U) & kLongKeywordHashMask;
  }
}

struct KeywordSpanView {
  std::string_view token;
  bool has_8_readable_bytes = false;
};

[[nodiscard]] inline TokenKind LookupKeywordSpan(KeywordSpanView span) noexcept {
  const std::string_view source = span.token;
  const std::size_t len = source.size();
  if (len < 2U || len > kMaxKeywordLength) {
    return TokenKind::Identifier;
  }
  if constexpr (std::endian::native == std::endian::little) {
    if (len <= 8U) [[likely]] {
      std::uint64_t word = 0ULL;
      if (span.has_8_readable_bytes) [[likely]] {
        std::memcpy(&word, source.data(), 8U);
        word &= kUpperKeywordMasks.data()[len];
      } else {
        std::memcpy(&word, source.data(), len);
        word &= 0xDFDFDFDFDFDFDFDFULL;
      }
      const std::uint64_t* const words = kShortKeywordTables.words.data();
      std::size_t slot = ShortKeywordHash(word);
      while (true) {
        const std::uint64_t candidate = words[slot];
        if (candidate == word) {
          const ShortKeywordMeta& meta = kShortKeywordTables.meta.data()[slot];
          return meta.length == len ? meta.kind : TokenKind::Identifier;
        }
        if (candidate == 0ULL) [[likely]] {
          return TokenKind::Identifier;
        }
        slot = (slot + 1U) & kShortKeywordHashMask;
      }
    }
    return LookupLongKeyword(source);
  } else {
    for (const auto& kw : kKeywords) {
      if (kw.text.size() == len && KeywordEqualsSameLength(source, kw.text)) {
        return kw.kind;
      }
    }
    return TokenKind::Identifier;
  }
}

[[nodiscard]] inline TokenKind LookupKeyword(std::string_view source) noexcept {
  return LookupKeywordSpan(
      KeywordSpanView{.token = source, .has_8_readable_bytes = source.size() >= 8U});
}

[[nodiscard]] Token MakeToken(TokenKind kind, std::size_t begin, std::size_t end) noexcept {
  const auto span = SourceSpan::FromBounds(ByteOffset{begin}, ByteOffset{end});
  assert(span.has_value());
  return Token{.kind = kind, .span = *span};
}

inline constexpr std::array<std::string_view, static_cast<std::size_t>(TokenKind::Without) + 1U>
    kTokenKindNames{
        "end_of_input",
        "illegal",
        "whitespace",
        "comment",
        "identifier",
        "string",
        "integer",
        "float",
        "blob",
        "variable",
        "quoted_number",
        "semicolon",
        "left_parenthesis",
        "right_parenthesis",
        "comma",
        "bitwise_and",
        "bitwise_not",
        "plus",
        "minus",
        "asterisk",
        "slash",
        "remainder",
        "concatenate",
        "pointer",
        "equality",
        "less_than_or_equal",
        "not_equal",
        "left_shift",
        "less_than",
        "greater_than_or_equal",
        "right_shift",
        "greater_than",
        "bitwise_or",
        "dot",
        "abort",
        "action",
        "add",
        "after",
        "all",
        "alter",
        "always",
        "analyze",
        "and",
        "as",
        "asc",
        "attach",
        "autoincrement",
        "before",
        "begin",
        "between",
        "by",
        "cascade",
        "case",
        "cast",
        "check",
        "collate",
        "column_keyword",
        "commit",
        "conflict",
        "constraint",
        "create",
        "current",
        "current_time_keyword",
        "database",
        "default",
        "deferrable",
        "deferred",
        "delete",
        "desc",
        "detach",
        "distinct",
        "do",
        "drop",
        "each",
        "else",
        "end",
        "escape",
        "except",
        "exclude",
        "exclusive",
        "exists",
        "explain",
        "fail",
        "filter",
        "first",
        "following",
        "for",
        "foreign",
        "from",
        "generated",
        "group",
        "groups",
        "having",
        "if",
        "ignore",
        "immediate",
        "in",
        "index",
        "indexed",
        "initially",
        "insert",
        "instead",
        "intersect",
        "into",
        "is",
        "is_null",
        "join",
        "join_keyword",
        "key",
        "last",
        "like_keyword",
        "limit",
        "match",
        "materialized",
        "no",
        "not",
        "not_null",
        "nothing",
        "null",
        "nulls",
        "of",
        "offset",
        "on",
        "or",
        "order",
        "others",
        "over",
        "partition",
        "plan",
        "pragma",
        "preceding",
        "primary",
        "query",
        "raise",
        "range",
        "recursive",
        "references",
        "reindex",
        "release",
        "rename",
        "replace",
        "restrict",
        "returning",
        "rollback",
        "row",
        "rows",
        "savepoint",
        "select",
        "set",
        "table",
        "temp",
        "then",
        "ties",
        "to",
        "transaction",
        "trigger",
        "unbounded",
        "union",
        "unique",
        "update",
        "using",
        "vacuum",
        "values",
        "view",
        "virtual",
        "when",
        "where",
        "window",
        "with",
        "without",
};

static_assert(kKeywords.size() == 147U);
static_assert(static_cast<std::size_t>(TokenKind::Without) <
              static_cast<std::size_t>(std::numeric_limits<std::uint8_t>::max()));

template <typename Slot>
inline void WriteTokenSlot(Slot& slot, TokenKind kind, std::size_t begin,
                           std::size_t end) noexcept {
  if constexpr (std::is_same_v<Slot, Token>) {
    slot = MakeToken(kind, begin, end);
  } else {
    slot.kind = kind;
    slot.begin = begin;
    slot.end = end;
  }
}

template <typename Slot>
[[nodiscard]] Lexer::SignificantBatchResult ScanSignificantBatchImpl(
    Utf8View source, ByteOffset& position, std::span<Slot> out, bool stop_at_semicolon) noexcept {
  Lexer::SignificantBatchResult result{};
  const std::size_t limit = out.size();
  if (limit == 0U) {
    return result;
  }
  const char* const data = source.data();
  const std::size_t size = source.size_bytes();
  Slot* const dst = out.data();
  std::size_t pos = position.value();
  std::size_t count = 0U;
  const CharacterClass* const char_classes = kCharacterClasses.data();
  const auto byte_at = [data, size](std::size_t off) noexcept -> std::uint8_t {
    return off < size ? static_cast<std::uint8_t>(static_cast<unsigned char>(data[off]))
                      : std::uint8_t{0U};
  };
  static_assert(TokenKind::Filter <= TokenKind::Over && TokenKind::Filter <= TokenKind::Window);
  while (count < limit) {
    std::size_t start = pos;
    if (start < size && data[start] == ' ') [[likely]] {
      ++start;
    }
    std::uint8_t first = 0U;
    CharacterClass cls{};
    while (start < size) {
      first = static_cast<std::uint8_t>(static_cast<unsigned char>(data[start]));
      cls = char_classes[first];
      if (cls != CharacterClass::Space) [[likely]] {
        break;
      }
      ++start;
    }
    if (start >= size) {
      pos = start;
      WriteTokenSlot(dst[count++], TokenKind::EndOfInput, start, start);
      result.hit_eof = true;
      break;
    }
    if (first == 0U) [[unlikely]] {
      pos = start;
      WriteTokenSlot(dst[count++], TokenKind::EndOfInput, start, start);
      result.hit_eof = true;
      break;
    }
    switch (cls) {
      case CharacterClass::Keyword: {
        std::size_t end = start + 1U;
        while (end < size && IsSqliteIdentifierByte(static_cast<std::uint8_t>(
                                 static_cast<unsigned char>(data[end])))) {
          ++end;
        }
        const TokenKind kind = LookupKeywordSpan(KeywordSpanView{
            .token = std::string_view{data + start, end - start},
            .has_8_readable_bytes = (size - start) >= 8U,
        });
        if (kind >= TokenKind::Filter && (kind == TokenKind::Window || kind == TokenKind::Over ||
                                          kind == TokenKind::Filter)) [[unlikely]] {
          result.has_contextual_keyword = true;
        }
        pos = end;
        WriteTokenSlot(dst[count++], kind, start, end);
        continue;
      }
      case CharacterClass::Identifier: {
        std::size_t end = start + 1U;
        while (end < size && IsSqliteIdentifierByte(static_cast<std::uint8_t>(
                                 static_cast<unsigned char>(data[end])))) {
          ++end;
        }
        pos = end;
        WriteTokenSlot(dst[count++], TokenKind::Identifier, start, end);
        continue;
      }
      case CharacterClass::Digit: {
        std::size_t end = start + 1U;
        while (end < size &&
               IsSqliteDigit(static_cast<std::uint8_t>(static_cast<unsigned char>(data[end])))) {
          ++end;
        }
        const std::uint8_t next = byte_at(end);
        if (next != static_cast<std::uint8_t>('.') && next != static_cast<std::uint8_t>('e') &&
            next != static_cast<std::uint8_t>('E') && next != static_cast<std::uint8_t>('x') &&
            next != static_cast<std::uint8_t>('X') && !IsSqliteIdentifierByte(next)) [[likely]] {
          pos = end;
          WriteTokenSlot(dst[count++], TokenKind::Integer, start, end);
          continue;
        }
        break;
      }
      case CharacterClass::Comma:
        pos = start + 1U;
        WriteTokenSlot(dst[count++], TokenKind::Comma, start, pos);
        continue;
      case CharacterClass::Dot:
        if (!IsSqliteDigit(byte_at(start + 1U))) [[likely]] {
          pos = start + 1U;
          WriteTokenSlot(dst[count++], TokenKind::Dot, start, pos);
          continue;
        }
        break;
      case CharacterClass::Equality:
        pos = start + (byte_at(start + 1U) == static_cast<std::uint8_t>('=') ? 2U : 1U);
        WriteTokenSlot(dst[count++], TokenKind::Equality, start, pos);
        continue;
      case CharacterClass::LeftParenthesis:
        pos = start + 1U;
        WriteTokenSlot(dst[count++], TokenKind::LeftParenthesis, start, pos);
        continue;
      case CharacterClass::RightParenthesis:
        pos = start + 1U;
        WriteTokenSlot(dst[count++], TokenKind::RightParenthesis, start, pos);
        continue;
      case CharacterClass::Asterisk:
        pos = start + 1U;
        WriteTokenSlot(dst[count++], TokenKind::Asterisk, start, pos);
        continue;
      case CharacterClass::Semicolon:
        pos = start + 1U;
        WriteTokenSlot(dst[count++], TokenKind::Semicolon, start, pos);
        if (stop_at_semicolon) [[unlikely]] {
          position = ByteOffset{pos};
          result.count = count;
          return result;
        }
        continue;
      case CharacterClass::Plus:
        pos = start + 1U;
        WriteTokenSlot(dst[count++], TokenKind::Plus, start, pos);
        continue;
      case CharacterClass::VariableNumeric:
        if (!IsSqliteDigit(byte_at(start + 1U))) {
          pos = start + 1U;
          WriteTokenSlot(dst[count++], TokenKind::Variable, start, pos);
          continue;
        }
        break;
      case CharacterClass::GreaterThan: {
        const std::uint8_t n1 = byte_at(start + 1U);
        if (n1 == static_cast<std::uint8_t>('=')) {
          pos = start + 2U;
          WriteTokenSlot(dst[count++], TokenKind::GreaterThanOrEqual, start, pos);
        } else if (n1 == static_cast<std::uint8_t>('>')) {
          pos = start + 2U;
          WriteTokenSlot(dst[count++], TokenKind::RightShift, start, pos);
        } else {
          pos = start + 1U;
          WriteTokenSlot(dst[count++], TokenKind::GreaterThan, start, pos);
        }
        continue;
      }
      case CharacterClass::LessThan: {
        const std::uint8_t n1 = byte_at(start + 1U);
        if (n1 == static_cast<std::uint8_t>('=')) {
          pos = start + 2U;
          WriteTokenSlot(dst[count++], TokenKind::LessThanOrEqual, start, pos);
        } else if (n1 == static_cast<std::uint8_t>('>')) {
          pos = start + 2U;
          WriteTokenSlot(dst[count++], TokenKind::NotEqual, start, pos);
        } else if (n1 == static_cast<std::uint8_t>('<')) {
          pos = start + 2U;
          WriteTokenSlot(dst[count++], TokenKind::LeftShift, start, pos);
        } else {
          pos = start + 1U;
          WriteTokenSlot(dst[count++], TokenKind::LessThan, start, pos);
        }
        continue;
      }
      default:
        break;
    }

    Lexer slow{source, ByteOffset{start}};
    const Token tok = slow.Next();
    pos = slow.position().value();
    if (IsTrivia(tok.kind)) {
      continue;
    }
    if (tok.kind >= TokenKind::Filter &&
        (tok.kind == TokenKind::Window || tok.kind == TokenKind::Over ||
         tok.kind == TokenKind::Filter)) [[unlikely]] {
      result.has_contextual_keyword = true;
    }
    WriteTokenSlot(dst[count++], tok.kind, tok.span.begin().value(), tok.span.end().value());
    if (tok.kind == TokenKind::EndOfInput) [[unlikely]] {
      result.hit_eof = true;
      break;
    }
    if (stop_at_semicolon && tok.kind == TokenKind::Semicolon) [[unlikely]] {
      break;
    }
  }
  position = ByteOffset{pos};
  result.count = count;
  return result;
}

}  // namespace

Token Lexer::NextSignificant() noexcept {
  Token tok{};
  static_cast<void>(NextSignificantBatch(std::span<Token>{&tok, 1U}, false));
  return tok;
}

Lexer::SignificantBatchResult Lexer::NextSignificantBatch(std::span<Token> out,
                                                          bool stop_at_semicolon) noexcept {
  return ScanSignificantBatchImpl(source_, position_, out, stop_at_semicolon);
}

namespace syntax_detail {

Lexer::SignificantBatchResult LexSignificantBatchRaw(Utf8View source, ByteOffset& position,
                                                     std::span<RawToken> out,
                                                     bool stop_at_semicolon) noexcept {
  return ScanSignificantBatchImpl(source, position, out, stop_at_semicolon);
}

}  // namespace syntax_detail

Token Lexer::Next() noexcept {
  const std::size_t start = position_.value();
  const std::uint8_t first = ByteAt(start);
  if (first == 0U) {
    return MakeToken(TokenKind::EndOfInput, start, start);
  }

  const auto emit = [this, start](TokenKind kind, std::size_t end) noexcept {
    position_ = ByteOffset{end};
    return MakeToken(kind, start, end);
  };
  const auto scan_identifier = [this, start, &emit]() noexcept {
    std::size_t end = start + 1U;
    while (IsSqliteIdentifierByte(ByteAt(end))) {
      ++end;
    }
    const std::string_view spelling{source_.data() + start, end - start};
    return emit(LookupKeyword(spelling), end);
  };

  switch (kCharacterClasses[first]) {
    case CharacterClass::Space: {
      std::size_t end = start + 1U;
      while (IsSqliteSpace(ByteAt(end))) {
        ++end;
      }
      return emit(TokenKind::Whitespace, end);
    }
    case CharacterClass::Minus:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('-')) {
        std::size_t end = start + 2U;
        while (ByteAt(end) != 0U && ByteAt(end) != static_cast<std::uint8_t>('\n')) {
          ++end;
        }
        return emit(TokenKind::Comment, end);
      }
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('>')) {
        const std::size_t length = ByteAt(start + 2U) == static_cast<std::uint8_t>('>') ? 3U : 2U;
        return emit(TokenKind::Pointer, start + length);
      }
      return emit(TokenKind::Minus, start + 1U);
    case CharacterClass::LeftParenthesis:
      return emit(TokenKind::LeftParenthesis, start + 1U);
    case CharacterClass::RightParenthesis:
      return emit(TokenKind::RightParenthesis, start + 1U);
    case CharacterClass::Semicolon:
      return emit(TokenKind::Semicolon, start + 1U);
    case CharacterClass::Plus:
      return emit(TokenKind::Plus, start + 1U);
    case CharacterClass::Asterisk:
      return emit(TokenKind::Asterisk, start + 1U);
    case CharacterClass::Slash:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('*') && ByteAt(start + 2U) != 0U) {
        std::size_t end = start + 2U;
        while (ByteAt(end) != 0U && (ByteAt(end) != static_cast<std::uint8_t>('*') ||
                                     ByteAt(end + 1U) != static_cast<std::uint8_t>('/'))) {
          ++end;
        }
        if (ByteAt(end) != 0U) {
          end += 2U;
        }
        return emit(TokenKind::Comment, end);
      }
      return emit(TokenKind::Slash, start + 1U);
    case CharacterClass::Remainder:
      return emit(TokenKind::Remainder, start + 1U);
    case CharacterClass::Equality:
      return emit(TokenKind::Equality,
                  start + (ByteAt(start + 1U) == static_cast<std::uint8_t>('=') ? 2U : 1U));
    case CharacterClass::LessThan:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('=')) {
        return emit(TokenKind::LessThanOrEqual, start + 2U);
      }
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('>')) {
        return emit(TokenKind::NotEqual, start + 2U);
      }
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('<')) {
        return emit(TokenKind::LeftShift, start + 2U);
      }
      return emit(TokenKind::LessThan, start + 1U);
    case CharacterClass::GreaterThan:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('=')) {
        return emit(TokenKind::GreaterThanOrEqual, start + 2U);
      }
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('>')) {
        return emit(TokenKind::RightShift, start + 2U);
      }
      return emit(TokenKind::GreaterThan, start + 1U);
    case CharacterClass::Bang:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('=')) {
        return emit(TokenKind::NotEqual, start + 2U);
      }
      return emit(TokenKind::Illegal, start + 1U);
    case CharacterClass::Pipe:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('|')) {
        return emit(TokenKind::Concatenate, start + 2U);
      }
      return emit(TokenKind::BitwiseOr, start + 1U);
    case CharacterClass::Comma:
      return emit(TokenKind::Comma, start + 1U);
    case CharacterClass::BitwiseAnd:
      return emit(TokenKind::BitwiseAnd, start + 1U);
    case CharacterClass::BitwiseNot:
      return emit(TokenKind::BitwiseNot, start + 1U);
    case CharacterClass::Dot:
      if (!IsSqliteDigit(ByteAt(start + 1U))) {
        return emit(TokenKind::Dot, start + 1U);
      }
      [[fallthrough]];
    case CharacterClass::Digit: {
      TokenKind kind = TokenKind::Integer;
      std::size_t end = start;
      if (first == static_cast<std::uint8_t>('0') &&
          (ByteAt(start + 1U) == static_cast<std::uint8_t>('x') ||
           ByteAt(start + 1U) == static_cast<std::uint8_t>('X')) &&
          IsSqliteHexDigit(ByteAt(start + 2U))) {
        end = start + 3U;
        while (true) {
          if (IsSqliteHexDigit(ByteAt(end))) {
            ++end;
          } else if (ByteAt(end) == static_cast<std::uint8_t>('_')) {
            kind = TokenKind::QuotedNumber;
            ++end;
          } else {
            break;
          }
        }
      } else {
        while (true) {
          if (IsSqliteDigit(ByteAt(end))) {
            ++end;
          } else if (ByteAt(end) == static_cast<std::uint8_t>('_')) {
            kind = TokenKind::QuotedNumber;
            ++end;
          } else {
            break;
          }
        }
        if (ByteAt(end) == static_cast<std::uint8_t>('.')) {
          if (kind == TokenKind::Integer) {
            kind = TokenKind::Float;
          }
          ++end;
          while (true) {
            if (IsSqliteDigit(ByteAt(end))) {
              ++end;
            } else if (ByteAt(end) == static_cast<std::uint8_t>('_')) {
              kind = TokenKind::QuotedNumber;
              ++end;
            } else {
              break;
            }
          }
        }
        if ((ByteAt(end) == static_cast<std::uint8_t>('e') ||
             ByteAt(end) == static_cast<std::uint8_t>('E')) &&
            (IsSqliteDigit(ByteAt(end + 1U)) ||
             ((ByteAt(end + 1U) == static_cast<std::uint8_t>('+') ||
               ByteAt(end + 1U) == static_cast<std::uint8_t>('-')) &&
              IsSqliteDigit(ByteAt(end + 2U))))) {
          if (kind == TokenKind::Integer) {
            kind = TokenKind::Float;
          }
          end += 2U;
          while (true) {
            if (IsSqliteDigit(ByteAt(end))) {
              ++end;
            } else if (ByteAt(end) == static_cast<std::uint8_t>('_')) {
              kind = TokenKind::QuotedNumber;
              ++end;
            } else {
              break;
            }
          }
        }
      }
      while (IsSqliteIdentifierByte(ByteAt(end))) {
        kind = TokenKind::Illegal;
        ++end;
      }
      return emit(kind, end);
    }
    case CharacterClass::QuoteString:
    case CharacterClass::QuoteIdentifier: {
      const bool bracket = first == static_cast<std::uint8_t>('[');
      const std::uint8_t delimiter = bracket ? static_cast<std::uint8_t>(']') : first;
      std::size_t end = start + 1U;
      while (ByteAt(end) != 0U) {
        if (ByteAt(end) == delimiter) {
          ++end;
          if (!bracket && ByteAt(end) == delimiter) {
            ++end;
            continue;
          }
          const TokenKind kind = kCharacterClasses[first] == CharacterClass::QuoteString
                                     ? TokenKind::String
                                     : TokenKind::Identifier;
          return emit(kind, end);
        }
        ++end;
      }
      return emit(TokenKind::Illegal, end);
    }
    case CharacterClass::VariableNumeric: {
      std::size_t end = start + 1U;
      while (IsSqliteDigit(ByteAt(end))) {
        ++end;
      }
      return emit(TokenKind::Variable, end);
    }
    case CharacterClass::VariableAlpha: {
      std::size_t end = start + 1U;
      std::size_t identifier_bytes = 0;
      TokenKind kind = TokenKind::Variable;
      while (ByteAt(end) != 0U) {
        const std::uint8_t byte = ByteAt(end);
        if (IsSqliteIdentifierByte(byte)) {
          ++identifier_bytes;
          ++end;
        } else if (byte == static_cast<std::uint8_t>('(') && identifier_bytes > 0U) {
          do {
            ++end;
          } while (ByteAt(end) != 0U && !IsSqliteSpace(ByteAt(end)) &&
                   ByteAt(end) != static_cast<std::uint8_t>(')'));
          if (ByteAt(end) == static_cast<std::uint8_t>(')')) {
            ++end;
          } else {
            kind = TokenKind::Illegal;
          }
          break;
        } else if (byte == static_cast<std::uint8_t>(':') &&
                   ByteAt(end + 1U) == static_cast<std::uint8_t>(':')) {
          end += 2U;
        } else {
          break;
        }
      }
      if (identifier_bytes == 0U) {
        kind = TokenKind::Illegal;
      }
      return emit(kind, end);
    }
    case CharacterClass::X:
      if (ByteAt(start + 1U) == static_cast<std::uint8_t>('\'')) {
        std::size_t end = start + 2U;
        while (IsSqliteHexDigit(ByteAt(end))) {
          ++end;
        }
        TokenKind kind = TokenKind::Blob;
        if (ByteAt(end) != static_cast<std::uint8_t>('\'') || ((end - start) % 2U) != 0U) {
          kind = TokenKind::Illegal;
          while (ByteAt(end) != 0U && ByteAt(end) != static_cast<std::uint8_t>('\'')) {
            ++end;
          }
        }
        if (ByteAt(end) != 0U) {
          ++end;
        }
        return emit(kind, end);
      }
      return scan_identifier();
    case CharacterClass::Bom:
      if (ByteAt(start + 1U) == 0xbbU && ByteAt(start + 2U) == 0xbfU) {
        return emit(TokenKind::Whitespace, start + 3U);
      }
      return scan_identifier();
    case CharacterClass::Keyword:
    case CharacterClass::Identifier:
      return scan_identifier();
    case CharacterClass::Illegal:
      return emit(TokenKind::Illegal, start + 1U);
  }

  return emit(TokenKind::Illegal, start + 1U);
}

std::string_view TokenKindName(TokenKind kind) noexcept {
  const auto index = static_cast<std::size_t>(kind);
  if (index >= kTokenKindNames.size()) {
    return "unknown";
  }
  return kTokenKindNames[index];
}

std::size_t SqliteKeywordCount() noexcept { return kKeywords.size(); }

std::optional<std::string_view> SqliteKeywordName(std::size_t index) noexcept {
  if (index >= kKeywords.size()) {
    return std::nullopt;
  }
  return kKeywords[index].text;
}

bool IsSqliteKeyword(std::string_view text) noexcept {
  return LookupKeyword(text) != TokenKind::Identifier;
}

}  // namespace modern_sqlite
