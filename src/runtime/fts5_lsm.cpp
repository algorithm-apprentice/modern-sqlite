#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "fts5_format.hpp"
#include "fts5_vtab_internal.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::fts5_detail {
namespace {}  // namespace

VirtualTableShadowPersistence Fts5Table::shadow_persistence() const {
  VirtualTableShadowPersistence spec{};
  spec.uses_shadow_tables = true;
  spec.primary_shadow_table = data_table_name_;

  // 1. <name>_data (always created; seeded with id=1 empty averages + id=10 empty structure).
  VirtualTableShadowTableSpec data_spec{};
  data_spec.name = data_table_name_;
  data_spec.create_sql = "CREATE TABLE " + SingleQuoteFts5Ident(data_table_name_) +
                         "(id INTEGER PRIMARY KEY, block BLOB)";
  data_spec.without_rowid = false;
  {
    VirtualTableShadowRow avg_row{};
    avg_row.rowid = kFts5AveragesRowid;
    avg_row.columns.push_back(SqlValue::Blob(ByteBuffer{}));
    data_spec.initial_rows.push_back(std::move(avg_row));

    VirtualTableShadowRow struct_row{};
    struct_row.rowid = kFts5StructureRowid;
    auto init_struct = EncodeFts5StructureRecord(Fts5StructureRecord{});
    struct_row.columns.push_back(
        SqlValue::Blob(init_struct.has_value() ? std::move(*init_struct) : ByteBuffer{}));
    data_spec.initial_rows.push_back(std::move(struct_row));
  }
  spec.tables.push_back(std::move(data_spec));

  // 2. <name>_idx (always created; WITHOUT ROWID primary key (segid, term)).
  VirtualTableShadowTableSpec idx_spec{};
  idx_spec.name = idx_table_name_;
  idx_spec.create_sql = "CREATE TABLE " + SingleQuoteFts5Ident(idx_table_name_) +
                        "(segid, term, pgno, PRIMARY KEY(segid, term)) WITHOUT ROWID";
  idx_spec.without_rowid = true;
  idx_spec.pk_column_count = 2U;
  idx_spec.column_count = 3U;
  spec.tables.push_back(std::move(idx_spec));

  // 3. <name>_content (created only for ContentMode::Internal).
  if (options_.content_mode == Fts5ContentMode::Internal) {
    VirtualTableShadowTableSpec content_spec{};
    content_spec.name = content_table_name_;
    content_spec.create_sql =
        "CREATE TABLE " + SingleQuoteFts5Ident(content_table_name_) + "(id INTEGER PRIMARY KEY";
    for (std::size_t c = 0U; c < col_names_.size(); ++c) {
      content_spec.create_sql.append(", c");
      content_spec.create_sql.append(std::to_string(c));
    }
    content_spec.create_sql.push_back(')');
    content_spec.without_rowid = false;
    spec.tables.push_back(std::move(content_spec));
  }

  // 4. <name>_docsize (created unless columnsize=0).
  if (options_.columnsize) {
    VirtualTableShadowTableSpec docsize_spec{};
    docsize_spec.name = docsize_table_name_;
    docsize_spec.create_sql = "CREATE TABLE " + SingleQuoteFts5Ident(docsize_table_name_) +
                              "(id INTEGER PRIMARY KEY, sz BLOB)";
    docsize_spec.without_rowid = false;
    spec.tables.push_back(std::move(docsize_spec));
  }

  // 5. <name>_config (always created; WITHOUT ROWID primary key (k), seeded with version=4).
  VirtualTableShadowTableSpec config_spec{};
  config_spec.name = config_table_name_;
  config_spec.create_sql = "CREATE TABLE " + SingleQuoteFts5Ident(config_table_name_) +
                           "(k PRIMARY KEY, v) WITHOUT ROWID";
  config_spec.without_rowid = true;
  config_spec.pk_column_count = 1U;
  config_spec.column_count = 2U;
  {
    VirtualTableShadowRow ver_row{};
    ver_row.columns.push_back(SqlValue::Text("version"));
    ver_row.columns.push_back(SqlValue::Integer(static_cast<std::int64_t>(kFts5FormatVersion)));
    config_spec.initial_rows.push_back(std::move(ver_row));
  }
  spec.tables.push_back(std::move(config_spec));

  if (options_.content_mode == Fts5ContentMode::External) {
    spec.external_content_table = options_.external_content_table;
    spec.external_content_rowid = options_.external_content_rowid;
    spec.external_content_columns = col_names_;
  }
  return spec;
}

Status Fts5Table::LoadPersistedShadowState(const VirtualTableShadowSnapshot& snap) try {
  const std::size_t num_cols = col_names_.size();
  data_ = Fts5TableData{};
  data_.col_token_totals.assign(num_cols, 0U);
  in_transaction_ = false;
  undo_log_.clear();
  savepoints_.clear();
  shadow_ops_.clear();

  const auto find_tbl = [&](std::string_view name) -> const VirtualTableShadowTableSnapshot* {
    for (const VirtualTableShadowTableSnapshot& t : snap.tables) {
      if (EqualAsciiCaseInsensitive(t.table_name, name)) {
        return &t;
      }
    }
    return nullptr;
  };
  const auto record_load_corrupt = [&](std::string detail) {
    if (!data_.load_corruption_error.has_value()) {
      data_.load_corruption_error = Error::Create(
          ErrorCode::Corruption, "database disk image is malformed: " + std::move(detail));
    }
  };
  const auto record_integrity_err = [&](std::string detail) {
    if (!data_.persisted_integrity_error.has_value()) {
      data_.persisted_integrity_error = Error::Create(
          ErrorCode::Corruption, "database disk image is malformed: " + std::move(detail));
    }
  };
  const auto advance_next_rid = [&](std::int64_t rid) noexcept {
    if (rid >= data_.next_rowid && rid < (std::numeric_limits<std::int64_t>::max)()) {
      data_.next_rowid = rid + 1;
    }
  };

  // 1. Load %_config
  const auto* cfg_tbl = find_tbl(config_table_name_);
  if (cfg_tbl == nullptr || !cfg_tbl->exists) {
    record_load_corrupt("missing " + config_table_name_);
  } else {
    bool saw_version = false;
    for (const VirtualTableShadowRow& row : cfg_tbl->rows) {
      if (row.columns.size() < 2U) {
        continue;
      }
      const std::string key = SqlValueToFts5Text(row.columns[0]);
      const SqlValue& val = row.columns[1];
      if (EqualAsciiCaseInsensitive(key, "version")) {
        saw_version = true;
        const auto iv = TryExtractFts5ConfigInt(val);
        if (!iv.has_value() || std::cmp_not_equal(*iv, kFts5FormatVersion)) {
          record_load_corrupt("unsupported fts5 version in %_config");
        } else {
          data_.config.version = static_cast<std::uint32_t>(*iv);
        }
      } else if (EqualAsciiCaseInsensitive(key, "pgsz")) {
        if (const auto iv = TryExtractFts5ConfigInt(val);
            iv.has_value() && std::cmp_greater_equal(*iv, kFts5MinPgsz) &&
            std::cmp_less_equal(*iv, kFts5MaxPgsz)) {
          data_.config.pgsz = static_cast<std::uint32_t>(*iv);
        }
      } else if (EqualAsciiCaseInsensitive(key, "automerge")) {
        if (const auto iv = TryExtractFts5ConfigInt(val); iv.has_value() && *iv >= 0 && *iv <= 64) {
          data_.config.automerge = static_cast<std::uint32_t>(*iv);
        }
      } else if (EqualAsciiCaseInsensitive(key, "crisismerge")) {
        if (const auto iv = TryExtractFts5ConfigInt(val); iv.has_value() && *iv >= 0) {
          data_.config.crisismerge = static_cast<std::uint32_t>(
              std::min<std::int64_t>(*iv, (std::numeric_limits<std::uint32_t>::max)()));
        }
      } else if (EqualAsciiCaseInsensitive(key, "usermerge")) {
        if (const auto iv = TryExtractFts5ConfigInt(val); iv.has_value() && *iv >= 2 && *iv <= 16) {
          data_.config.usermerge = static_cast<std::uint32_t>(*iv);
        }
      } else if (EqualAsciiCaseInsensitive(key, "deletemerge")) {
        if (const auto iv = TryExtractFts5ConfigInt(val); iv.has_value()) {
          data_.config.deletemerge = static_cast<std::int32_t>(
              std::clamp<std::int64_t>(*iv, (std::numeric_limits<std::int32_t>::min)(),
                                       (std::numeric_limits<std::int32_t>::max)()));
        }
      } else if (EqualAsciiCaseInsensitive(key, "secure-delete")) {
        if (const auto iv = TryExtractFts5ConfigInt(val); iv.has_value() && *iv >= 0) {
          data_.config.secure_delete = static_cast<std::uint32_t>(*iv);
        }
      } else if (EqualAsciiCaseInsensitive(key, "rank")) {
        data_.config.rank_expr = SqlValueToFts5Text(val);
      }
    }
    if (!saw_version) {
      record_load_corrupt("missing version in %_config");
    }
  }

  // 2. Load %_content or external content rows (stored for SELECT / highlight / snippet /
  //    rebuild / integrity-check; live search index comes directly from binary %_data segments).
  if (options_.content_mode == Fts5ContentMode::Internal) {
    const auto* content_tbl = find_tbl(content_table_name_);
    if (content_tbl == nullptr || !content_tbl->exists) {
      record_load_corrupt("missing " + content_table_name_);
    } else {
      for (const VirtualTableShadowRow& row : content_tbl->rows) {
        Fts5StoredDoc doc{};
        doc.values.resize(num_cols);
        doc.tokens.resize(num_cols);
        for (std::size_t c = 0U; c < num_cols; ++c) {
          if (c < row.columns.size()) {
            doc.values[c] = row.columns[c].Clone();
          }
          const std::string text = SqlValueToFts5Text(doc.values[c]);
          auto toks = TokenizeFts5Text(tokenizer_, text);
          if (!unindexed_[c]) {
            doc.total_tokens += static_cast<std::uint32_t>(toks.size());
          }
          doc.tokens[c] = std::move(toks);
        }
        data_.docs.emplace(row.rowid, std::move(doc));
        advance_next_rid(row.rowid);
      }
    }
  } else if (options_.content_mode == Fts5ContentMode::External) {
    data_.external_content_exists = snap.external_content_exists;
    data_.external_content_error = snap.external_content_error;
    if (snap.external_content_exists && !snap.external_content_error.has_value()) {
      for (const VirtualTableShadowRow& row : snap.external_content_rows) {
        Fts5StoredDoc doc{};
        doc.values.resize(num_cols);
        doc.tokens.resize(num_cols);
        for (std::size_t c = 0U; c < num_cols; ++c) {
          if (c < row.columns.size()) {
            doc.values[c] = row.columns[c].Clone();
          }
          const std::string text = SqlValueToFts5Text(doc.values[c]);
          auto toks = TokenizeFts5Text(tokenizer_, text);
          if (!unindexed_[c]) {
            doc.total_tokens += static_cast<std::uint32_t>(toks.size());
          }
          doc.tokens[c] = std::move(toks);
        }
        data_.docs.emplace(row.rowid, std::move(doc));
        advance_next_rid(row.rowid);
      }
    }
  }

  // 3. Load %_docsize (if columnsize=1).
  if (options_.columnsize) {
    const auto* docsize_tbl = find_tbl(docsize_table_name_);
    if (docsize_tbl == nullptr || !docsize_tbl->exists) {
      record_load_corrupt("missing " + docsize_table_name_);
    } else {
      for (const VirtualTableShadowRow& row : docsize_tbl->rows) {
        if (row.columns.empty() || row.columns[0].type() != SqlValueType::Blob ||
            !row.columns[0].blob_value().has_value()) {
          record_integrity_err("non-blob sz in %_docsize");
          continue;
        }
        auto decoded = DecodeFts5DocsizeRecord(*row.columns[0].blob_value(), num_cols);
        if (!decoded.has_value()) {
          record_integrity_err(std::string{decoded.error().message()});
          continue;
        }
        data_.doc_sizes.emplace(row.rowid, std::move(*decoded));
        advance_next_rid(row.rowid);
      }
    }
  }

  // 4. Load %_data and %_idx, decode binary LSM segments, and materialize live inverted index.
  const auto* data_tbl = find_tbl(data_table_name_);
  const auto* idx_tbl = find_tbl(idx_table_name_);
  if (data_tbl == nullptr || !data_tbl->exists) {
    record_load_corrupt("missing " + data_table_name_);
    return {};
  }
  if (idx_tbl == nullptr || !idx_tbl->exists) {
    record_load_corrupt("missing " + idx_table_name_);
    return {};
  }

  std::map<std::int64_t, ByteView> data_map;
  for (const VirtualTableShadowRow& row : data_tbl->rows) {
    if (row.columns.empty() || row.columns[0].type() != SqlValueType::Blob ||
        !row.columns[0].blob_value().has_value()) {
      record_load_corrupt("non-blob block in %_data");
      return {};
    }
    data_map.emplace(row.rowid, *row.columns[0].blob_value());
  }

  // 4a. Averages record (id = 1).
  if (const auto avg_it = data_map.find(kFts5AveragesRowid); avg_it == data_map.end()) {
    record_integrity_err("missing averages record (id=1) in %_data");
  } else {
    auto avg_res = DecodeFts5AveragesRecord(avg_it->second, num_cols);
    if (!avg_res.has_value()) {
      record_integrity_err(std::string{avg_res.error().message()});
    } else {
      data_.total_docs = avg_res->total_rows;
      data_.col_token_totals = std::move(avg_res->col_token_totals);
    }
  }

  // 4b. Structure record (id = 10).
  const auto struct_it = data_map.find(kFts5StructureRowid);
  if (struct_it == data_map.end()) {
    record_load_corrupt("missing structure record (id=10) in %_data");
    return {};
  }
  auto struct_res = DecodeFts5StructureRecord(struct_it->second);
  if (!struct_res.has_value()) {
    data_.load_corruption_error = std::move(struct_res.error());
    return {};
  }
  data_.structure = std::move(*struct_res);

  // 4c. Group %_idx rows by segid.
  std::map<std::uint32_t, std::vector<Fts5IdxRow>> idx_by_seg;
  for (const VirtualTableShadowRow& row : idx_tbl->rows) {
    if (row.columns.size() < 3U || row.columns[0].type() != SqlValueType::Integer ||
        row.columns[1].type() != SqlValueType::Blob ||
        row.columns[2].type() != SqlValueType::Integer ||
        !row.columns[0].integer_value().has_value() || !row.columns[1].blob_value().has_value() ||
        !row.columns[2].integer_value().has_value()) {
      record_integrity_err("invalid row types in %_idx");
      continue;
    }
    const std::int64_t sid = *row.columns[0].integer_value();
    if (sid <= 0 || std::cmp_greater(sid, kFts5MaxSegid)) {
      record_integrity_err("segid out of range in %_idx");
      continue;
    }
    idx_by_seg[static_cast<std::uint32_t>(sid)].push_back(Fts5IdxRow{
        .segid = sid,
        .term = ByteBuffer::CopyOf(*row.columns[1].blob_value()),
        .pgno_val = *row.columns[2].integer_value(),
    });
  }

  // 4d. Decode every active segment from binary leaf pages and verify %_idx + DLIDX.
  std::map<std::uint32_t, Fts5SegmentDesc> active_seg_descs;
  std::vector<const Fts5SegmentPostings*> ordered_newest_to_oldest;
  for (const Fts5LevelDesc& lvl : data_.structure.levels) {
    for (const Fts5SegmentDesc& seg : std::views::reverse(lvl.segments)) {
      active_seg_descs.emplace(seg.segid, seg);
      auto dec = DecodeFts5Segment(seg, data_map, options_.detail);
      if (!dec.has_value()) {
        data_.load_corruption_error = std::move(dec.error());
        return {};
      }
      auto [seg_it, _inserted] = data_.segments.emplace(seg.segid, std::move(*dec));
      static_cast<void>(_inserted);
      ordered_newest_to_oldest.push_back(&seg_it->second);

      const auto idx_it = idx_by_seg.find(seg.segid);
      const std::span<const Fts5IdxRow> seg_idx_span =
          idx_it != idx_by_seg.end() ? std::span<const Fts5IdxRow>{idx_it->second}
                                     : std::span<const Fts5IdxRow>{};
      if (auto idx_ok = VerifyFts5SegmentIdxAndDlidx(seg, data_map, seg_idx_span);
          !idx_ok.has_value()) {
        record_integrity_err(std::string{idx_ok.error().message()});
      }
    }
  }

  // 4e. Detect stray/orphan pages in %_data or %_idx (reported by strict integrity-check).
  for (const auto& [rid, _bv] : data_map) {
    static_cast<void>(_bv);
    if (rid == kFts5AveragesRowid || rid == kFts5StructureRowid) {
      continue;
    }
    const std::uint32_t sid = Fts5SegidFromDataRowid(rid);
    const auto desc_it = active_seg_descs.find(sid);
    if (desc_it == active_seg_descs.end()) {
      data_.strict_orphan_error = Error::Create(
          ErrorCode::Corruption, "database disk image is malformed: orphan segment in %_data");
      break;
    }
    if (!Fts5IsDlidxDataRowid(rid)) {
      const bool is_drained = (desc_it->second.pgno_first == 0U && desc_it->second.pgno_last == 0U);
      const std::uint32_t pg = Fts5PgnoFromDataRowid(rid);
      if (!is_drained && (pg < desc_it->second.pgno_first || pg > desc_it->second.pgno_last)) {
        data_.strict_orphan_error = Error::Create(
            ErrorCode::Corruption, "database disk image is malformed: orphan leaf page in %_data");
        break;
      }
    }
  }
  if (!data_.strict_orphan_error.has_value()) {
    for (const auto& [sid, _rows] : idx_by_seg) {
      static_cast<void>(_rows);
      if (!active_seg_descs.contains(sid)) {
        data_.strict_orphan_error = Error::Create(
            ErrorCode::Corruption, "database disk image is malformed: orphan segid in %_idx");
        break;
      }
    }
  }

  // 4f. Merge decoded segments newest -> oldest and materialize live query index.
  auto merged_live = MergeFts5Segments(ordered_newest_to_oldest, /*drop_tombstones=*/true);
  if (!merged_live.has_value()) {
    return std::unexpected(std::move(merged_live.error()));
  }
  for (const auto& [_term, entries] : *merged_live) {
    static_cast<void>(_term);
    if (!entries.empty()) {
      advance_next_rid(entries.back().rowid);
    }
  }
  auto live_idx = MaterializeMainInvertedIndex(*merged_live, options_.detail);
  if (!live_idx.has_value()) {
    return std::unexpected(std::move(live_idx.error()));
  }
  data_.index = std::move(*live_idx);
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Fts5Table::RefreshExternalContent(bool exists, std::span<const VirtualTableShadowRow> rows,
                                         std::optional<Error> error) try {
  if (options_.content_mode != Fts5ContentMode::External) {
    return {};
  }
  const std::size_t num_cols = col_names_.size();
  std::map<std::int64_t, Fts5StoredDoc> next_docs;
  std::int64_t next_next_rowid = data_.next_rowid;
  if (exists && !error.has_value()) {
    for (const VirtualTableShadowRow& row : rows) {
      Fts5StoredDoc doc{};
      doc.values.resize(num_cols);
      doc.tokens.resize(num_cols);
      for (std::size_t c = 0U; c < num_cols; ++c) {
        if (c < row.columns.size()) {
          doc.values[c] = row.columns[c].Clone();
        }
        const std::string text = SqlValueToFts5Text(doc.values[c]);
        auto toks = TokenizeFts5Text(tokenizer_, text);
        if (!unindexed_[c]) {
          doc.total_tokens += static_cast<std::uint32_t>(toks.size());
        }
        doc.tokens[c] = std::move(toks);
      }
      next_docs.insert_or_assign(row.rowid, std::move(doc));
      if (row.rowid >= next_next_rowid && row.rowid < (std::numeric_limits<std::int64_t>::max)()) {
        next_next_rowid = row.rowid + 1;
      }
    }
  }
  if (in_transaction_) {
    auto old_docs_box = std::make_unique<std::map<std::int64_t, Fts5StoredDoc>>();
    undo_log_.reserve(undo_log_.size() + 1U);
    ExternalContentUndo rec{};
    rec.old_docs = std::move(old_docs_box);
    rec.old_docs->swap(data_.docs);
    rec.old_next_rowid = data_.next_rowid;
    rec.old_exists = data_.external_content_exists;
    rec.old_error = std::move(data_.external_content_error);
    undo_log_.emplace_back(std::move(rec));
  }
  data_.external_content_exists = exists;
  data_.external_content_error = std::move(error);
  data_.docs.swap(next_docs);
  data_.next_rowid = next_next_rowid;
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Fts5Table::Sync() try {
  if (data_.pending_delta.empty() && !data_.averages_dirty) {
    return {};
  }
  if (data_.load_corruption_error.has_value()) {
    return std::unexpected(*data_.load_corruption_error);
  }
  return FlushPendingToLevel0(/*run_auto_merge=*/true);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

void Fts5Table::EmitEncodedSegmentOps(Fts5EncodedSegment&& enc) {
  for (auto& [rid, buf] : enc.data_rows) {
    std::vector<SqlValue> cols;
    cols.push_back(SqlValue::Blob(std::move(buf)));
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = data_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::Upsert,
        .rowid = rid,
        .columns = std::move(cols),
    });
  }
  for (Fts5IdxRow& idx_row : enc.idx_rows) {
    std::vector<SqlValue> cols;
    cols.reserve(3U);
    cols.push_back(SqlValue::Integer(idx_row.segid));
    cols.push_back(SqlValue::Blob(std::move(idx_row.term)));
    cols.push_back(SqlValue::Integer(idx_row.pgno_val));
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = idx_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::Upsert,
        .rowid = 0,
        .columns = std::move(cols),
    });
  }
}

void Fts5Table::EmitDeleteSegmentOps(std::uint32_t segid) {
  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = data_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::DeleteKeyRange,
      .rowid = Fts5SegmentMinRowid(segid),
      .end_rowid = Fts5SegmentMaxRowid(segid),
      .columns = {},
  });
  std::vector<SqlValue> key_prefix;
  key_prefix.push_back(SqlValue::Integer(static_cast<std::int64_t>(segid)));
  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = idx_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::DeleteKeyRange,
      .rowid = 0,
      .columns = std::move(key_prefix),
  });
}

Status Fts5Table::EmitStructureAndAveragesOps(bool emit_structure, bool emit_averages,
                                              bool record_undo) {
  if (emit_averages) {
    auto avg_buf = EncodeFts5AveragesRecord(data_.total_docs, data_.col_token_totals);
    if (!avg_buf.has_value()) {
      return std::unexpected(std::move(avg_buf.error()));
    }
    std::vector<SqlValue> avg_cols;
    avg_cols.push_back(SqlValue::Blob(std::move(*avg_buf)));
    if (record_undo && in_transaction_ && data_.averages_dirty) {
      undo_log_.emplace_back(AveragesDirtyUndo{.old_averages_dirty = true});
    }
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = data_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::Upsert,
        .rowid = kFts5AveragesRowid,
        .columns = std::move(avg_cols),
    });
    data_.averages_dirty = false;
  }
  if (emit_structure) {
    auto struct_buf = EncodeFts5StructureRecord(data_.structure);
    if (!struct_buf.has_value()) {
      return std::unexpected(std::move(struct_buf.error()));
    }
    std::vector<SqlValue> struct_cols;
    struct_cols.push_back(SqlValue::Blob(std::move(*struct_buf)));
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = data_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::Upsert,
        .rowid = kFts5StructureRowid,
        .columns = std::move(struct_cols),
    });
  }
  return {};
}

void Fts5Table::TrimEmptyStructureLevels() noexcept {
  if (data_.structure.TotalSegmentCount() == 0U) {
    data_.structure.levels.clear();
    return;
  }
  while (!data_.structure.levels.empty() && data_.structure.levels.back().segments.empty()) {
    data_.structure.levels.pop_back();
  }
}

Status Fts5Table::MergeLevelIntoNext(std::size_t lvl_idx, bool record_undo) {
  if (lvl_idx >= data_.structure.levels.size() ||
      data_.structure.levels[lvl_idx].segments.empty()) {
    return {};
  }
  const Fts5LevelDesc& src_lvl_ro = data_.structure.levels[lvl_idx];
  std::vector<std::uint32_t> consumed_segids;
  std::vector<const Fts5SegmentPostings*> inputs;
  inputs.reserve(src_lvl_ro.segments.size() + 1U);

  for (const Fts5SegmentDesc& seg : std::views::reverse(src_lvl_ro.segments)) {
    consumed_segids.push_back(seg.segid);
    const auto seg_it = data_.segments.find(seg.segid);
    if (seg_it != data_.segments.end()) {
      inputs.push_back(&seg_it->second);
    }
  }
  const bool absorb_partial_output = src_lvl_ro.n_merge > 0U &&
                                     lvl_idx + 1U < data_.structure.levels.size() &&
                                     !data_.structure.levels[lvl_idx + 1U].segments.empty();
  if (absorb_partial_output) {
    const std::uint32_t partial_id = data_.structure.levels[lvl_idx + 1U].segments.back().segid;
    consumed_segids.push_back(partial_id);
    const auto seg_it = data_.segments.find(partial_id);
    if (seg_it != data_.segments.end()) {
      inputs.push_back(&seg_it->second);
    }
  }

  bool has_older_segments = false;
  for (std::size_t l = lvl_idx + 1U; l < data_.structure.levels.size(); ++l) {
    const std::size_t remaining = data_.structure.levels[l].segments.size() -
                                  ((l == lvl_idx + 1U && absorb_partial_output) ? 1U : 0U);
    if (remaining > 0U) {
      has_older_segments = true;
      break;
    }
  }
  auto merged = MergeFts5Segments(inputs, /*drop_tombstones=*/!has_older_segments);
  if (!merged.has_value()) {
    return std::unexpected(std::move(merged.error()));
  }

  std::optional<Fts5EncodedSegment> encoded;
  if (!merged->empty()) {
    std::optional<std::uint32_t> new_segid = AllocateFts5SegmentId(data_.structure);
    if (!new_segid.has_value() && !consumed_segids.empty()) {
      new_segid = *std::ranges::min_element(consumed_segids);
    }
    if (!new_segid.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Full, "fts5 segment id space exhausted"));
    }
    auto enc = EncodeFts5Segment(*new_segid, *merged, options_.detail, data_.config.pgsz);
    if (!enc.has_value()) {
      return std::unexpected(std::move(enc.error()));
    }
    encoded = std::move(*enc);
  }

  const bool has_new_segment = encoded.has_value() && !encoded->data_rows.empty();
  SegmentMergeUndo* merge_undo = nullptr;
  if (record_undo && in_transaction_) {
    SegmentMergeUndo rec{};
    rec.old_structure = data_.structure;
    rec.old_averages_dirty = data_.averages_dirty;
    rec.removed_segments.reserve(consumed_segids.size());
    undo_log_.emplace_back(std::move(rec));
    merge_undo = &std::get<SegmentMergeUndo>(undo_log_.back());
  }

  // Pre-allocate destination containers before any destructive mutation so the commit step is
  // exception-free (if allocation fails here, merge_undo cleanly restores old_structure).
  if (has_new_segment) {
    if (data_.structure.levels.size() <= lvl_idx + 1U) {
      data_.structure.levels.resize(lvl_idx + 2U);
    }
    data_.structure.levels[lvl_idx + 1U].segments.reserve(
        data_.structure.levels[lvl_idx + 1U].segments.size() + 1U);
  }

  if (absorb_partial_output) {
    data_.structure.levels[lvl_idx + 1U].segments.pop_back();
  }
  data_.structure.levels[lvl_idx].n_merge = 0U;
  data_.structure.levels[lvl_idx].segments.clear();
  for (const std::uint32_t old_id : consumed_segids) {
    if (merge_undo != nullptr) {
      auto node = data_.segments.extract(old_id);
      if (!node.empty()) {
        merge_undo->removed_segments.push_back(std::move(node));
      }
    } else {
      data_.segments.erase(old_id);
    }
  }

  if (has_new_segment) {
    auto [seg_it, _inserted] = data_.segments.try_emplace(encoded->segid);
    static_cast<void>(_inserted);
    seg_it->second.swap(*merged);
    if (merge_undo != nullptr) {
      merge_undo->added_segid = encoded->segid;
    }
    data_.structure.levels[lvl_idx + 1U].segments.push_back(Fts5SegmentDesc{
        .segid = encoded->segid,
        .pgno_first = encoded->pgno_first,
        .pgno_last = encoded->pgno_last,
    });
  }
  TrimEmptyStructureLevels();

  for (const std::uint32_t old_id : consumed_segids) {
    EmitDeleteSegmentOps(old_id);
  }
  if (has_new_segment) {
    EmitEncodedSegmentOps(std::move(*encoded));
  }
  return {};
}

Status Fts5Table::MaybeRunAutoOrCrisisMerge(bool record_undo) {
  const std::uint32_t effective_crisis =
      (data_.config.crisismerge == 0U) ? kFts5DefaultCrisismerge
                                       : std::max<std::uint32_t>(data_.config.crisismerge, 2U);
  for (std::size_t lvl = 0U; lvl < data_.structure.levels.size(); ++lvl) {
    const std::size_t n_seg = data_.structure.levels[lvl].segments.size();
    const bool hit_crisis = n_seg >= effective_crisis;
    const bool hit_auto = data_.config.automerge > 0U && n_seg >= data_.config.automerge;
    if (hit_crisis || hit_auto) {
      if (auto st = MergeLevelIntoNext(lvl, record_undo); !st.has_value()) {
        return st;
      }
    }
  }
  return {};
}

Status Fts5Table::FlushPendingToLevel0(bool run_auto_merge, bool record_undo) {
  if (data_.pending_delta.empty()) {
    if (data_.averages_dirty) {
      return EmitStructureAndAveragesOps(/*emit_structure=*/false, /*emit_averages=*/true,
                                         record_undo);
    }
    return {};
  }

  const auto segid_opt = AllocateFts5SegmentId(data_.structure);
  if (!segid_opt.has_value()) {
    // All segment IDs are occupied; compact all existing segments + pending_delta in one pass.
    return RunOptimizeCommand(record_undo);
  }

  auto enc = EncodeFts5Segment(*segid_opt, data_.pending_delta, options_.detail, data_.config.pgsz);
  if (!enc.has_value()) {
    return std::unexpected(std::move(enc.error()));
  }
  if (enc->data_rows.empty()) {
    if (record_undo && in_transaction_) {
      auto moved_delta = std::make_unique<Fts5SegmentPostings>();
      FlushPendingUndo rec{};
      rec.old_structure = data_.structure;
      rec.old_averages_dirty = data_.averages_dirty;
      rec.moved_pending_delta = std::move(moved_delta);
      undo_log_.reserve(undo_log_.size() + 1U);
      rec.moved_pending_delta->swap(data_.pending_delta);
      undo_log_.emplace_back(std::move(rec));
    } else {
      data_.pending_delta.clear();
    }
    if (data_.averages_dirty) {
      return EmitStructureAndAveragesOps(/*emit_structure=*/false, /*emit_averages=*/true,
                                         record_undo);
    }
    return {};
  }

  FlushPendingUndo* flush_undo = nullptr;
  if (record_undo && in_transaction_) {
    FlushPendingUndo rec{};
    rec.old_structure = data_.structure;
    rec.old_averages_dirty = data_.averages_dirty;
    undo_log_.emplace_back(std::move(rec));
    flush_undo = &std::get<FlushPendingUndo>(undo_log_.back());
  }

  if (data_.structure.levels.empty()) {
    data_.structure.levels.emplace_back();
  }
  data_.structure.levels[0].segments.reserve(data_.structure.levels[0].segments.size() + 1U);
  auto [seg_it, _inserted] = data_.segments.try_emplace(enc->segid);
  static_cast<void>(_inserted);
  seg_it->second.swap(data_.pending_delta);
  if (flush_undo != nullptr) {
    flush_undo->added_segid = enc->segid;
  }
  data_.structure.levels[0].segments.push_back(Fts5SegmentDesc{
      .segid = enc->segid,
      .pgno_first = enc->pgno_first,
      .pgno_last = enc->pgno_last,
  });
  data_.structure.write_counter += (enc->pgno_last - enc->pgno_first + 1U);
  EmitEncodedSegmentOps(std::move(*enc));

  if (run_auto_merge) {
    if (auto st = MaybeRunAutoOrCrisisMerge(record_undo); !st.has_value()) {
      return st;
    }
  }
  return EmitStructureAndAveragesOps(/*emit_structure=*/true, /*emit_averages=*/true, record_undo);
}

Status Fts5Table::RunOptimizeCommand(bool record_undo) {
  const bool has_pending = !data_.pending_delta.empty();
  if (!has_pending && data_.structure.TotalSegmentCount() == 0U) {
    if (!data_.structure.levels.empty()) {
      if (record_undo && in_transaction_) {
        OptimizeUndo rec{};
        rec.old_structure = data_.structure;
        rec.old_averages_dirty = data_.averages_dirty;
        rec.old_persisted_integrity_error = data_.persisted_integrity_error;
        rec.old_strict_orphan_error = data_.strict_orphan_error;
        undo_log_.emplace_back(std::move(rec));
      }
      data_.structure.levels.clear();
    }
    return EmitStructureAndAveragesOps(/*emit_structure=*/true,
                                       /*emit_averages=*/data_.averages_dirty, record_undo);
  }

  std::vector<std::uint32_t> old_segids;
  std::vector<const Fts5SegmentPostings*> inputs;
  if (has_pending) {
    inputs.push_back(&data_.pending_delta);
  }
  for (const Fts5LevelDesc& lvl : data_.structure.levels) {
    for (const Fts5SegmentDesc& seg : std::views::reverse(lvl.segments)) {
      old_segids.push_back(seg.segid);
      const auto seg_it = data_.segments.find(seg.segid);
      if (seg_it != data_.segments.end()) {
        inputs.push_back(&seg_it->second);
      }
    }
  }

  auto merged = MergeFts5Segments(inputs, /*drop_tombstones=*/true);
  if (!merged.has_value()) {
    return std::unexpected(std::move(merged.error()));
  }

  const std::size_t target_level =
      data_.structure.levels.size() > 1U ? (data_.structure.levels.size() - 1U) : 1U;
  std::optional<Fts5EncodedSegment> encoded;
  if (!merged->empty()) {
    const std::uint32_t new_segid = AllocateFts5SegmentId(data_.structure).value_or(1U);
    auto enc = EncodeFts5Segment(new_segid, *merged, options_.detail, data_.config.pgsz);
    if (!enc.has_value()) {
      return std::unexpected(std::move(enc.error()));
    }
    encoded = std::move(*enc);
  }

  const bool has_new_segment = encoded.has_value() && !encoded->data_rows.empty();
  std::vector<Fts5LevelDesc> next_levels;
  std::map<std::uint32_t, Fts5SegmentPostings> next_segments;
  if (has_new_segment) {
    next_levels.resize(target_level + 1U);
    next_levels[target_level].segments.push_back(Fts5SegmentDesc{
        .segid = encoded->segid,
        .pgno_first = encoded->pgno_first,
        .pgno_last = encoded->pgno_last,
    });
    auto [seg_it, _inserted] = next_segments.try_emplace(encoded->segid);
    static_cast<void>(_inserted);
    seg_it->second.swap(*merged);
  }

  if (record_undo && in_transaction_) {
    auto old_pending_box = std::make_unique<Fts5SegmentPostings>();
    auto old_segments_box = std::make_unique<std::map<std::uint32_t, Fts5SegmentPostings>>();
    OptimizeUndo rec{};
    rec.old_structure = data_.structure;
    rec.old_averages_dirty = data_.averages_dirty;
    rec.old_persisted_integrity_error = data_.persisted_integrity_error;
    rec.old_strict_orphan_error = data_.strict_orphan_error;
    rec.old_pending_delta = std::move(old_pending_box);
    rec.old_segments = std::move(old_segments_box);
    undo_log_.reserve(undo_log_.size() + 1U);
    rec.old_pending_delta->swap(data_.pending_delta);
    rec.old_segments->swap(data_.segments);
    undo_log_.emplace_back(std::move(rec));
  } else {
    data_.pending_delta.clear();
    data_.segments.clear();
  }

  // Exception-free commit of the compacted LSM state.
  data_.segments.swap(next_segments);
  data_.structure.levels.swap(next_levels);
  if (has_pending && has_new_segment) {
    data_.structure.write_counter += (encoded->pgno_last - encoded->pgno_first + 1U);
  }
  data_.persisted_integrity_error.reset();
  data_.strict_orphan_error.reset();

  for (const std::uint32_t old_id : old_segids) {
    EmitDeleteSegmentOps(old_id);
  }
  if (has_new_segment) {
    EmitEncodedSegmentOps(std::move(*encoded));
  }
  return EmitStructureAndAveragesOps(/*emit_structure=*/true,
                                     /*emit_averages=*/data_.averages_dirty,
                                     /*record_undo=*/false);
}

Status Fts5Table::RunMergeCommand(std::int64_t n_pages) {
  if (!data_.pending_delta.empty()) {
    if (auto fl = FlushPendingToLevel0(/*run_auto_merge=*/false); !fl.has_value()) {
      return fl;
    }
  }
  if (n_pages == 0) {
    return {};
  }
  if (n_pages < 0) {
    if (data_.structure.TotalSegmentCount() >= 2U) {
      return RunOptimizeCommand();
    }
    return {};
  }
  bool merged_any = false;
  const std::uint32_t min_merge = std::max<std::uint32_t>(data_.config.usermerge, 2U);
  std::int64_t budget = n_pages;
  for (std::size_t lvl = 0U; lvl < data_.structure.levels.size() && budget > 0; ++lvl) {
    if (data_.structure.levels[lvl].segments.size() >= min_merge) {
      std::int64_t lvl_pages = 0;
      for (const Fts5SegmentDesc& seg : data_.structure.levels[lvl].segments) {
        lvl_pages += static_cast<std::int64_t>(seg.pgno_last - seg.pgno_first + 1U);
      }
      if (auto st = MergeLevelIntoNext(lvl); !st.has_value()) {
        return st;
      }
      merged_any = true;
      budget -= std::max<std::int64_t>(1, lvl_pages);
    }
  }
  if (merged_any) {
    return EmitStructureAndAveragesOps(/*emit_structure=*/true,
                                       /*emit_averages=*/data_.averages_dirty);
  }
  return {};
}

Status Fts5Table::RunRebuildCommand() {
  if (options_.content_mode == Fts5ContentMode::Contentless) {
    return std::unexpected(Error::Create(
        ErrorCode::Generic, "'rebuild' may not be used with a contentless fts5 table"));
  }
  if (options_.content_mode == Fts5ContentMode::External) {
    if (data_.external_content_error.has_value()) {
      return std::unexpected(*data_.external_content_error);
    }
    if (!data_.external_content_exists) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "no such table: main." + options_.external_content_table));
    }
  }

  const std::size_t num_cols = col_names_.size();
  std::vector<std::uint64_t> zero_totals(num_cols, 0U);
  TableResetUndo* reset_undo = nullptr;
  if (in_transaction_) {
    auto old_index_box = std::make_unique<Fts5InvertedIndex>();
    auto old_doc_sizes_box = std::make_unique<std::map<std::int64_t, std::vector<std::uint32_t>>>();
    auto old_segments_box = std::make_unique<std::map<std::uint32_t, Fts5SegmentPostings>>();
    auto old_pending_box = std::make_unique<Fts5SegmentPostings>();
    TableResetUndo rec{};
    rec.old_structure = data_.structure;
    rec.old_total_docs = data_.total_docs;
    rec.old_averages_dirty = data_.averages_dirty;
    rec.old_load_corruption_error = data_.load_corruption_error;
    rec.old_persisted_integrity_error = data_.persisted_integrity_error;
    rec.old_strict_orphan_error = data_.strict_orphan_error;
    rec.old_index = std::move(old_index_box);
    rec.old_doc_sizes = std::move(old_doc_sizes_box);
    rec.old_segments = std::move(old_segments_box);
    rec.old_pending_delta = std::move(old_pending_box);
    rec.old_doc_tokens.reserve(data_.docs.size());
    undo_log_.reserve(undo_log_.size() + 1U);
    rec.old_col_token_totals = std::move(data_.col_token_totals);
    rec.old_index->swap(data_.index);
    rec.old_doc_sizes->swap(data_.doc_sizes);
    rec.old_segments->swap(data_.segments);
    rec.old_pending_delta->swap(data_.pending_delta);
    undo_log_.emplace_back(std::move(rec));
    reset_undo = &std::get<TableResetUndo>(undo_log_.back());
  } else {
    data_.index.clear();
    data_.doc_sizes.clear();
    data_.segments.clear();
    data_.pending_delta.clear();
  }
  data_.load_corruption_error.reset();
  data_.persisted_integrity_error.reset();
  data_.strict_orphan_error.reset();
  data_.total_docs = 0U;
  data_.col_token_totals = std::move(zero_totals);
  data_.structure.levels.clear();
  data_.structure.write_counter = 0U;

  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = data_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::DeleteAll,
      .rowid = 0,
      .columns = {},
  });
  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = idx_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::DeleteAll,
      .rowid = 0,
      .columns = {},
  });
  if (options_.columnsize) {
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = docsize_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::DeleteAll,
        .rowid = 0,
        .columns = {},
    });
  }

  Fts5SegmentPostings all_postings;
  for (auto& [rid, doc] : data_.docs) {
    std::vector<std::vector<Fts5Token>> new_tokens(num_cols);
    std::vector<std::uint32_t> col_counts(num_cols, 0U);
    std::uint32_t new_total_tokens = 0U;
    for (std::size_t c = 0U; c < num_cols; ++c) {
      const std::string text = SqlValueToFts5Text(doc.values[c]);
      auto toks = TokenizeFts5Text(tokenizer_, text);
      if (!unindexed_[c]) {
        const auto cnt = static_cast<std::uint32_t>(toks.size());
        col_counts[c] = cnt;
        new_total_tokens += cnt;
      }
      new_tokens[c] = std::move(toks);
    }
    if (reset_undo != nullptr) {
      reset_undo->old_doc_tokens.push_back(SavedDocTokens{
          .rowid = rid,
          .old_tokens = std::move(doc.tokens),
          .old_total_tokens = doc.total_tokens,
      });
    }
    doc.tokens = std::move(new_tokens);
    doc.total_tokens = new_total_tokens;
    for (std::size_t c = 0U; c < num_cols; ++c) {
      if (!unindexed_[c]) {
        data_.col_token_totals[c] += col_counts[c];
      }
    }
    ++data_.total_docs;
    AddTokensToLiveIndex(rid, doc.tokens);
    AddDocumentTokensToSegmentPostings(rid, doc.tokens, unindexed_, options_.detail,
                                       options_.prefix_lengths, all_postings);
    if (options_.columnsize) {
      data_.doc_sizes.emplace(rid, col_counts);
      auto sz_buf = EncodeFts5DocsizeRecord(col_counts);
      if (!sz_buf.has_value()) {
        return std::unexpected(std::move(sz_buf.error()));
      }
      std::vector<SqlValue> sz_cols;
      sz_cols.push_back(SqlValue::Blob(std::move(*sz_buf)));
      shadow_ops_.push_back(VirtualTableShadowWriteOp{
          .target_table = docsize_table_name_,
          .kind = VirtualTableShadowWriteOp::Kind::Upsert,
          .rowid = rid,
          .columns = std::move(sz_cols),
      });
    }
  }

  if (!all_postings.empty()) {
    auto enc = EncodeFts5Segment(1U, all_postings, options_.detail, data_.config.pgsz);
    if (!enc.has_value()) {
      return std::unexpected(std::move(enc.error()));
    }
    if (!enc->data_rows.empty()) {
      data_.structure.levels.emplace_back();
      data_.structure.levels[0].segments.push_back(Fts5SegmentDesc{
          .segid = 1U,
          .pgno_first = enc->pgno_first,
          .pgno_last = enc->pgno_last,
      });
      data_.structure.write_counter = enc->pgno_last - enc->pgno_first + 1U;
      auto [seg_it, _inserted] = data_.segments.try_emplace(1U);
      static_cast<void>(_inserted);
      seg_it->second.swap(all_postings);
      EmitEncodedSegmentOps(std::move(*enc));
    }
  }
  return EmitStructureAndAveragesOps(/*emit_structure=*/true, /*emit_averages=*/true,
                                     /*record_undo=*/false);
}

Status Fts5Table::RunDeleteAllCommand() {
  if (options_.content_mode == Fts5ContentMode::Internal) {
    return std::unexpected(Error::Create(
        ErrorCode::Generic,
        "'delete-all' may only be used with a contentless or external content fts5 table"));
  }
  std::vector<std::uint64_t> zero_totals(col_names_.size(), 0U);
  if (in_transaction_) {
    auto old_index_box = std::make_unique<Fts5InvertedIndex>();
    auto old_doc_sizes_box = std::make_unique<std::map<std::int64_t, std::vector<std::uint32_t>>>();
    auto old_segments_box = std::make_unique<std::map<std::uint32_t, Fts5SegmentPostings>>();
    auto old_pending_box = std::make_unique<Fts5SegmentPostings>();
    TableResetUndo rec{};
    rec.old_structure = data_.structure;
    rec.old_total_docs = data_.total_docs;
    rec.old_averages_dirty = data_.averages_dirty;
    rec.old_load_corruption_error = data_.load_corruption_error;
    rec.old_persisted_integrity_error = data_.persisted_integrity_error;
    rec.old_strict_orphan_error = data_.strict_orphan_error;
    rec.old_index = std::move(old_index_box);
    rec.old_doc_sizes = std::move(old_doc_sizes_box);
    rec.old_segments = std::move(old_segments_box);
    rec.old_pending_delta = std::move(old_pending_box);
    undo_log_.reserve(undo_log_.size() + 1U);
    rec.old_col_token_totals = std::move(data_.col_token_totals);
    rec.old_index->swap(data_.index);
    rec.old_doc_sizes->swap(data_.doc_sizes);
    rec.old_segments->swap(data_.segments);
    rec.old_pending_delta->swap(data_.pending_delta);
    undo_log_.emplace_back(std::move(rec));
  } else {
    data_.index.clear();
    data_.doc_sizes.clear();
    data_.segments.clear();
    data_.pending_delta.clear();
  }
  data_.load_corruption_error.reset();
  data_.persisted_integrity_error.reset();
  data_.strict_orphan_error.reset();
  data_.total_docs = 0U;
  data_.col_token_totals = std::move(zero_totals);
  data_.structure.levels.clear();
  data_.structure.write_counter = 0U;

  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = data_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::DeleteAll,
      .rowid = 0,
      .columns = {},
  });
  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = idx_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::DeleteAll,
      .rowid = 0,
      .columns = {},
  });
  if (options_.columnsize) {
    shadow_ops_.push_back(VirtualTableShadowWriteOp{
        .target_table = docsize_table_name_,
        .kind = VirtualTableShadowWriteOp::Kind::DeleteAll,
        .rowid = 0,
        .columns = {},
    });
  }
  return EmitStructureAndAveragesOps(/*emit_structure=*/true, /*emit_averages=*/true,
                                     /*record_undo=*/false);
}

Status Fts5Table::RunConfigCommand(std::string_view key, const SqlValue& val) {
  Fts5ConfigState next_config = data_.config;
  SqlValue persisted_val{};
  std::string canonical_key;
  if (EqualAsciiCaseInsensitive(key, "pgsz")) {
    const auto iv = TryExtractFts5ConfigInt(val);
    if (!iv.has_value() || std::cmp_less(*iv, kFts5MinPgsz) ||
        std::cmp_greater(*iv, kFts5MaxPgsz)) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.pgsz = static_cast<std::uint32_t>(*iv);
    canonical_key = "pgsz";
    persisted_val = SqlValue::Integer(*iv);
  } else if (EqualAsciiCaseInsensitive(key, "automerge")) {
    const auto iv = TryExtractFts5ConfigInt(val);
    if (!iv.has_value() || *iv < 0 || *iv > 64) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.automerge = static_cast<std::uint32_t>(*iv);
    canonical_key = "automerge";
    persisted_val = SqlValue::Integer(*iv);
  } else if (EqualAsciiCaseInsensitive(key, "crisismerge")) {
    const auto iv = TryExtractFts5ConfigInt(val);
    if (!iv.has_value() || *iv < 0) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.crisismerge = static_cast<std::uint32_t>(
        std::min<std::int64_t>(*iv, (std::numeric_limits<std::uint32_t>::max)()));
    canonical_key = "crisismerge";
    persisted_val = SqlValue::Integer(*iv);
  } else if (EqualAsciiCaseInsensitive(key, "usermerge")) {
    const auto iv = TryExtractFts5ConfigInt(val);
    if (!iv.has_value() || *iv < 2 || *iv > 16) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.usermerge = static_cast<std::uint32_t>(*iv);
    canonical_key = "usermerge";
    persisted_val = SqlValue::Integer(*iv);
  } else if (EqualAsciiCaseInsensitive(key, "deletemerge")) {
    const auto iv = TryExtractFts5ConfigInt(val);
    if (!iv.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.deletemerge = static_cast<std::int32_t>(
        std::clamp<std::int64_t>(*iv, (std::numeric_limits<std::int32_t>::min)(),
                                 (std::numeric_limits<std::int32_t>::max)()));
    canonical_key = "deletemerge";
    persisted_val = SqlValue::Integer(*iv);
  } else if (EqualAsciiCaseInsensitive(key, "secure-delete")) {
    const auto iv = TryExtractFts5ConfigInt(val);
    if (!iv.has_value() || *iv < 0) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.secure_delete = static_cast<std::uint32_t>(
        std::min<std::int64_t>(*iv, (std::numeric_limits<std::uint32_t>::max)()));
    canonical_key = "secure-delete";
    persisted_val = SqlValue::Integer(*iv);
  } else if (EqualAsciiCaseInsensitive(key, "rank")) {
    const std::string expr = SqlValueToFts5Text(val);
    if (expr.empty()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
    }
    next_config.rank_expr = expr;
    canonical_key = "rank";
    persisted_val = SqlValue::Text(expr);
  } else {
    return std::unexpected(Error::Create(ErrorCode::Generic, "SQL logic error"));
  }

  if (in_transaction_) {
    undo_log_.reserve(undo_log_.size() + 1U);
    undo_log_.emplace_back(ConfigUndo{
        .old_config = std::move(data_.config),
        .old_cookie = data_.structure.cookie,
    });
  }
  data_.config = std::move(next_config);
  ++data_.structure.cookie;

  std::vector<SqlValue> cfg_cols;
  cfg_cols.reserve(2U);
  cfg_cols.push_back(SqlValue::Text(std::move(canonical_key)));
  cfg_cols.push_back(std::move(persisted_val));
  shadow_ops_.push_back(VirtualTableShadowWriteOp{
      .target_table = config_table_name_,
      .kind = VirtualTableShadowWriteOp::Kind::Upsert,
      .rowid = 0,
      .columns = std::move(cfg_cols),
  });
  return EmitStructureAndAveragesOps(/*emit_structure=*/true, /*emit_averages=*/false);
}

Status Fts5Table::RunIntegrityCheckCommand(bool strict_check) {
  if (data_.load_corruption_error.has_value()) {
    return std::unexpected(*data_.load_corruption_error);
  }
  if (data_.persisted_integrity_error.has_value()) {
    return std::unexpected(*data_.persisted_integrity_error);
  }
  if (strict_check && data_.strict_orphan_error.has_value()) {
    return std::unexpected(*data_.strict_orphan_error);
  }
  if (!data_.pending_delta.empty() || data_.averages_dirty) {
    if (auto fl = FlushPendingToLevel0(/*run_auto_merge=*/true); !fl.has_value()) {
      return fl;
    }
  }
  if (data_.config.version != kFts5FormatVersion) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
  }

  std::vector<const Fts5SegmentPostings*> inputs;
  for (const Fts5LevelDesc& lvl : data_.structure.levels) {
    for (const Fts5SegmentDesc& seg : std::views::reverse(lvl.segments)) {
      const auto seg_it = data_.segments.find(seg.segid);
      if (seg_it == data_.segments.end()) {
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
      }
      inputs.push_back(&seg_it->second);
    }
  }
  auto merged = MergeFts5Segments(inputs, /*drop_tombstones=*/true);
  if (!merged.has_value()) {
    return std::unexpected(std::move(merged.error()));
  }

  const std::size_t num_cols = col_names_.size();
  if (options_.content_mode == Fts5ContentMode::Contentless) {
    if (options_.columnsize) {
      if (data_.total_docs != data_.doc_sizes.size()) {
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
      }
      std::vector<std::uint64_t> expected_totals(num_cols, 0U);
      for (const auto& [_rid, sz] : data_.doc_sizes) {
        static_cast<void>(_rid);
        if (sz.size() != num_cols) {
          return std::unexpected(
              Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
        }
        for (std::size_t c = 0U; c < num_cols; ++c) {
          expected_totals[c] += sz[c];
        }
      }
      if (expected_totals != data_.col_token_totals) {
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
      }
      for (const auto& [_term, entries] : *merged) {
        static_cast<void>(_term);
        for (const Fts5DocPosEntry& e : entries) {
          if (!data_.doc_sizes.contains(e.rowid)) {
            return std::unexpected(
                Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
          }
        }
      }
    }
    return {};
  }

  if (options_.content_mode == Fts5ContentMode::External) {
    if (data_.external_content_error.has_value()) {
      return std::unexpected(*data_.external_content_error);
    }
    if (!data_.external_content_exists) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "no such table: main." + options_.external_content_table));
    }
  }

  if (data_.total_docs != data_.docs.size()) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
  }
  if (options_.columnsize && data_.doc_sizes.size() != data_.docs.size()) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
  }
  std::vector<std::uint64_t> expected_totals(num_cols, 0U);
  Fts5SegmentPostings expected_postings;
  for (const auto& [rid, doc] : data_.docs) {
    std::vector<std::uint32_t> expected_doc_sz(num_cols, 0U);
    for (std::size_t c = 0U; c < num_cols; ++c) {
      if (!unindexed_[c]) {
        const auto cnt = static_cast<std::uint32_t>(doc.tokens[c].size());
        expected_doc_sz[c] = cnt;
        expected_totals[c] += cnt;
      }
    }
    if (options_.columnsize) {
      const auto ds_it = data_.doc_sizes.find(rid);
      if (ds_it == data_.doc_sizes.end() || ds_it->second != expected_doc_sz) {
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
      }
    }
    AddDocumentTokensToSegmentPostings(rid, doc.tokens, unindexed_, options_.detail,
                                       options_.prefix_lengths, expected_postings);
  }
  if (expected_totals != data_.col_token_totals) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
  }
  if (merged->size() != expected_postings.size()) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
  }
  for (auto it_a = merged->cbegin(), it_b = expected_postings.cbegin(); it_a != merged->cend();
       ++it_a, ++it_b) {
    if (it_a->first != it_b->first || it_a->second.size() != it_b->second.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
    }
    for (std::size_t i = 0U; i < it_a->second.size(); ++i) {
      const Fts5DocPosEntry& a = it_a->second[i];
      const Fts5DocPosEntry& b = it_b->second[i];
      if (a.rowid != b.rowid || a.has_payload != b.has_payload || a.positions != b.positions) {
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "database disk image is malformed"));
      }
    }
  }
  return {};
}

}  // namespace modern_sqlite::fts5_detail
