#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "binary_formats_fuzz.hpp"
#include "modern_sqlite/api/sqlite3.h"

namespace modern_sqlite::fuzz {
namespace {

constexpr std::size_t kMaximumInputBytes = std::size_t{256} * 1024U;
constexpr std::size_t kMaximumRows = 64U;

void StepBounded(sqlite3* db, const char* sql) {
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK || stmt == nullptr) {
    return;
  }
  for (std::size_t row = 0U; row < kMaximumRows; ++row) {
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
      break;
    }
  }
  sqlite3_finalize(stmt);
}

void FuzzDeserialize(std::span<const std::uint8_t> payload) {
  sqlite3* db = nullptr;
  if (sqlite3_open(":memory:", &db) != SQLITE_OK || db == nullptr) {
    if (db != nullptr) {
      sqlite3_close(db);
    }
    return;
  }
  const auto sz = static_cast<sqlite3_int64>(payload.size());
  auto* copy = static_cast<unsigned char*>(
      sqlite3_malloc64(payload.empty() ? 1U : static_cast<sqlite3_uint64>(payload.size())));
  if (copy != nullptr) {
    if (!payload.empty()) {
      std::memcpy(copy, payload.data(), payload.size());
    }
    const unsigned int flags = static_cast<unsigned int>(SQLITE_DESERIALIZE_FREEONCLOSE) |
                               static_cast<unsigned int>(SQLITE_DESERIALIZE_RESIZEABLE);
    // Per SQLite's contract, SQLITE_DESERIALIZE_FREEONCLOSE takes ownership of `copy`
    // and frees it automatically even on error (except SQLITE_MISUSE on invalid db).
    const int rc = sqlite3_deserialize(db, "main", copy, sz, sz, flags);
    if (rc == SQLITE_MISUSE) {
      sqlite3_free(copy);
    } else if (rc == SQLITE_OK) {
      StepBounded(db, "PRAGMA quick_check;");
      StepBounded(db, "SELECT type, name, sql FROM sqlite_schema;");
      StepBounded(db, "PRAGMA integrity_check;");
    }
  }
  sqlite3_close(db);
}

void FuzzFts5ShadowAndQuery(std::span<const std::uint8_t> payload) {
  sqlite3* db = nullptr;
  if (sqlite3_open(":memory:", &db) != SQLITE_OK || db == nullptr) {
    if (db != nullptr) {
      sqlite3_close(db);
    }
    return;
  }
  if (sqlite3_exec(db,
                   "CREATE VIRTUAL TABLE ft USING fts5(title, body, prefix='2');"
                   "INSERT INTO ft(rowid, title, body) VALUES "
                   "(1, 'modern sqlite', 'btree wal mvcc fts5 lsm index'),"
                   "(2, 'jsonb codec', 'streaming rfc8259 parser binary format');",
                   nullptr, nullptr, nullptr) != SQLITE_OK) {
    sqlite3_close(db);
    return;
  }

  // 1. Fuzz FTS5 query parser directly with arbitrary text.
  {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT rowid, bm25(ft), highlight(ft, 0, '[', ']'), "
                           "snippet(ft, 1, '<', '>', '...', 4) FROM ft WHERE ft MATCH ?1;",
                           -1, &stmt, nullptr) == SQLITE_OK &&
        stmt != nullptr) {
      const std::size_t qlen = std::min<std::size_t>(payload.size(), 512U);
      const char* qptr = qlen == 0U ? "" : reinterpret_cast<const char*>(payload.data());
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      sqlite3_bind_text(stmt, 1, qptr, static_cast<int>(qlen), SQLITE_TRANSIENT);
      for (std::size_t row = 0U; row < kMaximumRows; ++row) {
        if (sqlite3_step(stmt) != SQLITE_ROW) {
          break;
        }
      }
      sqlite3_finalize(stmt);
    }
  }

  // 2. Corrupt FTS5 binary LSM shadow tables directly and run queries/maintenance.
  if (payload.size() >= 2U) {
    const unsigned int target_table = static_cast<unsigned int>(payload[0]) & 0x03U;
    const std::span<const std::uint8_t> blob = payload.subspan(1U);
    const char* update_sql = nullptr;
    if (target_table == 0U) {
      update_sql = "UPDATE ft_data SET block = ?1 WHERE id = (SELECT max(id) FROM ft_data);";
    } else if (target_table == 1U) {
      update_sql = "UPDATE ft_idx SET pgno = ?1 WHERE segid = (SELECT min(segid) FROM ft_idx);";
    } else if (target_table == 2U) {
      update_sql = "UPDATE ft_docsize SET sz = ?1 WHERE id = 1;";
    } else {
      update_sql = "UPDATE ft_data SET block = ?1 WHERE id = 10;";
    }
    sqlite3_stmt* upd = nullptr;
    if (sqlite3_prepare_v2(db, update_sql, -1, &upd, nullptr) == SQLITE_OK && upd != nullptr) {
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      sqlite3_bind_blob(upd, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
      sqlite3_step(upd);
      sqlite3_finalize(upd);
    }
    StepBounded(db, "SELECT rowid, bm25(ft) FROM ft WHERE ft MATCH 'sqlite OR lsm*';");
    StepBounded(db, "INSERT INTO ft(ft) VALUES('integrity-check');");
    StepBounded(db, "INSERT INTO ft(ft) VALUES('optimize');");
    StepBounded(db, "DELETE FROM ft WHERE rowid = 1;");
  }
  sqlite3_close(db);
}

}  // namespace

void RunFts5DeserializeFuzzInput(std::span<const std::uint8_t> input) {
  if (input.empty() || input.size() > kMaximumInputBytes) {
    return;
  }
  const unsigned int mode = static_cast<unsigned int>(input[0]) & 0x01U;
  const std::span<const std::uint8_t> payload = input.subspan(1U);
  if (mode == 0U) {
    FuzzDeserialize(payload);
  } else {
    FuzzFts5ShadowAndQuery(payload);
  }
}

}  // namespace modern_sqlite::fuzz
