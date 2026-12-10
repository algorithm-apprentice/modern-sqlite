#include <algorithm>
#include <functional>

#include "modern_sqlite/syntax/lexer.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<BoundPragma> StatementBinder::RunPragma() {
  const auto& pragma = std::get<PragmaStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(pragma.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, pragma.name.span, "invalid PRAGMA name"));
  }
  const bool schema_qualified = parts->size() == 2U;
  std::optional<SchemaScope> pragma_scope;
  std::optional<std::string> attached_schema_name;
  if (schema_qualified) {
    if (IsTempSchemaName(parts->front())) {
      pragma_scope = SchemaScope::Temp;
    } else if (NamesEqual(parts->front(), catalog_->schema_name())) {
      pragma_scope = SchemaScope::Main;
    } else if (const auto db_idx = catalog_->FindSchemaDatabaseIndex(parts->front());
               db_idx.has_value()) {
      const auto sname = catalog_->SchemaNameForDatabase(*db_idx);
      attached_schema_name = sname.has_value() ? std::string{*sname} : std::string{parts->front()};
    } else {
      return std::unexpected(BinderError(BindErrorCode::NoSuchTable, pragma.name.span,
                                         "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view name = parts->back();

  const auto read_arg_text = [&]() -> std::optional<std::string> {
    if (!pragma.has_value || !pragma.value.has_value()) {
      return std::nullopt;
    }
    auto raw = Dequote(*pragma.value);
    if (raw.has_value()) {
      return std::move(*raw);
    }
    return std::string{SpanText(*pragma.value)};
  };

  // Parses SQLite PRAGMA integer arguments (optional whitespace, optional +/- sign, optional 0x/0X
  // hex prefix). If `clamp_int32` is true, out-of-range signed 32-bit values return 0 (matching
  // SQLite's 32-bit integer PRAGMA parser behavior for header/option PRAGMAs).
  const auto parse_int_prefix = [](std::string_view text,
                                   bool clamp_int32) -> std::optional<std::int64_t> {
    std::size_t pos = 0U;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
      ++pos;
    }
    bool negative = false;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
      negative = (text[pos] == '-');
      ++pos;
      while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
        ++pos;
      }
    }
    int base = 10;
    if (pos + 2U <= text.size() && text[pos] == '0' &&
        (text[pos + 1U] == 'x' || text[pos + 1U] == 'X')) {
      base = 16;
      pos += 2U;
    }
    if (pos >= text.size()) {
      return std::nullopt;
    }
    std::uint64_t mag = 0U;
    const auto [ptr, ec] = std::from_chars(text.data() + pos, text.data() + text.size(), mag, base);
    if (ptr == text.data() + pos) {
      return std::nullopt;
    }
    if (ec == std::errc::result_out_of_range) {
      return clamp_int32 ? std::optional<std::int64_t>{0} : std::nullopt;
    }
    if (clamp_int32) {
      constexpr std::uint64_t kMaxPos = 2147483647ULL;
      constexpr std::uint64_t kMaxNeg = 2147483648ULL;
      if (base == 16 && !negative) {
        if (mag > 0xFFFFFFFFULL) {
          return std::int64_t{0};
        }
        return static_cast<std::int64_t>(
            static_cast<std::int32_t>(static_cast<std::uint32_t>(mag)));
      }
      if (negative) {
        if (mag > kMaxNeg) {
          return std::int64_t{0};
        }
        return mag == kMaxNeg ? static_cast<std::int64_t>(-2147483648LL)
                              : -static_cast<std::int64_t>(mag);
      }
      if (mag > kMaxPos) {
        return std::int64_t{0};
      }
      return static_cast<std::int64_t>(mag);
    }
    if (negative) {
      constexpr std::uint64_t kMaxNeg64 = 9223372036854775808ULL;
      if (mag >= kMaxNeg64) {
        return (std::numeric_limits<std::int64_t>::min)();
      }
      return -static_cast<std::int64_t>(mag);
    }
    constexpr std::uint64_t kMaxPos64 = 9223372036854775807ULL;
    return mag >= kMaxPos64 ? (std::numeric_limits<std::int64_t>::max)()
                            : static_cast<std::int64_t>(mag);
  };

  const auto parse_bool = [&](std::string_view val_text) -> bool {
    if (NamesEqual(val_text, "on") || NamesEqual(val_text, "true") || NamesEqual(val_text, "yes")) {
      return true;
    }
    if (NamesEqual(val_text, "off") || NamesEqual(val_text, "false") ||
        NamesEqual(val_text, "no")) {
      return false;
    }
    std::size_t pos = 0U;
    while (pos < val_text.size() && (val_text[pos] == ' ' || val_text[pos] == '\t')) {
      ++pos;
    }
    // SQLite's grammar accepts `+1` as positive number (true) while `-1` returns false in
    // boolean PRAGMA parsing because `-` is not a digit.
    if (pos < val_text.size() && val_text[pos] == '-') {
      return false;
    }
    const auto parsed = parse_int_prefix(val_text, false);
    return parsed.has_value() && *parsed != 0;
  };

  const bool has_arg = pragma.has_value && pragma.value.has_value();

  const auto table_or_view_exists = [&](std::string_view tbl) -> bool {
    if (schema_qualified) {
      const std::optional<std::uint16_t> db_idx =
          attached_schema_name.has_value()
              ? catalog_->FindSchemaDatabaseIndex(*attached_schema_name)
              : std::optional<std::uint16_t>{
                    pragma_scope == SchemaScope::Temp ? kTempDatabaseIndex : kMainDatabaseIndex};
      if (!db_idx.has_value()) {
        return false;
      }
      if (catalog_->FindTable(tbl, *db_idx).has_value()) {
        return true;
      }
      return (*db_idx == kMainDatabaseIndex || *db_idx == kTempDatabaseIndex) &&
             catalog_
                 ->FindView(tbl,
                            *db_idx == kTempDatabaseIndex ? SchemaScope::Temp : SchemaScope::Main)
                 .has_value();
    }
    return catalog_->FindTable(tbl).has_value() || catalog_->FindView(tbl).has_value();
  };

  if (NamesEqual(name, "foreign_key_check")) {
    std::optional<std::string> target_name;
    if (pragma.has_value && pragma.value.has_value()) {
      if (auto arg = read_arg_text(); arg.has_value()) {
        if (!table_or_view_exists(*arg)) {
          return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, *pragma.value,
                                                   "no such table: " + *arg));
        }
        target_name = std::move(*arg);
      }
    }
    return BoundPragma{
        .kind = BoundPragmaKind::ForeignKeyCheck,
        .target_name = std::move(target_name),
        .schema_scope = pragma_scope,
        .attached_schema_name = std::move(attached_schema_name),
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }

  if (NamesEqual(name, "integrity_check") || NamesEqual(name, "quick_check")) {
    const BoundPragmaKind kind = NamesEqual(name, "integrity_check")
                                     ? BoundPragmaKind::IntegrityCheck
                                     : BoundPragmaKind::QuickCheck;
    std::optional<std::int64_t> max_errors;
    std::optional<std::string> target_name;
    if (pragma.has_value && pragma.value.has_value()) {
      const SourceSpan value_span = *pragma.value;
      const std::string_view raw_span = SpanText(value_span);
      const bool quoted =
          !raw_span.empty() && (raw_span.front() == '\'' || raw_span.front() == '"' ||
                                raw_span.front() == '`' || raw_span.front() == '[');
      const auto arg = read_arg_text();
      if (!quoted && arg.has_value()) {
        max_errors = parse_int_prefix(*arg, true);
      }
      if (!max_errors.has_value() && arg.has_value()) {
        if (!table_or_view_exists(*arg) && !IsSchemaTableName(*arg)) {
          return std::unexpected(
              SchemaLookupError(BindErrorCode::NoSuchTable, value_span, "no such table: " + *arg));
        }
        target_name = *arg;
      }
    }
    return BoundPragma{
        .kind = kind,
        .int_value = max_errors,
        .target_name = std::move(target_name),
        .schema_scope = pragma_scope,
        .attached_schema_name = attached_schema_name,
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }

  // Boolean connection flags.
  if (NamesEqual(name, "recursive_triggers") || NamesEqual(name, "foreign_keys") ||
      NamesEqual(name, "defer_foreign_keys") || NamesEqual(name, "reverse_unordered_selects")) {
    const BoundPragmaKind kind =
        NamesEqual(name, "recursive_triggers")   ? BoundPragmaKind::RecursiveTriggers
        : NamesEqual(name, "foreign_keys")       ? BoundPragmaKind::ForeignKeys
        : NamesEqual(name, "defer_foreign_keys") ? BoundPragmaKind::DeferForeignKeys
                                                 : BoundPragmaKind::ReverseUnorderedSelects;
    std::optional<bool> bval;
    if (const auto arg = read_arg_text(); arg.has_value()) {
      bval = parse_bool(*arg);
    }
    return BoundPragma{
        .kind = kind,
        .bool_value = bval,
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }

  // Schema introspection PRAGMAs taking an optional target name (unknown target -> 0 rows).
  constexpr std::array<std::pair<std::string_view, BoundPragmaKind>, 7U> kTargetPragmas = {{
      {"table_info", BoundPragmaKind::TableInfo},
      {"table_xinfo", BoundPragmaKind::TableXInfo},
      {"index_list", BoundPragmaKind::IndexList},
      {"index_info", BoundPragmaKind::IndexInfo},
      {"index_xinfo", BoundPragmaKind::IndexXInfo},
      {"foreign_key_list", BoundPragmaKind::ForeignKeyList},
      {"table_list", BoundPragmaKind::TableList},
  }};
  for (const auto& [pragma_name, kind] : kTargetPragmas) {
    if (NamesEqual(name, pragma_name)) {
      return BoundPragma{
          .kind = kind,
          .target_name = read_arg_text(),
          .schema_scope = pragma_scope,
          .attached_schema_name = std::move(attached_schema_name),
          .has_argument = has_arg,
          .schema_qualified = schema_qualified,
      };
    }
  }
  constexpr std::array<std::pair<std::string_view, BoundPragmaKind>, 6U> kNoArgListPragmas = {{
      {"database_list", BoundPragmaKind::DatabaseList},
      {"compile_options", BoundPragmaKind::CompileOptions},
      {"collation_list", BoundPragmaKind::CollationList},
      {"function_list", BoundPragmaKind::FunctionList},
      {"module_list", BoundPragmaKind::ModuleList},
      {"pragma_list", BoundPragmaKind::PragmaList},
  }};
  for (const auto& [pragma_name, kind] : kNoArgListPragmas) {
    if (NamesEqual(name, pragma_name)) {
      return BoundPragma{
          .kind = kind,
          .has_argument = has_arg,
          .schema_qualified = schema_qualified,
      };
    }
  }

  // Text-argument PRAGMAs.
  const auto text_pragma = [&](BoundPragmaKind kind) -> BoundPragma {
    return BoundPragma{
        .kind = kind,
        .text_value = read_arg_text(),
        .schema_scope = pragma_scope,
        .attached_schema_name = std::move(attached_schema_name),
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  };
  if (NamesEqual(name, "journal_mode")) {
    return text_pragma(BoundPragmaKind::JournalMode);
  }
  if (NamesEqual(name, "wal_checkpoint")) {
    return text_pragma(BoundPragmaKind::WalCheckpoint);
  }
  if (NamesEqual(name, "synchronous") || NamesEqual(name, "auto_vacuum")) {
    std::optional<std::string> text = read_arg_text();
    const std::optional<std::int64_t> ival =
        text.has_value() ? parse_int_prefix(*text, true) : std::nullopt;
    return BoundPragma{
        .kind = NamesEqual(name, "synchronous") ? BoundPragmaKind::Synchronous
                                                : BoundPragmaKind::AutoVacuum,
        .int_value = ival,
        .text_value = std::move(text),
        .schema_scope = pragma_scope,
        .attached_schema_name = std::move(attached_schema_name),
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }
  if (NamesEqual(name, "encoding")) {
    return text_pragma(BoundPragmaKind::Encoding);
  }

  // Integer-argument / read-only storage & header PRAGMAs.
  constexpr std::array<std::pair<std::string_view, BoundPragmaKind>, 11U> kIntPragmas = {{
      {"wal_autocheckpoint", BoundPragmaKind::WalAutoCheckpoint},
      {"page_size", BoundPragmaKind::PageSize},
      {"cache_size", BoundPragmaKind::CacheSize},
      {"page_count", BoundPragmaKind::PageCount},
      {"freelist_count", BoundPragmaKind::FreelistCount},
      {"incremental_vacuum", BoundPragmaKind::IncrementalVacuum},
      {"optimize", BoundPragmaKind::Optimize},
      {"user_version", BoundPragmaKind::UserVersion},
      {"schema_version", BoundPragmaKind::SchemaVersion},
      {"application_id", BoundPragmaKind::ApplicationId},
      {"busy_timeout", BoundPragmaKind::BusyTimeout},
  }};
  for (const auto& [pragma_name, kind] : kIntPragmas) {
    if (NamesEqual(name, pragma_name)) {
      std::optional<std::int64_t> ival;
      if (const auto arg = read_arg_text(); arg.has_value()) {
        ival = parse_int_prefix(*arg, true);
      }
      return BoundPragma{
          .kind = kind,
          .int_value = ival,
          .schema_scope = pragma_scope,
          .attached_schema_name = std::move(attached_schema_name),
          .has_argument = has_arg,
          .schema_qualified = schema_qualified,
      };
    }
  }

  // Unrecognized PRAGMA names are silent no-ops in SQLite.
  return BoundPragma{.kind = BoundPragmaKind::NoOp};
}

BindExpected<BoundAlterTable> StatementBinder::RunAlterTable() {
  const auto& alter = std::get<AlterTableStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, expr.span,
                                         "parameters are not allowed in ALTER TABLE"));
    }
  }
  BindExpected<DecodedNameParts> parts = NameParts(alter.table);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, alter.table.span, "invalid table name"));
  }
  std::optional<std::uint16_t> explicit_db;
  if (parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!explicit_db.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, alter.table.span,
                                               "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view table_req = parts->back();
  if ((!explicit_db.has_value() || *explicit_db == kMainDatabaseIndex) &&
      !catalog_->FindTable(table_req, kTempDatabaseIndex).has_value() &&
      catalog_->FindView(table_req, SchemaScope::Main).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::InvalidInput, alter.table.span,
                          "view " + std::string{table_req} + " may not be altered"));
  }
  if ((!explicit_db.has_value() || *explicit_db == kTempDatabaseIndex) &&
      catalog_->FindView(table_req, SchemaScope::Temp).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::InvalidInput, alter.table.span,
                          "view " + std::string{table_req} + " may not be altered"));
  }
  const std::optional<TableId> table_id = explicit_db.has_value()
                                              ? catalog_->FindTable(table_req, *explicit_db)
                                              : catalog_->FindTable(table_req);
  if (!table_id.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, alter.table.span,
                                             "no such table: " + std::string{table_req}));
  }
  const CatalogTable& table = catalog_->table(*table_id);
  const std::uint16_t target_db_index = table.database_index;
  if (HasSqlitePrefix(table.name)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, alter.table.span,
                                       "table " + table.name + " may not be altered"));
  }

  const auto is_quoted_span = [&](SourceSpan span) -> bool {
    const std::string_view raw = SpanText(span);
    return !raw.empty() &&
           (raw.front() == '"' || raw.front() == '\'' || raw.front() == '`' || raw.front() == '[');
  };

  if (const auto* rename_tbl = std::get_if<AlterTableRenameTable>(&alter.action);
      rename_tbl != nullptr) {
    auto new_name = Dequote(rename_tbl->new_name);
    if (!new_name.has_value()) {
      return std::unexpected(std::move(new_name.error()));
    }
    if (HasSqlitePrefix(*new_name)) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::ObjectNameReserved, rename_tbl->new_name,
                            "object name reserved for internal use: " + *new_name));
    }
    const bool view_conflict = (target_db_index == kMainDatabaseIndex &&
                                catalog_->FindView(*new_name, SchemaScope::Main).has_value()) ||
                               (target_db_index == kTempDatabaseIndex &&
                                catalog_->FindView(*new_name, SchemaScope::Temp).has_value());
    const bool vtab_conflict =
        target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(*new_name).has_value();
    if (catalog_->FindTable(*new_name, target_db_index).has_value() || view_conflict ||
        vtab_conflict || catalog_->FindIndex(*new_name, target_db_index).has_value()) {
      return std::unexpected(SchemaLookupError(
          BindErrorCode::TableAlreadyExists, rename_tbl->new_name,
          "there is already another table or index with this name: " + *new_name));
    }
    return BoundAlterTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundAlterTableKind::RenameTable,
        .database_index = target_db_index,
        .schema_name = table.schema_name,
        .table_id = *table_id,
        .table_name = table.name,
        .new_table_name = std::move(*new_name),
        .quote_new_table_name = is_quoted_span(rename_tbl->new_name),
    };
  }

  if (const auto* rename_col = std::get_if<AlterTableRenameColumn>(&alter.action);
      rename_col != nullptr) {
    auto old_name = Dequote(rename_col->old_name);
    if (!old_name.has_value()) {
      return std::unexpected(std::move(old_name.error()));
    }
    auto new_name = Dequote(rename_col->new_name);
    if (!new_name.has_value()) {
      return std::unexpected(std::move(new_name.error()));
    }
    const std::optional<ColumnId> col_id = catalog_->FindColumn(*table_id, *old_name);
    if (!col_id.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, rename_col->old_name,
                                               "no such column: \"" + *old_name + "\""));
    }
    if (!table.without_rowid) {
      if (IsRowIdName(*old_name)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, rename_col->old_name,
                                           "cannot rename from rowid alias: " + *old_name));
      }
      if (IsRowIdName(*new_name)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, rename_col->new_name,
                                           "cannot rename to rowid alias: " + *new_name));
      }
    }
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (c != col_id->value && NamesEqual(table.columns[c].name, *new_name)) {
        return std::unexpected(SchemaLookupError(BindErrorCode::DuplicateColumn,
                                                 rename_col->new_name,
                                                 "duplicate column name: " + *new_name));
      }
    }
    return BoundAlterTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundAlterTableKind::RenameColumn,
        .database_index = target_db_index,
        .schema_name = table.schema_name,
        .table_id = *table_id,
        .table_name = table.name,
        .old_column_index = col_id->value,
        .old_column_name = table.columns[col_id->value].name,
        .new_column_name = std::move(*new_name),
        .quote_new_column_name = is_quoted_span(rename_col->new_name),
    };
  }

  if (const auto* add_col = std::get_if<AlterTableAddColumn>(&alter.action); add_col != nullptr) {
    const ColumnDefinition& column = add_col->column;
    auto col_name = Dequote(column.name);
    if (!col_name.has_value()) {
      return std::unexpected(std::move(col_name.error()));
    }
    if (catalog_->FindColumn(*table_id, *col_name).has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::DuplicateColumn, column.name,
                                               "duplicate column name: " + *col_name));
    }
    if (!table.without_rowid && IsRowIdName(*col_name)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, column.name,
                                         "cannot add rowid alias: " + *col_name));
    }
    std::optional<std::string> declared_type;
    if (column.type_name.has_value()) {
      auto raw_type = Dequote(*column.type_name);
      declared_type =
          raw_type.has_value() ? std::move(*raw_type) : std::string{SpanText(*column.type_name)};
    }
    if (table.strict) {
      if (!declared_type.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, column.name,
                                           "missing datatype for " + table.name + "." + *col_name));
      }
      if (!NamesEqual(*declared_type, "INT") && !NamesEqual(*declared_type, "INTEGER") &&
          !NamesEqual(*declared_type, "REAL") && !NamesEqual(*declared_type, "TEXT") &&
          !NamesEqual(*declared_type, "BLOB") && !NamesEqual(*declared_type, "ANY")) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, *column.type_name,
                                           "unknown datatype for " + table.name + "." + *col_name +
                                               ": \"" + *declared_type + "\""));
      }
    }

    std::vector<std::string> all_column_names;
    all_column_names.reserve(table.columns.size() + 1U);
    for (const CatalogColumn& existing : table.columns) {
      all_column_names.push_back(existing.name);
    }
    all_column_names.push_back(*col_name);

    bool has_not_null = false;
    bool has_references = false;
    bool has_check = false;
    bool has_generated = false;
    bool generated_stored = false;
    std::optional<ExpressionId> generated_expr;
    std::optional<ExpressionId> default_expr;
    for (const ColumnConstraint& constraint : column.constraints) {
      if (std::holds_alternative<PrimaryKeyColumnConstraint>(constraint.payload)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                           "Cannot add a PRIMARY KEY column"));
      }
      if (std::holds_alternative<UniqueColumnConstraint>(constraint.payload)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                           "Cannot add a UNIQUE column"));
      }
      if (std::holds_alternative<NotNullColumnConstraint>(constraint.payload)) {
        has_not_null = true;
      } else if (const auto* collate = std::get_if<CollateColumnConstraint>(&constraint.payload);
                 collate != nullptr) {
        auto coll_name = Dequote(collate->collation);
        if (!coll_name.has_value()) {
          return std::unexpected(std::move(coll_name.error()));
        }
        if (auto coll = InternCollation(*coll_name, collate->collation); !coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
      } else if (const auto* def = std::get_if<DefaultColumnConstraint>(&constraint.payload);
                 def != nullptr) {
        if (auto ok = ValidateCreateDefault(def->expression, *col_name); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        default_expr = def->expression;
      } else if (const auto* check = std::get_if<CheckColumnConstraint>(&constraint.payload);
                 check != nullptr) {
        if (auto ok = ValidateCreateCheckExpression(check->expression, all_column_names,
                                                    !table.without_rowid);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        has_check = true;
      } else if (const auto* gen = std::get_if<GeneratedColumnConstraint>(&constraint.payload);
                 gen != nullptr) {
        if (has_generated) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "multiple generated column constraints"));
        }
        has_generated = true;
        generated_stored = gen->storage == GeneratedColumnStorage::Stored;
        generated_expr = gen->expression;
      } else if (std::holds_alternative<ForeignKeyColumnConstraint>(constraint.payload)) {
        has_references = true;
      }
    }

    bool requires_empty = false;
    std::string non_empty_error;
    bool fk_non_null_default = false;
    bool needs_row_check = has_check || table.strict;

    if (has_generated) {
      if (default_expr.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, column.span,
                                           "cannot use DEFAULT on a generated column"));
      }
      if (auto ok = ValidateCreateGeneratedExpression(*generated_expr, all_column_names);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      // Check for direct self-reference to the newly added column.
      std::vector<ExpressionId> worklist{*generated_expr};
      while (!worklist.empty()) {
        const ExpressionId cur_id = worklist.back();
        worklist.pop_back();
        const Expression& cur_expr = tree_.expression(cur_id);
        if (const auto* ident = std::get_if<IdentifierExpression>(&cur_expr.payload);
            ident != nullptr && ident->name.parts.size() == 1U) {
          if (auto ref_name = Dequote(ident->name.parts.front());
              ref_name.has_value() && NamesEqual(*ref_name, *col_name)) {
            return std::unexpected(BinderError(BindErrorCode::InvalidInput, cur_expr.span,
                                               "generated column loop on \"" + *col_name + "\""));
          }
          continue;
        }
        if (const auto* lit = std::get_if<LiteralExpression>(&cur_expr.payload); lit != nullptr) {
          const std::string_view tok = SpanText(lit->token);
          if (lit->kind == LiteralKind::String && !tok.empty() && tok.front() == '"') {
            if (auto ref_name = Dequote(lit->token);
                ref_name.has_value() && NamesEqual(*ref_name, *col_name)) {
              return std::unexpected(BinderError(BindErrorCode::InvalidInput, cur_expr.span,
                                                 "generated column loop on \"" + *col_name + "\""));
            }
          }
          continue;
        }
        for (std::size_t child_idx = 0U;; ++child_idx) {
          const auto child = SourceExpressionChild(cur_id, child_idx);
          if (!child.has_value()) {
            break;
          }
          worklist.push_back(*child);
        }
      }
      if (generated_stored) {
        requires_empty = true;
        non_empty_error = "cannot add a STORED column";
      }
      if (has_not_null) {
        needs_row_check = true;
      }
    } else {
      bool default_is_null = true;
      bool default_is_constant = true;
      if (default_expr.has_value()) {
        auto materialized =
            MaterializeSyntaxConstant(tree_, *default_expr, ConstantSyntaxOrigin::Statement);
        if (!materialized.has_value()) {
          default_is_constant = false;
          default_is_null = false;
        } else {
          default_is_null = (materialized->type() == SqlValueType::Null);
        }
      }
      if (has_references && !default_is_null) {
        fk_non_null_default = true;
      }
      if (has_not_null && default_is_null) {
        requires_empty = true;
        non_empty_error = "Cannot add a NOT NULL column with default value NULL";
      } else if (!default_is_constant) {
        requires_empty = true;
        non_empty_error = "Cannot add a column with non-constant default";
      }
    }

    std::string_view col_sql = SpanText(column.span);
    while (!col_sql.empty() &&
           (col_sql.back() == ' ' || col_sql.back() == '\t' || col_sql.back() == '\n' ||
            col_sql.back() == '\r' || col_sql.back() == ';')) {
      col_sql.remove_suffix(1U);
    }

    return BoundAlterTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundAlterTableKind::AddColumn,
        .database_index = target_db_index,
        .schema_name = table.schema_name,
        .table_id = *table_id,
        .table_name = table.name,
        .column_def_sql = std::string{col_sql},
        .added_column_name = std::move(*col_name),
        .add_requires_empty_table = requires_empty,
        .add_non_empty_error = std::move(non_empty_error),
        .add_fk_non_null_default = fk_non_null_default,
        .add_needs_row_check = needs_row_check,
    };
  }

  const auto& drop_col = std::get<AlterTableDropColumn>(alter.action);
  auto col_name = Dequote(drop_col.column_name);
  if (!col_name.has_value()) {
    return std::unexpected(std::move(col_name.error()));
  }
  const std::optional<ColumnId> col_id = catalog_->FindColumn(*table_id, *col_name);
  if (!col_id.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, drop_col.column_name,
                                             "no such column: \"" + *col_name + "\""));
  }
  if (!table.without_rowid && IsRowIdName(*col_name)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                                       "cannot drop rowid alias: " + *col_name));
  }
  if (table.columns.size() <= 1U) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                    "cannot drop column \"" + *col_name + "\": no other columns exist"));
  }
  if (table.rowid_alias.has_value() && *table.rowid_alias == *col_id) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                                       "cannot drop PRIMARY KEY column: \"" + *col_name + "\""));
  }
  if (const auto pk_idx_id = catalog_->primary_key_index(*table_id); pk_idx_id.has_value()) {
    const CatalogIndex& pk_idx = catalog_->index(*pk_idx_id);
    for (std::size_t t = 0; t < pk_idx.key_term_count; ++t) {
      if (const auto* cid = std::get_if<ColumnId>(&pk_idx.terms[t].target);
          cid != nullptr && *cid == *col_id) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                        "cannot drop PRIMARY KEY column: \"" + *col_name + "\""));
      }
    }
  }
  for (const IndexId idx_id : catalog_->table_indexes(*table_id)) {
    const CatalogIndex& idx = catalog_->index(idx_id);
    for (std::size_t t = 0; t < idx.key_term_count; ++t) {
      if (const auto* cid = std::get_if<ColumnId>(&idx.terms[t].target);
          cid != nullptr && *cid == *col_id) {
        if (idx.unique && HasSqlitePrefix(idx.name)) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                                             "cannot drop UNIQUE column: \"" + *col_name + "\""));
        }
        return std::unexpected(BinderError(
            BindErrorCode::InvalidInput, drop_col.column_name,
            "error in index " + idx.name + " after drop column: no such column: " + *col_name));
      }
    }
  }
  const CatalogColumn& target_col = table.columns[col_id->value];
  return BoundAlterTable{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundAlterTableKind::DropColumn,
      .database_index = target_db_index,
      .schema_name = table.schema_name,
      .table_id = *table_id,
      .table_name = table.name,
      .drop_column_index = col_id->value,
      .drop_column_name = target_col.name,
      .drop_is_virtual = target_col.is_virtual(),
      .drop_storage_index = target_col.storage_index,
  };
}

}  // namespace modern_sqlite::binder_detail
