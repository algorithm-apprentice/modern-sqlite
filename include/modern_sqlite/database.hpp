#ifndef MODERN_SQLITE_DATABASE_HPP_
#define MODERN_SQLITE_DATABASE_HPP_

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/temporary_storage/options.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

struct DatabaseOptions {
  TemporaryStorageOptions temporary_storage{};
  bool read_only = false;
  bool create_if_missing = true;
  bool wal_mode = false;
  bool foreign_keys = false;
  std::chrono::milliseconds busy_timeout{0};
};

enum class TransactionMode : std::uint8_t {
  Deferred = 0,
  Immediate = 1,
  Exclusive = 2,
  Concurrent = 3,
};

namespace detail {

[[nodiscard]] inline std::string QuoteSavepointIdentifier(std::string_view name) {
  std::string quoted;
  quoted.reserve(name.size() + 2U);
  quoted.push_back('"');
  for (const char ch : name) {
    if (ch == '"') {
      quoted.push_back('"');
    }
    quoted.push_back(ch);
  }
  quoted.push_back('"');
  return quoted;
}

[[nodiscard]] inline Status ExecuteSessionSql(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prepared = session.Prepare(Utf8View{sql.substr(offset)});
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (prepared->next_offset.value() == 0U) {
      break;
    }
    offset += prepared->next_offset.value();
    if (!prepared->statement.has_value()) {
      continue;
    }
    WriteStatement& stmt = *prepared->statement;
    while (true) {
      auto step = stmt.Step();
      if (!step.has_value()) {
        [[maybe_unused]] const Status fin = stmt.Finalize();
        return std::unexpected(std::move(step.error()));
      }
      if (*step == WriteStep::Done) {
        break;
      }
    }
    if (auto fin = stmt.Finalize(); !fin.has_value()) {
      return fin;
    }
  }
  return {};
}

template <typename T>
struct IsOptional : std::false_type {};

template <typename T>
struct IsOptional<std::optional<T>> : std::true_type {};

template <typename T>
struct IsResult : std::false_type {};

template <typename T>
struct IsResult<Result<T>> : std::true_type {};

template <typename... Cols>
struct RowTypeHelper {
  using Type = std::tuple<Cols...>;
};

template <typename Single>
struct RowTypeHelper<Single> {
  using Type = Single;
};

template <typename... Cols>
using RowType = typename RowTypeHelper<Cols...>::Type;

template <typename T>
struct CallableTraits : CallableTraits<decltype(&std::remove_cvref_t<T>::operator())> {};

template <typename R, typename... Args>
struct CallableTraits<R (*)(Args...)> {
  using ReturnType = R;
  using ArgsTuple = std::tuple<Args...>;
  static constexpr std::size_t kArity = sizeof...(Args);
};

template <typename R, typename... Args>
struct CallableTraits<R (*)(Args...) noexcept> {
  using ReturnType = R;
  using ArgsTuple = std::tuple<Args...>;
  static constexpr std::size_t kArity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct CallableTraits<R (C::*)(Args...) const> {
  using ReturnType = R;
  using ArgsTuple = std::tuple<Args...>;
  static constexpr std::size_t kArity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct CallableTraits<R (C::*)(Args...)> {
  using ReturnType = R;
  using ArgsTuple = std::tuple<Args...>;
  static constexpr std::size_t kArity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct CallableTraits<R (C::*)(Args...) const noexcept> {
  using ReturnType = R;
  using ArgsTuple = std::tuple<Args...>;
  static constexpr std::size_t kArity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct CallableTraits<R (C::*)(Args...) noexcept> {
  using ReturnType = R;
  using ArgsTuple = std::tuple<Args...>;
  static constexpr std::size_t kArity = sizeof...(Args);
};

}  // namespace detail

template <typename T, typename Enable = void>
struct SqlColumnReader;

template <>
struct SqlColumnReader<std::int64_t> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<std::int64_t> Read(const SqlValue& value) noexcept {
    if (const auto v = value.integer_value(); v.has_value()) {
      return *v;
    }
    return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected INTEGER column value"));
  }
};

template <typename T>
struct SqlColumnReader<T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool> &&
                                           !std::is_same_v<T, std::int64_t>>> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<T> Read(const SqlValue& value) noexcept {
    const auto v = value.integer_value();
    if (!v.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected INTEGER column value"));
    }
    if constexpr (std::is_signed_v<T>) {
      if (*v < static_cast<std::int64_t>((std::numeric_limits<T>::min)()) ||
          *v > static_cast<std::int64_t>((std::numeric_limits<T>::max)())) {
        return std::unexpected(Error::OutOfRange("INTEGER column value out of range"));
      }
      return static_cast<T>(*v);
    } else {
      if (*v < 0 || static_cast<std::uint64_t>(*v) >
                        static_cast<std::uint64_t>((std::numeric_limits<T>::max)())) {
        return std::unexpected(Error::OutOfRange("unsigned INTEGER column value out of range"));
      }
      return static_cast<T>(*v);
    }
  }
};

template <>
struct SqlColumnReader<bool> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<bool> Read(const SqlValue& value) noexcept {
    if (const auto v = value.integer_value(); v.has_value()) {
      return *v != 0;
    }
    return std::unexpected(
        Error::Make(ErrorCode::TypeMismatch, "expected INTEGER column value for bool"));
  }
};

template <>
struct SqlColumnReader<float> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<float> Read(const SqlValue& value) noexcept {
    if (const auto r = value.real_value(); r.has_value()) {
      return static_cast<float>(*r);
    }
    if (const auto i = value.integer_value(); i.has_value()) {
      return static_cast<float>(*i);
    }
    return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected numeric column value"));
  }
};

template <>
struct SqlColumnReader<double> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<double> Read(const SqlValue& value) noexcept {
    if (const auto r = value.real_value(); r.has_value()) {
      return *r;
    }
    if (const auto i = value.integer_value(); i.has_value()) {
      return static_cast<double>(*i);
    }
    return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected numeric column value"));
  }
};

template <>
struct SqlColumnReader<std::string_view> {
  static constexpr bool kOwning = false;

  [[nodiscard]] static Result<std::string_view> Read(const SqlValue& value) noexcept {
    if (const auto t = value.text_value(); t.has_value()) {
      return t->bytes();
    }
    return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected TEXT column value"));
  }
};

template <>
struct SqlColumnReader<std::string> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<std::string> Read(const SqlValue& value) {
    const auto t = value.text_value();
    if (!t.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected TEXT column value"));
    }
    try {
      return std::string{t->bytes()};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

template <>
struct SqlColumnReader<ByteView> {
  static constexpr bool kOwning = false;

  [[nodiscard]] static Result<ByteView> Read(const SqlValue& value) noexcept {
    if (const auto b = value.blob_value(); b.has_value()) {
      return *b;
    }
    return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected BLOB column value"));
  }
};

template <>
struct SqlColumnReader<ByteBuffer> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<ByteBuffer> Read(const SqlValue& value) {
    const auto b = value.blob_value();
    if (!b.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::TypeMismatch, "expected BLOB column value"));
    }
    try {
      return ByteBuffer::CopyOf(*b);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

template <>
struct SqlColumnReader<SqlValue> {
  static constexpr bool kOwning = true;

  [[nodiscard]] static Result<SqlValue> Read(const SqlValue& value) {
    try {
      return value.Clone();
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

template <typename T>
struct SqlColumnReader<std::optional<T>,
                       std::void_t<decltype(SqlColumnReader<std::remove_cvref_t<T>>::Read(
                           std::declval<const SqlValue&>()))>> {
  static constexpr bool kOwning = SqlColumnReader<std::remove_cvref_t<T>>::kOwning;

  [[nodiscard]] static Result<std::optional<T>> Read(const SqlValue& value) {
    if (value.type() == SqlValueType::Null) {
      return std::optional<T>{std::nullopt};
    }
    auto inner = SqlColumnReader<std::remove_cvref_t<T>>::Read(value);
    if (!inner.has_value()) {
      return std::unexpected(std::move(inner.error()));
    }
    return std::optional<T>{std::move(*inner)};
  }
};

template <typename T>
concept SqlReadable = requires(const SqlValue& v) {
  {
    SqlColumnReader<std::remove_cvref_t<T>>::Read(v)
  } -> std::same_as<Result<std::remove_cvref_t<T>>>;
  { SqlColumnReader<std::remove_cvref_t<T>>::kOwning } -> std::convertible_to<bool>;
};

template <typename T>
concept SqlOwningReadable = SqlReadable<T> && SqlColumnReader<std::remove_cvref_t<T>>::kOwning;

template <typename T, typename Enable = void>
struct SqlBinder;

template <>
struct SqlBinder<std::nullptr_t> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, std::nullptr_t) {
    return stmt.Bind(index, SqlValue{});
  }
  [[nodiscard]] static Result<SqlValue> ToValue(std::nullptr_t) noexcept { return SqlValue{}; }
};

template <>
struct SqlBinder<std::nullopt_t> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, std::nullopt_t) {
    return stmt.Bind(index, SqlValue{});
  }
  [[nodiscard]] static Result<SqlValue> ToValue(std::nullopt_t) noexcept { return SqlValue{}; }
};

template <>
struct SqlBinder<bool> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, bool value) {
    const std::int64_t encoded = value ? 1 : 0;
    if (stmt.TryBindInt64Fast(index, encoded)) {
      return {};
    }
    return stmt.BindInt64(index, encoded);
  }
  [[nodiscard]] static Result<SqlValue> ToValue(bool value) noexcept {
    return SqlValue::Integer(value ? 1 : 0);
  }
};

template <typename T>
struct SqlBinder<T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>>> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, T value) {
    std::int64_t encoded = 0;
    if constexpr (std::is_signed_v<T>) {
      encoded = static_cast<std::int64_t>(value);
    } else {
      if (static_cast<std::uint64_t>(value) >
          static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())) {
        return std::unexpected(Error::OutOfRange("unsigned integer parameter exceeds int64 max"));
      }
      encoded = static_cast<std::int64_t>(value);
    }
    if (stmt.TryBindInt64Fast(index, encoded)) {
      return {};
    }
    return stmt.BindInt64(index, encoded);
  }

  [[nodiscard]] static Result<SqlValue> ToValue(T value) noexcept {
    if constexpr (std::is_signed_v<T>) {
      return SqlValue::Integer(static_cast<std::int64_t>(value));
    } else {
      if (static_cast<std::uint64_t>(value) >
          static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())) {
        return std::unexpected(Error::OutOfRange("unsigned integer value exceeds int64 max"));
      }
      return SqlValue::Integer(static_cast<std::int64_t>(value));
    }
  }
};

template <typename T>
struct SqlBinder<T, std::enable_if_t<std::is_floating_point_v<T>>> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, T value) {
    return stmt.Bind(index, SqlValue::Real(static_cast<double>(value)));
  }
  [[nodiscard]] static Result<SqlValue> ToValue(T value) noexcept {
    return SqlValue::Real(static_cast<double>(value));
  }
};

template <>
struct SqlBinder<std::string_view> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index,
                                   std::string_view value) {
    if (stmt.TryBindTextFast(index, value)) {
      return {};
    }
    try {
      return stmt.Bind(index, SqlValue::Text(std::string{value}));
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
  [[nodiscard]] static Result<SqlValue> ToValue(std::string_view value) {
    try {
      return SqlValue::Text(std::string{value});
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

template <>
struct SqlBinder<std::string> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index,
                                   const std::string& value) {
    return SqlBinder<std::string_view>::Bind(stmt, index, std::string_view{value});
  }
  [[nodiscard]] static Result<SqlValue> ToValue(const std::string& value) {
    return SqlBinder<std::string_view>::ToValue(std::string_view{value});
  }
};

template <>
struct SqlBinder<const char*> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, const char* value) {
    if (value == nullptr) {
      return stmt.Bind(index, SqlValue{});
    }
    return SqlBinder<std::string_view>::Bind(stmt, index, std::string_view{value});
  }
  [[nodiscard]] static Result<SqlValue> ToValue(const char* value) {
    if (value == nullptr) {
      return SqlValue{};
    }
    return SqlBinder<std::string_view>::ToValue(std::string_view{value});
  }
};

template <>
struct SqlBinder<char*> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, const char* value) {
    return SqlBinder<const char*>::Bind(stmt, index, value);
  }
  [[nodiscard]] static Result<SqlValue> ToValue(const char* value) {
    return SqlBinder<const char*>::ToValue(value);
  }
};

template <>
struct SqlBinder<ByteView> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, ByteView value) {
    try {
      return stmt.Bind(index, SqlValue::Blob(ByteBuffer::CopyOf(value)));
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
  [[nodiscard]] static Result<SqlValue> ToValue(ByteView value) {
    try {
      return SqlValue::Blob(ByteBuffer::CopyOf(value));
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

template <>
struct SqlBinder<ByteBuffer> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index,
                                   const ByteBuffer& value) {
    return SqlBinder<ByteView>::Bind(stmt, index, value.view());
  }
  [[nodiscard]] static Result<SqlValue> ToValue(const ByteBuffer& value) {
    return SqlBinder<ByteView>::ToValue(value.view());
  }
};

template <>
struct SqlBinder<SqlValue> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index, const SqlValue& value) {
    return stmt.Bind(index, value);
  }
  [[nodiscard]] static Result<SqlValue> ToValue(const SqlValue& value) {
    try {
      return value.Clone();
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
};

template <typename T>
struct SqlBinder<std::optional<T>, std::void_t<decltype(SqlBinder<std::decay_t<const T>>::Bind(
                                       std::declval<WriteStatement&>(), std::size_t{1U},
                                       std::declval<const T&>()))>> {
  [[nodiscard]] static Status Bind(WriteStatement& stmt, std::size_t index,
                                   const std::optional<T>& value) {
    if (!value.has_value()) {
      return stmt.Bind(index, SqlValue{});
    }
    return SqlBinder<std::decay_t<const T>>::Bind(stmt, index, *value);
  }
  [[nodiscard]] static Result<SqlValue> ToValue(const std::optional<T>& value) {
    if (!value.has_value()) {
      return SqlValue{};
    }
    return SqlBinder<std::decay_t<const T>>::ToValue(*value);
  }
};

template <typename T>
concept SqlBindable = requires(WriteStatement& stmt, std::size_t idx, const T& value) {
  { SqlBinder<std::decay_t<const T>>::Bind(stmt, idx, value) } -> std::same_as<Status>;
};

class RowView final {
 public:
  constexpr RowView() noexcept = default;
  constexpr explicit RowView(std::span<const SqlValue> values) noexcept : values_(values) {}

  [[nodiscard]] constexpr std::size_t size() const noexcept { return values_.size(); }
  [[nodiscard]] constexpr bool empty() const noexcept { return values_.empty(); }
  [[nodiscard]] constexpr const SqlValue& operator[](std::size_t index) const noexcept {
    return values_[index];
  }
  [[nodiscard]] constexpr std::span<const SqlValue> raw_values() const noexcept { return values_; }

  template <SqlReadable T>
  [[nodiscard]] Result<T> Get(std::size_t index) const {
    if (index >= values_.size()) {
      return std::unexpected(Error::OutOfRange("column index out of range"));
    }
    return SqlColumnReader<std::remove_cvref_t<T>>::Read(values_[index]);
  }

  template <SqlReadable... Cols>
    requires(sizeof...(Cols) > 0U)
  [[nodiscard]] Result<detail::RowType<Cols...>> Decode() const {
    if (values_.size() < sizeof...(Cols)) {
      return std::unexpected(Error::OutOfRange("query result has fewer columns than requested"));
    }
    if constexpr (sizeof...(Cols) == 1U) {
      return Get<detail::RowType<Cols...>>(0U);
    } else {
      return DecodeTupleImpl<Cols...>(std::index_sequence_for<Cols...>{});
    }
  }

 private:
  template <SqlReadable... Cols, std::size_t... Is>
  [[nodiscard]] Result<std::tuple<Cols...>> DecodeTupleImpl(std::index_sequence<Is...>) const {
    std::tuple<std::optional<Cols>...> decoded{};
    std::optional<Error> first_error;
    const auto decode_one = [&]<std::size_t I, typename Col>() {
      if (first_error.has_value()) {
        return;
      }
      auto val = SqlColumnReader<std::remove_cvref_t<Col>>::Read(values_[I]);
      if (!val.has_value()) {
        first_error = std::move(val.error());
        return;
      }
      std::get<I>(decoded).emplace(std::move(*val));
    };
    (decode_one.template operator()<Is, Cols>(), ...);
    if (first_error.has_value()) {
      return std::unexpected(std::move(*first_error));
    }
    // Every std::optional in `decoded` is guaranteed engaged when `first_error` is empty.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    return std::tuple<Cols...>{std::move(*std::get<Is>(decoded))...};
  }

  std::span<const SqlValue> values_{};
};

template <SqlReadable... Cols>
  requires(sizeof...(Cols) > 0U)
class QueryRange final {
 public:
  using RowValue = detail::RowType<Cols...>;

  class Iterator final {
   public:
    using iterator_concept = std::input_iterator_tag;
    using difference_type = std::ptrdiff_t;
    using value_type = Result<RowValue>;

    Iterator() noexcept = default;
    explicit Iterator(QueryRange* range) noexcept : range_(range) {}

    Iterator(const Iterator&) = delete;
    Iterator& operator=(const Iterator&) = delete;
    Iterator(Iterator&&) noexcept = default;
    Iterator& operator=(Iterator&&) noexcept = default;

    [[nodiscard]] Result<RowValue>& operator*() const noexcept {
      if (range_ == nullptr || range_->done_ || !range_->current_.has_value()) {
        static constexpr std::string_view kInvalidMessage = "query iterator is not dereferenceable";
        thread_local Result<RowValue> invalid{std::unexpected(Error::Misuse(kInvalidMessage))};
        if (invalid.has_value() || invalid.error().code() != ErrorCode::Misuse ||
            invalid.error().message() != kInvalidMessage) {
          invalid = std::unexpected(Error::Misuse(kInvalidMessage));
        }
        return invalid;
      }
      // Guarded above by `!range_->current_.has_value()`.
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      return *range_->current_;
    }

    Iterator& operator++() {
      if (range_ != nullptr) {
        range_->Advance();
      }
      return *this;
    }

    void operator++(int) {
      if (range_ != nullptr) {
        range_->Advance();
      }
    }

    [[nodiscard]] bool operator==(std::default_sentinel_t) const noexcept {
      return range_ == nullptr || range_->done_;
    }

   private:
    QueryRange* range_ = nullptr;
  };

  explicit QueryRange(WriteStatement statement) noexcept : statement_(std::move(statement)) {}

  QueryRange(const QueryRange&) = delete;
  QueryRange& operator=(const QueryRange&) = delete;

  QueryRange(QueryRange&& other) noexcept(std::is_nothrow_move_constructible_v<RowValue>)
      : statement_(std::move(other.statement_)),
        started_(std::exchange(other.started_, true)),
        done_(std::exchange(other.done_, true)),
        failed_(std::exchange(other.failed_, false)) {
    if (other.current_.has_value()) {
      current_.emplace(std::move(*other.current_));
      other.current_.reset();
    }
  }

  QueryRange& operator=(QueryRange&& other) noexcept(
      std::is_nothrow_move_constructible_v<RowValue> &&
      std::is_nothrow_move_assignable_v<RowValue>) {
    if (this != &other) {
      current_.reset();
      statement_ = std::move(other.statement_);
      if (other.current_.has_value()) {
        current_.emplace(std::move(*other.current_));
        other.current_.reset();
      }
      started_ = std::exchange(other.started_, true);
      done_ = std::exchange(other.done_, true);
      failed_ = std::exchange(other.failed_, false);
    }
    return *this;
  }

  ~QueryRange() = default;

  [[nodiscard]] Iterator begin() {
    if (!started_) {
      started_ = true;
      Advance();
    }
    return Iterator{this};
  }

  [[nodiscard]] std::default_sentinel_t end() const noexcept { return std::default_sentinel; }

 private:
  void Advance() {
    if (done_ || failed_) {
      done_ = true;
      current_.reset();
      return;
    }
    auto step = statement_.Step();
    if (!step.has_value()) {
      failed_ = true;
      current_.emplace(std::unexpected(std::move(step.error())));
      return;
    }
    if (*step == WriteStep::Done) {
      done_ = true;
      current_.reset();
      return;
    }
    auto decoded = RowView{statement_.row()}.Decode<Cols...>();
    if (!decoded.has_value()) {
      failed_ = true;
      current_.emplace(std::unexpected(std::move(decoded.error())));
      return;
    }
    current_.emplace(std::move(*decoded));
  }

  WriteStatement statement_;
  std::optional<Result<RowValue>> current_{};
  bool started_ = false;
  bool done_ = false;
  bool failed_ = false;
};

class Statement final {
 public:
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;
  Statement(Statement&&) noexcept = default;
  Statement& operator=(Statement&&) noexcept = default;
  ~Statement() = default;

  [[nodiscard]] bool valid() const noexcept { return stmt_.valid(); }
  [[nodiscard]] std::string_view sql() const noexcept { return stmt_.sql().bytes(); }
  [[nodiscard]] std::size_t parameter_count() const noexcept { return stmt_.parameter_count(); }
  [[nodiscard]] std::size_t column_count() const noexcept { return stmt_.result_columns().size(); }

  template <SqlBindable T>
  [[nodiscard]] Status Bind(std::size_t one_based_index, const T& value) {
    return SqlBinder<std::decay_t<const T>>::Bind(stmt_, one_based_index, value);
  }

  template <SqlBindable T>
  [[nodiscard]] Status Bind(std::string_view parameter_name, const T& value) {
    const std::size_t idx = stmt_.parameter_index(parameter_name);
    if (idx == 0U) {
      return std::unexpected(Error::NotFound("named SQL parameter not found"));
    }
    return SqlBinder<std::decay_t<const T>>::Bind(stmt_, idx, value);
  }

  template <SqlBindable... Args>
  [[nodiscard]] Status BindAll(const Args&... args) {
    if constexpr (sizeof...(Args) == 0U) {
      return {};
    } else {
      return BindAllImpl(std::index_sequence_for<Args...>{}, args...);
    }
  }

  [[nodiscard]] Status ClearBindings() { return stmt_.ClearBindings(); }
  [[nodiscard]] Result<WriteStep> Step() { return stmt_.Step(); }
  [[nodiscard]] RowView Row() const noexcept { return RowView{stmt_.row()}; }
  [[nodiscard]] Status Reset() {
    if (stmt_.TryResetFast()) {
      return {};
    }
    return stmt_.Reset();
  }
  [[nodiscard]] Status Finalize() { return stmt_.Finalize(); }

  template <SqlBindable... Args>
  [[nodiscard]] Status Execute(const Args&... args) {
    if (!stmt_.valid()) {
      return std::unexpected(Error::Misuse("statement is finalized or moved from"));
    }
    // Clear any stale prior step error before reusing the prepared statement.
    [[maybe_unused]] const Status prior_reset = Reset();
    if constexpr (sizeof...(Args) > 0U) {
      if (auto bound = BindAll(args...); !bound.has_value()) {
        return bound;
      }
    }
    while (true) {
      WriteStep step = WriteStep::Done;
      if (!stmt_.TryStepFast(step)) {
        auto slow = stmt_.Step();
        if (!slow.has_value()) {
          [[maybe_unused]] const Status cleanup = Reset();
          return std::unexpected(std::move(slow.error()));
        }
        step = *slow;
      }
      if (step == WriteStep::Done) {
        break;
      }
    }
    return Reset();
  }

  [[nodiscard]] WriteStatement& raw() noexcept { return stmt_; }
  [[nodiscard]] const WriteStatement& raw() const noexcept { return stmt_; }

 private:
  friend class Database;

  explicit Statement(WriteStatement stmt) noexcept : stmt_(std::move(stmt)) {}

  template <std::size_t... Is, SqlBindable... Args>
  [[nodiscard]] Status BindAllImpl(std::index_sequence<Is...>, const Args&... args) {
    Status status{};
    const auto bind_one = [&](std::size_t idx, const auto& val) {
      if (!status.has_value()) {
        return;
      }
      status = SqlBinder<std::decay_t<decltype(val)>>::Bind(stmt_, idx, val);
    };
    (bind_one(Is + 1U, args), ...);
    return status;
  }

  WriteStatement stmt_;
};

class Database;

class Transaction final {
 public:
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  Transaction(Transaction&& other) noexcept
      : session_(std::exchange(other.session_, nullptr)),
        active_(std::exchange(other.active_, false)) {}

  Transaction& operator=(Transaction&& other) noexcept {
    if (this != &other) {
      RollbackQuietly();
      session_ = std::exchange(other.session_, nullptr);
      active_ = std::exchange(other.active_, false);
    }
    return *this;
  }

  ~Transaction() { RollbackQuietly(); }

  [[nodiscard]] bool active() const noexcept { return active_ && session_ != nullptr; }

  [[nodiscard]] Status Commit() {
    if (!active()) {
      return std::unexpected(Error::Misuse("transaction is no longer active"));
    }
    Status st = detail::ExecuteSessionSql(*session_, "COMMIT;");
    if (st.has_value() || session_->autocommit()) {
      active_ = false;
    }
    return st;
  }

  [[nodiscard]] Status Rollback() {
    if (!active()) {
      return std::unexpected(Error::Misuse("transaction is no longer active"));
    }
    if (session_->autocommit()) {
      active_ = false;
      return {};
    }
    Status st = detail::ExecuteSessionSql(*session_, "ROLLBACK;");
    if (st.has_value() || session_->autocommit()) {
      active_ = false;
    }
    return st;
  }

 private:
  friend class Database;

  explicit Transaction(WriteSession* session) noexcept : session_(session), active_(true) {}

  void RollbackQuietly() noexcept {
    if (active_ && session_ != nullptr && !session_->autocommit()) {
      try {
        [[maybe_unused]] const Status rb = detail::ExecuteSessionSql(*session_, "ROLLBACK;");
      } catch (...) {
        active_ = false;
        return;
      }
    }
    active_ = false;
  }

  WriteSession* session_ = nullptr;
  bool active_ = false;
};

class Savepoint final {
 public:
  Savepoint(const Savepoint&) = delete;
  Savepoint& operator=(const Savepoint&) = delete;

  Savepoint(Savepoint&& other) noexcept
      : session_(std::exchange(other.session_, nullptr)),
        quoted_name_(std::move(other.quoted_name_)),
        active_(std::exchange(other.active_, false)) {}

  Savepoint& operator=(Savepoint&& other) noexcept {
    if (this != &other) {
      RollbackAndReleaseQuietly();
      session_ = std::exchange(other.session_, nullptr);
      quoted_name_ = std::move(other.quoted_name_);
      active_ = std::exchange(other.active_, false);
    }
    return *this;
  }

  ~Savepoint() { RollbackAndReleaseQuietly(); }

  [[nodiscard]] bool active() const noexcept { return active_ && session_ != nullptr; }

  [[nodiscard]] Status Release() {
    if (!active()) {
      return std::unexpected(Error::Misuse("savepoint is no longer active"));
    }
    try {
      Status st = detail::ExecuteSessionSql(*session_, "RELEASE SAVEPOINT " + quoted_name_ + ";");
      if (st.has_value()) {
        active_ = false;
      }
      return st;
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Status RollbackTo() {
    if (!active()) {
      return std::unexpected(Error::Misuse("savepoint is no longer active"));
    }
    try {
      return detail::ExecuteSessionSql(*session_, "ROLLBACK TO SAVEPOINT " + quoted_name_ + ";");
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

 private:
  friend class Database;

  Savepoint(WriteSession* session, std::string quoted_name) noexcept
      : session_(session), quoted_name_(std::move(quoted_name)), active_(true) {}

  void RollbackAndReleaseQuietly() noexcept {
    if (active_ && session_ != nullptr) {
      try {
        [[maybe_unused]] const Status rb =
            detail::ExecuteSessionSql(*session_, "ROLLBACK TO SAVEPOINT " + quoted_name_ + ";");
        [[maybe_unused]] const Status rel =
            detail::ExecuteSessionSql(*session_, "RELEASE SAVEPOINT " + quoted_name_ + ";");
      } catch (...) {
        active_ = false;
        return;
      }
    }
    active_ = false;
  }

  WriteSession* session_ = nullptr;
  std::string quoted_name_{};
  bool active_ = false;
};

class Database final {
 public:
  [[nodiscard]] static Result<Database> Open(std::string_view path, DatabaseOptions options = {}) {
    const WriteSessionOptions ws_opts{
        .temporary_storage = options.temporary_storage,
        .read_only = options.read_only,
        .create_if_missing = options.create_if_missing,
    };
    auto session = WriteSession::Open(path, ws_opts);
    if (!session.has_value()) {
      return std::unexpected(std::move(session.error()));
    }
    return ConfigureOpened(std::move(*session), options);
  }

  [[nodiscard]] static Result<Database> OpenInMemory(DatabaseOptions options = {}) {
    options.wal_mode = false;
    return Open(":memory:", options);
  }

  [[nodiscard]] static Result<Database> Open(std::unique_ptr<Vfs> vfs, std::string_view path,
                                             DatabaseOptions options = {}) {
    const WriteSessionOptions ws_opts{
        .temporary_storage = options.temporary_storage,
        .read_only = options.read_only,
        .create_if_missing = options.create_if_missing,
    };
    auto session = WriteSession::Open(std::move(vfs), path, ws_opts);
    if (!session.has_value()) {
      return std::unexpected(std::move(session.error()));
    }
    return ConfigureOpened(std::move(*session), options);
  }

  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;
  Database(Database&&) noexcept = default;
  Database& operator=(Database&&) noexcept = default;
  ~Database() = default;

  [[nodiscard]] bool valid() const noexcept { return session_.valid(); }
  [[nodiscard]] bool read_only() const noexcept { return session_.read_only(); }
  [[nodiscard]] bool in_memory() const noexcept { return session_.in_memory(); }
  [[nodiscard]] std::string_view path() const noexcept { return session_.path(); }
  [[nodiscard]] bool autocommit() const noexcept { return session_.autocommit(); }
  [[nodiscard]] bool wal_mode() const noexcept { return session_.wal_mode(); }
  [[nodiscard]] std::uint64_t changes() const noexcept { return session_.changes(); }
  [[nodiscard]] std::uint64_t total_changes() const noexcept { return session_.total_changes(); }
  [[nodiscard]] std::int64_t last_insert_rowid() const noexcept {
    return session_.last_insert_rowid();
  }
  void SetBusyTimeout(std::chrono::milliseconds timeout) { session_.SetBusyTimeout(timeout); }
  void Interrupt() noexcept { session_.Interrupt(); }

  [[nodiscard]] Result<WriteSession::CheckpointResult> CheckpointWal(
      WriteSession::CheckpointMode mode = WriteSession::CheckpointMode::Passive) {
    return session_.CheckpointWal(mode);
  }

  [[nodiscard]] Status Execute(std::string_view sql) {
    return detail::ExecuteSessionSql(session_, sql);
  }

  template <SqlBindable... Args>
    requires(sizeof...(Args) > 0U)
  [[nodiscard]] Status Execute(std::string_view sql, const Args&... args) {
    auto stmt = Prepare(sql);
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    return stmt->Execute(args...);
  }

  [[nodiscard]] Result<Statement> Prepare(std::string_view sql) {
    auto prepared = session_.Prepare(Utf8View{sql});
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (!prepared->statement.has_value()) {
      return std::unexpected(Error::Misuse("SQL string contains no executable statement"));
    }
    std::size_t offset = prepared->next_offset.value();
    while (offset < sql.size()) {
      auto trailing = session_.Prepare(Utf8View{sql.substr(offset)});
      if (!trailing.has_value()) {
        [[maybe_unused]] const Status fin = prepared->statement->Finalize();
        return std::unexpected(std::move(trailing.error()));
      }
      if (trailing->statement.has_value()) {
        [[maybe_unused]] const Status fin_tail = trailing->statement->Finalize();
        [[maybe_unused]] const Status fin = prepared->statement->Finalize();
        return std::unexpected(Error::Misuse("Prepare() accepts a single SQL statement"));
      }
      if (trailing->next_offset.value() == 0U) {
        break;
      }
      offset += trailing->next_offset.value();
    }
    return Statement{std::move(*prepared->statement)};
  }

  template <SqlReadable... Cols, SqlBindable... Args>
    requires(sizeof...(Cols) > 0U)
  [[nodiscard]] Result<QueryRange<Cols...>> Query(std::string_view sql, const Args&... args) {
    auto stmt = Prepare(sql);
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    if constexpr (sizeof...(Args) > 0U) {
      if (auto bound = stmt->BindAll(args...); !bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
    }
    return Result<QueryRange<Cols...>>{std::in_place, std::move(stmt->raw())};
  }

  template <SqlOwningReadable... Cols, SqlBindable... Args>
    requires(sizeof...(Cols) > 0U)
  [[nodiscard]] Result<std::optional<detail::RowType<Cols...>>> QueryRow(std::string_view sql,
                                                                         const Args&... args) {
    auto stmt = Prepare(sql);
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    if constexpr (sizeof...(Args) > 0U) {
      if (auto bound = stmt->BindAll(args...); !bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
    }
    auto step = stmt->Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status fin = stmt->Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      if (auto fin = stmt->Finalize(); !fin.has_value()) {
        return std::unexpected(std::move(fin.error()));
      }
      return std::optional<detail::RowType<Cols...>>{std::nullopt};
    }
    auto decoded = stmt->Row().Decode<Cols...>();
    if (!decoded.has_value()) {
      [[maybe_unused]] const Status fin = stmt->Finalize();
      return std::unexpected(std::move(decoded.error()));
    }
    // Explicitly finalize and check commit status (critical for DML ... RETURNING in autocommit!).
    if (auto fin = stmt->Finalize(); !fin.has_value()) {
      return std::unexpected(std::move(fin.error()));
    }
    return std::optional<detail::RowType<Cols...>>{std::move(*decoded)};
  }

  template <SqlOwningReadable T, SqlBindable... Args>
  [[nodiscard]] Result<T> QueryScalar(std::string_view sql, const Args&... args) {
    auto row = QueryRow<T>(sql, args...);
    if (!row.has_value()) {
      return std::unexpected(std::move(row.error()));
    }
    if (!row->has_value()) {
      return std::unexpected(Error::NotFound("QueryScalar returned zero rows"));
    }
    return std::move(**row);
  }

  template <SqlOwningReadable... Cols, SqlBindable... Args>
    requires(sizeof...(Cols) > 0U)
  [[nodiscard]] Result<std::vector<detail::RowType<Cols...>>> QueryAll(std::string_view sql,
                                                                       const Args&... args) {
    auto query = Query<Cols...>(sql, args...);
    if (!query.has_value()) {
      return std::unexpected(std::move(query.error()));
    }
    std::vector<detail::RowType<Cols...>> rows;
    try {
      for (auto&& item : *query) {
        if (!item.has_value()) {
          return std::unexpected(std::move(item.error()));
        }
        rows.push_back(std::move(*item));
      }
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
    return rows;
  }

  [[nodiscard]] Result<Transaction> BeginTransaction(
      TransactionMode mode = TransactionMode::Deferred) {
    std::string_view sql = "BEGIN DEFERRED;";
    switch (mode) {
      case TransactionMode::Deferred:
        sql = "BEGIN DEFERRED;";
        break;
      case TransactionMode::Immediate:
        sql = "BEGIN IMMEDIATE;";
        break;
      case TransactionMode::Exclusive:
        sql = "BEGIN EXCLUSIVE;";
        break;
      case TransactionMode::Concurrent:
        sql = "BEGIN CONCURRENT;";
        break;
    }
    if (auto st = Execute(sql); !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
    return Transaction{&session_};
  }

  [[nodiscard]] Result<Transaction> BeginConcurrent() {
    return BeginTransaction(TransactionMode::Concurrent);
  }

  [[nodiscard]] Result<Savepoint> BeginSavepoint(std::string_view name) {
    if (name.empty()) {
      return std::unexpected(Error::Misuse("savepoint name cannot be empty"));
    }
    try {
      std::string quoted = detail::QuoteSavepointIdentifier(name);
      if (auto st = Execute("SAVEPOINT " + quoted + ";"); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      return Savepoint{&session_, std::move(quoted)};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  template <typename Fn>
  [[nodiscard]] auto WithTransaction(TransactionMode mode, Fn&& fn)
      -> std::invoke_result_t<Fn, Database&> {
    using Ret = std::invoke_result_t<Fn, Database&>;
    static_assert(detail::IsResult<Ret>::value,
                  "WithTransaction callback must return modern_sqlite::Status or Result<T>");
    auto tx = BeginTransaction(mode);
    if (!tx.has_value()) {
      return std::unexpected(std::move(tx.error()));
    }
    auto res = std::invoke(std::forward<Fn>(fn), *this);
    if (!res.has_value()) {
      return res;
    }
    if (auto committed = tx->Commit(); !committed.has_value()) {
      return std::unexpected(std::move(committed.error()));
    }
    return res;
  }

  template <typename Fn>
  [[nodiscard]] auto WithConcurrentRetry(
      std::size_t max_retries, Fn&& fn,
      std::chrono::microseconds initial_backoff = std::chrono::microseconds{100})
      -> std::invoke_result_t<Fn&, Database&> {
    using Ret = std::invoke_result_t<Fn&, Database&>;
    static_assert(detail::IsResult<Ret>::value,
                  "WithConcurrentRetry callback must return modern_sqlite::Status or Result<T>");
    for (std::size_t attempt = 0U;; ++attempt) {
      auto res = WithTransaction(TransactionMode::Concurrent, fn);
      if (res.has_value()) {
        return res;
      }
      const ErrorCode code = res.error().code();
      const bool retryable = (code == ErrorCode::Busy || code == ErrorCode::Locked);
      if (!retryable || attempt >= max_retries) {
        return res;
      }
      const auto shift = static_cast<unsigned>(attempt < 6U ? attempt : 6U);
      const auto scale = static_cast<std::int64_t>(std::uint64_t{1} << shift);
      if (initial_backoff.count() > 0) {
        constexpr std::int64_t kMaxRep = (std::numeric_limits<std::int64_t>::max)();
        const std::int64_t clamped_us = (initial_backoff.count() > kMaxRep / scale)
                                            ? kMaxRep
                                            : (initial_backoff.count() * scale);
        std::this_thread::sleep_for(std::chrono::microseconds{clamped_us});
      } else {
        std::this_thread::yield();
      }
    }
  }

  template <typename Fn>
  [[nodiscard]] Status CreateFunction(
      std::string name, Fn&& fn,
      FunctionDeterminism determinism = FunctionDeterminism::Deterministic) {
    using DecayedFn = std::decay_t<Fn>;
    using Traits = detail::CallableTraits<DecayedFn>;
    using ArgsTuple = typename Traits::ArgsTuple;
    using ReturnType = typename Traits::ReturnType;
    static_assert(!std::is_void_v<ReturnType> && !std::is_same_v<ReturnType, Status>,
                  "CreateFunction callback must return a SQL-bindable value or Result<T>");

    if constexpr (std::is_pointer_v<std::remove_cvref_t<Fn>>) {
      if (fn == nullptr) {
        return std::unexpected(Error::Misuse("CreateFunction callback pointer cannot be null"));
      }
    }

    try {
      auto holder = std::make_shared<DecayedFn>(std::forward<Fn>(fn));
      const CustomScalarFunctionCallback trampoline = [](const ScalarFunctionContext&,
                                                         std::span<const SqlValue> args,
                                                         void* user_data) -> Result<SqlValue> {
        auto* callable = static_cast<DecayedFn*>(user_data);
        return InvokeTypedUdf<DecayedFn, ReturnType, ArgsTuple>(
            *callable, args, std::make_index_sequence<Traits::kArity>{});
      };
      return session_.RegisterScalarFunction(std::move(name), FunctionArity::Exact(Traits::kArity),
                                             determinism, trampoline, std::move(holder));
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Status RemoveFunction(std::string_view name,
                                      std::optional<FunctionArity> arity = std::nullopt) {
    return session_.RemoveFunction(name, arity);
  }

  [[nodiscard]] WriteSession& session() noexcept { return session_; }
  [[nodiscard]] const WriteSession& session() const noexcept { return session_; }

 private:
  explicit Database(WriteSession session) noexcept : session_(std::move(session)) {}

  [[nodiscard]] static Result<Database> ConfigureOpened(WriteSession session,
                                                        const DatabaseOptions& options) {
    if (options.busy_timeout.count() > 0) {
      session.SetBusyTimeout(options.busy_timeout);
    }
    if (options.foreign_keys) {
      (void)session.SetForeignKeys(true);
    }
    if (options.wal_mode && !options.read_only && !session.in_memory()) {
      auto wal = session.SetWalMode(true);
      if (!wal.has_value()) {
        return std::unexpected(std::move(wal.error()));
      }
    }
    return Database{std::move(session)};
  }

  template <typename Fn, typename Ret, typename ArgsTuple, std::size_t... Is>
  [[nodiscard]] static Result<SqlValue> InvokeTypedUdf(Fn& fn, std::span<const SqlValue> args,
                                                       std::index_sequence<Is...>) {
    if (args.size() != sizeof...(Is)) {
      return std::unexpected(Error::Misuse("UDF argument count mismatch"));
    }
    const auto invoke_and_box = [&](auto&&... decoded_args) -> Result<SqlValue> {
      try {
        if constexpr (detail::IsResult<Ret>::value) {
          auto result = std::invoke(fn, std::forward<decltype(decoded_args)>(decoded_args)...);
          if (!result.has_value()) {
            return std::unexpected(std::move(result.error()));
          }
          using Inner = typename Ret::value_type;
          return SqlBinder<std::decay_t<const Inner>>::ToValue(*result);
        } else {
          const auto result =
              std::invoke(fn, std::forward<decltype(decoded_args)>(decoded_args)...);
          return SqlBinder<std::decay_t<const Ret>>::ToValue(result);
        }
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::exception& ex) {
        return std::unexpected(Error::Make(ErrorCode::Generic, ex.what()));
      } catch (...) {
        return std::unexpected(Error::Generic("scalar function threw an unknown exception"));
      }
    };
    if constexpr (sizeof...(Is) == 0U) {
      return invoke_and_box();
    } else {
      std::tuple<std::optional<std::remove_cvref_t<std::tuple_element_t<Is, ArgsTuple>>>...>
          decoded{};
      std::optional<Error> decode_error;
      const auto decode_arg = [&]<std::size_t I>() {
        if (decode_error.has_value()) {
          return;
        }
        using ArgT = std::remove_cvref_t<std::tuple_element_t<I, ArgsTuple>>;
        auto val = SqlColumnReader<ArgT>::Read(args[I]);
        if (!val.has_value()) {
          decode_error = std::move(val.error());
          return;
        }
        std::get<I>(decoded).emplace(std::move(*val));
      };
      (decode_arg.template operator()<Is>(), ...);
      if (decode_error.has_value()) {
        return std::unexpected(std::move(*decode_error));
      }
      // Every std::optional in `decoded` is guaranteed engaged when `decode_error` is empty.
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      return invoke_and_box(std::move(*std::get<Is>(decoded))...);
    }
  }

  WriteSession session_;
};

}  // namespace modern_sqlite

#include "modern_sqlite/connection_pool.hpp"

#endif  // MODERN_SQLITE_DATABASE_HPP_
