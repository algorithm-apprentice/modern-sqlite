#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "../format/record_codec_internal.hpp"
#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kMinimumPmaPageCount = 250;
constexpr std::size_t kMaximumPmaSize = 1U << 29U;

using temporary_storage_detail::IsValid;

}  // namespace

namespace temporary_storage_detail {

struct StatementState;

struct RelationRoot {
  // A retired writer's comparison references may have expired. Reuse only
  // calls root_page() and Clear(), which do not inspect comparison metadata,
  // before replacing the writer with freshly borrowed columns.
  std::optional<IndexBtreeWriter> writer;
  std::unique_ptr<RelationRoot> next;
};

struct RelationArena {
  RelationArena(std::optional<TemporaryFileLease> owned_file_lease,
                std::unique_ptr<BtreeDatabase> owned_database,
                BtreeWriteSession owned_session) noexcept
      : file_lease(std::move(owned_file_lease)),
        database(std::move(owned_database)),
        pager(&database->pager()),
        session(std::move(owned_session)) {}

  ~RelationArena() {
    while (retired_roots != nullptr) {
      std::unique_ptr<RelationRoot> next = std::move(retired_roots->next);
      retired_roots = std::move(next);
    }
  }

  std::optional<TemporaryFileLease> file_lease;
  std::unique_ptr<BtreeDatabase> database;
  Pager* pager;
  BtreeWriteSession session;
  std::unique_ptr<RelationRoot> retired_roots;
  std::size_t root_count = 0;
};

struct SorterExtentNode {
  std::uint64_t begin = 0;
  std::uint64_t size = 0;
  std::uint64_t sorter_ordinal = 0;
  std::uint64_t run_ordinal = 0;
  std::unique_ptr<SorterExtentNode> next;
};

struct SorterArena {
  SorterArena(TemporaryFileLease owned_file_lease, std::unique_ptr<File> owned_file) noexcept
      : file_lease(std::move(owned_file_lease)), file(std::move(owned_file)) {}

  ~SorterArena() {
    if (live_extents != 0U) {
      std::terminate();
    }
    while (free_extents != nullptr) {
      std::unique_ptr<SorterExtentNode> next = std::move(free_extents->next);
      free_extents = std::move(next);
    }
  }

  [[nodiscard]] Result<SorterExtentLease> Allocate(std::uint64_t size, std::uint64_t sorter_ordinal,
                                                   std::uint64_t run_ordinal) {
    if (size == 0U) {
      return std::unexpected(Error::Misuse("temporary sorter extent cannot be empty"));
    }
    std::unique_ptr<SorterExtentNode>* link = &free_extents;
    while (*link != nullptr && (*link)->size < size) {
      link = &((*link)->next);
    }

    std::unique_ptr<SorterExtentNode> extent;
    if (*link != nullptr && (*link)->size == size) {
      extent = std::move(*link);
      *link = std::move(extent->next);
      extent->next.reset();
      extent->sorter_ordinal = sorter_ordinal;
      extent->run_ordinal = run_ordinal;
    } else if (*link != nullptr) {
      try {
        extent = std::make_unique<SorterExtentNode>(SorterExtentNode{
            .begin = (*link)->begin,
            .size = size,
            .sorter_ordinal = sorter_ordinal,
            .run_ordinal = run_ordinal,
            .next = nullptr,
        });
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      }
      (*link)->begin += size;
      (*link)->size -= size;
      ++extent_node_count;
    } else {
      if (size > std::numeric_limits<std::uint64_t>::max() - high_water) {
        return std::unexpected(Error::TooLarge("temporary sorter file extent overflows"));
      }
      try {
        extent = std::make_unique<SorterExtentNode>(SorterExtentNode{
            .begin = high_water,
            .size = size,
            .sorter_ordinal = sorter_ordinal,
            .run_ordinal = run_ordinal,
            .next = nullptr,
        });
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      }
      high_water += size;
      ++extent_node_count;
    }
    ++live_extents;
    return SorterExtentLease{*this, std::move(extent)};
  }

  void Release(std::unique_ptr<SorterExtentNode> extent) noexcept {
    if (extent == nullptr || live_extents == 0U) {
      std::terminate();
    }
    extent->sorter_ordinal = 0;
    extent->run_ordinal = 0;
    SorterExtentNode* previous = nullptr;
    std::unique_ptr<SorterExtentNode>* link = &free_extents;
    while (*link != nullptr && (*link)->begin < extent->begin) {
      previous = link->get();
      link = &((*link)->next);
    }
    extent->next = std::move(*link);
    *link = std::move(extent);
    SorterExtentNode* current = link->get();

    if (current->next != nullptr && current->begin + current->size == current->next->begin) {
      std::unique_ptr<SorterExtentNode> next = std::move(current->next);
      current->size += next->size;
      current->next = std::move(next->next);
      --extent_node_count;
    }
    if (previous != nullptr && previous->begin + previous->size == current->begin) {
      previous->size += current->size;
      previous->next = std::move(current->next);
      --extent_node_count;
    }
    --live_extents;

    while (free_extents != nullptr) {
      std::unique_ptr<SorterExtentNode>* tail_link = &free_extents;
      while ((*tail_link)->next != nullptr) {
        tail_link = &((*tail_link)->next);
      }
      const SorterExtentNode* tail = tail_link->get();
      if (tail->begin + tail->size != high_water) {
        break;
      }
      high_water = tail->begin;
      tail_link->reset();
      --extent_node_count;
    }
  }

  TemporaryFileLease file_lease;
  std::unique_ptr<File> file;
  std::unique_ptr<SorterExtentNode> free_extents;
  std::uint64_t high_water = 0;
  std::size_t live_extents = 0;
  std::size_t extent_node_count = 0;
};

SorterExtentLease& SorterExtentLease::operator=(SorterExtentLease&& other) noexcept {
  if (this != &other) {
    Release();
    arena_ = std::exchange(other.arena_, nullptr);
    extent_ = std::move(other.extent_);
  }
  return *this;
}

SorterExtentLease::~SorterExtentLease() { Release(); }

File& SorterExtentLease::file() const noexcept {
  if (!valid() || arena_->file == nullptr) {
    std::terminate();
  }
  return *arena_->file;
}

std::uint64_t SorterExtentLease::begin() const noexcept {
  if (!valid()) {
    std::terminate();
  }
  return extent_->begin;
}

std::uint64_t SorterExtentLease::size() const noexcept {
  if (!valid()) {
    std::terminate();
  }
  return extent_->size;
}

void SorterExtentLease::Release() noexcept {
  if (arena_ != nullptr) {
    arena_->Release(std::move(extent_));
    arena_ = nullptr;
  }
}

struct MemoryRegistration {
  ~MemoryRegistration();

  // All links are borrowed; the account owns this registration.
  StatementState* state = nullptr;
  TemporaryStorageSpillTarget* target = nullptr;
  MemoryRegistration* previous = nullptr;
  MemoryRegistration* next = nullptr;
  std::size_t retained_bytes = 0;
  std::uint64_t ordinal = 0;
  bool spilling = false;
};

struct StatementState {
  StatementState(const TemporaryStorageFactory& owning_factory, ByteCount memory_limit) noexcept
      : factory(&owning_factory),
        budget(memory_limit.value()),
        file_spill(owning_factory.file_spill_enabled()) {}

  [[nodiscard]] ByteCount SorterPageSize() const noexcept { return factory->pager_->page_size(); }

  ~StatementState() {
    if (owners != nullptr || owner_count != 0U || live_relation_roots != 0U ||
        (sorter_arena != nullptr && sorter_arena->live_extents != 0U)) {
      std::terminate();
    }
    sorter_arena.reset();
    relation_arena.reset();
    if (live_files != 0U) {
      std::terminate();
    }
  }

  [[nodiscard]] Result<TemporaryMemoryAccount> Register(TemporaryStorageSpillTarget* target) {
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (next_ordinal == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(Error::TooLarge("temporary memory owner ordinal is exhausted"));
    }
    if (owner_count == std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::TooLarge("temporary memory owner registry is exhausted"));
    }
    try {
      auto registration = std::make_unique<MemoryRegistration>();
      registration->state = this;
      registration->target = target;
      registration->ordinal = next_ordinal++;
      registration->next = owners;
      if (owners != nullptr) {
        owners->previous = registration.get();
      }
      owners = registration.get();
      ++owner_count;
      return TemporaryMemoryAccount{std::move(registration)};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  void Unregister(MemoryRegistration& registration) noexcept {
    if (registration.state != this || registration.retained_bytes > retained) {
      std::terminate();
    }
    retained -= registration.retained_bytes;
    registration.retained_bytes = 0;
    if (registration.previous != nullptr) {
      registration.previous->next = registration.next;
    } else {
      owners = registration.next;
    }
    if (registration.next != nullptr) {
      registration.next->previous = registration.previous;
    }
    registration.previous = nullptr;
    registration.next = nullptr;
    registration.state = nullptr;
    if (owner_count == 0U) {
      std::terminate();
    }
    --owner_count;
  }

  [[nodiscard]] Status Reserve(MemoryRegistration& registration, std::size_t amount,
                               const MemoryRegistration* excluded = nullptr) {
    if (registration.state != this) {
      return std::unexpected(Error::Misuse("temporary memory account is detached"));
    }
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (amount == 0U) {
      return {};
    }
    if (amount > std::numeric_limits<std::size_t>::max() - registration.retained_bytes ||
        amount > std::numeric_limits<std::size_t>::max() - retained) {
      return std::unexpected(Error::TooLarge("temporary memory accounting overflowed"));
    }

    while (retained > budget || amount > budget - retained) {
      if (!file_spill) {
        return std::unexpected(Error::TooLarge("statement temporary memory budget exceeded"));
      }
      MemoryRegistration* selected = nullptr;
      std::size_t selected_reclaimable = 0;
      for (MemoryRegistration* candidate = owners; candidate != nullptr;
           candidate = candidate->next) {
        if (candidate->target == nullptr || candidate->spilling || candidate == excluded) {
          continue;
        }
        const std::size_t reclaimable = candidate->target->reclaimable_bytes().value();
        if (reclaimable > candidate->retained_bytes) {
          failed = true;
          return std::unexpected(
              Error::Internal("temporary spill target exceeds its retained memory"));
        }
        if (reclaimable == 0U) {
          continue;
        }
        if (selected == nullptr || reclaimable > selected_reclaimable ||
            (reclaimable == selected_reclaimable && candidate->ordinal < selected->ordinal)) {
          selected = candidate;
          selected_reclaimable = reclaimable;
        }
      }
      if (selected == nullptr) {
        return std::unexpected(Error::TooLarge("statement temporary memory budget exceeded"));
      }

      const std::size_t before = retained;
      selected->spilling = true;
      Status spilled = selected->target->SpillForPressure();
      selected->spilling = false;
      if (!spilled.has_value()) {
        failed = true;
        return std::unexpected(std::move(spilled.error()));
      }
      if (failed) {
        return std::unexpected(Error::Internal("statement temporary storage failed during spill"));
      }
      if (retained >= before) {
        failed = true;
        return std::unexpected(Error::Internal("temporary pressure spill released no memory"));
      }
    }

    registration.retained_bytes += amount;
    retained += amount;
    peak_retained = std::max(peak_retained, retained);
    MODERN_SQLITE_RECORD_AGGREGATE_MAXIMUM(instrumentation::AggregateWorkMetric::RetainedBytesPeak,
                                           retained);
    return {};
  }

  [[nodiscard]] Status Release(MemoryRegistration& registration, std::size_t amount) noexcept {
    if (registration.state != this) {
      return std::unexpected(Error::Misuse("temporary memory account is detached"));
    }
    if (amount > registration.retained_bytes || amount > retained) {
      return std::unexpected(Error::Misuse("temporary memory release exceeds retained bytes"));
    }
    registration.retained_bytes -= amount;
    retained -= amount;
    return {};
  }

  [[nodiscard]] Status ReserveWorkingSet(MemoryRegistration& registration, std::size_t amount) {
    if (registration.state != this) {
      return std::unexpected(Error::Misuse("temporary memory account is detached"));
    }
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (!file_spill) {
      return std::unexpected(
          Error::TooLarge("temporary working set exceeds the memory-mode budget"));
    }
    if (amount > std::numeric_limits<std::size_t>::max() - registration.retained_bytes ||
        amount > std::numeric_limits<std::size_t>::max() - retained) {
      return std::unexpected(Error::TooLarge("temporary working-set accounting overflowed"));
    }
    registration.retained_bytes += amount;
    retained += amount;
    peak_retained = std::max(peak_retained, retained);
    MODERN_SQLITE_RECORD_AGGREGATE_MAXIMUM(
        instrumentation::AggregateWorkMetric::WorkingSetBytesPeak, retained);
    return {};
  }

  [[nodiscard]] Result<TemporaryFileLease> AcquireFile() {
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (!file_spill) {
      return std::unexpected(Error::Misuse("temporary files are disabled in memory mode"));
    }
    if (live_files >= 2U) {
      return std::unexpected(Error::TooLarge("statement temporary file limit exceeded"));
    }
    ++live_files;
    peak_live_files = std::max(peak_live_files, live_files);
    MODERN_SQLITE_RECORD_AGGREGATE_MAXIMUM(instrumentation::AggregateWorkMetric::LiveFilesPeak,
                                           live_files);
    MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(
        instrumentation::AggregateWorkMetric::FileAcquisitions);
    return TemporaryFileLease{*this};
  }

  void ReleaseFile() noexcept {
    if (live_files == 0U) {
      std::terminate();
    }
    --live_files;
  }

  [[nodiscard]] Result<RelationArena*> EnsureRelationArena() {
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (relation_arena != nullptr) {
      return relation_arena.get();
    }

    const std::size_t page_size = factory->pager_->page_size().value();
    const std::size_t threshold_pages = 1U + (budget - 1U) / page_size;
    const std::size_t main_cache_pages =
        std::max<std::size_t>(1U, factory->pager_->cache_capacity_pages());
    const std::size_t cache_pages =
        file_spill ? std::max<std::size_t>(1U, std::min(main_cache_pages, threshold_pages))
                   : threshold_pages;
    std::optional<TemporaryFileLease> file_lease;
    std::unique_ptr<BtreeDatabase> database;
    if (file_spill) {
      auto acquired = AcquireFile();
      if (!acquired.has_value()) {
        failed = true;
        return std::unexpected(std::move(acquired.error()));
      }
      file_lease.emplace(std::move(*acquired));
      auto opened = BtreeDatabase::OpenEphemeral(
          *factory->vfs_, PagerOptions{
                              .empty_database_page_size = ByteCount{page_size},
                              .cache_capacity_pages = cache_pages,
                          });
      if (!opened.has_value()) {
        failed = true;
        return std::unexpected(std::move(opened.error()));
      }
      database = std::move(*opened);
    } else {
      auto opened = BtreeDatabase::OpenEphemeralMemory(
          *factory->vfs_, PagerOptions{
                              .empty_database_page_size = ByteCount{page_size},
                              .cache_capacity_pages = cache_pages,
                          });
      if (!opened.has_value()) {
        failed = true;
        return std::unexpected(std::move(opened.error()));
      }
      database = std::move(*opened);
    }
    Pager& pager = database->pager();
    auto begun_read = pager.BeginRead();
    if (!begun_read.has_value()) {
      failed = true;
      return std::unexpected(std::move(begun_read.error()));
    }
    auto begun_write = pager.BeginWrite();
    if (!begun_write.has_value()) {
      failed = true;
      return std::unexpected(std::move(begun_write.error()));
    }
    auto session = BtreeWriteSession::Open(*database);
    if (!session.has_value()) {
      failed = true;
      return std::unexpected(std::move(session.error()));
    }
    auto initialized = session->InitializeDatabase();
    if (!initialized.has_value()) {
      failed = true;
      return std::unexpected(std::move(initialized.error()));
    }
    try {
      relation_arena = std::make_unique<RelationArena>(std::move(file_lease), std::move(database),
                                                       std::move(*session));
      return relation_arena.get();
    } catch (const std::bad_alloc&) {
      failed = true;
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      failed = true;
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Result<std::unique_ptr<RelationRoot>> AcquireRelationRoot(
      IndexComparisonInfo comparison_info) {
    auto arena = EnsureRelationArena();
    if (!arena.has_value()) {
      return std::unexpected(std::move(arena.error()));
    }
    if (live_relation_roots == std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::TooLarge("live temporary relation root count is exhausted"));
    }

    std::unique_ptr<RelationRoot> root;
    if ((*arena)->retired_roots != nullptr) {
      root = std::move((*arena)->retired_roots);
      (*arena)->retired_roots = std::move(root->next);
      if (!root->writer.has_value()) {
        std::terminate();
      }
      auto cleared = root->writer->Clear();
      if (!cleared.has_value()) {
        failed = true;
        root->next = std::move((*arena)->retired_roots);
        (*arena)->retired_roots = std::move(root);
        return std::unexpected(std::move(cleared.error()));
      }
      const PageNumber root_page = root->writer->root_page();
      auto reopened = (*arena)->session.OpenIndexBtree(root_page, std::move(comparison_info));
      if (!reopened.has_value()) {
        failed = true;
        root->next = std::move((*arena)->retired_roots);
        (*arena)->retired_roots = std::move(root);
        return std::unexpected(std::move(reopened.error()));
      }
      root->writer.emplace(std::move(*reopened));
    } else {
      if ((*arena)->root_count == std::numeric_limits<std::size_t>::max()) {
        return std::unexpected(Error::TooLarge("temporary relation root count is exhausted"));
      }
      try {
        root = std::make_unique<RelationRoot>();
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      }
      auto created = (*arena)->session.CreateIndexBtree(std::move(comparison_info));
      if (!created.has_value()) {
        failed = true;
        return std::unexpected(std::move(created.error()));
      }
      if ((*arena)->root_count == 0U && created->root_page() != PageNumber{2}) {
        failed = true;
        return std::unexpected(Error::Internal("first temporary relation root is not page two"));
      }
      root->writer.emplace(std::move(*created));
      ++(*arena)->root_count;
    }
    ++live_relation_roots;
    return root;
  }

  void RetireRelationRoot(std::unique_ptr<RelationRoot> root) noexcept {
    if (root == nullptr || relation_arena == nullptr || live_relation_roots == 0U) {
      std::terminate();
    }
    root->next = std::move(relation_arena->retired_roots);
    relation_arena->retired_roots = std::move(root);
    --live_relation_roots;
  }

  [[nodiscard]] Result<std::uint64_t> AllocateSorterOrdinal() {
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (next_sorter_ordinal == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(Error::TooLarge("temporary sorter ordinal is exhausted"));
    }
    return next_sorter_ordinal++;
  }

  [[nodiscard]] Result<std::unique_ptr<File>> OpenSorterFile() const {
    try {
      auto opened = factory->vfs_->Open(std::nullopt, FileOpenOptions{
                                                          .kind = FileKind::TemporaryJournal,
                                                          .access = FileAccessMode::ReadWrite,
                                                          .create = true,
                                                          .exclusive_create = true,
                                                          .delete_on_close = true,
                                                      });
      if (!opened.has_value()) {
        return std::unexpected(std::move(opened.error()));
      }
      return std::move(opened->file);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Result<SorterArena*> EnsureSorterArena() {
    if (failed) {
      return std::unexpected(Error::Misuse("statement temporary storage is failed"));
    }
    if (sorter_arena != nullptr) {
      return sorter_arena.get();
    }
    auto file_lease = AcquireFile();
    if (!file_lease.has_value()) {
      failed = true;
      return std::unexpected(std::move(file_lease.error()));
    }
    auto file = OpenSorterFile();
    if (!file.has_value()) {
      failed = true;
      return std::unexpected(std::move(file.error()));
    }
    try {
      sorter_arena = std::make_unique<SorterArena>(std::move(*file_lease), std::move(*file));
      return sorter_arena.get();
    } catch (const std::bad_alloc&) {
      failed = true;
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      failed = true;
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Result<SorterExtentLease> AllocateSorterExtent(std::uint64_t size,
                                                               std::uint64_t sorter_ordinal,
                                                               std::uint64_t run_ordinal) {
    auto arena = EnsureSorterArena();
    if (!arena.has_value()) {
      return std::unexpected(std::move(arena.error()));
    }
    auto extent = (*arena)->Allocate(size, sorter_ordinal, run_ordinal);
    if (!extent.has_value()) {
      failed = true;
      return std::unexpected(std::move(extent.error()));
    }
    return extent;
  }

  [[nodiscard]] std::size_t OverheadBytes() const noexcept {
    std::size_t overhead = sizeof(StatementState);
    const auto add = [&overhead](std::size_t count, std::size_t size) {
      if (count > (std::numeric_limits<std::size_t>::max() - overhead) / size) {
        overhead = std::numeric_limits<std::size_t>::max();
        return;
      }
      overhead += count * size;
    };
    add(owner_count, sizeof(MemoryRegistration));
    if (relation_arena != nullptr) {
      add(1U, sizeof(RelationArena));
      add(relation_arena->root_count, sizeof(RelationRoot));
    }
    if (sorter_arena != nullptr) {
      add(1U, sizeof(SorterArena));
      add(sorter_arena->extent_node_count, sizeof(SorterExtentNode));
    }
    return overhead;
  }

  // The session-owned factory outlives statement storage.
  const TemporaryStorageFactory* factory;
  std::size_t budget;
  bool file_spill;
  bool failed = false;
  std::size_t retained = 0;
  std::size_t peak_retained = 0;
  std::size_t live_files = 0;
  std::size_t peak_live_files = 0;
  std::size_t owner_count = 0;
  std::size_t live_relation_roots = 0;
  std::uint64_t next_ordinal = 0;
  std::uint64_t next_sorter_ordinal = 0;
  MemoryRegistration* owners = nullptr;
  std::unique_ptr<RelationArena> relation_arena;
  std::unique_ptr<SorterArena> sorter_arena;
};

MemoryRegistration::~MemoryRegistration() {
  if (state != nullptr) {
    state->Unregister(*this);
  }
}

struct RelationRootLease::Impl {
  ~Impl() {
    if (root != nullptr) {
      state->RetireRelationRoot(std::move(root));
    }
  }

  // The statement state owns the arena and outlives every root lease.
  StatementState* state = nullptr;
  std::unique_ptr<RelationRoot> root;
};

SorterExtentLease::SorterExtentLease() noexcept = default;

SorterExtentLease::SorterExtentLease(SorterArena& arena,
                                     std::unique_ptr<SorterExtentNode> extent) noexcept
    : arena_(&arena), extent_(std::move(extent)) {}

SorterExtentLease::SorterExtentLease(SorterExtentLease&& other) noexcept
    : arena_(std::exchange(other.arena_, nullptr)), extent_(std::move(other.extent_)) {}

bool SorterExtentLease::valid() const noexcept { return arena_ != nullptr && extent_ != nullptr; }

bool SorterStorageAccess::FileSpill(const StatementState& state) noexcept {
  return state.file_spill;
}

std::size_t SorterStorageAccess::Budget(const StatementState& state) noexcept {
  return state.budget;
}

std::size_t SorterStorageAccess::OwnerCount(const StatementState& state) noexcept {
  return state.owner_count;
}

std::size_t SorterStorageAccess::Retained(const StatementState& state) noexcept {
  return state.retained;
}

ByteCount SorterStorageAccess::SorterPageSize(const StatementState& state) noexcept {
  return state.SorterPageSize();
}

Result<std::uint64_t> SorterStorageAccess::AllocateSorterOrdinal(StatementState& state) {
  return state.AllocateSorterOrdinal();
}

Result<SorterExtentLease> SorterStorageAccess::AllocateSorterExtent(StatementState& state,
                                                                    std::uint64_t size,
                                                                    std::uint64_t sorter_ordinal,
                                                                    std::uint64_t run_ordinal) {
  return state.AllocateSorterExtent(size, sorter_ordinal, run_ordinal);
}

}  // namespace temporary_storage_detail

TemporaryMemoryAccount::TemporaryMemoryAccount(
    std::unique_ptr<temporary_storage_detail::MemoryRegistration> registration) noexcept
    : registration_(std::move(registration)) {}

TemporaryMemoryAccount::TemporaryMemoryAccount(TemporaryMemoryAccount&&) noexcept = default;

TemporaryMemoryAccount& TemporaryMemoryAccount::operator=(TemporaryMemoryAccount&&) noexcept =
    default;

TemporaryMemoryAccount::~TemporaryMemoryAccount() = default;

bool TemporaryMemoryAccount::valid() const noexcept {
  return registration_ != nullptr && registration_->state != nullptr;
}

ByteCount TemporaryMemoryAccount::retained_bytes() const noexcept {
  return ByteCount{valid() ? registration_->retained_bytes : 0U};
}

Status TemporaryMemoryAccount::Reserve(ByteCount amount) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("temporary memory account is invalid"));
  }
  return registration_->state->Reserve(*registration_, amount.value());
}

Status TemporaryMemoryAccount::ReserveExcludingSelf(ByteCount amount) {
  if (registration_ == nullptr || registration_->state == nullptr) {
    return std::unexpected(Error::Misuse("temporary memory account is invalid"));
  }
  const bool was_spilling = registration_->spilling;
  registration_->spilling = true;
  Status reserved =
      registration_->state->Reserve(*registration_, amount.value(), registration_.get());
  registration_->spilling = was_spilling;
  return reserved;
}

Status TemporaryMemoryAccount::ReserveWorkingSet(ByteCount amount) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("temporary memory account is invalid"));
  }
  return registration_->state->ReserveWorkingSet(*registration_, amount.value());
}

Status TemporaryMemoryAccount::Release(ByteCount amount) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("temporary memory account is invalid"));
  }
  return registration_->state->Release(*registration_, amount.value());
}

TemporaryFileLease::TemporaryFileLease(temporary_storage_detail::StatementState& state) noexcept
    : state_(&state) {}

TemporaryFileLease::TemporaryFileLease(TemporaryFileLease&& other) noexcept
    : state_(std::exchange(other.state_, nullptr)) {}

TemporaryFileLease& TemporaryFileLease::operator=(TemporaryFileLease&& other) noexcept {
  if (this != &other) {
    Release();
    state_ = std::exchange(other.state_, nullptr);
  }
  return *this;
}

TemporaryFileLease::~TemporaryFileLease() { Release(); }

bool TemporaryFileLease::valid() const noexcept { return state_ != nullptr; }

void TemporaryFileLease::Release() noexcept {
  if (state_ != nullptr) {
    state_->ReleaseFile();
    state_ = nullptr;
  }
}

temporary_storage_detail::RelationRootLease::RelationRootLease(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

temporary_storage_detail::RelationRootLease::RelationRootLease(RelationRootLease&&) noexcept =
    default;

temporary_storage_detail::RelationRootLease& temporary_storage_detail::RelationRootLease::operator=(
    RelationRootLease&&) noexcept = default;

temporary_storage_detail::RelationRootLease::~RelationRootLease() = default;

bool temporary_storage_detail::RelationRootLease::valid() const noexcept {
  return impl_ != nullptr && impl_->root != nullptr;
}

BtreeDatabase& temporary_storage_detail::RelationRootLease::database() const noexcept {
  if (!valid() || impl_->state->relation_arena == nullptr) {
    std::terminate();
  }
  return *impl_->state->relation_arena->database;
}

Pager& temporary_storage_detail::RelationRootLease::pager() const noexcept {
  return database().pager();
}

IndexBtreeWriter& temporary_storage_detail::RelationRootLease::writer() noexcept {
  if (!valid() || !impl_->root->writer.has_value()) {
    std::terminate();
  }
  return *impl_->root->writer;
}

PageNumber temporary_storage_detail::RelationRootLease::root_page() const noexcept {
  if (!valid() || !impl_->root->writer.has_value()) {
    std::terminate();
  }
  return impl_->root->writer->root_page();
}

void temporary_storage_detail::RelationRootLease::MarkStatementFailed() noexcept {
  if (!valid()) {
    std::terminate();
  }
  impl_->state->failed = true;
}

Result<temporary_storage_detail::RelationRootLease>
temporary_storage_detail::RelationArenaAccess::Acquire(StatementState& state,
                                                       IndexComparisonInfo comparison_info) {
  try {
    auto impl = std::make_unique<RelationRootLease::Impl>();
    impl->state = &state;
    auto root = state.AcquireRelationRoot(std::move(comparison_info));
    if (!root.has_value()) {
      return std::unexpected(std::move(root.error()));
    }
    impl->root = std::move(*root);
    return RelationRootLease{std::move(impl)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

temporary_storage_detail::StatementState& temporary_storage_detail::StatementStorageAccess::State(
    StatementTemporaryStorage& storage) noexcept {
  if (storage.state_ == nullptr) {
    std::terminate();
  }
  return *storage.state_;
}

bool temporary_storage_detail::StatementStorageAccess::Failed(
    const StatementState& state) noexcept {
  return state.failed;
}

const bool* temporary_storage_detail::StatementStorageAccess::FailedFlag(
    const StatementState& state) noexcept {
  return &state.failed;
}

void temporary_storage_detail::StatementStorageAccess::MarkFailed(StatementState& state) noexcept {
  state.failed = true;
}

StatementTemporaryStorage::StatementTemporaryStorage(
    std::unique_ptr<temporary_storage_detail::StatementState> state) noexcept
    : state_(std::move(state)) {}

StatementTemporaryStorage::StatementTemporaryStorage(StatementTemporaryStorage&&) noexcept =
    default;

StatementTemporaryStorage::~StatementTemporaryStorage() = default;

bool StatementTemporaryStorage::valid() const noexcept { return state_ != nullptr; }

bool StatementTemporaryStorage::failed() const noexcept {
  return state_ != nullptr && state_->failed;
}

bool StatementTemporaryStorage::file_spill_enabled() const noexcept {
  return state_ != nullptr && state_->file_spill;
}

ByteCount StatementTemporaryStorage::memory_budget() const noexcept {
  return ByteCount{state_ == nullptr ? 0U : state_->budget};
}

ByteCount StatementTemporaryStorage::retained_bytes() const noexcept {
  return ByteCount{state_ == nullptr ? 0U : state_->retained};
}

ByteCount StatementTemporaryStorage::peak_retained_bytes() const noexcept {
  return ByteCount{state_ == nullptr ? 0U : state_->peak_retained};
}

ByteCount StatementTemporaryStorage::overhead_bytes() const noexcept {
  return ByteCount{state_ == nullptr ? 0U : state_->OverheadBytes()};
}

std::size_t StatementTemporaryStorage::live_file_count() const noexcept {
  return state_ == nullptr ? 0U : state_->live_files;
}

std::size_t StatementTemporaryStorage::peak_live_file_count() const noexcept {
  return state_ == nullptr ? 0U : state_->peak_live_files;
}

std::size_t StatementTemporaryStorage::relation_cache_capacity_pages() const noexcept {
  return state_ == nullptr || state_->relation_arena == nullptr
             ? 0U
             : state_->relation_arena->pager->cache_capacity_pages();
}

std::size_t StatementTemporaryStorage::relation_cache_page_count() const noexcept {
  return state_ == nullptr || state_->relation_arena == nullptr
             ? 0U
             : state_->relation_arena->pager->cache_page_count();
}

std::size_t StatementTemporaryStorage::relation_cache_allocated_pages() const noexcept {
  return state_ == nullptr || state_->relation_arena == nullptr
             ? 0U
             : state_->relation_arena->pager->cache_allocated_page_count();
}

std::size_t StatementTemporaryStorage::relation_cache_peak_allocated_pages() const noexcept {
  return state_ == nullptr || state_->relation_arena == nullptr
             ? 0U
             : state_->relation_arena->pager->cache_peak_allocated_page_count();
}

std::size_t StatementTemporaryStorage::relation_cache_pin_count() const noexcept {
  return state_ == nullptr || state_->relation_arena == nullptr
             ? 0U
             : state_->relation_arena->pager->cache_pin_count();
}

Result<TemporaryMemoryAccount> StatementTemporaryStorage::RegisterMemoryOwner() {
  if (state_ == nullptr) {
    return std::unexpected(Error::Misuse("statement temporary storage is invalid"));
  }
  return state_->Register(nullptr);
}

Result<TemporaryMemoryAccount> StatementTemporaryStorage::RegisterMemoryOwner(
    TemporaryStorageSpillTarget& target) {
  if (state_ == nullptr) {
    return std::unexpected(Error::Misuse("statement temporary storage is invalid"));
  }
  return state_->Register(&target);
}

Result<TemporaryFileLease> StatementTemporaryStorage::AcquireFileLease() {
  if (state_ == nullptr) {
    return std::unexpected(Error::Misuse("statement temporary storage is invalid"));
  }
  return state_->AcquireFile();
}

Result<void> ValidateTemporaryStorageOptions(TemporaryStorageOptions options) {
  if (!IsValid(options.mode)) {
    return std::unexpected(Error::Misuse("temporary storage mode is invalid"));
  }
  if (options.sorter_memory_threshold.has_value() &&
      (options.sorter_memory_threshold->value() == 0 ||
       options.sorter_memory_threshold->value() > kMaximumPmaSize)) {
    return std::unexpected(
        Error::Misuse("sorter memory threshold must be between 1 byte and 512 MiB"));
  }
  return {};
}

Result<TemporaryStorageFactory> TemporaryStorageFactory::Create(Vfs& vfs, const Pager& pager,
                                                                TemporaryStorageOptions options) {
  auto validated = ValidateTemporaryStorageOptions(options);
  if (!validated.has_value()) {
    return std::unexpected(std::move(validated.error()));
  }
  if (!pager.uses_vfs(vfs)) {
    return std::unexpected(
        Error::Misuse("temporary storage VFS does not match the attached pager"));
  }
  return TemporaryStorageFactory{vfs, pager, options};
}

bool TemporaryStorageFactory::file_spill_enabled() const noexcept {
  return options_.mode == TemporaryStoreMode::File;
}

ByteCount TemporaryStorageFactory::sorter_memory_threshold() const noexcept {
  if (options_.sorter_memory_threshold.has_value()) {
    return *options_.sorter_memory_threshold;
  }

  const std::size_t page_size = pager_->page_size().value();
  const std::size_t minimum = page_size * kMinimumPmaPageCount;
  const std::size_t cache_pages = pager_->cache_capacity_pages();
  const std::size_t cache_size =
      cache_pages > kMaximumPmaSize / page_size ? kMaximumPmaSize : cache_pages * page_size;
  return ByteCount{std::max(minimum, std::min(cache_size, kMaximumPmaSize))};
}

Result<StatementTemporaryStorage> TemporaryStorageFactory::CreateStatementStorage() const {
  try {
    return StatementTemporaryStorage{std::make_unique<temporary_storage_detail::StatementState>(
        *this, sorter_memory_threshold())};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
