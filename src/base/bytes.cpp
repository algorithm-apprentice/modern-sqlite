#include "modern_sqlite/base/bytes.hpp"

#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace modern_sqlite {

ByteBuffer::ByteBuffer(ByteCount size) {
  const std::size_t count = size.value();
  if (count == 0U) {
    return;
  }
  if (count > std::numeric_limits<std::size_t>::max() - kHeaderBytes) {
    throw std::length_error("ByteBuffer size overflow");
  }
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  auto raw = std::make_unique<std::byte[]>(kHeaderBytes + count);
  std::memcpy(raw.get(), &count, sizeof(count));
  storage_ = std::move(raw);
}

ByteBuffer ByteBuffer::AllocateUninitialized(ByteCount size) {
  const std::size_t count = size.value();
  if (count == 0U) {
    return ByteBuffer{};
  }
  if (count > std::numeric_limits<std::size_t>::max() - kHeaderBytes) {
    throw std::length_error("ByteBuffer size overflow");
  }
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  auto raw = std::make_unique_for_overwrite<std::byte[]>(kHeaderBytes + count);
  std::memcpy(raw.get(), &count, sizeof(count));
  return ByteBuffer{std::move(raw)};
}

ByteBuffer ByteBuffer::CopyOf(ByteView value) {
  const std::size_t count = value.size();
  if (count == 0U) {
    return ByteBuffer{};
  }
  if (count > std::numeric_limits<std::size_t>::max() - kHeaderBytes) {
    throw std::length_error("ByteBuffer size overflow");
  }
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  auto raw = std::make_unique_for_overwrite<std::byte[]>(kHeaderBytes + count);
  std::memcpy(raw.get(), &count, sizeof(count));
  std::memcpy(raw.get() + kHeaderBytes, value.data(), count);
  return ByteBuffer{std::move(raw)};
}

ByteBuffer ByteBuffer::Clone() const { return CopyOf(view()); }

std::size_t ByteBuffer::byte_size() const noexcept {
  if (storage_ == nullptr) {
    return 0U;
  }
  std::size_t count = 0U;
  std::memcpy(&count, storage_.get(), sizeof(count));
  return count;
}

ByteCount ByteBuffer::size() const noexcept { return ByteCount{byte_size()}; }

ByteCount ByteBuffer::capacity() const noexcept { return ByteCount{byte_size()}; }

ByteView ByteBuffer::view() const noexcept {
  if (storage_ == nullptr) {
    return {};
  }
  return ByteView{storage_.get() + kHeaderBytes, byte_size()};
}

MutableByteView ByteBuffer::mutable_view() noexcept {
  if (storage_ == nullptr) {
    return {};
  }
  return MutableByteView{storage_.get() + kHeaderBytes, byte_size()};
}

SharedByteBuffer SharedByteBuffer::FromBuffer(ByteBuffer buffer) {
  auto block = std::make_unique<ControlBlock>(std::move(buffer));
  return SharedByteBuffer{std::unique_ptr<ControlBlock, Deleter>{block.release()}};
}

}  // namespace modern_sqlite
