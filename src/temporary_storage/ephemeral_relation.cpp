#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "ephemeral_relation_internal.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite {
namespace {
using ephemeral_detail::BuiltinHashCollation;
using ephemeral_detail::ClassifyHashCollation;
using ephemeral_detail::Corruption;
using ephemeral_detail::EphemeralMemoryBackend;
using ephemeral_detail::EphemeralMemoryEntry;
using ephemeral_detail::EphemeralSlab;
using ephemeral_detail::HashRecordKeyPrefix;
using ephemeral_detail::HashValueKeyPrefix;
using ephemeral_detail::Internal;
using ephemeral_detail::IsValid;
using ephemeral_detail::Misuse;
using ephemeral_detail::TooLarge;
using ephemeral_detail::ValidateDescriptor;
}  // namespace

struct EphemeralRelation::Impl final : public TemporaryStorageSpillTarget {
  static constexpr std::uint32_t kEmptyBucket = std::numeric_limits<std::uint32_t>::max();
  static constexpr std::uint32_t kTombstoneBucket = kEmptyBucket - 1U;

  using Slab = EphemeralSlab;
  using MemoryEntry = EphemeralMemoryEntry;
  using MemoryBackend = EphemeralMemoryBackend;

  struct BtreeBackend {
    explicit BtreeBackend(temporary_storage_detail::RelationRootLease owned_root) noexcept
        : root(std::move(owned_root)) {}

    temporary_storage_detail::RelationRootLease root;
    std::optional<IndexBtreeCursor> cursor;
    ByteBuffer current_record;
    std::size_t current_bytes = 0;
  };

  Impl(EphemeralRelationDescriptor owned_descriptor,
       StatementTemporaryStorage& statement_storage) noexcept
      : descriptor(std::move(owned_descriptor)),
        statement_state(
            &temporary_storage_detail::StatementStorageAccess::State(statement_storage)),
        physical_file_mode(statement_storage.file_spill_enabled()) {}

  ~Impl() override {
    ClearPosition();
    ReleaseMemoryBackend();
    memory_account.reset();
  }

  [[nodiscard]] ByteCount reclaimable_bytes() const noexcept override {
    if (!physical_file_mode || !memory.has_value() ||
        (state != EphemeralRelationState::kWriting &&
         state != EphemeralRelationState::kLookupReady)) {
      return ByteCount{0};
    }
    return ByteCount{memory->accounted_bytes};
  }

  [[nodiscard]] Status SpillForPressure() override {
    if (!physical_file_mode || !memory.has_value() ||
        (state != EphemeralRelationState::kWriting &&
         state != EphemeralRelationState::kLookupReady)) {
      return std::unexpected(Misuse("ephemeral relation cannot spill in its current state"));
    }
    return SpillMemoryToBtree();
  }

  [[nodiscard]] bool has_btree() const noexcept { return btree.has_value(); }

  [[nodiscard]] bool has_memory() const noexcept { return memory.has_value(); }

  [[nodiscard]] MemoryBackend& Memory() noexcept {
    if (!memory.has_value()) {
      std::terminate();
    }
    return *memory;
  }

  [[nodiscard]] const MemoryBackend& Memory() const noexcept {
    if (!memory.has_value()) {
      std::terminate();
    }
    return *memory;
  }

  [[nodiscard]] bool file_backed() const noexcept { return physical_file_mode && has_btree(); }

  void ReleaseMemoryBackend() noexcept {
    if (!memory.has_value()) {
      return;
    }
    const std::size_t to_release = memory->accounted_bytes;
    memory.reset();
    if (to_release != 0U && memory_account.has_value()) {
      const auto released = Account().Release(ByteCount{to_release});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  [[nodiscard]] Status ReserveMemoryDelta(MemoryBackend& mem, std::size_t delta) {
    if (delta == 0U) {
      return {};
    }
    auto reserved = Account().ReserveExcludingSelf(ByteCount{delta});
    if (!reserved.has_value()) {
      return reserved;
    }
    mem.accounted_bytes += delta;
    return {};
  }

  [[nodiscard]] Result<MutableByteView> AllocateInSlab(MemoryBackend& mem, std::size_t size) {
    if (size == 0U) {
      return MutableByteView{};
    }
    if (!mem.slabs.empty()) {
      Slab& current = mem.slabs.back();
      if (size <= current.bytes.size().value() - current.used) {
        const MutableByteView slice = current.bytes.mutable_view().subspan(current.used, size);
        current.used += size;
        return slice;
      }
    }
    std::size_t slab_size = 1024U;
    if (mem.slabs.size() == 1U) {
      slab_size = 4096U;
    } else if (mem.slabs.size() >= 2U) {
      slab_size = 16384U;
    }
    if (size > slab_size) {
      slab_size = size;
    }
    auto reserved = ReserveMemoryDelta(mem, slab_size);
    if (!reserved.has_value()) {
      if (reserved.error().code() == ErrorCode::kTooLarge && slab_size > size) {
        slab_size = size;
        reserved = ReserveMemoryDelta(mem, slab_size);
      }
      if (!reserved.has_value()) {
        return std::unexpected(std::move(reserved.error()));
      }
    }
    try {
      ByteBuffer buf{ByteCount{slab_size}};
      mem.slabs.push_back(Slab{.bytes = std::move(buf), .used = size});
      return mem.slabs.back().bytes.mutable_view().first(size);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Status EnsureHashTableCapacity(MemoryBackend& mem) {
    const std::size_t current_cap = mem.buckets.size();
    if (current_cap != 0U && (mem.occupied_slots + 1U) * 10U <= current_cap * 6U) {
      return {};
    }
    const std::size_t target_cap =
        current_cap == 0U ? 64U
                          : (count * 10U <= current_cap * 3U ? current_cap : current_cap * 2U);
    if (target_cap > current_cap) {
      const std::size_t delta = (target_cap - current_cap) * sizeof(std::uint32_t);
      auto reserved = ReserveMemoryDelta(mem, delta);
      if (!reserved.has_value()) {
        return reserved;
      }
    }
    try {
      std::vector<std::uint32_t> next_buckets(target_cap, kEmptyBucket);
      const std::size_t mask = target_cap - 1U;
      std::size_t live_count = 0U;
      for (std::uint32_t idx = 0U; idx < static_cast<std::uint32_t>(mem.entries.size()); ++idx) {
        if (!mem.entries[idx].live) {
          continue;
        }
        std::size_t slot = static_cast<std::size_t>(mem.entries[idx].hash) & mask;
        while (next_buckets[slot] != kEmptyBucket) {
          slot = (slot + 1U) & mask;
        }
        next_buckets[slot] = idx;
        ++live_count;
      }
      mem.buckets = std::move(next_buckets);
      mem.occupied_slots = live_count;
      return {};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  struct ProbeResult {
    std::optional<std::uint32_t> found_entry;
    std::size_t insert_slot = 0;
    bool reused_tombstone = false;
  };

  [[nodiscard]] Result<ProbeResult> ProbeMemoryRecord(const MemoryBackend& mem,
                                                      const RecordView& key_view,
                                                      std::uint64_t hash) const {
    ProbeResult result;
    if (mem.buckets.empty()) {
      return result;
    }
    const std::size_t mask = mem.buckets.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    std::optional<std::size_t> first_tombstone;
    while (true) {
      const std::uint32_t entry_idx = mem.buckets[slot];
      if (entry_idx == kEmptyBucket) {
        if (first_tombstone.has_value()) {
          result.insert_slot = *first_tombstone;
          result.reused_tombstone = true;
        } else {
          result.insert_slot = slot;
        }
        return result;
      }
      if (entry_idx == kTombstoneBucket) {
        if (!first_tombstone.has_value()) {
          first_tombstone = slot;
        }
        slot = (slot + 1U) & mask;
        continue;
      }
      const MemoryEntry& entry = mem.entries[entry_idx];
      if (entry.hash == hash) {
        auto parsed = RecordView::Parse(entry.bytes, descriptor.record_options);
        if (!parsed.has_value()) {
          return std::unexpected(std::move(parsed.error()));
        }
        auto cmp = CompareRecordPrefixes(*parsed, key_view, descriptor.key_columns);
        if (!cmp.has_value()) {
          return std::unexpected(std::move(cmp.error()));
        }
        if (*cmp == std::weak_ordering::equivalent) {
          result.found_entry = entry_idx;
          result.insert_slot = slot;
          return result;
        }
      }
      slot = (slot + 1U) & mask;
    }
  }

  [[nodiscard]] Result<bool> ContainsMemoryValues(const MemoryBackend& mem,
                                                  std::span<const SqlValue> key) const {
    if (mem.buckets.empty() || count == 0U) {
      return false;
    }
    const std::uint64_t hash = HashValueKeyPrefix(key, hash_collations);
    const std::size_t mask = mem.buckets.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (true) {
      const std::uint32_t entry_idx = mem.buckets[slot];
      if (entry_idx == kEmptyBucket) {
        return false;
      }
      if (entry_idx != kTombstoneBucket) {
        const MemoryEntry& entry = mem.entries[entry_idx];
        if (entry.hash == hash) {
          auto parsed = RecordView::Parse(entry.bytes, descriptor.record_options);
          if (!parsed.has_value()) {
            return std::unexpected(std::move(parsed.error()));
          }
          auto cmp = CompareIndexRecord(*parsed, key, descriptor.key_columns);
          if (!cmp.has_value()) {
            return std::unexpected(std::move(cmp.error()));
          }
          if (cmp->ordering == std::weak_ordering::equivalent) {
            return true;
          }
        }
      }
      slot = (slot + 1U) & mask;
    }
  }

  [[nodiscard]] Status SpillMemoryToBtree() {
    auto opened = EnsureBtree();
    if (!opened.has_value()) {
      return opened;
    }
    if (memory.has_value()) {
      BtreeBackend& backend = Btree();
      const MemoryBackend& mem = Memory();
      for (const MemoryEntry& entry : mem.entries) {
        if (!entry.live) {
          continue;
        }
        auto inserted = backend.root.writer().InsertIfAbsentEncoded(entry.bytes);
        if (!inserted.has_value()) {
          MarkBtreeFailure();
          return std::unexpected(std::move(inserted.error()));
        }
      }
      ReleaseMemoryBackend();
    }
    return {};
  }

  [[nodiscard]] Result<ProbeResult> ProbeMemoryValues(const MemoryBackend& mem,
                                                      std::span<const SqlValue> key,
                                                      std::uint64_t hash) const {
    ProbeResult result;
    if (mem.buckets.empty()) {
      return result;
    }
    const std::size_t mask = mem.buckets.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    std::optional<std::size_t> first_tombstone;
    const bool single_int_key = key.size() == 1U && key[0].type() == SqlValueType::kInteger;
    const bool single_bin_text_key = key.size() == 1U && key[0].type() == SqlValueType::kText &&
                                     !hash_collations.empty() &&
                                     hash_collations[0] == BuiltinHashCollation::kBinary;
    while (true) {
      const std::uint32_t entry_idx = mem.buckets[slot];
      if (entry_idx == kEmptyBucket) {
        if (first_tombstone.has_value()) {
          result.insert_slot = *first_tombstone;
          result.reused_tombstone = true;
        } else {
          result.insert_slot = slot;
        }
        return result;
      }
      if (entry_idx == kTombstoneBucket) {
        if (!first_tombstone.has_value()) {
          first_tombstone = slot;
        }
        slot = (slot + 1U) & mask;
        continue;
      }
      const MemoryEntry& entry = mem.entries[entry_idx];
      if (entry.hash == hash) {
        if (single_int_key) {
          const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, true);
          if (fast.kind == FastRecordScalarKind::kInteger) {
            if (fast.integer_value == SqlValueAccess::Integer(key[0])) {
              result.found_entry = entry_idx;
              result.insert_slot = slot;
              return result;
            }
            slot = (slot + 1U) & mask;
            continue;
          }
        } else if (single_bin_text_key) {
          const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, true);
          if (fast.kind == FastRecordScalarKind::kText) {
            if (AsStringView(fast.bytes_value) == SqlValueAccess::Text(key[0]).bytes()) {
              result.found_entry = entry_idx;
              result.insert_slot = slot;
              return result;
            }
            slot = (slot + 1U) & mask;
            continue;
          }
        }
        auto parsed = RecordView::Parse(entry.bytes, descriptor.record_options);
        if (!parsed.has_value()) {
          return std::unexpected(std::move(parsed.error()));
        }
        auto cmp = CompareIndexRecord(*parsed, key, descriptor.key_columns);
        if (!cmp.has_value()) {
          return std::unexpected(std::move(cmp.error()));
        }
        if (cmp->ordering == std::weak_ordering::equivalent) {
          result.found_entry = entry_idx;
          result.insert_slot = slot;
          return result;
        }
      }
      slot = (slot + 1U) & mask;
    }
  }

  [[nodiscard]] Result<EphemeralInsertResult> InsertMemoryValues(std::span<const SqlValue> values,
                                                                 EphemeralInsertMode mode) {
    if (!memory.has_value()) {
      memory.emplace();
    }
    MemoryBackend& mem = *memory;
    if (mem.entries.size() >= static_cast<std::size_t>(kTombstoneBucket)) {
      return std::unexpected(TooLarge("in-memory ephemeral relation capacity exceeded"));
    }
    const std::span<const SqlValue> key = values.first(descriptor.key_field_count);
    const std::uint64_t hash = HashValueKeyPrefix(key, hash_collations);
    auto probed = ProbeMemoryValues(mem, key, hash);
    if (!probed.has_value()) {
      return std::unexpected(std::move(probed.error()));
    }
    if (probed->found_entry.has_value()) {
      if (mode == EphemeralInsertMode::kKeepExisting) {
        return EphemeralInsertResult::kDuplicate;
      }
      auto encoded_size = EncodedRecordSize(values, descriptor.record_options);
      if (!encoded_size.has_value()) {
        return std::unexpected(std::move(encoded_size.error()));
      }
      auto dst = AllocateInSlab(mem, encoded_size->value());
      if (!dst.has_value()) {
        return std::unexpected(std::move(dst.error()));
      }
      auto written = EncodeRecordInto(values, *dst, descriptor.record_options);
      if (!written.has_value()) {
        return std::unexpected(std::move(written.error()));
      }
      mem.entries[*probed->found_entry].bytes = ByteView{*dst}.first(written->value());
      return EphemeralInsertResult::kReplaced;
    }
    auto encoded_size = EncodedRecordSize(values, descriptor.record_options);
    if (!encoded_size.has_value()) {
      return std::unexpected(std::move(encoded_size.error()));
    }
    const std::size_t old_entries_cap = mem.entries.capacity();
    const std::size_t old_buckets_cap = mem.buckets.size();
    const bool will_rehash =
        old_buckets_cap == 0U || (mem.occupied_slots + 1U) * 10U > old_buckets_cap * 6U;
    if (will_rehash) {
      auto cap = EnsureHashTableCapacity(mem);
      if (!cap.has_value()) {
        return std::unexpected(std::move(cap.error()));
      }
    }
    auto dst = AllocateInSlab(mem, encoded_size->value());
    if (!dst.has_value()) {
      return std::unexpected(std::move(dst.error()));
    }
    if (mem.entries.size() == old_entries_cap) {
      const std::size_t next_cap = old_entries_cap == 0U ? 32U : old_entries_cap * 2U;
      auto entry_res = ReserveMemoryDelta(mem, (next_cap - old_entries_cap) * sizeof(MemoryEntry));
      if (!entry_res.has_value()) {
        return std::unexpected(std::move(entry_res.error()));
      }
      try {
        mem.entries.reserve(next_cap);
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        return std::unexpected(Error::OutOfMemory());
      }
    }
    auto written = EncodeRecordInto(values, *dst, descriptor.record_options);
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    const auto new_idx = static_cast<std::uint32_t>(mem.entries.size());
    mem.entries.push_back(
        MemoryEntry{.bytes = ByteView{*dst}.first(written->value()), .hash = hash, .live = true});
    if (!will_rehash) {
      if (!probed->reused_tombstone) {
        ++mem.occupied_slots;
      }
      mem.buckets[probed->insert_slot] = new_idx;
    } else {
      const std::size_t mask = mem.buckets.size() - 1U;
      std::size_t slot = static_cast<std::size_t>(hash) & mask;
      while (mem.buckets[slot] != kEmptyBucket && mem.buckets[slot] != kTombstoneBucket) {
        slot = (slot + 1U) & mask;
      }
      if (mem.buckets[slot] == kEmptyBucket) {
        ++mem.occupied_slots;
      }
      mem.buckets[slot] = new_idx;
    }
    ++count;
    return EphemeralInsertResult::kInserted;
  }

  [[nodiscard]] Result<EphemeralInsertResult> InsertMemory(ByteView record, const RecordView& view,
                                                           EphemeralInsertMode mode) {
    if (!memory.has_value()) {
      memory.emplace();
    }
    MemoryBackend& mem = *memory;
    if (mem.entries.size() >= static_cast<std::size_t>(kTombstoneBucket)) {
      return std::unexpected(TooLarge("in-memory ephemeral relation capacity exceeded"));
    }
    const std::uint64_t hash = HashRecordKeyPrefix(view, hash_collations);
    auto probed = ProbeMemoryRecord(mem, view, hash);
    if (!probed.has_value()) {
      return std::unexpected(std::move(probed.error()));
    }
    if (probed->found_entry.has_value()) {
      if (mode == EphemeralInsertMode::kKeepExisting) {
        return EphemeralInsertResult::kDuplicate;
      }
      auto dst = AllocateInSlab(mem, record.size());
      if (!dst.has_value()) {
        return std::unexpected(std::move(dst.error()));
      }
      if (!record.empty()) {
        std::memcpy(dst->data(), record.data(), record.size());
      }
      mem.entries[*probed->found_entry].bytes = ByteView{*dst};
      return EphemeralInsertResult::kReplaced;
    }
    const std::size_t old_entries_cap = mem.entries.capacity();
    auto cap = EnsureHashTableCapacity(mem);
    if (!cap.has_value()) {
      return std::unexpected(std::move(cap.error()));
    }
    auto dst = AllocateInSlab(mem, record.size());
    if (!dst.has_value()) {
      return std::unexpected(std::move(dst.error()));
    }
    if (mem.entries.size() == old_entries_cap) {
      const std::size_t next_cap = old_entries_cap == 0U ? 32U : old_entries_cap * 2U;
      auto entry_res = ReserveMemoryDelta(mem, (next_cap - old_entries_cap) * sizeof(MemoryEntry));
      if (!entry_res.has_value()) {
        return std::unexpected(std::move(entry_res.error()));
      }
      try {
        mem.entries.reserve(next_cap);
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        return std::unexpected(Error::OutOfMemory());
      }
    }
    if (!record.empty()) {
      std::memcpy(dst->data(), record.data(), record.size());
    }
    const auto new_idx = static_cast<std::uint32_t>(mem.entries.size());
    mem.entries.push_back(MemoryEntry{.bytes = ByteView{*dst}, .hash = hash, .live = true});
    const std::size_t mask = mem.buckets.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (mem.buckets[slot] != kEmptyBucket && mem.buckets[slot] != kTombstoneBucket) {
      slot = (slot + 1U) & mask;
    }
    if (mem.buckets[slot] == kEmptyBucket) {
      ++mem.occupied_slots;
    }
    mem.buckets[slot] = new_idx;
    ++count;
    return EphemeralInsertResult::kInserted;
  }

  [[nodiscard]] Status LoadMemoryCurrent(ByteView bytes) {
    auto parsed = RecordView::Parse(bytes, descriptor.record_options);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    if (parsed->field_count() != descriptor.field_count) {
      return std::unexpected(
          Corruption("ephemeral relation memory record has an invalid field count"));
    }
    current_view = *parsed;
    return {};
  }

  [[nodiscard]] BtreeBackend& Btree() noexcept {
    if (!btree.has_value()) {
      std::terminate();
    }
    return *btree;
  }

  [[nodiscard]] const BtreeBackend& Btree() const noexcept {
    if (!btree.has_value()) {
      std::terminate();
    }
    return *btree;
  }

  [[nodiscard]] TemporaryMemoryAccount& Account() noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] const TemporaryMemoryAccount& Account() const noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] Result<void> CheckStorage() const {
    if (temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return std::unexpected(Misuse("statement temporary storage is failed"));
    }
    return {};
  }

  void MarkStatementFailed() noexcept {
    temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
  }

  void MarkBtreeFailure() noexcept {
    if (btree.has_value()) {
      btree->root.MarkStatementFailed();
    } else {
      MarkStatementFailed();
    }
  }

  [[nodiscard]] Status EnsureBtree() {
    if (btree.has_value()) {
      return {};
    }
    const std::size_t extra_fields =
        (descriptor.purpose == EphemeralRelationPurpose::kMembership ||
         descriptor.purpose == EphemeralRelationPurpose::ReusableMembership)
            ? 1U
            : 0U;
    auto comparison_info = IndexComparisonInfo::CopyOf(
        descriptor.key_columns, IndexKeyShape{
                                    .key_field_count = descriptor.key_field_count,
                                    .all_field_count = descriptor.field_count + extra_fields,
                                });
    if (!comparison_info.has_value()) {
      MarkStatementFailed();
      return std::unexpected(std::move(comparison_info.error()));
    }
    auto root = temporary_storage_detail::RelationArenaAccess::Acquire(*statement_state,
                                                                       std::move(*comparison_info));
    if (!root.has_value()) {
      MarkStatementFailed();
      return std::unexpected(std::move(root.error()));
    }
    btree.emplace(std::move(*root));
    return {};
  }

  void ClearBtreeCurrent() noexcept {
    current_view.reset();
    if (!btree.has_value()) {
      return;
    }
    BtreeBackend& backend = Btree();
    if (backend.current_bytes != 0U) {
      const std::size_t released_bytes = backend.current_bytes;
      backend.current_record = ByteBuffer{};
      backend.current_bytes = 0;
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    } else {
      backend.current_record = ByteBuffer{};
    }
  }

  void ClearPosition() noexcept {
    ClearBtreeCurrent();
    if (btree.has_value()) {
      btree->cursor.reset();
    }
    if (memory.has_value()) {
      memory->lookup_cursor = kEmptyBucket;
    }
  }

  [[nodiscard]] Result<bool> EnsureMemoryLookupIndex(MemoryBackend& mem, std::size_t prefix_width) {
    if (mem.lookup_prefix_width == prefix_width && !mem.lookup_heads.empty()) {
      return true;
    }
    std::size_t cap = 64U;
    while (cap < count * 2U && cap <= (std::numeric_limits<std::size_t>::max() >> 1U)) {
      cap <<= 1U;
    }
    const std::size_t old_bytes =
        (mem.lookup_heads.capacity() + mem.lookup_next.capacity()) * sizeof(std::uint32_t);
    const std::size_t new_bytes = (cap + mem.entries.size()) * sizeof(std::uint32_t);
    if (new_bytes > old_bytes) {
      auto reserved = ReserveMemoryDelta(mem, new_bytes - old_bytes);
      if (!reserved.has_value()) {
        if (reserved.error().code() == ErrorCode::kTooLarge) {
          return false;
        }
        return std::unexpected(std::move(reserved.error()));
      }
    }
    auto populated = ephemeral_detail::PopulateMemoryLookupBuckets(
        mem, cap, prefix_width, hash_collations, descriptor.key_columns, descriptor.record_options);
    if (!populated.has_value()) {
      return std::unexpected(std::move(populated.error()));
    }
    return true;
  }

  [[nodiscard]] Result<bool> MatchMemoryLookupPrefix(ByteView entry_bytes,
                                                     std::span<const SqlValue> key) const {
    if (key.size() == 1U) {
      if (key[0].type() == SqlValueType::kInteger) {
        const FastRecordScalar fast = TryReadInlineRecordField(entry_bytes, 0U, true);
        if (fast.kind == FastRecordScalarKind::kInteger) {
          return fast.integer_value == SqlValueAccess::Integer(key[0]);
        }
      } else if (key[0].type() == SqlValueType::kText && !hash_collations.empty() &&
                 hash_collations[0] == BuiltinHashCollation::kBinary) {
        const FastRecordScalar fast = TryReadInlineRecordField(entry_bytes, 0U, true);
        if (fast.kind == FastRecordScalarKind::kText) {
          return AsStringView(fast.bytes_value) == SqlValueAccess::Text(key[0]).bytes();
        }
      }
    }
    auto parsed = RecordView::Parse(entry_bytes, descriptor.record_options);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    auto cmp = CompareIndexRecord(*parsed, key, descriptor.key_columns);
    if (!cmp.has_value()) {
      return std::unexpected(std::move(cmp.error()));
    }
    return cmp->ordering == std::weak_ordering::equivalent;
  }

  [[nodiscard]] Result<void> LoadBtreeCurrent() {
    current_view.reset();
    BtreeBackend& backend = Btree();
    if (!backend.cursor.has_value()) {
      return std::unexpected(Internal("ephemeral relation B-tree cursor is unavailable"));
    }
    auto payload = backend.cursor->payload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    if (payload->is_fully_local()) {
      auto parsed = RecordView::Parse(payload->local_bytes(), descriptor.record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      if (parsed->field_count() != descriptor.field_count) {
        return std::unexpected(
            Corruption("ephemeral relation B-tree record has an invalid field count"));
      }
      current_view = *parsed;
      return {};
    }

    auto copied = backend.cursor->CopyPayload();
    if (!copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
    const std::size_t copied_bytes = copied->capacity().value();
    auto reserved = Account().Reserve(ByteCount{copied_bytes});
    if (!reserved.has_value() && physical_file_mode &&
        reserved.error().code() == ErrorCode::kTooLarge) {
      reserved = Account().ReserveWorkingSet(ByteCount{copied_bytes});
    }
    if (!reserved.has_value()) {
      return std::unexpected(std::move(reserved.error()));
    }
    backend.current_record = std::move(*copied);
    backend.current_bytes = copied_bytes;
    auto parsed = RecordView::Parse(backend.current_record.view(), descriptor.record_options);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    if (parsed->field_count() != descriptor.field_count) {
      return std::unexpected(
          Corruption("ephemeral relation B-tree record has an invalid field count"));
    }
    current_view = *parsed;
    return {};
  }

  [[nodiscard]] Result<IndexBtreeCursor*> OpenBtreeCursor() {
    BtreeBackend& backend = Btree();
    if (backend.cursor.has_value()) {
      return &*backend.cursor;
    }
    auto cursor = IndexBtreeCursor::Open(backend.root.database(), backend.root.root_page(),
                                         backend.root.writer().comparison_info());
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    return &backend.cursor.emplace(std::move(*cursor));
  }

  [[nodiscard]] Result<bool> AdvancePosition() {
    BtreeBackend& backend = Btree();
    if (!backend.cursor.has_value()) {
      return std::unexpected(Internal("ephemeral relation B-tree cursor is unavailable"));
    }
    ClearBtreeCurrent();
    auto advanced = backend.cursor->Next();
    if (!advanced.has_value()) {
      return std::unexpected(std::move(advanced.error()));
    }
    if (*advanced) {
      return true;
    }
    ClearPosition();
    return false;
  }

  [[nodiscard]] Result<std::weak_ordering> CompareCurrentPrefix(std::span<const SqlValue> key) {
    BtreeBackend& backend = Btree();
    if (!backend.cursor.has_value()) {
      return std::unexpected(Internal("ephemeral relation B-tree cursor is unavailable"));
    }
    return backend.cursor->CompareCurrent(key);
  }

  [[nodiscard]] Result<bool> SeekBtreeKey(std::span<const SqlValue> key) {
    ClearBtreeCurrent();
    if (count == 0U) {
      return false;
    }
    if (!has_btree()) {
      return std::unexpected(Internal("nonempty ephemeral relation has no B-tree"));
    }
    auto opened = OpenBtreeCursor();
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    auto positioned = (*opened)->Seek(key, BtreeSeekMode::kGreaterOrEqual);
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    if (!*positioned) {
      return false;
    }
    auto comparison = CompareCurrentPrefix(key);
    if (!comparison.has_value()) {
      return std::unexpected(std::move(comparison.error()));
    }
    return *comparison == std::weak_ordering::equivalent;
  }

  [[nodiscard]] Status LoadNullPresence() {
    has_null_key = false;
    if (!descriptor.track_nulls || count == 0U) {
      return {};
    }
    if (!has_btree()) {
      return std::unexpected(Internal("nonempty ephemeral relation has no B-tree"));
    }
    auto opened = OpenBtreeCursor();
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    auto positioned = (*opened)->First();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    if (!*positioned) {
      return std::unexpected(Corruption("nonempty ephemeral relation has no first record"));
    }
    const std::array<SqlValue, 1> null_key{SqlValue{}};
    auto comparison = CompareCurrentPrefix(null_key);
    if (!comparison.has_value()) {
      return std::unexpected(std::move(comparison.error()));
    }
    has_null_key = *comparison == std::weak_ordering::equivalent;
    return {};
  }

  [[nodiscard]] Result<EphemeralInsertResult> InsertBtree(ByteView record,
                                                          EphemeralInsertMode mode) {
    BtreeBackend& backend = Btree();
    if (count != std::numeric_limits<std::size_t>::max()) {
      auto inserted = mode == EphemeralInsertMode::kKeepExisting
                          ? backend.root.writer().InsertIfAbsentEncoded(record)
                          : backend.root.writer().InsertOrReplaceEncoded(record);
      if (!inserted.has_value()) {
        MarkBtreeFailure();
        return std::unexpected(std::move(inserted.error()));
      }
      if (*inserted) {
        ++count;
        return EphemeralInsertResult::kInserted;
      }
      return mode == EphemeralInsertMode::kKeepExisting ? EphemeralInsertResult::kDuplicate
                                                        : EphemeralInsertResult::kReplaced;
    }
    auto contained = backend.root.writer().ContainsEncoded(record);
    if (!contained.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(contained.error()));
    }
    if (*contained) {
      if (mode == EphemeralInsertMode::kKeepExisting) {
        return EphemeralInsertResult::kDuplicate;
      }
      auto replaced = backend.root.writer().ReplaceEncoded(record);
      if (!replaced.has_value()) {
        MarkBtreeFailure();
        return std::unexpected(std::move(replaced.error()));
      }
      return EphemeralInsertResult::kReplaced;
    }
    return std::unexpected(TooLarge("ephemeral relation record count is exhausted"));
  }

  EphemeralRelationDescriptor descriptor;
  temporary_storage_detail::StatementState* statement_state;
  bool physical_file_mode;
  bool memory_eligible = false;
  std::vector<BuiltinHashCollation> hash_collations;
  std::optional<MemoryBackend> memory;
  std::optional<BtreeBackend> btree;
  std::optional<RecordView> current_view;
  std::vector<SqlValue> append_scratch;
  std::size_t count = 0;
  std::int64_t next_sequence = 0;
  bool has_null_key = false;
  EphemeralRelationState state = EphemeralRelationState::kWriting;
  std::optional<TemporaryMemoryAccount> memory_account;
};

std::string_view EphemeralRelationStateName(EphemeralRelationState state) noexcept {
  switch (state) {
    case EphemeralRelationState::kWriting:
      return "writing";
    case EphemeralRelationState::kPositioned:
      return "positioned";
    case EphemeralRelationState::kExhausted:
      return "exhausted";
    case EphemeralRelationState::kClosed:
      return "closed";
    case EphemeralRelationState::kLookupReady:
      return "lookup-ready";
    case EphemeralRelationState::kLookupPositioned:
      return "lookup-positioned";
  }
  return "unknown";
}

EphemeralRelation::EphemeralRelation(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

EphemeralRelation::EphemeralRelation(EphemeralRelation&&) noexcept = default;

EphemeralRelation& EphemeralRelation::operator=(EphemeralRelation&&) noexcept = default;

EphemeralRelation::~EphemeralRelation() = default;

Result<EphemeralRelation> EphemeralRelation::Create(const EphemeralRelationDescriptor& descriptor,
                                                    StatementTemporaryStorage& storage) {
  auto validated = ValidateDescriptor(descriptor);
  if (!validated.has_value()) {
    return std::unexpected(std::move(validated.error()));
  }
  try {
    auto impl = std::make_unique<Impl>(descriptor, storage);
    auto account = storage.RegisterMemoryOwner(*impl);
    if (!account.has_value()) {
      return std::unexpected(std::move(account.error()));
    }
    impl->memory_account.emplace(std::move(*account));
    if (descriptor.prefer_in_memory_hash) {
      if (descriptor.purpose == EphemeralRelationPurpose::kMaterialized) {
        impl->memory_eligible = true;
      } else if (descriptor.purpose == EphemeralRelationPurpose::kMembership ||
                 descriptor.purpose == EphemeralRelationPurpose::ReusableMembership ||
                 descriptor.purpose == EphemeralRelationPurpose::kLookup) {
        bool all_builtin = true;
        impl->hash_collations.reserve(descriptor.key_columns.size());
        for (const IndexColumnOrder& column : descriptor.key_columns) {
          const auto kind = ClassifyHashCollation(column.collation());
          if (!kind.has_value()) {
            all_builtin = false;
            impl->hash_collations.clear();
            break;
          }
          impl->hash_collations.push_back(*kind);
        }
        impl->memory_eligible = all_builtin;
      }
    }
    return EphemeralRelation{std::move(impl)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool EphemeralRelation::valid() const noexcept { return impl_ != nullptr; }

EphemeralRelationState EphemeralRelation::state() const noexcept {
  return impl_ == nullptr ? EphemeralRelationState::kClosed : impl_->state;
}

std::size_t EphemeralRelation::record_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->count;
}

ByteCount EphemeralRelation::memory_usage() const noexcept {
  return impl_ == nullptr ? ByteCount{0} : impl_->Account().retained_bytes();
}

bool EphemeralRelation::file_backed() const noexcept {
  return impl_ != nullptr && impl_->file_backed();
}

Result<EphemeralInsertResult> EphemeralRelation::Insert(ByteBuffer record,
                                                        EphemeralInsertMode mode) {
  return InsertEncoded(record.view(), mode);
}

Result<EphemeralInsertResult> EphemeralRelation::InsertEncoded(ByteView record,
                                                               EphemeralInsertMode mode) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kMaterialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral relation insertion requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (!IsValid(mode)) {
    return std::unexpected(Misuse("ephemeral relation insertion mode is invalid"));
  }
  auto view = RecordView::Parse(record, impl_->descriptor.record_options);
  if (!view.has_value()) {
    Error error = std::move(view.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (view->field_count() != impl_->descriptor.field_count) {
    Error error = Misuse("ephemeral relation record field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }

  if (impl_->memory_eligible && !impl_->has_btree()) {
    auto inserted = impl_->InsertMemory(record, *view, mode);
    if (inserted.has_value()) {
      return *inserted;
    }
    if (inserted.error().code() != ErrorCode::kTooLarge) {
      Error error = std::move(inserted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto spilled = impl_->SpillMemoryToBtree();
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }

  auto opened = impl_->EnsureBtree();
  if (!opened.has_value()) {
    Error error = std::move(opened.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto inserted = impl_->InsertBtree(record, mode);
  if (!inserted.has_value()) {
    Error error = std::move(inserted.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return *inserted;
}

Result<EphemeralInsertResult> EphemeralRelation::InsertValues(std::span<const SqlValue> values,
                                                              EphemeralInsertMode mode) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kMaterialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral relation insertion requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (!IsValid(mode)) {
    return std::unexpected(Misuse("ephemeral relation insertion mode is invalid"));
  }
  if (values.size() != impl_->descriptor.field_count) {
    Error error = Misuse("ephemeral relation record field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }

  if (impl_->memory_eligible && !impl_->has_btree()) {
    auto inserted = impl_->InsertMemoryValues(values, mode);
    if (inserted.has_value()) {
      return *inserted;
    }
    if (inserted.error().code() != ErrorCode::kTooLarge) {
      Error error = std::move(inserted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto spilled = impl_->SpillMemoryToBtree();
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }

  auto opened = impl_->EnsureBtree();
  if (!opened.has_value()) {
    Error error = std::move(opened.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto encoded_size = EncodedRecordSize(values, impl_->descriptor.record_options);
  if (!encoded_size.has_value()) {
    Error error = std::move(encoded_size.error());
    Close();
    return std::unexpected(std::move(error));
  }
  std::array<std::byte, 256> stack_buffer{};
  if (encoded_size->value() <= stack_buffer.size()) {
    auto written =
        EncodeRecordInto(values, MutableByteView{stack_buffer}.first(encoded_size->value()),
                         impl_->descriptor.record_options);
    if (!written.has_value()) {
      Error error = std::move(written.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto inserted = impl_->InsertBtree(ByteView{stack_buffer}.first(written->value()), mode);
    if (!inserted.has_value()) {
      Error error = std::move(inserted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return *inserted;
  }
  auto encoded = EncodeRecord(values, impl_->descriptor.record_options);
  if (!encoded.has_value()) {
    Error error = std::move(encoded.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto inserted = impl_->InsertBtree(encoded->view(), mode);
  if (!inserted.has_value()) {
    Error error = std::move(inserted.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return *inserted;
}

Status EphemeralRelation::AppendRow(std::span<const SqlValue> values) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::kMaterialized) {
    return std::unexpected(
        Misuse("ephemeral materialized append requires a writing materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (values.size() != impl_->descriptor.field_count - 1U) {
    Error error = Misuse("ephemeral materialized row field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->next_sequence == std::numeric_limits<std::int64_t>::max()) {
    Error error = TooLarge("ephemeral materialized sequence counter is exhausted");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->memory_eligible && !impl_->has_btree()) {
    try {
      struct ClearScratch {
        std::vector<SqlValue>& scratch;
        ~ClearScratch() { scratch.clear(); }
      };
      impl_->append_scratch.resize(values.size() + 1U);
      const ClearScratch clear{.scratch = impl_->append_scratch};
      impl_->append_scratch[0] = SqlValue::Integer(impl_->next_sequence + 1);
      for (std::size_t index = 0; index < values.size(); ++index) {
        SqlValueAccess::BorrowStable(impl_->append_scratch[index + 1U], values[index]);
      }
      auto encoded_size =
          EncodedRecordSize(impl_->append_scratch, impl_->descriptor.record_options);
      if (!encoded_size.has_value()) {
        Error error = std::move(encoded_size.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (!impl_->memory.has_value()) {
        impl_->memory.emplace();
      }
      Impl::MemoryBackend& mem = impl_->Memory();
      auto dst = impl_->AllocateInSlab(mem, encoded_size->value());
      bool need_spill = false;
      if (!dst.has_value()) {
        if (dst.error().code() == ErrorCode::kTooLarge) {
          need_spill = true;
        } else {
          Error error = std::move(dst.error());
          Close();
          return std::unexpected(std::move(error));
        }
      }
      if (!need_spill && mem.entries.size() == mem.entries.capacity()) {
        const std::size_t old_cap = mem.entries.capacity();
        const std::size_t next_cap = old_cap == 0U ? 32U : old_cap * 2U;
        auto entry_res =
            impl_->ReserveMemoryDelta(mem, (next_cap - old_cap) * sizeof(Impl::MemoryEntry));
        if (!entry_res.has_value()) {
          if (entry_res.error().code() == ErrorCode::kTooLarge) {
            need_spill = true;
          } else {
            Error error = std::move(entry_res.error());
            Close();
            return std::unexpected(std::move(error));
          }
        } else {
          mem.entries.reserve(next_cap);
        }
      }
      if (!need_spill) {
        auto written =
            EncodeRecordInto(impl_->append_scratch, *dst, impl_->descriptor.record_options);
        if (!written.has_value()) {
          Error error = std::move(written.error());
          Close();
          return std::unexpected(std::move(error));
        }
        mem.entries.push_back(Impl::MemoryEntry{
            .bytes = ByteView{*dst}.first(written->value()),
            .hash = 0U,
            .live = true,
        });
        ++impl_->count;
        ++impl_->next_sequence;
        return {};
      }
      auto spilled = impl_->SpillMemoryToBtree();
      if (!spilled.has_value()) {
        Error error = std::move(spilled.error());
        Close();
        return std::unexpected(std::move(error));
      }
    } catch (const std::bad_alloc&) {
      impl_->MarkStatementFailed();
      Close();
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      impl_->MarkStatementFailed();
      Close();
      return std::unexpected(Error::OutOfMemory());
    }
  }
  auto opened = impl_->EnsureBtree();
  if (!opened.has_value()) {
    Error error = std::move(opened.error());
    Close();
    return std::unexpected(std::move(error));
  }
  try {
    auto encoded = [&]() -> Result<ByteBuffer> {
      struct ClearScratch {
        std::vector<SqlValue>& scratch;
        ~ClearScratch() { scratch.clear(); }
      };
      impl_->append_scratch.resize(values.size() + 1U);
      const ClearScratch clear{.scratch = impl_->append_scratch};
      impl_->append_scratch[0] = SqlValue::Integer(impl_->next_sequence + 1);
      for (std::size_t index = 0; index < values.size(); ++index) {
        SqlValueAccess::BorrowStable(impl_->append_scratch[index + 1U], values[index]);
      }
      return EncodeRecord(impl_->append_scratch, impl_->descriptor.record_options);
    }();
    if (!encoded.has_value()) {
      Error error = std::move(encoded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto inserted = impl_->InsertBtree(encoded->view(), EphemeralInsertMode::kKeepExisting);
    if (!inserted.has_value()) {
      Error error = std::move(inserted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (*inserted != EphemeralInsertResult::kInserted) {
      impl_->MarkBtreeFailure();
      Close();
      return std::unexpected(
          Internal("materialized relation encountered a duplicate sequence key"));
    }
    ++impl_->next_sequence;
    return {};
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Status EphemeralRelation::EnqueueRow(std::span<const SqlValue> values) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral queue enqueue requires a writing queue relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (values.size() != impl_->descriptor.field_count - 1U) {
    Error error = Misuse("ephemeral queue row field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->next_sequence == std::numeric_limits<std::int64_t>::max()) {
    Error error = TooLarge("ephemeral queue sequence counter is exhausted");
    Close();
    return std::unexpected(std::move(error));
  }
  auto opened = impl_->EnsureBtree();
  if (!opened.has_value()) {
    Error error = std::move(opened.error());
    Close();
    return std::unexpected(std::move(error));
  }
  try {
    const std::size_t order_key_count = impl_->descriptor.key_field_count - 1U;
    auto encoded = [&]() -> Result<ByteBuffer> {
      struct ClearScratch {
        std::vector<SqlValue>& scratch;
        ~ClearScratch() { scratch.clear(); }
      };
      impl_->append_scratch.resize(values.size() + 1U);
      const ClearScratch clear{.scratch = impl_->append_scratch};
      for (std::size_t index = 0; index < order_key_count; ++index) {
        SqlValueAccess::BorrowStable(impl_->append_scratch[index], values[index]);
      }
      impl_->append_scratch[order_key_count] = SqlValue::Integer(impl_->next_sequence + 1);
      for (std::size_t index = order_key_count; index < values.size(); ++index) {
        SqlValueAccess::BorrowStable(impl_->append_scratch[index + 1U], values[index]);
      }
      return EncodeRecord(impl_->append_scratch, impl_->descriptor.record_options);
    }();
    if (!encoded.has_value()) {
      Error error = std::move(encoded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto inserted = impl_->InsertBtree(encoded->view(), EphemeralInsertMode::kKeepExisting);
    if (!inserted.has_value()) {
      Error error = std::move(inserted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (*inserted != EphemeralInsertResult::kInserted) {
      impl_->MarkBtreeFailure();
      Close();
      return std::unexpected(Internal("queue relation encountered a duplicate sequence key"));
    }
    ++impl_->next_sequence;
    return {};
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::PopFirst(std::span<SqlValue> output) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral queue pop requires a writing queue relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  const std::size_t payload_count =
      impl_->descriptor.field_count - impl_->descriptor.key_field_count;
  if (output.size() != payload_count) {
    Error error = Misuse("ephemeral queue pop width does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->count == 0U) {
    return false;
  }
  if (!impl_->has_btree()) {
    impl_->MarkStatementFailed();
    Error error = Internal("nonempty queue relation has no B-tree");
    Close();
    return std::unexpected(std::move(error));
  }
  try {
    auto opened = impl_->OpenBtreeCursor();
    if (!opened.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(opened.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto positioned = (*opened)->First();
    if (!positioned.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(positioned.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*positioned) {
      impl_->MarkBtreeFailure();
      Error error = Corruption("nonempty queue relation has no first record");
      Close();
      return std::unexpected(std::move(error));
    }
    auto copied = (*opened)->CopyPayload();
    if (!copied.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(copied.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->ClearPosition();

    const std::size_t copied_bytes = copied->capacity().value();
    auto reserved = impl_->Account().Reserve(ByteCount{copied_bytes});
    if (!reserved.has_value() && impl_->physical_file_mode &&
        reserved.error().code() == ErrorCode::kTooLarge) {
      reserved = impl_->Account().ReserveWorkingSet(ByteCount{copied_bytes});
    }
    if (!reserved.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(reserved.error());
      Close();
      return std::unexpected(std::move(error));
    }

    auto extracted = [&]() -> Result<void> {
      struct ReleaseCopiedBytes {
        TemporaryMemoryAccount& account;
        std::size_t bytes;
        ~ReleaseCopiedBytes() {
          const auto released = account.Release(ByteCount{bytes});
          if (!released.has_value()) {
            std::terminate();
          }
        }
      };
      const ReleaseCopiedBytes release_copied{
          .account = impl_->Account(),
          .bytes = copied_bytes,
      };
      struct ClearScratch {
        std::vector<SqlValue>& scratch;
        ~ClearScratch() { scratch.clear(); }
      };
      impl_->append_scratch.clear();
      const ClearScratch clear_scratch{.scratch = impl_->append_scratch};

      auto parsed = RecordView::Parse(copied->view(), impl_->descriptor.record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      if (parsed->field_count() != impl_->descriptor.field_count) {
        return std::unexpected(Corruption("queue relation record has an invalid field count"));
      }
      RecordCursor cursor = parsed->cursor();
      for (std::size_t skip = 0; skip < impl_->descriptor.key_field_count; ++skip) {
        if (!cursor.Next().has_value()) {
          return std::unexpected(Corruption("queue relation record ended before payload fields"));
        }
      }
      impl_->append_scratch.reserve(payload_count);
      for (std::size_t index = 0; index < payload_count; ++index) {
        const std::optional<RecordFieldView> field = cursor.Next();
        if (!field.has_value()) {
          return std::unexpected(Corruption("queue relation record ended before payload width"));
        }
        impl_->append_scratch.push_back(field->ToOwned());
      }
      auto deleted = impl_->Btree().root.writer().DeleteEncoded(copied->view());
      if (!deleted.has_value()) {
        return std::unexpected(std::move(deleted.error()));
      }
      if (!*deleted) {
        return std::unexpected(Corruption("queue relation failed to erase its first record"));
      }
      --impl_->count;
      for (std::size_t index = 0; index < payload_count; ++index) {
        output[index] = std::move(impl_->append_scratch[index]);
      }
      return {};
    }();
    if (!extracted.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(extracted.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::Contains(ByteView key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kMaterialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral relation membership requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto view = RecordView::Parse(key, impl_->descriptor.record_options);
  if (!view.has_value()) {
    Error error = std::move(view.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (view->field_count() != impl_->descriptor.key_field_count) {
    Error error = Misuse("ephemeral relation key field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    const std::uint64_t hash = HashRecordKeyPrefix(*view, impl_->hash_collations);
    auto probed = impl_->ProbeMemoryRecord(impl_->Memory(), *view, hash);
    if (!probed.has_value()) {
      Error error = std::move(probed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return probed->found_entry.has_value();
  }
  if (!impl_->has_btree()) {
    return false;
  }
  auto contained = impl_->Btree().root.writer().ContainsEncoded(key);
  if (!contained.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(contained.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return *contained;
}

Result<bool> EphemeralRelation::Contains(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kLookupReady ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::ReusableMembership) {
    return std::unexpected(Misuse("borrowed membership requires a sealed reusable relation"));
  }
  if (key.size() != impl_->descriptor.key_field_count) {
    return std::unexpected(Misuse("ephemeral membership key has an invalid width"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    auto contained = impl_->ContainsMemoryValues(impl_->Memory(), key);
    if (!contained.has_value()) {
      Error error = std::move(contained.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return *contained;
  }
  try {
    auto contained = impl_->SeekBtreeKey(key);
    if (!contained.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(contained.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return *contained;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::HasNullKey() const {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kLookupReady ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::ReusableMembership ||
      !impl_->descriptor.track_nulls) {
    return std::unexpected(Misuse("null presence requires a tracked sealed membership relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  return impl_->has_null_key;
}

Result<bool> EphemeralRelation::Erase(ByteView key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kMaterialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral relation erase requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto view = RecordView::Parse(key, impl_->descriptor.record_options);
  if (!view.has_value()) {
    Error error = std::move(view.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (view->field_count() != impl_->descriptor.key_field_count) {
    Error error = Misuse("ephemeral relation key field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    const std::uint64_t hash = HashRecordKeyPrefix(*view, impl_->hash_collations);
    auto probed = impl_->ProbeMemoryRecord(mem, *view, hash);
    if (!probed.has_value()) {
      Error error = std::move(probed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!probed->found_entry.has_value()) {
      return false;
    }
    mem.entries[*probed->found_entry].live = false;
    mem.buckets[probed->insert_slot] = Impl::kTombstoneBucket;
    if (impl_->count == 0U) {
      Error error = Internal("ephemeral relation record count underflowed");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
    return true;
  }
  if (!impl_->has_btree()) {
    return false;
  }
  auto erased = impl_->Btree().root.writer().DeleteEncoded(key);
  if (!erased.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(erased.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (*erased) {
    if (impl_->count == 0U) {
      impl_->MarkBtreeFailure();
      Error error = Internal("ephemeral relation record count underflowed");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
  }
  return *erased;
}

Status EphemeralRelation::SealForLookup() {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kMembership ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral lookup sealing requires a writing lookup relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  if (impl_->has_memory()) {
    impl_->has_null_key = false;
    if (impl_->descriptor.track_nulls && impl_->count > 0U) {
      const std::array<SqlValue, 1> null_key{SqlValue{}};
      auto found_null = impl_->ContainsMemoryValues(impl_->Memory(), null_key);
      if (!found_null.has_value()) {
        Error error = std::move(found_null.error());
        Close();
        return std::unexpected(std::move(error));
      }
      impl_->has_null_key = *found_null;
    }
    impl_->state = EphemeralRelationState::kLookupReady;
    return {};
  }
  try {
    auto loaded = impl_->LoadNullPresence();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kLookupReady;
    return {};
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::SeekPrefix(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::kLookup ||
      (impl_->state != EphemeralRelationState::kLookupReady &&
       impl_->state != EphemeralRelationState::kLookupPositioned)) {
    return std::unexpected(Misuse("ephemeral prefix seek requires a sealed lookup relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  impl_->state = EphemeralRelationState::kLookupReady;
  if (key.empty() || key.size() > impl_->descriptor.key_field_count) {
    return std::unexpected(Misuse("ephemeral prefix key has an invalid width"));
  }
  try {
    if (impl_->has_memory()) {
      if (impl_->count == 0U) {
        return false;
      }
      Impl::MemoryBackend& mem = impl_->Memory();
      auto built = impl_->EnsureMemoryLookupIndex(mem, key.size());
      if (!built.has_value()) {
        Error error = std::move(built.error());
        Close();
        return std::unexpected(std::move(error));
      }
      if (*built) {
        const auto prefix_colls =
            std::span<const BuiltinHashCollation>{impl_->hash_collations}.first(
                std::min(key.size(), impl_->hash_collations.size()));
        const std::uint64_t hash = HashValueKeyPrefix(key, prefix_colls);
        const std::size_t mask = mem.lookup_heads.size() - 1U;
        for (std::uint32_t idx = mem.lookup_heads[static_cast<std::size_t>(hash) & mask];
             idx != Impl::kEmptyBucket; idx = mem.lookup_next[idx]) {
          auto matched = impl_->MatchMemoryLookupPrefix(mem.entries[idx].bytes, key);
          if (!matched.has_value()) {
            Error error = std::move(matched.error());
            Close();
            return std::unexpected(std::move(error));
          }
          if (*matched) {
            auto loaded = impl_->LoadMemoryCurrent(mem.entries[idx].bytes);
            if (!loaded.has_value()) {
              Error error = std::move(loaded.error());
              Close();
              return std::unexpected(std::move(error));
            }
            mem.lookup_cursor = idx;
            impl_->state = EphemeralRelationState::kLookupPositioned;
            return true;
          }
        }
        return false;
      }
      auto spilled = impl_->SpillMemoryToBtree();
      if (!spilled.has_value()) {
        Error error = std::move(spilled.error());
        Close();
        return std::unexpected(std::move(error));
      }
    }
    auto contained = impl_->SeekBtreeKey(key);
    if (!contained.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(contained.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*contained) {
      impl_->ClearPosition();
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kLookupPositioned;
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::NextPrefix(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::kLookup ||
      impl_->state != EphemeralRelationState::kLookupPositioned) {
    return std::unexpected(Misuse("ephemeral prefix next requires a current lookup record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (key.empty() || key.size() > impl_->descriptor.key_field_count) {
    impl_->ClearPosition();
    impl_->state = EphemeralRelationState::kLookupReady;
    return std::unexpected(Misuse("ephemeral prefix key has an invalid width"));
  }
  try {
    if (impl_->has_memory()) {
      Impl::MemoryBackend& mem = impl_->Memory();
      impl_->current_view.reset();
      if (mem.lookup_cursor == Impl::kEmptyBucket || mem.lookup_prefix_width != key.size()) {
        impl_->ClearPosition();
        impl_->state = EphemeralRelationState::kLookupReady;
        return false;
      }
      for (std::uint32_t idx = mem.lookup_next[mem.lookup_cursor]; idx != Impl::kEmptyBucket;
           idx = mem.lookup_next[idx]) {
        auto matched = impl_->MatchMemoryLookupPrefix(mem.entries[idx].bytes, key);
        if (!matched.has_value()) {
          Error error = std::move(matched.error());
          Close();
          return std::unexpected(std::move(error));
        }
        if (*matched) {
          auto loaded = impl_->LoadMemoryCurrent(mem.entries[idx].bytes);
          if (!loaded.has_value()) {
            Error error = std::move(loaded.error());
            Close();
            return std::unexpected(std::move(error));
          }
          mem.lookup_cursor = idx;
          return true;
        }
      }
      impl_->ClearPosition();
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    auto advanced = impl_->AdvancePosition();
    if (!advanced.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(advanced.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*advanced) {
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    auto comparison = impl_->CompareCurrentPrefix(key);
    if (!comparison.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(comparison.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (*comparison != std::weak_ordering::equivalent) {
      impl_->ClearPosition();
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::First() {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::kMaterialized ||
      (impl_->state != EphemeralRelationState::kLookupReady &&
       impl_->state != EphemeralRelationState::kLookupPositioned)) {
    return std::unexpected(Misuse("materialized scan requires a sealed materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearBtreeCurrent();
  impl_->state = EphemeralRelationState::kLookupReady;
  if (impl_->count == 0U) {
    impl_->ClearPosition();
    return false;
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    mem.scan_pos = 0U;
    auto loaded = impl_->LoadMemoryCurrent(mem.entries[0U].bytes);
    if (!loaded.has_value()) {
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kLookupPositioned;
    return true;
  }
  if (!impl_->has_btree()) {
    impl_->MarkStatementFailed();
    Error error = Internal("nonempty materialized relation has no B-tree");
    Close();
    return std::unexpected(std::move(error));
  }
  try {
    auto opened = impl_->OpenBtreeCursor();
    if (!opened.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(opened.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto positioned = (*opened)->First();
    if (!positioned.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(positioned.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*positioned) {
      impl_->ClearPosition();
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kLookupPositioned;
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::Last() {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::kMaterialized ||
      (impl_->state != EphemeralRelationState::kLookupReady &&
       impl_->state != EphemeralRelationState::kLookupPositioned)) {
    return std::unexpected(Misuse("materialized scan requires a sealed materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearBtreeCurrent();
  impl_->state = EphemeralRelationState::kLookupReady;
  if (impl_->count == 0U) {
    impl_->ClearPosition();
    return false;
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    mem.scan_pos = mem.entries.size() - 1U;
    auto loaded = impl_->LoadMemoryCurrent(mem.entries[mem.scan_pos].bytes);
    if (!loaded.has_value()) {
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kLookupPositioned;
    return true;
  }
  if (!impl_->has_btree()) {
    impl_->MarkStatementFailed();
    Error error = Internal("nonempty materialized relation has no B-tree");
    Close();
    return std::unexpected(std::move(error));
  }
  try {
    auto opened = impl_->OpenBtreeCursor();
    if (!opened.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(opened.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto positioned = (*opened)->Last();
    if (!positioned.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(positioned.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*positioned) {
      impl_->ClearPosition();
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kLookupPositioned;
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::Advance() {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::kMaterialized ||
      impl_->state != EphemeralRelationState::kLookupPositioned) {
    return std::unexpected(
        Misuse("materialized advance requires a positioned materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    impl_->current_view.reset();
    if (mem.scan_pos + 1U >= mem.entries.size()) {
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    ++mem.scan_pos;
    auto loaded = impl_->LoadMemoryCurrent(mem.entries[mem.scan_pos].bytes);
    if (!loaded.has_value()) {
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  }
  try {
    auto advanced = impl_->AdvancePosition();
    if (!advanced.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(advanced.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*advanced) {
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::Previous() {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::kMaterialized ||
      impl_->state != EphemeralRelationState::kLookupPositioned) {
    return std::unexpected(
        Misuse("materialized previous requires a positioned materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    impl_->current_view.reset();
    if (mem.scan_pos == 0U) {
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    --mem.scan_pos;
    auto loaded = impl_->LoadMemoryCurrent(mem.entries[mem.scan_pos].bytes);
    if (!loaded.has_value()) {
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  }
  try {
    Impl::BtreeBackend& backend = impl_->Btree();
    if (!backend.cursor.has_value()) {
      impl_->MarkStatementFailed();
      Error error = Internal("ephemeral relation B-tree cursor is unavailable");
      Close();
      return std::unexpected(std::move(error));
    }
    IndexBtreeCursor& cursor = *backend.cursor;
    impl_->ClearBtreeCurrent();
    auto moved = cursor.Previous();
    if (!moved.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(moved.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*moved) {
      impl_->ClearPosition();
      impl_->state = EphemeralRelationState::kLookupReady;
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Status EphemeralRelation::ClearPosition() {
  if (impl_ == nullptr) {
    return std::unexpected(Misuse("cannot clear a closed ephemeral relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  if (impl_->state == EphemeralRelationState::kLookupPositioned) {
    impl_->state = EphemeralRelationState::kLookupReady;
  } else if (impl_->state == EphemeralRelationState::kPositioned) {
    impl_->state = EphemeralRelationState::kExhausted;
  }
  return {};
}

Status EphemeralRelation::Rewind() {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kWriting ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::kMembership) {
    return std::unexpected(Misuse("ephemeral relation rewind requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  if (impl_->count == 0U) {
    impl_->state = EphemeralRelationState::kExhausted;
    return {};
  }
  if (impl_->has_memory()) {
    try {
      Impl::MemoryBackend& mem = impl_->Memory();
      mem.sorted_order.clear();
      mem.sorted_order.reserve(impl_->count);
      for (std::uint32_t idx = 0U; idx < static_cast<std::uint32_t>(mem.entries.size()); ++idx) {
        if (mem.entries[idx].live) {
          mem.sorted_order.push_back(idx);
        }
      }
      std::optional<Error> sort_error;
      std::ranges::sort(
          mem.sorted_order, [&](std::uint32_t lhs_idx, std::uint32_t rhs_idx) -> bool {
            if (sort_error.has_value()) {
              return false;
            }
            auto lhs =
                RecordView::Parse(mem.entries[lhs_idx].bytes, impl_->descriptor.record_options);
            if (!lhs.has_value()) {
              sort_error = std::move(lhs.error());
              return false;
            }
            auto rhs =
                RecordView::Parse(mem.entries[rhs_idx].bytes, impl_->descriptor.record_options);
            if (!rhs.has_value()) {
              sort_error = std::move(rhs.error());
              return false;
            }
            auto cmp = CompareRecordPrefixes(*lhs, *rhs, impl_->descriptor.key_columns);
            if (!cmp.has_value()) {
              sort_error = std::move(cmp.error());
              return false;
            }
            return *cmp == std::weak_ordering::less;
          });
      if (sort_error.has_value()) {
        Error error = std::move(*sort_error);
        Close();
        return std::unexpected(std::move(error));
      }
      mem.scan_pos = 0U;
      auto loaded = impl_->LoadMemoryCurrent(mem.entries[mem.sorted_order[0U]].bytes);
      if (!loaded.has_value()) {
        Error error = std::move(loaded.error());
        Close();
        return std::unexpected(std::move(error));
      }
      impl_->state = EphemeralRelationState::kPositioned;
      return {};
    } catch (const std::bad_alloc&) {
      Close();
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      Close();
      return std::unexpected(Error::OutOfMemory());
    }
  }
  if (!impl_->has_btree()) {
    impl_->MarkStatementFailed();
    Error error = Internal("nonempty ephemeral relation has no B-tree");
    Close();
    return std::unexpected(std::move(error));
  }
  try {
    auto opened = impl_->OpenBtreeCursor();
    if (!opened.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(opened.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto positioned = (*opened)->First();
    if (!positioned.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(positioned.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*positioned) {
      impl_->MarkBtreeFailure();
      Error error = Corruption("nonempty ephemeral relation has no first record");
      Close();
      return std::unexpected(std::move(error));
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    impl_->state = EphemeralRelationState::kPositioned;
    return {};
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<RecordView> EphemeralRelation::current_record() const {
  if (impl_ == nullptr ||
      (impl_->state != EphemeralRelationState::kPositioned &&
       impl_->state != EphemeralRelationState::kLookupPositioned) ||
      !impl_->current_view.has_value()) {
    return std::unexpected(Misuse("ephemeral relation has no current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  return *impl_->current_view;
}

Result<bool> EphemeralRelation::Next() {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::kPositioned) {
    return std::unexpected(Misuse("ephemeral relation next requires a current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    impl_->current_view.reset();
    if (mem.scan_pos + 1U >= mem.sorted_order.size()) {
      impl_->state = EphemeralRelationState::kExhausted;
      return false;
    }
    ++mem.scan_pos;
    auto loaded = impl_->LoadMemoryCurrent(mem.entries[mem.sorted_order[mem.scan_pos]].bytes);
    if (!loaded.has_value()) {
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  }
  try {
    auto advanced = impl_->AdvancePosition();
    if (!advanced.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(advanced.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*advanced) {
      impl_->state = EphemeralRelationState::kExhausted;
      return false;
    }
    auto loaded = impl_->LoadBtreeCurrent();
    if (!loaded.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(loaded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return true;
  } catch (const std::bad_alloc&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    impl_->MarkBtreeFailure();
    Close();
    return std::unexpected(Error::OutOfMemory());
  }
}

Status EphemeralRelation::Reset() {
  if (impl_ == nullptr) {
    return std::unexpected(Misuse("cannot reset a closed ephemeral relation"));
  }
  if (impl_->descriptor.purpose == EphemeralRelationPurpose::ReusableMembership &&
      impl_->state != EphemeralRelationState::kWriting) {
    return std::unexpected(Misuse("cannot reset a sealed reusable membership relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  if (impl_->has_memory()) {
    impl_->ReleaseMemoryBackend();
  }
  if (impl_->has_btree()) {
    auto cleared = impl_->Btree().root.writer().Clear();
    if (!cleared.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(cleared.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  impl_->count = 0;
  impl_->next_sequence = 0;
  impl_->state = EphemeralRelationState::kWriting;
  return {};
}

void EphemeralRelation::Close() noexcept { impl_.reset(); }

Result<EphemeralRelation> StatementTemporaryStorage::CreateEphemeralRelation(
    const EphemeralRelationDescriptor& descriptor) {
  if (!valid()) {
    return std::unexpected(Misuse("statement temporary storage is invalid"));
  }
  return EphemeralRelation::Create(descriptor, *this);
}

}  // namespace modern_sqlite
