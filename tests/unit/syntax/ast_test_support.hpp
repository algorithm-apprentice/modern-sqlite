#ifndef MODERN_SQLITE_TESTS_UNIT_SYNTAX_AST_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_SYNTAX_AST_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::ast_test_support {

static_assert(!std::is_copy_constructible_v<SyntaxTree>);
static_assert(!std::is_copy_assignable_v<SyntaxTree>);
static_assert(std::is_nothrow_move_constructible_v<SyntaxTree>);
static_assert(std::is_nothrow_move_assignable_v<SyntaxTree>);
static_assert(!std::is_convertible_v<SelectQueryId, ExpressionId>);

[[nodiscard]] SourceSpan Span(std::size_t begin, std::size_t end);
[[nodiscard]] SourceSpan FindSpan(std::string_view source, std::string_view text,
                                  std::size_t offset = 0);
[[nodiscard]] QualifiedName Name(SourceSpan span, std::initializer_list<SourceSpan> parts);
template <typename Enum>
[[nodiscard]] constexpr Enum InvalidEnumValue(std::uint8_t value) noexcept {
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  return static_cast<Enum>(value);
}

[[nodiscard]] SelectStatement SingleResultSelect(SourceSpan statement_span, SourceSpan result_span,
                                                 ExpressionId expression);
void ExpectMisuse(const Result<SyntaxTree>& result);

}  // namespace modern_sqlite::ast_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_SYNTAX_AST_TEST_SUPPORT_HPP
