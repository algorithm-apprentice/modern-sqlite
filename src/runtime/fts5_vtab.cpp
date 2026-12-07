#include "fts5_vtab.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fts5_query.hpp"
#include "fts5_tokenizer.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"

namespace modern_sqlite::fts5_detail {
namespace {

constexpr std::array<std::uint8_t, 8> kMatchDescMagic = {'M', 'S', 'F',   'T',
                                                         'S', '5', 0x01U, 0x00U};
constexpr double kBm25K1 = 1.2;
constexpr double kBm25B = 0.75;

[[nodiscard]] Error Fts5Error(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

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

[[nodiscard]] std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && IsAsciiSpace(s.front())) {
    s.remove_prefix(1U);
  }
  while (!s.empty() && IsAsciiSpace(s.back())) {
    s.remove_suffix(1U);
  }
  return s;
}

[[nodiscard]] std::string UnquoteValue(std::string_view raw) {
  raw = TrimAscii(raw);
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

[[nodiscard]] std::string SqlValueToText(const SqlValue& val) {
  switch (val.type()) {
    case SqlValueType::kNull:
      return {};
    case SqlValueType::kText:
      return val.text_value().has_value() ? std::string{val.text_value()->bytes()} : std::string{};
    case SqlValueType::kInteger:
      return std::to_string(val.integer_value().value_or(0));
    case SqlValueType::kReal: {
      std::array<char, 64> buf{};
      const int n = std::snprintf(buf.data(), buf.size(), "%.15g", val.real_value().value_or(0.0));
      return n > 0 ? std::string{buf.data(), static_cast<std::size_t>(n)} : std::string{};
    }
    case SqlValueType::kBlob:
      if (const auto bv = val.blob_value(); bv.has_value() && !bv->empty()) {
        return {reinterpret_cast<const char*>(bv->data()), bv->size()};
      }
      return {};
  }
  return {};
}

// Compact binary serialization helpers for self-contained FTS5 match descriptor BLOBs.
void AppendU32(std::vector<std::byte>& out, std::uint32_t v) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(v));
  std::memcpy(out.data() + off, &v, sizeof(v));
}

void AppendU64(std::vector<std::byte>& out, std::uint64_t v) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(v));
  std::memcpy(out.data() + off, &v, sizeof(v));
}

void AppendDouble(std::vector<std::byte>& out, double v) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(v));
  std::memcpy(out.data() + off, &v, sizeof(v));
}

void AppendString(std::vector<std::byte>& out, std::string_view s) {
  AppendU32(out, static_cast<std::uint32_t>(s.size()));
  if (!s.empty()) {
    const std::size_t off = out.size();
    out.resize(off + s.size());
    std::memcpy(out.data() + off, s.data(), s.size());
  }
}

struct ByteReader {
  ByteView data;
  std::size_t pos = 0U;

  [[nodiscard]] bool ReadU32(std::uint32_t& out) noexcept {
    if (pos + sizeof(out) > data.size()) {
      return false;
    }
    std::memcpy(&out, data.data() + pos, sizeof(out));
    pos += sizeof(out);
    return true;
  }

  [[nodiscard]] bool ReadU64(std::uint64_t& out) noexcept {
    if (pos + sizeof(out) > data.size()) {
      return false;
    }
    std::memcpy(&out, data.data() + pos, sizeof(out));
    pos += sizeof(out);
    return true;
  }

  [[nodiscard]] bool ReadDouble(double& out) noexcept {
    if (pos + sizeof(out) > data.size()) {
      return false;
    }
    std::memcpy(&out, data.data() + pos, sizeof(out));
    pos += sizeof(out);
    return true;
  }

  [[nodiscard]] bool ReadString(std::string_view& out) noexcept {
    std::uint32_t len = 0U;
    if (!ReadU32(len) || pos + len > data.size()) {
      return false;
    }
    out = std::string_view{reinterpret_cast<const char*>(data.data() + pos), len};
    pos += len;
    return true;
  }
};

struct DecodedMatchDescriptor {
  struct TokenSpan {
    std::uint32_t byte_start = 0U;
    std::uint32_t byte_end = 0U;
  };
  struct Hit {
    std::uint32_t col_index = 0U;
    std::uint32_t pos_start = 0U;
    std::uint32_t pos_end = 0U;
    std::uint32_t phrase_id = 0U;
  };

  std::uint32_t num_cols = 0U;
  std::uint32_t doc_token_len = 0U;
  double avg_doc_len = 1.0;
  std::uint64_t total_docs = 0U;
  std::vector<std::uint64_t> phrase_dfs{};
  std::vector<std::string_view> col_texts{};
  std::vector<std::vector<TokenSpan>> col_tokens{};
  std::vector<Hit> hits{};
};

[[nodiscard]] Result<DecodedMatchDescriptor> DecodeMatchDescriptor(const SqlValue& arg) {
  const auto blob_opt = arg.blob_value();
  if (arg.type() != SqlValueType::kBlob || !blob_opt.has_value()) {
    return std::unexpected(
        Fts5Error(ErrorCode::kGeneric, "unable to use function in the requested context"));
  }
  const ByteView view = *blob_opt;
  if (view.size() < kMatchDescMagic.size() ||
      std::memcmp(view.data(), kMatchDescMagic.data(), kMatchDescMagic.size()) != 0) {
    return std::unexpected(
        Fts5Error(ErrorCode::kGeneric, "unable to use function in the requested context"));
  }
  ByteReader r{.data = view, .pos = kMatchDescMagic.size()};
  DecodedMatchDescriptor desc{};
  std::uint32_t num_phrases = 0U;
  if (!r.ReadU32(desc.num_cols) || !r.ReadU32(desc.doc_token_len) ||
      !r.ReadDouble(desc.avg_doc_len) || !r.ReadU64(desc.total_docs) || !r.ReadU32(num_phrases)) {
    return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
  }
  desc.phrase_dfs.resize(num_phrases);
  for (std::uint32_t p = 0U; p < num_phrases; ++p) {
    if (!r.ReadU64(desc.phrase_dfs[p])) {
      return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
    }
  }
  desc.col_texts.resize(desc.num_cols);
  desc.col_tokens.resize(desc.num_cols);
  for (std::uint32_t c = 0U; c < desc.num_cols; ++c) {
    if (!r.ReadString(desc.col_texts[c])) {
      return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
    }
    std::uint32_t tok_count = 0U;
    if (!r.ReadU32(tok_count)) {
      return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
    }
    desc.col_tokens[c].resize(tok_count);
    for (std::uint32_t t = 0U; t < tok_count; ++t) {
      if (!r.ReadU32(desc.col_tokens[c][t].byte_start) ||
          !r.ReadU32(desc.col_tokens[c][t].byte_end)) {
        return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
      }
    }
  }
  std::uint32_t hit_count = 0U;
  if (!r.ReadU32(hit_count)) {
    return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
  }
  desc.hits.resize(hit_count);
  for (std::uint32_t h = 0U; h < hit_count; ++h) {
    if (!r.ReadU32(desc.hits[h].col_index) || !r.ReadU32(desc.hits[h].pos_start) ||
        !r.ReadU32(desc.hits[h].pos_end) || !r.ReadU32(desc.hits[h].phrase_id)) {
      return std::unexpected(Fts5Error(ErrorCode::kCorruption, "corrupt fts5 match descriptor"));
    }
  }
  return desc;
}

struct Bm25DocStats {
  std::uint64_t total_docs = 0U;
  double avg_doc_len = 1.0;
  std::uint32_t doc_token_len = 0U;
};

[[nodiscard]] double ComputeBm25Score(const Bm25DocStats& stats,
                                      std::span<const std::size_t> phrase_dfs,
                                      std::span<const Fts5MatchHit> hits,
                                      std::span<const double> col_weights) noexcept {
  if (stats.total_docs == 0U || phrase_dfs.empty()) {
    return 0.0;
  }
  const double safe_avg = stats.avg_doc_len > 0.0 ? stats.avg_doc_len : 1.0;
  const auto dl = static_cast<double>(stats.doc_token_len);
  const double denom_base = kBm25K1 * (1.0 - kBm25B + kBm25B * (dl / safe_avg));

  double score = 0.0;
  for (std::size_t p = 0U; p < phrase_dfs.size(); ++p) {
    double weighted_tf = 0.0;
    for (const Fts5MatchHit& h : hits) {
      if (h.phrase_id == p) {
        const double w = (h.col_index < col_weights.size()) ? col_weights[h.col_index] : 1.0;
        weighted_tf += w;
      }
    }
    if (weighted_tf <= 0.0) {
      continue;
    }
    const auto n_docs = static_cast<double>(stats.total_docs);
    const auto df = static_cast<double>(phrase_dfs[p]);
    const double ratio = (n_docs - df + 0.5) / (df + 0.5);
    const double idf = std::log(std::max(1.0e-6, ratio));
    const double tf_part = (weighted_tf * (kBm25K1 + 1.0)) / (weighted_tf + denom_base);
    // SQLite FTS5 negates BM25 so ORDER BY bm25(t) / ORDER BY rank ASC puts best matches first.
    score -= std::max(1.0e-6, idf) * tf_part;
  }
  return score;
}

[[nodiscard]] double ComputeBm25FromDescriptor(const DecodedMatchDescriptor& desc,
                                               std::span<const double> col_weights) noexcept {
  if (desc.total_docs == 0U || desc.phrase_dfs.empty()) {
    return 0.0;
  }
  const double safe_avg = desc.avg_doc_len > 0.0 ? desc.avg_doc_len : 1.0;
  const auto dl = static_cast<double>(desc.doc_token_len);
  const double denom_base = kBm25K1 * (1.0 - kBm25B + kBm25B * (dl / safe_avg));

  double score = 0.0;
  for (std::size_t p = 0U; p < desc.phrase_dfs.size(); ++p) {
    double weighted_tf = 0.0;
    for (const auto& h : desc.hits) {
      if (h.phrase_id == p) {
        const double w = (h.col_index < col_weights.size()) ? col_weights[h.col_index] : 1.0;
        weighted_tf += w;
      }
    }
    if (weighted_tf <= 0.0) {
      continue;
    }
    const auto n_docs = static_cast<double>(desc.total_docs);
    const auto df = static_cast<double>(desc.phrase_dfs[p]);
    const double ratio = (n_docs - df + 0.5) / (df + 0.5);
    const double idf = std::log(std::max(1.0e-6, ratio));
    const double tf_part = (weighted_tf * (kBm25K1 + 1.0)) / (weighted_tf + denom_base);
    score -= std::max(1.0e-6, idf) * tf_part;
  }
  return score;
}

[[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>> CollectMergedByteSpans(
    const DecodedMatchDescriptor& desc, std::uint32_t col_idx, std::uint32_t tok_begin,
    std::uint32_t tok_end) {
  std::vector<std::pair<std::size_t, std::size_t>> spans;
  if (col_idx >= desc.col_tokens.size()) {
    return spans;
  }
  const auto& toks = desc.col_tokens[col_idx];
  for (const auto& h : desc.hits) {
    if (h.col_index != col_idx || h.pos_start >= h.pos_end || h.pos_end <= tok_begin ||
        h.pos_start >= tok_end) {
      continue;
    }
    const std::uint32_t s = std::max(h.pos_start, tok_begin);
    const std::uint32_t e = std::min(h.pos_end, tok_end);
    if (s < toks.size() && e > s && e <= toks.size()) {
      spans.emplace_back(toks[s].byte_start, toks[e - 1U].byte_end);
    }
  }
  std::ranges::sort(spans);
  std::vector<std::pair<std::size_t, std::size_t>> merged;
  for (const auto& sp : spans) {
    if (!merged.empty() && sp.first <= merged.back().second) {
      merged.back().second = std::max(merged.back().second, sp.second);
    } else {
      merged.push_back(sp);
    }
  }
  return merged;
}

[[nodiscard]] std::string RenderHighlightedSlice(
    std::string_view text, std::size_t slice_begin, std::size_t slice_end,
    std::span<const std::pair<std::size_t, std::size_t>> spans, std::string_view open_tag,
    std::string_view close_tag) {
  std::string out;
  out.reserve((slice_end - slice_begin) + (spans.size() * (open_tag.size() + close_tag.size())));
  std::size_t cursor = slice_begin;
  for (const auto& [b, e] : spans) {
    const std::size_t sb = std::clamp(b, slice_begin, slice_end);
    const std::size_t se = std::clamp(e, slice_begin, slice_end);
    if (se <= sb) {
      continue;
    }
    if (sb > cursor) {
      out.append(text.substr(cursor, sb - cursor));
    }
    out.append(open_tag);
    out.append(text.substr(sb, se - sb));
    out.append(close_tag);
    cursor = se;
  }
  if (cursor < slice_end) {
    out.append(text.substr(cursor, slice_end - cursor));
  }
  return out;
}

struct Fts5StoredDoc {
  std::vector<SqlValue> values{};
  std::vector<std::vector<Fts5Token>> tokens{};
  std::uint32_t total_tokens = 0U;

  [[nodiscard]] Fts5StoredDoc Clone() const {
    Fts5StoredDoc copy{};
    copy.values.reserve(values.size());
    for (const SqlValue& v : values) {
      copy.values.push_back(v.Clone());
    }
    copy.tokens = tokens;
    copy.total_tokens = total_tokens;
    return copy;
  }
};

struct Fts5TableData {
  std::map<std::int64_t, Fts5StoredDoc> docs{};
  Fts5InvertedIndex index{};
  std::uint64_t total_token_count = 0U;
  std::int64_t next_rowid = 1;

  [[nodiscard]] Fts5TableData Clone() const {
    Fts5TableData copy{};
    for (const auto& [rid, doc] : docs) {
      copy.docs.emplace(rid, doc.Clone());
    }
    copy.index = index;
    copy.total_token_count = total_token_count;
    copy.next_rowid = next_rowid;
    return copy;
  }
};

constexpr std::uint32_t kFts5ScanAll = 0U;
constexpr std::uint32_t kFts5ScanMatch = 1U << 0U;
constexpr std::uint32_t kFts5ScanRowidEq = 1U << 1U;
constexpr std::uint32_t kFts5OrderRankAsc = 1U << 2U;
constexpr std::uint32_t kFts5OrderRankDesc = 1U << 3U;
constexpr std::uint32_t kFts5OrderRowidDesc = 1U << 4U;

class Fts5Table final : public VirtualTable {
 public:
  Fts5Table(std::string table_name, std::vector<std::string> col_names, std::vector<bool> unindexed,
            Fts5TokenizerConfig tokenizer)
      : table_name_(std::move(table_name)),
        content_table_name_(table_name_ + "_content"),
        col_names_(std::move(col_names)),
        unindexed_(std::move(unindexed)),
        tokenizer_(std::move(tokenizer)) {
    schema_.without_rowid = false;
    for (const std::string& name : col_names_) {
      schema_.columns.push_back(VirtualTableColumnSpec{
          .name = name,
          .declared_type = std::nullopt,
          .collation_name = "BINARY",
          .hidden = false,
      });
    }
    // Hidden table-name column (index = col_names_.size()) for MATCH and aux functions.
    schema_.columns.push_back(VirtualTableColumnSpec{
        .name = table_name_,
        .declared_type = std::nullopt,
        .collation_name = "BINARY",
        .hidden = true,
    });
    // Hidden rank column (index = col_names_.size() + 1) for ORDER BY rank / SELECT rank.
    schema_.columns.push_back(VirtualTableColumnSpec{
        .name = "rank",
        .declared_type = std::nullopt,
        .collation_name = "BINARY",
        .hidden = true,
    });
  }

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }
  [[nodiscard]] bool supports_update() const noexcept override { return true; }

  [[nodiscard]] VirtualTableShadowPersistence shadow_persistence() const noexcept override {
    return VirtualTableShadowPersistence{
        .uses_content_shadow_table = true,
        .content_table_name = content_table_name_,
        .content_column_count = col_names_.size(),
    };
  }

  [[nodiscard]] Status LoadPersistedRows(std::span<const VirtualTableContentRow> rows) override
      try {
    data_ = Fts5TableData{};
    for (const VirtualTableContentRow& row : rows) {
      std::vector<SqlValue> vals;
      vals.resize(col_names_.size());
      for (std::size_t c = 0U; c < col_names_.size() && c < row.columns.size(); ++c) {
        vals[c] = row.columns[c].Clone();
      }
      IndexDocument(row.rowid, std::move(vals));
      if (row.rowid >= data_.next_rowid && row.rowid < std::numeric_limits<std::int64_t>::max()) {
        data_.next_rowid = row.rowid + 1;
      }
    }
    tx_snapshot_.reset();
    shadow_ops_.clear();
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] std::vector<VirtualTableShadowWriteOp> TakeShadowWriteOps() override {
    std::vector<VirtualTableShadowWriteOp> out = std::move(shadow_ops_);
    shadow_ops_.clear();
    return out;
  }

  [[nodiscard]] Status Begin() override try {
    if (!tx_snapshot_.has_value()) {
      tx_snapshot_ = data_.Clone();
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Commit() override {
    tx_snapshot_.reset();
    return {};
  }

  [[nodiscard]] Status Rollback() override {
    if (tx_snapshot_.has_value()) {
      data_ = std::move(*tx_snapshot_);
      tx_snapshot_.reset();
    }
    shadow_ops_.clear();
    return {};
  }

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override {
    const auto num_user_cols = static_cast<int>(col_names_.size());
    const int hidden_tbl_col = num_user_cols;
    const int rank_col = num_user_cols + 1;

    info.constraint_usage.assign(info.constraints.size(), VirtualTableConstraintUsage{});
    int match_idx = -1;
    int match_col = -1;
    int rowid_eq_idx = -1;
    for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
      const auto& c = info.constraints[i];
      if (!c.usable) {
        continue;
      }
      if (c.op == VirtualTableConstraintOp::kMatch && c.column >= 0 && c.column <= hidden_tbl_col) {
        match_idx = static_cast<int>(i);
        match_col = (c.column == hidden_tbl_col) ? -1 : c.column;
        break;
      }
      if (c.op == VirtualTableConstraintOp::kEq && c.column == hidden_tbl_col && match_idx < 0) {
        match_idx = static_cast<int>(i);
        match_col = -1;
      }
      if (c.op == VirtualTableConstraintOp::kEq && c.column == -1 && rowid_eq_idx < 0) {
        rowid_eq_idx = static_cast<int>(i);
      }
    }

    std::uint32_t flags = kFts5ScanAll;
    if (match_idx >= 0) {
      flags |= kFts5ScanMatch;
      info.constraint_usage[static_cast<std::size_t>(match_idx)].argv_index = 1;
      info.constraint_usage[static_cast<std::size_t>(match_idx)].omit = true;
      info.idx_str = std::to_string(match_col);
      info.estimated_cost = 10.0;
      info.estimated_rows = 10;
    } else if (rowid_eq_idx >= 0) {
      flags |= kFts5ScanRowidEq;
      info.constraint_usage[static_cast<std::size_t>(rowid_eq_idx)].argv_index = 1;
      info.constraint_usage[static_cast<std::size_t>(rowid_eq_idx)].omit = true;
      info.estimated_cost = 2.0;
      info.estimated_rows = 1;
      info.idx_flags |= kVirtualTableScanUnique;
    } else {
      info.estimated_cost = static_cast<double>(std::max<std::size_t>(1U, data_.docs.size())) * 5.0;
      info.estimated_rows = static_cast<std::int64_t>(std::max<std::size_t>(1U, data_.docs.size()));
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

  [[nodiscard]] Result<std::int64_t> Update(const VirtualTableUpdateRequest& req) override try {
    if (!tx_snapshot_.has_value()) {
      tx_snapshot_ = data_.Clone();
    }
    const std::size_t num_user_cols = col_names_.size();
    const std::size_t hidden_tbl_col = num_user_cols;

    if (req.kind == VirtualTableUpdateRequest::Kind::kDelete) {
      if (!req.old_rowid.has_value()) {
        return std::unexpected(Fts5Error(ErrorCode::kGeneric, "DELETE requires rowid"));
      }
      RemoveDocument(*req.old_rowid);
      shadow_ops_.push_back(VirtualTableShadowWriteOp{
          .kind = VirtualTableShadowWriteOp::Kind::kDelete,
          .rowid = *req.old_rowid,
          .columns = {},
      });
      return *req.old_rowid;
    }

    // Check for special FTS5 command: INSERT INTO t(t) VALUES('rebuild'|'delete-all'|...)
    if (req.kind == VirtualTableUpdateRequest::Kind::kInsert &&
        req.column_values.size() > hidden_tbl_col &&
        req.column_values[hidden_tbl_col].type() != SqlValueType::kNull) {
      const std::string cmd = SqlValueToText(req.column_values[hidden_tbl_col]);
      if (AsciiEqualNoCase(cmd, "rebuild")) {
        RebuildIndex();
        return 0;
      }
      if (AsciiEqualNoCase(cmd, "optimize") || AsciiEqualNoCase(cmd, "merge") ||
          AsciiEqualNoCase(cmd, "integrity-check")) {
        return 0;
      }
      if (AsciiEqualNoCase(cmd, "delete-all")) {
        data_.docs.clear();
        data_.index.clear();
        data_.total_token_count = 0U;
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .kind = VirtualTableShadowWriteOp::Kind::kDeleteAll,
            .rowid = 0,
            .columns = {},
        });
        return 0;
      }
      return std::unexpected(
          Fts5Error(ErrorCode::kGeneric, "SQL logic error: unknown fts5 command: " + cmd));
    }

    std::int64_t target_rowid = 0;
    if (req.kind == VirtualTableUpdateRequest::Kind::kUpdate) {
      if (!req.old_rowid.has_value()) {
        return std::unexpected(Fts5Error(ErrorCode::kGeneric, "UPDATE requires old rowid"));
      }
      target_rowid = req.new_rowid.value_or(*req.old_rowid);
      if (target_rowid != *req.old_rowid && data_.docs.contains(target_rowid)) {
        if (req.on_conflict == VirtualTableConflictAction::kIgnore) {
          return *req.old_rowid;
        }
        if (req.on_conflict != VirtualTableConflictAction::kReplace) {
          return std::unexpected(
              Fts5Error(ErrorCode::kConstraint, "UNIQUE constraint failed: rowid"));
        }
        RemoveDocument(target_rowid);
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .kind = VirtualTableShadowWriteOp::Kind::kDelete,
            .rowid = target_rowid,
            .columns = {},
        });
      }
      RemoveDocument(*req.old_rowid);
      if (target_rowid != *req.old_rowid) {
        shadow_ops_.push_back(VirtualTableShadowWriteOp{
            .kind = VirtualTableShadowWriteOp::Kind::kDelete,
            .rowid = *req.old_rowid,
            .columns = {},
        });
      }
    } else {
      if (req.new_rowid.has_value()) {
        target_rowid = *req.new_rowid;
        if (data_.docs.contains(target_rowid)) {
          if (req.on_conflict == VirtualTableConflictAction::kIgnore) {
            return target_rowid;
          }
          if (req.on_conflict != VirtualTableConflictAction::kReplace) {
            return std::unexpected(
                Fts5Error(ErrorCode::kConstraint, "UNIQUE constraint failed: rowid"));
          }
          RemoveDocument(target_rowid);
        }
      } else {
        target_rowid = data_.next_rowid;
        while (data_.docs.contains(target_rowid)) {
          ++target_rowid;
        }
      }
    }

    if (target_rowid >= data_.next_rowid &&
        target_rowid < std::numeric_limits<std::int64_t>::max()) {
      data_.next_rowid = target_rowid + 1;
    }

    std::vector<SqlValue> user_vals;
    user_vals.resize(num_user_cols);
    for (std::size_t c = 0U; c < num_user_cols && c < req.column_values.size(); ++c) {
      user_vals[c] = req.column_values[c].Clone();
    }

    std::vector<SqlValue> persisted_vals;
    persisted_vals.reserve(num_user_cols);
    for (const SqlValue& v : user_vals) {
      persisted_vals.push_back(v.Clone());
    }
    IndexDocument(target_rowid, std::move(user_vals));
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .kind = VirtualTableShadowWriteOp::Kind::kUpsert,
        .rowid = target_rowid,
        .columns = std::move(persisted_vals),
    });
    return target_rowid;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override;

  [[nodiscard]] const Fts5TableData& data() const noexcept { return data_; }
  [[nodiscard]] const Fts5TokenizerConfig& tokenizer() const noexcept { return tokenizer_; }
  [[nodiscard]] std::span<const std::string> col_names() const noexcept { return col_names_; }

 private:
  void IndexDocument(std::int64_t rowid, std::vector<SqlValue> values) {
    Fts5StoredDoc doc{};
    doc.values = std::move(values);
    doc.tokens.resize(col_names_.size());
    for (std::size_t c = 0U; c < col_names_.size(); ++c) {
      const std::string text = SqlValueToText(doc.values[c]);
      auto toks = TokenizeFts5Text(tokenizer_, text);
      if (!unindexed_[c]) {
        doc.total_tokens += static_cast<std::uint32_t>(toks.size());
        for (const Fts5Token& tok : toks) {
          auto& postings = data_.index[tok.term];
          const Fts5Posting entry{
              .rowid = rowid,
              .col_index = static_cast<std::uint32_t>(c),
              .position = tok.position,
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
          postings.insert(pos, entry);
        }
      }
      doc.tokens[c] = std::move(toks);
    }
    data_.total_token_count += doc.total_tokens;
    data_.docs.insert_or_assign(rowid, std::move(doc));
  }

  void RemoveDocument(std::int64_t rowid) {
    const auto it = data_.docs.find(rowid);
    if (it == data_.docs.end()) {
      return;
    }
    const Fts5StoredDoc& doc = it->second;
    if (data_.total_token_count >= doc.total_tokens) {
      data_.total_token_count -= doc.total_tokens;
    } else {
      data_.total_token_count = 0U;
    }
    for (std::size_t c = 0U; c < doc.tokens.size(); ++c) {
      if (unindexed_[c]) {
        continue;
      }
      for (const Fts5Token& tok : doc.tokens[c]) {
        const auto idx_it = data_.index.find(tok.term);
        if (idx_it != data_.index.end()) {
          std::erase_if(idx_it->second,
                        [rowid](const Fts5Posting& p) noexcept { return p.rowid == rowid; });
          if (idx_it->second.empty()) {
            data_.index.erase(idx_it);
          }
        }
      }
    }
    data_.docs.erase(it);
  }

  void RebuildIndex() {
    data_.index.clear();
    data_.total_token_count = 0U;
    std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> existing;
    existing.reserve(data_.docs.size());
    for (const auto& [rid, doc] : data_.docs) {
      std::vector<SqlValue> vals;
      vals.reserve(doc.values.size());
      for (const SqlValue& v : doc.values) {
        vals.push_back(v.Clone());
      }
      existing.emplace_back(rid, std::move(vals));
    }
    data_.docs.clear();
    for (auto& [rid, vals] : existing) {
      IndexDocument(rid, std::move(vals));
    }
  }

  std::string table_name_{};
  std::string content_table_name_{};
  std::vector<std::string> col_names_{};
  std::vector<bool> unindexed_{};
  Fts5TokenizerConfig tokenizer_{};
  VirtualTableSchema schema_{};
  Fts5TableData data_{};
  std::optional<Fts5TableData> tx_snapshot_{};
  std::vector<VirtualTableShadowWriteOp> shadow_ops_{};
};

class Fts5Cursor final : public VirtualTableCursor {
 public:
  explicit Fts5Cursor(const Fts5Table& table) noexcept : table_(table) {}

  [[nodiscard]] Status Filter(int idx_num, std::string_view idx_str,
                              std::span<const SqlValue> args) override try {
    rows_.clear();
    phrase_dfs_.clear();
    pos_ = 0U;
    const Fts5TableData& d = table_.data();
    total_docs_ = d.docs.size();
    avg_doc_len_ = total_docs_ > 0U
                       ? static_cast<double>(d.total_token_count) / static_cast<double>(total_docs_)
                       : 1.0;

    const auto flags = static_cast<std::uint32_t>(idx_num);
    if ((flags & kFts5ScanMatch) != 0U) {
      if (args.empty() || args[0].type() == SqlValueType::kNull) {
        return {};
      }
      int default_col = -1;
      if (!idx_str.empty()) {
        default_col = std::stoi(std::string{idx_str});
      }
      const std::string query_text = SqlValueToText(args[0]);
      auto ast = ParseFts5Query(query_text, table_.tokenizer(), table_.col_names(), default_col);
      if (!ast.has_value()) {
        return std::unexpected(std::move(ast.error()));
      }
      Fts5QueryEvalResult eval = EvaluateFts5Query(**ast, d.index, table_.col_names().size());
      phrase_dfs_ = std::move(eval.phrase_doc_freq);
      rows_.reserve(eval.docs.size());
      for (Fts5DocMatch& dm : eval.docs) {
        const auto doc_it = d.docs.find(dm.rowid);
        if (doc_it == d.docs.end()) {
          continue;
        }
        const Bm25DocStats stats{
            .total_docs = total_docs_,
            .avg_doc_len = avg_doc_len_,
            .doc_token_len = doc_it->second.total_tokens,
        };
        const double rank = ComputeBm25Score(stats, phrase_dfs_, dm.hits, {});
        rows_.push_back(ResultRow{
            .rowid = dm.rowid,
            .rank = rank,
            .hits = std::move(dm.hits),
        });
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

    if ((flags & kFts5ScanRowidEq) != 0U) {
      if (!args.empty() && args[0].type() == SqlValueType::kInteger) {
        if (const auto rid_opt = args[0].integer_value();
            rid_opt.has_value() && d.docs.contains(*rid_opt)) {
          rows_.push_back(ResultRow{.rowid = *rid_opt, .rank = 0.0, .hits = {}});
        }
      }
      return {};
    }

    rows_.reserve(d.docs.size());
    for (const auto& [rid, doc] : d.docs) {
      static_cast<void>(doc);
      rows_.push_back(ResultRow{.rowid = rid, .rank = 0.0, .hits = {}});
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
    const ResultRow& r = rows_[pos_];
    const auto doc_it = table_.data().docs.find(r.rowid);
    if (doc_it == table_.data().docs.end()) {
      return SqlValue{};
    }
    const Fts5StoredDoc& doc = doc_it->second;
    const std::size_t num_cols = table_.col_names().size();
    if (column_index < num_cols) {
      return doc.values[column_index].Clone();
    }
    if (column_index == num_cols + 1U) {
      return SqlValue::Real(r.rank);
    }
    if (column_index == num_cols) {
      // Encode self-contained FTS5 match descriptor BLOB for bm25(), highlight(), snippet().
      std::vector<std::byte> raw;
      raw.reserve(256U);
      for (const std::uint8_t b : kMatchDescMagic) {
        raw.push_back(static_cast<std::byte>(b));
      }
      AppendU32(raw, static_cast<std::uint32_t>(num_cols));
      AppendU32(raw, doc.total_tokens);
      AppendDouble(raw, avg_doc_len_);
      AppendU64(raw, total_docs_);
      AppendU32(raw, static_cast<std::uint32_t>(phrase_dfs_.size()));
      for (const std::size_t df : phrase_dfs_) {
        AppendU64(raw, static_cast<std::uint64_t>(df));
      }
      for (std::size_t c = 0U; c < num_cols; ++c) {
        const std::string text = SqlValueToText(doc.values[c]);
        AppendString(raw, text);
        AppendU32(raw, static_cast<std::uint32_t>(doc.tokens[c].size()));
        for (const Fts5Token& tok : doc.tokens[c]) {
          AppendU32(raw, static_cast<std::uint32_t>(tok.byte_start));
          AppendU32(raw, static_cast<std::uint32_t>(tok.byte_end));
        }
      }
      AppendU32(raw, static_cast<std::uint32_t>(r.hits.size()));
      for (const Fts5MatchHit& h : r.hits) {
        AppendU32(raw, h.col_index);
        AppendU32(raw, h.pos_start);
        AppendU32(raw, h.pos_end);
        AppendU32(raw, static_cast<std::uint32_t>(h.phrase_id));
      }
      return SqlValue::Blob(ByteBuffer::CopyOf(ByteView{raw.data(), raw.size()}));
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
    std::vector<Fts5MatchHit> hits{};
  };

  const Fts5Table& table_;
  std::vector<ResultRow> rows_{};
  std::vector<std::size_t> phrase_dfs_{};
  std::uint64_t total_docs_ = 0U;
  double avg_doc_len_ = 1.0;
  std::size_t pos_ = 0U;
};

Result<std::unique_ptr<VirtualTableCursor>> Fts5Table::OpenCursor() {
  try {
    return std::make_unique<Fts5Cursor>(*this);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

[[nodiscard]] Result<std::shared_ptr<VirtualTable>> BuildFts5Table(
    std::string_view table_name, std::span<const std::string_view> args) try {
  std::vector<std::string> col_names;
  std::vector<bool> unindexed;
  Fts5TokenizerConfig tokenizer{};

  for (const std::string_view raw_arg : args) {
    const std::string_view trimmed = TrimAscii(raw_arg);
    if (trimmed.empty()) {
      continue;
    }
    // Check for key = value option (outside quotes).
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
      const std::string_view key = TrimAscii(trimmed.substr(0U, *eq_pos));
      const std::string val = UnquoteValue(trimmed.substr(*eq_pos + 1U));
      if (AsciiEqualNoCase(key, "tokenize")) {
        auto parsed_tok = ParseFts5TokenizerSpec(val);
        if (!parsed_tok.has_value()) {
          return std::unexpected(std::move(parsed_tok.error()));
        }
        tokenizer = std::move(*parsed_tok);
      } else if (AsciiEqualNoCase(key, "prefix") || AsciiEqualNoCase(key, "columnsize") ||
                 AsciiEqualNoCase(key, "detail") || AsciiEqualNoCase(key, "content") ||
                 AsciiEqualNoCase(key, "content_rowid") ||
                 AsciiEqualNoCase(key, "contentless_delete")) {
        // Accepted standard FTS5 configuration directives.
      } else {
        return std::unexpected(
            Fts5Error(ErrorCode::kGeneric, "unrecognized option: \"" + std::string{key} + "\""));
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
      return std::unexpected(Fts5Error(ErrorCode::kGeneric, "empty fts5 column name"));
    }
    if (AsciiEqualNoCase(col_name, "rank") || AsciiEqualNoCase(col_name, table_name)) {
      return std::unexpected(
          Fts5Error(ErrorCode::kGeneric, "reserved fts5 column name: " + col_name));
    }
    for (const std::string& existing : col_names) {
      if (AsciiEqualNoCase(existing, col_name)) {
        return std::unexpected(
            Fts5Error(ErrorCode::kGeneric, "duplicate column name: " + col_name));
      }
    }
    const std::string_view rest = TrimAscii(trimmed.substr(i));
    bool is_unindexed = false;
    if (!rest.empty()) {
      if (AsciiEqualNoCase(rest, "UNINDEXED")) {
        is_unindexed = true;
      } else {
        return std::unexpected(
            Fts5Error(ErrorCode::kGeneric, "unrecognized column option: " + std::string{rest}));
      }
    }
    col_names.push_back(std::move(col_name));
    unindexed.push_back(is_unindexed);
  }

  if (col_names.empty()) {
    return std::unexpected(
        Fts5Error(ErrorCode::kGeneric, "fts5 table requires at least one column"));
  }
  return std::make_shared<Fts5Table>(std::string{table_name}, std::move(col_names),
                                     std::move(unindexed), std::move(tokenizer));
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

std::shared_ptr<VirtualTableModule> CreateFts5Module() { return std::make_shared<Fts5Module>(); }

Result<SqlValue> Fts5MatchFallbackFunction(const ScalarFunctionContext&,
                                           std::span<const SqlValue>) {
  return std::unexpected(
      Fts5Error(ErrorCode::kGeneric, "unable to use function MATCH in the requested context"));
}

Result<SqlValue> Fts5Bm25Function(const ScalarFunctionContext&,
                                  std::span<const SqlValue> args) try {
  if (args.empty()) {
    return std::unexpected(
        Fts5Error(ErrorCode::kGeneric, "wrong number of arguments to function bm25()"));
  }
  auto desc = DecodeMatchDescriptor(args[0]);
  if (!desc.has_value()) {
    return std::unexpected(std::move(desc.error()));
  }
  std::vector<double> weights;
  if (args.size() > 1U) {
    if (args.size() - 1U > desc->num_cols) {
      return std::unexpected(
          Fts5Error(ErrorCode::kGeneric, "wrong number of arguments to function bm25()"));
    }
    weights.reserve(args.size() - 1U);
    for (std::size_t i = 1U; i < args.size(); ++i) {
      if (const auto rv = args[i].real_value();
          args[i].type() == SqlValueType::kReal && rv.has_value()) {
        weights.push_back(*rv);
      } else if (const auto iv = args[i].integer_value();
                 args[i].type() == SqlValueType::kInteger && iv.has_value()) {
        weights.push_back(static_cast<double>(*iv));
      } else {
        weights.push_back(0.0);
      }
    }
  }
  return SqlValue::Real(ComputeBm25FromDescriptor(*desc, weights));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5HighlightFunction(const ScalarFunctionContext&,
                                       std::span<const SqlValue> args) try {
  if (args.size() != 4U) {
    return std::unexpected(
        Fts5Error(ErrorCode::kGeneric, "wrong number of arguments to function highlight()"));
  }
  auto desc = DecodeMatchDescriptor(args[0]);
  if (!desc.has_value()) {
    return std::unexpected(std::move(desc.error()));
  }
  const std::int64_t col_i64 =
      args[1].type() == SqlValueType::kInteger ? args[1].integer_value().value_or(-1) : -1;
  if (col_i64 < 0 || std::cmp_greater_equal(col_i64, desc->num_cols)) {
    return std::unexpected(Fts5Error(ErrorCode::kOutOfRange, "column index out of range"));
  }
  const auto col_idx = static_cast<std::uint32_t>(col_i64);
  const std::string open_tag = SqlValueToText(args[2]);
  const std::string close_tag = SqlValueToText(args[3]);
  const std::string_view text = desc->col_texts[col_idx];
  const auto total_toks = static_cast<std::uint32_t>(desc->col_tokens[col_idx].size());
  const auto spans = CollectMergedByteSpans(*desc, col_idx, 0U, total_toks);
  return SqlValue::Text(RenderHighlightedSlice(text, 0U, text.size(), spans, open_tag, close_tag));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5SnippetFunction(const ScalarFunctionContext&,
                                     std::span<const SqlValue> args) try {
  if (args.size() != 6U) {
    return std::unexpected(
        Fts5Error(ErrorCode::kGeneric, "wrong number of arguments to function snippet()"));
  }
  auto desc = DecodeMatchDescriptor(args[0]);
  if (!desc.has_value()) {
    return std::unexpected(std::move(desc.error()));
  }
  const std::int64_t req_col =
      args[1].type() == SqlValueType::kInteger ? args[1].integer_value().value_or(-1) : -1;
  if (req_col < -1 || (req_col >= 0 && std::cmp_greater_equal(req_col, desc->num_cols))) {
    return std::unexpected(Fts5Error(ErrorCode::kOutOfRange, "column index out of range"));
  }
  const std::string open_tag = SqlValueToText(args[2]);
  const std::string close_tag = SqlValueToText(args[3]);
  const std::string ellipsis = SqlValueToText(args[4]);
  const std::int64_t max_tok_i64 =
      args[5].type() == SqlValueType::kInteger ? args[5].integer_value().value_or(0) : 0;
  if (max_tok_i64 <= 0 || max_tok_i64 > 64) {
    return std::unexpected(Fts5Error(ErrorCode::kOutOfRange, "snippet token limit out of range"));
  }
  const auto max_toks = static_cast<std::uint32_t>(max_tok_i64);

  std::uint32_t chosen_col = 0U;
  if (req_col >= 0) {
    chosen_col = static_cast<std::uint32_t>(req_col);
  } else {
    // Auto-select column with the most matched hits.
    std::size_t best_hits = 0U;
    for (std::uint32_t c = 0U; c < desc->num_cols; ++c) {
      std::size_t cnt = 0U;
      for (const auto& h : desc->hits) {
        if (h.col_index == c) {
          ++cnt;
        }
      }
      if (cnt > best_hits) {
        best_hits = cnt;
        chosen_col = c;
      }
    }
  }

  const std::string_view text = desc->col_texts[chosen_col];
  const auto& toks = desc->col_tokens[chosen_col];
  const auto total_toks = static_cast<std::uint32_t>(toks.size());
  if (total_toks == 0U) {
    return SqlValue::Text(std::string{text});
  }

  // Pick the window [win_start, win_end) of up to max_toks tokens with maximum match hits.
  std::uint32_t best_start = 0U;
  std::uint32_t best_end = std::min(total_toks, max_toks);
  if (total_toks > max_toks) {
    std::size_t best_score = 0U;
    for (std::uint32_t start = 0U; start + max_toks <= total_toks; ++start) {
      const std::uint32_t end = start + max_toks;
      std::size_t score = 0U;
      for (const auto& h : desc->hits) {
        if (h.col_index == chosen_col && h.pos_start < end && h.pos_end > start) {
          ++score;
        }
      }
      if (score > best_score) {
        best_score = score;
        best_start = start;
        best_end = end;
      }
    }
  }

  const std::size_t slice_begin = (best_start == 0U) ? 0U : toks[best_start].byte_start;
  const std::size_t slice_end =
      (best_end >= total_toks) ? text.size() : toks[best_end - 1U].byte_end;
  const auto spans = CollectMergedByteSpans(*desc, chosen_col, best_start, best_end);
  std::string rendered =
      RenderHighlightedSlice(text, slice_begin, slice_end, spans, open_tag, close_tag);
  if (best_start > 0U) {
    rendered.insert(0U, ellipsis);
  }
  if (best_end < total_toks) {
    rendered.append(ellipsis);
  }
  return SqlValue::Text(std::move(rendered));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5SourceIdFunction(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Text("fts5: modern-sqlite 3.54.0-compat");
}

}  // namespace modern_sqlite::fts5_detail
