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

  [[nodiscard]] Fts5StoredDoc Clone() const {
    Fts5StoredDoc copy{};
    copy.values.reserve(values.size());
    for (const SqlValue& v : values) {
      copy.values.push_back(v.Clone());
    }
    copy.tokens = tokens;
    copy.total_tokens = total_tokens;
    return copy;
  }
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
  Fts5TableData(Fts5TableData&&) noexcept = default;
  Fts5TableData& operator=(Fts5TableData&&) noexcept = default;
  ~Fts5TableData() = default;

  [[nodiscard]] Fts5TableData Clone() const {
    Fts5TableData copy{};
    for (const auto& [rid, doc] : docs) {
      copy.docs.emplace(rid, doc.Clone());
    }
    copy.index = index;
    copy.doc_sizes = doc_sizes;
    copy.total_docs = total_docs;
    copy.col_token_totals = col_token_totals;
    copy.next_rowid = next_rowid;
    copy.config = config;
    copy.structure = structure;
    copy.segments = segments;
    copy.pending_delta = pending_delta;
    copy.averages_dirty = averages_dirty;
    copy.external_content_exists = external_content_exists;
    copy.external_content_error = external_content_error;
    copy.load_corruption_error = load_corruption_error;
    copy.persisted_integrity_error = persisted_integrity_error;
    copy.strict_orphan_error = strict_orphan_error;
    return copy;
  }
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
  void AddTokensToLiveIndex(std::int64_t rowid, std::span<const std::vector<Fts5Token>> col_tokens);
  void RemoveTokensFromLiveIndex(std::int64_t rowid,
                                 std::span<const std::vector<Fts5Token>> col_tokens);
  [[nodiscard]] bool HasCommittedLivePosting(std::string_view prefixed_term,
                                             std::int64_t rowid) const noexcept;
  void RecordPendingDelete(std::int64_t rowid, std::span<const std::vector<Fts5Token>> col_tokens);
  void IndexDocument(std::int64_t rowid, std::vector<SqlValue> values,
                     std::vector<std::uint32_t>& col_counts_out);
  void RemoveDocument(std::int64_t rowid);
  void RemoveContentlessDocument(std::int64_t rowid, std::span<const SqlValue> values);

  void EmitEncodedSegmentOps(Fts5EncodedSegment&& enc);
  void EmitDeleteSegmentOps(std::uint32_t segid);
  [[nodiscard]] Status EmitStructureAndAveragesOps(bool emit_structure, bool emit_averages);
  void TrimEmptyStructureLevels() noexcept;
  [[nodiscard]] Status MergeLevelIntoNext(std::size_t lvl_idx);
  [[nodiscard]] Status MaybeRunAutoOrCrisisMerge();
  [[nodiscard]] Status FlushPendingToLevel0(bool run_auto_merge);
  [[nodiscard]] Status RunOptimizeCommand();
  [[nodiscard]] Status RunMergeCommand(std::int64_t n_pages);
  [[nodiscard]] Status RunRebuildCommand();
  [[nodiscard]] Status RunDeleteAllCommand();
  [[nodiscard]] Status RunConfigCommand(std::string_view key, const SqlValue& val);
  [[nodiscard]] Status RunIntegrityCheckCommand(bool strict_check);

  struct SavepointEntry {
    int id = 0;
    Fts5TableData data{};
    std::size_t shadow_ops_size = 0U;

    SavepointEntry() = default;
    SavepointEntry(const SavepointEntry&) = delete;
    SavepointEntry& operator=(const SavepointEntry&) = delete;
    SavepointEntry(SavepointEntry&&) noexcept = default;
    SavepointEntry& operator=(SavepointEntry&&) noexcept = default;
    ~SavepointEntry() = default;
  };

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
  std::optional<Fts5TableData> tx_snapshot_{};
  std::vector<SavepointEntry> savepoints_{};
  std::vector<VirtualTableShadowWriteOp> shadow_ops_{};
  mutable std::atomic<std::size_t> open_cursors_{0U};
};

}  // namespace modern_sqlite::fts5_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_INTERNAL_HPP_
