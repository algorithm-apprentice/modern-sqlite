#include "tests/unit/pager/write_pager_unit_test_support.hpp"

namespace modern_sqlite::write_pager_unit_test_support {

void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value) {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(value)>{bytes.data() + offset, sizeof(value)}, value);
}

[[nodiscard]] std::vector<std::byte> MakeDatabaseImage(std::uint32_t page_count,
                                                       DatabaseImageFormat format) {
  std::vector<std::byte> bytes(kPageSize * page_count);
  constexpr std::array<std::byte, 16> kMagic{
      std::byte{0x53}, std::byte{0x51}, std::byte{0x4c}, std::byte{0x69},
      std::byte{0x74}, std::byte{0x65}, std::byte{0x20}, std::byte{0x66},
      std::byte{0x6f}, std::byte{0x72}, std::byte{0x6d}, std::byte{0x61},
      std::byte{0x74}, std::byte{0x20}, std::byte{0x33}, std::byte{0x00},
  };
  std::ranges::copy(kMagic, bytes.begin());
  bytes[16] = std::byte{0x02};
  bytes[17] = std::byte{0x00};
  bytes[18] = static_cast<std::byte>(format.write_version);
  bytes[19] = static_cast<std::byte>(format.read_version);
  bytes[21] = std::byte{64};
  bytes[22] = std::byte{32};
  bytes[23] = std::byte{32};
  Store32(bytes, 24, 7);
  Store32(bytes, 28, page_count);
  Store32(bytes, 44, 4);
  Store32(bytes, 56, 1);
  Store32(bytes, 92, 7);
  Store32(bytes, 96, kSqliteVersion);
  for (std::uint32_t page = 1; page <= page_count; ++page) {
    bytes[(static_cast<std::size_t>(page) - 1U) * kPageSize + 100U] = static_cast<std::byte>(page);
  }
  return bytes;
}

[[nodiscard]] bool WriteBytes(const std::filesystem::path& path, ByteView bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  return output.good();
}

[[nodiscard]] std::unique_ptr<Pager> OpenWritable(WritableEnvironment& environment,
                                                  std::size_t cache_pages) {
  auto opened = Pager::OpenWritable(environment.vfs, kInputPath,
                                    WritablePagerOptions{
                                        .pager =
                                            PagerOptions{
                                                .empty_database_page_size = ByteCount{kPageSize},
                                                .cache_capacity_pages = cache_pages,
                                            },
                                        .journal =
                                            RollbackJournalOptions{
                                                .legacy_page_size = ByteCount{kPageSize},
                                            },
                                    });
  if (!opened.has_value()) {
    return nullptr;
  }
  return std::move(*opened);
}

[[nodiscard]] std::unique_ptr<Pager> OpenEphemeral(WritableEnvironment& environment,
                                                   std::size_t cache_pages) {
  auto opened =
      Pager::OpenEphemeral(environment.vfs, PagerOptions{
                                                .empty_database_page_size = ByteCount{kPageSize},
                                                .cache_capacity_pages = cache_pages,
                                            });
  if (!opened.has_value()) {
    return nullptr;
  }
  return std::move(*opened);
}

[[nodiscard]] std::unique_ptr<Pager> OpenEphemeralMemory(WritableEnvironment& environment,
                                                         std::size_t cache_pages) {
  auto opened = Pager::OpenEphemeralMemory(environment.vfs,
                                           PagerOptions{
                                               .empty_database_page_size = ByteCount{kPageSize},
                                               .cache_capacity_pages = cache_pages,
                                           });
  if (!opened.has_value()) {
    return nullptr;
  }
  return std::move(*opened);
}

[[nodiscard]] bool CommitOnePageChange(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto writable = pager->WritePage(PageNumber{2});
    if (!writable.has_value()) {
      return false;
    }
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  return pager->Commit().has_value();
}

[[nodiscard]] bool CommitSpilledChange(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto writable = pager->WritePage(PageNumber{2});
    if (!writable.has_value()) {
      return false;
    }
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto writable = pager->WritePage(PageNumber{1});
    if (!writable.has_value()) {
      return false;
    }
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return false;
    }
  }
  return pager->Commit().has_value();
}

[[nodiscard]] bool DirtyFivePages(Pager& pager, std::uint32_t marker_base) {
  for (std::uint32_t page_number = 1; page_number <= 5; ++page_number) {
    auto page = pager.WritePage(PageNumber{page_number});
    if (!page.has_value()) {
      return false;
    }
    page->mutable_bytes().value()[100] = static_cast<std::byte>(marker_base + page_number);
  }
  return true;
}

[[nodiscard]] bool CommitMultipleJournalCohorts(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !DirtyFivePages(*pager, 0x20U)) {
    return false;
  }
  return pager->Commit().has_value();
}

[[nodiscard]] std::unique_ptr<Pager> PrepareMixedJournalCohorts(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !DirtyFivePages(*pager, 0x10U)) {
    return nullptr;
  }
  return pager;
}

[[nodiscard]] bool RollbackMixedJournalCohorts(WritableEnvironment& environment) {
  const std::unique_ptr<Pager> pager = PrepareMixedJournalCohorts(environment);
  return pager != nullptr && pager->Rollback().has_value();
}

[[nodiscard]] std::unique_ptr<Pager> PrepareMixedSavepointCohorts(
    WritableEnvironment& environment, std::optional<JournalSavepointId>& savepoint) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return nullptr;
  }
  const auto saved = pager->CreateSavepoint();
  if (!saved.has_value()) {
    return nullptr;
  }
  savepoint = *saved;
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{1}}) {
    auto page = pager->WritePage(number);
    if (!page.has_value()) {
      return nullptr;
    }
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return nullptr;
    }
  }
  {
    auto page = pager->WritePage(PageNumber{3});
    if (!page.has_value()) {
      return nullptr;
    }
    page->mutable_bytes().value()[100] = std::byte{0x33};
  }
  return pager;
}

[[nodiscard]] bool RollbackMixedSavepointCohorts(WritableEnvironment& environment) {
  std::optional<JournalSavepointId> savepoint;
  const std::unique_ptr<Pager> pager = PrepareMixedSavepointCohorts(environment, savepoint);
  return pager != nullptr && savepoint.has_value() &&
         pager->RollbackToSavepoint(*savepoint).has_value() && pager->Rollback().has_value();
}

[[nodiscard]] bool RollbackSpilledChange(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto writable = pager->WritePage(PageNumber{2});
    if (!writable.has_value()) {
      return false;
    }
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto writable = pager->WritePage(PageNumber{1});
    if (!writable.has_value()) {
      return false;
    }
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return false;
    }
  }
  return pager->Rollback().has_value();
}

[[nodiscard]] bool CommitGrowth(WritableEnvironment& environment, bool skip_tail_write) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto appended = pager->AllocatePage();
    if (!appended.has_value()) {
      return false;
    }
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
    if (skip_tail_write && !pager->MarkPageDontWrite(*appended).has_value()) {
      return false;
    }
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    if (!header.has_value()) {
      return false;
    }
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 3);
  }
  return pager->Commit().has_value();
}

[[nodiscard]] bool CommitAfterSavepointGrowth(WritableEnvironment& environment) {
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  const auto savepoint = pager->CreateSavepoint();
  if (!savepoint.has_value()) {
    return false;
  }
  {
    const auto appended = pager->AllocatePage();
    if (!appended.has_value()) {
      return false;
    }
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    if (!header.has_value()) {
      return false;
    }
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return false;
    }
  }
  return pager->RollbackToSavepoint(*savepoint).has_value() && pager->Commit().has_value();
}

[[nodiscard]] bool CommitShrink(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    if (!header.has_value()) {
      return false;
    }
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  return pager->TruncateImage(2).has_value() && pager->Commit().has_value();
}

[[nodiscard]] bool RecoverWritableImage(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  return pager != nullptr && pager->BeginRead().has_value();
}

}  // namespace modern_sqlite::write_pager_unit_test_support
