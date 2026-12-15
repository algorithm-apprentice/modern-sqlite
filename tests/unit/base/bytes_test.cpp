#include "modern_sqlite/base/bytes.hpp"

#include <gtest/gtest.h>

#include <array>
#include <concepts>
#include <cstddef>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace modern_sqlite {
namespace {

static_assert(!std::same_as<ByteOffset, ByteCount>);
static_assert(std::same_as<ByteView, std::span<const std::byte>>);
static_assert(std::same_as<MutableByteView, std::span<std::byte>>);
static_assert(sizeof(ByteOffset) == sizeof(std::size_t));
static_assert(sizeof(ByteCount) == sizeof(std::size_t));
static_assert(!std::copy_constructible<ByteBuffer>);
static_assert(std::movable<ByteBuffer>);
static_assert(sizeof(ByteBuffer) == sizeof(void*));
static_assert(sizeof(SharedByteBuffer) == sizeof(void*));

TEST(Bytes, CreatesEmptyTextView) {
  const ByteView bytes = AsBytes(std::string_view{});

  EXPECT_TRUE(bytes.empty());
  EXPECT_TRUE(AsStringView(bytes).empty());
}

TEST(Bytes, PreservesEmbeddedNullBytesWithoutCopying) {
  const std::string text{"a\0b", 3};
  const ByteView bytes = AsBytes(text);

  ASSERT_EQ(3U, bytes.size());
  EXPECT_EQ(std::byte{'a'}, bytes[0]);
  EXPECT_EQ(std::byte{0}, bytes[1]);
  EXPECT_EQ(std::byte{'b'}, bytes[2]);
  EXPECT_EQ(text.data(), AsStringView(bytes).data());
}

TEST(Bytes, MutableTextViewUpdatesOriginalStorage) {
  std::array<char, 3> text{'a', 'b', 'c'};
  const MutableByteView bytes = AsWritableBytes(text);

  bytes[1] = std::byte{'x'};

  EXPECT_EQ((std::array<char, 3>{'a', 'x', 'c'}), text);
}

TEST(Bytes, CheckedSliceAcceptsBoundaries) {
  const std::string text = "abcd";
  const ByteView bytes = AsBytes(text);

  const auto full = Slice(bytes, ByteOffset{0}, ByteCount{4});
  const auto empty_suffix = Slice(bytes, ByteOffset{4}, ByteCount{0});

  ASSERT_TRUE(full.has_value());
  EXPECT_EQ("abcd", AsStringView(*full));
  ASSERT_TRUE(empty_suffix.has_value());
  EXPECT_TRUE(empty_suffix->empty());
}

TEST(Bytes, CheckedSliceRejectsInvalidAndOverflowingRanges) {
  const ByteView bytes = AsBytes("abcd");

  const auto past_end = Slice(bytes, ByteOffset{5}, ByteCount{0});
  const auto too_long = Slice(bytes, ByteOffset{3}, ByteCount{2});
  const auto overflowing =
      Slice(bytes, ByteOffset{std::numeric_limits<std::size_t>::max()}, ByteCount{2});

  ASSERT_FALSE(past_end.has_value());
  EXPECT_EQ(ByteError::OutOfRange, past_end.error());
  ASSERT_FALSE(too_long.has_value());
  EXPECT_EQ(ByteError::OutOfRange, too_long.error());
  ASSERT_FALSE(overflowing.has_value());
  EXPECT_EQ(ByteError::OutOfRange, overflowing.error());
}

TEST(Bytes, MutableSliceUpdatesOriginalStorage) {
  std::array<std::byte, 3> storage{
      std::byte{'a'},
      std::byte{'b'},
      std::byte{'c'},
  };

  auto middle = Slice(MutableByteView{storage}, ByteOffset{1}, ByteCount{1});

  ASSERT_TRUE(middle.has_value());
  (*middle)[0] = std::byte{'x'};
  EXPECT_EQ(std::byte{'x'}, storage[1]);
}

TEST(ByteBuffer, AllocatesZeroInitializedStorage) {
  const ByteBuffer buffer{ByteCount{3}};

  EXPECT_EQ(3U, buffer.size().value());
  EXPECT_FALSE(buffer.empty());
  EXPECT_EQ((std::array<std::byte, 3>{std::byte{0}, std::byte{0}, std::byte{0}}),
            (std::array<std::byte, 3>{
                buffer.view()[0],
                buffer.view()[1],
                buffer.view()[2],
            }));
}

TEST(ByteBuffer, DefaultConstructionIsEmpty) {
  ByteBuffer buffer;
  ByteBuffer zero{ByteCount{0}};
  ByteBuffer copied_empty = ByteBuffer::CopyOf(ByteView{});

  EXPECT_TRUE(buffer.empty());
  EXPECT_EQ(0U, buffer.size().value());
  EXPECT_EQ(nullptr, buffer.data());
  EXPECT_TRUE(buffer.view().empty());
  EXPECT_TRUE(buffer.mutable_view().empty());
  EXPECT_TRUE(zero.empty());
  EXPECT_EQ(nullptr, zero.data());
  EXPECT_TRUE(copied_empty.empty());
  EXPECT_EQ(nullptr, copied_empty.data());
  EXPECT_THROW((void)ByteBuffer{ByteCount{std::numeric_limits<std::size_t>::max()}},
               std::length_error);
}

TEST(ByteBuffer, AllocateUninitializedHandlesEmptyOverwriteAndOverflow) {
  const ByteBuffer empty = ByteBuffer::AllocateUninitialized(ByteCount{0});
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(0U, empty.size().value());
  EXPECT_EQ(nullptr, empty.data());

  ByteBuffer buffer = ByteBuffer::AllocateUninitialized(ByteCount{16});
  ASSERT_EQ(16U, buffer.size().value());
  ASSERT_EQ(16U, buffer.capacity().value());
  const std::string_view payload = "0123456789abcdef";
  std::memcpy(buffer.mutable_view().data(), payload.data(), payload.size());
  EXPECT_EQ(payload, AsStringView(buffer.view()));

  EXPECT_THROW(
      (void)ByteBuffer::AllocateUninitialized(ByteCount{std::numeric_limits<std::size_t>::max()}),
      std::length_error);
}

TEST(ByteBuffer, CopyAndCloneAreExplicitAndIndependent) {
  ByteBuffer buffer = ByteBuffer::CopyOf(AsBytes("abc"));
  const ByteBuffer clone = buffer.Clone();

  buffer.mutable_view()[1] = std::byte{'x'};

  EXPECT_EQ("axc", AsStringView(buffer.view()));
  EXPECT_EQ("abc", AsStringView(clone.view()));
}

TEST(ByteBuffer, MovesOwnedStorage) {
  ByteBuffer original = ByteBuffer::CopyOf(AsBytes("abc"));
  const std::byte* original_data = original.view().data();

  const ByteBuffer moved = std::move(original);

  EXPECT_EQ(original_data, moved.view().data());
  EXPECT_EQ("abc", AsStringView(moved.view()));
}

TEST(SharedByteBuffer, SharesImmutableStorageAndTracksUseCount) {
  SharedByteBuffer empty;
  EXPECT_FALSE(static_cast<bool>(empty));
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(0U, empty.use_count());

  SharedByteBuffer from_empty = SharedByteBuffer::FromBuffer(ByteBuffer{});
  EXPECT_TRUE(static_cast<bool>(from_empty));
  EXPECT_TRUE(from_empty.empty());
  EXPECT_EQ(0U, from_empty.size().value());
  EXPECT_EQ(1U, from_empty.use_count());

  SharedByteBuffer shared = SharedByteBuffer::FromBuffer(ByteBuffer::CopyOf(AsBytes("shared")));
  EXPECT_TRUE(static_cast<bool>(shared));
  EXPECT_EQ(1U, shared.use_count());
  EXPECT_EQ(6U, shared.size().value());
  EXPECT_EQ("shared", AsStringView(shared.view()));

  SharedByteBuffer copy = shared;
  EXPECT_EQ(2U, shared.use_count());
  EXPECT_EQ(shared.view().data(), copy.view().data());

  // Copy assignment: self, same control block, cross control block, and empty overwrite.
  SharedByteBuffer& copy_alias = copy;
  copy = copy_alias;
  EXPECT_EQ(2U, shared.use_count());
  copy = shared;
  EXPECT_EQ(2U, shared.use_count());
  EXPECT_EQ(shared.view().data(), copy.view().data());

  SharedByteBuffer other = SharedByteBuffer::FromBuffer(ByteBuffer::CopyOf(AsBytes("other_buf")));
  EXPECT_EQ(1U, other.use_count());
  copy = other;
  EXPECT_EQ(1U, shared.use_count());
  EXPECT_EQ(2U, other.use_count());
  EXPECT_EQ("other_buf", AsStringView(copy.view()));

  copy = empty;
  EXPECT_FALSE(static_cast<bool>(copy));
  EXPECT_EQ(1U, other.use_count());

  // Move construction and move assignment (including self-move).
  SharedByteBuffer moved = std::move(other);
  EXPECT_EQ(0U, other.use_count());
  EXPECT_EQ(1U, moved.use_count());
  EXPECT_EQ("other_buf", AsStringView(moved.view()));

  SharedByteBuffer& moved_alias = moved;
  moved = std::move(moved_alias);
  EXPECT_EQ(1U, moved.use_count());
  EXPECT_EQ("other_buf", AsStringView(moved.view()));

  moved = std::move(shared);
  EXPECT_EQ(0U, shared.use_count());
  EXPECT_EQ(1U, moved.use_count());
  EXPECT_EQ("shared", AsStringView(moved.view()));

  moved.reset();
  EXPECT_EQ(0U, moved.use_count());
}

TEST(CopyBytes, SupportsForwardOverlap) {
  ByteBuffer buffer = ByteBuffer::CopyOf(AsBytes("abcdef"));
  const ByteView source = buffer.view().first(4);
  const MutableByteView destination = buffer.mutable_view().subspan(2, 4);

  const auto result = CopyBytes(destination, source);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ("ababcd", AsStringView(buffer.view()));
}

TEST(CopyBytes, SupportsBackwardOverlap) {
  ByteBuffer buffer = ByteBuffer::CopyOf(AsBytes("abcdef"));
  const ByteView source = buffer.view().subspan(2, 4);
  const MutableByteView destination = buffer.mutable_view().first(4);

  const auto result = CopyBytes(destination, source);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ("cdefef", AsStringView(buffer.view()));
}

TEST(CopyBytes, RejectsSmallDestinationWithoutMutation) {
  std::array<std::byte, 3> destination{
      std::byte{'x'},
      std::byte{'y'},
      std::byte{'z'},
  };
  const auto original = destination;

  const auto result = CopyBytes(destination, AsBytes("abcd"));

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(ByteError::DestinationTooSmall, result.error());
  EXPECT_EQ(original, destination);
}

TEST(CopyBytes, AcceptsEmptyViews) {
  const auto result = CopyBytes(MutableByteView{}, ByteView{});

  EXPECT_TRUE(result.has_value());
}

}  // namespace
}  // namespace modern_sqlite
