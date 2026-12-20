#include "tests/unit/syntax/ast_test_support.hpp"

namespace modern_sqlite::ast_test_support {

[[nodiscard]] SourceSpan Span(std::size_t begin, std::size_t end) {
  const auto span = SourceSpan::FromBounds(ByteOffset{begin}, ByteOffset{end});
  if (!span.has_value()) {
    throw std::logic_error{"invalid test source span"};
  }
  return *span;
}

[[nodiscard]] SourceSpan FindSpan(std::string_view source, std::string_view text,
                                  std::size_t offset) {
  const std::size_t begin = source.find(text, offset);
  if (begin == std::string_view::npos) {
    throw std::logic_error{"test text not found"};
  }
  return Span(begin, begin + text.size());
}

[[nodiscard]] QualifiedName Name(SourceSpan span, std::initializer_list<SourceSpan> parts) {
  return QualifiedName{
      .span = span,
      .parts = std::vector<SourceSpan>{parts},
  };
}

[[nodiscard]] SelectStatement SingleResultSelect(SourceSpan statement_span, SourceSpan result_span,
                                                 ExpressionId expression) {
  return SelectStatement{
      .span = statement_span,
      .first =
          SelectCore{
              .span = statement_span,
              .quantifier = SelectQuantifier::Default,
              .result_columns =
                  {
                      ResultColumn{
                          .span = result_span,
                          .expression = expression,
                      },
                  },
          },
  };
}

void ExpectMisuse(const Result<SyntaxTree>& result) {
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(ErrorCode::Misuse, result.error().code());
  EXPECT_FALSE(result.error().message().empty());
}

}  // namespace modern_sqlite::ast_test_support
