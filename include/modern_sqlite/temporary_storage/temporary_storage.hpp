#ifndef MODERN_SQLITE_TEMPORARY_STORAGE_TEMPORARY_STORAGE_HPP_
#define MODERN_SQLITE_TEMPORARY_STORAGE_TEMPORARY_STORAGE_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/temporary_storage/options.hpp"

namespace modern_sqlite {

class Pager;
class BoundedTopN;
class EphemeralRelation;
class RecordSorter;
class TemporaryStorageFactory;
class TemporaryMemoryAccount;
class TemporaryFileLease;
class StatementTemporaryStorage;
enum class BtreeSeekMode : std::uint8_t;
struct RecordSorterDescriptor;
struct EphemeralRelationDescriptor;

namespace temporary_storage_detail {
struct MemoryRegistration;
struct StatementState;
class StatementStorageAccess;
class RelationArenaAccess;
class BoundedTopNAccess;
}  // namespace temporary_storage_detail

[[nodiscard]] Result<void> ValidateTemporaryStorageOptions(TemporaryStorageOptions options);

class TemporaryStorageSpillTarget {
 public:
  virtual ~TemporaryStorageSpillTarget() = default;

  [[nodiscard]] virtual ByteCount reclaimable_bytes() const noexcept = 0;
  // The registered account and target must remain alive throughout this callback.
  [[nodiscard]] virtual Status SpillForPressure() = 0;
};

class TemporaryMemoryAccount final {
 public:
  TemporaryMemoryAccount(const TemporaryMemoryAccount&) = delete;
  TemporaryMemoryAccount& operator=(const TemporaryMemoryAccount&) = delete;
  TemporaryMemoryAccount(TemporaryMemoryAccount&&) noexcept;
  TemporaryMemoryAccount& operator=(TemporaryMemoryAccount&&) noexcept;
  ~TemporaryMemoryAccount();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] ByteCount retained_bytes() const noexcept;
  [[nodiscard]] Status Reserve(ByteCount amount);
  // Tracks a bounded file-mode drain working set that may exceed the spill budget.
  [[nodiscard]] Status ReserveWorkingSet(ByteCount amount);
  [[nodiscard]] Status Release(ByteCount amount);

 private:
  friend class BoundedTopN;
  friend class EphemeralRelation;
  friend class RecordSorter;
  friend class StatementTemporaryStorage;
  friend struct temporary_storage_detail::StatementState;

  explicit TemporaryMemoryAccount(
      std::unique_ptr<temporary_storage_detail::MemoryRegistration> registration) noexcept;
  [[nodiscard]] Status ReserveExcludingSelf(ByteCount amount);

  std::unique_ptr<temporary_storage_detail::MemoryRegistration> registration_;
};

class TemporaryFileLease final {
 public:
  TemporaryFileLease(const TemporaryFileLease&) = delete;
  TemporaryFileLease& operator=(const TemporaryFileLease&) = delete;
  TemporaryFileLease(TemporaryFileLease&& other) noexcept;
  TemporaryFileLease& operator=(TemporaryFileLease&& other) noexcept;
  ~TemporaryFileLease();

  [[nodiscard]] bool valid() const noexcept;

 private:
  friend class StatementTemporaryStorage;
  friend struct temporary_storage_detail::StatementState;

  explicit TemporaryFileLease(temporary_storage_detail::StatementState& state) noexcept;
  void Release() noexcept;

  temporary_storage_detail::StatementState* state_;
};

class StatementTemporaryStorage final {
 public:
  StatementTemporaryStorage(const StatementTemporaryStorage&) = delete;
  StatementTemporaryStorage& operator=(const StatementTemporaryStorage&) = delete;
  StatementTemporaryStorage(StatementTemporaryStorage&&) noexcept;
  StatementTemporaryStorage& operator=(StatementTemporaryStorage&&) = delete;
  ~StatementTemporaryStorage();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool failed() const noexcept;
  [[nodiscard]] bool file_spill_enabled() const noexcept;
  [[nodiscard]] ByteCount memory_budget() const noexcept;
  [[nodiscard]] ByteCount retained_bytes() const noexcept;
  [[nodiscard]] ByteCount peak_retained_bytes() const noexcept;
  [[nodiscard]] ByteCount overhead_bytes() const noexcept;
  [[nodiscard]] std::size_t live_file_count() const noexcept;
  [[nodiscard]] std::size_t peak_live_file_count() const noexcept;
  [[nodiscard]] std::size_t relation_cache_capacity_pages() const noexcept;
  [[nodiscard]] std::size_t relation_cache_page_count() const noexcept;
  [[nodiscard]] std::size_t relation_cache_allocated_pages() const noexcept;
  [[nodiscard]] std::size_t relation_cache_peak_allocated_pages() const noexcept;
  [[nodiscard]] std::size_t relation_cache_pin_count() const noexcept;

  [[nodiscard]] Result<TemporaryMemoryAccount> RegisterMemoryOwner();
  // The target is borrowed and must outlive the returned account.
  [[nodiscard]] Result<TemporaryMemoryAccount> RegisterMemoryOwner(
      TemporaryStorageSpillTarget& target);
  [[nodiscard]] Result<TemporaryFileLease> AcquireFileLease();
  // The returned sorter borrows the underlying state, which must outlive it.
  [[nodiscard]] Result<RecordSorter> CreateRecordSorter(const RecordSorterDescriptor& descriptor);
  // The returned top-N relation borrows the underlying state, which must outlive it.
  [[nodiscard]] Result<BoundedTopN> CreateTopN(const RecordSorterDescriptor& descriptor,
                                               std::size_t bound);
  // The returned relation borrows the underlying state, which must outlive it.
  [[nodiscard]] Result<EphemeralRelation> CreateEphemeralRelation(
      const EphemeralRelationDescriptor& descriptor);

 private:
  friend class TemporaryStorageFactory;
  friend class temporary_storage_detail::StatementStorageAccess;

  explicit StatementTemporaryStorage(
      std::unique_ptr<temporary_storage_detail::StatementState> state) noexcept;

  std::unique_ptr<temporary_storage_detail::StatementState> state_;
};

struct RecordSorterDescriptor {
  std::size_t field_count = 0;
  std::size_t key_field_count = 0;
  // Referenced collations must outlive every sorter created from the descriptor.
  std::vector<IndexColumnOrder> key_columns{};
  RecordCodecOptions record_options{};
  bool prefer_in_memory_heap = false;
};

enum class EphemeralRelationPurpose : std::uint8_t {
  Membership,
  Lookup,
  OrderedLookup,
  ReusableMembership,
  Materialized,
  Queue,
};

struct EphemeralRelationDescriptor {
  std::size_t field_count = 0;
  std::size_t key_field_count = 0;
  // Referenced collations must outlive every relation created from the descriptor.
  std::vector<IndexColumnOrder> key_columns{};
  RecordCodecOptions record_options{};
  EphemeralRelationPurpose purpose = EphemeralRelationPurpose::Membership;
  bool track_nulls = false;
  bool prefer_in_memory_hash = false;
  bool prefer_typed_rows = false;
};

enum class EphemeralInsertMode : std::uint8_t {
  KeepExisting,
  ReplaceExisting,
};

enum class EphemeralInsertResult : std::uint8_t {
  Inserted,
  Duplicate,
  Replaced,
};

enum class EphemeralRelationState : std::uint8_t {
  Writing,
  Positioned,
  Exhausted,
  Closed,
  LookupReady,
  LookupPositioned,
};

[[nodiscard]] std::string_view EphemeralRelationStateName(EphemeralRelationState state) noexcept;

class EphemeralRelation final {
 public:
  EphemeralRelation(const EphemeralRelation&) = delete;
  EphemeralRelation& operator=(const EphemeralRelation&) = delete;
  EphemeralRelation(EphemeralRelation&&) noexcept;
  EphemeralRelation& operator=(EphemeralRelation&&) noexcept;
  ~EphemeralRelation();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] EphemeralRelationState state() const noexcept;
  [[nodiscard]] std::size_t record_count() const noexcept;
  [[nodiscard]] ByteCount memory_usage() const noexcept;
  [[nodiscard]] bool file_backed() const noexcept;

  [[nodiscard]] Result<EphemeralInsertResult> Insert(ByteBuffer record, EphemeralInsertMode mode);
  // Borrows input only until return; retained records own their bytes.
  [[nodiscard]] Result<EphemeralInsertResult> InsertEncoded(ByteView record,
                                                            EphemeralInsertMode mode);
  // Hashes and probes directly from SqlValue registers, encoding only when inserted/replaced.
  [[nodiscard]] Result<EphemeralInsertResult> InsertValues(std::span<const SqlValue> values,
                                                           EphemeralInsertMode mode);
  [[nodiscard]] Status AppendRow(std::span<const SqlValue> values);
  [[nodiscard]] Status EnqueueRow(std::span<const SqlValue> values);
  [[nodiscard]] Result<bool> PopFirst(std::span<SqlValue> output);
  [[nodiscard]] Result<bool> Contains(ByteView key);
  [[nodiscard]] Result<bool> Contains(std::span<const SqlValue> key);
  [[nodiscard]] Result<bool> ContainsValues(std::span<const SqlValue> key);
  [[nodiscard]] Result<bool> HasNullKey() const;
  [[nodiscard]] Result<bool> Erase(ByteView key);
  [[nodiscard]] Result<bool> EraseValues(std::span<const SqlValue> key);
  [[nodiscard]] Status SealForLookup();
  [[nodiscard]] Result<bool> SeekPrefix(std::span<const SqlValue> key);
  [[nodiscard]] Result<bool> NextPrefix(std::span<const SqlValue> key);
  [[nodiscard]] Result<bool> SeekOrdered(std::span<const SqlValue> key, BtreeSeekMode mode);
  [[nodiscard]] Result<std::weak_ordering> CompareCurrentOrdered(
      std::span<const SqlValue> key) const;
  [[nodiscard]] Result<bool> AdvanceOrdered();
  [[nodiscard]] bool TrySeekOrderedInt64InMemory(std::int64_t key, bool exclusive, bool& found_out,
                                                 ByteView& bytes_out) noexcept;
  [[nodiscard]] bool TryAdvanceOrderedInMemory(bool& has_row_out, ByteView& bytes_out) noexcept;
  [[nodiscard]] Result<bool> First();
  [[nodiscard]] Result<bool> Last();
  [[nodiscard]] Result<bool> Advance();
  [[nodiscard]] Result<bool> Previous();
  [[nodiscard]] bool TryFirstMaterializedInMemory(bool& has_row_out, ByteView& bytes_out) noexcept;
  [[nodiscard]] bool TryAdvanceMaterializedInMemory(bool& has_row_out,
                                                    ByteView& bytes_out) noexcept;
  [[nodiscard]] bool uses_typed_rows() const noexcept;
  [[nodiscard]] bool TryFirstMaterializedFlatRow(bool& has_row_out, const SqlValue*& row_out,
                                                 std::size_t& cols_out) noexcept;
  [[nodiscard]] bool TryAdvanceMaterializedFlatRow(bool& has_row_out, const SqlValue*& row_out,
                                                   std::size_t& cols_out) noexcept;
  [[nodiscard]] bool TryBorrowCurrentFlatRow(const SqlValue*& row_out,
                                             std::size_t& cols_out) const noexcept;
  [[nodiscard]] bool TryTakeMaterializedFlatRows(std::vector<SqlValue>& out_rows,
                                                 std::size_t& out_row_count) noexcept;
  [[nodiscard]] Result<bool> TryAssignMaterializedFlatRows(std::vector<SqlValue>& rows,
                                                           std::size_t row_count);
  [[nodiscard]] bool TryBorrowCurrentBytes(ByteView& bytes_out) const noexcept;
  [[nodiscard]] Status ClearPosition();
  [[nodiscard]] Status Rewind();
  // The view is invalidated by seek, advance, clear, reset, close, move
  // assignment, or destruction.
  [[nodiscard]] Result<RecordView> current_record() const;
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] Status Reset();
  void Close() noexcept;

 private:
  friend class StatementTemporaryStorage;

  struct Impl;

  explicit EphemeralRelation(std::unique_ptr<Impl> impl) noexcept;
  [[nodiscard]] static Result<EphemeralRelation> Create(
      const EphemeralRelationDescriptor& descriptor, StatementTemporaryStorage& storage);

  std::unique_ptr<Impl> impl_;
};

enum class RecordSorterState : std::uint8_t {
  Writing,
  Positioned,
  Exhausted,
  Closed,
};

[[nodiscard]] std::string_view RecordSorterStateName(RecordSorterState state) noexcept;

class RecordSorter final {
 public:
  RecordSorter(const RecordSorter&) = delete;
  RecordSorter& operator=(const RecordSorter&) = delete;
  RecordSorter(RecordSorter&&) noexcept;
  RecordSorter& operator=(RecordSorter&&) noexcept;
  ~RecordSorter();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] RecordSorterState state() const noexcept;
  [[nodiscard]] std::size_t record_count() const noexcept;
  [[nodiscard]] ByteCount memory_usage() const noexcept;
  [[nodiscard]] bool has_spilled() const noexcept;
  [[nodiscard]] std::size_t spilled_run_count() const noexcept;
  [[nodiscard]] std::size_t merge_level_count() const noexcept;

  [[nodiscard]] Status Insert(std::span<const SqlValue> values);
  [[nodiscard]] bool TryInsertInMemoryFast(std::span<const SqlValue> values) noexcept;
  [[nodiscard]] Status Insert(ByteBuffer record);
  // Borrows input only until return; retained records own their bytes.
  [[nodiscard]] Status InsertEncoded(ByteView record);
  [[nodiscard]] Status Rewind();
  // The returned view remains valid until Next(), Reset(), Close(), move
  // assignment, or destruction.
  [[nodiscard]] Result<RecordView> current_record() const;
  [[nodiscard]] bool TryBorrowCurrentBytes(ByteView& out) const noexcept;
  [[nodiscard]] bool TryNextInMemory(bool& advanced_out) noexcept;
  [[nodiscard]] bool TryNextInMemoryBytes(bool& advanced_out, ByteView& current_bytes_out) noexcept;
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] Result<std::weak_ordering> CompareCurrent(const RecordView& record) const;
  [[nodiscard]] Status Reset();
  void Close() noexcept;

 private:
  friend class StatementTemporaryStorage;

  struct Impl;

  explicit RecordSorter(std::unique_ptr<Impl> impl) noexcept;
  [[nodiscard]] static Result<RecordSorter> Create(const RecordSorterDescriptor& descriptor,
                                                   StatementTemporaryStorage& storage);

  std::unique_ptr<Impl> impl_;
};

enum class BoundedTopNState : std::uint8_t {
  Writing,
  CandidatePending,
  Positioned,
  Exhausted,
  Closed,
};

enum class TopNCheckResult : std::uint8_t {
  Rejected,
  Accepted,
};

[[nodiscard]] std::string_view BoundedTopNStateName(BoundedTopNState state) noexcept;

struct TopNInt64Threshold {
  bool descending = false;
  bool multi_key = false;
  std::int64_t worst_key = 0;
};

struct TopNRealThreshold {
  bool descending = false;
  bool multi_key = false;
  double worst_key = 0.0;
};

enum class TopNFastThresholdKind : std::uint8_t {
  None = 0,
  Int64Asc = 1,
  Int64Desc = 2,
  RealAsc = 3,
  RealDesc = 4,
  TextBinaryAsc = 5,
  TextBinaryDesc = 6,
  BlobAsc = 7,
  BlobDesc = 8,
};

struct TopNFastThreshold {
  TopNFastThresholdKind kind = TopNFastThresholdKind::None;
  bool multi_key = false;
  const bool* statement_failed = nullptr;
  std::int64_t int_key = 0;
  double real_key = 0.0;
  ByteView bytes_key{};
};

class BoundedTopN final {
 public:
  BoundedTopN(const BoundedTopN&) = delete;
  BoundedTopN& operator=(const BoundedTopN&) = delete;
  BoundedTopN(BoundedTopN&&) noexcept;
  BoundedTopN& operator=(BoundedTopN&&) noexcept;
  ~BoundedTopN();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] BoundedTopNState state() const noexcept;
  [[nodiscard]] std::size_t bound() const noexcept;
  [[nodiscard]] std::size_t record_count() const noexcept;
  [[nodiscard]] ByteCount memory_usage() const noexcept;
  [[nodiscard]] bool has_pending_candidate() const noexcept;

  [[nodiscard]] Result<TopNCheckResult> CheckCandidate(ByteBuffer key);
  [[nodiscard]] Result<TopNCheckResult> CheckCandidateValues(std::span<const SqlValue> key);
  [[nodiscard]] std::optional<TopNInt64Threshold> TryGetInt64RejectThreshold() const noexcept;
  [[nodiscard]] std::optional<TopNRealThreshold> TryGetRealRejectThreshold() const noexcept;
  [[nodiscard]] bool TryFastRejectFirstKey(const SqlValue& key0) const noexcept {
    if (fast_threshold_ == nullptr) [[unlikely]] {
      return false;
    }
    const TopNFastThreshold& t = *fast_threshold_;
    if (t.statement_failed != nullptr && *t.statement_failed) [[unlikely]] {
      return false;
    }
    switch (t.kind) {
      case TopNFastThresholdKind::Int64Desc:
        if (const auto iv = key0.integer_value(); iv.has_value()) [[likely]] {
          return *iv < t.int_key || (!t.multi_key && *iv == t.int_key);
        }
        return false;
      case TopNFastThresholdKind::Int64Asc:
        if (const auto iv = key0.integer_value(); iv.has_value()) [[likely]] {
          return *iv > t.int_key || (!t.multi_key && *iv == t.int_key);
        }
        return false;
      case TopNFastThresholdKind::RealDesc:
        if (const auto rv = key0.real_value(); rv.has_value()) [[likely]] {
          return *rv < t.real_key || (!t.multi_key && *rv == t.real_key);
        }
        return false;
      case TopNFastThresholdKind::RealAsc:
        if (const auto rv = key0.real_value(); rv.has_value()) [[likely]] {
          return *rv > t.real_key || (!t.multi_key && *rv == t.real_key);
        }
        return false;
      case TopNFastThresholdKind::TextBinaryAsc:
        if (const auto tv = key0.text_value(); tv.has_value()) [[likely]] {
          const int cmp = tv->bytes().compare(AsStringView(t.bytes_key));
          return cmp > 0 || (!t.multi_key && cmp == 0);
        }
        return false;
      case TopNFastThresholdKind::TextBinaryDesc:
        if (const auto tv = key0.text_value(); tv.has_value()) [[likely]] {
          const int cmp = tv->bytes().compare(AsStringView(t.bytes_key));
          return cmp < 0 || (!t.multi_key && cmp == 0);
        }
        return false;
      case TopNFastThresholdKind::BlobAsc:
        if (const auto bv = key0.blob_value(); bv.has_value()) [[likely]] {
          const int cmp = AsStringView(*bv).compare(AsStringView(t.bytes_key));
          return cmp > 0 || (!t.multi_key && cmp == 0);
        }
        return false;
      case TopNFastThresholdKind::BlobDesc:
        if (const auto bv = key0.blob_value(); bv.has_value()) [[likely]] {
          const int cmp = AsStringView(*bv).compare(AsStringView(t.bytes_key));
          return cmp < 0 || (!t.multi_key && cmp == 0);
        }
        return false;
      case TopNFastThresholdKind::None:
        return false;
    }
    return false;
  }
  [[nodiscard]] Status Insert(ByteBuffer record);
  // Borrows input only until return; queue records own their bytes.
  [[nodiscard]] Status InsertEncoded(ByteView record);
  [[nodiscard]] Status Rewind();
  [[nodiscard]] Result<RecordView> current_record() const;
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] Status Reset();
  // Clears one block without reopening its root or restarting its sequence.
  [[nodiscard]] Status ResetBlock(std::size_t residual_bound);
  void Close() noexcept;

 private:
  friend class StatementTemporaryStorage;
  friend class temporary_storage_detail::BoundedTopNAccess;

  struct Impl;

  explicit BoundedTopN(std::unique_ptr<Impl> impl) noexcept;

  [[nodiscard]] Status ResetContents(std::optional<std::size_t> residual_bound);
  [[nodiscard]] static Result<BoundedTopN> Create(const RecordSorterDescriptor& descriptor,
                                                  std::size_t bound,
                                                  StatementTemporaryStorage& storage);

  mutable std::unique_ptr<Impl> impl_;
  mutable const TopNFastThreshold* fast_threshold_ = nullptr;
};

// Borrows the VFS and pager. Both must outlive the factory, statement storage,
// and every temporary capability created through them.
class TemporaryStorageFactory final {
 public:
  [[nodiscard]] static Result<TemporaryStorageFactory> Create(Vfs& vfs, const Pager& pager,
                                                              TemporaryStorageOptions options = {});

  TemporaryStorageFactory(const TemporaryStorageFactory&) = delete;
  TemporaryStorageFactory& operator=(const TemporaryStorageFactory&) = delete;
  TemporaryStorageFactory(TemporaryStorageFactory&&) noexcept = default;
  TemporaryStorageFactory& operator=(TemporaryStorageFactory&&) noexcept = default;
  ~TemporaryStorageFactory() = default;

  [[nodiscard]] const TemporaryStorageOptions& options() const noexcept { return options_; }
  [[nodiscard]] bool attached_to(const Pager& pager) const noexcept { return pager_ == &pager; }
  [[nodiscard]] bool file_spill_enabled() const noexcept;
  [[nodiscard]] ByteCount sorter_memory_threshold() const noexcept;
  [[nodiscard]] Result<StatementTemporaryStorage> CreateStatementStorage() const;

 private:
  friend struct temporary_storage_detail::StatementState;

  TemporaryStorageFactory(Vfs& vfs, const Pager& pager, TemporaryStorageOptions options) noexcept
      : vfs_(&vfs), pager_(&pager), options_(options) {}

  Vfs* vfs_;
  const Pager* pager_;
  TemporaryStorageOptions options_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_TEMPORARY_STORAGE_TEMPORARY_STORAGE_HPP_
