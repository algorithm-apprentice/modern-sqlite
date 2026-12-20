#include "tests/unit/storage/journal/rollback_journal_unit_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace rollback_journal_test_support;

TEST(RollbackJournalPlayback, SkipsOutOfRangeRecordsBeforeChecksumValidation) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const std::vector<std::byte> valid_page = Page(std::byte{0x37});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> skipped_page = Page(std::byte{0x19});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = skipped_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = valid_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  auto& bytes = vfs.MutableBytes("/database.sqlite-journal");
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + 512, sizeof(std::uint32_t)}, 4U);
  bytes[1028] ^= std::byte{0x01};
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{2}}), target.restored_pages);
  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(valid_page, target.restored_images.front());
}

TEST(RollbackJournalPlayback, TreatsInvalidFirstGeometryAsAnUnusableJournal) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0x78});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  auto& bytes = vfs.MutableBytes("/database.sqlite-journal");
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + 20, sizeof(std::uint32_t)}, 1000U);
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_FALSE(target.prepared_info.has_value());
  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, IgnoresASuperJournalNameBeyondTheVfsPathLimit) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const std::vector<std::byte> page = Page(std::byte{0x89});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  std::string oversized_name = "/";
  oversized_name.append(500, 'a');
  oversized_name += "-mj000000900";
  AppendSuperJournal(vfs.MutableBytes("/database.sqlite-journal"), oversized_name);
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}}), target.restored_pages);
}

TEST(RollbackJournalPlayback, ReadsPinnedSQLite354HotJournals) {
  for (const std::size_t page_size : {512U, 4096U, 65536U}) {
    SCOPED_TRACE(page_size);
    const std::string prefix = "sqlite-3.54.0-rollback-page-" + std::to_string(page_size);
    const std::vector<std::byte> database = ReadFixture(prefix + ".db");
    const std::vector<std::byte> journal_bytes = ReadFixture(prefix + ".journal");
    ASSERT_FALSE(database.empty());
    ASSERT_FALSE(journal_bytes.empty());
    ASSERT_EQ(0U, database.size() % page_size);

    MemoryVfs vfs;
    vfs.PutFile("/database.sqlite-journal", journal_bytes);
    const FileProperties properties = Properties(
        ByteCount{4096}, DeviceCharacteristics{}.With(DeviceCapability::PowersafeOverwrite));
    std::unique_ptr<RollbackJournal> journal =
        CreateJournal(vfs, properties,
                      RollbackJournalOptions{
                          .legacy_page_size = ByteCount{page_size},
                          .delete_directory_sync = DirectorySync::No,
                      });
    ASSERT_NE(nullptr, journal);
    RecordingTarget target;

    ASSERT_TRUE(RecoverHotJournal(*journal, target).has_value());

    EXPECT_EQ(database.size() / page_size, target.resized_page_count);
    ASSERT_FALSE(target.restored_pages.empty());
    ASSERT_EQ(target.restored_pages.size(), target.restored_images.size());
    for (std::size_t index = 0; index < target.restored_pages.size(); ++index) {
      const std::size_t page_number = target.restored_pages[index].value();
      ASSERT_GE(page_number, 1U);
      ASSERT_LE(page_number, database.size() / page_size);
      const ByteView expected =
          ByteView{database}.subspan((page_number - 1U) * page_size, page_size);
      EXPECT_TRUE(std::ranges::equal(expected, target.restored_images[index]));
    }
  }
}

TEST(RollbackJournalLifecycle, UsesConfiguredDeleteDurabilityAndCanBeReused) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .legacy_page_size = ByteCount{512},
                        .delete_directory_sync = DirectorySync::Yes,
                    });
  ASSERT_NE(nullptr, journal);
  {
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0x9a});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
    ASSERT_TRUE(transaction->AuthorizeDatabaseWrite(PageNumber{1}, RollbackImageDurability::Durable)
                    .has_value());
    ASSERT_TRUE(transaction->MarkDatabaseSynced().has_value());
    ASSERT_TRUE(transaction->Commit().has_value());
  }
  const auto deleted = std::ranges::find_if(
      vfs.events, [](const IoEvent& event) { return event.operation == "delete"; });
  ASSERT_NE(vfs.events.end(), deleted);
  EXPECT_EQ(DirectorySync::Yes, deleted->directory_sync);

  std::unique_ptr<JournalTransaction> second = BeginTransaction(*journal);
  ASSERT_NE(nullptr, second);
  RecordingTarget target;
  EXPECT_TRUE(second->Rollback(target).has_value());
}

TEST(RollbackJournalDurability, PublicationFailuresDoNotCreateADurableHotJournal) {
  enum class FailurePoint : std::uint8_t {
    FirstSync,
    PublishWrite,
    SecondSync,
    None,
  };
  for (const FailurePoint failure : {FailurePoint::FirstSync, FailurePoint::PublishWrite,
                                     FailurePoint::SecondSync, FailurePoint::None}) {
    SCOPED_TRACE(static_cast<int>(failure));
    MemoryVfs vfs;
    const FileProperties properties = Properties(ByteCount{512});
    const std::vector<std::byte> page = Page(std::byte{0x5c});
    {
      std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
      ASSERT_NE(nullptr, writer);
      std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
      ASSERT_NE(nullptr, transaction);
      ASSERT_TRUE(transaction
                      ->CapturePage(JournalPageImage{
                          .page_number = PageNumber{1},
                          .bytes = page,
                      })
                      .has_value());
      if (failure == FailurePoint::FirstSync) {
        vfs.FailSync("/database.sqlite-journal", 1);
      } else if (failure == FailurePoint::PublishWrite) {
        vfs.FailPublishWrite("/database.sqlite-journal");
      } else if (failure == FailurePoint::SecondSync) {
        vfs.FailSync("/database.sqlite-journal", 2);
      }

      const auto synced = transaction->SyncJournal();
      if (failure == FailurePoint::None) {
        ASSERT_TRUE(synced.has_value());
        ASSERT_TRUE(
            transaction->AuthorizeDatabaseWrite(PageNumber{1}, RollbackImageDurability::Durable)
                .has_value());
      } else {
        ASSERT_FALSE(synced.has_value());
        EXPECT_EQ(ErrorCode::Io, synced.error().code());
        EXPECT_EQ(JournalTransactionState::Failed, transaction->state());
      }
    }

    vfs.Crash();
    std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, recovery);
    RecordingTarget target;
    ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());
    if (failure == FailurePoint::None) {
      EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}}), target.restored_pages);
      EXPECT_EQ(page, target.restored_images.front());
    } else {
      EXPECT_FALSE(target.prepared_info.has_value());
      EXPECT_TRUE(target.restored_pages.empty());
    }
  }
}

TEST(RollbackJournalFailures, PropagatesPlaybackReadMetadataErrorsWithoutDeleting) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0x6d});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.FailNextSize("/database.sqlite-journal");
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  const auto recovered = RecoverHotJournal(*recovery, target);

  ASSERT_FALSE(recovered.has_value());
  EXPECT_EQ(ErrorCode::Io, recovered.error().code());
  EXPECT_FALSE(target.prepared_info.has_value());
  EXPECT_TRUE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalFailures, RetainsJournalOnShortSizeAdmittedHeaderReads) {
  for (const std::uint64_t offset : {0U, 1536U}) {
    SCOPED_TRACE(offset);
    MemoryVfs vfs;
    const FileProperties properties = Properties(ByteCount{512});
    {
      std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
      ASSERT_NE(nullptr, writer);
      std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
      ASSERT_NE(nullptr, transaction);
      for (const PageNumber page : {PageNumber{1}, PageNumber{2}}) {
        const auto bytes = Page(static_cast<std::byte>(page.value()));
        ASSERT_TRUE(transaction
                        ->CapturePage(JournalPageImage{
                            .page_number = page,
                            .bytes = bytes,
                        })
                        .has_value());
        ASSERT_TRUE(transaction->SyncJournal().has_value());
      }
    }
    const auto journal_bytes = ByteBuffer::CopyOf(vfs.Bytes("/database.sqlite-journal"));
    vfs.ShortReadAt("/database.sqlite-journal", FileOffset{offset}, ByteCount{4});
    auto recovery = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, recovery);
    RecordingTarget target;

    const auto recovered = RecoverHotJournal(*recovery, target);

    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(ErrorCode::Io, recovered.error().code());
    EXPECT_EQ(10, recovered.error().primary_sqlite_code());
    EXPECT_EQ(10 | (2 << 8), recovered.error().sqlite_code());
    EXPECT_FALSE(target.completed_info.has_value());
    EXPECT_EQ(0U, target.sync_count);
    EXPECT_EQ(offset == 0U ? 0U : 1U, target.restored_pages.size());
    EXPECT_TRUE(vfs.HasFile("/database.sqlite-journal"));
    EXPECT_TRUE(std::ranges::equal(journal_bytes.view(), vfs.Bytes("/database.sqlite-journal")));
    recovery.reset();

    auto retry = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, retry);
    RecordingTarget retried;
    ASSERT_TRUE(RecoverHotJournal(*retry, retried).has_value());
    EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), retried.restored_pages);
    EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
  }
}

TEST(RollbackJournalFailures, RetainsJournalOnShortSuperJournalMetadataReads) {
  for (const bool short_name : {false, true}) {
    SCOPED_TRACE(short_name);
    MemoryVfs vfs;
    const FileProperties properties = Properties(ByteCount{512});
    {
      auto writer = CreateJournal(vfs, properties);
      ASSERT_NE(nullptr, writer);
      auto transaction = BeginTransaction(*writer);
      ASSERT_NE(nullptr, transaction);
      const auto bytes = Page(std::byte{0x6d});
      ASSERT_TRUE(transaction
                      ->CapturePage(JournalPageImage{
                          .page_number = PageNumber{1},
                          .bytes = bytes,
                      })
                      .has_value());
      ASSERT_TRUE(transaction->SyncJournal().has_value());
    }
    constexpr std::string_view kSuperJournal = "/database.sqlite-mj000000900";
    AppendSuperJournal(vfs.MutableBytes("/database.sqlite-journal"), kSuperJournal);
    const auto journal_size = vfs.Bytes("/database.sqlite-journal").size();
    const auto offset = journal_size - 16U - (short_name ? kSuperJournal.size() : 0U);
    vfs.ShortReadAt("/database.sqlite-journal", FileOffset{offset}, ByteCount{4});
    auto recovery = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, recovery);
    RecordingTarget target;

    const auto recovered = RecoverHotJournal(*recovery, target);

    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(ErrorCode::Io, recovered.error().code());
    EXPECT_EQ(10, recovered.error().primary_sqlite_code());
    EXPECT_EQ(10 | (2 << 8), recovered.error().sqlite_code());
    EXPECT_FALSE(target.prepared_info.has_value());
    EXPECT_TRUE(target.restored_pages.empty());
    EXPECT_TRUE(vfs.HasFile("/database.sqlite-journal"));
    EXPECT_EQ(journal_size, vfs.Bytes("/database.sqlite-journal").size());
    recovery.reset();

    auto retry = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, retry);
    ASSERT_TRUE(RecoverHotJournal(*retry, target).has_value());
    EXPECT_FALSE(target.prepared_info.has_value());
    EXPECT_TRUE(target.restored_pages.empty());
    EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
  }
}

TEST(RollbackJournalPlayback, StillToleratesShortPageRecordReadsWithinTheReportedSize) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    auto writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    auto transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const auto bytes = Page(std::byte{0x6d});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = bytes,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.ShortReadAt("/database.sqlite-journal", FileOffset{512}, ByteCount{4});
  auto recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_TRUE(target.completed_info.has_value());
  EXPECT_EQ(1U, target.sync_count);
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalFailures, PropagatesSuperJournalAccessErrors) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0x7e});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  AppendSuperJournal(vfs.MutableBytes("/database.sqlite-journal"), "/database.sqlite-mj000000900");
  vfs.access_error = Error::Create(ErrorCode::Io, "injected access failure");
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  const auto recovered = RecoverHotJournal(*recovery, target);

  ASSERT_FALSE(recovered.has_value());
  EXPECT_EQ(ErrorCode::Io, recovered.error().code());
  EXPECT_TRUE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalFailures, DeleteFailureLeavesTheTransactionInPersistentError) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> page = Page(std::byte{0x8f});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  vfs.delete_error = Error::Create(ErrorCode::Io, "injected delete durability failure");
  vfs.unlink_before_delete_error = true;
  RecordingTarget target;

  const auto rolled_back = transaction->Rollback(target);

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::Io, rolled_back.error().code());
  EXPECT_EQ(JournalTransactionState::Error, transaction->state());
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
  const auto retried = transaction->Rollback(target);
  ASSERT_FALSE(retried.has_value());
  EXPECT_EQ(ErrorCode::Io, retried.error().code());
}

TEST(RollbackJournalFailures, BeginRandomnessFailureCanBeRetriedSafely) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, journal);
  vfs.randomness_error = Error::Create(ErrorCode::Io, "injected randomness failure");

  auto failed = JournalTransaction::Begin(*journal, JournalTransactionInfo{
                                                        .page_size = ByteCount{512},
                                                        .sector_size = ByteCount{512},
                                                        .original_page_count = 3,
                                                    });

  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  ASSERT_TRUE(vfs.HasFile("/database.sqlite-journal"));
  EXPECT_TRUE(vfs.Bytes("/database.sqlite-journal").empty());

  vfs.randomness_error.reset();
  const std::unique_ptr<JournalTransaction> retried = BeginTransaction(*journal);
  ASSERT_NE(nullptr, retried);
}

TEST(RollbackJournalFailures, FactoryTranslatesFullPathAllocationFailures) {
  MemoryVfs vfs;
  vfs.throw_bad_alloc_on_full_path = true;

  const auto created = RollbackJournal::Create(vfs, "database.sqlite", Properties(ByteCount{512}));

  ASSERT_FALSE(created.has_value());
  EXPECT_EQ(ErrorCode::OutOfMemory, created.error().code());
}

TEST(RollbackJournalFailures, BeginTranslatesOpenAllocationFailuresAndCanRetry) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  vfs.throw_bad_alloc_on_open = true;

  const auto failed = JournalTransaction::Begin(*journal, JournalTransactionInfo{
                                                              .page_size = ByteCount{512},
                                                              .sector_size = ByteCount{512},
                                                              .original_page_count = 3,
                                                          });

  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::OutOfMemory, failed.error().code());
  const std::unique_ptr<JournalTransaction> retried = BeginTransaction(*journal);
  ASSERT_NE(nullptr, retried);
}

TEST(RollbackJournalFailures, MainRecordWriteFailureRemainsRollbackSafe) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  vfs.FailNextWrite("/database.sqlite-journal");
  const std::vector<std::byte> page = Page(std::byte{0x9f});

  const auto captured = transaction->CapturePage(JournalPageImage{
      .page_number = PageNumber{1},
      .bytes = page,
  });

  ASSERT_FALSE(captured.has_value());
  EXPECT_EQ(ErrorCode::Io, captured.error().code());
  EXPECT_EQ(JournalTransactionState::Failed, transaction->state());
  RecordingTarget target;
  EXPECT_TRUE(transaction->Rollback(target).has_value());
  EXPECT_TRUE(target.restored_pages.empty());
}

TEST(RollbackJournalFailures, RecordReadErrorsRemainErrorsAndLeaveTheJournal) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0xaf});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.FailReadAt("/database.sqlite-journal", 512);
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  const auto recovered = RecoverHotJournal(*recovery, target);

  ASSERT_FALSE(recovered.has_value());
  EXPECT_EQ(ErrorCode::Io, recovered.error().code());
  EXPECT_TRUE(target.prepared_info.has_value());
  EXPECT_TRUE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, StopsAtATornPageRecord) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0xbf});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.MutableBytes("/database.sqlite-journal").resize(700);
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_EQ(3U, target.resized_page_count);
}

TEST(RollbackJournalPlayback, StopsAtAnIllegalPageNumber) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0xcf});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  auto& bytes = vfs.MutableBytes("/database.sqlite-journal");
  std::ranges::fill(bytes.begin() + 512, bytes.begin() + 516, std::byte{0});
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_TRUE(target.restored_pages.empty());
}

TEST(RollbackJournalPosix, CreatesRecoversAndDeletesARealJournal) {
  const TemporaryDatabasePath temporary;
  NativeVfs vfs;
  auto database = vfs.Open(temporary.path().string(), FileOpenOptions{
                                                          .kind = FileKind::MainDatabase,
                                                          .access = FileAccessMode::ReadWrite,
                                                          .create = true,
                                                          .exclusive_create = false,
                                                          .delete_on_close = false,
                                                          .allow_read_only_fallback = false,
                                                          .no_follow = false,
                                                      });
  ASSERT_TRUE(database.has_value()) << database.error().ToString();
  auto properties = database->file->Properties();
  ASSERT_TRUE(properties.has_value()) << properties.error().ToString();
  auto sector_size = ResolveRollbackJournalSectorSize(*properties);
  ASSERT_TRUE(sector_size.has_value()) << sector_size.error().ToString();
  const std::vector<std::byte> page = Page(std::byte{0xdf});
  {
    auto created = RollbackJournal::Create(vfs, temporary.path().string(), *properties,
                                           RollbackJournalOptions{
                                               .legacy_page_size = ByteCount{512},
                                               .delete_directory_sync = DirectorySync::No,
                                           });
    ASSERT_TRUE(created.has_value()) << created.error().ToString();
    std::unique_ptr<RollbackJournal> writer = std::move(*created);
    auto begun = JournalTransaction::Begin(*writer, JournalTransactionInfo{
                                                        .page_size = ByteCount{512},
                                                        .sector_size = *sector_size,
                                                        .original_page_count = 3,
                                                    });
    ASSERT_TRUE(begun.has_value()) << begun.error().ToString();
    std::unique_ptr<JournalTransaction> transaction = std::move(*begun);
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  ASSERT_TRUE(std::filesystem::exists(temporary.journal_path()));

  auto created = RollbackJournal::Create(vfs, temporary.path().string(), *properties,
                                         RollbackJournalOptions{
                                             .legacy_page_size = ByteCount{512},
                                             .delete_directory_sync = DirectorySync::No,
                                         });
  ASSERT_TRUE(created.has_value()) << created.error().ToString();
  RecordingTarget target;
  ASSERT_TRUE(RecoverHotJournal(**created, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{2}}), target.restored_pages);
  EXPECT_EQ(page, target.restored_images.front());
  EXPECT_FALSE(std::filesystem::exists(temporary.journal_path()));
}

TEST(RollbackJournalSavepoint, CombinesLaterMainRecordsAndSubjournalImages) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> transaction_page = Page(std::byte{0x11});
  const std::vector<std::byte> savepoint_page = Page(std::byte{0x22});
  const std::vector<std::byte> second_page = Page(std::byte{0x33});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = transaction_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  const auto savepoint = transaction->CreateSavepoint(3);
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = savepoint_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = second_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  RecordingTarget savepoint_target;

  ASSERT_TRUE(transaction->RollbackToSavepoint(*savepoint, savepoint_target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{2}, PageNumber{1}}),
            savepoint_target.restored_pages);
  ASSERT_EQ(2U, savepoint_target.restored_images.size());
  EXPECT_EQ(second_page, savepoint_target.restored_images[0]);
  EXPECT_EQ(savepoint_page, savepoint_target.restored_images[1]);
  EXPECT_EQ(0U, savepoint_target.sync_count);
  EXPECT_TRUE(vfs.HasFile("/database.sqlite-journal"));

  RecordingTarget transaction_target;
  ASSERT_TRUE(transaction->Rollback(transaction_target).has_value());
  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}),
            transaction_target.restored_pages);
  EXPECT_EQ(transaction_page, transaction_target.restored_images[0]);
  EXPECT_EQ(second_page, transaction_target.restored_images[1]);
}

TEST(RollbackJournalSavepoint, KeepsDefaultSmallStatementJournalInMemory) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> transaction_page = Page(std::byte{0x31});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = transaction_page,
                  })
                  .has_value());
  const auto savepoint = transaction->CreateSavepoint(3);
  ASSERT_TRUE(savepoint.has_value());
  const std::vector<std::byte> statement_page = Page(std::byte{0x42});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = statement_page,
                  })
                  .has_value());
  EXPECT_EQ(0U, vfs.temporary_file_count());
  RecordingTarget target;

  ASSERT_TRUE(transaction->RollbackToSavepoint(*savepoint, target).has_value());

  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(statement_page, target.restored_images.front());
}

TEST(RollbackJournalSavepoint, SpillsOnlyAfterCrossingTheConfiguredThreshold) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .statement_journal_spill_threshold = ByteCount{516},
                    });
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> first_original = Page(std::byte{0x10});
  const std::vector<std::byte> second_original = Page(std::byte{0x20});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = first_original,
                  })
                  .has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = second_original,
                  })
                  .has_value());
  const auto savepoint = transaction->CreateSavepoint(3);
  ASSERT_TRUE(savepoint.has_value());
  const std::vector<std::byte> first_statement = Page(std::byte{0x31});
  const std::vector<std::byte> second_statement = Page(std::byte{0x42});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = first_statement,
                  })
                  .has_value());
  EXPECT_EQ(0U, vfs.temporary_file_count());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = second_statement,
                  })
                  .has_value());
  ASSERT_EQ(1U, vfs.temporary_file_count());
  ASSERT_EQ(1032U, vfs.TemporaryBytes(0).size());
  RecordingTarget target;

  ASSERT_TRUE(transaction->RollbackToSavepoint(*savepoint, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
  ASSERT_EQ(2U, target.restored_images.size());
  EXPECT_EQ(first_statement, target.restored_images[0]);
  EXPECT_EQ(second_statement, target.restored_images[1]);
}

TEST(RollbackJournalSavepoint, LeavesOnlyProvisionalOutputWhenAtomicSpillFails) {
  enum class FailurePoint : std::uint8_t {
    Open,
    Copy,
    TriggeringWrite,
  };
  for (const FailurePoint failure :
       {FailurePoint::Open, FailurePoint::Copy, FailurePoint::TriggeringWrite}) {
    SCOPED_TRACE(static_cast<unsigned>(failure));
    MemoryVfs vfs;
    std::unique_ptr<RollbackJournal> journal =
        CreateJournal(vfs, Properties(ByteCount{512}),
                      RollbackJournalOptions{
                          .statement_journal_spill_threshold = ByteCount{516},
                      });
    ASSERT_NE(nullptr, journal);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> first_original = Page(std::byte{0x10});
    const std::vector<std::byte> second_original = Page(std::byte{0x20});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_original,
                    })
                    .has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_original,
                    })
                    .has_value());
    const auto savepoint = transaction->CreateSavepoint(3);
    ASSERT_TRUE(savepoint.has_value());
    const std::vector<std::byte> first_statement = Page(std::byte{0x31});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_statement,
                    })
                    .has_value());

    if (failure == FailurePoint::Open) {
      vfs.open_error = Error::Create(ErrorCode::Io, "injected spill open failure");
    } else {
      vfs.FailTemporaryWriteCall(failure == FailurePoint::Copy ? 1U : 2U);
    }
    const auto spilled = transaction->CapturePage(JournalPageImage{
        .page_number = PageNumber{2},
        .bytes = Page(std::byte{0x42}),
    });
    ASSERT_FALSE(spilled.has_value());
    EXPECT_EQ(ErrorCode::Io, spilled.error().code());
    vfs.open_error.reset();
    if (failure == FailurePoint::Open) {
      EXPECT_EQ(0U, vfs.temporary_file_count());
    } else {
      ASSERT_EQ(1U, vfs.temporary_file_count());
      EXPECT_EQ(failure == FailurePoint::Copy ? 0U : 516U, vfs.TemporaryBytes(0).size());
    }

    EXPECT_EQ(JournalTransactionState::Failed, transaction->state());
    RecordingTarget target;
    ASSERT_TRUE(transaction->Rollback(target).has_value());
    EXPECT_EQ(2U, target.restored_images.size());
    EXPECT_NE(nullptr, BeginTransaction(*journal));
  }
}

TEST(RollbackJournalSavepoint, ReadsAcrossMemoryOnlyChunksWithoutOpeningAFile) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .statement_journal_spill_threshold = std::nullopt,
                    });
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction =
      BeginTransaction(*journal, ByteCount{512}, ByteCount{512}, 4);
  ASSERT_NE(nullptr, transaction);
  for (std::uint32_t page = 1; page <= 3; ++page) {
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{page},
                        .bytes = Page(static_cast<std::byte>(page)),
                    })
                    .has_value());
  }
  const auto savepoint = transaction->CreateSavepoint(4);
  ASSERT_TRUE(savepoint.has_value());
  std::vector<std::vector<std::byte>> images;
  for (std::uint32_t page = 1; page <= 3; ++page) {
    images.push_back(Page(static_cast<std::byte>(0x50U + page)));
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{page},
                        .bytes = images.back(),
                    })
                    .has_value());
  }
  EXPECT_EQ(0U, vfs.temporary_file_count());
  RecordingTarget target;

  ASSERT_TRUE(transaction->RollbackToSavepoint(*savepoint, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}, PageNumber{3}}),
            target.restored_pages);
  EXPECT_EQ(images, target.restored_images);
}

TEST(RollbackJournalSavepoint, ReusesReleasedSubjournalSpaceWhenSafe) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .statement_journal_spill_threshold = ByteCount{0},
                    });
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto first = transaction->CreateSavepoint(3);
  const auto second = transaction->CreateSavepoint(4);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  const std::vector<std::byte> first_image = Page(std::byte{0x44});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = first_image,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->ReleaseSavepoint(*second).has_value());
  const auto third = transaction->CreateSavepoint(4);
  ASSERT_TRUE(third.has_value());
  const std::vector<std::byte> second_image = Page(std::byte{0x55});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = second_image,
                  })
                  .has_value());

  const auto& subjournal = vfs.TemporaryBytes(0);
  ASSERT_EQ(516U, subjournal.size());
  EXPECT_EQ(4U, ReadU32(subjournal, 0));
  EXPECT_TRUE(std::ranges::equal(second_image, ByteView{subjournal}.subspan(4, 512)));
}

TEST(RollbackJournalSavepoint, RewindsSpilledJournalLogicallyAndOverwritesItsPrefix) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .statement_journal_spill_threshold = ByteCount{516},
                    });
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto first = transaction->CreateSavepoint(3);
  const auto second = transaction->CreateSavepoint(5);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = Page(std::byte{0x44}),
                  })
                  .has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{5},
                      .bytes = Page(std::byte{0x55}),
                  })
                  .has_value());
  ASSERT_EQ(1U, vfs.temporary_file_count());
  ASSERT_EQ(1032U, vfs.TemporaryBytes(0).size());
  ASSERT_TRUE(transaction->ReleaseSavepoint(*second).has_value());
  const auto third = transaction->CreateSavepoint(5);
  ASSERT_TRUE(third.has_value());
  const std::vector<std::byte> replacement = Page(std::byte{0x66});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = replacement,
                  })
                  .has_value());

  const auto& subjournal = vfs.TemporaryBytes(0);
  ASSERT_EQ(1032U, subjournal.size());
  EXPECT_EQ(4U, ReadU32(subjournal, 0));
  EXPECT_TRUE(std::ranges::equal(replacement, ByteView{subjournal}.subspan(4, 512)));
  RecordingTarget target;
  ASSERT_TRUE(transaction->RollbackToSavepoint(*third, target).has_value());
  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(replacement, target.restored_images.front());
}

TEST(RollbackJournalSavepoint, RewindsInMemoryStatementJournalOnRelease) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto first = transaction->CreateSavepoint(3);
  const auto second = transaction->CreateSavepoint(4);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = Page(std::byte{0x44}),
                  })
                  .has_value());
  ASSERT_TRUE(transaction->ReleaseSavepoint(*second).has_value());
  const auto third = transaction->CreateSavepoint(4);
  ASSERT_TRUE(third.has_value());
  const std::vector<std::byte> replacement = Page(std::byte{0x55});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = replacement,
                  })
                  .has_value());
  EXPECT_EQ(0U, vfs.temporary_file_count());
  RecordingTarget target;

  ASSERT_TRUE(transaction->RollbackToSavepoint(*third, target).has_value());

  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(replacement, target.restored_images.front());
}

TEST(RollbackJournalSavepoint, RetainsSharedSubjournalRecordsForAnOlderSavepoint) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .statement_journal_spill_threshold = ByteCount{0},
                    });
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> transaction_page = Page(std::byte{0xaa});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = transaction_page,
                  })
                  .has_value());
  const auto first = transaction->CreateSavepoint(3);
  const auto second = transaction->CreateSavepoint(3);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  const std::vector<std::byte> shared_image = Page(std::byte{0xbb});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = shared_image,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->ReleaseSavepoint(*second).has_value());
  const auto third = transaction->CreateSavepoint(4);
  ASSERT_TRUE(third.has_value());
  const std::vector<std::byte> later_image = Page(std::byte{0xcc});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{4},
                      .bytes = later_image,
                  })
                  .has_value());

  const auto& subjournal = vfs.TemporaryBytes(0);
  ASSERT_EQ(1032U, subjournal.size());
  EXPECT_EQ(1U, ReadU32(subjournal, 0));
  EXPECT_EQ(4U, ReadU32(subjournal, 516));
}

TEST(RollbackJournalSavepoint, ReportsMalformedLiveSubjournalRecordsAsInternal) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal =
      CreateJournal(vfs, Properties(ByteCount{512}),
                    RollbackJournalOptions{
                        .statement_journal_spill_threshold = ByteCount{0},
                    });
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> transaction_page = Page(std::byte{0xdd});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = transaction_page,
                  })
                  .has_value());
  const auto savepoint = transaction->CreateSavepoint(3);
  ASSERT_TRUE(savepoint.has_value());
  const std::vector<std::byte> savepoint_page = Page(std::byte{0xee});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = savepoint_page,
                  })
                  .has_value());
  auto& subjournal = vfs.MutableTemporaryBytes(0);
  std::ranges::fill(subjournal.begin(), subjournal.begin() + 4, std::byte{0});
  RecordingTarget target;

  const auto rolled_back = transaction->RollbackToSavepoint(*savepoint, target);

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::Internal, rolled_back.error().code());
  EXPECT_EQ(JournalTransactionState::Failed, transaction->state());
}
}  // namespace
}  // namespace modern_sqlite
