#ifndef MODERN_SQLITE_SRC_VM_VM_SCAN_KERNELS_HPP_
#define MODERN_SQLITE_SRC_VM_VM_SCAN_KERNELS_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"

namespace modern_sqlite::vm_detail {

inline constexpr std::uint32_t kNoFastPc = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::size_t kMaxFastAggregates = 8U;
inline constexpr std::size_t kMaxFastReadCols = 4U;
inline constexpr std::size_t kMaxFastGroupOutputs = 8U;

enum class FastKernelKind : std::uint8_t {
  None = 0,
  GlobalScanAggregate = 1,
  ScanTopNReject = 2,
  HashGroupBy = 3,
  SortedIntDistinct = 4,
  IntUnion = 5,
  PeekTablePointLookup = 6,
  PeekIndexPointLookup = 7,
  PeekIndexRangeTableAgg = 8,
  PeekIndexNestedLoopJoinAgg = 9,
  FastTablePointInsert = 10,
  FastTablePointUpdate = 11,
  FastBulkIntIndexBuild = 12,
  FastFilteredScanAgg = 13,
  FastHashJoinAgg = 14,
  FastWindowQuery = 15,
  PeekCompositeIndexRangeAgg = 16,
  FastUnfilteredTableDelete = 17,
  PeekOrderedIndexGroupBy = 18,
  PeekIndexNestedLoopJoinGroupBy = 19,
};

enum class FastReadSourceKind : std::uint8_t {
  RecordField = 0,
  RowId = 1,
};

struct FastReadColumn {
  FastReadSourceKind kind = FastReadSourceKind::RecordField;
  std::uint32_t record_field = 0;
};

struct FastGlobalAggOp {
  std::uint32_t aggregate_index = 0;
  BuiltinAggregateKind kind = BuiltinAggregateKind::Other;
  bool has_argument = false;
  std::uint8_t read_col_slot = 0;
};

struct GlobalScanAggregatePlan {
  CursorId cursor{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  bool has_range_check = false;
  IndexRangeEndMode range_mode = IndexRangeEndMode::Inclusive;
  RegisterId range_key_reg{0};
  std::uint32_t range_exit_pc = 0;
  bool range_descending = false;
  std::uint8_t read_col_count = 0;
  std::array<FastReadColumn, kMaxFastReadCols> read_cols{};
  std::uint8_t agg_count = 0;
  std::array<FastGlobalAggOp, kMaxFastAggregates> aggs{};
};

struct ScanTopNRejectPlan {
  CursorId cursor{0};
  TopNId top_n{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  FastReadColumn key_source{};
  RegisterId read_reg{0};
  RegisterId key_reg{0};
  bool has_copy = false;
  bool has_real_affinity = false;
  std::uint8_t reject_insns = 3U;
};

enum class FastGroupOutputSource : std::uint8_t {
  GroupKey = 0,
  Aggregate = 1,
};

struct FastGroupOutputTerm {
  FastGroupOutputSource source = FastGroupOutputSource::GroupKey;
  std::uint8_t agg_slot = 0;
};

struct HashGroupByPlan {
  CursorId cursor{0};
  SorterId sorter{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  std::uint32_t halt_pc = 0;
  FastReadColumn key_source{};
  bool has_key_binary = false;
  BinaryOperation key_binary_op = BinaryOperation::BitwiseAnd;
  std::int64_t key_binary_const = 0;
  bool key_descending = false;
  std::uint8_t read_col_count = 0;
  std::array<FastReadColumn, kMaxFastReadCols> read_cols{};
  std::uint8_t agg_count = 0;
  std::array<FastGlobalAggOp, kMaxFastAggregates> aggs{};
  RegisterId result_first{0};
  std::uint8_t output_count = 0;
  std::array<FastGroupOutputTerm, kMaxFastGroupOutputs> outputs{};
};

struct SortedIntDistinctPlan {
  CursorId cursor{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  std::uint32_t close_pc = 0;
  FastReadColumn value_source{};
  RegisterId value_reg{0};
  RegisterId prev_reg{0};
  RegisterId has_prev_reg{0};
};

struct UnionBranchScan {
  CursorId cursor{0};
  FastReadColumn source{};
  bool has_binary = false;
  BinaryOperation binary_op = BinaryOperation::Add;
  std::int64_t binary_const = 0;
};

struct IntUnionPlan {
  std::uint32_t entry_pc = 0;
  std::uint32_t halt_pc = 0;
  RegisterId result_reg{0};
  bool descending = false;
  UnionBranchScan left{};
  UnionBranchScan right{};
};

struct PeekTablePointLookupPlan {
  CursorId cursor{0};
  ParameterId param{0};
  RegisterId result_first{0};
  std::uint8_t output_count = 0;
  std::uint8_t real_affinity_mask = 0;
  std::array<FastReadColumn, kMaxFastReadCols> output_cols{};
};

struct PeekIndexPointLookupPlan {
  CursorId index_cursor{0};
  bool has_table_cursor = false;
  CursorId table_cursor{0};
  ParameterId param{0};
  TypeAffinity affinity = TypeAffinity::None;
  bool index_descending = false;
  bool key_collation_is_binary = false;
  std::uint32_t index_rowid_field = 0;
  RegisterId result_first{0};
  std::uint8_t output_count = 0;
  std::uint8_t real_affinity_mask = 0;
  std::array<FastReadColumn, kMaxFastReadCols> output_cols{};
  std::array<bool, kMaxFastReadCols> output_from_index{};
};

struct PeekIndexRangeTableAggPlan {
  CursorId index_cursor{0};
  CursorId table_cursor{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  IndexRangeEndMode range_mode = IndexRangeEndMode::Inclusive;
  RegisterId range_key_reg{0};
  std::uint8_t range_key_count = 1U;
  std::uint32_t range_exit_pc = 0;
  bool index_descending = false;
  bool index_descending2 = false;
  std::uint32_t index_rowid_field = 0;
  std::uint8_t read_col_count = 0;
  std::array<FastReadColumn, kMaxFastReadCols> read_cols{};
  std::uint8_t agg_count = 0;
  std::array<FastGlobalAggOp, kMaxFastAggregates> aggs{};
};

struct JoinAggTerm {
  std::uint32_t aggregate_index = 0;
  BuiltinAggregateKind kind = BuiltinAggregateKind::Other;
  bool has_argument = false;
  bool is_binary = false;
  BinaryOperation binary_op = BinaryOperation::Add;
  // When !is_binary: source_is_outer selects outer vs inner col.
  // When is_binary: lhs_is_outer & rhs_is_outer select outer vs inner col.
  bool lhs_is_outer = false;
  bool rhs_is_outer = false;
  FastReadColumn lhs_col{};
  FastReadColumn rhs_col{};
};

struct PeekIndexNestedLoopJoinAggPlan {
  CursorId outer_cursor{0};
  CursorId index_cursor{0};
  CursorId table_cursor{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t outer_next_pc = 0;
  FastReadColumn outer_key_col{};
  TypeAffinity key_affinity = TypeAffinity::None;
  bool index_descending = false;
  std::uint32_t index_rowid_field = 0;
  std::uint8_t agg_count = 0;
  std::array<JoinAggTerm, kMaxFastAggregates> aggs{};
};

inline constexpr std::size_t kMaxFastInsertCols = 16U;

struct FastInsertSource {
  enum class Kind : std::uint8_t {
    None = 0,
    Parameter = 1,
    Constant = 2,
  };
  Kind kind = Kind::None;
  std::uint32_t index = 0;
};

struct FastTablePointInsertPlan {
  WriteCursorId write_cursor{0};
  ParameterId rowid_param{0};
  TableRecordAffinityMode affinity_mode = TableRecordAffinityMode::ApplyColumnAffinity;
  std::uint8_t col_count = 0;
  std::array<FastInsertSource, kMaxFastInsertCols> sources{};
};

struct FastTablePointUpdatePlan {
  enum class ValueSource : std::uint8_t {
    BinaryConst = 0,
    Parameter = 1,
    Constant = 2,
  };
  WriteCursorId write_cursor{0};
  CursorId read_cursor{0};
  ParameterId param{0};
  std::uint32_t updated_record_field = 0;
  ValueSource value_source = ValueSource::BinaryConst;
  ParameterId value_param{0};
  BinaryOperation binary_op = BinaryOperation::Add;
  std::int64_t rhs_const = 0;
};

struct FastBulkIntIndexBuildPlan {
  CursorId table_cursor{0};
  WriteCursorId index_write_cursor{0};
  SorterId sorter{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t exit_pc = 0;
  FastReadColumn key_col{};
  bool descending = false;
  bool unique = false;
};

struct FastUnfilteredTableDeletePlan {
  CursorId cursor{0};
  std::uint32_t halt_pc = 0;
};

inline constexpr std::size_t kMaxFastFilterPreds = 4U;

struct FastFilterPred {
  enum class Kind : std::uint8_t {
    IntCompare = 0,
    TextLike = 1,
  };
  Kind kind = Kind::IntCompare;
  std::uint8_t read_col_slot = 0;
  SqlComparison comparison = SqlComparison::Equal;
  std::int64_t int_const = 0;
  ConstantId pattern_const{0};
};

struct FastFilteredScanAggPlan {
  CursorId cursor{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  std::uint8_t read_col_count = 0;
  std::array<FastReadColumn, kMaxFastReadCols> read_cols{};
  std::uint8_t pred_count = 0;
  std::array<FastFilterPred, kMaxFastFilterPreds> preds{};
  std::uint8_t agg_count = 0;
  std::array<FastGlobalAggOp, kMaxFastAggregates> aggs{};
};

struct FastHashJoinAggPlan {
  CursorId outer_cursor{0};
  CursorId build_cursor{0};
  CursorId view_cursor{0};
  RelationId relation{0};
  std::uint32_t check_pc = 0;
  std::uint32_t outer_next_pc = 0;
  FastReadColumn build_key_col{};
  bool has_build_payload_col = false;
  FastReadColumn build_payload_col{};
  std::uint32_t build_payload_view_field = 0;
  FastReadColumn outer_key_col{};
  TypeAffinity key_affinity = TypeAffinity::None;
  std::uint8_t agg_count = 0;
  std::array<JoinAggTerm, kMaxFastAggregates> aggs{};
};

struct FastWindowQueryPlan {
  CursorId table_cursor{0};
  RelationId input_relation{0};
  RelationId output_relation{0};
  WindowId window{0};
  std::uint32_t open_tbl_pc = 0;
  std::uint32_t halt_pc = 0;
  std::uint32_t result_first = 0;
  std::uint8_t output_count = 0;
  std::uint8_t input_col_count = 0;
  std::array<FastReadColumn, kMaxFastReadCols> input_cols{};
  std::uint8_t passthrough_count = 0;
  // Output mapping: output slot i reads field out_src_fields[i] from [passthrough..., win_res].
  std::array<std::uint8_t, 3> out_src_fields{};
  bool has_partition = false;
  std::uint8_t partition_input_col = 0;
  bool partition_desc = false;
  std::uint8_t order_input_col = 0;
  bool order_desc = false;
  BytecodeWindowFunctionKind win_kind = BytecodeWindowFunctionKind::Aggregate;
  BuiltinAggregateKind agg_kind = BuiltinAggregateKind::Other;
  bool has_agg_arg = false;
  std::uint8_t agg_arg_input_col = 0;
  BytecodeWindowFrameUnits frame_units = BytecodeWindowFrameUnits::Range;
  BytecodeWindowFrameBoundKind end_kind = BytecodeWindowFrameBoundKind::CurrentRow;
  bool has_limit = false;
  RegisterId limit_reg{0};
  RegisterId limit_one_reg{0};
  RegisterId unlimited_reg{0};
};

struct CompositeAggTerm {
  BuiltinAggregateKind kind = BuiltinAggregateKind::Other;
  bool has_arg = false;
  bool arg_from_index = false;
  bool real_affinity = false;
  FastReadColumn val_col{};
};

struct PeekCompositeIndexRangeAggPlan {
  CursorId index_cursor{0};
  bool has_table_cursor = false;
  CursorId table_cursor{0};
  bool k0_is_param = true;
  ParameterId param{0};
  std::int64_t k0_const = 0;
  std::int64_t lo_const = 0;
  std::int64_t hi_const = 0;
  IndexSeekMode seek_mode = IndexSeekMode::GreaterOrEqual;
  IndexRangeEndMode range_mode = IndexRangeEndMode::Inclusive;
  bool desc0 = false;
  bool desc1 = false;
  std::uint32_t index_rowid_field = 0;
  std::uint8_t agg_count = 0;
  std::array<CompositeAggTerm, kMaxFastAggregates> aggs{};
  RegisterId result_first{0};
};

struct PeekOrderedGroupOutputTerm {
  bool is_group_key = false;
  std::uint8_t agg_index = 0;
};

struct PeekOrderedIndexGroupByPlan {
  CursorId index_cursor{0};
  bool has_table_cursor = false;
  CursorId table_cursor{0};
  std::uint32_t index_rowid_field = 0;
  bool key_from_index = true;
  FastReadColumn key_col{};
  std::uint8_t agg_count = 0;
  std::array<CompositeAggTerm, kMaxFastAggregates> aggs{};
  RegisterId result_first{0};
  std::uint8_t output_count = 0;
  std::array<PeekOrderedGroupOutputTerm, kMaxFastGroupOutputs> outputs{};
};

struct PeekJoinGroupOutputTerm {
  bool is_outer_col = false;
  bool real_affinity = false;
  FastReadColumn outer_col{};
  std::uint8_t agg_index = 0;
};

struct PeekIndexNestedLoopJoinGroupByPlan {
  CursorId outer_cursor{0};
  CursorId index_cursor{0};
  CursorId table_cursor{0};
  bool index_descending = false;
  bool group_key_descending = false;
  std::uint32_t index_rowid_field = 0;
  std::uint8_t agg_count = 0;
  // For join group aggs: arg_from_index == true means read from outer_cursor,
  // arg_from_index == false means read from inner table_cursor.
  std::array<CompositeAggTerm, kMaxFastAggregates> aggs{};
  RegisterId result_first{0};
  std::uint8_t output_count = 0;
  std::array<PeekJoinGroupOutputTerm, kMaxFastGroupOutputs> outputs{};
};

struct VmFastKernelPlan {
  FastKernelKind kind = FastKernelKind::None;
  std::uint32_t entry_pc = kNoFastPc;
  GlobalScanAggregatePlan global_agg{};
  ScanTopNRejectPlan top_n{};
  HashGroupByPlan hash_group{};
  SortedIntDistinctPlan distinct{};
  IntUnionPlan int_union{};
  PeekTablePointLookupPlan peek_table_point{};
  PeekIndexPointLookupPlan peek_index_point{};
  PeekIndexRangeTableAggPlan peek_range_table_agg{};
  PeekIndexNestedLoopJoinAggPlan peek_join_agg{};
  FastTablePointInsertPlan fast_table_insert{};
  FastTablePointUpdatePlan fast_table_update{};
  FastBulkIntIndexBuildPlan bulk_int_index{};
  FastFilteredScanAggPlan filtered_scan_agg{};
  FastHashJoinAggPlan hash_join_agg{};
  FastWindowQueryPlan window_query{};
  PeekCompositeIndexRangeAggPlan composite_range_agg{};
  FastUnfilteredTableDeletePlan unfiltered_delete{};
  PeekOrderedIndexGroupByPlan ordered_group_by{};
  PeekIndexNestedLoopJoinGroupByPlan join_group_by{};
};

enum class FastStreamKind : std::uint8_t {
  None = 0,
  SortedIntDistinct = 1,
  IntVector = 2,
  GroupRows = 3,
  SingleRowDone = 4,
};

struct FastGroupValue {
  enum class Kind : std::uint8_t {
    Null = 0,
    Integer = 1,
    Real = 2,
    TextSlice = 3,
  };
  Kind kind = Kind::Null;
  std::int64_t integer = 0;
  double real = 0.0;
  std::uint32_t text_off = 0U;
  std::uint32_t text_len = 0U;
};

struct FastGroupRow {
  std::array<FastGroupValue, kMaxFastGroupOutputs> values{};
};

struct VmFastStreamState {
  FastStreamKind kind = FastStreamKind::None;
  std::size_t index = 0;
  std::int64_t last_distinct_val = 0;
  bool has_last_distinct = false;
  std::uint32_t single_row_first = 0;
  std::uint8_t single_row_count = 0;
  std::uint32_t group_result_first = 0;
  std::uint8_t group_output_count = 0;
  std::uint8_t topn_zero_reject_streak = 0;
  std::vector<std::int64_t> int_rows;
  std::vector<std::int64_t> radix_scratch;
  std::vector<FastGroupRow> group_rows;
  std::string group_text_arena;

  void Reset() noexcept {
    kind = FastStreamKind::None;
    index = 0;
    last_distinct_val = 0;
    has_last_distinct = false;
    single_row_first = 0;
    single_row_count = 0;
    group_result_first = 0;
    group_output_count = 0;
    topn_zero_reject_streak = 0;
    int_rows.clear();
    group_rows.clear();
    group_text_arena.clear();
  }
};

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_SCAN_KERNELS_HPP_
