#ifndef MODERN_SQLITE_CONNECTION_POOL_HPP_
#define MODERN_SQLITE_CONNECTION_POOL_HPP_

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "modern_sqlite/database.hpp"

namespace modern_sqlite {

struct ConnectionPoolOptions {
  std::size_t min_connections = 1U;
  std::size_t max_connections = 8U;
  std::chrono::milliseconds acquire_timeout{5000};
  DatabaseOptions database_options{
      .wal_mode = true,
      .busy_timeout = std::chrono::milliseconds{5000},
  };
  std::function<Status(Database&)> on_connect{};
};

class ConnectionPool;

class PooledConnection final {
 public:
  PooledConnection(const PooledConnection&) = delete;
  PooledConnection& operator=(const PooledConnection&) = delete;

  PooledConnection(PooledConnection&& other) noexcept
      : state_(std::move(other.state_)), db_(std::move(other.db_)) {
    other.db_.reset();
  }

  PooledConnection& operator=(PooledConnection&& other) noexcept {
    if (this != &other) {
      Release();
      state_ = std::move(other.state_);
      db_ = std::move(other.db_);
      other.db_.reset();
    }
    return *this;
  }

  ~PooledConnection() { Release(); }

  [[nodiscard]] bool valid() const noexcept { return db_.has_value() && db_->valid(); }
  [[nodiscard]] Database& database() noexcept { return detail::UnwrapChecked(db_); }
  [[nodiscard]] const Database& database() const noexcept { return detail::UnwrapChecked(db_); }
  [[nodiscard]] Database& operator*() noexcept { return database(); }
  [[nodiscard]] const Database& operator*() const noexcept { return database(); }
  [[nodiscard]] Database* operator->() noexcept { return &database(); }
  [[nodiscard]] const Database* operator->() const noexcept { return &database(); }

  void Release() noexcept;

 private:
  friend class ConnectionPool;

  struct PoolState;

  PooledConnection(std::shared_ptr<PoolState> state, Database db) noexcept
      : state_(std::move(state)), db_(std::move(db)) {}

  std::shared_ptr<PoolState> state_{};
  std::optional<Database> db_{};
};

struct PooledConnection::PoolState final {
  std::string path{};
  ConnectionPoolOptions options{};
  std::mutex mutex{};
  std::condition_variable cv{};
  std::vector<Database> idle{};
  std::size_t open_connections = 0U;
  bool closed = false;

  void ReleaseReservedSlot() noexcept {
    try {
      {
        const std::scoped_lock lock{mutex};
        if (open_connections > 0U) {
          --open_connections;
        }
      }
      cv.notify_one();
    } catch (...) {
      return;
    }
  }

  void ReturnOrDiscard(std::optional<Database> db) noexcept {
    if (!db.has_value()) {
      return;
    }
    bool reusable = db->valid() && !db->session().is_interrupted();
    if (reusable && !db->autocommit()) {
      try {
        const Status rb = db->Execute("ROLLBACK;");
        reusable = rb.has_value() && db->autocommit() && !db->session().is_interrupted();
      } catch (...) {
        reusable = false;
      }
    }
    std::optional<Database> discarded;
    try {
      {
        const std::scoped_lock lock{mutex};
        if (reusable && !closed) {
          try {
            idle.push_back(std::move(*db));
          } catch (...) {
            discarded = std::move(db);
            if (open_connections > 0U) {
              --open_connections;
            }
          }
        } else {
          discarded = std::move(db);
          if (open_connections > 0U) {
            --open_connections;
          }
        }
      }
      // Close discarded connection handles/locks before waking waiters.
      discarded.reset();
      cv.notify_one();
    } catch (...) {
      discarded.reset();
    }
  }
};

inline void PooledConnection::Release() noexcept {
  if (state_ != nullptr && db_.has_value()) {
    state_->ReturnOrDiscard(std::move(db_));
  }
  db_.reset();
  state_.reset();
}

class ConnectionPool final {
 public:
  [[nodiscard]] static Result<ConnectionPool> Create(std::string path,
                                                     ConnectionPoolOptions options = {}) {
    if (options.max_connections == 0U) {
      return std::unexpected(Error::Misuse("ConnectionPool max_connections must be at least 1"));
    }
    if (options.min_connections > options.max_connections) {
      return std::unexpected(
          Error::Misuse("ConnectionPool min_connections cannot exceed max_connections"));
    }
    if (path.empty() || (path == ":memory:" && options.max_connections > 1U)) {
      return std::unexpected(
          Error::Misuse("ConnectionPool with max_connections > 1 requires a file-backed path"));
    }
    try {
      auto state = std::make_shared<PooledConnection::PoolState>();
      state->path = std::move(path);
      state->options = std::move(options);
      state->idle.reserve(state->options.max_connections);

      for (std::size_t i = 0U; i < state->options.min_connections; ++i) {
        auto opened = OpenOne(*state);
        if (!opened.has_value()) {
          return std::unexpected(std::move(opened.error()));
        }
        state->idle.push_back(std::move(*opened));
        ++state->open_connections;
      }
      return ConnectionPool{std::move(state)};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  ConnectionPool(const ConnectionPool&) = delete;
  ConnectionPool& operator=(const ConnectionPool&) = delete;
  ConnectionPool(ConnectionPool&&) noexcept = default;

  ConnectionPool& operator=(ConnectionPool&& other) noexcept {
    if (this != &other) {
      Close();
      state_ = std::move(other.state_);
    }
    return *this;
  }

  ~ConnectionPool() { Close(); }

  void Close() noexcept {
    if (state_ == nullptr) {
      return;
    }
    std::vector<Database> to_close;
    try {
      {
        const std::scoped_lock lock{state_->mutex};
        state_->closed = true;
        to_close = std::move(state_->idle);
        state_->idle.clear();
        if (state_->open_connections >= to_close.size()) {
          state_->open_connections -= to_close.size();
        } else {
          state_->open_connections = 0U;
        }
      }
      to_close.clear();
      state_->cv.notify_all();
    } catch (...) {
      to_close.clear();
    }
  }

  [[nodiscard]] Result<PooledConnection> Acquire() {
    if (state_ == nullptr) {
      return std::unexpected(Error::Misuse("ConnectionPool is moved from"));
    }
    return Acquire(state_->options.acquire_timeout);
  }

  [[nodiscard]] Result<PooledConnection> Acquire(std::chrono::milliseconds timeout) {
    if (state_ == nullptr) {
      return std::unexpected(Error::Misuse("ConnectionPool is moved from"));
    }
    bool should_open = false;
    std::optional<Database> acquired;
    {
      std::unique_lock lock{state_->mutex};
      const auto ready = [&]() noexcept {
        return state_->closed || !state_->idle.empty() ||
               state_->open_connections < state_->options.max_connections;
      };
      if (!ready()) {
        if (timeout.count() <= 0) {
          return std::unexpected(Error::Busy("ConnectionPool acquire timed out"));
        }
        const auto now = std::chrono::steady_clock::now();
        const auto max_tp = (std::chrono::steady_clock::time_point::max)();
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(max_tp - now);
        if (timeout >= remaining_ms) {
          state_->cv.wait(lock, ready);
        } else if (!state_->cv.wait_until(lock, now + timeout, ready)) {
          return std::unexpected(Error::Busy("ConnectionPool acquire timed out"));
        }
      }
      if (state_->closed) {
        return std::unexpected(Error::Misuse("ConnectionPool is closed"));
      }
      if (!state_->idle.empty()) {
        acquired.emplace(std::move(state_->idle.back()));
        state_->idle.pop_back();
      } else {
        ++state_->open_connections;
        should_open = true;
      }
    }

    if (should_open) {
      struct ReservedSlotGuard final {
        PooledConnection::PoolState* state = nullptr;
        ~ReservedSlotGuard() {
          if (state != nullptr) {
            state->ReleaseReservedSlot();
          }
        }
      };
      ReservedSlotGuard slot_guard{state_.get()};
      auto opened = OpenOne(*state_);
      if (!opened.has_value()) {
        return std::unexpected(std::move(opened.error()));
      }
      slot_guard.state = nullptr;
      acquired.emplace(std::move(*opened));
    }

    return PooledConnection{state_, std::move(detail::UnwrapChecked(acquired))};
  }

  [[nodiscard]] std::size_t max_connections() const noexcept {
    return state_ == nullptr ? 0U : state_->options.max_connections;
  }

  [[nodiscard]] std::size_t open_connections() const {
    if (state_ == nullptr) {
      return 0U;
    }
    const std::scoped_lock lock{state_->mutex};
    return state_->open_connections;
  }

  [[nodiscard]] std::size_t idle_connections() const {
    if (state_ == nullptr) {
      return 0U;
    }
    const std::scoped_lock lock{state_->mutex};
    return state_->idle.size();
  }

 private:
  explicit ConnectionPool(std::shared_ptr<PooledConnection::PoolState> state) noexcept
      : state_(std::move(state)) {}

  [[nodiscard]] static Result<Database> OpenOne(const PooledConnection::PoolState& state) {
    auto db = Database::Open(state.path, state.options.database_options);
    if (!db.has_value()) {
      return std::unexpected(std::move(db.error()));
    }
    if (state.options.on_connect) {
      try {
        if (auto hook = state.options.on_connect(*db); !hook.has_value()) {
          return std::unexpected(std::move(hook.error()));
        }
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::exception& ex) {
        return std::unexpected(Error::Make(ErrorCode::Generic, ex.what()));
      } catch (...) {
        return std::unexpected(Error::Generic("ConnectionPool on_connect threw an exception"));
      }
    }
    return db;
  }

  std::shared_ptr<PooledConnection::PoolState> state_{};
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_CONNECTION_POOL_HPP_
