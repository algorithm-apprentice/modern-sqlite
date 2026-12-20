#include "tests/unit/storage/journal/rollback_journal_unit_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace rollback_journal_test_support;

TEST(RollbackJournalSectorSize, AppliesSQLiteNormalizationAndCoordinatorValidation) {
  const auto powersafe = ResolveRollbackJournalSectorSize(Properties(
      ByteCount{4096}, DeviceCharacteristics{}.With(DeviceCapability::PowersafeOverwrite)));
  ASSERT_TRUE(powersafe.has_value());
  EXPECT_EQ(ByteCount{512}, *powersafe);

  const auto too_small = ResolveRollbackJournalSectorSize(Properties(ByteCount{16}));
  ASSERT_TRUE(too_small.has_value());
  EXPECT_EQ(ByteCount{512}, *too_small);

  const auto too_large = ResolveRollbackJournalSectorSize(Properties(ByteCount{131072}));
  ASSERT_TRUE(too_large.has_value());
  EXPECT_EQ(ByteCount{65536}, *too_large);

  const auto non_power = ResolveRollbackJournalSectorSize(Properties(ByteCount{1000}));
  ASSERT_FALSE(non_power.has_value());
  EXPECT_EQ(ErrorCode::Internal, non_power.error().code());
}

TEST(RollbackJournalWriter, WritesExactInitialHeaderAndPageRecord) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(
      ByteCount{4096}, DeviceCharacteristics{}.With(DeviceCapability::PowersafeOverwrite));
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);

  const auto& header = vfs.Bytes("/database.sqlite-journal");
  ASSERT_EQ(512U, header.size());
  EXPECT_TRUE(std::ranges::all_of(header | std::views::take(12),
                                  [](std::byte value) { return value == std::byte{0}; }));
  EXPECT_EQ(0x12345678U, ReadU32(header, 12));
  EXPECT_EQ(3U, ReadU32(header, 16));
  EXPECT_EQ(512U, ReadU32(header, 20));
  EXPECT_EQ(512U, ReadU32(header, 24));

  const std::vector<std::byte> page = Page(std::byte{0x21});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = page,
                  })
                  .has_value());

  const auto& bytes = vfs.Bytes("/database.sqlite-journal");
  ASSERT_EQ(1032U, bytes.size());
  EXPECT_EQ(2U, ReadU32(bytes, 512));
  EXPECT_TRUE(std::ranges::equal(page, ByteView{bytes}.subspan(516, 512)));
  EXPECT_EQ(ComputeRollbackJournalChecksum(page, 0x12345678U), ReadU32(bytes, 1028));
}

TEST(RollbackJournalWriter, SupportsEverySQLiteDatabasePageSizeBoundary) {
  for (const std::size_t page_size : {512U, 4096U, 65536U}) {
    MemoryVfs vfs;
    std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
    ASSERT_NE(nullptr, journal);
    std::unique_ptr<JournalTransaction> transaction =
        BeginTransaction(*journal, ByteCount{page_size});
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page(page_size, std::byte{0x5a});

    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());

    const auto& bytes = vfs.Bytes("/database.sqlite-journal");
    ASSERT_EQ(512U + page_size + 8U, bytes.size());
    EXPECT_EQ(page_size, ReadU32(bytes, 24));
    EXPECT_EQ(ComputeRollbackJournalChecksum(page, 0x12345678U),
              ReadU32(bytes, 512U + 4U + page_size));
  }
}

TEST(RollbackJournalWriter, PublishesTheHeaderBetweenTwoNormalSyncs) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> page = Page(std::byte{0x31});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = page,
                  })
                  .has_value());
  vfs.ClearEvents();

  ASSERT_TRUE(transaction->SyncJournal().has_value());

  ASSERT_EQ(4U, vfs.events.size());
  EXPECT_EQ("read", vfs.events[0].operation);
  EXPECT_EQ("sync", vfs.events[1].operation);
  EXPECT_EQ((SyncOptions{.mode = SyncMode::Normal, .data_only = false}),
            vfs.events[1].sync_options);
  EXPECT_EQ("write", vfs.events[2].operation);
  EXPECT_EQ(0U, vfs.events[2].offset);
  EXPECT_EQ(12U, vfs.events[2].size);
  EXPECT_EQ("sync", vfs.events[3].operation);
  EXPECT_EQ((SyncOptions{.mode = SyncMode::Normal, .data_only = false}),
            vfs.events[3].sync_options);

  const auto& bytes = vfs.Bytes("/database.sqlite-journal");
  EXPECT_TRUE(std::ranges::equal(kJournalMagic, ByteView{bytes}.first<8>()));
  EXPECT_EQ(1U, ReadU32(bytes, 8));
}

TEST(RollbackJournalWriter, StartsAnAlignedCohortAfterARepeatedSyncEpoch) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> first_page = Page(std::byte{0x41});
  const std::vector<std::byte> second_page = Page(std::byte{0x51});

  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = first_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = second_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());

  const auto& bytes = vfs.Bytes("/database.sqlite-journal");
  ASSERT_EQ(2568U, bytes.size());
  EXPECT_TRUE(std::ranges::all_of(ByteView{bytes}.subspan(1032, 504),
                                  [](std::byte value) { return value == std::byte{0}; }));
  EXPECT_TRUE(std::ranges::equal(kJournalMagic, ByteView{bytes}.subspan(1536, 8)));
  EXPECT_EQ(1U, ReadU32(bytes, 1544));
  EXPECT_EQ(2U, ReadU32(bytes, 2048));
  EXPECT_TRUE(std::ranges::equal(second_page, ByteView{bytes}.subspan(2052, 512)));
}

TEST(RollbackJournalWriter, UsesSafeAppendFromTheDatabaseFileProperties) {
  MemoryVfs vfs;
  const FileProperties properties =
      Properties(ByteCount{512}, DeviceCharacteristics{}.With(DeviceCapability::SafeAppend));
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto& header = vfs.Bytes("/database.sqlite-journal");
  EXPECT_TRUE(std::ranges::equal(kJournalMagic, ByteView{header}.first<8>()));
  EXPECT_EQ(0xffffffffU, ReadU32(header, 8));
  const std::vector<std::byte> page = Page(std::byte{0x61});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = page,
                  })
                  .has_value());
  vfs.ClearEvents();

  ASSERT_TRUE(transaction->SyncJournal().has_value());

  EXPECT_EQ(1U, SyncCount(vfs));
  EXPECT_EQ(0U, std::ranges::count_if(vfs.events, [](const IoEvent& event) {
              return event.operation == "write" && event.offset == 0 && event.size == 12;
            }));
}

TEST(RollbackJournalWriter, OmitsSyncsForASequentialDatabaseDevice) {
  MemoryVfs vfs;
  const FileProperties properties =
      Properties(ByteCount{512}, DeviceCharacteristics{}.With(DeviceCapability::Sequential));
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> page = Page(std::byte{0x71});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = page,
                  })
                  .has_value());
  vfs.ClearEvents();

  ASSERT_TRUE(transaction->SyncJournal().has_value());

  EXPECT_EQ(0U, SyncCount(vfs));
  EXPECT_EQ(1U, std::ranges::count_if(vfs.events, [](const IoEvent& event) {
              return event.operation == "write" && event.offset == 0 && event.size == 12;
            }));
}

TEST(RollbackJournalWriter, RejectsAMismatchedEffectiveSectorBeforeOpeningTheJournal) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(
      ByteCount{4096}, DeviceCharacteristics{}.With(DeviceCapability::PowersafeOverwrite));
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, journal);

  auto begun = JournalTransaction::Begin(*journal, JournalTransactionInfo{
                                                       .page_size = ByteCount{512},
                                                       .sector_size = ByteCount{4096},
                                                       .original_page_count = 3,
                                                   });

  ASSERT_FALSE(begun.has_value());
  EXPECT_EQ(ErrorCode::Misuse, begun.error().code());
  EXPECT_EQ(0U, vfs.open_calls);
}

TEST(RollbackJournalWriter, RejectsAnInvalidLegacyPageSizeAtConstruction) {
  MemoryVfs vfs;

  auto created = RollbackJournal::Create(vfs, "database.sqlite", Properties(ByteCount{512}),
                                         RollbackJournalOptions{
                                             .legacy_page_size = ByteCount{1000},
                                             .delete_directory_sync = DirectorySync::No,
                                         });

  ASSERT_FALSE(created.has_value());
  EXPECT_EQ(ErrorCode::Misuse, created.error().code());
  EXPECT_EQ(0U, vfs.open_calls);
}

TEST(RollbackJournalPlayback, StreamsTransactionRollbackAcrossPublishedCohorts) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const std::vector<std::byte> first_page = Page(std::byte{0x81});
  const std::vector<std::byte> second_page = Page(std::byte{0x91});

  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = first_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = second_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  RecordingTarget target;

  ASSERT_TRUE(transaction->Rollback(target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
  ASSERT_EQ(2U, target.restored_images.size());
  EXPECT_EQ(first_page, target.restored_images[0]);
  EXPECT_EQ(second_page, target.restored_images[1]);
  EXPECT_EQ(3U, target.resized_page_count);
  EXPECT_EQ(1U, target.sync_count);
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, ReplaysAnUnpublishedInitialCohortWithoutPublishingIt) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto page = Page(std::byte{0x81});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = page,
                  })
                  .has_value());
  EXPECT_FALSE(transaction->database_may_be_modified());
  EXPECT_FALSE(std::ranges::equal(kJournalMagic,
                                  ByteView{vfs.Bytes("/database.sqlite-journal")}.first<8>()));
  vfs.FailSync("/database.sqlite-journal", 1);
  vfs.ClearEvents();
  RecordingTarget target;

  const auto rolled_back = transaction->Rollback(target);

  ASSERT_TRUE(rolled_back.has_value()) << rolled_back.error().ToString();
  EXPECT_EQ((std::vector<PageNumber>{PageNumber{2}}), target.restored_pages);
  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(page, target.restored_images.front());
  EXPECT_EQ((std::vector<std::optional<RollbackImageDurability>>{
                RollbackImageDurability::Unsynchronized,
            }),
            target.restored_durabilities);
  EXPECT_EQ(3U, target.resized_page_count);
  EXPECT_EQ(0U, SyncCount(vfs));
  EXPECT_EQ(0U, std::ranges::count_if(vfs.events, [](const IoEvent& event) {
              return event.operation == "write" && event.offset == 0 && event.size == 12;
            }));
  EXPECT_FALSE(transaction->journal_ever_synced());
  EXPECT_FALSE(transaction->main_journal_dirty());
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, ReplaysAnUnpublishedFinalCohortWithoutPublishingIt) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto first_page = Page(std::byte{0x81});
  const auto second_page = Page(std::byte{0x91});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = first_page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = second_page,
                  })
                  .has_value());
  vfs.FailSync("/database.sqlite-journal", 1);
  vfs.ClearEvents();
  RecordingTarget target;

  ASSERT_TRUE(transaction->Rollback(target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
  ASSERT_EQ(2U, target.restored_images.size());
  EXPECT_EQ(first_page, target.restored_images[0]);
  EXPECT_EQ(second_page, target.restored_images[1]);
  EXPECT_EQ((std::vector<std::optional<RollbackImageDurability>>{
                RollbackImageDurability::Durable,
                RollbackImageDurability::Unsynchronized,
            }),
            target.restored_durabilities);
  EXPECT_EQ(0U, SyncCount(vfs));
  EXPECT_EQ(0U, std::ranges::count_if(vfs.events, [](const IoEvent& event) {
              return event.operation == "write" && event.size == 12;
            }));
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, KeepsLaterSafeAppendAndSequentialImagesUnsynchronized) {
  constexpr std::array capabilities{
      DeviceCharacteristics{}.With(DeviceCapability::SafeAppend),
      DeviceCharacteristics{}.With(DeviceCapability::Sequential),
  };
  for (const auto characteristics : capabilities) {
    MemoryVfs vfs;
    std::unique_ptr<RollbackJournal> journal =
        CreateJournal(vfs, Properties(ByteCount{512}, characteristics));
    ASSERT_NE(nullptr, journal);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
    ASSERT_NE(nullptr, transaction);
    const auto first_page = Page(std::byte{0x81});
    const auto second_page = Page(std::byte{0x91});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_page,
                    })
                    .has_value());
    vfs.ClearEvents();
    RecordingTarget target;

    ASSERT_TRUE(transaction->Rollback(target).has_value());

    EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
    EXPECT_EQ((std::vector<std::optional<RollbackImageDurability>>{
                  RollbackImageDurability::Durable,
                  RollbackImageDurability::Unsynchronized,
              }),
              target.restored_durabilities);
    EXPECT_EQ(0U, SyncCount(vfs));
  }
}

TEST(RollbackJournalPlayback, FailedPublicationDoesNotAdvanceTheDurableRecordBoundary) {
  for (std::size_t failure_phase = 0; failure_phase < 3; ++failure_phase) {
    SCOPED_TRACE(failure_phase);
    MemoryVfs vfs;
    std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
    ASSERT_NE(nullptr, journal);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
    ASSERT_NE(nullptr, transaction);
    const auto first_page = Page(std::byte{0x81});
    const auto second_page = Page(std::byte{0x91});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_page,
                    })
                    .has_value());
    if (failure_phase == 1) {
      vfs.FailNextWrite("/database.sqlite-journal");
    } else {
      vfs.FailSync("/database.sqlite-journal", failure_phase == 0 ? 1 : 2);
    }

    const auto synchronized = transaction->SyncJournal();

    ASSERT_FALSE(synchronized.has_value());
    EXPECT_EQ(ErrorCode::Io, synchronized.error().code());
    vfs.ClearEvents();
    RecordingTarget target;
    ASSERT_TRUE(transaction->Rollback(target).has_value());
    EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
    EXPECT_EQ((std::vector<std::optional<RollbackImageDurability>>{
                  RollbackImageDurability::Durable,
                  RollbackImageDurability::Unsynchronized,
              }),
              target.restored_durabilities);
    EXPECT_EQ(0U, SyncCount(vfs));
  }
}

TEST(RollbackJournalPlayback, ReuseDoesNotRetainThePreviousDurableRecordBoundary) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  for (const bool synchronize : std::array{true, false}) {
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
    ASSERT_NE(nullptr, transaction);
    const auto page = Page(std::byte{0x81});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    if (synchronize) {
      ASSERT_TRUE(transaction->SyncJournal().has_value());
    }
    RecordingTarget target;

    ASSERT_TRUE(transaction->Rollback(target).has_value());

    ASSERT_EQ(1U, target.restored_durabilities.size());
    EXPECT_EQ(
        synchronize ? RollbackImageDurability::Durable : RollbackImageDurability::Unsynchronized,
        target.restored_durabilities.front());
  }
}

TEST(RollbackJournalPlayback, KeepsCaptureMetadataSeparateFromMainPlaybackDurability) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto page = Page(std::byte{0x81});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{1},
                      .bytes = page,
                      .main_journal_durability = RollbackImageDurability::Durable,
                  })
                  .has_value());
  RecordingTarget target;

  ASSERT_TRUE(transaction->Rollback(target).has_value());

  ASSERT_EQ(1U, target.restored_durabilities.size());
  EXPECT_EQ(RollbackImageDurability::Unsynchronized, target.restored_durabilities.front());
  EXPECT_FALSE(transaction->journal_ever_synced());
}

TEST(RollbackJournalPlayback, RequiresMagicForAPublishedFinalCohort) {
  MemoryVfs vfs;
  std::unique_ptr<RollbackJournal> journal = CreateJournal(vfs, Properties(ByteCount{512}));
  ASSERT_NE(nullptr, journal);
  std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
  ASSERT_NE(nullptr, transaction);
  const auto page = Page(std::byte{0x81});
  ASSERT_TRUE(transaction
                  ->CapturePage(JournalPageImage{
                      .page_number = PageNumber{2},
                      .bytes = page,
                  })
                  .has_value());
  ASSERT_TRUE(transaction->SyncJournal().has_value());
  vfs.MutableBytes("/database.sqlite-journal").front() = std::byte{0};
  vfs.ClearEvents();
  RecordingTarget target;

  ASSERT_TRUE(transaction->Rollback(target).has_value());

  EXPECT_FALSE(target.prepared_info.has_value());
  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_EQ(0U, SyncCount(vfs));
}

TEST(RollbackJournalPlayback, LeavesAnUnpublishedHeaderUnchangedForDeviceCapabilities) {
  constexpr std::array capabilities{
      DeviceCharacteristics{}.With(DeviceCapability::SafeAppend),
      DeviceCharacteristics{}.With(DeviceCapability::Sequential),
  };
  for (const auto characteristics : capabilities) {
    MemoryVfs vfs;
    std::unique_ptr<RollbackJournal> journal =
        CreateJournal(vfs, Properties(ByteCount{512}, characteristics));
    ASSERT_NE(nullptr, journal);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*journal);
    ASSERT_NE(nullptr, transaction);
    const auto page = Page(std::byte{0x81});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = page,
                    })
                    .has_value());
    vfs.FailSync("/database.sqlite-journal", 1);
    vfs.ClearEvents();
    RecordingTarget target;

    ASSERT_TRUE(transaction->Rollback(target).has_value());

    EXPECT_EQ((std::vector<PageNumber>{PageNumber{2}}), target.restored_pages);
    ASSERT_EQ(1U, target.restored_images.size());
    EXPECT_EQ(page, target.restored_images.front());
    EXPECT_EQ(0U, SyncCount(vfs));
    EXPECT_EQ(0U, std::ranges::count_if(
                      vfs.events, [](const IoEvent& event) { return event.operation == "write"; }));
  }
}

TEST(RollbackJournalPlayback, DoesNotRecoverAnUnpublishedInitialCohort) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const auto page = Page(std::byte{0x81});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = page,
                    })
                    .has_value());
  }
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_FALSE(target.prepared_info.has_value());
  EXPECT_TRUE(target.restored_pages.empty());
}

TEST(RollbackJournalPlayback, StopsHotRecoveryBeforeAnUnpublishedFinalCohort) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const auto first_page = Page(std::byte{0x81});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const auto second_page = Page(std::byte{0x91});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_page,
                    })
                    .has_value());
  }
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}}), target.restored_pages);
  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(first_page, target.restored_images.front());
}

TEST(RollbackJournalPlayback, RecoversAHotJournalAfterSynchronizingIt) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const std::vector<std::byte> page = Page(std::byte{0xa1});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.ClearEvents();
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{2}}), target.restored_pages);
  EXPECT_EQ((std::vector<std::optional<RollbackImageDurability>>{
                RollbackImageDurability::Durable,
            }),
            target.restored_durabilities);
  ASSERT_FALSE(vfs.events.empty());
  const auto sync = std::ranges::find_if(
      vfs.events, [](const IoEvent& event) { return event.operation == "sync"; });
  const auto first_read = std::ranges::find_if(vfs.events, [](const IoEvent& event) {
    return event.operation == "read" || event.operation == "size";
  });
  ASSERT_NE(vfs.events.end(), sync);
  ASSERT_NE(vfs.events.end(), first_read);
  EXPECT_LT(sync, first_read);
  EXPECT_EQ((SyncOptions{.mode = SyncMode::Normal, .data_only = false}), sync->sync_options);
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, StopsAtAChecksumDamagedTail) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0xb1});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.MutableBytes("/database.sqlite-journal").back() ^= std::byte{0x01};
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_EQ(3U, target.resized_page_count);
  EXPECT_EQ(1U, target.sync_count);
}

TEST(RollbackJournalPlayback, IgnoresLaterHeaderGeometryLikeSQLite) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const std::vector<std::byte> first_page = Page(std::byte{0xc1});
  const std::vector<std::byte> second_page = Page(std::byte{0xd1});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  auto& bytes = vfs.MutableBytes("/database.sqlite-journal");
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + 1556, sizeof(std::uint32_t)},
      1000U);
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + 1560, sizeof(std::uint32_t)},
      1000U);
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
}

TEST(RollbackJournalPlayback, MissingSuperJournalSuppressesRollback) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0xe1});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  AppendSuperJournal(vfs.MutableBytes("/database.sqlite-journal"), "/database.sqlite-mj000000900");
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_FALSE(target.prepared_info.has_value());
  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_FALSE(vfs.HasFile("/database.sqlite-journal"));
}

TEST(RollbackJournalPlayback, ExistingSuperJournalPermitsRollback) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const std::vector<std::byte> page = Page(std::byte{0xf1});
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
  constexpr std::string_view kSuperJournal = "/database.sqlite-mj000000900";
  AppendSuperJournal(vfs.MutableBytes("/database.sqlite-journal"), kSuperJournal);
  vfs.PutFile(std::string{kSuperJournal});
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}}), target.restored_pages);
  ASSERT_EQ(1U, target.restored_images.size());
  EXPECT_EQ(page, target.restored_images.front());
}

TEST(RollbackJournalPlayback, DerivesSafeAppendRecordCountFromFileSize) {
  MemoryVfs vfs;
  const FileProperties properties =
      Properties(ByteCount{512}, DeviceCharacteristics{}.With(DeviceCapability::SafeAppend));
  const std::vector<std::byte> first_page = Page(std::byte{0x14});
  const std::vector<std::byte> second_page = Page(std::byte{0x24});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}, PageNumber{2}}), target.restored_pages);
}

TEST(RollbackJournalPlayback, UsesTheConfiguredLegacyPageSizeForAZeroHeaderField) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  const std::vector<std::byte> page = Page(std::byte{0x34});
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
  auto& bytes = vfs.MutableBytes("/database.sqlite-journal");
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + 24, sizeof(std::uint32_t)}, 0U);
  std::unique_ptr<RollbackJournal> recovery =
      CreateJournal(vfs, properties,
                    RollbackJournalOptions{
                        .legacy_page_size = ByteCount{512},
                        .delete_directory_sync = DirectorySync::No,
                    });
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}}), target.restored_pages);
  EXPECT_EQ(page, target.restored_images.front());
}

TEST(RollbackJournalPlayback, DoesNotInferHotRecordsFromAZeroCount) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> page = Page(std::byte{0x45});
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
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + 8, sizeof(std::uint32_t)}, 0U);
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_TRUE(target.restored_pages.empty());
  EXPECT_EQ(3U, target.resized_page_count);
}

TEST(RollbackJournalPlayback, StopsBeforeAnUnrecognizableLaterHeader) {
  MemoryVfs vfs;
  const FileProperties properties = Properties(ByteCount{512});
  {
    std::unique_ptr<RollbackJournal> writer = CreateJournal(vfs, properties);
    ASSERT_NE(nullptr, writer);
    std::unique_ptr<JournalTransaction> transaction = BeginTransaction(*writer);
    ASSERT_NE(nullptr, transaction);
    const std::vector<std::byte> first_page = Page(std::byte{0x56});
    const std::vector<std::byte> second_page = Page(std::byte{0x67});
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{1},
                        .bytes = first_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
    ASSERT_TRUE(transaction
                    ->CapturePage(JournalPageImage{
                        .page_number = PageNumber{2},
                        .bytes = second_page,
                    })
                    .has_value());
    ASSERT_TRUE(transaction->SyncJournal().has_value());
  }
  vfs.MutableBytes("/database.sqlite-journal")[1536] = std::byte{0};
  std::unique_ptr<RollbackJournal> recovery = CreateJournal(vfs, properties);
  ASSERT_NE(nullptr, recovery);
  RecordingTarget target;

  ASSERT_TRUE(RecoverHotJournal(*recovery, target).has_value());

  EXPECT_EQ((std::vector<PageNumber>{PageNumber{1}}), target.restored_pages);
}
}  // namespace
}  // namespace modern_sqlite
