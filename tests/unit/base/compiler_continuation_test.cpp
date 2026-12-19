#include "modern_sqlite/base/compiler_continuation.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "modern_sqlite/base/small_vector.hpp"

namespace modern_sqlite {
namespace {

using compiler_detail::ContinuationStack;

static_assert(!std::is_copy_constructible_v<ContinuationStack<int>>);
static_assert(!std::is_copy_assignable_v<ContinuationStack<int>>);
static_assert(!std::is_move_constructible_v<ContinuationStack<int>>);
static_assert(!std::is_move_assignable_v<ContinuationStack<int>>);

TEST(CompilerContinuation, StartsEmpty) {
  const ContinuationStack<int> pending;
  EXPECT_TRUE(pending.empty());
  EXPECT_EQ(0U, pending.size());
}

TEST(CompilerContinuation, PreservesLifoAcrossInlineAndOverflowStorage) {
  ContinuationStack<int> pending;
  pending.Push(1);
  pending.Push(2);
  pending.Push(3);
  EXPECT_EQ(3U, pending.size());
  EXPECT_EQ(3, pending.Pop());
  EXPECT_EQ(2, pending.Pop());
  pending.Push(4);
  EXPECT_EQ(4, pending.Pop());
  EXPECT_EQ(1, pending.Pop());
  EXPECT_TRUE(pending.empty());
}

TEST(CompilerContinuation, TransfersMoveOnlyFramesWithoutCopying) {
  ContinuationStack<std::unique_ptr<int>> pending;
  for (int value = 0; value < 1000; ++value) {
    pending.Push(std::make_unique<int>(value));
  }
  for (int value = 999; value >= 0; --value) {
    const std::unique_ptr<int> frame = pending.Pop();
    ASSERT_NE(nullptr, frame);
    EXPECT_EQ(value, *frame);
  }
  EXPECT_TRUE(pending.empty());
}

struct TrackedContinuation {
  int value;
  std::array<int, 4>& released;
  std::size_t& release_count;
  bool owns = true;

  TrackedContinuation(int id, std::array<int, 4>& events, std::size_t& count) noexcept
      : value(id), released(events), release_count(count) {}

  TrackedContinuation(const TrackedContinuation&) = delete;
  TrackedContinuation& operator=(const TrackedContinuation&) = delete;
  TrackedContinuation& operator=(TrackedContinuation&&) = delete;

  TrackedContinuation(TrackedContinuation&& other) noexcept
      : value(other.value),
        released(other.released),
        release_count(other.release_count),
        owns(std::exchange(other.owns, false)) {}

  ~TrackedContinuation() noexcept {
    if (owns) {
      released[release_count++] = value;
    }
  }
};

TEST(CompilerContinuation, ReleasesRetainedFramesInExplicitLifoOrder) {
  std::array<int, 4> released{};
  std::size_t count = 0;
  {
    ContinuationStack<TrackedContinuation> pending;
    pending.Push(TrackedContinuation{1, released, count});
    pending.Push(TrackedContinuation{2, released, count});
    pending.Push(TrackedContinuation{3, released, count});
  }
  EXPECT_EQ(3U, count);
  EXPECT_EQ((std::array<int, 4>{3, 2, 1, 0}), released);
}

TEST(CompilerContinuation, SupportsLargerInlineCapacityAcrossOverflowAndLifoDestroy) {
  ContinuationStack<int, 8U> pending;
  for (int i = 0; i < 20; ++i) {
    pending.Push(int{i});
  }
  EXPECT_EQ(20U, pending.size());
  for (int i = 19; i >= 0; --i) {
    EXPECT_EQ(i, pending.Pop());
  }
  EXPECT_TRUE(pending.empty());

  std::array<int, 4> released{};
  std::size_t count = 0U;
  {
    ContinuationStack<TrackedContinuation, 4U> inline_only;
    inline_only.Push(TrackedContinuation{1, released, count});
    inline_only.Push(TrackedContinuation{2, released, count});
    inline_only.Push(TrackedContinuation{3, released, count});
  }
  EXPECT_EQ(3U, count);
  EXPECT_EQ((std::array<int, 4>{3, 2, 1, 0}), released);
}

TEST(CompilerContinuation, ReturnedFramesKeepOwnershipUntilTheirCallerReleasesThem) {
  std::array<int, 4> released{};
  std::size_t count = 0;
  {
    ContinuationStack<TrackedContinuation> pending;
    pending.Push(TrackedContinuation{1, released, count});
    pending.Push(TrackedContinuation{2, released, count});
    {
      const TrackedContinuation frame = pending.Pop();
      EXPECT_EQ(2, frame.value);
      EXPECT_EQ(0U, count);
    }
    EXPECT_EQ(1U, count);
    EXPECT_EQ(1U, pending.size());
  }
  EXPECT_EQ(2U, count);
  EXPECT_EQ((std::array<int, 4>{2, 1, 0, 0}), released);
}

TEST(CompilerContinuation, SmallBufferHandlesInlineOverflowCopyMoveAndNonDefaultElements) {
  struct ExplicitId {
    std::uint32_t value;
    constexpr explicit ExplicitId(std::uint32_t v) noexcept : value(v) {}
    constexpr bool operator==(const ExplicitId&) const noexcept = default;
  };
  compiler_detail::SmallBuffer<ExplicitId, 4U> ids;
  EXPECT_TRUE(ids.empty());
  for (std::uint32_t i = 0; i < 4U; ++i) {
    ids.emplace_back(i + 10U);
  }
  EXPECT_EQ(4U, ids.size());
  EXPECT_EQ(4U, ids.capacity());
  const auto inline_copy = ids;
  EXPECT_EQ(4U, inline_copy.size());
  EXPECT_EQ(ExplicitId{13U}, inline_copy[3]);

  auto inline_moved = std::move(ids);
  EXPECT_TRUE(ids.empty());  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(4U, inline_moved.size());
  EXPECT_EQ(ExplicitId{10U}, inline_moved[0]);

  // Spill beyond inline capacity into heap storage.
  for (std::uint32_t i = 4U; i < 12U; ++i) {
    inline_moved.push_back(ExplicitId{i + 10U});
  }
  EXPECT_EQ(12U, inline_moved.size());
  EXPECT_GE(inline_moved.capacity(), 12U);
  for (std::uint32_t i = 0; i < 12U; ++i) {
    EXPECT_EQ(ExplicitId{i + 10U}, inline_moved[i]);
  }

  auto heap_copy = inline_moved;
  EXPECT_EQ(12U, heap_copy.size());
  EXPECT_EQ(ExplicitId{21U}, heap_copy[11]);

  auto heap_moved = std::move(inline_moved);
  EXPECT_TRUE(inline_moved.empty());  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(12U, heap_moved.size());
  EXPECT_EQ(ExplicitId{21U}, heap_moved[11]);

  const std::array<ExplicitId, 3U> src{ExplicitId{1U}, ExplicitId{2U}, ExplicitId{3U}};
  compiler_detail::SmallBuffer<ExplicitId, 4U> assigned;
  assigned.assign_range(src);
  EXPECT_EQ(3U, assigned.size());
  EXPECT_EQ(ExplicitId{2U}, assigned[1]);
}

TEST(CompilerContinuation, SmallVectorAvoidsUnusedConstructionAndSupportsMoveOnlyAndErase) {
  int live_count = 0;
  struct TrackedMoveOnly {
    int* counter;
    int value;
    TrackedMoveOnly(int* c, int v) noexcept : counter(c), value(v) { ++(*counter); }
    TrackedMoveOnly(const TrackedMoveOnly&) = delete;
    TrackedMoveOnly& operator=(const TrackedMoveOnly&) = delete;
    TrackedMoveOnly(TrackedMoveOnly&& o) noexcept : counter(o.counter), value(o.value) {
      o.counter = nullptr;
    }
    TrackedMoveOnly& operator=(TrackedMoveOnly&& o) noexcept {
      if (this != &o) {
        if (counter != nullptr) {
          --(*counter);
        }
        counter = o.counter;
        value = o.value;
        o.counter = nullptr;
      }
      return *this;
    }
    ~TrackedMoveOnly() {
      if (counter != nullptr) {
        --(*counter);
      }
    }
  };

  {
    compiler_detail::SmallVector<TrackedMoveOnly, 4U> vec;
    EXPECT_EQ(0, live_count);
    EXPECT_TRUE(vec.empty());
    EXPECT_EQ(4U, vec.capacity());
    vec.emplace_back(&live_count, 10);
    vec.emplace_back(&live_count, 20);
    vec.emplace_back(&live_count, 30);
    EXPECT_EQ(3, live_count);
    vec.erase(vec.begin() + 1);
    EXPECT_EQ(2, live_count);
    EXPECT_EQ(10, vec[0].value);
    EXPECT_EQ(30, vec[1].value);

    // Move inline vector.
    auto moved_inline = std::move(vec);
    EXPECT_TRUE(vec.empty());  // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(2U, moved_inline.size());
    EXPECT_EQ(2, live_count);

    // Spill to heap beyond inline capacity.
    for (int i = 0; i < 6; ++i) {
      moved_inline.push_back(TrackedMoveOnly(&live_count, 100 + i));
    }
    EXPECT_EQ(8U, moved_inline.size());
    EXPECT_EQ(8, live_count);
    moved_inline.erase_at(2U);
    EXPECT_EQ(7U, moved_inline.size());
    EXPECT_EQ(7, live_count);
    EXPECT_EQ(101, moved_inline[2].value);

    const auto moved_heap = std::move(moved_inline);
    EXPECT_TRUE(moved_inline.empty());  // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(7U, moved_heap.size());
    EXPECT_EQ(7, live_count);
  }
  EXPECT_EQ(0, live_count);

  // Copyable type copy & spill test.
  compiler_detail::SmallVector<int, 3U> ints;
  ints.push_back(1);
  ints.push_back(2);
  const auto copy_inline = ints;
  EXPECT_EQ(2U, copy_inline.size());
  ints.push_back(3);
  ints.push_back(4);
  auto copy_heap = ints;
  EXPECT_EQ(4U, copy_heap.size());
  EXPECT_EQ(4, copy_heap[3]);
}

TEST(CompilerContinuation, SmallVectorResizeRangeEraseAssignAndReleaseAsVector) {
  int live_count = 0;
  struct Tracked {
    int* counter = nullptr;
    int value = 7;
    Tracked() noexcept = default;
    Tracked(int* c, int v) noexcept : counter(c), value(v) { ++(*counter); }
    Tracked(const Tracked& o) noexcept : counter(o.counter), value(o.value) {
      if (counter != nullptr) {
        ++(*counter);
      }
    }
    Tracked(Tracked&& o) noexcept : counter(o.counter), value(o.value) { o.counter = nullptr; }
    Tracked& operator=(const Tracked& o) noexcept {
      if (this != &o) {
        if (counter != nullptr) {
          --(*counter);
        }
        counter = o.counter;
        value = o.value;
        if (counter != nullptr) {
          ++(*counter);
        }
      }
      return *this;
    }
    Tracked& operator=(Tracked&& o) noexcept {
      if (this != &o) {
        if (counter != nullptr) {
          --(*counter);
        }
        counter = o.counter;
        value = o.value;
        o.counter = nullptr;
      }
      return *this;
    }
    ~Tracked() {
      if (counter != nullptr) {
        --(*counter);
      }
    }
  };

  {
    compiler_detail::SmallVector<Tracked, 4U> vec;
    vec.resize(3U);
    EXPECT_EQ(3U, vec.size());
    EXPECT_EQ(7, vec[2].value);
    vec.resize(1U);
    EXPECT_EQ(1U, vec.size());
    vec.resize(6U);
    EXPECT_EQ(6U, vec.size());
    vec.resize(2U);
    EXPECT_EQ(2U, vec.size());

    // Inline range erase and ReleaseAsVector.
    compiler_detail::SmallVector<Tracked, 4U> inline_vec;
    for (int i = 0; i < 4; ++i) {
      inline_vec.emplace_back(&live_count, i * 10);
    }
    EXPECT_EQ(4, live_count);
    const auto* const it = inline_vec.erase(inline_vec.begin() + 1, inline_vec.begin() + 3);
    EXPECT_EQ(2U, inline_vec.size());
    EXPECT_EQ(30, it->value);
    EXPECT_EQ(2, live_count);
    const std::vector<Tracked> released_inline = inline_vec.ReleaseAsVector();
    EXPECT_TRUE(inline_vec.empty());
    ASSERT_EQ(2U, released_inline.size());
    EXPECT_EQ(0, released_inline[0].value);
    EXPECT_EQ(30, released_inline[1].value);
    EXPECT_EQ(2, live_count);

    // Heap assign, range erase, and ReleaseAsVector.
    compiler_detail::SmallVector<Tracked, 2U> heap_vec;
    heap_vec.assign(5U, Tracked{&live_count, 99});
    EXPECT_EQ(5U, heap_vec.size());
    EXPECT_EQ(7, live_count);
    const auto* const hit = heap_vec.erase(heap_vec.begin() + 1, heap_vec.begin() + 4);
    EXPECT_EQ(2U, heap_vec.size());
    EXPECT_EQ(99, hit->value);
    EXPECT_EQ(4, live_count);
    const std::vector<Tracked> released_heap = heap_vec.ReleaseAsVector();
    EXPECT_TRUE(heap_vec.empty());
    EXPECT_EQ(2U, released_heap.size());
    EXPECT_EQ(4, live_count);

    // assign_range inline and overflow.
    const std::array<int, 5U> src{1, 2, 3, 4, 5};
    compiler_detail::SmallVector<int, 3U> assigned;
    assigned.assign(2U, 42);
    EXPECT_EQ(2U, assigned.size());
    EXPECT_EQ(42, assigned[1]);
    assigned.assign_range(src);
    EXPECT_EQ(5U, assigned.size());
    EXPECT_EQ(5, assigned[4]);
  }
  EXPECT_EQ(0, live_count);
}

TEST(CompilerContinuation, SmallVectorSelfAliasingAndExceptionSafety) {
  struct Tracker {
    int live = 0;
    int fail_after = -1;
  };
  Tracker tracker{};
  struct ThrowTracked {
    Tracker* state;
    int value;

    ThrowTracked(Tracker* t, int v) : state(t), value(v) {
      if (state->fail_after == 0) {
        throw std::runtime_error("ctor failure");
      }
      if (state->fail_after > 0) {
        --state->fail_after;
      }
      ++state->live;
    }
    ThrowTracked(const ThrowTracked& o) : state(o.state), value(o.value) {
      if (state->fail_after == 0) {
        throw std::runtime_error("copy failure");
      }
      if (state->fail_after > 0) {
        --state->fail_after;
      }
      ++state->live;
    }
    ThrowTracked(ThrowTracked&& o) noexcept : state(o.state), value(o.value) { o.state = nullptr; }
    ThrowTracked& operator=(const ThrowTracked& o) {
      if (this != &o) {
        if (o.state->fail_after == 0) {
          throw std::runtime_error("copy-assign failure");
        }
        if (o.state->fail_after > 0) {
          --o.state->fail_after;
        }
        if (state != nullptr) {
          --state->live;
        }
        state = o.state;
        value = o.value;
        if (state != nullptr) {
          ++state->live;
        }
      }
      return *this;
    }
    ThrowTracked& operator=(ThrowTracked&& o) noexcept {
      if (this != &o) {
        if (state != nullptr) {
          --state->live;
        }
        state = o.state;
        value = o.value;
        o.state = nullptr;
      }
      return *this;
    }
    ~ThrowTracked() {
      if (state != nullptr) {
        --state->live;
      }
    }
  };

  {
    // Self-aliasing push_back / emplace_back across inline->heap spill.
    compiler_detail::SmallVector<ThrowTracked, 2U> vec;
    vec.emplace_back(&tracker, 11);
    vec.emplace_back(&tracker, 22);
    vec.push_back(vec[0]);  // Triggers spill while aliasing vec[0].
    ASSERT_EQ(3U, vec.size());
    EXPECT_EQ(11, vec[0].value);
    EXPECT_EQ(22, vec[1].value);
    EXPECT_EQ(11, vec[2].value);

    // Self-aliasing emplace_back across inline->heap spill.
    compiler_detail::SmallVector<ThrowTracked, 2U> vec2;
    vec2.emplace_back(&tracker, 33);
    vec2.emplace_back(&tracker, 44);
    vec2.emplace_back(vec2.back());
    ASSERT_EQ(3U, vec2.size());
    EXPECT_EQ(44, vec2[2].value);

    // Self-aliasing assign(count, vec[0]) both inline and spilling to heap.
    compiler_detail::SmallVector<ThrowTracked, 3U> vec3;
    vec3.emplace_back(&tracker, 55);
    vec3.assign(3U, vec3[0]);
    ASSERT_EQ(3U, vec3.size());
    EXPECT_EQ(55, vec3[2].value);
    vec3.assign(5U, vec3[0]);
    ASSERT_EQ(5U, vec3.size());
    EXPECT_EQ(55, vec3[4].value);

    // Self-copy and self-move assignment.
    auto& alias = vec3;
    vec3 = alias;
    EXPECT_EQ(5U, vec3.size());
    EXPECT_EQ(55, vec3[0].value);
    vec3 = std::move(alias);
    EXPECT_EQ(5U, vec3.size());

    // Strong exception safety when SpillAndEmplace or heap assign throws.
    compiler_detail::SmallVector<ThrowTracked, 2U> vec4;
    vec4.emplace_back(&tracker, 1);
    vec4.emplace_back(&tracker, 2);
    tracker.fail_after = 0;
    EXPECT_THROW(vec4.push_back(vec4[0]), std::runtime_error);
    EXPECT_EQ(2U, vec4.size());
    EXPECT_EQ(1, vec4[0].value);
    EXPECT_EQ(2, vec4[1].value);

    tracker.fail_after = 2;
    EXPECT_THROW(vec4.assign(5U, vec4[0]), std::runtime_error);
    EXPECT_EQ(2U, vec4.size());
    EXPECT_EQ(1, vec4[0].value);
    EXPECT_EQ(2, vec4[1].value);
    tracker.fail_after = -1;
  }
  EXPECT_EQ(0, tracker.live);
}

TEST(CompilerContinuation, SmallVectorCompactHeapSpillAndCrossStateTransfers) {
  // Heap spill uses a single-allocation unique_ptr<T, HeapDeleter> instead of an inline
  // std::vector<T> + bool flag (40B vs 56B for SmallVector<uint64_t, 2>).
  static_assert(sizeof(compiler_detail::SmallVector<std::uint64_t, 2U>) <= 40U);

  // Move/copy across all four (inline/heap) x (inline/heap) assignment combinations + clear reuse.
  compiler_detail::SmallVector<int, 2U> a;
  a.push_back(1);
  a.push_back(2);
  a.push_back(3);  // spilled to heap

  compiler_detail::SmallVector<int, 2U> b;
  b.push_back(9);  // inline

  // inline <- heap copy
  b = a;
  ASSERT_EQ(3U, b.size());
  EXPECT_EQ(1, b[0]);
  EXPECT_EQ(3, b[2]);

  // heap <- inline copy
  compiler_detail::SmallVector<int, 2U> c;
  c.push_back(7);
  b = c;
  ASSERT_EQ(1U, b.size());
  EXPECT_EQ(7, b[0]);

  // inline <- heap move, then reuse moved-from source
  compiler_detail::SmallVector<int, 2U> d;
  d.push_back(42);
  d = std::move(a);
  ASSERT_EQ(3U, d.size());
  EXPECT_EQ(3, d[2]);
  EXPECT_TRUE(a.empty());
  a.push_back(100);
  ASSERT_EQ(1U, a.size());
  EXPECT_EQ(100, a[0]);

  // heap <- inline move, then ReleaseAsVector on both inline and heap states
  d = std::move(a);
  ASSERT_EQ(1U, d.size());
  EXPECT_EQ(100, d[0]);
  std::vector<int> released_inline = d.ReleaseAsVector();
  ASSERT_EQ(1U, released_inline.size());
  EXPECT_EQ(100, released_inline[0]);
  EXPECT_TRUE(d.empty());

  const std::array vals{5, 6, 7, 8};
  d.assign(vals.begin(), vals.end());
  // Re-assigning count <= capacity() on a spilled nothrow-copyable SmallVector reuses heap storage.
  const int* const heap_ptr = d.data();
  const std::size_t heap_cap = d.capacity();
  d.assign(2U, 77);
  EXPECT_EQ(heap_ptr, d.data());
  EXPECT_EQ(heap_cap, d.capacity());
  ASSERT_EQ(2U, d.size());
  EXPECT_EQ(77, d[0]);
  EXPECT_EQ(77, d[1]);
  d.assign(vals.begin(), vals.end());
  std::vector<int> released_heap = d.ReleaseAsVector();
  ASSERT_EQ(4U, released_heap.size());
  EXPECT_EQ(5, released_heap[0]);
  EXPECT_EQ(8, released_heap[3]);
  EXPECT_TRUE(d.empty());
}

TEST(CompilerContinuation, SmallBufferLazyInlineStorageHandlesOptionalCopyMoveResizeAndSpill) {
  const compiler_detail::SmallBuffer<std::optional<std::uint64_t>, 4U> empty_buf;
  EXPECT_TRUE(empty_buf.empty());
  EXPECT_EQ(0U, empty_buf.size());
  EXPECT_EQ(4U, empty_buf.capacity());

  compiler_detail::SmallBuffer<std::optional<std::uint64_t>, 4U> buf;
  buf.resize(2U);
  ASSERT_EQ(2U, buf.size());
  EXPECT_FALSE(buf[0].has_value());
  EXPECT_FALSE(buf[1].has_value());
  buf[1] = 42U;
  buf.emplace_back(99U);
  buf.push_back(std::nullopt);
  ASSERT_EQ(4U, buf.size());
  EXPECT_EQ(42U, buf[1]);
  EXPECT_EQ(99U, buf[2]);
  EXPECT_FALSE(buf[3].has_value());

  // Inline copy & move.
  const auto copied_inline = buf;
  ASSERT_EQ(4U, copied_inline.size());
  EXPECT_EQ(99U, copied_inline[2]);

  auto moved_inline = std::move(buf);
  EXPECT_TRUE(buf.empty());  // NOLINT(bugprone-use-after-move)
  ASSERT_EQ(4U, moved_inline.size());
  EXPECT_EQ(42U, moved_inline[1]);

  // Spill beyond InlineCap via emplace_back & resize.
  moved_inline.emplace_back(777U);
  ASSERT_EQ(5U, moved_inline.size());
  EXPECT_EQ(777U, moved_inline[4]);
  moved_inline.resize(7U);
  ASSERT_EQ(7U, moved_inline.size());
  EXPECT_FALSE(moved_inline[5].has_value());
  EXPECT_FALSE(moved_inline[6].has_value());

  // Heap copy & move assignment back into an inline buffer.
  compiler_detail::SmallBuffer<std::optional<std::uint64_t>, 4U> target;
  target.assign(2U, std::optional<std::uint64_t>{5U});
  ASSERT_EQ(2U, target.size());
  EXPECT_EQ(5U, target[1]);
  target = copied_inline;
  ASSERT_EQ(4U, target.size());
  EXPECT_EQ(99U, target[2]);
  target = std::move(moved_inline);
  ASSERT_EQ(7U, target.size());
  EXPECT_EQ(777U, target[4]);

  // assign_range inline and spilled, plus self-aliasing inline assign.
  const std::array<std::optional<std::uint64_t>, 5U> range{1U, std::nullopt, 3U, 4U, 5U};
  compiler_detail::SmallBuffer<std::optional<std::uint64_t>, 4U> ranged;
  ranged.assign_range(std::span{range}.first(3U));
  const auto ranged_inline = ranged.span();
  ASSERT_EQ(3U, ranged_inline.size());
  ASSERT_NE(nullptr, ranged_inline.data());
  EXPECT_EQ(1U, ranged_inline[0]);
  EXPECT_FALSE(ranged_inline[1].has_value());
  EXPECT_EQ(3U, ranged_inline[2]);
  ranged.assign(3U, ranged[0]);
  ASSERT_EQ(3U, ranged.size());
  EXPECT_EQ(1U, ranged[2]);
  ranged.assign_range(range);
  const auto ranged_heap = ranged.span();
  ASSERT_EQ(5U, ranged_heap.size());
  ASSERT_NE(nullptr, ranged_heap.data());
  EXPECT_EQ(5U, ranged_heap[4]);
}

TEST(CompilerContinuation, SmallVectorTrivialResizeAndAssignInlineAndHeap) {
  compiler_detail::SmallVector<std::uint8_t, 8U> bytes;
  bytes.resize(6U);
  ASSERT_EQ(6U, bytes.size());
  for (std::size_t i = 0U; i < 6U; ++i) {
    EXPECT_EQ(0U, bytes[i]);
    bytes[i] = static_cast<std::uint8_t>(i + 1U);
  }
  bytes.resize(3U);
  ASSERT_EQ(3U, bytes.size());
  EXPECT_EQ(3U, bytes[2]);
  bytes.resize(8U);
  ASSERT_EQ(8U, bytes.size());
  EXPECT_EQ(1U, bytes[0]);
  EXPECT_EQ(0U, bytes[3]);
  EXPECT_EQ(0U, bytes[7]);
  bytes.resize(16U);
  ASSERT_EQ(16U, bytes.size());
  EXPECT_EQ(3U, bytes[2]);
  EXPECT_EQ(0U, bytes[15]);

  compiler_detail::SmallVector<std::uint32_t, 4U> vals;
  vals.assign(4U, 0x12345678U);
  ASSERT_EQ(4U, vals.size());
  EXPECT_EQ(0x12345678U, vals[3]);
  // Self-aliasing assign on trivial type inline and spilling to heap.
  vals.assign(3U, vals[2]);
  ASSERT_EQ(3U, vals.size());
  EXPECT_EQ(0x12345678U, vals[0]);
  vals.assign(10U, vals[1]);
  ASSERT_EQ(10U, vals.size());
  EXPECT_EQ(0x12345678U, vals[9]);
  // Heap-backed count <= capacity() trivial self-aliasing assign fast path.
  vals.assign(5U, vals[9]);
  ASSERT_EQ(5U, vals.size());
  EXPECT_EQ(0x12345678U, vals[4]);
}

}  // namespace
}  // namespace modern_sqlite
