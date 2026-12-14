#ifndef MODERN_SQLITE_BASE_COMPILER_CONTINUATION_HPP_
#define MODERN_SQLITE_BASE_COMPILER_CONTINUATION_HPP_

#include <array>
#include <cassert>
#include <cstddef>
#include <optional>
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

 public:
  ContinuationStack() = default;
  ContinuationStack(const ContinuationStack&) = delete;
  ContinuationStack& operator=(const ContinuationStack&) = delete;
  ContinuationStack(ContinuationStack&&) = delete;
  ContinuationStack& operator=(ContinuationStack&&) = delete;

  ~ContinuationStack() noexcept {
    while (!overflow_.empty()) {
      overflow_.pop_back();
    }
    while (inline_size_ > 0U) {
      inline_[--inline_size_].reset();
    }
  }

  [[nodiscard]] bool empty() const noexcept { return inline_size_ == 0U; }

  [[nodiscard]] std::size_t size() const noexcept { return overflow_.size() + inline_size_; }

  void Push(Frame&& frame) {
    if (inline_size_ < InlineCap) {
      assert(overflow_.empty());
      inline_[inline_size_++].emplace(std::move(frame));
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
    Frame frame = std::move(*inline_[--inline_size_]);
    inline_[inline_size_].reset();
    return frame;
  }

 private:
  std::array<std::optional<Frame>, InlineCap> inline_{};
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
[[nodiscard]] constexpr std::array<T, InlineCap> MakeSmallBufferInlineArray() noexcept {
  return []<std::size_t... Is>(std::index_sequence<Is...>) constexpr noexcept {
    return std::array<T, InlineCap>{(static_cast<void>(Is), MakeSmallBufferDefault<T>())...};
  }(std::make_index_sequence<InlineCap>{});
}

template <typename T, std::size_t InlineCap>
struct SmallBufferInlineHolder {
  std::array<T, InlineCap> data = MakeSmallBufferInlineArray<T, InlineCap>();
};

template <typename T, std::size_t InlineCap>
  requires std::is_trivially_default_constructible_v<T>
struct SmallBufferInlineHolder<T, InlineCap> {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,modernize-use-equals-default)
  SmallBufferInlineHolder() noexcept {}
  std::array<T, InlineCap> data;  // NOLINT(cppcoreguidelines-pro-type-member-init)
};

template <typename T, std::size_t InlineCap>
class SmallBuffer final {
  static_assert(InlineCap >= 1U);
  static_assert(std::is_trivially_copyable_v<T>);

 public:
  SmallBuffer() noexcept = default;
  SmallBuffer(const SmallBuffer& other) : size_(other.size_), using_heap_(other.using_heap_) {
    if (using_heap_) {
      heap_ = other.heap_;
    } else {
      for (std::size_t index = 0; index < size_; ++index) {
        inline_.data[index] = other.inline_.data[index];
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
        for (std::size_t index = 0; index < other.size_; ++index) {
          inline_.data[index] = other.inline_.data[index];
        }
      }
      size_ = other.size_;
    }
    return *this;
  }
  SmallBuffer(SmallBuffer&& other) noexcept
      : size_(std::exchange(other.size_, 0U)),
        using_heap_(std::exchange(other.using_heap_, false)) {
    if (using_heap_) {
      heap_ = std::move(other.heap_);
    } else {
      for (std::size_t index = 0; index < size_; ++index) {
        inline_.data[index] = other.inline_.data[index];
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
        for (std::size_t index = 0; index < size_; ++index) {
          inline_.data[index] = other.inline_.data[index];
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
  [[nodiscard]] T* data() noexcept { return using_heap_ ? heap_.data() : inline_.data.data(); }
  [[nodiscard]] const T* data() const noexcept {
    return using_heap_ ? heap_.data() : inline_.data.data();
  }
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
      heap_.insert(heap_.end(), inline_.data.begin(),
                   inline_.data.begin() + static_cast<std::ptrdiff_t>(size_));
      using_heap_ = true;
    } else {
      heap_.reserve(new_capacity);
    }
  }

  void resize(std::size_t new_size) {
    const T fill = MakeSmallBufferDefault<T>();
    if (!using_heap_ && new_size <= InlineCap) {
      for (std::size_t index = size_; index < new_size; ++index) {
        inline_.data[index] = fill;
      }
      size_ = new_size;
      return;
    }
    if (!using_heap_) {
      heap_.reserve(new_size);
      heap_.insert(heap_.end(), inline_.data.begin(),
                   inline_.data.begin() + static_cast<std::ptrdiff_t>(size_));
      heap_.resize(new_size, fill);
      using_heap_ = true;
    } else {
      heap_.resize(new_size, fill);
    }
    size_ = new_size;
  }

  void assign(std::size_t new_size, const T& value) {
    if (!using_heap_ && new_size <= InlineCap) {
      for (std::size_t index = 0; index < new_size; ++index) {
        inline_.data[index] = value;
      }
      size_ = new_size;
      return;
    }
    heap_.assign(new_size, value);
    using_heap_ = true;
    size_ = new_size;
  }

  template <typename Range>
  void assign_range(const Range& range) {
    const std::size_t count = range.size();
    if (!using_heap_ && count <= InlineCap) {
      std::size_t index = 0U;
      for (const T& item : range) {
        inline_.data[index++] = item;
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
      inline_.data[size_++] = value;
      return;
    }
    if (!using_heap_) {
      heap_.reserve(InlineCap * 2U);
      heap_.insert(heap_.end(), inline_.data.begin(),
                   inline_.data.begin() + static_cast<std::ptrdiff_t>(size_));
      using_heap_ = true;
    }
    heap_.push_back(value);
    size_ = heap_.size();
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (!using_heap_ && size_ < InlineCap) {
      inline_.data[size_] = T{std::forward<Args>(args)...};
      return inline_.data[size_++];
    }
    if (!using_heap_) {
      heap_.reserve(InlineCap * 2U);
      heap_.insert(heap_.end(), inline_.data.begin(),
                   inline_.data.begin() + static_cast<std::ptrdiff_t>(size_));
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
  SmallBufferInlineHolder<T, InlineCap> inline_{};
  std::vector<T> heap_{};
  std::size_t size_ = 0U;
  bool using_heap_ = false;
};

}  // namespace modern_sqlite::compiler_detail

#endif  // MODERN_SQLITE_BASE_COMPILER_CONTINUATION_HPP_
