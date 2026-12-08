#include "write_session_without_rowid.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/storage/btree/writer.hpp"

namespace modern_sqlite::session_detail {
namespace {

[[nodiscard]] Error WithoutRowIdError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] std::string QuoteSqlIdent(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 2U);
  out.push_back('"');
  for (const char ch : name) {
    if (ch == '"') {
      out.push_back('"');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] SqlValue PrepareStoredColumnValue(const CatalogColumn& col, const SqlValue& value) {
  if (col.affinity == TypeAffinity::Real) {
    SqlValue out = value.Clone();
    if (out.type() == SqlValueType::Real && !std::isfinite(out.real_value().value_or(0.0))) {
      return out;
    }
    out = ApplyAffinity(std::move(out), TypeAffinity::Numeric);
    if (out.type() == SqlValueType::Integer) {
      return SqlValue::Real(static_cast<double>(out.integer_value().value_or(std::int64_t{0})));
    }
    return out;
  }
  return value.Clone();
}

[[nodiscard]] Result<const Collation*> LookupRegisteredCollation(
    const SessionRegistrationSnapshot* registrations, std::string_view name) {
  if (CatalogNamesEqual(name, "BINARY")) {
    return &BinaryCollation();
  }
  if (CatalogNamesEqual(name, "NOCASE")) {
    return &NoCaseCollation();
  }
  if (CatalogNamesEqual(name, "RTRIM")) {
    return &RTrimCollation();
  }
  for (const Collation* coll : CollationsOrEmpty(registrations)) {
    if (coll != nullptr && CatalogNamesEqual(coll->name(), name)) {
      return coll;
    }
  }
  return std::unexpected(
      WithoutRowIdError(ErrorCode::Generic, "no such collation sequence: " + std::string{name}));
}

}  // namespace

Result<IndexComparisonInfo> BuildWithoutRowIdPkComparisonInfo(
    const CatalogIndex& pk_idx, const SessionRegistrationSnapshot* registrations) {
  if (pk_idx.key_term_count == 0U || pk_idx.key_term_count > pk_idx.terms.size()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID primary key shape is invalid"));
  }
  std::vector<IndexColumnOrder> orders;
  orders.reserve(pk_idx.key_term_count);
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    auto coll = LookupRegisteredCollation(registrations, pk_idx.terms[t].collation_name);
    if (!coll.has_value()) {
      return std::unexpected(std::move(coll.error()));
    }
    const bool desc = pk_idx.terms[t].order == SortOrder::Descending;
    orders.emplace_back(**coll,
                        desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
                        desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
  }
  return IndexComparisonInfo::CopyOf(
      orders, IndexKeyShape{
                  .key_field_count = pk_idx.key_term_count,
                  .all_field_count = std::max(pk_idx.terms.size(), pk_idx.key_term_count + 1U),
              });
}

Result<IndexComparisonInfo> BuildWithoutRowIdSecondaryComparisonInfo(
    const CatalogIndex& idx, bool include_non_key_terms,
    const SessionRegistrationSnapshot* registrations) {
  const std::size_t count = include_non_key_terms ? idx.terms.size() : idx.key_term_count;
  if (count == 0U || count > idx.terms.size()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID secondary index shape is invalid"));
  }
  std::vector<IndexColumnOrder> orders;
  orders.reserve(count);
  for (std::size_t t = 0U; t < count; ++t) {
    auto coll = LookupRegisteredCollation(registrations, idx.terms[t].collation_name);
    if (!coll.has_value()) {
      return std::unexpected(std::move(coll.error()));
    }
    const bool desc = idx.terms[t].order == SortOrder::Descending;
    orders.emplace_back(**coll,
                        desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
                        desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
  }
  const std::size_t all_fields =
      include_non_key_terms ? idx.terms.size() : std::max(idx.terms.size(), count + 1U);
  return IndexComparisonInfo::CopyOf(orders, IndexKeyShape{
                                                 .key_field_count = count,
                                                 .all_field_count = all_fields,
                                             });
}

Result<std::vector<SqlValue>> ExtractWithoutRowIdPkValues(const CatalogIndex& pk_idx,
                                                          std::span<const SqlValue> row_vals) {
  std::vector<SqlValue> pk;
  pk.reserve(pk_idx.key_term_count);
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
    if (col_id == nullptr || col_id->value >= row_vals.size()) {
      return std::unexpected(
          WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range"));
    }
    pk.push_back(row_vals[col_id->value].Clone());
  }
  return pk;
}

Result<bool> WithoutRowIdPkKeysEqual(const CatalogIndex& pk_idx, std::span<const SqlValue> left,
                                     std::span<const SqlValue> right,
                                     const SessionRegistrationSnapshot* registrations) {
  if (left.size() != pk_idx.key_term_count || right.size() != pk_idx.key_term_count) {
    return false;
  }
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    auto coll = LookupRegisteredCollation(registrations, pk_idx.terms[t].collation_name);
    if (!coll.has_value()) {
      return std::unexpected(std::move(coll.error()));
    }
    if (CompareSqlValues(left[t], right[t], **coll) != std::weak_ordering::equivalent) {
      return false;
    }
  }
  return true;
}

Result<std::vector<SqlValue>> DecodeWithoutRowIdPkRecord(const CatalogTable& table,
                                                         const CatalogIndex& pk_idx,
                                                         ByteView payload,
                                                         const RecordCodecOptions& record_options) {
  auto decoded = DecodeRecord(payload, record_options);
  if (!decoded.has_value()) {
    return std::unexpected(std::move(decoded.error()));
  }
  std::vector<SqlValue> vals(table.columns.size());
  std::vector<bool> populated(table.columns.size(), false);
  for (std::size_t t = 0U; t < pk_idx.terms.size(); ++t) {
    const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
    if (col_id == nullptr || col_id->value >= table.columns.size()) {
      continue;
    }
    const CatalogColumn& col = table.columns[col_id->value];
    if (t < decoded->size()) {
      SqlValue val = (*decoded)[t].Clone();
      if (col.affinity == TypeAffinity::Real && val.type() == SqlValueType::Integer) {
        if (const auto iv = val.integer_value(); iv.has_value()) {
          val = SqlValue::Real(static_cast<double>(*iv));
        }
      }
      vals[col_id->value] = std::move(val);
      populated[col_id->value] = true;
    }
  }
  for (std::size_t c = 0U; c < table.columns.size(); ++c) {
    if (populated[c] || table.columns[c].is_virtual()) {
      continue;
    }
    if (table.columns[c].missing_record_value != nullptr) {
      vals[c] = table.columns[c].missing_record_value->Clone();
    }
  }
  return vals;
}

Result<ByteBuffer> EncodeWithoutRowIdPkRecord(const CatalogTable& table, const CatalogIndex& pk_idx,
                                              std::span<const SqlValue> row_vals,
                                              const RecordCodecOptions& record_options) {
  std::vector<SqlValue> fields;
  fields.reserve(pk_idx.terms.size());
  for (const CatalogIndexTerm& term : pk_idx.terms) {
    const auto* col_id = std::get_if<ColumnId>(&term.target);
    if (col_id == nullptr || col_id->value >= table.columns.size() ||
        col_id->value >= row_vals.size()) {
      return std::unexpected(
          WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range"));
    }
    fields.push_back(
        PrepareStoredColumnValue(table.columns[col_id->value], row_vals[col_id->value]));
  }
  return EncodeRecord(fields, record_options);
}

Result<std::optional<std::vector<SqlValue>>> ReadWithoutRowIdRowByPk(
    BtreeDatabase& database, const CatalogSnapshot& catalog, TableId table_id,
    std::span<const SqlValue> pk_values, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations) {
  const CatalogTable& table = catalog.table(table_id);
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);
  if (pk_values.size() != pk_idx.key_term_count) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Internal, "WITHOUT ROWID primary key value count mismatch"));
  }
  auto cmp = BuildWithoutRowIdPkComparisonInfo(pk_idx, registrations);
  if (!cmp.has_value()) {
    return std::unexpected(std::move(cmp.error()));
  }
  auto cursor =
      IndexBtreeCursor::Open(database, PageNumber{pk_idx.root_page.value}, std::move(*cmp));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(pk_values, BtreeSeekMode::Equal);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::optional<std::vector<SqlValue>>{};
  }
  auto payload = cursor->CopyPayload();
  if (!payload.has_value()) {
    return std::unexpected(std::move(payload.error()));
  }
  auto decoded = DecodeWithoutRowIdPkRecord(table, pk_idx, payload->view(), record_options);
  if (!decoded.has_value()) {
    return std::unexpected(std::move(decoded.error()));
  }
  return std::optional<std::vector<SqlValue>>{std::move(*decoded)};
}

Result<std::optional<std::vector<SqlValue>>> BuildWithoutRowIdSecondaryEntry(
    const CatalogTable& table, const CatalogIndex& idx, std::span<const SqlValue> row_vals,
    const WithoutRowIdExprEvaluator& eval_expr) {
  if (idx.partial_predicate.has_value()) {
    if (!eval_expr) {
      return std::unexpected(WithoutRowIdError(
          ErrorCode::Internal, "partial index expression evaluator is unavailable"));
    }
    auto pred = eval_expr(*idx.partial_predicate);
    if (!pred.has_value()) {
      return std::unexpected(std::move(pred.error()));
    }
    if (EvaluateSqlTruth(*pred) != SqlTruthValue::True) {
      return std::optional<std::vector<SqlValue>>{};
    }
  }
  std::vector<SqlValue> entry;
  entry.reserve(idx.terms.size());
  for (const CatalogIndexTerm& term : idx.terms) {
    if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
      if (col_id->value >= table.columns.size() || col_id->value >= row_vals.size()) {
        return std::unexpected(
            WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID index column out of range"));
      }
      entry.push_back(
          PrepareStoredColumnValue(table.columns[col_id->value], row_vals[col_id->value]));
    } else if (const auto* expr_ref = std::get_if<SchemaExpression>(&term.target);
               expr_ref != nullptr) {
      if (!eval_expr) {
        return std::unexpected(
            WithoutRowIdError(ErrorCode::Internal, "index expression evaluator is unavailable"));
      }
      auto val = eval_expr(*expr_ref);
      if (!val.has_value()) {
        return std::unexpected(std::move(val.error()));
      }
      entry.push_back(std::move(*val));
    } else {
      return std::unexpected(
          WithoutRowIdError(ErrorCode::Corruption, "unexpected rowid term on WITHOUT ROWID index"));
    }
  }
  return std::optional<std::vector<SqlValue>>{std::move(entry)};
}

Status InsertWithoutRowIdRowToBtrees(TransactionWriter& writer, const CatalogSnapshot& catalog,
                                     TableId table_id, std::span<const SqlValue> row_vals,
                                     const RecordCodecOptions& record_options,
                                     const SessionRegistrationSnapshot* registrations,
                                     const WithoutRowIdExprEvaluator& eval_expr) {
  const CatalogTable& table = catalog.table(table_id);
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);
  auto pk_record = EncodeWithoutRowIdPkRecord(table, pk_idx, row_vals, record_options);
  if (!pk_record.has_value()) {
    return std::unexpected(std::move(pk_record.error()));
  }
  auto pk_cmp = BuildWithoutRowIdPkComparisonInfo(pk_idx, registrations);
  if (!pk_cmp.has_value()) {
    return std::unexpected(std::move(pk_cmp.error()));
  }
  auto pk_writer = writer.OpenIndexBtree(PageNumber{pk_idx.root_page.value}, std::move(*pk_cmp));
  if (!pk_writer.has_value()) {
    return std::unexpected(std::move(pk_writer.error()));
  }
  if (auto ins = pk_writer->InsertEncoded(pk_record->view()); !ins.has_value()) {
    return ins;
  }

  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    if (idx_id == *pk_id) {
      continue;
    }
    const CatalogIndex& idx = catalog.index(idx_id);
    if (idx.root_page.value < 2U) {
      continue;
    }
    auto entry = BuildWithoutRowIdSecondaryEntry(table, idx, row_vals, eval_expr);
    if (!entry.has_value()) {
      return std::unexpected(std::move(entry.error()));
    }
    if (!entry->has_value()) {
      continue;
    }
    auto encoded = EncodeRecord(**entry, record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto sec_cmp = BuildWithoutRowIdSecondaryComparisonInfo(idx, true, registrations);
    if (!sec_cmp.has_value()) {
      return std::unexpected(std::move(sec_cmp.error()));
    }
    auto sec_writer = writer.OpenIndexBtree(PageNumber{idx.root_page.value}, std::move(*sec_cmp));
    if (!sec_writer.has_value()) {
      return std::unexpected(std::move(sec_writer.error()));
    }
    if (auto ins = sec_writer->InsertEncoded(encoded->view()); !ins.has_value()) {
      return ins;
    }
  }
  return {};
}

Result<std::uint64_t> DeleteWithoutRowIdRowFromBtrees(
    TransactionWriter& writer, const CatalogSnapshot& catalog, TableId table_id,
    const WithoutRowIdRowDelete& del, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations,
    const WithoutRowIdExprEvaluator& eval_expr_for_old) {
  const CatalogTable& table = catalog.table(table_id);
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);

  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    if (idx_id == *pk_id) {
      continue;
    }
    const CatalogIndex& idx = catalog.index(idx_id);
    if (idx.root_page.value < 2U) {
      continue;
    }
    auto entry = BuildWithoutRowIdSecondaryEntry(table, idx, del.old_row_vals, eval_expr_for_old);
    if (!entry.has_value()) {
      return std::unexpected(std::move(entry.error()));
    }
    if (!entry->has_value()) {
      continue;
    }
    auto encoded = EncodeRecord(**entry, record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto sec_cmp = BuildWithoutRowIdSecondaryComparisonInfo(idx, true, registrations);
    if (!sec_cmp.has_value()) {
      return std::unexpected(std::move(sec_cmp.error()));
    }
    auto sec_writer = writer.OpenIndexBtree(PageNumber{idx.root_page.value}, std::move(*sec_cmp));
    if (!sec_writer.has_value()) {
      return std::unexpected(std::move(sec_writer.error()));
    }
    auto deleted = sec_writer->DeleteEncoded(encoded->view());
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (!*deleted) {
      return std::unexpected(
          WithoutRowIdError(ErrorCode::Corruption, "old WITHOUT ROWID secondary key missing"));
    }
  }

  auto pk_key = EncodeRecord(del.pk_values, record_options);
  if (!pk_key.has_value()) {
    return std::unexpected(std::move(pk_key.error()));
  }
  auto pk_cmp = BuildWithoutRowIdPkComparisonInfo(pk_idx, registrations);
  if (!pk_cmp.has_value()) {
    return std::unexpected(std::move(pk_cmp.error()));
  }
  auto pk_writer = writer.OpenIndexBtree(PageNumber{pk_idx.root_page.value}, std::move(*pk_cmp));
  if (!pk_writer.has_value()) {
    return std::unexpected(std::move(pk_writer.error()));
  }
  auto deleted = pk_writer->DeleteEncoded(pk_key->view());
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  return *deleted ? 1U : 0U;
}

Status UpdateWithoutRowIdRowInBtrees(TransactionWriter& writer, const CatalogSnapshot& catalog,
                                     TableId table_id, const WithoutRowIdRowUpdate& update,
                                     const RecordCodecOptions& record_options,
                                     const SessionRegistrationSnapshot* registrations,
                                     const WithoutRowIdExprEvaluator& eval_expr_for_old,
                                     const WithoutRowIdExprEvaluator& eval_expr_for_new) {
  const CatalogTable& table = catalog.table(table_id);
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);

  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    if (idx_id == *pk_id) {
      continue;
    }
    const CatalogIndex& idx = catalog.index(idx_id);
    if (idx.root_page.value < 2U) {
      continue;
    }
    auto old_entry =
        BuildWithoutRowIdSecondaryEntry(table, idx, update.old_row_vals, eval_expr_for_old);
    if (!old_entry.has_value()) {
      return std::unexpected(std::move(old_entry.error()));
    }
    auto new_entry =
        BuildWithoutRowIdSecondaryEntry(table, idx, update.new_row_vals, eval_expr_for_new);
    if (!new_entry.has_value()) {
      return std::unexpected(std::move(new_entry.error()));
    }
    if (!old_entry->has_value() && !new_entry->has_value()) {
      continue;
    }
    std::optional<ByteBuffer> old_encoded;
    if (old_entry->has_value()) {
      auto enc = EncodeRecord(**old_entry, record_options);
      if (!enc.has_value()) {
        return std::unexpected(std::move(enc.error()));
      }
      old_encoded.emplace(std::move(*enc));
    }
    std::optional<ByteBuffer> new_encoded;
    if (new_entry->has_value()) {
      auto enc = EncodeRecord(**new_entry, record_options);
      if (!enc.has_value()) {
        return std::unexpected(std::move(enc.error()));
      }
      new_encoded.emplace(std::move(*enc));
    }
    if (old_encoded.has_value() && new_encoded.has_value() &&
        std::ranges::equal(old_encoded->view(), new_encoded->view())) {
      continue;
    }
    auto sec_cmp = BuildWithoutRowIdSecondaryComparisonInfo(idx, true, registrations);
    if (!sec_cmp.has_value()) {
      return std::unexpected(std::move(sec_cmp.error()));
    }
    auto sec_writer = writer.OpenIndexBtree(PageNumber{idx.root_page.value}, std::move(*sec_cmp));
    if (!sec_writer.has_value()) {
      return std::unexpected(std::move(sec_writer.error()));
    }
    if (old_encoded.has_value()) {
      auto deleted = sec_writer->DeleteEncoded(old_encoded->view());
      if (!deleted.has_value()) {
        return std::unexpected(std::move(deleted.error()));
      }
      if (!*deleted) {
        return std::unexpected(
            WithoutRowIdError(ErrorCode::Corruption, "old WITHOUT ROWID secondary key missing"));
      }
    }
    if (new_encoded.has_value()) {
      if (auto ins = sec_writer->InsertEncoded(new_encoded->view()); !ins.has_value()) {
        return ins;
      }
    }
  }

  auto new_pk_record =
      EncodeWithoutRowIdPkRecord(table, pk_idx, update.new_row_vals, record_options);
  if (!new_pk_record.has_value()) {
    return std::unexpected(std::move(new_pk_record.error()));
  }
  auto pk_cmp = BuildWithoutRowIdPkComparisonInfo(pk_idx, registrations);
  if (!pk_cmp.has_value()) {
    return std::unexpected(std::move(pk_cmp.error()));
  }
  auto pk_writer = writer.OpenIndexBtree(PageNumber{pk_idx.root_page.value}, std::move(*pk_cmp));
  if (!pk_writer.has_value()) {
    return std::unexpected(std::move(pk_writer.error()));
  }
  auto same_pk =
      WithoutRowIdPkKeysEqual(pk_idx, update.old_pk_values, update.new_pk_values, registrations);
  if (!same_pk.has_value()) {
    return std::unexpected(std::move(same_pk.error()));
  }
  if (*same_pk) {
    return pk_writer->ReplaceEncoded(new_pk_record->view());
  }
  auto old_pk_key = EncodeRecord(update.old_pk_values, record_options);
  if (!old_pk_key.has_value()) {
    return std::unexpected(std::move(old_pk_key.error()));
  }
  auto deleted = pk_writer->DeleteEncoded(old_pk_key->view());
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  if (!*deleted) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "old WITHOUT ROWID primary key missing"));
  }
  return pk_writer->InsertEncoded(new_pk_record->view());
}

Result<std::optional<std::vector<SqlValue>>> FindWithoutRowIdSecondaryConflictPk(
    BtreeDatabase& database, const CatalogSnapshot& catalog, TableId table_id, IndexId sec_idx_id,
    std::span<const SqlValue> candidate_row_vals, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations, const WithoutRowIdExprEvaluator& eval_expr) {
  const CatalogTable& table = catalog.table(table_id);
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);
  const CatalogIndex& sec_idx = catalog.index(sec_idx_id);
  if (!sec_idx.unique || sec_idx.root_page.value < 2U) {
    return std::optional<std::vector<SqlValue>>{};
  }
  if (sec_idx.partial_predicate.has_value()) {
    if (!eval_expr) {
      return std::unexpected(WithoutRowIdError(
          ErrorCode::Internal, "partial index expression evaluator is unavailable"));
    }
    auto pred = eval_expr(*sec_idx.partial_predicate);
    if (!pred.has_value()) {
      return std::unexpected(std::move(pred.error()));
    }
    if (EvaluateSqlTruth(*pred) != SqlTruthValue::True) {
      return std::optional<std::vector<SqlValue>>{};
    }
  }
  std::vector<SqlValue> key_prefix;
  key_prefix.reserve(sec_idx.key_term_count);
  for (std::size_t t = 0U; t < sec_idx.key_term_count; ++t) {
    const CatalogIndexTerm& term = sec_idx.terms[t];
    SqlValue val;
    if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
      if (col_id->value >= candidate_row_vals.size()) {
        return std::unexpected(
            WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID index column out of range"));
      }
      val = candidate_row_vals[col_id->value].Clone();
    } else if (const auto* expr_ref = std::get_if<SchemaExpression>(&term.target);
               expr_ref != nullptr) {
      if (!eval_expr) {
        return std::unexpected(
            WithoutRowIdError(ErrorCode::Internal, "index expression evaluator is unavailable"));
      }
      auto ev = eval_expr(*expr_ref);
      if (!ev.has_value()) {
        return std::unexpected(std::move(ev.error()));
      }
      val = std::move(*ev);
    } else {
      return std::optional<std::vector<SqlValue>>{};
    }
    if (val.type() == SqlValueType::Null) {
      return std::optional<std::vector<SqlValue>>{};
    }
    key_prefix.push_back(std::move(val));
  }

  auto cmp = BuildWithoutRowIdSecondaryComparisonInfo(sec_idx, false, registrations);
  if (!cmp.has_value()) {
    return std::unexpected(std::move(cmp.error()));
  }
  auto cursor =
      IndexBtreeCursor::Open(database, PageNumber{sec_idx.root_page.value}, std::move(*cmp));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(key_prefix, BtreeSeekMode::Equal);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::optional<std::vector<SqlValue>>{};
  }
  auto payload = cursor->CopyPayload();
  if (!payload.has_value()) {
    return std::unexpected(std::move(payload.error()));
  }
  auto decoded = DecodeRecord(payload->view(), record_options);
  if (!decoded.has_value()) {
    return std::unexpected(std::move(decoded.error()));
  }

  std::vector<SqlValue> conflict_pk;
  conflict_pk.reserve(pk_idx.key_term_count);
  for (std::size_t p = 0U; p < pk_idx.key_term_count; ++p) {
    const auto* pk_col = std::get_if<ColumnId>(&pk_idx.terms[p].target);
    if (pk_col == nullptr || pk_col->value >= table.columns.size()) {
      return std::unexpected(
          WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range"));
    }
    std::optional<std::size_t> matched_slot;
    for (std::size_t t = 0U; t < sec_idx.terms.size(); ++t) {
      if (const auto* col_id = std::get_if<ColumnId>(&sec_idx.terms[t].target);
          col_id != nullptr && *col_id == *pk_col) {
        matched_slot = t;
        if (CatalogNamesEqual(sec_idx.terms[t].collation_name, pk_idx.terms[p].collation_name)) {
          break;
        }
      }
    }
    if (!matched_slot.has_value() || *matched_slot >= decoded->size()) {
      return std::unexpected(WithoutRowIdError(
          ErrorCode::Corruption, "WITHOUT ROWID secondary index missing primary key suffix"));
    }
    SqlValue v = (*decoded)[*matched_slot].Clone();
    if (table.columns[pk_col->value].affinity == TypeAffinity::Real &&
        v.type() == SqlValueType::Integer) {
      if (const auto iv = v.integer_value(); iv.has_value()) {
        v = SqlValue::Real(static_cast<double>(*iv));
      }
    }
    conflict_pk.push_back(std::move(v));
  }
  return std::optional<std::vector<SqlValue>>{std::move(conflict_pk)};
}

Result<std::string> BuildWithoutRowIdPkWhereClause(const CatalogTable& table,
                                                   const CatalogIndex& pk_idx,
                                                   std::string_view table_qualifier,
                                                   std::vector<SqlValue>& params,
                                                   std::span<const SqlValue> pk_values) {
  if (pk_values.size() != pk_idx.key_term_count) {
    return std::unexpected(
        WithoutRowIdError(ErrorCode::Internal, "WITHOUT ROWID primary key value count mismatch"));
  }
  std::string out;
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
    if (col_id == nullptr || col_id->value >= table.columns.size()) {
      return std::unexpected(
          WithoutRowIdError(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range"));
    }
    if (t > 0U) {
      out.append(" AND ");
    }
    if (!table_qualifier.empty()) {
      out.append(table_qualifier);
      out.push_back('.');
    }
    out.append(QuoteSqlIdent(table.columns[col_id->value].name));
    out.append(" COLLATE ");
    out.append(QuoteSqlIdent(pk_idx.terms[t].collation_name));
    out.append(" = ?");
    params.push_back(pk_values[t].Clone());
    out.append(std::to_string(params.size()));
  }
  return out;
}

}  // namespace modern_sqlite::session_detail
