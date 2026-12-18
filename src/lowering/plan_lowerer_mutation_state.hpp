#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_MUTATION_STATE_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_MUTATION_STATE_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/catalog/catalog.hpp"

namespace modern_sqlite::lowering_detail {

enum class PointMutationKind : std::uint8_t {
  Delete,
  Update,
};

struct UpsertHandlerLabels {
  Label entry;
  Label skip_row;
  bool insert_preapply_affinity = false;
};

struct MutationIndexValueRegisters {
  std::optional<RegisterId> first_values{};
  RegisterId rowid;
};

struct MutationIndexCursor {
  std::size_t target_index;
  WriteCursorId cursor;
  bool updated_by_statement = true;
};

struct CoveringIndexExpressionBinding {
  CursorId cursor;
  CursorFieldId field;
};

struct CheckRegisterBinding {
  RegisterId values_first;
  RegisterId rowid_register;
  std::size_t source_column_begin = 0;
  std::size_t column_count = 0;
  std::optional<ColumnId> rowid_alias{};
};

template <typename Input>
[[nodiscard]] inline std::optional<BoundExpressionId> EffectiveMutationExpression(
    std::span<const Input> inputs, BoundMutationField field) noexcept {
  const auto found = std::ranges::find_if(
      inputs, [&](const Input& input) { return input.effective && input.target == field; });
  return found != inputs.end() ? std::optional{found->expression} : std::nullopt;
}

// Outlined mutation/DDL lowering state so SELECT lowering frames neither construct nor destroy
// these 36 fields.
struct MutationDdlState {
  std::optional<CheckRegisterBinding> check_register_binding;
  std::optional<RegisterId> insert_values_first;
  std::optional<RegisterId> insert_rowid_register;
  std::optional<RegisterId> insert_record_register;
  std::vector<std::optional<ConstantId>> insert_default_constants;
  std::optional<RegisterId> mutation_index_key_first;
  std::uint32_t mutation_index_key_capacity = 0;
  std::optional<RegisterId> mutation_conflict_rowid_register;
  std::optional<ConflictDeleteId> conflict_delete_id;
  std::optional<CursorId> conflict_read_cursor;
  std::optional<RegisterId> conflict_row_first;
  const BoundUpsertClause* active_upsert_clause = nullptr;
  std::optional<CursorId> upsert_read_cursor;
  std::optional<RegisterId> upsert_target_row_first;
  std::optional<RegisterId> upsert_new_values_first;
  std::optional<RegisterId> upsert_new_rowid_register;
  std::optional<WriteCursorId> sequence_write_cursor;
  std::optional<ConstantId> autoinc_table_name_constant;
  std::optional<RegisterId> autoinc_state_first;
  std::optional<RelationId> insert_source_relation;
  std::optional<CursorId> insert_source_cursor;
  std::vector<WriteCursorId> create_table_auto_index_cursors;
  std::optional<RegisterId> update_values_first;
  std::optional<RegisterId> update_new_rowid_register;
  std::optional<RegisterId> update_record_register;
  std::optional<WriteCursorId> write_cursor;
  std::vector<MutationIndexCursor> index_write_cursors;
  std::optional<CursorId> create_index_table_cursor;
  std::optional<RegisterId> create_index_row_first;
  std::optional<RegisterId> create_index_key_first;
  std::optional<WriteCursorId> schema_write_cursor;
  std::optional<WriteCursorId> create_index_write_cursor;
  std::optional<SorterId> create_index_sorter;
  std::optional<WriteCursorId> stat1_write_cursor;
  std::vector<CursorId> analyze_index_cursors;
  std::vector<CursorId> analyze_table_cursors;
};

}  // namespace modern_sqlite::lowering_detail

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_MUTATION_STATE_HPP_
