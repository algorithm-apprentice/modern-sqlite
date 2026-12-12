#include "modern_sqlite/storage/journal/wal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace modern_sqlite {
namespace {

constexpr int kWalMaxReadRetries = 100;

[[nodiscard]] Error Misuse(const char* message) {
  return Error::Create(ErrorCode::Misuse, message);
}

[[nodiscard]] Error Busy(const char* message) { return Error::Create(ErrorCode::Busy, message); }

[[nodiscard]] Error Interrupted(const char* message) {
  return Error::Create(ErrorCode::Interrupted, message);
}

[[nodiscard]] Error Protocol(const char* message) {
  return Error::Create(ErrorCode::Protocol, message);
}

[[nodiscard]] Error Corruption(const char* message) {
  return Error::Create(ErrorCode::Corruption, message);
}

[[nodiscard]] Error CannotOpen(const char* message) {
  return Error::Create(ErrorCode::CannotOpen, message);
}

[[nodiscard]] Error Full(const char* message) { return Error::Create(ErrorCode::Full, message); }

[[nodiscard]] Error Io(const char* message) { return Error::Create(ErrorCode::Io, message); }

[[nodiscard]] bool IsFlagInterrupted(const std::atomic<bool>* flag) noexcept {
  return flag != nullptr && flag->load(std::memory_order_acquire);
}

[[nodiscard]] bool IsReadOnlyShmError(const Error& error) noexcept {
  return error.code() == ErrorCode::ReadOnly || error.code() == ErrorCode::PermissionDenied;
}

[[nodiscard]] bool IsAllZeroSalt(const std::array<std::byte, 8>& salt) noexcept {
  return std::ranges::all_of(salt, [](std::byte b) { return b == std::byte{0}; });
}

void IncrementSaltFirstWord(std::array<std::byte, 8>& salt) noexcept {
  const auto value = LoadBigEndian<std::uint32_t>(std::span<const std::byte, 4>{salt.data(), 4U});
  StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{salt.data(), 4U}, value + 1U);
}

[[nodiscard]] std::size_t RegionPgnoByteOffset(SharedMemoryRegionIndex region,
                                               std::uint32_t slot_one_based) noexcept {
  const std::size_t base = region.value() == 0U ? kWalIndexTotalHdrSize : 0U;
  return base + (static_cast<std::size_t>(slot_one_based - 1U) * sizeof(std::uint32_t));
}

[[nodiscard]] std::size_t RegionHashByteOffset(std::uint16_t hash_slot) noexcept {
  return (static_cast<std::size_t>(kWalHashtableNPage) * sizeof(std::uint32_t)) +
         (static_cast<std::size_t>(hash_slot) * sizeof(std::uint16_t));
}

[[nodiscard]] std::uint32_t RegionCapacity(std::uint32_t region) noexcept {
  return region == 0U ? kWalHashtableNPageOne : kWalHashtableNPage;
}

[[nodiscard]] std::uint32_t AtomicLoadU32(
    MutableByteView region, ByteOffset byte_offset,
    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint32_t*>(region.data() + byte_offset.value());
  return std::atomic_ref<std::uint32_t>{*slot}.load(order);
}

void AtomicStoreU32(MutableByteView region, ByteOffset byte_offset, std::uint32_t value,
                    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint32_t*>(region.data() + byte_offset.value());
  std::atomic_ref<std::uint32_t>{*slot}.store(value, order);
}

[[nodiscard]] std::uint16_t AtomicLoadU16(
    MutableByteView region, ByteOffset byte_offset,
    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint16_t*>(region.data() + byte_offset.value());
  return std::atomic_ref<std::uint16_t>{*slot}.load(order);
}

void AtomicStoreU16(MutableByteView region, ByteOffset byte_offset, std::uint16_t value,
                    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint16_t*>(region.data() + byte_offset.value());
  std::atomic_ref<std::uint16_t>{*slot}.store(value, order);
}

void AtomicStoreHeaderBytes(MutableByteView region0, std::size_t copy_index,
                            std::span<const std::byte, kWalIndexHdrSize> encoded) noexcept {
  const std::size_t base = copy_index * kWalIndexHdrSize;
  for (std::size_t offset = 0U; offset < kWalIndexHdrSize; offset += sizeof(std::uint32_t)) {
    const std::uint32_t word =
        LoadNativeUint32(encoded.subspan(offset, sizeof(std::uint32_t)).first<4U>());
    AtomicStoreU32(region0, ByteOffset{base + offset}, word, std::memory_order_release);
  }
}

[[nodiscard]] WalIndexHeader AtomicLoadHeader(MutableByteView region0,
                                              std::size_t copy_index) noexcept {
  const std::size_t base = copy_index * kWalIndexHdrSize;
  std::array<std::byte, kWalIndexHdrSize> raw{};
  for (std::size_t offset = 0U; offset < kWalIndexHdrSize; offset += sizeof(std::uint32_t)) {
    const std::uint32_t word =
        AtomicLoadU32(region0, ByteOffset{base + offset}, std::memory_order_acquire);
    StoreNativeUint32(std::span<std::byte, kWalIndexHdrSize>{raw}
                          .subspan(offset, sizeof(std::uint32_t))
                          .first<4U>(),
                      word);
  }
  return DecodeWalIndexHeader(raw);
}

void AtomicCopyRegionData(MutableByteView destination, ByteView source,
                          std::size_t start_offset) noexcept {
  for (std::size_t offset = start_offset; offset < kWalIndexRegionSize;
       offset += sizeof(std::uint32_t)) {
    const std::uint32_t word =
        LoadNativeUint32(source.subspan(offset, sizeof(std::uint32_t)).first<4U>());
    AtomicStoreU32(destination, ByteOffset{offset}, word, std::memory_order_relaxed);
  }
}

[[nodiscard]] Status InsertHashIntoShm(MutableByteView region_bytes, std::uint32_t region,
                                       std::uint32_t slot_one_based, PageNumber page_number) {
  const std::size_t pgno_offset =
      RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot_one_based);
  AtomicStoreU32(region_bytes, ByteOffset{pgno_offset}, page_number.value(),
                 std::memory_order_relaxed);

  std::uint16_t key = WalHash(page_number);
  for (std::uint32_t probe = 0; probe < kWalHashtableNSlot; ++probe) {
    const std::size_t hash_offset = RegionHashByteOffset(key);
    const std::uint16_t existing =
        AtomicLoadU16(region_bytes, ByteOffset{hash_offset}, std::memory_order_relaxed);
    if (existing == 0U) {
      AtomicStoreU16(region_bytes, ByteOffset{hash_offset},
                     static_cast<std::uint16_t>(slot_one_based), std::memory_order_release);
      return {};
    }
    key = WalNextHash(key);
  }
  return std::unexpected(Corruption("WAL-index hash table has no free slots"));
}

[[nodiscard]] Status InsertHashIntoPrivateBuffer(MutableByteView region_bytes, std::uint32_t region,
                                                 std::uint32_t slot_one_based,
                                                 PageNumber page_number) {
  const std::size_t pgno_offset =
      RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot_one_based);
  StoreNativeUint32(region_bytes.subspan(pgno_offset, sizeof(std::uint32_t)).first<4U>(),
                    page_number.value());

  std::uint16_t key = WalHash(page_number);
  for (std::uint32_t probe = 0; probe < kWalHashtableNSlot; ++probe) {
    const std::size_t hash_offset = RegionHashByteOffset(key);
    const std::uint16_t existing =
        LoadNativeUint16(region_bytes.subspan(hash_offset, sizeof(std::uint16_t)).first<2U>());
    if (existing == 0U) {
      StoreNativeUint16(region_bytes.subspan(hash_offset, sizeof(std::uint16_t)).first<2U>(),
                        static_cast<std::uint16_t>(slot_one_based));
      return {};
    }
    key = WalNextHash(key);
  }
  return std::unexpected(Corruption("WAL-index recovery hash table has no free slots"));
}

}  // namespace

Result<std::unique_ptr<Wal>> Wal::Open(Vfs& vfs, File& db_file, std::string_view db_path,
                                       ByteCount page_size, bool read_only) {
  try {
    if (!IsValidWalPageSize(page_size)) {
      return std::unexpected(Misuse("WAL requires a valid power-of-two page size"));
    }
    std::string wal_path{db_path};
    wal_path.append("-wal");

    std::unique_ptr<File> wal_file;
    bool effective_read_only = read_only;
    if (!read_only) {
      auto opened = vfs.Open(wal_path, FileOpenOptions{
                                           .kind = FileKind::WriteAheadLog,
                                           .access = FileAccessMode::ReadWrite,
                                           .create = true,
                                       });
      if (!opened.has_value()) {
        if (!IsReadOnlyShmError(opened.error())) {
          return std::unexpected(std::move(opened.error()));
        }
        effective_read_only = true;
      } else {
        wal_file = std::move(opened->file);
      }
    }
    if (effective_read_only) {
      auto exists = vfs.Access(wal_path, FileAccessQuery::Exists);
      if (!exists.has_value()) {
        return std::unexpected(std::move(exists.error()));
      }
      if (*exists) {
        auto opened = vfs.Open(wal_path, FileOpenOptions{
                                             .kind = FileKind::WriteAheadLog,
                                             .access = FileAccessMode::ReadOnly,
                                         });
        if (!opened.has_value() && opened.error().code() != ErrorCode::CannotOpen &&
            opened.error().code() != ErrorCode::NotFound) {
          return std::unexpected(std::move(opened.error()));
        }
        if (opened.has_value()) {
          wal_file = std::move(opened->file);
        }
      }
    }

    return std::make_unique<Wal>(vfs, db_file, std::move(wal_path), std::move(wal_file), page_size,
                                 effective_read_only);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Wal::Wal(Vfs& vfs, File& db_file, std::string wal_path, std::unique_ptr<File> wal_file,
         ByteCount page_size, bool read_only)
    : vfs_(vfs),
      db_file_(db_file),
      wal_path_(std::move(wal_path)),
      wal_file_(std::move(wal_file)),
      page_size_(page_size),
      read_only_(read_only) {
  static std::atomic<std::uint32_t> next_slot{0U};
  preferred_read_slot_ =
      1U + (next_slot.fetch_add(1U, std::memory_order_relaxed) % (kWalReadMarkCount - 1U));
}

Wal::~Wal() { Detach(); }

void Wal::Detach() noexcept {
  if (closed_) {
    return;
  }
  try {
    if (write_lock_) {
      [[maybe_unused]] const auto undone = Undo();
      UnlockSlotsNoThrow(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
      write_lock_ = false;
    }
    if (read_lock_ >= 0) {
      UnlockSlotsNoThrow(WalReadLockSlot(static_cast<std::uint32_t>(read_lock_)), 1U,
                         SharedMemoryLockMode::Shared);
      read_lock_ = -1;
    }
    ReleaseGroupCommitQueue();
    shm_regions_.clear();
    heap_shm_regions_.clear();
    heap_wal_fingerprint_.reset();
    if (db_file_.current_lock().has_value()) {
      if (!heap_shm_mode_) {
        [[maybe_unused]] const auto unmapped =
            db_file_.UnmapSharedMemory(SharedMemoryUnmapMode::Keep);
      }
      [[maybe_unused]] const auto unlocked = db_file_.Unlock(DatabaseLock::None);
    }
  } catch (...) {
    ReleaseGroupCommitQueue();
    shm_regions_.clear();
    heap_shm_regions_.clear();
    heap_wal_fingerprint_.reset();
  }
  wal_file_.reset();
  closed_ = true;
}

void Wal::SetPageSizeIfEmpty(ByteCount page_size) noexcept {
  if (IsValidWalPageSize(page_size) && hdr_.max_frame == 0U && !write_lock_) {
    page_size_ = page_size;
    hdr_.encoded_page_size = EncodeWalIndexPageSize(page_size);
    if (has_valid_header_) {
      CacheHeaderWords();
    }
  }
}

Status Wal::EnsureWalFileOpen(bool create_if_missing) {
  if (wal_file_ != nullptr) {
    return {};
  }
  const bool effective_read_only = read_only_ || heap_shm_mode_;
  if (effective_read_only || !create_if_missing) {
    auto exists = vfs_.Access(wal_path_, FileAccessQuery::Exists);
    if (!exists.has_value()) {
      return std::unexpected(std::move(exists.error()));
    }
    if (!*exists) {
      return {};
    }
  }
  auto opened = vfs_.Open(wal_path_, FileOpenOptions{
                                         .kind = FileKind::WriteAheadLog,
                                         .access = effective_read_only ? FileAccessMode::ReadOnly
                                                                       : FileAccessMode::ReadWrite,
                                         .create = !effective_read_only && create_if_missing,
                                     });
  if (!opened.has_value()) {
    if (effective_read_only && (opened.error().code() == ErrorCode::NotFound ||
                                opened.error().code() == ErrorCode::CannotOpen)) {
      return {};
    }
    return std::unexpected(std::move(opened.error()));
  }
  wal_file_ = std::move(opened->file);
  return {};
}

Status Wal::EnterHeapShmMode() {
  if (heap_shm_mode_) {
    return {};
  }
  if (db_file_.current_lock().value_or(DatabaseLock::None) < DatabaseLock::Shared) {
    auto locked = db_file_.Lock(DatabaseLock::Shared);
    if (!locked.has_value()) {
      return locked;
    }
  }
  ReleaseGroupCommitQueue();
  [[maybe_unused]] const auto unmapped = db_file_.UnmapSharedMemory(SharedMemoryUnmapMode::Keep);
  heap_shm_mode_ = true;
  return {};
}

Result<Wal::HeapWalFingerprint> Wal::ProbeHeapWalFingerprint() {
  HeapWalFingerprint fp{};
  auto ensured = EnsureWalFileOpen(false);
  if (!ensured.has_value()) {
    return std::unexpected(std::move(ensured.error()));
  }
  if (wal_file_ == nullptr) {
    return fp;
  }
  fp.has_wal_file = true;
  auto size = wal_file_->Size();
  if (!size.has_value()) {
    return std::unexpected(std::move(size.error()));
  }
  fp.wal_size = size->value();
  if (fp.wal_size >= kWalHeaderSize) {
    auto read = wal_file_->ReadAt(fp.wal_header, FileOffset{0});
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    fp.has_wal_header = read->bytes_read().value() == kWalHeaderSize;
  }
  if (fp.has_wal_header && hdr_.max_frame < std::numeric_limits<std::uint32_t>::max()) {
    const std::uint32_t next_frame = hdr_.max_frame + 1U;
    const std::uint64_t frame_size = kWalFrameHeaderSize + page_size_.value();
    const std::uint64_t next_offset = WalFrameOffset(next_frame, page_size_);
    if (next_offset <= fp.wal_size && fp.wal_size - next_offset >= frame_size) {
      auto read = wal_file_->ReadAt(fp.next_frame_header, FileOffset{next_offset});
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      fp.has_next_frame_header = read->bytes_read().value() == kWalFrameHeaderSize;
    }
  }
  return fp;
}

Status Wal::RefreshHeapIndexIfNeeded(bool& snapshot_changed,
                                     const std::atomic<bool>* interrupt_flag) {
  auto current_fp = ProbeHeapWalFingerprint();
  if (!current_fp.has_value()) {
    return std::unexpected(std::move(current_fp.error()));
  }
  const bool trailing_matching_salt =
      current_fp->has_next_frame_header &&
      std::ranges::equal(std::span{current_fp->next_frame_header}.subspan(8U, 8U), hdr_.salt);
  if (has_valid_header_ && !trailing_matching_salt && heap_wal_fingerprint_.has_value() &&
      *heap_wal_fingerprint_ == *current_fp) {
    snapshot_changed = false;
    return {};
  }
  shm_regions_.clear();
  heap_shm_regions_.clear();
  heap_wal_fingerprint_.reset();
  Status recovered = RecoverIndex(interrupt_flag);
  if (!recovered.has_value()) {
    return recovered;
  }
  snapshot_changed = true;
  return {};
}

void Wal::ShmBarrier() noexcept {
  if (!heap_shm_mode_) {
    db_file_.SharedMemoryBarrier();
  }
}

Result<MutableByteView> Wal::MapRegion(std::uint32_t region_index, bool extend,
                                       bool allow_heap_fallback) try {
  if (region_index < shm_regions_.size() && !shm_regions_[region_index].empty()) {
    return shm_regions_[region_index];
  }
  if (heap_shm_mode_) {
    if (!extend) {
      return MutableByteView{};
    }
    const std::size_t target = static_cast<std::size_t>(region_index) + 1U;
    heap_shm_regions_.reserve(target);
    shm_regions_.reserve(target);
    while (heap_shm_regions_.size() < target) {
      ByteBuffer region{ByteCount{kWalIndexRegionSize}};
      std::ranges::fill(region.mutable_view(), std::byte{0});
      const MutableByteView view = region.mutable_view();
      heap_shm_regions_.push_back(std::move(region));
      shm_regions_.push_back(view);
    }
    return shm_regions_[region_index];
  }
  auto mapped = db_file_.MapSharedMemory(
      SharedMemoryRegionIndex{region_index}, ByteCount{kWalIndexRegionSize},
      extend ? SharedMemoryMapMode::Extend : SharedMemoryMapMode::ExistingOnly);
  if (!mapped.has_value()) {
    if (IsReadOnlyShmError(mapped.error())) {
      if (allow_heap_fallback && shm_regions_.empty() && region_index == 0U && !write_lock_ &&
          read_lock_ < 0) {
        auto entered = EnterHeapShmMode();
        if (!entered.has_value()) {
          return std::unexpected(std::move(entered.error()));
        }
        if (!extend) {
          return MutableByteView{};
        }
        ByteBuffer region{ByteCount{kWalIndexRegionSize}};
        std::ranges::fill(region.mutable_view(), std::byte{0});
        const MutableByteView view = region.mutable_view();
        heap_shm_regions_.reserve(1U);
        shm_regions_.reserve(1U);
        heap_shm_regions_.push_back(std::move(region));
        shm_regions_.push_back(view);
        return shm_regions_[0U];
      }
      return std::unexpected(Error::Create(ErrorCode::ReadOnly, "WAL shared memory is read-only"));
    }
    return std::unexpected(std::move(mapped.error()));
  }
  if (!mapped->has_value()) {
    if (extend) {
      return std::unexpected(Protocol("VFS does not support WAL shared-memory mapping"));
    }
    return MutableByteView{};
  }
  if (shm_regions_.size() <= region_index) {
    shm_regions_.resize(static_cast<std::size_t>(region_index) + 1U);
  }
  shm_regions_[region_index] = **mapped;
  return shm_regions_[region_index];
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Wal::LockSlots(std::uint8_t first_slot, std::uint8_t count, SharedMemoryLockMode mode) {
  if (heap_shm_mode_) {
    return {};
  }
  return db_file_.LockSharedMemory(SharedMemoryLockRange{.offset = first_slot, .count = count},
                                   SharedMemoryLockOperation::Lock, mode);
}

void Wal::UnlockSlotsNoThrow(std::uint8_t first_slot, std::uint8_t count,
                             SharedMemoryLockMode mode) noexcept {
  if (heap_shm_mode_) {
    return;
  }
  try {
    [[maybe_unused]] const auto released =
        db_file_.LockSharedMemory(SharedMemoryLockRange{.offset = first_slot, .count = count},
                                  SharedMemoryLockOperation::Unlock, mode);
  } catch (...) {
    return;
  }
}

Status Wal::BusyLockSlots(std::uint8_t first_slot, std::uint8_t count,
                          const BusyHandler* busy_handler, const std::atomic<bool>* interrupt_flag,
                          std::uint32_t& busy_attempts) {
  while (true) {
    if (IsFlagInterrupted(interrupt_flag)) {
      return std::unexpected(Interrupted("WAL lock operation was interrupted"));
    }
    auto locked = LockSlots(first_slot, count, SharedMemoryLockMode::Exclusive);
    if (locked.has_value()) {
      return {};
    }
    if (locked.error().code() != ErrorCode::Busy || busy_handler == nullptr || !(*busy_handler)) {
      return locked;
    }
    const bool retry = (*busy_handler)(busy_attempts);
    if (IsFlagInterrupted(interrupt_flag)) {
      return std::unexpected(Interrupted("WAL lock operation was interrupted"));
    }
    if (!retry) {
      return locked;
    }
    if (busy_attempts < std::numeric_limits<std::uint32_t>::max()) {
      ++busy_attempts;
    }
  }
}

std::uint32_t Wal::LoadBackfill() const noexcept {
  if (shm_regions_.empty() || shm_regions_[0].size() < kWalIndexTotalHdrSize) {
    return 0U;
  }
  return AtomicLoadU32(shm_regions_[0], ByteOffset{kWalIndexHdrSize * 2U},
                       std::memory_order_acquire);
}

void Wal::StoreBackfill(std::uint32_t value) noexcept {
  if (shm_regions_.empty() || shm_regions_[0].size() < kWalIndexTotalHdrSize) {
    return;
  }
  AtomicStoreU32(shm_regions_[0], ByteOffset{kWalIndexHdrSize * 2U}, value,
                 std::memory_order_release);
}

void Wal::StoreBackfillAttempted(std::uint32_t value) noexcept {
  if (shm_regions_.empty() || shm_regions_[0].size() < kWalIndexTotalHdrSize) {
    return;
  }
  AtomicStoreU32(shm_regions_[0], ByteOffset{(kWalIndexHdrSize * 2U) + 32U}, value,
                 std::memory_order_release);
}

std::uint32_t Wal::LoadReadMark(std::size_t index) const noexcept {
  if (shm_regions_.empty() || shm_regions_[0].size() < kWalIndexTotalHdrSize ||
      index >= kWalReadMarkCount) {
    return kWalReadMarkNotUsed;
  }
  const std::size_t offset = (kWalIndexHdrSize * 2U) + 4U + (index * sizeof(std::uint32_t));
  return AtomicLoadU32(shm_regions_[0], ByteOffset{offset}, std::memory_order_acquire);
}

void Wal::StoreReadMark(ReadMarkSlot slot, std::uint32_t value) noexcept {
  if (shm_regions_.empty() || shm_regions_[0].size() < kWalIndexTotalHdrSize ||
      slot.index >= kWalReadMarkCount) {
    return;
  }
  const std::size_t offset =
      (kWalIndexHdrSize * 2U) + 4U + (static_cast<std::size_t>(slot.index) * sizeof(std::uint32_t));
  AtomicStoreU32(shm_regions_[0], ByteOffset{offset}, value, std::memory_order_release);
}

WalIndexHeader Wal::LoadLiveHeader(std::size_t copy_index) const noexcept {
  return AtomicLoadHeader(shm_regions_[0], copy_index);
}

void Wal::CacheHeaderWords() noexcept {
  std::array<std::byte, kWalIndexHdrSize> encoded{};
  EncodeWalIndexHeader(hdr_, encoded);
  for (std::size_t i = 0U; i < cached_hdr_words_.size(); ++i) {
    cached_hdr_words_[i] =
        LoadNativeUint32(std::span<const std::byte, kWalIndexHdrSize>{encoded}
                             .subspan(i * sizeof(std::uint32_t), sizeof(std::uint32_t))
                             .first<4U>());
  }
}

bool Wal::LiveHeaderMatchesCached(std::size_t copy_index) const noexcept {
  const std::size_t base = copy_index * kWalIndexHdrSize;
  const MutableByteView region0 = shm_regions_[0];
  for (std::size_t i = 0U; i < cached_hdr_words_.size(); ++i) {
    if (AtomicLoadU32(region0, ByteOffset{base + (i * sizeof(std::uint32_t))},
                      std::memory_order_acquire) != cached_hdr_words_[i]) {
      return false;
    }
  }
  return true;
}

Status Wal::WriteIndexHeader() {
  auto region0 = MapRegion(0U, true);
  if (!region0.has_value()) {
    return std::unexpected(std::move(region0.error()));
  }
  std::array<std::byte, kWalIndexHdrSize> encoded{};
  EncodeWalIndexHeader(hdr_, encoded);
  for (std::size_t i = 0U; i < cached_hdr_words_.size(); ++i) {
    cached_hdr_words_[i] =
        LoadNativeUint32(std::span<const std::byte, kWalIndexHdrSize>{encoded}
                             .subspan(i * sizeof(std::uint32_t), sizeof(std::uint32_t))
                             .first<4U>());
  }
  AtomicStoreHeaderBytes(*region0, 1U, encoded);
  ShmBarrier();
  AtomicStoreHeaderBytes(*region0, 0U, encoded);
  has_valid_header_ = true;
  return {};
}

Result<bool> Wal::TryReadIndexHeader(bool& snapshot_changed, bool allow_heap_fallback) {
  auto region0 = MapRegion(0U, false, allow_heap_fallback);
  if (!region0.has_value()) {
    return std::unexpected(std::move(region0.error()));
  }
  if (region0->empty()) {
    return false;
  }

  if (has_valid_header_ && LiveHeaderMatchesCached(0U)) {
    ShmBarrier();
    if (LiveHeaderMatchesCached(1U)) {
      return true;
    }
  }

  const WalIndexHeader first = LoadLiveHeader(0U);
  ShmBarrier();
  const WalIndexHeader second = LoadLiveHeader(1U);
  if (first != second) {
    return false;
  }
  if (has_valid_header_ && hdr_ == first) {
    CacheHeaderWords();
    return true;
  }
  if (first.is_init != 0U && first.version != kWalFormatVersion) {
    return std::unexpected(CannotOpen("unsupported WAL-index format version"));
  }
  if (!ValidateWalIndexHeader(first)) {
    return false;
  }
  snapshot_changed = true;
  hdr_ = first;
  has_valid_header_ = true;
  CacheHeaderWords();
  if (hdr_.encoded_page_size != 0U) {
    const ByteCount decoded = DecodeWalIndexPageSize(hdr_.encoded_page_size);
    if (IsValidWalPageSize(decoded)) {
      page_size_ = decoded;
    }
  }
  return true;
}

Status Wal::ReadIndexHeader(bool& snapshot_changed, const std::atomic<bool>* interrupt_flag,
                            bool allow_heap_fallback) {
  auto ok = TryReadIndexHeader(snapshot_changed, allow_heap_fallback);
  if (!ok.has_value()) {
    return std::unexpected(std::move(ok.error()));
  }
  if (*ok) {
    return {};
  }

  // Ensure region 0 is attached before acquiring SHM locks.
  auto region0 = MapRegion(0U, true, allow_heap_fallback);
  if (!region0.has_value()) {
    return std::unexpected(std::move(region0.error()));
  }

  auto write_locked = LockSlots(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
  if (!write_locked.has_value()) {
    return write_locked;
  }
  const ShmLockGuard write_guard{*this, kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive};

  // Re-check under WAL_WRITE_LOCK before starting full recovery.
  ok = TryReadIndexHeader(snapshot_changed);
  if (!ok.has_value()) {
    return std::unexpected(std::move(ok.error()));
  }
  if (*ok) {
    return {};
  }

  // Acquire CKPT, RECOVER, and READ_LOCK(1..4) exclusively for WAL-index recovery.
  auto ckpt_locked = LockSlots(kWalCkptLock, 1U, SharedMemoryLockMode::Exclusive);
  if (!ckpt_locked.has_value()) {
    return ckpt_locked;
  }
  const ShmLockGuard ckpt_guard{*this, kWalCkptLock, 1U, SharedMemoryLockMode::Exclusive};

  auto recover_locked = LockSlots(kWalRecoverLock, 1U, SharedMemoryLockMode::Exclusive);
  if (!recover_locked.has_value()) {
    return recover_locked;
  }
  const ShmLockGuard recover_guard{*this, kWalRecoverLock, 1U, SharedMemoryLockMode::Exclusive};

  auto readers_locked =
      LockSlots(WalReadLockSlot(1U), kWalReadMarkCount - 1U, SharedMemoryLockMode::Exclusive);
  if (!readers_locked.has_value()) {
    return readers_locked;
  }
  const ShmLockGuard readers_guard{*this, WalReadLockSlot(1U), kWalReadMarkCount - 1U,
                                   SharedMemoryLockMode::Exclusive};

  Status recovered = RecoverIndex(interrupt_flag);
  if (!recovered.has_value()) {
    return recovered;
  }
  snapshot_changed = true;
  return {};
}

Status Wal::RecoverIndex(const std::atomic<bool>* interrupt_flag) try {
  auto ensured = EnsureWalFileOpen(false);
  if (!ensured.has_value()) {
    return ensured;
  }

  std::uint64_t wal_size = 0U;
  if (wal_file_ != nullptr) {
    auto size = wal_file_->Size();
    if (!size.has_value()) {
      return std::unexpected(std::move(size.error()));
    }
    wal_size = size->value();
  }

  // Invalidate both SHM header copies BEFORE modifying any WAL-index region so a mid-recovery
  // interrupt, I/O error, or OOM can never leave stale valid aHdr[0..1] over mutated hash tables.
  has_valid_header_ = false;
  auto init_region0 = MapRegion(0U, true);
  if (!init_region0.has_value()) {
    return std::unexpected(std::move(init_region0.error()));
  }
  const std::array<std::byte, kWalIndexHdrSize> zero_hdr{};
  AtomicStoreHeaderBytes(*init_region0, 0U, zero_hdr);
  AtomicStoreHeaderBytes(*init_region0, 1U, zero_hdr);
  ShmBarrier();

  hdr_ = WalIndexHeader{};
  hdr_.version = kWalFormatVersion;
  hdr_.is_init = 1U;
  hdr_.big_endian_checksum = NativeWalChecksumOrder() == WalChecksumByteOrder::BigEndian ? 1U : 0U;
  hdr_.encoded_page_size = EncodeWalIndexPageSize(page_size_);
  checkpoint_sequence_ = 0U;

  std::uint32_t last_commit_frame = 0U;
  std::uint32_t last_commit_db_size = 0U;
  WalChecksum last_commit_cksum{};

  if (wal_file_ != nullptr && wal_size >= kWalHeaderSize) {
    std::array<std::byte, kWalHeaderSize> raw_header{};
    auto header_read = wal_file_->ReadAt(raw_header, FileOffset{0});
    if (!header_read.has_value()) {
      return std::unexpected(std::move(header_read.error()));
    }
    if (header_read->bytes_read().value() == kWalHeaderSize) {
      auto decoded_header = DecodeWalHeader(raw_header);
      if (!decoded_header.has_value()) {
        return std::unexpected(std::move(decoded_header.error()));
      }
      if (decoded_header->has_value()) {
        const WalHeader& wal_hdr = **decoded_header;
        page_size_ = wal_hdr.page_size;
        checkpoint_sequence_ = wal_hdr.checkpoint_sequence;
        hdr_.big_endian_checksum =
            wal_hdr.checksum_order == WalChecksumByteOrder::BigEndian ? 1U : 0U;
        hdr_.encoded_page_size = EncodeWalIndexPageSize(page_size_);
        hdr_.salt = wal_hdr.salt;
        WalChecksum running_cksum = wal_hdr.checksum;
        last_commit_cksum = running_cksum;

        const std::size_t frame_size = kWalFrameHeaderSize + page_size_.value();
        const std::uint64_t total_frames = (wal_size - kWalHeaderSize) / frame_size;
        if (total_frames > std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(Corruption("WAL file frame count exceeds 32-bit range"));
        }
        const auto last_frame = static_cast<std::uint32_t>(total_frames);
        if (last_frame > 0U) {
          ByteBuffer frame_buf{ByteCount{frame_size}};
          ByteBuffer private_region{ByteCount{kWalIndexRegionSize}};
          const std::uint32_t last_region = WalFrameRegion(last_frame);
          bool stop_scan = false;

          for (std::uint32_t region = 0U; region <= last_region && !stop_scan; ++region) {
            auto mapped = MapRegion(region, true);
            if (!mapped.has_value()) {
              return std::unexpected(std::move(mapped.error()));
            }
            std::ranges::fill(private_region.mutable_view(), std::byte{0});

            const std::uint32_t first_in_region = WalRegionZeroFrame(region) + 1U;
            const std::uint64_t region_cap_end =
                static_cast<std::uint64_t>(WalRegionZeroFrame(region)) + RegionCapacity(region);
            const auto end_in_region =
                static_cast<std::uint32_t>(std::min<std::uint64_t>(last_frame, region_cap_end));

            std::uint32_t frame_no = first_in_region;
            while (true) {
              if (IsFlagInterrupted(interrupt_flag)) {
                return std::unexpected(Interrupted("WAL recovery was interrupted"));
              }
              const auto offset = WalFrameOffset(frame_no, page_size_);
              auto read = wal_file_->ReadAt(frame_buf.mutable_view(), FileOffset{offset});
              if (!read.has_value()) {
                return std::unexpected(std::move(read.error()));
              }
              if (read->bytes_read().value() < frame_size) {
                stop_scan = true;
                break;
              }
              const auto header_span =
                  frame_buf.view().subspan(0U, kWalFrameHeaderSize).first<24U>();
              const ByteView payload_span = frame_buf.view().subspan(kWalFrameHeaderSize);
              auto decoded = DecodeWalFrame(header_span, payload_span, wal_hdr.salt,
                                            wal_hdr.checksum_order, running_cksum);
              if (!decoded.has_value()) {
                return std::unexpected(std::move(decoded.error()));
              }
              if (!decoded->has_value()) {
                stop_scan = true;
                break;
              }
              const std::uint32_t slot = frame_no - WalRegionZeroFrame(region);
              auto inserted = InsertHashIntoPrivateBuffer(private_region.mutable_view(), region,
                                                          slot, (*decoded)->page_number);
              if (!inserted.has_value()) {
                return inserted;
              }
              if ((*decoded)->db_size != 0U) {
                last_commit_frame = frame_no;
                last_commit_db_size = (*decoded)->db_size;
                last_commit_cksum = running_cksum;
              }
              if (frame_no == end_in_region) {
                break;
              }
              ++frame_no;
            }

            const std::size_t header_skip = region == 0U ? kWalIndexTotalHdrSize : 0U;
            AtomicCopyRegionData(*mapped, private_region.view(), header_skip);
          }
        }
      }
    }
  }

  hdr_.max_frame = last_commit_frame;
  hdr_.page_count = last_commit_db_size;
  hdr_.frame_checksum = last_commit_cksum;
  hdr_.change_counter = 1U;

  // Clean out any uncommitted trailing frames that were indexed before scan stopped.
  auto cleaned = CleanupHash();
  if (!cleaned.has_value()) {
    return cleaned;
  }

  // Initialize WalCkptInfo BEFORE publishing valid headers so no concurrent reader can
  // observe a stale nBackfill == max_frame and skip the recovered WAL.
  auto region0 = MapRegion(0U, true);
  if (!region0.has_value()) {
    return std::unexpected(std::move(region0.error()));
  }
  StoreBackfill(0U);
  StoreBackfillAttempted(hdr_.max_frame);
  StoreReadMark(ReadMarkSlot{0U}, 0U);
  StoreReadMark(ReadMarkSlot{1U}, hdr_.max_frame != 0U ? hdr_.max_frame : kWalReadMarkNotUsed);
  for (std::uint32_t i = 2U; i < kWalReadMarkCount; ++i) {
    StoreReadMark(ReadMarkSlot{i}, kWalReadMarkNotUsed);
  }
  ShmBarrier();
  auto written = WriteIndexHeader();
  if (!written.has_value()) {
    return written;
  }
  if (heap_shm_mode_) {
    auto fp = ProbeHeapWalFingerprint();
    if (!fp.has_value()) {
      heap_wal_fingerprint_.reset();
      return std::unexpected(std::move(fp.error()));
    }
    heap_wal_fingerprint_ = *fp;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Wal::BeginReadTransaction(bool& snapshot_changed, bool use_wal,
                                 const std::atomic<bool>* interrupt_flag, bool for_concurrent) try {
  if (read_lock_ >= 0) {
    return std::unexpected(Misuse("WAL read transaction is already active"));
  }
  snapshot_changed = false;

  if (heap_shm_mode_) {
    if (use_wal) {
      return std::unexpected(Error::Create(ErrorCode::ReadOnly, "cannot write on a read-only WAL"));
    }
    auto refreshed = RefreshHeapIndexIfNeeded(snapshot_changed, interrupt_flag);
    if (!refreshed.has_value()) {
      return refreshed;
    }
    read_lock_ = hdr_.max_frame == 0U ? 0 : 1;
    return {};
  }

  for (int attempt = 1; attempt <= kWalMaxReadRetries; ++attempt) {
    if (IsFlagInterrupted(interrupt_flag)) {
      return std::unexpected(Interrupted("WAL read transaction was interrupted"));
    }
    if (attempt > 5) {
      const std::int64_t delay_us =
          attempt < 10 ? 1 : static_cast<std::int64_t>(attempt - 9) * (attempt - 9) * 39;
      [[maybe_unused]] const auto slept = vfs_.SleepFor(std::chrono::microseconds{delay_us});
      if (IsFlagInterrupted(interrupt_flag)) {
        return std::unexpected(Interrupted("WAL read transaction was interrupted"));
      }
    }

    if (!use_wal) {
      auto read_hdr = ReadIndexHeader(snapshot_changed, interrupt_flag,
                                      /*allow_heap_fallback=*/true);
      if (!read_hdr.has_value()) {
        if (read_hdr.error().code() == ErrorCode::Busy) {
          // If no SHM region is mapped yet, Busy came from db_file_.Lock(Shared) in
          // EnterHeapShmMode(); return immediately so the caller's BusyHandler controls retries.
          if (shm_regions_.empty() || shm_regions_[0].empty()) {
            return read_hdr;
          }
          // If another connection is actively recovering the WAL-index, return kBusy immediately
          // (matching SQLITE_BUSY_RECOVERY) so the connection's BusyHandler controls waiting.
          auto rcvr = LockSlots(kWalRecoverLock, 1U, SharedMemoryLockMode::Shared);
          if (rcvr.has_value()) {
            UnlockSlotsNoThrow(kWalRecoverLock, 1U, SharedMemoryLockMode::Shared);
            continue;
          }
          if (rcvr.error().code() == ErrorCode::Busy) {
            return std::unexpected(Busy("WAL recovery is in progress"));
          }
          return rcvr;
        }
        return read_hdr;
      }
      if (heap_shm_mode_) {
        read_lock_ = hdr_.max_frame == 0U ? 0 : 1;
        return {};
      }
    } else {
      auto region0 = MapRegion(0U, true, /*allow_heap_fallback=*/false);
      if (!region0.has_value()) {
        return std::unexpected(std::move(region0.error()));
      }
    }

    const std::uint32_t backfill = LoadBackfill();
    if (!use_wal && !for_concurrent && backfill == hdr_.max_frame) {
      auto locked = LockSlots(WalReadLockSlot(0U), 1U, SharedMemoryLockMode::Shared);
      ShmBarrier();
      if (locked.has_value()) {
        const WalIndexHeader live = LoadLiveHeader(0U);
        if (live == hdr_) {
          read_lock_ = 0;
          return {};
        }
        UnlockSlotsNoThrow(WalReadLockSlot(0U), 1U, SharedMemoryLockMode::Shared);
        continue;
      }
      if (locked.error().code() != ErrorCode::Busy) {
        return locked;
      }
    }

    std::uint32_t mx_read_mark = 0U;
    std::uint32_t mx_i = 0U;
    const std::uint32_t mx_frame = hdr_.max_frame;
    const std::uint32_t slot_span = kWalReadMarkCount - 1U;
    for (std::uint32_t step = 0U; step < slot_span; ++step) {
      const std::uint32_t i = 1U + (((preferred_read_slot_ - 1U) + step) % slot_span);
      const std::uint32_t mark = LoadReadMark(i);
      if (mark != kWalReadMarkNotUsed && mark <= mx_frame && (mx_i == 0U || mark > mx_read_mark)) {
        mx_read_mark = mark;
        mx_i = i;
      }
    }

    // Spread concurrent readers across independent read-mark cache lines when our preferred slot
    // is unused or holds an older frame mark. Re-validate live headers under the exclusive lock
    // before mutating aReadMark so a concurrent checkpoint/restart cannot leave a stale mark.
    bool header_raced = false;
    if (mx_frame > 0U && mx_read_mark == mx_frame && mx_i != preferred_read_slot_) {
      const std::uint32_t pref_mark = LoadReadMark(preferred_read_slot_);
      if (pref_mark == kWalReadMarkNotUsed || pref_mark < mx_frame) {
        auto excl =
            LockSlots(WalReadLockSlot(preferred_read_slot_), 1U, SharedMemoryLockMode::Exclusive);
        if (excl.has_value()) {
          ShmBarrier();
          if (LoadLiveHeader(0U) == hdr_ && LoadLiveHeader(1U) == hdr_ &&
              LoadBackfill() <= mx_frame) {
            const std::uint32_t locked_pref = LoadReadMark(preferred_read_slot_);
            if (locked_pref == kWalReadMarkNotUsed || locked_pref < mx_frame) {
              StoreReadMark(ReadMarkSlot{preferred_read_slot_}, mx_frame);
              ShmBarrier();
              mx_i = preferred_read_slot_;
            } else if (locked_pref == mx_frame) {
              mx_i = preferred_read_slot_;
            }
          } else {
            header_raced = true;
          }
          UnlockSlotsNoThrow(WalReadLockSlot(preferred_read_slot_), 1U,
                             SharedMemoryLockMode::Exclusive);
        } else if (excl.error().code() != ErrorCode::Busy) {
          return excl;
        }
      }
    }
    if (header_raced) {
      continue;
    }

    if (mx_read_mark < mx_frame || mx_i == 0U) {
      for (std::uint32_t step = 0U; step < slot_span; ++step) {
        const std::uint32_t i = 1U + (((preferred_read_slot_ - 1U) + step) % slot_span);
        auto excl = LockSlots(WalReadLockSlot(i), 1U, SharedMemoryLockMode::Exclusive);
        if (excl.has_value()) {
          ShmBarrier();
          if (LoadLiveHeader(0U) == hdr_ && LoadLiveHeader(1U) == hdr_ &&
              LoadBackfill() <= mx_frame) {
            StoreReadMark(ReadMarkSlot{i}, mx_frame);
            ShmBarrier();
            mx_read_mark = mx_frame;
            mx_i = i;
          } else {
            header_raced = true;
          }
          UnlockSlotsNoThrow(WalReadLockSlot(i), 1U, SharedMemoryLockMode::Exclusive);
          break;
        }
        if (excl.error().code() != ErrorCode::Busy) {
          return excl;
        }
      }
    }
    if (header_raced) {
      continue;
    }

    if (mx_i == 0U) {
      continue;
    }

    auto shared = LockSlots(WalReadLockSlot(mx_i), 1U, SharedMemoryLockMode::Shared);
    if (!shared.has_value()) {
      if (shared.error().code() == ErrorCode::Busy) {
        continue;
      }
      return shared;
    }
    ShmBarrier();

    const WalIndexHeader live = LoadLiveHeader(0U);
    const std::uint32_t live_mark = LoadReadMark(mx_i);
    if ((!use_wal && live != hdr_) || live_mark != mx_read_mark) {
      UnlockSlotsNoThrow(WalReadLockSlot(mx_i), 1U, SharedMemoryLockMode::Shared);
      continue;
    }

    read_lock_ = static_cast<int>(mx_i);
    return {};
  }

  return std::unexpected(Protocol("WAL read snapshot retry limit exceeded"));
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

bool Wal::TryBeginReadTransactionUnchangedFast() noexcept {
  if (heap_shm_mode_ || read_lock_ >= 0 || !has_valid_header_ || shm_regions_.empty() ||
      shm_regions_[0].size() < kWalIndexTotalHdrSize) {
    return false;
  }
  if (!LiveHeaderMatchesCached(0U)) {
    return false;
  }
  ShmBarrier();
  if (!LiveHeaderMatchesCached(1U)) {
    return false;
  }

  const std::uint32_t mx_frame = hdr_.max_frame;
  const std::uint32_t backfill = LoadBackfill();
  std::uint32_t target_slot = 0U;
  const bool use_read_lock_zero = (backfill == mx_frame);
  if (!use_read_lock_zero) {
    if (LoadReadMark(preferred_read_slot_) == mx_frame) {
      target_slot = preferred_read_slot_;
    } else {
      const std::uint32_t slot_span = kWalReadMarkCount - 1U;
      for (std::uint32_t step = 0U; step < slot_span; ++step) {
        const std::uint32_t i = 1U + (((preferred_read_slot_ - 1U) + step) % slot_span);
        if (LoadReadMark(i) == mx_frame) {
          target_slot = i;
          break;
        }
      }
    }
    if (target_slot == 0U) {
      return false;
    }
  }

  try {
    const auto locked = LockSlots(WalReadLockSlot(target_slot), 1U, SharedMemoryLockMode::Shared);
    if (!locked.has_value()) {
      return false;
    }
  } catch (...) {
    return false;
  }
  ShmBarrier();
  if (!LiveHeaderMatchesCached(0U) ||
      (!use_read_lock_zero && LoadReadMark(target_slot) != mx_frame)) {
    UnlockSlotsNoThrow(WalReadLockSlot(target_slot), 1U, SharedMemoryLockMode::Shared);
    return false;
  }
  read_lock_ = static_cast<int>(target_slot);
  return true;
}

Status Wal::EndReadTransaction() {
  if (write_lock_) {
    auto ended_write = EndWriteTransaction();
    if (!ended_write.has_value()) {
      return ended_write;
    }
  }
  if (read_lock_ < 0) {
    return {};
  }
  if (heap_shm_mode_) {
    read_lock_ = -1;
    return {};
  }
  const auto slot = WalReadLockSlot(static_cast<std::uint32_t>(read_lock_));
  Status unlocked =
      db_file_.LockSharedMemory(SharedMemoryLockRange{.offset = slot, .count = 1U},
                                SharedMemoryLockOperation::Unlock, SharedMemoryLockMode::Shared);
  if (unlocked.has_value()) {
    read_lock_ = -1;
  }
  return unlocked;
}

bool Wal::TryEndReadTransactionFast() noexcept {
  if (write_lock_ || read_lock_ < 0) {
    return false;
  }
  if (heap_shm_mode_) {
    read_lock_ = -1;
    return true;
  }
  const auto slot = WalReadLockSlot(static_cast<std::uint32_t>(read_lock_));
  try {
    const auto unlocked =
        db_file_.LockSharedMemory(SharedMemoryLockRange{.offset = slot, .count = 1U},
                                  SharedMemoryLockOperation::Unlock, SharedMemoryLockMode::Shared);
    if (!unlocked.has_value()) {
      return false;
    }
  } catch (...) {
    return false;
  }
  read_lock_ = -1;
  return true;
}

Result<std::optional<std::uint32_t>> Wal::FindFrame(PageNumber page_number) {
  if (read_lock_ < 0) {
    return std::unexpected(Misuse("WAL page lookup requires an active read transaction"));
  }
  if (read_lock_ == 0 || hdr_.max_frame == 0U) {
    return std::optional<std::uint32_t>{};
  }

  const std::uint32_t last_region = WalFrameRegion(hdr_.max_frame);
  std::uint32_t found_frame = 0U;

  for (std::uint32_t r = last_region + 1U; r > 0U; --r) {
    const std::uint32_t region = r - 1U;
    auto mapped = MapRegion(region, false);
    if (!mapped.has_value()) {
      return std::unexpected(std::move(mapped.error()));
    }
    if (mapped->empty()) {
      return std::unexpected(Corruption("WAL-index region is unexpectedly missing"));
    }

    const std::uint32_t i_zero = WalRegionZeroFrame(region);
    const std::uint32_t max_slot =
        std::min(RegionCapacity(region), hdr_.max_frame > i_zero ? (hdr_.max_frame - i_zero) : 0U);

    std::uint16_t key = WalHash(page_number);
    bool terminated = false;
    for (std::uint32_t probe = 0; probe < kWalHashtableNSlot; ++probe) {
      const std::size_t hash_offset = RegionHashByteOffset(key);
      const std::uint16_t slot =
          AtomicLoadU16(*mapped, ByteOffset{hash_offset}, std::memory_order_acquire);
      if (slot == 0U) {
        terminated = true;
        break;
      }
      if (slot <= max_slot) {
        const std::size_t pgno_offset = RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot);
        const std::uint32_t candidate_pgno =
            AtomicLoadU32(*mapped, ByteOffset{pgno_offset}, std::memory_order_relaxed);
        if (candidate_pgno == page_number.value()) {
          const std::uint32_t candidate_frame = i_zero + slot;
          if (candidate_frame > found_frame) {
            found_frame = candidate_frame;
          }
        }
      }
      key = WalNextHash(key);
    }

    if (!terminated) {
      return std::unexpected(Corruption("WAL-index hash table has no terminating empty slot"));
    }
    if (found_frame != 0U) {
      return std::optional<std::uint32_t>{found_frame};
    }
  }

  return std::optional<std::uint32_t>{};
}

Status Wal::ReadFrame(std::uint32_t frame_number, MutableByteView output) {
  if (frame_number == 0U || frame_number > hdr_.max_frame) {
    return std::unexpected(Misuse("WAL frame number is out of range"));
  }
  if (output.size() != page_size_.value()) {
    return std::unexpected(Misuse("WAL frame output buffer size does not match page size"));
  }
  auto ensured = EnsureWalFileOpen(false);
  if (!ensured.has_value()) {
    return ensured;
  }
  if (wal_file_ == nullptr) {
    return std::unexpected(Io("WAL file is unavailable while reading frame"));
  }
  const std::uint64_t payload_offset =
      WalFrameOffset(frame_number, page_size_) + kWalFrameHeaderSize;
  auto read = wal_file_->ReadAt(output, FileOffset{payload_offset});
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  if (read->bytes_read().value() < page_size_.value()) {
    return std::unexpected(Io("short read while reading WAL frame payload"));
  }
  return {};
}

Status Wal::BeginWriteTransaction() {
  if (read_only_ || heap_shm_mode_) {
    return std::unexpected(Error::Create(ErrorCode::ReadOnly, "cannot write on a read-only WAL"));
  }
  if (read_lock_ < 0) {
    return std::unexpected(Misuse("WAL write transaction requires an active read transaction"));
  }
  if (write_lock_) {
    return {};
  }

  auto locked = LockSlots(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
  if (!locked.has_value()) {
    return locked;
  }

  // Verify the reader snapshot is still the latest committed WAL state (SQLITE_BUSY_SNAPSHOT).
  ShmBarrier();
  const WalIndexHeader live = LoadLiveHeader(0U);
  if (live != hdr_) {
    UnlockSlotsNoThrow(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
    return std::unexpected(Busy("WAL snapshot is out of date for write upgrade"));
  }

  write_lock_ = true;
  write_start_hdr_ = hdr_;
  return {};
}

Result<WalConcurrentCommitValidation> Wal::BeginConcurrentCommit(
    const PageBitvec* touched_pages, bool read_page1, bool dirty_page1, bool image_size_changed,
    std::uint32_t snapshot_page_count) {
  if (read_only_ || heap_shm_mode_) {
    return std::unexpected(Error::Create(ErrorCode::ReadOnly, "cannot write on a read-only WAL"));
  }
  if (read_lock_ < 0) {
    return std::unexpected(Misuse("WAL concurrent commit requires an active read transaction"));
  }
  if (write_lock_) {
    return std::unexpected(Misuse("WAL write transaction is already active"));
  }

  auto locked = LockSlots(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
  if (!locked.has_value()) {
    return std::unexpected(std::move(locked.error()));
  }

  const auto fail_snapshot = [&]() -> Result<WalConcurrentCommitValidation> {
    UnlockSlotsNoThrow(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
    return std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
  };

  ShmBarrier();
  const WalIndexHeader live = LoadLiveHeader(0U);
  const WalIndexHeader live_copy = LoadLiveHeader(1U);
  if (live != live_copy || !ValidateWalIndexHeader(live)) {
    return fail_snapshot();
  }

  if (live == hdr_) {
    concurrent_commit_snapshot_hdr_ = hdr_;
    write_lock_ = true;
    write_start_hdr_ = hdr_;
    return WalConcurrentCommitValidation{
        .other_committed = false,
        .other_wrote_page1 = false,
        .live_page_count = live.page_count,
        .live_page1_frame = 0U,
    };
  }

  // Verify WAL continuity since our snapshot (no restart/reset/shrinkage/wraparound).
  if (live.max_frame <= hdr_.max_frame || live.encoded_page_size != hdr_.encoded_page_size ||
      live.big_endian_checksum != hdr_.big_endian_checksum) {
    return fail_snapshot();
  }
  if (hdr_.max_frame > 0U) {
    if (live.salt != hdr_.salt) {
      return fail_snapshot();
    }
  } else {
    if ((!IsAllZeroSalt(hdr_.salt) && live.salt != hdr_.salt) || LoadBackfill() != 0U ||
        live.max_frame == 0U) {
      return fail_snapshot();
    }
  }
  if (live.page_count == 0U || live.page_count < snapshot_page_count) {
    return fail_snapshot();
  }
  if (image_size_changed && live.page_count != snapshot_page_count) {
    return fail_snapshot();
  }

  bool other_wrote_page1 = false;
  bool other_written_pages_overflow = false;
  std::uint32_t live_page1_frame = 0U;
  constexpr std::size_t kMaxTrackedOtherPages = 256U;
  std::vector<PageNumber> other_written_pages;
  std::uint32_t frame = hdr_.max_frame + 1U;
  while (frame <= live.max_frame) {
    const std::uint32_t region = WalFrameRegion(frame);
    auto mapped = MapRegion(region, false);
    if (!mapped.has_value()) {
      UnlockSlotsNoThrow(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
      return std::unexpected(std::move(mapped.error()));
    }
    if (mapped->empty()) {
      return fail_snapshot();
    }
    const std::uint32_t i_zero = WalRegionZeroFrame(region);
    const std::uint32_t cap = RegionCapacity(region);
    const auto region_last_frame = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(live.max_frame, static_cast<std::uint64_t>(i_zero) + cap));
    for (std::uint32_t f = frame;; ++f) {
      const std::uint32_t slot = f - i_zero;
      const std::size_t pgno_offset = RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot);
      const std::uint32_t pgno =
          AtomicLoadU32(*mapped, ByteOffset{pgno_offset}, std::memory_order_acquire);
      if (pgno == 0U) {
        return fail_snapshot();
      }
      if (pgno == 1U) {
        other_wrote_page1 = true;
        live_page1_frame = f;
        if (read_page1 || dirty_page1 || image_size_changed) {
          return fail_snapshot();
        }
      } else if (touched_pages != nullptr && pgno <= touched_pages->size() &&
                 touched_pages->Test(PageNumber{pgno})) {
        return fail_snapshot();
      }
      if (!other_written_pages_overflow) {
        if (other_written_pages.size() < kMaxTrackedOtherPages) {
          try {
            other_written_pages.emplace_back(pgno);
          } catch (const std::bad_alloc&) {
            other_written_pages_overflow = true;
            other_written_pages.clear();
          }
        } else {
          other_written_pages_overflow = true;
          other_written_pages.clear();
        }
      }
      if (f == region_last_frame) {
        break;
      }
    }
    if (region_last_frame == std::numeric_limits<std::uint32_t>::max()) {
      break;
    }
    frame = region_last_frame + 1U;
  }

  concurrent_commit_snapshot_hdr_ = hdr_;
  hdr_ = live;
  write_lock_ = true;
  write_start_hdr_ = live;
  return WalConcurrentCommitValidation{
      .other_committed = true,
      .other_wrote_page1 = other_wrote_page1,
      .other_written_pages_overflow = other_written_pages_overflow,
      .live_page_count = live.page_count,
      .live_page1_frame = live_page1_frame,
      .other_written_pages = std::move(other_written_pages),
  };
}

Status Wal::AbortConcurrentCommit() {
  if (!write_lock_) {
    return {};
  }
  hdr_ = concurrent_commit_snapshot_hdr_;
  write_start_hdr_ = hdr_;
  return EndWriteTransaction();
}

Status Wal::UndoConcurrentCommit() {
  if (!write_lock_) {
    return {};
  }
  const std::uint32_t previous_max = hdr_.max_frame;
  hdr_ = write_start_hdr_;
  Status cleanup_status{};
  if (previous_max != hdr_.max_frame) {
    cleanup_status = CleanupHash();
  }
  hdr_ = concurrent_commit_snapshot_hdr_;
  write_start_hdr_ = hdr_;
  if (has_valid_header_) {
    CacheHeaderWords();
  }
  Status end_status = EndWriteTransaction();
  if (!cleanup_status.has_value()) {
    return cleanup_status;
  }
  return end_status;
}

Status Wal::EndWriteTransaction() {
  if (!write_lock_) {
    return {};
  }
  write_lock_ = false;
  if (heap_shm_mode_) {
    return {};
  }
  return db_file_.LockSharedMemory(SharedMemoryLockRange{.offset = kWalWriteLock, .count = 1U},
                                   SharedMemoryLockOperation::Unlock,
                                   SharedMemoryLockMode::Exclusive);
}

WalSavepoint Wal::Savepoint() const noexcept {
  return WalSavepoint{
      .max_frame = hdr_.max_frame,
      .page_count = hdr_.page_count,
      .frame_checksum = hdr_.frame_checksum,
      .checkpoint_sequence = checkpoint_sequence_,
  };
}

Status Wal::RollbackToSavepoint(const WalSavepoint& savepoint) {
  if (!write_lock_) {
    return std::unexpected(Misuse("WAL savepoint rollback requires an active write transaction"));
  }
  if (savepoint.checkpoint_sequence != checkpoint_sequence_) {
    // A WAL restart occurred after this savepoint was created: rewind to frame 0 of the
    // restarted WAL so the next AppendFrames() rewrites the WAL header with fresh checksums.
    hdr_.max_frame = 0U;
    hdr_.page_count = savepoint.page_count;
    return CleanupHash();
  }
  if (savepoint.max_frame > hdr_.max_frame) {
    return std::unexpected(Misuse("WAL savepoint frame exceeds current WAL frame"));
  }
  if (savepoint.max_frame == hdr_.max_frame) {
    return {};
  }
  hdr_.max_frame = savepoint.max_frame;
  hdr_.page_count = savepoint.page_count;
  hdr_.frame_checksum = savepoint.frame_checksum;
  return CleanupHash();
}

Status Wal::Undo() {
  if (!write_lock_) {
    return {};
  }
  const std::uint32_t previous_max = hdr_.max_frame;
  if (!shm_regions_.empty() && !shm_regions_[0].empty()) {
    const WalIndexHeader live = LoadLiveHeader(0U);
    if (ValidateWalIndexHeader(live)) {
      hdr_ = live;
    } else {
      hdr_ = write_start_hdr_;
    }
  } else {
    hdr_ = write_start_hdr_;
  }
  if (has_valid_header_) {
    CacheHeaderWords();
  }
  if (previous_max != hdr_.max_frame) {
    return CleanupHash();
  }
  return {};
}

Status Wal::AppendToIndex(std::uint32_t frame_number, PageNumber page_number) {
  const std::uint32_t region = WalFrameRegion(frame_number);
  const std::uint32_t slot = frame_number - WalRegionZeroFrame(region);
  auto mapped = MapRegion(region, true);
  if (!mapped.has_value()) {
    return std::unexpected(std::move(mapped.error()));
  }

  // If this is the first frame in a region (slot == 1), clear the region's page/hash area.
  if (slot == 1U) {
    const std::size_t skip = region == 0U ? kWalIndexTotalHdrSize : 0U;
    for (std::size_t offset = skip; offset < kWalIndexRegionSize; offset += sizeof(std::uint32_t)) {
      AtomicStoreU32(*mapped, ByteOffset{offset}, 0U, std::memory_order_relaxed);
    }
  } else {
    // If a crashed writer left uncommitted entries beyond mxFrame, clean them before inserting.
    const std::size_t pgno_offset = RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot);
    if (AtomicLoadU32(*mapped, ByteOffset{pgno_offset}, std::memory_order_relaxed) != 0U) {
      auto cleaned = CleanupHash();
      if (!cleaned.has_value()) {
        return cleaned;
      }
    }
  }
  return InsertHashIntoShm(*mapped, region, slot, page_number);
}

Status Wal::CleanupHash() {
  if (hdr_.max_frame == 0U) {
    if (!shm_regions_.empty() && shm_regions_[0].size() >= kWalIndexRegionSize) {
      for (std::size_t offset = kWalIndexTotalHdrSize; offset < kWalIndexRegionSize;
           offset += sizeof(std::uint32_t)) {
        AtomicStoreU32(shm_regions_[0], ByteOffset{offset}, 0U, std::memory_order_relaxed);
      }
    }
    return {};
  }

  const std::uint32_t region = WalFrameRegion(hdr_.max_frame);
  auto mapped = MapRegion(region, false);
  if (!mapped.has_value()) {
    return std::unexpected(std::move(mapped.error()));
  }
  if (mapped->empty()) {
    return {};
  }

  const std::uint32_t i_zero = WalRegionZeroFrame(region);
  const std::uint32_t limit = hdr_.max_frame - i_zero;
  const std::uint32_t capacity = RegionCapacity(region);

  // Zero ONLY hash slots pointing past limit so concurrent readers probing 1..limit
  // never observe missing entries (matches SQLite walCleanupHash).
  for (std::uint32_t i = 0U; i < kWalHashtableNSlot; ++i) {
    const std::size_t hash_offset = RegionHashByteOffset(static_cast<std::uint16_t>(i));
    if (AtomicLoadU16(*mapped, ByteOffset{hash_offset}, std::memory_order_relaxed) > limit) {
      AtomicStoreU16(*mapped, ByteOffset{hash_offset}, 0U, std::memory_order_release);
    }
  }

  // Zero aPgno entries beyond limit.
  for (std::uint32_t slot = limit + 1U; slot <= capacity; ++slot) {
    const std::size_t pgno_offset = RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot);
    AtomicStoreU32(*mapped, ByteOffset{pgno_offset}, 0U, std::memory_order_relaxed);
  }
  return {};
}

Status Wal::RestartHeader() {
  // Sync checkpoint_sequence_ from an existing WAL header so long-lived connections that attached
  // to an existing -shm (or missed an intermediate restart by another connection) never regress
  // checkpoint_sequence.
  if (const auto ensured = EnsureWalFileOpen(false); ensured.has_value() && wal_file_ != nullptr) {
    if (const auto sz = wal_file_->Size(); sz.has_value() && sz->value() >= kWalHeaderSize) {
      std::array<std::byte, kWalHeaderSize> raw{};
      if (const auto rd = wal_file_->ReadAt(raw, FileOffset{0});
          rd.has_value() && rd->bytes_read().value() == kWalHeaderSize) {
        if (const auto dec = DecodeWalHeader(raw); dec.has_value() && dec->has_value()) {
          checkpoint_sequence_ = std::max(checkpoint_sequence_, (*dec)->checkpoint_sequence);
        }
      }
    }
  }
  ++checkpoint_sequence_;
  hdr_.max_frame = 0U;
  IncrementSaltFirstWord(hdr_.salt);
  auto random = vfs_.RandomBytes(MutableByteView{hdr_.salt.data() + 4U, 4U});
  if (!random.has_value()) {
    return random;
  }
  auto written = WriteIndexHeader();
  if (!written.has_value()) {
    return written;
  }
  StoreBackfill(0U);
  StoreBackfillAttempted(0U);
  StoreReadMark(ReadMarkSlot{1U}, 0U);
  for (std::uint32_t i = 2U; i < kWalReadMarkCount; ++i) {
    StoreReadMark(ReadMarkSlot{i}, kWalReadMarkNotUsed);
  }
  ShmBarrier();
  return {};
}

Status Wal::RestartLogForWrite() {
  if (read_lock_ != 0) {
    return {};
  }

  // Holding READ_LOCK(0) means nBackfill == mxFrame when our snapshot began.
  // Try acquiring exclusive READ_LOCK(1..4) to restart the WAL at frame 1.
  if (hdr_.max_frame > 0U && LoadBackfill() == hdr_.max_frame) {
    auto readers_locked =
        LockSlots(WalReadLockSlot(1U), kWalReadMarkCount - 1U, SharedMemoryLockMode::Exclusive);
    if (readers_locked.has_value()) {
      const ShmLockGuard readers_guard{*this, WalReadLockSlot(1U), kWalReadMarkCount - 1U,
                                       SharedMemoryLockMode::Exclusive};
      Status restarted = RestartHeader();
      if (!restarted.has_value()) {
        return restarted;
      }
      write_start_hdr_ = hdr_;
    } else if (readers_locked.error().code() != ErrorCode::Busy) {
      return readers_locked;
    }
  }

  // Transition off READ_LOCK(0) onto READ_LOCK(1..4) so subsequent reads inside or after
  // this write transaction inspect WAL frames and do not hold READ_LOCK(0).
  UnlockSlotsNoThrow(WalReadLockSlot(0U), 1U, SharedMemoryLockMode::Shared);
  read_lock_ = -1;
  bool unused_changed = false;
  return BeginReadTransaction(unused_changed, true, nullptr);
}

Status Wal::WriteWalFileHeader() {
  auto ensured = EnsureWalFileOpen(true);
  if (!ensured.has_value()) {
    return ensured;
  }
  if (checkpoint_sequence_ == 0U || IsAllZeroSalt(hdr_.salt)) {
    auto random = vfs_.RandomBytes(MutableByteView{hdr_.salt.data(), hdr_.salt.size()});
    if (!random.has_value()) {
      return random;
    }
  }
  const WalChecksumByteOrder order = hdr_.big_endian_checksum != 0U
                                         ? WalChecksumByteOrder::BigEndian
                                         : WalChecksumByteOrder::LittleEndian;
  WalHeader wal_hdr{
      .checksum_order = order,
      .format_version = kWalFormatVersion,
      .page_size = page_size_,
      .checkpoint_sequence = checkpoint_sequence_,
      .salt = hdr_.salt,
      .checksum = {},
  };
  std::array<std::byte, kWalHeaderSize> raw_header{};
  auto encoded = EncodeWalHeader(wal_hdr, raw_header);
  if (!encoded.has_value()) {
    return encoded;
  }
  auto written = wal_file_->WriteAt(ByteView{raw_header.data(), raw_header.size()}, FileOffset{0});
  if (!written.has_value()) {
    return written;
  }
  hdr_.frame_checksum = wal_hdr.checksum;
  hdr_.encoded_page_size = EncodeWalIndexPageSize(page_size_);
  return {};
}

Status Wal::AppendFrames(std::span<const WalFrameWrite> frames, std::uint32_t db_size_on_commit,
                         std::optional<SyncMode> sync_mode) try {
  if (!write_lock_) {
    return std::unexpected(Misuse("WAL frame append requires an active write transaction"));
  }
  if (frames.empty()) {
    return {};
  }
  auto ensured = EnsureWalFileOpen(true);
  if (!ensured.has_value()) {
    return ensured;
  }

  // If holding READ_LOCK(0), attempt WAL restart and transition to READ_LOCK(1..4).
  if (read_lock_ == 0) {
    auto transitioned = RestartLogForWrite();
    if (!transitioned.has_value()) {
      return transitioned;
    }
  }

  if (hdr_.max_frame == 0U) {
    auto header_status = WriteWalFileHeader();
    if (!header_status.has_value()) {
      return header_status;
    }
  }

  if (frames.size() > std::numeric_limits<std::uint32_t>::max() - hdr_.max_frame) {
    return std::unexpected(Full("WAL frame count exceeds 32-bit limit"));
  }

  const WalChecksumByteOrder order = hdr_.big_endian_checksum != 0U
                                         ? WalChecksumByteOrder::BigEndian
                                         : WalChecksumByteOrder::LittleEndian;
  const std::size_t frame_size = kWalFrameHeaderSize + page_size_.value();
  constexpr std::size_t kMaxBatchFrames = 16U;
  const std::size_t target_batch_frames = std::min(frames.size(), kMaxBatchFrames);
  const std::size_t desired_bytes = target_batch_frames * frame_size;
  std::size_t max_batch_frames = 1U;
  if (frame_write_scratch_.size().value() < desired_bytes) {
    try {
      frame_write_scratch_ = ByteBuffer{ByteCount{desired_bytes}};
      max_batch_frames = target_batch_frames;
    } catch (const std::bad_alloc&) {
      if (frame_write_scratch_.size().value() < frame_size) {
        frame_write_scratch_ = ByteBuffer{ByteCount{frame_size}};
      }
      max_batch_frames = 1U;
    }
  } else {
    max_batch_frames =
        std::min(target_batch_frames, frame_write_scratch_.size().value() / frame_size);
    if (max_batch_frames == 0U) {
      max_batch_frames = 1U;
    }
  }

  std::array<WalChecksum, kMaxBatchFrames> batch_cksums{};
  std::size_t i = 0U;
  while (i < frames.size()) {
    const std::size_t batch_count = std::min(max_batch_frames, frames.size() - i);
    const std::uint32_t first_frame_no = hdr_.max_frame + 1U;
    WalChecksum running_cksum = hdr_.frame_checksum;
    const MutableByteView scratch = frame_write_scratch_.mutable_view();
    for (std::size_t b = 0U; b < batch_count; ++b) {
      const WalFrameWrite& frame = frames[i + b];
      if (frame.bytes.size() != page_size_.value()) {
        return std::unexpected(Misuse("WAL frame payload size does not match page size"));
      }
      const std::uint32_t db_size = (i + b + 1U == frames.size()) ? db_size_on_commit : 0U;
      const std::size_t slot_offset = b * frame_size;
      auto encoded = EncodeWalFrameHeader(
          frame.page_number, db_size, hdr_.salt, order, running_cksum, frame.bytes,
          scratch.subspan(slot_offset, kWalFrameHeaderSize).first<24U>());
      if (!encoded.has_value()) {
        return encoded;
      }
      std::memcpy(scratch.data() + slot_offset + kWalFrameHeaderSize, frame.bytes.data(),
                  frame.bytes.size());
      batch_cksums[b] = running_cksum;
    }

    const std::uint64_t offset = WalFrameOffset(first_frame_no, page_size_);
    auto written = wal_file_->WriteAt(frame_write_scratch_.view().first(batch_count * frame_size),
                                      FileOffset{offset});
    if (!written.has_value()) {
      return written;
    }

    for (std::size_t b = 0U; b < batch_count; ++b) {
      const std::uint32_t frame_no = first_frame_no + static_cast<std::uint32_t>(b);
      auto indexed = AppendToIndex(frame_no, frames[i + b].page_number);
      if (!indexed.has_value()) {
        return indexed;
      }
      hdr_.max_frame = frame_no;
      hdr_.frame_checksum = batch_cksums[b];
    }
    i += batch_count;
  }

  if (db_size_on_commit != 0U) {
    if (sync_mode.has_value()) {
      auto synced = wal_file_->Sync(SyncOptions{.mode = *sync_mode, .data_only = false});
      if (!synced.has_value()) {
        return synced;
      }
    }
    hdr_.page_count = db_size_on_commit;
    ++hdr_.change_counter;
    auto published = WriteIndexHeader();
    if (!published.has_value()) {
      return published;
    }
    write_start_hdr_ = hdr_;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<WalCheckpointResult> Wal::Checkpoint(WalCheckpointMode mode, const BusyHandler* busy_handler,
                                            const std::atomic<bool>* interrupt_flag,
                                            std::optional<SyncMode> sync_mode) try {
  if (read_only_ || heap_shm_mode_) {
    return std::unexpected(
        Error::Create(ErrorCode::ReadOnly, "cannot checkpoint on a read-only WAL"));
  }
  if (read_lock_ >= 0 || write_lock_) {
    return std::unexpected(
        Misuse("WAL checkpoint cannot execute during an active WAL transaction"));
  }

  auto region0 = MapRegion(0U, true);
  if (!region0.has_value()) {
    return std::unexpected(std::move(region0.error()));
  }

  const auto make_busy_result = [&]() noexcept -> WalCheckpointResult {
    const std::uint32_t backfill = LoadBackfill();
    std::uint32_t log_frames = hdr_.max_frame;
    if (!shm_regions_.empty() && !shm_regions_[0].empty()) {
      const WalIndexHeader live = LoadLiveHeader(0U);
      if (ValidateWalIndexHeader(live)) {
        log_frames = live.max_frame;
      }
    }
    if (log_frames < backfill) {
      log_frames = backfill;
    }
    return WalCheckpointResult{
        .busy = true,
        .log_frames = log_frames,
        .checkpointed_frames = backfill,
    };
  };

  // SQLite never invokes the busy handler on WAL_CKPT_LOCK, and NOOP skips locking altogether.
  std::optional<ShmLockGuard> ckpt_guard;
  if (mode != WalCheckpointMode::NoOp) {
    auto ckpt_locked = LockSlots(kWalCkptLock, 1U, SharedMemoryLockMode::Exclusive);
    if (!ckpt_locked.has_value()) {
      if (ckpt_locked.error().code() == ErrorCode::Busy) {
        return make_busy_result();
      }
      return std::unexpected(std::move(ckpt_locked.error()));
    }
    ckpt_guard.emplace(*this, kWalCkptLock, std::uint8_t{1U}, SharedMemoryLockMode::Exclusive);
  }

  const BusyHandler* active_busy =
      (mode == WalCheckpointMode::Passive || mode == WalCheckpointMode::NoOp) ? nullptr
                                                                              : busy_handler;
  std::uint32_t busy_attempts = 0U;
  std::optional<ShmLockGuard> write_guard;
  bool checkpoint_busy = false;

  if (mode != WalCheckpointMode::Passive && mode != WalCheckpointMode::NoOp) {
    auto wlock = BusyLockSlots(kWalWriteLock, 1U, active_busy, interrupt_flag, busy_attempts);
    if (wlock.has_value()) {
      write_guard.emplace(*this, kWalWriteLock, std::uint8_t{1U}, SharedMemoryLockMode::Exclusive);
    } else if (wlock.error().code() == ErrorCode::Busy) {
      // Matches SQLite: if WAL_WRITE_LOCK is busy, fall back to a PASSIVE checkpoint
      // without waiting on readers and still report busy = true.
      mode = WalCheckpointMode::Passive;
      active_busy = nullptr;
      checkpoint_busy = true;
    } else {
      return std::unexpected(std::move(wlock.error()));
    }
  }

  // Refresh the latest committed header from -shm.
  bool header_changed = false;
  auto header_ok = TryReadIndexHeader(header_changed);
  if (!header_ok.has_value()) {
    return std::unexpected(std::move(header_ok.error()));
  }
  if (!*header_ok) {
    bool needs_recover = true;
    if (!write_guard.has_value()) {
      auto wlock = BusyLockSlots(kWalWriteLock, 1U, active_busy, interrupt_flag, busy_attempts);
      if (!wlock.has_value()) {
        if (wlock.error().code() == ErrorCode::Busy) {
          return make_busy_result();
        }
        return std::unexpected(std::move(wlock.error()));
      }
      write_guard.emplace(*this, kWalWriteLock, std::uint8_t{1U}, SharedMemoryLockMode::Exclusive);
      // Re-check header now that we hold WAL_WRITE_LOCK in case a concurrent writer was mid-publish
      // during our unlocked probe above.
      auto rechecked = TryReadIndexHeader(header_changed);
      if (!rechecked.has_value()) {
        return std::unexpected(std::move(rechecked.error()));
      }
      needs_recover = !*rechecked;
    }
    if (needs_recover) {
      if (!ckpt_guard.has_value()) {
        auto cl = BusyLockSlots(kWalCkptLock, 1U, active_busy, interrupt_flag, busy_attempts);
        if (!cl.has_value()) {
          if (cl.error().code() == ErrorCode::Busy) {
            return make_busy_result();
          }
          return std::unexpected(std::move(cl.error()));
        }
        ckpt_guard.emplace(*this, kWalCkptLock, std::uint8_t{1U}, SharedMemoryLockMode::Exclusive);
      }
      auto rcvr = LockSlots(kWalRecoverLock, 1U, SharedMemoryLockMode::Exclusive);
      if (!rcvr.has_value()) {
        if (rcvr.error().code() == ErrorCode::Busy) {
          return make_busy_result();
        }
        return std::unexpected(std::move(rcvr.error()));
      }
      const ShmLockGuard rcvr_guard{*this, kWalRecoverLock, 1U, SharedMemoryLockMode::Exclusive};

      auto rlocks =
          LockSlots(WalReadLockSlot(1U), kWalReadMarkCount - 1U, SharedMemoryLockMode::Exclusive);
      if (!rlocks.has_value()) {
        if (rlocks.error().code() == ErrorCode::Busy) {
          return make_busy_result();
        }
        return std::unexpected(std::move(rlocks.error()));
      }
      const ShmLockGuard rlocks_guard{*this, WalReadLockSlot(1U), kWalReadMarkCount - 1U,
                                      SharedMemoryLockMode::Exclusive};

      Status recovered = RecoverIndex(interrupt_flag);
      if (!recovered.has_value()) {
        return std::unexpected(std::move(recovered.error()));
      }
      header_changed = true;
    }
  }

  if (mode == WalCheckpointMode::NoOp) {
    return WalCheckpointResult{
        .busy = false,
        .log_frames = hdr_.max_frame,
        .checkpointed_frames = LoadBackfill(),
    };
  }

  std::uint32_t mx_safe_frame = hdr_.max_frame;
  const std::uint32_t mx_page = hdr_.page_count;
  const std::uint32_t initial_backfill = LoadBackfill();

  if (initial_backfill < mx_safe_frame) {
    // Check reader marks 1..4 to determine how far backfilling is safe.
    for (std::uint32_t i = 1U; i < kWalReadMarkCount; ++i) {
      const std::uint32_t mark = LoadReadMark(i);
      if (mark != kWalReadMarkNotUsed && mx_safe_frame > mark) {
        auto rlock =
            BusyLockSlots(WalReadLockSlot(i), 1U, active_busy, interrupt_flag, busy_attempts);
        if (rlock.has_value()) {
          const ShmLockGuard rmark_guard{*this, WalReadLockSlot(i), 1U,
                                         SharedMemoryLockMode::Exclusive};
          const std::uint32_t new_mark = (i == 1U) ? mx_safe_frame : kWalReadMarkNotUsed;
          StoreReadMark(ReadMarkSlot{i}, new_mark);
          ShmBarrier();
        } else if (rlock.error().code() == ErrorCode::Busy) {
          mx_safe_frame = mark;
          active_busy = nullptr;
          checkpoint_busy = true;
        } else {
          return std::unexpected(std::move(rlock.error()));
        }
      }
    }

    if (initial_backfill < mx_safe_frame) {
      std::vector<std::pair<std::uint32_t, std::uint32_t>> entries;
      entries.reserve(mx_safe_frame - initial_backfill);
      const std::uint32_t first_region = WalFrameRegion(initial_backfill + 1U);
      const std::uint32_t last_region = WalFrameRegion(mx_safe_frame);
      for (std::uint32_t region = first_region; region <= last_region; ++region) {
        auto mapped = MapRegion(region, false);
        if (!mapped.has_value()) {
          return std::unexpected(std::move(mapped.error()));
        }
        if (mapped->empty()) {
          return std::unexpected(Corruption("WAL-index region missing during checkpoint"));
        }
        const std::uint32_t i_zero = WalRegionZeroFrame(region);
        const std::uint32_t start_frame = std::max(initial_backfill + 1U, i_zero + 1U);
        const std::uint64_t region_cap_end =
            static_cast<std::uint64_t>(i_zero) + RegionCapacity(region);
        const auto end_frame =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(mx_safe_frame, region_cap_end));
        std::uint32_t f = start_frame;
        while (true) {
          const std::uint32_t slot = f - i_zero;
          const std::size_t pgno_offset =
              RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot);
          const std::uint32_t pgno =
              AtomicLoadU32(*mapped, ByteOffset{pgno_offset}, std::memory_order_relaxed);
          if (pgno > 0U && pgno <= mx_page) {
            entries.emplace_back(pgno, f);
          }
          if (f == end_frame) {
            break;
          }
          ++f;
        }
      }

      std::ranges::sort(entries, [](const auto& lhs, const auto& rhs) {
        if (lhs.first != rhs.first) {
          return lhs.first < rhs.first;
        }
        return lhs.second > rhs.second;
      });
      const auto dup_range = std::ranges::unique(
          entries, [](const auto& lhs, const auto& rhs) { return lhs.first == rhs.first; });
      entries.erase(dup_range.begin(), dup_range.end());

      // Lock READ_LOCK(0) exclusive while writing backfilled pages to the main DB file.
      auto read0 =
          BusyLockSlots(WalReadLockSlot(0U), 1U, active_busy, interrupt_flag, busy_attempts);
      if (!read0.has_value()) {
        if (read0.error().code() == ErrorCode::Busy) {
          checkpoint_busy = true;
        } else {
          return std::unexpected(std::move(read0.error()));
        }
      } else {
        const ShmLockGuard read0_guard{*this, WalReadLockSlot(0U), 1U,
                                       SharedMemoryLockMode::Exclusive};
        const WalIndexHeader live = LoadLiveHeader(0U);
        if (live.salt == hdr_.salt) {
          auto ensured = EnsureWalFileOpen(false);
          if (!ensured.has_value()) {
            return std::unexpected(std::move(ensured.error()));
          }
          if (wal_file_ == nullptr) {
            return std::unexpected(Io("WAL file missing during checkpoint backfill"));
          }

          StoreBackfillAttempted(mx_safe_frame);
          if (sync_mode.has_value()) {
            auto wal_synced = wal_file_->Sync(SyncOptions{.mode = *sync_mode, .data_only = false});
            if (!wal_synced.has_value()) {
              return std::unexpected(std::move(wal_synced.error()));
            }
          }

          const std::size_t ps = page_size_.value();
          const std::size_t frame_size = kWalFrameHeaderSize + ps;
          constexpr std::size_t kMaxCheckpointRun = 16U;
          std::size_t max_run = 1U;
          const std::size_t desired_run = std::min(entries.size(), kMaxCheckpointRun);
          const std::size_t desired_buf = desired_run * frame_size;
          if (frame_write_scratch_.size().value() < desired_buf) {
            try {
              frame_write_scratch_ = ByteBuffer{ByteCount{desired_buf}};
              max_run = desired_run;
            } catch (const std::bad_alloc&) {
              if (frame_write_scratch_.size().value() < frame_size) {
                frame_write_scratch_ = ByteBuffer{ByteCount{frame_size}};
              }
              max_run = 1U;
            }
          } else {
            max_run = std::min(desired_run, frame_write_scratch_.size().value() / frame_size);
            if (max_run == 0U) {
              max_run = 1U;
            }
          }

          const MutableByteView scratch = frame_write_scratch_.mutable_view();
          std::size_t idx = 0U;
          while (idx < entries.size()) {
            if (IsFlagInterrupted(interrupt_flag)) {
              return std::unexpected(Interrupted("WAL checkpoint was interrupted"));
            }
            const std::uint32_t start_pgno = entries[idx].first;
            const std::uint32_t start_frame = entries[idx].second;
            std::size_t run = 1U;
            bool frames_sequential = true;
            while (run < max_run && idx + run < entries.size() &&
                   entries[idx + run].first == start_pgno + static_cast<std::uint32_t>(run)) {
              if (entries[idx + run].second != start_frame + static_cast<std::uint32_t>(run)) {
                frames_sequential = false;
              }
              ++run;
            }
            if (run > 1U && frames_sequential) {
              const std::uint64_t wal_offset = WalFrameOffset(start_frame, page_size_);
              const std::size_t total_read = run * frame_size;
              auto read = wal_file_->ReadAt(scratch.first(total_read), FileOffset{wal_offset});
              if (!read.has_value()) {
                return std::unexpected(std::move(read.error()));
              }
              if (read->bytes_read().value() < total_read) {
                return std::unexpected(Io("short read while checkpointing WAL frame"));
              }
              // Pack page payloads contiguously at the front of scratch (dst <= src always).
              for (std::size_t k = 0U; k < run; ++k) {
                std::memmove(scratch.data() + (k * ps),
                             scratch.data() + (k * frame_size) + kWalFrameHeaderSize, ps);
              }
            } else {
              for (std::size_t k = 0U; k < run; ++k) {
                const std::uint64_t wal_offset =
                    WalFrameOffset(entries[idx + k].second, page_size_) + kWalFrameHeaderSize;
                auto read = wal_file_->ReadAt(scratch.subspan(k * ps, ps), FileOffset{wal_offset});
                if (!read.has_value()) {
                  return std::unexpected(std::move(read.error()));
                }
                if (read->bytes_read().value() < ps) {
                  return std::unexpected(Io("short read while checkpointing WAL frame"));
                }
              }
            }
            const std::uint64_t db_offset = static_cast<std::uint64_t>(start_pgno - 1U) * ps;
            auto written = db_file_.WriteAt(frame_write_scratch_.view().first(run * ps),
                                            FileOffset{db_offset});
            if (!written.has_value()) {
              return std::unexpected(std::move(written.error()));
            }
            idx += run;
          }

          if (mx_safe_frame == LoadLiveHeader(0U).max_frame) {
            const std::uint64_t target_size =
                static_cast<std::uint64_t>(mx_page) * page_size_.value();
            auto db_size = db_file_.Size();
            if (!db_size.has_value()) {
              return std::unexpected(std::move(db_size.error()));
            }
            if (db_size->value() > target_size) {
              auto truncated = db_file_.Truncate(FileSize{target_size});
              if (!truncated.has_value()) {
                return std::unexpected(std::move(truncated.error()));
              }
            }
          }

          if (sync_mode.has_value()) {
            auto db_synced = db_file_.Sync(SyncOptions{.mode = *sync_mode, .data_only = false});
            if (!db_synced.has_value()) {
              return std::unexpected(std::move(db_synced.error()));
            }
          }

          StoreBackfill(mx_safe_frame);
          ShmBarrier();
        }
      }
    }
  }

  // Handle RESTART and TRUNCATE modes once all frames are backfilled.
  if ((mode == WalCheckpointMode::Restart || mode == WalCheckpointMode::Truncate) &&
      LoadBackfill() == hdr_.max_frame) {
    auto rlocks = BusyLockSlots(WalReadLockSlot(1U), kWalReadMarkCount - 1U, active_busy,
                                interrupt_flag, busy_attempts);
    if (!rlocks.has_value()) {
      if (rlocks.error().code() == ErrorCode::Busy) {
        checkpoint_busy = true;
      } else {
        return std::unexpected(std::move(rlocks.error()));
      }
    } else {
      const ShmLockGuard rlocks_guard{*this, WalReadLockSlot(1U), kWalReadMarkCount - 1U,
                                      SharedMemoryLockMode::Exclusive};
      if (mode == WalCheckpointMode::Truncate) {
        if (hdr_.max_frame > 0U) {
          auto restarted = RestartHeader();
          if (!restarted.has_value()) {
            return std::unexpected(std::move(restarted.error()));
          }
          header_changed = true;
        }
        if (wal_file_ != nullptr) {
          auto truncated = wal_file_->Truncate(FileSize{0});
          if (!truncated.has_value()) {
            return std::unexpected(std::move(truncated.error()));
          }
        }
      }
    }
  }

  const std::uint32_t final_backfill = LoadBackfill();
  const std::uint32_t final_log_frames = hdr_.max_frame;
  if (final_backfill < final_log_frames) {
    checkpoint_busy = true;
  }

  // Ensure the next BeginReadTransaction invalidates stale pager cache if WAL header moved.
  if (header_changed) {
    has_valid_header_ = false;
  }

  return WalCheckpointResult{
      .busy = checkpoint_busy,
      .log_frames = final_log_frames,
      .checkpointed_frames = final_backfill,
  };
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Wal::Close(bool sync_on_close, SyncMode sync_mode) {
  if (closed_) {
    return {};
  }
  Status first_error;
  const auto record_error = [&](Status status) {
    if (first_error.has_value() && !status.has_value()) {
      first_error = std::move(status);
    }
  };

  if (write_lock_) {
    record_error(Undo());
    record_error(EndWriteTransaction());
  }
  if (read_lock_ >= 0) {
    record_error(EndReadTransaction());
  }

  bool delete_sidecars = false;
  if (!read_only_ && !heap_shm_mode_ && first_error.has_value()) {
    // Attempt exclusive DB lock to see if we are the last open connection.
    bool has_shared = db_file_.current_lock().value_or(DatabaseLock::None) >= DatabaseLock::Shared;
    if (!has_shared) {
      has_shared = db_file_.Lock(DatabaseLock::Shared).has_value();
    }
    if (has_shared) {
      const auto excl = db_file_.Lock(DatabaseLock::Exclusive);
      if (excl.has_value()) {
        const std::optional<SyncMode> ckpt_sync =
            sync_on_close ? std::optional<SyncMode>{sync_mode} : std::nullopt;
        auto ckpt = Checkpoint(WalCheckpointMode::Passive, nullptr, nullptr, ckpt_sync);
        if (ckpt.has_value() && !ckpt->busy && ckpt->checkpointed_frames == ckpt->log_frames &&
            (sync_on_close || ckpt->log_frames == 0U)) {
          delete_sidecars = true;
        }
      }
    }
  }

  wal_file_.reset();
  ReleaseGroupCommitQueue();
  shm_regions_.clear();
  heap_shm_regions_.clear();
  heap_wal_fingerprint_.reset();
  if (!heap_shm_mode_) {
    record_error(db_file_.UnmapSharedMemory(delete_sidecars ? SharedMemoryUnmapMode::Delete
                                                            : SharedMemoryUnmapMode::Keep));
  }
  if (delete_sidecars) {
    auto deleted = vfs_.Delete(wal_path_, DirectorySync::No);
    if (!deleted.has_value() && deleted.error().code() != ErrorCode::NotFound) {
      record_error(std::move(deleted));
    }
  }
  [[maybe_unused]] const auto unlocked = db_file_.Unlock(DatabaseLock::None);
  closed_ = true;
  return first_error;
}

}  // namespace modern_sqlite
