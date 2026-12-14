#ifndef MODERN_SQLITE_BASE_BYTES_HPP_
#define MODERN_SQLITE_BASE_BYTES_HPP_

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

namespace modern_sqlite {

using ByteView = std::span<const std::byte>;
using MutableByteView = std::span<std::byte>;

class ByteOffset {
 public:
  constexpr ByteOffset() noexcept = default;
  constexpr explicit ByteOffset(std::size_t value) noexcept : value_(value) {}

  [[nodiscard]] constexpr std::size_t value() const noexcept { return value_; }

  constexpr auto operator<=>(const ByteOffset&) const noexcept = default;

 private:
  std::size_t value_ = 0;
};

class ByteCount {
 public:
  constexpr ByteCount() noexcept = default;
  constexpr explicit ByteCount(std::size_t value) noexcept : value_(value) {}

  [[nodiscard]] constexpr std::size_t value() const noexcept { return value_; }

  constexpr auto operator<=>(const ByteCount&) const noexcept = default;

 private:
  std::size_t value_ = 0;
};

enum class ByteError {
  OutOfRange,
  DestinationTooSmall,
};

[[nodiscard]] inline ByteView AsBytes(std::string_view value) noexcept {
  if (value.empty()) {
    return {};
  }
  return std::as_bytes(std::span<const char>{value.data(), value.size()});
}

[[nodiscard]] inline MutableByteView AsWritableBytes(std::span<char> value) noexcept {
  if (value.empty()) {
    return {};
  }
  return std::as_writable_bytes(value);
}

[[nodiscard]] inline std::string_view AsStringView(ByteView value) noexcept {
  if (value.empty()) {
    return {};
  }
  return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] inline std::expected<ByteView, ByteError> Slice(ByteView value, ByteOffset offset,
                                                              ByteCount count) noexcept {
  if (offset.value() > value.size() || count.value() > value.size() - offset.value()) {
    return std::unexpected(ByteError::OutOfRange);
  }
  return value.subspan(offset.value(), count.value());
}

[[nodiscard]] inline std::expected<MutableByteView, ByteError> Slice(MutableByteView value,
                                                                     ByteOffset offset,
                                                                     ByteCount count) noexcept {
  if (offset.value() > value.size() || count.value() > value.size() - offset.value()) {
    return std::unexpected(ByteError::OutOfRange);
  }
  return value.subspan(offset.value(), count.value());
}

class ByteBuffer {
 public:
  static constexpr std::size_t kAllocationHeaderBytes = sizeof(std::size_t);

  constexpr ByteBuffer() noexcept = default;
  explicit ByteBuffer(ByteCount size);

  ByteBuffer(const ByteBuffer&) = delete;
  ByteBuffer& operator=(const ByteBuffer&) = delete;
  ByteBuffer(ByteBuffer&&) noexcept = default;
  ByteBuffer& operator=(ByteBuffer&&) noexcept = default;
  ~ByteBuffer() = default;

  [[nodiscard]] static ByteBuffer CopyOf(ByteView value);
  [[nodiscard]] ByteBuffer Clone() const;

  [[nodiscard]] ByteCount size() const noexcept { return ByteCount{byte_size()}; }
  [[nodiscard]] ByteCount capacity() const noexcept { return ByteCount{byte_size()}; }
  [[nodiscard]] bool empty() const noexcept { return storage_ == nullptr; }
  [[nodiscard]] const std::byte* data() const noexcept {
    return storage_ != nullptr ? (storage_.get() + kHeaderBytes) : nullptr;
  }
  [[nodiscard]] ByteView view() const noexcept {
    if (storage_ == nullptr) {
      return {};
    }
    return ByteView{storage_.get() + kHeaderBytes, byte_size()};
  }
  [[nodiscard]] MutableByteView mutable_view() noexcept {
    if (storage_ == nullptr) {
      return {};
    }
    return MutableByteView{storage_.get() + kHeaderBytes, byte_size()};
  }

 private:
  static constexpr std::size_t kHeaderBytes = kAllocationHeaderBytes;

  [[nodiscard]] std::size_t byte_size() const noexcept {
    if (storage_ == nullptr) {
      return 0U;
    }
    std::size_t count = 0U;
    std::memcpy(&count, storage_.get(), sizeof(count));
    return count;
  }

  explicit ByteBuffer(std::unique_ptr<std::byte[]> storage) noexcept
      : storage_(std::move(storage)) {}

  std::unique_ptr<std::byte[]> storage_;
};

static_assert(sizeof(ByteBuffer) == sizeof(void*));

class SharedByteBuffer {
 public:
  constexpr SharedByteBuffer() noexcept = default;
  [[nodiscard]] static SharedByteBuffer FromBuffer(ByteBuffer buffer);

  SharedByteBuffer(const SharedByteBuffer& other) noexcept : block_(Acquire(other.block_.get())) {}
  SharedByteBuffer& operator=(const SharedByteBuffer& other) noexcept {
    if (this != &other) {
      block_.reset(Acquire(other.block_.get()));
    }
    return *this;
  }
  SharedByteBuffer(SharedByteBuffer&&) noexcept = default;
  SharedByteBuffer& operator=(SharedByteBuffer&&) noexcept = default;
  ~SharedByteBuffer() = default;

  [[nodiscard]] explicit operator bool() const noexcept { return block_ != nullptr; }
  [[nodiscard]] bool empty() const noexcept { return block_ == nullptr || block_->bytes.empty(); }
  [[nodiscard]] ByteCount size() const noexcept {
    return block_ != nullptr ? block_->bytes.size() : ByteCount{0};
  }
  [[nodiscard]] ByteCount capacity() const noexcept {
    return block_ != nullptr ? block_->bytes.capacity() : ByteCount{0};
  }
  [[nodiscard]] ByteView view() const noexcept {
    return block_ != nullptr ? block_->bytes.view() : ByteView{};
  }
  [[nodiscard]] std::size_t use_count() const noexcept {
    return block_ != nullptr ? block_->refs.load(std::memory_order_acquire) : 0U;
  }
  void reset() noexcept { block_.reset(); }

 private:
  struct ControlBlock {
    std::atomic<std::size_t> refs{1U};
    ByteBuffer bytes;

    explicit ControlBlock(ByteBuffer buffer) noexcept : bytes(std::move(buffer)) {}
  };

  struct Deleter {
    void operator()(ControlBlock* block) const noexcept {
      if (block != nullptr && block->refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        std::unique_ptr<ControlBlock>{block}.reset();
      }
    }
  };

  [[nodiscard]] static ControlBlock* Acquire(ControlBlock* block) noexcept {
    if (block != nullptr) {
      block->refs.fetch_add(1U, std::memory_order_relaxed);
    }
    return block;
  }

  explicit SharedByteBuffer(std::unique_ptr<ControlBlock, Deleter> block) noexcept
      : block_(std::move(block)) {}

  std::unique_ptr<ControlBlock, Deleter> block_{};
};

static_assert(sizeof(SharedByteBuffer) == sizeof(void*));

[[nodiscard]] inline std::expected<void, ByteError> CopyBytes(MutableByteView destination,
                                                              ByteView source) noexcept {
  if (destination.size() < source.size()) {
    return std::unexpected(ByteError::DestinationTooSmall);
  }
  if (!source.empty()) {
    std::memmove(destination.data(), source.data(), source.size());
  }
  return {};
}

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BASE_BYTES_HPP_
