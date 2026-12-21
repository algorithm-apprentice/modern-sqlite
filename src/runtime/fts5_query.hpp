#ifndef MODERN_SQLITE_SRC_RUNTIME_FTS5_QUERY_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_FTS5_QUERY_HPP_

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fts5_tokenizer.hpp"
#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite::fts5_detail {

struct Fts5QueryTerm {
  std::string term{};
  bool prefix = false;
};

struct Fts5Phrase {
  std::vector<Fts5QueryTerm> terms{};
  bool initial_only = false;
};

struct Fts5QueryNode {
  enum class Kind : std::uint8_t {
    Phrase,
    Near,
    And,
    Or,
    Not,
  };

  Kind kind = Kind::Phrase;
  // Column bitmask filter (if non-empty, only columns with allowed_columns[c] == true match).
  std::vector<bool> allowed_columns{};
  // For kPhrase: phrases.size() == 1. For kNear: phrases.size() >= 1.
  std::vector<Fts5Phrase> phrases{};
  std::uint32_t near_distance = 10U;
  std::unique_ptr<Fts5QueryNode> left{};
  std::unique_ptr<Fts5QueryNode> right{};

  Fts5QueryNode() = default;
  Fts5QueryNode(const Fts5QueryNode&) = delete;
  Fts5QueryNode& operator=(const Fts5QueryNode&) = delete;
  Fts5QueryNode(Fts5QueryNode&&) noexcept = default;
  Fts5QueryNode& operator=(Fts5QueryNode&&) noexcept = default;
  ~Fts5QueryNode() noexcept;
};

// Positional posting entry: sorted by (rowid, col_index, position).
struct Fts5Posting {
  std::int64_t rowid = 0;
  std::uint32_t col_index = 0U;
  std::uint32_t position = 0U;
};

// Ordered inverted index: term -> postings sorted by (rowid, col_index, position).
using Fts5InvertedIndex = std::map<std::string, std::vector<Fts5Posting>, std::less<>>;

struct Fts5MatchHit {
  std::uint32_t col_index = 0U;
  std::uint32_t pos_start = 0U;
  std::uint32_t pos_end = 0U;  // exclusive
  std::size_t phrase_id = 0U;
};

struct Fts5DocMatch {
  std::int64_t rowid = 0;
  std::uint32_t hit_begin = 0U;
  std::uint32_t hit_count = 0U;
};

struct Fts5QueryEvalResult {
  std::vector<Fts5DocMatch> docs{};
  // Contiguous hit arena indexed by Fts5DocMatch::{hit_begin, hit_count}.
  std::vector<Fts5MatchHit> hits{};
  // Document frequency (number of matching documents across the table) per phrase_id.
  std::vector<std::size_t> phrase_doc_freq{};
};

[[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseFts5Query(
    std::string_view query, const Fts5TokenizerConfig& tokenizer,
    std::span<const std::string> column_names, int default_column = -1);

[[nodiscard]] Fts5QueryEvalResult EvaluateFts5Query(const Fts5QueryNode& root,
                                                    const Fts5InvertedIndex& index,
                                                    std::size_t num_columns);

}  // namespace modern_sqlite::fts5_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FTS5_QUERY_HPP_
