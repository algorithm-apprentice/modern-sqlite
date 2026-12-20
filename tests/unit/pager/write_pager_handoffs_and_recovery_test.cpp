#include "tests/unit/pager/write_pager_unit_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace write_pager_unit_test_support;

TEST(WritePager, RejectsConsumedAndForeignWritePinHandoffs) {
  WritableEnvironment environment;
  WritableEnvironment foreign_environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  std::unique_ptr<Pager> foreign = OpenWritable(foreign_environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_NE(nullptr, foreign);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(foreign->BeginRead().has_value());
  ASSERT_TRUE(foreign->BeginWrite().has_value());
  {
    auto write = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(write.has_value());
    auto read = pager->ReadPage(std::move(*write));
    ASSERT_TRUE(read.has_value());
    const auto consumed = pager->ReadPage(std::move(*write));
    ASSERT_FALSE(consumed.has_value());
    EXPECT_EQ(ErrorCode::Misuse, consumed.error().code());
    auto wrong_owner = foreign->WritePage(PageNumber{2});
    ASSERT_TRUE(wrong_owner.has_value());
    const std::size_t events = environment.state->trace.size();
    const std::size_t foreign_events = foreign_environment.state->trace.size();
    const auto rejected = pager->ReadPage(std::move(*wrong_owner));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
    EXPECT_EQ(events, environment.state->trace.size());
    EXPECT_EQ(foreign_events, foreign_environment.state->trace.size());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
  ASSERT_TRUE(foreign->Rollback().has_value());
}

TEST(WritePager, RePromotesAHandedOffFrameOnlyAfterItsReadPeerCloses) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto write = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(write.has_value());
    const PageFrame* const frame = &write->frame();
    auto read = pager->ReadPage(std::move(*write));
    ASSERT_TRUE(read.has_value());
    auto peer = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(peer.has_value());
    const auto blocked = pager->WritePage(std::move(*read));
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(ErrorCode::Busy, blocked.error().code());
    auto promoted = pager->WritePage(std::move(*peer));
    ASSERT_TRUE(promoted.has_value());
    EXPECT_EQ(frame, &promoted->frame());
    EXPECT_TRUE(promoted->mutable_bytes().has_value());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsReadPinPromotionWhileAnotherPinExists) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto first = pager->ReadPage(PageNumber{2});
    auto second = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());

    const auto promoted = pager->WritePage(std::move(*first));

    ASSERT_FALSE(promoted.has_value());
    EXPECT_EQ(ErrorCode::Busy, promoted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PromotedReadPinJournalFailureReleasesTheCleanFrame) {
  WritableEnvironment environment;
  const std::shared_ptr<MemoryFileState> journal = environment.PrepareJournalFile();
  journal->failing_write_attempt = 2;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  const PageFrame* frame = nullptr;
  std::size_t reads = 0;
  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    frame = &read->frame();
    reads = environment.main->read_count;

    const auto promoted = pager->WritePage(std::move(*read));

    ASSERT_FALSE(promoted.has_value());
    EXPECT_EQ(ErrorCode::Io, promoted.error().code());
  }
  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(frame, &read->frame());
    EXPECT_FALSE(read->frame().dirty());
    EXPECT_EQ(std::byte{2}, read->frame().bytes()[100]);
    EXPECT_EQ(reads, environment.main->read_count);
  }
  EXPECT_EQ(ErrorCode::Io, pager->write_failure_code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(WritePager, RejectsAConsumedReadPinWithoutDereferencingIt) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  auto read = pager->ReadPage(PageNumber{2});
  ASSERT_TRUE(read.has_value());
  {
    const auto promoted = pager->WritePage(std::move(*read));
    ASSERT_TRUE(promoted.has_value());
  }

  const auto repeated = pager->WritePage(std::move(*read));

  ASSERT_FALSE(repeated.has_value());
  EXPECT_EQ(ErrorCode::Misuse, repeated.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsForeignPermutationPinsBeforeOpeningTheJournal) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  WritableEnvironment foreign_environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  std::unique_ptr<Pager> foreign_pager = OpenWritable(foreign_environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_NE(nullptr, foreign_pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(foreign_pager->BeginRead().has_value());
  ASSERT_TRUE(foreign_pager->BeginWrite().has_value());

  {
    auto second = foreign_pager->WritePage(PageNumber{2});
    auto third = foreign_pager->WritePage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    std::array<PageNumberRekey, 2> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{2}},
    };

    const auto permuted = pager->PermutePageNumbers(rekeys);

    ASSERT_FALSE(permuted.has_value());
    EXPECT_EQ(ErrorCode::Misuse, permuted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
    EXPECT_EQ(PageNumber{3}, third->frame().page_number());
    EXPECT_FALSE(environment.JournalPresent());
  }
  ASSERT_TRUE(foreign_pager->Rollback().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsInvalidPermutationWithoutChangingPageNumbers) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    std::array<PageNumberRekey, 2> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{3}},
    };

    const auto permuted = pager->PermutePageNumbers(rekeys);

    ASSERT_FALSE(permuted.has_value());
    EXPECT_EQ(ErrorCode::Misuse, permuted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
    EXPECT_EQ(PageNumber{3}, third->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsASinglePageMoveThatIsNotAPermutation) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(second.has_value());
    std::array<PageNumberRekey, 1> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
    };

    const auto permuted = pager->PermutePageNumbers(rekeys);

    ASSERT_FALSE(permuted.has_value());
    EXPECT_EQ(ErrorCode::Misuse, permuted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PermutesCapturedDirtyPageNumbersAndSavepointRestoresThem) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    second->mutable_bytes().value()[100] = std::byte{0x22};
    third->mutable_bytes().value()[100] = std::byte{0x33};
    std::array<PageNumberRekey, 2> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{2}},
    };

    ASSERT_TRUE(pager->PermutePageNumbers(rekeys).has_value());
    EXPECT_EQ(PageNumber{3}, second->frame().page_number());
    EXPECT_EQ(PageNumber{2}, third->frame().page_number());
    EXPECT_EQ(std::byte{0x22}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x33}, third->frame().bytes()[100]);
  }

  {
    auto second = pager->ReadPage(PageNumber{2});
    auto third = pager->ReadPage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(std::byte{0x33}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x22}, third->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  {
    auto second = pager->ReadPage(PageNumber{2});
    auto third = pager->ReadPage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(std::byte{2}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{3}, third->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PermutesAThreePageCycleWithoutExposingTheLockingSentinel) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    auto fourth = pager->WritePage(PageNumber{4});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    ASSERT_TRUE(fourth.has_value());
    second->mutable_bytes().value()[100] = std::byte{0x22};
    third->mutable_bytes().value()[100] = std::byte{0x33};
    fourth->mutable_bytes().value()[100] = std::byte{0x44};
    std::array<PageNumberRekey, 3> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{4}},
        PageNumberRekey{.pin = &*fourth, .final_page = PageNumber{2}},
    };

    ASSERT_TRUE(pager->PermutePageNumbers(rekeys).has_value());
    EXPECT_EQ(PageNumber{3}, second->frame().page_number());
    EXPECT_EQ(PageNumber{4}, third->frame().page_number());
    EXPECT_EQ(PageNumber{2}, fourth->frame().page_number());
  }
  {
    auto second = pager->ReadPage(PageNumber{2});
    auto third = pager->ReadPage(PageNumber{3});
    auto fourth = pager->ReadPage(PageNumber{4});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    ASSERT_TRUE(fourth.has_value());
    EXPECT_EQ(std::byte{0x44}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x22}, third->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x33}, fourth->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, ContentHistorySurvivesSavepointRollbackAndClearsWithOuterRollback) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->MarkPageContentRequired(PageNumber{2}).has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(pager->MarkPageContentRequired(PageNumber{1}).has_value());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_TRUE(pager->PageContentRequired(PageNumber{1}));
  EXPECT_TRUE(pager->PageContentRequired(PageNumber{2}));
  ASSERT_TRUE(pager->Rollback().has_value());

  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_FALSE(pager->PageContentRequired(PageNumber{1}));
  EXPECT_FALSE(pager->PageContentRequired(PageNumber{2}));
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, JournalSyncFailurePermitsOnlyRollbackAndDoesNotWriteTheDatabase) {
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
  environment.JournalFile()->sync_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  const auto write = pager->WritePage(PageNumber{1});
  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(ErrorCode::Io, write.error().code());
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, DatabaseSyncFailureRollsBackEveryWrittenPage) {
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
  environment.main->sync_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  ASSERT_NE(original, environment.main->bytes);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, CommitJournalDeletionFailureEntersPersistentError) {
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
  environment.state->failing_delete = std::string{kCanonicalPath} + "-journal";
  environment.state->delete_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  EXPECT_EQ(PagerState::Error, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
  const auto rollback = pager->Rollback();
  ASSERT_FALSE(rollback.has_value());
  EXPECT_EQ(ErrorCode::Io, rollback.error().code());
}

TEST(WritePager, RollbackJournalDeletionFailureEntersPersistentError) {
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
  environment.state->failing_delete = std::string{kCanonicalPath} + "-journal";
  environment.state->delete_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::Io, rolled_back.error().code());
  EXPECT_EQ(PagerState::Error, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
}

TEST(WritePager, PostCommitTruncateFailureRetriesOnlyCleanup) {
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
  ASSERT_TRUE(pager->TruncateImage(2).has_value());
  environment.main->truncate_failures_remaining = 1;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Io, first.error().code());
  EXPECT_EQ(PagerState::WriterFinished, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  const std::size_t writes = environment.main->write_count;
  const std::size_t syncs = environment.main->sync_count;
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(writes, environment.main->write_count);
  EXPECT_EQ(syncs, environment.main->sync_count);
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
}

TEST(WritePager, HotRecoveryContentionReleasesSharedLockBeforeRetry) {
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
  }
  environment.main->failing_lock = DatabaseLock::Exclusive;
  environment.main->lock_failures_remaining = 1;
  std::unique_ptr<Pager> recovered = OpenWritable(environment);
  ASSERT_NE(nullptr, recovered);

  const auto first = recovered->BeginRead();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Busy, first.error().code());
  EXPECT_EQ(DatabaseLock::None, environment.main->lock);
  EXPECT_EQ(PagerState::Open, recovered->state());
  ASSERT_TRUE(recovered->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, RepeatedLargeSectorWritesDoNotReloadProtectedNeighbors) {
  WritableEnvironment environment{MakeDatabaseImage(8)};
  environment.main->properties.sector_size = ByteCount{4096};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x33};
  }
  const std::size_t reads_after_capture = environment.main->read_count;

  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[101] = std::byte{0x44};
  }

  EXPECT_EQ(reads_after_capture, environment.main->read_count);
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, LargeSectorRescanAcceptsExistingWritablePeerPins) {
  WritableEnvironment environment{MakeDatabaseImage(8)};
  environment.main->properties.sector_size = ByteCount{4096};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 8);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    auto fourth = pager->WritePage(PageNumber{4});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    ASSERT_TRUE(fourth.has_value());
    second->mutable_bytes().value()[100] = std::byte{0x22};
    third->mutable_bytes().value()[100] = std::byte{0x33};
    fourth->mutable_bytes().value()[100] = std::byte{0x44};
    const std::array<PageNumberRekey, 3> cycle{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{4}},
        PageNumberRekey{.pin = &*fourth, .final_page = PageNumber{2}},
    };

    ASSERT_TRUE(pager->PermutePageNumbers(cycle).has_value());

    EXPECT_EQ(PageNumber{3}, second->frame().page_number());
    EXPECT_EQ(PageNumber{4}, third->frame().page_number());
    EXPECT_EQ(PageNumber{2}, fourth->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, LargeSectorCaptureDirtiesEveryProtectedPeer) {
  WritableEnvironment environment{MakeDatabaseImage(8)};
  environment.main->properties.sector_size = ByteCount{4096};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 8);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(8U, environment.main->write_count);
  EXPECT_EQ(2U, environment.JournalFile()->sync_count);
}

TEST(WritePager, CommitsLogicalGrowthWhenPageOneMatchesTheNewImageSize) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 3);
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(3U, pager->page_count());
  EXPECT_EQ(kPageSize * 3U, environment.main->bytes.size());
  EXPECT_EQ(3U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 28, 4}));
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize * 2U + 100U]);
  ASSERT_TRUE(pager->EndRead().has_value());
  ASSERT_TRUE(pager->BeginRead().has_value());
  auto appended = pager->ReadPage(PageNumber{3});
  ASSERT_TRUE(appended.has_value());
  EXPECT_EQ(std::byte{0x7f}, appended->frame().bytes()[100]);
}

TEST(WritePager, GrowsASkippedTailWithOneZeroPageWriteBeforeDatabaseSync) {
  WritableEnvironment environment;

  ASSERT_TRUE(CommitGrowth(environment, true));

  ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
  EXPECT_EQ(2U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(1U, environment.main->sync_count);
  EXPECT_TRUE(std::ranges::all_of(ByteView{environment.main->bytes}.subspan(2U * kPageSize),
                                  [](std::byte value) { return value == std::byte{0}; }));
  const auto synced =
      std::ranges::find(environment.state->trace, "sync:" + std::string{kCanonicalPath});
  ASSERT_NE(environment.state->trace.end(), synced);
  EXPECT_EQ(2, std::count(environment.state->trace.begin(), synced,
                          "write:" + std::string{kCanonicalPath}));
}

TEST(WritePager, DoesNotExtendAPartialFinalPageByLessThanOneFullPage) {
  WritableEnvironment environment;
  environment.main->bytes.push_back(std::byte{0x39});

  ASSERT_TRUE(CommitGrowth(environment, true));

  ASSERT_EQ(2U * kPageSize + 1U, environment.main->bytes.size());
  EXPECT_EQ(std::byte{0x39}, environment.main->bytes.back());
  EXPECT_EQ(1U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(1U, environment.main->sync_count);
}

TEST(WritePager, RecoversTheOriginalImageAfterAPartialZeroTailWriteFailure) {
  WritableEnvironment environment;
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 4);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*appended).has_value());
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    Store32(header->mutable_bytes().value(), 28, 3U);
  }
  environment.main->failing_write_attempt = environment.main->write_attempt_count + 2U;
  environment.main->partial_write_before_failure = true;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Io, committed.error().code());
  EXPECT_TRUE(environment.JournalPresent());
  ASSERT_EQ(2U * kPageSize + kPageSize / 2U, environment.main->bytes.size());
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(1U, environment.main->truncate_count);
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, DoesNotPhysicallyExtendTheLockingPageAtCommit) {
  test::WritePagerFixedVfs vfs;
  constexpr std::uint32_t kLockingPage = 0x40000000U / kPageSize + 1U;
  vfs.SetReportedPageCount(kLockingPage - 1U);
  const std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 4);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    ASSERT_EQ(PageNumber{kLockingPage + 1U}, appended->frame().page_number());
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    Store32(header->mutable_bytes().value(), 28, kLockingPage);
  }
  ASSERT_TRUE(pager->TruncateImage(kLockingPage).has_value());

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(1U, vfs.total_database_writes());
  EXPECT_EQ(kLockingPage, pager->page_count());
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, SpilledGrowthRollbackRestoresTheOriginalPhysicalImage) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(kPageSize * 3U, environment.main->bytes.size());

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(2U, pager->page_count());
}

TEST(WritePager, ActualRollbackShrinkConsumesFailureAndLeavesTheJournalRecoverable) {
  WritableEnvironment environment;
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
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
  environment.main->truncate_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::Io, rolled_back.error().code());
  EXPECT_EQ(0, environment.main->truncate_failures_remaining);
  EXPECT_EQ(PagerState::Error, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
  pager.reset();
  pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, TerminalShrinkRollbackRestoresTheOriginalImage) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  const std::vector<std::byte> original = environment.main->bytes;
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
  ASSERT_TRUE(pager->TruncateImage(2).has_value());

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(3U, pager->page_count());
  auto tail = pager->ReadPage(PageNumber{3});
  ASSERT_TRUE(tail.has_value());
  EXPECT_EQ(std::byte{3}, tail->frame().bytes()[100]);
}

TEST(WritePager, FinalImageRejectsEveryOperationExceptCommitOrFullRollback) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  ASSERT_TRUE(pager->TruncateImage(2).has_value());

  const auto write = pager->WritePage(PageNumber{1});
  const auto allocate = pager->AllocatePage();
  const auto create = pager->CreateSavepoint();
  const auto release = pager->ReleaseSavepoint(*savepoint);
  const auto savepoint_rollback = pager->RollbackToSavepoint(*savepoint);
  const auto truncate = pager->TruncateImage(1);

  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(ErrorCode::Misuse, write.error().code());
  ASSERT_FALSE(allocate.has_value());
  EXPECT_EQ(ErrorCode::Misuse, allocate.error().code());
  ASSERT_FALSE(create.has_value());
  EXPECT_EQ(ErrorCode::Misuse, create.error().code());
  ASSERT_FALSE(release.has_value());
  EXPECT_EQ(ErrorCode::Misuse, release.error().code());
  ASSERT_FALSE(savepoint_rollback.has_value());
  EXPECT_EQ(ErrorCode::Misuse, savepoint_rollback.error().code());
  ASSERT_FALSE(truncate.has_value());
  EXPECT_EQ(ErrorCode::Misuse, truncate.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, LivePinsBlockCommitRollbackAndSavepointRollback) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  std::optional<WritePagePin> writable;
  {
    auto acquired = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(acquired.has_value());
    writable.emplace(std::move(*acquired));
  }

  const auto commit = pager->Commit();
  const auto rollback = pager->Rollback();
  const auto savepoint_rollback = pager->RollbackToSavepoint(*savepoint);

  ASSERT_FALSE(commit.has_value());
  EXPECT_EQ(ErrorCode::Busy, commit.error().code());
  ASSERT_FALSE(rollback.has_value());
  EXPECT_EQ(ErrorCode::Busy, rollback.error().code());
  ASSERT_FALSE(savepoint_rollback.has_value());
  EXPECT_EQ(ErrorCode::Busy, savepoint_rollback.error().code());
  writable.reset();
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SavepointCreationAllowsReadPinsButRejectsWritePins) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto read = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(read.has_value());
    ASSERT_TRUE(pager->CreateSavepoint().has_value());
  }
  std::optional<WritePagePin> write;
  {
    auto acquired = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(acquired.has_value());
    write.emplace(std::move(*acquired));
  }

  const auto blocked = pager->CreateSavepoint();

  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::Busy, blocked.error().code());
  write.reset();
  ASSERT_TRUE(pager->CreateSavepoint().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, NestedSavepointRollbackRestoresEachCapturedGeneration) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  const auto outer = pager->CreateSavepoint();
  ASSERT_TRUE(outer.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x22};
  }
  const auto inner = pager->CreateSavepoint();
  ASSERT_TRUE(inner.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x33};
  }

  ASSERT_TRUE(pager->RollbackToSavepoint(*inner).has_value());
  {
    auto page = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{0x22}, page->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->RollbackToSavepoint(*outer).has_value());
  {
    auto page = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{0x11}, page->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, SavepointRollbackReappliesOneChangeCounterUpdateAfterCommitRetry) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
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
  environment.main->failing_lock = DatabaseLock::Exclusive;
  environment.main->lock_failures_remaining = 1;
  ASSERT_FALSE(pager->Commit().has_value());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
}

TEST(WritePager, RollbackCleanupFailureRetriesOnlyTheLockDowngrade) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->failing_unlock = DatabaseLock::Shared;
  environment.main->unlock_failures_remaining = 1;

  const auto first = pager->Rollback();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Io, first.error().code());
  EXPECT_EQ(PagerState::WriterFinished, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  const std::size_t writes = environment.main->write_count;
  const std::size_t syncs = environment.main->sync_count;
  const auto commit = pager->Commit();
  ASSERT_FALSE(commit.has_value());
  EXPECT_EQ(ErrorCode::Misuse, commit.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(writes, environment.main->write_count);
  EXPECT_EQ(syncs, environment.main->sync_count);
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, CreatesAndCommitsAValidPageOneFromAnEmptyDatabase) {
  WritableEnvironment environment{{}};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(0U, pager->page_count());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page_one = pager->AllocatePage();
    ASSERT_TRUE(page_one.has_value());
    ASSERT_EQ(PageNumber{1}, page_one->frame().page_number());
    const std::vector<std::byte> image = MakeDatabaseImage(1);
    std::ranges::copy(image, page_one->mutable_bytes().value().begin());
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(kPageSize, environment.main->bytes.size());
  EXPECT_EQ(1U, pager->page_count());
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
  ASSERT_TRUE(pager->EndRead().has_value());
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(1U, pager->page_count());
}

TEST(WritePager, ReservedLockContentionLeavesTheReaderRetryable) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  environment.main->failing_lock = DatabaseLock::Reserved;
  environment.main->lock_failures_remaining = 1;

  const auto first = pager->BeginWrite();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::Busy, first.error().code());
  EXPECT_EQ(PagerState::Reader, pager->state());
  EXPECT_EQ(DatabaseLock::Shared, environment.main->lock);
  EXPECT_FALSE(environment.JournalPresent());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SavepointOnlyCommitFinalizesWithoutDatabaseIo) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->CreateSavepoint().has_value());
  ASSERT_TRUE(environment.JournalPresent());

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(PagerState::Reader, pager->state());
}

TEST(WritePager, GrowthCommitMismatchSealsTheGenerationUntilRollback) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
  }

  const auto invalid = pager->Commit();

  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid.error().code());
  EXPECT_EQ(0U, environment.main->write_count);
  const auto header = pager->WritePage(PageNumber{1});
  ASSERT_FALSE(header.has_value());
  EXPECT_EQ(ErrorCode::Misuse, header.error().code());
  const auto retried = pager->Commit();
  ASSERT_FALSE(retried.has_value());
  EXPECT_EQ(ErrorCode::Misuse, retried.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
}

TEST(WritePager, CommitRejectsPageSizeChangesOutsideTheActiveGeometry) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    header->mutable_bytes().value()[16] = std::byte{0x04};
    header->mutable_bytes().value()[17] = std::byte{0x00};
  }

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Misuse, committed.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
}

TEST(WritePager, SavepointRollbackRejectsAnIncompatibleRestoredPageSize) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    header->mutable_bytes().value()[16] = std::byte{0x04};
    header->mutable_bytes().value()[17] = std::byte{0x00};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    header->mutable_bytes().value()[68] = std::byte{0x7f};
  }

  const auto restored = pager->RollbackToSavepoint(*savepoint);

  ASSERT_FALSE(restored.has_value());
  EXPECT_EQ(ErrorCode::Misuse, restored.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
}

TEST(WritePager, TruncateImageRejectsMissingOrMismatchedPageOneAndZeroSize) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  const auto clean_header = pager->TruncateImage(2);
  ASSERT_FALSE(clean_header.has_value());
  EXPECT_EQ(ErrorCode::Misuse, clean_header.error().code());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 1);
  }
  const auto mismatch = pager->TruncateImage(2);
  ASSERT_FALSE(mismatch.has_value());
  EXPECT_EQ(ErrorCode::Misuse, mismatch.error().code());
  const auto zero = pager->TruncateImage(0);
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(ErrorCode::Misuse, zero.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PosixVfsCommitsAndRecoversAHotJournal) {
  const TemporaryDirectory directory;
  ASSERT_TRUE(directory.valid());
  const std::filesystem::path database_path = directory.DatabasePath();
  std::filesystem::path journal_path = database_path;
  journal_path += "-journal";
  const std::string vfs_path = directory.Utf8DatabasePath();
  const std::vector<std::byte> original = MakeDatabaseImage();
  ASSERT_TRUE(WriteBytes(database_path, original));

  NativeVfs vfs;
  {
    auto opened = Pager::OpenWritable(vfs, vfs_path,
                                      WritablePagerOptions{
                                          .pager =
                                              PagerOptions{
                                                  .empty_database_page_size = ByteCount{kPageSize},
                                                  .cache_capacity_pages = 4,
                                              },
                                          .journal =
                                              RollbackJournalOptions{
                                                  .legacy_page_size = ByteCount{kPageSize},
                                              },
                                      });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> pager = std::move(*opened);
    ASSERT_TRUE(pager->BeginRead().has_value());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    {
      auto page = pager->WritePage(PageNumber{2});
      ASSERT_TRUE(page.has_value());
      page->mutable_bytes().value()[100] = std::byte{0x44};
    }
    ASSERT_TRUE(pager->Commit().has_value());
    ASSERT_TRUE(pager->EndRead().has_value());
  }
  EXPECT_FALSE(std::filesystem::exists(journal_path));
  {
    auto opened = Pager::Open(vfs, vfs_path,
                              PagerOptions{
                                  .empty_database_page_size = ByteCount{kPageSize},
                                  .cache_capacity_pages = 4,
                              });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> pager = std::move(*opened);
    ASSERT_TRUE(pager->BeginRead().has_value());
    auto page = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{0x44}, page->frame().bytes()[100]);
  }

  ASSERT_TRUE(WriteBytes(database_path, original));
  {
    auto opened = Pager::OpenWritable(vfs, vfs_path,
                                      WritablePagerOptions{
                                          .pager =
                                              PagerOptions{
                                                  .empty_database_page_size = ByteCount{kPageSize},
                                                  .cache_capacity_pages = 1,
                                              },
                                          .journal =
                                              RollbackJournalOptions{
                                                  .legacy_page_size = ByteCount{kPageSize},
                                              },
                                      });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> crashed = std::move(*opened);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto page = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(page.has_value());
      page->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto page = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(page.has_value());
    }
    {
      const auto trigger = crashed->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_TRUE(std::filesystem::exists(journal_path));
  }
  {
    auto opened = Pager::OpenWritable(vfs, vfs_path,
                                      WritablePagerOptions{
                                          .pager =
                                              PagerOptions{
                                                  .empty_database_page_size = ByteCount{kPageSize},
                                                  .cache_capacity_pages = 4,
                                              },
                                          .journal =
                                              RollbackJournalOptions{
                                                  .legacy_page_size = ByteCount{kPageSize},
                                              },
                                      });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> recovered = std::move(*opened);
    ASSERT_TRUE(recovered->BeginRead().has_value());
    auto page = recovered->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{2}, page->frame().bytes()[100]);
  }
  EXPECT_FALSE(std::filesystem::exists(journal_path));
}

TEST(WritePager, PosixVfsHonorsSuperJournalExistenceDuringColdRecovery) {
  for (const std::optional<std::size_t> master_size :
       std::array<std::optional<std::size_t>, 3>{std::nullopt, 0U, 1U}) {
    SCOPED_TRACE(master_size.has_value() ? std::to_string(*master_size) : "missing");
    const TemporaryDirectory directory;
    ASSERT_TRUE(directory.valid());
    const std::filesystem::path native_database_path = directory.DatabasePath();
    std::filesystem::path native_journal_path = native_database_path;
    native_journal_path += "-journal";
    std::filesystem::path native_master_path = native_database_path;
    native_master_path += "-mj000000900";
    const std::string database_path = directory.Utf8DatabasePath();
    const std::string journal_path = database_path + "-journal";
    const std::string master_path = database_path + "-mj000000900";
    const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage());
    ASSERT_TRUE(WriteBytes(native_database_path, original.view()));
    NativeVfs vfs;
    const WritablePagerOptions options{
        .pager =
            PagerOptions{
                .empty_database_page_size = ByteCount{kPageSize},
                .cache_capacity_pages = 1,
            },
        .journal =
            RollbackJournalOptions{
                .legacy_page_size = ByteCount{kPageSize},
            },
    };
    {
      auto crashed = Pager::OpenWritable(vfs, database_path, options);
      ASSERT_TRUE(crashed.has_value());
      ASSERT_TRUE((*crashed)->BeginRead().has_value());
      ASSERT_TRUE((*crashed)->BeginWrite().has_value());
      {
        auto page = (*crashed)->WritePage(PageNumber{2});
        ASSERT_TRUE(page.has_value());
        page->mutable_bytes().value()[100] = std::byte{0x7f};
      }
      {
        const auto header = (*crashed)->WritePage(PageNumber{1});
        ASSERT_TRUE(header.has_value());
      }
      {
        const auto trigger = (*crashed)->ReadPage(PageNumber{1});
        ASSERT_TRUE(trigger.has_value());
      }
    }
    ByteBuffer before_recovery{original.size()};
    {
      auto database = vfs.Open(database_path, FileOpenOptions{});
      ASSERT_TRUE(database.has_value());
      const auto read = database->file->ReadAt(before_recovery.mutable_view(), FileOffset{0});
      ASSERT_TRUE(read.has_value());
      ASSERT_TRUE(read->complete());
      ASSERT_EQ(std::byte{0x7f}, before_recovery.view()[kPageSize + 100U]);
    }
    {
      auto journal = vfs.Open(journal_path, FileOpenOptions{
                                                .kind = FileKind::MainJournal,
                                                .access = FileAccessMode::ReadWrite,
                                            });
      ASSERT_TRUE(journal.has_value());
      const auto size = journal->file->Size();
      ASSERT_TRUE(size.has_value());
      const ByteView name = AsBytes(master_path);
      ByteBuffer trailer{ByteCount{4U + name.size() + 16U}};
      Store32(trailer.mutable_view(), 0, static_cast<std::uint32_t>(0x40000000U / kPageSize + 1U));
      ASSERT_TRUE(CopyBytes(trailer.mutable_view().subspan(4), name).has_value());
      const std::size_t tail = 4U + name.size();
      Store32(trailer.mutable_view(), tail, static_cast<std::uint32_t>(name.size()));
      std::uint32_t checksum = 0;
      for (const std::byte value : name) {
        const auto signed_value = std::bit_cast<std::int8_t>(std::to_integer<std::uint8_t>(value));
        checksum += static_cast<std::uint32_t>(static_cast<std::int32_t>(signed_value));
      }
      Store32(trailer.mutable_view(), tail + 4U, checksum);
      ASSERT_TRUE(CopyBytes(trailer.mutable_view().subspan(tail + 8U),
                            AsBytes("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7"))
                      .has_value());
      ASSERT_TRUE(journal->file->WriteAt(trailer.view(), FileOffset{size->value()}).has_value());
      ASSERT_TRUE(journal->file->Sync(SyncOptions{}).has_value());
    }
    if (master_size.has_value()) {
      auto master = vfs.Open(master_path, FileOpenOptions{
                                              .kind = FileKind::SuperJournal,
                                              .access = FileAccessMode::ReadWrite,
                                              .create = true,
                                              .exclusive_create = true,
                                          });
      ASSERT_TRUE(master.has_value());
      if (*master_size != 0U) {
        const std::array<std::byte, 1> content{std::byte{1}};
        ASSERT_TRUE(master->file->WriteAt(content, FileOffset{0}).has_value());
      }
      ASSERT_TRUE(master->file->Sync(SyncOptions{}).has_value());
    }
    const bool rollback = master_size.has_value() && *master_size != 0U;
    {
      auto recovered = Pager::OpenWritable(vfs, database_path, options);
      ASSERT_TRUE(recovered.has_value());
      ASSERT_TRUE((*recovered)->BeginRead().has_value());
      {
        const auto page = (*recovered)->ReadPage(PageNumber{2});
        ASSERT_TRUE(page.has_value());
        EXPECT_EQ(rollback ? std::byte{2} : std::byte{0x7f}, page->frame().bytes()[100]);
      }
      ASSERT_TRUE((*recovered)->EndRead().has_value());
    }
    {
      auto database = vfs.Open(database_path, FileOpenOptions{});
      ASSERT_TRUE(database.has_value());
      ByteBuffer recovered_image{original.size()};
      const auto read = database->file->ReadAt(recovered_image.mutable_view(), FileOffset{0});
      const auto size = database->file->Size();
      ASSERT_TRUE(read.has_value());
      ASSERT_TRUE(read->complete());
      ASSERT_TRUE(size.has_value());
      EXPECT_EQ(original.size().value(), size->value());
      EXPECT_TRUE(std::ranges::equal(rollback ? original.view() : before_recovery.view(),
                                     recovered_image.view()));
    }
    EXPECT_FALSE(std::filesystem::exists(native_journal_path));
    EXPECT_EQ(master_size.has_value(), std::filesystem::exists(native_master_path));
  }
}

TEST(WritePagerCrashGolden, MatchesOnlyTheCompleteAuthenticatedCommittedLogicalImage) {
  const ByteBuffer committed = ByteBuffer::CopyOf(MakeDatabaseImage());
  ByteBuffer oversized{ByteCount{committed.size().value() + kPageSize}};
  std::ranges::fill(oversized.mutable_view(), std::byte{0xa5});
  ASSERT_TRUE(CopyBytes(oversized.mutable_view(), committed.view()).has_value());

  EXPECT_TRUE(test::MatchesCommittedLogicalImage(committed.view(), committed.view()));
  EXPECT_TRUE(test::MatchesCommittedLogicalImage(oversized.view(), committed.view()));
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(oversized.view(), oversized.view()));
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(
      committed.view().first(committed.size().value() - 1U), committed.view()));
  oversized.mutable_view()[100] ^= std::byte{1};
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(oversized.view(), committed.view()));
}

TEST(WritePagerCrashGolden, RejectsUnauthenticatedOrInconsistentCommittedSize) {
  const ByteBuffer committed = ByteBuffer::CopyOf(MakeDatabaseImage());
  ByteBuffer invalid = committed.Clone();
  Store32(invalid.mutable_view(), 92, 8U);
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  Store32(invalid.mutable_view(), 92, 7U);
  Store32(invalid.mutable_view(), 28, 3U);
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  Store32(invalid.mutable_view(), 28, 0U);
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  Store32(invalid.mutable_view(), 28, 2U);
  invalid.mutable_view()[0] = std::byte{0};
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  EXPECT_FALSE(test::MatchesCommittedLogicalImage({}, {}));
}

TEST(WritePager, EveryOnePageCommitCrashCutRecoversTheOldOrCommittedImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitOnePageChange(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage();
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitOnePageChange(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(environment.main->bytes == original || environment.main->bytes == committed);
    if (environment.JournalPresent()) {
      const std::vector<std::byte>& journal = environment.JournalFile()->bytes;
      ASSERT_FALSE(journal.empty());
      EXPECT_EQ(std::byte{0}, journal.front());
    }
  }
}

TEST(WritePager, EverySpilledCommitCrashCutRecoversTheOldOrCommittedImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitSpilledChange(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage();
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitSpilledChange(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(environment.main->bytes == original || environment.main->bytes == committed);
  }
}

TEST(WritePager, EveryMultiCohortCommitCrashCutRecoversTheOldOrCommittedImage) {
  WritableEnvironment baseline{MakeDatabaseImage(5)};
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitMultipleJournalCohorts(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage(5);
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitMultipleJournalCohorts(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(environment.main->bytes == original || environment.main->bytes == committed);
  }
}

TEST(WritePager, EveryGrowthCommitCrashCutRecoversTheOldOrCommittedImage) {
  for (const bool skip_tail_write : {false, true}) {
    SCOPED_TRACE(skip_tail_write);
    WritableEnvironment baseline;
    baseline.main->writes_are_durable = true;
    ASSERT_TRUE(CommitGrowth(baseline, skip_tail_write));
    const ByteBuffer committed = ByteBuffer::CopyOf(baseline.main->bytes);
    const std::size_t mutation_count = baseline.state->mutation_count;
    ASSERT_GT(mutation_count, 0U);
    const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage());
    for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
      SCOPED_TRACE(cut);
      WritableEnvironment environment;
      environment.main->writes_are_durable = true;
      environment.state->fail_after_mutation = cut;

      static_cast<void>(CommitGrowth(environment, skip_tail_write));

      ASSERT_TRUE(environment.state->mutation_cut_triggered);
      environment.Crash();
      environment.state->mutation_count = 0;
      ASSERT_TRUE(RecoverWritableImage(environment));
      const ByteView recovered{environment.main->bytes};
      EXPECT_TRUE(std::ranges::equal(recovered, original.view()) ||
                  std::ranges::equal(recovered, committed.view()));
    }
  }
}

TEST(WritePager, EverySavepointGrowthCommitCrashCutRecoversTheOldOrCommittedLogicalImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitAfterSavepointGrowth(baseline));
  const ByteBuffer committed = ByteBuffer::CopyOf(baseline.main->bytes);
  ASSERT_EQ(2U * kPageSize, committed.size().value());
  const std::size_t mutations = baseline.state->mutation_count;
  ASSERT_GT(mutations, 0U);
  const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage());
  for (std::size_t cut = 1; cut <= mutations; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitAfterSavepointGrowth(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    const ByteView recovered{environment.main->bytes};
    const bool old_image = std::ranges::equal(recovered, original.view());
    const bool committed_image = test::MatchesCommittedLogicalImage(recovered, committed.view());
    EXPECT_TRUE(old_image || committed_image);
  }
}

TEST(WritePager, EveryShrinkCommitCrashCutRecoversTheOldOrLogicalCommittedImage) {
  WritableEnvironment baseline{MakeDatabaseImage(3)};
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitShrink(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage(3);
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{original};
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitShrink(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    const bool old_image = environment.main->bytes == original;
    const bool committed_image =
        test::MatchesCommittedLogicalImage(ByteView{environment.main->bytes}, ByteView{committed});
    EXPECT_TRUE(old_image || committed_image);
  }
}

TEST(WritePager, EverySpilledRollbackCrashCutRecoversTheOriginalImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(RollbackSpilledChange(baseline));
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage();
  ASSERT_EQ(original, baseline.main->bytes);
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(RollbackSpilledChange(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_EQ(original, environment.main->bytes);
  }
}

TEST(WritePager, EveryMixedCohortRollbackCrashCutRecoversTheOriginalImage) {
  WritableEnvironment baseline{MakeDatabaseImage(5)};
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(RollbackMixedJournalCohorts(baseline));
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);
  const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage(5));

  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(RollbackMixedJournalCohorts(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

TEST(WritePager, EveryMixedSavepointRollbackCrashCutRecoversTheOriginalImage) {
  for (const bool safe_append : {false, true}) {
    SCOPED_TRACE(safe_append);
    WritableEnvironment baseline{MakeDatabaseImage(3)};
    baseline.main->writes_are_durable = true;
    if (safe_append) {
      baseline.main->properties.device_characteristics =
          DeviceCharacteristics{}.With(DeviceCapability::SafeAppend);
    }
    ASSERT_TRUE(RollbackMixedSavepointCohorts(baseline));
    const std::size_t mutation_count = baseline.state->mutation_count;
    ASSERT_GT(mutation_count, 0U);
    const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage(3));
    for (std::size_t cut = 1U; cut <= mutation_count; ++cut) {
      SCOPED_TRACE(cut);
      WritableEnvironment environment{MakeDatabaseImage(3)};
      environment.main->writes_are_durable = true;
      if (safe_append) {
        environment.main->properties.device_characteristics =
            DeviceCharacteristics{}.With(DeviceCapability::SafeAppend);
      }
      environment.state->fail_after_mutation = cut;

      static_cast<void>(RollbackMixedSavepointCohorts(environment));

      ASSERT_TRUE(environment.state->mutation_cut_triggered);
      environment.Crash();
      environment.state->mutation_count = 0;
      ASSERT_TRUE(RecoverWritableImage(environment));
      EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
    }
  }
}

TEST(WritePager, EveryMixedCohortHotRecoverySecondCrashCutRecoversTheOriginalImage) {
  WritableEnvironment baseline{MakeDatabaseImage(5)};
  baseline.main->writes_are_durable = true;
  {
    const std::unique_ptr<Pager> crashed = PrepareMixedJournalCohorts(baseline);
    ASSERT_NE(nullptr, crashed);
    ASSERT_EQ(PagerState::WriterDatabaseModified, crashed->state());
  }
  baseline.Crash();
  baseline.state->mutation_count = 0;
  ASSERT_TRUE(RecoverWritableImage(baseline));
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);
  const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage(5));

  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    environment.main->writes_are_durable = true;
    {
      const std::unique_ptr<Pager> crashed = PrepareMixedJournalCohorts(environment);
      ASSERT_NE(nullptr, crashed);
    }
    environment.Crash();
    environment.state->mutation_count = 0;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(RecoverWritableImage(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}
}  // namespace
}  // namespace modern_sqlite
