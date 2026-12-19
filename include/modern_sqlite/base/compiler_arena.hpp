#ifndef MODERN_SQLITE_BASE_COMPILER_ARENA_HPP_
#define MODERN_SQLITE_BASE_COMPILER_ARENA_HPP_

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"

namespace modern_sqlite::compiler_detail {

// Monotonic bump allocator for transient per-compilation compiler data structures.
// Backed exclusively by ByteBuffer chunks (zero owning raw pointers). Reset() destroys
// any non-trivially destructible objects in LIFO order and rewinds chunk cursors in O(1),
// retaining warm storage across repeated Prepare() calls up to a bounded byte cap.
class CompilerArena final {
 public:
  static constexpr std::size_t kDefaultInitialChunkBytes = 4096U;
  static constexpr std::size_t kDefaultMaxRetainedBytes = 65536U;
  static constexpr std::size_t kMaxGrowthChunkBytes = 262144U;

  explicit CompilerArena(std::size_t initial_chunk_bytes = kDefaultInitialChunkBytes) noexcept
      : initial_chunk_bytes_(std::max<std::size_t>(initial_chunk_bytes, 256U)) {}

  CompilerArena(const CompilerArena&) = delete;
  CompilerArena& operator=(const CompilerArena&) = delete;

  CompilerArena(CompilerArena&& other) noexcept
      : chunks_(std::move(other.chunks_)),
        active_chunk_(std::exchange(other.active_chunk_, 0U)),
        cur_(std::exchange(other.cur_, nullptr)),
        end_(std::exchange(other.end_, nullptr)),
        dtor_head_(std::exchange(other.dtor_head_, nullptr)),
        total_bytes_(std::exchange(other.total_bytes_, 0U)),
        initial_chunk_bytes_(other.initial_chunk_bytes_) {
    other.chunks_.clear();
  }

  CompilerArena& operator=(CompilerArena&& other) noexcept {
    if (this != &other) {
      RunDestructors();
      chunks_ = std::move(other.chunks_);
      other.chunks_.clear();
      active_chunk_ = std::exchange(other.active_chunk_, 0U);
      cur_ = std::exchange(other.cur_, nullptr);
      end_ = std::exchange(other.end_, nullptr);
      dtor_head_ = std::exchange(other.dtor_head_, nullptr);
      total_bytes_ = std::exchange(other.total_bytes_, 0U);
      initial_chunk_bytes_ = other.initial_chunk_bytes_;
    }
    return *this;
  }

  ~CompilerArena() { RunDestructors(); }

  [[nodiscard]] void* AllocateRaw(std::size_t bytes, std::size_t alignment) {
    assert(alignment != 0U && (alignment & (alignment - 1U)) == 0U);
    const std::size_t request = bytes == 0U ? 1U : bytes;
    if (cur_ != nullptr) [[likely]] {
      void* ptr = cur_;
      std::size_t space = static_cast<std::size_t>(end_ - cur_);
      if (std::align(alignment, request, ptr, space) != nullptr) [[likely]] {
        auto* const aligned = static_cast<std::byte*>(ptr);
        cur_ = aligned + request;
        return aligned;
      }
    }
    return AllocateSlow(request, alignment);
  }

  template <typename T, typename... Args>
  [[nodiscard]] T* Emplace(Args&&... args) {
    DestructorNode* dtor_node = nullptr;
    if constexpr (!std::is_trivially_destructible_v<T>) {
      // Reserve destructor bookkeeping before constructing T for strong exception safety.
      void* const node_mem = AllocateRaw(sizeof(DestructorNode), alignof(DestructorNode));
      dtor_node = std::construct_at(static_cast<DestructorNode*>(node_mem), DestructorNode{});
    }
    void* const obj_mem = AllocateRaw(sizeof(T), alignof(T));
    T* const obj = std::construct_at(static_cast<T*>(obj_mem), std::forward<Args>(args)...);
    if constexpr (!std::is_trivially_destructible_v<T>) {
      dtor_node->next = dtor_head_;
      dtor_node->destroy = [](void* p) noexcept { std::destroy_at(static_cast<T*>(p)); };
      dtor_node->object = obj;
      dtor_head_ = dtor_node;
    }
    return obj;
  }

  template <typename T>
  [[nodiscard]] std::span<T> AllocateArray(std::size_t count) {
    static_assert(std::is_trivially_destructible_v<T>,
                  "CompilerArena::AllocateArray requires trivially destructible T");
    if (count == 0U) {
      return {};
    }
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
      throw std::bad_alloc{};
    }
    void* const mem = AllocateRaw(count * sizeof(T), alignof(T));
    auto* const elems = static_cast<T*>(mem);
    for (std::size_t i = 0U; i < count; ++i) {
      std::construct_at(elems + i);
    }
    return {elems, count};
  }

  template <typename T>
  [[nodiscard]] std::span<T> AllocateUninitializedArray(std::size_t count) {
    static_assert(std::is_trivially_default_constructible_v<T> && std::is_trivially_copyable_v<T> &&
                      std::is_trivially_destructible_v<T>,
                  "CompilerArena::AllocateUninitializedArray requires trivial T");
    if (count == 0U) {
      return {};
    }
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
      throw std::bad_alloc{};
    }
    const std::size_t total = count * sizeof(T);
    void* const mem = AllocateRaw(total, alignof(T));
#if defined(__cpp_lib_start_lifetime_as) && __cpp_lib_start_lifetime_as >= 202207L
    return {std::start_lifetime_as_array<T>(mem, count), count};
#else
    // Implicit-object-creating operation starts lifetime of T[count] without zeroing.
    std::memmove(mem, mem, total);
    return {static_cast<T*>(mem), count};
#endif
  }

  void Reset(std::size_t max_retained_bytes = kDefaultMaxRetainedBytes) noexcept {
    RunDestructors();
    if (chunks_.empty()) {
      active_chunk_ = 0U;
      cur_ = nullptr;
      end_ = nullptr;
      return;
    }
    while (chunks_.size() > 1U && total_bytes_ > max_retained_bytes) {
      total_bytes_ -= chunks_.back().size().value();
      chunks_.pop_back();
    }
    if (chunks_.size() == 1U && total_bytes_ > max_retained_bytes) {
      chunks_.clear();
      total_bytes_ = 0U;
      active_chunk_ = 0U;
      cur_ = nullptr;
      end_ = nullptr;
      return;
    }
    active_chunk_ = 0U;
    MutableByteView first = chunks_[0].mutable_view();
    cur_ = first.data();
    end_ = cur_ + first.size();
  }

  void ReleaseAll() noexcept { Reset(0U); }

  [[nodiscard]] std::size_t retained_bytes() const noexcept { return total_bytes_; }
  [[nodiscard]] std::size_t chunk_count() const noexcept { return chunks_.size(); }

 private:
  struct DestructorNode {
    DestructorNode* next = nullptr;
    void (*destroy)(void*) noexcept = nullptr;
    void* object = nullptr;
  };

  void RunDestructors() noexcept {
    DestructorNode* node = dtor_head_;
    dtor_head_ = nullptr;
    while (node != nullptr) {
      DestructorNode* const next = node->next;
      node->destroy(node->object);
      node = next;
    }
  }

  [[nodiscard]] void* AllocateSlow(std::size_t request, std::size_t alignment) {
    // Probe already-allocated subsequent chunks using a local cursor so any failure below
    // leaves active_chunk_, cur_, and end_ completely unchanged (strong exception safety).
    if (!chunks_.empty()) {
      for (std::size_t probe = active_chunk_ + 1U; probe < chunks_.size(); ++probe) {
        MutableByteView view = chunks_[probe].mutable_view();
        void* ptr = view.data();
        std::size_t space = view.size();
        if (std::align(alignment, request, ptr, space) != nullptr) {
          auto* const aligned = static_cast<std::byte*>(ptr);
          active_chunk_ = probe;
          cur_ = aligned + request;
          end_ = view.data() + view.size();
          return aligned;
        }
      }
    }
    constexpr std::size_t kMaxChunkBytes =
        std::numeric_limits<std::size_t>::max() - ByteBuffer::kAllocationHeaderBytes;
    if (alignment > kMaxChunkBytes || request > kMaxChunkBytes - alignment) {
      throw std::bad_alloc{};
    }
    const std::size_t needed = request + alignment;
    std::size_t next_size = std::min(initial_chunk_bytes_, kMaxChunkBytes);
    if (!chunks_.empty()) {
      const std::size_t base = std::max(chunks_.back().size().value(), initial_chunk_bytes_);
      constexpr std::size_t kHalfMaxGrowth = kMaxGrowthChunkBytes / 2U;
      next_size = base >= kHalfMaxGrowth ? kMaxGrowthChunkBytes : (base * 2U);
    }
    const std::size_t chunk_size = std::max(next_size, needed);
    ByteBuffer chunk = ByteBuffer::AllocateUninitialized(ByteCount{chunk_size});
    chunks_.push_back(std::move(chunk));
    total_bytes_ += chunk_size;
    active_chunk_ = chunks_.size() - 1U;
    MutableByteView view = chunks_.back().mutable_view();
    void* ptr = view.data();
    std::size_t space = view.size();
    void* const aligned_void = std::align(alignment, request, ptr, space);
    assert(aligned_void != nullptr);
    auto* const aligned = static_cast<std::byte*>(aligned_void);
    cur_ = aligned + request;
    end_ = view.data() + view.size();
    return aligned;
  }

  std::vector<ByteBuffer> chunks_{};
  std::size_t active_chunk_ = 0U;
  std::byte* cur_ = nullptr;
  std::byte* end_ = nullptr;
  DestructorNode* dtor_head_ = nullptr;
  std::size_t total_bytes_ = 0U;
  std::size_t initial_chunk_bytes_ = kDefaultInitialChunkBytes;
};

}  // namespace modern_sqlite::compiler_detail

#endif  // MODERN_SQLITE_BASE_COMPILER_ARENA_HPP_
