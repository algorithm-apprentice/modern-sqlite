#ifndef MODERN_SQLITE_TESTS_UNIT_SESSION_OPTIMIZER_C2_EXECUTION_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_SESSION_OPTIMIZER_C2_EXECUTION_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite::optimizer_c2_test_support {

void ExecSql(WriteSession& session, std::string_view sql);
[[nodiscard]] std::vector<std::int64_t> QueryIntCol(WriteSession& session, std::string_view sql);

}  // namespace modern_sqlite::optimizer_c2_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_SESSION_OPTIMIZER_C2_EXECUTION_TEST_SUPPORT_HPP
