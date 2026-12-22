#ifndef MODERN_SQLITE_SRC_RUNTIME_FTS5_FORMAT_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_FTS5_FORMAT_HPP_

#include <cstddef>
#include <cstdint>
#include <map>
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

namespace modern_sqlite::fts5_detail {

inline constexpr std::uint32_t kFts5FormatVersion = 4U;
inline constexpr std::uint32_t kFts5DefaultPgsz = 4050U;
inline constexpr std::uint32_t kFts5MinPgsz = 32U;
inline constexpr std::uint32_t kFts5MaxPgsz = 65536U;
inline constexpr std::uint32_t kFts5DefaultAutomerge = 4U;
inline constexpr std::uint32_t kFts5DefaultCrisismerge = 16U;
inline constexpr std::uint32_t kFts5DefaultUsermerge = 4U;
inline constexpr std::int32_t kFts5DefaultDeletemerge = 10;
inline constexpr std::uint32_t kFts5MinDlidxPages = 4U;
inline constexpr std::uint32_t kFts5MaxSegid = 32767U;

inline constexpr std::int64_t kFts5AveragesRowid = 1;
inline constexpr std::int64_t kFts5StructureRowid = 10;

enum class Fts5DetailMode : std::uint8_t {
  Full,
  Column,
  None,
};

enum class Fts5ContentMode : std::uint8_t {
  Internal,
  Contentless,
  External,
};

struct Fts5TableOptions {
  Fts5DetailMode detail = Fts5DetailMode::Full;
  Fts5ContentMode content_mode = Fts5ContentMode::Internal;
  std::string external_content_table{};
  std::string external_content_rowid{};
  bool columnsize = true;
  std::vector<std::uint32_t> prefix_lengths{};
};

struct Fts5ConfigState {
  std::uint32_t version = kFts5FormatVersion;
  std::uint32_t pgsz = kFts5DefaultPgsz;
  std::uint32_t automerge = kFts5DefaultAutomerge;
  std::uint32_t crisismerge = kFts5DefaultCrisismerge;
  std::uint32_t usermerge = kFts5DefaultUsermerge;
  std::int32_t deletemerge = kFts5DefaultDeletemerge;
  std::uint32_t secure_delete = 0U;
  std::string rank_expr{};
};

struct Fts5SegmentDesc {
  std::uint32_t segid = 0U;
  std::uint32_t pgno_first = 1U;
  std::uint32_t pgno_last = 1U;
};

struct Fts5LevelDesc {
  std::uint32_t n_merge = 0U;
  std::vector<Fts5SegmentDesc> segments{};  // Ordered oldest -> newest within level.
};

struct Fts5StructureRecord {
  std::uint32_t cookie = 0U;
  std::uint64_t write_counter = 0U;
  std::vector<Fts5LevelDesc> levels{};  // Level 0 = newest, higher levels = older.

  [[nodiscard]] std::uint64_t TotalSegmentCount() const noexcept {
    std::uint64_t count = 0U;
    for (const Fts5LevelDesc& lvl : levels) {
      count += lvl.segments.size();
    }
    return count;
  }
};

struct Fts5AveragesRecord {
  std::uint64_t total_rows = 0U;
  std::vector<std::uint64_t> col_token_totals{};
};

struct Fts5DocPosEntry {
  std::int64_t rowid = 0;
  bool is_delete = false;
  bool has_payload = false;
  // Sorted strictly ascending by (col_index, position) for Detail::Full;
  // sorted strictly ascending unique (col_index, 0) for Detail::Column;
  // empty for Detail::None.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> positions{};
};

// Keys are binary prefixed terms ('0' + term for main index, '1' + prefix for 1st prefix index,
// etc.), sorted in unsigned byte order matching SQLite's BINARY collation.
using Fts5SegmentPostings = std::map<std::string, std::vector<Fts5DocPosEntry>, std::less<>>;

struct Fts5IdxRow {
  std::int64_t segid = 0;
  ByteBuffer term{};
  std::int64_t pgno_val = 0;

  [[nodiscard]] Fts5IdxRow Clone() const {
    return Fts5IdxRow{
        .segid = segid,
        .term = ByteBuffer::CopyOf(term.view()),
        .pgno_val = pgno_val,
    };
  }
};

struct Fts5EncodedSegment {
  std::uint32_t segid = 0U;
  std::uint32_t pgno_first = 1U;
  std::uint32_t pgno_last = 1U;
  std::vector<std::pair<std::int64_t, ByteBuffer>> data_rows{};
  std::vector<Fts5IdxRow> idx_rows{};
};

[[nodiscard]] constexpr std::int64_t Fts5LeafPageRowid(std::uint32_t segid,
                                                       std::uint32_t pgno) noexcept {
  return static_cast<std::int64_t>((static_cast<std::uint64_t>(segid) << 37U) |
                                   static_cast<std::uint64_t>(pgno));
}

[[nodiscard]] constexpr std::int64_t Fts5DlidxPageRowid(std::uint32_t segid, std::uint32_t height,
                                                        std::uint32_t pgno) noexcept {
  return static_cast<std::int64_t>(
      (static_cast<std::uint64_t>(segid) << 37U) | (std::uint64_t{1U} << 36U) |
      (static_cast<std::uint64_t>(height) << 31U) | static_cast<std::uint64_t>(pgno));
}

[[nodiscard]] constexpr std::int64_t Fts5SegmentMinRowid(std::uint32_t segid) noexcept {
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(segid) << 37U);
}

[[nodiscard]] constexpr std::int64_t Fts5SegmentMaxRowid(std::uint32_t segid) noexcept {
  return static_cast<std::int64_t>(((static_cast<std::uint64_t>(segid) + 1U) << 37U) - 1U);
}

[[nodiscard]] constexpr std::int64_t Fts5IdxPgnoValue(std::uint32_t pgno, bool has_dlidx) noexcept {
  return static_cast<std::int64_t>((static_cast<std::uint64_t>(pgno) << 1U) |
                                   (has_dlidx ? std::uint64_t{1U} : std::uint64_t{0U}));
}

[[nodiscard]] constexpr std::uint32_t Fts5SegidFromDataRowid(std::int64_t rowid) noexcept {
  return static_cast<std::uint32_t>(static_cast<std::uint64_t>(rowid) >> 37U);
}

[[nodiscard]] constexpr bool Fts5IsDlidxDataRowid(std::int64_t rowid) noexcept {
  return ((static_cast<std::uint64_t>(rowid) >> 36U) & std::uint64_t{1U}) != 0U;
}

[[nodiscard]] constexpr std::uint32_t Fts5DlidxHeightFromDataRowid(std::int64_t rowid) noexcept {
  return static_cast<std::uint32_t>((static_cast<std::uint64_t>(rowid) >> 31U) &
                                    std::uint64_t{0x1fU});
}

[[nodiscard]] constexpr std::uint32_t Fts5PgnoFromDataRowid(std::int64_t rowid) noexcept {
  return static_cast<std::uint32_t>(static_cast<std::uint64_t>(rowid) & std::uint64_t{0x7fffffffU});
}

// Truncates a UTF-8 token to exactly codepoint_count codepoints; returns std::nullopt if the
// token has fewer than codepoint_count codepoints.
[[nodiscard]] std::optional<std::string_view> TruncateUtf8Codepoints(
    std::string_view utf8, std::uint32_t codepoint_count) noexcept;

[[nodiscard]] Result<ByteBuffer> EncodeFts5AveragesRecord(
    std::uint64_t total_rows, std::span<const std::uint64_t> col_token_totals);

[[nodiscard]] Result<Fts5AveragesRecord> DecodeFts5AveragesRecord(ByteView blob,
                                                                  std::size_t num_cols);

[[nodiscard]] Result<ByteBuffer> EncodeFts5DocsizeRecord(std::span<const std::uint32_t> col_tokens);

[[nodiscard]] Result<std::vector<std::uint32_t>> DecodeFts5DocsizeRecord(ByteView blob,
                                                                         std::size_t num_cols);

[[nodiscard]] Result<ByteBuffer> EncodeFts5StructureRecord(const Fts5StructureRecord& structure);

[[nodiscard]] Result<Fts5StructureRecord> DecodeFts5StructureRecord(ByteView blob);

// Encodes a sorted segment postings map into SQLite 3.54.0-compatible %_data leaf + DLIDX pages
// and %_idx index rows.
[[nodiscard]] Result<Fts5EncodedSegment> EncodeFts5Segment(std::uint32_t segid,
                                                           const Fts5SegmentPostings& postings,
                                                           Fts5DetailMode detail,
                                                           std::uint32_t pgsz);

// Decodes a segment's leaf pages (pgno_first..pgno_last) from a %_data row map into postings.
[[nodiscard]] Result<Fts5SegmentPostings> DecodeFts5Segment(
    const Fts5SegmentDesc& desc, const std::map<std::int64_t, ByteView>& data_rows,
    Fts5DetailMode detail);

// Verifies a segment's %_idx rows and any referenced DLIDX trees against its %_data leaf pages.
[[nodiscard]] Status VerifyFts5SegmentIdxAndDlidx(const Fts5SegmentDesc& desc,
                                                  const std::map<std::int64_t, ByteView>& data_rows,
                                                  std::span<const Fts5IdxRow> segment_idx_rows);

// Merges postings from segments ordered newest -> oldest. If drop_tombstones is true, pure
// delete tombstones are omitted and surviving live entries clear is_delete.
[[nodiscard]] Result<Fts5SegmentPostings> MergeFts5Segments(
    std::span<const Fts5SegmentPostings* const> newest_to_oldest, bool drop_tombstones);

// Materializes main-index ('0') live postings from a merged segment map into Fts5InvertedIndex.
[[nodiscard]] Result<Fts5InvertedIndex> MaterializeMainInvertedIndex(
    const Fts5SegmentPostings& merged_live, Fts5DetailMode detail);

// Per-document prefixed term -> sorted (col_index, position) list built for segment insertion.
using Fts5DocTermPositions =
    std::map<std::string, std::vector<std::pair<std::uint32_t, std::uint32_t>>, std::less<>>;

// Builds per-document entries (main index '0' + configured prefix indexes '1'..'k') from a
// single document's tokenized columns without mutating any segment map.
[[nodiscard]] Fts5DocTermPositions BuildDocumentSegmentTermMap(
    std::span<const std::vector<Fts5Token>> col_tokens, const std::vector<bool>& unindexed,
    Fts5DetailMode detail, std::span<const std::uint32_t> prefix_lengths);

// Populates per-document entries (main index '0' + configured prefix indexes '1'..'k') into a
// postings map for a single document's tokenized columns.
void AddDocumentTokensToSegmentPostings(std::int64_t rowid,
                                        std::span<const std::vector<Fts5Token>> col_tokens,
                                        const std::vector<bool>& unindexed, Fts5DetailMode detail,
                                        std::span<const std::uint32_t> prefix_lengths,
                                        Fts5SegmentPostings& out);

// Allocates the lowest unused segment ID in [1, kFts5MaxSegid], or std::nullopt if exhausted.
[[nodiscard]] std::optional<std::uint32_t> AllocateFts5SegmentId(
    const Fts5StructureRecord& structure) noexcept;

}  // namespace modern_sqlite::fts5_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FTS5_FORMAT_HPP_
