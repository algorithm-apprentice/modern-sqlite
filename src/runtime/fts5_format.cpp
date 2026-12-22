#include "fts5_format.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite::fts5_detail {
namespace {

constexpr std::size_t kMaxFts5PoslistBytes = std::size_t{64U} * 1024U * 1024U;
constexpr std::size_t kMaxFts5Levels = 256U;
constexpr std::size_t kMaxFts5TermBytes = 60000U;
constexpr std::size_t kMaxLeafSplitPgsz = 65000U;

[[nodiscard]] Error CorruptFts5(std::string detail) {
  return Error::Create(ErrorCode::Corruption,
                       detail.empty() ? "database disk image is malformed"
                                      : "database disk image is malformed: " + std::move(detail));
}

[[nodiscard]] Error Fts5FormatError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

void AppendVarint(std::vector<std::uint8_t>& out, std::uint64_t value) {
  std::array<std::byte, 9U> buf{};
  const auto encoded = EncodeSqliteVarint(value, MutableByteView{buf.data(), buf.size()});
  const std::size_t n = encoded.has_value() ? encoded->value() : 0U;
  for (std::size_t i = 0U; i < n; ++i) {
    out.push_back(std::to_integer<std::uint8_t>(buf[i]));
  }
}

[[nodiscard]] bool ReadVarint(std::size_t& pos, ByteView data, std::uint64_t& value_out) noexcept {
  if (pos >= data.size()) {
    return false;
  }
  const auto decoded = DecodeSqliteVarintFast(data.subspan(pos));
  if (!decoded.has_value()) {
    return false;
  }
  value_out = decoded->value;
  pos += decoded->bytes_consumed.value();
  return true;
}

[[nodiscard]] ByteBuffer VectorToByteBuffer(const std::vector<std::uint8_t>& vec) {
  if (vec.empty()) {
    return ByteBuffer{};
  }
  return ByteBuffer::CopyOf(ByteView{reinterpret_cast<const std::byte*>(vec.data()), vec.size()});
}

[[nodiscard]] std::uint16_t ReadU16Be(ByteView data, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint16_t>(data.subspan(offset, 2U).first<2U>());
}

void WriteU16Be(std::span<std::uint8_t, 2U> dst, std::uint16_t value) noexcept {
  const auto uval = static_cast<std::uint32_t>(value);
  dst[0] = static_cast<std::uint8_t>((uval >> 8U) & 0xffU);
  dst[1] = static_cast<std::uint8_t>(uval & 0xffU);
}

void AppendU32Be(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xffU));
  out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xffU));
  out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
  out.push_back(static_cast<std::uint8_t>(value & 0xffU));
}

[[nodiscard]] std::string_view MinimalDistinguishingPrefix(std::string_view prev_term,
                                                           std::string_view cur_term) noexcept {
  const std::size_t common_limit = std::min(prev_term.size(), cur_term.size());
  std::size_t i = 0U;
  while (i < common_limit && prev_term[i] == cur_term[i]) {
    ++i;
  }
  if (i < cur_term.size()) {
    cur_term.remove_suffix(cur_term.size() - (i + 1U));
  }
  return cur_term;
}

[[nodiscard]] std::size_t CommonPrefixLength(std::string_view a, std::string_view b) noexcept {
  const std::size_t limit = std::min(a.size(), b.size());
  std::size_t i = 0U;
  while (i < limit && a[i] == b[i]) {
    ++i;
  }
  return i;
}

void EncodePoslist(std::span<const std::pair<std::uint32_t, std::uint32_t>> positions,
                   Fts5DetailMode detail, std::vector<std::uint8_t>& out) {
  out.clear();
  if (positions.empty() || detail == Fts5DetailMode::None) {
    return;
  }
  if (detail == Fts5DetailMode::Column) {
    bool first = true;
    std::uint32_t prev_col = 0U;
    for (const auto& [col, _pos] : positions) {
      static_cast<void>(_pos);
      if (!first && col == prev_col) {
        continue;
      }
      const std::uint64_t delta = first ? (static_cast<std::uint64_t>(col) + 2U)
                                        : (static_cast<std::uint64_t>(col - prev_col) + 2U);
      AppendVarint(out, delta);
      prev_col = col;
      first = false;
    }
    return;
  }

  // Fts5DetailMode::Full
  std::uint32_t cur_col = 0U;
  std::uint32_t prev_pos = 0U;
  bool first_in_col = true;
  for (const auto& [col, pos] : positions) {
    if (col != cur_col) {
      out.push_back(0x01U);
      AppendVarint(out, col);
      cur_col = col;
      prev_pos = 0U;
      first_in_col = true;
    }
    const std::uint64_t delta = first_in_col ? (static_cast<std::uint64_t>(pos) + 2U)
                                             : (static_cast<std::uint64_t>(pos - prev_pos) + 2U);
    AppendVarint(out, delta);
    prev_pos = pos;
    first_in_col = false;
  }
}

[[nodiscard]] std::size_t PoslistSingleVarintLen(std::span<const std::uint8_t> pl,
                                                 std::size_t offset) noexcept {
  std::size_t len = 0U;
  while (offset + len < pl.size() && len < 8U && (pl[offset + len] & 0x80U) != 0U) {
    ++len;
  }
  if (offset + len < pl.size()) {
    ++len;
  }
  return len;
}

[[nodiscard]] std::size_t PoslistNextAtomLen(std::span<const std::uint8_t> pl, std::size_t offset,
                                             Fts5DetailMode detail) noexcept {
  const std::size_t v1 = PoslistSingleVarintLen(pl, offset);
  if (detail == Fts5DetailMode::Full && v1 == 1U && offset < pl.size() && pl[offset] == 0x01U &&
      offset + 1U < pl.size()) {
    return 1U + PoslistSingleVarintLen(pl, offset + 1U);
  }
  return v1;
}

[[nodiscard]] std::size_t PoslistAtomChunkLen(std::span<const std::uint8_t> pl,
                                              Fts5DetailMode detail,
                                              std::size_t max_bytes) noexcept {
  std::size_t consumed = 0U;
  while (consumed < pl.size()) {
    const std::size_t next = PoslistNextAtomLen(pl, consumed, detail);
    if (next == 0U) {
      break;
    }
    if (consumed > 0U && consumed + next > max_bytes) {
      break;
    }
    consumed += next;
    if (consumed >= max_bytes) {
      break;
    }
  }
  return consumed;
}

[[nodiscard]] Status DecodePoslist(ByteView raw, Fts5DetailMode detail,
                                   std::vector<std::pair<std::uint32_t, std::uint32_t>>& out) {
  out.clear();
  if (raw.empty() || detail == Fts5DetailMode::None) {
    return {};
  }
  std::size_t pos = 0U;
  if (detail == Fts5DetailMode::Column) {
    bool first = true;
    std::uint64_t cur_col = 0U;
    while (pos < raw.size()) {
      std::uint64_t val = 0U;
      if (!ReadVarint(pos, raw, val) || val < 2U) {
        return std::unexpected(CorruptFts5("invalid detail=column poslist varint"));
      }
      const std::uint64_t delta = val - 2U;
      if (first) {
        cur_col = delta;
        first = false;
      } else {
        if (delta == 0U || delta > (std::numeric_limits<std::uint32_t>::max)() - cur_col) {
          return std::unexpected(CorruptFts5("invalid column delta in detail=column poslist"));
        }
        cur_col += delta;
      }
      if (cur_col > (std::numeric_limits<std::uint32_t>::max)()) {
        return std::unexpected(CorruptFts5("column index out of range in detail=column poslist"));
      }
      out.emplace_back(static_cast<std::uint32_t>(cur_col), 0U);
    }
    return {};
  }

  // Fts5DetailMode::Full
  std::uint64_t cur_col = 0U;
  std::uint64_t cur_pos = 0U;
  bool first_in_col = true;
  bool has_any_pos = false;
  bool pending_col_switch = false;
  while (pos < raw.size()) {
    std::uint64_t val = 0U;
    if (!ReadVarint(pos, raw, val)) {
      return std::unexpected(CorruptFts5("truncated detail=full poslist"));
    }
    if (val == 1U) {
      if (pending_col_switch) {
        return std::unexpected(CorruptFts5("empty column switch in detail=full poslist"));
      }
      std::uint64_t next_col = 0U;
      if (!ReadVarint(pos, raw, next_col) ||
          next_col > (std::numeric_limits<std::uint32_t>::max)()) {
        return std::unexpected(CorruptFts5("invalid column switch in detail=full poslist"));
      }
      if (has_any_pos && next_col <= cur_col) {
        return std::unexpected(CorruptFts5("non-ascending column switch in detail=full poslist"));
      }
      cur_col = next_col;
      cur_pos = 0U;
      first_in_col = true;
      pending_col_switch = true;
      continue;
    }
    if (val < 2U) {
      return std::unexpected(CorruptFts5("invalid token offset 0 in detail=full poslist"));
    }
    const std::uint64_t delta = val - 2U;
    if (first_in_col) {
      cur_pos = delta;
      first_in_col = false;
    } else {
      if (delta > (std::numeric_limits<std::uint32_t>::max)() - cur_pos) {
        return std::unexpected(CorruptFts5("token position overflow in detail=full poslist"));
      }
      cur_pos += delta;
    }
    if (cur_pos > (std::numeric_limits<std::uint32_t>::max)()) {
      return std::unexpected(CorruptFts5("token position out of range in detail=full poslist"));
    }
    has_any_pos = true;
    pending_col_switch = false;
    out.emplace_back(static_cast<std::uint32_t>(cur_col), static_cast<std::uint32_t>(cur_pos));
  }
  if (pending_col_switch) {
    return std::unexpected(CorruptFts5("dangling column switch in detail=full poslist"));
  }
  return {};
}

struct ContPageInfo {
  std::uint32_t leaf_pgno = 0U;
  std::optional<std::int64_t> first_rowid{};
};

struct DlidxBuiltPage {
  std::uint32_t dlidx_pgno = 0U;
  std::int64_t first_rowid = 0;
  std::vector<std::uint8_t> bytes{};
};

struct DlidxBuildParams {
  std::uint32_t segid = 0U;
  std::uint32_t term_start_pgno = 1U;
  std::size_t split_pgsz = kFts5DefaultPgsz;
};

void BuildDlidxTree(const DlidxBuildParams& params, std::span<const ContPageInfo> cont_pages,
                    std::vector<std::pair<std::int64_t, ByteBuffer>>& data_rows_out,
                    bool& built_dlidx_out) {
  built_dlidx_out = false;
  if (cont_pages.size() < kFts5MinDlidxPages) {
    return;
  }

  // Build height=0 DLIDX pages from continuation leaf pages.
  std::vector<DlidxBuiltPage> cur_level;
  std::uint32_t next_dlidx_pgno = params.term_start_pgno;
  std::size_t idx = 0U;
  while (idx < cont_pages.size()) {
    // Each DLIDX page must begin on a continuation page that has a rowid.
    while (idx < cont_pages.size() && !cont_pages[idx].first_rowid.has_value()) {
      ++idx;
    }
    if (idx >= cont_pages.size()) {
      break;
    }
    const std::optional<std::int64_t> start_rid = cont_pages[idx].first_rowid;
    if (!start_rid.has_value()) {
      break;
    }
    DlidxBuiltPage page{};
    page.dlidx_pgno = next_dlidx_pgno++;
    page.first_rowid = *start_rid;
    page.bytes.reserve(std::min<std::size_t>(params.split_pgsz, 128U));
    page.bytes.push_back(0x00U);  // bHasParent placeholder
    AppendVarint(page.bytes, cont_pages[idx].leaf_pgno);
    AppendVarint(page.bytes, static_cast<std::uint64_t>(page.first_rowid));
    std::int64_t prev_rid = page.first_rowid;
    ++idx;

    while (idx < cont_pages.size()) {
      const std::optional<std::int64_t> cur_rid = cont_pages[idx].first_rowid;
      const std::uint64_t delta =
          cur_rid.has_value()
              ? (static_cast<std::uint64_t>(*cur_rid) - static_cast<std::uint64_t>(prev_rid))
              : std::uint64_t{0U};
      const std::size_t delta_len = SqliteVarintLength(delta).value();
      if (page.bytes.size() + delta_len > params.split_pgsz) {
        break;
      }
      AppendVarint(page.bytes, delta);
      if (cur_rid.has_value()) {
        prev_rid = *cur_rid;
      }
      ++idx;
    }
    cur_level.push_back(std::move(page));
  }

  if (cur_level.empty()) {
    return;
  }

  // Build upper DLIDX levels until a single root page remains.
  std::uint32_t height = 0U;
  while (cur_level.size() > 1U) {
    for (DlidxBuiltPage& p : cur_level) {
      p.bytes[0] = 0x01U;  // Has parent level above.
      data_rows_out.emplace_back(Fts5DlidxPageRowid(params.segid, height, p.dlidx_pgno),
                                 VectorToByteBuffer(p.bytes));
    }

    std::vector<DlidxBuiltPage> next_level;
    std::uint32_t parent_pgno = params.term_start_pgno;
    std::size_t ci = 0U;
    while (ci < cur_level.size()) {
      DlidxBuiltPage parent{};
      parent.dlidx_pgno = parent_pgno++;
      parent.first_rowid = cur_level[ci].first_rowid;
      parent.bytes.reserve(std::min<std::size_t>(params.split_pgsz, 128U));
      parent.bytes.push_back(0x00U);  // bHasParent placeholder
      AppendVarint(parent.bytes, cur_level[ci].dlidx_pgno);
      AppendVarint(parent.bytes, static_cast<std::uint64_t>(parent.first_rowid));
      std::int64_t prev_rid = parent.first_rowid;
      ++ci;

      while (ci < cur_level.size()) {
        const std::uint64_t delta = static_cast<std::uint64_t>(cur_level[ci].first_rowid) -
                                    static_cast<std::uint64_t>(prev_rid);
        const std::size_t delta_len = SqliteVarintLength(delta).value();
        if (parent.bytes.size() + delta_len > params.split_pgsz) {
          break;
        }
        AppendVarint(parent.bytes, delta);
        prev_rid = cur_level[ci].first_rowid;
        ++ci;
      }
      next_level.push_back(std::move(parent));
    }
    cur_level = std::move(next_level);
    ++height;
  }

  // Emit single root DLIDX page with bHasParent = 0.
  cur_level[0].bytes[0] = 0x00U;
  data_rows_out.emplace_back(Fts5DlidxPageRowid(params.segid, height, cur_level[0].dlidx_pgno),
                             VectorToByteBuffer(cur_level[0].bytes));
  built_dlidx_out = true;
}

[[nodiscard]] Result<std::vector<std::size_t>> ParseLeafFooter(ByteView blk, std::size_t sz_leaf) {
  std::vector<std::size_t> offsets;
  std::size_t pos = sz_leaf;
  std::size_t running = 0U;
  while (pos < blk.size()) {
    std::uint64_t delta = 0U;
    if (!ReadVarint(pos, blk, delta)) {
      return std::unexpected(CorruptFts5("truncated fts5 leaf page footer"));
    }
    if (offsets.empty()) {
      if (delta < 4U || delta >= sz_leaf) {
        return std::unexpected(CorruptFts5("invalid first term offset in fts5 leaf footer"));
      }
      running = static_cast<std::size_t>(delta);
    } else {
      if (delta == 0U || delta > sz_leaf - running) {
        return std::unexpected(CorruptFts5("invalid term offset delta in fts5 leaf footer"));
      }
      running += static_cast<std::size_t>(delta);
      if (running >= sz_leaf) {
        return std::unexpected(CorruptFts5("term offset out of bounds in fts5 leaf footer"));
      }
    }
    offsets.push_back(running);
  }
  return offsets;
}

}  // namespace

std::optional<std::string_view> TruncateUtf8Codepoints(std::string_view utf8,
                                                       std::uint32_t codepoint_count) noexcept {
  if (codepoint_count == 0U) {
    return std::string_view{};
  }
  std::size_t i = 0U;
  std::uint32_t seen = 0U;
  while (i < utf8.size() && seen < codepoint_count) {
    const auto lead = static_cast<std::uint8_t>(utf8[i]);
    std::size_t step = 1U;
    if ((lead & 0x80U) == 0U) {
      step = 1U;
    } else if ((lead & 0xe0U) == 0xc0U) {
      step = 2U;
    } else if ((lead & 0xf0U) == 0xe0U) {
      step = 3U;
    } else if ((lead & 0xf8U) == 0xf0U) {
      step = 4U;
    }
    if (i + step > utf8.size()) {
      step = utf8.size() - i;
    }
    i += step;
    ++seen;
  }
  if (seen < codepoint_count) {
    return std::nullopt;
  }
  utf8.remove_suffix(utf8.size() - i);
  return utf8;
}

Result<ByteBuffer> EncodeFts5AveragesRecord(std::uint64_t total_rows,
                                            std::span<const std::uint64_t> col_token_totals) try {
  if (total_rows == 0U) {
    return ByteBuffer{};
  }
  std::vector<std::uint8_t> out;
  out.reserve((1U + col_token_totals.size()) * 2U);
  AppendVarint(out, total_rows);
  for (const std::uint64_t col_total : col_token_totals) {
    AppendVarint(out, col_total);
  }
  return VectorToByteBuffer(out);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<Fts5AveragesRecord> DecodeFts5AveragesRecord(ByteView blob, std::size_t num_cols) try {
  Fts5AveragesRecord rec{};
  rec.col_token_totals.assign(num_cols, 0U);
  if (blob.empty()) {
    return rec;
  }
  std::size_t pos = 0U;
  if (!ReadVarint(pos, blob, rec.total_rows)) {
    return std::unexpected(CorruptFts5("truncated fts5 averages record"));
  }
  for (std::size_t c = 0U; c < num_cols; ++c) {
    if (!ReadVarint(pos, blob, rec.col_token_totals[c])) {
      return std::unexpected(CorruptFts5("truncated fts5 averages column total"));
    }
  }
  if (pos != blob.size()) {
    return std::unexpected(CorruptFts5("trailing bytes in fts5 averages record"));
  }
  return rec;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<ByteBuffer> EncodeFts5DocsizeRecord(std::span<const std::uint32_t> col_tokens) try {
  std::vector<std::uint8_t> out;
  out.reserve(col_tokens.size() * 2U);
  for (const std::uint32_t cnt : col_tokens) {
    AppendVarint(out, cnt);
  }
  return VectorToByteBuffer(out);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<std::vector<std::uint32_t>> DecodeFts5DocsizeRecord(ByteView blob,
                                                           std::size_t num_cols) try {
  std::vector<std::uint32_t> counts;
  counts.reserve(num_cols);
  std::size_t pos = 0U;
  for (std::size_t c = 0U; c < num_cols; ++c) {
    std::uint64_t val = 0U;
    if (!ReadVarint(pos, blob, val) || val > (std::numeric_limits<std::uint32_t>::max)()) {
      return std::unexpected(CorruptFts5("invalid fts5 docsize record"));
    }
    counts.push_back(static_cast<std::uint32_t>(val));
  }
  if (pos != blob.size()) {
    return std::unexpected(CorruptFts5("trailing bytes in fts5 docsize record"));
  }
  return counts;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<ByteBuffer> EncodeFts5StructureRecord(const Fts5StructureRecord& structure) try {
  std::vector<std::uint8_t> out;
  out.reserve(32U + (structure.TotalSegmentCount() * 6U));
  AppendU32Be(out, structure.cookie);
  AppendVarint(out, structure.levels.size());
  AppendVarint(out, structure.TotalSegmentCount());
  AppendVarint(out, structure.write_counter);
  for (const Fts5LevelDesc& lvl : structure.levels) {
    AppendVarint(out, lvl.n_merge);
    AppendVarint(out, lvl.segments.size());
    for (const Fts5SegmentDesc& seg : lvl.segments) {
      AppendVarint(out, seg.segid);
      AppendVarint(out, seg.pgno_first);
      AppendVarint(out, seg.pgno_last);
    }
  }
  return VectorToByteBuffer(out);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<Fts5StructureRecord> DecodeFts5StructureRecord(ByteView blob) try {
  if (blob.size() < 4U) {
    return std::unexpected(CorruptFts5("truncated fts5 structure record"));
  }
  Fts5StructureRecord out{};
  out.cookie = LoadBigEndian<std::uint32_t>(blob.first<4U>());
  std::size_t pos = 4U;
  if (pos < blob.size() && std::to_integer<std::uint8_t>(blob[pos]) == 0xffU) {
    return std::unexpected(
        Fts5FormatError(ErrorCode::Generic, "fts5: contentless_delete=1 format is not supported"));
  }
  std::uint64_t n_lvl = 0U;
  std::uint64_t n_total_seg = 0U;
  if (!ReadVarint(pos, blob, n_lvl) || !ReadVarint(pos, blob, n_total_seg) ||
      !ReadVarint(pos, blob, out.write_counter)) {
    return std::unexpected(CorruptFts5("truncated fts5 structure header"));
  }
  if (n_lvl > kMaxFts5Levels || n_total_seg > kFts5MaxSegid) {
    return std::unexpected(CorruptFts5("fts5 structure counts out of range"));
  }
  out.levels.reserve(static_cast<std::size_t>(n_lvl));
  std::unordered_set<std::uint32_t> seen_segids;
  seen_segids.reserve(static_cast<std::size_t>(n_total_seg));
  std::uint64_t counted_segs = 0U;
  for (std::uint64_t l = 0U; l < n_lvl; ++l) {
    std::uint64_t n_merge = 0U;
    std::uint64_t n_seg = 0U;
    if (!ReadVarint(pos, blob, n_merge) || !ReadVarint(pos, blob, n_seg)) {
      return std::unexpected(CorruptFts5("truncated fts5 level header"));
    }
    if (n_seg > n_total_seg - counted_segs || n_merge > n_seg) {
      return std::unexpected(CorruptFts5("invalid fts5 level segment counts"));
    }
    Fts5LevelDesc lvl{};
    lvl.n_merge = static_cast<std::uint32_t>(n_merge);
    lvl.segments.reserve(static_cast<std::size_t>(n_seg));
    for (std::uint64_t s = 0U; s < n_seg; ++s) {
      std::uint64_t segid = 0U;
      std::uint64_t pgno_first = 0U;
      std::uint64_t pgno_last = 0U;
      if (!ReadVarint(pos, blob, segid) || !ReadVarint(pos, blob, pgno_first) ||
          !ReadVarint(pos, blob, pgno_last)) {
        return std::unexpected(CorruptFts5("truncated fts5 segment descriptor"));
      }
      const bool is_drained_merge_seg = (pgno_first == 0U && pgno_last == 0U);
      if (segid == 0U || segid > kFts5MaxSegid ||
          (!is_drained_merge_seg && (pgno_first == 0U || pgno_last < pgno_first)) ||
          pgno_last > 0x7fffffffULL) {
        return std::unexpected(CorruptFts5("invalid fts5 segment bounds"));
      }
      if (!seen_segids.insert(static_cast<std::uint32_t>(segid)).second) {
        return std::unexpected(CorruptFts5("duplicate fts5 segment id"));
      }
      lvl.segments.push_back(Fts5SegmentDesc{
          .segid = static_cast<std::uint32_t>(segid),
          .pgno_first = static_cast<std::uint32_t>(pgno_first),
          .pgno_last = static_cast<std::uint32_t>(pgno_last),
      });
    }
    counted_segs += n_seg;
    out.levels.push_back(std::move(lvl));
  }
  if (counted_segs != n_total_seg || pos != blob.size()) {
    return std::unexpected(CorruptFts5("fts5 structure record length mismatch"));
  }
  return out;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<Fts5EncodedSegment> EncodeFts5Segment(std::uint32_t segid,
                                             const Fts5SegmentPostings& postings,
                                             Fts5DetailMode detail, std::uint32_t pgsz) try {
  if (segid == 0U || segid > kFts5MaxSegid) {
    return std::unexpected(Fts5FormatError(ErrorCode::Internal, "invalid fts5 segment id"));
  }
  const std::size_t split_pgsz = std::clamp<std::size_t>(pgsz, kFts5MinPgsz, kMaxLeafSplitPgsz);

  Fts5EncodedSegment out{};
  out.segid = segid;
  out.pgno_first = 1U;
  out.pgno_last = 1U;

  std::uint32_t cur_pgno = 1U;
  std::vector<std::uint8_t> body(4U, 0U);
  std::vector<std::uint32_t> term_offsets;
  std::size_t footer_bytes = 0U;
  std::uint16_t first_rowid_off = 0U;
  bool has_prev_rowid_on_page = false;
  std::int64_t prev_rowid = 0;
  std::string prev_term_on_page;
  std::string last_term_on_prev_page;
  std::string first_term_on_cur_page;

  std::uint32_t active_term_start_pgno = 1U;
  std::size_t active_term_idx_row_pos = 0U;
  std::vector<ContPageInfo> active_term_cont_pages;
  bool has_any_term = false;

  const auto flush_page = [&](bool record_cont_page) {
    const auto sz_leaf = static_cast<std::uint16_t>(body.size());
    WriteU16Be(std::span<std::uint8_t, 2U>{body.data(), 2U}, first_rowid_off);
    WriteU16Be(std::span<std::uint8_t, 2U>{body.data() + 2U, 2U}, sz_leaf);

    std::uint32_t prev_off = 0U;
    for (std::size_t i = 0U; i < term_offsets.size(); ++i) {
      const std::uint32_t val = (i == 0U) ? term_offsets[i] : (term_offsets[i] - prev_off);
      AppendVarint(body, val);
      prev_off = term_offsets[i];
    }

    out.data_rows.emplace_back(Fts5LeafPageRowid(segid, cur_pgno), VectorToByteBuffer(body));
    out.pgno_last = cur_pgno;

    if (cur_pgno == 1U) {
      out.idx_rows.push_back(Fts5IdxRow{
          .segid = static_cast<std::int64_t>(segid),
          .term = ByteBuffer{},
          .pgno_val = Fts5IdxPgnoValue(1U, false),
      });
      active_term_idx_row_pos = out.idx_rows.size() - 1U;
    } else if (!term_offsets.empty()) {
      const std::string_view key =
          MinimalDistinguishingPrefix(last_term_on_prev_page, first_term_on_cur_page);
      out.idx_rows.push_back(Fts5IdxRow{
          .segid = static_cast<std::int64_t>(segid),
          .term = ByteBuffer::CopyOf(
              ByteView{reinterpret_cast<const std::byte*>(key.data()), key.size()}),
          .pgno_val = Fts5IdxPgnoValue(cur_pgno, false),
      });
      if (active_term_start_pgno == cur_pgno) {
        active_term_idx_row_pos = out.idx_rows.size() - 1U;
      }
    }

    if (record_cont_page && term_offsets.empty()) {
      if (first_rowid_off == 0U) {
        active_term_cont_pages.push_back(
            ContPageInfo{.leaf_pgno = cur_pgno, .first_rowid = std::nullopt});
      }
    }

    if (!term_offsets.empty()) {
      last_term_on_prev_page = prev_term_on_page;
    }

    ++cur_pgno;
    body.assign(4U, 0U);
    term_offsets.clear();
    footer_bytes = 0U;
    first_rowid_off = 0U;
    has_prev_rowid_on_page = false;
    prev_rowid = 0;
    first_term_on_cur_page.clear();
  };

  const auto finish_active_term_dlidx = [&]() {
    if (!has_any_term || active_term_cont_pages.size() < kFts5MinDlidxPages) {
      active_term_cont_pages.clear();
      return;
    }
    bool built = false;
    BuildDlidxTree(
        DlidxBuildParams{
            .segid = segid,
            .term_start_pgno = active_term_start_pgno,
            .split_pgsz = split_pgsz,
        },
        active_term_cont_pages, out.data_rows, built);
    if (built && active_term_idx_row_pos < out.idx_rows.size()) {
      out.idx_rows[active_term_idx_row_pos].pgno_val = static_cast<std::int64_t>(
          static_cast<std::uint64_t>(out.idx_rows[active_term_idx_row_pos].pgno_val) |
          std::uint64_t{1U});
    }
    active_term_cont_pages.clear();
  };

  std::vector<std::uint8_t> poslist_scratch;
  for (const auto& [term, entries] : postings) {
    const bool has_live_entry = std::ranges::any_of(
        entries, [](const Fts5DocPosEntry& e) noexcept { return e.is_delete || e.has_payload; });
    if (!has_live_entry) {
      continue;
    }
    if (term.empty() || term.size() > kMaxFts5TermBytes) {
      return std::unexpected(
          Fts5FormatError(ErrorCode::TooLarge, "fts5 term length out of bounds"));
    }

    // Before starting a new term, finalize any DLIDX for the preceding term if it spanned pages.
    finish_active_term_dlidx();

    // Check if the new term should start on a fresh leaf page.
    if (body.size() > 4U) {
      const std::size_t n_keep =
          term_offsets.empty() ? 0U : CommonPrefixLength(prev_term_on_page, term);
      const std::size_t n_append = term.size() - n_keep;
      const std::size_t term_hdr_len =
          (term_offsets.empty()
               ? SqliteVarintLength(term.size()).value()
               : (SqliteVarintLength(n_keep).value() + SqliteVarintLength(n_append).value())) +
          n_append;
      const std::size_t off_delta =
          term_offsets.empty() ? body.size() : (body.size() - term_offsets.back());
      const std::size_t extra_footer = SqliteVarintLength(off_delta).value();
      if (body.size() + footer_bytes + extra_footer + term_hdr_len > split_pgsz ||
          body.size() + term_hdr_len > kMaxLeafSplitPgsz) {
        flush_page(/*record_cont_page=*/false);
      }
    }

    const auto term_off = static_cast<std::uint32_t>(body.size());
    const std::uint32_t off_delta =
        term_offsets.empty() ? term_off : (term_off - term_offsets.back());
    footer_bytes += SqliteVarintLength(off_delta).value();
    term_offsets.push_back(term_off);

    if (term_offsets.size() == 1U) {
      AppendVarint(body, term.size());
      body.insert(body.end(), term.begin(), term.end());
      first_term_on_cur_page = term;
    } else {
      const std::size_t n_keep = CommonPrefixLength(prev_term_on_page, term);
      const std::size_t n_append = term.size() - n_keep;
      AppendVarint(body, n_keep);
      AppendVarint(body, n_append);
      body.insert(body.end(), term.begin() + static_cast<std::ptrdiff_t>(n_keep), term.end());
    }
    prev_term_on_page = term;
    active_term_start_pgno = cur_pgno;
    active_term_cont_pages.clear();
    has_prev_rowid_on_page = false;
    has_any_term = true;

    for (std::size_t ei = 0U; ei < entries.size(); ++ei) {
      const Fts5DocPosEntry& entry = entries[ei];
      if (!entry.is_delete && !entry.has_payload) {
        continue;
      }

      if (detail == Fts5DetailMode::None) {
        const std::size_t marker_bytes = (entry.is_delete ? (entry.has_payload ? 2U : 1U) : 0U);
        const std::uint64_t rid_val =
            has_prev_rowid_on_page
                ? (static_cast<std::uint64_t>(entry.rowid) - static_cast<std::uint64_t>(prev_rowid))
                : static_cast<std::uint64_t>(entry.rowid);
        const std::size_t entry_len = SqliteVarintLength(rid_val).value() + marker_bytes;
        if (ei > 0U && body.size() + footer_bytes + entry_len > split_pgsz) {
          flush_page(/*record_cont_page=*/true);
        }
        if (!has_prev_rowid_on_page) {
          if (term_offsets.empty() && first_rowid_off == 0U) {
            first_rowid_off = static_cast<std::uint16_t>(body.size());
            active_term_cont_pages.push_back(
                ContPageInfo{.leaf_pgno = cur_pgno, .first_rowid = entry.rowid});
          }
          AppendVarint(body, static_cast<std::uint64_t>(entry.rowid));
        } else {
          AppendVarint(body, static_cast<std::uint64_t>(entry.rowid) -
                                 static_cast<std::uint64_t>(prev_rowid));
        }
        for (std::size_t m = 0U; m < marker_bytes; ++m) {
          body.push_back(0x00U);
        }
        prev_rowid = entry.rowid;
        has_prev_rowid_on_page = true;
        continue;
      }

      // Detail::Full or Detail::Column
      poslist_scratch.clear();
      if (entry.has_payload) {
        EncodePoslist(entry.positions, detail, poslist_scratch);
      }
      const std::uint64_t sz_val = (static_cast<std::uint64_t>(poslist_scratch.size()) << 1U) |
                                   (entry.is_delete ? std::uint64_t{1U} : std::uint64_t{0U});
      const std::uint64_t rid_val =
          has_prev_rowid_on_page
              ? (static_cast<std::uint64_t>(entry.rowid) - static_cast<std::uint64_t>(prev_rowid))
              : static_cast<std::uint64_t>(entry.rowid);
      const std::size_t header_len =
          SqliteVarintLength(rid_val).value() + SqliteVarintLength(sz_val).value();
      if (ei > 0U && (body.size() + footer_bytes >= split_pgsz ||
                      body.size() + footer_bytes + header_len > kMaxLeafSplitPgsz)) {
        flush_page(/*record_cont_page=*/true);
      }

      if (!has_prev_rowid_on_page) {
        if (term_offsets.empty() && first_rowid_off == 0U) {
          first_rowid_off = static_cast<std::uint16_t>(body.size());
          active_term_cont_pages.push_back(
              ContPageInfo{.leaf_pgno = cur_pgno, .first_rowid = entry.rowid});
        }
        AppendVarint(body, static_cast<std::uint64_t>(entry.rowid));
      } else {
        AppendVarint(
            body, static_cast<std::uint64_t>(entry.rowid) - static_cast<std::uint64_t>(prev_rowid));
      }
      AppendVarint(body, sz_val);
      prev_rowid = entry.rowid;
      has_prev_rowid_on_page = true;

      std::size_t pl_off = 0U;
      while (pl_off < poslist_scratch.size()) {
        if (body.size() + footer_bytes >= split_pgsz) {
          flush_page(/*record_cont_page=*/true);
        }
        std::size_t avail = split_pgsz > (body.size() + footer_bytes)
                                ? (split_pgsz - (body.size() + footer_bytes))
                                : 0U;
        const std::span<const std::uint8_t> rem{poslist_scratch.data() + pl_off,
                                                poslist_scratch.size() - pl_off};
        const std::size_t first_atom = PoslistNextAtomLen(rem, 0U, detail);
        if (first_atom > avail && body.size() > 4U) {
          flush_page(/*record_cont_page=*/true);
          avail = split_pgsz > (body.size() + footer_bytes)
                      ? (split_pgsz - (body.size() + footer_bytes))
                      : first_atom;
        }
        const std::size_t chunk = PoslistAtomChunkLen(rem, detail, std::max(avail, first_atom));
        body.insert(body.end(), poslist_scratch.begin() + static_cast<std::ptrdiff_t>(pl_off),
                    poslist_scratch.begin() + static_cast<std::ptrdiff_t>(pl_off + chunk));
        pl_off += chunk;
      }
    }
  }

  if (!has_any_term) {
    return out;
  }

  flush_page(/*record_cont_page=*/true);
  finish_active_term_dlidx();
  return out;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<Fts5SegmentPostings> DecodeFts5Segment(const Fts5SegmentDesc& desc,
                                              const std::map<std::int64_t, ByteView>& data_rows,
                                              Fts5DetailMode detail) try {
  Fts5SegmentPostings out{};
  if (desc.segid == 0U || desc.segid > kFts5MaxSegid) {
    return std::unexpected(CorruptFts5("invalid fts5 segment descriptor"));
  }
  if (desc.pgno_first == 0U && desc.pgno_last == 0U) {
    // Drained input segment in an active SQLite incremental merge.
    return out;
  }
  if (desc.pgno_first == 0U || desc.pgno_last < desc.pgno_first) {
    return std::unexpected(CorruptFts5("invalid fts5 segment descriptor"));
  }

  bool has_active_term = false;
  bool skipping_pruned_prefix = (desc.pgno_first > 1U);
  std::string active_term;
  std::string last_decoded_term;
  std::vector<Fts5DocPosEntry>* active_entries = nullptr;
  bool in_poslist = false;
  std::size_t poslist_remaining = 0U;
  std::vector<std::uint8_t> poslist_buf;
  Fts5DocPosEntry pending_entry{};
  std::int64_t prev_rowid = 0;
  bool has_prev_rowid_on_page = false;

  const auto decode_doclist_range = [&](ByteView slice, bool can_spill_to_next_page) -> Status {
    std::size_t pos = 0U;
    const std::size_t end_pos = slice.size();
    while (pos < end_pos) {
      std::uint64_t raw_rid = 0U;
      if (!ReadVarint(pos, slice, raw_rid)) {
        return std::unexpected(CorruptFts5("truncated rowid in fts5 doclist"));
      }
      std::int64_t rowid = 0;
      if (!has_prev_rowid_on_page) {
        rowid = static_cast<std::int64_t>(raw_rid);
        if (!active_entries->empty() && rowid <= active_entries->back().rowid) {
          return std::unexpected(CorruptFts5("non-ascending rowid across fts5 leaf pages"));
        }
      } else {
        if (raw_rid == 0U) {
          return std::unexpected(CorruptFts5("zero rowid delta in fts5 doclist"));
        }
        const std::uint64_t next_u64 = static_cast<std::uint64_t>(prev_rowid) + raw_rid;
        rowid = static_cast<std::int64_t>(next_u64);
        if (rowid <= prev_rowid) {
          return std::unexpected(CorruptFts5("non-ascending rowid in fts5 doclist"));
        }
      }
      prev_rowid = rowid;
      has_prev_rowid_on_page = true;

      if (detail == Fts5DetailMode::None) {
        bool is_delete = false;
        bool has_payload = true;
        if (pos < end_pos && std::to_integer<std::uint8_t>(slice[pos]) == 0x00U) {
          ++pos;
          is_delete = true;
          has_payload = false;
          if (pos < end_pos && std::to_integer<std::uint8_t>(slice[pos]) == 0x00U) {
            ++pos;
            has_payload = true;
          }
        }
        active_entries->push_back(Fts5DocPosEntry{
            .rowid = rowid,
            .is_delete = is_delete,
            .has_payload = has_payload,
            .positions = {},
        });
        continue;
      }

      std::uint64_t sz_val = 0U;
      if (!ReadVarint(pos, slice, sz_val)) {
        return std::unexpected(CorruptFts5("truncated poslist size in fts5 doclist"));
      }
      const bool is_delete = (sz_val & std::uint64_t{1U}) != 0U;
      const std::uint64_t pl_len_u64 = sz_val >> 1U;
      if (pl_len_u64 > kMaxFts5PoslistBytes) {
        return std::unexpected(CorruptFts5("fts5 poslist exceeds maximum size"));
      }
      const auto pl_len = static_cast<std::size_t>(pl_len_u64);
      Fts5DocPosEntry entry{
          .rowid = rowid,
          .is_delete = is_delete,
          .has_payload = pl_len > 0U,
          .positions = {},
      };
      if (pl_len == 0U) {
        active_entries->push_back(std::move(entry));
        continue;
      }
      if (pl_len <= end_pos - pos) {
        if (auto dec = DecodePoslist(slice.subspan(pos, pl_len), detail, entry.positions);
            !dec.has_value()) {
          return dec;
        }
        pos += pl_len;
        active_entries->push_back(std::move(entry));
        continue;
      }
      if (!can_spill_to_next_page) {
        return std::unexpected(CorruptFts5("fts5 poslist overflows term boundary"));
      }
      const std::size_t take = end_pos - pos;
      poslist_buf.clear();
      const auto* raw_ptr = reinterpret_cast<const std::uint8_t*>(slice.data() + pos);
      poslist_buf.insert(poslist_buf.end(), raw_ptr, raw_ptr + take);
      poslist_remaining = pl_len - take;
      pending_entry = std::move(entry);
      in_poslist = true;
      pos = end_pos;
    }
    return {};
  };

  for (std::uint32_t pg = desc.pgno_first; pg <= desc.pgno_last; ++pg) {
    const auto it = data_rows.find(Fts5LeafPageRowid(desc.segid, pg));
    if (it == data_rows.end()) {
      return std::unexpected(CorruptFts5("missing fts5 leaf page in %_data"));
    }
    const ByteView blk = it->second;
    if (blk.size() < 4U) {
      return std::unexpected(CorruptFts5("truncated fts5 leaf page header"));
    }
    const std::uint16_t i_rowid_off = ReadU16Be(blk, 0U);
    const std::uint16_t sz_leaf = ReadU16Be(blk, 2U);
    if (sz_leaf < 4U || sz_leaf > blk.size()) {
      return std::unexpected(CorruptFts5("invalid szLeaf in fts5 leaf page header"));
    }
    auto footer_res = ParseLeafFooter(blk, sz_leaf);
    if (!footer_res.has_value()) {
      return std::unexpected(std::move(footer_res.error()));
    }
    const std::vector<std::size_t>& term_offsets = *footer_res;
    const std::size_t cont_end = term_offsets.empty() ? sz_leaf : term_offsets[0];
    if (i_rowid_off != 0U && (i_rowid_off < 4U || i_rowid_off >= cont_end)) {
      return std::unexpected(CorruptFts5("invalid iRowidOff in fts5 leaf page header"));
    }

    // 1. Continuation bytes [4 .. cont_end) from previous page.
    if (cont_end > 4U) {
      if (!has_active_term) {
        // Skip already-merged continuation prefix on pruned incremental-merge pages.
        if (!skipping_pruned_prefix) {
          return std::unexpected(CorruptFts5("unexpected continuation bytes without active term"));
        }
      } else {
        has_prev_rowid_on_page = false;
        std::size_t pos = 4U;
        if (in_poslist) {
          const std::size_t take = std::min(poslist_remaining, cont_end - pos);
          const auto* raw_ptr = reinterpret_cast<const std::uint8_t*>(blk.data() + pos);
          poslist_buf.insert(poslist_buf.end(), raw_ptr, raw_ptr + take);
          pos += take;
          poslist_remaining -= take;
          if (poslist_remaining == 0U) {
            if (auto dec =
                    DecodePoslist(ByteView{reinterpret_cast<const std::byte*>(poslist_buf.data()),
                                           poslist_buf.size()},
                                  detail, pending_entry.positions);
                !dec.has_value()) {
              return std::unexpected(std::move(dec.error()));
            }
            active_entries->push_back(std::move(pending_entry));
            pending_entry = Fts5DocPosEntry{};
            poslist_buf.clear();
            in_poslist = false;
          }
        } else if (detail == Fts5DetailMode::None && !active_entries->empty()) {
          // Handle detail=none delete markers (0x00 / 0x00 0x00) that may start on next page.
          const std::size_t marker_end = (i_rowid_off != 0U) ? i_rowid_off : cont_end;
          std::size_t zero_count = 0U;
          while (pos < marker_end && std::to_integer<std::uint8_t>(blk[pos]) == 0x00U) {
            Fts5DocPosEntry& last = active_entries->back();
            if (last.is_delete && last.has_payload) {
              return std::unexpected(CorruptFts5("excess delete markers in detail=none doclist"));
            }
            if (!last.is_delete) {
              last.is_delete = true;
              last.has_payload = false;
            } else {
              last.has_payload = true;
            }
            ++zero_count;
            if (zero_count > 2U) {
              return std::unexpected(CorruptFts5("excess delete markers in detail=none doclist"));
            }
            ++pos;
          }
        }
        if (!in_poslist && pos < cont_end) {
          if (i_rowid_off == 0U || pos != i_rowid_off) {
            return std::unexpected(CorruptFts5("iRowidOff mismatch on continuation page"));
          }
          if (auto st = decode_doclist_range(blk.subspan(pos, cont_end - pos),
                                             term_offsets.empty() && pg < desc.pgno_last);
              !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
        }
      }
    }

    // 2. New terms starting on this page.
    std::string prev_term_on_page;
    for (std::size_t t = 0U; t < term_offsets.size(); ++t) {
      if (in_poslist) {
        return std::unexpected(CorruptFts5("truncated poslist before next term"));
      }
      std::size_t pos = term_offsets[t];
      const std::size_t t_end = (t + 1U < term_offsets.size()) ? term_offsets[t + 1U] : sz_leaf;
      std::string decoded_term;
      if (t == 0U) {
        std::uint64_t term_len = 0U;
        if (!ReadVarint(pos, blk, term_len) || term_len == 0U || term_len > t_end - pos) {
          return std::unexpected(CorruptFts5("invalid first term length on fts5 leaf page"));
        }
        decoded_term.assign(reinterpret_cast<const char*>(blk.data() + pos),
                            static_cast<std::size_t>(term_len));
        pos += static_cast<std::size_t>(term_len);
      } else {
        std::uint64_t n_keep = 0U;
        std::uint64_t n_append = 0U;
        if (!ReadVarint(pos, blk, n_keep) || !ReadVarint(pos, blk, n_append) ||
            n_keep > prev_term_on_page.size() || n_append > t_end - pos) {
          return std::unexpected(CorruptFts5("invalid prefix-compressed term on fts5 leaf page"));
        }
        decoded_term.reserve(static_cast<std::size_t>(n_keep + n_append));
        decoded_term.append(prev_term_on_page.data(), static_cast<std::size_t>(n_keep));
        decoded_term.append(reinterpret_cast<const char*>(blk.data() + pos),
                            static_cast<std::size_t>(n_append));
        pos += static_cast<std::size_t>(n_append);
      }
      if (decoded_term.empty() ||
          (!last_decoded_term.empty() && decoded_term <= last_decoded_term)) {
        return std::unexpected(CorruptFts5("out-of-order or empty term in fts5 segment"));
      }
      prev_term_on_page = decoded_term;
      last_decoded_term = decoded_term;
      active_term = std::move(decoded_term);
      active_entries = &out[active_term];
      has_active_term = true;
      skipping_pruned_prefix = false;
      has_prev_rowid_on_page = false;

      if (auto st = decode_doclist_range(blk.subspan(pos, t_end - pos),
                                         t + 1U == term_offsets.size() && pg < desc.pgno_last);
          !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
    }
  }

  if (in_poslist) {
    return std::unexpected(CorruptFts5("truncated poslist at end of fts5 segment"));
  }
  return out;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status VerifyFts5SegmentIdxAndDlidx(const Fts5SegmentDesc& desc,
                                    const std::map<std::int64_t, ByteView>& data_rows,
                                    std::span<const Fts5IdxRow> segment_idx_rows) {
  if (desc.pgno_first == 0U && desc.pgno_last == 0U) {
    // Drained input segment in an active SQLite incremental merge.
    return {};
  }
  if (segment_idx_rows.empty()) {
    return std::unexpected(CorruptFts5("missing %_idx rows for fts5 segment"));
  }
  // Verify first %_idx row has empty term BLOB (SQLite always creates (segid, X'', ...)).
  if (!segment_idx_rows[0].term.empty()) {
    return std::unexpected(CorruptFts5("first %_idx row for fts5 segment must have empty term"));
  }

  // Map leaf pgno -> (first_term, has_terms, first_rowid_opt) for all live pages in segment.
  std::map<std::uint32_t, std::string> page_first_term;
  std::map<std::uint32_t, std::optional<std::int64_t>> page_first_rowid;
  for (std::uint32_t pg = desc.pgno_first; pg <= desc.pgno_last; ++pg) {
    const auto it = data_rows.find(Fts5LeafPageRowid(desc.segid, pg));
    if (it == data_rows.end()) {
      return std::unexpected(CorruptFts5("missing leaf page during %_idx check"));
    }
    const ByteView blk = it->second;
    if (blk.size() < 4U) {
      return std::unexpected(CorruptFts5("truncated leaf page during %_idx check"));
    }
    const std::uint16_t i_rowid_off = ReadU16Be(blk, 0U);
    const std::uint16_t sz_leaf = ReadU16Be(blk, 2U);
    if (sz_leaf < 4U || sz_leaf > blk.size()) {
      return std::unexpected(CorruptFts5("invalid leaf header during %_idx check"));
    }
    auto footer_res = ParseLeafFooter(blk, sz_leaf);
    if (!footer_res.has_value()) {
      return std::unexpected(std::move(footer_res.error()));
    }
    if (i_rowid_off >= 4U && i_rowid_off < sz_leaf) {
      std::size_t rpos = i_rowid_off;
      std::uint64_t rid_u64 = 0U;
      if (!ReadVarint(rpos, blk, rid_u64)) {
        return std::unexpected(CorruptFts5("truncated iRowidOff rowid during %_idx check"));
      }
      page_first_rowid.emplace(pg, static_cast<std::int64_t>(rid_u64));
    } else {
      page_first_rowid.emplace(pg, std::nullopt);
    }
    if (!footer_res->empty()) {
      std::size_t tpos = (*footer_res)[0];
      std::uint64_t tlen = 0U;
      if (!ReadVarint(tpos, blk, tlen) || tlen == 0U || tlen > sz_leaf - tpos) {
        return std::unexpected(CorruptFts5("invalid first term during %_idx check"));
      }
      page_first_term.emplace(pg, std::string{reinterpret_cast<const char*>(blk.data() + tpos),
                                              static_cast<std::size_t>(tlen)});
    }
  }

  // Verify every live page with terms (after pgno_first) has a corresponding %_idx entry,
  // and verify DLIDX pages for every %_idx row with the dlidx bit set.
  std::map<std::uint32_t, const Fts5IdxRow*> idx_by_pgno;
  for (const Fts5IdxRow& row : segment_idx_rows) {
    if (std::cmp_not_equal(row.segid, desc.segid) || row.pgno_val < 2) {
      return std::unexpected(CorruptFts5("invalid %_idx row values"));
    }
    const auto pgno = static_cast<std::uint32_t>(static_cast<std::uint64_t>(row.pgno_val) >> 1U);
    const bool has_dlidx = (static_cast<std::uint64_t>(row.pgno_val) & std::uint64_t{1U}) != 0U;
    if (pgno > desc.pgno_last) {
      return std::unexpected(CorruptFts5("%_idx pgno exceeds segment pgno_last"));
    }
    if (pgno >= desc.pgno_first) {
      idx_by_pgno[pgno] = &row;
      if (!row.term.empty()) {
        const auto ft_it = page_first_term.find(pgno);
        if (ft_it == page_first_term.end()) {
          return std::unexpected(CorruptFts5("%_idx points to leaf page with no terms"));
        }
        const ByteView term_view = row.term.view();
        const std::string_view idx_term{reinterpret_cast<const char*>(term_view.data()),
                                        term_view.size()};
        if (idx_term > ft_it->second) {
          return std::unexpected(CorruptFts5("%_idx key exceeds leaf page first term"));
        }
      }
      if (has_dlidx) {
        // Verify full DLIDX tree starting at dlidx_pgno = pgno across all heights and sibling
        // pages.
        std::vector<std::uint32_t> level_pages;
        for (std::uint32_t p0 = pgno; data_rows.contains(Fts5DlidxPageRowid(desc.segid, 0U, p0));
             ++p0) {
          level_pages.push_back(p0);
        }
        if (level_pages.empty()) {
          return std::unexpected(CorruptFts5("missing DLIDX leaf page"));
        }
        std::map<std::uint32_t, std::int64_t> prev_level_first_rids;
        std::uint32_t height = 0U;
        while (true) {
          bool any_has_parent = false;
          std::map<std::uint32_t, std::int64_t> cur_level_first_rids;
          for (const std::uint32_t dl_pg : level_pages) {
            const auto cur_it = data_rows.find(Fts5DlidxPageRowid(desc.segid, height, dl_pg));
            if (cur_it == data_rows.end() || cur_it->second.size() < 2U) {
              return std::unexpected(CorruptFts5("missing DLIDX level page"));
            }
            const ByteView dl_blk = cur_it->second;
            const auto has_parent = std::to_integer<std::uint8_t>(dl_blk[0]);
            if (has_parent != 0U && has_parent != 1U) {
              return std::unexpected(CorruptFts5("invalid DLIDX bHasParent byte"));
            }
            any_has_parent |= (has_parent == 1U);
            std::size_t dpos = 1U;
            std::uint64_t first_child = 0U;
            std::uint64_t first_rid_u64 = 0U;
            if (!ReadVarint(dpos, dl_blk, first_child) ||
                !ReadVarint(dpos, dl_blk, first_rid_u64) || first_child == 0U ||
                first_child > 0x7fffffffULL) {
              return std::unexpected(CorruptFts5("truncated DLIDX header"));
            }
            auto cur_child = static_cast<std::uint32_t>(first_child);
            auto cur_rid = static_cast<std::int64_t>(first_rid_u64);
            cur_level_first_rids.emplace(dl_pg, cur_rid);

            const auto check_entry = [&](std::uint32_t child_pg,
                                         std::optional<std::int64_t> expected_rid) -> Status {
              if (height == 0U) {
                const auto leaf_it = page_first_rowid.find(child_pg);
                if (leaf_it == page_first_rowid.end()) {
                  return std::unexpected(CorruptFts5("DLIDX references out-of-range leaf page"));
                }
                if (expected_rid.has_value()) {
                  if (!leaf_it->second.has_value() || *leaf_it->second != *expected_rid) {
                    return std::unexpected(CorruptFts5("DLIDX entry mismatches leaf page rowid"));
                  }
                } else if (leaf_it->second.has_value()) {
                  return std::unexpected(CorruptFts5("DLIDX zero delta on leaf page with rowid"));
                }
              } else {
                const auto child_it = prev_level_first_rids.find(child_pg);
                if (!expected_rid.has_value() || child_it == prev_level_first_rids.end() ||
                    child_it->second != *expected_rid) {
                  return std::unexpected(CorruptFts5("DLIDX parent entry mismatches child page"));
                }
              }
              return {};
            };

            if (auto ok = check_entry(cur_child, cur_rid); !ok.has_value()) {
              return ok;
            }
            while (dpos < dl_blk.size()) {
              std::uint64_t delta = 0U;
              if (!ReadVarint(dpos, dl_blk, delta)) {
                return std::unexpected(CorruptFts5("truncated DLIDX delta entry"));
              }
              ++cur_child;
              if (delta == 0U) {
                if (height > 0U) {
                  return std::unexpected(CorruptFts5("zero delta in interior DLIDX page"));
                }
                if (auto ok = check_entry(cur_child, std::nullopt); !ok.has_value()) {
                  return ok;
                }
              } else {
                const auto next_rid =
                    static_cast<std::int64_t>(static_cast<std::uint64_t>(cur_rid) + delta);
                if (next_rid <= cur_rid) {
                  return std::unexpected(CorruptFts5("non-ascending rowid in DLIDX page"));
                }
                cur_rid = next_rid;
                if (auto ok = check_entry(cur_child, cur_rid); !ok.has_value()) {
                  return ok;
                }
              }
            }
          }
          if (!any_has_parent) {
            if (level_pages.size() != 1U) {
              return std::unexpected(CorruptFts5("multiple root DLIDX pages without parent"));
            }
            break;
          }
          prev_level_first_rids = std::move(cur_level_first_rids);
          // Collect all sibling pages that exist at the next height starting from pgno.
          ++height;
          if (height >= 32U) {
            return std::unexpected(CorruptFts5("DLIDX height overflow"));
          }
          level_pages.clear();
          for (std::uint32_t next_pg = pgno;
               data_rows.contains(Fts5DlidxPageRowid(desc.segid, height, next_pg)); ++next_pg) {
            level_pages.push_back(next_pg);
          }
          if (level_pages.empty()) {
            return std::unexpected(CorruptFts5("missing DLIDX parent level"));
          }
        }
      }
    }
  }

  for (const auto& [pg, _term] : page_first_term) {
    static_cast<void>(_term);
    if (pg > desc.pgno_first && !idx_by_pgno.contains(pg)) {
      return std::unexpected(CorruptFts5("missing %_idx entry for leaf page"));
    }
  }
  return {};
}

Result<Fts5SegmentPostings> MergeFts5Segments(
    std::span<const Fts5SegmentPostings* const> newest_to_oldest, bool drop_tombstones) try {
  Fts5SegmentPostings merged{};
  if (newest_to_oldest.empty()) {
    return merged;
  }

  // Collect all distinct terms across all input segments in sorted order.
  // For each term, merge rowids across segments in newest -> oldest precedence order.
  struct RowidState {
    bool settled = false;  // Stopped by a tombstone (older segments ignored).
    bool is_delete = false;
    bool has_payload = false;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> positions{};
  };

  // Use a multi-way cursor over the sorted std::map iterators so we process one term at a time
  // without copying term strings redundantly.
  std::vector<Fts5SegmentPostings::const_iterator> iters;
  std::vector<Fts5SegmentPostings::const_iterator> ends;
  iters.reserve(newest_to_oldest.size());
  ends.reserve(newest_to_oldest.size());
  for (const Fts5SegmentPostings* seg : newest_to_oldest) {
    if (seg != nullptr && !seg->empty()) {
      iters.push_back(seg->cbegin());
      ends.push_back(seg->cend());
    }
  }

  while (true) {
    std::optional<std::string_view> min_term;
    for (std::size_t i = 0U; i < iters.size(); ++i) {
      if (iters[i] != ends[i]) {
        if (!min_term.has_value() || iters[i]->first < *min_term) {
          min_term = iters[i]->first;
        }
      }
    }
    if (!min_term.has_value()) {
      break;
    }
    const std::string term_key{*min_term};

    std::map<std::int64_t, RowidState> per_rowid;
    for (std::size_t i = 0U; i < iters.size(); ++i) {
      if (iters[i] == ends[i] || iters[i]->first != term_key) {
        continue;
      }
      for (const Fts5DocPosEntry& e : iters[i]->second) {
        RowidState& st = per_rowid[e.rowid];
        if (st.settled) {
          continue;
        }
        if (e.has_payload && !st.has_payload) {
          st.has_payload = true;
          st.positions = e.positions;
        }
        if (e.is_delete) {
          st.is_delete = true;
          st.settled = true;
        }
      }
      ++iters[i];
    }

    std::vector<Fts5DocPosEntry> out_entries;
    out_entries.reserve(per_rowid.size());
    for (auto& [rid, st] : per_rowid) {
      if (drop_tombstones) {
        if (!st.has_payload) {
          continue;
        }
        out_entries.push_back(Fts5DocPosEntry{
            .rowid = rid,
            .is_delete = false,
            .has_payload = true,
            .positions = std::move(st.positions),
        });
      } else {
        if (!st.has_payload && !st.is_delete) {
          continue;
        }
        out_entries.push_back(Fts5DocPosEntry{
            .rowid = rid,
            .is_delete = st.is_delete,
            .has_payload = st.has_payload,
            .positions = std::move(st.positions),
        });
      }
    }
    if (!out_entries.empty()) {
      merged.emplace(term_key, std::move(out_entries));
    }
  }
  return merged;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<Fts5InvertedIndex> MaterializeMainInvertedIndex(const Fts5SegmentPostings& merged_live,
                                                       Fts5DetailMode detail) try {
  Fts5InvertedIndex out{};
  for (const auto& [prefixed_term, entries] : merged_live) {
    if (prefixed_term.size() < 2U || prefixed_term[0] != '0') {
      continue;
    }
    std::vector<Fts5Posting> postings;
    for (const Fts5DocPosEntry& e : entries) {
      if (!e.has_payload) {
        continue;
      }
      if (detail == Fts5DetailMode::None) {
        postings.push_back(Fts5Posting{
            .rowid = e.rowid,
            .col_index = 0U,
            .position = 0U,
        });
      } else {
        for (const auto& [col, pos] : e.positions) {
          postings.push_back(Fts5Posting{
              .rowid = e.rowid,
              .col_index = col,
              .position = (detail == Fts5DetailMode::Full) ? pos : 0U,
          });
        }
      }
    }
    if (!postings.empty()) {
      out.emplace(prefixed_term.substr(1U), std::move(postings));
    }
  }
  return out;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Fts5DocTermPositions BuildDocumentSegmentTermMap(std::span<const std::vector<Fts5Token>> col_tokens,
                                                 const std::vector<bool>& unindexed,
                                                 Fts5DetailMode detail,
                                                 std::span<const std::uint32_t> prefix_lengths) {
  Fts5DocTermPositions doc_map;

  const auto record_term = [&](std::string_view prefixed_term, std::uint32_t col,
                               std::uint32_t pos) {
    auto it = doc_map.find(prefixed_term);
    if (it == doc_map.end()) {
      it = doc_map
               .emplace(std::string{prefixed_term},
                        std::vector<std::pair<std::uint32_t, std::uint32_t>>{})
               .first;
    }
    if (detail == Fts5DetailMode::None) {
      return;
    }
    if (detail == Fts5DetailMode::Column) {
      if (it->second.empty() || it->second.back().first != col) {
        it->second.emplace_back(col, 0U);
      }
      return;
    }
    it->second.emplace_back(col, pos);
  };

  std::string scratch;
  for (std::size_t c = 0U; c < col_tokens.size(); ++c) {
    if (c < unindexed.size() && unindexed[c]) {
      continue;
    }
    for (const Fts5Token& tok : col_tokens[c]) {
      scratch.clear();
      scratch.push_back('0');
      scratch.append(tok.term);
      record_term(scratch, static_cast<std::uint32_t>(c), tok.position);

      for (std::size_t p = 0U; p < prefix_lengths.size(); ++p) {
        const auto pref = TruncateUtf8Codepoints(tok.term, prefix_lengths[p]);
        if (pref.has_value()) {
          scratch.clear();
          scratch.push_back(static_cast<char>('1' + p));
          scratch.append(*pref);
          record_term(scratch, static_cast<std::uint32_t>(c), tok.position);
        }
      }
    }
  }
  return doc_map;
}

void AddDocumentTokensToSegmentPostings(std::int64_t rowid,
                                        std::span<const std::vector<Fts5Token>> col_tokens,
                                        const std::vector<bool>& unindexed, Fts5DetailMode detail,
                                        std::span<const std::uint32_t> prefix_lengths,
                                        Fts5SegmentPostings& out) {
  Fts5DocTermPositions doc_map =
      BuildDocumentSegmentTermMap(col_tokens, unindexed, detail, prefix_lengths);
  for (auto& [key, positions] : doc_map) {
    auto& entries = out[key];
    const auto it = std::ranges::lower_bound(
        entries, rowid, std::less<>{}, [](const Fts5DocPosEntry& e) noexcept { return e.rowid; });
    if (it != entries.end() && it->rowid == rowid) {
      it->has_payload = true;
      it->positions = std::move(positions);
    } else {
      entries.insert(it, Fts5DocPosEntry{
                             .rowid = rowid,
                             .is_delete = false,
                             .has_payload = true,
                             .positions = std::move(positions),
                         });
    }
  }
}

std::optional<std::uint32_t> AllocateFts5SegmentId(const Fts5StructureRecord& structure) noexcept {
  std::uint32_t candidate = 1U;
  while (candidate <= kFts5MaxSegid) {
    bool used = false;
    for (const Fts5LevelDesc& lvl : structure.levels) {
      for (const Fts5SegmentDesc& seg : lvl.segments) {
        if (seg.segid == candidate) {
          used = true;
          break;
        }
      }
      if (used) {
        break;
      }
    }
    if (!used) {
      return candidate;
    }
    ++candidate;
  }
  return std::nullopt;
}

}  // namespace modern_sqlite::fts5_detail
