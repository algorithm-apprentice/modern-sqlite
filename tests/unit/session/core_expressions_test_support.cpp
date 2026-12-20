#include "tests/unit/session/core_expressions_test_support.hpp"

namespace modern_sqlite::core_expressions_test_support {

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value());
  while (Must(prepared.statement->Step()) == WriteStep::Row) {
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

[[nodiscard]] std::vector<std::vector<SqlValue>> Query(WriteSession& session,
                                                       std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    throw std::runtime_error("expected statement");
  }
  std::vector<std::vector<SqlValue>> rows;
  while (Must(prepared.statement->Step()) == WriteStep::Row) {
    std::vector<SqlValue> row;
    row.reserve(prepared.statement->row().size());
    for (const SqlValue& cell : prepared.statement->row()) {
      row.push_back(cell.Clone());
    }
    rows.push_back(std::move(row));
  }
  if (!prepared.statement->Finalize().has_value()) {
    throw std::runtime_error("finalize failed");
  }
  return rows;
}

}  // namespace modern_sqlite::core_expressions_test_support
