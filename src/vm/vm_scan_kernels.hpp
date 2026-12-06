#ifndef MODERN_SQLITE_SRC_VM_VM_SCAN_KERNELS_HPP_
#define MODERN_SQLITE_SRC_VM_VM_SCAN_KERNELS_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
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
  kNone = 0,
  kGlobalScanAggregate = 1,
  kScanTopNReject = 2,
  kHashGroupBy = 3,
  kSortedIntDistinct = 4,
  kIntUnion = 5,
};

enum class FastReadSourceKind : std::uint8_t {
  kRecordField = 0,
  kRowId = 1,
};

struct FastReadColumn {
  FastReadSourceKind kind = FastReadSourceKind::kRecordField;
  std::uint32_t record_field = 0;
};

struct FastGlobalAggOp {
  std::uint32_t aggregate_index = 0;
  BuiltinAggregateKind kind = BuiltinAggregateKind::kOther;
  bool has_argument = false;
  std::uint8_t read_col_slot = 0;
};

struct GlobalScanAggregatePlan {
  CursorId cursor{0};
  std::uint32_t loop_pc = 0;
  std::uint32_t next_pc = 0;
  bool has_range_check = false;
  IndexRangeEndMode range_mode = IndexRangeEndMode::kInclusive;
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
};

enum class FastGroupOutputSource : std::uint8_t {
  kGroupKey = 0,
  kAggregate = 1,
};

struct FastGroupOutputTerm {
  FastGroupOutputSource source = FastGroupOutputSource::kGroupKey;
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
  BinaryOperation key_binary_op = BinaryOperation::kBitwiseAnd;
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
  BinaryOperation binary_op = BinaryOperation::kAdd;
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

struct VmFastKernelPlan {
  FastKernelKind kind = FastKernelKind::kNone;
  std::uint32_t entry_pc = kNoFastPc;
  GlobalScanAggregatePlan global_agg{};
  ScanTopNRejectPlan top_n{};
  HashGroupByPlan hash_group{};
  SortedIntDistinctPlan distinct{};
  IntUnionPlan int_union{};
};

enum class FastStreamKind : std::uint8_t {
  kNone = 0,
  kSortedIntDistinct = 1,
  kIntVector = 2,
  kGroupRows = 3,
};

struct FastGroupValue {
  enum class Kind : std::uint8_t {
    kNull = 0,
    kInteger = 1,
    kReal = 2,
  };
  Kind kind = Kind::kNull;
  std::int64_t integer = 0;
  double real = 0.0;
};

struct FastGroupRow {
  std::array<FastGroupValue, kMaxFastGroupOutputs> values{};
};

struct VmFastStreamState {
  FastStreamKind kind = FastStreamKind::kNone;
  std::size_t index = 0;
  std::int64_t last_distinct_val = 0;
  bool has_last_distinct = false;
  std::vector<std::int64_t> int_rows;
  std::vector<std::int64_t> radix_scratch;
  std::vector<FastGroupRow> group_rows;

  void Reset() noexcept {
    kind = FastStreamKind::kNone;
    index = 0;
    last_distinct_val = 0;
    has_last_distinct = false;
    int_rows.clear();
    group_rows.clear();
  }
};

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_SCAN_KERNELS_HPP_
