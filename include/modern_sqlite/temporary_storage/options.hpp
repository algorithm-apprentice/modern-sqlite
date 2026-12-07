#ifndef MODERN_SQLITE_TEMPORARY_STORAGE_OPTIONS_HPP_
#define MODERN_SQLITE_TEMPORARY_STORAGE_OPTIONS_HPP_

#include <compare>
#include <cstdint>
#include <optional>

#include "modern_sqlite/base/bytes.hpp"

namespace modern_sqlite {

enum class TemporaryStoreMode : std::uint8_t {
  File,
  Memory,
};

struct TemporaryStorageOptions {
  TemporaryStoreMode mode = TemporaryStoreMode::File;
  std::optional<ByteCount> sorter_memory_threshold{};

  constexpr auto operator<=>(const TemporaryStorageOptions&) const noexcept = default;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_TEMPORARY_STORAGE_OPTIONS_HPP_
