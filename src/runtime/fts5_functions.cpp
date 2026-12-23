#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fts5_vtab.hpp"
#include "fts5_vtab_internal.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::fts5_detail {
namespace {

constexpr std::array<std::uint8_t, 8> kMatchDescMagic = {'M', 'S', 'F',   'T',
                                                         'S', '5', 0x01U, 0x00U};
constexpr double kBm25K1 = 1.2;
constexpr double kBm25B = 0.75;
constexpr std::size_t kMaxFts5HighlightOutputBytes = std::size_t{64U} * 1024U * 1024U;

constexpr std::uint32_t kMatchDescNullString = 0xffffffffU;

struct ByteReader {
  ByteView data;
  std::size_t pos = 0U;

  [[nodiscard]] std::size_t Remaining() const noexcept {
    return pos <= data.size() ? (data.size() - pos) : 0U;
  }

  [[nodiscard]] bool ReadU32(std::uint32_t& out) noexcept {
    if (Remaining() < sizeof(out)) {
      return false;
    }
    std::memcpy(&out, data.data() + pos, sizeof(out));
    pos += sizeof(out);
    return true;
  }

  [[nodiscard]] bool ReadU64(std::uint64_t& out) noexcept {
    if (Remaining() < sizeof(out)) {
      return false;
    }
    std::memcpy(&out, data.data() + pos, sizeof(out));
    pos += sizeof(out);
    return true;
  }

  [[nodiscard]] bool ReadDouble(double& out) noexcept {
    if (Remaining() < sizeof(out)) {
      return false;
    }
    std::memcpy(&out, data.data() + pos, sizeof(out));
    pos += sizeof(out);
    return true;
  }

  [[nodiscard]] bool ReadNullableString(std::string_view& out, bool& is_null) noexcept {
    std::uint32_t len = 0U;
    if (!ReadU32(len)) {
      return false;
    }
    if (len == kMatchDescNullString) {
      out = {};
      is_null = true;
      return true;
    }
    if (static_cast<std::size_t>(len) > Remaining()) {
      return false;
    }
    out = std::string_view{reinterpret_cast<const char*>(data.data() + pos), len};
    pos += len;
    is_null = false;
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
  std::vector<bool> col_is_null{};
  std::vector<std::vector<TokenSpan>> col_tokens{};
  std::vector<Hit> hits{};
};

[[nodiscard]] Result<DecodedMatchDescriptor> DecodeMatchDescriptor(const SqlValue& arg) {
  const auto blob_opt = arg.blob_value();
  if (arg.type() != SqlValueType::Blob || !blob_opt.has_value()) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "unable to use function in the requested context"));
  }
  const ByteView view = *blob_opt;
  if (view.size() < kMatchDescMagic.size() ||
      std::memcmp(view.data(), kMatchDescMagic.data(), kMatchDescMagic.size()) != 0) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "unable to use function in the requested context"));
  }
  ByteReader r{.data = view, .pos = kMatchDescMagic.size()};
  DecodedMatchDescriptor desc{};
  std::uint32_t num_phrases = 0U;
  if (!r.ReadU32(desc.num_cols) || !r.ReadU32(desc.doc_token_len) ||
      !r.ReadDouble(desc.avg_doc_len) || !r.ReadU64(desc.total_docs) || !r.ReadU32(num_phrases)) {
    return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
  }
  constexpr std::uint32_t kMaxMatchDescCols = 4096U;
  if (desc.num_cols == 0U || desc.num_cols > kMaxMatchDescCols) {
    return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
  }
  if (!std::isfinite(desc.avg_doc_len) || desc.avg_doc_len <= 0.0) {
    desc.avg_doc_len = 1.0;
  }
  if (static_cast<std::size_t>(num_phrases) > r.Remaining() / sizeof(std::uint64_t)) {
    return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
  }
  desc.phrase_dfs.resize(num_phrases);
  for (std::uint32_t p = 0U; p < num_phrases; ++p) {
    if (!r.ReadU64(desc.phrase_dfs[p])) {
      return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
    }
  }
  if (static_cast<std::size_t>(desc.num_cols) > r.Remaining() / (2U * sizeof(std::uint32_t))) {
    return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
  }
  desc.col_texts.resize(desc.num_cols);
  desc.col_is_null.assign(desc.num_cols, false);
  desc.col_tokens.resize(desc.num_cols);
  for (std::uint32_t c = 0U; c < desc.num_cols; ++c) {
    bool is_null = false;
    if (!r.ReadNullableString(desc.col_texts[c], is_null)) {
      return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
    }
    desc.col_is_null[c] = is_null;
    const std::size_t text_len = desc.col_texts[c].size();
    std::uint32_t tok_count = 0U;
    if (!r.ReadU32(tok_count) ||
        static_cast<std::size_t>(tok_count) > r.Remaining() / (2U * sizeof(std::uint32_t))) {
      return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
    }
    desc.col_tokens[c].resize(tok_count);
    for (std::uint32_t t = 0U; t < tok_count; ++t) {
      auto& span = desc.col_tokens[c][t];
      if (!r.ReadU32(span.byte_start) || !r.ReadU32(span.byte_end) ||
          span.byte_start > span.byte_end || static_cast<std::size_t>(span.byte_end) > text_len) {
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
      }
    }
  }
  std::uint32_t hit_count = 0U;
  if (!r.ReadU32(hit_count) ||
      static_cast<std::size_t>(hit_count) > r.Remaining() / (4U * sizeof(std::uint32_t))) {
    return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
  }
  desc.hits.resize(hit_count);
  for (std::uint32_t h = 0U; h < hit_count; ++h) {
    auto& hit = desc.hits[h];
    if (!r.ReadU32(hit.col_index) || !r.ReadU32(hit.pos_start) || !r.ReadU32(hit.pos_end) ||
        !r.ReadU32(hit.phrase_id)) {
      return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
    }
    if (hit.col_index >= desc.num_cols || hit.pos_start > hit.pos_end ||
        static_cast<std::size_t>(hit.pos_end) > desc.col_tokens[hit.col_index].size() ||
        static_cast<std::size_t>(hit.phrase_id) >= desc.phrase_dfs.size()) {
      return std::unexpected(Error::Create(ErrorCode::Corruption, "corrupt fts5 match descriptor"));
    }
  }
  return desc;
}

template <typename DocFreqT>
[[nodiscard]] double ComputeBm25FromWeightedTfs(const Fts5Bm25DocStats& stats,
                                                std::span<const DocFreqT> phrase_dfs,
                                                std::span<const double> weighted_tfs) noexcept {
  if (stats.total_docs == 0U || phrase_dfs.empty()) {
    return 0.0;
  }
  const double safe_avg = stats.avg_doc_len > 0.0 ? stats.avg_doc_len : 1.0;
  const auto dl = static_cast<double>(stats.doc_token_len);
  const double denom_base = kBm25K1 * (1.0 - kBm25B + kBm25B * (dl / safe_avg));

  double score = 0.0;
  for (std::size_t p = 0U; p < phrase_dfs.size(); ++p) {
    const double weighted_tf = weighted_tfs[p];
    if (!(weighted_tf > 0.0)) {
      continue;
    }
    const auto n_docs = static_cast<double>(stats.total_docs);
    const auto df = static_cast<double>(phrase_dfs[p]);
    const double ratio = (n_docs - df + 0.5) / (df + 0.5);
    const double idf = std::log(std::max(1.0e-6, ratio));
    const double tf_part = std::isinf(weighted_tf)
                               ? (kBm25K1 + 1.0)
                               : ((weighted_tf * (kBm25K1 + 1.0)) / (weighted_tf + denom_base));
    // SQLite FTS5 negates BM25 so ORDER BY bm25(t) / ORDER BY rank ASC puts best matches first.
    score -= std::max(1.0e-6, idf) * tf_part;
  }
  return score;
}

[[nodiscard]] double ComputeBm25FromDescriptor(const DecodedMatchDescriptor& desc,
                                               std::span<const double> col_weights) {
  if (desc.total_docs == 0U || desc.phrase_dfs.empty()) {
    return 0.0;
  }
  std::vector<double> weighted_tfs(desc.phrase_dfs.size(), 0.0);
  for (const auto& h : desc.hits) {
    if (h.phrase_id < desc.phrase_dfs.size()) {
      const double w = (h.col_index < col_weights.size()) ? col_weights[h.col_index] : 1.0;
      if (!std::isnan(w)) {
        weighted_tfs[h.phrase_id] += w;
      }
    }
  }
  const Fts5Bm25DocStats stats{
      .total_docs = desc.total_docs,
      .avg_doc_len = desc.avg_doc_len,
      .doc_token_len = desc.doc_token_len,
  };
  return ComputeBm25FromWeightedTfs(stats, std::span<const std::uint64_t>{desc.phrase_dfs},
                                    weighted_tfs);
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
      const std::size_t b = toks[s].byte_start;
      const std::size_t end_b = toks[e - 1U].byte_end;
      if (b < end_b) {
        spans.emplace_back(b, end_b);
      }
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

[[nodiscard]] Result<std::string> RenderHighlightedSlice(
    std::string_view text, std::size_t slice_begin, std::size_t slice_end,
    std::span<const std::pair<std::size_t, std::size_t>> spans, std::string_view open_tag,
    std::string_view close_tag) {
  slice_end = std::min(slice_end, text.size());
  slice_begin = std::min(slice_begin, slice_end);
  const std::size_t base_len = slice_end - slice_begin;
  if (base_len > kMaxFts5HighlightOutputBytes || open_tag.size() > kMaxFts5HighlightOutputBytes ||
      close_tag.size() > kMaxFts5HighlightOutputBytes - open_tag.size()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  const std::size_t tag_pair_len = open_tag.size() + close_tag.size();
  std::size_t effective_spans = 0U;
  for (const auto& [b, e] : spans) {
    const std::size_t sb = std::clamp(b, slice_begin, slice_end);
    const std::size_t se = std::clamp(e, slice_begin, slice_end);
    if (se > sb) {
      ++effective_spans;
    }
  }
  if (tag_pair_len > 0U &&
      effective_spans > (kMaxFts5HighlightOutputBytes - base_len) / tag_pair_len) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  std::string out;
  out.reserve(base_len + (effective_spans * tag_pair_len));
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

}  // namespace

std::string SqlValueToFts5Text(const SqlValue& val) {
  switch (val.type()) {
    case SqlValueType::Null:
      return {};
    case SqlValueType::Text:
      return val.text_value().has_value() ? std::string{val.text_value()->bytes()} : std::string{};
    case SqlValueType::Integer:
      return std::to_string(val.integer_value().value_or(0));
    case SqlValueType::Real: {
      std::array<char, 64> buf{};
      const int n = std::snprintf(buf.data(), buf.size(), "%.15g", val.real_value().value_or(0.0));
      return n > 0 ? std::string{buf.data(), static_cast<std::size_t>(n)} : std::string{};
    }
    case SqlValueType::Blob:
      if (const auto bv = val.blob_value(); bv.has_value() && !bv->empty()) {
        return {reinterpret_cast<const char*>(bv->data()), bv->size()};
      }
      return {};
  }
  return {};
}

std::optional<std::int64_t> TryExtractFts5ConfigInt(const SqlValue& val) noexcept {
  if (val.type() == SqlValueType::Integer) {
    return val.integer_value();
  }
  if (const auto tv = val.text_value(); val.type() == SqlValueType::Text && tv.has_value()) {
    std::string_view sv = TrimAsciiSpace(tv->bytes());
    if (sv.empty()) {
      return std::nullopt;
    }
    if (sv.front() == '+') {
      sv.remove_prefix(1U);
    }
    std::int64_t out = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
      return out;
    }
  }
  return std::nullopt;
}

std::string SingleQuoteFts5Ident(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 2U);
  out.push_back('\'');
  for (const char ch : name) {
    if (ch == '\'') {
      out.push_back('\'');
    }
    out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

std::uint64_t SumU64(std::span<const std::uint64_t> values) noexcept {
  std::uint64_t total = 0U;
  for (const std::uint64_t v : values) {
    total += v;
  }
  return total;
}

std::uint32_t SumU32(std::span<const std::uint32_t> values) noexcept {
  std::uint64_t total = 0U;
  for (const std::uint32_t v : values) {
    total += v;
  }
  return static_cast<std::uint32_t>(
      std::min<std::uint64_t>(total, (std::numeric_limits<std::uint32_t>::max)()));
}

double ComputeFts5Bm25Score(const Fts5Bm25DocStats& stats, std::span<const std::size_t> phrase_dfs,
                            std::span<const Fts5MatchHit> hits,
                            std::span<const double> col_weights) {
  if (stats.total_docs == 0U || phrase_dfs.empty()) {
    return 0.0;
  }
  constexpr std::size_t kStackPhrases = 16U;
  std::array<double, kStackPhrases> stack_tfs{};
  std::vector<double> heap_tfs;
  std::span<double> weighted_tfs;
  if (phrase_dfs.size() <= kStackPhrases) {
    weighted_tfs = std::span<double>{stack_tfs.data(), phrase_dfs.size()};
  } else {
    heap_tfs.assign(phrase_dfs.size(), 0.0);
    weighted_tfs = heap_tfs;
  }
  for (const Fts5MatchHit& h : hits) {
    if (h.phrase_id < phrase_dfs.size()) {
      const double w = (h.col_index < col_weights.size()) ? col_weights[h.col_index] : 1.0;
      if (!std::isnan(w)) {
        weighted_tfs[h.phrase_id] += w;
      }
    }
  }
  return ComputeBm25FromWeightedTfs(stats, phrase_dfs, weighted_tfs);
}

Result<SqlValue> EncodeFts5MatchDescriptor(std::size_t num_cols, const Fts5StoredDoc* doc,
                                           const Fts5Bm25DocStats& stats,
                                           std::span<const std::size_t> phrase_dfs,
                                           std::span<const Fts5MatchHit> hits,
                                           Fts5DetailMode detail) try {
  static_cast<void>(detail);
  // Precompute exact byte size so we write directly into one ByteBuffer (zero intermediate
  // std::vector<uint8_t> and zero std::string copy for ordinary SqlValueType::Text columns).
  constexpr std::size_t kStackCols = 16U;
  std::array<std::string_view, kStackCols> stack_views{};
  std::vector<std::string_view> heap_views;
  std::span<std::string_view> col_views;
  if (num_cols <= kStackCols) {
    col_views = std::span<std::string_view>{stack_views.data(), num_cols};
  } else {
    heap_views.resize(num_cols);
    col_views = heap_views;
  }
  std::vector<std::string> converted_storage;

  const auto add_bytes = [](std::size_t& acc, std::size_t delta) noexcept -> bool {
    if (delta > std::numeric_limits<std::size_t>::max() - acc) {
      return false;
    }
    acc += delta;
    return true;
  };
  constexpr std::size_t kMaxSize = std::numeric_limits<std::size_t>::max();
  if (phrase_dfs.size() > kMaxSize / sizeof(std::uint64_t) ||
      hits.size() > kMaxSize / (4U * sizeof(std::uint32_t))) {
    return std::unexpected(Error::OutOfMemory());
  }
  std::size_t total_bytes =
      kMatchDescMagic.size() + sizeof(std::uint32_t) * 4U + sizeof(double) + sizeof(std::uint64_t);
  if (!add_bytes(total_bytes, phrase_dfs.size() * sizeof(std::uint64_t)) ||
      !add_bytes(total_bytes, hits.size() * (4U * sizeof(std::uint32_t)))) {
    return std::unexpected(Error::OutOfMemory());
  }
  for (std::size_t c = 0U; c < num_cols; ++c) {
    if (!add_bytes(total_bytes, 2U * sizeof(std::uint32_t))) {
      return std::unexpected(Error::OutOfMemory());
    }
    if (doc != nullptr && c < doc->values.size() && c < doc->tokens.size() &&
        doc->values[c].type() != SqlValueType::Null) {
      std::string_view sv{};
      if (const auto tv = doc->values[c].text_value();
          doc->values[c].type() == SqlValueType::Text && tv.has_value()) {
        sv = tv->bytes();
      } else {
        // Reserve once before taking any string_view into converted_storage so subsequent pushes
        // can never reallocate and invalidate earlier col_views entries.
        if (converted_storage.empty()) {
          converted_storage.reserve(num_cols - c);
        }
        converted_storage.push_back(SqlValueToFts5Text(doc->values[c]));
        sv = converted_storage.back();
      }
      col_views[c] = sv;
      if (doc->tokens[c].size() > kMaxSize / (2U * sizeof(std::uint32_t)) ||
          !add_bytes(total_bytes, sv.size()) ||
          !add_bytes(total_bytes, doc->tokens[c].size() * (2U * sizeof(std::uint32_t)))) {
        return std::unexpected(Error::OutOfMemory());
      }
    }
  }

  ByteBuffer buf{ByteCount{total_bytes}};
  std::byte* dst = buf.mutable_view().data();
  std::size_t pos = 0U;
  const auto write_raw = [&](const void* src, std::size_t n) noexcept {
    if (n != 0U) {
      std::memcpy(dst + pos, src, n);
      pos += n;
    }
  };
  const auto write_u32 = [&](std::uint32_t v) noexcept { write_raw(&v, sizeof(v)); };
  const auto write_u64 = [&](std::uint64_t v) noexcept { write_raw(&v, sizeof(v)); };
  const auto write_double = [&](double v) noexcept { write_raw(&v, sizeof(v)); };

  write_raw(kMatchDescMagic.data(), kMatchDescMagic.size());
  write_u32(static_cast<std::uint32_t>(num_cols));
  write_u32(stats.doc_token_len);
  write_double(stats.avg_doc_len);
  write_u64(stats.total_docs);
  write_u32(static_cast<std::uint32_t>(phrase_dfs.size()));
  for (const std::size_t df : phrase_dfs) {
    write_u64(static_cast<std::uint64_t>(df));
  }
  for (std::size_t c = 0U; c < num_cols; ++c) {
    if (doc != nullptr && c < doc->values.size() && c < doc->tokens.size() &&
        doc->values[c].type() != SqlValueType::Null) {
      const std::string_view text = col_views[c];
      write_u32(static_cast<std::uint32_t>(text.size()));
      write_raw(text.data(), text.size());
      write_u32(static_cast<std::uint32_t>(doc->tokens[c].size()));
      for (const Fts5Token& tok : doc->tokens[c]) {
        write_u32(static_cast<std::uint32_t>(tok.byte_start));
        write_u32(static_cast<std::uint32_t>(tok.byte_end));
      }
    } else {
      write_u32(kMatchDescNullString);
      write_u32(0U);
    }
  }
  write_u32(static_cast<std::uint32_t>(hits.size()));
  for (const Fts5MatchHit& h : hits) {
    const std::uint32_t safe_col = h.col_index < num_cols ? h.col_index : 0U;
    std::uint32_t ps = h.pos_start;
    std::uint32_t pe = h.pos_end;
    const std::size_t col_tok_count = (doc != nullptr && safe_col < doc->tokens.size() &&
                                       doc->values[safe_col].type() != SqlValueType::Null)
                                          ? doc->tokens[safe_col].size()
                                          : 0U;
    if (ps > pe || static_cast<std::size_t>(pe) > col_tok_count) {
      ps = 0U;
      pe = 0U;
    }
    write_u32(safe_col);
    write_u32(ps);
    write_u32(pe);
    write_u32(static_cast<std::uint32_t>(h.phrase_id));
  }
  return SqlValue::Blob(std::move(buf));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5MatchFallbackFunction(const ScalarFunctionContext&,
                                           std::span<const SqlValue>) {
  return std::unexpected(
      Error::Create(ErrorCode::Generic, "unable to use function MATCH in the requested context"));
}

Result<SqlValue> Fts5Bm25Function(const ScalarFunctionContext&,
                                  std::span<const SqlValue> args) try {
  if (args.empty()) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to function bm25()"));
  }
  // Zero-allocation in-place descriptor reader for the common case (<=16 cols & <=16 phrases).
  if (const auto blob_opt = args[0].blob_value();
      args[0].type() == SqlValueType::Blob && blob_opt.has_value() &&
      blob_opt->size() >= kMatchDescMagic.size() &&
      std::memcmp(blob_opt->data(), kMatchDescMagic.data(), kMatchDescMagic.size()) == 0) {
    ByteReader r{.data = *blob_opt, .pos = kMatchDescMagic.size()};
    std::uint32_t num_cols = 0U;
    std::uint32_t doc_token_len = 0U;
    double avg_doc_len = 1.0;
    std::uint64_t total_docs = 0U;
    std::uint32_t num_phrases = 0U;
    constexpr std::uint32_t kStackMax = 16U;
    if (r.ReadU32(num_cols) && r.ReadU32(doc_token_len) && r.ReadDouble(avg_doc_len) &&
        r.ReadU64(total_docs) && r.ReadU32(num_phrases) && num_cols > 0U && num_cols <= kStackMax &&
        num_phrases <= kStackMax && args.size() - 1U <= num_cols &&
        static_cast<std::size_t>(num_phrases) <= r.Remaining() / sizeof(std::uint64_t)) {
      if (!std::isfinite(avg_doc_len) || avg_doc_len <= 0.0) {
        avg_doc_len = 1.0;
      }
      std::array<std::uint64_t, kStackMax> phrase_dfs{};
      std::array<double, kStackMax> weighted_tfs{};
      std::array<std::uint32_t, kStackMax> col_tok_counts{};
      std::array<double, kStackMax> weights{};
      bool ok = true;
      for (std::uint32_t p = 0U; p < num_phrases; ++p) {
        if (!r.ReadU64(phrase_dfs[p])) {
          ok = false;
          break;
        }
      }
      for (std::uint32_t c = 0U; ok && c < num_cols; ++c) {
        std::string_view text{};
        bool is_null = false;
        std::uint32_t tok_count = 0U;
        if (!r.ReadNullableString(text, is_null) || !r.ReadU32(tok_count) ||
            static_cast<std::size_t>(tok_count) > r.Remaining() / (2U * sizeof(std::uint32_t))) {
          ok = false;
          break;
        }
        const std::size_t text_len = text.size();
        for (std::uint32_t t = 0U; t < tok_count; ++t) {
          std::uint32_t bs = 0U;
          std::uint32_t be = 0U;
          if (!r.ReadU32(bs) || !r.ReadU32(be) || bs > be ||
              static_cast<std::size_t>(be) > text_len) {
            ok = false;
            break;
          }
        }
        col_tok_counts[c] = tok_count;
      }
      std::uint32_t hit_count = 0U;
      if (ok && (!r.ReadU32(hit_count) || static_cast<std::size_t>(hit_count) >
                                              r.Remaining() / (4U * sizeof(std::uint32_t)))) {
        ok = false;
      }
      if (ok) {
        const std::size_t w_count = args.size() - 1U;
        for (std::size_t i = 0U; i < w_count; ++i) {
          const SqlValue& wa = args[i + 1U];
          if (const auto rv = wa.real_value(); wa.type() == SqlValueType::Real && rv.has_value()) {
            weights[i] = *rv;
          } else if (const auto iv = wa.integer_value();
                     wa.type() == SqlValueType::Integer && iv.has_value()) {
            weights[i] = static_cast<double>(*iv);
          } else {
            weights[i] = 0.0;
          }
        }
        for (std::uint32_t h = 0U; h < hit_count; ++h) {
          std::uint32_t ci = 0U;
          std::uint32_t ps = 0U;
          std::uint32_t pe = 0U;
          std::uint32_t pid = 0U;
          if (!r.ReadU32(ci) || !r.ReadU32(ps) || !r.ReadU32(pe) || !r.ReadU32(pid) ||
              ci >= num_cols || ps > pe || pe > col_tok_counts[ci] || pid >= num_phrases) {
            ok = false;
            break;
          }
          const double w = (ci < w_count) ? weights[ci] : 1.0;
          if (!std::isnan(w)) {
            weighted_tfs[pid] += w;
          }
        }
      }
      if (ok) {
        const Fts5Bm25DocStats stats{
            .total_docs = total_docs,
            .avg_doc_len = avg_doc_len,
            .doc_token_len = doc_token_len,
        };
        return SqlValue::Real(ComputeBm25FromWeightedTfs(
            stats, std::span<const std::uint64_t>{phrase_dfs.data(), num_phrases},
            std::span<const double>{weighted_tfs.data(), num_phrases}));
      }
    }
  }
  auto desc = DecodeMatchDescriptor(args[0]);
  if (!desc.has_value()) {
    return std::unexpected(std::move(desc.error()));
  }
  std::vector<double> weights;
  if (args.size() > 1U) {
    if (args.size() - 1U > desc->num_cols) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "wrong number of arguments to function bm25()"));
    }
    weights.reserve(args.size() - 1U);
    for (std::size_t i = 1U; i < args.size(); ++i) {
      if (const auto rv = args[i].real_value();
          args[i].type() == SqlValueType::Real && rv.has_value()) {
        weights.push_back(*rv);
      } else if (const auto iv = args[i].integer_value();
                 args[i].type() == SqlValueType::Integer && iv.has_value()) {
        weights.push_back(static_cast<double>(*iv));
      } else {
        weights.push_back(0.0);
      }
    }
  }
  return SqlValue::Real(ComputeBm25FromDescriptor(*desc, weights));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5HighlightFunction(const ScalarFunctionContext&,
                                       std::span<const SqlValue> args) try {
  if (args.size() != 4U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to function highlight()"));
  }
  auto desc = DecodeMatchDescriptor(args[0]);
  if (!desc.has_value()) {
    return std::unexpected(std::move(desc.error()));
  }
  const std::int64_t col_i64 =
      args[1].type() == SqlValueType::Integer ? args[1].integer_value().value_or(-1) : -1;
  if (col_i64 < 0 || std::cmp_greater_equal(col_i64, desc->num_cols)) {
    return std::unexpected(Error::Create(ErrorCode::OutOfRange, "column index out of range"));
  }
  const auto col_idx = static_cast<std::uint32_t>(col_i64);
  if (desc->col_is_null[col_idx]) {
    return SqlValue{};
  }
  const std::string open_tag = SqlValueToFts5Text(args[2]);
  const std::string close_tag = SqlValueToFts5Text(args[3]);
  const std::string_view text = desc->col_texts[col_idx];
  const auto total_toks = static_cast<std::uint32_t>(desc->col_tokens[col_idx].size());
  const auto spans = CollectMergedByteSpans(*desc, col_idx, 0U, total_toks);
  auto rendered = RenderHighlightedSlice(text, 0U, text.size(), spans, open_tag, close_tag);
  if (!rendered.has_value()) {
    return std::unexpected(std::move(rendered.error()));
  }
  return SqlValue::Text(std::move(*rendered));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5SnippetFunction(const ScalarFunctionContext&,
                                     std::span<const SqlValue> args) try {
  if (args.size() != 6U) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "wrong number of arguments to function snippet()"));
  }
  auto desc = DecodeMatchDescriptor(args[0]);
  if (!desc.has_value()) {
    return std::unexpected(std::move(desc.error()));
  }
  const std::int64_t req_col =
      args[1].type() == SqlValueType::Integer ? args[1].integer_value().value_or(-1) : -1;
  if (req_col < -1 || (req_col >= 0 && std::cmp_greater_equal(req_col, desc->num_cols))) {
    return std::unexpected(Error::Create(ErrorCode::OutOfRange, "column index out of range"));
  }
  const std::string open_tag = SqlValueToFts5Text(args[2]);
  const std::string close_tag = SqlValueToFts5Text(args[3]);
  const std::string ellipsis = SqlValueToFts5Text(args[4]);
  const std::int64_t max_tok_i64 =
      args[5].type() == SqlValueType::Integer ? args[5].integer_value().value_or(0) : 0;
  if (max_tok_i64 <= 0 || max_tok_i64 > 64) {
    return std::unexpected(
        Error::Create(ErrorCode::OutOfRange, "snippet token limit out of range"));
  }
  const auto max_toks = static_cast<std::uint32_t>(max_tok_i64);

  std::uint32_t chosen_col = 0U;
  if (req_col >= 0) {
    chosen_col = static_cast<std::uint32_t>(req_col);
    if (desc->col_is_null[chosen_col]) {
      return SqlValue{};
    }
  } else {
    std::vector<std::size_t> col_counts(desc->num_cols, 0U);
    for (const auto& h : desc->hits) {
      if (h.col_index < desc->num_cols && !desc->col_is_null[h.col_index]) {
        ++col_counts[h.col_index];
      }
    }
    bool found_non_null = false;
    std::size_t best_hits = 0U;
    for (std::uint32_t c = 0U; c < desc->num_cols; ++c) {
      if (desc->col_is_null[c]) {
        continue;
      }
      if (!found_non_null || col_counts[c] > best_hits) {
        found_non_null = true;
        best_hits = col_counts[c];
        chosen_col = c;
      }
    }
    if (!found_non_null) {
      return SqlValue{};
    }
  }

  const std::string_view text = desc->col_texts[chosen_col];
  const auto& toks = desc->col_tokens[chosen_col];
  const auto total_toks = static_cast<std::uint32_t>(toks.size());
  if (total_toks == 0U) {
    return SqlValue::Text(std::string{text});
  }

  std::uint32_t best_start = 0U;
  std::uint32_t best_end = std::min(total_toks, max_toks);
  if (total_toks > max_toks) {
    const std::uint32_t max_start = total_toks - max_toks;
    std::vector<DecodedMatchDescriptor::Hit> col_hits;
    for (const auto& h : desc->hits) {
      if (h.col_index == chosen_col && h.pos_start < h.pos_end && h.pos_start < total_toks) {
        col_hits.push_back(h);
      }
    }
    if (!col_hits.empty()) {
      std::ranges::sort(col_hits, [](const DecodedMatchDescriptor::Hit& a,
                                     const DecodedMatchDescriptor::Hit& b) noexcept {
        return a.pos_start < b.pos_start || (a.pos_start == b.pos_start && a.pos_end < b.pos_end);
      });

      // Collect candidate snippet start positions: start-of-column (0) plus a centered window
      // around every hit-anchored span, matching SQLite's fts5SnippetShift behavior in O(H log H).
      std::vector<std::uint32_t> candidates;
      candidates.reserve(col_hits.size() + 1U);
      candidates.push_back(0U);
      std::size_t raw_r = 0U;
      for (std::size_t i = 0U; i < col_hits.size(); ++i) {
        if (i > 0U && col_hits[i].pos_start == col_hits[i - 1U].pos_start) {
          continue;
        }
        const std::uint32_t raw_start = std::min(col_hits[i].pos_start, max_start);
        const std::uint32_t raw_end = raw_start + max_toks;
        if (raw_r < i) {
          raw_r = i;
        }
        while (raw_r < col_hits.size() && col_hits[raw_r].pos_start < raw_end) {
          ++raw_r;
        }
        const std::uint32_t first_hit_start = col_hits[i].pos_start;
        std::uint32_t last_hit_end = std::min(col_hits[i].pos_end, raw_end);
        for (std::size_t k = i + 1U; k < raw_r && last_hit_end < raw_end; ++k) {
          const std::uint32_t clipped_end = std::min(col_hits[k].pos_end, raw_end);
          if (clipped_end > last_hit_end) {
            last_hit_end = clipped_end;
          }
        }
        const std::uint32_t span =
            (last_hit_end > first_hit_start) ? (last_hit_end - first_hit_start) : 1U;
        const std::uint32_t shift = (max_toks > span) ? ((max_toks - span) / 2U) : 0U;
        const std::uint32_t centered = std::min<std::uint32_t>(
            (first_hit_start > shift) ? (first_hit_start - shift) : 0U, max_start);
        candidates.push_back(centered);
      }
      std::ranges::sort(candidates);
      candidates.erase(std::ranges::unique(candidates).begin(), candidates.end());

      // Linear sliding-window sweep over sorted candidates: +1000 per distinct phrase in window,
      // +1 per extra hit, and +120 start-of-column bonus (matching SQLite 3.54.1 fts5SnippetScore).
      std::vector<std::uint32_t> phrase_counts(desc->phrase_dfs.size(), 0U);
      std::size_t win_l = 0U;
      std::size_t win_r = 0U;
      std::int64_t distinct_phrases = 0;
      std::int64_t total_hits_in_win = 0;
      std::int64_t best_score = -1;
      for (const std::uint32_t start : candidates) {
        const std::uint32_t end = start + max_toks;
        while (win_r < col_hits.size() && col_hits[win_r].pos_start < end) {
          const std::uint32_t pid = col_hits[win_r].phrase_id;
          if (phrase_counts[pid] == 0U) {
            ++distinct_phrases;
          }
          ++phrase_counts[pid];
          ++total_hits_in_win;
          ++win_r;
        }
        while (win_l < win_r && col_hits[win_l].pos_start < start) {
          const std::uint32_t pid = col_hits[win_l].phrase_id;
          --phrase_counts[pid];
          if (phrase_counts[pid] == 0U) {
            --distinct_phrases;
          }
          --total_hits_in_win;
          ++win_l;
        }
        const std::int64_t score = total_hits_in_win > 0 ? (distinct_phrases * 1000 +
                                                            (total_hits_in_win - distinct_phrases) +
                                                            (start == 0U ? 120 : 0))
                                                         : 0;
        if (score > best_score) {
          best_score = score;
          best_start = start;
          best_end = end;
        }
      }
    }
  }

  const std::size_t slice_begin = (best_start == 0U) ? 0U : toks[best_start].byte_start;
  const std::size_t slice_end =
      (best_end >= total_toks) ? text.size() : toks[best_end - 1U].byte_end;
  const auto spans = CollectMergedByteSpans(*desc, chosen_col, best_start, best_end);
  auto rendered_res =
      RenderHighlightedSlice(text, slice_begin, slice_end, spans, open_tag, close_tag);
  if (!rendered_res.has_value()) {
    return std::unexpected(std::move(rendered_res.error()));
  }
  std::string rendered = std::move(*rendered_res);
  const std::size_t ellipsis_count =
      (best_start > 0U ? 1U : 0U) + (best_end < total_toks ? 1U : 0U);
  if (ellipsis_count > 0U &&
      (ellipsis.size() > (kMaxFts5HighlightOutputBytes - rendered.size()) / ellipsis_count)) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  if (best_start > 0U) {
    rendered.insert(0U, ellipsis);
  }
  if (best_end < total_toks) {
    rendered.append(ellipsis);
  }
  return SqlValue::Text(std::move(rendered));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<SqlValue> Fts5SourceIdFunction(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Text("fts5: modern-sqlite 3.54.0-compat");
}

}  // namespace modern_sqlite::fts5_detail
