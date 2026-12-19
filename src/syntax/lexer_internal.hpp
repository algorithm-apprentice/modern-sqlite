#ifndef MODERN_SQLITE_SRC_SYNTAX_LEXER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_SYNTAX_LEXER_INTERNAL_HPP_

#include <cstddef>
#include <span>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::syntax_detail {

// Intentionally trivial with no default member initializers so Parser can reserve a stack token
// buffer without zero-initializing unused slots on every parse.
struct RawToken {
  TokenKind kind;
  std::size_t begin;
  std::size_t end;
};

[[nodiscard]] Lexer::SignificantBatchResult LexSignificantBatchRaw(Utf8View source,
                                                                   ByteOffset& position,
                                                                   std::span<RawToken> out,
                                                                   bool stop_at_semicolon) noexcept;

}  // namespace modern_sqlite::syntax_detail

#endif  // MODERN_SQLITE_SRC_SYNTAX_LEXER_INTERNAL_HPP_
