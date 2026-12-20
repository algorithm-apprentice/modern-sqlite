#include "tests/unit/storage/journal/rollback_journal_unit_test_support.hpp"

namespace modern_sqlite::rollback_journal_test_support {

void RecordEvent(const MemoryFileState& state, std::string operation, std::uint64_t offset,
                 std::size_t size, SyncOptions sync_options, DirectorySync directory_sync) {
  state.events->push_back(IoEvent{
      .operation = std::move(operation),
      .path = state.path,
      .offset = offset,
      .size = size,
      .sync_options = sync_options,
      .directory_sync = directory_sync,
  });
}

[[nodiscard]] FileProperties Properties(ByteCount sector_size,
                                        DeviceCharacteristics characteristics) {
  return FileProperties{
      .sector_size = sector_size,
      .device_characteristics = characteristics,
  };
}

[[nodiscard]] std::unique_ptr<RollbackJournal> CreateJournal(MemoryVfs& vfs,
                                                             FileProperties database_properties,
                                                             RollbackJournalOptions options) {
  auto created = RollbackJournal::Create(vfs, "database.sqlite", database_properties, options);
  if (!created.has_value()) {
    return nullptr;
  }
  return std::move(*created);
}

[[nodiscard]] std::unique_ptr<JournalTransaction> BeginTransaction(
    RollbackJournal& journal, ByteCount page_size, ByteCount sector_size,
    std::uint32_t original_page_count) {
  auto begun = JournalTransaction::Begin(journal, JournalTransactionInfo{
                                                      .page_size = page_size,
                                                      .sector_size = sector_size,
                                                      .original_page_count = original_page_count,
                                                  });
  if (!begun.has_value()) {
    return nullptr;
  }
  return std::move(*begun);
}

[[nodiscard]] std::uint32_t ReadU32(const std::vector<std::byte>& bytes, std::size_t offset) {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + offset, sizeof(std::uint32_t)});
}

[[nodiscard]] std::vector<std::byte> Page(std::byte seed) {
  std::vector<std::byte> page(512);
  for (std::size_t index = 0; index < page.size(); ++index) {
    page[index] = static_cast<std::byte>(
        static_cast<std::uint8_t>((std::to_integer<std::uint8_t>(seed) + index) % 251U));
  }
  return page;
}

[[nodiscard]] std::filesystem::path FixturePath(std::string_view filename) {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path().parent_path() /
         "fixtures" / "rollback_journal" / filename;
}

[[nodiscard]] std::vector<std::byte> ReadFixture(std::string_view filename) {
  const std::filesystem::path path = FixturePath(filename);
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return {};
  }
  input.seekg(0, std::ios::end);
  const std::streamoff end = input.tellg();
  if (end < 0) {
    return {};
  }
  input.seekg(0, std::ios::beg);
  std::vector<std::byte> bytes(static_cast<std::size_t>(end));
  input.read(reinterpret_cast<char*>(bytes.data()), end);
  if (!input && end != 0) {
    return {};
  }
  return bytes;
}

[[nodiscard]] std::size_t SyncCount(const MemoryVfs& vfs) {
  return static_cast<std::size_t>(std::ranges::count_if(
      vfs.events, [](const IoEvent& event) { return event.operation == "sync"; }));
}

void AppendU32(std::vector<std::byte>& bytes, std::uint32_t value) {
  const std::size_t offset = bytes.size();
  bytes.resize(offset + sizeof(value));
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(value)>{bytes.data() + offset, sizeof(value)}, value);
}

void AppendSuperJournal(std::vector<std::byte>& bytes, std::string_view path,
                        std::uint32_t leading_page_number) {
  AppendU32(bytes, leading_page_number);
  const ByteView name = AsBytes(path);
  bytes.insert(bytes.end(), name.begin(), name.end());
  AppendU32(bytes, static_cast<std::uint32_t>(name.size()));
  std::uint32_t checksum = 0;
  for (const std::byte value : name) {
    checksum += std::to_integer<std::uint8_t>(value);
  }
  AppendU32(bytes, checksum);
  bytes.insert(bytes.end(), kJournalMagic.begin(), kJournalMagic.end());
}

}  // namespace modern_sqlite::rollback_journal_test_support
