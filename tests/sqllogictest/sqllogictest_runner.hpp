#ifndef MODERN_SQLITE_TESTS_SQLLOGICTEST_RUNNER_HPP_
#define MODERN_SQLITE_TESTS_SQLLOGICTEST_RUNNER_HPP_

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace modern_sqlite::slt {

struct FailureRecord {
  std::string file{};
  std::size_t line = 0U;
  std::string sql{};
  std::string reason{};
};

struct RunStats {
  std::size_t files_run = 0U;
  std::size_t statements_passed = 0U;
  std::size_t statements_failed = 0U;
  std::size_t queries_passed = 0U;
  std::size_t queries_failed = 0U;
  std::size_t runner_errors = 0U;
  std::size_t skipped = 0U;
  std::vector<FailureRecord> failures{};

  [[nodiscard]] bool ok() const noexcept {
    return statements_failed == 0U && queries_failed == 0U && runner_errors == 0U &&
           failures.empty();
  }
};

struct ScriptInput {
  std::string_view name{};
  std::string_view content{};
};

struct RunOptions {
  std::string target_engine{"sqlite"};
  bool stop_on_first_failure = false;
  std::size_t max_recorded_failures = 50U;
};

[[nodiscard]] std::string ComputeMd5Hex(std::string_view input);

[[nodiscard]] RunStats RunScriptText(ScriptInput script, const RunOptions& options = {});

[[nodiscard]] RunStats RunScriptFile(const std::filesystem::path& path,
                                     const RunOptions& options = {});

[[nodiscard]] RunStats RunScriptDirectory(const std::filesystem::path& directory,
                                          const RunOptions& options = {});

}  // namespace modern_sqlite::slt

#endif  // MODERN_SQLITE_TESTS_SQLLOGICTEST_RUNNER_HPP_
