#include <algorithm>
#include <array>
#include <bit>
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
using ephemeral_detail::EphemeralMemoryBackend;
using ephemeral_detail::EphemeralMemoryEntry;
using ephemeral_detail::EphemeralSlab;
using ephemeral_detail::HashRecordKeyPrefix;
using ephemeral_detail::HashValueKeyPrefix;
using ephemeral_detail::IsValid;
using ephemeral_detail::TryEncodeValuesStack;
using ephemeral_detail::ValidateDescriptor;

[[nodiscard]] bool ShortBytesEqual(const std::byte* a, const void* b_void,
                                   std::size_t len) noexcept {
  const auto* b = static_cast<const std::byte*>(b_void);
  if (len == 0U) {
    return true;
  }
  if (len <= 3U) {
    return a[0] == b[0] && a[len >> 1U] == b[len >> 1U] && a[len - 1U] == b[len - 1U];
  }
  if (len <= 8U) {
    std::uint32_t a0 = 0U;
    std::uint32_t b0 = 0U;
    std::uint32_t a1 = 0U;
    std::uint32_t b1 = 0U;
    std::memcpy(&a0, a, 4U);
    std::memcpy(&b0, b, 4U);
    std::memcpy(&a1, a + (len - 4U), 4U);
    std::memcpy(&b1, b + (len - 4U), 4U);
    return ((a0 ^ b0) | (a1 ^ b1)) == 0U;
  }
  return std::memcmp(a, b, len) == 0;
}

// Returns 1 if definitely equal under BINARY collation, 0 if definitely not equal,
// -1 if fallback to RecordView::Parse + CompareIndexRecord is needed.
[[nodiscard]] int TryCompareRecordBinaryKeyFast(ByteView rec, std::span<const SqlValue> key,
                                                bool allow_const) noexcept {
  if (rec.empty()) {
    return -1;
  }
  const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
  if (hdr >= 0x80U || hdr < 1U + key.size() || hdr > rec.size()) {
    return -1;
  }
  std::size_t body = hdr;
  for (std::size_t i = 0U; i < key.size(); ++i) {
    const auto st = std::to_integer<std::uint8_t>(rec[1U + i]);
    if (st >= 0x80U || st == 10U || st == 11U) {
      return -1;
    }
    const SqlValue& v = key[i];
    switch (v.type()) {
      case SqlValueType::Null:
        if (st == 7U) {
          return -1;
        }
        if (st != 0U) {
          return 0;
        }
        break;
      case SqlValueType::Integer: {
        if (st == 7U) {
          return -1;
        }
        if (st == 8U || st == 9U) {
          if (!allow_const) {
            return -1;
          }
          if (static_cast<std::int64_t>(st - 8U) != SqlValueAccess::Integer(v)) {
            return 0;
          }
          break;
        }
        if (st >= 1U && st <= 6U) {
          const std::size_t sz = st <= 4U ? st : (st == 5U ? 6U : 8U);
          if (sz > rec.size() - body) {
            return -1;
          }
          const std::byte* const p = rec.data() + body;
          auto u = static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[0]));
          const bool neg = (u & 0x80U) != 0U;
          for (std::size_t k = 1U; k < sz; ++k) {
            u = (u << 8U) | static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[k]));
          }
          if (neg && sz < 8U) {
            u |= (~std::uint64_t{0}) << (sz * 8U);
          }
          if (std::bit_cast<std::int64_t>(u) != SqlValueAccess::Integer(v)) {
            return 0;
          }
          body += sz;
          break;
        }
        return 0;
      }
      case SqlValueType::Real:
        return -1;
      case SqlValueType::Text: {
        if (st < 13U || (st & 1U) == 0U) {
          return 0;
        }
        const std::size_t sz = static_cast<std::size_t>(st - 13U) >> 1U;
        if (sz > rec.size() - body) {
          return -1;
        }
        const std::string_view sv = SqlValueAccess::Text(v).bytes();
        if (sz != sv.size() || !ShortBytesEqual(rec.data() + body, sv.data(), sz)) {
          return 0;
        }
        body += sz;
        break;
      }
      case SqlValueType::Blob: {
        if (st < 12U || (st & 1U) != 0U) {
          return 0;
        }
        const std::size_t sz = static_cast<std::size_t>(st - 12U) >> 1U;
        if (sz > rec.size() - body) {
          return -1;
        }
        const ByteView bv = SqlValueAccess::Blob(v);
        if (sz != bv.size() || !ShortBytesEqual(rec.data() + body, bv.data(), sz)) {
          return 0;
        }
        body += sz;
        break;
      }
    }
  }
  return 1;
}

}  // namespace

void EphemeralRelation::Impl::ReleaseMemoryBackend() noexcept {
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

void EphemeralRelation::Impl::ReleaseMemoryDelta(MemoryBackend& mem, std::size_t delta) noexcept {
  const std::size_t to_release = std::min(delta, mem.accounted_bytes);
  if (to_release == 0U) {
    return;
  }
  mem.accounted_bytes -= to_release;
  if (memory_account.has_value()) {
    const auto released = Account().Release(ByteCount{to_release});
    if (!released.has_value()) {
      std::terminate();
    }
  }
}

Status EphemeralRelation::Impl::ReserveMemoryDelta(MemoryBackend& mem, std::size_t delta) {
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

Result<MutableByteView> EphemeralRelation::Impl::AllocateInSlab(MemoryBackend& mem,
                                                                std::size_t size) {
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
    if (reserved.error().code() == ErrorCode::TooLarge && slab_size > size) {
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

Status EphemeralRelation::Impl::EnsureHashTableCapacity(MemoryBackend& mem) {
  const std::size_t current_cap = mem.buckets.size();
  if (current_cap != 0U && (mem.occupied_slots + 1U) * 10U <= current_cap * 6U) {
    return {};
  }
  const std::size_t target_cap =
      current_cap == 0U ? 64U : (count * 10U <= current_cap * 3U ? current_cap : current_cap * 2U);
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

Result<EphemeralRelation::Impl::ProbeResult> EphemeralRelation::Impl::ProbeMemoryRecord(
    const MemoryBackend& mem, const RecordView& key_view, std::uint64_t hash) const {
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

Result<bool> EphemeralRelation::Impl::ContainsMemoryValues(const MemoryBackend& mem,
                                                           std::span<const SqlValue> key) const {
  if (mem.buckets.empty() || count == 0U) {
    return false;
  }
  const std::uint64_t hash = HashValueKeyPrefix(key, hash_collations);
  const std::size_t mask = mem.buckets.size() - 1U;
  std::size_t slot = static_cast<std::size_t>(hash) & mask;
  const bool allow_const = descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
  const bool single_int_key = key.size() == 1U && key[0].type() == SqlValueType::Integer;
  const bool single_bin_text_key = key.size() == 1U && key[0].type() == SqlValueType::Text &&
                                   !hash_collations.empty() &&
                                   hash_collations[0] == BuiltinHashCollation::Binary;
  const bool multi_bin_key = all_binary_key_collations && key.size() >= 2U;
  while (true) {
    const std::uint32_t entry_idx = mem.buckets[slot];
    if (entry_idx == kEmptyBucket) {
      return false;
    }
    if (entry_idx != kTombstoneBucket) {
      const MemoryEntry& entry = mem.entries[entry_idx];
      if (entry.hash == hash) {
        if (single_int_key) {
          const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, allow_const);
          if (fast.kind == FastRecordScalarKind::Integer) {
            if (fast.integer_value == SqlValueAccess::Integer(key[0])) {
              return true;
            }
            slot = (slot + 1U) & mask;
            continue;
          }
        } else if (single_bin_text_key) {
          const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, allow_const);
          if (fast.kind == FastRecordScalarKind::Text) {
            if (AsStringView(fast.bytes_value) == SqlValueAccess::Text(key[0]).bytes()) {
              return true;
            }
            slot = (slot + 1U) & mask;
            continue;
          }
        } else if (multi_bin_key) {
          const int cmp_fast = TryCompareRecordBinaryKeyFast(entry.bytes, key, allow_const);
          if (cmp_fast > 0) {
            return true;
          }
          if (cmp_fast == 0) {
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
          return true;
        }
      }
    }
    slot = (slot + 1U) & mask;
  }
}

Status EphemeralRelation::Impl::SpillMemoryToBtree() {
  auto opened = EnsureBtree();
  if (!opened.has_value()) {
    return opened;
  }
  if (memory.has_value()) {
    BtreeBackend& backend = Btree();
    const MemoryBackend& mem = Memory();
    if (mem.use_flat_rows) {
      try {
        const std::size_t cols = mem.flat_row_cols;
        if (cols >= std::numeric_limits<std::size_t>::max()) {
          MarkBtreeFailure();
          return std::unexpected(Error::OutOfMemory());
        }
        struct ClearScratch {
          std::vector<SqlValue>& scratch;
          ~ClearScratch() { scratch.clear(); }
        };
        const ClearScratch clear{.scratch = append_scratch};
        append_scratch.resize(cols + 1U);
        for (std::size_t row = 0U; row < count; ++row) {
          append_scratch[0] = SqlValue::Integer(static_cast<std::int64_t>(row) + 1);
          const SqlValue* const row_data = mem.flat_rows.data() + (row * cols);
          for (std::size_t c = 0U; c < cols; ++c) {
            SqlValueAccess::BorrowStable(append_scratch[c + 1U], row_data[c]);
          }
          auto encoded = EncodeRecord(append_scratch, descriptor.record_options);
          if (!encoded.has_value()) {
            MarkBtreeFailure();
            return std::unexpected(std::move(encoded.error()));
          }
          auto inserted = backend.root.writer().InsertIfAbsentEncoded(encoded->view());
          if (!inserted.has_value()) {
            MarkBtreeFailure();
            return std::unexpected(std::move(inserted.error()));
          }
        }
        ReleaseMemoryBackend();
        return {};
      } catch (const std::bad_alloc&) {
        MarkBtreeFailure();
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        MarkBtreeFailure();
        return std::unexpected(Error::OutOfMemory());
      }
    }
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

Result<EphemeralRelation::Impl::ProbeResult> EphemeralRelation::Impl::ProbeMemoryValues(
    const MemoryBackend& mem, std::span<const SqlValue> key, std::uint64_t hash) const {
  ProbeResult result;
  if (mem.buckets.empty()) {
    return result;
  }
  const std::size_t mask = mem.buckets.size() - 1U;
  std::size_t slot = static_cast<std::size_t>(hash) & mask;
  std::optional<std::size_t> first_tombstone;
  const bool allow_const = descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
  const bool single_int_key = key.size() == 1U && key[0].type() == SqlValueType::Integer;
  const bool single_bin_text_key = key.size() == 1U && key[0].type() == SqlValueType::Text &&
                                   !hash_collations.empty() &&
                                   hash_collations[0] == BuiltinHashCollation::Binary;
  const bool multi_bin_key = all_binary_key_collations && key.size() >= 2U;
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
        const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, allow_const);
        if (fast.kind == FastRecordScalarKind::Integer) {
          if (fast.integer_value == SqlValueAccess::Integer(key[0])) {
            result.found_entry = entry_idx;
            result.insert_slot = slot;
            return result;
          }
          slot = (slot + 1U) & mask;
          continue;
        }
      } else if (single_bin_text_key) {
        const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, allow_const);
        if (fast.kind == FastRecordScalarKind::Text) {
          if (AsStringView(fast.bytes_value) == SqlValueAccess::Text(key[0]).bytes()) {
            result.found_entry = entry_idx;
            result.insert_slot = slot;
            return result;
          }
          slot = (slot + 1U) & mask;
          continue;
        }
      } else if (multi_bin_key) {
        const int cmp_fast = TryCompareRecordBinaryKeyFast(entry.bytes, key, allow_const);
        if (cmp_fast > 0) {
          result.found_entry = entry_idx;
          result.insert_slot = slot;
          return result;
        }
        if (cmp_fast == 0) {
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

Result<EphemeralInsertResult> EphemeralRelation::Impl::InsertMemoryValues(
    std::span<const SqlValue> values, EphemeralInsertMode mode,
    std::optional<std::uint64_t> precomputed_hash) {
  if (!memory.has_value()) {
    memory.emplace();
  }
  MemoryBackend& mem = *memory;
  if (mem.entries.size() >= static_cast<std::size_t>(kTombstoneBucket)) {
    return std::unexpected(Error::TooLarge("in-memory ephemeral relation capacity exceeded"));
  }
  const std::span<const SqlValue> key = values.first(descriptor.key_field_count);
  const std::uint64_t hash =
      precomputed_hash.has_value()
          ? *precomputed_hash
          : (all_binary_key_collations ? ephemeral_detail::HashBinaryValueKeyPrefix(key)
                                       : HashValueKeyPrefix(key, hash_collations));
  auto probed = ProbeMemoryValues(mem, key, hash);
  if (!probed.has_value()) {
    return std::unexpected(std::move(probed.error()));
  }
  const bool allow_const = descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
  if (probed->found_entry.has_value() && mode == EphemeralInsertMode::KeepExisting) {
    return EphemeralInsertResult::Duplicate;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::byte, 256> stack_rec;
  ByteView preencoded{};
  if (probed->found_entry.has_value()) {
    preencoded = TryEncodeValuesStack(values, allow_const, stack_rec);
    if (!preencoded.empty()) {
      auto dst = AllocateInSlab(mem, preencoded.size());
      if (!dst.has_value()) {
        return std::unexpected(std::move(dst.error()));
      }
      std::memcpy(dst->data(), preencoded.data(), preencoded.size());
      mem.entries[*probed->found_entry].bytes = ByteView{*dst}.first(preencoded.size());
      return EphemeralInsertResult::Replaced;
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
    return EphemeralInsertResult::Replaced;
  }
  if (preencoded.empty()) {
    preencoded = TryEncodeValuesStack(values, allow_const, stack_rec);
  }
  std::size_t rec_size = preencoded.size();
  if (preencoded.empty()) {
    auto encoded_size = EncodedRecordSize(values, descriptor.record_options);
    if (!encoded_size.has_value()) {
      return std::unexpected(std::move(encoded_size.error()));
    }
    rec_size = encoded_size->value();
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
  auto dst = AllocateInSlab(mem, rec_size);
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
  ByteView written_view{};
  if (!preencoded.empty()) {
    std::memcpy(dst->data(), preencoded.data(), preencoded.size());
    written_view = ByteView{*dst}.first(preencoded.size());
  } else {
    auto written = EncodeRecordInto(values, *dst, descriptor.record_options);
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    written_view = ByteView{*dst}.first(written->value());
  }
  const auto new_idx = static_cast<std::uint32_t>(mem.entries.size());
  mem.entries.push_back(MemoryEntry{.bytes = written_view, .hash = hash, .live = true});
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
  return EphemeralInsertResult::Inserted;
}

Result<EphemeralInsertResult> EphemeralRelation::Impl::InsertMemory(ByteView record,
                                                                    const RecordView& view,
                                                                    EphemeralInsertMode mode) {
  if (!memory.has_value()) {
    memory.emplace();
  }
  MemoryBackend& mem = *memory;
  if (mem.entries.size() >= static_cast<std::size_t>(kTombstoneBucket)) {
    return std::unexpected(Error::TooLarge("in-memory ephemeral relation capacity exceeded"));
  }
  const std::uint64_t hash = HashRecordKeyPrefix(view, hash_collations);
  auto probed = ProbeMemoryRecord(mem, view, hash);
  if (!probed.has_value()) {
    return std::unexpected(std::move(probed.error()));
  }
  if (probed->found_entry.has_value()) {
    if (mode == EphemeralInsertMode::KeepExisting) {
      return EphemeralInsertResult::Duplicate;
    }
    auto dst = AllocateInSlab(mem, record.size());
    if (!dst.has_value()) {
      return std::unexpected(std::move(dst.error()));
    }
    if (!record.empty()) {
      std::memcpy(dst->data(), record.data(), record.size());
    }
    mem.entries[*probed->found_entry].bytes = ByteView{*dst};
    return EphemeralInsertResult::Replaced;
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
  return EphemeralInsertResult::Inserted;
}

Status EphemeralRelation::Impl::EnsureBtree() {
  if (btree.has_value()) {
    return {};
  }
  const std::size_t extra_fields =
      (descriptor.purpose == EphemeralRelationPurpose::Membership ||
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

void EphemeralRelation::Impl::ClearBtreeCurrent() noexcept {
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

void EphemeralRelation::Impl::ClearPosition() noexcept {
  ClearBtreeCurrent();
  if (btree.has_value()) {
    btree->cursor.reset();
  }
  if (memory.has_value()) {
    memory->lookup_cursor = kEmptyBucket;
  }
}

Result<EphemeralInsertResult> EphemeralRelation::Impl::InsertBtree(ByteView record,
                                                                   EphemeralInsertMode mode) {
  BtreeBackend& backend = Btree();
  if (count != std::numeric_limits<std::size_t>::max()) {
    auto inserted = mode == EphemeralInsertMode::KeepExisting
                        ? backend.root.writer().InsertIfAbsentEncoded(record)
                        : backend.root.writer().InsertOrReplaceEncoded(record);
    if (!inserted.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(inserted.error()));
    }
    if (*inserted) {
      ++count;
      return EphemeralInsertResult::Inserted;
    }
    return mode == EphemeralInsertMode::KeepExisting ? EphemeralInsertResult::Duplicate
                                                     : EphemeralInsertResult::Replaced;
  }
  auto contained = backend.root.writer().ContainsEncoded(record);
  if (!contained.has_value()) {
    MarkBtreeFailure();
    return std::unexpected(std::move(contained.error()));
  }
  if (*contained) {
    if (mode == EphemeralInsertMode::KeepExisting) {
      return EphemeralInsertResult::Duplicate;
    }
    auto replaced = backend.root.writer().ReplaceEncoded(record);
    if (!replaced.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(replaced.error()));
    }
    return EphemeralInsertResult::Replaced;
  }
  return std::unexpected(Error::TooLarge("ephemeral relation record count is exhausted"));
}

std::string_view EphemeralRelationStateName(EphemeralRelationState state) noexcept {
  switch (state) {
    case EphemeralRelationState::Writing:
      return "writing";
    case EphemeralRelationState::Positioned:
      return "positioned";
    case EphemeralRelationState::Exhausted:
      return "exhausted";
    case EphemeralRelationState::Closed:
      return "closed";
    case EphemeralRelationState::LookupReady:
      return "lookup-ready";
    case EphemeralRelationState::LookupPositioned:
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
      if (descriptor.purpose == EphemeralRelationPurpose::Materialized ||
          (descriptor.purpose == EphemeralRelationPurpose::Queue &&
           descriptor.key_field_count == 1U && descriptor.key_columns.size() == 1U &&
           descriptor.key_columns[0].direction() == IndexSortDirection::Ascending)) {
        impl->memory_eligible = true;
      } else if (descriptor.purpose == EphemeralRelationPurpose::Membership ||
                 descriptor.purpose == EphemeralRelationPurpose::ReusableMembership ||
                 descriptor.purpose == EphemeralRelationPurpose::Lookup ||
                 descriptor.purpose == EphemeralRelationPurpose::OrderedLookup) {
        bool all_builtin = true;
        bool all_binary = !descriptor.key_columns.empty();
        impl->hash_collations.reserve(descriptor.key_columns.size());
        for (const IndexColumnOrder& column : descriptor.key_columns) {
          const auto kind = ClassifyHashCollation(column.collation());
          if (!kind.has_value()) {
            all_builtin = false;
            all_binary = false;
            impl->hash_collations.clear();
            break;
          }
          if (*kind != BuiltinHashCollation::Binary) {
            all_binary = false;
          }
          impl->hash_collations.push_back(*kind);
        }
        impl->memory_eligible = all_builtin;
        impl->all_binary_key_collations = all_builtin && all_binary;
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
  return impl_ == nullptr ? EphemeralRelationState::Closed : impl_->state;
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
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue) {
    return std::unexpected(
        Error::Misuse("ephemeral relation insertion requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (!IsValid(mode)) {
    return std::unexpected(Error::Misuse("ephemeral relation insertion mode is invalid"));
  }
  if (impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup &&
      mode != EphemeralInsertMode::KeepExisting) {
    return std::unexpected(
        Error::Misuse("ordered lookup relation only supports keep-existing inserts"));
  }
  auto view = RecordView::Parse(record, impl_->descriptor.record_options);
  if (!view.has_value()) {
    Error error = std::move(view.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (view->field_count() != impl_->descriptor.field_count) {
    Error error =
        Error::Misuse("ephemeral relation record field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }

  if (impl_->memory_eligible && !impl_->has_btree()) {
    auto inserted = impl_->InsertMemory(record, *view, mode);
    if (inserted.has_value()) {
      return *inserted;
    }
    if (inserted.error().code() != ErrorCode::TooLarge) {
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
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue) {
    return std::unexpected(
        Error::Misuse("ephemeral relation insertion requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (!IsValid(mode)) {
    return std::unexpected(Error::Misuse("ephemeral relation insertion mode is invalid"));
  }
  if (impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup &&
      mode != EphemeralInsertMode::KeepExisting) {
    return std::unexpected(
        Error::Misuse("ordered lookup relation only supports keep-existing inserts"));
  }
  if (values.size() != impl_->descriptor.field_count) {
    Error error =
        Error::Misuse("ephemeral relation record field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }

  if (impl_->memory_eligible && !impl_->has_btree()) {
    std::optional<std::uint64_t> precomputed_hash;
    if (mode == EphemeralInsertMode::KeepExisting && impl_->all_binary_key_collations &&
        impl_->memory.has_value() && !impl_->memory->buckets.empty()) {
      const auto& mem = *impl_->memory;
      const std::span<const SqlValue> key = values.first(impl_->descriptor.key_field_count);
      const std::uint64_t hash = ephemeral_detail::HashBinaryValueKeyPrefix(key);
      precomputed_hash = hash;
      const std::size_t mask = mem.buckets.size() - 1U;
      std::size_t slot = static_cast<std::size_t>(hash) & mask;
      const bool allow_const =
          impl_->descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
      const bool single_int = key.size() == 1U && key[0].type() == SqlValueType::Integer;
      const bool single_text = key.size() == 1U && key[0].type() == SqlValueType::Text;
      while (true) {
        const std::uint32_t entry_idx = mem.buckets[slot];
        if (entry_idx == Impl::kEmptyBucket) {
          break;
        }
        if (entry_idx != Impl::kTombstoneBucket) {
          const auto& entry = mem.entries[entry_idx];
          if (entry.hash == hash) {
            if (single_int) {
              const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, allow_const);
              if (fast.kind == FastRecordScalarKind::Integer &&
                  fast.integer_value == SqlValueAccess::Integer(key[0])) {
                return EphemeralInsertResult::Duplicate;
              }
            } else if (single_text) {
              const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, allow_const);
              if (fast.kind == FastRecordScalarKind::Text &&
                  AsStringView(fast.bytes_value) == SqlValueAccess::Text(key[0]).bytes()) {
                return EphemeralInsertResult::Duplicate;
              }
            } else if (key.size() >= 2U &&
                       TryCompareRecordBinaryKeyFast(entry.bytes, key, allow_const) > 0) {
              return EphemeralInsertResult::Duplicate;
            }
          }
        }
        slot = (slot + 1U) & mask;
      }
    }
    auto inserted = impl_->InsertMemoryValues(values, mode, precomputed_hash);
    if (inserted.has_value()) {
      return *inserted;
    }
    if (inserted.error().code() != ErrorCode::TooLarge) {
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
  if (mode == EphemeralInsertMode::KeepExisting &&
      impl_->descriptor.record_options.schema_format == DatabaseSchemaFormat::Four &&
      impl_->count != std::numeric_limits<std::size_t>::max() &&
      values.size() == impl_->descriptor.key_field_count &&
      !std::ranges::any_of(
          values, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; })) {
    const auto fst =
        impl_->Btree().root.writer().TryInsertFast(values, impl_->descriptor.key_field_count);
    if (fst == IndexBtreeWriter::FastMutationStatus::Done) {
      ++impl_->count;
      return EphemeralInsertResult::Inserted;
    }
    if (fst == IndexBtreeWriter::FastMutationStatus::Duplicate) {
      return EphemeralInsertResult::Duplicate;
    }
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

Result<bool> EphemeralRelation::Contains(ByteView key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup) {
    return std::unexpected(
        Error::Misuse("ephemeral relation membership requires the writing state"));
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
    Error error = Error::Misuse("ephemeral relation key field count does not match the descriptor");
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

Result<bool> EphemeralRelation::ContainsValues(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup) {
    return std::unexpected(
        Error::Misuse("ephemeral relation membership requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (key.size() != impl_->descriptor.key_field_count) {
    Error error = Error::Misuse("ephemeral relation key field count does not match the descriptor");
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
  if (!impl_->has_btree()) {
    return false;
  }
  const bool allow_const =
      impl_->descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
  std::array<std::byte, 256> stack_buf{};
  const ByteView encoded_stack = TryEncodeValuesStack(key, allow_const, stack_buf);
  if (!encoded_stack.empty()) {
    auto contained = impl_->Btree().root.writer().ContainsEncoded(encoded_stack);
    if (!contained.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(contained.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return *contained;
  }
  auto encoded = EncodeRecord(key, impl_->descriptor.record_options);
  if (!encoded.has_value()) {
    Error error = std::move(encoded.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto contained = impl_->Btree().root.writer().ContainsEncoded(encoded->view());
  if (!contained.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(contained.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return *contained;
}

Result<bool> EphemeralRelation::Contains(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::LookupReady ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::ReusableMembership) {
    return std::unexpected(
        Error::Misuse("borrowed membership requires a sealed reusable relation"));
  }
  if (key.size() != impl_->descriptor.key_field_count) {
    return std::unexpected(Error::Misuse("ephemeral membership key has an invalid width"));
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
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::LookupReady ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::ReusableMembership ||
      !impl_->descriptor.track_nulls) {
    return std::unexpected(
        Error::Misuse("null presence requires a tracked sealed membership relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  return impl_->has_null_key;
}

Result<bool> EphemeralRelation::Erase(ByteView key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup) {
    return std::unexpected(Error::Misuse("ephemeral relation erase requires the writing state"));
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
    Error error = Error::Misuse("ephemeral relation key field count does not match the descriptor");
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
      Error error = Error::Internal("ephemeral relation record count underflowed");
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
      Error error = Error::Internal("ephemeral relation record count underflowed");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
  }
  return *erased;
}

Result<bool> EphemeralRelation::EraseValues(std::span<const SqlValue> key) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup) {
    return std::unexpected(Error::Misuse("ephemeral relation erase requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (key.size() != impl_->descriptor.key_field_count) {
    Error error = Error::Misuse("ephemeral relation key field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    if (mem.buckets.empty() || impl_->count == 0U) {
      return false;
    }
    const std::uint64_t hash = HashValueKeyPrefix(key, impl_->hash_collations);
    auto probed = impl_->ProbeMemoryValues(mem, key, hash);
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
      Error error = Error::Internal("ephemeral relation record count underflowed");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
    return true;
  }
  if (!impl_->has_btree()) {
    return false;
  }
  const bool allow_const =
      impl_->descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
  std::array<std::byte, 256> stack_buf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  const ByteView encoded_stack = TryEncodeValuesStack(key, allow_const, stack_buf);
  Result<bool> erased = false;
  if (!encoded_stack.empty()) {
    erased = impl_->Btree().root.writer().DeleteEncoded(encoded_stack);
  } else {
    auto encoded = EncodeRecord(key, impl_->descriptor.record_options);
    if (!encoded.has_value()) {
      Error error = std::move(encoded.error());
      Close();
      return std::unexpected(std::move(error));
    }
    erased = impl_->Btree().root.writer().DeleteEncoded(encoded->view());
  }
  if (!erased.has_value()) {
    impl_->MarkBtreeFailure();
    Error error = std::move(erased.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (*erased) {
    if (impl_->count == 0U) {
      impl_->MarkBtreeFailure();
      Error error = Error::Internal("ephemeral relation record count underflowed");
      Close();
      return std::unexpected(std::move(error));
    }
    --impl_->count;
  }
  return *erased;
}

Status EphemeralRelation::Reset() {
  if (impl_ == nullptr) {
    return std::unexpected(Error::Misuse("cannot reset a closed ephemeral relation"));
  }
  if (impl_->descriptor.purpose == EphemeralRelationPurpose::ReusableMembership &&
      impl_->state != EphemeralRelationState::Writing) {
    return std::unexpected(Error::Misuse("cannot reset a sealed reusable membership relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    if (mem.use_flat_rows && mem.flat_rows.capacity() <= 512U) {
      mem.flat_rows.clear();
      mem.flat_record_scratch = ByteBuffer{};
      mem.scan_pos = 0U;
      if (mem.flat_payload_bytes != 0U) {
        impl_->ReleaseMemoryDelta(mem, mem.flat_payload_bytes);
        mem.flat_payload_bytes = 0U;
      }
    } else if ((impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized ||
                impl_->descriptor.purpose == EphemeralRelationPurpose::Queue) &&
               !mem.use_flat_rows && mem.buckets.empty() && mem.lookup_heads.empty() &&
               mem.slabs.size() == 1U && mem.slabs[0].bytes.size().value() <= 4096U &&
               mem.entries.capacity() <= 128U) {
      mem.entries.clear();
      mem.sorted_order.clear();
      mem.slabs[0].used = 0U;
      mem.scan_pos = 0U;
      mem.queue_head = 0U;
      mem.occupied_slots = 0U;
    } else {
      impl_->ReleaseMemoryBackend();
    }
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
  impl_->state = EphemeralRelationState::Writing;
  return {};
}

void EphemeralRelation::Close() noexcept { impl_.reset(); }

Result<EphemeralRelation> StatementTemporaryStorage::CreateEphemeralRelation(
    const EphemeralRelationDescriptor& descriptor) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("statement temporary storage is invalid"));
  }
  return EphemeralRelation::Create(descriptor, *this);
}

}  // namespace modern_sqlite
