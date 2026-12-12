#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "src/runtime/sql_value_access.hpp"
#include "tests/support/aligned_allocation.hpp"

namespace {

std::atomic<bool> fail_allocations = false;
std::atomic<std::size_t> allocation_count = 0;
std::atomic<std::size_t> live_allocations = 0;

[[nodiscard]] void* Allocate(std::size_t size) {
  allocation_count.fetch_add(1, std::memory_order_relaxed);
  if (fail_allocations.load(std::memory_order_relaxed)) {
    throw std::bad_alloc{};
  }
  if (void* memory = std::malloc(size == 0 ? 1 : size); memory != nullptr) {
    live_allocations.fetch_add(1, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* AllocateAligned(std::size_t size, std::size_t alignment) {
  allocation_count.fetch_add(1, std::memory_order_relaxed);
  if (fail_allocations.load(std::memory_order_relaxed)) {
    throw std::bad_alloc{};
  }
  void* memory = nullptr;
  if (modern_sqlite::test_support::AllocateAligned(&memory, alignment,
                                                   size == 0 ? alignment : size) == 0) {
    live_allocations.fetch_add(1, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

void Deallocate(void* memory, bool aligned = false) noexcept {
  if (memory != nullptr) {
    live_allocations.fetch_sub(1, std::memory_order_relaxed);
    if (aligned) {
      modern_sqlite::test_support::FreeAligned(memory);
    } else {
      std::free(memory);
    }
  }
}

[[nodiscard]] bool CheckInlineFactoriesAndMoves() {
  using namespace modern_sqlite;
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  bool correct = false;
  {
    fail_allocations.store(true, std::memory_order_relaxed);
    SqlValue source = SqlValue::Text("inline");
    SqlValue clone = source.Clone();
    SqlValue moved{std::move(source)};
    SqlValue destination = SqlValue::Integer(1);
    destination = std::move(moved);
    SqlValue copy_text;
    SqlValue copy_blob;
    constexpr std::string_view max_inline{"0123456789abcde", 15};
    const SqlValue view_inline = SqlValue::Text(Utf8View{max_inline});
    const SqlValue view_empty = SqlValue::Text(Utf8View{});
    const bool inline_copies_ok =
        view_inline.text_value()->bytes() == max_inline && view_empty.text_value()->empty() &&
        SqlValueAccess::CopyText(copy_text, Utf8View{max_inline}).has_value() &&
        SqlValueAccess::CopyBlob(copy_blob, AsBytes(max_inline)).has_value() &&
        copy_text.text_value()->bytes() == max_inline &&
        AsStringView(*copy_blob.blob_value()) == max_inline &&
        copy_text.Clone().text_value()->bytes() == max_inline &&
        AsStringView(*copy_blob.Clone().blob_value()) == max_inline &&
        SqlValueAccess::CopyText(copy_text, Utf8View{copy_text.text_value()->bytes().substr(1)})
            .has_value() &&
        copy_text.text_value()->bytes() == max_inline.substr(1);
    correct = inline_copies_ok && source.type() == SqlValueType::Null &&
              moved.type() == SqlValueType::Null && destination.text_value()->bytes() == "inline" &&
              clone.text_value()->bytes() == "inline" &&
              destination.text_value()->data() != clone.text_value()->data();
    fail_allocations.store(false, std::memory_order_relaxed);
  }
  return correct && live_before == live_allocations.load(std::memory_order_relaxed);
}

[[nodiscard]] bool CheckMembershipHashAllocations() {
  using namespace modern_sqlite;
  const std::string bytes(1024, 'x');
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  bool correct = false;
  {
    const SqlValue text = SqlValue::Text(bytes);
    const SqlValue blob = SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes)));
    SqlValue borrowed;
    SqlValueAccess::BorrowStable(borrowed, text);
    SqlValue retained;
    if (!SqlValueAccess::CopyText(retained, Utf8View{bytes}).has_value()) {
      return false;
    }
    const auto capacity = retained.owned_capacity_bytes();
    SqlValueAccess::SetInteger(retained, -1);
    const char* const text_data = text.text_value()->data();
    const std::byte* const blob_data = blob.blob_value()->data();
    allocation_count.store(0, std::memory_order_relaxed);
    fail_allocations.store(true, std::memory_order_relaxed);
    const auto text_hash = HashSqlValueForMembership(text);
    const auto blob_hash = HashSqlValueForMembership(blob);
    const auto borrowed_hash = HashSqlValueForMembership(borrowed);
    const auto retained_hash = HashSqlValueForMembership(retained);
    correct = text_hash == 0xf0f0f0f0f0f0f4f0ULL && blob_hash == 0x7878787878787c78ULL &&
              borrowed_hash == text_hash && retained_hash == 0xffffffffffffffffULL &&
              allocation_count.load(std::memory_order_relaxed) == 0U &&
              text.text_value()->data() == text_data && blob.blob_value()->data() == blob_data &&
              text.text_value()->bytes() == bytes && AsStringView(*blob.blob_value()) == bytes &&
              retained.owned_capacity_bytes() == capacity;
    fail_allocations.store(false, std::memory_order_relaxed);
    if (!correct) {
      std::fprintf(
          stderr,
          "membership hash controls: text=%llx blob=%llx borrowed=%llx retained=%llx "
          "allocations=%zu stable_text=%d stable_blob=%d capacity=%zu/%zu\n",
          static_cast<unsigned long long>(text_hash), static_cast<unsigned long long>(blob_hash),
          static_cast<unsigned long long>(borrowed_hash),
          static_cast<unsigned long long>(retained_hash),
          allocation_count.load(std::memory_order_relaxed), text.text_value()->data() == text_data,
          blob.blob_value()->data() == blob_data, retained.owned_capacity_bytes(), capacity);
    }
  }
  return correct && live_before == live_allocations.load(std::memory_order_relaxed);
}

[[nodiscard]] bool CheckRetainedTransitions() {
  using namespace modern_sqlite;
  const std::string text(512, 't');
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  bool correct = false;
  {
    SqlValue value;
    allocation_count.store(0, std::memory_order_relaxed);
    const auto copied = SqlValueAccess::CopyText(value, Utf8View{text});
    if (!copied.has_value() || allocation_count.load(std::memory_order_relaxed) != 1U) {
      return false;
    }
    const auto* address = AsBytes(value.text_value()->bytes()).data();
    const std::size_t capacity = value.owned_capacity_bytes();
    allocation_count.store(0, std::memory_order_relaxed);
    fail_allocations.store(true, std::memory_order_relaxed);
    SqlValueAccess::SetInteger(value, 3);
    SqlValueAccess::SetReal(value, 1.25);
    SqlValueAccess::SetNull(value);
    const auto blob = SqlValueAccess::CopyBlob(value, AsBytes("blob"));
    correct = blob.has_value() && value.blob_value()->data() == address &&
              AsStringView(*value.blob_value()) == "blob";
    const auto empty = SqlValueAccess::CopyText(value, Utf8View{});
    correct = correct && empty.has_value() && value.text_value()->empty() &&
              value.owned_capacity_bytes() == capacity &&
              allocation_count.load(std::memory_order_relaxed) == 0U;
    SqlValueAccess::Release(value);
    correct = correct && value.type() == SqlValueType::Null && value.owned_capacity_bytes() == 0U;
    fail_allocations.store(false, std::memory_order_relaxed);
  }
  return correct && live_before == live_allocations.load(std::memory_order_relaxed);
}

[[nodiscard]] bool CheckStrongCopyFailures() {
  using namespace modern_sqlite;
  const std::string text(512, 't');
  for (const bool blob : {false, true}) {
    const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
    bool correct = false;
    {
      SqlValue value =
          blob ? SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(text))) : SqlValue::Text(text);
      const ByteView source = blob ? *value.blob_value() : AsBytes(value.text_value()->bytes());
      const auto* address = source.data();
      const std::size_t capacity = value.owned_capacity_bytes();
      const std::size_t owned_live = live_allocations.load(std::memory_order_relaxed);
      fail_allocations.store(true, std::memory_order_relaxed);
      const auto rejected = blob ? SqlValueAccess::CopyBlob(value, source)
                                 : SqlValueAccess::CopyText(value, Utf8View{AsStringView(source)});
      fail_allocations.store(false, std::memory_order_relaxed);
      const ByteView preserved = blob ? *value.blob_value() : AsBytes(value.text_value()->bytes());
      correct = !rejected.has_value() && rejected.error().code() == ErrorCode::OutOfMemory &&
                preserved.data() == address && AsStringView(preserved) == text &&
                value.owned_capacity_bytes() == capacity &&
                live_allocations.load(std::memory_order_relaxed) == owned_live;
      const auto retried = SqlValueAccess::CopyBlob(value, preserved);
      correct = correct && retried.has_value() && AsStringView(*value.blob_value()) == text;
    }
    if (!correct || live_before != live_allocations.load(std::memory_order_relaxed)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool CheckAliasedGrowFailure() {
  using namespace modern_sqlite;
  ByteBuffer storage = ByteBuffer::CopyOf(AsBytes("payload"));
  const auto* address = storage.view().data();
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  fail_allocations.store(true, std::memory_order_relaxed);
  const auto rejected = SqlValueAccess::RetainBytes(storage, storage.view(), ByteCount{2});
  fail_allocations.store(false, std::memory_order_relaxed);
  if (rejected.has_value() || rejected.error().code() != ErrorCode::OutOfMemory ||
      address != storage.view().data() || AsStringView(storage.view()) != "payload" ||
      live_before != live_allocations.load(std::memory_order_relaxed)) {
    return false;
  }
  const auto retried = SqlValueAccess::RetainBytes(storage, storage.view(), ByteCount{2});
  return retried.has_value() && AsStringView(*retried) == "payload" &&
         storage.size() == ByteCount{9} &&
         live_before == live_allocations.load(std::memory_order_relaxed);
}

[[nodiscard]] bool CheckRetainedGrowFailure() {
  using namespace modern_sqlite;
  const std::string initial(32, 's');
  const std::string text(512, 't');
  // 1. Retained -> Retained grow OOM (initial > 15B so storage_kind_ == Retained).
  SqlValue value;
  if (!SqlValueAccess::CopyText(value, Utf8View{initial}).has_value()) {
    return false;
  }
  const auto* address = value.text_value()->data();
  const std::size_t capacity = value.owned_capacity_bytes();
  if (capacity == 0U) {
    return false;
  }
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  fail_allocations.store(true, std::memory_order_relaxed);
  const auto rejected = SqlValueAccess::CopyText(value, Utf8View{text});
  fail_allocations.store(false, std::memory_order_relaxed);
  if (rejected.has_value() || rejected.error().code() != ErrorCode::OutOfMemory ||
      value.text_value()->bytes() != initial || value.text_value()->data() != address ||
      value.owned_capacity_bytes() != capacity ||
      live_before != live_allocations.load(std::memory_order_relaxed)) {
    return false;
  }
  // 2. Inline -> Retained grow OOM (initial <= 15B so storage_kind_ == Inline).
  SqlValue inline_val;
  if (!SqlValueAccess::CopyText(inline_val, Utf8View{"short"}).has_value() ||
      inline_val.owned_capacity_bytes() != 0U) {
    return false;
  }
  const auto* inline_addr = inline_val.text_value()->data();
  const std::size_t inline_live = live_allocations.load(std::memory_order_relaxed);
  fail_allocations.store(true, std::memory_order_relaxed);
  const auto inline_rejected = SqlValueAccess::CopyText(inline_val, Utf8View{text});
  fail_allocations.store(false, std::memory_order_relaxed);
  return !inline_rejected.has_value() && inline_rejected.error().code() == ErrorCode::OutOfMemory &&
         inline_val.text_value()->bytes() == "short" &&
         inline_val.text_value()->data() == inline_addr &&
         inline_val.owned_capacity_bytes() == 0U &&
         inline_live == live_allocations.load(std::memory_order_relaxed);
}

[[nodiscard]] bool CheckStaticBorrowCopies() {
  using namespace modern_sqlite;
  const std::string text(512, 't');
  for (const bool blob : {false, true}) {
    const SqlValue owner =
        blob ? SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(text))) : SqlValue::Text(text);
    SqlValue destination;
    if (!SqlValueAccess::CopyText(destination, Utf8View{text}).has_value()) {
      return false;
    }
    const std::size_t capacity = destination.owned_capacity_bytes();
    SqlValue copy;
    allocation_count.store(0, std::memory_order_relaxed);
    fail_allocations.store(true, std::memory_order_relaxed);
    SqlValueAccess::BorrowStable(destination, owner);
    const auto copied = SqlValueAccess::Copy(copy, destination);
    bool correct = copied.has_value() && SqlValueAccess::IsStaticBorrow(destination) &&
                   SqlValueAccess::IsStaticBorrow(copy) &&
                   destination.owned_capacity_bytes() == capacity &&
                   allocation_count.load(std::memory_order_relaxed) == 0U;
    bool clone_failed = false;
    try {
      const SqlValue clone = copy.Clone();
    } catch (const std::bad_alloc&) {
      clone_failed = true;
    }
    fail_allocations.store(false, std::memory_order_relaxed);
    SqlValue clone = copy.Clone();
    const ByteView original = blob ? *owner.blob_value() : AsBytes(owner.text_value()->bytes());
    const ByteView cloned = blob ? *clone.blob_value() : AsBytes(clone.text_value()->bytes());
    correct =
        correct && clone_failed && original.data() != cloned.data() && AsStringView(cloned) == text;
    SqlValueAccess::Release(copy);
    SqlValueAccess::Release(destination);
    if (!correct) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool CheckOwnedCopies() {
  using namespace modern_sqlite;
  const std::string initial(32, 'o');
  const std::string text(512, 't');
  const SqlValue source = SqlValue::Text(text);
  SqlValue destination;
  if (!SqlValueAccess::CopyText(destination, Utf8View{initial}).has_value()) {
    return false;
  }
  const std::size_t capacity = destination.owned_capacity_bytes();
  if (capacity == 0U) {
    return false;
  }
  fail_allocations.store(true, std::memory_order_relaxed);
  const auto rejected = SqlValueAccess::Copy(destination, source);
  fail_allocations.store(false, std::memory_order_relaxed);
  if (rejected.has_value() || rejected.error().code() != ErrorCode::OutOfMemory ||
      destination.text_value()->bytes() != initial ||
      destination.owned_capacity_bytes() != capacity || source.text_value()->bytes() != text) {
    return false;
  }
  if (!SqlValueAccess::Copy(destination, source).has_value()) {
    return false;
  }
  allocation_count.store(0, std::memory_order_relaxed);
  fail_allocations.store(true, std::memory_order_relaxed);
  const auto reused = SqlValueAccess::Copy(destination, source);
  const auto self = SqlValueAccess::Copy(destination, destination);
  fail_allocations.store(false, std::memory_order_relaxed);
  return reused.has_value() && self.has_value() &&
         allocation_count.load(std::memory_order_relaxed) == 0U &&
         destination.text_value()->data() != source.text_value()->data() &&
         destination.text_value()->bytes() == text;
}

[[nodiscard]] bool CheckColumnReadStorage() {
  using namespace modern_sqlite;
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  bool correct = false;
  {
    SqlValue value;
    fail_allocations.store(true, std::memory_order_relaxed);
    const auto cold = SqlValueAccess::PrepareBytes(value, ByteCount{512});
    fail_allocations.store(false, std::memory_order_relaxed);
    if (cold.has_value() || cold.error().code() != ErrorCode::OutOfMemory ||
        value.type() != SqlValueType::Null || value.owned_capacity_bytes() != 0U) {
      return false;
    }
    auto initial = SqlValueAccess::PrepareBytes(value, ByteCount{16});
    if (!initial.has_value()) {
      return false;
    }
    std::ranges::fill(*initial, std::byte{0x61});
    SqlValueAccess::CommitBytes(value, ByteCount{16}, SqlValueType::Text);
    const auto* address = initial->data();
    const auto capacity = value.owned_capacity_bytes();
    const auto owned_live = live_allocations.load(std::memory_order_relaxed);
    fail_allocations.store(true, std::memory_order_relaxed);
    const auto grown = SqlValueAccess::PrepareBytes(value, ByteCount{512});
    fail_allocations.store(false, std::memory_order_relaxed);
    correct = !grown.has_value() && grown.error().code() == ErrorCode::OutOfMemory &&
              value.type() == SqlValueType::Null && value.owned_capacity_bytes() == capacity &&
              live_allocations.load(std::memory_order_relaxed) == owned_live;
    allocation_count.store(0, std::memory_order_relaxed);
    fail_allocations.store(true, std::memory_order_relaxed);
    auto reused = SqlValueAccess::PrepareBytes(value, ByteCount{4});
    correct = correct && reused.has_value() && reused->data() == address;
    if (reused.has_value()) {
      correct = CopyBytes(*reused, AsBytes("data")).has_value() && correct;
      SqlValueAccess::CommitBytes(value, ByteCount{4}, SqlValueType::Blob);
      correct = correct && AsStringView(*value.blob_value()) == "data" &&
                allocation_count.load(std::memory_order_relaxed) == 0U;
    }
    fail_allocations.store(false, std::memory_order_relaxed);
  }
  return correct && live_before == live_allocations.load(std::memory_order_relaxed);
}

}  // namespace

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* memory) noexcept { Deallocate(memory); }
void operator delete[](void* memory) noexcept { Deallocate(memory); }
void operator delete(void* memory, std::size_t) noexcept { Deallocate(memory); }
void operator delete[](void* memory, std::size_t) noexcept { Deallocate(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { Deallocate(memory, true); }
void operator delete[](void* memory, std::align_val_t) noexcept { Deallocate(memory, true); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  Deallocate(memory, true);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  Deallocate(memory, true);
}

int main() try {
  struct Case {
    const char* name;
    bool (*run)();
  };
  for (const Case test : {Case{"inline factories and moves", CheckInlineFactoriesAndMoves},
                          Case{"membership hash allocations", CheckMembershipHashAllocations},
                          Case{"retained transitions", CheckRetainedTransitions},
                          Case{"strong copy failures", CheckStrongCopyFailures},
                          Case{"aliased grow failure", CheckAliasedGrowFailure},
                          Case{"retained grow failure", CheckRetainedGrowFailure},
                          Case{"static borrow copies", CheckStaticBorrowCopies},
                          Case{"owned copies", CheckOwnedCopies},
                          Case{"column read storage", CheckColumnReadStorage}}) {
    if (!test.run()) {
      std::fprintf(stderr, "SQL value allocation control failed: %s\n", test.name);
      return 1;
    }
  }
  return 0;
} catch (const std::exception& error) {
  fail_allocations.store(false, std::memory_order_relaxed);
  std::fprintf(stderr, "SQL value allocation control escaped: %s\n", error.what());
  return 1;
}
