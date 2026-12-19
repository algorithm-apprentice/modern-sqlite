#ifndef MODERN_SQLITE_BASE_SMALL_VECTOR_HPP_
#define MODERN_SQLITE_BASE_SMALL_VECTOR_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <iterator>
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
// single-allocation heap spill owned by std::unique_ptr<T, HeapDeleter> via std::allocator<T>;
// no reinterpret_cast, no inactive union member access, no owning raw pointers).
template <typename T, std::size_t InlineCap>
class SmallVector final {
  static_assert(InlineCap > 0U, "SmallVector requires a positive inline capacity");

  using RawArray = T[InlineCap];  // NOLINT(modernize-avoid-c-arrays)

  struct HeapDeleter {
    std::size_t capacity = 0U;

    void operator()(T* ptr) const noexcept {
      if (ptr != nullptr) {
        std::allocator<T>{}.deallocate(ptr, capacity);
      }
    }
  };

  using HeapPtr = std::unique_ptr<T, HeapDeleter>;

  struct ConstructedGuard {
    T* base;
    std::size_t count = 0U;

    ~ConstructedGuard() noexcept {
      if constexpr (!std::is_trivially_destructible_v<T>) {
        while (count > 0U) {
          std::destroy_at(base + (--count));
        }
      }
    }

    void Commit() noexcept { count = 0U; }
  };

  struct SingleElementGuard {
    T* slot = nullptr;

    ~SingleElementGuard() noexcept {
      if constexpr (!std::is_trivially_destructible_v<T>) {
        if (slot != nullptr) {
          std::destroy_at(slot);
        }
      }
    }

    void Commit() noexcept { slot = nullptr; }
  };

 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallVector() noexcept = default;

  ~SmallVector() { DestroyElements(data(), size_); }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  SmallVector(const SmallVector& other)
    requires std::copy_constructible<T>
  {
    if (other.size_ == 0U) {
      return;
    }
    const T* const src = other.data();
    if (other.size_ <= InlineCap) {
      T* const dst = InlineData();
      ConstructedGuard guard{dst, 0U};
      for (; guard.count < other.size_; ++guard.count) {
        std::construct_at(dst + guard.count, src[guard.count]);
      }
      guard.Commit();
      size_ = other.size_;
    } else {
      HeapPtr next = AllocateHeap(other.size_);
      ConstructedGuard guard{next.get(), 0U};
      for (; guard.count < other.size_; ++guard.count) {
        std::construct_at(next.get() + guard.count, src[guard.count]);
      }
      guard.Commit();
      heap_ = std::move(next);
      size_ = other.size_;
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
      ReleaseHeap();
      MoveFrom(std::move(other));
    }
    return *this;
  }

  [[nodiscard]] T* data() noexcept { return heap_ != nullptr ? heap_.get() : InlineData(); }
  [[nodiscard]] const T* data() const noexcept {
    return heap_ != nullptr ? heap_.get() : InlineData();
  }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
  [[nodiscard]] std::size_t capacity() const noexcept {
    return heap_ != nullptr ? heap_.get_deleter().capacity : InlineCap;
  }
  [[nodiscard]] std::size_t max_size() const noexcept {
    return std::allocator_traits<std::allocator<T>>::max_size(std::allocator<T>{});
  }

  [[nodiscard]] std::span<T> span() noexcept { return std::span<T>{data(), size_}; }
  [[nodiscard]] std::span<const T> span() const noexcept {
    return std::span<const T>{data(), size_};
  }

  [[nodiscard]] T& operator[](std::size_t index) noexcept {
    assert(index < size_);
    return data()[index];
  }
  [[nodiscard]] const T& operator[](std::size_t index) const noexcept {
    assert(index < size_);
    return data()[index];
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
    if (new_cap <= capacity()) {
      return;
    }
    ReallocateToHeap(new_cap);
  }

  void clear() noexcept {
    DestroyElements(data(), size_);
    size_ = 0U;
  }

  void clear_and_trim(std::size_t max_retained_capacity) noexcept {
    if (size_ == 0U && heap_ == nullptr) {
      return;
    }
    clear();
    if (heap_ != nullptr && heap_.get_deleter().capacity > max_retained_capacity) {
      ReleaseHeap();
    }
  }

  template <typename InputIt>
  void assign(InputIt first, InputIt last)
    requires std::input_iterator<InputIt> && std::copy_constructible<T>
  {
    clear();
    if constexpr (std::random_access_iterator<InputIt>) {
      const auto dist = last - first;
      if (dist > 0) {
        reserve(static_cast<std::size_t>(dist));
      }
    }
    for (; first != last; ++first) {
      push_back(*first);
    }
  }

  void resize(std::size_t new_size) {
    if (new_size < size_) {
      if constexpr (!std::is_trivially_destructible_v<T>) {
        T* const ptr = data();
        while (size_ > new_size) {
          std::destroy_at(ptr + (--size_));
        }
      } else {
        size_ = new_size;
      }
      return;
    }
    if (new_size == size_) {
      return;
    }
    if (new_size <= capacity()) {
      T* const ptr = data();
      const std::size_t add = new_size - size_;
      if constexpr (std::is_nothrow_default_constructible_v<T> &&
                    std::is_trivially_destructible_v<T>) {
        for (std::size_t i = 0U; i < add; ++i) {
          std::construct_at(ptr + size_ + i);
        }
      } else {
        ConstructedGuard guard{ptr + size_, 0U};
        for (; guard.count < add; ++guard.count) {
          std::construct_at(ptr + size_ + guard.count);
        }
        guard.Commit();
      }
      size_ = new_size;
      return;
    }
    HeapPtr next = AllocateHeap(new_size);
    T* const dst = next.get();
    ConstructedGuard moved_guard{dst, 0U};
    T* const src = data();
    for (; moved_guard.count < size_; ++moved_guard.count) {
      std::construct_at(dst + moved_guard.count, std::move_if_noexcept(src[moved_guard.count]));
    }
    ConstructedGuard added_guard{dst + size_, 0U};
    const std::size_t add = new_size - size_;
    for (; added_guard.count < add; ++added_guard.count) {
      std::construct_at(dst + size_ + added_guard.count);
    }
    moved_guard.Commit();
    added_guard.Commit();
    DestroyElements(src, size_);
    heap_ = std::move(next);
    size_ = new_size;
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
    if (count == 0U) {
      clear();
      return;
    }
    // Copy value before mutating *this so self-aliasing calls like vec.assign(n, vec[0]) are safe.
    const T copy(value);
    if (count <= capacity() && (heap_ == nullptr || std::is_nothrow_copy_constructible_v<T>)) {
      clear();
      T* const ptr = data();
      if constexpr (std::is_nothrow_copy_constructible_v<T> &&
                    std::is_trivially_destructible_v<T>) {
        for (std::size_t i = 0U; i < count; ++i) {
          std::construct_at(ptr + i, copy);
        }
      } else {
        ConstructedGuard guard{ptr, 0U};
        for (; guard.count < count; ++guard.count) {
          std::construct_at(ptr + guard.count, copy);
        }
        guard.Commit();
      }
      size_ = count;
      return;
    }
    // Build the replacement heap buffer first so exceptions leave *this unmodified.
    HeapPtr next = AllocateHeap(count);
    T* const dst = next.get();
    ConstructedGuard guard{dst, 0U};
    for (; guard.count < count; ++guard.count) {
      std::construct_at(dst + guard.count, copy);
    }
    guard.Commit();
    DestroyElements(data(), size_);
    heap_ = std::move(next);
    size_ = count;
  }

  void push_back(const T& value)
    requires std::copy_constructible<T>
  {
    T* const ptr = data();
    if (size_ < capacity()) [[likely]] {
      std::construct_at(ptr + size_, value);
      ++size_;
      return;
    }
    static_cast<void>(GrowAndEmplace(value));
  }

  void push_back(T&& value) {
    T* const ptr = data();
    if (size_ < capacity()) [[likely]] {
      std::construct_at(ptr + size_, std::move(value));
      ++size_;
      return;
    }
    static_cast<void>(GrowAndEmplace(std::move(value)));
  }

  void ensure_spare_capacity() {
    if (size_ == capacity()) [[unlikely]] {
      const std::size_t current_cap = capacity();
      const std::size_t max_cap = max_size();
      if (current_cap >= max_cap) {
        throw std::bad_alloc{};
      }
      const std::size_t next_cap =
          current_cap == 0U ? 1U : (current_cap > max_cap / 2U ? max_cap : current_cap * 2U);
      ReallocateToHeap(next_cap);
    }
  }

  template <typename... Args>
  T& emplace_back_unchecked(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
    assert(size_ < capacity());
    T* const slot = std::construct_at(data() + size_, std::forward<Args>(args)...);
    ++size_;
    return *slot;
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    T* const ptr = data();
    if (size_ < capacity()) [[likely]] {
      T* const slot = std::construct_at(ptr + size_, std::forward<Args>(args)...);
      ++size_;
      return *slot;
    }
    return GrowAndEmplace(std::forward<Args>(args)...);
  }

  void pop_back() noexcept {
    assert(size_ > 0U);
    --size_;
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy_at(data() + size_);
    }
  }

  void erase_at(std::size_t index) {
    assert(index < size_);
    T* const ptr = data();
    for (std::size_t i = index + 1U; i < size_; ++i) {
      ptr[i - 1U] = std::move(ptr[i]);
    }
    --size_;
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy_at(ptr + size_);
    }
  }

  iterator erase(const_iterator pos) {
    const auto idx = static_cast<std::size_t>(pos - data());
    erase_at(idx);
    return data() + idx;
  }

  iterator erase(const_iterator first, const_iterator last) {
    T* const ptr = data();
    const auto start = static_cast<std::size_t>(first - ptr);
    const auto finish = static_cast<std::size_t>(last - ptr);
    assert(start <= finish && finish <= size_);
    if (start == finish) {
      return ptr + start;
    }
    const std::size_t count = finish - start;
    const std::size_t target_size = size_ - count;
    for (std::size_t i = finish; i < size_; ++i) {
      ptr[i - count] = std::move(ptr[i]);
    }
    if constexpr (!std::is_trivially_destructible_v<T>) {
      while (size_ > target_size) {
        std::destroy_at(ptr + (--size_));
      }
    } else {
      size_ = target_size;
    }
    return ptr + start;
  }

  [[nodiscard]] std::vector<T> ReleaseAsVector() {
    std::vector<T> out;
    out.reserve(size_);
    T* const ptr = data();
    for (std::size_t i = 0U; i < size_; ++i) {
      out.push_back(std::move_if_noexcept(ptr[i]));
    }
    clear();
    ReleaseHeap();
    return out;
  }

 private:
  [[nodiscard]] T* InlineData() noexcept {
    return *std::launder(static_cast<RawArray*>(static_cast<void*>(raw_.data())));
  }

  [[nodiscard]] const T* InlineData() const noexcept {
    return *std::launder(static_cast<const RawArray*>(static_cast<const void*>(raw_.data())));
  }

  [[nodiscard]] HeapPtr AllocateHeap(std::size_t cap) {
    if (cap > max_size()) {
      throw std::bad_alloc{};
    }
    return HeapPtr(std::allocator<T>{}.allocate(cap), HeapDeleter{cap});
  }

  void ReleaseHeap() noexcept {
    heap_.reset();
    heap_.get_deleter().capacity = 0U;
  }

  static void DestroyElements(T* ptr, std::size_t count) noexcept {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      while (count > 0U) {
        std::destroy_at(ptr + (--count));
      }
    } else {
      static_cast<void>(ptr);
      static_cast<void>(count);
    }
  }

  void MoveFrom(SmallVector&& other) noexcept(std::is_nothrow_move_constructible_v<T>) {
    if (other.heap_ != nullptr) {
      heap_ = std::move(other.heap_);
      other.heap_.get_deleter().capacity = 0U;
      size_ = std::exchange(other.size_, 0U);
      return;
    }
    T* const dst = InlineData();
    T* const src = other.InlineData();
    if constexpr (std::is_nothrow_move_constructible_v<T>) {
      for (std::size_t i = 0U; i < other.size_; ++i) {
        std::construct_at(dst + i, std::move(src[i]));
      }
    } else {
      ConstructedGuard guard{dst, 0U};
      for (; guard.count < other.size_; ++guard.count) {
        std::construct_at(dst + guard.count, std::move(src[guard.count]));
      }
      guard.Commit();
    }
    size_ = other.size_;
    other.clear();
  }

  void ReallocateToHeap(std::size_t new_cap) {
    const std::size_t target_cap = std::max(new_cap, size_);
    HeapPtr next = AllocateHeap(target_cap);
    T* const dst = next.get();
    T* const src = data();
    ConstructedGuard guard{dst, 0U};
    for (; guard.count < size_; ++guard.count) {
      std::construct_at(dst + guard.count, std::move_if_noexcept(src[guard.count]));
    }
    guard.Commit();
    DestroyElements(src, size_);
    heap_ = std::move(next);
  }

  template <typename... Args>
  T& GrowAndEmplace(Args&&... args) {
    const std::size_t max_n = max_size();
    if (size_ >= max_n) {
      throw std::bad_alloc{};
    }
    const std::size_t cur_cap = capacity();
    const std::size_t min_grow = std::max(InlineCap * 2U, std::size_t{4U});
    const std::size_t new_cap = (cur_cap > max_n / 2U) ? max_n : std::max(cur_cap * 2U, min_grow);
    HeapPtr next = AllocateHeap(new_cap);
    T* const dst = next.get();
    // Construct the incoming element first so aliasing arguments (e.g. vec.push_back(vec[0]))
    // remain valid and throwing constructors leave *this untouched.
    T* const placed = std::construct_at(dst + size_, std::forward<Args>(args)...);
    SingleElementGuard elem_guard{placed};
    T* const src = data();
    ConstructedGuard moved_guard{dst, 0U};
    for (; moved_guard.count < size_; ++moved_guard.count) {
      std::construct_at(dst + moved_guard.count, std::move_if_noexcept(src[moved_guard.count]));
    }
    moved_guard.Commit();
    elem_guard.Commit();
    DestroyElements(src, size_);
    heap_ = std::move(next);
    ++size_;
    return dst[size_ - 1U];
  }

  alignas(T) std::array<std::byte, sizeof(T) * InlineCap> raw_;
  HeapPtr heap_{};
  std::size_t size_ = 0U;
};

}  // namespace modern_sqlite::compiler_detail

#endif  // MODERN_SQLITE_BASE_SMALL_VECTOR_HPP_
