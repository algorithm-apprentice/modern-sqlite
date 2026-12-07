#ifndef MODERN_SQLITE_SRC_RUNTIME_FTS5_TOKENIZER_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_FTS5_TOKENIZER_HPP_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite::fts5_detail {

enum class Fts5BaseTokenizerKind : std::uint8_t {
  kUnicode61,
  kAscii,
};

struct Fts5TokenizerConfig {
  Fts5BaseTokenizerKind base = Fts5BaseTokenizerKind::kUnicode61;
  bool use_porter = false;
  int remove_diacritics = 1;
  std::string tokenchars{};
  std::string separators{};
};

struct Fts5Token {
  std::string term{};
  std::size_t byte_start = 0U;
  std::size_t byte_end = 0U;
  std::uint32_t position = 0U;
};

[[nodiscard]] Result<Fts5TokenizerConfig> ParseFts5TokenizerSpec(std::string_view spec);

[[nodiscard]] std::string PorterStem(std::string_view word);

[[nodiscard]] std::vector<Fts5Token> TokenizeFts5Text(const Fts5TokenizerConfig& config,
                                                      std::string_view text);

}  // namespace modern_sqlite::fts5_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FTS5_TOKENIZER_HPP_
