#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sqllogictest_runner.hpp"

int main(int argc, char* const* argv) try {
  modern_sqlite::slt::RunOptions options;
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> dirs;
  bool json_summary = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    if (arg == "--file") {
      if (i + 1 >= argc) {
        std::cerr << "sqllogictest_runner: --file requires a path argument\n";
        return 2;
      }
      files.emplace_back(argv[++i]);
    } else if (arg == "--dir") {
      if (i + 1 >= argc) {
        std::cerr << "sqllogictest_runner: --dir requires a directory argument\n";
        return 2;
      }
      dirs.emplace_back(argv[++i]);
    } else if (arg == "--stop-on-failure") {
      options.stop_on_first_failure = true;
    } else if (arg == "--summary") {
      json_summary = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: modern_sqlite_sqllogictest_runner [--file <path>] [--dir <dir>] "
                   "[--stop-on-failure] [--summary]\n";
      return 0;
    } else if (arg.starts_with('-')) {
      std::cerr << "sqllogictest_runner: unknown option: " << arg << "\n";
      return 2;
    } else {
      files.emplace_back(arg);
    }
  }

  if (files.empty() && dirs.empty()) {
    std::cerr << "sqllogictest_runner: no --file or --dir specified\n";
    return 2;
  }

  modern_sqlite::slt::RunStats total;
  const auto merge = [&](modern_sqlite::slt::RunStats part) {
    total.files_run += part.files_run;
    total.statements_passed += part.statements_passed;
    total.statements_failed += part.statements_failed;
    total.queries_passed += part.queries_passed;
    total.queries_failed += part.queries_failed;
    total.runner_errors += part.runner_errors;
    total.skipped += part.skipped;
    for (auto& f : part.failures) {
      if (total.failures.size() < options.max_recorded_failures) {
        total.failures.push_back(std::move(f));
      }
    }
  };

  for (const auto& f : files) {
    merge(modern_sqlite::slt::RunScriptFile(f, options));
    if (options.stop_on_first_failure && !total.ok()) {
      break;
    }
  }
  for (const auto& d : dirs) {
    if (options.stop_on_first_failure && !total.ok()) {
      break;
    }
    merge(modern_sqlite::slt::RunScriptDirectory(d, options));
  }

  if (json_summary) {
    std::cout << "{\"files\":" << total.files_run
              << ",\"statements_passed\":" << total.statements_passed
              << ",\"statements_failed\":" << total.statements_failed
              << ",\"queries_passed\":" << total.queries_passed
              << ",\"queries_failed\":" << total.queries_failed
              << ",\"runner_errors\":" << total.runner_errors << ",\"skipped\":" << total.skipped
              << ",\"ok\":" << (total.ok() ? "true" : "false") << "}\n";
  } else {
    std::cout << "sqllogictest: files=" << total.files_run
              << " statements=" << total.statements_passed << "/"
              << (total.statements_passed + total.statements_failed)
              << " queries=" << total.queries_passed << "/"
              << (total.queries_passed + total.queries_failed)
              << " runner_errors=" << total.runner_errors << " skipped=" << total.skipped << "\n";
  }

  for (const auto& fail : total.failures) {
    std::cerr << "FAIL " << fail.file << ":" << fail.line << ": " << fail.reason
              << "\n  SQL: " << fail.sql << "\n";
  }
  return total.ok() ? 0 : 1;
} catch (const std::exception& exc) {
  std::cerr << "sqllogictest_runner fatal error: " << exc.what() << "\n";
  return 2;
} catch (...) {
  std::cerr << "sqllogictest_runner fatal unknown error\n";
  return 2;
}
