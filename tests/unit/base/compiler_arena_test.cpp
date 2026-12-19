#include "modern_sqlite/base/compiler_arena.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace modern_sqlite::compiler_detail {
namespace {

TEST(CompilerArenaTest, LazyInitAlignmentZeroSizeAndReuseAfterReset) {
  CompilerArena arena{512U};
  EXPECT_EQ(arena.chunk_count(), 0U);
  EXPECT_EQ(arena.retained_bytes(), 0U);

  const void* const zero = arena.AllocateRaw(0U, 16U);
  ASSERT_NE(zero, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(zero) % 16U, 0U);
  EXPECT_EQ(arena.chunk_count(), 1U);

  const auto* const b = arena.Emplace<std::uint8_t>(42U);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(*b, 42U);

  struct alignas(16) AlignedStruct {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
  };
  const auto* const aligned = arena.Emplace<AlignedStruct>(AlignedStruct{.lo = 11U, .hi = 22U});
  ASSERT_NE(aligned, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(aligned) % 16U, 0U);
  EXPECT_EQ(aligned->lo, 11U);
  EXPECT_EQ(aligned->hi, 22U);

  const std::size_t bytes_before = arena.retained_bytes();
  const auto span = arena.AllocateArray<std::uint32_t>(32U);
  ASSERT_EQ(span.size(), 32U);
  for (const std::uint32_t v : span) {
    EXPECT_EQ(v, 0U);
  }

  arena.Reset();
  EXPECT_EQ(arena.chunk_count(), 1U);
  EXPECT_EQ(arena.retained_bytes(), bytes_before);

  // Subsequent allocations reuse chunk 0 without adding new chunks.
  const auto* const reused = arena.Emplace<std::uint64_t>(0x12345678ULL);
  ASSERT_NE(reused, nullptr);
  EXPECT_EQ(*reused, 0x12345678ULL);
  EXPECT_EQ(arena.chunk_count(), 1U);
}

TEST(CompilerArenaTest, RunsNonTrivialDestructorsInLifoOrderAndHandlesExceptions) {
  struct DestroyLog {
    std::array<int, 8> ids{};
    std::size_t count = 0U;
    void Record(int id) noexcept {
      if (count < ids.size()) {
        ids[count++] = id;
      }
    }
  };
  DestroyLog destroyed{};
  struct Tracked {
    int id;
    DestroyLog* log;
    std::string payload;
    Tracked(int i, DestroyLog* l, bool fail = false)
        : id(i), log(l), payload("tracked_" + std::to_string(i)) {
      if (fail) {
        throw std::runtime_error{"boom"};
      }
    }
    ~Tracked() { log->Record(id); }
  };

  CompilerArena arena{512U};
  const auto* const first = arena.Emplace<Tracked>(1, &destroyed);
  const auto* const second = arena.Emplace<Tracked>(2, &destroyed);
  EXPECT_EQ(first->payload, "tracked_1");
  EXPECT_EQ(second->payload, "tracked_2");
  EXPECT_THROW((void)arena.Emplace<Tracked>(3, &destroyed, true), std::runtime_error);
  EXPECT_EQ(destroyed.count, 0U);

  // Move-assignment destroys live objects in destination before taking ownership.
  CompilerArena dest{512U};
  (void)dest.Emplace<Tracked>(99, &destroyed);
  dest = std::move(arena);
  ASSERT_EQ(destroyed.count, 1U);
  EXPECT_EQ(destroyed.ids[0], 99);

  // Self move-assignment is a safe no-op.
  CompilerArena* const self_ptr = &dest;
  dest = std::move(*self_ptr);
  EXPECT_EQ(destroyed.count, 1U);

  dest.Reset();
  ASSERT_EQ(destroyed.count, 3U);
  EXPECT_EQ(destroyed.ids[1], 2);
  EXPECT_EQ(destroyed.ids[2], 1);
}

TEST(CompilerArenaTest, GrowthMultiChunkReuseOverflowAndRetentionCap) {
  CompilerArena arena{256U};
  const auto big1 = arena.AllocateUninitializedArray<std::uint64_t>(40U);
  const auto big2 = arena.AllocateUninitializedArray<std::uint64_t>(100U);
  big1[0] = 7U;
  big2[99] = 9U;
  ASSERT_EQ(arena.chunk_count(), 2U);
  const std::size_t retained = arena.retained_bytes();
  EXPECT_GE(retained, 1120U);

  // Reset retaining both chunks and verify multi-chunk reuse without new allocations.
  arena.Reset(retained);
  ASSERT_EQ(arena.chunk_count(), 2U);
  const auto r1 = arena.AllocateUninitializedArray<std::uint64_t>(40U);
  const auto r2 = arena.AllocateUninitializedArray<std::uint64_t>(100U);
  r1[39] = 13U;
  r2[99] = 17U;
  EXPECT_EQ(arena.chunk_count(), 2U);
  EXPECT_EQ(arena.retained_bytes(), retained);

  // Overflow requests throw std::bad_alloc without corrupting active chunk state.
  EXPECT_THROW((void)arena.AllocateRaw(std::numeric_limits<std::size_t>::max(), 8U),
               std::bad_alloc);
  EXPECT_THROW((void)arena.AllocateArray<std::uint64_t>(std::numeric_limits<std::size_t>::max()),
               std::bad_alloc);
  EXPECT_THROW((void)arena.AllocateUninitializedArray<std::uint64_t>(
                   std::numeric_limits<std::size_t>::max()),
               std::bad_alloc);
  const auto* const still_usable = arena.Emplace<std::uint64_t>(12345ULL);
  EXPECT_EQ(*still_usable, 12345ULL);

  // Move constructor transfers ownership cleanly.
  CompilerArena moved{std::move(arena)};
  EXPECT_EQ(moved.chunk_count(), 2U);
  EXPECT_EQ(moved.retained_bytes(), retained);

  // Reset drops excess chunks, and also drops a single oversized chunk when above cap.
  moved.Reset(512U);
  EXPECT_LE(moved.retained_bytes(), 512U);

  CompilerArena oversized{256U};
  (void)oversized.AllocateUninitializedArray<std::uint64_t>(500U);
  EXPECT_EQ(oversized.chunk_count(), 1U);
  oversized.Reset(1024U);
  EXPECT_EQ(oversized.chunk_count(), 0U);
  EXPECT_EQ(oversized.retained_bytes(), 0U);

  moved.ReleaseAll();
  EXPECT_EQ(moved.chunk_count(), 0U);
  EXPECT_EQ(moved.retained_bytes(), 0U);
}

}  // namespace
}  // namespace modern_sqlite::compiler_detail
