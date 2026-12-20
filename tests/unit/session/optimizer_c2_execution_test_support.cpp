#include "tests/unit/session/optimizer_c2_execution_test_support.hpp"

namespace modern_sqlite::optimizer_c2_test_support {

void ExecSql(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prep = session.Prepare(Utf8View{sql.substr(offset)});
    ASSERT_TRUE(prep.has_value()) << prep.error().ToString() << " in SQL: " << sql;
    offset += prep->next_offset.value();
    if (!prep->statement.has_value()) {
      continue;
    }
    while (true) {
      auto step = prep->statement->Step();
      ASSERT_TRUE(step.has_value()) << step.error().ToString() << " in SQL: " << sql;
      if (*step == WriteStep::Done) {
        break;
      }
    }
    ASSERT_TRUE(prep->statement->Finalize().has_value());
  }
}

[[nodiscard]] std::vector<std::int64_t> QueryIntCol(WriteSession& session, std::string_view sql) {
  auto prep = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prep.has_value()) << (prep.has_value() ? "" : prep.error().ToString());
  if (!prep.has_value() || !prep->statement.has_value()) {
    return {};
  }
  std::vector<std::int64_t> out;
  while (true) {
    auto step = prep->statement->Step();
    EXPECT_TRUE(step.has_value()) << (step.has_value() ? "" : step.error().ToString());
    if (!step.has_value() || *step == WriteStep::Done) {
      break;
    }
    if (!prep->statement->row().empty() && prep->statement->row()[0].integer_value().has_value()) {
      out.push_back(*prep->statement->row()[0].integer_value());
    }
  }
  EXPECT_TRUE(prep->statement->Finalize().has_value());
  return out;
}

}  // namespace modern_sqlite::optimizer_c2_test_support
