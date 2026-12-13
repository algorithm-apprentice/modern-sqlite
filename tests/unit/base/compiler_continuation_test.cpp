#include "modern_sqlite/base/compiler_continuation.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace modern_sqlite {
namespace {

using compiler_detail::ContinuationStack;

static_assert(!std::is_copy_constructible_v<ContinuationStack<int>>);
static_assert(!std::is_copy_assignable_v<ContinuationStack<int>>);
static_assert(!std::is_move_constructible_v<ContinuationStack<int>>);
static_assert(!std::is_move_assignable_v<ContinuationStack<int>>);

TEST(CompilerContinuation, StartsEmpty) {
  ContinuationStack<int> pending;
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
    std::unique_ptr<int> frame = pending.Pop();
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
      TrackedContinuation frame = pending.Pop();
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
  EXPECT_TRUE(ids.empty());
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
  EXPECT_TRUE(inline_moved.empty());
  EXPECT_EQ(12U, heap_moved.size());
  EXPECT_EQ(ExplicitId{21U}, heap_moved[11]);

  const std::array<ExplicitId, 3U> src{ExplicitId{1U}, ExplicitId{2U}, ExplicitId{3U}};
  compiler_detail::SmallBuffer<ExplicitId, 4U> assigned;
  assigned.assign_range(src);
  EXPECT_EQ(3U, assigned.size());
  EXPECT_EQ(ExplicitId{2U}, assigned[1]);
}

}  // namespace
}  // namespace modern_sqlite
