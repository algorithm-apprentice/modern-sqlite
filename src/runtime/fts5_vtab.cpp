#include "fts5_vtab.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "fts5_format.hpp"
#include "fts5_query.hpp"
#include "fts5_tokenizer.hpp"
#include "fts5_vtab_internal.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::fts5_detail {
namespace {

constexpr std::uint32_t kFts5ScanAll = 0U;
constexpr std::uint32_t kFts5ScanMatch = 1U << 0U;
constexpr std::uint32_t kFts5ScanRowidEq = 1U << 1U;
constexpr std::uint32_t kFts5OrderRankAsc = 1U << 2U;
constexpr std::uint32_t kFts5OrderRankDesc = 1U << 3U;
constexpr std::uint32_t kFts5OrderRowidDesc = 1U << 4U;

[[nodiscard]] std::string UnquoteValue(std::string_view raw) {
  raw = TrimAsciiSpace(raw);
  if (raw.size() >= 2U &&
      ((raw.front() == '\'' && raw.back() == '\'') || (raw.front() == '"' && raw.back() == '"') ||
       (raw.front() == '`' && raw.back() == '`') || (raw.front() == '[' && raw.back() == ']'))) {
    const char q = raw.front();
    const char close = (q == '[') ? ']' : q;
    const std::string_view inner = raw.substr(1U, raw.size() - 2U);
    std::string out;
    out.reserve(inner.size());
    for (std::size_t i = 0U; i < inner.size(); ++i) {
      if (q != '[' && inner[i] == close && i + 1U < inner.size() && inner[i + 1U] == close) {
        out.push_back(close);
        ++i;
      } else {
        out.push_back(inner[i]);
      }
    }
    return out;
  }
  return std::string{raw};
}

[[nodiscard]] Result<std::vector<std::uint32_t>> ParsePrefixLengths(std::string_view spec) {
  std::vector<std::uint32_t> out;
  std::size_t i = 0U;
  while (i < spec.size()) {
    while (i < spec.size() && (IsAsciiSpace(spec[i]) || spec[i] == ',')) {
      ++i;
    }
    if (i >= spec.size()) {
      break;
    }
    const std::size_t start = i;
    while (i < spec.size() && !IsAsciiSpace(spec[i]) && spec[i] != ',') {
      ++i;
    }
    const std::string_view tok = spec.substr(start, i - start);
    std::int64_t val = 0;
    const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), val);
    if (ec != std::errc{} || ptr != tok.data() + tok.size() || val < 1 || val > 999) {
      return std::unexpected(Error::Create(ErrorCode::Generic,
                                           "malformed prefix=... directive: " + std::string{spec}));
    }
    out.push_back(static_cast<std::uint32_t>(val));
    if (out.size() > 31U) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "too many prefix indexes"));
    }
  }
  return out;
}

[[nodiscard]] Status ValidateQueryForDetail(const Fts5QueryNode& root, Fts5DetailMode detail) {
  if (detail == Fts5DetailMode::Full) {
    return {};
  }
  std::vector<const Fts5QueryNode*> stack;
  stack.push_back(&root);
  while (!stack.empty()) {
    const Fts5QueryNode* node = stack.back();
    stack.pop_back();
    if (node == nullptr) {
      continue;
    }
    if (detail == Fts5DetailMode::None) {
      for (const bool allowed : node->allowed_columns) {
        if (!allowed) {
          return std::unexpected(Error::Create(
              ErrorCode::Generic, "fts5: column queries are not supported (detail=none)"));
        }
      }
    }
    if (node->kind == Fts5QueryNode::Kind::Near) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "fts5: NEAR queries are not supported (detail!=full)"));
    }
    if (node->kind == Fts5QueryNode::Kind::Phrase) {
      for (const Fts5Phrase& ph : node->phrases) {
        if (ph.terms.size() > 1U || ph.initial_only) {
          return std::unexpected(Error::Create(
              ErrorCode::Generic, "fts5: phrase queries are not supported (detail!=full)"));
        }
      }
    }
    if (node->right != nullptr) {
      stack.push_back(node->right.get());
    }
    if (node->left != nullptr) {
      stack.push_back(node->left.get());
    }
  }
  return {};
}

[[nodiscard]] std::optional<std::int64_t> TryExtractLosslessRowId(const SqlValue& val) noexcept {
  if (val.type() == SqlValueType::Integer) {
    return val.integer_value();
  }
  if (val.type() == SqlValueType::Real) {
    const auto rv = val.real_value();
    if (!rv.has_value() || !std::isfinite(*rv)) {
      return std::nullopt;
    }
    const double d = *rv;
    if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
      return std::nullopt;
    }
    const auto iv = static_cast<std::int64_t>(d);
    if (static_cast<double>(iv) != d) {
      return std::nullopt;
    }
    return iv;
  }
  if (val.type() == SqlValueType::Text) {
    const auto tv = val.text_value();
    if (!tv.has_value()) {
      return std::nullopt;
    }
    std::string_view sv = TrimAsciiSpace(tv->bytes());
    if (sv.empty()) {
      return std::nullopt;
    }
    if (sv.front() == '+') {
      sv.remove_prefix(1U);
    }
    std::int64_t iv = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), iv);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
      return iv;
    }
  }
  return std::nullopt;
}

class Fts5Cursor final : public VirtualTableCursor {
 public:
  explicit Fts5Cursor(std::shared_ptr<const Fts5Table> table) noexcept : table_(std::move(table)) {
    if (table_ != nullptr) {
      table_->IncrementOpenCursors();
    }
  }
  ~Fts5Cursor() noexcept override {
    if (table_ != nullptr) {
      table_->DecrementOpenCursors();
    }
  }

  [[nodiscard]] Status Filter(int idx_num, std::string_view idx_str,
                              std::span<const SqlValue> args) override try {
    rows_.clear();
    hits_arena_.clear();
    phrase_dfs_.clear();
    pos_ = 0U;
    const Fts5TableData& d = table_->data();
    if (d.load_corruption_error.has_value()) {
      return std::unexpected(*d.load_corruption_error);
    }
    const Fts5TableOptions& opts = table_->options();
    total_docs_ = d.total_docs;
    const std::uint64_t total_tokens = SumU64(d.col_token_totals);
    avg_doc_len_ = total_docs_ > 0U
                       ? static_cast<double>(total_tokens) / static_cast<double>(total_docs_)
                       : 1.0;

    const auto doc_token_len_for = [&](std::int64_t rowid) noexcept -> std::uint32_t {
      if (const auto doc_it = d.docs.find(rowid); doc_it != d.docs.end()) {
        return doc_it->second.total_tokens;
      }
      if (const auto ds_it = d.doc_sizes.find(rowid); ds_it != d.doc_sizes.end()) {
        return SumU32(ds_it->second);
      }
      return static_cast<std::uint32_t>(std::max(1.0, std::round(avg_doc_len_)));
    };

    const auto flags = static_cast<std::uint32_t>(idx_num);
    if ((flags & kFts5ScanMatch) != 0U) {
      if (args.empty() || args[0].type() == SqlValueType::Null) {
        return {};
      }
      int default_col = -1;
      if (!idx_str.empty()) {
        int parsed_col = -1;
        const auto [ptr, ec] =
            std::from_chars(idx_str.data(), idx_str.data() + idx_str.size(), parsed_col);
        if (ec == std::errc{} && ptr == idx_str.data() + idx_str.size()) {
          default_col = parsed_col;
        }
      }
      const std::string query_text = SqlValueToFts5Text(args[0]);
      auto ast = ParseFts5Query(query_text, table_->tokenizer(), table_->col_names(), default_col);
      if (!ast.has_value()) {
        return std::unexpected(std::move(ast.error()));
      }
      if (auto valid = ValidateQueryForDetail(**ast, opts.detail); !valid.has_value()) {
        return std::unexpected(std::move(valid.error()));
      }
      Fts5QueryEvalResult eval = EvaluateFts5Query(**ast, d.index, table_->col_names().size());
      phrase_dfs_ = std::move(eval.phrase_doc_freq);
      const bool need_rank_now = (flags & (kFts5OrderRankAsc | kFts5OrderRankDesc)) != 0U;
      rows_.reserve(eval.docs.size());
      if (opts.detail == Fts5DetailMode::Full) {
        hits_arena_ = std::move(eval.hits);
        for (const Fts5DocMatch& dm : eval.docs) {
          double rank = 0.0;
          if (need_rank_now) {
            const Fts5Bm25DocStats stats{
                .total_docs = total_docs_,
                .avg_doc_len = avg_doc_len_,
                .doc_token_len = doc_token_len_for(dm.rowid),
            };
            rank = ComputeFts5Bm25Score(
                stats, phrase_dfs_,
                std::span<const Fts5MatchHit>{hits_arena_}.subspan(dm.hit_begin, dm.hit_count), {});
          }
          rows_.push_back(ResultRow{
              .rowid = dm.rowid,
              .rank = rank,
              .hit_begin = dm.hit_begin,
              .hit_count = dm.hit_count,
              .has_rank = need_rank_now,
          });
        }
      } else {
        const std::vector<bool>& unindexed_cols = table_->unindexed();
        hits_arena_.reserve(eval.hits.size());
        for (const Fts5DocMatch& dm : eval.docs) {
          const auto row_hit_begin = static_cast<std::uint32_t>(hits_arena_.size());
          std::uint32_t row_hit_count = 0U;
          // For detail=column / detail=none with available document content, reconstruct exact
          // token positions on this document so bm25(), highlight(), and snippet() match SQLite
          // 3.54.1.
          bool reconstructed = false;
          if (const auto doc_it = d.docs.find(dm.rowid); doc_it != d.docs.end()) {
            Fts5InvertedIndex doc_idx;
            for (std::size_t c = 0U; c < doc_it->second.tokens.size(); ++c) {
              if (c < unindexed_cols.size() && unindexed_cols[c]) {
                continue;
              }
              for (const Fts5Token& tok : doc_it->second.tokens[c]) {
                doc_idx[tok.term].push_back(Fts5Posting{
                    .rowid = dm.rowid,
                    .col_index = static_cast<std::uint32_t>(c),
                    .position = tok.position,
                });
              }
            }
            Fts5QueryEvalResult doc_eval =
                EvaluateFts5Query(**ast, doc_idx, table_->col_names().size());
            if (!doc_eval.docs.empty()) {
              const Fts5DocMatch& rdm = doc_eval.docs[0];
              const auto r_off = static_cast<std::ptrdiff_t>(rdm.hit_begin);
              const auto r_cnt = static_cast<std::ptrdiff_t>(rdm.hit_count);
              hits_arena_.insert(hits_arena_.end(), doc_eval.hits.begin() + r_off,
                                 doc_eval.hits.begin() + r_off + r_cnt);
              row_hit_count = rdm.hit_count;
              reconstructed = true;
            }
          }
          if (!reconstructed) {
            const auto d_off = static_cast<std::ptrdiff_t>(dm.hit_begin);
            const auto d_cnt = static_cast<std::ptrdiff_t>(dm.hit_count);
            hits_arena_.insert(hits_arena_.end(), eval.hits.begin() + d_off,
                               eval.hits.begin() + d_off + d_cnt);
            row_hit_count = dm.hit_count;
          }
          double rank = 0.0;
          if (need_rank_now) {
            const Fts5Bm25DocStats stats{
                .total_docs = total_docs_,
                .avg_doc_len = avg_doc_len_,
                .doc_token_len = doc_token_len_for(dm.rowid),
            };
            rank = ComputeFts5Bm25Score(
                stats, phrase_dfs_,
                std::span<const Fts5MatchHit>{hits_arena_}.subspan(row_hit_begin, row_hit_count),
                {});
          }
          rows_.push_back(ResultRow{
              .rowid = dm.rowid,
              .rank = rank,
              .hit_begin = row_hit_begin,
              .hit_count = row_hit_count,
              .has_rank = need_rank_now,
          });
        }
      }
      if ((flags & kFts5OrderRankAsc) != 0U) {
        std::ranges::stable_sort(
            rows_, [](const ResultRow& a, const ResultRow& b) noexcept { return a.rank < b.rank; });
      } else if ((flags & kFts5OrderRankDesc) != 0U) {
        std::ranges::stable_sort(
            rows_, [](const ResultRow& a, const ResultRow& b) noexcept { return a.rank > b.rank; });
      }
      return {};
    }

    if (opts.content_mode == Fts5ContentMode::Contentless && !opts.columnsize) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, table_->table_name() + ": table does not support scanning"));
    }

    if (opts.content_mode == Fts5ContentMode::External) {
      if (d.external_content_error.has_value()) {
        return std::unexpected(*d.external_content_error);
      }
      if (!d.external_content_exists) {
        return std::unexpected(Error::Create(ErrorCode::Generic,
                                             "no such table: main." + opts.external_content_table));
      }
    }

    if ((flags & kFts5ScanRowidEq) != 0U) {
      if (!args.empty()) {
        if (const auto rid_opt = TryExtractLosslessRowId(args[0]); rid_opt.has_value()) {
          const bool exists = (opts.content_mode == Fts5ContentMode::Contentless)
                                  ? d.doc_sizes.contains(*rid_opt)
                                  : d.docs.contains(*rid_opt);
          if (exists) {
            rows_.push_back(ResultRow{.rowid = *rid_opt, .rank = 0.0, .has_rank = true});
          }
        }
      }
      return {};
    }

    if (opts.content_mode == Fts5ContentMode::Contentless) {
      rows_.reserve(d.doc_sizes.size());
      for (const auto& [rid, _sz] : d.doc_sizes) {
        static_cast<void>(_sz);
        rows_.push_back(ResultRow{.rowid = rid, .rank = 0.0, .has_rank = true});
      }
    } else {
      rows_.reserve(d.docs.size());
      for (const auto& [rid, _doc] : d.docs) {
        static_cast<void>(_doc);
        rows_.push_back(ResultRow{.rowid = rid, .rank = 0.0, .has_rank = true});
      }
    }
    if ((flags & kFts5OrderRowidDesc) != 0U) {
      std::ranges::reverse(rows_);
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Next() override {
    if (pos_ < rows_.size()) {
      ++pos_;
    }
    return {};
  }

  [[nodiscard]] bool Eof() const noexcept override { return pos_ >= rows_.size(); }

  [[nodiscard]] Result<SqlValue> Column(std::size_t column_index) override try {
    if (pos_ >= rows_.size()) {
      return SqlValue{};
    }
    ResultRow& r = rows_[pos_];
    const Fts5TableData& d = table_->data();
    const Fts5TableOptions& opts = table_->options();
    const std::size_t num_cols = table_->col_names().size();

    if (column_index == num_cols + 1U) {
      if (!r.has_rank) {
        std::uint32_t doc_token_len = 0U;
        if (const auto doc_it = d.docs.find(r.rowid); doc_it != d.docs.end()) {
          doc_token_len = doc_it->second.total_tokens;
        } else if (const auto ds_it = d.doc_sizes.find(r.rowid); ds_it != d.doc_sizes.end()) {
          doc_token_len = SumU32(ds_it->second);
        } else {
          doc_token_len = static_cast<std::uint32_t>(std::max(1.0, std::round(avg_doc_len_)));
        }
        const auto row_hits =
            std::span<const Fts5MatchHit>{hits_arena_}.subspan(r.hit_begin, r.hit_count);
        r.rank = ComputeFts5Bm25Score(
            Fts5Bm25DocStats{
                .total_docs = total_docs_,
                .avg_doc_len = avg_doc_len_,
                .doc_token_len = doc_token_len,
            },
            phrase_dfs_, row_hits, {});
        r.has_rank = true;
      }
      return SqlValue::Real(r.rank);
    }

    const auto doc_it = d.docs.find(r.rowid);
    const Fts5StoredDoc* doc_ptr = (doc_it != d.docs.end()) ? &doc_it->second : nullptr;

    if (column_index < num_cols) {
      if (opts.content_mode == Fts5ContentMode::Contentless) {
        return SqlValue{};
      }
      if (opts.content_mode == Fts5ContentMode::External) {
        if (d.external_content_error.has_value()) {
          return std::unexpected(*d.external_content_error);
        }
        if (!d.external_content_exists) {
          return std::unexpected(Error::Create(
              ErrorCode::Generic, "no such table: main." + opts.external_content_table));
        }
      }
      if (doc_ptr == nullptr || column_index >= doc_ptr->values.size()) {
        return SqlValue{};
      }
      return doc_ptr->values[column_index].Clone();
    }

    if (column_index == num_cols) {
      std::uint32_t doc_token_len = 0U;
      if (doc_ptr != nullptr) {
        doc_token_len = doc_ptr->total_tokens;
      } else if (const auto ds_it = d.doc_sizes.find(r.rowid); ds_it != d.doc_sizes.end()) {
        doc_token_len = SumU32(ds_it->second);
      } else {
        doc_token_len = static_cast<std::uint32_t>(std::max(1.0, std::round(avg_doc_len_)));
      }
      const auto row_hits =
          std::span<const Fts5MatchHit>{hits_arena_}.subspan(r.hit_begin, r.hit_count);
      return EncodeFts5MatchDescriptor(num_cols, doc_ptr,
                                       Fts5Bm25DocStats{
                                           .total_docs = total_docs_,
                                           .avg_doc_len = avg_doc_len_,
                                           .doc_token_len = doc_token_len,
                                       },
                                       phrase_dfs_, row_hits, opts.detail);
    }
    return SqlValue{};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Result<std::int64_t> Rowid() override {
    if (pos_ >= rows_.size()) {
      return 0;
    }
    return rows_[pos_].rowid;
  }

 private:
  struct ResultRow {
    std::int64_t rowid = 0;
    double rank = 0.0;
    std::uint32_t hit_begin = 0U;
    std::uint32_t hit_count = 0U;
    bool has_rank = false;
  };

  std::shared_ptr<const Fts5Table> table_;
  std::vector<ResultRow> rows_{};
  std::vector<Fts5MatchHit> hits_arena_{};
  std::vector<std::size_t> phrase_dfs_{};
  std::uint64_t total_docs_ = 0U;
  double avg_doc_len_ = 1.0;
  std::size_t pos_ = 0U;
};

[[nodiscard]] Result<std::shared_ptr<VirtualTable>> BuildFts5Table(
    std::string_view table_name, std::span<const std::string_view> args) try {
  std::vector<std::string> col_names;
  std::vector<bool> unindexed;
  Fts5TokenizerConfig tokenizer{};
  Fts5TableOptions options{};

  for (const std::string_view raw_arg : args) {
    const std::string_view trimmed = TrimAsciiSpace(raw_arg);
    if (trimmed.empty()) {
      continue;
    }
    std::optional<std::size_t> eq_pos;
    char in_quote = '\0';
    for (std::size_t i = 0U; i < trimmed.size(); ++i) {
      const char ch = trimmed[i];
      if (in_quote != '\0') {
        if ((in_quote == '[' && ch == ']') || (in_quote != '[' && ch == in_quote)) {
          in_quote = '\0';
        }
        continue;
      }
      if (ch == '\'' || ch == '"' || ch == '`' || ch == '[') {
        in_quote = ch;
        continue;
      }
      if (ch == '=') {
        eq_pos = i;
        break;
      }
    }
    if (eq_pos.has_value()) {
      const std::string_view key = TrimAsciiSpace(trimmed.substr(0U, *eq_pos));
      const std::string val = UnquoteValue(trimmed.substr(*eq_pos + 1U));
      if (EqualAsciiCaseInsensitive(key, "tokenize")) {
        auto parsed_tok = ParseFts5TokenizerSpec(val);
        if (!parsed_tok.has_value()) {
          return std::unexpected(std::move(parsed_tok.error()));
        }
        tokenizer = std::move(*parsed_tok);
      } else if (EqualAsciiCaseInsensitive(key, "prefix")) {
        auto parsed_pref = ParsePrefixLengths(val);
        if (!parsed_pref.has_value()) {
          return std::unexpected(std::move(parsed_pref.error()));
        }
        if (options.prefix_lengths.size() + parsed_pref->size() > 31U) {
          return std::unexpected(Error::Create(ErrorCode::Generic, "too many prefix indexes"));
        }
        options.prefix_lengths.insert(options.prefix_lengths.end(), parsed_pref->begin(),
                                      parsed_pref->end());
      } else if (EqualAsciiCaseInsensitive(key, "columnsize")) {
        if (val == "0") {
          options.columnsize = false;
        } else if (val == "1") {
          options.columnsize = true;
        } else {
          return std::unexpected(
              Error::Create(ErrorCode::Generic, "malformed columnsize=... directive"));
        }
      } else if (EqualAsciiCaseInsensitive(key, "detail")) {
        if (EqualAsciiCaseInsensitive(val, "full")) {
          options.detail = Fts5DetailMode::Full;
        } else if (EqualAsciiCaseInsensitive(val, "column")) {
          options.detail = Fts5DetailMode::Column;
        } else if (EqualAsciiCaseInsensitive(val, "none")) {
          options.detail = Fts5DetailMode::None;
        } else {
          return std::unexpected(
              Error::Create(ErrorCode::Generic, "malformed detail=... directive: " + val));
        }
      } else if (EqualAsciiCaseInsensitive(key, "content")) {
        if (val.empty()) {
          options.content_mode = Fts5ContentMode::Contentless;
          options.external_content_table.clear();
        } else {
          options.content_mode = Fts5ContentMode::External;
          options.external_content_table = val;
        }
      } else if (EqualAsciiCaseInsensitive(key, "content_rowid")) {
        options.external_content_rowid = val;
      } else if (EqualAsciiCaseInsensitive(key, "contentless_delete")) {
        if (val == "0") {
          // Default behavior.
        } else if (val == "1") {
          return std::unexpected(
              Error::Create(ErrorCode::Generic, "fts5: contentless_delete=1 is not supported"));
        } else {
          return std::unexpected(
              Error::Create(ErrorCode::Generic, "malformed contentless_delete=... directive"));
        }
      } else {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "unrecognized option: \"" + std::string{key} + "\""));
      }
      continue;
    }

    // Parse column specification: <col_name> [UNINDEXED]
    std::size_t i = 0U;
    std::string col_name;
    if (trimmed[0] == '"' || trimmed[0] == '\'' || trimmed[0] == '`' || trimmed[0] == '[') {
      const char q = trimmed[0];
      const char close = (q == '[') ? ']' : q;
      ++i;
      while (i < trimmed.size()) {
        if (trimmed[i] == close) {
          ++i;
          if (q != '[' && i < trimmed.size() && trimmed[i] == close) {
            col_name.push_back(close);
            ++i;
            continue;
          }
          break;
        }
        col_name.push_back(trimmed[i++]);
      }
    } else {
      const std::size_t start = i;
      while (i < trimmed.size() && !IsAsciiSpace(trimmed[i])) {
        ++i;
      }
      col_name = std::string{trimmed.substr(start, i - start)};
    }
    if (col_name.empty()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "empty fts5 column name"));
    }
    if (EqualAsciiCaseInsensitive(col_name, "rank") ||
        EqualAsciiCaseInsensitive(col_name, table_name)) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "reserved fts5 column name: " + col_name));
    }
    for (const std::string& existing : col_names) {
      if (EqualAsciiCaseInsensitive(existing, col_name)) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "duplicate column name: " + col_name));
      }
    }
    const std::string_view rest = TrimAsciiSpace(trimmed.substr(i));
    bool is_unindexed = false;
    if (!rest.empty()) {
      if (EqualAsciiCaseInsensitive(rest, "UNINDEXED")) {
        is_unindexed = true;
      } else {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "unrecognized column option: " + std::string{rest}));
      }
    }
    col_names.push_back(std::move(col_name));
    unindexed.push_back(is_unindexed);
  }

  if (col_names.empty()) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "fts5 table requires at least one column"));
  }
  return std::make_shared<Fts5Table>(std::string{table_name}, std::move(col_names),
                                     std::move(unindexed), std::move(tokenizer),
                                     std::move(options));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

class Fts5Module final : public VirtualTableModule {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return "fts5"; }
  [[nodiscard]] bool supports_create() const noexcept override { return true; }
  [[nodiscard]] bool is_eponymous() const noexcept override { return false; }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Create(
      std::string_view, std::string_view table_name,
      std::span<const std::string_view> args) override {
    return BuildFts5Table(table_name, args);
  }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Connect(
      std::string_view, std::string_view table_name,
      std::span<const std::string_view> args) override {
    return BuildFts5Table(table_name, args);
  }
};

}  // namespace

Fts5Table::Fts5Table(std::string table_name, std::vector<std::string> col_names,
                     std::vector<bool> unindexed, Fts5TokenizerConfig tokenizer,
                     Fts5TableOptions options)
    : table_name_(std::move(table_name)),
      data_table_name_(table_name_ + "_data"),
      idx_table_name_(table_name_ + "_idx"),
      content_table_name_(table_name_ + "_content"),
      docsize_table_name_(table_name_ + "_docsize"),
      config_table_name_(table_name_ + "_config"),
      col_names_(std::move(col_names)),
      unindexed_(std::move(unindexed)),
      tokenizer_(std::move(tokenizer)),
      options_(std::move(options)) {
  data_.col_token_totals.assign(col_names_.size(), 0U);
  schema_.without_rowid = false;
  for (const std::string& name : col_names_) {
    schema_.columns.push_back(VirtualTableColumnSpec{
        .name = name,
        .declared_type = std::nullopt,
        .collation_name = "BINARY",
        .hidden = false,
    });
  }
  schema_.columns.push_back(VirtualTableColumnSpec{
      .name = table_name_,
      .declared_type = std::nullopt,
      .collation_name = "BINARY",
      .hidden = true,
  });
  schema_.columns.push_back(VirtualTableColumnSpec{
      .name = "rank",
      .declared_type = std::nullopt,
      .collation_name = "BINARY",
      .hidden = true,
  });
}

std::vector<VirtualTableShadowWriteOp> Fts5Table::TakeShadowWriteOps() {
  std::vector<VirtualTableShadowWriteOp> out = std::move(shadow_ops_);
  shadow_ops_.clear();
  return out;
}

// LIFO capacity invariant guarantees postings.insert() and entries.insert() stay within existing
// vector capacity without reallocating (proven under ScopedOomBudget{0} in jsonb_fts5_oom_test).
// NOLINTNEXTLINE(bugprone-exception-escape)
void Fts5Table::ApplyUndoEntry(UndoEntry& entry) noexcept {
  if (auto* u = std::get_if<RowMutationUndo>(&entry)) {
    data_.total_docs = u->old_total_docs;
    data_.col_token_totals = std::move(u->old_col_token_totals);
    data_.next_rowid = u->old_next_rowid;
    data_.averages_dirty = u->old_averages_dirty;
    if (u->docs_touched) {
      data_.docs.erase(u->rowid);
      if (!u->old_doc_node.empty()) {
        data_.docs.insert(std::move(u->old_doc_node));
      }
    }
    if (u->doc_sizes_touched) {
      data_.doc_sizes.erase(u->rowid);
      if (!u->old_doc_size_node.empty()) {
        data_.doc_sizes.insert(std::move(u->old_doc_size_node));
      }
    }
    for (std::size_t i = u->index_entries.size(); i > 0U; --i) {
      IndexTermUndo& e = u->index_entries[i - 1U];
      if (!e.extracted_node.empty()) {
        data_.index.insert(std::move(e.extracted_node));
        continue;
      }
      const auto it = data_.index.find(e.term);
      if (it == data_.index.end()) {
        continue;
      }
      auto& postings = it->second;
      const auto lo = std::ranges::lower_bound(
          postings, u->rowid, std::less<>{}, [](const Fts5Posting& p) noexcept { return p.rowid; });
      const auto hi =
          std::ranges::upper_bound(lo, postings.end(), u->rowid, std::less<>{},
                                   [](const Fts5Posting& p) noexcept { return p.rowid; });
      if (e.old_postings.empty()) {
        postings.erase(lo, hi);
        if (postings.empty()) {
          data_.index.erase(it);
        }
      } else {
        const auto ins_pos = postings.erase(lo, hi);
        postings.insert(ins_pos, e.old_postings.begin(), e.old_postings.end());
      }
    }
    for (std::size_t i = u->pending_entries.size(); i > 0U; --i) {
      PendingDeltaUndo& e = u->pending_entries[i - 1U];
      if (!e.extracted_node.empty()) {
        data_.pending_delta.insert(std::move(e.extracted_node));
        continue;
      }
      const auto it = data_.pending_delta.find(e.key);
      if (it == data_.pending_delta.end()) {
        continue;
      }
      auto& entries = it->second;
      const auto e_it =
          std::ranges::lower_bound(entries, u->rowid, std::less<>{},
                                   [](const Fts5DocPosEntry& d) noexcept { return d.rowid; });
      if (!e.old_entry.has_value()) {
        if (e_it != entries.end() && e_it->rowid == u->rowid) {
          entries.erase(e_it);
        }
        if (entries.empty()) {
          data_.pending_delta.erase(it);
        }
      } else {
        if (e_it != entries.end() && e_it->rowid == u->rowid) {
          *e_it = std::move(*e.old_entry);
        } else {
          entries.insert(e_it, std::move(*e.old_entry));
        }
      }
    }
    return;
  }
  if (auto* u = std::get_if<FlushPendingUndo>(&entry)) {
    if (u->added_segid.has_value()) {
      const auto seg_node = data_.segments.extract(*u->added_segid);
      if (!seg_node.empty()) {
        data_.pending_delta.swap(seg_node.mapped());
      }
    } else if (u->moved_pending_delta != nullptr) {
      data_.pending_delta.swap(*u->moved_pending_delta);
    }
    data_.structure = std::move(u->old_structure);
    data_.averages_dirty = u->old_averages_dirty;
    return;
  }
  if (auto* u = std::get_if<SegmentMergeUndo>(&entry)) {
    if (u->added_segid.has_value()) {
      data_.segments.erase(*u->added_segid);
    }
    for (auto& node : u->removed_segments) {
      if (!node.empty()) {
        data_.segments.insert(std::move(node));
      }
    }
    data_.structure = std::move(u->old_structure);
    data_.averages_dirty = u->old_averages_dirty;
    return;
  }
  if (auto* u = std::get_if<OptimizeUndo>(&entry)) {
    if (u->old_pending_delta != nullptr) {
      data_.pending_delta.swap(*u->old_pending_delta);
    }
    if (u->old_segments != nullptr) {
      data_.segments.swap(*u->old_segments);
    }
    data_.structure = std::move(u->old_structure);
    data_.averages_dirty = u->old_averages_dirty;
    data_.persisted_integrity_error = std::move(u->old_persisted_integrity_error);
    data_.strict_orphan_error = std::move(u->old_strict_orphan_error);
    return;
  }
  if (auto* u = std::get_if<TableResetUndo>(&entry)) {
    if (u->old_index != nullptr) {
      data_.index.swap(*u->old_index);
    }
    if (u->old_doc_sizes != nullptr) {
      data_.doc_sizes.swap(*u->old_doc_sizes);
    }
    if (u->old_segments != nullptr) {
      data_.segments.swap(*u->old_segments);
    }
    if (u->old_pending_delta != nullptr) {
      data_.pending_delta.swap(*u->old_pending_delta);
    }
    for (auto& saved : u->old_doc_tokens) {
      if (const auto it = data_.docs.find(saved.rowid); it != data_.docs.end()) {
        it->second.tokens = std::move(saved.old_tokens);
        it->second.total_tokens = saved.old_total_tokens;
      }
    }
    data_.structure = std::move(u->old_structure);
    data_.total_docs = u->old_total_docs;
    data_.col_token_totals = std::move(u->old_col_token_totals);
    data_.averages_dirty = u->old_averages_dirty;
    data_.load_corruption_error = std::move(u->old_load_corruption_error);
    data_.persisted_integrity_error = std::move(u->old_persisted_integrity_error);
    data_.strict_orphan_error = std::move(u->old_strict_orphan_error);
    return;
  }
  if (const auto* u = std::get_if<AveragesDirtyUndo>(&entry)) {
    data_.averages_dirty = u->old_averages_dirty;
    return;
  }
  if (auto* u = std::get_if<ConfigUndo>(&entry)) {
    data_.config = std::move(u->old_config);
    data_.structure.cookie = u->old_cookie;
    return;
  }
  if (auto* u = std::get_if<ExternalContentUndo>(&entry)) {
    if (u->old_docs != nullptr) {
      data_.docs.swap(*u->old_docs);
    }
    data_.next_rowid = u->old_next_rowid;
    data_.external_content_exists = u->old_exists;
    data_.external_content_error = std::move(u->old_error);
  }
}

void Fts5Table::UnwindUndoLog(std::size_t target_size) noexcept {
  while (undo_log_.size() > target_size) {
    ApplyUndoEntry(undo_log_.back());
    undo_log_.pop_back();
  }
}

Fts5Table::RowMutationUndo* Fts5Table::BeginRowMutationUndo(std::int64_t rowid) {
  if (!in_transaction_) {
    return nullptr;
  }
  RowMutationUndo rec{};
  rec.rowid = rowid;
  rec.old_total_docs = data_.total_docs;
  rec.old_col_token_totals = data_.col_token_totals;
  rec.old_next_rowid = data_.next_rowid;
  rec.old_averages_dirty = data_.averages_dirty;
  undo_log_.emplace_back(std::move(rec));
  return &std::get<RowMutationUndo>(undo_log_.back());
}

Status Fts5Table::Begin() {
  in_transaction_ = true;
  return {};
}

Status Fts5Table::Commit() {
  in_transaction_ = false;
  undo_log_.clear();
  savepoints_.clear();
  return {};
}

Status Fts5Table::Rollback() {
  UnwindUndoLog(0U);
  in_transaction_ = false;
  savepoints_.clear();
  shadow_ops_.clear();
  return {};
}

Status Fts5Table::Savepoint(int savepoint_id) try {
  in_transaction_ = true;
  savepoints_.reserve(savepoints_.size() + 1U);
  std::erase_if(savepoints_, [savepoint_id](const SavepointEntry& sp) noexcept {
    return sp.id == savepoint_id;
  });
  savepoints_.push_back(SavepointEntry{
      .id = savepoint_id,
      .undo_log_size = undo_log_.size(),
      .shadow_ops_size = shadow_ops_.size(),
  });
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Fts5Table::Release(int savepoint_id) {
  if (savepoint_id < 0) {
    std::erase_if(savepoints_, [&](const SavepointEntry& sp) { return sp.id == savepoint_id; });
    return {};
  }
  std::erase_if(savepoints_, [&](const SavepointEntry& sp) { return sp.id >= savepoint_id; });
  return {};
}

Status Fts5Table::RollbackTo(int savepoint_id) {
  for (std::size_t idx = savepoints_.size(); idx > 0U; --idx) {
    if (savepoints_[idx - 1U].id == savepoint_id) {
      const std::size_t target_undo = savepoints_[idx - 1U].undo_log_size;
      const std::size_t target_shadow = savepoints_[idx - 1U].shadow_ops_size;
      if (shadow_ops_.size() > target_shadow) {
        shadow_ops_.resize(target_shadow);
      }
      if (undo_log_.size() > target_undo) {
        UnwindUndoLog(target_undo);
      }
      if (savepoint_id < 0) {
        savepoints_.resize(idx - 1U);
      } else {
        savepoints_.resize(idx);
      }
      return {};
    }
  }
  return {};
}

Status Fts5Table::BestIndex(VirtualTableIndexInfo& info) {
  const auto num_user_cols = static_cast<int>(col_names_.size());
  const int hidden_tbl_col = num_user_cols;
  const int rank_col = num_user_cols + 1;

  info.constraint_usage.assign(info.constraints.size(), VirtualTableConstraintUsage{});
  bool has_any_match_constraint = false;
  int usable_match_count = 0;
  int match_idx = -1;
  int match_col = -1;
  int rowid_eq_idx = -1;
  for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
    const auto& c = info.constraints[i];
    const bool is_match_op =
        (c.op == VirtualTableConstraintOp::Match && c.column >= 0 && c.column <= hidden_tbl_col) ||
        (c.op == VirtualTableConstraintOp::Eq && c.column == hidden_tbl_col);
    if (is_match_op) {
      has_any_match_constraint = true;
      if (!c.usable) {
        continue;
      }
      ++usable_match_count;
      if (match_idx < 0) {
        match_idx = static_cast<int>(i);
        match_col = (c.column == hidden_tbl_col) ? -1 : c.column;
      }
      continue;
    }
    if (!c.usable) {
      continue;
    }
    if (c.op == VirtualTableConstraintOp::Eq && c.column == -1 && rowid_eq_idx < 0) {
      rowid_eq_idx = static_cast<int>(i);
    }
  }

  if (has_any_match_constraint && match_idx < 0) {
    return std::unexpected(Error::Create(ErrorCode::Constraint,
                                         "fts5: MATCH constraint not usable in this join order"));
  }
  if (usable_match_count > 1) {
    return std::unexpected(
        Error::Create(ErrorCode::Constraint, "fts5: multiple MATCH constraints are not supported"));
  }

  std::uint32_t flags = kFts5ScanAll;
  if (match_idx >= 0) {
    flags |= kFts5ScanMatch;
    info.constraint_usage[static_cast<std::size_t>(match_idx)].argv_index = 1;
    info.constraint_usage[static_cast<std::size_t>(match_idx)].omit = true;
    info.idx_str = std::to_string(match_col);
    info.estimated_cost = 1.0;
    info.estimated_rows = 10;
  } else if (rowid_eq_idx >= 0) {
    flags |= kFts5ScanRowidEq;
    info.constraint_usage[static_cast<std::size_t>(rowid_eq_idx)].argv_index = 1;
    info.constraint_usage[static_cast<std::size_t>(rowid_eq_idx)].omit = true;
    info.estimated_cost = 2.0;
    info.estimated_rows = 1;
    info.idx_flags |= kVirtualTableScanUnique;
  } else {
    const std::uint64_t est = std::max<std::uint64_t>(1U, data_.total_docs);
    info.estimated_cost = static_cast<double>(est) * 5.0;
    info.estimated_rows = static_cast<std::int64_t>(est);
  }

  if (info.order_by.size() == 1U) {
    if (info.order_by[0].column == rank_col) {
      flags |= info.order_by[0].desc ? kFts5OrderRankDesc : kFts5OrderRankAsc;
      info.order_by_consumed = true;
    } else if (info.order_by[0].column == -1 && (flags & kFts5ScanMatch) == 0U) {
      if (info.order_by[0].desc) {
        flags |= kFts5OrderRowidDesc;
      }
      info.order_by_consumed = true;
    }
  }
  info.idx_num = static_cast<int>(flags);
  return {};
}

Result<std::int64_t> Fts5Table::Update(const VirtualTableUpdateRequest& req) try {
  in_transaction_ = true;
  struct UpdateRollbackGuard {
    Fts5Table& self;
    std::size_t undo_mark = 0U;
    std::size_t shadow_mark = 0U;
    bool armed = true;

    ~UpdateRollbackGuard() noexcept {
      if (!armed) {
        return;
      }
      while (self.shadow_ops_.size() > shadow_mark) {
        self.shadow_ops_.pop_back();
      }
      if (self.undo_log_.size() > undo_mark) {
        self.UnwindUndoLog(undo_mark);
      }
    }
  };
  UpdateRollbackGuard rollback_guard{
      .self = *this,
      .undo_mark = undo_log_.size(),
      .shadow_mark = shadow_ops_.size(),
      .armed = true,
  };
  const auto finish_ok = [&](std::int64_t rid) noexcept -> Result<std::int64_t> {
    rollback_guard.armed = false;
    return rid;
  };
  const std::size_t num_user_cols = col_names_.size();
  const std::size_t hidden_tbl_col = num_user_cols;
  const std::size_t rank_col = num_user_cols + 1U;

  // 1. Regular DELETE FROM t ...
  if (req.kind == VirtualTableUpdateRequest::Kind::Delete) {
    if (data_.load_corruption_error.has_value()) {
      return std::unexpected(*data_.load_corruption_error);
    }
    if (options_.content_mode == Fts5ContentMode::Contentless) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "cannot DELETE from contentless fts5 table: " + table_name_));
    }
    if (!req.old_rowid.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "DELETE requires rowid"));
    }
    RemoveDocument(*req.old_rowid);
    if (options_.content_mode == Fts5ContentMode::Internal) {
      shadow_ops_.push_back(VirtualTableShadowWriteOp{
          .target_table = content_table_name_,
          .kind = VirtualTableShadowWriteOp::Kind::Delete,
          .rowid = *req.old_rowid,
          .columns = {},
      });
    }
    if (options_.columnsize) {
      shadow_ops_.push_back(VirtualTableShadowWriteOp{
          .target_table = docsize_table_name_,
          .kind = VirtualTableShadowWriteOp::Kind::Delete,
          .rowid = *req.old_rowid,
          .columns = {},
      });
    }
    return finish_ok(*req.old_rowid);
  }

  // 2. Special FTS5 commands: INSERT INTO t(t [, rank | rowid, c0...]) VALUES(...)
  if (req.kind == VirtualTableUpdateRequest::Kind::Insert &&
      req.column_values.size() > hidden_tbl_col &&
      req.column_values[hidden_tbl_col].type() != SqlValueType::Null) {
    const std::string cmd = SqlValueToFts5Text(req.column_values[hidden_tbl_col]);
    const SqlValue rank_arg =
        req.column_values.size() > rank_col ? req.column_values[rank_col].Clone() : SqlValue{};

    if (EqualAsciiCaseInsensitive(cmd, "rebuild")) {
      if (auto st = RunRebuildCommand(); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return finish_ok(0);
    }
    if (EqualAsciiCaseInsensitive(cmd, "delete-all")) {
      if (auto st = RunDeleteAllCommand(); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return finish_ok(0);
    }
    if (EqualAsciiCaseInsensitive(cmd, "delete")) {
      if (data_.load_corruption_error.has_value()) {
        return std::unexpected(*data_.load_corruption_error);
      }
      if (options_.content_mode == Fts5ContentMode::Internal) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic,
            "'delete' may only be used with a contentless or external content fts5 table"));
      }
      if (!req.new_rowid.has_value()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "'delete' command requires rowid"));
      }
      std::vector<SqlValue> old_vals;
      old_vals.resize(num_user_cols);
      for (std::size_t c = 0U; c < num_user_cols && c < req.column_values.size(); ++c) {
        old_vals[c] = req.column_values[c].Clone();
      }
      RemoveContentlessDocument(*req.new_rowid, old_vals);
      if (options_.columnsize) {
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .target_table = docsize_table_name_,
            .kind = VirtualTableShadowWriteOp::Kind::Delete,
            .rowid = *req.new_rowid,
            .columns = {},
        });
      }
      return finish_ok(*req.new_rowid);
    }
    if (EqualAsciiCaseInsensitive(cmd, "optimize")) {
      if (data_.load_corruption_error.has_value()) {
        return std::unexpected(*data_.load_corruption_error);
      }
      if (auto st = RunOptimizeCommand(); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return finish_ok(0);
    }
    if (EqualAsciiCaseInsensitive(cmd, "merge")) {
      if (data_.load_corruption_error.has_value()) {
        return std::unexpected(*data_.load_corruption_error);
      }
      const auto n_pages = TryExtractFts5ConfigInt(rank_arg);
      if (!n_pages.has_value()) {
        return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
      }
      if (auto st = RunMergeCommand(*n_pages); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return finish_ok(0);
    }
    if (EqualAsciiCaseInsensitive(cmd, "integrity-check")) {
      bool strict_check = false;
      if (rank_arg.type() != SqlValueType::Null) {
        if (const auto iv = TryExtractFts5ConfigInt(rank_arg); iv.has_value()) {
          strict_check = (*iv != 0);
        }
      }
      if (auto st = RunIntegrityCheckCommand(strict_check); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return finish_ok(0);
    }
    if (EqualAsciiCaseInsensitive(cmd, "pgsz") || EqualAsciiCaseInsensitive(cmd, "automerge") ||
        EqualAsciiCaseInsensitive(cmd, "crisismerge") ||
        EqualAsciiCaseInsensitive(cmd, "usermerge") ||
        EqualAsciiCaseInsensitive(cmd, "deletemerge") ||
        EqualAsciiCaseInsensitive(cmd, "secure-delete") || EqualAsciiCaseInsensitive(cmd, "rank")) {
      if (data_.load_corruption_error.has_value()) {
        return std::unexpected(*data_.load_corruption_error);
      }
      if (auto st = RunConfigCommand(cmd, rank_arg); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return finish_ok(0);
    }
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "SQL logic error: unknown fts5 command: " + cmd));
  }

  if (data_.load_corruption_error.has_value()) {
    return std::unexpected(*data_.load_corruption_error);
  }

  const auto has_rowid_conflict = [&](std::int64_t rid) noexcept -> bool {
    if (options_.content_mode == Fts5ContentMode::Internal) {
      return data_.docs.contains(rid);
    }
    if (options_.columnsize) {
      return data_.doc_sizes.contains(rid);
    }
    return false;
  };

  std::int64_t target_rowid = 0;
  if (req.kind == VirtualTableUpdateRequest::Kind::Update) {
    if (options_.content_mode == Fts5ContentMode::Contentless) {
      return std::unexpected(Error::Create(ErrorCode::Generic,
                                           "cannot UPDATE contentless fts5 table: " + table_name_));
    }
    if (!req.old_rowid.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "UPDATE requires old rowid"));
    }
    target_rowid = req.new_rowid.value_or(*req.old_rowid);
    if (target_rowid != *req.old_rowid && has_rowid_conflict(target_rowid)) {
      if (req.on_conflict == VirtualTableConflictAction::Ignore) {
        return finish_ok(*req.old_rowid);
      }
      if (req.on_conflict != VirtualTableConflictAction::Replace) {
        return std::unexpected(
            Error::Create(ErrorCode::Constraint, "UNIQUE constraint failed: rowid"));
      }
      RemoveDocument(target_rowid);
      if (options_.content_mode == Fts5ContentMode::Internal) {
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .target_table = content_table_name_,
            .kind = VirtualTableShadowWriteOp::Kind::Delete,
            .rowid = target_rowid,
            .columns = {},
        });
      }
      if (options_.columnsize) {
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .target_table = docsize_table_name_,
            .kind = VirtualTableShadowWriteOp::Kind::Delete,
            .rowid = target_rowid,
            .columns = {},
        });
      }
    }
    RemoveDocument(*req.old_rowid);
    if (target_rowid != *req.old_rowid) {
      if (options_.content_mode == Fts5ContentMode::Internal) {
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .target_table = content_table_name_,
            .kind = VirtualTableShadowWriteOp::Kind::Delete,
            .rowid = *req.old_rowid,
            .columns = {},
        });
      }
      if (options_.columnsize) {
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .target_table = docsize_table_name_,
            .kind = VirtualTableShadowWriteOp::Kind::Delete,
            .rowid = *req.old_rowid,
            .columns = {},
        });
      }
    }
  } else {
    if (req.new_rowid.has_value()) {
      target_rowid = *req.new_rowid;
      if (has_rowid_conflict(target_rowid)) {
        if (req.on_conflict == VirtualTableConflictAction::Ignore) {
          return finish_ok(target_rowid);
        }
        if (req.on_conflict != VirtualTableConflictAction::Replace) {
          return std::unexpected(
              Error::Create(ErrorCode::Constraint, "UNIQUE constraint failed: rowid"));
        }
        if (options_.content_mode == Fts5ContentMode::Internal ||
            options_.content_mode == Fts5ContentMode::External) {
          RemoveDocument(target_rowid);
        } else {
          return std::unexpected(
              Error::Create(ErrorCode::Constraint, "UNIQUE constraint failed: rowid"));
        }
      }
    } else {
      target_rowid = data_.next_rowid;
      while (has_rowid_conflict(target_rowid)) {
        if (target_rowid == (std::numeric_limits<std::int64_t>::max)()) {
          return std::unexpected(Error::Create(ErrorCode::Full, "database or disk is full"));
        }
        ++target_rowid;
      }
    }
  }

  std::vector<SqlValue> user_vals;
  user_vals.resize(num_user_cols);
  for (std::size_t c = 0U; c < num_user_cols && c < req.column_values.size(); ++c) {
    user_vals[c] = req.column_values[c].Clone();
  }

  std::vector<SqlValue> persisted_vals;
  if (options_.content_mode == Fts5ContentMode::Internal) {
    persisted_vals.reserve(num_user_cols);
    for (const SqlValue& v : user_vals) {
      persisted_vals.push_back(v.Clone());
    }
  }

  std::vector<std::uint32_t> doc_col_counts;
  IndexDocument(target_rowid, std::move(user_vals), doc_col_counts);

  if (options_.content_mode == Fts5ContentMode::Internal) {
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = content_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::Upsert,
        .rowid = target_rowid,
        .columns = std::move(persisted_vals),
    });
  }
  if (options_.columnsize) {
    auto encoded_sz = EncodeFts5DocsizeRecord(doc_col_counts);
    if (!encoded_sz.has_value()) {
      return std::unexpected(std::move(encoded_sz.error()));
    }
    std::vector<SqlValue> sz_cols;
    sz_cols.push_back(SqlValue::Blob(std::move(*encoded_sz)));
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = docsize_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::Upsert,
        .rowid = target_rowid,
        .columns = std::move(sz_cols),
    });
  }
  return finish_ok(target_rowid);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<std::unique_ptr<VirtualTableCursor>> Fts5Table::OpenCursor() {
  try {
    return std::make_unique<Fts5Cursor>(shared_from_this());
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void Fts5Table::AddTokensToLiveIndex(std::int64_t rowid,
                                     std::span<const std::vector<Fts5Token>> col_tokens,
                                     RowMutationUndo* undo) {
  std::set<std::string_view> logged_terms;
  for (std::size_t c = 0U; c < col_tokens.size(); ++c) {
    if (unindexed_[c]) {
      continue;
    }
    for (const Fts5Token& tok : col_tokens[c]) {
      if (undo != nullptr && logged_terms.insert(tok.term).second) {
        IndexTermUndo rec{};
        rec.term = tok.term;
        const auto existing_it = data_.index.find(tok.term);
        if (existing_it != data_.index.end()) {
          const auto& existing = existing_it->second;
          const auto lo =
              std::ranges::lower_bound(existing, rowid, std::less<>{},
                                       [](const Fts5Posting& p) noexcept { return p.rowid; });
          const auto hi =
              std::ranges::upper_bound(lo, existing.end(), rowid, std::less<>{},
                                       [](const Fts5Posting& p) noexcept { return p.rowid; });
          if (lo != hi) {
            rec.old_postings.assign(lo, hi);
          }
        }
        undo->index_entries.push_back(std::move(rec));
      }
      auto& postings = data_.index[tok.term];
      const Fts5Posting entry{
          .rowid = rowid,
          .col_index =
              (options_.detail == Fts5DetailMode::None) ? 0U : static_cast<std::uint32_t>(c),
          .position = (options_.detail == Fts5DetailMode::Full) ? tok.position : 0U,
      };
      const auto pos = std::ranges::lower_bound(
          postings, entry, [](const Fts5Posting& a, const Fts5Posting& b) noexcept {
            if (a.rowid != b.rowid) {
              return a.rowid < b.rowid;
            }
            if (a.col_index != b.col_index) {
              return a.col_index < b.col_index;
            }
            return a.position < b.position;
          });
      if (options_.detail != Fts5DetailMode::Full && pos != postings.end() &&
          pos->rowid == entry.rowid && pos->col_index == entry.col_index) {
        continue;
      }
      postings.insert(pos, entry);
    }
  }
}

void Fts5Table::RemoveTokensFromLiveIndex(std::int64_t rowid,
                                          std::span<const std::vector<Fts5Token>> col_tokens,
                                          RowMutationUndo* undo) {
  std::set<std::string_view> unique_terms;
  for (std::size_t c = 0U; c < col_tokens.size(); ++c) {
    if (unindexed_[c]) {
      continue;
    }
    for (const Fts5Token& tok : col_tokens[c]) {
      unique_terms.insert(tok.term);
    }
  }
  if (undo != nullptr) {
    undo->index_entries.reserve(undo->index_entries.size() + unique_terms.size());
  }
  for (const std::string_view term : unique_terms) {
    const auto idx_it = data_.index.find(term);
    if (idx_it == data_.index.end()) {
      continue;
    }
    auto& postings = idx_it->second;
    const auto lo = std::ranges::lower_bound(postings, rowid, std::less<>{},
                                             [](const Fts5Posting& p) noexcept { return p.rowid; });
    const auto hi = std::ranges::upper_bound(lo, postings.end(), rowid, std::less<>{},
                                             [](const Fts5Posting& p) noexcept { return p.rowid; });
    if (lo == hi) {
      continue;
    }
    if (lo == postings.begin() && hi == postings.end()) {
      if (undo != nullptr) {
        IndexTermUndo rec{};
        rec.extracted_node = data_.index.extract(idx_it);
        undo->index_entries.push_back(std::move(rec));
      } else {
        data_.index.erase(idx_it);
      }
      continue;
    }
    if (undo != nullptr) {
      IndexTermUndo rec{};
      rec.term = std::string{term};
      rec.old_postings.assign(lo, hi);
      undo->index_entries.push_back(std::move(rec));
    }
    postings.erase(lo, hi);
  }
}

bool Fts5Table::HasCommittedLivePosting(std::string_view prefixed_term,
                                        std::int64_t rowid) const noexcept {
  for (const Fts5LevelDesc& lvl : data_.structure.levels) {
    for (const Fts5SegmentDesc& seg : std::views::reverse(lvl.segments)) {
      const auto seg_it = data_.segments.find(seg.segid);
      if (seg_it == data_.segments.end()) {
        continue;
      }
      const auto term_it = seg_it->second.find(prefixed_term);
      if (term_it == seg_it->second.end()) {
        continue;
      }
      const auto& entries = term_it->second;
      const auto e_it = std::ranges::lower_bound(
          entries, rowid, std::less<>{}, [](const Fts5DocPosEntry& e) noexcept { return e.rowid; });
      if (e_it != entries.end() && e_it->rowid == rowid) {
        if (e_it->has_payload) {
          return true;
        }
        if (e_it->is_delete) {
          return false;
        }
      }
    }
  }
  return false;
}

void Fts5Table::RecordPendingInsert(std::int64_t rowid,
                                    std::span<const std::vector<Fts5Token>> col_tokens,
                                    RowMutationUndo* undo) {
  Fts5DocTermPositions doc_map =
      BuildDocumentSegmentTermMap(col_tokens, unindexed_, options_.detail, options_.prefix_lengths);
  if (undo != nullptr) {
    undo->pending_entries.reserve(undo->pending_entries.size() + doc_map.size());
  }
  for (auto& [key, positions] : doc_map) {
    const auto it = data_.pending_delta.find(key);
    if (it != data_.pending_delta.end()) {
      auto& entries = it->second;
      const auto e_it = std::ranges::lower_bound(
          entries, rowid, std::less<>{}, [](const Fts5DocPosEntry& e) noexcept { return e.rowid; });
      if (e_it != entries.end() && e_it->rowid == rowid) {
        if (undo != nullptr) {
          PendingDeltaUndo rec{};
          rec.key = key;
          rec.old_entry = Fts5DocPosEntry{
              .rowid = e_it->rowid,
              .is_delete = e_it->is_delete,
              .has_payload = e_it->has_payload,
              .positions = std::move(e_it->positions),
          };
          undo->pending_entries.push_back(std::move(rec));
        }
        e_it->has_payload = true;
        e_it->positions = std::move(positions);
      } else {
        if (undo != nullptr) {
          PendingDeltaUndo rec{};
          rec.key = key;
          undo->pending_entries.push_back(std::move(rec));
        }
        entries.insert(e_it, Fts5DocPosEntry{
                                 .rowid = rowid,
                                 .is_delete = false,
                                 .has_payload = true,
                                 .positions = std::move(positions),
                             });
      }
      continue;
    }
    if (undo != nullptr) {
      PendingDeltaUndo rec{};
      rec.key = key;
      undo->pending_entries.push_back(std::move(rec));
    }
    auto& entries = data_.pending_delta[key];
    entries.push_back(Fts5DocPosEntry{
        .rowid = rowid,
        .is_delete = false,
        .has_payload = true,
        .positions = std::move(positions),
    });
  }
}

void Fts5Table::RecordPendingDelete(std::int64_t rowid,
                                    std::span<const std::vector<Fts5Token>> col_tokens,
                                    RowMutationUndo* undo) {
  std::set<std::string> terms;
  std::string scratch;
  for (std::size_t c = 0U; c < col_tokens.size(); ++c) {
    if (unindexed_[c]) {
      continue;
    }
    for (const Fts5Token& tok : col_tokens[c]) {
      scratch.clear();
      scratch.push_back('0');
      scratch.append(tok.term);
      terms.insert(scratch);
      for (std::size_t p = 0U; p < options_.prefix_lengths.size(); ++p) {
        if (const auto pref = TruncateUtf8Codepoints(tok.term, options_.prefix_lengths[p]);
            pref.has_value()) {
          scratch.clear();
          scratch.push_back(static_cast<char>('1' + p));
          scratch.append(*pref);
          terms.insert(scratch);
        }
      }
    }
  }

  if (undo != nullptr) {
    undo->pending_entries.reserve(undo->pending_entries.size() + terms.size());
  }
  for (const std::string& key : terms) {
    const bool committed = HasCommittedLivePosting(key, rowid);
    const auto it = data_.pending_delta.find(key);
    if (!committed) {
      if (it == data_.pending_delta.end()) {
        continue;
      }
      auto& entries = it->second;
      const auto e_it = std::ranges::lower_bound(
          entries, rowid, std::less<>{}, [](const Fts5DocPosEntry& e) noexcept { return e.rowid; });
      if (e_it == entries.end() || e_it->rowid != rowid) {
        continue;
      }
      if (entries.size() == 1U) {
        if (undo != nullptr) {
          PendingDeltaUndo rec{};
          rec.extracted_node = data_.pending_delta.extract(it);
          undo->pending_entries.push_back(std::move(rec));
        } else {
          data_.pending_delta.erase(it);
        }
      } else {
        if (undo != nullptr) {
          PendingDeltaUndo rec{};
          rec.key = key;
          rec.old_entry = std::move(*e_it);
          undo->pending_entries.push_back(std::move(rec));
        }
        entries.erase(e_it);
      }
      continue;
    }
    if (it != data_.pending_delta.end()) {
      auto& entries = it->second;
      const auto e_it = std::ranges::lower_bound(
          entries, rowid, std::less<>{}, [](const Fts5DocPosEntry& e) noexcept { return e.rowid; });
      if (e_it != entries.end() && e_it->rowid == rowid) {
        if (undo != nullptr) {
          PendingDeltaUndo rec{};
          rec.key = key;
          rec.old_entry = Fts5DocPosEntry{
              .rowid = e_it->rowid,
              .is_delete = e_it->is_delete,
              .has_payload = e_it->has_payload,
              .positions = std::move(e_it->positions),
          };
          undo->pending_entries.push_back(std::move(rec));
        }
        e_it->is_delete = true;
        e_it->has_payload = false;
        e_it->positions.clear();
      } else {
        if (undo != nullptr) {
          PendingDeltaUndo rec{};
          rec.key = key;
          undo->pending_entries.push_back(std::move(rec));
        }
        entries.insert(e_it, Fts5DocPosEntry{
                                 .rowid = rowid,
                                 .is_delete = true,
                                 .has_payload = false,
                                 .positions = {},
                             });
      }
      continue;
    }
    if (undo != nullptr) {
      PendingDeltaUndo rec{};
      rec.key = key;
      undo->pending_entries.push_back(std::move(rec));
    }
    auto& entries = data_.pending_delta[key];
    entries.push_back(Fts5DocPosEntry{
        .rowid = rowid,
        .is_delete = true,
        .has_payload = false,
        .positions = {},
    });
  }
}

void Fts5Table::IndexDocument(std::int64_t rowid, std::vector<SqlValue> values,
                              std::vector<std::uint32_t>& col_counts_out) {
  const std::size_t num_cols = col_names_.size();
  col_counts_out.assign(num_cols, 0U);
  std::vector<std::vector<Fts5Token>> col_tokens(num_cols);
  std::uint32_t total_toks = 0U;
  for (std::size_t c = 0U; c < num_cols; ++c) {
    const std::string text = SqlValueToFts5Text(values[c]);
    auto toks = TokenizeFts5Text(tokenizer_, text);
    if (!unindexed_[c]) {
      const auto cnt = static_cast<std::uint32_t>(toks.size());
      col_counts_out[c] = cnt;
      total_toks += cnt;
    }
    col_tokens[c] = std::move(toks);
  }

  RowMutationUndo* undo = BeginRowMutationUndo(rowid);
  if (rowid >= data_.next_rowid && rowid < (std::numeric_limits<std::int64_t>::max)()) {
    data_.next_rowid = rowid + 1;
  }
  for (std::size_t c = 0U; c < num_cols; ++c) {
    if (!unindexed_[c]) {
      data_.col_token_totals[c] += col_counts_out[c];
    }
  }
  ++data_.total_docs;
  data_.averages_dirty = true;

  AddTokensToLiveIndex(rowid, col_tokens, undo);
  RecordPendingInsert(rowid, col_tokens, undo);
  if (options_.columnsize) {
    if (undo != nullptr) {
      undo->doc_sizes_touched = true;
      undo->old_doc_size_node = data_.doc_sizes.extract(rowid);
    }
    data_.doc_sizes.insert_or_assign(rowid, col_counts_out);
  }

  if (options_.content_mode == Fts5ContentMode::Internal) {
    Fts5StoredDoc doc{};
    doc.values = std::move(values);
    doc.tokens = std::move(col_tokens);
    doc.total_tokens = total_toks;
    if (undo != nullptr) {
      undo->docs_touched = true;
      undo->old_doc_node = data_.docs.extract(rowid);
    }
    data_.docs.insert_or_assign(rowid, std::move(doc));
  }
}

void Fts5Table::RemoveDocument(std::int64_t rowid) {
  const auto it = data_.docs.find(rowid);
  if (it == data_.docs.end()) {
    return;
  }
  RowMutationUndo* undo = BeginRowMutationUndo(rowid);
  const Fts5StoredDoc& doc = it->second;
  if (data_.total_docs > 0U) {
    --data_.total_docs;
  }
  for (std::size_t c = 0U; c < doc.tokens.size(); ++c) {
    if (unindexed_[c]) {
      continue;
    }
    const std::uint64_t cnt = doc.tokens[c].size();
    if (data_.col_token_totals[c] >= cnt) {
      data_.col_token_totals[c] -= cnt;
    } else {
      data_.col_token_totals[c] = 0U;
    }
  }
  RemoveTokensFromLiveIndex(rowid, doc.tokens, undo);
  RecordPendingDelete(rowid, doc.tokens, undo);
  if (undo != nullptr) {
    undo->doc_sizes_touched = true;
    undo->old_doc_size_node = data_.doc_sizes.extract(rowid);
  } else {
    data_.doc_sizes.erase(rowid);
  }
  data_.averages_dirty = true;
  if (options_.content_mode == Fts5ContentMode::Internal) {
    if (undo != nullptr) {
      undo->docs_touched = true;
      undo->old_doc_node = data_.docs.extract(it);
    } else {
      data_.docs.erase(it);
    }
  }
}

void Fts5Table::RemoveContentlessDocument(std::int64_t rowid, std::span<const SqlValue> values) {
  const std::size_t num_cols = col_names_.size();
  std::vector<std::vector<Fts5Token>> col_tokens(num_cols);
  for (std::size_t c = 0U; c < num_cols; ++c) {
    const std::string text = c < values.size() ? SqlValueToFts5Text(values[c]) : std::string{};
    col_tokens[c] = TokenizeFts5Text(tokenizer_, text);
  }

  RowMutationUndo* undo = BeginRowMutationUndo(rowid);
  for (std::size_t c = 0U; c < num_cols; ++c) {
    if (!unindexed_[c]) {
      const std::uint64_t cnt = col_tokens[c].size();
      if (data_.col_token_totals[c] >= cnt) {
        data_.col_token_totals[c] -= cnt;
      } else {
        data_.col_token_totals[c] = 0U;
      }
    }
  }
  if (data_.total_docs > 0U) {
    --data_.total_docs;
  }
  RemoveTokensFromLiveIndex(rowid, col_tokens, undo);
  RecordPendingDelete(rowid, col_tokens, undo);
  if (undo != nullptr) {
    undo->doc_sizes_touched = true;
    undo->old_doc_size_node = data_.doc_sizes.extract(rowid);
  } else {
    data_.doc_sizes.erase(rowid);
  }
  data_.averages_dirty = true;
}

std::shared_ptr<VirtualTableModule> CreateFts5Module() { return std::make_shared<Fts5Module>(); }

}  // namespace modern_sqlite::fts5_detail
