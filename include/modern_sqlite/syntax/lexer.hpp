#ifndef MODERN_SQLITE_SYNTAX_LEXER_HPP_
#define MODERN_SQLITE_SYNTAX_LEXER_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

enum class TokenKind : std::uint8_t {
  EndOfInput,
  Illegal,
  Whitespace,
  Comment,
  Identifier,
  String,
  Integer,
  Float,
  Blob,
  Variable,
  QuotedNumber,
  Semicolon,
  LeftParenthesis,
  RightParenthesis,
  Comma,
  BitwiseAnd,
  BitwiseNot,
  Plus,
  Minus,
  Asterisk,
  Slash,
  Remainder,
  Concatenate,
  Pointer,
  Equality,
  LessThanOrEqual,
  NotEqual,
  LeftShift,
  LessThan,
  GreaterThanOrEqual,
  RightShift,
  GreaterThan,
  BitwiseOr,
  Dot,
  Abort,
  Action,
  Add,
  After,
  All,
  Alter,
  Always,
  Analyze,
  And,
  As,
  Asc,
  Attach,
  Autoincrement,
  Before,
  Begin,
  Between,
  By,
  Cascade,
  Case,
  Cast,
  Check,
  Collate,
  ColumnKeyword,
  Commit,
  Conflict,
  Constraint,
  Create,
  Current,
  CurrentTimeKeyword,
  Database,
  Default,
  Deferrable,
  Deferred,
  Delete,
  Desc,
  Detach,
  Distinct,
  Do,
  Drop,
  Each,
  Else,
  End,
  Escape,
  Except,
  Exclude,
  Exclusive,
  Exists,
  Explain,
  Fail,
  Filter,
  First,
  Following,
  For,
  Foreign,
  From,
  Generated,
  Group,
  Groups,
  Having,
  If,
  Ignore,
  Immediate,
  In,
  Index,
  Indexed,
  Initially,
  Insert,
  Instead,
  Intersect,
  Into,
  Is,
  IsNull,
  Join,
  JoinKeyword,
  Key,
  Last,
  LikeKeyword,
  Limit,
  Match,
  Materialized,
  No,
  Not,
  NotNull,
  Nothing,
  Null,
  Nulls,
  Of,
  Offset,
  On,
  Or,
  Order,
  Others,
  Over,
  Partition,
  Plan,
  Pragma,
  Preceding,
  Primary,
  Query,
  Raise,
  Range,
  Recursive,
  References,
  Reindex,
  Release,
  Rename,
  Replace,
  Restrict,
  Returning,
  Rollback,
  Row,
  Rows,
  Savepoint,
  Select,
  Set,
  Table,
  Temp,
  Then,
  Ties,
  To,
  Transaction,
  Trigger,
  Unbounded,
  Union,
  Unique,
  Update,
  Using,
  Vacuum,
  Values,
  View,
  Virtual,
  When,
  Where,
  Window,
  With,
  Without,
};

struct Token {
  TokenKind kind = TokenKind::EndOfInput;
  SourceSpan span;

  constexpr auto operator<=>(const Token&) const noexcept = default;
};

class Lexer final {
 public:
  explicit constexpr Lexer(Utf8View source) noexcept : source_(source) {}
  constexpr Lexer(Utf8View source, ByteOffset start_offset) noexcept
      : source_(source),
        position_(start_offset.value() <= source.size_bytes() ? start_offset
                                                              : ByteOffset{source.size_bytes()}) {}

  struct SignificantBatchResult {
    std::size_t count = 0;
    bool hit_eof = false;
    bool has_contextual_keyword = false;
  };

  [[nodiscard]] Token Next() noexcept;
  [[nodiscard]] Token NextSignificant() noexcept;
  [[nodiscard]] SignificantBatchResult NextSignificantBatch(std::span<Token> out,
                                                            bool stop_at_semicolon) noexcept;

  [[nodiscard]] constexpr ByteOffset position() const noexcept { return position_; }
  [[nodiscard]] constexpr bool finished() const noexcept { return ByteAt(position_.value()) == 0U; }

 private:
  [[nodiscard]] constexpr std::uint8_t ByteAt(std::size_t offset) const noexcept {
    if (offset >= source_.size_bytes()) {
      return 0;
    }
    return static_cast<std::uint8_t>(static_cast<unsigned char>(source_.bytes()[offset]));
  }

  Utf8View source_;
  ByteOffset position_;
};

[[nodiscard]] constexpr bool IsTrivia(TokenKind kind) noexcept {
  return kind == TokenKind::Whitespace || kind == TokenKind::Comment;
}

[[nodiscard]] constexpr bool IsKeyword(TokenKind kind) noexcept {
  return kind >= TokenKind::Abort && kind <= TokenKind::Without;
}

[[nodiscard]] std::string_view TokenKindName(TokenKind kind) noexcept;

[[nodiscard]] std::size_t SqliteKeywordCount() noexcept;
[[nodiscard]] std::optional<std::string_view> SqliteKeywordName(std::size_t index) noexcept;
[[nodiscard]] bool IsSqliteKeyword(std::string_view text) noexcept;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SYNTAX_LEXER_HPP_
