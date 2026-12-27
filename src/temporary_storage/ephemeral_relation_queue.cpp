#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "ephemeral_relation_internal.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"

namespace modern_sqlite {
namespace {
using ephemeral_detail::TryEncodeSeqValuesStack;

struct ClearScratch {
  std::vector<SqlValue>& scratch;
  ~ClearScratch() {
    if (!scratch.empty()) {
      scratch.clear();
    }
  }
};

// Decodes a compact 1-byte-header `[seq, payload...]` queue record directly into `output`.
// Returns `true` if decoded on the fast path, `false` if fallback to `RecordView::Parse` is
// required, or an error if copying a TEXT/BLOB value fails.
[[nodiscard]] Result<bool> TryDecodeQueueRowFast(ByteView entry_bytes, std::size_t payload_count,
                                                 bool allow_const, std::span<SqlValue> output) {
  if (payload_count > 15U || entry_bytes.empty()) {
    return false;
  }
  const auto hdr = std::to_integer<std::uint8_t>(entry_bytes[0]);
  if (hdr >= 0x80U || hdr != 2U + payload_count || hdr > entry_bytes.size()) {
    return false;
  }
  const auto seq_st = std::to_integer<std::uint8_t>(entry_bytes[1]);
  if (seq_st > 9U) {
    return false;
  }
  static constexpr std::array<std::uint8_t, 10> kFixedLens = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
  std::size_t off = static_cast<std::size_t>(hdr) + kFixedLens[seq_st];
  if (off > entry_bytes.size()) {
    return false;
  }
  for (std::size_t index = 0U; index < payload_count; ++index) {
    const auto st = std::to_integer<std::uint8_t>(entry_bytes[2U + index]);
    if (st >= 0x80U) {
      return false;
    }
    if (st == 0U) {
      SqlValueAccess::SetNull(output[index]);
    } else if (st == 8U || st == 9U) {
      if (!allow_const) {
        return false;
      }
      SqlValueAccess::SetInteger(output[index], st == 8U ? 0 : 1);
    } else if (st <= 6U) {
      const std::uint8_t len = kFixedLens[st];
      if (off + len > entry_bytes.size()) {
        return false;
      }
      SqlValueAccess::SetInteger(output[index],
                                 DecodeRecordSignedInt(entry_bytes.data() + off, st));
      off += len;
    } else if (st == 7U) {
      if (off + 8U > entry_bytes.size()) {
        return false;
      }
      const auto bits = LoadBigEndian<std::uint64_t>(entry_bytes.subspan(off, 8U).first<8U>());
      const auto rv = std::bit_cast<double>(bits);
      if (std::isnan(rv)) {
        SqlValueAccess::SetNull(output[index]);
      } else {
        SqlValueAccess::SetReal(output[index], rv);
      }
      off += 8U;
    } else if (st >= 12U) {
      const std::size_t len = (st - 12U) >> 1U;
      if (off + len > entry_bytes.size()) {
        return false;
      }
      if ((st & 1U) != 0U) {
        auto copied = SqlValueAccess::CopyText(
            output[index], Utf8View{AsStringView(entry_bytes.subspan(off, len))});
        if (!copied.has_value()) {
          return std::unexpected(std::move(copied.error()));
        }
      } else {
        auto copied = SqlValueAccess::CopyBlob(output[index], entry_bytes.subspan(off, len));
        if (!copied.has_value()) {
          return std::unexpected(std::move(copied.error()));
        }
      }
      off += len;
    } else {
      return false;
    }
  }
  return off == entry_bytes.size();
}

}  // namespace

Status EphemeralRelation::Impl::AppendSequencedRow(std::span<const SqlValue> values,
                                                   std::string_view duplicate_error,
                                                   bool try_memory) {
  if (try_memory && memory_eligible && !has_btree()) {
    try {
      const ClearScratch clear{.scratch = append_scratch};
      const bool allow_const =
          descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
      std::array<std::byte, 256> stack_rec;  // NOLINT(cppcoreguidelines-pro-type-member-init)
      const ByteView stack_view =
          TryEncodeSeqValuesStack(next_sequence + 1, values, allow_const, stack_rec);
      std::size_t rec_size = stack_view.size();
      if (stack_view.empty()) {
        append_scratch.resize(values.size() + 1U);
        append_scratch[0] = SqlValue::Integer(next_sequence + 1);
        for (std::size_t index = 0; index < values.size(); ++index) {
          SqlValueAccess::BorrowStable(append_scratch[index + 1U], values[index]);
        }
        auto encoded_size = EncodedRecordSize(append_scratch, descriptor.record_options);
        if (!encoded_size.has_value()) {
          return std::unexpected(std::move(encoded_size.error()));
        }
        rec_size = encoded_size->value();
      }
      if (!memory.has_value()) {
        memory.emplace();
      }
      MemoryBackend& mem = Memory();
      auto dst = AllocateInSlab(mem, rec_size);
      bool need_spill = false;
      if (!dst.has_value()) {
        if (dst.error().code() == ErrorCode::TooLarge) {
          need_spill = true;
        } else {
          return std::unexpected(std::move(dst.error()));
        }
      }
      if (!need_spill && mem.entries.size() == mem.entries.capacity()) {
        const std::size_t old_cap = mem.entries.capacity();
        const std::size_t next_cap = old_cap == 0U ? 32U : old_cap * 2U;
        auto entry_res = ReserveMemoryDelta(mem, (next_cap - old_cap) * sizeof(MemoryEntry));
        if (!entry_res.has_value()) {
          if (entry_res.error().code() == ErrorCode::TooLarge) {
            need_spill = true;
          } else {
            return std::unexpected(std::move(entry_res.error()));
          }
        } else {
          mem.entries.reserve(next_cap);
        }
      }
      if (!need_spill) {
        ByteView written_view{};
        if (!stack_view.empty()) {
          std::memcpy(dst->data(), stack_view.data(), stack_view.size());
          written_view = ByteView{*dst}.first(stack_view.size());
        } else {
          auto written = EncodeRecordInto(append_scratch, *dst, descriptor.record_options);
          if (!written.has_value()) {
            return std::unexpected(std::move(written.error()));
          }
          written_view = ByteView{*dst}.first(written->value());
        }
        mem.entries.push_back(MemoryEntry{
            .bytes = written_view,
            .hash = 0U,
            .live = true,
        });
        ++count;
        ++next_sequence;
        return {};
      }
      auto spilled = SpillMemoryToBtree();
      if (!spilled.has_value()) {
        return std::unexpected(std::move(spilled.error()));
      }
    } catch (const std::bad_alloc&) {
      MarkStatementFailed();
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      MarkStatementFailed();
      return std::unexpected(Error::OutOfMemory());
    }
  }
  auto opened = EnsureBtree();
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  try {
    const std::size_t order_key_count = descriptor.key_field_count - 1U;
    auto encoded = [&]() -> Result<ByteBuffer> {
      append_scratch.resize(values.size() + 1U);
      const ClearScratch clear{.scratch = append_scratch};
      for (std::size_t index = 0; index < order_key_count; ++index) {
        SqlValueAccess::BorrowStable(append_scratch[index], values[index]);
      }
      append_scratch[order_key_count] = SqlValue::Integer(next_sequence + 1);
      for (std::size_t index = order_key_count; index < values.size(); ++index) {
        SqlValueAccess::BorrowStable(append_scratch[index + 1U], values[index]);
      }
      return EncodeRecord(append_scratch, descriptor.record_options);
    }();
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto inserted = InsertBtree(encoded->view(), EphemeralInsertMode::KeepExisting);
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
    if (*inserted != EphemeralInsertResult::Inserted) {
      MarkBtreeFailure();
      return std::unexpected(Error::Internal(duplicate_error));
    }
    ++next_sequence;
    return {};
  } catch (const std::bad_alloc&) {
    MarkBtreeFailure();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    MarkBtreeFailure();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> EphemeralRelation::Impl::PopFirstFromMemory(std::size_t payload_count,
                                                         std::span<SqlValue> output) {
  MemoryBackend& mem = Memory();
  while (mem.queue_head < mem.entries.size() && !mem.entries[mem.queue_head].live) {
    ++mem.queue_head;
  }
  if (mem.queue_head >= mem.entries.size()) {
    MarkStatementFailed();
    return std::unexpected(
        Error::Corruption("nonempty in-memory queue relation has no live entry"));
  }
  const ByteView entry_bytes = mem.entries[mem.queue_head].bytes;
  const bool allow_const = descriptor.record_options.schema_format >= DatabaseSchemaFormat::Four;
  auto fast_decoded = TryDecodeQueueRowFast(entry_bytes, payload_count, allow_const, output);
  if (!fast_decoded.has_value()) {
    MarkStatementFailed();
    return std::unexpected(std::move(fast_decoded.error()));
  }
  if (!*fast_decoded) {
    try {
      auto parsed = RecordView::Parse(entry_bytes, descriptor.record_options);
      if (!parsed.has_value()) {
        MarkStatementFailed();
        return std::unexpected(std::move(parsed.error()));
      }
      if (parsed->field_count() != descriptor.field_count) {
        MarkStatementFailed();
        return std::unexpected(
            Error::Corruption("queue relation record has an invalid field count"));
      }
      RecordCursor cursor = parsed->cursor();
      if (!cursor.Next().has_value()) {
        MarkStatementFailed();
        return std::unexpected(
            Error::Corruption("queue relation record ended before payload fields"));
      }
      for (std::size_t index = 0U; index < payload_count; ++index) {
        const std::optional<RecordFieldView> field = cursor.Next();
        if (!field.has_value()) {
          MarkStatementFailed();
          return std::unexpected(
              Error::Corruption("queue relation record ended before payload width"));
        }
        output[index] = field->ToOwned();
      }
    } catch (const std::bad_alloc&) {
      MarkStatementFailed();
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      MarkStatementFailed();
      return std::unexpected(Error::OutOfMemory());
    }
  }
  mem.entries[mem.queue_head].live = false;
  ++mem.queue_head;
  --count;
  if (mem.queue_head == mem.entries.size()) {
    mem.entries.clear();
    mem.queue_head = 0U;
    if (!mem.slabs.empty()) {
      std::size_t extra_bytes = 0U;
      while (mem.slabs.size() > 1U) {
        extra_bytes += mem.slabs.back().bytes.size().value();
        mem.slabs.pop_back();
      }
      mem.slabs[0].used = 0U;
      if (extra_bytes != 0U) {
        mem.accounted_bytes -= extra_bytes;
        const auto released = Account().Release(ByteCount{extra_bytes});
        if (!released.has_value()) {
          std::terminate();
        }
      }
    }
  }
  return true;
}

Result<bool> EphemeralRelation::Impl::PopFirstFromBtree(std::size_t payload_count,
                                                        std::span<SqlValue> output) {
  try {
    auto opened = OpenBtreeCursor();
    if (!opened.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(opened.error()));
    }
    auto positioned = (*opened)->First();
    if (!positioned.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(positioned.error()));
    }
    if (!*positioned) {
      MarkBtreeFailure();
      return std::unexpected(Error::Corruption("nonempty queue relation has no first record"));
    }
    auto copied = (*opened)->CopyPayload();
    if (!copied.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(copied.error()));
    }
    ClearPosition();

    const std::size_t copied_bytes = copied->capacity().value();
    auto reserved = Account().Reserve(ByteCount{copied_bytes});
    if (!reserved.has_value() && physical_file_mode &&
        reserved.error().code() == ErrorCode::TooLarge) {
      reserved = Account().ReserveWorkingSet(ByteCount{copied_bytes});
    }
    if (!reserved.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(reserved.error()));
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
          .account = Account(),
          .bytes = copied_bytes,
      };
      append_scratch.clear();
      const ClearScratch clear_scratch{.scratch = append_scratch};

      auto parsed = RecordView::Parse(copied->view(), descriptor.record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      if (parsed->field_count() != descriptor.field_count) {
        return std::unexpected(
            Error::Corruption("queue relation record has an invalid field count"));
      }
      RecordCursor cursor = parsed->cursor();
      for (std::size_t skip = 0; skip < descriptor.key_field_count; ++skip) {
        if (!cursor.Next().has_value()) {
          return std::unexpected(
              Error::Corruption("queue relation record ended before payload fields"));
        }
      }
      append_scratch.reserve(payload_count);
      for (std::size_t index = 0; index < payload_count; ++index) {
        const std::optional<RecordFieldView> field = cursor.Next();
        if (!field.has_value()) {
          return std::unexpected(
              Error::Corruption("queue relation record ended before payload width"));
        }
        append_scratch.push_back(field->ToOwned());
      }
      auto deleted = Btree().root.writer().DeleteEncoded(copied->view());
      if (!deleted.has_value()) {
        return std::unexpected(std::move(deleted.error()));
      }
      if (!*deleted) {
        return std::unexpected(
            Error::Corruption("queue relation failed to erase its first record"));
      }
      --count;
      for (std::size_t index = 0; index < payload_count; ++index) {
        output[index] = std::move(append_scratch[index]);
      }
      return {};
    }();
    if (!extracted.has_value()) {
      MarkBtreeFailure();
      return std::unexpected(std::move(extracted.error()));
    }
    return true;
  } catch (const std::bad_alloc&) {
    MarkBtreeFailure();
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    MarkBtreeFailure();
    return std::unexpected(Error::OutOfMemory());
  }
}

Status EphemeralRelation::AppendRow(std::span<const SqlValue> values) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::Materialized) {
    return std::unexpected(
        Error::Misuse("ephemeral materialized append requires a writing materialized relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (values.size() != impl_->descriptor.field_count - 1U) {
    Error error =
        Error::Misuse("ephemeral materialized row field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->next_sequence == std::numeric_limits<std::int64_t>::max()) {
    Error error = Error::TooLarge("ephemeral materialized sequence counter is exhausted");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->memory_eligible && !impl_->has_btree() && impl_->descriptor.prefer_typed_rows) {
    auto appended = impl_->TryAppendFlatRow(values);
    if (!appended.has_value()) {
      Error error = std::move(appended.error());
      Close();
      return std::unexpected(std::move(error));
    }
    if (*appended) {
      return {};
    }
  }
  auto appended = impl_->AppendSequencedRow(
      values, "materialized relation encountered a duplicate sequence key",
      !impl_->descriptor.prefer_typed_rows);
  if (!appended.has_value()) {
    Error error = std::move(appended.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return {};
}

Status EphemeralRelation::EnqueueRow(std::span<const SqlValue> values) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::Queue) {
    return std::unexpected(
        Error::Misuse("ephemeral queue enqueue requires a writing queue relation"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (values.size() != impl_->descriptor.field_count - 1U) {
    Error error = Error::Misuse("ephemeral queue row field count does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->next_sequence == std::numeric_limits<std::int64_t>::max()) {
    Error error = Error::TooLarge("ephemeral queue sequence counter is exhausted");
    Close();
    return std::unexpected(std::move(error));
  }
  auto appended =
      impl_->AppendSequencedRow(values, "queue relation encountered a duplicate sequence key");
  if (!appended.has_value()) {
    Error error = std::move(appended.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return {};
}

Result<bool> EphemeralRelation::PopFirst(std::span<SqlValue> output) {
  if (impl_ == nullptr || impl_->state != EphemeralRelationState::Writing ||
      impl_->descriptor.purpose != EphemeralRelationPurpose::Queue) {
    return std::unexpected(Error::Misuse("ephemeral queue pop requires a writing queue relation"));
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
    Error error = Error::Misuse("ephemeral queue pop width does not match the descriptor");
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->count == 0U) {
    return false;
  }
  if (!impl_->has_btree() && impl_->memory.has_value()) {
    auto popped = impl_->PopFirstFromMemory(payload_count, output);
    if (!popped.has_value()) {
      Error error = std::move(popped.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return *popped;
  }
  if (!impl_->has_btree()) {
    impl_->MarkStatementFailed();
    Error error = Error::Internal("nonempty queue relation has no B-tree");
    Close();
    return std::unexpected(std::move(error));
  }
  auto popped = impl_->PopFirstFromBtree(payload_count, output);
  if (!popped.has_value()) {
    Error error = std::move(popped.error());
    Close();
    return std::unexpected(std::move(error));
  }
  return *popped;
}

}  // namespace modern_sqlite
