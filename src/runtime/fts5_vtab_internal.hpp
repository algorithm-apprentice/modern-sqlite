#ifndef MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_INTERNAL_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "fts5_format.hpp"
#include "fts5_query.hpp"
#include "fts5_tokenizer.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"

namespace modern_sqlite::fts5_detail {

struct Fts5Bm25DocStats {
  std::uint64_t total_docs = 0U;
  double avg_doc_len = 1.0;
  std::uint32_t doc_token_len = 0U;
};

[[nodiscard]] Error Fts5Error(ErrorCode code, std::string message);
[[nodiscard]] std::string SqlValueToFts5Text(const SqlValue& val);
[[nodiscard]] std::optional<std::int64_t> TryExtractFts5ConfigInt(const SqlValue& val) noexcept;
[[nodiscard]] std::string SingleQuoteFts5Ident(std::string_view name);
[[nodiscard]] std::uint64_t SumU64(std::span<const std::uint64_t> values) noexcept;
[[nodiscard]] std::uint32_t SumU32(std::span<const std::uint32_t> values) noexcept;

[[nodiscard]] double ComputeFts5Bm25Score(const Fts5Bm25DocStats& stats,
                                          std::span<const std::size_t> phrase_dfs,
                                          std::span<const Fts5MatchHit> hits,
                                          std::span<const double> col_weights);

struct Fts5StoredDoc {
  std::vector<SqlValue> values{};
  std::vector<std::vector<Fts5Token>> tokens{};
  std::uint32_t total_tokens = 0U;

  Fts5StoredDoc() = default;
  Fts5StoredDoc(const Fts5StoredDoc&) = delete;
  Fts5StoredDoc& operator=(const Fts5StoredDoc&) = delete;
  Fts5StoredDoc(Fts5StoredDoc&&) noexcept = default;
  Fts5StoredDoc& operator=(Fts5StoredDoc&&) noexcept = default;
  ~Fts5StoredDoc() = default;
};

[[nodiscard]] Result<SqlValue> EncodeFts5MatchDescriptor(std::size_t num_cols,
                                                         const Fts5StoredDoc* doc,
                                                         const Fts5Bm25DocStats& stats,
                                                         std::span<const std::size_t> phrase_dfs,
                                                         std::span<const Fts5MatchHit> hits,
                                                         Fts5DetailMode detail);

struct Fts5TableData {
  std::map<std::int64_t, Fts5StoredDoc> docs{};
  Fts5InvertedIndex index{};
  std::map<std::int64_t, std::vector<std::uint32_t>> doc_sizes{};
  std::uint64_t total_docs = 0U;
  std::vector<std::uint64_t> col_token_totals{};
  std::int64_t next_rowid = 1;

  Fts5ConfigState config{};
  Fts5StructureRecord structure{};
  std::map<std::uint32_t, Fts5SegmentPostings> segments{};
  Fts5SegmentPostings pending_delta{};
  bool averages_dirty = false;
  bool external_content_exists = false;
  std::optional<Error> external_content_error{};
  std::optional<Error> load_corruption_error{};
  std::optional<Error> persisted_integrity_error{};
  std::optional<Error> strict_orphan_error{};

  Fts5TableData() = default;
  Fts5TableData(const Fts5TableData&) = delete;
  Fts5TableData& operator=(const Fts5TableData&) = delete;
  // std::map move-construction may allocate a sentinel node on MSVC STL, so do not force noexcept.
  Fts5TableData(Fts5TableData&&) = default;
  Fts5TableData& operator=(Fts5TableData&&) = default;
  ~Fts5TableData() = default;
};

class Fts5Table final : public VirtualTable, public std::enable_shared_from_this<Fts5Table> {
 public:
  Fts5Table(std::string table_name, std::vector<std::string> col_names, std::vector<bool> unindexed,
            Fts5TokenizerConfig tokenizer, Fts5TableOptions options);

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }
  [[nodiscard]] bool supports_update() const noexcept override { return true; }
  [[nodiscard]] bool has_open_cursors() const noexcept override {
    return open_cursors_.load(std::memory_order_acquire) > 0U;
  }

  void IncrementOpenCursors() const noexcept {
    open_cursors_.fetch_add(1U, std::memory_order_acq_rel);
  }
  void DecrementOpenCursors() const noexcept {
    open_cursors_.fetch_sub(1U, std::memory_order_acq_rel);
  }

  [[nodiscard]] bool uses_shadow_tables() const noexcept override { return true; }
  [[nodiscard]] VirtualTableShadowPersistence shadow_persistence() const override;
  [[nodiscard]] Status LoadPersistedShadowState(const VirtualTableShadowSnapshot& snap) override;
  [[nodiscard]] Status RefreshExternalContent(bool exists,
                                              std::span<const VirtualTableShadowRow> rows,
                                              std::optional<Error> error = std::nullopt) override;
  [[nodiscard]] std::vector<VirtualTableShadowWriteOp> TakeShadowWriteOps() override;

  [[nodiscard]] Status Begin() override;
  [[nodiscard]] Status Sync() override;
  [[nodiscard]] Status Commit() override;
  [[nodiscard]] Status Rollback() override;
  [[nodiscard]] Status Savepoint(int savepoint_id) override;
  [[nodiscard]] Status Release(int savepoint_id) override;
  [[nodiscard]] Status RollbackTo(int savepoint_id) override;

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override;
  [[nodiscard]] Result<std::int64_t> Update(const VirtualTableUpdateRequest& req) override;
  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override;

  [[nodiscard]] const Fts5TableData& data() const noexcept { return data_; }
  [[nodiscard]] const Fts5TokenizerConfig& tokenizer() const noexcept { return tokenizer_; }
  [[nodiscard]] const Fts5TableOptions& options() const noexcept { return options_; }
  [[nodiscard]] const std::string& table_name() const noexcept { return table_name_; }
  [[nodiscard]] const std::vector<bool>& unindexed() const noexcept { return unindexed_; }
  [[nodiscard]] std::span<const std::string> col_names() const noexcept { return col_names_; }

 private:
  struct IndexTermUndo {
    std::string term{};
    // Non-empty iff the entire map node was extracted when removing this rowid.
    Fts5InvertedIndex::node_type extracted_node{};
    // Previous postings for `rowid` (empty if `rowid` had no postings for `term`).
    std::vector<Fts5Posting> old_postings{};

    IndexTermUndo() = default;
    IndexTermUndo(const IndexTermUndo&) = delete;
    IndexTermUndo& operator=(const IndexTermUndo&) = delete;
    IndexTermUndo(IndexTermUndo&&) noexcept = default;
    IndexTermUndo& operator=(IndexTermUndo&&) noexcept = default;
    ~IndexTermUndo() = default;
  };

  struct PendingDeltaUndo {
    std::string key{};
    // Non-empty iff the entire map node was extracted when removing this rowid.
    Fts5SegmentPostings::node_type extracted_node{};
    // Previous entry for `rowid` (nullopt if `rowid` had no entry for `key`).
    std::optional<Fts5DocPosEntry> old_entry{};

    PendingDeltaUndo() = default;
    PendingDeltaUndo(const PendingDeltaUndo&) = delete;
    PendingDeltaUndo& operator=(const PendingDeltaUndo&) = delete;
    PendingDeltaUndo(PendingDeltaUndo&&) noexcept = default;
    PendingDeltaUndo& operator=(PendingDeltaUndo&&) noexcept = default;
    ~PendingDeltaUndo() = default;
  };

  struct RowMutationUndo {
    std::int64_t rowid = 0;
    std::uint64_t old_total_docs = 0U;
    std::vector<std::uint64_t> old_col_token_totals{};
    std::int64_t old_next_rowid = 1;
    bool old_averages_dirty = false;
    bool docs_touched = false;
    std::map<std::int64_t, Fts5StoredDoc>::node_type old_doc_node{};
    bool doc_sizes_touched = false;
    std::map<std::int64_t, std::vector<std::uint32_t>>::node_type old_doc_size_node{};
    std::vector<IndexTermUndo> index_entries{};
    std::vector<PendingDeltaUndo> pending_entries{};

    RowMutationUndo() = default;
    RowMutationUndo(const RowMutationUndo&) = delete;
    RowMutationUndo& operator=(const RowMutationUndo&) = delete;
    RowMutationUndo(RowMutationUndo&&) noexcept = default;
    RowMutationUndo& operator=(RowMutationUndo&&) noexcept = default;
    ~RowMutationUndo() = default;
  };

  struct FlushPendingUndo {
    Fts5StructureRecord old_structure{};
    bool old_averages_dirty = false;
    std::optional<std::uint32_t> added_segid{};
    // Heap-boxed so moving FlushPendingUndo never move-constructs std::map (allocates on MSVC).
    std::unique_ptr<Fts5SegmentPostings> moved_pending_delta{};

    FlushPendingUndo() = default;
    FlushPendingUndo(const FlushPendingUndo&) = delete;
    FlushPendingUndo& operator=(const FlushPendingUndo&) = delete;
    FlushPendingUndo(FlushPendingUndo&&) noexcept = default;
    FlushPendingUndo& operator=(FlushPendingUndo&&) noexcept = default;
    ~FlushPendingUndo() = default;
  };

  struct SegmentMergeUndo {
    Fts5StructureRecord old_structure{};
    bool old_averages_dirty = false;
    std::optional<std::uint32_t> added_segid{};
    std::vector<std::map<std::uint32_t, Fts5SegmentPostings>::node_type> removed_segments{};

    SegmentMergeUndo() = default;
    SegmentMergeUndo(const SegmentMergeUndo&) = delete;
    SegmentMergeUndo& operator=(const SegmentMergeUndo&) = delete;
    SegmentMergeUndo(SegmentMergeUndo&&) noexcept = default;
    SegmentMergeUndo& operator=(SegmentMergeUndo&&) noexcept = default;
    ~SegmentMergeUndo() = default;
  };

  struct OptimizeUndo {
    Fts5StructureRecord old_structure{};
    bool old_averages_dirty = false;
    std::optional<Error> old_persisted_integrity_error{};
    std::optional<Error> old_strict_orphan_error{};
    // Original maps swapped via std::map::swap() so rollback is zero-allocation and preserves
    // every vector capacity inside pending_delta for earlier RowMutationUndo entries.
    std::unique_ptr<Fts5SegmentPostings> old_pending_delta{};
    std::unique_ptr<std::map<std::uint32_t, Fts5SegmentPostings>> old_segments{};

    OptimizeUndo() = default;
    OptimizeUndo(const OptimizeUndo&) = delete;
    OptimizeUndo& operator=(const OptimizeUndo&) = delete;
    OptimizeUndo(OptimizeUndo&&) noexcept = default;
    OptimizeUndo& operator=(OptimizeUndo&&) noexcept = default;
    ~OptimizeUndo() = default;
  };

  struct SavedDocTokens {
    std::int64_t rowid = 0;
    std::vector<std::vector<Fts5Token>> old_tokens{};
    std::uint32_t old_total_tokens = 0U;
  };

  struct TableResetUndo {
    Fts5StructureRecord old_structure{};
    std::uint64_t old_total_docs = 0U;
    std::vector<std::uint64_t> old_col_token_totals{};
    bool old_averages_dirty = false;
    std::optional<Error> old_load_corruption_error{};
    std::optional<Error> old_persisted_integrity_error{};
    std::optional<Error> old_strict_orphan_error{};
    // Original maps swapped via std::map::swap() so rollback preserves all vector capacities.
    std::unique_ptr<Fts5InvertedIndex> old_index{};
    std::unique_ptr<std::map<std::int64_t, std::vector<std::uint32_t>>> old_doc_sizes{};
    std::unique_ptr<std::map<std::uint32_t, Fts5SegmentPostings>> old_segments{};
    std::unique_ptr<Fts5SegmentPostings> old_pending_delta{};
    std::vector<SavedDocTokens> old_doc_tokens{};

    TableResetUndo() = default;
    TableResetUndo(const TableResetUndo&) = delete;
    TableResetUndo& operator=(const TableResetUndo&) = delete;
    TableResetUndo(TableResetUndo&&) noexcept = default;
    TableResetUndo& operator=(TableResetUndo&&) noexcept = default;
    ~TableResetUndo() = default;
  };

  struct AveragesDirtyUndo {
    bool old_averages_dirty = false;
  };

  struct ConfigUndo {
    Fts5ConfigState old_config{};
    std::uint32_t old_cookie = 0U;
  };

  struct ExternalContentUndo {
    std::unique_ptr<std::map<std::int64_t, Fts5StoredDoc>> old_docs{};
    std::int64_t old_next_rowid = 1;
    bool old_exists = false;
    std::optional<Error> old_error{};

    ExternalContentUndo() = default;
    ExternalContentUndo(const ExternalContentUndo&) = delete;
    ExternalContentUndo& operator=(const ExternalContentUndo&) = delete;
    ExternalContentUndo(ExternalContentUndo&&) noexcept = default;
    ExternalContentUndo& operator=(ExternalContentUndo&&) noexcept = default;
    ~ExternalContentUndo() = default;
  };

  using UndoEntry =
      std::variant<RowMutationUndo, FlushPendingUndo, SegmentMergeUndo, OptimizeUndo,
                   TableResetUndo, AveragesDirtyUndo, ConfigUndo, ExternalContentUndo>;
  static_assert(std::is_nothrow_move_constructible_v<UndoEntry>,
                "UndoEntry must be nothrow move-constructible across all STLs (including MSVC)");

  struct SavepointEntry {
    int id = 0;
    std::size_t undo_log_size = 0U;
    std::size_t shadow_ops_size = 0U;
  };

  void ApplyUndoEntry(UndoEntry& entry) noexcept;
  void UnwindUndoLog(std::size_t target_size) noexcept;
  [[nodiscard]] RowMutationUndo* BeginRowMutationUndo(std::int64_t rowid);

  void AddTokensToLiveIndex(std::int64_t rowid, std::span<const std::vector<Fts5Token>> col_tokens,
                            RowMutationUndo* undo = nullptr);
  void RemoveTokensFromLiveIndex(std::int64_t rowid,
                                 std::span<const std::vector<Fts5Token>> col_tokens,
                                 RowMutationUndo* undo = nullptr);
  [[nodiscard]] bool HasCommittedLivePosting(std::string_view prefixed_term,
                                             std::int64_t rowid) const noexcept;
  void RecordPendingInsert(std::int64_t rowid, std::span<const std::vector<Fts5Token>> col_tokens,
                           RowMutationUndo* undo = nullptr);
  void RecordPendingDelete(std::int64_t rowid, std::span<const std::vector<Fts5Token>> col_tokens,
                           RowMutationUndo* undo = nullptr);
  void IndexDocument(std::int64_t rowid, std::vector<SqlValue> values,
                     std::vector<std::uint32_t>& col_counts_out);
  void RemoveDocument(std::int64_t rowid);
  void RemoveContentlessDocument(std::int64_t rowid, std::span<const SqlValue> values);

  void EmitEncodedSegmentOps(Fts5EncodedSegment&& enc);
  void EmitDeleteSegmentOps(std::uint32_t segid);
  [[nodiscard]] Status EmitStructureAndAveragesOps(bool emit_structure, bool emit_averages,
                                                   bool record_undo = true);
  void TrimEmptyStructureLevels() noexcept;
  [[nodiscard]] Status MergeLevelIntoNext(std::size_t lvl_idx, bool record_undo = true);
  [[nodiscard]] Status MaybeRunAutoOrCrisisMerge(bool record_undo = true);
  [[nodiscard]] Status FlushPendingToLevel0(bool run_auto_merge, bool record_undo = true);
  [[nodiscard]] Status RunOptimizeCommand(bool record_undo = true);
  [[nodiscard]] Status RunMergeCommand(std::int64_t n_pages);
  [[nodiscard]] Status RunRebuildCommand();
  [[nodiscard]] Status RunDeleteAllCommand();
  [[nodiscard]] Status RunConfigCommand(std::string_view key, const SqlValue& val);
  [[nodiscard]] Status RunIntegrityCheckCommand(bool strict_check);

  std::string table_name_{};
  std::string data_table_name_{};
  std::string idx_table_name_{};
  std::string content_table_name_{};
  std::string docsize_table_name_{};
  std::string config_table_name_{};
  std::vector<std::string> col_names_{};
  std::vector<bool> unindexed_{};
  Fts5TokenizerConfig tokenizer_{};
  Fts5TableOptions options_{};
  VirtualTableSchema schema_{};
  Fts5TableData data_{};
  bool in_transaction_ = false;
  std::vector<UndoEntry> undo_log_{};
  std::vector<SavepointEntry> savepoints_{};
  std::vector<VirtualTableShadowWriteOp> shadow_ops_{};
  mutable std::atomic<std::size_t> open_cursors_{0U};
};

}  // namespace modern_sqlite::fts5_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_INTERNAL_HPP_
