#ifndef MODERN_SQLITE_BASE_SMALL_VECTOR_HPP_
#define MODERN_SQLITE_BASE_SMALL_VECTOR_HPP_

#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace modern_sqlite::compiler_detail {

// Contiguous inline-first dynamic array that avoids default-constructing unused inline slots.
// Supports non-default-constructible and move-only element types with strict C++23 lifetime
// management (implicit-lifetime array T[InlineCap] in aligned std::byte storage + std::launder;
// no reinterpret_cast, no inactive union member access, no owning raw pointers).
template <typename T, std::size_t InlineCap>
class SmallVector final {
  static_assert(InlineCap > 0U, "SmallVector requires a positive inline capacity");

  using RawArray = T[InlineCap];  // NOLINT(modernize-avoid-c-arrays)

 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallVector() noexcept = default;

  ~SmallVector() { DestroyInline(); }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallVector(const SmallVector& other)
    requires std::copy_constructible<T>
  {
    if (other.size_ <= InlineCap) {
      T* const dst = InlineData();
      std::size_t constructed = 0U;
      try {
        for (; constructed < other.size_; ++constructed) {
          std::construct_at(dst + constructed, other[constructed]);
        }
      } catch (...) {
        while (constructed > 0U) {
          std::destroy_at(dst + (--constructed));
        }
        throw;
      }
      size_ = other.size_;
      on_heap_ = false;
    } else {
      heap_.reserve(other.size_);
      for (std::size_t i = 0U; i < other.size_; ++i) {
        heap_.push_back(other[i]);
      }
      size_ = heap_.size();
      on_heap_ = true;
    }
  }

  SmallVector& operator=(const SmallVector& other)
    requires std::copy_constructible<T>
  {
    if (this == &other) {
      return *this;
    }
    SmallVector copy(other);
    *this = std::move(copy);
    return *this;
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallVector(SmallVector&& other) noexcept(std::is_nothrow_move_constructible_v<T>) {
    MoveFrom(std::move(other));
  }

  SmallVector& operator=(SmallVector&& other) noexcept(std::is_nothrow_move_constructible_v<T>) {
    if (this != &other) {
      clear();
      heap_.clear();
      on_heap_ = false;
      MoveFrom(std::move(other));
    }
    return *this;
  }

  [[nodiscard]] T* data() noexcept { return on_heap_ ? heap_.data() : InlineData(); }
  [[nodiscard]] const T* data() const noexcept { return on_heap_ ? heap_.data() : InlineData(); }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
  [[nodiscard]] std::size_t capacity() const noexcept {
    return on_heap_ ? heap_.capacity() : InlineCap;
  }
  [[nodiscard]] std::size_t max_size() const noexcept { return heap_.max_size(); }

  [[nodiscard]] std::span<T> span() noexcept { return std::span<T>{data(), size_}; }
  [[nodiscard]] std::span<const T> span() const noexcept {
    return std::span<const T>{data(), size_};
  }

  [[nodiscard]] T& operator[](std::size_t index) noexcept {
    assert(index < size_);
    return on_heap_ ? heap_[index] : InlineData()[index];
  }
  [[nodiscard]] const T& operator[](std::size_t index) const noexcept {
    assert(index < size_);
    return on_heap_ ? heap_[index] : InlineData()[index];
  }
  [[nodiscard]] T& front() noexcept { return (*this)[0U]; }
  [[nodiscard]] const T& front() const noexcept { return (*this)[0U]; }
  [[nodiscard]] T& back() noexcept { return (*this)[size_ - 1U]; }
  [[nodiscard]] const T& back() const noexcept { return (*this)[size_ - 1U]; }

  [[nodiscard]] iterator begin() noexcept { return data(); }
  [[nodiscard]] iterator end() noexcept { return data() + size_; }
  [[nodiscard]] const_iterator begin() const noexcept { return data(); }
  [[nodiscard]] const_iterator end() const noexcept { return data() + size_; }

  void reserve(std::size_t new_cap) {
    if (!on_heap_) {
      if (new_cap <= InlineCap) {
        return;
      }
      SpillToHeap(new_cap);
    } else if (new_cap > heap_.capacity()) {
      heap_.reserve(new_cap);
    }
  }

  void clear() noexcept {
    if (on_heap_) {
      heap_.clear();
      size_ = 0U;
    } else {
      DestroyInline();
    }
  }

  void clear_and_trim(std::size_t max_retained_capacity) noexcept {
    if (size_ == 0U && !on_heap_) {
      return;
    }
    clear();
    if (on_heap_ && heap_.capacity() > max_retained_capacity) {
      std::vector<T>{}.swap(heap_);
      on_heap_ = false;
    }
  }

  template <typename InputIt>
  void assign(InputIt first, InputIt last)
    requires std::copy_constructible<T>
  {
    clear();
    for (; first != last; ++first) {
      push_back(*first);
    }
  }

  void resize(std::size_t new_size) {
    if (new_size < size_) {
      if (on_heap_) {
        heap_.resize(new_size);
        size_ = new_size;
      } else {
        T* const ptr = InlineData();
        while (size_ > new_size) {
          std::destroy_at(ptr + (--size_));
        }
      }
      return;
    }
    if (new_size == size_) {
      return;
    }
    if (!on_heap_ && new_size <= InlineCap) {
      T* const ptr = InlineData();
      const std::size_t old_size = size_;
      try {
        while (size_ < new_size) {
          std::construct_at(ptr + size_);
          ++size_;
        }
      } catch (...) {
        while (size_ > old_size) {
          std::destroy_at(ptr + (--size_));
        }
        throw;
      }
      return;
    }
    if (!on_heap_) {
      SpillToHeap(new_size);
    }
    heap_.resize(new_size);
    size_ = heap_.size();
  }

  template <typename Range>
  void assign_range(const Range& range)
    requires std::copy_constructible<T>
  {
    assign(std::begin(range), std::end(range));
  }

  void assign(std::size_t count, const T& value)
    requires std::copy_constructible<T>
  {
    // Copy value before mutating *this so self-aliasing calls like vec.assign(n, vec[0]) are safe.
    const T copy(value);
    if (!on_heap_ && count <= InlineCap) {
      clear();
      T* const ptr = InlineData();
      while (size_ < count) {
        std::construct_at(ptr + size_, copy);
        ++size_;
      }
      return;
    }
    // Build the replacement heap buffer first so exceptions never leave size_/on_heap_ desynced.
    std::vector<T> next(count, copy);
    DestroyInline();
    heap_ = std::move(next);
    on_heap_ = true;
    size_ = heap_.size();
  }

  void push_back(const T& value)
    requires std::copy_constructible<T>
  {
    if (!on_heap_ && size_ < InlineCap) [[likely]] {
      std::construct_at(InlineData() + size_, value);
      ++size_;
      return;
    }
    PushBackSlow(value);
  }

  void push_back(T&& value) {
    if (!on_heap_ && size_ < InlineCap) [[likely]] {
      std::construct_at(InlineData() + size_, std::move(value));
      ++size_;
      return;
    }
    PushBackSlow(std::move(value));
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (!on_heap_ && size_ < InlineCap) [[likely]] {
      T* const ptr = std::construct_at(InlineData() + size_, std::forward<Args>(args)...);
      ++size_;
      return *ptr;
    }
    return EmplaceBackSlow(std::forward<Args>(args)...);
  }

  void pop_back() noexcept {
    assert(size_ > 0U);
    if (on_heap_) {
      heap_.pop_back();
      --size_;
    } else {
      --size_;
      std::destroy_at(InlineData() + size_);
    }
  }

  void erase_at(std::size_t index) {
    assert(index < size_);
    if (on_heap_) {
      heap_.erase(heap_.begin() + static_cast<std::ptrdiff_t>(index));
      size_ = heap_.size();
      return;
    }
    T* const ptr = InlineData();
    for (std::size_t i = index + 1U; i < size_; ++i) {
      ptr[i - 1U] = std::move(ptr[i]);
    }
    --size_;
    std::destroy_at(ptr + size_);
  }

  iterator erase(const_iterator pos) {
    const auto idx = static_cast<std::size_t>(pos - data());
    erase_at(idx);
    return data() + idx;
  }

  iterator erase(const_iterator first, const_iterator last) {
    const auto start = static_cast<std::size_t>(first - data());
    const auto finish = static_cast<std::size_t>(last - data());
    assert(start <= finish && finish <= size_);
    if (start == finish) {
      return data() + start;
    }
    if (on_heap_) {
      heap_.erase(heap_.begin() + static_cast<std::ptrdiff_t>(start),
                  heap_.begin() + static_cast<std::ptrdiff_t>(finish));
      size_ = heap_.size();
      return heap_.data() + start;
    }
    const std::size_t count = finish - start;
    const std::size_t target_size = size_ - count;
    T* const ptr = InlineData();
    for (std::size_t i = finish; i < size_; ++i) {
      ptr[i - count] = std::move(ptr[i]);
    }
    while (size_ > target_size) {
      std::destroy_at(ptr + (--size_));
    }
    return ptr + start;
  }

  [[nodiscard]] std::vector<T> ReleaseAsVector() {
    if (on_heap_) {
      size_ = 0U;
      on_heap_ = false;
      return std::move(heap_);
    }
    std::vector<T> out;
    out.reserve(size_);
    T* const ptr = InlineData();
    for (std::size_t i = 0U; i < size_; ++i) {
      out.push_back(std::move_if_noexcept(ptr[i]));
    }
    DestroyInline();
    return out;
  }

 private:
  [[nodiscard]] T* InlineData() noexcept {
    return *std::launder(static_cast<RawArray*>(static_cast<void*>(raw_.data())));
  }

  [[nodiscard]] const T* InlineData() const noexcept {
    return *std::launder(static_cast<const RawArray*>(static_cast<const void*>(raw_.data())));
  }

  void PushBackSlow(const T& value)
    requires std::copy_constructible<T>
  {
    if (!on_heap_) {
      static_cast<void>(SpillAndEmplace(value));
      return;
    }
    heap_.push_back(value);
    size_ = heap_.size();
  }

  void PushBackSlow(T&& value) {
    if (!on_heap_) {
      static_cast<void>(SpillAndEmplace(std::move(value)));
      return;
    }
    heap_.push_back(std::move(value));
    size_ = heap_.size();
  }

  template <typename... Args>
  T& EmplaceBackSlow(Args&&... args) {
    if (!on_heap_) {
      return SpillAndEmplace(std::forward<Args>(args)...);
    }
    T& ref = heap_.emplace_back(std::forward<Args>(args)...);
    size_ = heap_.size();
    return ref;
  }

  void DestroyInline() noexcept {
    if (!on_heap_) {
      T* const ptr = InlineData();
      while (size_ > 0U) {
        std::destroy_at(ptr + (--size_));
      }
    }
  }

  void MoveFrom(SmallVector&& other) noexcept(std::is_nothrow_move_constructible_v<T>) {
    if (other.on_heap_) {
      heap_ = std::move(other.heap_);
      size_ = heap_.size();
      on_heap_ = true;
      other.size_ = 0U;
      other.on_heap_ = false;
      return;
    }
    T* const dst = InlineData();
    T* const src = other.InlineData();
    if constexpr (std::is_nothrow_move_constructible_v<T>) {
      for (std::size_t i = 0U; i < other.size_; ++i) {
        std::construct_at(dst + i, std::move(src[i]));
      }
    } else {
      std::size_t moved = 0U;
      try {
        for (; moved < other.size_; ++moved) {
          std::construct_at(dst + moved, std::move(src[moved]));
        }
      } catch (...) {
        while (moved > 0U) {
          std::destroy_at(dst + (--moved));
        }
        throw;
      }
    }
    size_ = other.size_;
    on_heap_ = false;
    other.DestroyInline();
  }

  void SpillToHeap(std::size_t new_cap) {
    std::vector<T> next;
    next.reserve(new_cap < size_ ? size_ : new_cap);
    T* const ptr = InlineData();
    for (std::size_t i = 0U; i < size_; ++i) {
      next.push_back(std::move_if_noexcept(ptr[i]));
    }
    DestroyInline();
    heap_ = std::move(next);
    on_heap_ = true;
    size_ = heap_.size();
  }

  template <typename... Args>
  T& SpillAndEmplace(Args&&... args) {
    // Construct the incoming element BEFORE moving/destroying existing inline elements so
    // aliasing calls (e.g. vec.push_back(vec[0])) and throwing constructors are completely safe.
    T elem(std::forward<Args>(args)...);
    std::vector<T> next;
    next.reserve(InlineCap * 2U);
    T* const ptr = InlineData();
    for (std::size_t i = 0U; i < size_; ++i) {
      next.push_back(std::move_if_noexcept(ptr[i]));
    }
    next.push_back(std::move(elem));
    DestroyInline();
    heap_ = std::move(next);
    on_heap_ = true;
    size_ = heap_.size();
    return heap_.back();
  }

  alignas(T) std::array<std::byte, sizeof(T) * InlineCap> raw_;
  std::vector<T> heap_{};
  std::size_t size_ = 0U;
  bool on_heap_ = false;
};

}  // namespace modern_sqlite::compiler_detail

#endif  // MODERN_SQLITE_BASE_SMALL_VECTOR_HPP_
