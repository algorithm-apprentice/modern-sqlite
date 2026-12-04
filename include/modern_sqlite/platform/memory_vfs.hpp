#ifndef MODERN_SQLITE_PLATFORM_MEMORY_VFS_HPP_
#define MODERN_SQLITE_PLATFORM_MEMORY_VFS_HPP_

#include <memory>

#include "modern_sqlite/platform/vfs.hpp"

namespace modern_sqlite {

// Private in-memory VFS backing `:memory:` and transient in-memory databases.
// All database, rollback-journal, and temporary files reside strictly in RAM
// with zero filesystem I/O while preserving full Pager/Journal transaction and
// savepoint semantics.
class MemoryVfs final : public Vfs {
 public:
  MemoryVfs();
  ~MemoryVfs() override;

 protected:
  [[nodiscard]] Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                                          FileOpenOptions options) override;
  [[nodiscard]] Status DoDelete(std::string_view path, DirectorySync directory_sync) override;
  [[nodiscard]] Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override;
  [[nodiscard]] Result<std::string> DoFullPath(std::string_view path) override;
  [[nodiscard]] Result<ByteCount> DoRandomBytes(MutableByteView output) override;
  [[nodiscard]] Result<std::chrono::microseconds> DoSleepFor(
      std::chrono::microseconds duration) override;
  [[nodiscard]] Result<WallClockTime> DoCurrentTime() override;
  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override;

 private:
  struct State;
  class MemoryFile;

  std::shared_ptr<State> state_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_PLATFORM_MEMORY_VFS_HPP_
