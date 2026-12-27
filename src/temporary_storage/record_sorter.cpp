#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "../format/record_codec_internal.hpp"
#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "record_sorter_pma.hpp"
#include "record_sorter_prefix.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kMergeRunCount = std::numeric_limits<std::size_t>::digits + 1U;
constexpr std::size_t kMergeFanIn = temporary_storage_detail::kPmaMergeFanIn;

using temporary_storage_detail::ComputeSortablePrefix64;
using temporary_storage_detail::IsExactSortableKey;
using temporary_storage_detail::PackBytesPrefix8;
using temporary_storage_detail::SortablePrefixInt64;
using temporary_storage_detail::TryCompareRecordField0Bytes;
using temporary_storage_detail::TryDecodeField0BytesHeader;
using temporary_storage_detail::ValidateRecordSorterDescriptor;

}  // namespace

struct RecordSorter::Impl final : TemporaryStorageSpillTarget {
  struct EntryAllocation {
    std::size_t record_size;
    std::size_t memory_bytes;
  };

  struct Entry {
    Entry(RecordView record_view, EntryAllocation allocation) noexcept
        : view(record_view),
          record_size(allocation.record_size),
          memory_bytes(allocation.memory_bytes) {}

    [[nodiscard]] static Result<std::unique_ptr<Entry>> Create(ByteView encoded,
                                                               RecordCodecOptions options) {
      return Allocate(encoded.size(), options, [encoded](MutableByteView destination) -> Status {
        std::ranges::copy(encoded, destination.begin());
        return {};
      });
    }

    [[nodiscard]] static Result<std::unique_ptr<Entry>> Create(std::span<const SqlValue> values,
                                                               std::size_t record_size,
                                                               RecordCodecOptions options) {
      return Allocate(record_size, options,
                      [values, options](MutableByteView destination) -> Status {
                        auto encoded = EncodeRecordInto(values, destination, options);
                        if (!encoded.has_value()) {
                          return std::unexpected(std::move(encoded.error()));
                        }
                        return {};
                      });
    }

    [[nodiscard]] ByteView encoded() const noexcept {
      return ByteView{reinterpret_cast<const std::byte*>(this + 1), record_size};
    }

    static void operator delete(void* storage) noexcept { ::operator delete(storage); }
    static void operator delete(void* storage, std::size_t) noexcept { ::operator delete(storage); }

   private:
    template <typename Encoder>
    [[nodiscard]] static Result<std::unique_ptr<Entry>> Allocate(std::size_t record_size,
                                                                 RecordCodecOptions options,
                                                                 Encoder&& encode) {
      if (record_size > std::numeric_limits<std::size_t>::max() - sizeof(Entry)) {
        return std::unexpected(Error::TooLarge("sorter record allocation size overflows"));
      }
      const std::size_t allocation_size = sizeof(Entry) + record_size;
      void* storage = nullptr;
      try {
        storage = ::operator new(allocation_size);
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      }
      const MutableByteView destination{
          static_cast<std::byte*>(storage) + sizeof(Entry),
          record_size,
      };
      auto encoded = std::forward<Encoder>(encode)(destination);
      if (!encoded.has_value()) {
        ::operator delete(storage);
        return std::unexpected(std::move(encoded.error()));
      }
      auto parsed = RecordView::Parse(destination, options);
      if (!parsed.has_value()) {
        ::operator delete(storage);
        return std::unexpected(std::move(parsed.error()));
      }
      Entry* entry = std::construct_at(static_cast<Entry*>(storage), *parsed,
                                       EntryAllocation{
                                           .record_size = record_size,
                                           .memory_bytes = allocation_size,
                                       });
      return std::unique_ptr<Entry>{entry};
    }

   public:
    RecordView view;
    std::size_t record_size;
    std::size_t memory_bytes;
    std::unique_ptr<Entry> next;
  };

  using Run = std::unique_ptr<Entry>;

  static constexpr std::uint64_t kNoBulkOffset = std::numeric_limits<std::uint64_t>::max();
  static constexpr std::size_t kBulkHeaderSize = 5U * sizeof(std::uint64_t);
  static constexpr std::size_t kBulkAlignment = 8U;

  enum class BulkHeaderField : std::uint8_t {
    Next = 0,
    SizeAndHeaderOffset = 1,
    HeaderEndAndFieldCount = 2,
    Key0Prefix = 3,
    Key1Prefix = 4,
  };

  [[nodiscard]] static Result<std::size_t> BulkCellSize(std::size_t record_size) {
    if (record_size > std::numeric_limits<std::size_t>::max() - kBulkHeaderSize) {
      return std::unexpected(Error::TooLarge("sorter bulk record size overflows"));
    }
    const std::size_t unaligned = kBulkHeaderSize + record_size;
    if (unaligned > std::numeric_limits<std::size_t>::max() - (kBulkAlignment - 1U)) {
      return std::unexpected(Error::TooLarge("sorter bulk alignment overflows"));
    }
    return (unaligned + kBulkAlignment - 1U) & ~(kBulkAlignment - 1U);
  }

  using PmaRun = temporary_storage_detail::PmaRun;
  using DetachedPmaRun = temporary_storage_detail::DetachedPmaRun;
  using PmaMemoryUse = temporary_storage_detail::PmaMemoryUse;
  using PmaWriter = temporary_storage_detail::PmaWriter;
  using MergeCursor = temporary_storage_detail::PmaMergeCursor;

  static_assert(sizeof(PmaRun) <= sizeof(Entry));

  struct BulkGrowth {
    std::size_t required_size;
    std::size_t preferred_size;
  };

  [[nodiscard]] static Status ReservePmaBytes(TemporaryMemoryAccount& account, ByteCount amount,
                                              PmaMemoryUse use) {
    return temporary_storage_detail::ReservePmaBytes(account, amount, use);
  }
  static void ReleasePmaBytes(TemporaryMemoryAccount& account, std::size_t amount) noexcept {
    temporary_storage_detail::ReleasePmaBytes(account, amount);
  }
  [[nodiscard]] static Result<std::uint64_t> RecordStorageSize(ByteView record) {
    return temporary_storage_detail::PmaRecordStorageSize(record);
  }

  Impl(RecordSorterDescriptor owned_descriptor,
       temporary_storage_detail::StatementState& owning_state, ByteCount threshold,
       std::uint64_t owned_sorter_ordinal) noexcept
      : descriptor(std::move(owned_descriptor)),
        statement_state(&owning_state),
        memory_threshold(threshold),
        sorter_ordinal(owned_sorter_ordinal),
        key0_is_binary(!descriptor.key_columns.empty() &&
                       &descriptor.key_columns[0].collation() == &BinaryCollation()),
        key1_is_binary(descriptor.key_columns.size() >= 2U &&
                       &descriptor.key_columns[1].collation() == &BinaryCollation()) {}

  ~Impl() override { ClearAll(); }

  [[nodiscard]] TemporaryMemoryAccount& Account() noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] bool UsesBulkArena() const noexcept { return true; }

  [[nodiscard]] bool FileSpillEnabled() const noexcept {
    return temporary_storage_detail::SorterStorageAccess::FileSpill(*statement_state);
  }

  [[nodiscard]] static std::size_t BulkFieldOffset(BulkHeaderField field) noexcept {
    return static_cast<std::size_t>(field) * sizeof(std::uint64_t);
  }

  [[nodiscard]] std::uint64_t LoadBulkField(std::uint64_t offset,
                                            BulkHeaderField field) const noexcept {
    std::uint64_t value = 0U;
    std::memcpy(&value,
                bulk_view.data() + static_cast<std::size_t>(offset) + BulkFieldOffset(field),
                sizeof(std::uint64_t));
    return value;
  }

  void StoreBulkField(MutableByteView bytes, std::uint64_t offset, BulkHeaderField field,
                      std::uint64_t value) const noexcept {
    std::memcpy(bytes.data() + static_cast<std::size_t>(offset) + BulkFieldOffset(field), &value,
                sizeof(std::uint64_t));
  }

  void StoreBulkField(std::uint64_t offset, BulkHeaderField field, std::uint64_t value) noexcept {
    StoreBulkField(bulk_memory.mutable_view(), offset, field, value);
  }

  [[nodiscard]] ByteView BulkRecord(std::uint64_t offset) const noexcept {
    const std::uint64_t packed = LoadBulkField(offset, BulkHeaderField::SizeAndHeaderOffset);
    const auto record_size = static_cast<std::size_t>(packed >> 8U);
    const std::size_t start = static_cast<std::size_t>(offset) + kBulkHeaderSize;
    assert(start <= bulk_view.size() && record_size <= bulk_view.size() - start);
    return ByteView{bulk_view.data() + start, record_size};
  }

  [[nodiscard]] RecordView BulkView(std::uint64_t offset) const noexcept {
    const std::uint64_t packed0 = LoadBulkField(offset, BulkHeaderField::SizeAndHeaderOffset);
    const std::uint64_t packed1 = LoadBulkField(offset, BulkHeaderField::HeaderEndAndFieldCount);
    const auto record_size = static_cast<std::size_t>(packed0 >> 8U);
    const auto header_offset = static_cast<std::size_t>(packed0 & 0x0fU);
    const auto header_end = static_cast<std::size_t>(packed1 >> 16U);
    const auto field_count = static_cast<std::size_t>(packed1 & 0xffffU);
    const ByteView encoded =
        bulk_view.subspan(static_cast<std::size_t>(offset) + kBulkHeaderSize, record_size);
    auto rebound = record_codec_detail::ValidatedRecordAccess::Rebind(
        encoded, record_codec_detail::ValidatedRecordLayout{
                     .encoded_size = record_size,
                     .header_offset = header_offset,
                     .header_end = header_end,
                     .field_count = field_count,
                 });
    if (!rebound.has_value()) {
      std::terminate();
    }
    return *rebound;
  }

  [[nodiscard]] std::uint64_t BulkNext(std::uint64_t offset) const noexcept {
    return LoadBulkField(offset, BulkHeaderField::Next);
  }

  void SetBulkNext(std::uint64_t offset, std::uint64_t next) noexcept {
    StoreBulkField(offset, BulkHeaderField::Next, next);
  }

  void ReleaseAccountBytes(std::size_t amount) noexcept {
    if (amount == 0U) {
      return;
    }
    const auto released = Account().Release(ByteCount{amount});
    if (!released.has_value()) {
      std::terminate();
    }
  }

  [[nodiscard]] Result<DetachedPmaRun> PreparePmaRun(ByteCount transferable_bytes,
                                                     std::uint64_t ordinal) {
    const std::size_t reserved_bytes = transferable_bytes.value() < sizeof(PmaRun)
                                           ? sizeof(PmaRun) - transferable_bytes.value()
                                           : 0U;
    if (reserved_bytes != 0U) {
      auto reserved = Account().ReserveExcludingSelf(ByteCount{reserved_bytes});
      if (!reserved.has_value()) {
        return std::unexpected(std::move(reserved.error()));
      }
    }

    std::unique_ptr<PmaRun> run;
    try {
      run = std::make_unique<PmaRun>(ordinal);
    } catch (const std::bad_alloc&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    }
    return DetachedPmaRun{Account(), std::move(run), reserved_bytes};
  }

  [[nodiscard]] std::size_t BulkFairnessThreshold() const noexcept {
    if (temporary_storage_detail::SorterStorageAccess::OwnerCount(*statement_state) == 0U) {
      std::terminate();
    }
    return std::max<std::size_t>(
        1U, temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) /
                temporary_storage_detail::SorterStorageAccess::OwnerCount(*statement_state));
  }

  [[nodiscard]] Status ReplaceBulkBuffer(BulkGrowth growth) {
    const std::size_t old_charge = bulk_charged_bytes;
    const std::size_t exact_charge = std::max(growth.required_size, old_charge);
    std::size_t reserved_bytes = exact_charge - old_charge;
    if (reserved_bytes != 0U) {
      auto reserved = Account().ReserveExcludingSelf(ByteCount{reserved_bytes});
      if (!reserved.has_value()) {
        return reserved;
      }
    }

    const std::size_t retained =
        temporary_storage_detail::SorterStorageAccess::Retained(*statement_state);
    const std::size_t headroom =
        retained < temporary_storage_detail::SorterStorageAccess::Budget(*statement_state)
            ? temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) - retained
            : 0U;
    const std::size_t optional_limit = std::max(exact_charge, growth.preferred_size);
    const std::size_t target_charge =
        std::min(optional_limit, exact_charge > std::numeric_limits<std::size_t>::max() - headroom
                                     ? std::numeric_limits<std::size_t>::max()
                                     : exact_charge + headroom);
    if (target_charge > exact_charge) {
      const std::size_t optional_bytes = target_charge - exact_charge;
      auto optional = Account().ReserveExcludingSelf(ByteCount{optional_bytes});
      if (optional.has_value()) {
        reserved_bytes += optional_bytes;
      } else if (optional.error().code() != ErrorCode::TooLarge) {
        Error error = std::move(optional.error());
        ReleaseAccountBytes(reserved_bytes);
        return std::unexpected(std::move(error));
      }
    }

    const std::size_t requested_size = old_charge + reserved_bytes;
    ByteBuffer replacement;
    try {
      replacement = ByteBuffer::AllocateUninitialized(ByteCount{requested_size});
    } catch (const std::bad_alloc&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      ReleaseAccountBytes(reserved_bytes);
      return std::unexpected(Error::OutOfMemory());
    }

    const std::size_t actual_charge = replacement.capacity().value();
    const std::size_t projected_charge = old_charge + reserved_bytes;
    if (actual_charge > projected_charge) {
      const std::size_t additional = actual_charge - projected_charge;
      auto reconciled = Account().ReserveExcludingSelf(ByteCount{additional});
      if (!reconciled.has_value()) {
        replacement = ByteBuffer{};
        ReleaseAccountBytes(reserved_bytes);
        return reconciled;
      }
      reserved_bytes += additional;
    } else if (actual_charge < projected_charge) {
      const std::size_t excess = projected_charge - actual_charge;
      ReleaseAccountBytes(excess);
      reserved_bytes -= excess;
    }

    if (bulk_used != 0U) {
      std::ranges::copy(bulk_memory.view().first(bulk_used), replacement.mutable_view().begin());
    }
    bulk_memory = std::move(replacement);
    bulk_view = bulk_memory.view();
    bulk_charged_bytes = actual_charge;
    entry_memory_bytes = actual_charge;
    return {};
  }

  [[nodiscard]] Status EnsureBulkCapacity(std::size_t required) {
    if (required <= bulk_memory.size().value()) {
      return {};
    }
    if (required > memory_threshold.value()) {
      return std::unexpected(Error::TooLarge("sorter bulk record exceeds the memory threshold"));
    }

    const std::size_t page_size =
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state).value();
    std::size_t requested = required;
    if (bulk_memory.empty()) {
      const std::size_t geometric_target =
          required > memory_threshold.value() - required ? memory_threshold.value() : required * 2U;
      const std::size_t initial_target = std::min(
          {page_size, memory_threshold.value(), BulkFairnessThreshold(), geometric_target});
      requested = std::max(required, initial_target);
    } else {
      const std::size_t current_size = bulk_memory.size().value();
      const std::size_t doubled = current_size > memory_threshold.value() - current_size
                                      ? memory_threshold.value()
                                      : current_size * 2U;
      requested = std::max(required, doubled);
    }
    return ReplaceBulkBuffer(BulkGrowth{
        .required_size = required,
        .preferred_size = requested,
    });
  }

  [[nodiscard]] Status PublishBulkRecord(ByteView encoded,
                                         record_codec_detail::ValidatedRecordLayout layout,
                                         const RecordView& view) {
    auto cell_size = BulkCellSize(encoded.size());
    if (!cell_size.has_value()) {
      return std::unexpected(std::move(cell_size.error()));
    }
    if (*cell_size > std::numeric_limits<std::size_t>::max() - bulk_used) {
      return std::unexpected(Error::TooLarge("sorter bulk arena size overflows"));
    }
    const std::size_t required = bulk_used + *cell_size;
    auto capacity = EnsureBulkCapacity(required);
    if (!capacity.has_value()) {
      return capacity;
    }

    std::uint64_t key0 = 0U;
    std::uint64_t key1 = 0U;
    std::uint64_t exact_flag = 0U;
    bool exact1 = false;
    RecordCursor rc = view.cursor();
    if (const auto f0 = rc.Next(); f0.has_value()) {
      key0 = ComputeSortablePrefix64(*f0, descriptor.key_columns[0], key0_is_binary);
      if (IsExactSortableKey(*f0)) {
        exact_flag = 0x10U;
      }
    }
    if (descriptor.key_field_count >= 2U) {
      if (const auto f1 = rc.Next(); f1.has_value()) {
        key1 = ComputeSortablePrefix64(*f1, descriptor.key_columns[1], key1_is_binary);
        exact1 = IsExactSortableKey(*f1);
      }
    }
    RecordBulkSortKey(key0, exact_flag != 0U, key1, exact1);

    const std::uint64_t offset = bulk_used;
    const MutableByteView arena = bulk_memory.mutable_view();
    StoreBulkField(arena, offset, BulkHeaderField::Next, kNoBulkOffset);
    StoreBulkField(arena, offset, BulkHeaderField::SizeAndHeaderOffset,
                   (static_cast<std::uint64_t>(encoded.size()) << 8U) | exact_flag |
                       static_cast<std::uint64_t>(layout.header_offset & 0x0fU));
    StoreBulkField(arena, offset, BulkHeaderField::HeaderEndAndFieldCount,
                   (static_cast<std::uint64_t>(layout.header_end) << 16U) |
                       static_cast<std::uint64_t>(layout.field_count & 0xffffU));
    StoreBulkField(arena, offset, BulkHeaderField::Key0Prefix, key0);
    StoreBulkField(arena, offset, BulkHeaderField::Key1Prefix, key1);
    std::memcpy(arena.data() + bulk_used + kBulkHeaderSize, encoded.data(), encoded.size());
    if (bulk_tail == kNoBulkOffset) {
      bulk_head = offset;
    } else {
      SetBulkNext(bulk_tail, offset);
    }
    bulk_tail = offset;
    bulk_used = required;
    ++bulk_record_count;
    ++count;
    return {};
  }

  [[nodiscard]] bool TryInsertSmallBulk(std::span<const SqlValue> values) noexcept {
    constexpr std::size_t kMaxFastFields = 8U;
    constexpr std::size_t kMaxTwoByteVarintBytes = 8185U;
    const std::size_t n = values.size();
    const std::size_t bulk_cap = bulk_memory.size().value();
    if (n == 0U || n > kMaxFastFields || bulk_cap <= bulk_used) {
      return false;
    }
    const bool allow_const = descriptor.record_options.schema_format >= RecordSchemaFormat::Four;
    const SqlValue* const vp = values.data();
    std::array<std::uint16_t, kMaxFastFields> serial_types{};
    std::array<std::uint16_t, kMaxFastFields> field_lens{};
    std::size_t total_st_bytes = 0U;
    std::size_t total_body_bytes = 0U;
    for (std::size_t i = 0U; i < n; ++i) {
      const SqlValue& src = vp[i];
      switch (src.type()) {
        case SqlValueType::Null:
          serial_types[i] = 0U;
          field_lens[i] = 0U;
          ++total_st_bytes;
          break;
        case SqlValueType::Integer: {
          const RecordIntSpec spec = SelectRecordIntSpec(SqlValueAccess::Integer(src), allow_const);
          serial_types[i] = spec.serial_type;
          field_lens[i] = spec.byte_len;
          ++total_st_bytes;
          total_body_bytes += spec.byte_len;
          break;
        }
        case SqlValueType::Real:
          serial_types[i] = 7U;
          field_lens[i] = 8U;
          ++total_st_bytes;
          total_body_bytes += 8U;
          break;
        case SqlValueType::Text: {
          const std::size_t len = SqlValueAccess::Text(src).bytes().size();
          if (len > kMaxTwoByteVarintBytes) [[unlikely]] {
            return false;
          }
          const auto st = static_cast<std::uint16_t>(13U + (len * 2U));
          serial_types[i] = st;
          field_lens[i] = static_cast<std::uint16_t>(len);
          total_st_bytes += st < 0x80U ? 1U : 2U;
          total_body_bytes += len;
          break;
        }
        case SqlValueType::Blob: {
          const std::size_t len = SqlValueAccess::Blob(src).size();
          if (len > kMaxTwoByteVarintBytes) [[unlikely]] {
            return false;
          }
          const auto st = static_cast<std::uint16_t>(12U + (len * 2U));
          serial_types[i] = st;
          field_lens[i] = static_cast<std::uint16_t>(len);
          total_st_bytes += st < 0x80U ? 1U : 2U;
          total_body_bytes += len;
          break;
        }
      }
    }
    const std::size_t header_end = 1U + total_st_bytes;
    const std::size_t encoded_size = header_end + total_body_bytes;
    const std::size_t cell_size =
        (kBulkHeaderSize + encoded_size + kBulkAlignment - 1U) & ~(kBulkAlignment - 1U);
    const std::size_t thresh = memory_threshold.value();
    if (cell_size > thresh || bulk_used > thresh - cell_size || cell_size > bulk_cap - bulk_used)
        [[unlikely]] {
      return false;
    }

    const std::uint64_t offset = bulk_used;
    const MutableByteView arena = bulk_memory.mutable_view();
    std::byte* const dst = arena.data() + bulk_used + kBulkHeaderSize;
    dst[0] = static_cast<std::byte>(header_end);
    std::size_t hpos = 1U;
    std::size_t pos = header_end;
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint16_t st = serial_types[i];
      if (st < 0x80U) [[likely]] {
        dst[hpos++] = static_cast<std::byte>(st);
      } else {
        const auto u = static_cast<unsigned>(st);
        dst[hpos++] = static_cast<std::byte>(0x80U | ((u >> 7U) & 0x7FU));
        dst[hpos++] = static_cast<std::byte>(u & 0x7FU);
      }
      const SqlValue& src = vp[i];
      const std::size_t len = field_lens[i];
      switch (src.type()) {
        case SqlValueType::Null:
          break;
        case SqlValueType::Integer:
          if (len != 0U) {
            EncodeRecordSignedInt(dst + pos, SqlValueAccess::Integer(src),
                                  static_cast<std::uint8_t>(len));
            pos += len;
          }
          break;
        case SqlValueType::Real: {
          const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(src));
          const std::uint64_t be =
              std::endian::native == std::endian::little ? std::byteswap(bits) : bits;
          std::memcpy(dst + pos, &be, sizeof(be));
          pos += 8U;
          break;
        }
        case SqlValueType::Text:
          if (len != 0U) {
            const auto* src_bytes =
                reinterpret_cast<const std::byte*>(SqlValueAccess::Text(src).bytes().data());
            std::byte* const out_bytes = dst + pos;
            if (len <= 3U) {
              out_bytes[0] = src_bytes[0];
              out_bytes[len >> 1U] = src_bytes[len >> 1U];
              out_bytes[len - 1U] = src_bytes[len - 1U];
            } else if (len <= 8U) {
              std::uint32_t lo = 0U;
              std::uint32_t hi = 0U;
              std::memcpy(&lo, src_bytes, 4U);
              std::memcpy(&hi, src_bytes + (len - 4U), 4U);
              std::memcpy(out_bytes, &lo, 4U);
              std::memcpy(out_bytes + (len - 4U), &hi, 4U);
            } else if (len <= 16U) {
              std::uint64_t lo = 0U;
              std::uint64_t hi = 0U;
              std::memcpy(&lo, src_bytes, 8U);
              std::memcpy(&hi, src_bytes + (len - 8U), 8U);
              std::memcpy(out_bytes, &lo, 8U);
              std::memcpy(out_bytes + (len - 8U), &hi, 8U);
            } else {
              std::memcpy(out_bytes, src_bytes, len);
            }
            pos += len;
          }
          break;
        case SqlValueType::Blob:
          if (len != 0U) {
            std::memcpy(dst + pos, SqlValueAccess::Blob(src).data(), len);
            pos += len;
          }
          break;
      }
    }

    constexpr auto kExactIntLimit = static_cast<std::int64_t>(std::uint64_t{1} << 50U);
    const auto* const key_cols = descriptor.key_columns.data();
    std::uint64_t key0 = 0U;
    bool exact0 = false;
    if (vp[0].type() == SqlValueType::Integer) [[likely]] {
      const std::int64_t v0 = SqlValueAccess::Integer(vp[0]);
      key0 = SortablePrefixInt64(v0, key_cols[0]);
      exact0 = v0 > -kExactIntLimit && v0 < kExactIntLimit;
    } else {
      key0 = ComputeSortablePrefix64(vp[0], key_cols[0], key0_is_binary);
      exact0 = IsExactSortableKey(vp[0]);
    }
    const std::uint64_t exact_flag = exact0 ? 0x10U : 0U;
    std::uint64_t key1 = 0U;
    bool exact1 = false;
    if (descriptor.key_field_count >= 2U) {
      if (vp[1].type() == SqlValueType::Integer) [[likely]] {
        const std::int64_t v1 = SqlValueAccess::Integer(vp[1]);
        key1 = SortablePrefixInt64(v1, key_cols[1]);
        exact1 = v1 > -kExactIntLimit && v1 < kExactIntLimit;
      } else {
        key1 = ComputeSortablePrefix64(vp[1], key_cols[1], key1_is_binary);
        exact1 = IsExactSortableKey(vp[1]);
      }
    }
    RecordBulkSortKey(key0, exact0, key1, exact1);
    StoreBulkField(arena, offset, BulkHeaderField::Next, kNoBulkOffset);
    StoreBulkField(arena, offset, BulkHeaderField::SizeAndHeaderOffset,
                   (static_cast<std::uint64_t>(encoded_size) << 8U) | exact_flag | 1U);
    StoreBulkField(arena, offset, BulkHeaderField::HeaderEndAndFieldCount,
                   (static_cast<std::uint64_t>(header_end) << 16U) | (n & 0xffffU));
    StoreBulkField(arena, offset, BulkHeaderField::Key0Prefix, key0);
    StoreBulkField(arena, offset, BulkHeaderField::Key1Prefix, key1);
    if (bulk_tail == kNoBulkOffset) {
      bulk_head = offset;
    } else {
      SetBulkNext(bulk_tail, offset);
    }
    bulk_tail = offset;
    bulk_used += cell_size;
    ++bulk_record_count;
    ++count;
    return true;
  }

  [[nodiscard]] Status InsertBulk(std::span<const SqlValue> values,
                                  record_codec_detail::ValidatedRecordLayout layout) {
    auto cell_size = BulkCellSize(layout.encoded_size);
    if (!cell_size.has_value()) {
      return std::unexpected(std::move(cell_size.error()));
    }
    if (*cell_size > memory_threshold.value()) {
      return std::unexpected(Error::TooLarge("sorter bulk record exceeds the memory threshold"));
    }
    if (*cell_size > std::numeric_limits<std::size_t>::max() - bulk_used) {
      return std::unexpected(Error::TooLarge("sorter bulk arena size overflows"));
    }
    const std::size_t required = bulk_used + *cell_size;
    auto capacity = EnsureBulkCapacity(required);
    if (!capacity.has_value()) {
      return capacity;
    }
    const std::uint64_t offset = bulk_used;
    const MutableByteView arena = bulk_memory.mutable_view();
    const MutableByteView destination =
        arena.subspan(bulk_used + kBulkHeaderSize, layout.encoded_size);
    record_codec_detail::EncodeMeasuredRecordInto(values, layout, destination,
                                                  descriptor.record_options);
    const std::uint64_t key0 =
        ComputeSortablePrefix64(values[0], descriptor.key_columns[0], key0_is_binary);
    const bool exact0 = IsExactSortableKey(values[0]);
    const std::uint64_t exact_flag = exact0 ? 0x10U : 0U;
    std::uint64_t key1 = 0U;
    bool exact1 = false;
    if (descriptor.key_field_count >= 2U) {
      key1 = ComputeSortablePrefix64(values[1], descriptor.key_columns[1], key1_is_binary);
      exact1 = IsExactSortableKey(values[1]);
    }
    RecordBulkSortKey(key0, exact0, key1, exact1);
    StoreBulkField(arena, offset, BulkHeaderField::Next, kNoBulkOffset);
    StoreBulkField(arena, offset, BulkHeaderField::SizeAndHeaderOffset,
                   (static_cast<std::uint64_t>(layout.encoded_size) << 8U) | exact_flag |
                       static_cast<std::uint64_t>(layout.header_offset & 0x0fU));
    StoreBulkField(arena, offset, BulkHeaderField::HeaderEndAndFieldCount,
                   (static_cast<std::uint64_t>(layout.header_end) << 16U) |
                       static_cast<std::uint64_t>(layout.field_count & 0xffffU));
    StoreBulkField(arena, offset, BulkHeaderField::Key0Prefix, key0);
    StoreBulkField(arena, offset, BulkHeaderField::Key1Prefix, key1);
    if (bulk_tail == kNoBulkOffset) {
      bulk_head = offset;
    } else {
      SetBulkNext(bulk_tail, offset);
    }
    bulk_tail = offset;
    bulk_used = required;
    ++bulk_record_count;
    ++count;
    return {};
  }

  void AppendMemoryEntry(std::unique_ptr<Entry> entry) noexcept {
    Entry* const inserted = entry.get();
    if (tail == nullptr) {
      head = std::move(entry);
    } else {
      tail->next = std::move(entry);
    }
    tail = inserted;
    ++count;
    entry_memory_bytes += inserted->memory_bytes;
  }

  [[nodiscard]] Result<void> CheckStorage() const {
    if (temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    return {};
  }

  [[nodiscard]] bool HasActiveRun() const noexcept {
    return UsesBulkArena() ? bulk_head != kNoBulkOffset : head != nullptr;
  }

  void MarkFailed() noexcept {
    temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
  }

  [[nodiscard]] ByteCount reclaimable_bytes() const noexcept override {
    if (state != RecordSorterState::Writing) {
      return ByteCount{0};
    }
    if (HasActiveRun()) {
      return ByteCount{entry_memory_bytes > sizeof(PmaRun) ? entry_memory_bytes - sizeof(PmaRun)
                                                           : 0U};
    }
    return ByteCount{run_count > 1U && run_memory_bytes > sizeof(PmaRun)
                         ? run_memory_bytes - sizeof(PmaRun)
                         : 0U};
  }

  [[nodiscard]] Status SpillForPressure() override {
    if (state != RecordSorterState::Writing) {
      return std::unexpected(
          Error::Misuse("temporary sorter cannot spill outside the writing state"));
    }
    if (HasActiveRun()) {
      return SpillCurrentRun();
    }
    if (run_count > 1U) {
      return BuildMergeLevels(1U);
    }
    return {};
  }

  [[nodiscard]] Status ReclaimForBulkAdmission(std::size_t pending_cell_size) {
    if (HasActiveRun()) {
      auto spilled_run = SpillCurrentRun();
      if (!spilled_run.has_value()) {
        return std::unexpected(std::move(spilled_run.error()));
      }
    }
    const bool exact_cell_fits =
        temporary_storage_detail::SorterStorageAccess::Retained(*statement_state) <=
            temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) &&
        pending_cell_size <=
            temporary_storage_detail::SorterStorageAccess::Budget(*statement_state) -
                temporary_storage_detail::SorterStorageAccess::Retained(*statement_state);
    if (!exact_cell_fits && run_count > 1U) {
      return BuildMergeLevels(1U);
    }
    return {};
  }

  void ResetBulkSortMeta() noexcept {
    bulk_record_count = 0U;
    bulk_all_exact_key0 = true;
    bulk_all_exact_key1 = true;
    bulk_key1_nondecreasing = true;
    bulk_last_key1 = 0U;
    bulk_key0_or = 0U;
    bulk_key0_and = ~std::uint64_t{0U};
    bulk_key1_or = 0U;
    bulk_key1_and = ~std::uint64_t{0U};
  }

  void RecordBulkSortKey(std::uint64_t key0, bool exact0, std::uint64_t key1,
                         bool exact1) noexcept {
    if (!exact0) {
      bulk_all_exact_key0 = false;
    }
    bulk_key0_or |= key0;
    bulk_key0_and &= key0;
    if (descriptor.key_field_count == 2U) {
      if (!exact1) {
        bulk_all_exact_key1 = false;
      }
      if (bulk_record_count != 0U && key1 < bulk_last_key1) {
        bulk_key1_nondecreasing = false;
      }
      bulk_last_key1 = key1;
      bulk_key1_or |= key1;
      bulk_key1_and &= key1;
    } else if (descriptor.key_field_count > 2U) {
      bulk_all_exact_key1 = false;
    }
  }

  void DestroyListWithoutAccounting() noexcept {
    if (UsesBulkArena()) {
      bulk_memory = ByteBuffer{};
      bulk_view = {};
      bulk_used = 0;
      bulk_charged_bytes = 0;
      bulk_head = kNoBulkOffset;
      bulk_tail = kNoBulkOffset;
      bulk_current = kNoBulkOffset;
      bulk_sorted_offsets.reset();
      bulk_sorted_count = 0U;
      bulk_sorted_pos = 0U;
      ResetBulkSortMeta();
      entry_memory_bytes = 0;
      return;
    }
    while (head != nullptr) {
      Run next = std::move(head->next);
      head.reset();
      head = std::move(next);
    }
    tail = nullptr;
    current = nullptr;
    entry_memory_bytes = 0;
  }

  void ClearList() noexcept {
    const std::size_t released_bytes = entry_memory_bytes;
    DestroyListWithoutAccounting();
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  void ClearRuns() noexcept {
    while (runs != nullptr) {
      std::unique_ptr<PmaRun> next = std::move(runs->next);
      runs.reset();
      runs = std::move(next);
    }
    run_tail = nullptr;
    run_count = 0;
    const std::size_t released_bytes = run_memory_bytes;
    run_memory_bytes = 0;
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
  }

  void ClearAll() noexcept {
    merge.reset();
    ClearList();
    ClearRuns();
    count = 0;
    next_run_ordinal = 0;
    merge_levels = 0;
    spilled = false;
  }

  [[nodiscard]] Run MergeRuns(Run left, Run right) const noexcept {
    Run merged;
    Run* output = &merged;
    while (left != nullptr && right != nullptr) {
      const auto comparison =
          CompareRecordPrefixes(left->view, right->view, descriptor.key_columns);
      if (!comparison.has_value()) {
        std::terminate();
      }
      Run selected;
      if (*comparison != std::weak_ordering::greater) {
        selected = std::move(left);
        left = std::move(selected->next);
      } else {
        selected = std::move(right);
        right = std::move(selected->next);
      }
      selected->next.reset();
      *output = std::move(selected);
      output = &((*output)->next);
    }
    *output = left != nullptr ? std::move(left) : std::move(right);
    return merged;
  }

  [[nodiscard]] std::uint64_t MergeBulkRuns(std::uint64_t left, std::uint64_t right) noexcept {
    std::byte* const base = bulk_memory.mutable_view().data();
    const bool has_key1 = descriptor.key_field_count >= 2U;
    const bool key0_desc = descriptor.key_columns[0].direction() == IndexSortDirection::Descending;
    std::uint64_t merged = kNoBulkOffset;
    std::uint64_t tail_offset = kNoBulkOffset;
    while (left != kNoBulkOffset && right != kNoBulkOffset) {
      std::uint64_t lk0 = 0U;
      std::uint64_t rk0 = 0U;
      std::memcpy(&lk0, base + static_cast<std::size_t>(left) + 24U, sizeof(std::uint64_t));
      std::memcpy(&rk0, base + static_cast<std::size_t>(right) + 24U, sizeof(std::uint64_t));
      bool take_left = false;
      if (lk0 != rk0) {
        take_left = lk0 < rk0;
      } else {
        std::uint64_t lp0 = 0U;
        std::uint64_t rp0 = 0U;
        std::memcpy(&lp0, base + static_cast<std::size_t>(left) + 8U, sizeof(std::uint64_t));
        std::memcpy(&rp0, base + static_cast<std::size_t>(right) + 8U, sizeof(std::uint64_t));
        bool resolved = false;
        if ((lp0 & rp0 & 0x10U) != 0U) {
          if (!has_key1) {
            take_left = true;
            resolved = true;
          } else {
            std::uint64_t lk1 = 0U;
            std::uint64_t rk1 = 0U;
            std::memcpy(&lk1, base + static_cast<std::size_t>(left) + 32U, sizeof(std::uint64_t));
            std::memcpy(&rk1, base + static_cast<std::size_t>(right) + 32U, sizeof(std::uint64_t));
            if (lk1 != rk1) {
              take_left = lk1 < rk1;
              resolved = true;
            }
          }
        } else {
          int cmp0 = 0;
          if (TryCompareRecordField0Bytes(base + static_cast<std::size_t>(left) + kBulkHeaderSize,
                                          static_cast<std::size_t>(lp0 >> 8U),
                                          base + static_cast<std::size_t>(right) + kBulkHeaderSize,
                                          static_cast<std::size_t>(rp0 >> 8U), key0_is_binary,
                                          key0_desc, cmp0)) {
            if (cmp0 != 0) {
              take_left = cmp0 < 0;
              resolved = true;
            } else if (!has_key1) {
              take_left = true;
              resolved = true;
            } else {
              std::uint64_t lk1 = 0U;
              std::uint64_t rk1 = 0U;
              std::memcpy(&lk1, base + static_cast<std::size_t>(left) + 32U, sizeof(std::uint64_t));
              std::memcpy(&rk1, base + static_cast<std::size_t>(right) + 32U,
                          sizeof(std::uint64_t));
              if (lk1 != rk1) {
                take_left = lk1 < rk1;
                resolved = true;
              }
            }
          }
        }
        if (!resolved) {
          const RecordView left_view = BulkView(left);
          const RecordView right_view = BulkView(right);
          const auto comparison =
              CompareRecordPrefixes(left_view, right_view, descriptor.key_columns);
          if (!comparison.has_value()) {
            std::terminate();
          }
          take_left = (*comparison != std::weak_ordering::greater);
        }
      }
      std::uint64_t selected = kNoBulkOffset;
      if (take_left) {
        selected = left;
        std::memcpy(&left, base + static_cast<std::size_t>(left), sizeof(std::uint64_t));
      } else {
        selected = right;
        std::memcpy(&right, base + static_cast<std::size_t>(right), sizeof(std::uint64_t));
      }
      if (merged == kNoBulkOffset) {
        merged = selected;
      } else {
        std::memcpy(base + static_cast<std::size_t>(tail_offset), &selected, sizeof(std::uint64_t));
      }
      tail_offset = selected;
    }
    const std::uint64_t remainder = left != kNoBulkOffset ? left : right;
    if (merged == kNoBulkOffset) {
      return remainder;
    }
    std::memcpy(base + static_cast<std::size_t>(tail_offset), &remainder, sizeof(std::uint64_t));
    return merged;
  }

  void RadixPassBulk(BulkHeaderField key_field, unsigned shift) noexcept {
    const std::size_t key_field_offset =
        static_cast<std::size_t>(key_field) * sizeof(std::uint64_t);
    std::byte* const base = bulk_memory.mutable_view().data();
    std::array<std::uint64_t, 256> heads{};
    std::array<std::uint64_t, 256> tails{};
    heads.fill(kNoBulkOffset);
    tails.fill(kNoBulkOffset);
    std::uint64_t cur = bulk_head;
    while (cur != kNoBulkOffset) {
      std::uint64_t next = kNoBulkOffset;
      std::uint64_t key = 0U;
      std::memcpy(&next, base + static_cast<std::size_t>(cur), sizeof(std::uint64_t));
      std::memcpy(&key, base + static_cast<std::size_t>(cur) + key_field_offset,
                  sizeof(std::uint64_t));
      const auto bucket = static_cast<std::size_t>((key >> shift) & 0xffU);
      if (heads[bucket] == kNoBulkOffset) {
        heads[bucket] = cur;
      } else {
        std::memcpy(base + static_cast<std::size_t>(tails[bucket]), &cur, sizeof(std::uint64_t));
      }
      tails[bucket] = cur;
      cur = next;
    }
    std::uint64_t new_head = kNoBulkOffset;
    std::uint64_t new_tail = kNoBulkOffset;
    for (std::size_t bucket = 0U; bucket < 256U; ++bucket) {
      if (heads[bucket] == kNoBulkOffset) {
        continue;
      }
      if (new_head == kNoBulkOffset) {
        new_head = heads[bucket];
      } else {
        std::memcpy(base + static_cast<std::size_t>(new_tail), &heads[bucket],
                    sizeof(std::uint64_t));
      }
      new_tail = tails[bucket];
    }
    if (new_tail != kNoBulkOffset) {
      std::memcpy(base + static_cast<std::size_t>(new_tail), &kNoBulkOffset, sizeof(std::uint64_t));
    }
    bulk_head = new_head;
  }

  [[nodiscard]] std::uint64_t MergeSortBulkList(std::uint64_t list_head) noexcept {
    std::array<std::uint64_t, kMergeRunCount> sort_runs{};
    sort_runs.fill(kNoBulkOffset);
    while (list_head != kNoBulkOffset) {
      std::uint64_t run = list_head;
      list_head = BulkNext(run);
      SetBulkNext(run, kNoBulkOffset);

      std::size_t level = 0;
      while (sort_runs[level] != kNoBulkOffset) {
        run = MergeBulkRuns(sort_runs[level], run);
        sort_runs[level] = kNoBulkOffset;
        ++level;
        if (level == sort_runs.size()) {
          std::terminate();
        }
      }
      sort_runs[level] = run;
    }

    std::uint64_t sorted = kNoBulkOffset;
    for (std::uint64_t& run : sort_runs) {
      if (run == kNoBulkOffset) {
        continue;
      }
      sorted = sorted == kNoBulkOffset ? run : MergeBulkRuns(run, sorted);
      run = kNoBulkOffset;
    }
    return sorted;
  }

  [[nodiscard]] bool TryContiguousRadixSortBulk(std::uint64_t diff0,
                                                bool emit_sorted_array = false) noexcept {
    const std::size_t n = bulk_record_count;
    if (n < 256U || diff0 == 0U ||
        n > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) ||
        n > std::numeric_limits<std::size_t>::max() / (2U * sizeof(std::uint64_t) * 2U)) {
      return false;
    }
    const bool use_offset_array =
        emit_sorted_array && bulk_used <= std::numeric_limits<std::uint32_t>::max();
    struct BulkRadixItem {
      std::uint64_t key;
      std::uint64_t offset;
    };
    const std::size_t alloc_bytes = n * 2U * sizeof(BulkRadixItem);
    const std::size_t sorted_bytes = use_offset_array ? (n * sizeof(std::uint32_t)) : 0U;
    if (sorted_bytes > std::numeric_limits<std::size_t>::max() - alloc_bytes) {
      return false;
    }
    const std::size_t reserve_bytes = alloc_bytes + sorted_bytes;
    // Only use optional scratch when free headroom exists so sorting never force-spills sibling
    // temporary structures or poisons statement storage inside noexcept SortBulk().
    if (statement_state == nullptr ||
        temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return false;
    }
    const std::size_t retained =
        temporary_storage_detail::SorterStorageAccess::Retained(*statement_state);
    const std::size_t budget =
        temporary_storage_detail::SorterStorageAccess::Budget(*statement_state);
    if (retained > budget || reserve_bytes > budget - retained) {
      return false;
    }
    const auto reserved = Account().ReserveExcludingSelf(ByteCount{reserve_bytes});
    if (!reserved.has_value()) {
      return false;
    }
    try {
      // NOLINTNEXTLINE(modernize-avoid-c-arrays)
      auto raw = std::make_unique_for_overwrite<BulkRadixItem[]>(n * 2U);
      BulkRadixItem* src = raw.get();
      BulkRadixItem* dst = raw.get() + n;
      std::array<std::array<std::uint32_t, 256>, 8> hist{};
      std::array<unsigned, 8> shifts{};
      std::size_t pass_count = 0U;
      for (unsigned shift = 0U; shift < 64U; shift += 8U) {
        if (((diff0 >> shift) & 0xffU) != 0U) {
          shifts[pass_count++] = shift;
        }
      }
      std::byte* const base = bulk_memory.mutable_view().data();
      std::uint64_t cur = bulk_head;
      std::size_t idx = 0U;
      while (cur != kNoBulkOffset) {
        std::uint64_t next = kNoBulkOffset;
        std::uint64_t key = 0U;
        std::memcpy(&next, base + static_cast<std::size_t>(cur), sizeof(std::uint64_t));
        std::memcpy(&key, base + static_cast<std::size_t>(cur) + 24U, sizeof(std::uint64_t));
        src[idx] = BulkRadixItem{.key = key, .offset = cur};
        for (std::size_t p = 0U; p < pass_count; ++p) {
          ++hist[p][static_cast<std::size_t>((key >> shifts[p]) & 0xffU)];
        }
        ++idx;
        cur = next;
      }
      for (std::size_t p = 0U; p < pass_count; ++p) {
        std::uint32_t sum = 0U;
        auto& h = hist[p];
        for (std::size_t b = 0U; b < 256U; ++b) {
          const std::uint32_t c = h[b];
          h[b] = sum;
          sum += c;
        }
        const unsigned shift = shifts[p];
        for (std::size_t i = 0U; i < idx; ++i) {
          const BulkRadixItem item = src[i];
          const auto bucket = static_cast<std::size_t>((item.key >> shift) & 0xffU);
          dst[h[bucket]++] = item;
        }
        std::swap(src, dst);
      }
      if (idx == 0U) {
        bulk_head = kNoBulkOffset;
        bulk_tail = kNoBulkOffset;
        raw.reset();
        [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
        return true;
      }
      if (use_offset_array) {
        // NOLINTNEXTLINE(modernize-avoid-c-arrays)
        auto offsets = std::make_unique_for_overwrite<std::uint32_t[]>(idx);
        for (std::size_t i = 0U; i < idx; ++i) {
          offsets[i] = static_cast<std::uint32_t>(src[i].offset);
        }
        bulk_head = offsets[0];
        bulk_tail = kNoBulkOffset;
        bulk_sorted_offsets = std::move(offsets);
        bulk_sorted_count = idx;
        bulk_sorted_pos = 0U;
        entry_memory_bytes += sorted_bytes;
        raw.reset();
        [[maybe_unused]] const auto rel = Account().Release(ByteCount{alloc_bytes});
        return true;
      }
      bulk_head = src[0].offset;
      for (std::size_t i = 0U; i + 1U < idx; ++i) {
        std::memcpy(base + static_cast<std::size_t>(src[i].offset), &src[i + 1U].offset,
                    sizeof(std::uint64_t));
      }
      std::memcpy(base + static_cast<std::size_t>(src[idx - 1U].offset), &kNoBulkOffset,
                  sizeof(std::uint64_t));
      bulk_tail = kNoBulkOffset;
      raw.reset();
      [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
      return true;
    } catch (...) {
      [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
      return false;
    }
  }

  [[nodiscard]] bool TryCommonPrefixRadixSortBulk(bool produce_sorted_array) noexcept {
    const std::size_t n = bulk_record_count;
    if (n < 256U || !key0_is_binary ||
        n > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) ||
        n > std::numeric_limits<std::size_t>::max() / (2U * sizeof(std::uint64_t) * 2U)) {
      return false;
    }
    std::byte* const base = bulk_memory.mutable_view().data();
    const std::byte* ref_ptr = nullptr;
    std::size_t lcp = 0U;
    std::size_t min_len = std::numeric_limits<std::size_t>::max();
    std::size_t max_len = 0U;
    bool ref_is_text = false;
    bool first = true;
    for (std::uint64_t cur = bulk_head; cur != kNoBulkOffset;) {
      std::uint64_t next = kNoBulkOffset;
      std::uint64_t packed = 0U;
      std::memcpy(&next, base + static_cast<std::size_t>(cur), sizeof(std::uint64_t));
      std::memcpy(&packed, base + static_cast<std::size_t>(cur) + 8U, sizeof(std::uint64_t));
      const std::byte* p = nullptr;
      std::size_t len = 0U;
      bool is_text = false;
      if (!TryDecodeField0BytesHeader(base + static_cast<std::size_t>(cur) + kBulkHeaderSize,
                                      static_cast<std::size_t>(packed >> 8U), p, len, is_text)) {
        return false;
      }
      if (first) {
        ref_ptr = p;
        lcp = len;
        ref_is_text = is_text;
        first = false;
      } else {
        if (is_text != ref_is_text) {
          return false;
        }
        if (len < lcp) {
          lcp = len;
        }
        std::size_t i = 0U;
        while (i + 8U <= lcp) {
          std::uint64_t rw = 0U;
          std::uint64_t pw = 0U;
          std::memcpy(&rw, ref_ptr + i, 8U);
          std::memcpy(&pw, p + i, 8U);
          if (rw != pw) {
            break;
          }
          i += 8U;
        }
        while (i < lcp && ref_ptr[i] == p[i]) {
          ++i;
        }
        lcp = i;
      }
      min_len = std::min(min_len, len);
      max_len = std::max(max_len, len);
      cur = next;
    }
    if (first || max_len <= lcp) {
      return false;
    }
    const bool exact_key0 = (min_len == max_len) && (max_len <= lcp + 8U);
    const bool exact_full =
        exact_key0 && (descriptor.key_field_count == 1U ||
                       (descriptor.key_field_count == 2U && bulk_all_exact_key1));
    const bool key0_desc = descriptor.key_columns[0].direction() == IndexSortDirection::Descending;
    const bool use_offset_array = exact_full && produce_sorted_array &&
                                  bulk_used <= std::numeric_limits<std::uint32_t>::max();
    struct BulkRadixItem {
      std::uint64_t key;
      std::uint64_t offset;
    };
    const std::size_t alloc_bytes = n * 2U * sizeof(BulkRadixItem);
    const std::size_t sorted_bytes = use_offset_array ? (n * sizeof(std::uint32_t)) : 0U;
    if (sorted_bytes > std::numeric_limits<std::size_t>::max() - alloc_bytes) {
      return false;
    }
    const std::size_t reserve_bytes = alloc_bytes + sorted_bytes;
    if (statement_state == nullptr ||
        temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return false;
    }
    const std::size_t retained =
        temporary_storage_detail::SorterStorageAccess::Retained(*statement_state);
    const std::size_t budget =
        temporary_storage_detail::SorterStorageAccess::Budget(*statement_state);
    if (retained > budget || reserve_bytes > budget - retained) {
      return false;
    }
    const auto reserved = Account().ReserveExcludingSelf(ByteCount{reserve_bytes});
    if (!reserved.has_value()) {
      return false;
    }
    try {
      // NOLINTNEXTLINE(modernize-avoid-c-arrays)
      auto raw = std::make_unique_for_overwrite<BulkRadixItem[]>(n * 2U);
      if (exact_full && descriptor.key_field_count == 2U && !bulk_key1_nondecreasing) {
        const std::uint64_t diff1 = bulk_key1_or ^ bulk_key1_and;
        for (unsigned shift = 0U; shift < 64U; shift += 8U) {
          if (((diff1 >> shift) & 0xffU) != 0U) {
            RadixPassBulk(BulkHeaderField::Key1Prefix, shift);
          }
        }
      }
      BulkRadixItem* src = raw.get();
      BulkRadixItem* dst = raw.get() + n;
      std::uint64_t key_or = 0U;
      std::uint64_t key_and = ~std::uint64_t{0U};
      std::size_t idx = 0U;
      for (std::uint64_t cur = bulk_head; cur != kNoBulkOffset;) {
        std::uint64_t next = kNoBulkOffset;
        std::uint64_t packed = 0U;
        std::memcpy(&next, base + static_cast<std::size_t>(cur), sizeof(std::uint64_t));
        std::memcpy(&packed, base + static_cast<std::size_t>(cur) + 8U, sizeof(std::uint64_t));
        const std::byte* p = nullptr;
        std::size_t len = 0U;
        bool is_text = false;
        [[maybe_unused]] const bool ok =
            TryDecodeField0BytesHeader(base + static_cast<std::size_t>(cur) + kBulkHeaderSize,
                                       static_cast<std::size_t>(packed >> 8U), p, len, is_text);
        std::uint64_t suffix = PackBytesPrefix8(p + lcp, len - lcp);
        if (key0_desc) {
          suffix = ~suffix;
        }
        src[idx++] = BulkRadixItem{.key = suffix, .offset = cur};
        key_or |= suffix;
        key_and &= suffix;
        cur = next;
      }
      const std::uint64_t sdiff = key_or ^ key_and;
      if (sdiff == 0U && !exact_full) {
        raw.reset();
        [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
        return false;
      }
      std::array<std::array<std::uint32_t, 256>, 8> hist{};
      std::array<unsigned, 8> shifts{};
      std::size_t pass_count = 0U;
      for (unsigned shift = 0U; shift < 64U; shift += 8U) {
        if (((sdiff >> shift) & 0xffU) != 0U) {
          shifts[pass_count++] = shift;
        }
      }
      for (std::size_t i = 0U; i < idx; ++i) {
        const std::uint64_t k = src[i].key;
        for (std::size_t p = 0U; p < pass_count; ++p) {
          ++hist[p][static_cast<std::size_t>((k >> shifts[p]) & 0xffU)];
        }
      }
      for (std::size_t p = 0U; p < pass_count; ++p) {
        std::uint32_t sum = 0U;
        auto& h = hist[p];
        for (std::size_t b = 0U; b < 256U; ++b) {
          const std::uint32_t c = h[b];
          h[b] = sum;
          sum += c;
        }
        const unsigned shift = shifts[p];
        for (std::size_t i = 0U; i < idx; ++i) {
          const BulkRadixItem item = src[i];
          const auto bucket = static_cast<std::size_t>((item.key >> shift) & 0xffU);
          dst[h[bucket]++] = item;
        }
        std::swap(src, dst);
      }
      if (use_offset_array) {
        // NOLINTNEXTLINE(modernize-avoid-c-arrays)
        auto offsets = std::make_unique_for_overwrite<std::uint32_t[]>(idx);
        for (std::size_t i = 0U; i < idx; ++i) {
          offsets[i] = static_cast<std::uint32_t>(src[i].offset);
        }
        bulk_head = offsets[0];
        bulk_tail = kNoBulkOffset;
        bulk_sorted_offsets = std::move(offsets);
        bulk_sorted_count = idx;
        bulk_sorted_pos = 0U;
        entry_memory_bytes += sorted_bytes;
        raw.reset();
        [[maybe_unused]] const auto rel = Account().Release(ByteCount{alloc_bytes});
        return true;
      }
      if (exact_full) {
        bulk_head = src[0].offset;
        for (std::size_t i = 0U; i + 1U < idx; ++i) {
          std::memcpy(base + static_cast<std::size_t>(src[i].offset), &src[i + 1U].offset,
                      sizeof(std::uint64_t));
        }
        std::memcpy(base + static_cast<std::size_t>(src[idx - 1U].offset), &kNoBulkOffset,
                    sizeof(std::uint64_t));
        bulk_tail = kNoBulkOffset;
        raw.reset();
        [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
        return true;
      }
      // Monotonic partition: refine only tied suffix buckets via MergeSortBulkList.
      std::uint64_t new_head = kNoBulkOffset;
      std::uint64_t new_tail = kNoBulkOffset;
      std::size_t i = 0U;
      while (i < idx) {
        const std::uint64_t bucket_key = src[i].key;
        std::size_t j = i + 1U;
        while (j < idx && src[j].key == bucket_key) {
          ++j;
        }
        std::uint64_t group_head = src[i].offset;
        std::uint64_t group_tail = src[j - 1U].offset;
        for (std::size_t k = i; k + 1U < j; ++k) {
          std::memcpy(base + static_cast<std::size_t>(src[k].offset), &src[k + 1U].offset,
                      sizeof(std::uint64_t));
        }
        std::memcpy(base + static_cast<std::size_t>(group_tail), &kNoBulkOffset,
                    sizeof(std::uint64_t));
        if (j - i >= 2U) {
          group_head = MergeSortBulkList(group_head);
          group_tail = group_head;
          std::uint64_t p = kNoBulkOffset;
          std::memcpy(&p, base + static_cast<std::size_t>(group_tail), sizeof(std::uint64_t));
          while (p != kNoBulkOffset) {
            group_tail = p;
            std::memcpy(&p, base + static_cast<std::size_t>(group_tail), sizeof(std::uint64_t));
          }
        }
        if (new_head == kNoBulkOffset) {
          new_head = group_head;
        } else {
          std::memcpy(base + static_cast<std::size_t>(new_tail), &group_head,
                      sizeof(std::uint64_t));
        }
        new_tail = group_tail;
        i = j;
      }
      bulk_head = new_head;
      bulk_tail = kNoBulkOffset;
      raw.reset();
      [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
      return true;
    } catch (...) {
      [[maybe_unused]] const auto rel = Account().Release(ByteCount{reserve_bytes});
      return false;
    }
  }

  void SortBulk(bool produce_sorted_array = false) noexcept {
    const std::uint64_t diff0 = bulk_key0_or ^ bulk_key0_and;
    const bool radix_eligible = bulk_record_count >= 64U && bulk_all_exact_key0 &&
                                (descriptor.key_field_count == 1U ||
                                 (descriptor.key_field_count == 2U && bulk_all_exact_key1));
    if (radix_eligible) {
      if (descriptor.key_field_count == 2U && !bulk_key1_nondecreasing) {
        const std::uint64_t diff1 = bulk_key1_or ^ bulk_key1_and;
        for (unsigned shift = 0U; shift < 64U; shift += 8U) {
          if (((diff1 >> shift) & 0xffU) != 0U) {
            RadixPassBulk(BulkHeaderField::Key1Prefix, shift);
          }
        }
      }
      if (TryContiguousRadixSortBulk(diff0, produce_sorted_array)) {
        return;
      }
      for (unsigned shift = 0U; shift < 64U; shift += 8U) {
        if (((diff0 >> shift) & 0xffU) != 0U) {
          RadixPassBulk(BulkHeaderField::Key0Prefix, shift);
        }
      }
      bulk_tail = kNoBulkOffset;
      return;
    }
    if (bulk_record_count >= 256U && diff0 == 0U && key0_is_binary &&
        TryCommonPrefixRadixSortBulk(produce_sorted_array)) {
      return;
    }
    if (bulk_record_count >= 256U && diff0 != 0U && TryContiguousRadixSortBulk(diff0)) {
      std::byte* const base = bulk_memory.mutable_view().data();
      std::uint64_t new_head = kNoBulkOffset;
      std::uint64_t new_tail = kNoBulkOffset;
      std::uint64_t cur = bulk_head;
      while (cur != kNoBulkOffset) {
        std::uint64_t k0 = 0U;
        std::memcpy(&k0, base + static_cast<std::size_t>(cur) + 24U, sizeof(std::uint64_t));
        std::uint64_t group_head = cur;
        std::uint64_t group_tail = cur;
        std::size_t group_len = 1U;
        std::uint64_t next = kNoBulkOffset;
        std::memcpy(&next, base + static_cast<std::size_t>(cur), sizeof(std::uint64_t));
        while (next != kNoBulkOffset) {
          std::uint64_t nk0 = 0U;
          std::memcpy(&nk0, base + static_cast<std::size_t>(next) + 24U, sizeof(std::uint64_t));
          if (nk0 != k0) {
            break;
          }
          group_tail = next;
          ++group_len;
          std::memcpy(&next, base + static_cast<std::size_t>(next), sizeof(std::uint64_t));
        }
        std::memcpy(base + static_cast<std::size_t>(group_tail), &kNoBulkOffset,
                    sizeof(std::uint64_t));
        if (group_len >= 2U) {
          group_head = MergeSortBulkList(group_head);
          group_tail = group_head;
          std::uint64_t p = kNoBulkOffset;
          std::memcpy(&p, base + static_cast<std::size_t>(group_tail), sizeof(std::uint64_t));
          while (p != kNoBulkOffset) {
            group_tail = p;
            std::memcpy(&p, base + static_cast<std::size_t>(group_tail), sizeof(std::uint64_t));
          }
        }
        if (new_head == kNoBulkOffset) {
          new_head = group_head;
        } else {
          std::memcpy(base + static_cast<std::size_t>(new_tail), &group_head,
                      sizeof(std::uint64_t));
        }
        new_tail = group_tail;
        cur = next;
      }
      bulk_head = new_head;
      bulk_tail = kNoBulkOffset;
      return;
    }
    bulk_head = MergeSortBulkList(bulk_head);
    bulk_tail = kNoBulkOffset;
  }

  void Sort(bool produce_sorted_array = false) noexcept {
    if (UsesBulkArena()) {
      SortBulk(produce_sorted_array);
      return;
    }
    std::array<Run, kMergeRunCount> sort_runs;
    while (head != nullptr) {
      Run run = std::move(head);
      head = std::move(run->next);
      run->next.reset();

      std::size_t level = 0;
      while (sort_runs[level] != nullptr) {
        run = MergeRuns(std::move(sort_runs[level]), std::move(run));
        ++level;
        if (level == sort_runs.size()) {
          std::terminate();
        }
      }
      sort_runs[level] = std::move(run);
    }

    Run sorted;
    for (Run& run : sort_runs) {
      if (run == nullptr) {
        continue;
      }
      sorted = sorted == nullptr ? std::move(run) : MergeRuns(std::move(run), std::move(sorted));
    }
    head = std::move(sorted);
    tail = nullptr;
  }

  [[nodiscard]] Result<std::uint64_t> CurrentRunStorageSize() const {
    std::uint64_t total = 0;
    if (UsesBulkArena()) {
      for (std::uint64_t offset = bulk_head; offset != kNoBulkOffset; offset = BulkNext(offset)) {
        auto size = RecordStorageSize(BulkRecord(offset));
        if (!size.has_value()) {
          return std::unexpected(std::move(size.error()));
        }
        if (*size > std::numeric_limits<std::uint64_t>::max() - total) {
          return std::unexpected(Error::TooLarge("PMA run size overflows"));
        }
        total += *size;
      }
      return total;
    }
    for (const Entry* entry = head.get(); entry != nullptr; entry = entry->next.get()) {
      auto size = RecordStorageSize(entry->encoded());
      if (!size.has_value()) {
        return std::unexpected(std::move(size.error()));
      }
      if (*size > std::numeric_limits<std::uint64_t>::max() - total) {
        return std::unexpected(Error::TooLarge("PMA run size overflows"));
      }
      total += *size;
    }
    return total;
  }

  [[nodiscard]] ByteCount PmaIoChunkSize() const noexcept {
    const std::size_t page =
        temporary_storage_detail::SorterStorageAccess::SorterPageSize(*statement_state).value();
    const std::size_t budget =
        temporary_storage_detail::SorterStorageAccess::Budget(*statement_state);
    if (page == 0U || budget < (256U << 10U)) {
      return ByteCount{page};
    }
    const std::size_t target = std::min<std::size_t>(32768U, budget / 64U);
    const std::size_t aligned = (target / page) * page;
    return ByteCount{std::max(page, aligned)};
  }

  void AppendRun(std::unique_ptr<PmaRun> run) noexcept {
    PmaRun* inserted = run.get();
    if (run_tail == nullptr) {
      runs = std::move(run);
    } else {
      run_tail->next = std::move(run);
    }
    run_tail = inserted;
    ++run_count;
  }

  [[nodiscard]] Result<void> SpillCurrentRun() {
    if (!HasActiveRun()) {
      return std::unexpected(Error::Misuse("cannot spill an empty sorter run"));
    }
    if (next_run_ordinal == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(Error::TooLarge("temporary sorter run ordinal is exhausted"));
    }
    auto size = CurrentRunStorageSize();
    if (!size.has_value()) {
      return std::unexpected(std::move(size.error()));
    }
    auto prepared = PreparePmaRun(ByteCount{entry_memory_bytes}, next_run_ordinal);
    if (!prepared.has_value() && prepared.error().code() == ErrorCode::TooLarge && run_count > 1U) {
      auto merged = BuildMergeLevels(1U);
      if (!merged.has_value()) {
        return std::unexpected(std::move(merged.error()));
      }
      prepared = PreparePmaRun(ByteCount{entry_memory_bytes}, next_run_ordinal);
    }
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }

    Sort();
    auto extent = temporary_storage_detail::SorterStorageAccess::AllocateSorterExtent(
        *statement_state, *size, sorter_ordinal, next_run_ordinal);
    if (!extent.has_value()) {
      return std::unexpected(std::move(extent.error()));
    }
    prepared->run->extent = std::move(*extent);
    auto writer = PmaWriter::Create(prepared->run->extent, Account(), PmaIoChunkSize());
    if (!writer.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(writer.error()));
    }
    if (UsesBulkArena()) {
      for (std::uint64_t offset = bulk_head; offset != kNoBulkOffset; offset = BulkNext(offset)) {
        auto written = writer->WriteRecord(BulkRecord(offset));
        if (!written.has_value()) {
          MarkFailed();
          return std::unexpected(std::move(written.error()));
        }
      }
    } else {
      for (const Entry* entry = head.get(); entry != nullptr; entry = entry->next.get()) {
        auto written = writer->WriteRecord(entry->encoded());
        if (!written.has_value()) {
          MarkFailed();
          return std::unexpected(std::move(written.error()));
        }
      }
    }
    auto finished = writer->Finish();
    if (!finished.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(finished.error()));
    }
    if (prepared->reserved_bytes > std::numeric_limits<std::size_t>::max() - entry_memory_bytes) {
      std::terminate();
    }
    const std::size_t retained_owner_bytes = entry_memory_bytes + prepared->reserved_bytes;
    if (retained_owner_bytes < sizeof(PmaRun)) {
      std::terminate();
    }
    std::unique_ptr<PmaRun> run = prepared->Commit();
    const std::size_t released_bytes = retained_owner_bytes - sizeof(PmaRun);
    AppendRun(std::move(run));
    ++next_run_ordinal;
    DestroyListWithoutAccounting();
    run_memory_bytes += sizeof(PmaRun);
    if (released_bytes != 0U) {
      const auto released = Account().Release(ByteCount{released_bytes});
      if (!released.has_value()) {
        std::terminate();
      }
    }
    spilled = true;
    return {};
  }

  [[nodiscard]] Result<void> SpillDirect(ByteView record) {
    if (next_run_ordinal == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(Error::TooLarge("temporary sorter run ordinal is exhausted"));
    }
    auto prepared = PreparePmaRun(ByteCount{0}, next_run_ordinal);
    if (!prepared.has_value() && prepared.error().code() == ErrorCode::TooLarge && run_count > 1U) {
      auto merged = BuildMergeLevels(1U);
      if (!merged.has_value()) {
        return std::unexpected(std::move(merged.error()));
      }
      prepared = PreparePmaRun(ByteCount{0}, next_run_ordinal);
    }
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }

    auto size = RecordStorageSize(record);
    if (!size.has_value()) {
      return std::unexpected(std::move(size.error()));
    }
    auto extent = temporary_storage_detail::SorterStorageAccess::AllocateSorterExtent(
        *statement_state, *size, sorter_ordinal, next_run_ordinal);
    if (!extent.has_value()) {
      return std::unexpected(std::move(extent.error()));
    }
    prepared->run->extent = std::move(*extent);
    auto writer = PmaWriter::Create(prepared->run->extent, Account(), PmaIoChunkSize());
    if (!writer.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(writer.error()));
    }
    auto written = writer->WriteRecord(record);
    if (!written.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(written.error()));
    }
    auto finished = writer->Finish();
    if (!finished.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(finished.error()));
    }
    std::unique_ptr<PmaRun> run = prepared->Commit();
    AppendRun(std::move(run));
    run_memory_bytes += sizeof(PmaRun);
    ++next_run_ordinal;
    ++count;
    spilled = true;
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<PmaRun>> MergeGroup(std::span<PmaRun* const> group) {
    std::uint64_t size = 0;
    for (const PmaRun* run : group) {
      if (run->extent.size() > std::numeric_limits<std::uint64_t>::max() - size) {
        return std::unexpected(Error::TooLarge("merged PMA extent size overflows"));
      }
      size += run->extent.size();
    }
    auto prepared = PreparePmaRun(ByteCount{sizeof(PmaRun)}, group.front()->ordinal);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    auto output = temporary_storage_detail::SorterStorageAccess::AllocateSorterExtent(
        *statement_state, size, sorter_ordinal, group.front()->ordinal);
    if (!output.has_value()) {
      return std::unexpected(std::move(output.error()));
    }
    prepared->run->extent = std::move(*output);
    auto writer = PmaWriter::Create(prepared->run->extent, Account(), PmaIoChunkSize());
    if (!writer.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(writer.error()));
    }
    auto cursor = MergeCursor::Create(group.front()->extent.file(), group, descriptor, Account(),
                                      PmaIoChunkSize(), PmaMemoryUse::Spill);
    if (!cursor.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(cursor.error()));
    }
    while (!(*cursor)->empty()) {
      auto written = writer->WriteRecord((*cursor)->current().encoded());
      if (!written.has_value()) {
        MarkFailed();
        return std::unexpected(std::move(written.error()));
      }
      auto advanced = (*cursor)->Next();
      if (!advanced.has_value()) {
        MarkFailed();
        return std::unexpected(std::move(advanced.error()));
      }
    }
    auto finished = writer->Finish();
    if (!finished.has_value()) {
      MarkFailed();
      return std::unexpected(std::move(finished.error()));
    }
    return prepared->Commit();
  }

  [[nodiscard]] Result<void> BuildMergeLevels(std::size_t target_run_count = kMergeFanIn) {
    if (target_run_count == 0U || target_run_count > kMergeFanIn) {
      return std::unexpected(Error::Misuse("temporary sorter merge target is invalid"));
    }
    while (run_count > target_run_count) {
      const std::size_t old_count = run_count;
      std::unique_ptr<PmaRun> input = std::move(runs);
      run_tail = nullptr;
      std::unique_ptr<PmaRun> output;
      PmaRun* output_tail = nullptr;
      std::size_t output_count = 0;

      while (input != nullptr) {
        std::array<PmaRun*, kMergeFanIn> group{};
        std::size_t group_count = 0;
        PmaRun* scan = input.get();
        while (scan != nullptr && group_count < kMergeFanIn) {
          group[group_count++] = scan;
          scan = scan->next.get();
        }
        auto merged = MergeGroup(std::span<PmaRun* const>{group}.first(group_count));
        if (!merged.has_value()) {
          return std::unexpected(std::move(merged.error()));
        }

        const std::unique_ptr<PmaRun> consumed = std::move(input);
        PmaRun* consumed_tail = consumed.get();
        for (std::size_t index = 1; index < group_count; ++index) {
          consumed_tail = consumed_tail->next.get();
        }
        input = std::move(consumed_tail->next);
        consumed_tail->next.reset();

        PmaRun* inserted = merged->get();
        if (output_tail == nullptr) {
          output = std::move(*merged);
        } else {
          output_tail->next = std::move(*merged);
        }
        output_tail = inserted;
        ++output_count;
      }

      runs = std::move(output);
      run_tail = output_tail;
      run_count = output_count;
      const std::size_t released_nodes = old_count - output_count;
      const std::size_t released_bytes = released_nodes * sizeof(PmaRun);
      if (released_bytes > run_memory_bytes) {
        std::terminate();
      }
      run_memory_bytes -= released_bytes;
      if (released_bytes != 0U) {
        const auto released = Account().Release(ByteCount{released_bytes});
        if (!released.has_value()) {
          std::terminate();
        }
      }
      ++merge_levels;
    }
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<MergeCursor>> CreateFinalMerge() {
    std::array<PmaRun*, kMergeFanIn> group{};
    std::size_t index = 0;
    for (PmaRun* run = runs.get(); run != nullptr; run = run->next.get()) {
      if (index == group.size()) {
        return std::unexpected(Error::Internal("final PMA merge exceeds its fan-in"));
      }
      group[index++] = run;
    }
    if (index == 0U) {
      return std::unexpected(Error::Internal("final PMA merge has no runs"));
    }
    return MergeCursor::Create(runs->extent.file(), std::span<PmaRun* const>{group}.first(index),
                               descriptor, Account(), PmaIoChunkSize(), PmaMemoryUse::Drain);
  }

  RecordSorterDescriptor descriptor;
  temporary_storage_detail::StatementState* statement_state;
  ByteCount memory_threshold;
  std::uint64_t sorter_ordinal;
  std::optional<TemporaryMemoryAccount> memory_account;
  Run head;
  Entry* tail = nullptr;
  Entry* current = nullptr;
  ByteBuffer bulk_memory;
  ByteView bulk_view{};
  std::size_t bulk_used = 0;
  std::size_t bulk_charged_bytes = 0;
  std::uint64_t bulk_head = kNoBulkOffset;
  std::uint64_t bulk_tail = kNoBulkOffset;
  std::uint64_t bulk_current = kNoBulkOffset;
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  std::unique_ptr<std::uint32_t[]> bulk_sorted_offsets;
  std::size_t bulk_sorted_count = 0U;
  std::size_t bulk_sorted_pos = 0U;
  std::size_t bulk_record_count = 0U;
  std::uint64_t bulk_last_key1 = 0U;
  std::uint64_t bulk_key0_or = 0U;
  std::uint64_t bulk_key0_and = ~std::uint64_t{0U};
  std::uint64_t bulk_key1_or = 0U;
  std::uint64_t bulk_key1_and = ~std::uint64_t{0U};
  std::size_t count = 0;
  std::size_t entry_memory_bytes = 0;
  std::unique_ptr<PmaRun> runs;
  PmaRun* run_tail = nullptr;
  std::size_t run_count = 0;
  std::size_t run_memory_bytes = 0;
  std::uint64_t next_run_ordinal = 0;
  std::size_t merge_levels = 0;
  std::unique_ptr<MergeCursor> merge;
  bool key0_is_binary = false;
  bool key1_is_binary = false;
  bool bulk_all_exact_key0 = true;
  bool bulk_all_exact_key1 = true;
  bool bulk_key1_nondecreasing = true;
  bool spilled = false;
  RecordSorterState state = RecordSorterState::Writing;
};

std::string_view RecordSorterStateName(RecordSorterState state) noexcept {
  switch (state) {
    case RecordSorterState::Writing:
      return "writing";
    case RecordSorterState::Positioned:
      return "positioned";
    case RecordSorterState::Exhausted:
      return "exhausted";
    case RecordSorterState::Closed:
      return "closed";
  }
  return "unknown";
}

RecordSorter::RecordSorter(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

RecordSorter::RecordSorter(RecordSorter&&) noexcept = default;

RecordSorter& RecordSorter::operator=(RecordSorter&&) noexcept = default;

RecordSorter::~RecordSorter() = default;

Result<RecordSorter> RecordSorter::Create(const RecordSorterDescriptor& descriptor,
                                          StatementTemporaryStorage& storage) {
  auto validated = ValidateRecordSorterDescriptor(descriptor);
  if (!validated.has_value()) {
    return std::unexpected(std::move(validated.error()));
  }
  try {
    temporary_storage_detail::StatementState& state =
        temporary_storage_detail::StatementStorageAccess::State(storage);
    auto ordinal = temporary_storage_detail::SorterStorageAccess::AllocateSorterOrdinal(state);
    if (!ordinal.has_value()) {
      return std::unexpected(std::move(ordinal.error()));
    }
    auto impl = std::make_unique<Impl>(descriptor, state, storage.memory_budget(), *ordinal);
    Result<TemporaryMemoryAccount> account = storage.file_spill_enabled()
                                                 ? storage.RegisterMemoryOwner(*impl)
                                                 : storage.RegisterMemoryOwner();
    if (!account.has_value()) {
      return std::unexpected(std::move(account.error()));
    }
    impl->memory_account.emplace(std::move(*account));
    return RecordSorter{std::move(impl)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool RecordSorter::valid() const noexcept { return impl_ != nullptr; }

RecordSorterState RecordSorter::state() const noexcept {
  return impl_ == nullptr ? RecordSorterState::Closed : impl_->state;
}

std::size_t RecordSorter::record_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->count;
}

ByteCount RecordSorter::memory_usage() const noexcept {
  return impl_ == nullptr ? ByteCount{0} : impl_->Account().retained_bytes();
}

bool RecordSorter::has_spilled() const noexcept { return impl_ != nullptr && impl_->spilled; }

std::size_t RecordSorter::spilled_run_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->run_count;
}

std::size_t RecordSorter::merge_level_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->merge_levels;
}

bool RecordSorter::TryInsertInMemoryFast(std::span<const SqlValue> values) noexcept {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Writing ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state) ||
      values.size() != impl_->descriptor.field_count ||
      impl_->count == std::numeric_limits<std::size_t>::max()) [[unlikely]] {
    return false;
  }
  return impl_->TryInsertSmallBulk(values);
}

Status RecordSorter::Insert(std::span<const SqlValue> values) {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Writing) {
    return std::unexpected(
        Error::Misuse("records can only be inserted while the sorter is writing"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (values.size() != impl_->descriptor.field_count) {
    return std::unexpected(
        Error::Misuse("sorter record field count does not match the descriptor"));
  }
  if (impl_->count == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(Error::TooLarge("sorter record count is exhausted"));
  }
  if (impl_->TryInsertSmallBulk(values)) {
    return {};
  }
  auto layout = record_codec_detail::MeasureRecordLayout(values, impl_->descriptor.record_options);
  if (!layout.has_value()) {
    return std::unexpected(std::move(layout.error()));
  }

  auto cell_size = Impl::BulkCellSize(layout->encoded_size);
  if (!cell_size.has_value()) {
    return std::unexpected(std::move(cell_size.error()));
  }
  const bool file_spill = impl_->FileSpillEnabled();
  if (*cell_size > impl_->memory_threshold.value()) {
    if (!file_spill) {
      return std::unexpected(Error::TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    if (impl_->HasActiveRun()) {
      auto current_spill = impl_->SpillCurrentRun();
      if (!current_spill.has_value()) {
        Error error = std::move(current_spill.error());
        Close();
        return std::unexpected(std::move(error));
      }
    }
    auto encoded = EncodeRecord(values, impl_->descriptor.record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto spilled = impl_->SpillDirect(encoded->view());
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (impl_->bulk_used > impl_->memory_threshold.value() - *cell_size) {
    if (!file_spill) {
      return std::unexpected(Error::TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    auto current_spill = impl_->SpillCurrentRun();
    if (!current_spill.has_value()) {
      Error error = std::move(current_spill.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  auto inserted = impl_->InsertBulk(values, *layout);
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::TooLarge && file_spill) {
    auto reclaimed = impl_->ReclaimForBulkAdmission(*cell_size);
    if (!reclaimed.has_value()) {
      Error error = std::move(reclaimed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    inserted = impl_->InsertBulk(values, *layout);
  }
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::TooLarge && file_spill) {
    auto encoded = EncodeRecord(values, impl_->descriptor.record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto spilled = impl_->SpillDirect(encoded->view());
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (!inserted.has_value()) {
    Error error = std::move(inserted.error());
    if ((!file_spill && error.code() == ErrorCode::OutOfMemory) ||
        temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
      Close();
    }
    return std::unexpected(std::move(error));
  }
  return {};
}

Status RecordSorter::Insert(ByteBuffer record) { return InsertEncoded(record.view()); }

Status RecordSorter::InsertEncoded(ByteView record) {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Writing) {
    return std::unexpected(
        Error::Misuse("records can only be inserted while the sorter is writing"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  auto view = RecordView::Parse(record, impl_->descriptor.record_options);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  if (view->field_count() != impl_->descriptor.field_count) {
    return std::unexpected(
        Error::Misuse("sorter record field count does not match the descriptor"));
  }
  if (impl_->count == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(Error::TooLarge("sorter record count is exhausted"));
  }
  const std::size_t record_bytes = record.size();
  const bool file_spill = impl_->FileSpillEnabled();

  auto cell_size = Impl::BulkCellSize(record_bytes);
  if (!cell_size.has_value()) {
    return std::unexpected(std::move(cell_size.error()));
  }
  if (*cell_size > impl_->memory_threshold.value()) {
    if (!file_spill) {
      return std::unexpected(Error::TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    if (impl_->HasActiveRun()) {
      auto current_spill = impl_->SpillCurrentRun();
      if (!current_spill.has_value()) {
        Error error = std::move(current_spill.error());
        Close();
        return std::unexpected(std::move(error));
      }
    }
    auto spilled = impl_->SpillDirect(record);
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (impl_->bulk_used > impl_->memory_threshold.value() - *cell_size) {
    if (!file_spill) {
      return std::unexpected(Error::TooLarge("sorter memory threshold exceeded in memory mode"));
    }
    auto current_spill = impl_->SpillCurrentRun();
    if (!current_spill.has_value()) {
      Error error = std::move(current_spill.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  const auto captured_layout = record_codec_detail::ValidatedRecordAccess::Capture(*view);
  auto inserted = impl_->PublishBulkRecord(record, captured_layout, *view);
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::TooLarge && file_spill) {
    auto reclaimed = impl_->ReclaimForBulkAdmission(*cell_size);
    if (!reclaimed.has_value()) {
      Error error = std::move(reclaimed.error());
      Close();
      return std::unexpected(std::move(error));
    }
    inserted = impl_->PublishBulkRecord(record, captured_layout, *view);
  }
  if (!inserted.has_value() && inserted.error().code() == ErrorCode::TooLarge && file_spill) {
    auto spilled = impl_->SpillDirect(record);
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
    return {};
  }
  if (!inserted.has_value()) {
    Error error = std::move(inserted.error());
    if ((!file_spill && error.code() == ErrorCode::OutOfMemory) ||
        temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
      Close();
    }
    return std::unexpected(std::move(error));
  }
  return {};
}

Status RecordSorter::Rewind() {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Writing) {
    return std::unexpected(Error::Misuse("sorter rewind requires the writing state"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  if (impl_->runs == nullptr) {
    impl_->Sort(/*produce_sorted_array=*/true);
    if (impl_->UsesBulkArena()) {
      impl_->bulk_current = impl_->bulk_head;
      impl_->state = impl_->bulk_current == Impl::kNoBulkOffset ? RecordSorterState::Exhausted
                                                                : RecordSorterState::Positioned;
    } else {
      impl_->current = impl_->head.get();
      impl_->state =
          impl_->current == nullptr ? RecordSorterState::Exhausted : RecordSorterState::Positioned;
    }
    return {};
  }

  if (impl_->HasActiveRun()) {
    auto spilled = impl_->SpillCurrentRun();
    if (!spilled.has_value()) {
      Error error = std::move(spilled.error());
      Close();
      return std::unexpected(std::move(error));
    }
  }
  auto levels = impl_->BuildMergeLevels();
  if (!levels.has_value()) {
    Error error = std::move(levels.error());
    Close();
    return std::unexpected(std::move(error));
  }
  // Final merge buffers may trigger statement pressure. The published runs
  // must not be rewritten while their pointers seed the merge cursor.
  impl_->state = RecordSorterState::Positioned;
  auto merge = impl_->CreateFinalMerge();
  if (!merge.has_value()) {
    Error error = std::move(merge.error());
    if (error.code() != ErrorCode::OutOfMemory && error.code() != ErrorCode::TooLarge &&
        error.code() != ErrorCode::Misuse) {
      impl_->MarkFailed();
    }
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->merge = std::move(*merge);
  if (impl_->merge->empty()) {
    impl_->merge.reset();
    impl_->ClearRuns();
    impl_->state = RecordSorterState::Exhausted;
  } else {
    impl_->state = RecordSorterState::Positioned;
  }
  return {};
}

Result<RecordView> RecordSorter::current_record() const {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Positioned) {
    return std::unexpected(Error::Misuse("sorter has no current record"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    return std::unexpected(std::move(usable.error()));
  }
  if (impl_->merge != nullptr) {
    return impl_->merge->current();
  }
  if (impl_->UsesBulkArena()) {
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      return std::unexpected(Error::Misuse("sorter has no current record"));
    }
    return impl_->BulkView(impl_->bulk_current);
  }
  if (impl_->current == nullptr) {
    return std::unexpected(Error::Misuse("sorter has no current record"));
  }
  return impl_->current->view;
}

bool RecordSorter::TryBorrowCurrentBytes(ByteView& out) const noexcept {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Positioned ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
    return false;
  }
  if (impl_->merge != nullptr) {
    if (impl_->merge->empty()) {
      return false;
    }
    out = impl_->merge->current_bytes();
    return true;
  }
  if (impl_->UsesBulkArena()) {
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      return false;
    }
    out = impl_->BulkRecord(impl_->bulk_current);
    return true;
  }
  if (impl_->current == nullptr) {
    return false;
  }
  out = impl_->current->encoded();
  return true;
}

bool RecordSorter::TryNextInMemory(bool& advanced_out) noexcept {
  ByteView unused{};
  return TryNextInMemoryBytes(advanced_out, unused);
}

bool RecordSorter::TryNextInMemoryBytes(bool& advanced_out, ByteView& current_bytes_out) noexcept {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Positioned ||
      impl_->merge != nullptr ||
      temporary_storage_detail::StatementStorageAccess::Failed(*impl_->statement_state)) {
    return false;
  }
  if (impl_->current == nullptr) {
    if (!impl_->UsesBulkArena() || impl_->bulk_current == Impl::kNoBulkOffset) {
      return false;
    }
    if (impl_->bulk_sorted_offsets != nullptr) [[likely]] {
      if (++impl_->bulk_sorted_pos >= impl_->bulk_sorted_count) {
        impl_->bulk_current = Impl::kNoBulkOffset;
        impl_->state = RecordSorterState::Exhausted;
        advanced_out = false;
        current_bytes_out = {};
        return true;
      }
      impl_->bulk_current = impl_->bulk_sorted_offsets[impl_->bulk_sorted_pos];
      advanced_out = true;
      current_bytes_out = impl_->BulkRecord(impl_->bulk_current);
      return true;
    }
    impl_->bulk_current = impl_->BulkNext(impl_->bulk_current);
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      impl_->state = RecordSorterState::Exhausted;
      advanced_out = false;
      current_bytes_out = {};
      return true;
    }
    advanced_out = true;
    current_bytes_out = impl_->BulkRecord(impl_->bulk_current);
    return true;
  }
  impl_->current = impl_->current->next.get();
  if (impl_->current == nullptr) {
    impl_->state = RecordSorterState::Exhausted;
    advanced_out = false;
    current_bytes_out = {};
    return true;
  }
  advanced_out = true;
  current_bytes_out = impl_->current->encoded();
  return true;
}

Result<bool> RecordSorter::Next() {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Positioned) {
    return std::unexpected(Error::Misuse("sorter next requires a current record"));
  }
  if (impl_->merge != nullptr) {
    auto advanced = impl_->merge->Next();
    if (!advanced.has_value()) {
      Error error = std::move(advanced.error());
      if (error.code() != ErrorCode::OutOfMemory && error.code() != ErrorCode::TooLarge &&
          error.code() != ErrorCode::Misuse) {
        impl_->MarkFailed();
      }
      Close();
      return std::unexpected(std::move(error));
    }
    if (!*advanced) {
      impl_->merge.reset();
      impl_->ClearRuns();
      impl_->state = RecordSorterState::Exhausted;
    }
    return *advanced;
  }
  if (impl_->current == nullptr) {
    if (!impl_->UsesBulkArena() || impl_->bulk_current == Impl::kNoBulkOffset) {
      return std::unexpected(Error::Misuse("sorter next requires a current record"));
    }
    if (impl_->bulk_sorted_offsets != nullptr) {
      if (++impl_->bulk_sorted_pos >= impl_->bulk_sorted_count) {
        impl_->bulk_current = Impl::kNoBulkOffset;
        impl_->state = RecordSorterState::Exhausted;
        return false;
      }
      impl_->bulk_current = impl_->bulk_sorted_offsets[impl_->bulk_sorted_pos];
      return true;
    }
    impl_->bulk_current = impl_->BulkNext(impl_->bulk_current);
    if (impl_->bulk_current == Impl::kNoBulkOffset) {
      impl_->state = RecordSorterState::Exhausted;
      return false;
    }
    return true;
  }
  impl_->current = impl_->current->next.get();
  if (impl_->current == nullptr) {
    impl_->state = RecordSorterState::Exhausted;
    return false;
  }
  return true;
}

Result<std::weak_ordering> RecordSorter::CompareCurrent(const RecordView& record) const {
  if (impl_ == nullptr || impl_->state != RecordSorterState::Positioned) {
    return std::unexpected(Error::Misuse("sorter comparison requires a current record"));
  }
  auto current = current_record();
  if (!current.has_value()) {
    return std::unexpected(std::move(current.error()));
  }
  return CompareRecordPrefixes(*current, record, impl_->descriptor.key_columns);
}

Status RecordSorter::Reset() {
  if (impl_ == nullptr) {
    return std::unexpected(Error::Misuse("cannot reset a closed sorter"));
  }
  auto usable = impl_->CheckStorage();
  if (!usable.has_value()) {
    Error error = std::move(usable.error());
    Close();
    return std::unexpected(std::move(error));
  }
  impl_->ClearAll();
  impl_->state = RecordSorterState::Writing;
  return {};
}

void RecordSorter::Close() noexcept { impl_.reset(); }

Result<RecordSorter> StatementTemporaryStorage::CreateRecordSorter(
    const RecordSorterDescriptor& descriptor) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("statement temporary storage is invalid"));
  }
  return RecordSorter::Create(descriptor, *this);
}

}  // namespace modern_sqlite
