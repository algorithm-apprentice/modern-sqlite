#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <modern_sqlite/connection_pool.hpp>
#include <modern_sqlite/database.hpp>
#include <random>
#include <string>
#include <string_view>

namespace {

[[nodiscard]] std::filesystem::path CreateUniqueTempDir() {
  std::error_code ec;
  const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
  if (ec) {
    return {};
  }
  std::random_device rd;
  for (int attempt = 0; attempt < 32; ++attempt) {
    const std::uint64_t token =
        (static_cast<std::uint64_t>(rd()) << 32U) ^ static_cast<std::uint64_t>(rd());
    const std::filesystem::path candidate =
        base / ("modern_sqlite_cpp23_example_" + std::to_string(token));
    ec.clear();
    if (std::filesystem::create_directory(candidate, ec) && !ec) {
      return candidate;
    }
  }
  return {};
}

}  // namespace

int main() {
  using namespace modern_sqlite;

  // 1. In-memory RAII transaction + lambda UDF + zero-copy streaming query.
  auto opened = Database::OpenInMemory({.foreign_keys = true});
  if (!opened.has_value()) {
    std::cerr << "open failed: " << opened.error().ToString() << '\n';
    return 1;
  }
  Database& db = *opened;

  {
    auto tx = db.BeginTransaction();
    if (!tx.has_value()) {
      std::cerr << "begin transaction failed: " << tx.error().ToString() << '\n';
      return 1;
    }
    if (auto st = db.Execute(
            "CREATE TABLE accounts(id INTEGER PRIMARY KEY, owner TEXT NOT NULL, balance INT);"
            "INSERT INTO accounts VALUES (1, 'alice', 100), (2, 'bob', 250);");
        !st.has_value()) {
      std::cerr << "schema failed: " << st.error().ToString() << '\n';
      return 1;
    }
    if (auto st = tx->Commit(); !st.has_value()) {
      std::cerr << "commit failed: " << st.error().ToString() << '\n';
      return 1;
    }
  }

  if (auto st = db.CreateFunction(
          "bonus", [](std::int64_t bal) -> std::int64_t { return bal + (bal / 10); });
      !st.has_value()) {
    std::cerr << "udf failed: " << st.error().ToString() << '\n';
    return 1;
  }

  auto rows = db.Query<std::int64_t, std::string_view, std::int64_t>(
      "SELECT id, owner, bonus(balance) FROM accounts WHERE balance >= ?1 ORDER BY id;", 100);
  if (!rows.has_value()) {
    std::cerr << "query failed: " << rows.error().ToString() << '\n';
    return 1;
  }

  std::int64_t total_bonus = 0;
  for (auto&& row : *rows) {
    if (!row.has_value()) {
      std::cerr << "step failed: " << row.error().ToString() << '\n';
      return 1;
    }
    const auto [id, owner, with_bonus] = *row;
    if (id <= 0 || owner.empty()) {
      std::cerr << "unexpected row\n";
      return 1;
    }
    total_bonus += with_bonus;
  }
  if (total_bonus != 385) {
    std::cerr << "unexpected total_bonus: " << total_bonus << '\n';
    return 1;
  }

  // 2. File-backed WAL ConnectionPool + BEGIN CONCURRENT retry helper.
  const std::filesystem::path temp_dir = CreateUniqueTempDir();
  if (temp_dir.empty()) {
    std::cerr << "failed to create unique temp dir\n";
    return 1;
  }
  struct CleanupGuard {
    std::filesystem::path dir;
    ~CleanupGuard() {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(dir, cleanup_ec);
    }
  } cleanup{temp_dir};
  const auto db_path = (temp_dir / "pool.db").u8string();
  const std::string db_path_utf8(reinterpret_cast<const char*>(db_path.data()), db_path.size());

  {
    auto pool =
        ConnectionPool::Create(db_path_utf8, ConnectionPoolOptions{
                                                 .min_connections = 1U,
                                                 .max_connections = 2U,
                                                 .acquire_timeout = std::chrono::milliseconds{2000},
                                             });
    if (!pool.has_value()) {
      std::cerr << "pool create failed: " << pool.error().ToString() << '\n';
      return 1;
    }
    auto conn = pool->Acquire();
    if (!conn.has_value()) {
      std::cerr << "pool acquire failed: " << conn.error().ToString() << '\n';
      return 1;
    }
    if (auto st = (*conn)->Execute("CREATE TABLE events(id INTEGER PRIMARY KEY, msg TEXT);");
        !st.has_value()) {
      std::cerr << "create table failed: " << st.error().ToString() << '\n';
      return 1;
    }
    auto written = (*conn)->WithConcurrentRetry(4U, [](Database& tx_db) -> Result<std::int64_t> {
      if (auto ins = tx_db.Execute("INSERT INTO events VALUES (1, 'hello');"); !ins.has_value()) {
        return std::unexpected(std::move(ins.error()));
      }
      return tx_db.QueryScalar<std::int64_t>("SELECT count(*) FROM events;");
    });
    if (!written.has_value() || *written != 1) {
      std::cerr << "concurrent write failed\n";
      return 1;
    }
  }

  std::cout << "cpp23_embedded_quickstart: ok\n";
  return 0;
}
