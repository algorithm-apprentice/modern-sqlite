#include "fts5_query.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace modern_sqlite::fts5_detail {
namespace {

[[nodiscard]] bool IsAsciiSpace(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

[[nodiscard]] char AsciiLower(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] bool AsciiEqualNoCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < a.size(); ++i) {
    if (AsciiLower(a[i]) != AsciiLower(b[i])) {
      return false;
    }
  }
  return true;
}

enum class QTokKind : std::uint8_t {
  kEof,
  kWord,
  kQuoted,
  kLParen,
  kRParen,
  kLBrace,
  kRBrace,
  kColon,
  kPlus,
  kStar,
  kCaret,
  kMinus,
  kComma,
};

struct QTok {
  QTokKind kind = QTokKind::kEof;
  std::string text{};
};

[[nodiscard]] Result<std::vector<QTok>> LexQuery(std::string_view input) {
  std::vector<QTok> out;
  std::size_t i = 0U;
  while (i < input.size()) {
    while (i < input.size() && IsAsciiSpace(input[i])) {
      ++i;
    }
    if (i >= input.size()) {
      break;
    }
    const char ch = input[i];
    switch (ch) {
      case '(':
        out.push_back(QTok{.kind = QTokKind::kLParen, .text = "("});
        ++i;
        continue;
      case ')':
        out.push_back(QTok{.kind = QTokKind::kRParen, .text = ")"});
        ++i;
        continue;
      case '{':
        out.push_back(QTok{.kind = QTokKind::kLBrace, .text = "{"});
        ++i;
        continue;
      case '}':
        out.push_back(QTok{.kind = QTokKind::kRBrace, .text = "}"});
        ++i;
        continue;
      case ':':
        out.push_back(QTok{.kind = QTokKind::kColon, .text = ":"});
        ++i;
        continue;
      case '+':
        out.push_back(QTok{.kind = QTokKind::kPlus, .text = "+"});
        ++i;
        continue;
      case '*':
        out.push_back(QTok{.kind = QTokKind::kStar, .text = "*"});
        ++i;
        continue;
      case '^':
        out.push_back(QTok{.kind = QTokKind::kCaret, .text = "^"});
        ++i;
        continue;
      case '-':
        out.push_back(QTok{.kind = QTokKind::kMinus, .text = "-"});
        ++i;
        continue;
      case ',':
        out.push_back(QTok{.kind = QTokKind::kComma, .text = ","});
        ++i;
        continue;
      case '"': {
        ++i;
        std::string text;
        bool closed = false;
        while (i < input.size()) {
          if (input[i] == '"') {
            ++i;
            if (i < input.size() && input[i] == '"') {
              text.push_back('"');
              ++i;
              continue;
            }
            closed = true;
            break;
          }
          text.push_back(input[i++]);
        }
        if (!closed) {
          return std::unexpected(
              Error::Create(ErrorCode::kGeneric, "fts5: syntax error near unterminated string"));
        }
        out.push_back(QTok{.kind = QTokKind::kQuoted, .text = std::move(text)});
        continue;
      }
      default: {
        const std::size_t start = i;
        while (i < input.size()) {
          const char c = input[i];
          if (IsAsciiSpace(c) || c == '(' || c == ')' || c == '{' || c == '}' || c == ':' ||
              c == '+' || c == '*' || c == '^' || c == '-' || c == ',' || c == '"') {
            break;
          }
          ++i;
        }
        out.push_back(
            QTok{.kind = QTokKind::kWord, .text = std::string{input.substr(start, i - start)}});
        continue;
      }
    }
  }
  out.push_back(QTok{.kind = QTokKind::kEof, .text = {}});
  return out;
}

[[nodiscard]] std::vector<bool> MakeAllColumnsMask(std::size_t num_columns) {
  std::vector<bool> mask(num_columns, true);
  return mask;
}

[[nodiscard]] std::vector<bool> IntersectMasks(const std::vector<bool>& a,
                                               const std::vector<bool>& b) {
  if (a.empty()) {
    return b;
  }
  if (b.empty()) {
    return a;
  }
  std::vector<bool> out(std::min(a.size(), b.size()), false);
  for (std::size_t i = 0U; i < out.size(); ++i) {
    out[i] = a[i] && b[i];
  }
  return out;
}

void ApplyColumnFilterRecursive(Fts5QueryNode& node, const std::vector<bool>& mask) {
  node.allowed_columns = IntersectMasks(node.allowed_columns, mask);
  if (node.left != nullptr) {
    ApplyColumnFilterRecursive(*node.left, mask);
  }
  if (node.right != nullptr) {
    ApplyColumnFilterRecursive(*node.right, mask);
  }
}

class QueryParser final {
 public:
  QueryParser(std::vector<QTok> tokens, const Fts5TokenizerConfig& tokenizer,
              std::span<const std::string> column_names, std::vector<bool> default_mask)
      : tokens_(std::move(tokens)),
        tokenizer_(tokenizer),
        column_names_(column_names),
        default_mask_(std::move(default_mask)) {}

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> Parse() {
    auto expr = ParseOr();
    if (!expr.has_value()) {
      return expr;
    }
    if (Peek().kind != QTokKind::kEof) {
      return std::unexpected(
          Error::Create(ErrorCode::kGeneric, "fts5: syntax error near \"" + Peek().text + "\""));
    }
    ApplyColumnFilterRecursive(**expr, default_mask_);
    return expr;
  }

 private:
  [[nodiscard]] const QTok& Peek(std::size_t offset = 0U) const noexcept {
    const std::size_t idx = std::min(pos_ + offset, tokens_.size() - 1U);
    return tokens_[idx];
  }

  const QTok& Advance() noexcept {
    const QTok& tok = Peek();
    if (pos_ + 1U < tokens_.size()) {
      ++pos_;
    }
    return tok;
  }

  [[nodiscard]] bool IsKeyword(const QTok& tok, std::string_view kw) const noexcept {
    return tok.kind == QTokKind::kWord && tok.text == kw;
  }

  [[nodiscard]] std::optional<std::size_t> FindColumn(std::string_view name) const noexcept {
    for (std::size_t i = 0U; i < column_names_.size(); ++i) {
      if (AsciiEqualNoCase(column_names_[i], name)) {
        return i;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseOr() {
    auto lhs = ParseAnd();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (IsKeyword(Peek(), "OR")) {
      Advance();
      auto rhs = ParseAnd();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = std::make_unique<Fts5QueryNode>();
      node->kind = Fts5QueryNode::Kind::kOr;
      node->left = std::move(*lhs);
      node->right = std::move(*rhs);
      lhs = std::move(node);
    }
    return lhs;
  }

  [[nodiscard]] bool CanStartPrimary() const noexcept {
    const QTok& t = Peek();
    if (t.kind == QTokKind::kEof || t.kind == QTokKind::kRParen || t.kind == QTokKind::kComma) {
      return false;
    }
    if (IsKeyword(t, "OR") || IsKeyword(t, "AND") || IsKeyword(t, "NOT")) {
      return false;
    }
    return true;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseAnd() {
    auto lhs = ParseNot();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (true) {
      if (IsKeyword(Peek(), "AND")) {
        Advance();
      } else if (!CanStartPrimary()) {
        break;
      }
      auto rhs = ParseNot();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = std::make_unique<Fts5QueryNode>();
      node->kind = Fts5QueryNode::Kind::kAnd;
      node->left = std::move(*lhs);
      node->right = std::move(*rhs);
      lhs = std::move(node);
    }
    return lhs;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseNot() {
    auto lhs = ParseColFilter();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (IsKeyword(Peek(), "NOT")) {
      Advance();
      auto rhs = ParseColFilter();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = std::make_unique<Fts5QueryNode>();
      node->kind = Fts5QueryNode::Kind::kNot;
      node->left = std::move(*lhs);
      node->right = std::move(*rhs);
      lhs = std::move(node);
    }
    return lhs;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseColFilter() {
    bool negate_cols = false;
    std::optional<std::vector<bool>> filter_mask;

    const std::size_t saved = pos_;
    if (Peek().kind == QTokKind::kMinus) {
      negate_cols = true;
      Advance();
    }
    if (Peek().kind == QTokKind::kLBrace) {
      Advance();
      std::vector<bool> mask(column_names_.size(), negate_cols);
      bool any = false;
      while (Peek().kind == QTokKind::kWord || Peek().kind == QTokKind::kQuoted) {
        const QTok& col_tok = Advance();
        const auto col_idx = FindColumn(col_tok.text);
        if (!col_idx.has_value()) {
          return std::unexpected(
              Error::Create(ErrorCode::kGeneric, "no such column: " + col_tok.text));
        }
        mask[*col_idx] = !negate_cols;
        any = true;
      }
      if (!any || Peek().kind != QTokKind::kRBrace) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "fts5: syntax error in column filter"));
      }
      Advance();
      if (Peek().kind != QTokKind::kColon) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "fts5: expected ':' after column filter"));
      }
      Advance();
      filter_mask = std::move(mask);
    } else if ((Peek().kind == QTokKind::kWord || Peek().kind == QTokKind::kQuoted) &&
               Peek(1U).kind == QTokKind::kColon) {
      const QTok& col_tok = Advance();
      Advance();  // ':'
      const auto col_idx = FindColumn(col_tok.text);
      if (!col_idx.has_value()) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "no such column: " + col_tok.text));
      }
      std::vector<bool> mask(column_names_.size(), negate_cols);
      mask[*col_idx] = !negate_cols;
      filter_mask = std::move(mask);
    } else {
      pos_ = saved;
    }

    auto inner = ParsePrimary();
    if (!inner.has_value()) {
      return inner;
    }
    if (filter_mask.has_value()) {
      ApplyColumnFilterRecursive(**inner, *filter_mask);
    }
    return inner;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParsePrimary() {
    if (Peek().kind == QTokKind::kLParen) {
      Advance();
      auto inner = ParseOr();
      if (!inner.has_value()) {
        return inner;
      }
      if (Peek().kind != QTokKind::kRParen) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "fts5: syntax error: expected ')'"));
      }
      Advance();
      return inner;
    }
    if (IsKeyword(Peek(), "NEAR") && Peek(1U).kind == QTokKind::kLParen) {
      return ParseNear();
    }
    auto phrase = ParsePhrase();
    if (!phrase.has_value()) {
      return std::unexpected(std::move(phrase.error()));
    }
    auto node = std::make_unique<Fts5QueryNode>();
    node->kind = Fts5QueryNode::Kind::kPhrase;
    node->allowed_columns = MakeAllColumnsMask(column_names_.size());
    node->phrases.push_back(std::move(*phrase));
    return node;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseNear() {
    Advance();  // NEAR
    Advance();  // '('
    auto node = std::make_unique<Fts5QueryNode>();
    node->kind = Fts5QueryNode::Kind::kNear;
    node->allowed_columns = MakeAllColumnsMask(column_names_.size());
    node->near_distance = 10U;

    while (Peek().kind != QTokKind::kRParen && Peek().kind != QTokKind::kComma &&
           Peek().kind != QTokKind::kEof) {
      auto ph = ParsePhrase();
      if (!ph.has_value()) {
        return std::unexpected(std::move(ph.error()));
      }
      node->phrases.push_back(std::move(*ph));
    }
    if (Peek().kind == QTokKind::kComma) {
      Advance();
      if (Peek().kind != QTokKind::kWord) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "fts5: NEAR distance must be an integer"));
      }
      const std::string& num = Advance().text;
      std::uint64_t parsed = 0U;
      for (const char c : num) {
        if (c < '0' || c > '9') {
          return std::unexpected(
              Error::Create(ErrorCode::kGeneric, "fts5: NEAR distance must be an integer"));
        }
        parsed = parsed * 10U + static_cast<std::uint64_t>(c - '0');
        if (parsed > std::numeric_limits<std::uint32_t>::max()) {
          parsed = std::numeric_limits<std::uint32_t>::max();
        }
      }
      node->near_distance = static_cast<std::uint32_t>(parsed);
    }
    if (Peek().kind != QTokKind::kRParen || node->phrases.empty()) {
      return std::unexpected(Error::Create(ErrorCode::kGeneric, "fts5: syntax error in NEAR(...)"));
    }
    Advance();
    return node;
  }

  [[nodiscard]] Result<Fts5Phrase> ParsePhrase() {
    Fts5Phrase phrase{};
    if (Peek().kind == QTokKind::kCaret) {
      phrase.initial_only = true;
      Advance();
    }
    const auto append_piece = [&]() -> Status {
      const QTok& tok = Peek();
      if (tok.kind != QTokKind::kWord && tok.kind != QTokKind::kQuoted) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "fts5: syntax error near \"" + tok.text + "\""));
      }
      if (tok.kind == QTokKind::kWord &&
          (tok.text == "AND" || tok.text == "OR" || tok.text == "NOT")) {
        return std::unexpected(
            Error::Create(ErrorCode::kGeneric, "fts5: syntax error near \"" + tok.text + "\""));
      }
      const QTok consumed = Advance();
      bool is_prefix = false;
      if (Peek().kind == QTokKind::kStar) {
        is_prefix = true;
        Advance();
      }
      const auto sub_tokens = TokenizeFts5Text(tokenizer_, consumed.text);
      if (sub_tokens.empty() && consumed.kind == QTokKind::kWord) {
        return std::unexpected(Error::Create(ErrorCode::kGeneric,
                                             "fts5: syntax error near \"" + consumed.text + "\""));
      }
      for (std::size_t k = 0U; k < sub_tokens.size(); ++k) {
        phrase.terms.push_back(Fts5QueryTerm{
            .term = sub_tokens[k].term,
            .prefix = is_prefix && (k + 1U == sub_tokens.size()),
        });
      }
      return {};
    };
    if (auto st = append_piece(); !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
    while (Peek().kind == QTokKind::kPlus) {
      Advance();
      if (auto st = append_piece(); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
    }
    return phrase;
  }

  std::vector<QTok> tokens_;
  const Fts5TokenizerConfig& tokenizer_;
  std::span<const std::string> column_names_;
  std::vector<bool> default_mask_;
  std::size_t pos_ = 0U;
};

[[nodiscard]] std::vector<Fts5Posting> CollectTermPostings(const Fts5InvertedIndex& index,
                                                           const Fts5QueryTerm& qterm,
                                                           const std::vector<bool>& allowed_cols) {
  std::vector<Fts5Posting> out;
  const auto filter_col = [&](std::uint32_t col) noexcept -> bool {
    return allowed_cols.empty() || (col < allowed_cols.size() && allowed_cols[col]);
  };
  if (!qterm.prefix) {
    const auto it = index.find(qterm.term);
    if (it != index.end()) {
      out.reserve(it->second.size());
      for (const Fts5Posting& p : it->second) {
        if (filter_col(p.col_index)) {
          out.push_back(p);
        }
      }
    }
    return out;
  }
  // Prefix scan over ordered std::map using lower_bound!
  for (auto it = index.lower_bound(qterm.term); it != index.end(); ++it) {
    if (!it->first.starts_with(qterm.term)) {
      break;
    }
    for (const Fts5Posting& p : it->second) {
      if (filter_col(p.col_index)) {
        out.push_back(p);
      }
    }
  }
  std::ranges::sort(out, [](const Fts5Posting& a, const Fts5Posting& b) noexcept {
    if (a.rowid != b.rowid) {
      return a.rowid < b.rowid;
    }
    if (a.col_index != b.col_index) {
      return a.col_index < b.col_index;
    }
    return a.position < b.position;
  });
  out.erase(std::ranges::unique(out,
                                [](const Fts5Posting& a, const Fts5Posting& b) noexcept {
                                  return a.rowid == b.rowid && a.col_index == b.col_index &&
                                         a.position == b.position;
                                })
                .begin(),
            out.end());
  return out;
}

using DocHitsMap = std::map<std::int64_t, std::vector<Fts5MatchHit>>;

[[nodiscard]] DocHitsMap EvalPhrase(const Fts5Phrase& phrase, const std::vector<bool>& allowed_cols,
                                    const Fts5InvertedIndex& index, std::size_t phrase_id,
                                    std::vector<std::size_t>& phrase_doc_freq) {
  DocHitsMap result;
  if (phrase.terms.empty()) {
    phrase_doc_freq.push_back(0U);
    return result;
  }
  std::vector<Fts5Posting> current = CollectTermPostings(index, phrase.terms[0], allowed_cols);
  if (phrase.initial_only) {
    std::erase_if(current, [](const Fts5Posting& p) noexcept { return p.position != 0U; });
  }
  const auto len = static_cast<std::uint32_t>(phrase.terms.size());
  for (std::size_t offset = 1U; offset < phrase.terms.size() && !current.empty(); ++offset) {
    const std::vector<Fts5Posting> next_term =
        CollectTermPostings(index, phrase.terms[offset], allowed_cols);
    std::vector<Fts5Posting> joined;
    std::size_t i = 0U;
    std::size_t j = 0U;
    const auto delta = static_cast<std::uint32_t>(offset);
    while (i < current.size() && j < next_term.size()) {
      const Fts5Posting& a = current[i];
      const Fts5Posting& b = next_term[j];
      if (a.rowid < b.rowid || (a.rowid == b.rowid && a.col_index < b.col_index) ||
          (a.rowid == b.rowid && a.col_index == b.col_index && a.position + delta < b.position)) {
        ++i;
      } else if (a.rowid == b.rowid && a.col_index == b.col_index &&
                 a.position + delta == b.position) {
        joined.push_back(a);
        ++i;
        ++j;
      } else {
        ++j;
      }
    }
    current = std::move(joined);
  }
  for (const Fts5Posting& p : current) {
    result[p.rowid].push_back(Fts5MatchHit{
        .col_index = p.col_index,
        .pos_start = p.position,
        .pos_end = p.position + len,
        .phrase_id = phrase_id,
    });
  }
  phrase_doc_freq.push_back(result.size());
  return result;
}

[[nodiscard]] DocHitsMap EvalNear(const Fts5QueryNode& node, const Fts5InvertedIndex& index,
                                  std::vector<std::size_t>& phrase_doc_freq) {
  std::vector<DocHitsMap> sub_results;
  sub_results.reserve(node.phrases.size());
  for (const Fts5Phrase& ph : node.phrases) {
    const std::size_t pid = phrase_doc_freq.size();
    sub_results.push_back(EvalPhrase(ph, node.allowed_columns, index, pid, phrase_doc_freq));
  }
  if (sub_results.empty()) {
    return {};
  }
  if (sub_results.size() == 1U) {
    return std::move(sub_results[0]);
  }
  DocHitsMap out;
  for (const auto& [rowid, first_hits] : sub_results[0]) {
    bool all_have_doc = true;
    for (std::size_t k = 1U; k < sub_results.size(); ++k) {
      if (!sub_results[k].contains(rowid)) {
        all_have_doc = false;
        break;
      }
    }
    if (!all_have_doc) {
      continue;
    }
    // Group hits by column and check if all phrases occur within near_distance tokens of each
    // other.
    std::map<std::uint32_t, std::vector<std::vector<Fts5MatchHit>>> by_col;
    for (std::size_t k = 0U; k < sub_results.size(); ++k) {
      for (const Fts5MatchHit& h : sub_results[k].at(rowid)) {
        auto& slots = by_col[h.col_index];
        if (slots.empty()) {
          slots.resize(sub_results.size());
        }
        slots[k].push_back(h);
      }
    }
    std::vector<Fts5MatchHit> matched_hits;
    for (const auto& [col, slots] : by_col) {
      static_cast<void>(col);
      bool all_in_col = true;
      for (const auto& list : slots) {
        if (list.empty()) {
          all_in_col = false;
          break;
        }
      }
      if (!all_in_col) {
        continue;
      }
      // Check pairwise proximity: each phrase occurrence in slots[0] has matching occurrences of
      // every other phrase within near_distance intervening tokens.
      bool col_near = false;
      for (const Fts5MatchHit& anchor : slots[0]) {
        std::vector<Fts5MatchHit> cluster;
        cluster.push_back(anchor);
        std::uint32_t min_start = anchor.pos_start;
        std::uint32_t max_end = anchor.pos_end;
        bool ok = true;
        for (std::size_t k = 1U; k < slots.size(); ++k) {
          const Fts5MatchHit* best = nullptr;
          std::uint32_t best_dist = std::numeric_limits<std::uint32_t>::max();
          for (const Fts5MatchHit& cand : slots[k]) {
            const std::uint32_t new_min = std::min(min_start, cand.pos_start);
            const std::uint32_t new_max = std::max(max_end, cand.pos_end);
            std::uint32_t total_len = 0U;
            for (const Fts5MatchHit& existing : cluster) {
              total_len += existing.pos_end - existing.pos_start;
            }
            total_len += cand.pos_end - cand.pos_start;
            const std::uint32_t span = new_max - new_min;
            const std::uint32_t gap = span > total_len ? (span - total_len) : 0U;
            if (gap <= node.near_distance && gap < best_dist) {
              best = &cand;
              best_dist = gap;
            }
          }
          if (best == nullptr) {
            ok = false;
            break;
          }
          cluster.push_back(*best);
          min_start = std::min(min_start, best->pos_start);
          max_end = std::max(max_end, best->pos_end);
        }
        if (ok) {
          col_near = true;
          for (const Fts5MatchHit& h : cluster) {
            matched_hits.push_back(h);
          }
        }
      }
      static_cast<void>(col_near);
    }
    if (!matched_hits.empty()) {
      out[rowid] = std::move(matched_hits);
    }
  }
  return out;
}

[[nodiscard]] DocHitsMap EvalNode(const Fts5QueryNode& node, const Fts5InvertedIndex& index,
                                  std::vector<std::size_t>& phrase_doc_freq) {
  switch (node.kind) {
    case Fts5QueryNode::Kind::kPhrase: {
      const std::size_t pid = phrase_doc_freq.size();
      return EvalPhrase(node.phrases[0], node.allowed_columns, index, pid, phrase_doc_freq);
    }
    case Fts5QueryNode::Kind::kNear:
      return EvalNear(node, index, phrase_doc_freq);
    case Fts5QueryNode::Kind::kAnd: {
      DocHitsMap lhs = EvalNode(*node.left, index, phrase_doc_freq);
      DocHitsMap rhs = EvalNode(*node.right, index, phrase_doc_freq);
      DocHitsMap out;
      for (auto& [rowid, lhits] : lhs) {
        const auto rit = rhs.find(rowid);
        if (rit == rhs.end()) {
          continue;
        }
        lhits.insert(lhits.end(), rit->second.begin(), rit->second.end());
        out.emplace(rowid, std::move(lhits));
      }
      return out;
    }
    case Fts5QueryNode::Kind::kOr: {
      DocHitsMap lhs = EvalNode(*node.left, index, phrase_doc_freq);
      DocHitsMap rhs = EvalNode(*node.right, index, phrase_doc_freq);
      for (auto& [rowid, rhits] : rhs) {
        auto& dst = lhs[rowid];
        dst.insert(dst.end(), rhits.begin(), rhits.end());
      }
      return lhs;
    }
    case Fts5QueryNode::Kind::kNot: {
      DocHitsMap lhs = EvalNode(*node.left, index, phrase_doc_freq);
      const DocHitsMap rhs = EvalNode(*node.right, index, phrase_doc_freq);
      for (const auto& [rowid, rhits] : rhs) {
        static_cast<void>(rhits);
        lhs.erase(rowid);
      }
      return lhs;
    }
  }
  return {};
}

}  // namespace

Result<std::unique_ptr<Fts5QueryNode>> ParseFts5Query(std::string_view query,
                                                      const Fts5TokenizerConfig& tokenizer,
                                                      std::span<const std::string> column_names,
                                                      int default_column) {
  auto tokens = LexQuery(query);
  if (!tokens.has_value()) {
    return std::unexpected(std::move(tokens.error()));
  }
  if (tokens->size() <= 1U) {
    return std::unexpected(Error::Create(ErrorCode::kGeneric, "fts5: syntax error near \"\""));
  }
  std::vector<bool> default_mask(column_names.size(), default_column < 0);
  if (default_column >= 0 && static_cast<std::size_t>(default_column) < column_names.size()) {
    default_mask[static_cast<std::size_t>(default_column)] = true;
  }
  QueryParser parser(std::move(*tokens), tokenizer, column_names, std::move(default_mask));
  return parser.Parse();
}

Fts5QueryEvalResult EvaluateFts5Query(const Fts5QueryNode& root, const Fts5InvertedIndex& index,
                                      std::size_t num_columns) {
  static_cast<void>(num_columns);
  Fts5QueryEvalResult out{};
  DocHitsMap matched = EvalNode(root, index, out.phrase_doc_freq);
  out.docs.reserve(matched.size());
  for (auto& [rowid, hits] : matched) {
    std::ranges::sort(hits, [](const Fts5MatchHit& a, const Fts5MatchHit& b) noexcept {
      if (a.col_index != b.col_index) {
        return a.col_index < b.col_index;
      }
      if (a.pos_start != b.pos_start) {
        return a.pos_start < b.pos_start;
      }
      return a.pos_end < b.pos_end;
    });
    out.docs.push_back(Fts5DocMatch{.rowid = rowid, .hits = std::move(hits)});
  }
  return out;
}

}  // namespace modern_sqlite::fts5_detail
