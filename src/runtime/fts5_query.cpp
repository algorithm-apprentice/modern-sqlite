#include "fts5_query.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <queue>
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
  Eof,
  Word,
  Quoted,
  LParen,
  RParen,
  LBrace,
  RBrace,
  Colon,
  Plus,
  Star,
  Caret,
  Minus,
  Comma,
};

struct QTok {
  QTokKind kind = QTokKind::Eof;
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
        out.push_back(QTok{.kind = QTokKind::LParen, .text = "("});
        ++i;
        continue;
      case ')':
        out.push_back(QTok{.kind = QTokKind::RParen, .text = ")"});
        ++i;
        continue;
      case '{':
        out.push_back(QTok{.kind = QTokKind::LBrace, .text = "{"});
        ++i;
        continue;
      case '}':
        out.push_back(QTok{.kind = QTokKind::RBrace, .text = "}"});
        ++i;
        continue;
      case ':':
        out.push_back(QTok{.kind = QTokKind::Colon, .text = ":"});
        ++i;
        continue;
      case '+':
        out.push_back(QTok{.kind = QTokKind::Plus, .text = "+"});
        ++i;
        continue;
      case '*':
        out.push_back(QTok{.kind = QTokKind::Star, .text = "*"});
        ++i;
        continue;
      case '^':
        out.push_back(QTok{.kind = QTokKind::Caret, .text = "^"});
        ++i;
        continue;
      case '-':
        out.push_back(QTok{.kind = QTokKind::Minus, .text = "-"});
        ++i;
        continue;
      case ',':
        out.push_back(QTok{.kind = QTokKind::Comma, .text = ","});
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
              Error::Create(ErrorCode::Generic, "fts5: syntax error near unterminated string"));
        }
        out.push_back(QTok{.kind = QTokKind::Quoted, .text = std::move(text)});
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
            QTok{.kind = QTokKind::Word, .text = std::string{input.substr(start, i - start)}});
        continue;
      }
    }
  }
  out.push_back(QTok{.kind = QTokKind::Eof, .text = {}});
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

constexpr std::size_t kMaxQueryDepth = 128U;
constexpr std::size_t kMaxQueryNodes = 16384U;

void ApplyColumnFilterIterative(Fts5QueryNode& root, const std::vector<bool>& mask) {
  std::vector<Fts5QueryNode*> stack;
  stack.push_back(&root);
  while (!stack.empty()) {
    Fts5QueryNode* const node = stack.back();
    stack.pop_back();
    node->allowed_columns = IntersectMasks(node->allowed_columns, mask);
    if (node->right != nullptr) {
      stack.push_back(node->right.get());
    }
    if (node->left != nullptr) {
      stack.push_back(node->left.get());
    }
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
    if (Peek().kind != QTokKind::Eof) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "fts5: syntax error near \"" + Peek().text + "\""));
    }
    ApplyColumnFilterIterative(**expr, default_mask_);
    return expr;
  }

 private:
  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> AllocNode(Fts5QueryNode::Kind kind) {
    if (node_count_ >= kMaxQueryNodes) {
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "fts5: query expression too complex"));
    }
    ++node_count_;
    auto node = std::make_unique<Fts5QueryNode>();
    node->kind = kind;
    return node;
  }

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
    return tok.kind == QTokKind::Word && tok.text == kw;
  }

  [[nodiscard]] std::optional<std::size_t> FindColumn(std::string_view name) const noexcept {
    for (std::size_t i = 0U; i < column_names_.size(); ++i) {
      if (AsciiEqualNoCase(column_names_[i], name)) {
        return i;
      }
    }
    return std::nullopt;
  }

  // SQLite FTS5 operator precedence (lowest to highest):
  //   OR < explicit AND < NOT < implicit AND (adjacency) < column filter < primary
  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseOr() {
    auto lhs = ParseExplicitAnd();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (IsKeyword(Peek(), "OR")) {
      Advance();
      auto rhs = ParseExplicitAnd();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = AllocNode(Fts5QueryNode::Kind::Or);
      if (!node.has_value()) {
        return node;
      }
      (*node)->left = std::move(*lhs);
      (*node)->right = std::move(*rhs);
      lhs = std::move(*node);
    }
    return lhs;
  }

  [[nodiscard]] bool CanStartPrimary() const noexcept {
    const QTok& t = Peek();
    if (t.kind == QTokKind::Eof || t.kind == QTokKind::RParen || t.kind == QTokKind::Comma) {
      return false;
    }
    if (IsKeyword(t, "OR") || IsKeyword(t, "AND") || IsKeyword(t, "NOT")) {
      return false;
    }
    return true;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseExplicitAnd() {
    auto lhs = ParseNot();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (IsKeyword(Peek(), "AND")) {
      Advance();
      auto rhs = ParseNot();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = AllocNode(Fts5QueryNode::Kind::And);
      if (!node.has_value()) {
        return node;
      }
      (*node)->left = std::move(*lhs);
      (*node)->right = std::move(*rhs);
      lhs = std::move(*node);
    }
    return lhs;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseNot() {
    auto lhs = ParseImplicitAnd();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (IsKeyword(Peek(), "NOT")) {
      Advance();
      auto rhs = ParseImplicitAnd();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = AllocNode(Fts5QueryNode::Kind::Not);
      if (!node.has_value()) {
        return node;
      }
      (*node)->left = std::move(*lhs);
      (*node)->right = std::move(*rhs);
      lhs = std::move(*node);
    }
    return lhs;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseImplicitAnd() {
    auto lhs = ParseColFilter();
    if (!lhs.has_value()) {
      return lhs;
    }
    while (CanStartPrimary()) {
      auto rhs = ParseColFilter();
      if (!rhs.has_value()) {
        return rhs;
      }
      auto node = AllocNode(Fts5QueryNode::Kind::And);
      if (!node.has_value()) {
        return node;
      }
      (*node)->left = std::move(*lhs);
      (*node)->right = std::move(*rhs);
      lhs = std::move(*node);
    }
    return lhs;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseColFilter() {
    bool negate_cols = false;
    std::optional<std::vector<bool>> filter_mask;

    const std::size_t saved = pos_;
    if (Peek().kind == QTokKind::Minus) {
      negate_cols = true;
      Advance();
    }
    if (Peek().kind == QTokKind::LBrace) {
      Advance();
      std::vector<bool> mask(column_names_.size(), negate_cols);
      bool any = false;
      while (Peek().kind == QTokKind::Word || Peek().kind == QTokKind::Quoted) {
        const QTok& col_tok = Advance();
        const auto col_idx = FindColumn(col_tok.text);
        if (!col_idx.has_value()) {
          return std::unexpected(
              Error::Create(ErrorCode::Generic, "no such column: " + col_tok.text));
        }
        mask[*col_idx] = !negate_cols;
        any = true;
      }
      if (!any || Peek().kind != QTokKind::RBrace) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: syntax error in column filter"));
      }
      Advance();
      if (Peek().kind != QTokKind::Colon) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: expected ':' after column filter"));
      }
      Advance();
      filter_mask = std::move(mask);
    } else if ((Peek().kind == QTokKind::Word || Peek().kind == QTokKind::Quoted) &&
               Peek(1U).kind == QTokKind::Colon) {
      const QTok& col_tok = Advance();
      Advance();  // ':'
      const auto col_idx = FindColumn(col_tok.text);
      if (!col_idx.has_value()) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "no such column: " + col_tok.text));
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
      ApplyColumnFilterIterative(**inner, *filter_mask);
    }
    return inner;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParsePrimary() {
    if (Peek().kind == QTokKind::LParen) {
      if (depth_ >= kMaxQueryDepth) {
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "fts5: query expression nesting depth exceeded"));
      }
      ++depth_;
      Advance();
      auto inner = ParseOr();
      --depth_;
      if (!inner.has_value()) {
        return inner;
      }
      if (Peek().kind != QTokKind::RParen) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: syntax error: expected ')'"));
      }
      Advance();
      return inner;
    }
    if (IsKeyword(Peek(), "NEAR") && Peek(1U).kind == QTokKind::LParen) {
      return ParseNear();
    }
    auto phrase = ParsePhrase();
    if (!phrase.has_value()) {
      return std::unexpected(std::move(phrase.error()));
    }
    auto node = AllocNode(Fts5QueryNode::Kind::Phrase);
    if (!node.has_value()) {
      return node;
    }
    (*node)->allowed_columns = MakeAllColumnsMask(column_names_.size());
    (*node)->phrases.push_back(std::move(*phrase));
    return node;
  }

  [[nodiscard]] Result<std::unique_ptr<Fts5QueryNode>> ParseNear() {
    Advance();  // NEAR
    Advance();  // '('
    auto node = AllocNode(Fts5QueryNode::Kind::Near);
    if (!node.has_value()) {
      return node;
    }
    (*node)->allowed_columns = MakeAllColumnsMask(column_names_.size());
    (*node)->near_distance = 10U;

    while (Peek().kind != QTokKind::RParen && Peek().kind != QTokKind::Comma &&
           Peek().kind != QTokKind::Eof) {
      if (++node_count_ > kMaxQueryNodes) {
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "fts5: query expression too complex"));
      }
      auto ph = ParsePhrase();
      if (!ph.has_value()) {
        return std::unexpected(std::move(ph.error()));
      }
      (*node)->phrases.push_back(std::move(*ph));
    }
    if (Peek().kind == QTokKind::Comma) {
      Advance();
      if (Peek().kind != QTokKind::Word) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: NEAR distance must be an integer"));
      }
      const std::string& num = Advance().text;
      std::uint64_t parsed = 0U;
      for (const char c : num) {
        if (c < '0' || c > '9') {
          return std::unexpected(
              Error::Create(ErrorCode::Generic, "fts5: NEAR distance must be an integer"));
        }
        parsed = parsed * 10U + static_cast<std::uint64_t>(c - '0');
        if (parsed > std::numeric_limits<std::uint32_t>::max()) {
          parsed = std::numeric_limits<std::uint32_t>::max();
        }
      }
      (*node)->near_distance = static_cast<std::uint32_t>(parsed);
    }
    if (Peek().kind != QTokKind::RParen || (*node)->phrases.empty()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "fts5: syntax error in NEAR(...)"));
    }
    Advance();
    return node;
  }

  [[nodiscard]] Result<Fts5Phrase> ParsePhrase() {
    Fts5Phrase phrase{};
    if (Peek().kind == QTokKind::Caret) {
      phrase.initial_only = true;
      Advance();
    }
    const auto append_piece = [&]() -> Status {
      const QTok& tok = Peek();
      if (tok.kind != QTokKind::Word && tok.kind != QTokKind::Quoted) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: syntax error near \"" + tok.text + "\""));
      }
      if (tok.kind == QTokKind::Word &&
          (tok.text == "AND" || tok.text == "OR" || tok.text == "NOT")) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: syntax error near \"" + tok.text + "\""));
      }
      const QTok consumed = Advance();
      bool is_prefix = false;
      if (Peek().kind == QTokKind::Star) {
        is_prefix = true;
        Advance();
      }
      const auto sub_tokens = TokenizeFts5Text(tokenizer_, consumed.text);
      if (sub_tokens.empty() && consumed.kind == QTokKind::Word) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "fts5: syntax error near \"" + consumed.text + "\""));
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
    while (Peek().kind == QTokKind::Plus) {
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
  std::size_t depth_ = 0U;
  std::size_t node_count_ = 0U;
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
    for (auto& [col, slots] : by_col) {
      static_cast<void>(col);
      bool all_in_col = true;
      for (auto& list : slots) {
        if (list.empty()) {
          all_in_col = false;
          break;
        }
        std::ranges::sort(list, [](const Fts5MatchHit& a, const Fts5MatchHit& b) noexcept {
          if (a.pos_end != b.pos_end) {
            return a.pos_end < b.pos_end;
          }
          return a.pos_start < b.pos_start;
        });
      }
      if (!all_in_col) {
        continue;
      }
      // Exact K-way sliding-window sweep in O((N_hits) log K) CPU and O(N_hits) memory:
      // per SQLite FTS5 NEAR semantics, gap = max(pos_start) - min(pos_end) (0 if overlapping).
      // Advancing the slot with smallest pos_end (tie-breaking non-exhausted slots first) is
      // exact even for overlapping/multi-token phrases because an exhausted min-end slot bounds
      // min_end above while max_start can only grow.
      struct NearHeapEntry {
        std::uint32_t pos_end = 0U;
        bool exhausted = false;
        std::size_t slot = 0U;
      };
      const auto heap_greater = [](const NearHeapEntry& a, const NearHeapEntry& b) noexcept {
        if (a.pos_end != b.pos_end) {
          return a.pos_end > b.pos_end;
        }
        if (a.exhausted != b.exhausted) {
          return a.exhausted && !b.exhausted;
        }
        return a.slot > b.slot;
      };
      const std::size_t k_phrases = slots.size();
      std::vector<std::size_t> cursors(k_phrases, 0U);
      std::vector<std::vector<std::uint8_t>> matched(k_phrases);
      std::vector<std::size_t> unmarked_slots;
      unmarked_slots.reserve(k_phrases);
      std::vector<std::uint8_t> in_unmarked(k_phrases, 1U);
      std::priority_queue<NearHeapEntry, std::vector<NearHeapEntry>, decltype(heap_greater)> heap(
          heap_greater);
      std::uint32_t max_start = 0U;
      for (std::size_t k = 0U; k < k_phrases; ++k) {
        matched[k].assign(slots[k].size(), 0U);
        unmarked_slots.push_back(k);
        const Fts5MatchHit& h = slots[k][0];
        max_start = std::max(max_start, h.pos_start);
        heap.push(NearHeapEntry{
            .pos_end = h.pos_end,
            .exhausted = (slots[k].size() <= 1U),
            .slot = k,
        });
      }
      while (!heap.empty()) {
        const NearHeapEntry top = heap.top();
        const std::uint32_t gap = max_start > top.pos_end ? (max_start - top.pos_end) : 0U;
        if (gap <= node.near_distance) {
          for (const std::size_t k : unmarked_slots) {
            matched[k][cursors[k]] = 1U;
            in_unmarked[k] = 0U;
          }
          unmarked_slots.clear();
        }
        if (top.exhausted) {
          break;
        }
        heap.pop();
        const std::size_t k = top.slot;
        ++cursors[k];
        const Fts5MatchHit& next_h = slots[k][cursors[k]];
        max_start = std::max(max_start, next_h.pos_start);
        if (in_unmarked[k] == 0U) {
          in_unmarked[k] = 1U;
          unmarked_slots.push_back(k);
        }
        heap.push(NearHeapEntry{
            .pos_end = next_h.pos_end,
            .exhausted = (cursors[k] + 1U >= slots[k].size()),
            .slot = k,
        });
      }
      for (std::size_t k = 0U; k < k_phrases; ++k) {
        for (std::size_t j = 0U; j < slots[k].size(); ++j) {
          if (matched[k][j] != 0U) {
            matched_hits.push_back(slots[k][j]);
          }
        }
      }
    }
    if (!matched_hits.empty()) {
      out[rowid] = std::move(matched_hits);
    }
  }
  return out;
}

[[nodiscard]] DocHitsMap EvalNode(const Fts5QueryNode& root, const Fts5InvertedIndex& index,
                                  std::vector<std::size_t>& phrase_doc_freq) {
  struct EvalFrame {
    const Fts5QueryNode* node = nullptr;
    bool expanded = false;
  };

  std::vector<EvalFrame> stack;
  stack.push_back(EvalFrame{.node = &root, .expanded = false});
  std::vector<DocHitsMap> values;

  while (!stack.empty()) {
    EvalFrame& frame = stack.back();
    const Fts5QueryNode& node = *frame.node;
    if (node.kind == Fts5QueryNode::Kind::Phrase) {
      const std::size_t pid = phrase_doc_freq.size();
      values.push_back(
          EvalPhrase(node.phrases[0], node.allowed_columns, index, pid, phrase_doc_freq));
      stack.pop_back();
      continue;
    }
    if (node.kind == Fts5QueryNode::Kind::Near) {
      values.push_back(EvalNear(node, index, phrase_doc_freq));
      stack.pop_back();
      continue;
    }
    if (!frame.expanded) {
      frame.expanded = true;
      // Push right before left so left is evaluated first (preserving phrase_doc_freq ordering).
      stack.push_back(EvalFrame{.node = node.right.get(), .expanded = false});
      stack.push_back(EvalFrame{.node = node.left.get(), .expanded = false});
      continue;
    }
    const Fts5QueryNode::Kind kind = node.kind;
    stack.pop_back();
    DocHitsMap rhs = std::move(values.back());
    values.pop_back();
    DocHitsMap lhs = std::move(values.back());
    values.pop_back();
    if (kind == Fts5QueryNode::Kind::And) {
      DocHitsMap out;
      for (auto& [rowid, lhits] : lhs) {
        const auto rit = rhs.find(rowid);
        if (rit == rhs.end()) {
          continue;
        }
        lhits.insert(lhits.end(), rit->second.begin(), rit->second.end());
        out.emplace(rowid, std::move(lhits));
      }
      values.push_back(std::move(out));
    } else if (kind == Fts5QueryNode::Kind::Or) {
      for (auto& [rowid, rhits] : rhs) {
        auto& dst = lhs[rowid];
        dst.insert(dst.end(), rhits.begin(), rhits.end());
      }
      values.push_back(std::move(lhs));
    } else {
      for (const auto& [rowid, rhits] : rhs) {
        static_cast<void>(rhits);
        lhs.erase(rowid);
      }
      values.push_back(std::move(lhs));
    }
  }
  return values.empty() ? DocHitsMap{} : std::move(values.back());
}

}  // namespace

Fts5QueryNode::~Fts5QueryNode() noexcept {
  // Flatten child subtrees iteratively via right-rotations in O(1) stack and O(1) heap space
  // so destroying arbitrarily deep query ASTs can never overflow the stack or throw.
  while (left != nullptr || right != nullptr) {
    if (left == nullptr) {
      auto next = std::move(right);
      left = std::move(next->left);
      right = std::move(next->right);
    } else if (right == nullptr) {
      auto next = std::move(left);
      left = std::move(next->left);
      right = std::move(next->right);
    } else {
      auto l = std::move(left);
      left = std::move(l->left);
      l->left = std::move(l->right);
      l->right = std::move(right);
      right = std::move(l);
    }
  }
}

Result<std::unique_ptr<Fts5QueryNode>> ParseFts5Query(std::string_view query,
                                                      const Fts5TokenizerConfig& tokenizer,
                                                      std::span<const std::string> column_names,
                                                      int default_column) {
  auto tokens = LexQuery(query);
  if (!tokens.has_value()) {
    return std::unexpected(std::move(tokens.error()));
  }
  if (tokens->size() <= 1U) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "fts5: syntax error near \"\""));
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
