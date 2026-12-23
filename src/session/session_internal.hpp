#ifndef MODERN_SQLITE_SRC_SESSION_SESSION_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_SESSION_SESSION_INTERNAL_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::session_detail {

enum class StatementState : std::uint8_t {
  Ready,
  Row,
  Done,
  Error,
  Finalized,
};

enum class CatalogGenerationError {
  Overflow,
};

[[nodiscard]] constexpr std::expected<std::uint64_t, CatalogGenerationError> NextCatalogGeneration(
    std::uint64_t current) noexcept {
  if (current == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(CatalogGenerationError::Overflow);
  }
  return current + 1U;
}

[[nodiscard]] inline Status CheckInterruptedFlag(
    const std::atomic<bool>* interrupted,
    std::string_view message = "statement execution was interrupted") noexcept {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(Error::Interrupted(message));
  }
  return {};
}

[[nodiscard]] inline Result<RecordCodecOptions> RecordOptionsForSchemaFormat(
    std::uint32_t schema_format) noexcept {
  auto normalized = NormalizeSchemaFormat(schema_format);
  if (!normalized.has_value()) {
    return std::unexpected(std::move(normalized.error()));
  }
  RecordCodecOptions options;
  options.schema_format = static_cast<RecordSchemaFormat>(*normalized);
  return options;
}

[[nodiscard]] inline Error CombineErrors(const Error& primary, const Error& cleanup,
                                         std::string_view context) noexcept {
  return primary.WithCleanupFailure(cleanup, context);
}

[[nodiscard]] inline Error ParseFailure(const ParseError& error) {
  ErrorCode code = ErrorCode::Generic;
  switch (error.code) {
    case ParseErrorCode::ResourceLimitExceeded:
    case ParseErrorCode::ParserDepthExceeded:
      code = ErrorCode::TooLarge;
      break;
    case ParseErrorCode::InternalInvariant:
      code = ErrorCode::Internal;
      break;
    case ParseErrorCode::IllegalToken:
    case ParseErrorCode::UnexpectedToken:
    case ParseErrorCode::UnsupportedSyntax:
    case ParseErrorCode::ExpressionDepthExceeded:
      break;
  }
  std::string message{"parse failed with "};
  message.append(ParseErrorCodeName(error.code));
  message.append(" at byte ");
  message.append(std::to_string(error.span.begin().value()));
  message.append(": ");
  message.append(ParseErrorMessage(error));
  Error result = Error::Create(code, std::move(message));
  if (!error.span.empty() &&
      error.span.begin().value() <= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return std::move(result).WithErrorOffset(static_cast<int>(error.span.begin().value()));
  }
  return result;
}

[[nodiscard]] inline Error BindFailure(const BindError& error,
                                       ByteOffset source_offset = ByteOffset{0}) {
  auto attach_offset = [&](Error err) noexcept -> Error {
    const std::size_t abs_offset = error.span.begin().value() + source_offset.value();
    if (!error.span.empty() && abs_offset >= error.span.begin().value() &&
        abs_offset <= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return std::move(err).WithErrorOffset(static_cast<int>(abs_offset));
    }
    return err;
  };
  if (error.code == BindErrorCode::NoSuchCollation && !error.detail.empty()) {
    return attach_offset(Error::Create(error.base_error_code(), error.detail));
  }
  std::string message{"bind failed with "};
  message.append(BindErrorCodeName(error.code));
  message.append(" at byte ");
  message.append(std::to_string(error.span.begin().value()));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return attach_offset(Error::Create(error.base_error_code(), std::move(message)));
}

[[nodiscard]] inline Error LogicalFailure(const LogicalPlanError& error) {
  std::string message{"logical planning failed with "};
  message.append(LogicalPlanErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return Error::Create(error.base_error_code(), std::move(message));
}

[[nodiscard]] inline Error OptimizerFailure(const OptimizerError& error) {
  std::string message{"physical optimization failed with "};
  message.append(OptimizerErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return Error::Create(error.base_error_code(), std::move(message));
}

[[nodiscard]] inline Error LoweringFailure(const PlanLoweringError& error,
                                           std::string_view prefix = "plan lowering failed with ") {
  std::string message{prefix};
  message.append(PlanLoweringErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return Error::Create(error.base_error_code(), std::move(message));
}

class PrepareReadScope final {
 public:
  PrepareReadScope() noexcept = default;
  PrepareReadScope(const PrepareReadScope&) = delete;
  PrepareReadScope& operator=(const PrepareReadScope&) = delete;
  PrepareReadScope(PrepareReadScope&&) = delete;
  PrepareReadScope& operator=(PrepareReadScope&&) = delete;

  [[nodiscard]] Status Begin(Pager& pager) {
    if (owned_) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "preparation read cleanup is unfinished"));
    }
    if (pager.in_read_transaction()) {
      return {};
    }
    owned_ = true;
    return pager.BeginRead();
  }

  [[nodiscard]] bool active() const noexcept { return owned_; }

  [[nodiscard]] Status Finish(Pager& pager) {
    if (!owned_) {
      return {};
    }
    auto cleaned = pager.CleanupReadState();
    if (cleaned.has_value()) {
      owned_ = false;
    }
    return cleaned;
  }

 private:
  bool owned_ = false;
};

[[nodiscard]] inline Status RefreshCatalogSnapshot(
    BtreeDatabase& database, CatalogSnapshotPtr& catalog, bool& initialized,
    std::uint64_t& generation, std::span<const TempSchemaEntry> temp_entries = {},
    BtreeDatabase* temp_database = nullptr,
    std::span<const AttachedCatalogDatabase> attached_databases = {}) {
  Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "catalog refresh requires an active read transaction"));
  }
  bool reload = !initialized || catalog == nullptr;
  if (!reload) {
    auto required = CatalogRequiresReload(pager, *catalog);
    if (!required.has_value()) {
      return std::unexpected(std::move(required.error()));
    }
    reload = *required;
  }
  if (!reload) {
    return {};
  }
  initialized = false;
  const auto next = NextCatalogGeneration(generation);
  if (!next.has_value()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "catalog generation is exhausted"));
  }
  auto loaded = LoadCatalog(database, CatalogLoadOptions{
                                          .generation = *next,
                                          .temp_entries = temp_entries,
                                          .temp_database = temp_database,
                                          .attached_databases = attached_databases,
                                      });
  if (!loaded.has_value()) {
    return std::unexpected(std::move(loaded.error()));
  }
  catalog = std::move(*loaded);
  generation = *next;
  initialized = true;
  return {};
}

template <typename State>
[[nodiscard]] Error ReconcileSchemaGuardFailure(State& state, bool schema_expired, Error error) {
  if (!schema_expired || !state.catalog_initialized || !state.pager->in_read_transaction()) {
    return error;
  }
  if (state.catalog == nullptr) {
    return CombineErrors(
        error, Error::Create(ErrorCode::Internal, "an initialized catalog snapshot is absent"),
        "schema guard catalog invalidation");
  }
  auto changed = CatalogRequiresReload(*state.pager, *state.catalog);
  if (!changed.has_value()) {
    return CombineErrors(error, changed.error(), "schema guard catalog invalidation");
  }
  if (*changed) {
    state.catalog_initialized = false;
  }
  return error;
}

[[nodiscard]] inline Result<bool> CheckPrepareSchema(Pager& pager,
                                                     const CatalogSnapshotPtr& catalog,
                                                     bool& initialized, PrepareReadScope& scope) {
  if (catalog == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::Internal, "schema validation requires a retained catalog"));
  }
  auto begun = scope.Begin(pager);
  if (!begun.has_value()) {
    auto ended = scope.Finish(pager);
    return !ended.has_value() ? Result<bool>{std::unexpected(CombineErrors(
                                    begun.error(), ended.error(), "schema probe cleanup"))}
                              : Result<bool>{std::unexpected(std::move(begun.error()))};
  }
  auto changed = CatalogRequiresReload(pager, *catalog);
  if (changed.has_value() && *changed) {
    initialized = false;
  }
  auto ended = scope.Finish(pager);
  if (!ended.has_value()) {
    return !changed.has_value() ? Result<bool>{std::unexpected(CombineErrors(
                                      changed.error(), ended.error(), "schema probe cleanup"))}
                                : Result<bool>{std::unexpected(std::move(ended.error()))};
  }
  return changed;
}

template <typename State>
[[nodiscard]] auto CompilePreparedStatement(State& state, SyntaxTree& tree, Utf8View retained_sql)
    -> decltype(state.Compile(tree, nullptr)) {
  using CompilationResult = decltype(state.Compile(tree, nullptr));
  constexpr std::size_t kMaximumSchemaRetries = 1U;
  const auto finish_prepare_reads = [&]() -> Status {
    Status main_done =
        state.prepare_read.active() ? state.prepare_read.Finish(*state.pager) : Status{};
    if constexpr (requires { state.attached_dbs.FinishPrepareReads(); }) {
      if (!state.attached_dbs.empty()) [[unlikely]] {
        Status ex_done = state.attached_dbs.FinishPrepareReads();
        if (!main_done.has_value()) {
          return main_done;
        }
        return ex_done;
      }
    }
    return main_done;
  };
  for (std::size_t attempt = 0U;; ++attempt) {
    auto initialized = state.InitializePrepareCatalog();
    if (!initialized.has_value()) {
      auto ended = finish_prepare_reads();
      return !ended.has_value()
                 ? CompilationResult{std::unexpected(CombineErrors(
                       initialized.error(), ended.error(), "read transaction cleanup"))}
                 : CompilationResult{std::unexpected(std::move(initialized.error()))};
    }
    bool schema_check = false;
    auto compiled = state.Compile(tree, &schema_check);
    auto ended = finish_prepare_reads();
    if (!ended.has_value()) {
      return !compiled.has_value()
                 ? CompilationResult{std::unexpected(
                       CombineErrors(compiled.error(), ended.error(), "read transaction cleanup"))}
                 : CompilationResult{std::unexpected(std::move(ended.error()))};
    }
    if (compiled.has_value()) {
      return compiled;
    }
    Error failure = std::move(compiled.error());
    if (!schema_check) {
      return std::unexpected(std::move(failure));
    }
    auto changed = CheckPrepareSchema(*state.pager, state.catalog, state.catalog_initialized,
                                      state.prepare_read);
    if (!changed.has_value()) {
      const ErrorCode code = changed.error().code();
      return (code == ErrorCode::OutOfMemory || code == ErrorCode::Busy ||
              code == ErrorCode::Interrupted)
                 ? CompilationResult{std::unexpected(std::move(changed.error()))}
                 : CompilationResult{std::unexpected(
                       CombineErrors(failure, changed.error(), "schema validation"))};
    }
    if (!*changed) {
      return std::unexpected(std::move(failure));
    }
    if (attempt == kMaximumSchemaRetries) {
      return std::unexpected(
          Error::Create(ErrorCode::SchemaChanged, "database schema changed during preparation"));
    }
    auto retried = ParseOne(retained_sql);
    if (!retried.has_value()) {
      return std::unexpected(ParseFailure(retried.error()));
    }
    if (!retried->tree.has_value() || retried->next_offset.value() != retained_sql.size_bytes()) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "retained preparation SQL did not reparse exactly"));
    }
    tree = std::move(*retried->tree);
  }
}

template <typename State>
void CleanupPreparationAfterAllocationFailure(State& state) noexcept {
  try {
    [[maybe_unused]] const auto cleanup = state.CleanupPreparation();
  } catch (const std::bad_alloc&) {
    return;
  } catch (const std::length_error&) {
    return;
  }
}

template <typename Statement>
[[nodiscard]] auto StepDataStatement(Statement& statement, bool prepared_before_entry = false)
    -> decltype(statement.StepExecution()) {
  constexpr std::size_t kMaximumRuntimeSchemaRetries = 50U;
  for (std::size_t attempt = prepared_before_entry ? 1U : 0U;; ++attempt) {
    auto stepped = statement.StepExecution();
    if (stepped.has_value() || stepped.error().code() != ErrorCode::SchemaChanged ||
        attempt == kMaximumRuntimeSchemaRetries) {
      return stepped;
    }
    auto prepared = statement.ReprepareAfterSchemaError(stepped.error());
    if (!prepared.has_value()) {
      return statement.Fail(std::move(prepared.error()));
    }
  }
}

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_SESSION_INTERNAL_HPP_
