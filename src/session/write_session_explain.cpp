#include "write_session_explain.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "write_session_optimize.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite::session_detail {
namespace {

[[nodiscard]] ResultColumnMetadata MakeExplainColumn(std::string name) {
  return ResultColumnMetadata{
      .name = std::move(name),
      .declared_type = std::nullopt,
      .affinity = TypeAffinity::None,
  };
}

[[nodiscard]] std::vector<SqlValue> MakeBytecodeRow(std::int64_t addr, std::string_view opcode,
                                                    std::int64_t p1, std::int64_t p2,
                                                    std::int64_t p3,
                                                    std::optional<std::string> p4 = std::nullopt,
                                                    std::int64_t p5 = 0,
                                                    std::optional<std::string> comment = {}) {
  std::vector<SqlValue> row;
  row.reserve(8U);
  row.push_back(SqlValue::Integer(addr));
  row.push_back(SqlValue::Text(std::string{opcode}));
  row.push_back(SqlValue::Integer(p1));
  row.push_back(SqlValue::Integer(p2));
  row.push_back(SqlValue::Integer(p3));
  if (p4.has_value()) {
    row.push_back(SqlValue::Text(std::move(*p4)));
  } else {
    row.emplace_back();
  }
  row.push_back(SqlValue::Integer(p5));
  if (comment.has_value()) {
    row.push_back(SqlValue::Text(std::move(*comment)));
  } else {
    row.emplace_back();
  }
  return row;
}

[[nodiscard]] std::string FormatConstantPreview(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      if (const auto v = value.integer_value(); v.has_value()) {
        return std::to_string(*v);
      }
      return {};
    case SqlValueType::Real:
      if (const auto v = value.real_value(); v.has_value()) {
        return std::to_string(*v);
      }
      return {};
    case SqlValueType::Text:
      if (const auto v = value.text_value(); v.has_value()) {
        return std::string{v->bytes()};
      }
      return {};
    case SqlValueType::Blob:
      if (const auto v = value.blob_value(); v.has_value()) {
        return "blob(" + std::to_string(v->size()) + ")";
      }
      return {};
  }
  return {};
}

[[nodiscard]] std::vector<SqlValue> FormatInstructionRow(const BytecodeProgram& program,
                                                         std::size_t addr,
                                                         const Instruction& inst) {
  const std::string_view op = InstructionKindName(InstructionKindOf(inst));
  std::int64_t p1 = 0;
  std::int64_t p2 = 0;
  std::int64_t p3 = 0;
  std::optional<std::string> p4;
  std::int64_t p5 = 0;

  std::visit(
      [&](const auto& ins) {
        using T = std::decay_t<decltype(ins)>;
        if constexpr (std::is_same_v<T, HaltInstruction>) {
          p1 = 0;
        } else if constexpr (std::is_same_v<T, LoadConstantInstruction>) {
          p1 = static_cast<std::int64_t>(ins.constant.value());
          p2 = static_cast<std::int64_t>(ins.output.value());
          p4 = FormatConstantPreview(program.constant(ins.constant));
        } else if constexpr (std::is_same_v<T, LoadParameterInstruction>) {
          p1 = static_cast<std::int64_t>(ins.parameter.value()) + 1;
          p2 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, CopyInstruction> ||
                             std::is_same_v<T, UnaryInstruction>) {
          p1 = static_cast<std::int64_t>(ins.input.value());
          p2 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, MoveInstruction>) {
          p1 = static_cast<std::int64_t>(ins.first_input.value());
          p2 = static_cast<std::int64_t>(ins.first_output.value());
          p3 = static_cast<std::int64_t>(ins.count);
        } else if constexpr (std::is_same_v<T, BinaryInstruction>) {
          p1 = static_cast<std::int64_t>(ins.left.value());
          p2 = static_cast<std::int64_t>(ins.right.value());
          p3 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, CompareInstruction>) {
          p1 = static_cast<std::int64_t>(ins.left.value());
          p2 = static_cast<std::int64_t>(ins.right.value());
          p3 = static_cast<std::int64_t>(ins.output.value());
          p4 = std::string{program.symbol(ins.collation)};
        } else if constexpr (std::is_same_v<T, CallScalarInstruction>) {
          p1 = static_cast<std::int64_t>(ins.first_argument.value());
          p2 = static_cast<std::int64_t>(ins.argument_count);
          p3 = static_cast<std::int64_t>(ins.output.value());
          p4 = std::string{program.symbol(ins.function)};
        } else if constexpr (std::is_same_v<T, CallColumnScalarInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.field.value());
          p3 = static_cast<std::int64_t>(ins.output.value());
          p4 = std::string{program.symbol(ins.function)};
        } else if constexpr (std::is_same_v<T, JumpInstruction>) {
          p2 = static_cast<std::int64_t>(ins.target.value());
        } else if constexpr (std::is_same_v<T, JumpIfInstruction>) {
          p1 = static_cast<std::int64_t>(ins.input.value());
          p2 = static_cast<std::int64_t>(ins.target.value());
        } else if constexpr (std::is_same_v<T, ResultRowInstruction>) {
          p1 = static_cast<std::int64_t>(ins.first.value());
          p2 = static_cast<std::int64_t>(ins.count);
        } else if constexpr (std::is_same_v<T, OpenReadCursorInstruction> ||
                             std::is_same_v<T, OpenMutationCursorInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          const auto& desc = program.cursor(ins.cursor);
          p2 = static_cast<std::int64_t>(desc.root_page.value());
          p3 = static_cast<std::int64_t>(desc.database_index);
          if (desc.virtual_table.has_value()) {
            p4 = std::string{program.symbol(desc.virtual_table->table_name)};
          }
        } else if constexpr (std::is_same_v<T, OpenWriteCursorInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          const auto& desc = program.write_cursor(ins.cursor);
          p2 = static_cast<std::int64_t>(desc.root_page.value());
          p3 = static_cast<std::int64_t>(desc.database_index);
        } else if constexpr (std::is_same_v<T, CloseCursorInstruction> ||
                             std::is_same_v<T, CloseWriteCursorInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
        } else if constexpr (std::is_same_v<T, RewindInstruction> ||
                             std::is_same_v<T, LastInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.empty_target.value());
        } else if constexpr (std::is_same_v<T, NextInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.next_target.value());
        } else if constexpr (std::is_same_v<T, PreviousInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.previous_target.value());
        } else if constexpr (std::is_same_v<T, ReadFieldInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.field.value());
          p3 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, ReadRowIdInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, SeekRowIdInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.missing_target.value());
          p3 = static_cast<std::int64_t>(ins.key.value());
        } else if constexpr (std::is_same_v<T, SeekTableRowIdInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p3 = static_cast<std::int64_t>(ins.key.value());
        } else if constexpr (std::is_same_v<T, SeekIndexInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.missing_target.value());
          p3 = static_cast<std::int64_t>(ins.first_key.value());
          p5 = static_cast<std::int64_t>(ins.key_count);
        } else if constexpr (std::is_same_v<T, FilterVirtualCursorInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.empty_target.value());
          p3 = static_cast<std::int64_t>(ins.first_argument.value());
          if (ins.has_idx_str) {
            p4 = std::string{program.symbol(ins.idx_str)};
          }
          p5 = static_cast<std::int64_t>(ins.argument_count);
        } else if constexpr (std::is_same_v<T, InsertTableInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.record.value());
          p3 = static_cast<std::int64_t>(ins.rowid.value());
        } else if constexpr (std::is_same_v<T, DeleteTableInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.rowid.value());
        } else if constexpr (std::is_same_v<T, UpdateTableInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.old_rowid.value());
          p3 = static_cast<std::int64_t>(ins.new_rowid.value());
        } else if constexpr (std::is_same_v<T, InsertIndexInstruction> ||
                             std::is_same_v<T, DeleteIndexInstruction>) {
          p1 = static_cast<std::int64_t>(ins.cursor.value());
          p2 = static_cast<std::int64_t>(ins.first_value.value());
          p3 = static_cast<std::int64_t>(ins.value_count);
        } else if constexpr (std::is_same_v<T, CallSubroutineInstruction>) {
          p1 = static_cast<std::int64_t>(ins.subroutine.value());
        } else if constexpr (std::is_same_v<T, OnceInstruction>) {
          p1 = static_cast<std::int64_t>(ins.site.value());
          p2 = static_cast<std::int64_t>(ins.already_seen_target.value());
        } else if constexpr (std::is_same_v<T, OpenHashGroupInstruction> ||
                             std::is_same_v<T, CloseHashGroupInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_group.value());
        } else if constexpr (std::is_same_v<T, StepHashGroupInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_group.value());
          p2 = static_cast<std::int64_t>(ins.first_value.value());
          p3 = static_cast<std::int64_t>(ins.value_count);
        } else if constexpr (std::is_same_v<T, RewindHashGroupInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_group.value());
          p2 = static_cast<std::int64_t>(ins.empty_target.value());
        } else if constexpr (std::is_same_v<T, ReadHashGroupFieldInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_group.value());
          p2 = static_cast<std::int64_t>(ins.field);
          p3 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, NextHashGroupInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_group.value());
          p2 = static_cast<std::int64_t>(ins.next_target.value());
        } else if constexpr (std::is_same_v<T, OpenHashJoinInstruction> ||
                             std::is_same_v<T, SealHashJoinInstruction> ||
                             std::is_same_v<T, CloseHashJoinInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
        } else if constexpr (std::is_same_v<T, CheckHashJoinInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
          p2 = static_cast<std::int64_t>(ins.ready_target.value());
          p3 = static_cast<std::int64_t>(ins.empty_target.value());
        } else if constexpr (std::is_same_v<T, BuildHashJoinInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
          p2 = static_cast<std::int64_t>(ins.first_value.value());
          p3 = static_cast<std::int64_t>(ins.value_count);
        } else if constexpr (std::is_same_v<T, ProbeHashJoinInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
          p2 = static_cast<std::int64_t>(ins.missing_target.value());
          p3 = static_cast<std::int64_t>(ins.first_key.value());
          p5 = static_cast<std::int64_t>(ins.key_count);
        } else if constexpr (std::is_same_v<T, NextHashJoinInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
          p2 = static_cast<std::int64_t>(ins.next_target.value());
        } else if constexpr (std::is_same_v<T, ReadHashJoinFieldInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
          p2 = static_cast<std::int64_t>(ins.field);
          p3 = static_cast<std::int64_t>(ins.output.value());
        } else if constexpr (std::is_same_v<T, NullHashJoinInstruction>) {
          p1 = static_cast<std::int64_t>(ins.hash_join.value());
          p2 = ins.enabled ? 1 : 0;
        }
      },
      inst);
  return MakeBytecodeRow(static_cast<std::int64_t>(addr), op, p1, p2, p3, std::move(p4), p5);
}

[[nodiscard]] bool CompiledStatementIsReadOnly(const CompiledStatement& compiled) noexcept {
  const ColdCommandState* const cold = compiled.cold.get();
  if (cold != nullptr &&
      (cold->triggered != nullptr || cold->vtab_mutation != nullptr || cold->alter.has_value() ||
       cold->create_vtab.has_value() || cold->drop_object.has_value() ||
       cold->temp_ddl.has_value() || cold->reindex.has_value() || cold->ctas.has_value() ||
       cold->vacuum.has_value())) {
    return false;
  }
  if (compiled.execution != nullptr && compiled.execution->program != nullptr) {
    return compiled.execution->program->read_only();
  }
  if (cold != nullptr && cold->pragma.has_value()) {
    const BoundPragmaKind kind = cold->pragma->kind;
    if (kind == BoundPragmaKind::WalCheckpoint || kind == BoundPragmaKind::IncrementalVacuum) {
      return false;
    }
    if (kind == BoundPragmaKind::Optimize) {
      return IsPragmaOptimizeDebugOnly(*cold->pragma);
    }
    if (!cold->pragma->has_argument) {
      return true;
    }
    return kind != BoundPragmaKind::UserVersion && kind != BoundPragmaKind::SchemaVersion &&
           kind != BoundPragmaKind::ApplicationId && kind != BoundPragmaKind::JournalMode &&
           kind != BoundPragmaKind::AutoVacuum;
  }
  return true;
}

[[nodiscard]] std::string_view SyntheticOperationName(const CompiledStatement& compiled) noexcept {
  const ColdCommandState* const cold = compiled.cold.get();
  if (cold == nullptr) {
    return "Noop";
  }
  if (cold->pragma.has_value()) {
    return "Pragma";
  }
  if (cold->alter.has_value()) {
    return "AlterTable";
  }
  if (cold->create_vtab.has_value()) {
    return "VCreate";
  }
  if (cold->drop_object.has_value()) {
    return "DropObject";
  }
  if (cold->temp_ddl.has_value()) {
    return "TempDdl";
  }
  if (cold->reindex.has_value()) {
    return "Reindex";
  }
  if (cold->ctas.has_value()) {
    return "CreateTableAsSelect";
  }
  if (cold->attach_detach.has_value()) {
    return cold->attach_detach->is_attach ? "Attach" : "Detach";
  }
  if (cold->vacuum.has_value()) {
    return "Vacuum";
  }
  if (cold->transaction.has_value()) {
    return "Transaction";
  }
  if (cold->triggered != nullptr) {
    return "TriggeredMutation";
  }
  if (cold->vtab_mutation != nullptr) {
    return "VUpdate";
  }
  return "Noop";
}

}  // namespace

std::vector<ResultColumnMetadata> ExplainResultColumns(ExplainMode mode) {
  std::vector<ResultColumnMetadata> cols;
  if (mode == ExplainMode::QueryPlan) {
    for (const char* name : {"id", "parent", "notused", "detail"}) {
      cols.push_back(MakeExplainColumn(name));
    }
  } else if (mode == ExplainMode::Bytecode) {
    for (const char* name : {"addr", "opcode", "p1", "p2", "p3", "p4", "p5", "comment"}) {
      cols.push_back(MakeExplainColumn(name));
    }
  }
  return cols;
}

std::vector<std::vector<SqlValue>> BuildExplainBytecodeRows(const BytecodeProgram& program) {
  const auto instructions = program.instructions();
  std::vector<std::vector<SqlValue>> rows;
  rows.reserve(instructions.size());
  for (std::size_t addr = 0U; addr < instructions.size(); ++addr) {
    rows.push_back(FormatInstructionRow(program, addr, instructions[addr]));
  }
  return rows;
}

std::vector<std::vector<SqlValue>> BuildExplainQueryPlanRows(
    const std::vector<ExplainQueryPlanRow>& plan_rows) {
  std::vector<std::vector<SqlValue>> rows;
  rows.reserve(plan_rows.size());
  for (const ExplainQueryPlanRow& entry : plan_rows) {
    std::vector<SqlValue> row;
    row.reserve(4U);
    row.push_back(SqlValue::Integer(entry.id));
    row.push_back(SqlValue::Integer(entry.parent));
    row.push_back(SqlValue::Integer(entry.notused));
    row.push_back(SqlValue::Text(entry.detail));
    rows.push_back(std::move(row));
  }
  return rows;
}

CompiledStatement ConvertCompiledToExplain(
    ExplainMode mode, CompiledStatement compiled,
    const std::vector<ExplainQueryPlanRow>& query_plan_rows) {
  ExplainPlanData data;
  data.mode = mode;
  data.inner_read_only = CompiledStatementIsReadOnly(compiled);
  data.columns = ExplainResultColumns(mode);
  data.parameters.resize(compiled.parameter_names.size());

  if (mode == ExplainMode::QueryPlan) {
    data.rows = BuildExplainQueryPlanRows(query_plan_rows);
  } else if (compiled.execution != nullptr && compiled.execution->program != nullptr) {
    data.rows = BuildExplainBytecodeRows(*compiled.execution->program);
  } else {
    data.rows.push_back(MakeBytecodeRow(0, "init", 0, 2, 0));
    data.rows.push_back(MakeBytecodeRow(1, SyntheticOperationName(compiled), 0, 0, 0));
    data.rows.push_back(MakeBytecodeRow(2, "halt", 0, 0, 0));
  }

  CompiledStatement explain_stmt{};
  explain_stmt.parameter_names = std::move(compiled.parameter_names);
  explain_stmt.ensure_cold().explain = std::move(data);
  explain_stmt.refreshes_catalog = false;
  return explain_stmt;
}

}  // namespace modern_sqlite::session_detail
