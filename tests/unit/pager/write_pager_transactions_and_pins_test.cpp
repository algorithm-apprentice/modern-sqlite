#include "tests/unit/pager/write_pager_unit_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace write_pager_unit_test_support;

TEST(WritePager, OpensReadWriteAndTransitionsThroughAnEmptyWriteTransaction) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_FALSE(environment.state->opens.empty());
  EXPECT_EQ(FileAccessMode::ReadWrite, environment.state->opens.front().second.access);
  EXPECT_TRUE(environment.state->opens.front().second.create);
  EXPECT_TRUE(pager->writable());
  EXPECT_EQ(PagerState::Open, pager->state());

  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_EQ(PagerState::WriterLocked, pager->state());
  ASSERT_EQ(2U, environment.main->locks.size());
  EXPECT_EQ(DatabaseLock::Shared, environment.main->locks[0]);
  EXPECT_EQ(DatabaseLock::Reserved, environment.main->locks[1]);
  EXPECT_FALSE(environment.JournalPresent());

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_TRUE(pager->EndRead().has_value());
}

TEST(EphemeralPager, OpensOnePathlessTransientFileWithoutDurabilityProtocols) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_EQ(1U, environment.state->opens.size());
  EXPECT_EQ("<temporary>", environment.state->opens[0].first);
  EXPECT_EQ((FileOpenOptions{
                .kind = FileKind::TransientDatabase,
                .access = FileAccessMode::ReadWrite,
                .create = true,
                .exclusive_create = true,
                .delete_on_close = true,
            }),
            environment.state->opens[0].second);
  ASSERT_EQ(1U, environment.state->temporary_files.size());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();
  EXPECT_TRUE(temporary->present);
  EXPECT_TRUE(pager->writable());
  EXPECT_TRUE(pager->path().empty());

  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_EQ(nullptr, pager->header());
  EXPECT_EQ(0U, pager->page_count());
  ASSERT_TRUE(pager->EndRead().has_value());
  EXPECT_EQ(PagerState::Open, pager->state());
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_EQ(PagerState::WriterLocked, pager->state());
  EXPECT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto duplicate = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Locked, duplicate.error().code());

  const auto savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(savepoint.has_value());
  EXPECT_EQ(ErrorCode::Misuse, savepoint.error().code());
  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Misuse, committed.error().code());
  const auto rolled_back = pager->Rollback();
  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::Misuse, rolled_back.error().code());

  EXPECT_TRUE(temporary->locks.empty());
  EXPECT_TRUE(temporary->unlocks.empty());
  EXPECT_EQ(0U, temporary->sync_count);
  EXPECT_EQ(0U, temporary->write_count);
  EXPECT_EQ(0U, environment.state->full_path_count);
  EXPECT_TRUE(environment.state->accesses.empty());
  pager.reset();
  EXPECT_FALSE(temporary->present);
}

TEST(EphemeralPager, ValidatesBeforeVfsUseAndPropagatesPathlessOpenFailure) {
  WritableEnvironment environment;
  const auto invalid =
      Pager::OpenEphemeral(environment.vfs, PagerOptions{
                                                .empty_database_page_size = ByteCount{513},
                                                .cache_capacity_pages = 1,
                                            });
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid.error().code());
  EXPECT_TRUE(environment.state->opens.empty());

  environment.state->failing_temporary_open = ErrorCode::Io;
  const auto failed =
      Pager::OpenEphemeral(environment.vfs, PagerOptions{
                                                .empty_database_page_size = ByteCount{kPageSize},
                                                .cache_capacity_pages = 1,
                                            });
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(1U, environment.state->opens.size());
  EXPECT_TRUE(environment.state->temporary_files.empty());
}

TEST(EphemeralPager, MemoryModeRetainsDirtyPagesWithoutVfsAndEnforcesPageLimit) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeralMemory(environment, 2U);
  ASSERT_NE(nullptr, pager);
  EXPECT_TRUE(environment.state->opens.empty());
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto first = pager->AllocatePage();
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(PageNumber{1}, first->frame().page_number());
    auto bytes = first->mutable_bytes();
    ASSERT_TRUE(bytes.has_value());
    (*bytes)[100] = std::byte{0x5a};
  }
  {
    auto second = pager->AllocatePage();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
  }
  const auto exceeded = pager->AllocatePage();
  ASSERT_FALSE(exceeded.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, exceeded.error().code());

  auto first = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(std::byte{0x5a}, first->frame().bytes()[100]);
  std::array<std::byte, 8> direct_output{};
  const auto direct = pager->ReadOverflowDirect(PageNumber{1}, direct_output);
  ASSERT_TRUE(direct.has_value());
  EXPECT_FALSE(*direct);
  EXPECT_TRUE(
      std::ranges::all_of(direct_output, [](std::byte byte) { return byte == std::byte{0}; }));
  EXPECT_TRUE(environment.state->opens.empty());
  EXPECT_TRUE(environment.state->accesses.empty());
}

TEST(EphemeralPager, MemoryModeRejectsInvalidPageGeometryBeforeVfsUse) {
  WritableEnvironment environment;
  const auto invalid_page =
      Pager::OpenEphemeralMemory(environment.vfs, PagerOptions{
                                                      .empty_database_page_size = ByteCount{513},
                                                      .cache_capacity_pages = 2,
                                                  });
  ASSERT_FALSE(invalid_page.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_page.error().code());
  const auto zero_limit = Pager::OpenEphemeralMemory(
      environment.vfs, PagerOptions{
                           .empty_database_page_size = ByteCount{kPageSize},
                           .cache_capacity_pages = 0,
                       });
  ASSERT_FALSE(zero_limit.has_value());
  EXPECT_EQ(ErrorCode::Misuse, zero_limit.error().code());
  const auto oversized_limit = Pager::OpenEphemeralMemory(
      environment.vfs, PagerOptions{
                           .empty_database_page_size = ByteCount{kPageSize},
                           .cache_capacity_pages = std::numeric_limits<std::size_t>::max(),
                       });
  ASSERT_FALSE(oversized_limit.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, oversized_limit.error().code());
  EXPECT_TRUE(environment.state->opens.empty());
}

TEST(EphemeralPager, SpillsDirtyPagesDirectlyAndReadsThemBack) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{1}, page->frame().page_number());
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{2}, page->frame().page_number());
    page->mutable_bytes().value()[100] = std::byte{0x22};
  }
  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{3}, page->frame().page_number());
    page->mutable_bytes().value()[100] = std::byte{0x33};
  }
  EXPECT_GT(temporary->write_count, 0U);
  EXPECT_EQ(0U, temporary->sync_count);
  EXPECT_TRUE(temporary->locks.empty());
  EXPECT_TRUE(temporary->unlocks.empty());
  EXPECT_FALSE(environment.JournalPresent());

  const std::size_t reads_before = temporary->read_count;
  auto first = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(std::byte{0x11}, first->frame().bytes()[100]);
  EXPECT_GT(temporary->read_count, reads_before);
}

TEST(EphemeralPager, PropagatesSpilledPageReadFailureAndRemainsRetryable) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  for (std::uint32_t expected = 1; expected <= 3; ++expected) {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{expected}, page->frame().page_number());
    page->mutable_bytes().value()[100] = static_cast<std::byte>(expected);
  }
  temporary->failing_read_attempt = temporary->read_attempt_count + 1U;

  const auto failed = pager->ReadPage(PageNumber{1});
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_FALSE(pager->write_failure_code().has_value());

  const auto retried = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(retried.has_value());
  EXPECT_EQ(std::byte{1}, retried->frame().bytes()[100]);
}

TEST(EphemeralPager, PromotesAndPermutesPagesWithoutJournalCapture) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment, 4);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  {
    auto allocated = pager->AllocatePage();
    ASSERT_TRUE(allocated.has_value());
    allocated->mutable_bytes().value()[100] = std::byte{0x11};
  }
  auto read = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(read.has_value());
  auto promoted = pager->WritePage(std::move(*read));
  ASSERT_TRUE(promoted.has_value());
  promoted->mutable_bytes().value()[100] = std::byte{0x22};
  auto second = pager->AllocatePage();
  ASSERT_TRUE(second.has_value());
  second->mutable_bytes().value()[100] = std::byte{0x33};

  std::array<PageNumberRekey, 2> rekeys{
      PageNumberRekey{
          .pin = &*promoted,
          .final_page = PageNumber{2},
      },
      PageNumberRekey{
          .pin = &*second,
          .final_page = PageNumber{1},
      },
  };
  ASSERT_TRUE(pager->PermutePageNumbers(rekeys).has_value());
  EXPECT_EQ(PageNumber{2}, promoted->frame().page_number());
  EXPECT_EQ(PageNumber{1}, second->frame().page_number());
  EXPECT_EQ(0U, temporary->write_count);
  EXPECT_EQ(0U, temporary->sync_count);
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(EphemeralPager, PoisonsTheWriteGenerationAfterDirectIoFailure) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x22};
  }
  temporary->failing_write_attempt = temporary->write_attempt_count + 1U;

  const auto failed = pager->AllocatePage();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(ErrorCode::Io, pager->write_failure_code());
  const auto blocked = pager->AllocatePage();
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::Io, blocked.error().code());

  pager.reset();
  EXPECT_FALSE(temporary->present);
}

TEST(WritePager, ClaimsOneWriteCoordinatorPerAdmittedGeneration) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(0U, pager->write_transaction_generation());

  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::uint64_t first_generation = pager->write_transaction_generation();
  EXPECT_GT(first_generation, 0U);
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto duplicate = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Locked, duplicate.error().code());

  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_GT(pager->write_transaction_generation(), first_generation);
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());

  ASSERT_TRUE(pager->Rollback().has_value());
  const std::uint64_t rolled_back_generation = pager->write_transaction_generation();
  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_GT(pager->write_transaction_generation(), rolled_back_generation);
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, FailedCommitKeepsTheWriteCoordinatorClaimLatched) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const std::uint64_t transaction_generation = pager->write_transaction_generation();
  environment.main->failing_read_attempt = environment.main->read_attempt_count + 1U;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Io, first.error().code());
  EXPECT_GT(pager->write_transaction_generation(), transaction_generation);
  const auto reopened = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(reopened.has_value());
  EXPECT_EQ(ErrorCode::Locked, reopened.error().code());
  const auto write = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(ErrorCode::Misuse, write.error().code());
  const auto allocated = pager->AllocatePage();
  ASSERT_FALSE(allocated.has_value());
  EXPECT_EQ(ErrorCode::Misuse, allocated.error().code());
  const auto late_savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(late_savepoint.has_value());
  EXPECT_EQ(ErrorCode::Misuse, late_savepoint.error().code());
  const auto released = pager->ReleaseSavepoint(*savepoint);
  ASSERT_FALSE(released.has_value());
  EXPECT_EQ(ErrorCode::Misuse, released.error().code());
  const auto truncated = pager->TruncateImage(pager->page_count());
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(ErrorCode::Misuse, truncated.error().code());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, BusyExclusiveLockDuringCommitKeepsWriteTransactionUnsealed) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const std::uint64_t transaction_generation = pager->write_transaction_generation();
  environment.main->failing_lock = DatabaseLock::Exclusive;
  environment.main->lock_failures_remaining = 1;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Busy, first.error().code());
  EXPECT_EQ(transaction_generation, pager->write_transaction_generation());
  {
    auto additional = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(additional.has_value());
    additional->mutable_bytes().value()[101] = std::byte{0x55};
  }
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(std::byte{0x55}, environment.main->bytes[kPageSize + 101U]);
}

TEST(WritePager, CoordinatorFailurePoisonsTheGenerationAndRollsBackExactly) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::vector<std::byte> committed = environment.main->bytes;

  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x5a};
  }
  constexpr ErrorCode failure_code = ErrorCode::Busy;
  pager->ReportWriteCoordinatorFailure(failure_code);
  EXPECT_EQ(failure_code, pager->write_failure_code());

  const auto blocked = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(failure_code, blocked.error().code());
  const auto late_savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(late_savepoint.has_value());
  EXPECT_EQ(failure_code, late_savepoint.error().code());
  const auto committed_partial_image = pager->Commit();
  ASSERT_FALSE(committed_partial_image.has_value());
  EXPECT_EQ(failure_code, committed_partial_image.error().code());
  const auto direct_write = pager->WritePage(PageNumber{1});
  ASSERT_FALSE(direct_write.has_value());
  EXPECT_EQ(failure_code, direct_write.error().code());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_FALSE(pager->write_failure_code().has_value());
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(committed, environment.main->bytes);
}

TEST(WritePager, EmptyInitializationRollbackCommitsAsANoOp) {
  WritableEnvironment environment{std::vector<std::byte>{}};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(test::InitializeEmptyBtreeImage(*pager).has_value());
  environment.main->failing_lock = DatabaseLock::Exclusive;
  environment.main->lock_failures_remaining = 1;
  const auto failed_commit = pager->Commit();
  ASSERT_FALSE(failed_commit.has_value());
  EXPECT_EQ(ErrorCode::Busy, failed_commit.error().code());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_EQ(0U, pager->page_count());
  const std::size_t database_writes = environment.main->write_count;
  const std::size_t database_syncs = environment.main->sync_count;
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(database_writes, environment.main->write_count);
  EXPECT_EQ(database_syncs, environment.main->sync_count);
  EXPECT_TRUE(environment.main->bytes.empty());
}

TEST(WritePager, RejectsUnsupportedWriteFormatsBeforeReservedLock) {
  WritableEnvironment environment{
      MakeDatabaseImage(2, DatabaseImageFormat{.write_version = 2, .read_version = 1})};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());

  const auto begun = pager->BeginWrite();

  ASSERT_FALSE(begun.has_value());
  EXPECT_EQ(ErrorCode::Protocol, begun.error().code());
  ASSERT_EQ(1U, environment.main->locks.size());
  EXPECT_EQ(DatabaseLock::Shared, environment.main->locks.front());
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(WritePager, GrantsExclusiveMutableAccessOnlyAfterJournalCapture) {
  WritableEnvironment environment;
  const std::byte original = environment.main->bytes[kPageSize + 100U];
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  std::optional<ReadPagePin> reader;
  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    reader.emplace(std::move(*read));
  }
  const auto busy = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(busy.has_value());
  EXPECT_EQ(ErrorCode::Busy, busy.error().code());
  reader.reset();

  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    EXPECT_TRUE(environment.JournalPresent());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
    const auto aliased_read = pager->ReadPage(PageNumber{2});
    ASSERT_FALSE(aliased_read.has_value());
    EXPECT_EQ(ErrorCode::Busy, aliased_read.error().code());
  }
  EXPECT_EQ(PagerState::WriterCacheModified, pager->state());

  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes[kPageSize + 100U]);
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, CommitsJournalBeforeDatabaseAndDatabaseBeforeJournalDeletion) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  const std::string journal_name = std::string{kCanonicalPath} + "-journal";
  const std::size_t journal_sync = environment.TraceIndex("sync:" + journal_name);
  const std::size_t database_write = environment.TraceIndex("write:" + std::string{kCanonicalPath});
  const std::size_t database_sync = environment.TraceIndex("sync:" + std::string{kCanonicalPath});
  const std::size_t journal_delete = environment.TraceIndex("delete:" + journal_name);
  EXPECT_LT(journal_sync, database_write);
  EXPECT_LT(database_write, database_sync);
  EXPECT_LT(database_sync, journal_delete);
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
}

TEST(WritePager, RollsBackToASavepointWithoutEndingTheWriteTransaction) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_TRUE(pager->in_write_transaction());
  {
    auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{2}, restored->frame().bytes()[100]);
  }
  EXPECT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SpillsUnderPressureAndFullRollbackRestoresTheDatabase) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto writable = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(writable.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }

  EXPECT_EQ(PagerState::WriterDatabaseModified, pager->state());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, SpillsADurableOlderPageWithoutSynchronizingANewerCohort) {
  WritableEnvironment environment{MakeDatabaseImage(5)};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto dirty = [&pager](PageNumber page_number, std::byte marker) {
    auto page = pager->WritePage(page_number);
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = marker;
  };

  dirty(PageNumber{1}, std::byte{0x11});
  dirty(PageNumber{2}, std::byte{0x22});
  dirty(PageNumber{3}, std::byte{0x33});
  dirty(PageNumber{4}, std::byte{0x44});
  const std::size_t syncs_after_first_spill = environment.JournalFile()->sync_count;
  ASSERT_GT(syncs_after_first_spill, 0U);

  dirty(PageNumber{5}, std::byte{0x55});

  EXPECT_EQ(syncs_after_first_spill, environment.JournalFile()->sync_count);
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, FullRollbackDoesNotPublishANewerUnsynchronizedCohort) {
  WritableEnvironment environment{MakeDatabaseImage(5)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(DirtyFivePages(*pager, 0x10U));
  ASSERT_EQ(PagerState::WriterDatabaseModified, pager->state());
  const auto journal = environment.JournalFile();
  const std::uint32_t durable_records =
      LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
          journal->bytes.data() + 8, sizeof(std::uint32_t)});
  ASSERT_GT(durable_records, 0U);
  ASSERT_LT(durable_records, 5U);
  const std::size_t journal_syncs = journal->sync_count;
  const std::size_t database_writes = environment.main->write_count;
  journal->sync_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_TRUE(rolled_back.has_value()) << rolled_back.error().ToString();
  EXPECT_EQ(journal_syncs, journal->sync_count);
  EXPECT_EQ(1, journal->sync_failures_remaining);
  EXPECT_EQ(durable_records, environment.main->write_count - database_writes);
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  EXPECT_EQ(1U, environment.main->sync_count);
  const auto restored = pager->ReadPage(PageNumber{5});
  ASSERT_TRUE(restored.has_value());
  EXPECT_EQ(std::byte{5}, restored->frame().bytes()[100]);
}

TEST(WritePager, SavepointRollbackWritesOnlyItsDurableMainPrefixWithoutPublishingTheTail) {
  for (const bool safe_append : {false, true}) {
    SCOPED_TRACE(safe_append);
    WritableEnvironment environment{MakeDatabaseImage(3)};
    if (safe_append) {
      environment.main->properties.device_characteristics =
          DeviceCharacteristics{}.With(DeviceCapability::SafeAppend);
    }
    const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
    std::optional<JournalSavepointId> savepoint;
    const std::unique_ptr<Pager> pager = PrepareMixedSavepointCohorts(environment, savepoint);
    ASSERT_NE(nullptr, pager);
    ASSERT_TRUE(savepoint.has_value());
    ASSERT_EQ(PagerState::WriterDatabaseModified, pager->state());
    const auto journal = environment.JournalFile();
    ASSERT_NE(nullptr, journal);
    const std::size_t syncs = journal->sync_count;
    ASSERT_GT(syncs, 0U);
    const std::size_t writes = environment.main->write_count;
    journal->sync_failures_remaining = 1;

    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

    EXPECT_EQ(syncs, journal->sync_count);
    EXPECT_EQ(1, journal->sync_failures_remaining);
    EXPECT_EQ(writes + 2U, environment.main->write_count);
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
    {
      const auto restored = pager->ReadPage(PageNumber{3});
      ASSERT_TRUE(restored.has_value());
      EXPECT_EQ(std::byte{3}, restored->frame().bytes()[100]);
      EXPECT_TRUE(restored->frame().dirty());
    }
    const std::size_t repeated_writes = environment.main->write_count;
    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
    EXPECT_EQ(repeated_writes + 2U, environment.main->write_count);
    EXPECT_EQ(syncs, journal->sync_count);
    EXPECT_EQ(1, journal->sync_failures_remaining);
    ASSERT_TRUE(pager->Rollback().has_value());
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

TEST(WritePager, SavepointRollbackKeepsUnsynchronizedStatementImagesOutOfTheDatabase) {
  for (const bool safe_append : {false, true}) {
    SCOPED_TRACE(safe_append);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    if (safe_append) {
      environment.main->properties.device_characteristics =
          DeviceCharacteristics{}.With(DeviceCapability::SafeAppend);
    }
    const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
    const std::unique_ptr<Pager> pager = PrepareMixedJournalCohorts(environment);
    ASSERT_NE(nullptr, pager);
    const auto savepoint = pager->CreateSavepoint();
    ASSERT_TRUE(savepoint.has_value());
    {
      auto page = pager->WritePage(PageNumber{5});
      ASSERT_TRUE(page.has_value());
      page->mutable_bytes().value()[100] = std::byte{0x77};
    }
    const auto journal = environment.JournalFile();
    ASSERT_NE(nullptr, journal);
    const std::size_t syncs = journal->sync_count;
    const std::size_t writes = environment.main->write_count;
    journal->sync_failures_remaining = 1;

    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

    EXPECT_EQ(syncs, journal->sync_count);
    EXPECT_EQ(1, journal->sync_failures_remaining);
    EXPECT_EQ(writes, environment.main->write_count);
    EXPECT_EQ(std::byte{5}, environment.main->bytes[4U * kPageSize + 100U]);
    {
      const auto restored = pager->ReadPage(PageNumber{5});
      ASSERT_TRUE(restored.has_value());
      EXPECT_EQ(std::byte{0x15}, restored->frame().bytes()[100]);
      EXPECT_TRUE(restored->frame().dirty());
    }
    ASSERT_TRUE(pager->Rollback().has_value());
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

TEST(WritePager, DontWriteRevokesAccessAndSkipsTheDatabaseWrite) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
    EXPECT_FALSE(page->writable());
    EXPECT_FALSE(page->mutable_bytes().has_value());
    const std::array<PageNumberRekey, 1> same_page{
        PageNumberRekey{.pin = &*page, .final_page = PageNumber{2}},
    };
    const auto moved = pager->PermutePageNumbers(same_page);
    ASSERT_FALSE(moved.has_value());
    EXPECT_EQ(ErrorCode::Misuse, moved.error().code());
  }

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(1U, environment.main->write_count);
}

TEST(WritePager, DontWriteSpillPublishesWritebackReadinessWithoutRepublishingALaterTail) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{3}}) {
    auto page = pager->WritePage(number);
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  const auto journal = environment.JournalFile();
  ASSERT_NE(nullptr, journal);
  const std::size_t syncs = journal->sync_count;
  ASSERT_GT(syncs, 0U);
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_EQ(PagerState::WriterDatabaseModified, pager->state());
  {
    auto page = pager->WritePage(PageNumber{4});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x77};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }

  EXPECT_EQ(syncs, journal->sync_count);
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(2U, environment.main->write_count);
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, ReauthorizesADontWritePinBeforeLaterMutation) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
    ASSERT_TRUE(pager->WritePage(*page).has_value());
    EXPECT_TRUE(page->writable());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(2U, environment.main->write_count);
}

TEST(WritePager, FullRollbackSkipsEqualSizeTruncationAndRetainsArmedFailure) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{3}}) {
    auto page = pager->WritePage(number);
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(PagerState::WriterDatabaseModified, pager->state());
  ASSERT_EQ(0U, environment.main->write_count);
  environment.main->truncate_failures_remaining = 1;

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(1, environment.main->truncate_failures_remaining);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(2U, environment.main->write_count);
  EXPECT_EQ(1U, environment.main->sync_count);
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, FullRollbackReportsActualSizeFailureBeforeRestoringImages) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{3}}) {
    auto page = pager->WritePage(number);
    ASSERT_TRUE(page.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(PagerState::WriterDatabaseModified, pager->state());
  environment.main->size_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::Io, rolled_back.error().code());
  EXPECT_EQ(PagerState::Error, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
  EXPECT_EQ(0, environment.main->size_failures_remaining);
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, SavepointsDisableDontWrite) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
    EXPECT_TRUE(page->writable());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  ASSERT_TRUE(pager->ReleaseSavepoint(*savepoint).has_value());

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, CacheOnlySavepointRollbackDoesNotConsumePendingJournalSynchronizationFailure) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const std::shared_ptr<MemoryFileState> journal = environment.JournalFile();
  ASSERT_NE(nullptr, journal);
  journal->sync_failures_remaining = 1;
  const std::size_t locks = environment.main->locks.size();

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(0U, journal->sync_count);
  EXPECT_EQ(1, journal->sync_failures_remaining);
  EXPECT_EQ(locks, environment.main->locks.size());
  EXPECT_EQ(PagerState::WriterCacheModified, pager->state());
  {
    const auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{2}, restored->frame().bytes()[100]);
  }
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);

  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  EXPECT_EQ(0, journal->sync_failures_remaining);
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, SavepointRollbackDoesNotPublishAnUnchangedScope) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  EXPECT_EQ(0U, environment.JournalFile()->sync_count);

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(0U, environment.JournalFile()->sync_count);
  {
    const auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{0x7f}, restored->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, AllocatesZeroFilledPagesAndRollbackRemovesThem) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{3}, page->frame().page_number());
    EXPECT_TRUE(std::ranges::all_of(page->frame().bytes(),
                                    [](std::byte value) { return value == std::byte{0}; }));
  }
  EXPECT_EQ(3U, pager->page_count());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(2U, pager->page_count());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
}

TEST(WritePager, MakesTruncationTerminalAndDurableBeforePhysicalCleanup) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  auto retained_result = pager->ReadPage(PageNumber{2});
  ASSERT_TRUE(retained_result.has_value());
  std::optional<ReadPagePin> retained;
  retained.emplace(std::move(*retained_result));
  const auto pinned = pager->TruncateImage(2);
  ASSERT_FALSE(pinned.has_value());
  EXPECT_EQ(ErrorCode::Busy, pinned.error().code());
  retained.reset();

  ASSERT_TRUE(pager->TruncateImage(2).has_value());
  const auto later_write = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(later_write.has_value());
  EXPECT_EQ(ErrorCode::Misuse, later_write.error().code());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
  EXPECT_EQ(2U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 28, 4}));
}

TEST(WritePager, ReopensAndRecoversAHotJournalBeforePublishingTheSnapshot) {
  WritableEnvironment environment;
  {
    std::unique_ptr<Pager> crashed = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, crashed);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto writable = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(writable.has_value());
      writable->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto writable = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(writable.has_value());
    }
    {
      const auto trigger = crashed->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_TRUE(environment.JournalPresent());
    EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  }

  std::unique_ptr<Pager> recovered = OpenWritable(environment);
  ASSERT_NE(nullptr, recovered);
  ASSERT_TRUE(recovered->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
  {
    auto page = recovered->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{2}, page->frame().bytes()[100]);
  }
}

TEST(WritePager, RetainsHotJournalWhenTheRecoveryHeaderReadIsShort) {
  WritableEnvironment environment;
  {
    std::unique_ptr<Pager> crashed = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, crashed);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto writable = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(writable.has_value());
      writable->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto writable = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(writable.has_value());
    }
    ASSERT_TRUE(crashed->ReadPage(PageNumber{1}).has_value());
    ASSERT_TRUE(environment.JournalPresent());
    ASSERT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  }

  const auto journal = environment.JournalFile();
  const std::size_t journal_size = journal->bytes.size();
  journal->short_read = std::pair{FileOffset{0}, ByteCount{4}};
  auto failed = OpenWritable(environment);
  ASSERT_NE(nullptr, failed);
  const auto recovered = failed->BeginRead();

  EXPECT_FALSE(recovered.has_value());
  if (!recovered.has_value()) {
    EXPECT_EQ(ErrorCode::Io, recovered.error().code());
    EXPECT_EQ(10, recovered.error().primary_sqlite_code());
    EXPECT_EQ(10 | (2 << 8), recovered.error().sqlite_code());
  }
  EXPECT_EQ(PagerState::Error, failed->state());
  EXPECT_FALSE(failed->in_read_transaction());
  EXPECT_EQ(nullptr, failed->header());
  EXPECT_TRUE(environment.JournalPresent());
  EXPECT_EQ(journal_size, journal->bytes.size());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  failed.reset();

  auto retry = OpenWritable(environment);
  ASSERT_NE(nullptr, retry);
  ASSERT_TRUE(retry->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, UpdatesTheChangeCounterOnlyOnceAcrossExclusiveLockRetry) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->failing_lock = DatabaseLock::Exclusive;
  environment.main->lock_failures_remaining = 1;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Busy, first.error().code());
  EXPECT_EQ(PagerState::WriterCacheModified, pager->state());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 92, 4}));
}

TEST(WritePager, RollsBackAfterAPartiallyFailedDatabaseWrite) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    std::ranges::fill(writable->mutable_bytes().value(), std::byte{0x7f});
  }
  environment.main->failing_write_attempt = environment.main->write_attempt_count + 1U;
  environment.main->partial_write_before_failure = true;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  ASSERT_NE(original, environment.main->bytes);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, SavepointRollbackRetainsSpilledGrowthUntilCommit) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto trigger = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(kPageSize * 3U, environment.main->bytes.size());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(2U, pager->page_count());
  EXPECT_EQ(kPageSize * 3U, environment.main->bytes.size());
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
  EXPECT_EQ(1U, environment.main->truncate_count);
}

TEST(WritePager, SavepointRollbackRetainsExtentFailureUntilFinalizedCleanup) {
  for (const bool fail_size : {true, false}) {
    SCOPED_TRACE(fail_size);
    WritableEnvironment environment;
    const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, pager);
    ASSERT_TRUE(pager->BeginRead().has_value());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    const auto savepoint = pager->CreateSavepoint();
    ASSERT_TRUE(savepoint.has_value());
    {
      const auto appended = pager->AllocatePage();
      ASSERT_TRUE(appended.has_value());
    }
    {
      const auto header = pager->WritePage(PageNumber{1});
      ASSERT_TRUE(header.has_value());
    }
    {
      const auto trigger = pager->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
    if (fail_size) {
      environment.main->size_failures_remaining = 1;
    } else {
      environment.main->truncate_failures_remaining = 1;
    }

    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

    EXPECT_EQ(2U, pager->page_count());
    EXPECT_EQ(3U * kPageSize, environment.main->bytes.size());
    EXPECT_EQ(0U, environment.main->truncate_count);
    EXPECT_EQ(fail_size ? 1 : 0, environment.main->size_failures_remaining);
    EXPECT_EQ(fail_size ? 0 : 1, environment.main->truncate_failures_remaining);
    const auto committed = pager->Commit();
    ASSERT_FALSE(committed.has_value());
    EXPECT_EQ(ErrorCode::Io, committed.error().code());
    EXPECT_EQ(PagerState::WriterFinished, pager->state());
    EXPECT_FALSE(environment.JournalPresent());
    EXPECT_EQ(3U * kPageSize, environment.main->bytes.size());
    const std::size_t writes = environment.main->write_count;
    const std::size_t syncs = environment.main->sync_count;

    ASSERT_TRUE(pager->Commit().has_value());

    EXPECT_EQ(2U * kPageSize, environment.main->bytes.size());
    EXPECT_EQ(1U, environment.main->truncate_count);
    EXPECT_EQ(writes, environment.main->write_count);
    EXPECT_EQ(syncs, environment.main->sync_count);
    EXPECT_EQ(PagerState::Reader, pager->state());
  }
}

TEST(WritePager, NestedRepeatedSavepointRollbackRetainsTheLargestSpilledExtentUntilCommit) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto outer = pager->CreateSavepoint();
  ASSERT_TRUE(outer.has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
  const auto inner = pager->CreateSavepoint();
  ASSERT_TRUE(inner.has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(4U * kPageSize, environment.main->bytes.size());
  for (unsigned attempt = 0; attempt < 2U; ++attempt) {
    SCOPED_TRACE(attempt);
    ASSERT_TRUE(pager->RollbackToSavepoint(*inner).has_value());
    EXPECT_EQ(3U, pager->page_count());
    EXPECT_EQ(4U * kPageSize, environment.main->bytes.size());
    EXPECT_EQ(0U, environment.main->truncate_count);
  }
  ASSERT_TRUE(pager->RollbackToSavepoint(*outer).has_value());
  EXPECT_EQ(2U, pager->page_count());
  EXPECT_EQ(4U * kPageSize, environment.main->bytes.size());
  EXPECT_EQ(0U, environment.main->truncate_count);

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(2U * kPageSize, environment.main->bytes.size());
  EXPECT_EQ(1U, environment.main->truncate_count);
}

TEST(WritePager, ReturnedToEmptySavepointCleansSpilledBytesDuringNoOpCommit) {
  test::WritePagerFixedVfs vfs{false};
  const std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(test::InitializeEmptyBtreeImage(*pager).has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(2U * test::kWritePagerPageSize, vfs.database_bytes().size());
  const std::size_t writes = vfs.total_database_writes();
  const std::size_t syncs = vfs.total_database_syncs();

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(0U, pager->page_count());
  EXPECT_EQ(2U * test::kWritePagerPageSize, vfs.database_bytes().size());
  EXPECT_EQ(writes, vfs.total_database_writes());
  EXPECT_EQ(syncs, vfs.total_database_syncs());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_TRUE(vfs.database_bytes().empty());
  EXPECT_EQ(writes, vfs.total_database_writes());
  EXPECT_EQ(syncs, vfs.total_database_syncs());
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, WriterFinishedAllowsOnlyTheMatchingCleanupRetry) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->failing_unlock = DatabaseLock::Shared;
  environment.main->unlock_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  EXPECT_EQ(PagerState::WriterFinished, pager->state());
  const auto read = pager->ReadPage(PageNumber{1});
  ASSERT_FALSE(read.has_value());
  EXPECT_EQ(ErrorCode::Misuse, read.error().code());
  const auto rollback = pager->Rollback();
  ASSERT_FALSE(rollback.has_value());
  EXPECT_EQ(ErrorCode::Misuse, rollback.error().code());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, CacheOnlyRollbackPerformsNoDatabaseIo) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(0U, environment.JournalFile()->sync_count);
  const auto restored = pager->ReadPage(PageNumber{2});
  ASSERT_TRUE(restored.has_value());
  EXPECT_EQ(std::byte{2}, restored->frame().bytes()[100]);
}

TEST(WritePager, CacheOnlySavepointRollbackRestoresTheCachedImageWithoutDatabaseIo) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x33};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  {
    auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{0x33}, restored->frame().bytes()[100]);
  }
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SavepointReplayPreservesADirtyCachedImageAfterDatabaseWriteback) {
  for (const bool fail_write : {false, true}) {
    SCOPED_TRACE(fail_write);
    WritableEnvironment environment{MakeDatabaseImage(3)};
    const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, pager);
    ASSERT_TRUE(pager->BeginRead().has_value());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    {
      auto second = pager->WritePage(PageNumber{2});
      ASSERT_TRUE(second.has_value());
      second->mutable_bytes().value()[100] = std::byte{0x22};
    }
    {
      auto third = pager->WritePage(PageNumber{3});
      ASSERT_TRUE(third.has_value());
      third->mutable_bytes().value()[100] = std::byte{0x33};
    }
    {
      const auto trigger = pager->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_EQ(PagerState::WriterDatabaseModified, pager->state());
    const auto savepoint = pager->CreateSavepoint();
    ASSERT_TRUE(savepoint.has_value());
    {
      auto third = pager->WritePage(PageNumber{3});
      ASSERT_TRUE(third.has_value());
      third->mutable_bytes().value()[100] = std::byte{0x77};
    }
    const std::size_t writes = environment.main->write_count;
    if (fail_write) {
      environment.main->failing_write_attempt = environment.main->write_attempt_count + 1U;
    }

    const auto rolled_back = pager->RollbackToSavepoint(*savepoint);

    if (fail_write) {
      ASSERT_FALSE(rolled_back.has_value());
      EXPECT_EQ(ErrorCode::Io, rolled_back.error().code());
      EXPECT_EQ(writes, environment.main->write_count);
      EXPECT_EQ(std::byte{3}, environment.main->bytes[2U * kPageSize + 100U]);
    } else {
      ASSERT_TRUE(rolled_back.has_value());
      EXPECT_EQ(writes + 1U, environment.main->write_count);
      EXPECT_EQ(std::byte{0x33}, environment.main->bytes[2U * kPageSize + 100U]);
    }
    {
      const auto restored = pager->ReadPage(PageNumber{3});
      ASSERT_TRUE(restored.has_value());
      EXPECT_EQ(fail_write ? std::byte{0x77} : std::byte{0x33}, restored->frame().bytes()[100]);
      EXPECT_TRUE(restored->frame().dirty());
    }
    ASSERT_TRUE(pager->Rollback().has_value());
    EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
    EXPECT_EQ(std::byte{3}, environment.main->bytes[2U * kPageSize + 100U]);
  }
}

TEST(WritePager, SavepointReplayPreservesTheWriterLockedStateWhenNothingChanged) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(PagerState::WriterLocked, pager->state());
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, JournalRecordFailureNeverGrantsMutableAccessAndRequiresRollback) {
  WritableEnvironment environment;
  const std::shared_ptr<MemoryFileState> journal = environment.PrepareJournalFile();
  journal->failing_write_attempt = 2;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  const auto first = pager->WritePage(PageNumber{2});

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Io, first.error().code());
  EXPECT_EQ(PagerState::WriterLocked, pager->state());
  EXPECT_EQ(ErrorCode::Io, pager->write_failure_code());
  const auto claimed = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(claimed.has_value());
  EXPECT_EQ(ErrorCode::Io, claimed.error().code());
  const auto second = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(second.has_value());
  EXPECT_EQ(ErrorCode::Io, second.error().code());
  const auto allocated = pager->AllocatePage();
  ASSERT_FALSE(allocated.has_value());
  EXPECT_EQ(ErrorCode::Io, allocated.error().code());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(savepoint.has_value());
  EXPECT_EQ(ErrorCode::Io, savepoint.error().code());
  const auto truncated = pager->TruncateImage(1);
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(ErrorCode::Io, truncated.error().code());
  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(WritePager, PromotesTheSoleReadPinWithoutEvictionOrReread) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 0);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    const PageFrame* const frame = &read->frame();
    const std::size_t reads = environment.main->read_count;

    auto write = pager->WritePage(std::move(*read));

    ASSERT_TRUE(write.has_value());
    EXPECT_EQ(frame, &write->frame());
    EXPECT_EQ(reads, environment.main->read_count);
    write->mutable_bytes().value()[100] = std::byte{0x6a};
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, HandsOffWritePermissionWithoutReleasingOrRereadingTheFrame) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 0);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  constexpr std::size_t kMarkerOffset = 100;
  constexpr std::byte kChangedMarker{0x6a};

  {
    auto write = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(write.has_value());
    const PageFrame* const frame = &write->frame();
    {
      auto bytes = write->mutable_bytes();
      ASSERT_TRUE(bytes.has_value());
      (*bytes)[kMarkerOffset] = kChangedMarker;
    }
    const std::size_t events = environment.state->trace.size();
    const std::size_t pins = pager->cache_pin_count();

    auto read = pager->ReadPage(std::move(*write));

    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(frame, &read->frame());
    EXPECT_TRUE(read->frame().dirty());
    EXPECT_EQ(kChangedMarker, read->frame().bytes()[kMarkerOffset]);
    EXPECT_EQ(events, environment.state->trace.size());
    EXPECT_EQ(pins, pager->cache_pin_count());
    EXPECT_TRUE(read->sole());
    auto peer = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(peer.has_value());
    EXPECT_EQ(frame, &peer->frame());
    EXPECT_FALSE(read->sole());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}
}  // namespace
}  // namespace modern_sqlite
