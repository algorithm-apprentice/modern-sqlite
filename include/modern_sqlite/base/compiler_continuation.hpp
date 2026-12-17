#ifndef MODERN_SQLITE_BASE_COMPILER_CONTINUATION_HPP_
#define MODERN_SQLITE_BASE_COMPILER_CONTINUATION_HPP_

#include <array>
#include <cassert>
#include <cstddef>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace modern_sqlite::compiler_detail {

// Internal storage shared by source-defined and header-defined compiler walks.
template <typename Frame, std::size_t InlineCap = 1U>
class ContinuationStack final {
  static_assert(InlineCap >= 1U);
  static_assert(std::is_nothrow_move_constructible_v<Frame>);
  static_assert(std::is_nothrow_destructible_v<Frame>);

  using RawArray = Frame[InlineCap];  // NOLINT(modernize-avoid-c-arrays)

 public:
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,modernize-use-equals-default)
  ContinuationStack() noexcept {}
  ContinuationStack(const ContinuationStack&) = delete;
  ContinuationStack& operator=(const ContinuationStack&) = delete;
  ContinuationStack(ContinuationStack&&) = delete;
  ContinuationStack& operator=(ContinuationStack&&) = delete;

  ~ContinuationStack() noexcept {
    while (!overflow_.empty()) {
      overflow_.pop_back();
    }
    if constexpr (!std::is_trivially_destructible_v<Frame>) {
      Frame* const base = InlineData();
      while (inline_size_ > 0U) {
        std::destroy_at(base + (--inline_size_));
      }
    }
  }

  [[nodiscard]] bool empty() const noexcept { return inline_size_ == 0U; }

  [[nodiscard]] std::size_t size() const noexcept { return overflow_.size() + inline_size_; }

  void Push(Frame&& frame) {
    if (inline_size_ < InlineCap) {
      assert(overflow_.empty());
      std::construct_at(InlineData() + inline_size_, std::move(frame));
      ++inline_size_;
    } else {
      if (overflow_.size() == overflow_.capacity()) {
        const auto capacity = overflow_.capacity();
        const auto maximum = overflow_.max_size();
        const auto grown = capacity > maximum / 2U ? maximum : capacity * 2U;
        overflow_.reserve(capacity == 0U ? (maximum == 0U ? 0U : 1U) : grown);
      }
      overflow_.push_back(std::move(frame));
    }
  }

  [[nodiscard]] Frame Pop() noexcept {
    assert(inline_size_ > 0U);
    if (!overflow_.empty()) {
      Frame frame = std::move(overflow_.back());
      overflow_.pop_back();
      return frame;
    }
    Frame* const slot = InlineData() + (--inline_size_);
    Frame frame = std::move(*slot);
    if constexpr (!std::is_trivially_destructible_v<Frame>) {
      std::destroy_at(slot);
    }
    return frame;
  }

 private:
  [[nodiscard]] Frame* InlineData() noexcept {
    return *std::launder(static_cast<RawArray*>(static_cast<void*>(inline_raw_.data())));
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  alignas(Frame) std::array<std::byte, sizeof(Frame) * InlineCap> inline_raw_;
  std::size_t inline_size_ = 0U;
  std::vector<Frame> overflow_{};
};

// Stack-first contiguous buffer for trivially copyable compiler scratch tables.
template <typename T>
[[nodiscard]] constexpr T MakeSmallBufferDefault() noexcept {
  if constexpr (std::is_default_constructible_v<T>) {
    return T{};
  } else {
    return T{0};
  }
}

template <typename T, std::size_t InlineCap>
class SmallBuffer final {
  static_assert(InlineCap >= 1U);
  static_assert(std::is_trivially_copyable_v<T>);

  using RawArray = T[InlineCap];  // NOLINT(modernize-avoid-c-arrays)

 public:
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,modernize-use-equals-default)
  SmallBuffer() noexcept {}
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallBuffer(const SmallBuffer& other) : size_(other.size_), using_heap_(other.using_heap_) {
    if (using_heap_) {
      heap_ = other.heap_;
    } else {
      T* const dst = InlineData();
      const T* const src = other.InlineData();
      for (std::size_t index = 0; index < size_; ++index) {
        std::construct_at(dst + index, src[index]);
      }
    }
  }
  SmallBuffer& operator=(const SmallBuffer& other) {
    if (this != &other) {
      if (other.using_heap_) {
        heap_ = other.heap_;
        using_heap_ = true;
      } else {
        heap_.clear();
        using_heap_ = false;
        T* const dst = InlineData();
        const T* const src = other.InlineData();
        for (std::size_t index = 0; index < other.size_; ++index) {
          std::construct_at(dst + index, src[index]);
        }
      }
      size_ = other.size_;
    }
    return *this;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallBuffer(SmallBuffer&& other) noexcept
      : size_(std::exchange(other.size_, 0U)),
        using_heap_(std::exchange(other.using_heap_, false)) {
    if (using_heap_) {
      heap_ = std::move(other.heap_);
    } else {
      T* const dst = InlineData();
      const T* const src = other.InlineData();
      for (std::size_t index = 0; index < size_; ++index) {
        std::construct_at(dst + index, src[index]);
      }
    }
  }
  SmallBuffer& operator=(SmallBuffer&& other) noexcept {
    if (this != &other) {
      size_ = std::exchange(other.size_, 0U);
      using_heap_ = std::exchange(other.using_heap_, false);
      if (using_heap_) {
        heap_ = std::move(other.heap_);
        other.heap_.clear();
      } else {
        heap_.clear();
        T* const dst = InlineData();
        const T* const src = other.InlineData();
        for (std::size_t index = 0; index < size_; ++index) {
          std::construct_at(dst + index, src[index]);
        }
      }
    }
    return *this;
  }
  ~SmallBuffer() = default;

  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept {
    return using_heap_ ? heap_.capacity() : InlineCap;
  }
  [[nodiscard]] std::size_t max_size() const noexcept { return heap_.max_size(); }
  [[nodiscard]] T* data() noexcept { return using_heap_ ? heap_.data() : InlineData(); }
  [[nodiscard]] const T* data() const noexcept { return using_heap_ ? heap_.data() : InlineData(); }
  [[nodiscard]] T& operator[](std::size_t index) noexcept {
    assert(index < size_);
    return data()[index];
  }
  [[nodiscard]] const T& operator[](std::size_t index) const noexcept {
    assert(index < size_);
    return data()[index];
  }
  [[nodiscard]] T* begin() noexcept { return data(); }
  [[nodiscard]] const T* begin() const noexcept { return data(); }
  [[nodiscard]] T* end() noexcept { return data() + size_; }
  [[nodiscard]] const T* end() const noexcept { return data() + size_; }
  [[nodiscard]] std::span<T> span() noexcept { return {data(), size_}; }
  [[nodiscard]] std::span<const T> span() const noexcept { return {data(), size_}; }

  void clear() noexcept {
    if (using_heap_) {
      heap_.clear();
    }
    size_ = 0U;
  }

  void reserve(std::size_t new_capacity) {
    if (new_capacity <= capacity()) {
      return;
    }
    if (!using_heap_) {
      heap_.reserve(new_capacity);
      const T* const src = InlineData();
      heap_.insert(heap_.end(), src, src + size_);
      using_heap_ = true;
    } else {
      heap_.reserve(new_capacity);
    }
  }

  void resize(std::size_t new_size) {
    const T fill = MakeSmallBufferDefault<T>();
    if (!using_heap_ && new_size <= InlineCap) {
      T* const dst = InlineData();
      for (std::size_t index = size_; index < new_size; ++index) {
        std::construct_at(dst + index, fill);
      }
      size_ = new_size;
      return;
    }
    if (!using_heap_) {
      heap_.reserve(new_size);
      const T* const src = InlineData();
      heap_.insert(heap_.end(), src, src + size_);
      heap_.resize(new_size, fill);
      using_heap_ = true;
    } else {
      heap_.resize(new_size, fill);
    }
    size_ = new_size;
  }

  void assign(std::size_t new_size, const T& value) {
    const T copy = value;
    if (!using_heap_ && new_size <= InlineCap) {
      T* const dst = InlineData();
      for (std::size_t index = 0; index < new_size; ++index) {
        std::construct_at(dst + index, copy);
      }
      size_ = new_size;
      return;
    }
    heap_.assign(new_size, copy);
    using_heap_ = true;
    size_ = new_size;
  }

  template <typename Range>
  void assign_range(const Range& range) {
    const std::size_t count = range.size();
    if (!using_heap_ && count <= InlineCap) {
      T* const dst = InlineData();
      std::size_t index = 0U;
      for (const T& item : range) {
        std::construct_at(dst + (index++), item);
      }
      size_ = count;
      return;
    }
    heap_.assign(range.begin(), range.end());
    using_heap_ = true;
    size_ = count;
  }

  void push_back(const T& value) {
    if (!using_heap_ && size_ < InlineCap) {
      std::construct_at(InlineData() + size_, value);
      ++size_;
      return;
    }
    if (!using_heap_) {
      heap_.reserve(InlineCap * 2U);
      const T* const src = InlineData();
      heap_.insert(heap_.end(), src, src + size_);
      using_heap_ = true;
    }
    heap_.push_back(value);
    size_ = heap_.size();
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (!using_heap_ && size_ < InlineCap) {
      T* const slot = std::construct_at(InlineData() + size_, std::forward<Args>(args)...);
      ++size_;
      return *slot;
    }
    if (!using_heap_) {
      heap_.reserve(InlineCap * 2U);
      const T* const src = InlineData();
      heap_.insert(heap_.end(), src, src + size_);
      using_heap_ = true;
    }
    T& ref = heap_.emplace_back(std::forward<Args>(args)...);
    size_ = heap_.size();
    return ref;
  }

  void pop_back() noexcept {
    assert(size_ > 0U);
    if (using_heap_) {
      heap_.pop_back();
    }
    --size_;
  }

 private:
  [[nodiscard]] T* InlineData() noexcept {
    return *std::launder(static_cast<RawArray*>(static_cast<void*>(inline_raw_.data())));
  }

  [[nodiscard]] const T* InlineData() const noexcept {
    return *std::launder(
        static_cast<const RawArray*>(static_cast<const void*>(inline_raw_.data())));
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  alignas(T) std::array<std::byte, sizeof(T) * InlineCap> inline_raw_;
  std::vector<T> heap_{};
  std::size_t size_ = 0U;
  bool using_heap_ = false;
};

}  // namespace modern_sqlite::compiler_detail

#endif  // MODERN_SQLITE_BASE_COMPILER_CONTINUATION_HPP_
