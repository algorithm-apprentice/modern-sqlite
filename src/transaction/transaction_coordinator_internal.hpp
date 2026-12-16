#ifndef MODERN_SQLITE_SRC_TRANSACTION_TRANSACTION_COORDINATOR_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_TRANSACTION_TRANSACTION_COORDINATOR_INTERNAL_HPP_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"

namespace modern_sqlite::transaction_detail {

[[nodiscard]] inline Error Misuse(std::string_view message) noexcept {
  return Error::Misuse(message);
}
[[nodiscard]] inline Error Generic(std::string_view message) noexcept {
  return Error::Generic(message);
}
[[nodiscard]] inline Error Format(std::string_view message) noexcept {
  return Error::Format(message);
}
[[nodiscard]] inline Error Internal(std::string_view message) noexcept {
  return Error::Internal(message);
}
[[nodiscard]] inline Error Busy(std::string_view message) noexcept { return Error::Busy(message); }
[[nodiscard]] inline Error SchemaChanged(std::string_view message) noexcept {
  return Error::SchemaChanged(message);
}
[[nodiscard]] inline Error TooLarge(std::string_view message) noexcept {
  return Error::TooLarge(message);
}
[[nodiscard]] inline Error CombineErrors(const Error& primary, const Error& cleanup,
                                         std::string_view context) noexcept {
  return primary.WithCleanupFailure(cleanup, context);
}
[[nodiscard]] inline bool EqualSavepointName(std::string_view left,
                                             std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}

enum class TerminalPhase : std::uint8_t {
  None,
  CommitAttempt,
  CommitCleanup,
  RollbackAttempt,
  RollbackCleanup,
};

struct ActiveStatement {
  std::uint64_t token = 0U;
  TransactionStatementOptions options{};
  bool implicit = true;
  bool epoch_ended = false;
  bool schema_changed = false;
  std::uint64_t writer_epoch = 0U;
  std::optional<JournalSavepointId> savepoint;
};

struct StatementSavepointEntry {
  std::uint64_t token;
  JournalSavepointId pager_id;
  bool released;
};

struct NamedSavepoint {
  std::string name;
  std::optional<JournalSavepointId> pager_id;
};

struct RollbackAttempt {
  std::optional<BtreeCursorTripMode> trip_mode;
  std::optional<Status> cursor_fence;
};

}  // namespace modern_sqlite::transaction_detail

#endif  // MODERN_SQLITE_SRC_TRANSACTION_TRANSACTION_COORDINATOR_INTERNAL_HPP_
