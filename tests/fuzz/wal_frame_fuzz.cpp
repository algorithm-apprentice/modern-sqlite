#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "binary_formats_fuzz.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::fuzz {
namespace {

constexpr std::size_t kMaximumInputBytes = std::size_t{256} * 1024U;
constexpr std::size_t kMaximumRows = 64U;

struct WalSeedBytes {
  std::vector<std::uint8_t> db{};
  std::vector<std::uint8_t> wal{};
  std::vector<std::uint8_t> shm{};
  bool ready = false;
};

[[nodiscard]] std::uint64_t CurrentProcessId() noexcept {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(::_getpid());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

[[nodiscard]] std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string{reinterpret_cast<const char*>(u8.data()), u8.size()};
}

[[nodiscard]] std::vector<std::uint8_t> ReadBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return {};
  }
  const std::streamoff end = in.tellg();
  if (end <= 0) {
    return {};
  }
  std::vector<std::uint8_t> out(static_cast<std::size_t>(end));
  in.seekg(0);
  in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(end));
  return in ? out : std::vector<std::uint8_t>{};
}

[[nodiscard]] bool WriteBytes(const std::filesystem::path& path,
                              std::span<const std::uint8_t> data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  if (!data.empty()) {
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
  }
  return static_cast<bool>(out);
}

class ScopedTempDir final {
 public:
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path(ec);
    if (ec) {
      return;
    }
    path_ = root / ("modern_sqlite_wal_fuzz_" + std::string{tag} + "_" +
                    std::to_string(CurrentProcessId()) + "_" + std::to_string(now) + "_" +
                    std::to_string(id));
    std::filesystem::remove_all(path_, ec);
    ec.clear();
    created_ = std::filesystem::create_directories(path_, ec) && !ec;
  }
  ~ScopedTempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  [[nodiscard]] bool valid() const noexcept { return created_; }
  [[nodiscard]] std::filesystem::path db_path() const { return path_ / "fuzz.db"; }
  [[nodiscard]] std::filesystem::path wal_path() const { return path_ / "fuzz.db-wal"; }
  [[nodiscard]] std::filesystem::path shm_path() const { return path_ / "fuzz.db-shm"; }

 private:
  std::filesystem::path path_{};
  bool created_ = false;
};

void ExecuteBounded(WriteSession& session, std::string_view sql) {
  auto prep = session.Prepare(Utf8View{sql});
  if (!prep.has_value() || !prep->statement.has_value()) {
    return;
  }
  WriteStatement& stmt = *prep->statement;
  for (std::size_t row = 0U; row < kMaximumRows; ++row) {
    const auto step = stmt.Step();
    if (!step.has_value() || *step == WriteStep::Done) {
      break;
    }
  }
  [[maybe_unused]] const Status fin = stmt.Finalize();
}

void ExecuteScript(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prep = session.Prepare(Utf8View{sql.substr(offset)});
    if (!prep.has_value()) {
      return;
    }
    if (auto& maybe_stmt = prep->statement; maybe_stmt.has_value()) {
      WriteStatement& stmt = *maybe_stmt;
      for (std::size_t row = 0U; row < kMaximumRows; ++row) {
        const auto step = stmt.Step();
        if (!step.has_value() || *step == WriteStep::Done) {
          break;
        }
      }
      [[maybe_unused]] const Status fin = stmt.Finalize();
    }
    if (prep->next_offset.value() == 0U) {
      break;
    }
    offset += prep->next_offset.value();
  }
}

[[nodiscard]] const WalSeedBytes& GetWalSeed() {
  static const WalSeedBytes kSeed = [] {
    WalSeedBytes seed;
    const ScopedTempDir dir{"seed"};
    if (!dir.valid()) {
      return seed;
    }
    const std::string db_utf8 = PathToUtf8(dir.db_path());
    auto reader = WriteSession::Open(db_utf8);
    if (!reader.has_value()) {
      return seed;
    }
    ExecuteScript(*reader,
                  "PRAGMA synchronous=OFF;"
                  "PRAGMA page_size=512;"
                  "PRAGMA journal_mode=WAL;"
                  "PRAGMA wal_autocheckpoint=0;"
                  "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);"
                  "INSERT INTO t VALUES (1, 'alpha'), (2, 'beta');");
    // Pin an active reader snapshot so -wal and -shm stay populated on disk while we snapshot them.
    auto hold = reader->Prepare(Utf8View{"SELECT id FROM t;"});
    if (!hold.has_value() || !hold->statement.has_value()) {
      return seed;
    }
    WriteStatement& hold_stmt = *hold->statement;
    [[maybe_unused]] const auto r1 = hold_stmt.Step();
    auto writer = WriteSession::Open(db_utf8);
    if (writer.has_value()) {
      ExecuteScript(*writer,
                    "PRAGMA synchronous=OFF;"
                    "PRAGMA wal_autocheckpoint=0;"
                    "INSERT INTO t VALUES (3, 'gamma'), (4, 'delta');"
                    "UPDATE t SET v = 'beta2' WHERE id = 2;");
    }
    seed.db = ReadBytes(dir.db_path());
    seed.wal = ReadBytes(dir.wal_path());
    seed.shm = ReadBytes(dir.shm_path());
    [[maybe_unused]] const auto fin = hold_stmt.Finalize();
    seed.ready = !seed.db.empty() && !seed.wal.empty();
    return seed;
  }();
  return kSeed;
}

void ApplyMutationPatch(std::vector<std::uint8_t>& target, std::span<const std::uint8_t> patch) {
  if (target.empty() || patch.size() < 3U) {
    return;
  }
  std::size_t pos = 0U;
  while (pos + 2U < patch.size()) {
    const std::size_t raw_off =
        (static_cast<std::size_t>(patch[pos]) << 8U) | static_cast<std::size_t>(patch[pos + 1U]);
    const std::size_t offset = raw_off % target.size();
    const auto mode = static_cast<unsigned int>(patch[pos + 2U]);
    pos += 3U;
    if ((mode & 0x03U) == 0U) {
      target[offset] ^= static_cast<std::uint8_t>(mode);
    } else if ((mode & 0x03U) == 1U) {
      const std::size_t len = std::min<std::size_t>(
          static_cast<std::size_t>((mode >> 2U) & 0x0FU) + 1U, patch.size() - pos);
      const std::size_t copy_len = std::min(len, target.size() - offset);
      if (copy_len > 0U) {
        std::memcpy(target.data() + offset, patch.data() + pos, copy_len);
      }
      pos += len;
    } else if ((mode & 0x03U) == 2U && target.size() > 32U) {
      target.resize(std::max<std::size_t>(1U, offset));
      break;
    } else {
      target[offset] = static_cast<std::uint8_t>(mode);
    }
  }
}

}  // namespace

void RunWalFrameFuzzInput(std::span<const std::uint8_t> input) {
  if (input.empty() || input.size() > kMaximumInputBytes) {
    return;
  }
  const WalSeedBytes& seed = GetWalSeed();
  if (!seed.ready) {
    return;
  }
  const ScopedTempDir dir{"run"};
  if (!dir.valid()) {
    return;
  }
  const auto selector = static_cast<unsigned int>(input[0]);
  const std::span<const std::uint8_t> payload = input.subspan(1U);

  const std::vector<std::uint8_t>& db = seed.db;
  std::vector<std::uint8_t> wal = seed.wal;
  std::vector<std::uint8_t> shm = seed.shm;

  const unsigned int mode = selector & 0x03U;
  if (mode == 0U) {
    // Mutate -wal directly (header, salt, frame headers, checksums, truncation).
    ApplyMutationPatch(wal, payload);
  } else if (mode == 1U) {
    // Mutate -shm (wal-index header, read marks, aPgno, aHash).
    ApplyMutationPatch(shm, payload);
  } else if (mode == 2U) {
    // Replace -wal wholesale with arbitrary fuzz bytes and drop -shm (forces full WAL recovery).
    wal.assign(payload.begin(), payload.end());
    shm.clear();
  } else {
    // Joint mutation of -wal and -shm.
    const std::size_t split = payload.size() / 2U;
    ApplyMutationPatch(wal, payload.subspan(0U, split));
    ApplyMutationPatch(shm, payload.subspan(split));
  }

  if (!WriteBytes(dir.db_path(), db)) {
    return;
  }
  if (!wal.empty() && !WriteBytes(dir.wal_path(), wal)) {
    return;
  }
  if (!shm.empty() && !WriteBytes(dir.shm_path(), shm)) {
    return;
  }

  auto opened = WriteSession::Open(PathToUtf8(dir.db_path()));
  if (!opened.has_value()) {
    return;
  }
  WriteSession& session = *opened;
  ExecuteBounded(session, "PRAGMA synchronous=OFF;");
  ExecuteBounded(session, "PRAGMA quick_check;");
  ExecuteBounded(session, "SELECT id, v FROM t ORDER BY id;");
  ExecuteBounded(session, "BEGIN CONCURRENT;");
  ExecuteBounded(session, "INSERT INTO t VALUES (99, 'fuzz');");
  if (!session.autocommit()) {
    ExecuteBounded(session, "ROLLBACK;");
  }
  ExecuteBounded(session, "PRAGMA wal_checkpoint(PASSIVE);");
}

}  // namespace modern_sqlite::fuzz
