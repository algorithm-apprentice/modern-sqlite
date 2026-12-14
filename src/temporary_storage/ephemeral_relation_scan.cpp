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

Status EphemeralRelation::Impl::LoadMemoryCurrent(ByteView bytes) {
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

Result<bool> EphemeralRelation::Impl::EnsureMemoryLookupIndex(MemoryBackend& mem,
                                                              std::size_t prefix_width) {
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
      if (reserved.error().code() == ErrorCode::TooLarge) {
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

Result<bool> EphemeralRelation::Impl::MatchMemoryLookupPrefix(ByteView entry_bytes,
                                                              std::span<const SqlValue> key) const {
  if (key.size() == 1U) {
    if (key[0].type() == SqlValueType::Integer) {
      const FastRecordScalar fast = TryReadInlineRecordField(entry_bytes, 0U, true);
      if (fast.kind == FastRecordScalarKind::Integer) {
        return fast.integer_value == SqlValueAccess::Integer(key[0]);
      }
    } else if (key[0].type() == SqlValueType::Text && !hash_collations.empty() &&
               hash_collations[0] == BuiltinHashCollation::Binary) {
      const FastRecordScalar fast = TryReadInlineRecordField(entry_bytes, 0U, true);
      if (fast.kind == FastRecordScalarKind::Text) {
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

Result<void> EphemeralRelation::Impl::LoadBtreeCurrent() {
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
      reserved.error().code() == ErrorCode::TooLarge) {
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

Result<IndexBtreeCursor*> EphemeralRelation::Impl::OpenBtreeCursor() {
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

Result<bool> EphemeralRelation::Impl::AdvancePosition() {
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

Result<std::weak_ordering> EphemeralRelation::Impl::CompareCurrentPrefix(
    std::span<const SqlValue> key) {
  BtreeBackend& backend = Btree();
  if (!backend.cursor.has_value()) {
    return std::unexpected(Internal("ephemeral relation B-tree cursor is unavailable"));
  }
  return backend.cursor->CompareCurrent(key);
}

Result<bool> EphemeralRelation::Impl::SeekBtreeKey(std::span<const SqlValue> key) {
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
  auto positioned = (*opened)->Seek(key, BtreeSeekMode::GreaterOrEqual);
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

Status EphemeralRelation::Impl::LoadNullPresence() {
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

Status EphemeralRelation::SealForLookup() {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Membership ||
      impl_->descriptor.purpose == EphemeralRelationPurpose::Queue) {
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
    if (impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup && impl_->count > 0U) {
      try {
        Impl::MemoryBackend& mem = impl_->Memory();
        if (!mem.buckets.empty()) {
          const std::size_t bucket_bytes = mem.buckets.size() * sizeof(std::uint32_t);
          std::vector<std::uint32_t>{}.swap(mem.buckets);
          mem.occupied_slots = 0U;
          impl_->ReleaseMemoryDelta(mem, bucket_bytes);
        }
        const std::size_t n = mem.entries.size();
        const bool allow_const =
            impl_->descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
        const bool asc_null_first =
            !impl_->descriptor.key_columns.empty() &&
            impl_->descriptor.key_columns[0].direction() == IndexSortDirection::Ascending &&
            impl_->descriptor.key_columns[0].null_placement() == IndexNullPlacement::First;
        bool all_int64 = asc_null_first;
        if (all_int64) {
          const std::size_t needed = n * sizeof(std::pair<std::int64_t, std::uint32_t>);
          auto res = impl_->ReserveMemoryDelta(mem, needed);
          if (!res.has_value()) {
            if (res.error().code() == ErrorCode::TooLarge) {
              auto spilled = impl_->SpillMemoryToBtree();
              if (!spilled.has_value()) {
                Error error = std::move(spilled.error());
                Close();
                return std::unexpected(std::move(error));
              }
              impl_->state = EphemeralRelationState::LookupReady;
              return {};
            }
            Error error = std::move(res.error());
            Close();
            return std::unexpected(std::move(error));
          }
          mem.int64_sorted_keys.clear();
          mem.int64_sorted_keys.reserve(n);
          for (std::size_t i = 0U; i < n; ++i) {
            if (!mem.entries[i].live) {
              continue;
            }
            const FastRecordScalar col0 =
                TryReadInlineRecordField(mem.entries[i].bytes, 0U, allow_const);
            if (col0.kind != FastRecordScalarKind::Integer) {
              all_int64 = false;
              std::vector<std::pair<std::int64_t, std::uint32_t>>{}.swap(mem.int64_sorted_keys);
              impl_->ReleaseMemoryDelta(mem, needed);
              break;
            }
            mem.int64_sorted_keys.emplace_back(col0.integer_value, static_cast<std::uint32_t>(i));
          }
          if (all_int64) {
            std::ranges::sort(mem.int64_sorted_keys, [](const auto& a, const auto& b) noexcept {
              return a.first != b.first ? (a.first < b.first) : (a.second < b.second);
            });
          }
        }
        if (!all_int64) {
          const std::size_t needed = n * sizeof(std::uint32_t);
          auto res = impl_->ReserveMemoryDelta(mem, needed);
          if (!res.has_value()) {
            if (res.error().code() == ErrorCode::TooLarge) {
              auto spilled = impl_->SpillMemoryToBtree();
              if (!spilled.has_value()) {
                Error error = std::move(spilled.error());
                Close();
                return std::unexpected(std::move(error));
              }
              impl_->state = EphemeralRelationState::LookupReady;
              return {};
            }
            Error error = std::move(res.error());
            Close();
            return std::unexpected(std::move(error));
          }
          mem.sorted_order.clear();
          mem.sorted_order.reserve(n);
          for (std::size_t i = 0U; i < n; ++i) {
            if (mem.entries[i].live) {
              mem.sorted_order.push_back(static_cast<std::uint32_t>(i));
            }
          }
          std::optional<Error> sort_error;
          std::ranges::sort(mem.sorted_order, [&](std::uint32_t a, std::uint32_t b) {
            if (sort_error.has_value()) {
              return a < b;
            }
            auto ra = RecordView::Parse(mem.entries[a].bytes, impl_->descriptor.record_options);
            auto rb = RecordView::Parse(mem.entries[b].bytes, impl_->descriptor.record_options);
            if (!ra.has_value()) {
              sort_error = std::move(ra.error());
              return a < b;
            }
            if (!rb.has_value()) {
              sort_error = std::move(rb.error());
              return a < b;
            }
            auto cmp = CompareRecordPrefixes(*ra, *rb, impl_->descriptor.key_columns);
            if (!cmp.has_value()) {
              sort_error = std::move(cmp.error());
              return a < b;
            }
            if (*cmp != std::weak_ordering::equivalent) {
              return *cmp == std::weak_ordering::less;
            }
            return a < b;
          });
          if (sort_error.has_value()) {
            Error error = std::move(*sort_error);
            Close();
            return std::unexpected(std::move(error));
          }
        }
      } catch (const std::bad_alloc&) {
        Close();
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        Close();
        return std::unexpected(Error::OutOfMemory());
      }
    } else if (impl_->descriptor.track_nulls && impl_->count > 0U) {
      const std::array<SqlValue, 1> null_key{SqlValue{}};
      auto found_null = impl_->ContainsMemoryValues(impl_->Memory(), null_key);
      if (!found_null.has_value()) {
        Error error = std::move(found_null.error());
        Close();
        return std::unexpected(std::move(error));
      }
      impl_->has_null_key = *found_null;
    }
    impl_->state = EphemeralRelationState::LookupReady;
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
    impl_->state = EphemeralRelationState::LookupReady;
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
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Lookup ||
      (impl_->state != EphemeralRelationState::LookupReady &&
       impl_->state != EphemeralRelationState::LookupPositioned)) {
    return std::unexpected(Misuse("ephemeral prefix seek requires a sealed lookup relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearPosition();
  impl_->state = EphemeralRelationState::LookupReady;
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
            impl_->state = EphemeralRelationState::LookupPositioned;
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
    impl_->state = EphemeralRelationState::LookupPositioned;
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
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Lookup ||
      impl_->state != EphemeralRelationState::LookupPositioned) {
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
    impl_->state = EphemeralRelationState::LookupReady;
    return std::unexpected(Misuse("ephemeral prefix key has an invalid width"));
  }
  try {
    if (impl_->has_memory()) {
      Impl::MemoryBackend& mem = impl_->Memory();
      impl_->current_view.reset();
      if (mem.lookup_cursor == Impl::kEmptyBucket || mem.lookup_prefix_width != key.size()) {
        impl_->ClearPosition();
        impl_->state = EphemeralRelationState::LookupReady;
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
      impl_->state = EphemeralRelationState::LookupReady;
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
      impl_->state = EphemeralRelationState::LookupReady;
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
      impl_->state = EphemeralRelationState::LookupReady;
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
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized ||
      (impl_->state != EphemeralRelationState::LookupReady &&
       impl_->state != EphemeralRelationState::LookupPositioned)) {
    return std::unexpected(Misuse("materialized scan requires a sealed materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearBtreeCurrent();
  impl_->state = EphemeralRelationState::LookupReady;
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
    impl_->state = EphemeralRelationState::LookupPositioned;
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
    impl_->state = EphemeralRelationState::LookupPositioned;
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
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized ||
      (impl_->state != EphemeralRelationState::LookupReady &&
       impl_->state != EphemeralRelationState::LookupPositioned)) {
    return std::unexpected(Misuse("materialized scan requires a sealed materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearBtreeCurrent();
  impl_->state = EphemeralRelationState::LookupReady;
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
    impl_->state = EphemeralRelationState::LookupPositioned;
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
    impl_->state = EphemeralRelationState::LookupPositioned;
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
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized ||
      impl_->state != EphemeralRelationState::LookupPositioned) {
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
      impl_->state = EphemeralRelationState::LookupReady;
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
      impl_->state = EphemeralRelationState::LookupReady;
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
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized ||
      impl_->state != EphemeralRelationState::LookupPositioned) {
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
      impl_->state = EphemeralRelationState::LookupReady;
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
      impl_->state = EphemeralRelationState::LookupReady;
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

bool EphemeralRelation::TryFirstMaterializedInMemory(bool& has_row_out,
                                                     ByteView& bytes_out) noexcept {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized ||
      (impl_->state != EphemeralRelationState::LookupReady &&
       impl_->state != EphemeralRelationState::LookupPositioned) ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state) ||
      !impl_->has_memory()) {
    return false;
  }
  impl_->current_view.reset();
  if (impl_->count == 0U) {
    impl_->state = EphemeralRelationState::LookupReady;
    has_row_out = false;
    bytes_out = {};
    return true;
  }
  Impl::MemoryBackend& mem = impl_->Memory();
  if (mem.entries.empty()) {
    return false;
  }
  mem.scan_pos = 0U;
  impl_->state = EphemeralRelationState::LookupPositioned;
  has_row_out = true;
  bytes_out = mem.entries[0U].bytes;
  return true;
}

bool EphemeralRelation::TryAdvanceMaterializedInMemory(bool& has_row_out,
                                                       ByteView& bytes_out) noexcept {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized ||
      impl_->state != EphemeralRelationState::LookupPositioned ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state) ||
      !impl_->has_memory()) {
    return false;
  }
  impl_->current_view.reset();
  Impl::MemoryBackend& mem = impl_->Memory();
  if (mem.scan_pos + 1U >= mem.entries.size()) {
    impl_->state = EphemeralRelationState::LookupReady;
    has_row_out = false;
    bytes_out = {};
    return true;
  }
  ++mem.scan_pos;
  has_row_out = true;
  bytes_out = mem.entries[mem.scan_pos].bytes;
  return true;
}

bool EphemeralRelation::TryBorrowCurrentBytes(ByteView& bytes_out) const noexcept {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::LookupPositioned ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state) ||
      !impl_->has_memory()) {
    return false;
  }
  const Impl::MemoryBackend& mem = impl_->Memory();
  if (impl_->descriptor.purpose == EphemeralRelationPurpose::Materialized) {
    if (mem.scan_pos >= mem.entries.size()) {
      return false;
    }
    bytes_out = mem.entries[mem.scan_pos].bytes;
    return true;
  }
  if (impl_->descriptor.purpose == EphemeralRelationPurpose::OrderedLookup) {
    if (!mem.int64_sorted_keys.empty()) {
      if (mem.scan_pos >= mem.int64_sorted_keys.size()) {
        return false;
      }
      bytes_out = mem.entries[mem.int64_sorted_keys[mem.scan_pos].second].bytes;
      return true;
    }
    if (mem.scan_pos >= mem.sorted_order.size()) {
      return false;
    }
    bytes_out = mem.entries[mem.sorted_order[mem.scan_pos]].bytes;
    return true;
  }
  return false;
}

bool EphemeralRelation::TrySeekOrderedInt64InMemory(std::int64_t key, bool exclusive,
                                                    bool& found_out, ByteView& bytes_out) noexcept {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::OrderedLookup ||
      (impl_->state != EphemeralRelationState::LookupReady &&
       impl_->state != EphemeralRelationState::LookupPositioned) ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state) ||
      !impl_->has_memory()) {
    return false;
  }
  Impl::MemoryBackend& mem = impl_->Memory();
  if (impl_->count == 0U) {
    impl_->current_view.reset();
    impl_->state = EphemeralRelationState::LookupReady;
    found_out = false;
    bytes_out = {};
    return true;
  }
  if (mem.int64_sorted_keys.empty()) {
    return false;
  }
  impl_->current_view.reset();
  const auto& keys = mem.int64_sorted_keys;
  std::size_t lo = 0U;
  std::size_t hi = keys.size();
  while (lo < hi) {
    const std::size_t mid = lo + ((hi - lo) >> 1U);
    const std::int64_t mk = keys[mid].first;
    if (exclusive ? (mk <= key) : (mk < key)) {
      lo = mid + 1U;
    } else {
      hi = mid;
    }
  }
  if (lo >= keys.size()) {
    impl_->state = EphemeralRelationState::LookupReady;
    found_out = false;
    bytes_out = {};
    return true;
  }
  mem.scan_pos = lo;
  impl_->state = EphemeralRelationState::LookupPositioned;
  found_out = true;
  bytes_out = mem.entries[keys[lo].second].bytes;
  return true;
}

bool EphemeralRelation::TryAdvanceOrderedInMemory(bool& has_row_out, ByteView& bytes_out) noexcept {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::OrderedLookup ||
      impl_->state != EphemeralRelationState::LookupPositioned ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state) ||
      !impl_->has_memory()) {
    return false;
  }
  impl_->current_view.reset();
  Impl::MemoryBackend& mem = impl_->Memory();
  if (!mem.int64_sorted_keys.empty()) {
    if (mem.scan_pos + 1U >= mem.int64_sorted_keys.size()) {
      impl_->state = EphemeralRelationState::LookupReady;
      has_row_out = false;
      bytes_out = {};
      return true;
    }
    ++mem.scan_pos;
    has_row_out = true;
    bytes_out = mem.entries[mem.int64_sorted_keys[mem.scan_pos].second].bytes;
    return true;
  }
  if (mem.scan_pos + 1U >= mem.sorted_order.size()) {
    impl_->state = EphemeralRelationState::LookupReady;
    has_row_out = false;
    bytes_out = {};
    return true;
  }
  ++mem.scan_pos;
  has_row_out = true;
  bytes_out = mem.entries[mem.sorted_order[mem.scan_pos]].bytes;
  return true;
}

Result<bool> EphemeralRelation::SeekOrdered(std::span<const SqlValue> key, BtreeSeekMode mode) {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::OrderedLookup ||
      (impl_->state != EphemeralRelationState::LookupReady &&
       impl_->state != EphemeralRelationState::LookupPositioned)) {
    return std::unexpected(Misuse("ephemeral ordered seek requires a sealed ordered lookup"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (key.size() != 1U) {
    return std::unexpected(Misuse("ephemeral ordered seek key must have width 1"));
  }
  impl_->ClearBtreeCurrent();
  impl_->current_view.reset();
  impl_->state = EphemeralRelationState::LookupReady;
  if (impl_->count == 0U) {
    return false;
  }
  if (impl_->has_memory()) {
    Impl::MemoryBackend& mem = impl_->Memory();
    const std::size_t n =
        !mem.int64_sorted_keys.empty() ? mem.int64_sorted_keys.size() : mem.sorted_order.size();
    const auto cmp_at = [&](std::size_t pos) -> Result<std::weak_ordering> {
      const std::uint32_t idx = !mem.int64_sorted_keys.empty() ? mem.int64_sorted_keys[pos].second
                                                               : mem.sorted_order[pos];
      auto parsed = RecordView::Parse(mem.entries[idx].bytes, impl_->descriptor.record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      auto cmp = CompareIndexRecord(*parsed, key, impl_->descriptor.key_columns);
      if (!cmp.has_value()) {
        return std::unexpected(std::move(cmp.error()));
      }
      return cmp->ordering;
    };
    std::size_t lo = 0U;
    std::size_t hi = n;
    const bool find_upper = (mode == BtreeSeekMode::Greater || mode == BtreeSeekMode::LessOrEqual);
    while (lo < hi) {
      const std::size_t mid = lo + ((hi - lo) >> 1U);
      auto c = cmp_at(mid);
      if (!c.has_value()) {
        Error error = std::move(c.error());
        Close();
        return std::unexpected(std::move(error));
      }
      const bool go_right =
          find_upper ? (*c != std::weak_ordering::greater) : (*c == std::weak_ordering::less);
      if (go_right) {
        lo = mid + 1U;
      } else {
        hi = mid;
      }
    }
    std::size_t match_pos = n;
    if (mode == BtreeSeekMode::GreaterOrEqual || mode == BtreeSeekMode::Greater) {
      match_pos = lo;
    } else if (mode == BtreeSeekMode::Equal) {
      if (lo < n) {
        auto c = cmp_at(lo);
        if (!c.has_value()) {
          Error error = std::move(c.error());
          Close();
          return std::unexpected(std::move(error));
        }
        if (*c == std::weak_ordering::equivalent) {
          match_pos = lo;
        }
      }
    } else {
      // Less / LessOrEqual: one step before lo.
      if (lo > 0U) {
        match_pos = lo - 1U;
      }
    }
    if (match_pos >= n) {
      return false;
    }
    mem.scan_pos = match_pos;
    impl_->state = EphemeralRelationState::LookupPositioned;
    return true;
  }
  if (!impl_->has_btree()) {
    return false;
  }
  try {
    auto opened = impl_->OpenBtreeCursor();
    if (!opened.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(opened.error());
      Close();
      return std::unexpected(std::move(error));
    }
    auto found = (*opened)->Seek(key, mode);
    if (!found.has_value()) {
      impl_->MarkBtreeFailure();
      Error error = std::move(found.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*found) {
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
    impl_->state = EphemeralRelationState::LookupPositioned;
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

Result<std::weak_ordering> EphemeralRelation::CompareCurrentOrdered(
    std::span<const SqlValue> key) const {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::OrderedLookup ||
      impl_->state != EphemeralRelationState::LookupPositioned) {
    return std::unexpected(
        Misuse("ephemeral ordered compare requires a positioned ordered lookup"));
  }
  if (key.size() != 1U) {
    return std::unexpected(Misuse("ephemeral ordered compare key must have width 1"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  auto rec = current_record();
  if (!rec.has_value()) {
    return std::unexpected(std::move(rec.error()));
  }
  auto cmp = CompareIndexRecord(*rec, key, impl_->descriptor.key_columns);
  if (!cmp.has_value()) {
    return std::unexpected(std::move(cmp.error()));
  }
  return cmp->ordering;
}

Result<bool> EphemeralRelation::AdvanceOrdered() {
  if (impl_ == nullptr || impl_->descriptor.purpose != EphemeralRelationPurpose::OrderedLookup ||
      impl_->state != EphemeralRelationState::LookupPositioned) {
    return std::unexpected(
        Misuse("ephemeral ordered advance requires a positioned ordered lookup"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->has_memory()) {
    bool has_row = false;
    ByteView bytes{};
    if (TryAdvanceOrderedInMemory(has_row, bytes)) {
      return has_row;
    }
    return false;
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
      impl_->state = EphemeralRelationState::LookupReady;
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
  if (impl_->state == EphemeralRelationState::LookupPositioned) {
    impl_->state = EphemeralRelationState::LookupReady;
  } else if (impl_->state == EphemeralRelationState::Positioned) {
    impl_->state = EphemeralRelationState::Exhausted;
  }
  return {};
}

Status EphemeralRelation::Rewind() {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::Membership) {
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
    impl_->state = EphemeralRelationState::Exhausted;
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
      impl_->state = EphemeralRelationState::Positioned;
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
    impl_->state = EphemeralRelationState::Positioned;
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
  if (impl_ == nullptr || (impl_->state != EphemeralRelationState::Positioned &&
                           impl_->state != EphemeralRelationState::LookupPositioned)) {
    return std::unexpected(Misuse("ephemeral relation has no current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  if (impl_->current_view.has_value()) {
    return *impl_->current_view;
  }
  if (impl_->state == EphemeralRelationState::LookupPositioned && impl_->has_memory()) {
    ByteView borrowed{};
    if (TryBorrowCurrentBytes(borrowed)) {
      auto parsed = RecordView::Parse(borrowed, impl_->descriptor.record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      if (parsed->field_count() != impl_->descriptor.field_count) {
        return std::unexpected(
            Corruption("ephemeral relation memory record has an invalid field count"));
      }
      return *parsed;
    }
  }
  return std::unexpected(Misuse("ephemeral relation has no current record"));
}

Result<bool> EphemeralRelation::Next() {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Positioned) {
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
      impl_->state = EphemeralRelationState::Exhausted;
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
      impl_->state = EphemeralRelationState::Exhausted;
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

}  // namespace modern_sqlite
