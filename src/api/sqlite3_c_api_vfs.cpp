#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "sqlite3_c_api_internal.hpp"

namespace modern_sqlite::c_api_detail {
namespace {

constexpr std::int64_t kUnixEpochJulianMs = 210'866'760'000'000LL;
constexpr double kUnixEpochJulianDays = 2440587.5;
constexpr double kMsPerDay = 86'400'000.0;

[[nodiscard]] int MapVfsError(const Error& err, int fallback_rc = SQLITE_IOERR) noexcept {
  const int primary = MapErrorCode(err.code());
  return primary != SQLITE_OK ? primary : fallback_rc;
}

[[nodiscard]] Error ErrorFromVfsRc(int rc, std::string_view context) noexcept {
  try {
    if (auto mapped = Error::FromSqliteCode(rc, std::string{context}); mapped.has_value()) {
      return std::move(*mapped);
    }
    return Error::Create(ReverseErrorCode(rc), std::string{context});
  } catch (...) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] int ToSqliteLock(DatabaseLock lock) noexcept {
  switch (lock) {
    case DatabaseLock::None:
      return SQLITE_LOCK_NONE;
    case DatabaseLock::Shared:
      return SQLITE_LOCK_SHARED;
    case DatabaseLock::Reserved:
      return SQLITE_LOCK_RESERVED;
    case DatabaseLock::Pending:
      return SQLITE_LOCK_PENDING;
    case DatabaseLock::Exclusive:
      return SQLITE_LOCK_EXCLUSIVE;
  }
  return SQLITE_LOCK_NONE;
}

[[nodiscard]] DatabaseLock FromSqliteLock(int lock) noexcept {
  switch (lock) {
    case SQLITE_LOCK_SHARED:
      return DatabaseLock::Shared;
    case SQLITE_LOCK_RESERVED:
      return DatabaseLock::Reserved;
    case SQLITE_LOCK_PENDING:
      return DatabaseLock::Pending;
    case SQLITE_LOCK_EXCLUSIVE:
      return DatabaseLock::Exclusive;
    default:
      return DatabaseLock::None;
  }
}

[[nodiscard]] constexpr unsigned int ToMask(int flag) noexcept {
  return static_cast<unsigned int>(flag);
}

[[nodiscard]] int ToSqliteIocap(DeviceCharacteristics dc) noexcept {
  unsigned int bits = 0U;
  if (dc.Has(DeviceCapability::Atomic)) bits |= ToMask(SQLITE_IOCAP_ATOMIC);
  if (dc.Has(DeviceCapability::Atomic512)) bits |= ToMask(SQLITE_IOCAP_ATOMIC512);
  if (dc.Has(DeviceCapability::Atomic1K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC1K);
  if (dc.Has(DeviceCapability::Atomic2K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC2K);
  if (dc.Has(DeviceCapability::Atomic4K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC4K);
  if (dc.Has(DeviceCapability::Atomic8K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC8K);
  if (dc.Has(DeviceCapability::Atomic16K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC16K);
  if (dc.Has(DeviceCapability::Atomic32K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC32K);
  if (dc.Has(DeviceCapability::Atomic64K)) bits |= ToMask(SQLITE_IOCAP_ATOMIC64K);
  if (dc.Has(DeviceCapability::SafeAppend)) bits |= ToMask(SQLITE_IOCAP_SAFE_APPEND);
  if (dc.Has(DeviceCapability::Sequential)) bits |= ToMask(SQLITE_IOCAP_SEQUENTIAL);
  if (dc.Has(DeviceCapability::UndeletableWhenOpen)) {
    bits |= ToMask(SQLITE_IOCAP_UNDELETABLE_WHEN_OPEN);
  }
  if (dc.Has(DeviceCapability::PowersafeOverwrite)) {
    bits |= ToMask(SQLITE_IOCAP_POWERSAFE_OVERWRITE);
  }
  if (dc.Has(DeviceCapability::Immutable)) bits |= ToMask(SQLITE_IOCAP_IMMUTABLE);
  if (dc.Has(DeviceCapability::BatchAtomic)) bits |= ToMask(SQLITE_IOCAP_BATCH_ATOMIC);
  if (dc.Has(DeviceCapability::SubpageRead)) bits |= ToMask(SQLITE_IOCAP_SUBPAGE_READ);
  return static_cast<int>(bits);
}

[[nodiscard]] DeviceCharacteristics FromSqliteIocap(int iocap) noexcept {
  const auto bits = static_cast<unsigned int>(iocap);
  DeviceCharacteristics dc;
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC)) != 0U) dc = dc.With(DeviceCapability::Atomic);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC512)) != 0U) dc = dc.With(DeviceCapability::Atomic512);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC1K)) != 0U) dc = dc.With(DeviceCapability::Atomic1K);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC2K)) != 0U) dc = dc.With(DeviceCapability::Atomic2K);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC4K)) != 0U) dc = dc.With(DeviceCapability::Atomic4K);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC8K)) != 0U) dc = dc.With(DeviceCapability::Atomic8K);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC16K)) != 0U) dc = dc.With(DeviceCapability::Atomic16K);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC32K)) != 0U) dc = dc.With(DeviceCapability::Atomic32K);
  if ((bits & ToMask(SQLITE_IOCAP_ATOMIC64K)) != 0U) dc = dc.With(DeviceCapability::Atomic64K);
  if ((bits & ToMask(SQLITE_IOCAP_SAFE_APPEND)) != 0U) dc = dc.With(DeviceCapability::SafeAppend);
  if ((bits & ToMask(SQLITE_IOCAP_SEQUENTIAL)) != 0U) dc = dc.With(DeviceCapability::Sequential);
  if ((bits & ToMask(SQLITE_IOCAP_UNDELETABLE_WHEN_OPEN)) != 0U) {
    dc = dc.With(DeviceCapability::UndeletableWhenOpen);
  }
  if ((bits & ToMask(SQLITE_IOCAP_POWERSAFE_OVERWRITE)) != 0U) {
    dc = dc.With(DeviceCapability::PowersafeOverwrite);
  }
  if ((bits & ToMask(SQLITE_IOCAP_IMMUTABLE)) != 0U) dc = dc.With(DeviceCapability::Immutable);
  if ((bits & ToMask(SQLITE_IOCAP_BATCH_ATOMIC)) != 0U) dc = dc.With(DeviceCapability::BatchAtomic);
  if ((bits & ToMask(SQLITE_IOCAP_SUBPAGE_READ)) != 0U) dc = dc.With(DeviceCapability::SubpageRead);
  return dc;
}

#if defined(_WIN32)
constexpr const char* kBuiltinVfsName = "win32";
#else
constexpr const char* kBuiltinVfsName = "unix";
#endif

// ============================================================================
// Built-in default sqlite3_vfs wrapping modern_sqlite::NativeVfs
// ============================================================================

struct BuiltinOsFile {
  sqlite3_file base;
  std::uint64_t handle;
};

struct BuiltinFileTable {
  std::mutex mutex{};
  std::uint64_t next_id = 1U;
  std::unordered_map<std::uint64_t, std::shared_ptr<File>> files{};

  [[nodiscard]] std::uint64_t Insert(std::unique_ptr<File> file) {
    const std::scoped_lock lock{mutex};
    const std::uint64_t id = next_id++;
    files.emplace(id, std::shared_ptr<File>{std::move(file)});
    return id;
  }

  [[nodiscard]] std::shared_ptr<File> Lookup(std::uint64_t id) {
    const std::scoped_lock lock{mutex};
    const auto it = files.find(id);
    return it != files.end() ? it->second : std::shared_ptr<File>{};
  }

  void Erase(std::uint64_t id) {
    const std::scoped_lock lock{mutex};
    files.erase(id);
  }
};

[[nodiscard]] BuiltinFileTable& GlobalBuiltinFiles() {
  static BuiltinFileTable table;
  return table;
}

[[nodiscard]] NativeVfs& GlobalNativeVfs() noexcept {
  static NativeVfs vfs;
  return vfs;
}

[[nodiscard]] std::shared_ptr<File> LookupBuiltinFile(const sqlite3_file* pFile) {
  if (pFile == nullptr) {
    return {};
  }
  const auto* const bf = reinterpret_cast<const BuiltinOsFile*>(pFile);
  return GlobalBuiltinFiles().Lookup(bf->handle);
}

int BuiltinClose(sqlite3_file* pFile) noexcept {
  if (pFile == nullptr) {
    return SQLITE_OK;
  }
  try {
    auto* const bf = reinterpret_cast<BuiltinOsFile*>(pFile);
    GlobalBuiltinFiles().Erase(bf->handle);
    bf->handle = 0U;
    bf->base.pMethods = nullptr;
    return SQLITE_OK;
  } catch (...) {
    return SQLITE_IOERR_CLOSE;
  }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters,misc-const-correctness)
int BuiltinRead(sqlite3_file* pFile, void* zBuf, int iAmt, sqlite3_int64 iOfst) noexcept {
  if (iAmt <= 0) {
    return SQLITE_OK;
  }
  if (zBuf == nullptr || iOfst < 0) {
    return SQLITE_IOERR_READ;
  }
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_READ;
    }
    const auto dst = MutableByteView{static_cast<std::byte*>(zBuf), static_cast<std::size_t>(iAmt)};
    const auto res = file->ReadAt(dst, FileOffset{static_cast<std::uint64_t>(iOfst)});
    if (!res.has_value()) {
      return MapVfsError(res.error(), SQLITE_IOERR_READ);
    }
    if (!res->complete()) {
      const std::size_t got = res->bytes_read().value();
      if (got < dst.size()) {
        std::memset(static_cast<unsigned char*>(zBuf) + got, 0, dst.size() - got);
      }
      return SQLITE_IOERR_SHORT_READ;
    }
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_READ;
  }
}

int BuiltinWrite(sqlite3_file* pFile, const void* zBuf, int iAmt, sqlite3_int64 iOfst) noexcept {
  if (iAmt <= 0) {
    return SQLITE_OK;
  }
  if (zBuf == nullptr || iOfst < 0) {
    return SQLITE_IOERR_WRITE;
  }
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_WRITE;
    }
    const auto src = ByteView{static_cast<const std::byte*>(zBuf), static_cast<std::size_t>(iAmt)};
    const auto st = file->WriteAt(src, FileOffset{static_cast<std::uint64_t>(iOfst)});
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR_WRITE);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_WRITE;
  }
}

int BuiltinTruncate(sqlite3_file* pFile, sqlite3_int64 size) noexcept {
  if (size < 0) {
    return SQLITE_IOERR_TRUNCATE;
  }
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_TRUNCATE;
    }
    const auto st = file->Truncate(FileSize{static_cast<std::uint64_t>(size)});
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR_TRUNCATE);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_TRUNCATE;
  }
}

int BuiltinSync(sqlite3_file* pFile, int flags) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_FSYNC;
    }
    const auto uflags = static_cast<unsigned int>(flags);
    const SyncOptions opts{
        .mode = ((uflags & 0x0FU) == ToMask(SQLITE_SYNC_FULL)) ? SyncMode::Full : SyncMode::Normal,
        .data_only = (uflags & ToMask(SQLITE_SYNC_DATAONLY)) != 0U,
    };
    const auto st = file->Sync(opts);
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR_FSYNC);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_FSYNC;
  }
}

int BuiltinFileSize(sqlite3_file* pFile, sqlite3_int64* pSize) noexcept {
  if (pSize == nullptr) {
    return SQLITE_IOERR_FSTAT;
  }
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_FSTAT;
    }
    const auto sz = file->Size();
    if (!sz.has_value()) {
      return MapVfsError(sz.error(), SQLITE_IOERR_FSTAT);
    }
    *pSize = static_cast<sqlite3_int64>(sz->value());
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_FSTAT;
  }
}

int BuiltinLock(sqlite3_file* pFile, int lock) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_LOCK;
    }
    const DatabaseLock target = FromSqliteLock(lock);
    if (target == DatabaseLock::None || target == DatabaseLock::Pending) {
      return SQLITE_OK;
    }
    const auto st = file->Lock(target);
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR_LOCK);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_LOCK;
  }
}

int BuiltinUnlock(sqlite3_file* pFile, int lock) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_UNLOCK;
    }
    const DatabaseLock target = FromSqliteLock(lock);
    if (target != DatabaseLock::None && target != DatabaseLock::Shared) {
      return SQLITE_OK;
    }
    const auto st = file->Unlock(target);
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR_UNLOCK);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_UNLOCK;
  }
}

int BuiltinCheckReservedLock(sqlite3_file* pFile, int* pResOut) noexcept {
  if (pResOut == nullptr) {
    return SQLITE_IOERR_CHECKRESERVEDLOCK;
  }
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_CHECKRESERVEDLOCK;
    }
    const auto res = file->HasReservedLock();
    if (!res.has_value()) {
      return MapVfsError(res.error(), SQLITE_IOERR_CHECKRESERVEDLOCK);
    }
    *pResOut = *res ? 1 : 0;
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_CHECKRESERVEDLOCK;
  }
}

int BuiltinFileControl(sqlite3_file* pFile, int op, void* pArg) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_NOTFOUND;
    }
    if (op == SQLITE_FCNTL_LOCKSTATE && pArg != nullptr) {
      *static_cast<int*>(pArg) = ToSqliteLock(file->current_lock().value_or(DatabaseLock::None));
      return SQLITE_OK;
    }
    if (op == SQLITE_FCNTL_HAS_MOVED && pArg != nullptr) {
      *static_cast<int*>(pArg) = 0;
      return SQLITE_OK;
    }
    if (op == SQLITE_FCNTL_VFSNAME && pArg != nullptr) {
      auto** const pz = static_cast<char**>(pArg);
      char* const prev = *pz;
      *pz = prev != nullptr ? sqlite3_mprintf("%s/%s", prev, kBuiltinVfsName)
                            : sqlite3_mprintf("%s", kBuiltinVfsName);
      sqlite3_free(prev);
      return *pz != nullptr ? SQLITE_OK : SQLITE_NOMEM;
    }
    if (op == SQLITE_FCNTL_SIZE_HINT || op == SQLITE_FCNTL_CHUNK_SIZE ||
        op == SQLITE_FCNTL_PERSIST_WAL || op == SQLITE_FCNTL_POWERSAFE_OVERWRITE) {
      return SQLITE_OK;
    }
    return SQLITE_NOTFOUND;
  } catch (...) {
    return SQLITE_NOMEM;
  }
}

int BuiltinSectorSize(sqlite3_file* pFile) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return 4096;
    }
    const auto props = file->Properties();
    if (!props.has_value() || props->sector_size.value() == 0U) {
      return 4096;
    }
    return static_cast<int>(props->sector_size.value());
  } catch (...) {
    return 4096;
  }
}

int BuiltinDeviceCharacteristics(sqlite3_file* pFile) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return 0;
    }
    const auto props = file->Properties();
    return props.has_value() ? ToSqliteIocap(props->device_characteristics) : 0;
  } catch (...) {
    return 0;
  }
}

int BuiltinShmMap(sqlite3_file* pFile, int iPg, int pgsz, int bExtend,
                  void volatile** pp) noexcept {
  if (pp == nullptr || iPg < 0 || pgsz <= 0) {
    return SQLITE_IOERR_SHMMAP;
  }
  *pp = nullptr;
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_SHMMAP;
    }
    const auto mapped = file->MapSharedMemory(
        SharedMemoryRegionIndex{static_cast<std::uint32_t>(iPg)},
        ByteCount{static_cast<std::size_t>(pgsz)},
        bExtend != 0 ? SharedMemoryMapMode::Extend : SharedMemoryMapMode::ExistingOnly);
    if (!mapped.has_value()) {
      return MapVfsError(mapped.error(), SQLITE_IOERR_SHMMAP);
    }
    if (mapped->has_value()) {
      *pp = (*mapped)->data();
    }
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_SHMMAP;
  }
}

int BuiltinShmLock(sqlite3_file* pFile, int offset, int n, int flags) noexcept {
  if (offset < 0 || n <= 0 || offset > SQLITE_SHM_NLOCK || n > SQLITE_SHM_NLOCK - offset) {
    return SQLITE_IOERR_SHMLOCK;
  }
  const auto uflags = static_cast<unsigned int>(flags);
  constexpr unsigned int kValidShmMask = ToMask(SQLITE_SHM_LOCK) | ToMask(SQLITE_SHM_UNLOCK) |
                                         ToMask(SQLITE_SHM_SHARED) | ToMask(SQLITE_SHM_EXCLUSIVE);
  const bool has_lock = (uflags & ToMask(SQLITE_SHM_LOCK)) != 0U;
  const bool has_unlock = (uflags & ToMask(SQLITE_SHM_UNLOCK)) != 0U;
  const bool has_shared = (uflags & ToMask(SQLITE_SHM_SHARED)) != 0U;
  const bool has_exclusive = (uflags & ToMask(SQLITE_SHM_EXCLUSIVE)) != 0U;
  if ((uflags & ~kValidShmMask) != 0U || has_lock == has_unlock || has_shared == has_exclusive) {
    return SQLITE_IOERR_SHMLOCK;
  }
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_IOERR_SHMLOCK;
    }
    const auto op = has_lock ? SharedMemoryLockOperation::Lock : SharedMemoryLockOperation::Unlock;
    const auto mode =
        has_exclusive ? SharedMemoryLockMode::Exclusive : SharedMemoryLockMode::Shared;
    const auto st = file->LockSharedMemory(
        SharedMemoryLockRange{
            .offset = static_cast<std::uint8_t>(offset),
            .count = static_cast<std::uint8_t>(n),
        },
        op, mode);
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR_SHMLOCK);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_SHMLOCK;
  }
}

void BuiltinShmBarrier(sqlite3_file* pFile) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file != nullptr) {
      file->SharedMemoryBarrier();
    }
  } catch (...) {
    return;
  }
}

int BuiltinShmUnmap(sqlite3_file* pFile, int deleteFlag) noexcept {
  try {
    const auto file = LookupBuiltinFile(pFile);
    if (file == nullptr) {
      return SQLITE_OK;
    }
    const auto st = file->UnmapSharedMemory(deleteFlag != 0 ? SharedMemoryUnmapMode::Delete
                                                            : SharedMemoryUnmapMode::Keep);
    return st.has_value() ? SQLITE_OK : MapVfsError(st.error(), SQLITE_IOERR);
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR;
  }
}
// NOLINTEND(bugprone-easily-swappable-parameters,misc-const-correctness)

const sqlite3_io_methods kBuiltinIoMethods = {
    .iVersion = 2,
    .xClose = BuiltinClose,
    .xRead = BuiltinRead,
    .xWrite = BuiltinWrite,
    .xTruncate = BuiltinTruncate,
    .xSync = BuiltinSync,
    .xFileSize = BuiltinFileSize,
    .xLock = BuiltinLock,
    .xUnlock = BuiltinUnlock,
    .xCheckReservedLock = BuiltinCheckReservedLock,
    .xFileControl = BuiltinFileControl,
    .xSectorSize = BuiltinSectorSize,
    .xDeviceCharacteristics = BuiltinDeviceCharacteristics,
    .xShmMap = BuiltinShmMap,
    .xShmLock = BuiltinShmLock,
    .xShmBarrier = BuiltinShmBarrier,
    .xShmUnmap = BuiltinShmUnmap,
    .xFetch = nullptr,
    .xUnfetch = nullptr,
};

[[nodiscard]] FileKind FileKindFromOpenFlags(unsigned int uflags) noexcept {
  if ((uflags & ToMask(SQLITE_OPEN_TEMP_DB)) != 0U) return FileKind::TemporaryDatabase;
  if ((uflags & ToMask(SQLITE_OPEN_TRANSIENT_DB)) != 0U) return FileKind::TransientDatabase;
  if ((uflags & ToMask(SQLITE_OPEN_MAIN_JOURNAL)) != 0U) return FileKind::MainJournal;
  if ((uflags & ToMask(SQLITE_OPEN_TEMP_JOURNAL)) != 0U) return FileKind::TemporaryJournal;
  if ((uflags & ToMask(SQLITE_OPEN_SUBJOURNAL)) != 0U) return FileKind::Subjournal;
  if ((uflags & ToMask(SQLITE_OPEN_SUPER_JOURNAL)) != 0U) return FileKind::SuperJournal;
  if ((uflags & ToMask(SQLITE_OPEN_WAL)) != 0U) return FileKind::WriteAheadLog;
  return FileKind::MainDatabase;
}

int BuiltinVfsOpen(sqlite3_vfs*, sqlite3_filename zName, sqlite3_file* pFile, int flags,
                   int* pOutFlags) noexcept {
  if (pFile == nullptr) {
    return SQLITE_MISUSE;
  }
  auto* const bf = reinterpret_cast<BuiltinOsFile*>(pFile);
  bf->base.pMethods = nullptr;
  bf->handle = 0U;

  try {
    const auto uflags = static_cast<unsigned int>(flags);
    const bool readonly = (uflags & ToMask(SQLITE_OPEN_READONLY)) != 0U;
    const bool pathless = zName == nullptr || zName[0] == '\0';
    const FileOpenOptions opts{
        .kind = pathless ? FileKind::TransientDatabase : FileKindFromOpenFlags(uflags),
        .access = readonly ? FileAccessMode::ReadOnly : FileAccessMode::ReadWrite,
        .create = pathless || (uflags & ToMask(SQLITE_OPEN_CREATE)) != 0U,
        .exclusive_create = pathless || (uflags & ToMask(SQLITE_OPEN_EXCLUSIVE)) != 0U,
        .delete_on_close = pathless || (uflags & ToMask(SQLITE_OPEN_DELETEONCLOSE)) != 0U,
        .allow_read_only_fallback = !readonly && !pathless &&
                                    (uflags & ToMask(SQLITE_OPEN_MAIN_DB)) != 0U &&
                                    (uflags & ToMask(SQLITE_OPEN_EXCLUSIVE)) == 0U &&
                                    (uflags & ToMask(SQLITE_OPEN_DELETEONCLOSE)) == 0U,
        .no_follow = (uflags & ToMask(SQLITE_OPEN_NOFOLLOW)) != 0U,
    };
    const std::optional<std::string_view> path =
        pathless ? std::nullopt : std::optional<std::string_view>{std::string_view{zName}};
    auto opened = GlobalNativeVfs().Open(path, opts);
    if (!opened.has_value()) {
      return MapVfsError(opened.error(), SQLITE_CANTOPEN);
    }
    bf->handle = GlobalBuiltinFiles().Insert(std::move(opened->file));
    bf->base.pMethods = &kBuiltinIoMethods;
    if (pOutFlags != nullptr) {
      unsigned int out = uflags;
      if (opened->access == FileAccessMode::ReadOnly) {
        out = (out & ~static_cast<unsigned int>(SQLITE_OPEN_READWRITE)) |
              static_cast<unsigned int>(SQLITE_OPEN_READONLY);
      }
      *pOutFlags = static_cast<int>(out);
    }
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_NOMEM;
  } catch (...) {
    return SQLITE_CANTOPEN;
  }
}

int BuiltinVfsDelete(sqlite3_vfs*, const char* zName, int syncDir) noexcept {
  if (zName == nullptr || zName[0] == '\0') {
    return SQLITE_IOERR_DELETE;
  }
  try {
    const auto st =
        GlobalNativeVfs().Delete(zName, syncDir != 0 ? DirectorySync::Yes : DirectorySync::No);
    if (!st.has_value()) {
      if (st.error().code() == ErrorCode::NotFound) {
        return SQLITE_IOERR_DELETE_NOENT;
      }
      return MapVfsError(st.error(), SQLITE_IOERR_DELETE);
    }
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_DELETE;
  }
}

int BuiltinVfsAccess(sqlite3_vfs*, const char* zName, int flags, int* pResOut) noexcept {
  if (pResOut == nullptr) {
    return SQLITE_IOERR_ACCESS;
  }
  *pResOut = 0;
  if (zName == nullptr || zName[0] == '\0') {
    return SQLITE_OK;
  }
  try {
    FileAccessQuery q = FileAccessQuery::Exists;
    if (flags == SQLITE_ACCESS_READWRITE) {
      q = FileAccessQuery::ReadWrite;
    } else if (flags == SQLITE_ACCESS_READ) {
      q = FileAccessQuery::Read;
    }
    const auto res = GlobalNativeVfs().Access(zName, q);
    if (!res.has_value()) {
      return MapVfsError(res.error(), SQLITE_IOERR_ACCESS);
    }
    *pResOut = *res ? 1 : 0;
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_IOERR_NOMEM;
  } catch (...) {
    return SQLITE_IOERR_ACCESS;
  }
}

int BuiltinVfsFullPathname(sqlite3_vfs*, const char* zName, int nOut, char* zOut) noexcept {
  if (zName == nullptr || zOut == nullptr || nOut <= 0) {
    return SQLITE_CANTOPEN;
  }
  try {
    const auto full = GlobalNativeVfs().FullPath(zName);
    if (!full.has_value()) {
      return MapVfsError(full.error(), SQLITE_CANTOPEN);
    }
    if (full->size() + 1U > static_cast<std::size_t>(nOut)) {
      return SQLITE_CANTOPEN;
    }
    std::memcpy(zOut, full->data(), full->size());
    zOut[full->size()] = '\0';
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_NOMEM;
  } catch (...) {
    return SQLITE_CANTOPEN;
  }
}

int BuiltinVfsRandomness(sqlite3_vfs*, int nByte, char* zOut) noexcept {
  if (nByte <= 0 || zOut == nullptr) {
    return 0;
  }
  try {
    const auto st = GlobalNativeVfs().RandomBytes(
        MutableByteView{reinterpret_cast<std::byte*>(zOut), static_cast<std::size_t>(nByte)});
    return st.has_value() ? nByte : 0;
  } catch (...) {
    return 0;
  }
}

int BuiltinVfsSleep(sqlite3_vfs*, int microseconds) noexcept {
  if (microseconds <= 0) {
    return 0;
  }
  try {
    const auto slept = GlobalNativeVfs().SleepFor(std::chrono::microseconds{microseconds});
    return slept.has_value() ? static_cast<int>(slept->count()) : microseconds;
  } catch (...) {
    return microseconds;
  }
}

int BuiltinVfsCurrentTimeInt64(sqlite3_vfs*, sqlite3_int64* piNow) noexcept {
  if (piNow == nullptr) {
    return SQLITE_ERROR;
  }
  try {
    const auto now = GlobalNativeVfs().CurrentTime();
    if (!now.has_value()) {
      return MapVfsError(now.error(), SQLITE_ERROR);
    }
    const auto unix_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now->time_since_epoch()).count();
    *piNow = unix_ms + kUnixEpochJulianMs;
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_NOMEM;
  } catch (...) {
    return SQLITE_ERROR;
  }
}

int BuiltinVfsCurrentTime(sqlite3_vfs* pVfs, double* prNow) noexcept {
  if (prNow == nullptr) {
    return SQLITE_ERROR;
  }
  sqlite3_int64 ms = 0;
  const int rc = BuiltinVfsCurrentTimeInt64(pVfs, &ms);
  if (rc != SQLITE_OK) {
    return rc;
  }
  *prNow = static_cast<double>(ms) / kMsPerDay;
  return SQLITE_OK;
}

int BuiltinVfsGetLastError(sqlite3_vfs*, int nBuf, char* zBuf) noexcept {
  if (zBuf != nullptr && nBuf > 0) {
    zBuf[0] = '\0';
  }
  return 0;
}

sqlite3_vfs g_builtin_vfs = {
    .iVersion = 2,
    .szOsFile = static_cast<int>(sizeof(BuiltinOsFile)),
    .mxPathname = 512,
    .pNext = nullptr,
    .zName = kBuiltinVfsName,
    .pAppData = nullptr,
    .xOpen = BuiltinVfsOpen,
    .xDelete = BuiltinVfsDelete,
    .xAccess = BuiltinVfsAccess,
    .xFullPathname = BuiltinVfsFullPathname,
    .xDlOpen = BuiltinVfsDlOpen,
    .xDlError = BuiltinVfsDlError,
    .xDlSym = BuiltinVfsDlSym,
    .xDlClose = BuiltinVfsDlClose,
    .xRandomness = BuiltinVfsRandomness,
    .xSleep = BuiltinVfsSleep,
    .xCurrentTime = BuiltinVfsCurrentTime,
    .xGetLastError = BuiltinVfsGetLastError,
    .xCurrentTimeInt64 = BuiltinVfsCurrentTimeInt64,
    .xSetSystemCall = nullptr,
    .xGetSystemCall = nullptr,
    .xNextSystemCall = nullptr,
};

std::mutex g_vfs_mutex;
sqlite3_vfs* g_vfs_head = nullptr;
bool g_builtin_registered = false;

void EnsureBuiltinVfsRegisteredLocked() noexcept {
  if (!g_builtin_registered) {
    g_builtin_vfs.mxPathname = static_cast<int>(
        std::min<std::size_t>(GlobalNativeVfs().MaximumPathLength().value(), 4096U));
    g_builtin_vfs.pNext = g_vfs_head;
    g_vfs_head = &g_builtin_vfs;
    g_builtin_registered = true;
  }
}

void UnlinkVfsLocked(sqlite3_vfs* target) noexcept {
  sqlite3_vfs** pp = &g_vfs_head;
  while (*pp != nullptr) {
    if (*pp == target) {
      *pp = target->pNext;
      target->pNext = nullptr;
      return;
    }
    pp = &((*pp)->pNext);
  }
}

// ============================================================================
// CAbiFileAdapter & CAbiVfsAdapter: bridge custom sqlite3_vfs -> modern_sqlite::Vfs
// ============================================================================

struct CFreeDeleter {
  void operator()(void* ptr) const noexcept { std::free(ptr); }
};

class CAbiFileAdapter final : public File {
 public:
  explicit CAbiFileAdapter(std::size_t os_file_size, std::string opened_uri_buf,
                           std::string_view database_path,
                           std::shared_ptr<CAbiMainFileSlot> main_slot = {})
      : storage_(std::calloc(1U, std::max(os_file_size, sizeof(sqlite3_file)))),
        opened_uri_buf_(std::move(opened_uri_buf)),
        main_slot_(std::move(main_slot)) {
    if (storage_ == nullptr) {
      throw std::bad_alloc{};
    }
    ::new (storage_.get()) sqlite3_file{.pMethods = nullptr};
    if (!opened_uri_buf_.empty()) {
      RegisterUriFilename(opened_uri_buf_.c_str(), opened_uri_buf_.size(), database_path);
      uri_registered_ = true;
    }
  }

  ~CAbiFileAdapter() override { CloseIfOpen(); }

  [[nodiscard]] const char* opened_zname() const noexcept {
    return opened_uri_buf_.empty() ? nullptr : opened_uri_buf_.c_str();
  }

  void PublishMainFile() noexcept {
    if (main_slot_ != nullptr) {
      const std::scoped_lock lock{main_slot_->mutex};
      main_slot_->file = c_file();
    }
  }

  [[nodiscard]] sqlite3_file* c_file() noexcept {
    return static_cast<sqlite3_file*>(storage_.get());
  }
  [[nodiscard]] const sqlite3_file* c_file() const noexcept {
    return static_cast<const sqlite3_file*>(storage_.get());
  }

  void CloseIfOpen() noexcept {
    if (main_slot_ != nullptr) {
      const std::scoped_lock lock{main_slot_->mutex};
      if (main_slot_->file == c_file()) {
        main_slot_->file = nullptr;
      }
    }
    sqlite3_file* const f = c_file();
    if (f->pMethods != nullptr && f->pMethods->xClose != nullptr) {
      [[maybe_unused]] const int rc = f->pMethods->xClose(f);
      f->pMethods = nullptr;
    }
    if (uri_registered_) {
      UnregisterUriFilename(opened_uri_buf_.c_str());
      uri_registered_ = false;
    }
  }

 protected:
  Result<ByteCount> DoReadAt(MutableByteView destination, FileOffset offset) override {
    if (destination.empty()) {
      return ByteCount{0U};
    }
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xRead == nullptr) {
      return std::unexpected(Error::Io("custom VFS file has no xRead"));
    }
    if (destination.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()) ||
        offset.value() > static_cast<std::uint64_t>((std::numeric_limits<sqlite3_int64>::max)())) {
      return std::unexpected(Error::TooLarge("read request exceeds sqlite3_file limits"));
    }
    const int rc = f->pMethods->xRead(f, destination.data(), static_cast<int>(destination.size()),
                                      static_cast<sqlite3_int64>(offset.value()));
    if (rc == SQLITE_OK) {
      return ByteCount{destination.size()};
    }
    if (rc == SQLITE_IOERR_SHORT_READ) {
      const auto sz = DoSize();
      if (!sz.has_value()) {
        return ByteCount{0U};
      }
      if (sz->value() <= offset.value()) {
        return ByteCount{0U};
      }
      const std::uint64_t avail = sz->value() - offset.value();
      const std::size_t actual =
          static_cast<std::size_t>(std::min<std::uint64_t>(avail, destination.size() - 1U));
      return ByteCount{actual};
    }
    return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xRead failed"));
  }

  Status DoWriteAt(ByteView source, FileOffset offset) override {
    if (source.empty()) {
      return {};
    }
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xWrite == nullptr) {
      return std::unexpected(Error::Io("custom VFS file has no xWrite"));
    }
    if (source.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()) ||
        offset.value() > static_cast<std::uint64_t>((std::numeric_limits<sqlite3_int64>::max)())) {
      return std::unexpected(Error::TooLarge("write request exceeds sqlite3_file limits"));
    }
    const int rc = f->pMethods->xWrite(f, source.data(), static_cast<int>(source.size()),
                                       static_cast<sqlite3_int64>(offset.value()));
    return rc == SQLITE_OK ? Status{}
                           : std::unexpected(ErrorFromVfsRc(rc, "custom VFS xWrite failed"));
  }

  Status DoTruncate(FileSize size) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xTruncate == nullptr) {
      return std::unexpected(Error::Io("custom VFS file has no xTruncate"));
    }
    if (size.value() > static_cast<std::uint64_t>((std::numeric_limits<sqlite3_int64>::max)())) {
      return std::unexpected(Error::TooLarge("truncate size exceeds sqlite3_int64"));
    }
    const int rc = f->pMethods->xTruncate(f, static_cast<sqlite3_int64>(size.value()));
    return rc == SQLITE_OK ? Status{}
                           : std::unexpected(ErrorFromVfsRc(rc, "custom VFS xTruncate failed"));
  }

  Status DoSync(SyncOptions options) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xSync == nullptr) {
      return {};
    }
    unsigned int flags =
        options.mode == SyncMode::Full ? ToMask(SQLITE_SYNC_FULL) : ToMask(SQLITE_SYNC_NORMAL);
    if (options.data_only) {
      flags |= ToMask(SQLITE_SYNC_DATAONLY);
    }
    const int rc = f->pMethods->xSync(f, static_cast<int>(flags));
    return rc == SQLITE_OK ? Status{}
                           : std::unexpected(ErrorFromVfsRc(rc, "custom VFS xSync failed"));
  }

  Result<FileSize> DoSize() override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xFileSize == nullptr) {
      return std::unexpected(Error::Io("custom VFS file has no xFileSize"));
    }
    sqlite3_int64 sz = 0;
    const int rc = f->pMethods->xFileSize(f, &sz);
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xFileSize failed"));
    }
    if (sz < 0) {
      return std::unexpected(Error::Io("custom VFS returned negative file size"));
    }
    return FileSize{static_cast<std::uint64_t>(sz)};
  }

  Status DoLock(DatabaseLock lock) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xLock == nullptr) {
      current_lock_ = lock;
      return {};
    }
    const int rc = f->pMethods->xLock(f, ToSqliteLock(lock));
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xLock failed"));
    }
    current_lock_ = lock;
    return {};
  }

  Status DoUnlock(DatabaseLock lock) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xUnlock == nullptr) {
      current_lock_ = lock;
      return {};
    }
    const int rc = f->pMethods->xUnlock(f, ToSqliteLock(lock));
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xUnlock failed"));
    }
    current_lock_ = lock;
    return {};
  }

  Result<bool> DoHasReservedLock() override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->xCheckReservedLock == nullptr) {
      return false;
    }
    int res = 0;
    const int rc = f->pMethods->xCheckReservedLock(f, &res);
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xCheckReservedLock failed"));
    }
    return res != 0;
  }

  [[nodiscard]] std::optional<DatabaseLock> DoCurrentLock() const noexcept override {
    return current_lock_;
  }

  [[nodiscard]] FileProperties DoProperties() const noexcept override {
    auto* const f = const_cast<sqlite3_file*>(c_file());
    std::size_t sector = 4096U;
    DeviceCharacteristics dc;
    if (f->pMethods != nullptr) {
      if (f->pMethods->xSectorSize != nullptr) {
        const int s = f->pMethods->xSectorSize(f);
        if (s > 0) {
          sector = static_cast<std::size_t>(s);
        }
      }
      if (f->pMethods->xDeviceCharacteristics != nullptr) {
        dc = FromSqliteIocap(f->pMethods->xDeviceCharacteristics(f));
      }
    }
    return FileProperties{
        .sector_size = ByteCount{sector},
        .device_characteristics = dc,
    };
  }

  Result<std::optional<MutableByteView>> DoMapSharedMemory(SharedMemoryRegionIndex region,
                                                           ByteCount region_size,
                                                           SharedMemoryMapMode mode) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->iVersion < 2 || f->pMethods->xShmMap == nullptr) {
      return std::unexpected(Error::NotFound("custom VFS does not support shared memory"));
    }
    if (region.value() > static_cast<std::uint32_t>((std::numeric_limits<int>::max)()) ||
        region_size.value() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
      return std::unexpected(Error::TooLarge("shared memory mapping exceeds sqlite3_file limits"));
    }
    void volatile* ptr = nullptr;
    const int rc = f->pMethods->xShmMap(f, static_cast<int>(region.value()),
                                        static_cast<int>(region_size.value()),
                                        mode == SharedMemoryMapMode::Extend ? 1 : 0, &ptr);
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xShmMap failed"));
    }
    if (ptr == nullptr) {
      return std::optional<MutableByteView>{};
    }
    return std::optional<MutableByteView>{
        MutableByteView{reinterpret_cast<std::byte*>(const_cast<void*>(ptr)), region_size.value()}};
  }

  Status DoLockSharedMemory(SharedMemoryLockRange range, SharedMemoryLockOperation operation,
                            SharedMemoryLockMode mode) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->iVersion < 2 || f->pMethods->xShmLock == nullptr) {
      return std::unexpected(Error::NotFound("custom VFS does not support shared memory"));
    }
    const unsigned int flags =
        (operation == SharedMemoryLockOperation::Lock ? ToMask(SQLITE_SHM_LOCK)
                                                      : ToMask(SQLITE_SHM_UNLOCK)) |
        (mode == SharedMemoryLockMode::Exclusive ? ToMask(SQLITE_SHM_EXCLUSIVE)
                                                 : ToMask(SQLITE_SHM_SHARED));
    const int rc = f->pMethods->xShmLock(f, static_cast<int>(range.offset),
                                         static_cast<int>(range.count), static_cast<int>(flags));
    return rc == SQLITE_OK ? Status{}
                           : std::unexpected(ErrorFromVfsRc(rc, "custom VFS xShmLock failed"));
  }

  void DoSharedMemoryBarrier() noexcept override {
    sqlite3_file* const f = c_file();
    if (f->pMethods != nullptr && f->pMethods->iVersion >= 2 &&
        f->pMethods->xShmBarrier != nullptr) {
      f->pMethods->xShmBarrier(f);
    }
  }

  Status DoUnmapSharedMemory(SharedMemoryUnmapMode mode) override {
    sqlite3_file* const f = c_file();
    if (f->pMethods == nullptr || f->pMethods->iVersion < 2 || f->pMethods->xShmUnmap == nullptr) {
      return {};
    }
    const int rc = f->pMethods->xShmUnmap(f, mode == SharedMemoryUnmapMode::Delete ? 1 : 0);
    return rc == SQLITE_OK ? Status{}
                           : std::unexpected(ErrorFromVfsRc(rc, "custom VFS xShmUnmap failed"));
  }

 private:
  std::unique_ptr<void, CFreeDeleter> storage_{};
  std::string opened_uri_buf_{};
  bool uri_registered_ = false;
  std::shared_ptr<CAbiMainFileSlot> main_slot_{};
  DatabaseLock current_lock_ = DatabaseLock::None;
};

[[nodiscard]] unsigned int FileKindToSqliteOpenFlag(FileKind kind) noexcept {
  switch (kind) {
    case FileKind::MainDatabase:
      return SQLITE_OPEN_MAIN_DB;
    case FileKind::TemporaryDatabase:
      return SQLITE_OPEN_TEMP_DB;
    case FileKind::TransientDatabase:
      return SQLITE_OPEN_TRANSIENT_DB;
    case FileKind::MainJournal:
      return SQLITE_OPEN_MAIN_JOURNAL;
    case FileKind::TemporaryJournal:
      return SQLITE_OPEN_TEMP_JOURNAL;
    case FileKind::Subjournal:
      return SQLITE_OPEN_SUBJOURNAL;
    case FileKind::SuperJournal:
      return SQLITE_OPEN_SUPER_JOURNAL;
    case FileKind::WriteAheadLog:
      return SQLITE_OPEN_WAL;
  }
  return SQLITE_OPEN_MAIN_DB;
}

class CAbiVfsAdapter final : public Vfs {
 public:
  CAbiVfsAdapter(sqlite3_vfs* vfs, std::string main_uri_filename_encoded, int main_open_flags,
                 std::shared_ptr<CAbiMainFileSlot> main_file_slot)
      : vfs_(vfs),
        main_uri_encoded_(std::move(main_uri_filename_encoded)),
        main_open_flags_(main_open_flags),
        main_file_slot_(std::move(main_file_slot)) {
    if (!main_uri_encoded_.empty()) {
      main_base_path_.assign(main_uri_encoded_.c_str());
    }
  }

 protected:
  Result<OpenedFile> DoOpen(std::optional<std::string_view> path, FileOpenOptions options) override
      try {
    if (vfs_ == nullptr || vfs_->xOpen == nullptr) {
      return std::unexpected(Error::CannotOpen("custom VFS has no xOpen"));
    }
    unsigned int flags = FileKindToSqliteOpenFlag(options.kind);
    flags |= (options.access == FileAccessMode::ReadOnly)
                 ? static_cast<unsigned int>(SQLITE_OPEN_READONLY)
                 : static_cast<unsigned int>(SQLITE_OPEN_READWRITE);
    if (options.create) flags |= ToMask(SQLITE_OPEN_CREATE);
    if (options.exclusive_create) flags |= ToMask(SQLITE_OPEN_EXCLUSIVE);
    if (options.delete_on_close) flags |= ToMask(SQLITE_OPEN_DELETEONCLOSE);
    if (options.no_follow) flags |= ToMask(SQLITE_OPEN_NOFOLLOW);

    std::string path_buf;
    std::string database_path;
    if (path.has_value()) {
      const bool has_main_uri =
          !main_uri_encoded_.empty() &&
          (*path == main_base_path_ ||
           (static_cast<unsigned int>(main_open_flags_) & ToMask(SQLITE_OPEN_URI)) != 0U);
      if (options.kind == FileKind::MainDatabase) {
        {
          const std::scoped_lock lock{main_path_mutex_};
          resolved_main_db_path_.assign(*path);
        }
        database_path.assign(*path);
        if (has_main_uri) {
          if (*path == main_base_path_) {
            path_buf = main_uri_encoded_;
          } else {
            const std::size_t suffix_pos = main_base_path_.size();
            path_buf.assign(*path);
            path_buf.append(main_uri_encoded_.data() + suffix_pos,
                            main_uri_encoded_.size() - suffix_pos);
          }
          if ((static_cast<unsigned int>(main_open_flags_) & ToMask(SQLITE_OPEN_URI)) != 0U) {
            flags |= ToMask(SQLITE_OPEN_URI);
          }
        } else {
          path_buf.assign(*path);
          path_buf.push_back('\0');
          path_buf.push_back('\0');
        }
      } else if (options.kind == FileKind::MainJournal || options.kind == FileKind::WriteAheadLog) {
        {
          const std::scoped_lock lock{main_path_mutex_};
          database_path = resolved_main_db_path_;
        }
        if (database_path.empty()) {
          const std::string_view suffix = options.kind == FileKind::MainJournal
                                              ? std::string_view{"-journal"}
                                              : std::string_view{"-wal"};
          if (path->ends_with(suffix)) {
            database_path.assign(path->substr(0U, path->size() - suffix.size()));
          } else {
            database_path.assign(*path);
          }
        }
        path_buf.assign(*path);
        if (!main_uri_encoded_.empty()) {
          const std::size_t suffix_pos = main_base_path_.size();
          path_buf.append(main_uri_encoded_.data() + suffix_pos,
                          main_uri_encoded_.size() - suffix_pos);
          if ((static_cast<unsigned int>(main_open_flags_) & ToMask(SQLITE_OPEN_URI)) != 0U) {
            flags |= ToMask(SQLITE_OPEN_URI);
          }
        } else {
          path_buf.push_back('\0');
          path_buf.push_back('\0');
        }
      } else {
        database_path.assign(*path);
        path_buf.assign(*path);
        path_buf.push_back('\0');
        path_buf.push_back('\0');
      }
    }

    auto adapter = std::make_unique<CAbiFileAdapter>(
        vfs_->szOsFile > 0 ? static_cast<std::size_t>(vfs_->szOsFile) : sizeof(sqlite3_file),
        std::move(path_buf), database_path,
        options.kind == FileKind::MainDatabase ? main_file_slot_
                                               : std::shared_ptr<CAbiMainFileSlot>{});
    int out_flags = static_cast<int>(flags);
    const int rc = vfs_->xOpen(vfs_, adapter->opened_zname(), adapter->c_file(),
                               static_cast<int>(flags), &out_flags);
    if (rc != SQLITE_OK) {
      adapter->CloseIfOpen();
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xOpen failed"));
    }
    if (adapter->c_file()->pMethods == nullptr) {
      return std::unexpected(Error::CannotOpen("custom VFS xOpen left pMethods null"));
    }
    FileAccessMode actual_access = options.access;
    if ((static_cast<unsigned int>(out_flags) & ToMask(SQLITE_OPEN_READONLY)) != 0U) {
      actual_access = FileAccessMode::ReadOnly;
    }
    if (options.access == FileAccessMode::ReadWrite && actual_access == FileAccessMode::ReadOnly &&
        !options.allow_read_only_fallback) {
      adapter->CloseIfOpen();
      return std::unexpected(Error::ReadOnly("database is read-only"));
    }
    if (options.kind == FileKind::MainDatabase) {
      adapter->PublishMainFile();
    }
    return OpenedFile{
        .file = std::move(adapter),
        .access = actual_access,
    };
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xOpen exception"));
  }

  Status DoDelete(std::string_view path, DirectorySync directory_sync) override try {
    if (vfs_ == nullptr || vfs_->xDelete == nullptr) {
      return std::unexpected(Error::Io("custom VFS has no xDelete"));
    }
    const std::string z_name{path};
    const int rc =
        vfs_->xDelete(vfs_, z_name.c_str(), directory_sync == DirectorySync::Yes ? 1 : 0);
    if (rc == SQLITE_OK || rc == SQLITE_IOERR_DELETE_NOENT) {
      return {};
    }
    return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xDelete failed"));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xDelete exception"));
  }

  Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override try {
    if (vfs_ == nullptr || vfs_->xAccess == nullptr) {
      return std::unexpected(Error::Io("custom VFS has no xAccess"));
    }
    int flags = SQLITE_ACCESS_EXISTS;
    if (query == FileAccessQuery::ReadWrite) {
      flags = SQLITE_ACCESS_READWRITE;
    } else if (query == FileAccessQuery::Read) {
      flags = SQLITE_ACCESS_READ;
    }
    const std::string z_name{path};
    int res = 0;
    const int rc = vfs_->xAccess(vfs_, z_name.c_str(), flags, &res);
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xAccess failed"));
    }
    return res != 0;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xAccess exception"));
  }

  Result<std::string> DoFullPath(std::string_view path) override try {
    if (vfs_ == nullptr || vfs_->xFullPathname == nullptr) {
      return std::string{path};
    }
    constexpr int kMaxFullPathBuffer = 65536;
    const int clamped_mx = std::clamp(vfs_->mxPathname, 512, kMaxFullPathBuffer);
    const auto buf_len = static_cast<std::size_t>(clamped_mx) + 1U;
    std::string out(buf_len, '\0');
    const std::string in{path};
    const int rc = vfs_->xFullPathname(vfs_, in.c_str(), static_cast<int>(buf_len), out.data());
    if (rc != SQLITE_OK) {
      return std::unexpected(ErrorFromVfsRc(rc, "custom VFS xFullPathname failed"));
    }
    const std::size_t nul = out.find('\0');
    if (nul != std::string::npos) {
      out.resize(nul);
    }
    return out;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xFullPathname exception"));
  }

  Result<ByteCount> DoRandomBytes(MutableByteView output) override try {
    if (output.empty()) {
      return ByteCount{0U};
    }
    if (vfs_ == nullptr || vfs_->xRandomness == nullptr) {
      const auto st = GlobalNativeVfs().RandomBytes(output);
      if (!st.has_value()) {
        return std::unexpected(st.error());
      }
      return ByteCount{output.size()};
    }
    std::size_t offset = 0U;
    std::size_t total_got = 0U;
    constexpr auto kMaxChunk = static_cast<std::size_t>((std::numeric_limits<int>::max)());
    while (offset < output.size()) {
      const auto chunk = static_cast<int>(std::min(output.size() - offset, kMaxChunk));
      const int got =
          vfs_->xRandomness(vfs_, chunk, reinterpret_cast<char*>(output.data() + offset));
      if (got <= 0) {
        break;
      }
      total_got += static_cast<std::size_t>(got);
      offset += static_cast<std::size_t>(chunk);
    }
    return ByteCount{total_got};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xRandomness exception"));
  }

  Result<std::chrono::microseconds> DoSleepFor(std::chrono::microseconds duration) override try {
    if (duration.count() <= 0) {
      return std::chrono::microseconds{0};
    }
    if (vfs_ == nullptr || vfs_->xSleep == nullptr) {
      return GlobalNativeVfs().SleepFor(duration);
    }
    const auto us = static_cast<int>(std::min<std::int64_t>(
        duration.count(), static_cast<std::int64_t>((std::numeric_limits<int>::max)())));
    const int slept = vfs_->xSleep(vfs_, us);
    return std::chrono::microseconds{slept >= 0 ? slept : us};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xSleep exception"));
  }

  Result<WallClockTime> DoCurrentTime() override try {
    if (vfs_ != nullptr && vfs_->iVersion >= 2 && vfs_->xCurrentTimeInt64 != nullptr) {
      sqlite3_int64 julian_ms = 0;
      const int rc = vfs_->xCurrentTimeInt64(vfs_, &julian_ms);
      if (rc == SQLITE_OK) {
        return WallClockTime{std::chrono::milliseconds{julian_ms - kUnixEpochJulianMs}};
      }
    }
    if (vfs_ != nullptr && vfs_->xCurrentTime != nullptr) {
      double julian_days = 0.0;
      const int rc = vfs_->xCurrentTime(vfs_, &julian_days);
      if (rc == SQLITE_OK) {
        const auto unix_ms =
            static_cast<std::int64_t>((julian_days - kUnixEpochJulianDays) * kMsPerDay);
        return WallClockTime{std::chrono::milliseconds{unix_ms}};
      }
    }
    return GlobalNativeVfs().CurrentTime();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    return std::unexpected(Error::Internal("custom VFS xCurrentTime exception"));
  }

  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override {
    constexpr int kMaxAllowedPath = 65536;
    const int mx = (vfs_ != nullptr && vfs_->mxPathname > 0)
                       ? std::min(vfs_->mxPathname, kMaxAllowedPath)
                       : 512;
    return ByteCount{static_cast<std::size_t>(mx)};
  }

 private:
  sqlite3_vfs* vfs_ = nullptr;
  std::string main_uri_encoded_{};
  std::string main_base_path_{};
  std::mutex main_path_mutex_{};
  std::string resolved_main_db_path_{};
  int main_open_flags_ = 0;
  std::shared_ptr<CAbiMainFileSlot> main_file_slot_{};
};

}  // namespace

sqlite3_vfs* BuiltinDefaultVfs() {
  const std::scoped_lock lock{g_vfs_mutex};
  EnsureBuiltinVfsRegisteredLocked();
  return &g_builtin_vfs;
}

bool IsBuiltinDefaultVfs(const sqlite3_vfs* vfs) noexcept { return vfs == &g_builtin_vfs; }

std::unique_ptr<Vfs> CreateCAbiVfsAdapter(sqlite3_vfs* vfs, std::string main_uri_filename_encoded,
                                          int main_open_flags,
                                          std::shared_ptr<CAbiMainFileSlot> main_file_slot) {
  return std::make_unique<CAbiVfsAdapter>(vfs, std::move(main_uri_filename_encoded),
                                          main_open_flags, std::move(main_file_slot));
}

std::string EncodeSqliteUriFilename(std::string_view path,
                                    std::span<const std::pair<std::string, std::string>> params) {
  std::string encoded;
  std::size_t total = path.size() + 3U;
  for (const auto& [k, v] : params) {
    total += k.size() + 1U + v.size() + 1U;
  }
  encoded.reserve(total);
  encoded.append(path);
  encoded.push_back('\0');
  for (const auto& [k, v] : params) {
    encoded.append(k);
    encoded.push_back('\0');
    encoded.append(v);
    encoded.push_back('\0');
  }
  encoded.push_back('\0');
  encoded.push_back('\0');
  return encoded;
}

void FillRandomBytes(int n, void* out) noexcept {
  if (n <= 0 || out == nullptr) {
    return;
  }
  const auto fill_fallback = [n, out]() noexcept {
    static std::atomic<std::uint64_t> fallback_counter{0x9E3779B97F4A7C15ULL};
    std::uint64_t state = fallback_counter.fetch_add(1U, std::memory_order_relaxed) ^
                          reinterpret_cast<std::uintptr_t>(out);
    auto* const bytes = static_cast<unsigned char*>(out);
    for (int i = 0; i < n; ++i) {
      state += 0x9E3779B97F4A7C15ULL;
      std::uint64_t z = state;
      z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
      z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
      bytes[i] = static_cast<unsigned char>((z ^ (z >> 31U)) & 0xFFU);
    }
  };
  try {
    sqlite3_vfs* const dflt = sqlite3_vfs_find(nullptr);
    if (dflt != nullptr && dflt->xRandomness != nullptr) {
      [[maybe_unused]] const int got = dflt->xRandomness(dflt, n, static_cast<char*>(out));
      return;
    }
    const auto st = GlobalNativeVfs().RandomBytes(
        MutableByteView{static_cast<std::byte*>(out), static_cast<std::size_t>(n)});
    if (!st.has_value()) {
      fill_fallback();
    }
  } catch (...) {
    fill_fallback();
  }
}

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite::c_api_detail;

extern "C" {

sqlite3_vfs* sqlite3_vfs_find(const char* zVfsName) {
  try {
    const std::scoped_lock lock{g_vfs_mutex};
    EnsureBuiltinVfsRegisteredLocked();
    if (zVfsName == nullptr) {
      return g_vfs_head;
    }
    for (sqlite3_vfs* cur = g_vfs_head; cur != nullptr; cur = cur->pNext) {
      if (cur->zName != nullptr && std::strcmp(cur->zName, zVfsName) == 0) {
        return cur;
      }
    }
    return nullptr;
  } catch (...) {
    return nullptr;
  }
}

int sqlite3_vfs_register(sqlite3_vfs* pVfs, int makeDflt) {
  if (pVfs == nullptr || pVfs->zName == nullptr || pVfs->zName[0] == '\0' ||
      std::cmp_less(pVfs->szOsFile, sizeof(sqlite3_file)) || pVfs->xOpen == nullptr) {
    return SQLITE_MISUSE;
  }
  try {
    const std::scoped_lock lock{g_vfs_mutex};
    EnsureBuiltinVfsRegisteredLocked();
    UnlinkVfsLocked(pVfs);
    if (makeDflt != 0 || g_vfs_head == nullptr) {
      pVfs->pNext = g_vfs_head;
      g_vfs_head = pVfs;
    } else {
      pVfs->pNext = g_vfs_head->pNext;
      g_vfs_head->pNext = pVfs;
    }
    return SQLITE_OK;
  } catch (...) {
    return SQLITE_INTERNAL;
  }
}

int sqlite3_vfs_unregister(sqlite3_vfs* pVfs) {
  if (pVfs == nullptr) {
    return SQLITE_OK;
  }
  try {
    const std::scoped_lock lock{g_vfs_mutex};
    EnsureBuiltinVfsRegisteredLocked();
    UnlinkVfsLocked(pVfs);
    return SQLITE_OK;
  } catch (...) {
    return SQLITE_INTERNAL;
  }
}

}  // extern "C"
