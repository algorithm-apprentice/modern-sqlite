#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_WITHOUT_ROWID_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_WITHOUT_ROWID_HPP_

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

using WithoutRowIdExprEvaluator = std::function<Result<SqlValue>(const SchemaExpression&)>;

struct WithoutRowIdRowDelete {
  std::span<const SqlValue> pk_values{};
  std::span<const SqlValue> old_row_vals{};
};

struct WithoutRowIdRowUpdate {
  std::span<const SqlValue> old_pk_values{};
  std::span<const SqlValue> old_row_vals{};
  std::span<const SqlValue> new_pk_values{};
  std::span<const SqlValue> new_row_vals{};
};

[[nodiscard]] Result<IndexComparisonInfo> BuildWithoutRowIdPkComparisonInfo(
    const CatalogIndex& pk_idx, const SessionRegistrationSnapshot* registrations);

[[nodiscard]] Result<IndexComparisonInfo> BuildWithoutRowIdSecondaryComparisonInfo(
    const CatalogIndex& idx, bool include_non_key_terms,
    const SessionRegistrationSnapshot* registrations);

[[nodiscard]] Result<std::vector<SqlValue>> ExtractWithoutRowIdPkValues(
    const CatalogIndex& pk_idx, std::span<const SqlValue> row_vals);

[[nodiscard]] Result<bool> WithoutRowIdPkKeysEqual(
    const CatalogIndex& pk_idx, std::span<const SqlValue> left, std::span<const SqlValue> right,
    const SessionRegistrationSnapshot* registrations);

[[nodiscard]] Result<std::vector<SqlValue>> DecodeWithoutRowIdPkRecord(
    const CatalogTable& table, const CatalogIndex& pk_idx, ByteView payload,
    const RecordCodecOptions& record_options);

[[nodiscard]] Result<ByteBuffer> EncodeWithoutRowIdPkRecord(
    const CatalogTable& table, const CatalogIndex& pk_idx, std::span<const SqlValue> row_vals,
    const RecordCodecOptions& record_options);

[[nodiscard]] Result<std::optional<std::vector<SqlValue>>> ReadWithoutRowIdRowByPk(
    BtreeDatabase& database, const CatalogSnapshot& catalog, TableId table_id,
    std::span<const SqlValue> pk_values, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations);

[[nodiscard]] Result<std::optional<std::vector<SqlValue>>> BuildWithoutRowIdSecondaryEntry(
    const CatalogTable& table, const CatalogIndex& idx, std::span<const SqlValue> row_vals,
    const WithoutRowIdExprEvaluator& eval_expr);

[[nodiscard]] Status InsertWithoutRowIdRowToBtrees(TransactionWriter& writer,
                                                   const CatalogSnapshot& catalog, TableId table_id,
                                                   std::span<const SqlValue> row_vals,
                                                   const RecordCodecOptions& record_options,
                                                   const SessionRegistrationSnapshot* registrations,
                                                   const WithoutRowIdExprEvaluator& eval_expr);

[[nodiscard]] Result<std::uint64_t> DeleteWithoutRowIdRowFromBtrees(
    TransactionWriter& writer, const CatalogSnapshot& catalog, TableId table_id,
    const WithoutRowIdRowDelete& del, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations,
    const WithoutRowIdExprEvaluator& eval_expr_for_old);

[[nodiscard]] Status UpdateWithoutRowIdRowInBtrees(
    TransactionWriter& writer, const CatalogSnapshot& catalog, TableId table_id,
    const WithoutRowIdRowUpdate& update, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations,
    const WithoutRowIdExprEvaluator& eval_expr_for_old,
    const WithoutRowIdExprEvaluator& eval_expr_for_new);

[[nodiscard]] Result<std::optional<std::vector<SqlValue>>> FindWithoutRowIdSecondaryConflictPk(
    BtreeDatabase& database, const CatalogSnapshot& catalog, TableId table_id, IndexId sec_idx_id,
    std::span<const SqlValue> candidate_row_vals, const RecordCodecOptions& record_options,
    const SessionRegistrationSnapshot* registrations, const WithoutRowIdExprEvaluator& eval_expr);

[[nodiscard]] Result<std::string> BuildWithoutRowIdPkWhereClause(
    const CatalogTable& table, const CatalogIndex& pk_idx, std::string_view table_qualifier,
    std::vector<SqlValue>& params, std::span<const SqlValue> pk_values);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_WITHOUT_ROWID_HPP_
