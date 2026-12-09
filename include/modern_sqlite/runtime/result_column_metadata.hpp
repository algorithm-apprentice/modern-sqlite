#ifndef MODERN_SQLITE_RUNTIME_RESULT_COLUMN_METADATA_HPP_
#define MODERN_SQLITE_RUNTIME_RESULT_COLUMN_METADATA_HPP_

#include <optional>
#include <string>

#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

struct ResultColumnMetadata {
  std::string name;
  std::optional<std::string> declared_type;
  TypeAffinity affinity;
  std::optional<std::string> database_name{};
  std::optional<std::string> table_name{};
  std::optional<std::string> origin_name{};
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_RESULT_COLUMN_METADATA_HPP_
